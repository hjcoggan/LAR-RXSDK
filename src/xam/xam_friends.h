// The SDK's side of rex/xam/friends.h, for the XAM calls that answer from it.
#pragma once

#include <optional>
#include <vector>

#include <rex/xam/friends.h>
#include <rex/memory.h>

namespace rex::xam {

bool HasFriendsHandlers();

// XSESSION_INFO as a relay session fills it: 60 bytes at `out`.
void WriteSessionInfo(u8* out, uint64_t session_id, uint32_t virtual_ip, uint16_t host_port);

// CXLiveFriends::Enumerate and XInviteGetAcceptedInfo. `args` is the guest
// argument block of the XMsg call: 16 byte entries, a guest pointer at +12.
uint32_t CreateFriendsEnumerator(const rex::memory::GuestMembase& membase, uint32_t args);
uint32_t ReadAcceptedInvite(const rex::memory::GuestMembase& membase, uint32_t args);
bool AllFriends(const uint64_t* guest_xuids, uint32_t count);
std::vector<Friend> FriendList(size_t max);
// False when there are no handlers.
bool FriendPrompt(FriendsPrompt& out);
void ChooseFriendPrompt(size_t button);

struct AcceptedInvite {
  uint64_t inviter_xuid = 0;
  uint32_t host_vip = 0;
};
std::optional<AcceptedInvite> TakenGameInvite();

}  // namespace rex::xam
