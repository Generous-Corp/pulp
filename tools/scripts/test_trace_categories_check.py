#!/usr/bin/env python3
"""Tests for trace_categories_check.py, including the shipped Pulp header."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import trace_categories_check as tcc  # noqa: E402

REPO = Path(__file__).resolve().parents[2]


def header(*names: str, description: bool = True) -> str:
    entries = ",\n".join(
        f'    perfetto::Category("{n}")' + ('.SetDescription("x")' if description else "")
        for n in names)
    return f"#pragma once\nPERFETTO_DEFINE_CATEGORIES(\n{entries});\n"


class Categories(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)

    def write(self, name: str, text: str) -> str:
        path = Path(self.dir.name) / name
        path.write_text(text, encoding="utf-8")
        return str(path)

    def run_check(self, pulp: str, vellum: str) -> int:
        return tcc.main(["x", self.write("pulp.hpp", pulp), self.write("vellum.hpp", vellum)])

    def test_identical_lists_pass(self):
        self.assertEqual(self.run_check(header("dsp", "render"), header("dsp", "render", description=False)), 0)

    def test_a_reordered_list_fails(self):
        self.assertEqual(self.run_check(header("dsp", "render"), header("render", "dsp")), 1)

    def test_a_subset_fails_either_way(self):
        self.assertEqual(self.run_check(header("dsp"), header("dsp", "render")), 1)
        self.assertEqual(self.run_check(header("dsp", "render"), header("dsp")), 1)

    def test_a_renamed_category_fails(self):
        self.assertEqual(self.run_check(header("dsp", "render"), header("dsp", "paint")), 1)

    def test_a_header_without_one_block_is_an_error(self):
        self.assertEqual(self.run_check("#pragma once\n", header("dsp")), 2)
        self.assertEqual(self.run_check(header("dsp") + header("dsp"), header("dsp")), 2)
        self.assertEqual(self.run_check("PERFETTO_DEFINE_CATEGORIES();\n", header("dsp")), 2)

    def test_a_missing_file_is_an_error(self):
        self.assertEqual(tcc.main(["x", str(Path(self.dir.name) / "absent.hpp"),
                                   self.write("v.hpp", header("dsp"))]), 2)

    def test_the_shipped_pulp_header_parses(self):
        text = (REPO / "core/runtime/include/pulp/runtime/trace.hpp").read_text(encoding="utf-8")
        names = tcc.categories(text, "trace.hpp")
        self.assertIn("lifecycle", names)
        self.assertEqual(len(names), len(set(names)))


if __name__ == "__main__":
    unittest.main()
