#!/usr/bin/env python3
"""Relocate pkg-config files and check an extracted SDK for private build paths."""

import argparse
import json
import os
import re
from pathlib import Path

# The caller supplies private roots separately: workstation and laptop workspaces,
# Windows profiles, WSL homes and mounts, SDK build trees, kit staging, and older builds.
ROOT_SOURCES = (
    "desktop_workspace", "laptop_workspace", "windows_profiles", "wsl_homes",
    "wsl_mounts", "sdk_build_trees", "kit_staging", "historical_build_trees",
    "macos_workspace",
)


def relocate(root):
    for path in root.rglob("*.pc"):
        content = path.read_text(encoding="utf-8")
        relative = Path(os.path.relpath(root, path.parent)).as_posix()
        content, count = re.subn(r"(?m)^prefix=.*$", lambda _, prefix=relative: "prefix=${pcfiledir}/" + prefix, content)
        if count != 1:
            raise ValueError(f"{path} must have exactly one prefix")
        # Python 3.9 (the Mac's /usr/bin/python3) needs the newline argument passed explicitly.
        with open(path, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(content)


def patterns(sources):
    if set(sources) != set(ROOT_SOURCES):
        raise ValueError("private roots must name every build environment")
    roots = []
    for name in ROOT_SOURCES:
        values = sources[name]
        if not isinstance(values, list) or not values or any(not isinstance(v, str) or not v.strip() for v in values):
            raise ValueError(f"private roots missing for {name}")
        roots.extend(value.replace("\\", "/").rstrip("/") for value in values)
    if any(len(value) < 3 for value in roots):
        raise ValueError("private roots must not be filesystem roots")
    expressions = []
    for value in roots:
        for encoding in ("utf-8", "utf-16le", "utf-16be"):
            def part(char, encoding=encoding):
                if char == "/":
                    return (b"(?:" + re.escape("/".encode(encoding)) + b"|(?:"
                            + re.escape("\\".encode(encoding)) + b"){1,2})")
                return re.escape(char.encode(encoding))

            expressions.append(re.compile(b"".join(part(char) for char in value), re.IGNORECASE))
    return expressions


def check(root, sources):
    if not root.is_dir():
        raise ValueError(f"package directory does not exist: {root}")
    markers = patterns(sources)
    violations = []
    for path in root.rglob("*"):
        if not path.is_file() or path.is_symlink():
            continue
        data = path.read_bytes()
        name = path.relative_to(root).as_posix()
        if any(marker.search(data) for marker in markers):
            violations.append(name)
    if violations:
        raise ValueError("absolute paths in package: " + ", ".join(violations))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("relocate", "check"))
    parser.add_argument("root", type=Path)
    parser.add_argument("roots_file", nargs="?", help="JSON file containing the private build roots")
    args = parser.parse_args()
    if args.action == "relocate":
        relocate(args.root)
    else:
        if not args.roots_file:
            parser.error("check needs a private roots file")
        with open(args.roots_file, encoding="utf-8-sig") as handle:
            check(args.root, json.load(handle))


if __name__ == "__main__":
    main()
