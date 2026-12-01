#!/usr/bin/env python3
"""Tests for format_header_view_boundary.py's --ui-free walk: which
conditional branches a PULP_FORMAT_LEGACY_VIEW=0 compile can reach, and that
a header the walk cannot read is a failure, not a pass."""

from __future__ import annotations

import os
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import format_header_view_boundary as boundary  # noqa: E402

SCRIPT = HERE / "format_header_view_boundary.py"


def live(text: str) -> list[str]:
    return [line.strip() for line in boundary.live_lines(text.strip().splitlines(), True)
            if line.strip().startswith("#include")]


class LiveLinesTests(unittest.TestCase):
    def test_legacy_block_is_dropped(self) -> None:
        self.assertEqual(live("""
#if PULP_FORMAT_LEGACY_VIEW
#include <pulp/view/view.hpp>
#endif
#include <pulp/format/processor.hpp>
"""), ["#include <pulp/format/processor.hpp>"])

    def test_negated_legacy_else_is_dropped(self) -> None:
        self.assertEqual(live("""
#if !PULP_FORMAT_LEGACY_VIEW
#include <pulp/format/a.hpp>
#else
#include <pulp/view/view.hpp>
#endif
"""), ["#include <pulp/format/a.hpp>"])

    def test_else_after_unknown_elif_is_kept(self) -> None:
        # Negative control: the forbidden include sits in the final #else after
        # an #elif whose condition the walk cannot decide, so a compile may
        # reach it and the walk must keep it.
        self.assertEqual(live("""
#if PULP_FORMAT_LEGACY_VIEW
#include <pulp/view/a.hpp>
#elif defined(SOMETHING_ELSE)
#include <pulp/format/b.hpp>
#else
#include <pulp/view/c.hpp>
#endif
"""), ["#include <pulp/format/b.hpp>", "#include <pulp/view/c.hpp>"])

    def test_else_after_a_certain_branch_is_dropped(self) -> None:
        self.assertEqual(live("""
#if defined(X)
#include <pulp/format/x.hpp>
#elif !PULP_FORMAT_LEGACY_VIEW
#include <pulp/format/y.hpp>
#else
#include <pulp/view/z.hpp>
#endif
"""), ["#include <pulp/format/x.hpp>", "#include <pulp/format/y.hpp>"])

    def test_unknown_conditionals_keep_every_branch(self) -> None:
        self.assertEqual(live("""
#ifdef A
#include <pulp/format/a.hpp>
#else
#include <pulp/format/b.hpp>
#endif
"""), ["#include <pulp/format/a.hpp>", "#include <pulp/format/b.hpp>"])


class UiFreeCommandTests(unittest.TestCase):
    def make_repo(self, header: str) -> Path:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        include = root / "core" / "format" / "include" / "pulp" / "format"
        include.mkdir(parents=True)
        (include / "shell.hpp").write_text(header, encoding="utf-8")
        (include / "core.hpp").write_text("#pragma once\n", encoding="utf-8")
        return root

    def run_ui_free(self, root: Path, header: str = "pulp/format/shell.hpp"):
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--repo", str(root), "--ui-free", header],
            capture_output=True, text=True, encoding="utf-8", check=False)

    def test_clean_header_passes(self) -> None:
        root = self.make_repo("#include <pulp/format/core.hpp>\n"
                              "#if PULP_FORMAT_LEGACY_VIEW\n#include <pulp/view/view.hpp>\n#endif\n")
        result = self.run_ui_free(root)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_forbidden_include_in_final_else_fails(self) -> None:
        root = self.make_repo("#if PULP_FORMAT_LEGACY_VIEW\n#elif defined(X)\n#else\n"
                              "#include <pulp/canvas/canvas.hpp>\n#endif\n")
        result = self.run_ui_free(root)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("pulp/canvas/canvas.hpp", result.stderr)

    def test_missing_header_fails_and_names_it(self) -> None:
        root = self.make_repo("#pragma once\n")
        result = self.run_ui_free(root, "pulp/format/absent.hpp")
        self.assertEqual(result.returncode, 2)
        self.assertIn("absent.hpp", result.stderr)

    @unittest.skipIf(os.name == "nt" or (hasattr(os, "geteuid") and os.geteuid() == 0),
                     "permission bits do not stop this user")
    def test_unreadable_included_header_fails_and_names_it(self) -> None:
        root = self.make_repo("#include <pulp/format/core.hpp>\n")
        core = root / "core" / "format" / "include" / "pulp" / "format" / "core.hpp"
        core.chmod(0)
        self.addCleanup(lambda: core.chmod(stat.S_IRUSR | stat.S_IWUSR))
        result = self.run_ui_free(root)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("core.hpp", result.stderr)
        self.assertNotIn("ok:", result.stdout)


if __name__ == "__main__":
    unittest.main()
