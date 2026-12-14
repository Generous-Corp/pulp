#!/usr/bin/env python3
"""Tests for the Python test entrypoint lint."""

from __future__ import annotations

import importlib.util
import subprocess
import unittest
from pathlib import Path


HERE = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("python_test_entrypoint_lint", HERE / "python_test_entrypoint_lint.py")
assert SPEC and SPEC.loader
lint = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(lint)


class EntrypointLintTests(unittest.TestCase):
    def test_entrypoint_must_be_last_statement(self) -> None:
        source = """
import unittest

if __name__ == \"__main__\":
    unittest.main()

class RunsTooLate(unittest.TestCase):
    pass
"""
        findings = lint.violations(source, "fixture.py")
        self.assertEqual(len(findings), 1)
        self.assertIn("fixture.py:4", findings[0])

    def test_entrypoint_at_end_passes(self) -> None:
        source = """
class TestCase: pass

if __name__ == \"__main__\":
    unittest.main()
"""
        self.assertEqual(lint.violations(source), [])

    def test_old_linux_runner_file_is_a_planted_negative(self) -> None:
        source = subprocess.check_output(
            ["git", "show", "origin/main:tools/ci/test_verify_linux_runner_group.py"],
            text=True,
        )
        self.assertTrue(lint.violations(source, "tools/ci/test_verify_linux_runner_group.py"))


if __name__ == "__main__":
    unittest.main()
