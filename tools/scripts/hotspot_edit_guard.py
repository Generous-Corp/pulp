#!/usr/bin/env python3
"""Refuse a branch that edits a registered shared hotspot aggregate directly.

A handful of generated files used to take an edit from nearly every pull
request, so two independent pull requests conflicted on them. Each such file
is split into one fragment per entry, and its combined view is assembled at
read or check time instead of committed. This guard keeps it that way: a
change that adds or modifies a registered aggregate path (a branch cut before
the split that still edits it, a hand-written copy, a tool that writes the old
single file) is refused, and the message names the fragment directory and the
command that writes it. Deleting the aggregate is allowed, since that is the
migration itself.

A hotspot that was a repeated literal inside hand-written files rather than a
file of its own (a value copied onto many rows) registers `path` as a glob and
an `added_line_pattern`: a change that adds a line matching the pattern to a
matching file is refused the same way, while every other edit to those files
passes.

Registered hotspots live in `tools/scripts/hotspot_edit_guard.json`.  A
`serialized` entry is a generated aggregate that has not yet been split into
fragments. A change to it is a review item, `hotspot:<registered path>`.
Deleting a serialized aggregate, or renaming it away, is a change to it too;
only a fragment-mode aggregate may be deleted freely, since that deletion is
the migration. A coordinated single writer says why it is the writer in a
commit on the branch with the line

  Serialized-Hotspot: <registered path> reason=<why this branch is the writer>

What the item does depends on the base revision's `.shipyard/config.toml`
(the base's, never the branch's, so a branch cannot switch it):

- With `[auto_merge] review_items_check` and `review_items_workflow` set,
  Shipyard's review-verdict rule requires the reviewer's exact-head APPROVE to
  accept the item (tools/scripts/review_items.py lists it for that rule). Here
  it is reported as needing that acknowledgement and does not fail, because
  no verdict exists before the push. The `Serialized-Hotspot:` line is then
  review context only (`author_note`): commit text is the author's, so it
  accepts nothing.
- Without them nothing would enforce the item, so the change fails unless a
  `Serialized-Hotspot:` line names its path.

`--review-items-json PATH` writes every review item as JSON.

  hotspot_edit_guard.py [--base REF] [--head REV]

The change is `merge-base(base, head)..head`, plus uncommitted edits when the
head is the working tree's HEAD, so it runs before a commit as well as at the
pre-push hook and on the drift-fast tier. Base resolution: --base,
PULP_HOTSPOT_GUARD_BASE, origin/$GITHUB_BASE_REF, HEAD^1 in a merge group or
on a pull request's merge checkout, then origin/main. Without that event
context (a local run) it falls back to origin/main as the clone last fetched
it, so on a stale clone it judges the branch against an old main; fetch first.

Exit codes: 0 no registered hotspot edited, or only serialized changes that
are review items or carry a `Serialized-Hotspot:` line where items are not
enforced; 1 any other registered hotspot change; 2 the registry or the git
range could not be read, or no base
resolved; 77 no base resolved under --skip-without-base (the ctest
registration's SKIP_RETURN_CODE: a checkout with no base to diff against, such
as a scheduled run on main, has no branch edit to judge; a skip, not a pass).
"""
from __future__ import annotations

import argparse
import fnmatch
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Callable

REGISTRY = Path("tools/scripts/hotspot_edit_guard.json")
SCHEMA = "pulp-hotspot-edit-guard/v1"


def _git(root: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", "-C", str(root), *args], capture_output=True, text=True,
                          encoding="utf-8", errors="replace")


def load_registry(root: Path, path: Path | None = None) -> list[dict]:
    """The registered hotspots; raises ValueError for an unusable registry."""
    path = path or root / REGISTRY
    doc = json.loads(path.read_text(encoding="utf-8"))
    if doc.get("schema") != SCHEMA:
        raise ValueError(f"{path}: schema {doc.get('schema')!r}, expected {SCHEMA!r}")
    hotspots = doc.get("hotspots")
    if not isinstance(hotspots, list) or not hotspots:
        raise ValueError(f"{path}: no hotspots registered")
    for spot in hotspots:
        mode = spot.get("mode", "fragment")
        if mode not in ("fragment", "serialized"):
            raise ValueError(f"{path}: hotspot {spot!r} has invalid mode {mode!r}")
        required = ("path", "writer") if mode == "serialized" else ("path", "fragments", "writer")
        for key in required:
            if not isinstance(spot.get(key), str) or not spot[key]:
                raise ValueError(f"{path}: hotspot {spot!r} has no {key}")
        pattern = spot.get("added_line_pattern")
        if pattern is not None:
            if mode == "serialized":
                # The pattern branch only judges added lines of changed files, so a
                # serialized entry with one would let its deletion or rename-away
                # skip the serialized classifier.
                raise ValueError(f"{path}: hotspot {spot['path']!r} is serialized and cannot "
                                 "have an added_line_pattern")
            if not isinstance(pattern, str) or not pattern:
                raise ValueError(f"{path}: hotspot {spot['path']!r} has an empty added_line_pattern")
            try:
                re.compile(pattern)
            except re.error as exc:
                raise ValueError(f"{path}: hotspot {spot['path']!r} added_line_pattern: {exc}") from exc
    return hotspots


def _is_commit(root: Path, ref: str) -> bool:
    return _git(root, "rev-parse", "--verify", "--quiet", ref + "^{commit}").returncode == 0


def resolve_base(root: Path, explicit: str | None, env: dict[str, str] | None = None) -> str | None:
    env = os.environ if env is None else env
    candidates = [explicit, env.get("PULP_HOTSPOT_GUARD_BASE")]
    if env.get("GITHUB_BASE_REF"):
        candidates.append("origin/" + env["GITHUB_BASE_REF"])
    if env.get("GITHUB_EVENT_NAME") in ("merge_group", "pull_request"):
        # Both check out a merge commit whose first parent is the base.
        candidates.append("HEAD^1")
    candidates.append("origin/main")
    for c in candidates:
        if c and _is_commit(root, c):
            return c
    return None


def changes(root: Path, base: str, head: str) -> dict[str, str]:
    """{path: status letter} for the range, uncommitted edits included when head is HEAD."""
    mb = _git(root, "merge-base", base, head)
    anchor = mb.stdout.strip() if mb.returncode == 0 and mb.stdout.strip() else base
    out: dict[str, str] = {}
    ranges = [[anchor, head]]
    if head == "HEAD":
        ranges.append([anchor])  # the working tree (staged and unstaged) against the anchor
    for rng in ranges:
        res = _git(root, "diff", "--name-status", "--no-renames", "-z", *rng)
        if res.returncode != 0:
            raise RuntimeError(f"git diff {' '.join(rng)} failed: {res.stderr.strip()}")
        fields = res.stdout.split("\0")
        for status, path in zip(fields[0::2], fields[1::2]):
            if path:
                out[path] = status[:1]
    # A path the working tree re-created after a committed deletion is an add.
    if head == "HEAD":
        for path in list(out):
            if out[path] == "D" and (root / path).exists():
                out[path] = "A"
    return out


def added_lines(root: Path, base: str, head: str, path: str) -> list[str]:
    """Lines the range adds to `path`, uncommitted edits included when head is HEAD."""
    mb = _git(root, "merge-base", base, head)
    anchor = mb.stdout.strip() if mb.returncode == 0 and mb.stdout.strip() else base
    ranges = [[anchor, head]] if head != "HEAD" else [[anchor]]
    lines: list[str] = []
    for rng in ranges:
        res = _git(root, "diff", "--no-renames", "--no-color", "-U0", *rng, "--", path)
        if res.returncode != 0:
            raise RuntimeError(f"git diff {' '.join(rng)} -- {path} failed: {res.stderr.strip()}")
        lines.extend(line[1:] for line in res.stdout.splitlines()
                     if line.startswith("+") and not line.startswith("+++"))
    return lines


SERIALIZED_NOTE = re.compile(r"^Serialized-Hotspot:[ \t]*(\S+)[ \t]+reason=[ \t]*(\S.*?)[ \t]*$",
                             re.MULTILINE)


def serialized_author_notes(root: Path, base: str, head: str) -> dict[str, str]:
    """{path: reason} declared by `Serialized-Hotspot:` lines in the branch's own commits."""
    mb = _git(root, "merge-base", base, head)
    anchor = mb.stdout.strip() if mb.returncode == 0 and mb.stdout.strip() else base
    res = _git(root, "log", "--format=%B%x00", f"{anchor}..{head}")
    if res.returncode != 0:
        raise RuntimeError(f"git log {anchor}..{head} failed: {res.stderr.strip()}")
    return {m.group(1): m.group(2) for m in SERIALIZED_NOTE.finditer(res.stdout)}


REVIEW_ITEM_KEYS = ("review_items_check", "review_items_workflow")


POLICY_REF = "origin/main"
PRE_ACTIVATION, ENFORCED, UNREADABLE = "pre-activation", "enforced", "unreadable"
PINS_FILE = "tools/scripts/review_items_capable_pins.json"
VERDICT_WORKFLOW = ".github/workflows/review-verdict.yml"
VERDICT_CONTEXT = "review-verdict"
SHIPYARD_REPO = "danielraffel/Shipyard"


def _show(root: Path, ref: str, path: str) -> str | None:
    res = _git(root, "show", f"{ref}:{path}")
    return res.stdout if res.returncode == 0 else None


def _gate_verified(root: Path, ref: str, config: dict, check: str, workflow: str) -> bool:
    """Whether `ref` carries a gate that can decide review items: the context
    is a required status check, the items workflow defines the named job, and
    the review-verdict workflow pins a Shipyard revision listed in the
    capable-pins file (added by the change that bumps the pin, so a revision
    that predates review items can never activate enforcement)."""
    required = config.get("governance", {}).get("required_status_checks")
    if not isinstance(required, list) or VERDICT_CONTEXT not in required:
        return False
    items_yml = _show(root, ref, workflow)
    if items_yml is None or not re.search(
            rf"(?m)^  [\w-]+:\n    name: {re.escape(check)}[ \t]*$", items_yml):
        return False
    pins_text, verdict = _show(root, ref, PINS_FILE), _show(root, ref, VERDICT_WORKFLOW)
    if pins_text is None or verdict is None:
        return False
    try:
        pins = set(json.loads(pins_text).get("pins", []))
    except (ValueError, AttributeError, TypeError):
        return False
    used = set(re.findall(
        rf"(?m)^[ \t]+repository: {re.escape(SHIPYARD_REPO)}\n(?:[ \t]+#.*\n)*[ \t]+ref: ([0-9a-f]{{40}})\b",
        verdict))
    return bool(used) and used <= pins


def review_items_policy(root: Path, ref: str) -> str:
    """The review-item policy of the protected revision `ref`.

    ENFORCED: its `.shipyard/config.toml` parses, sets both `[auto_merge]`
    review-item keys, and the gate that would decide items is verified to
    exist and be required (`_gate_verified`). PRE_ACTIVATION: it parses and the
    keys are absent, or set without a verified gate (nothing enforces an item).
    UNREADABLE: anything else (no such revision, no config, invalid TOML, a key
    of the wrong type); an unknown policy is never read as a disabled one."""
    text = _show(root, ref, ".shipyard/config.toml")
    if text is None:
        return UNREADABLE
    try:
        import tomllib
        config = tomllib.loads(text)
    except (ImportError, ValueError):
        return UNREADABLE
    table = config.get("auto_merge", {})
    if not isinstance(table, dict):
        return UNREADABLE
    values = [table.get(key) for key in REVIEW_ITEM_KEYS]
    if any(v is not None and not isinstance(v, str) for v in values):
        return UNREADABLE
    if not all(values):
        return PRE_ACTIVATION
    return ENFORCED if _gate_verified(root, ref, config, values[0], values[1]) else PRE_ACTIVATION


def review_items_enforced(root: Path, ref: str) -> bool:
    return review_items_policy(root, ref) == ENFORCED


def refused_statuses(spot: dict) -> tuple[str, ...]:
    """The diff statuses that count as a change to a whole-file hotspot.

    A fragment-mode aggregate may be deleted (that is the migration to its
    fragments), so only adding or changing it is refused. A serialized
    aggregate has one writer, so deleting it, which is also how `--no-renames`
    shows a rename away, is a change like any other."""
    if spot.get("mode", "fragment") == "serialized":
        return ("A", "M", "T", "D")
    return ("A", "M", "T")


def violations(hotspots: list[dict], changed: dict[str, str],
               added: "Callable[[str], list[str]] | None" = None) -> list[tuple[dict, str]]:
    """(hotspot, status) for every refused edit; status "L" is an added line.

    `added(path)` returns the lines the range adds to a path; it is needed only
    by a hotspot with an added_line_pattern."""
    found: list[tuple[dict, str]] = []
    for spot in hotspots:
        pattern = spot.get("added_line_pattern")
        if pattern is None:
            if changed.get(spot["path"]) in refused_statuses(spot):
                found.append((spot, changed[spot["path"]]))
            continue
        regex = re.compile(pattern)
        for path in sorted(changed):
            if changed[path] in ("A", "M", "T") and fnmatch.fnmatchcase(path, spot["path"]) \
                    and added is not None and any(regex.search(line) for line in added(path)):
                found.append(({**spot, "path": path}, "L"))
    return found


def merge_group_registry_conflicts(root: Path, base: str, head: str, hotspots: list[dict]) -> list[str]:
    """Serialized paths a merge-group range changes that the base registry did
    not register. Each entry was admitted under the previous registry, so a
    batch that registers a path (a ledger change) and edits it (another entry)
    is covered by no entry's review item."""
    old_text = _show(root, base, REGISTRY.as_posix())
    if old_text is None:
        raise RuntimeError(f"cannot read {REGISTRY.as_posix()} at {base}")
    old_file = Path(tempfile.mkdtemp(prefix="hotspot-base-")) / "registry.json"
    old_file.write_text(old_text, encoding="utf-8")
    old = load_registry(root, old_file)
    changed = changes(root, base, head)
    def serialized_paths(spots: list[dict]) -> set[str]:
        return {spot["path"] for spot, _ in violations(spots, changed)
                if spot.get("mode", "fragment") == "serialized"}
    return sorted(serialized_paths(hotspots) - serialized_paths(old))


def review_item_id(path: str) -> str:
    """The stable review item id for a serialized hotspot edit."""
    return f"hotspot:{path}"


def serialized_review_items(bad: list[tuple[dict, str]], notes: dict[str, str]) -> list[dict]:
    """One review item per serialized hotspot change. A `Serialized-Hotspot:`
    commit line naming the path is carried as `author_note`, context for the
    reviewer; it never accepts the item."""
    items = []
    for spot, status in bad:
        if spot.get("mode", "fragment") != "serialized":
            continue
        items.append({
            "id": review_item_id(spot["path"]),
            "kind": "serialized-hotspot",
            "path": spot["path"],
            "change": "deleted" if status == "D" else "changed",
            "writer": spot["writer"],
            "author_note": notes.get(spot["path"]),
        })
    return items


def review_items_for_range(root: Path, base: str, head: str,
                           registry: Path | None = None) -> tuple[list[dict], list[tuple[dict, str]]]:
    """(review items, fragment-mode refusals) for `merge-base(base, head)..head`.

    Raises ValueError for an unusable registry and RuntimeError for git."""
    hotspots = load_registry(root, registry)
    changed = changes(root, base, head)
    bad = violations(hotspots, changed, lambda path: added_lines(root, base, head, path))
    serialized = [entry for entry in bad if entry[0].get("mode", "fragment") == "serialized"]
    notes = serialized_author_notes(root, base, head) if serialized else {}
    refusals = [entry for entry in bad if entry[0].get("mode", "fragment") != "serialized"]
    return serialized_review_items(serialized, notes), refusals


def write_review_items(path: str | None, items: list[dict]) -> None:
    if path:
        Path(path).write_text(json.dumps({"schema": "pulp-review-items/v1", "items": items},
                                         indent=1, sort_keys=True) + "\n", encoding="utf-8")


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(allow_abbrev=False, description=__doc__.splitlines()[0])
    ap.add_argument("--root", default=str(Path(__file__).resolve().parents[2]))
    ap.add_argument("--base", default=None)
    ap.add_argument("--head", default="HEAD")
    ap.add_argument("--policy-ref", default=POLICY_REF,
                    help="protected revision whose .shipyard/config.toml decides whether review "
                         f"items are enforced, never the diff base (default {POLICY_REF})")
    ap.add_argument("--registry", default=None, help=f"default {REGISTRY}")
    ap.add_argument("--review-items-json", default=None,
                    help="write every review item (accepted or not) to this JSON file")
    ap.add_argument("--skip-without-base", action="store_true",
                    help="exit 77 (skipped) instead of 2 when no base resolves")
    a = ap.parse_args(argv[1:])
    root = Path(a.root).resolve()
    try:
        hotspots = load_registry(root, Path(a.registry) if a.registry else None)
    except (OSError, ValueError) as exc:
        print(f"hotspot-edit-guard: ERROR: cannot read the registry: {exc}", file=sys.stderr)
        return 2
    base = resolve_base(root, a.base)
    if base is None and a.skip_without_base:
        print("hotspot-edit-guard: SKIPPED: no base resolved (no --base, PULP_HOTSPOT_GUARD_BASE, "
              "pull-request or merge-group merge checkout, or origin/main); there is no branch edit "
              "to judge. This is a skip, not a pass.")
        return 77
    if base is None:
        print("hotspot-edit-guard: ERROR: no base resolved (pass --base, or fetch origin/main); "
              "file=" + REGISTRY.as_posix() + "; cause_class=NO_BASE; safe_to_auto_apply=no", file=sys.stderr)
        return 2
    try:
        changed = changes(root, base, a.head)
    except RuntimeError as exc:
        print(f"hotspot-edit-guard: ERROR: {exc}", file=sys.stderr)
        return 2
    try:
        bad = violations(hotspots, changed, lambda path: added_lines(root, base, a.head, path))
    except RuntimeError as exc:
        print(f"hotspot-edit-guard: ERROR: {exc}", file=sys.stderr)
        return 2
    if not bad:
        write_review_items(a.review_items_json, [])
        print(f"hotspot-edit-guard: OK, no registered hotspot edited ({len(hotspots)} registered; "
              f"{len(changed)} path(s) changed since {base})")
        return 0
    serialized = [entry for entry in bad if entry[0].get("mode", "fragment") == "serialized"]
    try:
        notes = serialized_author_notes(root, base, a.head) if serialized else {}
    except RuntimeError as exc:
        print(f"hotspot-edit-guard: ERROR: {exc}", file=sys.stderr)
        return 2
    items = serialized_review_items(serialized, notes)
    write_review_items(a.review_items_json, items)
    print(f"hotspot-edit-guard: {len(bad)} registered hotspot aggregate(s) edited directly "
          f"(against {base}):")
    refused = False
    if os.environ.get("GITHUB_EVENT_NAME") == "merge_group":
        # The items job runs on pull requests only, so a queue entry is judged
        # by each member's receipt under the registry it was admitted with.
        # A group that changes the registry fails closed for the paths the
        # base registry did not cover.
        try:
            conflicts = merge_group_registry_conflicts(root, base, a.head, hotspots)
        except (RuntimeError, ValueError, OSError) as exc:
            print(f"hotspot-edit-guard: ERROR: merge group registry check: {exc}", file=sys.stderr)
            return 2
        for path in conflicts:
            print(f"  file={path}; cause_class=MERGE_GROUP_REGISTRY_CONFLICT; evidence=this merge group "
                  "registers the path and changes it, so no entry's review item covered the edit; "
                  "fix=land the registry change on its own, then re-queue; safe_to_auto_apply=no")
            refused = True
    policy = review_items_policy(root, a.policy_ref)
    enforced = policy == ENFORCED
    for item in items:
        note = f"author_note={item['author_note']}; " if item["author_note"] else ""
        head = (f"  file={item['path']}; review_item={item['id']}; cause_class=SERIALIZED_HOTSPOT_EDIT; "
                f"change={item['change']}; ")
        if policy == UNREADABLE:
            # An unknown policy is not a disabled one, so no commit line clears it.
            print(f"{head}cause_class=POLICY_UNREADABLE; evidence=cannot read the review-item policy "
                  f"from {a.policy_ref}:.shipyard/config.toml; fix=fetch {a.policy_ref} and make "
                  "sure its config parses; safe_to_auto_apply=no")
            refused = True
            continue
        if not enforced:
            # Nothing reads the item yet, so the commit line is what admits the change.
            if item["author_note"]:
                print(f"{head}override=Serialized-Hotspot commit line on this branch; "
                      f"reason={item['author_note']}; accepted")
                continue
            print(f"{head}fix=coordinate the single writer ({item['writer']}) and add the line "
                  f"`Serialized-Hotspot: {item['path']} reason=<why this branch is the writer>` "
                  "to a commit on this branch; safe_to_auto_apply=no")
            refused = True
            continue
        print(f"{head}{note}status=NEEDS REVIEWER ACKNOWLEDGEMENT (not a failure here); "
              f"writer={item['writer']}; the exact-head APPROVE accepts it with the line "
              f"`accept-review-item: {item['id']}`, and the review-verdict status waits "
              "until it does (tools/scripts/review_items.py)")
        if os.environ.get("GITHUB_ACTIONS") == "true":
            print(f"::notice title=Review item::{item['id']} needs the standing reviewer's "
                  "acknowledgement in its exact-head verdict")
    for spot, status in bad:
        if spot.get("mode", "fragment") == "serialized":
            if spot.get("why"):
                print(f"    why: {spot['why']}")
            continue
        if status == "L":
            print(f"  file={spot['path']}; cause_class=HOTSPOT_LITERAL_EDIT; evidence=adds a line matching "
                  f"`{spot['added_line_pattern']}` on this branch; fix=drop that line and record the value "
                  f"under {spot['fragments']} with `{spot['writer']}`; safe_to_auto_apply=no; "
                  "verify=`python3 tools/scripts/hotspot_edit_guard.py`")
            if spot.get("why"):
                print(f"    why: {spot['why']}")
            refused = True
            continue
        verb = "re-added" if status == "A" else "modified"
        print(f"  file={spot['path']}; cause_class=HOTSPOT_AGGREGATE_EDIT; evidence={verb} on this branch; "
              f"fix=drop the edit (`git rm {spot['path']}` or `git checkout {base} -- {spot['path']}`), merge "
              f"origin/main, then write the entry's fragment under {spot['fragments']} with `{spot['writer']}`; "
              "safe_to_auto_apply=no; verify=`python3 tools/scripts/hotspot_edit_guard.py`")
        if spot.get("why"):
            print(f"    why: {spot['why']}")
        refused = True
    return 1 if refused else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
