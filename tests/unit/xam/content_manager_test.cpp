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
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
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

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

namespace fs = std::filesystem;
using rex::kernel::XCONTENT_AGGREGATE_DATA;
using rex::kernel::XContentType;

constexpr rex::u32 kTitleId = 0x545407F8;
constexpr std::string_view kTitleDir = "545407F8";
constexpr std::string_view kSavedGameDir = "00000001";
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
    // A kept copy from a rewrite that ended before the title created the new package. One has a
    // leftover marker and one has none; both are restored because the save is missing.
    const auto plain = BackupPath(root, legacy, kSavedGameDir, "plain.sav");
    WriteSave(plain, "plain old save");
    const auto marked = BackupPath(root, legacy, kSavedGameDir, "marked.sav");
    WriteSave(marked, "marked old save");
    WriteMarker(marked);
  });
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const rex::u64 xuid = c.GetRuntime().GetUserProfile().GetXUID();
    const std::string profile = manager.ProfileDirName(xuid);
    const auto plain = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "plain.sav");
    const auto marked = PackagePath(fixture.GetRoot(), profile, kSavedGameDir, "marked.sav");
    CHECK(ReadSave(plain) == "plain old save");
    CHECK(ReadSave(marked) == "marked old save");
    CHECK_FALSE(fs::exists(BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "plain.sav")));
    CHECK_FALSE(fs::exists(BackupPath(fixture.GetRoot(), profile, kSavedGameDir, "marked.sav")));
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
      fs::create_directories(empty_pkg);
      WriteSave(zero_pkg, "");
      WriteSave(empty_backup, "good empty-package backup");
      WriteSave(zero_backup, "good zero-package backup");
      manager.KeepContentBackup(xuid, MakeData(XContentType::kSavedGame, "empty.sav", xuid));
      manager.KeepContentBackup(xuid, MakeData(XContentType::kSavedGame, "zero.sav", xuid));
      CHECK_FALSE(fs::exists(empty_pkg));
      CHECK_FALSE(fs::exists(zero_pkg));
      CHECK(ReadSave(empty_backup) == "good empty-package backup");
      CHECK(ReadSave(zero_backup) == "good zero-package backup");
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
    const auto empty_package = PackagePath(next.GetRoot(), profile, kSavedGameDir, "empty.sav");
    const auto zero_package = PackagePath(next.GetRoot(), profile, kSavedGameDir, "zero.sav");
    const auto empty_backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, "empty.sav");
    const auto zero_backup = BackupPath(next.GetRoot(), profile, kSavedGameDir, "zero.sav");
    CHECK(manager.HasContent(xuid, empty_data));
    CHECK(manager.HasContent(xuid, zero_data));
    CHECK(ReadSave(empty_package) == "good empty-package backup");
    CHECK(ReadSave(zero_package) == "good zero-package backup");
    CHECK_FALSE(fs::exists(empty_backup));
    CHECK_FALSE(fs::exists(zero_backup));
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
