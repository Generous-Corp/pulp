#!/usr/bin/env python3
"""Unit tests for endurance and format-validation decisions using fakes only."""
from __future__ import annotations
import json, os, stat, subprocess, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ENDURANCE = ROOT / "tools/editor-open/editor_endurance.py"
VALIDATION = ROOT / "tools/editor-open/format_validation.py"


def fake_probe(path: Path, mode: str) -> Path:
    script = path / "probe.py"
    script.write_text(f'''#!/usr/bin/env python3
import json, pathlib, sys
out = pathlib.Path(sys.argv[sys.argv.index("--out") + 1])
mode = {mode!r}
if mode == "crash": sys.exit(9)
if mode == "silent": sys.exit(0)
if mode == "ips": pathlib.Path({str(path / "new.ips")!r}).write_text("crash", encoding="utf-8")
p = pathlib.Path({str(path / "count")!r})
count = int(p.read_text(encoding="utf-8"))
rss = 100 if mode != "slope" else count * 10 + 100
p.write_text(str(count + 1), encoding="utf-8")
out.write_text(json.dumps({{"max_rss_bytes": rss * 1024 * 1024}}), encoding="utf-8")
''', encoding="utf-8")
    (path / "count").write_text("0", encoding="utf-8")
    script.chmod(script.stat().st_mode | stat.S_IXUSR)
    return script


class EnduranceTests(unittest.TestCase):
    def run_driver(self, td: Path, mode="pass", leaks="LEAKS CLEAN", extra=()):
        probe = fake_probe(td, mode)
        leak = td / "leaks.sh"
        leak.write_text(f"#!/bin/sh\nprintf '%s\\n' '{leaks}'\n", encoding="utf-8")
        leak.chmod(leak.stat().st_mode | stat.S_IXUSR)
        verdict = td / "verdict.json"
        cmd = ["python3", str(ENDURANCE), "--probe", str(probe), "--plugin", str(td / "x.clap"),
               "--cycles", "3", "--out-dir", str(td / "out"), "--diagnostic-reports", str(td),
               "--leaks-command", str(leak), "--responsible-process", "cmux", "--verdict", str(verdict), *extra]
        completed = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8")
        return completed, json.loads(verdict.read_text(encoding="utf-8")) if verdict.exists() else None

    def test_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            completed, result = self.run_driver(Path(tmp))
            self.assertEqual(completed.returncode, 0)
            self.assertTrue(result["pass"])
            self.assertEqual(result["requested_cycles"], 3)
            self.assertLessEqual(result["started_at"], result["finished_at"])
            receipts = Path(result["receipt_dir"])
            receipt_names = [
                path.name for path in receipts.iterdir()
                if path.name.startswith("cycle-") and path.name.endswith(".json")
            ]
            self.assertEqual(len(receipt_names), 3)
            again, repeated = self.run_driver(Path(tmp))
            self.assertEqual(again.returncode, 0)
            self.assertNotEqual(result["receipt_dir"], repeated["receipt_dir"])
            self.assertTrue(receipts.is_dir())

    def test_stale_receipts_cannot_fill_skipped_cycles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "out").mkdir()
            for index in range(1, 4):
                (root / "out" / f"cycle-{index:04d}.json").write_text(
                    json.dumps({"max_rss_bytes": 100 * 1024 * 1024}), encoding="utf-8")
            completed, result = self.run_driver(root, "silent")
            self.assertNotEqual(completed.returncode, 0)
            self.assertFalse(result["pass"])
            self.assertEqual(result["cycles"], [])

    def test_nonpositive_cycle_count_is_rejected(self):
        for count in ("0", "-1"):
            with self.subTest(count=count), tempfile.TemporaryDirectory() as tmp:
                completed, result = self.run_driver(Path(tmp), extra=("--cycles", count))
                self.assertNotEqual(completed.returncode, 0)
                self.assertIsNone(result)

    def test_crash_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            _, result = self.run_driver(Path(tmp), "crash")
            self.assertFalse(result["pass"])
            self.assertTrue(any("probe exited" in r for r in result["reasons"]))

    def test_new_ips_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            _, result = self.run_driver(Path(tmp), "ips")
            self.assertFalse(result["pass"])
            self.assertTrue(result["new_ips"])

    def test_rss_slope_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            _, result = self.run_driver(Path(tmp), "slope", extra=("--interval-seconds", "0.01"))
            self.assertFalse(result["pass"])
            self.assertGreaterEqual(result["rss_slope_mb_per_hour"], 1)

    def test_leaks_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            _, result = self.run_driver(Path(tmp), leaks="123 leaks")
            self.assertFalse(result["pass"])
            self.assertFalse(result["leaks_clean"])

    def test_ssh_refusal_is_77(self):
        with tempfile.TemporaryDirectory() as tmp:
            probe = fake_probe(Path(tmp), "pass")
            verdict = Path(tmp) / "v.json"
            completed = subprocess.run(["python3", str(ENDURANCE), "--probe", str(probe), "--plugin", str(Path(tmp)/"x"),
                "--verdict", str(verdict), "--responsible-process", "sshd-session"], capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(completed.returncode, 77)
            self.assertIn("foreground child of a cmux shell", completed.stderr)


class FormatValidationTests(unittest.TestCase):
    def test_fake_validator_pass_and_fail(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp); fake = root / "clap-validator"
            fake.write_text("#!/bin/sh\nprintf '%s\\n' 'Validated café'\nexit ${FAKE_VALIDATOR_RC:-0}\n",
                            encoding="utf-8")
            fake.chmod(0o755)
            plugin = root / "x.clap"; plugin.write_text("", encoding="utf-8")
            verdict = root / "v.json"
            env = {**os.environ, "PATH": f"{root}:{os.environ['PATH']}", "LC_ALL": "C",
                   "PYTHONCOERCECLOCALE": "0", "PYTHONUTF8": "0"}
            ok = subprocess.run(["python3", str(VALIDATION), "--verdict", str(verdict), str(plugin)], env=env)
            self.assertEqual(ok.returncode, 0)
            self.assertEqual(json.loads(verdict.read_text(encoding="utf-8"))["checks"][0]["output"],
                             "Validated café\n")
            env["FAKE_VALIDATOR_RC"] = "4"
            bad = subprocess.run(["python3", str(VALIDATION), "--verdict", str(verdict), str(plugin)], env=env)
            self.assertEqual(bad.returncode, 1)
            self.assertFalse(json.loads(verdict.read_text(encoding="utf-8"))["pass"])


if __name__ == "__main__":
    unittest.main()
