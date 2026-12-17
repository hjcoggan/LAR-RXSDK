// Friends of the title's own: rex/xam/friends.h.

#include <algorithm>
#include <cstring>
#include <mutex>

#include <rex/kernel/object/module_object.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/memory/endian.h>
#include <rex/xam/user_profile.h>
#include "xam/categories.h"
#include "xam/enumerator_object.h"
#include "xam/mcla_online.h"
#include "xam/xam_friends.h"
#include "xam/xam_state.h"

namespace rex {
namespace xam {

namespace {

// XN_LIVE_INVITE_ACCEPTED; its parameter is the user index.
constexpr uint32_t kNotificationInviteAccepted = 0x02000002;

std::mutex g_mutex;
FriendsHandlers g_handlers;
std::optional<AcceptedInvite> g_invite;

// The guest layouts.
constexpr u32 kFriendSize = 196;        // XONLINE_FRIEND
constexpr u32 kInviteInfoSize = 88;     // XINVITE_INFO
constexpr u32 kMaxFriends = 100;
constexpr u32 kXErrorFail = 0x80004005;
constexpr u32 kXErrorInvalidArg = 0x80070057;

u32 CurrentTitleId() {
  auto module = CurrentTitle().objects.Get<kernel::ILoadedModule>(
      CurrentTitle().modules.GetExecutable().value_or(0));
  return module ? module->GetTitleID() : 0;
}

u32 ArgPointer(const rex::memory::GuestMembase& membase, u32 args, u32 index) {
  return memory::load_and_swap<u32>(membase.TranslateVirtual(args + index * 16 + 12));
}

// The hosted session of the relay's list that `match` picks.
template <typename Match>
std::optional<mclaonline::SessionInfo> FindSession(
    const std::vector<mclaonline::SessionInfo>& sessions, Match match) {
  for (const auto& s : sessions) {
    if (s.is_host && match(s)) {
      return s;
    }
  }
  return std::nullopt;
}

std::vector<mclaonline::SessionInfo> RelaySessions() {
  if (!OnlineClient::Enabled()) {
    return {};
  }
  return OnlineClient::Get().QuerySessions(300);
}

void WriteFriend(u8* out, const Friend& f, const std::vector<mclaonline::SessionInfo>& sessions,
                 u32 title_id) {
  std::memset(out, 0, kFriendSize);
  memory::store_and_swap<u64>(out + 0, f.xuid);
  std::memcpy(out + 8, f.gamertag, sizeof(f.gamertag) - 1);
  u32 state = f.state;
  if (state & kFriendOnline) {
    memory::store_and_swap<u32>(out + 36, title_id);
  }
  const auto session = FindSession(sessions, [&f](const mclaonline::SessionInfo& s) {
    return std::strncmp(s.gamertag, f.gamertag, sizeof(s.gamertag)) == 0;
  });
  if (session) {
    const u64 session_id = session->session_id;
    memory::store_and_swap<u64>(out + 28, session_id);
  } else {
    state &= ~kFriendJoinable;
  }
  memory::store_and_swap<u32>(out + 24, state);
}

}  // namespace

void SetFriendsHandlers(const FriendsHandlers* handlers) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_handlers = handlers ? *handlers : FriendsHandlers{};
}

bool HasFriendsHandlers() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_handlers.list != nullptr;
}

std::vector<Friend> FriendList(size_t max) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_handlers.list || !max) {
    return {};
  }
  std::vector<Friend> out(max);
  out.resize(std::min(max, g_handlers.list(g_handlers.context, out.data(), max)));
  return out;
}

bool FriendPrompt(FriendsPrompt& out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_handlers.prompt) {
    return false;
  }
  g_handlers.prompt(g_handlers.context, out);
  return true;
}

void ChooseFriendPrompt(size_t button) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_handlers.choose) {
    g_handlers.choose(g_handlers.context, button);
  }
}

void AcceptGameInvite(uint64_t inviter_xuid, uint32_t host_vip) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_invite = AcceptedInvite{inviter_xuid, host_vip};
  }
  REXXAM_INFO("game invite accepted: host {:08X}", host_vip);
  CurrentTitle().notifier.BroadcastNotification(kNotificationInviteAccepted, 0);
}

void WriteSessionInfo(u8* out, uint64_t session_id, uint32_t virtual_ip, uint16_t host_port) {
  memory::store_and_swap<u64>(out + 0, session_id);
  // XNADDR: ina, inaOnline, wPortOnline, abEnet, abOnline.
  memory::store_and_swap<u32>(out + 8, virtual_ip);
  memory::store_and_swap<u32>(out + 12, virtual_ip);
  memory::store_and_swap<u16>(out + 16, host_port);
  const u8 mac[6] = {0xCC, 0xCC, 0xCC, 0xCC, static_cast<u8>((virtual_ip >> 8) & 0xFF),
                     static_cast<u8>(virtual_ip & 0xFF)};
  std::memcpy(out + 18, mac, 6);
  std::memset(out + 24, 0, 20);
  // keyExchangeKey
  const u8 key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  std::memcpy(out + 44, key, 16);
}

uint32_t CreateFriendsEnumerator(const rex::memory::GuestMembase& membase, uint32_t args) {
  // userIndex, startIndex, count, pcbBuffer, phEnum
  const u32 user_index = memory::load_and_swap<u32>(
      membase.TranslateVirtual(ArgPointer(membase, args, 0)));
  const u32 start = memory::load_and_swap<u32>(
      membase.TranslateVirtual(ArgPointer(membase, args, 1)));
  const u32 count = memory::load_and_swap<u32>(
      membase.TranslateVirtual(ArgPointer(membase, args, 2)));
  const u32 size_ptr = ArgPointer(membase, args, 3);
  const u32 handle_ptr = ArgPointer(membase, args, 4);
  if (user_index != 0 || !count || count > kMaxFriends || start >= kMaxFriends || !size_ptr ||
      !handle_ptr) {
    return kXErrorInvalidArg;
  }

  EnumeratorObject friends(
      count, kFriendSize,
      [start, count, delivered = false](u32, u8* buffer_data, u32* written_count) mutable -> u32 {
        if (delivered) {
          return kernel::X_ERROR_NO_MORE_FILES;
        }
        delivered = true;
        const std::vector<Friend> all = FriendList(kMaxFriends);
        const u32 total = static_cast<u32>(all.size());
        const u32 n = start < total ? std::min(count, total - start) : 0;
        const bool joinable = std::any_of(all.begin(), all.end(),
                                          [](const Friend& f) { return (f.state & kFriendJoinable) != 0; });
        const auto sessions = joinable ? RelaySessions() : std::vector<mclaonline::SessionInfo>{};
        const u32 title_id = CurrentTitleId();
        for (u32 i = 0; i < n; ++i) {
          WriteFriend(buffer_data + static_cast<size_t>(i) * kFriendSize, all[start + i], sessions,
                      title_id);
        }
        if (written_count) {
          *written_count = n;
        }
        return n ? kernel::X_ERROR_SUCCESS : kernel::X_ERROR_NO_MORE_FILES;
      });

  kernel::X_HANDLE handle = kernel::kXInvalidHandleValue;
  const auto result =
      CreateEnumerator(&handle, EnumeratorInit{user_index, 0xFC, 0, 0, 0}, std::move(friends));
  if (kernel::XFAILED(result)) {
    return kXErrorFail;
  }
  memory::store_and_swap<u32>(membase.TranslateVirtual(size_ptr), count * kFriendSize);
  memory::store_and_swap<u32>(membase.TranslateVirtual(handle_ptr), handle);
  return 0;
}

uint32_t ReadAcceptedInvite(const rex::memory::GuestMembase& membase, uint32_t args) {
  const u32 info_ptr = ArgPointer(membase, args, 1);
  const auto invite = TakenGameInvite();
  if (!info_ptr || !invite) {
    return kXErrorFail;
  }
  const auto session = FindSession(RelaySessions(), [&invite](const mclaonline::SessionInfo& s) {
    return s.virtual_ip == invite->host_vip;
  });
  if (!session) {
    REXXAM_WARN("accepted invite: the session of host {:08X} is gone", invite->host_vip);
    return kXErrorFail;
  }
  u8* out = membase.TranslateVirtual(info_ptr);
  std::memset(out, 0, kInviteInfoSize);
  memory::store_and_swap<u64>(out + 0, CurrentXAM().GetUserProfile().GetXUID());
  memory::store_and_swap<u64>(out + 8, invite->inviter_xuid);
  memory::store_and_swap<u32>(out + 16, CurrentTitleId());
  const u64 session_id = session->session_id;
  const u32 virtual_ip = session->virtual_ip;
  const u16 host_port = session->host_port;
  WriteSessionInfo(out + 20, session_id, virtual_ip, host_port);
  memory::store_and_swap<u32>(out + 80, 1);  // fFromGameInvite
  return 0;
}

bool AllFriends(const uint64_t* guest_xuids, uint32_t count) {
  if (!guest_xuids || !count || count > kMaxFriends) {
    return false;
  }
  const std::vector<Friend> all = FriendList(kMaxFriends);
  for (uint32_t i = 0; i < count; ++i) {
    const u64 xuid = memory::load_and_swap<u64>(guest_xuids + i);
    const bool found = std::any_of(all.begin(), all.end(), [xuid](const Friend& f) {
      return f.xuid == xuid && !(f.state & (kFriendSentRequest | kFriendReceivedRequest));
    });
    if (!found) {
      return false;
    }
  }
  return true;
}

// Stays until the next accept: the game may ask more than once.
std::optional<AcceptedInvite> TakenGameInvite() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_invite;
}

}  // namespace xam
}  // namespace rex
