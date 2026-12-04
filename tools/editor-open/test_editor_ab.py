#!/usr/bin/env python3
"""Gate logic of editor_ab.py on synthetic probe runs: each gate passes a well-behaved candidate
and fails the defect it exists to catch (its negative control)."""
from __future__ import annotations

import copy
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import editor_ab  # noqa: E402


def step(name, **kw):
    s = {"name": name, "frames": 0, "presents": 0, "event_ms_total": 0.0, "event_ms_max": 0.0, "cpu_ms": 0.0,
         "inval_full": 0, "cpu_draws": 0, "drawables_in_handler": 0, "presents_in_handler": 0,
         "presents_within_half_refresh": 0, "watch_frames": 0, "watch_changed": 0, "block_ms_p99": 0.1,
         "blocks_over_budget": 0, "resize_step_frames": [], "resize_step_main_ms": [], "note": ""}
    s.update(kw)
    return s


def run(animating=True, **over):
    """A well-behaved run: one knob drag, a live resize at one frame per step, two watch steps."""
    r = {"editor_open_ms": 50.0, "editor_first_frame_ms": 20.0, "editor_first_content_ms": 40.0, "load_ms": 4.0, "max_rss_bytes": 100 << 20,
         "latency_samples": 0, "output_rms_db_editor_closed": -15.05, "state_ok": True, "attach_frames": 1,
         "steps": [
             step("audio_editor_closed"),
             step("editor_open", frames=1, presents=1),
             step("watch_static", watch_frames=90 if animating else 0, watch_changed=88 if animating else 0,
                  presents=90 if animating else 0, note="watch: presented frames "),
             step("knob", frames=20, presents=20, event_ms_total=10.0, event_ms_max=1.0),
             step("live_resize", frames=10, presents=10, resize_step_frames=[1] * 10, resize_step_main_ms=[1.0] * 10),
             step("idle_end", cpu_ms=100.0),
             step("state"),
         ]}
    r.update(over)
    return r


def runs(n=5, **kw):
    return [run(**kw) for _ in range(n)]


def gate(a, b, name):
    return next(g for g in editor_ab.gates(a, b) if g["gate"] == name)["verdict"]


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

    def test_state_failure_fails(self):
        b = runs()
        b[2]["state_ok"] = False
        self.assertEqual(gate(runs(), b, "state"), "FAIL")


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


if __name__ == "__main__":
    unittest.main()
