#!/usr/bin/env python3
"""Choose a pull request's macOS lane in build.yml: `full` or `contract`.

The `contract` lane configures and runs only the pr-fast and pr-guard tiers;
`full` builds and tests as every pull-request head did before ("macOS on a pull
request waits for approval" in docs/guides/local-ci.md). The rule:

- The repository variable PULP_MACOS_PR_GATING selects the mode. Unset, or any
  value other than the two below, keeps every event on `full`: today's
  behaviour.
- `merge-queue` (matched exactly, no padding): a `pull_request` into `main`,
  the only branch with a merge queue, takes `contract`, and the merge queue's
  own `macos` job builds and tests what lands, as Vellum's GPU proof does.
  Nothing waits for a label or a full-lane dispatch, and the refusal
  workflows, which act only on `true`, stay off. Two cases keep `full`: a pull
  request into any other base (develop/** has no queue to build it), and one
  a consumer may want to try before it lands: its files select the installed-SDK
  proof (classify_changes.AGENT_CAPABILITY_INSTALLED_SDK_PATTERNS) and one of
  them is in UNMERGED_SDK_PATTERNS. Only then is the exact PR-tree SDK artifact
  worth a build on the head. The wide classifier rule still picks the proof and
  the artifact in the merge group. A changed-file list that cannot be read in
  full counts as needing the SDK.
- `true`: the approval mode below. A head takes `full` only once the fleet
  App labels it.
- Only `pull_request` events can take `contract`.
- `synchronize` takes `contract`: a new head is unapproved, and the payload
  still lists the label the previous head earned.
- `macos-ci` counts only when APPROVER_LOGIN applied it. On `labeled` that is
  the event's sender. On any other action it is the actor of the label's
  latest `labeled` event on the issue timeline; a timeline that cannot be read
  counts as untrusted.

Prints one JSON object, {"lane": ..., "reason": ...}, and exits 0. A lane that
cannot be decided is `contract` only when gating is on; otherwise `full`.
"""

from __future__ import annotations

import argparse
import fnmatch
import json
import subprocess
from pathlib import Path
import sys
from typing import Callable, Optional

LABEL = "macos-ci"
APPROVER_LOGIN = "shipyard-local[bot]"
MERGE_QUEUE_MODE = "merge-queue"

# Returns the login that most recently applied LABEL, or None when it cannot
# be read.
ActorLookup = Callable[[], Optional[str]]
# Returns whether the pull request's changed files need the installed SDK
# artifact, or None when they cannot be read in full.
SdkLookup = Callable[[], Optional[bool]]
QUEUE_BASE = "main"
# What a downstream consumer validates from an unmerged pull request: the
# GPU-audio library and the capability manifest that the SDK installs, with the
# scripts that write and prove it. Other build files select the proof too, but
# the merge group runs it for them. The records in tools/agent-capabilities/ and
# docs/status/agent-capability-surface/ are never installed.
UNMERGED_SDK_PATTERNS = (
    "core/gpu_audio/**",
    "docs/status/agent-capabilities*.json",
    "docs/status/agent-capability-handoff.schema.json",
    "test/test_agent_capability_compile.cpp",
    "tools/scripts/agent_capability*.py",
    "tools/scripts/test_agent_capability*.py",
)


def _never_read() -> Optional[bool]:
    return None


def decide(
    *,
    gating: str,
    event_name: str,
    action: str,
    label_name: str,
    sender: str,
    labels: list[str],
    label_actor: ActorLookup,
    base_ref: str = "",
    sdk_required: SdkLookup = _never_read,
) -> tuple[str, str]:
    # `merge-queue` is matched literally so build.yml's shell, which compares
    # the raw value, always agrees with the lane chosen here.
    if gating == MERGE_QUEUE_MODE:
        if event_name != "pull_request":
            return "full", f"{event_name or 'this'} event is never gated"
        if base_ref != QUEUE_BASE:
            return "full", f"base {base_ref or '<unknown>'} has no merge queue to build it"
        needed = sdk_required()
        if needed is None:
            return "full", "could not read every changed file, so the installed SDK may be needed"
        if needed:
            return "full", "the change needs the exact installed GPU-audio SDK artifact"
        return "contract", "the merge queue builds and runs the full macOS suite"
    mode = gating.strip()
    if mode != "true":
        return "full", "PULP_MACOS_PR_GATING is neither `true` nor `merge-queue`"
    if event_name != "pull_request":
        return "full", f"{event_name or 'this'} event is never gated"
    if action == "synchronize":
        return "contract", "a new head needs approval before the full lane"
    if action == "labeled" and label_name == LABEL:
        if sender == APPROVER_LOGIN:
            return "full", f"{LABEL} applied by {APPROVER_LOGIN}"
        return "contract", f"{LABEL} applied by {sender or 'an unknown actor'}, not {APPROVER_LOGIN}"
    if LABEL not in labels:
        return "contract", f"the head does not carry {LABEL}"
    actor = label_actor()
    if actor is None:
        return "contract", f"could not read who applied {LABEL}"
    if actor == APPROVER_LOGIN:
        return "full", f"{LABEL} applied by {APPROVER_LOGIN}"
    return "contract", f"{LABEL} applied by {actor}, not {APPROVER_LOGIN}"


def gh_label_actor(repo: str, number: str) -> Optional[str]:
    """Ask GitHub who last applied LABEL; None when the answer is unreadable."""
    query = f'.[] | select(.event == "labeled" and .label.name == "{LABEL}") | .actor.login'
    try:
        proc = subprocess.run(
            ["gh", "api", "--paginate", f"repos/{repo}/issues/{number}/events?per_page=100",
             "--jq", query],
            capture_output=True, text=True, encoding="utf-8", timeout=30, check=False,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    if proc.returncode != 0:
        return None
    logins = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
    return logins[-1] if logins else None


def gh_changed_files(repo: str, number: str) -> Optional[list[str]]:
    """Every path the pull request changes (renames give both); None when partial."""
    if not repo or not number.isdigit():
        return None
    try:
        count = subprocess.run(
            ["gh", "api", f"repos/{repo}/pulls/{number}", "--jq", ".changed_files"],
            capture_output=True, text=True, encoding="utf-8", timeout=30, check=False,
        )
        listing = subprocess.run(
            ["gh", "api", "--paginate", f"repos/{repo}/pulls/{number}/files?per_page=100",
             "--jq", '.[] | [.filename, (.previous_filename // "")] | @tsv'],
            capture_output=True, text=True, encoding="utf-8", timeout=60, check=False,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    if count.returncode != 0 or listing.returncode != 0:
        return None
    rows = [line.split("\t") for line in listing.stdout.splitlines() if line.strip()]
    # The files endpoint stops at 3000; a short list must not read as complete.
    if count.stdout.strip() != str(len(rows)) or not rows:
        return None
    return [path for row in rows for path in row if path]


def sdk_required_from(files: Optional[list[str]]) -> Optional[bool]:
    """Whether this head should build and publish the SDK before it lands."""
    if files is None:
        return None
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
    try:
        import classify_changes
    except Exception:  # noqa: BLE001 - an unloadable rule is an unread answer.
        return None
    finally:
        sys.path.pop(0)
    # build.yml publishes only when the classifier asks for the proof, so a head
    # it does not ask for would build and publish nothing.
    return bool(classify_changes.agent_capability_installed_sdk_required(files)) and any(
        fnmatch.fnmatchcase(path, pattern)
        for path in files for pattern in UNMERGED_SDK_PATTERNS)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--gating", default="")
    parser.add_argument("--event-name", default="")
    parser.add_argument("--action", default="")
    parser.add_argument("--label-name", default="")
    parser.add_argument("--sender", default="")
    parser.add_argument("--labels-json", default="[]",
                        help="JSON array of the pull request's label names")
    parser.add_argument("--repo", default="")
    parser.add_argument("--number", default="")
    parser.add_argument("--base-ref", default="", help="the pull request's base branch")
    args = parser.parse_args(argv)
    try:
        labels = [str(name) for name in json.loads(args.labels_json or "[]")]
    except (json.JSONDecodeError, TypeError):
        labels = []
    lane, reason = decide(
        gating=args.gating, event_name=args.event_name, action=args.action,
        label_name=args.label_name, sender=args.sender, labels=labels,
        label_actor=lambda: gh_label_actor(args.repo, args.number),
        base_ref=args.base_ref,
        sdk_required=lambda: sdk_required_from(gh_changed_files(args.repo, args.number)),
    )
    print(json.dumps({"lane": lane, "reason": reason}))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
