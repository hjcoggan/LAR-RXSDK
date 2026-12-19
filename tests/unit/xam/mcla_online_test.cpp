/**
 * @file        tests/unit/xam/mcla_online_test.cpp
 * @brief       The online client changes server without a restart of the title
 *
 * A stand-in relay on a loopback UDP port answers kRegister with kRegisterAck, as the real relay
 * does, and records what it receives. The tests point mcla_online.server at it and check when
 * OnlineClient::EnsureStarted connects again: after a change of server while the title has no
 * socket open, not while it has one, and for a server that never answered only once a second has
 * passed since a caller gave up on it.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/platform.h>

#if REX_PLATFORM_WIN32

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>

#include "rex_test.h"

#include "xam/mcla_online.h"
#include "xam/mcla_online_protocol.h"

using rex::xam::GetOnlineSettings;
using rex::xam::OnlineClient;
namespace mo = rex::xam::mclaonline;

namespace {

using namespace std::chrono_literals;

struct Received {
  mo::MsgType type;
  uint64_t session_id;
};

// A relay on 127.0.0.1 that acks every register with its own virtual ip, or stays silent.
class FakeRelay {
 public:
  FakeRelay(uint32_t virtual_ip, bool answers) : virtual_ip_(virtual_ip), answers_(answers) {
    sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(sock_ != INVALID_SOCKET);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    int len = sizeof(addr);
    REQUIRE(getsockname(sock_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    port_ = ntohs(addr.sin_port);
    DWORD timeout_ms = 50;
    setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
               sizeof(timeout_ms));
    thread_ = std::thread([this] { Loop(); });
  }

  ~FakeRelay() {
    run_ = false;
    thread_.join();
    closesocket(sock_);
  }

  std::string Address() const { return "127.0.0.1:" + std::to_string(port_); }

  size_t Count(mo::MsgType type) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = 0;
    for (const Received& r : received_) {
      n += r.type == type;
    }
    return n;
  }

  // The session id of the last message of this type, 0 if none came.
  uint64_t LastSession(mo::MsgType type) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = received_.rbegin(); it != received_.rend(); ++it) {
      if (it->type == type) {
        return it->session_id;
      }
    }
    return 0;
  }

 private:
  void Loop() {
    uint8_t buf[2048];
    while (run_) {
      sockaddr_in from{};
      int from_len = sizeof(from);
      const int n = recvfrom(sock_, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                             reinterpret_cast<sockaddr*>(&from), &from_len);
      if (n < static_cast<int>(sizeof(mo::MsgHeader))) {
        continue;
      }
      mo::MsgHeader header;
      std::memcpy(&header, buf, sizeof(header));
      if (header.magic != mo::kMagic || header.version != mo::kProtocolVersion) {
        continue;
      }
      const auto type = static_cast<mo::MsgType>(header.type);
      uint64_t session_id = 0;
      if (n >= static_cast<int>(sizeof(mo::RegisterMsg))) {
        mo::RegisterMsg msg;
        std::memcpy(&msg, buf, sizeof(msg));
        session_id = msg.session.session_id;
      }
      {
        std::lock_guard<std::mutex> lock(mutex_);
        received_.push_back({type, session_id});
      }
      if (answers_ && type == mo::MsgType::kRegister) {
        mo::RegisterMsg ack{};
        ack.hdr.magic = mo::kMagic;
        ack.hdr.version = mo::kProtocolVersion;
        ack.hdr.type = static_cast<uint8_t>(mo::MsgType::kRegisterAck);
        ack.session.session_id = session_id;
        ack.session.virtual_ip = virtual_ip_;
        sendto(sock_, reinterpret_cast<const char*>(&ack), sizeof(ack), 0,
               reinterpret_cast<sockaddr*>(&from), from_len);
      }
    }
  }

  SOCKET sock_ = INVALID_SOCKET;
  uint16_t port_ = 0;
  uint32_t virtual_ip_;
  bool answers_;
  std::atomic<bool> run_{true};
  std::thread thread_;
  std::mutex mutex_;
  std::vector<Received> received_;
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
    WSADATA data;
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &data) == 0);
    server_before = GetOnlineSettings().server.Get();
  }
  ~ClientScope() {
    OnlineClient::Get().OnSocketsShutdown();
    OnlineClient::Get().Shutdown();
    (void)GetOnlineSettings().server.Set(server_before);
    WSACleanup();
  }
  std::string server_before;
};

void PointAt(const FakeRelay& relay) {
  REQUIRE(GetOnlineSettings().server.Set(relay.Address()));
}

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

#endif  // REX_PLATFORM_WIN32
