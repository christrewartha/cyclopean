#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "Subsystems/GameInstanceSubsystem.h"
#include "MatchSubsystem.generated.h"

class FJsonObject;
class IWebSocket;

UENUM(BlueprintType)
enum class EMatchStatus : uint8
{
	Offline,
	Connecting,
	Browsing,  // connected, not in a room (team picker: peeking at a room)
	Waiting,   // in the room, nobody else there
	Paired,    // in the room with at least one other player
	Error,     // see GetLastError(); call Leave() before joining again
};

UENUM(BlueprintType)
enum class EMatchTeam : uint8
{
	Red,
	Blue,
};

/** Another player in the room. */
struct FMatchPlayer
{
	FString Name;
	EMatchTeam Team = EMatchTeam::Red;
	bool bBot = false;
};

/** "RED" / "BLUE" */
inline FString MatchTeamName(EMatchTeam Team) { return Team == EMatchTeam::Red ? TEXT("RED") : TEXT("BLUE"); }

DECLARE_MULTICAST_DELEGATE(FOnMatchStatusChanged);
/** A message from another player: its "t" type, the sender's id and the whole JSON object. */
DECLARE_MULTICAST_DELEGATE_ThreeParams(FOnMatchMessage, const FString& /*Type*/, int32 /*From*/, const TSharedRef<FJsonObject>& /*Message*/);
/** Someone joined (bJoined) or left. */
DECLARE_MULTICAST_DELEGATE_TwoParams(FOnMatchPlayer, int32 /*Id*/, bool /*bJoined*/);

/**
 * Connection to the versus relay (Server/leaderboard/relay.py, protocol 2): peeks at a room's teams, joins it on
 * Red or Blue, and passes JSON messages to and from the other players. Knows nothing about gameplay -
 * AVersusMatch builds on it.
 *
 * Lives on the game instance. Server URL = the leaderboard URL with https -> wss + /ws/v1/match; override with the
 * console variable cyclops.MatchUrl (in quotes: the console treats // as a comment).
 */
UCLASS()
class CYCLOPS_API UMatchSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	/** Asks who's on each team in Room (connects first if needed). Answer: OnRoomInfo, then GetRoomNames. */
	void Peek(const FString& Room);

	/** Joins Room (3 x A-Z / 0-9) as Name on Team. Uses the peek connection if there is one. */
	/** Mode keeps rooms of different game modes apart on the relay ("versus" = the original rooms, "horde" = co-op). */
	void Join(const FString& Room, const FString& Name, EMatchTeam Team, const FString& Mode = TEXT("versus"));
	void Leave();

	/** Sends a message to everyone else in the room (dropped unless in a room). Type becomes the "t" field. */
	void Send(const FString& Type, const TSharedRef<FJsonObject>& Message);

	EMatchStatus GetStatus() const { return Status; }
	bool IsPaired() const { return Status == EMatchStatus::Paired; }
	bool IsInRoom() const { return Status == EMatchStatus::Waiting || Status == EMatchStatus::Paired; }
	const FString& GetRoom() const { return Room; }
	const FString& GetLastError() const { return LastError; }
	/** Our id in the room (ids grow in join order); -1 before joining. */
	int32 GetLocalId() const { return LocalId; }
	EMatchTeam GetLocalTeam() const { return LocalTeam; }
	const TMap<int32, FMatchPlayer>& GetPlayers() const { return Players; }
	const FMatchPlayer* FindPlayer(int32 Id) const { return Players.Find(Id); }
	/** Names on a team from the last peek. */
	const TArray<FString>& GetRoomNames(EMatchTeam Team) const { return Team == EMatchTeam::Red ? PeekRed : PeekBlue; }
	int32 GetMaxPerTeam() const { return MaxPerTeam; }
	/** Latest round trip to the relay, in ms (-1 until measured). */
	float GetRoundTripMs() const { return RoundTripMs; }

	FOnMatchStatusChanged OnStatusChanged;
	FOnMatchStatusChanged OnRoomInfo;
	FOnMatchMessage OnMessage;
	FOnMatchPlayer OnPlayerChanged;

	static FString GetServerUrl();
	static FString TeamName(EMatchTeam Team) { return MatchTeamName(Team); }

private:
	void Connect();
	void SetStatus(EMatchStatus NewStatus, const FString& Error = FString());
	void HandleConnected();
	void HandleConnectionError(const FString& Error);
	void HandleClosed(int32 Code, const FString& Reason, bool bWasClean);
	void HandleMessage(const FString& Text);
	void SendRaw(const TSharedRef<FJsonObject>& Message);
	void SendJoin();
	void SendPeek();
	bool Tick(float DeltaSeconds);

	TSharedPtr<IWebSocket> Socket;
	FTSTicker::FDelegateHandle TickHandle;
	EMatchStatus Status = EMatchStatus::Offline;
	FString Room;
	FString Name;
	FString Mode = TEXT("versus");
	FString LastError;
	EMatchTeam LocalTeam = EMatchTeam::Red;
	int32 LocalId = -1;
	TMap<int32, FMatchPlayer> Players;
	TArray<FString> PeekRed;
	TArray<FString> PeekBlue;
	int32 MaxPerTeam = 4;
	bool bWantJoin = false;  // join once connected
	bool bWantPeek = false;  // peek once connected
	float RoundTripMs = -1.f;
	double LastPingTime = 0.0;
};
