"""Tests for the problem-code registry parity checker."""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path
import sys

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.scripts import check_problem_codes as checker


CPP = """
constexpr std::array<ProblemCode, 1> kProblemCodes{{
    {"known-code", "A sentence.", true, "Take the next action."},
}};
"""
YAML = """
version: 1
codes:
  - code: known-code
    sentence: A sentence.
    retryable: true
    next_action: Take the next action.
"""


class ProblemCodeCheckerTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.registry = self.root / "problem-codes.yaml"
        self.implementation = self.root / "problem.cpp"
        self.registry.write_text(YAML, encoding="utf-8")
        self.implementation.write_text(CPP, encoding="utf-8")

    def assert_reports(self, expected: str) -> None:
        errors = checker.validate_files(self.registry, self.implementation)
        self.assertTrue(any(expected in error for error in errors), errors)

    def assert_rejected(self, yaml_text: str, expected: str) -> None:
        self.registry.write_text(yaml_text, encoding="utf-8")
        self.assert_reports(expected)

    def test_matching_files_are_accepted(self) -> None:
        self.assertEqual(checker.validate_files(self.registry, self.implementation), [])

    def test_repository_registry_is_in_parity(self) -> None:
        self.assertEqual(checker.validate_files(), [])

    def test_drift_in_every_field_is_rejected(self) -> None:
        for old, new in (
            ("known-code", "other-code"),
            ("A sentence.", "Different."),
            ("true", "false"),
            ("Take the next action.", "Do something else."),
        ):
            with self.subTest(field=old):
                self.implementation.write_text(CPP.replace(old, new), encoding="utf-8")
                self.assert_reports("entries differ")

    def test_cpp_entry_the_parser_cannot_read_is_rejected(self) -> None:
        # Adjacent string literals are valid C++ that the entry pattern does not match.
        extra = '    {"cpp-only", "Split " "sentence.", true, "Act."},\n}};'
        self.implementation.write_text(
            CPP.replace("ProblemCode, 1>", "ProblemCode, 2>").replace("}};", extra),
            encoding="utf-8",
        )
        self.assert_reports("declares 2 entries but 1 were parsed")

    def test_missing_cpp_table_is_rejected(self) -> None:
        self.implementation.write_text("", encoding="utf-8")
        self.assert_reports("table not found")

    def test_duplicate_code_is_rejected(self) -> None:
        entry = YAML.split("codes:\n", 1)[1]
        self.assert_rejected(YAML + entry, "duplicate code known-code")

    def test_bad_kebab_case_code_is_rejected(self) -> None:
        self.assert_rejected(YAML.replace("known-code", "Not_Kebab"), "kebab-case")

    def test_empty_next_action_is_rejected(self) -> None:
        self.assert_rejected(
            YAML.replace("next_action: Take the next action.", "next_action: '   '"),
            "next_action must be non-empty",
        )

    def test_non_boolean_retryable_is_rejected(self) -> None:
        self.assert_rejected(
            YAML.replace("retryable: true", "retryable: 1"), "retryable must be boolean"
        )

    def test_missing_registry_is_rejected(self) -> None:
        self.registry.unlink()
        self.assert_reports("cannot read YAML")

    def test_empty_code_list_is_rejected(self) -> None:
        self.assert_rejected("version: 1\ncodes: []\n", "non-empty list")

    def test_dedented_field_is_rejected(self) -> None:
        self.assert_rejected(
            YAML.replace("    next_action: Take the next action.",
                         "next_action: Take the next action."),
            "malformed registry structure",
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
