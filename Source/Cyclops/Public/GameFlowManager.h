#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "GameFlowManager.generated.h"

class AEnemySpawner;
class AHandGun;
class AVersusMatch;
enum class EVersusEvent : uint8;
class AHordeMatch;
enum class EHordeEvent : uint8;

/** Which horde panel the menu is showing (None = playing, menu hidden). */
enum class EHordePanel : uint8
{
	None,
	Menu,   // lobby (online, before the start) / pause
	Down,   // we are down: until the next wave
	Over,   // everyone went down: play again / leave
};

/** Which versus panel the menu is showing (None = playing, menu hidden). */
enum class EVersusPanel : uint8
{
	None,
	Pause,    // pause / waiting for an opponent / connection error
	Death,    // shot: until we respawn
	Results,  // round over: rematch / leave
};
struct FLeaderboardResult;
struct FRunResult;
class UInputAction;
class UMaterialInterface;
class USoundBase;
class UStaticMesh;
class UStaticMeshComponent;
class UTextRenderComponent;
struct FInputActionValue;

UENUM(BlueprintType)
enum class EGameFlowState : uint8
{
	Title,
	Playing,
	Paused,
	GameOver,
	Versus,      // online match (AVersusMatch); menu shows its status / pause
	Exploring,   // walking around a level with no enemies (the menu, when open, is the explore pause)
	Horde,       // co-op wave survival (AHordeMatch), alone or online
};

UENUM()
enum class EMenuButton : uint8
{
	None,
	Start,
	Resume,
	Restart,
	MainMenu,
	PlayAgain,
	EditName,
	Letter,       // initials / room code letter; Param = letter index (stick up/down changes it)
	NameDone,
	ToggleWeapon, // optic blast <-> hand gun
	LeaveVersus,
	Rematch,
	Solo,         // main menu -> solo level list
	VersusMenu,   // main menu -> versus level list
	Options,
	Back,
	StartLevel,   // Param = index into the level table (solo)
	VersusLevel,  // Param = index into the level table (versus: then room code)
	ExploreMenu,  // main menu -> explore level list
	ExploreLevel, // Param = index into the level table (explore: walk around, no enemies)
	JoinRed,
	JoinBlue,
	HordeMenu,    // main menu -> horde level list
	HordeSolo,    // Param = index into the level table (horde alone)
	HordeOnline,  // Param = index into the level table (horde online: then room code)
	HordeStart,   // host: start / play again
	LeaveHorde,
};

/** How a level picked from the menu is entered. */
enum class ELevelEntry : uint8
{
	Solo,
	Versus,
	Explore,
	HordeSolo,
	HordeOnline,
};

/** Which menu page is up. */
enum class EMenuScreen : uint8
{
	None,
	Main,
	SoloLevels,
	VersusLevels,
	ExploreLevels,
	HordeLevels,
	Horde,       // a horde panel (see EHordePanel)
	Options,
	Name,        // initials editor
	RoomCode,
	Teams,       // pick Red or Blue for the room
	Pause,
	GameOver,
	Versus,      // a versus panel (see EVersusPanel)
};

/**
 * Main menu, pause and game-over screens for VR, operated with the controller: either stick moves the highlight,
 * A / X selects, B / Y goes back (IMC_MenuNav, only active while a menu is open). The menu is this actor; it
 * repositions itself in front of the player's view whenever it opens.
 *
 * Main menu: SOLO (level list) / VERSUS (level list -> room code -> team) / EXPLORE (level list: walk around with
 * no enemies) / OPTIONS (weapon, name).
 *
 * Pause is a soft pause: the spawner stops and enemies freeze, but the engine keeps running so the
 * HMD, hands and beam still work (a real game pause would freeze the player's hands).
 */
UCLASS()
class CYCLOPS_API AGameFlowManager : public AActor
{
	GENERATED_BODY()

public:
	AGameFlowManager();

	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void ShowTitle(bool bReposition = true);

	/** Switches between the optic blast and the hand gun (only where the spawner allows the gun). Remembered. */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void SetUseGun(bool bUseGun);

	UFUNCTION(BlueprintPure, Category = "Game Flow")
	bool IsUsingGun() const { return bUsingGun; }

	UFUNCTION(BlueprintPure, Category = "Game Flow")
	AHandGun* GetGun() const { return Gun; }

	/** Joins an online match in Room (3 x A-Z/0-9) on Red or Blue: gun only, no enemies. Where the spawner allows it. */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void StartVersus(const FString& Room, bool bBlueTeam);

	/** The team picker for Room: shows who's on Red and Blue (refreshed every couple of seconds). */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void ShowTeamPicker(const FString& Room);

	/** Leaves the match and returns to the title. */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void LeaveVersus();

	UFUNCTION(BlueprintPure, Category = "Game Flow")
	AVersusMatch* GetVersus() const { return Versus; }

	/** HORDE (co-op waves) in this level: Room empty = alone, else the online room (3 x A-Z/0-9). Gun only. */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void StartHorde(const FString& Room);

	/** Leaves the horde game and returns to the title. */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void LeaveHorde();

	/** Host: start the game from the lobby / play again (tests; the menu's START button). */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void RequestHordeStart();

	UFUNCTION(BlueprintPure, Category = "Game Flow")
	AHordeMatch* GetHorde() const { return Horde; }

	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void StartGame();

	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void PauseGame();

	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void ResumeGame();

	UFUNCTION(BlueprintPure, Category = "Game Flow")
	EGameFlowState GetFlowState() const { return State; }

	/**
	 * Every menu level. Not used at runtime (the menu opens levels by path): it's a reference so that cooking any level
	 * pulls in the others - Quick Launch cooks only the map open in the editor plus what it references, and the rest
	 * then fall back to L_Arena on the Quest. Set on the placed menu in every level (Saved/ClaudeTools/set_cook_levels.py).
	 */
	UPROPERTY(EditAnywhere, Category = "Game Flow|Levels")
	TArray<TSoftObjectPtr<UWorld>> LevelsToCook;

	/** The spawner in this level that this manager drives. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow")
	TObjectPtr<AEnemySpawner> Spawner;

	/** Spawned into the player's hand when the gun is selected. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Weapons")
	TSubclassOf<AHandGun> GunClass;

	/** Pause / resume (and start, from the title). */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Input")
	TObjectPtr<UInputAction> PauseAction;

	/** Menu controls, added only while a menu is open (must also be a Default Mapping Context for OpenXR). */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Input")
	TObjectPtr<class UInputMappingContext> MenuContext;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Input")
	TObjectPtr<UInputAction> MenuNavAction;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Input")
	TObjectPtr<UInputAction> MenuSelectAction;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Input")
	TObjectPtr<UInputAction> MenuBackAction;

	/** Moves the highlight one button in Direction (menu space: X = player's right, Y = up). For tests / desktop. */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void MenuMove(FVector2D Direction);

	/** Presses the highlighted button (A). */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void MenuSelect();

	/** Back (B). */
	UFUNCTION(BlueprintCallable, Category = "Game Flow")
	void MenuBack();

	/** Label of the highlighted button (tests). */
	UFUNCTION(BlueprintPure, Category = "Game Flow")
	FString GetFocusedLabel() const;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Game Flow|Menu", meta = (Units = "cm"))
	float MenuDistance = 260.f;

	/** Menu centre relative to eye height. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Game Flow|Menu", meta = (Units = "cm"))
	float MenuHeightOffset = -15.f;

	/** Invisible hit volume for each button (a 100 cm cube). */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets")
	TObjectPtr<UStaticMesh> ButtonMesh;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets")
	TObjectPtr<UMaterialInterface> ButtonMaterial;

	/** Flat 100 cm plane used for the panel and button visuals. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets")
	TObjectPtr<UStaticMesh> PanelMesh;

	/** Rounded-rect material driven by custom primitive data (size, radius, glow, fill, rim). */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets")
	TObjectPtr<UMaterialInterface> PanelMaterial;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets|Graphic")
	TObjectPtr<UStaticMesh> GraphicSphereMesh;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets|Graphic")
	TObjectPtr<UStaticMesh> GraphicCubeMesh;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets|Graphic")
	TObjectPtr<UStaticMesh> GraphicCylinderMesh;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets|Graphic")
	TObjectPtr<UMaterialInterface> BatBodyMaterial;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets|Graphic")
	TObjectPtr<UMaterialInterface> BatWingMaterial;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets|Graphic")
	TObjectPtr<UMaterialInterface> BatEyeMaterial;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets|Graphic")
	TObjectPtr<UMaterialInterface> GraphicBeamMaterial;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets|Graphic")
	TObjectPtr<UMaterialInterface> GraphicBeamGlowMaterial;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets")
	TObjectPtr<USoundBase> ConfirmSound;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Game Flow|Assets")
	TObjectPtr<USoundBase> PauseSound;

protected:
	virtual void OnConstruction(const FTransform& Transform) override;
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;

private:
	struct FButtonSlot
	{
		UStaticMeshComponent* Panel = nullptr;   // sizing/placement anchor (no collision: menus aren't shot any more)
		UStaticMeshComponent* Visual = nullptr;  // rounded pill
		UTextRenderComponent* Label = nullptr;
		EMenuButton Action = EMenuButton::None;
		int32 Param = 0;
		FVector2D Position = FVector2D::ZeroVector; // menu plane (Y = player's left, Z up)
		FVector2D Size = FVector2D::ZeroVector;  // cm, horizontal x vertical
		float Highlight = 0.f;                   // eases towards 1 while focused
	};

	// Controller navigation.
	void SetMenuInputActive(bool bActive);
	void HandleMenuSelectInput(const FInputActionValue& Value);
	void HandleMenuBackInput(const FInputActionValue& Value);
	void UpdateMenuNavigation(float DeltaSeconds);
	/** Focus the first used button (or keep the current one if still valid). */
	void ResetFocus(int32 Preferred = 0);
	void StepLetter(int32 LetterIndex, int32 Step);
	// Menu pages.
	void ShowSoloLevels();
	void ShowVersusLevels();
	void ShowExploreLevels();
	void ShowOptions();
	void RefreshTeamPicker();
	void LeaveTeamPicker();
	/** Travels to (or starts in) a level from the level table: a solo run, the room code editor (versus) or explore. */
	void GoToLevel(int32 LevelIndex, ELevelEntry Entry);

	/** Explore: free walking from the level's start, no enemies or score; the pause button opens RESUME / MAIN MENU. */
	void StartExplore();
	void PauseExplore();
	void ResumeExplore();
	void EndExplore();

	void HandlePauseInput(const FInputActionValue& Value);
	/** Position is (Y, Z) on the menu plane; +Y is the player's left. */
	void ConfigureButton(int32 Index, EMenuButton Action, const FString& Text, const FVector2D& Position, const FVector2D& Size, float TextSize = 7.5f, int32 Param = 0);
	void ClearButtons();
	void ShowMenu(const FString& Title, const FString& Subtitle, bool bReposition = true);
	void HideMenu();
	void PlaceInFrontOfPlayer();
	void PressButton(EMenuButton Action, int32 Param);

	// Game over / initials / leaderboard.
	void HandleRunEnded(const FRunResult& Result);
	void ShowGameOver(bool bReposition);
	void ShowInitialsEditor(bool bReposition);
	void RefreshGameOverText();
	void RefreshInitialsLetters();
	void SubmitLastRun();
	void FetchLeaderboard();
	void ApplyLeaderboard(const FLeaderboardResult& Result, bool bFromSubmit);
	void SetLeaderboardMessage(const FString& Message);
	void SetLeaderboardVisible(bool bVisible);
	void SetInitialsVisible(bool bVisible);
	class ULeaderboardSubsystem* GetLeaderboard() const;
	/** Leaderboard / best-score key and display name of this level (from the spawner). */
	FString GetMode() const;
	FString GetModeName() const;
	void PlayUISound(USoundBase* Sound) const;
	bool IsGunAllowed() const;
	/** Enables the optic blast(s) or spawns the gun, and updates mode-dependent text. */
	void ApplyWeapon(bool bUseGun);
	// Versus.
	void ShowRoomEditor();
	void ShowVersusPanel(EVersusPanel Panel, bool bReposition);
	void PauseVersus();
	void ResumeVersus();
	void HandleVersusEvent(EVersusEvent Event);
	// Horde.
	bool IsHordeLevel() const;
	void ShowHordeLevels();
	void ShowHordePanel(EHordePanel Panel, bool bReposition);
	void PauseHorde();
	void ResumeHorde();
	void HandleHordeEvent(EHordeEvent Event);
	/** Applies pause state to every optic blast in the world (energy frozen while paused). */
	void SetBeamsPaused(bool bPaused, bool bRefill) const;
	void ApplyMeshesAndMaterials();
	void AnimateGraphic(float Time);

	UPROPERTY(VisibleAnywhere, Category = "Game Flow")
	TObjectPtr<USceneComponent> MenuRoot;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow")
	TObjectPtr<UTextRenderComponent> TitleText;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow")
	TObjectPtr<UTextRenderComponent> SubtitleText;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow")
	TObjectPtr<UStaticMeshComponent> BackgroundPanel;

	/** Centre, left, right: invisible hit volumes the beam presses. */
	// Transient: rebuilt by the constructor, so placed instances pick up a changed button count.
	UPROPERTY(VisibleAnywhere, Transient, Category = "Game Flow")
	TArray<TObjectPtr<UStaticMeshComponent>> ButtonPanels;

	/** Rounded pill visuals, one per button. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "Game Flow")
	TArray<TObjectPtr<UStaticMeshComponent>> ButtonVisuals;

	// Title graphic: a bat getting zapped.
	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Graphic")
	TObjectPtr<USceneComponent> GraphicBat;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Graphic")
	TObjectPtr<UStaticMeshComponent> GraphicBatBody;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Graphic")
	TArray<TObjectPtr<UStaticMeshComponent>> GraphicBatEyes;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Graphic")
	TArray<TObjectPtr<USceneComponent>> GraphicWingPivots;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Graphic")
	TArray<TObjectPtr<UStaticMeshComponent>> GraphicWings;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Graphic")
	TObjectPtr<UStaticMeshComponent> GraphicBeam;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Graphic")
	TObjectPtr<UStaticMeshComponent> GraphicBeamGlow;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Graphic")
	TObjectPtr<UStaticMeshComponent> GraphicImpact;

	UPROPERTY(VisibleAnywhere, Transient, Category = "Game Flow")
	TArray<TObjectPtr<UTextRenderComponent>> ButtonLabels;

	// Initials editor: three big letters.
	UPROPERTY(VisibleAnywhere, Transient, Category = "Game Flow|Initials")
	TArray<TObjectPtr<UTextRenderComponent>> InitialLetters;

	// Leaderboard side panel, angled in on the player's right.
	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Leaderboard")
	TObjectPtr<USceneComponent> LeaderboardRoot;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Leaderboard")
	TObjectPtr<UStaticMeshComponent> LeaderboardPanel;

	UPROPERTY(VisibleAnywhere, Category = "Game Flow|Leaderboard")
	TObjectPtr<UTextRenderComponent> LeaderboardTitle;

	/** Rank, name, score columns (one line per entry), then a centred status message. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "Game Flow|Leaderboard")
	TArray<TObjectPtr<UTextRenderComponent>> LeaderboardColumns;

	UPROPERTY(Transient)
	TObjectPtr<AHandGun> Gun;

	UPROPERTY(Transient)
	TObjectPtr<AVersusMatch> Versus;

	UPROPERTY(Transient)
	TObjectPtr<AHordeMatch> Horde;

	EHordePanel HordePanel = EHordePanel::None;
	bool bRoomForHorde = false;  // the room code being edited is for horde (not versus)
	bool bEditingRoom = false;   // the initials editor is picking a versus room code
	bool bVersusPlaced = false;  // moved to our start position (once per match)
	EVersusPanel VersusPanel = EVersusPanel::None;

	TArray<FButtonSlot> Slots;
	EGameFlowState State = EGameFlowState::Title;
	bool bUsingGun = false;
	bool bMenuVisible = false;
	float MenuOpenTime = 0.f;
	EMenuScreen Screen = EMenuScreen::None;
	int32 FocusIndex = 0;
	bool bNavLatched = false;     // stick pushed: wait for it to centre (or the repeat delay) before moving again
	float NavRepeatTime = 0.f;
	bool bMenuInputActive = false;
	FString PickerRoom;            // team picker: the room being peeked at
	float PickerPeekTimer = 0.f;
	FDelegateHandle PickerHandle;

	// Last finished run.
	int32 LastScore = 0;
	int32 LastKills = 0;
	float LastDuration = 0.f;
	int32 LastRank = 0;
	bool bLastWasBest = false;
	bool bLastCompleted = false;
	int32 LastFinishBonus = 0;
	bool bLastSubmitted = false;
	bool bSubmitting = false;
	bool bLastSubmitOnline = false;

	FString EditInitials;
	bool bEditingInitials = false;
	int32 LeaderboardRequestId = 0;
};
