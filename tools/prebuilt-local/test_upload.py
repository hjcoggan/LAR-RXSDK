import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).parent
UPLOAD = HERE / "upload.ps1"
COMMIT = "0123456789abcdef0123456789abcdef01234567"
SHORT = COMMIT[:12]
REPO = "example-owner/fake-sdk"
TAG = "sdk-" + SHORT
MANIFEST = "sdk-prebuilt-" + SHORT + ".json"
PREFIX = f"https://github.com/{REPO}/releases/download/{TAG}/"


def sha(data):
    return hashlib.sha256(data).hexdigest()


class UploadTest(unittest.TestCase):
    def setUp(self):
        if os.name != "nt":
            self.skipTest("the stub gh.cmd test runs on Windows only")
        self.powershell = shutil.which("powershell") or shutil.which("pwsh")
        if not self.powershell:
            self.skipTest("PowerShell is not available on this host")
        self.temp = Path(tempfile.mkdtemp(prefix="lar-upload-test-"))
        self.out = self.temp / "out"
        self.out.mkdir()
        self.stub_dir = self.temp / "bin"
        self.stub_dir.mkdir()
        self.stub = self.temp / "stub-gh.py"
        self.stub.write_text(STUB, encoding="utf-8")
        self.gh_cmd = self.stub_dir / "gh.cmd"
        self.gh_cmd.write_text(
            f'@"{sys.executable}" -B "{self.stub}" %*\r\n', encoding="utf-8")
        self.env = os.environ.copy()
        self.env["PATH"] = str(self.stub_dir) + os.pathsep + self.env.get("PATH", "")
        self.env["STUB_GH_DIR"] = str(self.temp)
        self.env["STUB_GH_REPO"] = REPO
        self.env["STUB_GH_COMMIT"] = COMMIT
        if os.name == "nt":
            winps = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "WindowsPowerShell" / "v1.0" / "Modules"
            self.env["PSModulePath"] = str(winps) + os.pathsep + self.env.get("PSModulePath", "")

    def tearDown(self):
        shutil.rmtree(self.temp, ignore_errors=True)

    # ---- fixtures ----
    def asset(self, name, data):
        (self.out / name).write_bytes(data)
        (self.out / (name + ".sha256")).write_text(f"{sha(data)}  {name}\n", encoding="utf-8")
        return {"asset": name, "url": PREFIX + name, "sha256": sha(data), "size": len(data)}

    def win_entry(self, data, write=True):
        name = f"lar-rxsdk-prebuilt-{SHORT}-windows-x86_64-llvm-mingw-20261202.zip"
        entry = self.asset(name, data) if write else {"asset": name, "url": PREFIX + name, "sha256": sha(data), "size": len(data)}
        entry.update({"sdkCommit": COMMIT, "toolchain": "llvm-mingw-20261202"})
        return entry

    def linux_entry(self, data, write=True):
        name = f"lar-rxsdk-prebuilt-{SHORT}-linux-x86_64-linux-kit-6.tar.br"
        entry = self.asset(name, data) if write else {"asset": name, "url": PREFIX + name, "sha256": sha(data), "size": len(data)}
        entry.update({"sdkCommit": COMMIT, "toolchain": "linux-kit-6"})
        return entry

    def mac_entries(self, sdk_data=b"sdk archive", dxc_data=b"dxc archive"):
        sdk = self.asset(f"lar-rxsdk-prebuilt-{SHORT}-macos-arm64.tar.gz", sdk_data)
        sdk.update({"sdkCommit": COMMIT, "toolchain": "macos-arm64", "architecture": "arm64",
                    "macosDeploymentTarget": "26.0", "appleClangMajor": 21})
        dxc = self.asset(f"lar-rxsdk-mac-dxc-{SHORT}-v1.9.2609.tar.gz", dxc_data)
        dxc.update({"dxcCommit": "01b62ad47db7dee3dd33f90e7339cf9e860b3f93", "architecture": "arm64",
                    "macosDeploymentTarget": "26.0", "appleClangMajor": 21})
        return sdk, dxc

    def write_manifest(self, entries):
        path = self.out / MANIFEST
        data = (json.dumps(entries, indent=2) + "\n").encode("utf-8")
        path.write_bytes(data)
        return data

    def seed_release(self, live_entries, live_bytes=None, with_manifest=True):
        assets = []
        asset_dir = self.temp / "assets"
        asset_dir.mkdir(exist_ok=True)
        for key, entry in live_entries.items():
            name = entry["asset"]
            # the live asset is the archive; the entries must match the sizes on the release
            data = b"live " + name.encode()
            (asset_dir / name).write_bytes(data)
            # keep the json's size expectation equal to the seeded asset size, as on a real release
            entry = dict(entry)
            entry["size"] = len(data)
            entry["sha256"] = sha(data)
            live_entries[key] = entry
            assets.append({"name": name, "size": len(data), "id": len(assets) + 1})
        if live_bytes is None:
            live_bytes = (json.dumps(live_entries, indent=2) + "\n").encode("utf-8")
        if with_manifest:
            (asset_dir / MANIFEST).write_bytes(live_bytes)
            assets.append({"name": MANIFEST, "size": len(live_bytes), "id": len(assets) + 1})
        release = {"tag_name": TAG, "html_url": f"https://github.com/{REPO}/releases/tag/{TAG}",
                   "prerelease": True, "assets": assets}
        (self.temp / "release.json").write_text(json.dumps(release), encoding="utf-8")
        return live_bytes

    def log_lines(self):
        log = self.temp / "log.jsonl"
        if not log.exists():
            return []
        return [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines() if line.strip()]

    def run_upload(self, *extra, dry=False):
        ps = self.powershell
        if ps is None:
            self.skipTest("PowerShell is not available on this host")
        args = [ps, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(UPLOAD),
                "-Commit", COMMIT, "-Out", str(self.out), "-Repo", REPO]
        if dry:
            args.append("-DryRun")
        args.extend(extra)
        return subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace",
                              env=self.env, timeout=90, check=False)

    # ---- tests ----
    def test_gh_release_lookup_error_aborts_before_any_write(self):
        # A transient error while the release exists must not be taken as "no release".
        sdk, dxc = self.mac_entries()
        self.write_manifest({"sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        self.seed_release({"sdkPrebuilt": self.win_entry(b"w"), "sdkPrebuiltLinux": self.linux_entry(b"l")})
        (self.temp / "release-error-once.txt").write_text("gh: HTTP 503 Service Unavailable\n", encoding="utf-8")
        done = self.run_upload()
        self.assertNotEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertIn("503", done.stdout + done.stderr)
        writes = [line for line in self.log_lines()
                  if line[:2] in (["release", "upload"], ["release", "create"], ["release", "delete-asset"])]
        self.assertEqual([], writes, "nothing may be written after a failed release lookup")

    def test_validation_failure_touches_nothing_live(self):
        # L1: a changed entry whose local archive is missing must fail before the old json is deleted.
        live_bytes = self.seed_release({"sdkPrebuilt": self.win_entry(b"old windows"),
                                        "sdkPrebuiltLinux": self.linux_entry(b"old linux")})
        live = json.loads(live_bytes)
        live_win, live_lin = live["sdkPrebuilt"], live["sdkPrebuiltLinux"]
        # The local Windows archive is not in this folder: its changed entry cannot be validated.
        for suffix in ("", ".sha256"):
            (self.out / (live_win["asset"] + suffix)).unlink(missing_ok=True)
        changed = dict(live_win)
        changed["sha256"] = "0" * 64  # differs from the live entry, so this upload would replace it
        sdk, dxc = self.mac_entries()
        self.write_manifest({"sdkPrebuilt": changed, "sdkPrebuiltLinux": live_lin,
                             "sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        done = self.run_upload()
        self.assertNotEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertIn("is missing", done.stdout + done.stderr)
        writes = [line for line in self.log_lines()
                  if line[:2] in (["release", "upload"], ["release", "delete-asset"], ["release", "create"])]
        self.assertEqual([], writes, "validation must happen before anything live is touched")

    def test_failed_json_upload_is_recoverable_and_rerun_uploads_only_json(self):
        live_bytes = self.seed_release({"sdkPrebuilt": self.win_entry(b"old windows", write=False),
                                        "sdkPrebuiltLinux": self.linux_entry(b"old linux", write=False)})
        live = json.loads(live_bytes)
        live_win, live_lin = live["sdkPrebuilt"], live["sdkPrebuiltLinux"]
        sdk, dxc = self.mac_entries()
        merged = self.write_manifest({"sdkPrebuilt": live_win, "sdkPrebuiltLinux": live_lin,
                                      "sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        self.assertNotEqual(merged, live_bytes)
        # The Windows and Linux archives are not in this Mac-only out folder; their live assets cover them.
        self.assertFalse((self.out / live_win["asset"]).exists())
        self.assertFalse((self.out / live_lin["asset"]).exists())
        (self.temp / "fail-json-upload.txt").write_text("fail\n", encoding="utf-8")
        first = self.run_upload()
        self.assertNotEqual(0, first.returncode, first.stdout + first.stderr)
        self.assertIn("Recovery: gh release upload " + TAG, first.stdout + first.stderr)
        self.assertIn("--clobber", first.stdout + first.stderr)
        backup = self.out / ("live-" + MANIFEST)
        self.assertTrue(backup.exists(), "the live json from before the upload is kept on disk")
        self.assertEqual(live_bytes, backup.read_bytes())
        self.assertEqual(merged, (self.out / MANIFEST).read_bytes())
        release = json.loads((self.temp / "release.json").read_text(encoding="utf-8"))
        self.assertNotIn(MANIFEST, [a["name"] for a in release["assets"]],
                         "the failed clobber upload left the release without its json")
        # Remove the failure and run again: only the json is uploaded, and the read-back compares it byte for byte.
        (self.temp / "fail-json-upload.txt").unlink()
        before = len(self.log_lines())
        second = self.run_upload()
        self.assertEqual(0, second.returncode, second.stdout + second.stderr)
        uploads = [line for line in self.log_lines()[before:] if line[:2] == ["release", "upload"]]
        self.assertEqual(1, len(uploads), "a rerun uploads only the json: " + str(uploads))
        self.assertTrue(any(str(self.out / MANIFEST) == arg for arg in uploads[0]))
        self.assertFalse(any(arg.endswith("--dry-run") for arg in uploads[0]))
        release = json.loads((self.temp / "release.json").read_text(encoding="utf-8"))
        self.assertIn(MANIFEST, [a["name"] for a in release["assets"]])
        self.assertEqual(merged, (self.temp / "assets" / MANIFEST).read_bytes())

    def test_read_back_compares_the_json_byte_for_byte(self):
        sdk, dxc = self.mac_entries()
        self.write_manifest({"sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        (self.temp / "corrupt-json-upload.txt").write_text("corrupt\n", encoding="utf-8")
        done = self.run_upload()
        self.assertNotEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertIn("not the local file byte for byte", done.stdout + done.stderr)

    def test_new_release_uploads_and_reads_back(self):
        sdk, dxc = self.mac_entries()
        merged = self.write_manifest({"sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        done = self.run_upload()
        self.assertEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertEqual(merged, (self.temp / "assets" / MANIFEST).read_bytes())
        self.assertTrue(any(line[:2] == ["release", "create"] for line in self.log_lines()))
        self.assertTrue(any(line[:2] == ["release", "upload"] for line in self.log_lines()))

    def test_failed_create_rechecks_and_enters_the_live_json_guard(self):
        sdk, dxc = self.mac_entries()
        # The release does not exist at the first look; creating it races with another run that already put a
        # Windows/Linux json there. The local Mac-only json must then be refused.
        live_win = self.win_entry(b"old windows")
        live_lin = self.linux_entry(b"old linux")
        live_entries = {"sdkPrebuilt": live_win, "sdkPrebuiltLinux": live_lin}
        live_bytes = (json.dumps(live_entries, indent=2) + "\n").encode("utf-8")
        concurrent = {"tag_name": TAG, "html_url": f"https://github.com/{REPO}/releases/tag/{TAG}",
                      "prerelease": True,
                      "assets": [{"name": live_win["asset"], "size": live_win["size"], "id": 1},
                                 {"name": live_lin["asset"], "size": live_lin["size"], "id": 2},
                                 {"name": MANIFEST, "size": len(live_bytes), "id": 3}]}
        assets = self.temp / "assets"
        assets.mkdir()
        (assets / MANIFEST).write_bytes(live_bytes)
        (assets / live_win["asset"]).write_bytes(b"w")
        (assets / live_lin["asset"]).write_bytes(b"l")
        (self.temp / "concurrent-release.json").write_text(json.dumps(concurrent), encoding="utf-8")
        self.write_manifest({"sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        done = self.run_upload()
        self.assertNotEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertIn("would drop", done.stdout + done.stderr)
        uploads = [line for line in self.log_lines() if line[:2] in (["release", "upload"], ["release", "delete-asset"])]
        self.assertEqual([], uploads, "nothing may be uploaded after the re-entered live-json guard refuses")

    def test_an_unknown_live_key_is_not_dropped(self):
        live_entries = {"sdkPrebuilt": self.win_entry(b"w"), "sdkPrebuiltLinux": self.linux_entry(b"l")}
        live_bytes = (json.dumps({**live_entries, "notes": {"kept": True}}, indent=2) + "\n").encode("utf-8")
        self.seed_release(live_entries, live_bytes)
        live = json.loads(live_bytes)
        sdk, dxc = self.mac_entries()
        self.write_manifest({"sdkPrebuilt": live["sdkPrebuilt"], "sdkPrebuiltLinux": live["sdkPrebuiltLinux"],
                             "sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        done = self.run_upload()
        self.assertNotEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertIn("notes", done.stdout + done.stderr)
        self.assertIn("would drop", done.stdout + done.stderr)
        uploads = [line for line in self.log_lines() if line[:2] in (["release", "upload"], ["release", "delete-asset"])]
        self.assertEqual([], uploads, "an unknown live key stops the upload before anything is written")

    def test_no_json_release_with_unlisted_archives_is_refused(self):
        live_bytes = self.seed_release({"sdkPrebuilt": self.win_entry(b"w", write=False),
                                        "sdkPrebuiltLinux": self.linux_entry(b"l", write=False)}, with_manifest=False)
        self.assertTrue(live_bytes)
        sdk, dxc = self.mac_entries()
        self.write_manifest({"sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        done = self.run_upload()
        self.assertNotEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertIn("does not list", done.stdout + done.stderr)
        writes = [line for line in self.log_lines()
                  if line[:2] in (["release", "upload"], ["release", "delete-asset"], ["release", "create"])]
        self.assertEqual([], writes, "a release without json may not get a json that drops its archives")

    def test_saved_live_backup_allows_the_json_without_manifest_asset(self):
        win = self.win_entry(b"w", write=False)
        lin = self.linux_entry(b"l", write=False)
        live_entries = {"sdkPrebuilt": win, "sdkPrebuiltLinux": lin}
        live_bytes = self.seed_release(live_entries, with_manifest=False)
        live = json.loads(live_bytes)
        # An extra unlisted asset on the release; the saved live backup matches the local entries.
        release = json.loads((self.temp / "release.json").read_text(encoding="utf-8"))
        release["assets"].append({"name": "unrelated.bin", "size": 4, "id": 99})
        (self.temp / "release.json").write_text(json.dumps(release), encoding="utf-8")
        (self.temp / "assets" / "unrelated.bin").write_bytes(b"data")
        (self.out / ("live-" + MANIFEST)).write_bytes(live_bytes)
        sdk, dxc = self.mac_entries()
        self.write_manifest({"sdkPrebuilt": live["sdkPrebuilt"], "sdkPrebuiltLinux": live["sdkPrebuiltLinux"],
                             "sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        done = self.run_upload()
        self.assertEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertIn(MANIFEST, [a["name"] for a in json.loads((self.temp / "release.json").read_text(encoding="utf-8"))["assets"]])

    def test_failed_archive_upload_in_additive_upload_keeps_live_json(self):
        live_bytes = self.seed_release({"sdkPrebuilt": self.win_entry(b"w", write=False),
                                        "sdkPrebuiltLinux": self.linux_entry(b"l", write=False)})
        live = json.loads(live_bytes)
        sdk, dxc = self.mac_entries()
        merged = self.write_manifest({"sdkPrebuilt": live["sdkPrebuilt"], "sdkPrebuiltLinux": live["sdkPrebuiltLinux"],
                                      "sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        (self.temp / "fail-archive-upload.txt").write_text("fail\n", encoding="utf-8")
        done = self.run_upload()
        self.assertNotEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertIn("still in place", done.stdout + done.stderr)
        self.assertIn("Recovery:", done.stdout + done.stderr)
        self.assertEqual(live_bytes, (self.temp / "assets" / MANIFEST).read_bytes())
        self.assertNotEqual(merged, (self.temp / "assets" / MANIFEST).read_bytes())
        self.assertFalse(any(line[:2] == ["release", "delete-asset"] for line in self.log_lines()))

    def test_failed_archive_upload_in_replacing_upload_prints_recovery(self):
        old_sdk, old_dxc = self.mac_entries(b"old sdk", b"old dxc")
        live_bytes = self.seed_release({"sdkPrebuilt": self.win_entry(b"w", write=False),
                                        "sdkPrebuiltLinux": self.linux_entry(b"l", write=False),
                                        "sdkPrebuiltMac": old_sdk, "sdkPrebuiltMacDxc": old_dxc})
        live = json.loads(live_bytes)
        sdk, dxc = self.mac_entries(b"new sdk", b"new dxc")
        self.write_manifest({"sdkPrebuilt": live["sdkPrebuilt"], "sdkPrebuiltLinux": live["sdkPrebuiltLinux"],
                             "sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        (self.temp / "fail-archive-upload.txt").write_text("fail\n", encoding="utf-8")
        done = self.run_upload()
        self.assertNotEqual(0, done.returncode, done.stdout + done.stderr)
        self.assertIn("release has no " + MANIFEST, done.stdout + done.stderr)
        self.assertIn("Restore the previous json with:", done.stdout + done.stderr)
        self.assertIn("live-" + MANIFEST, done.stdout + done.stderr)
        self.assertNotIn(MANIFEST, [a["name"] for a in json.loads((self.temp / "release.json").read_text(encoding="utf-8"))["assets"]])
        self.assertTrue((self.out / ("live-" + MANIFEST)).exists())
        calls = [(i, line) for i, line in enumerate(self.log_lines()) if line[:2] in (["release", "delete-asset"], ["release", "upload"])]
        self.assertTrue(calls[0][1][:2] == ["release", "delete-asset"], "the old json goes before the archive upload")

    def test_successful_replacement_deletes_old_json_before_archives(self):
        old_sdk, old_dxc = self.mac_entries(b"old sdk", b"old dxc")
        live_bytes = self.seed_release({"sdkPrebuilt": self.win_entry(b"w", write=False),
                                        "sdkPrebuiltLinux": self.linux_entry(b"l", write=False),
                                        "sdkPrebuiltMac": old_sdk, "sdkPrebuiltMacDxc": old_dxc})
        live = json.loads(live_bytes)
        sdk, dxc = self.mac_entries(b"new sdk", b"new dxc")
        merged = self.write_manifest({"sdkPrebuilt": live["sdkPrebuilt"], "sdkPrebuiltLinux": live["sdkPrebuiltLinux"],
                                      "sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        done = self.run_upload()
        self.assertEqual(0, done.returncode, done.stdout + done.stderr)
        calls = [line for line in self.log_lines() if line[:2] in (["release", "delete-asset"], ["release", "upload"])]
        self.assertEqual(["release", "delete-asset"], calls[0][:2], "the old json is deleted first")
        archive_uploads = [line for line in calls if line[:2] == ["release", "upload"] and any(a != str(self.out / MANIFEST) and a.endswith(".tar.gz") for a in line)]
        self.assertTrue(archive_uploads, "archives upload after the delete")
        self.assertEqual(merged, (self.temp / "assets" / MANIFEST).read_bytes())

    def test_no_json_same_size_archives_upload_only_json(self):
        live_bytes = self.seed_release({"sdkPrebuilt": self.win_entry(b"w", write=False),
                                        "sdkPrebuiltLinux": self.linux_entry(b"l", write=False)}, with_manifest=False)
        live = json.loads(live_bytes)
        # Add the Mac assets on the release at the sizes the local Mac entries name.
        sdk, dxc = self.mac_entries(b"mac sdk", b"mac dxc")
        release = json.loads((self.temp / "release.json").read_text(encoding="utf-8"))
        for entry, data in ((sdk, b"mac sdk"), (dxc, b"mac dxc")):
            (self.temp / "assets" / entry["asset"]).write_bytes(data)
            release["assets"].append({"name": entry["asset"], "size": len(data), "id": len(release["assets"]) + 1})
            entry["size"] = len(data)
            entry["sha256"] = sha(data)
        (self.temp / "release.json").write_text(json.dumps(release), encoding="utf-8")
        merged = self.write_manifest({"sdkPrebuilt": live["sdkPrebuilt"], "sdkPrebuiltLinux": live["sdkPrebuiltLinux"],
                                      "sdkPrebuiltMac": sdk, "sdkPrebuiltMacDxc": dxc})
        # Remove every local archive: the entries are already on the release with the same sizes.
        for entry in (live["sdkPrebuilt"], live["sdkPrebuiltLinux"], sdk, dxc):
            (self.out / entry["asset"]).unlink(missing_ok=True)
        before = len(self.log_lines())
        done = self.run_upload()
        self.assertEqual(0, done.returncode, done.stdout + done.stderr)
        uploads = [line for line in self.log_lines()[before:] if line[:2] == ["release", "upload"]]
        self.assertEqual(1, len(uploads), "only the json uploads: " + str(uploads))
        self.assertEqual(merged, (self.temp / "assets" / MANIFEST).read_bytes())


STUB = r'''#!/usr/bin/env python3
import json, os, shutil, sys
from pathlib import Path

state = Path(os.environ["STUB_GH_DIR"])
repo = os.environ.get("STUB_GH_REPO", "mzzvxm/LAR-RXSDK")
commit = os.environ.get("STUB_GH_COMMIT", "0" * 40)
args = sys.argv[1:]
with (state / "log.jsonl").open("a", encoding="utf-8") as log:
    log.write(json.dumps(args) + "\n")

def fail(text, code=1):
    print(text, file=sys.stderr)
    sys.exit(code)

def release_path():
    return state / "release.json"

def load_release():
    p = release_path()
    return json.loads(p.read_text(encoding="utf-8")) if p.exists() else None

def save_release(rel):
    release_path().write_text(json.dumps(rel), encoding="utf-8")

def assets_dir():
    d = state / "assets"
    d.mkdir(exist_ok=True)
    return d

def maybe_release_error():
    err = state / "release-error.txt"
    if err.exists():
        fail(err.read_text(encoding="utf-8").strip())
    once = state / "release-error-once.txt"
    if once.exists():
        text = once.read_text(encoding="utf-8").strip()
        once.unlink()
        fail(text)

def release_asset_names(rel):
    return [a["name"] for a in rel.get("assets", [])]

if args[:2] == ["auth", "status"]:
    sys.exit(0)
if args[:2] == ["api", "user"]:
    print("tester")
    sys.exit(0)
if args and args[0] == "api":
    if len(args) >= 2 and args[1] == f"repos/{repo}" and "--jq" in args and args[-1] == ".permissions.push":
        print("true")
        sys.exit(0)
    if len(args) >= 2 and args[1].startswith(f"repos/{repo}/commits/") and "--jq" in args:
        print(commit)
        sys.exit(0)
    if len(args) == 2 and args[1].startswith(f"repos/{repo}/releases/tags/"):
        maybe_release_error()
        rel = load_release()
        if rel is None:
            fail("gh: Not Found (HTTP 404)")
        print(json.dumps(rel))
        sys.exit(0)
    fail("unexpected gh api: " + " ".join(args))

if args[:2] == ["release", "view"]:
    maybe_release_error()
    rel = load_release()
    if rel is None:
        fail("gh: Not Found (HTTP 404)")
    out = {"tagName": rel.get("tag_name"), "assets": rel.get("assets", []),
           "isPrerelease": rel.get("prerelease"), "url": rel.get("html_url")}
    print(json.dumps(out))
    sys.exit(0)

if args[:2] == ["release", "download"]:
    rel = load_release()
    if rel is None:
        fail("release not found")
    pattern = args[args.index("--pattern") + 1]
    directory = Path(args[args.index("--dir") + 1])
    if pattern not in release_asset_names(rel):
        fail("asset not found: " + pattern)
    src = assets_dir() / pattern
    if not src.exists():
        fail("asset file missing: " + pattern)
    directory.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, directory / pattern)
    sys.exit(0)

if args[:2] == ["release", "delete-asset"]:
    rel = load_release()
    if rel is None:
        fail("release not found")
    name = args[3]
    rel["assets"] = [a for a in rel.get("assets", []) if a["name"] != name]
    save_release(rel)
    (assets_dir() / name).unlink(missing_ok=True)
    sys.exit(0)

if args[:2] == ["release", "create"]:
    concurrent = state / "concurrent-release.json"
    if concurrent.exists():
        shutil.copyfile(concurrent, release_path())
        fail("gh: release already exists")
    if release_path().exists():
        fail("gh: release already exists")
    if (state / "create-error.txt").exists():
        fail((state / "create-error.txt").read_text(encoding="utf-8").strip())
    tag = args[2]
    save_release({"tag_name": tag, "html_url": f"https://github.com/{repo}/releases/tag/{tag}",
                  "prerelease": True, "assets": []})
    sys.exit(0)

if args[:2] == ["release", "upload"]:
    rel = load_release()
    if rel is None:
        fail("release not found")
    files = [Path(a) for a in args[3:] if not a.startswith("--")]
    fail_json = state / "fail-json-upload.txt"
    fail_archive = state / "fail-archive-upload.txt"
    corrupt_json = state / "corrupt-json-upload.txt"
    for f in files:
        if not f.name.endswith(".json") and fail_archive.exists():
            fail("gh: HTTP 500 failed to upload " + f.name)
    for f in files:
        if f.name.endswith(".json") and fail_json.exists():
            rel["assets"] = [a for a in rel.get("assets", []) if a["name"] != f.name]
            save_release(rel)
            (assets_dir() / f.name).unlink(missing_ok=True)
            fail("gh: HTTP 500 failed to upload " + f.name)
    next_id = max([a.get("id", 0) for a in rel.get("assets", [])] + [100]) + 1
    for f in files:
        data = f.read_bytes()
        if f.name.endswith(".json") and corrupt_json.exists():
            data = bytes([data[0] ^ 1]) + data[1:]
        (assets_dir() / f.name).write_bytes(data)
        existing = next((a for a in rel.get("assets", []) if a["name"] == f.name), None)
        if existing:
            existing["size"] = len(data)
        else:
            rel["assets"].append({"name": f.name, "size": len(data), "id": next_id})
            next_id += 1
    save_release(rel)
    sys.exit(0)

fail("unexpected gh: " + " ".join(args))
'''


if __name__ == "__main__":
    unittest.main()
