#!/usr/bin/env python3
"""Tests for tools/ci/governed-build.sh.

The wrapper exists so Shipyard's `local` mac backend — which runs the build
string directly on the host, bypassing the pulp CLI's lease integration —
cannot oversubscribe a shared Mac. Its load-bearing contract is what it does
when the lease store says NO: a denial reports real contention, so the only
safe responses are a smaller lease sized from the store's own reported
capacity, or a leaseless build at a conservative floor. Falling back to the
tier-0 bound is not safe — on a big-RAM host the memory axis never binds and
tier-0 degrades to the full core count, i.e. the denial would be answered by
running wider than the request that was just refused.

Most tests drive the script with a stub `tartci` on PATH, so they need no
compile, no real lease store, and no particular host size. The stub is written
once and steered by env vars: some hosts security-scan a newly written
executable on first exec (seconds), so a per-test stub file would pay that
repeatedly. When tartci is installed, integration cases use a private
temporary store to pin dead-owner reaping without touching host lease state.
If this test itself is running under a tartci-governed CTest, the wrapper passes
the exact binary path down and an unsupported lease contract fails rather than
silently skipping.

Run:  python3 tools/ci/test_governed_build.py
"""
from __future__ import annotations

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from process_liveness import pid_alive  # noqa: E402

SCRIPT = Path(__file__).with_name("governed-build.sh")

# The wrapper records each build in Shipyard's metrics store when `shipyard` is
# on PATH. These tests run it many times, so they must never write rows into a
# developer's real store; BuildMetricRecordTests opts back in with a stub.
os.environ["PULP_BUILD_METRICS"] = "0"
# A caller's PULP_BUILD_JOBS or CMAKE_BUILD_PARALLEL_LEVEL caps the share, and
# the wrapper exports both to its children, so a suite run under a governed
# build or `pulp` inherits them. Start every case without either; the cases
# that exercise a cap set it explicitly.
for _inherited_cap in ("PULP_BUILD_JOBS", "CMAKE_BUILD_PARALLEL_LEVEL", "LEASED_BUILD_ID", "PULP_GATE_CALLER_LEASE"):
    os.environ.pop(_inherited_cap, None)

# Deliberately unlike any plausible core count so an assertion can tell a
# granted lease size apart from a host-derived one.
PROFILE_JOBS = 12
FREE_CORES = 6
FLOOR = 2

# A stub tartci steered entirely by env vars:
#   STUB_PROFILE_JOBS  PULP_BUILD_JOBS to report; unset → host-profile fails
#   STUB_FREE_CORES    non_gate_available_cores to report; unset → status fails
#   STUB_MAX_GRANT     grant `leases acquire` iff --cores <= this; unset → deny
#   STUB_FAIL_ALL      any value → every subcommand fails (a wedged store)
#   STUB_HOLDER_PIDS   comma-separated pids to report as lease holders
#   STUB_FLOOR_AVAILABLE floor_available_cores to report; unset → omitted
#   STUB_ACQUIRE_ERROR any value → `leases acquire` prints it to stderr, exits 2
#   STUB_PAD_BYTES     N → every answer carries a trailing line of N bytes
#                      after the lines a reader matches first (tartci prints
#                      indented, multi-line JSON), so a reader that stops at
#                      its match leaves its writer to die of SIGPIPE
STUB = r"""#!/usr/bin/env bash
[ -n "${STUB_FAIL_ALL:-}" ] && exit 3
PAD=""
if [ -n "${STUB_PAD_BYTES:-}" ]; then
  PAD="$(head -c "${STUB_PAD_BYTES}" /dev/zero | tr '\0' x)"
fi
if [ "$1" = "host-profile" ]; then
  [ -n "${STUB_PROFILE_JOBS:-}" ] || exit 1
  echo "TARTCI_AGENT_QOS=${STUB_AGENT_QOS:-normal}"
  echo "PULP_BUILD_JOBS=${STUB_PROFILE_JOBS}"
  [ -n "${STUB_HOST_FLOOR_QOS:-}" ] && echo "TARTCI_AGENT_FLOOR_QOS=${STUB_HOST_FLOOR_QOS}"
  if [ -n "${STUB_GOVERNOR:-}" ]; then
    echo "TARTCI_GOVERNOR_SCHEMA=1"
    echo "TARTCI_INTERACTIVE_BUILD_JOBS=${STUB_INTERACTIVE_JOBS:-14}"
    echo "TARTCI_INTERACTIVE_MIN_CORES=${STUB_INTERACTIVE_MIN:-2}"
    echo "TARTCI_INTERACTIVE_WAIT_SECS=0"
    echo "TARTCI_BACKGROUND_QOS=${STUB_AGENT_QOS:-normal}"
  fi
  [ -n "$PAD" ] && echo "TARTCI_PADDING=$PAD"
  exit 0
fi
if [ "$1" = "leases" ] && [ "$2" = "status" ]; then
  [ -n "${STUB_FREE_CORES:-}" ] || exit 1
  holders=""
  if [ -n "${STUB_HOLDER_PIDS:-}" ]; then
    sep=""
    for pid in $(printf '%s' "${STUB_HOLDER_PIDS}" | tr ',' ' '); do
      holders="${holders}${sep}{\"id\":\"vm-stub-${pid}\",\"command_kind\":\"tart-macos-vm\","
      holders="${holders}\"lease_size_cores\":6,\"owner\":\"stub-vm\",\"pid\":${pid},"
      holders="${holders}\"created_at\":\"2026-08-16T00:00:00Z\"}"
      sep=","
    done
  fi
  if [ -n "${STUB_FLOOR_AVAILABLE:-}" ]; then
    printf '{"capacity":{"floor_available_cores":%s,"non_gate_available_cores":%s,' \
      "${STUB_FLOOR_AVAILABLE}" "${STUB_FREE_CORES}"
  else
    printf '{"capacity":{"non_gate_available_cores":%s,' "${STUB_FREE_CORES}"
  fi
  printf '"non_gate_limit_cores":12,"total_cores":26,"used_cores":12},'
  printf '"leases":[%s],"schema":2}\n' "$holders"
  exit 0
fi
if [ "$1" = "leases" ] && [ "$2" = "acquire" ]; then
  [ -n "${STUB_ARGS_LOG:-}" ] && echo "$*" >> "${STUB_ARGS_LOG}"
  if [ -n "${STUB_ACQUIRE_ERROR:-}" ]; then
    echo "${STUB_ACQUIRE_ERROR}" >&2
    exit 2
  fi
  cores=""
  floor=""
  class=""
  min=""
  while [ "$#" -gt 0 ]; do
    [ "$1" = "--cores" ] && cores="$2"
    [ "$1" = "--allow-floor" ] && floor=1
    [ "$1" = "--class" ] && class="$2"
    [ "$1" = "--min-cores" ] && min="$2"
    shift
  done
  [ -n "$cores" ] || exit 1
  if [ -n "$class" ] && [ -z "$floor" ]; then
    # A class-aware store grants min(request, STUB_CLASS_GRANT) if that
    # reaches --min-cores, else denies.
    grant="${STUB_CLASS_GRANT:-0}"
    [ "$grant" -gt "$cores" ] && grant="$cores"
    if [ "$grant" -ge 1 ] && [ "$grant" -ge "${min:-1}" ]; then
      printf '{"ok":true,"floor":false,"lease":{"lease_size_cores":%s},\n"pad":"%s"}\n' "$grant" "$PAD"
      exit 0
    fi
    echo '{"ok":false,"reason":"capacity_exceeded"}'
    exit 75
  fi
  if [ -n "$floor" ]; then
    # An older tartci rejects the unknown flag the way argparse does.
    [ -n "${STUB_NO_FLOOR_FLAG:-}" ] && { echo "unrecognized arguments: --allow-floor" >&2; exit 2; }
    if [ -n "${STUB_MAX_GRANT:-}" ] && [ "$cores" -le "${STUB_MAX_GRANT}" ]; then
      printf '{"ok":true,"floor":false,"qos":null,"lease":{"lease_size_cores":%s},\n"pad":"%s"}\n' "$cores" "$PAD"
      exit 0
    fi
    if [ -n "${STUB_FLOOR_GRANT:-}" ]; then
      printf '{"ok":true,"floor":true,"qos":"%s","lease":{"floor":true,' "${STUB_FLOOR_QOS:-background}"
      printf '"lease_size_cores":%s,"requested_cores":%s},\n"pad":"%s"}\n' "${STUB_FLOOR_GRANT}" "$cores" "$PAD"
      exit 0
    fi
    echo '{"ok":false,"reason":"capacity_exceeded"}'
    exit 75
  fi
  [ -n "${STUB_MAX_GRANT:-}" ] || exit 1
  [ "$cores" -le "${STUB_MAX_GRANT}" ] && exit 0
  exit 1
fi
exit 0
"""


class GovernedBuildTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory()
        cls.bindir = Path(cls._tmp.name)
        stub = cls.bindir / "tartci"
        stub.write_text(STUB)
        stub.chmod(0o755)
        # A taskpolicy stand-in that records the QoS the build ran under, so
        # the background-QoS contract is observable on every platform.
        taskpolicy = cls.bindir / "taskpolicy"
        taskpolicy.write_text('#!/usr/bin/env bash\n'
                              'echo "TASKPOLICY=$1"\n'
                              'if [ "$1" = "-c" ]; then shift 2; else shift; fi\n'
                              'exec "$@"\n')
        taskpolicy.chmod(0o755)
        # Pay any first-exec security scan once, outside the timed assertions.
        subprocess.run([str(stub), "host-profile"], capture_output=True,
                       check=False)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def _run(self, **stub_env: str) -> subprocess.CompletedProcess:
        """Run the wrapper over a command that reports the granted parallelism."""
        env = {
            **os.environ,
            "PATH": f"{self.bindir}{os.pathsep}{os.environ['PATH']}",
            "PULP_GOVERNED_BUILD_MIN_JOBS": str(FLOOR),
        }
        for k in ("PULP_TARTCI_BIN", "PULP_TARTCI_LEASES",
                  "PULP_GOVERNED_TARTCI_BIN", "PULP_REAL_TARTCI_BIN",
                  "STUB_PROFILE_JOBS", "STUB_FREE_CORES", "STUB_MAX_GRANT",
                  "STUB_FAIL_ALL", "STUB_HOLDER_PIDS",
                  "STUB_FLOOR_GRANT", "STUB_NO_FLOOR_FLAG", "STUB_FLOOR_AVAILABLE",
                  "PULP_TARTCI_TASKPOLICY", "PULP_BUILD_CLASS",
                  "PULP_GOVERNED_BUILD_WAIT_SECS",
                  "STUB_GOVERNOR", "STUB_INTERACTIVE_JOBS", "STUB_INTERACTIVE_MIN",
                  "STUB_CLASS_GRANT", "STUB_AGENT_QOS", "STUB_ARGS_LOG", "STUB_HOST_FLOOR_QOS",
                  "STUB_ACQUIRE_ERROR", "STUB_PAD_BYTES",
                  "TARTCI_GUEST_CORES", "TARTCI_GUEST_MEM_MB"):
            env.pop(k, None)
        # The cases below pin the class-less lease contract, which is what a
        # Shipyard validation (background) runs against an older tartci.
        # BuildClassTests covers the interactive default.
        env["PULP_BUILD_CLASS"] = "background"
        env.update(stub_env)
        if env.get("PULP_BUILD_CLASS") == "__unset__":
            env.pop("PULP_BUILD_CLASS")
        return subprocess.run(
            ["bash", str(SCRIPT), "sh", "-c",
             'echo "JOBS=$CMAKE_BUILD_PARALLEL_LEVEL '
             'CTEST=$CTEST_PARALLEL_LEVEL '
             'CARGO=$CARGO_BUILD_JOBS '
             'TARTCI=${PULP_GOVERNED_TARTCI_BIN:-}"'],
            capture_output=True, text=True, check=False, env=env,
        )

    def _granted(self, r: subprocess.CompletedProcess) -> int:
        for tok in r.stdout.split():
            if tok.startswith("JOBS="):
                return int(tok.split("=", 1)[1])
        self.fail(f"wrapper never ran the build command\n{r.stdout}\n{r.stderr}")

    def _ctest_granted(self, r: subprocess.CompletedProcess) -> int:
        for tok in r.stdout.split():
            if tok.startswith("CTEST="):
                return int(tok.split("=", 1)[1])
        self.fail(f"wrapper never exported CTest parallelism\n{r.stdout}\n{r.stderr}")

    def _cargo_granted(self, r: subprocess.CompletedProcess) -> int:
        for tok in r.stdout.split():
            if tok.startswith("CARGO="):
                return int(tok.split("=", 1)[1])
        self.fail(f"wrapper never exported Cargo parallelism\n{r.stdout}\n{r.stderr}")

    # --- the denial path (the reason this wrapper exists) --------------------

    def test_unverifiable_caller_lease_uses_normal_admission(self):
        result = self._run(LEASED_BUILD_ID="stale", STUB_PROFILE_JOBS="2",
                           STUB_FREE_CORES="2", STUB_MAX_GRANT="2")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self._granted(result), 2)
        self.assertIn("lease acquired", result.stderr)

    def test_denial_retries_at_available_capacity(self) -> None:
        """Refused at profile size → retry at the cores the store reports free."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_FREE_CORES=str(FREE_CORES),
                      STUB_MAX_GRANT=str(FREE_CORES))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FREE_CORES, r.stderr)

    def test_denial_never_exceeds_available_capacity(self) -> None:
        """However big the host, a denial must not widen the build."""
        # Every acquire denied, including the backoff retry (a lost race).
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_FREE_CORES=str(FREE_CORES))
        self.assertEqual(r.returncode, 0, r.stderr)
        granted = self._granted(r)
        self.assertLessEqual(
            granted, FREE_CORES,
            f"answered a denial with -j{granted} while only {FREE_CORES} cores "
            f"were free (stderr: {r.stderr})")

    def test_lost_race_falls_back_to_floor(self) -> None:
        """Retry denied too → the floor, not the host's size."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_FREE_CORES=str(FREE_CORES))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FLOOR, r.stderr)

    def test_ctest_denial_falls_back_to_the_same_bounded_floor(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._ctest_granted(r), FLOOR, r.stderr)

    def test_zero_free_cores_uses_floor_not_core_count(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FLOOR, r.stderr)

    def test_unreported_capacity_uses_floor(self) -> None:
        """An older schema / unhappy store is treated as no capacity."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FLOOR, r.stderr)

    def test_floor_is_configurable(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      PULP_GOVERNED_BUILD_MIN_JOBS="1")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), 1, r.stderr)

    def test_garbage_floor_falls_back_to_a_sane_default(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      PULP_GOVERNED_BUILD_MIN_JOBS="not-a-number")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), 2, r.stderr)

    # --- the agent floor: a starved build takes a background-QoS lease -------
    #
    # A host with `agent_floor_cores` set answers `--allow-floor` with a small
    # lease that is not charged against other leases. The build must use the
    # size tartci grants and must run at background QoS; without the knob, or
    # with a tartci that predates the flag, nothing changes.

    AGENT_FLOOR = 5

    def test_starved_build_takes_the_agent_floor_lease(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_FLOOR_GRANT=str(self.AGENT_FLOOR))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), self.AGENT_FLOOR, r.stderr)
        self.assertEqual(self._ctest_granted(r), self.AGENT_FLOOR, r.stderr)
        self.assertIn("agent-floor lease", r.stderr)

    def test_agent_floor_lease_runs_at_background_qos(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_FLOOR_GRANT=str(self.AGENT_FLOOR))
        self.assertIn("TASKPOLICY=-b", r.stdout, r.stderr)

    # A reader that stops at its first match (grep -q, awk {exit}) closes the
    # pipe while a `printf ... |` writer may still be writing; under pipefail
    # the writer's SIGPIPE (141) becomes the pipeline's status, so a MATCH read
    # as a miss. 256 KiB of trailing padding outruns any pipe buffer, which
    # makes that deterministic instead of a race on a fast host.
    PAD = str(256 * 1024)

    def test_a_long_floor_grant_is_still_read_as_a_floor_grant(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_FLOOR_GRANT=str(self.AGENT_FLOOR), STUB_FLOOR_QOS="utility",
                      PULP_TARTCI_TASKPOLICY="0", STUB_PAD_BYTES=self.PAD)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), self.AGENT_FLOOR, r.stderr)
        self.assertIn("agent-floor lease", r.stderr)
        self.assertIn("TASKPOLICY=-c", r.stdout, r.stderr)

    def test_a_long_host_profile_still_sizes_the_lease(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES=str(PROFILE_JOBS),
                      STUB_MAX_GRANT=str(PROFILE_JOBS), STUB_PAD_BYTES=self.PAD)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), PROFILE_JOBS, r.stderr)

    def test_agent_floor_runs_at_the_granted_utility_qos(self) -> None:
        """A host with agent_floor_qos = "utility" gets a utility clamp, not -b."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_FLOOR_GRANT=str(self.AGENT_FLOOR), STUB_FLOOR_QOS="utility",
                      PULP_TARTCI_TASKPOLICY="0")
        self.assertIn("TASKPOLICY=-c", r.stdout, r.stderr)
        self.assertNotIn("TASKPOLICY=-b", r.stdout, r.stderr)
        self.assertIn("(utility QoS)", r.stderr)

    def test_agent_floor_unknown_qos_falls_back_to_background(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_FLOOR_GRANT=str(self.AGENT_FLOOR), STUB_FLOOR_QOS="realtime")
        self.assertIn("TASKPOLICY=-b", r.stdout, r.stderr)

    def test_agent_floor_ignores_the_taskpolicy_opt_out(self) -> None:
        """Background QoS is the condition of the grant, not a preference."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_FLOOR_GRANT=str(self.AGENT_FLOOR),
                      PULP_TARTCI_TASKPOLICY="0")
        self.assertIn("TASKPOLICY=-b", r.stdout, r.stderr)

    def test_agent_floor_after_a_lost_race(self) -> None:
        """Retry at available capacity denied too → still asks for the floor."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_FREE_CORES=str(FREE_CORES),
                      STUB_FLOOR_GRANT=str(self.AGENT_FLOOR))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), self.AGENT_FLOOR, r.stderr)

    def test_agent_floor_is_requested_at_the_admission_size(self) -> None:
        """The floor request carries the caller's size, so tartci can clamp it."""
        calls = self.bindir / "calls.log"
        wrapper = self.bindir / "tartci-logging"
        wrapper.write_text('#!/usr/bin/env bash\n'
                           f'echo "$*" >> "{calls}"\n'
                           f'exec "{self.bindir / "tartci"}" "$@"\n')
        wrapper.chmod(0o755)
        calls.unlink(missing_ok=True)
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_FLOOR_GRANT=str(self.AGENT_FLOOR),
                      PULP_TARTCI_BIN=str(wrapper))
        self.assertEqual(r.returncode, 0, r.stderr)
        floor_calls = [line for line in calls.read_text().splitlines()
                       if "--allow-floor" in line]
        self.assertEqual(len(floor_calls), 1, calls.read_text())
        self.assertIn(f"--cores {PROFILE_JOBS} ", floor_calls[0] + " ")

    def test_agent_floor_grant_is_released(self) -> None:
        calls = self.bindir / "calls-release.log"
        wrapper = self.bindir / "tartci-logging-release"
        wrapper.write_text('#!/usr/bin/env bash\n'
                           f'echo "$*" >> "{calls}"\n'
                           f'exec "{self.bindir / "tartci"}" "$@"\n')
        wrapper.chmod(0o755)
        calls.unlink(missing_ok=True)
        self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                  STUB_FLOOR_GRANT=str(self.AGENT_FLOOR),
                  PULP_TARTCI_BIN=str(wrapper))
        self.assertIn("leases release", calls.read_text())

    def test_floor_knob_off_keeps_the_leaseless_floor(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0")
        self.assertEqual(self._granted(r), FLOOR, r.stderr)
        self.assertNotIn("TASKPOLICY=", r.stdout)

    def test_tartci_without_the_floor_flag_keeps_the_leaseless_floor(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_FLOOR_GRANT=str(self.AGENT_FLOOR),
                      STUB_NO_FLOOR_FLAG="1")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FLOOR, r.stderr)
        self.assertNotIn("TASKPOLICY=", r.stdout)

    def test_agent_floor_grant_never_exceeds_the_request(self) -> None:
        """An oversized grant is refused, not run: the lease must bound the build."""
        r = self._run(STUB_PROFILE_JOBS="3", STUB_FREE_CORES="0",
                      STUB_FLOOR_GRANT="40")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FLOOR, r.stderr)

    # --- a denial must say WHO holds the cores -------------------------------
    #
    # A holder can die after acquire's locked identity check and before denial
    # diagnostics run. Name it accurately: the next acquire reaps it, whereas a
    # live holder remains real contention.

    @staticmethod
    def _dead_pid() -> int:
        """A pid that has certainly exited (spawned and reaped here)."""
        proc = subprocess.Popen(["true"])
        proc.wait()
        if pid_alive(proc.pid) is False:
            return proc.pid
        raise unittest.SkipTest("could not obtain a reliably-dead pid")

    def test_denial_names_the_holders(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_HOLDER_PIDS=str(os.getpid()))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("holder id=vm-stub-", r.stderr)
        self.assertIn("kind=tart-macos-vm", r.stderr)
        self.assertIn("cores=6", r.stderr)

    def test_live_holder_reads_as_real_contention(self) -> None:
        """A holder whose process is alive is the governor working. Say nothing more."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_HOLDER_PIDS=str(os.getpid()))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("alive=yes", r.stderr)
        self.assertNotIn("next acquire will reap", r.stderr)

    def test_dead_holder_reports_next_acquire_recovery(self) -> None:
        """A post-admission owner death is bounded by the next acquire."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_HOLDER_PIDS=str(self._dead_pid()))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("alive=no", r.stderr)
        self.assertIn("next acquire will reap", r.stderr)

    def test_holder_reporting_does_not_change_parallelism(self) -> None:
        """Diagnostics are diagnostics: the floor is still the floor."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
                      STUB_HOLDER_PIDS=str(self._dead_pid()))
        self.assertEqual(self._granted(r), FLOOR, r.stderr)

    def test_granted_lease_logs_no_holder_noise(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_MAX_GRANT=str(PROFILE_JOBS))
        self.assertNotIn("holder id=", r.stderr)

    # --- never fail the build over the lease store ---------------------------

    def test_wedged_lease_store_never_fails_the_build(self) -> None:
        r = self._run(STUB_FAIL_ALL="1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertGreaterEqual(self._granted(r), 1)

    def test_denial_never_fails_the_build(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    # --- the happy and no-tartci paths ---------------------------------------

    def test_granted_lease_uses_profile_size(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_MAX_GRANT=str(PROFILE_JOBS))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), PROFILE_JOBS, r.stderr)

    def test_requested_lower_cap_never_widens_or_bypasses_lease(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_MAX_GRANT=str(PROFILE_JOBS), PULP_BUILD_JOBS="3")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), 3, r.stderr)

    # --- an explicit -j/--parallel on the command is a ceiling, not an override

    def _run_cmd(self, args, **stub_env):
        """Run the wrapper over `sh -c ... <args>`; return (granted, argv seen)."""
        env = {**os.environ, "PATH": f"{self.bindir}{os.pathsep}{os.environ['PATH']}",
               "PULP_GOVERNED_BUILD_MIN_JOBS": str(FLOOR), "PULP_BUILD_CLASS": "background"}
        for k in ("PULP_TARTCI_BIN", "PULP_TARTCI_LEASES", "PULP_BUILD_JOBS",
                  "STUB_PROFILE_JOBS", "STUB_MAX_GRANT", "STUB_FREE_CORES"):
            env.pop(k, None)
        env.update(stub_env)
        r = subprocess.run(
            ["bash", str(SCRIPT), "sh", "-c",
             'echo "JOBS=$CMAKE_BUILD_PARALLEL_LEVEL"; for a in "$@"; do echo "ARG=$a"; done',
             "sh", *args],
            capture_output=True, text=True, encoding="utf-8", check=False, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        argv = [l[4:] for l in r.stdout.splitlines() if l.startswith("ARG=")]
        return self._granted(r), argv

    def _lease(self, **extra):
        return dict(STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_MAX_GRANT=str(PROFILE_JOBS), **extra)

    def test_lower_explicit_jobs_caps_the_share(self) -> None:
        granted, argv = self._run_cmd(["--build", "b", "-j", "3"], **self._lease())
        self.assertEqual(granted, 3)
        self.assertEqual(argv, ["--build", "b", "-j", "3"])

    def test_higher_explicit_jobs_is_rewritten_down_to_the_lease(self) -> None:
        for flag in (["--parallel", "64"], ["-j64"], ["--parallel=64"]):
            granted, argv = self._run_cmd(["--build", "b", *flag], **self._lease())
            self.assertEqual(granted, PROFILE_JOBS, flag)
            joined = " ".join(argv)
            self.assertNotIn("64", joined, flag)
            self.assertIn(str(PROFILE_JOBS), joined, flag)

    def test_bare_parallel_flag_gets_the_governed_count(self) -> None:
        granted, argv = self._run_cmd(["--build", "b", "--parallel", "--target", "x"], **self._lease())
        self.assertEqual(argv, ["--build", "b", "--parallel", str(granted), "--target", "x"])

    def test_native_tool_flag_after_double_dash_is_rewritten(self) -> None:
        granted, argv = self._run_cmd(["--build", "b", "--", "-j99"], **self._lease())
        self.assertEqual(argv, ["--build", "b", "--", f"-j{granted}"])
        self.assertEqual(granted, PROFILE_JOBS)

    def test_env_and_flag_take_the_lower_request(self) -> None:
        granted, argv = self._run_cmd(["-j", "5"], **self._lease(PULP_BUILD_JOBS="3"))
        self.assertEqual(granted, 3)
        self.assertEqual(argv, ["-j", "3"])

    def test_command_without_a_flag_is_untouched(self) -> None:
        granted, argv = self._run_cmd(["--build", "b", "--target", "j4"], **self._lease())
        self.assertEqual(granted, PROFILE_JOBS)
        self.assertEqual(argv, ["--build", "b", "--target", "j4"])

    def test_explicit_jobs_cap_applies_without_tartci(self) -> None:
        granted, argv = self._run_cmd(["-j2"], PULP_TARTCI_LEASES="0")
        self.assertEqual(granted, 2)
        self.assertEqual(argv, ["-j2"])

    # --- a caller's CMAKE_BUILD_PARALLEL_LEVEL is a ceiling too

    def test_caller_parallel_level_caps_the_lease(self) -> None:
        granted, _ = self._run_cmd(["--build", "b"],
                                   **self._lease(CMAKE_BUILD_PARALLEL_LEVEL="4"))
        self.assertEqual(granted, 4)

    def test_caller_parallel_level_never_widens_the_lease(self) -> None:
        granted, _ = self._run_cmd(["--build", "b"],
                                   **self._lease(CMAKE_BUILD_PARALLEL_LEVEL="64"))
        self.assertEqual(granted, PROFILE_JOBS)

    def test_caller_parallel_level_caps_without_tartci(self) -> None:
        granted, _ = self._run_cmd(["--build", "b"], PULP_TARTCI_LEASES="0",
                                   CMAKE_BUILD_PARALLEL_LEVEL="3")
        self.assertEqual(granted, 3)

    def test_lowest_of_env_flag_and_parallel_level_wins(self) -> None:
        granted, argv = self._run_cmd(
            ["-j", "6"], **self._lease(PULP_BUILD_JOBS="5", CMAKE_BUILD_PARALLEL_LEVEL="2"))
        self.assertEqual(granted, 2)
        self.assertEqual(argv, ["-j", "2"])

    def test_invalid_caller_parallel_level_is_ignored(self) -> None:
        for value in ("0", "abc", "-3"):
            granted, _ = self._run_cmd(["--build", "b"],
                                       **self._lease(CMAKE_BUILD_PARALLEL_LEVEL=value))
            self.assertEqual(granted, PROFILE_JOBS, value)

    def test_ctest_parallelism_uses_the_granted_lease_size(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_MAX_GRANT=str(PROFILE_JOBS))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._ctest_granted(r), PROFILE_JOBS, r.stderr)

    def test_cargo_parallelism_uses_the_granted_lease_size(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_MAX_GRANT=str(PROFILE_JOBS))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._cargo_granted(r), PROFILE_JOBS, r.stderr)

    def test_detected_tartci_path_is_exported_to_validation(self) -> None:
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_MAX_GRANT=str(PROFILE_JOBS))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(f"TARTCI={self.bindir / 'tartci'}", r.stdout)

    def test_no_tartci_still_builds_bounded(self) -> None:
        """Plain checkout / build VM: tier-0 bound, still >= 1 and finite."""
        r = self._run(PULP_TARTCI_LEASES="0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertGreaterEqual(self._granted(r), 1)

    # --- the build-VM path: a guest declares its tartci lease ----------------
    #
    # A gate VM has no tartci host profile, so it runs at the tier-0 bound. The
    # runner may declare the lease the guest booted with; that declaration can
    # narrow the visible hardware and must never widen it.

    # Declared values stay at or below any host this suite runs on (the
    # smallest is a 3-vCPU/8 GiB gate guest), so narrowing is what is measured
    # and the visible hardware never decides the expected number.

    def test_declared_guest_cores_bound_the_build(self) -> None:
        """Cores bind when the memory budget allows more jobs than vCPUs."""
        r = self._run(PULP_TARTCI_LEASES="0", TARTCI_GUEST_CORES="2",
                      TARTCI_GUEST_MEM_MB="6144")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), 2)
        self.assertEqual(self._ctest_granted(r), 2)
        self.assertIn("tartci guest lease", r.stderr)
        self.assertIn("bound by cores", r.stderr)

    def test_declared_guest_memory_bounds_the_build(self) -> None:
        """3 GiB at 1.5 GiB/job with a 25% reserve is one job, not two."""
        r = self._run(PULP_TARTCI_LEASES="0", TARTCI_GUEST_CORES="2",
                      TARTCI_GUEST_MEM_MB="3072")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), 1)
        self.assertIn("bound by memory", r.stderr)

    def test_declared_guest_budget_never_widens_visible_hardware(self) -> None:
        baseline = self._granted(self._run(PULP_TARTCI_LEASES="0"))
        r = self._run(PULP_TARTCI_LEASES="0", TARTCI_GUEST_CORES="100000",
                      TARTCI_GUEST_MEM_MB="100000000")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), baseline)

    def test_garbage_guest_budget_is_ignored(self) -> None:
        baseline = self._granted(self._run(PULP_TARTCI_LEASES="0"))
        for bad in ("", "0", "-3", "abc", "3x"):
            with self.subTest(value=bad):
                r = self._run(PULP_TARTCI_LEASES="0", TARTCI_GUEST_CORES=bad,
                              TARTCI_GUEST_MEM_MB=bad)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(self._granted(r), baseline)
                self.assertIn("(visible)", r.stderr)

    def test_host_profile_lease_ignores_a_guest_declaration(self) -> None:
        """On a host with a lease store the granted lease is the authority."""
        r = self._run(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                      STUB_MAX_GRANT=str(PROFILE_JOBS), TARTCI_GUEST_CORES="3")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), PROFILE_JOBS)

    def test_build_failure_propagates(self) -> None:
        r = subprocess.run(
            ["bash", str(SCRIPT), "sh", "-c", "exit 7"],
            capture_output=True, text=True, check=False,
            env={**os.environ, "PULP_TARTCI_LEASES": "0"},
        )
        self.assertEqual(r.returncode, 7, r.stderr)

    def test_build_output_and_exit_status_are_preserved(self) -> None:
        r = subprocess.run(
            ["bash", str(SCRIPT), "sh", "-c",
             "printf 'build stdout\\n'; printf 'build stderr\\n' >&2; exit 23"],
            capture_output=True, text=True, check=False,
            env={**os.environ, "PULP_TARTCI_LEASES": "0"},
        )
        self.assertEqual(r.returncode, 23, r.stdout + r.stderr)
        self.assertIn("build stdout", r.stdout)
        self.assertIn("build stderr", r.stderr)

    def test_focused_target_arguments_are_passed_verbatim(self) -> None:
        r = subprocess.run(
            ["bash", str(SCRIPT), "sh", "-c",
             "printf 'arg=%s\\n' \"$@\"", "child",
             "--target", "pulp-view-core", "--target=pulp-test-widgets",
             "--", "-sdk", "iphonesimulator"],
            capture_output=True, text=True, check=False,
            env={**os.environ, "PULP_TARTCI_LEASES": "0"},
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(
            [line for line in r.stdout.splitlines() if line.startswith("arg=")],
            ["arg=--target", "arg=pulp-view-core", "arg=--target=pulp-test-widgets",
             "arg=--", "arg=-sdk", "arg=iphonesimulator"],
        )

    def test_dry_run_emits_bounded_receipt_without_running_or_acquiring(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            marker = Path(tmp) / "ran"
            calls = Path(tmp) / "tartci-calls"
            tartci = Path(tmp) / "tartci"
            tartci.write_text(
                "#!/usr/bin/env bash\n"
                f"printf '%s\\n' \"$*\" >> {calls}\n"
                f"exec {self.bindir / 'tartci'} \"$@\"\n"
            )
            tartci.chmod(0o755)
            r = subprocess.run(
                ["bash", str(SCRIPT), "--dry-run", "sh", "-c",
                 f"touch {marker}; exit 9", "child", "--target", "pulp-view-core"],
                capture_output=True, text=True, check=False,
                env={**os.environ, "PULP_TARTCI_BIN": str(tartci),
                     "STUB_PROFILE_JOBS": "8", "STUB_FREE_CORES": "8",
                     "STUB_MAX_GRANT": "8", "PULP_BUILD_METRICS": "0"},
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertFalse(marker.exists())
            self.assertIn("governed-build dry-run receipt:", r.stdout)
            self.assertIn("--target", r.stdout)
            self.assertIn("pulp-view-core", r.stdout)
            self.assertNotIn("leases acquire", calls.read_text() if calls.exists() else "")

    def test_dry_run_requires_a_command(self) -> None:
        r = subprocess.run(
            ["bash", str(SCRIPT), "--dry-run"], capture_output=True, text=True,
            check=False, env={**os.environ, "PULP_TARTCI_LEASES": "0"},
        )
        self.assertEqual(r.returncode, 2)
        self.assertIn("requires a build command", r.stderr)

    # --- an unresolvable build command must name itself ----------------------
    #
    # A Shipyard dispatch runs a non-interactive login shell that does not read
    # the interactive profile carrying /opt/homebrew/bin. Without this check the
    # taskpolicy branch reports `taskpolicy: posix_spawn: No such file or
    # directory`, which names neither the tool nor PATH and reads like a build
    # failure rather than a host misconfiguration.

    def test_missing_build_command_names_the_tool_and_path(self) -> None:
        r = subprocess.run(
            ["bash", str(SCRIPT), "definitely-not-a-real-build-tool", "--build"],
            capture_output=True, text=True, check=False,
            env={**os.environ, "PULP_TARTCI_LEASES": "0"},
        )
        self.assertEqual(r.returncode, 127, r.stdout + r.stderr)
        self.assertIn("definitely-not-a-real-build-tool", r.stderr)
        self.assertIn("PATH=", r.stderr)

    def test_missing_absolute_build_command_is_named(self) -> None:
        r = subprocess.run(
            ["bash", str(SCRIPT), "/nonexistent/dir/cmake", "--build"],
            capture_output=True, text=True, check=False,
            env={**os.environ, "PULP_TARTCI_LEASES": "0"},
        )
        self.assertEqual(r.returncode, 127, r.stdout + r.stderr)
        self.assertIn("/nonexistent/dir/cmake", r.stderr)

    def test_resolvable_command_still_runs(self) -> None:
        r = self._run(PULP_TARTCI_LEASES="0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertGreaterEqual(self._granted(r), 1)

    # --- the live-build marker -----------------------------------------------
    #
    # Shipyard's local mac backend builds IN the checkout, so a validation run
    # and an agent editing the tree share a directory with nothing between them.
    # The marker exists so anything looking at the tree can see a build is live.
    # Its pid is what makes it usable: the file necessarily outlives a SIGKILL,
    # so presence alone proves nothing.

    def _run_in_repo(self, script: str, repo: Path) -> subprocess.CompletedProcess:
        env = {**os.environ, "PULP_TARTCI_LEASES": "0"}
        return subprocess.run(
            ["bash", str(SCRIPT), "sh", "-c", script],
            capture_output=True, text=True, check=False, env=env, cwd=repo,
        )

    @staticmethod
    def _git_repo(tmp: Path) -> Path:
        subprocess.run(["git", "init", "-q", str(tmp)], check=True,
                       capture_output=True)
        return tmp

    def test_marker_exists_while_the_build_runs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._git_repo(Path(tmp))
            r = self._run_in_repo("cat .pulp-build-active", repo)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("pid=", r.stdout)
            self.assertIn("started_epoch=", r.stdout)
            self.assertIn("jobs=", r.stdout)

    def test_marker_records_the_running_pid(self) -> None:
        """A reader probes this pid; a marker without it cannot be acted on."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._git_repo(Path(tmp))
            r = self._run_in_repo(
                'grep "^pid=" .pulp-build-active | cut -d= -f2', repo)
            pid = int(r.stdout.strip())
            self.assertGreater(pid, 0)

    def test_marker_is_removed_on_success(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._git_repo(Path(tmp))
            self._run_in_repo("true", repo)
            self.assertFalse((repo / ".pulp-build-active").exists())

    def test_marker_is_removed_when_the_build_fails(self) -> None:
        """A failed build is over; leaving the marker would cry wolf."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._git_repo(Path(tmp))
            r = self._run_in_repo("exit 3", repo)
            self.assertEqual(r.returncode, 3)
            self.assertFalse((repo / ".pulp-build-active").exists())

    def test_no_git_worktree_still_builds(self) -> None:
        """Outside a checkout there is no tree to protect — build anyway."""
        with tempfile.TemporaryDirectory() as tmp:
            r = self._run_in_repo("echo ran", Path(tmp))
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("ran", r.stdout)

    def test_marker_never_fails_the_build(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._git_repo(Path(tmp))
            r = self._run_in_repo("true", repo)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    # --- script hygiene ------------------------------------------------------

    def test_script_exists_and_executable(self) -> None:
        self.assertTrue(SCRIPT.is_file(), SCRIPT)
        self.assertTrue(os.access(SCRIPT, os.X_OK), f"{SCRIPT} not executable")

    def test_syntax_is_valid(self) -> None:
        r = subprocess.run(["bash", "-n", str(SCRIPT)],
                           capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_no_args_is_a_usage_error(self) -> None:
        r = subprocess.run(["bash", str(SCRIPT)],
                           capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)


class ProbeJobsTests(unittest.TestCase):
    """--probe-jobs reports the share a build would get, acquiring nothing."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory()
        cls.bindir = Path(cls._tmp.name)
        stub = cls.bindir / "tartci"
        stub.write_text(STUB)
        stub.chmod(0o755)
        cls.acquires = cls.bindir / "acquires.log"

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def _probe(self, **stub_env: str) -> str:
        env = {k: v for k, v in os.environ.items()
               if not k.startswith("STUB_") and k not in (
                   "PULP_TARTCI_BIN", "PULP_TARTCI_LEASES", "PULP_BUILD_JOBS")}
        env.update({"PATH": f"{self.bindir}{os.pathsep}{os.environ['PATH']}",
                    "PULP_GOVERNED_BUILD_MIN_JOBS": str(FLOOR)})
        env.update(stub_env)
        r = subprocess.run(["bash", str(SCRIPT), "--probe-jobs"], capture_output=True,
                           text=True, check=False, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.strip()

    def test_free_host_reports_the_profile_share(self) -> None:
        self.assertEqual(self._probe(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                                     STUB_FREE_CORES=str(PROFILE_JOBS)),
                         f"jobs={PROFILE_JOBS} grant=lease")

    def test_partly_busy_host_reports_what_is_free(self) -> None:
        self.assertEqual(self._probe(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                                     STUB_FREE_CORES=str(FREE_CORES)),
                         f"jobs={FREE_CORES} grant=partial-lease")

    def test_starved_host_reports_the_floor(self) -> None:
        self.assertEqual(self._probe(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                                     STUB_FREE_CORES="0"),
                         f"jobs={FLOOR} grant=floor")

    def test_agent_floor_capacity_counts(self) -> None:
        self.assertEqual(self._probe(STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                                     STUB_FREE_CORES="0", STUB_FLOOR_AVAILABLE="6"),
                         "jobs=6 grant=agent-floor")

    def test_probe_acquires_nothing(self) -> None:
        # STUB_MAX_GRANT makes any acquire succeed; a probe that acquired would
        # still print, so assert through the stub's argv instead.
        spy = self.bindir / "spy"
        spy.mkdir(exist_ok=True)
        wrapper = spy / "tartci"
        wrapper.write_text(
            "#!/usr/bin/env bash\n"
            f"[ \"$1 $2\" = 'leases acquire' ] && echo acquire >> {self.acquires}\n"
            f"exec {self.bindir / 'tartci'} \"$@\"\n")
        wrapper.chmod(0o755)
        self._probe(PULP_TARTCI_BIN=str(wrapper), STUB_PROFILE_JOBS="4",
                    STUB_FREE_CORES="4", STUB_MAX_GRANT="99")
        self.assertFalse(self.acquires.exists())

    def test_no_tartci_reports_tier0(self) -> None:
        self.assertRegex(self._probe(PULP_TARTCI_LEASES="0"), r"^jobs=[1-9][0-9]* grant=tier0$")


@unittest.skipIf(sys.platform == "win32", "POSIX wrapper")
class HeldLeaseTests(unittest.TestCase):
    """--held-lease-jobs asks tartci for the lease that an ancestor of this process holds."""

    def ask(self, failures: int, lease: str = "mine", *, problems: list[str] | None = None,
            status_rc: int = 0, broken_json: bool = False, ps_says: str = "",
            stored: str = "") -> tuple[subprocess.CompletedProcess, int]:
        start = stored or subprocess.check_output(["ps", "-p", str(os.getpid()), "-o", "lstart="],
                                                  text=True, encoding="utf-8").strip()
        with tempfile.TemporaryDirectory() as raw:
            tmp = Path(raw)
            row = {"id": lease, "lease_size_cores": 5, "pid": os.getpid(), "process_start_time": start}
            status = {"leases": [row], "problems": problems or []}
            (tmp / "status.json").write_text(
                "broken" if broken_json else json.dumps(status), encoding="utf-8")
            stub = tmp / "tartci"
            stub.write_text(f"""#!/bin/bash
[ "$1" = host-profile ] && exit 0
echo x >> "{tmp}/asked"
if [ "$(wc -l < "{tmp}/asked")" -le {failures} ]; then echo "store is locked" >&2; exit 1; fi
cat "{tmp}/status.json"
exit {status_rc}
""", encoding="utf-8")
            stub.chmod(0o755)
            path = os.environ["PATH"]
            if ps_says:  # the real parent of each process, with this start time
                ps = tmp / "bin" / "ps"
                ps.parent.mkdir()
                ps.write_text(f"""#!/bin/bash
echo "$({shutil.which("ps")} -p "$2" -o ppid=) {ps_says}"
""", encoding="utf-8")
                ps.chmod(0o755)
                path = f"{ps.parent}{os.pathsep}{path}"
            got = subprocess.run(["bash", str(SCRIPT), "--held-lease-jobs"], capture_output=True, text=True, check=False,
                                 encoding="utf-8", env={**os.environ, "PATH": path,
                                                        "PULP_TARTCI_BIN": str(stub), "LEASED_BUILD_ID": "mine",
                                                        "PULP_LEASE_STATUS_RETRY_S": "0"})
            return got, len((tmp / "asked").read_text(encoding="utf-8").splitlines())

    def test_a_status_read_that_fails_twice_does_not_lose_the_lease(self) -> None:
        for failures in (0, 2):
            got, asked = self.ask(failures)
            self.assertEqual((got.returncode, got.stdout.strip(), asked), (0, "5", failures + 1), got.stderr)

    def test_a_padded_day_matches_the_stored_time(self) -> None:
        for day, stored in (("Jan  1", "Jan 1"), ("Jan  1", "Jan  1"), ("Jan 11", "Jan 11")):
            got, _ = self.ask(0, ps_says=f"Fri {day} 00:08:15 2027", stored=f"Fri {stored} 00:08:15 2027")
            self.assertEqual((got.returncode, got.stdout.strip()), (0, "5"), got.stderr)

    def test_another_start_time_is_refused(self) -> None:
        for stored in ("Fri Jan 1 00:08:16 2027", "Mon Jan 11 00:08:15 2027", "Fri Jan 1 00:08:15 2026", "-"):
            got, _ = self.ask(0, ps_says="Fri Jan  1 00:08:15 2027", stored=stored)
            self.assertEqual((got.returncode, got.stdout), (75, ""), stored)
            self.assertIn("not a live ancestor", got.stderr)

    def test_three_failures_refuse_and_say_why(self) -> None:
        got, asked = self.ask(3)
        self.assertEqual((got.returncode, got.stdout, asked), (75, "", 3))
        self.assertIn("exited 1 three times: store is locked", got.stderr)

    def test_an_answer_without_the_lease_is_final(self) -> None:
        got, asked = self.ask(0, lease="another")
        self.assertEqual((got.returncode, asked), (75, 1))
        self.assertIn("lease absent or ambiguous", got.stderr)

    def test_foreign_stale_heartbeat_with_json_exit_one_is_accepted(self) -> None:
        got, asked = self.ask(0, problems=["stale_heartbeat_live_owner:foreign"], status_rc=1)
        self.assertEqual((got.returncode, got.stdout.strip(), asked), (0, "5", 1), got.stderr)

    def test_our_named_problem_is_refused_with_its_text(self) -> None:
        problem = "stale_heartbeat_live_owner:mine"
        got, asked = self.ask(0, problems=[problem], status_rc=1)
        self.assertEqual((got.returncode, asked), (75, 1))
        self.assertIn(problem, got.stderr)

    def test_store_wide_problem_is_refused(self) -> None:
        problem = "released_tombstones_unreadable"
        got, asked = self.ask(0, problems=[problem], status_rc=1)
        self.assertEqual((got.returncode, asked), (75, 1))
        self.assertIn(problem, got.stderr)

    def test_broken_json_with_exit_one_retries_three_times(self) -> None:
        got, asked = self.ask(3, broken_json=True, status_rc=1)
        self.assertEqual((got.returncode, asked), (75, 3))
        self.assertIn("exited 1 three times", got.stderr)


class BuildDirLockTests(unittest.TestCase):
    """A second `cmake --build` into a live tree is refused, naming its holder."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.bindir = self.tmp / "bin"
        self.bindir.mkdir()
        cmake = self.bindir / "cmake"
        cmake.write_text("#!/usr/bin/env bash\n"
                         'touch "$PULP_TEST_READY"; echo "BUILT $*"; sleep "${PULP_TEST_SLEEP:-0}"\n')
        cmake.chmod(0o755)
        self.build = self.tmp / "build"
        self.ready = self.tmp / "ready"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _env(self, **extra: str) -> dict[str, str]:
        env = {k: v for k, v in os.environ.items() if k not in (
            "PULP_BUILD_DIR_LOCK_HELD", "PULP_BUILD_DIR_LOCK")}
        env.update({
            "PATH": f"{self.bindir}{os.pathsep}{os.environ['PATH']}",
            "PULP_TARTCI_LEASES": "0",
            "PULP_BUILD_DIR_LOCK_ROOT": str(self.tmp / "state"),
            "PULP_TEST_READY": str(self.ready),
        })
        env.update(extra)
        return env

    def _build(self, **extra: str) -> subprocess.CompletedProcess:
        return subprocess.run(["bash", str(SCRIPT), "cmake", "--build", str(self.build)],
                              capture_output=True, text=True, check=False,
                              env=self._env(**extra), timeout=60)

    def _hold(self) -> subprocess.Popen:
        proc = subprocess.Popen(["bash", str(SCRIPT), "cmake", "--build", str(self.build)],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                env=self._env(PULP_TEST_SLEEP="30"),
                                start_new_session=True)
        deadline = time.monotonic() + 20
        while not self.ready.exists():
            self.assertLess(time.monotonic(), deadline, "first build never started")
            time.sleep(0.05)
        self.ready.unlink()
        return proc

    @staticmethod
    def _stop(proc: subprocess.Popen, sig: int = signal.SIGTERM) -> None:
        # The whole build tree, as a terminal or a job runner would signal it.
        try:
            os.killpg(proc.pid, sig)
        except ProcessLookupError:
            pass
        proc.wait(timeout=20)

    def test_control_an_uncontended_build_runs(self) -> None:
        r = self._build()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("BUILT --build", r.stdout)

    def test_concurrent_build_into_the_same_tree_is_refused(self) -> None:
        holder = self._hold()
        try:
            r = self._build()
        finally:
            self._stop(holder)
        self.assertEqual(r.returncode, 75, r.stderr)
        self.assertNotIn("BUILT", r.stdout)
        self.assertIn("is already being built", r.stderr)
        self.assertIn("(alive)", r.stderr)

    def test_a_different_tree_is_not_blocked(self) -> None:
        holder = self._hold()
        try:
            r = subprocess.run(
                ["bash", str(SCRIPT), "cmake", "--build", str(self.tmp / "other")],
                capture_output=True, text=True, check=False, env=self._env(), timeout=60)
        finally:
            self._stop(holder)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_a_killed_build_leaves_no_stale_lock(self) -> None:
        holder = self._hold()
        self._stop(holder, signal.SIGKILL)
        r = self._build()
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_windows_bash_skips_the_lock(self) -> None:
        # Git Bash cannot hand the build to a native python3 re-exec, so the
        # lock is POSIX-only there, as it is in the C++ CLI.
        winbin = self.tmp / "winbin"
        winbin.mkdir()
        uname = winbin / "uname"
        uname.write_text("#!/usr/bin/env bash\necho MINGW64_NT-10.0-20348\n")
        uname.chmod(0o755)
        holder = self._hold()
        try:
            r = subprocess.run(
                ["bash", str(SCRIPT), "cmake", "--build", str(self.build)],
                capture_output=True, text=True, check=False, timeout=60,
                env=self._env(PATH=f"{winbin}{os.pathsep}{self.bindir}{os.pathsep}{os.environ['PATH']}"))
        finally:
            self._stop(holder)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("BUILT --build", r.stdout)

    def test_a_locked_parent_stage_may_build_its_own_tree(self) -> None:
        r = subprocess.run(
            [sys.executable, str(SCRIPT.with_name("build_dir_lock.py")),
             "--build-dir", str(self.build), "--",
             "bash", str(SCRIPT), "cmake", "--build", str(self.build)],
            capture_output=True, text=True, check=False, env=self._env(), timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("BUILT --build", r.stdout)


@unittest.skipIf(sys.platform == "win32", "POSIX wrapper")
class CheckoutLocationTests(unittest.TestCase):
    """A checkout in a temporary directory is refused before any lease."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.checkout = self.tmp / "checkout"
        ci = self.checkout / "tools" / "ci"
        ci.mkdir(parents=True)
        for name in ("governed-build.sh", "checkout_location_guard.py",
                     "build_dir_lock.py", "record_build_metric.sh"):
            shutil.copy2(SCRIPT.with_name(name), ci / name)
        self.copy = ci / "governed-build.sh"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _run(self, script: Path, **extra: str) -> subprocess.CompletedProcess:
        env = {k: v for k, v in os.environ.items()
               if k not in ("GITHUB_ACTIONS", "PULP_ALLOW_TMP_CHECKOUT")}
        env.update({"TMPDIR": str(self.tmp), "PULP_TARTCI_LEASES": "0"})
        env.update(extra)
        return subprocess.run(["bash", str(script), "sh", "-c", "echo RAN"],
                              capture_output=True, text=True, check=False, env=env,
                              timeout=60)

    def test_control_the_real_checkout_is_allowed(self) -> None:
        r = self._run(SCRIPT)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("RAN", r.stdout)

    def test_temporary_checkout_is_refused(self) -> None:
        r = self._run(self.copy)
        self.assertEqual(r.returncode, 3, r.stderr)
        self.assertNotIn("RAN", r.stdout)
        self.assertIn("temporary directory", r.stderr)
        self.assertNotIn("lease", r.stderr)

    def test_override_allows_a_deliberate_temporary_checkout(self) -> None:
        r = self._run(self.copy, PULP_ALLOW_TMP_CHECKOUT="1")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("RAN", r.stdout)


class TartciLeaseRecoveryIntegrationTests(unittest.TestCase):
    """Out-of-process proof of the store contract used after SIGKILL.

    The Pulp wrapper cannot run its EXIT trap after SIGKILL. Current tartci
    makes recovery bounded anyway: every acquire revalidates owner PID, process
    start time, and host boot identity under the store lock before capacity is
    calculated. These tests use a private temporary store and never touch host
    lease state.
    """

    @classmethod
    def setUpClass(cls) -> None:
        governed_candidate = os.environ.get("PULP_GOVERNED_TARTCI_BIN")
        candidate = (
            governed_candidate
            or os.environ.get("PULP_REAL_TARTCI_BIN")
            or shutil.which("tartci")
        )
        if not candidate:
            raise unittest.SkipTest("tartci unavailable; hermetic governor tests still run")
        probe = subprocess.run(
            [candidate, "leases", "acquire", "--help"],
            capture_output=True,
            text=True,
            check=False,
        )
        if probe.returncode != 0:
            if governed_candidate:
                raise AssertionError(
                    "governed CTest's tartci lacks the required lease-store contract: "
                    + probe.stdout
                    + probe.stderr
                )
            raise unittest.SkipTest("installed tartci lacks the lease-store contract")
        cls.tartci = candidate

    def _acquire(
        self, store: Path, lease_id: str, pid: int, *, stale_secs: int = 300
    ) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [
                self.tartci,
                "leases",
                "acquire",
                "--store-dir",
                str(store),
                "--capacity",
                "2",
                "--capacity-mem-mb",
                "0",
                "--reserved-gate-cores",
                "0",
                "--stale-secs",
                str(stale_secs),
                "--cores",
                "2",
                "--priority",
                "build",
                "--pid",
                str(pid),
                "--id",
                lease_id,
                "--kind",
                "shipyard-local",
                "--owner",
                "governed-build-regression",
                "--json",
            ],
            capture_output=True,
            text=True,
            check=False,
        )

    @staticmethod
    def _replace_record_identity(store: Path, lease_id: str, **fields: object) -> None:
        path = store / "leases.json"
        records = json.loads(path.read_text(encoding="utf-8"))
        matches = [record for record in records if record.get("id") == lease_id]
        if len(matches) != 1:
            raise AssertionError(f"expected one private-store record for {lease_id}")
        matches[0].update(fields)
        path.write_text(
            json.dumps(records, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )

    def test_next_acquire_reaps_a_fresh_sigkilled_owner(self) -> None:
        with tempfile.TemporaryDirectory() as raw_tmp:
            store = Path(raw_tmp) / "leases"
            owner = subprocess.Popen(
                [sys.executable, "-c", "import time; time.sleep(60)"]
            )
            try:
                first = self._acquire(store, "sigkilled-owner", owner.pid)
                self.assertEqual(first.returncode, 0, first.stdout + first.stderr)

                os.kill(owner.pid, signal.SIGKILL)
                owner.wait(timeout=5)

                recovered = self._acquire(store, "replacement", os.getpid())
                self.assertEqual(
                    recovered.returncode, 0, recovered.stdout + recovered.stderr
                )
                body = json.loads(recovered.stdout)
                self.assertEqual(
                    body["reaped"],
                    [{"id": "sigkilled-owner", "reason": "identity_mismatch"}],
                )
                self.assertEqual(body["capacity"]["used_cores"], 2)
            finally:
                if owner.poll() is None:
                    owner.kill()
                    owner.wait(timeout=5)

    def test_stale_live_owner_still_blocks_capacity(self) -> None:
        with tempfile.TemporaryDirectory() as raw_tmp:
            store = Path(raw_tmp) / "leases"
            held = self._acquire(store, "live-owner", os.getpid())
            self.assertEqual(held.returncode, 0, held.stdout + held.stderr)

            # Zero makes the just-written heartbeat deterministically stale;
            # identity, not elapsed time, remains the authority for eviction.
            denied = self._acquire(
                store, "contender", os.getpid(), stale_secs=0
            )
            self.assertEqual(denied.returncode, 75, denied.stdout + denied.stderr)
            body = json.loads(denied.stdout)
            self.assertEqual(body["reason"], "capacity_exceeded")
            self.assertEqual(body["reaped"], [])
            self.assertEqual(
                body["problems"],
                ["stale_heartbeat_live_owner:live-owner"],
            )
            self.assertEqual(body["capacity"]["used_cores"], 2)

    def test_live_pid_with_wrong_process_start_is_reaped(self) -> None:
        with tempfile.TemporaryDirectory() as raw_tmp:
            store = Path(raw_tmp) / "leases"
            held = self._acquire(store, "reused-pid-owner", os.getpid())
            self.assertEqual(held.returncode, 0, held.stdout + held.stderr)
            self._replace_record_identity(
                store,
                "reused-pid-owner",
                process_start_time="Mon Jan 1 00:00:00 2001",
            )

            recovered = self._acquire(store, "replacement", os.getpid())
            self.assertEqual(
                recovered.returncode, 0, recovered.stdout + recovered.stderr
            )
            body = json.loads(recovered.stdout)
            self.assertEqual(
                body["reaped"],
                [{"id": "reused-pid-owner", "reason": "identity_mismatch"}],
            )

    def test_real_tartci_agent_floor_grant_drives_the_wrapper(self) -> None:
        """The wrapper parses the grant a real tartci emits, not only the stub's.

        A private store with 4 cores and a 3-core floor pool is filled by a
        live holder, so the wrapper's ordinary acquires are refused and the
        `--allow-floor` retry is the only way in.
        """
        probe = subprocess.run([self.tartci, "leases", "acquire", "--help"],
                               capture_output=True, text=True, check=False)
        if "--allow-floor" not in probe.stdout:
            raise unittest.SkipTest("installed tartci predates agent-floor leases")
        with tempfile.TemporaryDirectory() as raw_tmp:
            tmp = Path(raw_tmp)
            store = tmp / "leases"
            common = ["--store-dir", str(store), "--capacity", "4",
                      "--capacity-mem-mb", "0", "--reserved-gate-cores", "0",
                      "--agent-floor-cores", "3", "--agent-floor-pool-cores", "3"]
            held = subprocess.run(
                [self.tartci, "leases", "acquire", *common, "--cores", "4",
                 "--priority", "build", "--pid", str(os.getpid()),
                 "--id", "holder", "--kind", "shipyard-local", "--json"],
                capture_output=True, text=True, check=False)
            self.assertEqual(held.returncode, 0, held.stdout + held.stderr)
            shim = tmp / "tartci"
            quoted = " ".join(f"'{arg}'" for arg in common)
            shim.write_text(
                "#!/usr/bin/env bash\n"
                'if [ "$1" = host-profile ]; then\n'
                "  echo PULP_BUILD_JOBS=4; echo TARTCI_AGENT_QOS=normal; exit 0\n"
                "fi\n"
                'if [ "$1" = leases ]; then\n'
                '  sub="$2"; shift 2\n'
                f'  exec "{self.tartci}" leases "$sub" {quoted} "$@"\n'
                "fi\n"
                f'exec "{self.tartci}" "$@"\n')
            shim.chmod(0o755)
            taskpolicy = tmp / "taskpolicy"
            taskpolicy.write_text('#!/usr/bin/env bash\n'
                                  'echo "TASKPOLICY=$1"; if [ "$1" = "-c" ]; then shift 2; else shift; fi; exec "$@"\n')
            taskpolicy.chmod(0o755)
            env = {k: v for k, v in os.environ.items()
                   if k not in ("PULP_BUILD_JOBS", "PULP_TARTCI_LEASES",
                                "PULP_TARTCI_TASKPOLICY")}
            env.update(PULP_TARTCI_BIN=str(shim),
                       PATH=f"{tmp}{os.pathsep}{os.environ['PATH']}",
                       PULP_GOVERNED_BUILD_MIN_JOBS="2",
                       # The floor is a background-class path; an interactive
                       # build is never floored.
                       PULP_BUILD_CLASS="background")
            r = subprocess.run(
                ["bash", str(SCRIPT), "sh", "-c",
                 'echo "JOBS=$CMAKE_BUILD_PARALLEL_LEVEL"'],
                capture_output=True, text=True, encoding="utf-8", check=False, env=env)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("JOBS=3", r.stdout, r.stderr)
            expected_qos = "TASKPOLICY=-c" if "utility QoS" in r.stderr else "TASKPOLICY=-b"
            self.assertIn(expected_qos, r.stdout, r.stderr)
            after = subprocess.run(
                [self.tartci, "leases", "status", *common, "--json"],
                capture_output=True, text=True, check=False)
            ids = [lease.get("id") for lease in json.loads(after.stdout)["leases"]]
            self.assertEqual(ids, ["holder"], "the floor lease was not released")

    def test_real_tartci_interactive_class_takes_a_partial_lease_at_normal_qos(self) -> None:
        """Against a class-aware tartci, an interactive build on a busy host
        takes the share that fits, at normal QoS, and never a floor lease."""
        probe = subprocess.run([self.tartci, "leases", "acquire", "--help"],
                               capture_output=True, text=True, check=False)
        if "--class" not in probe.stdout:
            raise unittest.SkipTest("installed tartci predates build classes")
        with tempfile.TemporaryDirectory() as raw_tmp:
            tmp = Path(raw_tmp)
            store = tmp / "leases"
            common = ["--store-dir", str(store), "--capacity", "8",
                      "--capacity-mem-mb", "0", "--reserved-gate-cores", "2",
                      "--agent-floor-cores", "3", "--agent-floor-pool-cores", "3",
                      "--dynamic-lending", "off", "--background-share-cores", "4"]
            held = subprocess.run(
                [self.tartci, "leases", "acquire", *common, "--cores", "4",
                 "--priority", "build", "--class", "background",
                 "--pid", str(os.getpid()), "--id", "validation",
                 "--kind", "shipyard-local", "--json"],
                capture_output=True, text=True, check=False)
            self.assertEqual(held.returncode, 0, held.stdout + held.stderr)
            shim = tmp / "tartci"
            quoted = " ".join(f"'{arg}'" for arg in common)
            shim.write_text(
                "#!/usr/bin/env bash\n"
                'if [ "$1" = host-profile ]; then\n'
                "  echo PULP_BUILD_JOBS=4; echo TARTCI_AGENT_QOS=background\n"
                "  echo TARTCI_GOVERNOR_SCHEMA=1; echo TARTCI_INTERACTIVE_BUILD_JOBS=8\n"
                "  echo TARTCI_INTERACTIVE_MIN_CORES=2; echo TARTCI_INTERACTIVE_WAIT_SECS=0\n"
                "  echo TARTCI_BACKGROUND_QOS=background; exit 0\n"
                "fi\n"
                'if [ "$1" = leases ]; then\n'
                '  sub="$2"; shift 2\n'
                f'  exec "{self.tartci}" leases "$sub" {quoted} "$@"\n'
                "fi\n"
                f'exec "{self.tartci}" "$@"\n')
            shim.chmod(0o755)
            taskpolicy = tmp / "taskpolicy"
            taskpolicy.write_text('#!/usr/bin/env bash\n'
                                  'echo "TASKPOLICY=$1"; if [ "$1" = "-c" ]; then shift 2; else shift; fi; exec "$@"\n')
            taskpolicy.chmod(0o755)
            env = {k: v for k, v in os.environ.items()
                   if k not in ("PULP_BUILD_JOBS", "PULP_TARTCI_LEASES",
                                "PULP_TARTCI_TASKPOLICY", "PULP_BUILD_CLASS")}
            env.update(PULP_TARTCI_BIN=str(shim),
                       PATH=f"{tmp}{os.pathsep}{os.environ['PATH']}",
                       PULP_GOVERNED_BUILD_MIN_JOBS="2")
            r = subprocess.run(
                ["bash", str(SCRIPT), "sh", "-c",
                 'echo "JOBS=$CMAKE_BUILD_PARALLEL_LEVEL"'],
                capture_output=True, text=True, encoding="utf-8", check=False, env=env)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            # Non-gate budget 6, 4 held by the validation: 2 fit.
            self.assertIn("JOBS=2", r.stdout, r.stderr)
            self.assertNotIn("TASKPOLICY", r.stdout, r.stderr)
            self.assertIn("interactive lease acquired", r.stderr)
            after = subprocess.run(
                [self.tartci, "leases", "status", *common, "--json"],
                capture_output=True, text=True, check=False)
            ids = [lease.get("id") for lease in json.loads(after.stdout)["leases"]]
            self.assertEqual(ids, ["validation"], "the interactive lease was not released")

    def test_live_pid_from_another_boot_is_reaped(self) -> None:
        with tempfile.TemporaryDirectory() as raw_tmp:
            store = Path(raw_tmp) / "leases"
            held = self._acquire(store, "old-boot-owner", os.getpid())
            self.assertEqual(held.returncode, 0, held.stdout + held.stderr)
            record = json.loads(held.stdout)["lease"]
            if record["host_boot_time"] == "unknown":
                self.skipTest("host does not expose a boot identity")
            # A process recorded on another boot cannot share the start time of
            # one alive now, so a real cross-boot record differs in both.
            self._replace_record_identity(
                store,
                "old-boot-owner",
                host_boot_time="definitely-not-the-current-boot",
                process_start_time="Mon Jan 1 00:00:00 2001",
            )

            recovered = self._acquire(store, "replacement", os.getpid())
            self.assertEqual(
                recovered.returncode, 0, recovered.stdout + recovered.stderr
            )
            body = json.loads(recovered.stdout)
            self.assertEqual(
                body["reaped"],
                [{"id": "old-boot-owner", "reason": "identity_mismatch"}],
            )

    def test_matching_start_outranks_a_changed_boot_string(self) -> None:
        # kern.boottime is a rendered string that moves when the calendar is
        # adjusted; a recorded start time that still matches proves the owner
        # alive, so its lease is kept and the second build is refused.
        with tempfile.TemporaryDirectory() as raw_tmp:
            store = Path(raw_tmp) / "leases"
            held = self._acquire(store, "boot-string-moved", os.getpid())
            self.assertEqual(held.returncode, 0, held.stdout + held.stderr)
            record = json.loads(held.stdout)["lease"]
            if record["host_boot_time"] == "unknown" or not record.get("process_start_time"):
                self.skipTest("host does not expose a boot or process-start identity")
            self._replace_record_identity(
                store,
                "boot-string-moved",
                host_boot_time="definitely-not-the-current-boot",
            )

            refused = self._acquire(store, "replacement", os.getpid())
            self.assertEqual(refused.returncode, 75, refused.stdout + refused.stderr)
            body = json.loads(refused.stdout)
            self.assertEqual(body.get("reaped", []), [])


class BuildMetricRecordTests(unittest.TestCase):
    """The wrapper reports each build to `shipyard metrics record`, and a
    missing or disabled recorder can never change the build's outcome."""

    RECORDER = "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$SHIPYARD_ARGS_OUT\"\n"

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.bindir = Path(self._tmp.name)
        sy = self.bindir / "shipyard"
        sy.write_text(self.RECORDER)
        sy.chmod(0o755)
        self.out = self.bindir / "args.txt"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _run(self, exit_code: int, metrics: str) -> subprocess.CompletedProcess:
        env = {**os.environ, "PATH": f"{self.bindir}{os.pathsep}{os.environ['PATH']}",
               "PULP_TARTCI_LEASES": "0", "PULP_BUILD_METRICS": metrics,
               "SHIPYARD_ARGS_OUT": str(self.out)}
        return subprocess.run(
            ["bash", str(SCRIPT), "sh", "-c", f"exit {exit_code}", "sh",
             "--target", "pulp-test-widgets"],
            capture_output=True, text=True, encoding="utf-8", check=False, env=env)

    def _recorded(self) -> list[str]:
        # The record runs detached in the background.
        for _ in range(100):
            if self.out.exists() and self.out.read_text().strip():
                return self.out.read_text().splitlines()
            time.sleep(0.05)
        return []

    def _value(self, args: list[str], flag: str) -> str:
        return args[args.index(flag) + 1]

    def test_failed_focused_build_is_recorded_with_its_outcome(self) -> None:
        r = self._run(3, "1")
        self.assertEqual(r.returncode, 3, r.stderr)
        args = self._recorded()
        self.assertTrue(args, "no metrics record was made")
        self.assertEqual(args[:2], ["metrics", "record"])
        self.assertEqual(self._value(args, "--target"), "local-build/focused")
        self.assertEqual(self._value(args, "--workflow"), "targets:1/?:pulp-test-widgets")
        self.assertEqual(self._value(args, "--provider"), "governed-build")
        self.assertEqual(self._value(args, "--job"), "governed-build")
        self.assertEqual(self._value(args, "--status"), "failure")
        self.assertEqual(self._value(args, "--exit-code"), "3")
        self.assertEqual(self._value(args, "--routing-decision"), "tier0")
        self.assertRegex(self._value(args, "--profile"), r"^j[0-9]+$")
        self.assertRegex(self._value(args, "--duration-ms"), r"^[0-9]+$")

    def test_disabled_recorder_records_nothing(self) -> None:
        r = self._run(0, "0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._recorded(), [])


class RecordBuildMetricScriptTests(unittest.TestCase):
    """record_build_metric.sh is the one local-build metrics contract, shared by
    this wrapper and the `pulp build` CLI; pin what it sends and when it sends
    nothing."""

    SCRIPT = Path(__file__).with_name("record_build_metric.sh")

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.bindir = Path(self._tmp.name)
        sy = self.bindir / "shipyard"
        sy.write_text(BuildMetricRecordTests.RECORDER)
        sy.chmod(0o755)
        self.out = self.bindir / "args.txt"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _run(self, *fields: str, path: str | None = None, metrics: str = "1") -> list[str]:
        env = {**os.environ, "PULP_BUILD_METRICS": metrics, "SHIPYARD_ARGS_OUT": str(self.out),
               "PATH": path if path is not None else f"{self.bindir}{os.pathsep}{os.environ['PATH']}"}
        t0 = time.monotonic()
        r = subprocess.run(["bash", str(self.SCRIPT), *fields], capture_output=True, text=True,
                           check=False, env=env)
        self.assertLess(time.monotonic() - t0, 2.0, "the recorder must return immediately")
        self.assertEqual((r.returncode, r.stdout, r.stderr), (0, "", ""))
        for _ in range(60):
            if self.out.exists() and self.out.read_text().strip():
                return self.out.read_text().splitlines()
            time.sleep(0.05)
        return []

    BASE = ("--provider", "pulp-cli", "--start", "1790000000", "--end", "1790000012",
            "--exit-code", "0", "--jobs", "6", "--grant", "host-profile")

    def test_focused_build_carries_count_total_and_targets(self) -> None:
        args = self._run(*self.BASE, "--duration-ms", "12345", "--total-targets", "1708",
                         "--target", "pulp-view-core", "--target", "pulp-test-widgets")
        v = lambda flag: args[args.index(flag) + 1]
        self.assertEqual(args[:6], ["metrics", "record", "--project", "pulp", "--job", "governed-build"])
        self.assertEqual(v("--target"), "local-build/focused")
        self.assertEqual(v("--workflow"), "targets:2/1708:pulp-view-core,pulp-test-widgets")
        self.assertEqual(v("--provider"), "pulp-cli")
        self.assertEqual(v("--duration-ms"), "12345")
        self.assertEqual(v("--profile"), "j6")
        self.assertEqual(v("--routing-decision"), "host-profile")
        self.assertEqual(v("--status"), "success")
        self.assertEqual(v("--started-at"), "2026-09-21T14:13:20Z")
        self.assertEqual(v("--completed-at"), "2026-09-21T14:13:32Z")

    def test_full_build_without_precise_duration(self) -> None:
        args = self._run(*self.BASE)
        v = lambda flag: args[args.index(flag) + 1]
        self.assertEqual(v("--target"), "local-build/all")
        self.assertEqual(v("--workflow"), "targets:all")
        self.assertEqual(v("--duration-ms"), "12000")

    def test_records_nothing_when_disabled_absent_or_malformed(self) -> None:
        self.assertEqual(self._run(*self.BASE, metrics="0"), [])
        self.assertEqual(self._run(*self.BASE, path="/usr/bin:/bin"), [])
        self.assertEqual(self._run("--start", "x", "--end", "1", "--exit-code", "0"), [])
        self.assertEqual(self._run(*self.BASE, "--from-the-future", "1"), [])


class BuildClassTests(unittest.TestCase):
    """PULP_BUILD_CLASS: interactive (default) vs background.

    Interactive never runs at background QoS and never takes a floor lease,
    against any tartci. On a class-aware tartci (TARTCI_GOVERNOR_SCHEMA in
    host-profile) both classes pass `--class`, and the store's partial grant
    is the build's parallelism.
    """

    # Same stub tartci, taskpolicy stand-in and runner as GovernedBuildTests,
    # without inheriting (and re-running) its test methods.
    setUpClass = GovernedBuildTests.__dict__["setUpClass"]
    tearDownClass = GovernedBuildTests.__dict__["tearDownClass"]
    _run = GovernedBuildTests._run
    _granted = GovernedBuildTests._granted

    def _run_class(self, build_class: str | None, **stub_env: str):
        # None = PULP_BUILD_CLASS absent: the default a `pulp build` sees.
        return self._run(PULP_BUILD_CLASS=build_class or "__unset__", **stub_env)

    def _with_args_log(self, build_class: str | None, **stub_env: str):
        log = self.bindir / f"acquire-args-{os.getpid()}-{time.monotonic_ns()}.log"
        r = self._run_class(build_class, STUB_ARGS_LOG=str(log), **stub_env)
        args = log.read_text().splitlines() if log.exists() else []
        return r, args

    def test_default_class_is_interactive_and_asks_the_interactive_share(self) -> None:
        r, args = self._with_args_log(
            None, STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
            STUB_INTERACTIVE_JOBS="14", STUB_CLASS_GRANT="10")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), 10, r.stderr)
        self.assertEqual(len(args), 1, args)
        self.assertIn("--class interactive", args[0])
        self.assertIn("--cores 14", args[0])
        self.assertIn("--min-cores 2", args[0])

    def test_interactive_never_runs_background_qos_even_on_a_background_role(self) -> None:
        r = self._run_class("interactive", STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
                            STUB_AGENT_QOS="background", STUB_CLASS_GRANT="8")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn("TASKPOLICY=", r.stdout, r.stderr)
        self.assertEqual(self._granted(r), 8, r.stderr)

    def test_interactive_denial_goes_leaseless_at_normal_qos_not_the_agent_floor(self) -> None:
        r, args = self._with_args_log(
            "interactive", STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
            STUB_AGENT_QOS="background", STUB_CLASS_GRANT="0",
            STUB_FLOOR_GRANT="5", STUB_FREE_CORES="0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FLOOR, r.stderr)
        self.assertNotIn("TASKPOLICY=", r.stdout, r.stderr)
        self.assertFalse(any("--allow-floor" in line for line in args), args)
        self.assertIn("normal QoS", r.stderr)

    def test_interactive_on_an_old_tartci_skips_the_floor_and_background_qos(self) -> None:
        r, args = self._with_args_log(
            "interactive", STUB_PROFILE_JOBS=str(PROFILE_JOBS), STUB_FREE_CORES="0",
            STUB_AGENT_QOS="background", STUB_FLOOR_GRANT="5")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FLOOR, r.stderr)
        self.assertNotIn("TASKPOLICY=", r.stdout, r.stderr)
        self.assertFalse(any("--allow-floor" in line for line in args), args)
        self.assertFalse(any("--class" in line for line in args), args)

    def test_interactive_lease_on_an_old_tartci_runs_normal_qos(self) -> None:
        r = self._run_class("interactive", STUB_PROFILE_JOBS=str(PROFILE_JOBS),
                            STUB_AGENT_QOS="background", STUB_MAX_GRANT=str(PROFILE_JOBS))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), PROFILE_JOBS, r.stderr)
        self.assertNotIn("TASKPOLICY=", r.stdout, r.stderr)

    def test_background_asks_its_class_and_keeps_background_qos(self) -> None:
        r, args = self._with_args_log(
            "background", STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
            STUB_AGENT_QOS="background", STUB_CLASS_GRANT="4")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), 4, r.stderr)
        self.assertIn("TASKPOLICY=-b", r.stdout, r.stderr)
        self.assertIn("--class background", args[0])
        self.assertIn("--min-cores 1", args[0])

    def test_background_denial_still_takes_the_agent_floor(self) -> None:
        r, args = self._with_args_log(
            "background", STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
            STUB_CLASS_GRANT="0", STUB_FLOOR_GRANT="5", STUB_FREE_CORES="0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), 5, r.stderr)
        self.assertIn("TASKPOLICY=-b", r.stdout, r.stderr)
        self.assertTrue(any("--allow-floor" in line and "--class background" in line
                            for line in args), args)

    def test_a_leaseless_background_build_runs_at_the_hosts_floor_qos(self) -> None:
        """2026-12-25: a denied one-core generator got 16 s of CPU in 17 minutes under -b."""
        denied = dict(STUB_PROFILE_JOBS="6", STUB_CLASS_GRANT="0", STUB_FREE_CORES="0")
        for name, env, want in (
                ("denied", {}, "-c"),
                ("denied, older tartci", {"STUB_GOVERNOR": ""}, "-c"),
                ("host says background", {"STUB_HOST_FLOOR_QOS": "background"}, "-b"),
                ("host says nothing", {"STUB_HOST_FLOOR_QOS": ""}, "-b"),
                ("host says something unknown", {"STUB_HOST_FLOOR_QOS": "realtime"}, "-b"),
                ("a lease keeps the class's QoS", {"STUB_CLASS_GRANT": "4"}, "-b"),
                ("a floor lease keeps its grant's QoS", {"STUB_FLOOR_GRANT": "5"}, "-b"),
                ("the class is not throttled", {"STUB_AGENT_QOS": "normal"}, None),
                ("opted out", {"PULP_TARTCI_TASKPOLICY": "0"}, None)):
            with self.subTest(name):
                r = self._run_class("background", **{
                    "STUB_GOVERNOR": "1", "STUB_AGENT_QOS": "background",
                    "STUB_HOST_FLOOR_QOS": "utility", **denied, **env})
                self.assertEqual(r.returncode, 0, r.stderr)
                got = [t.split("=")[1] for t in r.stdout.split() if t.startswith("TASKPOLICY=")]
                self.assertEqual(got, [want] if want else [], r.stderr)
                if "GRANT" not in "".join(env):
                    self.assertEqual(self._granted(r), FLOOR, r.stderr)

    # --- the fallback log names the real reason ------------------------------
    #
    # Every failure falls back to a bounded leaseless build, but a denial is
    # host contention while an erroring tartci is a broken governor. The log
    # used to call both "denied after 90s".

    def test_interactive_denial_names_tartci_reason(self) -> None:
        r = self._run_class("interactive", STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
                            STUB_CLASS_GRANT="0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FLOOR, r.stderr)
        self.assertIn("denied by tartci", r.stderr)
        self.assertIn("capacity_exceeded", r.stderr)
        self.assertNotIn("after 90s", r.stderr)

    def test_interactive_tartci_error_is_not_reported_as_a_denial(self) -> None:
        r = self._run_class("interactive", STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
                            STUB_ACQUIRE_ERROR="lease store unreadable: bad json")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self._granted(r), FLOOR, r.stderr)
        self.assertIn("tartci leases acquire failed rc=2", r.stderr)
        self.assertIn("lease store unreadable: bad json", r.stderr)
        self.assertNotIn("denied", r.stderr)
        self.assertIn("normal QoS", r.stderr)

    def test_background_tartci_error_is_named_before_the_floor(self) -> None:
        r = self._run_class("background", STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
                            STUB_ACQUIRE_ERROR="lease store unreadable: bad json")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertGreaterEqual(self._granted(r), 1)
        self.assertIn("background lease not acquired: tartci leases acquire failed rc=2",
                      r.stderr)

    def test_missing_host_profile_names_why(self) -> None:
        disabled = self._run(PULP_TARTCI_LEASES="0")
        self.assertIn("leases disabled by PULP_TARTCI_LEASES=0", disabled.stderr)
        broken = self._run(STUB_FAIL_ALL="1")
        self.assertEqual(broken.returncode, 0, broken.stderr)
        self.assertIn("host-profile failed rc=3", broken.stderr)
        missing = self._run(PULP_TARTCI_BIN="/nonexistent/tartci",
                            PATH="/usr/bin:/bin")
        self.assertIn("tartci not found", missing.stderr)

    def test_a_long_class_grant_is_still_read_as_granted(self) -> None:
        r = self._run_class("interactive", STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
                            STUB_CLASS_GRANT="6", STUB_PAD_BYTES=str(256 * 1024))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("interactive lease acquired", r.stderr)

    def test_unknown_class_runs_interactive_and_says_so(self) -> None:
        r = self._run_class("urgent", STUB_GOVERNOR="1", STUB_PROFILE_JOBS="6",
                            STUB_CLASS_GRANT="6")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("unknown PULP_BUILD_CLASS=urgent", r.stderr)
        self.assertIn("interactive lease acquired", r.stderr)


if __name__ == "__main__":
    unittest.main()
