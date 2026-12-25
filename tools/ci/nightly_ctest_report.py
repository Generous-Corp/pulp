#!/usr/bin/env python3
"""Decide and describe the outcome of the nightly full build.

The nightly's job result is gated on the BUILD only (a test target that does
not compile is the failure it exists to catch), but its ctest step is the one
full-suite pass over every label the per-PR gate excludes. A ctest step that
never finished is therefore not a pass: the net did not run. That used to
surface only as a run the stale-run reaper cancelled, which reads as
"cancelled" rather than as a named cause. This module turns the build/ctest
step results plus the ctest log into one verdict and one summary that the
tracking issue carries:

* ``result`` — ``success`` or ``failure``. A failed build, or a ctest step that
  produced no verdict (killed by a step timeout or a cancel), is a failure.
  Individual failing tests stay informational, as before.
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
"""
from __future__ import annotations

import argparse
import re
import sys
import xml.etree.ElementTree as ElementTree
from dataclasses import dataclass, field

PASS = "pass"
FAIL = "fail"
INCOMPLETE = "incomplete"

# `ctest -j` prints a Start line when a test launches and a result line when it
# ends. The progress prefix is `<done>/<total>`.
START_RE = re.compile(r"^\s*Start\s+(\d+):\s*(.*?)\s*$")
RESULT_RE = re.compile(
    r"^\s*(?P<done>\d+)/(?P<total>\d+)\s+Test\s+#(?P<num>\d+):\s*(?P<name>.*?)\s+\.{3,}"
    r"\s*(?P<status>\*{0,3}[A-Za-z][A-Za-z ():_,.-]*?)\s+(?P<secs>[\d.]+)\s+sec(?:s)?\s*$"
)


def normalize_step_status(value: str) -> str:
    """Map a step's recorded status to pass / fail / incomplete.

    A step that was killed before it wrote its status leaves the value empty,
    which is the signature of a timeout or a cancel.
    """
    value = (value or "").strip().lower()
    if value in (PASS, FAIL):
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
