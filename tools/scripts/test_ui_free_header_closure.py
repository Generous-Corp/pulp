#!/usr/bin/env python3
"""Tests for ui_free_header_closure.py: the closure comes from the real
preprocessor, so the conditional forms and include spellings a hand-written
scan gets wrong are read as a build reads them, and a check that cannot run
gives no verdict."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import ui_free_header_closure as closure  # noqa: E402

SCRIPT = HERE / "ui_free_header_closure.py"
def find_compiler() -> str | None:
    """PULP_TEST_CXX when it names a compiler that exists, else c++/clang++."""
    named = os.environ.get("PULP_TEST_CXX", "")
    for candidate in (named, "c++", "clang++"):
        if candidate and (shutil.which(candidate) or os.path.isfile(candidate)):
            return candidate
    return None


COMPILER = find_compiler()


def sysroot_flags() -> list[str]:
    if sys.platform != "darwin":
        return []
    try:
        sdk = subprocess.run(["xcrun", "--show-sdk-path"], capture_output=True, text=True,
                             encoding="utf-8", check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return []
    return [f"--flag=-isysroot", f"--flag={sdk}"] if sdk else []


class ParseTests(unittest.TestCase):
    def test_dependencies_reads_continued_and_escaped_rules(self) -> None:
        rule = "x: /a/shell.hpp \\\n  /a/with\\ space.hpp pulp/view/missing.hpp\n"
        self.assertEqual(closure.dependencies(rule),
                         ["/a/shell.hpp", "/a/with space.hpp", "pulp/view/missing.hpp"])

    def test_classify_by_include_root_and_written_name(self) -> None:
        self.assertEqual(closure.classify("pulp/canvas/c.hpp", []), "pulp/canvas/c.hpp")
        self.assertEqual(closure.classify("vellum/view/v.hpp", []), "vellum/view/v.hpp")
        self.assertIsNone(closure.classify("pulp/format/f.hpp", []))


@unittest.skipIf(COMPILER is None, "no C++ compiler on PATH or in PULP_TEST_CXX")
class ClosureTests(unittest.TestCase):
    def tree(self, files: dict[str, str]) -> Path:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        for rel, text in files.items():
            path = root / "include" / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        return root

    def run_check(self, root: Path, header: str, compiler: str | None = None,
                  extra: list[str] | None = None):
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--compiler", compiler or COMPILER,
             "--header", str(root / "include" / header),
             "--include-dir", str(root / "include"), *sysroot_flags(), *(extra or [])],
            capture_output=True, text=True, encoding="utf-8", check=False)

    def ui_tree(self, shell: str, extra: dict[str, str] | None = None) -> Path:
        # The macro defaults to 1 as pulp/format/legacy_view.hpp does, so only
        # the check's own -DPULP_FORMAT_LEGACY_VIEW=0 turns the legacy view off.
        files = {
            "pulp/format/shell.hpp": "#ifndef PULP_FORMAT_LEGACY_VIEW\n"
                                     "#define PULP_FORMAT_LEGACY_VIEW 1\n#endif\n" + shell,
            "pulp/view/view.hpp": "#pragma once\n",
            "pulp/canvas/canvas.hpp": "#pragma once\n",
        }
        files.update(extra or {})
        return self.tree(files)

    def test_legacy_block_is_out_of_the_closure(self) -> None:
        root = self.ui_tree("#if PULP_FORMAT_LEGACY_VIEW\n#include <pulp/view/view.hpp>\n#endif\n")
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_forbidden_include_after_commented_compound_condition(self) -> None:
        # Negative control: the first condition is false (its && clause), so
        # the final #else is reachable. A scan that let the comment swallow
        # "&& defined(NEVER_SET)" read the condition as true and dropped it.
        root = self.ui_tree(
            "#if !PULP_FORMAT_LEGACY_VIEW /* macro 0 */ && defined(NEVER_SET)\n"
            "#include <pulp/format/core.hpp>\n"
            "#else\n"
            "#include <pulp/canvas/canvas.hpp>\n"
            "#endif\n", {"pulp/format/core.hpp": "#pragma once\n"})
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/canvas/canvas.hpp", result.stderr)

    def test_forbidden_include_under_elifndef(self) -> None:
        # Negative control: #elifndef (C++23) after a false legacy branch is
        # taken; a scan that did not know the directive left its include
        # inside the dropped legacy branch.
        root = self.ui_tree(
            "#if PULP_FORMAT_LEGACY_VIEW\n"
            "#include <pulp/view/view.hpp>\n"
            "#elifndef NEVER_SET\n"
            "#include <pulp/canvas/canvas.hpp>\n"
            "#endif\n")
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/canvas/canvas.hpp", result.stderr)
        self.assertNotIn("pulp/view/view.hpp", result.stderr)

    def test_quoted_local_intermediate_header_is_followed(self) -> None:
        # A quoted include without the pulp/ prefix, resolved beside the
        # including header, that pulls in a view header.
        root = self.ui_tree('#include "detail/helper.hpp"\n', {
            "pulp/format/detail/helper.hpp": "#include <pulp/view/view.hpp>\n",
        })
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/view/view.hpp", result.stderr)

    def test_unresolved_include_is_inconclusive_and_named(self) -> None:
        # The graph behind an include the search path cannot resolve was never
        # read, so the check gives no verdict rather than a clean one.
        root = self.tree({"pulp/format/shell.hpp": "#include <pulp/format/not_there.hpp>\n"})
        result = self.run_check(root, "pulp/format/shell.hpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("pulp/format/not_there.hpp", result.stderr)
        self.assertNotIn("ok:", result.stdout)

    def test_ui_header_through_an_isystem_directory_is_caught(self) -> None:
        # A header found through a system include directory is in the closure
        # too (-M, not -MM), and is classified by its path.
        root = self.tree({"pulp/format/shell.hpp": "#include <pulp/view/view.hpp>\n"})
        system = root / "sysinc" / "pulp" / "view"
        system.mkdir(parents=True)
        (system / "view.hpp").write_text("#pragma once\n", encoding="utf-8")
        result = self.run_check(root, "pulp/format/shell.hpp",
                                extra=["--flag=-isystem", f"--flag={root / 'sysinc'}"])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/view/view.hpp", result.stderr)

    def test_missing_header_gives_no_verdict(self) -> None:
        root = self.tree({"pulp/format/other.hpp": "#pragma once\n"})
        result = self.run_check(root, "pulp/format/absent.hpp")
        self.assertEqual(result.returncode, 2)
        self.assertIn("absent.hpp", result.stderr)
        self.assertNotIn("ok:", result.stdout)

    def test_missing_compiler_gives_no_verdict(self) -> None:
        root = self.ui_tree("#pragma once\n")
        result = self.run_check(root, "pulp/format/shell.hpp", "no-such-compiler-xyz")
        self.assertEqual(result.returncode, 2)
        self.assertIn("no-such-compiler-xyz", result.stderr)
        self.assertNotIn("ok:", result.stdout)


if __name__ == "__main__":
    unittest.main()
