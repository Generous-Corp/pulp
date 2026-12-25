#!/usr/bin/env python3
"""Selftest for x11_editor_cases.py: a case that did not run is never a pass."""
from __future__ import annotations

import re
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import x11_editor_cases as gate  # noqa: E402

WORKFLOW = ".github/workflows/x11-editor-gate.yml"


def report(statuses: dict[str, str]) -> str:
    inner = {"run": "", "fail": "<failure/>", "notrun": "<skipped/>", "disabled": ""}
    rows = "".join(f'<testcase name="{name}" status="{status}">{inner[status]}</testcase>'
                   for name, status in statuses.items())
    return f"<testsuite>{rows}</testsuite>"


class Results(unittest.TestCase):
    def test_all_cases_run_and_pass(self) -> None:
        self.assertEqual(gate.problems(report(dict.fromkeys(gate.CASES, "run"))), [])

    def test_each_other_outcome_of_each_case_is_reported(self) -> None:
        for name in gate.CASES:
            for status in ("fail", "notrun", "disabled"):
                with self.subTest(name=name, status=status):
                    found = gate.problems(report({**dict.fromkeys(gate.CASES, "run"), name: status}))
                    self.assertEqual(len(found), 1)
                    self.assertIn(name, found[0])

    def test_a_case_without_a_result_is_reported(self) -> None:
        for name in gate.CASES:
            with self.subTest(name=name):
                rest = {case: "run" for case in gate.CASES if case != name}
                self.assertEqual(gate.problems(report(rest)), [f"{name}: 0 results, expected 1"])

    def test_an_unbuilt_target_misses_every_case(self) -> None:
        self.assertEqual(gate.missing_cases({f"{gate.TARGET}_NOT_BUILT"}), list(gate.CASES))
        self.assertEqual(gate.missing_cases(set(gate.CASES)), [])


class Contract(unittest.TestCase):
    def test_the_names_are_those_of_the_source(self) -> None:
        source = (gate.REPO / gate.TEST_SOURCE).read_text(encoding="utf-8")
        self.assertEqual(re.findall(r'^TEST_CASE\("([^"]+)"', source, re.M), list(gate.CASES))

    def test_paths(self) -> None:
        for path in ("pulp.lock", "core/format/src/clap_contract_gui.cpp", gate.TEST_SOURCE, WORKFLOW,
                     "integrations/pulp-vellum/include/pulp/vellum/editor.hpp"):
            self.assertTrue(gate.is_relevant([path]), path)
            self.assertTrue((gate.REPO / path).exists(), path)
        self.assertFalse(gate.is_relevant(["docs/guides/local-ci.md", "README.md", "test/test_view.cpp"]))
        self.assertFalse(gate.is_relevant([]))

    def test_the_workflow_reports_on_every_pull_request_and_merge_group(self) -> None:
        text = (gate.REPO / WORKFLOW).read_text(encoding="utf-8")
        triggers = text.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertIn("  pull_request:\n", triggers)
        self.assertIn("  merge_group:\n", triggers)
        self.assertNotIn("paths", triggers)
        self.assertNotIn("continue-on-error", text)
        self.assertIn("x11_editor_cases.py run", text)


if __name__ == "__main__":
    unittest.main()
