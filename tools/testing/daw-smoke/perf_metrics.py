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

The comparison rule (see `compare`): permutation tests on the pooled runs,
so no noise distribution is assumed and ties are handled. The shift test
(Hodges-Lehmann median difference, the only family that can exit 1), a spread test and a
tail test each get a Holm-Bonferroni correction across the deciding metrics.
Counts use exact range rules. Non-count metrics need 5 runs a side (10 for the
gate). If the permutation count cannot resolve alpha/m the verdict is
inconclusive. Seeded rates for Gaussian, t(3), lognormal and outlier noise are
asserted by the selftest and listed in docs/guides/daw-smoke.md.
"""
from __future__ import annotations

import copy
import fnmatch
import itertools
import random
import zlib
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
        "editor_first_frame", "editor_first_frame_settle", "first_frame_gpu_wait",
        # Instant events both editor stacks emit: attach, then the first frame
        # actually presented. Their interval is the common editor-open metric.
        "editor_attach_begin", "editor_first_present"],
        "intervals": [{"name": "editor_open_to_first_present",
                       "start": "editor_attach_begin", "end": "editor_first_present"}]},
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
# The present marker stays protected whichever repaint marker is selected.
PRESENT_QUALITY_SLICES = ("gpu_present",)
# Frame-derived counts tools/scripts/trace_frame_cost.py takes from the default
# repaint marker (view_repaint_request). Under a --repaint-slice override they
# measure the wrong marker, so they are reported but not quality.
DEFAULT_REPAINT_FRAME_METRICS = ("trace.frames.repaint_frames.count",)


def quality_slices(repaint_slice: str = QUALITY_SLICES[0]) -> set[str]:
    """The protected quality slice family for a selected repaint marker: the
    default family for the default marker, otherwise the selected marker plus
    the present marker. A legacy repaint marker never stays protected under an
    override."""
    if repaint_slice == QUALITY_SLICES[0]:
        return set(QUALITY_SLICES)
    return {repaint_slice, *PRESENT_QUALITY_SLICES}

INTEGRITY_STATS = ("traced_buf_write_wrap_count",
                   "packet_skipped_seq_needs_incremental_state_invalid",
                   "traced_buf_chunks_discarded")

# Smallest delta worth flagging per unit, so a floor of exactly 0 (identical
# A/A runs) does not turn float jitter into a finding. Counts are exact.
MIN_ABS_DELTA = {"count": 0.5, "ms": 0.05, "mib": 0.5, "bytes": 1.0, "instructions": 1.0}
MIN_RUNS = 5          # a timing, memory or size metric needs this many runs per side
MIN_COUNT_RUNS = 3    # a count needs this many
GATE_RUNS = 10        # what the pinned gate recipe asks for

# Permutation tests (no distributional assumption; ties handled). Exact
# enumeration of every relabelling when there are at most EXACT_LIMIT of them,
# else seeded Monte Carlo of up to PERMUTATION_MAX relabellings, sized so the
# smallest Holm step alpha/m is resolvable, with Besag-Clifford sequential
# stopping once SEQUENTIAL_HITS relabellings are at least as extreme (a
# clearly null metric costs a few dozen draws, a flagged one the full count).
EXACT_LIMIT = 5000
PERMUTATION_MIN = 999
PERMUTATION_MAX = 50000
SEQUENTIAL_HITS = 10
PERMUTATION_SEED = 20261201

# d2(n): the expected range of n standard normal draws (range / d2 estimates sigma).
D2 = {2: 1.128, 3: 1.693, 4: 2.059, 5: 2.326, 6: 2.534, 7: 2.704, 8: 2.847, 9: 2.970,
      10: 3.078, 12: 3.258, 15: 3.472, 20: 3.735, 30: 4.086}

# The pinned gate recipe for the row-10 Pulp-UI vs Vellum-UI editor A/B. The
# deciding list is pre-registered: OS cost and memory of the editor, idle CPU,
# size, frame p95 and the attach-to-first-present interval. Frame and repaint
# counts are checked as quality.
GATE_RECIPES: dict[str, dict[str, Any]] = {
    "row10-editor-ab": {
        "alpha": 0.01, "runs": GATE_RUNS, "editor": True,
        "decide": ["ship.cold.editor_cpu_ms", "ship.warm.editor_cpu_ms", "ship.idle.cpu_ms",
                   "ship.cold.after_editor.rss_steady_mib", "ship.idle.rss_steady_mib",
                   "ship.bundle.bytes", "trace.frames.p95_ms",
                   # The user-visible latency both stacks can be measured on:
                   # editor attach to the first frame actually presented.
                   # (editor_first_frame / _settle stay Pulp-UI diagnostics.)
                   "trace.cold.interval.editor_open_to_first_present.total_ms",
                   "trace.warm.interval.editor_open_to_first_present.total_ms"],
        # The editor-frame manifest both stacks must emit (plan section 2.6).
        "expect": ["editor_attach_begin", "editor_first_present", "plugin_editor_frame",
                   "gpu_present", "gpu_submit"],
        # The quality check's repaint slice; overridable with --repaint-slice.
        "repaint_slice": "view_repaint_request",
        # The deciding intervals, pinned: a --slice-groups file or --interval
        # may not redefine their endpoints. Each must be measured in both the
        # cold and the warm scenario of every traced launch.
        "intervals": {"editor_open_to_first_present": {
            "start": "editor_attach_begin", "end": "editor_first_present"}},
        "require_intervals": ["cold", "warm"],
        # Pulp-UI diagnostics: their counts are reported, but they are not
        # part of the recipe's event-driven determinism gate.
        "diagnostic_slices": ["editor_first_frame", "editor_first_frame_settle"],
        # Other slices differ between the stacks; quality and expected slices
        # are never waived by this list.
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
    """sigma = max(1.4826 * MAD, resolution), with range / d2(n) standing in
    for MAD only when MAD is 0 (more than half the runs tie, which collapsed
    the floor to nothing)."""
    med = statistics.median(values)
    mad = 1.4826 * statistics.median([abs(v - med) for v in values])
    if mad == 0 and len(values) > 1:
        mad = (max(values) - min(values)) / _row(D2, len(values))
    return max(mad, resolution)


def mad_sigma(values: list[float]) -> float:
    med = statistics.median(values)
    return 1.4826 * statistics.median([abs(v - med) for v in values])


def permutation_p(b: list[float], c: list[float], statistic, *, draws: int, seed: int,
                  hits: int = SEQUENTIAL_HITS) -> dict[str, Any]:
    """p-value of statistic(b, c) under relabelling of the pooled runs.

    `statistic(b, c)` returns a number where larger is more extreme. Exact
    when C(nB + nC, nB) <= EXACT_LIMIT, else seeded Monte Carlo of at most
    `draws` relabellings with sequential stopping.

    `resolution` is the smallest p this test can return for these runs. For
    exact enumeration it is measured, not assumed: the share of relabellings
    whose statistic ties the most extreme one. A statistic that is symmetric
    under swapping the groups (|Hodges-Lehmann| with nB == nC) always ties
    the observed labelling with its mirror, so it is at least 2/total there,
    and ties in the data raise it further. For Monte Carlo it is
    1/(draws + 1): a sample of relabellings need not contain the mirror, so
    the symmetry does not raise the Monte Carlo floor.
    """
    pooled = list(b) + list(c)
    nb, n = len(b), len(b) + len(c)
    observed = statistic(b, c)
    eps = 1e-12 * max(1.0, abs(observed))
    total = math.comb(n, nb)
    if total <= EXACT_LIMIT:
        count = 0
        null: list[float] = []
        for idx in itertools.combinations(range(n), nb):
            chosen = set(idx)
            bb = [pooled[i] for i in idx]
            cc = [pooled[i] for i in range(n) if i not in chosen]
            value = statistic(bb, cc)
            null.append(value)
            count += value >= observed - eps
        top = max(null)
        top_eps = 1e-12 * max(1.0, abs(top))
        extreme = sum(1 for v in null if v >= top - top_eps)
        return {"p": count / total, "method": "exact", "relabellings": total,
                "resolution": extreme / total, "observed": observed, "null": null}
    rng = random.Random(seed)
    count = drawn = 0
    null = []
    order = list(range(n))
    while drawn < draws:
        rng.shuffle(order)
        bb = [pooled[i] for i in order[:nb]]
        cc = [pooled[i] for i in order[nb:]]
        value = statistic(bb, cc)
        null.append(value)
        drawn += 1
        count += value >= observed - eps
        if count >= hits:
            return {"p": count / drawn, "method": "monte-carlo, stopped early",
                    "relabellings": drawn, "resolution": 1.0 / (draws + 1),
                    "observed": observed, "null": null}
    return {"p": (count + 1) / (drawn + 1), "method": "monte-carlo",
            "relabellings": drawn, "resolution": 1.0 / (draws + 1), "observed": observed,
            "null": null}


def hodges_lehmann(b: list[float], c: list[float]) -> float:
    """The Hodges-Lehmann shift: the median of every candidate-minus-baseline
    difference. A median difference that uses all nB*nC pairs, so it keeps the
    median's robustness to outliers with far more power than the difference
    of two medians (seeded, +3 sigma at N=10 under the gate recipe: 96% vs
    46% on Gaussian noise)."""
    return statistics.median([y - x for x in b for y in c])


def _shift_stat(b: list[float], c: list[float]) -> float:
    return abs(hodges_lehmann(b, c))


def _spread_stat(resolution: float):
    def stat(b: list[float], c: list[float]) -> float:
        sb = robust_sigma(b, resolution)
        return robust_sigma(c, resolution) / sb if sb > 0 else float("inf")
    return stat


def _tail_stat(resolution: float):
    def stat(b: list[float], c: list[float]) -> float:
        bound = max(b) + 3 * robust_sigma(b, resolution)
        return float(sum(1 for v in c if v > bound))
    return stat


def _centered(values: list[float]) -> list[float]:
    med = statistics.median(values)
    return [v - med for v in values]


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
    default for its slices; a per-slice value overrides it. A group may also
    list `intervals`: `{"name", "start", "end"}`, each the time from a start
    instant event to the first end instant after it (see `pair_intervals`).
    """
    if not isinstance(groups, dict) or not groups:
        raise ConfigError("slice groups must be a non-empty JSON object")
    out: dict[str, dict[str, Any]] = {}
    seen: dict[str, str] = {}
    seen_intervals: set[str] = set()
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
        intervals: list[dict[str, str]] = []
        raw_intervals = spec.get("intervals", [])
        if not isinstance(raw_intervals, list):
            raise ConfigError(f"group {gname!r} intervals must be a list")
        for item in raw_intervals:
            if not isinstance(item, dict) or not all(
                    isinstance(item.get(k), str) and NAME_RE.match(item[k])
                    for k in ("name", "start", "end")):
                raise ConfigError(f"bad interval in group {gname!r}: {item!r} "
                                  "(want {name, start, end} instant names)")
            if item["start"] == item["end"]:
                raise ConfigError(f"interval {item['name']!r} needs two different instant "
                                  "names (each event would pair with itself at 0 ms)")
            if item["name"] in seen_intervals:
                raise ConfigError(f"interval {item['name']!r} is defined twice")
            seen_intervals.add(item["name"])
            intervals.append({"name": item["name"], "start": item["start"], "end": item["end"]})
        out[gname] = {"editor": bool(spec.get("editor", False)),
                      "timer_driven": default_timer, "slices": slices,
                      "timer_driven_slices": timer,
                      "counters": list(dict.fromkeys(counters)),
                      "intervals": intervals}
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


def load_groups(path: str | None, additions: Iterable[str] = (),
                intervals: Iterable[str] = ()) -> dict[str, dict[str, Any]]:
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
    for item in intervals:
        name, sep, pair = item.partition(":")
        start, arrow, end = pair.partition("->")
        if not sep or not arrow or not name or not start or not end:
            raise ConfigError(f"--interval wants NAME:START->END, got {item!r}")
        groups.setdefault("intervals", {"editor": False, "timer_driven": False,
                                        "slices": [], "counters": [], "intervals": []})
        groups["intervals"].setdefault("intervals", []).append(
            {"name": name, "start": start, "end": end})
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
    # The capture queries an interval's endpoints whichever group owns them, so
    # a group file that declares only the interval still makes them expectable.
    endpoints = {n for g in groups.values() for iv in g.get("intervals", [])
                 for n in (iv["start"], iv["end"])}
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
            if name not in endpoints and owner_of(groups, name) is None and not any(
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
    exact += [n for g in groups.values() for iv in g.get("intervals", [])
              for n in (iv["start"], iv["end"]) if n not in exact]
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


def pair_intervals(starts: list[int], ends: list[int]) -> tuple[list[tuple[int, int]], list[int]]:
    """Pair each start instant with the first end instant at or after it and
    before the next start. Returns ([(start_ts, end_ts)], [unmatched start
    ts]). A start whose window holds no end is unmatched: the interval was not
    measured, never zero. The trace markers are a single logical stream; a
    correlation key is not available in the saved trace rows."""
    starts, ends = sorted(starts), sorted(ends)
    pairs: list[tuple[int, int]] = []
    unmatched: list[int] = []
    for i, start in enumerate(starts):
        limit = starts[i + 1] if i + 1 < len(starts) else None
        match = next((e for e in ends if e >= start and (limit is None or e < limit)), None)
        if match is None:
            unmatched.append(start)
        else:
            pairs.append((start, match))
    return pairs, unmatched


def _interval_block(pairs, unmatched, *, gated: bool, reason: str) -> dict[str, Any]:
    if gated:
        return {"status": "inconclusive", "reason": reason or "editor not measured",
                "count": None, "total_wall_ms": None}
    if unmatched:
        return {"status": "inconclusive", "count": len(pairs), "unmatched": len(unmatched),
                "total_wall_ms": None,
                "reason": f"{len(unmatched)} start(s) with no matching end: not measured"}
    if not pairs:
        return {"status": "not_observed", "count": 0, "total_wall_ms": None}
    ms = [(e - s) / 1e6 for s, e in pairs]
    return {"status": "ok", "count": len(ms), "unmatched": 0,
            "total_wall_ms": round(sum(ms), 4), "p50_wall_ms": round(percentile(ms, 50), 4),
            "p95_wall_ms": round(percentile(ms, 95), 4), "max_wall_ms": round(max(ms), 4)}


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
    # An interval's endpoints are queried whichever group owns them, so one that
    # no slice entry names still gets a report row (and can satisfy an
    # expectation) under the group that declares the interval.
    reported = {n for _, n, _ in concrete}
    for gname, spec in groups.items():
        for iv in spec.get("intervals", []):
            for endpoint in (iv["start"], iv["end"]):
                if endpoint not in reported and owner_of(groups, endpoint) is None:
                    concrete.append((gname, endpoint, endpoint))
                    reported.add(endpoint)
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

    # Instant-pair intervals, attributed to a scenario by their start.
    for gname, spec in groups.items():
        for iv in spec.get("intervals", []):
            # Only zero-duration rows are instant events. A duration span with
            # the same name must never manufacture an interval endpoint.
            starts = [ts for n, ts, dur, _ in slices if n == iv["start"] and dur == 0]
            ends = [ts for n, ts, dur, _ in slices if n == iv["end"] and dur == 0]
            pairs, unmatched = pair_intervals(starts, ends)
            gated = spec["editor"] and not editor_measured
            for scen in ("session", "cold", "warm"):
                block = scenarios[scen]
                if block.get("status") != "ok":
                    continue
                if scen == "session":
                    p, u = pairs, unmatched
                else:
                    keep = (lambda t: t < boundary) if scen == "cold" else (lambda t: t >= boundary)
                    p = [x for x in pairs if keep(x[0])]
                    u = [x for x in unmatched if keep(x)]
                block.setdefault("intervals", {})[iv["name"]] = {
                    "group": gname, "start": iv["start"], "end": iv["end"],
                    **_interval_block(p, u, gated=gated, reason=editor_reason)}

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
        for name, iv in block.get("intervals", {}).items():
            # Only a measured interval is flattened: one that is not observed
            # or not measured is absent, so a decide metric goes one-sided or
            # missing (inconclusive), never 0.
            if iv["status"] == "ok":
                flat[f"trace.{scen}.interval.{name}.total_ms"] = float(iv["total_wall_ms"])
                flat[f"trace.{scen}.interval.{name}.count"] = float(iv["count"])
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
        if "raf_ms" in frames:
            flat["trace.frames.raf_p95_ms"] = float(frames["raf_ms"]["p95"])
            flat["trace.frames.frame_plus_raf_p95_ms"] = float(frames["frame_plus_raf_ms"]["p95"])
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
            expected_slices: Iterable[str] = (), protected_slices: Iterable[str] = (),
            repaint_slice: str = QUALITY_SLICES[0],
            timer_driven=None, permutation_max: int = PERMUTATION_MAX,
            seed: int = PERMUTATION_SEED) -> dict[str, Any]:
    """Decide which metrics moved, with no assumption about the noise.

    Counts (`*.count`), exact rules: an event-driven slice count flags when
    the candidate median leaves the baseline's min..max at all; a timer-driven
    count (frames, paints, `trace.frames.*`; `timer_driven(slice)` decides)
    only when it leaves min..max by more than one step.

    Everything else needs at least 5 runs per side (`min_runs` is clamped to
    5), else `insufficient_runs` (inconclusive). Three permutation tests on the
    pooled runs (`permutation_p`), each Holm-Bonferroni corrected across the
    deciding metrics so the family-wise rate is alpha per family:
      * shift:  |Hodges-Lehmann shift| (median of all C-minus-B differences).
        The ONLY family that can flag a regression, so the only one that can
        exit 1.
      * spread: sigma(C) / sigma(B) of median-centred runs (the candidate got
        noisier). Raises the verdict to inconclusive, never to regression.
      * tail:   candidate runs above max(B) + 3 sigma(B) (a few runs got much
        worse while the median held). Inconclusive, never regression. Being
        distribution-free it cannot flag x tail runs unless
        C(nC, x) / C(nB + nC, x) < alpha / m: at 10 + 10 runs, 3 tail runs have
        p >= 0.105 under ANY exchangeable test, so "+80% on 3 of 10" is
        reported (`tail_runs`) but cannot be told from heavy-tailed noise; 5
        or more can.
    The Monte Carlo relabelling count is sized so the smallest Holm step
    (alpha / m) is resolvable; if it cannot be (exact enumeration of a small
    N, or `permutation_max`), the verdict is inconclusive and says why.

    Requested but not measured never passes. A slice present on one side only
    is `presence_changed`: a fail when it vanished from most of the present
    side's rounds (or appeared and is expected); otherwise inconclusive.
    `allow_presence_change` and `decide` waive presence changes EXCEPT for
    quality slices (`protected_slices`) and expected slices, which are never
    waived; a protected slice that is absent on one side is "not measured"
    (inconclusive) unless it is expected (fail).
    """
    if not 0 < alpha < 1:
        raise ConfigError("alpha must be between 0 and 1")
    min_runs = max(min_runs, MIN_RUNS)
    decide, allow = list(decide), list(allow_presence_change)
    expected = set(expected_slices)
    # A custom repaint marker replaces the default repaint quality family; the
    # present marker stays protected either way (see quality_slices).
    protected = set(protected_slices) | quality_slices(repaint_slice)
    names = sorted(set().union(*baseline, *candidate)) if (baseline or candidate) else []
    metrics: dict[str, Any] = {}
    lists: dict[str, list[str]] = {k: [] for k in (
        "presence_fail", "presence_inconclusive", "one_sided", "insufficient_runs")}
    continuous: list[tuple[str, list[float], list[float]]] = []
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
            slice_name = _slice_of(name)
            guarded = slice_name in protected or slice_name in expected
            entry.update(status="presence_changed", direction=direction,
                         present_rounds=sum(1 for v in present if v > 0),
                         present_side_runs=len(present), protected=guarded)
            if not guarded and (not decides or _matches(name, allow)):
                entry["decides"] = False
            elif slice_name in expected and majority:
                entry.update(outcome="fail", flagged=True, decides=True)
                lists["presence_fail"].append(name)
            elif direction == "vanished" and majority and not guarded:
                entry.update(outcome="fail", flagged=True)
                lists["presence_fail"].append(name)
            else:
                entry.update(outcome="inconclusive", decides=True,
                             reason="not measured on one side" if guarded else
                             "present in too few rounds, or appeared unexpectedly")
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
                         noise_floor=(max(b) - min(b)) + step, flagged=bool(moved and decides),
                         direction=("regression" if delta > 0 else "improvement") if moved
                         else "within_noise")
            continue
        continuous.append((name, b, c))

    # A decide entry naming one exact metric that no round measured is
    # requested but not measured: inconclusive, never silently dropped.
    missing_decide = [d for d in decide if not is_pattern(d) and d not in metrics]
    for d in missing_decide:
        metrics[d] = {"status": "not_measured", "decides": True, "flagged": False,
                      "unit": unit_of(d), "baseline": None, "candidate": None}
    deciding = [x for x in continuous if metrics[x[0]]["decides"]]
    m = max(1, len(deciding))
    draws = min(permutation_max, max(PERMUTATION_MIN, math.ceil(2 * m / alpha)))
    shift_p: dict[str, float] = {}
    spread_p: dict[str, float] = {}
    tail_p: dict[str, float] = {}
    unresolvable: list[str] = []
    for name, b, c in continuous:
        e = metrics[name]
        res = e["resolution"]
        key = zlib.crc32(name.encode("utf-8")) ^ seed
        sigma_b, sigma_c = robust_sigma(b, res), robust_sigma(c, res)
        se = 1.2533 * sigma_b * math.sqrt(1 / len(b) + 1 / len(c)) * floor_multiplier
        shift = permutation_p(b, c, _shift_stat, draws=draws, seed=key)
        e["hodges_lehmann_shift"] = hodges_lehmann(b, c)
        spread = permutation_p(_centered(b), _centered(c), _spread_stat(res), draws=draws,
                               seed=key + 1)
        tail_obs = _tail_stat(res)(b, c)
        tail = (permutation_p(b, c, _tail_stat(res), draws=draws, seed=key + 2)
                if tail_obs > 0 else {"p": 1.0, "method": "none (no tail run)"})
        null = sorted(shift["null"])
        floor = null[min(len(null) - 1, math.ceil((1 - alpha) * len(null)))] \
            if len(null) * alpha >= 5 else None
        e.update(rule="permutation test of the Hodges-Lehmann median difference",
                 sigma_baseline=sigma_b, sigma_candidate=sigma_c, standard_error=se,
                 p_value=shift["p"], permutation_method=shift["method"],
                 relabellings=shift["relabellings"], p_resolution=shift["resolution"],
                 spread_p_value=spread["p"], tail_runs=int(tail_obs), tail_p_value=tail["p"],
                 noise_floor=floor, noise_floor_note="(1 - alpha) quantile of the "
                 "relabelled |median difference|; null when too few relabellings were drawn")
        if e["decides"]:
            shift_p[name], spread_p[name], tail_p[name] = shift["p"], spread["p"], tail["p"]
            if shift["resolution"] > alpha / m:
                unresolvable.append(name)
    adj_shift, adj_spread, adj_tail = holm(shift_p), holm(spread_p), holm(tail_p)
    flagged_raw: list[str] = []
    spread_list: list[str] = []
    tails: list[str] = []
    for name, p_adj in adj_shift.items():
        e = metrics[name]
        e.update(p_adjusted=p_adj, spread_p_adjusted=adj_spread[name],
                 tail_p_adjusted=adj_tail[name], flagged_raw=e["p_value"] < alpha,
                 flagged=p_adj < alpha, spread_growth=adj_spread[name] < alpha,
                 tail_growth=adj_tail[name] < alpha)
        e["direction"] = (("regression" if e["hodges_lehmann_shift"] > 0 else "improvement")
                          if e["flagged"] else "within_noise")
        if e["flagged_raw"]:
            flagged_raw.append(name)
        if e["spread_growth"]:
            spread_list.append(name)
        if e["tail_growth"]:
            tails.append(name)
    for name, _b, _c in continuous:
        metrics[name].setdefault("direction", "within_noise")
    flagged = [n for n, e in metrics.items() if e.get("flagged")
               and e.get("status") == "compared"]
    regressions = [n for n in flagged if metrics[n]["direction"] == "regression"]
    compared = [n for n, e in metrics.items() if e.get("status") == "compared" and e["decides"]]
    reasons: list[str] = []
    if missing_decide:
        reasons.append("deciding metric(s) never measured: " + ", ".join(missing_decide))
    if unresolvable:
        reasons.append(f"the permutation test cannot resolve alpha/m = {alpha / m:.2g} for "
                       f"{len(unresolvable)} metric(s) (more runs, fewer deciding metrics, or "
                       "a larger permutation budget)")
    if lists["presence_fail"]:
        verdict = "fail"
    elif regressions:
        verdict = "regression"
    elif (lists["one_sided"] or lists["insufficient_runs"] or lists["presence_inconclusive"]
          or spread_list or tails or unresolvable or missing_decide or not compared):
        verdict = "inconclusive"
    elif flagged:
        verdict = "changed"
    else:
        verdict = "within_noise"
    return {"mode": mode, "alpha": alpha, "floor_multiplier": floor_multiplier,
            "min_runs": min_runs, "min_count_runs": min_count_runs,
            "decide": decide or ["all non-wall metrics"], "allow_presence_change": allow,
            "protected_slices": sorted(protected | expected),
            "correction": "Holm-Bonferroni across deciding metrics, per test family",
            "test": "permutation (exact when C(nB+nC, nB) <= %d, else seeded Monte Carlo of "
                    "%d relabellings with sequential stopping, seed %d)"
                    % (EXACT_LIMIT, draws, seed),
            "relabellings": draws, "holm_smallest_step": alpha / m,
            "exit_1_family": "shift only; spread and tail growth are inconclusive",
            "p_valued_metrics": len(shift_p),
            "expected_raw_false_flags": round(alpha * len(shift_p), 2),
            "metrics": metrics, "flagged": flagged, "flagged_raw": flagged_raw,
            "regressions": regressions, "presence_changed": lists["presence_fail"],
            "presence_inconclusive": lists["presence_inconclusive"],
            "one_sided": lists["one_sided"], "insufficient_runs": lists["insufficient_runs"],
            "unresolvable": unresolvable, "spread_growth": spread_list, "tail_growth": tails,
            "missing_decide": missing_decide,
            "reasons": reasons, "verdict": verdict}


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
                   frame_span: str = "plugin_editor_frame",
                   repaint_slice: str = QUALITY_SLICES[0],
                   diagnostic_slices: Iterable[str] = ()) -> dict[str, Any]:
    """Quality invariants, checked rather than merely reported.

    * Event-driven slice counts (slices not marked `timer_driven`) must be
      IDENTICAL across every round of a build.
    * Timer-driven counts only have to stay within the floor between builds.
    * Frame, repaint and present counts are quality, not cost: one that moved
      past the floor, or vanished, makes `ok` false.
    * With the editor requested, frame and repaint counts must be measured in
      every round of every build; otherwise `ok` is null (not checked), which
      the harness turns into an INCONCLUSIVE verdict.
    * `diagnostic_slices` (a recipe's diagnostics) keep their counts in the
      report but are left out of the event-driven determinism gate, as are
      the legacy repaint markers a repaint override supersedes.
    * Under a repaint override, the frame-derived repaint count (taken from
      the default marker) is reported but not quality.
    """
    quality_names = {frame_span} | quality_slices(repaint_slice)
    # Under a repaint override the legacy repaint markers are superseded: their
    # counts stay in the report as diagnostics but never gate determinism,
    # whatever timer_driven a replacement group leaves at its default.
    diagnostics = set(diagnostic_slices) | (set(QUALITY_SLICES) - quality_slices(repaint_slice))
    unchecked = (set() if repaint_slice == QUALITY_SLICES[0]
                 else set(DEFAULT_REPAINT_FRAME_METRICS))
    builds: dict[str, Any] = {}
    ok: bool | None = True
    reasons: list[str] = []
    for label, rounds in label_rounds.items():
        count_keys = sorted({k for r in rounds for k in r if _is_slice_count(k)})
        event_nd, timer_nd, diag_nd = [], [], []
        for key in count_keys:
            # A round that lost the metric (a truncated trace, a failed
            # launch) is already inconclusive; it is not a determinism failure.
            if len({r[key] for r in rounds if key in r}) <= 1:
                continue
            name = key.split(".slice.", 1)[1][:-len(".count")]
            if name in diagnostics:
                diag_nd.append(key)
            else:
                (timer_nd if is_timer_driven(groups, name) else event_nd).append(key)
        if event_nd:
            ok = False
            reasons.append(f"{label}: event-driven counts varied across rounds")
        frames = [r.get("trace.frames.count") for r in rounds]
        repaints = [r.get(f"trace.session.slice.{repaint_slice}.count") for r in rounds]
        if editor_requested:
            # With the editor up, a frame or repaint count of zero is a span
            # that never fired: not measured, never a zero-cost pass.
            frames = [None if not f else f for f in frames]
            repaints = [None if not r_ else r_ for r_ in repaints]
        builds[label] = {"frame_counts": frames, "repaint_counts": repaints,
                         "event_driven_counts_deterministic": not event_nd,
                         "event_driven_nondeterministic": event_nd,
                         "timer_driven_varying": timer_nd,
                         "diagnostic_varying": diag_nd}
        if editor_requested and (not rounds or any(f is None for f in frames)
                                 or any(r is None for r in repaints)):
            reasons.append(f"{label}: editor requested but frame or repaint counts were not "
                           "measured in every round")
            if ok is not False:
                ok = None
    moved: list[str] = []
    if comparison:
        for name, m in comparison["metrics"].items():
            quality_metric = (name.startswith("trace.frames.") and name.endswith("count")
                              and name not in unchecked) or (
                _is_slice_count(name) and name.split(".slice.", 1)[1][:-len(".count")]
                in quality_names)
            # Quality is checked whether or not the metric decides.
            shifted = m.get("status") == "compared" and m.get("direction") in (
                "regression", "improvement")
            # The allow-list never waives a quality slice.
            vanished = m.get("status") == "presence_changed" and m.get("direction") == "vanished"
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
