#!/usr/bin/env python3
"""Run a command with a hard deadline and clean up its whole process group."""

import argparse
import os
import pathlib
import signal
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "scripts"))
import gpu_contained_process as contained


def terminate_group(process, grace_seconds=5):
    if process.poll() is not None:
        return
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        return

    deadline = time.monotonic() + grace_seconds
    while time.monotonic() < deadline:
        process.poll()
        pause = 0.05
        try:
            os.killpg(process.pid, 0)
        except ProcessLookupError:
            break
        except PermissionError:
            if sys.platform == "darwin":
                if contained.group_is_zombie_only(process.pid) is True:
                    break
                pause = contained.PROCESS_INSPECTION_INTERVAL_SECONDS
        time.sleep(pause)
    else:
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        except PermissionError as kill_error:
            if sys.platform != "darwin" or contained.group_is_zombie_only(process.pid) is not True:
                try:
                    process.wait(timeout=contained.TERMINATION_FINAL_SECONDS)
                except (OSError, subprocess.TimeoutExpired) as wait_error:
                    raise kill_error from wait_error
                raise
    process.wait(timeout=contained.TERMINATION_FINAL_SECONDS)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--timeout", type=float, required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command
    if command and command[0] == "--":
        command = command[1:]
    if args.timeout <= 0 or not command:
        parser.error("--timeout must be positive and a command must follow --")
    if os.name != "posix":
        parser.error("process-group deadlines require a POSIX runner")

    process = subprocess.Popen(command, start_new_session=True)

    previous_handlers = {}
    def terminate_from_signal(signum, _frame):
        terminate_group(process)
        raise SystemExit(128 + signum)

    for signum in (signal.SIGINT, signal.SIGTERM):
        previous_handlers[signum] = signal.signal(signum, terminate_from_signal)
    try:
        try:
            return process.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            print(
                f"deadline expired after {args.timeout:g}s: {' '.join(command)}",
                file=sys.stderr,
                flush=True,
            )
            terminate_group(process)
            return 124
    finally:
        for signum, handler in previous_handlers.items():
            signal.signal(signum, handler)


if __name__ == "__main__":
    raise SystemExit(main())
