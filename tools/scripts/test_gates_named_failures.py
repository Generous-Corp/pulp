#!/usr/bin/env python3
"""Self-test what gates.sh reports: the named failure summary and stage timings."""

from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
GATES = ROOT / "tools/scripts/gates.sh"


class GatesNamedFailuresTest(unittest.TestCase):
    def test_every_failure_uses_gate_fail(self) -> None:
        source = GATES.read_text(encoding="utf-8")
        assignments = [
            line
            for line in source.splitlines()
            if re.search(r"\bfail=1\b", line)
        ]
        self.assertEqual(
            assignments,
            ['gate_fail() { fail=1; failed_gates+=("$1"); }'],
            "gates.sh contains a bare fail=1 outside gate_fail",
        )

    def test_summary_names_two_injected_failures(self) -> None:
        source = GATES.read_text(encoding="utf-8")
        helper = re.search(r"(?m)^gate_fail\(\) \{[^\n]*\}$", source)
        self.assertIsNotNone(helper, "gate_fail helper is missing")
        summary = re.search(
            r"(?ms)^    failed_gates_joined=.*?^    echo \"gates: failed:.*?$",
            source,
        )
        self.assertIsNotNone(summary, "named failure summary is missing")
        script = "\n".join(
            [
                "fail=0",
                "failed_gates=()",
                helper.group(0),
                'gate_fail "injected alpha"',
                'gate_fail "injected beta"',
                summary.group(0).replace("    ", ""),
            ]
        )
        result = subprocess.run(
            ["bash", "-c", script],
            check=False,
            capture_output=True,
            text=True,
            encoding="utf-8",
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "gates: failed: injected alpha, injected beta",
            result.stdout + result.stderr,
        )


WATCHDOG = "shipyard PR stall-watchdog self-tests"
SKILL = "skill-sync check"


@unittest.skipUnless(os.name == "posix" and shutil.which("bash"), "needs bash and process groups")
class StageTimingTests(unittest.TestCase):
    """The real gates.sh in a throwaway repo whose checks are stand-ins."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = pathlib.Path(tmp.name)
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("PULP_", "GIT_", "LANE_FINISHER_", "LEASED_"))}
        self.env["PYTHON"] = sys.executable
        for rel in ("tools/scripts/gates.sh", "tools/scripts/gate_host_policy.sh"):
            self.write(rel, (ROOT / rel).read_text(encoding="utf-8"))
        for rel in ("tools/scripts/version_bump_check.py", "tools/scripts/skill_sync_check.py",
                    "tools/scripts/sdk_public_surface_check.py",
                    "tools/scripts/versioning.json", "tools/scripts/vellum_boundary_lint.py",
                    "tools/scripts/test_shipyard_pr_watchdog.py",
                    "tools/ui-build/lint/clean_output_lint.py"):
            self.write(rel, "")
        fake = self.root / "tartci"
        self.write("tartci", "#!/bin/sh\necho TARTCI_SERVES_GATE=1\necho TARTCI_ROLE=light\n")
        fake.chmod(0o755)
        self.env["PULP_TARTCI_BIN"] = str(fake)
        for args in (("init", "-q"), ("add", "-A"), ("commit", "-qm", "Fixture")):
            subprocess.check_call(["git", "-c", "user.name=Test", "-c", "user.email=test@example.org",
                                   *args], cwd=self.root, env=self.env)

    def write(self, rel: str, text: str) -> None:
        target = self.root / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")

    def records(self) -> list[dict]:
        logs = sorted((self.root / "build/gates-stages").glob("*.jsonl"))
        self.assertEqual(len(logs), 1, logs)
        return [json.loads(line) for line in logs[0].read_text(encoding="utf-8").splitlines()]

    def results(self, records: list[dict]) -> dict[str, str]:
        return {r["stage"]: r["result"] for r in records if r["type"] == "stage_end"}

    def run_gates(self) -> subprocess.CompletedProcess:
        return subprocess.run(["bash", "tools/scripts/gates.sh", "HEAD"], cwd=self.root, env=self.env,
                              capture_output=True, encoding="utf-8", timeout=60)

    def assert_complete(self, records: list[dict]) -> None:
        started = [r["stage"] for r in records if r["type"] == "stage_start"]
        ended = [r["stage"] for r in records if r["type"] == "stage_end"]
        self.assertEqual(started, ended)
        for r in records:
            if r["type"] == "stage_end":
                self.assertGreaterEqual(r["duration_s"], 0)
                self.assertTrue(r["started"] <= r["ended"], r)
        self.assertEqual((records[0]["type"], records[-1]["type"]), ("run_start", "run_end"))

    def test_a_passing_run_times_every_stage_and_lists_the_slowest_five(self) -> None:
        self.write("tools/scripts/skill_sync_check.py", "import time\ntime.sleep(1.2)\n")
        proc = self.run_gates()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        records = self.records()
        self.assert_complete(records)
        self.assertEqual(records[-1]["result"], "passed")
        results = self.results(records)
        self.assertEqual((results[WATCHDOG], results[SKILL]), ("pass", "pass"))
        slow = next(r for r in records if r["type"] == "stage_end" and r["stage"] == SKILL)
        self.assertGreaterEqual(slow["duration_s"], 1.0)
        self.assertRegex(proc.stderr, rf"\[stage\] start \S+Z {SKILL}\n")
        self.assertRegex(proc.stderr, rf"\[stage\] end   \S+Z {SKILL}: pass in [0-9.]+s\n")
        table = proc.stderr.split("gates: slowest stages (seconds, result, stage)\n")[1].split("\n\n")[0]
        rows = table.splitlines()
        self.assertEqual(len(rows), 5, table)
        self.assertIn(SKILL, rows[0])
        seconds = [float(row.split()[0]) for row in rows]
        self.assertEqual(seconds, sorted(seconds, reverse=True))
        self.assertLess(proc.stderr.index("gates: slowest stages"), proc.stderr.index("gates: ✓"))

    def test_a_failing_stage_is_named_and_later_stages_still_run(self) -> None:
        self.write("tools/scripts/skill_sync_check.py", "raise SystemExit(1)\n")
        proc = self.run_gates()
        self.assertEqual(proc.returncode, 1, proc.stderr)
        records = self.records()
        self.assert_complete(records)
        self.assertEqual(records[-1]["result"], "failed")
        results = self.results(records)
        self.assertEqual(results[SKILL], "fail")
        self.assertEqual(results["version-bump check"], "pass")

    def test_a_check_that_did_not_run_is_not_recorded_as_a_pass(self) -> None:
        self.write("tools/scripts/vellum_watch_preflight.py", "raise SystemExit(13)\n")
        proc = self.run_gates()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.results(self.records())["vellum watch-event coverage"], "not_checked")

    def test_an_early_exit_is_a_failed_stage_not_an_interrupted_one(self) -> None:
        self.write("tools/scripts/gate_python_deps_check.py", "raise SystemExit(3)\n")
        proc = self.run_gates()
        self.assertEqual(proc.returncode, 3, proc.stderr)
        records = self.records()
        self.assert_complete(records)
        self.assertEqual(self.results(records), {"gate python selection and deps": "fail"})
        self.assertEqual(records[-1]["result"], "failed")

    def interrupt(self, shell: str, signum: int) -> list[dict]:
        """Signal the process group while skill-sync is running."""
        ready = self.root / "ready"
        self.write("tools/scripts/skill_sync_check.py",
                   "import pathlib, time\npathlib.Path('ready').touch()\ntime.sleep(30)\n")
        proc = subprocess.Popen([shell, "tools/scripts/gates.sh", "HEAD"], cwd=self.root, env=self.env,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True,
                                preexec_fn=lambda: signal.signal(signal.SIGINT, signal.SIG_DFL))
        try:
            deadline = time.monotonic() + 30
            while not ready.exists() and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(ready.exists(), "the slow stage never started")
            os.killpg(proc.pid, signum)
            self.assertNotEqual(proc.wait(timeout=20), 0)
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait()
        return self.records()

    def assert_partial(self, records: list[dict]) -> None:
        self.assertEqual(self.results(records)[WATCHDOG], "pass")
        started = [r["stage"] for r in records if r["type"] == "stage_start"]
        self.assertEqual(started[-1], SKILL)

    def test_an_interrupted_run_records_the_stage_it_was_in(self) -> None:
        shells = [s for s in ("/bin/bash", shutil.which("bash")) if os.path.exists(s)]
        for shell in dict.fromkeys(shells):
            for signum in (signal.SIGINT, signal.SIGTERM):
                with self.subTest(shell=shell, signal=signum.name):
                    shutil.rmtree(self.root / "build", ignore_errors=True)
                    (self.root / "ready").unlink(missing_ok=True)
                    records = self.interrupt(shell, signum)
                    self.assert_partial(records)
                    self.assert_complete(records)
                    self.assertEqual(self.results(records)[SKILL], "interrupted")
                    self.assertEqual(records[-1]["result"], "interrupted")

    def test_a_killed_run_keeps_every_line_written_before_it(self) -> None:
        records = self.interrupt(shutil.which("bash"), signal.SIGKILL)
        self.assert_partial(records)
        self.assertNotIn(SKILL, self.results(records))
        self.assertNotIn("run_end", [r["type"] for r in records])


if __name__ == "__main__":
    unittest.main()
