#!/usr/bin/env bash
# build-macos.sh <commit> <outdir>
# build-macos.sh --print-configure-arguments <commit> <outdir>
#
# Builds the prebuilt macOS (Apple silicon) SDK of one commit locally, with Apple's command line tools.
# It repeats the launcher's Mac SDK build (MacSdkBuild) step for step: preset mac-arm64, no Vulkan, Tracy off,
# tests off, Release, macOS deployment target 26.0, no package registry write. The result is packed with its
# lar-sdk-bundle.json as:
#
#   <commit>   the 40-digit hash (or a name the clone knows: a branch as origin/<name> or <name>)
#   <outdir>   receives lar-rxsdk-prebuilt-<12>-macos-arm64.tar.gz, its .sha256 and fragment-macos.json.
#   --print-configure-arguments prints the CMake configure arguments (one per line) and exits; used by the tests.
#
# Needs on macOS (Apple silicon): bash, git, cmake, ninja, python3, xcrun (Command Line Tools or Xcode), otool, file.
# Environment (all optional):
#   JOBS                 compiler jobs (cmake --build --parallel); default is the number of processors
#   WORK_BASE            where the checkout and the build go (default $HOME/prebuilt-sdk-work); several GB
#   SDK_REPO_URL         the repository to clone (default https://github.com/mzzvxm/LAR-RXSDK.git)
#   PRIVATE_ROOTS_FILE   JSON file naming the private build roots for package_paths.py; when unset, a roots file
#                        holding this build's own folders is made for the check
#   CLEAN=1              delete the work folder of this commit first (without it a finished checkout is reused)
#   SKIP_START_CHECK=1   do not fail when `rexglue --version` does not start here

set -euo pipefail
shopt -s nullglob

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PRINT_CONFIG=0
if [ "${1:-}" = "--print-configure-arguments" ]; then
  if [ $# -ne 3 ]; then
    sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2
    exit 2
  fi
  PRINT_CONFIG=1
  COMMIT_ARG=$2
  mkdir -p "$3"
  OUTDIR=$(cd "$3" && pwd)
elif [ $# -eq 2 ]; then
  COMMIT_ARG=$1
  mkdir -p "$2"
  OUTDIR=$(cd "$2" && pwd)
else
  sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2
  exit 2
fi

ARCH=arm64
DEPLOYMENT_TARGET=26.0
REAL_HOME=$HOME
WORK_BASE=${WORK_BASE:-${REAL_HOME}/prebuilt-sdk-work}
WORK="${WORK_BASE}/$(printf '%s' "${COMMIT_ARG}" | tr -c 'A-Za-z0-9._-' '_')"
SRC="${WORK}/src"
STATE="${WORK}/state"
TMPROOT="${WORK}/tmp"
BUILD_HOME="${TMPROOT}/home"
BUILD="${WORK}/build"
SDK="${WORK}/install"
C_FLAGS="-march=armv8-a -Werror=unguarded-availability-new -ffile-prefix-map=${SRC}=/src -ffile-prefix-map=${BUILD}=/build"
CXX_FLAGS="${C_FLAGS}"
CONFIGURE_ARGS=(
  --preset mac-arm64
  -B "${BUILD}"
  -DCMAKE_INSTALL_PREFIX="${SDK}"
  -DREXGLUE_GPU_VULKAN=OFF
  -DREXGLUE_ENABLE_TRACY=OFF
  -DREXGLUE_BUILD_TESTS=OFF
  -DCMAKE_CONFIGURATION_TYPES=Release
  -DCMAKE_DEFAULT_BUILD_TYPE=Release
  -DCMAKE_DEFAULT_CONFIGS=Release
  -DCMAKE_OSX_DEPLOYMENT_TARGET="${DEPLOYMENT_TARGET}"
  -DCMAKE_OSX_ARCHITECTURES="${ARCH}"
  -DCMAKE_EXPORT_NO_PACKAGE_REGISTRY=ON
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  -DCMAKE_IGNORE_PREFIX_PATH="/opt/homebrew;/usr/local"
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5
  -DCMAKE_C_FLAGS="${C_FLAGS}"
  -DCMAKE_CXX_FLAGS="${CXX_FLAGS}"
  -DCMAKE_OBJC_FLAGS="${C_FLAGS}"
  -DCMAKE_OBJCXX_FLAGS="${CXX_FLAGS}"
  -DSDL_HIDAPI_LIBUSB=OFF
  -DSDL_HIDAPI_LIBUSB_SHARED=OFF
)
if [ "${PRINT_CONFIG}" = 1 ]; then
  printf '%s\n' "${CONFIGURE_ARGS[@]}"
  exit 0
fi

[ "$(uname -s)" = "Darwin" ] || { echo "error: build-macos.sh runs on macOS." >&2; exit 1; }
[ "$(uname -m)" = "arm64" ] || { echo "error: the Mac SDK package is built on Apple silicon (arm64)." >&2; exit 1; }

# ---- Pins and texts the launcher reads ----
SDK_REPO=mzzvxm/LAR-RXSDK
TOOLCHAIN=macos-arm64
BUNDLE_WHAT="LAR-RXSDK install built with Apple clang for macOS (arm64)"
BUNDLE_OPTIONS="REXGLUE_GPU_VULKAN=OFF REXGLUE_ENABLE_TRACY=OFF REXGLUE_BUILD_TESTS=OFF (no Vulkan on macOS), Release"
REQUIRED_FILES=(
  bin/rexglue
  lib/cmake/rexglue/rexglueConfig.cmake
  lib/cmake/rexglue/rexglueTargets.cmake
  lib/cmake/rexglue/rexglueModules-Release.cmake
  lib/cmake/rexglue/rexglue_project.cmake
  include/rex/version.h
  lar-sdk-bundle.json
  lib/cmake/SDL3/SDL3Config.cmake
)
REQUIRED_LIBS=(rexbase rexppc rexkernel rexxam rexxbdm rexapp)
REQUIRED_MODULES=(rexfilesystem rexapu rexhid rexui rexgpu rexui-sdl3 rexapu-sdl3 rexhid-sdl3 rexgpu-xenos-null)

SDK_REPO_URL=${SDK_REPO_URL:-https://github.com/mzzvxm/LAR-RXSDK.git}
JOBS=${JOBS:-$(sysctl -n hw.ncpu)}
CLEAN=${CLEAN:-0}
SKIP_START_CHECK=${SKIP_START_CHECK:-0}

err() { echo "error: $*" >&2; }
die() { err "$*"; exit 1; }

PHASE_LINES=()
PHASE_NAME=""
PHASE_START=0
end_phase() {
  if [ -n "${PHASE_NAME}" ]; then
    PHASE_LINES+=("$(printf '%-52s %7d s' "${PHASE_NAME}" "$((SECONDS - PHASE_START))")")
    PHASE_NAME=""
  fi
}
phase() {
  end_phase
  echo
  echo "=== $1  ($(date +%H:%M:%S))"
  PHASE_NAME=$1
  PHASE_START=${SECONDS}
}

phase "1/8 host and pins"
# No Homebrew or other host prefixes on PATH, and none of the build variables below.
PATH=$(printf '%s' "${PATH}" | tr ':' '\n' | grep -v -E '^/(opt/homebrew|usr/local)' | paste -sd: -)
export PATH="/usr/bin:/bin:/usr/sbin:/sbin:${PATH}"
unset CC CXX CFLAGS CXXFLAGS CPPFLAGS LDFLAGS CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH LIBRARY_PATH \
      CMAKE_GENERATOR CMAKE_TOOLCHAIN_FILE CMAKE_PREFIX_PATH CMAKE_BUILD_PARALLEL_LEVEL PKG_CONFIG_PATH PKG_CONFIG_LIBDIR \
      MACOSX_DEPLOYMENT_TARGET || true
for tool in git python3 cmake ninja xcrun otool file tar; do
  command -v "${tool}" > /dev/null || die "${tool} is not installed, or not on PATH (set PATH to the Mac tools folder)."
done
SDK_CLANG=$(xcrun --find clang) || die "xcrun could not find clang. Select the Command Line Tools or Xcode first (xcode-select)."
SDK_CLANGXX=$(xcrun --find clang++) || die "xcrun could not find clang++."
CLANG_LINE=$("${SDK_CLANG}" --version | head -n 1)
CLANGXX_LINE=$("${SDK_CLANGXX}" --version | head -n 1)
CLANG_MAJOR=$(printf '%s' "${CLANG_LINE}" | sed -nE 's/.*clang version ([0-9]+)\..*/\1/p')
[ -n "${CLANG_MAJOR}" ] || die "Could not read the Apple clang major version from: ${CLANG_LINE}"
MACOS_SDK_VERSION=$(xcrun --sdk macosx --show-sdk-version) || die "xcrun could not read the macOS SDK version."
[ -n "${MACOS_SDK_VERSION}" ] || die "xcrun returned no macOS SDK version."
echo "host: $(uname -srm), ${JOBS} jobs"
echo "compiler: ${CLANG_LINE}"

if [ "${CLEAN}" = 1 ]; then rm -rf "${WORK}"; fi
mkdir -p "${WORK}" "${STATE}" "${TMPROOT}" "${BUILD_HOME}"
export HOME="${BUILD_HOME}"
export TMPDIR="${TMPROOT}"
export XDG_CACHE_HOME="${BUILD_HOME}/Library/Caches" XDG_CONFIG_HOME="${BUILD_HOME}/Library/Application Support" XDG_DATA_HOME="${BUILD_HOME}/Library/Application Support"
mkdir -p "${XDG_CACHE_HOME}" "${XDG_CONFIG_HOME}" "${XDG_DATA_HOME}"
echo "work: ${WORK}"

# ---------------------------------------------------------------------------------------------------------------
phase "2/8 checkout of the commit and its submodules"
export GIT_TERMINAL_PROMPT=0
export GIT_CONFIG_NOSYSTEM=1
export GIT_CONFIG_GLOBAL=/dev/null

resolve_commit() {
  local candidate result
  for candidate in "$2" "origin/$2"; do
    if result=$(git -C "$1" rev-parse --verify --quiet "${candidate}^{commit}" 2> /dev/null) && [[ "${result}" =~ ^[0-9a-f]{40}$ ]]; then
      echo "${result}"
      return 0
    fi
  done
  return 1
}

if [ ! -f "${STATE}/checkout.ok" ]; then
  rm -rf "${WORK}"
  mkdir -p "${WORK}" "${STATE}" "${TMPROOT}" "${BUILD_HOME}"
  export HOME="${BUILD_HOME}"
  export TMPDIR="${TMPROOT}"
  git clone --filter=blob:none --no-checkout --quiet "${SDK_REPO_URL}" "${SRC}"
  sha=$(resolve_commit "${SRC}" "${COMMIT_ARG}") || sha=""
  if [ -z "${sha}" ] && [[ "${COMMIT_ARG}" =~ ^[0-9a-f]{40}$ ]]; then
    git -C "${SRC}" fetch --quiet origin "${COMMIT_ARG}"
    sha=$(resolve_commit "${SRC}" "${COMMIT_ARG}") || sha=""
  fi
  [ -n "${sha}" ] || die "the commit '${COMMIT_ARG}' is not in ${SDK_REPO_URL} (is it pushed? a local-only commit cannot be built from here)."
  git -C "${SRC}" -c advice.detachedHead=false checkout --quiet --detach "${sha}"
  git -C "${SRC}" submodule sync --recursive --quiet
  git -C "${SRC}" submodule update --init --force --recursive --jobs 4 --quiet
  badsub=$(git -C "${SRC}" submodule status --recursive | grep -E '^[-+U]' || true)
  [ -z "${badsub}" ] || die "submodules are not at their pinned commits:"$'\n'"${badsub}"
  echo "${sha}" > "${STATE}/checkout.ok"
else
  sha=$(head -n 1 "${STATE}/checkout.ok")
  asked=$(resolve_commit "${SRC}" "${COMMIT_ARG}") || asked=""
  if [ -n "${asked}" ] && [ "${asked}" != "${sha}" ]; then die "${WORK} holds ${sha}, not ${asked}. Use CLEAN=1."; fi
  if [ -z "${asked}" ] && [[ "${COMMIT_ARG}" =~ ^[0-9a-f]{40}$ ]] && [ "${COMMIT_ARG}" != "${sha}" ]; then die "${WORK} holds ${sha}, not ${COMMIT_ARG}. Use CLEAN=1."; fi
  echo "The checkout of ${sha} from an earlier run is reused."
fi

head_sha=$(git -C "${SRC}" rev-parse HEAD)
[ "${head_sha}" = "${sha}" ] || die "HEAD is ${head_sha}, expected ${sha}."
git -C "${SRC}" log -1 --format='%H %s'
SDK_COMMIT=${sha}
SHORT=${sha:0:12}
RELEASE_TAG="sdk-${SHORT}"
asset="lar-rxsdk-prebuilt-${SHORT}-macos-arm64.tar.gz"
echo "Release tag ${RELEASE_TAG}, asset ${asset}"

# ---------------------------------------------------------------------------------------------------------------
phase "3/8 configure"
jobs_args=()
if [ -n "${JOBS}" ]; then jobs_args=(--parallel "${JOBS}"); fi
# The launcher's Mac SDK configure (MacSdkBuild) plus explicit deployment target/architecture, prefix maps and
# package-registry off. Host libraries are kept out: SDL's HIDAPI libusb is off and /opt/homebrew and /usr/local
# are ignored; OBJC/OBJCXX get the same availability errors and prefix maps; otool -L below refuses any
# dependency outside the system and the SDK itself.
cd "${SRC}"
cmake "${CONFIGURE_ARGS[@]}"

phase "4/8 build"
cmake --build "${BUILD}" --config Release "${jobs_args[@]}"

phase "5/8 install"
rm -rf "${SDK}"
HOME="${BUILD_HOME}" cmake --install "${BUILD}" --config Release
# CMake's install step may leave a package-registry entry under HOME; it is the temporary HOME, and it goes before packing.
rm -rf "${BUILD_HOME}/.cmake"
python3 -I "${SCRIPT_DIR}/package_paths.py" relocate "${SDK}"

# ---------------------------------------------------------------------------------------------------------------
phase "6/8 bundle info and checks"
BUILT_AT=$(date -u +%Y-%m-%dT%H:%M:%S.0000000Z)
LIBCXX_VERSION=$(otool -L "${SDK}/bin/rexglue" | sed -n 's/.*libc++\.1\.dylib.*current version \([0-9.]*\).*/\1/p' | head -n 1)
[ -n "${LIBCXX_VERSION}" ] || die "Could not read the libc++ version from ${SDK}/bin/rexglue."
WHAT="${BUNDLE_WHAT}" SDK_COMMIT="${SDK_COMMIT}" TOOLCHAIN="${TOOLCHAIN}" BUILT_AT="${BUILT_AT}" OPTIONS="${BUNDLE_OPTIONS}" \
ARCH="${ARCH}" TARGET="${DEPLOYMENT_TARGET}" CLANG_LINE="${CLANG_LINE}" CLANGXX_LINE="${CLANGXX_LINE}" \
CLANG_MAJOR="${CLANG_MAJOR}" LIBCXX_VERSION="${LIBCXX_VERSION}" MACOS_SDK_VERSION="${MACOS_SDK_VERSION}" \
python3 -I -c '
import json, os, sys
info = {"what": os.environ["WHAT"], "sdkCommit": os.environ["SDK_COMMIT"], "toolchain": os.environ["TOOLCHAIN"],
        "builtAt": os.environ["BUILT_AT"], "options": os.environ["OPTIONS"],
        "architecture": os.environ["ARCH"], "macosDeploymentTarget": os.environ["TARGET"],
        "compiler": {"c": os.environ["CLANG_LINE"], "cxx": os.environ["CLANGXX_LINE"]},
        "appleClangMajor": int(os.environ["CLANG_MAJOR"]), "libcxxVersion": os.environ["LIBCXX_VERSION"],
        "macosSdkVersion": os.environ["MACOS_SDK_VERSION"]}
json.dump(info, sys.stdout, indent=2)
sys.stdout.write("\n")
' > "${SDK}/lar-sdk-bundle.json"
cat "${SDK}/lar-sdk-bundle.json"

for needed in "${REQUIRED_FILES[@]}"; do
  [ -e "${SDK}/${needed}" ] || die "The install has no ${needed}."
done
for name in "${REQUIRED_LIBS[@]}" "${REQUIRED_MODULES[@]}"; do
  matches=("${SDK}/lib/lib${name}"*.dylib)
  [ "${#matches[@]}" -gt 0 ] || die "The install has no lib/lib${name}*.dylib."
done
sdl_matches=("${SDK}/lib/libSDL3"*.dylib)
[ "${#sdl_matches[@]}" -gt 0 ] || die "The install has no lib/libSDL3*.dylib."

# The stamp: include/rex/version.h carries -dev.g plus a prefix of the public commit, never -dev.unknown.
SDK_COMMIT="${SDK_COMMIT}" VERSION_HEADER="${SDK}/include/rex/version.h" python3 -I -c '
import os, re, sys
text = open(os.environ["VERSION_HEADER"], encoding="utf-8", errors="replace").read()
commit = os.environ["SDK_COMMIT"].lower()
if "-dev.unknown" in text:
    sys.exit("version.h has -dev.unknown: the tags of the public commit were not fetched (commit %s)" % commit)
m = re.search(r"-dev\.g([0-9a-fA-F]+)", text)
if not m or len(m.group(1)) < 7 or not commit.startswith(m.group(1).lower()):
    sys.exit("version.h does not carry -dev.g with a prefix of %s" % commit)
print("version stamp: -dev.g%s" % m.group(1))
'

# The launcher's unpacker refuses a link that points outside the SDK folder (or is absolute): none may be there.
root=$(cd "${SDK}" && pwd -P)
bad=0
while IFS= read -r -d '' link; do
  target=$(readlink "${link}")
  resolved=$(python3 -I -c 'import os,sys; print(os.path.normpath(os.path.join(sys.argv[1], sys.argv[2])))' "$(dirname "${link}")" "${target}")
  case "${target}" in
    /*) err "${link} is a link to the absolute path ${target}."; bad=1 ;;
    *) case "${resolved}" in "${root}"/*) ;; *) err "${link} points outside the SDK (${target})."; bad=1 ;; esac ;;
  esac
done < <(find "${SDK}" -type l -print0)
[ "${bad}" = 0 ] || die "the install has links that leave it."

# Every Mach-O in the SDK is arm64, built for macOS 26.0, and links only system libraries or the SDK's own libraries.
check_macho() {
  local path=$1 info deps dep minos
  info=$(file "${path}")
  case "${info}" in
    *Mach-O*) ;;
    *) return 0 ;;
  esac
  case "${info}" in
    *arm64*) ;;
    *) die "${path#"${SDK}/"} is not arm64: ${info}" ;;
  esac
  deps=$(otool -L "${path}" | awk 'NR > 1 { print $1 }')
  while IFS= read -r dep; do
    [ -n "${dep}" ] || continue
    case "${dep}" in
      /usr/lib/*|/System/Library/*|/Library/Apple/*) ;;
      @rpath/*)
        resolved_dep="${SDK}/lib/${dep#@rpath/}"
        [ -e "${resolved_dep}" ] || die "${path#"${SDK}/"} has @rpath dependency ${dep}, which is not in the package (expected lib/${dep#@rpath/})."
        ;;
      @loader_path/*|@executable_path/*)
        if [ "${dep#@loader_path/}" != "${dep}" ]; then
          resolved_dep="$(cd "$(dirname "${path}")" && pwd -P)/${dep#@loader_path/}"
        else
          resolved_dep="${SDK}/bin/${dep#@executable_path/}"
        fi
        case "${resolved_dep}" in
          "${root}"/*) [ -e "${resolved_dep}" ] || die "${path#"${SDK}/"} depends on ${dep}, which is not in the package." ;;
          *) die "${path#"${SDK}/"} depends on ${dep}, which leaves the package." ;;
        esac
        ;;
      *) die "${path#"${SDK}/"} depends on ${dep}, which is not a system or SDK library." ;;
    esac
  done <<< "${deps}"
  minos=$(otool -l "${path}" | awk '/LC_BUILD_VERSION/{f=1} f && /minos/{print $2; exit}')
  [ "${minos}" = "${DEPLOYMENT_TARGET}" ] || die "${path#"${SDK}/"} has macOS deployment target '${minos}', expected ${DEPLOYMENT_TARGET}."
}
checked=0
while IFS= read -r -d '' file; do
  check_macho "${file}"
  case "$(file "${file}")" in *Mach-O*) checked=$((checked + 1)) ;; esac
done < <(find "${SDK}" -type f -print0)
[ "${checked}" -gt 0 ] || die "The install has no Mach-O binaries."
echo "Mach-O check: ${checked} files, all arm64, macOS ${DEPLOYMENT_TARGET}, only system or SDK dependencies"

# Local-path scan: the caller's private roots JSON when given, else this build's own folders.
roots_file=${PRIVATE_ROOTS_FILE:-}
if [ -z "${roots_file}" ]; then
  roots_file="${TMPROOT}/private-roots.json"
  SCRIPT_DIR="${SCRIPT_DIR}" ROOTS_FILE="${roots_file}" ROOT_VALUES="${WORK_BASE}:${REAL_HOME}:${WORK}" python3 -I -c '
import importlib.util, json, os, sys
spec = importlib.util.spec_from_file_location("package_paths", os.path.join(os.environ["SCRIPT_DIR"], "package_paths.py"))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
values = [value for value in os.environ["ROOT_VALUES"].split(":") if len(value) >= 3]
json.dump({name: values for name in module.ROOT_SOURCES}, open(os.environ["ROOTS_FILE"], "w"), indent=2)
'
fi
python3 -I "${SCRIPT_DIR}/package_paths.py" check "${SDK}" "${roots_file}"

echo "install: $(find "${SDK}" -type f | wc -l | tr -d ' ') files, $(du -sh "${SDK}" | cut -f1)"

# ---------------------------------------------------------------------------------------------------------------
phase "7/8 rexglue starts"
rexglue_out=""
if rexglue_out=$(env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME="${BUILD_HOME}" TMPDIR="${TMPROOT}" "${SDK}/bin/rexglue" --version); then
  echo "${rexglue_out}"
  SDK_COMMIT="${SDK_COMMIT}" REXGLUE_OUT="${rexglue_out}" python3 -I -c '
import os, re, sys
commit = os.environ["SDK_COMMIT"].lower()
m = re.search(r"-dev\.g([0-9a-fA-F]+)", os.environ["REXGLUE_OUT"])
if not m or not commit.startswith(m.group(1).lower()):
    sys.exit("rexglue --version does not name a prefix of the commit: " + os.environ["REXGLUE_OUT"])
'
else
  echo "--- the shared libraries rexglue wants and does not find here:" >&2
  env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME="${BUILD_HOME}" TMPDIR="${TMPROOT}" otool -L "${SDK}/bin/rexglue" >&2 || true
  if [ "${SKIP_START_CHECK}" = 1 ]; then
    echo "warning: rexglue --version failed; SKIP_START_CHECK=1, going on." >&2
  else
    die "rexglue --version did not start (SKIP_START_CHECK=1 goes on without it)."
  fi
fi

# ---------------------------------------------------------------------------------------------------------------
phase "8/8 pack"
PACK_DIR="${SDK}" PACK_OUT="${OUTDIR}/${asset}" python3 -I -c '
import gzip, os, sys, tarfile
root = os.environ["PACK_DIR"]
out = os.environ["PACK_OUT"]
files = []
for base, dirs, names in os.walk(root):
    dirs.sort()
    for name in sorted(names):
        if name == ".DS_Store" or name.startswith("._"):
            continue
        path = os.path.join(base, name)
        rel = os.path.relpath(path, root).replace(os.sep, "/")
        files.append((rel, path))
files.sort()
with open(out, "wb") as raw:
    with gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as gz:
        with tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as archive:
            for rel, path in files:
                archive.add(path, arcname=rel, recursive=False)
'
gzip -t "${OUTDIR}/${asset}"
asset_sha=$(shasum -a 256 "${OUTDIR}/${asset}" | awk '{print $1}')
asset_size=$(stat -f %z "${OUTDIR}/${asset}")
echo "${asset_sha}  ${asset}" > "${OUTDIR}/${asset}.sha256"
echo "${asset}: ${asset_size} bytes, sha256 ${asset_sha}"

url="https://github.com/${SDK_REPO}/releases/download/${RELEASE_TAG}/${asset}"
ASSET="${asset}" URL="${url}" SHA256="${asset_sha}" SIZE="${asset_size}" SDK_COMMIT="${SDK_COMMIT}" TOOLCHAIN="${TOOLCHAIN}" \
ARCH="${ARCH}" TARGET="${DEPLOYMENT_TARGET}" CLANG_MAJOR="${CLANG_MAJOR}" python3 -I -c '
import json, os, sys
fragment = {"sdkPrebuiltMac": {"asset": os.environ["ASSET"], "url": os.environ["URL"], "sha256": os.environ["SHA256"],
                               "size": int(os.environ["SIZE"]), "sdkCommit": os.environ["SDK_COMMIT"],
                               "toolchain": os.environ["TOOLCHAIN"], "architecture": os.environ["ARCH"],
                               "macosDeploymentTarget": os.environ["TARGET"],
                               "appleClangMajor": int(os.environ["CLANG_MAJOR"])}}
json.dump(fragment, sys.stdout, indent=2)
sys.stdout.write("\n")
' > "${OUTDIR}/fragment-macos.json"

end_phase
echo
echo "=== done"
for line in "${PHASE_LINES[@]}"; do echo "  ${line}"; done
echo "  total $((SECONDS / 60)) min"
echo
echo "Commit:  ${SDK_COMMIT}"
echo "Files:   ${OUTDIR}/${asset}"
echo "         ${OUTDIR}/${asset}.sha256"
echo "         ${OUTDIR}/fragment-macos.json"
echo "Next: build-macos-dxc.sh ${SDK_COMMIT} ${OUTDIR}, manifest.py ${SDK_COMMIT} ${OUTDIR}, then upload.ps1 (see README.md)."
