/**
 * @file        tests/unit/xam/content_manager_test.cpp
 *
 * @brief       Unit tests for the kept copy of a saved game that is being rewritten.
 *
 * A saved game's previous contents live in Backups/<content type>/<name> beside its package.
 * A kept copy is put back at the next start only when the save itself is missing; an existing
 * save is never replaced. The tests arrange a restart by snapshotting the content folder and
 * starting a new runtime over it.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "rex_test.h"

#include <rex/filesystem/file_system.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/content.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/user_profile.h>

#include "kernel/kernel_fixture.h"
#include "kernel/title_state.h"
#include "xam/content_manager.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

namespace fs = std::filesystem;
using rex::kernel::StateOf;
using rex::kernel::XCONTENT_AGGREGATE_DATA;
using rex::kernel::XContentType;

constexpr rex::u32 kTitleId = 0x545407F8;
constexpr std::string_view kTitleDir = "545407F8";
constexpr std::string_view kSavedGameDir = "00000001";
constexpr std::string_view kMarketplaceDir = "00000002";
constexpr std::string_view kSaveName = "mc4.sav";

XCONTENT_AGGREGATE_DATA MakeData(XContentType type, std::string_view name, rex::u64 xuid) {
  XCONTENT_AGGREGATE_DATA data{};
  data.device_id = 1;
  data.content_type = type;
  data.SetFileName(name);
  data.xuid = xuid;
  data.title_id = kTitleId;
  return data;
}

// content_root/<profile dir>/title_id/content_type/name
fs::path PackagePath(const fs::path& root, std::string_view profile_dir, std::string_view type,
                     std::string_view name) {
  return root / rex::string::to_path(profile_dir) / kTitleDir / type / rex::string::to_path(name);
}

// content_root/<profile dir>/title_id/Backups/content_type/name
fs::path BackupPath(const fs::path& root, std::string_view profile_dir, std::string_view type,
                    std::string_view name) {
  return root / rex::string::to_path(profile_dir) / kTitleDir / "Backups" / type /
         rex::string::to_path(name);
}

fs::path MarkerOf(const fs::path& backup) {
  return fs::path(backup.string() + ".inprogress");
}

fs::path ReplacedMarkerOf(const fs::path& backup) {
  return fs::path(backup.string() + ".replaced");
}

fs::path TrashRootPath(const fs::path& root, std::string_view profile_dir,
                       std::string_view type = kSavedGameDir) {
  return root / rex::string::to_path(profile_dir) / kTitleDir / "Backups" / ".deleting" / type;
}

std::vector<fs::path> TrashSerialDirs(const fs::path& root, std::string_view profile_dir) {
  std::vector<fs::path> result;
  const auto trash = TrashRootPath(root, profile_dir);
  std::error_code ec;
  for (fs::directory_iterator it(trash, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code type_ec;
    if (it->is_directory(type_ec) && !type_ec) {
      result.push_back(it->path());
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}

bool HasTrashEntry(const fs::path& root, std::string_view profile_dir, std::string_view kind) {
  for (const auto& serial : TrashSerialDirs(root, profile_dir)) {
    if (fs::exists(serial / kind)) {
      return true;
    }
  }
  return false;
}

// The directory the content of every profile was filed under before profiles were named.
std::string LegacyProfileDir() {
  return std::format("{:016X}", rex::xam::UserProfile::kLegacyXuid);
}

void WriteSave(const fs::path& package, std::string_view content) {
  fs::create_directories(package);
  std::ofstream file(package / kSaveName, std::ios::binary);
  REQUIRE(file);
  file << content;
}

void WriteSaveFiles(const fs::path& package,
                    std::initializer_list<std::pair<std::string_view, std::string_view>> files) {
  fs::create_directories(package);
  for (const auto& [name, content] : files) {
    std::ofstream file(package / rex::string::to_path(name), std::ios::binary);
    REQUIRE(file);
    file << content;
  }
}

std::string ReadFileContents(const fs::path& package, std::string_view name) {
  std::ifstream file(package / rex::string::to_path(name), std::ios::binary);
  REQUIRE(file);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::pair<std::string, std::string> ReadPair(const fs::path& package) {
  return {ReadFileContents(package, "a.sav"), ReadFileContents(package, "b.sav")};
}

std::string ReadSave(const fs::path& package) {
  std::ifstream file(package / kSaveName, std::ios::binary);
  REQUIRE(file);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void WriteMarker(const fs::path& backup) {
  std::ofstream marker(MarkerOf(backup), std::ios::binary);
  REQUIRE(marker);
}

fs::path SnapshotPath() {
  static std::atomic<int> serial{0};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path path = fs::temp_directory_path() /
                        std::format("rexglue_save_simple_{}_{}", stamp, serial.fetch_add(1));
  std::error_code ec;
  fs::remove_all(path, ec);
  return path;
}

void SetWritable(const fs::path& path) {
#if defined(_WIN32)
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes != INVALID_FILE_ATTRIBUTES) {
    SetFileAttributesW(path.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY);
  }
#else
  std::error_code ec;
  fs::permissions(path, fs::perms::owner_write, fs::perm_options::add, ec);
#endif
}

#if defined(_WIN32)
void SetReadOnly(const fs::path& path) {
  const DWORD attributes = GetFileAttributesW(path.c_str());
  REQUIRE(attributes != INVALID_FILE_ATTRIBUTES);
  REQUIRE(SetFileAttributesW(path.c_str(), attributes | FILE_ATTRIBUTE_READONLY));
}
#endif

void CopyContents(const fs::path& from, const fs::path& to) {
  std::error_code ec;
  if (!fs::exists(from, ec) || ec) {
    return;
  }
  fs::create_directories(to);
  SetWritable(to);
  for (fs::recursive_directory_iterator it(from, fs::directory_options::skip_permission_denied, ec),
       end;
       !ec && it != end; it.increment(ec)) {
    const fs::path copied = to / it->path().lexically_relative(from);
    std::error_code type_ec;
    if (it->is_directory(type_ec) && !type_ec) {
      fs::create_directories(copied);
    } else if (it->is_regular_file(type_ec) && !type_ec) {
      fs::create_directories(copied.parent_path());
      fs::copy_file(it->path(), copied, fs::copy_options::overwrite_existing);
    } else {
      continue;
    }
    SetWritable(copied);
  }
  SetWritable(to);
}

void RemoveAllForce(const fs::path& path) {
  std::error_code ec;
  if (!fs::exists(path, ec) || ec) {
    return;
  }
  for (fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, ec),
       end;
       !ec && it != end; it.increment(ec)) {
    SetWritable(it->path());
  }
  SetWritable(path);
  fs::remove_all(path, ec);
}

// Holds a file open without FILE_SHARE_DELETE (a sharing violation on remove on Windows).
class HeldOpenFile {
 public:
  explicit HeldOpenFile(const fs::path& path) {
#if defined(_WIN32)
    handle_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(handle_ != INVALID_HANDLE_VALUE);
#else
    (void)path;
#endif
  }
#if defined(_WIN32)
  HANDLE Get() const { return handle_; }
#endif
  ~HeldOpenFile() { Close(); }
  HeldOpenFile(const HeldOpenFile&) = delete;
  HeldOpenFile& operator=(const HeldOpenFile&) = delete;
  void Close() {
#if defined(_WIN32)
    if (handle_ != INVALID_HANDLE_VALUE) {
      CloseHandle(handle_);
    }
    handle_ = INVALID_HANDLE_VALUE;
#endif
  }

 private:
#if defined(_WIN32)
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#endif
};

// Holds a folder open without FILE_SHARE_DELETE (a sharing violation on rename/remove on Windows).
class HeldOpenFolder {
 public:
  explicit HeldOpenFolder(const fs::path& path) {
#if defined(_WIN32)
    handle_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    REQUIRE(handle_ != INVALID_HANDLE_VALUE);
#else
    (void)path;
#endif
  }
  ~HeldOpenFolder() { Close(); }
  HeldOpenFolder(const HeldOpenFolder&) = delete;
  HeldOpenFolder& operator=(const HeldOpenFolder&) = delete;
  void Close() {
#if defined(_WIN32)
    if (handle_ != INVALID_HANDLE_VALUE) {
      CloseHandle(handle_);
    }
    handle_ = INVALID_HANDLE_VALUE;
#endif
  }

 private:
#if defined(_WIN32)
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#endif
};

struct KillTest {};

class TestHookGuard {
 public:
  explicit TestHookGuard(rex::xam::detail::KeptCopyTestHook hook) {
    rex::xam::detail::SetKeptCopyTestHook(std::move(hook));
  }
  ~TestHookGuard() { rex::xam::detail::SetKeptCopyTestHook({}); }
  TestHookGuard(const TestHookGuard&) = delete;
  TestHookGuard& operator=(const TestHookGuard&) = delete;
};

u32 CreateAlways(Caller& c, std::string_view package_name = kSaveName,
                 std::string_view root_name = "save") {
  const u32 data = c.Alloc(sizeof(XCONTENT_AGGREGATE_DATA));
  auto* host =
      StateOf(c.GetRuntime()).GetAddressSpace()->TranslateVirtual<XCONTENT_AGGREGATE_DATA*>(data);
  std::memset(static_cast<void*>(host), 0, sizeof(XCONTENT_AGGREGATE_DATA));
  host->device_id = 1;
  host->content_type = XContentType::kSavedGame;
  host->SetFileName(package_name);
  host->xuid = c.GetRuntime().GetUserProfile().GetXUID();
  host->title_id = kTitleId;
  const u32 root = c.AllocString(root_name);
  return c.XAM("XamContentCreateInternal", {root, data, 2, 0, 0, 0, 0, 0});
}

bool RewriteSave(Caller& c, const fs::path& package, const XCONTENT_AGGREGATE_DATA& data,
                 std::string_view content, std::string_view root_name = "save") {
  auto& manager = c.GetRuntime().GetContentManager();
  const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
  manager.KeepContentBackup(xuid, data);
  if (manager.HasContent(xuid, data)) {
    if (!manager.DeleteContent(xuid, data)) {
      return false;
    }
  }
  if (!manager.CreateContent(root_name, xuid, data)) {
    return false;
  }
  WriteSave(package, content);
  return manager.CloseContent(root_name).has_value();
}

std::vector<fs::path> BackupEntries(const fs::path& type_dir) {
  std::vector<fs::path> result;
  std::error_code ec;
  for (fs::directory_iterator it(type_dir, ec), end; !ec && it != end; it.increment(ec)) {
    result.push_back(it->path());
  }
  std::sort(result.begin(), result.end());
  return result;
}

bool HasEvent(const std::vector<std::string>& events, std::string_view name) {
  return std::find(events.begin(), events.end(), name) != events.end();
}

}  // namespace

REX_TEST_CASE("a finished rewrite keeps its copy and a restart restores nothing",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "old save");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      REQUIRE(RewriteSave(c, package, data, "new save"));
      CHECK(ReadSave(package) == "new save");
      CHECK(ReadSave(backup) == "old save");
      CHECK_FALSE(fs::exists(MarkerOf(backup)));
      CHECK_FALSE(fs::exists(ReplacedMarkerOf(backup)));
      CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(package) == "new save");
    CHECK(ReadSave(backup) == "old save");
    CHECK_FALSE(manager.HasUnclosedBackups());
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a missing save is restored from its kept copy", "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    const auto plain = BackupPath(root, legacy, kSavedGameDir, "plain.sav");
    WriteSave(plain, "plain old save");
    fs::create_directories(PackagePath(root, legacy, kSavedGameDir, "plain.sav"));
    const auto marked = BackupPath(root, legacy, kSavedGameDir, "marked.sav");
    WriteSave(marked, "marked old save");
    WriteMarker(marked);
    fs::create_directories(PackagePath(root, legacy, kSavedGameDir, "marked.sav"));
    const auto thumb = BackupPath(root, legacy, kSavedGameDir, "thumb.sav");
    WriteSave(thumb, "thumb old save");
    const auto thumb_package = PackagePath(root, legacy, kSavedGameDir, "thumb.sav");
    fs::create_directories(thumb_package);
    std::ofstream(thumb_package / "__thumbnail.png", std::ios::binary) << "thumbnail";
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const std::string profile = manager.ProfileDirName(xuid);
    const auto plain = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "plain.sav");
    const auto marked = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "marked.sav");
    const auto thumb = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "thumb.sav");
    CHECK(ReadSave(plain) == "plain old save");
    CHECK(ReadSave(marked) == "marked old save");
    CHECK(ReadSave(thumb) == "thumb old save");
    CHECK_FALSE(fs::exists(thumb / "__thumbnail.png"));
    CHECK_FALSE(fs::exists(BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "plain.sav")));
    CHECK_FALSE(fs::exists(BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "marked.sav")));
    CHECK_FALSE(fs::exists(BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "thumb.sav")));
  });
}

REX_TEST_CASE("a partial save is left alone and its kept copy stays", "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "new sa");
    const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
    WriteSave(backup, "old save");
    WriteMarker(backup);
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const std::string profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(ReadSave(package) == "new sa");
    CHECK(ReadSave(backup) == "old save");
    CHECK_FALSE(fs::exists(MarkerOf(backup)));
    CHECK_FALSE(manager.HasUnclosedBackups());
  });
}

REX_TEST_CASE("only saved games are kept aside, and only when they exist", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const std::string profile = manager.ProfileDirName(xuid);
    const auto dlc = MakeData(XContentType::kMarketplaceContent, "pack", xuid);
    const auto dlc_package = PackagePath(fixture.GetRoot(), profile, kMarketplaceDir, "pack");
    WriteSave(dlc_package, "dlc");
    manager.KeepContentBackup(xuid, dlc);
    CHECK(fs::exists(dlc_package));
    CHECK(ReadSave(dlc_package) == "dlc");
    CHECK_FALSE(fs::exists(BackupPath(fixture.GetRoot(), profile, kMarketplaceDir, "pack")));
    manager.KeepContentBackup(xuid, MakeData(XContentType::kSavedGame, "missing.sav", xuid));
    CHECK_FALSE(manager.HasUnclosedBackups());
    CHECK_FALSE(
        fs::exists(fixture.GetRoot() / rex::string::to_path(profile) / kTitleDir / "Backups"));
  });
}

REX_TEST_CASE("deleting a save removes its kept copy and it never comes back", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "current save");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      WriteSave(backup, "old save");
      WriteMarker(backup);
      REQUIRE(manager.DeleteContent(xuid, data));
      CHECK_FALSE(fs::exists(package));
      CHECK_FALSE(fs::exists(backup));
      CHECK_FALSE(fs::exists(MarkerOf(backup)));
      CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK_FALSE(manager.HasContent(xuid, data));
    CHECK_FALSE(fs::exists(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
    CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
    CHECK_FALSE(fs::exists(TrashRootPath(next.GetRoot(), profile)));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("deleting a save whose kept copy is held refuses and changes nothing",
              "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "current save");
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    const std::string profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    WriteSave(backup, "old save");
    WriteMarker(backup);
#if defined(_WIN32)
    std::unique_ptr<HeldOpenFile> held;
    held = std::make_unique<HeldOpenFile>(backup / kSaveName);
    CHECK_FALSE(manager.DeleteContent(xuid, data).has_value());
    CHECK(fs::exists(package));
    CHECK(ReadSave(package) == "current save");
    CHECK(fs::exists(backup));
    CHECK(ReadSave(backup) == "old save");
    CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
    held.reset();
#endif
    REQUIRE(manager.DeleteContent(xuid, data));
    CHECK_FALSE(fs::exists(package));
    CHECK_FALSE(fs::exists(backup));
    CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
  });
}

REX_TEST_CASE("a two-file save and copy stay whole when a file or folder is held for delete",
              "[xam][content]") {
  for (int target = 0; target < 4; ++target) {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSaveFiles(PackagePath(root, legacy, kSavedGameDir, kSaveName),
                     {{"a.sav", "current a"}, {"b.sav", "current b"}});
      const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
      WriteSaveFiles(backup, {{"a.sav", "old a"}, {"b.sav", "old b"}});
      WriteMarker(backup);
    });
    fixture.RunOnGuestThread([&fixture, target](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      const std::string profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      std::unique_ptr<HeldOpenFile> held_file;
      std::unique_ptr<HeldOpenFolder> held_folder;
      if (target == 0) {
        held_file = std::make_unique<HeldOpenFile>(package / "b.sav");
      } else if (target == 1) {
        held_folder = std::make_unique<HeldOpenFolder>(package);
      } else if (target == 2) {
        held_file = std::make_unique<HeldOpenFile>(backup / "b.sav");
      } else {
        held_folder = std::make_unique<HeldOpenFolder>(backup);
      }
      const auto result = manager.DeleteContent(xuid, data);
#if defined(_WIN32)
      CHECK_FALSE(result.has_value());
      REQUIRE(fs::exists(package));
      CHECK(ReadPair(package) == std::pair<std::string, std::string>("current a", "current b"));
      REQUIRE(fs::exists(backup));
      CHECK(ReadPair(backup) == std::pair<std::string, std::string>("old a", "old b"));
      CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
#else
      CHECK(result.has_value());
      CHECK_FALSE(fs::exists(package));
      CHECK_FALSE(fs::exists(backup));
#endif
    });
  }
}

REX_TEST_CASE("leftover marker and copy beside an existing save leave the save alone",
              "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "latest");
    const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
    WriteSave(backup, "older");
    WriteMarker(backup);
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const std::string profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(ReadSave(package) == "latest");
    CHECK(ReadSave(backup) == "older");
    CHECK_FALSE(fs::exists(MarkerOf(backup)));
  });
}

REX_TEST_CASE("an unremovable leftover marker beside an existing save changes nothing",
              "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "latest");
    const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
    WriteSave(backup, "older");
    const auto marker = MarkerOf(backup);
    fs::create_directories(marker);
    std::ofstream(marker / "held", std::ios::binary) << "held";
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const std::string profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(ReadSave(package) == "latest");
    CHECK(ReadSave(backup) == "older");
    CHECK(fs::is_directory(MarkerOf(backup)));
  });
}

REX_TEST_CASE("an empty or zero-length kept copy is never restored", "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    const auto empty = BackupPath(root, legacy, kSavedGameDir, "empty.sav");
    fs::create_directories(empty);
    WriteMarker(empty);
    const auto zero = BackupPath(root, legacy, kSavedGameDir, "zero.sav");
    WriteSave(zero, "");
    WriteMarker(zero);
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const std::string profile = manager.ProfileDirName(xuid);
    const auto empty = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "empty.sav");
    const auto zero = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "zero.sav");
    const auto empty_backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "empty.sav");
    const auto zero_backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "zero.sav");
    CHECK_FALSE(fs::exists(empty));
    CHECK_FALSE(fs::exists(zero));
    CHECK(fs::exists(empty_backup));
    CHECK(fs::exists(zero_backup));
    CHECK_FALSE(fs::exists(MarkerOf(empty_backup)));
    CHECK_FALSE(fs::exists(MarkerOf(zero_backup)));
  });
}

REX_TEST_CASE("an empty or thumbnail-only package leaves a good kept copy for the delete",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture;
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      profile = manager.ProfileDirName(xuid);
      const auto empty_pkg = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "empty.sav");
      const auto zero_pkg = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "zero.sav");
      const auto thumb_pkg = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "thumb.sav");
      const auto empty_backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "empty.sav");
      const auto zero_backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "zero.sav");
      const auto thumb_backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "thumb.sav");
      fs::create_directories(empty_pkg);
      WriteSave(zero_pkg, "");
      fs::create_directories(thumb_pkg);
      std::ofstream(thumb_pkg / "__thumbnail.png", std::ios::binary) << "thumbnail";
      WriteSave(empty_backup, "good empty-package backup");
      WriteSave(zero_backup, "good zero-package backup");
      WriteSave(thumb_backup, "good thumb backup");
      manager.KeepContentBackup(xuid, MakeData(XContentType::kSavedGame, "empty.sav", xuid));
      manager.KeepContentBackup(xuid, MakeData(XContentType::kSavedGame, "zero.sav", xuid));
      manager.KeepContentBackup(xuid, MakeData(XContentType::kSavedGame, "thumb.sav", xuid));
      CHECK(fs::exists(empty_pkg));
      CHECK(fs::exists(zero_pkg));
      CHECK(fs::exists(thumb_pkg));
      CHECK(ReadSave(empty_backup) == "good empty-package backup");
      CHECK(ReadSave(zero_backup) == "good zero-package backup");
      CHECK(ReadSave(thumb_backup) == "good thumb backup");
      REQUIRE(manager.DeleteContent(xuid, MakeData(XContentType::kSavedGame, "empty.sav", xuid)));
      REQUIRE(manager.DeleteContent(xuid, MakeData(XContentType::kSavedGame, "zero.sav", xuid)));
      REQUIRE(manager.DeleteContent(xuid, MakeData(XContentType::kSavedGame, "thumb.sav", xuid)));
      CHECK_FALSE(fs::exists(empty_pkg));
      CHECK_FALSE(fs::exists(zero_pkg));
      CHECK_FALSE(fs::exists(thumb_pkg));
      CHECK(ReadSave(empty_backup) == "good empty-package backup");
      CHECK(ReadSave(zero_backup) == "good zero-package backup");
      CHECK(ReadSave(thumb_backup) == "good thumb backup");
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    for (const std::string_view name : {"empty.sav", "zero.sav", "thumb.sav"}) {
      const auto data = MakeData(XContentType::kSavedGame, name, xuid);
      const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, name);
      const auto backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, name);
      CHECK(manager.HasContent(xuid, data));
      CHECK(ReadSave(package) == std::format("good {} backup", name == "empty.sav" ? "empty-package"
                                                               : name == "zero.sav" ? "zero-package"
                                                                                    : "thumb"));
      CHECK_FALSE(fs::exists(backup));
    }
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("an empty package on the first save never becomes the kept copy", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture;
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      fs::create_directories(package);
      REQUIRE(RewriteSave(c, package, data, "first save"));
      CHECK(ReadSave(package) == "first save");
      CHECK_FALSE(fs::exists(backup));
      REQUIRE(RewriteSave(c, package, data, "second save"));
      CHECK(ReadSave(package) == "second save");
      CHECK(ReadSave(backup) == "first save");
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) ==
          "second save");
    CHECK(ReadSave(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) == "first save");
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("many saves keep one copy each and no extra kept files on disk", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const std::string profile = manager.ProfileDirName(xuid);
    const std::vector<std::string> names = {"slot1.sav", "slot2.sav", "slot3.sav",
                                            "slot4.sav", "slot5.sav", "slot6.sav"};
    for (size_t i = 0; i < names.size(); ++i) {
      const auto& name = names[i];
      const auto data = MakeData(XContentType::kSavedGame, name, xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, name);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, name);
      const std::string root_name = std::format("save{}", i);
      WriteSave(package, std::format("initial {}", i));
      REQUIRE(RewriteSave(c, package, data, std::format("first {}", i), root_name));
      CHECK(ReadSave(backup) == std::format("initial {}", i));
      REQUIRE(RewriteSave(c, package, data, std::format("second {}", i), root_name));
      CHECK(ReadSave(backup) == std::format("first {}", i));
    }
    const auto type_dir =
        BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName).parent_path();
    const auto entries = BackupEntries(type_dir);
    REQUIRE(entries.size() == names.size());
    for (size_t i = 0; i < names.size(); ++i) {
      CHECK(entries[i].filename() == rex::string::to_path(names[i]));
      CHECK(fs::is_directory(entries[i]));
      CHECK(ReadSave(entries[i]) == std::format("first {}", i));
      CHECK_FALSE(fs::exists(MarkerOf(entries[i])));
      CHECK_FALSE(fs::exists(ReplacedMarkerOf(entries[i])));
    }
    CHECK_FALSE(manager.HasUnclosedBackups());
  });
}

REX_TEST_CASE("a saved game is listed and opened whatever its header says", "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "v1");
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    REQUIRE(manager.WriteContentHeaderFile(xuid,
                                           MakeData(XContentType::kSavedGame, kSaveName, xuid)));
    const fs::path header = fixture.GetRoot() /
                            rex::string::to_path(manager.ProfileDirName(xuid)) / kTitleDir /
                            "Headers" / kSavedGameDir /
                            rex::string::to_path(std::string(kSaveName) + ".header");
    XCONTENT_AGGREGATE_DATA good{};
    {
      std::ifstream file(header, std::ios::binary);
      REQUIRE(file.read(reinterpret_cast<char*>(&good), sizeof(good)));
    }
    // Writes the header as given, cut or padded to size, then lists and opens the save.
    const auto check = [&](const XCONTENT_AGGREGATE_DATA& data, size_t size) {
      std::string bytes(std::max(size, sizeof(data)), 'x');
      std::memcpy(bytes.data(), &data, sizeof(data));
      {
        std::ofstream file(header, std::ios::binary | std::ios::trunc);
        REQUIRE(file.write(bytes.data(), static_cast<std::streamsize>(size)));
      }
      const auto listed = manager.ListContent(1, xuid, XContentType::kSavedGame, kTitleId);
      const auto found = std::ranges::find_if(listed, [](const XCONTENT_AGGREGATE_DATA& entry) {
        return entry.GetFileName() == kSaveName;
      });
      REQUIRE(found != listed.end());
      CHECK(found->device_id == 1u);
      CHECK(found->content_type == XContentType::kSavedGame);
      // A title is handed the XCONTENT_DATA part and opens with what it was handed.
      XCONTENT_AGGREGATE_DATA handed(static_cast<const rex::kernel::XCONTENT_DATA&>(*found));
      handed.title_id = kTitleId;  // the fixture runs no title
      REQUIRE(manager.OpenContent("save", xuid, handed));
      REQUIRE(manager.CloseContent("save"));
    };

    check(good, sizeof(good));
    XCONTENT_AGGREGATE_DATA bad = good;
    bad.SetFileName("other.sav");
    check(bad, sizeof(bad));
    bad = good;
    std::string capitals(kSaveName);
    std::ranges::transform(capitals, capitals.begin(),
                           [](char ch) { return static_cast<char>(std::toupper(ch)); });
    bad.SetFileName(capitals);
    check(bad, sizeof(bad));
    bad = good;
    std::memset(bad.file_name_raw, 'a', sizeof(bad.file_name_raw));
    bad.padding[0] = bad.padding[1] = 'a';
    check(bad, sizeof(bad));
    bad = good;
    std::memset(bad.file_name_raw + std::string_view(kSaveName).size() + 1, 'a', 8);
    check(bad, sizeof(bad));
    bad = good;
    bad.device_id = 7;
    bad.content_type = XContentType::kMarketplaceContent;
    bad.xuid = 0x1234;
    bad.title_id = 0x1234;
    check(bad, sizeof(bad));
    check(good, sizeof(good) - 1);
    check(good, sizeof(good) + 4);
    check(good, sizeof(good) + 32);
    check(good, 0);

    // A whole package header, as another program leaves it, with a display name where a package
    // header has it (0x411): nothing in it is used.
    std::string package(0xA000, '\x5a');
    std::memcpy(package.data(), "CON ", 4);
    std::memcpy(package.data() + 0x411, good.display_name_raw.code_units,
                sizeof(good.display_name_raw));
    for (const size_t size : {size_t{4096}, package.size()}) {
      {
        std::ofstream file(header, std::ios::binary | std::ios::trunc);
        REQUIRE(file.write(package.data(), static_cast<std::streamsize>(size)));
      }
      const auto listed = manager.ListContent(1, xuid, XContentType::kSavedGame, kTitleId);
      REQUIRE(listed.size() == 1);
      CHECK(listed[0].GetFileName() == kSaveName);
      CHECK(listed[0].GetDisplayName() == rex::string::PathToUTF16(fs::path(kSaveName)));
      CHECK(listed[0].content_type == XContentType::kSavedGame);
      CHECK(listed[0].title_id == kTitleId);
      CHECK(listed[0].xuid == xuid);
    }
  });
}

REX_TEST_CASE("a failed header write on a rewrite deletes only the empty package",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "v1");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      manager.KeepContentBackup(xuid, data);
      REQUIRE(manager.CreateContent("save", xuid, data));
      REQUIRE(manager.CloseContent("save"));
      CHECK_FALSE(manager.HasUnclosedBackups());
      REQUIRE(manager.DeleteContent(xuid, data));
      CHECK_FALSE(fs::exists(package));
      CHECK(ReadSave(backup) == "v1");
      CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) == "v1");
    CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a failed header write through XamContentCreate leaves the copy to restore",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "v1");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const fs::path header = fixture.GetRoot() / rex::string::to_path(profile) / kTitleDir /
                              "Headers" / kSavedGameDir /
                              rex::string::to_path(std::string(kSaveName) + ".header");
      REQUIRE(fs::create_directories(header));
      CHECK(CreateAlways(c) != 0);
      CHECK_FALSE(manager.HasUnclosedBackups());
      CHECK_FALSE(fs::exists(package));
      REQUIRE(fs::exists(backup));
      CHECK(ReadSave(backup) == "v1");
      std::error_code ec;
      fs::remove_all(header, ec);
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) == "v1");
    CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("an old-copy aside is the copy only when the slot is absent or proven empty",
              "[xam][content]") {
  for (int slot = 0; slot < 3; ++slot) {
    KernelFixture fixture([slot](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "current save");
      const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
      if (slot == 1) {
        fs::create_directories(backup);
      } else if (slot == 2) {
        WriteSave(backup, "slot save");
      }
      WriteSave(ReplacedMarkerOf(backup), "aside save");
    });
    fixture.RunOnGuestThread([&fixture, slot](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const std::string profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto slot_path = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto aside = ReplacedMarkerOf(slot_path);
      CHECK(ReadSave(package) == "current save");
      CHECK(ReadSave(slot_path) == (slot == 2 ? "slot save" : "aside save"));
      CHECK_FALSE(fs::exists(aside));
      CHECK_FALSE(fs::exists(PackagePath(fixture.GetRoot(), profile, kSavedGameDir,
                                         std::string(kSaveName) + ".replaced")));
    });
  }
}

REX_TEST_CASE("a missing or empty save is restored from the slot or the promoted aside",
              "[xam][content]") {
  struct Case {
    bool package_exists;
    bool slot_present;
    bool slot_empty;
    bool aside_present;
  };
  const std::vector<Case> cases = {
      {false, true, false, false},  // missing package, slot
      {true, true, false, false},   // empty package, slot
      {false, false, true, true},   // missing package, empty slot, aside
      {false, false, false, true},  // missing package, absent slot, aside
      {true, false, false, true},   // empty package, absent slot, aside
  };
  for (const Case& item : cases) {
    KernelFixture fixture([&item](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      const auto package = PackagePath(root, legacy, kSavedGameDir, kSaveName);
      const auto slot = BackupPath(root, legacy, kSavedGameDir, kSaveName);
      if (item.package_exists) {
        fs::create_directories(package);
      }
      if (item.slot_present) {
        WriteSaveFiles(slot, {{"a.sav", "old a"}, {"b.sav", "old b"}});
      } else if (item.slot_empty) {
        fs::create_directories(slot);
      }
      if (item.aside_present) {
        WriteSaveFiles(ReplacedMarkerOf(slot), {{"a.sav", "old a"}, {"b.sav", "old b"}});
      }
    });
    fixture.RunOnGuestThread([&fixture](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      const std::string profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto slot = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK(manager.HasContent(xuid, data));
      CHECK(ReadPair(package) == std::pair<std::string, std::string>("old a", "old b"));
      CHECK_FALSE(fs::exists(slot));
      CHECK_FALSE(fs::exists(ReplacedMarkerOf(slot)));
      CHECK_FALSE(fs::exists(PackagePath(fixture.GetRoot(), profile, kSavedGameDir,
                                         std::string(kSaveName) + ".replaced")));
    });
  }
}

REX_TEST_CASE("a forced restore failure at every step still restores on the next start",
              "[xam][content]") {
  struct Case {
    std::string target;
    int seed;
  };
  const std::vector<Case> cases = {
      {"restore:fail_remove_empty_slot", 0},
      {"restore:fail_promote", 1},
      {"restore:fail_remove_empty_package", 2},
      {"restore:fail_create_parent", 3},
      {"restore:fail_rename", 3},
  };
  for (const Case& item : cases) {
    const fs::path snapshot = SnapshotPath();
    std::string profile;
    std::vector<std::string> events;
    {
      TestHookGuard guard([&](std::string_view event) {
        events.emplace_back(event);
        return event == item.target;
      });
      KernelFixture failed([&item](const fs::path& root) {
        const std::string legacy = LegacyProfileDir();
        const auto package = PackagePath(root, legacy, kSavedGameDir, kSaveName);
        const auto slot = BackupPath(root, legacy, kSavedGameDir, kSaveName);
        const auto aside = ReplacedMarkerOf(slot);
        if (item.seed == 0) {
          fs::create_directories(slot);
          WriteSaveFiles(aside, {{"a.sav", "old a"}, {"b.sav", "old b"}});
        } else if (item.seed == 1) {
          WriteSaveFiles(aside, {{"a.sav", "old a"}, {"b.sav", "old b"}});
        } else if (item.seed == 2) {
          fs::create_directories(package);
          WriteSaveFiles(slot, {{"a.sav", "old a"}, {"b.sav", "old b"}});
        } else {
          WriteSaveFiles(slot, {{"a.sav", "old a"}, {"b.sav", "old b"}});
        }
      });
      failed.RunOnGuestThread([&profile](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        profile = manager.ProfileDirName(c.GetRuntime().GetUserProfile().GetXUID());
      });
      CopyContents(failed.GetRoot(), snapshot);
    }
    CHECK(HasEvent(events, item.target));
    KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
    next.RunOnGuestThread([&next, &profile, &item](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto slot = BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK(manager.HasContent(xuid, data));
      CHECK(ReadPair(package) == std::pair<std::string, std::string>("old a", "old b"));
      if (item.target != "restore:fail_remove_empty_slot") {
        CHECK_FALSE(fs::exists(slot));
      }
      CHECK_FALSE(fs::exists(ReplacedMarkerOf(slot)));
    });
    RemoveAllForce(snapshot);
  }
}

static auto Overwrite(Caller& c, std::string_view path) {
  using namespace rex::filesystem;
  return c.GetRuntime().GetFileSystem().Open(
      path, {.disposition = Disposition::kOverwriteIf, .access = Access::kWriteAccess});
}

REX_TEST_CASE("CREATE_ALWAYS with a reader inside the save package", "[xam][content][reader]") {
  enum Reader { kSave, kReadOnly, kThumbnail, kNoBackup, kBlocked };
  for (const auto mode : {kSave, kReadOnly, kThumbnail, kNoBackup, kBlocked}) {
    KernelFixture fixture([mode](const fs::path& root) {
      const auto backup = BackupPath(root, LegacyProfileDir(), kSavedGameDir, kSaveName);
      WriteSaveFiles(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName),
                     {{kSaveName, "old save"}, {"__thumbnail.png", "old image"}});
      if (mode == kNoBackup || mode == kBlocked) {
        std::ofstream(backup.parent_path().parent_path()) << "blocked";
      } else {
        WriteSave(backup, "older");
      }
    });
    fixture.RunOnGuestThread([&](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const auto profile = manager.ProfileDirName(c.GetRuntime().GetUserProfile().GetXUID());
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto file = package / (mode == kThumbnail ? "__thumbnail.png" : "mc4.sav");
      bool refused = false;
      {
#if defined(_WIN32)
        refused = mode == kReadOnly || mode == kBlocked;
        const DWORD share = refused ? FILE_SHARE_READ
                                    : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        const auto reader = CreateFileW(file.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(reader != INVALID_HANDLE_VALUE);
        const rex::ScopeGuard close([&] { CloseHandle(reader); });
#else
        std::ifstream reader(file);
        REQUIRE(reader);
        // POSIX readers allow rename. Also exercise filesystems that refuse both moves.
        TestHookGuard hook([mode](std::string_view event) {
          return mode != kReadOnly && (event == "keep:fail_rename_package" ||
                                       event == "delete:fail_rename_save");
        });
#endif
        const auto result = CreateAlways(c);
        if (refused) {
          CHECK(result == rex::kernel::X_ERROR_ACCESS_DENIED);
          if (mode == kReadOnly) {
            CHECK(ReadSave(backup) == "older");
          }
          CHECK(ReadSave(package) == "old save");
          CHECK(ReadFileContents(package, "__thumbnail.png") == "old image");
        } else {
          CHECK(result == 0);
          if (result != 0) {
            return;
          }
          CHECK(manager.HasUnclosedBackups());
          if (mode != kReadOnly) {
            CHECK(ReadSave(package) == "old save");
            CHECK(ReadFileContents(package, "__thumbnail.png") == "old image");
          }
          auto opened = Overwrite(c, "save:\\mc4.sav");
          REQUIRE(opened);
          const std::array<rex::u8, 6> bytes{'s', 'e', 'c', 'o', 'n', 'd'};
          REQUIRE(opened->file->Write(bytes, 0).value() == bytes.size());
          opened->file.reset();
          CHECK(ReadSave(package) == "second");
          REQUIRE(manager.CloseContent("save"));
          if (mode != kNoBackup && mode != kBlocked) {
            CHECK(ReadSave(backup) == "old save");
            CHECK(ReadFileContents(backup, "__thumbnail.png") == "old image");
          }
        }
        CHECK_FALSE(manager.HasUnclosedBackups());
      }
      if (mode == kNoBackup || mode == kBlocked) {
        REQUIRE(fs::remove(backup.parent_path().parent_path()));
      }
      bool renamed = false;
      TestHookGuard hook([&](std::string_view event) {
        renamed |= event == "keep:after_rename_package";
        return false;
      });
      REQUIRE(CreateAlways(c) == 0);
      CHECK(renamed);
      WriteSave(package, "third");
      REQUIRE(manager.CloseContent("save"));
      CHECK(ReadSave(backup) == (refused ? "old save" : "second"));
      CHECK(ReadSave(package) == "third");
    });
  }
}

#if defined(_WIN32)
static void MakeJunction(const fs::path& link, const fs::path& target) {
  fs::create_directory(link);
  const auto dir = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  REQUIRE(dir != INVALID_HANDLE_VALUE);
  const rex::ScopeGuard close([&] { CloseHandle(dir); });
  const auto name = L"\\??\\" + target.wstring();
  struct {
    DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    WORD size, reserved, offset, length, print_offset, print_length;
    wchar_t path[4096];
  } data{};
  REQUIRE(name.size() + 2 < std::size(data.path));
  std::copy(name.begin(), name.end(), data.path);
  data.length = static_cast<WORD>(name.size() * sizeof(wchar_t));
  data.print_offset = data.length + 2;
  data.size = data.length + 12;
  DWORD returned;
  REQUIRE(DeviceIoControl(dir, FSCTL_SET_REPARSE_POINT, &data, data.size + 8, nullptr, 0, &returned,
                          nullptr));
}
#endif

REX_TEST_CASE("a held package stays whole until the title overwrites a file", "[xam][content]") {
  enum Case { kMapped, kRedirected, kOpen, kInterrupted, kDirectory, kDenied, kInstallFailed };
  for (auto mode :
       {kMapped, kRedirected, kOpen, kInterrupted, kDirectory, kDenied, kInstallFailed}) {
    const auto snapshot = SnapshotPath();
    std::string profile;
    {
      KernelFixture fixture([](const fs::path& root) {
        WriteSaveFiles(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName),
                       {{"a.sav", "first"}, {"b.sav", "second"}});
        WriteSave(BackupPath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "older");
      });
      fixture.RunOnGuestThread([&](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        const auto xuid = c.GetRuntime().GetUserProfile().GetXUID();
        profile = manager.ProfileDirName(xuid);
        const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
        const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
        const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
        const auto target = fixture.GetRoot() / "target";
        if (mode == kRedirected) {
          fs::rename(package, target);
#if defined(_WIN32)
          MakeJunction(package, target);
#else
          fs::create_directory_symlink(target, package);
#endif
        } else if (mode == kOpen) {
          REQUIRE(manager.OpenContent("other", xuid, data));
        } else if (mode == kDirectory) {
          fs::create_directory(package / "nested");
        }
        const auto second = package / "b.sav";
        if (mode == kDenied) {
#if defined(_WIN32)
          SetReadOnly(second);
#else
          fs::permissions(second, fs::perms::owner_read);
#endif
        }
        const rex::ScopeGuard writable([&] { if (mode == kDenied) SetWritable(second); });
#if defined(_WIN32)
        HeldOpenFile reader(second);
        auto mapping = CreateFileMappingW(reader.Get(), nullptr, PAGE_READONLY, 0, 0, nullptr);
        REQUIRE(mapping);
        auto view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
        CloseHandle(mapping);
        REQUIRE(view);
        const rex::ScopeGuard release([&] { UnmapViewOfFile(view); });
#else
        const int fd = open(second.c_str(), O_RDONLY);
        REQUIRE(fd >= 0);
        auto view = mmap(nullptr, 6, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        REQUIRE(view != MAP_FAILED);
        const rex::ScopeGuard release([&] { munmap(view, 6); });
#endif
        TestHookGuard hook([&](std::string_view event) {
          if (event == "keep:after_stage_file" && mode == kInterrupted) {
            CopyContents(fixture.GetRoot(), snapshot);
            return true;
          }
          return event == "keep:fail_rename_package" || event == "delete:fail_rename_save" ||
                 (mode == kInstallFailed && event == "keep:fail_create_slot_folder");
        });
        const auto result = CreateAlways(c);
        const bool allowed = mode == kMapped || mode == kInterrupted || mode == kInstallFailed;
        CHECK((result == 0) == allowed);
        CHECK(manager.HasUnclosedBackups() == allowed);
        if (mode == kMapped) {
          CHECK(ReadPair(backup) == std::make_pair(std::string("first"), std::string("second")));
#if defined(_WIN32)
          CHECK_FALSE(Overwrite(c, "save:\\b.sav"));
#endif
        } else {
          CHECK(ReadSave(backup) == "older");
        }
        CHECK(ReadPair(mode == kRedirected ? target : package) ==
              std::make_pair(std::string("first"), std::string("second")));
        if (result == 0)
          REQUIRE(manager.CloseContent("save"));
        if (mode == kOpen)
          REQUIRE(manager.CloseContent("other"));
        CHECK_FALSE(manager.HasUnclosedBackups());
        if (mode == kRedirected)
          fs::remove(package);
      });
    }
    if (mode == kInterrupted) {
      REQUIRE(fs::exists(snapshot));
      KernelFixture next([&](const fs::path& root) { CopyContents(snapshot, root); });
      const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK(ReadPair(package) == std::make_pair(std::string("first"), std::string("second")));
      CHECK(ReadSave(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) == "older");
      CHECK_FALSE(fs::exists(TrashRootPath(next.GetRoot(), profile)));
      RemoveAllForce(snapshot);
    }
  }
}

REX_TEST_CASE("a first rewrite with no Backups folder uses rename, not a copy", "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "old save");
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    const std::string profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    std::vector<std::string> events;
    {
      TestHookGuard hook([&](std::string_view event) {
        events.emplace_back(event);
        return false;
      });
      REQUIRE(RewriteSave(c, package, data, "new save"));
    }
    CHECK(ReadSave(backup) == "old save");
    CHECK(ReadSave(package) == "new save");
    CHECK(HasEvent(events, "keep:after_rename_package"));
    CHECK_FALSE(HasEvent(events, "keep:before_stage_copy"));
    CHECK_FALSE(HasEvent(events, "keep:after_stage_rename"));
    CHECK_FALSE(fs::exists(ReplacedMarkerOf(backup)));
    CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
  });
}

REX_TEST_CASE("a forced rewrite failure at every step keeps the old copy and lets the save go on",
              "[xam][content]") {
  struct Case {
    std::string target;
    int seed;
  };
  const std::vector<Case> cases = {
      {"keep:fail_rename_old_aside", 0},  {"keep:fail_rename_package", 0},
      {"keep:fail_restore_old_aside", 1}, {"keep:fail_remove_stale_aside", 3},
      {"keep:fail_remove_empty_slot", 4}, {"keep:fail_create_slot_folder", 5},
  };
  for (const Case& item : cases) {
    KernelFixture fixture([&item](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "current save");
      const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
      if (item.seed == 0 || item.seed == 1) {
        WriteSave(backup, "older save");
      } else if (item.seed == 3) {
        WriteSave(backup, "older save");
      } else if (item.seed == 4) {
        fs::create_directories(backup);
      }
    });
    fixture.RunOnGuestThread([&fixture, &item](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      const std::string profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      if (item.seed == 3) {
        WriteSave(ReplacedMarkerOf(backup), "stale aside");
      }
      std::vector<std::string> events;
      {
        TestHookGuard hook([&](std::string_view event) {
          events.emplace_back(event);
          return event == item.target || (item.target == "keep:fail_restore_old_aside" &&
                                          event == "keep:fail_rename_package");
        });
        REQUIRE(RewriteSave(c, package, data, "next save"));
      }
      CHECK(HasEvent(events, item.target));
      CHECK(ReadSave(package) == "next save");
      if (item.seed == 0 || item.seed == 3) {
        CHECK(ReadSave(backup) == "older save");
      }
      if (item.seed == 1) {
        CHECK_FALSE(fs::exists(backup));
        CHECK(ReadSave(ReplacedMarkerOf(backup)) == "older save");
      }
      if (item.seed == 3) {
        CHECK(ReadSave(ReplacedMarkerOf(backup)) == "stale aside");
      }
      if (item.seed == 4) {
        CHECK(fs::is_directory(backup));
        CHECK_FALSE(fs::exists(backup / kSaveName));
      }
      if (item.seed == 5) {
        CHECK_FALSE(fs::exists(backup));
      }
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
  }
}

REX_TEST_CASE("a kill at each rewrite step keeps the last save", "[xam][content]") {
  struct Mode {
    std::vector<std::string> fail;
    std::vector<std::string> kill;
  };
  const std::vector<Mode> modes = {
      {{},
       {"keep:before_rename_old_aside", "keep:after_rename_old_aside", "keep:before_rename_package",
        "keep:after_rename_package", "keep:before_aside_cleanup", "keep:after_aside_cleanup"}},
      {{"keep:fail_rename_package"},
       {"keep:before_restore_old_aside", "keep:after_restore_old_aside"}}};
  for (const Mode& mode : modes) {
    for (const std::string& target : mode.kill) {
      const fs::path snapshot = SnapshotPath();
      std::string profile;
      {
        KernelFixture fixture([](const fs::path& root) {
          const std::string legacy = LegacyProfileDir();
          WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "current save");
          WriteSave(BackupPath(root, legacy, kSavedGameDir, kSaveName), "older save");
        });
        fixture.RunOnGuestThread([&profile, mode, &target](Caller& c) {
          auto& manager = c.GetRuntime().GetContentManager();
          const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
          const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
          profile = manager.ProfileDirName(xuid);
          bool killed = false;
          {
            TestHookGuard hook([&](std::string_view event) {
              if (std::find(mode.fail.begin(), mode.fail.end(), event) != mode.fail.end()) {
                return true;
              }
              if (event == target) {
                throw KillTest{};
              }
              return false;
            });
            try {
              manager.KeepContentBackup(xuid, data);
            } catch (const KillTest&) {
              killed = true;
            }
          }
          CHECK(killed);
        });
        CopyContents(fixture.GetRoot(), snapshot);
      }
      KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
      next.RunOnGuestThread([&next, &profile, &target](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
        const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
        const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
        const auto backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
        CHECK(manager.HasContent(xuid, data));
        CHECK(ReadSave(package) == "current save");
        if (target == "keep:before_rename_old_aside" || target == "keep:after_rename_old_aside" ||
            target == "keep:before_rename_package" || target == "keep:before_restore_old_aside" ||
            target == "keep:after_restore_old_aside") {
          REQUIRE(fs::exists(backup));
          CHECK(ReadSave(backup) == "older save");
        }
      });
      RemoveAllForce(snapshot);
    }
  }
}

REX_TEST_CASE("a kill at each delete step leaves the save or finishes the delete",
              "[xam][content]") {
  const std::vector<std::string> steps = {
      "delete:before_rename_kept_copy", "delete:after_rename_kept_copy",
      "delete:before_rename_save",      "delete:after_rename_save",
      "delete:before_remove_asides",    "delete:after_remove_asides"};
  for (const std::string& target : steps) {
    const fs::path snapshot = SnapshotPath();
    std::string profile;
    {
      KernelFixture fixture([](const fs::path& root) {
        WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "current save");
      });
      fixture.RunOnGuestThread([&fixture, &profile, &target](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
        const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
        profile = manager.ProfileDirName(xuid);
        const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
        WriteSave(backup, "old save");
        bool killed = false;
        {
          TestHookGuard hook([&](std::string_view event) {
            if (event == target) {
              throw KillTest{};
            }
            return false;
          });
          try {
            (void)manager.DeleteContent(xuid, data);
          } catch (const KillTest&) {
            killed = true;
          }
        }
        CHECK(killed);
      });
      CopyContents(fixture.GetRoot(), snapshot);
    }
    KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
    next.RunOnGuestThread([&next, &profile, &target](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
      if (target == "delete:before_rename_kept_copy" || target == "delete:after_rename_kept_copy" ||
          target == "delete:before_rename_save") {
        CHECK(fs::exists(package));
        CHECK(ReadSave(package) == "current save");
        if (target == "delete:before_rename_kept_copy") {
          REQUIRE(fs::exists(backup));
          CHECK(ReadSave(backup) == "old save");
        }
      } else {
        CHECK_FALSE(fs::exists(package));
        CHECK_FALSE(manager.HasContent(xuid, data));
      }
    });
    RemoveAllForce(snapshot);
  }

  for (const std::string& target :
       {"delete:before_remove_empty_package", "delete:after_remove_empty_package"}) {
    const fs::path snapshot = SnapshotPath();
    std::string profile;
    {
      KernelFixture fixture([](const fs::path& root) {
        WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "current save");
      });
      fixture.RunOnGuestThread([&profile, &target](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
        const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
        profile = manager.ProfileDirName(xuid);
        manager.KeepContentBackup(xuid, data);
        REQUIRE(manager.CreateContent("save", xuid, data));
        REQUIRE(manager.CloseContent("save"));
        bool killed = false;
        {
          TestHookGuard hook([&](std::string_view event) {
            if (event == target) {
              throw KillTest{};
            }
            return false;
          });
          try {
            (void)manager.DeleteContent(xuid, data);
          } catch (const KillTest&) {
            killed = true;
          }
        }
        CHECK(killed);
      });
      CopyContents(fixture.GetRoot(), snapshot);
    }
    KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
    next.RunOnGuestThread([&next, &profile](Caller&) {
      CHECK(ReadSave(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) ==
            "current save");
      CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
    });
    RemoveAllForce(snapshot);
  }
}

REX_TEST_CASE("a forced delete failure at every step keeps the save and restores a good copy",
              "[xam][content]") {
  struct Case {
    std::string target;
    int seed;
  };
  const std::vector<Case> cases = {
      {"delete:fail_rename_kept_copy", 0},
      {"delete:fail_rename_kept_aside", 1},
      {"delete:fail_rename_save", 0},
      {"delete:fail_remove_empty_package", 2},
  };
  for (const Case& item : cases) {
    const fs::path snapshot = SnapshotPath();
    std::string profile;
    {
      KernelFixture fixture([&item](const fs::path& root) {
        const std::string legacy = LegacyProfileDir();
        const auto package = PackagePath(root, legacy, kSavedGameDir, kSaveName);
        const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
        WriteSave(package, "current save");
        if (item.seed != 2) {
          WriteSave(backup, "old save");
        }
      });
      fixture.RunOnGuestThread([&fixture, &profile, &item](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
        const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
        profile = manager.ProfileDirName(xuid);
        const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
        if (item.seed == 1) {
          WriteSave(ReplacedMarkerOf(backup), "old aside");
        }
        if (item.seed == 2) {
          manager.KeepContentBackup(xuid, data);
          REQUIRE(manager.CreateContent("save", xuid, data));
          REQUIRE(manager.CloseContent("save"));
        }
        bool failed = false;
        {
          TestHookGuard hook([&](std::string_view event) { return event == item.target; });
          failed = !manager.DeleteContent(xuid, data).has_value();
        }
        CHECK(failed);
        CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
      });
      CopyContents(fixture.GetRoot(), snapshot);
    }
    KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
    next.RunOnGuestThread([&next, &profile, &item](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK(ReadSave(package) == "current save");
      CHECK(manager.HasContent(xuid, data));
      if (item.seed == 0 || item.seed == 1) {
        REQUIRE(fs::exists(backup));
        CHECK(ReadSave(backup) == "old save");
      } else {
        CHECK_FALSE(fs::exists(backup));
      }
    });
    RemoveAllForce(snapshot);
  }
}

REX_TEST_CASE("deleting asides are never enumerated or restored", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "current save");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      WriteSave(backup, "old save");
      bool killed = false;
      {
        TestHookGuard hook([&](std::string_view event) {
          if (event == "delete:after_rename_save") {
            throw KillTest{};
          }
          return false;
        });
        try {
          (void)manager.DeleteContent(xuid, data);
        } catch (const KillTest&) {
          killed = true;
        }
      }
      CHECK(killed);
      CHECK_FALSE(fs::exists(package));
      CHECK_FALSE(fs::exists(backup));
      CHECK(HasTrashEntry(fixture.GetRoot(), profile, "copy"));
      CHECK(HasTrashEntry(fixture.GetRoot(), profile, "save"));
      CHECK(manager.ListContent(1, xuid, XContentType::kSavedGame, kTitleId).empty());
      CHECK_FALSE(manager.HasContent(xuid, data));
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK_FALSE(manager.HasContent(xuid, data));
    CHECK_FALSE(fs::exists(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
    CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
    CHECK_FALSE(fs::exists(TrashRootPath(next.GetRoot(), profile)));
    CHECK(manager.ListContent(1, xuid, XContentType::kSavedGame, kTitleId).empty());
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("an unknown save listing counts as having contents at start", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    TestHookGuard guard([](std::string_view event) { return event == "save:force_unknown"; });
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      fs::create_directories(PackagePath(root, legacy, kSavedGameDir, kSaveName));
      WriteSave(BackupPath(root, legacy, kSavedGameDir, kSaveName), "old save");
      WriteSave(ReplacedMarkerOf(BackupPath(root, legacy, kSavedGameDir, kSaveName)), "aside save");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK(fs::is_directory(package));
      CHECK_FALSE(fs::exists(package / kSaveName));
      CHECK(ReadSave(backup) == "old save");
      CHECK(ReadSave(ReplacedMarkerOf(backup)) == "aside save");
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) == "old save");
    CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
    CHECK_FALSE(fs::exists(
        ReplacedMarkerOf(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName))));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a mixed-case save folder is not duplicated or restored", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, "MC4.SAV"), "current save");
      WriteSave(BackupPath(root, legacy, kSavedGameDir, "mc4.sav"), "old save");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto upper = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "MC4.SAV");
      const auto lower = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "mc4.sav");
      CHECK(ReadSave(upper) == "current save");
      CHECK(manager.ListContent(1, xuid, XContentType::kSavedGame, kTitleId).size() == 1);
#if !defined(_WIN32)
      CHECK_FALSE(fs::exists(lower));
#endif
      REQUIRE(manager.DeleteContent(xuid, data));
      CHECK_FALSE(fs::exists(upper));
      CHECK_FALSE(fs::exists(backup));
      CHECK(manager.ListContent(1, xuid, XContentType::kSavedGame, kTitleId).empty());
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    CHECK(manager.ListContent(1, xuid, XContentType::kSavedGame, kTitleId).empty());
    CHECK_FALSE(fs::exists(PackagePath(next.GetRoot(), profile, kSavedGameDir, "MC4.SAV")));
    CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, "mc4.sav")));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a mixed-case save rewrites to one live save and keeps its copy", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, "MC4.SAV"), "old save");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto live = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      manager.KeepContentBackup(xuid, data);
      CHECK_FALSE(manager.HasContent(xuid, data));
      REQUIRE(manager.CreateContent("save", xuid, data));
      WriteSave(live, "new save");
      REQUIRE(manager.CloseContent("save"));
      CHECK(ReadSave(live) == "new save");
      const auto type_dir =
          BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName).parent_path();
      const auto entries = BackupEntries(type_dir);
      REQUIRE(entries.size() == 1);
      CHECK(ReadSave(entries[0]) == "old save");
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto live = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(manager.ListContent(1, xuid, XContentType::kSavedGame, kTitleId).size() == 1);
    CHECK(ReadSave(live) == "new save");
#if !defined(_WIN32)
    CHECK_FALSE(fs::exists(PackagePath(next.GetRoot(), profile, kSavedGameDir, "MC4.SAV")));
#endif
    const auto type_dir =
        BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName).parent_path();
    const auto entries = BackupEntries(type_dir);
    REQUIRE(entries.size() == 1);
    CHECK(ReadSave(entries[0]) == "old save");
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a stale rewrite entry does not skip the copy on a later delete", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "current save");
      WriteSave(BackupPath(root, legacy, kSavedGameDir, kSaveName), "old save");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      {
        TestHookGuard hook(
            [](std::string_view event) { return event == "keep:fail_rename_package"; });
        manager.KeepContentBackup(xuid, data);
      }
      CHECK(fs::exists(package));
      CHECK(ReadSave(backup) == "old save");
      {
        TestHookGuard hook(
            [](std::string_view event) { return event == "delete:fail_rename_save"; });
        CHECK_FALSE(manager.DeleteContent(xuid, data).has_value());
      }
      CHECK_FALSE(manager.HasUnclosedBackups());
      REQUIRE(manager.DeleteContent(xuid, data));
      CHECK_FALSE(fs::exists(package));
      CHECK_FALSE(fs::exists(backup));
      CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK_FALSE(manager.HasContent(xuid, data));
    CHECK_FALSE(fs::exists(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
    CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a Backups path that is a plain file does not fail a rewrite", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "old save");
      std::ofstream(root / rex::string::to_path(legacy) / kTitleDir / "Backups", std::ios::binary)
          << "not a folder";
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backups =
          fixture.GetRoot() / rex::string::to_path(profile) / kTitleDir / "Backups";
      REQUIRE(RewriteSave(c, package, data, "new save"));
      CHECK(ReadSave(package) == "new save");
      CHECK(fs::is_regular_file(backups));
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) == "new save");
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a thumbnail-only package is not removed when there is no kept copy",
              "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    const auto package = PackagePath(root, legacy, kSavedGameDir, kSaveName);
    fs::create_directories(package);
    std::ofstream(package / "__thumbnail.png", std::ios::binary) << "thumbnail";
    fs::create_directories(BackupPath(root, legacy, kSavedGameDir, kSaveName));
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const std::string profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(fs::is_directory(package));
    CHECK(fs::exists(package / "__thumbnail.png"));
    CHECK(fs::is_directory(BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName)));
  });
}

REX_TEST_CASE("a held kept copy over three saves keeps the same copy", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  for (int save = 1; save <= 3; ++save) {
    const fs::path next_snapshot = SnapshotPath();
    KernelFixture fixture([&](const fs::path& root) {
      if (save == 1) {
        const std::string legacy = LegacyProfileDir();
        WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "save 0");
        const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
        WriteSave(backup, "copy 0");
        WriteMarker(backup);
      } else {
        CopyContents(snapshot, root);
      }
    });
    fixture.RunOnGuestThread([&fixture, &profile, save](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      if (save == 1) {
        profile = manager.ProfileDirName(xuid);
      }
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK(ReadSave(package) == std::format("save {}", save - 1));
      CHECK(ReadSave(backup) == "copy 0");
      std::unique_ptr<HeldOpenFile> held;
#if defined(_WIN32)
      if (fs::exists(backup / kSaveName)) {
        held = std::make_unique<HeldOpenFile>(backup / kSaveName);
      }
#else
      TestHookGuard hook(
          [](std::string_view event) { return event == "keep:fail_rename_old_aside"; });
#endif
      const std::string content = std::format("save {}", save);
      REQUIRE(RewriteSave(c, package, data, content));
      CHECK(ReadSave(package) == content);
      CHECK(ReadSave(backup) == "copy 0");
      CHECK_FALSE(fs::exists(ReplacedMarkerOf(backup)));
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
    CopyContents(fixture.GetRoot(), next_snapshot);
    RemoveAllForce(snapshot);
    CopyContents(next_snapshot, snapshot);
    RemoveAllForce(next_snapshot);
  }
  KernelFixture final_fixture([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  final_fixture.RunOnGuestThread([&final_fixture, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    const auto package = PackagePath(final_fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(final_fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(package) == "save 3");
    CHECK(ReadSave(backup) == "copy 0");
    CHECK_FALSE(fs::exists(MarkerOf(backup)));
    CHECK_FALSE(fs::exists(ReplacedMarkerOf(backup)));
    CHECK_FALSE(fs::exists(TrashRootPath(final_fixture.GetRoot(), profile)));
    CHECK_FALSE(manager.HasUnclosedBackups());
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a read-only kept copy over three saves rotates with the saves", "[xam][content]") {
#if !defined(_WIN32)
  SKIP("read-only kept copy attributes are Windows-only");
#else
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  for (int save = 1; save <= 3; ++save) {
    const fs::path next_snapshot = SnapshotPath();
    KernelFixture fixture([&](const fs::path& root) {
      if (save == 1) {
        const std::string legacy = LegacyProfileDir();
        WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "save 0");
        WriteSave(BackupPath(root, legacy, kSavedGameDir, kSaveName), "copy 0");
      } else {
        CopyContents(snapshot, root);
      }
    });
    fixture.RunOnGuestThread([&fixture, &profile, save](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      if (save == 1) {
        profile = manager.ProfileDirName(xuid);
      }
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK(ReadSave(package) == std::format("save {}", save - 1));
      CHECK(ReadSave(backup) == (save == 1 ? "copy 0" : std::format("save {}", save - 2)));
      SetReadOnly(backup);
      SetReadOnly(backup / kSaveName);
      const std::string content = std::format("save {}", save);
      REQUIRE(RewriteSave(c, package, data, content));
      CHECK(ReadSave(package) == content);
      CHECK(ReadSave(backup) == std::format("save {}", save - 1));
      CHECK_FALSE(fs::exists(ReplacedMarkerOf(backup)));
      CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
    CopyContents(fixture.GetRoot(), next_snapshot);
    RemoveAllForce(snapshot);
    CopyContents(next_snapshot, snapshot);
    RemoveAllForce(next_snapshot);
  }
  KernelFixture final_fixture([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  final_fixture.RunOnGuestThread([&final_fixture, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const auto package = PackagePath(final_fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(final_fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(ReadSave(package) == "save 3");
    CHECK(ReadSave(backup) == "save 2");
    CHECK_FALSE(fs::exists(ReplacedMarkerOf(backup)));
    CHECK_FALSE(fs::exists(TrashRootPath(final_fixture.GetRoot(), profile)));
    CHECK_FALSE(manager.HasUnclosedBackups());
  });
  RemoveAllForce(snapshot);
#endif
}

REX_TEST_CASE("a two-file save and copy stay whole when a file or folder is held for rewrite",
              "[xam][content]") {
  for (int target = 0; target < 4; ++target) {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSaveFiles(PackagePath(root, legacy, kSavedGameDir, kSaveName),
                     {{"a.sav", "current a"}, {"b.sav", "current b"}});
      const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
      WriteSaveFiles(backup, {{"a.sav", "old a"}, {"b.sav", "old b"}});
      WriteMarker(backup);
    });
    fixture.RunOnGuestThread([&fixture, target](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      const std::string profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      std::unique_ptr<HeldOpenFile> held_file;
      std::unique_ptr<HeldOpenFolder> held_folder;
      if (target == 0) {
        held_file = std::make_unique<HeldOpenFile>(package / "b.sav");
      } else if (target == 1) {
        held_folder = std::make_unique<HeldOpenFolder>(package);
      } else if (target == 2) {
        held_file = std::make_unique<HeldOpenFile>(backup / "b.sav");
      } else {
        held_folder = std::make_unique<HeldOpenFolder>(backup);
      }
      manager.KeepContentBackup(xuid, data);
      bool deleted = true;
      if (manager.HasContent(xuid, data)) {
        deleted = manager.DeleteContent(xuid, data).has_value();
      }
      if (deleted) {
        REQUIRE(manager.CreateContent("save", xuid, data));
        WriteSaveFiles(package, {{"a.sav", "next a"}, {"b.sav", "next b"}});
        REQUIRE(manager.CloseContent("save"));
      }
#if defined(_WIN32)
      if (target <= 1) {
        CHECK_FALSE(deleted);
        REQUIRE(fs::exists(package));
        CHECK(ReadPair(package) == std::pair<std::string, std::string>("current a", "current b"));
        REQUIRE(fs::exists(backup));
        CHECK(ReadPair(backup) == std::pair<std::string, std::string>("old a", "old b"));
      } else {
        CHECK(deleted);
        CHECK(ReadPair(package) == std::pair<std::string, std::string>("next a", "next b"));
        REQUIRE(fs::exists(backup));
        CHECK(ReadPair(backup) == std::pair<std::string, std::string>("old a", "old b"));
      }
#else
      CHECK(deleted);
      CHECK(ReadPair(package) == std::pair<std::string, std::string>("next a", "next b"));
      REQUIRE(fs::exists(backup));
      CHECK(ReadPair(backup) == std::pair<std::string, std::string>("current a", "current b"));
#endif
      CHECK_FALSE(fs::exists(ReplacedMarkerOf(backup)));
      CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
    });
  }
}

REX_TEST_CASE("each delete gets its own trash folder and start clears read-only trash",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "current save");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      WriteSave(backup, "old save");
      bool killed = false;
      {
        TestHookGuard hook([&](std::string_view event) {
          if (event == "delete:after_rename_save") {
            throw KillTest{};
          }
          return false;
        });
        try {
          (void)manager.DeleteContent(xuid, data);
        } catch (const KillTest&) {
          killed = true;
        }
      }
      CHECK(killed);
      REQUIRE(manager.CreateContent("save2", xuid, data));
      WriteSave(package, "retry save");
      REQUIRE(manager.CloseContent("save2"));
      REQUIRE(manager.DeleteContent(xuid, data));
      CHECK_FALSE(fs::exists(package));
      CHECK_FALSE(fs::exists(backup));
      const auto remaining = TrashSerialDirs(fixture.GetRoot(), profile);
      REQUIRE(remaining.size() == 1);
      CHECK(fs::exists(remaining[0] / "copy"));
      CHECK(fs::exists(remaining[0] / "save"));
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot, &profile](const fs::path& root) {
    CopyContents(snapshot, root);
    (void)profile;
#if defined(_WIN32)
    const auto trash = TrashRootPath(root, profile);
    std::error_code ec;
    for (fs::recursive_directory_iterator it(trash, ec), end; !ec && it != end; it.increment(ec)) {
      std::error_code type_ec;
      if (it->is_regular_file(type_ec) && !type_ec) {
        SetReadOnly(it->path());
      }
    }
#endif
  });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK_FALSE(manager.HasContent(xuid, data));
    CHECK_FALSE(fs::exists(TrashRootPath(next.GetRoot(), profile)));
    CHECK_FALSE(fs::exists(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
    CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a real delete with an unusable Backups path is refused", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "current save");
      std::ofstream(root / rex::string::to_path(legacy) / kTitleDir / "Backups", std::ios::binary)
          << "not a folder";
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backups =
          fixture.GetRoot() / rex::string::to_path(profile) / kTitleDir / "Backups";
      CHECK_FALSE(manager.DeleteContent(xuid, data).has_value());
      CHECK(fs::exists(package));
      CHECK(ReadSave(package) == "current save");
      CHECK(fs::is_regular_file(backups));
      CHECK_FALSE(fs::exists(TrashRootPath(fixture.GetRoot(), profile)));
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) ==
          "current save");
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a failed create clears the pending kept entry", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName), "current save");
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      manager.KeepContentBackup(xuid, data);
      CHECK(manager.HasUnclosedBackups());
      CHECK(ReadSave(backup) == "current save");
      std::ofstream blocker(package, std::ios::binary);
      blocker << "block";
      blocker.close();
      CHECK_FALSE(manager.CreateContent("save", xuid, data).has_value());
      CHECK_FALSE(manager.HasUnclosedBackups());
      std::error_code ec;
      fs::remove(package, ec);
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) ==
          "current save");
    CHECK_FALSE(fs::exists(BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName)));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("XamContentCreateInternal overwrites in place when Backups is a plain file",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "old save");
      std::ofstream(root / rex::string::to_path(legacy) / kTitleDir / "Backups", std::ios::binary)
          << "not a folder";
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backups =
          fixture.GetRoot() / rex::string::to_path(profile) / kTitleDir / "Backups";
      CHECK(CreateAlways(c) == 0);
      CHECK(fs::is_directory(package));
      WriteSave(package, "new save");
      REQUIRE(manager.CloseContent("save"));
      CHECK(ReadSave(package) == "new save");
      CHECK(fs::is_regular_file(backups));
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName)) == "new save");
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("an empty saved game folder is not a saved game", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    const std::string profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto list = [&] {
      return manager.ListContent(data.device_id, xuid, XContentType::kSavedGame, kTitleId);
    };
    fs::create_directories(package);

    CHECK_FALSE(manager.HasContent(xuid, data));
    CHECK(list().empty());

    // The title creates the save over the folder, and it exists while it is open and still empty.
    REQUIRE(manager.CreateContent("save", xuid, data));
    CHECK(manager.HasContent(xuid, data));
    CHECK(list().size() == 1);

    WriteSave(package, "new save");
    REQUIRE(manager.CloseContent("save"));
    CHECK(manager.HasContent(xuid, data));
    CHECK(list().size() == 1);
  });
}

REX_TEST_CASE("an open directory handle does not prevent reuse of an empty save",
              "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const auto xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto package =
        PackagePath(fixture.GetRoot(), manager.ProfileDirName(xuid), kSavedGameDir, kSaveName);
    fs::create_directories(package);
#if defined(_WIN32)
    HeldOpenFolder held(package);
#else
    const int fd = open(package.c_str(), O_RDONLY | O_DIRECTORY);
    REQUIRE(fd >= 0);
    const rex::ScopeGuard release([&] { close(fd); });
#endif
    REQUIRE(CreateAlways(c) == 0);
    WriteSave(package, "new save");
    REQUIRE(manager.CloseContent("save"));
    CHECK(ReadSave(package) == "new save");
  });
}

REX_TEST_CASE("overwriting an empty save leaves its good backup alone", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const auto profile = manager.ProfileDirName(c.GetRuntime().GetUserProfile().GetXUID());
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    fs::create_directories(package);
    WriteSave(backup, "previous");
    REQUIRE(CreateAlways(c) == 0);
    CHECK(ReadSave(backup) == "previous");
    WriteSave(package, "current");
    REQUIRE(manager.CloseContent("save"));
    CHECK(ReadSave(package) == "current");
    CHECK(ReadSave(backup) == "previous");
  });
}

REX_TEST_CASE("a package opened during staging blocks the prepared overwrite", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const auto xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    WriteSave(package, "current");
    WriteSave(backup, "previous");
    TestHookGuard hook([&](std::string_view event) {
      if (event == "keep:after_stage_file") {
        REQUIRE(manager.OpenContent("other", xuid,
                                    MakeData(XContentType::kSavedGame, kSaveName, xuid)));
      }
      return event == "keep:fail_rename_package" || event == "delete:fail_rename_save";
    });
    CHECK(CreateAlways(c) != 0);
    REQUIRE(manager.CloseContent("other"));
    CHECK_FALSE(manager.HasUnclosedBackups());
    CHECK(ReadSave(package) == "current");
    CHECK(ReadSave(backup) == "previous");
  });
}
