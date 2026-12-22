#!/usr/bin/env python3
"""Validate bench interchange and, with --cli, its actual report replay."""
import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/scripts"))
from json_schema_lite import validate

CLI = None
if "--cli" in sys.argv:
    index = sys.argv.index("--cli")
    CLI = sys.argv[index + 1]
    del sys.argv[index:index + 2]
SCHEMA = json.loads((ROOT / "tools/bench/schemas/report-v1.schema.json").read_text(encoding="utf-8"))


def cli_available(path):
    return bool(path) and Path(path).is_file()


def schema(name):
    return {"$defs": SCHEMA["$defs"], "$ref": "#/$defs/" + name}


def fixture():
    plan = dict(schema="pulp.bench.plan.v1", analysis_version="pulp.bench.analysis.v1",
                a="A.clap", b="B.clap", format="clap", label_a="Fixture A", label_b="Fixture B",
                stimulus="", state_a="", state_b="", content_manifest="", gate_command="",
                environment={}, suites=["scan"], configs=[dict(rate=48000, block=128)],
                pairs=30, max_attempts=3, worker_timeout_ms=60000, chunk_minutes=120,
                seed="1", margin=.05, null_dbfs=-90, bit_identical=False, allow_onscreen=False,
                deep=False, controls_only=False, fairness_only=False,
                gate=json.loads((ROOT / "tools/bench/default_gate.json").read_text(encoding="utf-8")))
    gate = dict(load=.1, idle_seconds=100., free_bytes=10000000000., ac=True,
                low_power=False, thermal_nominal=True)
    base = dict(schema="pulp.bench.row.v1", analysis_version="pulp.bench.analysis.v1", chunk=0)
    rows = [{**base, "kind": "begin", "first_pair": 0}]
    for control in ("aa", "comparison"):
        for pair in range(30):
            for side in ("AB" if pair % 2 == 0 else "BA"):
                value = 100. * (1.1 if control == "comparison" and side == "B" else 1.)
                worker = dict(schema="pulp.bench.worker.v1", analysis_version="pulp.bench.analysis.v1",
                              exit_code=0, reason="", samples=[dict(metric="scan.load", value=value,
                              calls=0, unavailable_reason="", misses=0, planted_stalls=0)],
                              environment={}, fairness={}, memory_series=[], output_hash="same",
                              state_hash="default", content_hashes={}, rms=.1,
                              null_residual_dbfs=None, reported_latency=0, equivalent=True,
                              visible_throughout=False, input_idle_throughout=False)
                rows.append({**base, "kind": "run", "request": dict(config=0, pair=pair, side=side,
                    control=control, timeout_ms=60000), "attempt": 0, "before": gate, "after": gate,
                    "worker": worker, "accepted": True})
    rows.append({**base, "kind": "end", "next_pair": 30, "status": "complete", "reason": "batch complete"})
    return plan, rows


class BenchSchema(unittest.TestCase):
    def test_cli_availability_requires_a_built_file(self):
        self.assertFalse(cli_available(ROOT / "build" / "missing-pulp-cpp"))
        with tempfile.NamedTemporaryFile() as executable:
            self.assertTrue(cli_available(executable.name))

    def test_protocol_and_negative_controls(self):
        plan, rows = fixture()
        self.assertEqual(validate(plan, schema("plan")), [])
        for row in rows:
            self.assertEqual(validate(row, schema("row")), [])
        broken = copy.deepcopy(rows[1])
        del broken["after"]
        self.assertTrue(validate(broken, schema("row")))
        broken = copy.deepcopy(rows[1])
        broken["request"]["side"] = "C"
        self.assertTrue(validate(broken, schema("row")))
        broken = copy.deepcopy(plan)
        broken["analysis_version"] = "future"
        self.assertTrue(validate(broken, schema("plan")))

    @unittest.skipUnless(CLI, "host CLI execution not requested")
    def test_worker_uses_reference_for_both_control_sides(self):
        if not cli_available(CLI):
            self.skipTest("host CLI has not been built")

        def run(*args):
            return subprocess.run([CLI, "bench", *args], capture_output=True, text=True, encoding="utf-8", timeout=30)

        environment = json.loads(run("env", "--json").stdout)
        if not environment["worker_available"]:
            self.skipTest("native benchmark worker is unavailable")

        plan, _ = fixture()
        # Distinct load refusals identify the selected bundle without a live plug-in.
        plan.update(a="A.component", b="B.unknown", format="", suites=["cpu"])
        with tempfile.TemporaryDirectory(prefix="pulp-bench-routing-") as temp:
            request = Path(temp) / "request.json"
            result = Path(temp) / "result.json"
            for control, side, expected in (
                ("aa", "A", "AU worker unavailable"),
                ("aa", "B", "AU worker unavailable"),
                ("cpu", "B", "AU worker unavailable"),
                ("comparison", "A", "AU worker unavailable"),
                ("comparison", "B", "cannot infer plugin format"),
            ):
                with self.subTest(control=control, side=side):
                    request.write_text(json.dumps({
                        "schema": "pulp.bench.request.v1",
                        "plan": plan,
                        "request": dict(config=0, pair=0, side=side, control=control, timeout_ms=60000),
                    }), encoding="utf-8")
                    if result.exists():
                        result.unlink()
                    process = run("__worker", "--request", request, "--result", result)
                    self.assertNotEqual(process.returncode, 0)
                    self.assertIn(expected, json.loads(result.read_text(encoding="utf-8"))["reason"])

    @unittest.skipUnless(CLI, "host CLI execution not requested")
    def test_actual_report_schema_replay_and_exit_codes(self):
        if not cli_available(CLI):
            self.skipTest("host CLI has not been built")
        plan, rows = fixture()
        with tempfile.TemporaryDirectory(prefix="pulp-bench-schema-") as temp:
            directory = Path(temp)
            (directory / "plan.json").write_text(json.dumps(plan), encoding="utf-8")
            journal = "".join(json.dumps(row) + "\n" for row in rows)
            (directory / "rows.jsonl").write_text(journal, encoding="utf-8")
            def run(*args):
                return subprocess.run([CLI, "bench", *args], capture_output=True, text=True, encoding="utf-8", timeout=30)
            first = run("report", temp, "--json")
            self.assertEqual(first.returncode, 0, first.stderr)
            report = json.loads(first.stdout)
            self.assertEqual(validate(report, SCHEMA), [])
            self.assertEqual(report["metrics"][0]["verdict"], "worse")
            markdown = (directory / "report.md").read_bytes()
            second = run("report", temp, "--json")
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertEqual(second.stdout, first.stdout)
            self.assertEqual(markdown, (directory / "report.md").read_bytes())
            (directory / "rows.jsonl").write_text(journal.rstrip("\n"), encoding="utf-8")
            bad = run("report", temp, "--json")
            self.assertEqual(bad.returncode, 2)
            self.assertIn("torn journal", bad.stderr)
            environment = run("env", "--json")
            reading = json.loads(environment.stdout)
            probes = ("load", "idle_seconds", "free_bytes", "ac", "low_power", "thermal_nominal")
            if any(reading["gate"].get(name) is None for name in probes):
                self.assertFalse(reading["gate_passed"])
                self.assertEqual(environment.returncode, 3)
            else:
                self.assertEqual(environment.returncode, 0 if reading["gate_passed"] else 1)
            self.assertEqual(reading["gate_passed"], not reading["gate_failures"])
            bundle = directory / "fixture.clap"
            bundle.write_bytes(b"fixture, never loaded")
            gate = directory / "gate.json"
            gate.write_text(json.dumps({
                "max_load": 100.0,
                "min_idle_seconds": 0.0,
                "min_free_bytes": 0.0,
                "require_ac": False,
                "require_low_power_off": False,
                "require_nominal_thermal": False,
            }), encoding="utf-8")
            missing = run("ab", "--a", str(bundle), "--b", str(bundle),
                          "--suite", "cpu", "--rates", "48000", "--blocks", "64",
                          "--pairs", "30", "--gate-profile", str(gate),
                          "--out", str(directory / "missing-out"))
            self.assertEqual(missing.returncode, 2)
            self.assertIn("plugin load failed", missing.stderr)


if __name__ == "__main__":
    unittest.main()
