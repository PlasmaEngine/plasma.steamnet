#include "SteamNetTestPCH.h"

#include <Foundation/Threading/ThreadUtils.h>
#include <Foundation/Time/Time.h>
#include <Foundation/Utilities/ConversionUtils.h>
#include <NetworkPlugin/Core/Driver/DriverRegistry.h>
#include <NetworkPlugin/Core/NetworkPeer.h>
#include <SteamNetPlugin/DriverSteam.h>

#include <steam/isteamnetworkingutils.h>
#include <steam/steam_api.h>

#include <stdlib.h>

namespace
{
  /// Starts Steamworks as app 480 (Spacewar, Valve's test app). Needs the Steam client running and signed in.
  bool EnsureSteam()
  {
    static int s_iState = 0; // 0 untried, 1 running, 2 unavailable
    if (s_iState == 0)
    {
      _putenv_s("SteamAppId", "480");
      _putenv_s("SteamGameId", "480");

#if PL_STEAM_HAS_INIT_EX
      SteamErrMsg errorMessage = {};
      const bool bInitialized = SteamAPI_InitEx(&errorMessage) == k_ESteamAPIInitResult_OK;
      if (!bInitialized)
        plLog::Warning("SteamNetTest: SteamAPI_InitEx failed: {}", static_cast<const char*>(errorMessage));
#else
      const bool bInitialized = SteamAPI_Init();
#endif

      s_iState = bInitialized ? 1 : 2;
      if (bInitialized && SteamNetworkingUtils() != nullptr)
        SteamNetworkingUtils()->InitRelayNetworkAccess();

      // Connections wait for this process's Steam certificate; a game asks for it at startup, long before it connects.
      if (bInitialized)
      {
        SteamNetworkingSockets()->InitAuthentication();
        const plTime deadline = plTime::Now() + plTime::MakeFromSeconds(30);
        ESteamNetworkingAvailability availability = k_ESteamNetworkingAvailability_Unknown;
        while (plTime::Now() < deadline)
        {
          SteamAPI_RunCallbacks();
          availability = SteamNetworkingSockets()->GetAuthenticationStatus(nullptr);
          if (availability == k_ESteamNetworkingAvailability_Current || availability < 0)
            break;
          plThreadUtils::Sleep(plTime::MakeFromMilliseconds(50));
        }
        if (availability != k_ESteamNetworkingAvailability_Current)
          plLog::Warning("SteamNetTest: no Steam certificate yet (status {}); connections may time out.", (int)availability);
      }
    }

    return s_iState == 1;
  }

  struct Received
  {
    plNetworkEventTypeEnum::Enum m_Type;
    plUInt32 m_uiConnectionID = 0;
    plUInt32 m_uiData = 0;
    plNetworkChannelTypeEnum::Enum m_Channel = plNetworkChannelTypeEnum::None;
    plString m_sPayload;
  };

  struct Endpoint
  {
    plNetworkPeer* m_pPeer = nullptr;
    plDynamicArray<Received> m_Events;

    ~Endpoint()
    {
      if (m_pPeer)
        plNetworkPeer::DestroyPeer(m_pPeer);
    }

    plDriverSteam* Driver() const { return static_cast<plDriverSteam*>(m_pPeer->GetTransportDriver()); }

    void Pump()
    {
      plNetworkEvent event;
      while (m_pPeer->PopEvent(event).Succeeded())
      {
        Received& received = m_Events.ExpandAndGetRef();
        received.m_Type = event.m_EventType;
        received.m_uiConnectionID = event.m_Sender.m_uiConnectionID;
        received.m_uiData = event.m_uiData;
        if (event.m_EventType == plNetworkEventTypeEnum::Message)
        {
          received.m_Channel = event.m_Message.GetChannelType();
          received.m_sPayload = plStringView(reinterpret_cast<const char*>(event.m_Message.m_pBuffer), event.m_Message.m_uiLength);
          m_pPeer->DestroyMessage(event.m_Message);
        }
      }
    }

    const Received* Find(plNetworkEventTypeEnum::Enum type, plStringView sPayload = {}) const
    {
      for (const Received& received : m_Events)
      {
        if (received.m_Type == type && (sPayload.IsEmpty() || received.m_sPayload == sPayload))
          return &received;
      }
      return nullptr;
    }
  };

  template <typename Condition>
  bool PumpUntil(Endpoint& a, Endpoint& b, Condition condition)
  {
    const plTime deadline = plTime::Now() + plTime::MakeFromSeconds(10);
    while (plTime::Now() < deadline)
    {
      if (a.m_pPeer)
        a.Pump();
      if (b.m_pPeer)
        b.Pump();
      if (condition())
        return true;
      plThreadUtils::Sleep(plTime::MakeFromMilliseconds(2));
    }
    return false;
  }

  plNetworkConfig MakeConfig(plStringView sAddress, plUInt16 uiPort)
  {
    plNetworkConfig config;
    config.m_sDriver = "Steam";
    config.m_sServerAddress = sAddress;
    config.m_uiServerPort = uiPort;
    config.m_uiMessagePoolSize = 64;
    return config;
  }

  void Send(plNetworkPeer* pPeer, plStringView sPayload, plNetworkChannelTypeEnum::Enum channel, const plNetworkConnection* pTarget = nullptr)
  {
    plNetworkMessage message = pPeer->BeginSendMessage();
    message.WriteBytes(reinterpret_cast<const plUInt8*>(sPayload.GetStartPointer()), sPayload.GetElementCount());
    message.SetChannelType(channel);
    if (pTarget)
      pPeer->SendTo(message, *pTarget).IgnoreResult();
    else
      pPeer->SendToServer(message).IgnoreResult();
    pPeer->Flush();
  }

  /// A host on an ephemeral IP port and a client connected to it over loopback.
  bool StartSession(Endpoint& host, Endpoint& client)
  {
    host.m_pPeer = plNetworkPeer::CreatePeer(MakeConfig("127.0.0.1", 0));
    if (!PL_TEST_BOOL(host.m_pPeer != nullptr) || !PL_TEST_BOOL(host.m_pPeer->Listen().Succeeded()))
      return false;

    const plUInt16 uiPort = host.Driver()->GetListenPort();
    if (!PL_TEST_BOOL(uiPort != 0))
      return false;

    plStringBuilder sAddress;
    sAddress.SetFormat("127.0.0.1:{}", uiPort);
    client.m_pPeer = plNetworkPeer::CreatePeer(MakeConfig(sAddress, 0));
    if (!PL_TEST_BOOL(client.m_pPeer != nullptr) || !PL_TEST_BOOL(client.m_pPeer->Connect().Succeeded()))
      return false;

    return PL_TEST_BOOL(PumpUntil(host, client, [&] { return host.Find(plNetworkEventTypeEnum::Connected) && client.Find(plNetworkEventTypeEnum::Connected); }));
  }
} // namespace

PL_CREATE_SIMPLE_TEST_GROUP(SteamNet);

PL_CREATE_SIMPLE_TEST(SteamNet, Driver)
{
  PL_TEST_BLOCK(plTestBlock::Enabled, "Registered")
  {
    PL_TEST_STRING(plNetworkDriverRegistry::GetRegisteredName("steam"), "Steam");
  }

  if (!EnsureSteam())
  {
    plLog::Warning("SteamNetTest: Steam is not running or not signed in - the Steam blocks are skipped.");
    return;
  }

  PL_TEST_BLOCK(plTestBlock::Enabled, "Addresses")
  {
    plUInt64 uiId = 0;
    plString sIp;
    plUInt16 uiPort = 0;

    PL_TEST_BOOL(plDriverSteam::ParseAddress("steam:76561197960287930", 7777, uiId, sIp, uiPort));
    PL_TEST_BOOL(uiId == 76561197960287930ull && uiPort == 7777 && sIp.IsEmpty());

    PL_TEST_BOOL(plDriverSteam::ParseAddress("user:steam:76561197960287930:9", 7777, uiId, sIp, uiPort));
    PL_TEST_BOOL(uiId == 76561197960287930ull && uiPort == 9);

    PL_TEST_BOOL(plDriverSteam::ParseAddress("76561197960287930", 7777, uiId, sIp, uiPort));
    PL_TEST_BOOL(uiId == 76561197960287930ull);

    PL_TEST_BOOL(plDriverSteam::ParseAddress("192.168.1.20:4000", 7777, uiId, sIp, uiPort));
    PL_TEST_BOOL(uiId == 0 && uiPort == 4000);

    PL_TEST_BOOL(plDriverSteam::ParseAddress("192.168.1.20", 7777, uiId, sIp, uiPort));
    PL_TEST_INT(uiPort, 7777);

    PL_TEST_BOOL(plDriverSteam::ParseAddress("localhost:5000", 7777, uiId, sIp, uiPort));
    PL_TEST_STRING(sIp, "127.0.0.1:5000");

    PL_TEST_BOOL(!plDriverSteam::ParseAddress("steam:notanid", 7777, uiId, sIp, uiPort));
    PL_TEST_BOOL(!plDriverSteam::ParseAddress("not an address", 7777, uiId, sIp, uiPort));
  }

  PL_TEST_BLOCK(plTestBlock::Enabled, "Session over loopback")
  {
    Endpoint host, client;
    if (!StartSession(host, client))
      return;

    const plUInt32 uiClientID = host.Find(plNetworkEventTypeEnum::Connected)->m_uiConnectionID;
    PL_TEST_INT(uiClientID, 1);
    PL_TEST_INT(client.Find(plNetworkEventTypeEnum::Connected)->m_uiConnectionID, 0);
    PL_TEST_STRING(host.m_pPeer->GetTransportDriver()->GetDriverName(), "Steam");

    // Every channel arrives with its type; loopback loses nothing.
    Send(client.m_pPeer, "reliable-ordered", plNetworkChannelTypeEnum::ReliableOrdered);
    Send(client.m_pPeer, "reliable", plNetworkChannelTypeEnum::Reliable);
    Send(client.m_pPeer, "unreliable", plNetworkChannelTypeEnum::Unreliable);
    Send(client.m_pPeer, "unreliable-ordered", plNetworkChannelTypeEnum::UnreliableOrdered);

    PL_TEST_BOOL(PumpUntil(host, client, [&] { return host.Find(plNetworkEventTypeEnum::Message, "unreliable-ordered") && host.Find(plNetworkEventTypeEnum::Message, "reliable-ordered") && host.Find(plNetworkEventTypeEnum::Message, "reliable") && host.Find(plNetworkEventTypeEnum::Message, "unreliable"); }));

    if (const Received* p = host.Find(plNetworkEventTypeEnum::Message, "reliable-ordered"))
    {
      PL_TEST_BOOL(p->m_Channel == plNetworkChannelTypeEnum::ReliableOrdered);
      PL_TEST_INT(p->m_uiConnectionID, uiClientID);
    }
    if (const Received* p = host.Find(plNetworkEventTypeEnum::Message, "reliable"))
      PL_TEST_BOOL(p->m_Channel == plNetworkChannelTypeEnum::Reliable);
    if (const Received* p = host.Find(plNetworkEventTypeEnum::Message, "unreliable"))
      PL_TEST_BOOL(p->m_Channel == plNetworkChannelTypeEnum::Unreliable);
    if (const Received* p = host.Find(plNetworkEventTypeEnum::Message, "unreliable-ordered"))
      PL_TEST_BOOL(p->m_Channel == plNetworkChannelTypeEnum::UnreliableOrdered);

    // A reliable burst arrives complete and in order.
    for (plUInt32 i = 0; i < 100; ++i)
    {
      plStringBuilder sPayload;
      sPayload.SetFormat("burst-{}", i);
      Send(client.m_pPeer, sPayload, plNetworkChannelTypeEnum::ReliableOrdered);
    }
    PL_TEST_BOOL(PumpUntil(host, client, [&] { return host.Find(plNetworkEventTypeEnum::Message, "burst-99") != nullptr; }));
    plInt32 iLast = -1;
    bool bInOrder = true;
    plUInt32 uiBurst = 0;
    for (const Received& received : host.m_Events)
    {
      if (!received.m_sPayload.StartsWith("burst-"))
        continue;
      plStringView sIndex = received.m_sPayload;
      sIndex.Shrink(6, 0);
      plInt32 iIndex = 0;
      plConversionUtils::StringToInt(sIndex, iIndex).IgnoreResult();
      bInOrder = bInOrder && iIndex == iLast + 1;
      iLast = iIndex;
      ++uiBurst;
    }
    PL_TEST_INT(uiBurst, 100);
    PL_TEST_BOOL(bInOrder);

    // The host answers its client.
    plNetworkConnection connection;
    connection.m_uiConnectionID = uiClientID;
    Send(host.m_pPeer, "welcome", plNetworkChannelTypeEnum::ReliableOrdered, &connection);
    PL_TEST_BOOL(PumpUntil(host, client, [&] { return client.Find(plNetworkEventTypeEnum::Message, "welcome") != nullptr; }));
    if (const Received* p = client.Find(plNetworkEventTypeEnum::Message, "welcome"))
      PL_TEST_INT(p->m_uiConnectionID, 0);

    const plNetworkStats stats = host.m_pPeer->GetDriver()->GetStats(connection);
    PL_TEST_BOOL(stats.m_uiTotalBytesReceived > 0);
    PL_TEST_BOOL(stats.m_uiTotalBytesSent > 0);

    // The client leaves with a reason, which the host receives.
    client.m_pPeer->Disconnect(plNetworkDisconnectReason::ClientQuit);
    PL_TEST_BOOL(PumpUntil(host, client, [&] { return host.Find(plNetworkEventTypeEnum::Disconnected) != nullptr; }));
    if (const Received* p = host.Find(plNetworkEventTypeEnum::Disconnected))
    {
      PL_TEST_INT(p->m_uiConnectionID, uiClientID);
      PL_TEST_INT(p->m_uiData, plNetworkDisconnectReason::ClientQuit);
    }
  }

  PL_TEST_BLOCK(plTestBlock::Enabled, "Host disconnects a client")
  {
    Endpoint host, client;
    if (!StartSession(host, client))
      return;

    plNetworkConnection connection;
    connection.m_uiConnectionID = host.Find(plNetworkEventTypeEnum::Connected)->m_uiConnectionID;

    // The message sent right before the disconnect still arrives first.
    Send(host.m_pPeer, "goodbye", plNetworkChannelTypeEnum::ReliableOrdered, &connection);
    host.m_pPeer->Disconnect(connection, plNetworkDisconnectReason::Kicked);

    PL_TEST_BOOL(PumpUntil(host, client, [&] { return client.Find(plNetworkEventTypeEnum::Disconnected) != nullptr; }));
    const Received* pGoodbye = client.Find(plNetworkEventTypeEnum::Message, "goodbye");
    PL_TEST_BOOL(pGoodbye != nullptr);
    if (const Received* p = client.Find(plNetworkEventTypeEnum::Disconnected))
    {
      PL_TEST_INT(p->m_uiData, plNetworkDisconnectReason::Kicked);
      PL_TEST_BOOL(pGoodbye == nullptr || pGoodbye < p);
    }

    // Nothing is reported for a connection the host closed itself.
    PL_TEST_BOOL(host.Find(plNetworkEventTypeEnum::Disconnected) == nullptr);
  }

  PL_TEST_BLOCK(plTestBlock::Enabled, "Connection limit")
  {
    Endpoint host;
    plNetworkConfig config = MakeConfig("127.0.0.1", 0);
    config.m_uiConnectionLimit = 1;
    host.m_pPeer = plNetworkPeer::CreatePeer(config);
    if (!PL_TEST_BOOL(host.m_pPeer && host.m_pPeer->Listen().Succeeded()))
      return;

    plStringBuilder sAddress;
    sAddress.SetFormat("127.0.0.1:{}", host.Driver()->GetListenPort());

    Endpoint first, second;
    first.m_pPeer = plNetworkPeer::CreatePeer(MakeConfig(sAddress, 0));
    second.m_pPeer = plNetworkPeer::CreatePeer(MakeConfig(sAddress, 0));
    if (!PL_TEST_BOOL(first.m_pPeer && second.m_pPeer && first.m_pPeer->Connect().Succeeded() && second.m_pPeer->Connect().Succeeded()))
      return;

    PL_TEST_BOOL(PumpUntil(host, first, [&] { second.Pump(); return first.Find(plNetworkEventTypeEnum::Connected) && second.Find(plNetworkEventTypeEnum::Disconnected); }));
    if (const Received* p = second.Find(plNetworkEventTypeEnum::Disconnected))
      PL_TEST_INT(p->m_uiData, plNetworkDisconnectReason::ServerFull);
    PL_TEST_BOOL(second.Find(plNetworkEventTypeEnum::Connected) == nullptr);
  }

  PL_TEST_BLOCK(plTestBlock::Enabled, "Lobby address")
  {
    Endpoint host;
    host.m_pPeer = plNetworkPeer::CreatePeer(MakeConfig("127.0.0.1", 0));
    if (!PL_TEST_BOOL(host.m_pPeer && host.m_pPeer->Listen().Succeeded()))
      return;

    // "steam:<SteamID64>:<port>" of the signed-in user, which a client parses back to that user.
    const plString sAddress = host.m_pPeer->GetDriver()->GetLocalSessionAddress();
    PL_TEST_BOOL(sAddress.StartsWith("steam:"));

    plUInt64 uiId = 0;
    plString sIp;
    plUInt16 uiPort = 1;
    PL_TEST_BOOL(plDriverSteam::ParseAddress(sAddress, 7777, uiId, sIp, uiPort));
    PL_TEST_BOOL(uiId == SteamUser()->GetSteamID().ConvertToUint64());
    PL_TEST_INT(uiPort, 0);
  }
}
