#!/usr/bin/env python3
"""Tests for the Python test entrypoint lint."""

from __future__ import annotations

import importlib.util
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

    def test_a_test_class_defined_after_the_entrypoint_is_flagged(self) -> None:
        # The shape tools/ci/test_verify_linux_runner_group.py had: a second
        # TestCase class below the entrypoint never runs when the file is
        # executed directly.
        source = (
            "import unittest\n\n"
            "class First(unittest.TestCase):\n    def test_a(self): pass\n\n"
            "if __name__ == '__main__':\n    unittest.main()\n\n\n"
            "class Second(unittest.TestCase):\n    def test_b(self): pass\n"
        )
        self.assertEqual(len(lint.violations(source, "old_shape.py")), 1)


if __name__ == "__main__":
    unittest.main()
