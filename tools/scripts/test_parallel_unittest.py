#!/usr/bin/env python3
"""Tests for parallel_unittest.py: same cases, same verdict, nothing lost."""

from __future__ import annotations

import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

import parallel_unittest

HEAD = """import os, sys, unittest
import parallel_unittest
class A(unittest.TestCase):
    def note(self):
        with open(os.environ["RAN"], "a") as out:
            out.write(self.id().split(".", 1)[1] + "\\n")
"""
TAIL = """
if __name__ == "__main__":
    parallel_unittest.main(__file__)
"""


class ParallelUnittestTest(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = pathlib.Path(folder.name)
        shutil.copy(parallel_unittest.__file__, self.tmp)

    def run_file(self, body: str, *args: str) -> tuple[subprocess.CompletedProcess, list[str]]:
        path, ran = self.tmp / "test_sample.py", self.tmp / "ran"
        path.write_text(HEAD + body + TAIL, encoding="utf-8")
        ran.write_text("", encoding="utf-8")
        result = subprocess.run([sys.executable, str(path), *args], capture_output=True,
                                text=True, encoding="utf-8", env={"RAN": str(ran), "PATH": "/usr/bin:/bin"})
        return result, sorted(ran.read_text(encoding="utf-8").split())

    @staticmethod
    def cases(count: int) -> str:
        return "".join(f"    def test_{i}(self): self.note()\n" for i in range(count))

    def test_every_case_runs_exactly_once(self) -> None:
        body = self.cases(9) + "class B(A):\n    def test_b(self): self.note()\n"
        result, ran = self.run_file(body)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(ran, sorted([f"A.test_{i}" for i in range(9)]
                                     + [f"B.test_{i}" for i in range(9)] + ["B.test_b"]))
        self.assertIn("19 cases in 4 processes: OK", result.stderr)

    def test_fewer_cases_than_workers(self) -> None:
        result, ran = self.run_file(self.cases(2))
        self.assertEqual((result.returncode, ran), (0, ["A.test_0", "A.test_1"]))

    def test_one_failing_case_fails_the_file_and_is_shown(self) -> None:
        result, ran = self.run_file(
            self.cases(6) + "    def test_bad(self): self.note(); self.fail('the reason')\n")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(len(ran), 7)
        self.assertIn("the reason", result.stderr)

    def test_a_worker_killed_by_a_signal_fails_the_file(self) -> None:
        result, _ = self.run_file(self.cases(6) + "    def test_k(self): os.kill(os.getpid(), 9)\n")
        self.assertEqual(result.returncode, 1)
        self.assertIn("ran -1 of", result.stderr)

    def test_a_worker_that_exits_0_early_fails_the_file(self) -> None:
        result, _ = self.run_file(self.cases(6) + "    def test_x(self): os._exit(0)\n")
        self.assertEqual(result.returncode, 1)
        self.assertIn("worker exited 0 and ran -1 of", result.stderr)

    def test_a_file_without_cases_fails(self) -> None:
        result, _ = self.run_file("")
        self.assertEqual(result.returncode, 1)
        self.assertIn("no test cases found", result.stderr)

    def test_a_named_case_runs_alone(self) -> None:
        result, ran = self.run_file(self.cases(5), "A.test_3")
        self.assertEqual((result.returncode, ran), (0, ["A.test_3"]))


if __name__ == "__main__":
    unittest.main()
