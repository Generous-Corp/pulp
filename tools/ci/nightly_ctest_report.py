#!/usr/bin/env python3
"""Decide and describe the outcome of the nightly full build.

The nightly's job result is gated on the BUILD (a test target that does not
compile is the failure it was added to catch) and on its ctest step, the one
full-suite pass over every label the per-PR gate excludes. A ctest step that
never finished is therefore not a pass: the net did not run. That used to
surface only as a run the stale-run reaper cancelled, which reads as
"cancelled" rather than as a named cause. This module turns the build/ctest
step results plus the ctest log into one verdict and one summary that the
tracking issue carries:

* ``result`` is ``success`` or ``failure``. A failed build, a ctest step that
  produced no verdict (killed by a step timeout or a cancel), or a failing test
  that ``nightly_known_failures.json`` does not excuse is a failure. A listed
  test is excused until its entry's ``until`` date, inclusive; an entry lasts
  14 days at most. A run in which no test passed or failed is not a pass.
* ``summary`` — how many tests finished, which ones failed or timed out, and,
  for an incomplete run, which tests were still running when it stopped.

The suite runs as ctest shards on separate runners. ``decide`` takes one
``--build``/``--test`` pair per shard, in shard order, and the run succeeds
only when every shard built and every shard's ctest finished.

Usage:

    nightly_ctest_report.py decide --build pass --test ''      # prints key=value
    nightly_ctest_report.py decide --build pass --test pass --build pass --test ''
    nightly_ctest_report.py summarize ctest-nightly.log [--incomplete] [--junit ctest-junit.xml]
    nightly_ctest_report.py classify ctest-nightly.log --exit-code N   # pass|fail|incomplete
    nightly_ctest_report.py known ctest-junit.xml --list nightly_known_failures.json   # fail|unlisted
    nightly_ctest_report.py removals --list L --state S --shards 2 ctest-junit-*.xml   # entries to delete
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import re
import sys
import xml.etree.ElementTree as ElementTree
from dataclasses import dataclass, field

PASS = "pass"
FAIL = "fail"
INCOMPLETE = "incomplete"
# A finished ctest run with a failing test that no live entry excuses.
UNLISTED = "unlisted"
# Longest a known-failure entry may run, and the clean nightlies that retire one.
MAX_ENTRY_DAYS = 14
RETIRE_AFTER = 3

ISSUE_RE = re.compile(r"^https://github\.com/Generous-Corp/pulp/issues/\d+$")


def _case_failed(case: ElementTree.Element) -> bool:
    """Return whether a CTest JUnit testcase recorded a failure.

    CTest normally leaves ``status=run`` and records the outcome in a
    ``failure`` or ``error`` child element; older fixtures may use
    ``status=fail`` directly.
    """
    return case.get("status") == "fail" or case.find("failure") is not None or case.find("error") is not None

# `ctest -j` prints a Start line when a test launches and a result line when it
# ends. The progress prefix is `<done>/<total>`.
START_RE = re.compile(r"^\s*Start\s+(\d+):\s*(.*?)\s*$")
RESULT_RE = re.compile(
    r"^\s*(?P<done>\d+)/(?P<total>\d+)\s+Test\s+#(?P<num>\d+):\s*(?P<name>.*?)\s+\.{3,}"
    r"\s*(?P<status>\*{0,3}[A-Za-z][A-Za-z ():_,.-]*?)\s+(?P<secs>[\d.]+)\s+sec(?:s)?\s*$"
)


def normalize_step_status(value: str) -> str:
    """Map a step's recorded status to pass / fail / unlisted / incomplete.

    A step that was killed before it wrote its status leaves the value empty,
    which is the signature of a timeout or a cancel.
    """
    value = (value or "").strip().lower()
    if value in (PASS, FAIL, UNLISTED):
        return value
    return INCOMPLETE


def decide(build: str, test: str) -> tuple[str, str]:
    """Return ``(result, reason)`` for the nightly run."""
    build = normalize_step_status(build)
    test = normalize_step_status(test)
    if build != PASS:
        return "failure", f"build {build}"
    if test == INCOMPLETE:
        return "failure", "ctest did not finish (step timeout or cancel)"
    if test == UNLISTED:
        return "failure", "a failing test is not on the known-failures list, or its entry expired"
    if test == FAIL:
        return "success", "tests failed, none that turns the run red"
    return "success", "build and ctest passed"


def decide_shards(builds: list[str], tests: list[str]) -> tuple[str, str]:
    """Return ``(result, reason)`` over every shard of the nightly run.

    Each shard builds the whole tree and runs its share of ctest, so a shard
    that did not build or whose ctest did not finish leaves part of the suite
    unrun, and the run fails naming that shard. A shard with no recorded
    statuses at all (its job never reported) counts the same way.
    """
    if not builds or len(builds) != len(tests):
        return "failure", f"shard statuses do not pair up ({len(builds)} build, {len(tests)} test)"
    failures = []
    informational = False
    for index, (build, test) in enumerate(zip(builds, tests), start=1):
        result, reason = decide(build, test)
        if result != "success":
            failures.append(f"shard {index}: {reason}")
        elif normalize_step_status(test) == FAIL:
            informational = True
    if failures:
        return "failure", "; ".join(failures)
    if informational:
        return "success", "tests failed, none that turns the run red"
    return "success", "build and ctest passed"


def load_known_failures(path: str) -> dict[str, dict]:
    """Read the list, keyed by ctest name. Raises ``ValueError`` on a bad entry."""
    with open(path, encoding="utf-8") as handle:
        data = json.load(handle)
    known: dict[str, dict] = {}
    for entry in data["entries"]:
        name = entry.get("test")
        if not name or name in known:
            raise ValueError(f"missing or repeated test name: {name!r}")
        if not ISSUE_RE.match(str(entry.get("issue", ""))):
            raise ValueError(f"{name}: issue must be a Generous-Corp/pulp issue URL")
        added = dt.date.fromisoformat(str(entry.get("added", "")))
        until = dt.date.fromisoformat(str(entry.get("until", "")))
        if not 0 <= (until - added).days <= MAX_ENTRY_DAYS:
            raise ValueError(f"{name}: until must be within {MAX_ENTRY_DAYS} days of added")
        known[name] = entry
    return known


def judge_failures(junit_path: str, list_path: str, today: dt.date) -> tuple[str, list[str]]:
    """Return ``(status, lines)`` for a finished run that had failing tests.

    Names come from ctest's JUnit file, which holds the outer run's tests only
    and does not shorten them. Anything that cannot be read is ``unlisted``.
    """
    try:
        known = load_known_failures(list_path)
        cases = ElementTree.parse(junit_path).getroot().iter("testcase")
        failing = [case.get("name", "") for case in cases if _case_failed(case)]
    except (OSError, ValueError, KeyError, TypeError, AttributeError, ElementTree.ParseError) as error:
        return UNLISTED, [f"cannot judge the failures: {error}"]
    if not failing:
        return UNLISTED, ["ctest failed but its JUnit file names no failing test"]
    lines = []
    for name in failing:
        entry = known.get(name)
        if entry is None:
            lines.append(f"not on the known-failures list: {name}")
        elif dt.date.fromisoformat(entry["until"]) < today:
            lines.append(f"known-failure entry expired {entry['until']}: {name} ({entry['issue']})")
        elif (dt.date.fromisoformat(entry["until"]) - today).days > MAX_ENTRY_DAYS:
            lines.append(f"known-failure entry runs more than {MAX_ENTRY_DAYS} days ahead: {name}")
    return (UNLISTED if lines else FAIL), lines


def retire_entries(junit_paths: list[str], known: dict[str, dict], previous: dict[str, int],
                   shards: int) -> tuple[dict[str, int], list[tuple[str, str]]]:
    """Return ``(streaks, removals)`` after one nightly.

    A streak counts consecutive nightlies in which a listed test passed. An entry
    is due for removal after ``RETIRE_AFTER`` of them, or after that many
    nightlies in a row in which no shard knows the name: one night's absence can
    be a test the shards' split left out. Absence only counts when every shard's
    JUnit file was read; its count is kept under ``absent:<name>``.
    """
    statuses: dict[str, set[str]] = {}
    read = 0
    for path in junit_paths:
        try:
            cases = list(ElementTree.parse(path).getroot().iter("testcase"))
        except (OSError, ElementTree.ParseError):
            continue
        read += bool(cases)
        for case in cases:
            statuses.setdefault(case.get("name", ""), set()).add("fail" if _case_failed(case) else case.get("status", ""))
    complete = read == shards
    streaks: dict[str, int] = {}
    removals = []
    for name, entry in known.items():
        seen = statuses.get(name)
        absent_key = "absent:" + name
        if seen is None:
            # Not run is neither a pass nor a failure: the pass streak stands.
            streaks[name] = int(previous.get(name, 0))
            streaks[absent_key] = int(previous.get(absent_key, 0)) + int(complete)
            if complete and streaks[absent_key] >= RETIRE_AFTER:
                removals.append((name, f"not in the last {streaks[absent_key]} nightlies"))
            continue
        # Seeing the name again ends any prior absence streak, even if the
        # persisted state contains counters from earlier nights.
        streaks[absent_key] = 0
        # A name shared by several tests has passed only when all of them ran and passed.
        streaks[name] = int(previous.get(name, 0)) + 1 if seen == {"run"} else 0
        if streaks[name] >= RETIRE_AFTER:
            removals.append((name, f"passed {streaks[name]} nightlies in a row"))
    return streaks, removals


TOTALS_RE = re.compile(r"^\s*\d+% tests passed, (\d+) tests? failed out of (\d+)\s*$", re.MULTILINE)

def announced_total(text: str) -> int:
    """How many tests this ctest selected, from its first result line.

    Captured output of a failing test is printed only after that test's own
    result line, so the first result line in a log is always the outer ctest's.
    """
    for line in text.splitlines():
        ended = RESULT_RE.match(line)
        if ended:
            return int(ended.group("total"))
    return 0


def outer_lines(text: str) -> list[str]:
    """The log without the lines of a ctest that a failing test ran itself.

    Such a test prints its inner ctest's Start and result lines as its output.
    They follow a failing result of the outer run and count a different number
    of tests. Anywhere else a line with another total is kept, so that a
    concatenated or interleaved log still reads as incomplete.
    """
    total = announced_total(text)
    lines = text.splitlines()
    dropped: set[int] = set()
    starts: dict[str, int] = {}
    in_output = False
    for index, line in enumerate(lines):
        ended = RESULT_RE.match(line)
        if ended:
            if int(ended.group("total")) == total:
                in_output = classify_status(ended.group("status")) in (OUTCOME_FAIL, OUTCOME_UNRUN)
                starts.clear()
            elif in_output:
                dropped.add(index)
                if ended.group("num") in starts:
                    dropped.add(starts.pop(ended.group("num")))
            continue
        started = START_RE.match(line)
        if started and in_output:
            starts[started.group(1)] = index
            continue
        totals = TOTALS_RE.match(line)
        if totals and int(totals.group(2)) == total:
            in_output = False
    return [line for index, line in enumerate(lines) if index not in dropped]


OUTCOME_PASS = "pass"
OUTCOME_FAIL = "fail"
OUTCOME_SKIP = "skip"
OUTCOME_UNRUN = "unrun"


def classify_status(status: str) -> str:
    """Map one ctest result status to a terminal outcome.

    ``pass`` and ``fail`` (failed, timed out, crashed) are terminal results of a
    test that ran. ``skip`` is an intentional skip: ctest's ``Skipped`` and a
    test disabled on purpose (``Not Run (Disabled)``). Every other status,
    including a bare ``Not Run`` (the executable was missing or could not be
    started) and any status this parser does not know, is ``unrun``: the test did
    not execute, which is an execution failure, never an informational skip.
    """
    text = status.strip().lstrip("*").strip().lower()
    if text == "passed":
        return OUTCOME_PASS
    if text.startswith("skipped") or text.startswith("not run (disabled"):
        return OUTCOME_SKIP
    if text.startswith("failed") or text.startswith("timeout") or text.startswith("exception") or "abort" in text:
        return OUTCOME_FAIL
    return OUTCOME_UNRUN


def classify_ctest(text: str, exit_code: int) -> str:
    """Judge one shard's ctest run from its log and exit code.

    ctest exits 0 when the selection is empty and non-zero for a startup or
    pipeline error, so the exit code alone cannot say whether the shard ran. A
    run is complete only when ALL of these hold:

    * ctest printed its closing totals line for a non-empty selection of N tests;
    * there is exactly one result line per selected test: N distinct test
      numbers, N lines, progress ordinals exactly 1..N with none repeated, and
      every line reports N as its total (a duplicate or missing ordinal means a
      truncated, interleaved or concatenated log);
    * no test is still running, and none ended ``unrun`` (a bare ``Not Run`` or an
      unknown status is an execution failure; only ``Skipped`` and a disabled
      test are intentional skips);
    * the totals line's failure count matches the failing results, and the exit
      code agrees: 0 with no failing test is ``pass``, non-zero with failing
      tests is ``fail``. Any other combination is incomplete.
    """
    # A failing test can print an inner ctest's totals, so only a totals line
    # for as many tests as this run announced is this run's own.
    announced = announced_total(text)
    closing = [m for m in TOTALS_RE.finditer(text)
               if not announced or int(m.group(2)) == announced]
    if not closing:
        return INCOMPLETE
    failed_total, selected = int(closing[-1].group(1)), int(closing[-1].group(2))
    if selected == 0:
        return INCOMPLETE
    results = parse_results(text)
    if len(results) != selected or \
            len({r.number for r in results}) != selected:
        return INCOMPLETE
    if sorted(r.done for r in results) != list(range(1, selected + 1)):
        return INCOMPLETE
    if any(r.total != selected for r in results):
        return INCOMPLETE
    summary = parse_ctest_log(text)
    if summary.in_flight:
        return INCOMPLETE
    outcomes = [classify_status(r.status) for r in results]
    if OUTCOME_UNRUN in outcomes:
        return INCOMPLETE
    failing = outcomes.count(OUTCOME_FAIL)
    skipped = outcomes.count(OUTCOME_SKIP)
    if not failing <= failed_total <= failing + skipped:
        return INCOMPLETE
    if not failing and OUTCOME_PASS not in outcomes:
        # Every test skipped: nothing was tested.
        return INCOMPLETE
    if exit_code == 0 and failing == 0:
        return PASS
    if exit_code != 0 and failing > 0:
        return FAIL
    return INCOMPLETE


@dataclass
class Result:
    done: int
    total: int
    number: str
    name: str
    status: str


def parse_results(text: str) -> list[Result]:
    """Every result line of this run, in order, with duplicates kept."""
    found = []
    for line in outer_lines(text):
        ended = RESULT_RE.match(line)
        if ended:
            found.append(Result(int(ended.group("done")), int(ended.group("total")), ended.group("num"),
                                ended.group("name"), ended.group("status")))
    return found


@dataclass
class CtestSummary:
    finished: int = 0
    total: int = 0
    failed: list[str] = field(default_factory=list)
    skipped: list[str] = field(default_factory=list)
    timed_out: list[str] = field(default_factory=list)
    in_flight: list[str] = field(default_factory=list)


def parse_ctest_log(text: str) -> CtestSummary:
    summary = CtestSummary()
    running: dict[str, str] = {}
    seen: set[str] = set()
    for line in outer_lines(text):
        started = START_RE.match(line)
        if started:
            running[started.group(1)] = started.group(2)
            continue
        ended = RESULT_RE.match(line)
        if not ended:
            continue
        summary.total = max(summary.total, int(ended.group("total")))
        running.pop(ended.group("num"), None)
        if ended.group("num") in seen:
            continue
        seen.add(ended.group("num"))
        summary.finished = len(seen)
        status = ended.group("status").strip()
        outcome = classify_status(status)
        if "Timeout" in status:
            summary.timed_out.append(ended.group("name"))
        elif outcome in (OUTCOME_FAIL, OUTCOME_UNRUN):
            summary.failed.append(ended.group("name"))
        elif outcome == OUTCOME_SKIP:
            summary.skipped.append(ended.group("name"))
    summary.in_flight = [name for _, name in sorted(running.items(), key=lambda kv: int(kv[0]))]
    return summary


REASON_CHARS = 200


def skip_reason(output: str, message: str) -> str:
    """The most telling line of a skipped test's output, else ctest's own message."""
    lines = [line.strip() for line in output.splitlines() if line.strip()]
    for index in range(len(lines) - 2, -1, -1):
        # Catch2 prints the SKIP() text on the line after this one.
        if lines[index] == "explicitly with message:":
            return lines[index + 1][:REASON_CHARS]
    plain = [line for line in lines
             if not line.startswith(("=", "-- Configuring", "test cases:", "assertions:"))]
    said = [line for line in plain if re.match(r"(?:-- )?(?:skip|not measured)", line, re.IGNORECASE)]
    return (said or plain or [message or "no reason recorded"])[-1][:REASON_CHARS]


def skip_reasons(junit_path: str) -> dict[str, str]:
    """Reasons by test name from ctest's JUnit file; empty when it cannot be read."""
    try:
        cases = list(ElementTree.parse(junit_path).getroot().iter("testcase"))
    except (OSError, ElementTree.ParseError):
        return {}
    reasons = {}
    for case in cases:
        skipped = case.find("skipped")
        if skipped is not None:
            reasons[case.get("name", "")] = skip_reason(case.findtext("system-out") or "",
                                                        skipped.get("message", ""))
        elif case.get("status") == "disabled":
            reasons[case.get("name", "")] = "disabled"
    return reasons


def render_summary(summary: CtestSummary, *, incomplete: bool, limit: int = 40,
                   reasons: dict[str, str] | None = None) -> str:
    lines: list[str] = []
    if summary.total:
        lines.append(f"ctest finished {summary.finished} of {summary.total} tests.")
    else:
        lines.append("ctest produced no test results.")
    if incomplete:
        lines.append("The ctest step did not finish; the suite was cut short.")
        if summary.in_flight:
            lines.append("Tests still running when it stopped (hang suspects):")
            lines.extend(f"- {name}" for name in summary.in_flight[:limit])
    for title, names in (("Timed out", summary.timed_out), ("Failed", summary.failed)):
        if names:
            lines.append(f"{title} ({len(names)}):")
            lines.extend(f"- {name}" for name in names[:limit])
            if len(names) > limit:
                lines.append(f"- ... and {len(names) - limit} more")
    if summary.skipped:
        # Named in full: a skipped test asserted nothing and must not read as a pass.
        lines.append(f"Skipped, so not verified ({len(summary.skipped)}):")
        lines.extend(f"- {name}: {(reasons or {}).get(name, 'no reason recorded')}"
                     for name in summary.skipped)
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    d = sub.add_parser("decide")
    d.add_argument("--build", action="append", default=[], help="one per shard, in shard order")
    d.add_argument("--test", action="append", default=[], help="one per shard, in shard order")
    c = sub.add_parser("classify")
    c.add_argument("log")
    c.add_argument("--exit-code", type=int, required=True)
    k = sub.add_parser("known")
    k.add_argument("junit")
    k.add_argument("--list", required=True)
    m = sub.add_parser("removals")
    m.add_argument("junit", nargs="*")
    m.add_argument("--list", required=True)
    m.add_argument("--state", required=True, help="streaks JSON, read if present and rewritten")
    m.add_argument("--shards", type=int, required=True)
    s = sub.add_parser("summarize")
    s.add_argument("log")
    s.add_argument("--incomplete", action="store_true")
    s.add_argument("--junit", help="ctest's JUnit file, for the reason of each skip")
    args = parser.parse_args(argv)
    if args.cmd == "decide":
        result, reason = decide_shards(args.build, args.test)
        print(f"result={result}")
        print(f"reason={reason}")
        print("build=" + ", ".join(normalize_step_status(value) for value in args.build))
        print("test=" + ", ".join(normalize_step_status(value) for value in args.test))
        return 0
    if args.cmd == "known":
        status, lines = judge_failures(args.junit, args.list, dt.datetime.now(dt.timezone.utc).date())
        # stdout is the status the workflow records; the reasons go to the log.
        for line in lines:
            print(line, file=sys.stderr)
        print(status)
        return 0
    if args.cmd == "removals":
        known = load_known_failures(args.list)
        try:
            with open(args.state, encoding="utf-8") as handle:
                previous = {str(k): int(v) for k, v in json.load(handle).items()}
        except (OSError, ValueError, TypeError, AttributeError):
            previous = {}
        streaks, removals = retire_entries(args.junit, known, previous, args.shards)
        with open(args.state, "w", encoding="utf-8") as handle:
            json.dump(streaks, handle, indent=2, sort_keys=True)
        for name, why in removals:
            print(f"{known[name]['issue']}\t{name}\t{why}")
        return 0
    try:
        with open(args.log, encoding="utf-8", errors="replace") as handle:
            text = handle.read()
    except OSError:
        text = ""
    if args.cmd == "classify":
        print(classify_ctest(text, args.exit_code))
        return 0
    reasons = skip_reasons(args.junit) if args.junit else None
    sys.stdout.write(render_summary(parse_ctest_log(text), incomplete=args.incomplete, reasons=reasons))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
