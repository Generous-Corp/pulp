"""Tests for the Skia release notes command."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "tools/scripts/skia_release_notes.py"
FIXTURE = Path(__file__).resolve().parents[2] / "tools/scripts/fixtures/skia_release_notes.fixture"


def run_notes(old, target, path=FIXTURE):
    return subprocess.run(
        [sys.executable, str(SCRIPT), "--from", str(old), "--to", str(target),
         "--file", str(path)],
        capture_output=True, encoding="utf-8", check=False,
        env={**os.environ, "PYTHONIOENCODING": "utf-8"},
    )


class SkiaReleaseNotesTest(unittest.TestCase):
    def test_prints_notes_in_upstream_order_with_empty_milestone(self):
        result = run_notes(155, 158)
        self.assertEqual(result.returncode, 0, result.stderr)
        notes = FIXTURE.read_text(encoding="utf-8").split("\n\n", 2)[2]
        self.assertEqual(result.stdout.strip(), notes.strip())

    def test_excludes_old_pin_and_older_milestones(self):
        result = run_notes(157, 158)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Milestone 158", result.stdout)
        self.assertNotIn("Milestone 157", result.stdout)
        self.assertNotIn("Milestone 156", result.stdout)

    def test_preserves_unicode_notes(self):
        content = "Milestone 158\n-------------\n  * Support Δ in labels.\n"
        with tempfile.TemporaryDirectory() as directory:
            notes = Path(directory) / "notes.md"
            notes.write_text(content, encoding="utf-8")
            result = run_notes(157, 158, notes)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, content)

    def test_rejects_missing_milestone_without_partial_output(self):
        result = run_notes(154, 158)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing milestone 155", result.stderr)
        self.assertEqual(result.stdout, "")

    def test_rejects_duplicate_milestone(self):
        with tempfile.TemporaryDirectory() as directory:
            notes = Path(directory) / "notes.md"
            notes.write_text("Milestone 158\n-------------\n\n"
                             "Milestone 158\n-------------\n", encoding="utf-8")
            result = run_notes(157, 158, notes)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("duplicate milestone 158", result.stderr)

    def test_rejects_reversed_range(self):
        result = run_notes(158, 157)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--from must be lower than --to", result.stderr)


if __name__ == "__main__":
    unittest.main()
