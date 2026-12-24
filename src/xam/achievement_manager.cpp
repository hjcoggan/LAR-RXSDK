#include "xam/achievement_manager.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <span>
#include <string>
#include <system_error>
#include <utility>

#include <rex/chrono.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <toml++/toml.hpp>

namespace rex::xam {

std::filesystem::path ResolveUnlockSavePath(const std::filesystem::path& user_root, u32 title_id) {
  return platform::ResolveEntryCase(platform::ResolveEntryCase(user_root, "achievements"),
                                    std::format("{:08X}.toml", title_id));
}

u64 AchievementManager::GetCurrentFileTime() {
  return WinSystemClock::ToFileTime(WinSystemClock::from_sys(std::chrono::system_clock::now()));
}

Result<void> AchievementManager::RegisterAchievement(Achievement info) {
  if (info.id == 0) {
    REXSYS_WARN("Achievement manager: refusing achievement with ID 0");
    return Err(ErrorCategory::kValidation, "achievement ID 0 is reserved");
  }

  std::lock_guard lock(mutex_);
  auto existing = std::find_if(achievements_.begin(), achievements_.end(),
                               [&](const Achievement& current) { return current.id == info.id; });
  if (existing != achievements_.end()) {
    *existing = std::move(info);
  } else {
    achievements_.push_back(std::move(info));
  }
  return Ok();
}

Result<void> AchievementManager::RegisterAchievements(std::span<const Achievement> achievements) {
  if (std::ranges::any_of(achievements, [](const Achievement& info) { return info.id == 0; })) {
    REXSYS_WARN("Achievement manager: refusing a batch with achievement ID 0");
    return Err(ErrorCategory::kValidation, "achievement ID 0 is reserved");
  }

  std::lock_guard lock(mutex_);
  for (const auto& info : achievements) {
    auto existing = std::ranges::find(achievements_, info.id,
                                      [](const Achievement& current) { return current.id; });
    if (existing != achievements_.end()) {
      *existing = info;
    } else {
      achievements_.push_back(info);
    }
  }
  return Ok();
}

void AchievementManager::ReplaceAchievements(std::vector<Achievement> achievements) {
  std::lock_guard lock(mutex_);
  achievements_.clear();
  for (auto& achievement : achievements) {
    if (achievement.id == 0) {
      REXSYS_WARN("Achievement manager: refusing achievement with ID 0");
      continue;
    }
    auto existing =
        std::find_if(achievements_.begin(), achievements_.end(),
                     [&](const Achievement& current) { return current.id == achievement.id; });
    if (existing != achievements_.end()) {
      *existing = std::move(achievement);
    } else {
      achievements_.push_back(std::move(achievement));
    }
  }
  REXSYS_DEBUG("Achievement manager: loaded {} entries", achievements_.size());
}

Result<void> AchievementManager::LoadMetadataFile(const std::filesystem::path& path) {
  try {
    auto table = toml::parse_file(rex::string::PathToUTF8(path));
    const auto* entries = table["achievements"].as_array();
    if (!entries) {
      return Err(ErrorCategory::kFormat,
                 std::format("{} has no [[achievements]] entries", rex::string::PathToUTF8(path)));
    }

    size_t loaded = 0;
    for (const auto& node : *entries) {
      const auto* entry = node.as_table();
      if (!entry) {
        continue;
      }

      // A field the file leaves out keeps what the title's own table said for this
      // achievement: a file with only texts must not take the gamerscore away.
      Achievement info;
      info.id = static_cast<u32>((*entry)["id"].value_or<i64>(0));
      {
        std::lock_guard lock(mutex_);
        const auto existing = std::ranges::find(
            achievements_, info.id, [](const Achievement& current) { return current.id; });
        if (existing != achievements_.end()) {
          info = *existing;
        }
      }
      const auto text = [&](const char* key, std::string& field) {
        if (auto value = (*entry)[key].value<std::string>()) {
          field = std::move(*value);
        }
      };
      const auto number = [&](const char* key, u32& field) {
        if (auto value = (*entry)[key].value<i64>()) {
          field = static_cast<u32>(*value);
        }
      };
      text("label", info.label);
      text("description", info.description);
      text("unachieved_description", info.unachieved_description);
      text("icon_path", info.icon_path);
      number("image_id", info.image_id);
      number("gamerscore", info.gamerscore);
      number("flags", info.flags);
      if (RegisterAchievement(std::move(info))) {
        ++loaded;
      }
    }
    REXSYS_DEBUG("Loaded achievements.toml: {} entries from {}", loaded,
                 rex::string::PathToUTF8(path));
    return Ok();
  } catch (const toml::parse_error& error) {
    return Err(ErrorCategory::kFormat, error.what());
  }
}

std::vector<Achievement> AchievementManager::ListAchievements() const {
  std::lock_guard lock(mutex_);
  std::vector<Achievement> result = achievements_;
  // The catalog says what exists; what the player has earned is kept apart from it.
  for (Achievement& achievement : result) {
    const auto unlock = unlocked_achievements_.find(achievement.id);
    achievement.unlocked = unlock != unlocked_achievements_.end();
    achievement.unlock_time = achievement.unlocked ? unlock->second : 0;
  }
  return result;
}

rex::xam::AchievementUnlockResult AchievementManager::UnlockAchievement(
    u32 id, rex::xam::AchievementNotification notification) {
  rex::xam::AchievementEvent event;
  {
    std::lock_guard lock(mutex_);
    auto info = std::find_if(achievements_.begin(), achievements_.end(),
                             [&](const Achievement& current) { return current.id == id; });
    if (info == achievements_.end()) {
      REXSYS_WARN("Achievement manager: ignoring unknown achievement {:08X}", id);
      return rex::xam::AchievementUnlockResult::kUnknownAchievement;
    }

    u64 filetime = GetCurrentFileTime();
    auto [it, inserted] = unlocked_achievements_.emplace(id, filetime);
    if (!inserted) {
      return rex::xam::AchievementUnlockResult::kAlreadyUnlocked;
    }
    event = {*info};
  }

  REXSYS_INFO("Achievement unlocked: {:08X}", id);
  SaveUnlockState();
  if (notification == rex::xam::AchievementNotification::kShow) {
    DispatchCallbacks(notification_callbacks_, event);
  }
  return rex::xam::AchievementUnlockResult::kUnlocked;
}

bool AchievementManager::IsUnlocked(u32 id) const {
  std::lock_guard lock(mutex_);
  return unlocked_achievements_.contains(id);
}

std::optional<u64> AchievementManager::GetUnlockTime(u32 id) const {
  std::lock_guard lock(mutex_);
  auto it = unlocked_achievements_.find(id);
  if (it == unlocked_achievements_.end()) {
    return std::nullopt;
  }
  return it->second;
}

ScopeGuard AchievementManager::RegisterNotificationCallback(
    rex::xam::AchievementCallback callback) {
  if (!callback) {
    return ScopeGuard();
  }
  std::lock_guard lock(mutex_);
  const u64 handle = next_listener_handle_++;
  notification_callbacks_.emplace(handle, std::move(callback));
  return ScopeGuard([this, handle] {
    std::lock_guard guard(mutex_);
    notification_callbacks_.erase(handle);
  });
}

void AchievementManager::SetUnlockSavePath(std::filesystem::path path) {
  std::lock_guard lock(mutex_);
  unlock_save_path_ = std::move(path);
  unlocked_achievements_.clear();
}

void AchievementManager::LoadUnlockStateFrom(const std::filesystem::path& user_root, u32 title_id) {
  SetUnlockSavePath(ResolveUnlockSavePath(user_root, title_id));
  LoadUnlockState();
}

void AchievementManager::LoadUnlockState() {
  std::filesystem::path save_path;
  {
    std::lock_guard lock(mutex_);
    save_path = unlock_save_path_;
  }
  if (save_path.empty()) {
    return;
  }
  std::error_code ec;
  if (!std::filesystem::exists(save_path, ec)) {
    if (ec) {
      REXSYS_WARN("achievement unlocks are not loaded, {}", ec.message());
    }
    return;
  }

  bool migrated = false;
  try {
    auto table = toml::parse_file(rex::string::PathToUTF8(save_path));
    std::lock_guard lock(mutex_);
    if (const auto* unlocked = table["unlocked"].as_table()) {
      for (const auto& [key, value] : *unlocked) {
        u32 id = static_cast<u32>(std::stoul(std::string(key.str())));
        u64 filetime = 0;
        if (const auto* entry = value.as_table()) {
          filetime = static_cast<u64>((*entry)["filetime"].value_or<i64>(0));
        }
        unlocked_achievements_.emplace(id, filetime != 0 ? filetime : GetCurrentFileTime());
      }
    } else if (const auto* unlocked_ids = table["unlocked"].as_array()) {
      migrated = true;
      u64 now = GetCurrentFileTime();
      for (const auto& node : *unlocked_ids) {
        if (auto value = node.value<i64>()) {
          u32 id = static_cast<u32>(*value);
          if (id != 0) {
            unlocked_achievements_.emplace(id, now);
          }
        }
      }
    }
    if (!unlocked_achievements_.empty()) {
      REXSYS_DEBUG("Loaded {} persisted unlocks from {}", unlocked_achievements_.size(),
                   rex::string::PathToUTF8(save_path));
    }
  } catch (const std::exception& error) {
    REXSYS_WARN("Failed to parse unlock save {}: {}", rex::string::PathToUTF8(save_path),
                error.what());
    KeepUnreadableSave(save_path);
    return;
  }

  if (migrated) {
    REXSYS_DEBUG("Migrating legacy achievement save format: {}",
                 rex::string::PathToUTF8(save_path));
    SaveUnlockState();
  }
}

void AchievementManager::KeepUnreadableSave(const std::filesystem::path& save_path) {
  // The next unlock writes a new file over this one, so what it holds is set aside first.
  std::filesystem::path copy = save_path;
  copy += ".bad";
  std::error_code ec;
  std::filesystem::copy_file(save_path, copy, std::filesystem::copy_options::overwrite_existing, ec);
  if (ec) {
    REXSYS_WARN("achievement unlocks are not saved, no copy of the unreadable file, {}",
                ec.message());
    std::lock_guard lock(mutex_);
    unlock_save_path_.clear();
    return;
  }
  REXSYS_WARN("The unreadable unlock save is kept as {}", rex::string::PathToUTF8(copy));
}

void AchievementManager::SaveUnlockState() const {
  std::lock_guard save_lock(save_mutex_);

  std::filesystem::path save_path;
  std::unordered_map<u32, u64> unlocked;
  {
    std::lock_guard lock(mutex_);
    save_path = unlock_save_path_;
    unlocked = unlocked_achievements_;
  }
  if (save_path.empty()) {
    return;
  }

  std::string content = "# Achievement unlock state managed by the ReXGlue runtime\n\n";
  for (const auto& [id, filetime] : unlocked) {
    content += std::format("[unlocked.{}]\nfiletime = {}\n\n", id, filetime);
  }

  auto written = rex::platform::WriteHostFile(
      save_path, std::span(reinterpret_cast<const u8*>(content.data()), content.size()));
  if (!written) {
    REXSYS_WARN("Achievement save: {}", written.error().message);
  }
}

void AchievementManager::DispatchCallbacks(
    const std::unordered_map<u64, rex::xam::AchievementCallback>& callbacks,
    const rex::xam::AchievementEvent& event) const {
  std::vector<rex::xam::AchievementCallback> snapshot;
  {
    std::lock_guard lock(mutex_);
    snapshot.reserve(callbacks.size());
    for (const auto& [handle, callback] : callbacks) {
      (void)handle;
      snapshot.push_back(callback);
    }
  }
  for (const auto& callback : snapshot) {
    callback(event);
  }
}

}  // namespace rex::xam
