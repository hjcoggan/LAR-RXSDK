/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <format>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <rex/filesystem/mount.h>
#include <rex/filesystem/file_system.h>
#include <rex/filesystem/stfs.h>
#include <rex/kernel/types/content.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/kernel/module.h>
#include <rex/string/text.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/object_pin.h>
#include <rex/kernel/object/object_table.h>
#include <rex/xam/app_manager.h>
#include <rex/xam/device.h>
#include <rex/xam/user_profile.h>
#include <rex/kernel/object/file_object.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object.h>

#include "xam/content_manager.h"
#include <rex/kernel/types/xex.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/filesystem/file_system_factory.h>

namespace rex::xam {

ContentPackage::ContentPackage(filesystem::IFileSystem& file_system, u32 device_index,
                               const std::string_view root_name,
                               const kernel::XCONTENT_AGGREGATE_DATA& data,
                               const std::filesystem::path& package_path)
    : file_system_(file_system), root_name_(root_name), package_path_(package_path), license_(0) {
  device_path_ = std::format("\\Device\\Content\\{0}\\", device_index);
  content_data_ = data;

  auto* fs = &file_system_;
  std::error_code ec;
  const bool folder = std::filesystem::is_directory(package_path, ec);
  filesystem::MountEntry entry;
  entry.path = device_path_;
  entry.type = folder ? filesystem::ProviderType::kHostDirectory : filesystem::ProviderType::kSTFS;
  entry.source = package_path;
  entry.flags = filesystem::MountFlags::kSTFS |
                (folder ? filesystem::MountFlags::kWritable : filesystem::MountFlags::kNone);
  if (auto mounted = fs->Mount(entry); !mounted) {
    REXSYS_WARN("content package '{}' is not mounted, {}", rex::string::PathToUTF8(package_path),
                mounted.error().message);
  }
  if (auto linked = fs->Link(root_name_ + ":", device_path_); !linked) {
    REXSYS_WARN("content root '{}:' is not linked, {}", root_name_, linked.error().message);
  }
}

ContentPackage::~ContentPackage() {
  log::NoThrow(log::system, [this] {
    auto* fs = &file_system_;
    if (auto unlinked = fs->Unlink(root_name_ + ":"); !unlinked) {
      REXSYS_DEBUG("{}", unlinked.error().message);
    }
    if (auto unmounted = fs->Unmount(device_path_); !unmounted) {
      REXSYS_DEBUG("{}", unmounted.error().message);
    }
  });
}

void ContentPackage::LoadPackageLicenseMask(const std::filesystem::path& header_path) {
  std::error_code exists_ec;
  if (!std::filesystem::exists(header_path, exists_ec)) {
    if (exists_ec) {
      REXSYS_WARN("content header '{}' is not checked, {}", rex::string::PathToUTF8(header_path),
                  exists_ec.message());
    }
    return;
  }

  std::ifstream file(header_path, std::ios::binary);
  if (!file) {
    return;
  }

  std::error_code ec;
  auto file_size = std::filesystem::file_size(header_path, ec);
  if (ec || file_size < sizeof(kernel::XCONTENT_AGGREGATE_DATA) + sizeof(license_)) {
    return;
  }

  file.seekg(sizeof(kernel::XCONTENT_AGGREGATE_DATA));
  file.read(reinterpret_cast<char*>(&license_), sizeof(license_));
}

namespace {

enum class DeferredLogLevel { kWarn, kError, kInfo };

struct DeferredLogEntry {
  DeferredLogLevel level;
  std::string text;
};

inline thread_local std::vector<DeferredLogEntry>* g_deferred_logs = nullptr;

void EmitDeferredLog(const DeferredLogEntry& entry) {
  switch (entry.level) {
    case DeferredLogLevel::kWarn:
      REXSYS_WARN("{}", entry.text);
      break;
    case DeferredLogLevel::kError:
      REXSYS_ERROR("{}", entry.text);
      break;
    case DeferredLogLevel::kInfo:
      REXSYS_INFO("{}", entry.text);
      break;
  }
}

template <typename... Args>
void ContentLogWarn(std::format_string<Args...> format, Args&&... args) {
  std::string message = std::format(format, std::forward<Args>(args)...);
  if (g_deferred_logs) {
    g_deferred_logs->push_back({DeferredLogLevel::kWarn, std::move(message)});
  } else {
    REXSYS_WARN("{}", message);
  }
}

template <typename... Args>
void ContentLogError(std::format_string<Args...> format, Args&&... args) {
  std::string message = std::format(format, std::forward<Args>(args)...);
  if (g_deferred_logs) {
    g_deferred_logs->push_back({DeferredLogLevel::kError, std::move(message)});
  } else {
    REXSYS_ERROR("{}", message);
  }
}

template <typename... Args>
void ContentLogInfo(std::format_string<Args...> format, Args&&... args) {
  std::string message = std::format(format, std::forward<Args>(args)...);
  if (g_deferred_logs) {
    g_deferred_logs->push_back({DeferredLogLevel::kInfo, std::move(message)});
  } else {
    REXSYS_INFO("{}", message);
  }
}

class ScopedLogBuffer {
 public:
  explicit ScopedLogBuffer(std::vector<DeferredLogEntry>& target)
      : target_(target), previous_(g_deferred_logs) {
    g_deferred_logs = &target_;
  }
  ScopedLogBuffer(const ScopedLogBuffer&) = delete;
  ScopedLogBuffer& operator=(const ScopedLogBuffer&) = delete;
  ~ScopedLogBuffer() {
    g_deferred_logs = previous_;
    for (const DeferredLogEntry& entry : target_) {
      EmitDeferredLog(entry);
    }
  }

 private:
  std::vector<DeferredLogEntry>& target_;
  std::vector<DeferredLogEntry>* previous_;
};

constexpr std::string_view kGameUserContentDirName = "profile";

constexpr std::string_view kGameContentBackupDirName = "Backups";

constexpr std::string_view kBackupMarkerSuffix = ".inprogress";

// Records the directory name the content root is currently keyed under, so a later profile rename
// knows what to move.
constexpr std::string_view kProfileDirMarkerName = ".profile";

// The profile's XUID, as 16 hex digits, inside the profile's content directory.
constexpr std::string_view kProfileXuidFileName = "profile.xuid";

// Package path:  content_root/xuid/title_id/content_type/name
// Backup path:   content_root/xuid/title_id/Backups/content_type/name
constexpr std::string_view kReplacedBackupSuffix = ".replaced";
constexpr std::string_view kDeletingDirName = ".deleting";

std::filesystem::path BackupRootFor(const std::filesystem::path& package_path) {
  const std::filesystem::path type_dir = package_path.parent_path();
  if (package_path.filename().empty() || type_dir.filename().empty()) {
    return {};
  }
  return rex::platform::ResolveEntryCase(type_dir.parent_path(), kGameContentBackupDirName);
}

std::filesystem::path BackupPathFor(const std::filesystem::path& package_path) {
  const std::filesystem::path backup_root = BackupRootFor(package_path);
  if (backup_root.empty()) {
    return {};
  }
  const std::filesystem::path type_dir = package_path.parent_path();
  const std::filesystem::path backup_type =
      rex::platform::ResolveEntryCase(backup_root, rex::string::PathToUTF8(type_dir.filename()));
  return rex::platform::ResolveEntryCase(backup_type,
                                         rex::string::PathToUTF8(package_path.filename()));
}

// An empty file beside a kept package: while it is there, the package is of a save that is not
// complete.
std::filesystem::path BackupMarkerFor(std::filesystem::path backup_path) {
  backup_path += kBackupMarkerSuffix;
  return backup_path;
}

std::filesystem::path ReplacedBackupPathFor(std::filesystem::path backup_path) {
  const std::string name =
      rex::string::PathToUTF8(backup_path.filename()) + std::string(kReplacedBackupSuffix);
  return rex::platform::ResolveEntryCase(backup_path.parent_path(), name);
}

std::filesystem::path DeletingRootFor(const std::filesystem::path& package_path) {
  const std::filesystem::path type_dir = package_path.parent_path();
  if (package_path.filename().empty() || type_dir.filename().empty()) {
    return {};
  }
  const std::filesystem::path backup_root =
      rex::platform::ResolveEntryCase(type_dir.parent_path(), kGameContentBackupDirName);
  const std::filesystem::path deleting_root =
      rex::platform::ResolveEntryCase(backup_root, kDeletingDirName);
  return deleting_root / rex::string::to_path(rex::string::PathToUTF8(type_dir.filename()));
}

std::filesystem::path NewDeletingDirFor(const std::filesystem::path& package_path) {
  const std::filesystem::path root = DeletingRootFor(package_path);
  if (root.empty()) {
    return {};
  }
  static std::atomic<u64> next_serial{0};
  for (int tries = 0; tries < 1000; ++tries) {
    const std::filesystem::path dir = root / std::format("{}", next_serial.fetch_add(1));
    std::error_code ec;
    if (std::filesystem::create_directories(dir, ec)) {
      return dir;
    }
    if (ec) {
      return {};
    }
  }
  return {};
}

void CleanupEmptyTrashDir(const std::filesystem::path& trash_dir) {
  if (trash_dir.empty()) {
    return;
  }
  std::error_code ec;
  std::filesystem::remove(trash_dir, ec);
  ec.clear();
  std::filesystem::remove(trash_dir.parent_path(), ec);
  ec.clear();
  std::filesystem::remove(trash_dir.parent_path().parent_path(), ec);
}

#if defined(_WIN32)
void ClearReadOnly(const std::filesystem::path& path) {
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) != 0) {
    SetFileAttributesW(path.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY);
  }
}
#endif

std::error_code RemoveTree(const std::filesystem::path& path) {
#if defined(_WIN32)
  std::error_code iter_ec;
  std::filesystem::recursive_directory_iterator it(
      path, std::filesystem::directory_options::skip_permission_denied, iter_ec);
  const std::filesystem::recursive_directory_iterator end;
  while (!iter_ec && it != end) {
    ClearReadOnly(it->path());
    it.increment(iter_ec);
  }
  ClearReadOnly(path);
#endif
  std::error_code ec;
  std::filesystem::remove_all(path, ec);
  return ec;
}

bool IsThumbnailName(const std::filesystem::path& path) {
  return rex::string::PathToUTF8(path.filename()) == std::string(detail::kThumbnailFileName);
}

enum class SaveContentsState { kEmpty, kPresent, kUnknown };

// Three-way: proven empty, content present, or unknown on a listing/size error. An unknown state
// is treated as having contents so an error never turns a save into "empty".
SaveContentsState SaveContentsOf(const std::filesystem::path& path) {
  if (detail::KeptCopyTestFault("save:force_unknown")) {
    return SaveContentsState::kUnknown;
  }
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (ec) {
    return SaveContentsState::kUnknown;
  }
  if (!exists) {
    return SaveContentsState::kEmpty;
  }
  ec.clear();
  if (std::filesystem::is_regular_file(path, ec) && !ec) {
    if (IsThumbnailName(path)) {
      return SaveContentsState::kEmpty;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
      return SaveContentsState::kUnknown;
    }
    return size > 0 ? SaveContentsState::kPresent : SaveContentsState::kEmpty;
  }
  if (ec) {
    return SaveContentsState::kUnknown;
  }
  ec.clear();
  if (!std::filesystem::is_directory(path, ec) || ec) {
    return ec ? SaveContentsState::kUnknown : SaveContentsState::kPresent;
  }
  std::filesystem::recursive_directory_iterator it(path, std::filesystem::directory_options::none,
                                                   ec);
  const std::filesystem::recursive_directory_iterator end;
  if (ec) {
    return SaveContentsState::kUnknown;
  }
  while (it != end) {
    std::error_code type_ec;
    if (it->is_regular_file(type_ec) && !type_ec) {
      if (!IsThumbnailName(it->path())) {
        const auto size = it->file_size(type_ec);
        if (type_ec) {
          return SaveContentsState::kUnknown;
        }
        if (size > 0) {
          return SaveContentsState::kPresent;
        }
      }
    } else if (type_ec) {
      return SaveContentsState::kUnknown;
    }
    it.increment(ec);
    if (ec) {
      return SaveContentsState::kUnknown;
    }
  }
  return SaveContentsState::kEmpty;
}

bool HasSaveContents(const std::filesystem::path& path) {
  return SaveContentsOf(path) != SaveContentsState::kEmpty;
}

void CleanupBackupMarker(const std::filesystem::path& backup_path) {
  const std::filesystem::path marker = BackupMarkerFor(backup_path);
  std::error_code ec;
  if (!std::filesystem::exists(marker, ec) || ec) {
    return;
  }
  ec.clear();
  std::filesystem::remove(marker, ec);
  if (ec) {
    ContentLogWarn("content: could not remove leftover save marker '{}': {}",
                   rex::string::PathToUTF8(marker), ec.message());
  }
}

// The folders above a package that hold a title are named with 8 hex digits.
bool IsHexName(const std::filesystem::path& name, size_t digits) {
  const auto& text = name.native();
  return text.size() == digits && std::all_of(text.begin(), text.end(), [](auto c) {
           return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
         });
}

// The title may name a package in a different case than the folder it finds on disk.
bool IsSamePackage(const std::filesystem::path& left, const std::filesystem::path& right) {
  return rex::string::utf8_equal_case(rex::string::PathToUTF8(left),
                                      rex::string::PathToUTF8(right));
}

std::vector<std::filesystem::path> Subdirectories(const std::filesystem::path& directory) {
  std::vector<std::filesystem::path> result;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
    std::error_code type_ec;
    if (entry.is_directory(type_ec)) {
      result.push_back(entry.path());
    }
  }
  return result;
}

void CleanupDeletingTrash(const std::filesystem::path& backup_dir) {
  const std::filesystem::path trash = rex::platform::ResolveEntryCase(backup_dir, kDeletingDirName);
  std::error_code ec;
  std::filesystem::directory_iterator it(trash, ec);
  const std::filesystem::directory_iterator end;
  if (ec) {
    return;
  }
  while (it != end) {
    const std::error_code remove_ec = RemoveTree(it->path());
    if (remove_ec) {
      ContentLogWarn("content: could not clean deleted-save trash '{}': {}",
                     rex::string::PathToUTF8(it->path()), remove_ec.message());
    }
    it.increment(ec);
    if (ec) {
      return;
    }
  }
  std::error_code remove_ec;
  std::filesystem::remove(trash, remove_ec);
}

void CleanupBackupMarkers(const std::filesystem::path& type_dir) {
  std::error_code ec;
  std::filesystem::directory_iterator it(type_dir, ec);
  const std::filesystem::directory_iterator end;
  if (ec) {
    return;
  }
  while (it != end) {
    std::error_code type_ec;
    if (it->is_regular_file(type_ec) && !type_ec) {
      const std::string name = rex::string::PathToUTF8(it->path().filename());
      if (name.size() > kBackupMarkerSuffix.size() && name.ends_with(kBackupMarkerSuffix)) {
        CleanupBackupMarker(type_dir / rex::string::to_path(name.substr(
                                           0, name.size() - kBackupMarkerSuffix.size())));
      }
    }
    it.increment(ec);
    if (ec) {
      return;
    }
  }
}

void RestoreInterruptedSavesInTypeDir(const std::filesystem::path& type_dir) {
  const std::filesystem::path title_dir = type_dir.parent_path().parent_path();
  const std::filesystem::path package_dir =
      rex::platform::ResolveEntryCase(title_dir, rex::string::PathToUTF8(type_dir.filename()));
  std::vector<std::string> names;
  const auto add_name = [&](std::string name) {
    for (const std::string& existing : names) {
      if (rex::string::utf8_equal_case(existing, name)) {
        return;
      }
    }
    names.push_back(std::move(name));
  };
  for (const std::filesystem::path& entry : Subdirectories(type_dir)) {
    const std::string name = rex::string::PathToUTF8(entry.filename());
    if (name.size() > kBackupMarkerSuffix.size() && name.ends_with(kBackupMarkerSuffix)) {
      continue;  // an old marker directory is not a package name
    }
    if (name.size() > kReplacedBackupSuffix.size() && name.ends_with(kReplacedBackupSuffix)) {
      add_name(name.substr(0, name.size() - kReplacedBackupSuffix.size()));
    } else {
      add_name(name);
    }
  }

  for (const std::string& name : names) {
    const std::filesystem::path package_path = rex::platform::ResolveEntryCase(package_dir, name);
    const std::filesystem::path slot = rex::platform::ResolveEntryCase(type_dir, name);
    const std::filesystem::path aside = ReplacedBackupPathFor(slot);
    const SaveContentsState slot_state = SaveContentsOf(slot);
    const SaveContentsState aside_state = SaveContentsOf(aside);

    std::filesystem::path source;
    if (slot_state == SaveContentsState::kPresent) {
      source = slot;
      std::error_code aside_ec;
      if (std::filesystem::exists(aside, aside_ec) && !aside_ec) {
        const std::error_code remove_ec = RemoveTree(aside);
        if (remove_ec) {
          ContentLogWarn("content: could not remove old kept copy aside '{}': {}",
                         rex::string::PathToUTF8(aside), remove_ec.message());
        }
      }
    } else if (slot_state == SaveContentsState::kUnknown) {
      source = slot;
      // The slot is not known to have contents; do not touch the old-copy aside.
    } else if (aside_state != SaveContentsState::kEmpty) {
      // The slot is absent or proven empty: the old-copy aside is the copy, promoted to the slot.
      bool slot_cleared = true;
      std::error_code slot_exists_ec;
      const bool slot_exists = std::filesystem::exists(slot, slot_exists_ec);
      if (slot_exists_ec) {
        ContentLogWarn("content: could not check kept copy slot '{}': {}",
                       rex::string::PathToUTF8(slot), slot_exists_ec.message());
        slot_cleared = false;
      } else if (slot_exists) {
        (void)detail::KeptCopyTestFault("restore:before_remove_empty_slot");
        std::error_code remove_ec;
        if (detail::KeptCopyTestFault("restore:fail_remove_empty_slot")) {
          remove_ec = std::make_error_code(std::errc::operation_not_permitted);
        } else {
          std::filesystem::remove_all(slot, remove_ec);
        }
        std::error_code still_ec;
        const bool still_exists = std::filesystem::exists(slot, still_ec);
        if (remove_ec || still_ec || still_exists) {
          ContentLogWarn("content: empty kept copy '{}' could not be removed: {}",
                         rex::string::PathToUTF8(slot),
                         remove_ec ? remove_ec.message() : "still present");
          slot_cleared = false;
        } else {
          (void)detail::KeptCopyTestFault("restore:after_remove_empty_slot");
        }
      }
      if (slot_cleared) {
        (void)detail::KeptCopyTestFault("restore:before_promote");
        std::error_code rename_ec;
        if (!detail::KeptCopyTestFault("restore:fail_promote")) {
          std::filesystem::rename(aside, slot, rename_ec);
        } else {
          rename_ec = std::make_error_code(std::errc::operation_not_permitted);
        }
        if (!rename_ec) {
          source = slot;
          (void)detail::KeptCopyTestFault("restore:after_promote");
        } else {
          ContentLogWarn("content: could not promote old kept copy '{}' to '{}': {}",
                         rex::string::PathToUTF8(aside), rex::string::PathToUTF8(slot),
                         rename_ec.message());
          source = aside;
        }
      } else {
        source = aside;
      }
    } else {
      std::error_code aside_ec;
      if (std::filesystem::exists(aside, aside_ec) && !aside_ec) {
        const std::error_code remove_ec = RemoveTree(aside);
        if (remove_ec) {
          ContentLogWarn("content: could not remove empty kept copy aside '{}': {}",
                         rex::string::PathToUTF8(aside), remove_ec.message());
        }
      }
    }

    const SaveContentsState package_state = SaveContentsOf(package_path);
    if (package_state != SaveContentsState::kEmpty) {
      CleanupBackupMarker(slot);
      continue;
    }
    std::error_code source_ec;
    if (source.empty() || !std::filesystem::exists(source, source_ec) || source_ec) {
      CleanupBackupMarker(slot);
      continue;
    }
    std::error_code package_exists_ec;
    const bool package_exists = std::filesystem::exists(package_path, package_exists_ec);
    if (package_exists_ec) {
      ContentLogWarn("content: could not check saved game '{}': {}", name,
                     package_exists_ec.message());
      CleanupBackupMarker(slot);
      continue;
    }
    if (package_exists) {
      (void)detail::KeptCopyTestFault("restore:before_remove_empty_package");
      std::error_code remove_ec;
      if (detail::KeptCopyTestFault("restore:fail_remove_empty_package")) {
        remove_ec = std::make_error_code(std::errc::operation_not_permitted);
      } else {
        std::filesystem::remove_all(package_path, remove_ec);
      }
      std::error_code still_ec;
      const bool still_exists = std::filesystem::exists(package_path, still_ec);
      if (remove_ec || still_ec || still_exists) {
        ContentLogWarn("content: empty saved game folder '{}' could not be removed: {}",
                       rex::string::PathToUTF8(package_path),
                       remove_ec ? remove_ec.message() : "still present");
        CleanupBackupMarker(slot);
        continue;
      }
      (void)detail::KeptCopyTestFault("restore:after_remove_empty_package");
    }
    std::error_code parent_ec;
    if (detail::KeptCopyTestFault("restore:fail_create_parent")) {
      parent_ec = std::make_error_code(std::errc::operation_not_permitted);
    } else {
      std::filesystem::create_directories(package_path.parent_path(), parent_ec);
    }
    if (parent_ec) {
      ContentLogError("content: could not create the folder for saved game '{}': {}", name,
                      parent_ec.message());
      CleanupBackupMarker(slot);
      continue;
    }
    (void)detail::KeptCopyTestFault("restore:before_rename");
    std::error_code rename_ec;
    if (!detail::KeptCopyTestFault("restore:fail_rename")) {
      std::filesystem::rename(source, package_path, rename_ec);
    } else {
      rename_ec = std::make_error_code(std::errc::operation_not_permitted);
    }
    if (rename_ec) {
      ContentLogError("content: could not put back saved game '{}' from '{}': {}", name,
                      rex::string::PathToUTF8(source), rename_ec.message());
      CleanupBackupMarker(slot);
      continue;
    }
    (void)detail::KeptCopyTestFault("restore:after_rename");
    CleanupBackupMarker(slot);
    ContentLogWarn("content: saved game '{}' was missing; its kept copy is back", name);
  }
  CleanupBackupMarkers(type_dir);
}
std::mutex g_kept_copy_test_hook_mutex;
std::function<bool(std::string_view)> g_kept_copy_test_hook;

}  // namespace

namespace detail {
void SetKeptCopyTestHook(KeptCopyTestHook hook) {
  std::lock_guard lock(g_kept_copy_test_hook_mutex);
  g_kept_copy_test_hook = std::move(hook);
}

bool KeptCopyTestFault(std::string_view event) {
  KeptCopyTestHook hook;
  {
    std::lock_guard lock(g_kept_copy_test_hook_mutex);
    hook = g_kept_copy_test_hook;
  }
  return hook && hook(event);
}
}  // namespace detail

ContentManager::ContentManager(const XAMTitle& title, rex::xam::UserProfile& user_profile)
    : title_(title), root_path_(title.user_data_root), user_profile_(user_profile) {
  if (root_path_.empty()) {
    return;
  }
  // Nothing has reached the content yet: put back the saves the last run left half written. This
  // comes before the profile directory moves, so a save is put back under the name it was kept
  // under.
  RestoreInterruptedSaves();
  MigrateProfileDirectory();
  LoadProfileXuid();
}

ContentManager::~ContentManager() = default;

std::string ContentManager::ProfileDirName(u64 xuid) const {
  // Shared content (DLC and anything explicitly filed under XUID 0) keeps the canonical all zero
  // directory, and other XUIDs are not the local profile. The legacy shared XUID still means the
  // local profile: content headers written before per profile XUIDs carry it, and the title hands
  // it back on open.
  if (xuid != 0 && (xuid == user_profile_.GetXUID() || xuid == UserProfile::kLegacyXuid)) {
    std::string name = UserProfile::SanitizeName(user_profile_.GetName());
    if (!name.empty()) {
      return name;
    }
  }
  return std::format("{:016X}", xuid);
}

void ContentManager::LoadProfileXuid() {
  const std::filesystem::path profile_dir =
      root_path_ / rex::string::to_path(ProfileDirName(user_profile_.GetXUID()));
  const std::filesystem::path xuid_path = profile_dir / kProfileXuidFileName;

  if (auto bytes = platform::ReadHostFile(xuid_path, 0, 31)) {
    const std::string text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    char* end = nullptr;
    const u64 xuid = std::strtoull(text.c_str(), &end, 16);
    if (end != text.c_str() && UserProfile::IsValidXuid(xuid)) {
      user_profile_.set_xuid(xuid);
      REXSYS_INFO("Profile XUID {:016X}", xuid);
      return;
    }
    REXSYS_WARN("Ignoring unreadable profile XUID file '{}'; creating a new XUID",
                rex::string::PathToUTF8(xuid_path));
  }

  const u64 xuid = UserProfile::GenerateXuid();
  user_profile_.set_xuid(xuid);
  if (auto written = platform::WriteHostFile(xuid_path, std::format("{:016X}\n", xuid)); written) {
    REXSYS_INFO("Created profile XUID {:016X}", xuid);
  } else {
    REXSYS_ERROR("Failed to save profile XUID to '{}'; it will change next launch, {}",
                 rex::string::PathToUTF8(xuid_path), written.error().message);
  }
}

void ContentManager::MigrateProfileDirectory() {
  const std::string current = ProfileDirName(user_profile_.GetXUID());
  // The pre rename layout keyed the directory by the XUID every profile then shared, not by
  // whatever XUID this profile will load.
  const std::string legacy = std::format("{:016X}", UserProfile::kLegacyXuid);

  std::error_code ec;
  const std::filesystem::path marker_path = root_path_ / kProfileDirMarkerName;
  if (auto bytes = platform::ReadHostFile(marker_path, 0, 255)) {
    previous_dir_name_.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    while (!previous_dir_name_.empty() &&
           (previous_dir_name_.back() == '\n' || previous_dir_name_.back() == '\r')) {
      previous_dir_name_.pop_back();
    }
  }

  // Without a marker the only thing that can be on disk is the pre rename layout, which used the
  // hex XUID.
  const std::string source = previous_dir_name_.empty() ? legacy : previous_dir_name_;

  if (source != current && std::filesystem::exists(root_path_ / rex::string::to_path(source), ec)) {
    if (std::filesystem::exists(root_path_ / rex::string::to_path(current), ec)) {
      REXSYS_WARN(
          "Profile content directory '{}' already exists; leaving old directory '{}' in place. "
          "Merge it manually to keep those saves.",
          current, source);
    } else {
      std::filesystem::rename(root_path_ / rex::string::to_path(source),
                              root_path_ / rex::string::to_path(current), ec);
      if (ec) {
        REXSYS_ERROR("Failed to migrate profile content '{}' -> '{}': {}", source, current,
                     ec.message());
      } else {
        REXSYS_INFO("Migrated profile content directory '{}' -> '{}'", source, current);
      }
    }
  }

  // Record the current name even when nothing moved, so the next rename knows where to look.
  if (previous_dir_name_ != current) {
    if (auto written = platform::WriteHostFile(marker_path, current); !written) {
      REXSYS_WARN("The profile directory name is not recorded, {}", written.error().message);
    }
  }
}

std::filesystem::path ContentManager::ResolvePackageRoot(u64 xuid,
                                                         rex::kernel::XContentType content_type,
                                                         u32 title_id) const {
  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }
  const std::string xuid_str = ProfileDirName(xuid);
  auto title_id_str = std::format("{:08X}", title_id);
  auto content_type_str = std::format("{:08X}", static_cast<u32>(content_type));

  // Layout is content_root/xuid/title_id/content_type/
  return detail::ResolveChain(root_path_, xuid_str, title_id_str, content_type_str);
}

std::filesystem::path ContentManager::ResolvePackagePath(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;

  if (data.content_type == rex::kernel::XContentType::kMarketplaceContent) {
    used_xuid = 0;
  }

  auto package_root = ResolvePackageRoot(used_xuid, data.content_type, data.title_id);
  return rex::platform::ResolveEntryCase(package_root, data.GetFileName());
}

std::filesystem::path ContentManager::ResolvePackageHeaderPath(
    const std::string_view file_name, u64 xuid, u32 title_id,
    rex::kernel::XContentType content_type) const {
  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }

  if (content_type == rex::kernel::XContentType::kMarketplaceContent) {
    xuid = 0;
  }

  const std::string xuid_str = ProfileDirName(xuid);
  auto title_id_str = std::format("{:08X}", title_id);
  auto content_type_str = std::format("{:08X}", static_cast<u32>(content_type));
  std::string final_name = std::string(file_name) + ".header";

  // Layout is content_root/xuid/title_id/Headers/content_type/filename.header
  return detail::ResolveChain(root_path_, xuid_str, title_id_str, detail::kGameContentHeaderDirName,
                              content_type_str, final_name);
}

std::filesystem::path ContentManager::ResolveHeaderPathFor(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  const u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;
  return ResolvePackageHeaderPath(data.GetFileName(), used_xuid, data.title_id, data.content_type);
}

std::vector<kernel::XCONTENT_AGGREGATE_DATA> ContentManager::ListContent(
    u32 device_id, u64 xuid, rex::kernel::XContentType content_type, u32 title_id) {
  std::vector<kernel::XCONTENT_AGGREGATE_DATA> result;

  if (title_id == kernel::kRunningTitleID) {
    title_id = this->GetTitleID();
  }

  WaitForInstalls();
  auto package_root = ResolvePackageRoot(xuid, content_type, title_id);
  std::error_code ec;
  std::error_code list_ec;
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(package_root, list_ec); !list_ec && it != end;
       it.increment(list_ec)) {
    const std::filesystem::directory_entry& child = *it;
    if (!child.is_directory(ec)) {
      continue;
    }
    if (IsAbandonedSave(child.path(), content_type)) {
      continue;
    }
    const std::filesystem::path name = child.path().filename();
    if (!IsContentEnabled(title_id, content_type, rex::string::PathToUTF8(name))) {
      continue;
    }

    kernel::XCONTENT_AGGREGATE_DATA content_data{};
    if (auto header =
            ReadContentHeaderFile(rex::string::PathToUTF8(name), xuid, title_id, content_type)) {
      if (content_type == rex::kernel::XContentType::kSavedGame) {
        // A title finds its save by the listed file name, compared byte for byte, and opening it
        // goes to the folder of that name. A header copied with a save from elsewhere, or damaged,
        // must not hide the save that is in the folder: the folder says what and where it is.
        const std::string folder = rex::string::PathToUTF8(name);
        const std::string named = header->GetFileName();
        header->device_id = device_id;
        if (rex::string::utf8_equal_case(named, folder)) {
          // Also clears what follows the name in a header that does not end it properly.
          header->SetFileName(named);
          // The two differ in capitals only, and nothing here says which one the title looks for,
          // so it is given both. Either opens the same folder.
          if (named != folder) {
            result.emplace_back(*header);
            header->SetFileName(folder);
          }
        } else {
          REXSYS_WARN("content: a saved game's header names another file; listed by its folder");
          header->SetFileName(folder);
        }
      }
      result.emplace_back(*header);
    } else {
      content_data.device_id = device_id;
      content_data.content_type = content_type;
      content_data.SetDisplayName(rex::string::PathToUTF16(name));
      content_data.SetFileName(rex::string::PathToUTF8(name));
      content_data.title_id = title_id;
      content_data.xuid = xuid;
      result.emplace_back(content_data);
    }
  }
  if (list_ec && list_ec != std::errc::no_such_file_or_directory &&
      list_ec != std::errc::not_a_directory) {
    REXSYS_WARN("content listing of '{}' stopped, {}", rex::string::PathToUTF8(package_root),
                list_ec.message());
  }

  return result;
}

std::unique_ptr<ContentPackage> ContentManager::ResolvePackage(
    const std::string_view root_name, u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  std::error_code ec;
  if (!std::filesystem::exists(package_path, ec)) {
    if (ec) {
      REXSYS_WARN("content package '{}' is not checked, {}", rex::string::PathToUTF8(package_path),
                  ec.message());
    }
    return nullptr;
  }
  if (const std::optional<std::filesystem::path> source = FindInPlaceSource(xuid, data)) {
    if (!std::filesystem::exists(*source, ec)) {
      if (ec) {
        REXSYS_WARN("content source '{}' is not checked, {}", rex::string::PathToUTF8(*source),
                    ec.message());
      }
      return nullptr;
    }
    package_path = *source;
  }
  auto package = std::make_unique<ContentPackage>(title_.file_system, ++device_count_, root_name,
                                                  data, package_path);
  return package;
}

bool ContentManager::IsAbandonedSave(const std::filesystem::path& package_path,
                                     rex::kernel::XContentType content_type) {
  std::error_code ec;
  if (content_type != rex::kernel::XContentType::kSavedGame ||
      !std::filesystem::is_directory(package_path, ec) ||
      !std::filesystem::is_empty(package_path, ec) || ec) {
    return false;
  }
  // A package that was just created is empty until the title writes to it.
  std::lock_guard lock(mutex_);
  return std::ranges::none_of(open_packages_, [&](const auto& open) {
    const auto& data = open.second->GetPackageContentData();
    return data.content_type == content_type &&
           rex::string::utf8_equal_case(data.GetFileName(),
                                        rex::string::PathToUTF8(package_path.filename()));
  });
}

bool ContentManager::HasContent(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  WaitForInstall(ResolvePackagePath(xuid, data));
  const u32 title_id =
      data.title_id == kernel::kRunningTitleID ? GetTitleID() : static_cast<u32>(data.title_id);
  if (!IsContentEnabled(title_id, data.content_type, data.GetFileName())) {
    return false;
  }
  auto path = ResolvePackagePath(xuid, data);
  std::error_code ec;
  const bool found = std::filesystem::exists(path, ec);
  if (ec) {
    REXSYS_WARN("content package '{}' is not checked, {}", rex::string::PathToUTF8(path),
                ec.message());
    return false;
  }
  return found && !IsAbandonedSave(path, data.content_type);
}

Result<void> ContentManager::WriteContentHeaderFile(u64 xuid, kernel::XCONTENT_AGGREGATE_DATA data,
                                                    u32 license_mask) {
  if (data.title_id == static_cast<u32>(-1)) {
    data.title_id = this->GetTitleID();
  }
  if (data.xuid == static_cast<u64>(-1)) {
    data.xuid = xuid;
  }
  auto header_path = ResolveHeaderPathFor(xuid, data);
  auto parent_path = header_path.parent_path();

  std::error_code ec;
  if (!std::filesystem::exists(parent_path, ec) && !ec) {
    std::filesystem::create_directories(parent_path, ec);
  }
  if (ec) {
    return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
  }

  std::vector<u8> header(sizeof(kernel::XCONTENT_AGGREGATE_DATA) +
                         (license_mask != 0 ? sizeof(license_mask) : 0));
  std::memcpy(header.data(), &data, sizeof(kernel::XCONTENT_AGGREGATE_DATA));
  if (license_mask != 0) {
    std::memcpy(header.data() + sizeof(kernel::XCONTENT_AGGREGATE_DATA), &license_mask,
                sizeof(license_mask));
  }
  if (!platform::WriteHostFile(header_path, header)) {
    return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  return Ok();
}

Result<kernel::XCONTENT_AGGREGATE_DATA> ContentManager::ReadContentHeaderFile(
    const std::string_view file_name, u64 xuid, u32 title_id,
    rex::kernel::XContentType content_type) const {
  WaitForInstalls();
  auto header_file_path = ResolvePackageHeaderPath(file_name, xuid, title_id, content_type);
  constexpr u32 kHeaderSize = sizeof(kernel::XCONTENT_AGGREGATE_DATA);

  std::error_code ec;
  if (!std::filesystem::exists(header_file_path, ec)) {
    return Err<kernel::XCONTENT_AGGREGATE_DATA>(
        kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }

  std::ifstream file(header_file_path, std::ios::binary);
  if (!file) {
    return Err<kernel::XCONTENT_AGGREGATE_DATA>(
        kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }

  std::array<u8, kHeaderSize> buffer;
  if (!file.read(reinterpret_cast<char*>(buffer.data()), kHeaderSize)) {
    return Err<kernel::XCONTENT_AGGREGATE_DATA>(
        kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }

  kernel::XCONTENT_AGGREGATE_DATA data;
  std::memcpy(&data, buffer.data(), buffer.size());
  // A saved game's header is the record itself, with a license mask after it at most. Another
  // program may have left a whole package header there, or one of another title or content type:
  // nothing in such a file can be trusted, so the save is treated as having none.
  if (content_type == rex::kernel::XContentType::kSavedGame) {
    const u32 running =
        title_id == kernel::kRunningTitleID ? this->GetTitleID() : static_cast<u32>(title_id);
    const std::string_view magic(reinterpret_cast<const char*>(buffer.data()), 4);
    const auto size = std::filesystem::file_size(header_file_path, ec);
    if (ec || (size != kHeaderSize && size != kHeaderSize + sizeof(u32)) || magic == "CON " ||
        magic == "LIVE" || magic == "PIRS" || data.content_type != content_type ||
        data.title_id != running) {
      REXSYS_WARN("content: a saved game's header is not one of this title's; it is not used");
      return Err<kernel::XCONTENT_AGGREGATE_DATA>(
          kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }
  }
  // A header found under the local profile's directory belongs to this profile, whatever owner it
  // names: the legacy shared XUID (written before per profile XUIDs) or a XUID the profile had on
  // another PC (a front end may derive the XUID from a key kept outside the save folder). Report
  // the current one, or opening it would look under that XUID's hex directory.
  if (data.xuid != 0 && data.xuid != static_cast<u64>(-1) &&
      (xuid == user_profile_.GetXUID() || xuid == UserProfile::kLegacyXuid)) {
    data.xuid = user_profile_.GetXUID();
  }
  return data;
}

namespace {
bool PlainSaveEntry(const std::filesystem::path& path, bool directory) {
#if defined(_WIN32)
  // Cloud placeholders can be reparse points without redirecting the name.
  WIN32_FIND_DATAW info{};
  HANDLE search = FindFirstFileW(path.c_str(), &info);
  if (search == INVALID_HANDLE_VALUE) {
    return false;
  }
  FindClose(search);
  return bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory &&
         (!(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
          !IsReparseTagNameSurrogate(info.dwReserved0));
#else
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  return !ec && (directory ? is_directory(status) : is_regular_file(status));
#endif
}

bool FlushCopy(const std::filesystem::path& path) {
#if defined(_WIN32)
  const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return false;
  }
  const bool flushed = FlushFileBuffers(file);
  CloseHandle(file);
#else
  const int file = open(path.c_str(), O_WRONLY);
  if (file < 0) {
    return false;
  }
  const bool flushed = fsync(file) == 0;
  close(file);
#endif
  return flushed;
}
}  // namespace

bool ContentManager::PrepareOverwriteInPlace(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data,
                                             const std::filesystem::path& package) {
  namespace fs = std::filesystem;
  const auto refuse = [](std::string_view reason) {
    ContentLogWarn("content: {}; leaving the save untouched", reason);
    return false;
  };
  if (!PlainSaveEntry(package, true)) {
    return refuse("saved game folder is redirected or inaccessible");
  }
  std::vector<fs::path> files;
  std::error_code ec;
  for (fs::directory_iterator it(package, ec), end; !ec && it != end; it.increment(ec)) {
    if (!PlainSaveEntry(it->path(), false)) {
      return refuse("saved game contains a redirected or non-file entry");
    }
    if (!std::fstream(it->path(), std::ios::in | std::ios::out | std::ios::binary)) {
      return refuse("saved game file cannot be opened for writing");
    }
    files.push_back(it->path());
  }
  if (ec || files.empty()) {
    return refuse("cannot list saved game files");
  }

  // Only the title's own overwrite may truncate a file. Startup discards unfinished stages.
  ContentLogInfo("content: another program may be using a save file; saving in place");
  const auto stage = NewDeletingDirFor(package);
  if (!stage.empty()) {
    const rex::ScopeGuard cleanup([&] {
      RemoveTree(stage);
      CleanupEmptyTrashDir(stage);
    });
    for (const auto& file : files) {
      const auto copy = stage / file.filename();
      if (!fs::copy_file(file, copy, ec) || !FlushCopy(copy) ||
          detail::KeptCopyTestFault("keep:after_stage_file")) {
        ContentLogWarn("content: could not finish backup; saving without a new copy");
        return true;
      }
    }
    KeepContentBackup(xuid, data, stage);
  } else {
    ContentLogWarn("content: could not stage a backup; saving without a new copy");
  }
  return true;
}

Result<void> ContentManager::CreateContent(const std::string_view root_name, u64 xuid,
                                           const kernel::XCONTENT_AGGREGATE_DATA& data) {
  return CreateContent(root_name, xuid, data, false);
}

Result<void> ContentManager::CreateContent(const std::string_view root_name, u64 xuid,
                                           const kernel::XCONTENT_AGGREGATE_DATA& data,
                                           bool in_place) {
  const std::filesystem::path package_path = ResolvePackagePath(xuid, data);
  WaitForInstall(package_path);
  std::vector<DeferredLogEntry> logs;
  ScopedLogBuffer buffer(logs);
  const auto clear_tracking = [&]() {
    std::lock_guard lock(mutex_);
    std::erase_if(kept_backups_, [&](const KeptBackup& kept) {
      return IsSamePackage(kept.package_path, package_path);
    });
  };
  {
    bool root_open = false;
    std::lock_guard lock(mutex_);
    root_open = open_packages_.count(string::StringKeyIgnoreCase(root_name)) != 0;
    if (root_open || (in_place && IsContentOpen(data))) {
      ContentLogWarn("content: package or root already open; leaving the save untouched");
      std::erase_if(kept_backups_, [&](const KeptBackup& kept) {
        return IsSamePackage(kept.package_path, package_path);
      });
      return Err(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
    }
  }

  std::error_code ec;
  const bool exists = std::filesystem::exists(package_path, ec);
  if (ec) {
    ContentLogWarn("content: cannot inspect save folder; leaving the save untouched");
    clear_tracking();
    return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
  }
  const bool abandoned_save = exists && !in_place &&
                              IsAbandonedSave(package_path, data.content_type) &&
                              PlainSaveEntry(package_path, true);
  const bool prepared_overwrite =
      exists && in_place && PrepareOverwriteInPlace(xuid, data, package_path);
  if (exists && !abandoned_save && !prepared_overwrite) {
    clear_tracking();
    return Err(kernel::XResultError(in_place ? kernel::X_ERROR_ACCESS_DENIED
                                             : kernel::X_ERROR_ALREADY_EXISTS));
  }
  if (!exists && (in_place || !std::filesystem::create_directories(package_path, ec) || ec)) {
    clear_tracking();
    return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
  }
  auto package = ResolvePackage(root_name, xuid, data);
  REX_ASSERT(package != nullptr);

  {
    std::lock_guard lock(mutex_);
    if (open_packages_.count(string::StringKeyIgnoreCase(root_name)) ||
        (in_place && IsContentOpen(data))) {
      ContentLogWarn("content: package or root already open; leaving the save untouched");
      std::erase_if(kept_backups_, [&](const KeptBackup& kept) {
        return IsSamePackage(kept.package_path, package_path);
      });
      return Err(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
    }
    open_packages_.emplace(string::StringKeyIgnoreCase::Create(root_name), std::move(package));
  }
  return Ok();
}

Result<u32> ContentManager::OpenContent(const std::string_view root_name, u64 xuid,
                                        const kernel::XCONTENT_AGGREGATE_DATA& data) {
  WaitForInstall(ResolvePackagePath(xuid, data));
  {
    std::lock_guard lock(mutex_);
    if (open_packages_.count(string::StringKeyIgnoreCase(root_name))) {
      return Err<u32>(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
    }
  }

  const u32 title_id =
      data.title_id == kernel::kRunningTitleID ? GetTitleID() : static_cast<u32>(data.title_id);
  auto package_path = ResolvePackagePath(xuid, data);
  std::error_code ec;
  if (!std::filesystem::exists(package_path, ec) ||
      !IsContentEnabled(title_id, data.content_type, data.GetFileName())) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  auto package = ResolvePackage(root_name, xuid, data);
  if (!package) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  package->LoadPackageLicenseMask(ResolveHeaderPathFor(xuid, data));
  const u32 license = package->GetPackageLicense();

  {
    std::lock_guard lock(mutex_);
    if (open_packages_.count(string::StringKeyIgnoreCase(root_name))) {
      return Err<u32>(kernel::XResultError(kernel::X_ERROR_ALREADY_EXISTS));
    }
    open_packages_.emplace(string::StringKeyIgnoreCase::Create(root_name), std::move(package));
  }
  return license;
}

Result<void> ContentManager::CloseContent(const std::string_view root_name) {
  std::string open_root_name;
  {
    std::lock_guard lock(mutex_);
    auto it = open_packages_.find(string::StringKeyIgnoreCase(root_name));
    if (it == open_packages_.end()) {
      return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }
    open_root_name = it->first.GetView();
  }
  CloseOpenedFilesFromContent(open_root_name);
  if (std::unique_ptr<ContentPackage> package = DetachPackage(open_root_name)) {
    const std::filesystem::path package_path = package->GetPackagePath();
    package.reset();
    // The title closed the package, which is when a saved game is complete: what KeepContentBackup
    // kept for it becomes the previous version of the save.
    FinishKeptBackup(package_path);
  }
  return Ok();
}

Result<std::vector<u8>> ContentManager::GetContentThumbnail(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  auto thumb_path = package_path / detail::kThumbnailFileName;
  std::unique_lock lock(mutex_);
  install_done_.wait(lock, [&] { return !IsInstalling(package_path); });
  std::error_code ec;
  if (std::filesystem::exists(thumb_path, ec)) {
    return platform::ReadHostFile(thumb_path);
  } else {
    return Err<std::vector<u8>>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
}

Result<void> ContentManager::SetContentThumbnail(u64 xuid,
                                                 const kernel::XCONTENT_AGGREGATE_DATA& data,
                                                 std::vector<u8> buffer) {
  auto package_path = ResolvePackagePath(xuid, data);
  std::unique_lock lock(mutex_);
  install_done_.wait(lock, [&] { return !IsInstalling(package_path); });
  std::error_code ec;
  std::filesystem::create_directories(package_path, ec);
  if (ec) {
    return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
  }
  if (std::filesystem::exists(package_path, ec)) {
    auto thumb_path = package_path / detail::kThumbnailFileName;
    if (!platform::WriteHostFile(thumb_path, buffer)) {
      return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
    }
    return Ok();
  } else {
    return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
}

Result<void> ContentManager::DeleteContent(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  return DeleteContent(xuid, data, nullptr);
}

Result<void> ContentManager::DeleteContent(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data,
                                           bool* in_place) {
  auto package_path = ResolvePackagePath(xuid, data);
  u64 used_xuid =
      (data.xuid != static_cast<u64>(-1) && data.xuid != 0) ? static_cast<u64>(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.GetFileName(), used_xuid, data.title_id, data.content_type);
  const std::filesystem::path manifest_path = ResolveManifestPath(used_xuid, data);
  const u32 title_id =
      data.title_id == kernel::kRunningTitleID ? GetTitleID() : static_cast<u32>(data.title_id);

  std::vector<std::string> warnings;
  std::vector<DeferredLogEntry> logs;
  {
    ScopedLogBuffer buffer(logs);
    const rex::ScopeGuard log_warnings([&warnings] { detail::LogWarnings(warnings); });
    std::unique_lock lock(mutex_);
    bool follow_up_delete = false;
    for (KeptBackup& kept : kept_backups_) {
      if (IsSamePackage(kept.package_path, package_path)) {
        follow_up_delete = follow_up_delete || kept.package_left;
        kept.package_left = false;
      }
    }
    bool delete_done = false;
    const rex::ScopeGuard clear_failed_follow_up([&] {
      if (!delete_done && follow_up_delete && !(in_place && *in_place)) {
        std::erase_if(kept_backups_, [&](const KeptBackup& kept) {
          return IsSamePackage(kept.package_path, package_path);
        });
      }
    });
    install_done_.wait(lock, [&] { return !IsInstalling(package_path); });

    if (IsContentOpen(data)) {
      ContentLogWarn("content: package already open; leaving the save untouched");
      return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
    }

    const bool is_saved_game = data.content_type == kernel::XContentType::kSavedGame;
    const bool had_contents =
        is_saved_game && SaveContentsOf(package_path) != SaveContentsState::kEmpty;
    bool package_removed = false;

    if (!had_contents) {
      std::error_code exists_ec;
      const bool package_exists = std::filesystem::exists(package_path, exists_ec);
      if (exists_ec) {
        ContentLogWarn("content: could not check package '{}': {}",
                       rex::string::PathToUTF8(package_path), exists_ec.message());
        return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
      }
      if (package_exists) {
        if (is_saved_game) {
          (void)detail::KeptCopyTestFault("delete:before_remove_empty_package");
          std::error_code remove_ec;
          if (detail::KeptCopyTestFault("delete:fail_remove_empty_package")) {
            remove_ec = std::make_error_code(std::errc::operation_not_permitted);
          } else {
            std::filesystem::remove_all(package_path, remove_ec);
          }
          std::error_code still_ec;
          const bool still_exists = std::filesystem::exists(package_path, still_ec);
          if (remove_ec || still_ec || still_exists) {
            ContentLogWarn("content: empty saved game folder '{}' could not be removed: {}",
                           rex::string::PathToUTF8(package_path),
                           remove_ec ? remove_ec.message() : "still present");
            return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
          }
          (void)detail::KeptCopyTestFault("delete:after_remove_empty_package");
        } else {
          std::error_code remove_ec;
          std::filesystem::remove_all(package_path, remove_ec);
          if (remove_ec || std::filesystem::status(package_path, remove_ec).type() !=
                               std::filesystem::file_type::not_found) {
            return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
          }
        }
        package_removed = true;
      }
    } else {
      const std::filesystem::path backup_path = BackupPathFor(package_path);
      const std::filesystem::path replaced_path = ReplacedBackupPathFor(backup_path);
      std::filesystem::path trash_dir;
      std::filesystem::path trash_copy;
      std::filesystem::path trash_aside;
      std::filesystem::path trash_save;

      bool slot_exists = false;
      bool aside_exists = false;
      if (!follow_up_delete) {
        const std::filesystem::path backup_root = BackupRootFor(package_path);
        std::error_code root_ec;
        const auto root_status = std::filesystem::status(backup_root, root_ec);
        if (root_ec && root_ec != std::errc::no_such_file_or_directory) {
          ContentLogWarn("content: could not check kept copy folder '{}': {}",
                         rex::string::PathToUTF8(backup_root), root_ec.message());
          return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
        }
        const bool backup_root_is_dir = !root_ec && std::filesystem::is_directory(root_status);
        if (backup_root_is_dir) {
          (void)detail::KeptCopyTestFault("delete:before_rename_kept_copy");
          std::error_code slot_ec;
          slot_exists = std::filesystem::exists(backup_path, slot_ec);
          if (slot_ec) {
            ContentLogWarn("content: could not check kept copy '{}': {}",
                           rex::string::PathToUTF8(backup_path), slot_ec.message());
            return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
          }
          std::error_code aside_ec;
          aside_exists = std::filesystem::exists(replaced_path, aside_ec);
          if (aside_ec) {
            ContentLogWarn("content: could not check old kept copy '{}': {}",
                           rex::string::PathToUTF8(replaced_path), aside_ec.message());
            return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
          }
        }
      }

      const auto prepare_trash = [&]() -> bool {
        if (!trash_dir.empty()) {
          return true;
        }
        trash_dir = NewDeletingDirFor(package_path);
        if (trash_dir.empty()) {
          return false;
        }
        trash_copy = trash_dir / "copy";
        trash_aside = trash_dir / "aside";
        trash_save = trash_dir / "save";
        return true;
      };
      bool moved_copy = false;
      bool moved_aside = false;
      if (slot_exists || aside_exists) {
        if (!prepare_trash()) {
          ContentLogError(
              "content: could not prepare deleted-copy trash for saved game '{}'; "
              "delete refused",
              rex::string::PathToUTF8(package_path));
          return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
        }
        if (slot_exists) {
          std::error_code rename_ec;
          if (!detail::KeptCopyTestFault("delete:fail_rename_kept_copy")) {
            std::filesystem::rename(backup_path, trash_copy, rename_ec);
          } else {
            rename_ec = std::make_error_code(std::errc::operation_not_permitted);
          }
          if (rename_ec) {
            ContentLogError("content: could not move kept copy '{}' aside; delete refused: {}",
                            rex::string::PathToUTF8(backup_path), rename_ec.message());
            CleanupEmptyTrashDir(trash_dir);
            return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
          }
          moved_copy = true;
        }
        if (aside_exists) {
          std::error_code rename_ec;
          if (!detail::KeptCopyTestFault("delete:fail_rename_kept_aside")) {
            std::filesystem::rename(replaced_path, trash_aside, rename_ec);
          } else {
            rename_ec = std::make_error_code(std::errc::operation_not_permitted);
          }
          if (rename_ec) {
            ContentLogError("content: could not move old kept copy '{}' aside; delete refused: {}",
                            rex::string::PathToUTF8(replaced_path), rename_ec.message());
            if (moved_copy) {
              std::error_code back_ec;
              std::filesystem::rename(trash_copy, backup_path, back_ec);
              if (back_ec) {
                ContentLogWarn("content: kept copy '{}' could not be moved back: {}",
                               rex::string::PathToUTF8(backup_path), back_ec.message());
              }
            }
            CleanupEmptyTrashDir(trash_dir);
            return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
          }
          moved_aside = true;
        }
        (void)detail::KeptCopyTestFault("delete:after_rename_kept_copy");
      }

      const auto rollback_copies = [&]() {
        if (moved_aside) {
          std::error_code back_ec;
          std::filesystem::rename(trash_aside, replaced_path, back_ec);
          if (back_ec) {
            ContentLogWarn("content: old kept copy '{}' could not be moved back: {}",
                           rex::string::PathToUTF8(replaced_path), back_ec.message());
          }
        }
        if (moved_copy) {
          std::error_code back_ec;
          std::filesystem::rename(trash_copy, backup_path, back_ec);
          if (back_ec) {
            ContentLogWarn("content: kept copy '{}' could not be moved back: {}",
                           rex::string::PathToUTF8(backup_path), back_ec.message());
          }
        }
        CleanupEmptyTrashDir(trash_dir);
      };

      if (!prepare_trash()) {
        if (!follow_up_delete) {
          ContentLogError(
              "content: could not prepare deleted-save trash for saved game '{}'; delete refused",
              rex::string::PathToUTF8(package_path));
          CleanupEmptyTrashDir(trash_dir);
          return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
        }
        if (in_place) {
          *in_place = true;
          return Ok();
        }
        ContentLogWarn(
            "content: could not prepare deleted-save trash for saved game '{}'; "
            "removing it in place",
            rex::string::PathToUTF8(package_path));
        std::error_code remove_ec;
        std::filesystem::remove_all(package_path, remove_ec);
        std::error_code check_ec;
        if (remove_ec || std::filesystem::exists(package_path, check_ec) || check_ec) {
          ContentLogError("content: could not remove saved game '{}' in place: {}",
                          rex::string::PathToUTF8(package_path),
                          remove_ec ? remove_ec.message() : "still present");
          return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
        }
        package_removed = true;
      } else {
        (void)detail::KeptCopyTestFault("delete:before_rename_save");
        std::error_code save_rename_ec;
        if (!detail::KeptCopyTestFault("delete:fail_rename_save")) {
          std::filesystem::rename(package_path, trash_save, save_rename_ec);
        } else {
          save_rename_ec = std::make_error_code(std::errc::operation_not_permitted);
        }
        if (save_rename_ec) {
          if (follow_up_delete && in_place) {
            CleanupEmptyTrashDir(trash_dir);
            *in_place = true;
            return Ok();
          }
          ContentLogError("content: could not move saved game '{}' aside; delete refused: {}",
                          rex::string::PathToUTF8(package_path), save_rename_ec.message());
          rollback_copies();
          return Err(kernel::XResultError(kernel::X_ERROR_ACCESS_DENIED));
        }
        package_removed = true;
        (void)detail::KeptCopyTestFault("delete:after_rename_save");
        CleanupBackupMarker(backup_path);

        (void)detail::KeptCopyTestFault("delete:before_remove_asides");
        if (moved_copy) {
          const std::error_code remove_ec = RemoveTree(trash_copy);
          if (remove_ec) {
            ContentLogWarn(
                "content: deleted kept copy '{}' was left in the trash and will be cleaned later: "
                "{}",
                rex::string::PathToUTF8(trash_copy), remove_ec.message());
          }
        }
        if (moved_aside) {
          const std::error_code remove_ec = RemoveTree(trash_aside);
          if (remove_ec) {
            ContentLogWarn(
                "content: old kept copy '{}' was left in the trash and will be cleaned later: {}",
                rex::string::PathToUTF8(trash_aside), remove_ec.message());
          }
        }
        {
          const std::error_code remove_ec = RemoveTree(trash_save);
          if (remove_ec) {
            ContentLogWarn(
                "content: deleted saved game '{}' was left in the trash and will be cleaned later: "
                "{}",
                rex::string::PathToUTF8(trash_save), remove_ec.message());
          }
        }
        (void)detail::KeptCopyTestFault("delete:after_remove_asides");
        CleanupEmptyTrashDir(trash_dir);
      }
    }

    std::error_code ec2;
    bool header_removed = std::filesystem::remove(header_path, ec2);
    std::filesystem::remove(manifest_path, ec2);

    std::vector<EnableEntry>& entries = LoadEnableEntriesLocked(warnings);
    const std::string file_name = data.GetFileName();
    if (std::erase_if(entries, [&](const EnableEntry& entry) {
          return entry.title_id == title_id && entry.content_type == data.content_type &&
                 entry.file_name == file_name;
        }) != 0) {
      SaveEnableEntriesLocked(warnings);
    }

    if (!had_contents) {
      if (is_saved_game) {
        // Clearing an empty package never touches the kept copy or its entry.
        std::erase_if(kept_backups_, [&](const KeptBackup& kept) {
          return IsSamePackage(kept.package_path, package_path);
        });
      }
    } else if (!follow_up_delete) {
      std::erase_if(kept_backups_, [&](const KeptBackup& kept) {
        return IsSamePackage(kept.package_path, package_path);
      });
    }

    if (!package_removed && !header_removed) {
      return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }
    delete_done = true;
  }
  NotifyContentChanged();
  return Ok();
}

std::filesystem::path ContentManager::ResolveGameUserContentPath() {
  auto title_id = std::format("{:08X}", this->GetTitleID());
  auto user_name = rex::string::to_path(UserProfile::SanitizeName(user_profile_.GetName()));

  // Per game per profile data location: content_root/title_id/profile/user_name
  std::filesystem::path path = root_path_ / title_id / kGameUserContentDirName / user_name;
  MigrateGameUserContentPath(path);
  return path;
}

void ContentManager::MigrateGameUserContentPath(const std::filesystem::path& current_path) {
  std::error_code ec;
  if (std::filesystem::exists(current_path, ec)) {
    return;
  }

  // Candidates, in order: the name recorded in the marker file, then the default name used before
  // profile names were selectable.
  const std::filesystem::path profile_root = current_path.parent_path();
  for (const std::string& candidate :
       {previous_dir_name_, std::string(UserProfile::kDefaultName)}) {
    if (candidate.empty()) {
      continue;
    }
    const std::filesystem::path source = profile_root / rex::string::to_path(candidate);
    if (source == current_path || !std::filesystem::exists(source, ec)) {
      continue;
    }
    std::filesystem::create_directories(profile_root, ec);
    std::filesystem::rename(source, current_path, ec);
    if (ec) {
      REXSYS_ERROR("Failed to migrate profile settings '{}' -> '{}': {}",
                   rex::string::PathToUTF8(source), rex::string::PathToUTF8(current_path),
                   ec.message());
    } else {
      REXSYS_INFO("Migrated profile settings directory '{}' -> '{}'",
                  rex::string::PathToUTF8(source), rex::string::PathToUTF8(current_path));
      return;
    }
  }
}

void ContentManager::KeepContentBackup(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) {
  KeepContentBackup(xuid, data, {});
}

void ContentManager::KeepContentBackup(u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data,
                                       const std::filesystem::path& stage) {
  if (data.content_type != kernel::XContentType::kSavedGame) {
    return;
  }
  // The paths first: resolving the running title takes the object table's locks, which the leaf
  // mutex must not be held across.
  const std::filesystem::path package_path = ResolvePackagePath(xuid, data);
  const std::filesystem::path backup_path = BackupPathFor(package_path);

  std::vector<DeferredLogEntry> logs;
  {
    ScopedLogBuffer buffer(logs);
    std::lock_guard lock(mutex_);
    if (IsContentOpen(data)) {
      return;  // DeleteContent refuses it as well
    }
    std::error_code package_ec;
    const bool package_exists = std::filesystem::exists(package_path, package_ec);
    if (backup_path.empty() || package_ec || !package_exists) {
      return;
    }
    const std::string name = rex::string::PathToUTF8(package_path.filename());

    // An empty package is not a save; the caller's delete of it leaves the kept copy untouched.
    if (SaveContentsOf(package_path) == SaveContentsState::kEmpty) {
      ContentLogWarn("content: saved game '{}' has no save contents; keeping no copy of it", name);
      return;
    }

    const std::filesystem::path replaced_path = ReplacedBackupPathFor(backup_path);
    const auto track_rewrite = [&](bool package_left) {
      if (!stage.empty()) {
        return;  // The failed move already registered this rewrite.
      }
      std::erase_if(kept_backups_, [&](const KeptBackup& kept) {
        return IsSamePackage(kept.package_path, package_path);
      });
      kept_backups_.push_back({package_path, backup_path, package_left});
    };

    bool old_moved_aside = false;
    const SaveContentsState old_state = SaveContentsOf(backup_path);
    if (old_state != SaveContentsState::kEmpty) {
      (void)detail::KeptCopyTestFault("keep:before_rename_old_aside");
      std::error_code aside_ec;
      const bool stale_aside = std::filesystem::exists(replaced_path, aside_ec);
      if (aside_ec) {
        ContentLogWarn("content: could not check old kept copy aside '{}': {}",
                       rex::string::PathToUTF8(replaced_path), aside_ec.message());
        track_rewrite(true);
        return;
      }
      if (stale_aside) {
        bool cleared = false;
        if (!detail::KeptCopyTestFault("keep:fail_remove_stale_aside")) {
          std::error_code remove_ec;
          std::filesystem::remove_all(replaced_path, remove_ec);
          std::error_code exists_ec;
          cleared = !std::filesystem::exists(replaced_path, exists_ec) && !exists_ec;
        }
        if (!cleared) {
          ContentLogWarn(
              "content: old kept copy aside '{}' could not be cleared; keeping the old copy and "
              "not keeping a new one",
              rex::string::PathToUTF8(replaced_path));
          track_rewrite(true);
          return;
        }
      }
      std::error_code rename_ec;
      if (!detail::KeptCopyTestFault("keep:fail_rename_old_aside")) {
        std::filesystem::rename(backup_path, replaced_path, rename_ec);
      } else {
        rename_ec = std::make_error_code(std::errc::operation_not_permitted);
      }
      if (rename_ec) {
        ContentLogWarn(
            "content: kept copy '{}' of saved game '{}' could not be moved aside; keeping the old "
            "copy and not keeping a new one: {}",
            rex::string::PathToUTF8(backup_path), name, rename_ec.message());
        track_rewrite(true);
        return;
      }
      old_moved_aside = true;
      (void)detail::KeptCopyTestFault("keep:after_rename_old_aside");
    } else {
      std::error_code slot_ec;
      const bool empty_slot = std::filesystem::exists(backup_path, slot_ec);
      if (empty_slot && !slot_ec) {
        std::error_code remove_ec;
        if (detail::KeptCopyTestFault("keep:fail_remove_empty_slot")) {
          remove_ec = std::make_error_code(std::errc::operation_not_permitted);
        } else {
          std::filesystem::remove_all(backup_path, remove_ec);
        }
        std::error_code still_ec;
        if (remove_ec || std::filesystem::exists(backup_path, still_ec) || still_ec) {
          ContentLogWarn("content: empty kept copy '{}' could not be removed: {}",
                         rex::string::PathToUTF8(backup_path),
                         remove_ec ? remove_ec.message() : "still present");
          track_rewrite(true);
          return;
        }
      }
      const SaveContentsState aside_state = SaveContentsOf(replaced_path);
      if (aside_state != SaveContentsState::kEmpty) {
        // A complete old-copy aside left by an interrupted swap is the old copy.
        old_moved_aside = true;
      } else {
        std::error_code aside_exists_ec;
        if (std::filesystem::exists(replaced_path, aside_exists_ec) && !aside_exists_ec) {
          std::error_code remove_ec;
          std::filesystem::remove_all(replaced_path, remove_ec);
        }
      }
    }

    // The slot's parent folder exists before the first rename, so the first copy is a rename too.
    std::error_code parent_ec;
    if (detail::KeptCopyTestFault("keep:fail_create_slot_folder")) {
      parent_ec = std::make_error_code(std::errc::operation_not_permitted);
    } else {
      std::filesystem::create_directories(backup_path.parent_path(), parent_ec);
    }
    bool installed = false;
    std::error_code install_ec;
    if (parent_ec) {
      install_ec = parent_ec;
    } else if (!stage.empty()) {
      std::filesystem::rename(stage, backup_path, install_ec);
      installed = !install_ec;
    } else {
      (void)detail::KeptCopyTestFault("keep:before_rename_package");
      if (!detail::KeptCopyTestFault("keep:fail_rename_package")) {
        std::filesystem::rename(package_path, backup_path, install_ec);
        installed = !install_ec;
      } else {
        install_ec = std::make_error_code(std::errc::operation_not_permitted);
      }
    }
    if (!installed) {
      ContentLogWarn(
          "content: saved game '{}' could not be installed in its kept copy slot '{}': {}; "
          "backup attempt failed",
          name, rex::string::PathToUTF8(backup_path), install_ec.message());
      if (old_moved_aside) {
        (void)detail::KeptCopyTestFault("keep:before_restore_old_aside");
        std::error_code restore_ec;
        if (!detail::KeptCopyTestFault("keep:fail_restore_old_aside")) {
          std::filesystem::rename(replaced_path, backup_path, restore_ec);
        } else {
          restore_ec = std::make_error_code(std::errc::operation_not_permitted);
        }
        if (restore_ec) {
          ContentLogWarn(
              "content: old kept copy '{}' could not be moved back to '{}': {}; it stays as '{}'",
              rex::string::PathToUTF8(replaced_path), rex::string::PathToUTF8(backup_path),
              restore_ec.message(), rex::string::PathToUTF8(replaced_path));
        } else {
          (void)detail::KeptCopyTestFault("keep:after_restore_old_aside");
        }
      }
      track_rewrite(true);
      return;
    }
    (void)detail::KeptCopyTestFault("keep:after_rename_package");
    if (old_moved_aside) {
      (void)detail::KeptCopyTestFault("keep:before_aside_cleanup");
      std::error_code remove_ec;
      std::filesystem::remove_all(replaced_path, remove_ec);
      std::error_code exists_ec;
      const bool still_exists = std::filesystem::exists(replaced_path, exists_ec);
      if (remove_ec || exists_ec || still_exists) {
        ContentLogWarn(
            "content: old kept copy '{}' of saved game '{}' was left aside; it will be cleaned on "
            "a later start: {}",
            rex::string::PathToUTF8(replaced_path), name,
            remove_ec ? remove_ec.message() : "still present");
      }
      (void)detail::KeptCopyTestFault("keep:after_aside_cleanup");
    }
    CleanupBackupMarker(backup_path);
    track_rewrite(false);
    ContentLogInfo("content: saved game '{}' previous contents are kept as its backup", name);
  }
}

bool ContentManager::HasUnclosedBackups() const {
  std::lock_guard lock(mutex_);
  return !kept_backups_.empty();
}

void ContentManager::FinishKeptBackup(const std::filesystem::path& package_path) {
  std::vector<DeferredLogEntry> logs;
  {
    ScopedLogBuffer buffer(logs);
    std::lock_guard lock(mutex_);
    const auto kept = std::ranges::find_if(kept_backups_, [&](const KeptBackup& candidate) {
      return IsSamePackage(candidate.package_path, package_path);
    });
    if (kept == kept_backups_.end()) {
      return;
    }
    const std::filesystem::path backup_path = kept->backup_path;
    kept_backups_.erase(kept);
    CleanupBackupMarker(backup_path);
    if (HasSaveContents(package_path)) {
      ContentLogInfo("content: saved game '{}' closed",
                     rex::string::PathToUTF8(package_path.filename()));
    }
  }
}

void ContentManager::RestoreInterruptedSaves() {
  // content_root/xuid/title_id/Backups/content_type/name
  // The first level is whatever the profile's content directory is called: its name now, a hex XUID
  // from before profiles were named, or the name a rename is about to move away from.
  for (const std::filesystem::path& xuid_dir : Subdirectories(root_path_)) {
    for (const std::filesystem::path& title_dir : Subdirectories(xuid_dir)) {
      if (!IsHexName(title_dir.filename(), 8)) {
        continue;
      }
      const std::filesystem::path backup_dir =
          rex::platform::ResolveEntryCase(title_dir, kGameContentBackupDirName);
      CleanupDeletingTrash(backup_dir);
      for (const std::filesystem::path& type_dir : Subdirectories(backup_dir)) {
        if (rex::string::utf8_equal_case(rex::string::PathToUTF8(type_dir.filename()),
                                         kDeletingDirName)) {
          continue;
        }
        RestoreInterruptedSavesInTypeDir(type_dir);
      }
    }
  }
}

std::unique_ptr<ContentPackage> ContentManager::DetachPackage(const std::string_view root_name) {
  std::lock_guard lock(mutex_);
  auto it = open_packages_.find(string::StringKeyIgnoreCase(root_name));
  if (it == open_packages_.end()) {
    return nullptr;
  }
  std::unique_ptr<ContentPackage> package = std::move(it->second);
  open_packages_.erase(it);
  return package;
}

void ContentManager::WaitForInstall(const std::filesystem::path& install_path) const {
  std::unique_lock lock(mutex_);
  install_done_.wait(lock, [&] { return !IsInstalling(install_path); });
}

void ContentManager::WaitForInstalls() const {
  std::unique_lock lock(mutex_);
  install_done_.wait(lock, [&] { return installing_.empty(); });
}

bool ContentManager::IsInstalling(const std::filesystem::path& install_path) const {
  return std::ranges::find(installing_, install_path) != installing_.end();
}

bool ContentManager::IsContentOpen(const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  return std::any_of(open_packages_.cbegin(), open_packages_.cend(), [&data](const auto& content) {
    return data == content.second->GetPackageContentData();
  });
}

void ContentManager::CloseOpenedFilesFromContent(const std::string_view root_name) {
  const std::optional<std::string> resolved_path =
      title_.file_system.FindLink(std::string(root_name) + ':');
  if (!resolved_path || resolved_path->empty()) {
    return;
  }

  const auto is_separator = [](char c) { return c == '\\' || c == '/'; };
  const std::string_view root = *resolved_path;
  const std::vector<kernel::Pinned<kernel::IOpenedFile>> all_files_handles =
      title_.objects.All<kernel::IOpenedFile>();
  for (const kernel::Pinned<kernel::IOpenedFile>& file : all_files_handles) {
    const std::string file_path = file->GetAbsolutePath();
    if (!rex::string::utf8_starts_with_case(file_path, root)) {
      continue;
    }
    const std::string_view rest = std::string_view(file_path).substr(root.size());
    if (rest.empty() || is_separator(rest.front()) || is_separator(root.back())) {
      if (file.GetHandle()) {
        kernel::CloseOwned(title_.objects, file.GetHandle());
      }
    }
  }
}

Result<u32> ContentManager::GetContentDeviceID(const std::string_view root_name) const {
  std::lock_guard lock(mutex_);
  auto it = open_packages_.find(string::StringKeyIgnoreCase(root_name));
  if (it == open_packages_.end()) {
    return Err<u32>(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
  }
  return it->second->GetPackageContentData().device_id;
}

u32 ContentManager::GetTitleID() const {
  auto module =
      title_.objects.Get<kernel::ILoadedModule>(title_.modules.GetExecutable().value_or(0));
  if (!module) {
    // No executable is loaded (a headless host or a test), so there is no title to report.
    return 0;
  }

  kernel::XEXOptExecutionInfo* exec_info = 0;
  module->OptHeader(kernel::kXEXHeaderExecutionInfo, &exec_info);

  if (exec_info) {
    return exec_info->title_id;
  }

  return 0;
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> ContentManager::GetTitleXDBF() const {
  auto module =
      title_.objects.Get<kernel::ILoadedModule>(title_.modules.GetExecutable().value_or(0));
  if (!module) {
    // No executable is loaded, so there is no title database: hand back an empty one.
    return title_.file_system_factory.OpenXDBF(nullptr, 0);
  }
  return GetModuleXDBF(*module);
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> ContentManager::GetModuleXDBF(
    const kernel::ILoadedModule& exec_module) const {
  u32 resource_data = 0;
  u32 resource_size = 0;
  if (kernel::XSUCCEEDED(exec_module.GetSection(std::format("{:08X}", exec_module.GetTitleID()),
                                                &resource_data, &resource_size))) {
    return title_.file_system_factory.OpenXDBF(title_.membase.TranslateVirtual(resource_data),
                                               resource_size);
  }
  return title_.file_system_factory.OpenXDBF(nullptr, resource_size);
}

}  // namespace rex::xam
