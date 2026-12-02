#!/usr/bin/env python3
"""Tests for format_header_view_boundary.py: a header the walk cannot read
leaves no verdict, rather than an empty closure that reads as clean."""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import format_header_view_boundary as boundary  # noqa: E402

SCRIPT = HERE / "format_header_view_boundary.py"


class UnreadableHeaderTests(unittest.TestCase):
    def test_walker_raises_on_an_unreadable_file(self) -> None:
        walk = boundary.build_walker([], ".")
        with self.assertRaises(boundary.WalkError):
            walk("/nonexistent/pulp/format/absent.hpp")

    @unittest.skipIf(os.name == "nt" or (hasattr(os, "geteuid") and os.geteuid() == 0),
                     "permission bits do not stop this user")
    def test_unreadable_header_is_inconclusive_and_named(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        include = root / "core" / "format" / "include" / "pulp" / "format"
        include.mkdir(parents=True)
        (include / "view_bridge.hpp").write_text("#include <pulp/view/view.hpp>\n", encoding="utf-8")
        locked = include / "locked.hpp"
        locked.write_text("#pragma once\n", encoding="utf-8")
        locked.chmod(0)
        self.addCleanup(lambda: locked.chmod(0o600))
        result = subprocess.run([sys.executable, str(SCRIPT), "--repo", str(root)],
                                capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("locked.hpp", result.stderr)

    def test_list_headers_reports_a_directory_it_cannot_list(self) -> None:
        headers, errors = boundary.list_headers("/nonexistent/core/format/include")
        self.assertEqual(headers, [])
        self.assertEqual(len(errors), 1)

    @unittest.skipIf(os.name == "nt" or (hasattr(os, "geteuid") and os.geteuid() == 0),
                     "permission bits do not stop this user")
    def test_unlistable_subdirectory_is_inconclusive_and_named(self) -> None:
        # The readable headers alone pass every check: each declared view
        # header reaches pulp/view and the rest are view-free (the first run
        # below shows it). Only the hidden directory, whose headers the walk
        # never saw, makes the result incomplete.
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        base = root / "core" / "format" / "include"
        include = base / "pulp" / "format"
        hidden = include / "hidden"
        hidden.mkdir(parents=True)
        (hidden / "inner.hpp").write_text("#pragma once\n", encoding="utf-8")
        (include / "plain.hpp").write_text("#pragma once\n", encoding="utf-8")
        for rel in boundary.VIEW_HEADERS:
            path = base / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#include <pulp/view/view.hpp>\n", encoding="utf-8")
        clean = subprocess.run([sys.executable, str(SCRIPT), "--repo", str(root)],
                               capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(clean.returncode, 0, clean.stdout + clean.stderr)
        hidden.chmod(0)
        self.addCleanup(lambda: hidden.chmod(0o700))
        result = subprocess.run([sys.executable, str(SCRIPT), "--repo", str(root)],
                                capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("hidden", result.stderr)
        self.assertIn("INCONCLUSIVE", result.stderr)


if __name__ == "__main__":
    unittest.main()
