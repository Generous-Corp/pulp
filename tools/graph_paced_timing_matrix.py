#!/usr/bin/env python3
"""Shared paced/deadline timing matrix for graph fixtures.

Runs the same fixed-origin paced-callback measurement over several named graph
fixtures and writes one versioned JSON receipt per run. Each fixture is an
existing Catch2 test executable with a hidden matrix-cell case (see
``test/harness/paced_timing_cell.hpp``); the G-12 activation fixture keeps its
own row format and is read through ``graph_performance_qualification``.

The C++ side only records raw per-callback steady-clock offsets. Everything a
verdict depends on (percentiles, deadline misses, thresholds, admission) is
computed here from those raw rows, and ``validate`` recomputes it again from
the retained raw files.

Two modes:

* ``short`` (``--dry-run``): a tiny callback count that exercises every cell
  and the receipt end to end. It can never claim timing qualification.
* ``qualification``: 100000 paced callbacks per cell on an admitted quiet
  host. The run is refused before any cell starts when the host's 1-minute
  load is above the admission threshold.

Every cell waits through the shared fixed-origin deadline driver
(``test/harness/paced_deadline_driver.hpp``). Its default ``deadline-spin``
backend waits in the kernel on an absolute deadline (``mach_wait_until`` on
macOS, ``clock_nanosleep`` with ``TIMER_ABSTIME`` on Linux) until a calibrated,
bounded guard before the target, then spins on the measurement clock to the
target; a late callback keeps its original target. Each raw row records the
kernel wake, the callback start and the spin CPU cost separately, and a
``PACED_WAKE`` line records the backend, guard, spin limit, calibration and
clock conversion. ``--wake sleep-until`` is the plain ``sleep_until`` A/B
baseline and never qualifies.

Each cell's callback thread requests real-time scheduling by default (a Mach
time-constraint policy on macOS, SCHED_FIFO on Linux) and reads the class it
actually obtained back from the kernel into a ``PACED_SCHED`` line. When the
request is refused the cell runs no callback and the run stops with a
``REFUSED`` receipt that names the refusing cell, in every mode. ``--scheduling
none`` measures default scheduling for comparison and can never qualify.

What a receipt can never prove: WCET, behaviour under a real audio device or
DAW callback thread, other hosts or platforms, or resource safety (timing runs
carry no allocation/lock probes; those are separate fixtures).
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import math
import os
import platform
import re
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Callable, Iterable

SCHEMA = "pulp.graph_paced_timing_matrix_receipt.v3"
CELL_HEADER = "pulp_paced_timing_cell_v2"
QUALIFICATION_CALLBACKS = 100000
SHORT_CALLBACKS = 32
SHORT_CALLBACK_RANGE = (8, 512)
DEFAULT_MAX_LOAD_PER_CPU = 0.25
REFUSED_EXIT = 3

TIMING_RULE = (
    "timing_qualified requires mode=qualification, 100000 callbacks in every registered "
    "fixture cell, admission pass before and after (1-minute load <= max_load_per_cpu x "
    "logical CPUs), Release without sanitizer, clean source equal to every cell's compiled "
    "source, no planted fault, and for every cell: zero deadline misses (callback end later "
    "than target + one block), zero oracle failures, nearest-rank p99 callback duration < 70% "
    "of the block period and nearest-rank p99 absolute wake < 0.1 sample; the run must request "
    "realtime scheduling and every registered fixture cell's callback thread must have obtained "
    "and read back a real-time class (time_constraint or fifo); the run must request the "
    "deadline-spin wake backend with no injected lateness, and no cell may record a spin "
    "overrun, a kernel wait failure or a kernel clock mapping wider than "
    "clock_mapping_skew_ns 20 us")

ADMISSION_RULE = ("admit when os.getloadavg()[0] <= max_load_per_cpu x os.cpu_count(); "
                  "qualification refuses to start otherwise and is disqualified when the "
                  "post-run sample also exceeds it; short mode only records the verdict")


SCHED_TRAILER = "PACED_SCHED"
SCHED_REQUESTS = ("realtime", "none", "realtime-invalid")
REALTIME_CLASSES = ("time_constraint", "fifo")
SCHED_STATUSES = ("obtained", "refused", "not_requested")
SCHED_INT_FIELDS = ("period_ns", "computation_ns", "constraint_ns", "preemptible", "priority")
SCHED_STR_FIELDS = ("requested", "obtained", "status", "reason")
SCHEDULING_RULE = (
    "each cell's callback thread applies the requested scheduling before its first callback and "
    "reads the class back from the kernel: realtime requests a Mach time-constraint policy "
    "(computation half the block period, constraint one block period) on macOS or SCHED_FIFO on "
    "Linux; a failed request or a read-back that is not the requested class refuses the cell, "
    "which runs no callback, and the run stops with status REFUSED in every mode; "
    "realtime-invalid is a malformed request the kernel must reject (negative control); none "
    "keeps default scheduling and never qualifies")


WAKE_TRAILER = "PACED_WAKE"
WAKE_BACKENDS = ("deadline-spin", "sleep-until")
QUALIFYING_WAKE = "deadline-spin"
WAKE_GUARD_SOURCES = ("calibrated", "fixed", "none")
WAKE_INT_FIELDS = ("guard_ns", "guard_bound_ns", "guard_clamped", "spin_limit_ns",
                   "calibration_samples", "calibration_p50_ns", "calibration_p99_ns",
                   "calibration_max_ns", "timebase_numer", "timebase_denom",
                   "cpu_clock_resolution_ns", "inject_late_us", "inject_late_every",
                   "wait_failures", "clock_mapping_skew_ns")
WAKE_STR_FIELDS = ("backend", "kernel_wait", "guard_source")
# Mirrors paced_deadline_driver.hpp.
MIN_GUARD_NS = 20_000
MAX_GUARD_NS = 2_000_000
GUARD_MARGIN_NS = 10_000
MAX_CALIBRATION_SAMPLES = 4096
MAX_CLOCK_MAPPING_SKEW_NS = 20_000
DEFAULT_CALIBRATION_SAMPLES = 64
LATE_ON_TIME, LATE_ENTERED, LATE_KERNEL_OVERSHOT = 0, 1, 2
WAKE_RULE = (
    "each cell's callback thread waits through the shared fixed-origin deadline driver: callback i "
    "targets origin + i x frames x 1e9 / rate ns in integers and a late callback keeps its "
    "original target; deadline-spin waits in the kernel on an absolute deadline (mach_wait_until "
    "on macOS, clock_nanosleep TIMER_ABSTIME on Linux) until guard_ns before the target, then "
    "spins on the measurement clock to the target, falling back to a kernel wait when the spin "
    "outlives spin_limit_ns (a spin overrun); kernel wait retries after the first return share the "
    "spin limit and the spin CPU cost; the kernel deadline mapping brackets one native clock read "
    "between two measurement clock reads and records the bracket width as clock_mapping_skew_ns; "
    "a calibrated guard is the nearest-rank p99 "
    "overshoot of calibration_samples 200 us kernel waits plus 10 us, clamped to [20 us, "
    "clamp(period / 4, 20 us, 2 ms)]; each row records the kernel wake, the callback start and "
    "the thread CPU time spent spinning; sleep-until is the plain sleep_until A/B baseline and "
    "never qualifies; injected lateness sleeps before every Nth wait and never qualifies")


def guard_bound_ns(period_ns: int) -> int:
    return min(max(period_ns // 4, MIN_GUARD_NS), MAX_GUARD_NS)


class MatrixError(ValueError):
    """A matrix run or receipt is malformed or cannot prove what it claims."""


def _require(condition: bool, message: str) -> None:
    if not condition:
        raise MatrixError(message)


@dataclasses.dataclass(frozen=True)
class Fixture:
    name: str
    executable: str | None  # relative to the build dir; None for the in-process reference
    test_case: str | None
    source: str
    variants: tuple[str, ...]
    rates: tuple[int, ...]
    frames: tuple[int, ...]
    row_format: str  # "cell" | "g12" | "reference"
    qualifying: bool = True
    planted_supported: bool = True


FIXTURES: dict[str, Fixture] = {f.name: f for f in (
    Fixture("g5-graph-event", "test/pulp-test-group-trigger-graph",
            "G5 graph event paced matrix cell", "test/fixtures/g5_graph_event_rt_cases.inc",
            ("direct", "routed"), (48000,), (64, 128, 256, 4096), "cell"),
    Fixture("g7-edge-probe", "test/pulp-test-signal-graph-executor-parity",
            "G7 edge probe paced matrix cell", "test/test_signal_graph_executor_parity.cpp",
            ("attached", "detached"), (48000,), (32, 64, 128, 256), "cell"),
    Fixture("g6-voice-bank", "test/pulp-test-voice-bank-binding",
            "G6 voice bank paced matrix cell", "test/test_voice_bank_binding.cpp",
            ("eight-slot",), (48000,), (32, 64, 128, 256), "cell"),
    Fixture("g10-routed-spectral", "test/pulp-test-routed-spectral-ports",
            "G10 routed spectral paced matrix cell", "test/test_routed_spectral_ports.cpp",
            ("identity-mask",), (48000,), (64, 128, 256, 4096), "cell"),
    # Empty callback: the A/B baseline for the wake backends. Never qualifies.
    Fixture("noop-wake", "test/pulp-test-group-trigger-graph", "Paced no-op wake cell",
            "test/test_paced_deadline_driver.cpp", ("noop",), (44100, 48000, 96000),
            (32, 64, 128, 256), "cell", qualifying=False),
    Fixture("g12-activation", "test/pulp-test-group-trigger-graph",
            "G12 paced activation receipt cell", "test/fixtures/g5_graph_event_rt_cases.inc",
            ("direct", "routed"), (44100, 48000, 96000), (32, 64, 128, 256), "g12",
            planted_supported=False),
    # In-process control used by the self-test: proves the miss counter and the
    # receipt path without a C++ build. Never admissible for qualification.
    Fixture("python-reference", None, None, "tools/graph_paced_timing_matrix.py",
            ("reference",), (48000,), (4096,), "reference", qualifying=False),
)}
QUALIFYING_FIXTURES = tuple(name for name, f in FIXTURES.items() if f.qualifying)


# --------------------------------------------------------------------------- utils

def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def receipt_digest(receipt: dict[str, Any]) -> str:
    unsigned = {k: v for k, v in receipt.items() if k != "receipt_sha256"}
    return hashlib.sha256((json.dumps(unsigned, indent=2, sort_keys=True) + "\n").encode()).hexdigest()


def nearest_rank(values: list[int], fraction: float) -> int:
    _require(bool(values), "empty sample set")
    ordered = sorted(values)
    return ordered[max(1, math.ceil(len(ordered) * fraction)) - 1]


def _run_text(command: list[str]) -> str:
    try:
        return subprocess.run(command, check=True, capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=10).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ""


def host_identity_class() -> dict[str, Any]:
    """Hardware/OS class only. Deliberately excludes hostname and user identity."""
    system = platform.system()
    identity: dict[str, Any] = {
        "os": system, "os_release": platform.release(), "machine": platform.machine(),
        "logical_cpus": os.cpu_count() or 0, "cpu_model": "", "hardware_model": "",
        "memory_gib": 0,
    }
    if system == "Darwin":
        identity["cpu_model"] = _run_text(["sysctl", "-n", "machdep.cpu.brand_string"])
        identity["hardware_model"] = _run_text(["sysctl", "-n", "hw.model"])
        memory = _run_text(["sysctl", "-n", "hw.memsize"])
        identity["memory_gib"] = round(int(memory) / 2**30) if memory.isdigit() else 0
    elif system == "Linux":
        try:
            for line in Path("/proc/cpuinfo").read_text(encoding="utf-8", errors="replace").splitlines():
                if line.startswith("model name"):
                    identity["cpu_model"] = line.split(":", 1)[1].strip()
                    break
            for line in Path("/proc/meminfo").read_text(encoding="utf-8", errors="replace").splitlines():
                if line.startswith("MemTotal:"):
                    identity["memory_gib"] = round(int(line.split()[1]) / 2**20)
                    break
        except OSError:
            pass
    return identity


def read_load() -> tuple[list[float], int]:
    try:
        # Keep full precision: admission compares this exact value with the
        # limit, so rounding could admit a load just above the threshold.
        load = [float(value) for value in os.getloadavg()]
    except (AttributeError, OSError):
        load = []
    return load, os.cpu_count() or 0


def admission_verdict(load: list[float], ncpu: int, max_load_per_cpu: float) -> dict[str, Any]:
    if not load or ncpu <= 0 or not all(math.isfinite(v) for v in load):
        return {"load": load, "verdict": "unknown", "admitted": False, "reason": "load_unknown"}
    limit = max_load_per_cpu * ncpu
    admitted = load[0] <= limit
    return {"load": load, "verdict": "admit" if admitted else "refuse", "admitted": admitted,
            "reason": "" if admitted else f"load1 {load[0]} > {limit:g} ({max_load_per_cpu:g} x {ncpu} cpus)"}


# --------------------------------------------------------------------------- parsing

_TOKEN = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=(\S+)")
CELL_META_INT = ("rate", "frames", "callbacks", "planted_sleep_us", "planted_every", "build_dirty")
CELL_META_STR = ("fixture", "variant", "compiled_source", "build_type")


def parse_cell_output(stdout: str) -> dict[str, Any]:
    """Parse the shared ``pulp_paced_timing_cell_v2`` format into meta + raw rows.

    A row is (target, start, end, ok, wake, spin_cpu, late, overrun), all
    offsets from the fixed origin in nanoseconds.
    """
    lines = stdout.splitlines()
    _require(lines.count(CELL_HEADER) == 1, "cell header missing or duplicated")
    meta: dict[str, Any] | None = None
    rows: list[tuple[int, ...]] = []
    end: dict[str, int] | None = None
    for line in lines:
        if line.startswith("PACED_CELL "):
            _require(meta is None, "duplicate PACED_CELL line")
            fields = dict(_TOKEN.findall(line))
            _require(all(k in fields for k in CELL_META_INT + CELL_META_STR), "PACED_CELL fields missing")
            meta = {k: fields.pop(k) for k in CELL_META_STR}
            try:
                meta.update({k: int(fields.pop(k)) for k in CELL_META_INT})
            except ValueError as exc:
                raise MatrixError("malformed PACED_CELL integer") from exc
            meta["extras"] = fields
        elif line.startswith("P "):
            parts = line.split()
            _require(len(parts) == 10, "malformed callback row")
            try:
                index, target, start, finish, ok, wake, spin_cpu, late, overrun = (
                    int(p) for p in parts[1:])
            except ValueError as exc:
                raise MatrixError("malformed callback row integer") from exc
            _require(index == len(rows) and ok in (0, 1), "callback row index/ok mismatch")
            rows.append((target, start, finish, ok, wake, spin_cpu, late, overrun))
        elif line.startswith("PACED_END "):
            _require(end is None, "duplicate PACED_END line")
            try:
                end = {k: int(v) for k, v in _TOKEN.findall(line)}
            except ValueError as exc:
                raise MatrixError("malformed PACED_END") from exc
    _require(meta is not None and end is not None, "cell metadata or terminator missing")
    _require(end.get("rows") == len(rows) == meta["callbacks"], "callback row count mismatch")
    _require(end.get("oracle_failures") == sum(1 for r in rows if r[3] == 0),
             "oracle failure count disagrees with rows")
    for i, row in enumerate(rows):
        _require(row[0] == i * meta["frames"] * 1_000_000_000 // meta["rate"],
                 "callback schedule drifted from fixed origin")
    return {"meta": meta, "rows": rows}


def format_wake_line(backend: str, kernel_wait: str, guard_source: str, **fields: int) -> str:
    """The ``PACED_WAKE`` line in the format the C++ harness prints."""
    values = {k: 0 for k in WAKE_INT_FIELDS}
    values.update(timebase_numer=1, timebase_denom=1, inject_late_every=1)
    values.update(fields)
    _require(set(values) == set(WAKE_INT_FIELDS), "unknown wake field")
    return (f"{WAKE_TRAILER} backend={backend} kernel_wait={kernel_wait} guard_source={guard_source} "
            + " ".join(f"{k}={values[k]}" for k in WAKE_INT_FIELDS))


def parse_wake_line(stdout: str) -> dict[str, Any]:
    """The wake settings the callback thread printed, checked for internal consistency."""
    lines = [line for line in stdout.splitlines() if line.startswith(WAKE_TRAILER + " ")]
    _require(len(lines) == 1, "raw output must carry exactly one wake line")
    fields = dict(_TOKEN.findall(lines[0]))
    _require(set(fields) == set(WAKE_INT_FIELDS + WAKE_STR_FIELDS), "malformed wake line")
    try:
        wake: dict[str, Any] = {k: int(fields[k]) for k in WAKE_INT_FIELDS}
    except ValueError as exc:
        raise MatrixError("malformed wake integer") from exc
    wake.update({k: fields[k] for k in WAKE_STR_FIELDS})
    _require(wake["backend"] in WAKE_BACKENDS and wake["guard_source"] in WAKE_GUARD_SOURCES,
             "unknown wake backend or guard source")
    _require(wake["inject_late_every"] >= 1 and wake["inject_late_us"] >= 0 and
             wake["wait_failures"] >= 0 and wake["guard_clamped"] in (0, 1) and
             wake["clock_mapping_skew_ns"] >= 0 and
             wake["timebase_numer"] > 0 and wake["timebase_denom"] > 0,
             "wake settings out of range")
    if wake["guard_source"] == "none":
        # The sleep-until baseline, or a cell refused before its driver started.
        # A refused cell never started its driver and reports "none".
        expected_wait = ("sleep_until", "none") if wake["backend"] == "sleep-until" else ("none",)
        _require(wake["kernel_wait"] in expected_wait and wake["guard_ns"] == 0 and
                 wake["spin_limit_ns"] == 0 and wake["calibration_samples"] == 0,
                 "wake line without a guard disagrees with its backend")
        return wake
    _require(wake["backend"] == "deadline-spin" and wake["kernel_wait"] not in ("none", ""),
             "a guarded wake must use the deadline-spin backend")
    _require(wake["guard_ns"] >= 0 and wake["spin_limit_ns"] > 0, "wake guard or spin limit out of range")
    if wake["guard_source"] == "fixed":
        _require(wake["calibration_samples"] == 0 and wake["guard_clamped"] == 0,
                 "a fixed guard carries no calibration")
    else:
        samples = wake["calibration_samples"]
        _require(0 <= samples <= MAX_CALIBRATION_SAMPLES, "calibration sample count out of range")
        wanted = (wake["calibration_p99_ns"] + GUARD_MARGIN_NS) if samples else wake["guard_bound_ns"]
        _require(wake["guard_ns"] == min(max(wanted, MIN_GUARD_NS), wake["guard_bound_ns"]) and
                 wake["guard_clamped"] == int(wanted > wake["guard_bound_ns"]),
                 "calibrated guard disagrees with its calibration")
        _require(not samples or 0 <= wake["calibration_p50_ns"] <= wake["calibration_p99_ns"] <=
                 wake["calibration_max_ns"], "calibration percentiles out of order")
    return wake


def check_wake_rows(rows: list[tuple[int, ...]], wake: dict[str, Any], rate: int, frames: int) -> None:
    """Every row's wake fields agree with the wake settings and with each other."""
    period = frames * 1_000_000_000 // rate
    if rows:
        # Only a driver that ran prints a bound; it is fixed by the period.
        _require(wake["guard_bound_ns"] == guard_bound_ns(period), "wake guard bound disagrees with the period")
        _require(wake["kernel_wait"] != "none", "rows recorded without a wake driver")
    for target, start, _end, _ok, kernel_wake, spin_cpu, late, overrun in rows:
        _require(late in (LATE_ON_TIME, LATE_ENTERED, LATE_KERNEL_OVERSHOT) and overrun in (0, 1) and
                 spin_cpu >= 0 and kernel_wake <= start, "callback wake fields inconsistent")
        if late == LATE_ON_TIME:
            _require(kernel_wake <= target, "on-time wake after its target")
        elif late == LATE_KERNEL_OVERSHOT:
            _require(kernel_wake > target, "kernel overshoot recorded before its target")
        else:
            _require(kernel_wake >= target and kernel_wake == start, "late entry recorded before its target")
        if wake["backend"] == "sleep-until":
            _require(spin_cpu == 0 and overrun == 0 and kernel_wake == start,
                     "sleep-until rows cannot carry a spin")


def format_sched_line(requested: str, obtained: str, status: str, reason: str = "none", *,
                      period_ns: int = 0, computation_ns: int = 0, constraint_ns: int = 0,
                      preemptible: int = -1, priority: int = -1) -> str:
    """The ``PACED_SCHED`` line in the format the C++ harness prints."""
    return (f"{SCHED_TRAILER} requested={requested} obtained={obtained} status={status} "
            f"reason={reason} period_ns={period_ns} computation_ns={computation_ns} "
            f"constraint_ns={constraint_ns} preemptible={preemptible} priority={priority}")


def parse_sched_line(stdout: str) -> dict[str, Any]:
    """The scheduling receipt the callback thread printed, checked for internal consistency."""
    lines = [line for line in stdout.splitlines() if line.startswith(SCHED_TRAILER + " ")]
    _require(len(lines) == 1, "raw output must carry exactly one scheduling line")
    fields = dict(_TOKEN.findall(lines[0]))
    _require(set(fields) == set(SCHED_INT_FIELDS + SCHED_STR_FIELDS), "malformed scheduling line")
    try:
        sched: dict[str, Any] = {k: int(fields[k]) for k in SCHED_INT_FIELDS}
    except ValueError as exc:
        raise MatrixError("malformed scheduling integer") from exc
    sched.update({k: fields[k] for k in SCHED_STR_FIELDS})
    _require(sched["requested"] in SCHED_REQUESTS and sched["status"] in SCHED_STATUSES,
             "unknown scheduling request or status")
    if sched["status"] == "not_requested":
        _require(sched["requested"] == "none" and sched["reason"] == "none",
                 "scheduling not_requested disagrees with its request")
    elif sched["status"] == "obtained":
        _require(sched["requested"] != "none" and sched["obtained"] in REALTIME_CLASSES and
                 sched["reason"] == "none", "scheduling obtained without a real-time class")
    else:
        _require(sched["requested"] != "none" and sched["reason"] != "none",
                 "scheduling refusal without a request or reason")
    return sched


def parse_g12_output(stdout: str) -> dict[str, Any]:
    """Read the G-12 activation fixture through its own typed validator."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import graph_performance_qualification as gpq  # noqa: PLC0415  (lazy: avoids import cycle)
    oracle_ok = True
    try:
        # The build stamp is recorded and disqualified separately (stale_binary);
        # neutralise it here so a dirty or non-Release stamp is never reported
        # as an audio/transition oracle failure.
        stamp = re.compile(r"^(G12_CELL .*?)\bbuild_type=\S+(.*?)\bbuild_dirty=\S+", re.M)
        cell = gpq.parse_activation_output(stamp.sub(r"\1build_type=Release\2build_dirty=0", stdout))
        callbacks = cell["callbacks"]
        meta_in = dict(_TOKEN.findall(next(line for line in stdout.splitlines()
                                           if line.startswith("G12_CELL "))))
    except gpq.ReceiptError:
        # The audio/transition oracle failed; still read the raw timing rows so
        # the failure is reported against the same cell instead of dropped.
        oracle_ok = False
        meta_in, callbacks = None, []
        for line in stdout.splitlines():
            if line.startswith("G12_CELL "):
                meta_in = dict(_TOKEN.findall(line))
            elif line.startswith("G12_ROW "):
                callbacks.append({k: int(v) for k, v in _TOKEN.findall(line) if k != "bits"})
        _require(meta_in is not None and callbacks, "G12 cell metadata or rows missing")
    _require(len(callbacks) > 0, "G12 cell has no callback rows")
    origin = int(callbacks[0]["target_ns"])
    rate, frames = int(meta_in["rate"]), int(meta_in["frames"])
    wakes = []
    for line in stdout.splitlines():
        if line.startswith("G12_WAKE "):
            fields = dict(_TOKEN.findall(line))
            _require(set(fields) == {"index", "wake_ns", "spin_cpu_ns", "late", "overrun"},
                     "malformed G12 wake row")
            try:
                wakes.append({k: int(v) for k, v in fields.items()})
            except ValueError as exc:
                raise MatrixError("malformed G12 wake row integer") from exc
    _require(len(wakes) == len(callbacks) and
             all(w["index"] == i for i, w in enumerate(wakes)), "G12 wake rows missing or out of order")
    rows = []
    for i, row in enumerate(callbacks):
        target = int(row["target_ns"]) - origin
        _require(target == i * frames * 1_000_000_000 // rate,
                 "G12 callback schedule drifted from fixed origin")
        wake = wakes[i]
        rows.append((target, int(row["start_ns"]) - origin, int(row["end_ns"]) - origin,
                     1 if oracle_ok else 0, wake["wake_ns"] - origin, wake["spin_cpu_ns"],
                     wake["late"], wake["overrun"]))
    meta = {"fixture": "g12-activation", "variant": str(meta_in["backend"]), "rate": rate,
            "frames": frames, "callbacks": int(meta_in["callbacks"]), "planted_sleep_us": 0,
            "planted_every": 1, "build_dirty": int(meta_in["build_dirty"]),
            "compiled_source": str(meta_in["compiled_source"]),
            "build_type": str(meta_in["build_type"]), "extras": {"first_new": str(meta_in["first_new"])}}
    _require(len(rows) == meta["callbacks"], "G12 callback row count mismatch")
    return {"meta": meta, "rows": rows}


PROCESS_TRAILER = "PACED_PROCESS"
SOURCE_TRAILER = "PACED_SOURCE"
BUILD_TRAILER = "PACED_BUILD"
ADMISSION_TRAILER = "PACED_ADMISSION"
CATCH_PASS_MARKER = "All tests passed"


def _provenance_token(value: str) -> str:
    """Encode an optional CMake value as one token in a raw-output trailer."""
    return value if value else "none"


def _provenance_value(value: str) -> str:
    return "" if value == "none" else value


def parse_provenance_trailers(stdout: str) -> dict[str, Any]:
    """Read the runner-owned source and build profile bound to the raw output."""
    source_lines = [line for line in stdout.splitlines() if line.startswith(SOURCE_TRAILER + " ")]
    build_lines = [line for line in stdout.splitlines() if line.startswith(BUILD_TRAILER + " ")]
    _require(len(source_lines) == 1 and len(build_lines) == 1,
             "raw output must carry exactly one source and build trailer")
    source = dict(_TOKEN.findall(source_lines[0]))
    build = dict(_TOKEN.findall(build_lines[0]))
    _require(set(source) == {"sha", "dirty", "tracked_changes", "untracked_count", "untracked_digest"} and
             re.fullmatch(r"(?:[0-9a-f]{64}|[0-9a-f]{40})", source["sha"]) is not None and
             re.fullmatch(r"[0-9a-f]{64}", source["untracked_digest"]) is not None and
             source["tracked_changes"].isdigit() and source["untracked_count"].isdigit(),
             "malformed source trailer")
    _require(source["dirty"] in ("0", "1"), "malformed source dirty flag")
    _require(set(build) == {"cmake_build_type", "pulp_sanitizer"}, "malformed build trailer")
    return {"source_sha": source["sha"], "source_dirty": source["dirty"] == "1",
            "source_tracked_changes": int(source["tracked_changes"]),
            "source_untracked_count": int(source["untracked_count"]),
            "source_untracked_digest": source["untracked_digest"],
            "cmake_build_type": _provenance_value(build["cmake_build_type"]),
            "pulp_sanitizer": _provenance_value(build["pulp_sanitizer"])}


def parse_admission_trailer(stdout: str) -> dict[str, Any]:
    """The pre-run admission inputs the runner bound into every raw cell."""
    lines = [line for line in stdout.splitlines() if line.startswith(ADMISSION_TRAILER + " ")]
    _require(len(lines) == 1, "raw output must carry exactly one admission trailer")
    fields = dict(_TOKEN.findall(lines[0]))
    _require(set(fields) == {"load1", "logical_cpus", "max_load_per_cpu"}, "malformed admission trailer")
    try:
        return {"load1": None if fields["load1"] == "none" else float(fields["load1"]),
                "logical_cpus": int(fields["logical_cpus"]),
                "max_load_per_cpu": float(fields["max_load_per_cpu"])}
    except ValueError as exc:
        raise MatrixError("malformed admission trailer") from exc


def parse_process_trailer(stdout: str) -> int:
    """Return the runner-recorded exit status appended after the fixture's output."""
    lines = [line for line in stdout.splitlines() if line.startswith(PROCESS_TRAILER + " ")]
    _require(len(lines) == 1, "raw output must carry exactly one process trailer")
    fields = dict(_TOKEN.findall(lines[0]))
    _require(set(fields) == {"returncode"} and re.fullmatch(r"-?[0-9]+", fields["returncode"]) is not None,
             "malformed process trailer")
    return int(fields["returncode"])


def raw_cell_view(fixture: Fixture, stdout: str) -> dict[str, Any]:
    """Every cell field the receipt records that the retained raw output determines."""
    parsed = parse_raw(fixture, stdout)
    meta = parsed["meta"]
    returncode = parse_process_trailer(stdout)
    provenance = parse_provenance_trailers(stdout)
    if fixture.row_format != "reference":
        # Catch2's own summary must agree with the recorded exit status.
        _require((CATCH_PASS_MARKER in stdout) == (returncode == 0),
                 "raw process trailer disagrees with the Catch2 summary")
    view = {key: meta[key] for key in ("fixture", "variant", "rate", "frames", "callbacks",
                                        "compiled_source", "build_type", "build_dirty", "extras")}
    view.update(returncode=returncode, planted_sleep_us=meta["planted_sleep_us"],
                planted_every=meta["planted_every"],
                metrics=compute_metrics(parsed["rows"], meta["rate"], meta["frames"]))
    view.update(provenance)
    view["admission"] = parse_admission_trailer(stdout)
    view["scheduling"] = parse_sched_line(stdout)
    view["wake"] = parse_wake_line(stdout)
    check_wake_rows(parsed["rows"], view["wake"], meta["rate"], meta["frames"])
    return view


RAW_BOUND_CELL_FIELDS = ("fixture", "variant", "rate", "frames", "callbacks", "compiled_source",
                         "build_type", "build_dirty", "extras", "returncode", "metrics", "scheduling",
                         "wake")


def compute_metrics(rows: list[tuple[int, ...]], rate: int, frames: int) -> dict[str, Any]:
    _require(bool(rows), "cell has no callbacks")
    block_ns = frames * 1_000_000_000
    durations, wakes, misses, failures = [], [], 0, 0
    kernel_wakes, spin_walls, spin_cpus = [], [], []
    late_counts = {LATE_ON_TIME: 0, LATE_ENTERED: 0, LATE_KERNEL_OVERSHOT: 0}
    overruns = 0
    previous_end = None
    for target, start, end, ok, kernel_wake, spin_cpu, late, overrun in rows:
        kernel_wakes.append(kernel_wake - target)
        spin_walls.append(start - kernel_wake)
        spin_cpus.append(spin_cpu)
        late_counts[late] = late_counts.get(late, 0) + 1
        overruns += overrun
        _require(target <= start <= end, "callback timestamps inconsistent")
        _require(previous_end is None or previous_end <= start, "callbacks overlap")
        previous_end = end
        durations.append(end - start)
        wakes.append(abs(start - target))
        # Same rule as the G-12 lane: the block missed when it finished later
        # than one block period after its target.
        misses += (end - target) * rate > block_ns
        failures += ok == 0
    metrics = {
        "period_ns": block_ns // rate,
        "duration_ns": {"p50": nearest_rank(durations, .5), "p99": nearest_rank(durations, .99),
                        "max": max(durations)},
        "wake_ns": {"p50": nearest_rank(wakes, .5), "p99": nearest_rank(wakes, .99), "max": max(wakes)},
        "deadline_misses": misses,
        "oracle_failures": failures,
        # Kernel wake relative to the target (negative: woke before it, as the
        # guard intends), the spin from kernel wake to callback start, and the
        # thread CPU the spin consumed. Diagnostics only; the bar is wake_ns.
        "kernel_wake_ns": {"min": min(kernel_wakes), "p50": nearest_rank(kernel_wakes, .5),
                           "p99": nearest_rank(kernel_wakes, .99), "max": max(kernel_wakes)},
        "spin_wall_ns": {"p50": nearest_rank(spin_walls, .5), "p99": nearest_rank(spin_walls, .99),
                         "max": max(spin_walls)},
        "spin_cpu_ns": {"p50": nearest_rank(spin_cpus, .5), "p99": nearest_rank(spin_cpus, .99),
                        "max": max(spin_cpus), "total": sum(spin_cpus)},
        "late_entries": late_counts[LATE_ENTERED],
        "kernel_overshoots": late_counts[LATE_KERNEL_OVERSHOT],
        "spin_overruns": overruns,
    }
    metrics["thresholds_met"] = bool(
        metrics["duration_ns"]["p99"] * rate * 10 < 7 * block_ns and
        metrics["wake_ns"]["p99"] * rate * 10 < 1_000_000_000 and
        misses == 0 and failures == 0)
    return metrics


def parse_raw(fixture: Fixture, stdout: str) -> dict[str, Any]:
    if fixture.row_format == "g12":
        return parse_g12_output(stdout)
    return parse_cell_output(stdout)


# --------------------------------------------------------------------------- running

def reference_cell_output(variant: str, rate: int, frames: int, callbacks: int,
                          planted_sleep_us: int, planted_every: int) -> str:
    """In-process fixed-origin loop emitting the shared cell format."""
    rows = []
    origin = time.monotonic_ns() + 10_000_000
    accumulator = 0.0
    for i in range(callbacks):
        target = i * frames * 1_000_000_000 // rate
        entry = time.monotonic_ns()
        delay = origin + target - entry
        if delay > 0:
            time.sleep(delay / 1e9)
        start = time.monotonic_ns()
        # A plain sleep: the start is the wake and nothing spins.
        if delay <= 0:
            late, start = LATE_ENTERED, entry
        else:
            late = LATE_KERNEL_OVERSHOT if start > origin + target else LATE_ON_TIME
        for j in range(64):  # token workload
            accumulator += j * 0.5
        if planted_sleep_us and i % planted_every == 0:
            time.sleep(planted_sleep_us / 1e6)
        end = time.monotonic_ns()
        rows.append((target, start - origin, end - origin, 1 if math.isfinite(accumulator) else 0,
                     start - origin, 0, late, 0))
    out = [CELL_HEADER,
           f"PACED_CELL fixture=python-reference variant={variant} rate={rate} frames={frames} "
           f"callbacks={callbacks} planted_sleep_us={planted_sleep_us} planted_every={planted_every} "
           f"compiled_source=none build_type=python build_dirty=0",
           # The in-process reference never requests scheduling.
           format_sched_line("none", "unknown", "not_requested"),
           format_wake_line("sleep-until", "sleep_until", "none",
                            guard_bound_ns=guard_bound_ns(frames * 1_000_000_000 // rate))]
    out += [f"P {i} " + " ".join(str(v) for v in row) for i, row in enumerate(rows)]
    out.append(f"PACED_END rows={len(rows)} oracle_failures={sum(1 for r in rows if r[3] == 0)}")
    return "\n".join(out) + "\n"


def expected_cell_seconds(rate: int, frames: int, callbacks: int) -> float:
    return callbacks * frames / rate


def cell_timeout(rate: int, frames: int, callbacks: int, planted_sleep_us: int,
                 planted_every: int) -> float:
    """Wall-clock budget for one cell: its paced schedule plus generous slack."""
    planted = math.ceil(callbacks / planted_every) * planted_sleep_us / 1e6
    return 1.5 * (expected_cell_seconds(rate, frames, callbacks) + planted) + 120.0


DEFAULT_WAKE_REQUEST = {"backend": QUALIFYING_WAKE, "guard_ns": None, "spin_limit_ns": None,
                        "calibration_samples": DEFAULT_CALIBRATION_SAMPLES, "inject_late_us": 0,
                        "inject_late_every": 1}


def _wake_request(wake: dict[str, Any] | None) -> dict[str, Any]:
    request = dict(DEFAULT_WAKE_REQUEST)
    request.update(wake or {})
    _require(set(request) == set(DEFAULT_WAKE_REQUEST), "unknown wake request field")
    _require(request["backend"] in WAKE_BACKENDS, "unknown wake backend")
    for key in ("guard_ns", "spin_limit_ns"):
        _require(request[key] is None or (type(request[key]) is int and request[key] >= 0),
                 f"invalid wake {key}")
    _require(request["spin_limit_ns"] != 0, "a zero spin limit is not a request; omit it to derive one")
    _require(type(request["calibration_samples"]) is int and
             0 <= request["calibration_samples"] <= MAX_CALIBRATION_SAMPLES and
             type(request["inject_late_us"]) is int and request["inject_late_us"] >= 0 and
             type(request["inject_late_every"]) is int and request["inject_late_every"] >= 1,
             "wake request out of range")
    return request


def _cell_env(fixture: Fixture, variant: str, rate: int, frames: int, callbacks: int,
              planted_sleep_us: int, planted_every: int, scheduling: str = "realtime",
              wake: dict[str, Any] | None = None) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PULP_PACED_", "G12_"))}
    env["PULP_PACED_SCHED"] = scheduling
    request = _wake_request(wake)
    env["PULP_PACED_WAKE"] = request["backend"]
    env["PULP_PACED_WAKE_CALIBRATION"] = str(request["calibration_samples"])
    if request["guard_ns"] is not None:
        env["PULP_PACED_WAKE_GUARD_NS"] = str(request["guard_ns"])
    if request["spin_limit_ns"] is not None:
        env["PULP_PACED_WAKE_SPIN_LIMIT_NS"] = str(request["spin_limit_ns"])
    if request["inject_late_us"]:
        env["PULP_PACED_INJECT_LATE_US"] = str(request["inject_late_us"])
        env["PULP_PACED_INJECT_LATE_EVERY"] = str(request["inject_late_every"])
    if fixture.row_format == "g12":
        env.update(G12_ACTIVATION_RATE=str(rate), G12_ACTIVATION_FRAMES=str(frames),
                   G12_ACTIVATION_CALLBACKS=str(callbacks), G12_ACTIVATION_BACKEND=variant)
    else:
        env.update(PULP_PACED_VARIANT=variant, PULP_PACED_RATE=str(rate),
                   PULP_PACED_FRAMES=str(frames), PULP_PACED_CALLBACKS=str(callbacks),
                   PULP_PACED_PLANTED_SLEEP_US=str(planted_sleep_us),
                   PULP_PACED_PLANTED_EVERY=str(planted_every))
    return env


def matrix_cells(fixtures: Iterable[str], frames_filter: set[int] | None) -> list[tuple[Fixture, str, int, int]]:
    cells = []
    for name in fixtures:
        fixture = FIXTURES[name]
        for variant in fixture.variants:
            for rate in fixture.rates:
                for frames in fixture.frames:
                    if frames_filter is None or frames in frames_filter:
                        cells.append((fixture, variant, rate, frames))
    return cells


UNTRACKED_PATHS_RECORDED = 100


def _source_state(root: Path, excluded: Iterable[Path] = ()) -> dict[str, Any]:
    """HEAD plus every tracked change and every untracked, non-ignored file.

    ``git diff HEAD`` alone misses untracked files, yet an untracked source or
    build input can be compiled into the measured binary. Ignored files do not
    count. ``excluded`` names directories the run itself owns (the build
    directory and the receipt output directory); they are left out even when
    a checkout does not ignore them, because the binaries are bound by digest
    and the outputs are written by this run.
    """
    root = root.resolve()
    sha = _run_text(["git", "-C", str(root), "rev-parse", "HEAD"])
    owned = []
    for directory in excluded:
        try:
            owned.append(directory.resolve().relative_to(root).as_posix().rstrip("/") + "/")
        except ValueError:
            continue
    tracked, untracked, ok = 0, [], False
    if sha:
        try:
            status = subprocess.run(
                ["git", "-C", str(root), "status", "--porcelain=v1", "-z", "--untracked-files=all",
                 "--ignore-submodules=none"],
                check=True, capture_output=True, timeout=120).stdout.decode("utf-8", "replace")
            ok = True
        except (OSError, subprocess.SubprocessError):
            status = ""
        entries = iter(status.split("\0"))
        for entry in entries:
            if not entry:
                continue
            code, path = entry[:2], entry[3:]
            if code[0] in "RC":
                next(entries, None)  # rename/copy source path follows
            if code == "??":
                if not any(path == o.rstrip("/") or path.startswith(o) for o in owned):
                    untracked.append(path)
            else:
                tracked += 1
    untracked.sort()
    digest = hashlib.sha256("\0".join(untracked).encode()).hexdigest()
    return {"sha": sha, "dirty": (not ok) or tracked > 0 or bool(untracked),
            "tracked_changes": tracked, "untracked_count": len(untracked),
            "untracked_digest": digest, "untracked_paths": untracked[:UNTRACKED_PATHS_RECORDED]}


def _build_profile(build: Path) -> dict[str, str]:
    profile = {"CMAKE_BUILD_TYPE": "", "PULP_SANITIZER": ""}
    cache = build / "CMakeCache.txt"
    if cache.is_file():
        for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
            key, sep, value = line.partition("=")
            name = key.split(":", 1)[0]
            if sep and name in profile:
                profile[name] = value
    return profile


def disqualifiers_for(receipt: dict[str, Any]) -> list[str]:
    reasons = []
    if receipt["mode"] != "qualification":
        reasons.append("short_mode")
    if receipt["requested"]["callbacks"] != QUALIFICATION_CALLBACKS:
        reasons.append("callback_count_below_qualification")
    if sorted(receipt["requested"]["fixtures"]) != sorted(QUALIFYING_FIXTURES):
        reasons.append("fixture_set_incomplete_or_includes_reference")
    if receipt["requested"]["frames_filter"] is not None:
        reasons.append("frames_filtered")
    if receipt["planted"]["sleep_us"]:
        reasons.append("planted_fault")
    admission = receipt["admission"]
    if admission["max_load_per_cpu"] > DEFAULT_MAX_LOAD_PER_CPU:
        reasons.append("admission_threshold_relaxed")
    if not admission["before"]["admitted"]:
        reasons.append("admission_before_failed")
    if not admission.get("after") or not admission["after"]["admitted"]:
        reasons.append("admission_after_failed")
    profile = receipt["build_profile"]
    if profile["CMAKE_BUILD_TYPE"] != "Release" or profile["PULP_SANITIZER"]:
        reasons.append("not_plain_release")
    if receipt["source"]["dirty"]:
        reasons.append("dirty_source")
    if receipt["status"] != "COMPLETE":
        reasons.append("run_not_complete")
    scheduling = receipt["scheduling"]
    if scheduling["requested"] != "realtime":
        reasons.append("scheduling_not_realtime_request")
    if scheduling["refusal"] is not None:
        reasons.append("scheduling_refused")
    wake_request = receipt["wake"]["requested"]
    if wake_request["backend"] != QUALIFYING_WAKE:
        reasons.append("wake_backend_not_deadline")
    if wake_request["inject_late_us"]:
        reasons.append("injected_lateness")
    for cell in receipt["cells"]:
        tag = f"{cell['fixture']}/{cell['variant']}/{cell['rate']}/{cell['frames']}"
        if cell["returncode"] != 0:
            reasons.append(f"cell_failed:{tag}")
        if FIXTURES[cell["fixture"]].row_format != "reference" and (
                cell["scheduling"]["status"] != "obtained" or
                cell["scheduling"]["obtained"] not in REALTIME_CLASSES):
            reasons.append(f"scheduling_not_obtained:{tag}")
        if cell["compiled_source"] != receipt["source"]["sha"] or cell["build_dirty"]:
            reasons.append(f"stale_binary:{tag}")
        # The CMake cache can be flipped to Release without a rebuild, so the
        # binary's own configure-time stamp must agree with it.
        if FIXTURES[cell["fixture"]].row_format != "reference" and (
                cell["build_type"] != "Release" or cell["build_type"] != profile["CMAKE_BUILD_TYPE"]):
            reasons.append(f"build_type_mismatch:{tag}")
        if cell["callbacks"] != receipt["requested"]["callbacks"]:
            reasons.append(f"short_cell:{tag}")
        if not cell["metrics"]["thresholds_met"]:
            reasons.append(f"thresholds_failed:{tag}")
        if cell["metrics"]["spin_overruns"]:
            reasons.append(f"spin_overrun:{tag}")
        if cell["wake"]["wait_failures"]:
            reasons.append(f"wake_wait_failed:{tag}")
        if cell["wake"]["clock_mapping_skew_ns"] > MAX_CLOCK_MAPPING_SKEW_NS:
            reasons.append(f"clock_mapping_skewed:{tag}")
    return reasons


def _totals(cells: list[dict[str, Any]]) -> dict[str, int]:
    return {
        "cells": len(cells), "callbacks": sum(c["callbacks"] for c in cells),
        "deadline_misses": sum(c["metrics"]["deadline_misses"] for c in cells),
        "oracle_failures": sum(c["metrics"]["oracle_failures"] for c in cells),
        "cells_meeting_thresholds": sum(1 for c in cells if c["metrics"]["thresholds_met"]),
    }


def _finish(receipt: dict[str, Any]) -> dict[str, Any]:
    receipt["totals"] = _totals(receipt["cells"])
    receipt["disqualifiers"] = disqualifiers_for(receipt)
    receipt["timing_qualified"] = not receipt["disqualifiers"]
    receipt["receipt_sha256"] = receipt_digest(receipt)
    return receipt


def record_matrix(*, mode: str, source_root: Path, build_dir: Path, output_dir: Path,
                  fixtures: list[str], callbacks: int, frames_filter: set[int] | None,
                  planted_sleep_us: int, planted_every: int, max_load_per_cpu: float,
                  timeout_seconds: float | None, scheduling: str = "realtime",
                  wake: dict[str, Any] | None = None,
                  load_reader: Callable[[], tuple[list[float], int]] = read_load) -> tuple[dict[str, Any], int]:
    _require(mode in ("short", "qualification"), "unknown mode")
    _require(scheduling in SCHED_REQUESTS, "unknown scheduling request")
    wake_request = _wake_request(wake)
    _require(all(name in FIXTURES for name in fixtures), "unknown fixture")
    if mode == "qualification":
        _require(callbacks == QUALIFICATION_CALLBACKS, "qualification requires 100000 callbacks per cell")
        _require(not planted_sleep_us, "qualification cannot carry a planted fault")
        _require(all(FIXTURES[name].qualifying for name in fixtures), "reference fixture is not admissible")
        _require(scheduling == "realtime", "qualification requires realtime scheduling")
        _require(wake_request["backend"] == QUALIFYING_WAKE,
                 "qualification requires the deadline-spin wake backend")
        _require(not wake_request["inject_late_us"], "qualification cannot carry injected lateness")
    else:
        lo, hi = SHORT_CALLBACK_RANGE
        _require(lo <= callbacks <= hi, f"short mode requires {lo}..{hi} callbacks")
    _require(planted_every >= 1 and planted_sleep_us >= 0, "invalid planted fault")
    if planted_sleep_us:
        _require(all(FIXTURES[n].planted_supported for n in fixtures),
                 "planted fault is not supported by the g12-activation row format")
    if any(FIXTURES[n].row_format == "g12" for n in fixtures):
        _require(callbacks >= 16, "g12-activation requires at least 16 callbacks")
        _require(not wake_request["inject_late_us"],
                 "injected lateness is not supported by the g12-activation row format")

    load, ncpu = load_reader()
    before = admission_verdict(load, ncpu, max_load_per_cpu)
    source_state = _source_state(source_root, (build_dir, output_dir))
    if mode == "qualification":
        _require(not source_state["dirty"],
                 f"qualification requires a clean source: {source_state['tracked_changes']} tracked "
                 f"change(s), {source_state['untracked_count']} untracked file(s) "
                 f"{source_state['untracked_paths'][:5]}")
    build_profile = _build_profile(build_dir)
    receipt: dict[str, Any] = {
        "schema": SCHEMA, "tool": "tools/graph_paced_timing_matrix.py", "mode": mode,
        "status": "RUNNING", "timing_rule": TIMING_RULE,
        "source": source_state, "build_profile": build_profile,
        "host_identity_class": host_identity_class(),
        "admission": {"rule": ADMISSION_RULE, "max_load_per_cpu": max_load_per_cpu,
                      "logical_cpus": ncpu, "before": before, "after": None},
        "requested": {"fixtures": list(fixtures), "callbacks": callbacks,
                      "frames_filter": sorted(frames_filter) if frames_filter else None},
        "planted": {"sleep_us": planted_sleep_us, "every": planted_every},
        "scheduling": {"rule": SCHEDULING_RULE, "requested": scheduling, "refusal": None},
        "wake": {"rule": WAKE_RULE, "requested": wake_request},
        "cells": [],
    }
    output_dir.mkdir(parents=True, exist_ok=True)
    if mode == "qualification" and not before["admitted"]:
        receipt["status"] = "REFUSED"
        _write(output_dir, _finish(receipt))
        return receipt, REFUSED_EXIT

    executable_hashes: dict[str, str] = {}
    for fixture, variant, rate, frames in matrix_cells(fixtures, frames_filter):
        stem = f"{fixture.name}-{variant}-{rate}-{frames}"
        raw_path = output_dir / f"{stem}.txt"
        if fixture.row_format == "reference":
            stdout = reference_cell_output(variant, rate, frames, callbacks, planted_sleep_us, planted_every)
            returncode, executable, exe_sha = 0, None, sha256_file(Path(__file__).resolve())
        else:
            executable = build_dir / fixture.executable
            _require(executable.is_file(), f"missing executable {executable}; build its target first")
            exe_sha = executable_hashes.setdefault(fixture.executable, sha256_file(executable))
            result = subprocess.run([str(executable), fixture.test_case],
                                    env=_cell_env(fixture, variant, rate, frames, callbacks,
                                                  planted_sleep_us, planted_every, scheduling,
                                                  wake_request),
                                    capture_output=True, text=True, encoding="utf-8",
                                    errors="replace", timeout=timeout_seconds or cell_timeout(
                                        rate, frames, callbacks, planted_sleep_us, planted_every))
            stdout, returncode = result.stdout, result.returncode
            # A rebuild during the run would silently mix binaries.
            _require(sha256_file(executable) == exe_sha, f"executable changed during run: {executable}")
        # The runner, not the fixture, appends the exit status so the raw file
        # (bound by its digest) is the authority for every recorded cell field.
        if stdout and not stdout.endswith("\n"):
            stdout += "\n"
        stdout += f"{PROCESS_TRAILER} returncode={returncode}\n"
        stdout += (f"{SOURCE_TRAILER} sha={source_state['sha']} dirty={int(source_state['dirty'])} "
                   f"tracked_changes={source_state['tracked_changes']} "
                   f"untracked_count={source_state['untracked_count']} "
                   f"untracked_digest={source_state['untracked_digest']}\n")
        stdout += (f"{ADMISSION_TRAILER} load1={before['load'][0] if before['load'] else 'none'} "
                   f"logical_cpus={ncpu} max_load_per_cpu={max_load_per_cpu!r}\n")
        stdout += (f"{BUILD_TRAILER} cmake_build_type={_provenance_token(build_profile['CMAKE_BUILD_TYPE'])} "
                   f"pulp_sanitizer={_provenance_token(build_profile['PULP_SANITIZER'])}\n")
        raw_path.write_text(stdout, encoding="utf-8")
        sched = parse_sched_line(stdout)
        if fixture.row_format != "reference":
            _require(sched["requested"] == scheduling, f"cell scheduling request mismatch for {stem}")
            if sched["status"] == "refused":
                # Stop: no later cell can be measured under the requested class either.
                receipt["scheduling"]["refusal"] = {
                    "fixture": fixture.name, "variant": variant, "rate": rate, "frames": frames,
                    "returncode": returncode, "scheduling": sched,
                    "raw_stdout": {"path": raw_path.name, "sha256": sha256_file(raw_path)}}
                load, ncpu = load_reader()
                receipt["admission"]["after"] = admission_verdict(load, ncpu, max_load_per_cpu)
                receipt["status"] = "REFUSED"
                _write(output_dir, _finish(receipt))
                return receipt, REFUSED_EXIT
        parsed = parse_raw(fixture, stdout)
        meta = parsed["meta"]
        wake_settings = parse_wake_line(stdout)
        check_wake_rows(parsed["rows"], wake_settings, rate, frames)
        if fixture.row_format != "reference":
            check_wake_request(wake_settings, wake_request, f"cell wake request mismatch for {stem}")
        _require((meta["fixture"], meta["variant"], meta["rate"], meta["frames"], meta["callbacks"]) ==
                 (fixture.name, variant, rate, frames, callbacks), f"cell identity mismatch for {stem}")
        receipt["cells"].append({
            "fixture": fixture.name, "variant": variant, "rate": rate, "frames": frames,
            "callbacks": meta["callbacks"], "test_case": fixture.test_case,
            "executable": fixture.executable, "executable_sha256": exe_sha,
            "source_file": fixture.source, "compiled_source": meta["compiled_source"],
            "build_type": meta["build_type"], "build_dirty": meta["build_dirty"],
            "extras": meta["extras"], "returncode": returncode,
            "raw_stdout": {"path": raw_path.name, "sha256": sha256_file(raw_path)},
            "metrics": compute_metrics(parsed["rows"], rate, frames),
            "scheduling": sched,
            "wake": wake_settings,
        })
    load, ncpu = load_reader()
    receipt["admission"]["after"] = admission_verdict(load, ncpu, max_load_per_cpu)
    receipt["status"] = "COMPLETE"
    _write(output_dir, _finish(receipt))
    return receipt, 0


def check_wake_request(settings: dict[str, Any], request: dict[str, Any], message: str) -> None:
    """A cell's printed wake settings must be the ones the run requested."""
    _require(settings["backend"] == request["backend"] and
             settings["inject_late_us"] == request["inject_late_us"] and
             (not request["inject_late_us"] or
              settings["inject_late_every"] == request["inject_late_every"]), message)
    if request["backend"] == "sleep-until":
        _require(settings["guard_source"] == "none", message)
        return
    if request["guard_ns"] is None:
        _require(settings["guard_source"] == "calibrated" and
                 settings["calibration_samples"] <= request["calibration_samples"] and
                 request["calibration_samples"] - settings["calibration_samples"] <=
                 settings["wait_failures"], message)
    else:
        _require(settings["guard_source"] == "fixed" and settings["guard_ns"] == request["guard_ns"],
                 message)
    expected_limit = (2 * settings["guard_ns"] + GUARD_MARGIN_NS if request["spin_limit_ns"] is None
                      else request["spin_limit_ns"])
    _require(settings["spin_limit_ns"] == expected_limit, message)


def _write(output_dir: Path, receipt: dict[str, Any]) -> Path:
    path = output_dir / "receipt.json"
    path.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return path


# --------------------------------------------------------------------------- validation

SOURCE_FIELDS = {"sha", "dirty", "tracked_changes", "untracked_count", "untracked_digest",
                 "untracked_paths"}
REQUIRED_TOP = {"schema", "tool", "mode", "status", "timing_rule", "source", "build_profile",
                "host_identity_class", "admission", "requested", "planted", "scheduling", "wake",
                "cells", "totals", "disqualifiers", "timing_qualified", "receipt_sha256"}
REQUIRED_CELL = {"fixture", "variant", "rate", "frames", "callbacks", "test_case", "executable",
                 "executable_sha256", "source_file", "compiled_source", "build_type", "build_dirty",
                 "extras", "returncode", "raw_stdout", "metrics", "scheduling", "wake"}
REFUSAL_FIELDS = {"fixture", "variant", "rate", "frames", "returncode", "scheduling", "raw_stdout"}


def _validate_scheduling(path: Path, receipt: dict[str, Any]) -> None:
    """The requested class is legal for the mode, and a refusal is bound to its raw output."""
    scheduling = receipt["scheduling"]
    _require(isinstance(scheduling, dict) and set(scheduling) == {"rule", "requested", "refusal"},
             "scheduling fields mismatch")
    _require(scheduling["rule"] == SCHEDULING_RULE, "scheduling rule text changed")
    _require(scheduling["requested"] in SCHED_REQUESTS, "unknown scheduling request")
    if receipt["mode"] == "qualification":
        _require(scheduling["requested"] == "realtime", "qualification receipt did not request realtime")
    refusal = scheduling["refusal"]
    if refusal is None:
        return
    _require(receipt["status"] == "REFUSED", "a scheduling refusal must stop the run")
    _require(isinstance(refusal, dict) and set(refusal) == REFUSAL_FIELDS, "refusal fields mismatch")
    fixture = FIXTURES.get(refusal["fixture"])
    _require(fixture is not None and fixture.row_format != "reference" and
             refusal["variant"] in fixture.variants and refusal["rate"] in fixture.rates and
             refusal["frames"] in fixture.frames, "unexpected refusing cell")
    name = refusal["raw_stdout"]["path"]
    raw = path.parent / name
    _require(Path(name).name == name and raw.is_file(), "refusal raw output missing")
    _require(sha256_file(raw) == refusal["raw_stdout"]["sha256"], "refusal raw output digest mismatch")
    stdout = raw.read_text(encoding="utf-8")
    sched = parse_sched_line(stdout)
    _require(sched == refusal["scheduling"] and sched["status"] == "refused" and
             sched["requested"] == scheduling["requested"], "refusal disagrees with raw output")
    returncode = parse_process_trailer(stdout)
    _require(returncode == refusal["returncode"] and returncode != 0,
             "refusing cell must have failed and match its process trailer")
    provenance = parse_provenance_trailers(stdout)
    _require(provenance["source_sha"] == receipt["source"]["sha"], "refusal source disagrees with raw output")


def _validate_wake(receipt: dict[str, Any]) -> None:
    """The wake request is well formed and legal for the recorded mode."""
    wake = receipt["wake"]
    _require(isinstance(wake, dict) and set(wake) == {"rule", "requested"}, "wake fields mismatch")
    _require(wake["rule"] == WAKE_RULE, "wake rule text changed")
    _require(isinstance(wake["requested"], dict) and wake["requested"] == _wake_request(wake["requested"]),
             "malformed wake request")
    if receipt["mode"] == "qualification":
        _require(wake["requested"]["backend"] == QUALIFYING_WAKE and not wake["requested"]["inject_late_us"],
                 "qualification receipt has a baseline wake or injected lateness")


def _validate_admission(receipt: dict[str, Any]) -> None:
    """Recompute both admission verdicts from the recorded load samples."""
    admission = receipt["admission"]
    _require(isinstance(admission, dict) and set(admission) ==
             {"rule", "max_load_per_cpu", "logical_cpus", "before", "after"}, "admission fields mismatch")
    _require(admission["rule"] == ADMISSION_RULE, "admission rule text changed")
    threshold, ncpu = admission["max_load_per_cpu"], admission["logical_cpus"]
    _require(type(threshold) in (int, float) and math.isfinite(threshold) and threshold > 0 and
             type(ncpu) is int, "malformed admission inputs")
    _require(ncpu == receipt["host_identity_class"].get("logical_cpus"),
             "admission CPU count disagrees with host identity")
    samples = [("before", admission["before"])]
    if receipt["status"] == "COMPLETE":
        _require(admission["after"] is not None, "complete run is missing its post-run admission sample")
    if admission["after"] is not None:
        samples.append(("after", admission["after"]))
    for name, sample in samples:
        _require(isinstance(sample, dict) and isinstance(sample.get("load"), list) and
                 all(type(v) in (int, float) for v in sample["load"]), f"malformed {name} admission sample")
        _require(sample == admission_verdict(sample["load"], ncpu, threshold),
                 f"{name} admission verdict disagrees with its load sample")


def _validate_mode(receipt: dict[str, Any]) -> None:
    """The requested callback count and planted fault must be legal for the recorded mode."""
    requested, planted = receipt["requested"], receipt["planted"]
    callbacks = requested["callbacks"]
    _require(type(callbacks) is int, "malformed requested callback count")
    if receipt["mode"] == "qualification":
        _require(callbacks == QUALIFICATION_CALLBACKS and planted["sleep_us"] == 0 and
                 all(FIXTURES[n].qualifying for n in requested["fixtures"]),
                 "qualification receipt has short-mode inputs")
    else:
        _require(receipt["mode"] == "short" and
                 SHORT_CALLBACK_RANGE[0] <= callbacks <= SHORT_CALLBACK_RANGE[1], "unknown mode or callback count")
    _require(all(n in FIXTURES for n in requested["fixtures"]) and
             len(set(requested["fixtures"])) == len(requested["fixtures"]), "unexpected requested fixture")


def validate_receipt(path: Path) -> dict[str, Any]:
    """Recompute every verdict from the retained raw rows and the receipt's own inputs."""
    receipt = json.loads(path.read_text(encoding="utf-8"))
    _require(receipt.get("schema") == SCHEMA, "not a paced timing matrix receipt")
    _require(set(receipt) == REQUIRED_TOP, "receipt top-level fields mismatch")
    source = receipt["source"]
    _require(isinstance(source, dict) and set(source) == SOURCE_FIELDS, "source fields mismatch")
    paths = source["untracked_paths"]
    _require(type(source["tracked_changes"]) is int and type(source["untracked_count"]) is int and
             isinstance(paths, list) and paths == sorted(paths) and
             len(paths) == min(source["untracked_count"], UNTRACKED_PATHS_RECORDED),
             "untracked file record is inconsistent")
    if source["untracked_count"] <= UNTRACKED_PATHS_RECORDED:
        _require(hashlib.sha256("\0".join(paths).encode()).hexdigest() == source["untracked_digest"],
                 "untracked file digest disagrees with the recorded paths")
    _require(source["dirty"] is True or
             (source["tracked_changes"] == 0 and source["untracked_count"] == 0),
             "source marked clean despite tracked changes or untracked files")
    _require(receipt["receipt_sha256"] == receipt_digest(receipt), "receipt digest mismatch")
    _require(receipt["timing_rule"] == TIMING_RULE, "timing rule text changed")
    _require(receipt["tool"] == "tools/graph_paced_timing_matrix.py", "unexpected tool")
    _validate_admission(receipt)
    _validate_mode(receipt)
    _validate_scheduling(path, receipt)
    _validate_wake(receipt)
    _require("hostname" not in json.dumps(receipt["host_identity_class"]).lower(),
             "host identity must be a class, not a hostname")
    _require(receipt["status"] in ("COMPLETE", "REFUSED"), "unknown status")
    if receipt["status"] == "REFUSED" and receipt["scheduling"]["refusal"] is None:
        _require(not receipt["cells"] and not receipt["admission"]["before"]["admitted"],
                 "refused receipt must have no cells and a refused admission")
    seen = set()
    raw_cells: list[dict[str, Any]] = []
    executable_digests: dict[str, str] = {}
    for cell in receipt["cells"]:
        _require(set(cell) == REQUIRED_CELL, "cell fields mismatch")
        fixture = FIXTURES.get(cell["fixture"])
        _require(fixture is not None and cell["variant"] in fixture.variants and
                 cell["rate"] in fixture.rates and cell["frames"] in fixture.frames,
                 "unexpected matrix cell")
        key = (cell["fixture"], cell["variant"], cell["rate"], cell["frames"])
        _require(key not in seen, "duplicate matrix cell")
        seen.add(key)
        raw = path.parent / cell["raw_stdout"]["path"]
        _require(Path(cell["raw_stdout"]["path"]).name == cell["raw_stdout"]["path"] and raw.is_file(),
                 "raw output missing or outside the receipt directory")
        _require(sha256_file(raw) == cell["raw_stdout"]["sha256"], "raw output digest mismatch")
        view = raw_cell_view(fixture, raw.read_text(encoding="utf-8"))
        for field in RAW_BOUND_CELL_FIELDS:
            _require(cell[field] == view[field] and type(cell[field]) is type(view[field]),
                     f"cell {field} disagrees with raw output")
        _require((view["planted_sleep_us"], view["planted_every"] if view["planted_sleep_us"] else 1) ==
                 (receipt["planted"]["sleep_us"],
                  receipt["planted"]["every"] if receipt["planted"]["sleep_us"] else 1),
                 "cell planted fault disagrees with raw output")
        source = receipt["source"]
        _require(view["source_sha"] == source["sha"] and view["source_dirty"] is source["dirty"] and
                 view["source_tracked_changes"] == source["tracked_changes"] and
                 view["source_untracked_count"] == source["untracked_count"] and
                 view["source_untracked_digest"] == source["untracked_digest"],
                 "source state disagrees with raw output")
        if fixture.row_format != "reference":
            _require(view["scheduling"]["requested"] == receipt["scheduling"]["requested"] and
                     view["scheduling"]["status"] != "refused",
                     "cell scheduling disagrees with the requested class")
            check_wake_request(view["wake"], receipt["wake"]["requested"],
                               "cell wake disagrees with the requested wake")
        _require(view["cmake_build_type"] == receipt["build_profile"]["CMAKE_BUILD_TYPE"] and
                 view["pulp_sanitizer"] == receipt["build_profile"]["PULP_SANITIZER"],
                 "build profile disagrees with raw output")
        admission = receipt["admission"]
        _require(view["admission"] == {"load1": admission["before"]["load"][0] if admission["before"]["load"] else None,
                                       "logical_cpus": admission["logical_cpus"],
                                       "max_load_per_cpu": float(admission["max_load_per_cpu"])},
                 "admission inputs disagree with raw output")
        # Static per-fixture fields are recomputed from the fixture registry.
        _require((cell["test_case"], cell["executable"], cell["source_file"]) ==
                 (fixture.test_case, fixture.executable, fixture.source),
                 "cell fixture registry fields disagree")
        _require(re.fullmatch(r"[0-9a-f]{64}", str(cell["executable_sha256"])) is not None,
                 "malformed executable digest")
        _require(executable_digests.setdefault(cell["executable"], cell["executable_sha256"]) ==
                 cell["executable_sha256"], "one executable recorded with two digests")
        raw_cells.append({**cell, **{f: view[f] for f in RAW_BOUND_CELL_FIELDS}})
    if receipt["status"] == "COMPLETE":
        expected = {(f.name, v, r, fr) for f, v, r, fr in matrix_cells(
            receipt["requested"]["fixtures"],
            set(receipt["requested"]["frames_filter"]) if receipt["requested"]["frames_filter"] else None)}
        _require(seen == expected, "matrix incomplete")
    _require(receipt["totals"] == _totals(raw_cells), "totals disagree with raw cells")
    # Qualification is derived from the raw-parsed cell values only.
    recomputed = disqualifiers_for({**receipt, "cells": raw_cells})
    _require(receipt["disqualifiers"] == recomputed, "disqualifiers disagree with receipt")
    _require(receipt["timing_qualified"] is (not recomputed), "timing_qualified disagrees with rule")
    return receipt


# --------------------------------------------------------------------------- cli

def parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = root.add_subparsers(dest="command", required=True)
    rec = sub.add_parser("record", help="run the paced matrix and write receipt.json")
    rec.add_argument("--source-root", type=Path, default=Path("."))
    rec.add_argument("--build-dir", type=Path, default=Path("build"))
    rec.add_argument("--output-dir", type=Path, required=True)
    rec.add_argument("--mode", choices=("short", "qualification"), default="short")
    rec.add_argument("--dry-run", action="store_true",
                     help="alias for --mode short with the default tiny callback count")
    rec.add_argument("--fixtures", nargs="+", choices=sorted(FIXTURES), default=list(QUALIFYING_FIXTURES))
    rec.add_argument("--callbacks", type=int)
    rec.add_argument("--frames", type=int, nargs="+", help="restrict to these block sizes (never qualifies)")
    rec.add_argument("--planted-sleep-us", type=int, default=0,
                     help="planted negative: sleep inside the timed callback window")
    rec.add_argument("--planted-every", type=int, default=1)
    rec.add_argument("--max-load-per-cpu", type=float, default=DEFAULT_MAX_LOAD_PER_CPU)
    rec.add_argument("--scheduling", choices=SCHED_REQUESTS, default="realtime",
                     help="callback-thread scheduling request; none never qualifies and "
                          "realtime-invalid is the refusal negative control")
    rec.add_argument("--wake", choices=WAKE_BACKENDS, default=QUALIFYING_WAKE,
                     help="callback wake backend; sleep-until is the A/B baseline and never qualifies")
    rec.add_argument("--wake-guard-ns", type=int, default=None,
                     help="fixed kernel-wake guard; default calibrates it on the callback thread")
    rec.add_argument("--wake-spin-limit-ns", type=int, default=None,
                     help="spin bound; default is 2 x guard + 10 us")
    rec.add_argument("--wake-calibration", type=int, default=DEFAULT_CALIBRATION_SAMPLES,
                     help="kernel waits sampled to calibrate the guard")
    rec.add_argument("--inject-late-us", type=int, default=0,
                     help="injected lateness negative: sleep before every Nth wait (never qualifies)")
    rec.add_argument("--inject-late-every", type=int, default=1)
    rec.add_argument("--plan", action="store_true",
                     help="print the cells and expected paced wall time, then exit")
    rec.add_argument("--timeout-seconds", type=float, default=None,
                     help="per-cell timeout; default scales with the cell's paced schedule")
    val = sub.add_parser("validate", help="recompute and check a matrix receipt")
    val.add_argument("receipt", type=Path)
    return root


def summary_lines(receipt: dict[str, Any]) -> list[str]:
    lines = [f"matrix status={receipt['status']} mode={receipt['mode']} "
             f"timing_qualified={str(receipt['timing_qualified']).lower()} "
             f"admission_before={receipt['admission']['before']['verdict']} "
             f"load_before={receipt['admission']['before']['load']} "
             f"scheduling={receipt['scheduling']['requested']} "
             f"wake={receipt['wake']['requested']['backend']}"]
    for cell in receipt["cells"]:
        m = cell["metrics"]
        lines.append(f"cell {cell['fixture']}/{cell['variant']} rate={cell['rate']} frames={cell['frames']} "
                     f"callbacks={cell['callbacks']} misses={m['deadline_misses']} "
                     f"oracle_failures={m['oracle_failures']} p50_us={m['duration_ns']['p50'] / 1000:.1f} "
                     f"p99_us={m['duration_ns']['p99'] / 1000:.1f} max_us={m['duration_ns']['max'] / 1000:.1f} "
                     f"period_us={m['period_ns'] / 1000:.1f} wake_p99_us={m['wake_ns']['p99'] / 1000:.1f} "
                     f"sched={cell['scheduling']['obtained']}/{cell['scheduling']['status']} "
                     f"guard_us={cell['wake']['guard_ns'] / 1000:.1f} "
                     f"kernel_wake_p99_us={m['kernel_wake_ns']['p99'] / 1000:.1f} "
                     f"spin_cpu_p99_us={m['spin_cpu_ns']['p99'] / 1000:.1f} "
                     f"late={m['late_entries']} overshoots={m['kernel_overshoots']} "
                     f"overruns={m['spin_overruns']}")
    lines.append(f"totals {json.dumps(receipt['totals'], sort_keys=True)}")
    lines.append(f"disqualifiers={','.join(receipt['disqualifiers']) or 'none'}")
    return lines


def main(argv: Iterable[str] | None = None) -> int:
    args = parser().parse_args(list(argv) if argv is not None else None)
    try:
        if args.command == "validate":
            receipt = validate_receipt(args.receipt)
            print(f"matrix_receipt=pass timing_qualified={str(receipt['timing_qualified']).lower()}")
            return 0
        mode = "short" if args.dry_run else args.mode
        callbacks = args.callbacks or (QUALIFICATION_CALLBACKS if mode == "qualification" else SHORT_CALLBACKS)
        if args.plan:
            cells = matrix_cells(dict.fromkeys(args.fixtures), set(args.frames) if args.frames else None)
            total = 0.0
            for fixture, variant, rate, frames in cells:
                seconds = expected_cell_seconds(rate, frames, callbacks)
                total += seconds
                print(f"plan {fixture.name}/{variant} rate={rate} frames={frames} "
                      f"callbacks={callbacks} paced_seconds={seconds:.0f}")
            print(f"plan cells={len(cells)} paced_seconds={total:.0f} paced_hours={total / 3600:.2f}")
            return 0
        receipt, code = record_matrix(
            mode=mode, source_root=args.source_root.resolve(), build_dir=args.build_dir.resolve(),
            output_dir=args.output_dir.resolve(), fixtures=list(dict.fromkeys(args.fixtures)),
            callbacks=callbacks, frames_filter=set(args.frames) if args.frames else None,
            planted_sleep_us=args.planted_sleep_us, planted_every=args.planted_every,
            max_load_per_cpu=args.max_load_per_cpu, timeout_seconds=args.timeout_seconds,
            scheduling=args.scheduling,
            wake={"backend": args.wake, "guard_ns": args.wake_guard_ns,
                  "spin_limit_ns": args.wake_spin_limit_ns,
                  "calibration_samples": args.wake_calibration,
                  "inject_late_us": args.inject_late_us, "inject_late_every": args.inject_late_every})
        for line in summary_lines(receipt):
            print(line)
        print(f"receipt={args.output_dir.resolve() / 'receipt.json'}")
        if code == REFUSED_EXIT:
            refusal = receipt["scheduling"]["refusal"]
            reason = (f"scheduling {refusal['scheduling']['reason']} in {refusal['fixture']}/"
                      f"{refusal['variant']}/{refusal['rate']}/{refusal['frames']}"
                      if refusal else receipt["admission"]["before"]["reason"])
            print(f"refused: {reason}", file=sys.stderr)
        return code
    except (MatrixError, OSError, subprocess.SubprocessError, ValueError, KeyError) as exc:
        print(f"matrix_error={exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
