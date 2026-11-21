#include "VersusMatch.h"

#include "Camera/CameraComponent.h"
#include "Dom/JsonObject.h"
#include "EnemySpawner.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "HandGun.h"
#include "Kismet/GameplayStatics.h"
#include "MatchSubsystem.h"
#include "RemotePlayer.h"
#include "Sound/SoundBase.h"
#include "TimerManager.h"
#include "UObject/ConstructorHelpers.h"

DEFINE_LOG_CATEGORY_STATIC(LogVersus, Log, All);

namespace
{
	TArray<TSharedPtr<FJsonValue>> ToJson(const FVector& V)
	{
		// One decimal (mm) is plenty and keeps messages small.
		return { MakeShared<FJsonValueNumber>(FMath::RoundToDouble(V.X * 10.0) / 10.0),
				 MakeShared<FJsonValueNumber>(FMath::RoundToDouble(V.Y * 10.0) / 10.0),
				 MakeShared<FJsonValueNumber>(FMath::RoundToDouble(V.Z * 10.0) / 10.0) };
	}

	bool FromJson(const TSharedRef<FJsonObject>& Message, const TCHAR* Field, FVector& Out)
	{
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		if (!Message->TryGetArrayField(Field, Values) || Values->Num() != 3)
		{
			return false;
		}
		Out = FVector((*Values)[0]->AsNumber(), (*Values)[1]->AsNumber(), (*Values)[2]->AsNumber());
		return true;
	}

	int32 TeamIndexOf(EMatchTeam Team)
	{
		return Team == EMatchTeam::Red ? 0 : 1;
	}

	FString JoinTeam(const TMap<int32, FMatchPlayer>& Players, EMatchTeam Team, const FString& Us)
	{
		TArray<FString> Names;
		if (!Us.IsEmpty())
		{
			Names.Add(Us);
		}
		for (const TPair<int32, FMatchPlayer>& Player : Players)
		{
			if (Player.Value.Team == Team)
			{
				Names.Add(Player.Value.Name);
			}
		}
		return Names.IsEmpty() ? FString(TEXT("-")) : FString::Join(Names, TEXT(", "));
	}
}

AVersusMatch::AVersusMatch()
{
	PrimaryActorTick.bCanEverTick = true;
	// After the HMD has updated the camera, so the pose we send is this frame's.
	PrimaryActorTick.TickGroup = TG_PostPhysics;
	RemotePlayerClass = ARemotePlayer::StaticClass();

	static ConstructorHelpers::FObjectFinder<USoundBase> Taken(TEXT("/Game/Cyclops/Audio/SW_PlayerHit.SW_PlayerHit"));
	static ConstructorHelpers::FObjectFinder<USoundBase> Landed(TEXT("/Game/Cyclops/Audio/SW_Headshot.SW_Headshot"));
	static ConstructorHelpers::FObjectFinder<USoundBase> Kill(TEXT("/Game/Cyclops/Audio/SW_EnemyDeath.SW_EnemyDeath"));
	HitTakenSound = Taken.Object;
	HitLandedSound = Landed.Object;
	KillSound = Kill.Object;
}

UMatchSubsystem* AVersusMatch::GetMatch() const
{
	const UGameInstance* GameInstance = GetGameInstance();
	return GameInstance ? GameInstance->GetSubsystem<UMatchSubsystem>() : nullptr;
}

double AVersusMatch::Now() const
{
	return GetWorld()->GetTimeSeconds();
}

void AVersusMatch::Begin(const FString& Room, const FString& Name, EMatchTeam InTeam, AEnemySpawner* InSpawner)
{
	Spawner = InSpawner;
	UMatchSubsystem* Match = GetMatch();
	if (!Match)
	{
		return;
	}
	StatusHandle = Match->OnStatusChanged.AddUObject(this, &AVersusMatch::HandleStatusChanged);
	MessageHandle = Match->OnMessage.AddUObject(this, &AVersusMatch::HandleMessage);
	PlayerHandle = Match->OnPlayerChanged.AddUObject(this, &AVersusMatch::HandlePlayerChanged);
	Match->Join(Room, Name, InTeam);
}

void AVersusMatch::EndPlay(const EEndPlayReason::Type EndPlayReason)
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
	if (AEnemySpawner* HudSpawner = Spawner.Get())
	{
		HudSpawner->SetHudOverride(false);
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

EMatchStatus AVersusMatch::GetStatus() const
{
	const UMatchSubsystem* Match = GetMatch();
	return Match ? Match->GetStatus() : EMatchStatus::Offline;
}

bool AVersusMatch::IsInRoom() const
{
	const UMatchSubsystem* Match = GetMatch();
	return Match && Match->IsInRoom();
}

EMatchTeam AVersusMatch::GetTeam() const
{
	const UMatchSubsystem* Match = GetMatch();
	return Match ? Match->GetLocalTeam() : EMatchTeam::Red;
}

int32 AVersusMatch::GetTeamIndex() const
{
	return TeamIndexOf(GetTeam());
}

bool AVersusMatch::IsEnemy(int32 Id) const
{
	const UMatchSubsystem* Match = GetMatch();
	const FMatchPlayer* Player = Match ? Match->FindPlayer(Id) : nullptr;
	return Player && Player->Team != GetTeam();
}

bool AVersusMatch::IsHost() const
{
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

bool AVersusMatch::BothTeamsPresent() const
{
	const UMatchSubsystem* Match = GetMatch();
	if (!Match)
	{
		return false;
	}
	bool bPresent[2] = { false, false };
	bPresent[GetTeamIndex()] = true;
	for (const TPair<int32, FMatchPlayer>& Player : Match->GetPlayers())
	{
		bPresent[TeamIndexOf(Player.Value.Team)] = true;
	}
	return bPresent[0] && bPresent[1];
}

int32 AVersusMatch::GetRematchWaitingCount() const
{
	const UMatchSubsystem* Match = GetMatch();
	if (!Match)
	{
		return 0;
	}
	int32 Waiting = RematchRequests.Contains(Match->GetLocalId()) ? 0 : 1;
	for (const TPair<int32, FMatchPlayer>& Player : Match->GetPlayers())
	{
		Waiting += RematchRequests.Contains(Player.Key) ? 0 : 1;
	}
	return Waiting;
}

FString AVersusMatch::DescribeStatus() const
{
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
		const FString Ping = Match->GetRoundTripMs() >= 0.f ? FString::Printf(TEXT("   ping %.0f ms"), Match->GetRoundTripMs()) : FString();
		const FString You = TEXT("YOU");
		FString Text = FString::Printf(TEXT("Room %s%s\nRED: %s\nBLUE: %s"), *Match->GetRoom(), *Ping,
			*JoinTeam(Match->GetPlayers(), EMatchTeam::Red, GetTeam() == EMatchTeam::Red ? You : FString()),
			*JoinTeam(Match->GetPlayers(), EMatchTeam::Blue, GetTeam() == EMatchTeam::Blue ? You : FString()));
		if (!bRoundActive)
		{
			Text += TEXT("\nWaiting for players on both teams");
		}
		return Text;
	}
	case EMatchStatus::Error:
		return TEXT("Error: ") + Match->GetLastError();
	default:
		return TEXT("Offline");
	}
}

FString AVersusMatch::GetScoreLine() const
{
	return FString::Printf(TEXT("RED %d : %d BLUE"), TeamKills[0], TeamKills[1]);
}

FString AVersusMatch::GetResultTitle() const
{
	return TeamKills[0] > TeamKills[1] ? TEXT("RED WINS") : TeamKills[0] < TeamKills[1] ? TEXT("BLUE WINS") : TEXT("DRAW");
}

FString AVersusMatch::GetResultSubtitle() const
{
	const int32 Ours = TeamKills[GetTeamIndex()];
	const int32 Theirs = TeamKills[1 - GetTeamIndex()];
	return FString::Printf(TEXT("%s      %s"), Ours > Theirs ? TEXT("YOU WIN") : Ours < Theirs ? TEXT("YOU LOSE") : TEXT("DRAW"), *GetScoreLine());
}

FString AVersusMatch::GetKillerName() const
{
	const UMatchSubsystem* Match = GetMatch();
	const FMatchPlayer* Killer = Match ? Match->FindPlayer(KillerId) : nullptr;
	return Killer ? Killer->Name : FString(TEXT("the enemy"));
}

// ---- Connection / players ----

void AVersusMatch::HandleStatusChanged()
{
	SyncAvatars();
	if (!IsInRoom())
	{
		bRoundActive = false;
	}
	OnEvent.Broadcast(EVersusEvent::Status);
}

void AVersusMatch::HandlePlayerChanged(int32 Id, bool bJoined)
{
	SyncAvatars();
	if (bJoined && IsHost() && bRoundActive)
	{
		SendRound(TEXT("sync"), Id); // catch the newcomer up with the round in progress
	}
	RematchRequests.Remove(Id);
	OnEvent.Broadcast(EVersusEvent::Status);
}

void AVersusMatch::SyncAvatars()
{
	const UMatchSubsystem* Match = GetMatch();
	const TMap<int32, FMatchPlayer> Empty;
	const TMap<int32, FMatchPlayer>& Players = Match && Match->IsInRoom() ? Match->GetPlayers() : Empty;
	// Remove avatars of players who left.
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
	// Add avatars for new players.
	for (const TPair<int32, FMatchPlayer>& Player : Players)
	{
		if (Avatars.Contains(Player.Key) || !RemotePlayerClass)
		{
			continue;
		}
		FActorSpawnParameters Params;
		Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		ARemotePlayer* Avatar = GetWorld()->SpawnActor<ARemotePlayer>(RemotePlayerClass, FTransform::Identity, Params);
		if (Avatar)
		{
			Avatar->SetPlayerName(Player.Value.Name);
			Avatar->SetTeam(Player.Value.Team);
			Avatar->OnShot.AddUObject(this, &AVersusMatch::HandleAvatarShot, Player.Key);
			Avatars.Add(Player.Key, Avatar);
		}
	}
}

ARemotePlayer* AVersusMatch::FindAvatar(int32 Id) const
{
	const TObjectPtr<ARemotePlayer>* Avatar = Avatars.Find(Id);
	return Avatar ? Avatar->Get() : nullptr;
}

// ---- Round rules ----

void AVersusMatch::UpdateHost()
{
	if (!IsHost())
	{
		return;
	}
	const bool bBothTeams = BothTeamsPresent();
	if (!bRoundActive && !bRoundOver && bBothTeams)
	{
		StartRound(RoundTime);
		SendRound(TEXT("start")); // after StartRound: it sends the fresh timer and zero scores
	}
	else if (bRoundActive && !bBothTeams)
	{
		// A team emptied: stop and wait for players (a fresh round starts when both teams are back).
		bRoundActive = false;
		bRoundOver = false;
		SendRound(TEXT("wait"));
		OnEvent.Broadcast(EVersusEvent::Status);
	}
	else if (bRoundOver && bBothTeams && GetRematchWaitingCount() == 0)
	{
		StartRound(RoundTime);
		SendRound(TEXT("start")); // after StartRound: it sends the fresh timer and zero scores
	}
}

void AVersusMatch::SendRound(const TCHAR* Stage, int32 To) const
{
	const TSharedRef<FJsonObject> Round = MakeShared<FJsonObject>();
	Round->SetStringField(TEXT("s"), Stage);
	Round->SetNumberField(TEXT("time"), FMath::Max(0.0, RoundEndTime - Now()));
	Round->SetNumberField(TEXT("red"), TeamKills[0]);
	Round->SetNumberField(TEXT("blue"), TeamKills[1]);
	Round->SetBoolField(TEXT("over"), bRoundOver);
	if (To >= 0)
	{
		Round->SetNumberField(TEXT("to"), To);
	}
	Send(TEXT("round"), Round);
}

void AVersusMatch::StartRound(float TimeLeft)
{
	bRoundActive = true;
	bRoundOver = false;
	bDead = false;
	bWantRematch = false;
	RematchRequests.Reset();
	Health = MaxHealth;
	TeamKills[0] = TeamKills[1] = 0;
	RoundEndTime = Now() + TimeLeft;
	SpawnTime = Now();
	SetGunEnabled(true);
	for (TPair<int32, TObjectPtr<ARemotePlayer>>& Avatar : Avatars)
	{
		if (Avatar.Value)
		{
			Avatar.Value->SetDead(false); // everyone starts the round alive
		}
	}
	if (AEnemySpawner* HudSpawner = Spawner.Get())
	{
		HudSpawner->RespawnFreeRoam(GetTeamIndex(), {}); // our team's start
	}
	SendSimple(TEXT("spawn"));
	UE_LOG(LogVersus, Log, TEXT("Round started (%s), %.0f s"), *MatchTeamName(GetTeam()), TimeLeft);
	OnEvent.Broadcast(EVersusEvent::RoundStarted);
}

void AVersusMatch::EndRound()
{
	if (bRoundOver)
	{
		return;
	}
	bRoundOver = true;
	// The results menu is operated by buttons now, but the gun comes back so you're not left unarmed / hidden.
	SetGunEnabled(true);
	if (IsHost())
	{
		SendRound(TEXT("over"));
	}
	UE_LOG(LogVersus, Log, TEXT("Round over: %s (%s)"), *GetResultTitle(), *GetScoreLine());
	OnEvent.Broadcast(EVersusEvent::RoundOver);
}

void AVersusMatch::AddKillAgainst(EMatchTeam VictimTeam)
{
	++TeamKills[1 - TeamIndexOf(VictimTeam)];
}

void AVersusMatch::CheckForWinner()
{
	if (TeamKills[0] >= KillsToWin || TeamKills[1] >= KillsToWin)
	{
		EndRound();
	}
}

void AVersusMatch::RequestRematch()
{
	const UMatchSubsystem* Match = GetMatch();
	if (!bRoundOver || bWantRematch || !Match)
	{
		return;
	}
	bWantRematch = true;
	RematchRequests.Add(Match->GetLocalId());
	SendSimple(TEXT("rematch"));
	UpdateHost(); // the host may be the last to ask
	OnEvent.Broadcast(EVersusEvent::Status);
}

void AVersusMatch::TakeHit(float Damage, bool bHeadshot, int32 From)
{
	// The victim (us) decides: no damage between rounds, while dead, just after respawning, or from a teammate.
	if (!bRoundActive || bRoundOver || bDead || Now() < SpawnTime + SpawnProtection || !IsEnemy(From))
	{
		return;
	}
	Health = FMath::Max(0.f, Health - Damage);
	UGameplayStatics::PlaySound2D(this, HitTakenSound);
	if (APlayerController* PC = GetWorld()->GetFirstPlayerController())
	{
		// Both hands buzz (harder for a headshot), like being hit by an enemy.
		const float Amplitude = bHeadshot ? 1.f : 0.6f;
		PC->SetHapticsByValue(1.f, Amplitude, EControllerHand::Left);
		PC->SetHapticsByValue(1.f, Amplitude, EControllerHand::Right);
		FTimerHandle Stop;
		GetWorldTimerManager().SetTimer(Stop, FTimerDelegate::CreateWeakLambda(PC, [PC]()
		{
			PC->SetHapticsByValue(0.f, 0.f, EControllerHand::Left);
			PC->SetHapticsByValue(0.f, 0.f, EControllerHand::Right);
		}), 0.25f, false);
	}
	UE_LOG(LogVersus, Log, TEXT("Hit by #%d (%s, %.0f) -> %.0f HP"), From, bHeadshot ? TEXT("head") : TEXT("body"), Damage, Health);
	if (Health <= 0.f)
	{
		KillerId = From;
		Die();
	}
}

void AVersusMatch::Die()
{
	bDead = true;
	DeathTime = Now();
	AddKillAgainst(GetTeam());
	SetGunEnabled(false);
	const TSharedRef<FJsonObject> Died = MakeShared<FJsonObject>();
	Died->SetNumberField(TEXT("by"), KillerId);
	Send(TEXT("died"), Died);
	UE_LOG(LogVersus, Log, TEXT("We died (%s)"), *GetScoreLine());
	OnEvent.Broadcast(EVersusEvent::Died);
	CheckForWinner();
}

void AVersusMatch::Respawn()
{
	bDead = false;
	Health = MaxHealth;
	SpawnTime = Now();
	if (AEnemySpawner* HudSpawner = Spawner.Get())
	{
		HudSpawner->RespawnFreeRoam(GetTeamIndex(), GetEnemyLocations());
	}
	SetGunEnabled(true);
	SendSimple(TEXT("spawn"));
	OnEvent.Broadcast(EVersusEvent::Respawned);
}

TArray<FVector> AVersusMatch::GetEnemyLocations() const
{
	TArray<FVector> Enemies;
	for (const TPair<int32, TObjectPtr<ARemotePlayer>>& Avatar : Avatars)
	{
		if (Avatar.Value && !Avatar.Value->IsHidden() && IsEnemy(Avatar.Key))
		{
			Enemies.Add(Avatar.Value->GetActorLocation());
		}
	}
	return Enemies;
}

void AVersusMatch::SetGunEnabled(bool bEnabled)
{
	BindGun();
	if (AHandGun* Gun = BoundGun.Get())
	{
		Gun->SetCanFire(bEnabled);
		if (bEnabled)
		{
			Gun->Refill(); // new round / respawn: start with a full magazine
		}
	}
}

// ---- Tick ----

void AVersusMatch::BindGun()
{
	if (BoundGun.IsValid())
	{
		return;
	}
	// The first (only) gun in the world.
	if (TActorIterator<AHandGun> It(GetWorld()); It)
	{
		BoundGun = *It;
		GunShotHandle = It->OnShot.AddUObject(this, &AVersusMatch::HandleLocalShot);
	}
}

void AVersusMatch::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	BindGun(); // the gun can be spawned after the match
	UpdateHost();

	if (bRoundActive && !bRoundOver)
	{
		if (bDead && Now() >= DeathTime + RespawnDelay)
		{
			Respawn();
		}
		if (Now() >= RoundEndTime)
		{
			EndRound();
		}
	}
	UpdateHud();

	const double Wall = FPlatformTime::Seconds();
	if (Wall - LastPoseTime >= 1.0 / PoseRate)
	{
		LastPoseTime = Wall;
		SendPose();
	}
}

void AVersusMatch::UpdateHud()
{
	AEnemySpawner* HudSpawner = Spawner.Get();
	if (!HudSpawner)
	{
		return;
	}
	const FString Team = MatchTeamName(GetTeam());
	if (!bRoundActive)
	{
		HudSpawner->SetHudOverride(true, GetScoreLine(), Team + TEXT("   WAITING"));
		return;
	}
	const int32 Remaining = FMath::Max(0, FMath::CeilToInt(RoundEndTime - Now()));
	const FString Time = FString::Printf(TEXT("%d:%02d"), Remaining / 60, Remaining % 60);
	const FString Right = bRoundOver ? Team + TEXT("   ROUND OVER")
		: bDead ? FString::Printf(TEXT("%s   DOWN   %s"), *Team, *Time)
		: FString::Printf(TEXT("%s   HP %.0f   %s"), *Team, Health, *Time);
	HudSpawner->SetHudOverride(true, GetScoreLine(), Right, bDead || (!bRoundOver && Health <= LowHealth));
}

void AVersusMatch::SendPose()
{
	const APlayerController* PC = GetWorld()->GetFirstPlayerController();
	const APawn* Pawn = PC ? PC->GetPawn() : nullptr;
	const UCameraComponent* Camera = Pawn ? Pawn->FindComponentByClass<UCameraComponent>() : nullptr;
	const UMatchSubsystem* Match = GetMatch();
	if (!Match || !Match->IsPaired() || !Camera)
	{
		return;
	}
	const FRotator Rotation = Camera->GetComponentRotation();
	const TSharedRef<FJsonObject> Pose = MakeShared<FJsonObject>();
	Pose->SetNumberField(TEXT("tm"), FMath::RoundToDouble(FPlatformTime::Seconds() * 1000.0) / 1000.0);
	Pose->SetArrayField(TEXT("p"), ToJson(Camera->GetComponentLocation()));
	Pose->SetArrayField(TEXT("r"), ToJson(FVector(Rotation.Pitch, Rotation.Yaw, Rotation.Roll)));
	Send(TEXT("pose"), Pose);
}

// ---- Messages ----

void AVersusMatch::Send(const TCHAR* Type, const TSharedRef<FJsonObject>& Message) const
{
	if (UMatchSubsystem* Match = GetMatch())
	{
		Match->Send(Type, Message);
	}
}

void AVersusMatch::SendSimple(const TCHAR* Type) const
{
	Send(Type, MakeShared<FJsonObject>());
}

void AVersusMatch::HandleLocalShot(const FVector& Muzzle, const FVector& End)
{
	const TSharedRef<FJsonObject> Shot = MakeShared<FJsonObject>();
	Shot->SetArrayField(TEXT("a"), ToJson(Muzzle));
	Shot->SetArrayField(TEXT("b"), ToJson(End));
	Send(TEXT("shot"), Shot);
}

void AVersusMatch::HandleAvatarShot(float GunDamage, bool bHeadshot, int32 TargetId)
{
	// No friendly fire, nothing between rounds or while dead.
	if (!bRoundActive || bRoundOver || bDead || !IsEnemy(TargetId))
	{
		return;
	}
	// Versus uses its own damage (the gun's is tuned for enemies).
	const float Damage = bHeadshot ? HeadDamage : BodyDamage;
	UGameplayStatics::PlaySound2D(this, HitLandedSound, bHeadshot ? 1.f : 0.6f, bHeadshot ? 1.f : 1.3f);
	const TSharedRef<FJsonObject> Hit = MakeShared<FJsonObject>();
	Hit->SetNumberField(TEXT("to"), TargetId);
	Hit->SetNumberField(TEXT("d"), Damage);
	Hit->SetNumberField(TEXT("h"), bHeadshot ? 1 : 0);
	Send(TEXT("hit"), Hit);
	UE_LOG(LogVersus, Log, TEXT("We hit #%d (%s, %.0f)"), TargetId, bHeadshot ? TEXT("head") : TEXT("body"), Damage);
}

void AVersusMatch::HandleMessage(const FString& Type, int32 From, const TSharedRef<FJsonObject>& Message)
{
	const UMatchSubsystem* Match = GetMatch();
	if (!Match)
	{
		return;
	}
	ARemotePlayer* Avatar = FindAvatar(From);
	if (Type == TEXT("pose"))
	{
		FVector Location, Angles;
		double SenderTime = 0.0;
		if (Avatar && Message->TryGetNumberField(TEXT("tm"), SenderTime) && FromJson(Message, TEXT("p"), Location) && FromJson(Message, TEXT("r"), Angles))
		{
			Avatar->PushPose(SenderTime, Location, FRotator(Angles.X, Angles.Y, Angles.Z));
		}
	}
	else if (Type == TEXT("shot"))
	{
		FVector A, B;
		if (Avatar && FromJson(Message, TEXT("a"), A) && FromJson(Message, TEXT("b"), B))
		{
			Avatar->ShowShot(A, B);
		}
	}
	else if (Type == TEXT("hit"))
	{
		int32 To = -1;
		double Damage = BodyDamage;
		Message->TryGetNumberField(TEXT("to"), To);
		Message->TryGetNumberField(TEXT("d"), Damage);
		if (To == Match->GetLocalId())
		{
			TakeHit(static_cast<float>(Damage), Message->GetNumberField(TEXT("h")) > 0.0, From);
		}
	}
	else if (Type == TEXT("died"))
	{
		const FMatchPlayer* Victim = Match->FindPlayer(From);
		if (!Victim || !bRoundActive || bRoundOver)
		{
			return;
		}
		AddKillAgainst(Victim->Team);
		int32 By = -1;
		Message->TryGetNumberField(TEXT("by"), By);
		if (By == Match->GetLocalId())
		{
			UGameplayStatics::PlaySound2D(this, KillSound);
			UE_LOG(LogVersus, Log, TEXT("We killed %s (%s)"), *Victim->Name, *GetScoreLine());
		}
		if (Avatar)
		{
			Avatar->SetDead(true);
		}
		OnEvent.Broadcast(EVersusEvent::Score);
		CheckForWinner();
	}
	else if (Type == TEXT("spawn"))
	{
		if (Avatar)
		{
			Avatar->SetDead(false); // snap to their new position on the next pose
		}
	}
	else if (Type == TEXT("rematch"))
	{
		RematchRequests.Add(From);
		UpdateHost();
		OnEvent.Broadcast(EVersusEvent::Status);
	}
	else if (Type == TEXT("round"))
	{
		const FString Stage = Message->GetStringField(TEXT("s"));
		const float TimeLeft = static_cast<float>(Message->GetNumberField(TEXT("time")));
		int32 To = -1;
		Message->TryGetNumberField(TEXT("to"), To);
		if (Stage == TEXT("start"))
		{
			StartRound(TimeLeft);
		}
		else if (Stage == TEXT("sync") && To == Match->GetLocalId())
		{
			// Joined mid-round: play the rest of it with the current score.
			StartRound(TimeLeft);
			TeamKills[0] = static_cast<int32>(Message->GetNumberField(TEXT("red")));
			TeamKills[1] = static_cast<int32>(Message->GetNumberField(TEXT("blue")));
			if (Message->GetBoolField(TEXT("over")))
			{
				EndRound();
			}
		}
		else if (Stage == TEXT("over"))
		{
			// The host's word on the final score (in case a late message made ours differ).
			TeamKills[0] = static_cast<int32>(Message->GetNumberField(TEXT("red")));
			TeamKills[1] = static_cast<int32>(Message->GetNumberField(TEXT("blue")));
			EndRound();
		}
		else if (Stage == TEXT("wait"))
		{
			bRoundActive = false;
			bRoundOver = false;
			OnEvent.Broadcast(EVersusEvent::Status);
		}
	}
}
