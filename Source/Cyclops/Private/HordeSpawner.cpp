#include "HordeSpawner.h"

#include "Camera/PlayerCameraManager.h"
#include "CollisionQueryParams.h"
#include "CyclopsEnemy.h"
#include "Dom/JsonValue.h"
#include "EnemyRock.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/DamageType.h"
#include "GameFramework/PlayerController.h"
#include "HordeMatch.h"
#include "Kismet/GameplayStatics.h"
#include "ThrowerEnemy.h"

DEFINE_LOG_CATEGORY_STATIC(LogHorde, Log, All);

namespace
{
	/** Spawn markers are on the ground; a walker's capsule centre sits this far above it. */
	constexpr float HordeWalkerSpawnHeight = 95.f;
	constexpr float HordeSightHeight = 120.f;
	/** Numbers per enemy in a snapshot: id, kind, x, y, z, yaw, action. */
	constexpr int32 HordeSnapshotStride = 7;
	/** A puppet missing from the host's snapshots this long has gone (struck a player, or the host dropped it). */
	constexpr double HordePuppetTimeout = 0.6;
	/** Ignore snapshots this far behind the playback point (keep one older one to interpolate from). */
	constexpr int32 HordeMaxSnapshots = 20;
}

AHordeSpawner::AHordeSpawner()
{
	LeaderboardMode = TEXT("horde");
	ModeName = TEXT("OUTPOST");
	bAllowVersus = false; // co-op instead: AHordeMatch
	MaxEnemySpeed = 360.f;
	MaxBats = 2;
	BatChance = 0.22f;
	MaxThrowers = 2;
	ThrowerChance = 0.35f;
	MinSpawnInterval = 0.7f;
}

void AHordeSpawner::BeginPlay()
{
	Super::BeginPlay();
	GatherHordeMarkers();
}

void AHordeSpawner::GatherHordeMarkers()
{
	TArray<AActor*> PostActors;
	for (TActorIterator<AActor> It(GetWorld()); It; ++It)
	{
		if (It->ActorHasTag(HordeSpawnTag))
		{
			HordeSpawns.Add(It->GetActorLocation());
		}
		else if (It->ActorHasTag(HordePostTag))
		{
			PostActors.Add(*It);
		}
	}
	// Posts clockwise from this actor's forward (labels don't exist in cooked builds), so every headset agrees on
	// which post is slot 0, 1, ...
	const FVector Centre = GetActorLocation();
	const float ForwardYaw = GetActorRotation().Yaw;
	auto Bearing = [&Centre, ForwardYaw](const AActor& Post)
	{
		return FRotator::ClampAxis((Post.GetActorLocation() - Centre).Rotation().Yaw - ForwardYaw);
	};
	PostActors.Sort([&Bearing](const AActor& A, const AActor& B) { return Bearing(A) < Bearing(B); });
	for (const AActor* Post : PostActors)
	{
		Posts.Add(Post->GetActorTransform());
	}
	UE_LOG(LogHorde, Log, TEXT("%s: %d enemy spawns, %d player posts"), *GetName(), HordeSpawns.Num(), Posts.Num());
}

// ---- Game lifetime ----

void AHordeSpawner::BeginHorde()
{
	ResetSpawner();       // score / lives / old enemies (the base run rules aren't used)
	BeginFreeRoam(0);     // walking on (the match places us at our post)
	bRunActive = true;    // rocks live only while the run is active
	SetMovementBlocked(false);
}

void AHordeSpawner::EndHorde()
{
	ClearEnemies();
	bWaveRunning = false;
	bRunActive = false;
	SetMovementBlocked(false);
	EndFreeRoam();
	SetHudOverride(false);
}

void AHordeSpawner::OnRunStopped()
{
	Super::OnRunStopped();
	ClearEnemies();
	bWaveRunning = false;
}

void AHordeSpawner::SetAuthority(bool bInHost)
{
	if (bHost == bInHost)
	{
		return;
	}
	// Host -> client: our real enemies go, the host's puppets arrive. Client -> host (the host left): the puppets go,
	// and the match restarts the wave with real enemies.
	ClearEnemies();
	bHost = bInHost;
	bWaveRunning = false;
	ToSpawn = 0;
	DeadIds.Reset();
	bHasClockOffset = false;
}

void AHordeSpawner::ClearEnemies()
{
	for (TPair<int32, FNetEnemy>& Enemy : NetEnemies)
	{
		if (AActor* Actor = Enemy.Value.Actor.Get())
		{
			Actor->Destroy();
		}
	}
	NetEnemies.Reset();
	for (TActorIterator<AEnemyRock> It(GetWorld()); It; ++It)
	{
		It->Destroy();
	}
}

// ---- Waves (host) ----

void AHordeSpawner::StartWave(int32 Wave, int32 PlayerCount)
{
	CurrentWave = FMath::Max(1, Wave);
	const int32 Extra = FMath::Max(0, PlayerCount - 1);
	const float Base = FirstWaveEnemies + EnemiesPerWave * (CurrentWave - 1);
	ToSpawn = FMath::RoundToInt(Base * (1.f + EnemiesPerExtraPlayer * Extra));
	WaveMaxAlive = FMath::Min(HordeMaxAliveCap, BaseMaxAlive + CurrentWave + MaxAlivePerExtraPlayer * Extra);
	SpawnInterval = FMath::Max(MinSpawnInterval, WaveSpawnInterval - WaveIntervalStep * (CurrentWave - 1)) / (1.f + 0.3f * Extra);
	SpawnCountdown = 1.f;
	bWaveRunning = true;
	UE_LOG(LogHorde, Log, TEXT("Wave %d: %d enemies, %d at once, every %.2f s, walkers %.0f cm/s (%d players)"),
		CurrentWave, ToSpawn, WaveMaxAlive, SpawnInterval, SpeedFor(EKind::Walker), PlayerCount);
}

void AHordeSpawner::StopWave()
{
	bWaveRunning = false;
	ToSpawn = 0;
}

int32 AHordeSpawner::GetEnemiesLeft() const
{
	return ToSpawn + NetEnemies.Num();
}

int32 AHordeSpawner::CountAlive(EKind Kind) const
{
	int32 Count = 0;
	for (const TPair<int32, FNetEnemy>& Enemy : NetEnemies)
	{
		Count += Enemy.Value.Kind == Kind && Enemy.Value.Actor.IsValid() ? 1 : 0;
	}
	return Count;
}

float AHordeSpawner::SpeedFor(EKind Kind) const
{
	const int32 Steps = FMath::Max(0, CurrentWave - 1);
	switch (Kind)
	{
	case EKind::Bat:     return FMath::Min(MaxBatSpeed, BatSpeed + 8.f * Steps);
	case EKind::Thrower: return FMath::Min(MaxEnemySpeed, WaveEnemySpeed + WaveSpeedStep * Steps) * ThrowerSpeedScale;
	default:             return FMath::Min(MaxEnemySpeed, WaveEnemySpeed + WaveSpeedStep * Steps);
	}
}

AHordeSpawner::EKind AHordeSpawner::PickKind() const
{
	if (BatClass && CurrentWave >= BatFromWave && CountAlive(EKind::Bat) < MaxBats + CurrentWave / 4 && FMath::FRand() < BatChance)
	{
		return EKind::Bat;
	}
	const float Chance = FMath::Min(ThrowerChance, ThrowerChancePerWave * (CurrentWave - ThrowerFromWave + 2));
	if (ThrowerClass && CurrentWave >= ThrowerFromWave && CountAlive(EKind::Thrower) < MaxThrowers + CurrentWave / 3 && FMath::FRand() < Chance)
	{
		return EKind::Thrower;
	}
	return EKind::Walker;
}

UClass* AHordeSpawner::ClassOf(EKind Kind) const
{
	switch (Kind)
	{
	case EKind::Bat:     return BatClass.Get();
	case EKind::Thrower: return ThrowerClass.Get();
	default:             return EnemyClass.Get();
	}
}

void AHordeSpawner::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (bHost)
	{
		// Struck players (walkers / bats vanish) or otherwise destroyed.
		for (auto It = NetEnemies.CreateIterator(); It; ++It)
		{
			if (!It.Value().Actor.IsValid())
			{
				It.RemoveCurrent();
			}
		}
		if (!bGamePaused)
		{
			TickSpawning(DeltaSeconds);
		}
	}
	else
	{
		TickPuppets();
	}
}

void AHordeSpawner::TickSpawning(float DeltaSeconds)
{
	if (!bWaveRunning || ToSpawn <= 0)
	{
		return;
	}
	SpawnCountdown -= DeltaSeconds;
	if (SpawnCountdown > 0.f || NetEnemies.Num() >= WaveMaxAlive)
	{
		return;
	}
	if (SpawnOne())
	{
		--ToSpawn;
		// A little irregular, so the arrivals don't tick like a metronome.
		SpawnCountdown = SpawnInterval * FMath::FRandRange(0.7f, 1.3f);
	}
	else
	{
		SpawnCountdown = 0.5f; // nowhere suitable right now (everyone's near every marker?): try again shortly
	}
}

bool AHordeSpawner::SpawnOne()
{
	const EKind Kind = PickKind();
	FVector Location;
	FRotator Rotation;
	if (!ClassOf(Kind) || !PickHordeSpawn(Kind, Location, Rotation))
	{
		return false;
	}
	AActor* Enemy = SpawnEnemy(Kind, Location, Rotation, /*bPuppet*/ false);
	if (!Enemy)
	{
		return false;
	}
	FNetEnemy& Net = NetEnemies.Add(NextNetId++);
	Net.Actor = Enemy;
	Net.Kind = Kind;
	return true;
}

AActor* AHordeSpawner::SpawnEnemy(EKind Kind, const FVector& Location, const FRotator& Rotation, bool bPuppet)
{
	UClass* Class = ClassOf(Kind);
	if (!Class)
	{
		return nullptr;
	}
	AActor* Enemy = GetWorld()->SpawnActorDeferred<AActor>(Class, FTransform(Rotation, Location), this, nullptr,
		ESpawnActorCollisionHandlingMethod::AlwaysSpawn);
	ICyclopsEnemy* AsEnemy = Cast<ICyclopsEnemy>(Enemy);
	if (!AsEnemy)
	{
		if (Enemy)
		{
			Enemy->Destroy();
		}
		return nullptr;
	}
	if (bPuppet)
	{
		AsEnemy->MakePuppet();
	}
	Enemy->FinishSpawning(FTransform(Rotation, Location));
	AsEnemy->InitEnemy(this, SpeedFor(Kind));
	return Enemy;
}

void AHordeSpawner::GatherTargets(TArray<FHordeTarget>& Out) const
{
	Out.Reset();
	const APlayerController* PC = GetWorld()->GetFirstPlayerController();
	if (bLocalTargetable && PC && PC->PlayerCameraManager)
	{
		FHordeTarget& Local = Out.AddDefaulted_GetRef();
		Local.Id = -1;
		Local.Head = PC->PlayerCameraManager->GetCameraLocation();
		Local.ViewYaw = PC->PlayerCameraManager->GetCameraRotation().Yaw;
	}
	Out.Append(RemoteTargets);
}

const FHordeTarget* AHordeSpawner::NearestTarget(const TArray<FHordeTarget>& Targets, const FVector& From) const
{
	const FHordeTarget* Best = nullptr;
	for (const FHordeTarget& Target : Targets)
	{
		if (!Best || FVector::DistSquared2D(Target.Head, From) < FVector::DistSquared2D(Best->Head, From))
		{
			Best = &Target;
		}
	}
	return Best;
}

bool AHordeSpawner::PickHordeSpawn(EKind Kind, FVector& OutLocation, FRotator& OutRotation) const
{
	TArray<FHordeTarget> Targets;
	GatherTargets(Targets);
	if (HordeSpawns.IsEmpty() || Targets.IsEmpty())
	{
		return false;
	}

	// Far enough from everyone; best if nobody can see it (they come round corners, over dunes, out of ruins).
	TArray<const FVector*> Hidden;
	TArray<const FVector*> Visible;
	const FCollisionQueryParams Params(SCENE_QUERY_STAT(HordeSpawnSight), false);
	for (const FVector& Point : HordeSpawns)
	{
		bool bFarEnough = true;
		bool bSeen = false;
		for (const FHordeTarget& Target : Targets)
		{
			bFarEnough &= FVector::Dist2D(Point, Target.Head) >= MinPlayerDistance;
			bSeen |= !GetWorld()->LineTraceTestByObjectType(Target.Head, Point + FVector(0.0, 0.0, HordeSightHeight),
				FCollisionObjectQueryParams(ECC_WorldStatic), Params);
		}
		if (bFarEnough)
		{
			(bSeen ? Visible : Hidden).Add(&Point);
		}
	}
	TArray<const FVector*> Pool = Hidden.Num() ? Hidden : Visible;
	if (Kind == EKind::Bat)
	{
		// Bats come in high over the walls: anywhere far enough will do.
		Pool = Visible;
		Pool.Append(Hidden);
	}
	if (Pool.IsEmpty())
	{
		return false;
	}
	const FVector Ground = *Pool[FMath::RandRange(0, Pool.Num() - 1)];
	const FHordeTarget* Nearest = NearestTarget(Targets, Ground);
	if (Kind == EKind::Bat)
	{
		OutLocation = Ground + FVector(FMath::FRandRange(-200.f, 200.f), FMath::FRandRange(-200.f, 200.f), FMath::FRandRange(HordeBatHeight.X, HordeBatHeight.Y));
	}
	else
	{
		OutLocation = Ground + FVector(0.0, 0.0, HordeWalkerSpawnHeight);
	}
	OutRotation = FRotator(0.f, (Nearest->Head - Ground).Rotation().Yaw, 0.f);
	return true;
}

void AHordeSpawner::PlacePlayerAtPost(int32 Slot)
{
	if (Posts.Num())
	{
		const FTransform& Post = Posts[FMath::Abs(Slot) % Posts.Num()];
		PlacePlayerAt(Post.GetLocation(), Post.Rotator().Yaw);
		return;
	}
	// No posts in the level: spread round this actor, facing its forward.
	const float Angle = GetActorRotation().Yaw + 90.f * Slot;
	PlacePlayerAt(GetActorLocation() + FRotator(0.f, Angle, 0.f).Vector() * (Slot ? 150.f : 0.f), GetActorRotation().Yaw);
}

// ---- Targets and hits ----

bool AHordeSpawner::GetEnemyTarget(const FVector& From, FVector& OutHead, float& OutViewYaw) const
{
	TArray<FHordeTarget> Targets;
	GatherTargets(Targets);
	if (const FHordeTarget* Nearest = NearestTarget(Targets, From))
	{
		OutHead = Nearest->Head;
		OutViewYaw = Nearest->ViewYaw;
		return true;
	}
	return false;
}

int32 AHordeSpawner::FindNetId(const AActor* Enemy) const
{
	for (const TPair<int32, FNetEnemy>& Net : NetEnemies)
	{
		if (Net.Value.Actor.Get() == Enemy)
		{
			return Net.Key;
		}
	}
	return -1;
}

void AHordeSpawner::NotifyEnemyKilled(AActor* Enemy, bool bOneShot, bool bHeadshot)
{
	const int32 Id = FindNetId(Enemy);
	if (!bHost || Id < 0)
	{
		return;
	}
	NetEnemies.Remove(Id);
	// Puppets fall apart away from the shooter.
	FVector ShooterHead = Enemy->GetActorLocation() - Enemy->GetActorForwardVector() * 100.f;
	if (PendingShooterId < 0)
	{
		const APlayerController* PC = GetWorld()->GetFirstPlayerController();
		ShooterHead = PC && PC->PlayerCameraManager ? PC->PlayerCameraManager->GetCameraLocation() : ShooterHead;
	}
	else
	{
		for (const FHordeTarget& Target : RemoteTargets)
		{
			ShooterHead = Target.Id == PendingShooterId ? Target.Head : ShooterHead;
		}
	}
	const FVector Direction = (Enemy->GetActorLocation() - ShooterHead).GetSafeNormal();
	if (AHordeMatch* HordeMatch = Match.Get())
	{
		HordeMatch->HandleEnemyKilled(Id, Direction, bHeadshot, PendingShooterId);
	}
}

void AHordeSpawner::NotifyEnemyReachedPlayer(AActor* Enemy)
{
	AHordeMatch* HordeMatch = Match.Get();
	if (!HordeMatch || !Enemy)
	{
		return;
	}
	// A rock only reports hitting the local player (each headset flies its own copy of every rock).
	if (Enemy->IsA<AEnemyRock>())
	{
		HordeMatch->DamagePlayer(-1, RockDamage);
		return;
	}
	// Host: a walker struck / a bat reached whoever is nearest to it.
	const int32 Id = FindNetId(Enemy);
	if (!bHost || Id < 0)
	{
		return;
	}
	const bool bBat = NetEnemies[Id].Kind == EKind::Bat;
	NetEnemies.Remove(Id); // it vanishes after striking
	TArray<FHordeTarget> Targets;
	GatherTargets(Targets);
	if (const FHordeTarget* Victim = NearestTarget(Targets, Enemy->GetActorLocation()))
	{
		HordeMatch->DamagePlayer(Victim->Id, bBat ? BatDamage : WalkerDamage);
	}
}

void AHordeSpawner::NotifyPuppetHit(AActor* Enemy, float Damage, const FVector& ImpactPoint, const FVector& ShotDirection)
{
	const int32 Id = FindNetId(Enemy);
	if (AHordeMatch* HordeMatch = Match.Get(); HordeMatch && Id >= 0)
	{
		HordeMatch->SendEnemyHit(Id, Damage, ImpactPoint - Enemy->GetActorLocation(), ShotDirection);
	}
}

void AHordeSpawner::NotifyRockThrown(const FVector& Start, const FVector& Velocity)
{
	if (AHordeMatch* HordeMatch = Match.Get(); HordeMatch && bHost)
	{
		HordeMatch->SendRock(Start, Velocity);
	}
}

void AHordeSpawner::DamageNetEnemy(int32 Id, float Damage, const FVector& Offset, const FVector& ShotDirection, int32 ShooterId)
{
	const FNetEnemy* Net = NetEnemies.Find(Id);
	AActor* Enemy = Net ? Net->Actor.Get() : nullptr;
	if (!bHost || !Enemy || Offset.SizeSquared() > FMath::Square(400.f))
	{
		return; // already dead / gone, or nonsense
	}
	FHitResult Hit;
	Hit.bBlockingHit = true;
	Hit.ImpactPoint = Hit.Location = Enemy->GetActorLocation() + Offset;
	Hit.HitObjectHandle = FActorInstanceHandle(Enemy);
	PendingShooterId = ShooterId;
	UGameplayStatics::ApplyPointDamage(Enemy, Damage, ShotDirection.GetSafeNormal(), Hit, nullptr, this, UDamageType::StaticClass());
	PendingShooterId = -1;
}

void AHordeSpawner::SpawnNetRock(const FVector& Start, const FVector& Velocity)
{
	FActorSpawnParameters Params;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	if (AEnemyRock* Rock = GetWorld()->SpawnActor<AEnemyRock>(AEnemyRock::StaticClass(), Start, Velocity.Rotation(), Params))
	{
		Rock->Launch(this, Velocity);
	}
	if (const AThrowerEnemy* Thrower = GetDefault<AThrowerEnemy>(); Thrower->ReleaseSound)
	{
		UGameplayStatics::PlaySoundAtLocation(this, Thrower->ReleaseSound, Start);
	}
}

// ---- Snapshots ----

void AHordeSpawner::WriteSnapshot(TArray<TSharedPtr<FJsonValue>>& Out) const
{
	Out.Reset();
	for (const TPair<int32, FNetEnemy>& Net : NetEnemies)
	{
		const AActor* Actor = Net.Value.Actor.Get();
		const ICyclopsEnemy* AsEnemy = Cast<ICyclopsEnemy>(Actor);
		if (!AsEnemy || AsEnemy->IsDead())
		{
			continue;
		}
		const FVector Location = Actor->GetActorLocation();
		for (const double Value : { double(Net.Key), double(Net.Value.Kind), FMath::RoundToDouble(Location.X), FMath::RoundToDouble(Location.Y),
			FMath::RoundToDouble(Location.Z), FMath::RoundToDouble(Actor->GetActorRotation().Yaw), double(AsEnemy->GetNetAction()) })
		{
			Out.Add(MakeShared<FJsonValueNumber>(Value));
		}
	}
}

void AHordeSpawner::ReadSnapshot(double SenderTime, const TArray<TSharedPtr<FJsonValue>>& Values)
{
	if (bHost)
	{
		return;
	}
	const double Now = FPlatformTime::Seconds();
	// Clock offset from the fastest-arriving snapshot (the others were delayed more), creeping up slowly so clock
	// drift or a route change can't leave it stuck too low.
	const double Offset = Now - SenderTime;
	ClockOffset = bHasClockOffset ? FMath::Min(Offset, ClockOffset + 0.0005) : Offset;
	bHasClockOffset = true;

	for (int32 i = 0; i + HordeSnapshotStride <= Values.Num(); i += HordeSnapshotStride)
	{
		const int32 Id = static_cast<int32>(Values[i]->AsNumber());
		const int32 KindValue = static_cast<int32>(Values[i + 1]->AsNumber());
		if (DeadIds.Contains(Id) || KindValue < 0 || KindValue > static_cast<int32>(EKind::Bat))
		{
			continue;
		}
		FSnapshot Snapshot;
		Snapshot.Time = SenderTime;
		Snapshot.Location = FVector(Values[i + 2]->AsNumber(), Values[i + 3]->AsNumber(), Values[i + 4]->AsNumber());
		Snapshot.Yaw = static_cast<float>(Values[i + 5]->AsNumber());
		Snapshot.Action = static_cast<uint8>(Values[i + 6]->AsNumber());

		FNetEnemy* Net = NetEnemies.Find(Id);
		if (!Net)
		{
			const EKind Kind = static_cast<EKind>(KindValue);
			AActor* Puppet = SpawnEnemy(Kind, Snapshot.Location, FRotator(0.f, Snapshot.Yaw, 0.f), /*bPuppet*/ true);
			if (!Puppet)
			{
				continue;
			}
			Net = &NetEnemies.Add(Id);
			Net->Actor = Puppet;
			Net->Kind = Kind;
		}
		Net->Snapshots.Add(Snapshot);
		if (Net->Snapshots.Num() > HordeMaxSnapshots)
		{
			Net->Snapshots.RemoveAt(0);
		}
		Net->LastSeen = Now;
	}

	// Gone from the host (struck someone): they vanish here too.
	for (auto It = NetEnemies.CreateIterator(); It; ++It)
	{
		if (Now - It.Value().LastSeen > HordePuppetTimeout)
		{
			if (AActor* Actor = It.Value().Actor.Get())
			{
				Actor->Destroy();
			}
			It.RemoveCurrent();
		}
	}
}

void AHordeSpawner::TickPuppets()
{
	const double RenderTime = FPlatformTime::Seconds() - ClockOffset - PuppetDelay;
	for (auto It = NetEnemies.CreateIterator(); It; ++It)
	{
		FNetEnemy& Net = It.Value();
		ICyclopsEnemy* Puppet = Cast<ICyclopsEnemy>(Net.Actor.Get());
		if (!Puppet)
		{
			It.RemoveCurrent();
			continue;
		}
		TArray<FSnapshot>& Snaps = Net.Snapshots;
		if (Snaps.IsEmpty())
		{
			continue;
		}
		// Drop snapshots we're past (keep the one just before the playback time to interpolate from).
		while (Snaps.Num() >= 2 && Snaps[1].Time <= RenderTime)
		{
			Snaps.RemoveAt(0);
		}
		const FSnapshot& A = Snaps[0];
		if (Snaps.Num() == 1 || RenderTime <= A.Time)
		{
			Puppet->SetPuppetPose(A.Location, A.Yaw, A.Action);
			continue;
		}
		const FSnapshot& B = Snaps[1];
		const float Alpha = static_cast<float>(FMath::Clamp((RenderTime - A.Time) / FMath::Max(B.Time - A.Time, 0.001), 0.0, 1.0));
		const float Yaw = A.Yaw + FMath::FindDeltaAngleDegrees(A.Yaw, B.Yaw) * Alpha;
		Puppet->SetPuppetPose(FMath::Lerp(A.Location, B.Location, Alpha), Yaw, Alpha < 0.5f ? A.Action : B.Action);
	}
}

void AHordeSpawner::KillNetEnemy(int32 Id, const FVector& ShotDirection, bool bHeadshot)
{
	DeadIds.Add(Id);
	FNetEnemy Net;
	if (NetEnemies.RemoveAndCopyValue(Id, Net))
	{
		if (ICyclopsEnemy* Puppet = Cast<ICyclopsEnemy>(Net.Actor.Get()))
		{
			Puppet->KillPuppet(ShotDirection, bHeadshot);
		}
	}
}

void AHordeSpawner::OnPausedChanged(bool bPaused)
{
	Super::OnPausedChanged(bPaused);
	for (const TPair<int32, FNetEnemy>& Net : NetEnemies)
	{
		if (ICyclopsEnemy* Enemy = Cast<ICyclopsEnemy>(Net.Value.Actor.Get()))
		{
			Enemy->SetFrozen(bPaused);
		}
	}
}
