#!/usr/bin/env python3
"""Decide and describe the outcome of the nightly full build.

The nightly's job result is gated on the BUILD only (a test target that does
not compile is the failure it exists to catch), but its ctest step is the one
full-suite pass over every label the per-PR gate excludes. A ctest step that
never finished is therefore not a pass: the net did not run. That used to
surface only as a run the stale-run reaper cancelled, which reads as
"cancelled" rather than as a named cause. This module turns the build/ctest
step results plus ctest's JUnit file into one verdict and one summary that the
tracking issue carries. The log is read only for a run that was stopped before
ctest could write that file:

* ``result`` — ``success`` or ``failure``. A failed build, a ctest step that
  produced no verdict (killed by a step timeout or a cancel), or a selected test
  that did not run, is a failure. Individual failing tests stay informational.
* ``summary`` — how many tests finished, which ones failed or timed out, and,
  for an incomplete run, which tests were still running when it stopped.

The suite runs as ctest shards on separate runners. ``decide`` takes one
``--build``/``--test`` pair per shard, in shard order, and the run succeeds
only when every shard built and every shard's ctest finished.

Usage:

    nightly_ctest_report.py decide --build pass --test ''      # prints key=value
    nightly_ctest_report.py decide --build pass --test pass --build pass --test ''
    nightly_ctest_report.py summarize ctest-nightly.log [--junit J] [--incomplete]
    nightly_ctest_report.py classify ctest-junit.xml --exit-code N  # pass|fail|unrun|incomplete
"""
from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass, field
from xml.etree import ElementTree

PASS = "pass"
FAIL = "fail"
INCOMPLETE = "incomplete"
UNRUN = "unrun"

# `ctest -j` prints a Start line when a test launches and a result line when it
# ends. The progress prefix is `<done>/<total>`.
START_RE = re.compile(r"^\s*Start\s+(\d+):\s*(.*?)\s*$")
RESULT_RE = re.compile(
    r"^\s*(?P<done>\d+)/(?P<total>\d+)\s+Test\s+#(?P<num>\d+):\s*(?P<name>.*?)\s+\.{3,}"
    r"\s*(?P<status>\*{0,3}[A-Za-z][A-Za-z ():_,.-]*?)\s+(?P<secs>[\d.]+)\s+sec(?:s)?\s*$"
)


def normalize_step_status(value: str) -> str:
    """Map a step's recorded status to pass / fail / unrun / incomplete.

    A step that was killed before it wrote its status leaves the value empty,
    which is the signature of a timeout or a cancel.
    """
    value = (value or "").strip().lower()
    if value in (PASS, FAIL, UNRUN):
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
    if test == UNRUN:
        return "failure", "ctest finished, but selected tests did not run"
    if test == FAIL:
        return "success", "ctest reported failing tests (informational)"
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
        return "success", "ctest reported failing tests (informational)"
    return "success", "build and ctest passed"


OUTCOME_PASS = "pass"
OUTCOME_FAIL = "fail"
OUTCOME_SKIP = "skip"
OUTCOME_UNRUN = "unrun"


@dataclass
class Case:
    name: str
    outcome: str
    reason: str = ""


def classify_case(status: str, message: str) -> str:
    """Map one JUnit testcase to an outcome.

    ``status`` is ctest's ``run``, ``fail``, ``notrun`` or ``disabled``. A
    ``notrun`` case is an intentional skip only when its message says the test
    skipped itself (``SKIP_RETURN_CODE=``, ``SKIP_REGULAR_EXPRESSION_MATCHED``).
    Every other reason ("Build Dependencies Missing", "Unable to find
    executable", ...) and any status this does not know is ``unrun``: the test
    was missing or could not be started, which is never an informational skip.
    ctest logs a program it cannot start (missing interpreter, no execute bit,
    not a program) as ``***Not Run`` but writes it here as ``fail`` with the
    message ``BAD_COMMAND``.
    """
    if status == "run":
        return OUTCOME_PASS
    if status == "fail":
        return OUTCOME_UNRUN if message == "BAD_COMMAND" else OUTCOME_FAIL
    if status == "disabled" or (status == "notrun" and message.startswith("SKIP_")):
        return OUTCOME_SKIP
    return OUTCOME_UNRUN


def read_junit(path: str) -> list[Case] | None:
    """The cases of ``ctest --output-junit``, or None if there is no whole file.

    ctest writes the file when the run ends, so a run that was stopped leaves
    none. The output a test prints, including the output of a ctest run of its
    own, stays inside that test's ``system-out`` and is never counted.
    """
    try:
        suite = ElementTree.parse(path).getroot()
        declared = int(suite.get("tests", ""))
    except (OSError, ElementTree.ParseError, ValueError):
        return None
    cases = []
    for element in suite.findall("testcase"):
        detail = element.find("skipped")
        if detail is None:
            detail = element.find("failure")
        message = "" if detail is None else detail.get("message", "")
        outcome = classify_case(element.get("status", ""), message)
        cases.append(Case(element.get("name", ""), outcome, message))
    if suite.tag != "testsuite" or len(cases) != declared:
        return None
    return cases


def classify_junit(cases: list[Case] | None, exit_code: int) -> str:
    """Judge one shard's ctest run from its JUnit file and exit code.

    ``incomplete``: no whole JUnit file, an empty selection, or an exit code
    that disagrees with the results. ``unrun``: ctest finished, but a selected
    test never executed. Otherwise ``pass`` (exit 0, no failing test) or
    ``fail`` (non-zero with failing tests).
    """
    if not cases:
        return INCOMPLETE
    outcomes = {case.outcome for case in cases}
    if OUTCOME_UNRUN in outcomes:
        return UNRUN
    if exit_code == 0 and OUTCOME_FAIL not in outcomes:
        return PASS
    if exit_code != 0 and OUTCOME_FAIL in outcomes:
        return FAIL
    return INCOMPLETE


@dataclass
class CtestSummary:
    finished: int = 0
    total: int = 0
    failed: list[str] = field(default_factory=list)
    timed_out: list[str] = field(default_factory=list)
    unrun: list[str] = field(default_factory=list)
    in_flight: list[str] = field(default_factory=list)


def parse_ctest_log(text: str) -> CtestSummary:
    """What the log of a stopped run shows; a finished run is read from JUnit.

    A test that runs ctest itself prints result lines of its own. They name a
    smaller selection, so only lines with the largest total are counted.
    """
    summary = CtestSummary()
    summary.total = max((int(m.group("total")) for m in map(RESULT_RE.match, text.splitlines()) if m),
                        default=0)
    running: dict[str, str] = {}
    seen: set[str] = set()
    for line in text.splitlines():
        started = START_RE.match(line)
        if started:
            running[started.group(1)] = started.group(2)
            continue
        ended = RESULT_RE.match(line)
        if not ended:
            continue
        running.pop(ended.group("num"), None)
        if int(ended.group("total")) != summary.total or ended.group("num") in seen:
            continue
        seen.add(ended.group("num"))
        summary.finished = len(seen)
        status = ended.group("status").strip().lstrip("*")
        if status.startswith("Timeout"):
            summary.timed_out.append(ended.group("name"))
        elif status != "Passed" and status != "Skipped" and not status.startswith("Not Run (Disabled"):
            summary.failed.append(ended.group("name"))
    summary.in_flight = [name for _, name in sorted(running.items(), key=lambda kv: int(kv[0]))]
    return summary


def summarize_cases(cases: list[Case]) -> CtestSummary:
    summary = CtestSummary(total=len(cases))
    for case in cases:
        if case.outcome == OUTCOME_UNRUN:
            summary.unrun.append(f"{case.name}: {case.reason or 'no reason recorded'}")
            continue
        summary.finished += 1
        if case.outcome == OUTCOME_FAIL:
            (summary.timed_out if case.reason == "Timeout" else summary.failed).append(case.name)
    return summary


def render_summary(summary: CtestSummary, *, incomplete: bool, limit: int = 40) -> str:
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
    for title, names in (("Did not run", summary.unrun), ("Timed out", summary.timed_out),
                         ("Failed", summary.failed)):
        if names:
            lines.append(f"{title} ({len(names)}):")
            lines.extend(f"- {name}" for name in names[:limit])
            if len(names) > limit:
                lines.append(f"- ... and {len(names) - limit} more")
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    d = sub.add_parser("decide")
    d.add_argument("--build", action="append", default=[], help="one per shard, in shard order")
    d.add_argument("--test", action="append", default=[], help="one per shard, in shard order")
    c = sub.add_parser("classify")
    c.add_argument("junit")
    c.add_argument("--exit-code", type=int, required=True)
    s = sub.add_parser("summarize")
    s.add_argument("log")
    s.add_argument("--junit", help="read a finished run from here rather than the log")
    s.add_argument("--incomplete", action="store_true")
    args = parser.parse_args(argv)
    if args.cmd == "decide":
        result, reason = decide_shards(args.build, args.test)
        print(f"result={result}")
        print(f"reason={reason}")
        print("build=" + ", ".join(normalize_step_status(value) for value in args.build))
        print("test=" + ", ".join(normalize_step_status(value) for value in args.test))
        return 0
    if args.cmd == "classify":
        print(classify_junit(read_junit(args.junit), args.exit_code))
        return 0
    cases = read_junit(args.junit) if args.junit else None
    if cases is not None:
        summary = summarize_cases(cases)
    else:
        try:
            with open(args.log, encoding="utf-8", errors="replace") as handle:
                summary = parse_ctest_log(handle.read())
        except OSError:
            summary = parse_ctest_log("")
    sys.stdout.write(render_summary(summary, incomplete=args.incomplete))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
