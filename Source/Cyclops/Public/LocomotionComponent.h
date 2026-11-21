#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "LocomotionComponent.generated.h"

class UInputAction;
class UInputMappingContext;
struct FCollisionQueryParams;

/**
 * Smooth thumbstick walking + snap turn for the VR pawn (added at runtime by levels that want it, e.g. AStreetSpawner).
 *
 * Left stick walks relative to where the head is looking; right stick snap-turns around the head. Movement is a
 * collision sweep of a body-sized capsule under the HMD, sliding along walls and following the ground (steps/ramps),
 * so it works with the template pawn without a CharacterMovementComponent. Every frame the capsule is also pushed out
 * of any wall the player has physically leaned or stepped into (room-scale) by shifting the play space back, so the
 * head can never end up inside level geometry.
 *
 * While active, the template's own mapping context (teleport + left-stick snap turn) is swapped out for
 * IMC_Locomotion, and restored when the component is removed (the input subsystem survives level travel).
 */
class USoundBase;

UCLASS(ClassGroup = (Cyclops), meta = (BlueprintSpawnableComponent))
class CYCLOPS_API ULocomotionComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	ULocomotionComponent();

	/** Off while menus are open / the game is paused (turning stays available). */
	void SetMovementEnabled(bool bEnabled) { bMovementEnabled = bEnabled; }

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion", meta = (Units = "cm/s"))
	float MoveSpeed = 220.f;

	/** Speed while sprinting: click the move stick; sprint ends when the stick is let go. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion", meta = (Units = "cm/s"))
	float SprintSpeed = 400.f;

	/** Take-off speed of a jump (with JumpGravity: ~85 cm high, ~0.7 s in the air - clears an 80 cm crate). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion|Jump", meta = (Units = "cm/s"))
	float JumpSpeed = 500.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion|Jump", meta = (ClampMin = "100"))  // cm/s^2
	float JumpGravity = 1470.f;

	/** Played every SprintStride while sprinting on the ground (one picked at random; others hear theirs via ARemotePlayer). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion|Footsteps")
	TArray<TObjectPtr<USoundBase>> SprintFootstepSounds;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion|Footsteps", meta = (Units = "cm"))
	float SprintStride = 130.f;

	/** Take-off: an exhaled effort and a push-off scuff. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion|Footsteps")
	TObjectPtr<USoundBase> JumpSound;

	/** Touch-down after a jump or a drop; louder the faster you come down. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion|Footsteps")
	TObjectPtr<USoundBase> LandSound;

	/** Your own steps are quieter than other players' (you know you're running; it shouldn't drown them out). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion|Footsteps", meta = (ClampMin = "0"))
	float FootstepVolume = 0.35f;

	UFUNCTION(BlueprintPure, Category = "Locomotion")
	bool IsSprinting() const { return bSprinting; }

	UFUNCTION(BlueprintPure, Category = "Locomotion")
	bool IsAirborne() const { return bAirborne; }

	/** Starts a jump if standing on the ground and movement is enabled (the jump button calls this). */
	UFUNCTION(BlueprintCallable, Category = "Locomotion")
	void Jump();

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion", meta = (ClampMin = "0", ClampMax = "0.9"))
	float StickDeadzone = 0.2f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion", meta = (Units = "deg"))
	float SnapTurnAngle = 45.f;

	/** Stick deflection that triggers a snap turn; it must return below half this before the next one. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion", meta = (ClampMin = "0.1", ClampMax = "1"))
	float SnapTurnThreshold = 0.7f;

	/** Body capsule used for wall collision: the head is kept at least this far (horizontally) from walls. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion|Collision", meta = (Units = "cm"))
	float BodyRadius = 25.f;

	/** Ledges up to this high are stepped onto; anything taller blocks. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Locomotion|Collision", meta = (Units = "cm"))
	float StepHeight = 40.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Locomotion|Input")
	TObjectPtr<UInputMappingContext> LocomotionContext;

	/** Swapped out while this component is active (the template's teleport / snap turn). */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Locomotion|Input")
	TObjectPtr<UInputMappingContext> SuppressedContext;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Locomotion|Input")
	TObjectPtr<UInputAction> MoveAction;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Locomotion|Input")
	TObjectPtr<UInputAction> TurnAction;

	/** Left stick click. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Locomotion|Input")
	TObjectPtr<UInputAction> SprintAction;

	/** A. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Locomotion|Input")
	TObjectPtr<UInputAction> JumpAction;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

private:
	class UEnhancedInputLocalPlayerSubsystem* GetInputSubsystem() const;
	bool GetHead(FVector& OutLocation, FRotator& OutRotation) const;
	void Walk(const FVector2D& Stick, float DeltaTime, float Speed);
	/** Rises and falls during a jump; lands on the first walkable floor under the head. */
	void UpdateJump(float DeltaTime);
	/** Walkable floor under Point between TopZ and BottomZ (straight down). */
	bool TraceFloor(const FVector& Point, float TopZ, float BottomZ, float& OutFloorZ) const;
	void SnapTurn(float Direction);
	/** Shifts the play space so the body capsule under the head isn't inside any wall (room-scale leaning/walking). */
	void PushOutOfWalls();
	/** Centre of the body capsule: under the head, bottom just above step height so kerbs don't count as walls. */
	FVector BodyCenter(const FVector& Head, float FloorZ) const;
	/** Walkable floor under a point within a step of CurrentFloorZ (StepHeight up, MaxStepDown down). */
	bool FindFloor(const FVector& Point, float CurrentFloorZ, float& OutFloorZ) const;
	/** Query params ignoring the player and everything attached to them. */
	FCollisionQueryParams MakeQueryParams(FName Stat) const;

	/** Diagnostics: logs any change in the player's height that this component didn't make. */
	void CheckForExternalHeightChange();

	bool bMovementEnabled = false;
	float LastPawnZ = 0.f;
	bool bHasLastPawnZ = false;
	bool bTurnLatched = false;
	bool bContextsSwapped = false;
	bool bSprinting = false;
	bool bAirborne = false;
	bool bJumpHeld = false;
	float VerticalSpeed = 0.f;
	float AirTime = 0.f;
	float StrideDistance = 0.f;
	int32 LastFootstep = -1;
};
