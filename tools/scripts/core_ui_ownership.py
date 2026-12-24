#!/usr/bin/env python3
"""Check that every file in core/view, core/canvas and core/render has one owner.

    python3 tools/scripts/core_ui_ownership.py          # check, print counts
    python3 tools/scripts/core_ui_ownership.py --list   # one line per file

A file the pinned Vellum export receipt lists moves to Vellum. Every other file,
and every exported file Pulp keeps, has one row in core_ui_ownership.json. A
tracked file with no owner, a file listed twice and a row for a file that is
gone all fail, so a pull request that adds, moves or deletes a file here edits
the data file with it. `pulp_ui_deletion_inventory.py` answers a different
question: which consumers still reference these trees.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from collections import Counter
from pathlib import Path, PurePosixPath

from pulp_ui_render_boundary import RENDER_2D

ROOT = Path(__file__).resolve().parents[2]
ROOTS = ("core/view", "core/canvas", "core/render")
DATA_PATH = "tools/scripts/core_ui_ownership.json"
PIN_PATH = ".github/vellum-export-receipt/pin.json"
D3_PATH = "tools/scripts/vellum_d3_units.json"
MOVES, STAYS, DELETED = "moves_to_vellum", "stays_in_pulp", "deleted_with"
OWNERS = (MOVES, STAYS, DELETED)
PLATFORMS = ("macos", "windows", "linux", "ios", "android", "web", "all")
# Keys a group may carry beyond id, owner, reason and paths, by owner.
EXTRA_KEYS = {
    MOVES: {"vellum_paths", "vellum_gap"},
    STAYS: {"exported", "successors", "needs_relocation"},
    DELETED: {"platforms"},
}


class OwnershipError(Exception):
    """An input the check cannot read; nothing about ownership is known."""


def _unique_object(pairs):
    keys = Counter(key for key, _ in pairs)
    repeated = sorted(key for key, count in keys.items() if count > 1)
    if repeated:
        raise OwnershipError(f"{DATA_PATH}: repeated JSON key(s): {', '.join(repeated)}")
    return dict(pairs)


def _load(root: Path, path: str, **options):
    try:
        return json.loads((root / path).read_text(encoding="utf-8"), **options)
    except (OSError, ValueError) as error:
        raise OwnershipError(f"{path}: {error}") from error


def tracked_files(root: Path) -> set[str]:
    listing = subprocess.check_output(["git", "ls-files", "-z", "--", *ROOTS], cwd=root)
    return {path.decode() for path in listing.split(b"\0") if path}


def exported_files(root: Path) -> set[str]:
    try:
        receipt = _load(root, _load(root, PIN_PATH)["receipt_path"])
        return {row["pulp_path"] for row in receipt["files"]}
    except (KeyError, TypeError) as error:
        raise OwnershipError(f"{PIN_PATH}: no readable export receipt ({error!r})") from error


def pulp_kept_files(root: Path) -> set[str]:
    try:
        return {path for unit in _load(root, D3_PATH)["units"]
                for path in unit.get("pulp_kept", {}).get("files", [])}
    except (AttributeError, KeyError, TypeError) as error:
        raise OwnershipError(f"{D3_PATH}: {error!r}") from error


def group_problems(group: dict) -> list[str]:
    name = group.get("id", "<no id>")
    owner = group.get("owner")
    if owner not in OWNERS:
        return [f"group {name}: unknown owner {owner!r}"]
    problems = []
    unknown = set(group) - {"id", "owner", "reason", "paths"} - EXTRA_KEYS[owner]
    if unknown:
        problems.append(f"group {name}: key(s) not allowed for {owner}: {', '.join(sorted(unknown))}")
    if not group.get("id") or not group.get("reason") or not group.get("paths"):
        problems.append(f"group {name}: id, reason and paths are required")
    paths = set(group.get("paths", []))
    if owner == DELETED:
        platforms = group.get("platforms") or []
        if not platforms or not set(platforms) <= set(PLATFORMS) or (
                "all" in platforms and platforms != ["all"]):
            problems.append(f"group {name}: platforms must be [\"all\"] or a list of "
                            f"{', '.join(PLATFORMS[:-1])}; got {platforms}")
    if owner == MOVES:
        vellum_paths = group.get("vellum_paths")
        if (vellum_paths is None) == (group.get("vellum_gap") is not True):
            problems.append(f"group {name}: needs vellum_paths or \"vellum_gap\": true, not both")
        elif vellum_paths is not None and (set(vellum_paths) != paths or not all(vellum_paths.values())):
            problems.append(f"group {name}: vellum_paths must name one file for every path")
    if set(group.get("successors", {})) - paths:
        problems.append(f"group {name}: successors name a path the group does not list")
    if group.get("successors") and group.get("needs_relocation"):
        problems.append(f"group {name}: a relocated group cannot also need relocation")
    return problems


def ownership(root: Path) -> tuple[dict[str, dict], list[str]]:
    """({path: row}, problems) for every tracked file under ROOTS."""
    data = _load(root, DATA_PATH, object_pairs_hook=_unique_object)
    if not isinstance(data, dict) or data.get("schema_version") != 1 or not isinstance(
            data.get("groups"), list):
        raise OwnershipError(f"{DATA_PATH}: expected schema_version 1 and a groups list")
    tracked = tracked_files(root)
    exported = exported_files(root)
    kept = pulp_kept_files(root)
    if not tracked:
        raise OwnershipError(f"no tracked files under {', '.join(ROOTS)}")

    problems: list[str] = []
    listed: dict[str, list[dict]] = {}
    ids = Counter(group.get("id") for group in data["groups"])
    problems += [f"group id used twice: {name}" for name, count in ids.items() if count > 1]
    for group in data["groups"]:
        problems += group_problems(group)
        for path in group.get("paths", []):
            listed.setdefault(path, []).append(group)

    for path, groups in sorted(listed.items()):
        if len(groups) > 1:
            problems.append(f"listed twice: {path} (groups {', '.join(str(g.get('id')) for g in groups)})")
        if path not in tracked:
            problems.append(f"stale row, not a tracked file under {'/, '.join(ROOTS)}/: {path}")
            continue
        for group in groups:
            override = group.get("exported") is True
            if path in exported and not override:
                problems.append(f"listed twice: {path} (export receipt and group {group.get('id')}; "
                                "only a group with \"exported\": true may claim an exported file)")
            elif override and path not in exported:
                problems.append(f"group {group.get('id')} is \"exported\": true but the receipt "
                                f"does not list {path}")

    rows: dict[str, dict] = {}
    for path in sorted(tracked):
        if path in listed:
            group = listed[path][0]
            row = {"owner": group.get("owner"), "group": group.get("id"),
                   "platforms": group.get("platforms", []),
                   "successor": group.get("successors", {}).get(path, ""),
                   "needs_relocation": group.get("needs_relocation", False)}
        elif path in exported:
            row = {"owner": MOVES, "group": "export-receipt", "platforms": [],
                   "successor": "", "needs_relocation": False}
        else:
            problems.append(f"no owner: {path} (add it to a group in {DATA_PATH})")
            continue
        rows[path] = row

        successor = row["successor"]
        if successor and (successor.startswith(tuple(item + "/" for item in ROOTS))
                          or not (root / successor).is_file()):
            problems.append(f"successor of {path} is missing or inside the shared trees: {successor}")
        if path in kept and row["owner"] == MOVES:
            problems.append(f"{path} is pulp_kept in {D3_PATH} but moves to Vellum here")
        if (path.startswith("core/render/") and PurePosixPath(path).stem in RENDER_2D
                and row["owner"] == STAYS):
            problems.append(f"{path} is 2D renderer source (pulp_ui_render_boundary.py) "
                            "but stays in Pulp here")
    return rows, problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--list", action="store_true",
                        help="print path, owner, platforms and successor for every file")
    args = parser.parse_args(argv)
    try:
        rows, problems = ownership(args.root.resolve())
    except OwnershipError as error:
        print(f"core-ui-ownership: {error}", file=sys.stderr)
        return 2
    if args.list:
        for path, row in rows.items():
            print(path, row["owner"], ",".join(row["platforms"]), row["successor"], sep="\t")
    else:
        for owner, count in sorted(Counter(row["owner"] for row in rows.values()).items()):
            print(f"{owner}: {count}")
        print(f"needs relocation before the shared view goes: "
              f"{sum(row['needs_relocation'] for row in rows.values())}")
    for problem in problems:
        print(f"core-ui-ownership: {problem}", file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main())
