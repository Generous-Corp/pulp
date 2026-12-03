#!/usr/bin/env python3
"""Tests for check_tests_all_built.py.

The list the build writes is covered end to end by
test/cmake/test_tests_all_built_collect.cmake; these cases cover the
checker's verdicts and its refusals on a list it cannot trust.
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "check_tests_all_built.py"


class CheckTestsAllBuilt(unittest.TestCase):
    def setUp(self) -> None:
        self._temp = tempfile.TemporaryDirectory()
        self.root = Path(self._temp.name)
        self.build = self.root / "build"
        (self.build / "bin").mkdir(parents=True)

    def tearDown(self) -> None:
        self._temp.cleanup()

    def exe(self, name: str, built: bool) -> str:
        path = self.build / "bin" / name
        if built:
            path.write_text("", encoding="utf-8")
        return str(path)

    def run_check(self, lines: list[str], *extra: str) -> subprocess.CompletedProcess:
        list_file = self.root / "list.txt"
        list_file.write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--build-dir", str(self.build),
             "--list", str(list_file), *extra],
            capture_output=True, text=True, encoding="utf-8", check=False)

    def header(self) -> str:
        return f"build-dir\t{self.build}"

    def test_every_required_file_built_passes(self) -> None:
        result = self.run_check([
            self.header(),
            f"required\tpulp-test-a\t{self.exe('pulp-test-a', True)}",
            "excluded\tpulp-test-off",
            f"other\t{self.build}/gtest[1]_include.cmake",
        ], "--expect", "pulp-test-a")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("1 required, 1 excluded from all, 1 other", result.stdout)

    def test_missing_required_executable_fails_and_says_how_to_fix(self) -> None:
        result = self.run_check([
            self.header(),
            f"required\tpulp-test-a\t{self.exe('pulp-test-a', True)}",
            f"required\tpulp-test-clap-runtime-context\t{self.exe('clap', False)}",
        ])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("MISSING pulp-test-clap-runtime-context:", result.stdout)
        self.assertNotIn("MISSING pulp-test-a", result.stdout)
        self.assertIn("pulp build --all", result.stdout)

    def test_excluded_target_without_a_file_passes(self) -> None:
        result = self.run_check([
            self.header(),
            f"required\tpulp-test-a\t{self.exe('pulp-test-a', True)}",
            "excluded\tpulp-test-off",
        ])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_unresolved_catch_registration_fails(self) -> None:
        result = self.run_check([
            self.header(),
            f"required\tpulp-test-a\t{self.exe('pulp-test-a', True)}",
            f"unresolved\t{self.build}/gone-0a1b2c3_include.cmake",
        ])
        self.assertEqual(result.returncode, 1)
        self.assertIn("UNRESOLVED", result.stdout)

    def test_refusals_give_no_verdict(self) -> None:
        built = f"required\tpulp-test-a\t{self.exe('pulp-test-a', True)}"
        cases = {
            "another tree": [f"build-dir\t{self.root / 'elsewhere'}", built],
            "no build-dir": [built],
            "two build-dirs": [self.header(), self.header(), built],
            "nothing recorded": [self.header(), f"other\t{self.build}/x_include.cmake"],
            "unknown record": [self.header(), built, "command\tpython3"],
            "short record": [self.header(), "required\tpulp-test-b"],
            "relative file": [self.header(), "required\tpulp-test-b\tbin/pulp-test-b"],
            "required and excluded": [self.header(), built, "excluded\tpulp-test-a"],
        }
        for name, lines in cases.items():
            with self.subTest(name):
                result = self.run_check(lines)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertIn("no verdict", result.stderr)

    def test_expected_target_absent_gives_no_verdict(self) -> None:
        result = self.run_check([
            self.header(),
            f"required\tpulp-test-a\t{self.exe('pulp-test-a', True)}",
        ], "--expect", "pulp-test-state")
        self.assertEqual(result.returncode, 2)
        self.assertIn("pulp-test-state", result.stderr)

    def test_missing_list_gives_no_verdict(self) -> None:
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--build-dir", str(self.build),
             "--list", str(self.root / "absent.txt")],
            capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(result.returncode, 2)


if __name__ == "__main__":
    unittest.main()
