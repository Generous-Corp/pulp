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

The comparison rule (see `compare`): the noise floor comes from the BASELINE
only, in the same statistic as the delta. sigma = 1.4826 * MAD(baseline);
the standard error of the median difference is 1.2533 * sigma *
sqrt(1/nB + 1/nC); a metric flags when |median(C) - median(B)| > k * SE, with
k calibrated for the run count so the per-metric false-flag rate under
Gaussian noise is alpha (default 0.05). Seeded simulation (see the selftest):
at N=10 a +2 sigma shift is flagged about 80% of the time, an A/A pair about
5% of the time per metric; at N=3, k is 16 and almost nothing short of a
count change can flag. Requested-but-unmeasured, or one-sided, never exits 0.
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
MIN_RUNS = 3

# k(n) for the median-difference test, per-metric false-flag rate alpha, and
# the 99th percentile of MAD(C)/MAD(B) for the spread-growth flag. Calibrated
# by seeded simulation of Gaussian noise (40,000 A/A trials per n, equal n on
# both sides). Between table rows the smaller n is used, which is conservative.
K_TABLE = {
    0.05: {3: 16.1, 4: 5.04, 5: 5.13, 6: 3.46, 7: 3.58, 8: 2.94, 9: 3.02, 10: 2.66,
           12: 2.54, 15: 2.48, 20: 2.26, 30: 2.14},
    0.01: {3: 85.71, 4: 12.12, 5: 12.41, 6: 6.73, 7: 6.89, 8: 5.09, 9: 5.15, 10: 4.35,
           12: 3.9, 15: 3.76, 20: 3.26, 30: 3.01},
}
SPREAD_RATIO = {3: 79.36, 4: 11.46, 5: 12.03, 6: 6.48, 7: 6.48, 8: 4.57, 9: 4.84,
                10: 3.87, 12: 3.38, 15: 3.01, 20: 2.49, 30: 2.06}


def _table(table: dict[int, float], n: int) -> float:
    keys = [k for k in sorted(table) if k <= n]
    return table[keys[-1]] if keys else float("inf")


def mad_sigma(values: list[float]) -> float:
    """Robust sigma: 1.4826 * median absolute deviation."""
    med = statistics.median(values)
    return 1.4826 * statistics.median([abs(v - med) for v in values])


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


def compare(baseline: list[dict[str, float]], candidate: list[dict[str, float]], *,
            mode: str = "compare", alpha: float = 0.05, floor_multiplier: float = 1.0,
            min_runs: int = MIN_RUNS, decide: Iterable[str] = ()) -> dict[str, Any]:
    """Flag a metric only when the candidate median moved past a baseline-only floor.

    Per metric: sigma = 1.4826 * MAD(baseline); SE = 1.2533 * sigma *
    sqrt(1/nB + 1/nC) (the standard error of a median difference); floor =
    k(n, alpha) * SE * floor_multiplier, never below the unit's minimum. The
    floor never looks at the candidate, so a noisier candidate cannot widen
    it; candidate spread growth (MAD ratio above its calibrated 99th
    percentile) is its own flag, `spread_growth`.

    Requested but not measured never passes:
      * a slice present on one side and absent on the other is
        `presence_changed`, and the verdict is `fail`;
      * a deciding metric measured on one side only, or on fewer than
        `min_runs` runs of either side, makes the verdict `inconclusive`.
    A count that is zero in every run of both sides is `absent_both` and
    does not decide. Wall-time metrics never decide; `decide` (globs)
    narrows the deciding set further. A/A mode runs this same path.
    """
    if alpha not in K_TABLE:
        raise ConfigError(f"alpha must be one of {sorted(K_TABLE)}")
    decide = list(decide)
    names = sorted(set().union(*baseline, *candidate)) if (baseline or candidate) else []
    metrics: dict[str, Any] = {}
    flagged: list[str] = []
    one_sided: list[str] = []
    insufficient: list[str] = []
    presence: list[str] = []
    spread: list[str] = []
    for name in names:
        b = [r[name] for r in baseline if name in r]
        c = [r[name] for r in candidate if name in r]
        decides = not is_wall(name) and (not decide or any(
            fnmatch.fnmatchcase(name, g) for g in decide))
        unit = unit_of(name)
        entry: dict[str, Any] = {"unit": unit, "decides": decides, "wall_noisy": is_wall(name),
                                 "baseline": summarize(b) if b else None,
                                 "candidate": summarize(c) if c else None}
        if _is_slice_count(name) and b and c and (any(b) != any(c)):
            entry.update(status="presence_changed", flagged=True,
                         direction="vanished" if any(b) else "appeared")
            presence.append(name)
            metrics[name] = entry
            continue
        if unit == "count" and b and c and not any(b) and not any(c):
            entry.update(status="absent_both", decides=False)
            metrics[name] = entry
            continue
        if not b or not c:
            entry.update(status="one_sided")
            if decides:
                one_sided.append(name)
            metrics[name] = entry
            continue
        if len(b) < min_runs or len(c) < min_runs:
            entry.update(status="insufficient_runs")
            if decides:
                insufficient.append(name)
            metrics[name] = entry
            continue
        n = min(len(b), len(c))
        sigma_b, sigma_c = mad_sigma(b), mad_sigma(c)
        se = 1.2533 * sigma_b * math.sqrt(1 / len(b) + 1 / len(c))
        k = _table(K_TABLE[alpha], n) * floor_multiplier
        floor = k * se
        threshold = max(floor, MIN_ABS_DELTA.get(unit, 0.0))
        delta = entry["candidate"]["median"] - entry["baseline"]["median"]
        moved = abs(delta) > threshold
        grew = (sigma_c - sigma_b > MIN_ABS_DELTA.get(unit, 0.0)
                and (sigma_b == 0 or sigma_c / sigma_b > _table(SPREAD_RATIO, n)))
        entry.update(status="compared", delta=delta,
                     delta_pct=(100.0 * delta / entry["baseline"]["median"])
                     if entry["baseline"]["median"] else None,
                     sigma_baseline=sigma_b, sigma_candidate=sigma_c, standard_error=se, k=k,
                     noise_floor=floor, threshold=threshold, flagged=bool(moved and decides),
                     spread_growth=bool(grew and decides),
                     direction=("regression" if delta > 0 else "improvement") if moved
                     else "within_noise")
        if entry["flagged"]:
            flagged.append(name)
        if entry["spread_growth"]:
            spread.append(name)
        metrics[name] = entry
    regressions = [m for m in flagged if metrics[m]["direction"] == "regression"]
    compared = [m for m, e in metrics.items() if e["status"] == "compared" and e["decides"]]
    if presence:
        verdict = "fail"
    elif regressions:
        verdict = "regression"
    elif one_sided or insufficient or not compared:
        verdict = "inconclusive"
    elif flagged:
        verdict = "changed"
    else:
        verdict = "within_noise"
    return {"mode": mode, "alpha": alpha, "floor_multiplier": floor_multiplier,
            "min_runs": min_runs, "decide": decide or ["all non-wall metrics"],
            "noise_floor_rule": "k(n, alpha) * 1.2533 * 1.4826*MAD(baseline) * "
                                "sqrt(1/nB + 1/nC); baseline only",
            "expected_false_flags": round(alpha * len(compared), 2),
            "metrics": metrics, "flagged": flagged, "regressions": regressions,
            "presence_changed": presence, "one_sided": one_sided,
            "insufficient_runs": insufficient, "spread_growth": spread, "verdict": verdict}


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
            if len({r.get(key) for r in rounds}) <= 1:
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
            if quality_metric and (m.get("flagged") or m.get("status") == "presence_changed"):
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
                         f"{_fmt(m['noise_floor']):>9}  {'FLAG ' if m['flagged'] else ''}{tag}")
        if len(rows) > limit:
            lines.append(f"... {len(rows) - limit} more metrics in the JSON")
        for key in ("presence_changed", "one_sided", "insufficient_runs", "spread_growth"):
            if comp.get(key):
                lines.append(f"{key}: {', '.join(comp[key][:8])}"
                             + (" ..." if len(comp[key]) > 8 else ""))
        lines.append(f"alpha={comp['alpha']}  expected false flags in an A/A: "
                     f"{comp['expected_false_flags']}")
    quality = doc.get("quality")
    if quality:
        lines.append(f"quality ok={quality['ok']} reasons={quality.get('reasons')}")
    for note in doc.get("notes", []):
        lines.append(f"note: {note}")
    return "\n".join(lines)


if __name__ == "__main__":  # pragma: no cover - library module
    sys.exit("perf_metrics.py is a library; run reaper_perf_capture.py")
