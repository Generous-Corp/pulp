#!/usr/bin/env python3
"""Bind a combined installer's bundles to their component and filesystem identity."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import sys
from urllib.parse import quote
import xml.etree.ElementTree as ET


def file_digest(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def bundle_digest(bundle: Path, filters: list[str]) -> str:
    """Hash literal entries, including empty directories and links, without following links.

    scandir and file reads raise on failure. No digest is emitted for a partial
    traversal. JSON framing preserves arbitrary filenames, including newlines.
    The regexes are the same --filter arguments passed to pkgbuild.
    """
    patterns = [re.compile(pattern) for pattern in filters]
    digest = hashlib.sha256()

    def visit(path: Path) -> None:
        relative = path.relative_to(bundle).as_posix()
        if any(pattern.search(relative) for pattern in patterns):
            return
        mode = path.lstat().st_mode
        row = [relative, stat.S_IFMT(mode), stat.S_IMODE(mode)]
        if stat.S_ISREG(mode):
            row.append(file_digest(path))
        elif stat.S_ISLNK(mode):
            row.append(os.readlink(path))
        elif not stat.S_ISDIR(mode):
            raise ValueError(f"unsupported bundle entry: {path}")
        digest.update(json.dumps(row, ensure_ascii=True).encode("ascii") + b"\0")
        if stat.S_ISDIR(mode):
            with os.scandir(path) as entries:
                children = sorted(entry.name for entry in entries)
            for name in children:
                visit(path / name)

    if not stat.S_ISDIR(bundle.lstat().st_mode):
        raise ValueError(f"bundle must be a real directory: {bundle}")
    visit(bundle)
    return digest.hexdigest()


def verify_component(expanded: Path, package: str, identifier: str, choice: str,
                     install_dir: str, bundle: str, executable: str) -> None:
    for name in (package, bundle, executable):
        if not name or name in (".", "..") or "/" in name:
            raise ValueError(f"invalid literal payload name: {name!r}")
    if not install_dir.startswith("/") or ".." in install_dir.split("/"):
        raise ValueError("invalid installed directory")
    # Check each directory before opening metadata or following the executable.
    current = expanded
    for part in (package, "Payload", *Path(install_dir).parts[1:], bundle, "Contents", "MacOS"):
        current = current / part
        if not stat.S_ISDIR(current.lstat().st_mode):
            raise ValueError(f"installed payload path must use real directories: {current}")
    if not stat.S_ISREG((current / executable).lstat().st_mode):
        raise ValueError("expected exactly one packaged payload executable as a regular file")
    info = ET.parse(expanded / package / "PackageInfo").getroot()
    if info.tag != "pkg-info" or info.get("identifier") != identifier or info.get("install-location") != "/":
        raise ValueError(f"packaged component identity/install-location mismatch: {package}")
    distribution = ET.parse(expanded / "Distribution").getroot()
    # productbuild appends a metadata-only pkg-ref for the same receipt.
    # Count archive locations separately, including any competing locations.
    refs = [(ref.text or "").strip() for ref in distribution.findall("pkg-ref")
            if ref.get("id") == identifier and (ref.text or "").strip()]
    choices = [node for node in distribution.findall("choice") if node.get("id") == choice]
    outline_entries = [node for node in distribution.findall("./choices-outline//line")
                       if node.get("choice") == choice]
    if (len(refs) != 1 or refs[0] not in (package, "#" + package, "#" + quote(package, safe=""))
            or len(choices) != 1
            or len(outline_entries) != 1
            or [ref.get("id") for ref in choices[0].findall("pkg-ref")] != [identifier]):
        raise ValueError(f"packaged component choice/reference mismatch: {package}")
    # Every component this recipe builds installs its staged tree at /. Another
    # component must not overwrite a verified bundle or replace its ancestors.
    for other in expanded.iterdir():
        if other.suffix != ".pkg" or other.name == package:
            continue
        if not stat.S_ISDIR(other.lstat().st_mode):
            raise ValueError(f"component must be a real directory: {other}")
        other_info = ET.parse(other / "PackageInfo").getroot()
        if other_info.tag != "pkg-info" or other_info.get("install-location") != "/":
            raise ValueError(f"packaged component install-location mismatch: {other.name}")
        cursor = other
        parts = ("Payload", *Path(install_dir).parts[1:], bundle)
        for index, part in enumerate(parts):
            cursor = cursor / part
            try:
                mode = cursor.lstat().st_mode
            except FileNotFoundError:
                break
            if index == len(parts) - 1 or not stat.S_ISDIR(mode):
                raise ValueError(f"another component overwrites verified payload: {cursor}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    digest = commands.add_parser("digest")
    digest.add_argument("bundle", type=Path)
    digest.add_argument("--filter", action="append", default=[])
    component = commands.add_parser("component")
    component.add_argument("expanded", type=Path)
    for name in ("package", "identifier", "choice", "install_dir", "bundle", "executable"):
        component.add_argument(name)
    args = parser.parse_args()
    try:
        if args.command == "digest":
            print(bundle_digest(args.bundle, args.filter))
        else:
            verify_component(args.expanded, args.package, args.identifier, args.choice,
                             args.install_dir, args.bundle, args.executable)
    except (OSError, ValueError, ET.ParseError) as error:
        print(f"error: packaged payload verification: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
