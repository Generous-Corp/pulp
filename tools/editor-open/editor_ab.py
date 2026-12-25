#!/usr/bin/env python3
"""editor_ab: is plug-in build B's editor at least as good as build A's? N interleaved runs of
pulp-editor-ab-probe per build at each backing scale, then a table and a set of gates.

A is the reference: the Pulp-UI build for a UI-stack change or a pin bump, or the build from the
pinned main for an ordinary change. B is the candidate. Each lower-is-better metric passes when
median(B) <= median(A) + A/A floor + epsilon, where the floor is the spread of A's own runs. The
behaviour gates are absolute; each names the failure it is built to catch:

  input-handler-frames  no drawable taken and no present made inside an input handler or a
                        resize step (a synchronous paint per event blocks the main thread)
  present-per-refresh   presents closer than half a display refresh (outside editor open) no more
                        often than in A's worst run
  attach-frames         drawables taken while the editor is created and attached <= max(1, A's)
  resize-one-frame      live resize presents at most one frame per step (median), max <= A's
  idle-static           where A's content is static in a watch step, B presents nothing there
                        when A presents nothing, and no more than A (plus its spread and 5%)
                        when A keeps presenting unchanged frames
  animation-parity      where A animates in a watch step (>= 10 changed frames), B changes at
                        least half as many frames (an editor that stops animating is not faster)
  audio-unchanged       editor-closed output RMS within 0.05 dB of A, and no more computing
                        overruns than A (blocks over budget that were on the CPU; waiting ones,
                        preemption or a block, are reported); --rt-audio gives the DAW policy,
                        and mismatched or denied scheduling makes the gate inconclusive
  midi-processing-timing  the same realtime policy and worst-run overrun checks for MIDI-only runs
  audio-with-editor     (coarse) with the editor in use, B nulls against A within 3 dB of A against A,
                        after lining the outputs up on the first input event (an editor that
                        opens later shifts the whole script; that is open time, not audio)
  state                 every run restores every parameter
  no-empty-frame        no presented frame is a uniform fill or background only (under 2% of
                        pixels away from the dominant colour)
                        once the editor has shown content
  no-flash              no more one-to-three-frame flashes (frames that differ from both
                        neighbours while the neighbours agree, e.g. a canvas cleared and redrawn,
                        or a popup shown for one frame) than A
  size-stable           the first presented frame is already at the editor's settled size and
                        nothing in between presents at another size
  close-clean           no more blank frames presented while the editor closes than A
  no-window-after-close no more drawables taken by a layer in no window after the editor closed
                        than A (a frame driver still running for a closed editor)

The frame gates judge only frames presented while the layer was in the host window; frames from
a layer in no window reach no screen.
  reopen                with a `reopen <n> <ms>` step: every reopen reaches first content no
                        slower than A's (median, within A's floor), and the physical footprint
                        after each close grows no faster than A's. The CAMetalLayers alive 400 ms
                        after each close are reported (teardown latency); retention is the
                        layers_alive_after_final_close row, counted once teardown settles after the
                        final close. Runs saved without that row keep the per-close layer growth
                        gated.

no-empty-frame and size-stable judge every open: the first one and each reopen.

The last three read every presented frame back (--check-frames), which costs time, so they come
from one extra run per build per scale that is kept out of the timing statistics.

The first run of each build is the cold load and is reported on its own row; the warm load row
uses the remaining runs, so one cold outlier cannot widen the floor until nothing can fail.

Before every probe run it waits while someone else's quiet window is open (quiet_window.py: a
host-wide flag file asking batches to hold off while a timing verdict runs).

Usage:
  editor_ab.py --a A.clap --b B.clap --format clap|au|vst3 --script editor.script
               [--runs 10] [--scales 1,2] [--instrument] [--out-dir DIR] [--label NAME]
               [--probe PATH]
  editor_ab.py --evaluate DIR/LABEL-runs.json      (re-judge saved runs, no probe)

Open time is create to the first presented frame with content (the first drawRect of a
CPU-drawn editor): attach time alone flatters a stack that attaches before it can draw.

The script must hold at least one `watch` step for the idle and animation gates; without one
they report INCONCLUSIVE. Exit: 0 every gate passed, 1 a gate failed (FAIL, or FLAG: an editor never
reached content), 3 inconclusive only (INCONCLUSIVE, INSENSITIVE, or VOID: the null cannot be trusted),
2 setup error (probe missing, a run failed, the wrong binary was measured).
"""
from __future__ import annotations

import argparse
import cmath
import json
import os
import math
import operator
import statistics
import struct
import subprocess
import sys
import time
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
from fractions import Fraction
from pathlib import Path

HERE = Path(__file__).resolve().parent

NOT_INTERACTION = ("audio_editor_closed", "editor_open", "state", "end", "final_close")
# Script ops that drive the editor. A step that ran one of them is an interaction step.
INPUT_OPS = frozenset({"click", "rclick", "drag", "move", "key", "text", "scroll", "resize", "live_resize",
                       "set_param"})


def lifecycle(step) -> bool:
    """Open, reopen and close steps, and the audio-only and state steps: the editor's lifecycle,
    not a user driving it."""
    name = step["name"]
    return (name in NOT_INTERACTION or name.startswith("reopen_")
            or "reopen" in (step.get("ops") or ()))


def interaction(step) -> bool:
    """A step that drove the editor, judged by what it recorded, not by its label: it ran an input
    op or injected events, and it is not a lifecycle step. A watch or idle step under any label is
    not interaction. Runs recorded without "ops" fall back to the label (idle*, watch*)."""
    if lifecycle(step):
        return False
    ops = step.get("ops")
    if ops is None:
        return not step["name"].startswith(("idle", "watch"))
    return any(o in INPUT_OPS for o in ops) or step.get("events", 0) > 0


def named(*names):
    return lambda s: s["name"] in names


def idle_step(step) -> bool:
    return step["name"].startswith("idle") and not interaction(step)


def any_step(step) -> bool:
    return True


def steps(run, pred):
    """The steps of a run that pred (a function of the step) selects."""
    return [s for s in run["steps"] if pred(s)]


def ssum(run, pred, key):
    return sum(s.get(key, 0) for s in steps(run, pred))


def smax(run, pred, key):
    v = [s.get(key, 0) for s in steps(run, pred)]
    return max(v) if v else 0.0


def cpu_frames(step):
    """CPU-painted frames in a step: drawRect: calls plus CGImage contents set on an editor layer."""
    return step.get("cpu_draws", 0) + step.get("cpu_contents", 0)


def cpu_drawn(run):
    """An editor that painted on the CPU (drawRect:, or CGImage layer contents) and presented no
    Metal frame at all."""
    return (sum(s.get("frames", 0) for s in run["steps"]) == 0
            and sum(cpu_frames(s) for s in run["steps"]) > 0)


def smax_present(run, pred, key):
    """Largest value of key over matching steps, or None when no step observed it (see sampled)."""
    v = [sampled(s, key) for s in steps(run, pred)]
    v = [x for x in v if x is not None]
    return max(v) if v else None


def rt_policy_problem(runs, require_record=False):
    """Why the processing runs cannot be compared under one scheduling policy."""
    # Saved audio runs predating this receipt retain their legacy comparison.
    if not require_record and all("rt_audio" not in r for r in runs):
        return None
    policies = [r.get("rt_audio") for r in runs]
    if any(not isinstance(p, dict) or type(p.get("requested")) is not bool
           or type(p.get("applied")) is not bool or (p["applied"] and not p["requested"])
           for p in policies):
        return "audio thread scheduling evidence is missing or invalid"
    requested = [p for p in policies if p["requested"]]
    failed = [p for p in requested if not p["applied"]]
    if failed:
        return (f"{len(failed)} of {len(requested)} runs asked for the real-time thread policy and did not get it "
                f"(kern_return {', '.join(sorted({str(p.get('kr')) for p in failed}))})")
    if requested and len(requested) != len(runs):
        return "runs used both real-time and default-priority audio thread scheduling"
    return None


class _Missing:
    """A required observation that is absent: requested and not delivered. It is never a value and
    never "not applicable": a row that meets one is INCONCLUSIVE."""

    def __repr__(self):
        return "MISSING"


MISSING = _Missing()

# Sampled statistics and the sample count each needs. A statistic over too small a sample is
# absent, not zero: a step with one frame has no interval, a step with no audio block has no CPU
# percentile. Older probes wrote 0 there, so a value whose count is below the minimum is dropped.
SAMPLE_COUNT = {"frame_interval_ms_p50": ("frame_count", 2), "frame_interval_ms_p95": ("frame_count", 2),
                "block_cpu_ms_p50": ("block_count", 1), "block_cpu_ms_p99": ("block_count", 1)}


def sampled(step, key):
    """step[key] when the step observed it over a large enough sample, else None."""
    value = step.get(key)
    if type(value) not in (int, float) or not value >= 0:
        return None
    need = SAMPLE_COUNT.get(key)
    if need is not None:
        field, minimum = need
        count = step.get(field, minimum)
        if type(count) is not int or count < minimum:
            return None
    return value


def frame_interval_values(a_runs, b_runs, key="frame_interval_ms_p95", with_starved=False):
    """Per-run worst frame interval over the interaction steps where the reference shows cadence.

    A cadence step is an interaction step in which at least half of A's runs got at least two
    screen updates. In a cadence step, a run (A or B alike) that got fewer than two updates showed
    the user one frame for the whole step, so its interval there is the step's duration, never less
    than A's median duration for that step: starvation reads as slow and can fail the row, never
    drop out of it. Same-named steps in one run are all judged, worst counting. A run missing a
    cadence step, or a starved step's duration, is MISSING. With interaction steps but no cadence
    step, frame time was requested and not delivered, so every run is MISSING. With no interaction
    step at all the row does not apply (None).

    with_starved=True also returns, per run, the set of cadence steps it starved in, and the
    interaction steps left out because A itself starved in most runs.

    Known limits: the rules compare medians, so a B regression in a minority of runs is not seen
    and there is no tail check; a step A never paints is not judged (B cannot show the user fewer
    frames there than A's one); and INCONCLUSIVE is easy to reach, by design, whenever a step
    cannot be judged."""
    def inter_names(r):
        return {s["name"] for s in steps(r, interaction)}

    def result(va, vb, sa, sb, dropped):
        return (va, vb, sa, sb, dropped) if with_starved else (va, vb)

    na, nb = len(a_runs), len(b_runs)
    names = set().union(*(inter_names(r) for r in a_runs + b_runs)) if a_runs + b_runs else set()
    if not names:
        return result([None] * na, [None] * nb, [None] * na, [None] * nb, [])

    def missing(dropped=()):
        return result([MISSING] * na, [MISSING] * nb, [None] * na, [None] * nb, list(dropped))

    # A and B must be timed the same way. Off-screen the compositor reports no presentation time
    # and Metal updates are timed by their presented handler; a run that timed its updates by
    # presentation is not comparable with one that used the handler.
    def timing_path(r):
        pt = sum(s.get("metal_updates_presented_time", 0) for s in r["steps"])
        ht = sum(s.get("metal_updates_handler_time", 0) for s in r["steps"])
        return "presented" if pt and not ht else "handler" if ht and not pt else "mixed" if pt else None

    if len({timing_path(r) for r in a_runs + b_runs} - {None}) > 1:
        return missing()

    def steps_named(r, n):
        return [s for s in r["steps"] if s["name"] == n]

    def painted(r, n):
        """True when every same-named step of this run got at least two updates; None if absent."""
        v = steps_named(r, n)
        if not v or any(not isinstance(s.get("frame_count"), int) for s in v):
            return None
        return all(s["frame_count"] >= 2 for s in v)

    cadence, dropped = [], []
    for n in sorted(names):
        ok = [painted(r, n) for r in a_runs]
        if sum(1 for x in ok if x) * 2 >= na:
            cadence.append(n)
        elif any(x for x in ok):
            dropped.append(n)
    if not cadence:
        return missing(dropped)

    def a_duration(n):
        d = [s.get("duration_ms") for r in a_runs for s in steps_named(r, n)]
        d = [x for x in d if isinstance(x, (int, float)) and x > 0]
        return statistics.median(d) if d else 0.0

    floor_d = {n: a_duration(n) for n in cadence}
    if any(v <= 0 for v in floor_d.values()):
        return missing(dropped)  # a cadence step A gives no duration for cannot be judged

    def per_run(r):
        worst, starved = None, set()
        for n in cadence:
            v = steps_named(r, n)
            if not v:
                return MISSING, None
            for st in v:
                if not isinstance(st.get("frame_count"), int):
                    return MISSING, None
                x = sampled(st, key)
                if st["frame_count"] < 2 or x is None:
                    d = st.get("duration_ms")
                    if not isinstance(d, (int, float)) or d <= 0:
                        return MISSING, None
                    if floor_d[n] <= 0:
                        return MISSING, None  # no A duration to read the starved step against
                    x = max(float(d), floor_d[n])
                    starved.add(n)
                worst = x if worst is None else max(worst, x)
        return worst, starved

    pa, pb = [per_run(r) for r in a_runs], [per_run(r) for r in b_runs]
    return result([x[0] for x in pa], [x[0] for x in pb], [x[1] for x in pa], [x[1] for x in pb], dropped)


def sparse_step_problems(a_runs, b_runs, dropped, key="frame_interval_ms_p95"):
    """Judge B in the steps the cadence set leaves out, so none of them exempts B.

    A step A paints in some runs but starves in most: B is judged against the A runs that did paint
    it (rule (1) with an interquartile floor), and by the starvation fraction rule. With fewer than
    three painting A runs the step cannot be judged. A step that exists only in B cannot be judged
    either. Returns (problems, unjudgeable), each a list of step descriptions."""
    problems, unjudgeable = [], []
    a_inter = {s["name"] for r in a_runs for s in steps(r, interaction)}
    b_only = sorted({s["name"] for r in b_runs for s in steps(r, interaction)} - a_inter)
    unjudgeable += [f"{n} (an interaction in B only)" for n in b_only]
    for n in dropped:
        painted = []  # per A run that painted every same-named step: its worst interval there
        for r in a_runs:
            v = [st for st in r["steps"] if st["name"] == n]
            xs = [sampled(st, key) if isinstance(st.get("frame_count"), int) and st["frame_count"] >= 2 else None
                  for st in v]
            if v and all(x is not None for x in xs):
                painted.append(max(xs))
        d = [s.get("duration_ms") for r in a_runs for s in r["steps"] if s["name"] == n]
        d = [x for x in d if isinstance(x, (int, float)) and x > 0]
        if len(painted) < 3 or not d:
            unjudgeable.append(f"{n} (A paints it in {len(painted)} runs)")
            continue
        floor_d = statistics.median(d)

        def val(r):
            v = [s for s in r["steps"] if s["name"] == n]
            if not v:
                return None, False
            out, starved = None, False
            for st in v:
                fc = st.get("frame_count")
                if not isinstance(fc, int):
                    return None, False
                x = sampled(st, key) if fc >= 2 else None
                if x is None:
                    dd = st.get("duration_ms")
                    if not isinstance(dd, (int, float)) or dd <= 0:
                        return None, False
                    x, starved = max(float(dd), floor_d), True
                out = x if out is None else max(out, x)
            return out, starved

        vb = [val(r) for r in b_runs]
        if any(x is None for x, _ in vb):
            unjudgeable.append(f"{n} (missing in a B run)")
            continue
        ma, mb, fl = median(painted), median([x for x, _ in vb]), robust_spread(painted)
        fa = 1 - len(painted) / max(1, len(a_runs))
        cb = sum(1 for _, st in vb if st)
        if mb > ma + fl + 2.0:
            problems.append(f"{n} (A paints it in {len(painted)} runs): B {mb:.1f} ms vs A {ma:.1f} + floor {fl:.1f}")
        elif cb >= 2 and cb / len(vb) >= fa + 0.3:
            problems.append(f"{n}: B starved in {cb}/{len(vb)} runs, A in {fa * len(a_runs):.0f}/{len(a_runs)}")
    return problems, unjudgeable


def robust_spread(v):
    """The interquartile range of v (four values or more; the full range below that): a single long
    outlier must not open rule (1)'s floor for the frame-time row."""
    v = sorted(x for x in v if x is not None)
    if len(v) < 4:
        return (v[-1] - v[0]) if len(v) > 1 else 0.0
    q = statistics.quantiles(v, n=4, method="inclusive")
    return q[2] - q[0]


def reference_values(va, sa):
    """A's values for rule (1): only the A runs that starved in no cadence step, because one starved
    A run would put a whole step's duration into A's range and widen the floor to it. MISSING when
    fewer than half of A's runs (and fewer than three) are unstarved."""
    keep = [v for v, s in zip(va, sa) if s is not None and not s and v is not MISSING and v is not None]
    if len(keep) < max(3, (len(va) + 1) // 2):
        return [MISSING]
    return keep


def starvation_problem(sa, sb, cadence_names):
    """Why B starves a cadence step clearly more often than A, or None. Judged per step on the
    fraction of runs: B fails a step when it starved in at least two runs and in a fraction of its
    runs at least 0.3 above A's (the same build starves now and then; a regression starves often).
    A single starved B run is never enough on its own (one-run tolerance, by design); its interval
    still counts in the row."""
    if any(x is None for x in sa + sb) or not sa or not sb:
        return None
    bad = []
    for n in cadence_names:
        fa = sum(1 for s in sa if n in s) / len(sa)
        cb = sum(1 for s in sb if n in s)
        if cb >= 2 and cb / len(sb) >= fa + 0.3:
            bad.append(f"{n}: B starved in {cb}/{len(sb)} runs, A in {fa * len(sa):.0f}/{len(sa)}")
    return "; ".join(bad) or None


def step_value(run, name, key):
    v = [sampled(s, key) for s in run["steps"] if s["name"] == name]
    v = [x for x in v if x is not None]
    return v[0] if v else None


def gfx_requested(run):
    """True or False when the probe recorded whether graphics footprint detail was requested; None
    for a run from a probe that did not record it."""
    return run.get("footprint_detail_requested")


def gfx_values(run, pred, read):
    """Graphics footprint values of the selected steps. A requested measurement that any selected
    step failed to deliver makes the whole run MISSING; one that was not requested is None. A
    measured 0 is a value."""
    sel = steps(run, pred)
    requested = gfx_requested(run)
    if requested is False or not sel:
        return None
    vals = []
    for s in sel:
        status = s.get("gfx_status")
        d, r = s.get("gfx_dirty_mb", -1), s.get("gfx_reclaimable_mb", -1)
        if requested is None and status is None:
            # A probe that did not record the request: a negative value is "not collected".
            if d >= 0 and r >= 0:
                vals.append(read(s))
            continue
        if status != "ok" or d < 0 or r < 0:
            return MISSING
        vals.append(read(s))
    if not vals:
        return MISSING if requested else None
    return max(vals)


def gfx_sum(run, pred):
    return gfx_values(run, pred, lambda s: s["gfx_dirty_mb"] + s["gfx_reclaimable_mb"])


def gfx_max(run, pred, key):
    return gfx_values(run, pred, lambda s: s[key])


def frames_of(run, pred):
    """Frames an editor produced in the matching steps: Metal presents, or drawRect: calls for a
    CPU-drawn editor, so a CPU reference is not read as one that never draws."""
    if cpu_drawn(run):
        return sum(cpu_frames(s) for s in steps(run, pred))
    return ssum(run, pred, "presents")


def incomplete_reopens(per_run):
    """Reopen attempts that failed, or attached but never reached content. Every requested attempt
    is recorded, so a failure counts instead of shrinking the sample the latency is taken from."""
    return sum(1 for r in per_run for x in r if not x.get("ok", True) or x.get("first_content_ms", -1) < 0)


def rejected_resizes(run):
    return sum(1 for s in run["steps"] for x in s.get("resize_results", []) if x != "ok")


def render_errors(runs):
    return sum(r.get("render_errors", 0) for r in runs)


def resize_frames(run):
    return [f for s in run["steps"] for f in s.get("resize_step_frames", [])]


OVERRUN_FIELDS = ("blocks_over_budget", "blocks_over_budget_waiting")


def valid_overrun_counts(total, waiting):
    return type(total) is int and type(waiting) is int and 0 <= waiting <= total


def overrun_count_fits(receipt, total, fields=("block_count",)):
    counts = [receipt[field] for field in fields if field in receipt]
    return all(type(count) is int and total <= count for count in counts) and len(set(counts)) <= 1


def overrun_counts(run):
    run_wide = any(field in run for field in OVERRUN_FIELDS)
    step_total = step_waiting = step_blocks = 0
    for step in run["steps"]:
        total = step.get(OVERRUN_FIELDS[0])
        waiting = step.get(OVERRUN_FIELDS[1], None if run_wide else 0)
        if (not valid_overrun_counts(total, waiting)
                or not overrun_count_fits(step, total, ("block_count", "audio_blocks"))):
            return None, None
        step_total += total
        step_waiting += waiting
        step_blocks += step.get("block_count", step.get("audio_blocks", total))

    if not run_wide:
        return step_total, step_waiting
    total, waiting = (run.get(field) for field in OVERRUN_FIELDS)
    if not valid_overrun_counts(total, waiting) or not overrun_count_fits(run, total):
        return None, None
    unnamed_total = total - step_total
    unnamed_waiting = waiting - step_waiting
    if not valid_overrun_counts(unnamed_total, unnamed_waiting):
        return None, None
    if "block_count" in run and unnamed_total > run["block_count"] - step_blocks:
        return None, None
    return total, waiting


def overrun_receipt_problem(runs):
    if any(overrun_counts(run)[0] is None for run in runs):
        return "overrun counts are missing, invalid, or inconsistent with the step counts"
    if len({OVERRUN_FIELDS[0] in run for run in runs}) > 1:
        return "run-wide and per-step overrun evidence cover different intervals"
    return None


def computing_overruns(run):
    total, waiting = overrun_counts(run)
    return total - waiting if total is not None else None


def processing_timing_problem(runs, require_record=False):
    problem = rt_policy_problem(runs, require_record=require_record)
    if problem:
        return problem
    if not require_record and all(not any(field in r for field in ("block", "rate", *OVERRUN_FIELDS)) for r in runs):
        return None  # Saved audio runs without block geometry retain the legacy comparison.

    deadlines = set()
    for run in runs:
        block, rate = run.get("block"), run.get("rate")
        if (type(block) is not int or block <= 0 or type(rate) not in (int, float)
                or rate <= 0 or (type(rate) is float and not math.isfinite(rate))):
            return "block deadline evidence is missing or invalid"
        deadlines.add(block / Fraction(str(rate) if type(rate) is float else rate))
    if len(deadlines) > 1:
        return "runs used different block deadlines"
    return None


# (metric, reader, epsilon, gated). Gated metrics are lower-is-better and judged against A.
METRICS = [
    # Open = create to the first presented frame with content (or the first drawRect of a CPU
    # editor): the moment a user sees the editor, whichever UI stack drew it.
    ("editor_open_to_content_ms", lambda r: r.get("editor_first_content_ms", -1) if r.get("editor_first_content_ms", -1) >= 0 else None, 2.0, True),
    ("load_ms_warm", None, 1.0, True),            # computed from runs 1..N, see summarize()
    ("max_rss_mb", lambda r: r["max_rss_bytes"] / 1048576, 4.0, True),
    # Close: the wall time of each close the probe drove (reopen closes and the final close).
    ("close_ms", lambda r: median([s["close_ms"] for s in r["steps"] if s.get("close_ms", -1) >= 0]), 5.0, True),
    # Reopen to first content, per reopen attempt that reached content.
    ("reopen_to_content_ms", lambda r: median([x["first_content_ms"] for x in r.get("reopens", [])
                                               if x.get("ok", True) and x.get("first_content_ms", -1) >= 0]), 2.0, True),
    # Footprint after open and after the interaction steps (informational).
    ("footprint_after_open_mb", lambda r: step_value(r, "editor_open", "footprint_end_mb"), 0.0, False),
    ("footprint_after_interaction_mb", lambda r: max([s["footprint_end_mb"] for s in r["steps"]
                                                      if interaction(s) and s.get("footprint_end_mb", -1) > 0] or [0]) or None, 0.0, False),
    # The GPU pool flips between dirty and reclaimable run to run; dirty plus reclaimable is the
    # allocation (gated), dirty is shown beside it. Needs EDITOR_AB_FOOTPRINT_DETAIL=1.
    ("gfx_alloc_after_open_mb", lambda r: gfx_sum(r, named("editor_open")), 4.0, True),
    ("gfx_alloc_after_interaction_mb", lambda r: gfx_sum(r, interaction), 4.0, True),
    ("gfx_dirty_after_interaction_mb", lambda r: gfx_max(r, interaction, "gfx_dirty_mb"), 0.0, False),
    ("interaction_main_ms", lambda r: ssum(r, interaction, "event_ms_total"), 2.0, True),
    ("interaction_main_ms_max_event", lambda r: smax(r, interaction, "event_ms_max"), 1.0, True),
    # Raw frame count: reported, not gated. It grows with how long a step lasts, so the rate below
    # is what is judged.
    ("interaction_presents", lambda r: frames_of(r, interaction), 2.0, False),
    ("interaction_cpu_ms", lambda r: ssum(r, interaction, "cpu_ms"), 10.0, True),
    ("idle_cpu_ms", lambda r: ssum(r, idle_step, "cpu_ms"), 10.0, True),
    ("resize_step_main_ms_p95", lambda r: (lambda v: sorted(v)[int(0.95 * (len(v) - 1))] if v else 0.0)(
        [m for s in r["steps"] for m in s.get("resize_step_main_ms", [])]), 1.0, True),
    # 0.5 ms is a fifth of a 128-sample block at 48 kHz: below that, p99 moves with host load.
    # Audio timing follows the waiting-overrun policy: what is gated is time the audio thread spent
    # on the CPU, which preemption or a blocked thread cannot inflate. Wall-clock p99 and the
    # overruns that waited are reported beside it.
    ("block_cpu_ms_p99_editor_in_use", lambda r: smax_present(r, interaction, "block_cpu_ms_p99"), 0.5, True),
    ("block_ms_p99_editor_in_use", lambda r: smax(r, interaction, "block_ms_p99"), 0.5, False),
    ("blocks_over_budget_computing", computing_overruns, 0.0, True),
    ("blocks_over_budget", lambda r: overrun_counts(r)[0], 0.0, False),
    ("blocks_over_budget_waiting", lambda r: overrun_counts(r)[1], 0.0, False),
    # Informational: not comparable across UI stacks or not lower-is-better.
    ("interaction_inval_full", lambda r: ssum(r, interaction, "inval_full"), 0.0, False),
    ("editor_create_to_attached_ms", lambda r: r["editor_open_ms"], 0.0, False),
    ("editor_first_drawable_ms", lambda r: r["editor_first_frame_ms"], 0.0, False),
    ("interaction_cpu_draws", lambda r: ssum(r, interaction, "cpu_draws"), 0.0, False),
    # Presents per second over the interaction steps: an editor that animates at vsync presents in
    # proportion to how long a step lasts, so a raw per-step count reads a longer step as extra work.
    # Editor layers still alive after the final close once teardown has settled (polled up to 2 s):
    # retention, unlike the 400 ms per-reopen count, which is teardown latency.
    ("layers_alive_after_final_close", lambda r: r.get("layers_alive_after_final_close"), 0.0, True),
    # Audio thread CPU per block, median and tail, with the editor in use and with it closed.
    ("audio_cpu_ms_p50_editor_in_use", lambda r: smax_present(r, interaction, "block_cpu_ms_p50"), 0.02, True),
    ("audio_cpu_ms_p50_editor_closed", lambda r: step_value(r, "audio_editor_closed", "block_cpu_ms_p50"), 0.02, True),
    ("audio_cpu_ms_p99_editor_closed", lambda r: step_value(r, "audio_editor_closed", "block_cpu_ms_p99"), 0.05, True),
    # Reported latency: a UI stack must not add any.
    ("latency_samples_gated", lambda r: r.get("latency_samples"), 0.0, True),
    # Frame time as a user sees it: the spacing of every frame the editor put up (Metal present,
    # drawRect: pass or contents set) during the interaction steps.
    ("frame_interval_ms_p95", lambda r: smax_present(r, interaction, "frame_interval_ms_p95"), 2.0, True),
    # Main-thread time per injected event.
    ("main_ms_per_event", lambda r: (lambda ev, ms: ms / ev if ev else None)(
        ssum(r, interaction, "events"), ssum(r, interaction, "event_ms_total")), 0.2, True),
    ("interaction_presents_per_s", lambda r: (lambda frames, ms: frames * 1000.0 / ms if ms > 0 else None)(
        frames_of(r, interaction), sum(s.get("duration_ms", 0) for s in steps(r, interaction))), 2.0, True),
    ("interaction_cpu_contents", lambda r: ssum(r, interaction, "cpu_contents"), 0.0, False),
    ("latency_samples", lambda r: r["latency_samples"], 0.0, False),
    ("output_rms_db_editor_closed", lambda r: r.get("output_rms_db_editor_closed", float("nan")), 0.0, False),
]


def median(v):
    v = [x for x in v if x is not None and not (isinstance(x, float) and math.isnan(x))]
    return statistics.median(v) if v else None


def spread(v):
    v = [x for x in v if x is not None]
    return (max(v) - min(v)) if len(v) > 1 else 0.0


# Rows a run only has when its script or environment asks for them (a reopen step, a close, the
# footprint detail): absent on both sides they are not applicable rather than inconclusive.
OPTIONAL_ROWS = {"audio_cpu_ms_p50_editor_in_use", "audio_cpu_ms_p50_editor_closed", "audio_cpu_ms_p99_editor_closed",
                 "latency_samples_gated", "frame_interval_ms_p95", "main_ms_per_event",
                 "layers_alive_after_final_close", "interaction_presents_per_s", "close_ms", "reopen_to_content_ms", "gfx_alloc_after_open_mb", "gfx_alloc_after_interaction_mb"}


PROCESSING_TIMING_ROWS = frozenset({"blocks_over_budget_computing", "block_cpu_ms_p99_editor_in_use",
                                   "audio_cpu_ms_p50_editor_in_use", "audio_cpu_ms_p50_editor_closed",
                                   "audio_cpu_ms_p99_editor_closed"})


def summarize(a_runs, b_runs):
    """Metric rows: medians, A/A floor, verdict for gated metrics."""
    rows = []
    starve, frame_dropped, frame_unjudged = None, [], []
    runs = a_runs + b_runs
    processing_bad = processing_timing_problem(runs, require_record=all(map(is_midi_only, runs)))
    overrun_bad = processing_bad or overrun_receipt_problem(runs)
    for name, get, eps, gated in METRICS:
        if name == "load_ms_warm":
            va = [r["load_ms"] for r in a_runs[1:]] or [r["load_ms"] for r in a_runs]
            vb = [r["load_ms"] for r in b_runs[1:]] or [r["load_ms"] for r in b_runs]
        elif name == "frame_interval_ms_p95":
            va, vb, sa, sb, frame_dropped = frame_interval_values(a_runs, b_runs, with_starved=True)
            cad = sorted(set().union(*[x for x in sa + sb if x])) if any(sa + sb) else []
            starve = starvation_problem(sa, sb, cad)
            sparse, sparse_unj = sparse_step_problems(a_runs, b_runs, frame_dropped)
            if sparse:
                starve = "; ".join(x for x in (starve, *sparse) if x)
            if sparse_unj:
                va = [MISSING]
                frame_unjudged = sparse_unj
            va = reference_values(va, sa) if all(x is not None for x in sa) else va
        else:
            va, vb = [get(r) for r in a_runs], [get(r) for r in b_runs]
        missing = any(x is MISSING for x in va + vb)
        absent = [x is None or (isinstance(x, float) and math.isnan(x)) for x in va + vb]
        if name == "load_ms_warm":
            problems = [p for p in map(preload_problem, a_runs + b_runs) if p]
            missing = missing or bool(problems)
        va = [None if x is MISSING else x for x in va]
        vb = [None if x is MISSING else x for x in vb]
        ma, mb = median(va), median(vb)
        floor = robust_spread(va) if name == "frame_interval_ms_p95" else spread(va)
        verdict = "info"
        timing_problem = processing_bad if name in PROCESSING_TIMING_ROWS else None
        if name == "blocks_over_budget_computing":
            timing_problem = overrun_bad
        if timing_problem:
            verdict = "INCONCLUSIVE"
        elif gated and name == "frame_interval_ms_p95" and starve:
            # A definite failure (starvation, or a step judged on its own) stands even when another
            # step cannot be judged; every problem stays in the note.
            verdict = "FAIL"
        elif gated:
            if missing:
                # Requested and not delivered on some run: neither a value nor not-applicable.
                verdict = "INCONCLUSIVE"
            elif all(absent) and name in OPTIONAL_ROWS:
                verdict = "n/a"
            elif any(absent):
                # Observed on some runs and not on others: the median of the rest would hide the
                # runs that saw nothing.
                verdict = "INCONCLUSIVE"
            else:
                verdict = "pass" if mb <= ma + floor + eps else "FAIL"
                # A floor wider than A's median interval cannot see a regression under it: that is
                # not a pass.
                if name == "frame_interval_ms_p95" and verdict == "pass" and ma and floor > ma:
                    verdict = "INSENSITIVE"
        row = {"metric": name, "a": ma, "b": mb, "floor": floor, "eps": eps, "verdict": verdict}
        if timing_problem:
            row["note"] = timing_problem
        if name == "frame_interval_ms_p95" and (starve or frame_dropped or frame_unjudged or verdict == "INSENSITIVE"):
            row["note"] = "; ".join(x for x in (
                starve,
                frame_dropped and f"judged per step (A paints them in few runs): {', '.join(frame_dropped)}",
                frame_unjudged and f"cannot be judged: {', '.join(frame_unjudged)}",
                verdict == "INSENSITIVE" and f"floor {floor:.1f} ms is over A's median {ma:.1f} ms",
            ) if x)
        rows.append(row)
    cold = {"metric": "load_ms_cold (run 0)", "a": a_runs[0]["load_ms"], "b": b_runs[0]["load_ms"],
            "floor": 0.0, "eps": 0.0, "verdict": "info"}
    rows.append(cold)
    return rows


def watch_steps(run):
    return {s["name"]: s for s in run["steps"] if s.get("watch_frames", 0) or "watch" in s.get("note", "")}


def gates(a_runs, b_runs):
    """Behaviour gates. Each: name, verdict (pass/FAIL/INCONCLUSIVE/VOID/FLAG/n/a), evidence."""
    out = []
    midi_only = all(is_midi_only(r) for r in a_runs + b_runs)

    def g(name, verdict, evidence, **extra):
        out.append({"gate": name, "verdict": verdict, "evidence": evidence, **extra})

    def handler_frames(r):
        return sum(s.get("drawables_in_handler", 0) + s.get("presents_in_handler", 0)
                   for s in r["steps"] if interaction(s))
    worst = max(handler_frames(r) for r in b_runs)
    g("input-handler-frames", "pass" if worst == 0 else "FAIL",
      f"B worst run: {worst} drawables/presents inside input handlers or resize steps "
      f"(A worst: {max(handler_frames(r) for r in a_runs)})")

    def close_presents(r):
        return sum(s.get("presents_within_half_refresh", 0) for s in r["steps"] if s["name"] != "editor_open")
    # The reference itself presents twice in a refresh now and then (a resize, a late frame), so
    # the limit is the worst A run, not zero.
    b_close = median([close_presents(r) for r in b_runs])
    if all(cpu_drawn(r) for r in a_runs):
        # A CPU reference has no present timestamps to compare; hold B to the absolute rule.
        g("present-per-refresh", "pass" if b_close == 0 else "FAIL",
          f"B median presents closer than half a refresh: {b_close} (A draws on the CPU; limit 0)")
    else:
        a_worst = max(close_presents(r) for r in a_runs)
        g("present-per-refresh", "pass" if b_close <= a_worst else "FAIL",
          f"B median presents closer than half a refresh: {b_close} (limit: A worst run {a_worst})")

    a_att = max(r.get("attach_frames", -1) for r in a_runs)
    if all(cpu_drawn(r) for r in a_runs):
        a_att = 1  # a CPU reference draws once when it attaches; it takes no drawable
    b_att = median([r.get("attach_frames", -1) for r in b_runs])
    if b_att is None or b_att < 0:
        g("attach-frames", "INCONCLUSIVE", "probe did not report attach_frames")
    else:
        g("attach-frames", "pass" if b_att <= max(1, a_att) else "FAIL",
          f"B median drawables during create+attach: {b_att} (limit max(1, A max {a_att}))")

    b_rf = [f for r in b_runs for f in resize_frames(r)]
    a_rf = [f for r in a_runs for f in resize_frames(r)]
    rej_b, rej_a = sum(rejected_resizes(r) for r in b_runs), sum(rejected_resizes(r) for r in a_runs)
    if rej_b > rej_a:
        g("resize-one-frame", "FAIL", f"resize requests B did not perform: {rej_b} (A {rej_a}); a refused "
                                      "resize presents nothing and must not count as one frame per step")
    elif not b_rf:
        g("resize-one-frame", "INCONCLUSIVE", "no live_resize step in the script")
    elif sum(b_rf) == 0 and all(r and sum(cpu_frames(x) for x in steps(r, named("live_resize"))) for r in b_runs):
        g("resize-one-frame", "INCONCLUSIVE", "B draws on the CPU (no Metal frames to count)")
    else:
        a_cpu = all(cpu_drawn(r) for r in a_runs)
        # A CPU reference records no Metal frames per resize step; then the limit is the rule
        # itself, one frame per step, with the same one-step slack a Metal reference shows.
        a_max = 2 if a_cpu else (max(a_rf) if a_rf else 1)
        ok = statistics.median(b_rf) <= 1 and max(b_rf) <= max(1, a_max)
        g("resize-one-frame", "pass" if ok else "FAIL",
          f"B frames per resize step median {statistics.median(b_rf)} max {max(b_rf)} "
          f"(A median {statistics.median(a_rf) if a_rf else 'n/a'} max {max(a_rf) if a_rf else 'n/a'})")

    def updates(st):
        # What the editor put on screen in the step: Metal presents plus CGImage contents sets, so
        # an editor that repaints by setting layer contents is not read as idle.
        return st.get("presents", st.get("frames", 0)) + st.get("cpu_contents", 0)

    wa = [watch_steps(r) for r in a_runs]
    wb = [watch_steps(r) for r in b_runs]
    names = sorted(set().union(*[w.keys() for w in wa])) if wa else []
    if not names:
        g("idle-static", "INCONCLUSIVE", "no watch step in the script")
        g("animation-parity", "INCONCLUSIVE", "no watch step in the script")
    else:
        static_bad, anim_bad, static_ev, anim_ev = [], [], [], []
        for n in names:
            a_changed = median([w[n]["watch_changed"] for w in wa if n in w])
            b_changed = median([w[n]["watch_changed"] for w in wb if n in w])
            b_presents = median([updates(w[n]) for w in wb if n in w])
            a_pres = [updates(w[n]) for w in wa if n in w]
            if a_changed is None or b_changed is None:
                continue
            if a_changed == 0:
                # A's content is static. If A also presents nothing, B must present nothing; if A
                # keeps presenting unchanged frames anyway (a meter loop), B may match it but not
                # exceed it beyond A's own spread.
                limit = 0 if not any(a_pres) else median(a_pres) + spread(a_pres) + 0.05 * median(a_pres)
                static_ev.append(f"{n}: A static, presents {median(a_pres)}; B presents {b_presents} (limit {limit:.0f})")
                if b_presents and b_presents > limit:
                    static_bad.append(n)
            elif a_changed >= 10:
                anim_ev.append(f"{n}: A changed {a_changed}, B changed {b_changed}")
                if b_changed < a_changed / 2:
                    anim_bad.append(n)
        # n/a: the script's watch steps never show the reference in that state, which is a fact
        # about the editor, not missing evidence.
        g("idle-static", ("FAIL" if static_bad else "pass") if static_ev else "n/a",
          "; ".join(static_ev) or "A animates in every watch step")
        g("animation-parity", ("FAIL" if anim_bad else "pass") if anim_ev else "n/a",
          "; ".join(anim_ev) or "A is static in every watch step")

    ra = median([r.get("output_rms_db_editor_closed") for r in a_runs])
    rb = median([r.get("output_rms_db_editor_closed") for r in b_runs])
    # An overrun whose block spent under half its wall time on the CPU waited (preempted or
    # blocked); on a busy host a default-priority probe thread produces those in either build.
    # The gate counts computing overruns against A's; waiting ones are reported. Run with
    # --rt-audio (a DAW's thread policy) for a verdict that host load cannot move.
    timing_problem = (processing_timing_problem(a_runs + b_runs, require_record=midi_only)
                      or overrun_receipt_problem(a_runs + b_runs))
    over = max((total for total, _ in map(overrun_counts, b_runs) if total is not None), default=0)
    comp_b = max((n for n in map(computing_overruns, b_runs) if n is not None), default=0)
    comp_a = max((n for n in map(computing_overruns, a_runs) if n is not None), default=0)
    overrun_verdict = "pass" if comp_b <= comp_a else "FAIL"
    overrun_evidence = (f"Worst-run computing overruns were {comp_b} for B and {comp_a} for A. "
                        f"B's worst run had {over} total overruns including waits.")
    if midi_only:
        g("audio-unchanged", "n/a", "MIDI-only plug-in: no audio output on either side (recorded bus layout)")
        g("midi-processing-timing", "INCONCLUSIVE" if timing_problem else overrun_verdict,
          timing_problem or overrun_evidence)
    elif ra is None or rb is None:
        g("audio-unchanged", "INCONCLUSIVE", "no editor-closed RMS")
    elif render_errors(a_runs + b_runs):
        g("audio-unchanged", "INCONCLUSIVE", f"render calls failed (A {render_errors(a_runs)}, B "
                                             f"{render_errors(b_runs)} blocks); their output was not recorded")
    elif timing_problem:
        g("audio-unchanged", "INCONCLUSIVE", timing_problem)
    else:
        g("audio-unchanged", "pass" if abs(ra - rb) <= 0.05 and comp_b <= comp_a else "FAIL",
          f"Editor-closed RMS was {ra:.2f} dB for A and {rb:.2f} dB for B. {overrun_evidence}")

    ra_ = [r.get("reopens", []) for r in a_runs]
    rb_ = [r.get("reopens", []) for r in b_runs]
    if not any(rb_) or not any(ra_):
        g("reopen", "n/a", "no reopen step in the script")
    elif incomplete_reopens(rb_) > incomplete_reopens(ra_):
        g("reopen", "FAIL", f"reopen attempts that failed or never showed content: B {incomplete_reopens(rb_)} "
                            f"of {sum(map(len, rb_))}, A {incomplete_reopens(ra_)} of {sum(map(len, ra_))}")
    else:
        def content(rs):
            return [x["first_content_ms"] for r in rs for x in r if x.get("ok", True) and x["first_content_ms"] >= 0]

        def growth(rs, key):
            per = [(r[-1][key] - r[0][key]) / max(1, len(r) - 1) for r in rs if len(r) > 1]
            return median(per) if per else 0.0
        ca, cb = content(ra_), content(rb_)
        a_floor = spread([median([x["first_content_ms"] for x in r]) for r in ra_ if r])
        slow = median(cb) is None or median(ca) is None or median(cb) > median(ca) + a_floor + 2.0
        fa_, fb_ = growth(ra_, "footprint_after_close_mb"), growth(rb_, "footprint_after_close_mb")
        la_, lb_ = growth(ra_, "layers_alive_after_close"), growth(rb_, "layers_alive_after_close")
        # Layers alive 400 ms after a close measure how fast a layer dies, not whether it is kept
        # (a Pulp-UI editor's layers take longer than that and are all gone by 2 s), so they are
        # reported; retention is gated by layers_alive_after_final_close, read once teardown settles.
        # Runs recorded before that count existed carry only the per-reopen count, so for them it
        # stays gated: replaying older evidence must not drop the retention check it was judged by.
        legacy = not all("layers_alive_after_final_close" in r for r in a_runs + b_runs)
        leak = fb_ > fa_ + 2.0 or (legacy and lb_ > la_)
        layer_note = ("gated: these runs have no final-close count" if legacy
                      else "teardown latency, informational")
        g("reopen", "FAIL" if slow or leak else "pass",
          f"reopen to content B {median(cb)} ms vs A {median(ca)} ms (A floor {a_floor:.1f}); per reopen, "
          f"footprint growth B {fb_:.1f} MB vs A {fa_:.1f} MB; layers alive 400 ms after close ({layer_note}) "
          f"growth B {lb_:.1f} vs A {la_:.1f}")

    # The bus layout the probe negotiated. A MIDI-only plug-in (no audio output, note ports) is
    # known from this record, never from measured silence: a synth that goes silent must still
    # fail the audio gates. A and B must negotiate the same layout.
    layouts = [bus_layout(r) for r in a_runs + b_runs]
    if any(layouts):
        same = all(lay == layouts[0] for lay in layouts)
        g("bus-layout", "pass" if same else "FAIL",
          f"A {bus_layout(a_runs[0])}, B {bus_layout(b_runs[0])}"
          + ("" if same else "; the runs did not all negotiate the same buses"))
    if midi_only:
        for name in ("audio-with-editor", "audio-level-spectrum"):
            g(name, "n/a", "MIDI-only plug-in: no audio output on either side (recorded bus layout)")

    # Audio with the editor in use, aligned on the first input event and judged on steady audio
    # only (no parameter change in that step or the one before, on either side): B against A must
    # null as deeply as A's own runs null against each other (within 3 dB).
    if not midi_only and all("_wav" in r for r in a_runs + b_runs) and len(a_runs) > 1:
        scripted = scripted_audio_steps(a_runs)
        aa_full = [steady_null_db(a_runs[0], r, scripted) for r in a_runs[1:]]
        ab = [steady_null_db(a_runs[0], r, scripted) for r in b_runs]
        aa = [x[0] for x in aa_full]
        lags = [round(x[1], 1) for x in ab if x[1] is not None]
        aa_m, ab_m = median(aa), median([x[0] for x in ab])

        def lag_rows(rows):
            return [{"event_lag_ms": x[3], "refined_lag_ms": x[1],
                     "shift_samples": (None if x[1] is None or x[3] is None
                                       else int(round((x[1] - x[3]) * 48000 / 1000)))} for x in rows]

        def shifted(rows):
            return sum(1 for r in rows if r["shift_samples"])

        lag_detail = {"a_vs_a": lag_rows(aa_full), "b_vs_a": lag_rows(ab)}
        unjudged = [f"{side} run {i + (1 if side == 'A/A' else 0)}"
                    for side, rows in (("A/A", aa_full), ("B", ab)) for i, x in enumerate(rows) if x[0] is None]
        far = [f"{side} run {i + (1 if side == 'A/A' else 0)}: {x[3]:.0f} ms"
               for side, rows in (("A/A", aa_full), ("B", ab))
               for i, x in enumerate(rows) if x[3] is not None and abs(x[3]) > EVENT_LAG_BOUND_MS]
        if render_errors(a_runs + b_runs):
            g("audio-with-editor", "INCONCLUSIVE", "render calls failed, so the recorded output has gaps")
        elif aa_m is None or ab_m is None:
            g("audio-with-editor", "INCONCLUSIVE", "runs lack the event or audio-start timing to align")
        elif unjudged:
            g("audio-with-editor", "INCONCLUSIVE",
              f"runs that could not be aligned or had too little steady audio ({', '.join(unjudged)}); "
              f"a median over the rest would hide them", lags=lag_detail)
        elif far:
            g("audio-with-editor", "VOID",
              f"first input event more than {EVENT_LAG_BOUND_MS:.0f} ms from A's on the output timeline "
              f"({'; '.join(far)}): the alignment rests on that event alone, and steady audio that "
              f"repeats can null at a wrong lag, so the null cannot be trusted", lags=lag_detail)
        else:
            g("audio-with-editor", "pass" if ab_m <= aa_m + 3.0 else "FAIL",
              f"null over steady audio, per steady step at the better of the audio-start and first-event "
              f"alignments (each refined within +-{STEADY_LAG_REFINE_SAMPLES} samples), pooled over steps: "
              f"B vs A {ab_m:.1f} dB, "
              f"A vs A {aa_m:.1f} dB; "
              f"lags applied to B (ms): {lags}; runs whose refined lag moved off the event lag: "
              f"B {shifted(lag_detail['b_vs_a'])}/{len(ab)}, A/A {shifted(lag_detail['a_vs_a'])}/{len(aa_full)}. "
              f"Coarse: real-time jitter limits A's own null, so this "
              f"catches gross changes only; audio identity needs an offline replay of the same "
              f"parameter changes", lags=lag_detail)

    # Every open must reach content. The timing rows compare medians, so one open in ten that never
    # shows content would pass them; this gate names it instead.
    if any("editor_first_content_ms" in r for r in a_runs + b_runs):
        miss_a, miss_b = first_content_misses(a_runs), first_content_misses(b_runs)
        g("first-content", "FLAG" if miss_a or miss_b else "pass",
          f"runs whose editor never reported first content: A {len(miss_a)} of {len(a_runs)}, "
          f"B {len(miss_b)} of {len(b_runs)}")

    # Only a negotiated MIDI-only layout opts into the functional MIDI gate.
    if midi_only:
        verdict, evidence = midi_output_verdict(a_runs, b_runs)
        g("midi-output", verdict, evidence)

    # Audio level and spectrum per step, which judges what a null cannot (a synth that does not null
    # against itself still has a stable level and spectrum): B inside A's run-to-run range.
    if not midi_only and all("_wav" in r for r in a_runs + b_runs) and len(a_runs) > 1:
        probs, judged, floor, unstable = level_spectrum_problems(a_runs, b_runs)
        if render_errors(a_runs + b_runs):
            g("audio-level-spectrum", "INCONCLUSIVE", "render calls failed, so the recorded output has gaps")
        elif not judged:
            g("audio-level-spectrum", "INCONCLUSIVE", "no step has timed audio to judge")
        else:
            g("audio-level-spectrum", "FAIL" if probs else "pass",
              f"{judged} steps judged ({unstable} left out: A does not reproduce their level); level "
              f"floor (median width of A's run range) {floor:.2f} dB"
              + ("; " + "; ".join(probs[:6]) if probs else ""))

    def after_close(r):
        return sum(s.get("drawables_no_window", 0) for s in r["steps"]
                   if s["name"] in ("end", "final_close") or s["name"].startswith("reopen_close_"))
    if any("drawables_no_window" in s for r in b_runs for s in r["steps"]):
        wa_, wb_ = max(after_close(r) for r in a_runs), max(after_close(r) for r in b_runs)
        g("no-window-after-close", "pass" if wb_ <= wa_ else "FAIL",
          f"drawables taken by a layer in no window once the editor closed (worst run): B {wb_}, A {wa_}")

    bad_state = sum(1 for r in b_runs if not r.get("state_ok"))
    g("state", "pass" if bad_state == 0 else "FAIL", f"B runs whose state did not round-trip: {bad_state}")
    return out


def _lum(thumb):
    return [int(thumb[i:i + 2], 16) for i in range(0, len(thumb), 2)]


def _diff(a, b):
    return sum(abs(x - y) for x, y in zip(a, b)) / max(1, len(a))


def is_open_step(step):
    return step == "editor_open" or (step.startswith("reopen_") and not step.startswith("reopen_close_"))


def flashes(frames, threshold=1.5, max_len=3):
    """Runs of 1-3 frames that differ from the frame before and the frame after while those two
    agree: something showed briefly and went away (a cleared canvas, a popup shown for one frame).

    Each open (the first and every reopen) starts a new editor instance, so its first frames are
    never compared with the previous instance's last frame: an editor that warms up into the same
    picture it closed on is not flashing."""
    lum = [_lum(f["thumb"]) for f in frames]
    seg, k = [], 0
    for j, f in enumerate(frames):
        if j > 0 and is_open_step(f["step"]) and frames[j - 1]["step"] != f["step"]:
            k += 1
        seg.append(k)
    size = [(f["w"], f["h"], seg[j]) for j, f in enumerate(frames)]
    out, i = [], 1
    while i < len(frames) - 1:
        hit = None
        for k in range(1, max_len + 1):
            j = i + k - 1
            if j + 1 >= len(frames) or len(set(size[i - 1:j + 2])) != 1:
                break
            a, b, e = _diff(lum[i - 1], lum[i]), _diff(lum[j], lum[j + 1]), _diff(lum[i - 1], lum[j + 1])
            if a > threshold and b > threshold and e < min(a, b) / 3:
                hit = {"index": i, "frames": k, "step": frames[i]["step"]}
                break
        if hit:
            out.append(hit)
            i += hit["frames"] + 1
        else:
            i += 1
    return out


def frame_evidence_problem(check, side):
    """Why one --check-frames run cannot support the frame gates, or None. Every open reports the
    frames it presented in the window (expected), read back (observed) and failed to read back."""
    opens = [("open", check.get("opens_frames"))] + [(f"reopen {x.get('index')}", x) for x in check.get("reopens", [])]
    for name, o in opens:
        if not isinstance(o, dict):
            return f"{side} {name}: no frame accounting recorded"
        if o.get("frames_unreadable", 0) > 0:
            return f"{side} {name}: {o['frames_unreadable']} of {o.get('frames_expected')} presented frames could not be read back"
        if o.get("frames_expected", 0) > 0 and o.get("frames_observed", 0) == 0:
            return f"{side} {name}: presented {o['frames_expected']} frames, none read back"
    return None


def frame_gates(a_check, b_check):
    """Gates over every presented frame of one --check-frames run per build."""
    out = []

    def g(name, verdict, evidence):
        out.append({"gate": name, "verdict": verdict, "evidence": evidence})

    # Judge only frames a user could see: presented while the layer was in the host window. A
    # layer with no window (an AU view drawing before it is attached, or a driver still running
    # after close) reaches no screen; runs recorded before the flag existed count every frame.
    fa = [f for f in a_check.get("checked_frames", []) if f.get("in_window", True)]
    fb = [f for f in b_check.get("checked_frames", []) if f.get("in_window", True)]
    names = ("no-empty-frame", "close-clean", "no-flash", "size-stable")
    if not b_check:
        for n in names:
            g(n, "INCONCLUSIVE", "no --check-frames run")
        return out
    blind = frame_evidence_problem(a_check, "A") or frame_evidence_problem(b_check, "B")
    if blind:
        for n in names:
            g(n, "INCONCLUSIVE", blind)
        return out
    if not fb:
        if cpu_drawn(b_check):
            for n in names:
                g(n, "n/a", "B drew on the CPU and presented no Metal frame")
        else:
            for n in names:
                g(n, "INCONCLUSIVE", "B presented no readable in-window frame and did not draw on the CPU")
        return out
    # Each open (the first one, then every reopen_<k>) may present blank frames before its first
    # content; after that, a uniform frame is an empty frame the user saw.
    # Blank: a uniform fill, or background only (under 2% of pixels away from the dominant colour,
    # which a few lines of chrome on a cleared canvas do not lift).
    def blank(f):
        return f["uniform"] or f.get("nondominant_pct", 100.0) < 2.0

    def is_open(step):
        return step == "editor_open" or (step.startswith("reopen_") and not step.startswith("reopen_close_"))
    empty, seen_content, never = [], False, False
    for i, f in enumerate(fb):
        if is_open(f["step"]) and (i == 0 or fb[i - 1]["step"] != f["step"]):
            if i > 0 and not seen_content:
                never = True
            seen_content = False
        if not blank(f):
            seen_content = True
        elif seen_content and f["step"] not in ("end", "final_close") and not f["step"].startswith("reopen_close_"):
            empty.append(f)
    if not seen_content:
        never = True
    g("no-empty-frame", "pass" if not empty and not never else "FAIL",
      f"B uniform frames after first content: {len(empty)}"
      + (f" (steps: {sorted(set(f['step'] for f in empty))})" if empty else "")
      + ("; an open of B never presented content" if never else ""))
    def closing_blanks(frames):
        return sum(1 for f in frames if (f["uniform"] or f.get("nondominant_pct", 100.0) < 2.0)
                   and (f["step"] in ("end", "final_close") or f["step"].startswith("reopen_close_")))
    cb_, ca_ = closing_blanks(fb), closing_blanks(fa)
    g("close-clean", "pass" if cb_ <= ca_ else "FAIL",
      f"blank frames presented while the editor closes: B {cb_}, A {ca_}")
    fla, flb = flashes(fa) if fa else [], flashes(fb)
    g("no-flash", "pass" if len(flb) <= len(fla) else "FAIL",
      f"B flashes {len(flb)} (A {len(fla)})"
      + (f"; B steps: {sorted(set(x['step'] for x in flb))}" if flb else ""))
    opens = {}
    for f in fb:
        if is_open(f["step"]):
            opens.setdefault(f["step"], []).append(f)
    if not opens:
        g("size-stable", "INCONCLUSIVE", "no frame presented while the editor opened")
    else:
        bad, quarter = [], 0
        for step, fs in opens.items():
            settled = (fs[-1]["w"], fs[-1]["h"])
            other = [f for f in fs if (f["w"], f["h"]) != settled]
            # A frame at half the settled width and height drew at 1x into a 2x window.
            quarter += sum(1 for f in other if 2 * f["w"] == settled[0] and 2 * f["h"] == settled[1])
            if other:
                bad.append(f"{step}: first {fs[0]['w']}x{fs[0]['h']}, settled {settled[0]}x{settled[1]}, "
                           f"{len(other)} frame(s) at another size")
        g("size-stable", "pass" if not bad else "FAIL",
          ("; ".join(bad) or f"{len(opens)} open(s), each presented only at its settled size")
          + f"; quarter-size in-window frames: {quarter}")
    return out


def verdict_of(rows, gate_rows):
    vs = [r["verdict"] for r in rows if r["verdict"] in ("pass", "FAIL", "INCONCLUSIVE", "INSENSITIVE")] + [g["verdict"] for g in gate_rows]
    # FLAG (an editor never reached content) is a failure; VOID (the null cannot be trusted) is
    # inconclusive. Neither may fall through to exit 0, which means every gate passed.
    if "FAIL" in vs or "FLAG" in vs:
        return 1
    if "INCONCLUSIVE" in vs or "INSENSITIVE" in vs or "VOID" in vs:
        return 3
    return 0


def read_wav(path):
    data = Path(path).read_bytes()
    i = data.index(b"data") + 8
    n = (len(data) - i) // 4
    return struct.unpack(f"<{n}f", data[i:i + n * 4])


# math.sumprod (Python 3.12) runs the sum of products in C; the fallback is the same sum.
_sumprod = getattr(math, "sumprod", None) or (lambda p, q: sum(map(operator.mul, p, q)))


def null_energies(a, b, channels, intervals, lag, stride=1):
    """(energy of A, energy of A minus B) over every stride-th frame of `intervals`, B read `lag`
    frames later. The intervals are half-open (lo, hi) frame ranges of A, in order, that B covers at
    that lag; the stride counts through them as through one list of frames."""
    sig = res = 0.0
    phase = 0
    for lo, hi in intervals:
        start = lo + phase
        phase = (start - hi) % stride
        for c in range(channels):
            x = a[start * channels + c:hi * channels:stride * channels]
            y = b[(start + lag) * channels + c:(hi + lag) * channels:stride * channels]
            d = tuple(map(operator.sub, x, y))
            sig += _sumprod(x, x)
            res += _sumprod(d, d)
    return sig, res


def first_event_ms(run):
    """Probe-clock time of the first injected input event, or None."""
    t = [sp[0] for s in run["steps"] for sp in s.get("event_spans", [])]
    return min(t) if t else None


def aligned_null_db(a_run, b_run, rate=48000, channels=2, refine_ms=5.0, min_overlap_s=0.5):
    """Null residual of B against A (dB) after lining both outputs up on their first input event.

    Each run's output WAV starts at its own first audio block; an editor that opens later shifts
    every scripted parameter change later on that timeline, which reads as an audio difference
    when it is only an open-time difference. The event times give the shift; a search of
    +-refine_ms around it then finds the sample lag that nulls best (the input signal is locked to
    the audio start, so the carrier and the events cannot both line up to the sample).

    Every channel counts, and every lag is scored over the same frames of A: the span after the
    event that B covers at every lag in the search. The score is residual energy over A's energy
    on that span, so a lag cannot win by overlapping less. Returns (residual_db, lag_ms applied to
    B), or (None, None) without the timing to align or without min_overlap_s of common audio."""
    ea, eb = first_event_ms(a_run), first_event_ms(b_run)
    if ea is None or eb is None or a_run.get("audio_start_ms", -1) < 0 or b_run.get("audio_start_ms", -1) < 0:
        return None, None
    oa, ob = ea - a_run["audio_start_ms"], eb - b_run["audio_start_ms"]
    a, b = read_wav(a_run["_wav"]), read_wav(b_run["_wav"])
    fa, fb = len(a) // channels, len(b) // channels
    start = max(0, int(oa * rate / 1000))
    center = int(round((ob - oa) * rate / 1000))
    span = int(refine_ms * rate / 1000)
    lags = range(center - span, center + span + 1)
    # Frames k of A that B covers (0 <= k + lag < fb) at every searched lag.
    first = max(start, -lags[0])
    last = min(fa, fb - lags[-1])
    if last - first < int(min_overlap_s * rate):
        return None, None

    def ratio(lag, lo, hi, step):
        sig, res = null_energies(a, b, channels, [(lo, hi)], lag, step)
        return res / sig if sig > 0 else math.inf

    # Coarse search on the first 0.25 s of the common span, every 4th frame.
    coarse_end = min(last, first + rate // 4)
    best = min(lags, key=lambda lag: ratio(lag, first, coarse_end, 4))
    r = ratio(best, first, last, 1)
    if math.isinf(r):
        return None, None
    # Below -100 dB both sides are identical for any purpose here; clamp so float noise between
    # two bit-identical renders cannot decide the comparison.
    return max(-100.0, 10 * math.log10(r + 1e-30)), best * 1000.0 / rate


def scripted_audio_steps(a_runs, rate=48000, channels=2, threshold_db=-20.0, null_check=True):
    """Names of the steps in which the script itself changes the audio: a recorded parameter change,
    or audio that A's own runs do not reproduce (A run 1.. against A run 0 nulls worse than
    threshold_db in the step: a state change such as a mode or mix that is not a host parameter),
    plus the steps on either side of each, where the change's start or tail lands. A's runs are
    the reference, so a disturbance only B has cannot hide here."""
    a0 = a_runs[0]
    names = [s["name"] for s in a0["steps"]]
    hit = {s["name"] for r in a_runs for s in r["steps"] if s.get("changed") or s.get("params_changed")}
    timed = all("start_ms" in s and "end_ms" in s for s in a0["steps"])
    if null_check and timed and len(a_runs) > 1 and "_wav" in a0:
        wa = read_wav(a0["_wav"])
        fa = len(wa) // channels
        per = {}
        for r in a_runs[1:]:
            _, lag_ms = aligned_null_db(a0, r, rate, channels)
            if lag_ms is None:
                continue
            lag = int(round(lag_ms * rate / 1000))
            w = read_wav(r["_wav"])
            fb = len(w) // channels
            for s in a0["steps"]:
                lo = max(0, -lag, int((s["start_ms"] - a0["audio_start_ms"]) * rate / 1000))
                hi = min(fa, fb - lag, int((s["end_ms"] - a0["audio_start_ms"]) * rate / 1000))
                sig = res = 0.0
                for k in range(lo, hi, 4):
                    for c in range(channels):
                        x = wa[k * channels + c]
                        d = x - w[(k + lag) * channels + c]
                        sig += x * x
                        res += d * d
                if sig > 0:
                    per.setdefault(s["name"], []).append(10 * math.log10(res / sig + 1e-30))
        hit |= {n for n, v in per.items() if statistics.median(v) > threshold_db}
    out = set()
    for i, n in enumerate(names):
        if n in hit:
            out.update(names[max(0, i - 1):i + 2])
    return out | hit


def unsteady_spans(run, scripted):
    """Probe-clock spans, on this run's own timeline, of the steps named in scripted."""
    return [(s["start_ms"], s["end_ms"]) for s in run["steps"]
            if s["name"] in scripted and "start_ms" in s and "end_ms" in s]


STEADY_LAG_REFINE_SAMPLES = 2


def bus_layout(run):
    """The buses the probe negotiated ({audio_in, audio_out, note_in, note_out} channel and port
    counts), or None for a run that did not record them."""
    lay = run.get("bus_layout")
    return dict(lay) if isinstance(lay, dict) else None


def is_midi_only(run):
    lay = bus_layout(run)
    return (lay is not None and lay.get("audio_out") == 0 and lay.get("note_out", 0) > 0
            and not lay.get("audio_outputs"))


def midi_events(run):
    """Validate a complete continuous observation before using any of its events."""
    frames, block = run.get("midi_frames"), run.get("block")
    if not is_midi_only(run):
        raise ValueError("not a MIDI-only layout")
    if run.get("midi_complete") is not True or render_errors([run]):
        raise ValueError("MIDI observation is incomplete (output capture, render or stimulus)")
    if type(frames) is not int or type(block) is not int or block <= 0 or frames <= 0 or frames % block:
        raise ValueError("missing or invalid continuous sample extent")
    layout = bus_layout(run)
    dialects = run.get("midi_input_dialects")
    if (not isinstance(dialects, list) or len(dialects) != layout["note_in"]
            or any(d not in ("clap", "midi1", "mpe", "midi2") for d in dialects)):
        raise ValueError("missing or invalid MIDI input dialects")
    changes = run.get("midi_param_changes")
    change_steps = [step for step in run["steps"] for op in step.get("ops", []) if op == "set_param"]
    if not isinstance(changes, list) or len(changes) != len(change_steps):
        raise ValueError("missing or incomplete MIDI parameter schedule")
    previous = -1
    for change in changes:
        if not isinstance(change, list) or len(change) != 3:
            raise ValueError("invalid MIDI parameter change")
        frame, param, value = change
        if (type(frame) is not int or not previous < frame < frames or frame % block
                or type(param) is not int or not 0 <= param <= 0xffffffff
                or type(value) not in (int, float) or not math.isfinite(value)):
            raise ValueError("invalid MIDI parameter change")
        previous = frame
    events = run.get("midi_out")
    if not isinstance(events, list):
        raise ValueError("missing continuous midi_out array")
    out, previous = [], -1
    for ev in events:
        if not isinstance(ev, list) or len(ev) < 4:
            raise ValueError("invalid MIDI event")
        frame, port, kind, *data = ev
        if (type(frame) is not int or not previous <= frame < frames or frame < 0
                or type(port) is not int or not 0 <= port < layout["note_out"]):
            raise ValueError("invalid event frame or port")
        if any(type(x) not in (int, float) or not math.isfinite(x) for x in data):
            raise ValueError("invalid event payload")
        if kind in ("note-on", "note-off"):
            # CLAP permits a wildcard note ID on Note On, but requires a channel and key.
            minimum_address = 0 if kind == "note-on" else -1
            valid = (len(data) == 4 and all(x == int(x) for x in data[:3])
                     and -1 <= data[0] <= 2147483647 and minimum_address <= data[1] <= 15
                     and minimum_address <= data[2] <= 127 and 0 <= data[3] <= 1)
        elif kind in ("midi", "midi2", "sysex"):
            size = {"midi": 3, "midi2": 4}.get(kind)
            limit = 0xffffffff if kind == "midi2" else 255
            valid = (bool(data) and (size is None or len(data) == size)
                     and all(x == int(x) and 0 <= x <= limit for x in data))
        else:
            valid = False
        if not valid:
            raise ValueError("unsupported or malformed MIDI payload")
        previous = frame
        out.append(tuple(ev))
    for step in run["steps"]:
        lo, hi = step.get("midi_begin_frame"), step.get("midi_end_frame")
        if (type(lo) is not int or type(hi) is not int or not 0 <= lo <= hi <= frames
                or lo % block or hi % block or not isinstance(step.get("midi_out"), list)):
            raise ValueError("missing or invalid step MIDI observation")
        if step["midi_out"] != [e for e in events if lo <= e[0] < hi]:
            raise ValueError("step MIDI observation differs from the continuous stream")
    for (frame, _, _), step in zip(changes, change_steps):
        if not step["midi_begin_frame"] <= frame < step["midi_end_frame"]:
            raise ValueError(f"MIDI parameter change at sample {frame} is outside its set_param step")
    return out


def midi_positions(events):
    positions = defaultdict(list)
    for i, event in enumerate(events):
        positions[event[1:]].append((event[0], i))
    return positions


def next_midi_match(event, positions, after, tolerance):
    """Find the first unused occurrence of this payload within the timing tolerance."""
    frame = event[0]
    occurrences = positions.get(event[1:], ())
    lower = (frame - tolerance, 0)
    if after is not None:
        lower = max(lower, (after[0], after[1] + 1))
    pos = bisect_left(occurrences, lower)
    if pos < len(occurrences) and occurrences[pos][0] <= frame + tolerance:
        return occurrences[pos]
    return None


def midi_closest_occurrences(frames, occurrences, tolerance):
    """Choose the closest reference copies while reserving a match for each later frame."""
    latest, end = [], len(occurrences)
    for frame in reversed(frames):
        end = bisect_left(occurrences, (frame + tolerance + 1, 0), hi=end) - 1
        latest.append(end)
    chosen, start = [], 0
    for frame, end in zip(frames, reversed(latest)):
        right = bisect_left(occurrences, (frame, 0), lo=start, hi=end + 1)
        if right > start and (right > end or frame - occurrences[right - 1][0] <= occurrences[right][0] - frame):
            right = bisect_left(occurrences, (occurrences[right - 1][0], 0), lo=start, hi=right)
        chosen.append(occurrences[right][1])
        start = right + 1
    return chosen


def midi_approximate_occurrences(occurrences, tolerance):
    """Match timed copies between exact anchors."""
    if not occurrences or any(not sequence for sequence in occurrences):
        return ()
    anchor = min(occurrences, key=lambda seq: (len(seq), [frame for frame, _ in seq]))
    frames = []
    starts = [0] * len(occurrences)
    for frame, _ in anchor:
        matches = [bisect_left(seq, (frame - tolerance, 0), lo=start)
                   for seq, start in zip(occurrences, starts)]
        if all(index < len(seq) and seq[index][0] <= frame + tolerance
               for seq, index in zip(occurrences, matches)):
            starts = [index + 1 for index in matches]
            frames.append(frame)
    # Closest copies can leave early optional events in their own timing windows.
    indices = [midi_closest_occurrences(frames, seq, tolerance) for seq in occurrences]
    return zip(frames, zip(*indices))


def midi_repeatable_events(a_lists, tolerance):
    """Reserve exact occurrences before matching the remaining time windows."""
    positions = [midi_positions(events) for events in a_lists]
    slots = []
    for payload in set.intersection(*(set(p) for p in positions)):
        occurrences = [position[payload] for position in positions]
        exact = Counter(frame for frame, _ in occurrences[0])
        for seq in occurrences[1:]:
            exact &= Counter(frame for frame, _ in seq)
        starts = [0] * len(occurrences)
        for frame, count in [*sorted(exact.items()), (None, 0)]:
            ends = [len(seq) if frame is None else bisect_left(seq, (frame, 0), lo=start)
                    for seq, start in zip(occurrences, starts)]
            gaps = [seq[start:end] for seq, start, end in zip(occurrences, starts, ends)]
            slots.extend(((time, *payload), indices)
                         for time, indices in midi_approximate_occurrences(gaps, tolerance))
            for offset in range(count):
                slots.append(((frame, *payload),
                              tuple(seq[end + offset][1] for seq, end in zip(occurrences, ends))))
            starts = [end + count for end in ends]
    slots.sort()
    if not slots:
        return [], [()] * len(a_lists)
    events, indices = zip(*slots)
    return list(events), list(zip(*indices))


def midi_variable_intervals(residuals, tolerance):
    """Bound variability for each payload independently of other output in the same interval."""
    frames = defaultdict(set)
    for events in residuals:
        for event in events:
            frames[None].add(event[0])
            frames[event[1:]].add(event[0])
    intervals = {}
    for payload, positions in frames.items():
        starts, ends = [], []
        for frame in sorted(positions):
            start, end = frame - tolerance, frame + tolerance
            if ends and start <= ends[-1]:
                ends[-1] = end
            else:
                starts.append(start)
                ends.append(end)
        intervals[payload] = starts, ends
    return intervals


def midi_interval_keys(event, intervals):
    keys = []
    for payload in (None, event[1:]):
        starts, ends = intervals.get(payload, ((), ()))
        i = bisect_right(starts, event[0]) - 1
        keys.append((payload, i if i >= 0 and event[0] <= ends[i] else -1))
    return keys


def midi_count_ranges(counts):
    return {key: (min(c[key] for c in counts), max(c[key] for c in counts))
            for key in set().union(*counts)}


def midi_match_bounds(repeatable, events, tolerance):
    """Earliest and latest timed assignments that leave room for all occurrences of a payload."""
    positions = midi_positions(events)
    earliest, last = [], {}
    for event in repeatable:
        payload = event[1:]
        match = next_midi_match(event, positions, last.get(payload), tolerance)
        if match is None:
            return None
        last[payload] = match
        earliest.append(match[1])
    latest, following = [], {}
    for event in reversed(repeatable):
        frame, payload = event[0], event[1:]
        occurrences = positions[payload]
        end = (frame + tolerance + 1, 0)
        bound = min(end, following.get(payload, end))
        match = occurrences[bisect_left(occurrences, bound) - 1]
        following[payload] = match
        latest.append(match[1])
    return earliest, latest[::-1]


def midi_count_keys(event, intervals):
    """Apply interval, total and payload counts to the same occurrence assignment."""
    return [*midi_interval_keys(event, intervals), (None, None), (event[1:], None)]


class MidiUncertainOccurrences:
    """Reversible, one-to-one timing matches into at least one uncertain reference stream."""

    def __init__(self, references, tolerance):
        self.positions = [midi_positions(events) for events in references]
        self.tolerance = tolerance
        self.last = [{} for _ in references]
        self.possible = [True] * len(references)
        self.history = []

    def take(self, event):
        if event is None:  # The candidate's own timing window crosses the observation boundary.
            self.history.append(None)
            return True
        payload = event[1:]
        previous = [last.get(payload) for last in self.last]
        matches = [next_midi_match(event, positions, after, self.tolerance) if possible else None
                   for positions, after, possible in zip(self.positions, previous, self.possible)]
        if not any(match is not None for match in matches):
            return False
        # All windows have the same width and events arrive in sample order. The earliest
        # available occurrence leaves the most room for later events; no matching search is needed.
        self.history.append((payload, previous, self.possible))
        self.possible = [match is not None for match in matches]
        for last, match in zip(self.last, matches):
            last[payload] = match
        return True

    def release(self):
        saved = self.history.pop()
        if saved is not None:
            payload, previous, self.possible = saved
            for last, after in zip(self.last, previous):
                last[payload] = after


def midi_assignment(repeatable, events, bounds, intervals, ranges, tolerance, predecessors=None, spend=None,
                    optional=None):
    """Return matched indices, False if impossible, or None if the search runs out.

    Optional output must cross its own observation boundary or consume one uncertain
    reference occurrence within tolerance, without satisfying a minimum count.
    """
    keys = [midi_count_keys(event, intervals) for event in events]
    totals = Counter(key for pair in keys for key in pair)
    residual_room = Counter({key: hi for key, (_, hi) in ranges.items()})
    match_room = Counter({key: count - ranges.get(key, (0, 0))[0] for key, count in totals.items()})
    if any(totals[key] < lo for key, (lo, _) in ranges.items()):
        return False

    slots = defaultdict(list)
    for j, event in enumerate(repeatable):
        slots[event[1:]].append(j)
    payloads = [event[1:] for event in events]
    used = Counter()
    lo, hi = bounds
    history, matched = [], [-1] * len(repeatable)
    predecessors = predecessors or {}
    boundary, uncertain = optional if optional is not None else ([False] * len(events), [])
    optional_matches = MidiUncertainOccurrences(uncertain, tolerance)

    def leave_unmatched(i, allow_residual=True):
        payload = payloads[i]
        slot = slots[payload][used[payload]] if used[payload] < len(slots[payload]) else None
        if slot is not None and i >= hi[slot]:
            return False
        if allow_residual and all(residual_room[k] > 0 for k in keys[i]):
            residual_room.subtract(keys[i])
            history.append(None)
            return True
        if (optional is not None and all(match_room[k] > 0 for k in keys[i])
                and optional_matches.take(None if boundary[i] else events[i])):
            # A censored occurrence may be ignored, but cannot satisfy a minimum count.
            match_room.subtract(keys[i])
            history.append(-1)
            return True
        return False

    # Prefer an early match, then reconsider it only if a later occurrence can take its place.
    # Bound ambiguous searches on dense captures without treating exhausted searches as parity.
    budget = max(4096, 8 * len(events))
    while len(history) < len(events):
        i = len(history)
        payload = payloads[i]
        slot = slots[payload][used[payload]] if used[payload] < len(slots[payload]) else None
        before = predecessors.get(slot)
        if spend is not None and not spend(1 + (len(before) if before else 0)):
            return None
        if (slot is not None and lo[slot] <= i <= hi[slot] and all(match_room[k] > 0 for k in keys[i])
                and (not before or all(matched[j] >= 0 for j in before))):
            used[payload] += 1
            match_room.subtract(keys[i])
            history.append(slot)
            matched[slot] = i
            continue
        if leave_unmatched(i):
            continue
        while history:
            budget -= 1
            if not budget or (spend is not None and not spend()):
                return None
            slot = history.pop()
            i = len(history)
            if slot == -1:
                match_room.update(keys[i])
                optional_matches.release()
                continue
            if slot is None:
                residual_room.update(keys[i])
            else:
                used[payloads[i]] -= 1
                match_room.update(keys[i])
                matched[slot] = -1
            if leave_unmatched(i, allow_residual=slot is not None):
                break
        else:
            return False
    return matched


def midi_order_matches(repeatable, references, candidate, intervals, ranges, tolerance, optional=None):
    # Require an order if every reference can assign its occurrences that way and at least one
    # cannot assign them in reverse. A duplicate counts as a witness only if the entire stream
    # still fits the timing and residual counts. Indices retain emission order at one frame.
    def emission_order(selected):
        return sorted(range(len(selected)), key=selected.__getitem__)

    _, (lo, hi), selected = candidate
    sequence = emission_order(selected)
    reference_order = emission_order(references[0][2])
    if all(emission_order(indices) == reference_order for _, _, indices in references[1:]):
        if reference_order == sequence:
            return True
        if lo == hi and any(earliest == latest for _, (earliest, latest), _ in references):
            # A fixed inversion stays within the pair window because both assignments fit timing.
            return False

    # Pair enumeration and witness searches share the same budget.
    probe_budget = max(65536, 32 * len(candidate[0]))

    def spend(work=1):
        nonlocal probe_budget
        probe_budget -= work
        return probe_budget >= 0

    def assign(observation, predecessors):
        events, bounds, chosen = observation
        work = sum(map(len, predecessors.values()))
        if not spend(work):
            return None
        if all(chosen[i] < chosen[j] for j, before in predecessors.items() for i in before):
            return chosen
        earliest, latest = bounds
        if not spend(work):
            return None
        if any(earliest[i] >= latest[j] for j, before in predecessors.items() for i in before):
            return False
        if not spend(len(events)):
            return None
        return midi_assignment(repeatable, events, bounds, intervals, ranges, tolerance, predecessors, spend,
                               optional if observation is candidate else None)

    def common_order(predecessors):
        uncertain = False
        for ref in references:
            witness = assign(ref, predecessors)
            if witness is False:
                return False
            uncertain |= witness is None
        return None if uncertain else True

    required, possible = defaultdict(list), defaultdict(list)
    start = 0
    for right, event in enumerate(repeatable):
        while repeatable[start][0] + 2 * tolerance < event[0]:
            start += 1
        for left in range(start, right):
            if not spend():
                return None
            if repeatable[left][1:] == event[1:]:
                continue  # Occurrences of one payload have already matched in order.
            first, second = (left, right) if selected[left] < selected[right] else (right, left)
            reversible = lo[second] < hi[first]
            forward = common_order({second: [first]})
            if not reversible and forward is True:
                # The candidate is already in this order under every assignment.
                continue
            reverse = common_order({first: [second]})
            if reversible and forward is not False and reverse is not True:
                edges = required if forward is True and reverse is False else possible
                edges[second].append(first)
            if reverse is not False and forward is not True:
                if reverse is True and forward is False:
                    if assign(candidate, {first: [second]}) is False:
                        return False
                    required[first].append(second)
                else:
                    possible[first].append(second)

    joined = assign(candidate, required)
    if joined is False:
        # Each pair can be witnessed separately in every reference. Require a joint witness
        # only when every reference can preserve the same orders in one assignment.
        return False if common_order(required) is True else None
    if joined is None:
        return None
    if not spend(sum(map(len, possible.values()))):
        return None
    if all(joined[i] < joined[j] for j, before in possible.items() for i in before):
        return True
    return None


def midi_run_count_problem(events, total_range, payload_ranges, complete):
    lo, hi = total_range
    if len(events) > hi or (complete and len(events) < lo):
        return f"emitted {len(events)} events (A {lo}-{hi})"
    counts = Counter(e[1:] for e in events)
    for payload in payload_ranges.keys() | counts.keys():
        lo, hi = payload_ranges.get(payload, (0, 0))
        if counts[payload] > hi or (complete and counts[payload] < lo):
            return f"emitted port {payload[0]} {payload[1]} payload {counts[payload]} times (A {lo}-{hi})"
    return None


def midi_compare_events(repeatable, references, got, intervals, ranges, tolerance, optional=None):
    bounds = midi_match_bounds(repeatable, got, tolerance)
    if bounds is None:
        return f"misses a repeatable event within {tolerance} frames", ""
    assignment = midi_assignment(repeatable, got, bounds, intervals, ranges, tolerance, optional=optional)
    if assignment is False:
        return "differs outside the allowed variable event counts or intervals", ""
    if assignment is None:
        return "", "has too many ambiguous repeatable event assignments"
    order = midi_order_matches(repeatable, references, (got, bounds, assignment), intervals, ranges,
                               tolerance, optional)
    if order is False:
        return "changes repeatable event order", ""
    return "", "has no conclusive joint event order" if order is None else ""


def midi_reference_model(a_lists, tolerance, complete=None):
    repeatable, matched = midi_repeatable_events(a_lists, tolerance)
    if complete is not None:
        # Select anchors before censoring: removing a duplicate must not move a repeatable
        # event to a different reference's clock. Only fully observed matches stay required.
        keep = [j for j in range(len(repeatable))
                if all(complete(events[indices[j]]) for events, indices in zip(a_lists, matched))]
        definite = [[i for i, event in enumerate(events) if complete(event)] for events in a_lists]
        remaps = [{i: j for j, i in enumerate(indices)} for indices in definite]
        repeatable = [repeatable[j] for j in keep]
        matched = [[remap[indices[j]] for j in keep] for remap, indices in zip(remaps, matched)]
        a_lists = [[events[i] for i in indices] for events, indices in zip(a_lists, definite)]
    residuals = [[e for i, e in enumerate(events) if i not in used]
                 for events, used in zip(a_lists, map(set, matched))]
    intervals = midi_variable_intervals(residuals, tolerance)
    ranges = midi_count_ranges([Counter(k for e in events for k in midi_count_keys(e, intervals))
                                for events in residuals])
    references = [(events, midi_match_bounds(repeatable, events, tolerance), indices)
                  for events, indices in zip(a_lists, matched)]
    return repeatable, references, intervals, ranges


def midi_run_count_bounds(a_lists):
    total_range = min(map(len, a_lists)), max(map(len, a_lists))
    payload_ranges = midi_count_ranges([Counter(e[1:] for e in events) for events in a_lists])
    return total_range, payload_ranges


def midi_timing_components(streams, tolerance):
    """Find gaps that no event match, variable interval or order pair can cross."""
    start, last = None, None
    for frame in sorted({event[0] for events in streams for event in events}):
        if start is None:
            start = frame
        elif frame - last > 2 * tolerance:
            yield start, last
            start = frame
        last = frame
    if start is not None:
        yield start, last


def midi_slice(events, start, stop):
    if not start and stop is None:
        return events
    lo = bisect_left(events, (start,))
    hi = bisect_left(events, (stop,)) if stop is not None else len(events)
    return events[lo:hi]


def midi_observed_problem(a_lists, got, start, end, tolerance):
    """Keep complete counts and order inside an observation, censoring only boundary events."""
    def complete(event):
        return (start is None or event[0] - tolerance >= start) and event[0] + tolerance < end

    observed = [midi_slice(events, start or 0, end) for events in a_lists]
    uncertain = [[event for event in events if not complete(event)] for events in observed]
    candidate = midi_slice(got, start or 0, end)
    problem = midi_run_count_problem([event for event in candidate if complete(event)],
                                     *midi_run_count_bounds(observed), False)
    if problem:
        return problem
    # Boundary events may still match definite events that jitter toward the edge. A
    # definite candidate matching an uncertain reference consumes that reference's capacity.
    optional = ([not complete(event) for event in candidate], uncertain)
    repeatable, references, intervals, ranges = midi_reference_model(a_lists, tolerance, complete)
    return midi_compare_events(repeatable, references, candidate, intervals, ranges, tolerance, optional)[0]


def midi_compare_group(a_lists, candidates, extents, cutoff, tolerance):
    """Compare candidates over the same interval and set of reference observations."""
    reference_end = extents[0]
    last_reference_event = max((events[-1][0] for events in a_lists if events), default=-1)
    repeatable, references, intervals, ranges = midi_reference_model(a_lists, tolerance)
    total_range, payload_ranges = midi_run_count_bounds(a_lists)
    variable_intervals = len(intervals.get(None, ((), ()))[0])
    evidence = (f"Order for {len(repeatable)} repeatable events, event totals, and count ranges "
                f"in {variable_intervals} variable intervals.")
    problems, incomplete = [], []
    for i, end, got in candidates:
        complete = last_reference_event < min(reference_end, end) and end + tolerance >= reference_end
        boundary_material = cutoff is not None and (
            max(last_reference_event, got[-1][0] if got else -1) + tolerance >= cutoff)
        problem, partial = "", ""
        if complete:
            problem = midi_run_count_problem(got, total_range, payload_ranges, True)
            if not problem and got not in a_lists:
                problem, partial = midi_compare_events(repeatable, references, got, intervals, ranges, tolerance)
        if not complete or (boundary_material and (problem or partial)):
            # Each observation boundary applies to an event's own timing window, never
            # transitively to its neighbors. Reuse the full count and order assignment.
            problem = midi_observed_problem(a_lists, got, None, min(reference_end, end), tolerance)
            for j, (previous, current) in enumerate(zip(extents, extents[1:]), 1):
                if problem or previous >= min(current, end):
                    continue
                problem = midi_observed_problem(a_lists[j:], got, previous, min(current, end), tolerance)
            if complete:
                partial = f"has an event timing window crossing unshared MIDI stimulus at sample {cutoff}"
            elif last_reference_event >= reference_end:
                partial = "has a shorter reference MIDI observation that removes reference evidence"
            else:
                partial = f"ends at {end}, removing reference evidence"
        if problem:
            problems.append(f"B run {i} {problem}")
        elif partial:
            incomplete.append(f"B run {i} {partial}")
    return problems, incomplete, evidence


def midi_reference_spans(a_lists, got, expiries, first_longest, cutoff, tolerance):
    """Use all references that can still inform each separated timing neighborhood."""
    if not first_longest:
        yield 0, cutoff, 0
        return
    start, first_reference = 0, None
    for first, _ in midi_timing_components([*a_lists, got], tolerance):
        active = min(bisect_right(expiries, first), first_longest)
        if first_reference is None:
            first_reference = active
        elif active != first_reference:
            yield start, first, first_reference
            start, first_reference = first, active
    yield start, cutoff, first_reference or 0


def midi_output_verdict(a_runs, b_runs):
    """Compare ordered, repeatable output and local reference variability on the sample clock."""
    try:
        a_lists = [midi_events(r) for r in a_runs]
        b_lists = [midi_events(r) for r in b_runs]
    except (KeyError, OverflowError, TypeError, ValueError) as e:
        return "INCONCLUSIVE", str(e)
    records = a_runs + b_runs
    if len({(r.get("rate"), r["block"]) for r in records}) != 1:
        return "INCONCLUSIVE", "sample rate or block size differs between runs"
    for key, label in (("midi_input_dialects", "selected MIDI stimulus dialects"),
                       ("midi_param_changes", "applied MIDI parameter schedules")):
        if any(r[key] != records[0][key] for r in records[1:]):
            return "INCONCLUSIVE", f"{label} differ between runs"

    common_end = min(r["midi_frames"] for r in records)
    tolerance = a_runs[0]["block"]
    # The probe sends Note On every 100 blocks and Note Off halfway between. Material from
    # the first stimulus block exclusive to a longer run has no same-input comparator.
    stimulus_period = 50 * tolerance

    def stimulus_horizon(end):
        return ((end + stimulus_period - 1) // stimulus_period) * stimulus_period

    reference_extents, a_lists = zip(*sorted((r["midi_frames"], events) for r, events in zip(a_runs, a_lists)))
    longest_horizon = stimulus_horizon(reference_extents[-1])
    first_longest = bisect_left(reference_extents, reference_extents[-1])
    has_note_input = bool(a_runs[0]["midi_input_dialects"])
    # An event after the next stimulus cannot match evidence from a reference that never sent it.
    expiries = [min(end + tolerance, stimulus_horizon(end)) if has_note_input else end + tolerance
                for end in reference_extents]
    groups = defaultdict(list)
    evidence = [f"Common sample coverage was [0, {common_end}). Comparison includes startup and transition "
                f"events and timing within {tolerance} frames."]
    problems, incomplete = [], []
    for i, (run, events) in enumerate(zip(b_runs, b_lists)):
        end = run["midi_frames"]
        horizon = stimulus_horizon(end)
        cutoff = min(horizon, longest_horizon) if has_note_input and horizon != longest_horizon else None
        shared_refs = a_lists
        if cutoff is not None:
            end = min(end, cutoff)
            events = midi_slice(events, 0, cutoff)
            shared_refs = [midi_slice(ref, 0, cutoff) for ref in a_lists]
            evidence.append(f"Stopped before the first unshared MIDI stimulus at sample {cutoff} for B run {i}.")
        spans = list(midi_reference_spans(shared_refs, events, expiries, first_longest, cutoff, tolerance))
        for start, stop, first_reference in spans:
            observed_end = end if stop is None else min(end, stop)
            groups[start, stop, first_reference, cutoff].append((i, observed_end, midi_slice(events, start, stop)))
        if len(spans) > 1:
            # Local count ranges can fit even when no receipt spanning those ranges supports the total.
            totals = midi_run_count_bounds(shared_refs[spans[-1][2]:])
            if midi_run_count_problem(events, *totals, True):
                incomplete.append(f"B run {i} has counts unsupported by the references spanning its comparison")

    for (start, stop, first_reference, cutoff), candidates in groups.items():
        reference = [midi_slice(events, start, stop) for events in a_lists[first_reference:]]
        extents = reference_extents[first_reference:]
        if stop is not None:
            extents = [min(end, stop) for end in extents]
        bad, partial, detail = midi_compare_group(reference, candidates, extents, cutoff, tolerance)
        problems.extend(bad)
        incomplete.extend(partial)
        if start or stop != cutoff:
            where = f"samples [{start}, {stop})" if stop is not None else f"sample {start} onward"
            detail = f"Compared {where} using {len(reference)} reference runs. {detail}"
        evidence.append(detail)
    evidence.extend(f"{message}." for message in (problems + incomplete)[:6])
    return ("FAIL" if problems else "INCONCLUSIVE" if incomplete else "pass"), " ".join(evidence)


# A first input event further than this from A's, on the output timeline, means the probe stalled
# or recorded the wrong event; either way the alignment is not evidence.
EVENT_LAG_BOUND_MS = 500.0


def first_content_misses(runs):
    """Indices of the runs whose editor never reported first content (editor_first_content_ms
    negative, or first_content_via recorded empty)."""
    return [i for i, r in enumerate(runs)
            if (r.get("editor_first_content_ms", 0) or 0) < 0
            or ("first_content_via" in r and not r["first_content_via"])]


def run_host_quiet(start_s, end_s, samples, min_samples=2, min_idle_pct=70.0):
    """Whether the host was quiet over one run, from host CPU-idle samples [(epoch_s, idle_pct)].

    Quiet needs at least min_samples samples inside [start_s, end_s] and none below min_idle_pct:
    a run the sampler did not see is not quiet, since a blind spot is never a clean result. The
    1-minute load is not used, because it counts threads blocked on I/O and stays high on a host
    with many idle sessions. Returns (quiet, reason)."""
    inside = [v for t, v in samples if start_s <= t <= end_s]
    if len(inside) < min_samples:
        return False, f"{len(inside)} host sample(s) during the run, need {min_samples}"
    if min(inside) < min_idle_pct:
        return False, f"CPU idle fell to {min(inside):.1f}% during the run (limit {min_idle_pct:.0f}%)"
    return True, f"{len(inside)} host samples, CPU idle at least {min(inside):.1f}%"


def steady_null_db(a_run, b_run, scripted=frozenset(), rate=48000, channels=2, min_steady_s=0.5,
                   refine=STEADY_LAG_REFINE_SAMPLES, min_step_s=0.1):
    """Null residual of B against A (dB) over steady audio only.

    Steady audio is the steps in which the script changes nothing (not in scripted_audio_steps).
    Each steady step of A is judged on its own, on A's step bounds, against the frames of B that
    fall inside one of B's own steady steps: a candidate whose interface runs the script faster
    applies the same changes earlier, and the tail of a change between two steps must not be read
    as a difference.

    Two alignments are scored per step, each refined within +-refine samples: the audio start
    (both renders begin at their first audio block, and audio that nothing scripted touches stays
    locked to it) and the first input event (aligned_null_db), which a run whose audio follows its
    interface's timing needs. The better one counts. A real level or timing change does not null
    at either, so it is not hidden.

    Returns (residual_db, refined_lag_ms, steady_seconds, event_lag_ms): the residual pooled over
    the steady steps (each at the lag it chose), the median lag they chose, the steady audio judged,
    and the event lag. Or
    (None, None, 0, None) when it cannot be judged. A per-step difference in when audio changes is
    not seen here; overruns and render errors are separate gates."""
    _, event_lag_ms = aligned_null_db(a_run, b_run, rate, channels)
    if event_lag_ms is None:
        return None, None, 0.0, None
    event_lag = int(round(event_lag_ms * rate / 1000))
    a, b = read_wav(a_run["_wav"]), read_wav(b_run["_wav"])
    fa, fb = len(a) // channels, len(b) // channels

    def frames_of(run, step):
        return (int((step["start_ms"] - run["audio_start_ms"]) * rate / 1000),
                int((step["end_ms"] - run["audio_start_ms"]) * rate / 1000))

    def steady(run):
        return [frames_of(run, st) for st in run["steps"]
                if st["name"] not in scripted and "start_ms" in st and "end_ms" in st]

    def timed(run):
        return any("start_ms" in st and "end_ms" in st for st in run["steps"])

    # Runs recorded without step times are judged as one span from A's first input event on.
    a_spans = steady(a_run) if timed(a_run) else [
        (max(0, int((first_event_ms(a_run) - a_run["audio_start_ms"]) * rate / 1000)), fa)]
    b_spans = sorted(steady(b_run))
    # The frames of B inside one of its steady steps. Where two steps overlap, the later-starting
    # one owns the frames from its start on.
    b_cover = [(lo, min(hi, b_spans[i + 1][0]) if i + 1 < len(b_spans) else hi)
               for i, (lo, hi) in enumerate(b_spans)] if timed(b_run) else [(0, fb)]

    def frames_at(lo, hi, lg):
        """The (lo, hi) ranges of A inside the span that land in B's steady audio at lag lg."""
        lo, hi = max(lo, -lg), min(hi, fb - lg)
        cut = [(max(lo, s - lg), min(hi, e - lg)) for s, e in b_cover]
        return [(s, e) for s, e in cut if s < e]

    min_frames = int(min_step_s * rate)
    lags = sorted({lg for base in (0, event_lag) for lg in range(base - refine, base + refine + 1)})

    def ratio(frames, lg, stride=1):
        sig, res = null_energies(a, b, channels, frames, lg, stride)
        return res / sig if sig > 0 else None

    results, total, sig_all, res_all = [], 0, 0.0, 0.0
    for lo, hi in a_spans:
        lo, hi = max(lo, 0), min(hi, fa)
        best = None
        for lg in lags:
            frames = frames_at(lo, hi, lg)
            if sum(e - s for s, e in frames) < min_frames:
                continue
            r = ratio(frames, lg, 3)
            if r is None:
                continue
            key = (r, min(abs(lg), abs(lg - event_lag)))
            if best is None or key < best[0]:
                best = (key, lg, frames)
        if best is None:
            continue
        _, lg, frames = best
        sig, res = null_energies(a, b, channels, frames, lg)
        if sig <= 0:
            continue
        results.append(lg)
        sig_all += sig
        res_all += res
        total += sum(e - s for s, e in frames)
    if not results or total < min_steady_s * rate or sig_all <= 0:
        return None, None, total / rate, event_lag_ms
    # Pooled over the steps, each at its own lag: a dropout in one step must still count, which a
    # median over steps would hide.
    return (max(-100.0, 10 * math.log10(res_all / sig_all + 1e-30)),
            statistics.median(results) * 1000.0 / rate, total / rate, event_lag_ms)


OCTAVE_BANDS_HZ = (63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000)


def _fft(x):
    """Radix-2 FFT magnitudes squared of a real block (len a power of two); stdlib only."""
    n = len(x)
    a = [complex(v, 0.0) for v in x]
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while j & bit:
            j ^= bit
            bit >>= 1
        j |= bit
        if i < j:
            a[i], a[j] = a[j], a[i]
    size = 2
    while size <= n:
        w = cmath.exp(-2j * math.pi / size)
        half = size // 2
        for start in range(0, n, size):
            wk = 1.0
            for k in range(half):
                u, v = a[start + k], a[start + k + half] * wk
                a[start + k], a[start + k + half] = u + v, u - v
                wk *= w
        size *= 2
    return [abs(c) ** 2 for c in a[:n // 2]]


_wav_cache = {}


def step_level_spectrum(run, step, rate=48000, channels=2, block=2048, frames_per_step=4, short_ms=20.0,
                        tail_only=False):
    """A step's audio, judged without nulling: its RMS level (dB), the level of its quietest 20 ms
    block (dB; a dropout reads very low), and its octave-band long-term spectrum (dB per band, a
    Hann window over up to frames_per_step blocks spread across the step). None when the step has
    less than one block of audio. A synth that does not null against itself still has a stable
    level and spectrum, so this judges audio a null cannot."""
    w = _wav_cache.get(run["_wav"])
    if w is None:
        _wav_cache.clear()  # one run at a time: a judge walks a run's steps before the next run
        w = _wav_cache[run["_wav"]] = read_wav(run["_wav"])
    n = len(w) // channels
    lo = max(0, int((step["start_ms"] - run["audio_start_ms"]) * rate / 1000))
    hi = min(n, int((step["end_ms"] - run["audio_start_ms"]) * rate / 1000))
    if tail_only:
        # A step in which the script changes the audio is judged once the change has landed: its
        # second half, on this run's own timeline.
        lo = (lo + hi) // 2
    if hi - lo < block:
        return None
    mono = [sum(w[k * channels:(k + 1) * channels]) / channels for k in range(lo, hi)]
    ms = sum(v * v for v in mono) / max(1, len(mono))
    level = 10 * math.log10(ms + 1e-20)
    sb = max(1, int(short_ms * rate / 1000))
    shorts = [sum(v * v for v in mono[i:i + sb]) / sb for i in range(0, len(mono) - sb + 1, sb)]
    quietest = 10 * math.log10(min(shorts) + 1e-20) if shorts else level
    win = [0.5 - 0.5 * math.cos(2 * math.pi * i / (block - 1)) for i in range(block)]
    count = min(frames_per_step, (len(mono) - block) // block + 1)
    starts = [round(i * (len(mono) - block) / max(1, count - 1)) for i in range(count)] if count > 1 else [0]
    power = [0.0] * (block // 2)
    for st in starts:
        spec = _fft([mono[st + i] * win[i] for i in range(block)])
        power = [p + q for p, q in zip(power, spec)]
    bands = []
    for f in OCTAVE_BANDS_HZ:
        b0, b1 = int(f / math.sqrt(2) * block / rate), int(f * math.sqrt(2) * block / rate) + 1
        e = sum(power[max(1, b0):min(len(power), b1)])
        bands.append(10 * math.log10(e / len(starts) + 1e-20))
    return {"level": level, "quietest": quietest, "bands": bands}


def level_spectrum_problems(a_runs, b_runs, level_tol_db=0.5, band_tol_db=1.5, quiet_tol_db=6.0,
                            silent_db=-80.0, unstable_db=1.0):
    """Per step, B's median level, quietest block and octave bands must sit inside A's own range of
    runs widened by a tolerance (0.5 dB level, 6 dB quietest block, 1.5 dB per band). Returns
    (problems, judged_steps, floor), floor being the median width of A's level range: the smallest
    level change this can see on this editor."""
    a0 = a_runs[0]
    names = [st["name"] for st in a0["steps"] if "start_ms" in st and "end_ms" in st]

    # Steps where the script changes the audio (a recorded change and the steps either side) are
    # not judged: a faster editor reaches them earlier, and anything that evolves with time since
    # the change (a ramp, an envelope) then differs without the audio path differing.
    scripted = scripted_audio_steps(a_runs, null_check=False)

    def run_feats(r):  # one run at a time, so its audio is read once
        by = {x["name"]: x for x in r["steps"] if "start_ms" in x and "end_ms" in x}
        return {n: (step_level_spectrum(r, by[n]) if n in by and n not in scripted else None) for n in names}

    fa_all, fb_all = [run_feats(r) for r in a_runs], [run_feats(r) for r in b_runs]
    problems, judged, widths, unstable = [], 0, [], 0
    for name in names:
        st = {"name": name}
        fa, fb = [f[name] for f in fa_all], [f[name] for f in fb_all]
        if any(x is None for x in fa + fb):
            continue
        la = [x["level"] for x in fa]
        # A step A itself does not reproduce (level range over 1 dB) cannot say B differs.
        if max(la) - min(la) > unstable_db:
            unstable += 1
            continue
        judged += 1
        widths.append(max(la) - min(la))
        lb = median([x["level"] for x in fb])
        if not min(la) - level_tol_db <= lb <= max(la) + level_tol_db:
            problems.append(f"{st['name']}: level B {lb:.1f} dB outside A {min(la):.1f}..{max(la):.1f}")
            continue
        qa = [x["quietest"] for x in fa]
        qb = median([x["quietest"] for x in fb])
        if qb < min(qa) - quiet_tol_db:
            problems.append(f"{st['name']}: quietest block B {qb:.1f} dB below A {min(qa):.1f} (a dropout)")
            continue
        if median(la) < silent_db:
            continue
        for i, f in enumerate(OCTAVE_BANDS_HZ):
            ba = [x["bands"][i] for x in fa]
            bb = median([x["bands"][i] for x in fb])
            if max(ba) < silent_db + 20 or max(ba) - min(ba) > 3 * unstable_db:
                continue
            if not min(ba) - band_tol_db <= bb <= max(ba) + band_tol_db:
                problems.append(f"{st['name']}: {f} Hz band B {bb:.1f} dB outside A {min(ba):.1f}..{max(ba):.1f}")
                break
    floor = statistics.median(widths) if widths else None
    return problems, judged, floor, unstable


def run_in_own_group(cmd, timeout, env=None):
    """Run `cmd` as a foreground child in its own process group and reap the whole group.

    The probe and anything it spawns are TERMed, then KILLed, when the probe exits, on timeout
    and on an exception, so no helper outlives the run. Output goes through files, so a helper
    holding the probe's stdout cannot keep the run waiting. The group is a new process group, not
    a new session: the probe's responsible process (what macOS privacy prompts are charged to)
    stays this shell's.
    """
    import signal
    import tempfile
    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        proc = subprocess.Popen(cmd, stdout=out, stderr=err, process_group=0, env=env)
        code = None
        try:
            code = proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            code = 124
        finally:
            for sig in (signal.SIGTERM, signal.SIGKILL):
                try:
                    os.killpg(proc.pid, sig)
                except (ProcessLookupError, PermissionError):
                    break
                if sig == signal.SIGTERM:
                    time.sleep(0.5)
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                pass
        out.seek(0)
        err.seek(0)
        stderr = err.read().decode("utf-8", "replace")
        if code == 124:
            stderr += f"\neditor_ab: probe exceeded {timeout}s and was stopped"
        return subprocess.CompletedProcess(cmd, code, out.read().decode("utf-8", "replace"), stderr)


SYSTEM_PREFIXES = ("/System/", "/usr/lib/")


MACHO_MAGICS = {bytes.fromhex(m) for m in ("feedfacf", "cffaedfe", "feedface", "cefaedfe", "cafebabe", "bebafeca")}


def is_macho(path):
    try:
        with open(path, "rb") as f:
            return f.read(4) in MACHO_MAGICS
    except OSError:
        return False


class DiscoveryError(RuntimeError):
    """The libraries a bundle links could not be read, so the preload set is unknown."""


def linked_libraries(macho, otool=("otool", "-L")):
    """Install names a Mach-O loads (LC_LOAD_DYLIB, weak, reexport), per otool -L; [] for a file
    that is not Mach-O. A Mach-O that otool cannot read raises DiscoveryError: an unknown link set is
    not an empty one."""
    if not is_macho(macho):
        return []
    try:
        r = subprocess.run([*otool, str(macho)], capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=30)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise DiscoveryError(f"{macho}: {' '.join(otool)} failed: {e}") from e
    # otool reports an unreadable object on stdout and still exits 0, so success is a header line
    # naming the file (one per architecture in a universal binary), not the exit status.
    lines = r.stdout.splitlines()
    head = str(macho)
    headers = [x for x in lines if x == f"{head}:" or (x.startswith(f"{head} (architecture ") and x.endswith("):"))]
    if r.returncode != 0 or not headers:
        out = (r.stdout + r.stderr).strip()[-300:]
        raise DiscoveryError(f"{macho}: {' '.join(otool)} could not read it (exit {r.returncode}): {out}")
    names = []
    for line in lines:
        line = line.strip()
        if line and " (compatibility version" in line:
            name = line.split(" (compatibility version")[0]
            if name not in names:
                names.append(name)
    return names


def preload_list(bundle, linked=linked_libraries):
    """System libraries any Mach-O in the bundle loads: its executable and every file under
    Contents/MacOS and Contents/Frameworks. A host has these loaded before it loads a plug-in, so
    the probe loads them before it times the plug-in's own load. Non-system names (@rpath, the
    bundle's own dylibs) are never preloaded."""
    root = Path(bundle)
    files = []
    for sub in ("Contents/MacOS", "Contents/Frameworks"):
        d = root / sub
        if d.is_dir():
            files += sorted(p for p in d.rglob("*") if p.is_file() and not p.is_symlink())
    libs = set()
    for f in files:
        for name in linked(f):
            if name.startswith(SYSTEM_PREFIXES):
                libs.add(name)
    return sorted(libs)


def preload_problem(run):
    """Why this run's load time was not taken with the intended system libraries loaded, or None.
    The runner records what it asked the probe to preload; the probe records what it loaded and
    what failed. A run without both records is not comparable on load time."""
    intended = run.get("_preload_intended")
    if intended is None:
        return "the run does not record which libraries were meant to be preloaded"
    failed = run.get("preload_failed")
    if not isinstance(failed, list):
        return "the probe did not report preload failures"
    if failed:
        return f"{len(failed)} preload(s) failed: {failed[:3]}"
    missing = sorted(set(intended) - set(run.get("preloaded") or []))
    if missing:
        return f"{len(missing)} intended preload(s) not loaded: {missing[:3]}"
    return None


def foreign_images(bundle, loaded_images):
    """Why the loaded plug-in images are not the bundle asked for, or None.

    An AU loaded by path can resolve to a registered copy with the same component ID and version,
    so every plug-in image must sit inside the requested bundle (by resolved path ancestry, not a
    string prefix: Foo.clap-old is not inside Foo.clap), and the bundle's own executable must be
    among them."""
    root = Path(bundle).resolve()
    imgs = [p for p in loaded_images.split("|") if any(x in p for x in (".clap/", ".component/", ".vst3/"))]
    if not imgs:
        return "no plug-in image was loaded"
    foreign = [p for p in imgs if not Path(p).resolve().is_relative_to(root)]
    if foreign:
        return f"plug-in images outside the bundle: {foreign}"
    macos = root / "Contents" / "MacOS"
    if not any(Path(p).resolve().parent == macos for p in imgs):
        return f"the bundle's executable in {macos} is not among the loaded images: {imgs}"
    return None


def bundle_identity(bundle):
    """A digest of every file in the bundle: its executable, bundled dylibs and frameworks, and
    resources, each by content (a symlink by its target). A bundled library rebuilt on its own
    changes it as surely as the executable does. Raises SystemExit when the bundle holds no file,
    since an identity that cannot be read is never equal to another."""
    import hashlib
    root = Path(bundle)
    if not root.is_dir():
        raise SystemExit(f"editor_ab: {bundle}: not a bundle directory, so its identity cannot be pinned")
    entries = []
    for p in sorted(root.rglob("*")):
        rel = p.relative_to(root).as_posix()
        if p.is_symlink():
            entries.append(f"L {rel} {os.readlink(p)}")
        elif p.is_file():
            h = hashlib.sha256()
            with open(p, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
            entries.append(f"F {rel} {h.hexdigest()}")
    if not any(e.startswith("F ") for e in entries):
        raise SystemExit(f"editor_ab: {bundle}: no files, so its identity cannot be pinned")
    return hashlib.sha256("\n".join(entries).encode("utf-8")).hexdigest()


def check_same_build(bundle, pinned, identity=bundle_identity):
    """Refuse a run whose bundle is no longer the build the comparison started with: a bundle
    rebuilt or replaced at the same path passes the path guard but is a different build."""
    then = pinned.get(str(bundle))
    if not then:
        raise SystemExit(f"editor_ab: {bundle} has no pinned identity; pin every bundle before the first run")
    now = identity(bundle)
    if then != now:
        raise SystemExit(f"editor_ab: {bundle} changed since the comparison started "
                         f"(identity {then[:12]} then, {now[:12]} now); rerun against one build")


def run_probe(probe, args, bundle, scale, out_json, out_wav, extra=()):
    pinned = getattr(args, "pinned_identity", None)
    # Another agent's quiet window (quiet_window.py) means its timings need this host to itself.
    import quiet_window
    quiet_window.wait_for_quiet(args.owner, log=lambda m: print(f"editor_ab: {m}", file=sys.stderr))
    # The bundle is checked after the wait, which can be long enough for a rebuild, and again
    # after the run, so the run measured the pinned build from start to end.
    if pinned is not None:
        check_same_build(bundle, pinned)
    try:
        intended = preload_list(bundle)
    except DiscoveryError as e:
        raise SystemExit(f"editor_ab: cannot list the libraries {bundle} links: {e}")
    cmd = [str(probe), "--format", args.format, "--plugin", bundle, "--scale", str(scale),
           "--out", str(out_json), "--wav", str(out_wav), *extra]
    if args.script:
        cmd += ["--script", args.script]
    if args.instrument:
        cmd += ["--instrument"]
    if args.rt_audio:
        cmd += ["--rt-audio"]
    for lib in intended:
        cmd += ["--preload", lib]
    load_before, t_start = os.getloadavg(), time.monotonic()
    r = run_in_own_group(cmd, timeout=600)
    load_after, wall_s = os.getloadavg(), time.monotonic() - t_start
    if pinned is not None:
        check_same_build(bundle, pinned)
    if r.returncode != 0 or not Path(out_json).exists():
        raise SystemExit(f"editor_ab: probe failed on {bundle}: rc={r.returncode}\n{r.stderr[-2000:]}")
    data = json.loads(Path(out_json).read_text(encoding="utf-8"))
    if data.get("schema_version") != SCHEMA_VERSION:
        raise SystemExit(f"editor_ab: {probe} wrote probe schema {data.get('schema_version')!r}; "
                         f"this editor_ab reads schema {SCHEMA_VERSION}")
    if not isinstance(data.get("preloaded"), list):
        raise SystemExit(f"editor_ab: {probe} did not record which system libraries it preloaded, so its "
                         f"load time is not comparable with a run that did")
    problem = foreign_images(bundle, data.get("loaded_images", ""))
    if problem:
        raise SystemExit(f"editor_ab: {bundle}: the probe did not measure this bundle; {problem}")
    data["_wav"] = str(Path(out_wav).resolve())
    # The host's 1-minute load when the probe started and ended, and the run's wall time: a run that
    # started on a busy host is reported as such (the verdict marks its timing rows provisional).
    data["_load1_start"], data["_load1_end"] = round(load_before[0], 2), round(load_after[0], 2)
    data["_load1"] = max(data["_load1_start"], data["_load1_end"])
    data["_load5"] = round(max(load_before[1], load_after[1]), 2)
    data["_wall_s"] = round(wall_s, 2)
    data["_preload_intended"] = intended
    return data


def report(label, meta, per_scale):
    lines = [f"# editor-ab: {label}", "",
             f"A (reference): `{meta['a']}`", f"B (candidate): `{meta['b']}`",
             f"Format {meta['format']}, {meta['runs']} runs per build per scale, interleaved. Editors run "
             "off-screen; fps-like counts are relative between A and B only (an off-screen window is "
             "not paced by a display). The first run of each build is the cold load.", ""]
    for scale, (rows, gate_rows) in per_scale.items():
        lines += [f"## {scale}x backing scale", "", "| metric | A median | B median | A/A floor | eps | verdict |",
                  "|---|---:|---:|---:|---:|---|"]
        for r in rows:
            fa = "n/a" if r["a"] is None else f"{r['a']:.3f}"
            fb = "n/a" if r["b"] is None else f"{r['b']:.3f}"
            lines.append(f"| {r['metric']} | {fa} | {fb} | {r['floor']:.3f} | {r['eps']:.2f} | {r['verdict']} |")
        lines += ["", "| gate | verdict | evidence |", "|---|---|---|"]
        lines += [f"| {g['gate']} | {g['verdict']} | {g['evidence']} |" for g in gate_rows]
        lines.append("")
    return "\n".join(lines) + "\n"


SCHEMA_VERSION = 2


def parse_scales(text):
    """Backing scales from "1,2": each a positive number, at least one, no repeats."""
    scales = [t.strip() for t in (text or "").split(",") if t.strip()]
    if not scales:
        raise ValueError("no backing scale requested")
    for t in scales:
        try:
            ok = float(t) > 0
        except ValueError:
            ok = False
        if not ok:
            raise ValueError(f"backing scale {t!r} is not a positive number")
    if len(set(scales)) != len(scales):
        raise ValueError(f"backing scale repeated in {text!r}")
    return scales


def validate_saved(saved):
    """Why a saved runs file cannot be judged, or None. Zero observations must never read as a pass."""
    runs = saved.get("runs")
    if not isinstance(runs, dict) or not runs:
        return "no runs recorded"
    declared = saved.get("meta", {}).get("scales")
    if declared is not None and sorted(map(str, declared)) != sorted(runs):
        return f"declared scales {declared} but runs hold {sorted(runs)}"
    for scale, sides in runs.items():
        for side in ("a", "b"):
            rs = sides.get(side) if isinstance(sides, dict) else None
            if not rs or len(rs) < 2:
                return f"{scale}x {side.upper()} has {len(rs or [])} runs; need a cold run plus at least one warm run"
            if any(not isinstance(r, dict) or not r.get("steps") for r in rs):
                return f"{scale}x {side.upper()} has a run with no recorded steps"
            versions = sorted({r.get("schema_version") for r in rs}, key=str)
            if versions != [SCHEMA_VERSION]:
                return (f"{scale}x {side.upper()} runs carry probe schema {versions}; this editor_ab reads "
                        f"schema {SCHEMA_VERSION}, so rerun with a matching probe")
    return None


def evaluate(saved):
    problem = validate_saved(saved)
    if problem:
        raise ValueError(problem)
    per_scale, code = {}, 0
    for scale, runs in saved["runs"].items():
        rows, gate_rows = summarize(runs["a"], runs["b"]), gates(runs["a"], runs["b"])
        checks = saved.get("checks", {}).get(scale)
        gate_rows += frame_gates(checks["a"], checks["b"]) if checks else frame_gates({}, {})
        per_scale[scale] = (rows, gate_rows)
        code = max(code, verdict_of(rows, gate_rows), key=lambda c: {0: 0, 3: 1, 1: 2}[c])
    return per_scale, code


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ["win32"]:
        import editor_ab_win
        return editor_ab_win.main(argv[1:])

    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--a")
    ap.add_argument("--b")
    ap.add_argument("--format", choices=["clap", "au", "vst3"])
    ap.add_argument("--script")
    ap.add_argument("--runs", type=int, default=10)
    ap.add_argument("--scales", default="1,2")
    ap.add_argument("--instrument", action="store_true")
    ap.add_argument("--rt-audio", action="store_true", help="run the probe's audio thread with real-time scheduling")
    ap.add_argument("--owner", default=os.environ.get("EDITOR_AB_OWNER"),
                    help="who is running this; a quiet window opened by the same owner does not block it")
    ap.add_argument("--out-dir", default="editor-ab-out")
    ap.add_argument("--label", default="editor-ab")
    ap.add_argument("--probe", default=None, help="pulp-editor-ab-probe (default: build/tools/editor-open/)")
    ap.add_argument("--evaluate", help="re-judge a saved LABEL-runs.json without running the probe")
    ap.add_argument("--no-frame-check", action="store_true",
                    help="skip the extra --check-frames run per build (the frame gates then report INCONCLUSIVE)")
    args = ap.parse_args(argv)

    if args.evaluate:
        saved = json.loads(Path(args.evaluate).read_text(encoding="utf-8"))
        try:
            per_scale, code = evaluate(saved)
        except ValueError as e:
            print(f"editor_ab: cannot evaluate {args.evaluate}: {e}", file=sys.stderr)
            return 2
        print(report(saved["meta"]["label"], saved["meta"], per_scale))
        return code
    if not (args.a and args.b and args.format):
        ap.error("--a, --b and --format are required unless --evaluate is given")
    if args.runs < 3:
        ap.error("--runs must be at least 3 (one cold run plus a warm floor)")
    try:
        scales = parse_scales(args.scales)
    except ValueError as e:
        ap.error(str(e))
    probe = (Path(args.probe) if args.probe else HERE.parent.parent / "build" / "tools" / "editor-open" / "pulp-editor-ab-probe").resolve()
    if not probe.exists():
        print(f"editor_ab: probe not found at {probe}; build target pulp-editor-ab-probe", file=sys.stderr)
        return 2
    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    # Pin each bundle's build: every run checks it is still the same build, file for file.
    try:
        args.pinned_identity = {str(b): bundle_identity(b) for b in (args.a, args.b)}
    except SystemExit as e:
        print(e, file=sys.stderr)
        return 2
    saved = {"meta": {"label": args.label, "a": args.a, "b": args.b, "format": args.format, "runs": args.runs,
                      "script": args.script, "scales": scales, "identity": args.pinned_identity}, "runs": {}}
    try:
        for scale in scales:
            runs = {"a": [], "b": []}
            midi_replay = ()
            for i in range(args.runs):
                for side, bundle in (("a", args.a), ("b", args.b)):
                    base = out / f"{args.label}-{scale}x-{side}-{i}"
                    run = run_probe(probe, args, bundle, scale, f"{base}.json", f"{base}.wav", extra=midi_replay)
                    runs[side].append(run)
                    if i == 0 and side == "a":
                        midi_replay = tuple(arg for frame, _, _ in run.get("midi_param_changes", [])
                                            for arg in ("--midi-param-frame", str(frame)))
                    print(f"editor_ab: {args.label} {scale}x {side} {i + 1}/{args.runs}", file=sys.stderr)
            saved["runs"][scale] = runs
            if not args.no_frame_check:
                checks = {}
                for side, bundle in (("a", args.a), ("b", args.b)):
                    base = out / f"{args.label}-{scale}x-{side}-check"
                    checks[side] = run_probe(probe, args, bundle, scale, f"{base}.json", f"{base}.wav",
                                             extra=("--check-frames",))
                saved.setdefault("checks", {})[scale] = checks
    except SystemExit as e:
        print(e, file=sys.stderr)
        return 2
    (out / f"{args.label}-runs.json").write_text(json.dumps(saved), encoding="utf-8")
    try:
        per_scale, code = evaluate(saved)
    except ValueError as e:
        print(f"editor_ab: the probe runs cannot be judged: {e}", file=sys.stderr)
        return 2
    text = report(args.label, saved["meta"], per_scale)
    (out / f"{args.label}.md").write_text(text, encoding="utf-8")
    print(text)
    return code


if __name__ == "__main__":
    sys.exit(main())
