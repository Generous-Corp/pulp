#!/usr/bin/env python3
"""Tests for the nightly's full run of the own-UI reload suites."""
from __future__ import annotations

import contextlib
import io
import os
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import own_ui_reload_suites as reload_suites  # noqa: E402


def xml(passed: int, failed: int = 0, skipped: int = 0) -> str:
    """Catch2's XML report, cut down to what the check reads."""
    cases = [("true", 0)] * passed + [("false", 0)] * failed + [("true", 1)] * skipped
    rows = "".join(f'<TestCase name="case {i}"><OverallResult success="{ok}" skips="{skips}"/></TestCase>'
                   for i, (ok, skips) in enumerate(cases))
    return f'<?xml version="1.0" encoding="UTF-8"?>\n<Catch2TestRun name="t">{rows}</Catch2TestRun>'


class RunTests(unittest.TestCase):
    """The real command on a build folder with stand-in programs."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.build = pathlib.Path(folder.name)
        (self.build / "test").mkdir()
        self.mode("OFF")
        for suite in reload_suites.SUITES:
            self.program(suite, xml(suite.cases))

    def mode(self, value: str) -> None:
        (self.build / "CMakeCache.txt").write_text(
            f"CMAKE_BUILD_TYPE:STRING=Release\nPULP_UI_FROM_VELLUM_IN_TREE:BOOL={value}\n", encoding="utf-8")

    def program(self, suite: reload_suites.Suite, report: str, code: int = 0) -> None:
        # The stand-in checks its arguments: a changed selection must not pass unseen.
        path = self.build / suite.program
        wanted = " ".join([*suite.spec, "--reporter", "xml"])
        path.write_text(f"#!/bin/sh\n[ \"$*\" = '{wanted}' ] || exit 97\ncat <<'EOF'\n{report}\nEOF\nexit {code}\n",
                        encoding="utf-8")
        os.chmod(path, 0o755)

    def check(self) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = reload_suites.main([str(self.build)])
        return code, out.getvalue()

    def test_full_clean_runs_pass_and_are_counted(self):
        code, text = self.check()
        self.assertEqual(code, 0, text)
        self.assertIn("pulp-test-hot-reload: 16 passed, 0 failed, 0 skipped", text)
        self.assertIn("pulp-test-scripted-ui: 24 passed, 0 failed, 0 skipped", text)

    def test_each_way_a_suite_did_not_run_fails(self):
        first, second = reload_suites.SUITES
        cases = {
            "a skipped case": (lambda: self.program(second, xml(23, skipped=1)), "skipped: case 23"),
            "a failed case": (lambda: self.program(first, xml(15, failed=1), 1), "failed: case 15"),
            "a missing program": (lambda: (self.build / first.program).unlink(), "was not built"),
            "a missing case": (lambda: self.program(second, xml(23)), "ran 23 cases, it has 24"),
            "no case at all": (lambda: self.program(first, xml(0)), "ran 0 cases"),
            "a crash": (lambda: self.program(first, "<Catch2TestRun", 134), "no readable result"),
            "an exit code nothing explains": (lambda: self.program(first, xml(16), 3), "exit code 3"),
            "a build with Vellum's UI": (lambda: self.mode("ON"), "not a build of Pulp's own UI"),
            "no build": (lambda: (self.build / "CMakeCache.txt").unlink(), "not a build of Pulp's own UI"),
        }
        for name, (break_it, reason) in cases.items():
            with self.subTest(name):
                self.setUp()
                break_it()
                code, text = self.check()
                self.assertEqual(code, 1)
                self.assertIn(reason, text)
                self.assertIn("::error::", text)


if __name__ == "__main__":
    unittest.main()
