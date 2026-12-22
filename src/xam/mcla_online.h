// Midnight Club: Los Angeles recomp — online multiplayer client.
//
// Bridges the game's emulated XNet (xam_net.cpp) to the localhost matchmaker +
// relay. The game does LAN-broadcast discovery on port 1001; we route those
// broadcasts (and the unicast replies) through the server so they cross
// processes/machines, and deliver them into the match socket's packet queue.
// Each instance gets a server-assigned VIRTUAL IP used as its peer identity.
//
// Gated entirely by the `mcla_online.enable` setting (old name
// `mcla_online_enable`, still accepted in config files).
//
// The relay connection uses the SDK's portable socket layer and runs on
// Windows, Linux and macOS.

#pragma once

#include "xam/mcla_online_protocol.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/platform/socket.h>
#include <rex/result.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xam/title_channel.h>

namespace rex::xam {

struct SocketObject;

// The online client's settings. v0.10 had them as the flat cvars
// mcla_online_enable / _server / _port / _connect_timeout_ms; they now live in
// the `mcla_online` scope and the old flat names stay as aliases (see
// RegisterOnlineSettings), so a larecomp.toml written by an older build keeps
// working.
class OnlineSettings final : public SettingOwner {
 public:
  REX_SETTING(bool, enable, false,
              "Route Midnight Club: Los Angeles System Link multiplayer through the "
              "matchmaker/relay (online play). Off = normal behaviour.");
  REX_SETTING(std::string, server, "127.0.0.1",
              "Matchmaker/relay server address: an IP or hostname (e.g. your public server). "
              "127.0.0.1 = localhost.");
  REX_SETTING(i32, port, static_cast<i32>(mclaonline::kServerPort),
              "Matchmaker/relay server UDP port (default 31000). Must match the port the host "
              "started the server with. A 'host:port' typed into mcla_online.server overrides "
              "this.");
  REX_SETTING(i32, connect_timeout_ms, 3000,
              "How long (ms) to wait for the relay server's first ack when enabling online "
              "before giving up and disabling. Localhost answers instantly; raise this for "
              "remote/internet servers with higher latency or packet loss.");

  OnlineSettings() : SettingOwner("mcla_online") {}
};

// Resolves a server name to an IPv4 address in network byte order; false when it cannot. The
// default is getaddrinfo. Tests replace it to make a lookup slow or fail; nullptr restores it.
using HostResolver = bool (*)(const char* host, uint32_t* ipv4_network_order);
void SetHostResolver(HostResolver resolver);

// The settings of the process. Valid for the whole life of the module.
OnlineSettings& GetOnlineSettings();

// Registers the settings and the old flat names (mcla_online_enable, ...) as
// aliases. Called by the XAM module when it connects.
[[nodiscard]] Result<void> RegisterOnlineSettings(ISettingsRegistry& registry);

// Removes the settings from the registry again (module disconnect).
void UnregisterOnlineSettings(ISettingsRegistry& registry);

class OnlineClient {
 public:
  static OnlineClient& Get();
  static bool Enabled();

  // Milliseconds on a monotonic clock, wrapping at 32 bits. Compare with
  // unsigned subtraction only.
  static uint32_t NowMs();

  // Starts the client, or connects it again while no title socket is registered:
  // when the server settings changed, or when the server never answered and a
  // caller gave up on it (set_connection_checked) at least a second ago. A change
  // made while sockets are open waits for them to close and is logged once.
  void EnsureStarted();
  void Shutdown();

  // From bind(): register this instance as a peer (assigns a virtual ip) and
  // remember the match socket so relayed packets can be queued onto it.
  // explicit_port: the title asked for this port, not an ephemeral one (port 0).
  // bound: false when the host bind failed; a failed bind cannot take a live socket's port.
  void OnBind(SocketObject* match_socket, uint16_t port, bool explicit_port, bool bound = true);
  void OnCloseSocket(SocketObject* socket);

  // The title's sockets are being shut down: forget every match socket so the
  // receive thread cannot reach one that is about to be destroyed.
  void OnSocketsShutdown();

  // Host advertises a session (from XNetQosListen).
  void RegisterHost(uint32_t gamemode, uint32_t map, uint8_t max_players, uint8_t cur_players,
                    const char* name, uint32_t listen_flags = 1);
  void Unregister();

  // Profile gamertag reported to the server with every register/heartbeat.
  // Cached here because the heartbeat thread must not touch the title state;
  // callers on a guest thread push it in.
  void SetGamertag(const char* gamertag);

  // Profile XUID reported to the server (admin panel identity). Cached because
  // the heartbeat thread must not touch title state; a guest thread pushes it.
  void SetXuid(uint64_t xuid);

  // Host session properties/contexts to advertise (the event definition). A
  // guest thread reads them from the property store and pushes them here; the
  // heartbeat thread just resends the cached copy. Empty vector clears them.
  void SetSessionProps(const std::vector<mclaonline::SessionProp>& props);

  // Upsert a single session property/context as the game sets it (from
  // XGIUserSetPropertyEx / XGIUserSetContextEx). This captures real values at
  // the moment they are set, unlike a one-shot store read which runs before the
  // game populates the store. Called on a guest thread.
  void UpdateSessionProp(uint32_t id, uint32_t value);

  // This instance's assigned virtual ip (host order); 0 until the server acks.
  uint32_t virtual_ip();
  uint64_t session_id();
  uint16_t game_port();

  bool connection_checked();
  bool server_online();

  // False once the game has created a session as a *guest* (XSessionCreate
  // without XSESSION_CREATE_HOST). A guest must not advertise a session of its
  // own to the relay, or the lobby list shows a phantom host and peers can pick
  // the wrong machine to point their netSession at. Defaults to true so the
  // ordinary host path is unchanged.
  bool advertise_as_host();
  void set_advertise_as_host(bool advertise);
  uint32_t startup_time_ms();
  void set_connection_checked(bool checked);

  // Resend the register/probe to the relay server. Used while waiting for the
  // initial ack so a dropped first datagram (common over the internet/VPN) gets
  // retried instead of falsely reporting the server offline.
  void Reprobe();

  // Query the relay server for advertised sessions. Blocks up to timeout_ms
  // waiting for the server's kList response. Returns the session list.
  std::vector<mclaonline::SessionInfo> QuerySessions(int timeout_ms = 500);

  // Relay a game packet sent from a socket bound to `port`. dest_vip == 0 =>
  // broadcast to all peers. Delivered to the peer's socket on the same port.
  void SendRelay(uint32_t dest_vip, uint16_t port, const uint8_t* data, uint16_t len);

  // rex::xam::SendTitleMessage (rex/xam/title_channel.h).
  bool SendTitle(uint8_t type, const void* body, size_t len);

 private:
  OnlineClient() = default;
  ~OnlineClient();

  friend void SetOnlineVersion(std::optional<uint32_t> version);
  friend void SetRoomIntent(RoomIntent intent);
  friend RoomGateStatus GetRoomGateStatus();

  void RecvLoop();
  void HeartbeatLoop();
  void ShutdownLocked();
  void FillSession(mclaonline::SessionInfo& s, bool is_host) const;
  void SendRegister(bool is_host);
  void SendQuery();
  // Sends one datagram on the control socket. The caller holds mutex_.
  bool SendRaw(const void* data, int len);

  std::mutex start_mutex_;
  std::mutex mutex_;
  std::string endpoint_;  // the settings the running client connected with
  std::string deferred_endpoint_;  // a changed server already logged as waiting for the sockets
  rex::platform::Socket control_sock_;
  std::unique_ptr<rex::platform::Event> stop_event_;
  bool started_ = false;
  bool connection_checked_ = false;
  bool server_online_ = false;
  uint32_t startup_time_ms_ = 0;
  uint32_t gave_up_ms_ = 0;  // when a caller stopped waiting for a server that never answered
  // Relay silence. last_rx_ms_ is the time of the last valid datagram from the relay (the relay
  // pings every peer every 2 s). The heartbeat thread owns the next two: while the relay that
  // answered before is quiet it registers again, jittered and backing off.
  std::atomic<uint32_t> last_rx_ms_{0};
  uint32_t next_requiet_ms_ = 0;
  uint32_t requiet_gap_ms_ = 0;
  uint32_t failed_lookup_ms_ = 0;  // when a name lookup last failed
  std::string failed_lookup_endpoint_;  // what it was for; empty = no failed lookup
  uint64_t session_id_ = 0;
  uint32_t virtual_ip_ = 0;
  uint16_t game_port_ = 0;

  std::optional<uint32_t> online_version_;
  RoomIntent room_intent_ = RoomIntent::kClear;
  uint64_t dropped_deliveries_ = 0;
  bool hosting_ = false;
  bool advertise_as_host_ = true;
  uint32_t host_gamemode_ = 0;
  uint32_t host_map_ = 0;
  uint8_t host_max_ = 4;
  uint8_t host_cur_ = 1;
  char host_name_[32] = {};
  char gamertag_[16] = {};
  uint64_t xuid_ = 0;
  uint16_t prop_count_ = 0;
  mclaonline::SessionProp props_[mclaonline::kGameMaxSessionProps] = {};

  // All match sockets, keyed by bound port (1001 = discovery UDP, 1000 = game
  // VDP). Relayed packets are queued onto the socket matching the dest port.
  // Entries are removed by closesocket and when the title's sockets shut down;
  // the receive thread only touches them while holding mutex_.
  std::unordered_map<uint16_t, SocketObject*> sockets_by_port_;
  SocketObject* fallback_socket_ = nullptr;

  // Session list received from server kList response.
  std::vector<mclaonline::SessionInfo> sessions_;
  std::condition_variable sessions_cv_;
  bool sessions_ready_ = false;

  std::thread recv_thread_;
  std::thread heartbeat_thread_;
  std::atomic<bool> run_{false};
};

}  // namespace rex::xam
