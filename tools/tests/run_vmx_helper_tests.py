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
PROGRAMS = [
    ("vmx_fast_path_test.cpp", "vmx_fast_path_test", []),
    ("vmx_store_ordering_test.cpp", "vmx_store_ordering_test", []),
]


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


def main() -> int:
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
    args = parser.parse_args()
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
    try:
        for source_name, stem, test_args in PROGRAMS:
            source = ROOT / TESTS / source_name
            if not source.is_file():
                raise SystemExit(f"Missing test source: {source}")
            for level_name, level_flags in LEVELS:
                exe = build / f"{stem}-{level_name}{suffix}"
                command = [clang, *BASE_FLAGS, *level_flags, *include_flags, str(source), "-o", str(exe)]
                compiled = subprocess.run(command, capture_output=True, text=True, check=False)
                if compiled.returncode:
                    print(f"FAIL {stem} {level_name}: compile failed", flush=True)
                    print(compiled.stdout + compiled.stderr, flush=True)
                    failures += 1
                    continue
                run_args = [*test_args]
                if stem == "vmx_store_ordering_test":
                    run_args.append(args.ordering_seconds)
                run = subprocess.run([str(exe), *run_args], capture_output=True, text=True, check=False)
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
    print(f"PASS vmx helper tests: {len(PROGRAMS)} programs x {len(LEVELS)} levels", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
