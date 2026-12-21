#!/usr/bin/env python3
"""Tests for gates.sh timeout reruns and fail-closed summary validation."""
from __future__ import annotations
import json, os, subprocess, tempfile, unittest
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
HELPER = ROOT / "tools/scripts/gates_rerun_failed.py"

class RerunTests(unittest.TestCase):
    def setUp(self):
        self.head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
        self.tmp = tempfile.TemporaryDirectory()
        self.path = Path(self.tmp.name)
        self.build = self.path / "build"
        self.build.mkdir()
        self.summary = self.path / "summary.json"
        self.bin = self.path / "bin"
        self.bin.mkdir()
        (self.bin / "ctest").write_text("#!/bin/sh\nprintf '%s\\n' \"$*\" > \"$CTEST_ARGS\"\n", encoding="utf-8")
        (self.bin / "ctest").chmod(0o755)
        self.summary = self.path / "summary.json"
    def tearDown(self): self.tmp.cleanup()
    def execute(self, failures, head=None):
        self.summary.write_text(json.dumps({"base":"origin/main", "head":head or self.head,
            "suites":[{"name":"source-selftests","result":"failed"}], "ctest_failures":failures,
            "result":"failed"}), encoding="utf-8")
        env = {**os.environ, "PATH":f"{self.bin}:{os.environ['PATH']}", "CTEST_ARGS":str(self.path / "args"),
               "PULP_GATES_BUILD_DIR":str(self.build)}
        return subprocess.run(["bash", str(ROOT / "tools/scripts/gates.sh"), "--rerun-failed", str(self.summary)],
                              cwd=ROOT, env=env, capture_output=True, text=True)
    def test_timeout_entries_are_selected_exactly_and_anchored(self):
        result = self.execute([{"suite":"source-selftests", "name":"combined-installer-selftest", "status":"timeout"},
                           {"suite":"source-selftests", "name":"cxx-library-portability", "status":"timeout"}])
        self.assertEqual(result.returncode, 0, result.stderr)
        args = (self.path / "args").read_text()
        self.assertIn("-R ^(?:combined\\-installer\\-selftest|cxx\\-library\\-portability)$", args)
    def test_head_mismatch_refuses(self):
        result = self.execute([{"name":"x", "status":"timeout"}], head="0" * 40)
        self.assertEqual(result.returncode, 2)
    def test_real_failure_refuses(self):
        result = self.execute([{"name":"x", "status":"failed"}])
        self.assertEqual(result.returncode, 2)
    def test_head_check_is_present_and_revert_control_is_explicit(self):
        source = HELPER.read_text(encoding="utf-8")
        self.assertIn('summary.get("head") != head', source)
        self.assertIn('return refuse(f"summary head', source)
        weakened = source.replace('if summary.get("head") != head:', 'if False:')
        candidate = self.path / "weakened.py"
        candidate.write_text(weakened, encoding="utf-8")
        self.summary.write_text(json.dumps({"head": "0" * 40, "ctest_failures":
            [{"name": "x", "status": "timeout"}]}), encoding="utf-8")
        env = {**os.environ, "PATH": f"{self.bin}:{os.environ['PATH']}",
               "CTEST_ARGS": str(self.path / "args"), "PULP_GATES_BUILD_DIR": str(self.build)}
        result = subprocess.run(["python3", str(candidate), str(self.summary), "--repo-root", str(ROOT)],
                                cwd=ROOT, env=env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, "the negative control must demonstrate why the head check matters")

if __name__ == "__main__": unittest.main()
