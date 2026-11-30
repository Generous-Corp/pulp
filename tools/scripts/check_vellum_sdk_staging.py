#!/usr/bin/env python3
"""Check the installed Pulp SDK surface required by ``--ui vellum``.

With ``--lock``, it is also the release gate for an SDK whose UI comes from
Vellum (PulpConfig records ``PULP_SDK_UI_FROM_VELLUM`` ON). Such an SDK carries
the Vellum it was built against, and its ``pulp-vellum-provenance.json`` must
say that Vellum is ``pulp.lock``'s pinned release, verified file by file when
it was installed. Anything else (a local Vellum, another release, a missing
or malformed record) is refused, so a developer's Vellum can never ship.
"""

from __future__ import annotations

import argparse
import json
import re
from pathlib import Path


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
    args = parser.parse_args()
    errors = check(args.prefix)
    if args.lock is not None and ui_from_vellum(args.prefix):
        errors += provenance_errors(args.prefix, args.lock)
    if errors:
        for error in errors:
            print(f"vellum-sdk-staging: ERROR: {error}")
        return 1
    print("vellum-sdk-staging: required Pulp::vellum surface present")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
