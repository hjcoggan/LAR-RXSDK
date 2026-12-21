import gzip
import hashlib
import io
import json
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path

MANIFEST = Path(__file__).with_name("manifest.py")
COMMIT = "5934a85bc89f806de20caeb9f0fa5db28eca5802"
SHORT = COMMIT[:12]


def sha256_of(data):
    return hashlib.sha256(data).hexdigest()


def add_tar(archive, name, data, mode=0o644):
    info = tarfile.TarInfo(name)
    info.size = len(data)
    info.mode = mode
    archive.addfile(info, io.BytesIO(data))


def add_extra(archive, extra):
    for item in extra:
        name, content = item[0], item[1]
        mode = item[2] if len(item) > 2 else 0o644
        add_tar(archive, name, content, mode)


def mac_sdk_tar(path, bundle, extra=()):
    data = json.dumps(bundle, indent=2).encode("utf-8") + b"\n"
    with open(path, "wb") as raw, gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as gz, \
            tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as archive:
        add_tar(archive, "lar-sdk-bundle.json", data)
        add_extra(archive, extra)
    return path


def mac_dxc_tar(path, info, extra=()):
    data = json.dumps(info, indent=2).encode("utf-8") + b"\n"
    with open(path, "wb") as raw, gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as gz, \
            tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as archive:
        add_tar(archive, "dxc-macos.json", data)
        add_extra(archive, extra)
    return path


def run_manifest(outdir):
    done = subprocess.run([sys.executable, "-I", str(MANIFEST), COMMIT, str(outdir)],
                          capture_output=True, text=True, encoding="utf-8", errors="replace", check=False)
    return done


class ManifestTest(unittest.TestCase):
    def make_windows_linux(self, outdir):
        windows_asset = f"lar-rxsdk-prebuilt-{SHORT}-windows-x86_64-llvm-mingw-20261202.zip"
        bundle = json.dumps({"sdkCommit": COMMIT, "toolchain": "llvm-mingw-20261202"},
                            separators=(",", ":")).encode("utf-8")
        with zipfile.ZipFile(outdir / windows_asset, "w", compression=zipfile.ZIP_STORED) as archive:
            info = zipfile.ZipInfo("lar-sdk-bundle.json", date_time=(2026, 1, 1, 0, 0, 0))
            info.external_attr = 0o644 << 16
            archive.writestr(info, bundle)
        linux_asset = f"lar-rxsdk-prebuilt-{SHORT}-linux-x86_64-linux-kit-6.tar.br"
        (outdir / linux_asset).write_bytes(b"linux fixture archive bytes\n")
        for asset in (windows_asset, linux_asset):
            data = (outdir / asset).read_bytes()
            (outdir / (asset + ".sha256")).write_text(f"{sha256_of(data)}  {asset}\n", encoding="utf-8")
        for key, asset, toolchain, fragment in (
            ("sdkPrebuilt", windows_asset, "llvm-mingw-20261202", "fragment-windows.json"),
            ("sdkPrebuiltLinux", linux_asset, "linux-kit-6", "fragment-linux.json"),
        ):
            data = (outdir / asset).read_bytes()
            entry = {"asset": asset, "url": f"https://github.com/mzzvxm/LAR-RXSDK/releases/download/sdk-{SHORT}/{asset}",
                     "sha256": sha256_of(data), "size": len(data), "sdkCommit": COMMIT, "toolchain": toolchain}
            (outdir / fragment).write_text(json.dumps({key: entry}, indent=2), encoding="utf-8")
        return windows_asset, linux_asset

    def test_windows_and_linux_output_is_byte_for_byte_the_same(self):
        with tempfile.TemporaryDirectory() as temp:
            outdir = Path(temp)
            windows_asset, linux_asset = self.make_windows_linux(outdir)
            windows_data = (outdir / windows_asset).read_bytes()
            linux_data = (outdir / linux_asset).read_bytes()
            done = run_manifest(outdir)
            self.assertEqual(0, done.returncode, done.stdout + done.stderr)
            expected = (
                "{\n"
                "  \"sdkPrebuilt\": {\n"
                f"    \"asset\": \"{windows_asset}\",\n"
                f"    \"url\": \"https://github.com/mzzvxm/LAR-RXSDK/releases/download/sdk-{SHORT}/{windows_asset}\",\n"
                f"    \"sha256\": \"{sha256_of(windows_data)}\",\n"
                f"    \"size\": {len(windows_data)},\n"
                f"    \"sdkCommit\": \"{COMMIT}\",\n"
                "    \"toolchain\": \"llvm-mingw-20261202\"\n"
                "  },\n"
                "  \"sdkPrebuiltLinux\": {\n"
                f"    \"asset\": \"{linux_asset}\",\n"
                f"    \"url\": \"https://github.com/mzzvxm/LAR-RXSDK/releases/download/sdk-{SHORT}/{linux_asset}\",\n"
                f"    \"sha256\": \"{sha256_of(linux_data)}\",\n"
                f"    \"size\": {len(linux_data)},\n"
                f"    \"sdkCommit\": \"{COMMIT}\",\n"
                "    \"toolchain\": \"linux-kit-6\"\n"
                "  }\n"
                "}\n"
            )
            self.assertEqual(expected, (outdir / (f"sdk-prebuilt-{SHORT}.json")).read_text(encoding="utf-8"))

    def test_mac_sdk_and_dxc_entries_are_written_beside_windows_and_linux(self):
        with tempfile.TemporaryDirectory() as temp:
            outdir = Path(temp)
            self.make_windows_linux(outdir)
            sdk_asset = f"lar-rxsdk-prebuilt-{SHORT}-macos-arm64.tar.gz"
            mac_sdk_tar(outdir / sdk_asset, {"sdkCommit": COMMIT, "toolchain": "macos-arm64",
                                             "architecture": "arm64", "macosDeploymentTarget": "26.0"},
                        extra=[("bin/rexglue", b"binary", 0o755), ("lib/librexbase.dylib", b"lib")])
            dxc_asset = f"lar-rxsdk-mac-dxc-{SHORT}-v1.9.2609.tar.gz"
            mac_dxc_tar(outdir / dxc_asset, {"dxcVersion": "v1.9.2609", "dxcCommit": "a" * 40,
                                             "architecture": "arm64", "macosDeploymentTarget": "26.0"},
                        extra=[("lib/libdxcompiler.dylib", b"dylib"), ("LICENSE-LLVM.txt", b"llvm"),
                               ("LICENSE-MIT.txt", b"mit")])
            done = run_manifest(outdir)
            self.assertEqual(0, done.returncode, done.stdout + done.stderr)
            result = json.loads((outdir / (f"sdk-prebuilt-{SHORT}.json")).read_text(encoding="utf-8"))
            self.assertEqual(["sdkPrebuilt", "sdkPrebuiltLinux", "sdkPrebuiltMac", "sdkPrebuiltMacDxc"], list(result))
            sdk_entry = result["sdkPrebuiltMac"]
            data = (outdir / sdk_asset).read_bytes()
            self.assertEqual(f"https://github.com/mzzvxm/LAR-RXSDK/releases/download/sdk-{SHORT}/{sdk_asset}", sdk_entry["url"])
            self.assertEqual(sha256_of(data), sdk_entry["sha256"])
            self.assertEqual(len(data), sdk_entry["size"])
            self.assertEqual("macos-arm64", sdk_entry["toolchain"])
            self.assertEqual("arm64", sdk_entry["architecture"])
            self.assertEqual("26.0", sdk_entry["macosDeploymentTarget"])
            dxc_entry = result["sdkPrebuiltMacDxc"]
            data = (outdir / dxc_asset).read_bytes()
            self.assertEqual("a" * 40, dxc_entry["dxcCommit"])
            self.assertEqual(sha256_of(data), dxc_entry["sha256"])
            self.assertEqual(len(data), dxc_entry["size"])
            self.assertNotIn("toolchain", dxc_entry)

    def test_wrong_mac_bundle_or_dxc_json_is_refused(self):
        cases = (
            ({"sdkCommit": COMMIT, "toolchain": "macos-arm64", "architecture": "x86_64", "macosDeploymentTarget": "26.0"}, "x86_64"),
            ({"sdkCommit": COMMIT, "toolchain": "macos-arm64", "architecture": "arm64", "macosDeploymentTarget": "27.0"}, "27.0"),
            ({"sdkCommit": COMMIT, "toolchain": "llvm-mingw", "architecture": "arm64", "macosDeploymentTarget": "26.0"}, "toolchain"),
            ({"sdkCommit": "b" * 40, "toolchain": "macos-arm64", "architecture": "arm64", "macosDeploymentTarget": "26.0"}, "built from"),
        )
        for bundle, expected in cases:
            with self.subTest(bundle=bundle), tempfile.TemporaryDirectory() as temp:
                outdir = Path(temp)
                mac_sdk_tar(outdir / (f"lar-rxsdk-prebuilt-{SHORT}-macos-arm64.tar.gz"), bundle)
                done = run_manifest(outdir)
                self.assertNotEqual(0, done.returncode)
                self.assertIn(expected, done.stdout + done.stderr)
        dxc_cases = (
            ({"dxcCommit": "not-a-hash", "architecture": "arm64", "macosDeploymentTarget": "26.0"}, "dxcCommit"),
            ({"dxcCommit": "a" * 40, "architecture": "x86_64", "macosDeploymentTarget": "26.0"}, "x86_64"),
            ({"dxcCommit": "a" * 40, "architecture": "arm64", "macosDeploymentTarget": "27.0"}, "27.0"),
        )
        for info, expected in dxc_cases:
            with self.subTest(info=info), tempfile.TemporaryDirectory() as temp:
                outdir = Path(temp)
                mac_dxc_tar(outdir / (f"lar-rxsdk-mac-dxc-{SHORT}-v1.9.2609.tar.gz"), info,
                            extra=[("lib/libdxcompiler.dylib", b"dylib"), ("LICENSE-LLVM.txt", b"llvm")])
                done = run_manifest(outdir)
                self.assertNotEqual(0, done.returncode)
                self.assertIn(expected, done.stdout + done.stderr)

    def test_mac_fragment_mismatch_is_refused(self):
        with tempfile.TemporaryDirectory() as temp:
            outdir = Path(temp)
            sdk_asset = f"lar-rxsdk-prebuilt-{SHORT}-macos-arm64.tar.gz"
            mac_sdk_tar(outdir / sdk_asset, {"sdkCommit": COMMIT, "toolchain": "macos-arm64",
                                             "architecture": "arm64", "macosDeploymentTarget": "26.0"})
            (outdir / "fragment-macos.json").write_text(json.dumps({"sdkPrebuiltMac": {
                "asset": sdk_asset, "sha256": "0" * 64, "size": 1, "sdkCommit": COMMIT, "toolchain": "macos-arm64",
                "architecture": "arm64", "macosDeploymentTarget": "26.0"}}), encoding="utf-8")
            done = run_manifest(outdir)
            self.assertNotEqual(0, done.returncode)
            self.assertIn("fragment-macos.json says sha256", done.stdout + done.stderr)


if __name__ == "__main__":
    unittest.main()
