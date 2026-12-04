#!/usr/bin/env python3
"""quiet_window: one host-wide flag that asks measurement batches to wait.

A timing measurement (audio overruns, editor open time) is only meaningful on a host that is not
also running other agents' batches. Messages between agents arrive late; a file does not. While the
flag exists, editor_ab.py waits before each probe run unless the window is its own.

The flag lives at $PULP_QUIET_WINDOW, else ~/.config/pulp/QUIET-WINDOW (a host can make that a
symlink to a shared location). It holds `key: value` lines: owner, start, expected_end (ISO
times) and reason.

  quiet_window.py open --owner NAME --minutes 90 --reason "audio overrun verdict"
  quiet_window.py close --owner NAME
  quiet_window.py status

A window past its expected end by more than 30 minutes is treated as abandoned: waiters proceed
and say so, so a forgotten flag cannot stall every batch on the host.
"""
from __future__ import annotations

import argparse
import datetime as dt
import os
import sys
import time
from pathlib import Path

STALE_AFTER = dt.timedelta(minutes=30)


def flag_path() -> Path:
    env = os.environ.get("PULP_QUIET_WINDOW")
    return Path(env).expanduser() if env else Path.home() / ".config" / "pulp" / "QUIET-WINDOW"


def read(path: Path | None = None) -> dict | None:
    path = path or flag_path()
    try:
        text = path.read_text(encoding="utf-8")
    except (FileNotFoundError, NotADirectoryError):
        return None
    out = {}
    for line in text.splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            out[k.strip()] = v.strip()
    return out


def is_stale(window: dict, now: dt.datetime | None = None) -> bool:
    now = now or dt.datetime.now().astimezone()
    try:
        end = dt.datetime.fromisoformat(window.get("expected_end", ""))
    except ValueError:
        return False
    return now > end + STALE_AFTER


def wait_for_quiet(me: str | None, poll_s: float = 15.0, log=print, path: Path | None = None,
                   sleep=time.sleep, now=None) -> str:
    """Block while someone else's window is open. Returns "clear", "own" or "stale"."""
    announced = False
    while True:
        w = read(path)
        if w is None:
            return "clear"
        if me and w.get("owner") == me:
            return "own"
        if is_stale(w, now() if now else None):
            log(f"quiet window by {w.get('owner')} ended {w.get('expected_end')} and was never closed; proceeding")
            return "stale"
        if not announced:
            log(f"waiting: quiet window by {w.get('owner')} until {w.get('expected_end')} ({w.get('reason', '')})")
            announced = True
        sleep(poll_s)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    o = sub.add_parser("open")
    o.add_argument("--owner", required=True)
    o.add_argument("--minutes", type=float, required=True)
    o.add_argument("--reason", required=True)
    c = sub.add_parser("close")
    c.add_argument("--owner", required=True)
    sub.add_parser("status")
    args = ap.parse_args(argv)
    path = flag_path()
    if args.cmd == "status":
        w = read(path)
        print("no quiet window" if w is None else "\n".join(f"{k}: {v}" for k, v in w.items())
              + ("\n(stale: past expected end by over 30 min)" if w and is_stale(w) else ""))
        return 0
    if args.cmd == "open":
        w = read(path)
        if w and w.get("owner") != args.owner and not is_stale(w):
            print(f"quiet window already open by {w.get('owner')} until {w.get('expected_end')}", file=sys.stderr)
            return 1
        start = dt.datetime.now().astimezone().replace(microsecond=0)
        end = start + dt.timedelta(minutes=args.minutes)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f"owner: {args.owner}\nstart: {start.isoformat()}\nexpected_end: {end.isoformat()}\n"
                        f"reason: {args.reason}\n", encoding="utf-8")
        print(f"quiet window open at {path} until {end.isoformat()}")
        return 0
    w = read(path)
    if w is None:
        print("no quiet window to close")
        return 0
    if w.get("owner") != args.owner:
        print(f"quiet window belongs to {w.get('owner')}, not {args.owner}; left open", file=sys.stderr)
        return 1
    return close_flag(path)


def close_flag(path: Path) -> int:
    """Remove the flag itself. When the path is a symlink to a shared flag, the shared file is what
    every other agent reads, so that is what goes; the link stays for the next window."""
    target = path.resolve() if path.is_symlink() else path
    target.unlink(missing_ok=True)
    if read(path) is not None:
        print(f"quiet window flag still readable at {path}; not closed", file=sys.stderr)
        return 1
    print(f"quiet window closed ({target})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
