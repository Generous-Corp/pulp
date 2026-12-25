#!/usr/bin/env python3
"""Fixture-repo tests for the pre-push merge-only classifier.

Each case builds a real repository whose `origin/main` moved after the branch
forked, then feeds Git's pushed-ref record to `prepush_merge_only_push.py`.
Exit 0 means the diff-coverage build may be skipped; exit 1 means it must run.

Positive control: the clean merge-only push must exit 0, so a classifier that
silently stopped matching fails here rather than passing as "always runs".
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/scripts/prepush_merge_only_push.py"
HOOK = ROOT / ".githooks/pre-push"
ZERO = "0" * 40


def run_git(repo: Path, *args: str, check: bool = True) -> str:
    env = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@e.x",
               GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@e.x",
               GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_SYSTEM="/dev/null")
    res = subprocess.run(["git", "-C", str(repo), *args], capture_output=True,
                         text=True, encoding="utf-8", env=env)
    if check and res.returncode != 0:
        raise RuntimeError(f"git {args} failed: {res.stderr}")
    return res.stdout.strip()


def commit(repo: Path, name: str, text: str, msg: str) -> str:
    (repo / name).write_text(text, encoding="utf-8")
    run_git(repo, "add", name)
    run_git(repo, "commit", "-q", "-m", msg)
    return run_git(repo, "rev-parse", "HEAD")


class MergeOnlyPush(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self._tmp.name)
        run_git(self.repo, "init", "-q", "-b", "main")
        commit(self.repo, "base.txt", "base\n", "base")
        run_git(self.repo, "checkout", "-q", "-b", "feature")
        self.remote_head = commit(self.repo, "feat.txt", "feat\n", "feature work")
        run_git(self.repo, "checkout", "-q", "main")
        commit(self.repo, "main1.txt", "m1\n", "main moves")
        run_git(self.repo, "update-ref", "refs/remotes/origin/main", "main")
        run_git(self.repo, "checkout", "-q", "feature")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def classify(self, new: str, old: str | None = None, base: str = "origin/main",
                 records: str | None = None, root: Path | None = None):
        old = self.remote_head if old is None else old
        rec = records if records is not None else (
            f"refs/heads/feature {new} refs/heads/feature {old}\n")
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--root", str(root or self.repo), "--base", base],
            input=rec, capture_output=True, text=True, encoding="utf-8")

    def merge_main(self, extra_edit: bool = False) -> str:
        run_git(self.repo, "merge", "-q", "--no-ff", "--no-commit", "origin/main")
        if extra_edit:
            (self.repo / "sneaky.txt").write_text("hand edit\n", encoding="utf-8")
            run_git(self.repo, "add", "sneaky.txt")
        run_git(self.repo, "commit", "-q", "-m", "merge main")
        return run_git(self.repo, "rev-parse", "HEAD")

    def test_clean_merge_of_main_skips(self) -> None:
        res = self.classify(self.merge_main())
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("1 clean merge", res.stdout)

    def test_two_successive_merges_skip(self) -> None:
        self.merge_main()
        run_git(self.repo, "checkout", "-q", "main")
        commit(self.repo, "main2.txt", "m2\n", "main moves again")
        run_git(self.repo, "update-ref", "refs/remotes/origin/main", "main")
        run_git(self.repo, "checkout", "-q", "feature")
        res = self.classify(self.merge_main())
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("2 clean merge", res.stdout)

    def test_merge_with_extra_edit_runs(self) -> None:
        res = self.classify(self.merge_main(extra_edit=True))
        self.assertEqual(res.returncode, 1)
        self.assertIn("differs from a clean merge", res.stderr)

    def test_normal_commit_runs(self) -> None:
        new = commit(self.repo, "more.txt", "more\n", "more feature work")
        res = self.classify(new)
        self.assertEqual(res.returncode, 1)
        self.assertIn("non-merge", res.stderr)

    def test_merge_plus_normal_commit_runs(self) -> None:
        self.merge_main()
        res = self.classify(commit(self.repo, "more.txt", "more\n", "more"))
        self.assertEqual(res.returncode, 1)

    def test_conflicting_merge_resolution_runs(self) -> None:
        run_git(self.repo, "checkout", "-q", "main")
        commit(self.repo, "feat.txt", "main version\n", "main touches feat")
        run_git(self.repo, "update-ref", "refs/remotes/origin/main", "main")
        run_git(self.repo, "checkout", "-q", "feature")
        run_git(self.repo, "merge", "--no-ff", "--no-commit", "origin/main", check=False)
        (self.repo / "feat.txt").write_text("resolved\n", encoding="utf-8")
        run_git(self.repo, "add", "feat.txt")
        run_git(self.repo, "commit", "-q", "-m", "resolve")
        res = self.classify(run_git(self.repo, "rev-parse", "HEAD"))
        self.assertEqual(res.returncode, 1)
        self.assertIn("not conflict-free", res.stderr)

    def test_merge_of_non_main_branch_runs(self) -> None:
        run_git(self.repo, "checkout", "-q", "-b", "other", "main")
        commit(self.repo, "other.txt", "o\n", "other branch")
        run_git(self.repo, "checkout", "-q", "feature")
        run_git(self.repo, "merge", "-q", "--no-ff", "-m", "merge other", "other")
        res = self.classify(run_git(self.repo, "rev-parse", "HEAD"))
        self.assertEqual(res.returncode, 1)

    def test_new_remote_branch_runs(self) -> None:
        res = self.classify(self.merge_main(), old=ZERO)
        self.assertEqual(res.returncode, 1)

    def test_unknown_remote_head_runs(self) -> None:
        res = self.classify(self.merge_main(), old="1" * 40)
        self.assertEqual(res.returncode, 1)

    def test_detection_error_runs(self) -> None:
        new = self.merge_main()
        for case in (
            self.classify(new, base="origin/does-not-exist"),
            self.classify(new, records="garbage\n"),
            self.classify(new, records=""),
            self.classify(new, root=self.repo / "no-such-dir"),
        ):
            self.assertEqual(case.returncode, 1, case.stderr)

    def test_two_branch_updates_run(self) -> None:
        new = self.merge_main()
        rec = (f"refs/heads/feature {new} refs/heads/feature {self.remote_head}\n"
               f"refs/heads/feature {new} refs/heads/other {self.remote_head}\n")
        self.assertEqual(self.classify(new, records=rec).returncode, 1)


class HookWiring(unittest.TestCase):
    def test_hook_consults_classifier_before_the_build(self) -> None:
        text = HOOK.read_text(encoding="utf-8")
        call = text.index("prepush_merge_only_push.py")
        build = text.index("DIFF-COVERAGE BUILD running")
        self.assertLess(call, build)
        self.assertIn("DIFF COVERAGE BUILD SKIPPED: merge-only push", text)

    def test_the_hook_names_no_pull_request_check_that_measures_coverage(self):
        """No such check runs, and the texts said for months that one did."""
        text = HOOK.read_text(encoding="utf-8")
        self.assertNotRegex(text, r"CI (still )?runs (it on the PR|diff coverage)")
        self.assertEqual(text.count("no PR check measures it"), 2)


if __name__ == "__main__":
    unittest.main()
