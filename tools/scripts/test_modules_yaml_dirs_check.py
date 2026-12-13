#!/usr/bin/env python3
"""Tests for modules_yaml_dirs_check.py."""
from __future__ import annotations

import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import modules_yaml_dirs_check as check  # noqa: E402

MODULES = """modules:
  - name: runtime
    status: stable
    dependencies: []

  - name: pulp-native
    path: integrations/pulp-native
    status: experimental
    dependencies: [runtime]
"""


class ModulesYamlDirsCheck(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / "core" / "runtime").mkdir(parents=True)
        (self.root / "integrations" / "pulp-native").mkdir(parents=True)
        self.modules = self.root / "modules.yaml"

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def run_check(self, text: str) -> tuple[int, list[str]]:
        self.modules.write_text(text, encoding="utf-8")
        reference = self.root / "docs" / "reference" / "modules.md"
        reference.parent.mkdir(parents=True, exist_ok=True)
        reference.write_text("short\n", encoding="utf-8")
        entries = check.read_entries(text)
        with self.tight():
            rc = check.main(["--root", str(self.root), "--modules", str(self.modules)])
        return rc, check.problems(self.root, entries)

    def test_core_and_integrations_entries_pass(self) -> None:
        rc, found = self.run_check(MODULES)
        self.assertEqual(found, [])
        self.assertEqual(rc, 0)

    def test_path_is_read_from_its_own_entry(self) -> None:
        self.assertEqual(
            check.read_entries(MODULES), [("runtime", None), ("pulp-native", "integrations/pulp-native")]
        )

    def test_missing_integrations_package_fails(self) -> None:
        rc, found = self.run_check(MODULES.replace("integrations/pulp-native", "integrations/rmlui-native"))
        self.assertEqual(rc, 1)
        self.assertEqual(found, ["modules.yaml lists 'pulp-native' but integrations/rmlui-native/ does not exist"])

    def test_entry_without_path_still_needs_core(self) -> None:
        # Control: dropping the path sends the package back to core/<name>,
        # which does not exist, so the integrations directory alone does not pass.
        rc, found = self.run_check(MODULES.replace("    path: integrations/pulp-native\n", ""))
        self.assertEqual(rc, 1)
        self.assertEqual(found, ["modules.yaml lists 'pulp-native' but core/pulp-native/ does not exist"])

    def test_path_outside_the_repository_is_refused(self) -> None:
        for bad in ("../elsewhere", "/abs/path", "docs/status"):
            with self.subTest(path=bad):
                rc, found = self.run_check(MODULES.replace("integrations/pulp-native", bad))
                self.assertEqual(rc, 1)
                self.assertEqual(len(found), 1)
                self.assertIn(f"path '{bad}'", found[0])

    def test_no_entries_is_an_error(self) -> None:
        self.modules.write_text("modules: []\n", encoding="utf-8")
        self.assertEqual(check.main(["--root", str(self.root), "--modules", str(self.modules)]), 1)

    def tight(self):
        """Ceilings of 400, as a reformatted manifest would carry."""
        return mock.patch.dict(check.LINE_CEILINGS, {k: 400 for k in check.LINE_CEILINGS})

    def test_the_manifests_in_the_repository_stay_within_their_ceilings(self) -> None:
        repo = Path(__file__).resolve().parents[2]
        for label in check.LINE_CEILINGS:
            if not (repo / label).is_file():
                # An isolated input-record run carries only the declared inputs
                # (prose under docs/ is not one); the full checkout runs this.
                continue
            self.assertEqual(check.long_lines(repo / label, label), [], label)

    def test_line_longer_than_the_ceiling_fails_and_at_it_passes(self) -> None:
        reference = self.root / "modules.md"
        reference.write_text("x" * 50 + "\n", encoding="utf-8")
        self.assertEqual(check.long_lines(reference, "docs/reference/modules.md", 50), [])
        self.assertEqual(len(check.long_lines(reference, "docs/reference/modules.md", 49)), 1)

    def run_with_reference(self, text: str) -> tuple[int, list[str]]:
        reference = self.root / "modules.md"
        reference.write_text(text, encoding="utf-8")
        self.modules.write_text(MODULES, encoding="utf-8")
        argv = ["--root", str(self.root), "--modules", str(self.modules), "--reference", str(reference)]
        with self.tight():
            return check.main(argv), check.long_lines(reference, "docs/reference/modules.md")

    def test_one_component_per_line_passes(self) -> None:
        text = "\n".join(f"`Component{i}` does one thing." for i in range(200)) + "\n"
        rc, found = self.run_with_reference(text)
        self.assertEqual((rc, found), (0, []))

    def test_run_on_paragraph_fails(self) -> None:
        # Control for the test above: the same sentences joined on one line.
        text = " ".join(f"`Component{i}` does one thing." for i in range(200)) + "\n"
        rc, found = self.run_with_reference(text)
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 1)
        self.assertIn("docs/reference/modules.md:1 is", found[0])

    def test_table_row_has_its_own_larger_limit(self) -> None:
        head = "| Feature | Note |\n|---|---|\n"
        row = "| Feature | `f.hpp` | " + "x" * 600 + " |\n"
        self.assertEqual(self.run_with_reference(head + row), (0, []))
        rc, found = self.run_with_reference(head + "| Feature | `f.hpp` | " + "x" * 1200 + " |\n")
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 1)

    def test_pipe_line_that_is_not_a_table_row_gets_the_plain_ceiling(self) -> None:
        rc, found = self.run_with_reference("| not a row, no closing pipe " + "x" * 600 + "\n")
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 1)

    def test_pipe_bounded_prose_without_a_table_gets_the_plain_ceiling(self) -> None:
        rc, found = self.run_with_reference("| " + "x" * 600 + " |\n")
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 1)

    def test_pipe_line_inside_a_code_fence_gets_the_plain_ceiling(self) -> None:
        rc, found = self.run_with_reference("```\n| " + "x" * 600 + " |\n```\n")
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 1)

    def test_mixed_fence_markers_do_not_end_a_fence_early(self) -> None:
        text = "```\n~~~\n|---|\n| " + "x" * 600 + " |\n```\n"
        rc, found = self.run_with_reference(text)
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 1)

    def test_longer_fence_is_not_closed_by_a_shorter_one(self) -> None:
        text = "````\n```\n|---|\n| " + "x" * 600 + " |\n````\n"
        rc, found = self.run_with_reference(text)
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 1)

    def test_delimiter_without_a_header_is_not_a_table(self) -> None:
        rc, found = self.run_with_reference("plain prose\n|---|\n| " + "x" * 600 + " |\n")
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 1)

    def test_text_after_a_fence_marker_does_not_close_the_fence(self) -> None:
        text = "```\n```not-close\n| a |\n|---|\n| " + "x" * 600 + " |\n```\n"
        rc, found = self.run_with_reference(text)
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 1)

    def test_missing_reference_manifest_fails(self) -> None:
        self.modules.write_text(MODULES, encoding="utf-8")
        missing = self.root / "nope.md"
        argv = ["--root", str(self.root), "--modules", str(self.modules), "--reference", str(missing)]
        with self.tight():
            self.assertEqual(check.main(argv), 1)

    def test_long_yaml_summary_fails(self) -> None:
        rc, found = self.run_check(MODULES.replace("status: stable", "summary: " + "word " * 100 + "\n    status: stable"))
        self.assertEqual(rc, 1)
        self.assertEqual(len(found), 0)

    def test_components_list_passes(self) -> None:
        items = "".join(f"      - component {i}\n" for i in range(200))
        rc, found = self.run_check(MODULES.replace("status: stable", "components:\n" + items + "    status: stable"))
        self.assertEqual((rc, found), (0, []))


if __name__ == "__main__":
    unittest.main()
