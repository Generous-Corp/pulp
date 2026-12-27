#!/usr/bin/env python3
"""Check Pulp's trial limit with the installed Shipyard CLI when available."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import tomllib
import unittest


CONFIG_PATH = Path(".shipyard/config.toml")
CONFIG = (Path(__file__).resolve().parents[2] / CONFIG_PATH).read_text(encoding="utf-8")
SHIPYARD = shutil.which("shipyard")


class TrialConfigTest(unittest.TestCase):
    def test_trial_declares_1500_lines(self):
        trial = tomllib.loads(CONFIG).get("pr", {}).get("size", {})
        self.assertEqual(trial.get("refuse_threshold"), 1500)


@unittest.skipUnless(SHIPYARD, "Shipyard CLI is required for the size gate tests")
class ShipyardSizeGateTest(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.repo = root / "work"
        self.repo.mkdir()
        self.env = {**os.environ, "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_NOSYSTEM": "1"}
        self.git("init", "--quiet", "--initial-branch=main")
        self.git("config", "user.name", "Pulp test")
        self.git("config", "user.email", "test@example.invalid")
        self.config = self.repo / CONFIG_PATH
        self.config.parent.mkdir()
        self.config.write_text(CONFIG, encoding="utf-8")
        self.commit("Commit Pulp policy on main")
        self.git("clone", "--quiet", "--bare", ".", str(root / "origin.git"))
        self.git("remote", "add", "origin", str(root / "origin.git"))
        self.git("switch", "--quiet", "-c", "proposal")

    def git(self, *args):
        subprocess.run(["git", *args], cwd=self.repo, env=self.env, check=True, timeout=15)

    def commit(self, message):
        self.git("add", ".")
        self.git("commit", "--quiet", "-m", message)

    def commit_lines(self, count):
        (self.repo / "payload.txt").write_text(
            "".join(f"payload line {line}\n" for line in range(count)), encoding="utf-8"
        )
        self.commit("Add proposed content")

    def size_gate(self):
        return subprocess.run(
            [SHIPYARD, "pr-size", "--base", "main", "--mode", "isolated", "--json"],
            cwd=self.repo, env=self.env, capture_output=True, text=True, timeout=30,
        )

    def assert_refused_at_1500(self, result):
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertEqual(json.loads(result.stdout), {"changed_lines": 1501, "status": "needs-split"})
        self.assertIn("refusal threshold of 1500", result.stderr)

    def test_accepts_1500_lines(self):
        self.commit_lines(1500)
        result = self.size_gate()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(json.loads(result.stdout), {"changed_lines": 1500, "status": "pass"})

    def test_refuses_1501_lines(self):
        self.commit_lines(1501)
        self.assert_refused_at_1500(self.size_gate())

    def test_head_cannot_raise_the_base_limit(self):
        self.commit_lines(1499)
        self.assertEqual(CONFIG.count("\nrefuse_threshold = 1500\n"), 1)
        self.config.write_text(
            CONFIG.replace("\nrefuse_threshold = 1500\n", "\nrefuse_threshold = 2000\n", 1),
            encoding="utf-8",
        )
        self.commit("Raise the threshold on the proposal branch")
        self.assert_refused_at_1500(self.size_gate())


if __name__ == "__main__":
    unittest.main()
