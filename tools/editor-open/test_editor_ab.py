#!/usr/bin/env python3
"""Gate logic of editor_ab.py on synthetic probe runs: each gate passes a well-behaved candidate
and fails the defect it exists to catch (its negative control)."""
from __future__ import annotations

import copy
import itertools
import json
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import editor_ab  # noqa: E402
from nonmac import editor_ab_nonmac as ab  # noqa: E402


def step(name, **kw):
    s = {"name": name, "frames": 0, "presents": 0, "event_ms_total": 0.0, "event_ms_max": 0.0, "cpu_ms": 0.0,
         "inval_full": 0, "cpu_draws": 0, "drawables_in_handler": 0, "presents_in_handler": 0,
         "presents_within_half_refresh": 0, "watch_frames": 0, "watch_changed": 0, "block_ms_p99": 0.1, "block_cpu_ms_p99": 0.05,
         "blocks_over_budget": 0, "resize_step_frames": [], "resize_step_main_ms": [], "note": ""}
    s.update(kw)
    return s


def run(animating=True, **over):
    """A well-behaved run: one knob drag, a live resize at one frame per step, two watch steps."""
    r = {"schema_version": 2, "editor_open_ms": 50.0, "editor_first_frame_ms": 20.0, "editor_first_content_ms": 40.0, "load_ms": 4.0, "max_rss_bytes": 100 << 20,
         "latency_samples": 0, "output_rms_db_editor_closed": -15.05, "state_ok": True, "attach_frames": 1,
         "_preload_intended": ["/usr/lib/libSystem.B.dylib"], "preloaded": ["/usr/lib/libSystem.B.dylib"],
         "preload_failed": [],
         "steps": [
             step("audio_editor_closed", ops=[]),
             step("editor_open", frames=1, presents=1, ops=[]),
             step("watch_static", watch_frames=90 if animating else 0, watch_changed=88 if animating else 0,
                  presents=90 if animating else 0, note="watch: presented frames ", ops=["watch"]),
             step("knob", frames=20, presents=20, event_ms_total=10.0, event_ms_max=1.0, ops=["drag"], events=20,
                  frame_count=20, frame_interval_ms_p95=16.7, duration_ms=400.0),
             step("live_resize", frames=10, presents=10, resize_step_frames=[1] * 10, resize_step_main_ms=[1.0] * 10,
                  ops=["live_resize"], frame_count=10, frame_interval_ms_p95=16.7, duration_ms=300.0),
             step("idle_end", cpu_ms=100.0, ops=["idle"]),
             step("state", ops=[]),
         ]}
    r.update(over)
    return r


def runs(n=5, **kw):
    return [run(**kw) for _ in range(n)]


def gate_row(a, b, name):
    return next(g for g in editor_ab.gates(a, b) if g["gate"] == name)


def gate(a, b, name):
    return gate_row(a, b, name)["verdict"]


def with_step(r, name, **kw):
    r = copy.deepcopy(r)
    for s in r["steps"]:
        if s["name"] == name:
            s.update(kw)
    return r


class Gates(unittest.TestCase):
    def test_identical_builds_pass_everything(self):
        a = runs()
        rows, gs = editor_ab.summarize(a, runs()), editor_ab.gates(a, runs())
        self.assertEqual(editor_ab.verdict_of(rows, gs), 0, gs)

    def test_drawable_inside_input_handler_fails(self):
        b = [with_step(r, "knob", drawables_in_handler=17) for r in runs()]
        self.assertEqual(gate(runs(), b, "input-handler-frames"), "FAIL")

    def test_present_inside_resize_step_fails(self):
        b = [with_step(r, "live_resize", presents_in_handler=3) for r in runs()]
        self.assertEqual(gate(runs(), b, "input-handler-frames"), "FAIL")

    def test_two_presents_in_one_refresh_fails(self):
        b = [with_step(r, "knob", presents_within_half_refresh=6) for r in runs()]
        self.assertEqual(gate(runs(), b, "present-per-refresh"), "FAIL")

    def test_close_presents_as_rare_as_the_reference_pass(self):
        a = [with_step(r, "knob", presents_within_half_refresh=2) for r in runs()]
        b = [with_step(r, "knob", presents_within_half_refresh=1) for r in runs()]
        self.assertEqual(gate(a, b, "present-per-refresh"), "pass")

    def test_close_presents_while_opening_are_allowed(self):
        b = [with_step(r, "editor_open", presents_within_half_refresh=4) for r in runs()]
        self.assertEqual(gate(runs(), b, "present-per-refresh"), "pass")

    def test_many_attach_frames_fail(self):
        self.assertEqual(gate(runs(), runs(attach_frames=62), "attach-frames"), "FAIL")
        self.assertEqual(gate(runs(), runs(attach_frames=1), "attach-frames"), "pass")

    def test_several_frames_per_resize_step_fail(self):
        b = [with_step(r, "live_resize", resize_step_frames=[2, 3, 4, 4, 4, 4, 4, 4, 4, 4]) for r in runs()]
        self.assertEqual(gate(runs(), b, "resize-one-frame"), "FAIL")

    def test_frozen_animation_fails_parity(self):
        # A animates; B shows frames but none of them change, or shows none at all.
        b1 = [with_step(r, "watch_static", watch_frames=91, watch_changed=0) for r in runs()]
        b2 = [with_step(r, "watch_static", watch_frames=0, watch_changed=0, presents=0) for r in runs()]
        self.assertEqual(gate(runs(), b1, "animation-parity"), "FAIL")
        self.assertEqual(gate(runs(), b2, "animation-parity"), "FAIL")

    def test_repainting_a_static_editor_fails(self):
        a = runs(animating=False)
        b = [with_step(r, "watch_static", presents=60, watch_frames=60, watch_changed=0) for r in runs(animating=False)]
        self.assertEqual(gate(a, b, "idle-static"), "FAIL")
        self.assertEqual(gate(a, runs(animating=False), "idle-static"), "pass")

    def test_repainting_by_layer_contents_is_not_idle(self):
        # B presents no Metal frame but sets an identical CGImage 60 times: it repaints all the same.
        a = runs(animating=False)
        b = [with_step(r, "watch_static", presents=0, cpu_contents=60, watch_frames=60, watch_changed=0)
             for r in runs(animating=False)]
        self.assertEqual(gate(a, b, "idle-static"), "FAIL")

    def test_matching_a_reference_that_repaints_static_content_passes(self):
        a = [with_step(r, "watch_static", presents=96, watch_frames=96, watch_changed=0) for r in runs(animating=False)]
        b = [with_step(r, "watch_static", presents=100, watch_frames=100, watch_changed=1) for r in runs(animating=False)]
        self.assertEqual(gate(a, b, "idle-static"), "pass")
        b2 = [with_step(r, "watch_static", presents=190, watch_frames=190, watch_changed=0) for r in runs(animating=False)]
        self.assertEqual(gate(a, b2, "idle-static"), "FAIL")

    def test_missing_watch_step_is_inconclusive(self):
        def strip(r):
            r = copy.deepcopy(r)
            r["steps"] = [s for s in r["steps"] if s["name"] != "watch_static"]
            return r
        a, b = [strip(r) for r in runs()], [strip(r) for r in runs()]
        self.assertEqual(gate(a, b, "animation-parity"), "INCONCLUSIVE")
        self.assertEqual(editor_ab.verdict_of(editor_ab.summarize(a, b), editor_ab.gates(a, b)), 3)

    def test_audio_change_with_editor_closed_fails(self):
        self.assertEqual(gate(runs(), runs(output_rms_db_editor_closed=-14.0), "audio-unchanged"), "FAIL")

    def test_waiting_overruns_alone_do_not_fail(self):
        b = [with_step(r, "knob", blocks_over_budget=11, blocks_over_budget_waiting=11) for r in runs()]
        self.assertEqual(gate(runs(), b, "audio-unchanged"), "pass")

    def test_computing_overruns_fail(self):
        b = [with_step(r, "knob", blocks_over_budget=5, blocks_over_budget_waiting=0) for r in runs()]
        self.assertEqual(gate(runs(), b, "audio-unchanged"), "FAIL")

    def test_waiting_overruns_and_wall_clock_spikes_do_not_fail_the_aggregate(self):
        # Preemption inflates wall time and makes overruns that waited; the CPU time is unchanged.
        b = [with_step(r, "knob", blocks_over_budget=11, blocks_over_budget_waiting=11, block_ms_p99=9.0)
             for r in runs()]
        self.assertEqual(editor_ab.verdict_of(editor_ab.summarize(runs(), b), editor_ab.gates(runs(), b)), 0)

    def test_computing_overruns_fail_the_aggregate(self):
        b = [with_step(r, "knob", blocks_over_budget=5, blocks_over_budget_waiting=0) for r in runs()]
        rows = {r["metric"]: r["verdict"] for r in editor_ab.summarize(runs(), b)}
        self.assertEqual(rows["blocks_over_budget_computing"], "FAIL")
        self.assertEqual(editor_ab.verdict_of(editor_ab.summarize(runs(), b), editor_ab.gates(runs(), b)), 1)

    def test_more_audio_cpu_per_block_fails(self):
        b = [with_step(r, "knob", block_cpu_ms_p99=2.0) for r in runs()]
        rows = {r["metric"]: r["verdict"] for r in editor_ab.summarize(runs(), b)}
        self.assertEqual(rows["block_cpu_ms_p99_editor_in_use"], "FAIL")

    def test_a_real_time_policy_that_did_not_take_is_inconclusive(self):
        a = [dict(r, rt_audio={"requested": True, "applied": True, "kr": 0}) for r in runs()]
        b = [dict(r, rt_audio={"requested": True, "applied": False, "kr": 4}) for r in runs()]
        self.assertEqual(gate(a, b, "audio-unchanged"), "INCONCLUSIVE")
        self.assertEqual(gate(a, [dict(r, rt_audio={"requested": True, "applied": True, "kr": 0}) for r in runs()],
                              "audio-unchanged"), "pass")

    def test_state_failure_fails(self):
        b = runs()
        b[2]["state_ok"] = False
        self.assertEqual(gate(runs(), b, "state"), "FAIL")


def cpu_run(**over):
    r = run(**over)
    for s in r["steps"]:
        s["cpu_draws"], s["frames"], s["presents"] = s.get("presents", 0), 0, 0
        s["resize_step_frames"] = []
    r["attach_frames"] = 0
    return r


class CpuReference(unittest.TestCase):
    def test_a_cpu_reference_counts_its_draws_as_frames(self):
        a = [cpu_run() for _ in range(5)]
        rows = editor_ab.summarize(a, runs())
        row = next(r for r in rows if r["metric"] == "interaction_presents")
        self.assertEqual((row["a"], row["b"]), (30, 30))
        self.assertEqual(gate(a, runs(), "attach-frames"), "pass")
        self.assertEqual(gate(a, runs(attach_frames=4), "attach-frames"), "FAIL")

    def test_double_presents_still_fail_against_a_cpu_reference(self):
        a = [cpu_run() for _ in range(5)]
        b = [with_step(r, "knob", presents_within_half_refresh=5) for r in runs()]
        self.assertEqual(gate(a, b, "present-per-refresh"), "FAIL")


class Ratchet(unittest.TestCase):
    def row(self, rows, name):
        return next(r for r in rows if r["metric"] == name)

    def test_slower_open_beyond_floor_fails(self):
        rows = editor_ab.summarize(runs(), runs(editor_first_content_ms=300.0))
        self.assertEqual(self.row(rows, "editor_open_to_content_ms")["verdict"], "FAIL")

    def test_noise_inside_floor_passes(self):
        a = [run(editor_first_content_ms=v) for v in (40, 45, 50, 55, 60)]
        b = [run(editor_first_content_ms=v) for v in (52, 54, 56, 58, 60)]
        self.assertEqual(self.row(editor_ab.summarize(a, b), "editor_open_to_content_ms")["verdict"], "pass")

    def test_a_fast_attach_that_shows_nothing_is_not_a_fast_open(self):
        # A presents its first content 30 ms after create although it attaches in 20 ms; B attaches
        # in 70 ms and shows content at 60. Judged on content, B is slower; on attach it would hide.
        a = runs(editor_open_ms=20.0, editor_first_content_ms=30.0)
        b = runs(editor_open_ms=70.0, editor_first_content_ms=60.0)
        self.assertEqual(self.row(editor_ab.summarize(a, b), "editor_open_to_content_ms")["verdict"], "FAIL")

    def test_no_content_ever_is_inconclusive(self):
        rows = editor_ab.summarize(runs(), runs(editor_first_content_ms=-1))
        self.assertEqual(self.row(rows, "editor_open_to_content_ms")["verdict"], "INCONCLUSIVE")

    def test_cold_load_cannot_widen_the_warm_floor(self):
        # A's cold run is slow; the warm row ignores it, so a B 4x slower when warm still fails.
        a = [run(load_ms=500.0)] + [run(load_ms=4.0) for _ in range(4)]
        b = [run(load_ms=500.0)] + [run(load_ms=16.0) for _ in range(4)]
        self.assertEqual(self.row(editor_ab.summarize(a, b), "load_ms_warm")["verdict"], "FAIL")

    def test_invalidation_count_is_informational(self):
        b = [with_step(r, "knob", inval_full=1700) for r in runs()]
        self.assertEqual(self.row(editor_ab.summarize(runs(), b), "interaction_inval_full")["verdict"], "info")


def frame(step, thumb="40", w=600, h=400, uniform=False):
    return {"t": 0.0, "step": step, "w": w, "h": h, "uniform": uniform, "thumb": thumb * (32 * 24)}


def frames_ok():
    """Open at the final size, then a knob drag that changes content steadily."""
    fs = [frame("editor_open"), frame("editor_open")]
    fs += [frame("knob", thumb=f"{0x40 + 4 * i:02x}") for i in range(10)]
    return {"checked_frames": fs}


def accounted(check):
    """A --check-frames run whose every presented frame was read back."""
    c = dict(check)
    n = len(c.get("checked_frames", []))
    c.setdefault("opens_frames", {"frames_expected": n, "frames_observed": n, "frames_unreadable": 0})
    c.setdefault("steps", [])
    return c


def fgate(a, b, name):
    return next(g for g in editor_ab.frame_gates(accounted(a), accounted(b)) if g["gate"] == name)["verdict"]


class FrameGates(unittest.TestCase):
    def test_clean_frames_pass(self):
        for n in ("no-empty-frame", "no-flash", "size-stable"):
            self.assertEqual(fgate(frames_ok(), frames_ok(), n), "pass", n)

    def test_a_blank_frame_after_content_fails(self):
        b = frames_ok()
        b["checked_frames"].insert(5, frame("knob", thumb="00", uniform=True))
        self.assertEqual(fgate(frames_ok(), b, "no-empty-frame"), "FAIL")

    def test_a_background_only_frame_after_content_fails(self):
        b = frames_ok()
        f = frame("knob")
        f["nondominant_pct"] = 0.8  # chrome lines on a cleared canvas: not uniform, still empty
        b["checked_frames"].insert(5, f)
        self.assertEqual(fgate(frames_ok(), b, "no-empty-frame"), "FAIL")

    def test_blank_frames_before_first_content_are_allowed(self):
        b = frames_ok()
        b["checked_frames"].insert(0, frame("editor_open", thumb="00", uniform=True))
        self.assertEqual(fgate(frames_ok(), b, "no-empty-frame"), "pass")

    def test_a_cleared_canvas_for_two_frames_is_a_flash(self):
        # bars, cleared, cleared, bars: a canvas clear presented between the clear and its redraw.
        fs = [frame("editor_open"), frame("band_draw", "60"), frame("band_draw", "60"),
              frame("band_draw", "20"), frame("band_draw", "20"), frame("band_draw", "60"), frame("band_draw", "60")]
        self.assertEqual(fgate(frames_ok(), {"checked_frames": fs}, "no-flash"), "FAIL")
        self.assertEqual(len(editor_ab.flashes(fs)), 1)

    def test_a_reopen_warming_up_into_the_closed_picture_is_not_a_flash(self):
        # The closed editor's last frame shows the band; the reopened one shows it after two
        # frames. The new instance's first frames are not a flash of the old one.
        fs = [frame("editor_open", "60"), frame("knob", "60"), frame("reopen_close_0", "60"),
              frame("reopen_0", "40"), frame("reopen_0", "40"), frame("reopen_0", "60"), frame("reopen_0", "60")]
        self.assertEqual(editor_ab.flashes(fs), [])

    def test_a_flash_inside_a_reopened_editor_still_counts(self):
        fs = [frame("reopen_close_0", "60"), frame("reopen_0", "60"), frame("reopen_0", "60"),
              frame("reopen_0", "20"), frame("reopen_0", "60"), frame("reopen_0", "60")]
        self.assertEqual(len(editor_ab.flashes(fs)), 1)

    def test_steady_animation_is_not_a_flash(self):
        fs = [frame("watch", f"{0x20 + 3 * i:02x}") for i in range(20)]
        self.assertEqual(editor_ab.flashes(fs), [])

    def test_a_size_pop_while_opening_fails(self):
        b = frames_ok()
        b["checked_frames"].insert(0, frame("editor_open", w=300, h=200))
        self.assertEqual(fgate(frames_ok(), b, "size-stable"), "FAIL")

    def test_blank_frames_while_closing_fail(self):
        b = frames_ok()
        b["checked_frames"] += [frame("end", thumb="00", uniform=True)] * 3
        self.assertEqual(fgate(frames_ok(), b, "close-clean"), "FAIL")
        self.assertEqual(fgate(frames_ok(), b, "no-empty-frame"), "pass")

    def test_frames_from_a_layer_in_no_window_are_not_judged(self):
        b = frames_ok()
        f = frame("editor_open", w=300, h=200)
        f["in_window"] = False  # an AU view drawing before it is attached
        b["checked_frames"].insert(0, f)
        self.assertEqual(fgate(frames_ok(), b, "size-stable"), "pass")

    def test_a_driver_still_presenting_after_close_fails(self):
        a = runs()
        b = [with_step(r, "state", drawables_no_window=0) for r in runs()]
        for r in b:
            r["steps"].append(step("end", drawables_no_window=40))
        for r in a:
            r["steps"].append(step("end", drawables_no_window=0))
        self.assertEqual(gate(a, b, "no-window-after-close"), "FAIL")

    def test_no_check_run_is_inconclusive(self):
        self.assertEqual(fgate({}, {}, "no-flash"), "INCONCLUSIVE")


def reopens(content=150.0, foot_step=5.0, layer_step=1):
    return [{"attached_ms": 50.0, "first_content_ms": content, "attach_frames": 1,
             "footprint_after_close_mb": 300.0 + foot_step * k, "layers_alive_after_close": 1 + layer_step * k}
            for k in range(5)]


class FrameEvidence(unittest.TestCase):
    def gate_of(self, a, b, name="no-empty-frame"):
        return next(g for g in editor_ab.frame_gates(a, b) if g["gate"] == name)["verdict"]

    def test_unreadable_frames_make_the_frame_gates_inconclusive(self):
        b = accounted(frames_ok())
        b["opens_frames"] = {"frames_expected": 14, "frames_observed": 12, "frames_unreadable": 2}
        self.assertEqual(self.gate_of(accounted(frames_ok()), b), "INCONCLUSIVE")

    def test_no_frames_and_no_cpu_drawing_is_inconclusive_not_cpu_drawn(self):
        b = {"checked_frames": [], "opens_frames": {"frames_expected": 0, "frames_observed": 0, "frames_unreadable": 0},
             "steps": [step("editor_open")]}
        self.assertEqual(self.gate_of(accounted(frames_ok()), b), "INCONCLUSIVE")

    def test_a_cpu_drawn_editor_is_not_applicable(self):
        b = {"checked_frames": [], "opens_frames": {"frames_expected": 0, "frames_observed": 0, "frames_unreadable": 0},
             "steps": [step("editor_open", cpu_draws=3)]}
        self.assertEqual(self.gate_of(accounted(frames_ok()), b), "n/a")

    def test_a_reopen_with_frames_presented_and_none_read_is_inconclusive(self):
        b = accounted(frames_ok())
        b["reopens"] = [{"index": 0, "ok": True, "frames_expected": 5, "frames_observed": 0, "frames_unreadable": 0}]
        self.assertEqual(self.gate_of(accounted(frames_ok()), b), "INCONCLUSIVE")


class ProbeContract(unittest.TestCase):
    def test_a_rejected_resize_is_not_one_frame_per_step(self):
        b = [with_step(r, "live_resize", resize_results=["ok"] * 5 + ["rejected"] * 5) for r in runs()]
        self.assertEqual(gate(runs(), b, "resize-one-frame"), "FAIL")

    def test_render_errors_make_the_audio_gates_inconclusive(self):
        b = [dict(r, render_errors=3) for r in runs()]
        self.assertEqual(gate(runs(), b, "audio-unchanged"), "INCONCLUSIVE")

    def test_drawing_after_the_final_close_fails(self):
        a = [dict(r, steps=r["steps"] + [step("final_close", drawables_no_window=0)]) for r in runs()]
        b = [dict(r, steps=r["steps"] + [step("final_close", drawables_no_window=4)]) for r in runs()]
        self.assertEqual(gate(a, b, "no-window-after-close"), "FAIL")

    def test_the_final_close_is_not_an_interaction(self):
        b = [dict(r, steps=r["steps"] + [step("final_close", frames=40, presents=40, event_ms_total=50.0)]) for r in runs()]
        rows = {r["metric"]: r for r in editor_ab.summarize(runs(), b)}
        self.assertEqual(rows["interaction_presents"]["b"], rows["interaction_presents"]["a"])
        self.assertEqual(rows["interaction_main_ms"]["verdict"], "pass")

    def test_a_run_from_another_probe_schema_is_refused(self):
        saved = {"meta": {"label": "x"}, "runs": {"1": {"a": runs(3), "b": [dict(r, schema_version=1) for r in runs(3)]}}}
        self.assertIn("schema", editor_ab.validate_saved(saved))


class Reopen(unittest.TestCase):
    def test_same_as_reference_passes(self):
        self.assertEqual(gate(runs(reopens=reopens()), runs(reopens=reopens()), "reopen"), "pass")

    def test_slower_reopen_fails(self):
        self.assertEqual(gate(runs(reopens=reopens()), runs(reopens=reopens(content=400.0)), "reopen"), "FAIL")

    def test_faster_memory_growth_fails(self):
        self.assertEqual(gate(runs(reopens=reopens()), runs(reopens=reopens(foot_step=20.0)), "reopen"), "FAIL")

    def test_a_failed_first_reopen_attempt_fails(self):
        def failing():
            rs = reopens()
            rs[0] = dict(rs[0], ok=False, first_content_ms=-1.0)
            return rs
        self.assertEqual(gate(runs(reopens=reopens()), runs(reopens=failing()), "reopen"), "FAIL")

    def test_a_reopen_that_attaches_but_never_shows_content_fails(self):
        def blank():
            rs = reopens()
            rs[-1] = dict(rs[-1], first_content_ms=-1.0)
            return rs
        self.assertEqual(gate(runs(reopens=reopens()), runs(reopens=blank()), "reopen"), "FAIL")

    def test_layers_alive_per_reopen_are_reported_not_gated(self):
        # Retention is judged after the final close (Retention); the per-reopen count is latency.
        ev = next(g for g in editor_ab.gates(runs(reopens=reopens(layer_step=0), layers_alive_after_final_close=0),
                                             runs(reopens=reopens(layer_step=1), layers_alive_after_final_close=0))
                  if g["gate"] == "reopen")
        self.assertEqual(ev["verdict"], "pass")
        self.assertIn("teardown latency", ev["evidence"])

    def test_blank_frames_before_a_reopen_shows_content_are_allowed(self):
        fs = [frame("editor_open"), frame("knob"), frame("reopen_close_0"),
              frame("reopen_0", thumb="00", uniform=True), frame("reopen_0")]
        self.assertEqual(fgate(frames_ok(), {"checked_frames": fs}, "no-empty-frame"), "pass")

    def test_a_reopen_that_never_shows_content_fails(self):
        fs = [frame("editor_open"), frame("knob"), frame("reopen_0", thumb="00", uniform=True)]
        self.assertEqual(fgate(frames_ok(), {"checked_frames": fs}, "no-empty-frame"), "FAIL")

    def test_a_size_pop_on_reopen_fails(self):
        fs = [frame("editor_open"), frame("reopen_0", w=300, h=200), frame("reopen_0")]
        self.assertEqual(fgate(frames_ok(), {"checked_frames": fs}, "size-stable"), "FAIL")


def write_wav(path, frames, rate=48000, right=None):
    import struct as st
    right = frames if right is None else right
    data = st.pack(f"<{len(frames) * 2}f", *[v for f, g in zip(frames, right) for v in (f, g)])
    hdr = (b"RIFF" + st.pack("<I", 36 + len(data)) + b"WAVEfmt " + st.pack("<IHHIIHH", 16, 3, 2, rate, rate * 8, 8, 32)
           + b"data" + st.pack("<I", len(data)))
    Path(path).write_bytes(hdr + data)


def audio_run(tmp, name, event_ms, gain_after=1.0, rate=48000, right_sign_after=1.0):
    """A 1 s render whose level steps up at the first input event (a scripted parameter change).
    right_sign_after flips the right channel after the event: an RMS-preserving right-only change."""
    import math as m
    n = rate
    ev = int(event_ms * rate / 1000)
    frames = [0.25 * m.sin(2 * m.pi * 440 * i / rate) * (1.0 if i < ev else 2.0 * gain_after) for i in range(n)]
    right = [v * (1.0 if i < ev else right_sign_after) for i, v in enumerate(frames)]
    path = Path(tmp) / f"{name}.wav"
    write_wav(path, frames, rate, right)
    r = run()
    r["audio_start_ms"] = 1000.0
    r["steps"][3]["event_spans"] = [[1000.0 + event_ms, 1.0]]
    r["_wav"] = str(path)
    return r


class AudioWithEditor(unittest.TestCase):
    def setUp(self):
        import tempfile
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = tmp.name

    def test_a_later_open_is_not_an_audio_difference(self):
        a = [audio_run(self.tmp, f"a{i}", 300.0) for i in range(2)]
        b = [audio_run(self.tmp, "b", 400.0)]  # the whole script 100 ms later
        row = gate_row(a, b, "audio-with-editor")
        self.assertEqual(row["verdict"], "pass")
        self.assertIn("100.0", row["evidence"])

    def test_an_altered_audio_path_fails_after_alignment(self):
        a = [audio_run(self.tmp, f"a{i}", 300.0) for i in range(2)]
        b = [audio_run(self.tmp, "c", 400.0, gain_after=0.8)]
        self.assertEqual(gate(a, b, "audio-with-editor"), "FAIL")

    def test_a_right_channel_only_change_fails(self):
        a = [audio_run(self.tmp, f"a{i}", 300.0) for i in range(2)]
        b = [audio_run(self.tmp, "r", 300.0, right_sign_after=-1.0)]
        self.assertEqual(gate(a, b, "audio-with-editor"), "FAIL")

    def test_too_little_common_audio_is_inconclusive(self):
        a = [audio_run(self.tmp, f"a{i}", 800.0) for i in range(2)]  # 200 ms left after the event
        b = [audio_run(self.tmp, "s", 800.0)]
        self.assertEqual(gate(a, b, "audio-with-editor"), "INCONCLUSIVE")


def steady_run(tmp, name, change_at_ms, drift_ms=0.0, dropout=None, gain_from_ms=None, gain_db=0.0, rate=48000,
               state_change_at_ms=None, change_step=1, slip_samples=0, slip_from_ms=400.0):
    """A 4.5 s render with seven steps on the probe clock (audio starts at 1000 ms, first event at 1100 ms).
    The level doubles at change_at_ms (audio time), in the step that records the change; drift_ms
    moves every step after the first earlier, as a faster interface would. dropout=(lo_ms, hi_ms)
    zeroes audio; gain_db applies from gain_from_ms on. slip_samples delays the carrier by that many
    samples from slip_from_ms on, after the window the first-event alignment reads, so the event
    lag and the steady carrier disagree by exactly that much."""
    import math as m
    bounds = [1000, 1500, 2000, 2500, 3000, 4000, 5000, 5500]
    n = (bounds[-1] - bounds[0]) * rate // 1000
    g = 10 ** (gain_db / 20)
    frames = []
    for i in range(n):
        t = i * 1000 / rate
        ph = i - (slip_samples if t >= slip_from_ms else 0)
        v = 0.25 * m.sin(2 * m.pi * 440 * ph / rate) * (2.0 if t >= change_at_ms else 1.0)
        if state_change_at_ms is not None and t >= state_change_at_ms:
            v *= 0.5  # a state change that is not a host parameter: no "changed" record
        if gain_from_ms is not None and t >= gain_from_ms:
            v *= g
        if dropout and dropout[0] <= t < dropout[1]:
            v = 0.0
        frames.append(v)
    path = Path(tmp) / f"{name}.wav"
    write_wav(path, frames, rate)
    r = run()
    r["audio_start_ms"] = bounds[0]
    steps = []
    for k in range(7):
        lo = bounds[k] - (drift_ms if k else 0)
        hi = bounds[k + 1] - drift_ms
        s = step(f"s{k}", start_ms=lo, end_ms=hi)
        if k == 0:
            s["event_spans"] = [[1100.0, 1.0]]
        if k == change_step:
            s["changed"] = {"7": [0.0, 1.0]}
        steps.append(s)
    r["steps"] = steps
    r["_wav"] = str(path)
    return r


class NullEnergies(unittest.TestCase):
    def test_it_sums_every_stride_th_frame_counted_across_the_intervals(self):
        a = tuple(float(v) for v in range(40))
        b = tuple(float(v * v % 7) for v in range(40))
        intervals, lag, stride = [(1, 5), (6, 7), (9, 16)], 2, 3
        frames = [k for lo, hi in intervals for k in range(lo, hi)][::stride]
        pairs = [(a[k * 2 + c], b[(k + lag) * 2 + c]) for k in frames for c in range(2)]
        self.assertEqual(editor_ab.null_energies(a, b, 2, intervals, lag, stride),
                         (sum(x * x for x, _ in pairs), sum((x - y) ** 2 for x, y in pairs)))


class SteadyAudio(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        import tempfile
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.tmp = tmp.name
        cls.reference_runs = [steady_run(cls.tmp, f"a{i}", 700.0) for i in range(3)]

    def a_runs(self):
        # Two reference runs are needed to establish the A/A null floor.
        return self.reference_runs[:2]

    def test_the_same_change_made_earlier_by_a_faster_interface_passes(self):
        b = [steady_run(self.tmp, "e", 400.0, drift_ms=300.0)]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "pass")

    def test_an_unrecorded_state_change_made_earlier_passes(self):
        # The script switches a mode in step s3 (no parameter record); A's own runs land it at
        # slightly different times, so A does not reproduce that step. B makes the same change
        # 300 ms earlier on a faster timeline.
        a = [steady_run(self.tmp, f"sa{i}", 700.0, state_change_at_ms=1600.0 + 60.0 * i) for i in range(3)]
        b = [steady_run(self.tmp, "sb", 400.0, drift_ms=300.0, state_change_at_ms=1300.0)]
        self.assertEqual(gate(a, b, "audio-with-editor"), "pass")

    def test_a_state_change_a_does_not_reproduce_is_left_out(self):
        # A switches a mode (no parameter record) around 4.3 s with run-to-run jitter; B makes the
        # same switch 300 ms earlier on a faster timeline. Only the A-reproducibility check marks
        # that step as scripted.
        a = [steady_run(self.tmp, f"ma{i}", 700.0, state_change_at_ms=4300.0 + 60.0 * i) for i in range(3)]
        b = [steady_run(self.tmp, "mb", 400.0, drift_ms=300.0, state_change_at_ms=4000.0)]
        self.assertEqual(gate(a, b, "audio-with-editor"), "pass")

    def test_a_change_settling_into_the_next_step_is_left_out(self):
        # The change is recorded in s1 on both sides, but B's audio settles 400 ms later, in s2.
        a = self.a_runs()
        b = [steady_run(self.tmp, "n", 1100.0)]
        self.assertEqual(gate(a, b, "audio-with-editor"), "pass")

    def test_a_change_far_earlier_on_the_candidate_timeline_is_left_out(self):
        # Recorded in s4 on both sides; B's timeline runs 1550 ms early, so its change lands in A's
        # s2, two steps before A's, and only B's own s4 span covers it.
        a = [steady_run(self.tmp, f"fa{i}", 3500.0, change_step=4) for i in range(2)]
        b = steady_run(self.tmp, "fb", 1460.0, drift_ms=1550.0, change_step=4)
        # B's script ends early, so a closing step (as the probe records until the render ends)
        # covers the rest of its audio; steady audio is only judged inside one of B's own steps.
        b["steps"].append(step("tail", start_ms=b["steps"][-1]["end_ms"], end_ms=a[0]["steps"][-1]["end_ms"]))
        self.assertEqual(gate(a, [b], "audio-with-editor"), "pass")

    def test_a_dropout_in_steady_audio_fails(self):
        b = [steady_run(self.tmp, "d", 700.0, dropout=(2200.0, 2250.0))]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "FAIL")

    def test_a_one_db_gain_change_in_steady_audio_fails(self):
        b = [steady_run(self.tmp, "g", 700.0, gain_from_ms=2000.0, gain_db=1.0)]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "FAIL")

    def test_a_carrier_one_sample_off_the_event_lag_passes(self):
        # The first event fixes the lag, but the steady carrier sits one sample later: the same
        # audio, which only the refined lag nulls.
        b = [steady_run(self.tmp, "o", 700.0, slip_samples=1)]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "pass")

    def test_a_carrier_three_samples_off_still_fails(self):
        # Outside the refinement window, so the shift is judged as it is.
        b = [steady_run(self.tmp, "t", 700.0, slip_samples=3)]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "FAIL")

    def test_a_minus_20_db_steady_change_fails_despite_refinement(self):
        b = [steady_run(self.tmp, "q", 700.0, slip_samples=1, gain_from_ms=2000.0, gain_db=-20.0)]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "FAIL")

    def test_the_verdict_records_event_and_refined_lags(self):
        b = [steady_run(self.tmp, f"r{i}", 700.0, slip_samples=1) for i in range(3)]
        row = gate_row(self.reference_runs, b, "audio-with-editor")
        self.assertEqual([x["shift_samples"] for x in row["lags"]["b_vs_a"]], [1, 1, 1])
        self.assertEqual([x["shift_samples"] for x in row["lags"]["a_vs_a"]], [0, 0])
        self.assertIn("B 3/3, A/A 0/2", row["evidence"])

    def test_identical_audio_with_a_shifted_first_event_passes(self):
        # B's interface lands its first input event 600 samples later than A's while its audio is
        # the same sample for sample from the audio start: aligning on the event alone reads a
        # difference that is not there.
        b = steady_run(self.tmp, "x", 700.0)
        b["steps"][0]["event_spans"] = [[1100.0 + 12.5, 1.0]]
        self.assertEqual(gate(self.a_runs(), [b], "audio-with-editor"), "pass")

    def test_a_change_between_two_steady_steps_is_left_out(self):
        # B leaves a 200 ms gap after its s4, where its audio drops out: no step of B covers it, so
        # it is the tail of whatever happened between steps, not steady audio.
        b = steady_run(self.tmp, "z", 700.0, dropout=(2820.0, 2980.0))
        b["steps"][4]["end_ms"] -= 200.0
        self.assertEqual(gate(self.a_runs(), [b], "audio-with-editor"), "pass")

    def test_a_dropout_inside_a_steady_step_still_fails(self):
        b = [steady_run(self.tmp, "y", 700.0, dropout=(3500.0, 3600.0))]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "FAIL")

    def test_an_event_lag_beyond_the_bound_voids_the_row(self):
        # The same audio, but one B run's first input event lands 1.5 s late on its own timeline
        # (a stalled probe, or a wrong event record): the null may still look clean because the
        # steady audio repeats, so the row must not pass.
        b = [steady_run(self.tmp, f"v{i}", 700.0) for i in range(3)]
        late = b[1]
        late["steps"][0]["event_spans"] = [[1100.0 + 1500.0, 1.0]]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "VOID")

    def test_a_run_that_cannot_be_aligned_is_not_dropped(self):
        # Its first event lies beyond its own render, so it cannot be aligned at all; judging the
        # other runs alone would hide it.
        b = [steady_run(self.tmp, f"u{i}", 700.0) for i in range(3)]
        b[1]["steps"][0]["event_spans"] = [[1100.0 + 12000.0, 1.0]]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "INCONCLUSIVE")

    def test_an_event_lag_inside_the_bound_is_judged(self):
        b = [steady_run(self.tmp, "w", 700.0)]
        self.assertEqual(gate(self.a_runs(), b, "audio-with-editor"), "pass")


class FirstContent(unittest.TestCase):
    def test_one_open_in_ten_without_content_flags(self):
        b = runs(10)
        b[2] = run(editor_first_content_ms=-1.0)
        self.assertEqual(gate(runs(10), b, "first-content"), "FLAG")

    def test_an_empty_content_path_flags(self):
        b = runs(10)
        b[4] = run(first_content_via="")
        self.assertEqual(gate(runs(10), b, "first-content"), "FLAG")

    def test_a_miss_on_the_baseline_flags_too(self):
        a = runs(10)
        a[0] = run(editor_first_content_ms=-1.0)
        self.assertEqual(gate(a, runs(10), "first-content"), "FLAG")

    def test_every_open_reaching_content_passes(self):
        self.assertEqual(gate(runs(10), runs(10), "first-content"), "pass")


class HostQuiet(unittest.TestCase):
    def test_a_sample_below_seventy_percent_idle_is_not_quiet(self):
        quiet, why = editor_ab.run_host_quiet(100, 167, [(110, 85.0), (130, 60.0), (150, 88.0)])
        self.assertFalse(quiet)
        self.assertIn("60.0%", why)

    def test_samples_at_or_above_eighty_percent_are_quiet(self):
        quiet, _ = editor_ab.run_host_quiet(100, 167, [(110, 85.0), (130, 80.0), (150, 91.0)])
        self.assertTrue(quiet)

    def test_a_run_with_no_sample_is_not_quiet(self):
        quiet, why = editor_ab.run_host_quiet(100, 167, [(50, 90.0), (200, 90.0)])
        self.assertFalse(quiet)
        self.assertIn("0 host sample", why)

    def test_a_run_with_one_sample_is_not_quiet(self):
        quiet, _ = editor_ab.run_host_quiet(100, 167, [(120, 95.0)])
        self.assertFalse(quiet)


def level_run(tmp, name, gain_db=0.0, dropout=None, tilt_db_per_oct=0.0, phase_seed=0, rate=48000):
    """A 1 s broadband render (one sine per octave band, 63 Hz to 16 kHz) with two 400 ms steps.
    Variants: a gain change, a dropout, a spectral tilt about 1 kHz, or other phases
    (the same level and spectrum)."""
    import math as m
    import random
    rnd = random.Random(phase_seed)
    tones = []
    for f in editor_ab.OCTAVE_BANDS_HZ:
        amp = 0.04 * 10 ** (tilt_db_per_oct * m.log2(f / 1000) / 20)
        tones.append((f, amp, rnd.uniform(0, 2 * m.pi) if phase_seed else 0.0))
    # A tilt keeps the total power, so only the spectrum changes.
    norm = m.sqrt(len(tones) * 0.04 ** 2 / sum(amp ** 2 for _, amp, _ in tones))
    tones = [(f, amp * norm, ph) for f, amp, ph in tones]
    g = 10 ** (gain_db / 20)
    frames = []
    for i in range(rate):
        t = i / rate
        v = g * sum(amp * m.sin(2 * m.pi * f * t + ph) for f, amp, ph in tones)
        if dropout and dropout[0] <= t * 1000 < dropout[1]:
            v = 0.0
        frames.append(v)
    path = Path(tmp) / f"{name}.wav"
    write_wav(path, frames, rate)
    r = run()
    r["audio_start_ms"] = 1000.0
    r["steps"] = [step(f"l{k}", start_ms=1200.0 + 400 * k, end_ms=1600.0 + 400 * k) for k in range(2)]
    # Without a first input event, only the level and spectrum comparison can judge this audio.
    r["_wav"] = str(path)
    return r


class AudioLevelSpectrum(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        import tempfile
        cls._tmp = tempfile.TemporaryDirectory()
        cls.tmp = cls._tmp.name
        cls.a = [level_run(cls.tmp, f"la{i}") for i in range(2)]

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def verdict(self, b):
        return gate(self.a, b, "audio-level-spectrum")

    def test_identical_audio_passes(self):
        self.assertEqual(self.verdict([level_run(self.tmp, "li")]), "pass")

    def test_other_phases_with_the_same_spectrum_pass(self):
        self.assertEqual(self.verdict([level_run(self.tmp, f"lp{i}", phase_seed=7 + i) for i in range(3)]), "pass")

    def test_a_dropout_fails(self):
        # 40 ms of silence in a 400 ms step: under 0.5 dB of level, so only the quietest block sees it.
        self.assertEqual(self.verdict([level_run(self.tmp, "ld", dropout=(450.0, 490.0))]),
                         "FAIL")

    def test_a_one_db_gain_change_fails(self):
        self.assertEqual(self.verdict([level_run(self.tmp, "lg", gain_db=1.0)]), "FAIL")

    def test_a_three_db_per_octave_tilt_fails(self):
        self.assertEqual(self.verdict([level_run(self.tmp, "lt", tilt_db_per_oct=3.0)]), "FAIL")


class ZeroObservations(unittest.TestCase):
    def test_an_empty_scale_list_is_refused(self):
        for text in ("", " , ", "0", "-1", "two", "2,2"):
            with self.assertRaises(ValueError):
                editor_ab.parse_scales(text)
        self.assertEqual(editor_ab.parse_scales("1, 2"), ["1", "2"])

    def test_cli_refuses_empty_scales_before_running_anything(self):
        with self.assertRaises(SystemExit) as cm:
            editor_ab.main(["--a", "x", "--b", "y", "--format", "clap", "--scales", ",", "--probe", "/nonexistent"])
        self.assertEqual(cm.exception.code, 2)

    def test_replay_of_an_empty_runs_map_is_a_setup_error(self):
        import json
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            for saved in ({"meta": {"label": "x"}, "runs": {}},
                          {"meta": {"label": "x", "scales": ["1", "2"]}, "runs": {"1": {"a": runs(3), "b": runs(3)}}},
                          {"meta": {"label": "x"}, "runs": {"1": {"a": runs(3), "b": []}}},
                          {"meta": {"label": "x"}, "runs": {"1": {"a": runs(3), "b": [{"steps": []}] * 3}}}):
                p = Path(d) / "r.json"
                p.write_text(json.dumps(saved), encoding="utf-8")
                self.assertEqual(editor_ab.main(["--evaluate", str(p)]), 2, saved)

    def test_replay_of_a_complete_file_still_judges(self):
        import json
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "r.json"
            p.write_text(json.dumps({"meta": {"label": "x", "a": "A", "b": "B", "format": "clap", "runs": 5, "scales": ["1"]},
                                     "runs": {"1": {"a": runs(5), "b": runs(5)}}}), encoding="utf-8")
            self.assertIn(editor_ab.main(["--evaluate", str(p)]), (0, 1, 3))


class BundleIdentity(unittest.TestCase):
    def setUp(self):
        import tempfile
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for b in ("Foo.clap", "Foo.clap2.clap"):
            (self.root / b / "Contents" / "MacOS").mkdir(parents=True)
            (self.root / b / "Contents" / "MacOS" / "Foo").write_bytes(b"")
        (self.root / "Foo.clap" / "Contents" / "Frameworks").mkdir()
        (self.root / "Foo.clap" / "Contents" / "Frameworks" / "libx.dylib").write_bytes(b"")

    def img(self, bundle, rel):
        return str(self.root / bundle / rel)

    def test_the_requested_bundle_passes(self):
        imgs = "|".join([self.img("Foo.clap", "Contents/MacOS/Foo"), self.img("Foo.clap", "Contents/Frameworks/libx.dylib"),
                         "/usr/lib/libSystem.B.dylib"])
        self.assertIsNone(editor_ab.foreign_images(str(self.root / "Foo.clap"), imgs))

    def test_a_similarly_named_bundle_is_foreign(self):
        # The requested bundle's executable loaded too; only ancestry can tell the other one apart.
        imgs = "|".join([self.img("Foo.clap", "Contents/MacOS/Foo"), self.img("Foo.clap2.clap", "Contents/MacOS/Foo")])
        self.assertIsNotNone(editor_ab.foreign_images(str(self.root / "Foo.clap"), imgs))

    def test_a_bundle_whose_executable_never_loaded_is_refused(self):
        imgs = self.img("Foo.clap", "Contents/Frameworks/libx.dylib")
        self.assertIsNotNone(editor_ab.foreign_images(str(self.root / "Foo.clap"), imgs))


class QuietWindow(unittest.TestCase):
    def setUp(self):
        import tempfile
        import quiet_window
        self.qw = quiet_window
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / "QUIET-WINDOW"

    def write(self, owner, end_offset_min):
        import datetime as dt
        now = dt.datetime.now().astimezone()  # clock-ok: windows are written relative to now, so the date never matters
        self.path.write_text(f"owner: {owner}\nstart: {now.isoformat()}\n"
                             f"expected_end: {(now + dt.timedelta(minutes=end_offset_min)).isoformat()}\nreason: test\n",
                             encoding="utf-8")

    def test_no_window_is_clear(self):
        self.assertEqual(self.qw.wait_for_quiet("me", path=self.path, log=lambda m: None), "clear")

    def test_own_window_does_not_block(self):
        self.write("me", 60)
        self.assertEqual(self.qw.wait_for_quiet("me", path=self.path, log=lambda m: None), "own")

    def test_someone_elses_window_blocks_until_closed(self):
        self.write("other", 60)
        sleeps = []

        def sleep(_):
            sleeps.append(1)
            if len(sleeps) == 3:
                self.path.unlink()
        self.assertEqual(self.qw.wait_for_quiet("me", path=self.path, log=lambda m: None, sleep=sleep), "clear")
        self.assertEqual(len(sleeps), 3)

    def test_an_abandoned_window_does_not_stall_the_host(self):
        self.write("other", -45)  # ended 45 minutes ago and never closed
        self.assertEqual(self.qw.wait_for_quiet("me", path=self.path, log=lambda m: None), "stale")

    def test_close_through_a_symlink_removes_the_shared_flag(self):
        # A host links ~/.config/pulp/QUIET-WINDOW to a shared flag. Unlinking the link instead of
        # the flag left the window open for every other reader of the shared path.
        shared = self.path.parent / "shared-QUIET-WINDOW"
        self.path = shared
        self.write("me", 60)
        link = shared.parent / "link-QUIET-WINDOW"
        link.symlink_to(shared)
        self.assertEqual(self.qw.close_window(link, "me"), 0)
        self.assertFalse(shared.exists())
        self.assertTrue(link.is_symlink())
        self.assertIsNone(self.qw.read(link))

    def test_open_through_a_symlink_writes_the_shared_flag_and_keeps_the_link(self):
        shared = self.path.parent / "shared-QUIET-WINDOW"
        link = self.path.parent / "link-QUIET-WINDOW"
        link.symlink_to(shared)  # dangling until the first window
        self.assertEqual(self.qw.open_window(link, "me", 30, "test"), 0)
        self.assertTrue(link.is_symlink())
        self.assertEqual(self.qw.read(shared)["owner"], "me")

    def test_concurrent_opens_have_one_winner(self):
        import threading
        results = []
        barrier = threading.Barrier(8)

        def go(i):
            barrier.wait()
            results.append(self.qw.open_window(self.path, f"agent{i}", 30, "test"))
        threads = [threading.Thread(target=go, args=(i,)) for i in range(8)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(sorted(results), [0] + [1] * 7)

    def test_close_leaves_a_window_someone_else_opened(self):
        self.write("other", 60)
        self.assertEqual(self.qw.close_window(self.path, "me"), 1)
        self.assertEqual(self.qw.read(self.path)["owner"], "other")

    def test_interrupted_publication_leaves_no_partial_record(self):
        from unittest import mock
        self.write("me", 60)
        before = self.path.read_text(encoding="utf-8")
        with mock.patch.object(self.qw.os, "replace", side_effect=OSError("disk full")):
            with self.assertRaises(OSError):
                self.qw.open_window(self.path, "me", 90, "extend")
        self.assertEqual(self.path.read_text(encoding="utf-8"), before)
        self.assertEqual([p.name for p in self.path.parent.iterdir() if p.name.startswith(".quiet-window-")], [])

    def test_an_old_malformed_record_does_not_stall_the_host(self):
        import os
        self.path.write_text("", encoding="utf-8")
        old = self.path.stat().st_mtime - 600
        os.utime(self.path, (old, old))

        def sleep(_):
            raise AssertionError("waited on an abandoned malformed record")
        self.assertEqual(self.qw.wait_for_quiet("me", path=self.path, log=lambda m: None, sleep=sleep), "stale")

    def test_a_fresh_malformed_record_still_waits(self):
        self.path.write_text("garbage\n", encoding="utf-8")
        sleeps = []

        def sleep(_):
            sleeps.append(1)
            self.path.unlink()
        self.assertEqual(self.qw.wait_for_quiet("me", path=self.path, log=lambda m: None, sleep=sleep), "clear")
        self.assertEqual(len(sleeps), 1)


class OwnGroupRunner(unittest.TestCase):
    """run_in_own_group leaves nothing of the probe's process group behind."""

    def helper_alive(self, pid_file):
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
        import process_liveness
        return process_liveness.pid_alive(int(Path(pid_file).read_text(encoding="utf-8"))) is True

    def test_a_helper_is_reaped_on_normal_exit(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            pid_file = Path(d) / "helper.pid"
            code = ("import subprocess, sys, pathlib; "
                    "h = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)']); "
                    f"pathlib.Path({str(pid_file)!r}).write_text(str(h.pid))")
            r = editor_ab.run_in_own_group([sys.executable, "-c", code], timeout=30)
            self.assertEqual(r.returncode, 0)
            self.assertFalse(self.helper_alive(pid_file))

    def test_a_timeout_stops_the_group(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            pid_file = Path(d) / "helper.pid"
            code = ("import subprocess, sys, pathlib, time; "
                    "h = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)']); "
                    f"pathlib.Path({str(pid_file)!r}).write_text(str(h.pid)); time.sleep(60)")
            r = editor_ab.run_in_own_group([sys.executable, "-c", code], timeout=2)
            self.assertEqual(r.returncode, 124)
            self.assertFalse(self.helper_alive(pid_file))


class Preload(unittest.TestCase):
    """System libraries the bundle's images link are loaded before the plug-in's load is timed."""

    def setUp(self):
        import tempfile
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.b = Path(tmp.name) / "P.clap"
        (self.b / "Contents" / "MacOS").mkdir(parents=True)
        (self.b / "Contents" / "MacOS" / "P").write_bytes(b"")
        (self.b / "Contents" / "MacOS" / "libvellum-x.dylib").write_bytes(b"")
        self.links = {
            "P": ["@rpath/libvellum-x.dylib", "/usr/lib/libSystem.B.dylib",
                  "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit"],
            "libvellum-x.dylib": ["@rpath/libvellum-x.dylib",
                                  "/System/Library/Frameworks/GameController.framework/Versions/A/GameController",
                                  "@loader_path/../Frameworks/libother.dylib"],
        }

    def linked(self, path):
        return self.links.get(Path(path).name, [])

    def test_a_framework_only_a_dylib_links_is_preloaded(self):
        libs = editor_ab.preload_list(self.b, linked=self.linked)
        self.assertIn("/System/Library/Frameworks/GameController.framework/Versions/A/GameController", libs)
        self.assertIn("/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit", libs)

    def test_non_system_names_are_never_preloaded(self):
        libs = editor_ab.preload_list(self.b, linked=self.linked)
        self.assertTrue(all(x.startswith(("/System/", "/usr/lib/")) for x in libs), libs)

    def test_a_run_that_does_not_record_its_preloads_is_refused(self):
        import tempfile, json as js, types
        with tempfile.TemporaryDirectory() as d:
            fake = Path(d) / "probe"
            out = Path(d) / "o.json"
            fake.write_text("#!/bin/sh\n"
                            "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && o=\"$2\"; shift; done\n"
                            f"cat > \"$o\" <<'EOF'\n{js.dumps({'schema_version': 2, 'steps': [{'name': 'x'}]})}\nEOF\n",
                            encoding="utf-8")
            fake.chmod(0o755)
            args = types.SimpleNamespace(owner=None, format="clap", script=None, instrument=False, rt_audio=False)
            with self.assertRaises(SystemExit) as cm:
                editor_ab.run_probe(fake, args, str(self.b), 2, str(out), str(Path(d) / "o.wav"))
            self.assertIn("preloaded", str(cm.exception))

    def test_a_bundle_with_no_images_preloads_nothing(self):
        self.assertEqual(editor_ab.preload_list(self.b.parent / "missing.clap", linked=self.linked), [])


class PresentRate(unittest.TestCase):
    def test_a_longer_drag_at_the_same_rate_is_not_extra_presents(self):
        # B's drag lasts 10 ms longer and so catches one more vsync: same rate, not more work.
        a = [with_step(r, "knob", presents=34, frames=34, duration_ms=575.0) for r in runs()]
        b = [with_step(r, "knob", presents=35, frames=35, duration_ms=591.0) for r in runs()]
        rows = {r["metric"]: r["verdict"] for r in editor_ab.summarize(a, b)}
        self.assertEqual(rows["interaction_presents_per_s"], "pass")

    def test_a_higher_rate_fails(self):
        a = [with_step(r, "knob", presents=34, frames=34, duration_ms=575.0) for r in runs()]
        b = [with_step(r, "knob", presents=60, frames=60, duration_ms=575.0) for r in runs()]
        rows = {r["metric"]: r["verdict"] for r in editor_ab.summarize(a, b)}
        self.assertEqual(rows["interaction_presents_per_s"], "FAIL")


class Retention(unittest.TestCase):
    def test_slow_teardown_after_a_reopen_close_is_not_a_leak(self):
        # A's layers die more slowly (1..5 alive at 400 ms); B's die at once. Neither is kept.
        a = runs(reopens=reopens(layer_step=1), layers_alive_after_final_close=0)
        b = runs(reopens=reopens(layer_step=0), layers_alive_after_final_close=0)
        self.assertEqual(gate(a, b, "reopen"), "pass")
        self.assertEqual(gate(b, a, "reopen"), "pass")

    def test_a_layer_kept_after_the_final_close_fails(self):
        a = [dict(r, layers_alive_after_final_close=0) for r in runs()]
        b = [dict(r, layers_alive_after_final_close=1) for r in runs()]
        rows = {r["metric"]: r["verdict"] for r in editor_ab.summarize(a, b)}
        self.assertEqual(rows["layers_alive_after_final_close"], "FAIL")
        b0 = [dict(r, layers_alive_after_final_close=0) for r in runs()]
        rows = {r["metric"]: r["verdict"] for r in editor_ab.summarize(a, b0)}
        self.assertEqual(rows["layers_alive_after_final_close"], "pass")


def make_bundle(root, exe=b"exe-v1", dylib=b"lib-v1"):
    b = Path(root) / "P.clap"
    (b / "Contents" / "MacOS").mkdir(parents=True)
    (b / "Contents" / "Frameworks").mkdir(parents=True)
    (b / "Contents" / "MacOS" / "P").write_bytes(exe)
    (b / "Contents" / "Frameworks" / "libvellum-x.dylib").write_bytes(dylib)
    return b


def fake_probe(d, body=""):
    """A stand-in probe: runs `body`, then writes a well-formed run for the bundle it was given."""
    import json as js
    fake = Path(d) / "probe"
    run_json = js.dumps({"schema_version": 2, "steps": [{"name": "x"}], "preloaded": [], "preload_failed": []})
    fake.write_text("#!/bin/sh\n"
                    "o=; p=\n"
                    "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && o=\"$2\"; [ \"$1\" = --plugin ] && p=\"$2\"; shift; done\n"
                    f"{body}\n"
                    f"printf '%s' '{run_json[:-1]}, \"loaded_images\": \"'\"$p\"'/Contents/MacOS/P\"}}' > \"$o\"\n",
                    encoding="utf-8")
    fake.chmod(0o755)
    return fake


def probe_args(**kw):
    import types
    a = types.SimpleNamespace(owner=None, format="clap", script=None, instrument=False, rt_audio=False)
    a.__dict__.update(kw)
    return a


class SameBuild(unittest.TestCase):
    """Every file of a bundle is pinned, and checked after the quiet-window wait and after the run."""

    def setUp(self):
        import tempfile
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.d = Path(tmp.name)
        self.b = make_bundle(self.d)

    def test_a_bundle_rebuilt_at_the_same_path_is_refused(self):
        pinned = {str(self.b): editor_ab.bundle_identity(self.b)}
        (self.b / "Contents" / "MacOS" / "P").write_bytes(b"exe-v2")
        with self.assertRaises(SystemExit):
            editor_ab.check_same_build(str(self.b), pinned)

    def test_the_same_build_runs(self):
        pinned = {str(self.b): editor_ab.bundle_identity(self.b)}
        editor_ab.check_same_build(str(self.b), pinned)

    def test_a_changed_bundled_dylib_is_refused(self):
        pinned = {str(self.b): editor_ab.bundle_identity(self.b)}
        (self.b / "Contents" / "Frameworks" / "libvellum-x.dylib").write_bytes(b"lib-v2")
        with self.assertRaises(SystemExit):
            editor_ab.check_same_build(str(self.b), pinned)

    def test_a_missing_identity_is_never_equal(self):
        with self.assertRaises(SystemExit):
            editor_ab.check_same_build(str(self.b), {})
        empty = self.d / "Empty.clap"
        (empty / "Contents" / "MacOS").mkdir(parents=True)
        with self.assertRaises(SystemExit):
            editor_ab.bundle_identity(empty)

    def test_a_run_records_its_host_load_and_wall_time(self):
        fake = fake_probe(self.d, "sleep 0.3")
        args = probe_args(pinned_identity={str(self.b): editor_ab.bundle_identity(self.b)})
        data = editor_ab.run_probe(fake, args, str(self.b), 2, str(self.d / "o.json"), str(self.d / "o.wav"))
        for k in ("_load1_start", "_load1_end", "_load1", "_load5", "_wall_s"):
            self.assertIsInstance(data.get(k), float, k)
        self.assertGreaterEqual(data["_wall_s"], 0.3)
        self.assertEqual(data["_load1"], max(data["_load1_start"], data["_load1_end"]))

    def test_a_rebuild_during_the_quiet_window_wait_is_refused_before_the_probe_runs(self):
        from unittest import mock
        marker = self.d / "probe-ran"
        fake = fake_probe(self.d, f"touch '{marker}'")
        args = probe_args(pinned_identity={str(self.b): editor_ab.bundle_identity(self.b)})

        def rebuild(*a, **k):
            (self.b / "Contents" / "MacOS" / "P").write_bytes(b"exe-v2")
        import quiet_window
        with mock.patch.object(quiet_window, "wait_for_quiet", side_effect=rebuild):
            with self.assertRaises(SystemExit):
                editor_ab.run_probe(fake, args, str(self.b), 2, str(self.d / "o.json"), str(self.d / "o.wav"))
        self.assertFalse(marker.exists(), "the probe ran against a rebuilt bundle")

    def test_a_bundle_changed_during_the_run_is_refused(self):
        lib = self.b / "Contents" / "Frameworks" / "libvellum-x.dylib"
        fake = fake_probe(self.d, f"printf changed > '{lib}'")
        args = probe_args(pinned_identity={str(self.b): editor_ab.bundle_identity(self.b)})
        with self.assertRaises(SystemExit):
            editor_ab.run_probe(fake, args, str(self.b), 2, str(self.d / "o.json"), str(self.d / "o.wav"))

    def test_an_unchanged_bundle_runs_and_records_its_preloads(self):
        fake = fake_probe(self.d)
        args = probe_args(pinned_identity={str(self.b): editor_ab.bundle_identity(self.b)})
        data = editor_ab.run_probe(fake, args, str(self.b), 2, str(self.d / "o.json"), str(self.d / "o.wav"))
        self.assertEqual(data["_preload_intended"], [])
        self.assertIsNone(editor_ab.preload_problem(data))


class PreloadCoverage(unittest.TestCase):
    """Load time is judged only when every intended system library was loaded first."""

    def rows(self, a, b):
        return {r["metric"]: r["verdict"] for r in editor_ab.summarize(a, b)}

    def test_complete_preloads_judge_load_time(self):
        self.assertEqual(self.rows(runs(), runs())["load_ms_warm"], "pass")

    def test_a_partial_preload_failure_is_inconclusive(self):
        b = runs()
        b[2] = dict(b[2], preload_failed=["/usr/lib/libSystem.B.dylib"], preloaded=[])
        self.assertEqual(self.rows(runs(), b)["load_ms_warm"], "INCONCLUSIVE")

    def test_an_intended_preload_the_probe_did_not_load_is_inconclusive(self):
        b = [dict(r, preloaded=[]) for r in runs()]
        self.assertEqual(self.rows(runs(), b)["load_ms_warm"], "INCONCLUSIVE")

    def test_a_run_without_failure_accounting_is_inconclusive(self):
        b = runs()
        for r in b:
            del r["preload_failed"]
        self.assertEqual(self.rows(runs(), b)["load_ms_warm"], "INCONCLUSIVE")

    def test_an_unreadable_mach_o_stops_the_run(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            b = make_bundle(d, exe=bytes.fromhex("cffaedfe") + b"0" * 16)
            with self.assertRaises(SystemExit) as cm:
                editor_ab.run_probe(fake_probe(d), probe_args(), str(b), 2, str(Path(d) / "o.json"),
                                    str(Path(d) / "o.wav"))
            self.assertIn("cannot list", str(cm.exception))
            self.assertRaises(editor_ab.DiscoveryError, editor_ab.linked_libraries, b / "Contents" / "MacOS" / "P")


class LegacyRetention(unittest.TestCase):
    """Runs saved before the final-close count keep the per-close layer growth gated."""

    def test_replaying_a_legacy_receipt_that_grew_layers_still_fails(self):
        a = runs(reopens=reopens(layer_step=0))
        b = runs(reopens=reopens(layer_step=1))
        self.assertEqual(gate(a, b, "reopen"), "FAIL")

    def test_with_a_final_close_count_the_per_close_count_is_reported_only(self):
        a = [dict(r, layers_alive_after_final_close=0) for r in runs(reopens=reopens(layer_step=0))]
        b = [dict(r, layers_alive_after_final_close=0) for r in runs(reopens=reopens(layer_step=1))]
        self.assertEqual(gate(a, b, "reopen"), "pass")


class SampleAvailability(unittest.TestCase):
    """A statistic over too small a sample is absent, and one side missing it is inconclusive."""

    def rows(self, a, b):
        return {r["metric"]: r["verdict"] for r in editor_ab.summarize(a, b)}

    def test_a_starved_step_reads_as_its_whole_duration(self):
        # One update in a step the reference paints at cadence: the user saw one frame for the
        # whole step, so the interval is the step's duration, which fails against A's 16.7 ms.
        a = [with_step(r, "knob", frame_count=20, frame_interval_ms_p95=16.7) for r in runs()]
        b = [with_step(r, "knob", frame_count=1) for r in runs()]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "FAIL")

    def test_an_older_probe_zero_over_one_frame_is_not_a_fast_interval(self):
        a = [with_step(r, "knob", frame_count=20, frame_interval_ms_p95=16.7) for r in runs()]
        b = [with_step(r, "knob", frame_count=1, frame_interval_ms_p95=0.0) for r in runs()]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "FAIL")

    def test_a_zero_block_step_has_no_audio_cpu(self):
        a = [with_step(r, "audio_editor_closed", block_count=300, block_cpu_ms_p50=0.05, block_cpu_ms_p99=0.1)
             for r in runs()]
        b = [with_step(r, "audio_editor_closed", block_count=0, block_cpu_ms_p50=0.0, block_cpu_ms_p99=0.0)
             for r in runs()]
        rows = self.rows(a, b)
        self.assertEqual(rows["audio_cpu_ms_p50_editor_closed"], "INCONCLUSIVE")
        self.assertEqual(rows["audio_cpu_ms_p99_editor_closed"], "INCONCLUSIVE")

    def test_a_run_missing_a_cadence_step_is_inconclusive(self):
        b = runs()
        b[1] = copy.deepcopy(b[1])
        b[1]["steps"] = [s for s in b[1]["steps"] if s["name"] != "knob"]
        self.assertEqual(self.rows(runs(), b)["frame_interval_ms_p95"], "INCONCLUSIVE")

    def test_a_starved_step_without_a_duration_is_inconclusive(self):
        b = [with_step(r, "knob", frame_count=1, duration_ms=0.0) for r in runs()]
        self.assertEqual(self.rows(runs(), b)["frame_interval_ms_p95"], "INCONCLUSIVE")

    def test_starving_equally_on_both_sides_is_neutral(self):
        # The same build sometimes gives one update in a cadence step: one starved run on each
        # side is noise, not a verdict.
        a, b = runs(), runs()
        a[2] = with_step(a[2], "knob", frame_count=1)
        b[3] = with_step(b[3], "knob", frame_count=1)
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "pass")

    def test_frequent_starvation_fails_even_when_one_starved_reference_run_widens_the_floor(self):
        # One starved A run makes rule (1)'s floor the step's duration; B starving in most runs
        # must still fail, through the starvation count.
        a = runs(n=10)
        a[0] = with_step(a[0], "knob", frame_count=1)
        b = [with_step(r, "knob", frame_count=1) if i < 6 else r for i, r in enumerate(runs(n=10))]
        rows = {r["metric"]: r for r in editor_ab.summarize(a, b)}
        self.assertEqual(rows["frame_interval_ms_p95"]["verdict"], "FAIL")
        self.assertIn("starved", rows["frame_interval_ms_p95"].get("note", ""))

    def test_without_interaction_steps_the_interval_is_not_applicable(self):
        def no_input(r):
            r = copy.deepcopy(r)
            r["steps"] = [s for s in r["steps"] if not editor_ab.interaction(s)]
            return r
        a, b = [no_input(r) for r in runs()], [no_input(r) for r in runs()]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "n/a")

    def test_interaction_without_any_delivered_interval_is_inconclusive(self):
        # Frame time was asked for (the script interacts) and neither side delivered it, as when an
        # off-screen window never yields a screen update: not "not applicable".
        def starve(r):
            r = copy.deepcopy(r)
            for s in r["steps"]:
                if editor_ab.interaction(s):
                    s["frame_count"] = 0
                    s.pop("frame_interval_ms_p95", None)
            return r
        a, b = [starve(r) for r in runs()], [starve(r) for r in runs()]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "INCONCLUSIVE")

    def test_a_starved_candidate_step_is_not_dropped(self):
        # A measures cadence in both interaction steps; B is starved in one of them and fast in the
        # other. Taking B's worst over the steps it happened to measure would read B as faster.
        b = [with_step(r, "live_resize", frame_count=1) for r in runs()]
        b = [with_step(r, "knob", frame_interval_ms_p95=8.0) for r in b]
        self.assertEqual(self.rows(runs(), b)["frame_interval_ms_p95"], "FAIL")

    def test_sides_timed_by_different_paths_are_inconclusive(self):
        a = [with_step(r, "knob", metal_updates_handler_time=20) for r in runs()]
        b = [with_step(r, "knob", metal_updates_presented_time=20) for r in runs()]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "INCONCLUSIVE")
        same = [with_step(r, "knob", metal_updates_handler_time=20) for r in runs()]
        self.assertEqual(self.rows(a, same)["frame_interval_ms_p95"], "pass")

    def test_one_starved_reference_run_does_not_widen_the_floor(self):
        # A starves once; B is 18x slower in the same step without starving. The starved A run must
        # not put the step's duration into A's range and license B.
        a = runs(n=10)
        a[0] = with_step(a[0], "knob", frame_count=1)
        b = [with_step(r, "knob", frame_interval_ms_p95=300.0) for r in runs(n=10)]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "FAIL")

    def test_a_candidate_starving_every_run_fails_against_a_reference_starving_some(self):
        a = [with_step(r, "knob", frame_count=1) if i < 4 else r for i, r in enumerate(runs(n=10))]
        b = [with_step(r, "knob", frame_count=1) for r in runs(n=10)]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "FAIL")

    def test_half_starved_reference_still_compares_the_step(self):
        a = [with_step(r, "knob", frame_count=1) if i < 5 else r for i, r in enumerate(runs(n=10))]
        b = [with_step(r, "knob", frame_interval_ms_p95=150.0) for r in runs(n=10)]
        self.assertNotEqual(self.rows(a, b)["frame_interval_ms_p95"], "pass")

    def test_a_repeated_step_name_is_judged_on_every_instance(self):
        def twice(r, ms):
            r = copy.deepcopy(r)
            extra = copy.deepcopy(next(s for s in r["steps"] if s["name"] == "knob"))
            extra["frame_interval_ms_p95"] = ms
            r["steps"].append(extra)
            return r
        b = [twice(r, 500.0) for r in runs()]
        self.assertEqual(self.rows(runs(), b)["frame_interval_ms_p95"], "FAIL")

    def test_a_starved_step_with_a_tiny_duration_reads_at_least_the_reference_duration(self):
        # A starves the step in 4 of 10 runs and B in 6 (under the starvation-count limit). B's
        # starved runs report a 1 ms step: read as 1 ms they would make B look fast; they must read
        # at least A's median duration for the step.
        a = [with_step(r, "knob", frame_count=1) if i < 4 else r for i, r in enumerate(runs(n=10))]
        b = [with_step(r, "knob", frame_count=0, duration_ms=1.0) if i < 6 else r for i, r in enumerate(runs(n=10))]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "FAIL")

    def test_a_step_the_reference_paints_in_few_runs_still_judges_the_candidate(self):
        # A paints live_resize in 4 of 10 runs; B shows a 900 ms gap there in every run.
        a = [with_step(r, "live_resize", frame_count=1) if i >= 4 else r for i, r in enumerate(runs(n=10))]
        b = [with_step(r, "live_resize", frame_interval_ms_p95=900.0) for r in runs(n=10)]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "FAIL")

    def test_a_starved_step_without_a_reference_duration_is_inconclusive(self):
        a = [with_step(r, "knob", duration_ms=0.0) for r in runs()]
        b = [with_step(r, "knob", frame_count=1, duration_ms=1.0) if i == 0 else r for i, r in enumerate(runs())]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "INCONCLUSIVE")

    def test_a_step_the_reference_paints_in_too_few_runs_is_inconclusive(self):
        # A paints live_resize in 2 of 5 runs: fewer than three painting runs to judge B against.
        a = [with_step(r, "live_resize", frame_count=1) if i >= 2 else r for i, r in enumerate(runs())]
        b = [with_step(r, "live_resize", frame_interval_ms_p95=900.0) for r in runs()]
        rows = {r["metric"]: r for r in editor_ab.summarize(a, b)}
        self.assertEqual(rows["frame_interval_ms_p95"]["verdict"], "INCONCLUSIVE")
        self.assertIn("live_resize", rows["frame_interval_ms_p95"]["note"])

    def test_a_step_only_in_the_candidate_is_inconclusive(self):
        def extra(r):
            r = copy.deepcopy(r)
            s = copy.deepcopy(next(x for x in r["steps"] if x["name"] == "knob"))
            s["name"], s["frame_count"] = "knob2", 0
            r["steps"].append(s)
            return r
        rows = {r["metric"]: r for r in editor_ab.summarize(runs(), [extra(r) for r in runs()])}
        self.assertEqual(rows["frame_interval_ms_p95"]["verdict"], "INCONCLUSIVE")
        self.assertIn("knob2 (an interaction in B only)", rows["frame_interval_ms_p95"]["note"])

    def test_a_cadence_step_without_a_reference_duration_is_inconclusive(self):
        a = [with_step(r, "knob", duration_ms=0.0) for r in runs()]
        self.assertEqual(self.rows(a, runs())["frame_interval_ms_p95"], "INCONCLUSIVE")

    def test_one_long_reference_interval_does_not_open_the_floor(self):
        # One A run has a 2785 ms gap (seen on real data); B twice as slow as A's usual 16.7 ms
        # must still fail, and the floor must stay near A's usual spread.
        a = runs(n=10)
        a[2] = with_step(a[2], "knob", frame_interval_ms_p95=2785.0)
        b = [with_step(r, "knob", frame_interval_ms_p95=33.4) for r in runs(n=10)]
        rows = {r["metric"]: r for r in editor_ab.summarize(a, b)}
        self.assertEqual(rows["frame_interval_ms_p95"]["verdict"], "FAIL")
        self.assertLess(rows["frame_interval_ms_p95"]["floor"], 100.0)

    def test_a_floor_wider_than_twice_the_median_is_insensitive_not_pass(self):
        vals = [5.0, 5.0, 5.0, 5.0, 5.0, 5.0, 200.0, 200.0, 200.0, 200.0]
        a = [with_step(r, "knob", frame_interval_ms_p95=v) for r, v in zip(runs(n=10), vals)]
        b = [with_step(r, "knob", frame_interval_ms_p95=5.0) for r in runs(n=10)]
        rows = {r["metric"]: r for r in editor_ab.summarize(a, b)}
        self.assertEqual(rows["frame_interval_ms_p95"]["verdict"], "INSENSITIVE")
        self.assertEqual(editor_ab.verdict_of([rows["frame_interval_ms_p95"]], []), 3)

    def test_a_step_that_is_an_interaction_only_in_the_candidate_is_inconclusive(self):
        # A records "zoom" as an idle step; B drives it with a drag and shows a 2000 ms gap there.
        def zoom(r, inter):
            r = copy.deepcopy(r)
            s = step("zoom", frame_count=20, frame_interval_ms_p95=2000.0 if inter else 16.7, duration_ms=400.0,
                     ops=["drag"] if inter else ["idle"], events=5 if inter else 0)
            r["steps"].append(s)
            return r
        rows = {r["metric"]: r for r in editor_ab.summarize([zoom(r, False) for r in runs()],
                                                            [zoom(r, True) for r in runs()])}
        self.assertEqual(rows["frame_interval_ms_p95"]["verdict"], "INCONCLUSIVE")
        self.assertIn("zoom (an interaction in B only)", rows["frame_interval_ms_p95"]["note"])

    def test_starving_exactly_point_three_more_often_fails(self):
        a = [with_step(r, "knob", frame_count=1) if i < 1 else r for i, r in enumerate(runs(n=10))]
        b = [with_step(r, "knob", frame_count=1) if i < 4 else r for i, r in enumerate(runs(n=10))]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "FAIL")

    def test_a_sparse_step_missing_its_frame_count_in_b_is_not_read_as_starved(self):
        a = [with_step(r, "live_resize", frame_count=1) if i >= 4 else r for i, r in enumerate(runs(n=10))]
        b = [with_step(r, "live_resize", frame_count=None) for r in runs(n=10)]
        rows = {r["metric"]: r for r in editor_ab.summarize(a, b)}
        self.assertEqual(rows["frame_interval_ms_p95"]["verdict"], "INCONCLUSIVE")
        self.assertIn("missing in a B run", rows["frame_interval_ms_p95"]["note"])

    def test_a_failure_stands_when_another_step_cannot_be_judged(self):
        # B starves the cadence step knob in every run (a definite failure) and also has a step only
        # it treats as an interaction (unjudgeable): FAIL, with both named.
        def extra(r):
            r = copy.deepcopy(r)
            r["steps"].append(step("zoom", frame_count=20, frame_interval_ms_p95=16.7, duration_ms=400.0,
                                   ops=["drag"], events=5))
            return r
        b = [extra(with_step(r, "knob", frame_count=1)) for r in runs(n=10)]
        rows = {r["metric"]: r for r in editor_ab.summarize(runs(n=10), b)}
        self.assertEqual(rows["frame_interval_ms_p95"]["verdict"], "FAIL")
        note = rows["frame_interval_ms_p95"]["note"]
        self.assertIn("knob", note)
        self.assertIn("zoom", note)

    def test_a_floor_over_the_median_is_insensitive(self):
        vals = [20.0] * 6 + [60.0] * 4
        a = [with_step(r, "knob", frame_interval_ms_p95=v) for r, v in zip(runs(n=10), vals)]
        b = [with_step(r, "knob", frame_interval_ms_p95=20.0) for r in runs(n=10)]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "INSENSITIVE")

    def test_a_step_the_reference_mostly_does_not_paint_is_not_compared(self):
        a = [with_step(r, "live_resize", frame_count=1) for r in runs()]
        b = [with_step(r, "live_resize", frame_count=1) for r in runs()]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "pass")


class RawPresentCount(unittest.TestCase):
    def test_a_same_rate_count_difference_passes_the_overall_verdict(self):
        a = [with_step(r, "knob", presents=34, frames=34, duration_ms=575.0) for r in runs()]
        b = [with_step(r, "knob", presents=40, frames=40, duration_ms=675.0) for r in runs()]
        rows = editor_ab.summarize(a, b)
        by = {r["metric"]: r["verdict"] for r in rows}
        self.assertEqual(by["interaction_presents"], "info")
        self.assertEqual(by["interaction_presents_per_s"], "pass")
        self.assertEqual(editor_ab.verdict_of(rows, editor_ab.gates(a, b)), 0)


class GateVerdictExitCode(unittest.TestCase):
    def test_a_void_gate_row_is_inconclusive_not_a_pass(self):
        self.assertEqual(editor_ab.verdict_of([], [{"verdict": "pass"}, {"verdict": "VOID"}]), 3)

    def test_a_flag_gate_row_fails(self):
        self.assertEqual(editor_ab.verdict_of([], [{"verdict": "pass"}, {"verdict": "FLAG"}]), 1)

    def test_a_flag_outranks_a_void(self):
        self.assertEqual(editor_ab.verdict_of([], [{"verdict": "VOID"}, {"verdict": "FLAG"}]), 1)

    def test_pass_and_not_applicable_rows_exit_zero(self):
        self.assertEqual(editor_ab.verdict_of([], [{"verdict": "pass"}, {"verdict": "n/a"}]), 0)

    def test_a_missed_first_content_flag_exits_one_and_counts_runs(self):
        b = runs(10)
        b[2] = run(editor_first_content_ms=-1.0)
        gs = editor_ab.gates(runs(10), b)
        self.assertEqual(editor_ab.verdict_of([], gs), 1)
        ev = [g for g in gs if g["gate"] == "first-content"][0]["evidence"] if "gate" in gs[0] else ""
        self.assertIn("B 1 of 10", ev)


class StepClassification(unittest.TestCase):
    """Interaction rows are taken from steps that drove the editor, whatever their labels."""

    def with_lifecycle(self, r):
        r = copy.deepcopy(r)
        r["steps"][-1:-1] = [
            step("look", ops=["watch"], presents=500, frames=500, duration_ms=3000.0, cpu_ms=400.0, watch_frames=500),
            step("reopen5", ops=["reopen"], cpu_ms=300.0),
            step("reopen_close_0", ops=["reopen"], cpu_ms=300.0, close_ms=40.0, presents=5, frames=5),
            step("reopen_0", ops=["reopen"], cpu_ms=300.0, presents=30, frames=30, event_ms_total=80.0, events=0),
        ]
        return r

    def test_a_watch_under_a_neutral_label_and_a_reopen_are_not_interaction(self):
        a = runs()
        b = [self.with_lifecycle(r) for r in runs()]
        rows = {r["metric"]: r for r in editor_ab.summarize(a, b)}
        self.assertEqual(rows["interaction_cpu_ms"]["verdict"], "pass")
        self.assertEqual(rows["interaction_main_ms"]["verdict"], "pass")
        self.assertEqual(rows["interaction_presents"]["b"], rows["interaction_presents"]["a"])

    def test_a_click_under_any_label_is_interaction(self):
        b = [with_step(r, "idle_end", ops=["click"], events=1, cpu_ms=500.0) for r in runs()]
        rows = {r["metric"]: r["verdict"] for r in editor_ab.summarize(runs(), b)}
        self.assertEqual(rows["interaction_cpu_ms"], "FAIL")

    def test_runs_without_ops_fall_back_to_the_label(self):
        r = run()
        for s_ in r["steps"]:
            s_.pop("ops")
        names = [s_["name"] for s_ in r["steps"] if editor_ab.interaction(s_)]
        self.assertEqual(names, ["knob", "live_resize"])


def gfx_runs(requested=True, dirty=20.0, reclaim=20.0, status="ok", fail_step=None):
    out = []
    for r in runs():
        r = dict(r, footprint_detail_requested=requested)
        r["steps"] = [dict(s_) for s_ in r["steps"]]
        for s_ in r["steps"]:
            if requested:
                bad = fail_step is not None and (fail_step == "*" or s_["name"] == fail_step)
                s_.update(gfx_status="failed" if bad else status,
                          gfx_dirty_mb=-1.0 if bad else dirty, gfx_reclaimable_mb=-1.0 if bad else reclaim)
            else:
                s_.update(gfx_status="disabled", gfx_dirty_mb=-1.0, gfx_reclaimable_mb=-1.0)
        out.append(r)
    return out


class GraphicsFootprint(unittest.TestCase):
    """The gated allocation is dirty plus reclaimable; a requested reading that failed never passes."""

    def rows(self, a, b):
        return {r["metric"]: r["verdict"] for r in editor_ab.summarize(a, b)}

    def test_not_requested_is_not_applicable(self):
        self.assertEqual(self.rows(gfx_runs(False), gfx_runs(False))["gfx_alloc_after_interaction_mb"], "n/a")

    def test_a_measured_zero_is_a_value(self):
        rows = self.rows(gfx_runs(dirty=0.0, reclaim=0.0), gfx_runs(dirty=0.0, reclaim=0.0))
        self.assertEqual(rows["gfx_alloc_after_interaction_mb"], "pass")
        self.assertEqual(rows["gfx_alloc_after_open_mb"], "pass")

    def test_a_partial_failure_is_inconclusive(self):
        rows = self.rows(gfx_runs(), gfx_runs(fail_step="knob"))
        self.assertEqual(rows["gfx_alloc_after_interaction_mb"], "INCONCLUSIVE")
        self.assertEqual(rows["gfx_alloc_after_open_mb"], "pass")

    def test_a_total_failure_is_inconclusive(self):
        rows = self.rows(gfx_runs(), gfx_runs(fail_step="*"))
        self.assertEqual(rows["gfx_alloc_after_interaction_mb"], "INCONCLUSIVE")
        self.assertEqual(rows["gfx_alloc_after_open_mb"], "INCONCLUSIVE")
        # Failed on both sides is still a requested measurement that never arrived, not n/a.
        rows = self.rows(gfx_runs(fail_step="*"), gfx_runs(fail_step="*"))
        self.assertEqual(rows["gfx_alloc_after_interaction_mb"], "INCONCLUSIVE")
        self.assertEqual(rows["gfx_alloc_after_open_mb"], "INCONCLUSIVE")

    def test_the_sum_is_gated_whichever_pool_holds_it(self):
        a = gfx_runs(dirty=20.0, reclaim=20.0)
        self.assertEqual(self.rows(a, gfx_runs(dirty=30.0, reclaim=10.0))["gfx_alloc_after_interaction_mb"], "pass")
        # More in total, less dirty: only the sum sees it.
        self.assertEqual(self.rows(a, gfx_runs(dirty=5.0, reclaim=50.0))["gfx_alloc_after_interaction_mb"], "FAIL")
        # More in total, less reclaimable.
        self.assertEqual(self.rows(a, gfx_runs(dirty=35.0, reclaim=15.0))["gfx_alloc_after_interaction_mb"], "FAIL")


def with_closes(r, ms):
    r = copy.deepcopy(r)
    r["steps"].append(step("final_close", ops=[], close_ms=ms))
    return r


class CloseTime(unittest.TestCase):
    def rows(self, a, b):
        return {r["metric"]: r["verdict"] for r in editor_ab.summarize(a, b)}

    def test_close_within_epsilon_passes_and_beyond_fails(self):
        a = [with_closes(r, 20.0) for r in runs()]
        self.assertEqual(self.rows(a, [with_closes(r, 24.0) for r in runs()])["close_ms"], "pass")
        self.assertEqual(self.rows(a, [with_closes(r, 26.0) for r in runs()])["close_ms"], "FAIL")

    def test_a_candidate_with_no_recorded_close_is_inconclusive(self):
        a = [with_closes(r, 20.0) for r in runs()]
        self.assertEqual(self.rows(a, runs())["close_ms"], "INCONCLUSIVE")


class CutoverMetrics(unittest.TestCase):
    """The rows the cutover gate needs beyond the originals: audio CPU p50, latency, frame time and
    main-thread time per event. Each passes an identical B and fails a B that is worse on it."""

    def rows(self, a, b):
        return {r["metric"]: r["verdict"] for r in editor_ab.summarize(a, b)}

    def test_audio_cpu_p50_with_the_editor_in_use(self):
        a = [with_step(r, "knob", block_cpu_ms_p50=0.05) for r in runs()]
        self.assertEqual(self.rows(a, a)["audio_cpu_ms_p50_editor_in_use"], "pass")
        b = [with_step(r, "knob", block_cpu_ms_p50=0.2) for r in runs()]
        self.assertEqual(self.rows(a, b)["audio_cpu_ms_p50_editor_in_use"], "FAIL")

    def test_audio_cpu_with_the_editor_closed(self):
        a = [with_step(r, "audio_editor_closed", block_cpu_ms_p50=0.05, block_cpu_ms_p99=0.1) for r in runs()]
        b = [with_step(r, "audio_editor_closed", block_cpu_ms_p50=0.05, block_cpu_ms_p99=0.4) for r in runs()]
        rows = self.rows(a, b)
        self.assertEqual(rows["audio_cpu_ms_p50_editor_closed"], "pass")
        self.assertEqual(rows["audio_cpu_ms_p99_editor_closed"], "FAIL")

    def test_added_latency_fails(self):
        a = [dict(r, latency_samples=0) for r in runs()]
        self.assertEqual(self.rows(a, a)["latency_samples_gated"], "pass")
        self.assertEqual(self.rows(a, [dict(r, latency_samples=64) for r in runs()])["latency_samples_gated"], "FAIL")

    def test_slower_frames_fail(self):
        a = [with_step(r, "knob", frame_interval_ms_p95=16.7) for r in runs()]
        b = [with_step(r, "knob", frame_interval_ms_p95=33.4) for r in runs()]
        self.assertEqual(self.rows(a, b)["frame_interval_ms_p95"], "FAIL")
        self.assertEqual(self.rows(a, a)["frame_interval_ms_p95"], "pass")

    def test_more_main_thread_time_per_event_fails(self):
        a = [with_step(r, "knob", events=20, event_ms_total=10.0) for r in runs()]
        b = [with_step(r, "knob", events=20, event_ms_total=40.0) for r in runs()]
        self.assertEqual(self.rows(a, b)["main_ms_per_event"], "FAIL")
        self.assertEqual(self.rows(a, a)["main_ms_per_event"], "pass")


def paired_fixture(pairs=10):
    blocks = []
    for index in range(pairs):
        samples = {}
        for arm_index, arm in enumerate(ab.ARMS):
            provider = "pulp" if arm in ("a", "aa") else "vellum"
            defect = arm == "defect"
            pid = 1000 + index * len(ab.ARMS) + arm_index
            samples[arm] = {
                "first_frame_ms": 20 + 8 * defect,
                "frame_intervals_ms": [20 + 8 * defect] * ab.FRAMES,
                "rss_bytes": (80 + 16 * defect) * 1024**2,
                "pid": pid,
                "binary_sha256": provider,
                "expected_ui_provider": provider,
                "path": {"pid": pid, "binary_sha256": provider, "ui_provider": provider,
                         "render_path": "cpu-raster", "backend": "gdi", "adapter_class": "none",
                         "adapter_name": "none", "evidence": "paint trace"},
            }
        blocks.append({"quiet": True, "samples": samples})
    return blocks


class NonMacEditorAB(unittest.TestCase):
    def test_quiet_equivalent_builds_pass_with_all_controls_detected(self):
        rows = ab.judge(paired_fixture(), 10)
        self.assertEqual({row["status"] for row in rows.values()}, {"PASS"})
        self.assertTrue(all(row["defects_detected"] == 10 for row in rows.values()))

    def test_regression_per_metric(self):
        for key, value in (("first_frame_ms", 45), ("frame_intervals_ms", [40] * ab.FRAMES),
                           ("rss_bytes", 128 * 1024**2)):
            with self.subTest(key=key):
                blocks = paired_fixture()
                for block in blocks:
                    for arm in ("b", "defect"):
                        sample = block["samples"][arm]
                        old_value = sample[key]
                        base = block["samples"]["a"][key]
                        if isinstance(value, list):
                            sample[key] = [v + old - a for v, old, a in zip(value, old_value, base)]
                        else:
                            sample[key] = value + old_value - base
                rows = ab.judge(blocks, 10)
                self.assertEqual(rows[key.replace("intervals", "interval")]["status"], "FAIL")
                self.assertEqual(sum(row["status"] == "PASS" for row in rows.values()), 2)

    def test_undetected_control_withholds_pass(self):
        blocks = paired_fixture()
        for block in blocks[:2]:
            block["samples"]["defect"]["first_frame_ms"] = 20
        row = ab.judge(blocks, 10)["first_frame_ms"]
        self.assertEqual(row["status"], "UNMEASURED")
        self.assertEqual(row["defects_detected"], 8)
        self.assertIn("INSENSITIVE", row["reason"])
        blocks[0]["samples"]["defect"]["first_frame_ms"] = 28
        self.assertEqual(ab.judge(blocks, 10)["first_frame_ms"]["status"], "PASS")

    def test_noisy_aa_withholds_pass_even_if_negative_is_visible(self):
        blocks = paired_fixture()
        for block in blocks[::2]:
            block["samples"]["aa"]["first_frame_ms"] += 16
        self.assertEqual(ab.judge(blocks, 10)["first_frame_ms"]["status"], "UNMEASURED")

    def test_bad_path_or_wrong_provider_withholds_pass(self):
        for field, value in (("backend", "x11"), ("pid", 1), ("binary_sha256", "other"),
                             ("adapter_class", "hardware"), ("ui_provider", "pulp"),
                             ("evidence", "")):
            with self.subTest(field=field):
                blocks = paired_fixture()
                blocks[0]["samples"]["b"]["path"][field] = value
                rows = ab.judge(blocks, 10)
                self.assertEqual({row["status"] for row in rows.values()}, {"UNMEASURED"})

    def test_missing_and_nonfinite_observation_is_unmeasured(self):
        blocks = paired_fixture()
        blocks[0]["samples"]["b"]["frame_intervals_ms"].pop()
        rows = ab.judge(blocks, 10)
        self.assertEqual(rows["frame_interval_ms"]["status"], "UNMEASURED")
        self.assertEqual(rows["rss_bytes"]["status"], "UNMEASURED")
        self.assertEqual(rows["first_frame_ms"]["status"], "PASS")
        blocks = paired_fixture()
        blocks[1]["samples"]["b"]["rss_bytes"] = float("nan")
        self.assertEqual(ab.judge(blocks, 10)["rss_bytes"]["status"], "UNMEASURED")

    def test_smoke_requires_all_five_pairs_to_agree(self):
        blocks = paired_fixture(5)
        blocks[0]["samples"]["b"]["first_frame_ms"] += 20
        blocks[0]["samples"]["defect"]["first_frame_ms"] += 20
        self.assertEqual(ab.judge(blocks, 5)["first_frame_ms"]["status"], "UNMEASURED")

    def test_too_many_noisy_blocks_withhold_pass(self):
        clean = paired_fixture()
        noisy = [{"quiet": False}] * 5
        self.assertEqual(ab.judge(clean + noisy, 10)["first_frame_ms"]["status"], "UNMEASURED")
        self.assertEqual(ab.judge(clean + noisy[:4], 10)["first_frame_ms"]["status"], "PASS")
        self.assertFalse(ab.quiet_block(100, 106, None, None))
        self.assertFalse(ab.quiet_block(100, 103, (10, 0), (110, 2)))
        self.assertTrue(ab.quiet_block(100, 103, (10, 0), (110, 1)))

    def test_vm_quiet_policy(self):
        receipt = {"quiet": True, "running_vms": 1, "host_idle_percent": [80, 85, 90],
                   "guest_idle_percent": 90}
        self.assertTrue(ab.host_quiet(receipt, "utm"))
        self.assertFalse(ab.host_quiet(dict(receipt, running_vms=2), "utm"))
        self.assertFalse(ab.host_quiet(dict(receipt, guest_idle_percent=89), "utm"))
        self.assertFalse(ab.host_quiet({"quiet": True}, "proxmox"))
        self.assertTrue(ab.host_quiet({"quiet": True, "pinned_cores": True}, "proxmox"))

    def test_probe_cannot_supply_its_own_path(self):
        fixture = copy.deepcopy(paired_fixture()[0]["samples"]["b"])
        fixture.update(product="com.pulp.gain", defect=False)
        args = SimpleNamespace(probe="probe", path_observer=None)
        with patch.object(ab, "run_json", return_value=fixture):
            sample = ab.collect_sample(args, Path("plugin.clap"), "vellum", Path("trace"), "b")
        self.assertIsNone(ab.render_path(sample))


class NonMacDriver(unittest.TestCase):
    """Drive collection to verdict with controlled probe, observer and quiet helper."""

    def run_driver(self, probe_for, quiet_for=None, pairs=5, observer=True):
        calls = {"probe": [], "observer": [], "quiet": 0}
        out = Path(tempfile.mkdtemp()) / "evidence"
        args = SimpleNamespace(
            probe="probe", a=Path("a.clap"), b=Path("b.clap"), out=out, pairs=pairs,
            path_observer="observer" if observer else None, host_class="hosted",
            quiet_check="quiet" if quiet_for else None)
        counter = iter(range(1, 10_000))

        def fake_json(command, **kwargs):
            if command[0] == "probe":
                plugin, mode = Path(command[1]), command[2]
                calls["probe"].append((plugin.name, mode, kwargs["env"].get("PULP_TRACE_PATH")))
                return probe_for(plugin.name, mode, next(counter))
            if command[0] == "observer":
                calls["observer"].append(command[1:])
                _, pid, sha, plugin = command[1:]
                provider = "pulp" if plugin == "a.clap" else "vellum"
                return {"pid": int(pid), "binary_sha256": sha, "ui_provider": provider,
                        "render_path": "cpu-raster", "backend": "gdi", "adapter_class": "none",
                        "adapter_name": "none", "evidence": "trace"}
            calls["quiet"] += 1
            return quiet_for(calls["quiet"])

        def fake_digest(path):
            return "pulp" if path.name == "a.clap" else "vellum"

        patches = (patch.object(ab, "run_json", fake_json), patch.object(ab, "digest", fake_digest),
                   patch.object(ab, "calibration", lambda: 1000),
                   patch.object(ab.platform, "system", lambda: "Windows"))
        for item in patches:
            item.start()
            self.addCleanup(item.stop)
        # a trace file must exist for the observer to be consulted
        real_collect = ab.collect_sample

        def collect(args_, plugin, receipt, trace, arm):
            trace.touch()
            return real_collect(args_, plugin, receipt, trace, arm)

        with patch.object(ab, "collect_sample", collect):
            code = ab.run(args)
        return code, out, calls

    @staticmethod
    def healthy(plugin, mode, pid):
        defect = mode == "defect"
        return {"product": "com.pulp.gain", "pid": pid, "defect": defect,
                "first_frame_ms": 20 + 8 * defect, "rss_bytes": (80 + 16 * defect) * 1024**2,
                "frame_intervals_ms": [20 + 8 * defect] * ab.FRAMES}

    def test_pass_exit_zero_binds_arms_observer_and_keeps_artifacts(self):
        code, out, calls = self.run_driver(self.healthy)
        self.assertEqual(code, 0)
        verdict = json.loads((out / "verdict.json").read_text(encoding="utf-8"))
        self.assertEqual({row["status"] for row in verdict["metrics"].values()}, {"PASS"})
        self.assertEqual(json.loads((out / "unmeasured.json").read_text(encoding="utf-8")), {})
        self.assertEqual(len(verdict["blocks"]), 5)
        for plugin, mode, trace in calls["probe"]:
            self.assertTrue(trace.endswith(".pftrace"))
        first = verdict["blocks"][0]
        self.assertEqual(first["order"], list(ab.ARMS))
        for arm, sample in first["samples"].items():
            self.assertEqual(sample["expected_ui_provider"], "pulp" if arm in ("a", "aa") else "vellum")
        # B-side arms ran the B plug-in; the defect arm ran in defect mode
        modes = {(name, mode) for name, mode, _ in calls["probe"]}
        self.assertEqual(modes, {("a.clap", "normal"), ("b.clap", "normal"), ("b.clap", "defect")})
        # observer gets trace, pid, binary fingerprint and plug-in path
        self.assertEqual(len(calls["observer"]), 20)
        trace, pid, sha, plugin = calls["observer"][0]
        self.assertEqual((sha, plugin), ("pulp", "a.clap"))
        self.assertEqual(pid, str(first["samples"]["a"]["pid"]))

    def test_planted_regression_exits_one(self):
        def regressed(plugin, mode, pid):
            sample = self.healthy(plugin, mode, pid)
            if plugin == "b.clap":
                sample["first_frame_ms"] += 20
            return sample
        code, out, _ = self.run_driver(regressed)
        self.assertEqual(code, 1)
        verdict = json.loads((out / "verdict.json").read_text(encoding="utf-8"))
        self.assertEqual(verdict["metrics"]["first_frame_ms"]["status"], "FAIL")

    def test_missing_observer_is_unmeasured_exit_two(self):
        code, out, _ = self.run_driver(self.healthy, observer=False)
        self.assertEqual(code, 2)
        ledger = json.loads((out / "unmeasured.json").read_text(encoding="utf-8"))
        self.assertEqual(set(ledger), set(ab.METRICS))

    def test_probe_failure_is_recorded_not_fatal(self):
        def broken(plugin, mode, pid):
            raise ValueError("probe exploded")
        code, out, _ = self.run_driver(broken)
        self.assertEqual(code, 2)
        verdict = json.loads((out / "verdict.json").read_text(encoding="utf-8"))
        self.assertEqual(verdict["blocks"][0]["samples"]["a"]["error"], "probe exploded")

    def test_quiet_helper_failure_rejects_block_and_persists_evidence(self):
        def flaky(call):
            if call == 3:
                raise ValueError("helper timed out")
            return {"quiet": True}
        code, out, _ = self.run_driver(self.healthy, quiet_for=flaky)
        verdict = json.loads((out / "verdict.json").read_text(encoding="utf-8"))
        rejected = [block for block in verdict["blocks"] if not block["quiet"]]
        self.assertEqual(len(rejected), 1)
        self.assertIn("helper timed out", json.dumps(rejected[0]["host_quiet_receipts"]))
        self.assertTrue((out / "unmeasured.json").is_file())
        self.assertEqual(code, 0)

    def test_digest_matches_sha256(self):
        import hashlib
        path = Path(tempfile.mkdtemp()) / "x.clap"
        path.write_bytes(b"abc" * 1_000_000)
        self.assertEqual(ab.digest(path), hashlib.sha256(b"abc" * 1_000_000).hexdigest())



MIDI_LAYOUT = {"audio_in": 0, "audio_out": 0, "note_in": 1, "note_out": 1,
               "audio_inputs": [], "audio_outputs": []}


def midi_run(events=None, layout=MIDI_LAYOUT, frames=2048, **over):
    """A complete MIDI-only observation, with short-message shorthand for test inputs."""
    r = run(**over)
    r["bus_layout"] = dict(layout)
    r["block"] = 64
    r["midi_frames"] = frames
    r["midi_complete"] = True
    r.setdefault("midi_input_dialects", ["clap"] * layout["note_in"])
    r.setdefault("midi_param_changes", [])
    r.setdefault("rt_audio", {"requested": False, "applied": False, "kr": 0})
    for s in r["steps"]:
        s.update(midi_out=[], midi_begin_frame=0, midi_end_frame=0)
    knob = next(s for s in r["steps"] if s["name"] == "knob")
    r["midi_out"] = [[e[0], 0, "midi", *e[1:]] if len(e) == 4 else list(e)
                     for e in (events if events is not None else
                               [[10, 0x90, 60, 100], [500, 0x80, 60, 0], [700, 0x90, 64, 90]])]
    knob.update(midi_out=copy.deepcopy(r["midi_out"]), midi_begin_frame=0, midi_end_frame=r["midi_frames"])
    return r


class MidiOutput(unittest.TestCase):
    def test_the_same_notes_pass(self):
        self.assertEqual(gate([midi_run() for _ in range(5)], [midi_run() for _ in range(5)], "midi-output"), "pass")

    def test_a_dropped_note_fails(self):
        b = [midi_run([[10, 0x90, 60, 100], [500, 0x80, 60, 0]]) for _ in range(5)]
        self.assertEqual(gate([midi_run() for _ in range(5)], b, "midi-output"), "FAIL")

    def test_a_changed_velocity_fails(self):
        b = [midi_run([[10, 0x90, 60, 101], [500, 0x80, 60, 0], [700, 0x90, 64, 90]]) for _ in range(5)]
        self.assertEqual(gate([midi_run() for _ in range(5)], b, "midi-output"), "FAIL")

    def test_timing_within_one_block_passes(self):
        b = [midi_run([[60, 0x90, 60, 100], [470, 0x80, 60, 0], [764, 0x90, 64, 90]]) for _ in range(5)]
        self.assertEqual(gate([midi_run() for _ in range(5)], b, "midi-output"), "pass")

    def test_timing_beyond_one_block_fails(self):
        b = [midi_run([[10, 0x90, 60, 100], [500, 0x80, 60, 0], [765, 0x90, 64, 90]]) for _ in range(5)]
        self.assertEqual(gate([midi_run() for _ in range(5)], b, "midi-output"), "FAIL")

    def test_a_step_a_does_not_reproduce_is_judged_against_a_range(self):
        # A's own runs emit two or three notes in the step, so exact matching cannot apply there.
        a = [midi_run() for _ in range(3)] + [midi_run([[10, 0x90, 60, 100], [500, 0x80, 60, 0]]) for _ in range(2)]
        b_ok = [midi_run([[10, 0x90, 60, 100], [500, 0x80, 60, 0]]) for _ in range(5)]
        b_bad = [midi_run([[10, 0x90, 61, 100], [500, 0x80, 61, 0]]) for _ in range(5)]
        self.assertEqual(gate(a, b_ok, "midi-output"), "pass")
        self.assertEqual(gate(a, b_bad, "midi-output"), "FAIL")
        row = next(g for g in editor_ab.gates(a, b_ok) if g["gate"] == "midi-output")
        self.assertIn("count ranges in 1 variable intervals", row["evidence"])

    def test_variable_events_do_not_hide_moved_repeatable_events(self):
        stable = [[10, 0x90, 60, 100], [500, 0x80, 60, 0]]
        optional = [700, 0xb0, 7, 90]
        a = [midi_run(stable + [optional]), midi_run(stable)]
        self.assertEqual(gate(a, [midi_run(stable)], "midi-output"), "pass")
        moved_stable = [[200, *stable[0][1:]], stable[1]]
        self.assertEqual(gate(a, [midi_run(moved_stable)], "midi-output"), "FAIL")
        moved_optional = [1400, *optional[1:]]
        self.assertEqual(gate(a, [midi_run(stable + [moved_optional])], "midi-output"), "FAIL")

    def test_payload_counts_do_not_follow_unrelated_variable_output(self):
        note = [96, 0x90, 60, 100]
        unrelated = [[frame, 0xb0, 1, 32] for frame in (180, 270, 360)]
        a = [midi_run([note, *unrelated]), midi_run([])]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        b = [midi_run([[350, *note[1:]]])]
        self.assertEqual(gate(a, b, "midi-output"), "FAIL")

    def test_repeatable_payloads_keep_timing_when_their_order_varies(self):
        note = [96, 0x90, 60, 100]
        a = [midi_run([[80, 0xb0, 7, 90], note]), midi_run([note, [100, 0xb0, 7, 90]])]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        b = [midi_run([[80, 0xb0, 7, 90], [350, *note[1:]]])]
        self.assertEqual(gate(a, b, "midi-output"), "FAIL")

    def test_repeatable_event_order_at_the_same_sample_is_checked(self):
        events = [[96, 0xb0, 7, 90], [96, 0x90, 60, 100]]
        a = [midi_run(events)]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        self.assertEqual(gate(a, [midi_run(events[::-1])], "midi-output"), "FAIL")

    def test_dense_fixed_order_checks_the_last_pair(self):
        events = [[96, 0, "note-on", note_id, 0, 60, 0.5] for note_id in range(4096)]
        a = [midi_run(events)]
        shifted = [[97, *event[1:]] for event in events]
        self.assertEqual(gate(a, [midi_run(shifted)], "midi-output"), "pass")
        shifted[-2:] = reversed(shifted[-2:])
        row = gate_row(a, [midi_run(shifted)], "midi-output")
        self.assertEqual(row["verdict"], "FAIL")
        self.assertIn("changes repeatable event order", row["evidence"])

    def test_dense_disagreeing_reference_orders_exhaust_pair_budget(self):
        events = [[96, 0, "note-on", note_id, 0, 60, 0.5] for note_id in [0] * 510 + [1, 2]]
        a = [midi_run(events), midi_run(events[:-2] + events[-2:][::-1])]
        shifted = midi_run([[97, *event[1:]] for event in events])
        self.assertEqual(gate(a[:1], [shifted], "midi-output"), "pass")
        self.assertEqual(gate(a, [shifted], "midi-output"), "INCONCLUSIVE")

    def test_one_variable_pair_does_not_hide_another_pairs_order(self):
        x, y, z = [[96, 0xb0, controller, 90] for controller in (1, 2, 3)]
        a = [midi_run([x, y, z]), midi_run([y, x, z])]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        self.assertEqual(gate(a, [midi_run([x, z, y])], "midi-output"), "FAIL")

    def test_optional_duplicate_does_not_steal_an_ordered_occurrence(self):
        early = [10, 0xb0, 7, 90]
        x, y = [[70, 0xb0, controller, 90] for controller in (7, 8)]
        a = [midi_run([early, y, x]), midi_run([y, [90, *x[1:]]])]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        self.assertEqual(gate(a, [midi_run([early, y, [71, *x[1:]]])], "midi-output"), "pass")
        self.assertEqual(gate(a, [midi_run([early, x, y])], "midi-output"), "FAIL")

    def test_same_frame_duplicates_preserve_an_order_every_reference_shows(self):
        x, y = [[96, 0xb0, controller, 90] for controller in (7, 8)]
        a = [midi_run([x, y, x]), midi_run([y, x])]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        self.assertEqual(gate(a, [midi_run([x, y])], "midi-output"), "FAIL")
        self.assertEqual(gate(a, [midi_run([x, x, y])], "midi-output"), "FAIL")

    def test_same_frame_order_requires_one_assignment_for_all_pairs(self):
        x, y, z = [[96, 0xb0, controller, 90] for controller in (7, 8, 9)]
        a = [midi_run([x, y, z]), midi_run([x, y, z, y])]
        matching = midi_run([[97, *event[1:]] for event in (x, y, z, y)])
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        self.assertEqual(gate(a, [matching], "midi-output"), "pass")
        self.assertEqual(gate(a, [midi_run([y, x, z, y])], "midi-output"), "FAIL")

    def test_reference_pairs_without_a_joint_order_witness_are_inconclusive(self):
        x, y, z = [[96, 0xb0, controller, 90] for controller in (7, 8, 9)]
        a = [midi_run([x, y, z]), midi_run([y, x, z, y])]
        shifted = midi_run([[97, *event[1:]] for event in (y, x, z, y)])
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        self.assertEqual(gate(a, [shifted], "midi-output"), "INCONCLUSIVE")

    def test_optional_duplicate_can_use_its_window_before_the_required_occurrence(self):
        def messages(*frames):
            return midi_run([[frame, 0xb0, 7, 90] for frame in frames])

        a = [messages(40, 100), messages(110)]
        self.assertEqual(gate(a, [messages(41, 135)], "midi-output"), "pass")
        self.assertEqual(gate(a, [messages(135, 136)], "midi-output"), "FAIL")
        a = [messages(40, 100), messages(104)]
        for order in (a, a[::-1]):
            for frames, expected in (((104,), "pass"), ((105,), "pass"), ((169,), "FAIL"),
                                     ((105, 106), "FAIL")):
                with self.subTest(first=order[0]["midi_out"], frames=frames):
                    self.assertEqual(gate(order, [messages(*frames)], "midi-output"), expected)

    def test_exact_reference_occurrences_survive_early_duplicates(self):
        def messages(*frames):
            return midi_run([[frame, 0xb0, 7, 90] for frame in frames])

        references = [messages(0, 64, 128), messages(64, 128, 193)]
        for order in (references, references[::-1]):
            self.assertEqual(gate(order, order, "midi-output"), "pass")
            self.assertEqual(gate(order, [messages(0, 1, 257)], "midi-output"), "FAIL")

    def test_order_witness_must_leave_the_duplicate_in_its_variable_interval(self):
        y = [100, 0xb0, 8, 90]
        x = [110, 0xb0, 7, 90]
        a = [midi_run([y, x, [170, *x[1:]]]), midi_run([y, x])]
        self.assertEqual(gate(a, [midi_run([y, [120, *x[1:]], [130, *x[1:]]])], "midi-output"), "pass")
        self.assertEqual(gate(a, [midi_run([[90, *x[1:]], y, [120, *x[1:]]])], "midi-output"), "FAIL")

    def test_variable_timing_keeps_each_runs_payload_count_bounds(self):
        early, late = [[frame, 0xb0, 7, 90] for frame in (100, 500)]
        a = [midi_run([early]), midi_run([late])]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        for events in ([], [early, late]):
            with self.subTest(events=events):
                self.assertEqual(gate(a, [midi_run(events)], "midi-output"), "FAIL")

    def test_run_wide_total_and_payload_counts_are_checked_independently(self):
        early_x, early_y = [[100, 0xb0, controller, 90] for controller in (7, 8)]
        late_x, late_y = [[500, 0xb0, controller, 90] for controller in (7, 8)]
        a = [midi_run([early_x]), midi_run([late_y])]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        self.assertEqual(gate(a, [midi_run([early_x, late_y])], "midi-output"), "FAIL")
        a = [midi_run([early_x, late_y]), midi_run([early_y, late_x])]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        self.assertEqual(gate(a, [midi_run([early_x, late_x])], "midi-output"), "FAIL")

    def test_same_layout_with_different_input_dialects_is_inconclusive(self):
        a, b = midi_run(), midi_run(midi_input_dialects=["midi1"])
        self.assertEqual(gate([a], [b], "bus-layout"), "pass")
        self.assertEqual(gate([a], [a], "midi-output"), "pass")
        row = gate_row([a], [b], "midi-output")
        self.assertEqual(row["verdict"], "INCONCLUSIVE")
        self.assertIn("stimulus dialects differ", row["evidence"])

    def test_a_different_applied_parameter_schedule_is_inconclusive(self):
        a, b = [with_step(midi_run(midi_param_changes=[[frame, 1, 0.25]]), "knob", ops=["set_param"])
                for frame in (256, 512)]
        self.assertEqual(gate([a], [a], "midi-output"), "pass")
        self.assertEqual(gate([a], [b], "midi-output"), "INCONCLUSIVE")

    def test_parameter_change_must_belong_to_its_script_step(self):
        for frame, expected in ((64, "INCONCLUSIVE"), (1024, "pass"), (1984, "pass"),
                                (2048, "INCONCLUSIVE")):
            with self.subTest(frame=frame):
                sample = with_step(midi_run([], frames=3072, midi_param_changes=[[frame, 1, 0.25]]),
                                   "knob", ops=["set_param"], midi_begin_frame=1024, midi_end_frame=2048)
                row = gate_row([sample], [sample], "midi-output")
                self.assertEqual(row["verdict"], expected)
                if expected == "INCONCLUSIVE":
                    self.assertIn("outside its set_param step", row["evidence"])

    def test_a_different_bus_layout_fails(self):
        b = [midi_run(layout={"audio_in": 0, "audio_out": 2, "note_in": 1, "note_out": 1}) for _ in range(5)]
        self.assertEqual(gate([midi_run() for _ in range(5)], b, "bus-layout"), "FAIL")

    def test_midi_only_runs_skip_the_audio_gates(self):
        a = [midi_run(rate=48000) for _ in range(5)]
        b = [with_step(midi_run(rate=48000, output_rms_db_editor_closed=-200), "knob", blocks_over_budget=3,
                       blocks_over_budget_waiting=1) for _ in range(5)]
        rows = {g["gate"]: g["verdict"] for g in editor_ab.gates(a, b)}
        for name in ("audio-unchanged", "audio-with-editor", "audio-level-spectrum"):
            self.assertEqual(rows[name], "n/a", name)
        self.assertEqual(rows["bus-layout"], "pass")
        timing = next(r for r in editor_ab.summarize(a, b) if r["metric"] == "blocks_over_budget_computing")
        self.assertEqual(timing["b"], 2)
        self.assertEqual(timing["verdict"], "FAIL")

    def test_midi_only_denied_realtime_policy_is_inconclusive(self):
        granted = midi_run(rate=48000, rt_audio={"requested": True, "applied": True, "kr": 0})
        denied = midi_run(rate=48000, rt_audio={"requested": True, "applied": False, "kr": 4})
        a = [granted] * 3
        self.assertEqual(editor_ab.verdict_of(editor_ab.summarize(a, a), editor_ab.gates(a, a)), 0)
        b = [granted, denied, granted]
        self.assertEqual(editor_ab.verdict_of(editor_ab.summarize(a, b), editor_ab.gates(a, b)), 3)

    def test_midi_timing_requires_comparable_scheduling(self):
        granted = midi_run(rate=48000, rt_audio={"requested": True, "applied": True, "kr": 0})
        denied = midi_run(rate=48000, rt_audio={"requested": True, "applied": False, "kr": 4})
        default = midi_run(rate=48000)
        missing = copy.deepcopy(default)
        del missing["rt_audio"]
        invalid = midi_run(rate=48000, rt_audio={"requested": False, "applied": True, "kr": 0})
        for reference, candidate, mismatch in ((granted, default, "mixed"), (granted, denied, "denied"),
                                               (denied, denied, "denied"), (missing, missing, "unverified"),
                                               (default, missing, "unverified"), (default, invalid, "invalid"),
                                               (default, default, None), (granted, granted, None)):
            for overruns in (0, 2):
                with self.subTest(policy=mismatch, reference=reference.get("rt_audio"), overruns=overruns):
                    a = [reference] * 3
                    b = [with_step(candidate, "knob", blocks_over_budget=overruns,
                                   blocks_over_budget_waiting=0)] * 3
                    rows, gates = editor_ab.summarize(a, b), editor_ab.gates(a, b)
                    metric = next(row for row in rows if row["metric"] == "blocks_over_budget_computing")
                    timing = next(row for row in gates if row["gate"] == "midi-processing-timing")
                    self.assertEqual(gate(a, b, "midi-output"), "pass")
                    expected = "INCONCLUSIVE" if mismatch else "FAIL" if overruns else "pass"
                    self.assertEqual(metric["b"], overruns)
                    self.assertEqual(timing["verdict"], expected)
                    self.assertEqual(metric["verdict"], expected)
                    self.assertEqual(editor_ab.verdict_of(rows, gates), 3 if mismatch else int(bool(overruns)))
        slow = with_step(default, "knob", block_cpu_ms_p99=2.0)
        rows = {row["metric"]: row for row in editor_ab.summarize([granted], [slow])}
        self.assertEqual(rows["block_cpu_ms_p99_editor_in_use"]["verdict"], "INCONCLUSIVE")
        dropped = midi_run([], rate=48000)
        self.assertEqual(editor_ab.verdict_of(editor_ab.summarize([granted], [dropped]),
                                             editor_ab.gates([granted], [dropped])), 1)

    def test_midi_overrun_receipt_includes_startup_and_checks_coverage(self):
        legacy = midi_run(rate=48000)
        for s in legacy["steps"]:
            s["blocks_over_budget_waiting"] = 0
        whole_run = dict(legacy, blocks_over_budget=0, blocks_over_budget_waiting=0)
        waited = dict(whole_run, blocks_over_budget=1, blocks_over_budget_waiting=1)
        computed = dict(whole_run, blocks_over_budget=1)
        invalid = dict(whole_run, blocks_over_budget_waiting=2)
        incomplete = dict(legacy, blocks_over_budget=1)
        for reference, candidate, expected in (
            (whole_run, waited, "pass"),
            (whole_run, computed, "FAIL"),
            (whole_run, invalid, "INCONCLUSIVE"),
            (whole_run, incomplete, "INCONCLUSIVE"),
            (whole_run, legacy, "INCONCLUSIVE"),
            (legacy, whole_run, "INCONCLUSIVE"),
            (legacy, legacy, "pass"),
        ):
            with self.subTest(reference=reference, candidate=candidate):
                rows = editor_ab.summarize([reference], [candidate])
                metric = next(row for row in rows if row["metric"] == "blocks_over_budget_computing")
                self.assertEqual(metric["verdict"], expected)
                self.assertEqual(gate([reference], [candidate], "midi-processing-timing"), expected)
        self.assertEqual(editor_ab.computing_overruns(computed), 1)

    def test_midi_run_wide_counts_cover_step_sums(self):
        reference = midi_run(rate=48000, blocks_over_budget=3, blocks_over_budget_waiting=2)
        for s in reference["steps"]:
            s["blocks_over_budget_waiting"] = 0
        reference = with_step(reference, "audio_editor_closed", blocks_over_budget=1, blocks_over_budget_waiting=1)
        reference = with_step(reference, "knob", blocks_over_budget=2, blocks_over_budget_waiting=1)
        for total, waiting, expected in ((3, 2, "pass"), (5, 3, "FAIL"), (0, 0, "INCONCLUSIVE"),
                                         (2, 2, "INCONCLUSIVE"), (4, 1, "INCONCLUSIVE"),
                                         (4, 4, "INCONCLUSIVE"), (3.0, 2, "INCONCLUSIVE"),
                                         (3, True, "INCONCLUSIVE")):
            with self.subTest(total=total, waiting=waiting):
                candidate = dict(reference, blocks_over_budget=total, blocks_over_budget_waiting=waiting)
                a, b = [reference], [candidate]
                metric = next(r for r in editor_ab.summarize(a, b) if r["metric"] == "blocks_over_budget_computing")
                self.assertEqual(metric["verdict"], expected)
                self.assertEqual(gate(a, b, "midi-processing-timing"), expected)
                if expected == "INCONCLUSIVE":
                    self.assertIsNone(metric["b"])
        inconsistent = with_step(reference, "knob", blocks_over_budget=0)
        incomplete = copy.deepcopy(reference)
        del incomplete["steps"][0]["blocks_over_budget_waiting"]
        for problem, candidate in (("waiting exceeds total", inconsistent), ("missing waiting", incomplete)):
            with self.subTest(problem=problem):
                self.assertIsNone(editor_ab.computing_overruns(candidate))
                self.assertEqual(gate([reference], [candidate], "midi-processing-timing"), "INCONCLUSIVE")

    def test_overrun_counts_cannot_exceed_measured_blocks(self):
        legacy = midi_run(rate=48000)
        for step in legacy["steps"]:
            step["blocks_over_budget_waiting"] = 0
        legacy = with_step(legacy, "knob", block_count=32, audio_blocks=32)
        valid = with_step(legacy, "knob", blocks_over_budget=32)
        excessive = with_step(legacy, "knob", blocks_over_budget=33)
        for fields in ({}, {"blocks_over_budget": 33, "blocks_over_budget_waiting": 0}):
            with self.subTest(fields=fields):
                bad = dict(excessive, **fields)
                self.assertEqual(gate([bad], [bad], "midi-processing-timing"), "INCONCLUSIVE")
        disagree = with_step(valid, "knob", block_count=33, audio_blocks=32)
        bad_type = with_step(valid, "knob", block_count="32")
        full = dict(valid, blocks_over_budget=33, blocks_over_budget_waiting=0, block_count=33)
        invalid_full = dict(full, block_count=32)
        for candidate in (disagree, bad_type, invalid_full):
            self.assertIsNone(editor_ab.computing_overruns(candidate))
        self.assertEqual(editor_ab.computing_overruns(valid), 32)
        self.assertEqual(editor_ab.computing_overruns(full), 33)

    def test_run_wide_overruns_fit_the_unnamed_blocks(self):
        valid = midi_run(rate=48000, block_count=33,
                         blocks_over_budget=1, blocks_over_budget_waiting=0)
        for measured in valid["steps"]:
            measured["blocks_over_budget_waiting"] = 0
        valid = with_step(valid, "knob", block_count=32)
        excess = dict(valid, blocks_over_budget=2)
        named_exceeds_run = dict(valid, block_count=31, blocks_over_budget=0)
        self.assertEqual(editor_ab.computing_overruns(valid), 1)
        for candidate in (excess, named_exceeds_run):
            self.assertIsNone(editor_ab.computing_overruns(candidate))
            self.assertEqual(gate([candidate], [candidate], "midi-processing-timing"), "INCONCLUSIVE")

    def test_report_handles_malformed_audio_sample_count(self):
        reference = with_step(midi_run(rate=48000), "knob", block_count=32)
        malformed = with_step(reference, "knob", block_count="32", block_cpu_ms_p99=2.0)
        rows = {row["metric"]: row for row in editor_ab.summarize([reference], [malformed])}
        cpu_row = rows["block_cpu_ms_p99_editor_in_use"]
        self.assertEqual(cpu_row["a"], cpu_row["b"])
        self.assertEqual(gate([reference], [malformed], "midi-processing-timing"), "INCONCLUSIVE")

    def test_malformed_legacy_step_counts_are_inconclusive(self):
        reference = with_step(midi_run(rate=48000), "audio_editor_closed", blocks_over_budget=3)
        self.assertEqual(gate([reference], [reference], "midi-processing-timing"), "pass")
        for total, waiting in ((0, 2), ("2", 0), (2, "0"), (True, 0), (2, False),
                               (2.0, 0), (2, 0.0), (-1, 0), (2, -1), (None, 0)):
            with self.subTest(total=total, waiting=waiting):
                candidate = with_step(reference, "knob", blocks_over_budget=total, blocks_over_budget_waiting=waiting)
                a, b = [reference], [candidate]
                metric = next(r for r in editor_ab.summarize(a, b) if r["metric"] == "blocks_over_budget_computing")
                self.assertEqual(metric["verdict"], "INCONCLUSIVE")
                self.assertIsNone(metric["b"])
                self.assertEqual(gate(a, b, "midi-processing-timing"), "INCONCLUSIVE")

    def test_processing_timing_requires_equivalent_block_deadlines(self):
        reference = midi_run(rate=48000)
        slow = with_step(reference, "knob", blocks_over_budget=2, block_cpu_ms_p99=2.0)
        for block, rate, expected in ((64, 48000, "FAIL"), (128, 96000.0, "FAIL"),
                                       (64, 96000, "INCONCLUSIVE"), (128, 48000, "INCONCLUSIVE"),
                                       (64, None, "INCONCLUSIVE"), (64, float("inf"), "INCONCLUSIVE"),
                                       (64, "48000", "INCONCLUSIVE"), (64, 0, "INCONCLUSIVE"),
                                       (True, 750, "INCONCLUSIVE")):
            with self.subTest(block=block, rate=rate):
                a, b = [reference], [dict(slow, block=block, rate=rate)]
                rows = {r["metric"]: r for r in editor_ab.summarize(a, b)}
                self.assertEqual(rows["blocks_over_budget_computing"]["verdict"], expected)
                self.assertEqual(rows["block_cpu_ms_p99_editor_in_use"]["verdict"], expected)
                self.assertEqual(gate(a, b, "midi-processing-timing"), expected)
        self.assertEqual(gate([reference, dict(reference, rate=96000)], [reference],
                              "midi-processing-timing"), "INCONCLUSIVE")
        a = [run(rate=48000, block=64)]
        b = [with_step(run(rate=96000, block=64), "knob", blocks_over_budget=2)]
        self.assertEqual(gate(a, b, "audio-unchanged"), "INCONCLUSIVE")
        self.assertEqual(gate(a, [dict(b[0], block=128)], "audio-unchanged"), "FAIL")

    def test_midi_only_worst_run_computing_overrun_fails(self):
        good = midi_run(rate=48000)
        a = [good] * 3
        waited = with_step(good, "knob", blocks_over_budget=1, blocks_over_budget_waiting=1)
        computed = with_step(good, "knob", blocks_over_budget=1, blocks_over_budget_waiting=0)
        for outlier, expected in ((waited, 0), (computed, 1)):
            with self.subTest(expected=expected):
                b = [good, outlier, good]
                self.assertEqual(editor_ab.verdict_of(editor_ab.summarize(a, b), editor_ab.gates(a, b)), expected)

    def test_clap_note_on_requires_a_channel_and_key(self):
        valid = midi_run([[96, 0, "note-on", -1, 0, 60, 0.5],
                          [500, 0, "note-off", -1, -1, -1, 0.0]])
        self.assertEqual(gate([valid], [valid], "midi-output"), "pass")
        for channel, key in ((-1, 60), (0, -1)):
            with self.subTest(channel=channel, key=key):
                bad = midi_run([[96, 0, "note-on", -1, channel, key, 0.5]])
                self.assertEqual(gate([bad], [bad], "midi-output"), "INCONCLUSIVE")

    def test_ports_are_compared_in_exact_and_range_paths(self):
        layout = dict(MIDI_LAYOUT, note_out=2)
        ref = [[10, 0, "midi", 0x90, 60, 100], [500, 0, "midi", 0x80, 60, 0]]
        moved = [[e[0], 1, *e[2:]] for e in ref]
        a = [midi_run(ref, layout=layout) for _ in range(3)]
        b = [midi_run(moved, layout=layout) for _ in range(3)]
        self.assertEqual(gate(a, a, "midi-output"), "pass")
        self.assertEqual(gate(a, b, "midi-output"), "FAIL")
        a.append(midi_run(ref[:1], layout=layout))
        self.assertEqual(gate(a, a[:3], "midi-output"), "pass")
        self.assertEqual(gate(a, b, "midi-output"), "FAIL")

    def test_non_short_payloads_are_compared_in_full(self):
        for event in ([5, 0, "sysex", 0xf0, 1, 2, 3, 0xf7],
                      [5, 0, "midi2", 0x40903c00, 0xc9920000, 0, 0],
                      [5, 0, "note-on", 7, 0, 60, 0.123456789]):
            with self.subTest(event=event):
                a = [midi_run([event]) for _ in range(3)]
                changed = event[:-1] + [event[-1] + (0.000001 if event[2] == "note-on" else 1)]
                b = [midi_run([changed]) for _ in range(3)]
                self.assertEqual(gate(a, a, "midi-output"), "pass")
                self.assertEqual(gate(a, b, "midi-output"), "FAIL")
                self.assertEqual(gate(a, [midi_run([])] * 3, "midi-output"), "FAIL")

    def test_startup_and_transition_events_cannot_disappear(self):
        a = midi_run()
        for s in a["steps"]:
            s.update(midi_out=[], midi_begin_frame=1024, midi_end_frame=2048)
        b = copy.deepcopy(a)
        b["midi_out"] = []
        self.assertEqual(gate([a] * 3, [a] * 3, "midi-output"), "pass")
        self.assertEqual(gate([a] * 3, [b] * 3, "midi-output"), "FAIL")

    def test_step_boundary_shift_keeps_absolute_timing(self):
        a, b = midi_run(), midi_run()
        for s in b["steps"]:
            s.update(midi_out=[], midi_begin_frame=0, midi_end_frame=0)
        b["steps"][0].update(midi_out=b["midi_out"][:1], midi_begin_frame=0, midi_end_frame=64)
        b["steps"][3].update(midi_out=b["midi_out"][1:], midi_begin_frame=64, midi_end_frame=2048)
        self.assertEqual(gate([a] * 3, [b] * 3, "midi-output"), "pass")

    def test_missing_failed_and_unsupported_observations_are_inconclusive(self):
        a = midi_run()
        for key in ("midi_out", "midi_complete", "midi_frames", "midi_input_dialects", "midi_param_changes"):
            b = copy.deepcopy(a)
            del b[key]
            self.assertEqual(gate([a] * 3, [b] * 3, "midi-output"), "INCONCLUSIVE")
            self.assertEqual(gate([b] * 3, [b] * 3, "midi-output"), "INCONCLUSIVE")
        for change in ({"midi_complete": False}, {"render_errors": 1}, {"midi_frames": 0}):
            b = copy.deepcopy(a)
            b.update(change)
            self.assertEqual(gate([a] * 3, [b] * 3, "midi-output"), "INCONCLUSIVE")
        b = copy.deepcopy(a)
        del b["steps"][0]["midi_out"]
        self.assertEqual(gate([a] * 3, [b] * 3, "midi-output"), "INCONCLUSIVE")

    def test_shortened_candidate_does_not_hide_missing_tail(self):
        early = [[10, 0x90, 60, 100]]
        a = midi_run(early + [[2000, 0x80, 60, 0]])
        b = midi_run(early, frames=1984)
        self.assertEqual(gate([a], [a], "midi-output"), "pass")
        self.assertEqual(gate([a], [b], "midi-output"), "INCONCLUSIVE")
        self.assertEqual(gate([a, b], [a], "midi-output"), "INCONCLUSIVE")
        self.assertEqual(gate([midi_run(early)], [b], "midi-output"), "pass")
        self.assertEqual(gate([midi_run(early)], [midi_run(early, frames=1024)], "midi-output"), "INCONCLUSIVE")
        first, second = [[frame, 0xb0, 7, 90] for frame in (100, 500)]
        a = midi_run([first, second, [2000, 0x80, 60, 0]])
        self.assertEqual(gate([a], [midi_run([first, second], frames=1984)], "midi-output"), "INCONCLUSIVE")
        self.assertEqual(gate([a, a], [midi_run([first, first], frames=1984)], "midi-output"), "FAIL")

    def test_echoes_with_different_capture_lengths_share_the_same_stimulus(self):
        on, off = [0, "note-on", -1, 0, 60, 100.0 / 127.0], [0, "note-off", -1, 0, 60, 0.0]
        prefix = [[5, *on], [50 * 64 + 5, *off]]
        short = midi_run(prefix, frames=100 * 64)
        long = midi_run(prefix + [[100 * 64 + 5, *on]], frames=101 * 64)
        extra = midi_run([prefix[0], [7, *on], prefix[1]], frames=100 * 64)
        long_extra = midi_run(long["midi_out"] + [[100 * 64 + 7, *on]], frames=101 * 64)
        for reference, candidate in ((short, short), (short, long), (long, short), (long, long)):
            with self.subTest(reference=reference["midi_frames"], candidate=candidate["midi_frames"]):
                self.assertEqual(gate([reference], [candidate], "midi-output"), "pass")
        self.assertEqual(gate([short], [extra], "midi-output"), "FAIL")
        self.assertEqual(gate([long], [short, long_extra], "midi-output"), "FAIL")
        # A generator with no note input has no unshared host stimulus to explain the extra note.
        for receipt in (short, long):
            receipt["bus_layout"]["note_in"] = 0
            receipt["midi_input_dialects"] = []
        self.assertEqual(gate([short], [long], "midi-output"), "FAIL")

    def test_short_reference_cannot_hide_duplicate_under_equal_stimulus(self):
        note_on = [0, "note-on", -1, 0, 60, 100.0 / 127.0]
        note_off = [0, "note-off", -1, 0, 60, 0.0]
        prefix = [[5, *note_on], [3205, *note_off]]
        short = midi_run(prefix, frames=6400)
        long = midi_run(prefix + [[6405, *note_on]], frames=6464)
        duplicate = midi_run(long["midi_out"] + [[6407, *note_on]], frames=6464)
        for a in ([short, long], [long, short]):
            for b in ([short, long], [long, short]):
                self.assertEqual(gate(a, b, "midi-output"), "pass")
            for b in ([short, duplicate], [duplicate, short]):
                self.assertEqual(gate(a, b, "midi-output"), "FAIL")

    def test_short_reference_does_not_discard_a_longer_shared_observation(self):
        early, late = [[frame, 0xb0, controller, 90] for frame, controller in ((100, 1), (4000, 7))]
        short = midi_run([early], frames=3264, rate=48000)
        long = midi_run([early, late], frames=6464, rate=48000)
        matching = midi_run([early, late], frames=6336, rate=48000)
        dropped = midi_run([early], frames=6336, rate=48000)
        moved = midi_run([early, [5000, *late[1:]]], frames=6336, rate=48000)
        for r in (short, long, matching, dropped, moved):
            for s in r["steps"]:
                s["blocks_over_budget_waiting"] = 0
        for a in ([long], [short, long], [long, short]):
            for b, expected in ((matching, "pass"), (dropped, "FAIL"), (moved, "FAIL")):
                with self.subTest(refs=[r["midi_frames"] for r in a], candidate=b["midi_out"]):
                    self.assertEqual(gate(a, [b], "midi-output"), expected)
                    self.assertEqual(editor_ab.verdict_of(editor_ab.summarize(a * 3, [b] * 3),
                                                         editor_ab.gates(a * 3, [b] * 3)), int(expected == "FAIL"))
            for b in ([matching, dropped], [dropped, matching]):
                self.assertEqual(gate(a, b, "midi-output"), "FAIL")

    def test_short_reference_constrains_only_its_observed_prefix(self):
        x, y = [[100, 0xb0, controller, 90] for controller in (1, 2)]
        late = [4000, 0xb0, 1, 90]
        short = midi_run([y, x], frames=3264)
        long = midi_run([x, y, late], frames=6464)
        for a in ([short, long], [long, short]):
            matching = midi_run([y, x, late], frames=6336)
            unrelated_drop = midi_run([y, x], frames=6336)
            misplaced_copy = midi_run([y, x, x], frames=6336)
            for b, expected in ((matching, "pass"), (unrelated_drop, "FAIL"), (misplaced_copy, "FAIL")):
                with self.subTest(first=a[0]["midi_frames"], candidate=b["midi_out"]):
                    self.assertEqual(gate(a, [b], "midi-output"), expected)

        shorter_extra = midi_run([x, x, y], frames=3264)
        both_extras = midi_run([x, x, y, late], frames=6336)
        for a in ([shorter_extra, long], [long, shorter_extra]):
            self.assertEqual(gate(a, [long], "midi-output"), "pass")
            self.assertEqual(gate(a, [both_extras], "midi-output"), "INCONCLUSIVE")

    def test_short_reference_cannot_hide_a_drop_in_a_dense_later_observation(self):
        repeated = [[frame, 0xb0, 1, 90] for frame in range(3200, 4000, 64)]
        late = [4000, 0xb0, 7, 90]
        short = midi_run(repeated[:1], frames=3264)
        long = midi_run([*repeated, late], frames=6464)
        matching = midi_run([*repeated, late], frames=6336)
        dropped = midi_run(repeated, frames=6336)
        self.assertEqual(gate([long], [matching], "midi-output"), "pass")
        for a in ([short, long], [long, short]):
            self.assertEqual(gate(a, [matching], "midi-output"), "INCONCLUSIVE")
            self.assertEqual(gate(a, [dropped], "midi-output"), "FAIL")

    def test_cutoff_event_cannot_hide_an_earlier_order_failure(self):
        near, shifted = [[frame, 0xb0, 7, 90] for frame in (3199, 3201)]
        for frame in (100, 3120):
            x, y = [[frame, 0xb0, controller, 90] for controller in (1, 2)]
            for long_edge, expected in ((near, "pass"), (shifted, "INCONCLUSIVE")):
                short = (3200, near)
                long = (3264, long_edge)
                for (a_frames, a_edge), (b_frames, b_edge) in ((short, long), (long, short)):
                    with self.subTest(a_frames=a_frames, long_edge=long_edge, frame=frame):
                        a = [midi_run([x, y, a_edge], frames=a_frames)]
                        matching = midi_run([x, y, b_edge], frames=b_frames)
                        self.assertEqual(gate(a, [matching], "midi-output"), expected)
                        row = gate_row(a, [midi_run([y, x, b_edge], frames=b_frames)], "midi-output")
                        self.assertEqual(row["verdict"], "FAIL")
                        self.assertIn("changes repeatable event order", row["evidence"])

    def test_cutoff_preserves_complete_variable_counts_and_duplicate_order(self):
        x, y = [[3120, 0xb0, controller, 90] for controller in (1, 2)]
        z = [3199, 0xb0, 7, 90]
        for streams, bad in (([[x, y, z], [x, x, y, z]], [y, x, x, z]),
                             ([[x, z], [y, z]], [z])):
            for a_frames in (3200, 3264):
                refs = [midi_run(events, frames=a_frames) for events in streams]
                for a in (refs, refs[::-1]):
                    for b_frames in (3200, 3264):
                        with self.subTest(streams=streams, first=a[0]["midi_out"],
                                          a_frames=a_frames, b_frames=b_frames):
                            for events in streams:
                                self.assertEqual(gate(a, [midi_run(events, frames=b_frames)], "midi-output"),
                                                 "pass")
                                jitter = [[e[0] + (1 if e[0] == 3120 else 0), *e[1:]] for e in events]
                                self.assertEqual(gate(a, [midi_run(jitter, frames=b_frames)], "midi-output"),
                                                 "pass")
                            self.assertEqual(gate(a, [midi_run(bad, frames=b_frames)], "midi-output"), "FAIL")

    def test_cutoff_preserves_dense_order_and_variable_simultaneous_orders(self):
        z = [3199, 0xb0, 7, 90]
        events = [[3120, 0, "note-on", note_id, 0, 60, 0.5] for note_id in range(4096)]
        a = [midi_run([*events, z], frames=3200)]
        shifted = [[3121, *event[1:]] for event in events]
        self.assertEqual(gate(a, [midi_run(shifted, frames=3264)], "midi-output"), "INCONCLUSIVE")
        shifted[-2:] = reversed(shifted[-2:])
        self.assertEqual(gate(a, [midi_run(shifted, frames=3264)], "midi-output"), "FAIL")

        x, y = events[:2]
        refs = [midi_run([x, y, z], frames=3200), midi_run([y, x, z], frames=3200)]
        for a in (refs, refs[::-1]):
            for order in ([x, y], [y, x]):
                for jitter in (0, 1):
                    with self.subTest(first=a[0]["midi_out"], order=order, jitter=jitter):
                        candidate = [[event[0] + jitter, *event[1:]] for event in order]
                        self.assertEqual(gate(a, [midi_run([*candidate, z], frames=3264)], "midi-output"),
                                         "pass")

    def test_cutoff_keeps_boundary_matches_without_donating_extra_capacity(self):
        z = [3199, 0xb0, 7, 90]
        for a_frame, b_frame in ((3135, 3199), (3137, 3135)):
            x = [a_frame, 0xb0, 1, 90]
            shifted = [b_frame, *x[1:]]
            a = [midi_run([x, z], frames=3200)]
            with self.subTest(a_frame=a_frame, b_frame=b_frame):
                self.assertEqual(gate(a, [midi_run([shifted], frames=3264)], "midi-output"), "INCONCLUSIVE")
        a = [midi_run([[3137, 0xb0, 1, 90], z], frames=3200)]
        duplicate = [3135, 0xb0, 1, 90]
        for events in ([duplicate, duplicate], [duplicate, duplicate, z]):
            with self.subTest(events=events):
                self.assertEqual(gate(a, [midi_run(events, frames=3264)], "midi-output"), "FAIL")

        early, edge = [100, 0xb0, 1, 90], [3137, 0xb0, 1, 90]
        refs = [midi_run([early, edge, z], frames=3200),
                midi_run([early, early, early, edge, z], frames=3200)]
        for a in (refs, refs[::-1]):
            self.assertEqual(gate(a, [midi_run([early, duplicate], frames=3264)], "midi-output"),
                             "INCONCLUSIVE")
            self.assertEqual(gate(a, [midi_run([early, duplicate, duplicate, duplicate], frames=3264)],
                                  "midi-output"), "FAIL")

    def test_cutoff_preserves_the_uncropped_repeatable_anchor(self):
        def x(frame):
            return [frame, 0xb0, 1, 90]

        y = [3230, 0xb0, 2, 90]
        short = midi_run([x(3056), x(3199)], frames=3200)
        long = midi_run([x(3120), y], frames=3264)
        for refs in ([short, long], [long, short]):
            for jitter in (-64, -1, 0, 1, 64):
                candidate = midi_run([x(3120 + jitter), y], frames=3264)
                with self.subTest(jitter=jitter, first=refs[0]["midi_frames"]):
                    self.assertEqual(gate([long], [candidate], "midi-output"), "pass")
                    self.assertNotEqual(gate(refs, [candidate], "midi-output"), "FAIL")
            for observation in (short, long):
                self.assertNotEqual(gate(refs, [observation], "midi-output"), "FAIL")
            self.assertEqual(gate(refs, [midi_run([x(3055), y], frames=3264)], "midi-output"), "FAIL")

    def test_cutoff_preserves_anchor_when_a_reference_loses_a_late_duplicate(self):
        def x(frame):
            return [frame, 0xb0, 1, 90]

        short = midi_run([x(3056), x(3199)], frames=3200)
        long = midi_run([x(3120), x(3201)], frames=3264)
        for refs in ([short, long], [long, short]):
            for frame, expected in ((2992, "INCONCLUSIVE"), (2991, "FAIL")):
                candidate = midi_run([x(frame), x(3199)], frames=3264)
                with self.subTest(frame=frame, first=refs[0]["midi_frames"]):
                    self.assertEqual(gate(refs, [candidate], "midi-output"), expected)

    def test_cutoff_uncertain_occurrences_have_separate_timing_capacity(self):
        def x(frame):
            return [frame, 0xb0, 1, 90]

        refs = [midi_run([x(3136), x(3199)], frames=3200)]
        for second, expected in ((3134, "FAIL"), (3135, "pass")):
            candidate = midi_run([x(3134), x(second)], frames=3264)
            with self.subTest(second=second):
                self.assertEqual(gate(refs, [candidate], "midi-output"), expected)
        # Neither repeating a receipt nor adding one with less capacity creates another copy.
        fewer = midi_run([x(3136)], frames=3200)
        for a in (refs * 2, refs + [fewer], [fewer] + refs):
            self.assertEqual(gate(a, [midi_run([x(3134), x(3134)], frames=3264)], "midi-output"), "FAIL")
            self.assertNotEqual(gate(a, [midi_run([x(3134), x(3135)], frames=3264)], "midi-output"), "FAIL")

    def test_cropped_occurrence_windows_agree_with_exhaustive_matching(self):
        def streams(frames):
            return [[(f, 0, "midi", 0xb0, 1, 90) for f in sequence] for n in range(4)
                    for sequence in itertools.combinations_with_replacement(frames, n)]

        def feasible(reference, candidate):
            if not candidate:
                return True
            return any(abs(candidate[0][0] - event[0]) <= 64
                       and feasible(reference[:i] + reference[i + 1:], candidate[1:])
                       for i, event in enumerate(reference))

        for start, end, ref_frames, got_frames in (
                (None, 3200, (3136, 3167, 3199), (3071, 3072, 3102, 3103, 3134, 3135)),
                (3200, 4000, (3200, 3232, 3263), (3264, 3265, 3296, 3297, 3327, 3328))):
            for reference in streams(ref_frames):
                for candidate in streams(got_frames):
                    with self.subTest(start=start, reference=reference, candidate=candidate):
                        problem = editor_ab.midi_observed_problem([reference], candidate, start, end, 64)
                        self.assertEqual(not problem, feasible(reference, candidate))

    def test_cropping_preserves_each_complete_reference_observation(self):
        streams = [[(f, 0, "midi", 0xb0, 1, 90) for f in sequence] for n in range(4)
                   for sequence in itertools.combinations_with_replacement((3056, 3120, 3135, 3136, 3199), n)]
        for references in itertools.combinations_with_replacement(streams, 2):
            for candidate in references:
                with self.subTest(references=references, candidate=candidate):
                    self.assertEqual(editor_ab.midi_observed_problem(references, candidate, None, 3200, 64), "")

    def test_uncertain_occurrence_backtracking_restores_each_reference(self):
        def x(frame):
            return (frame, 0, "midi", 0xb0, 1, 90)

        def y(frame):
            return (frame, 0, "midi", 0xb0, 2, 90)

        references = [[x(3136), y(3199)], [y(3136), x(3199)]]
        for refs in (references, references[::-1]):
            windows = editor_ab.MidiUncertainOccurrences(refs, 64)
            self.assertTrue(windows.take(x(3134)))
            self.assertFalse(windows.take(y(3134)))
            windows.release()
            self.assertTrue(windows.take(y(3134)))
            self.assertTrue(windows.take(None))
            windows.release()
            self.assertTrue(windows.take(x(3135)))
            self.assertFalse(windows.take(x(3135)))
            windows.release()
            windows.release()
            self.assertTrue(windows.take(x(3134)))
            self.assertTrue(windows.take(y(3135)))

    def test_short_reference_cannot_hide_later_order_in_a_timing_chain(self):
        p = [3190, 0xb0, 7, 90]
        x, y = [[3290, 0xb0, controller, 90] for controller in (1, 2)]
        short = midi_run([p], frames=3200)
        long = midi_run([p, x, y], frames=3456)
        for a in ([long], [short, long], [long, short]):
            for jitter in (0, 1, 64):
                for events, bad in (([x, y], False), ([y, x], True)):
                    shifted = [[event[0] + jitter, *event[1:]] for event in events]
                    with self.subTest(first=a[0]["midi_frames"], jitter=jitter, bad=bad):
                        verdict = gate(a, [midi_run([p, *shifted], frames=3456)], "midi-output")
                        if bad:
                            self.assertEqual(verdict, "FAIL")
                        else:
                            self.assertIn(verdict, ("pass", "INCONCLUSIVE"))
        reversed_long = midi_run([p, y, x], frames=3456)
        for a in ([short, long, reversed_long], [reversed_long, long, short]):
            self.assertNotEqual(gate(a, [reversed_long], "midi-output"), "FAIL")

    def test_event_shift_across_unshared_stimulus_is_inconclusive(self):
        prefix = [[100, 0xb0, 1, 90]]
        short = midi_run(prefix + [[3199, 0xb0, 7, 90]], frames=3200)
        same = midi_run(short["midi_out"], frames=3264)
        shifted = midi_run(prefix + [[3201, 0xb0, 7, 90]], frames=3264)
        self.assertEqual(gate([short], [same], "midi-output"), "pass")
        self.assertEqual(gate([same], [short], "midi-output"), "pass")
        self.assertEqual(gate([short], [shifted], "midi-output"), "INCONCLUSIVE")
        self.assertEqual(gate([shifted], [short], "midi-output"), "INCONCLUSIVE")

        dropped = midi_run(shifted["midi_out"][1:], frames=3264)
        extra = midi_run(prefix + [[102, 0xb0, 1, 90], shifted["midi_out"][-1]], frames=3264)
        self.assertEqual(gate([short], [dropped], "midi-output"), "FAIL")
        self.assertEqual(gate([short], [extra], "midi-output"), "FAIL")
        self.assertEqual(gate([shifted], [midi_run(short["midi_out"][1:], frames=3200)], "midi-output"), "FAIL")

        for frame, expected in ((3135, "FAIL"), (3136, "INCONCLUSIVE")):
            with self.subTest(frame=frame):
                short = midi_run([[frame, 0xb0, 7, 90]], frames=3200)
                self.assertEqual(gate([short], [midi_run([], frames=3264)], "midi-output"), expected)

    def test_shortened_candidate_drop_within_observed_timing_window_fails(self):
        early = [100, 0xb0, 1, 90]
        tail = [2000, 0x80, 60, 0]
        a = [midi_run([early, tail])]
        self.assertEqual(gate(a, [midi_run([early], frames=1984)], "midi-output"), "INCONCLUSIVE")
        row = gate_row(a, [midi_run([], frames=1984)], "midi-output")
        self.assertEqual(row["verdict"], "FAIL")
        self.assertIn("misses a repeatable event", row["evidence"])

    def test_shorter_run_cannot_hide_an_extra_event_in_a_longer_candidate(self):
        early = [[10, 0x90, 60, 100]]
        a = [midi_run(early)]
        short = midi_run(early, frames=1984)
        long = midi_run(early)
        self.assertEqual(gate(a, [short, long], "midi-output"), "pass")
        extra = midi_run(early + [[2000, 0xb0, 7, 90]])
        self.assertEqual(gate(a, [short, extra], "midi-output"), "FAIL")
        tail = midi_run(early + [[2000, 0x80, 60, 0]])
        extra = midi_run(tail["midi_out"] + [[2010, 0xb0, 7, 90]])
        self.assertEqual(gate([tail], [short, tail], "midi-output"), "INCONCLUSIVE")
        self.assertEqual(gate([tail], [short, extra], "midi-output"), "FAIL")

    def test_timing_tolerance_applies_beyond_the_reference_extent(self):
        early = [[10, 0x90, 60, 100]]
        a = [midi_run(early + [[1983, 0x80, 60, 0]], frames=1984)]
        for frame, expected in ((1984, "pass"), (2047, "pass"), (2048, "FAIL")):
            with self.subTest(frame=frame):
                b = [midi_run(early + [[frame, 0x80, 60, 0]], frames=2112)]
                self.assertEqual(gate(a, b, "midi-output"), expected)

    def test_shortened_candidate_can_still_show_unmatched_material(self):
        note = [10, 0x90, 60, 100]
        a = [midi_run([note, [2000, 0x80, 60, 0]])]
        short = midi_run([note], frames=1984)
        moved = midi_run([[500, *note[1:]]], frames=1984)
        self.assertEqual(gate(a, [short], "midi-output"), "INCONCLUSIVE")
        self.assertEqual(gate(a, [moved], "midi-output"), "FAIL")

    def test_hybrid_audio_plugin_does_not_get_a_midi_gate(self):
        r = midi_run(layout=dict(MIDI_LAYOUT, audio_out=2, audio_outputs=[2]))
        self.assertNotIn("midi-output", {g["gate"] for g in editor_ab.gates([r] * 3, [r] * 3)})
        self.assertNotIn("midi-output", {g["gate"] for g in editor_ab.gates([midi_run()] * 3, [r] * 3)})

    def test_auxiliary_bus_change_fails(self):
        a = run(bus_layout=dict(MIDI_LAYOUT, audio_in=2, audio_out=2, audio_inputs=[2, 1], audio_outputs=[2]))
        self.assertEqual(gate([a] * 3, [a] * 3, "bus-layout"), "pass")
        for channels in ([2, 2], [2]):
            b = copy.deepcopy(a)
            b["bus_layout"]["audio_inputs"] = channels
            self.assertEqual(gate([a] * 3, [b] * 3, "bus-layout"), "FAIL")

    def test_silent_audio_candidate_still_runs_audio_comparisons(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            a = [audio_run(tmp, f"a{i}", 300.0) for i in range(3)]
            b = [audio_run(tmp, f"b{i}", 300.0) for i in range(3)]
            for r in a + b:
                r["bus_layout"] = dict(MIDI_LAYOUT, audio_in=2, audio_out=2,
                                       audio_inputs=[2], audio_outputs=[2])
            for r in b:
                write_wav(r["_wav"], [0.0] * 48000)
            rows = {g["gate"]: g["verdict"] for g in editor_ab.gates(a, b)}
            self.assertEqual(rows["audio-with-editor"], "FAIL")
            self.assertIn("audio-level-spectrum", rows)
            self.assertNotEqual(rows["audio-level-spectrum"], "n/a")

if __name__ == "__main__":
    unittest.main()
