#!/usr/bin/env python3
"""Tests for the nightly full build's verdict, ctest summary and freshness alarm."""
from __future__ import annotations

import datetime as dt
import json
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import nightly_ctest_report as report  # noqa: E402
import nightly_freshness as freshness  # noqa: E402

PARTIAL_LOG = """\
      Start   1: alpha
      Start   2: beta
      Start   3: gamma
1/10 Test   #1: alpha ........................................................   Passed    0.10 sec
2/10 Test   #2: beta .........................................................***Failed    0.20 sec
      Start   4: delta
3/10 Test   #4: delta with spaces ............................................***Timeout  120.01 sec
      Start   5: hung-configure
"""


COMPLETE_LOG = """\
      Start   1: alpha
1/2 Test   #1: alpha ........................................................   Passed    0.10 sec
      Start   2: beta
2/2 Test   #2: beta .........................................................***Failed    0.20 sec

50% tests passed, 1 tests failed out of 2
"""
CLEAN_LOG = COMPLETE_LOG.replace("***Failed    0.20", "   Passed    0.20").replace(
    "50% tests passed, 1 tests failed", "100% tests passed, 0 tests failed")


class ClassifyTests(unittest.TestCase):
    def test_a_finished_clean_run_is_pass(self):
        self.assertEqual(report.classify_ctest(CLEAN_LOG, 0), "pass")

    def test_a_finished_run_with_failing_tests_is_informational_fail(self):
        self.assertEqual(report.classify_ctest(COMPLETE_LOG, 8), "fail")

    def test_an_empty_selection_is_incomplete_even_with_exit_zero(self):
        self.assertEqual(report.classify_ctest("No tests were found!!!\n", 0), "incomplete")
        self.assertEqual(report.classify_ctest("100% tests passed, 0 tests failed out of 0\n", 0), "incomplete")

    def test_a_startup_error_is_incomplete_not_fail(self):
        self.assertEqual(report.classify_ctest("Errors while running CTest\n", 8), "incomplete")
        self.assertEqual(report.classify_ctest("", 1), "incomplete")

    def test_a_run_cut_short_after_results_is_incomplete(self):
        self.assertEqual(report.classify_ctest(PARTIAL_LOG, 8), "incomplete")
        cut = COMPLETE_LOG.replace("2/2 Test   #2", "1/1 Test   #2").replace(
            "***Failed    0.20 sec", "***Failed    0.20 sec")
        self.assertEqual(report.classify_ctest(cut.replace("out of 2", "out of 3"), 8), "incomplete")

    @staticmethod
    def log(lines, failed, selected):
        body = "\n".join(lines)
        pct = 100 * (selected - failed) // selected if selected else 100
        return f"{body}\n\n{pct}% tests passed, {failed} tests failed out of {selected}\n"

    DUP = [
        "1/3 Test   #1: alpha ........................................................   Passed    0.10 sec",
        "2/3 Test   #2: beta .........................................................   Passed    0.20 sec",
        "2/3 Test   #2: beta .........................................................   Passed    0.20 sec",
    ]

    def test_duplicate_ordinals_do_not_count_as_a_complete_selection(self):
        # The old reader took the largest ordinal (3 of 3) and called this finished,
        # although test #3 never reported: two results share ordinal 2.
        self.assertEqual(report.classify_ctest(self.log(self.DUP, 0, 3), 0), "incomplete")
        # Same count of lines, but one test number repeated with a different ordinal.
        repeated = [self.DUP[0], self.DUP[1], self.DUP[1].replace("2/3", "3/3")]
        self.assertEqual(report.classify_ctest(self.log(repeated, 0, 3), 0), "incomplete")

    def test_a_bare_not_run_is_an_execution_failure_not_informational(self):
        lines = [self.DUP[0], self.DUP[1],
                 "3/3 Test   #3: gamma ........................................................***Not Run    0.00 sec"]
        self.assertEqual(report.classify_ctest(self.log(lines, 1, 3), 8), "incomplete")
        self.assertEqual(report.classify_ctest(self.log(lines, 1, 3), 0), "incomplete")

    def test_an_intentional_skip_or_disabled_test_is_terminal_and_not_a_failure(self):
        for status in ("***Skipped", "***Not Run (Disabled)"):
            with self.subTest(status=status):
                lines = [self.DUP[0], self.DUP[1],
                         f"3/3 Test   #3: gamma ........................................................{status}    0.00 sec"]
                self.assertEqual(report.classify_ctest(self.log(lines, 0, 3), 0), "pass")

    def test_a_truncated_log_is_incomplete_even_with_a_totals_line_and_exit_zero(self):
        # ctest died after one result; a stray totals line (or one from an earlier command) names 3.
        lines = [self.DUP[0]]
        self.assertEqual(report.classify_ctest(self.log(lines, 0, 3), 0), "incomplete")
        self.assertEqual(report.classify_ctest("\n".join(lines) + "\n", 0), "incomplete")

    def test_exit_code_must_agree_with_the_failing_results(self):
        clean = [self.DUP[0], self.DUP[1],
                 "3/3 Test   #3: gamma ........................................................   Passed    0.30 sec"]
        self.assertEqual(report.classify_ctest(self.log(clean, 0, 3), 8), "incomplete")
        failing = clean[:2] + ["3/3 Test   #3: gamma ........................................................***Failed    0.30 sec"]
        self.assertEqual(report.classify_ctest(self.log(failing, 1, 3), 0), "incomplete")
        self.assertEqual(report.classify_ctest(self.log(failing, 1, 3), 8), "fail")
        # The totals line must count the failure the results show.
        self.assertEqual(report.classify_ctest(self.log(failing, 0, 3), 8), "incomplete")

    def test_exception_and_timeout_lines_count_as_failing_results(self):
        lines = [self.DUP[0],
                 "2/3 Test   #2: beta .........................................................***Exception: SegFault    0.20 sec",
                 "3/3 Test   #3: gamma ........................................................***Timeout  120.00 sec"]
        self.assertEqual(report.classify_ctest(self.log(lines, 2, 3), 8), "fail")
        summary = report.parse_ctest_log(self.log(lines, 2, 3))
        self.assertEqual((summary.finished, summary.failed, summary.timed_out), (3, ["beta"], ["gamma"]))

    def test_the_summary_counts_distinct_tests_not_the_largest_ordinal(self):
        summary = report.parse_ctest_log(self.log(self.DUP, 0, 3))
        self.assertEqual(summary.finished, 2)

    def test_cli_prints_the_classification(self):
        import subprocess, tempfile
        with tempfile.TemporaryDirectory() as tmp:
            log = pathlib.Path(tmp) / "ctest.log"
            log.write_text("No tests were found!!!\n", encoding="utf-8")
            out = subprocess.run([sys.executable, str(pathlib.Path(report.__file__)), "classify", str(log),
                                  "--exit-code", "0"], capture_output=True, text=True, encoding="utf-8", check=True)
            self.assertEqual(out.stdout.strip(), "incomplete")


# Test 2 runs a ctest of its own and fails, so ctest prints that run as its
# output (the shape of cmake-g2-processor-restore-sdk-consumer on the nightly).
INNER = """\
CMake Error at run.cmake:21 (message):
  ctest failed: Test project /tmp/consumer-build

      Start 1: inner-consumer
  1/1 Test #1: inner-consumer .......***Timeout 30.05 sec

  0% tests passed, 1 tests failed out of 1
"""
NESTED_LOG = COMPLETE_LOG.replace("\n\n50% tests", "\n" + INNER + "\n50% tests")


class InnerCtestTests(unittest.TestCase):
    def test_an_inner_run_before_the_totals_does_not_replace_them(self):
        self.assertIn("out of 1\n", NESTED_LOG.split("50% tests")[0])
        self.assertEqual(report.classify_ctest(NESTED_LOG, 8), "fail")
        summary = report.parse_ctest_log(NESTED_LOG)
        self.assertEqual((summary.finished, summary.total, summary.in_flight), (2, 2, []))
        self.assertEqual((summary.failed, summary.timed_out), (["beta"], []))

    def test_an_inner_totals_line_after_the_outer_one_is_not_taken(self):
        log = COMPLETE_LOG + "  0% tests passed, 1 tests failed out of 1\n"
        self.assertEqual(report.classify_ctest(log, 8), "fail")

    def test_a_run_cut_off_before_its_totals_stays_incomplete(self):
        cut = NESTED_LOG.split("50% tests")[0]
        self.assertIn("out of 1\n", cut)
        self.assertEqual(report.classify_ctest(cut, 8), "incomplete")


class DecideTests(unittest.TestCase):
    def test_green_build_and_ctest_is_success(self):
        self.assertEqual(report.decide("pass", "pass")[0], "success")

    def test_known_failing_tests_alone_are_success(self):
        result, reason = report.decide("pass", "fail")
        self.assertEqual(result, "success")
        self.assertIn("none that turns the run red", reason)

    def test_an_unlisted_failing_test_is_a_failure(self):
        result, reason = report.decide("pass", "unlisted")
        self.assertEqual(result, "failure")
        self.assertIn("not on the known-failures list", reason)

    def test_ctest_killed_before_writing_status_is_a_failure(self):
        # A step timeout or a cancel leaves the status output empty.
        result, reason = report.decide("pass", "")
        self.assertEqual(result, "failure")
        self.assertIn("did not finish", reason)

    def test_cancelled_marker_is_a_failure(self):
        self.assertEqual(report.decide("pass", "cancelled")[0], "failure")

    def test_failed_or_unfinished_build_is_a_failure(self):
        self.assertEqual(report.decide("fail", "pass")[0], "failure")
        self.assertEqual(report.decide("", "pass")[0], "failure")


class DecideShardsTests(unittest.TestCase):
    def test_all_shards_green_is_success(self):
        self.assertEqual(report.decide_shards(["pass", "pass"], ["pass", "pass"]), ("success", "build and ctest passed"))

    def test_one_unfinished_shard_fails_the_run_and_is_named(self):
        result, reason = report.decide_shards(["pass", "pass"], ["pass", ""])
        self.assertEqual(result, "failure")
        self.assertIn("shard 2", reason)
        self.assertNotIn("shard 1", reason)

    def test_a_shard_that_failed_to_build_fails_the_run(self):
        result, reason = report.decide_shards(["fail", "pass"], ["pass", "pass"])
        self.assertEqual(result, "failure")
        self.assertIn("shard 1: build fail", reason)

    def test_known_failing_tests_in_a_finished_shard_are_success(self):
        result, reason = report.decide_shards(["pass", "pass"], ["fail", "pass"])
        self.assertEqual(result, "success")
        self.assertIn("none that turns the run red", reason)

    def test_missing_or_unpaired_shard_records_are_a_failure(self):
        self.assertEqual(report.decide_shards([], [])[0], "failure")
        self.assertEqual(report.decide_shards(["pass", "pass"], ["pass"])[0], "failure")

    def test_cli_reads_one_pair_per_shard(self):
        import contextlib
        import io

        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            report.main(["decide", "--build", "pass", "--test", "pass", "--build", "pass", "--test", ""])
        lines = dict(line.split("=", 1) for line in out.getvalue().splitlines())
        self.assertEqual(lines["result"], "failure")
        self.assertEqual(lines["test"], "pass, incomplete")


class SummaryTests(unittest.TestCase):
    def test_names_failed_timed_out_and_in_flight_tests(self):
        summary = report.parse_ctest_log(PARTIAL_LOG)
        self.assertEqual(summary.failed, ["beta"])
        self.assertEqual(summary.timed_out, ["delta with spaces"])
        # gamma and hung-configure started and never reported.
        self.assertEqual(summary.in_flight, ["gamma", "hung-configure"])
        self.assertEqual((summary.finished, summary.total), (3, 10))

    def test_incomplete_render_lists_hang_suspects(self):
        text = report.render_summary(report.parse_ctest_log(PARTIAL_LOG), incomplete=True)
        self.assertIn("hang suspects", text)
        self.assertIn("- hung-configure", text)
        self.assertIn("finished 3 of 10", text)

    def test_complete_render_has_no_hang_section(self):
        text = report.render_summary(report.parse_ctest_log(PARTIAL_LOG), incomplete=False)
        self.assertNotIn("hang suspects", text)

    def test_empty_log_reports_no_results_instead_of_zero_failures(self):
        text = report.render_summary(report.parse_ctest_log(""), incomplete=True)
        self.assertIn("no test results", text)


def _runs(*conclusions_with_age, now):
    runs = []
    for conclusion, hours in conclusions_with_age:
        stamp = (now - dt.timedelta(hours=hours)).strftime("%Y-%m-%dT%H:%M:%SZ")
        runs.append({"conclusion": conclusion, "updated_at": stamp, "html_url": f"https://example.invalid/{hours}"})
    return runs


class FreshnessTests(unittest.TestCase):
    NOW = dt.datetime(2026, 12, 13, 12, 0, tzinfo=dt.timezone.utc)

    def test_recent_success_is_fresh(self):
        verdict = freshness.evaluate(_runs(("cancelled", 3), ("success", 20), now=self.NOW), self.NOW)
        self.assertFalse(verdict["stale"])
        self.assertEqual(verdict["cancelled_recent"], 1)

    def test_success_older_than_36h_is_stale(self):
        verdict = freshness.evaluate(_runs(("cancelled", 3), ("success", 37), now=self.NOW), self.NOW)
        self.assertTrue(verdict["stale"])

    def test_the_observed_incident_reads_stale(self):
        # Cancelled every night with the last success 8 days old.
        verdict = freshness.evaluate(
            _runs(*[("cancelled", 11 + 24 * n) for n in range(7)], ("success", 24 * 8), now=self.NOW), self.NOW
        )
        self.assertTrue(verdict["stale"])
        self.assertEqual(verdict["cancelled_recent"], 7)

    def test_no_success_listed_is_stale_not_fresh(self):
        self.assertTrue(freshness.evaluate(_runs(("cancelled", 5), now=self.NOW), self.NOW)["stale"])
        self.assertTrue(freshness.evaluate([], self.NOW)["stale"])


class KnownFailureTests(unittest.TestCase):
    TODAY = dt.date(2026, 3, 10)
    ISSUE = "https://github.com/Generous-Corp/pulp/issues/1"

    def judge(self, junit_cases, entries):
        with tempfile.TemporaryDirectory() as tmp:
            junit = pathlib.Path(tmp) / "junit.xml"
            junit.write_text("<testsuite>%s</testsuite>" % "".join(
                f'<testcase name="{name}" status="{status}"/>' for name, status in junit_cases), encoding="utf-8")
            known = pathlib.Path(tmp) / "known.json"
            known.write_text(json.dumps({"entries": entries}), encoding="utf-8")
            return report.judge_failures(str(junit), str(known), self.TODAY)

    def entry(self, test="beta", until="2026-03-10", issue=ISSUE, added="2026-03-01"):
        return {"test": test, "issue": issue, "added": added, "until": until}

    def test_a_listed_failure_is_known_through_its_last_day(self):
        self.assertEqual(self.judge([("alpha", "run"), ("beta", "fail")], [self.entry()]), ("fail", []))

    def test_ctest_failure_element_counts_as_a_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            junit = pathlib.Path(tmp) / "junit.xml"
            junit.write_text('<testsuite><testcase name="beta" status="run"><failure/></testcase></testsuite>', encoding="utf-8")
            known = pathlib.Path(tmp) / "known.json"
            known.write_text(json.dumps({"entries": [self.entry()]}), encoding="utf-8")
            self.assertEqual(report.judge_failures(str(junit), str(known), self.TODAY), ("fail", []))

    def test_an_unlisted_failure_is_named(self):
        status, lines = self.judge([("beta", "fail"), ("gamma", "fail")], [self.entry()])
        self.assertEqual(status, "unlisted")
        self.assertEqual(lines, ["not on the known-failures list: gamma"])

    def test_an_expired_entry_no_longer_excuses(self):
        status, lines = self.judge([("beta", "fail")], [self.entry(until="2026-03-09")])
        self.assertEqual(status, "unlisted")
        self.assertIn("expired 2026-03-09: beta", lines[0])

    def test_an_entry_longer_than_14_days_excuses_nothing(self):
        for bad in (self.entry(added="2026-03-01", until="2026-03-16"),
                    self.entry(added="2026-03-20", until="2026-04-01")):
            self.assertEqual(self.judge([("beta", "fail")], [bad])[0], "unlisted", bad)

    def test_an_entry_without_an_issue_or_date_excuses_nothing(self):
        for bad in (self.entry(issue=""), self.entry(until=""), self.entry(until="soon")):
            self.assertEqual(self.judge([("beta", "fail")], [bad])[0], "unlisted", bad)

    def test_a_junit_file_that_names_no_failure_or_is_missing_is_unlisted(self):
        self.assertEqual(self.judge([("beta", "run")], [self.entry()])[0], "unlisted")
        self.assertEqual(report.judge_failures("/nonexistent.xml", "/nonexistent.json", self.TODAY)[0], "unlisted")

    def test_the_committed_list_is_well_formed(self):
        # Shape only: an expiry must turn the nightly red, not a pull request.
        report.load_known_failures(str(pathlib.Path(report.__file__).with_name("nightly_known_failures.json")))


class NothingRanIsRedTests(unittest.TestCase):
    """A nightly that did not test anything must never read as a pass."""

    def red(self, builds, tests):
        self.assertEqual(report.decide_shards(builds, tests)[0], "failure", (builds, tests))

    def test_a_lost_runner_leaves_no_record_and_is_red(self):
        self.red(["pass", ""], ["pass", ""])
        self.red(["", ""], ["", ""])

    def test_a_build_failure_is_red(self):
        self.red(["fail", "pass"], ["", "pass"])

    def test_an_empty_report_is_red(self):
        self.assertEqual(report.classify_ctest("", 0), "incomplete")
        self.red(["pass"], [report.classify_ctest("", 0)])

    def test_a_run_in_which_every_test_skipped_is_red(self):
        log = ("1/2 Test   #1: a ......***Skipped   0.01 sec\n2/2 Test   #2: b ......***Skipped   0.01 sec\n"
               "100% tests passed, 0 tests failed out of 2\n")
        self.assertEqual(report.classify_ctest(log, 0), "incomplete")


class RetireTests(unittest.TestCase):
    ENTRIES = {name: {} for name in ("passes", "fails", "gone")}

    def retire(self, shard_cases, previous, shards):
        with tempfile.TemporaryDirectory() as tmp:
            paths = []
            for index, cases in enumerate(shard_cases):
                path = pathlib.Path(tmp) / f"{index}.xml"
                path.write_text("<testsuite>%s</testsuite>" % "".join(
                    f'<testcase name="{n}" status="{s}"/>' for n, s in cases), encoding="utf-8")
                paths.append(str(path))
            return report.retire_entries(paths, self.ENTRIES, previous, shards)

    def test_a_third_pass_in_a_row_and_a_missing_name_are_reported(self):
        streaks, removals = self.retire([[("passes", "run")], [("fails", "fail")]], {"passes": 2, "fails": 2}, 2)
        self.assertEqual((streaks["passes"], streaks["fails"]), (3, 0))
        self.assertEqual([name for name, _ in removals], ["passes"])

    def test_a_name_must_be_absent_three_nightlies_to_be_reported(self):
        state = {}
        for night in (1, 2, 3):
            state, removals = self.retire([[("passes", "fail")], [("fails", "fail")]], state, 2)
            self.assertEqual([name for name, _ in removals], ["gone"] if night == 3 else [], night)

    def test_a_night_with_the_test_back_restarts_the_absence_count(self):
        state = {"absent:gone": 2}
        state, removals = self.retire([[("gone", "fail")]], state, 1)
        self.assertEqual(state["absent:gone"], 0)
        state, removals = self.retire([[("fails", "fail")]], state, 1)
        self.assertEqual(state["absent:gone"], 1)
        self.assertNotIn("gone", [name for name, _ in removals])

    def test_a_missing_shard_neither_retires_nor_resets(self):
        streaks, removals = self.retire([[("fails", "fail")]], {"passes": 2, "gone": 1}, 2)
        self.assertEqual((streaks["passes"], streaks["gone"], removals), (2, 1, []))

    def test_a_skip_is_not_a_pass(self):
        streaks, _ = self.retire([[("passes", "notrun"), ("fails", "run"), ("fails", "fail")]], {"passes": 2}, 1)
        self.assertEqual((streaks["passes"], streaks["fails"]), (0, 0))


class SkippedSummaryTests(unittest.TestCase):
    def test_skipped_tests_are_counted_and_all_named(self):
        log = "".join(f"{n}/45 Test  #{n}: t{n} ......***Skipped   0.01 sec\n" for n in range(1, 46))
        text = report.render_summary(report.parse_ctest_log(log), incomplete=False)
        self.assertIn("Skipped, so not verified (45):", text)
        self.assertIn("- t45: no reason recorded\n", text)


class SkipReasonTests(unittest.TestCase):
    CLAP = ("good {'scan-cost': 'CPU NOT MEASURED'} 12.0s\n"
            "NOT MEASURED: the scan-cost instruction budget. This virtual machine has no instruction "
            "counter; every other check ran and held.\n")

    def test_the_summary_says_why_the_clap_checker_was_skipped(self):
        log = "1/1 Test  #1: clap-conformance-checker ......***Skipped   9.00 sec\n"
        with tempfile.TemporaryDirectory() as tmp:
            junit = pathlib.Path(tmp) / "junit.xml"
            junit.write_text(
                '<testsuite><testcase name="clap-conformance-checker" status="notrun">'
                '<skipped message="SKIP_RETURN_CODE=77"/>'
                f"<system-out>{self.CLAP}</system-out></testcase></testsuite>", encoding="utf-8")
            text = report.render_summary(report.parse_ctest_log(log), incomplete=False,
                                         reasons=report.skip_reasons(str(junit)))
        self.assertIn("- clap-conformance-checker: NOT MEASURED: the scan-cost instruction budget.", text)

    def test_the_script_still_prints_that_line(self):
        script = pathlib.Path(__file__).resolve().parents[1] / "audio/clap-conformance/test_clap_conformance.py"
        self.assertIn('print("NOT MEASURED: the scan-cost instruction budget.', script.read_text(encoding="utf-8"))

    def test_a_catch2_skip_gives_its_message_and_silence_falls_back(self):
        catch2 = "SKIPPED:\nexplicitly with message:\n  no GPU adapter\n=====\ntest cases: 1 | 1 skipped\n"
        self.assertEqual(report.skip_reason(catch2, "SKIP_RETURN_CODE=4"), "no GPU adapter")
        self.assertEqual(report.skip_reason("", "SKIP_RETURN_CODE=4"), "SKIP_RETURN_CODE=4")
        self.assertEqual(report.skip_reasons("/nonexistent.xml"), {})


if __name__ == "__main__":
    unittest.main()
