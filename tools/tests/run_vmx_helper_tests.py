#!/usr/bin/env python3
"""Compile and run the standalone VMX helper tests at all supported x86 levels.

The tests only need the SDK public headers and SIMDe headers. Point --simde-include at a
directory containing simde/ (for example thirdparty/simde or an SDK install include tree);
when thirdparty/simde is populated it is used by default.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TESTS = Path("tests/unit/ppc")
BASE_FLAGS = [
    "-std=c++23",
    "-O2",
    "-ffp-contract=off",
    "-Wall",
    "-Wextra",
    "-Wshadow",
    "-Wshadow-field",
    "-Wshadow-field-in-constructor-modified",
    "-Werror",
]
LEVELS = [
    ("sse4.1", ["-msse4.1"]),
    ("avx2", ["-march=x86-64-v3"]),
    ("avx512f+vl", ["-march=x86-64-v4"]),
    ("avx512vbmi+vl", ["-march=znver5"]),
    ("znver5-novbmi", ["-march=znver5", "-mno-avx512vbmi"]),
]
LEVEL_FEATURES = {
    "sse4.1": ("sse4.1",),
    "avx2": ("avx2", "fma", "f16c", "movbe", "bmi1", "bmi2", "lzcnt"),
    "avx512f+vl": ("avx512f", "avx512dq", "avx512cd", "avx512bw", "avx512vl"),
    "avx512vbmi+vl": (
        "avx512f", "avx512dq", "avx512cd", "avx512bw", "avx512vl", "avx512ifma",
        "avx512vbmi", "avx512vbmi2", "gfni", "vaes", "vpclmulqdq", "avx512vnni",
        "avx512bitalg", "avx512vpopcntdq",
    ),
    "znver5-novbmi": (
        "avx512f", "avx512dq", "avx512cd", "avx512bw", "avx512vl", "avx512ifma",
        "avx512vbmi2", "gfni", "vaes", "vpclmulqdq", "avx512vnni", "avx512bitalg",
        "avx512vpopcntdq",
    ),
}
PROGRAMS = [
    ("vmx_fast_path_test.cpp", "vmx_fast_path_test", []),
    ("vmx_store_ordering_test.cpp", "vmx_store_ordering_test", []),
]
COMPILE_TIMEOUT_SECONDS = 300
RUN_TIMEOUT_SECONDS = 300
PROBE_COMPILE_TIMEOUT_SECONDS = 60
PROBE_RUN_TIMEOUT_SECONDS = 30

FEATURE_PROBE_SOURCE = r"""
#include <cstdio>

#if defined(_MSC_VER)
#include <intrin.h>
static void probe_cpuid(unsigned leaf, unsigned sub, unsigned out[4]) {
  int regs[4];
  __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(sub));
  for (int i = 0; i < 4; ++i) out[i] = static_cast<unsigned>(regs[i]);
}
static unsigned long long probe_xgetbv0() { return _xgetbv(0); }
#else
#include <cpuid.h>
static void probe_cpuid(unsigned leaf, unsigned sub, unsigned out[4]) {
  __cpuid_count(leaf, sub, out[0], out[1], out[2], out[3]);
}
static unsigned long long probe_xgetbv0() {
  unsigned lo = 0, hi = 0;
  __asm__ __volatile__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  return (static_cast<unsigned long long>(hi) << 32) | lo;
}
#endif

int main() {
  unsigned max_basic[4] = {};
  probe_cpuid(0, 0, max_basic);
  const unsigned max_leaf = max_basic[0];
  unsigned one[4] = {};
  if (max_leaf >= 1) probe_cpuid(1, 0, one);
  unsigned seven[4] = {};
  if (max_leaf >= 7) probe_cpuid(7, 0, seven);
  unsigned max_ext[4] = {};
  unsigned ext[4] = {};
  probe_cpuid(0x80000000u, 0, max_ext);
  if (max_ext[0] >= 0x80000001u) probe_cpuid(0x80000001u, 0, ext);
  const bool xsave = (one[2] & (1u << 26)) != 0;
  const bool osxsave = (one[2] & (1u << 27)) != 0;
  unsigned long long xcr0 = 0;
  if (xsave && osxsave) xcr0 = probe_xgetbv0();
  const bool avx_os = xsave && osxsave && ((xcr0 & 0x6u) == 0x6u);
  const bool avx512_os = avx_os && ((xcr0 & 0xE6u) == 0xE6u);
  const bool has7 = max_leaf >= 7;
  const bool sse41 = (one[2] & (1u << 19)) != 0;
  const bool avx2 = avx_os && has7 && ((seven[1] & (1u << 5)) != 0);
  const bool fma = avx_os && ((one[2] & (1u << 12)) != 0);
  const bool f16c = avx_os && ((one[2] & (1u << 29)) != 0);
  const bool movbe = (one[2] & (1u << 22)) != 0;
  const bool bmi1 = has7 && ((seven[1] & (1u << 3)) != 0);
  const bool bmi2 = has7 && ((seven[1] & (1u << 8)) != 0);
  const bool lzcnt = (ext[2] & (1u << 5)) != 0;
  const bool avx512f = avx512_os && has7 && ((seven[1] & (1u << 16)) != 0);
  const bool avx512dq = avx512_os && has7 && ((seven[1] & (1u << 17)) != 0);
  const bool avx512ifma = avx512_os && has7 && ((seven[1] & (1u << 21)) != 0);
  const bool avx512cd = avx512_os && has7 && ((seven[1] & (1u << 28)) != 0);
  const bool avx512bw = avx512_os && has7 && ((seven[1] & (1u << 30)) != 0);
  const bool avx512vl = avx512_os && has7 && ((seven[1] & (1u << 31)) != 0);
  const bool avx512vbmi = avx512_os && has7 && ((seven[2] & (1u << 1)) != 0);
  const bool avx512vbmi2 = avx512_os && has7 && ((seven[2] & (1u << 6)) != 0);
  const bool gfni = has7 && ((seven[2] & (1u << 8)) != 0);
  const bool vaes = has7 && ((seven[2] & (1u << 9)) != 0);
  const bool vpclmulqdq = has7 && ((seven[2] & (1u << 10)) != 0);
  const bool avx512vnni = avx512_os && has7 && ((seven[2] & (1u << 11)) != 0);
  const bool avx512bitalg = avx512_os && has7 && ((seven[2] & (1u << 12)) != 0);
  const bool avx512vpopcntdq = avx512_os && has7 && ((seven[2] & (1u << 14)) != 0);
  auto emit = [](const char* name, bool present) {
    if (present) std::puts(name);
  };
  emit("sse4.1", sse41);
  emit("avx2", avx2);
  emit("fma", fma);
  emit("f16c", f16c);
  emit("movbe", movbe);
  emit("bmi1", bmi1);
  emit("bmi2", bmi2);
  emit("lzcnt", lzcnt);
  emit("avx512f", avx512f);
  emit("avx512dq", avx512dq);
  emit("avx512ifma", avx512ifma);
  emit("avx512cd", avx512cd);
  emit("avx512bw", avx512bw);
  emit("avx512vl", avx512vl);
  emit("avx512vbmi", avx512vbmi);
  emit("avx512vbmi2", avx512vbmi2);
  emit("gfni", gfni);
  emit("vaes", vaes);
  emit("vpclmulqdq", vpclmulqdq);
  emit("avx512vnni", avx512vnni);
  emit("avx512bitalg", avx512bitalg);
  emit("avx512vpopcntdq", avx512vpopcntdq);
  return 0;
}
"""


def resolve_simde_includes(values: list[str]) -> list[Path]:
    paths = [Path(value).resolve() for value in values]
    if not paths:
        default = ROOT / "thirdparty" / "simde"
        if (default / "simde").is_dir():
            paths = [default]
        elif os.environ.get("SIMDE_INCLUDE"):
            paths = [Path(os.environ["SIMDE_INCLUDE"]).resolve()]
        else:
            raise SystemExit(
                "No SIMDe headers found: initialize thirdparty/simde, set SIMDE_INCLUDE, "
                "or pass --simde-include <directory containing simde/>."
            )
    includes: list[Path] = []
    for path in paths:
        if not path.is_dir():
            raise SystemExit(f"SIMDe include directory does not exist: {path}")
        # Accept either the directory that contains simde/ or simde/ itself.
        include = path.parent if (path / "x86").is_dir() else path
        if include not in includes:
            includes.append(include)
    return includes


def missing_features(level_name: str, features: set[str]) -> list[str]:
    return [feature for feature in LEVEL_FEATURES.get(level_name, ()) if feature not in features]


def detect_host_features(clang: str, build: Path) -> set[str]:
    source = build / "cpu-features-probe.cpp"
    exe = build / ("cpu-features-probe.exe" if os.name == "nt" else "cpu-features-probe")
    source.write_text(FEATURE_PROBE_SOURCE, encoding="utf-8", newline="\n")
    compiled = subprocess.run(
        [clang, "-std=c++23", "-O2", str(source), "-o", str(exe)],
        capture_output=True, text=True, check=False, timeout=PROBE_COMPILE_TIMEOUT_SECONDS,
    )
    if compiled.returncode:
        raise SystemExit(f"CPU feature probe failed to compile:\n{compiled.stdout}{compiled.stderr}")
    probed = subprocess.run(
        [str(exe)], capture_output=True, text=True, check=False, timeout=PROBE_RUN_TIMEOUT_SECONDS,
    )
    if probed.returncode:
        raise SystemExit(f"CPU feature probe failed with exit {probed.returncode}:\n{probed.stdout}{probed.stderr}")
    return {line.strip() for line in probed.stdout.splitlines() if line.strip()}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--clang",
        default=os.environ.get("CLANGXX") or shutil.which("clang++"),
        help="clang++ executable (defaults to CLANGXX or clang++ on PATH)",
    )
    parser.add_argument(
        "--simde-include",
        action="append",
        default=[],
        help="directory containing simde/ (repeatable); defaults to thirdparty/simde",
    )
    parser.add_argument(
        "--sdk-include",
        default=str(ROOT / "include"),
        help="SDK public include directory (defaults to <sdk>/include)",
    )
    parser.add_argument(
        "--build-dir",
        default="",
        help="directory for the test binaries (defaults to a temporary directory)",
    )
    parser.add_argument(
        "--ordering-seconds",
        default="0.4",
        help="duration passed to each ordering litmus (default 0.4)",
    )
    args = parser.parse_args(argv)
    if not args.clang:
        raise SystemExit("No clang++ found: pass --clang <clang++> or set CLANGXX.")
    clang = str(Path(args.clang).resolve()) if Path(args.clang).exists() else args.clang
    sdk_include = Path(args.sdk_include).resolve()
    if not (sdk_include / "rex" / "ppc" / "vmx.h").is_file():
        raise SystemExit(f"SDK public headers not found under {sdk_include}")
    simde_includes = resolve_simde_includes(args.simde_include)
    include_flags: list[str] = []
    for include in [sdk_include, *simde_includes]:
        include_flags += ["-I", str(include)]

    temp = None
    if args.build_dir:
        build = Path(args.build_dir).resolve()
        build.mkdir(parents=True, exist_ok=True)
    else:
        temp = tempfile.TemporaryDirectory(prefix="vmx-helper-tests-")
        build = Path(temp.name)
    suffix = ".exe" if os.name == "nt" else ""
    failures = 0
    skipped = 0
    try:
        features = detect_host_features(clang, build)
        for source_name, stem, test_args in PROGRAMS:
            source = ROOT / TESTS / source_name
            if not source.is_file():
                raise SystemExit(f"Missing test source: {source}")
            for level_name, level_flags in LEVELS:
                missing = missing_features(level_name, features)
                if missing:
                    skipped += 1
                    print(f"SKIP {stem} {level_name}: host CPU lacks {', '.join(missing)}", flush=True)
                    continue
                exe = build / f"{stem}-{level_name}{suffix}"
                command = [clang, *BASE_FLAGS, *level_flags, *include_flags, str(source), "-o", str(exe)]
                try:
                    compiled = subprocess.run(
                        command, capture_output=True, text=True, check=False,
                        timeout=COMPILE_TIMEOUT_SECONDS,
                    )
                except subprocess.TimeoutExpired:
                    print(f"FAIL {stem} {level_name}: compile timed out after "
                          f"{COMPILE_TIMEOUT_SECONDS}s", flush=True)
                    failures += 1
                    continue
                if compiled.returncode:
                    print(f"FAIL {stem} {level_name}: compile failed", flush=True)
                    print(compiled.stdout + compiled.stderr, flush=True)
                    failures += 1
                    continue
                run_args = [*test_args]
                if stem == "vmx_store_ordering_test":
                    run_args.append(args.ordering_seconds)
                try:
                    run = subprocess.run(
                        [str(exe), *run_args], capture_output=True, text=True, check=False,
                        timeout=RUN_TIMEOUT_SECONDS,
                    )
                except subprocess.TimeoutExpired:
                    print(f"FAIL {stem} {level_name}: run timed out after "
                          f"{RUN_TIMEOUT_SECONDS}s", flush=True)
                    failures += 1
                    continue
                output = (run.stdout + run.stderr).strip()
                if run.returncode:
                    print(f"FAIL {stem} {level_name}: exit {run.returncode}", flush=True)
                    if output:
                        print(output, flush=True)
                    failures += 1
                    continue
                summary = output.splitlines()[0] if output else "PASS"
                print(f"PASS {stem} {level_name}: {summary}", flush=True)
                for line in output.splitlines()[1:]:
                    print(f"  {line}", flush=True)
    finally:
        if temp is not None:
            temp.cleanup()
    if failures:
        print(f"FAIL vmx helper tests: {failures} failed compile/run step(s)", flush=True)
        return 1
    suffix_note = f", {skipped} skipped" if skipped else ""
    print(f"PASS vmx helper tests: {len(PROGRAMS)} programs x {len(LEVELS)} levels{suffix_note}",
          flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
