#!/usr/bin/env python3
"""Decide whether a push only merges main into an already-pushed branch head.

The pre-push diff-coverage build is minutes of compile for a push that adds no
code of its own: merging `origin/main` into a head the remote already holds
changes nothing CI has not already measured for that head, and CI runs the
diff-coverage gate again on the PR. This script answers one question for the
hook: is the push provably that and nothing else?

It reads Git's pushed-ref records on stdin and exits 0 ("merge-only, the local
build may be skipped") only when ALL of these hold for the single branch update:

1. the remote already has a head, and it is a commit this checkout knows;
2. every commit in ``new ^remote ^<base>`` is a merge commit, and following
   first parents from the pushed head reaches the remote head through them;
3. every such merge's other parent is already on ``<base>`` (main);
4. ``git merge-tree --write-tree <first-parent> <second-parent>`` is clean and
   produces exactly the merge commit's own tree, so the merge carries no
   hand edit and no conflict resolution.

Anything else, and every error, exits 1: the caller then runs the full build.
The detection never decides to skip on a doubt.

Usage: prepush_merge_only_push.py [--root DIR] [--base REF] < pushed-ref-records
"""

from __future__ import annotations

import argparse
import subprocess
import sys

ZEROS = frozenset({"0" * 40, "0" * 64})
SKIP_NAMESPACES = ("refs/tags/", "refs/notes/")


class Doubt(Exception):
    """Any condition under which the push must not be treated as merge-only."""


def git(root: str, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", "-C", root, *args], capture_output=True, text=True, encoding="utf-8")


def git_ok(root: str, *args: str) -> str:
    res = git(root, *args)
    if res.returncode != 0:
        raise Doubt(f"git {' '.join(args[:2])} failed")
    return res.stdout


def is_ancestor(root: str, a: str, b: str) -> bool:
    res = git(root, "merge-base", "--is-ancestor", a, b)
    if res.returncode not in (0, 1):
        raise Doubt("merge-base --is-ancestor errored")
    return res.returncode == 0


def single_update(records: str) -> tuple[str, str]:
    """Return (local_sha, remote_sha) of the one source-bearing branch update."""
    found: list[tuple[str, str]] = []
    for line in records.splitlines():
        if not line.strip():
            continue
        fields = line.split()
        if len(fields) != 4:
            raise Doubt("malformed pushed-ref record")
        _lref, lsha, rref, rsha = fields
        if rref.startswith(SKIP_NAMESPACES) or lsha in ZEROS:
            continue
        found.append((lsha, rsha))
    if len(found) != 1:
        raise Doubt("not exactly one source update")
    return found[0]


def merge_only(root: str, base: str, new: str, old: str) -> str:
    """Return a description when `new` only merges main onto `old`, else raise Doubt."""
    if old in ZEROS:
        raise Doubt("new remote branch: no previously pushed head")
    git_ok(root, "rev-parse", "--verify", "--quiet", old + "^{commit}")
    git_ok(root, "rev-parse", "--verify", "--quiet", base + "^{commit}")
    if old == new:
        raise Doubt("nothing new is being pushed")

    parents: dict[str, list[str]] = {}
    for line in git_ok(root, "rev-list", "--parents", new, "^" + old, "^" + base).splitlines():
        shas = line.split()
        if shas:
            parents[shas[0]] = shas[1:]
    if not parents:
        raise Doubt("no new commits relative to remote and main")
    if any(len(ps) < 2 for ps in parents.values()):
        raise Doubt("range contains a non-merge commit")

    cur, merges = new, 0
    while cur != old:
        ps = parents.get(cur)
        if ps is None:
            raise Doubt("first-parent chain leaves the pushed range")
        first, others = ps[0], ps[1:]
        for other in others:
            if not is_ancestor(root, other, base):
                raise Doubt("a merged parent is not on main")
        if len(others) != 1:
            raise Doubt("octopus merge")
        mt = git(root, "merge-tree", "--write-tree", first, others[0])
        if mt.returncode != 0 or not mt.stdout.split():
            raise Doubt("merge is not conflict-free")
        merged_tree = mt.stdout.split()[0]
        own_tree = git_ok(root, "rev-parse", cur + "^{tree}").strip()
        if merged_tree != own_tree:
            raise Doubt("merge commit differs from a clean merge of its parents")
        merges += 1
        cur = first
    if merges != len(parents):
        raise Doubt("commits outside the first-parent merge chain")
    return f"{merges} clean merge(s) of main onto {old[:12]}"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=".")
    ap.add_argument("--base", default="origin/main")
    args = ap.parse_args()
    try:
        new, old = single_update(sys.stdin.read())
        why = merge_only(args.root, args.base, new, old)
    except Doubt as exc:
        print(f"full diff-coverage build required: {exc}", file=sys.stderr)
        return 1
    except Exception as exc:  # fail closed on anything unforeseen
        print(f"full diff-coverage build required: detection error: {exc}", file=sys.stderr)
        return 1
    print(why)
    return 0


if __name__ == "__main__":
    sys.exit(main())
