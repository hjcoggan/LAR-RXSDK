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
#else
#include <unistd.h>
#endif

#include "rex_test.h"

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

fs::path DeletedMarkerOf(const fs::path& backup) {
  return fs::path(backup.string() + ".deleted");
}

fs::path ReplacedMarkerOf(const fs::path& backup) {
  return fs::path(backup.string() + ".replaced");
}

fs::path StagingMarkerOf(const fs::path& backup) {
  return fs::path(backup.string() + ".staging");
}

fs::path RestoringMarkerOf(const fs::path& backup) {
  return fs::path(backup.string() + ".restoring");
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

void SetReadOnly(const fs::path& path) {
#if defined(_WIN32)
  const DWORD attributes = GetFileAttributesW(path.c_str());
  REQUIRE(attributes != INVALID_FILE_ATTRIBUTES);
  REQUIRE(SetFileAttributesW(path.c_str(), attributes | FILE_ATTRIBUTE_READONLY));
#else
  std::error_code ec;
  fs::permissions(path, fs::perms::owner_write, fs::perm_options::remove, ec);
  REQUIRE_FALSE(ec);
#endif
}

void SkipIfRoot() {
#if !defined(_WIN32)
  if (geteuid() == 0) {
    SKIP("the permission based test does not work as root");
  }
#endif
}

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

}  // namespace

REX_TEST_CASE("a finished rewrite keeps its copy and a restart restores nothing",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([&](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "old save");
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
    CHECK_FALSE(fs::exists(MarkerOf(backup)));
    CHECK_FALSE(manager.HasUnclosedBackups());
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a missing save is restored from its kept copy", "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    // CreateContent makes the empty package folder before the title writes anything, so the
    // real state after a cut save is an empty folder beside the copy. A thumbnail-only package
    // has no save data either.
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
    CHECK_FALSE(
        fs::exists(MarkerOf(BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "marked.sav"))));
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

REX_TEST_CASE("a held kept copy over three saves and restarts never replaces a save",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "save 0");
      const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
      WriteSave(backup, "copy 0");
      WriteMarker(backup);
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK(ReadSave(package) == "save 0");
      CHECK(ReadSave(backup) == "copy 0");

      std::unique_ptr<HeldOpenFile> held;
      if (fs::exists(backup / kSaveName)) {
        held = std::make_unique<HeldOpenFile>(backup / kSaveName);
      }
      REQUIRE(RewriteSave(c, package, data, "save 1"));
      CHECK(ReadSave(package) == "save 1");
#if defined(_WIN32)
      CHECK(ReadSave(backup) == "copy 0");
#else
      CHECK(ReadSave(backup) == "save 0");
#endif
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  for (int save = 2; save <= 3; ++save) {
    const fs::path next_snapshot = SnapshotPath();
    {
      KernelFixture fixture([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
      fixture.RunOnGuestThread([&fixture, &profile, save](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
        const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
        const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
        const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
        CHECK(ReadSave(package) == std::format("save {}", save - 1));
#if defined(_WIN32)
        CHECK(ReadSave(backup) == "copy 0");
#else
        CHECK(ReadSave(backup) == std::format("save {}", save - 2));
#endif

        std::unique_ptr<HeldOpenFile> held;
        if (fs::exists(backup / kSaveName)) {
          held = std::make_unique<HeldOpenFile>(backup / kSaveName);
        }
        const std::string content = std::format("save {}", save);
        REQUIRE(RewriteSave(c, package, data, content));
        CHECK(ReadSave(package) == content);
#if defined(_WIN32)
        CHECK(ReadSave(backup) == "copy 0");
#else
        CHECK(ReadSave(backup) == std::format("save {}", save - 1));
#endif
        CHECK_FALSE(manager.HasUnclosedBackups());
      });
      CopyContents(fixture.GetRoot(), next_snapshot);
    }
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
#if defined(_WIN32)
    CHECK(ReadSave(backup) == "copy 0");
#else
    CHECK(ReadSave(backup) == "save 2");
#endif
    CHECK_FALSE(fs::exists(MarkerOf(backup)));
    CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
    CHECK_FALSE(manager.HasUnclosedBackups());
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("a read-only kept copy over three saves and restarts never replaces a save",
              "[xam][content]") {
  SkipIfRoot();
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "save 0");
      const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
      WriteSave(backup, "copy 0");
      WriteMarker(backup);
      SetReadOnly(backup);
      SetReadOnly(backup / kSaveName);
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK(ReadSave(package) == "save 0");
      CHECK(ReadSave(backup) == "copy 0");
      REQUIRE(RewriteSave(c, package, data, "save 1"));
      CHECK(ReadSave(package) == "save 1");
      CHECK(ReadSave(backup) == "copy 0");
      CHECK_FALSE(manager.HasUnclosedBackups());
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  for (int save = 2; save <= 3; ++save) {
    const fs::path next_snapshot = SnapshotPath();
    {
      KernelFixture fixture([&snapshot, &profile](const fs::path& root) {
        CopyContents(snapshot, root);
        const auto backup = BackupPath(root, profile, kSavedGameDir, kSaveName);
        SetReadOnly(backup);
        SetReadOnly(backup / kSaveName);
      });
      fixture.RunOnGuestThread([&fixture, &profile, save](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
        const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
        const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
        const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
        CHECK(ReadSave(package) == std::format("save {}", save - 1));
        CHECK(ReadSave(backup) == "copy 0");
        const std::string content = std::format("save {}", save);
        REQUIRE(RewriteSave(c, package, data, content));
        CHECK(ReadSave(package) == content);
        CHECK(ReadSave(backup) == "copy 0");
        CHECK_FALSE(manager.HasUnclosedBackups());
      });
      CopyContents(fixture.GetRoot(), next_snapshot);
    }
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
    CHECK_FALSE(manager.HasUnclosedBackups());
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("deleting a save removes its kept copy and it never comes back", "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "current save");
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
      CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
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
    CHECK_FALSE(manager.HasContent(xuid, data));
    CHECK_FALSE(fs::exists(package));
    CHECK_FALSE(fs::exists(backup));
    CHECK_FALSE(fs::exists(MarkerOf(backup)));
    CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("deleting a save whose kept copy cannot be removed keeps it from returning",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "current save");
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
      std::unique_ptr<HeldOpenFile> held;
      if (fs::exists(backup / kSaveName)) {
        held = std::make_unique<HeldOpenFile>(backup / kSaveName);
      }
      REQUIRE(manager.DeleteContent(xuid, data));
      CHECK_FALSE(fs::exists(package));
      CHECK_FALSE(fs::exists(MarkerOf(backup)));
#if defined(_WIN32)
      CHECK(fs::exists(DeletedMarkerOf(backup)));
      CHECK(fs::exists(backup));
#else
      CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
      CHECK_FALSE(fs::exists(backup));
#endif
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
    CHECK_FALSE(manager.HasContent(xuid, data));
    CHECK_FALSE(fs::exists(package));
    CHECK_FALSE(fs::exists(backup));
    CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
  });
  RemoveAllForce(snapshot);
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
    CHECK_FALSE(manager.HasUnclosedBackups());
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
    CHECK_FALSE(manager.HasUnclosedBackups());
  });
}

REX_TEST_CASE("an empty or zero-length kept copy is never restored", "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    const auto empty = BackupPath(root, legacy, kSavedGameDir, "empty.sav");
    fs::create_directories(empty);
    WriteMarker(empty);
    const auto zero = BackupPath(root, legacy, kSavedGameDir, "zero.sav");
    fs::create_directories(zero);
    std::ofstream(zero / kSaveName, std::ios::binary) << "";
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

REX_TEST_CASE("an empty or never-written package does not replace a good kept copy",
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
      const auto empty_backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "empty.sav");
      const auto zero_backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "zero.sav");
      const auto thumb_pkg = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "thumb.sav");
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
    const auto empty_data = MakeData(XContentType::kSavedGame, "empty.sav", xuid);
    const auto zero_data = MakeData(XContentType::kSavedGame, "zero.sav", xuid);
    const auto thumb_data = MakeData(XContentType::kSavedGame, "thumb.sav", xuid);
    const auto empty_package = PackagePath(next.GetRoot(), profile, kSavedGameDir, "empty.sav");
    const auto zero_package = PackagePath(next.GetRoot(), profile, kSavedGameDir, "zero.sav");
    const auto thumb_package = PackagePath(next.GetRoot(), profile, kSavedGameDir, "thumb.sav");
    const auto empty_backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, "empty.sav");
    const auto zero_backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, "zero.sav");
    const auto thumb_backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, "thumb.sav");
    CHECK(manager.HasContent(xuid, empty_data));
    CHECK(manager.HasContent(xuid, zero_data));
    CHECK(manager.HasContent(xuid, thumb_data));
    CHECK(ReadSave(empty_package) == "good empty-package backup");
    CHECK(ReadSave(zero_package) == "good zero-package backup");
    CHECK(ReadSave(thumb_package) == "good thumb backup");
    CHECK_FALSE(fs::exists(empty_backup));
    CHECK_FALSE(fs::exists(zero_backup));
    CHECK_FALSE(fs::exists(thumb_backup));
    CHECK_FALSE(manager.HasUnclosedBackups());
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

      // The title had created an empty package before its first save.
      fs::create_directories(package);
      REQUIRE(RewriteSave(c, package, data, "first save"));
      CHECK(ReadSave(package) == "first save");
      CHECK_FALSE(fs::exists(backup));

      REQUIRE(RewriteSave(c, package, data, "second save"));
      CHECK(ReadSave(package) == "second save");
      CHECK(ReadSave(backup) == "first save");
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
    CHECK(ReadSave(package) == "second save");
    CHECK(ReadSave(backup) == "first save");
    CHECK_FALSE(fs::exists(MarkerOf(backup)));
    CHECK_FALSE(manager.HasUnclosedBackups());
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
      CHECK(ReadSave(package) == std::format("second {}", i));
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
      CHECK_FALSE(fs::exists(DeletedMarkerOf(entries[i])));
    }
    CHECK_FALSE(manager.HasUnclosedBackups());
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
      REQUIRE(manager.DeleteContent(xuid, data));
      CHECK_FALSE(fs::exists(package));
      CHECK(ReadSave(backup) == "v1");
      CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
      CHECK(manager.HasUnclosedBackups());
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
    CHECK(ReadSave(package) == "v1");
    CHECK_FALSE(fs::exists(backup));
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
      CHECK_FALSE(fs::exists(package));
      REQUIRE(fs::exists(backup));
      CHECK(ReadSave(backup) == "v1");
      CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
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
    const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadSave(package) == "v1");
    CHECK_FALSE(fs::exists(backup));
  });
  RemoveAllForce(snapshot);
}

REX_TEST_CASE("delete removes the copy before the save and refuses without a tombstone",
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

    bool package_there_at_copy = false;
    bool backup_gone_at_save = false;
    std::vector<std::string> events;
    {
      TestHookGuard hook([&](std::string_view event) {
        events.emplace_back(event);
        if (event == "delete:before_remove_kept") {
          package_there_at_copy = fs::exists(package);
        }
        if (event == "delete:before_remove_save") {
          backup_gone_at_save = !fs::exists(backup);
        }
        return false;
      });
      REQUIRE(manager.DeleteContent(xuid, data));
    }
    CHECK(package_there_at_copy);
    CHECK(backup_gone_at_save);
    CHECK(std::find(events.begin(), events.end(), "delete:before_remove_kept") != events.end());
    CHECK(std::find(events.begin(), events.end(), "delete:before_remove_save") != events.end());

    WriteSave(package, "current save");
    WriteSave(backup, "old save");
    {
      TestHookGuard hook([&](std::string_view event) {
        return event == "delete:fail_remove_kept" || event == "delete:fail_write_tombstone";
      });
      auto refused = manager.DeleteContent(xuid, data);
      CHECK_FALSE(refused.has_value());
      CHECK(fs::exists(package));
      CHECK(ReadSave(package) == "current save");
      CHECK(fs::exists(backup));
      CHECK(ReadSave(backup) == "old save");
      CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
    }
    REQUIRE(manager.DeleteContent(xuid, data));
    CHECK_FALSE(fs::exists(package));
    CHECK_FALSE(fs::exists(backup));
  });
}

REX_TEST_CASE("a rewrite removes a leftover tombstone before moving the save into its slot",
              "[xam][content]") {
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "current save");
    const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
    WriteSave(backup, "deleted copy");
    std::ofstream(DeletedMarkerOf(backup), std::ios::binary) << "deleted\n";
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    const std::string profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);

    {
      TestHookGuard hook(
          [&](std::string_view event) { return event == "keep:fail_remove_tombstone"; });
      manager.KeepContentBackup(xuid, data);
    }
    CHECK(ReadSave(backup) == "deleted copy");
    CHECK(fs::exists(DeletedMarkerOf(backup)));
    CHECK_FALSE(fs::exists(package));

    WriteSave(package, "current save");
    WriteSave(backup, "deleted copy");
    std::ofstream(DeletedMarkerOf(backup), std::ios::binary) << "deleted\n";
    std::vector<std::string> events;
    {
      TestHookGuard hook([&](std::string_view event) {
        events.emplace_back(event);
        return false;
      });
      REQUIRE(RewriteSave(c, package, data, "new save"));
    }
    CHECK(ReadSave(backup) == "current save");
    CHECK(ReadSave(package) == "new save");
    CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
    const auto tombstone_step =
        std::find(events.begin(), events.end(), "keep:after_tombstone_remove");
    const auto old_aside_step =
        std::find(events.begin(), events.end(), "keep:before_rename_old_aside");
    const auto package_step = std::find(events.begin(), events.end(), "keep:before_rename_package");
    REQUIRE(tombstone_step != events.end());
    REQUIRE(old_aside_step != events.end());
    REQUIRE(package_step != events.end());
    CHECK(tombstone_step < old_aside_step);
    CHECK(old_aside_step < package_step);
  });
}

REX_TEST_CASE("replacing a two-file kept copy is whole or nothing when a file or folder is held",
              "[xam][content]") {
  for (int hold_folder = 0; hold_folder <= 1; ++hold_folder) {
    KernelFixture fixture([](const fs::path& root) {
      const std::string legacy = LegacyProfileDir();
      WriteSaveFiles(PackagePath(root, legacy, kSavedGameDir, kSaveName),
                     {{"a.sav", "new a"}, {"b.sav", "new b"}});
      const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
      WriteSaveFiles(backup, {{"a.sav", "old a"}, {"b.sav", "old b"}});
      WriteMarker(backup);
    });
    fixture.RunOnGuestThread([&fixture, hold_folder](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      const std::string profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      std::unique_ptr<HeldOpenFile> held_file;
      std::unique_ptr<HeldOpenFolder> held_folder;
      if (hold_folder) {
        held_folder = std::make_unique<HeldOpenFolder>(backup);
      } else {
        held_file = std::make_unique<HeldOpenFile>(backup / rex::string::to_path("b.sav"));
      }
      manager.KeepContentBackup(xuid, data);
      if (manager.HasContent(xuid, data)) {
        REQUIRE(manager.DeleteContent(xuid, data));
      }
      REQUIRE(manager.CreateContent("save", xuid, data));
      WriteSaveFiles(package, {{"a.sav", "next a"}, {"b.sav", "next b"}});
      REQUIRE(manager.CloseContent("save"));

      CHECK(ReadFileContents(package, "a.sav") == "next a");
      CHECK(ReadFileContents(package, "b.sav") == "next b");
      REQUIRE(fs::exists(backup));
      const std::string a = ReadFileContents(backup, "a.sav");
      const std::string b = ReadFileContents(backup, "b.sav");
      const bool old_pair = a == "old a" && b == "old b";
      const bool current_pair = a == "new a" && b == "new b";
      CHECK((old_pair || current_pair));
      const auto aside = ReplacedMarkerOf(backup);
      if (fs::exists(aside)) {
        CHECK(ReadFileContents(aside, "a.sav") == "old a");
        CHECK(ReadFileContents(aside, "b.sav") == "old b");
      }
      CHECK_FALSE(fs::exists(StagingMarkerOf(backup)));
    });
  }
}

REX_TEST_CASE("a forced rename failure copies the save into the kept slot", "[xam][content]") {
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
        return event == "keep:fail_rename_package";
      });
      REQUIRE(RewriteSave(c, package, data, "new save"));
    }
    CHECK(ReadSave(backup) == "old save");
    CHECK(ReadSave(package) == "new save");
    CHECK_FALSE(fs::exists(StagingMarkerOf(backup)));
    CHECK_FALSE(fs::exists(ReplacedMarkerOf(backup)));
    const auto before_copy = std::find(events.begin(), events.end(), "keep:before_stage_copy");
    const auto after_rename = std::find(events.begin(), events.end(), "keep:after_stage_rename");
    CHECK(before_copy != events.end());
    CHECK(after_rename != events.end());
  });
}

REX_TEST_CASE("a restore whose rename fails copies the kept copy into a staged folder",
              "[xam][content]") {
  std::vector<std::string> events;
  TestHookGuard hook([&](std::string_view event) {
    events.emplace_back(event);
    return event == "restore:fail_rename";
  });
  KernelFixture fixture([](const fs::path& root) {
    const std::string legacy = LegacyProfileDir();
    fs::create_directories(PackagePath(root, legacy, kSavedGameDir, kSaveName));
    const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
    WriteSaveFiles(backup, {{"a.sav", "old a"}, {"b.sav", "old b"}});
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    const std::string profile = manager.ProfileDirName(xuid);
    const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK(manager.HasContent(xuid, data));
    CHECK(ReadFileContents(package, "a.sav") == "old a");
    CHECK(ReadFileContents(package, "b.sav") == "old b");
    CHECK_FALSE(fs::exists(backup));
    CHECK_FALSE(fs::exists(RestoringMarkerOf(backup)));
  });
  CHECK(std::find(events.begin(), events.end(), "restore:before_copy") != events.end());
  CHECK(std::find(events.begin(), events.end(), "restore:after_copy") != events.end());
}

REX_TEST_CASE("a held deleted copy is not restored even beside an empty save folder",
              "[xam][content]") {
  const fs::path snapshot = SnapshotPath();
  std::string profile;
  std::unique_ptr<HeldOpenFile> held;
  {
    KernelFixture fixture([&](const fs::path& root) {
      // Seed under the current profile folder; a held file inside a legacy folder would block
      // the profile folder rename at start.
      const std::string_view profile_dir = "User";
      fs::create_directories(PackagePath(root, profile_dir, kSavedGameDir, kSaveName));
      const auto backup = BackupPath(root, profile_dir, kSavedGameDir, kSaveName);
      WriteSave(backup, "deleted save");
      std::ofstream(DeletedMarkerOf(backup), std::ios::binary) << "deleted\n";
      held = std::make_unique<HeldOpenFile>(backup / kSaveName);
    });
    fixture.RunOnGuestThread([&fixture, &profile](Caller& c) {
      auto& manager = c.GetRuntime().GetContentManager();
      const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
      const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
      profile = manager.ProfileDirName(xuid);
      const auto package = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
      CHECK_FALSE(manager.HasContent(xuid, data));
      CHECK_FALSE(fs::exists(package));
#if defined(_WIN32)
      CHECK(fs::exists(DeletedMarkerOf(backup)));
      CHECK(fs::exists(backup));
#else
      CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
      CHECK_FALSE(fs::exists(backup));
#endif
    });
    CopyContents(fixture.GetRoot(), snapshot);
  }
  held.reset();
  KernelFixture next([&snapshot](const fs::path& root) { CopyContents(snapshot, root); });
  next.RunOnGuestThread([&next, &profile](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
    const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
    const auto backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
    CHECK_FALSE(manager.HasContent(xuid, data));
    CHECK_FALSE(fs::exists(package));
    CHECK_FALSE(fs::exists(backup));
    CHECK_FALSE(fs::exists(DeletedMarkerOf(backup)));
  });
  RemoveAllForce(snapshot);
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

REX_TEST_CASE("a kill at each step of delete leaves the save or finishes the delete",
              "[xam][content]") {
  struct Mode {
    bool force_tombstone;
    std::vector<std::string> events;
  };
  const std::vector<Mode> modes = {
      {false,
       {"delete:before_remove_kept", "delete:after_remove_kept", "delete:before_remove_save",
        "delete:after_remove_save", "delete:after_remove_header"}},
      {true,
       {"delete:before_remove_kept", "delete:after_remove_kept", "delete:before_write_tombstone",
        "delete:after_write_tombstone", "delete:before_remove_save", "delete:after_remove_save",
        "delete:after_remove_header"}}};
  for (const Mode& mode : modes) {
    for (const std::string& target : mode.events) {
      const fs::path snapshot = SnapshotPath();
      std::string profile;
      {
        KernelFixture fixture([](const fs::path& root) {
          WriteSave(PackagePath(root, LegacyProfileDir(), kSavedGameDir, kSaveName),
                    "current save");
        });
        fixture.RunOnGuestThread([&fixture, &profile, mode, &target](Caller& c) {
          auto& manager = c.GetRuntime().GetContentManager();
          const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
          const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
          profile = manager.ProfileDirName(xuid);
          const auto backup = BackupPath(fixture.GetRoot(), profile, kSavedGameDir, kSaveName);
          WriteSave(backup, "old save");
          WriteMarker(backup);
          bool killed = false;
          {
            TestHookGuard hook([&](std::string_view event) {
              if (mode.force_tombstone && event == "delete:fail_remove_kept") {
                return true;
              }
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
      next.RunOnGuestThread([&next, &profile](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
        const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
        const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
        std::error_code ec;
        if (fs::exists(package, ec) && !ec) {
          CHECK(ReadSave(package) == "current save");
        } else {
          CHECK_FALSE(manager.HasContent(xuid, data));
        }
      });
      RemoveAllForce(snapshot);
    }
  }
}

REX_TEST_CASE("a kill at each step of a rewrite keeps the last save", "[xam][content]") {
  struct Mode {
    bool force_copy_fallback;
    bool with_tombstone;
    std::vector<std::string> events;
  };
  const std::vector<Mode> modes = {
      {false,
       true,
       {"keep:before_tombstone_remove", "keep:after_tombstone_remove",
        "keep:before_rename_old_aside", "keep:after_rename_old_aside", "keep:before_rename_package",
        "keep:after_rename_package", "keep:after_place_copy", "keep:before_aside_cleanup",
        "keep:after_aside_cleanup"}},
      {true,
       false,
       {"keep:before_stage_copy", "keep:after_stage_copy", "keep:before_stage_rename",
        "keep:after_stage_rename", "keep:after_place_copy", "keep:before_discard_package",
        "keep:after_discard_package", "keep:before_aside_cleanup", "keep:after_aside_cleanup"}}};
  for (const Mode& mode : modes) {
    for (const std::string& target : mode.events) {
      const fs::path snapshot = SnapshotPath();
      std::string profile;
      {
        KernelFixture fixture([&mode](const fs::path& root) {
          const std::string legacy = LegacyProfileDir();
          WriteSave(PackagePath(root, legacy, kSavedGameDir, kSaveName), "current save");
          const auto backup = BackupPath(root, legacy, kSavedGameDir, kSaveName);
          WriteSave(backup, "older save");
          if (mode.with_tombstone) {
            std::ofstream(DeletedMarkerOf(backup), std::ios::binary) << "deleted\n";
          }
        });
        fixture.RunOnGuestThread([&profile, mode, &target](Caller& c) {
          auto& manager = c.GetRuntime().GetContentManager();
          const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
          const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
          profile = manager.ProfileDirName(xuid);
          bool killed = false;
          {
            TestHookGuard hook([&](std::string_view event) {
              if (mode.force_copy_fallback && event == "keep:fail_rename_package") {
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
      next.RunOnGuestThread([&next, &profile](Caller& c) {
        auto& manager = c.GetRuntime().GetContentManager();
        const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
        const auto data = MakeData(XContentType::kSavedGame, kSaveName, xuid);
        const auto package = PackagePath(next.GetRoot(), profile, kSavedGameDir, kSaveName);
        CHECK(manager.HasContent(xuid, data));
        CHECK(ReadSave(package) == "current save");
      });
      RemoveAllForce(snapshot);
    }
  }
}
