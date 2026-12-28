#!/usr/bin/env python3
"""Check the pulp.lock a pull request proposes against the published Vellum release.

    python3 tools/ci/vellum_pin_check.py route --pr N --head SHA --github-output FILE
    python3 tools/ci/vellum_pin_check.py judge --pr N --head SHA --github-output FILE
    python3 tools/ci/vellum_pin_check.py evidence --pr N [--ghread]

``route`` and ``judge`` run in vellum-pin-check.yml, in a checkout of protected
main, and never run a file of the pull request. ``route`` says from the whole
Git diff whether the pull request changes pulp.lock. ``judge`` merges the exact
head into the checked-out commit, reads pulp.lock from that merge as a regular
blob, refuses a platform that main pins and the merge does not, and runs
``pulp_lock_update.py --check`` on it. A maintainer who means to drop a platform
puts the label vellum-platform-removal on the pull request and re-runs the job.

``evidence`` is for the reader of a pin pull request. It exits 0 only when main's
workflow accepted the lock of the pull request's current head, merged with the
pulp.lock main has now. A check run's name proves nothing: any
workflow in the pull request can post one.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Callable

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tools" / "deps"), str(ROOT / "tools" / "scripts")]
import pulp_lock_update as plu  # noqa: E402
import vellum_trusted_merge as trusted_merge  # noqa: E402

REPOSITORY = "Generous-Corp/pulp"
WORKFLOW = ".github/workflows/vellum-pin-check.yml"
JOB = "vellum-pin-matches-release"
JUDGE_STEP = "Check every pin against the published release"
LOCK = "pulp.lock"
# The run uploads an artifact named for the main lock it judged against. Only a
# run's own job can add an artifact to it, so the name is as good as the run.
BASE_LOCK_ARTIFACT = "vellum-pin-main-lock-"
REMOVAL_LABEL = "vellum-platform-removal"
Refusal = plu.Refusal


def git(repo: Path, *args: str) -> str:
    done = subprocess.run(["git", "-C", str(repo), *args], capture_output=True, check=False)
    try:
        if done.returncode == 0:
            # Decoded here, not by subprocess, which would hide a changed line ending.
            return done.stdout.decode("utf-8")
        raise Refusal(f"git {args[0]} failed: {done.stderr.decode('utf-8', 'replace').strip()}")
    except UnicodeDecodeError as error:
        raise Refusal(f"git {args[0]} answered with bytes that are not UTF-8") from error


def lock_entry(repo: Path, commit: str) -> str:
    """The mode, type and object id of pulp.lock in <commit>; empty when it has none."""
    return git(repo, "ls-tree", commit, "--", LOCK).partition("\t")[0]


def lock_text(repo: Path, commit: str) -> str:
    mode, _, rest = lock_entry(repo, commit).partition(" ")
    kind, _, blob = rest.partition(" ")
    if (mode, kind) != ("100644", "blob"):
        raise Refusal(f"{LOCK} in {commit} is missing or not a regular file (mode {mode or 'none'})")
    return git(repo, "cat-file", "blob", blob)


def changes_lock(repo: Path, head: str) -> bool:
    """Whether <head> changes pulp.lock since it left the checked-out main."""
    return lock_entry(repo, git(repo, "merge-base", "HEAD", head).strip()) != lock_entry(repo, head)


def platforms(text: str, where: str) -> dict[str, set[str]]:
    try:
        vellum = json.loads(text)["vellum"]
        return {pins: set(vellum[pins].keys()) for pins in ("sdk", "gpu_runtime")}
    except (ValueError, KeyError, TypeError, AttributeError) as error:
        raise Refusal(f"{where}'s {LOCK} has no readable platform pins: {error!r}") from error


def pull(fetcher: Any, number: int) -> dict:
    answer = fetcher.api(f"repos/{REPOSITORY}/pulls/{number}")
    if not isinstance(answer, dict) or not isinstance(answer.get("head"), dict):
        raise Refusal(f"pull request {number} could not be read")
    return answer


def judge(repo: Path, fetcher: Any, number: int, head: str, *, log: Callable[[str], None] = print) -> str:
    """Accept the lock of <head> merged into the checkout, and return the checkout's lock blob."""
    live = pull(fetcher, number)
    if live["head"].get("sha") != head:
        raise Refusal(f"pull request {number} is now at {live['head'].get('sha')}, not {head}")
    base = git(repo, "rev-parse", "HEAD").strip()
    try:
        merged = trusted_merge.build_trusted_merge(repo, base, head)
    except trusted_merge.TrustedMergeError as error:
        raise Refusal(str(error)) from error
    text = lock_text(repo, merged)
    log(f"pull request {number} at {head}, merged into main at {base}")
    before, after = platforms(lock_text(repo, base), "main"), platforms(text, "the pull request")
    removed = [f"{pins} {platform}" for pins in before for platform in sorted(before[pins] - after[pins])]
    if removed:
        labels = {label.get("name") for label in live.get("labels") or [] if isinstance(label, dict)}
        if REMOVAL_LABEL not in labels:
            raise Refusal(f"the lock drops {', '.join(removed)}; label the pull request {REMOVAL_LABEL} "
                          "and re-run this job if that is meant")
        log(f"dropped, as the label {REMOVAL_LABEL} allows: {', '.join(removed)}")
    with tempfile.TemporaryDirectory(prefix="vellum-pin-") as scratch:
        (Path(scratch) / LOCK).write_bytes(text.encode("utf-8"))
        plu.anchor_only(Path(scratch), fetcher, check=True, log=log)
    return lock_entry(repo, base).split()[2]


def evidence(fetcher: Any, number: int) -> str:
    """The run in which main's workflow accepted the lock at the live head."""
    live = pull(fetcher, number)
    head = live["head"].get("sha")
    if (live.get("base") or {}).get("ref") != "main":
        raise Refusal(f"pull request {number} does not target main")
    runs = fetcher.api(f"repos/{REPOSITORY}/actions/workflows/{Path(WORKFLOW).name}/runs"
                       f"?event=pull_request_target&head_sha={head}&per_page=100")
    found = [run for run in (runs or {}).get("workflow_runs", [])
             # GitHub loads a pull_request_target workflow from protected main.
             if (run.get("event"), run.get("path"), run.get("head_sha")) == ("pull_request_target", WORKFLOW, head)
             and (run.get("repository") or {}).get("full_name") == REPOSITORY
             and run.get("conclusion") != "skipped"]  # a title or body edit
    if not found:
        raise Refusal(f"main's {WORKFLOW} has no run for {head}")
    run = max(found, key=lambda item: item["id"])
    if (run.get("status"), run.get("conclusion")) != ("completed", "success"):
        raise Refusal(f"{run['html_url']} is {run.get('conclusion') or run.get('status')}")
    jobs = fetcher.api(f"repos/{REPOSITORY}/actions/runs/{run['id']}/jobs?per_page=100")
    steps = {step.get("name"): step.get("conclusion") for job in (jobs or {}).get("jobs", [])
             if job.get("name") == JOB for step in job.get("steps") or []}
    if steps.get(JUDGE_STEP) != "success":
        raise Refusal(f"{run['html_url']} did not judge a changed {LOCK}: "
                      f"its step '{JUDGE_STEP}' is {steps.get(JUDGE_STEP) or 'missing'}")
    listed = fetcher.api(f"repos/{REPOSITORY}/actions/runs/{run['id']}/artifacts?per_page=100")
    judged = {artifact.get("name") for artifact in (listed or {}).get("artifacts", [])}
    now = (fetcher.api(f"repos/{REPOSITORY}/contents/{LOCK}?ref=main") or {}).get("sha")
    if not now or f"{BASE_LOCK_ARTIFACT}{now}" not in judged:
        raise Refusal(f"{run['html_url']} did not judge against main's current {LOCK} ({now}); re-run its job")
    return f"{head}: {LOCK} accepted by main's workflow in {run['html_url']}"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("route", "judge", "evidence"):
        command = commands.add_parser(name)
        command.add_argument("--pr", type=int, required=True)
        if name == "evidence":
            command.add_argument("--ghread", action="store_true", help="read the API through the ghread wrapper")
        else:
            command.add_argument("--head", required=True, help="full commit id of the pull request's head")
            command.add_argument("--github-output", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        if args.command == "evidence":
            print(evidence(plu.Fetcher(args.ghread), args.pr))
            return 0
        if not re.fullmatch(r"[0-9a-f]{64}|[0-9a-f]{40}", args.head):
            raise Refusal(f"{args.head!r} is not a full commit id")
        if args.command == "judge":
            output = f"artifact={BASE_LOCK_ARTIFACT}{judge(ROOT, plu.Fetcher(), args.pr, args.head)}\n"
        else:
            changed = changes_lock(ROOT, args.head)
            print(f"pull request {args.pr} at {args.head} {'changes' if changed else 'leaves'} {LOCK}"
                  f"{'' if changed else ' alone'}")
            output = f"changed={str(changed).lower()}\n"
        with args.github_output.open("a", encoding="utf-8") as handle:
            handle.write(output)
    except Refusal as error:
        print(f"vellum_pin_check: refused: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
