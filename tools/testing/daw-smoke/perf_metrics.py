#!/usr/bin/env python3
"""Metric extraction and A/A comparison for the REAPER perf capture.

Pure functions only: nothing here launches REAPER. `reaper_perf_capture.py`
drives the host and hands this module trace_processor rows and OS process
samples; this module turns them into a versioned JSON document and decides
whether a candidate moved past the A/A noise floor.

What it measures, and what it does not:

* Slices are WALL time. A Perfetto capture made in a plug-in process carries no
  thread time on macOS (trace.cpp configures none), so per-slice CPU time is
  not reported at all. Slice metrics are count, total, p50/p95/max and
  descendant self-time, all wall.
* Process CPU and memory come from the OS (`proc_pid_rusage`), never the trace.
* Frame metrics come from `tools/scripts/trace_frame_cost.py`; this module only
  carries its summary.
* No param-to-pixel latency: trace macros are banned on the live process()
  path, so nothing here can see the audio-thread half of that path.

Extending it (the point of keeping it separate):

* Slice groups are data. `DEFAULT_SLICE_GROUPS` covers instantiation, editor
  open, first frame, paint, GPU, layout, JS and state. `--slice-groups FILE`
  (a JSON object of the same shape) replaces them; `--add-slice GROUP:NAME`
  extends one. A group marked `"editor": true` is reported INCONCLUSIVE, never
  zero, when the editor could not be measured.
* Trace counters (`PULP_TRACE_COUNTER`) go under a group's `"counters"` key.
* Expected slices (`--expect`, `--expect-file`) turn an absent slice into a
  FAIL: a missing slice is an instrumentation gap, not a speedup.
* Slice names may be glob patterns (`script_*`), matched with SQLite GLOB in
  the query and `fnmatch` here; each concrete name is reported on its own.
  `timer_driven` is set per slice (a group default plus per-slice overrides).
* Every decision metric is flattened to one `name -> number` map per round
  (`flatten_round`), so a new metric only has to appear there to join the
  noise-floor comparison. `--decide GLOB` narrows which metrics decide.

The comparison rule (see `compare`): the floor comes from the BASELINE only.
sigma = max(1.4826 * MAD, range / d2(n), the metric's resolution), so ties
cannot collapse it; SE = 1.2533 * sigma * sqrt(1/nB + 1/nC); the shift,
spread and tail statistics get p-values from seeded null tables and a
Holm-Bonferroni correction across the deciding metrics. Counts use an exact
range rule instead. Non-count metrics need 5 runs per side (10 for the gate).
Seeded rates (see the selftest): at N=10 a +2 sigma shift on one metric is
flagged about 80% of the time at alpha 0.05; 38 unchanged metrics give a
family-wise false regression at most about alpha. Requested-but-unmeasured,
or one-sided, never exits 0.
"""
from __future__ import annotations

import copy
import fnmatch
import json
import math
import os
import re
import statistics
import subprocess
import sys
from pathlib import Path
from typing import Any, Iterable

SCHEMA = "pulp.reaper-perf-capture.v1"
MARKER = "PULP_PERF_CAPTURE"
NAME_RE = re.compile(r"^[A-Za-z0-9_.:\-]+$")
PATTERN_RE = re.compile(r"^[A-Za-z0-9_.:\-*?]+$")
SCENARIOS = ("cold", "warm")

# Default slice groups. Names come from PULP_TRACE_SCOPE_NAMED sites in
# core/format, core/view and core/render; a name with no site in a given build
# reports `not_observed` unless it is expected.
DEFAULT_SLICE_GROUPS: dict[str, dict[str, Any]] = {
    "lifecycle": {"editor": False, "slices": [
        "clap_init", "clap_activate", "vst3_initialize", "vst3_set_active",
        "vst3_setup_processing", "au_v2_initialize"]},
    "editor_open": {"editor": True, "slices": ["vst3_create_view", "vst3_editor_attached"]},
    "render": {"editor": True, "slices": [
        "editor_first_frame", "editor_first_frame_settle", "first_frame_gpu_wait"]},
    "paint": {"editor": True, "timer_driven": True, "slices": [
        "frame", "plugin_editor_frame", "paint", "skia_begin", "view_repaint_request",
        "repaint_request"]},
    "gpu": {"editor": True, "timer_driven": True,
            "slices": ["gpu_acquire", "gpu_submit", "gpu_present"]},
    "layout": {"editor": True, "timer_driven": True, "slices": [
        "yoga_build", "yoga_apply", "yoga_calculate", "layout_children"]},
    "js": {"editor": True, "timer_driven": True, "slices": [
        "frame_callback_pump", "dom_event_dispatch",
        {"name": "scripted_ui_document_load", "timer_driven": False}, "script_execute"]},
    "state": {"editor": True, "timer_driven": True,
              "slices": ["editor_bridge_dispatch_json", "editor_pump_listeners"]},
}

# Expected by default for the traced bundle, per format: the adapter's own
# lifecycle spans. Editor spans are never expected by default because the
# Pulp-UI and Vellum-UI editors emit different sets.
DEFAULT_EXPECT = {"clap": ["clap_init", "clap_activate"], "vst3": ["vst3_initialize"]}

# Slices whose counts are quality invariants (how much work was drawn), not
# costs. A speedup that draws fewer frames is not a speedup.
QUALITY_SLICES = ("view_repaint_request", "repaint_request", "gpu_present")

INTEGRITY_STATS = ("traced_buf_write_wrap_count",
                   "packet_skipped_seq_needs_incremental_state_invalid",
                   "traced_buf_chunks_discarded")

# Smallest delta worth flagging per unit, so a floor of exactly 0 (identical
# A/A runs) does not turn float jitter into a finding. Counts are exact.
MIN_ABS_DELTA = {"count": 0.5, "ms": 0.05, "mib": 0.5, "bytes": 1.0, "instructions": 1.0}
MIN_RUNS = 5          # a timing, memory or size metric needs this many runs per side
MIN_COUNT_RUNS = 3    # a count needs this many
GATE_RUNS = 10        # what the pinned gate recipe asks for

# Null distributions of the comparison statistics, from a seeded Gaussian
# simulation (2,000,000 A/A trials per n, equal n on both sides, numpy seed
# 20261201), with sigma estimated exactly as `robust_sigma` does:
#   NULL_T[n][alpha]      critical |median(C) - median(B)| / SE
#   NULL_SPREAD[n][alpha] critical sigma(C) / sigma(B)
#   NULL_TAIL[n][x]       P(at least x candidate runs above max(B) + 3 sigma)
# Between rows the smaller n is used, which is conservative.
NULL_T = {
    5: {0.5: 0.62, 0.2: 1.28, 0.1: 1.768, 0.05: 2.284, 0.02: 3.047, 0.01: 3.724, 0.005: 4.511, 0.002: 5.719, 0.001: 6.851, 0.0005: 8.116, 0.0002: 10.333, 0.0001: 12.22},
    6: {0.5: 0.591, 0.2: 1.198, 0.1: 1.631, 0.05: 2.071, 0.02: 2.69, 0.01: 3.213, 0.005: 3.786, 0.002: 4.664, 0.001: 5.433, 0.0005: 6.331, 0.0002: 7.602, 0.0001: 8.584},
    7: {0.5: 0.613, 0.2: 1.231, 0.1: 1.66, 0.05: 2.088, 0.02: 2.67, 0.01: 3.133, 0.005: 3.638, 0.002: 4.365, 0.001: 4.959, 0.0005: 5.615, 0.0002: 6.537, 0.0001: 7.381},
    8: {0.5: 0.588, 0.2: 1.174, 0.1: 1.574, 0.05: 1.964, 0.02: 2.484, 0.01: 2.896, 0.005: 3.321, 0.002: 3.942, 0.001: 4.447, 0.0005: 5.012, 0.0002: 5.825, 0.0001: 6.416},
    9: {0.5: 0.61, 0.2: 1.211, 0.1: 1.614, 0.05: 2.003, 0.02: 2.513, 0.01: 2.906, 0.005: 3.314, 0.002: 3.865, 0.001: 4.331, 0.0005: 4.823, 0.0002: 5.454, 0.0001: 6.057},
    10: {0.5: 0.591, 0.2: 1.167, 0.1: 1.55, 0.05: 1.916, 0.02: 2.392, 0.01: 2.75, 0.005: 3.118, 0.002: 3.621, 0.001: 4.018, 0.0005: 4.435, 0.0002: 4.918, 0.0001: 5.397},
    12: {0.5: 0.594, 0.2: 1.166, 0.1: 1.539, 0.05: 1.889, 0.02: 2.337, 0.01: 2.667, 0.005: 3.008, 0.002: 3.462, 0.001: 3.808, 0.0005: 4.162, 0.0002: 4.679, 0.0001: 5.119},
    15: {0.5: 0.613, 0.2: 1.197, 0.1: 1.571, 0.05: 1.918, 0.02: 2.352, 0.01: 2.668, 0.005: 2.983, 0.002: 3.39, 0.001: 3.714, 0.0005: 4.039, 0.0002: 4.461, 0.0001: 4.793},
    20: {0.5: 0.604, 0.2: 1.172, 0.1: 1.531, 0.05: 1.859, 0.02: 2.263, 0.01: 2.558, 0.005: 2.843, 0.002: 3.217, 0.001: 3.486, 0.0005: 3.775, 0.0002: 4.13, 0.0001: 4.407},
    30: {0.5: 0.614, 0.2: 1.182, 0.1: 1.538, 0.05: 1.856, 0.02: 2.248, 0.01: 2.522, 0.005: 2.784, 0.002: 3.121, 0.001: 3.367, 0.0005: 3.598, 0.0002: 3.929, 0.0001: 4.134},
}
NULL_SPREAD = {
    5: {0.5: 0.999, 0.2: 1.615, 0.1: 2.1, 0.05: 2.642, 0.02: 3.473, 0.01: 4.221, 0.005: 5.086, 0.002: 6.467, 0.001: 7.721, 0.0005: 9.12, 0.0002: 11.406, 0.0001: 13.448},
    6: {0.5: 1.0, 0.2: 1.519, 0.1: 1.908, 0.05: 2.322, 0.02: 2.925, 0.01: 3.446, 0.005: 4.036, 0.002: 4.943, 0.001: 5.702, 0.0005: 6.598, 0.0002: 7.932, 0.0001: 9.118},
    7: {0.5: 1.0, 0.2: 1.48, 0.1: 1.828, 0.05: 2.188, 0.02: 2.701, 0.01: 3.128, 0.005: 3.584, 0.002: 4.281, 0.001: 4.862, 0.0005: 5.5, 0.0002: 6.436, 0.0001: 7.305},
    8: {0.5: 0.999, 0.2: 1.426, 0.1: 1.726, 0.05: 2.03, 0.02: 2.454, 0.01: 2.793, 0.005: 3.163, 0.002: 3.709, 0.001: 4.143, 0.0005: 4.648, 0.0002: 5.381, 0.0001: 5.953},
    9: {0.5: 1.0, 0.2: 1.407, 0.1: 1.687, 0.05: 1.97, 0.02: 2.353, 0.01: 2.661, 0.005: 2.987, 0.002: 3.446, 0.001: 3.812, 0.0005: 4.214, 0.0002: 4.767, 0.0001: 5.244},
    10: {0.5: 1.0, 0.2: 1.373, 0.1: 1.625, 0.05: 1.874, 0.02: 2.209, 0.01: 2.474, 0.005: 2.748, 0.002: 3.131, 0.001: 3.439, 0.0005: 3.766, 0.0002: 4.261, 0.0001: 4.678},
    12: {0.5: 1.0, 0.2: 1.335, 0.1: 1.556, 0.05: 1.771, 0.02: 2.054, 0.01: 2.272, 0.005: 2.498, 0.002: 2.805, 0.001: 3.042, 0.0005: 3.287, 0.0002: 3.679, 0.0001: 3.96},
    15: {0.5: 1.0, 0.2: 1.301, 0.1: 1.496, 0.05: 1.68, 0.02: 1.919, 0.01: 2.098, 0.005: 2.281, 0.002: 2.533, 0.001: 2.725, 0.0005: 2.933, 0.0002: 3.21, 0.0001: 3.416},
    20: {0.5: 1.0, 0.2: 1.256, 0.1: 1.416, 0.05: 1.565, 0.02: 1.754, 0.01: 1.895, 0.005: 2.032, 0.002: 2.216, 0.001: 2.356, 0.0005: 2.493, 0.0002: 2.693, 0.0001: 2.84},
    30: {0.5: 1.0, 0.2: 1.211, 0.1: 1.339, 0.05: 1.455, 0.02: 1.599, 0.01: 1.703, 0.005: 1.806, 0.002: 1.934, 0.001: 2.037, 0.0005: 2.145, 0.0002: 2.277, 0.0001: 2.38},
}
NULL_TAIL = {
    5: {1: 0.027521, 2: 0.0058245, 3: 0.0014135, 4: 0.000294, 5: 3.5e-05},
    6: {1: 0.019742, 2: 0.0036815, 3: 0.0008635, 4: 0.000195, 5: 3.15e-05},
    7: {1: 0.013557, 2: 0.0022355, 3: 0.0005075, 4: 0.0001165, 5: 2.35e-05},
    8: {1: 0.0103925, 2: 0.001461, 3: 0.000292, 4: 7.6e-05, 5: 1.45e-05},
    9: {1: 0.007692, 2: 0.000963, 3: 0.0001925, 4: 4.6e-05, 5: 1.1e-05},
    10: {1: 0.0062255, 2: 0.0006845, 3: 0.0001345, 4: 2.35e-05, 5: 7.5e-06},
    12: {1: 0.0040405, 2: 0.0003765, 3: 6.4e-05, 4: 1.3e-05, 5: 3.5e-06},
    15: {1: 0.0022815, 2: 0.000144, 3: 2.25e-05, 4: 4e-06, 5: 1e-06},
    20: {1: 0.001143, 2: 3.65e-05, 3: 4e-06, 4: 1e-06, 5: 1e-06},
    30: {1: 0.0004185, 2: 5.5e-06, 3: 1e-06, 4: 1e-06, 5: 1e-06},
}

# d2(n): the expected range of n standard normal draws (range / d2 estimates sigma).
D2 = {2: 1.128, 3: 1.693, 4: 2.059, 5: 2.326, 6: 2.534, 7: 2.704, 8: 2.847, 9: 2.970,
      10: 3.078, 12: 3.258, 15: 3.472, 20: 3.735, 30: 4.086}

# The pinned gate recipe for the row-10 Pulp-UI vs Vellum-UI editor A/B. The
# deciding list is pre-registered: OS cost and memory of the editor, idle CPU,
# size, and frame p95. Slice sets differ between the two editor stacks, so no
# per-slice metric decides; frame and repaint counts are still checked as
# quality.
GATE_RECIPES: dict[str, dict[str, Any]] = {
    "row10-editor-ab": {
        "alpha": 0.01, "runs": GATE_RUNS, "editor": True,
        "decide": ["ship.cold.editor_cpu_ms", "ship.warm.editor_cpu_ms", "ship.idle.cpu_ms",
                   "ship.cold.after_editor.rss_steady_mib", "ship.idle.rss_steady_mib",
                   "ship.bundle.bytes", "trace.frames.p95_ms"],
        "allow_presence_change": ["trace.*.slice.*"],
    },
}

PAGE_MIB = 16384 / 1048576.0  # arm64 macOS page size


def resolution_of(metric: str) -> float:
    """The smallest step a metric can move: 1 for counts and bytes, 0.001 ms
    for times (the journal and the trace round to a microsecond), a page for
    memory."""
    unit = unit_of(metric)
    return {"count": 1.0, "ms": 0.001, "mib": PAGE_MIB, "bytes": 1.0,
            "instructions": 1.0}.get(unit, 0.0)


def _row(table: dict[int, Any], n: int) -> dict:
    keys = [k for k in sorted(table) if k <= n]
    return table[keys[-1]] if keys else table[min(table)]


def robust_sigma(values: list[float], resolution: float = 0.0) -> float:
    """sigma = max(1.4826 * MAD, range / d2(n), resolution). MAD alone is 0
    when more than half the runs tie, which collapsed the floor to nothing."""
    med = statistics.median(values)
    mad = 1.4826 * statistics.median([abs(v - med) for v in values])
    spread = (max(values) - min(values)) / _row(D2, len(values)) if len(values) > 1 else 0.0
    return max(mad, spread, resolution)


def mad_sigma(values: list[float]) -> float:
    med = statistics.median(values)
    return 1.4826 * statistics.median([abs(v - med) for v in values])


def p_from_table(stat: float, row: dict[float, float]) -> float:
    """p-value of `stat` against a {alpha: critical value} row, log-linear
    between grid points; at most the smallest tabulated alpha above the grid."""
    points = sorted((crit, a) for a, crit in row.items())
    if stat <= 0:
        return 1.0
    prev_c, prev_a = 0.0, 1.0
    for crit, a in points:
        if stat <= crit:
            frac = (stat - prev_c) / (crit - prev_c) if crit > prev_c else 1.0
            return math.exp(math.log(prev_a) + frac * (math.log(a) - math.log(prev_a)))
        prev_c, prev_a = crit, a
    return points[-1][1]


def holm(pvalues: dict[str, float]) -> dict[str, float]:
    """Holm-Bonferroni adjusted p-values (family-wise error control)."""
    order = sorted(pvalues, key=pvalues.get)
    m, running, out = len(order), 0.0, {}
    for i, name in enumerate(order):
        running = max(running, min(1.0, (m - i) * pvalues[name]))
        out[name] = running
    return out


class ConfigError(ValueError):
    pass


def is_wall(metric: str) -> bool:
    """Wall-clock host timings: reported, labelled noisy, never decide."""
    return metric.endswith("wall_ms")


# ── configuration ────────────────────────────────────────────────────────────

def validate_groups(groups: Any) -> dict[str, dict[str, Any]]:
    """Normalize slice groups.

    A slice entry is a name, a glob pattern (`script_*`), or
    `{"name": ..., "timer_driven": bool}`. A group's `timer_driven` is the
    default for its slices; a per-slice value overrides it.
    """
    if not isinstance(groups, dict) or not groups:
        raise ConfigError("slice groups must be a non-empty JSON object")
    out: dict[str, dict[str, Any]] = {}
    seen: dict[str, str] = {}
    for gname, spec in groups.items():
        if not NAME_RE.match(str(gname)):
            raise ConfigError(f"bad group name: {gname!r}")
        if isinstance(spec, list):
            spec = {"slices": spec}
        if not isinstance(spec, dict):
            raise ConfigError(f"group {gname!r} must be an object or a list of slice names")
        default_timer = bool(spec.get("timer_driven", False))
        slices: list[str] = []
        timer: list[str] = []
        for item in spec.get("slices", []):
            if isinstance(item, dict):
                name, is_timer = item.get("name"), bool(item.get("timer_driven", default_timer))
            else:
                name, is_timer = item, default_timer
            if not isinstance(name, str) or not PATTERN_RE.match(name):
                raise ConfigError(f"bad slice name in group {gname!r}: {name!r}")
            if name in seen and seen[name] != gname:
                raise ConfigError(f"slice {name!r} is in both {seen[name]!r} and {gname!r}")
            seen[name] = gname
            if name not in slices:
                slices.append(name)
                if is_timer:
                    timer.append(name)
        counters = list(spec.get("counters", []))
        for name in counters:
            if not isinstance(name, str) or not NAME_RE.match(name):
                raise ConfigError(f"bad counter name in group {gname!r}: {name!r}")
        out[gname] = {"editor": bool(spec.get("editor", False)),
                      "timer_driven": default_timer, "slices": slices,
                      "timer_driven_slices": timer,
                      "counters": list(dict.fromkeys(counters))}
    return out


def is_pattern(name: str) -> bool:
    return any(ch in name for ch in "*?")


def owner_of(groups: dict[str, dict[str, Any]], name: str) -> tuple[str, str] | None:
    """(group, configured entry) a concrete slice name belongs to: an exact
    entry wins over a pattern; None when nothing names it."""
    for gname, spec in groups.items():
        if name in spec["slices"]:
            return gname, name
    for gname, spec in groups.items():
        for entry in spec["slices"]:
            if is_pattern(entry) and fnmatch.fnmatchcase(name, entry):
                return gname, entry
    return None


def is_timer_driven(groups: dict[str, dict[str, Any]], name: str) -> bool:
    owner = owner_of(groups, name)
    return bool(owner) and owner[1] in groups[owner[0]]["timer_driven_slices"]


def load_groups(path: str | None, additions: Iterable[str] = ()) -> dict[str, dict[str, Any]]:
    groups: Any = copy.deepcopy(DEFAULT_SLICE_GROUPS)
    if path:
        try:
            groups = json.loads(Path(path).read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            raise ConfigError(f"cannot read --slice-groups {path}: {exc}") from exc
    groups = validate_groups(groups)
    for spec in groups.values():  # back to the input shape so a re-validate keeps overrides
        spec["slices"] = [{"name": n, "timer_driven": n in spec["timer_driven_slices"]}
                          for n in spec["slices"]]
    for item in additions:
        gname, sep, name = item.partition(":")
        if not sep or not name:
            raise ConfigError(f"--add-slice wants GROUP:NAME or GROUP:counter=NAME, got {item!r}")
        kind = "slices"
        if name.startswith("counter="):
            kind, name = "counters", name[len("counter="):]
        groups.setdefault(gname, {"editor": False, "timer_driven": False,
                                  "slices": [], "counters": []})
        groups[gname][kind].append(name)
        groups[gname].pop("timer_driven_slices", None)
    return validate_groups(groups)


def load_expectations(fmt: str, names: Iterable[str], path: str | None,
                      use_default: bool, groups: dict[str, dict[str, Any]]) -> dict[str, list[str]]:
    """Required slices per scenario (`cold`, `warm`, `session`).

    A file is `{"cold": [...], "warm": [...], "session": [...]}` or a plain
    list (meaning `session`: anywhere in the capture). `--expect NAME` adds to
    `session`. Every expected name must belong to a slice group, or the
    capture would never query it.
    """
    exp: dict[str, list[str]] = {"cold": [], "warm": [], "session": []}
    if use_default:
        for scen in ("session", "cold", "warm"):
            exp[scen].extend(DEFAULT_EXPECT.get(fmt, []))
    if path:
        try:
            doc = json.loads(Path(path).read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            raise ConfigError(f"cannot read --expect-file {path}: {exc}") from exc
        if isinstance(doc, list):
            doc = {"session": doc}
        if not isinstance(doc, dict) or set(doc) - set(exp):
            raise ConfigError("--expect-file must be a list or an object keyed cold/warm/session")
        for key, value in doc.items():
            exp[key].extend(value)
    exp["session"].extend(names)
    for key, value in exp.items():
        for name in value:
            if owner_of(groups, name) is None and not any(
                    name in g["slices"] for g in groups.values()):
                raise ConfigError(f"expected slice {name!r} is in no slice group; "
                                  "add it with --add-slice GROUP:NAME")
        exp[key] = list(dict.fromkeys(value))
    return exp


# ── trace_processor SQL ──────────────────────────────────────────────────────

def _sql_list(names: Iterable[str]) -> str:
    quoted = ["'" + n.replace("'", "''") + "'" for n in names]
    return "(" + ", ".join(quoted) + ")" if quoted else "('')"


def build_query(groups: dict[str, dict[str, Any]]) -> str:
    """One marker row per slice instance plus counter and integrity rows.

    Aggregation happens in Python so it is testable without trace_processor.
    `self` is the slice's duration minus its direct children's (descendant
    self-time), all wall clock. `dur = -1` marks a slice that never ended (the
    capture flushed inside it); it is reported as incomplete, never folded
    into a total.
    """
    exact = [s for g in groups.values() for s in g["slices"] if not is_pattern(s)]
    globs = [s for g in groups.values() for s in g["slices"] if is_pattern(s)]
    glob_sql = "".join(" OR s.name GLOB '" + p.replace("'", "''") + "'" for p in globs)
    counters = [c for g in groups.values() for c in g["counters"]]
    counter_names = counters + [c + " value" for c in counters]
    return f"""
SELECT '{MARKER}|slice|' || s.name || '|' || s.ts || '|' || s.dur || '|'
  || CASE WHEN s.dur < 0 THEN -1 ELSE s.dur - COALESCE(cs.d, 0) END
FROM slice s
LEFT JOIN (SELECT parent_id, SUM(dur) AS d FROM slice
           WHERE dur >= 0 AND parent_id IS NOT NULL GROUP BY parent_id) cs
  ON cs.parent_id = s.id
WHERE s.name IN {_sql_list(exact)}{glob_sql}
UNION ALL
SELECT '{MARKER}|counter|' || ct.name || '|' || c.ts || '|' || c.value
FROM counter c JOIN counter_track ct ON c.track_id = ct.id
WHERE ct.name IN {_sql_list(counter_names)}
UNION ALL
SELECT '{MARKER}|stat|' || name || '|' || value FROM stats
WHERE name IN {_sql_list(INTEGRITY_STATS)} AND value != 0;
"""


def parse_rows(output: str):
    """(slices[(name, ts, dur, self)], counters[(name, ts, value)], stats)."""
    slices: list[tuple[str, int, int, int]] = []
    counters: list[tuple[str, int, float]] = []
    stats: dict[str, int] = {}
    for raw in output.splitlines():
        line = raw.strip().strip('"')
        if not line.startswith(MARKER + "|"):
            continue
        parts = line.split("|")
        kind = parts[1]
        if kind == "slice" and len(parts) == 6:
            slices.append((parts[2], int(float(parts[3])), int(float(parts[4])),
                           int(float(parts[5]))))
        elif kind == "counter" and len(parts) == 5:
            name = parts[2][:-len(" value")] if parts[2].endswith(" value") else parts[2]
            counters.append((name, int(float(parts[3])), float(parts[4])))
        elif kind == "stat" and len(parts) == 4:
            stats[parts[2]] = int(float(parts[3]))
        else:
            raise ValueError(f"malformed trace_processor row: {line}")
    return slices, counters, stats


def run_trace_processor(processor: list[str], trace: Path, query: str,
                        timeout: float = 120.0) -> str:
    result = subprocess.run([*processor, "--query-string", query, str(trace)],
                            capture_output=True, text=True, encoding="utf-8", timeout=timeout, check=False)
    if result.returncode != 0:
        tail = result.stderr.strip().splitlines()[-3:]
        raise RuntimeError(f"trace_processor exited {result.returncode}: {' | '.join(tail)}")
    return result.stdout


# ── aggregation ──────────────────────────────────────────────────────────────

def percentile(values: list[float], q: float) -> float:
    """Nearest-rank percentile (the rule tools/scripts/trace_frame_cost.py uses)."""
    ordered = sorted(values)
    rank = max(1, math.ceil(q / 100.0 * len(ordered)))
    return ordered[min(rank, len(ordered)) - 1]


def warm_boundary(slices, groups) -> int | None:
    """Trace timestamp where the second (warm) instance starts.

    The capture keeps the first instance alive while a second one is
    inserted, so the adapter's lifecycle spans fire twice. The boundary is the
    second occurrence of the earliest lifecycle span. None when the lifecycle
    spans did not fire twice (the split is then unavailable, never guessed).
    """
    lifecycle = set(groups.get("lifecycle", {}).get("slices", []))
    rows = sorted((ts, name) for name, ts, dur, _ in slices if name in lifecycle and dur >= 0)
    if not rows:
        return None
    first = rows[0][1]
    hits = [ts for ts, name in rows if name == first]
    return hits[1] if len(hits) >= 2 else None


def _slice_stats(rows: list[tuple[int, int]]) -> dict[str, Any]:
    ms = [d / 1e6 for d, _ in rows]
    self_ms = [s / 1e6 for _, s in rows]
    return {"status": "ok", "count": len(rows), "total_wall_ms": round(sum(ms), 4),
            "self_wall_ms": round(sum(self_ms), 4), "p50_wall_ms": round(percentile(ms, 50), 4),
            "p95_wall_ms": round(percentile(ms, 95), 4), "max_wall_ms": round(max(ms), 4)}


EMPTY_STATS = {"count": None, "total_wall_ms": None, "self_wall_ms": None,
               "p50_wall_ms": None, "p95_wall_ms": None, "max_wall_ms": None}


def aggregate_trace(groups, slices, counters, stats, *, editor_measured: bool,
                    editor_reason: str = "", expectations: dict[str, list[str]] | None = None,
                    ) -> dict[str, Any]:
    """Per scenario (`session`, and `cold`/`warm` when the split is known),
    per named slice: count and wall totals. Zero instances is `not_observed`
    with null values (not covered, never zero cost). An editor-group slice
    while the editor could not be measured is `inconclusive`."""
    boundary = warm_boundary(slices, groups)
    buckets: dict[str, dict[str, list[tuple[int, int]]]] = {"session": {}, "cold": {}, "warm": {}}
    incomplete: dict[str, int] = {}
    for name, ts, dur, self_dur in slices:
        if dur < 0:
            incomplete[name] = incomplete.get(name, 0) + 1
            continue
        buckets["session"].setdefault(name, []).append((dur, self_dur))
        if boundary is not None:
            key = "cold" if ts < boundary else "warm"
            buckets[key].setdefault(name, []).append((dur, self_dur))

    # Concrete names: every exact entry, plus each observed name a pattern
    # matched; a pattern that matched nothing is reported under its own text.
    observed = sorted({name for name, *_ in slices})
    concrete: list[tuple[str, str, str]] = []
    for gname, spec in groups.items():
        for entry_name in spec["slices"]:
            if not is_pattern(entry_name):
                concrete.append((gname, entry_name, entry_name))
                continue
            hits = [n for n in observed if fnmatch.fnmatchcase(n, entry_name)
                    and owner_of(groups, n) == (gname, entry_name)]
            concrete.extend((gname, n, entry_name) for n in hits)
            if not hits:
                concrete.append((gname, entry_name, entry_name))
    scenarios: dict[str, Any] = {}
    for scen in ("session", "cold", "warm"):
        if scen != "session" and boundary is None:
            scenarios[scen] = {"status": "unsplit",
                               "reason": "lifecycle spans did not fire twice, so cold and "
                                         "warm cannot be told apart"}
            continue
        out: dict[str, Any] = {}
        for gname, name, pattern in concrete:
            spec = groups[gname]
            rows = buckets[scen].get(name, [])
            entry: dict[str, Any] = {"group": gname,
                                     "timer_driven": is_timer_driven(groups, name)}
            if pattern != name:
                entry["pattern"] = pattern
            if spec["editor"] and not editor_measured:
                entry.update(status="inconclusive", reason=editor_reason or "editor not measured",
                             **EMPTY_STATS)
            elif not rows:
                entry.update(status="not_observed", **{**EMPTY_STATS, "count": 0})
            else:
                entry.update(_slice_stats(rows))
            if scen == "session":
                entry["incomplete"] = incomplete.get(name, 0)
            out[name] = entry
        scenarios[scen] = {"status": "ok", "slices": out}

    out_counters: dict[str, Any] = {}
    for gname, spec in groups.items():
        for name in spec["counters"]:
            values = [v for n, _ts, v in sorted(counters, key=lambda r: r[1]) if n == name]
            out_counters[name] = ({"group": gname, "status": "ok", "count": len(values),
                                   "max": max(values), "last": values[-1]} if values else
                                  {"group": gname, "status": "not_observed", "count": 0,
                                   "max": None, "last": None})
    truncated = {k: v for k, v in stats.items() if v}
    result = {"scenarios": scenarios, "counters": out_counters,
              "integrity": {"truncated": bool(truncated), "stats": truncated}}
    result["expectations"] = check_expectations(result, groups, expectations or {},
                                                editor_measured=editor_measured)
    return result


def check_expectations(trace: dict[str, Any], groups, expectations: dict[str, list[str]], *,
                       editor_measured: bool) -> dict[str, Any]:
    editor_slices = {s for g in groups.values() if g["editor"] for s in g["slices"]}

    def in_editor_group(name: str) -> bool:
        owner = owner_of(groups, name)
        return name in editor_slices or (owner is not None and groups[owner[0]]["editor"])
    missing: list[str] = []
    unverifiable: list[str] = []
    for scen, names in expectations.items():
        for name in names:
            if in_editor_group(name) and not editor_measured:
                unverifiable.append(f"{scen}:{name}")
                continue
            block = trace["scenarios"].get(scen, {})
            if block.get("status") != "ok":
                unverifiable.append(f"{scen}:{name}")
                continue
            hits = [e for n, e in block["slices"].items()
                    if n == name or (is_pattern(name) and fnmatch.fnmatchcase(n, name))]
            if not any(e.get("status") == "ok" for e in hits):
                missing.append(f"{scen}:{name}")
    return {"required": expectations, "missing": missing, "unverifiable": unverifiable,
            "status": "fail" if missing else ("inconclusive" if unverifiable else "ok")}


# ── flattening ───────────────────────────────────────────────────────────────

def _flatten_process(prefix: str, run: dict[str, Any], flat: dict[str, float]) -> None:
    for scen in SCENARIOS:
        block = (run.get("scenarios") or {}).get(scen) or {}
        for key in ("instantiate_wall_ms", "editor_open_wall_ms", "load_cpu_ms",
                    "editor_cpu_ms"):
            if block.get(key) is not None:
                flat[f"{prefix}.{scen}.{key}"] = float(block[key])
        for phase in ("after_load", "after_editor"):
            mem = block.get(phase) or {}
            if mem.get("status") == "ok":
                # footprint_peak is reported, never decided: it carries REAPER's
                # own start-up transient (a 392 MiB A/A floor on a 745 MiB median).
                for key in ("rss_peak_mib", "rss_steady_mib"):
                    if mem.get(key) is not None:
                        flat[f"{prefix}.{scen}.{phase}.{key}"] = float(mem[key])
    idle = (run.get("process") or {}).get("idle") or {}
    if idle.get("status") == "ok":
        flat[f"{prefix}.idle.cpu_ms"] = float(idle["cpu_ms"])
        if idle.get("rss_steady_mib") is not None:
            flat[f"{prefix}.idle.rss_steady_mib"] = float(idle["rss_steady_mib"])
        if idle.get("instructions") is not None:
            flat[f"{prefix}.idle.instructions"] = float(idle["instructions"])
    bundle = run.get("bundle") or {}
    if bundle.get("bytes") is not None:
        flat[f"{prefix}.bundle.bytes"] = float(bundle["bytes"])


def _flatten_trace(run: dict[str, Any], flat: dict[str, float]) -> None:
    trace = run.get("trace") or {}
    if trace.get("status") != "ok" or trace.get("integrity", {}).get("truncated"):
        return
    for scen, block in trace.get("scenarios", {}).items():
        if block.get("status") != "ok":
            continue
        for name, s in block["slices"].items():
            if s["status"] == "ok":
                flat[f"trace.{scen}.slice.{name}.count"] = float(s["count"])
                flat[f"trace.{scen}.slice.{name}.total_ms"] = float(s["total_wall_ms"])
                flat[f"trace.{scen}.slice.{name}.self_ms"] = float(s["self_wall_ms"])
            elif s["status"] == "not_observed":
                flat[f"trace.{scen}.slice.{name}.count"] = 0.0
    for name, c in trace.get("counters", {}).items():
        if c.get("status") == "ok":
            flat[f"trace.counter.{name}.max"] = float(c["max"])
    frames = trace.get("frames") or {}
    if frames.get("status") == "ok":
        flat["trace.frames.count"] = float(frames["frames"])
        flat["trace.frames.p95_ms"] = float(frames["frame_ms"]["p95"])
        flat["trace.frames.layout_frames.count"] = float(frames["layout_frames"])
        flat["trace.frames.repaint_frames.count"] = float(frames["repaint_frames"])


def flatten_round(ship: dict[str, Any] | None, trace: dict[str, Any] | None) -> dict[str, float]:
    """The metrics of one round of one build, `name -> number`. Absent or
    inconclusive values are left out, never zero-filled."""
    flat: dict[str, float] = {}
    if ship and ship.get("status") != "fail":
        _flatten_process("ship", ship, flat)
    if trace and trace.get("status") != "fail":
        _flatten_process("traced", trace, flat)
        _flatten_trace(trace, flat)
    return flat


def unit_of(metric: str) -> str:
    if metric.endswith(".count"):
        return "count"
    if metric.endswith("_ms"):
        return "ms"
    if metric.endswith("_mib"):
        return "mib"
    if metric.endswith(".bytes"):
        return "bytes"
    if metric.endswith(".instructions"):
        return "instructions"
    return "value"


# ── A/A comparison ───────────────────────────────────────────────────────────

def summarize(values: list[float]) -> dict[str, float]:
    return {"n": len(values), "median": statistics.median(values),
            "min": min(values), "max": max(values)}


def _is_slice_count(name: str) -> bool:
    return name.startswith("trace.") and ".slice." in name and name.endswith(".count")


def _matches(name: str, globs: Iterable[str]) -> bool:
    return any(fnmatch.fnmatchcase(name, g) for g in globs)


def _slice_of(metric: str) -> str:
    return metric.split(".slice.", 1)[1].rsplit(".", 1)[0] if ".slice." in metric else ""


def compare(baseline: list[dict[str, float]], candidate: list[dict[str, float]], *,
            mode: str = "compare", alpha: float = 0.05, floor_multiplier: float = 1.0,
            min_runs: int = MIN_RUNS, min_count_runs: int = MIN_COUNT_RUNS,
            decide: Iterable[str] = (), allow_presence_change: Iterable[str] = (),
            expected_slices: Iterable[str] = (),
            timer_driven=None) -> dict[str, Any]:
    """Decide which metrics moved, with the floor read from the baseline only.

    Counts (`*.count`), exact rules with no distribution assumed: an
    event-driven slice count (repeatable by construction) flags when the
    candidate median leaves the baseline's min..max at all; a timer-driven
    count (frames, paints, `trace.frames.*`; `timer_driven(slice)` decides)
    flags only when it leaves min..max by more than one step.

    Everything else needs `min_runs` (5) runs per side, else it is
    `insufficient_runs` (inconclusive). sigma = robust_sigma(baseline) =
    max(1.4826*MAD, range/d2(n), resolution); SE = 1.2533 * sigma *
    sqrt(1/nB + 1/nC); T = |median(C) - median(B)| / SE. Three tests, each
    with a p-value from the seeded null tables and a Holm-Bonferroni
    correction across the deciding metrics, so the family-wise false-flag
    rate is alpha per test family:
      * shift:  T (a regression or improvement),
      * spread: sigma(C) / sigma(B) (the candidate got noisier),
      * tail:   candidate runs above max(B) + 3 sigma (a few runs got much
        worse while the median held).
    A shift past the corrected threshold is flagged; spread or tail growth
    makes the verdict at least inconclusive. Raw and adjusted p-values are
    both reported.

    Requested but not measured never passes. A slice present on one side only
    is `presence_changed`: a fail when the slice vanished (or appeared and is
    expected), provided the present side had it in most rounds; otherwise
    inconclusive. Metrics outside `decide`, and slices matching
    `allow_presence_change`, are reported but never decide.
    """
    if not 0 < alpha < 1:
        raise ConfigError("alpha must be between 0 and 1")
    decide, allow = list(decide), list(allow_presence_change)
    expected = set(expected_slices)
    names = sorted(set().union(*baseline, *candidate)) if (baseline or candidate) else []
    metrics: dict[str, Any] = {}
    lists: dict[str, list[str]] = {k: [] for k in (
        "presence_fail", "presence_inconclusive", "one_sided", "insufficient_runs")}
    shift_p: dict[str, float] = {}
    spread_p: dict[str, float] = {}
    tail_p: dict[str, float] = {}
    for name in names:
        b = [r[name] for r in baseline if name in r]
        c = [r[name] for r in candidate if name in r]
        decides = not is_wall(name) and (not decide or _matches(name, decide))
        unit, res = unit_of(name), resolution_of(name)
        entry: dict[str, Any] = {"unit": unit, "resolution": res, "decides": decides,
                                 "wall_noisy": is_wall(name), "flagged": False,
                                 "baseline": summarize(b) if b else None,
                                 "candidate": summarize(c) if c else None}
        metrics[name] = entry
        if _is_slice_count(name) and b and c and (any(b) != any(c)):
            present = b if any(b) else c
            majority = sum(1 for v in present if v > 0) > len(present) / 2
            direction = "vanished" if any(b) else "appeared"
            entry.update(status="presence_changed", direction=direction,
                         present_rounds=sum(1 for v in present if v > 0),
                         present_side_runs=len(present))
            if not decides or _matches(name, allow):
                entry["decides"] = False
            elif not majority:
                entry["outcome"] = "inconclusive"
                lists["presence_inconclusive"].append(name)
            elif direction == "vanished" or _slice_of(name) in expected:
                entry.update(outcome="fail", flagged=True)
                lists["presence_fail"].append(name)
            else:
                entry["outcome"] = "inconclusive"
                lists["presence_inconclusive"].append(name)
            continue
        if unit == "count" and b and c and not any(b) and not any(c):
            entry.update(status="absent_both", decides=False)
            continue
        if not b or not c:
            entry["status"] = "one_sided"
            if decides:
                lists["one_sided"].append(name)
            continue
        need = min_count_runs if unit == "count" else min_runs
        if len(b) < need or len(c) < need:
            entry.update(status="insufficient_runs", runs_needed=need)
            if decides:
                lists["insufficient_runs"].append(name)
            continue
        med_b, med_c = entry["baseline"]["median"], entry["candidate"]["median"]
        delta = med_c - med_b
        entry.update(status="compared", delta=delta,
                     delta_pct=(100.0 * delta / med_b) if med_b else None)
        if unit == "count":
            slice_name = _slice_of(name)
            is_timer = name.startswith("trace.frames.") or bool(
                slice_name and timer_driven and timer_driven(slice_name))
            step = res if is_timer else 0.0
            lo, hi = min(b) - step, max(b) + step
            moved = med_c > hi or med_c < lo
            entry.update(rule=("timer-driven count outside baseline min..max by more than "
                               "one step") if is_timer else
                         "event-driven count outside baseline min..max",
                         noise_floor=(max(b) - min(b)) + res, flagged=bool(moved and decides),
                         direction=("regression" if delta > 0 else "improvement") if moved
                         else "within_noise")
            continue
        n = min(len(b), len(c))
        sigma_b, sigma_c = robust_sigma(b, res), robust_sigma(c, res)
        se = 1.2533 * sigma_b * math.sqrt(1 / len(b) + 1 / len(c)) * floor_multiplier
        t_stat = abs(delta) / se if se > 0 else float("inf")
        p_shift = p_from_table(t_stat, _row(NULL_T, n))
        p_spread = p_from_table(sigma_c / sigma_b if sigma_b > 0 else float("inf"),
                                _row(NULL_SPREAD, n))
        tail = sum(1 for v in c if v > max(b) + 3 * sigma_b)
        tail_row = _row(NULL_TAIL, n)
        p_tail = 1.0 if tail == 0 else tail_row[min(tail, max(tail_row))]
        row = _row(NULL_T, n)
        alphas = sorted(row)
        p_crit = min(alphas, key=lambda a: abs(a - alpha))
        crit = row[p_crit]
        entry.update(rule="median shift against a baseline-only floor",
                     sigma_baseline=sigma_b, sigma_candidate=sigma_c, standard_error=se,
                     t=t_stat, p_value=p_shift, spread_p_value=p_spread,
                     tail_runs=tail, tail_p_value=p_tail,
                     noise_floor=crit * se, noise_floor_alpha=p_crit)
        if decides:
            shift_p[name], spread_p[name], tail_p[name] = p_shift, p_spread, p_tail
    adj_shift, adj_spread, adj_tail = holm(shift_p), holm(spread_p), holm(tail_p)
    flagged_raw: list[str] = []
    spread: list[str] = []
    tails: list[str] = []
    for name, p_adj in adj_shift.items():
        e = metrics[name]
        e.update(p_adjusted=p_adj, spread_p_adjusted=adj_spread[name],
                 tail_p_adjusted=adj_tail[name], flagged_raw=e["p_value"] < alpha,
                 flagged=p_adj < alpha, spread_growth=adj_spread[name] < alpha,
                 tail_growth=adj_tail[name] < alpha)
        e["direction"] = (("regression" if e["delta"] > 0 else "improvement")
                          if e["flagged"] else "within_noise")
        if e["flagged_raw"]:
            flagged_raw.append(name)
        if e["spread_growth"]:
            spread.append(name)
        if e["tail_growth"]:
            tails.append(name)
    flagged = [m for m, e in metrics.items() if e.get("flagged")
               and e.get("status") == "compared"]
    regressions = [m for m in flagged if metrics[m]["direction"] == "regression"]
    compared = [m for m, e in metrics.items() if e.get("status") == "compared" and e["decides"]]
    if lists["presence_fail"]:
        verdict = "fail"
    elif regressions:
        verdict = "regression"
    elif (lists["one_sided"] or lists["insufficient_runs"] or lists["presence_inconclusive"]
          or spread or tails or not compared):
        verdict = "inconclusive"
    elif flagged:
        verdict = "changed"
    else:
        verdict = "within_noise"
    return {"mode": mode, "alpha": alpha, "floor_multiplier": floor_multiplier,
            "min_runs": min_runs, "min_count_runs": min_count_runs,
            "decide": decide or ["all non-wall metrics"], "allow_presence_change": allow,
            "correction": "Holm-Bonferroni across deciding metrics, per test family",
            "noise_floor_rule": "SE = 1.2533 * max(1.4826*MAD, range/d2, resolution) of the "
                                "baseline * sqrt(1/nB + 1/nC); p from seeded null tables",
            "p_valued_metrics": len(shift_p),
            "expected_raw_false_flags": round(alpha * len(shift_p), 2),
            "metrics": metrics, "flagged": flagged, "flagged_raw": flagged_raw,
            "regressions": regressions, "presence_changed": lists["presence_fail"],
            "presence_inconclusive": lists["presence_inconclusive"],
            "one_sided": lists["one_sided"], "insufficient_runs": lists["insufficient_runs"],
            "spread_growth": spread, "tail_growth": tails, "verdict": verdict}


def observer_effect(ship: list[dict[str, Any]], traced: list[dict[str, Any]]) -> dict[str, Any]:
    """What compiling tracing in costs: the same metric, shipping (OFF) bundle
    against traced (ON) bundle of the same build, medians over the rounds."""
    out: dict[str, Any] = {}
    keys = ("cold.instantiate_wall_ms", "cold.load_cpu_ms", "warm.instantiate_wall_ms",
            "warm.load_cpu_ms", "idle.cpu_ms", "idle.rss_steady_mib",
            "cold.after_load.rss_steady_mib", "bundle.bytes")
    for key in keys:
        off = [r[f"ship.{key}"] for r in ship if f"ship.{key}" in r]
        on = [r[f"traced.{key}"] for r in traced if f"traced.{key}" in r]
        if not off or not on:
            out[key] = {"status": "unavailable"}
            continue
        m_off, m_on = statistics.median(off), statistics.median(on)
        out[key] = {"status": "ok", "off_median": m_off, "on_median": m_on,
                    "delta": m_on - m_off,
                    "delta_pct": (100.0 * (m_on - m_off) / m_off) if m_off else None,
                    "wall_noisy": is_wall(key)}
    return out


def quality_report(groups: dict[str, dict[str, Any]],
                   label_rounds: dict[str, list[dict[str, float]]],
                   comparison: dict[str, Any] | None, *, editor_requested: bool = False,
                   frame_span: str = "plugin_editor_frame") -> dict[str, Any]:
    """Quality invariants, checked rather than merely reported.

    * Event-driven slice counts (slices not marked `timer_driven`) must be
      IDENTICAL across every round of a build.
    * Timer-driven counts only have to stay within the floor between builds.
    * Frame, repaint and present counts are quality, not cost: one that moved
      past the floor, or vanished, makes `ok` false.
    * With the editor requested, frame and repaint counts must be measured in
      every round of every build; otherwise `ok` is null (not checked), which
      the harness turns into an INCONCLUSIVE verdict.
    """
    quality_names = set(QUALITY_SLICES) | {frame_span}
    builds: dict[str, Any] = {}
    ok: bool | None = True
    reasons: list[str] = []
    for label, rounds in label_rounds.items():
        count_keys = sorted({k for r in rounds for k in r if _is_slice_count(k)})
        event_nd, timer_nd = [], []
        for key in count_keys:
            # A round that lost the metric (a truncated trace, a failed
            # launch) is already inconclusive; it is not a determinism failure.
            if len({r[key] for r in rounds if key in r}) <= 1:
                continue
            name = key.split(".slice.", 1)[1][:-len(".count")]
            (timer_nd if is_timer_driven(groups, name) else event_nd).append(key)
        if event_nd:
            ok = False
            reasons.append(f"{label}: event-driven counts varied across rounds")
        frames = [r.get("trace.frames.count") for r in rounds]
        repaints = [r.get(f"trace.session.slice.{QUALITY_SLICES[0]}.count") for r in rounds]
        builds[label] = {"frame_counts": frames, "repaint_counts": repaints,
                         "event_driven_counts_deterministic": not event_nd,
                         "event_driven_nondeterministic": event_nd,
                         "timer_driven_varying": timer_nd}
        if editor_requested and (not rounds or any(f is None for f in frames)
                                 or any(r is None for r in repaints)):
            reasons.append(f"{label}: editor requested but frame or repaint counts were not "
                           "measured in every round")
            if ok is not False:
                ok = None
    moved: list[str] = []
    if comparison:
        for name, m in comparison["metrics"].items():
            quality_metric = (name.startswith("trace.frames.") and name.endswith("count")) or (
                _is_slice_count(name) and name.split(".slice.", 1)[1][:-len(".count")]
                in quality_names)
            # Quality is checked whether or not the metric decides.
            shifted = m.get("status") == "compared" and m.get("direction") in (
                "regression", "improvement")
            vanished = (m.get("status") == "presence_changed" and m.get("direction") == "vanished"
                        and not _matches(name, comparison.get("allow_presence_change", [])))
            if quality_metric and (shifted or vanished):
                moved.append(name)
    if moved:
        ok = False
        reasons.append("quality counts moved: " + ", ".join(moved))
    return {"ok": ok, "reasons": reasons, "builds": builds, "quality_counts_moved": moved,
            "visual_parity": "not_checked", "audio_parity": "not_checked",
            "rules": {"event_driven": "identical counts across rounds",
                      "timer_driven": "within the noise floor between builds",
                      "editor": "frame and repaint counts required in every round"},
            "note": "Frame, repaint and present counts are quality, not cost: fewer frames "
                    "is not a speedup. No param-to-pixel latency is claimed."}


def bundle_sdk_ref(build_info: dict[str, Any] | None) -> dict[str, Any] | None:
    """The Pulp SDK and product source a bundle was built from
    (pulp-build-info.json): SDK version, SDK source sha and dirty bit, and the
    product's own source sha and dirty bit."""
    if not isinstance(build_info, dict):
        return None
    sdk = build_info.get("pulp_sdk") or {}
    pins = ((build_info.get("runtime_pins") or {}).get("pulp")) or {}
    product = build_info.get("product") or {}
    version = sdk.get("version") or pins.get("sdk_version")
    sha = sdk.get("source_git_sha") or pins.get("source_git_sha")
    if not version and not sha:
        return None
    return {"version": version, "source_git_sha": sha,
            "dirty": bool(pins.get("source_git_dirty")),
            "product_source_git_sha": product.get("source_git_sha"),
            "product_dirty": bool(product.get("source_git_dirty")),
            "provenance_kind": sdk.get("provenance_kind")}


def sdk_refs_match(a: dict[str, Any] | None, b: dict[str, Any] | None) -> tuple[bool, str]:
    """An ON/OFF pair is comparable only when both bundles pin the same code:
    same SDK version and source sha (a version alone does not pin code), same
    product source sha, and neither tree dirty."""
    if a is None or b is None:
        return False, "a bundle carries no pulp-build-info.json SDK ref, so the pair is unverifiable"
    if not a.get("source_git_sha") or not b.get("source_git_sha"):
        return False, ("a bundle names no SDK source sha; a version alone does not pin the code, "
                       "so the pair is unverifiable")
    if a.get("dirty") or b.get("dirty") or a.get("product_dirty") or b.get("product_dirty"):
        return False, "a bundle was built from a dirty tree; its ref does not pin the code"
    for key in ("version", "source_git_sha", "product_source_git_sha"):
        if a.get(key) != b.get(key):
            return False, f"{key} differs: traced={a.get(key)} ship={b.get(key)}"
    return True, "same SDK ref"


# ── privacy and host facts ───────────────────────────────────────────────────

VOLUME_RE = re.compile(r"/Volumes/[^/\s\"']+")


def redact(value: Any, home: str | None = None) -> Any:
    """Replace $HOME with `~` and a `/Volumes/<name>` prefix with
    `/Volumes/<volume>` in every string, recursively."""
    home = home if home is not None else os.path.expanduser("~")
    if isinstance(value, dict):
        return {k: redact(v, home) for k, v in value.items()}
    if isinstance(value, list):
        return [redact(v, home) for v in value]
    if isinstance(value, str):
        if home and home != "/":
            value = value.replace(home, "~")
        return VOLUME_RE.sub("/Volumes/<volume>", value)
    return value


def parse_uptime(text: str) -> list[float] | None:
    """Load averages (1, 5, 15 min) from `uptime` output, or None."""
    m = re.search(r"load averages?:\s*([\d.]+),?\s+([\d.]+),?\s+([\d.]+)", text)
    return [float(m.group(i)) for i in (1, 2, 3)] if m else None


# ── bench_diff interop ───────────────────────────────────────────────────────

def bench_sections(title: str, rounds: list[dict[str, float]]) -> dict[str, Any]:
    """A `pulp-bench-sections/1` document (tools/scripts/bench_diff.py) of one
    build's medians, so two of them render as a before/after table."""
    medians: dict[str, float] = {}
    for name in sorted(set().union(*rounds)) if rounds else []:
        values = [r[name] for r in rounds if name in r]
        if values and not is_wall(name):
            medians[name] = statistics.median(values)
    by_unit: dict[str, dict[str, float]] = {}
    for name, value in medians.items():
        by_unit.setdefault(unit_of(name), {})[name] = value
    titles = {"count": "Slice and frame counts", "ms": "CPU and slice wall time (ms)",
              "mib": "Memory (MiB)", "bytes": "Bundle size (bytes)",
              "instructions": "Idle instructions", "value": "Other"}
    return {"schema": "pulp-bench-sections/1", "title": title,
            "sections": [{"title": titles[u], "unit": u, "lower_is_better": True,
                          "higher_is_better_keys": [], "values": vals}
                         for u, vals in by_unit.items()]}


# ── human summary ────────────────────────────────────────────────────────────

def _fmt(v: float | None) -> str:
    if v is None:
        return "-"
    return f"{v:.3f}" if abs(v) < 100 else f"{v:.0f}"


def human_summary(doc: dict[str, Any], limit: int = 40) -> str:
    lines = [f"{doc['schema']}  mode={doc['mode']}  verdict={doc.get('verdict')}"]
    host = doc.get("host", {})
    lines.append(f"host load (1/5/15 min) before={host.get('load_before')} "
                 f"after={host.get('load_after')}  cpus={host.get('cpu_count')}")
    for label, build in doc.get("builds", {}).items():
        statuses = [(r.get("kind"), r.get("status")) for r in build.get("runs", [])]
        lines.append(f"{label}: {[b.get('name') for b in build.get('bundles', {}).values()]} "
                     f"runs={statuses}")
    comp = doc.get("comparison")
    if comp:
        lines.append(f"{'metric':<58} {'base med':>10} {'cand med':>10} {'delta':>9} "
                     f"{'floor':>9}  result")
        rows = [(n, m) for n, m in comp["metrics"].items() if m["status"] == "compared"]
        rows.sort(key=lambda r: (not r[1]["flagged"], not r[1]["decides"], r[0]))
        for name, m in rows[:limit]:
            tag = m["direction"] if m["decides"] else "wall, noisy, never decides"
            lines.append(f"{name:<58} {_fmt(m['baseline']['median']):>10} "
                         f"{_fmt(m['candidate']['median']):>10} {_fmt(m['delta']):>9} "
                         f"{_fmt(m.get('noise_floor')):>9}  {'FLAG ' if m['flagged'] else ''}{tag}")
        if len(rows) > limit:
            lines.append(f"... {len(rows) - limit} more metrics in the JSON")
        for key in ("presence_changed", "presence_inconclusive", "one_sided",
                    "insufficient_runs", "spread_growth", "tail_growth", "flagged_raw"):
            if comp.get(key):
                lines.append(f"{key}: {', '.join(comp[key][:8])}"
                             + (" ..." if len(comp[key]) > 8 else ""))
        lines.append(f"alpha={comp['alpha']} (Holm-corrected; raw false flags expected in an "
                     f"A/A: {comp['expected_raw_false_flags']})")
    quality = doc.get("quality")
    if quality:
        lines.append(f"quality ok={quality['ok']} reasons={quality.get('reasons')}")
    for note in doc.get("notes", []):
        lines.append(f"note: {note}")
    return "\n".join(lines)


if __name__ == "__main__":  # pragma: no cover - library module
    sys.exit("perf_metrics.py is a library; run reaper_perf_capture.py")
