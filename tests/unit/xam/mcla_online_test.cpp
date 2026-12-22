/**
 * @file        tests/unit/xam/mcla_online_test.cpp
 * @brief       The online client changes server without a restart of the title
 *
 * A stand-in relay on a loopback UDP port answers kRegister with kRegisterAck, as the real relay
 * does, and records what it receives. The tests point mcla_online.server at it and check when
 * OnlineClient::EnsureStarted connects again: after a change of server while the title has no
 * socket open, not while it has one, and for a server that never answered only once a second has
 * passed since a caller gave up on it. Other cases cover the relay protocol traffic: pings,
 * heartbeats, session lists, relay sends, title messages and shutdown.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rex/platform.h>
#include <rex/platform/socket.h>
#include <rex/xam/title_channel.h>

#if REX_PLATFORM_WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "rex_test.h"

#include "../kernel/kernel_fixture.h"
#include "xam/app/xam_apps.h"
#include "xam/xam_state.h"
#include "xam/mcla_online.h"
#include "xam/mcla_online_protocol.h"
#include "xam/socket_object.h"

using rex::xam::GetOnlineSettings;
using rex::xam::OnlineClient;
namespace mo = rex::xam::mclaonline;

static_assert(mo::kProtocolVersion == 5);
static_assert(sizeof(mo::MsgHeader) == 9);
static_assert(sizeof(mo::SessionProp) == 8);
static_assert(sizeof(mo::SessionInfo) == 407);
static_assert(offsetof(mo::SessionInfo, gamertag) == 61);
static_assert(offsetof(mo::SessionInfo, xuid) == 77);
static_assert(offsetof(mo::SessionInfo, prop_count) == 85);
static_assert(offsetof(mo::SessionInfo, props) == 87);
static_assert(sizeof(mo::RegisterMsg) == 416);
static_assert(sizeof(mo::QueryMsg) == 9);
static_assert(sizeof(mo::ListMsg) == 11);
static_assert(sizeof(mo::PingMsg) == 17);
static_assert(sizeof(mo::RelayMsg) == 17);

namespace {

using namespace std::chrono_literals;

struct Received {
  uint8_t type;
  uint64_t session_id;
  std::vector<uint8_t> bytes;
};

// A relay on 127.0.0.1 that acks every register with its own virtual ip (and, when enabled,
// answers queries with the configured sessions), or stays silent.
class FakeRelay {
 public:
  FakeRelay(uint32_t virtual_ip, bool answers, std::vector<mo::SessionInfo> sessions = {},
            bool answers_queries = true)
      : virtual_ip_(virtual_ip),
        answers_(answers),
        answers_queries_(answers_queries),
        sessions_(std::move(sessions)) {
    sock_ = rex::platform::Socket::Create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(sock_.IsValid());
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(sock_.Bind(reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    i32 len = sizeof(addr);
    REQUIRE(sock_.GetLocalName(reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    port_ = ntohs(addr.sin_port);
    event_ = rex::platform::Event::CreateManualResetEvent(false);
    REQUIRE(event_ != nullptr);
    REQUIRE(sock_.Prepare(event_.get()) == 0);
    thread_ = std::thread([this] { Loop(); });
  }

  ~FakeRelay() {
    run_.store(false);
    if (event_) {
      event_->Set();
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  std::string Address() const { return "127.0.0.1:" + std::to_string(port_); }

  size_t Count(mo::MsgType type) { return Count(static_cast<uint8_t>(type)); }

  size_t Count(uint8_t type) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = 0;
    for (const Received& r : received_) {
      n += r.type == type;
    }
    return n;
  }

  // Every kPong the client sent, including one that echoes a bad magic header.
  size_t Pongs() const { return pongs_.load(); }

  // The session id of the last message of this type, 0 if none came.
  uint64_t LastSession(mo::MsgType type) { return LastSession(static_cast<uint8_t>(type)); }

  uint64_t LastSession(uint8_t type) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = received_.rbegin(); it != received_.rend(); ++it) {
      if (it->type == type) {
        return it->session_id;
      }
    }
    return 0;
  }

  std::vector<Received> Messages(mo::MsgType type) {
    return Messages(static_cast<uint8_t>(type));
  }

  std::vector<Received> Messages(uint8_t type) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Received> found;
    for (const Received& r : received_) {
      if (r.type == type) {
        found.push_back(r);
      }
    }
    return found;
  }

  bool SendPing(uint64_t token) {
    mo::PingMsg msg{};
    msg.hdr.magic = mo::kMagic;
    msg.hdr.version = mo::kProtocolVersion;
    msg.hdr.type = static_cast<uint8_t>(mo::MsgType::kPing);
    msg.token = token;
    return SendToClient(&msg, sizeof(msg));
  }

  bool SendTitle(uint8_t type, const void* body, size_t len) {
    std::vector<uint8_t> packet(sizeof(mo::MsgHeader) + len);
    mo::MsgHeader header{};
    header.magic = mo::kMagic;
    header.version = mo::kProtocolVersion;
    header.type = type;
    std::memcpy(packet.data(), &header, sizeof(header));
    if (len) {
      std::memcpy(packet.data() + sizeof(header), body, len);
    }
    return SendToClient(packet.data(), packet.size());
  }

  bool SendRaw(const void* data, size_t len) { return SendToClient(data, len); }

  // While muted the relay still records what arrives but answers no register and pings nobody.
  void Mute(bool muted) { muted_.store(muted); }

  // Like the real relay it pings its client every 2 s once the client has written, so a client
  // that treats a quiet relay as gone does not act on a test that waits several seconds.
  void PingEvery(std::chrono::milliseconds every) { ping_every_ms_.store(static_cast<int>(every.count())); }

  // The max_players field of the last register or heartbeat-sized message of this type, 0 if none.
  uint8_t LastMaxPlayers(mo::MsgType type) {
    const auto found = Messages(type);
    if (found.empty() || found.back().bytes.size() < sizeof(mo::RegisterMsg)) {
      return 0;
    }
    mo::RegisterMsg msg;
    std::memcpy(&msg, found.back().bytes.data(), sizeof(msg));
    return msg.session.max_players;
  }

 private:
  bool SendToClient(const void* data, size_t len) {
    sockaddr_in target{};
    i32 target_len = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!have_client_) {
        return false;
      }
      target = client_addr_;
      target_len = client_addr_len_;
    }
    const i32 sent = sock_.SendTo(data, static_cast<i32>(len), 0,
                                  reinterpret_cast<const sockaddr*>(&target), target_len);
    return sent == static_cast<i32>(len);
  }

  void Loop() {
    uint8_t buf[2048];
    const rex::platform::SocketWait wait{sock_.GetHandle(), event_.get(),
                                         rex::platform::SocketReady::kRead};
    auto last_ping = std::chrono::steady_clock::now();
    while (run_.load()) {
      const rex::platform::WaitResult result =
          rex::platform::WaitSockets({&wait, 1}, false, std::chrono::milliseconds(50));
      if (!run_.load()) {
        break;
      }
      const auto now = std::chrono::steady_clock::now();
      const int every = ping_every_ms_.load();
      if (every > 0 && !muted_.load() && now - last_ping >= std::chrono::milliseconds(every)) {
        last_ping = now;
        SendPing(1);
      }
      if (result != rex::platform::WaitResult::kSuccess) {
        continue;
      }
      while (run_.load()) {
        sockaddr_in from{};
        i32 from_len = sizeof(from);
        const i32 n = sock_.RecvFrom(buf, static_cast<i32>(sizeof(buf)), 0,
                                     reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n < 0) {
          break;
        }
        HandlePacket(buf, n, from, from_len);
      }
    }
  }

  void HandlePacket(const uint8_t* buf, i32 n, const sockaddr_in& from, i32 from_len) {
    if (n < static_cast<i32>(sizeof(mo::MsgHeader))) {
      return;
    }
    mo::MsgHeader header;
    std::memcpy(&header, buf, sizeof(header));
    if (header.type == static_cast<uint8_t>(mo::MsgType::kPong)) {
      pongs_.fetch_add(1);
    }
    if (header.magic != mo::kMagic || header.version != mo::kProtocolVersion) {
      return;
    }
    uint64_t session_id = 0;
    if (n >= static_cast<i32>(sizeof(mo::RegisterMsg))) {
      mo::RegisterMsg msg;
      std::memcpy(&msg, buf, sizeof(msg));
      session_id = msg.session.session_id;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      client_addr_ = from;
      client_addr_len_ = from_len;
      have_client_ = true;
      received_.push_back({header.type, session_id, std::vector<uint8_t>(buf, buf + n)});
    }
    const auto type = static_cast<mo::MsgType>(header.type);
    if (answers_ && !muted_.load() && type == mo::MsgType::kRegister) {
      mo::RegisterMsg ack{};
      ack.hdr.magic = mo::kMagic;
      ack.hdr.version = mo::kProtocolVersion;
      ack.hdr.type = static_cast<uint8_t>(mo::MsgType::kRegisterAck);
      ack.session.session_id = session_id;
      ack.session.virtual_ip = virtual_ip_;
      sock_.SendTo(&ack, sizeof(ack), 0, reinterpret_cast<const sockaddr*>(&from), from_len);
    }
    if (answers_queries_ && type == mo::MsgType::kQuery) {
      std::vector<mo::SessionInfo> sessions;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        sessions = sessions_;
      }
      std::vector<uint8_t> packet(sizeof(mo::ListMsg) + sessions.size() * sizeof(mo::SessionInfo));
      mo::ListMsg list{};
      list.hdr.magic = mo::kMagic;
      list.hdr.version = mo::kProtocolVersion;
      list.hdr.type = static_cast<uint8_t>(mo::MsgType::kList);
      list.count = static_cast<uint16_t>(sessions.size());
      std::memcpy(packet.data(), &list, sizeof(list));
      if (!sessions.empty()) {
        std::memcpy(packet.data() + sizeof(list), sessions.data(),
                    sessions.size() * sizeof(mo::SessionInfo));
      }
      sock_.SendTo(packet.data(), static_cast<i32>(packet.size()), 0,
                   reinterpret_cast<const sockaddr*>(&from), from_len);
    }
  }

  rex::platform::Socket sock_;
  std::unique_ptr<rex::platform::Event> event_;
  uint16_t port_ = 0;
  uint32_t virtual_ip_;
  bool answers_;
  bool answers_queries_;
  std::vector<mo::SessionInfo> sessions_;
  std::atomic<bool> run_{true};
  std::thread thread_;
  std::mutex mutex_;
  std::vector<Received> received_;
  sockaddr_in client_addr_{};
  i32 client_addr_len_ = 0;
  bool have_client_ = false;
  std::atomic<size_t> pongs_{0};
  std::atomic<bool> muted_{false};
  std::atomic<int> ping_every_ms_{2000};
};

template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds limit = 2000ms) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < end) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(5ms);
  }
  return predicate();
}

// Winsock, the server setting and the client's threads, put back as they were at the end.
struct ClientScope {
  ClientScope() {
#if REX_PLATFORM_WIN32
    WSADATA data;
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
    server_before = GetOnlineSettings().server.Get();
  }
  ~ClientScope() {
    rex::xam::SetHostResolver(nullptr);
    OnlineClient::Get().OnSocketsShutdown();
    OnlineClient::Get().Shutdown();
    OnlineClient::Get().SetSessionProps({});
    (void)GetOnlineSettings().server.Set(server_before);
#if REX_PLATFORM_WIN32
    WSACleanup();
#endif
  }
  std::string server_before;
};

void PointAt(const FakeRelay& relay) {
  REQUIRE(GetOnlineSettings().server.Set(relay.Address()));
}

// A name lookup the tests control: "slow.invalid" takes 1.5 s and fails, a dotted quad is parsed.
std::atomic<int> g_lookups{0};
bool TestResolver(const char* host, uint32_t* out) {
  ++g_lookups;
  if (std::string(host) == "slow.invalid") {
    std::this_thread::sleep_for(1500ms);
    return false;
  }
  in_addr a{};
  if (inet_pton(AF_INET, host, &a) != 1) {
    return false;
  }
  *out = a.s_addr;
  return true;
}

struct TitleCapture {
  struct Message {
    uint8_t type;
    std::vector<uint8_t> body;
  };
  std::mutex mutex;
  std::vector<Message> messages;
};

void CaptureTitle(void* context, uint8_t type, const uint8_t* body, size_t len) {
  auto* capture = static_cast<TitleCapture*>(context);
  std::vector<uint8_t> bytes;
  if (len) {
    bytes.assign(body, body + len);
  }
  std::lock_guard<std::mutex> lock(capture->mutex);
  capture->messages.push_back({type, std::move(bytes)});
}

struct TitleHandlerScope {
  explicit TitleHandlerScope(TitleCapture* capture) {
    rex::xam::SetTitleMessageHandler(&CaptureTitle, capture);
  }
  ~TitleHandlerScope() { rex::xam::SetTitleMessageHandler(nullptr, nullptr); }
};

}  // namespace

REX_TEST_CASE("Online client: a change of server connects again while no socket is open",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay a(0x0A000001, true);
  FakeRelay b(0x0A000002, true);
  auto& client = OnlineClient::Get();

  PointAt(a);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));
  CHECK(client.virtual_ip() == 0x0A000001);
  const uint64_t first_session = client.session_id();

  PointAt(b);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return b.Count(mo::MsgType::kRegister) > 0; }));
  REQUIRE(WaitFor([&] { return client.server_online(); }));
  CHECK(client.virtual_ip() == 0x0A000002);
  // The old relay is told the client left, under the session it knew.
  REQUIRE(WaitFor([&] { return a.Count(mo::MsgType::kUnregister) == 1; }));
  CHECK(a.LastSession(mo::MsgType::kUnregister) == first_session);

  // Asking again with nothing changed does not connect again.
  const size_t registers = b.Count(mo::MsgType::kRegister);
  client.EnsureStarted();
  std::this_thread::sleep_for(150ms);
  CHECK(b.Count(mo::MsgType::kRegister) == registers);
  CHECK(a.Count(mo::MsgType::kUnregister) == 1);
}

REX_TEST_CASE("Online client: a change of server waits for the title's sockets to close",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay a(0x0A000001, true);
  FakeRelay b(0x0A000002, true);
  auto& client = OnlineClient::Get();

  PointAt(a);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));
  // A bound socket: the stored pointer is only compared, never written to here.
  client.OnBind(nullptr, 1001, true);
  const size_t a_registers = a.Count(mo::MsgType::kRegister);

  PointAt(b);
  client.EnsureStarted();
  client.EnsureStarted();
  std::this_thread::sleep_for(200ms);
  CHECK(b.Count(mo::MsgType::kRegister) == 0);
  CHECK(a.Count(mo::MsgType::kUnregister) == 0);
  CHECK(client.virtual_ip() == 0x0A000001);
  CHECK(a.Count(mo::MsgType::kRegister) >= a_registers);

  client.OnCloseSocket(nullptr);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return b.Count(mo::MsgType::kRegister) > 0; }));
  REQUIRE(WaitFor([&] { return client.virtual_ip() == 0x0A000002; }));
  CHECK(a.Count(mo::MsgType::kUnregister) == 1);
}

REX_TEST_CASE("Online client: a silent server is asked again only a second after a caller gave up",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay silent(0x0A000003, false);
  auto& client = OnlineClient::Get();

  PointAt(silent);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return silent.Count(mo::MsgType::kRegister) == 1; }));
  const uint32_t started_at = client.startup_time_ms();
  // What xam_net.cpp does when its wait for the first ack runs out.
  client.set_connection_checked(true);
  REQUIRE_FALSE(client.server_online());

  // A second guest thread asking right after gets the answer as it stands.
  client.EnsureStarted();
  std::this_thread::sleep_for(150ms);
  CHECK(silent.Count(mo::MsgType::kRegister) == 1);
  CHECK(client.startup_time_ms() == started_at);
  CHECK(client.connection_checked());

  // A second later the next ask connects again, to give the server a new chance.
  std::this_thread::sleep_for(1000ms);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return silent.Count(mo::MsgType::kRegister) == 2; }));
  CHECK(client.startup_time_ms() != started_at);
  CHECK_FALSE(client.connection_checked());
  // A server that never answered is not told the client left.
  CHECK(silent.Count(mo::MsgType::kUnregister) == 0);
}

REX_TEST_CASE("Online client: a ping is answered with a pong carrying the same token",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay relay(0x0A000004, true);
  auto& client = OnlineClient::Get();

  PointAt(relay);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));

  const uint64_t token = 0x1122334455667788ull;
  REQUIRE(relay.SendPing(token));
  REQUIRE(WaitFor([&] { return relay.Count(mo::MsgType::kPong) == 1; }));
  auto pongs = relay.Messages(mo::MsgType::kPong);
  REQUIRE(pongs.size() == 1);
  mo::PingMsg pong{};
  REQUIRE(pongs[0].bytes.size() == sizeof(pong));
  std::memcpy(&pong, pongs[0].bytes.data(), sizeof(pong));
  CHECK(pong.hdr.magic == mo::kMagic);
  CHECK(pong.hdr.version == mo::kProtocolVersion);
  CHECK(pong.hdr.type == static_cast<uint8_t>(mo::MsgType::kPong));
  CHECK(pong.token == token);
}

REX_TEST_CASE("Online client: malformed datagrams are ignored and the receive thread stays alive",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay relay(0x0A00000C, true, {}, false);
  auto& client = OnlineClient::Get();

  PointAt(relay);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));

  const uint8_t one_byte = 0;
  REQUIRE(relay.SendRaw(&one_byte, sizeof(one_byte)));

  mo::PingMsg wrong_magic{};
  wrong_magic.hdr.magic = mo::kMagic ^ 1;
  wrong_magic.hdr.version = mo::kProtocolVersion;
  wrong_magic.hdr.type = static_cast<uint8_t>(mo::MsgType::kPing);
  wrong_magic.token = 0x1234567812345678ull;
  REQUIRE(relay.SendRaw(&wrong_magic, sizeof(wrong_magic)));

  std::vector<uint8_t> bad_list(sizeof(mo::ListMsg) + sizeof(mo::SessionInfo), 0);
  mo::ListMsg list{};
  list.hdr.magic = mo::kMagic;
  list.hdr.version = mo::kProtocolVersion;
  list.hdr.type = static_cast<uint8_t>(mo::MsgType::kList);
  list.count = 3;
  std::memcpy(bad_list.data(), &list, sizeof(list));
  REQUIRE(relay.SendRaw(bad_list.data(), bad_list.size()));

  const std::vector<mo::SessionInfo> sessions = client.QuerySessions(300);
  CHECK(relay.Count(mo::MsgType::kQuery) >= 1);
  CHECK(sessions.empty());
  CHECK(relay.Pongs() == 0);

  const uint64_t token = 0xCAFEBABE12345678ull;
  REQUIRE(relay.SendPing(token));
  REQUIRE(WaitFor([&] { return relay.Count(mo::MsgType::kPong) == 1; }));
  CHECK(relay.Pongs() == 1);
  auto pongs = relay.Messages(mo::MsgType::kPong);
  REQUIRE(pongs.size() == 1);
  mo::PingMsg pong{};
  REQUIRE(pongs[0].bytes.size() == sizeof(pong));
  std::memcpy(&pong, pongs[0].bytes.data(), sizeof(pong));
  CHECK(pong.token == token);
}

REX_TEST_CASE("Online client: a heartbeat follows the register about five seconds later",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay relay(0x0A000005, true);
  auto& client = OnlineClient::Get();
  client.SetGamertag("Heartbeat");
  client.SetXuid(0x0102030405060708ull);

  const auto start = std::chrono::steady_clock::now();
  PointAt(relay);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return relay.Count(mo::MsgType::kRegister) == 1; }));
  const uint64_t session = client.session_id();
  CHECK(session != 0);
  REQUIRE(WaitFor([&] { return relay.Count(mo::MsgType::kHeartbeat) == 1; }, 8000ms));
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(elapsed >= 3s);
  CHECK(elapsed < 8s);

  auto heartbeats = relay.Messages(mo::MsgType::kHeartbeat);
  REQUIRE(heartbeats.size() == 1);
  REQUIRE(heartbeats[0].bytes.size() == sizeof(mo::RegisterMsg));
  mo::RegisterMsg message{};
  std::memcpy(&message, heartbeats[0].bytes.data(), sizeof(message));
  CHECK(message.hdr.magic == mo::kMagic);
  CHECK(message.hdr.version == mo::kProtocolVersion);
  CHECK(message.hdr.type == static_cast<uint8_t>(mo::MsgType::kHeartbeat));
  CHECK(message.session.session_id == session);
  CHECK(std::string(message.session.gamertag) == "Heartbeat");
  CHECK(message.session.xuid == 0x0102030405060708ull);
}

REX_TEST_CASE("Online client: a session list answer fills QuerySessions", "[xam][online]") {
  mo::SessionInfo first{};
  first.session_id = 0x1111222233334444ull;
  first.virtual_ip = 0x0A000101;
  first.host_ip = htonl(0x0A000001);
  first.host_port = 1000;
  first.gamemode = 3;
  first.map = 7;
  first.max_players = 8;
  first.cur_players = 2;
  first.is_host = 1;
  std::snprintf(first.name, sizeof(first.name), "Track Day");
  std::snprintf(first.gamertag, sizeof(first.gamertag), "HostOne");
  first.xuid = 0x2222333344445555ull;
  first.prop_count = 1;
  first.props[0].id = 0x1000000F;
  first.props[0].value = 8;

  mo::SessionInfo second{};
  second.session_id = 0x5555666677778888ull;
  second.virtual_ip = 0x0A000102;
  second.host_ip = htonl(0x0A000002);
  second.host_port = 1001;
  second.gamemode = 5;
  second.map = 9;
  second.max_players = 4;
  second.cur_players = 1;
  second.is_host = 1;
  std::snprintf(second.name, sizeof(second.name), "Cruise");
  std::snprintf(second.gamertag, sizeof(second.gamertag), "HostTwo");
  second.xuid = 0x6666777788889999ull;

  ClientScope scope;
  FakeRelay relay(0x0A000007, true, {first, second});
  auto& client = OnlineClient::Get();

  PointAt(relay);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));

  const std::vector<mo::SessionInfo> sessions = client.QuerySessions(2000);
  CHECK(relay.Count(mo::MsgType::kQuery) >= 1);
  REQUIRE(sessions.size() == 2);
  CHECK(std::memcmp(&sessions[0], &first, sizeof(first)) == 0);
  CHECK(std::memcmp(&sessions[1], &second, sizeof(second)) == 0);
}

REX_TEST_CASE("Online client: a relay send carries its destination, port and payload",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay relay(0x0A000008, true);
  auto& client = OnlineClient::Get();

  PointAt(relay);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));

  const uint8_t inner[] = {0x10, 0x20, 0x30, 0x40, 0x50};
  client.SendRelay(0x0A000010, 1001, inner, sizeof(inner));
  REQUIRE(WaitFor([&] { return relay.Count(mo::MsgType::kRelay) == 1; }));
  auto messages = relay.Messages(mo::MsgType::kRelay);
  REQUIRE(messages.size() == 1);
  mo::RelayMsg message{};
  REQUIRE(messages[0].bytes.size() == sizeof(message) + sizeof(inner));
  std::memcpy(&message, messages[0].bytes.data(), sizeof(message));
  CHECK(message.hdr.magic == mo::kMagic);
  CHECK(message.hdr.version == mo::kProtocolVersion);
  CHECK(message.hdr.type == static_cast<uint8_t>(mo::MsgType::kRelay));
  CHECK(message.addr == 0x0A000010);
  CHECK(message.src_port == 1001);
  CHECK(message.inner_len == sizeof(inner));
  CHECK(std::memcmp(messages[0].bytes.data() + sizeof(message), inner, sizeof(inner)) == 0);

  // A broadcast destination and a payload longer than the protocol carries.
  std::vector<uint8_t> large(mo::kMaxInner + 10, 0x7E);
  client.SendRelay(0, 1000, large.data(), static_cast<uint16_t>(large.size()));
  REQUIRE(WaitFor([&] { return relay.Count(mo::MsgType::kRelay) == 2; }));
  messages = relay.Messages(mo::MsgType::kRelay);
  REQUIRE(messages.size() == 2);
  std::memcpy(&message, messages[1].bytes.data(), sizeof(message));
  CHECK(message.addr == 0);
  CHECK(message.src_port == 1000);
  CHECK(message.inner_len == mo::kMaxInner);
  CHECK(messages[1].bytes.size() == sizeof(message) + mo::kMaxInner);
  CHECK(std::memcmp(messages[1].bytes.data() + sizeof(message), large.data(), mo::kMaxInner) == 0);
}

REX_TEST_CASE("Online client: SendTitleMessage sends types 50 to 59 with their body",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay relay(0x0A000009, true);
  auto& client = OnlineClient::Get();

  PointAt(relay);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));

  CHECK_FALSE(rex::xam::SendTitleMessage(49, "x", 1));
  CHECK_FALSE(rex::xam::SendTitleMessage(60, "x", 1));
  const std::vector<uint8_t> too_long(rex::xam::kTitleMessageMaxBody + 1, 0x41);
  CHECK_FALSE(rex::xam::SendTitleMessage(50, too_long.data(), too_long.size()));
  CHECK_FALSE(rex::xam::SendTitleMessage(50, nullptr, 1));

  for (uint8_t type = rex::xam::kTitleMessageFirst; type <= rex::xam::kTitleMessageLast; ++type) {
    const std::string body = "title-" + std::to_string(type);
    REQUIRE(rex::xam::SendTitleMessage(type, body.data(), body.size()));
    REQUIRE(WaitFor([&] { return relay.Count(type) == 1; }));
    auto messages = relay.Messages(type);
    REQUIRE(messages.size() == 1);
    REQUIRE(messages[0].bytes.size() == sizeof(mo::MsgHeader) + body.size());
    mo::MsgHeader header;
    std::memcpy(&header, messages[0].bytes.data(), sizeof(header));
    CHECK(header.magic == mo::kMagic);
    CHECK(header.version == mo::kProtocolVersion);
    CHECK(header.type == type);
    CHECK(std::memcmp(messages[0].bytes.data() + sizeof(header), body.data(), body.size()) == 0);
  }

  const std::vector<uint8_t> max_body(rex::xam::kTitleMessageMaxBody, 0x5A);
  REQUIRE(rex::xam::SendTitleMessage(50, max_body.data(), max_body.size()));
  REQUIRE(WaitFor([&] { return relay.Count(static_cast<uint8_t>(50)) == 2; }));
  auto messages = relay.Messages(static_cast<uint8_t>(50));
  REQUIRE(messages.size() == 2);
  CHECK(messages[1].bytes.size() == sizeof(mo::MsgHeader) + max_body.size());
  CHECK(std::memcmp(messages[1].bytes.data() + sizeof(mo::MsgHeader), max_body.data(),
                    max_body.size()) == 0);
}

REX_TEST_CASE("Online client: title messages 50 to 59 reach the title handler", "[xam][online]") {
  ClientScope scope;
  FakeRelay relay(0x0A00000A, true);
  TitleCapture capture;
  TitleHandlerScope handler(&capture);
  auto& client = OnlineClient::Get();

  PointAt(relay);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));

  for (uint8_t type = rex::xam::kTitleMessageFirst; type <= rex::xam::kTitleMessageLast; ++type) {
    const std::string body = "incoming-" + std::to_string(type);
    REQUIRE(relay.SendTitle(type, body.data(), body.size()));
  }
  REQUIRE(WaitFor([&] {
    std::lock_guard<std::mutex> lock(capture.mutex);
    return capture.messages.size() == 10;
  }));

  std::lock_guard<std::mutex> lock(capture.mutex);
  REQUIRE(capture.messages.size() == 10);
  for (uint8_t type = rex::xam::kTitleMessageFirst; type <= rex::xam::kTitleMessageLast; ++type) {
    const std::string expected = "incoming-" + std::to_string(type);
    const std::vector<uint8_t> expected_bytes(expected.begin(), expected.end());
    bool found = false;
    bool matched = false;
    for (const TitleCapture::Message& message : capture.messages) {
      if (message.type == type) {
        found = true;
        matched = message.body == expected_bytes;
        break;
      }
    }
    CHECK(found);
    CHECK(matched);
  }
}

REX_TEST_CASE("Online client: shutdown returns promptly while the receive thread waits",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay silent(0x0A00000B, false);
  auto& client = OnlineClient::Get();

  PointAt(silent);
  uint64_t previous_session = 0;
  for (int round = 1; round <= 3; ++round) {
    client.EnsureStarted();
    REQUIRE(WaitFor(
        [&] { return silent.Count(mo::MsgType::kRegister) == static_cast<size_t>(round); }));
    const uint64_t session = client.session_id();
    CHECK(session != 0);
    if (previous_session != 0) {
      CHECK(session != previous_session);
    }
    previous_session = session;
    std::this_thread::sleep_for(100ms);

    const auto start = std::chrono::steady_clock::now();
    client.Shutdown();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < 300ms);
  }
}

namespace {

mo::SessionInfo LastSession(FakeRelay& relay, mo::MsgType type, size_t minimum) {
  REQUIRE(WaitFor([&] { return relay.Count(type) >= minimum; },
                  type == mo::MsgType::kHeartbeat ? 8000ms : 2000ms));
  auto messages = relay.Messages(type);
  mo::RegisterMsg msg{};
  REQUIRE(messages.back().bytes.size() == sizeof(msg));
  std::memcpy(&msg, messages.back().bytes.data(), sizeof(msg));
  return msg.session;
}

std::vector<mo::SessionProp> TitleProps() {
  std::vector<mo::SessionProp> props;
  for (uint32_t i = 1; i <= 40; ++i) {
    props.push_back({i, i + 100});
  }
  return props;
}

void CheckTitleProps(const mo::SessionInfo& session, uint16_t count) {
  CHECK(session.prop_count == count);
  for (uint32_t i = 0; i < 38; ++i) {
    CHECK(session.props[i].id == i + 1);
    CHECK(session.props[i].value == i + 101);
  }
  for (uint32_t i = count; i < 40; ++i) {
    CHECK(session.props[i].id == 0);
  }
}

void Deliver(FakeRelay& relay) {
  mo::RelayMsg msg{};
  msg.hdr.magic = mo::kMagic;
  msg.hdr.version = mo::kProtocolVersion;
  msg.hdr.type = static_cast<uint8_t>(mo::MsgType::kRelayDeliver);
  msg.addr = 0x0A000002;
  msg.src_port = 1001;
  msg.inner_len = 1;
  uint8_t bytes[sizeof(msg) + 1]{};
  std::memcpy(bytes, &msg, sizeof(msg));
  REQUIRE(relay.SendRaw(bytes, sizeof(bytes)));
}

void CheckReservedIds(bool incremental) {
  ClientScope scope;
  FakeRelay relay(0x0A000001, true);
  PointAt(relay);
  auto& client = OnlineClient::Get();
  auto props = TitleProps();
  props.insert(props.begin() + 1, {{0x1C41524Du, 1}, {0x1C415256u, 999}});
  if (incremental) {
    client.SetSessionProps({});
    for (auto prop : props) {
      client.UpdateSessionProp(prop.id, prop.value);
    }
  } else {
    client.SetSessionProps(props);
  }
  client.RegisterHost(1, 2, 4, 1, "Host");
  CheckTitleProps(LastSession(relay, mo::MsgType::kRegister, 2), 38);
  CheckTitleProps(LastSession(relay, mo::MsgType::kHeartbeat, 1), 38);
}

}  // namespace

REX_TEST_CASE("Online client: bulk title properties skip reserved ids", "[xam][online][rooms]") {
  CheckReservedIds(false);
}

REX_TEST_CASE("Online client: incremental title properties skip reserved ids",
              "[xam][online][rooms]") {
  CheckReservedIds(true);
}

REX_TEST_CASE("Online client: leaving a room stops its announcement until the next enable",
              "[xam][online][rooms]") {
  ClientScope scope;
  FakeRelay relay(0x0A000002, true);
  PointAt(relay);
  auto& client = OnlineClient::Get();
  const auto listen = [&](uint32_t flags) { client.RegisterHost(0, 0, 4, 1, "Host", flags); };
  const auto reg = mo::MsgType::kRegister;
  listen(0x09);
  REQUIRE(LastSession(relay, reg, 2).is_host == 1);
  listen(0x10);
  CHECK(LastSession(relay, reg, 3).is_host == 0);
  listen(0x04);
  listen(0x08);
  listen(0x10);
  client.Reprobe();
  CHECK(LastSession(relay, reg, 4).is_host == 0);
  listen(0x01);
  CHECK(LastSession(relay, reg, 5).is_host == 1);
  listen(0x04);
  client.Reprobe();
  CHECK(LastSession(relay, reg, 6).is_host == 1);
  listen(0x02);
  CHECK(LastSession(relay, reg, 7).is_host == 0);
  listen(0x09);
  CHECK(LastSession(relay, reg, 8).is_host == 1);
  client.set_advertise_as_host(false);
  listen(0x09);
  client.Reprobe();
  CHECK(LastSession(relay, reg, 10).is_host == 0);
  CHECK(relay.Count(reg) == 10);
  CHECK(relay.Count(mo::MsgType::kUnregister) == 0);
}

REX_TEST_CASE("Online client: deleting an older session leaves the new room listed",
              "[xam][online][rooms]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    ClientScope scope;
    FakeRelay relay(0x0A000002, true);
    PointAt(relay);
    auto& client = OnlineClient::Get();
    rex::xam::apps::XGIApp app(rex::xam::CurrentTitle(),
                               rex::xam::CurrentXAM().GetAchievementManager());
    const auto reg = mo::MsgType::kRegister;
    client.RegisterHost(0, 0, 4, 1, "Old", 0x09);
    REQUIRE(LastSession(relay, reg, 2).is_host == 1);
    client.RegisterHost(0, 0, 4, 1, "Old", 0x10);
    REQUIRE(LastSession(relay, reg, 3).is_host == 0);
    client.RegisterHost(0, 0, 4, 1, "New", 0x09);
    REQUIRE(LastSession(relay, reg, 4).is_host == 1);
    const u32 args = c.Alloc(16);
    c.Store32(args, 0x303A7010);
    for (u32 offset = 4; offset < 16; offset += 4) c.Store32(args + offset, 0);
    CHECK(app.DispatchMessageSync(0x000B0011, args, 16) == rex::kernel::X_E_SUCCESS);
    client.Reprobe();
    CHECK(LastSession(relay, reg, 5).is_host == 1);
  });
}

REX_TEST_CASE("Online client: legacy host advertises and delivers", "[xam][online][rooms]") {
  rex::xam::SocketObject sock(rex::xam::kXAFInet, rex::xam::kXSockDgram, rex::xam::kXIPProtoUDP);
  ClientScope scope;
  FakeRelay relay(0x0A000001, true);
  PointAt(relay);
  auto& client = OnlineClient::Get();
  auto props = TitleProps();
  props.resize(38);
  client.SetSessionProps(props);
  client.RegisterHost(1, 2, 4, 1, "Host");
  auto session = LastSession(relay, mo::MsgType::kRegister, 2);
  CHECK(session.is_host == 1);
  CheckTitleProps(session, 38);
  client.OnBind(&sock, 1001, true);
  Deliver(relay);
  REQUIRE(WaitFor([&] { return sock.HasQueuedPackets(); }));
  session = LastSession(relay, mo::MsgType::kHeartbeat, 1);
  CHECK(session.is_host == 1);
  CheckTitleProps(session, 38);
}

REX_TEST_CASE("Online client: protected host follows the relay lease", "[xam][online][rooms]") {
  using Intent = rex::xam::RoomIntent;
  rex::xam::SocketObject sock(rex::xam::kXAFInet, rex::xam::kXSockDgram, rex::xam::kXIPProtoUDP);
  ClientScope scope;
  FakeRelay relay(0x0A000001, true);
  PointAt(relay);
  auto& client = OnlineClient::Get();
  rex::xam::SetOnlineVersion(17);
  rex::xam::SetRoomIntent(Intent::kProtectedPending);
  client.SetSessionProps(TitleProps());
  client.RegisterHost(1, 2, 4, 1, "Host");
  auto check = [](const mo::SessionInfo& session, uint32_t marker, int host) {
    CheckTitleProps(session, 40);
    CHECK(session.props[38].id == 0x1C415256u);
    CHECK(session.props[38].value == 17);
    CHECK(session.props[39].id == 0x1C41524Du);
    CHECK(session.props[39].value == marker);
    CHECK(session.is_host == host);
  };
  check(LastSession(relay, mo::MsgType::kRegister, 2), 3, 0);
  REQUIRE(rex::xam::GetRoomGateStatus().closed);
  client.OnBind(&sock, 1001, true);
  check(LastSession(relay, mo::MsgType::kRegister, 3), 3, 0);
  Deliver(relay);
  REQUIRE(WaitFor([&] { return rex::xam::GetRoomGateStatus().dropped == 1; }));
  CHECK_FALSE(sock.HasQueuedPackets());
  check(LastSession(relay, mo::MsgType::kHeartbeat, 1), 3, 0);

  rex::xam::SetRoomIntent(Intent::kProtectedActive);
  check(LastSession(relay, mo::MsgType::kRegister, 4), 5, 1);
  CHECK_FALSE(rex::xam::GetRoomGateStatus().closed);
  CHECK(rex::xam::GetRoomGateStatus().dropped == 0);
  Deliver(relay);
  REQUIRE(WaitFor([&] { return sock.HasQueuedPackets(); }));
  CHECK(rex::xam::GetRoomGateStatus().dropped == 0);
  check(LastSession(relay, mo::MsgType::kHeartbeat, 2), 5, 1);

  rex::xam::SetRoomIntent(Intent::kProtectedPending);
  check(LastSession(relay, mo::MsgType::kRegister, 5), 3, 0);
  Deliver(relay);
  REQUIRE(WaitFor([&] { return rex::xam::GetRoomGateStatus().dropped == 1; }));
  check(LastSession(relay, mo::MsgType::kHeartbeat, 3), 3, 0);
}

REX_TEST_CASE("Online client: short property lists and explicit clears", "[xam][online][rooms]") {
  using Intent = rex::xam::RoomIntent;
  ClientScope scope;
  FakeRelay relay(0x0A000001, true);
  PointAt(relay);
  auto& client = OnlineClient::Get();
  rex::xam::SetOnlineVersion(0);
  rex::xam::SetRoomIntent(Intent::kOpen);
  client.SetSessionProps({{7, 8}});
  client.RegisterHost(1, 2, 4, 1, "Host");
  auto session = LastSession(relay, mo::MsgType::kRegister, 2);
  CHECK(session.is_host == 1);
  CHECK(session.prop_count == 3);
  CHECK(session.props[0].id == 7);
  CHECK(session.props[1].id == 0x1C415256u);
  CHECK(session.props[1].value == 0);
  CHECK(session.props[2].id == 0x1C41524Du);
  CHECK(session.props[2].value == 1);
  rex::xam::SetOnlineVersion(std::nullopt);
  rex::xam::SetRoomIntent(Intent::kProtectedPending);
  session = LastSession(relay, mo::MsgType::kRegister, 3);
  CHECK(session.prop_count == 2);
  CHECK(session.props[1].id == 0x1C41524Du);
  CHECK(session.props[2].id == 0);
  CHECK(session.is_host == 0);
  rex::xam::SetRoomIntent(Intent::kClear);
  session = LastSession(relay, mo::MsgType::kRegister, 4);
  CHECK(session.prop_count == 1);
  CHECK(session.props[1].id == 0);
  CHECK(session.is_host == 1);
}

REX_TEST_CASE("Online client: room state survives reconnect until shutdown",
              "[xam][online][rooms]") {
  ClientScope scope;
  FakeRelay a(0x0A000001, true);
  FakeRelay b(0x0A000002, true);
  auto& client = OnlineClient::Get();
  PointAt(a);
  client.SetSessionProps({});
  rex::xam::SetOnlineVersion(7);
  rex::xam::SetRoomIntent(rex::xam::RoomIntent::kProtectedPending);
  client.EnsureStarted();
  auto session = LastSession(a, mo::MsgType::kRegister, 1);
  CHECK(session.prop_count == 2);
  CHECK(session.props[0].value == 7);
  CHECK(session.props[1].value == 3);
  PointAt(b);
  client.RegisterHost(1, 2, 4, 1, "Host");
  session = LastSession(b, mo::MsgType::kRegister, 2);
  CHECK(session.is_host == 0);
  CHECK(session.prop_count == 2);
  CHECK(session.props[0].value == 7);
  CHECK(session.props[1].value == 3);
  client.Shutdown();
  CHECK_FALSE(rex::xam::GetRoomGateStatus().closed);
  client.RegisterHost(1, 2, 4, 1, "Host");
  session = LastSession(b, mo::MsgType::kRegister, 4);
  CHECK(session.prop_count == 0);
  CHECK(session.is_host == 1);
}

REX_TEST_CASE("Online client: unknown room intent withdraws the host", "[xam][online][rooms]") {
  ClientScope scope;
  FakeRelay relay(0x0A000001, true);
  PointAt(relay);
  auto& client = OnlineClient::Get();
  client.SetSessionProps({});
  client.RegisterHost(1, 2, 4, 1, "Host");
  CHECK(LastSession(relay, mo::MsgType::kRegister, 2).is_host == 1);
  rex::xam::SetRoomIntent(static_cast<rex::xam::RoomIntent>(2));
  CHECK(rex::xam::GetRoomGateStatus().closed);
  auto session = LastSession(relay, mo::MsgType::kRegister, 3);
  CHECK(session.is_host == 0);
  REQUIRE(session.prop_count == 1);
  CHECK(session.props[0].id == mo::kRoomMarkerPropId);
  CHECK(session.props[0].value == 3);
}

REX_TEST_CASE("Online client: pending blocks fallback delivery and resets drops on repeat",
              "[xam][online][rooms]") {
  rex::xam::SocketObject sock(rex::xam::kXAFInet, rex::xam::kXSockDgram, rex::xam::kXIPProtoUDP);
  ClientScope scope;
  FakeRelay relay(0x0A000001, true);
  PointAt(relay);
  auto& client = OnlineClient::Get();
  rex::xam::SetRoomIntent(rex::xam::RoomIntent::kProtectedPending);
  client.OnBind(&sock, 2000, true);
  REQUIRE(WaitFor([&] { return client.server_online(); }));
  Deliver(relay);  // Port 1001 has no match, so delivery would use the fallback socket.
  REQUIRE(WaitFor([] { return rex::xam::GetRoomGateStatus().dropped == 1; }));
  CHECK_FALSE(sock.HasQueuedPackets());
  rex::xam::SetRoomIntent(rex::xam::RoomIntent::kProtectedPending);
  auto status = rex::xam::GetRoomGateStatus();
  CHECK(status.closed);
  CHECK(status.dropped == 0);
  rex::xam::SetRoomIntent(rex::xam::RoomIntent::kOpen);
  Deliver(relay);
  REQUIRE(WaitFor([&] { return sock.HasQueuedPackets(); }));
  CHECK(rex::xam::GetRoomGateStatus().dropped == 0);
}

REX_TEST_CASE("Online client: pending allows room title messages", "[xam][online][rooms]") {
  ClientScope scope;
  FakeRelay relay(0x0A000001, true);
  TitleCapture capture;
  TitleHandlerScope handler(&capture);
  PointAt(relay);
  rex::xam::SetRoomIntent(rex::xam::RoomIntent::kProtectedPending);
  auto& client = OnlineClient::Get();
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));
  REQUIRE(relay.SendTitle(58, "x", 1));
  REQUIRE(WaitFor([&] {
    std::lock_guard<std::mutex> lock(capture.mutex);
    return !capture.messages.empty();
  }));
  std::lock_guard<std::mutex> lock(capture.mutex);
  CHECK(capture.messages.front().type == 58);
  CHECK(capture.messages.front().body == std::vector<uint8_t>{'x'});
}

REX_TEST_CASE("Online client: MaxPlayers up to 31 is advertised as it is, 32 is refused",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay relay(0x0A000001, true);
  auto& client = OnlineClient::Get();
  PointAt(relay);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));

  client.UpdateSessionProp(0x1000000F, 31);
  client.RegisterHost(0, 0, 4, 1, "host");
  REQUIRE(WaitFor([&] { return relay.LastMaxPlayers(mo::MsgType::kRegister) == 31; }));

  // Past what the engine allows the placeholder stays, not the 32 the property asked for.
  client.UpdateSessionProp(0x1000000F, 32);
  client.RegisterHost(0, 0, 4, 1, "host");
  REQUIRE(WaitFor([&] { return relay.LastMaxPlayers(mo::MsgType::kRegister) == 4; }));
  client.SetSessionProps({});
}

REX_TEST_CASE("Online client: a quiet relay is asked again with the same session and virtual ip",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay relay(0x0A000001, true);
  auto& client = OnlineClient::Get();
  PointAt(relay);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));
  const uint64_t session = client.session_id();
  REQUIRE(relay.Count(mo::MsgType::kRegister) == 1);

  // A relay that keeps pinging is not asked again.
  std::this_thread::sleep_for(2600ms);
  CHECK(relay.Count(mo::MsgType::kRegister) == 1);
  CHECK(relay.Pongs() >= 1);

  // It goes quiet (restart, a new NAT port, a sleep): a register follows without waiting for the
  // 5 s heartbeat, and then more of them only slowly.
  relay.Mute(true);
  REQUIRE(WaitFor([&] { return relay.Count(mo::MsgType::kRegister) >= 2; }, 5500ms));
  CHECK(relay.LastSession(mo::MsgType::kRegister) == session);
  std::this_thread::sleep_for(3000ms);
  CHECK(relay.Count(mo::MsgType::kRegister) <= 5);

  // It comes back: the client keeps its identity and the asking stops.
  relay.Mute(false);
  const size_t pongs = relay.Pongs();
  REQUIRE(WaitFor([&] { return relay.Pongs() > pongs; }, 4000ms));
  CHECK(client.virtual_ip() == 0x0A000001);
  CHECK(client.session_id() == session);
  CHECK(client.server_online());
  std::this_thread::sleep_for(200ms);
  const size_t registers = relay.Count(mo::MsgType::kRegister);
  std::this_thread::sleep_for(1500ms);
  CHECK(relay.Count(mo::MsgType::kRegister) == registers);
}

REX_TEST_CASE("Online client: a slow lookup blocks no send and a failed one does not go to loopback",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay a(0x0A000001, true);
  FakeRelay b(0x0A000002, true);  // what a loopback fall back would reach
  auto& client = OnlineClient::Get();
  PointAt(a);
  client.EnsureStarted();
  REQUIRE(WaitFor([&] { return client.server_online(); }));

  rex::xam::SetHostResolver(TestResolver);
  g_lookups = 0;
  REQUIRE(GetOnlineSettings().server.Set("slow.invalid:" + b.Address().substr(10)));
  std::thread asker([&] { client.EnsureStarted(); });
  WaitFor([&] { return g_lookups.load() == 1; }, 1000ms);
  std::this_thread::sleep_for(100ms);  // the lookup is now under way

  const uint8_t data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const auto start = std::chrono::steady_clock::now();
  client.SendRelay(0, 1000, data, sizeof(data));
  (void)client.virtual_ip();
  const auto took = std::chrono::steady_clock::now() - start;
  CHECK(took < 300ms);
  asker.join();

  // The lookup failed: the client stays with the server it had, nothing reached the other one.
  CHECK(b.Count(mo::MsgType::kRegister) == 0);
  CHECK(a.Count(mo::MsgType::kUnregister) == 0);
  CHECK(client.virtual_ip() == 0x0A000001);
  CHECK(client.server_online());

  // And asking again at once does not look up again.
  client.EnsureStarted();
  CHECK(g_lookups.load() == 1);
}

REX_TEST_CASE("Online client: a server name that does not resolve is not replaced by loopback",
              "[xam][online]") {
  ClientScope scope;
  FakeRelay b(0x0A000002, true);
  auto& client = OnlineClient::Get();
  rex::xam::SetHostResolver(TestResolver);
  g_lookups = 0;
  REQUIRE(GetOnlineSettings().server.Set("slow.invalid:" + b.Address().substr(10)));
  client.EnsureStarted();
  std::this_thread::sleep_for(200ms);
  CHECK(g_lookups.load() == 1);
  CHECK(b.Count(mo::MsgType::kRegister) == 0);
  CHECK(b.Count(mo::MsgType::kQuery) == 0);
}
