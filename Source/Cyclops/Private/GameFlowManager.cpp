#include "GameFlowManager.h"

#include "Camera/PlayerCameraManager.h"
#include "Components/StaticMeshComponent.h"
#include "Components/TextRenderComponent.h"
#include "CyclopsSaveGame.h"
#include "Engine/DamageEvents.h"
#include "Engine/GameInstance.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EnemySpawner.h"
#include "HandGun.h"
#include "MatchSubsystem.h"
#include "VersusMatch.h"
#include "HordeMatch.h"
#include "HordeSpawner.h"
#include "EngineUtils.h"
#include "OpticBlastComponent.h"
#include "EnhancedInputComponent.h"
#include "EnhancedInputSubsystems.h"
#include "EnhancedPlayerInput.h"
#include "Engine/LocalPlayer.h"
#include "InputMappingContext.h"
#include "GameFramework/PlayerController.h"
#include "InputAction.h"
#include "Kismet/GameplayStatics.h"
#include "LeaderboardSubsystem.h"
#include "Materials/MaterialInterface.h"
#include "TimerManager.h"
#include "UObject/ConstructorHelpers.h"

namespace
{
	// Menu faces the player along +X (text renders towards +X). +Y is the player's left, Z up.
	constexpr int32 MaxButtons = 8;
	const float ButtonZ = -12.f;
	const FVector2D ButtonSize(60.f, 19.f);
	const float ButtonDepth = 0.04f; // hit volume thickness (x 100 cm cube)

	// Standard three-button row: centre, left, right.
	const FVector2D RowCentre(0.f, ButtonZ);
	const FVector2D RowLeft(72.f, ButtonZ);
	const FVector2D RowRight(-72.f, ButtonZ);

	// Menu pages are a column of buttons (navigated with the stick).
	const FVector2D ColumnButtonSize(84.f, 15.f);
	constexpr float ColumnTopZ = 8.f;
	constexpr float ColumnStep = 19.f;
	FVector2D Column(int32 Row) { return FVector2D(0.f, ColumnTopZ - ColumnStep * Row); }
	// The main menu has five rows: a little tighter.
	const FVector2D MainButtonSize(84.f, 14.f);
	FVector2D MainColumn(int32 Row) { return FVector2D(0.f, 10.f - 16.5f * Row); }
	// Team picker: two columns (Red on the player's left), Back underneath.
	const FVector2D TeamButtonSize(70.f, 15.f);
	const FVector2D RedPosition(42.f, -6.f);
	const FVector2D BluePosition(-42.f, -6.f);

	// Navigation: stick past NavPress moves the highlight; it must drop under NavRelease (or wait for the repeat).
	constexpr float NavPress = 0.6f;
	constexpr float NavRelease = 0.3f;
	constexpr float NavFirstRepeat = 0.45f;
	constexpr float NavRepeat = 0.2f;

	/** Levels offered by the menu. The Arena is solo only (you stand still, so nothing to explore). */
	struct FMenuLevel
	{
		const TCHAR* Label;
		const TCHAR* Path;     // package path
		const TCHAR* MapName;  // to recognise the current level (PIE prefixes the package name)
		bool bSolo;
		bool bVersus;
		bool bExplore;
		bool bHorde;    // co-op waves (needs an AHordeSpawner)
	};
	const FMenuLevel MenuLevels[] = {
		{ TEXT("ARENA"), TEXT("/Game/Cyclops/Maps/L_Arena"), TEXT("L_Arena"), true, false, false, false },
		{ TEXT("STREETS"), TEXT("/Game/Cyclops/Maps/L_Streets"), TEXT("L_Streets"), true, true, true, false },
		{ TEXT("KASBAH"), TEXT("/Game/Cyclops/Maps/L_Kasbah"), TEXT("L_Kasbah"), true, true, true, false },
		{ TEXT("OUTPOST"), TEXT("/Game/Cyclops/Maps/L_Outpost"), TEXT("L_Outpost"), false, false, false, true },
	};

	/** URL option: arrived from another level's VERSUS menu, open the room code editor straight away. */
	const TCHAR* VersusOption = TEXT("versus");
	/** URL option: arrived from another level's EXPLORE menu, start exploring straight away. */
	const TCHAR* ExploreOption = TEXT("explore");
	/** URL options: arrived from another level's HORDE menu - start alone straight away / open the room code editor. */
	const TCHAR* HordeOption = TEXT("horde");
	const TCHAR* HordeOnlineOption = TEXT("hordeonline");

	// Background panel.
	const FVector PanelCentre(-3.f, 0.f, 6.f);
	const FVector2D PanelSize(215.f, 150.f); // top edge at z 81; tall enough for the main menu's five buttons

	// Initials / room code editor: three letter buttons (stick up/down changes the highlighted one), OK underneath.
	const float LetterSpacing = 34.f;
	const float LetterZ = 12.f;
	const FVector2D LetterButtonSize(28.f, 26.f);
	const FVector2D OkPosition(0.f, -26.f);
	const FVector2D OkSize(50.f, 15.f);
	const TCHAR* InitialsCharset = TEXT("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");

	// Leaderboard panel: hinged off the main panel's right edge and turned in towards the player.
	const FVector LeaderboardLocation(21.f, -153.f, 20.f);
	const float LeaderboardYaw = 30.f;
	const FVector2D LeaderboardSize(95.f, 122.f);
	const float LeaderboardRowSize = 7.f;

	// Menu placement around walls (PlaceInFrontOfPlayer).
	const float MenuCandidateYaws[] = { 0.f, -30.f, 30.f, -60.f, 60.f, -90.f, 90.f, -135.f, 135.f, 180.f };
	const FVector MenuFootprintHalfExtent(15.f, 180.f, 70.f); // main panel + the angled leaderboard panel, with margin
	constexpr float MenuClearance = 40.f;  // free space wanted beyond the menu
	constexpr float MenuSightRadius = 15.f;
	constexpr float MinMenuDistance = 120.f;
	constexpr float MinAheadMenuDistance = 170.f; // straight ahead but closer beats turning the menu off to the side

	/** URL option set when arriving via a level choice: skip the menu and start. */
	const TCHAR* StartOption = TEXT("start");

	// Title graphic: bat floats above the panel, zapped by a beam from the upper left.
	const FVector GraphicBatLocation(6.f, -28.f, 112.f);
	const FVector GraphicBeamStart(6.f, 100.f, 84.f);
	const float GraphicBatScale = 0.42f;
	const float GraphicBeamRadius = 1.3f;

	// Engine plane is 100x100 in XY with +Z normal; pitch -90 stands it up facing +X with local X vertical.
	const FRotator PlaneFacingPlayer(-90.f, 0.f, 0.f);

	/** Rounded-rect shape for M_MenuPanel via custom primitive data. */
	void SetPanelShape(UStaticMeshComponent* Plane, const FVector2D& Size, float Radius, const FLinearColor& Fill, const FLinearColor& Rim, float Glow)
	{
		Plane->SetRelativeScale3D(FVector(Size.Y / 100.f, Size.X / 100.f, 1.f));
		Plane->SetCustomPrimitiveDataFloat(0, Size.Y); // SizeU: along local X (vertical)
		Plane->SetCustomPrimitiveDataFloat(1, Size.X); // SizeV: along local Y (horizontal)
		Plane->SetCustomPrimitiveDataFloat(2, Radius);
		Plane->SetCustomPrimitiveDataFloat(3, Glow);
		Plane->SetCustomPrimitiveDataVector4(4, FVector4(Fill.R, Fill.G, Fill.B, Fill.A));
		Plane->SetCustomPrimitiveDataVector4(8, FVector4(Rim.R, Rim.G, Rim.B, Rim.A)); // A = rim width (cm)
	}

	UStaticMeshComponent* MakeVisual(AActor* Owner, FName Name, USceneComponent* Parent, const FVector& Location)
	{
		UStaticMeshComponent* Mesh = Owner->CreateDefaultSubobject<UStaticMeshComponent>(Name);
		Mesh->SetupAttachment(Parent);
		Mesh->SetRelativeLocation(Location);
		Mesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Mesh->SetGenerateOverlapEvents(false);
		Mesh->SetCastShadow(false);
		return Mesh;
	}

	const FLinearColor PanelFill(0.01f, 0.014f, 0.022f, 0.94f); // high alpha: blending is in linear light, so 0.84 still reads hazy
	const FLinearColor PanelRim(0.25f, 0.38f, 0.5f, 0.7f);
	const FLinearColor ButtonFill(0.015f, 0.16f, 0.22f, 0.6f);
	const FLinearColor ButtonRim(0.3f, 0.85f, 1.f, 0.55f);

	template <typename T>
	T* FindAsset(const TCHAR* Path)
	{
		ConstructorHelpers::FObjectFinder<T> Finder(Path);
		return Finder.Object;
	}

	UTextRenderComponent* MakeText(AActor* Owner, FName Name, USceneComponent* Parent, const FVector& Location, float Size, FColor Colour)
	{
		UTextRenderComponent* Text = Owner->CreateDefaultSubobject<UTextRenderComponent>(Name);
		Text->SetupAttachment(Parent);
		Text->SetRelativeLocation(Location);
		Text->SetHorizontalAlignment(EHTA_Center);
		Text->SetVerticalAlignment(EVRTA_TextCenter);
		Text->SetWorldSize(Size);
		Text->SetTextRenderColor(Colour);
		Text->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Text->SetCastShadow(false);
		return Text;
	}

	void SetButtonCollision(UStaticMeshComponent* Panel, bool bEnabled)
	{
		Panel->SetCollisionEnabled(bEnabled ? ECollisionEnabled::QueryOnly : ECollisionEnabled::NoCollision);
	}

	FString JoinLines(const TArray<FString>& Lines)
	{
		return FString::Join(Lines, TEXT("\n"));
	}
}

AGameFlowManager::AGameFlowManager()
{
	PrimaryActorTick.bCanEverTick = true;
	GunClass = AHandGun::StaticClass();
	MenuContext = FindAsset<UInputMappingContext>(TEXT("/Game/Cyclops/Input/IMC_MenuNav.IMC_MenuNav"));
	MenuNavAction = FindAsset<UInputAction>(TEXT("/Game/Cyclops/Input/IA_MenuNav.IA_MenuNav"));
	MenuSelectAction = FindAsset<UInputAction>(TEXT("/Game/Cyclops/Input/IA_MenuSelect.IA_MenuSelect"));
	MenuBackAction = FindAsset<UInputAction>(TEXT("/Game/Cyclops/Input/IA_MenuBack.IA_MenuBack"));

	MenuRoot = CreateDefaultSubobject<USceneComponent>(TEXT("MenuRoot"));
	RootComponent = MenuRoot;

	// Defaults so a freshly placed manager is complete; all overridable per instance.
	ButtonMesh = FindAsset<UStaticMesh>(TEXT("/Engine/BasicShapes/Cube.Cube"));
	PanelMesh = FindAsset<UStaticMesh>(TEXT("/Engine/BasicShapes/Plane.Plane"));
	PanelMaterial = FindAsset<UMaterialInterface>(TEXT("/Game/Cyclops/Materials/M_MenuPanel.M_MenuPanel"));
	GraphicSphereMesh = FindAsset<UStaticMesh>(TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	GraphicCubeMesh = ButtonMesh;
	GraphicCylinderMesh = FindAsset<UStaticMesh>(TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
	BatBodyMaterial = FindAsset<UMaterialInterface>(TEXT("/Game/Cyclops/Materials/MI_EnemyBody.MI_EnemyBody"));
	BatWingMaterial = FindAsset<UMaterialInterface>(TEXT("/Game/Cyclops/Materials/MI_EnemyWing.MI_EnemyWing"));
	BatEyeMaterial = FindAsset<UMaterialInterface>(TEXT("/Game/Cyclops/Materials/MI_EnemyEyes.MI_EnemyEyes"));
	GraphicBeamMaterial = FindAsset<UMaterialInterface>(TEXT("/Game/Cyclops/Materials/M_OpticBeam.M_OpticBeam"));
	GraphicBeamGlowMaterial = FindAsset<UMaterialInterface>(TEXT("/Game/Cyclops/Materials/MI_OpticBeamGlow.MI_OpticBeamGlow"));

	BackgroundPanel = MakeVisual(this, TEXT("BackgroundPanel"), MenuRoot, PanelCentre);
	BackgroundPanel->SetRelativeRotation(PlaneFacingPlayer);

	TitleText = MakeText(this, TEXT("TitleText"), MenuRoot, FVector(0.f, 0.f, 56.f), 26.f, FColor(255, 90, 60));
	SubtitleText = MakeText(this, TEXT("SubtitleText"), MenuRoot, FVector(0.f, 0.f, 30.f), 7.f, FColor(200, 210, 220));

	// Button slots; each screen positions and sizes the ones it uses (ConfigureButton).
	for (int32 i = 0; i < MaxButtons; ++i)
	{
		// Invisible hit volume (a real box, so the beam's trace reliably hits it).
		UStaticMeshComponent* Panel = CreateDefaultSubobject<UStaticMeshComponent>(*FString::Printf(TEXT("ButtonPanel%d"), i));
		Panel->SetupAttachment(MenuRoot);
		Panel->SetCollisionObjectType(ECC_WorldDynamic);
		Panel->SetCollisionResponseToAllChannels(ECR_Ignore);
		Panel->SetCollisionResponseToChannel(ECC_Visibility, ECR_Block); // the beam's trace channel
		Panel->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Panel->SetGenerateOverlapEvents(false);
		Panel->SetCastShadow(false);
		Panel->SetVisibility(false);
		ButtonPanels.Add(Panel);

		UStaticMeshComponent* Visual = MakeVisual(this, *FString::Printf(TEXT("ButtonVisual%d"), i), MenuRoot, FVector::ZeroVector);
		Visual->SetRelativeRotation(PlaneFacingPlayer);
		// Always draw over the background panel (otherwise distance sorting puts the side pills behind it).
		Visual->SetTranslucentSortPriority(1);
		ButtonVisuals.Add(Visual);

		ButtonLabels.Add(MakeText(this, *FString::Printf(TEXT("ButtonLabel%d"), i), MenuRoot, FVector::ZeroVector, 7.5f, FColor::White));
	}

	for (int32 i = 0; i < 3; ++i)
	{
		InitialLetters.Add(MakeText(this, *FString::Printf(TEXT("InitialLetter%d"), i), MenuRoot,
			FVector(3.f, LetterSpacing * (1 - i), LetterZ), 22.f, FColor(255, 200, 120)));
	}

	// Leaderboard side panel.
	LeaderboardRoot = CreateDefaultSubobject<USceneComponent>(TEXT("LeaderboardRoot"));
	LeaderboardRoot->SetupAttachment(MenuRoot);
	LeaderboardRoot->SetRelativeLocationAndRotation(LeaderboardLocation, FRotator(0.f, LeaderboardYaw, 0.f));

	LeaderboardPanel = MakeVisual(this, TEXT("LeaderboardPanel"), LeaderboardRoot, FVector::ZeroVector);
	LeaderboardPanel->SetRelativeRotation(PlaneFacingPlayer);

	LeaderboardTitle = MakeText(this, TEXT("LeaderboardTitle"), LeaderboardRoot, FVector(3.f, 0.f, 49.f), 8.f, FColor(255, 90, 60));
	LeaderboardTitle->SetText(FText::FromString(TEXT("TOP 10")));

	// Columns: rank and name left-aligned (text runs towards -Y), score right-aligned at the far edge.
	const float ColumnY[] = { 40.f, 24.f, -40.f };
	const EHorizTextAligment ColumnAlign[] = { EHTA_Left, EHTA_Left, EHTA_Right };
	for (int32 i = 0; i < 3; ++i)
	{
		UTextRenderComponent* Column = MakeText(this, *FString::Printf(TEXT("LeaderboardColumn%d"), i), LeaderboardRoot,
			FVector(3.f, ColumnY[i], 38.f), LeaderboardRowSize, i == 1 ? FColor::White : FColor(200, 210, 220));
		Column->SetHorizontalAlignment(ColumnAlign[i]);
		Column->SetVerticalAlignment(EVRTA_TextTop);
		LeaderboardColumns.Add(Column);
	}
	LeaderboardColumns.Add(MakeText(this, TEXT("LeaderboardMessage"), LeaderboardRoot, FVector(3.f, 0.f, 5.f), LeaderboardRowSize, FColor(200, 210, 220)));

	// Title graphic: same proportions as AFlyingEnemy, scaled down.
	GraphicBat = CreateDefaultSubobject<USceneComponent>(TEXT("GraphicBat"));
	GraphicBat->SetupAttachment(MenuRoot);
	GraphicBat->SetRelativeLocation(GraphicBatLocation);
	GraphicBat->SetRelativeRotation(FRotator(10.f, -25.f, 15.f)); // knocked askew by the hit
	GraphicBat->SetRelativeScale3D(FVector(GraphicBatScale));

	GraphicBatBody = MakeVisual(this, TEXT("GraphicBatBody"), GraphicBat, FVector::ZeroVector);
	GraphicBatBody->SetRelativeScale3D(FVector(0.45f, 0.35f, 0.3f));
	for (int32 Side = 0; Side < 2; ++Side)
	{
		const float Sign = Side == 0 ? -1.f : 1.f;
		UStaticMeshComponent* Eye = MakeVisual(this, *FString::Printf(TEXT("GraphicBatEye%d"), Side), GraphicBat, FVector(19.f, 7.f * Sign, 5.f));
		Eye->SetRelativeScale3D(FVector(0.07f));
		GraphicBatEyes.Add(Eye);

		USceneComponent* Pivot = CreateDefaultSubobject<USceneComponent>(*FString::Printf(TEXT("GraphicWingPivot%d"), Side));
		Pivot->SetupAttachment(GraphicBat);
		Pivot->SetRelativeLocation(FVector(0.f, 12.f * Sign, 4.f));
		GraphicWingPivots.Add(Pivot);

		UStaticMeshComponent* Wing = MakeVisual(this, *FString::Printf(TEXT("GraphicWing%d"), Side), Pivot, FVector(-4.f, 24.f * Sign, 0.f));
		Wing->SetRelativeScale3D(FVector(0.3f, 0.45f, 0.02f));
		GraphicWings.Add(Wing);
	}

	GraphicBeam = MakeVisual(this, TEXT("GraphicBeam"), MenuRoot, FVector::ZeroVector);
	GraphicBeamGlow = MakeVisual(this, TEXT("GraphicBeamGlow"), MenuRoot, FVector::ZeroVector);
	GraphicImpact = MakeVisual(this, TEXT("GraphicImpact"), MenuRoot, FVector::ZeroVector);
}

void AGameFlowManager::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	ApplyMeshesAndMaterials();
}

void AGameFlowManager::ApplyMeshesAndMaterials()
{
	for (UStaticMeshComponent* Panel : ButtonPanels)
	{
		Panel->SetStaticMesh(ButtonMesh);
		Panel->SetMaterial(0, ButtonMaterial);
	}

	BackgroundPanel->SetStaticMesh(PanelMesh);
	BackgroundPanel->SetMaterial(0, PanelMaterial);
	SetPanelShape(BackgroundPanel, PanelSize, 12.f, PanelFill, PanelRim, 0.f);

	LeaderboardPanel->SetStaticMesh(PanelMesh);
	LeaderboardPanel->SetMaterial(0, PanelMaterial);
	SetPanelShape(LeaderboardPanel, LeaderboardSize, 12.f, PanelFill, PanelRim, 0.f);

	for (UStaticMeshComponent* Visual : ButtonVisuals)
	{
		Visual->SetStaticMesh(PanelMesh);
		Visual->SetMaterial(0, PanelMaterial);
		SetPanelShape(Visual, ButtonSize, ButtonSize.Y * 0.5f, ButtonFill, ButtonRim, 0.f);
	}

	GraphicBatBody->SetStaticMesh(GraphicSphereMesh);
	GraphicBatBody->SetMaterial(0, BatBodyMaterial);
	for (UStaticMeshComponent* Eye : GraphicBatEyes)
	{
		Eye->SetStaticMesh(GraphicSphereMesh);
		Eye->SetMaterial(0, BatEyeMaterial);
	}
	for (UStaticMeshComponent* Wing : GraphicWings)
	{
		Wing->SetStaticMesh(GraphicCubeMesh);
		Wing->SetMaterial(0, BatWingMaterial);
	}

	// Beam from the upper-left corner to just short of the bat (cylinder: Z-up, 100 cm long, 50 cm radius).
	const FVector HitPoint = GraphicBatLocation + (GraphicBeamStart - GraphicBatLocation).GetSafeNormal() * 6.f;
	const FVector BeamVector = HitPoint - GraphicBeamStart;
	const FRotator BeamRotation = FRotationMatrix::MakeFromZ(BeamVector).Rotator();
	const FVector BeamCentre = GraphicBeamStart + BeamVector * 0.5f;
	const float Length = BeamVector.Size() / 100.f;
	const float Radius = GraphicBeamRadius / 50.f;

	GraphicBeam->SetStaticMesh(GraphicCylinderMesh);
	GraphicBeam->SetMaterial(0, GraphicBeamMaterial);
	GraphicBeam->SetRelativeLocationAndRotation(BeamCentre, BeamRotation);
	GraphicBeam->SetRelativeScale3D(FVector(Radius, Radius, Length));

	GraphicBeamGlow->SetStaticMesh(GraphicCylinderMesh);
	GraphicBeamGlow->SetMaterial(0, GraphicBeamGlowMaterial);
	GraphicBeamGlow->SetRelativeLocationAndRotation(BeamCentre, BeamRotation);
	GraphicBeamGlow->SetRelativeScale3D(FVector(Radius * 3.f, Radius * 3.f, Length));

	GraphicImpact->SetStaticMesh(GraphicSphereMesh);
	GraphicImpact->SetMaterial(0, BatEyeMaterial);
	GraphicImpact->SetRelativeLocation(HitPoint);
	GraphicImpact->SetRelativeScale3D(FVector(0.05f));
}

void AGameFlowManager::AnimateGraphic(float Time)
{
	// Wings flap, the bat shudders and flashes, the beam and impact flicker.
	const float Flap = 35.f * FMath::Sin(Time * 2.f * PI * 6.f);
	if (GraphicWingPivots.Num() == 2)
	{
		GraphicWingPivots[0]->SetRelativeRotation(FRotator(0.f, 0.f, -Flap));
		GraphicWingPivots[1]->SetRelativeRotation(FRotator(0.f, 0.f, Flap));
	}

	const FVector Shudder(0.f, 1.2f * FMath::Sin(Time * 37.f), 1.f * FMath::Sin(Time * 43.f) + 2.f * FMath::Sin(Time * 1.7f));
	GraphicBat->SetRelativeLocation(GraphicBatLocation + Shudder);
	GraphicBatBody->SetCustomPrimitiveDataFloat(0, 0.45f + 0.45f * FMath::Sin(Time * 26.f));

	const float Pulse = 1.1f + 0.3f * FMath::Sin(Time * 31.f) + 0.15f * FMath::Sin(Time * 13.f);
	GraphicBeam->SetCustomPrimitiveDataFloat(0, Pulse);
	GraphicBeamGlow->SetCustomPrimitiveDataFloat(0, Pulse);
	GraphicImpact->SetRelativeScale3D(FVector(0.05f * (1.f + 0.35f * FMath::Sin(Time * 29.f))));
}

void AGameFlowManager::BeginPlay()
{
	Super::BeginPlay();

	// Custom primitive data set during construction is runtime-only and gets dropped, so re-apply here.
	ApplyMeshesAndMaterials();

	Slots.SetNum(ButtonPanels.Num());
	for (int32 i = 0; i < Slots.Num(); ++i)
	{
		Slots[i].Panel = ButtonPanels[i];
		Slots[i].Label = ButtonLabels[i];
		Slots[i].Visual = ButtonVisuals[i];
	}

	if (APlayerController* PC = GetWorld()->GetFirstPlayerController())
	{
		EnableInput(PC);
		if (UEnhancedInputComponent* Input = Cast<UEnhancedInputComponent>(InputComponent))
		{
			if (PauseAction)
			{
				Input->BindAction(PauseAction, ETriggerEvent::Triggered, this, &AGameFlowManager::HandlePauseInput);
			}
			if (MenuSelectAction)
			{
				Input->BindAction(MenuSelectAction, ETriggerEvent::Started, this, &AGameFlowManager::HandleMenuSelectInput);
			}
			if (MenuBackAction)
			{
				Input->BindAction(MenuBackAction, ETriggerEvent::Started, this, &AGameFlowManager::HandleMenuBackInput);
			}
		}
	}

	if (Spawner)
	{
		Spawner->OnRunEnded.AddUObject(this, &AGameFlowManager::HandleRunEnded);
	}

	// Weapon: the remembered choice, where this level offers the gun (also sets the mode-dependent board title).
	ApplyWeapon(IsGunAllowed() && UCyclopsSaveGame::LoadOrCreate()->bPreferGun);
	SetInitialsVisible(false);
	SetLeaderboardVisible(false);
	HideMenu();
	// Give the HMD a moment to report a real pose so the title appears in front of the player.
	// Arriving from another level's menu: go straight into a run (solo) or to the room code editor (versus).
	FTimerHandle Handle;
	const bool bStartImmediately = GetWorld()->URL.HasOption(StartOption);
	const bool bOpenVersus = GetWorld()->URL.HasOption(VersusOption) && Spawner && Spawner->bAllowVersus;
	const bool bExplore = GetWorld()->URL.HasOption(ExploreOption) && Spawner && Spawner->bAllowVersus; // needs free roam
	const bool bHordeSolo = GetWorld()->URL.HasOption(HordeOption) && IsHordeLevel();
	const bool bHordeOnline = GetWorld()->URL.HasOption(HordeOnlineOption) && IsHordeLevel();
	GetWorldTimerManager().SetTimer(Handle, FTimerDelegate::CreateWeakLambda(this, [this, bStartImmediately, bOpenVersus, bExplore, bHordeSolo, bHordeOnline]()
	{
		if (bOpenVersus || bHordeOnline)
		{
			ShowTitle();
			bRoomForHorde = bHordeOnline;
			ShowRoomEditor();
		}
		else if (bHordeSolo)
		{
			StartHorde(FString());
		}
		else if (bExplore)
		{
			StartExplore();
		}
		else
		{
			bStartImmediately ? StartGame() : ShowTitle();
		}
	}), 0.5f, false);
}

bool AGameFlowManager::IsGunAllowed() const
{
	return Spawner && GunClass; // a global option now (OPTIONS > WEAPON); every level supports it
}

void AGameFlowManager::SetUseGun(bool bUseGun)
{
	bUseGun = bUseGun && IsGunAllowed();
	UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	if (Save->bPreferGun != bUseGun)
	{
		Save->bPreferGun = bUseGun;
		Save->Save();
	}
	ApplyWeapon(bUseGun);
}

void AGameFlowManager::ApplyWeapon(bool bUseGun)
{
	bUsingGun = bUseGun;
	for (TActorIterator<AActor> It(GetWorld()); It; ++It)
	{
		if (UOpticBlastComponent* Beam = It->FindComponentByClass<UOpticBlastComponent>())
		{
			Beam->SetBlastEnabled(!bUseGun);
		}
	}
	if (bUseGun && !Gun)
	{
		auto SpawnGun = [this]()
		{
			if (!bUsingGun || Gun)
			{
				return;
			}
			FActorSpawnParameters Params;
			Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
			Gun = GetWorld()->SpawnActor<AHandGun>(GunClass, GetActorTransform(), Params); // attaches itself to the view
			if (Gun)
			{
				Gun->SetMenuOpen(bMenuVisible); // spawned with a menu already open
			}
		};
		// Actors spawned during the level's initial BeginPlay pass can miss their own BeginPlay: wait a tick.
		if (GetWorld()->HasBegunPlay())
		{
			SpawnGun();
		}
		else
		{
			GetWorldTimerManager().SetTimerForNextTick(FTimerDelegate::CreateWeakLambda(this, SpawnGun));
		}
	}
	else if (!bUseGun && Gun)
	{
		Gun->Destroy();
		Gun = nullptr;
	}
	LeaderboardTitle->SetText(FText::FromString(GetModeName() + TEXT(" TOP 10")));
}

// ---- Versus ----

void AGameFlowManager::ShowRoomEditor()
{
	// Same three letters as the initials editor, but they spell the room both players join.
	ShowInitialsEditor(/*bReposition*/ false);
	bEditingRoom = true;
	Screen = EMenuScreen::RoomCode;
	const UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	EditInitials = Save->LastRoom.Len() == 3 ? Save->LastRoom : FString(TEXT("AAA"));
	RefreshInitialsLetters();
	TitleText->SetText(FText::FromString(TEXT("ROOM CODE")));
	SubtitleText->SetText(FText::FromString(bRoomForHorde ? TEXT("Everyone in your squad picks the same code") : TEXT("Both players pick the same code")));
}

// ---- Horde ----

bool AGameFlowManager::IsHordeLevel() const
{
	return Cast<AHordeSpawner>(Spawner) != nullptr;
}

void AGameFlowManager::ShowHordeLevels()
{
	ClearButtons();
	int32 Row = 0;
	for (int32 i = 0; i < UE_ARRAY_COUNT(MenuLevels); ++i)
	{
		if (MenuLevels[i].bHorde)
		{
			ConfigureButton(Row, EMenuButton::HordeSolo, FString(MenuLevels[i].Label) + TEXT("  ALONE"), Column(Row), ColumnButtonSize, 7.5f, i);
			++Row;
			ConfigureButton(Row, EMenuButton::HordeOnline, FString(MenuLevels[i].Label) + TEXT("  ONLINE"), Column(Row), ColumnButtonSize, 7.5f, i);
			++Row;
		}
	}
	ConfigureButton(Row, EMenuButton::Back, TEXT("BACK"), Column(Row), ColumnButtonSize);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::HordeLevels;
	ShowMenu(TEXT("HORDE"), TEXT("Hold the outpost against waves - alone, or online with up to 3 friends"), /*bReposition*/ false);
}

void AGameFlowManager::StartHorde(const FString& Room)
{
	const FString RoomCode = Room.ToUpper();
	AHordeSpawner* HordeSpawner = Cast<AHordeSpawner>(Spawner);
	if (!HordeSpawner || !GunClass)
	{
		return;
	}
	if (Horde)
	{
		Horde->OnEvent.RemoveAll(this);
		Horde->Destroy();
		Horde = nullptr;
	}
	State = EGameFlowState::Horde;
	HordePanel = EHordePanel::None;
	bEditingInitials = false;
	bEditingRoom = false;
	SetInitialsVisible(false);
	SetLeaderboardVisible(false);
	ApplyWeapon(true); // gun only (the saved preference is left alone)

	FActorSpawnParameters Params;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	Horde = GetWorld()->SpawnActor<AHordeMatch>(AHordeMatch::StaticClass(), FTransform::Identity, Params);
	Horde->OnEvent.AddUObject(this, &AGameFlowManager::HandleHordeEvent);
	const UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	const FString Name = Save->Initials.Len() == 3 ? Save->Initials : FString::Printf(TEXT("P%02d"), static_cast<int32>(FDateTime::Now().GetTicks() / ETimespan::TicksPerMillisecond % 100));
	if (!RoomCode.IsEmpty())
	{
		ShowHordePanel(EHordePanel::Menu, /*bReposition*/ false); // the lobby, until the host starts
	}
	Horde->Begin(RoomCode, Name, HordeSpawner); // alone: starts straight away (Started hides the menu)
	if (RoomCode.IsEmpty())
	{
		HideMenu();
	}
}

void AGameFlowManager::LeaveHorde()
{
	if (Horde)
	{
		Horde->OnEvent.RemoveAll(this);
		Horde->Destroy(); // leaves the room, clears the enemies, gives the HUD back
		Horde = nullptr;
	}
	HordePanel = EHordePanel::None;
	State = EGameFlowState::Title;
	ApplyWeapon(IsGunAllowed() && UCyclopsSaveGame::LoadOrCreate()->bPreferGun);
	ShowTitle();
}

void AGameFlowManager::RequestHordeStart()
{
	if (Horde)
	{
		Horde->RequestStart();
	}
}

void AGameFlowManager::ShowHordePanel(EHordePanel Panel, bool bReposition)
{
	if (!Horde)
	{
		return;
	}
	HordePanel = Panel;
	ClearButtons();
	FString Title = TEXT("HORDE");
	FString Subtitle;
	const bool bHost = Horde->IsHost();
	switch (Panel)
	{
	case EHordePanel::Down:
		// No buttons (pause still opens the menu): it goes away by itself when the next wave starts.
		Title = TEXT("DOWN");
		Subtitle = TEXT("Your squad fights on - you're back when the next wave starts\n") + Horde->DescribeStatus();
		break;
	case EHordePanel::Over:
		Title = TEXT("OVERRUN");
		Subtitle = Horde->DescribeResult();
		if (bHost)
		{
			ConfigureButton(0, EMenuButton::HordeStart, TEXT("PLAY AGAIN"), Column(0), ColumnButtonSize);
			ConfigureButton(1, EMenuButton::LeaveHorde, TEXT("LEAVE"), Column(1), ColumnButtonSize);
		}
		else
		{
			Subtitle += TEXT("\nWaiting for the host to play again...");
			ConfigureButton(0, EMenuButton::LeaveHorde, TEXT("LEAVE"), Column(0), ColumnButtonSize);
		}
		break;
	default:
		if (Horde->GetStage() == EHordeStage::Lobby)
		{
			Subtitle = Horde->DescribeStatus();
			int32 Row = 0;
			if (bHost && Horde->IsOnline() && Horde->GetStatus() != EMatchStatus::Error
				&& Horde->GetStatus() != EMatchStatus::Connecting)
			{
				ConfigureButton(Row, EMenuButton::HordeStart, TEXT("START"), Column(Row), ColumnButtonSize);
				++Row;
			}
			ConfigureButton(Row, EMenuButton::LeaveHorde, TEXT("LEAVE"), Column(Row), ColumnButtonSize);
		}
		else
		{
			Title = Horde->IsOnline() ? TEXT("HORDE") : TEXT("PAUSED");
			Subtitle = Horde->DescribeStatus() + (Horde->IsOnline() ? TEXT("\nThe fight goes on while you're here!") : TEXT(""));
			ConfigureButton(0, EMenuButton::Resume, TEXT("RESUME"), Column(0), ColumnButtonSize);
			ConfigureButton(1, EMenuButton::LeaveHorde, TEXT("LEAVE"), Column(1), ColumnButtonSize);
		}
		break;
	}
	SetInitialsVisible(false);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::Horde;
	ShowMenu(Title, Subtitle, bReposition);
	Horde->SetMenuOpen(true);
}

void AGameFlowManager::PauseHorde()
{
	PlayUISound(PauseSound);
	ShowHordePanel(EHordePanel::Menu, /*bReposition*/ true);
}

void AGameFlowManager::ResumeHorde()
{
	if (!Horde)
	{
		return;
	}
	if (Horde->IsDown() && Horde->GetStage() == EHordeStage::Fight)
	{
		ShowHordePanel(EHordePanel::Down, /*bReposition*/ false); // back to waiting for the next wave
		return;
	}
	HideMenu(); // also brings the HUD back
	HordePanel = EHordePanel::None;
	Horde->SetMenuOpen(false);
}

void AGameFlowManager::HandleHordeEvent(EHordeEvent Event)
{
	if (!Horde || State != EGameFlowState::Horde)
	{
		return;
	}
	switch (Event)
	{
	case EHordeEvent::Started:
		HordePanel = EHordePanel::None;
		ResumeHorde();
		PlayUISound(ConfirmSound);
		break;
	case EHordeEvent::Down:
		if (Horde->IsOnline()) // alone, going down is the end: the results follow straight away
		{
			ShowHordePanel(EHordePanel::Down, /*bReposition*/ true);
		}
		break;
	case EHordeEvent::Up:
		if (HordePanel == EHordePanel::Down)
		{
			ResumeHorde();
		}
		break;
	case EHordeEvent::Over:
		ShowHordePanel(EHordePanel::Over, /*bReposition*/ true);
		break;
	case EHordeEvent::Status:
		if (HordePanel != EHordePanel::None)
		{
			ShowHordePanel(HordePanel, /*bReposition*/ false); // refresh the text and buttons
		}
		break;
	default: // wave started / cleared: the HUD and sounds say it
		break;
	}
}

void AGameFlowManager::ShowTeamPicker(const FString& Room)
{
	UMatchSubsystem* Match = GetGameInstance() ? GetGameInstance()->GetSubsystem<UMatchSubsystem>() : nullptr;
	if (!Match)
	{
		return;
	}
	PickerRoom = Room.ToUpper();
	if (!PickerHandle.IsValid())
	{
		PickerHandle = Match->OnRoomInfo.AddWeakLambda(this, [this]() { RefreshTeamPicker(); });
	}
	Match->Peek(PickerRoom);
	PickerPeekTimer = 2.f;

	ClearButtons();
	ConfigureButton(0, EMenuButton::JoinRed, TEXT("JOIN RED"), RedPosition, TeamButtonSize);
	ConfigureButton(1, EMenuButton::JoinBlue, TEXT("JOIN BLUE"), BluePosition, TeamButtonSize);
	ConfigureButton(2, EMenuButton::Back, TEXT("BACK"), Column(2), ColumnButtonSize);
	SetInitialsVisible(false);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::Teams;
	ShowMenu(FString::Printf(TEXT("ROOM %s"), *PickerRoom), TEXT("Looking up the room..."), /*bReposition*/ false);
}

void AGameFlowManager::RefreshTeamPicker()
{
	const UMatchSubsystem* Match = GetGameInstance() ? GetGameInstance()->GetSubsystem<UMatchSubsystem>() : nullptr;
	if (!Match || Screen != EMenuScreen::Teams)
	{
		return;
	}
	auto Line = [Match](EMatchTeam Team)
	{
		const TArray<FString>& Names = Match->GetRoomNames(Team);
		const FString Full = Names.Num() >= Match->GetMaxPerTeam() ? TEXT("  (full)") : TEXT("");
		return FString::Printf(TEXT("%s: %s%s"), *MatchTeamName(Team), Names.IsEmpty() ? TEXT("nobody yet") : *FString::Join(Names, TEXT(", ")), *Full);
	};
	const FString Text = Match->GetStatus() == EMatchStatus::Error
		? TEXT("Error: ") + Match->GetLastError()
		: Line(EMatchTeam::Red) + TEXT("\n") + Line(EMatchTeam::Blue);
	SubtitleText->SetText(FText::FromString(Text));
}

void AGameFlowManager::LeaveTeamPicker()
{
	UMatchSubsystem* Match = GetGameInstance() ? GetGameInstance()->GetSubsystem<UMatchSubsystem>() : nullptr;
	if (Match && PickerHandle.IsValid())
	{
		Match->OnRoomInfo.Remove(PickerHandle);
	}
	PickerHandle.Reset();
	PickerRoom.Reset();
}

void AGameFlowManager::StartVersus(const FString& Room, bool bBlueTeam)
{
	// Copy first: Room may be PickerRoom itself, which LeaveTeamPicker clears.
	const FString RoomCode = Room.ToUpper();
	LeaveTeamPicker();
	if (!Spawner || !Spawner->bAllowVersus || !GunClass)
	{
		return;
	}
	if (Versus)
	{
		Versus->OnEvent.RemoveAll(this);
		Versus->Destroy();
		Versus = nullptr;
	}
	State = EGameFlowState::Versus;
	bVersusPlaced = false;
	SetLeaderboardVisible(false);
	ApplyWeapon(true);            // versus is gun only (the saved preference is left alone)
	Spawner->ResetSpawner();      // no run, no enemies
	Spawner->SetGamePaused(true); // no walking until the opponent is here

	FActorSpawnParameters Params;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	Versus = GetWorld()->SpawnActor<AVersusMatch>(AVersusMatch::StaticClass(), FTransform::Identity, Params);
	Versus->OnEvent.AddUObject(this, &AGameFlowManager::HandleVersusEvent);
	ShowVersusPanel(EVersusPanel::Pause, /*bReposition*/ false);
	// The relay wants 3 x A-Z/0-9; players who never set initials get a random P## name.
	const UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	const FString Name = Save->Initials.Len() == 3 ? Save->Initials : FString::Printf(TEXT("P%02d"), static_cast<int32>(FDateTime::Now().GetTicks() / ETimespan::TicksPerMillisecond % 100)) /* clock, not FMath::Rand: unseeded, so every fresh install got the same name */;
	Versus->Begin(RoomCode, Name, bBlueTeam ? EMatchTeam::Blue : EMatchTeam::Red, Spawner);
}

void AGameFlowManager::LeaveVersus()
{
	if (Versus)
	{
		Versus->OnEvent.RemoveAll(this);
		Versus->Destroy(); // leaves the room, gives the HUD back
		Versus = nullptr;
	}
	bVersusPlaced = false;
	VersusPanel = EVersusPanel::None;
	if (Spawner)
	{
		Spawner->EndFreeRoam();
		Spawner->SetHudOverride(false);
		Spawner->SetGamePaused(false);
	}
	ApplyWeapon(IsGunAllowed() && UCyclopsSaveGame::LoadOrCreate()->bPreferGun);
	ShowTitle();
}

void AGameFlowManager::ShowVersusPanel(EVersusPanel Panel, bool bReposition)
{
	if (!Versus)
	{
		return;
	}
	VersusPanel = Panel;
	ClearButtons();
	FString Title;
	FString Subtitle;
	switch (Panel)
	{
	case EVersusPanel::Death:
		// No buttons: it goes away by itself when we respawn.
		Title = TEXT("SHOT");
		Subtitle = FString::Printf(TEXT("by %s - back in a moment\n%s"), *Versus->GetKillerName(), *Versus->GetScoreLine());
		break;
	case EVersusPanel::Results:
		Title = Versus->GetResultTitle();
		Subtitle = Versus->GetResultSubtitle();
		if (Versus->WantsRematch())
		{
			Subtitle += FString::Printf(TEXT("\nWaiting for %d more to ask for a rematch..."), Versus->GetRematchWaitingCount());
			ConfigureButton(0, EMenuButton::LeaveVersus, TEXT("LEAVE"), Column(0), ColumnButtonSize);
		}
		else
		{
			ConfigureButton(0, EMenuButton::Rematch, TEXT("REMATCH"), Column(0), ColumnButtonSize);
			ConfigureButton(1, EMenuButton::LeaveVersus, TEXT("LEAVE"), Column(1), ColumnButtonSize);
		}
		break;
	default: // pause / waiting for an opponent / error
		Title = TEXT("VERSUS");
		Subtitle = Versus->DescribeStatus();
		if (bVersusPlaced && Versus->IsRoundActive())
		{
			ConfigureButton(0, EMenuButton::Resume, TEXT("RESUME"), Column(0), ColumnButtonSize);
			ConfigureButton(1, EMenuButton::LeaveVersus, TEXT("LEAVE"), Column(1), ColumnButtonSize);
		}
		else
		{
			ConfigureButton(0, EMenuButton::LeaveVersus, TEXT("LEAVE"), Column(0), ColumnButtonSize);
		}
		break;
	}
	SetInitialsVisible(false);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::Versus;
	ShowMenu(Title, Subtitle, bReposition);
}

void AGameFlowManager::PauseVersus()
{
	// Only stops our walking: the other player keeps playing (and can still shoot us).
	if (Spawner)
	{
		Spawner->SetGamePaused(true);
	}
	PlayUISound(PauseSound);
	ShowVersusPanel(EVersusPanel::Pause, /*bReposition*/ true);
}

void AGameFlowManager::ResumeVersus()
{
	HideMenu(); // also brings the HUD back (score, health, time)
	VersusPanel = EVersusPanel::None;
	if (Spawner)
	{
		Spawner->SetGamePaused(false);
	}
}

void AGameFlowManager::HandleVersusEvent(EVersusEvent Event)
{
	if (!Versus || State != EGameFlowState::Versus)
	{
		return;
	}
	switch (Event)
	{
	case EVersusEvent::RoundStarted:
		if (!bVersusPlaced)
		{
			// First round of the match: walking on, at our start (the match already placed us there).
			bVersusPlaced = true;
			if (Spawner)
			{
				Spawner->BeginFreeRoam(Versus->GetTeamIndex());
			}
		}
		ResumeVersus();
		PlayUISound(ConfirmSound);
		break;
	case EVersusEvent::Died:
		if (Spawner)
		{
			Spawner->SetGamePaused(true);
		}
		ShowVersusPanel(EVersusPanel::Death, /*bReposition*/ true);
		break;
	case EVersusEvent::Respawned:
		if (VersusPanel == EVersusPanel::Death)
		{
			ResumeVersus();
		}
		break;
	case EVersusEvent::RoundOver:
		if (Spawner)
		{
			Spawner->SetGamePaused(true);
		}
		ShowVersusPanel(EVersusPanel::Results, /*bReposition*/ true);
		break;
	default: // Status / Score
		if (!Versus->IsRoundActive() && VersusPanel == EVersusPanel::None)
		{
			PauseVersus(); // waiting for players / connection lost: stop and say so
		}
		else if (VersusPanel != EVersusPanel::None)
		{
			ShowVersusPanel(VersusPanel, /*bReposition*/ false); // refresh the text and buttons
		}
		break;
	}
}

void AGameFlowManager::HandlePauseInput(const FInputActionValue& Value)
{
	switch (State)
	{
	case EGameFlowState::Title:
		break; // the main menu is driven by stick + A / B
	case EGameFlowState::Playing: PauseGame(); break;
	case EGameFlowState::Paused:  ResumeGame(); break;
	case EGameFlowState::Exploring: bMenuVisible ? ResumeExplore() : PauseExplore(); break;
	case EGameFlowState::Versus:
		// The death and results panels aren't pausable; the pause panel toggles.
		if (VersusPanel == EVersusPanel::None)
		{
			PauseVersus();
		}
		else if (VersusPanel == EVersusPanel::Pause && bVersusPlaced && Versus && Versus->IsRoundActive())
		{
			ResumeVersus();
		}
		break;
	case EGameFlowState::Horde:
		// Lobby, down and results panels stay; the pause panel toggles.
		if (HordePanel == EHordePanel::None || HordePanel == EHordePanel::Down)
		{
			PauseHorde();
		}
		else if (HordePanel == EHordePanel::Menu && Horde && Horde->GetStage() != EHordeStage::Lobby)
		{
			ResumeHorde();
		}
		break;
	default: break; // game over: choose from the menu
	}
}

void AGameFlowManager::ShowTitle(bool bReposition)
{
	if (State == EGameFlowState::Exploring)
	{
		EndExplore();
	}
	State = EGameFlowState::Title;
	bEditingInitials = false;
	bEditingRoom = false;
	if (Spawner)
	{
		Spawner->ResetSpawner();
	}
	SetBeamsPaused(false, /*bRefill*/ true);

	ClearButtons();
	ConfigureButton(0, EMenuButton::Solo, TEXT("SOLO"), MainColumn(0), MainButtonSize);
	ConfigureButton(1, EMenuButton::VersusMenu, TEXT("VERSUS"), MainColumn(1), MainButtonSize);
	ConfigureButton(2, EMenuButton::HordeMenu, TEXT("HORDE"), MainColumn(2), MainButtonSize);
	ConfigureButton(3, EMenuButton::ExploreMenu, TEXT("EXPLORE"), MainColumn(3), MainButtonSize);
	ConfigureButton(4, EMenuButton::Options, TEXT("OPTIONS"), MainColumn(4), MainButtonSize);

	const UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	FString Subtitle = GetModeName() + TEXT("      Stick to choose, A to select");
	if (const int32 Best = Save->GetBest(GetMode()); Best > 0)
	{
		Subtitle += FString::Printf(TEXT("\nYour best here: %d"), Best);
	}
	// Horde has no leaderboard yet.
	const bool bShowBoard = !IsHordeLevel();
	SetInitialsVisible(false);
	SetLeaderboardVisible(bShowBoard);
	Screen = EMenuScreen::Main;
	ShowMenu(TEXT("CYCLOPS"), Subtitle, bReposition);
	if (bShowBoard)
	{
		FetchLeaderboard();
	}
}

void AGameFlowManager::ShowSoloLevels()
{
	ClearButtons();
	int32 Row = 0;
	for (int32 i = 0; i < UE_ARRAY_COUNT(MenuLevels); ++i)
	{
		if (MenuLevels[i].bSolo)
		{
			ConfigureButton(Row, EMenuButton::StartLevel, MenuLevels[i].Label, Column(Row), ColumnButtonSize, 7.5f, i);
			++Row;
		}
	}
	ConfigureButton(Row, EMenuButton::Back, TEXT("BACK"), Column(Row), ColumnButtonSize);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::SoloLevels;
	ShowMenu(TEXT("SOLO"), TEXT("Arena: stand your ground\nStreets, Kasbah: fight your way to the exit"), /*bReposition*/ false);
}

void AGameFlowManager::ShowVersusLevels()
{
	ClearButtons();
	int32 Row = 0;
	for (int32 i = 0; i < UE_ARRAY_COUNT(MenuLevels); ++i)
	{
		if (MenuLevels[i].bVersus)
		{
			ConfigureButton(Row, EMenuButton::VersusLevel, MenuLevels[i].Label, Column(Row), ColumnButtonSize, 7.5f, i);
			++Row;
		}
	}
	ConfigureButton(Row, EMenuButton::Back, TEXT("BACK"), Column(Row), ColumnButtonSize);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::VersusLevels;
	ShowMenu(TEXT("VERSUS"), TEXT("Online, Red vs Blue      Pick a level"), /*bReposition*/ false);
}

void AGameFlowManager::ShowExploreLevels()
{
	ClearButtons();
	int32 Row = 0;
	for (int32 i = 0; i < UE_ARRAY_COUNT(MenuLevels); ++i)
	{
		if (MenuLevels[i].bExplore)
		{
			ConfigureButton(Row, EMenuButton::ExploreLevel, MenuLevels[i].Label, Column(Row), ColumnButtonSize, 7.5f, i);
			++Row;
		}
	}
	ConfigureButton(Row, EMenuButton::Back, TEXT("BACK"), Column(Row), ColumnButtonSize);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::ExploreLevels;
	ShowMenu(TEXT("EXPLORE"), TEXT("Walk around a level, no enemies"), /*bReposition*/ false);
}

void AGameFlowManager::ShowOptions()
{
	const UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	ClearButtons();
	ConfigureButton(0, EMenuButton::ToggleWeapon, bUsingGun ? TEXT("WEAPON: GUN") : TEXT("WEAPON: BEAM"), Column(0), ColumnButtonSize);
	ConfigureButton(1, EMenuButton::EditName, Save->Initials.IsEmpty() ? FString(TEXT("SET NAME")) : TEXT("NAME: ") + Save->Initials, Column(1), ColumnButtonSize);
	ConfigureButton(2, EMenuButton::Back, TEXT("BACK"), Column(2), ColumnButtonSize);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::Options;
	ShowMenu(TEXT("OPTIONS"), TEXT("Gun: aim with your eyes, triggers fire, B / X reload\nBeam: triggers fire your optic blast"), /*bReposition*/ false);
}

void AGameFlowManager::GoToLevel(int32 LevelIndex, ELevelEntry Entry)
{
	if (LevelIndex < 0 || LevelIndex >= UE_ARRAY_COUNT(MenuLevels))
	{
		return;
	}
	const FMenuLevel& Level = MenuLevels[LevelIndex];
	const bool bHere = GetWorld()->GetOutermost()->GetName().EndsWith(Level.MapName);
	if (bHere)
	{
		bRoomForHorde = Entry == ELevelEntry::HordeOnline;
		switch (Entry)
		{
		case ELevelEntry::Solo:        StartGame(); break;
		case ELevelEntry::Versus:      ShowRoomEditor(); break;
		case ELevelEntry::Explore:     StartExplore(); break;
		case ELevelEntry::HordeSolo:   StartHorde(FString()); break;
		case ELevelEntry::HordeOnline: ShowRoomEditor(); break;
		}
		return;
	}
	HideMenu();
	const TCHAR* Option = StartOption;
	switch (Entry)
	{
	case ELevelEntry::Versus:      Option = VersusOption; break;
	case ELevelEntry::Explore:     Option = ExploreOption; break;
	case ELevelEntry::HordeSolo:   Option = HordeOption; break;
	case ELevelEntry::HordeOnline: Option = HordeOnlineOption; break;
	default: break;
	}
	UGameplayStatics::OpenLevel(this, FName(Level.Path), /*bAbsolute*/ true, Option);
}

// ---- Explore ----

void AGameFlowManager::StartExplore()
{
	if (!Spawner || !Spawner->bAllowVersus) // free roam is what versus uses; levels without it have nowhere to walk
	{
		ShowTitle();
		return;
	}
	HideMenu();
	SetInitialsVisible(false);
	SetLeaderboardVisible(false);
	bEditingInitials = false;
	if (Gun)
	{
		Gun->Refill();
	}
	SetBeamsPaused(false, /*bRefill*/ true);
	State = EGameFlowState::Exploring;
	Spawner->ResetSpawner(); // no run, no enemies
	Spawner->BeginFreeRoam(0);
	Spawner->SetHudOverride(true, TEXT("EXPLORE"), FString());
}

void AGameFlowManager::PauseExplore()
{
	if (State != EGameFlowState::Exploring)
	{
		return;
	}
	if (Spawner)
	{
		Spawner->SetGamePaused(true); // stand still while the menu is up
	}
	PlayUISound(PauseSound);
	ClearButtons();
	ConfigureButton(0, EMenuButton::Resume, TEXT("RESUME"), Column(0), ColumnButtonSize);
	ConfigureButton(1, EMenuButton::MainMenu, TEXT("MAIN MENU"), Column(1), ColumnButtonSize);
	SetInitialsVisible(false);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::Pause;
	ShowMenu(TEXT("EXPLORE"), GetModeName());
}

void AGameFlowManager::ResumeExplore()
{
	if (State != EGameFlowState::Exploring)
	{
		return;
	}
	HideMenu();
	if (Spawner)
	{
		Spawner->SetGamePaused(false);
	}
	PlayUISound(PauseSound);
}

void AGameFlowManager::EndExplore()
{
	if (Spawner)
	{
		Spawner->EndFreeRoam();
		Spawner->SetHudOverride(false);
		Spawner->SetGamePaused(false);
	}
}

void AGameFlowManager::StartGame()
{
	HideMenu();
	SetInitialsVisible(false);
	SetLeaderboardVisible(false);
	bEditingInitials = false;
	if (Gun)
	{
		Gun->Refill(); // every run starts with a full magazine
	}
	// Restarting from the pause or game-over menu: unfreeze and start with a full charge.
	SetBeamsPaused(false, /*bRefill*/ State == EGameFlowState::Paused || State == EGameFlowState::GameOver);
	State = EGameFlowState::Playing;
	if (Spawner)
	{
		Spawner->ResetSpawner();
		Spawner->StartSpawning();
	}
}

void AGameFlowManager::PauseGame()
{
	if (State != EGameFlowState::Playing)
	{
		return;
	}
	State = EGameFlowState::Paused;
	if (Spawner)
	{
		Spawner->SetGamePaused(true);
	}
	SetBeamsPaused(true, /*bRefill*/ false);
	PlayUISound(PauseSound);

	ClearButtons();
	ConfigureButton(0, EMenuButton::Resume, TEXT("RESUME"), Column(0), ColumnButtonSize);
	ConfigureButton(1, EMenuButton::Restart, TEXT("RESTART"), Column(1), ColumnButtonSize);
	ConfigureButton(2, EMenuButton::MainMenu, TEXT("MAIN MENU"), Column(2), ColumnButtonSize);
	const FString Score = Spawner
		? FString::Printf(TEXT("Score %d    Lives %d"), Spawner->GetScore(), Spawner->GetLives())
		: FString();
	SetInitialsVisible(false);
	SetLeaderboardVisible(false);
	Screen = EMenuScreen::Pause;
	ShowMenu(TEXT("PAUSED"), Score);
}

void AGameFlowManager::ResumeGame()
{
	if (State != EGameFlowState::Paused)
	{
		return;
	}
	HideMenu();
	State = EGameFlowState::Playing;
	if (Spawner)
	{
		Spawner->SetGamePaused(false);
	}
	SetBeamsPaused(false, /*bRefill*/ false);
	PlayUISound(PauseSound);
}

// ---- Game over ----

void AGameFlowManager::HandleRunEnded(const FRunResult& Result)
{
	State = EGameFlowState::GameOver;
	LastScore = Result.Score;
	LastKills = Result.Kills;
	LastDuration = Result.Duration;
	LastRank = 0;
	bLastSubmitted = false;
	bSubmitting = false;
	bLastCompleted = Result.bCompleted;
	LastFinishBonus = Result.FinishBonus;

	UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	bLastWasBest = LastScore > Save->GetBest(GetMode());
	if (bLastWasBest)
	{
		Save->SetBest(GetMode(), LastScore);
		Save->Save();
	}

	// Frozen at full so menu taps and holds always work.
	SetBeamsPaused(true, /*bRefill*/ true);
	PlayUISound(PauseSound);

	if (Save->Initials.IsEmpty())
	{
		// First game on this headset: ask for initials, then submit.
		ShowInitialsEditor(/*bReposition*/ true);
	}
	else
	{
		SubmitLastRun();
		ShowGameOver(/*bReposition*/ true);
	}
}

void AGameFlowManager::ShowGameOver(bool bReposition)
{
	bEditingInitials = false;
	const UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();

	ClearButtons();
	ConfigureButton(0, EMenuButton::PlayAgain, TEXT("PLAY AGAIN"), Column(0), ColumnButtonSize);
	ConfigureButton(1, EMenuButton::EditName, Save->Initials.IsEmpty() ? FString(TEXT("SET NAME")) : TEXT("NAME: ") + Save->Initials, Column(1), ColumnButtonSize);
	ConfigureButton(2, EMenuButton::MainMenu, TEXT("MAIN MENU"), Column(2), ColumnButtonSize);

	SetInitialsVisible(false);
	SetLeaderboardVisible(true);
	Screen = EMenuScreen::GameOver;
	ShowMenu(bLastCompleted ? TEXT("ESCAPED!") : TEXT("GAME OVER"), FString(), bReposition);
	RefreshGameOverText();
}

void AGameFlowManager::RefreshGameOverText()
{
	if (State != EGameFlowState::GameOver || bEditingInitials)
	{
		return;
	}
	const UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	FString Text = bLastWasBest
		? FString::Printf(TEXT("NEW BEST!    Score %d"), LastScore)
		: FString::Printf(TEXT("Score %d      Best %d"), LastScore, Save->GetBest(GetMode()));
	if (bLastCompleted)
	{
		Text += FString::Printf(TEXT("    (exit bonus %d)"), LastFinishBonus);
	}

	const ULeaderboardSubsystem* Leaderboard = GetLeaderboard();
	if (Leaderboard && Leaderboard->IsConfigured())
	{
		if (bSubmitting)
		{
			Text += TEXT("\nSending score...");
		}
		else if (LastRank > 0)
		{
			Text += FString::Printf(TEXT("\nLeaderboard rank #%d"), LastRank);
		}
		else if (bLastSubmitted)
		{
			Text += bLastSubmitOnline ? TEXT("\nScore not accepted by server") : TEXT("\nOffline - score will be sent later");
		}
	}
	SubtitleText->SetText(FText::FromString(Text));
}

void AGameFlowManager::ShowInitialsEditor(bool bReposition)
{
	bEditingInitials = true;
	const UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	EditInitials = Save->Initials.Len() == 3 ? Save->Initials : FString(TEXT("AAA"));

	// Energy frozen at full while picking letters (also when opened from the title screen).
	SetBeamsPaused(true, /*bRefill*/ true);

	ClearButtons();
	for (int32 i = 0; i < 3; ++i)
	{
		// Labels are the letters themselves (RefreshInitialsLetters); stick up/down changes the highlighted one.
		ConfigureButton(i, EMenuButton::Letter, EditInitials.Mid(i, 1), FVector2D(LetterSpacing * (1 - i), LetterZ), LetterButtonSize, 16.f, i);
	}
	ConfigureButton(3, EMenuButton::NameDone, TEXT("OK"), OkPosition, OkSize);

	RefreshInitialsLetters();
	SetInitialsVisible(false);
	Screen = EMenuScreen::Name;
	ShowMenu(TEXT("INITIALS"), TEXT("Stick left / right: letter      up / down: change      A: OK"), bReposition);
}

void AGameFlowManager::RefreshInitialsLetters()
{
	for (int32 i = 0; i < InitialLetters.Num(); ++i)
	{
		InitialLetters[i]->SetText(FText::FromString(EditInitials.Mid(i, 1)));
	}
	for (FButtonSlot& Slot : Slots)
	{
		if (Slot.Action == EMenuButton::Letter)
		{
			Slot.Label->SetText(FText::FromString(EditInitials.Mid(Slot.Param, 1)));
		}
	}
}

void AGameFlowManager::SubmitLastRun()
{
	ULeaderboardSubsystem* Leaderboard = GetLeaderboard();
	const UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
	if (!Leaderboard || Save->Initials.IsEmpty())
	{
		return;
	}
	if (LastScore <= 0)
	{
		FetchLeaderboard(); // nothing worth posting; just show the table
		return;
	}
	if (!Leaderboard->IsConfigured())
	{
		SetLeaderboardMessage(TEXT("Leaderboard\nnot set up"));
		return;
	}
	bSubmitting = true;
	SetLeaderboardMessage(TEXT("Loading..."));

	const int32 RequestId = ++LeaderboardRequestId;
	Leaderboard->SubmitScore(GetMode(), Save->Initials, LastScore, LastKills, LastDuration,
		FOnLeaderboardResult::CreateWeakLambda(this, [this, RequestId](const FLeaderboardResult& Result)
		{
			bSubmitting = false;
			bLastSubmitted = true;
			bLastSubmitOnline = Result.bOnline;
			LastRank = Result.Rank;
			if (RequestId == LeaderboardRequestId)
			{
				ApplyLeaderboard(Result, /*bFromSubmit*/ true);
			}
			RefreshGameOverText();
		}));
	RefreshGameOverText();
}

void AGameFlowManager::FetchLeaderboard()
{
	ULeaderboardSubsystem* Leaderboard = GetLeaderboard();
	if (!Leaderboard || !Leaderboard->IsConfigured())
	{
		SetLeaderboardMessage(TEXT("Leaderboard\nnot set up"));
		return;
	}
	SetLeaderboardMessage(TEXT("Loading..."));
	const int32 RequestId = ++LeaderboardRequestId;
	Leaderboard->FetchTop(GetMode(), FOnLeaderboardResult::CreateWeakLambda(this, [this, RequestId](const FLeaderboardResult& Result)
	{
		if (RequestId == LeaderboardRequestId)
		{
			ApplyLeaderboard(Result, /*bFromSubmit*/ false);
		}
	}));
}

void AGameFlowManager::ApplyLeaderboard(const FLeaderboardResult& Result, bool bFromSubmit)
{
	if (!Result.bOnline)
	{
		SetLeaderboardMessage(TEXT("Leaderboard\noffline"));
		return;
	}
	if (Result.Top.IsEmpty())
	{
		if (bFromSubmit)
		{
			FetchLeaderboard(); // submit was rejected, so it carried no table: ask for it
		}
		else
		{
			SetLeaderboardMessage(TEXT("No scores yet"));
		}
		return;
	}

	const FString& Me = UCyclopsSaveGame::LoadOrCreate()->Initials;
	TArray<FString> Ranks, Names, Scores;
	for (const FLeaderboardEntry& Entry : Result.Top)
	{
		Ranks.Add((Entry.Name == Me ? TEXT(">") : TEXT("")) + FString::FromInt(Entry.Rank));
		Names.Add(Entry.Name);
		Scores.Add(FString::FromInt(Entry.Score));
	}
	LeaderboardColumns[0]->SetText(FText::FromString(JoinLines(Ranks)));
	LeaderboardColumns[1]->SetText(FText::FromString(JoinLines(Names)));
	LeaderboardColumns[2]->SetText(FText::FromString(JoinLines(Scores)));
	LeaderboardColumns[3]->SetText(FText::GetEmpty());
}

void AGameFlowManager::SetLeaderboardMessage(const FString& Message)
{
	for (int32 i = 0; i < 3; ++i)
	{
		LeaderboardColumns[i]->SetText(FText::GetEmpty());
	}
	LeaderboardColumns[3]->SetText(FText::FromString(Message));
}

void AGameFlowManager::SetLeaderboardVisible(bool bVisible)
{
	LeaderboardRoot->SetVisibility(bVisible, /*bPropagateToChildren*/ true);
}

void AGameFlowManager::SetInitialsVisible(bool bVisible)
{
	for (UTextRenderComponent* Letter : InitialLetters)
	{
		Letter->SetVisibility(bVisible);
	}
}

FString AGameFlowManager::GetMode() const
{
	const FString Level = Spawner && !Spawner->LeaderboardMode.IsEmpty() ? Spawner->LeaderboardMode : FString(TEXT("arena"));
	return bUsingGun ? Level + TEXT("_gun") : Level; // gun runs get their own board (server MODES)
}

FString AGameFlowManager::GetModeName() const
{
	const FString Level = Spawner && !Spawner->ModeName.IsEmpty() ? Spawner->ModeName : FString(TEXT("ARENA"));
	return bUsingGun ? Level + TEXT(" GUN") : Level;
}

ULeaderboardSubsystem* AGameFlowManager::GetLeaderboard() const
{
	const UGameInstance* GameInstance = GetGameInstance();
	return GameInstance ? GameInstance->GetSubsystem<ULeaderboardSubsystem>() : nullptr;
}

// ---- Menu plumbing ----

void AGameFlowManager::SetBeamsPaused(bool bPaused, bool bRefill) const
{
	for (TActorIterator<AActor> It(GetWorld()); It; ++It)
	{
		if (UOpticBlastComponent* Beam = It->FindComponentByClass<UOpticBlastComponent>())
		{
			Beam->SetEnergyFrozen(bPaused);
			if (bRefill)
			{
				Beam->ResetEnergy();
			}
		}
	}
}

void AGameFlowManager::ClearButtons()
{
	for (int32 i = 0; i < Slots.Num(); ++i)
	{
		ConfigureButton(i, EMenuButton::None, FString(), FVector2D::ZeroVector, ButtonSize);
	}
}

void AGameFlowManager::ConfigureButton(int32 Index, EMenuButton Action, const FString& Text, const FVector2D& Position, const FVector2D& Size, float TextSize, int32 Param)
{
	if (!Slots.IsValidIndex(Index))
	{
		return;
	}
	FButtonSlot& Slot = Slots[Index];
	Slot.Action = Action;
	Slot.Param = Param;
	Slot.Position = Position;
	Slot.Size = Size;
	Slot.Highlight = 0.f;

	const FVector Location(0.f, Position.X, Position.Y);
	Slot.Panel->SetRelativeLocation(Location);
	Slot.Panel->SetRelativeScale3D(FVector(ButtonDepth, Size.X / 100.f, Size.Y / 100.f));
	Slot.Visual->SetRelativeLocation(Location + FVector(1.f, 0.f, 0.f));
	SetPanelShape(Slot.Visual, Size, Size.Y * 0.5f, ButtonFill, ButtonRim, 0.f);
	Slot.Label->SetRelativeLocation(Location + FVector(3.f, 0.f, 0.f));
	Slot.Label->SetWorldSize(TextSize);
	Slot.Label->SetText(FText::FromString(Text));

	const bool bUsed = Action != EMenuButton::None;
	Slot.Visual->SetVisibility(bUsed);
	Slot.Label->SetVisibility(bUsed);
	SetButtonCollision(Slot.Panel, false); // menus are navigated with the controller, not shot
}

void AGameFlowManager::ShowMenu(const FString& Title, const FString& Subtitle, bool bReposition)
{
	if (bReposition || !bMenuVisible)
	{
		PlaceInFrontOfPlayer();
	}
	TitleText->SetText(FText::FromString(Title));
	SubtitleText->SetText(FText::FromString(Subtitle));
	SetActorHiddenInGame(false);
	ResetFocus();
	SetMenuInputActive(true);
	bMenuVisible = true;
	if (Gun)
	{
		Gun->SetMenuOpen(true); // no shooting while a menu is open
	}
	MenuOpenTime = GetWorld()->GetTimeSeconds();
	if (Spawner)
	{
		Spawner->SetScoreboardVisible(false);
	}
}

void AGameFlowManager::HideMenu()
{
	SetActorHiddenInGame(true);
	SetMenuInputActive(false);
	Screen = EMenuScreen::None;
	bMenuVisible = false;
	if (Gun)
	{
		Gun->SetMenuOpen(false);
	}
	if (Spawner)
	{
		Spawner->SetScoreboardVisible(true);
	}
}

void AGameFlowManager::PlaceInFrontOfPlayer()
{
	const APlayerController* PC = GetWorld()->GetFirstPlayerController();
	const APlayerCameraManager* Camera = PC ? PC->PlayerCameraManager.Get() : nullptr;
	if (!Camera)
	{
		return;
	}
	const FVector Centre = Camera->GetCameraLocation() + FVector(0.0, 0.0, MenuHeightOffset);
	const float ViewYaw = Camera->GetCameraRotation().Yaw;

	// In the open arena straight ahead is always free, but in the streets the player may be facing a wall: a menu
	// placed inside a building can't be pressed. Try straight ahead, then fan out, and take the first direction with
	// a clear line to the menu (the beam has to reach it) and room for the whole menu; failing that the most open one.
	FCollisionQueryParams Params(SCENE_QUERY_STAT(MenuPlacement), false, this);
	Params.AddIgnoredActor(PC->GetPawn());
	const FCollisionObjectQueryParams Statics(ECC_WorldStatic);
	const float Reach = MenuDistance + MenuClearance;

	float BestYaw = ViewYaw;
	float BestClear = -1.f;
	float FoundDistance = -1.f; // > 0 once a direction with room for the whole menu is found
	for (const float Offset : MenuCandidateYaws)
	{
		const float Yaw = ViewYaw + Offset;
		const FVector Direction = FRotator(0.f, Yaw, 0.f).Vector();
		float Clear = Reach;
		FHitResult Hit;
		if (GetWorld()->SweepSingleByObjectType(Hit, Centre, Centre + Direction * Reach, FQuat::Identity, Statics,
			FCollisionShape::MakeSphere(MenuSightRadius), Params))
		{
			Clear = Hit.Distance;
		}
		// Full distance where there's room; straight ahead also takes a closer spot (e.g. facing a wall a couple of
		// metres away) rather than swinging the menu round to the side.
		const float Distance = Clear >= Reach ? MenuDistance : Offset == 0.f ? Clear - MenuClearance : -1.f;
		if ((Distance >= MenuDistance || Distance >= MinAheadMenuDistance) && !GetWorld()->OverlapAnyTestByObjectType(
			Centre + Direction * Distance, FRotator(0.f, Yaw, 0.f).Quaternion(), Statics,
			FCollisionShape::MakeBox(MenuFootprintHalfExtent), Params))
		{
			BestYaw = Yaw;
			FoundDistance = Distance;
			break;
		}
		if (Clear > BestClear)
		{
			BestClear = Clear;
			BestYaw = Yaw;
		}
	}

	const float Distance = FoundDistance > 0.f ? FoundDistance : FMath::Clamp(BestClear - MenuClearance, MinMenuDistance, MenuDistance);
	SetActorLocationAndRotation(Centre + FRotator(0.f, BestYaw, 0.f).Vector() * Distance, FRotator(0.f, BestYaw + 180.f, 0.f));
}

void AGameFlowManager::PressButton(EMenuButton Action, int32 Param)
{
	PlayUISound(ConfirmSound);

	switch (Action)
	{
	case EMenuButton::Start:
	case EMenuButton::Restart:
	case EMenuButton::PlayAgain:
		if (Spawner && State == EGameFlowState::Paused)
		{
			Spawner->SetGamePaused(false);
		}
		StartGame();
		break;
	case EMenuButton::Resume:
		State == EGameFlowState::Versus ? ResumeVersus() : State == EGameFlowState::Exploring ? ResumeExplore()
			: State == EGameFlowState::Horde ? ResumeHorde() : ResumeGame();
		break;
	case EMenuButton::HordeMenu:   ShowHordeLevels(); break;
	case EMenuButton::HordeSolo:   GoToLevel(Param, ELevelEntry::HordeSolo); break;
	case EMenuButton::HordeOnline: GoToLevel(Param, ELevelEntry::HordeOnline); break;
	case EMenuButton::HordeStart:  RequestHordeStart(); break;
	case EMenuButton::LeaveHorde:  LeaveHorde(); break;
	case EMenuButton::Solo:       ShowSoloLevels(); break;
	case EMenuButton::VersusMenu: ShowVersusLevels(); break;
	case EMenuButton::Options:    ShowOptions(); break;
	case EMenuButton::Back:       MenuBack(); break;
	case EMenuButton::ExploreMenu: ShowExploreLevels(); break;
	case EMenuButton::StartLevel: GoToLevel(Param, ELevelEntry::Solo); break;
	case EMenuButton::VersusLevel: GoToLevel(Param, ELevelEntry::Versus); break;
	case EMenuButton::ExploreLevel: GoToLevel(Param, ELevelEntry::Explore); break;
	case EMenuButton::Letter:
		// A on a letter: on to the next one (then OK).
		ResetFocus(Param + 1);
		break;
	case EMenuButton::LeaveVersus: LeaveVersus(); break;
	case EMenuButton::JoinRed:    StartVersus(PickerRoom, /*bBlueTeam*/ false); break;
	case EMenuButton::JoinBlue:   StartVersus(PickerRoom, /*bBlueTeam*/ true); break;
	case EMenuButton::Rematch:    if (Versus) { Versus->RequestRematch(); } break;
	case EMenuButton::MainMenu:   ShowTitle(); break;
	case EMenuButton::EditName:   ShowInitialsEditor(/*bReposition*/ false); break;
	case EMenuButton::ToggleWeapon:
		SetUseGun(!bUsingGun);
		ShowOptions();
		break;
	case EMenuButton::NameDone:
	{
		UCyclopsSaveGame* Save = UCyclopsSaveGame::LoadOrCreate();
		if (bEditingRoom)
		{
			// The letters were a versus room code, not initials.
			bEditingRoom = false;
			bEditingInitials = false;
			SetInitialsVisible(false);
			Save->LastRoom = EditInitials;
			Save->Save();
			if (bRoomForHorde)
			{
				StartHorde(EditInitials); // co-op: everyone on one side, no team to pick
			}
			else
			{
				ShowTeamPicker(EditInitials);
			}
			break;
		}
		Save->Initials = EditInitials;
		Save->Save();
		if (State == EGameFlowState::GameOver)
		{
			if (!bLastSubmitted && !bSubmitting)
			{
				SubmitLastRun();
			}
			ShowGameOver(/*bReposition*/ false);
		}
		else
		{
			ShowOptions(); // the name is edited from OPTIONS
		}
		break;
	}
	default: break;
	}
}

// ---- Controller navigation ----

void AGameFlowManager::SetMenuInputActive(bool bActive)
{
	if (bMenuInputActive == bActive || !MenuContext)
	{
		return;
	}
	const APlayerController* PC = GetWorld()->GetFirstPlayerController();
	UEnhancedInputLocalPlayerSubsystem* Input = PC ? ULocalPlayer::GetSubsystem<UEnhancedInputLocalPlayerSubsystem>(PC->GetLocalPlayer()) : nullptr;
	if (!Input)
	{
		return;
	}
	// Higher priority than walking / gameplay: while a menu is open the sticks and A / B belong to it.
	bActive ? Input->AddMappingContext(MenuContext, 5) : Input->RemoveMappingContext(MenuContext);
	bMenuInputActive = bActive;
	bNavLatched = true; // ignore a stick that's already held as the menu opens
}

void AGameFlowManager::ResetFocus(int32 Preferred)
{
	if (Slots.IsValidIndex(Preferred) && Slots[Preferred].Action != EMenuButton::None)
	{
		FocusIndex = Preferred;
		return;
	}
	for (int32 i = 0; i < Slots.Num(); ++i)
	{
		if (Slots[i].Action != EMenuButton::None)
		{
			FocusIndex = i;
			return;
		}
	}
}

void AGameFlowManager::StepLetter(int32 LetterIndex, int32 Step)
{
	if (LetterIndex < 0 || LetterIndex >= EditInitials.Len())
	{
		return;
	}
	const int32 CharsetLen = FCString::Strlen(InitialsCharset);
	int32 Index = 0;
	FString(InitialsCharset).FindChar(EditInitials[LetterIndex], Index);
	EditInitials[LetterIndex] = InitialsCharset[(Index + Step + CharsetLen) % CharsetLen];
	RefreshInitialsLetters();
}

void AGameFlowManager::MenuMove(FVector2D Direction)
{
	if (!bMenuVisible || !Slots.IsValidIndex(FocusIndex) || Direction.IsNearlyZero())
	{
		return;
	}
	const FButtonSlot& Current = Slots[FocusIndex];
	// On a letter, up / down changes it instead of moving.
	if (Current.Action == EMenuButton::Letter && FMath::Abs(Direction.Y) > FMath::Abs(Direction.X))
	{
		StepLetter(Current.Param, Direction.Y > 0.f ? 1 : -1);
		return;
	}
	// Nearest button roughly in that direction. Menu positions: X = +Y is the player's LEFT, so flip it.
	const FVector2D Wanted = Direction.GetSafeNormal();
	int32 Best = INDEX_NONE;
	float BestScore = TNumericLimits<float>::Max();
	for (int32 i = 0; i < Slots.Num(); ++i)
	{
		if (i == FocusIndex || Slots[i].Action == EMenuButton::None)
		{
			continue;
		}
		const FVector2D Offset(-(Slots[i].Position.X - Current.Position.X), Slots[i].Position.Y - Current.Position.Y);
		const float Along = FVector2D::DotProduct(Offset, Wanted);
		if (Along <= 1.f)
		{
			continue; // not in that direction
		}
		const float Across = FMath::Abs(FVector2D::CrossProduct(Offset, Wanted));
		const float Score = Along + Across * 2.f; // prefer straight lines
		if (Score < BestScore)
		{
			BestScore = Score;
			Best = i;
		}
	}
	if (Best != INDEX_NONE)
	{
		FocusIndex = Best;
		PlayUISound(PauseSound); // a tick
	}
}

void AGameFlowManager::MenuSelect()
{
	if (bMenuVisible && Slots.IsValidIndex(FocusIndex) && Slots[FocusIndex].Action != EMenuButton::None)
	{
		// Copy: pressing reconfigures the slots.
		const EMenuButton Action = Slots[FocusIndex].Action;
		const int32 Param = Slots[FocusIndex].Param;
		PressButton(Action, Param);
	}
}

void AGameFlowManager::MenuBack()
{
	if (!bMenuVisible)
	{
		return;
	}
	switch (Screen)
	{
	case EMenuScreen::SoloLevels:
	case EMenuScreen::VersusLevels:
	case EMenuScreen::ExploreLevels:
	case EMenuScreen::HordeLevels:
	case EMenuScreen::Options:
		ShowTitle(/*bReposition*/ false);
		break;
	case EMenuScreen::Name:
		State == EGameFlowState::GameOver ? ShowGameOver(false) : ShowOptions();
		break;
	case EMenuScreen::RoomCode:
		bEditingRoom = false;
		bRoomForHorde ? ShowHordeLevels() : ShowVersusLevels();
		break;
	case EMenuScreen::Horde:
		if (HordePanel == EHordePanel::Menu && Horde && Horde->GetStage() != EHordeStage::Lobby)
		{
			ResumeHorde();
		}
		break;
	case EMenuScreen::Teams:
		if (UMatchSubsystem* Match = GetGameInstance() ? GetGameInstance()->GetSubsystem<UMatchSubsystem>() : nullptr)
		{
			Match->Leave(); // stop peeking
		}
		LeaveTeamPicker();
		ShowRoomEditor();
		break;
	case EMenuScreen::Pause:
		State == EGameFlowState::Exploring ? ResumeExplore() : ResumeGame();
		break;
	case EMenuScreen::Versus:
		if (VersusPanel == EVersusPanel::Pause && bVersusPlaced && Versus && Versus->IsRoundActive())
		{
			ResumeVersus();
		}
		break;
	default:
		break; // main menu / game over: nowhere to go back to
	}
}

FString AGameFlowManager::GetFocusedLabel() const
{
	return bMenuVisible && Slots.IsValidIndex(FocusIndex) ? Slots[FocusIndex].Label->Text.ToString() : FString();
}

void AGameFlowManager::HandleMenuSelectInput(const FInputActionValue& Value)
{
	MenuSelect();
}

void AGameFlowManager::HandleMenuBackInput(const FInputActionValue& Value)
{
	MenuBack();
}

void AGameFlowManager::UpdateMenuNavigation(float DeltaSeconds)
{
	const APlayerController* PC = GetWorld()->GetFirstPlayerController();
	const UEnhancedInputLocalPlayerSubsystem* Input = PC ? ULocalPlayer::GetSubsystem<UEnhancedInputLocalPlayerSubsystem>(PC->GetLocalPlayer()) : nullptr;
	const UEnhancedPlayerInput* PlayerInput = Input ? Input->GetPlayerInput() : nullptr;
	if (!PlayerInput || !MenuNavAction)
	{
		return;
	}
	const FVector2D Stick = PlayerInput->GetActionValue(MenuNavAction).Get<FVector2D>();
	const float Magnitude = Stick.Size();
	if (Magnitude < NavRelease)
	{
		bNavLatched = false;
		return;
	}
	if (Magnitude < NavPress)
	{
		return;
	}
	// Snap to the main direction, so a slightly diagonal push still goes straight.
	const FVector2D Direction = FMath::Abs(Stick.X) > FMath::Abs(Stick.Y) ? FVector2D(FMath::Sign(Stick.X), 0.f) : FVector2D(0.f, FMath::Sign(Stick.Y));
	if (!bNavLatched)
	{
		MenuMove(Direction);
		bNavLatched = true;
		NavRepeatTime = NavFirstRepeat;
	}
	else if ((NavRepeatTime -= DeltaSeconds) <= 0.f)
	{
		MenuMove(Direction); // held: repeat (letters step quickly)
		NavRepeatTime = NavRepeat;
	}
}

void AGameFlowManager::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!bMenuVisible)
	{
		return;
	}

	const float Now = GetWorld()->GetTimeSeconds();
	AnimateGraphic(Now);

	UpdateMenuNavigation(DeltaSeconds);
	if (Screen == EMenuScreen::Teams && (PickerPeekTimer -= DeltaSeconds) <= 0.f)
	{
		PickerPeekTimer = 2.f;
		if (UMatchSubsystem* Match = GetGameInstance() ? GetGameInstance()->GetSubsystem<UMatchSubsystem>() : nullptr)
		{
			Match->Peek(PickerRoom);
		}
	}

	// Highlight: the focused button glows and swells (eased so moving the focus reads smoothly).
	for (int32 i = 0; i < Slots.Num(); ++i)
	{
		FButtonSlot& Slot = Slots[i];
		if (Slot.Action == EMenuButton::None)
		{
			continue;
		}
		Slot.Highlight = FMath::FInterpTo(Slot.Highlight, i == FocusIndex ? 1.f : 0.f, DeltaSeconds, 18.f);
		const float Fraction = Slot.Highlight;
		const float Swell = 1.f + 0.12f * Fraction;
		Slot.Visual->SetCustomPrimitiveDataFloat(3, Fraction); // Glow
		Slot.Visual->SetRelativeScale3D(FVector(Slot.Size.Y * Swell / 100.f, Slot.Size.X * Swell / 100.f, 1.f));
		Slot.Panel->SetRelativeScale3D(FVector(ButtonDepth, Slot.Size.X * Swell / 100.f, Slot.Size.Y * Swell / 100.f));
	}
}

void AGameFlowManager::PlayUISound(USoundBase* Sound) const
{
	if (Sound)
	{
		UGameplayStatics::PlaySound2D(this, Sound);
	}
}
