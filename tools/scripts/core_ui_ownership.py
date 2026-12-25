#!/usr/bin/env python3
"""Check that every file in core/view, core/canvas and core/render has one owner.
    python3 tools/scripts/core_ui_ownership.py          # check, print counts
    python3 tools/scripts/core_ui_ownership.py --list   # one line per file
A file the pinned Vellum export receipt lists moves to Vellum. Every other file,
and every exported file Pulp keeps, has one row in core_ui_ownership.json. A
tracked file with no owner, a file listed twice and a row for a file that is
gone all fail, so a pull request that adds, moves or deletes a file here edits
the data file with it. Deleting a receipt-only file needs no ownership-manifest
update because the scan checks current tracked paths and explicit ownership groups.
`pulp_ui_deletion_inventory.py` answers a different question: which consumers
still reference these trees.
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
# Keep the roots literal so the test input scanner tracks successor removals.
SUCCESSOR_ROOTS = (
    "integrations/pulp-vellum-audio",
    "integrations/pulp-vellum-components",
    "integrations/pulp-vellum-graph",
    "integrations/pulp-vellum-renderer3d",
)
DATA_PATH = "tools/scripts/core_ui_ownership.json"
# The test input scanner tracks this directory because the pin names the receipt.
RECEIPT_DIR = ".github/vellum-export-receipt"
PIN_PATH = f"{RECEIPT_DIR}/pin.json"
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
def _load(root: Path, path: str, tracked: set[str], **options):
    try:
        source = repository_file(root, path, path, tracked)
        return json.loads(source.read_text(encoding="utf-8"), **options)
    except (OSError, ValueError) as error:
        raise OwnershipError(f"{path}: {error}") from error
def repository_file(root: Path, path: str, label: str, tracked: set[str]) -> Path:
    """Resolve a tracked, regular repository file without leaving the checkout."""
    if not isinstance(path, str) or not path or PurePosixPath(path).is_absolute():
        raise OwnershipError(f"{label}: expected a relative repository path")
    candidate = PurePosixPath(path)
    if ".." in candidate.parts or str(candidate) != path:
        raise OwnershipError(f"{label}: invalid repository path {path!r}")
    if path not in tracked:
        raise OwnershipError(f"{label}: {path} is not a tracked file")
    candidate_path = root / path
    if candidate_path.is_symlink():
        raise OwnershipError(f"{label}: {path} is a symlink")
    resolved_root = root.resolve()
    resolved = candidate_path.resolve()
    if resolved_root not in resolved.parents or resolved == resolved_root:
        raise OwnershipError(f"{label}: {path} resolves outside the checkout")
    if not resolved.is_file() or resolved.is_symlink():
        raise OwnershipError(f"{label}: {path} is not a regular file")
    return resolved
def repository_path(root: Path, path: str, label: str) -> Path:
    """Resolve a normalized relative path that remains inside the checkout."""
    if not isinstance(path, str) or not path or PurePosixPath(path).is_absolute():
        raise OwnershipError(f"{label}: expected a relative repository path")
    candidate = PurePosixPath(path)
    if ".." in candidate.parts or str(candidate) != path:
        raise OwnershipError(f"{label}: invalid repository path {path!r}")
    candidate_path = root / path
    if candidate_path.is_symlink():
        raise OwnershipError(f"{label}: {path} is a symlink")
    resolved_root = root.resolve()
    resolved = candidate_path.resolve()
    if resolved_root not in resolved.parents or resolved == resolved_root:
        raise OwnershipError(f"{label}: {path} resolves outside the checkout")
    return resolved
def read_export_pin(root: Path, tracked: set[str]) -> tuple[dict, dict, list[str]]:
    """Read the pinned receipt and return its validated exported paths."""
    pin_file = repository_file(root, PIN_PATH, PIN_PATH, tracked)
    pin = json.loads(pin_file.read_text(encoding="utf-8"), object_pairs_hook=_unique_object)
    if (not isinstance(pin, dict) or not isinstance(pin.get("schema_version"), int) or
            isinstance(pin.get("schema_version"), bool) or pin.get("schema_version") != 1):
        raise TypeError("pin schema_version must be 1")
    receipt_path = pin.get("receipt_path")
    if (not isinstance(receipt_path, str) or
            not receipt_path.startswith(RECEIPT_DIR + "/")):
        raise TypeError("receipt_path must stay under the receipt directory")
    frozen = pin.get("frozen_paths")
    if (not isinstance(frozen, list) or not all(isinstance(path, str) for path in frozen) or
            len(frozen) != len(set(frozen))):
        raise TypeError("frozen_paths must be a unique array of strings")
    for path in frozen:
        repository_path(root, path, "pin frozen_path")
    receipt_file = repository_file(root, receipt_path, f"{PIN_PATH}.receipt_path", tracked)
    receipt = json.loads(receipt_file.read_text(encoding="utf-8"),
                         object_pairs_hook=_unique_object)
    if not isinstance(receipt, dict):
        raise TypeError("receipt must be an object")
    rows = receipt.get("files")
    if not isinstance(rows, list):
        raise TypeError("receipt files must be an array")
    paths = []
    for row in rows:
        if not isinstance(row, dict) or not isinstance(row.get("pulp_path"), str):
            raise TypeError("every receipt file needs a string pulp_path")
        path = row["pulp_path"]
        repository_path(root, path, "export receipt pulp_path")
        paths.append(path)
    if len(paths) != len(set(paths)):
        raise TypeError("export receipt contains duplicate pulp_path values")
    return pin, receipt, paths
def tracked_files(root: Path) -> set[str]:
    listing = subprocess.check_output(["git", "ls-files", "-z", "--", *ROOTS], cwd=root)
    return {path.decode() for path in listing.split(b"\0") if path}
def all_tracked_files(root: Path) -> set[str]:
    listing = subprocess.check_output(["git", "ls-files", "-z", "--cached", "--"], cwd=root)
    return {path.decode() for path in listing.split(b"\0") if path}
def exported_files(root: Path, tracked: set[str]) -> set[str]:
    try:
        return set(read_export_pin(root, tracked)[2])
    except (KeyError, TypeError, OSError, ValueError, OwnershipError) as error:
        raise OwnershipError(f"{PIN_PATH}: no readable export receipt ({error!r})") from error
def pulp_kept_files(root: Path, tracked: set[str]) -> set[str]:
    try:
        data = _load(root, D3_PATH, tracked, object_pairs_hook=_unique_object)
        if not isinstance(data, dict) or not isinstance(data.get("units"), list):
            raise TypeError("units must be an array")
        paths = []
        for unit in data["units"]:
            if not isinstance(unit, dict):
                raise TypeError("every D3 unit must be an object")
            kept = unit.get("pulp_kept")
            if kept is None:
                continue
            if not isinstance(kept, dict) or not isinstance(kept.get("files"), list):
                raise TypeError("pulp_kept.files must be an array")
            for path in kept["files"]:
                if not isinstance(path, str):
                    raise TypeError("pulp_kept files must be strings")
                repository_file(root, path, D3_PATH, tracked)
                paths.append(path)
        if len(paths) != len(set(paths)):
            raise TypeError("D3 pulp_kept files contain duplicates")
        return set(paths)
    except (AttributeError, KeyError, TypeError, OSError, ValueError) as error:
        raise OwnershipError(f"{D3_PATH}: {error!r}") from error
def group_problems(group: dict) -> list[str]:
    if not isinstance(group, dict):
        return [f"group is not an object: {group!r}"]
    name = group.get("id", "<no id>")
    owner = group.get("owner")
    if owner not in OWNERS:
        return [f"group {name}: unknown owner {owner!r}"]
    problems = []
    unknown = set(group) - {"id", "owner", "reason", "paths"} - EXTRA_KEYS[owner]
    if unknown:
        problems.append(f"group {name}: key(s) not allowed for {owner}: {', '.join(sorted(unknown))}")
    if (not isinstance(group.get("id"), str) or not group.get("id") or
            not isinstance(group.get("reason"), str) or not group.get("reason")):
        problems.append(f"group {name}: id, reason and paths are required")
    for flag in ("exported", "needs_relocation"):
        if flag in group and not isinstance(group[flag], bool):
            problems.append(f"group {name}: {flag} must be a boolean")
    raw_paths = group.get("paths")
    if not isinstance(raw_paths, list) or not raw_paths or not all(isinstance(path, str) for path in raw_paths):
        problems.append(f"group {name}: paths must be a non-empty array of strings")
        raw_paths = []
    if len(raw_paths) != len(set(raw_paths)):
        problems.append(f"group {name}: paths contain duplicates")
    paths = set(raw_paths)
    if owner == DELETED:
        platforms = group.get("platforms") or []
        if (not isinstance(platforms, list) or not platforms or
                not all(isinstance(platform, str) for platform in platforms) or
                not set(platforms) <= set(PLATFORMS) or (
                "all" in platforms and platforms != ["all"])):
            problems.append(f"group {name}: platforms must be [\"all\"] or a list of "
                            f"{', '.join(PLATFORMS[:-1])}; got {platforms}")
    if owner == MOVES:
        vellum_paths = group.get("vellum_paths")
        if (vellum_paths is None) == (group.get("vellum_gap") is not True):
            problems.append(f"group {name}: needs vellum_paths or \"vellum_gap\": true, not both")
        elif vellum_paths is not None and (
                not isinstance(vellum_paths, dict) or
                not all(isinstance(key, str) and isinstance(value, str) and value and
                        not PurePosixPath(value).is_absolute() and ".." not in PurePosixPath(value).parts
                        and str(PurePosixPath(value)) == value
                        for key, value in vellum_paths.items()) or
                set(vellum_paths) != paths):
            problems.append(f"group {name}: vellum_paths must name one file for every path")
    successors = group.get("successors", {})
    if not isinstance(successors, dict) or not all(
            isinstance(key, str) and isinstance(value, str) and value
            for key, value in successors.items()):
        problems.append(f"group {name}: successors must map paths to non-empty strings")
        successors = {}
    if set(successors) - paths:
        problems.append(f"group {name}: successors name a path the group does not list")
    if group.get("successors") and group.get("needs_relocation"):
        problems.append(f"group {name}: a relocated group cannot also need relocation")
    return problems
def ownership(root: Path) -> tuple[dict[str, dict], list[str]]:
    """({path: row}, problems) for every tracked file under ROOTS."""
    repository_tracked = all_tracked_files(root)
    data = _load(root, DATA_PATH, repository_tracked, object_pairs_hook=_unique_object)
    if (not isinstance(data, dict) or not isinstance(data.get("schema_version"), int) or
            isinstance(data.get("schema_version"), bool) or data.get("schema_version") != 1 or
            not isinstance(data.get("groups"), list)):
        raise OwnershipError(f"{DATA_PATH}: expected schema_version 1 and a groups list")
    tracked = tracked_files(root)
    exported = exported_files(root, repository_tracked)
    kept = pulp_kept_files(root, repository_tracked)
    if not tracked:
        raise OwnershipError(f"no tracked files under {', '.join(ROOTS)}")
    problems: list[str] = []
    listed: dict[str, list[dict]] = {}
    ids = Counter(group.get("id") for group in data["groups"])
    problems += [f"group id used twice: {name}" for name, count in ids.items() if count > 1]
    for group in data["groups"]:
        problems += group_problems(group)
        paths = group.get("paths", []) if isinstance(group, dict) else []
        if not isinstance(paths, list) or not all(isinstance(path, str) for path in paths):
            continue
        for path in paths:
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
        if successor:
            try:
                successor_file = repository_file(root, successor, f"successor of {path}", repository_tracked)
            except OwnershipError:
                successor_file = None
            if successor_file is None:
                problems.append(f"successor of {path} is missing or invalid: {successor}")
            elif not successor.startswith(tuple(directory + "/" for directory in SUCCESSOR_ROOTS)):
                problems.append(f"successor of {path} is outside the declared successor directories: {successor}")
        if path in kept and row["owner"] != STAYS:
            problems.append(f"{path} is pulp_kept in {D3_PATH} but {row['owner']} here")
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
