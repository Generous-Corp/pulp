#!/usr/bin/env python3
"""Tests for check_tests_all_built.py."""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import check_tests_all_built as check  # noqa: E402

SCRIPT = HERE / "check_tests_all_built.py"
SELF = {"name": "tests-all-built", "command": ["python3", "check"]}


def run(tests: list[dict], excluded: list[str],
        discovered: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    """`discovered` maps a case name to the add_test argument text that follows
    it in a *_tests.cmake file (the executable, as CMake spells it)."""
    with tempfile.TemporaryDirectory() as temp:
        for case, exe in (discovered or {}).items():
            tests_file = Path(temp) / "test" / "discovered-0a1b2c3_tests.cmake"
            tests_file.parent.mkdir(parents=True, exist_ok=True)
            with tests_file.open("a", encoding="utf-8") as out:
                out.write(f"add_test( [==[{case}]==] {exe} [==[{case}]==]  )\n")
        listing = Path(temp) / "listing.json"
        listing.write_text(json.dumps({"tests": tests}), encoding="utf-8")
        ex = Path(temp) / "excluded.txt"
        ex.write_text("\n".join(excluded) + "\n", encoding="utf-8")
        return subprocess.run([sys.executable, str(SCRIPT), "--build-dir", temp,
                               "--excluded", str(ex), "--listing", str(listing)],
                              capture_output=True, text=True, encoding="utf-8", check=False)


class CheckTests(unittest.TestCase):
    def test_all_runnable_passes(self) -> None:
        result = run([SELF, {"name": "kept", "command": ["/bin/kept"]}], [])
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_never_built_target_fails_and_is_named(self) -> None:
        result = run([SELF, {"name": "pulp-test-broken_NOT_BUILT-0123abcd"}], [])
        self.assertEqual(result.returncode, 1)
        self.assertIn("pulp-test-broken (never built)", result.stderr)
        # A focused build leaves targets unbuilt too; the message says how to tell.
        self.assertIn("1 registered tests have no executable", result.stderr)
        self.assertIn("run `pulp build --all` first", result.stderr)

    def test_stale_discovered_case_fails_and_is_named(self) -> None:
        # Cases discovered from an earlier build keep their names when the
        # executable later fails to link; ctest gives them no command.
        result = run([SELF, {"name": "CLAP adapter publishes the runtime context"}], [])
        self.assertEqual(result.returncode, 1)
        self.assertIn("CLAP adapter publishes the runtime context (its executable is gone)",
                      result.stderr)

    def test_stale_case_names_its_target(self) -> None:
        result = run([SELF, {"name": "publishes the context"}], [],
                     {"publishes the context": "/b/test/pulp-test-clap-runtime-context"})
        self.assertEqual(result.returncode, 1)
        self.assertIn("publishes the context (pulp-test-clap-runtime-context's executable is gone)",
                      result.stderr)

    def test_stale_case_of_a_target_left_out_of_all_is_ignored(self) -> None:
        # Cases discovered from an earlier build of an EXCLUDE_FROM_ALL target
        # keep no command once its executable is gone; the exclusion covers
        # them through the *_tests.cmake file that names the executable.
        result = run([SELF, {"name": "optional case"}], ["pulp-test-optional"],
                     {"optional case": "/b/test/pulp-test-optional"})
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_target_left_out_of_all_is_ignored(self) -> None:
        result = run([SELF, {"name": "pulp-test-optional_NOT_BUILT-89abcdef"}],
                     ["pulp-test-optional"])
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_listing_without_this_check_gives_no_verdict(self) -> None:
        result = run([{"name": "kept", "command": ["/bin/kept"]}], [])
        self.assertEqual(result.returncode, 2)

    def test_bracket_quoted_executable_of_an_excluded_target_is_ignored(self) -> None:
        # catch_discover_tests writes an executable path with characters
        # outside [-./:a-zA-Z0-9_] as a bracket argument, quotes and all.
        result = run([SELF, {"name": "optional case"}], ["pulp-test-optional"],
                     {"optional case": "[==[/b dir/test/pulp-test-optional]==]"})
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_double_quoted_executable_is_unquoted(self) -> None:
        result = run([SELF, {"name": "quoted case"}], [],
                     {"quoted case": '"/b dir/test/pulp-test-quoted"'})
        self.assertEqual(result.returncode, 1)
        self.assertIn("quoted case (pulp-test-quoted's executable is gone)", result.stderr)

    def test_cmake_arguments_reads_every_form(self) -> None:
        self.assertEqual(
            check.cmake_arguments('[==[a b]==] /x/y "/q u/o\\"t" bare\\ word [[z]]'),
            ["a b", "/x/y", '/q u/o"t', "bare word", "z"])

    def test_add_test_calls_handle_a_paren_inside_a_bracket_name(self) -> None:
        text = ("add_test( [==[case (one)]==] [==[/p a/exe]==] [==[case (one)]==]  )\n"
                "add_test( simple /b/exe2 simple )\n")
        self.assertEqual(list(check.add_test_calls(text)),
                         [["case (one)", "/p a/exe", "case (one)"], ["simple", "/b/exe2", "simple"]])

    def test_missing_tests_sorts_and_dedupes(self) -> None:
        listing = {"tests": [{"name": "b_NOT_BUILT-1"}, {"name": "b_NOT_BUILT-2"},
                             {"name": "a_NOT_BUILT"}]}
        self.assertEqual(check.missing_tests(listing, set(), {}),
                         ["a (never built)", "b (never built)"])


if __name__ == "__main__":
    unittest.main()
