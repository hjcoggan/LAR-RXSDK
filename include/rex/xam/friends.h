// Friends of the title's own (the MCLA online client). The SDK has no friends
// service: a title that has one registers it here, and the XAM calls a game
// makes for friends are answered from it (XFriendsCreateEnumerator,
// XamUserAreUsersFriends, XamShowFriendsUI, an accepted game invite).
#pragma once

#include <cstddef>
#include <cstdint>

#include <rex/platform.h>

namespace rex::xam {

// XONLINE_FRIENDSTATE_FLAG_* a title sets on a friend.
constexpr uint32_t kFriendOnline = 0x00000001;
constexpr uint32_t kFriendPlaying = 0x00000002;
constexpr uint32_t kFriendJoinable = 0x00000010;
constexpr uint32_t kFriendSentRequest = 0x40000000;
constexpr uint32_t kFriendReceivedRequest = 0x80000000;

struct Friend {
  uint64_t xuid = 0;
  char gamertag[16] = {};
  // kFriend*. A joinable friend is matched by gamertag with the sessions the
  // relay lists; with none of its own it is reported as not joinable.
  uint32_t state = 0;
};

// The box XamShowFriendsUI puts up: what the title has to say and ask.
struct FriendsPrompt {
  static constexpr size_t kButtons = 3;
  char body[768] = {};
  char buttons[kButtons][48] = {};  // empty ones are left out
};

// Called on the thread the game makes the XAM call on; answer from a copy the
// title keeps, without blocking on the network.
struct FriendsHandlers {
  void* context = nullptr;
  // Writes up to `max` friends, returns how many.
  size_t (*list)(void* context, Friend* out, size_t max) = nullptr;
  void (*prompt)(void* context, FriendsPrompt& out) = nullptr;
  // `button` of the last prompt was picked.
  void (*choose)(void* context, size_t button) = nullptr;
};

// nullptr removes them. When this returns, the handlers set before are no
// longer running and will not be called again.
REX_XAM_API void SetFriendsHandlers(const FriendsHandlers* handlers);

// The player accepted an invite to the session hosted at `host_vip`: the game
// is told the way the dashboard tells it, and asks for the session.
REX_XAM_API void AcceptGameInvite(uint64_t inviter_xuid, uint32_t host_vip);

}  // namespace rex::xam
