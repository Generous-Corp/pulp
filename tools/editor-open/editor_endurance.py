#!/usr/bin/env python3
"""Run repeated off-screen CLAP editor opens and emit a soak verdict."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import time
from typing import Iterable

REFUSAL = 77


def _ps(pid: int, field: str) -> str:
    try:
        return subprocess.check_output(["ps", "-o", f"{field}=", "-p", str(pid)], text=True, encoding="utf-8").strip()
    except (OSError, subprocess.CalledProcessError):
        return ""


def responsible_process() -> str:
    """Return the first controlling ancestor name, matching the probe's cmux rule."""
    pid = os.getpid()
    seen: set[int] = set()
    while pid > 1 and pid not in seen:
        seen.add(pid)
        name = Path(_ps(pid, "comm")).name
        if name in {"cmux", "sshd-session", "sshd", "launchd"}:
            return name
        parent = _ps(pid, "ppid")
        if not parent.isdigit():
            return ""
        pid = int(parent)
    return ""


def require_cmux(responsible: str | None = None) -> None:
    name = responsible if responsible is not None else responsible_process()
    if name != "cmux":
        shown = name or "unknown responsible process"
        raise SystemExit(
            f"editor-endurance: refusing to run: {shown}; run as a foreground child of a cmux shell"
            f" (exit {REFUSAL})"
        )


def diagnostic_reports(root: Path) -> set[Path]:
    if not root.exists():
        return set()
    return {p for p in root.glob("*.ips") if p.is_file()}


def run_probe(cmd: list[str], timeout: float) -> tuple[int, str, str]:
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, encoding="utf-8")
    return proc.returncode, proc.stdout, proc.stderr


def parse_probe_output(stdout: str, out_path: Path) -> dict:
    if out_path.exists():
        return json.loads(out_path.read_text(encoding="utf-8"))
    for line in reversed(stdout.splitlines()):
        try:
            value = json.loads(line)
            if isinstance(value, dict):
                return value
        except json.JSONDecodeError:
            continue
    raise ValueError("probe did not emit a JSON receipt")


def slope_mb_per_hour(samples: list[tuple[float, float]]) -> float:
    points = samples[1:]
    if len(points) < 2:
        return 0.0
    x0 = points[0][0]
    xs = [(x - x0) / 3600.0 for x, _ in points]
    ys = [y for _, y in points]
    mean_x = sum(xs) / len(xs)
    mean_y = sum(ys) / len(ys)
    denom = sum((x - mean_x) ** 2 for x in xs)
    if denom == 0:
        return 0.0
    return sum((x - mean_x) * (y - mean_y) for x, y in zip(xs, ys)) / denom


def leaks_clean(text: str) -> bool:
    lowered = text.lower()
    if re.search(r"\b(?:[1-9]\d*)\s+leaks?\b", lowered):
        return False
    return "no leaks" in lowered or "0 leaks" in lowered or "leaks clean" in lowered


def verdict(args: argparse.Namespace) -> dict:
    require_cmux(args.responsible_process)
    started = time.time()
    reports_before = diagnostic_reports(Path(args.diagnostic_reports))
    samples: list[tuple[float, float]] = []
    reasons: list[str] = []
    cycles: list[dict] = []
    plugin = str(Path(args.plugin).resolve())
    output_root = Path(args.out_dir)
    output_root.mkdir(parents=True, exist_ok=True)
    # A fresh directory prevents earlier runs from filling a missing cycle.
    run_dir = Path(tempfile.mkdtemp(prefix="run-", dir=output_root))
    for index in range(1, args.cycles + 1):
        out_path = run_dir / f"cycle-{index:04d}.json"
        cmd = [args.probe, "--format", "clap", "--plugin", plugin, "--out", str(out_path)]
        run_cmd = cmd
        if index == args.cycles and args.leaks_command and "{probe}" in args.leaks_command:
            run_cmd = ["/bin/sh", "-c", args.leaks_command.replace("{probe}", shlex.join(cmd))]
        try:
            code, stdout, stderr = run_probe(run_cmd, args.timeout)
        except subprocess.TimeoutExpired:
            code, stdout, stderr = 124, "", "probe timed out"
        if code == REFUSAL:
            raise SystemExit(f"editor-endurance: probe refused with exit 77: {stderr.strip()}")
        if code != 0:
            reasons.append(f"cycle {index}: probe exited {code}")
        try:
            receipt = parse_probe_output(stdout, out_path)
            rss = float(receipt.get("max_rss_bytes", 0)) / (1024 * 1024)
            if rss <= 0:
                raise ValueError("missing max_rss_bytes")
            samples.append((time.time(), rss))
            cycles.append({"cycle": index, "rss_mb": rss, "probe_exit": code})
        except (ValueError, json.JSONDecodeError) as exc:
            reasons.append(f"cycle {index}: invalid probe receipt: {exc}")
        if args.interval_seconds:
            time.sleep(args.interval_seconds)

    new_reports = sorted(diagnostic_reports(Path(args.diagnostic_reports)) - reports_before)
    if new_reports:
        reasons.append(f"new crash reports: {', '.join(str(p) for p in new_reports)}")
    slope = slope_mb_per_hour(samples)
    if slope >= args.max_slope_mb_per_hour:
        reasons.append(f"RSS slope {slope:.3f} MB/h is at or above {args.max_slope_mb_per_hour:.3f} MB/h")

    leak_text = ""
    if args.leaks_command:
        if "{probe}" in args.leaks_command:
            leak_text = stdout + stderr
            leak_code = code
        else:
            leak = subprocess.run(args.leaks_command, shell=True, capture_output=True, text=True, encoding="utf-8")
            leak_text = leak.stdout + leak.stderr
            leak_code = leak.returncode
        if leak_code != 0 or not leaks_clean(leak_text):
            reasons.append("leaks reported retained allocations")
    else:
        reasons.append("leaks command was not supplied")

    return {
        "schema": 1,
        "kind": "editor-endurance",
        "pass": not reasons,
        "cycles": cycles,
        "requested_cycles": args.cycles,
        "receipt_dir": str(run_dir.resolve()),
        "rss_slope_mb_per_hour": slope,
        "max_rss_slope_mb_per_hour": args.max_slope_mb_per_hour,
        "new_ips": [str(p) for p in new_reports],
        "leaks_clean": bool(args.leaks_command) and leaks_clean(leak_text),
        "started_at": started,
        "finished_at": time.time(),
        "reasons": reasons,
    }


def main(argv: Iterable[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True)
    parser.add_argument("--plugin", required=True)
    parser.add_argument("--cycles", type=int, default=200)
    parser.add_argument("--out-dir", default="editor-endurance-results")
    parser.add_argument("--diagnostic-reports", default=os.path.expanduser("~/Library/Logs/DiagnosticReports"))
    parser.add_argument("--timeout", type=float, default=120)
    parser.add_argument("--interval-seconds", type=float, default=0)
    parser.add_argument("--max-slope-mb-per-hour", type=float, default=1.0)
    parser.add_argument("--leaks-command", help="command to run at the end, usually a host-provided leaks wrapper")
    parser.add_argument("--responsible-process", help=argparse.SUPPRESS)
    parser.add_argument("--verdict", required=True)
    args = parser.parse_args(argv)
    if args.cycles < 1:
        parser.error("--cycles must be positive")
    try:
        result = verdict(args)
    except SystemExit as exc:
        if str(exc).startswith("editor-endurance:"):
            print(str(exc), file=sys.stderr)
            return REFUSAL
        raise
    Path(args.verdict).write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(json.dumps(result, sort_keys=True))
    return 0 if result["pass"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
