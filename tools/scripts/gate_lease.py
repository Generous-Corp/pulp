#!/usr/bin/env python3
"""Hold a background TartCI lease across a complete local gate command."""
from __future__ import annotations

import json
import os
import signal
import subprocess
import sys
import uuid

from run_capped import spawn, stop_group


def call(binary: str, *args: str) -> str:
    return subprocess.check_output([binary, *args], text=True, timeout=30)


def profile(binary: str) -> dict[str, str]:
    result = {}
    for line in call(binary, "host-profile").splitlines():
        key, sep, value = line.partition("=")
        if not sep or key in result:
            raise ValueError("ambiguous host profile")
        result[key] = value
    if result.get("TARTCI_ROLE") not in {"light", "dev-overflow", "dedicated-builder"}:
        raise ValueError("unknown host role")
    if result.get("TARTCI_SERVES_GATE") != "1":
        raise ValueError("missing gate host identity")
    for key in ("TARTCI_AGENT_BUILD_CAP_CORES", "TARTCI_BACKGROUND_SHARE_CORES"):
        if not result.get(key, "").isdigit() or int(result[key]) < 1:
            raise ValueError("missing agent capacity")
    return result


def lease_jobs(binary: str) -> int:
    """An environment ID is a locator, never proof of a lease."""
    host = profile(binary)
    data = json.loads(call(binary, "leases", "status", "--json"))
    matches = [r for r in data["leases"] if r.get("id") == os.environ.get("PULP_GATE_LEASE_ID")]
    if len(matches) != 1:
        raise ValueError("gate lease is absent or ambiguous")
    row = matches[0]
    jobs = row.get("lease_size_cores")
    if (type(jobs) is not int or not 0 < jobs <= int(host["TARTCI_AGENT_BUILD_CAP_CORES"])
            or jobs > int(host["TARTCI_BACKGROUND_SHARE_CORES"])
            or row.get("build_class") != "background" or row.get("floor", False)
            or row.get("command_kind") != "pulp-local-gates"):
        raise ValueError("lease is outside the background agent budget")
    # Check ancestry and process birth, so another agent's lease or a recycled
    # PID cannot authorize this command. A denied ps fails closed.
    pid = os.getpid()
    for _ in range(64):
        fields = call("ps", "-p", str(pid), "-o", "ppid=", "-o", "lstart=").strip().split(None, 1)
        if pid == row.get("pid"):
            if len(fields) != 2 or fields[1] != row.get("process_start_time"):
                break
            return jobs
        pid = int(fields[0])
        if pid <= 1:
            break
    raise ValueError("lease owner is not a live ancestor")


def run(binary: str, command: list[str]) -> int:
    supervisor = os.getppid()
    host = profile(binary)
    cores = min(int(host[k]) for k in ("TARTCI_AGENT_BUILD_CAP_CORES", "TARTCI_BACKGROUND_SHARE_CORES"))
    ident = "pulp-local-gates-" + uuid.uuid4().hex
    child = None

    def interrupted(signum, _frame):
        raise SystemExit(128 + signum)

    for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        signal.signal(sig, interrupted)
    try:
        grant = json.loads(call(binary, "leases", "acquire", "--id", ident,
                                "--cores", str(cores), "--min-cores", "1", "--wait-secs", "0",
                                "--priority", "build", "--class", "background",
                                "--kind", "pulp-local-gates", "--owner", "pulp-local-gates",
                                "--pid", str(os.getpid()), "--json"))
        jobs = grant.get("lease_size_cores")
        if grant.get("ok") is not True or type(jobs) is not int or not 0 < jobs <= cores or grant.get("floor", False):
            raise ValueError("no bounded background lease granted")
        env = dict(os.environ, PULP_GATE_LEASE_ID=ident, PULP_TARTCI_BIN=binary,
                   PULP_BUILD_CLASS="background")
        for key in ("PULP_BUILD_JOBS", "CMAKE_BUILD_PARALLEL_LEVEL", "CTEST_PARALLEL_LEVEL",
                    "CARGO_BUILD_JOBS", "PULP_DIFF_COVER_TEST_JOBS", "OMP_NUM_THREADS"):
            env[key] = str(jobs)
        # Priority failure is a refusal, not permission to run at normal QoS.
        command = ["nice", "-n", "19", *command]
        if sys.platform == "darwin":
            command = ["taskpolicy", "-b", *command]
        child, mask = spawn(command, lambda: None, env=env)
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)
        while True:
            try:
                return child.wait(timeout=15)
            except subprocess.TimeoutExpired:
                if os.getppid() != supervisor:
                    raise ValueError("gate launcher exited")
                heartbeat = json.loads(call(binary, "leases", "heartbeat", "--id", ident, "--json"))
                if heartbeat.get("ok") is not True:
                    raise ValueError("gate lease heartbeat failed")
    finally:
        # Both the terminal and the launcher can signal this owner. Block all
        # termination signals for the complete teardown so a second signal
        # cannot interrupt stop_group before the lease is released.
        old_mask = signal.pthread_sigmask(signal.SIG_BLOCK, (signal.SIGTERM, signal.SIGHUP, signal.SIGINT))
        try:
            for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
                signal.signal(sig, signal.SIG_IGN)
            # Stop descendants before releasing their budget, including on errors.
            if child is not None:
                stop_group(child)
            subprocess.run([binary, "leases", "release", "--id", ident, "--json"],
                           stdout=subprocess.DEVNULL, timeout=30, check=False)
        finally:
            signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)


def main() -> int:
    try:
        mode, binary, *command = sys.argv[1:]
        if mode == "check":
            print(lease_jobs(binary))
            return 0
        if mode != "run" or not command:
            raise ValueError("expected check or run with a command")
        # The lease owner survives a killed launcher long enough to stop the
        # command group and return its share. It never releases on behalf of
        # a live command merely because its own parent disappeared.
        owner = os.fork()
        if owner == 0:
            return run(binary, command)
        for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
            signal.signal(sig, lambda signum, _frame: os.kill(owner, signum))
        _, status = os.waitpid(owner, 0)
        return os.waitstatus_to_exitcode(status)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        print(f"[gate-host] REFUSED: {exc}", file=sys.stderr)
        return 75


if __name__ == "__main__":
    sys.exit(main())
