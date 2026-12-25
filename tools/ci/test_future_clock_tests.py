#!/usr/bin/env python3
"""Tests for the future-clock canary runner and its clock shim."""

from __future__ import annotations

import os
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HELPER = ROOT / "tools" / "ci" / "future_clock_sitecustomize.py"


class FutureClockShimTests(unittest.TestCase):
    def test_datetime_and_time_are_shifted(self):
        # The child reads its own clock before and after the shim: the parent's
        # clock is itself shifted when the canary runs this test.
        code = (
            "import time; before = time.time(); import future_clock_sitecustomize; "
            "print(time.time() - before)"
        )
        env = dict(os.environ, PULP_TEST_CLOCK_OFFSET_SECONDS="2592000")
        result = subprocess.run(
            [sys.executable, "-I", "-c", f"import sys; sys.path.insert(0, {str(HELPER.parent)!r}); "
             + code],
            cwd=ROOT, env=env, check=True, capture_output=True, text=True,
            encoding="utf-8",
        )
        self.assertGreater(float(result.stdout.strip()), 29 * 86400)

    def test_runner_has_real_then_future_cases(self):
        runner = (ROOT / "tools" / "ci" / "run_future_clock_tests.py").read_text(encoding="utf-8")
        self.assertIn("shifted=False", runner)
        self.assertIn("shifted=True", runner)
        self.assertIn("30 days ahead", runner)


if __name__ == "__main__":
    unittest.main()
