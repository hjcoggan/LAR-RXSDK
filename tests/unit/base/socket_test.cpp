/**
 * @file        tests/unit/base/socket_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>
#include <thread>
#include <utility>

#include <rex/platform/socket.h>

#if REX_PLATFORM_WIN32
#include <WinSock2.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace {

using rex::platform::Socket;
using rex::platform::SocketHandle;

struct Winsock {
#if REX_PLATFORM_WIN32
  Winsock() {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
  }
  ~Winsock() { WSACleanup(); }
#endif
};

bool IsOpen(SocketHandle handle) {
  int type = 0;
#if REX_PLATFORM_WIN32
  int length = sizeof(type);
  return getsockopt(static_cast<SOCKET>(handle), SOL_SOCKET, SO_TYPE,
                    reinterpret_cast<char*>(&type), &length) == 0;
#else
  socklen_t length = sizeof(type);
  return getsockopt(static_cast<int>(handle), SOL_SOCKET, SO_TYPE, &type, &length) == 0;
#endif
}

std::pair<Socket, Socket> MakeLoopbackTcpPair() {
  Socket listener = Socket::Create(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  REQUIRE(listener.IsValid());
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(listener.Bind(reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  REQUIRE(listener.Listen(1) == 0);
  i32 address_len = sizeof(address);
  REQUIRE(listener.GetLocalName(reinterpret_cast<sockaddr*>(&address), &address_len) == 0);

  Socket client = Socket::Create(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  REQUIRE(client.IsValid());
  REQUIRE(client.Connect(reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  sockaddr_in peer{};
  i32 peer_len = sizeof(peer);
  Socket accepted = listener.Accept(reinterpret_cast<sockaddr*>(&peer), &peer_len);
  REQUIRE(accepted.IsValid());
  return {std::move(client), std::move(accepted)};
}

void CheckSendToClosedPeerFails(Socket& sender) {
  const char byte = 'x';
  i32 sent = 0;
  u32 error = 0;
  for (int attempt = 0; attempt < 100 && sent >= 0; ++attempt) {
    sent = sender.Send(&byte, 1, 0);
    if (sent < 0) {
      error = rex::platform::GetSocketError();
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(sent == -1);
  CHECK(error != 0);
}

}  // namespace

REX_TEST_CASE("A moved-from Socket does not close the native socket", "[base][socket]") {
  [[maybe_unused]] Winsock winsock;
  Socket target;
  SocketHandle handle = rex::platform::kInvalidSocket;
  {
    Socket source = Socket::Create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(source.IsValid());
    handle = source.GetHandle();
    target = std::move(source);
  }
  CHECK(target.IsValid());
  CHECK(target.GetHandle() == handle);
  CHECK(IsOpen(handle));
}

REX_TEST_CASE("A default Socket holds no native socket", "[base][socket]") {
  CHECK_FALSE(Socket{}.IsValid());
}

REX_TEST_CASE("Destroying a Socket closes the native socket", "[base][socket]") {
  [[maybe_unused]] Winsock winsock;
  SocketHandle handle = rex::platform::kInvalidSocket;
  {
    Socket socket = Socket::Create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(socket.IsValid());
    handle = socket.GetHandle();
    REQUIRE(IsOpen(handle));
  }
  CHECK_FALSE(IsOpen(handle));
}

REX_TEST_CASE("A TCP send to a closed peer returns an error without a signal", "[base][socket]") {
  [[maybe_unused]] Winsock winsock;
  {
    auto [client, accepted] = MakeLoopbackTcpPair();
    accepted = Socket{};
    CheckSendToClosedPeerFails(client);
  }
  {
    auto [client, accepted] = MakeLoopbackTcpPair();
    client = Socket{};
    CheckSendToClosedPeerFails(accepted);
  }
}

REX_TEST_CASE("A peer that resets before accept leaves an invalid socket or a send error",
              "[base][socket]") {
  [[maybe_unused]] Winsock winsock;
  Socket listener = Socket::Create(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  REQUIRE(listener.IsValid());
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(listener.Bind(reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  REQUIRE(listener.Listen(1) == 0);
  i32 address_len = sizeof(address);
  REQUIRE(listener.GetLocalName(reinterpret_cast<sockaddr*>(&address), &address_len) == 0);

  Socket client = Socket::Create(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  REQUIRE(client.IsValid());
#if REX_PLATFORM_WIN32
  LINGER reset{};
#else
  struct linger reset{};
#endif
  reset.l_onoff = 1;
  reset.l_linger = 0;
  REQUIRE(client.SetOption(SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0);
  REQUIRE(client.Connect(reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  client = Socket{};

  sockaddr_in peer{};
  i32 peer_len = sizeof(peer);
  Socket accepted = listener.Accept(reinterpret_cast<sockaddr*>(&peer), &peer_len);
  if (!accepted.IsValid()) {
    // macOS may refuse SO_NOSIGPIPE on a socket whose peer has already reset it.
    const u32 error = rex::platform::GetSocketError();
    CAPTURE(error);
    CHECK(error != 0);
    SUCCEED("accept returned an invalid socket with an error");
    return;
  }
  CheckSendToClosedPeerFails(accepted);
  SUCCEED("accept returned a valid socket whose send fails");
}
