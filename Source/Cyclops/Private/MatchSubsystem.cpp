#include "MatchSubsystem.h"

#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "IWebSocket.h"
#include "LeaderboardConfig.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/DateTime.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "WebSocketsModule.h"

DEFINE_LOG_CATEGORY_STATIC(LogMatch, Log, All);

namespace
{
	constexpr int32 ProtocolVersion = 2; // must match relay.py PROTOCOL
	const TCHAR* MatchPath = TEXT("/ws/v2/match"); // protocol 2 (v0.5 used /ws/v1/match)
	constexpr double PingInterval = 3.0; // keeps the connection alive through Cloudflare and measures lag

	TAutoConsoleVariable<FString> CVarMatchUrl(
		TEXT("cyclops.MatchUrl"), TEXT(""),
		TEXT("Versus relay URL override, e.g. \"ws://127.0.0.1:8797/ws/v1/match\" (quoted). Empty = derived from the leaderboard URL."));

	EMatchTeam ParseTeam(const FString& Team)
	{
		return Team == TEXT("blue") ? EMatchTeam::Blue : EMatchTeam::Red;
	}

	void ReadNames(const TSharedPtr<FJsonObject>& Json, const TCHAR* Field, TArray<FString>& Out)
	{
		Out.Reset();
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		if (Json->TryGetArrayField(Field, Values))
		{
			for (const TSharedPtr<FJsonValue>& Value : *Values)
			{
				Out.Add(Value->AsString());
			}
		}
	}
}

void UMatchSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);
	FModuleManager::Get().LoadModuleChecked<FWebSocketsModule>(TEXT("WebSockets"));
	TickHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateUObject(this, &UMatchSubsystem::Tick), 0.5f);
}

void UMatchSubsystem::Deinitialize()
{
	FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
	Leave();
	Super::Deinitialize();
}

FString UMatchSubsystem::GetServerUrl()
{
	const FString Override = CVarMatchUrl.GetValueOnGameThread();
	if (!Override.IsEmpty())
	{
		return Override;
	}
	FString Url = FString(CYCLOPS_LEADERBOARD_URL);
	Url.ReplaceInline(TEXT("https://"), TEXT("wss://"));
	Url.ReplaceInline(TEXT("http://"), TEXT("ws://"));
	return Url.IsEmpty() ? Url : Url + MatchPath;
}

void UMatchSubsystem::Connect()
{
	if (Socket.IsValid())
	{
		return;
	}
	const FString Url = GetServerUrl();
	if (Url.IsEmpty())
	{
		SetStatus(EMatchStatus::Error, TEXT("No server configured"));
		return;
	}
	Socket = FWebSocketsModule::Get().CreateWebSocket(Url);
	Socket->OnConnected().AddUObject(this, &UMatchSubsystem::HandleConnected);
	Socket->OnConnectionError().AddUObject(this, &UMatchSubsystem::HandleConnectionError);
	Socket->OnClosed().AddUObject(this, &UMatchSubsystem::HandleClosed);
	Socket->OnMessage().AddUObject(this, &UMatchSubsystem::HandleMessage);
	UE_LOG(LogMatch, Log, TEXT("Connecting to %s"), *Url);
	SetStatus(EMatchStatus::Connecting);
	Socket->Connect();
}

void UMatchSubsystem::Peek(const FString& InRoom)
{
	if (IsInRoom())
	{
		return;
	}
	Room = InRoom.ToUpper();
	bWantPeek = true;
	if (Socket.IsValid() && Socket->IsConnected())
	{
		SendPeek();
	}
	else
	{
		Connect();
	}
}

void UMatchSubsystem::Join(const FString& InRoom, const FString& InName, EMatchTeam Team, const FString& InMode)
{
	if (IsInRoom())
	{
		Leave();
	}
	Room = InRoom.ToUpper();
	Name = InName.Len() == 3 ? InName.ToUpper()
		: FString::Printf(TEXT("P%02d"), static_cast<int32>(FDateTime::Now().GetTicks() / ETimespan::TicksPerMillisecond % 100));
	LocalTeam = Team;
	Mode = InMode;
	bWantJoin = true;
	if (Socket.IsValid() && Socket->IsConnected())
	{
		SendJoin();
	}
	else
	{
		Connect();
	}
}

void UMatchSubsystem::Leave()
{
	if (Socket.IsValid())
	{
		// Unbind first: closing must not report "connection lost" for a deliberate leave.
		Socket->OnConnected().RemoveAll(this);
		Socket->OnConnectionError().RemoveAll(this);
		Socket->OnClosed().RemoveAll(this);
		Socket->OnMessage().RemoveAll(this);
		Socket->Close();
		Socket.Reset();
	}
	LocalId = -1;
	Players.Reset();
	PeekRed.Reset();
	PeekBlue.Reset();
	bWantJoin = false;
	bWantPeek = false;
	RoundTripMs = -1.f;
	if (Status != EMatchStatus::Offline)
	{
		SetStatus(EMatchStatus::Offline);
	}
}

void UMatchSubsystem::SetStatus(EMatchStatus NewStatus, const FString& Error)
{
	Status = NewStatus;
	LastError = Error;
	if (!Error.IsEmpty())
	{
		UE_LOG(LogMatch, Warning, TEXT("Match error: %s"), *Error);
	}
	OnStatusChanged.Broadcast();
}

void UMatchSubsystem::HandleConnected()
{
	if (bWantJoin)
	{
		SendJoin();
	}
	else
	{
		SetStatus(EMatchStatus::Browsing);
		if (bWantPeek)
		{
			SendPeek();
		}
	}
}

void UMatchSubsystem::SendJoin()
{
	bWantJoin = false;
	const TSharedRef<FJsonObject> JoinMessage = MakeShared<FJsonObject>();
	JoinMessage->SetStringField(TEXT("t"), TEXT("join"));
	JoinMessage->SetStringField(TEXT("room"), Room);
	JoinMessage->SetStringField(TEXT("name"), Name);
	JoinMessage->SetStringField(TEXT("team"), LocalTeam == EMatchTeam::Blue ? TEXT("blue") : TEXT("red"));
	JoinMessage->SetNumberField(TEXT("v"), ProtocolVersion);
	if (Mode != TEXT("versus"))
	{
		JoinMessage->SetStringField(TEXT("mode"), Mode); // older relays ignore it (rooms then shared with versus)
	}
	// For the server's playtest stats (relay ignores them): which level, which build.
	if (const UWorld* World = GetWorld())
	{
		JoinMessage->SetStringField(TEXT("map"), UWorld::RemovePIEPrefix(World->GetMapName()));
	}
	FString Version;
	GConfig->GetString(TEXT("/Script/AndroidRuntimeSettings.AndroidRuntimeSettings"), TEXT("VersionDisplayName"), Version, GEngineIni);
	JoinMessage->SetStringField(TEXT("ver"), Version);
	UE_LOG(LogMatch, Log, TEXT("Joining room %s as %s (%s)"), *Room, *Name, *TeamName(LocalTeam));
	SendRaw(JoinMessage);
}

void UMatchSubsystem::SendPeek()
{
	bWantPeek = false;
	const TSharedRef<FJsonObject> PeekMessage = MakeShared<FJsonObject>();
	PeekMessage->SetStringField(TEXT("t"), TEXT("peek"));
	PeekMessage->SetStringField(TEXT("room"), Room);
	SendRaw(PeekMessage);
}

void UMatchSubsystem::HandleConnectionError(const FString& Error)
{
	SetStatus(EMatchStatus::Error, FString::Printf(TEXT("Can't reach the server (%s)"), *Error));
}

void UMatchSubsystem::HandleClosed(int32 Code, const FString& Reason, bool bWasClean)
{
	if (Status != EMatchStatus::Error && Status != EMatchStatus::Offline)
	{
		SetStatus(EMatchStatus::Error, TEXT("Connection lost"));
	}
}

void UMatchSubsystem::HandleMessage(const FString& Text)
{
	TSharedPtr<FJsonObject> Json;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Json) || !Json.IsValid())
	{
		return;
	}
	const FString Type = Json->GetStringField(TEXT("t"));
	if (Type == TEXT("room"))
	{
		ReadNames(Json, TEXT("red"), PeekRed);
		ReadNames(Json, TEXT("blue"), PeekBlue);
		Json->TryGetNumberField(TEXT("max"), MaxPerTeam);
		OnRoomInfo.Broadcast();
	}
	else if (Type == TEXT("joined"))
	{
		LocalId = static_cast<int32>(Json->GetNumberField(TEXT("id")));
		LocalTeam = ParseTeam(Json->GetStringField(TEXT("team")));
		Players.Reset();
		const TArray<TSharedPtr<FJsonValue>>* Others = nullptr;
		if (Json->TryGetArrayField(TEXT("players"), Others))
		{
			for (const TSharedPtr<FJsonValue>& Value : *Others)
			{
				const TSharedPtr<FJsonObject>& Player = Value->AsObject();
				Players.Add(static_cast<int32>(Player->GetNumberField(TEXT("id"))),
					{ Player->GetStringField(TEXT("name")), ParseTeam(Player->GetStringField(TEXT("team"))), Player->GetBoolField(TEXT("bot")) });
			}
		}
		UE_LOG(LogMatch, Log, TEXT("Joined room %s as #%d (%s) with %d others"), *Room, LocalId, *TeamName(LocalTeam), Players.Num());
		SetStatus(Players.Num() ? EMatchStatus::Paired : EMatchStatus::Waiting);
	}
	else if (Type == TEXT("peer"))
	{
		const int32 Id = static_cast<int32>(Json->GetNumberField(TEXT("id")));
		FMatchPlayer& Player = Players.Add(Id);
		Player.Name = Json->GetStringField(TEXT("name"));
		Player.Team = ParseTeam(Json->GetStringField(TEXT("team")));
		Json->TryGetBoolField(TEXT("bot"), Player.bBot);
		UE_LOG(LogMatch, Log, TEXT("%s joined %s"), *Player.Name, *TeamName(Player.Team));
		OnPlayerChanged.Broadcast(Id, true);
		SetStatus(EMatchStatus::Paired);
	}
	else if (Type == TEXT("left"))
	{
		const int32 Id = static_cast<int32>(Json->GetNumberField(TEXT("id")));
		if (const FMatchPlayer* Player = Players.Find(Id))
		{
			UE_LOG(LogMatch, Log, TEXT("%s left"), *Player->Name);
		}
		Players.Remove(Id);
		OnPlayerChanged.Broadcast(Id, false);
		SetStatus(Players.Num() ? EMatchStatus::Paired : EMatchStatus::Waiting);
	}
	else if (Type == TEXT("error"))
	{
		SetStatus(EMatchStatus::Error, Json->GetStringField(TEXT("msg")));
	}
	else if (Type == TEXT("pong"))
	{
		double Sent = 0.0;
		if (Json->TryGetNumberField(TEXT("c"), Sent))
		{
			RoundTripMs = static_cast<float>((FPlatformTime::Seconds() - Sent) * 1000.0);
		}
	}
	else if (IsInRoom())
	{
		int32 From = -1;
		Json->TryGetNumberField(TEXT("from"), From);
		OnMessage.Broadcast(Type, From, Json.ToSharedRef());
	}
}

void UMatchSubsystem::Send(const FString& Type, const TSharedRef<FJsonObject>& Message)
{
	if (!IsInRoom())
	{
		return;
	}
	Message->SetStringField(TEXT("t"), Type);
	SendRaw(Message);
}

void UMatchSubsystem::SendRaw(const TSharedRef<FJsonObject>& Message)
{
	if (!Socket.IsValid() || !Socket->IsConnected())
	{
		return;
	}
	FString Text;
	const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text);
	FJsonSerializer::Serialize(Message, Writer);
	Socket->Send(Text);
}

bool UMatchSubsystem::Tick(float DeltaSeconds)
{
	const double Now = FPlatformTime::Seconds();
	if (Socket.IsValid() && Socket->IsConnected() && Now - LastPingTime >= PingInterval)
	{
		LastPingTime = Now;
		const TSharedRef<FJsonObject> Ping = MakeShared<FJsonObject>();
		Ping->SetStringField(TEXT("t"), TEXT("ping"));
		Ping->SetNumberField(TEXT("c"), Now);
		SendRaw(Ping);
	}
	return true;
}
