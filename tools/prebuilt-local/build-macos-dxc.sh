#!/usr/bin/env bash
# build-macos-dxc.sh <sdkCommit> <outdir>
# build-macos-dxc.sh --print-configure-arguments <sdkCommit> <outdir>
#
# Builds the pinned DirectXShaderCompiler library (libdxcompiler.dylib, v1.9.2609) for macOS arm64 with the
# same deployment target and options as the launcher's MacDxcBuild, and packs it for the launcher's Mac
# prebuilt SDK release (the same sdk-<12> release that carries the Mac SDK):
#
#   <sdkCommit>  the 40-digit LAR-RXSDK commit whose release carries this file
#   <outdir>     receives lar-rxsdk-mac-dxc-<12>-v1.9.2609.tar.gz, its .sha256 and fragment-macos-dxc.json
#
# Environment (all optional): JOBS, WORK_BASE, DXC_REPO_URL, PRIVATE_ROOTS_FILE, CLEAN=1.
# --print-configure-arguments prints the CMake configure arguments (one per line) and exits; used by the tests.

set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PRINT_CONFIG=0
if [ "${1:-}" = "--print-configure-arguments" ]; then
  if [ $# -ne 3 ]; then
    sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2
    exit 2
  fi
  PRINT_CONFIG=1
  SDK_COMMIT_ARG=$(printf '%s' "$2" | tr 'A-F' 'a-f')
  mkdir -p "$3"
  OUTDIR=$(cd "$3" && pwd)
elif [ $# -eq 2 ]; then
  SDK_COMMIT_ARG=$(printf '%s' "$1" | tr 'A-F' 'a-f')
  mkdir -p "$2"
  OUTDIR=$(cd "$2" && pwd)
else
  sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2
  exit 2
fi
[[ "${SDK_COMMIT_ARG}" =~ ^[0-9a-f]{40}$ ]] || { echo "error: <sdkCommit> must be the full 40-digit LAR-RXSDK commit hash." >&2; exit 2; }

DXC_TAG=1.9.2609
ARCH=arm64
DEPLOYMENT_TARGET=26.0
REAL_HOME=$HOME
WORK_BASE=${WORK_BASE:-${REAL_HOME}/prebuilt-sdk-work}
WORK="${WORK_BASE}/dxc-${DXC_TAG}"
SRC="${WORK}/src"
STATE="${WORK}/state"
TMPROOT="${WORK}/tmp"
BUILD_HOME="${TMPROOT}/home"
BUILD="${WORK}/build"
STAGE="${WORK}/package"
C_FLAGS="-Werror=unguarded-availability-new -ffile-prefix-map=${SRC}=/src -ffile-prefix-map=${BUILD}=/build"
CXX_FLAGS="${C_FLAGS}"
CONFIGURE_ARGS=(
  -S "${SRC}" -B "${BUILD}" -G Ninja
  -C "${SRC}/cmake/caches/PredefinedParams.cmake"
  -DCMAKE_BUILD_TYPE=Release
  -DLLVM_INCLUDE_TESTS=OFF
  -DHLSL_INCLUDE_TESTS=OFF
  -DSPIRV_BUILD_TESTS=OFF
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5
  -DCMAKE_OSX_DEPLOYMENT_TARGET="${DEPLOYMENT_TARGET}"
  -DCMAKE_OSX_ARCHITECTURES="${ARCH}"
  -DCMAKE_EXPORT_NO_PACKAGE_REGISTRY=ON
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  -DCMAKE_IGNORE_PREFIX_PATH="/opt/homebrew;/usr/local"
  -DCMAKE_C_FLAGS="${C_FLAGS}"
  -DCMAKE_CXX_FLAGS="${CXX_FLAGS}"
  -DCMAKE_OBJC_FLAGS="${C_FLAGS}"
  -DCMAKE_OBJCXX_FLAGS="${CXX_FLAGS}"
)
if [ "${PRINT_CONFIG}" = 1 ]; then
  printf '%s\n' "${CONFIGURE_ARGS[@]}"
  exit 0
fi

[ "$(uname -s)" = "Darwin" ] || { echo "error: build-macos-dxc.sh runs on macOS." >&2; exit 1; }
[ "$(uname -m)" = "arm64" ] || { echo "error: the Mac shader compiler package is built on Apple silicon (arm64)." >&2; exit 1; }

# ---- Pins the launcher reads (MacDxcBuild) ----
DXC_VERSION=v1.9.2609
DXC_COMMIT=01b62ad47db7dee3dd33f90e7339cf9e860b3f93
SDK_REPO=mzzvxm/LAR-RXSDK

DXC_REPO_URL=${DXC_REPO_URL:-https://github.com/microsoft/DirectXShaderCompiler.git}
JOBS=${JOBS:-$(sysctl -n hw.ncpu)}
CLEAN=${CLEAN:-0}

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

phase "1/7 host and pins"
PATH=$(printf '%s' "${PATH}" | tr ':' '\n' | grep -v -E '^/(opt/homebrew|usr/local)' | paste -sd: -)
export PATH="/usr/bin:/bin:/usr/sbin:/sbin:${PATH}"
unset CC CXX CFLAGS CXXFLAGS CPPFLAGS LDFLAGS CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH LIBRARY_PATH \
      CMAKE_GENERATOR CMAKE_TOOLCHAIN_FILE CMAKE_PREFIX_PATH CMAKE_BUILD_PARALLEL_LEVEL PKG_CONFIG_PATH PKG_CONFIG_LIBDIR \
      MACOSX_DEPLOYMENT_TARGET || true
for tool in git python3 cmake ninja xcrun otool file tar; do
  command -v "${tool}" > /dev/null || die "${tool} is not installed, or not on PATH."
done
SDK_CLANG=$(xcrun --find clang) || die "xcrun could not find clang."
CLANG_LINE=$("${SDK_CLANG}" --version | head -n 1)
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

phase "2/7 clone DirectXShaderCompiler ${DXC_VERSION}"
export GIT_TERMINAL_PROMPT=0
export GIT_CONFIG_NOSYSTEM=1
export GIT_CONFIG_GLOBAL=/dev/null
if [ ! -f "${STATE}/checkout.ok" ]; then
  rm -rf "${SRC}"
  git clone --depth 1 --branch "${DXC_VERSION}" --quiet "${DXC_REPO_URL}" "${SRC}"
  head_sha=$(git -C "${SRC}" rev-parse HEAD)
  [ "${head_sha}" = "${DXC_COMMIT}" ] || die "DXC ${DXC_VERSION} is ${head_sha}, expected ${DXC_COMMIT}."
  git -C "${SRC}" submodule update --init --recursive --force --depth 1 --quiet
  echo "${head_sha}" > "${STATE}/checkout.ok"
else
  head_sha=$(git -C "${SRC}" rev-parse HEAD)
  [ "${head_sha}" = "${DXC_COMMIT}" ] || die "${SRC} is ${head_sha}, expected ${DXC_COMMIT}. Use CLEAN=1."
  echo "The checkout from an earlier run is reused."
fi
echo "DXC commit ${DXC_COMMIT}"

phase "3/7 configure"
jobs_args=()
if [ -n "${JOBS}" ]; then jobs_args=(--parallel "${JOBS}"); fi
cmake "${CONFIGURE_ARGS[@]}"

phase "4/7 build dxcompiler"
cmake --build "${BUILD}" --target dxcompiler "${jobs_args[@]}"
LIB="${BUILD}/lib/libdxcompiler.dylib"
[ -f "${LIB}" ] || die "The build finished without ${LIB}."
echo "library: ${LIB}"

phase "5/7 pack and check"
rm -rf "${STAGE}"
mkdir -p "${STAGE}/lib" "${TMPROOT}/pack-home"
cp "${LIB}" "${STAGE}/lib/libdxcompiler.dylib"
licences=0
for file in "${SRC}"/*; do
  [ -f "${file}" ] || continue
  base=$(basename "${file}")
  lower=$(printf '%s' "${base}" | tr 'A-Z' 'a-z')
  case "${lower}" in
    licen*|*notice*)
      cp "${file}" "${STAGE}/${base}"
      licences=$((licences + 1))
      ;;
  esac
done
[ "${licences}" -gt 0 ] || die "No licence file was found in the DirectXShaderCompiler source tree."
BUILT_AT=$(date -u +%Y-%m-%dT%H:%M:%S.0000000Z)
LIBCXX_VERSION=$(otool -L "${STAGE}/lib/libdxcompiler.dylib" | sed -n 's/.*libc++\.1\.dylib.*current version \([0-9.]*\).*/\1/p' | head -n 1)
[ -n "${LIBCXX_VERSION}" ] || die "Could not read the libc++ version from libdxcompiler.dylib."
DXC_VERSION="${DXC_VERSION}" DXC_COMMIT="${DXC_COMMIT}" ARCH="${ARCH}" TARGET="${DEPLOYMENT_TARGET}" BUILT_AT="${BUILT_AT}" CLANG_LINE="${CLANG_LINE}" \
CLANG_MAJOR="${CLANG_MAJOR}" LIBCXX_VERSION="${LIBCXX_VERSION}" MACOS_SDK_VERSION="${MACOS_SDK_VERSION}" \
python3 -I -c '
import json, os, sys
info = {"what": "DirectXShaderCompiler library for the LARecomp Mac setup", "dxcVersion": os.environ["DXC_VERSION"],
        "dxcCommit": os.environ["DXC_COMMIT"], "architecture": os.environ["ARCH"],
        "macosDeploymentTarget": os.environ["TARGET"], "builtAt": os.environ["BUILT_AT"],
        "compiler": os.environ["CLANG_LINE"], "appleClangMajor": int(os.environ["CLANG_MAJOR"]),
        "libcxxVersion": os.environ["LIBCXX_VERSION"], "macosSdkVersion": os.environ["MACOS_SDK_VERSION"]}
json.dump(info, sys.stdout, indent=2)
sys.stdout.write("\n")
' > "${STAGE}/dxc-macos.json"
cat "${STAGE}/dxc-macos.json"

info=$(file "${STAGE}/lib/libdxcompiler.dylib")
case "${info}" in *Mach-O*arm64*) ;; *) die "libdxcompiler.dylib is not an arm64 Mach-O: ${info}" ;; esac
deps=$(otool -L "${STAGE}/lib/libdxcompiler.dylib" | awk 'NR > 1 { print $1 }')
while IFS= read -r dep; do
  [ -n "${dep}" ] || continue
  case "${dep}" in
    /usr/lib/*|/System/Library/*|/Library/Apple/*) ;;
    @rpath/*)
      resolved_dep="${STAGE}/lib/${dep#@rpath/}"
      [ -e "${resolved_dep}" ] || die "libdxcompiler.dylib has @rpath dependency ${dep}, which is not in the package."
      ;;
    @loader_path/*|@executable_path/*)
      die "libdxcompiler.dylib depends on ${dep}; a package-relative dependency is not expected for this library." ;;
    *) die "libdxcompiler.dylib depends on ${dep}, which is not a system library." ;;
  esac
done <<< "${deps}"
minos=$(otool -l "${STAGE}/lib/libdxcompiler.dylib" | awk '/LC_BUILD_VERSION/{f=1} f && /minos/{print $2; exit}')
[ "${minos}" = "${DEPLOYMENT_TARGET}" ] || die "libdxcompiler.dylib has macOS deployment target '${minos}', expected ${DEPLOYMENT_TARGET}."
echo "Mach-O check: libdxcompiler.dylib is arm64, macOS ${DEPLOYMENT_TARGET}, only system dependencies"

roots_file=${PRIVATE_ROOTS_FILE:-}
if [ -z "${roots_file}" ]; then
  roots_file="${TMPROOT}/private-roots.json"
  SCRIPT_DIR="${SCRIPT_DIR}" ROOTS_FILE="${roots_file}" ROOT_VALUES="${WORK_BASE}:${REAL_HOME}:${WORK}" python3 -I -c '
import importlib.util, json, os
spec = importlib.util.spec_from_file_location("package_paths", os.path.join(os.environ["SCRIPT_DIR"], "package_paths.py"))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
values = [value for value in os.environ["ROOT_VALUES"].split(":") if len(value) >= 3]
json.dump({name: values for name in module.ROOT_SOURCES}, open(os.environ["ROOTS_FILE"], "w"), indent=2)
'
fi
python3 -I "${SCRIPT_DIR}/package_paths.py" check "${STAGE}" "${roots_file}"

SHORT=${SDK_COMMIT_ARG:0:12}
RELEASE_TAG="sdk-${SHORT}"
asset="lar-rxsdk-mac-dxc-${SHORT}-${DXC_VERSION}.tar.gz"

phase "6/7 pack archive"
PACK_DIR="${STAGE}" PACK_OUT="${OUTDIR}/${asset}" python3 -I -c '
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
ASSET="${asset}" URL="${url}" SHA256="${asset_sha}" SIZE="${asset_size}" DXC_COMMIT="${DXC_COMMIT}" \
ARCH="${ARCH}" TARGET="${DEPLOYMENT_TARGET}" CLANG_MAJOR="${CLANG_MAJOR}" python3 -I -c '
import json, os, sys
fragment = {"sdkPrebuiltMacDxc": {"asset": os.environ["ASSET"], "url": os.environ["URL"], "sha256": os.environ["SHA256"],
                                  "size": int(os.environ["SIZE"]), "dxcCommit": os.environ["DXC_COMMIT"],
                                  "architecture": os.environ["ARCH"], "macosDeploymentTarget": os.environ["TARGET"],
                                  "appleClangMajor": int(os.environ["CLANG_MAJOR"])}}
json.dump(fragment, sys.stdout, indent=2)
sys.stdout.write("\n")
' > "${OUTDIR}/fragment-macos-dxc.json"

phase "7/7 done"
end_phase
echo
echo "=== done"
for line in "${PHASE_LINES[@]}"; do echo "  ${line}"; done
echo "  total $((SECONDS / 60)) min"
echo
echo "SDK commit: ${SDK_COMMIT_ARG}"
echo "DXC commit: ${DXC_COMMIT} (${DXC_VERSION})"
echo "Files:      ${OUTDIR}/${asset}"
echo "            ${OUTDIR}/${asset}.sha256"
echo "            ${OUTDIR}/fragment-macos-dxc.json"
