#!/usr/bin/env python3
"""Collect and judge paired Windows and Linux PulpGain CLAP editor samples."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import socket
from statistics import median, quantiles
import subprocess
import time

ARMS = ("a", "b", "aa", "defect")
FRAMES = 32
METRICS = {"first_frame_ms": 8.0, "frame_interval_ms": 8.0, "rss_bytes": 16 * 1024**2}
PATH_FIELDS = ("render_path", "backend", "adapter_class", "adapter_name")


def positive(value):
    return type(value) in (int, float) and math.isfinite(value) and value > 0


def render_path(sample):
    receipt = sample.get("path")
    if not isinstance(receipt, dict):
        return None
    expected = (sample["pid"], sample["binary_sha256"])
    if (receipt.get("pid"), receipt.get("binary_sha256")) != expected:
        return None
    path = tuple(receipt.get(field) for field in PATH_FIELDS)
    if not all(isinstance(value, str) and value.strip() for value in path):
        return None
    if receipt.get("ui_provider") != sample.get("expected_ui_provider"):
        return None
    if not isinstance(receipt.get("evidence"), str) or not receipt["evidence"].strip():
        return None
    if path[0] == "cpu-raster" and path[2:] == ("none", "none"):
        return path
    if path[0] == "gpu" and path[2] == "software":
        return path
    return None


def observation(sample, key):
    if key in ("frame_interval_ms", "rss_bytes"):
        intervals = sample.get("frame_intervals_ms")
        if not isinstance(intervals, list) or len(intervals) != FRAMES or not all(map(positive, intervals)):
            return None
        if key == "frame_interval_ms":
            return median(intervals)
    value = sample.get(key)
    return value if positive(value) else None


def judge(blocks, pairs):
    quiet = [block for block in blocks if block["quiet"]]
    usable = quiet[:pairs]
    noisy = len(quiet) < pairs or len(blocks) - len(quiet) > 0.3 * len(blocks)
    rows = {}
    for key, threshold in METRICS.items():
        row = rows[key] = {"status": "UNMEASURED", "threshold": threshold}
        if noisy:
            row["reason"] = "Insufficient quiet blocks or more than 30% discarded"
            continue
        samples = [block["samples"][arm] for block in usable for arm in ARMS]
        paths = {render_path(sample) for sample in samples}
        if None in paths or len(paths) != 1:
            row["reason"] = "Missing or mismatched software render path receipts"
            continue
        row["path"] = dict(zip(PATH_FIELDS, paths.pop()))
        values = [observation(sample, key) for sample in samples]
        if None in values:
            row["reason"] = "At least one probe observation is missing"
            continue
        reference = values[::4]
        control = [aa - a for aa, a in zip(values[2::4], reference)]
        q1, _, q3 = quantiles(control, n=4, method="inclusive")
        floor = max(abs(median(control)), q3 - q1)
        required = 5 if pairs == 5 else 9
        detected = sum(delta >= threshold - floor and delta > floor
                       for delta in (bad - b for bad, b in zip(values[3::4], values[1::4])))
        row.update(aa_floor=floor, defects_detected=detected, defect_trials=pairs)
        if floor >= min(threshold, median(reference)) or detected < required:
            row["reason"] = "INSENSITIVE on this host"
            continue
        deltas = [b - a for a, b in zip(reference, values[1::4])]
        row["paired_deltas"] = deltas
        if sum(delta >= threshold and delta > floor for delta in deltas) >= required:
            row["status"] = "FAIL"
        elif sum(delta < threshold for delta in deltas) >= required:
            row["status"] = "PASS"
        else:
            row["reason"] = "Paired results straddle the regression threshold"
    return rows


def calibration():
    start = time.perf_counter_ns()
    hashlib.pbkdf2_hmac("sha256", b"editor-ab", b"calibration", 100_000)
    return time.perf_counter_ns() - start


def linux_cpu():
    with open("/proc/stat", encoding="ascii") as source:
        fields = list(map(int, source.readline().split()[1:9]))
    return sum(fields), fields[7]


def quiet_block(before, after, cpu_before, cpu_after):
    if abs(after - before) > before * 0.05:
        return False
    if cpu_before is None:
        return True
    elapsed = cpu_after[0] - cpu_before[0]
    steal = cpu_after[1] - cpu_before[1]
    return elapsed > 0 and 0 <= steal < elapsed * 0.02


def host_quiet(receipt, host_class):
    if receipt.get("quiet") is not True:
        return False
    if host_class == "utm":
        readings = receipt.get("host_idle_percent")
        guest = receipt.get("guest_idle_percent")
        return (isinstance(readings, list) and len(readings) == 3
                and all(positive(value) and 80 <= value <= 100 for value in readings)
                and positive(guest) and 90 <= guest <= 100 and receipt.get("running_vms") == 1)
    if host_class == "proxmox":
        return receipt.get("exclusive_vm") is True or receipt.get("pinned_cores") is True
    return True


def digest(path):
    # hashlib.file_digest needs Python 3.11; hash in chunks for older interpreters.
    sha = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1 << 20), b""):
            sha.update(chunk)
    return sha.hexdigest()


def run_json(command, **kwargs):
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8",
                            errors="replace", timeout=60, check=True, **kwargs)
    value = json.loads(result.stdout)
    if not isinstance(value, dict):
        raise ValueError("expected a JSON object")
    return value


def quiet_receipt(args):
    """Run the host quiet helper; a failure becomes a non-quiet receipt, not an abort."""
    if not args.quiet_check:
        return {"quiet": True}
    try:
        return run_json([args.quiet_check])
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        return {"quiet": False, "error": str(error)}


def collect_sample(args, plugin, receipt, trace, arm):
    defect = arm == "defect"
    provider = "pulp" if arm in ("a", "aa") else "vellum"
    sample = {"pid": None, "binary_sha256": receipt, "expected_ui_provider": provider}
    try:
        env = dict(os.environ)
        if args.path_observer:
            env["PULP_TRACE_PATH"] = str(trace)
        probe = run_json([args.probe, str(plugin), "defect" if defect else "normal"], env=env)
        if probe.get("product") != "com.pulp.gain" or type(probe.get("pid")) is not int or probe["pid"] <= 0:
            raise ValueError("missing PulpGain probe identity")
        if probe.get("defect") is not defect:
            raise ValueError("wrong probe mode")
        probe.pop("path", None)
        sample.update(probe, binary_sha256=receipt, expected_ui_provider=provider)
        if args.path_observer and trace.is_file():
            sample["path"] = run_json([args.path_observer, str(trace), str(sample["pid"]),
                                       receipt, str(plugin)])
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sample["error"] = str(error)
        if isinstance(error, subprocess.CalledProcessError):
            sample["stderr"] = error.stderr
    return sample


def run(args):
    is_linux = platform.system() == "Linux"
    fingerprints = {plugin: digest(plugin) for plugin in (args.a, args.b)}
    if fingerprints[args.a] == fingerprints[args.b]:
        raise ValueError("A and B must be different PulpGain binaries")
    args.out.mkdir(parents=True, exist_ok=False)
    blocks = []
    for index in range(math.floor(args.pairs / 0.7)):
        host_before = quiet_receipt(args)
        cpu_before = linux_cpu() if is_linux else None
        before = calibration()
        order = ARMS[index % len(ARMS):] + ARMS[:index % len(ARMS)]
        samples = {}
        for arm in order:
            plugin = args.a if arm in ("a", "aa") else args.b
            samples[arm] = collect_sample(args, plugin, fingerprints[plugin],
                                          args.out / f"{index:02d}-{arm}.pftrace", arm)
        after = calibration()
        cpu_after = linux_cpu() if is_linux else None
        host_after = quiet_receipt(args)
        blocks.append({"order": order, "samples": samples, "calibration_ns": [before, after],
                       "host_quiet_receipts": [host_before, host_after],
                       "linux_cpu_counters": [cpu_before, cpu_after],
                       "quiet": (host_quiet(host_before, args.host_class)
                                 and host_quiet(host_after, args.host_class)
                                 and quiet_block(before, after, cpu_before, cpu_after))})
        if sum(block["quiet"] for block in blocks) == args.pairs:
            break
    if any(digest(plugin) != fingerprint for plugin, fingerprint in fingerprints.items()):
        raise ValueError("a plug-in binary changed during collection")
    rows = judge(blocks, args.pairs)
    result = {"host": socket.gethostname(), "platform": platform.platform(), "arch": platform.machine(),
              "host_class": args.host_class, "required_blocks": args.pairs, "blocks": blocks,
              "binaries": {str(path): sha for path, sha in fingerprints.items()}, "metrics": rows,
              "scope": "software-path editor smoke"}
    (args.out / "verdict.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    ledger = {key: row["reason"] for key, row in rows.items() if row["status"] == "UNMEASURED"}
    (args.out / "unmeasured.json").write_text(json.dumps(ledger, indent=2) + "\n", encoding="utf-8")
    for key, row in rows.items():
        print(f"{key} {row['status']}")
    if any(row["status"] == "FAIL" for row in rows.values()):
        return 1
    return 2 if ledger else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, help="pulp-editor-ab-nonmac-probe executable")
    parser.add_argument("--a", required=True, type=lambda path: Path(path).resolve())
    parser.add_argument("--b", required=True, type=lambda path: Path(path).resolve())
    parser.add_argument("--out", required=True, type=lambda path: Path(path).resolve())
    parser.add_argument("--pairs", type=int, choices=(5, 10), default=10)
    parser.add_argument("--path-observer", help="executable that verifies the per-process trace")
    parser.add_argument("--host-class", choices=("hosted", "utm", "proxmox"), required=True)
    parser.add_argument("--quiet-check", help="host quiet receipt executable for UTM or Proxmox")
    args = parser.parse_args()
    if platform.system() not in ("Windows", "Linux"):
        parser.error("the editor probe runs on Windows and Linux")
    if args.host_class != "hosted" and not args.quiet_check:
        parser.error("UTM and Proxmox require --quiet-check")
    try:
        return run(args)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(2, f"UNMEASURED: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
