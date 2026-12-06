#!/usr/bin/env python3
"""Check the review-verdict workflow accepts only complete object IDs."""

from pathlib import Path
import re
import unittest


WORKFLOW = Path(__file__).parents[2] / ".github/workflows/review-verdict.yml"
PATTERN = re.compile(r"^review-verdict: (success|failure) on ([0-9a-f]{64}|[0-9a-f]{40})$")


class ReviewVerdictWorkflowShaTests(unittest.TestCase):
    def test_workflow_pattern_matches_complete_sha1_and_sha256_ids(self):
        workflow = WORKFLOW.read_text(encoding="utf-8")
        self.assertIn("[0-9a-f]{64}|[0-9a-f]{40}", workflow)
        for length in (40, 64):
            self.assertIsNotNone(PATTERN.fullmatch(f"review-verdict: success on {'a' * length}"))

    def test_workflow_pattern_rejects_short_sha256_ids(self):
        full_head = "a" * 64
        for length in range(41, 64):
            with self.subTest(length=length):
                self.assertIsNone(PATTERN.fullmatch(f"review-verdict: success on {full_head[:length]}"))
        self.assertIsNone(PATTERN.fullmatch(f"review-verdict: success on {full_head[:40]}..."))


if __name__ == "__main__":
    unittest.main(verbosity=2)
