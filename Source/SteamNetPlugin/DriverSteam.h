#pragma once

#include <Foundation/Containers/Deque.h>
#include <Foundation/Containers/HashTable.h>
#include <NetworkPlugin/Core/Driver/DriverInterface.h>
#include <NetworkPlugin/Core/NetworkTypes.h>
#include <SteamNetPlugin/SteamNetPluginDLL.h>

struct SteamNetConnectionStatusChangedCallback_t;

/// \brief The "Steam" network driver: Steam Networking Sockets (ISteamNetworkingSockets).
///
/// Addresses (plNetworkConfig::m_sServerAddress on a client):
/// - "steam:<SteamID64>[:<port>]", "user:steam:<SteamID64>" or a bare SteamID64: the user's host, over Steam Datagram Relay.
///   The port is the host's virtual port; without one m_uiServerPort is used.
/// - "<IPv4>[:<port>]", "[<IPv6>]:<port>" or "localhost[:<port>]": the host's IP socket. Without a port, m_uiServerPort.
///
/// A host listens over relay on virtual port m_uiServerPort and on IP port m_uiServerPort (bound to m_sServerAddress when
/// that is an IP address), and needs at least one of them. Port 0 picks a free IP port (GetListenPort). IP connections are accepted without Steam authentication, so a
/// LAN game works offline; the game's own handshake still admits every client.
///
/// Steamworks is started by plasma.steam (SteamAPI_Init and InitRelayNetworkAccess). Connection callbacks are run by this
/// driver in PopEvent, so they don't wait for SteamAPI_RunCallbacks, and arrive on the thread that services the peer.
///
/// Every message carries one header byte with its plNetworkChannelTypeEnum, and UnreliableOrdered messages a 32-bit
/// sequence number, so a late one is dropped as ENet does. Disconnect reasons travel as Steam app end reasons
/// (1000 + plNetworkDisconnectReason).
class PL_STEAMNETPLUGIN_DLL plDriverSteam : public plNetworkDriverInterface
{
public:
  plDriverSteam();
  ~plDriverSteam() override;

  plStringView GetDriverName() const override { return "Steam"; }

  /// \brief Fails while Steamworks isn't running (plasma.steam not enabled, Steam not running, no app id).
  PL_NODISCARD plResult Initalize(plNetworkPeer* pNetworkPeer, const plNetworkConfig& config) override;
  void Shutdown() override;

  PL_NODISCARD plResult Listen() override;
  PL_NODISCARD plResult Connect() override;

  void Disconnect(plUInt32 uiReason = 0) override;
  void Disconnect(const plNetworkConnection& connection, plUInt32 uiReason = 0) override;
  void DisconnectAll(plUInt32 uiReason) override;

  PL_NODISCARD plResult PopEvent(plNetworkEvent& event) override;
  void Flush() override;

  void SendMessages(plEnum<plNetworkChannelTypeEnum> channelType, const plNetworkMessage& message) override;
  void SendMessages(plEnum<plNetworkChannelTypeEnum> channelType, const plNetworkMessage& message, plNetworkConnection target) override;
  void SendMessages(plEnum<plNetworkChannelTypeEnum> channelType, const plNetworkMessage& message, plDynamicArray<plNetworkConnection> target) override;

  plNetworkStats GetStats() const override;
  plNetworkStats GetStats(plNetworkConnection target) const override;

  /// \brief "steam:<SteamID64>:<port>" while listening over relay; empty otherwise.
  plString GetLocalSessionAddress() const override;

  /// \brief The IP port the host listens on, 0 when it doesn't. Useful when m_uiServerPort was 0.
  plUInt16 GetListenPort() const;

  /// \brief The Steam connection handle of a connection, 0 when it is unknown. For Steam API calls the driver doesn't wrap.
  plUInt32 GetSteamConnection(plNetworkConnection connection) const;

  /// \brief Parses an address as described above. Returns false when it is neither a SteamID nor an IP address.
  static bool ParseAddress(plStringView sAddress, plUInt16 uiDefaultPort, plUInt64& out_uiSteamID, plString& out_sIp, plUInt16& out_uiPort);

private:
  struct Link
  {
    plUInt32 m_hConnection = 0;
    plUInt32 m_uiConnectionID = 0;
    bool m_bConnected = false;          ///< The Connected event was reported.
    plUInt32 m_uiNextSequence = 1;      ///< UnreliableOrdered, outgoing.
    plUInt32 m_uiLastSequence = 0;      ///< UnreliableOrdered, incoming.
    plUInt64 m_uiPacketsSent = 0;
    plUInt64 m_uiBytesSent = 0;
    plUInt64 m_uiBytesReceived = 0;
  };

  struct StatusChange
  {
    plUInt32 m_hConnection = 0;
    plUInt32 m_hListenSocket = 0;
    plInt32 m_iState = 0;
    plInt32 m_iEndReason = 0;
  };

  struct PendingEvent
  {
    plNetworkEventTypeEnum::Enum m_Type = plNetworkEventTypeEnum::Connected;
    plUInt32 m_uiConnectionID = 0;
    plUInt32 m_uiData = 0;
    plUInt32 m_hCloseAfter = 0; ///< Released once the event is reported, after the connection's last messages.
  };

  static void OnStatusChanged(SteamNetConnectionStatusChangedCallback_t* pInfo);
  void ProcessStatusChanges();
  void HandleStatusChange(const StatusChange& change);
  bool ReceiveMessage(plNetworkEvent& event);
  void Send(Link& link, plNetworkChannelTypeEnum::Enum channel, const plNetworkMessage& message);
  void CloseLink(plUInt32 hConnection, plUInt32 uiReason);
  Link* FindLink(plUInt32 uiConnectionID);
  const Link* FindLink(plUInt32 uiConnectionID) const;
  bool IsServer() const { return m_hListenP2P != 0 || m_hListenIP != 0; }
  void ReleaseLink(plUInt32 hConnection);

  plNetworkConfig m_Config;
  plNetworkPeer* m_pNetworkPeer = nullptr;
  bool m_bInitialized = false;

  plUInt32 m_hPollGroup = 0;
  plUInt32 m_hListenP2P = 0;
  plUInt32 m_hListenIP = 0;
  plUInt32 m_hServer = 0; ///< Client side: the connection to the host.

  plHashTable<plUInt32, Link> m_Links; ///< By Steam connection handle.
  plHashTable<plUInt32, plUInt32> m_ConnectionToHandle;
  plUInt64 m_uiNextConnectionID = 1;
  plUInt32 m_uiOpenConnections = 0; ///< Server side: accepted and not yet closed, for the connection limit.

  plDynamicArray<StatusChange> m_StatusChanges; ///< Filled by OnStatusChanged; guarded by the driver map's mutex.
  plDeque<PendingEvent> m_PendingConnects;
  plDeque<PendingEvent> m_PendingDisconnects;
};
