#pragma once

#include "CoreMinimal.h"
#include "UObject/Interface.h"
#include "CyclopsEnemy.generated.h"

class AEnemySpawner;

UINTERFACE(MinimalAPI, meta = (CannotImplementInterfaceInBlueprint))
class UCyclopsEnemy : public UInterface
{
	GENERATED_BODY()
};

/**
 * What AEnemySpawner needs from any enemy it spawns (flying bats, walking humanoids, ...).
 * Enemies report kills / hits back through AEnemySpawner::NotifyEnemyKilled / NotifyEnemyReachedPlayer.
 */
class CYCLOPS_API ICyclopsEnemy
{
	GENERATED_BODY()

public:
	/** Called by the spawner right after spawning. Speed is the spawner's current difficulty speed (cm/s). */
	virtual void InitEnemy(AEnemySpawner* InSpawner, float InSpeed) = 0;

	/** Freeze in place (game paused): no movement, no damage, sounds paused. */
	virtual void SetFrozen(bool bInFrozen) = 0;

	/** Dead enemies no longer count towards the spawner's alive limit. */
	virtual bool IsDead() const = 0;

	// ---- Co-op (AHordeSpawner): the host runs the real enemies, everyone else sees puppets of them ----

	/**
	 * Call between SpawnActorDeferred and FinishSpawning: no AI, no attacks, no score; moved every frame with
	 * SetPuppetPose, and hits are reported with AEnemySpawner::NotifyPuppetHit instead of being applied.
	 */
	virtual void MakePuppet() = 0;
	virtual bool IsPuppet() const = 0;

	/** Puppet: this frame's pose (interpolated from the host's snapshots) and what the host's enemy is doing. */
	virtual void SetPuppetPose(const FVector& Location, float Yaw, uint8 Action) = 0;

	/** What this (real) enemy is doing, for its puppets: 0 moving, 1 striking, 2 winding up a throw. */
	virtual uint8 GetNetAction() const = 0;

	/** Puppet: the host says it died (falls apart like a real death, but scores nothing here). */
	virtual void KillPuppet(const FVector& ShotDirection, bool bHeadshot) = 0;
};
