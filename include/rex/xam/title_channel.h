// Messages of the title's own over the online relay (the MCLA client in
// src/xam/mcla_online.cpp). The SDK only carries them: message types
// kTitleMessageFirst..kTitleMessageLast of the relay protocol go out on the
// client's control socket, and the ones the relay sends back are handed to the
// title. What is in them is between the title and its relay.
#pragma once

#include <cstddef>
#include <cstdint>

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
// answered it (offline, or a platform without online play). Any thread.
REX_XAM_API bool SendTitleMessage(uint8_t type, const void* body, size_t len);

}  // namespace rex::xam
