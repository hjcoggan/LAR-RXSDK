#!/usr/bin/env python3
"""Writes sdk-prebuilt-<12>.json, the launcher's manifest entries for one commit's prebuilt SDKs.

This is the "manifest" job of .github/workflows/prebuilt-sdk.yaml, run on the files that are in a folder (the
workflow's source of truth is that file; keep the two in step). It reads the archives that build-windows.ps1 and
build-linux.sh left in <outdir>, and the macOS archives of build-macos.sh and build-macos-dxc.sh, and writes
the same json the workflow's last job writes:

    {"sdkPrebuilt": {...}, "sdkPrebuiltLinux": {...}, "sdkPrebuiltMac": {...}, "sdkPrebuiltMacDxc": {...}}
    (an entry only for a platform that was built)

Each entry has asset, url (the release asset on mzzvxm/LAR-RXSDK), sha256, size, sdkCommit and toolchain.
The Mac entries add architecture (arm64) and macosDeploymentTarget (26.0); the Mac shader compiler entry has
dxcCommit instead of sdkCommit/toolchain. The sha256 and size are measured from the file itself, and checked
against the file's .sha256 and the fragment-<platform>.json the build wrote, when they are there. The Mac
archives' bundle (lar-sdk-bundle.json) and dxc-macos.json are read and checked too. Standard library only.

Usage:  python3 -I manifest.py <40-digit commit> <outdir> [--repo owner/name]
Exit:   0 written, 1 something is wrong (nothing is written then).
"""

import argparse
import hashlib
import json
import os
import re
import sys
import tarfile
import zipfile

# (json key, platform part of the asset name, extension, toolchain label pattern, fragment file)
PLATFORMS = (
    ("sdkPrebuilt", "windows-x86_64", ".zip", r"llvm-mingw-[0-9]+", "fragment-windows.json"),
    ("sdkPrebuiltLinux", "linux-x86_64", ".tar.br", r"linux-kit-[0-9]+", "fragment-linux.json"),
)
# The Mac packages are separate entries in the same json: the SDK and the pinned shader compiler
# library (DirectXShaderCompiler v1.9.2609). Both are .tar.gz archives on the same release.
MAC_PLATFORMS = (
    ("sdkPrebuiltMac", "macos-arm64", r"^lar-rxsdk-prebuilt-%s-macos-arm64\.tar\.gz$", "fragment-macos.json"),
    ("sdkPrebuiltMacDxc", "mac-dxc", r"^lar-rxsdk-mac-dxc-%s-v1\.9\.2609\.tar\.gz$", "fragment-macos-dxc.json"),
)


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def read_json(path):
    with open(path, "r", encoding="utf-8-sig") as handle:
        return json.load(handle)


def find_asset(outdir, short, platform, extension, toolchain_pattern):
    """The one archive of this platform for this commit, and its toolchain label."""
    pattern = re.compile(
        rf"^lar-rxsdk-prebuilt-{short}-{re.escape(platform)}-({toolchain_pattern}){re.escape(extension)}$"
    )
    found = []
    for name in sorted(os.listdir(outdir)):
        match = pattern.match(name)
        if match and os.path.isfile(os.path.join(outdir, name)):
            found.append((name, match.group(1)))
    if len(found) > 1:
        raise SystemExit(
            "More than one {} archive for {} in {}: {}. Keep the one to publish.".format(platform, short, outdir, ", ".join(name for name, _ in found))
        )
    return found[0] if found else None


def find_mac_asset(outdir, short, pattern, platform):
    """The one Mac archive for this commit (its name has no separately captured toolchain)."""
    regex = re.compile(pattern % re.escape(short))
    found = [name for name in sorted(os.listdir(outdir))
             if regex.match(name) and os.path.isfile(os.path.join(outdir, name))]
    if len(found) > 1:
        raise SystemExit(
            "More than one {} archive for {} in {}: {}. Keep the one to publish.".format(platform, short, outdir, ", ".join(found))
        )
    return found[0] if found else None


def check_sha_file(path, asset, sha256):
    """The .sha256 beside an archive ('<hash>  <name>', sha256sum format), when it is there."""
    sha_path = path + ".sha256"
    if not os.path.isfile(sha_path):
        print(f"warning: {asset} has no .sha256 file", file=sys.stderr)
        return
    with open(sha_path, "r", encoding="utf-8-sig") as handle:
        parts = handle.read().split()
    if len(parts) < 2 or parts[0].lower() != sha256 or parts[1].lstrip("*") != asset:
        raise SystemExit("{} does not agree with {} (it says {}).".format(sha_path, asset, " ".join(parts)))


def check_fragment(outdir, key, fragment_name, entry):
    """The fragment the build wrote (same fields as the entry), when it is there."""
    fragment_path = os.path.join(outdir, fragment_name)
    if not os.path.isfile(fragment_path):
        return
    fragment = read_json(fragment_path).get(key)
    if fragment is None:
        raise SystemExit(f"{fragment_name} has no {key} entry.")
    for field in ("asset", "sha256", "size", "sdkCommit", "toolchain", "architecture", "macosDeploymentTarget", "dxcCommit"):
        if field not in entry:
            continue
        if fragment.get(field) != entry[field]:
            raise SystemExit(
                f"{fragment_name} says {field}={fragment.get(field)!r}, but the archive says {entry[field]!r}. Was the archive rebuilt after the fragment was written?"
            )


def tar_names(archive, asset):
    names = archive.getnames()
    for name in names:
        clean = name.removeprefix("./")
        if "\\" in name or clean.startswith("/") or ".." in clean.split("/"):
            raise SystemExit(f"{asset} has an entry name that cannot be used: {name}")
    return names


def tar_member(archive, asset, wanted):
    for name in archive.getnames():
        clean = name.removeprefix("./")
        if clean == wanted:
            return archive.extractfile(name)
    raise SystemExit(f"{asset} has no {wanted} at its root.")


def check_zip_bundle(path, sha, toolchain):
    """A zip's lar-sdk-bundle.json says which commit and toolchain it was built from; the launcher checks that."""
    with zipfile.ZipFile(path) as archive:
        names = archive.namelist()
        for name in names:
            if "\\" in name:
                raise SystemExit(f"{os.path.basename(path)} has an entry name with a backslash: {name}")
        if "lar-sdk-bundle.json" not in names:
            raise SystemExit(f"{os.path.basename(path)} has no lar-sdk-bundle.json at its root.")
        bundle = json.loads(archive.read("lar-sdk-bundle.json").decode("utf-8-sig"))
    if bundle.get("sdkCommit") != sha:
        raise SystemExit("{} was built from {}, not {}.".format(os.path.basename(path), bundle.get("sdkCommit"), sha))
    if bundle.get("toolchain") != toolchain:
        raise SystemExit(
            "{} says toolchain {} but its name says {}.".format(os.path.basename(path), bundle.get("toolchain"), toolchain)
        )


def check_macos_bundle(path, sha, architecture="arm64", deployment_target="26.0"):
    """The Mac SDK's lar-sdk-bundle.json says which commit, toolchain and target it was built for."""
    asset = os.path.basename(path)
    with tarfile.open(path, "r:gz") as archive:
        tar_names(archive, asset)
        bundle_file = tar_member(archive, asset, "lar-sdk-bundle.json")
        bundle = json.loads(bundle_file.read().decode("utf-8-sig"))
    if bundle.get("sdkCommit") != sha:
        raise SystemExit("{} was built from {}, not {}.".format(asset, bundle.get("sdkCommit"), sha))
    if bundle.get("toolchain") != "macos-arm64":
        raise SystemExit("{} says toolchain {}, not macos-arm64.".format(asset, bundle.get("toolchain")))
    if bundle.get("architecture") != architecture:
        raise SystemExit("{} was built for {!r}, not {}.".format(asset, bundle.get("architecture"), architecture))
    if bundle.get("macosDeploymentTarget") != deployment_target:
        raise SystemExit("{} targets macOS {!r}, not {}.".format(asset, bundle.get("macosDeploymentTarget"), deployment_target))


def check_macos_dxc(path, architecture="arm64", deployment_target="26.0"):
    """The Mac shader compiler archive's json and library; returns its dxcCommit."""
    asset = os.path.basename(path)
    with tarfile.open(path, "r:gz") as archive:
        names = {name.removeprefix("./") for name in tar_names(archive, asset)}
        if "lib/libdxcompiler.dylib" not in names:
            raise SystemExit(f"{asset} has no lib/libdxcompiler.dylib.")
        if not any(re.match(r"^LICEN[CS]E", name) for name in names):
            raise SystemExit(f"{asset} has no licence file at its root.")
        info_file = tar_member(archive, asset, "dxc-macos.json")
        info = json.loads(info_file.read().decode("utf-8-sig"))
    if info.get("architecture") != architecture:
        raise SystemExit("{} was built for {!r}, not {}.".format(asset, info.get("architecture"), architecture))
    if info.get("macosDeploymentTarget") != deployment_target:
        raise SystemExit("{} targets macOS {!r}, not {}.".format(asset, info.get("macosDeploymentTarget"), deployment_target))
    dxc_commit = info.get("dxcCommit")
    if not isinstance(dxc_commit, str) or not re.fullmatch(r"[0-9a-f]{40}", dxc_commit):
        raise SystemExit(f"{asset} names no 40-digit dxcCommit.")
    return dxc_commit


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("commit", help="the full 40-digit commit hash the SDKs were built from")
    parser.add_argument("outdir", help="the folder with the archives (build-windows.ps1 / build-linux.sh -Out / <outdir>)")
    parser.add_argument("--repo", default="mzzvxm/LAR-RXSDK", help="the repository that holds the release (default %(default)s)")
    parser.add_argument("--server", default="https://github.com", help=argparse.SUPPRESS)
    args = parser.parse_args()

    sha = args.commit.strip().lower()
    if not re.fullmatch(r"[0-9a-f]{40}", sha):
        raise SystemExit(f"The commit must be the full 40-digit hash (the build scripts print it), not {args.commit!r}.")
    short = sha[:12]
    tag = "sdk-" + short
    outdir = os.path.abspath(args.outdir)
    if not os.path.isdir(outdir):
        raise SystemExit(f"{outdir} is not a folder.")

    result = {}
    for key, platform, extension, toolchain_pattern, fragment_name in PLATFORMS:
        found = find_asset(outdir, short, platform, extension, toolchain_pattern)
        if found is None:
            print(f"no {platform} archive for {short} in {outdir}: no {key} entry")
            continue
        asset, toolchain = found
        path = os.path.join(outdir, asset)
        size = os.path.getsize(path)
        sha256 = sha256_of(path)
        if size == 0:
            raise SystemExit(f"{asset} is empty.")
        check_sha_file(path, asset, sha256)
        if extension == ".zip":
            check_zip_bundle(path, sha, toolchain)
        entry = {
            "asset": asset,
            "url": f"{args.server}/{args.repo}/releases/download/{tag}/{asset}",
            "sha256": sha256,
            "size": size,
            "sdkCommit": sha,
            "toolchain": toolchain,
        }
        check_fragment(outdir, key, fragment_name, entry)
        result[key] = entry
        print(f"{key}: {asset} ({size} bytes, sha256 {sha256})")

    for key, platform, pattern, fragment_name in MAC_PLATFORMS:
        asset = find_mac_asset(outdir, short, pattern, platform)
        if asset is None:
            print(f"no {platform} archive for {short} in {outdir}: no {key} entry")
            continue
        path = os.path.join(outdir, asset)
        size = os.path.getsize(path)
        sha256 = sha256_of(path)
        if size == 0:
            raise SystemExit(f"{asset} is empty.")
        check_sha_file(path, asset, sha256)
        url = f"{args.server}/{args.repo}/releases/download/{tag}/{asset}"
        if key == "sdkPrebuiltMac":
            check_macos_bundle(path, sha)
            entry = {
                "asset": asset,
                "url": url,
                "sha256": sha256,
                "size": size,
                "sdkCommit": sha,
                "toolchain": "macos-arm64",
                "architecture": "arm64",
                "macosDeploymentTarget": "26.0",
            }
        else:
            dxc_commit = check_macos_dxc(path)
            entry = {
                "asset": asset,
                "url": url,
                "sha256": sha256,
                "size": size,
                "dxcCommit": dxc_commit,
                "architecture": "arm64",
                "macosDeploymentTarget": "26.0",
            }
        check_fragment(outdir, key, fragment_name, entry)
        result[key] = entry
        print(f"{key}: {asset} ({size} bytes, sha256 {sha256})")

    if not result:
        raise SystemExit(f"Nothing was built for {short} in {outdir}, so there is nothing to write.")

    name = f"sdk-prebuilt-{short}.json"
    target = os.path.join(outdir, name)
    with open(target, "w", encoding="utf-8", newline="\n") as handle:
        json.dump(result, handle, indent=2)
        handle.write("\n")
    print()
    with open(target, "r", encoding="utf-8") as handle:
        print(handle.read(), end="")
    print(f"wrote {target}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
