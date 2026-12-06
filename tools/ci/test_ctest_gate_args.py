#!/usr/bin/env python3
"""Tests for the event-dependent ctest argument rules.

Two kinds of assertion live here, and the split matters.

PARITY tests pin the values the required gate used before these rules moved out
of inline workflow shell. They exist so a future edit to the rules cannot
quietly change what the required macOS gate excludes; if one of them fails, the
gate's behaviour changed and that has to be a deliberate, reviewed decision
rather than a side effect.

WIRING tests read `.github/workflows/build.yml` and assert the workflow
actually calls this module and actually passes both of its outputs to ctest. A
decision module that is correct but unreferenced is the exact failure this work
exists to prevent: a guard that cannot fire reads identically to a guard that
never needed to.
"""

from __future__ import annotations

import datetime as dt
import pathlib
import re
import shlex
import shutil
import tempfile
import subprocess
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import ctest_gate_args  # noqa: E402

SCRIPT = pathlib.Path(__file__).with_name("ctest_gate_args.py")
REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
BUILD_YML = REPO_ROOT / ".github" / "workflows" / "build.yml"

# The literal label set the workflow used for gate events before extraction.
LEGACY_GATE_LABEL_EXCLUDE = "validation|slow|performance|bench|quality-lab"
# The shared macOS hosts also drop the GPU-audio hardware-evidence tests: the
# gate compiles them, and only the owner runs them on a physical GPU.
SHARED_HOST_LABEL_EXCLUDE = LEGACY_GATE_LABEL_EXCLUDE + "|gpu-proof"
# The gate events additionally drop the source-only selftests, which the
# required `Enforce version & skill sync` context runs without a build.
GATE_LABEL_EXCLUDE = SHARED_HOST_LABEL_EXCLUDE + "|source-selftest"
# The literal label set the workflow used for every other event.
LEGACY_FULL_LABEL_EXCLUDE = "validation"


class LabelExcludeParityTests(unittest.TestCase):
    """The gate's label set must not move without someone choosing to move it."""

    def test_gate_events_keep_the_legacy_reduced_set(self) -> None:
        for event in ("pull_request", "workflow_dispatch", "merge_group"):
            for runner_os in ("macOS", "Linux", "Windows"):
                with self.subTest(event=event, runner_os=runner_os):
                    self.assertEqual(
                        ctest_gate_args.label_exclude(event, runner_os),
                        GATE_LABEL_EXCLUDE,
                    )

    def test_push_on_steady_hosted_runners_keeps_the_heavier_set(self) -> None:
        for runner_os in ("Linux", "Windows"):
            with self.subTest(runner_os=runner_os):
                self.assertEqual(
                    ctest_gate_args.label_exclude("push", runner_os),
                    LEGACY_FULL_LABEL_EXCLUDE,
                )

    def test_unknown_event_falls_back_to_the_heavier_set(self) -> None:
        self.assertEqual(
            ctest_gate_args.label_exclude("schedule", "Linux"),
            LEGACY_FULL_LABEL_EXCLUDE,
        )


class PushMacosLabelTests(unittest.TestCase):
    """A push builds macOS on the shared gate hosts, so it inherits their exclusions.

    Without this the push detector would run `performance`/`bench`/`quality-lab`
    on a host that runs concurrent build VMs, where those relative-timing tests
    measure load rather than the product. A detector that cries wolf gets muted,
    which would reproduce the blind spot it was added to close.
    """

    def test_push_macos_uses_the_shared_host_label_set(self) -> None:
        """Push drops the timing tests but keeps the source-only selftests.

        Push is the only lane that runs the whole macOS suite on main, so the
        source-selftest exclusion that shortens the gate must not reach it.
        """
        self.assertEqual(
            ctest_gate_args.label_exclude("push", "macOS"),
            SHARED_HOST_LABEL_EXCLUDE,
        )

    def test_runner_os_match_is_case_insensitive(self) -> None:
        for spelling in ("macOS", "macos", "MACOS", "Macos"):
            with self.subTest(spelling=spelling):
                self.assertEqual(
                    ctest_gate_args.label_exclude("push", spelling),
                    SHARED_HOST_LABEL_EXCLUDE,
                )


class StopOnFailureTests(unittest.TestCase):
    def test_merge_group_stops_at_the_first_failure(self) -> None:
        self.assertEqual(
            ctest_gate_args.stop_on_failure("merge_group"),
            "--stop-on-failure",
        )

    def test_push_runs_the_whole_suite(self) -> None:
        """Push is the only complete macOS signal, so it must not stop early."""
        self.assertEqual(ctest_gate_args.stop_on_failure("push"), "")

    def test_non_gate_events_do_not_stop_early(self) -> None:
        for event in ("pull_request", "workflow_dispatch", "schedule", ""):
            with self.subTest(event=event):
                self.assertEqual(ctest_gate_args.stop_on_failure(event), "")


class LinuxTestQuarantineTests(unittest.TestCase):
    RECORDS = (
        {"name": "a parked case (with) regex+chars", "record": "test-record-1",
         "expires": dt.date(2099, 1, 2)},
        {"name": "another parked case", "record": "test-record-2",
         "expires": dt.date(2099, 1, 9)},
    )

    def parked(self, records=RECORDS):
        return mock.patch.object(ctest_gate_args, "LINUX_TEST_QUARANTINES", records)

    def test_no_records_exclude_nothing(self) -> None:
        with self.parked(()):
            self.assertEqual(ctest_gate_args.linux_test_exclude("Linux", dt.date(2099, 1, 1)), "")

    def test_linux_excludes_exactly_the_parked_names_anchored(self) -> None:
        with self.parked():
            exclude = ctest_gate_args.linux_test_exclude("Linux", dt.date(2099, 1, 1))
        self.assertEqual(
            exclude,
            "^a\\ parked\\ case\\ \\(with\\)\\ regex\\+chars$|^another\\ parked\\ case$",
        )
        pattern = re.compile(exclude)
        self.assertTrue(pattern.search("another parked case"))
        self.assertIsNone(pattern.search("another parked case, longer"))

    def test_macos_and_other_platforms_exclude_nothing(self) -> None:
        with self.parked():
            for runner_os in ("macOS", "Windows", "", "linux-host"):
                with self.subTest(runner_os=runner_os):
                    self.assertEqual(ctest_gate_args.linux_test_exclude(runner_os), "")

    def test_expired_entry_fails_closed_with_its_record(self) -> None:
        with self.parked():
            # The day before the first expiry still excludes.
            self.assertTrue(ctest_gate_args.linux_test_exclude("Linux", dt.date(2099, 1, 1)))
            with self.assertRaisesRegex(RuntimeError,
                                        "expired Linux test quarantine: .*test-record-1"):
                ctest_gate_args.linux_test_exclude("Linux", dt.date(2099, 1, 2))

    def test_decide_carries_the_linux_exclusion(self) -> None:
        with self.parked():
            self.assertEqual(ctest_gate_args.decide("pull_request", "macOS")["test_exclude"], "")
            self.assertIn("another", ctest_gate_args.decide("pull_request", "Linux")["test_exclude"])


class ShellOutputTests(unittest.TestCase):
    def _run(self, *args: str) -> str:
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), *args],
            text=True,
            capture_output=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        return proc.stdout

    def test_shell_output_is_eval_safe(self) -> None:
        """The workflow `eval`s this output, so it must survive shlex round-trip."""
        out = self._run("--event-name", "merge_group", "--runner-os", "macOS")
        parsed = dict(
            token.split("=", 1) for token in shlex.split(out.replace("\n", " "))
        )
        self.assertEqual(parsed["label_exclude"], GATE_LABEL_EXCLUDE)
        self.assertEqual(parsed["stop_on_failure"], "--stop-on-failure")

    def test_empty_stop_flag_round_trips_as_an_empty_token(self) -> None:
        """An unquoted empty value would vanish and shift the eval'd assignments."""
        out = self._run("--event-name", "push", "--runner-os", "Linux")
        self.assertIn("stop_on_failure=''", out)

    def test_json_format(self) -> None:
        import json

        payload = json.loads(
            self._run("--event-name", "push", "--runner-os", "macOS", "--format", "json")
        )
        self.assertEqual(payload["label_exclude"], SHARED_HOST_LABEL_EXCLUDE)
        self.assertEqual(payload["stop_on_failure"], "")


class AffectedSlowTests(unittest.TestCase):
    """A required `slow-affected` proof joins the gate suite; nothing else moves."""

    def test_the_gate_admits_the_proof_by_anchoring_slow_only(self) -> None:
        for event in ("merge_group", "pull_request", "workflow_dispatch"):
            with self.subTest(event=event):
                admitted = ctest_gate_args.label_exclude(event, "macOS", affected_slow=True)
                self.assertEqual(admitted, GATE_LABEL_EXCLUDE.replace("slow", "^slow$"))

    def test_control_an_unrequired_proof_keeps_the_default_set(self) -> None:
        self.assertEqual(ctest_gate_args.label_exclude("merge_group", "macOS"),
                         GATE_LABEL_EXCLUDE)
        # Non-gate lanes never change: they already run or exclude by their own set.
        for event, runner in (("push", "macOS"), ("push", "Linux"), ("schedule", "Linux")):
            with self.subTest(event=event):
                self.assertEqual(
                    ctest_gate_args.label_exclude(event, runner, affected_slow=True),
                    ctest_gate_args.label_exclude(event, runner))

    def test_cli_reads_the_classifier_output(self) -> None:
        def run(*extra: str) -> str:
            proc = subprocess.run(
                [sys.executable, str(SCRIPT), "--event-name", "merge_group",
                 "--runner-os", "macOS", *extra],
                capture_output=True, text=True, check=True)
            return dict(token.split("=", 1) for token in
                        shlex.split(proc.stdout.replace("\n", " ")))["label_exclude"]

        self.assertIn("^slow$", run("--affected-slow", "true"))
        for value in ("false", "", "True-ish"):
            with self.subTest(value=value):
                self.assertEqual(run("--affected-slow", value), GATE_LABEL_EXCLUDE)

    @unittest.skipUnless(shutil.which("cmake") and shutil.which("ctest"),
                         "needs cmake and ctest to read ctest's own label filter")
    def test_ctest_itself_selects_the_proof_only_when_admitted(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            src, build = pathlib.Path(tmp, "src"), pathlib.Path(tmp, "build")
            src.mkdir()
            (src / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.16)\nproject(p NONE)\nenable_testing()\n"
                "foreach(t plain slow proof)\n"
                "  add_test(NAME ${t} COMMAND ${CMAKE_COMMAND} -E true)\nendforeach()\n"
                'set_tests_properties(slow PROPERTIES LABELS "slow")\n'
                'set_tests_properties(proof PROPERTIES LABELS '
                f'"{ctest_gate_args.AFFECTED_SLOW_LABEL};x")\n')
            subprocess.run(["cmake", "-S", str(src), "-B", str(build)], check=True,
                           capture_output=True)

            def selected(affected: bool) -> set[str]:
                import json
                exclude = ctest_gate_args.label_exclude("merge_group", "macOS", affected)
                out = subprocess.run(
                    ["ctest", "--test-dir", str(build), "--show-only=json-v1",
                     "-LE", exclude], check=True, capture_output=True, text=True).stdout
                return {t["name"] for t in json.loads(out)["tests"]}

            self.assertEqual(selected(False), {"plain"})
            self.assertEqual(selected(True), {"plain", "proof"})


class AffectedSlowWiringTests(unittest.TestCase):
    def test_the_full_suite_passes_the_classifier_output(self) -> None:
        text = BUILD_YML.read_text(encoding="utf-8")
        step = text[text.index("- name: Test (non-Windows)"):]
        step = step[:step.index("\n      - name:")]
        self.assertIn("AFFECTED_SLOW: ${{ needs.classify.outputs."
                      "agent_capability_installed_sdk_required }}", step)
        self.assertIn('--affected-slow "${AFFECTED_SLOW:-false}"', step)

    def test_the_separate_step_is_left_to_fast_tier_heads(self) -> None:
        text = BUILD_YML.read_text(encoding="utf-8")
        step = text[text.index("- name: Test installed SDK capability contract"):]
        condition = step[:step.index("run:")]
        self.assertIn("github.event_name == 'pull_request'", condition)
        self.assertIn("steps.pr_suite.outputs.suite != 'full'", condition)
        self.assertNotIn("merge_group", condition)


BASE = "b" * 40
HEAD = "h" * 40
MOVED = "m" * 40


def _ready(**overrides):
    values = dict(
        armed=True, base_ref="main", event_base_sha=BASE, base_tip_sha=BASE,
        event_head_sha=HEAD, live_head_sha=HEAD,
    )
    values.update(overrides)
    return ctest_gate_args.pr_suite(**values)


class PrSuiteTests(unittest.TestCase):
    """The full suite runs on a pull-request head only when its receipt can land."""

    def test_ready_head_runs_the_full_suite(self) -> None:
        self.assertEqual(_ready()[0], "full")

    def test_unarmed_head_keeps_the_fast_tier(self) -> None:
        self.assertEqual(_ready(armed=False), ("fast", "not armed for auto-merge"))

    def test_moved_base_keeps_the_fast_tier(self) -> None:
        # The receipt names the exact base; a moved main can never consume it.
        suite, reason = _ready(base_tip_sha=MOVED)
        self.assertEqual(suite, "fast")
        self.assertIn("base branch moved", reason)

    def test_superseded_head_keeps_the_fast_tier(self) -> None:
        suite, reason = _ready(live_head_sha=MOVED)
        self.assertEqual(suite, "fast")
        self.assertIn("newer commit", reason)

    def test_branch_without_a_merge_queue_keeps_the_fast_tier(self) -> None:
        self.assertEqual(_ready(base_ref="develop/x")[0], "fast")

    def test_missing_event_shas_never_match(self) -> None:
        self.assertEqual(_ready(event_base_sha="", base_tip_sha="")[0], "fast")
        self.assertEqual(_ready(event_head_sha="", live_head_sha="")[0], "fast")


def _fake_fetch(pull, ref):
    calls = []

    def fetch(path):
        calls.append(path)
        if path.startswith("repos/o/r/pulls/"):
            if isinstance(pull, Exception):
                raise pull
            return pull
        if path.startswith("repos/o/r/git/ref/heads/"):
            if isinstance(ref, Exception):
                raise ref
            return ref
        raise AssertionError(f"unexpected fetch {path}")
    fetch.calls = calls
    return fetch


def _pull(auto_merge=None, head=HEAD, base_ref="main"):
    return {"auto_merge": auto_merge, "head": {"sha": head}, "base": {"ref": base_ref}}


class PrSuiteProbeTests(unittest.TestCase):
    def _probe(self, fetch):
        return ctest_gate_args.probe_pr_suite(
            fetch, repository="o/r", number="7", event_base_sha=BASE,
            event_head_sha=HEAD)

    def test_armed_pull_request_on_current_main_is_full(self) -> None:
        fetch = _fake_fetch(_pull(auto_merge={"merge_method": "merge"}),
                            {"object": {"sha": BASE}})
        self.assertEqual(self._probe(fetch)[0], "full")
        self.assertEqual(fetch.calls, ["repos/o/r/pulls/7", "repos/o/r/git/ref/heads/main"])

    def test_null_auto_merge_is_not_armed(self) -> None:
        fetch = _fake_fetch(_pull(auto_merge=None), {"object": {"sha": BASE}})
        self.assertEqual(self._probe(fetch)[0], "fast")

    def test_armed_but_main_moved_is_fast(self) -> None:
        fetch = _fake_fetch(_pull(auto_merge={}), {"object": {"sha": MOVED}})
        self.assertEqual(self._probe(fetch)[0], "fast")

    def test_unreadable_state_fails_closed_to_fast(self) -> None:
        for fetch in (
            _fake_fetch(OSError("network down"), {"object": {"sha": BASE}}),
            _fake_fetch(_pull(auto_merge={}), OSError("404")),
            _fake_fetch({"auto_merge": {}}, {"object": {"sha": BASE}}),
            _fake_fetch(["not", "an", "object"], {"object": {"sha": BASE}}),
        ):
            suite, reason = self._probe(fetch)
            self.assertEqual(suite, "fast")
            self.assertIn("unavailable", reason)

    def test_cli_outside_a_pull_request_is_fast_without_a_probe(self) -> None:
        out = subprocess.run(
            [sys.executable, str(SCRIPT), "--event-name", "merge_group", "--pr-suite"],
            check=True, capture_output=True, text=True,
            env={"PATH": "/usr/bin:/bin"},
        ).stdout
        self.assertIn("pr_suite=fast", out)


class PrSuiteWorkflowWiringTests(unittest.TestCase):
    """The decision is inert unless the Test step and the issuer consume it."""

    @classmethod
    def setUpClass(cls) -> None:
        if not BUILD_YML.is_file():
            raise unittest.SkipTest(f"{BUILD_YML} not present")
        text = BUILD_YML.read_text(encoding="utf-8")
        cls.decide = text.split("- name: Decide pull-request test suite", 1)[1].split(
            "\n      - name:", 1)[0]
        cls.test = text.split("- name: Test (non-Windows)", 1)[1].split(
            "\n        run: |", 1)[0]

    def test_decision_step_calls_the_probe_on_pull_requests(self) -> None:
        self.assertIn("id: pr_suite", self.decide)
        self.assertIn("--pr-suite", self.decide)
        self.assertIn("github.event_name == 'pull_request'", self.decide)
        self.assertIn('echo "suite=$pr_suite" >> "$GITHUB_OUTPUT"', self.decide)

    def test_full_suite_on_a_pull_request_is_gated_by_the_decision(self) -> None:
        self.assertIn("steps.pr_suite.outputs.suite == 'full'", self.test)

    def test_armed_full_suite_failure_gates_while_fast_pr_stays_advisory(self) -> None:
        self.assertIn(
            "continue-on-error: ${{ github.event_name == 'pull_request' && steps.pr_suite.outputs.suite != 'full' }}",
            self.test,
        )


class WorkflowWiringTests(unittest.TestCase):
    """The rules above are inert unless build.yml actually uses them."""

    @classmethod
    def setUpClass(cls) -> None:
        if not BUILD_YML.is_file():
            raise unittest.SkipTest(f"{BUILD_YML} not present")
        cls.text = BUILD_YML.read_text(encoding="utf-8")

    def test_workflow_invokes_the_decision_script(self) -> None:
        self.assertTrue(
            "tools/ci/ctest_gate_args.py" in self.text,
            "build.yml no longer calls the ctest gate-argument rules; the "
            "stop-on-failure and label-set decisions would silently revert.",
        )

    def test_ctest_command_consumes_the_stop_flag(self) -> None:
        """The flag must reach the ctest command line, not merely be computed."""
        # Only the FULL-suite run is in scope. The workflow also issues
        # single-test `-R` invocations for targeted contract checks, and
        # stopping those at the first failure would mean nothing.
        suite_lines = [
            line
            for line in self.text.splitlines()
            if re.search(r"^\s*ctest --test-dir", line)
            and '-LE "$label_exclude"' in line
        ]
        self.assertTrue(
            suite_lines,
            "no full-suite ctest invocation (the one passing -LE "
            '"$label_exclude") found in build.yml',
        )
        for line in suite_lines:
            self.assertIn(
                "${stop_on_failure}",
                line,
                "the non-Windows ctest command does not pass the computed "
                "stop-on-failure flag, so a merge_group batch would still run "
                "the whole suite after it already knows it failed.",
            )

    def test_ctest_command_consumes_the_label_exclude(self) -> None:
        self.assertTrue(
            re.search(r'ctest --test-dir "\$PULP_BUILD_DIR".*-LE "\$label_exclude"', self.text),
            "the non-Windows ctest command no longer passes the computed label set.",
        )

    def test_linux_quarantine_output_reaches_full_suite_exclude(self) -> None:
        self.assertIn('if [ -n "${test_exclude:-}" ]; then', self.text)
        self.assertIn('exclude="${exclude}|${test_exclude}"', self.text)
        self.assertIn('--exclude-regex "$exclude"', self.text)

    def test_workflow_no_longer_hardcodes_the_gate_label_set(self) -> None:
        """A leftover inline copy would be a second source of truth, free to drift."""
        self.assertFalse(
            f'label_exclude="{LEGACY_GATE_LABEL_EXCLUDE}"' in self.text,
            "build.yml still assigns the gate label set inline; that copy will "
            "drift from the tested rules.",
        )


if __name__ == "__main__":
    unittest.main()
