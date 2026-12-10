"""trace_frame_cost.py: parsing, percentiles, grouping, budgets and the
refusals that keep an empty or truncated capture from reading as a pass."""

import importlib.util
import json
import os
from pathlib import Path
import stat
import sys
import tempfile
import unittest

MODULE_PATH = Path(__file__).with_name("trace_frame_cost.py")
SPEC = importlib.util.spec_from_file_location("trace_frame_cost", MODULE_PATH)
MODULE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
sys.modules[SPEC.name] = MODULE
SPEC.loader.exec_module(MODULE)
REPO = MODULE_PATH.parents[2]
FIXTURE = REPO / "test/fixtures/perfetto-gpu/render-only.pftrace"


def row(group, frame_ms, layout=0.0, repaints=0, layouts=0, area=0.0):
    stages = [layout] + [0.0] * (len(MODULE.STAGES) - 1)
    return "|".join([MODULE.MARKER, "frame", str(group), f"{frame_ms:.6f}"]
                    + [f"{v:.6f}" for v in stages] + [str(repaints), str(layouts), f"{area:.1f}"])


class FakeProcessor:
    """A trace_processor stand-in that prints canned rows."""

    def __init__(self, lines):
        self.dir = tempfile.TemporaryDirectory()
        self.path = Path(self.dir.name) / "tp"
        self.path.write_text("#!/bin/sh\ncat <<'X'\n\"col\"\n"
                             + "\n".join(f'"{l}"' for l in lines) + "\nX\n")
        self.path.chmod(self.path.stat().st_mode | stat.S_IEXEC)
        self.trace = Path(self.dir.name) / "t.pftrace"
        self.trace.write_bytes(b"x")

    def run(self, *extra):
        return MODULE.main(["--trace", str(self.trace), "--processor", str(self.path),
                            "--frame", "f", *extra])


class TraceFrameCostTests(unittest.TestCase):
    def test_query_escapes_names_and_counts_self_time(self):
        query = MODULE.build_query("o'frame", "scen")
        self.assertIn("name = 'o''frame'", query)
        self.assertIn("s.dur - COALESCE(cs.dur, 0)", query)
        self.assertIn("view_repaint_request", query)
        self.assertIn("p.ts + p.dur <= f.ts", query)

    def test_parse_rows_and_truncation_stats(self):
        frames, stats = MODULE.parse("\n".join([
            '"' + row(0, 1.5, layout=0.25, repaints=2, layouts=1) + '"',
            f'"{MODULE.MARKER}|stat|traced_buf_write_wrap_count|3"']))
        self.assertEqual(len(frames), 1)
        self.assertEqual(frames[0].stages["layout"], 0.25)
        self.assertEqual(frames[0].repaints, 2)
        self.assertEqual(stats, {"traced_buf_write_wrap_count": 3})

    def test_nearest_rank_percentile(self):
        values = [float(v) for v in range(1, 101)]
        self.assertEqual(MODULE.percentile(values, 50), 50.0)
        self.assertEqual(MODULE.percentile(values, 95), 95.0)
        self.assertEqual(MODULE.percentile([7.0], 95), 7.0)

    def test_green_budget_relative_to_baseline(self):
        lines = [row(0, 0.1)] * 20 + [row(1, 0.2, repaints=0)] * 20
        self.assertEqual(FakeProcessor(lines).run(
            "--group", "g", "--labels", "idle,knobs", "--baseline", "idle",
            "--max-p95-ms", "0.5", "--max-layout-frames", "0"), 0)

    def test_planted_layout_and_slow_frames_fail(self):
        # The negative control: a scenario that re-lays the tree and costs
        # 20 ms per frame must breach both budgets.
        lines = [row(0, 0.1)] * 20 + [row(1, 20.0, layout=5.0, layouts=1)] * 20
        self.assertEqual(FakeProcessor(lines).run(
            "--group", "g", "--labels", "idle,knobs", "--baseline", "idle",
            "--max-p95-ms", "0.5", "--max-layout-frames", "0"), 1)

    def test_damage_budget(self):
        # Knobs repainting their own 30 x 30 boxes pass a 1 % budget on a
        # 400 x 300 surface; the negative control -- the same frames asking
        # for the whole surface once each -- fails it.
        bounded = [row(0, 0.1)] * 20 + [row(1, 0.1, area=4 * 900.0)] * 20
        self.assertEqual(FakeProcessor(bounded).run(
            "--group", "g", "--labels", "idle,knobs", "--surface", "400x300",
            "--max-damage-frac", "0.05"), 0)
        whole = [row(0, 0.1)] * 20 + [row(1, 0.1, repaints=1, area=4 * 900.0)] * 20
        self.assertEqual(FakeProcessor(whole).run(
            "--group", "g", "--labels", "idle,knobs", "--surface", "400x300",
            "--max-damage-frac", "0.05"), 1)
        # A damage budget with no surface to measure against is refused.
        self.assertEqual(FakeProcessor(bounded).run("--max-damage-frac", "0.05"), 1)

    def test_empty_or_truncated_capture_never_passes(self):
        self.assertEqual(FakeProcessor([]).run(), 2)
        self.assertEqual(FakeProcessor(
            [row(0, 0.1), f"{MODULE.MARKER}|stat|traced_buf_write_wrap_count|1"]).run(), 2)

    def test_raf_column_parses_and_summarizes(self):
        line = '"' + row(0, 2.0) + '|1.5"'  # after the bounded area: rAF ms
        frames, _ = MODULE.parse(line)
        self.assertEqual(frames[0].raf_ms, 1.5)
        summary = MODULE.summarize(frames)
        self.assertEqual(summary["raf_ms"]["p95"], 1.5)
        self.assertEqual(summary["frame_plus_raf_ms"]["p95"], 3.5)

    def test_raf_pump_outside_the_frame_is_charged_and_gpu_is_a_stage(self):
        # A scripted editor's rAF pump runs on the UI thread before the host's
        # frame span opens. Three frames, each preceded by a 3 ms pump and
        # containing a 0.5 ms gpu_submit; one pump nested INSIDE a frame stays
        # in that frame's js stage and is not charged twice.
        processor = MODULE.resolve_processor("")
        if not processor:
            self.skipTest("trace_processor not installed (pulp trace fetch)")
        events = []
        for i in range(3):
            base = 10000 + i * 16000
            events.append({"ph": "X", "name": "frame_callback_pump", "cat": "js",
                           "ts": base, "dur": 3000, "pid": 1, "tid": 1})
            events.append({"ph": "X", "name": "frame", "cat": "render",
                           "ts": base + 4000, "dur": 2000, "pid": 1, "tid": 1})
            events.append({"ph": "X", "name": "gpu_submit", "cat": "gpu",
                           "ts": base + 4500, "dur": 500, "pid": 1, "tid": 1})
        events.append({"ph": "X", "name": "frame_callback_pump", "cat": "js",
                       "ts": 10000 + 2 * 16000 + 5000, "dur": 300, "pid": 1, "tid": 1})
        with tempfile.TemporaryDirectory() as tmp:
            trace = Path(tmp) / "raf.json"
            trace.write_text(json.dumps({"traceEvents": events}), encoding="utf-8")
            frames, stats = MODULE.parse(MODULE.run_processor(
                processor, trace, MODULE.build_query("frame", "")))
            # The checked-in stdlib function agrees with the tool.
            sql = (REPO / ".agents/skills/trace-sql/pulp_frame_stage_cost.sql").read_text(
                encoding="utf-8")
            fn = MODULE.run_processor(processor, trace, sql + "\nSELECT printf('%.3f|%.3f', "
                                      "raf_ms, gpu_ms) FROM pulp_frame_stage_cost('frame');")
        self.assertEqual(stats, {})
        self.assertEqual(len(frames), 3)
        # The first frame has no previous frame to bound its window, so only
        # pumps after its own start would count: none.
        self.assertEqual([round(f.raf_ms, 3) for f in frames], [0.0, 3.0, 3.0])
        for f in frames:
            self.assertAlmostEqual(f.stages["gpu"], 0.5)
        self.assertAlmostEqual(frames[2].stages["js"], 0.3)  # the nested pump
        sql_rows = [line.strip().strip('"') for line in fn.splitlines()
                    if line.strip() and "printf" not in line]
        expected = [f"{f.raf_ms:.3f}|{f.stages['gpu']:.3f}" for f in frames]
        self.assertEqual(sql_rows, expected)

    def test_cli_raf_override_changes_the_selected_pump(self):
        captured = {}

        def fake_run(_processor, _trace, query):
            captured["query"] = query
            return '"' + row(0, 2.0) + '|1.5"\n'

        old_run = MODULE.run_processor
        MODULE.run_processor = fake_run
        try:
            with tempfile.TemporaryDirectory() as tmp:
                trace = Path(tmp) / "trace.pftrace"
                trace.write_bytes(b"x")
                result = MODULE.main(["--trace", str(trace), "--processor", "fake",
                                      "--raf", "custom_pump", "--json"])
        finally:
            MODULE.run_processor = old_run
        self.assertEqual(result, 0)
        self.assertIn("name = 'custom_pump'", captured["query"])

    def test_drawable_acquire_matches_only_the_adjacent_gpu_frame(self):
        processor = MODULE.resolve_processor("")
        if not processor:
            self.skipTest("trace_processor not installed (pulp trace fetch)")
        events = []

        def event(name, ts, dur, category="render", thread_id=1):
            events.append({"ph": "X", "name": name, "cat": category, "ts": ts,
                           "dur": dur, "pid": 1, "tid": thread_id})

        def frame(ts, submit=True):
            event("plugin_editor_frame", ts, 2000)
            if submit:
                event("gpu_submit", ts + 100, 300, "gpu")

        event("drawable_acquire", 1000, 4000)
        frame(5001)
        event("drawable_acquire", 10000, 8000)
        event("drawable_acquire", 19000, 1000)
        frame(20001)
        event("drawable_acquire", 26000, 7000, thread_id=2)
        frame(33001)
        event("drawable_acquire", 36000, 1000)
        frame(37001, submit=False)
        event("drawable_acquire", 40000, 1000)
        event("other_renderer_work", 41001, 1000)
        frame(42002)

        with tempfile.TemporaryDirectory() as tmp:
            trace = Path(tmp) / "drawable.json"
            trace.write_text(json.dumps({"traceEvents": events}), encoding="utf-8")
            query = MODULE.build_query("plugin_editor_frame", "", drawable_acquire=True)
            frames, stats = MODULE.parse(MODULE.run_processor(processor, trace, query))

        self.assertFalse(stats)
        self.assertEqual(len(frames), 5)
        self.assertEqual(sorted(f.drawable_acquire_ms for f in frames
                                if f.drawable_acquire_ms is not None), [1.0, 4.0])
        summary = MODULE.summarize(frames, drawable_acquire=True)
        self.assertEqual(summary["drawable_acquire_frames"], 2)
        self.assertEqual(summary["drawable_acquire_ms"]["p95"], 4.0)
        self.assertEqual(summary["frame_ms"]["p95"], 2.0)
        self.assertIsNone(MODULE.summarize([], drawable_acquire=True)["drawable_acquire_ms"])

    def test_real_trace_processor_on_a_fixture(self):
        processor = MODULE.resolve_processor("")
        if not processor or not FIXTURE.is_file():
            self.skipTest("trace_processor not installed (pulp trace fetch)")
        frames, stats = MODULE.parse(MODULE.run_processor(
            processor, FIXTURE, MODULE.build_query("frame", "")))
        self.assertEqual(stats, {})
        self.assertEqual(len(frames), 1)
        self.assertGreater(frames[0].frame_ms, 0.0)


if __name__ == "__main__":
    unittest.main()
