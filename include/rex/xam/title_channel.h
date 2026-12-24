// Messages of the title's own over the online relay (the MCLA client in
// src/xam/mcla_online.cpp). The SDK only carries them: message types
// kTitleMessageFirst..kTitleMessageLast of the relay protocol go out on the
// client's control socket, and the ones the relay sends back are handed to the
// title. What is in them is between the title and its relay.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include <rex/platform.h>

namespace rex::xam {

constexpr uint8_t kTitleMessageFirst = 50;
constexpr uint8_t kTitleMessageLast = 59;
constexpr size_t kTitleMessageMaxBody = 1024;

// Called on the client's receive thread with the body that follows the protocol
// header. It must only store what it needs and return.
using TitleMessageHandler = void (*)(void* context, uint8_t type, const uint8_t* body, size_t len);

// One handler; nullptr removes it. When this returns, the handler set before is
// no longer running and will not be called again.
REX_XAM_API void SetTitleMessageHandler(TitleMessageHandler handler, void* context);

// False when the type or size is out of range, or the client has no relay that
// answered it (offline, or the server never answered). Any thread.
REX_XAM_API bool SendTitleMessage(uint8_t type, const void* body, size_t len);

// Match EncodeRoomMarker in rooms_protocol.h: capability in bit 0,
// intent in bits 1 and 2. Map the game's 0/1/2 intents by name. Casting
// pending (1) to this enum selects kOpen and opens the gate.
// kClear omits the property. Unknown values are treated as pending.
enum class RoomIntent : uint32_t {
  kClear = 0,
  kOpen = 1,
  kProtectedPending = 3,
  kProtectedActive = 5,
};

struct RoomGateStatus {
  bool closed;
  uint64_t dropped;
};

// Both settings survive reconnects. Shutdown clears them. Pass nullopt
// to omit the version. Each intent call resets the delivery counter.
REX_XAM_API void SetOnlineVersion(std::optional<uint32_t> version);
REX_XAM_API void SetRoomIntent(RoomIntent intent);
REX_XAM_API RoomGateStatus GetRoomGateStatus();

// Resolves the server's name to an IPv4 address in network byte order; false when
// it cannot, and the client asks again later. The default is getaddrinfo. The
// client calls it on whichever thread made it connect, so a title that must not
// wait for a lookup sets its own. nullptr restores the default.
using HostResolver = bool (*)(const char* host, uint32_t* ipv4_network_order);
REX_XAM_API void SetHostResolver(HostResolver resolver);

}  // namespace rex::xam
