#!/usr/bin/env python3
"""Check Linux SDK ELF architecture, direct dependencies and glibc requirements."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import subprocess

MACHINES = {"linux-x64": 62, "linux-arm64": 183}
# The glibc of the system each release leg builds on: linux-x64 in an
# ubuntu:22.04 container, linux-arm64 on Ubuntu 24.04.
GLIBC_MAX = {62: (2, 35), 183: (2, 39)}
INTERPRETERS = {62: "/lib64/ld-linux-x86-64.so.2", 183: "/lib/ld-linux-aarch64.so.1"}
SYSTEM_LIBRARIES = frozenset("""
ld-linux-aarch64.so.1 ld-linux-x86-64.so.2
libc.so.6 libdl.so.2 libgcc_s.so.1 libm.so.6 libpthread.so.0 librt.so.1
libresolv.so.2 libstdc++.so.6 libutil.so.1
libasound.so.2 libdbus-1.so.3 libdrm.so.2 libEGL.so.1 libfontconfig.so.1
libfreetype.so.6 libgbm.so.1 libGL.so.1 libGLX.so.0 libjack.so.0
libX11.so.6 libX11-xcb.so.1 libxcb.so.1 libXcursor.so.1 libXext.so.6
libXfixes.so.3 libXi.so.6 libXinerama.so.1 libXrandr.so.2 libXrender.so.1
libXss.so.1 libXtst.so.6 libxkbcommon.so.0
libwayland-client.so.0 libwayland-cursor.so.0 libwayland-egl.so.1
libatk-1.0.so.0 libatk-bridge-2.0.so.0 libcairo.so.2 libgdk-3.so.0
libgdk_pixbuf-2.0.so.0 libgio-2.0.so.0 libglib-2.0.so.0 libgobject-2.0.so.0
libgtk-3.so.0 libjavascriptcoregtk-4.1.so.0 libpango-1.0.so.0
libpangocairo-1.0.so.0 libsoup-3.0.so.0 libwebkit2gtk-4.1.so.0
libudev.so.1 libvulkan.so.1 libz.so.1
""".split())
DYNAMIC = re.compile(r"\((NEEDED|SONAME|RUNPATH|RPATH)\).*?\[([^\]]*)\]")
ORIGIN = re.compile(r"(?:\$ORIGIN|\$\{ORIGIN\})(/[^$]*)?")


def elf_machine(path: Path) -> int | None:
    with path.open("rb") as stream:
        header = stream.read(20)
    if not header.startswith(b"\x7fELF"):
        return None
    if len(header) != 20 or header[4:6] != b"\x02\x01":
        raise ValueError(f"{path}: expected little-endian ELF64")
    if int.from_bytes(header[16:18], "little") not in (2, 3):
        return None
    return int.from_bytes(header[18:20], "little")


def metadata(path: Path) -> str:
    return subprocess.check_output(
        ["readelf", "-dW", "-VW", "-lW", str(path)], text=True, encoding="utf-8", env={**os.environ, "LC_ALL": "C"}
    )


def audit(path: Path, root: Path, machine: int) -> None:
    report = metadata(path)
    for loader in re.findall(r"Requesting program interpreter: ([^\]]+)\]", report):
        if loader != INTERPRETERS[machine]:
            raise ValueError(f"{path}: unexpected ELF interpreter {loader}")
    tags: dict[str, list[str]] = {}
    for key, value in DYNAMIC.findall(report):
        tags.setdefault(key, []).append(value)
    versions = report.partition("Version needs section")[2]
    for version in re.findall(r"Name: GLIBC_(\S+)", versions):
        if (not re.fullmatch(r"\d+(?:\.\d+)+", version)
                or tuple(map(int, version.split("."))) > GLIBC_MAX[machine]):
            raise ValueError(f"{path}: GLIBC_{version} exceeds the {'.'.join(map(str, GLIBC_MAX[machine]))} limit")

    for soname in tags.get("SONAME", []):
        link = path.with_name(soname)
        if not link.is_file() or not link.samefile(path):
            raise ValueError(f"{path}: missing or incorrect SONAME entry {soname}")

    # RUNPATH takes precedence. Check every recorded path, including an unused RPATH.
    search: dict[str, list[Path]] = {}
    for tag in ("RPATH", "RUNPATH"):
        if tag not in tags:
            continue
        search[tag] = []
        for entry in tags[tag][0].split(":"):
            match = ORIGIN.fullmatch(entry)
            directory = (path.parent / (match[1] or "").lstrip("/")).resolve() if match else None
            if directory is None or not directory.is_relative_to(root):
                raise ValueError(f"{path}: non-relocatable {tag} entry {entry!r}")
            search[tag].append(directory)
    for name in tags.get("NEEDED", []):
        if "/" in name or not name:
            raise ValueError(f"{path}: non-relocatable dependency {name!r}")
        for directory in search.get("RUNPATH", search.get("RPATH", [])):
            candidate = directory / name
            if candidate.exists():
                if (not candidate.resolve().is_relative_to(root) or not candidate.is_file()
                        or elf_machine(candidate) != machine):
                    raise ValueError(f"{path}: invalid ELF dependency {candidate}")
                break
        else:
            if name not in SYSTEM_LIBRARIES:
                raise ValueError(f"{path}: unresolved direct dependency {name}")


def check(prefix: Path, platform: str, consumer: Path | None = None) -> None:
    prefix = prefix.resolve(strict=True)
    machine = MACHINES[platform]
    count = 0
    for path in prefix.rglob("*"):
        if path.is_symlink() or not path.is_file():
            continue
        found = elf_machine(path)
        if found is None:
            continue
        if found != machine:
            raise ValueError(f"{path}: wrong ELF architecture for {platform}")
        audit(path, prefix, machine)
        count += 1
    if not count:
        raise ValueError(f"{prefix}: no SDK ELF binaries found")
    if consumer is not None:
        consumer = consumer.resolve(strict=True)
        if consumer.parent != prefix.parent or elf_machine(consumer) != machine:
            raise ValueError(f"{consumer}: expected an ELF consumer beside the SDK for {platform}")
        audit(consumer, prefix.parent, machine)
    print(f"Linux ELF audit passed for {platform} ({count} SDK binaries)")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path)
    parser.add_argument("consumer", nargs="?", type=Path)
    parser.add_argument("--platform", choices=MACHINES, required=True)
    args = parser.parse_args()
    try:
        check(args.prefix, args.platform, args.consumer)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"Linux ELF audit: {exc}\n")


if __name__ == "__main__":
    main()
