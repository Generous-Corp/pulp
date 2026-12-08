#!/usr/bin/env python3
"""Check workflow object-ID predicates accept only complete object IDs.

Each test extracts the predicate text from the workflow itself and runs it
with the same tool the workflow uses (grep -E or sed -E), so a regression in
the workflow's anchors or alternation fails here.
"""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).parents[2]
WORKFLOW = ROOT / ".github/workflows/review-verdict.yml"
PARENT_READER_WORKFLOWS = (
    ROOT / ".github/workflows/build.yml",
    ROOT / ".github/workflows/wclap-cloudflare.yml",
)


def workflow_verdict_pattern() -> str:
    workflow = WORKFLOW.read_text(encoding="utf-8")
    found = re.findall(r"grep -Eq '(\^review-verdict: [^']*)'", workflow)
    if len(found) != 1:
        raise AssertionError(f"expected one review-verdict grep predicate, found {found}")
    return found[0]


def workflow_grep_matches(pattern: str, line: str) -> bool:
    done = subprocess.run(["grep", "-Eq", pattern], input=line + "\n",
                          text=True, encoding="utf-8", capture_output=True, check=False)
    if done.returncode not in (0, 1):
        raise AssertionError(done.stderr)
    return done.returncode == 0


def parent_reader_scripts() -> list[tuple[str, str]]:
    """(sed flags, script) for each generated-bump parent reader, as written."""
    scripts: list[tuple[str, str]] = []
    for workflow in PARENT_READER_WORKFLOWS:
        scripts += re.findall(r"sed (-nE|-n) '(s/\^parent [^']*)'",
                              workflow.read_text(encoding="utf-8"))
    return scripts


class ReviewVerdictWorkflowShaTests(unittest.TestCase):
    def test_workflow_pattern_matches_complete_sha1_and_sha256_ids(self):
        pattern = workflow_verdict_pattern()
        for length in (40, 64):
            self.assertTrue(workflow_grep_matches(
                pattern, f"review-verdict: success on {'a' * length}"))

    def test_workflow_pattern_rejects_short_sha256_ids(self):
        # 13441-r6-f2: exercise the workflow's own predicate, not a copy.
        pattern = workflow_verdict_pattern()
        full_head = "a" * 64
        for length in [39, *range(41, 64), 65]:
            with self.subTest(length=length):
                self.assertFalse(workflow_grep_matches(
                    pattern, f"review-verdict: success on {'a' * length}"))
        for line in (f"review-verdict: success on {full_head[:40]}...",
                     f"xreview-verdict: success on {'a' * 40}",
                     f"review-verdict: success on {'A' * 40}"):
            self.assertFalse(workflow_grep_matches(pattern, line), line)


@unittest.skipUnless(shutil.which("git") and shutil.which("sed"), "git and sed are required")
class GeneratedBumpParentReaderTests(unittest.TestCase):
    def test_parent_readers_read_both_parents_of_a_sha256_merge(self):
        # 13441-r6-f1: the generated-bump fast path reads merge-group parents
        # from `git cat-file -p`; a SHA-256 merge group must yield its parents.
        scripts = parent_reader_scripts()
        self.assertEqual(len(scripts), 6, scripts)
        for object_format, width in (("sha1", 40), ("sha256", 64)):
            with tempfile.TemporaryDirectory() as temporary:
                def git(*args: str) -> str:
                    return subprocess.run(
                        ["git", "-C", temporary, "-c", "user.name=t", "-c",
                         "user.email=t@t", "-c", "commit.gpgsign=false", *args],
                        check=True, capture_output=True, text=True, encoding="utf-8").stdout.strip()
                git("init", "-q", "-b", "main", f"--object-format={object_format}")
                git("commit", "-q", "--allow-empty", "-m", "base")
                base = git("rev-parse", "HEAD")
                git("checkout", "-q", "-b", "side")
                git("commit", "-q", "--allow-empty", "-m", "side")
                side = git("rev-parse", "HEAD")
                git("checkout", "-q", "main")
                git("commit", "-q", "--allow-empty", "-m", "main")
                first = git("rev-parse", "HEAD")
                git("merge", "-q", "--no-ff", "-m", "group", "side")
                body = git("cat-file", "-p", "HEAD") + "\n"
                self.assertEqual(len(first), width)
                for flags, script in scripts:
                    with self.subTest(object_format=object_format, script=script):
                        read = subprocess.run(["sed", flags, script], input=body,
                                              text=True, encoding="utf-8", capture_output=True, check=True)
                        self.assertEqual(read.stdout.split(), [first, side])
                self.assertNotEqual(base, first)


if __name__ == "__main__":
    unittest.main(verbosity=2)
