#!/usr/bin/env python3
"""Run source-only Python selftests on the build-free required lane.

Some ctest registrations are a Python script that reads nothing but the
checkout: a CI-tooling selftest, a source lint, a drift check. They do not
need the macOS build that the required ``macos`` gate spends ~20 minutes
producing, yet they occupied a measured ~29 % of that gate's serial
test-seconds, and six of them (``PROCESSORS 8``) ran alone in its serial tail.

``tools/ci/source_selftests.json`` names those registrations. Three things
follow from one manifest, so they cannot drift apart:

* ``test/cmake/source_selftest_lane_tests.cmake`` adds the ``source-selftest``
  label to every listed registration.
* ``tools/ci/ctest_gate_args.py`` excludes that label on the gate events
  (``pull_request``, ``workflow_dispatch``, ``merge_group``). Every other lane,
  including ``push`` to main, still runs them.
* ``.github/workflows/version-skill-check.yml`` runs every entry with
  ``run``, split into ``lane_parts``: the shared part beside the other version
  and skill checks, and each whole-machine entry (``PROCESSORS`` above 1) in
  one of ``EXCLUSIVE_SHARDS`` sibling jobs, where it still runs alone. The
  required ``Enforce version & skill sync`` context (which reports on
  ``merge_group``) needs every one of those jobs and fails unless all
  succeeded, so each entry stays on a REQUIRED check.

``check`` is the guard. It runs on the macOS gate itself (it needs a configured
build tree) and fails when a label and the manifest disagree, when a manifest
command no longer matches its registration, when an entry reaches a build
artifact, or when either half of the wiring is gone. A test can therefore
leave the gate only by being run by the build-free lane.

Commands are stored with ``{repo}`` in place of the source root and without
the interpreter, which ``run`` supplies as ``sys.executable``.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import contextlib
import io
import json
import os
import pathlib
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any, Iterator

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
MANIFEST = REPO_ROOT / "tools" / "ci" / "source_selftests.json"
LANE_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "version-skill-check.yml"
LABEL = "source-selftest"
# ctest's own default when a registration sets no TIMEOUT: the gate passes
# `--timeout 120`, so the lane holds each entry to the same budget.
DEFAULT_TIMEOUT = 120.0
# The gate retries a failing test once (`--repeat until-pass:2`); the lane
# matches it so a flake that the gate tolerated cannot turn the lane red.
ATTEMPTS = 2
# A registration carrying one of these is either off the gate already or must
# keep running on the pull request head, where the source-selftest exclusion
# would silently drop it.
INCOMPATIBLE_LABELS = frozenset(
    {"pr-fast", "validation", "slow", "slow-affected", "performance", "bench",
     "quality-lab"}
)
ALLOWED_PROPERTIES = frozenset(
    {"LABELS", "PROCESSORS", "RESOURCE_LOCK", "TIMEOUT", "WORKING_DIRECTORY"}
)
PYTHON_BASENAME = re.compile(r"^python(3(\.\d+)?)?(\.exe)?$")
# A selftest whose source branches on the host being macOS, or probes for a
# macOS-only tool, runs less (or nothing) on the Linux lane and still exits 0.
# Such a test must stay on the macOS gate. The scan is textual and deliberately
# broad: a false positive only keeps a test where it already ran.
PLATFORM_GATE_MARKERS = re.compile(
    r"""darwin"""
    r"""|mac_ver\("""
    r"""|platform\.system\(\)"""
    r"""|shutil\.which\(\s*["'](?:codesign|lipo|xcrun|security|otool|"""
    r"""install_name_tool|plutil|auval|sw_vers|hdiutil|pkgbuild|productbuild|"""
    r"""ditto|defaults|xcodebuild|notarytool|stapler|spctl)["']""",
    re.IGNORECASE,
)
# Optional third-party imports the lane does not install; a test that skips
# without one would read as a pass.
OPTIONAL_IMPORT_MARKERS = re.compile(
    r"^\s*(?:import|from)\s+(?:yaml|numpy|PIL|skimage|scipy)\b", re.MULTILINE
)


def entry_sources(entry: dict[str, Any], repo: pathlib.Path) -> list[pathlib.Path]:
    """The script file(s) an entry executes, resolved against ``repo``."""
    argv = entry["argv"]
    if entry.get("raw"):
        # A ctest command: every argument that names a checkout file.
        files = [pathlib.Path(expand(a, repo)) for a in argv[1:] if "{repo}" in a]
        return [f for f in files if f.is_file()] or [pathlib.Path(expand(argv[0], repo))]
    if argv[:2] == ["-m", "unittest"] and entry.get("cwd"):
        # `-m unittest mod.Class ...` runs classes of one module: its file.
        return [pathlib.Path(expand(entry["cwd"], repo)) / f"{argv[2].split('.')[0]}.py"]
    return [pathlib.Path(expand(argv[0], repo))]


def portability_errors(entry: dict[str, Any], repo: pathlib.Path) -> list[str]:
    """Reasons an entry cannot prove on Linux what it proved on the macOS gate."""
    errors = []
    for path in entry_sources(entry, repo):
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            errors.append(f"{entry['name']}: cannot read {path}")
            continue
        found = PLATFORM_GATE_MARKERS.search(text)
        if found:
            line = text.count("\n", 0, found.start()) + 1
            errors.append(
                f"{entry['name']}: {path.name}:{line} is platform-gated "
                f"({found.group(0)!r}); it would skip on the Linux lane and "
                "report a pass, so it must stay on the macOS gate"
            )
        found = OPTIONAL_IMPORT_MARKERS.search(text)
        if found:
            line = text.count("\n", 0, found.start()) + 1
            errors.append(
                f"{entry['name']}: {path.name}:{line} imports "
                f"{found.group(0).strip()!r}, which the lane does not install"
            )
    return errors


ENTRY_KEYS = frozenset(
    {"name", "argv", "cwd", "env", "timeout", "resource_lock", "processors"}
)


class ManifestError(ValueError):
    """The manifest is malformed."""


# --------------------------------------------------------------------------
# Manifest


def load_manifest(path: pathlib.Path = MANIFEST) -> list[dict[str, Any]]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("schema_version") != 1:
        raise ManifestError(f"{path}: expected schema_version 1")
    tests = data.get("tests")
    if not isinstance(tests, list) or not tests:
        raise ManifestError(f"{path}: 'tests' must be a nonempty list")
    seen: set[str] = set()
    for entry in tests:
        if not isinstance(entry, dict) or set(entry) - ENTRY_KEYS:
            raise ManifestError(f"{path}: malformed entry {entry!r}")
        name = entry.get("name")
        argv = entry.get("argv")
        if not isinstance(name, str) or not name:
            raise ManifestError(f"{path}: entry without a name")
        if name in seen:
            raise ManifestError(f"{path}: duplicate entry {name}")
        seen.add(name)
        if not isinstance(argv, list) or not argv or not all(
            isinstance(a, str) for a in argv
        ):
            raise ManifestError(f"{name}: argv must be a nonempty list of strings")
    return tests


def expand(value: str, repo: pathlib.Path) -> str:
    return value.replace("{repo}", str(repo))


def contract(value: str, repo: pathlib.Path) -> str:
    return value.replace(str(repo), "{repo}")


# --------------------------------------------------------------------------
# run


class _Slots:
    """ctest's PROCESSORS: an entry occupies that many of the ``jobs`` slots.

    Several selftests fan out their own subprocesses and were calibrated to run
    alone on the gate (``PROCESSORS 8``). Scheduling them beside other work
    would measure contention rather than the code, so an entry asking for at
    least every slot runs by itself here too.
    """

    def __init__(self, total: int) -> None:
        self.total = total
        self.free = total
        self.cond = threading.Condition()

    def take(self, n: int) -> int:
        n = max(1, min(n, self.total))
        with self.cond:
            self.cond.wait_for(lambda: self.free >= n)
            self.free -= n
        return n

    def give(self, n: int) -> None:
        with self.cond:
            self.free += n
            self.cond.notify_all()


def ctest_outcome(entry: dict[str, Any], returncode: int, output: str) -> tuple[int, bool]:
    """(exit status, skipped) as ctest would record them, given the test's properties.

    A SKIP_RETURN_CODE exit or SKIP_REGULAR_EXPRESSION match is a skip: status
    0 and ``skipped`` true, so a caller can keep skips out of its pass count.
    Otherwise PASS_REGULAR_EXPRESSION decides pass/fail by output alone, and
    WILL_FAIL inverts the result, all as ctest does.
    """
    skip = entry.get("skip_return_code")
    if skip is not None and returncode == int(skip):
        return 0, True
    # A CMake regex `.` also matches a newline.
    if any(re.search(p, output or "", re.DOTALL) for p in entry.get("skip_regex") or []):
        return 0, True
    patterns = entry.get("pass_regex") or []
    if patterns:
        returncode = 0 if any(re.search(p, output or "", re.DOTALL) for p in patterns) else 1
    if entry.get("will_fail"):
        returncode = 0 if returncode != 0 else 1
    return returncode, False


def ctest_verdict(entry: dict[str, Any], returncode: int, output: str) -> int:
    """The exit status ctest would record; a skip is 0 (see ctest_outcome)."""
    return ctest_outcome(entry, returncode, output)[0]


# What ctest gives every test (tools/cmake/PulpTestGitMaintenance.cmake): a
# commit in a test's temporary repository starts no background maintenance,
# whose repack would write into .git while the test deletes it.
GIT_NO_MAINTENANCE = (("maintenance.auto", "false"), ("gc.auto", "0"))


def without_git_maintenance(env: dict[str, str]) -> dict[str, str]:
    """`env` plus GIT_NO_MAINTENANCE, after any git settings it already carries."""
    count = env.get("GIT_CONFIG_COUNT", "")
    first = int(count) if count.isdecimal() else 0
    out = dict(env)
    for index, (key, value) in enumerate(GIT_NO_MAINTENANCE, first):
        out[f"GIT_CONFIG_KEY_{index}"] = key
        out[f"GIT_CONFIG_VALUE_{index}"] = value
    out["GIT_CONFIG_COUNT"] = str(first + len(GIT_NO_MAINTENANCE))
    return out


def _run_one(
    entry: dict[str, Any],
    repo: pathlib.Path,
    python: str,
    locks: dict[str, threading.Lock],
    slots: _Slots | None = None,
) -> dict[str, Any]:
    argv = [expand(a, repo) for a in entry["argv"]]
    if not entry.get("raw"):
        argv = [python] + argv
    env = without_git_maintenance(dict(os.environ))
    for key, value in (entry.get("env") or {}).items():
        env[key] = expand(value, repo)
    timeout = float(entry.get("timeout") or DEFAULT_TIMEOUT)
    held = [locks[name] for name in sorted(entry.get("resource_lock") or [])]
    result: dict[str, Any] = {"name": entry["name"], "attempts": 0, "timeout": timeout}
    taken = slots.take(int(entry.get("processors") or 1)) if slots else 0
    for lock in held:
        lock.acquire()
    try:
        for attempt in range(1, ATTEMPTS + 1):
            result["attempts"] = attempt
            if entry.get("cwd"):
                cwd = expand(entry["cwd"], repo)
                scratch = None
                if not pathlib.Path(cwd).is_dir():
                    result.update(returncode=1, seconds=0.0,
                                  output=f"working directory does not exist: {cwd}\n")
                    break
            else:
                # ctest runs these from a directory of the build tree; the lane
                # has none, so each attempt gets an empty directory rather than
                # the checkout, which would hide an accidental cwd dependence.
                scratch = tempfile.TemporaryDirectory(prefix="source-selftest-")
                cwd = scratch.name
            start = time.monotonic()
            try:
                proc = subprocess.run(
                    argv,
                    cwd=cwd,
                    env=env,
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                    errors="replace",
                    timeout=timeout,
                    check=False,
                )
                verdict, skipped = ctest_outcome(entry, proc.returncode, proc.stdout)
                result.update(returncode=verdict, skipped=skipped, output=proc.stdout)
            except subprocess.TimeoutExpired as exc:
                out = exc.stdout or ""
                if isinstance(out, bytes):
                    out = out.decode("utf-8", "replace")
                result.update(returncode=None, output=out + f"\nTIMEOUT after {timeout:g}s\n")
            finally:
                result["seconds"] = round(time.monotonic() - start, 2)
                if scratch is not None:
                    scratch.cleanup()
            if result["returncode"] == 0:
                break
    finally:
        for lock in reversed(held):
            lock.release()
        if slots:
            slots.give(taken)
    return result


def default_workers(env=None, cpus: int | None = None) -> int:
    """Worker count drawn from the host build share, never the whole machine.

    PULP_BUILD_JOBS (exported by the tartci lease / host profile and honoured
    by the pulp CLI and governed-build.sh) wins; otherwise a quarter of the
    cores, at least 2, so concurrent agent builds on a shared host divide it.
    """
    env = os.environ if env is None else env
    try:
        share = int(env.get("PULP_BUILD_JOBS", "") or 0)
    except ValueError:
        share = 0
    if share > 0:
        return share
    cores = cpus if cpus is not None else (os.cpu_count() or 2)
    return max(2, cores // 4)


def run(
    entries: list[dict[str, Any]],
    *,
    repo: pathlib.Path = REPO_ROOT,
    python: str = sys.executable,
    jobs: int = 0,
    stream=sys.stdout,
) -> list[dict[str, Any]]:
    locks = {
        name: threading.Lock()
        for entry in entries
        for name in (entry.get("resource_lock") or [])
    }
    workers = jobs or default_workers()
    slots = _Slots(workers)
    # Longest first, so a heavy selftest does not start last and set the wall;
    # entries that need every slot go after the rest, as ctest defers them, so
    # a worker parked waiting for the whole machine never idles the others.
    order = sorted(
        entries,
        key=lambda e: (
            int(e.get("processors") or 1) >= workers,
            -float(e.get("timeout") or DEFAULT_TIMEOUT),
        ),
    )
    results: list[dict[str, Any]] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        futures = [pool.submit(_run_one, e, repo, python, locks, slots) for e in order]
        for index, future in enumerate(concurrent.futures.as_completed(futures), 1):
            res = future.result()
            results.append(res)
            verdict = "Passed" if res["returncode"] == 0 else "***Failed"
            if res["returncode"] == 0 and res.get("skipped"):
                verdict = "Skipped"
            elif res["returncode"] == 0 and res["attempts"] > 1:
                verdict = "Passed (after retry)"
            print(
                f"{index:4d}/{len(entries)} {res['name']} ... {verdict} "
                f"{res['seconds']:.2f} sec",
                file=stream,
                flush=True,
            )
    return results


# --------------------------------------------------------------------------
# lane parts: how the required lane splits the manifest across jobs

# Which sibling job runs each whole-machine entry, balanced on measured wall
# time (hosted ubuntu-latest, fast-run seconds): dpr-runner 132.5 +
# external-adapter 11.3 against v2-evidence 69.0 + manifest 60.9 +
# rederive 26.6. The two agent-capability entries share a resource lock, so
# they stay together. `check` fails when an exclusive entry is missing here,
# a name here is not an exclusive entry, or a lock group is split; until it
# is placed, an unplanned entry still runs, on the lightest shard.
# version-skill-check.yml lists the same shard numbers in its matrix.
EXCLUSIVE_SHARD_PLAN: tuple[tuple[str, ...], ...] = (
    ("gpu-dpr-runner-selftest", "gpu-first-visible-external-adapter-selftest"),
    (
        "gpu-dpr-v2-evidence-selftest",
        "agent-capability-manifest-selftest",
        "agent-capability-rederive-selftest",
    ),
)
EXCLUSIVE_SHARDS = len(EXCLUSIVE_SHARD_PLAN)
SHARED_PART = "shared"
EXCLUSIVE_PART = "exclusive"


def is_exclusive(entry: dict[str, Any]) -> bool:
    """An entry calibrated to have the machine to itself (``PROCESSORS`` > 1)."""
    return int(entry.get("processors") or 1) > 1


def lane_parts(
    entries: list[dict[str, Any]],
    shards: int = EXCLUSIVE_SHARDS,
    plan: tuple[tuple[str, ...], ...] = EXCLUSIVE_SHARD_PLAN,
) -> dict[str, list[dict[str, Any]]]:
    """Split the manifest into the shared part and ``shards`` exclusive shards.

    Every entry lands in exactly one part. Entries that share a resource lock
    with an exclusive entry travel with it, so a lock never spans two jobs.
    An exclusive group goes to the shard ``plan`` names for its first planned
    member; a group the plan does not name goes, longest-timeout first, to the
    lightest shard, so it still runs. The result is a deterministic function of
    the manifest and the plan, so every job computes the same split without
    coordinating.
    """
    if shards < 1:
        raise ValueError("shards must be at least 1")
    planned = {name: i for i, names in enumerate(plan[:shards]) for name in names}
    parent = {e["name"]: e["name"] for e in entries}

    def find(name: str) -> str:
        while parent[name] != name:
            parent[name] = parent[parent[name]]
            name = parent[name]
        return name

    holders: dict[str, str] = {}
    for item in entries:
        for lock in item.get("resource_lock") or []:
            if lock in holders:
                parent[find(item["name"])] = find(holders[lock])
            else:
                holders[lock] = item["name"]
    groups: dict[str, list[dict[str, Any]]] = {}
    for item in entries:
        groups.setdefault(find(item["name"]), []).append(item)
    exclusive = [g for g in groups.values() if any(is_exclusive(e) for e in g)]
    in_exclusive = {e["name"] for g in exclusive for e in g}

    def weight(group: list[dict[str, Any]]) -> float:
        return sum(float(e.get("timeout") or DEFAULT_TIMEOUT) for e in group)

    keys = [f"{EXCLUSIVE_PART}-{i}/{shards}" for i in range(1, shards + 1)]
    load = {key: 0.0 for key in keys}
    result: dict[str, list[dict[str, Any]]] = {SHARED_PART: [
        e for e in entries if e["name"] not in in_exclusive]}
    result.update({key: [] for key in keys})
    unplanned = []
    for group in sorted(exclusive, key=lambda g: min(e["name"] for e in g)):
        slots = sorted({planned[e["name"]] for e in group if e["name"] in planned})
        if slots:
            key = keys[slots[0]]
            load[key] += weight(group)
            result[key].extend(group)
        else:
            unplanned.append(group)
    for group in sorted(unplanned, key=lambda g: (-weight(g), min(e["name"] for e in g))):
        key = min(keys, key=lambda k: (load[k], keys.index(k)))
        load[key] += weight(group)
        result[key].extend(group)
    return result


def part_errors(
    entries: list[dict[str, Any]],
    shards: int = EXCLUSIVE_SHARDS,
    plan: tuple[tuple[str, ...], ...] = EXCLUSIVE_SHARD_PLAN,
) -> list[str]:
    """Ways the split could drop or double-run an entry, or drift from the plan."""
    errors: list[str] = []
    counts: dict[str, int] = {}
    parts = lane_parts(entries, shards, plan)
    exclusive_names = {e["name"] for e in entries if is_exclusive(e)}
    planned_names = [name for names in plan for name in names]
    if len(plan) != shards:
        errors.append(f"EXCLUSIVE_SHARD_PLAN lists {len(plan)} shards, not {shards}")
    for name in sorted({n for n in planned_names if planned_names.count(n) > 1}):
        errors.append(f"{name}: named in more than one EXCLUSIVE_SHARD_PLAN shard")
    for name in sorted(set(planned_names) - exclusive_names):
        errors.append(f"{name}: in EXCLUSIVE_SHARD_PLAN but not a whole-machine manifest entry")
    for name in sorted(exclusive_names - set(planned_names)):
        errors.append(
            f"{name}: runs in an exclusive shard but EXCLUSIVE_SHARD_PLAN does not "
            "place it; add it to the shard that keeps the two balanced"
        )
    for index, names in enumerate(plan[:shards]):
        key = f"{EXCLUSIVE_PART}-{index + 1}/{shards}"
        held = {e["name"] for e in parts[key]}
        for name in names:
            if name in exclusive_names and name not in held:
                errors.append(
                    f"{name}: EXCLUSIVE_SHARD_PLAN puts it in shard {index + 1} but a "
                    "shared resource lock carries it to another shard"
                )
    for members in parts.values():
        for item in members:
            counts[item["name"]] = counts.get(item["name"], 0) + 1
    for item in entries:
        seen = counts.get(item["name"], 0)
        if seen != 1:
            errors.append(f"{item['name']}: runs in {seen} lane parts, not exactly one")
    return errors


def select_part(
    entries: list[dict[str, Any]], part: str, shard: str | None
) -> list[dict[str, Any]]:
    """The entries one lane job runs; raises ValueError on a bad selector."""
    if part == "all":
        if shard:
            raise ValueError("--shard needs --part exclusive")
        return entries
    if part == SHARED_PART:
        if shard:
            raise ValueError("--shard needs --part exclusive")
        return lane_parts(entries)[SHARED_PART]
    match = re.fullmatch(r"(\d+)/(\d+)", shard or "")
    if not match:
        raise ValueError("--part exclusive needs --shard I/N")
    index, total = int(match.group(1)), int(match.group(2))
    if total != EXCLUSIVE_SHARDS or not 1 <= index <= total:
        raise ValueError(
            f"--shard {shard} does not name one of the {EXCLUSIVE_SHARDS} "
            "exclusive shards this script defines"
        )
    return lane_parts(entries)[f"{EXCLUSIVE_PART}-{index}/{total}"]


def _step_lines(lines: list[str], index: int) -> list[str]:
    """The lines of the workflow step whose body holds ``lines[index]``."""
    start = index
    while start > 0 and not lines[start].lstrip().startswith("- "):
        start -= 1
    if not lines[start].lstrip().startswith("- "):
        return [lines[index]]
    indent = len(lines[start]) - len(lines[start].lstrip())
    end = start + 1
    while end < len(lines):
        line = lines[end]
        if line.strip() and len(line) - len(line.lstrip()) <= indent:
            break
        end += 1
    return lines[start:end]


def _job_lines(lines: list[str], job: str) -> list[str]:
    """A top-level job's own lines (two-space job ids under ``jobs:``)."""
    try:
        start = lines.index(f"  {job}:")
    except ValueError:
        return []
    end = start + 1
    while end < len(lines) and not (lines[end].startswith("  ") and lines[end][2:3].strip()
                                    and not lines[end].startswith("   ")):
        end += 1
    return lines[start:end]


def neutralizer_errors(lane_workflow_text: str, needles: tuple[str, ...]) -> list[str]:
    """Ways to keep a lane part wired yet stop it from deciding the check.

    A step-level ``if:`` can skip a part's run step while its job still
    succeeds, and ``continue-on-error`` turns a red step or job into a green
    one, so the required aggregator would read success for work that never
    passed.
    """
    errors: list[str] = []
    lines = lane_workflow_text.splitlines()
    for needle in needles:
        for index, line in enumerate(lines):
            if needle not in line:
                continue
            step = _step_lines(lines, index)
            # The first key of a step sits after its "- " marker.
            for key in [step[0].replace("- ", "  ", 1), *step[1:]]:
                stripped = key.strip()
                if stripped.startswith(("if:", "continue-on-error:")):
                    errors.append(f"the step running `{needle}` carries `{stripped}`; "
                                  "it could skip or soften that part of the required lane")
    for job in ("version-skill-check", "exclusive-selftests", "enforce"):
        for line in _job_lines(lines, job):
            if line.startswith("    continue-on-error:"):
                errors.append(f"job {job} sets `{line.strip()}`; a failing part would "
                              "conclude success and pass the required aggregator")
    return errors


def wiring_errors(lane_workflow_text: str) -> list[str]:
    """The lane workflow must run every part of the split."""
    errors: list[str] = []
    workflow = LANE_WORKFLOW.relative_to(REPO_ROOT)
    shared = "tools/ci/source_selftests.py run --min-count 130 --part shared"
    exclusive = (
        "tools/ci/source_selftests.py run --min-count 130 --part exclusive "
        f"--shard ${{{{ matrix.shard }}}}/{EXCLUSIVE_SHARDS}"
    )
    matrix = "shard: [" + ", ".join(str(i) for i in range(1, EXCLUSIVE_SHARDS + 1)) + "]"
    for needle, what in (
        (shared, "the shared part"),
        (exclusive, "the exclusive shards"),
        (matrix, f"all {EXCLUSIVE_SHARDS} exclusive shards"),
    ):
        if needle not in lane_workflow_text:
            errors.append(
                f"{workflow} no longer runs {what} (`{needle}`); the {LABEL} tests "
                "in it would run on no required lane"
            )
    errors.extend(f"{workflow}: {error}"
                  for error in neutralizer_errors(lane_workflow_text, (shared, exclusive)))
    return errors


# --------------------------------------------------------------------------
# diff-scoped selection (local pre-push use, and the required lane's docs-only
# impact scope; every other class on the required lane runs everything)

# Changing either of these changes how every entry runs.
LANE_FILES = ("tools/ci/source_selftests.py", "tools/ci/source_selftests.json")
# Basenames too common to say which test reads them; only their full path counts.
GENERIC_BASENAMES = frozenset({
    "SKILL.md", "CMakeLists.txt", "README.md", "__init__.py", "config.toml",
    "package.json", "manifest.json", "pyproject.toml", "setup.py",
})


_WALKS = re.compile(r"\b(?:r?glob|os\.walk|iterdir|scandir)\(")
_STRING_LITERAL = re.compile(r"""["']([A-Za-z0-9_][A-Za-z0-9_./-]*)["']""")
# A path pattern written in the source ("tools/cmake/Pulp*.cmake"): the script
# reads every file it matches, including one the diff adds.
_GLOB_LITERAL = re.compile(r"""["']([A-Za-z0-9_.][A-Za-z0-9_./-]*/[A-Za-z0-9_./*?-]*[*?][A-Za-z0-9_./*?-]*)["']""")


def glob_match(pattern: str, path: str) -> bool:
    """``path`` matches a repo glob: ``**`` spans directories, ``*`` and ``?`` do not."""
    regex = ""
    i = 0
    while i < len(pattern):
        if pattern.startswith("**/", i):
            regex += "(?:.*/)?"
            i += 3
        elif pattern.startswith("**", i):
            regex += ".*"
            i += 2
        elif pattern[i] == "*":
            regex += "[^/]*"
            i += 1
        elif pattern[i] == "?":
            regex += "[^/]"
            i += 1
        else:
            regex += re.escape(pattern[i])
            i += 1
    return re.fullmatch(regex, path) is not None


def changed_paths(base: str, repo: pathlib.Path = REPO_ROOT) -> list[str]:
    """Paths changed since the merge-base with ``base``, committed or not."""
    merge_base = subprocess.run(
        ["git", "merge-base", base, "HEAD"], cwd=repo,
        capture_output=True, text=True, check=True,
    ).stdout.strip()
    diff = subprocess.run(
        ["git", "diff", "--name-only", merge_base], cwd=repo,
        capture_output=True, text=True, check=True,
    ).stdout
    return [line for line in diff.splitlines() if line]


def change_tokens(path: str) -> set[str]:
    """Strings whose presence in a test's source ties it to ``path``."""
    tokens = {path}
    name = pathlib.PurePosixPath(path)
    if name.name not in GENERIC_BASENAMES:
        tokens.add(name.name)
    if name.suffix == ".py" and name.stem != "__init__":
        # A test that imports a changed module names it only by its stem.
        tokens.add(name.stem)
    return tokens


WORKFLOW_LINT = REPO_ROOT / ".github" / "workflows" / "workflow-lint.yml"
# Workflow suites that cannot run in bounded time on a developer checkout. Each
# is reported as NOT CHECKED, never as a pass; the workflow still runs it.
# Suites that configure a build, compile or link something. A gate host that
# serves the required gate refuses them (gates.sh passes --no-compile there).
COMPILING_SUITES = {
    "test_object_deps.py": "builds targets with cmake --build",
    "test_ccache_pch_isolation.py": "drives clang and ccache",
    "test_check_installed_rpaths.py": "links a dylib with clang",
    "test_macos_bundle_otool.py": "links Mach-O fixtures with cc",
    "test_vellum_sdk_consumer.py": "configures and builds a consumer with ninja",
    "test_commit_bound_cmake.py": "builds small projects with ninja",
    "test_forge_catalog_install.py": "builds and installs a small project with ninja",
}


def drop_compiling(entries: list[dict[str, Any]]) -> dict[str, str]:
    """Remove the suites that compile from ``entries`` in place; name -> why."""
    dropped: dict[str, str] = {}
    for entry in list(entries):
        words = [entry.get("name", ""), *[str(a) for a in entry.get("argv", [])]]
        for suite, why in COMPILING_SUITES.items():
            if any(w.endswith(suite) for w in words):
                entries.remove(entry)
                dropped[entry["name"]] = why
                break
    return dropped


WORKFLOW_LOCAL_SKIPS = {
    "tools/scripts/test_generated_version_bump_check.py": (
        "35 fixtures each clone the checkout and let the check add a worktree, so "
        "the suite takes minutes on a loaded host even with its one-commit clone; "
        "CI runs it in its own workflow-lint job"
    ),
    # ctest registrations (the --ctest-python lane) share this list.
    "rack-plugin-loads": (
        "compiles the Rack pack against whatever Rack SDK this host installed, so "
        "its result is host-specific and cannot be compared with the merge-base"
    ),
}
WORKFLOW_TIMEOUT = 600.0
_WORKFLOW_PYTHON = re.compile(r"^\s+python3\s+((?:tools|scripts|test)/[\w./-]+\.py)((?:\s+[\w./-]+)*)\s*$")


def workflow_entries(
    workflow: pathlib.Path = WORKFLOW_LINT, repo: pathlib.Path = REPO_ROOT
) -> list[dict[str, Any]]:
    """Every ``python3 <repo script> [args]`` line a workflow runs, as entries.

    Read from the workflow file itself so the local list and the workflow can
    never diverge. Entries run from the checkout root, as the workflow's steps
    do, with a timeout sized for a whole contract suite rather than one test.
    """
    entries: list[dict[str, Any]] = []
    seen: set[str] = set()
    for line in workflow.read_text(encoding="utf-8").splitlines():
        match = _WORKFLOW_PYTHON.match(line)
        if not match:
            continue
        script, args = match.group(1), match.group(2).split()
        name = " ".join([script, *args])
        if name in seen or not (repo / script).is_file():
            continue
        seen.add(name)
        entries.append({
            "name": name,
            "argv": ["{repo}/" + script, *args],
            "cwd": "{repo}",
            "timeout": WORKFLOW_TIMEOUT,
        })
    return entries


# --------------------------------------------------------------------------
# the sync job's own commands (shared by the CI workflow, gates.sh and the
# parity test)

SYNC_JOB = "version-skill-check"
SYNC_PARITY = REPO_ROOT / "tools" / "ci" / "sync_job_parity.json"
# GitHub expressions the sync job's commands use, and what a local run puts in
# their place. A command left with any other `${{` or `$` is not resolvable.
_SYNC_SUBSTITUTIONS = {
    "${{ steps.base.outputs.ref }}": "{base}",
    "${{ github.event.pull_request.head.sha || 'HEAD' }}": "HEAD",
    "$GITHUB_PR_TITLE": "{pr_title}",
}


def sync_job_commands(workflow_text: str, job: str = SYNC_JOB) -> list[dict[str, Any]]:
    """Every ``python3 <script>.py ...`` command in one job's ``run:`` blocks.

    Each is ``{"step", "script", "args", "key", "advisory", "resolved"}``. ``args``
    keep the ``{base}`` / ``{pr_title}`` placeholders; ``key`` is the command as
    one string, which is how ``tools/ci/sync_job_parity.json`` names it.
    ``advisory`` is a ``continue-on-error: true`` step. A command with an
    expression this function cannot resolve (``$EVENT_NAME``, ``$BASE_SHA``,
    ``${IMPACT_BASE:+...}``) has ``resolved`` False and no ``args``.
    """
    import shlex

    lines = _job_lines(workflow_text.splitlines(), job)
    commands: list[dict[str, Any]] = []
    step = ""
    index = 0
    while index < len(lines):
        line = lines[index]
        named = re.match(r"\s*- name:\s*(.+?)\s*$", line)
        if named:
            step = named.group(1)
        stripped = line.strip()
        if not stripped.startswith("python3 "):
            index += 1
            continue
        logical = stripped
        while logical.endswith("\\") and index + 1 < len(lines):
            index += 1
            logical = logical[:-1].rstrip() + " " + lines[index].strip()
        index += 1
        for expression, local in _SYNC_SUBSTITUTIONS.items():
            logical = logical.replace(expression, local)
        logical = logical.split(" | ")[0].strip()
        resolved = "${{" not in logical and "$" not in logical.replace("${{", "")
        try:
            tokens = shlex.split(logical)
        except ValueError:
            tokens = logical.split()
            resolved = False
        if len(tokens) < 2 or not tokens[1].endswith(".py"):
            continue
        body = "\n".join(_step_lines(lines, index - 1))
        args = tokens[2:]
        commands.append({
            "step": step,
            "script": tokens[1],
            "args": args if resolved else [],
            "key": " ".join(tokens[1:]) if resolved else logical.split(None, 1)[1],
            "advisory": bool(re.search(r"^\s*continue-on-error:\s*true\s*$", body, re.M)),
            "resolved": resolved,
        })
    return commands


def is_fixture_test(entry: dict[str, Any]) -> bool:
    """A test of a gate script (``test_*.py``, or a script's ``--selftest``), not a gate."""
    return (entry["script"].rsplit("/", 1)[-1].startswith("test_")
            or "--selftest" in entry["argv"])


def sync_parity_manifest(path: pathlib.Path = SYNC_PARITY) -> dict[str, Any]:
    return json.loads(path.read_text(encoding="utf-8"))


def sync_job_entries(
    base: str,
    pr_title: str = "",
    repo: pathlib.Path = REPO_ROOT,
    workflow: pathlib.Path = LANE_WORKFLOW,
    parity: pathlib.Path = SYNC_PARITY,
    changed: list[str] | None = None,
    checks_only: bool = False,
) -> list[dict[str, Any]]:
    """The sync job's commands that gates.sh does not run itself, as entries.

    Read from the workflow file, so each runs with CI's own arguments, with the
    diff base and PR title a local run has in place of the event's. Commands the
    parity manifest lists (``gates_native``: gates.sh runs them in its own
    block; ``ci_only``: CI runner plumbing) are left out. A command under
    ``diff_scoped`` (minutes long, so measured and named there) runs when
    ``changed`` can reach it, as the other source-selftest lanes do; every other
    command runs every time, as in CI. ``checks_only`` (a gate host, which refuses
    local suites) keeps the checks and drops the fixture tests (``test_*.py``
    and ``--selftest`` runs), printing what it dropped.
    """
    manifest = sync_parity_manifest(parity)
    skipped = set(manifest["gates_native"]) | set(manifest["ci_only"])
    entries: list[dict[str, Any]] = []
    seen: set[str] = set()
    for command in sync_job_commands(workflow.read_text(encoding="utf-8")):
        if command["key"] in skipped or command["key"] in seen:
            continue
        seen.add(command["key"])
        if not command["resolved"]:
            raise ManifestError(
                f"{command['key']}: the sync job runs it with an expression a local run "
                "cannot resolve; list it in tools/ci/sync_job_parity.json")
        if not (repo / command["script"]).is_file():
            raise ManifestError(f"{command['key']}: the sync job runs {command['script']}, "
                                "which is not in the checkout")
        args = [a.replace("{base}", base).replace("{pr_title}", pr_title)
                for a in command["args"]]
        entries.append({
            "name": command["key"].replace("{base}", base).replace("{pr_title}", pr_title),
            "argv": ["{repo}/" + command["script"], *args],
            "cwd": "{repo}",
            "timeout": WORKFLOW_TIMEOUT,
            "advisory": command["advisory"],
            "script": command["script"],
        })
    if checks_only:
        fixtures = [e for e in entries if is_fixture_test(e)]
        entries = [e for e in entries if not is_fixture_test(e)]
        if fixtures:
            print(f"source-selftests: NOT CHECKED locally: {len(fixtures)} sync-job fixture "
                  "test(s) (a local suite is refused on this gate host); CI runs them: "
                  + ", ".join(sorted(e["script"].rsplit("/", 1)[-1] for e in fixtures)),
                  flush=True)
    slow = set(manifest.get("diff_scoped", {}))
    # A slow command the source-selftest manifest also registers is run, diff-scoped
    # the same way, by gates.sh's manifest lane; running it here as well would
    # spend its minutes twice.
    owned = set()
    manifest_file = repo / "tools" / "ci" / "source_selftests.json"
    if slow and manifest_file.is_file():
        owned = {pathlib.Path(expand(e["argv"][0], repo)).resolve()
                 for e in load_manifest(manifest_file) if not e.get("raw")}
    entries = [e for e in entries
               if not (e["script"] in slow and (repo / e["script"]).resolve() in owned)]
    if changed is not None and slow:
        lane = LANE_FILES + (
            workflow.resolve().relative_to(repo).as_posix(),
            parity.resolve().relative_to(repo).as_posix(),
        )
        reached = {e["name"] for e in select_for_changes(
            [e for e in entries if e["script"] in slow], changed, repo, lane)}
        for entry in [e for e in entries if e["script"] in slow and e["name"] not in reached]:
            entries.remove(entry)
            print(f"source-selftests: not run, no change reaches it "
                  f"({manifest['diff_scoped'][entry['script']]}): {entry['name']}; "
                  "CI runs it", flush=True)
    return entries


class _ImportClosure:
    """Repo files each script loads, through repo helpers (cached per run)."""

    def __init__(self, repo: pathlib.Path) -> None:
        self.repo = repo
        self._cache: dict[pathlib.Path, set[pathlib.Path]] = {}
        self._modules = None
        try:
            sys.path.insert(0, str(repo / "tools" / "scripts"))
            import gate_python_imports_check as imports
            self._imports = imports
        except ImportError:
            self._imports = None
        finally:
            sys.path.pop(0)

    def of(self, script: pathlib.Path) -> set[pathlib.Path]:
        if self._imports is None:
            return set()
        script = script.resolve()
        if script not in self._cache:
            if self._modules is None:
                try:
                    self._modules = self._imports.tracked_python(self.repo)
                except (OSError, subprocess.SubprocessError):
                    self._modules = {}
            self._cache[script] = self._imports.local_import_closure(
                script, self.repo, self._modules)
        return self._cache[script]


def select_for_changes(
    entries: list[dict[str, Any]],
    changed: list[str],
    repo: pathlib.Path = REPO_ROOT,
    lane_files: tuple[str, ...] = LANE_FILES,
) -> list[dict[str, Any]]:
    """Entries a diff can plausibly break: every entry when the lane itself
    changed, otherwise each entry whose own script changed, that loads a
    changed module through its repo imports, or whose source names a changed
    file. A textual reference is a heuristic that over-selects rather than
    under-selects; the required lane runs all unless the diff is docs-only
    (``impact_scope``).
    """
    if any(path in lane_files for path in changed):
        return list(entries)
    changed_abs = {(repo / path).resolve() for path in changed}
    tokens = set().union(*(change_tokens(path) for path in changed)) if changed else set()
    word = {t: re.compile(r"(?<![A-Za-z0-9_])" + re.escape(t) + r"(?![A-Za-z0-9_])")
            for t in tokens}
    changed_py = {p for p in changed_abs if p.suffix == ".py"}
    closure = _ImportClosure(repo) if changed_py else None
    selected = []
    for entry in entries:
        sources = entry_sources(entry, repo)
        if any(src.resolve() in changed_abs for src in sources):
            selected.append(entry)
            continue
        # A changed module reaches every script that loads it, directly or
        # through a repo helper that imports it in turn.
        if closure is not None and any(closure.of(src) & changed_py for src in sources
                                       if src.suffix == ".py"):
            selected.append(entry)
            continue
        # A checker handed directories scans whatever is in them.
        scanned = [arg.rstrip("/") + "/" for arg in entry["argv"][1:]
                   if not arg.startswith("-") and (repo / arg).is_dir()]
        if any(path.startswith(tuple(scanned)) for path in changed) if scanned else False:
            selected.append(entry)
            continue
        # Declared reads (tools/ci/prepush_triggers.json): files a script reaches
        # through paths it builds at run time, which no rule below can see.
        if any(glob_match(g, path) for g in entry.get("reads") or () for path in changed):
            selected.append(entry)
            continue
        text = ""
        for src in sources:
            try:
                text += src.read_text(encoding="utf-8", errors="replace")
            except OSError:
                pass
        if any(pattern.search(text) for pattern in word.values()):
            selected.append(entry)
            continue
        globs = set(_GLOB_LITERAL.findall(text))
        if globs and any(glob_match(g, path) for g in globs for path in changed):
            selected.append(entry)
            continue
        # A script that walks a directory reads files it never names.
        if _WALKS.search(text):
            walked = [lit.rstrip("/") + "/" for lit in _STRING_LITERAL.findall(text)
                      if lit and lit not in (".", "/") and "/" not in lit[:1]
                      and (repo / lit).is_dir()]
            if walked and any(path.startswith(tuple(walked)) for path in changed):
                selected.append(entry)
    return selected


# A scan of the whole tree reads files it never names, so the textual and
# walked-directory rules above cannot see it. For a docs-only diff an entry
# that scans the tree and mentions documentation at all is selected as well.
_WHOLE_TREE = re.compile(r"ls-files|rglob\(|os\.walk\(|glob\(")
_DOCS_TOKEN = re.compile(r"\.md\b|\bdocs\b|\bplanning\b|markdown", re.IGNORECASE)


def _entry_text(entry: dict[str, Any], repo: pathlib.Path) -> str:
    text = ""
    for src in entry_sources(entry, repo):
        try:
            text += src.read_text(encoding="utf-8", errors="replace")
        except OSError:
            pass
    return text


def select_for_docs_only(
    entries: list[dict[str, Any]], changed: list[str], repo: pathlib.Path = REPO_ROOT,
) -> list[dict[str, Any]]:
    """Entries a documentation-only diff can break.

    ``select_for_changes`` plus every entry that scans the tree and mentions
    documentation (Markdown, ``docs``, ``planning``). Only
    sound for a diff ``classify_changes.impact_class`` calls docs-only: such a
    diff changes no script, module or build input, so an entry can observe it
    only by reading a changed file, and reading needs a name, a walked
    directory or a whole-tree scan.
    """
    picked = {e["name"] for e in select_for_changes(entries, changed, repo)}
    selected = []
    for entry in entries:
        if entry["name"] in picked:
            selected.append(entry)
            continue
        if any(_scans_docs(src) for src in entry_sources(entry, repo)):
            selected.append(entry)
    return selected


def _scans_docs(path: pathlib.Path) -> bool:
    """One executed source both scans the tree and mentions documentation."""
    if path.suffix not in (".py", ".sh", ".mjs", ".js", ""):
        return False
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return True
    return bool(_WHOLE_TREE.search(text) and _DOCS_TOKEN.search(text))


def _load_classifier(repo: pathlib.Path = REPO_ROOT):
    import importlib.util
    path = repo / "tools" / "scripts" / "classify_changes.py"
    spec = importlib.util.spec_from_file_location("classify_changes", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def diff_names(base: str, repo: pathlib.Path = REPO_ROOT) -> list[str] | None:
    """Files changed between the exact ``base`` commit and HEAD; None on error."""
    proc = subprocess.run(
        ["git", "diff", "--no-renames", "--name-only", base, "HEAD"],
        cwd=repo, capture_output=True, text=True, encoding="utf-8", check=False,
    )
    if proc.returncode != 0:
        return None
    return [line.strip() for line in proc.stdout.splitlines() if line.strip()]


def impact_scope(
    entries: list[dict[str, Any]], base: str, repo: pathlib.Path = REPO_ROOT,
    files: list[str] | None = None,
) -> tuple[list[dict[str, Any]], str]:
    """Narrow ``entries`` for a docs-only diff against ``base``; else keep all.

    Fail-closed: an unreadable diff, a classifier error, or any class other
    than docs-only keeps every entry. Returns (entries, impact class).
    """
    try:
        if files is None:
            files = diff_names(base, repo)
        change_class = _load_classifier(repo).impact_class(files)
        if change_class != "docs-only":
            return list(entries), change_class
        return select_for_docs_only(entries, files, repo), change_class
    except Exception as exc:  # noqa: BLE001 - any doubt runs everything
        print(f"source-selftests: impact scope unavailable ({exc}); every entry runs",
              flush=True)
        return list(entries), "code:unknown"


# --------------------------------------------------------------------------
# a ctest label run without ctest (local only)

PR_FAST_MANIFEST = "test/cmake/pr_fast_tests.cmake"
_CMAKE_SOURCE_VARS = ("CMAKE_SOURCE_DIR", "PROJECT_SOURCE_DIR", "PULP_ROOT_DIR")
_CMAKE_ARG = re.compile(r'"((?:[^"\\]|\\.)*)"|([^\s()"]+)')


def _pin_build(value: str, build: pathlib.Path | None) -> str:
    """Keep build-tree paths absolute, so a merge-base re-run reads the same build.

    The base checkout has no build of its own; a registration that reads the
    configured inventory must see the one the branch run saw, or every such
    failure would differ on the base for a reason the branch does not share.
    """
    if build is None:
        return value
    return value.replace(str(build), "\0BUILD\0")


def _unpin_build(value: str, build: pathlib.Path | None) -> str:
    return value.replace("\0BUILD\0", str(build)) if build is not None else value


def _to_repo(value: str, repo: pathlib.Path) -> str:
    root = str(repo)
    return value.replace(root, "{repo}") if root in value else value


def _entry_from_command(name: str, argv: list[str], props: dict[str, Any],
                        repo: pathlib.Path, build: pathlib.Path | None = None) -> dict[str, Any]:
    def portable(value: str) -> str:
        return _unpin_build(_to_repo(_pin_build(value, build), repo), build)

    entry: dict[str, Any] = {"name": name, "raw": True, "argv": [portable(a) for a in argv]}
    if props.get("WORKING_DIRECTORY"):
        entry["cwd"] = portable(str(props["WORKING_DIRECTORY"]))
    if props.get("TIMEOUT"):
        entry["timeout"] = float(props["TIMEOUT"])
    if props.get("PASS_REGULAR_EXPRESSION"):
        value = props["PASS_REGULAR_EXPRESSION"]
        entry["pass_regex"] = value if isinstance(value, list) else str(value).split(";")
    if props.get("SKIP_RETURN_CODE") not in (None, ""):
        entry["skip_return_code"] = int(props["SKIP_RETURN_CODE"])
    if props.get("SKIP_REGULAR_EXPRESSION"):
        value = props["SKIP_REGULAR_EXPRESSION"]
        entry["skip_regex"] = value if isinstance(value, list) else str(value).split(";")
    if str(props.get("WILL_FAIL", "")).upper() in ("1", "ON", "TRUE", "YES"):
        entry["will_fail"] = True
    if props.get("ENVIRONMENT"):
        value = props["ENVIRONMENT"]
        pairs = value if isinstance(value, list) else str(value).split(";")
        entry["env"] = dict(p.split("=", 1) for p in pairs if "=" in p)
    if props.get("LABELS"):
        value = props["LABELS"]
        entry["labels"] = value if isinstance(value, list) else str(value).split(";")
    if props.get("RESOURCE_LOCK"):
        value = props["RESOURCE_LOCK"]
        entry["resource_lock"] = value if isinstance(value, list) else str(value).split(";")
    return entry


GATES_BUILD_DIR_ENV = "PULP_GATES_BUILD_DIR"


def _cmake_generator(build: pathlib.Path) -> str:
    try:
        cache = (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""
    match = re.search(r"^CMAKE_GENERATOR:INTERNAL=(.*)$", cache, re.MULTILINE)
    return match.group(1).strip() if match else ""


def unusable_build_reason(build: pathlib.Path, repo: pathlib.Path = REPO_ROOT) -> str:
    """Why ``build`` cannot supply the current test registrations, or ""."""
    if not (build / "CTestTestfile.cmake").is_file():
        return "not configured for tests"
    generator = _cmake_generator(build)
    if generator != "Ninja":
        return f"generator is {generator or 'unknown'}, not Ninja"
    if build_is_stale(build, repo):
        return "configured before its CMake inputs last changed"
    return ""


CENSUS_FILE = pathlib.Path("docs") / "status" / "consumption-profiles.json"
CENSUS_FACTS = "consumption-census-facts.json"


def census_mismatch(build: pathlib.Path, repo: pathlib.Path = REPO_ROOT,
                    ) -> tuple[str, list[str]] | None:
    """(profile, differences) when ``build`` is not the build the census measured.

    The consumption census records, per profile, the build scope it was
    measured under (tests on, examples off). A local build with the same
    feature switches but another scope gets the census's profile key and a
    different link closure, so its drift checks fail on a pristine main. The
    census itself cannot tell those apart; the lane can, from the recorded
    scope. Returns None when the build matches, or the census does not record
    this build's profile at all (the census then reports that itself).
    """
    facts_path = build / CENSUS_FACTS
    census_path = repo / CENSUS_FILE
    if not facts_path.is_file() or not census_path.is_file():
        return None
    sys.path.insert(0, str(repo / "tools" / "scripts"))
    try:
        import consumption_census as census
        facts = json.loads(facts_path.read_text(encoding="utf-8"))
        document = json.loads(census_path.read_text(encoding="utf-8"))
        key = census.profile_key(facts)
    except Exception:  # noqa: BLE001 - an unreadable census is the census's own verdict
        return None
    finally:
        sys.path.pop(0)
    recorded = document.get("profiles", {}).get(key)
    if not isinstance(recorded, dict):
        return None
    current = facts.get("features", {})
    diffs = [f"{name}={current.get(name, 'unset')} (profile {value})"
             for name, value in sorted(recorded.get("build_scope", {}).items())
             if current.get(name) != value]
    return (key, diffs) if diffs else None


def reads_census_build(entry: dict[str, Any]) -> bool:
    """A test that compares a configured build against the consumption census."""
    argv = entry.get("argv", [])
    return "--build-dir" in argv and any("consumption_census" in a for a in argv)


def set_aside_census_tests(entries: list[dict[str, Any]], build: pathlib.Path,
                           repo: pathlib.Path = REPO_ROOT) -> dict[str, str]:
    """Remove census tests a non-profile build cannot judge; name → why."""
    mismatch = census_mismatch(build, repo)
    if not mismatch:
        return {}
    profile, diffs = mismatch
    why = f"build config ≠ census profile {profile}: {', '.join(diffs)}"
    aside = {e["name"]: why for e in entries if reads_census_build(e)}
    entries[:] = [e for e in entries if e["name"] not in aside]
    return aside


CONFIGURE_ONLY_PREFIX = "build-configure-only."  # tools/scripts/configure_only.py TEMP_PREFIX

# Pulp's own switches that pull a Vellum SDK or adapter into a configure. A tree
# with one ON measures a different link graph than the gate profile (the default
# feature set), so the census and the registrations it yields are not the gate's.
VELLUM_CACHE_OPTION_RE = re.compile(
    r"^(PULP_ENABLE_PULP_VELLUM\w*|PULP_ENABLE_RMLUI_ADAPTER):BOOL=(ON|TRUE|YES|Y|1)\s*$",
    re.MULTILINE)


def vellum_options_on(build: pathlib.Path) -> list[str]:
    """The Vellum-enabling cache options that are ON in ``build`` (sorted)."""
    try:
        text = (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    return sorted({m.group(1) for m in VELLUM_CACHE_OPTION_RE.finditer(text)})


def choose_build_dir(repo: pathlib.Path = REPO_ROOT,
                     env: dict[str, str] | os._Environ[str] = os.environ,
                     ) -> tuple[pathlib.Path | None, str]:
    """The configured build whose registrations the local tier should run.

    PULP_GATES_BUILD_DIR wins when it names a configured build. Otherwise the
    most recently configured `build*` directory in the checkout that uses
    Ninja and was configured after the test manifests last changed; a stale
    Makefiles `build/` beside a current `build-gate` must not win because of
    its name. Returns (None, why) when nothing qualifies.
    """
    declared = env.get(GATES_BUILD_DIR_ENV, "").strip()
    if declared:
        path = pathlib.Path(declared).expanduser()
        path = path if path.is_absolute() else repo / path
        # A configure_only.py tree belongs to one run, which may delete it at
        # any moment (or a later run sweeps it), so an override cannot adopt
        # one either. Judged on the resolved path, so a symlink to one counts.
        if path.resolve().name.startswith(CONFIGURE_ONLY_PREFIX) \
                or path.name.startswith(CONFIGURE_ONLY_PREFIX):
            return None, (f"{GATES_BUILD_DIR_ENV}={declared} is a temporary configure_only.py "
                          f"tree ({CONFIGURE_ONLY_PREFIX}*), which its run may delete")
        if (path / "CTestTestfile.cmake").is_file():
            return path.resolve(), f"from {GATES_BUILD_DIR_ENV}"
        return None, f"{GATES_BUILD_DIR_ENV}={declared} is not a configured build"
    usable, rejected = [], []
    for candidate in sorted(repo.glob("build*")):
        # configure_only.py's temporary trees belong to one live run (or are
        # leftovers it sweeps); another lane must never adopt one.
        if candidate.name.startswith(CONFIGURE_ONLY_PREFIX):
            continue
        if not (candidate / "CMakeCache.txt").is_file():
            continue
        why = unusable_build_reason(candidate, repo)
        vellum = vellum_options_on(candidate)
        if not why and vellum:
            why = (f"Vellum options on ({', '.join(vellum)}); the gate profile is the default "
                   "feature set, so this tree would read as census drift")
        if why:
            rejected.append(f"{candidate.name}: {why}")
        else:
            usable.append(candidate)
    if usable:
        # Prefer a build the consumption census measured (the gate's scope), so
        # its drift checks run instead of being set aside as NOT CHECKED.
        chosen = max(usable, key=lambda d: (census_mismatch(d, repo) is None,
                                            (d / "CTestTestfile.cmake").stat().st_mtime))
        note = f"most recently configured of {len(usable)} usable"
        if census_mismatch(chosen, repo) is None and len(usable) > 1:
            note = f"matches the census profile; newest such of {len(usable)} usable"
        if rejected:
            note += "; passed over " + ", ".join(rejected)
        return chosen.resolve(), note
    return None, ", ".join(rejected) or "no build*/CMakeCache.txt in the checkout"


def cmake_inputs(build: pathlib.Path, repo: pathlib.Path) -> list[pathlib.Path]:
    """The checkout files CMake read to configure ``build`` (a Ninja build).

    Ninja's regeneration rule lists every file whose change re-runs CMake;
    those under the checkout are what a build's registrations and link graph
    were computed from.
    """
    try:
        text = (build / "build.ninja").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    root = str(repo.resolve()) + os.sep
    for line in text.replace("$\n", "").splitlines():
        if line.startswith("build build.ninja") and ": RERUN_CMAKE" in line:
            implicit = line.split(" | ", 1)[1].split(" || ")[0] if " | " in line else ""
            paths = [p.replace("$ ", " ") for p in re.split(r"(?<!\$) ", implicit) if p]
            return [pathlib.Path(p) for p in paths if p.startswith(root)]
    return []


def build_is_stale(build: pathlib.Path, repo: pathlib.Path = REPO_ROOT) -> bool:
    """A build configured before its CMake inputs last changed is stale.

    Its test registrations and link graph describe another tree: a build
    configured from one checkout and read after switching to another reports
    the other tree's census closure (the inspect-protocol 19↔23 flip), and an
    old configure registers an old tier. Every checkout file CMake read counts,
    not only the test manifests.
    """
    stamp = build / "CTestTestfile.cmake"
    if not stamp.is_file():
        return False
    configured = stamp.stat().st_mtime
    inputs = cmake_inputs(build, repo) or [
        repo / "test" / "CMakeLists.txt", *(repo / "test").rglob("*.cmake")]
    return any(m.is_file() and m.stat().st_mtime > configured for m in inputs)


def ctest_label_entries_from_build(
    label: str, build_dir: pathlib.Path, repo: pathlib.Path = REPO_ROOT, ctest: str = "ctest",
) -> list[dict[str, Any]]:
    """Members of ``label`` exactly as the configured build registered them."""
    proc = subprocess.run(
        [ctest, "--test-dir", str(build_dir), "-N", "-L", f"^{label}$", "--show-only=json-v1"],
        capture_output=True, text=True, check=True,
    )
    entries = []
    for test in json.loads(proc.stdout).get("tests", []):
        props = {p["name"]: p["value"] for p in test.get("properties", [])}
        if label not in (props.get("LABELS") or []) or not test.get("command"):
            continue
        entries.append(_entry_from_command(test["name"], test["command"], props, repo, build_dir))
    return entries


DRIFT_FAST_MANIFEST = REPO_ROOT / "tools" / "ci" / "drift_fast.json"


def _drift_fast():
    sys.path.insert(0, str(REPO_ROOT / "tools" / "ci"))
    try:
        import drift_fast
    finally:
        sys.path.pop(0)
    return drift_fast


def drift_fast_entries_from_build(
    build_dir: pathlib.Path, repo: pathlib.Path = REPO_ROOT, ctest: str = "ctest",
) -> tuple[list[dict[str, Any]], dict[str, str]]:
    """The required ``drift-fast`` job's selection, as the configured build registered it.

    The selection (``ctest_labels`` plus ``tests``) is read from
    tools/ci/drift_fast.json and resolved with drift_fast.py's own functions, so
    this runs what the job runs: a listed test the build does not register, and
    one whose command names a build-tree file a configure does not create, come
    back as not checked with the job's own reasons.
    """
    drift = _drift_fast()
    data = drift.load_manifest(repo / "tools" / "ci" / "drift_fast.json")
    problems = drift.manifest_problems(data)
    if problems:
        raise ManifestError("tools/ci/drift_fast.json: " + "; ".join(problems))
    inventory = drift.ctest_inventory(ctest, build_dir)
    selected, missing, empty_labels = drift.select(data, drift.parse_registrations(inventory))
    if empty_labels:
        raise ManifestError("drift-fast label(s) matched no registration: "
                            + ", ".join(empty_labels))
    unbuilt = drift.unbuilt_artifacts(inventory, build_dir)
    not_checked = {name: "not registered in this configuration" for name in missing}
    for name in selected:
        if name in unbuilt:
            not_checked[name] = f"needs a built {unbuilt[name]}"
    by_name = {t["name"]: t for t in inventory.get("tests", [])}
    entries = []
    for name in selected:
        test = by_name[name]
        if name in not_checked or not test.get("command"):
            continue
        props = {p["name"]: p["value"] for p in test.get("properties", [])}
        entries.append(_entry_from_command(name, test["command"], props, repo, build_dir))
    return entries, not_checked


def drift_fast_entries_from_source(
    repo: pathlib.Path = REPO_ROOT,
) -> tuple[list[dict[str, Any]], dict[str, str]]:
    """The same selection read from the CMake manifests, when no build is usable.

    A member whose command needs a value only a configure knows is returned as
    not checked, with why (see ``static_ctest_entries``).
    """
    data = json.loads((repo / "tools" / "ci" / "drift_fast.json").read_text(encoding="utf-8"))
    names = list(pr_fast_names(repo)) if "pr-fast" in data.get("ctest_labels", []) else []
    other = [label for label in data.get("ctest_labels", []) if label != "pr-fast"]
    names += [t["name"] for t in data["tests"] if t["name"] not in names]
    entries, not_checked = static_ctest_entries(names, repo)
    for label in other:
        not_checked[f"label {label}"] = "only the pr-fast label has a source-side member list"
    return entries, not_checked


def _cmake_args(text: str) -> list[str]:
    return [m.group(1) if m.group(1) is not None else m.group(2)
            for m in _CMAKE_ARG.finditer(text)]


def _cmake_calls(source: str, command: str) -> list[list[str]]:
    """Argument lists of every ``command(...)`` call, parentheses balanced."""
    calls = []
    for match in re.finditer(r"(?im)^\s*" + command + r"\s*\(", source):
        # A line comment inside the call is not an argument: its words would
        # shift every later PROPERTIES key/value pair.
        depth, index, quoted, kept = 1, match.end(), False, []
        while index < len(source) and depth:
            char = source[index]
            if char == '"' and source[index - 1] != "\\":
                quoted = not quoted
            elif not quoted and char == "#":
                index = source.find("\n", index)
                if index < 0:
                    break
                continue
            elif not quoted:
                depth += {"(": 1, ")": -1}.get(char, 0)
            if depth:
                kept.append(char)
            index += 1
        calls.append(_cmake_args("".join(kept)))
    return calls


def ctest_label_entries_from_source(
    label: str, repo: pathlib.Path = REPO_ROOT,
) -> tuple[list[dict[str, Any]], dict[str, str]]:
    """Members of the ``pr-fast`` tier read from the CMake manifests.

    Used when no configured build exists. A member whose command needs a
    value only a configure knows (the build directory, a generator
    expression) cannot run here and is returned as not checked, with why.
    """
    if label != "pr-fast":
        raise ValueError("only the pr-fast tier has a source-side member list")
    return static_ctest_entries(pr_fast_names(repo), repo)


def pr_fast_names(repo: pathlib.Path = REPO_ROOT) -> list[str]:
    manifest = (repo / PR_FAST_MANIFEST).read_text(encoding="utf-8")
    listed = re.search(r"set\(PULP_PR_FAST_TESTS(.*?)\n\)", manifest, re.S)
    return _cmake_args(re.sub(r"#[^\n]*", "", listed.group(1))) if listed else []


def static_ctest_entries(
    names: list[str] | None, repo: pathlib.Path = REPO_ROOT,
) -> tuple[list[dict[str, Any]], dict[str, str]]:
    """Registrations read from test/**/*.cmake; every one when ``names`` is None."""
    sources = [repo / "test" / "CMakeLists.txt", *sorted((repo / "test").rglob("*.cmake"))]
    commands: dict[str, list[str]] = {}
    props: dict[str, dict[str, Any]] = {}
    for source in sources:
        if not source.is_file():
            continue
        # test/CMakeLists.txt include()s these manifests, so the current source
        # directory is test/ while the list directory is the manifest's own.
        text = (source.read_text(encoding="utf-8", errors="replace")
                .replace("${CMAKE_CURRENT_SOURCE_DIR}", str(repo / "test"))
                .replace("${CMAKE_CURRENT_LIST_DIR}", str(source.parent)))
        _collect_tests(text, commands, props)
    substitutions = {"Python3_EXECUTABLE": sys.executable, "CMAKE_CTEST_COMMAND": "ctest",
                     "CMAKE_COMMAND": "cmake", **{v: str(repo) for v in _CMAKE_SOURCE_VARS}}
    return _resolve_members(names, commands, props, substitutions, repo)


def _collect_tests(text: str, commands: dict[str, list[str]],
                   props: dict[str, dict[str, Any]]) -> None:
    for args in _cmake_calls(text, "add_test"):
        if len(args) >= 4 and args[0] == "NAME" and args[2] == "COMMAND":
            argv, rest = [], args[3:]
            while rest and rest[0] not in ("WORKING_DIRECTORY", "CONFIGURATIONS",
                                          "COMMAND_EXPAND_LISTS"):
                argv.append(rest.pop(0))
            if rest[:1] == ["WORKING_DIRECTORY"] and len(rest) > 1:
                props.setdefault(args[1], {})["WORKING_DIRECTORY"] = rest[1]
            commands[args[1]] = argv
    for args in _cmake_calls(text, "set_tests_properties"):
        if "PROPERTIES" not in args:
            continue
        at = args.index("PROPERTIES")
        pairs = args[at + 1:]
        for test in args[:at]:
            for key, value in zip(pairs[0::2], pairs[1::2]):
                props.setdefault(test, {})[key] = value


def _resolve_members(names, commands, props, substitutions, repo):
    entries, not_checked = [], {}
    for name in (names if names is not None else sorted(commands)):
        if name not in commands:
            not_checked[name] = "no add_test registration found in test/**/*.cmake"
            continue
        argv = []
        for arg in commands[name]:
            for var, value in substitutions.items():
                arg = arg.replace("${" + var + "}", value)
            argv.append(arg)
        unresolved = sorted({m for a in argv for m in re.findall(r"\$[{<][^}>]*[}>]", a)})
        if unresolved:
            not_checked[name] = "needs a configured build (" + ", ".join(unresolved) + ")"
            continue
        member_props = {k: v for k, v in props.get(name, {}).items()}
        if "WORKING_DIRECTORY" in member_props:
            wd = member_props["WORKING_DIRECTORY"]
            for var in _CMAKE_SOURCE_VARS:
                wd = wd.replace("${" + var + "}", str(repo))
            if "${" in wd:
                member_props.pop("WORKING_DIRECTORY")
            else:
                member_props["WORKING_DIRECTORY"] = wd
        # ENVIRONMENT names the checkout the same way (PYTHONPATH=${CMAKE_SOURCE_DIR}); left
        # literal it breaks any suite that imports from the repo root. `{repo}` is expanded
        # at run time, so a base re-run points at the base checkout.
        if member_props.get("ENVIRONMENT"):
            def _in_repo(text: str) -> str:
                for var in _CMAKE_SOURCE_VARS:
                    text = text.replace("${" + var + "}", "{repo}")
                return text
            env_value = member_props["ENVIRONMENT"]
            member_props["ENVIRONMENT"] = ([_in_repo(v) for v in env_value] if isinstance(env_value, list)
                                           else _in_repo(str(env_value)))
        # A TIMEOUT computed at configure time (pulp_scaled_test_timeout's
        # output variable) has no value here; ctest's default stands in.
        if "${" in str(member_props.get("TIMEOUT", "")):
            member_props.pop("TIMEOUT")
        entries.append(_entry_from_command(name, argv, member_props, repo))
    return entries, not_checked


def shared_host_labels() -> frozenset[str]:
    """The labels the required `macos` gate leaves out (ctest_gate_args.SHARED_HOST_LABEL_EXCLUDE):
    timing, performance and hardware-evidence tests that measure runner load."""
    sys.path.insert(0, str(REPO_ROOT / "tools" / "ci"))
    import ctest_gate_args  # noqa: PLC0415

    return frozenset(ctest_gate_args.SHARED_HOST_LABEL_EXCLUDE.split("|"))


def python_ctest_entries(repo: pathlib.Path = REPO_ROOT,
                         exclude_labels: frozenset[str] = frozenset()) -> list[dict[str, Any]]:
    """Every registered ctest that hands a checkout Python script to Python.

    The pr-fast tier and the source-selftest manifest are left out: gates.sh
    runs those through their own lanes.
    """
    entries, _ = static_ctest_entries(None, repo)
    skip = set(pr_fast_names(repo))
    manifest_scripts = {
        pathlib.Path(expand(e["argv"][0], repo)).resolve()
        for e in load_manifest(repo / "tools" / "ci" / "source_selftests.json")
    }
    python = []
    for entry in entries:
        argv = entry["argv"]
        if entry["name"] in skip or len(argv) < 2 or "ython" not in pathlib.Path(argv[0]).name:
            continue
        if not (argv[1].startswith("{repo}/") and argv[1].endswith(".py")):
            continue
        if pathlib.Path(expand(argv[1], repo)).resolve() in manifest_scripts:
            continue
        if exclude_labels & set(entry.get("labels", [])):
            continue
        python.append(entry)
    return python


# --------------------------------------------------------------------------
# failures that are already on the base (local only)

_FAILING_TEST = re.compile(
    r"^(?:FAIL|ERROR): (\S+) \(([^)]+)\)\s*$"      # unittest
    r"|^FAILED (\S+)"                               # pytest -q summary
    r"|^FAIL: (.+)$",                               # plain FAIL: <what>
    re.MULTILINE,
)


def failing_test_names(output: str) -> set[str]:
    """Names of the individual failing tests a suite's output reports."""
    names = set()
    for match in _FAILING_TEST.finditer(output or ""):
        name = match.group(2) or match.group(1) or match.group(3) or match.group(4)
        if name:
            names.add(name.strip())
    return names


_TIMINGS = re.compile(r"\d+(?:\.\d+)?\s*(?:s|sec|seconds|ms)\b")


def _normalized_failure(output: str, *roots: str) -> str:
    text = output or ""
    for root in roots:
        if root:
            text = text.replace(root, "<repo>")
    return _TIMINGS.sub("<t>", text).strip()


def base_verdict(branch: dict[str, Any], base: dict[str, Any] | None,
                 branch_root: str = "", base_root: str = "") -> tuple[bool, str]:
    """Whether a branch failure is fully explained by the base failing too.

    Pre-existing when the base run also failed and every failing test the
    branch reports also fails on the base, or, for a suite whose failures
    cannot be named, when both runs failed with the same output (checkout
    paths and timings aside). A timeout, a suite the base cannot run, or a
    differing unnamed failure is not provably pre-existing, so it keeps failing.
    A timeout the base does not share names no cause: the base's files were
    written moments before its run and are still in memory, so a slow disk
    looks the same as a slow branch.
    """
    if base is None:
        return False, "the suite does not exist on the base"
    branch_timeout = branch.get("returncode") is None
    cap = float(branch.get("timeout") or DEFAULT_TIMEOUT)
    base_seconds = float(base.get("seconds") or 0.0)
    if branch_timeout and base_seconds >= cap * 0.8:
        return False, (f"load timeout: the base also used {base_seconds:.2f}s of its "
                       f"{cap:g}s cap")
    if branch_timeout and base["returncode"] == 0:
        return False, (f"unexplained timeout: over its {cap:g}s cap here, {base_seconds:.2f}s on the base, "
                       "whose freshly written files were likely still in memory; a slow disk or a busy host "
                       "can cause this as well as the branch")
    if base["returncode"] == 0:
        return False, "passes on the base"
    if branch["returncode"] is None or base["returncode"] is None:
        return False, "timed out, so its failures cannot be compared"
    branch_names = failing_test_names(branch.get("output", ""))
    base_names = failing_test_names(base.get("output", ""))
    if not branch_names:
        if base_names or not branch.get("output"):
            return False, "its failing tests could not be named, so they cannot be compared"
        # The base run can print the branch's root too: a build tree is shared.
        if (_normalized_failure(branch["output"], branch_root)
                == _normalized_failure(base.get("output", ""), base_root, branch_root)):
            return True, "fails with the same output on the base"
        return False, "its failing tests could not be named and its output differs on the base"
    new = sorted(branch_names - base_names)
    if new:
        return False, "new failures on this branch: " + ", ".join(new)
    return True, f"{len(branch_names)} failing test(s), all failing on the base too"


@contextlib.contextmanager
def base_checkout(ref: str, repo: pathlib.Path = REPO_ROOT) -> Iterator[pathlib.Path]:
    """A throwaway detached checkout of the merge-base with ``ref``."""
    merge_base = subprocess.run(
        ["git", "merge-base", ref, "HEAD"], cwd=repo,
        capture_output=True, text=True, check=True,
    ).stdout.strip()
    # Beside the checkout, not in a temp directory: suites that drive
    # governed-build.sh or the root configure refuse a temporary checkout, and
    # would then fail on the base for a reason the branch does not share.
    holder = pathlib.Path(tempfile.mkdtemp(prefix=".source-selftests-base-", dir=repo.parent))
    checkout = holder / "base"
    # A TERM or HUP (a wall-time cap, a closed terminal) would otherwise skip the
    # cleanup below and leave a registered worktree and a full checkout behind.
    previous: dict[int, Any] = {}

    def _exit_on_signal(signum: int, _frame: Any) -> None:
        raise SystemExit(128 + signum)

    for sig in (signal.SIGTERM, signal.SIGHUP):
        try:
            previous[sig] = signal.signal(sig, _exit_on_signal)
        except ValueError:  # not the main thread
            break
    try:
        subprocess.run(
            ["git", "worktree", "add", "--quiet", "--detach", str(checkout), merge_base],
            cwd=repo, capture_output=True, text=True, encoding="utf-8", check=True,
        )
        yield checkout
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)
        subprocess.run(["git", "worktree", "remove", "--force", str(checkout)],
                       cwd=repo, capture_output=True, text=True, check=False)
        shutil.rmtree(holder, ignore_errors=True)
        subprocess.run(["git", "worktree", "prune"], cwd=repo, capture_output=True, text=True, encoding="utf-8",
                       check=False)


def rerun_on_base(
    failed: list[dict[str, Any]], entries: list[dict[str, Any]], ref: str,
    *, jobs: int = 0, repo: pathlib.Path = REPO_ROOT,
) -> dict[str, tuple[bool, str]]:
    """Re-run each failed entry against the merge-base and judge it."""
    by_name = {e["name"]: e for e in entries}
    verdicts: dict[str, tuple[bool, str]] = {}
    with base_checkout(ref, repo) as base:
        runnable = [by_name[r["name"]] for r in failed
                    if all(src.is_file() for src in entry_sources(by_name[r["name"]], base))]
        base_results = {r["name"]: r for r in
                        run(runnable, repo=base, jobs=jobs, stream=io.StringIO())}
    for res in failed:
        verdicts[res["name"]] = base_verdict(
            res, base_results.get(res["name"]), str(repo), str(base))
    return verdicts


# --------------------------------------------------------------------------
# check


def _props(test: dict[str, Any]) -> dict[str, Any]:
    return {p["name"]: p["value"] for p in test.get("properties", [])}


def _as_list(value: Any) -> list[str]:
    if value is None:
        return []
    if isinstance(value, list):
        return [str(v) for v in value]
    return [str(value)]


def check(
    entries: list[dict[str, Any]],
    inventory: dict[str, Any],
    *,
    repo: pathlib.Path,
    build_dir: pathlib.Path,
    require_all: bool,
    gate_label_excludes: dict[str, str],
    lane_workflow_text: str,
    shard_plan: tuple[tuple[str, ...], ...] = EXCLUSIVE_SHARD_PLAN,
) -> list[str]:
    """Every way the two lanes could disagree, as a list of error strings."""
    errors: list[str] = []
    by_name = {e["name"]: e for e in entries}
    registered: dict[str, dict[str, Any]] = {}
    for test in inventory.get("tests", []):
        registered.setdefault(test["name"], test)

    for name, test in sorted(registered.items()):
        labels = set(_as_list(_props(test).get("LABELS")))
        if LABEL in labels and name not in by_name:
            errors.append(
                f"{name}: carries the {LABEL} label but is not in "
                f"{MANIFEST.relative_to(REPO_ROOT)}, so neither lane runs it"
            )

    build = str(build_dir.resolve())
    for name, entry in sorted(by_name.items()):
        errors.extend(portability_errors(entry, repo))
        test = registered.get(name)
        if test is None:
            if require_all:
                errors.append(f"{name}: listed in the manifest but not registered")
            continue
        props = _props(test)
        labels = set(_as_list(props.get("LABELS")))
        if LABEL not in labels:
            errors.append(f"{name}: registered without the {LABEL} label")
        bad = sorted(labels & INCOMPATIBLE_LABELS)
        if bad:
            errors.append(f"{name}: carries {bad}; it cannot move to the source lane")
        extra = sorted(set(props) - ALLOWED_PROPERTIES)
        if extra:
            errors.append(
                f"{name}: sets {extra}, which the source lane does not reproduce"
            )
        command = [str(c) for c in (test.get("command") or [])]
        if not command or not PYTHON_BASENAME.match(os.path.basename(command[0])):
            errors.append(f"{name}: registered command is not a Python interpreter")
            continue
        registered_argv = [contract(a, repo) for a in command[1:]]
        if registered_argv != entry["argv"]:
            errors.append(
                f"{name}: manifest argv {entry['argv']} does not match the "
                f"registered command {registered_argv}; rerun "
                "`tools/ci/source_selftests.py write`"
            )
        for arg in command[1:]:
            if build in arg:
                errors.append(f"{name}: argument reaches the build tree: {arg}")
            elif re.search(r"(^|=)/", contract(arg, repo)):
                errors.append(
                    f"{name}: argument names a path outside the checkout: {arg}"
                )
        cwd = str(props.get("WORKING_DIRECTORY") or "")
        want_cwd = entry.get("cwd")
        if cwd and not cwd.startswith(build):
            if contract(cwd, repo) != want_cwd:
                errors.append(f"{name}: WORKING_DIRECTORY {cwd} != manifest {want_cwd}")
        elif want_cwd:
            errors.append(f"{name}: manifest sets cwd {want_cwd}, registration does not")
        env = {}
        for item in _as_list(props.get("ENVIRONMENT")):
            key, _, value = item.partition("=")
            env[key] = contract(value, repo)
        if env != (entry.get("env") or {}):
            errors.append(f"{name}: ENVIRONMENT differs from the manifest")
        timeout = props.get("TIMEOUT")
        want_timeout = entry.get("timeout")
        if (float(timeout) if timeout else None) != (
            float(want_timeout) if want_timeout else None
        ):
            errors.append(f"{name}: TIMEOUT {timeout} != manifest {want_timeout}")
        if sorted(_as_list(props.get("RESOURCE_LOCK"))) != sorted(
            entry.get("resource_lock") or []
        ):
            errors.append(f"{name}: RESOURCE_LOCK differs from the manifest")
        if int(props.get("PROCESSORS") or 1) != int(entry.get("processors") or 1):
            errors.append(f"{name}: PROCESSORS differs from the manifest")

    for event, value in sorted(gate_label_excludes.items()):
        if LABEL not in value.split("|"):
            errors.append(
                f"gate event {event} does not exclude {LABEL}; the moved tests "
                "would run twice (harmless) but the wiring has drifted"
            )
    errors.extend(wiring_errors(lane_workflow_text))
    errors.extend(part_errors(entries, plan=shard_plan))
    return errors


def _inventory(build_dir: pathlib.Path, ctest: str) -> dict[str, Any]:
    proc = subprocess.run(
        [ctest, "--show-only=json-v1", "--test-dir", str(build_dir)],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise SystemExit(f"ctest listing failed: {proc.stderr.strip()}")
    return json.loads(proc.stdout)


def _gate_label_excludes() -> dict[str, str]:
    sys.path.insert(0, str(REPO_ROOT / "tools" / "ci"))
    import ctest_gate_args  # noqa: E402

    return {
        event: ctest_gate_args.label_exclude(event, "macOS")
        for event in sorted(ctest_gate_args.GATE_EVENTS)
    }


# --------------------------------------------------------------------------
# write


def entry_from_registration(test: dict[str, Any], repo: pathlib.Path, build: str) -> dict[str, Any]:
    props = _props(test)
    entry: dict[str, Any] = {
        "name": test["name"],
        "argv": [contract(str(a), repo) for a in test["command"][1:]],
    }
    cwd = str(props.get("WORKING_DIRECTORY") or "")
    if cwd and not cwd.startswith(build):
        entry["cwd"] = contract(cwd, repo)
    env = {}
    for item in _as_list(props.get("ENVIRONMENT")):
        key, _, value = item.partition("=")
        env[key] = contract(value, repo)
    if env:
        entry["env"] = env
    if props.get("TIMEOUT"):
        entry["timeout"] = float(props["TIMEOUT"])
    if props.get("RESOURCE_LOCK"):
        entry["resource_lock"] = sorted(_as_list(props["RESOURCE_LOCK"]))
    if int(props.get("PROCESSORS") or 1) > 1:
        entry["processors"] = int(props["PROCESSORS"])
    return entry


# --------------------------------------------------------------------------


def _time_limit_scale(text: str) -> float:
    value = float(text)
    if not 1.0 <= value <= 10.0:
        raise argparse.ArgumentTypeError("must be between 1 and 10")
    return value


def _run_and_report(args: argparse.Namespace, parser: argparse.ArgumentParser,
                    entries: list[dict[str, Any]], start: float) -> int:
    if getattr(args, "no_compile", False):
        for name, why in sorted(drop_compiling(entries).items()):
            print(f"source-selftests: NOT CHECKED locally: {name} (it {why}, which a gate host "
                  "refuses); CI runs it", flush=True)
        if not entries:
            return 0
    scale = getattr(args, "time_limit_scale", 1.0)
    if scale != 1.0:
        # The base rerun takes the same entries, so both sides get the same limits.
        entries = [{**e, "timeout": float(e.get("timeout") or DEFAULT_TIMEOUT) * scale}
                   for e in entries]
    results = run(entries, jobs=args.jobs)
    failed = [r for r in results if r["returncode"] != 0]
    # A step CI marks continue-on-error reports here too, and cannot fail the run.
    advisory = {e["name"] for e in entries if e.get("advisory")}
    advisory_failed = [r for r in failed if r["name"] in advisory]
    for res in advisory_failed:
        print(f"source-selftests: ADVISORY (CI continues on error): {res['name']} "
              f"exit {res['returncode']}\n{(res.get('output') or '')[-2000:]}", flush=True)
    failed = [r for r in failed if r["name"] not in advisory]
    preexisting: list[str] = []
    if failed and args.label_base_failures:
        if not args.changed_from:
            parser.error("--label-base-failures needs --changed-from BASE")
        verdicts = rerun_on_base(failed, entries, args.changed_from, jobs=args.jobs)
        for res in failed:
            on_base, why = verdicts[res["name"]]
            if on_base:
                preexisting.append(res["name"])
                print(f"source-selftests: PRE-EXISTING ON BASE: {res['name']} fails on "
                      f"{args.changed_from} too — not caused by this branch ({why})",
                      flush=True)
            elif why.startswith("load timeout:"):
                print(f"source-selftests: LOAD TIMEOUT: {res['name']} ({why})",
                      flush=True)
            elif why.startswith("unexplained timeout:"):
                print(f"source-selftests: TIMEOUT, CAUSE NOT KNOWN: {res['name']} ({why})",
                      flush=True)
            else:
                print(f"source-selftests: CAUSED BY THIS BRANCH: {res['name']} ({why})",
                      flush=True)
    caused = [r for r in failed if r["name"] not in preexisting]
    for res in caused:
        print(f"\n===== {res['name']} (exit {res['returncode']}) =====")
        print(res.get("output", "")[-6000:])
    skipped = [r for r in results if r["returncode"] == 0 and r.get("skipped")]
    passed = len(results) - len(failed) - len(advisory_failed) - len(skipped)
    print(
        f"\nsource-selftests: {passed} passed, {len(skipped)} skipped, "
        f"{len(caused)} failed, {len(preexisting)} pre-existing on base, "
        f"out of {len(results)} in {time.monotonic() - start:.1f}s"
        + (f" ({len(advisory_failed)} advisory failure(s) reported above)"
           if advisory_failed else "")
    )
    if results and passed == 0 and not failed and not advisory_failed:
        # Every selected entry skipped: nothing was executed, so the lane has
        # no evidence either way and must not report green.
        print("source-selftests: every selected entry skipped; nothing was executed",
              flush=True)
        return 1
    return 1 if caused or len(results) != len(entries) else 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    p_run = sub.add_parser("run", help="execute every manifest entry")
    p_run.add_argument("--manifest", type=pathlib.Path, default=MANIFEST)
    p_run.add_argument("--jobs", type=int, default=0)
    p_run.add_argument(
        "--min-count",
        type=int,
        default=1,
        help="fail when the manifest lists fewer entries (a shrunken lane)",
    )
    p_run.add_argument(
        "--part",
        choices=("all", SHARED_PART, EXCLUSIVE_PART),
        default="all",
        help="run one part of the manifest's split across the required lane's "
        "jobs (see lane_parts); --min-count still counts the whole manifest",
    )
    p_run.add_argument(
        "--shard",
        metavar="I/N",
        help="with --part exclusive: which exclusive shard to run",
    )
    p_run.add_argument(
        "--workflow",
        type=pathlib.Path,
        help="run the repo Python scripts a workflow file invokes instead of the "
        "manifest (e.g. .github/workflows/workflow-lint.yml)",
    )
    p_run.add_argument(
        "--sync-job",
        metavar="BASE",
        help="run every command of the required sync job in version-skill-check.yml "
        "that gates.sh does not run itself (tools/ci/sync_job_parity.json), with "
        "CI's arguments and BASE as the diff base. Not diff-scoped: CI runs them all",
    )
    p_run.add_argument(
        "--sync-job-checks-only",
        action="store_true",
        help="with --sync-job: skip the fixture tests (test_*.py, --selftest) and say so; "
        "for a gate host, which refuses local suites but keeps the cheap checks",
    )
    p_run.add_argument(
        "--pr-title",
        default=None,
        help="with --sync-job: the PR title (default $GITHUB_PR_TITLE)",
    )
    p_run.add_argument(
        "--ctest-label",
        metavar="LABEL",
        help="run the members of a ctest label (e.g. pr-fast) instead of the "
        "manifest: from --build-dir's registrations when it is configured, "
        "otherwise from the CMake manifests. The whole tier runs; it is not "
        "diff-scoped",
    )
    p_run.add_argument(
        "--drift-fast",
        action="store_true",
        help="run the required drift-fast job's selection (tools/ci/drift_fast.json: "
        "its ctest labels plus its named tests) instead of the manifest, resolved "
        "like --ctest-label; a superset of --ctest-label pr-fast. Takes --build-dir",
    )
    p_run.add_argument("--build-dir", type=pathlib.Path)
    p_run.add_argument(
        "--shared-host-labels",
        action="store_true",
        help="with --ctest-python, leave out the tests carrying a label the required macos gate "
        "excludes (validation, slow, performance, bench, quality-lab, gpu-proof): load-sensitive "
        "timing tests that must not decide a gate-host run",
    )
    p_run.add_argument(
        "--time-limit-scale",
        type=_time_limit_scale,
        default=1.0,
        metavar="N",
        help="multiply every suite's time limit by N (at least 1). The limits are sized for a CI "
        "runner; a gate host runs the suites at nice 19 beside VMs",
    )
    p_run.add_argument(
        "--no-compile",
        action="store_true",
        help="leave out the suites that configure or compile something and list them NOT CHECKED "
        "(a gate host that serves the required gate passes this)",
    )
    p_run.add_argument(
        "--ctest-python",
        action="store_true",
        help="run the registered ctests that execute a checkout Python script "
        "(outside the pr-fast tier and this manifest), scoped by --changed-from",
    )
    p_run.add_argument(
        "--label-base-failures",
        action="store_true",
        help="re-run failed entries on the merge-base with --changed-from; a "
        "failure whose failing tests all fail there too is reported as "
        "pre-existing and does not fail the run",
    )
    p_run.add_argument(
        "--changed-from",
        metavar="BASE",
        help="run only entries a diff against BASE can plausibly break (local "
        "pre-push use; the required lane uses --impact-scope)",
    )
    p_run.add_argument(
        "--impact-scope",
        metavar="BASE",
        help="when the diff from the exact BASE commit to HEAD is docs-only "
        "(tools/scripts/classify_changes.py impact_class), run only the entries "
        "that diff can reach; any other class runs every entry. Composes with "
        "--part/--shard",
    )
    p_check = sub.add_parser("check", help="verify manifest, labels and wiring")
    p_check.add_argument("--manifest", type=pathlib.Path, default=MANIFEST)
    p_check.add_argument("--build-dir", type=pathlib.Path, required=True)
    p_check.add_argument("--ctest", default="ctest")
    p_check.add_argument("--require-all", action="store_true")
    p_write = sub.add_parser(
        "write", help="refresh manifest commands from a configured build tree"
    )
    p_write.add_argument("--manifest", type=pathlib.Path, default=MANIFEST)
    p_write.add_argument("--build-dir", type=pathlib.Path, required=True)
    p_write.add_argument("--ctest", default="ctest")
    p_write.add_argument("--add", nargs="*", default=[], help="test names to add")
    args = parser.parse_args(argv)

    if args.cmd == "run":
        if args.ctest_label or args.drift_fast:
            tier = args.ctest_label or "drift-fast"
            build = args.build_dir
            if build is not None and str(build) == "auto":
                build, why = choose_build_dir()
                if build is None:
                    print(f"source-selftests: NO USABLE BUILD: {why}; members that need a "
                          "configured build are not checked", flush=True)
                else:
                    print(f"source-selftests: build dir: {build} ({why})", flush=True)
            stale = build is not None and build_is_stale(build)
            if stale:
                print(f"source-selftests: {build} was configured before its CMake inputs "
                      "last changed; reading the members from the manifests instead", flush=True)
            if build and not stale and (build / "CTestTestfile.cmake").is_file():
                if args.drift_fast:
                    entries, not_checked = drift_fast_entries_from_build(build.resolve())
                    for name, why in sorted(not_checked.items()):
                        print(f"source-selftests: NOT CHECKED locally: {name} ({why})",
                              flush=True)
                else:
                    entries = ctest_label_entries_from_build(args.ctest_label, build.resolve())
                origin = f"the configured build {build}"
                for name, why in set_aside_census_tests(entries, build).items():
                    print(f"source-selftests: NOT CHECKED locally: {name} ({why})", flush=True)
            else:
                if args.drift_fast:
                    entries, not_checked = drift_fast_entries_from_source()
                else:
                    entries, not_checked = ctest_label_entries_from_source(args.ctest_label)
                origin = "the CMake manifests"
                for name, why in sorted(not_checked.items()):
                    print(f"source-selftests: NOT CHECKED locally: {name} ({why})", flush=True)
            print(f"source-selftests: {len(entries)} {tier} member(s) from {origin}",
                  flush=True)
            if not entries:
                print("source-selftests: the tier resolved to no runnable member; the "
                      "instrument is pointed at the wrong place", file=sys.stderr)
                return 2
            return _run_and_report(args, parser, entries, time.monotonic())
        if args.sync_job:
            if args.workflow or args.ctest_python or args.changed_from or args.impact_scope \
                    or args.part != "all":
                parser.error("--sync-job takes no other selector; CI runs every command")
            entries = sync_job_entries(
                args.sync_job,
                args.pr_title if args.pr_title is not None
                else os.environ.get("GITHUB_PR_TITLE", ""),
                changed=changed_paths(args.sync_job),
                checks_only=args.sync_job_checks_only)
            print(f"source-selftests: {len(entries)} sync-job command(s) read from "
                  f"{LANE_WORKFLOW.relative_to(REPO_ROOT)}", flush=True)
        elif args.ctest_python:
            exclude = shared_host_labels() if args.shared_host_labels else frozenset()
            entries = python_ctest_entries(exclude_labels=exclude)
            if exclude:
                left = len(python_ctest_entries())
                print(f"source-selftests: {left - len(entries)} of {left} ctest-registered Python "
                      f"test(s) carry a label ({'|'.join(sorted(exclude))}) the required gate leaves "
                      "out, so they are not run here either", flush=True)
        else:
            entries = (workflow_entries(args.workflow.resolve()) if args.workflow
                       else load_manifest(args.manifest))
        if len(entries) < args.min_count:
            print(
                f"source-selftests: manifest lists {len(entries)} entries, "
                f"fewer than --min-count {args.min_count}",
                file=sys.stderr,
            )
            return 1
        if args.impact_scope and (args.workflow or args.ctest_python or args.changed_from):
            parser.error("--impact-scope selects from the manifest; it takes no other selector")
        if args.part != "all" or args.shard:
            if args.workflow or args.ctest_python or args.changed_from:
                parser.error("--part/--shard split the manifest; they take no other selector")
            total = len(entries)
            try:
                entries = select_part(entries, args.part, args.shard)
            except ValueError as exc:
                parser.error(str(exc))
            label = args.part + (f" {args.shard}" if args.shard else "")
            print(f"source-selftests: lane part {label}: {len(entries)} of {total} entries",
                  flush=True)
            if not entries:
                print(f"source-selftests: lane part {label} is empty; the split no longer "
                      "matches the workflow", file=sys.stderr)
                return 1
        if args.impact_scope:
            total = len(entries)
            entries, change_class = impact_scope(entries, args.impact_scope)
            print(f"source-selftests: impact class {change_class} against "
                  f"{args.impact_scope}: {len(entries)} of {total} entries run", flush=True)
            if not entries:
                print("source-selftests: no entry can read a file this docs-only diff "
                      "changes; main pushes and the nightly run every entry", flush=True)
                return 0
        if args.workflow or args.ctest_python:
            for entry in [e for e in entries if e["name"] in WORKFLOW_LOCAL_SKIPS]:
                entries.remove(entry)
                if not args.changed_from or entry in select_for_changes(
                        [entry], changed_paths(args.changed_from)):
                    print(f"source-selftests: NOT CHECKED locally: {entry['name']} "
                          f"({WORKFLOW_LOCAL_SKIPS[entry['name']]}); CI runs it", flush=True)
        if args.changed_from:
            total = len(entries)
            lane_files = LANE_FILES
            if args.workflow:
                lane_files += (args.workflow.resolve().relative_to(REPO_ROOT).as_posix(),)
            entries = select_for_changes(
                entries, changed_paths(args.changed_from), lane_files=lane_files)
            print(
                f"source-selftests: {len(entries)} of {total} entries selected "
                f"by the diff against {args.changed_from}",
                flush=True,
            )
            if not entries:
                return 0
        return _run_and_report(args, parser, entries, time.monotonic())

    repo = REPO_ROOT
    build_dir = args.build_dir.resolve()
    inventory = _inventory(build_dir, args.ctest)
    if args.cmd == "check":
        entries = load_manifest(args.manifest)
        errors = check(
            entries,
            inventory,
            repo=repo,
            build_dir=build_dir,
            require_all=args.require_all,
            gate_label_excludes=_gate_label_excludes(),
            lane_workflow_text=LANE_WORKFLOW.read_text(encoding="utf-8"),
        )
        for err in errors:
            print(f"source-selftests: {err}", file=sys.stderr)
        if not errors:
            print(f"source-selftests: ok ({len(entries)} entries, both lanes wired)")
        return 1 if errors else 0

    # write
    data = json.loads(args.manifest.read_text(encoding="utf-8"))
    names = [e["name"] for e in data["tests"]] + list(args.add)
    registered = {t["name"]: t for t in inventory.get("tests", [])}
    missing = [n for n in names if n not in registered]
    if missing:
        print(f"source-selftests: not registered here: {missing}", file=sys.stderr)
        return 1
    data["tests"] = [
        entry_from_registration(registered[n], repo, str(build_dir))
        for n in sorted(set(names))
    ]
    args.manifest.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    print(f"source-selftests: wrote {len(data['tests'])} entries")
    return 0


if __name__ == "__main__":
    sys.exit(main())
