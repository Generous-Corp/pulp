#!/usr/bin/env python3
"""Tests for the Vellum pin-bump workflow and its pull-request helper (no network, no git writes)."""

from __future__ import annotations

import fnmatch
import json
import re
import sys
import unittest
import unittest.mock
from pathlib import Path

import vellum_pin_bump_pr as bump

REPO = Path(__file__).resolve().parents[2]
WORKFLOW = REPO / ".github/workflows/vellum-pin-bump.yml"
UPDATER = REPO / "tools/deps/pulp_lock_update.py"
HELPER = REPO / "tools/ci/vellum_pin_bump_pr.py"

try:
    import yaml
except ImportError:  # the structure tests need it; the decision tests do not
    yaml = None

TAG = "v1.2.4"
BRANCH = bump.branch_for(TAG)


def pr(number: int, head: str, cross: bool = False) -> dict:
    return {"number": number, "headRefName": head, "isCrossRepository": cross}


class PlanTests(unittest.TestCase):
    def test_new_tag_with_nothing_open_creates(self) -> None:
        self.assertEqual(bump.plan(TAG, [], []), {"action": "create", "supersede": [], "push": True})

    def test_open_pr_for_the_tag_is_left_alone(self) -> None:
        self.assertEqual(bump.plan(TAG, [pr(1, BRANCH)], [{"number": 1, "state": "OPEN"}])["action"], "skip-open")

    def test_closed_pr_for_the_tag_is_not_reopened(self) -> None:
        self.assertEqual(bump.plan(TAG, [], [{"number": 1, "state": "CLOSED"}])["action"], "skip-decided")

    def test_older_bump_pr_is_superseded_but_unrelated_prs_are_not(self) -> None:
        open_prs = [pr(5, bump.branch_for("v1.2.3")), pr(6, "feature/x"),
                    pr(7, bump.BRANCH_PREFIX + "v1.0.0", cross=True)]
        self.assertEqual(bump.plan(TAG, open_prs, []), {"action": "create", "supersede": [5], "push": True})

    def test_branch_name_rejects_non_tags(self) -> None:
        for bad in ("1.2.4", "v1.2", "v1.2.4; rm", "../x"):
            with self.subTest(tag=bad), self.assertRaises(ValueError):
                bump.branch_for(bad)

    def test_body_names_the_pin_and_that_it_does_not_release(self) -> None:
        lock = {"vellum": {"sha": "a" * 40, "sdk_url": "https://x/sdk", "sdk_digest": "b" * 64,
                           "gpu_runtime_digest": "c" * 64}, "render_toolchain": {"lock_digest": "d" * 64}}
        text = bump.body(TAG, lock)
        for needle in (TAG, "a" * 40, "b" * 64, "c" * 64, "d" * 64, "does not release", "Close this PR"):
            self.assertIn(needle, text)

    def test_commit_trailers_cover_every_skill_the_manifest_maps_to(self) -> None:
        self.assertEqual(sorted(re.findall(r"skill=([\w-]+)", bump.TRAILERS)),
                         ["packages", "render-toolchain-update"])
        mapped = json.loads((REPO / "tools/scripts/skill_path_map.json").read_text(encoding="utf-8"))
        for skill, entry in mapped["skills"].items():
            hit = [p for p in bump.FILES if any(fnmatch.fnmatch(p, g) for g in entry["paths"])]
            self.assertEqual(bool(hit), skill in ("packages", "render-toolchain-update"), (skill, hit))


class MainTests(unittest.TestCase):
    """main() with gh and git replaced: the order of effects is the contract."""

    LOCK = {"vellum": {"tag": TAG, "sha": "a" * 40, "sdk_url": "u", "sdk_digest": "b" * 64,
                       "gpu_runtime_digest": "c" * 64}, "render_toolchain": {"lock_digest": "d" * 64}}

    def run_main(self, open_prs: list[dict], for_branch: list[dict], *, dry: bool = False,
                 branch_exists: bool = False, remote_tag: str = TAG) -> tuple[list[tuple], int]:
        import json, os, tempfile
        calls: list[tuple] = []

        def fake_run(*a, **k):
            calls.append(a)
            if a[:2] == ("gh", "api") and "contents/pulp.lock" in a[-1]:
                remote = json.loads(json.dumps(self.LOCK))
                remote["vellum"]["tag"] = remote_tag
                return json.dumps(remote)
            return ""

        old = os.getcwd()
        with tempfile.TemporaryDirectory() as d:
            Path(d, "pulp.lock").write_text(json.dumps(self.LOCK), encoding="utf-8")
            os.chdir(d)
            try:
                with unittest.mock.patch.object(bump, "open_pull_requests", lambda repo: open_prs), \
                        unittest.mock.patch.object(bump, "gh_json", lambda *a: for_branch), \
                        unittest.mock.patch.object(bump, "succeeds", lambda *a: branch_exists), \
                        unittest.mock.patch.object(bump, "bot_identity", lambda slug: (f"{slug}[bot]", f"7+{slug}[bot]@users.noreply.github.com")), \
                        unittest.mock.patch.object(bump, "run", fake_run), \
                        unittest.mock.patch.dict(os.environ, {"GH_TOKEN": "t", "BOT_SLUG": "pulp-app"}):
                    argv = ["--tag", TAG, "--repo", "o/r"] + (["--dry-run"] if dry else [])
                    rc = bump.main(argv)
            finally:
                os.chdir(old)
        return calls, rc

    def test_create_pushes_before_opening_and_closes_the_old_pr_last(self) -> None:
        calls, rc = self.run_main([pr(5, bump.branch_for("v1.2.3"))], [])
        self.assertEqual(rc, 0)
        def verb(call: tuple) -> str:
            rest = list(call[1:])
            while rest[0] == "-c":
                del rest[:2]
            return rest[0]

        verbs = [verb(c) for c in calls]
        self.assertEqual(verbs, ["switch", "add", "commit", "push", "pr", "pr"])
        self.assertEqual([c[2] for c in calls if c[0] == "gh"], ["create", "close"])
        commit = " ".join(calls[2])
        self.assertIn("user.name=pulp-app[bot]", commit)
        self.assertIn("Skill-Update: skip skill=packages", commit)

    def test_open_or_decided_or_dry_run_make_no_changes(self) -> None:
        self.assertEqual(self.run_main([pr(1, BRANCH)], []), ([], 0))
        self.assertEqual(self.run_main([], [{"number": 2, "state": "CLOSED"}]), ([], 0))
        self.assertEqual(self.run_main([], [], dry=True), ([], 0))

    def test_a_branch_left_by_a_failed_run_gets_its_pr_without_a_second_push(self) -> None:
        calls, rc = self.run_main([], [], branch_exists=True)
        self.assertEqual(rc, 0)
        self.assertEqual([c[:3] for c in calls if c[0] == "gh" and c[1] == "pr"], [("gh", "pr", "create")])
        self.assertFalse([c for c in calls if c[0] == "git"], "no git write when the branch is already pushed")

    def test_an_existing_branch_that_pins_another_tag_is_left_alone(self) -> None:
        calls, rc = self.run_main([], [], branch_exists=True, remote_tag="v0.0.1")
        self.assertEqual(rc, 1)
        self.assertFalse([c for c in calls if c[:3] == ("gh", "pr", "create")])


class PlanBranchTests(unittest.TestCase):
    def test_existing_branch_without_a_pr_is_not_pushed_again(self) -> None:
        self.assertEqual(bump.plan(TAG, [], [], branch_exists=True),
                         {"action": "create", "supersede": [], "push": False})
        self.assertTrue(bump.plan(TAG, [], [])["push"])

    def test_open_prs_beyond_one_page_are_all_read(self) -> None:
        pages = "\n".join(
            '{"number": %d, "headRefName": "feature/%d", "isCrossRepository": false}' % (i, i) for i in range(250))
        with unittest.mock.patch.object(bump, "run", lambda *a, **k: pages):
            self.assertEqual(len(bump.open_pull_requests("o/r")), 250)


@unittest.skipIf(yaml is None, "PyYAML is required to check the workflow structure")
class WorkflowTests(unittest.TestCase):
    def setUp(self) -> None:
        self.doc = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))
        self.job = self.doc["jobs"]["bump"]
        self.steps = self.job["steps"]

    def index(self, fragment: str) -> int:
        return next(i for i, s in enumerate(self.steps) if fragment in (s.get("name", "") + s.get("uses", "")))

    def test_triggers_are_a_slow_schedule_and_an_optional_dispatch(self) -> None:
        triggers = self.doc.get("on", self.doc.get(True))
        minute, hour = triggers["schedule"][0]["cron"].split()[:2]
        self.assertRegex(hour, r"^\*/([6-9]|\d\d)$", "slower than hourly, so it needs no schedule-backstop entry")
        self.assertFalse(triggers["workflow_dispatch"]["inputs"]["tag"]["required"])

    def test_the_bot_commits_as_the_app(self) -> None:
        self.assertIn("steps.app-token.outputs.app-slug", WORKFLOW.read_text(encoding="utf-8"))
        self.assertNotIn("github-actions[bot]", HELPER.read_text(encoding="utf-8"))

    def test_least_privilege_and_serialised(self) -> None:
        self.assertEqual(self.doc["permissions"], {"contents": "read"})
        self.assertFalse(self.doc["concurrency"]["cancel-in-progress"])
        self.assertIn("PULP_PRIMARY_REPO", self.job["if"])

    def test_untrusted_downloads_happen_before_any_secret_exists(self) -> None:
        mint = self.index("create-github-app-token")
        before = "\n".join(str(s) for s in self.steps[:mint])
        self.assertNotIn("secrets.", before)
        self.assertLess(self.index("Resolve, download"), mint)
        self.assertIn("pulp_lock_update.py", before)

    def test_app_token_is_scoped_and_not_the_release_pat(self) -> None:
        text = WORKFLOW.read_text(encoding="utf-8")
        self.assertNotIn("RELEASE_BOT_TOKEN", text)
        with_ = self.steps[self.index("create-github-app-token")]["with"]
        self.assertEqual({k for k in with_ if k.startswith("permission-")},
                         {"permission-contents", "permission-pull-requests"})
        self.assertEqual(with_["repositories"], "${{ github.event.repository.name }}")

    def test_no_step_arms_or_merges(self) -> None:
        for forbidden in ("--auto", "pr merge", "enqueue", "gh pr review"):
            self.assertNotIn(forbidden, WORKFLOW.read_text(encoding="utf-8") + HELPER.read_text(encoding="utf-8"))


class InputsTests(unittest.TestCase):
    def test_named_inputs_exist(self) -> None:
        for path in (WORKFLOW, UPDATER, HELPER):
            self.assertTrue(path.is_file(), path)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
