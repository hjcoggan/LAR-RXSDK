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

With --merge-existing FILE (a json already on the release, such as a downloaded sdk-prebuilt-<12>.json) the
entries for platforms that are not built here are kept from FILE byte for byte, and the new entries are added
after them. FILE must not already have one of the keys built here.

Usage:  python3 -I manifest.py <40-digit commit> <outdir> [--repo owner/name] [--merge-existing FILE]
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
DEPLOYMENT_TARGET = "26.0"
MAC_PLATFORMS = (
    ("sdkPrebuiltMac", "macos-arm64", r"^lar-rxsdk-prebuilt-%s-macos-arm64\.tar\.gz$", "fragment-macos.json"),
    ("sdkPrebuiltMacDxc", "mac-dxc", r"^lar-rxsdk-mac-dxc-%s-v1\.9\.2609\.tar\.gz$", "fragment-macos-dxc.json"),
)
KNOWN_KEYS = tuple(entry[0] for entry in PLATFORMS) + tuple(entry[0] for entry in MAC_PLATFORMS)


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
        r"^lar-rxsdk-prebuilt-%s-%s-(%s)%s$" % (short, re.escape(platform), toolchain_pattern, re.escape(extension))
    )
    found = []
    for name in sorted(os.listdir(outdir)):
        match = pattern.match(name)
        if match and os.path.isfile(os.path.join(outdir, name)):
            found.append((name, match.group(1)))
    if len(found) > 1:
        raise SystemExit(
            "More than one %s archive for %s in %s: %s. Keep the one to publish."
            % (platform, short, outdir, ", ".join(name for name, _ in found))
        )
    return found[0] if found else None


def find_mac_asset(outdir, short, pattern, platform):
    """The one Mac archive for this commit (its name has no separately captured toolchain)."""
    regex = re.compile(pattern % re.escape(short))
    found = [name for name in sorted(os.listdir(outdir))
             if regex.match(name) and os.path.isfile(os.path.join(outdir, name))]
    if len(found) > 1:
        raise SystemExit(
            f"More than one {platform} archive for {short} in {outdir}: {', '.join(found)}. Keep the one to publish."
        )
    return found[0] if found else None


def check_sha_file(path, asset, sha256):
    """The .sha256 beside an archive ('<hash>  <name>', sha256sum format), when it is there."""
    sha_path = path + ".sha256"
    if not os.path.isfile(sha_path):
        print("warning: %s has no .sha256 file" % asset, file=sys.stderr)
        return
    with open(sha_path, "r", encoding="utf-8-sig") as handle:
        parts = handle.read().split()
    if len(parts) < 2 or parts[0].lower() != sha256 or parts[1].lstrip("*") != asset:
        raise SystemExit("%s does not agree with %s (it says %s)." % (sha_path, asset, " ".join(parts)))


def check_fragment(outdir, key, fragment_name, entry):
    """The fragment the build wrote (same fields as the entry), when it is there."""
    fragment_path = os.path.join(outdir, fragment_name)
    if not os.path.isfile(fragment_path):
        return
    fragment = read_json(fragment_path).get(key)
    if fragment is None:
        raise SystemExit("%s has no %s entry." % (fragment_name, key))
    for field in ("asset", "sha256", "size", "sdkCommit", "toolchain", "architecture", "macosDeploymentTarget", "dxcCommit", "appleClangMajor"):
        if field not in entry:
            continue
        if fragment.get(field) != entry[field]:
            raise SystemExit(
                "%s says %s=%r, but the archive says %r. Was the archive rebuilt after the fragment was written?"
                % (fragment_name, field, fragment.get(field), entry[field])
            )


def check_zip_bundle(path, sha, toolchain):
    """A zip's lar-sdk-bundle.json says which commit and toolchain it was built from; the launcher checks that."""
    with zipfile.ZipFile(path) as archive:
        names = archive.namelist()
        for name in names:
            if "\\" in name:
                raise SystemExit("%s has an entry name with a backslash: %s" % (os.path.basename(path), name))
        if "lar-sdk-bundle.json" not in names:
            raise SystemExit("%s has no lar-sdk-bundle.json at its root." % os.path.basename(path))
        bundle = json.loads(archive.read("lar-sdk-bundle.json").decode("utf-8-sig"))
    if bundle.get("sdkCommit") != sha:
        raise SystemExit("%s was built from %s, not %s." % (os.path.basename(path), bundle.get("sdkCommit"), sha))
    if bundle.get("toolchain") != toolchain:
        raise SystemExit(
            "%s says toolchain %s but its name says %s." % (os.path.basename(path), bundle.get("toolchain"), toolchain)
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


def check_macos_bundle(path, sha, architecture="arm64", deployment_target=DEPLOYMENT_TARGET):
    """The Mac SDK's lar-sdk-bundle.json says which commit, toolchain, target and compiler it was built for."""
    asset = os.path.basename(path)
    with tarfile.open(path, "r:gz") as archive:
        tar_names(archive, asset)
        bundle = json.loads(tar_member(archive, asset, "lar-sdk-bundle.json").read().decode("utf-8-sig"))
    if bundle.get("sdkCommit") != sha:
        raise SystemExit(f"{asset} was built from {bundle.get('sdkCommit')}, not {sha}.")
    if bundle.get("toolchain") != "macos-arm64":
        raise SystemExit(f"{asset} says toolchain {bundle.get('toolchain')}, not macos-arm64.")
    if bundle.get("architecture") != architecture:
        raise SystemExit(f"{asset} was built for {bundle.get('architecture')!r}, not {architecture}.")
    if bundle.get("macosDeploymentTarget") != deployment_target:
        raise SystemExit(f"{asset} targets macOS {bundle.get('macosDeploymentTarget')!r}, not {deployment_target}.")
    if not isinstance(bundle.get("appleClangMajor"), int) or bundle["appleClangMajor"] < 17:
        raise SystemExit(f"{asset} records no Apple clang major of 17 or more.")
    for field in ("libcxxVersion", "macosSdkVersion"):
        if not isinstance(bundle.get(field), str) or not bundle[field]:
            raise SystemExit(f"{asset} records no {field}.")
    return bundle["appleClangMajor"]


def check_macos_dxc(path, architecture="arm64", deployment_target=DEPLOYMENT_TARGET):
    """The Mac shader compiler archive's json and library; returns its dxcCommit."""
    asset = os.path.basename(path)
    with tarfile.open(path, "r:gz") as archive:
        names = {name.removeprefix("./") for name in tar_names(archive, asset)}
        if "lib/libdxcompiler.dylib" not in names:
            raise SystemExit(f"{asset} has no lib/libdxcompiler.dylib.")
        if not any(re.match(r"^LICEN[CS]E", name) for name in names):
            raise SystemExit(f"{asset} has no licence file at its root.")
        info = json.loads(tar_member(archive, asset, "dxc-macos.json").read().decode("utf-8-sig"))
    if info.get("architecture") != architecture:
        raise SystemExit(f"{asset} was built for {info.get('architecture')!r}, not {architecture}.")
    if info.get("macosDeploymentTarget") != deployment_target:
        raise SystemExit(f"{asset} targets macOS {info.get('macosDeploymentTarget')!r}, not {deployment_target}.")
    if not isinstance(info.get("appleClangMajor"), int) or info["appleClangMajor"] < 17:
        raise SystemExit(f"{asset} records no Apple clang major of 17 or more.")
    if not isinstance(info.get("libcxxVersion"), str) or not info["libcxxVersion"]:
        raise SystemExit(f"{asset} records no libcxxVersion.")
    dxc_commit = info.get("dxcCommit")
    if not isinstance(dxc_commit, str) or not re.fullmatch(r"[0-9a-f]{40}", dxc_commit):
        raise SystemExit(f"{asset} names no 40-digit dxcCommit.")
    return dxc_commit, info["appleClangMajor"]


def format_entry(key, entry):
    lines = json.dumps({key: entry}, indent=2).splitlines()
    return "\n".join(lines[1:-1])


def merge_with_existing(existing_path, built):
    """The bytes of existing_path with the entries not built here kept exactly, and the built entries added after them."""
    if not os.path.isfile(existing_path):
        raise SystemExit(f"{existing_path} is not a file.")
    with open(existing_path, "rb") as handle:
        raw = handle.read()
    try:
        text = raw.decode("utf-8-sig")
        existing = json.loads(text)
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise SystemExit(f"{existing_path} is not a json file: {error}") from error
    if not isinstance(existing, dict):
        raise SystemExit(f"{existing_path} is not a json object.")
    unknown = [key for key in existing if key not in KNOWN_KEYS]
    if unknown:
        raise SystemExit(f"{existing_path} has keys this script does not know: {', '.join(unknown)}")
    overlap = [key for key in built if key in existing]
    if overlap:
        raise SystemExit(
            f"{existing_path} already has {', '.join(overlap)}; --merge-existing adds platforms that are not built here. "
            "Write without --merge-existing to replace them."
        )
    body = text.rstrip()
    if not body.endswith("}"):
        raise SystemExit(f"{existing_path} does not end in '}}'.")
    body = body[:-1].rstrip()
    if body.endswith("{"):
        body += "\n"
    else:
        body += ",\n"
    new_entries = ",\n".join(format_entry(key, entry) for key, entry in built.items())
    merged = body + new_entries + "\n}\n"
    try:
        parsed = json.loads(merged)
    except json.JSONDecodeError as error:
        raise SystemExit(f"the merge with {existing_path} did not make valid json: {error}") from error
    for key, entry in existing.items():
        if parsed.get(key) != entry:
            raise SystemExit(f"the merge with {existing_path} changed {key}.")
    return merged


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("commit", help="the full 40-digit commit hash the SDKs were built from")
    parser.add_argument("outdir", help="the folder with the archives (build-windows.ps1 / build-linux.sh -Out / <outdir>)")
    parser.add_argument("--repo", default="mzzvxm/LAR-RXSDK", help="the repository that holds the release (default %(default)s)")
    parser.add_argument("--server", default="https://github.com", help=argparse.SUPPRESS)
    parser.add_argument("--merge-existing", metavar="FILE",
                        help="a sdk-prebuilt-<12>.json already on the release: keep the entries not built here from it, byte for byte")
    args = parser.parse_args()

    sha = args.commit.strip().lower()
    if not re.fullmatch(r"[0-9a-f]{40}", sha):
        raise SystemExit("The commit must be the full 40-digit hash (the build scripts print it), not %r." % args.commit)
    short = sha[:12]
    tag = "sdk-" + short
    outdir = os.path.abspath(args.outdir)
    if not os.path.isdir(outdir):
        raise SystemExit("%s is not a folder." % outdir)

    result = {}
    for key, platform, extension, toolchain_pattern, fragment_name in PLATFORMS:
        found = find_asset(outdir, short, platform, extension, toolchain_pattern)
        if found is None:
            print("no %s archive for %s in %s: no %s entry" % (platform, short, outdir, key))
            continue
        asset, toolchain = found
        path = os.path.join(outdir, asset)
        size = os.path.getsize(path)
        sha256 = sha256_of(path)
        if size == 0:
            raise SystemExit("%s is empty." % asset)
        check_sha_file(path, asset, sha256)
        if extension == ".zip":
            check_zip_bundle(path, sha, toolchain)
        entry = {
            "asset": asset,
            "url": "%s/%s/releases/download/%s/%s" % (args.server, args.repo, tag, asset),
            "sha256": sha256,
            "size": size,
            "sdkCommit": sha,
            "toolchain": toolchain,
        }
        check_fragment(outdir, key, fragment_name, entry)
        result[key] = entry
        print("%s: %s (%d bytes, sha256 %s)" % (key, asset, size, sha256))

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
            apple_major = check_macos_bundle(path, sha)
            entry = {
                "asset": asset,
                "url": url,
                "sha256": sha256,
                "size": size,
                "sdkCommit": sha,
                "toolchain": "macos-arm64",
                "architecture": "arm64",
                "macosDeploymentTarget": DEPLOYMENT_TARGET,
                "appleClangMajor": apple_major,
            }
        else:
            dxc_commit, apple_major = check_macos_dxc(path)
            entry = {
                "asset": asset,
                "url": url,
                "sha256": sha256,
                "size": size,
                "dxcCommit": dxc_commit,
                "architecture": "arm64",
                "macosDeploymentTarget": DEPLOYMENT_TARGET,
                "appleClangMajor": apple_major,
            }
        check_fragment(outdir, key, fragment_name, entry)
        result[key] = entry
        print(f"{key}: {asset} ({size} bytes, sha256 {sha256})")

    if not result:
        raise SystemExit(f"Nothing was built for {short} in {outdir}, so there is nothing to write.")

    name = f"sdk-prebuilt-{short}.json"
    target = os.path.join(outdir, name)
    if args.merge_existing:
        merged = merge_with_existing(args.merge_existing, result)
        with open(target, "w", encoding="utf-8", newline="") as handle:
            handle.write(merged)
    else:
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
