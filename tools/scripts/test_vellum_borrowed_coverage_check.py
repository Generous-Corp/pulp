#!/usr/bin/env python3
"""Tests for the pull_request-only borrowed watch-coverage check.

Each case builds the comparison `Vellum freeze` builds: live main, which has
moved on since the branch forked, merged with the PR head into a detached
candidate no ref contains. The remote holds the PR's own pushed branch, so the
own-branch ignore is exercised exactly as in CI.
"""

from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_vellum_watch_preflight import (  # noqa: E402
    EVENT_DIR_REL,
    UNWATCHED_PATH,
    WATCHED_FAMILIES,
    WATCHED_PATH,
    _git,
    _PreflightRepo,
)

ROOT = Path(__file__).resolve().parents[2]
CHECK = ROOT / "tools" / "scripts" / "vellum_borrowed_coverage_check.py"
WORKFLOW = ROOT / ".github" / "workflows" / "vellum-freeze-check.yml"
# An unwatched path the branch edits; main's own advance edits UNWATCHED_PATH,
# so the two never conflict in the candidate merge.
FOLLOW_UP_PATH = "docs/guides/fixture-follow-up.md"
STEP_NAME = "Warn on watch coverage borrowed from a stacked parent"
ADVISORY_STEP_NAME = "Report UI drift from the export (advisory)"


class BorrowedCoverageCheckTest(_PreflightRepo, unittest.TestCase):
    def test_the_follow_up_path_is_unwatched(self) -> None:
        # Control for the two "passes" cases below: they pass because the
        # follow-up needs no event, which holds only while it is unwatched.
        checker = self._import_checker()
        scopes, _ = checker.load_acceptance(ROOT)
        self.assertIsNotNone(scopes)
        self.assertEqual(checker._affected(scopes, {FOLLOW_UP_PATH}), set())
        self.assertTrue(checker._affected(scopes, {WATCHED_PATH}))

    def setUp(self) -> None:
        super().setUp()
        # actions/checkout configures origin; the ignore list is per remote.
        _git(self.repo, "remote", "add", "origin", "https://example.invalid/repo.git")

    def _parent_with_event(self) -> str:
        _git(self.repo, "checkout", "-q", "-b", "parent", "main")
        self._write(WATCHED_PATH, "# the parent PR's watched change\n")
        self._write(f"{EVENT_DIR_REL}/20260920-parent.json",
                    self._event("20260920-parent", WATCHED_FAMILIES))
        parent = self._commit("feat: the parent PR, with its event")
        _git(self.repo, "update-ref", "refs/remotes/origin/parent", parent)
        return parent

    def _push_topic(self) -> str:
        head = _git(self.repo, "rev-parse", "topic")
        _git(self.repo, "update-ref", "refs/remotes/origin/topic", head)
        return head

    def _advance_main(self) -> None:
        _git(self.repo, "checkout", "-q", "main")
        self._write(UNWATCHED_PATH, "main moved on after the branch forked\n")
        self._commit("docs: unrelated work on main")
        _git(self.repo, "update-ref", "refs/remotes/origin/main",
             _git(self.repo, "rev-parse", "main"))

    def _check(self, source_head: str, *extra: str,
               own_branch: str = "topic") -> tuple[int, str]:
        """Run the check on live main merged with ``source_head``, as CI does."""
        live = _git(self.repo, "rev-parse", "main")
        _git(self.repo, "checkout", "-q", "--detach", live)
        _git(self.repo, "merge", "-q", "--no-ff", "--no-edit", source_head)
        candidate = _git(self.repo, "rev-parse", "HEAD")
        self.assertEqual(_git(self.repo, "rev-list", "--parents", "-n", "1", candidate),
                         f"{candidate} {live} {source_head}")
        completed = subprocess.run(
            ["python3", str(CHECK), "--root", str(self.repo), "--base", live,
             "--head", candidate, "--source-head", source_head, "--own-branch", own_branch,
             *extra],
            cwd=self.repo, check=False, capture_output=True, text=True, encoding="utf-8")
        return completed.returncode, completed.stdout + completed.stderr

    def test_a_pr_stacked_on_an_unmerged_parent_warns_naming_the_parent(self) -> None:
        self._parent_with_event()
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# the parent PR's watched change\n# and topic's\n")
        self._commit("feat: topic, stacked on parent")
        head = self._push_topic()
        self._advance_main()
        code, output = self._check(head)
        # A warning annotation, not a failure, until the rule is promoted.
        self.assertEqual(code, 0, output)
        self.assertIn("::warning title=Vellum borrowed watch coverage::", output)
        self.assertIn("the pull request from parent (origin/parent)", output)
        self.assertIn("or after the parent merges", output)
        self.assertNotIn("origin/topic", output)
        # --fail is the promoted form: the same report exits 1.
        _git(self.repo, "checkout", "-q", "main")
        code, output = self._check(head, "--fail")
        self.assertEqual(code, 1, output)
        self.assertIn("vellum-borrowed-coverage: FAIL:", output)

    def test_a_parent_that_advanced_after_a_child_stacked_passes(self) -> None:
        # The child holds the parent's event commit but not the parent's
        # newer head. The parent's own part beyond the child is a fix that
        # touches nothing watched, so the parent is not borrowing from it.
        self._parent_with_event()
        _git(self.repo, "checkout", "-q", "-b", "child")
        self._write(WATCHED_PATH, "# the parent PR's watched change\n# and child's\n")
        _git(self.repo, "update-ref", "refs/remotes/origin/child",
             self._commit("feat: child, stacked on parent"))
        _git(self.repo, "checkout", "-q", "parent")
        self._write(FOLLOW_UP_PATH, "a review fix on the parent\n")
        head = self._commit("docs: a review fix on the parent")
        _git(self.repo, "update-ref", "refs/remotes/origin/parent", head)
        self._advance_main()
        code, output = self._check(head, "--fail", own_branch="parent")
        self.assertEqual(code, 0, output)
        self.assertNotIn("origin/child", output)

    def test_a_stale_copy_under_another_name_passes(self) -> None:
        # takeover/topic is a copy of this PR at its event commit; the PR then
        # took one more commit that touches nothing watched.
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._write(f"{EVENT_DIR_REL}/20260920-fixture.json",
                    self._event("20260920-fixture", WATCHED_FAMILIES))
        own = self._commit("feat: touch a watched tree, with its event")
        _git(self.repo, "update-ref", "refs/remotes/origin/takeover/topic", own)
        self._write(FOLLOW_UP_PATH, "a follow-up outside every watched tree\n")
        head = self._commit("docs: a follow-up")
        _git(self.repo, "update-ref", "refs/remotes/origin/topic", head)
        self._advance_main()
        code, output = self._check(head, "--fail")
        self.assertEqual(code, 0, output)
        self.assertNotIn("takeover", output)

    def test_the_same_pr_passes_once_its_parent_has_merged(self) -> None:
        parent = self._parent_with_event()
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# the parent PR's watched change\n# and topic's\n")
        self._commit("feat: topic, stacked on parent")
        head = self._push_topic()
        self._advance_main()
        _git(self.repo, "merge", "-q", "--no-ff", "--no-edit", parent)
        _git(self.repo, "update-ref", "refs/remotes/origin/main",
             _git(self.repo, "rev-parse", "main"))
        # The parent's branch is still on the remote after it merged; its
        # event commit is now in live main, so it is outside the range.
        code, output = self._check(head)
        self.assertEqual(code, 0, output)
        self.assertIn("OK", output)

    def test_a_pr_with_its_own_event_passes(self) -> None:
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._write(f"{EVENT_DIR_REL}/20260920-fixture.json",
                    self._event("20260920-fixture", WATCHED_FAMILIES))
        self._commit("feat: touch a watched tree, with its event")
        # An older pushed copy would hold the event commit without this head;
        # only the own-branch ignore keeps the PR's own remote branch out.
        older = _git(self.repo, "rev-parse", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n# more\n")
        head = self._commit("feat: a follow-up")
        _git(self.repo, "update-ref", "refs/remotes/origin/topic", older)
        # A child PR stacked on this one also carries the event commit, but it
        # holds this head too: this PR is its parent, not a borrower. The
        # candidate is on no ref, so only --source-head can tell.
        _git(self.repo, "checkout", "-q", "-b", "child")
        self._write(UNWATCHED_PATH, "a child PR stacked on topic\n")
        _git(self.repo, "update-ref", "refs/remotes/origin/child",
             self._commit("docs: a child PR stacked on topic"))
        self._advance_main()
        code, output = self._check(head)
        self.assertEqual(code, 0, output)
        self.assertNotIn("FAIL", output)


    def test_a_merge_of_main_brings_none_of_mains_paths_in(self) -> None:
        # The stale copy again, but main then gains a watched change and the
        # PR merges main. Main's commits are reachable from the PR head; they
        # are the base's, not the PR's own part beyond the copy.
        _git(self.repo, "checkout", "-q", "-b", "topic")
        self._write(WATCHED_PATH, "# a one-line edit under a watched tree\n")
        self._write(f"{EVENT_DIR_REL}/20260920-fixture.json",
                    self._event("20260920-fixture", WATCHED_FAMILIES))
        own = self._commit("feat: touch a watched tree, with its event")
        _git(self.repo, "update-ref", "refs/remotes/origin/takeover/topic", own)
        _git(self.repo, "checkout", "-q", "main")
        self._write("tools/import-design/main_side_probe.py", "# main's own watched change\n")
        self._commit("feat: a watched change that landed on main")
        _git(self.repo, "checkout", "-q", "topic")
        _git(self.repo, "merge", "-q", "--no-ff", "--no-edit", "main")
        head = _git(self.repo, "rev-parse", "HEAD")
        _git(self.repo, "update-ref", "refs/remotes/origin/topic", head)
        code, output = self._check(head, "--fail")
        self.assertEqual(code, 0, output)
        self.assertNotIn("takeover", output)


class WorkflowWiringTest(unittest.TestCase):
    def setUp(self) -> None:
        try:
            import yaml
        except ImportError:  # pragma: no cover - environment-dependent
            self.skipTest("PyYAML not installed")
        self.steps = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))[
            "jobs"]["freeze-check"]["steps"]

    def test_the_check_runs_on_pull_request_only_after_the_watch_check(self) -> None:
        names = [step.get("name") for step in self.steps]
        step = self.steps[names.index(STEP_NAME)]
        self.assertEqual(step["if"], "github.event_name == 'pull_request'")
        self.assertIn("vellum_borrowed_coverage_check.py", step["run"])
        self.assertIn("--source-head '${{ steps.comparison.outputs.source_head }}'",
                      step["run"])
        # The branch name reaches the shell through env, never interpolated.
        self.assertEqual(step["env"]["PR_HEAD_REF"], "${{ github.head_ref }}")
        self.assertIn('--own-branch "$PR_HEAD_REF"', step["run"])
        self.assertLess(names.index("Validate durable source-authority events"),
                        names.index(STEP_NAME))

    def test_the_merge_group_path_is_unchanged(self) -> None:
        self._assert_merge_group_steps_unchanged(self.steps)
        comparison = next(s for s in self.steps if s.get("id") == "comparison")["run"]
        self.assertIn('echo "base=$MERGE_BASE"', comparison)
        self.assertIn('echo "head=$MERGE_HEAD"', comparison)
        self.assertIn('echo "source_head=$MERGE_HEAD"', comparison)

    def _assert_merge_group_steps_unchanged(self, steps: list[dict[str, object]]) -> None:
        # The borrowed-coverage warning is pull_request-only. The UI drift
        # reader is an explicitly advisory, read-only step: it may be gated on
        # the export receipt without changing freeze enforcement.
        for index, step in enumerate(steps):
            name = step.get("name")
            if name == STEP_NAME:
                continue
            if name == "Check out once more":
                # The first step has no step before it; -1 would name the last one.
                self.assertGreater(index, 0, name)
                checkout = steps[index - 1]
                self.assertTrue(str(checkout.get("uses")).startswith("actions/checkout@"), name)
                self.assertNotIn("if", checkout)
                self.assertEqual(checkout.get("id"), "checkout")
                self.assertIs(checkout.get("continue-on-error"), True)
                self.assertGreater(checkout.get("timeout-minutes", 0), 0)
                # GitHub takes two spellings of an input for one, and their order decides.
                inputs = [key.lower() for key in checkout.get("with") or {}]
                self.assertEqual(len(inputs), len(set(inputs)), name)
                self.assertEqual(step.get("if"),
                                 "steps.checkout.outcome != 'success'")
                # Apart from the keys that make them a pair, this one frozen pair is
                # written alike. JSON keeps `true` and `1` apart, which Python's == does not.
                self.assertEqual(
                    json.dumps({key: value for key, value in step.items()
                                if key not in ("name", "if")}, sort_keys=True),
                    json.dumps({key: value for key, value in checkout.items()
                                if key not in ("name", "id", "continue-on-error")}, sort_keys=True))
                continue
            if name == ADVISORY_STEP_NAME:
                self.assertEqual(
                    step.get("if"),
                    "hashFiles('.github/vellum-export-receipt/unit-of.json') != ''",
                )
                self.assertIs(step.get("continue-on-error"), True)
                self.assertIn("tools/scripts/vellum_ui_drift_report.py",
                              str(step.get("run", "")))
                continue
            self.assertNotIn("tools/scripts/vellum_borrowed_coverage_check.py",
                             str(step.get("run", "")))
            self.assertNotIn("if", step, name)

    def test_only_the_retry_of_a_limited_checkout_may_carry_its_condition(self) -> None:
        at = next(i for i, step in enumerate(self.steps) if step.get("name") == "Check out once more")
        for change in ({"uses": None}, {"uses": "actions/setup-python@v7"}, {"id": "other"},
                       {"continue-on-error": False}, {"timeout-minutes": None}):
            with self.subTest(change=change), self.assertRaises(AssertionError):
                steps = [dict(step) for step in self.steps]
                for step in (steps[at - 1], steps[at]) if "uses" in change or "timeout-minutes" in change \
                        else (steps[at - 1],):
                    for key, value in change.items():
                        step.pop(key) if value is None else step.update({key: value})
                self._assert_merge_group_steps_unchanged(steps)

    def test_a_retry_is_the_same_checkout_and_follows_it(self) -> None:
        at = next(i for i, step in enumerate(self.steps) if step.get("name") == "Check out once more")
        for which in (at - 1, at):
            for key, value in (("env", {"GIT_CONFIG_COUNT": "1"}), ("with", {"ref": "main"}),
                               ("timeout-minutes", 1), ("shell", "bash")):
                with self.subTest(which=which, key=key), self.assertRaises(AssertionError):
                    steps = [dict(step) for step in self.steps]
                    steps[which][key] = value
                    self._assert_merge_group_steps_unchanged(steps)
        for key in ("env", "with"):
            with self.subTest(typed=key), self.assertRaises(AssertionError):
                steps = [dict(step) for step in self.steps]
                for which, value in ((at - 1, True), (at, 1)):
                    steps[which][key] = {**(steps[which].get(key) or {}), "lfs": value}
                self._assert_merge_group_steps_unchanged(steps)
        with self.assertRaises(AssertionError):
            steps = [dict(step) for step in self.steps]
            for which, more in ((at - 1, {"ref": "a", "REF": "b"}), (at, {"REF": "b", "ref": "a"})):
                steps[which]["with"] = {**(steps[which].get("with") or {}), **more}
            self._assert_merge_group_steps_unchanged(steps)
        # Moved to the front, with its checkout last: a list index of -1 would call that a pair.
        with self.assertRaises(AssertionError):
            self._assert_merge_group_steps_unchanged(
                [self.steps[at], *self.steps[at + 1:], self.steps[at - 1]])

    def test_a_real_freeze_step_cannot_gain_a_condition(self) -> None:
        # Negative control: a condition on the durable freeze validation still
        # fails the merge-group invariant; only the named advisory reader is
        # exempted.
        mutated = [dict(step) for step in self.steps]
        validation = next(
            step for step in mutated
            if step.get("name") == "Validate durable source-authority events"
        )
        validation["if"] = "github.event_name == 'pull_request'"
        with self.assertRaises(AssertionError):
            self._assert_merge_group_steps_unchanged(mutated)


if __name__ == "__main__":
    unittest.main()
