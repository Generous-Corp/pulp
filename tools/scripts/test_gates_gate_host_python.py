#!/usr/bin/env python3
"""Self-test: on a gate host, gates.sh runs the build-free Python lanes and still refuses the heavy ones.

The blocks under test are cut out of gates.sh and run in bash against a fake
checkout whose source_selftests.py records its argv and exits with a chosen
status, with tartci faked to report the role under test. Nothing here depends
on the real host's role.
"""

from __future__ import annotations

import os
import re
import signal
import stat
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
import unittest.mock
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import process_liveness  # noqa: E402

GATES = (HERE / "gates.sh").read_text(encoding="utf-8")
# Admission state belongs to the outer gate, not these fixture subprocesses.
for _key in list(os.environ):
    if _key.startswith(("LEASED_BUILD_", "PULP_GATE_CALLER_LEASE", "PULP_TARTCI_LEASE_")) or _key in (
        "PULP_BUILD_JOBS", "CMAKE_BUILD_PARALLEL_LEVEL", "CTEST_PARALLEL_LEVEL",
        "CARGO_BUILD_JOBS", "PULP_DIFF_COVER_TEST_JOBS", "PULP_GATES_GATE_HOST_CAP_S",
    ):
        os.environ.pop(_key)


def block(pattern: str) -> str:
    match = re.search(pattern, GATES, re.MULTILINE | re.DOTALL)
    assert match, pattern
    return match.group(0)


HEAD = block(r"^gate_host_builds_skipped=0\n.*?^fi$")
COVERED = block(r"^covered_by_required_ci\(\) \{.*?^\}$")
SRC_LANES = block(r'^if \[ "\$gate_host_python_lanes" -eq 1 \] && \[ -f "\$ROOT/tools/ci/source_selftests.py".*?^fi$')
SYNC_JOB = block(r'^if \[ -f "\$ROOT/tools/ci/sync_job_parity.json" \].*?^fi$')

FAKE_SELFTESTS = """#!/usr/bin/env python3
import os, sys
with open(os.environ["RECORD"], "a", encoding="utf-8") as record:
    record.write(" ".join(sys.argv[1:]) + "\\n")
lane = "sync-job" if "--sync-job" in sys.argv else next(
    (name for name, flag in (("pr-fast", "--drift-fast"), ("ctest-python", "--ctest-python"),
                             ("workflow-lint", "--workflow")) if flag in sys.argv), "manifest")
if lane in os.environ.get("FAIL_LANES", "").split(","):
    print("FAIL: deliberately failing selftest in lane " + lane)
    sys.exit(1)
if lane in os.environ.get("FAIL_THEN_TIMEOUT_LANES", "").split(","):
    print("   1/2 broken ... ***Failed 0.01 sec", flush=True)
    sys.exit(124)
if lane in os.environ.get("HANG_LANES", "").split(","):
    import time
    time.sleep(60)
print("source-selftests: 1 passed, 0 skipped, 0 failed, 0 pre-existing on base, out of 1 in 0.0s")
"""


def tartci(role: str, serves: str = "1") -> str:
    return f'#!/bin/sh\necho "TARTCI_SERVES_GATE={serves}"\necho "TARTCI_ROLE={role}"\n'


class GateHostPythonLanes(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name).resolve() / "repo"
        for rel, text in {
            "tools/ci/source_selftests.py": FAKE_SELFTESTS,
            "tools/ci/sync_job_parity.json": "{}\n",
            "tools/scripts/gate_host_policy.sh": (HERE / "gate_host_policy.sh").read_text(encoding="utf-8"),
            "tools/scripts/run_capped.py": (HERE / "run_capped.py").read_text(encoding="utf-8"),
            ".github/workflows/workflow-lint.yml": "name: x\n",
        }.items():
            path = self.root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        for cmd in (["git", "init", "-q", "-b", "main"], ["git", "add", "-A"],
                    ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-m", "x"]):
            subprocess.run(cmd, cwd=self.root, check=True, capture_output=True)
        self.record = self.root.parent / "record.txt"

    def run_blocks(self, role: str, *, fail: str = "", hang: str = "", fail_then_timeout: str = "", **env: str) -> tuple[subprocess.CompletedProcess, list[str]]:
        fake = self.root.parent / "tartci"
        fake.write_text(tartci(role), encoding="utf-8")
        fake.chmod(fake.stat().st_mode | stat.S_IXUSR)
        script = textwrap.dedent(f"""
            set -u
            ROOT={self.root}; PYTHON=python3; BASE=HEAD
            source "$ROOT/tools/scripts/gate_host_policy.sh"
            fail=0; failed_gates=(); gate_fail() {{ fail=1; failed_gates+=("$1"); }}
            not_checked_log="$ROOT/not-checked.log"
            : > "$not_checked_log"
            stage_begin() {{ :; }}
            stage_end() {{ :; }}
            record_ctest_failures() {{ :; }}
            ci_covered_suites=""
            {COVERED}
            {HEAD}
            {SRC_LANES}
            {SYNC_JOB}
            echo "RESULT fail=$fail failed=${{failed_gates[*]-}}"
            echo "NOTCHECKED<<"; cat "$not_checked_log"; echo ">>"
        """)
        proc = subprocess.run(["bash", "-c", script], capture_output=True, text=True, encoding="utf-8", check=False,
                              env={**os.environ, "PULP_TARTCI_BIN": str(fake), "RECORD": str(self.record),
                                   "FAIL_LANES": fail, "HANG_LANES": hang,
                                   "FAIL_THEN_TIMEOUT_LANES": fail_then_timeout, **env})
        calls = self.record.read_text(encoding="utf-8").splitlines() if self.record.exists() else []
        return proc, calls

    def test_dev_overflow_runs_every_python_lane_at_low_priority_two_jobs(self) -> None:
        proc, calls = self.run_blocks("dev-overflow")
        self.assertIn("RESULT fail=0", proc.stdout, proc.stderr)
        self.assertEqual(len(calls), 5, calls)  # manifest, workflow-lint, pr-fast, ctest-python, sync-job
        for call in calls:
            self.assertIn("--jobs 2", call)
        self.assertIn("--sync-job", calls[-1])
        self.assertNotIn("--sync-job-checks-only", calls[-1], "the fixture tests must run, not just the checks")
        self.assertIn("[gate-host] REFUSED compiles, a kept build-gate configure and diff-coverage", proc.stderr)

    def test_dev_overflow_failing_selftest_fails_the_gate(self) -> None:
        for lane in ("manifest", "pr-fast", "sync-job"):
            with self.subTest(lane=lane):
                self.record.unlink(missing_ok=True)
                proc, _ = self.run_blocks("dev-overflow", fail=lane)
                self.assertIn("RESULT fail=1", proc.stdout, proc.stderr)
                self.assertIn("deliberately failing selftest", proc.stderr)

    def test_control_the_same_failure_passes_when_the_selftests_pass(self) -> None:
        proc, _ = self.run_blocks("dev-overflow", fail="no-such-lane")
        self.assertIn("RESULT fail=0", proc.stdout, proc.stderr)

    def test_the_lanes_really_run_at_nice_19(self) -> None:
        # The fake selftest runs as run_capped.py's child; its niceness is the proof.
        probe = self.root / "tools/ci/source_selftests.py"
        probe.write_text("import os,sys\nopen(os.environ['RECORD'],'a').write('nice=%d\\n' % os.getpriority(os.PRIO_PROCESS, 0))\n", encoding="utf-8")
        _, calls = self.run_blocks("dev-overflow")
        if priority_change_allowed():
            self.assertIn("nice=19", calls)
        else:
            # A sandbox that denies setpriority runs the lane at the caller's niceness.
            self.assertIn(f"nice={os.getpriority(os.PRIO_PROCESS, 0)}", calls)

    def test_no_lane_runs_under_taskpolicy_which_throttles_disk_reads(self) -> None:
        # A recording taskpolicy first on PATH: `-b` and `-c utility` both slow
        # disk reads on macOS until whole-tree scans pass their timeouts.
        used = self.root.parent / "taskpolicy-used"
        fakes = self.root.parent / "fakes"
        fakes.mkdir()
        fake = fakes / "taskpolicy"
        fake.write_text("#!/bin/sh\nprintf '%s\\n' \"$*\" >> \"$TASKPOLICY_USED\"\nshift 2\nexec \"$@\"\n",
                        encoding="utf-8")
        fake.chmod(0o755)
        env = {"PATH": f"{fakes}{os.pathsep}{os.environ.get('PATH', '')}", "TASKPOLICY_USED": str(used)}
        proc, calls = self.run_blocks("dev-overflow", **env)
        self.assertEqual(len(calls), 5, proc.stderr)
        self.assertFalse(used.exists(), used.read_text(encoding="utf-8") if used.exists() else "")
        # Control: the recorder is the taskpolicy a lane would have found.
        subprocess.run(["taskpolicy", "-c", "utility", "true"], check=True, env={**os.environ, **env})
        self.assertEqual(used.read_text(encoding="utf-8"), "-c utility true\n")

    def test_a_lane_that_hits_the_wall_time_cap_is_not_checked_not_failed(self) -> None:
        proc, _ = self.run_blocks("dev-overflow", hang="pr-fast", PULP_GATES_GATE_HOST_CAP_S="1")
        self.assertIn("RESULT fail=0", proc.stdout, proc.stderr)
        self.assertIn("[pr-fast] NOT CHECKED: exceeded the 1s gate-host wall-time cap", proc.stdout)

    def test_a_capped_sync_job_is_listed_not_checked_not_silently_passed(self) -> None:
        proc, _ = self.run_blocks("dev-overflow", hang="sync-job", PULP_GATES_GATE_HOST_CAP_S="1")
        self.assertIn("RESULT fail=0", proc.stdout, proc.stderr)
        self.assertIn("[sync-job] NOT CHECKED: exceeded the 1s gate-host wall-time cap", proc.stdout)

    def test_a_capped_lane_that_already_failed_fails_the_gate(self) -> None:
        for lane in ("manifest", "sync-job"):
            with self.subTest(lane=lane):
                self.record.unlink(missing_ok=True)
                # Supply the failing log and timeout status together. With a real
                # one-second deadline the interpreter can time out before the
                # marker exists, testing the opposite case on a loaded VM.
                # The tests above exercise real timeouts without a failure.
                proc, _ = self.run_blocks("dev-overflow", fail_then_timeout=lane)
                self.assertIn("broken ... ***Failed", proc.stderr)
                self.assertIn("RESULT fail=1", proc.stdout, proc.stderr)
                self.assertNotIn(f"[{lane}] NOT CHECKED", proc.stdout)

    def test_a_gate_host_never_runs_a_compiling_suite_and_honours_a_lower_job_count(self) -> None:
        _, calls = self.run_blocks("dev-overflow")
        self.assertTrue(all(call.endswith("--jobs 2 --no-compile --shared-host-labels --time-limit-scale 3") for call in calls), calls)
        self.record.unlink(missing_ok=True)
        _, calls = self.run_blocks("dev-overflow", PULP_BUILD_JOBS="1")
        self.assertTrue(all(call.endswith("--jobs 1 --no-compile --shared-host-labels --time-limit-scale 3") for call in calls), calls)
        self.record.unlink(missing_ok=True)
        _, calls = self.run_blocks("light")
        self.assertTrue(all("--no-compile" not in call and "--shared-host-labels" not in call for call in calls),
                        "a light host may run them")
        self.assertTrue(all("--time-limit-scale" not in call for call in calls), calls)

    def test_the_old_refusal_remains_available_and_is_listed(self) -> None:
        proc, calls = self.run_blocks("dev-overflow", PULP_GATES_GATE_HOST_PYTHON="0")
        self.assertEqual(len(calls), 1, calls)  # only the sync job's checks
        self.assertIn("--sync-job-checks-only", calls[0])
        self.assertIn("REFUSED compiles, a kept build-gate configure and diff-coverage and the source-selftest suites", proc.stderr)

    def test_control_a_light_host_runs_the_lanes_without_the_cap_or_the_job_limit(self) -> None:
        proc, calls = self.run_blocks("light")
        self.assertIn("RESULT fail=0", proc.stdout, proc.stderr)
        self.assertEqual(len(calls), 5, calls)
        self.assertTrue(all("--jobs 2" not in call for call in calls), calls)
        self.assertNotIn("[gate-host]", proc.stderr)

    def test_heavy_lanes_stay_behind_the_gate_host_flag(self) -> None:
        # Compiles, the kept build-gate configure and diff-coverage key off gate_host_builds_skipped,
        # which the Python-lane change must not have touched.
        self.assertIn("gate_host_builds_skipped=1", HEAD)
        self.assertIn("pulp_gate_host_configure_only_allowance", GATES)
        self.assertIn("Diff-coverage NOT run, and refused on this gate host", GATES)
        self.assertNotIn("local_diff_cover.sh", SRC_LANES + SYNC_JOB)


def priority_change_allowed() -> bool:
    """True when this host lets a process lower its own priority to 19."""
    try:
        probe = subprocess.run([sys.executable, "-c", "import os; os.setpriority(os.PRIO_PROCESS, 0, 19)"],
                               capture_output=True, check=False, timeout=30)
    except subprocess.TimeoutExpired:
        return False
    return probe.returncode == 0


class RunCappedTests(unittest.TestCase):
    def test_nice_is_absolute_when_the_caller_already_runs_below_zero(self) -> None:
        # A hosted runner starts below zero; a relative increment of 19 from -10
        # lands at 9. Simulate that base without needing privilege.
        import importlib.util
        spec = importlib.util.spec_from_file_location("run_capped_under_test", HERE / "run_capped.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        self.assertEqual(module.target_niceness(-10, 19), 19)
        self.assertEqual(module.target_niceness(0, 19), 19)
        # Control: it never raises priority for a caller already lower than asked.
        self.assertEqual(module.target_niceness(19, 5), 19)
        calls: list[tuple] = []
        with unittest.mock.patch.object(module.os, "getpriority", return_value=-10), \
                unittest.mock.patch.object(module.os, "setpriority",
                                           side_effect=lambda *a: calls.append(a)):
            module.apply_niceness(19)
        self.assertEqual(calls, [(module.os.PRIO_PROCESS, 0, 19)])

    def test_a_denied_priority_change_does_not_stop_the_command_or_its_cap(self) -> None:
        # Agent sandboxes deny setpriority. The command must still
        # run (status passed through) and the wall-time cap must still fire.
        import importlib.util
        spec = importlib.util.spec_from_file_location("run_capped_denied", HERE / "run_capped.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        with unittest.mock.patch.object(module.os, "setpriority", side_effect=PermissionError(1, "Operation not permitted")), \
                unittest.mock.patch.object(module.os, "write") as write:
            self.assertFalse(module.apply_niceness(19))
        self.assertIn(b"cannot lower priority", write.call_args.args[1])
        # Control: no refusal, no note.
        with unittest.mock.patch.object(module.os, "setpriority"), unittest.mock.patch.object(module.os, "write") as write:
            self.assertTrue(module.apply_niceness(19))
        write.assert_not_called()

        denied = ("import os, runpy, sys\n"
                  "def deny(*a): raise PermissionError(1, 'Operation not permitted')\n"
                  "os.setpriority = deny\n"
                  "sys.argv = ['run_capped.py'] + sys.argv[1:]\n"
                  f"runpy.run_path({str(HERE / 'run_capped.py')!r}, run_name='__main__')\n")
        run = lambda seconds, code: subprocess.run(  # noqa: E731
            [sys.executable, "-c", denied, "--seconds", str(seconds), "--nice", "19", "--",
             sys.executable, "-c", code], capture_output=True, text=True, encoding="utf-8", check=False)
        ran = run(30, "print('ran'); raise SystemExit(7)")
        self.assertEqual((ran.returncode, ran.stdout.strip()), (7, "ran"), ran.stderr)
        self.assertIn("cannot lower priority", ran.stderr)
        capped = run(1, "import time; time.sleep(60)")
        self.assertEqual(capped.returncode, 124, capped.stderr)

        # A diagnostic that cannot be written must not stop the suite: with
        # stderr closed, the refusal note fails to write and the command
        # still runs and returns its own status.
        blind = ("import os\nos.close(2)\n" + denied)
        quiet = subprocess.run(
            [sys.executable, "-c", blind, "--seconds", "30", "--nice", "19", "--",
             sys.executable, "-c", "print('ran'); raise SystemExit(9)"],
            capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual((quiet.returncode, quiet.stdout.strip()), (9, "ran"), quiet.stderr)

    def run_capped(self, seconds: float, *cmd: str) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, str(HERE / "run_capped.py"), "--seconds", str(seconds), "--", *cmd],
                              capture_output=True, text=True, encoding="utf-8", check=False)

    def test_a_group_of_which_only_a_zombie_is_left_still_reports_the_cap(self) -> None:
        # A child leaves its own exited child unreaped in the group and moves to a session of its own.
        # macOS then refuses to signal the group (EPERM), which must not replace the timeout status.
        leader = ("import os, time\n"
                  "if os.fork() == 0:\n"
                  "    if os.fork() == 0:\n"
                  "        os._exit(0)\n"
                  "    os.setsid()\n"
                  "    time.sleep(12)\n"
                  "    os._exit(0)\n"
                  "time.sleep(60)\n")
        proc = subprocess.run([sys.executable, str(HERE / "run_capped.py"), "--seconds", "1", "--",
                               sys.executable, "-c", leader],
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, encoding="utf-8",
                              env={**os.environ, "PULP_RUN_CAPPED_GRACE": "1"}, timeout=60)
        self.assertEqual(proc.returncode, 124, proc.stderr)

    def test_a_closed_stderr_still_stops_a_timed_out_suite_and_reports_its_status(self) -> None:
        # The wall-time and launch-error diagnostics are best effort too: with
        # stderr closed, a suite past its cap is still killed with its group and
        # the wrapper returns 124, and a command that cannot run still returns 127.
        blind = ("import os, runpy, sys\nos.close(2)\n"
                 "sys.argv = ['run_capped.py'] + sys.argv[1:]\n"
                 f"runpy.run_path({str(HERE / 'run_capped.py')!r}, run_name='__main__')\n")
        with tempfile.TemporaryDirectory() as tmp:
            pidfile = Path(tmp) / "pid"
            code = f"import os, time; open({str(pidfile)!r}, 'w').write(str(os.getpid())); time.sleep(60)"
            capped = subprocess.run([sys.executable, "-c", blind, "--seconds", "1", "--", sys.executable, "-c", code],
                                    capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(capped.returncode, 124, capped.stderr)
            pid = int(pidfile.read_text(encoding="utf-8"))
            self.assertIs(process_liveness.pid_alive(pid), False)
            missing = subprocess.run([sys.executable, "-c", blind, "--seconds", "5", "--", str(Path(tmp) / "no-such")],
                                     capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(missing.returncode, 127, missing.stderr)

    def test_a_budget_spent_by_the_launch_is_a_timeout_even_when_the_child_succeeded(self) -> None:
        # The launch itself uses up the cap. The child exits 0 before the first
        # wait, so wait(timeout=0) returns success; the deadline decides, not
        # the child's status, and the group is cleaned up.
        import run_capped
        real_popen = subprocess.Popen
        with tempfile.TemporaryDirectory() as tmp:
            pidfile = Path(tmp) / "bg.pid"
            code = ("import subprocess, sys\n"
                    "c = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])\n"
                    "open(sys.argv[1], 'w').write(str(c.pid))\n")

            def slow_launch(*args, **kwargs):
                proc = real_popen(*args, **kwargs)
                time.sleep(1.5)  # the launch outlasts the 1s cap; the child is long gone
                return proc

            with unittest.mock.patch.object(run_capped.subprocess, "Popen", slow_launch), \
                    unittest.mock.patch.object(run_capped, "SETTLE_S", 0.1):
                status = run_capped.main(["run_capped.py", "--seconds", "1", "--",
                                          sys.executable, "-c", code, str(pidfile)])
            self.assertEqual(status, 124)
            bg = int(pidfile.read_text(encoding="utf-8"))
            for _ in range(50):
                if not process_liveness.pid_alive(bg):
                    break
                time.sleep(0.1)
            self.assertIs(process_liveness.pid_alive(bg), False)

    def test_invalid_durations_never_run_the_command_or_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            marker = Path(tmp) / "ran"
            code = f"open({str(marker)!r}, 'w').write('x')"
            for bad in ("inf", "-inf", "nan", "0", "-5", "-0.0"):
                with self.subTest(seconds=bad):
                    proc = subprocess.run(
                        [sys.executable, str(HERE / "run_capped.py"), "--seconds=" + bad, "--",
                         sys.executable, "-c", code],
                        capture_output=True, text=True, encoding="utf-8", check=False, timeout=40)
                    self.assertNotEqual(proc.returncode, 0, proc.stderr)
                    self.assertFalse(marker.exists())
            # Control: a finite positive budget runs the same command.
            ok = subprocess.run([sys.executable, str(HERE / "run_capped.py"), "--seconds=30", "--",
                                 sys.executable, "-c", code], capture_output=True, text=True,
                                encoding="utf-8", check=False, timeout=40)
            self.assertEqual(ok.returncode, 0, ok.stderr)
            self.assertTrue(marker.exists())

    def test_term_during_the_spawn_is_deferred_until_the_group_is_owned(self) -> None:
        # A TERM that arrives while the child is being launched must stop the
        # child's group, not unwind the wrapper and orphan it.
        import run_capped
        real_popen = subprocess.Popen
        with tempfile.TemporaryDirectory() as tmp:
            pidfile = Path(tmp) / "child.pid"
            code = f"import os, time; open({str(pidfile)!r}, 'w').write(str(os.getpid())); time.sleep(60)"

            def term_mid_spawn(*args, **kwargs):
                proc = real_popen(*args, **kwargs)
                for _ in range(100):
                    if pidfile.exists() and pidfile.read_text(encoding="utf-8").strip():
                        break
                    time.sleep(0.05)
                os.kill(os.getpid(), signal.SIGTERM)  # blocked by the spawn, delivered after
                return proc

            old = {s: signal.getsignal(s) for s in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT)}
            try:
                with unittest.mock.patch.object(run_capped.subprocess, "Popen", term_mid_spawn), \
                        unittest.mock.patch.object(run_capped, "GRACE_S", 2.0):
                    with self.assertRaises(SystemExit) as raised:
                        run_capped.main(["run_capped.py", "--seconds", "60", "--",
                                         sys.executable, "-c", code])
            finally:
                for s, handler in old.items():
                    signal.signal(s, handler)
            self.assertEqual(raised.exception.code, 128 + signal.SIGTERM)
            pid = int(pidfile.read_text(encoding="utf-8"))
            for _ in range(50):
                if not process_liveness.pid_alive(pid):
                    break
                time.sleep(0.1)
            self.assertIs(process_liveness.pid_alive(pid), False)

    def test_passes_the_command_status_through(self) -> None:
        self.assertEqual(self.run_capped(30, sys.executable, "-c", "raise SystemExit(7)").returncode, 7)
        self.assertEqual(self.run_capped(30, sys.executable, "-c", "pass").returncode, 0)

    def test_the_cap_kills_the_whole_group_and_returns_124(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            pidfile = Path(tmp) / "child.pid"
            code = ("import os,subprocess,sys,time\n"
                    f"c=subprocess.Popen([sys.executable,'-c','import time;time.sleep(60)'])\n"
                    f"open({str(pidfile)!r},'w').write(str(c.pid))\ntime.sleep(60)\n")
            proc = self.run_capped(1, sys.executable, "-c", code)
            self.assertEqual(proc.returncode, 124, proc.stderr)
            pid = int(pidfile.read_text(encoding="utf-8"))
            for _ in range(50):
                if not process_liveness.pid_alive(pid):
                    break
                time.sleep(0.1)
            self.assertFalse(process_liveness.pid_alive(pid), "the grandchild survived the cap")


STUBBORN = ("import os,subprocess,sys,time\n"
            "c=subprocess.Popen(['/bin/sh','-c','trap \"\" TERM; echo $$ > '+sys.argv[1]+'; while :; do sleep 1; done'])\n"
            "while not os.path.exists(sys.argv[1]): time.sleep(0.05)\n"
            "time.sleep(60)\n")


class RunCappedSurvivalTests(unittest.TestCase):
    """The cap must hold when the wrapper itself is signalled and when a descendant ignores TERM."""

    def start(self, tmp: str, seconds: float) -> tuple[subprocess.Popen, Path]:
        pidfile = Path(tmp) / "stubborn.pid"
        proc = subprocess.Popen(
            [sys.executable, str(HERE / "run_capped.py"), "--seconds", str(seconds), "--", sys.executable, "-c", STUBBORN,
             str(pidfile)], env={**os.environ, "PULP_RUN_CAPPED_GRACE": "1"})
        for _ in range(100):
            if pidfile.exists() and pidfile.read_text(encoding="utf-8").strip():
                break
            time.sleep(0.1)
        return proc, pidfile

    def assert_dies(self, pidfile: Path, why: str) -> None:
        pid = int(pidfile.read_text(encoding="utf-8"))
        for _ in range(80):
            if not process_liveness.pid_alive(pid):
                return
            time.sleep(0.1)
        os.kill(pid, signal.SIGKILL)  # do not leak it from the test
        self.fail(why)

    def test_a_descendant_that_ignores_term_is_killed_when_the_cap_expires(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proc, pidfile = self.start(tmp, 1)
            self.assertEqual(proc.wait(timeout=20), 124)
            self.assert_dies(pidfile, "SIGKILL never reached a descendant that ignores TERM")

    def test_term_to_the_wrapper_stops_the_whole_group(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proc, pidfile = self.start(tmp, 300)
            proc.send_signal(signal.SIGTERM)
            self.assertEqual(proc.wait(timeout=20), 128 + signal.SIGTERM)
            self.assert_dies(pidfile, "the suite outlived a TERM sent to run_capped")

    def test_hup_to_the_wrapper_stops_the_whole_group(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proc, pidfile = self.start(tmp, 300)
            proc.send_signal(signal.SIGHUP)
            proc.wait(timeout=20)
            self.assert_dies(pidfile, "the suite outlived a HUP sent to run_capped")

    def test_ctrl_c_to_the_wrapper_stops_the_whole_group(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proc, pidfile = self.start(tmp, 300)
            proc.send_signal(signal.SIGINT)
            self.assertEqual(proc.wait(timeout=20), 128 + signal.SIGINT)
            self.assert_dies(pidfile, "the suite outlived Ctrl-C")


if __name__ == "__main__":
    unittest.main()
