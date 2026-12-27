#!/usr/bin/env python3
"""Tests for the nightly's split of the ctest suite across runners."""
from __future__ import annotations

import contextlib
import io
import json
import pathlib
import random
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import nightly_shard  # noqa: E402

NAMES = [f"case {i}, [tag] ~\u00fc" for i in range(400)]


def listing(names: list[str], seed: int) -> str:
    """`ctest -N` output for one build, in that build's own random order."""
    order = list(names)
    random.Random(seed).shuffle(order)
    lines = [f"  Test {'#' + str(i):>4}: {name}" for i, name in enumerate(order, start=1)]
    return "Test project /build\n" + "\n".join(lines) + f"\n\nTotal Tests: {len(order)}\n"


def inventories(names_1: list[str], names_2: list[str]) -> list[dict]:
    return [nightly_shard.select(listing(names_1, 1), 1, 2)[1],
            nightly_shard.select(listing(names_2, 2), 2, 2)[1]]


class SplitTests(unittest.TestCase):
    def test_builds_that_number_the_tests_differently_still_cover_every_test_once(self):
        first, second = inventories(NAMES, NAMES)
        picked = [*first["picked"].values(), *second["picked"].values()]
        self.assertEqual(sorted(picked), sorted(NAMES))
        self.assertEqual(nightly_shard.coverage_problems([first, second], 2), [])
        # Neither shard gets much more than its half.
        self.assertGreater(min(len(first["picked"]), len(second["picked"])), 150)

    def test_control_a_split_by_number_misses_and_repeats_tests(self):
        """The old split, `-I k,,2`, on the same two builds: the check refuses it."""
        broken = []
        for shard in (1, 2):
            tests = nightly_shard.parse_listing(listing(NAMES, shard))
            broken.append({"shard": shard, "shards": 2, "tests": sorted(tests.values()),
                           "picked": {str(n): name for n, name in tests.items() if n % 2 == shard % 2}})
        problems = "; ".join(nightly_shard.coverage_problems(broken, 2))
        self.assertIn("picked by no shard", problems)
        self.assertIn("picked by more than one shard", problems)

    def test_a_test_only_one_build_has_is_refused_when_the_other_shard_owns_it(self):
        extra = next(f"extra {i}" for i in range(99) if nightly_shard.shard_of(f"extra {i}", 2) == 2)
        problems = nightly_shard.coverage_problems(inventories([*NAMES, extra], NAMES), 2)
        self.assertEqual(problems, [f"1 test(s) picked by no shard: {extra}"])

    def test_a_test_picked_twice_is_refused(self):
        first, second = inventories(NAMES, NAMES)
        name = next(iter(first["picked"].values()))
        second["picked"]["9999"] = name
        self.assertEqual(nightly_shard.coverage_problems([first, second], 2),
                         [f"1 test(s) picked by more than one shard: {name}"])

    def test_a_missing_or_repeated_shard_is_refused(self):
        first, second = inventories(NAMES, NAMES)
        self.assertIn("expected the lists of shards 1 to 2, found [1]",
                      nightly_shard.coverage_problems([first], 2)[0])
        self.assertTrue(nightly_shard.coverage_problems([second, second], 2))
        self.assertTrue(nightly_shard.coverage_problems([], 2))

    def test_a_listing_that_was_cut_short_is_refused(self):
        text = listing(NAMES, 1)
        for broken in ("", text.replace("Total Tests: 400", ""), text.replace("Total Tests: 400", "Total Tests: 401")):
            with self.assertRaises(nightly_shard.SplitError):
                nightly_shard.select(broken, 1, 2)

    def test_a_disabled_test_keeps_its_plain_name(self):
        text = "  Test #1: alpha (Disabled)\n  Test #2: beta\n\nTotal Tests: 2\n"
        self.assertEqual(nightly_shard.parse_listing(text), {1: "alpha", 2: "beta"})

    def test_a_picked_test_without_a_result_is_reported(self):
        inventory = {"picked": {"1": "alpha", "3": "gamma"}}
        self.assertEqual(nightly_shard.not_run(inventory, ["alpha"]), ["gamma"])


class CommandTests(unittest.TestCase):
    def run_main(self, *args: str, stdin: str = "") -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), mock.patch.object(sys, "stdin", io.StringIO(stdin)):
            code = nightly_shard.main(list(args))
        return code, out.getvalue()

    def test_covered_exit_codes_and_one_line_reasons(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = pathlib.Path(temporary)
            paths = []
            for shard, inventory in enumerate(inventories(NAMES, NAMES), start=1):
                path = root / f"{shard}.json"
                path.write_text(json.dumps(inventory), encoding="utf-8")
                paths.append(str(path))
            self.assertEqual(self.run_main("covered", "--of", "2", *paths)[0], 0)
            self.assertEqual(self.run_main("covered", "--of", "3", *paths)[0], 1)
            self.assertEqual(self.run_main("covered", "--of", "2", paths[0], str(root / "none.json"))[0], 1)
            (root / "1.json").write_text("{}", encoding="utf-8")
            code, text = self.run_main("covered", "--of", "2", *paths)
            self.assertEqual((code, text.count("\n")), (1, 1))

    @unittest.skipIf(shutil.which("cmake") is None or shutil.which("ctest") is None, "needs cmake and ctest")
    def test_ctest_runs_exactly_the_index(self):
        """ctest itself reads the index: every pick, the last one included, and
        nothing else but the fixture a pick needs."""
        with tempfile.TemporaryDirectory() as temporary:
            root = pathlib.Path(temporary)
            (root / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\nproject(split NONE)\nenable_testing()\n"
                "foreach(i RANGE 1 30)\n"
                '  add_test(NAME "case ${i}, [tag]" COMMAND ${CMAKE_COMMAND} -E true)\n'
                "endforeach()\n", encoding="utf-8")
            subprocess.run(["cmake", "-S", str(root), "-B", str(root / "b")], check=True, capture_output=True)

            def ctest(*args: str) -> str:
                return subprocess.run(["ctest", "--test-dir", str(root / "b"), *args],
                                      check=True, capture_output=True, encoding="utf-8").stdout

            index, inventory = root / "index.txt", root / "inventory.json"
            seen = []
            for shard in ("1", "2"):
                code, _ = self.run_main("select", "--shard", shard, "--of", "2", "--index", str(index),
                                        "--inventory", str(inventory), stdin=ctest("-N"))
                self.assertEqual(code, 0)
                junit = root / f"junit-{shard}.xml"
                ctest("-I", str(index), "--output-junit", str(junit))
                self.assertEqual(self.run_main("ran", "--inventory", str(inventory), "--junit", str(junit))[0], 0)
                seen += [case.name for case in nightly_shard.read_junit(str(junit))]
                junit.write_text("<testsuite tests='1'>", encoding="utf-8")
                self.assertEqual(self.run_main("ran", "--inventory", str(inventory), "--junit", str(junit))[0], 1)
            self.assertEqual(sorted(seen), sorted(f"case {i}, [tag]" for i in range(1, 31)))


if __name__ == "__main__":
    unittest.main()
