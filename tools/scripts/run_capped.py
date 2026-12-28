#!/usr/bin/env python3
"""Run a command at low priority under a wall-time cap that survives this wrapper's own death.

    run_capped.py --seconds 600 --nice 19 [--background] -- python3 suite.py

The command runs in its own session so the whole group can be signalled. Exit
status is the command's, or 124 when the cap expired. A cap that fires means the
command did not finish, so a caller must treat 124 as "not checked", never as a
pass. The group is always stopped the same way, whatever ended the run (the cap,
SIGTERM, SIGHUP, SIGINT): TERM to the group, a short grace, then KILL to the
whole group whether or not the leader has exited, so a descendant that ignores
TERM cannot outlive the cap. --background also clamps the command's CPU QoS to
utility (macOS ``taskpolicy -c utility``), beyond nice. It deliberately does not
use ``taskpolicy -b``: that also moves disk I/O to the throttled tier, where a
suite that reads many files waits minutes on I/O behind other work on the
volume and times out while using almost no CPU. The fairness this wrapper is for
is CPU on a shared host.
Used by gates.sh on gate hosts, where build-free Python suites may run but must
not starve the gate VMs.
"""

from __future__ import annotations

import argparse
import math
import os
import shutil
import signal
import subprocess
import sys
import time

TIMED_OUT = 124
GRACE_S = float(os.environ.get("PULP_RUN_CAPPED_GRACE", "5"))
SETTLE_S = 1.0


def signal_group(pgid: int, sig: int) -> None:
    """Signal the group; a group with nothing left to signal is done.

    macOS answers EPERM, not ESRCH, when only zombies are left: members that
    have exited while a parent outside the group has not reaped them.
    """
    try:
        os.killpg(pgid, sig)
    except (ProcessLookupError, PermissionError):
        pass


def stop_group(proc: subprocess.Popen) -> None:
    """TERM the group, wait up to the grace for the leader, then KILL the whole group."""
    signal_group(proc.pid, signal.SIGTERM)
    try:
        proc.wait(timeout=GRACE_S)
        time.sleep(SETTLE_S)  # a descendant that honours TERM needs a moment after the leader
    except subprocess.TimeoutExpired:
        pass
    signal_group(proc.pid, signal.SIGKILL)
    proc.wait()


def target_niceness(current: int, requested: int) -> int:
    """The niceness the command runs at: the requested level, absolute.

    ``--nice N`` means "run at niceness N", not "N more than the caller". A
    caller that already runs below zero (a hosted runner started at -10) would
    otherwise land at N-10, so the lane would not be as low as asked. A caller
    already lower in priority than requested keeps its own value; this never
    raises priority.
    """
    return max(current, requested)


def note(message: str, label: str = "note: ") -> None:
    """Report a refusal on stderr, best effort.

    A diagnostic is a courtesy: a closed or broken stderr must never stop the
    gate before the suite runs, so a write failure here is dropped.
    """
    try:
        os.write(2, f"run_capped: {label}{message}\n".encode())
    except (OSError, ValueError):
        pass


def apply_niceness(requested: int) -> bool:
    """Lower this process's priority. Returns False when the host refuses.

    Priority only keeps a shared host responsive; it decides no check. A sandbox
    (an agent lane) can deny setpriority, and failing here would stop the gate
    before the command ran. A refusal is reported once and the command runs at
    the caller's priority; the wall-time cap and the command's own status are
    unaffected.
    """
    if not requested:
        return True
    try:
        current = os.getpriority(os.PRIO_PROCESS, 0)
        os.setpriority(os.PRIO_PROCESS, 0, target_niceness(current, requested))
    except OSError as exc:
        note(f"cannot lower priority ({exc.strerror}); running at the caller's priority")
        return False
    return True


TERMINATING = (signal.SIGTERM, signal.SIGHUP, signal.SIGINT)


def spawn(argv: list[str], lower_priority, **kwargs) -> tuple[subprocess.Popen, set]:
    """Start argv in its own session with termination signals deferred.

    A TERM/HUP/INT that lands between fork and the caller's cleanup scope would
    unwind the wrapper while the new group is owned by nothing that stops it.
    The signals stay blocked after this returns; the caller enters its cleanup
    scope and then calls ``pthread_sigmask(SIG_SETMASK, mask)`` with the mask
    returned here, so a pending signal fires only where the group is stopped.
    The child gets the original mask back before exec.
    """
    old = signal.pthread_sigmask(signal.SIG_BLOCK, TERMINATING)

    def child_setup() -> None:
        signal.pthread_sigmask(signal.SIG_SETMASK, old)
        lower_priority()

    try:
        return subprocess.Popen(argv, preexec_fn=child_setup,  # noqa: PLW1509 (POSIX only, by design)
                                start_new_session=True, **kwargs), old
    except BaseException:
        signal.pthread_sigmask(signal.SIG_SETMASK, old)
        raise


def valid_seconds(value: float) -> bool:
    return math.isfinite(value) and value > 0


def clamp_available(taskpolicy: str, lower_priority, deadline: float) -> bool:
    """True when `taskpolicy -c utility` can run a command in the real launch context.

    A sandbox that denies setpriority makes taskpolicy exit non-zero without
    running the command, which would turn a courtesy into a failed gate. The
    probe is launched the way the suite is (new session, requested niceness),
    runs inside the wrapper's wall-time deadline, and a probe still running at
    the deadline is stopped with its whole group.
    """
    try:
        probe, mask = spawn([taskpolicy, "-c", "utility", sys.executable, "-c", "pass"], lower_priority,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except OSError:
        return False
    try:
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)
        return probe.wait(timeout=max(0.0, min(30.0, deadline - time.monotonic()))) == 0
    except subprocess.TimeoutExpired:
        stop_group(probe)
        return False
    except BaseException:
        stop_group(probe)
        raise


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--seconds", type=float, required=True)
    ap.add_argument("--nice", type=int, default=0)
    ap.add_argument("--background", action="store_true")
    ap.add_argument("command", nargs=argparse.REMAINDER)
    args = ap.parse_args(argv[1:])
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        ap.error("a command is required after --")
    shown = command[0]
    if not valid_seconds(args.seconds):
        # inf, nan, zero and negative budgets must never run or pass anything.
        note(f"--seconds must be a finite number greater than zero, got {args.seconds!r}", label="")
        return 2
    deadline = time.monotonic() + args.seconds

    def on_signal(signum: int, _frame: object) -> None:
        raise SystemExit(128 + signum)

    # Handlers go in before anything is launched, so a TERM during the clamp
    # probe stops the probe's group instead of leaving it behind.
    for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        signal.signal(sig, on_signal)

    def lower_priority() -> None:
        apply_niceness(args.nice)

    taskpolicy = shutil.which("taskpolicy") if args.background else None
    if taskpolicy and not clamp_available(taskpolicy, lower_priority, deadline):
        note("taskpolicy is denied here; running without the utility clamp")
        taskpolicy = None
    if taskpolicy:
        command = [taskpolicy, "-c", "utility", *command]

    # One absolute deadline covers the probe, the launch and the run. A cap
    # that is already spent must not start the command.
    if time.monotonic() >= deadline:
        note(f"wall-time cap of {args.seconds:g}s expired before {shown} started", label="")
        return TIMED_OUT

    try:
        proc, mask = spawn(command, lower_priority)
    except OSError as exc:
        note(f"{shown} could not run: {exc}", label="")
        return 127

    try:
        # Signals were deferred across the spawn; a pending one fires here,
        # inside the scope that stops the group.
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)
        status = proc.wait(timeout=max(0.0, deadline - time.monotonic()))
        if time.monotonic() >= deadline:
            # The launch (or the wait) used the budget: a child that already
            # exited with any status, 0 included, did not finish in time.
            stop_group(proc)  # reap descendants it left in the group
            note(f"wall-time cap of {args.seconds:g}s expired; {shown} finished past it", label="")
            return TIMED_OUT
        return status
    except subprocess.TimeoutExpired:
        # Stop the group first: a diagnostic that cannot be written must not
        # leave the suite running or replace the 124 status.
        stop_group(proc)
        note(f"wall-time cap of {args.seconds:g}s expired; stopping {shown}", label="")
        return TIMED_OUT
    except BaseException:
        stop_group(proc)
        raise


if __name__ == "__main__":
    sys.exit(main(sys.argv))
