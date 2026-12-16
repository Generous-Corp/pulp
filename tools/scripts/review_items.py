#!/usr/bin/env python3
"""Review items: the exceptions a guard leaves for the standing reviewer.

This is an inert producer. It lists the changes a guard could one day leave
to the standing reviewer instead of to an author-written exception, each as a
review item with a stable id:

  hotspot:<registered path>    a serialized hotspot changed (or was removed)
  ledger:<ledger path>         the branch changed the hotspot registry

Nothing enforces or reads the list yet. `hotspot_edit_guard.py` still fails a
serialized change unless a `Serialized-Hotspot:` commit line names the path,
and the required `review-verdict` status does not depend on these items. The
`review-items` job of `.github/workflows/review-items.yml` prints the list as
one `review-items` annotation in the format Shipyard's review-items reader
parses (Shipyard's docs/review-verdict-status.md, "Review items"), but Pulp's
`.shipyard/config.toml` does not turn that reader on. Before it may: the
reader must verify the producer's workflow revision and the analysed head,
reject and recompute a receipt computed under a superseded policy, and the
rest of the prerequisites in Generous-Corp/pulp issue 13784 must hold. This
script decides nothing about verdicts and reads no comments.

The list depends only on the head commit and the base revision it is given.
The hotspot registry is read from the base revision (`git show`), never from a
working tree, so a branch that loosens its own registry is measured against
the base's, and the change to the registry is itself the `ledger:` item. A guard's
outright refusal (a fragment-mode hotspot edit) is a hard failure: no verdict
accepts it, and the items job fails. A `Serialized-Hotspot:` commit line is
written by the pull request's author, so it is carried in `--json` output as
`author_note` for the reviewer to read and accepts nothing.

  review_items.py items --base REV --head REV [--root DIR] [--json PATH]
                        [--annotation PATH]
      List the head's review items against `merge-base(base, head)`.
      `--annotation PATH` writes the one workflow command the items job
      prints (`::notice title=review-items::...`).

Exit codes: 0 the list is complete; 1 a guard refuses the head outright; 2
anything could not be read.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import hotspot_edit_guard  # noqa: E402

# The registry the items are measured against, read from the base revision.
# A pull request that changes it carries the item `ledger:<path>`: the change
# decides what the guard measures, so the reviewer must see it.
HOTSPOT_LEDGER = "tools/scripts/hotspot_edit_guard.json"
LEDGERS = (HOTSPOT_LEDGER,)

# Shipyard's id rule: a lowercase kind, a colon, then 1-240 non-space characters.
ITEM_ID = re.compile(r"[a-z]+:\S{1,240}")
ANNOTATION_TITLE = "review-items"


class ReviewItemError(RuntimeError):
    """Something the list needs could not be read."""


def _git(root: Path, *args: str) -> str:
    proc = subprocess.run(["git", "-C", str(root), *args], capture_output=True, text=True,
                          encoding="utf-8")
    if proc.returncode != 0:
        raise ReviewItemError(f"git {' '.join(args)}: {proc.stderr.strip()}")
    return proc.stdout


def ledger_items(root: Path, anchor: str, head: str) -> list[dict[str, Any]]:
    """One review item per guard ledger the range changes, removal included."""
    changed = set(_git(root, "diff", "--name-only", "--no-renames", anchor, head, "--",
                       *LEDGERS).splitlines())
    return [{"id": f"ledger:{path}", "kind": "guard-ledger", "path": path}
            for path in LEDGERS if path in changed]


def collect_items(root: Path, base: str, head: str) -> tuple[list[dict[str, Any]], list[str]]:
    """(review items, hard failures) for `merge-base(base, head)..head`, with
    the hotspot ledger read from `base`."""
    anchor = _git(root, "merge-base", base, head).strip()
    try:
        with tempfile.TemporaryDirectory(prefix="review-items-") as tmp:
            ledger = Path(tmp) / Path(HOTSPOT_LEDGER).name
            ledger.write_text(_git(root, "show", f"{base}:{HOTSPOT_LEDGER}"), encoding="utf-8")
            hotspot_items, refusals = hotspot_edit_guard.review_items_for_range(
                root, base, head, ledger)
    except (OSError, ValueError, RuntimeError) as exc:
        raise ReviewItemError(f"cannot compute review items: {exc}") from exc
    items = hotspot_items + ledger_items(root, anchor, head)
    ids = [item["id"] for item in items]
    bad = [i for i in ids if not ITEM_ID.fullmatch(i)]
    if bad:
        raise ReviewItemError(f"review item ids outside Shipyard's id rule: {bad}")
    if len(set(ids)) != len(ids):
        raise ReviewItemError(f"duplicate review item ids: {sorted(ids)}")
    failures = [f"hotspot edit refused: {spot['path']}" for spot, _ in refusals]
    return items, failures


def _escape(text: str) -> str:
    """A workflow command's message escaping (GitHub's escapeData)."""
    return text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")


def annotation(items: list[dict[str, Any]]) -> str:
    """The `review-items` annotation command, in the format Shipyard's reader
    parses (not read by any Pulp gate yet): one `review-item: <id>` line per
    item and a `review-items-count: <n>` line, and nothing else."""
    lines = [f"review-item: {item['id']}" for item in sorted(items, key=lambda i: i["id"])]
    lines.append(f"review-items-count: {len(items)}")
    return f"::notice title={ANNOTATION_TITLE}::{_escape(chr(10).join(lines))}"


def cmd_items(a: argparse.Namespace) -> int:
    root = Path(a.root).resolve()
    try:
        items, failures = collect_items(root, a.base, a.head)
    except ReviewItemError as exc:
        print(f"review-items: ERROR: {exc}", file=sys.stderr)
        return 2
    if a.json:
        Path(a.json).write_text(json.dumps({"schema": "pulp-review-items/v2", "items": items},
                                           indent=1, sort_keys=True) + "\n", encoding="utf-8")
    for failure in failures:
        print(f"review-items: hard failure, no verdict can accept it: {failure}")
    if failures:
        return 1
    if a.annotation:
        Path(a.annotation).write_text(annotation(items) + "\n", encoding="utf-8")
    if not items:
        print(f"review-items: none for {a.head} against {a.base}")
    # Each acceptance line is printed bare, as the reviewer's verdict carries it.
    for item in items:
        print(f"review-items: {item['kind']}; once items are enforced, the exact-head APPROVE "
              "would carry:")
        print(f"accept-review-item: {item['id']}")
    return 0


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(allow_abbrev=False, description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="command", required=True)
    items = sub.add_parser("items", allow_abbrev=False)
    items.add_argument("--root", default=str(HERE.parents[1]),
                       help="the checkout whose history holds base and head")
    items.add_argument("--base", required=True,
                       help="the trusted base revision; its ledgers are the policy")
    items.add_argument("--head", required=True)
    items.add_argument("--json", default=None)
    items.add_argument("--annotation", default=None,
                       help="write the review-items workflow command to this file")
    a = ap.parse_args(argv[1:])
    try:
        return cmd_items(a)
    except Exception as exc:  # noqa: BLE001 - an unexpected crash is "could not read", never a list
        print(f"review-items: ERROR: unexpected {type(exc).__name__}: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
