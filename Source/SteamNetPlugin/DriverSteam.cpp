#include <SteamNetPlugin/SteamNetPluginPCH.h>

#include <Foundation/Containers/HybridArray.h>
#include <Foundation/Threading/Lock.h>
#include <Foundation/Threading/Mutex.h>
#include <Foundation/Utilities/ConversionUtils.h>
#include <SteamNetPlugin/DriverSteam.h>

#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#include <steam/steam_api.h>

namespace
{
  /// Which driver owns a Steam handle, so OnStatusChanged can route a callback. Listen sockets and connections are
  /// separate handle spaces, hence the tag in the key's high half.
  plMutex s_HandlesMutex;
  plHashTable<plUInt64, plDriverSteam*> s_Handles;

  constexpr plUInt64 ConnectionKey(plUInt32 hConnection) { return hConnection; }
  constexpr plUInt64 ListenKey(plUInt32 hListenSocket) { return (1ull << 32) | hListenSocket; }

  constexpr plUInt32 s_uiHeaderSize = 1;
  constexpr plUInt32 s_uiSequencedHeaderSize = 5;

  /// Steam app end reasons are 1000-1999; a plNetworkDisconnectReason travels as 1000 + reason.
  int ToEndReason(plUInt32 uiReason)
  {
    return k_ESteamNetConnectionEnd_App_Min + static_cast<int>(plMath::Min<plUInt32>(uiReason, k_ESteamNetConnectionEnd_App_Max - k_ESteamNetConnectionEnd_App_Min));
  }

  plUInt32 FromEndReason(int iEndReason)
  {
    if (iEndReason >= k_ESteamNetConnectionEnd_App_Min && iEndReason <= k_ESteamNetConnectionEnd_App_Max)
      return static_cast<plUInt32>(iEndReason - k_ESteamNetConnectionEnd_App_Min);

    return 0;
  }

  SteamNetworkingConfigValue_t MakeCallbackOption(FnSteamNetConnectionStatusChanged callback)
  {
    SteamNetworkingConfigValue_t option;
    option.SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged, reinterpret_cast<void*>(callback));
    return option;
  }

  /// Steam's own reports of why a socket or connection failed, in the engine log.
  void OnSteamDebugOutput(ESteamNetworkingSocketsDebugOutputType type, const char* szMessage)
  {
    if (type <= k_ESteamNetworkingSocketsDebugOutputType_Error)
      plLog::Error("Steam networking: {}", szMessage);
    else if (type == k_ESteamNetworkingSocketsDebugOutputType_Important || type == k_ESteamNetworkingSocketsDebugOutputType_Warning)
      plLog::Warning("Steam networking: {}", szMessage);
    else
      plLog::Dev("Steam networking: {}", szMessage);
  }

  SteamNetworkingConfigValue_t MakeAllowWithoutAuthOption()
  {
    SteamNetworkingConfigValue_t option;
    option.SetInt32(k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 1);
    return option;
  }
} // namespace

void plDriverSteam_Startup()
{
  PL_LOCK(s_HandlesMutex);
  s_Handles.Reserve(64);
}

void plDriverSteam_Shutdown()
{
  PL_LOCK(s_HandlesMutex);
  s_Handles.Clear();
  s_Handles.Compact();
}

plDriverSteam::plDriverSteam() = default;

plDriverSteam::~plDriverSteam()
{
  Shutdown();
}

plResult plDriverSteam::Initalize(plNetworkPeer* pNetworkPeer, const plNetworkConfig& config)
{
  m_pNetworkPeer = pNetworkPeer;
  m_Config = config;

  if (m_bInitialized)
    return PL_SUCCESS;

  if (SteamNetworkingSockets() == nullptr)
  {
    plLog::Error("Steam driver: Steamworks is not running. Enable the Steam package and set it up (AppId in PlatformServices.ddl), and make sure Steam is running.");
    return PL_FAILURE;
  }

  if (ISteamNetworkingUtils* pUtils = SteamNetworkingUtils())
    pUtils->SetDebugOutputFunction(k_ESteamNetworkingSocketsDebugOutputType_Warning, &OnSteamDebugOutput);

  // Connections wait for this process's Steam certificate, and the first request can take seconds; asking now keeps a
  // first connect from timing out on it. Repeated calls are cheap.
  SteamNetworkingSockets()->InitAuthentication();

  m_hPollGroup = SteamNetworkingSockets()->CreatePollGroup();
  if (m_hPollGroup == k_HSteamNetPollGroup_Invalid)
  {
    plLog::Error("Steam driver: Failed to create a poll group.");
    return PL_FAILURE;
  }

  m_bInitialized = true;
  plLog::Info("Steam driver: initialized.");
  return PL_SUCCESS;
}

void plDriverSteam::Shutdown()
{
  if (!m_bInitialized)
    return;

  ISteamNetworkingSockets* pSockets = SteamNetworkingSockets();

  // Lingering connections still send what is queued, such as the Disconnect message a stopping peer sent last.
  if (pSockets != nullptr)
  {
    for (auto it = m_Links.GetIterator(); it.IsValid(); ++it)
    {
      pSockets->FlushMessagesOnConnection(it.Key());
      pSockets->CloseConnection(it.Key(), ToEndReason(0), "Shutdown", true);
    }

    if (m_hListenIP != 0)
      pSockets->CloseListenSocket(m_hListenIP);
    if (m_hListenP2P != 0)
      pSockets->CloseListenSocket(m_hListenP2P);
    if (m_hPollGroup != 0)
      pSockets->DestroyPollGroup(m_hPollGroup);
  }

  {
    PL_LOCK(s_HandlesMutex);
    for (auto it = m_Links.GetIterator(); it.IsValid(); ++it)
      s_Handles.Remove(ConnectionKey(it.Key()));
    s_Handles.Remove(ListenKey(m_hListenIP));
    s_Handles.Remove(ListenKey(m_hListenP2P));
    m_StatusChanges.Clear();
  }

  m_Links.Clear();
  m_ConnectionToHandle.Clear();
  m_PendingConnects.Clear();
  m_PendingDisconnects.Clear();
  m_hListenIP = 0;
  m_hListenP2P = 0;
  m_hServer = 0;
  m_hPollGroup = 0;
  m_uiOpenConnections = 0;
  m_bInitialized = false;

  plLog::Info("Steam driver: shut down.");
}

plResult plDriverSteam::Listen()
{
  if (!m_bInitialized || IsServer() || m_hServer != 0)
    return PL_FAILURE;

  ISteamNetworkingSockets* pSockets = SteamNetworkingSockets();
  const SteamNetworkingConfigValue_t options[] = {MakeCallbackOption(&plDriverSteam::OnStatusChanged), MakeAllowWithoutAuthOption()};

  SteamNetworkingIPAddr bindAddress;
  bindAddress.Clear();
  if (!m_Config.m_sServerAddress.IsEmpty() && m_Config.m_sServerAddress != "any")
  {
    plStringBuilder sBind = m_Config.m_sServerAddress;
    if (sBind.IsEqual_NoCase("localhost"))
      sBind = "127.0.0.1";

    if (!bindAddress.ParseString(sBind))
    {
      plLog::Warning("Steam driver: '{}' is not an IP address; the IP socket binds every interface.", m_Config.m_sServerAddress);
      bindAddress.Clear();
    }
  }
  bindAddress.m_port = m_Config.m_uiServerPort;

  {
    // Created under the handle lock, so a callback for its first connection can't arrive before it is known.
    PL_LOCK(s_HandlesMutex);

    // Steam can't bind port 0, so "any free port" (as ENet gives) tries ports in the dynamic range.
    if (m_Config.m_uiServerPort == 0)
    {
      plUInt32 uiSeed = static_cast<plUInt32>(plTime::Now().GetMicroseconds()) ^ static_cast<plUInt32>(reinterpret_cast<std::uintptr_t>(this));
      for (plUInt32 uiAttempt = 0; uiAttempt < 16 && m_hListenIP == 0; ++uiAttempt)
      {
        uiSeed = uiSeed * 1664525u + 1013904223u;
        bindAddress.m_port = static_cast<plUInt16>(49152 + (uiSeed >> 16) % 16384);
        m_hListenIP = pSockets->CreateListenSocketIP(bindAddress, PL_ARRAY_SIZE(options), options);
        if (m_hListenIP == k_HSteamListenSocket_Invalid)
          m_hListenIP = 0;
      }
    }
    else
    {
      m_hListenIP = pSockets->CreateListenSocketIP(bindAddress, PL_ARRAY_SIZE(options), options);
    }

    if (m_hListenIP != k_HSteamListenSocket_Invalid && m_hListenIP != 0)
      s_Handles.Insert(ListenKey(m_hListenIP), this);
    else
      m_hListenIP = 0;

    m_hListenP2P = pSockets->CreateListenSocketP2P(m_Config.m_uiServerPort, 1, options);
    if (m_hListenP2P != k_HSteamListenSocket_Invalid)
      s_Handles.Insert(ListenKey(m_hListenP2P), this);
    else
      m_hListenP2P = 0;
  }

  if (m_hListenIP == 0 && m_hListenP2P == 0)
  {
    plLog::Error("Steam driver: Failed to listen on port {} over IP or relay.", m_Config.m_uiServerPort);
    return PL_FAILURE;
  }

  if (m_hListenIP == 0)
    plLog::Warning("Steam driver: No IP socket on port {} (in use?); listening over relay only.", m_Config.m_uiServerPort);
  if (m_hListenP2P == 0)
    plLog::Warning("Steam driver: No relay listen socket; listening on IP only.");

  plLog::Info("Steam driver: listening (IP port {}, relay virtual port {}).", GetListenPort(), m_Config.m_uiServerPort);
  return PL_SUCCESS;
}

plResult plDriverSteam::Connect()
{
  if (!m_bInitialized || IsServer() || m_hServer != 0)
    return PL_FAILURE;

  plUInt64 uiSteamID = 0;
  plString sIp;
  plUInt16 uiPort = 0;
  if (!ParseAddress(m_Config.m_sServerAddress, m_Config.m_uiServerPort, uiSteamID, sIp, uiPort))
  {
    plLog::Error("Steam driver: '{}' is neither a SteamID (steam:<SteamID64>) nor an IP address.", m_Config.m_sServerAddress);
    return PL_FAILURE;
  }

  ISteamNetworkingSockets* pSockets = SteamNetworkingSockets();
  const SteamNetworkingConfigValue_t options[] = {MakeCallbackOption(&plDriverSteam::OnStatusChanged), MakeAllowWithoutAuthOption()};

  HSteamNetConnection hConnection = k_HSteamNetConnection_Invalid;
  {
    PL_LOCK(s_HandlesMutex);

    if (uiSteamID != 0)
    {
      SteamNetworkingIdentity identity;
      identity.SetSteamID64(uiSteamID);
      hConnection = pSockets->ConnectP2P(identity, uiPort, 1, options);
    }
    else
    {
      SteamNetworkingIPAddr address;
      address.ParseString(sIp);
      address.m_port = uiPort;
      hConnection = pSockets->ConnectByIPAddress(address, PL_ARRAY_SIZE(options), options);
    }

    if (hConnection != k_HSteamNetConnection_Invalid)
      s_Handles.Insert(ConnectionKey(hConnection), this);
  }

  if (hConnection == k_HSteamNetConnection_Invalid)
  {
    plLog::Error("Steam driver: Failed to connect to '{}'.", m_Config.m_sServerAddress);
    return PL_FAILURE;
  }

  pSockets->SetConnectionPollGroup(hConnection, m_hPollGroup);

  Link link;
  link.m_hConnection = hConnection;
  link.m_uiConnectionID = 0; // The host is always connection 0 on a client.
  m_Links.Insert(hConnection, link);
  m_ConnectionToHandle.Insert(0, hConnection);
  m_hServer = hConnection;

  if (uiSteamID != 0)
    plLog::Info("Steam driver: connecting to SteamID {} (virtual port {}) over relay.", uiSteamID, uiPort);
  else
    plLog::Info("Steam driver: connecting to {} (port {}).", sIp, uiPort);
  return PL_SUCCESS;
}

void plDriverSteam::Disconnect(plUInt32 uiReason)
{
  if (m_hServer != 0)
  {
    CloseLink(m_hServer, uiReason);
    m_hServer = 0;
  }
}

void plDriverSteam::Disconnect(const plNetworkConnection& connection, plUInt32 uiReason)
{
  if (const plUInt32* pHandle = m_ConnectionToHandle.GetValue(connection.m_uiConnectionID))
  {
    CloseLink(*pHandle, uiReason);
  }
}

void plDriverSteam::DisconnectAll(plUInt32 uiReason)
{
  if (m_hServer != 0)
  {
    Disconnect(uiReason);
    return;
  }

  plHybridArray<plUInt32, 32> handles;
  for (auto it = m_Links.GetIterator(); it.IsValid(); ++it)
    handles.PushBack(it.Key());

  for (plUInt32 hConnection : handles)
    CloseLink(hConnection, uiReason);
}

void plDriverSteam::CloseLink(plUInt32 hConnection, plUInt32 uiReason)
{
  if (ISteamNetworkingSockets* pSockets = SteamNetworkingSockets())
  {
    pSockets->FlushMessagesOnConnection(hConnection);
    pSockets->CloseConnection(hConnection, ToEndReason(uiReason), "Disconnect", true);
  }

  ReleaseLink(hConnection);
}

void plDriverSteam::ReleaseLink(plUInt32 hConnection)
{
  {
    PL_LOCK(s_HandlesMutex);
    s_Handles.Remove(ConnectionKey(hConnection));
  }

  Link link;
  if (!m_Links.Remove(hConnection, &link))
    return;

  if (link.m_bConnected || hConnection != m_hServer)
    m_ConnectionToHandle.Remove(link.m_uiConnectionID);

  if (hConnection != m_hServer && m_uiOpenConnections > 0)
    --m_uiOpenConnections;

  // A connection closed here reports nothing more, as with ENet.
  for (plUInt32 i = m_PendingConnects.GetCount(); i-- > 0;)
  {
    if (m_PendingConnects[i].m_hCloseAfter == hConnection)
      m_PendingConnects.RemoveAtAndCopy(i);
  }
  for (plUInt32 i = m_PendingDisconnects.GetCount(); i-- > 0;)
  {
    if (m_PendingDisconnects[i].m_hCloseAfter == hConnection)
      m_PendingDisconnects.RemoveAtAndCopy(i);
  }
}

void plDriverSteam::OnStatusChanged(SteamNetConnectionStatusChangedCallback_t* pInfo)
{
  PL_LOCK(s_HandlesMutex);

  plDriverSteam* pDriver = nullptr;
  if (!s_Handles.TryGetValue(ConnectionKey(pInfo->m_hConn), pDriver) && pInfo->m_info.m_hListenSocket != k_HSteamListenSocket_Invalid)
  {
    s_Handles.TryGetValue(ListenKey(pInfo->m_info.m_hListenSocket), pDriver);
  }

  if (pDriver == nullptr)
  {
    // A connection no driver owns any more: release it once it ends.
    const ESteamNetworkingConnectionState state = pInfo->m_info.m_eState;
    if (state == k_ESteamNetworkingConnectionState_ClosedByPeer || state == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
      SteamNetworkingSockets()->CloseConnection(pInfo->m_hConn, 0, nullptr, false);
    return;
  }

  StatusChange& change = pDriver->m_StatusChanges.ExpandAndGetRef();
  change.m_hConnection = pInfo->m_hConn;
  change.m_hListenSocket = pInfo->m_info.m_hListenSocket;
  change.m_iState = pInfo->m_info.m_eState;
  change.m_iEndReason = pInfo->m_info.m_eEndReason;
}

void plDriverSteam::ProcessStatusChanges()
{
  plHybridArray<StatusChange, 16> changes;
  {
    PL_LOCK(s_HandlesMutex);
    changes = m_StatusChanges;
    m_StatusChanges.Clear();
  }

  for (const StatusChange& change : changes)
  {
    HandleStatusChange(change);
  }
}

void plDriverSteam::HandleStatusChange(const StatusChange& change)
{
  ISteamNetworkingSockets* pSockets = SteamNetworkingSockets();
  const plUInt32 hConnection = change.m_hConnection;

  switch (change.m_iState)
  {
    case k_ESteamNetworkingConnectionState_Connecting:
    {
      // Incoming connections only; an outgoing one is already known.
      if (change.m_hListenSocket == k_HSteamListenSocket_Invalid || m_Links.Contains(hConnection))
        break;

      if (!IsServer() || m_uiOpenConnections >= m_Config.m_uiConnectionLimit || m_uiNextConnectionID > plMath::MaxValue<plUInt32>())
      {
        pSockets->CloseConnection(hConnection, ToEndReason(plNetworkDisconnectReason::ServerFull), "Server full", false);
        break;
      }

      if (pSockets->AcceptConnection(hConnection) != k_EResultOK)
      {
        pSockets->CloseConnection(hConnection, 0, nullptr, false);
        break;
      }

      pSockets->SetConnectionPollGroup(hConnection, m_hPollGroup);
      {
        PL_LOCK(s_HandlesMutex);
        s_Handles.Insert(ConnectionKey(hConnection), this);
      }

      Link link;
      link.m_hConnection = hConnection;
      m_Links.Insert(hConnection, link);
      ++m_uiOpenConnections;
      break;
    }

    case k_ESteamNetworkingConnectionState_Connected:
    {
      Link* pLink = m_Links.GetValue(hConnection);
      if (pLink == nullptr || pLink->m_bConnected)
        break;

      if (hConnection != m_hServer)
      {
        pLink->m_uiConnectionID = static_cast<plUInt32>(m_uiNextConnectionID++);
        m_ConnectionToHandle.Insert(pLink->m_uiConnectionID, hConnection);
      }

      pLink->m_bConnected = true;

      PendingEvent& event = m_PendingConnects.ExpandAndGetRef();
      event.m_Type = plNetworkEventTypeEnum::Connected;
      event.m_uiConnectionID = pLink->m_uiConnectionID;
      event.m_hCloseAfter = hConnection;
      plLog::Debug("Steam driver: Connected Id: {}.", pLink->m_uiConnectionID);
      break;
    }

    case k_ESteamNetworkingConnectionState_ClosedByPeer:
    case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
    {
      Link* pLink = m_Links.GetValue(hConnection);
      if (pLink == nullptr)
      {
        pSockets->CloseConnection(hConnection, 0, nullptr, false);
        break;
      }

      // A client whose connection fails before it opens still hears of it, so its session stops.
      if (!pLink->m_bConnected && hConnection != m_hServer)
      {
        pSockets->CloseConnection(hConnection, 0, nullptr, false);
        ReleaseLink(hConnection);
        break;
      }

      // Reported after the connection's last messages; the handle is released then.
      PendingEvent& event = m_PendingDisconnects.ExpandAndGetRef();
      event.m_Type = change.m_iState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally ? plNetworkEventTypeEnum::Timeout : plNetworkEventTypeEnum::Disconnected;
      event.m_uiConnectionID = pLink->m_uiConnectionID;
      event.m_uiData = FromEndReason(change.m_iEndReason);
      event.m_hCloseAfter = hConnection;
      plLog::Debug("Steam driver: Connection {} ended (Steam end reason {}).", pLink->m_uiConnectionID, change.m_iEndReason);
      break;
    }

    default:
      break;
  }
}

plResult plDriverSteam::PopEvent(plNetworkEvent& event)
{
  if (!m_bInitialized)
    return PL_FAILURE;

  SteamNetworkingSockets()->RunCallbacks();
  ProcessStatusChanges();

  event.m_uiData = 0;

  if (!m_PendingConnects.IsEmpty())
  {
    const PendingEvent pending = m_PendingConnects.PeekFront();
    m_PendingConnects.PopFront();
    event.m_EventType = pending.m_Type;
    event.m_Sender.m_uiConnectionID = pending.m_uiConnectionID;
    return PL_SUCCESS;
  }

  // Received messages wait in Steam while the message pool is empty, and so does any disconnect queued behind them.
  if (m_pNetworkPeer == nullptr || !m_pNetworkPeer->HasFreeMessage())
    return PL_FAILURE;

  if (ReceiveMessage(event))
    return PL_SUCCESS;

  if (!m_PendingDisconnects.IsEmpty())
  {
    const PendingEvent pending = m_PendingDisconnects.PeekFront();
    m_PendingDisconnects.PopFront();

    SteamNetworkingSockets()->CloseConnection(pending.m_hCloseAfter, 0, nullptr, false);
    ReleaseLink(pending.m_hCloseAfter);
    if (pending.m_hCloseAfter == m_hServer)
      m_hServer = 0;

    event.m_EventType = pending.m_Type;
    event.m_Sender.m_uiConnectionID = pending.m_uiConnectionID;
    event.m_uiData = pending.m_uiData;
    return PL_SUCCESS;
  }

  return PL_FAILURE;
}

bool plDriverSteam::ReceiveMessage(plNetworkEvent& event)
{
  ISteamNetworkingSockets* pSockets = SteamNetworkingSockets();

  // Invalid messages are consumed here so one hostile packet can't stall the event pump for the rest of the frame.
  while (m_pNetworkPeer->HasFreeMessage())
  {
    SteamNetworkingMessage_t* pMessage = nullptr;
    if (pSockets->ReceiveMessagesOnPollGroup(m_hPollGroup, &pMessage, 1) <= 0 || pMessage == nullptr)
      return false;

    Link* pLink = m_Links.GetValue(pMessage->m_conn);
    const plUInt8* pData = static_cast<const plUInt8*>(pMessage->m_pData);
    const plUInt32 uiSize = static_cast<plUInt32>(pMessage->m_cbSize);

    if (pLink == nullptr || !pLink->m_bConnected || uiSize < s_uiHeaderSize + 1)
    {
      pMessage->Release();
      continue;
    }

    pLink->m_uiBytesReceived += uiSize;

    const plUInt8 uiChannel = pData[0];
    if (uiChannel < plNetworkChannelTypeEnum::Unreliable || uiChannel > plNetworkChannelTypeEnum::ReliableOrdered)
    {
      plLog::Warning("Steam driver: Dropped a message with channel {} from connection {}", uiChannel, pLink->m_uiConnectionID);
      pMessage->Release();
      continue;
    }

    plUInt32 uiHeader = s_uiHeaderSize;
    if (uiChannel == plNetworkChannelTypeEnum::UnreliableOrdered)
    {
      if (uiSize < s_uiSequencedHeaderSize + 1)
      {
        pMessage->Release();
        continue;
      }

      // Little endian on the wire.
      const plUInt32 uiSequence = static_cast<plUInt32>(pData[1]) | (static_cast<plUInt32>(pData[2]) << 8) | (static_cast<plUInt32>(pData[3]) << 16) | (static_cast<plUInt32>(pData[4]) << 24);

      // Older than the newest one seen: dropped, as an ENet sequenced packet is.
      if (static_cast<plInt32>(uiSequence - pLink->m_uiLastSequence) <= 0)
      {
        pMessage->Release();
        continue;
      }

      pLink->m_uiLastSequence = uiSequence;
      uiHeader = s_uiSequencedHeaderSize;
    }

    const plUInt32 uiPayload = uiSize - uiHeader;
    event.m_Message = m_pNetworkPeer->CreateMessage();
    if (!event.m_Message.IsValid())
    {
      pMessage->Release();
      return false;
    }

    if (uiPayload > event.m_Message.m_uiBufferSize)
    {
      plLog::Warning("Steam driver: Dropped a message of {} bytes (maximum {}) from connection {}", uiPayload, event.m_Message.m_uiBufferSize, pLink->m_uiConnectionID);
      m_pNetworkPeer->DestroyMessage(event.m_Message);
      pMessage->Release();
      continue;
    }

    plMemoryUtils::Copy(event.m_Message.m_pBuffer, pData + uiHeader, uiPayload);
    event.m_Message.m_uiLength = uiPayload;
    event.m_Message.SetChannelType(static_cast<plNetworkChannelTypeEnum::Enum>(uiChannel));
    event.m_EventType = plNetworkEventTypeEnum::Message;
    event.m_Sender.m_uiConnectionID = pLink->m_uiConnectionID;
    pMessage->Release();
    return true;
  }

  return false;
}

void plDriverSteam::Flush()
{
  if (!m_bInitialized)
    return;

  ISteamNetworkingSockets* pSockets = SteamNetworkingSockets();
  for (auto it = m_Links.GetIterator(); it.IsValid(); ++it)
  {
    if (it.Value().m_bConnected)
      pSockets->FlushMessagesOnConnection(it.Key());
  }
}

void plDriverSteam::Send(Link& link, plNetworkChannelTypeEnum::Enum channel, const plNetworkMessage& message)
{
  if (!link.m_bConnected || message.m_pBuffer == nullptr || message.m_uiLength == 0)
    return;

  // None is sent the way ENet sends it: unreliable, and a late one is dropped.
  if (channel == plNetworkChannelTypeEnum::None)
    channel = plNetworkChannelTypeEnum::UnreliableOrdered;

  plHybridArray<plUInt8, 1600> packet;
  packet.SetCountUninitialized(message.m_uiLength + (channel == plNetworkChannelTypeEnum::UnreliableOrdered ? s_uiSequencedHeaderSize : s_uiHeaderSize));
  packet[0] = static_cast<plUInt8>(channel);

  plUInt32 uiHeader = s_uiHeaderSize;
  if (channel == plNetworkChannelTypeEnum::UnreliableOrdered)
  {
    const plUInt32 uiSequence = link.m_uiNextSequence++;
    packet[1] = static_cast<plUInt8>(uiSequence);
    packet[2] = static_cast<plUInt8>(uiSequence >> 8);
    packet[3] = static_cast<plUInt8>(uiSequence >> 16);
    packet[4] = static_cast<plUInt8>(uiSequence >> 24);
    uiHeader = s_uiSequencedHeaderSize;
  }

  plMemoryUtils::Copy(packet.GetData() + uiHeader, message.m_pBuffer, message.m_uiLength);

  const bool bReliable = channel == plNetworkChannelTypeEnum::Reliable || channel == plNetworkChannelTypeEnum::ReliableOrdered;
  const EResult result = SteamNetworkingSockets()->SendMessageToConnection(link.m_hConnection, packet.GetData(), packet.GetCount(),
    bReliable ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_Unreliable, nullptr);

  if (result == k_EResultOK)
  {
    ++link.m_uiPacketsSent;
    link.m_uiBytesSent += packet.GetCount();
  }
}

void plDriverSteam::SendMessages(plEnum<plNetworkChannelTypeEnum> channelType, const plNetworkMessage& message)
{
  if (IsServer())
  {
    plLog::Error("Steam driver: This send message should be called only on clients.");
    return;
  }

  if (Link* pLink = m_Links.GetValue(m_hServer))
    Send(*pLink, channelType, message);
}

void plDriverSteam::SendMessages(plEnum<plNetworkChannelTypeEnum> channelType, const plNetworkMessage& message, plNetworkConnection target)
{
  if (!IsServer())
  {
    plLog::Error("Steam driver: This send message should be called only on servers.");
    return;
  }

  if (Link* pLink = FindLink(target.m_uiConnectionID))
    Send(*pLink, channelType, message);
}

void plDriverSteam::SendMessages(plEnum<plNetworkChannelTypeEnum> channelType, const plNetworkMessage& message, plDynamicArray<plNetworkConnection> target)
{
  if (!IsServer())
  {
    plLog::Error("Steam driver: This send message should be called only on servers.");
    return;
  }

  for (const plNetworkConnection& connection : target)
  {
    if (Link* pLink = FindLink(connection.m_uiConnectionID))
      Send(*pLink, channelType, message);
  }
}

plDriverSteam::Link* plDriverSteam::FindLink(plUInt32 uiConnectionID)
{
  const plUInt32* pHandle = m_ConnectionToHandle.GetValue(uiConnectionID);
  return pHandle ? m_Links.GetValue(*pHandle) : nullptr;
}

const plDriverSteam::Link* plDriverSteam::FindLink(plUInt32 uiConnectionID) const
{
  const plUInt32* pHandle = m_ConnectionToHandle.GetValue(uiConnectionID);
  return pHandle ? m_Links.GetValue(*pHandle) : nullptr;
}

plNetworkStats plDriverSteam::GetStats() const
{
  if (m_hServer != 0)
  {
    plNetworkConnection server;
    server.m_uiConnectionID = 0;
    return GetStats(server);
  }

  // A host: the totals of every client, and the highest ping.
  plNetworkStats total;
  for (auto it = m_Links.GetIterator(); it.IsValid(); ++it)
  {
    plNetworkConnection connection;
    connection.m_uiConnectionID = it.Value().m_uiConnectionID;
    const plNetworkStats stats = GetStats(connection);
    total.m_fRountTripTime = plMath::Max(total.m_fRountTripTime, stats.m_fRountTripTime);
    total.m_uiTotalPacketsSent += stats.m_uiTotalPacketsSent;
    total.m_uiTotalBytesSent += stats.m_uiTotalBytesSent;
    total.m_uiTotalBytesReceived += stats.m_uiTotalBytesReceived;
  }
  return total;
}

plNetworkStats plDriverSteam::GetStats(plNetworkConnection target) const
{
  plNetworkStats stats;
  const Link* pLink = FindLink(target.m_uiConnectionID);
  if (pLink == nullptr || !m_bInitialized)
    return stats;

  SteamNetConnectionRealTimeStatus_t status;
  if (SteamNetworkingSockets()->GetConnectionRealTimeStatus(pLink->m_hConnection, &status, 0, nullptr) == k_EResultOK)
  {
    stats.m_fRountTripTime = static_cast<float>(status.m_nPing);
  }

  stats.m_uiTotalPacketsSent = pLink->m_uiPacketsSent;
  stats.m_uiTotalBytesSent = pLink->m_uiBytesSent;
  stats.m_uiTotalBytesReceived = pLink->m_uiBytesReceived;
  return stats;
}

plString plDriverSteam::GetLocalSessionAddress() const
{
  if (m_hListenP2P == 0)
    return plString();

  SteamNetworkingIdentity identity;
  if (!SteamNetworkingSockets()->GetIdentity(&identity) || identity.GetSteamID64() == 0)
    return plString();

  plStringBuilder sAddress;
  sAddress.SetFormat("steam:{}:{}", identity.GetSteamID64(), m_Config.m_uiServerPort);
  return sAddress;
}

plUInt16 plDriverSteam::GetListenPort() const
{
  if (m_hListenIP == 0 || !m_bInitialized)
    return 0;

  SteamNetworkingIPAddr address;
  if (!SteamNetworkingSockets()->GetListenSocketAddress(m_hListenIP, &address))
    return 0;

  return address.m_port;
}

plUInt32 plDriverSteam::GetSteamConnection(plNetworkConnection connection) const
{
  const plUInt32* pHandle = m_ConnectionToHandle.GetValue(connection.m_uiConnectionID);
  return pHandle ? *pHandle : 0;
}

bool plDriverSteam::ParseAddress(plStringView sAddress, plUInt16 uiDefaultPort, plUInt64& out_uiSteamID, plString& out_sIp, plUInt16& out_uiPort)
{
  out_uiSteamID = 0;
  out_sIp.Clear();
  out_uiPort = uiDefaultPort;

  plStringBuilder sText = sAddress;
  sText.Trim(" \t");
  if (sText.StartsWith_NoCase("user:"))
    sText.Shrink(5, 0);

  const bool bSteamPrefix = sText.StartsWith_NoCase("steam:");
  if (bSteamPrefix)
    sText.Shrink(6, 0);

  // "<SteamID64>[:<port>]"
  plStringView sId = sText;
  plStringView sPort;
  if (const char* szSeparator = sText.FindLastSubString(":"))
  {
    sId = plStringView(sText.GetData(), szSeparator);
    sPort = plStringView(szSeparator + 1, sText.GetData() + sText.GetElementCount());
  }

  bool bAllDigits = !sId.IsEmpty();
  for (auto it = sId.GetIteratorFront(); it.IsValid(); ++it)
  {
    if (it.GetCharacter() < '0' || it.GetCharacter() > '9')
      bAllDigits = false;
  }

  // A SteamID64 has 17 digits; nothing shorter is mistaken for one unless the prefix says so.
  if (bAllDigits && (bSteamPrefix || sId.GetElementCount() >= 15))
  {
    // A SteamID64 is below 2^63, so the signed parse covers every one.
    plInt64 iId = 0;
    if (plConversionUtils::StringToInt64(sId, iId).Failed() || iId <= 0)
      return false;
    const plUInt64 uiId = static_cast<plUInt64>(iId);

    if (!sPort.IsEmpty())
    {
      plUInt32 uiPort = 0;
      if (plConversionUtils::StringToUInt(sPort, uiPort).Failed() || uiPort > plMath::MaxValue<plUInt16>())
        return false;
      out_uiPort = static_cast<plUInt16>(uiPort);
    }

    out_uiSteamID = uiId;
    return true;
  }

  if (bSteamPrefix)
    return false;

  if (sText.IsEqual_NoCase("localhost"))
    sText = "127.0.0.1";
  else if (sText.StartsWith_NoCase("localhost:"))
    sText.ReplaceFirst_NoCase("localhost", "127.0.0.1");

  SteamNetworkingIPAddr address;
  if (!address.ParseString(sText))
    return false;

  if (address.m_port != 0)
    out_uiPort = address.m_port;

  out_sIp = sText;
  return true;
}
