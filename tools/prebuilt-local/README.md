# Prebuilt SDKs, built by hand

The current recipes use LLVM 23.1.7: llvm-mingw 20261202 on Windows and Linux kit 6. They require Python 3 on both
hosts and record both compiler version lines and SHA-256 hashes of the packaged runtime files in
`lar-sdk-bundle.json`. Kit 6 uses its own install folder; existing kit 5 and LLVM 20 package assets are retained.
The descriptions of the former LLVM 20 pins below are historical. A new SDK commit produces a distinct release.
Vulkan headers and VMA now come from the SDK's pinned submodules, so these Windows and Linux builds do not require
an external Vulkan SDK.

These scripts build the SDK for the LARecomp launcher on a PC and upload it as the release `sdk-<first 12 digits of
the commit>`, which the launcher's setup downloads. They are the only way it is built: the branch has no GitHub Actions
workflow (the `prebuilt-sdk.yaml` they were first written to copy was removed on 2026-11-08, so nothing runs on the
account's Actions). Where a comment in them says "the workflow", it means the job that step stands for; the pins in the
scripts are the source of truth.

**These scripts are written for the SDK built on upstream rexglue-sdk v0.11.0 (2026-11-18) and have not been run against it.**
What changed from the v0.10 scripts: the install is about 19 DLLs (6 linked libraries, 12 provider modules, SDL3) instead of
`rexruntime.dll` and `rexgpu-xenos.dll`; the Vulkan headers and VMA come from pinned submodules;
`REXGLUE_USE_VULKAN` is gone and the options are `REXGLUE_ENABLE_TRACY=OFF`,
`REXGLUE_BUILD_TESTS=OFF` and `REXGLUE_REGISTER_PACKAGE=OFF`; SDL3 is a shared library. The CHECK list at the end says what
is open.

**The workflow is the source of truth.** The scripts repeat its steps (same pins, same edits, same configure line, same
checks, same file names, same json). If you change one, change the other. Each build script compares its pins and the
texts that end up in the bundle with the workflow file at the start and stops when they differ. What the workflow in turn
repeats from the launcher (`tools.json`, `tools-linux.json`, `SdkStep`, `LinuxBuild`) is listed in `docs/prebuilt-sdk.md`.

| File | What it does | Runs on |
|---|---|---|
| `build-windows.ps1 -Commit <sha> -Out <dir>` with either `-Tools <dir>` or `-DownloadTools` | the workflow's `windows` job: llvm-mingw build, `.zip`, `.sha256` | Windows PowerShell 5.1 |
| `build-linux.sh <sha> <outdir>` | the workflow's `linux` job: the launcher's kit, `.tar.br`, `.sha256` | Linux or WSL |
| `build-macos.sh <sha> <outdir>` | the macOS Apple silicon SDK: Apple clang, `.tar.gz`, `.sha256`, `fragment-macos.json` | macOS 26+, Apple silicon, Command Line Tools or Xcode |
| `build-macos-dxc.sh <sdk-sha> <outdir>` | the pinned DirectXShaderCompiler v1.9.2609 library for macOS arm64: `.tar.gz`, `.sha256`, `fragment-macos-dxc.json` | the same Mac |
| `manifest.py <sha> <outdir> [--merge-existing FILE]` | the workflow's `manifest` job: `sdk-prebuilt-<12>.json` (`--merge-existing` keeps the entries already in a live json, byte for byte) | Python 3, either side |
| `upload.ps1 -Commit <sha> -Out <dir> [-DryRun]` | makes the release if needed, uploads the files, the json last | Windows, needs `gh` signed in |

## Order

Use the 40-digit commit of the head of the `LARecomp` branch on GitHub (the launcher asks for the release of that commit;
`git ls-remote https://github.com/mzzvxm/LAR-RXSDK.git refs/heads/LARecomp`). It has to be pushed: the scripts clone it from
GitHub, and the release's tag is made on it. Use one short `<out folder>` for everything
(FFmpeg's tree has paths near Windows' 260 character limit).

1. **Windows SDK** (nothing else heavy running; a build overlapping a game measurement spoils both):

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File '<SDK checkout>\tools\prebuilt-local\build-windows.ps1' `
     -Commit '<40 digits>' -Out '<out folder>' -Tools '<tools folder>'
   ```

   `-Tools <tools folder>` selects local copies by folder name, with downloads as a fallback; the compiler versions are checked afterwards.
   `-DownloadTools` skips the local lookup and uses the pinned toolchain under `<out folder>\tools-dl`.
   `-Clean` starts from nothing, `-Jobs N` limits the compilers, `-SubmoduleDonor ''` stops it borrowing the submodule
   objects. This is also the default. Pass `-SubmoduleDonor '<donor checkout>'` to borrow objects from a local SDK checkout.
   Any submodule objects absent from the donor are downloaded.

2. **Linux SDK**, after the Windows build has finished:

   ```bash
   wsl -- bash '<SDK checkout>/tools/prebuilt-local/build-linux.sh' '<40 digits>' '<out folder>'
   ```

   The kit pieces (LLVM, sysroot, CMake, Ninja) are taken from `~/kit/out` when their SHA-256 and size are the pinned ones
   (they are, as of 2026-11-08, so nothing is downloaded and the not yet public `linux-kit-5` release is not needed for
   this), else downloaded from the pinned URLs. Settings are environment variables, listed at the top of the script
   (`JOBS`, `KIT`, `WORK_BASE`, `CLEAN=1`). Vulkan headers and VMA are supplied by the pinned submodules.

3. **macOS SDK and shader compiler**, on an Apple silicon Mac with macOS 26 or later and the Command Line Tools or
   Xcode selected (`xcode-select -p`), with CMake and Ninja on `PATH`:

   ```bash
   export WORK_BASE="$HOME/prebuilt-sdk-work" JOBS=4
   export PRIVATE_ROOTS_FILE="$HOME/private-roots.json"
   bash '<SDK checkout>/tools/prebuilt-local/build-macos.sh' '<40 digits>' '<out folder>'
   bash '<SDK checkout>/tools/prebuilt-local/build-macos-dxc.sh' '<40 digits>' '<out folder>'
   ```

   `build-macos.sh` repeats the launcher's Mac configure (preset `mac-arm64`, no Vulkan, Tracy off, tests off, Release,
   `CMAKE_OSX_DEPLOYMENT_TARGET=26.0`, `CMAKE_OSX_ARCHITECTURES=arm64`, no package registry write). It keeps host
   libraries out (`SDL_HIDAPI_LIBUSB=OFF`, `/opt/homebrew` and `/usr/local` ignored, no `PKG_CONFIG_PATH`), remaps the
   source and build paths, uses a temporary `HOME` and `TMPDIR` under the work folder, writes
   `lar-sdk-bundle.json` with `sdkCommit`, `toolchain: macos-arm64`, `options`, `architecture: arm64`,
   `macosDeploymentTarget: 26.0` and the Apple clang version lines, and checks the launcher's Mac required files,
   the `-dev.g<commit prefix>` stamp in `include/rex/version.h`, links, `otool -L` (only `/usr/lib`, `/System/Library`,
   `/Library/Apple` or `@rpath`/`@loader_path` inside the package), arm64, `minos 26.0`, `rexglue --version`, and
   private paths with `package_paths.py` (`macos_workspace` is its Mac root category; without
   `PRIVATE_ROOTS_FILE` it checks the build's own folders).

   `build-macos-dxc.sh` clones `microsoft/DirectXShaderCompiler` at `v1.9.2609`
   (`01b62ad47db7dee3dd33f90e7339cf9e860b3f93`) and builds only `libdxcompiler.dylib` (`dxcompiler` target) with
   the launcher's `MacDxcBuild` options plus `arm64`, deployment target 26.0 and the same path remapping. The
   archive holds `lib/libdxcompiler.dylib`, the DXC licence files and `dxc-macos.json` (`dxcVersion`, `dxcCommit`,
   `architecture`, `macosDeploymentTarget`). It is an asset of the same `sdk-<12>` release as the Mac SDK.

4. **The json**, from either side:

   ```
   python -I "<SDK checkout>/tools/prebuilt-local/manifest.py" "<40 digits>" "<out folder>"
   ```

   It measures the archives, cross-checks the `.sha256` files, the `fragment-*.json` the builds wrote, the zip's
   `lar-sdk-bundle.json`, the Mac tar.gz's `lar-sdk-bundle.json` and `dxc-macos.json`, and writes
   `sdk-prebuilt-<12>.json` with an entry for each platform that is there (`sdkPrebuilt`, `sdkPrebuiltLinux`,
   `sdkPrebuiltMac` and `sdkPrebuiltMacDxc`; one platform alone is fine; the launcher builds the rest on the player's PC).
   To add platforms to a release that already has a json (for example Mac packages for a commit that already
   publishes Windows and Linux), download the live `sdk-prebuilt-<12>.json` and pass it with `--merge-existing`:

   ```
   python -I "<SDK checkout>/tools/prebuilt-local/manifest.py" "<40 digits>" "<out folder>" `
     --merge-existing "<downloaded sdk-prebuilt-<12>.json>"
   ```

   The entries that are not built here are copied byte for byte and the new entries are added after them.

5. **Upload**, the main session only (it writes to GitHub). First `-DryRun`, then for real:

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\upload.ps1 -Commit '<40 digits>' -Out '<out folder>' -DryRun
   ```

   It checks the account's push access and that the commit exists on GitHub, reads the live `sdk-prebuilt-<12>.json`
   first and refuses a json that would drop an entry the live release has (use `--merge-existing` above), checks the
   files against the json, makes the pre-release `sdk-<12>` (title "Prebuilt SDK <12>", the workflow's text,
   `--latest=false`, tag on the commit) if it is missing, uploads the archives and `.sha256` files that are new or
   changed with `--clobber`, then the json last, then reads the release back and compares names and sizes. An upload
   that only adds entries keeps the live json in place while its archives upload; one that replaces an entry the live
   json names takes the old json away first, so the release reads as unfinished until the new json is uploaded. The
   live json downloaded at the start is kept as `live-sdk-prebuilt-<12>.json` in `<out folder>`, and the local json is
   uploaded last; the script prints the exact recovery command (`gh release upload <tag> "<out folder>\sdk-prebuilt-<12>.json" --clobber`)
   and a rerun with that json uploads only the json when the archives are already on the release.

   To replace a changed Mac package on a live release: download the live Windows and Linux archives and `.sha256`
   files into a full `<out folder>`, add the new Mac archives and fragments, run `manifest.py <sha> <out folder>`
   without `--merge-existing` (the json lists every platform and the changed Mac hashes), dry-run, and upload. The
   upload validates every new file first, takes the old json away just before uploading the changed archives, and
   uploads the json last; if that last step fails, use the printed `gh release upload <tag> "<out folder>\sdk-prebuilt-<12>.json" --clobber`
   (the live json from before the run is kept in `live-sdk-prebuilt-<12>.json`). A rerun after the failure uploads just
   the json because the archives are already on the release.

6. Afterwards delete `<out>\work` (several GB), in WSL `~/prebuilt-sdk-work/<commit>` and on the Mac
   `$WORK_BASE/<commit>` and `$WORK_BASE/dxc-1.9.2609`.

## Time and space (estimates, none of this has been run end to end)

| | Windows | Linux (WSL) |
|---|---|---|
| Clone and submodules | 1 to 5 min (the donor saves the big downloads) | 1 to 5 min |
| Kit | none (the PC's tools) | 2 to 3 min the first time (unpacking LLVM and the sysroot), then reused |
| Configure | about 1 min | 1 to 2 min |
| Build | 3 to 10 min | 5 to 15 min |
| Install, checks, archive | about 1 min (a 19 MB zip) | 2 to 3 min (`brotli -q 11` is slow) |
| Disk | 2 to 3 GB in `work`, a 19 MB result | the same, plus about 1.5 GB for the kit |

The WSL VM gets half of the PC's RAM by default; if the Linux build runs out of memory use `JOBS=8` (or lower).

| | Apple silicon Mac |
|---|---|
| Clone and submodules | about 1 min |
| Configure | about 15 s |
| SDK build, install and pack | about 2 min (a 7.4 MB `.tar.gz`) |
| Shader compiler (DirectXShaderCompiler v1.9.2609) | about 4 to 5 min |
| Disk | about 3 GB in `work`, about 25 MB of results |

The Mac SDK package compatibility rule: arm64 Mach-O, minimum macOS 26.0 (the scripts pass `-Werror=unguarded-availability-new`
and prefix maps to C, C++, OBJC and OBJCXX; SDL3's own CMake adds `-w`, which silences that flag inside SDL3, so its 21
Objective-C commands were separately audited with `-w` removed and `-fsyntax-only`: 21/21 exit 0, 0 availability
diagnostics on this Mac/compiler; the DXC build has no ObjC and no `-w` commands),
the system libc++ (no C++ runtime is shipped by the SDK), the exported headers and targets (including
`-fexperimental-library` on `rexbase`), and no dependency outside the system libraries and the SDK itself (`otool -L` on
every binary; every `@rpath` name must be a library inside the package). The public headers use `std::jthread`,
`std::stop_token`, `std::expected`, `std::format` and `std::ranges`; on the build Mac (Apple clang 21, libc++ 22.1.6)
the exported `-fexperimental-library` gates only PSTL, TZDB, syncstream and optional-iterator features, none used by the
headers, and `std::jthread` compiles without the flag; older libc++ kept some used types behind it and the exported
flag applies to consumers;
the launcher therefore takes the prebuilt packages only when the Mac's Apple clang major is the one recorded in the
bundle (`appleClangMajor`), after checking the Apple clang 17 floor and macOS 26 SDK. Otherwise it builds both here with
a plain reason. The bundle also records `libcxxVersion`, `macosSdkVersion` and the compiler lines; the architecture,
deployment target, commit and build options are checked.

## What differs from the workflow

- **Where it is built**: the scripts run locally and use the workflow's release text.
- **Windows tools**: the PC's copies of llvm-mingw, CMake and Ninja when they are the pinned versions (checked by folder
  name and `--version`, not by hash), else the pinned downloads.
- **Windows git**: the PC's git, with `core.longpaths` on and `core.symlinks` off for the run only (the runner's setup);
  nothing in the user's git configuration changes. Line endings follow the PC's system configuration (`core.autocrlf`
  true, like the runner's).
- **The zip** is written entry by entry (forward slashes, Deflate at its best) instead of with `CreateFromDirectory`, so
  that it does not depend on the .NET version; the entry names are checked for backslashes. The `.sha256` files end in a
  plain newline (the workflow's `Set-Content` writes CRLF on Windows).
- **Linux host**: WSL Ubuntu 26.04 instead of the runner's Ubuntu 22.04. The kit brings its own compiler, C++ library and
  sysroot (an Ubuntu 22.04 sysroot, glibc 2.35), so the host should not change the result. The kit goes to
  `/opt/larecomp-kit` when this user can make it (directly, or with `sudo -n`), else `~/larecomp-kit`; the folder only
  appears in the kit's own `clang.cfg` and in the rpath of build-time libraries.
- **wayland-scanner (Linux)**: SDL's configure runs the kit's `sysroot/hostbin/wayland-scanner`, an Ubuntu 22.04 binary that
  needs `libxml2.so.2`; Ubuntu 26.04 has only `libxml2.so.16`, so it does not run, and SDL then drops its Wayland driver
  without an error (the game on a Wayland desktop: "wayland not available"). `build-linux.sh` tests the kit's scanner
  before the configure and passes `-DWAYLAND_SCANNER=/usr/bin/wayland-scanner` (package `libwayland-bin`) when it does not
  run, and stops when neither runs. Step 6 refuses to pack an SDK whose build has no Wayland objects, whose
  `SDL_build_config.h` lacks `SDL_VIDEO_DRIVER_WAYLAND`, or whose `libSDL3.so*` (a shared library since v0.11) does not name
  `wl_display_connect`.
- **The Linux json** is written with `python3` (the WSL distro has no `jq`), the same keys in the same order.
- **Version number**: the SDK's version comes from `git describe` over the tags; these scripts clone the public
  repository, so the number is the same as the launcher's own clone. `build-macos.sh` refuses a stamp that says
  `-dev.unknown` or does not carry `-dev.g` with a prefix of the commit. (The public repository now carries tags:
  builds show e.g. `0.15.0.448-dev.g6448589b`.)

## CHECK (not verified; no build was run)

- **Everything against v0.11**: no build of the v0.11 SDK with llvm-mingw or with the Linux kit has been run. The library and module
  lists in both scripts are read from `cmake/rexglue_export_targets.cmake` and `cmake/rexglue_install.cmake`; a name that is wrong
  stops a script after the build, naming the file it missed.
- Windows: that v0.11 builds with llvm-mingw at all. The `MINGW` lines of the top `CMakeLists.txt`,
  `cmake/rexglue_target.cmake` (`-municode` on a windowed host) and `cmake/rexglue_recomp_options.cmake` (no `-fasync-exceptions`)
  are the only SDK support for it; `-Werror` is off there. Also: that the `.rc` version resources compile with llvm-windres; that the
  kernel's `__imp__*` entry points are exported by their `__declspec(dllexport)` without the old `.def` workaround (dropped with
  `cmake/mingw_imp_exports.cmake`); and that replacing `operator new/delete` in every binary (`cmake/rexglue_host_alloc_stub.cpp`)
  agrees with the shared `libc++.dll` (blocks that libc++.dll allocates itself, freed by the replaced `delete`).
- Linux: upstream builds with libstdc++ 13; the kit builds with libc++ (revision 5). Whether v0.11 compiles and runs with the kit is
  not known. A libstdc++ 13 kit (with `-DREXGLUE_GCC_INSTALL_DIR`) would be revision 6, and the launcher's pins move with it.
- Both: the pinned Vulkan headers and VMA submodules must be available when building the SDK.

- Windows: that `rexglue.exe --version` starts with only Windows' folders on `PATH` (the workflow has the same check and
  the same doubt), and that a blobless clone plus `--filter` checkout fetches what the build needs (the launcher clones
  the same way).
- Windows: that the user's `gh` has push access to `mzzvxm/LAR-RXSDK` (`upload.ps1` asks GitHub and stops if not).
- Linux: that the kit's `clang` and `ld.lld` run on Ubuntu 26.04 (the "Try the kit" step builds and runs a `<format>`
  program first), and that `rexglue --version` finds every library it needs on the host; `SKIP_START_CHECK=1` goes on
  when only that last check fails (say so, the workflow's check is fatal).
- Both: borrowing the submodule objects from a donor checkout (`submodule.alternateLocation`) was tried for two
  submodules; the rest fall back to the network by themselves.
- The pieces that were tested without a build: the pin comparison with the workflow (it refuses a changed pin), the
  FFmpeg and libmspack edits on copies of the real files, the zip writer, the kit pieces' hashes and unpacking.
- macOS: `build-macos.sh` and `build-macos-dxc.sh` were run on an M4 Mac mini (macOS 27.2.1, Apple clang
  21.0.0, libc++ 2200.32.0, Command Line Tools) and their packages were used by a launcher setup on the same Mac;
  no other Mac or Apple clang version has been tested (the launcher checks the Apple clang 17 floor and requires the
  player's Apple clang major to equal the package's); `test_manifest.py`
  pins the Windows and Linux json output byte for byte and covers the Mac entries and refusals; `test_package_paths.py`
  covers the `macos_workspace` root category.
