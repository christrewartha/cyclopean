#include "HordeMatch.h"

#include "Camera/CameraComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "HandGun.h"
#include "HordeSpawner.h"
#include "Kismet/GameplayStatics.h"
#include "MatchSubsystem.h"
#include "RemotePlayer.h"
#include "Sound/SoundBase.h"
#include "TimerManager.h"
#include "UObject/ConstructorHelpers.h"

DEFINE_LOG_CATEGORY_STATIC(LogHordeMatch, Log, All);

namespace
{
	// (Names unique across the module: unity builds merge anonymous namespaces.)
	TArray<TSharedPtr<FJsonValue>> HordeVectorToJson(const FVector& V)
	{
		return { MakeShared<FJsonValueNumber>(FMath::RoundToDouble(V.X * 10.0) / 10.0),
				 MakeShared<FJsonValueNumber>(FMath::RoundToDouble(V.Y * 10.0) / 10.0),
				 MakeShared<FJsonValueNumber>(FMath::RoundToDouble(V.Z * 10.0) / 10.0) };
	}

	bool HordeVectorFromJson(const TSharedRef<FJsonObject>& Message, const TCHAR* Field, FVector& Out)
	{
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		if (!Message->TryGetArrayField(Field, Values) || Values->Num() != 3)
		{
			return false;
		}
		Out = FVector((*Values)[0]->AsNumber(), (*Values)[1]->AsNumber(), (*Values)[2]->AsNumber());
		return true;
	}

	int32 HordeNumber(const TSharedRef<FJsonObject>& Message, const TCHAR* Field, int32 Default = 0)
	{
		double Value = Default;
		Message->TryGetNumberField(Field, Value);
		return static_cast<int32>(Value);
	}

	/** How often the host repeats the wave state (late joiners, and the enemies-left count). */
	constexpr double WaveStateInterval = 1.0;
}

AHordeMatch::AHordeMatch()
{
	PrimaryActorTick.bCanEverTick = true;
	// After the HMD has updated the camera, so the pose we send is this frame's.
	PrimaryActorTick.TickGroup = TG_PostPhysics;

	static ConstructorHelpers::FObjectFinder<USoundBase> Taken(TEXT("/Game/Cyclops/Audio/SW_PlayerHit.SW_PlayerHit"));
	static ConstructorHelpers::FObjectFinder<USoundBase> WaveHorn(TEXT("/Game/Cyclops/Audio/SW_WalkerMoan.SW_WalkerMoan"));
	HitTakenSound = Taken.Object;
	WaveSound = WaveHorn.Object;
}

UMatchSubsystem* AHordeMatch::GetMatch() const
{
	const UGameInstance* GameInstance = GetGameInstance();
	return bOnline && GameInstance ? GameInstance->GetSubsystem<UMatchSubsystem>() : nullptr;
}

double AHordeMatch::Now() const
{
	return GetWorld()->GetTimeSeconds();
}

int32 AHordeMatch::GetLocalId() const
{
	const UMatchSubsystem* Match = GetMatch();
	return Match ? Match->GetLocalId() : 0;
}

void AHordeMatch::Begin(const FString& Room, const FString& Name, AHordeSpawner* InSpawner)
{
	Spawner = InSpawner;
	bOnline = !Room.IsEmpty();
	Health = MaxHealth;
	if (!InSpawner)
	{
		return;
	}
	InSpawner->SetMatch(this);
	InSpawner->BeginHorde();
	// Online we're a client until the room says otherwise (UpdateAuthority).
	InSpawner->SetAuthority(!bOnline);
	bWasHost = !bOnline;
	InSpawner->PlacePlayerAtPost(0);
	BindGun();

	if (!bOnline)
	{
		StartGame();
		return;
	}
	UMatchSubsystem* Match = GetMatch();
	if (!Match)
	{
		return;
	}
	StatusHandle = Match->OnStatusChanged.AddUObject(this, &AHordeMatch::HandleStatusChanged);
	MessageHandle = Match->OnMessage.AddUObject(this, &AHordeMatch::HandleMessage);
	PlayerHandle = Match->OnPlayerChanged.AddUObject(this, &AHordeMatch::HandlePlayerChanged);
	Match->Join(Room, Name, EMatchTeam::Red, TEXT("horde"));
}

void AHordeMatch::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (UMatchSubsystem* Match = GetMatch())
	{
		Match->OnStatusChanged.Remove(StatusHandle);
		Match->OnMessage.Remove(MessageHandle);
		Match->OnPlayerChanged.Remove(PlayerHandle);
		Match->Leave();
	}
	if (AHandGun* Gun = BoundGun.Get())
	{
		Gun->OnShot.Remove(GunShotHandle);
		Gun->SetCanFire(true);
	}
	if (AHordeSpawner* HordeSpawner = Spawner.Get())
	{
		HordeSpawner->SetGamePaused(false);
		HordeSpawner->EndHorde();
		HordeSpawner->SetMatch(nullptr);
	}
	for (TPair<int32, TObjectPtr<ARemotePlayer>>& Avatar : Avatars)
	{
		if (Avatar.Value)
		{
			Avatar.Value->Destroy();
		}
	}
	Avatars.Reset();
	Super::EndPlay(EndPlayReason);
}

// ---- Who's who ----

EMatchStatus AHordeMatch::GetStatus() const
{
	const UMatchSubsystem* Match = GetMatch();
	return Match ? Match->GetStatus() : EMatchStatus::Offline;
}

bool AHordeMatch::IsHost() const
{
	if (!bOnline)
	{
		return true;
	}
	const UMatchSubsystem* Match = GetMatch();
	if (!Match || !Match->IsInRoom())
	{
		return false;
	}
	for (const TPair<int32, FMatchPlayer>& Player : Match->GetPlayers())
	{
		if (!Player.Value.bBot && Player.Key < Match->GetLocalId())
		{
			return false;
		}
	}
	return true;
}

int32 AHordeMatch::GetPlayerCount() const
{
	const UMatchSubsystem* Match = GetMatch();
	return 1 + (Match && Match->IsInRoom() ? Match->GetPlayers().Num() : 0);
}

int32 AHordeMatch::GetSlot() const
{
	const UMatchSubsystem* Match = GetMatch();
	if (!Match || !Match->IsInRoom())
	{
		return 0;
	}
	int32 Slot = 0;
	for (const TPair<int32, FMatchPlayer>& Player : Match->GetPlayers())
	{
		Slot += Player.Key < Match->GetLocalId() ? 1 : 0;
	}
	return Slot;
}

int32 AHordeMatch::CountStanding() const
{
	int32 Standing = bDown ? 0 : 1;
	if (const UMatchSubsystem* Match = GetMatch(); Match && Match->IsInRoom())
	{
		for (const TPair<int32, FMatchPlayer>& Player : Match->GetPlayers())
		{
			Standing += !Player.Value.bBot && !DownIds.Contains(Player.Key) ? 1 : 0;
		}
	}
	return Standing;
}

FString AHordeMatch::DescribeStatus() const
{
	if (!bOnline)
	{
		return FString::Printf(TEXT("Solo      wave %d      score %d"), Wave, Score);
	}
	const UMatchSubsystem* Match = GetMatch();
	if (!Match)
	{
		return TEXT("Not available");
	}
	switch (Match->GetStatus())
	{
	case EMatchStatus::Connecting:
	case EMatchStatus::Browsing:
		return FString::Printf(TEXT("Connecting to room %s..."), *Match->GetRoom());
	case EMatchStatus::Waiting:
	case EMatchStatus::Paired:
	{
		// Players in join order; the first (lowest id) human is the host.
		TArray<TPair<int32, FString>> Players;
		Players.Add({ Match->GetLocalId(), TEXT("YOU") });
		for (const TPair<int32, FMatchPlayer>& Player : Match->GetPlayers())
		{
			Players.Add({ Player.Key, Player.Value.Name + (DownIds.Contains(Player.Key) ? TEXT(" (down)") : TEXT("")) });
		}
		Players.Sort([](const TPair<int32, FString>& A, const TPair<int32, FString>& B) { return A.Key < B.Key; });
		TArray<FString> Names;
		for (const TPair<int32, FString>& Player : Players)
		{
			Names.Add(Player.Value);
		}
		const FString Ping = Match->GetRoundTripMs() >= 0.f ? FString::Printf(TEXT("   ping %.0f ms"), Match->GetRoundTripMs()) : FString();
		FString Text = FString::Printf(TEXT("Room %s%s\n%s"), *Match->GetRoom(), *Ping, *FString::Join(Names, TEXT(", ")));
		if (Stage == EHordeStage::Lobby)
		{
			Text += IsHost() ? TEXT("\nStart when everyone's here (up to 4)") : FString::Printf(TEXT("\nWaiting for %s to start"), *Names[0]);
		}
		else
		{
			Text += FString::Printf(TEXT("\nWave %d      score %d"), Wave, Score);
		}
		return Text;
	}
	case EMatchStatus::Error:
		return TEXT("Error: ") + Match->GetLastError();
	default:
		return TEXT("Offline");
	}
}

FString AHordeMatch::DescribeResult() const
{
	const int32 Reached = FMath::Max(1, Wave);
	return FString::Printf(TEXT("Held out to wave %d\nScore %d      team kills %d      yours %d"), Reached, Score, TeamKills, OurKills);
}

// ---- Connection / players ----

void AHordeMatch::HandleStatusChanged()
{
	SyncAvatars();
	OnEvent.Broadcast(EHordeEvent::Status);
}

void AHordeMatch::HandlePlayerChanged(int32 Id, bool bJoined)
{
	SyncAvatars();
	if (bJoined)
	{
		SendHealth(); // so they know whether we're up
		if (IsHost())
		{
			SendWaveState(); // catch them up (they join in at their post)
		}
	}
	else
	{
		DownIds.Remove(Id);
	}
	OnEvent.Broadcast(EHordeEvent::Status);
}

void AHordeMatch::SyncAvatars()
{
	const UMatchSubsystem* Match = GetMatch();
	const TMap<int32, FMatchPlayer> Empty;
	const TMap<int32, FMatchPlayer>& Players = Match && Match->IsInRoom() ? Match->GetPlayers() : Empty;
	for (auto It = Avatars.CreateIterator(); It; ++It)
	{
		if (!Players.Contains(It.Key()))
		{
			if (It.Value())
			{
				It.Value()->Destroy();
			}
			It.RemoveCurrent();
		}
	}
	for (const TPair<int32, FMatchPlayer>& Player : Players)
	{
		if (Avatars.Contains(Player.Key))
		{
			continue;
		}
		FActorSpawnParameters Params;
		Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		if (ARemotePlayer* Avatar = GetWorld()->SpawnActor<ARemotePlayer>(ARemotePlayer::StaticClass(), FTransform::Identity, Params))
		{
			Avatar->SetPlayerName(Player.Value.Name);
			Avatar->SetTeam(EMatchTeam::Red);
			Avatar->SetShootable(false); // teammates: our shots go through them
			Avatars.Add(Player.Key, Avatar);
		}
	}
}

// ---- Game flow ----

void AHordeMatch::RequestStart()
{
	if (IsHost() && (Stage == EHordeStage::Lobby || Stage == EHordeStage::Over))
	{
		StartGame();
	}
}

void AHordeMatch::StartGame()
{
	Score = 0;
	TeamKills = 0;
	OurKills = 0;
	Wave = 0;
	Stage = EHordeStage::Break; // countdown to wave 1
	BreakEndTime = Now() + FirstBreak;
	if (AHordeSpawner* HordeSpawner = Spawner.Get())
	{
		HordeSpawner->ClearEnemies();
	}
	EnterGame();
	SendWaveState();
	UE_LOG(LogHordeMatch, Log, TEXT("Game started (%d players)"), GetPlayerCount());
	OnEvent.Broadcast(EHordeEvent::Started);
}

void AHordeMatch::EnterGame()
{
	bInGame = true;
	ComeBack(/*bPlaceAtPost*/ true);
}

void AHordeMatch::StartWave(int32 NewWave)
{
	Wave = NewWave;
	Stage = EHordeStage::Fight;
	if (AHordeSpawner* HordeSpawner = Spawner.Get())
	{
		HordeSpawner->StartWave(Wave, GetPlayerCount());
	}
	const bool bWasDown = bDown;
	ComeBack(/*bPlaceAtPost*/ bWasDown); // everyone up and healed; the fallen back at their post
	SendWaveState();
	PlaySound(WaveSound);
	UE_LOG(LogHordeMatch, Log, TEXT("Wave %d"), Wave);
	OnEvent.Broadcast(bWasDown ? EHordeEvent::Up : EHordeEvent::WaveStarted);
}

void AHordeMatch::ClearWave()
{
	Stage = EHordeStage::Break;
	Score += WaveClearBonus * Wave;
	BreakEndTime = Now() + BreakTime;
	SendWaveState();
	PlaySound(WaveSound, 0.6f);
	UE_LOG(LogHordeMatch, Log, TEXT("Wave %d cleared, score %d"), Wave, Score);
	OnEvent.Broadcast(EHordeEvent::WaveCleared);
}

void AHordeMatch::EndGame()
{
	Stage = EHordeStage::Over;
	if (AHordeSpawner* HordeSpawner = Spawner.Get())
	{
		HordeSpawner->StopWave();
		HordeSpawner->ClearEnemies();
	}
	SetGunEnabled(true); // back in hand for the results menu
	SendWaveState();
	UE_LOG(LogHordeMatch, Log, TEXT("Overrun at wave %d, score %d"), Wave, Score);
	OnEvent.Broadcast(EHordeEvent::Over);
}

void AHordeMatch::UpdateAuthority()
{
	const bool bHostNow = IsHost();
	if (bHostNow == bWasHost)
	{
		return;
	}
	bWasHost = bHostNow;
	AHordeSpawner* HordeSpawner = Spawner.Get();
	if (!HordeSpawner)
	{
		return;
	}
	HordeSpawner->SetAuthority(bHostNow);
	if (bHostNow && Stage == EHordeStage::Fight)
	{
		// The host left mid-wave: their enemies went with them, so this wave starts over with ours.
		HordeSpawner->StartWave(Wave, GetPlayerCount());
		SendWaveState();
	}
	UE_LOG(LogHordeMatch, Log, TEXT("We are %s"), bHostNow ? TEXT("the host") : TEXT("a client"));
	OnEvent.Broadcast(EHordeEvent::Status);
}

void AHordeMatch::UpdateTargets()
{
	AHordeSpawner* HordeSpawner = Spawner.Get();
	if (!HordeSpawner)
	{
		return;
	}
	TArray<FHordeTarget> Targets;
	for (const TPair<int32, TObjectPtr<ARemotePlayer>>& Avatar : Avatars)
	{
		if (Avatar.Value && !Avatar.Value->IsHidden() && !DownIds.Contains(Avatar.Key))
		{
			FHordeTarget& Target = Targets.AddDefaulted_GetRef();
			Target.Id = Avatar.Key;
			Target.Head = Avatar.Value->GetActorLocation();
			Target.ViewYaw = Avatar.Value->GetActorRotation().Yaw;
		}
	}
	HordeSpawner->SetRemoteTargets(Targets);
}

void AHordeMatch::TickHost()
{
	AHordeSpawner* HordeSpawner = Spawner.Get();
	if (!HordeSpawner || !IsHost() || !bInGame || HordeSpawner->IsGamePaused())
	{
		return;
	}
	switch (Stage)
	{
	case EHordeStage::Fight:
		if (CountStanding() == 0)
		{
			EndGame();
		}
		else if (HordeSpawner->IsWaveCleared())
		{
			ClearWave();
		}
		break;
	case EHordeStage::Break:
		if (Now() >= BreakEndTime)
		{
			StartWave(Wave + 1);
		}
		break;
	default:
		break;
	}

	if (!bOnline)
	{
		return;
	}
	const double Wall = FPlatformTime::Seconds();
	if (Wall - LastWaveSendTime >= WaveStateInterval)
	{
		SendWaveState();
	}
	if ((Stage == EHordeStage::Fight || Stage == EHordeStage::Break) && Wall - LastSnapshotTime >= 1.0 / SnapshotRate)
	{
		LastSnapshotTime = Wall;
		const TSharedRef<FJsonObject> Snapshot = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Enemies;
		HordeSpawner->WriteSnapshot(Enemies);
		Snapshot->SetNumberField(TEXT("tm"), FMath::RoundToDouble(Wall * 1000.0) / 1000.0);
		Snapshot->SetArrayField(TEXT("e"), Enemies);
		Send(TEXT("hs"), Snapshot);
	}
}

void AHordeMatch::SetMenuOpen(bool bOpen)
{
	bMenuOpen = bOpen;
	AHordeSpawner* HordeSpawner = Spawner.Get();
	if (!HordeSpawner)
	{
		return;
	}
	if (!bOnline && bInGame && Stage != EHordeStage::Over && HordeSpawner->IsGamePaused() != bOpen)
	{
		// Alone: a real (soft) pause - enemies and rocks freeze, the break countdown holds.
		HordeSpawner->SetGamePaused(bOpen);
		if (bOpen)
		{
			PausedAt = Now();
		}
		else
		{
			BreakEndTime += Now() - PausedAt;
		}
	}
	HordeSpawner->SetMovementBlocked(bOpen || bDown);
}

// ---- Players ----

void AHordeMatch::DamagePlayer(int32 TargetId, float Damage)
{
	if (TargetId < 0)
	{
		TakeHit(Damage);
		return;
	}
	const TSharedRef<FJsonObject> Hurt = MakeShared<FJsonObject>();
	Hurt->SetNumberField(TEXT("to"), TargetId);
	Hurt->SetNumberField(TEXT("d"), Damage);
	Send(TEXT("hurt"), Hurt);
}

void AHordeMatch::TakeHit(float Damage)
{
	if (bDown || !bInGame || Stage == EHordeStage::Over || Stage == EHordeStage::Lobby)
	{
		return;
	}
	Health = FMath::Max(0.f, Health - Damage);
	PlaySound(HitTakenSound);
	if (APlayerController* PC = GetWorld()->GetFirstPlayerController())
	{
		PC->SetHapticsByValue(1.f, 0.8f, EControllerHand::Left);
		PC->SetHapticsByValue(1.f, 0.8f, EControllerHand::Right);
		FTimerHandle Stop;
		GetWorldTimerManager().SetTimer(Stop, FTimerDelegate::CreateWeakLambda(PC, [PC]()
		{
			PC->SetHapticsByValue(0.f, 0.f, EControllerHand::Left);
			PC->SetHapticsByValue(0.f, 0.f, EControllerHand::Right);
		}), 0.25f, false);
	}
	UE_LOG(LogHordeMatch, Log, TEXT("Hit for %.0f -> %.0f HP"), Damage, Health);
	if (Health <= 0.f)
	{
		GoDown();
	}
	else
	{
		SendHealth();
	}
}

void AHordeMatch::GoDown()
{
	bDown = true;
	Health = 0.f;
	SetGunEnabled(false);
	if (AHordeSpawner* HordeSpawner = Spawner.Get())
	{
		HordeSpawner->SetLocalTargetable(false);
		HordeSpawner->SetMovementBlocked(true);
	}
	SendHealth();
	UE_LOG(LogHordeMatch, Log, TEXT("We're down (wave %d)"), Wave);
	OnEvent.Broadcast(EHordeEvent::Down);
}

void AHordeMatch::ComeBack(bool bPlaceAtPost)
{
	bDown = false;
	Health = MaxHealth;
	SetGunEnabled(true);
	if (AHordeSpawner* HordeSpawner = Spawner.Get())
	{
		HordeSpawner->SetLocalTargetable(true);
		HordeSpawner->SetMovementBlocked(bMenuOpen);
		if (bPlaceAtPost)
		{
			HordeSpawner->PlacePlayerAtPost(GetSlot());
		}
	}
	SendHealth();
}

void AHordeMatch::HandleEnemyKilled(int32 Id, const FVector& Direction, bool bHeadshot, int32 ShooterId)
{
	const int32 Shooter = ShooterId < 0 ? GetLocalId() : ShooterId;
	++TeamKills;
	Score += PointsPerKill + (bHeadshot ? HeadshotBonus : 0);
	OurKills += Shooter == GetLocalId() ? 1 : 0;
	const TSharedRef<FJsonObject> Killed = MakeShared<FJsonObject>();
	Killed->SetNumberField(TEXT("i"), Id);
	Killed->SetArrayField(TEXT("v"), HordeVectorToJson(Direction));
	Killed->SetNumberField(TEXT("h"), bHeadshot ? 1 : 0);
	Killed->SetNumberField(TEXT("by"), Shooter);
	Send(TEXT("hk"), Killed);
}

void AHordeMatch::SetGunEnabled(bool bEnabled)
{
	BindGun();
	if (AHandGun* Gun = BoundGun.Get())
	{
		Gun->SetCanFire(bEnabled);
		if (bEnabled)
		{
			Gun->Refill();
		}
	}
}

void AHordeMatch::BindGun()
{
	if (BoundGun.IsValid())
	{
		return;
	}
	if (TActorIterator<AHandGun> It(GetWorld()); It)
	{
		BoundGun = *It;
		GunShotHandle = It->OnShot.AddUObject(this, &AHordeMatch::HandleLocalShot);
	}
}

// ---- Tick ----

void AHordeMatch::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	BindGun(); // the gun can be spawned after the match
	if (bOnline)
	{
		UpdateAuthority();
	}
	if (IsHost())
	{
		UpdateTargets();
		TickHost();
	}
	UpdateHud();

	const double Wall = FPlatformTime::Seconds();
	if (bOnline && Wall - LastPoseTime >= 1.0 / PoseRate)
	{
		LastPoseTime = Wall;
		SendPose();
	}
}

void AHordeMatch::UpdateHud()
{
	AHordeSpawner* HordeSpawner = Spawner.Get();
	if (!HordeSpawner || !bInGame)
	{
		return;
	}
	const int32 Left = IsHost() ? HordeSpawner->GetEnemiesLeft() : EnemiesLeft;
	const int32 Countdown = FMath::Max(0, FMath::CeilToInt(BreakEndTime - (HordeSpawner->IsGamePaused() ? PausedAt : Now())));
	FString LeftText;
	FString RightText;
	switch (Stage)
	{
	case EHordeStage::Fight:
		LeftText = FString::Printf(TEXT("WAVE %d   %d LEFT"), Wave, Left);
		RightText = FString::Printf(TEXT("HP %.0f   SCORE %d"), Health, Score);
		break;
	case EHordeStage::Break:
		LeftText = Wave == 0 ? FString(TEXT("GET READY")) : FString::Printf(TEXT("WAVE %d CLEARED"), Wave);
		RightText = FString::Printf(TEXT("WAVE %d IN %d   SCORE %d"), Wave + 1, Countdown, Score);
		break;
	default:
		LeftText = TEXT("OVERRUN");
		RightText = FString::Printf(TEXT("SCORE %d"), Score);
		break;
	}
	if (bDown && Stage == EHordeStage::Fight)
	{
		RightText = TEXT("DOWN   BACK NEXT WAVE");
	}
	HordeSpawner->SetHudOverride(true, LeftText, RightText, bDown || (Stage == EHordeStage::Fight && Health <= LowHealth));
}

void AHordeMatch::PlaySound(USoundBase* Sound, float Volume) const
{
	if (Sound)
	{
		UGameplayStatics::PlaySound2D(this, Sound, Volume);
	}
}

// ---- Messages ----

void AHordeMatch::Send(const TCHAR* Type, const TSharedRef<FJsonObject>& Message) const
{
	if (UMatchSubsystem* Match = GetMatch(); Match && Match->IsPaired())
	{
		Match->Send(Type, Message);
	}
}

void AHordeMatch::SendWaveState()
{
	if (!bOnline || !IsHost())
	{
		return;
	}
	LastWaveSendTime = FPlatformTime::Seconds();
	const AHordeSpawner* HordeSpawner = Spawner.Get();
	const TSharedRef<FJsonObject> State = MakeShared<FJsonObject>();
	State->SetNumberField(TEXT("s"), static_cast<int32>(Stage));
	State->SetNumberField(TEXT("w"), Wave);
	State->SetNumberField(TEXT("tl"), FMath::Max(0.0, BreakEndTime - Now())); // not "t": that's the message type
	State->SetNumberField(TEXT("r"), HordeSpawner ? HordeSpawner->GetEnemiesLeft() : 0);
	State->SetNumberField(TEXT("sc"), Score);
	State->SetNumberField(TEXT("k"), TeamKills);
	Send(TEXT("hw"), State);
}

void AHordeMatch::SendHealth() const
{
	const TSharedRef<FJsonObject> State = MakeShared<FJsonObject>();
	State->SetNumberField(TEXT("h"), FMath::RoundToInt(Health));
	State->SetNumberField(TEXT("dn"), bDown ? 1 : 0);
	Send(TEXT("hp"), State);
}

void AHordeMatch::SendEnemyHit(int32 Id, float Damage, const FVector& Offset, const FVector& Direction)
{
	const TSharedRef<FJsonObject> Hit = MakeShared<FJsonObject>();
	Hit->SetNumberField(TEXT("i"), Id);
	Hit->SetNumberField(TEXT("d"), Damage);
	Hit->SetArrayField(TEXT("o"), HordeVectorToJson(Offset));
	Hit->SetArrayField(TEXT("v"), HordeVectorToJson(Direction.GetSafeNormal() * 100.0)); // x100: survives the 1-decimal rounding
	Send(TEXT("eh"), Hit);
}

void AHordeMatch::SendRock(const FVector& Start, const FVector& Velocity)
{
	const TSharedRef<FJsonObject> Rock = MakeShared<FJsonObject>();
	Rock->SetArrayField(TEXT("a"), HordeVectorToJson(Start));
	Rock->SetArrayField(TEXT("v"), HordeVectorToJson(Velocity));
	Send(TEXT("hr"), Rock);
}

void AHordeMatch::SendPose()
{
	const APlayerController* PC = GetWorld()->GetFirstPlayerController();
	const APawn* Pawn = PC ? PC->GetPawn() : nullptr;
	const UCameraComponent* Camera = Pawn ? Pawn->FindComponentByClass<UCameraComponent>() : nullptr;
	if (!Camera)
	{
		return;
	}
	const FRotator Rotation = Camera->GetComponentRotation();
	const TSharedRef<FJsonObject> Pose = MakeShared<FJsonObject>();
	Pose->SetNumberField(TEXT("tm"), FMath::RoundToDouble(FPlatformTime::Seconds() * 1000.0) / 1000.0);
	Pose->SetArrayField(TEXT("p"), HordeVectorToJson(Camera->GetComponentLocation()));
	Pose->SetArrayField(TEXT("r"), HordeVectorToJson(FVector(Rotation.Pitch, Rotation.Yaw, Rotation.Roll)));
	Send(TEXT("pose"), Pose);
}

void AHordeMatch::HandleLocalShot(const FVector& Muzzle, const FVector& End)
{
	const TSharedRef<FJsonObject> Shot = MakeShared<FJsonObject>();
	Shot->SetArrayField(TEXT("a"), HordeVectorToJson(Muzzle));
	Shot->SetArrayField(TEXT("b"), HordeVectorToJson(End));
	Send(TEXT("shot"), Shot);
}

void AHordeMatch::ApplyWaveState(const TSharedRef<FJsonObject>& Message)
{
	const EHordeStage NewStage = static_cast<EHordeStage>(FMath::Clamp(HordeNumber(Message, TEXT("s")), 0, static_cast<int32>(EHordeStage::Over)));
	const int32 NewWave = HordeNumber(Message, TEXT("w"));
	double TimeLeft = 0.0;
	Message->TryGetNumberField(TEXT("tl"), TimeLeft);
	Score = HordeNumber(Message, TEXT("sc"), Score);
	TeamKills = HordeNumber(Message, TEXT("k"), TeamKills);
	EnemiesLeft = HordeNumber(Message, TEXT("r"));
	BreakEndTime = Now() + TimeLeft;

	const EHordeStage OldStage = Stage;
	const int32 OldWave = Wave;
	Stage = NewStage;
	Wave = NewWave;
	if (NewStage == EHordeStage::Lobby)
	{
		return;
	}
	if (NewStage == EHordeStage::Over)
	{
		if (OldStage != EHordeStage::Over)
		{
			if (AHordeSpawner* HordeSpawner = Spawner.Get())
			{
				HordeSpawner->ClearEnemies();
			}
			SetGunEnabled(true);
			OnEvent.Broadcast(EHordeEvent::Over);
		}
		return;
	}
	if (!bInGame || OldStage == EHordeStage::Over || OldStage == EHordeStage::Lobby)
	{
		// A new game (or we joined one in progress): at our post, menus away.
		if (OldStage == EHordeStage::Over || NewWave <= 1)
		{
			OurKills = 0;
		}
		EnterGame();
		OnEvent.Broadcast(EHordeEvent::Started);
	}
	if (NewStage == EHordeStage::Fight && (OldStage != EHordeStage::Fight || OldWave != NewWave))
	{
		const bool bWasDown = bDown;
		ComeBack(/*bPlaceAtPost*/ bWasDown);
		PlaySound(WaveSound);
		OnEvent.Broadcast(bWasDown ? EHordeEvent::Up : EHordeEvent::WaveStarted);
	}
	else if (NewStage == EHordeStage::Break && OldStage == EHordeStage::Fight)
	{
		PlaySound(WaveSound, 0.6f);
		OnEvent.Broadcast(EHordeEvent::WaveCleared);
	}
}

void AHordeMatch::HandleMessage(const FString& Type, int32 From, const TSharedRef<FJsonObject>& Message)
{
	AHordeSpawner* HordeSpawner = Spawner.Get();
	if (!HordeSpawner)
	{
		return;
	}
	const TObjectPtr<ARemotePlayer>* AvatarPtr = Avatars.Find(From);
	ARemotePlayer* Avatar = AvatarPtr ? AvatarPtr->Get() : nullptr;
	const bool bHost = IsHost();

	if (Type == TEXT("pose"))
	{
		FVector Location, Angles;
		double SenderTime = 0.0;
		if (Avatar && Message->TryGetNumberField(TEXT("tm"), SenderTime) && HordeVectorFromJson(Message, TEXT("p"), Location) && HordeVectorFromJson(Message, TEXT("r"), Angles))
		{
			Avatar->PushPose(SenderTime, Location, FRotator(Angles.X, Angles.Y, Angles.Z));
		}
	}
	else if (Type == TEXT("shot"))
	{
		FVector A, B;
		if (Avatar && HordeVectorFromJson(Message, TEXT("a"), A) && HordeVectorFromJson(Message, TEXT("b"), B))
		{
			Avatar->ShowShot(A, B);
		}
	}
	else if (Type == TEXT("hp"))
	{
		const bool bTheyAreDown = HordeNumber(Message, TEXT("dn")) != 0;
		if (bTheyAreDown && !DownIds.Contains(From))
		{
			DownIds.Add(From);
			if (Avatar)
			{
				Avatar->SetDead(true);
			}
			OnEvent.Broadcast(EHordeEvent::Status);
		}
		else if (!bTheyAreDown && DownIds.Remove(From) > 0)
		{
			if (Avatar)
			{
				Avatar->SetDead(false); // reappears (snapping) with their next pose
			}
			OnEvent.Broadcast(EHordeEvent::Status);
		}
	}
	else if (Type == TEXT("hurt"))
	{
		if (HordeNumber(Message, TEXT("to"), -1) == GetLocalId())
		{
			double Damage = 0.0;
			Message->TryGetNumberField(TEXT("d"), Damage);
			TakeHit(static_cast<float>(Damage));
		}
	}
	else if (Type == TEXT("eh"))
	{
		FVector Offset, Direction;
		double Damage = 0.0;
		if (bHost && Message->TryGetNumberField(TEXT("d"), Damage) && HordeVectorFromJson(Message, TEXT("o"), Offset) && HordeVectorFromJson(Message, TEXT("v"), Direction))
		{
			HordeSpawner->DamageNetEnemy(HordeNumber(Message, TEXT("i"), -1), FMath::Clamp(static_cast<float>(Damage), 0.f, 200.f), Offset, Direction, From);
		}
	}
	else if (bHost)
	{
		return; // the rest is the host talking to its clients
	}
	else if (Type == TEXT("hs"))
	{
		double SenderTime = 0.0;
		const TArray<TSharedPtr<FJsonValue>>* Enemies = nullptr;
		if (Message->TryGetNumberField(TEXT("tm"), SenderTime) && Message->TryGetArrayField(TEXT("e"), Enemies))
		{
			HordeSpawner->ReadSnapshot(SenderTime, *Enemies);
		}
	}
	else if (Type == TEXT("hk"))
	{
		FVector Direction = FVector::ForwardVector;
		HordeVectorFromJson(Message, TEXT("v"), Direction);
		const bool bHeadshot = HordeNumber(Message, TEXT("h")) != 0;
		HordeSpawner->KillNetEnemy(HordeNumber(Message, TEXT("i"), -1), Direction, bHeadshot);
		++TeamKills;
		Score += PointsPerKill + (bHeadshot ? HeadshotBonus : 0);
		OurKills += HordeNumber(Message, TEXT("by"), -1) == GetLocalId() ? 1 : 0;
	}
	else if (Type == TEXT("hr"))
	{
		FVector Start, Velocity;
		if (HordeVectorFromJson(Message, TEXT("a"), Start) && HordeVectorFromJson(Message, TEXT("v"), Velocity))
		{
			HordeSpawner->SpawnNetRock(Start, Velocity);
		}
	}
	else if (Type == TEXT("hw"))
	{
		ApplyWaveState(Message);
	}
}
