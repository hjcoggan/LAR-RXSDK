// Midnight Club: Los Angeles recomp — online multiplayer client. See mcla_online.h.

#include "xam/mcla_online.h"
#include "xam/mcla_online_protocol.h"

#include <rex/platform.h>
#include <rex/platform/socket.h>
#include <rex/platform/thread.h>
#include <rex/xam/title_channel.h>

#include "xam/categories.h"
#include "xam/socket_object.h"
#include "xam/xam_state.h"
#include <rex/xam/user_profile.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if REX_PLATFORM_WIN32
#include <process.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace rex::xam {

using namespace mclaonline;

namespace {

bool RoomGateClosed(RoomIntent intent) {
  return intent != RoomIntent::kClear && intent != RoomIntent::kOpen &&
         intent != RoomIntent::kProtectedActive;
}

// The title's handler. Its own lock, held across the call, so a removal waits
// for a call in progress.
std::mutex g_title_mutex;
TitleMessageHandler g_title_handler = nullptr;
void* g_title_context = nullptr;

void DeliverTitleMessage(uint8_t type, const uint8_t* body, size_t len) {
  std::lock_guard<std::mutex> lock(g_title_mutex);
  if (g_title_handler) {
    g_title_handler(g_title_context, type, body, len);
  }
}

#if REX_PLATFORM_WIN32
// Winsock needs starting before the first socket call. The title's own startup
// does this too; doing it here as well covers callers that arrive earlier and
// host tests. No matching cleanup: the socket layer stays usable for the
// process lifetime.
void EnsureWinsock() {
  static std::once_flag once;
  std::call_once(once, [] {
    WSADATA data{};
    WSAStartup(MAKEWORD(2, 2), &data);
  });
}
#else
void EnsureWinsock() {}
#endif

// A nonzero session id from the process id, a steady clock and OS entropy, so
// two machines starting at the same moment do not collide.
uint64_t MakeSessionId() {
#if REX_PLATFORM_WIN32
  const uint64_t pid = static_cast<uint64_t>(_getpid());
#else
  const uint64_t pid = static_cast<uint64_t>(getpid());
#endif
  std::random_device random;
  const uint64_t entropy =
      (static_cast<uint64_t>(random()) << 32) ^ static_cast<uint64_t>(random());
  const uint64_t clock = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  uint64_t id = (pid << 32) ^ clock ^ entropy ^ 0x4D434C41ull;  // MCLA Magic
  if (id == 0) {
    id = 1;
  }
  return id;
}

// A relay that went quiet. It pings every peer every 2 s, so this long without any datagram means
// it, or the path to it, is gone (a restart, a new NAT port, a sleep). The client then registers
// again, which is how the relay learns the new address.
constexpr uint32_t kQuietMs = 3500;
constexpr uint32_t kQuietJitterMs = 500;
constexpr uint32_t kQuietFirstGapMs = 1000;
constexpr uint32_t kQuietMaxGapMs = 5000;  // the heartbeat period: no faster than normal once backed off
// How long a failed name lookup is left alone before the next ask tries again.
constexpr uint32_t kLookupRetryMs = 5000;

std::atomic<HostResolver> g_resolver{nullptr};

bool DefaultResolve(const char* host, uint32_t* out) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) {
    return false;
  }
  *out = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr;
  freeaddrinfo(res);
  return true;
}

}  // namespace

void SetHostResolver(HostResolver resolver) {
  g_resolver.store(resolver);
}

void SetTitleMessageHandler(TitleMessageHandler handler, void* context) {
  std::lock_guard<std::mutex> lock(g_title_mutex);
  g_title_handler = handler;
  g_title_context = context;
}

bool SendTitleMessage(uint8_t type, const void* body, size_t len) {
  return OnlineClient::Get().SendTitle(type, body, len);
}

OnlineSettings& GetOnlineSettings() {
  static OnlineSettings settings;
  return settings;
}

Result<void> RegisterOnlineSettings(ISettingsRegistry& registry) {
  OnlineSettings& settings = GetOnlineSettings();
  if (auto added = registry.Register(settings); !added) {
    return added;
  }
  // The names these settings had as v0.10 flat cvars. Config files, the
  // launcher and the command line written for an older build keep working;
  // each use of an old name adds one notice to the log.
  registry.AddAlias("mcla_online_enable", settings.enable.GetName());
  registry.AddAlias("mcla_online_server", settings.server.GetName());
  registry.AddAlias("mcla_online_port", settings.port.GetName());
  registry.AddAlias("mcla_online_connect_timeout_ms", settings.connect_timeout_ms.GetName());
  return {};
}

void UnregisterOnlineSettings(ISettingsRegistry& registry) {
  registry.Unregister(GetOnlineSettings());
}

OnlineClient& OnlineClient::Get() {
  static OnlineClient instance;
  return instance;
}

bool OnlineClient::Enabled() {
  return GetOnlineSettings().enable.Get();
}

uint32_t OnlineClient::NowMs() {
  using namespace std::chrono;
  return static_cast<uint32_t>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

OnlineClient::~OnlineClient() {
  Shutdown();
}

uint32_t OnlineClient::virtual_ip() {
  std::lock_guard<std::mutex> lock(mutex_);
  return virtual_ip_;
}

uint64_t OnlineClient::session_id() {
  std::lock_guard<std::mutex> lock(mutex_);
  return session_id_;
}

static void FillHeader(MsgHeader& h, MsgType type) {
  h.magic = kMagic;
  h.version = kProtocolVersion;
  h.type = static_cast<uint8_t>(type);
}

// How long a server that never answered is left alone after a caller gave up on
// it, before the next ask connects to it again.
constexpr uint32_t kSilentRetryMs = 1000;

// What the settings point the client at, to tell a change of server from none.
static std::string ConfiguredEndpoint() {
  return GetOnlineSettings().server.Get() + "|" + std::to_string(GetOnlineSettings().port.Get());
}

void OnlineClient::EnsureStarted() {
  // One start or restart at a time. Never taken while mutex_ is held.
  std::lock_guard<std::mutex> start_lock(start_mutex_);
  const std::string endpoint = ConfiguredEndpoint();
  // The first register goes out here, possibly before any socket has handed the
  // profile over (xam_net.cpp): without it the relay is told "Player", which a
  // server that checks nicks refuses.
  if (XAMState* xam = FindCurrentXAM()) {
    const UserProfile& profile = xam->GetUserProfile();
    SetGamertag(profile.GetName().c_str());
    SetXuid(profile.GetXUID());
  }
  bool restart = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
      // The server setting changed, or this server never answered: connect again.
      // A silent server waits kSilentRetryMs after a caller gave up on it, so a
      // second guest thread asking right after does not wait out the timeout again.
      const bool moved = endpoint != endpoint_;
      const bool silent = connection_checked_ && !server_online_ &&
                          NowMs() - gave_up_ms_ >= kSilentRetryMs;
      if (!moved && !silent) {
        return;
      }
      // Only while the title has no socket registered, since a socket's virtual ip
      // and the peers it talks to belong to the server it was bound under.
      if (!sockets_by_port_.empty()) {
        if (moved && deferred_endpoint_ != endpoint) {
          deferred_endpoint_ = endpoint;
          REXXAM_INFO("[mcla-online] server changed to {}; connecting once the title closes its "
                      "sockets",
                      GetOnlineSettings().server.Get());
        }
        return;
      }
      restart = true;
    }
    // A lookup that just failed is not repeated on every ask: each one would hold up the caller.
    if (failed_lookup_endpoint_ == endpoint &&
        NowMs() - failed_lookup_ms_ < kLookupRetryMs) {
      return;
    }
  }

  // Resolve the configured server with no lock held: a slow lookup must not stop the title's sends
  // and receives. Accepts "host" or "host:port" (an IP or hostname; e.g. a playit.gg tunnel
  // "xxxx.ply.gg:2721"). Default 127.0.0.1 and port kServerPort (31000) for localhost play.
  EnsureWinsock();
  std::string host = GetOnlineSettings().server.Get();
  const int cfg_port = GetOnlineSettings().port.Get();
  uint16_t port = (cfg_port > 0 && cfg_port < 65536) ? static_cast<uint16_t>(cfg_port)
                                                     : static_cast<uint16_t>(kServerPort);
  if (auto colon = host.rfind(':'); colon != std::string::npos) {
    const int p = std::atoi(host.c_str() + colon + 1);
    if (p > 0 && p < 65536) {
      port = static_cast<uint16_t>(p);
    }
    host = host.substr(0, colon);
  }
  uint32_t server_addr = htonl(INADDR_LOOPBACK);  // an empty name means this machine
  if (!host.empty()) {
    HostResolver resolve = g_resolver.load();
    if (!resolve) {
      resolve = DefaultResolve;
    }
    if (!resolve(host.c_str(), &server_addr)) {
      // No silent fall back to loopback: that would register with whatever listens here.
      {
        std::lock_guard<std::mutex> lock(mutex_);
        failed_lookup_ms_ = NowMs();
        failed_lookup_endpoint_ = endpoint;
      }
      REXXAM_ERROR("[mcla-online] could not resolve server '{}'; not connecting", host);
      return;
    }
  }

  if (restart) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (server_online_) {
        RegisterMsg bye{};
        FillHeader(bye.hdr, MsgType::kUnregister);
        bye.session.session_id = session_id_;
        SendRaw(&bye, sizeof(bye));
      }
    }
    ShutdownLocked();  // joins the threads, which take mutex_
    REXXAM_INFO("[mcla-online] restarting the client");
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    endpoint_ = endpoint;
    deferred_endpoint_.clear();
    failed_lookup_ms_ = 0;
    failed_lookup_endpoint_.clear();
    last_rx_ms_.store(NowMs());
    next_requiet_ms_ = 0;
    requiet_gap_ms_ = 0;
    gave_up_ms_ = 0;
    virtual_ip_ = 0;
    game_port_ = 0;
    server_online_ = false;
    connection_checked_ = false;
    hosting_ = false;
    advertise_as_host_ = true;
    fallback_socket_ = nullptr;
    sessions_.clear();
    sessions_ready_ = false;
    rex::platform::Socket sock = rex::platform::Socket::Create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (!sock.IsValid()) {
      REXXAM_ERROR("[mcla-online] control socket() failed: {}", rex::platform::GetSocketError());
      return;
    }
    // A big receive buffer: the default (64 KB on Windows) holds about half a second of a full
    // room, and a stalled receive thread would lose datagrams in the kernel.
    {
      const i32 receive_buffer = 1 << 20;
      sock.SetOption(SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    }
#if REX_PLATFORM_WIN32
    {
      // No WSAECONNRESET from an ICMP port unreachable (a restarting relay): it would fail the
      // next send or receive on this connected socket. Other platforms report no such error here.
      constexpr DWORD kUdpConnReset = _WSAIOW(IOC_VENDOR, 12);  // SIO_UDP_CONNRESET
      BOOL off = FALSE;
      DWORD returned = 0;
      WSAIoctl(static_cast<SOCKET>(sock.GetHandle()), kUdpConnReset, &off, sizeof(off), nullptr, 0,
               &returned, nullptr, nullptr);
    }
#endif
    sockaddr_in srv{};
    srv.sin_family = AF_INET;
    srv.sin_port = htons(port);
    srv.sin_addr.s_addr = server_addr;
    REXXAM_INFO("[mcla-online] server {}:{}", host, port);
    if (sock.Connect(reinterpret_cast<sockaddr*>(&srv), sizeof(srv)) != 0) {
      REXXAM_ERROR("[mcla-online] control connect() failed: {}", rex::platform::GetSocketError());
      return;
    }
    auto stop_event = rex::platform::Event::CreateManualResetEvent(false);
    if (!stop_event) {
      REXXAM_ERROR("[mcla-online] control event creation failed");
      return;
    }
    if (sock.Prepare(stop_event.get()) != 0) {
      REXXAM_ERROR("[mcla-online] control socket prepare failed: {}",
                   rex::platform::GetSocketError());
      return;
    }
    control_sock_ = std::move(sock);
    stop_event_ = std::move(stop_event);
    session_id_ = MakeSessionId();
    started_ = true;
    run_.store(true);
    connection_checked_ = false;
    server_online_ = false;
    startup_time_ms_ = NowMs();
  }
  recv_thread_ = std::thread([this] { RecvLoop(); });
  heartbeat_thread_ = std::thread([this] { HeartbeatLoop(); });
  {
    // Request a virtual ip right away (don't wait for the first ~5s heartbeat) so
    // XNetGetTitleXnAddr can hand the title its real vip before it builds its
    // advertised session XNADDR.
    std::lock_guard<std::mutex> lock(mutex_);
    SendRegister(hosting_);
  }
  REXXAM_INFO("[mcla-online] client started, session={:016X}", session_id_);
}

void OnlineClient::Shutdown() {
  std::lock_guard<std::mutex> start_lock(start_mutex_);
  ShutdownLocked();
  std::lock_guard<std::mutex> lock(mutex_);
  failed_lookup_endpoint_.clear();
  online_version_.reset();
  room_intent_ = RoomIntent::kClear;
  dropped_deliveries_ = 0;
}

void OnlineClient::ShutdownLocked() {
  run_.store(false);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_event_) {
      stop_event_->Set();
    }
  }
  if (recv_thread_.joinable()) {
    recv_thread_.join();
  }
  if (heartbeat_thread_.joinable()) {
    heartbeat_thread_.join();
  }
  std::lock_guard<std::mutex> lock(mutex_);
  control_sock_ = rex::platform::Socket();
  stop_event_.reset();
  started_ = false;
}

bool OnlineClient::SendTitle(uint8_t type, const void* body, size_t len) {
  if (type < kTitleMessageFirst || type > kTitleMessageLast || len > kTitleMessageMaxBody ||
      (len && !body)) {
    return false;
  }
  uint8_t packet[sizeof(MsgHeader) + kTitleMessageMaxBody];
  MsgHeader header{};
  FillHeader(header, static_cast<MsgType>(type));
  std::memcpy(packet, &header, sizeof(header));
  if (len) {
    std::memcpy(packet + sizeof(header), body, len);
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (!server_online_ || !control_sock_.IsValid()) {
    return false;
  }
  return SendRaw(packet, static_cast<int>(sizeof(header) + len));
}

bool OnlineClient::SendRaw(const void* data, int len) {
  if (!control_sock_.IsValid()) {
    return false;
  }
  // One nonblocking send: a full send buffer drops the datagram instead of looping.
  return control_sock_.Send(data, len, 0) == len;
}

// Fills the session block shared by kRegister and kHeartbeat. Caller must hold
// mutex_ (every call site already does).
void OnlineClient::FillSession(SessionInfo& s, bool is_host) const {
  s.session_id = session_id_;
  s.virtual_ip = virtual_ip_;
  s.host_port = game_port_;
  s.gamemode = host_gamemode_;
  s.map = host_map_;
  s.max_players = host_max_;
  // Prefer the real MaxPlayers the game chose (session property 0x1000000F,
  // 2..31, the engine's limit) over the placeholder, so the relay/lobby advertise the true session
  // size instead of a fixed 4 (which capped joins and caused "no free slot").
  for (uint16_t i = 0; i < prop_count_; ++i) {
    if (props_[i].id == 0x1000000F) {
      uint32_t v = props_[i].value;
      if (v >= 2 && v <= 31) {
        s.max_players = static_cast<uint8_t>(v);
      }
      break;
    }
  }
  s.cur_players = host_cur_;
  s.is_host = is_host && !RoomGateClosed(room_intent_) ? 1 : 0;
  std::snprintf(s.name, sizeof(s.name), "%s", host_name_[0] ? host_name_ : "MCLA");
  std::snprintf(s.gamertag, sizeof(s.gamertag), "%s", gamertag_[0] ? gamertag_ : "Player");
  s.xuid = xuid_;
  s.prop_count = prop_count_;
  std::memcpy(s.props, props_, prop_count_ * sizeof(SessionProp));
  if (online_version_) {
    s.props[s.prop_count++] = {kOnlineVersionPropId, *online_version_};
  }
  if (room_intent_ != RoomIntent::kClear) {
    s.props[s.prop_count++] = {kRoomMarkerPropId, static_cast<uint32_t>(room_intent_)};
  }
}

void SetOnlineVersion(std::optional<uint32_t> version) {
  auto& client = OnlineClient::Get();
  std::lock_guard<std::mutex> lock(client.mutex_);
  client.online_version_ = version;
}

void SetRoomIntent(RoomIntent intent) {
  auto& client = OnlineClient::Get();
  std::lock_guard<std::mutex> lock(client.mutex_);
  if (RoomGateClosed(intent)) {
    intent = RoomIntent::kProtectedPending;
  }
  const bool changed = client.room_intent_ != intent;
  client.room_intent_ = intent;
  client.dropped_deliveries_ = 0;
  // Keep the host request so a lease renewal can restore it immediately.
  if (changed && client.started_ && client.hosting_) {
    client.SendRegister(client.hosting_);
  }
}

RoomGateStatus GetRoomGateStatus() {
  auto& client = OnlineClient::Get();
  std::lock_guard<std::mutex> lock(client.mutex_);
  return {RoomGateClosed(client.room_intent_), client.dropped_deliveries_};
}

void OnlineClient::SetSessionProps(const std::vector<SessionProp>& props) {
  std::lock_guard<std::mutex> lock(mutex_);
  prop_count_ = 0;
  for (const auto& prop : props) {
    if (prop_count_ == kGameMaxSessionProps) {
      break;
    }
    if (!IsReservedSessionPropId(prop.id)) {
      props_[prop_count_++] = prop;
    }
  }
}

void OnlineClient::UpdateSessionProp(uint32_t id, uint32_t value) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (IsReservedSessionPropId(id)) {
    return;
  }
  // Update in place if we already carry this id.
  for (uint16_t i = 0; i < prop_count_; ++i) {
    if (props_[i].id == id) {
      props_[i].value = value;
      return;
    }
  }
  // Otherwise append (bounded).
  if (prop_count_ < kGameMaxSessionProps) {
    props_[prop_count_].id = id;
    props_[prop_count_].value = value;
    ++prop_count_;
  }
}

void OnlineClient::SetGamertag(const char* gamertag) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!gamertag || !gamertag[0]) {
    return;
  }
  // Truncates to 15 chars + NUL, which is already the Xbox gamertag limit.
  std::snprintf(gamertag_, sizeof(gamertag_), "%s", gamertag);
}

void OnlineClient::SetXuid(uint64_t xuid) {
  std::lock_guard<std::mutex> lock(mutex_);
  xuid_ = xuid;
}

void OnlineClient::SendRegister(bool is_host) {
  RegisterMsg msg{};
  FillHeader(msg.hdr, MsgType::kRegister);
  FillSession(msg.session, is_host);
  SendRaw(&msg, sizeof(msg));
}

void OnlineClient::Reprobe() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_ || !control_sock_.IsValid()) {
    return;
  }
  SendRegister(hosting_);
}

void OnlineClient::OnBind(SocketObject* match_socket, uint16_t port, bool explicit_port,
                          bool bound) {
  EnsureStarted();
  std::lock_guard<std::mutex> lock(mutex_);
  const auto existing = sockets_by_port_.find(port);
  if (!bound && existing != sockets_by_port_.end() && existing->second != match_socket) {
    // A failed bind must not replace the live socket registered on this port.
    return;
  }
  sockets_by_port_[port] = match_socket;
  if (port != 1000 && port != 1001 &&
      (bound || fallback_socket_ == nullptr || fallback_socket_ == match_socket)) {
    fallback_socket_ = match_socket;
  }
  // Advertised as the host port: the last port the title asked for. Sockets it opens on a port of the
  // system's choosing (it does so when a session starts) must not replace it: the title keeps its
  // own address from the first bind, and a host answers a joiner only when both agree on it.
  if (port != 1001 && explicit_port) {
    game_port_ = port;
  }
  SendRegister(hosting_);
  REXXAM_INFO("[mcla-online] peer registered (port {})", port);
}

void OnlineClient::OnCloseSocket(SocketObject* socket) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (fallback_socket_ == socket) {
    fallback_socket_ = nullptr;
  }
  for (auto it = sockets_by_port_.begin(); it != sockets_by_port_.end();) {
    if (it->second == socket) {
      it = sockets_by_port_.erase(it);
    } else {
      ++it;
    }
  }
}

void OnlineClient::OnSocketsShutdown() {
  std::lock_guard<std::mutex> lock(mutex_);
  fallback_socket_ = nullptr;
  sockets_by_port_.clear();
}

void OnlineClient::RegisterHost(uint32_t gamemode, uint32_t map, uint8_t max_players,
                                uint8_t cur_players, const char* name, uint32_t listen_flags) {
  constexpr uint32_t kEnable = 0x01, kDisable = 0x02, kRelease = 0x10;
  if (listen_flags & (kDisable | kRelease)) {
    // Exit Match releases the listener. Keep the peer connected, but stop listing the room.
    std::lock_guard<std::mutex> lock(mutex_);
    if (hosting_) {
      hosting_ = false;
      SendRegister(false);
    }
    return;
  }
  if (!(listen_flags & kEnable)) {
    return;  // Updating data or bandwidth alone cannot open a room.
  }
  EnsureStarted();
  std::lock_guard<std::mutex> lock(mutex_);
  if (!advertise_as_host_) {
    return;
  }
  hosting_ = true;
  host_gamemode_ = gamemode;
  host_map_ = map;
  host_max_ = max_players;
  host_cur_ = cur_players;
  std::snprintf(host_name_, sizeof(host_name_), "%s", name ? name : "MCLA");
  SendRegister(true);
  REXXAM_INFO("[mcla-online] REGISTER host port={} mode={} {}/{}", game_port_, gamemode,
              cur_players, max_players);
}

void OnlineClient::Unregister() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!control_sock_.IsValid()) {
    return;
  }
  RegisterMsg msg{};
  FillHeader(msg.hdr, MsgType::kUnregister);
  msg.session.session_id = session_id_;
  SendRaw(&msg, sizeof(msg));
  hosting_ = false;
}

void OnlineClient::SendQuery() {
  QueryMsg msg{};
  FillHeader(msg.hdr, MsgType::kQuery);
  SendRaw(&msg, sizeof(msg));
}

std::vector<SessionInfo> OnlineClient::QuerySessions(int timeout_ms) {
  EnsureStarted();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_ready_ = false;
    SendQuery();
  }
  {
    std::unique_lock<std::mutex> lock(mutex_);
    sessions_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                          [this] { return sessions_ready_; });
    return sessions_;
  }
}

void OnlineClient::SendRelay(uint32_t dest_vip, uint16_t port, const uint8_t* data, uint16_t len) {
  if (len > kMaxInner) {
    len = kMaxInner;
  }
  // The packet is built before the lock, which then covers only the send: Shutdown resets the
  // socket under the same lock.
  uint8_t buf[sizeof(RelayMsg) + kMaxInner];
  RelayMsg msg{};
  FillHeader(msg.hdr, MsgType::kRelay);
  msg.addr = dest_vip;  // 0 = broadcast
  msg.src_port = port;  // unified deliver-to + source port
  msg.inner_len = len;
  std::memcpy(buf, &msg, sizeof(msg));
  if (len) {
    std::memcpy(buf + sizeof(RelayMsg), data, len);
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (!control_sock_.IsValid()) {
    return;
  }
  SendRaw(buf, static_cast<int>(sizeof(RelayMsg) + len));
}

void OnlineClient::RecvLoop() {
  // The thread only copies a datagram and sets an event: a high priority cannot starve anything,
  // and under a loaded CPU it keeps the delivery tail from reaching tens of milliseconds.
  rex::platform::SetCurrentThreadPriority(rex::platform::ThreadPriority::kHighest);
  uint8_t buf[sizeof(RelayMsg) + kMaxInner + 64];
  while (run_.load()) {
    rex::platform::SocketHandle handle = rex::platform::kInvalidSocket;
    rex::platform::Event* stop_event = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!control_sock_.IsValid() || !stop_event_) {
        break;
      }
      handle = control_sock_.GetHandle();
      stop_event = stop_event_.get();
    }
    const rex::platform::SocketWait wait{handle, stop_event, rex::platform::SocketReady::kRead};
    const rex::platform::WaitResult waited =
        rex::platform::WaitSockets({&wait, 1}, false, std::chrono::milliseconds(500));
    if (!run_.load()) {
      break;
    }
    if (waited == rex::platform::WaitResult::kFailed) {
#if REX_PLATFORM_WIN32
      // WaitForMultipleObjectsEx failed; its code is in GetLastError, not Winsock.
      REXXAM_ERROR("[mcla-online] control socket wait failed");
#else
      REXXAM_ERROR("[mcla-online] control socket wait failed: {}",
                   rex::platform::GetSocketError());
#endif
      break;
    }
    if (waited != rex::platform::WaitResult::kSuccess) {
      continue;
    }
    while (run_.load()) {
      // No lock: control_sock_ is only reset by ShutdownLocked after this thread was joined, and a
      // lock held across the syscall would hold up every send.
      const i32 received = control_sock_.Recv(buf, static_cast<i32>(sizeof(buf)), 0);
      if (received < 0) {
        // A would-block ends the drain; any other socket error is consumed here
        // and the wait below blocks for the next wake instead of spinning.
        break;
      }
      if (received < static_cast<i32>(sizeof(MsgHeader))) {
        continue;
      }
      MsgHeader header;
      std::memcpy(&header, buf, sizeof(header));
      if (header.magic != kMagic || header.version != kProtocolVersion) {
        continue;
      }
      last_rx_ms_.store(NowMs());
      switch (static_cast<MsgType>(header.type)) {
        case MsgType::kRegisterAck: {
          if (received >= static_cast<i32>(sizeof(RegisterMsg))) {
            RegisterMsg message;
            std::memcpy(&message, buf, sizeof(message));
            std::lock_guard<std::mutex> lock(mutex_);
            server_online_ = true;
            connection_checked_ = true;
            if (virtual_ip_ == 0) {
              virtual_ip_ = message.session.virtual_ip;
              REXXAM_INFO("[mcla-online] assigned virtual ip {}.{}.{}.{}", (virtual_ip_ >> 24) & 0xFF,
                          (virtual_ip_ >> 16) & 0xFF, (virtual_ip_ >> 8) & 0xFF, virtual_ip_ & 0xFF);
            }
          }
          break;
        }
        case MsgType::kPing: {
          // Server RTT probe: echo the token straight back as a kPong.
          if (received >= static_cast<i32>(sizeof(PingMsg))) {
            PingMsg message;
            std::memcpy(&message, buf, sizeof(message));
            message.hdr.type = static_cast<uint8_t>(MsgType::kPong);
            std::lock_guard<std::mutex> lock(mutex_);
            SendRaw(&message, sizeof(message));
          }
          break;
        }
        case MsgType::kList: {
          if (received >= static_cast<i32>(sizeof(ListMsg))) {
            ListMsg message;
            std::memcpy(&message, buf, sizeof(message));
            const uint16_t count = message.count;
            const size_t expected = sizeof(ListMsg) + count * sizeof(SessionInfo);
            if (received >= static_cast<i32>(expected)) {
              std::lock_guard<std::mutex> lock(mutex_);
              sessions_.clear();
              sessions_.reserve(count);
              const uint8_t* entries = buf + sizeof(ListMsg);
              for (uint16_t i = 0; i < count; ++i) {
                SessionInfo session;
                std::memcpy(&session, entries + i * sizeof(SessionInfo), sizeof(session));
                sessions_.push_back(session);
              }
              sessions_ready_ = true;
              REXXAM_INFO("[mcla-online] received session list: {} sessions", count);
              sessions_cv_.notify_all();
            }
          }
          break;
        }
        case MsgType::kRelayDeliver: {
          if (received >= static_cast<i32>(sizeof(RelayMsg))) {
            RelayMsg message;
            std::memcpy(&message, buf, sizeof(message));
            const uint16_t inner_len = message.inner_len;
            if (inner_len <= kMaxInner &&
                received >= static_cast<i32>(sizeof(RelayMsg) + inner_len)) {
              // Queue the inner packet onto the matching socket so WSARecvFrom
              // returns it with the sender's virtual ip as the source address. The
              // lookup and the delivery both run under mutex_: closesocket and the
              // title's socket shutdown remove the socket under the same lock, so
              // the socket cannot be destroyed while it is being written to.
              const uint32_t src_vip = message.addr;
              const uint16_t src_port = message.src_port;
              std::lock_guard<std::mutex> lock(mutex_);
              if (RoomGateClosed(room_intent_)) {
                ++dropped_deliveries_;
                break;
              }
              SocketObject* sock = nullptr;
              auto it = sockets_by_port_.find(src_port);
              if (it != sockets_by_port_.end()) {
                sock = it->second;
              } else {
                sock = fallback_socket_;
              }
              if (sock) {
                sock->QueuePacket(src_vip, src_port, buf + sizeof(RelayMsg), inner_len);
              }
            }
          }
          break;
        }
        default:
          if (header.type >= kTitleMessageFirst && header.type <= kTitleMessageLast) {
            DeliverTitleMessage(header.type, buf + sizeof(MsgHeader),
                                static_cast<size_t>(received) - sizeof(MsgHeader));
          }
          break;
      }
    }
  }
}

void OnlineClient::HeartbeatLoop() {
  std::minstd_rand rng(static_cast<uint32_t>(std::random_device{}()) ^ NowMs());
  auto jitter = [&rng](uint32_t max_ms) {
    return max_ms ? static_cast<uint32_t>(rng() % (max_ms + 1)) : 0u;
  };
  int ticks = 0;
  while (run_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!run_.load()) {
      break;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!control_sock_.IsValid()) {
      continue;
    }
    const uint32_t now = NowMs();
    if (++ticks >= 50) {  // ~5s
      ticks = 0;
      RegisterMsg msg{};
      FillHeader(msg.hdr, MsgType::kHeartbeat);
      FillSession(msg.session, hosting_);
      SendRaw(&msg, sizeof(msg));
    }
    // The relay pings every peer every 2 s. While it has answered before and now says nothing,
    // register again instead of waiting for the next heartbeat, so it learns the address it sees
    // now. Same session, same virtual ip, no socket touched. The first one is jittered so the
    // clients of a restarted relay do not all register in the same instant, then it backs off to
    // the heartbeat period. Any datagram from the relay ends it.
    if (server_online_ && now - last_rx_ms_.load() > kQuietMs) {
      if (next_requiet_ms_ == 0) {
        requiet_gap_ms_ = kQuietFirstGapMs;
        next_requiet_ms_ = (now + jitter(kQuietJitterMs)) | 1;
      }
      if (static_cast<int32_t>(now - next_requiet_ms_) >= 0) {
        SendRegister(hosting_);
        requiet_gap_ms_ = std::min(requiet_gap_ms_ * 2, kQuietMaxGapMs);
        next_requiet_ms_ = (now + requiet_gap_ms_ + jitter(requiet_gap_ms_ / 4)) | 1;
      }
    } else {
      next_requiet_ms_ = 0;
    }
  }
}

uint16_t OnlineClient::game_port() {
  std::lock_guard<std::mutex> lock(mutex_);
  return game_port_;
}

bool OnlineClient::connection_checked() {
  std::lock_guard<std::mutex> lock(mutex_);
  return connection_checked_;
}

bool OnlineClient::server_online() {
  std::lock_guard<std::mutex> lock(mutex_);
  return server_online_;
}

bool OnlineClient::advertise_as_host() {
  std::lock_guard<std::mutex> lock(mutex_);
  return advertise_as_host_;
}

void OnlineClient::set_advertise_as_host(bool advertise) {
  std::lock_guard<std::mutex> lock(mutex_);
  advertise_as_host_ = advertise;
  if (!advertise && hosting_) {
    // We hosted earlier in this process and have now joined someone else's
    // session. Skipping RegisterHost is not enough: the heartbeat keeps
    // resending is_host from hosting_, so the server would go on advertising a
    // session we already left. Clear it and tell the server right away.
    hosting_ = false;
    SendRegister(false);
  }
}

uint32_t OnlineClient::startup_time_ms() {
  std::lock_guard<std::mutex> lock(mutex_);
  return startup_time_ms_;
}

void OnlineClient::set_connection_checked(bool checked) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (checked && !connection_checked_ && !server_online_) {
    gave_up_ms_ = NowMs();
  }
  connection_checked_ = checked;
}

}  // namespace rex::xam
