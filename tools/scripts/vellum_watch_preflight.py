#!/usr/bin/env python3
"""Local gate: does this range owe a Vellum watch event, and what exactly?

WHAT IT DOES
------------
`vellum_expansion_watch_check.py` guards a cross-repository provenance
boundary. Its authoritative run lives in two REQUIRED GitHub checks
(`Vellum freeze`, `Vellum trusted freeze`), and `vellum-trusted-gate.yml`
executes the checker from a trusted root rather than from the pull request's
own copy, while `.github/CODEOWNERS` lists the events directory, the checker
and the checker's test.

This script runs the same verdict BEFORE the push and, when an event is owed,
prints the exact event JSON that would satisfy it (families, acceptance id and
sha256, suggested covering tests, watch-only/no-authority) — or writes it with
`--write-event`. `tools/scripts/gates.sh` and `.githooks/pre-push` run it with
`--enforce`, so an owed event FAILS locally (demotable in the hook with
`PULP_DISABLE_PREPUSH_GATES=1`, like every other primary gate).

The same required `Vellum freeze` job also runs a second, independent checker,
`vellum_freeze_check.py`: a range that touches a path in a
`framework-authoritative-transferred` slice of `.github/vellum-ownership.json`
(e.g. `core/view/src/pointer_dispatch.cpp` in `retained-ui-kernel`) owes a
durable change event under `.github/vellum-change-events/`. This script runs
that checker too, over the same merge-base range, and when a change event is
owed prints the exact JSON (slices, `pulp-only` disposition, suggested tests,
a rationale placeholder that must be replaced) — or writes it with
`--write-change-event --rationale "..."`. A committed change event whose
rationale is still the placeholder also fails here: the checker accepts any
non-empty rationale, so nothing else would catch it.

WHY ENFORCING LOCALLY IS SAFE
-----------------------------
It used to be advisory, on the argument that a local copy must not hold a
veto over a trusted-root check. A local refusal is not that: it can only stop
a push the required checks would also refuse; it can never ACCEPT anything on
CI's behalf, and the trusted run stays the only authority. Advisory output was
measured not to work — on 2026-10-02 three pull requests (#9143, #9275,
#9283) each went red on both required Vellum checks, each paying a CI round
trip, with this hint printing the warning they scrolled past.

The real risk of a local copy is a FALSE red, so the constraints are:
  * the base is always the MERGE-BASE, never the base ref's tip — comparing a
    stale branch against a moved `origin/main` manufactures `watch events are
    append-only`;
  * "no verdict" (no checker, no acceptance, no git range, any internal
    error) never blocks: only an explicit failing checker verdict does.

Exit codes:
  0   nothing owed, or the range's affected families are already covered
  10  an event is owed and the range does not cover it
  20  no verdict available (no checker, no acceptance, no git range)
  11  a Vellum freeze inventory (cut manifest, ownership projection, tooling
      disposition) is stale; the regenerate command is printed
  12  the change-event check (`vellum_freeze_check.py`) fails the range — most
      often a touched transferred-slice path with no change event
  14  the real receipt-mode checker refuses the range (including inheritance
      after transfer); missing decisions include an export-event skeleton,
      or `--fix` to write it
  15  a `PULP_*_UNIT_HEADERS` list is wrong (a public header under core/runtime,
      canvas, events, platform or simd that is not listed, or a listed one that
      is gone); the exact line to add or remove is printed. CI finds this in the
      `pulp.vellum-closure*` ctests, which need a configured build.
  2   --write-event refused (bad arguments, file exists, nothing owed)
"""

from __future__ import annotations

import argparse
import datetime as dt
import importlib.util
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import types

SKILL = ".agents/skills/pulp-vellum-change-routing/SKILL.md"
CHECKER_REL = "tools/scripts/vellum_expansion_watch_check.py"
EVENT_DIR_REL = ".github/vellum-expansion-watch-events"

NOTHING_OWED = 0
EVENT_OWED = 10
NO_VERDICT = 20
WRITE_REFUSED = 2
INVENTORY_STALE = 11
CHANGE_EVENT_OWED = 12
INVENTORY_UNVERIFIED = 13
EXPORT_OWED = 14
UNIT_HEADERS_WRONG = 15
# A verifier's own exit status for "this interpreter cannot run me" (a missing
# dependency such as PyYAML): not evidence that the committed file is stale.
VERIFIER_MISSING_DEPENDENCY = 3

# Catch2 discovery registers case names as CTest tests. Keep selectors for
# suites whose source filename does not identify a useful discovered name.
TEST_SOURCE_SELECTORS = {
    "test/test_browser_import_cli.cpp": "browser CLI",
}

FREEZE_CHECKER_REL = "tools/scripts/vellum_freeze_check.py"
CHANGE_EVENT_DIR_REL = ".github/vellum-change-events"
OWNERSHIP_MAP_REL = ".github/vellum-ownership.json"
FREEZE_CONTRACT = "docs/contracts/vellum-extraction-freeze.md"
CHANGE_RATIONALE_PLACEHOLDER = (
    "<REPLACE: what changed in the slice, why it is safe, that no API or "
    "authority boundary moves, and why it is Pulp-only>"
)
CHANGE_EVENT_ID_RE = re.compile(r"^[0-9]{8}-[a-z0-9][a-z0-9-]{2,79}$")

# The `Vellum freeze` job's "Verify extraction and tooling inventories" step:
# (label, verify argv, regenerate command). Each verifier compares a committed
# file against a fresh generation and exits non-zero when it is stale.
INVENTORIES = (
    ("Vellum initial cut manifest",
     ["tools/scripts/generate_vellum_cut_manifest.py", "--verify"],
     "python3 tools/scripts/generate_vellum_cut_manifest.py"),
    ("Vellum ownership projection",
     ["tools/scripts/generate_vellum_ownership_projection.py", "--verify"],
     "python3 tools/scripts/generate_vellum_ownership_projection.py"),
    ("Pulp tooling disposition (docs/status/pulp-tooling-disposition.json)",
     ["tools/scripts/pulp_tooling_disposition.py"],
     "python3 tools/scripts/pulp_tooling_disposition.py --write"),
)

ACCEPTANCE_ID = "full-design-import-render-v1-pulp-watch"
RATIONALE_PLACEHOLDER = (
    "<REPLACE: what changed under the affected families, why it is safe, and "
    "that no design-import, Chromium, rendering, or packaging authority moves>"
)
EVENT_ID_RE = re.compile(r"^20[0-9]{6}-[a-z0-9]+(?:-[a-z0-9]+)*$")


def _load_checker(root: pathlib.Path) -> types.ModuleType | None:
    """Import the repo's checker, or return None.

    An external clone, a deleted checker, or a syntax error in someone's
    in-flight edit must all degrade to "no hint", never to a traceback on
    somebody's push.
    """
    path = root / CHECKER_REL
    if not path.is_file():
        return None
    try:
        spec = importlib.util.spec_from_file_location("_pulp_vellum_watch_check", path)
        if spec is None or spec.loader is None:
            return None
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    except Exception:
        return None
    required = ("load_acceptance", "_affected", "_changes", "verify", "EVENT_ROOT")
    if not all(hasattr(module, name) for name in required):
        return None
    return module


def _git(root: pathlib.Path, *args: str) -> str | None:
    try:
        out = subprocess.run(
            ["git", "-C", str(root), *args],
            check=True, capture_output=True, text=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return None
    return out.stdout.strip()


def _resolve_range(root: pathlib.Path, base: str, head: str) -> tuple[str, str] | None:
    """(merge_base_sha, head_sha), both full 40-char.

    The MERGE-BASE, not the base ref's tip: the checker rejects a ref name
    outright, and comparing a stale branch against a moved `origin/main`
    manufactures `watch events are append-only` — a false red on a
    required-gate surface, which is worse than the friction being fixed.
    """
    head_sha = _git(root, "rev-parse", head)
    if not head_sha:
        return None
    merge_base = _git(root, "merge-base", base, head)
    if not merge_base:
        return None
    base_sha = _git(root, "rev-parse", merge_base)
    if not base_sha:
        return None
    return base_sha, head_sha


def _emit(lines: list[str], stream) -> None:
    for line in lines:
        print(line, file=stream)


def _range_events(root: pathlib.Path, head_sha: str, checker,
                  changes: list[tuple[str, str]]) -> tuple[set[str], list[str]]:
    """Families claimed by events ADDED in the range, read from the HEAD COMMIT.

    Read from the commit, not the working tree: the checker measures the
    commit range, so an uncommitted event covers nothing.
    """
    prefix = checker.EVENT_ROOT.as_posix() + "/"
    covered: set[str] = set()
    problems: list[str] = []
    for status, path in changes:
        if not path.startswith(prefix) or status != "A":
            continue
        blob = _git(root, "show", f"{head_sha}:{path}")
        try:
            families = json.loads(blob or "").get("capability_families") or []
        except (ValueError, AttributeError):
            problems.append(f"{path}: not valid JSON")
            continue
        covered.update(f for f in families if isinstance(f, str))
    return covered, problems


def _suggested_tests(changed: set[str], checker_rel: str) -> list[str]:
    """Covering-test commands derived from the test files the range touches."""
    tests: list[str] = []
    for path in sorted(changed):
        name = pathlib.PurePosixPath(path).name
        if path.endswith(".py") and name.startswith("test_"):
            tests.append(f"python3 {path}")
        elif path.endswith((".test.mjs", ".test.js", ".test.ts")):
            tests.append(f"node --test {path}")
        elif path.startswith("test/") and name.startswith("test_") and path.endswith(".cpp"):
            selector = TEST_SOURCE_SELECTORS.get(path)
            if selector is None:
                selector = "pulp-test-" + name[len("test_"):-len(".cpp")].replace("_", "-")
            pattern = f'"{selector}"' if any(char.isspace() for char in selector) else selector
            tests.append(f"ctest --test-dir build -R {pattern}")
    tests.append(
        f"python3 {checker_rel} --base <merge-base origin/main HEAD> --head <HEAD>")
    tests.append("vellum-expansion-watch")
    return tests


def _slug(text: str) -> str:
    text = re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")
    text = re.sub(r"-{2,}", "-", text)
    return text[:60].strip("-") or "change"


def _default_event_id(root: pathlib.Path, today: dt.date) -> str:
    branch = _git(root, "rev-parse", "--abbrev-ref", "HEAD") or "change"
    branch = branch.rsplit("/", 1)[-1]
    slug = _slug(branch)
    if not slug.endswith("-watch"):
        slug = f"{slug}-watch"
    return f"{today.strftime('%Y%m%d')}-{slug}"


def build_event(checker, families: list[str], tests: list[str], *,
                event_id: str, created_at: str, rationale: str) -> dict:
    """The exact event shape `validate_event` accepts, key for key."""
    return {
        "schema_version": 1,
        "kind": "authority-expansion-watch-change",
        "event_id": event_id,
        "created_at": created_at,
        "acceptance_id": ACCEPTANCE_ID,
        "acceptance_sha256": checker.EXPECTED_ACCEPTANCE_SHA256,
        "capability_families": sorted(families),
        "rationale": rationale,
        "tests": tests,
        "disposition": "watch-only-no-authority",
        "authority_effect": "none",
    }


def _render(event: dict) -> str:
    return json.dumps(event, indent=2) + "\n"


class Verdict:
    def __init__(self, code: int, affected=frozenset(), needed=frozenset(),
                 over=frozenset(), errors=(), event=None):
        self.code = code
        self.affected = set(affected)
        self.needed = set(needed)
        self.over = set(over)
        self.errors = list(errors)
        self.event = event


def evaluate(root: pathlib.Path, base: str, head: str, *,
             event_id: str | None = None, rationale: str | None = None,
             now: dt.datetime | None = None) -> Verdict:
    checker = _load_checker(root)
    if checker is None:
        return Verdict(NO_VERDICT)

    resolved = _resolve_range(root, base, head)
    if resolved is None:
        return Verdict(NO_VERDICT)
    base_sha, head_sha = resolved

    try:
        scopes, _raw = checker.load_acceptance(root)
    except Exception:
        return Verdict(NO_VERDICT)
    if scopes is None:
        # The watch is not installed in this checkout; nothing can be owed.
        return Verdict(NOTHING_OWED)

    event_prefix = checker.EVENT_ROOT.as_posix() + "/"
    try:
        changes = checker._changes(root, base_sha, head_sha)
    except Exception:
        return Verdict(NO_VERDICT)
    changed = {path for _status, path in changes if not path.startswith(event_prefix)}

    # The path filter. The large majority of pushes stop here having spent one
    # `git diff` and a glob match, which is what keeps this affordable in a
    # hook advertised as sub-second.
    try:
        affected = checker._affected(scopes, changed)
    except Exception:
        return Verdict(NO_VERDICT)
    has_events = any(p.startswith(event_prefix) for _s, p in changes)
    if not affected and not has_events:
        return Verdict(NOTHING_OWED)

    try:
        report = checker.verify(root, base_sha, head_sha)
    except Exception:
        return Verdict(NO_VERDICT)
    if report.get("status") == "pass":
        return Verdict(NOTHING_OWED, affected=affected)

    covered, problems = _range_events(root, head_sha, checker, changes)
    needed = affected - covered
    over = covered - affected
    errors = list(report.get("errors") or ["(no detail)"]) + problems
    now = now or dt.datetime.now(dt.timezone.utc)
    event = None
    if needed:
        event = build_event(
            checker,
            sorted(needed),
            _suggested_tests(changed, CHECKER_REL),
            event_id=event_id or _default_event_id(root, now.date()),
            created_at=now.strftime("%Y-%m-%dT%H:%M:%SZ"),
            rationale=rationale or RATIONALE_PLACEHOLDER,
        )
    return Verdict(EVENT_OWED, affected=affected, needed=needed, over=over,
                   errors=errors, event=event)


def borrowed_watch_coverage(root: pathlib.Path, base: str, head: str, *,
                            source_head: str | None = None,
                            own_branch: str | None = None) -> list[str]:
    """Remote branches whose commits added every watch event this range adds.

    A branch stacked on another unmerged PR inherits that PR's commits, and
    with them its watch event. The range then reads as covered while the
    branch's own change has no event. When the parent PR lands first, the
    merge queue measures only this branch's change, finds no event, and
    ejects the whole batch. Empty when the range adds an event of its own
    (one no other remote branch carries) or adds none, and on any git error.

    CI measures a synthetic merge of live main and the PR head, which no ref
    contains: ``source_head`` is the PR's own head for the descendant test,
    and ``own_branch`` is its branch name, ignored on every remote.
    """
    checker = _load_checker(root)
    resolved = _resolve_range(root, base, head)
    if checker is None or resolved is None:
        return []
    base_sha, head_sha = resolved
    prefix = checker.EVENT_ROOT.as_posix()
    log = _git(root, "log", "--diff-filter=A", "--format=%H", "--name-only",
               f"{base_sha}..{head_sha}", "--", prefix)
    if not log:
        return []
    adders = {line for line in log.splitlines()
              if len(line) in (40, 64) and all(c in "0123456789abcdef" for c in line)}
    # The branch's own copies never count: its real upstream, and on every
    # remote (GitHub need not be "origin") the same-named branch, main, HEAD
    # and merge-queue refs.
    branch = own_branch or _git(root, "rev-parse", "--abbrev-ref", "HEAD") or ""
    descendant_of = source_head or head_sha
    upstream = _git(root, "rev-parse", "--abbrev-ref", "--symbolic-full-name", "@{u}")
    remotes = (_git(root, "remote") or "").split()
    ignored = {upstream} if upstream else set()
    queue_prefixes = []
    for remote in remotes:
        ignored |= {remote, f"{remote}/main", f"{remote}/HEAD", f"{remote}/{branch}"}
        queue_prefixes.append(f"{remote}/gh-readonly-queue/")
    others: set[str] = set()
    for commit in adders:
        # --no-contains drops refs that already hold this head: a branch
        # stacked on THIS one carries its commits, but this branch is the
        # parent there, not the borrower.
        refs = _git(root, "branch", "-r", "--contains", commit,
                    "--no-contains", descendant_of, "--format=%(refname:short)")
        if refs is None:
            return []
        carriers = {r for r in refs.split()
                    if r not in ignored and not r.startswith(tuple(queue_prefixes))}
        if not carriers:
            return []  # this commit is the branch's own: it has its own event
        others |= carriers
    # A carrier only lends coverage when this branch's own part beyond it (its
    # commits that neither the carrier nor the base holds) affects a watched
    # family and adds no event. That drops a child stacked on an older head of
    # this branch (this branch is the parent, and its later commits are its
    # review fixes) and a stale copy of this branch under another name
    # (takeover/, backup/), as long as what followed them is unwatched.
    try:
        scopes, _raw = checker.load_acceptance(root)
    except Exception:
        return []
    if scopes is None:
        return []
    return sorted(carrier for carrier in others
                  if _own_part_unevented(root, checker, scopes, carrier,
                                         descendant_of, base_sha, prefix + "/"))


def _own_part_unevented(root: pathlib.Path, checker, scopes, carrier: str,
                        head: str, base: str, event_prefix: str) -> bool:
    """Whether ``head``'s commits that neither ``carrier`` nor ``base`` holds
    affect a watched family without adding an event. A commit set, not a
    merge-base diff: a PR that merged main after the carrier forked would
    otherwise count main's own watched changes as its part. Merge commits
    are skipped for the same reason."""
    log = _git(root, "log", "--no-merges", "--format=", "--name-status",
               head, f"^{carrier}", f"^{base}")
    if log is None:
        return False
    changes = [line.split("\t") for line in log.splitlines() if "\t" in line]
    # A rename or copy line is "R100\told\tnew": the new path is the last field.
    if any(fields[0] == "A" and fields[-1].startswith(event_prefix) for fields in changes):
        return False
    changed = {path for fields in changes for path in fields[1:]
               if not path.startswith(event_prefix)}
    try:
        return bool(checker._affected(scopes, changed))
    except Exception:
        return False


def run(root: pathlib.Path, base: str, head: str, stream, *,
        enforce: bool = False) -> int:
    verdict = evaluate(root, base, head)
    if verdict.code == NOTHING_OWED and verdict.affected:
        _emit([
            "  vellum-watch: this range affects "
            f"{', '.join(sorted(verdict.affected))} and its watch events cover it.",
        ], stream)
        borrowed = borrowed_watch_coverage(root, base, head)
        if borrowed:
            _emit([
                "  ⚠︎ vellum-watch (ADVISORY — this does not block your push): every",
                "     watch event covering this range was added by a commit another",
                f"     branch also carries: {', '.join(borrowed)}.",
                "     This branch is stacked on unmerged work, and its own change has no",
                "     event. It can carry one now, added in its own commit: one family",
                "     claimed by two events passes when their paths are disjoint. Or,",
                "     once that PR merges, merge main into this branch and write it:",
                "",
                "       python3 tools/scripts/vellum_watch_preflight.py --write-event \\",
                '         --rationale "<what changed, why no authority moves>"',
                "",
                "     Until then, do not enqueue this branch: if the parent lands in the",
                "     same batch or first, the merge queue measures only this branch's",
                "     change, finds no event, and ejects the whole batch.",
            ], stream)
    if verdict.code != EVENT_OWED:
        return verdict.code

    label = ("✗ vellum-watch (BLOCKING — the required `Vellum freeze` and "
             "`Vellum trusted freeze` checks will fail the same way)"
             if enforce else "⚠︎ vellum-watch (ADVISORY — this does not block your push)")
    affected = sorted(verdict.affected)
    lines = [
        f"  {label}:",
        f"     this range touches capability famil{'y' if len(affected) == 1 else 'ies'} "
        f"{', '.join(affected) or '(none)'}.",
        f"     checker says: {verdict.errors[0]}",
    ]
    for extra in verdict.errors[1:]:
        lines.append(f"                   {extra}")
    if verdict.over:
        lines += [
            "",
            "     Events in this range claim families the range does NOT touch: "
            f"{', '.join(sorted(verdict.over))}.",
            "     Coverage must be EXACT — drop those families from the event.",
        ]
    if verdict.event is not None:
        lines += [
            "",
            "     Add this file (or run the --write-event command below), replace the",
            "     rationale, and COMMIT it:",
            "",
            f"     {EVENT_DIR_REL}/{verdict.event['event_id']}.json",
            "",
        ]
        lines += ["       " + ln for ln in _render(verdict.event).splitlines()]
        lines += [
            "",
            "     Or write it in one step:",
            "",
            "       python3 tools/scripts/vellum_watch_preflight.py --write-event \\",
            '         --rationale "<what changed, why no authority moves>"',
        ]
    lines += [
        "",
        "     The trigger is changed PATHS, not intent — a one-line edit under a",
        "     watched tree qualifies. Reproduce the CI verdict exactly:",
        "",
        f"       python3 {CHECKER_REL} --repo . \\",
        '         --base "$(git rev-parse "$(git merge-base origin/main HEAD)")" \\',
        '         --head "$(git rev-parse HEAD)"',
        "",
        "     COMMIT the event file before re-running. The checker measures the",
        "     COMMIT RANGE, never the working tree, so an event you have written",
        "     but not committed scores covered=[] identically to having written",
        "     none — which reads as a malformed file and sends you to debug a",
        "     correct one.",
        "",
        f"     Authoring rules (families, schema, append-only): {SKILL}",
    ]
    _emit(lines, stream)
    return EVENT_OWED


def check_inventories(root: pathlib.Path, stream, *,
                      python: str = sys.executable) -> int:
    """Run the freeze job's inventory verifiers; print how to fix a stale one.

    A verifier that is absent (an older checkout) is skipped, never failed.
    """
    stale: list[tuple[str, str, str]] = []
    unverified: list[tuple[str, str]] = []
    for label, argv, regenerate in INVENTORIES:
        if not (root / argv[0]).is_file():
            continue
        try:
            done = subprocess.run([python, *argv], cwd=root, capture_output=True,
                                  text=True, timeout=120)
        except (OSError, subprocess.SubprocessError):
            continue
        if done.returncode != 0:
            detail = (done.stderr or done.stdout).strip().splitlines()
            last = detail[-1] if detail else f"exit {done.returncode}"
            if done.returncode == VERIFIER_MISSING_DEPENDENCY:
                unverified.append((label, last))
            else:
                stale.append((label, last, regenerate))
    if not stale and not unverified:
        return NOTHING_OWED
    lines = ["  ✗ vellum-inventory (the required `Vellum freeze` check runs the same "
             "verifiers in \"Verify extraction and tooling inventories\"):"]
    for label, detail, regenerate in stale:
        lines += [f"     {label} is stale: {detail}",
                  f"       regenerate: {regenerate}"]
    if stale:
        lines += ["     Commit the regenerated file(s). The verifiers read the working",
                  "     tree, so an uncommitted edit can also trip this locally."]
    for label, detail in unverified:
        lines += [f"     {label} could not be verified: the verifier itself could not run,",
                  "     so nothing is known to be wrong with the file.",
                  f"       {detail}"]
    _emit(lines, stream)
    return INVENTORY_STALE if stale else INVENTORY_UNVERIFIED


# ── the change-event (freeze) check ─────────────────────────────────────────


def _load_receipt_checker() -> types.ModuleType | None:
    """Import the receipt checker shipped beside this script, or return None.

    Its rules travel with this preflight, so an event written here is judged
    by the same version of them, whatever repository it is written into.
    """
    path = pathlib.Path(__file__).resolve().with_name("vellum_receipt_drift.py")
    if not path.is_file():
        return None
    name = "_pulp_vellum_receipt_drift"
    try:
        spec = importlib.util.spec_from_file_location(name, path)
        if spec is None or spec.loader is None:
            return None
        module = importlib.util.module_from_spec(spec)
        # dataclasses resolves string annotations through sys.modules.
        sys.modules[name] = module
        spec.loader.exec_module(module)
    except Exception:
        sys.modules.pop(name, None)
        return None
    return module if hasattr(module, "export_claim_problem") else None


def _load_freeze_checker(root: pathlib.Path) -> types.ModuleType | None:
    """Import the repo's freeze checker, or return None (never raise)."""
    path = root / FREEZE_CHECKER_REL
    if not path.is_file():
        return None
    name = "_pulp_vellum_freeze_check"
    try:
        spec = importlib.util.spec_from_file_location(name, path)
        if spec is None or spec.loader is None:
            return None
        module = importlib.util.module_from_spec(spec)
        # dataclasses resolves string annotations through sys.modules.
        sys.modules[name] = module
        spec.loader.exec_module(module)
    except Exception:
        sys.modules.pop(name, None)
        return None
    required = ("changed_entries", "affected_slices", "_json_at",
                "_upgrade_prepared_v1", "MAP_PATH", "EVENT_PREFIX")
    if not all(hasattr(module, attr) for attr in required):
        return None
    return module


def _added_change_events(root: pathlib.Path, head_sha: str,
                         paths: list[str]) -> list[tuple[str, dict]]:
    """Change events ADDED in the range, read from the HEAD COMMIT."""
    events: list[tuple[str, dict]] = []
    for path in sorted(paths):
        blob = _git(root, "show", f"{head_sha}:{path}")
        try:
            event = json.loads(blob or "")
        except ValueError:
            continue
        if isinstance(event, dict):
            events.append((path, event))
    return events


def _default_change_event_id(root: pathlib.Path, today: dt.date) -> str:
    branch = _git(root, "rev-parse", "--abbrev-ref", "HEAD") or "change"
    slug = _slug(branch.rsplit("/", 1)[-1])
    if len(slug) < 4:
        slug = f"{slug}-change"
    return f"{today.strftime('%Y%m%d')}-{slug}"


def build_change_event(slices: list[str], tests: list[str], *, event_id: str,
                       created_at: str, rationale: str) -> dict:
    """The exact `kind: change` shape `vellum_freeze_check.validate_event`
    accepts for the `pulp-only` disposition, key for key. `slices` and `tests`
    must be sorted and unique, or the checker rejects the file."""
    return {
        "schema_version": 1,
        "event_id": event_id,
        "kind": "change",
        "created_at": created_at,
        "slices": sorted(set(slices)),
        "rationale": rationale,
        "tests": sorted(set(tests)),
        "disposition": "pulp-only",
    }


def _change_event_tests(changed: set[str]) -> list[str]:
    tests = [t for t in _suggested_tests(changed, FREEZE_CHECKER_REL)
             if not t.startswith(f"python3 {FREEZE_CHECKER_REL}")
             and t != "vellum-expansion-watch"]
    return sorted(set(tests + ["Vellum freeze", "Vellum trusted freeze"]))


class FreezeVerdict:
    def __init__(self, code: int, message: str = "", missing=None,
                 placeholders=(), event=None):
        self.code = code
        self.message = message
        self.missing = dict(missing or {})  # slice -> touched paths
        self.placeholders = list(placeholders)
        self.event = event


def evaluate_freeze(root: pathlib.Path, base: str, head: str, *,
                    event_id: str | None = None, rationale: str | None = None,
                    now: dt.datetime | None = None,
                    python: str = sys.executable) -> FreezeVerdict:
    """Run `vellum_freeze_check.py` over merge-base..head, as `Vellum freeze` does.

    Only the checker's own refusal (exit 1 with a `vellum-freeze:` message)
    is a verdict; an absent checker, an unresolvable range, a crash, or a
    checkout without the ownership map is "no verdict" and never blocks.
    """
    if not (root / FREEZE_CHECKER_REL).is_file():
        return FreezeVerdict(NO_VERDICT)
    resolved = _resolve_range(root, base, head)
    if resolved is None:
        return FreezeVerdict(NO_VERDICT)
    base_sha, head_sha = resolved
    if _git(root, "cat-file", "-e", f"{head_sha}:{OWNERSHIP_MAP_REL}") is None:
        return FreezeVerdict(NOTHING_OWED)

    try:
        done = subprocess.run(
            [python, FREEZE_CHECKER_REL, "--repo", str(root),
             "--base", base_sha, "--head", head_sha,
             "--output", os.devnull],
            cwd=root, capture_output=True, text=True, timeout=120,
        )
    except (OSError, subprocess.SubprocessError):
        return FreezeVerdict(NO_VERDICT)
    message = (done.stderr or "").strip()
    refused = done.returncode == 1 and message.startswith("vellum-freeze:")
    if done.returncode != 0 and not refused:
        return FreezeVerdict(NO_VERDICT)

    checker = _load_freeze_checker(root)
    missing: dict[str, list[str]] = {}
    placeholders: list[str] = []
    changed: set[str] = set()
    if checker is not None:
        try:
            entries = checker.changed_entries(base_sha, head_sha, root)
            prefix = checker.EVENT_PREFIX
            paths = sorted({p for e in entries for p in e.paths})
            changed = {p for p in paths if not p.startswith(prefix)}
            maps = [checker._json_at(root, rev, checker.MAP_PATH)
                    for rev in (base_sha, head_sha)]
            maps = [checker._upgrade_prepared_v1(m) for m in maps if m is not None]
            affected = checker.affected_slices(maps, paths)
            added = [e.new_path for e in entries
                     if e.status == "A" and e.new_path
                     and e.new_path.startswith(prefix)]
            covered: set[str] = set()
            for path, event in _added_change_events(root, head_sha, added):
                if event.get("kind") != "change":
                    continue
                covered.update(s for s in event.get("slices") or []
                               if isinstance(s, str))
                text = event.get("rationale")
                if isinstance(text, str) and text.lstrip().startswith("<REPLACE"):
                    placeholders.append(path)
            missing = {k: v for k, v in affected.items() if k not in covered}
        except Exception:
            missing, placeholders = {}, []

    if not refused and not placeholders:
        return FreezeVerdict(NOTHING_OWED)
    event = None
    if refused and missing:
        now = now or dt.datetime.now(dt.timezone.utc)
        event = build_change_event(
            sorted(missing), _change_event_tests(changed),
            event_id=event_id or _default_change_event_id(root, now.date()),
            created_at=now.strftime("%Y-%m-%dT%H:%M:%SZ"),
            rationale=rationale or CHANGE_RATIONALE_PLACEHOLDER,
        )
    return FreezeVerdict(CHANGE_EVENT_OWED, message=message, missing=missing,
                         placeholders=placeholders, event=event)


def run_freeze(root: pathlib.Path, base: str, head: str, stream, *,
               enforce: bool = False) -> int:
    verdict = evaluate_freeze(root, base, head)
    if verdict.code != CHANGE_EVENT_OWED:
        return verdict.code
    label = ("✗ vellum-freeze (BLOCKING — the required `Vellum freeze` and "
             "`Vellum trusted freeze` checks will fail the same way)"
             if enforce else "⚠︎ vellum-freeze (ADVISORY — this does not block your push)")
    lines = [f"  {label}:"]
    if verdict.message:
        lines += [("     " + ln) if ln.strip() else ""
                  for ln in verdict.message.splitlines()]
    for path in verdict.placeholders:
        lines += [
            "",
            f"     {path} still carries the placeholder rationale. The checker",
            "     accepts any non-empty text, so replace it with what changed, why it",
            "     is safe, and why it is Pulp-only — then commit.",
        ]
    if verdict.event is not None:
        lines += [
            "",
            "     Add this file (or run the --write-change-event command below), replace",
            "     the rationale, check the suggested tests, and COMMIT it:",
            "",
            f"     {CHANGE_EVENT_DIR_REL}/{verdict.event['event_id']}.json",
            "",
        ]
        lines += ["       " + ln for ln in _render(verdict.event).splitlines()]
        lines += [
            "",
            "     Or write it in one step:",
            "",
            "       python3 tools/scripts/vellum_watch_preflight.py --write-change-event \\",
            '         --rationale "<what changed, why it is safe, why Pulp-only>"',
            "",
            "     `pulp-only` is the default disposition; a `framework-backport` needs a",
            "     40-character `framework_commit`, and an `emergency-exception` needs",
            f"     owner/expiry/follow_up — see {FREEZE_CONTRACT}.",
        ]
    lines += [
        "",
        "     Reproduce the CI verdict exactly:",
        "",
        f"       python3 {FREEZE_CHECKER_REL} \\",
        '         --base "$(git rev-parse "$(git merge-base origin/main HEAD)")" \\',
        '         --head "$(git rev-parse HEAD)" --output /dev/null',
        "",
        "     The checker reads the COMMIT RANGE, never the working tree: an event",
        "     written but not committed covers nothing.",
    ]
    _emit(lines, stream)
    return CHANGE_EVENT_OWED


def write_change_event(root: pathlib.Path, base: str, head: str, stream, *,
                       rationale: str | None, event_id: str | None) -> int:
    if not rationale or len(rationale.strip()) < 24 or rationale.lstrip().startswith("<"):
        print("vellum-freeze: --write-change-event needs a real --rationale (24+ "
              "characters) saying what changed, why it is safe, and why it is "
              "Pulp-only.", file=stream)
        return WRITE_REFUSED
    if event_id is not None and not CHANGE_EVENT_ID_RE.fullmatch(event_id):
        print(f"vellum-freeze: --event-id {event_id!r} must look like "
              "YYYYMMDD-lower-case-words", file=stream)
        return WRITE_REFUSED
    verdict = evaluate_freeze(root, base, head, event_id=event_id,
                              rationale=rationale.strip())
    if verdict.code != CHANGE_EVENT_OWED or verdict.event is None:
        detail = ""
        if verdict.code == CHANGE_EVENT_OWED:
            first = verdict.message.splitlines()[0] if verdict.message else ""
            detail = f" that a new change event can fix: {first}"
        print(f"vellum-freeze: no change event is owed by this range{detail}",
              file=stream)
        return WRITE_REFUSED if verdict.code == CHANGE_EVENT_OWED else verdict.code
    target = root / CHANGE_EVENT_DIR_REL / f"{verdict.event['event_id']}.json"
    if target.exists():
        print(f"vellum-freeze: {target.relative_to(root)} already exists; "
              "pass --event-id to choose another name", file=stream)
        return WRITE_REFUSED
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(_render(verdict.event), encoding="utf-8")
    rel = target.relative_to(root).as_posix()
    _emit([
        f"vellum-freeze: wrote {rel}",
        f"  slices: {', '.join(verdict.event['slices'])}",
        "  Review the suggested tests, then commit it:",
        f"    git add -- {rel} && git commit -m 'ci: record a Vellum change event'",
    ], stream)
    return NOTHING_OWED


def write_event(root: pathlib.Path, base: str, head: str, stream, *,
                rationale: str | None, event_id: str | None) -> int:
    if not rationale or len(rationale.strip()) < 24 or rationale.lstrip().startswith("<"):
        print("vellum-watch: --write-event needs a real --rationale (24+ characters) "
              "saying what changed and that no authority moves.", file=stream)
        return WRITE_REFUSED
    if event_id is not None and not EVENT_ID_RE.fullmatch(event_id):
        print(f"vellum-watch: --event-id {event_id!r} must look like "
              "YYYYMMDD-lower-case-words", file=stream)
        return WRITE_REFUSED
    verdict = evaluate(root, base, head, event_id=event_id, rationale=rationale.strip())
    if verdict.code != EVENT_OWED or verdict.event is None:
        print("vellum-watch: no event is owed by this range"
              + ("" if verdict.code != EVENT_OWED else
                 f" that a new event can fix: {verdict.errors[0]}"),
              file=stream)
        return WRITE_REFUSED if verdict.code == EVENT_OWED else verdict.code
    checker = _load_checker(root)
    target = root / checker.EVENT_ROOT / f"{verdict.event['event_id']}.json"
    if target.exists():
        print(f"vellum-watch: {target.relative_to(root)} already exists; "
              "pass --event-id to choose another name", file=stream)
        return WRITE_REFUSED
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(_render(verdict.event), encoding="utf-8")
    rel = target.relative_to(root).as_posix()
    _emit([
        f"vellum-watch: wrote {rel}",
        f"  families: {', '.join(verdict.event['capability_families'])}",
        "  Review the suggested tests, then commit it:",
        f"    git add -- {rel} && git commit -m 'ci: record a Vellum watch event'",
    ], stream)
    return NOTHING_OWED


# ── export events and unit header lists ───────────────────────────────────

EXPORT_EVENT_DIR_REL = ".github/vellum-export-events"
EXPORT_PIN_REL = ".github/vellum-export-receipt/pin.json"
HEADER_EXTS = {".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp"}
# Directories that hold exactly one Vellum unit, so every header under
# include/ must be in that unit's list (vellum_closure.unit_public_headers).
SINGLE_UNIT_DIRS = ("core/runtime", "core/canvas", "core/events", "core/platform",
                    "core/simd")
DESIGN_UNITS_CMAKE = "core/view/cmake/PulpDesignUnits.cmake"
_HEADER_SET_RE = re.compile(r"set\(\s*(PULP_[A-Z0-9_]*HEADERS)\s+(.*?)\)", re.DOTALL)
EXPORT_DECISION_PLACEHOLDER = ("<DECIDE: true if the next Vellum re-export should carry "
                               "this change, false if not>")


def parse_header_lists(cmake_text: str) -> dict[str, list[str]]:
    """`set(PULP_..._HEADERS a b c)` blocks, comments and variable refs dropped."""
    lists: dict[str, list[str]] = {}
    for name, body in _HEADER_SET_RE.findall(cmake_text):
        entries: list[str] = []
        for line in body.splitlines():
            entries += [t for t in line.split("#", 1)[0].split()
                        if "${" not in t and not t.startswith("$<")]
        lists.setdefault(name, []).extend(entries)
    return lists


def check_unit_headers(root: pathlib.Path) -> list[str]:
    """Problems with the unit header lists, each naming the line to fix.

    Mirrors `vellum_closure.unit_public_headers` without a configured build:
    for a single-unit directory every header under `include/` must be listed
    and every listed header must exist. The design units share core/view with
    other targets, so there only "every listed header exists" is checkable.
    """
    problems: list[str] = []
    for rel_dir in SINGLE_UNIT_DIRS:
        cmake = root / rel_dir / "CMakeLists.txt"
        if not cmake.is_file():
            continue
        unit_lists = {n: v for n, v in parse_header_lists(
            cmake.read_text(encoding="utf-8")).items() if n.endswith("UNIT_HEADERS")}
        if not unit_lists:
            continue
        listed = {h for v in unit_lists.values() for h in v}
        list_name = sorted(unit_lists)[0]
        include_root = root / rel_dir / "include"
        present = ({p.relative_to(root / rel_dir).as_posix()
                    for p in include_root.rglob("*")
                    if p.is_file() and p.suffix.lower() in HEADER_EXTS}
                   if include_root.is_dir() else set())
        for header in sorted(present - listed):
            before = sorted(h for h in unit_lists[list_name] if h < header)
            where = f"after `{before[-1]}`" if before else "at the top of the list"
            problems.append(
                f"{rel_dir}/CMakeLists.txt: public header {rel_dir}/{header} is not in "
                f"{list_name}.\n      Add this line {where}:\n          {header}")
        for header in sorted(listed - present):
            problems.append(
                f"{rel_dir}/CMakeLists.txt: {list_name} lists {header}, which does not "
                f"exist under {rel_dir}/.\n      Remove or rename that line.")
    design = root / DESIGN_UNITS_CMAKE
    if design.is_file():
        lists = parse_header_lists(design.read_text(encoding="utf-8"))
        for name, headers in sorted(lists.items()):
            for header in headers:
                if (pathlib.PurePosixPath(header).suffix.lower() in HEADER_EXTS
                        and not (root / "core/view" / header).is_file()):
                    problems.append(
                        f"{DESIGN_UNITS_CMAKE}: {name} lists {header}, which does not "
                        f"exist under core/view/.\n      Remove or rename that line.")
    return problems


def export_verdict(root: pathlib.Path, base: str, head: str,
                   python: str = sys.executable):
    """(completed process, report dict) from the real receipt-mode checker."""
    if not (root / FREEZE_CHECKER_REL).is_file():
        return None, None
    resolved = _resolve_range(root, base, head)
    if resolved is None:
        return None, None
    base_sha, head_sha = resolved
    fd, out_name = tempfile.mkstemp(suffix=".json")
    os.close(fd)
    try:
        try:
            done = subprocess.run(
                [python, FREEZE_CHECKER_REL, "--repo", str(root), "--receipt-mode",
                 "--base", base_sha, "--head", head_sha, "--output", out_name],
                cwd=root, capture_output=True, text=True, encoding="utf-8",
                timeout=120)
        except (OSError, subprocess.SubprocessError):
            return None, None
        try:
            report = json.loads(pathlib.Path(out_name).read_text(encoding="utf-8") or "{}")
        except ValueError:
            report = {}
    finally:
        pathlib.Path(out_name).unlink(missing_ok=True)
    return done, report


# Mirrors vellum_receipt_drift.VELLUM_REF_RE; a selftest keeps the two equal.
VELLUM_REF_PATTERN = r"^Generous-Corp/vellum(?:#([1-9][0-9]{0,6})|@((?:[0-9a-f]{64}|[0-9a-f]{40})))$"


def build_export_event(report: dict, *, event_id: str, created_at: str, inherits,
                       rationale: str, export_id: str | None = None,
                       claim: dict | None = None, covers: list[str] | None = None) -> dict:
    event = {
        "schema_version": 1,
        "event_id": event_id,
        "kind": "exported-path-change",
        "created_at": created_at,
        "receipt_export_id": export_id or report["export_id"],
        "paths": sorted(report["missing"]),
        "vellum_inherits": inherits,
        "rationale": rationale,
    }
    event.update(claim or {})
    if covers:
        event["covers_commits"] = sorted(covers)
    return event


def _existing_commits(root: pathlib.Path, base: str, head: str, paths: list[str],
                      drift: types.ModuleType | None = None) -> list[str]:
    """The non-merge commits already on the branch that touch ``paths``.

    A new event is the first look at them, so it lists them; receipt mode
    refuses a later commit to the same paths until someone looks again. The
    commits come from the receipt checker's own enumeration, which no history
    simplification can thin.
    """
    resolved = _resolve_range(root, base, head)
    drift = drift or _load_receipt_checker()
    if resolved is None or not paths or drift is None:
        return []
    wanted = set(paths)
    return sorted(sha for sha, changed in drift.range_commit_changes(root, *resolved)
                  if wanted & set(changed))


def pinned_export_id(root: pathlib.Path, ref: str) -> str | None:
    """The receipt id pinned at ``ref``'s tip, the one CI judges a new event by.

    The freeze lanes read the pin at live main, so an event written on a branch
    that forked before a re-pin must still name main's current receipt.
    """
    raw = _git(root, "show", f"{ref}:{EXPORT_PIN_REL}")
    try:
        value = json.loads(raw) if raw else None
    except ValueError:
        return None
    export_id = value.get("export_id") if isinstance(value, dict) else None
    return export_id if isinstance(export_id, str) and export_id else None


def _default_export_event_id(root: pathlib.Path, today: dt.date) -> str:
    branch = (_git(root, "rev-parse", "--abbrev-ref", "HEAD") or "change").rsplit("/", 1)[-1]
    return f"{today.strftime('%Y%m%d')}-{_slug(branch)}"


def run_unit_and_export(root: pathlib.Path, base: str, head: str, stream, *,
                        fix: bool = False, inherits: str | None = None,
                        rationale: str | None = None, event_id: str | None = None,
                        vellum_ref: str | None = None, needs_reason: str | None = None,
                        now: dt.datetime | None = None) -> int:
    """Print what is wrong; return the highest-ranked exit code (0 if clean)."""
    now = now or dt.datetime.now(dt.timezone.utc)
    code = NOTHING_OWED

    problems = check_unit_headers(root)
    if problems:
        code = UNIT_HEADERS_WRONG
        _emit(["  ✗ vellum unit header lists (BLOCKING — the `pulp.vellum-closure*` "
               "ctests fail the same way in CI):"]
              + ["     " + problem for problem in problems] + [""], stream)

    done, report = export_verdict(root, base, head)
    missing = (report or {}).get("missing") or []
    if done is None or (done.returncode == 0 and not missing):
        return code
    if not missing:
        if report.get("status") == "fail":
            # A rejected committed input is reported by name; the checker
            # writes it rather than leaving the report empty.
            rejected = report.get("rejected")
            message = (f"rejected input: {rejected}" if rejected else
                       (done.stderr or "").strip() or "Receipt-mode checker reported status: fail.")
            _emit(["  ✗ vellum export receipt (BLOCKING):",
                   "     " + message.replace("\n", "\n     ")], stream)
            return EXPORT_OWED
        return code

    created_at = now.strftime("%Y-%m-%dT%H:%M:%SZ")
    export_id = pinned_export_id(root, base)
    if fix:
        if inherits not in ("true", "false") or not rationale \
                or len(rationale.strip()) < 24 or rationale.lstrip().startswith("<"):
            print("vellum-export: --fix-export-event needs --inherits true|false and a "
                  "real --rationale (24+ characters) saying what changed and why Vellum "
                  "does or does not take it.", file=stream)
            return WRITE_REFUSED
        # The receipt checker beside this script holds the claim rule and the
        # commit enumeration, so a written event is one the gate accepts.
        drift = _load_receipt_checker()
        if drift is None:
            print("vellum-export: cannot load vellum_receipt_drift.py beside this script; "
                  "nothing written.", file=stream)
            return WRITE_REFUSED
        claim: dict = {}
        if vellum_ref is not None and needs_reason is not None:
            print("vellum-export: pass one of --vellum-ref and --vellum-needs-none, not both.",
                  file=stream)
            return WRITE_REFUSED
        if vellum_ref is not None:
            claim = {"vellum_needs_basis": "vellum_ref", "vellum_ref": vellum_ref}
        elif needs_reason is not None:
            claim = {"vellum_needs_basis": "not_applicable",
                     "vellum_needs_reason": needs_reason.strip()}
        if claim and inherits != "false":
            print("vellum-export: --vellum-ref and --vellum-needs-none state where Vellum stands "
                  "on a Pulp-only (--inherits false) decision.", file=stream)
            return WRITE_REFUSED
        # While the framework transfer is in effect a Pulp-only decision must
        # say where Vellum stands; before it, a plain false is accepted.
        if inherits == "false" and not claim and report.get("transfer") is not None:
            print("vellum-export: after the framework transfer a Pulp-only decision must say "
                  "where Vellum stands: pass --vellum-ref Generous-Corp/vellum#<issue> (or "
                  "@<40-hex commit>) or --vellum-needs-none \"<why Vellum needs nothing>\".",
                  file=stream)
            return WRITE_REFUSED
        problem = drift.export_claim_problem(claim)
        if problem:
            print(f"vellum-export: {problem}", file=stream)
            return WRITE_REFUSED
        eid = event_id or _default_export_event_id(root, now.date())
        if not CHANGE_EVENT_ID_RE.fullmatch(eid):
            print(f"vellum-export: --event-id {eid!r} must look like YYYYMMDD-short-slug.",
                  file=stream)
            return WRITE_REFUSED
        path = root / EXPORT_EVENT_DIR_REL / f"{eid}.json"
        if path.exists():
            print(f"vellum-export: {path} already exists; pick another --event-id.",
                  file=stream)
            return WRITE_REFUSED
        event = build_export_event(report, event_id=eid, created_at=created_at,
                                   inherits=(inherits == "true"), rationale=rationale.strip(),
                                   export_id=export_id, claim=claim,
                                   covers=_existing_commits(root, base, head,
                                                            sorted(report["missing"]), drift))
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(event, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {path.relative_to(root)} (commit it: the checker reads the "
              "commit range, not the working tree)", file=stream)
        return code

    event = build_export_event(
        report, event_id=_default_export_event_id(root, now.date()),
        created_at=created_at, inherits=EXPORT_DECISION_PLACEHOLDER,
        rationale="<what changed, and why Vellum does or does not take it>",
        export_id=export_id)
    lines = ["  ✗ vellum export receipt (BLOCKING — the required `Vellum freeze` checks "
             "fail the same way):",
             "     These exported paths owe an explicit `vellum_inherits` decision:"]
    lines += [f"       - {p} ({why})" for p, why in sorted((report.get("owed") or {}).items())]
    lines += ["", f"     Add {EXPORT_EVENT_DIR_REL}/{event['event_id']}.json:", ""]
    lines += ["       " + ln for ln in json.dumps(event, indent=2).splitlines()]
    lines += ["", "     Or write it in one step:", "",
              "       python3 tools/scripts/vellum_watch_preflight.py --fix-export-event \\",
              "         --inherits true|false --rationale \"<what changed, and why Vellum "
              "does or does not take it>\" \\",
              "         [--vellum-ref Generous-Corp/vellum#<issue> | "
              "--vellum-needs-none \"<why Vellum needs nothing>\"]", "",
              "     After the framework transfer, false needs a vellum_needs_basis: "
              "--vellum-ref (the Vellum issue or commit) writes \"vellum_ref\", and "
              "--vellum-needs-none writes \"not_applicable\" with your reason.", "",
              "     Commit it: the checker reads the commit range, not the working tree."]
    _emit(lines, stream)
    return EXPORT_OWED


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--repo", type=pathlib.Path, default=pathlib.Path.cwd())
    parser.add_argument("--base", default="origin/main")
    parser.add_argument("--head", default="HEAD")
    parser.add_argument(
        "--enforce", action="store_true",
        help="label an owed event as BLOCKING (the caller fails on exit 10/11/12)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--write-event", action="store_true",
        help="write the owed watch event file into the working tree")
    mode.add_argument(
        "--write-change-event", action="store_true",
        help="write the owed Vellum change event (disposition pulp-only) into "
             f"{CHANGE_EVENT_DIR_REL}/")
    parser.add_argument(
        "--inventories", action="store_true",
        help="also verify the freeze job's cut manifest, ownership projection "
             "and tooling disposition (exit 11 when one is stale)")
    mode.add_argument(
        "--fix-export-event", action="store_true",
        help="write the owed export event into "
             f"{EXPORT_EVENT_DIR_REL}/ (needs --inherits and --rationale)")
    parser.add_argument("--inherits", choices=("true", "false"),
                        help="the vellum_inherits decision for --fix-export-event")
    parser.add_argument("--vellum-ref",
                        help="for --fix-export-event --inherits false: writes vellum_needs_basis "
                             "\"vellum_ref\" with the Vellum issue (Generous-Corp/vellum#<n>) "
                             "or commit (Generous-Corp/vellum@<sha>)")
    parser.add_argument("--vellum-needs-none", metavar="REASON",
                        help="for --fix-export-event --inherits false: writes vellum_needs_basis "
                             "\"not_applicable\" with this reason for the reviewer")
    parser.add_argument("--rationale",
                        help="rationale text for --write-event / --write-change-event / "
                             "--fix-export-event")
    parser.add_argument("--event-id", help="event id for --write-event "
                        "(default: <today>-<branch>-watch) or --write-change-event "
                        "(default: <today>-<branch>)")
    args = parser.parse_args(argv)
    root = args.repo.resolve()
    if args.write_event:
        return write_event(root, args.base, args.head, sys.stdout,
                           rationale=args.rationale, event_id=args.event_id)
    if args.fix_export_event:
        try:
            return run_unit_and_export(root, args.base, args.head, sys.stdout, fix=True,
                                       inherits=args.inherits, rationale=args.rationale,
                                       event_id=args.event_id, vellum_ref=args.vellum_ref,
                                       needs_reason=args.vellum_needs_none)
        except Exception:
            return NO_VERDICT
    if args.write_change_event:
        return write_change_event(root, args.base, args.head, sys.stdout,
                                  rationale=args.rationale, event_id=args.event_id)
    try:
        code = run(root, args.base, args.head, sys.stderr, enforce=args.enforce)
    except Exception:
        # An internal error is "no verdict", and no verdict never blocks.
        code = NO_VERDICT
    try:
        freeze = run_freeze(root, args.base, args.head, sys.stderr,
                            enforce=args.enforce)
    except Exception:
        freeze = NO_VERDICT
    try:
        extra = run_unit_and_export(root, args.base, args.head, sys.stderr)
    except Exception:
        extra = NOTHING_OWED
    inventories = NOTHING_OWED
    if args.inventories:
        try:
            inventories = check_inventories(root, sys.stderr)
        except Exception:
            inventories = NOTHING_OWED
    # Every finding is printed; the exit code names the highest-ranked one
    # (owed watch event, owed change event, stale inventory, owed export event or
    # wrong unit headers, unverifiable inventory). Callers block on every one but
    # the last, which they report as NOT CHECKED.
    if code == EVENT_OWED:
        return EVENT_OWED
    if freeze == CHANGE_EVENT_OWED:
        return CHANGE_EVENT_OWED
    if inventories == INVENTORY_STALE:
        return inventories
    if extra in (EXPORT_OWED, UNIT_HEADERS_WRONG):
        return extra
    # Last: an inventory that could not be verified is not a finding, and the
    # callers list it NOT CHECKED instead of blocking, so it must never mask an
    # owed export event or a wrong unit header list ranked below it.
    if inventories == INVENTORY_UNVERIFIED:
        return inventories
    return code

if __name__ == "__main__":
    sys.exit(main())
