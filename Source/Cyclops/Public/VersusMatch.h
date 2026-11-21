#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "VersusMatch.generated.h"

class AEnemySpawner;
class AHandGun;
class ARemotePlayer;
class FJsonObject;
class UMatchSubsystem;
class USoundBase;
enum class EMatchStatus : uint8;
enum class EMatchTeam : uint8;

/** What changed, for the menus (AGameFlowManager). */
enum class EVersusEvent : uint8
{
	Status,       // connection / players / rematch requests / round waiting changed
	Score,        // a kill happened
	Died,         // we were killed
	Respawned,    // we're back
	RoundStarted, // fresh round: scores 0, full health, at our team's start
	RoundOver,
};

DECLARE_MULTICAST_DELEGATE_OneParam(FOnVersusEvent, EVersusEvent);

/**
 * One Red vs Blue versus match on this headset (spawned by AGameFlowManager): joins a room on a team through
 * UMatchSubsystem, shows every other player as an ARemotePlayer in team colours, and runs the round rules.
 *
 * Authority, kept simple:
 *  - the SHOOTER decides whether a shot hit (what you saw counts) and sends the damage to its target;
 *  - the VICTIM owns its health, ignores teammates' hits, decides when it dies (naming the killer) and respawns;
 *  - every client counts team kills from the same "died" messages, so scores agree;
 *  - the HOST - the human who has been in the room longest - starts rounds (when both teams have someone, and for a
 *    rematch once everyone has asked), catches late joiners up, and confirms the end of a round.
 *
 * Messages (relayed with "from": sender id):
 *   pose     {tm: sender seconds, p: [x,y,z] head, r: [pitch,yaw,roll]}   PoseRate per second
 *   shot     {a: [x,y,z] muzzle, b: [x,y,z] end}                           tracer for the others
 *   hit      {to: id, d: damage, h: 1 if headshot}                         shooter -> victim
 *   died     {by: killer id}                                               a kill for the other team
 *   spawn    {}                                                            respawned (snap, don't slide)
 *   rematch  {}                                                            wants another round
 *   round    {s: start|sync|over|wait, time: seconds left, red, blue, to}  host -> everyone (sync: to a newcomer)
 */
UCLASS()
class CYCLOPS_API AVersusMatch : public AActor
{
	GENERATED_BODY()

public:
	AVersusMatch();

	/** Connects and joins Room as Name on Team. Spawner places the player and carries the HUD text. */
	void Begin(const FString& Room, const FString& Name, EMatchTeam InTeam, AEnemySpawner* InSpawner);

	/** Ask for another round after one has ended; the host starts it once everyone has asked. */
	void RequestRematch();

	EMatchStatus GetStatus() const;
	bool IsInRoom() const;
	EMatchTeam GetTeam() const;
	/** 0 = Red, 1 = Blue (start positions, scores). */
	int32 GetTeamIndex() const;
	bool IsRoundActive() const { return bRoundActive; }
	bool IsRoundOver() const { return bRoundOver; }
	bool IsDead() const { return bDead; }
	bool WantsRematch() const { return bWantRematch; }
	/** Players (including us) who haven't asked for a rematch yet. */
	int32 GetRematchWaitingCount() const;

	/** Connection / players line for the menu. */
	FString DescribeStatus() const;
	/** "RED 3 : 2 BLUE" */
	FString GetScoreLine() const;
	/** "RED WINS" / "BLUE WINS" / "DRAW" */
	FString GetResultTitle() const;
	/** "YOU WIN" / "YOU LOSE" / "DRAW" + the score. */
	FString GetResultSubtitle() const;
	FString GetKillerName() const;

	FOnVersusEvent OnEvent;

	// ---- Rules ----

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Versus|Rules", meta = (ClampMin = "1"))
	float MaxHealth = 100.f;

	/** Damage our hits do (sent to the victim). 4 body shots or 2 headshots at 100 HP. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Versus|Rules", meta = (ClampMin = "0"))
	float BodyDamage = 25.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Versus|Rules", meta = (ClampMin = "0"))
	float HeadDamage = 50.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Versus|Rules", meta = (ClampMin = "0", Units = "s"))
	float RespawnDelay = 3.f;

	/** After respawning, hits are ignored for this long (no dying the moment you reappear). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Versus|Rules", meta = (ClampMin = "0", Units = "s"))
	float SpawnProtection = 1.5f;

	/** Team kills to win a round. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Versus|Rules", meta = (ClampMin = "1"))
	int32 KillsToWin = 10;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Versus|Rules", meta = (ClampMin = "10", Units = "s"))
	float RoundTime = 300.f;

	/** Health at or below this reads red on the HUD. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Versus|Rules", meta = (ClampMin = "0"))
	float LowHealth = 30.f;

	// ---- Network / presentation ----

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Versus", meta = (ClampMin = "5", ClampMax = "60"))
	float PoseRate = 30.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Versus")
	TSubclassOf<ARemotePlayer> RemotePlayerClass;

	/** Played when someone hits us. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Versus")
	TObjectPtr<USoundBase> HitTakenSound;

	/** Played when we hit someone (confirmation). */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Versus")
	TObjectPtr<USoundBase> HitLandedSound;

	/** Played when we kill someone. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Versus")
	TObjectPtr<USoundBase> KillSound;

protected:
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void Tick(float DeltaSeconds) override;

private:
	UMatchSubsystem* GetMatch() const;
	void Send(const TCHAR* Type, const TSharedRef<FJsonObject>& Message) const;
	void SendSimple(const TCHAR* Type) const;
	void SendRound(const TCHAR* Stage, int32 To = -1) const;
	void HandleStatusChanged();
	void HandlePlayerChanged(int32 Id, bool bJoined);
	void HandleMessage(const FString& Type, int32 From, const TSharedRef<FJsonObject>& Message);
	void HandleLocalShot(const FVector& Muzzle, const FVector& End);
	void HandleAvatarShot(float GunDamage, bool bHeadshot, int32 TargetId);
	void SyncAvatars();
	ARemotePlayer* FindAvatar(int32 Id) const;
	bool IsEnemy(int32 Id) const;
	/** The human who has been in the room longest (lowest id) runs the rounds. */
	bool IsHost() const;
	/** Both teams have at least one player (us included). */
	bool BothTeamsPresent() const;
	void UpdateHost();
	void TakeHit(float Damage, bool bHeadshot, int32 From);
	void Die();
	void Respawn();
	void StartRound(float TimeLeft);
	void EndRound();
	void AddKillAgainst(EMatchTeam VictimTeam);
	void CheckForWinner();
	void SendPose();
	void UpdateHud();
	void BindGun();
	void SetGunEnabled(bool bEnabled);
	TArray<FVector> GetEnemyLocations() const;
	double Now() const;

	UPROPERTY(Transient)
	TMap<int32, TObjectPtr<ARemotePlayer>> Avatars;

	TWeakObjectPtr<AEnemySpawner> Spawner;
	TWeakObjectPtr<AHandGun> BoundGun;
	FDelegateHandle StatusHandle;
	FDelegateHandle MessageHandle;
	FDelegateHandle PlayerHandle;
	FDelegateHandle GunShotHandle;
	double LastPoseTime = 0.0;

	// Round state.
	float Health = 0.f;
	int32 TeamKills[2] = { 0, 0 };   // Red, Blue
	double RoundEndTime = 0.0;
	double DeathTime = 0.0;
	double SpawnTime = 0.0;
	int32 KillerId = -1;
	TSet<int32> RematchRequests;     // player ids (ours included) that asked for the next round
	bool bRoundActive = false;
	bool bRoundOver = false;
	bool bDead = false;
	bool bWantRematch = false;
};
