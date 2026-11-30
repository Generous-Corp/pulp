#!/usr/bin/env python3
"""Check the installed Pulp SDK surface required by ``--ui vellum``.

With ``--lock``, it is also the release gate for an SDK whose UI comes from
Vellum (PulpConfig records ``PULP_SDK_UI_FROM_VELLUM`` ON). Such an SDK carries
the Vellum it was built against, and its ``pulp-vellum-provenance.json`` must
say that Vellum is ``pulp.lock``'s pinned release, verified file by file when
it was installed. Anything else (a local Vellum, another release, a missing
or malformed record) is refused, so a developer's Vellum can never ship.

The record is the install's own claim, checked against a manifest staged
beside the Vellum it copied. The gate does not take that manifest's word: it
also needs ``--archive``, pulp.lock's pinned archive, re-hashes it against the
lock, extracts it the way staging does, and compares the bundled tree with it:
the same paths, file contents, symlink targets and file modes, nothing added.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import stat
import sys
import tempfile
from pathlib import Path, PurePosixPath

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bundle_vellum_sdk  # noqa: E402


# Locations find_package(Vellum CONFIG PATHS <sdk>) searches under a prefix.
VELLUM_CONFIG_LAYOUTS = (
    ".",
    "cmake",
    "lib/cmake/Vellum",
    "lib/cmake",
    "share/Vellum",
    "share/Vellum/cmake",
    "share/cmake/Vellum",
)

TARGET_RE = re.compile(r"^\s*add_library\(\s*Pulp::vellum\s", re.MULTILINE)
UI_FROM_VELLUM_RE = re.compile(r'^set\(PULP_SDK_UI_FROM_VELLUM "ON"\)$', re.MULTILINE)
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")


def ui_from_vellum(prefix: Path) -> bool:
    config = prefix / "lib/cmake/Pulp/PulpConfig.cmake"
    return config.is_file() and bool(UI_FROM_VELLUM_RE.search(config.read_text(encoding="utf-8")))


def provenance_errors(prefix: Path, lock: Path) -> list[str]:
    """Why the bundled Vellum is not the verified pinned release, or nothing."""
    vellum = json.loads(lock.read_text(encoding="utf-8"))["vellum"]
    tag, digest = vellum["tag"], vellum["sdk_digest"]
    version = tag.removeprefix("v")
    record_path = prefix / "share/pulp/vellum-sdk" / version / "pulp-vellum-provenance.json"
    if not record_path.is_file():
        return [f"share/pulp/vellum-sdk/{version}/pulp-vellum-provenance.json is missing; "
                f"the SDK does not carry pulp.lock's Vellum {tag}"]
    try:
        record = json.loads(record_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        return [f"{record_path.name} is not JSON: {exc}"]
    errors = []
    if record.get("schema") != "pulp.vellum-sdk-provenance.v1":
        errors.append(f"{record_path.name} has schema {record.get('schema')!r}")
    if record.get("source") != "pinned-release" or record.get("verified") is not True:
        reason = f" ({record['reason']})" if record.get("reason") else ""
        errors.append(f"the bundled Vellum is {record.get('source')!r}, verified="
                      f"{record.get('verified')!r}{reason}; a release must carry the "
                      f"verified pinned release {tag}")
    if record.get("tag") != tag or record.get("version") != version:
        errors.append(f"the bundled Vellum is {record.get('tag')!r}, not pulp.lock's {tag}")
    archive = record.get("archive_sha256", "")
    if not HEX64_RE.match(str(archive)) or archive != digest:
        errors.append(f"the bundled Vellum's archive digest {archive!r} is not pulp.lock's {digest}")
    return errors


def _tree(root: Path) -> dict[str, tuple[str, str, int]]:
    """Every file and symlink under <root>: (kind, sha256 or link target, mode)."""
    entries: dict[str, tuple[str, str, int]] = {}
    for here, dirs, files in os.walk(root, followlinks=False):
        base = Path(here)
        for name in [*dirs, *files]:
            path = base / name
            relative = path.relative_to(root).as_posix()
            info = path.lstat()
            if stat.S_ISLNK(info.st_mode):
                entries[relative] = ("link", os.readlink(path), 0)
            elif stat.S_ISREG(info.st_mode):
                digest = hashlib.sha256(path.read_bytes()).hexdigest()
                entries[relative] = ("file", digest, stat.S_IMODE(info.st_mode))
            elif not stat.S_ISDIR(info.st_mode):
                entries[relative] = ("other", "", stat.S_IMODE(info.st_mode))
        dirs[:] = [d for d in dirs if not (base / d).is_symlink()]
    return entries


def bundled_tree_errors(prefix: Path, lock: Path, archive: Path | None) -> list[str]:
    """How the bundled Vellum differs from pulp.lock's pinned archive, or nothing."""
    vellum = json.loads(lock.read_text(encoding="utf-8"))["vellum"]
    tag, digest = vellum["tag"], vellum["sdk_digest"]
    if archive is None:
        return [f"--archive is required: the bundled Vellum is compared with pulp.lock's "
                f"pinned {tag} archive, not with the manifest staged beside it"]
    if not archive.is_file():
        return [f"--archive {archive} does not exist"]
    actual = hashlib.sha256(archive.read_bytes()).hexdigest()
    if actual != digest:
        return [f"--archive {archive.name} has digest {actual}, not pulp.lock's {digest}"]
    root = prefix / "share/pulp/vellum-sdk" / tag.removeprefix("v")
    record_path = root / "pulp-vellum-provenance.json"
    # The record names the part of the archive the install carries: "." (all of
    # it, the current layout) or "sdk/" (an install from before the CLI and its
    # tooling were bundled).
    try:
        bundled = json.loads(record_path.read_text(encoding="utf-8")).get("bundled", ".")
    except (OSError, json.JSONDecodeError):
        bundled = "."
    parts = PurePosixPath(str(bundled)).parts
    if any(part in ("..", "/") for part in parts):
        return [f"{record_path.name} names an unusable bundled tree {bundled!r}"]
    installed = root.joinpath(*parts)
    if not installed.is_dir():
        return [f"the bundled Vellum tree {installed} is missing"]
    with tempfile.TemporaryDirectory(prefix="pulp-vellum-gate-") as raw:
        bundle_vellum_sdk._safe_extract(archive, Path(raw))
        expected_root = Path(raw).joinpath(*parts)
        if not expected_root.is_dir():
            return [f"pulp.lock's {tag} archive has no {bundled} tree"]
        expected = _tree(expected_root)
    present = _tree(installed)
    present.pop("pulp-vellum-provenance.json", None)
    errors = []
    label = f"share/pulp/vellum-sdk/{root.name}" + (f"/{PurePosixPath(*parts)}" if parts else "")
    for relative in sorted(expected.keys() - present.keys()):
        errors.append(f"{label}/{relative} is missing from the bundled Vellum")
    for relative in sorted(present.keys() - expected.keys()):
        errors.append(f"{label}/{relative} is not part of pulp.lock's {tag} archive")
    for relative in sorted(expected.keys() & present.keys()):
        want, have = expected[relative], present[relative]
        if want[0] != have[0]:
            errors.append(f"{label}/{relative} is a {have[0]}, not the archive's {want[0]}")
        elif want[1] != have[1]:
            what = "links elsewhere than" if want[0] == "link" else "differs from"
            errors.append(f"{label}/{relative} {what} pulp.lock's {tag} archive")
        elif want[2] != have[2]:
            errors.append(f"{label}/{relative} has mode {have[2]:04o}, not the archive's "
                          f"{want[2]:04o}")
    return errors


def check(prefix: Path) -> list[str]:
    errors: list[str] = []
    if not (prefix / "include/pulp/vellum/editor.hpp").is_file():
        errors.append("include/pulp/vellum/editor.hpp is missing")

    if not (prefix / "lib/libpulp-vellum.a").is_file():
        errors.append("lib/libpulp-vellum.a is missing")

    targets = prefix / "lib/cmake/Pulp/PulpTargets.cmake"
    if not targets.is_file() or not TARGET_RE.search(targets.read_text(encoding="utf-8")):
        errors.append("the installed CMake package has no Pulp::vellum target")

    # PulpConfig.cmake hints this staged package for find_package(Vellum), and
    # CMake only reads VellumConfig.cmake from its documented search layouts
    # under a prefix, so a misplaced file would still fail at configure time.
    staged = [p for p in (prefix / "share/pulp/vellum-sdk").glob("*/sdk") if p.is_dir()]
    if not any(
        (sdk / layout / "VellumConfig.cmake").is_file()
        for sdk in staged
        for layout in VELLUM_CONFIG_LAYOUTS
    ):
        errors.append(
            "share/pulp/vellum-sdk/<version>/sdk has no VellumConfig.cmake package"
        )
    return errors


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("prefix", type=Path)
    parser.add_argument("--lock", type=Path,
                        help="pulp.lock: also require a Vellum-mode SDK's bundled Vellum to be "
                             "its verified pinned release")
    parser.add_argument("--archive", type=Path,
                        help="pulp.lock's pinned Vellum archive; with --lock, required for a "
                             "Vellum-mode SDK, whose bundled Vellum must match it file by file")
    args = parser.parse_args()
    errors = check(args.prefix)
    if args.lock is not None and ui_from_vellum(args.prefix):
        errors += provenance_errors(args.prefix, args.lock)
        errors += bundled_tree_errors(args.prefix, args.lock, args.archive)
    if errors:
        for error in errors:
            print(f"vellum-sdk-staging: ERROR: {error}")
        return 1
    print("vellum-sdk-staging: required Pulp::vellum surface present")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
