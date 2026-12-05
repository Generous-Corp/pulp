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
and say so, so a forgotten flag cannot stall every batch on the host. A record without an owner or a
readable expected_end cannot come from open (records are published whole by rename), so one older
than two minutes is treated as abandoned too.

Open and close act on the file the path resolves to, so a symlinked path changes the shared flag
and keeps the link. Both take an exclusive lock beside the flag while they check the owner and
publish or remove the record, so two opens cannot both win and a close cannot remove a window
someone else opened in the meantime.
"""
from __future__ import annotations

import argparse
import contextlib
import datetime as dt
import fcntl
import os
import tempfile
import sys
import time
from pathlib import Path

STALE_AFTER = dt.timedelta(minutes=30)
MALFORMED_AFTER_S = 120.0


def flag_path() -> Path:
    env = os.environ.get("PULP_QUIET_WINDOW")
    return Path(env).expanduser() if env else Path.home() / ".config" / "pulp" / "QUIET-WINDOW"


def target_of(path: Path) -> Path:
    """The shared flag file itself: a symlinked path resolves to what it points at."""
    return path.resolve() if path.is_symlink() else path


@contextlib.contextmanager
def _locked(target: Path):
    target.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(target) + ".lock", os.O_CREAT | os.O_RDWR, 0o644)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        fcntl.flock(fd, fcntl.LOCK_UN)
        os.close(fd)


def _publish(target: Path, text: str) -> None:
    """Write the whole record beside the target, then rename it over the target: a reader sees the
    old record or the new one, never a truncated one."""
    fd, tmp = tempfile.mkstemp(prefix=".quiet-window-", dir=str(target.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, target)
    except BaseException:
        with contextlib.suppress(FileNotFoundError):
            os.unlink(tmp)
        raise


def is_malformed(window: dict) -> bool:
    if not window.get("owner"):
        return True
    try:
        dt.datetime.fromisoformat(window.get("expected_end", ""))
    except ValueError:
        return True
    return False


def age_s(path: Path) -> float:
    try:
        return time.time() - target_of(path).stat().st_mtime  # clock-ok: file age against its own mtime
    except FileNotFoundError:
        return 0.0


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
        if is_malformed(w) and age_s(path or flag_path()) > MALFORMED_AFTER_S:
            log(f"quiet window record at {path or flag_path()} has no owner or end time and is over "
                f"{int(MALFORMED_AFTER_S)} s old; treating it as abandoned")
            return "stale"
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
        return open_window(path, args.owner, args.minutes, args.reason)
    return close_window(path, args.owner)


def open_window(path: Path, owner: str, minutes: float, reason: str) -> int:
    target = target_of(path)
    with _locked(target):
        w = read(target)
        if w and w.get("owner") != owner and not is_stale(w) and not (
                is_malformed(w) and age_s(target) > MALFORMED_AFTER_S):
            print(f"quiet window already open by {w.get('owner')} until {w.get('expected_end')}", file=sys.stderr)
            return 1
        start = dt.datetime.now().astimezone().replace(microsecond=0)
        end = start + dt.timedelta(minutes=minutes)
        _publish(target, f"owner: {owner}\nstart: {start.isoformat()}\nexpected_end: {end.isoformat()}\n"
                         f"reason: {reason}\n")
    print(f"quiet window open at {target} until {end.isoformat()}")
    return 0


def close_window(path: Path, owner: str) -> int:
    """Remove the flag itself, only while it is still this owner's. When the path is a symlink to a
    shared flag, the shared file is what every other agent reads, so that is what goes; the link
    stays for the next window."""
    target = target_of(path)
    with _locked(target):
        w = read(target)
        if w is None:
            print("no quiet window to close")
            return 0
        if w.get("owner") != owner:
            print(f"quiet window belongs to {w.get('owner')}, not {owner}; left open", file=sys.stderr)
            return 1
        target.unlink(missing_ok=True)
    if read(path) is not None:
        print(f"quiet window flag still readable at {path}; not closed", file=sys.stderr)
        return 1
    print(f"quiet window closed ({target})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
