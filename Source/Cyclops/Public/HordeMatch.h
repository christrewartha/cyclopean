#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "HordeMatch.generated.h"

class AHandGun;
class AHordeSpawner;
class ARemotePlayer;
class FJsonObject;
class UMatchSubsystem;
class USoundBase;
enum class EMatchStatus : uint8;

/** Where the game is. */
enum class EHordeStage : uint8
{
	Lobby,  // online: waiting for the host to start
	Fight,  // a wave is on
	Break,  // between waves (Wave 0 = the countdown before the first)
	Over,   // everyone went down
};

/** What changed, for the menus (AGameFlowManager). */
enum class EHordeEvent : uint8
{
	Status,       // connection / players / lobby changed
	Started,      // a game started (or we joined one in progress): at our post, menus away
	WaveStarted,
	WaveCleared,
	Down,         // we went down
	Up,           // we're back (next wave)
	Over,         // everyone is down
};

DECLARE_MULTICAST_DELEGATE_OneParam(FOnHordeEvent, EHordeEvent);

/**
 * One HORDE game on this headset (spawned by AGameFlowManager): co-op wave survival, alone or online with up to three
 * others (a relay room in "horde" mode, everyone on one team). The enemy side lives in AHordeSpawner.
 *
 * Authority, kept simple:
 *  - the HOST (alone: us; online: the human who has been in the room longest) runs the waves and the real enemies,
 *    sends their poses, kills, rocks and the wave state, and sends damage to whoever its enemies reach;
 *  - every player owns their HEALTH: takes the host's "hurt", goes down at zero and says so; down players come back
 *    at the start of the next wave; when nobody is standing the host ends the game;
 *  - a client's hit on a puppet goes to the host, whose real enemy takes it (and the kill is credited back).
 * If the host leaves, the next one takes over and restarts the current wave with real enemies.
 *
 * Messages (relayed with "from": sender id):
 *   pose  {tm, p, r}                            head pose, as versus (avatars are ARemotePlayer)
 *   shot  {a, b}                                tracer
 *   hp    {h: health, dn: 1 if down}            our health changed
 *   eh    {i: enemy id, d: damage, o: [impact - enemy], v: [shot direction]}   client -> host
 *   hs    {tm: host clock, e: [id, kind, x, y, z, yaw, action, ...]}         host, SnapshotRate a second
 *   hk    {i, v: [direction], h: headshot, by: shooter id}                   host: enemy killed
 *   hr    {a: [start], v: [velocity]}           host: a thrower let go of a rock
 *   hurt  {to, d}                               host: an enemy reached player "to"
 *   hw    {s: stage, w: wave, tl: break seconds left, r: enemies left, sc: score, k: kills}   host, on change + 1 Hz
 */
UCLASS()
class CYCLOPS_API AHordeMatch : public AActor
{
	GENERATED_BODY()

public:
	AHordeMatch();

	/** Room empty = alone (no connection, starts straight away); else joins Room in horde mode as Name. */
	void Begin(const FString& Room, const FString& Name, AHordeSpawner* InSpawner);

	/** Host: start (from the lobby) or play again (after game over). */
	void RequestStart();

	/** Menu open: online the fight goes on (we just stop walking); alone the game pauses. */
	void SetMenuOpen(bool bOpen);

	bool IsOnline() const { return bOnline; }
	bool IsHost() const;
	EMatchStatus GetStatus() const;
	EHordeStage GetStage() const { return Stage; }
	int32 GetWave() const { return Wave; }
	int32 GetScore() const { return Score; }
	int32 GetTeamKills() const { return TeamKills; }
	int32 GetOurKills() const { return OurKills; }
	bool IsDown() const { return bDown; }
	/** Players in the game, us included. */
	int32 GetPlayerCount() const;

	/** Lobby / pause text: room, players, who's host. */
	FString DescribeStatus() const;
	/** Game over text: wave reached, score, kills. */
	FString DescribeResult() const;

	FOnHordeEvent OnEvent;

	// ---- Called by AHordeSpawner ----

	/** Host: enemy Id was killed by ShooterId (-1 = us). */
	void HandleEnemyKilled(int32 Id, const FVector& Direction, bool bHeadshot, int32 ShooterId);
	/** Damage to a player: TargetId -1 = us, else sent to them. */
	void DamagePlayer(int32 TargetId, float Damage);
	/** Client: we hit the host's enemy Id. */
	void SendEnemyHit(int32 Id, float Damage, const FVector& Offset, const FVector& Direction);
	/** Host: a thrower let go of a rock. */
	void SendRock(const FVector& Start, const FVector& Velocity);

	// ---- Rules ----

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Rules", meta = (ClampMin = "1"))
	float MaxHealth = 100.f;

	/** Health at or below this reads red on the HUD. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Rules")
	float LowHealth = 35.f;

	/** Countdown before wave 1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Rules", meta = (Units = "s"))
	float FirstBreak = 6.f;

	/** Breather between waves (later: the shop). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Rules", meta = (Units = "s"))
	float BreakTime = 12.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Rules")
	int32 PointsPerKill = 100;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Rules")
	int32 HeadshotBonus = 50;

	/** x the wave number, for clearing it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Rules")
	int32 WaveClearBonus = 250;

	// ---- Network / presentation ----

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Network", meta = (ClampMin = "5", ClampMax = "60"))
	float PoseRate = 30.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Network", meta = (ClampMin = "2", ClampMax = "30"))
	float SnapshotRate = 10.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Horde")
	TObjectPtr<USoundBase> HitTakenSound;

	/** New wave / cleared. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Horde")
	TObjectPtr<USoundBase> WaveSound;

protected:
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void Tick(float DeltaSeconds) override;

private:
	UMatchSubsystem* GetMatch() const;
	int32 GetLocalId() const;
	void Send(const TCHAR* Type, const TSharedRef<FJsonObject>& Message) const;
	void SendWaveState();
	void SendHealth() const;
	void HandleStatusChanged();
	void HandlePlayerChanged(int32 Id, bool bJoined);
	void HandleMessage(const FString& Type, int32 From, const TSharedRef<FJsonObject>& Message);
	void HandleLocalShot(const FVector& Muzzle, const FVector& End);
	void ApplyWaveState(const TSharedRef<FJsonObject>& Message);
	void SyncAvatars();
	void BindGun();
	void SetGunEnabled(bool bEnabled);
	/** Our post: our place among the players by id (everyone works out the same order). */
	int32 GetSlot() const;
	/** Host: ownership of the enemies follows who's host. */
	void UpdateAuthority();
	void TickHost();
	void UpdateTargets();
	int32 CountStanding() const;
	void StartGame();
	void StartWave(int32 NewWave);
	void ClearWave();
	void EndGame();
	void EnterGame();
	void TakeHit(float Damage);
	void GoDown();
	void ComeBack(bool bPlaceAtPost);
	void SendPose();
	void UpdateHud();
	void PlaySound(USoundBase* Sound, float Volume = 1.f) const;
	double Now() const;

	UPROPERTY(Transient)
	TMap<int32, TObjectPtr<ARemotePlayer>> Avatars;

	TWeakObjectPtr<AHordeSpawner> Spawner;
	TWeakObjectPtr<AHandGun> BoundGun;
	FDelegateHandle StatusHandle;
	FDelegateHandle MessageHandle;
	FDelegateHandle PlayerHandle;
	FDelegateHandle GunShotHandle;

	bool bOnline = false;
	bool bWasHost = false;
	bool bInGame = false;        // placed at our post and playing (Fight / Break / Over)
	bool bMenuOpen = false;
	EHordeStage Stage = EHordeStage::Lobby;
	int32 Wave = 0;
	int32 Score = 0;
	int32 TeamKills = 0;
	int32 OurKills = 0;
	int32 EnemiesLeft = 0;       // clients: from the host's wave state
	double BreakEndTime = 0.0;   // game time (paused time is added on when alone)
	double PausedAt = 0.0;
	float Health = 0.f;
	bool bDown = false;
	TSet<int32> DownIds;         // other players who are down
	double LastPoseTime = 0.0;
	double LastSnapshotTime = 0.0;
	double LastWaveSendTime = 0.0;
};
