#pragma once

#include "CoreMinimal.h"
#include "StreetSpawner.h"
#include "HordeSpawner.generated.h"

class AHordeMatch;
class FJsonValue;

/** Someone other than the local player that the host's enemies can go for (a remote player still standing). */
struct FHordeTarget
{
	int32 Id = -1;
	FVector Head = FVector::ZeroVector;
	float ViewYaw = 0.f;
};

/**
 * The enemy side of HORDE (co-op wave survival, see AHordeMatch): players hold a compound, enemies come in waves
 * from markers out in the wasteland.
 *
 * On the HOST (or playing alone) the enemies are real: walkers, throwers and bats spawned wave by wave, going for the
 * nearest player standing - local or remote. Each gets a network id; the match sends their poses (WriteSnapshot) ten
 * times a second. Everyone else sees PUPPETS of them (ICyclopsEnemy::MakePuppet), interpolated from those snapshots
 * (ReadSnapshot). A puppet that's shot reports the hit to the match, which sends it to the host, which applies it to
 * the real enemy (DamageNetEnemy); deaths come back the same way (KillNetEnemy).
 *
 * Level markers (by actor tag, e.g. Target Points):
 *  - HordeSpawnTag: where enemies come in (on the navmesh, outside the defences).
 *  - HordePostTag: where players start / come back, facing out (first = slot 0). Without any: around this actor.
 */
UCLASS()
class CYCLOPS_API AHordeSpawner : public AStreetSpawner
{
	GENERATED_BODY()

public:
	AHordeSpawner();

	// ---- Driven by AHordeMatch ----

	void SetMatch(AHordeMatch* InMatch) { Match = InMatch; }

	/** A horde game here starts: free roam (walking) on, the run "active" (so rocks fly), no enemies yet. */
	void BeginHorde();
	/** Back to the menu: enemies gone, walking off. */
	void EndHorde();

	/** Host: real enemies, spawned here. Client: puppets of the host's. Switching clears the other kind. */
	void SetAuthority(bool bInHost);
	bool HasAuthority() const { return bHost; }

	/** Host: spawn wave Wave's enemies (more with more players). */
	void StartWave(int32 Wave, int32 PlayerCount);
	/** Host: no more spawning (game over). */
	void StopWave();
	/** All enemies (real or puppets) and rocks gone. */
	void ClearEnemies();
	/** Host: still to spawn + alive this wave. */
	int32 GetEnemiesLeft() const;
	bool IsWaveCleared() const { return bWaveRunning && GetEnemiesLeft() == 0; }

	/** Puts the local player at their post (slot = order in the room), facing out. */
	void PlacePlayerAtPost(int32 Slot);

	/** Host: the remote players standing (the local player counts while bLocalTargetable). */
	void SetRemoteTargets(const TArray<FHordeTarget>& Targets) { RemoteTargets = Targets; }
	void SetLocalTargetable(bool bTargetable) { bLocalTargetable = bTargetable; }

	/** Host: every live enemy as numbers [id, kind, x, y, z, yaw, action, ...]. */
	void WriteSnapshot(TArray<TSharedPtr<FJsonValue>>& Out) const;
	/** Client: a host snapshot (SenderTime = host clock, seconds). Spawns puppets for new ids, drops vanished ones. */
	void ReadSnapshot(double SenderTime, const TArray<TSharedPtr<FJsonValue>>& Values);
	/** Client: the host's enemy Id died. */
	void KillNetEnemy(int32 Id, const FVector& ShotDirection, bool bHeadshot);
	/** Host: a client hit enemy Id. Offset = impact point relative to the enemy (so headshots come out the same). */
	void DamageNetEnemy(int32 Id, float Damage, const FVector& Offset, const FVector& ShotDirection, int32 ShooterId);
	/** Client: the host's thrower let go of a rock. It only hurts us if it hits us. */
	void SpawnNetRock(const FVector& Start, const FVector& Velocity);
	/** Network id of a (real or puppet) enemy, -1 if it isn't one of ours. */
	int32 FindNetId(const AActor* Enemy) const;

	// ---- AEnemySpawner ----

	virtual bool GetEnemyTarget(const FVector& From, FVector& OutHead, float& OutViewYaw) const override;
	virtual void NotifyEnemyKilled(AActor* Enemy, bool bOneShot, bool bHeadshot = false) override;
	virtual void NotifyEnemyReachedPlayer(AActor* Enemy) override;
	virtual void NotifyPuppetHit(AActor* Enemy, float Damage, const FVector& ImpactPoint, const FVector& ShotDirection) override;
	virtual void NotifyRockThrown(const FVector& Start, const FVector& Velocity) override;
	virtual void RespawnFreeRoam(int32 Slot, const TArray<FVector>& Enemies) override { PlacePlayerAtPost(Slot); }

	// ---- Markers ----

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Horde|Markers")
	FName HordeSpawnTag = TEXT("HordeSpawn");

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Horde|Markers")
	FName HordePostTag = TEXT("HordePost");

	// ---- Waves ----

	/** Enemies in wave 1 for one player; each wave adds EnemiesPerWave. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (ClampMin = "1"))
	int32 FirstWaveEnemies = 6;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (ClampMin = "0"))
	int32 EnemiesPerWave = 3;

	/** Each extra player adds this fraction of the one-player wave size. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (ClampMin = "0"))
	float EnemiesPerExtraPlayer = 0.6f;

	/** Alive at once: base + one per wave + per extra player, up to the cap (keeps snapshots and the Quest happy). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (ClampMin = "1"))
	int32 BaseMaxAlive = 4;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (ClampMin = "0"))
	int32 MaxAlivePerExtraPlayer = 2;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (ClampMin = "1"))
	int32 HordeMaxAliveCap = 20;

	/** Seconds between spawns in wave 1; each wave takes WaveIntervalStep off, down to MinSpawnInterval. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (Units = "s"))
	float WaveSpawnInterval = 2.2f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (Units = "s"))
	float WaveIntervalStep = 0.12f;

	/** Walker speed in wave 1 (+ WaveSpeedStep a wave, up to MaxEnemySpeed). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (Units = "cm/s"))
	float WaveEnemySpeed = 170.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (Units = "cm/s"))
	float WaveSpeedStep = 14.f;

	/** Throwers from this wave on; chance per spawn grows by ThrowerChancePerWave (capped at ThrowerChance). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (ClampMin = "1"))
	int32 ThrowerFromWave = 2;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (ClampMin = "0", ClampMax = "1"))
	float ThrowerChancePerWave = 0.06f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (ClampMin = "1"))
	int32 BatFromWave = 3;

	/** Bats appear this high above their spawn marker (over the walls). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (Units = "cm"))
	FVector2D HordeBatHeight = FVector2D(550.f, 800.f);

	/** Never spawn closer than this to any player. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Waves", meta = (Units = "cm"))
	float MinPlayerDistance = 1500.f;

	// ---- Damage to players (out of AHordeMatch::MaxHealth) ----

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Damage")
	float WalkerDamage = 34.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Damage")
	float BatDamage = 20.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Damage")
	float RockDamage = 25.f;

	// ---- Network ----

	/** Puppets play this far behind the newest snapshot (absorbs jitter between 10 Hz snapshots). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Horde|Network", meta = (Units = "s"))
	float PuppetDelay = 0.15f;

protected:
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;
	virtual void OnRunStopped() override;
	/** Solo only (online the fight goes on): enemies freeze, spawning holds. */
	virtual void OnPausedChanged(bool bPaused) override;

private:
	enum class EKind : uint8 { Walker, Thrower, Bat };

	struct FSnapshot
	{
		double Time = 0.0; // host clock
		FVector Location = FVector::ZeroVector;
		float Yaw = 0.f;
		uint8 Action = 0;
	};

	struct FNetEnemy
	{
		TWeakObjectPtr<AActor> Actor;
		EKind Kind = EKind::Walker;
		TArray<FSnapshot> Snapshots; // puppets only, oldest first
		double LastSeen = 0.0;       // puppets: local time of the last snapshot that had it
	};

	void GatherHordeMarkers();
	void TickSpawning(float DeltaSeconds);
	void TickPuppets();
	bool SpawnOne();
	EKind PickKind() const;
	UClass* ClassOf(EKind Kind) const;
	bool PickHordeSpawn(EKind Kind, FVector& OutLocation, FRotator& OutRotation) const;
	AActor* SpawnEnemy(EKind Kind, const FVector& Location, const FRotator& Rotation, bool bPuppet);
	int32 CountAlive(EKind Kind) const;
	/** Heads of everyone the enemies can go for (id -1 = the local player). */
	void GatherTargets(TArray<FHordeTarget>& Out) const;
	const FHordeTarget* NearestTarget(const TArray<FHordeTarget>& Targets, const FVector& From) const;
	float SpeedFor(EKind Kind) const;

	TWeakObjectPtr<AHordeMatch> Match;
	TArray<FVector> HordeSpawns;
	TArray<FTransform> Posts;
	TMap<int32, FNetEnemy> NetEnemies;
	TSet<int32> DeadIds;          // puppets: killed ids (a late snapshot mustn't bring them back)
	TArray<FHordeTarget> RemoteTargets;
	bool bLocalTargetable = true;
	bool bHost = true;
	bool bWaveRunning = false;
	int32 CurrentWave = 0;
	int32 ToSpawn = 0;
	int32 WaveMaxAlive = 0;
	float SpawnInterval = 2.f;
	float SpawnCountdown = 0.f;
	int32 NextNetId = 1;
	int32 PendingShooterId = -1;  // host: who's hitting the enemy being damaged right now (-1 = the local player)
	double ClockOffset = 0.0;     // client: our clock - host clock, from the fastest snapshot
	bool bHasClockOffset = false;
};
