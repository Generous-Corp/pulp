#!/usr/bin/env python3
"""Tests for the Vellum pin-bump workflow and its pull-request helper (no network, no git writes)."""

from __future__ import annotations

import fnmatch
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
import unittest.mock
from pathlib import Path

import vellum_pin_bump_issue as issue
import vellum_pin_bump_pr as bump

REPO = Path(__file__).resolve().parents[2]
WORKFLOW = REPO / ".github/workflows/vellum-pin-bump.yml"
CHECK_WORKFLOW = REPO / ".github/workflows/vellum-pin-check.yml"
UPDATER = REPO / "tools/deps/pulp_lock_update.py"
HELPER = REPO / "tools/ci/vellum_pin_bump_pr.py"
ISSUE_HELPER = REPO / "tools/ci/vellum_pin_bump_issue.py"

try:
    import yaml
except ImportError:  # the structure tests need it; the decision tests do not
    yaml = None

TAG = "v1.2.4"
BRANCH = bump.branch_for(TAG)


BOT = "pulp-bot"


def pr(number: int, head: str, cross: bool = False, author: str = BOT) -> dict:
    return {"number": number, "headRefName": head, "isCrossRepository": cross, "author": author}


class PlanTests(unittest.TestCase):
    def test_new_tag_with_nothing_open_creates(self) -> None:
        self.assertEqual(bump.plan(TAG, [], [], bot=BOT), {"action": "create", "supersede": [], "push": True})

    def test_open_pr_for_the_tag_is_left_alone(self) -> None:
        self.assertEqual(bump.plan(TAG, [pr(1, BRANCH)], [pr(1, BRANCH)], bot=BOT)["action"], "skip-open")

    def test_closed_pr_for_the_tag_is_not_reopened(self) -> None:
        self.assertEqual(bump.plan(TAG, [], [pr(1, BRANCH)], bot=BOT)["action"], "skip-decided")

    def test_older_bump_pr_is_superseded_but_unrelated_prs_are_not(self) -> None:
        open_prs = [pr(5, bump.branch_for("v1.2.3")), pr(6, "feature/x"),
                    pr(7, bump.BRANCH_PREFIX + "v1.0.0", cross=True)]
        self.assertEqual(bump.plan(TAG, open_prs, [], bot=BOT), {"action": "create", "supersede": [5], "push": True})

    def test_fork_or_foreign_pr_with_the_branch_name_does_not_suppress_a_bump(self) -> None:
        for odd in (pr(1, BRANCH, cross=True), pr(1, BRANCH, author="someone-else")):
            with self.subTest(odd=odd):
                self.assertEqual(bump.plan(TAG, [odd], [odd], bot=BOT)["action"], "create")
                self.assertEqual(bump.plan(TAG, [], [odd], bot=BOT)["action"], "create")

    def test_foreign_bump_branch_prs_are_not_closed_as_superseded(self) -> None:
        other = pr(9, bump.branch_for("v1.2.3"), author="someone-else")
        self.assertEqual(bump.plan(TAG, [other], [], bot=BOT)["supersede"], [])
        self.assertEqual(bump.plan(TAG, [other], [], bot=BOT)["action"], "create")

    def test_only_strictly_older_bump_prs_are_superseded(self) -> None:
        newer = pr(8, bump.branch_for("v1.2.5"))
        older = pr(5, bump.branch_for("v1.2.3"))
        self.assertEqual(bump.plan(TAG, [older], [], bot=BOT)["supersede"], [5])

    def test_an_open_replacement_still_retries_closing_older_prs(self) -> None:
        decision = bump.plan(TAG, [pr(1, BRANCH), pr(5, bump.branch_for("v1.2.3"))], [pr(1, BRANCH)], bot=BOT)
        self.assertEqual((decision["action"], decision["supersede"]), ("skip-open", [5]))

    def test_an_older_dispatch_does_not_open_beside_a_newer_bump_pr(self) -> None:
        newer = pr(8, bump.branch_for("v1.2.5"))
        self.assertEqual(bump.plan(TAG, [newer], [], bot=BOT)["action"], "skip-newer")
        self.assertEqual(bump.plan(TAG, [pr(8, bump.branch_for("v1.2.5"), author="x")], [], bot=BOT)["action"], "create")

    def test_branch_name_rejects_non_tags(self) -> None:
        for bad in ("1.2.4", "v1.2", "v1.2.4; rm", "../x"):
            with self.subTest(tag=bad), self.assertRaises(ValueError):
                bump.branch_for(bad)

    def test_body_names_the_pin_and_that_it_does_not_release(self) -> None:
        text = bump.body(TAG, MainTests.LOCK)
        for needle in (TAG, "a" * 40, "b" * 64, "e" * 64, "c" * 64, "d" * 64, "does not release", "Close this PR"):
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

    LOCK = {"vellum": {"tag": TAG, "sha": "a" * 40, "sdk": {"darwin-arm64": {"url": "u", "digest": "b" * 64,
                                                              "manifest_digest": "e" * 64}},
                       "gpu_runtime": {"darwin-arm64": {"digest": "c" * 64}}},
            "render_toolchain": {"lock_digest": "d" * 64}}

    def run_main(self, open_prs: list[dict], for_branch: list[dict], *, dry: bool = False,
                 branch_exists: bool = False, matches: str = "a" * 40,
                 head_sha: str = "a" * 40) -> tuple[list[tuple], int]:
        import json, os, tempfile
        calls: list[tuple] = []
        self.envs: list = []
        self.head_sha = head_sha

        def fake_run(*a, **k):
            calls.append(a)
            self.envs.append(k.get("env"))
            if a[:2] == ("git", "rev-parse"):
                return "a" * 40 + "\n"
            if a[:3] == ("gh", "pr", "create"):
                return "https://github.com/o/r/pull/77\n"
            if a[:2] == ("gh", "api") and "/pulls/77" in a[2]:
                return self.head_sha + "\n"
            return ""

        old = os.getcwd()
        with tempfile.TemporaryDirectory() as d:
            Path(d, "pulp.lock").write_text(json.dumps(self.LOCK), encoding="utf-8")
            os.chdir(d)
            try:
                with unittest.mock.patch.object(bump, "open_pull_requests", lambda repo: open_prs), \
                        unittest.mock.patch.object(bump, "pull_requests_for_branch", lambda repo, branch: for_branch), \
                        unittest.mock.patch.object(bump, "branch_matches", lambda repo, branch: matches), \
                        unittest.mock.patch.object(bump, "succeeds", lambda *a: branch_exists), \
                        unittest.mock.patch.object(bump, "bot_identity", lambda: ("pulp-bot", "7+pulp-bot@users.noreply.github.com")), \
                        unittest.mock.patch.object(bump, "run", fake_run), \
                        unittest.mock.patch.dict(os.environ, {"GH_TOKEN": "t"}):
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
        self.assertEqual(verbs, ["switch", "add", "commit", "push", "rev-parse", "pr", "api", "pr"])
        self.assertEqual([c[2] for c in calls if c[0] == "gh"], ["create", "repos/o/r/pulls/77", "close"])
        commit = " ".join(calls[2])
        self.assertIn("user.name=pulp-bot", commit)
        self.assertIn("Skill-Update: skip skill=packages", commit)

    def test_the_token_never_appears_in_argv_only_in_the_push_environment(self) -> None:
        calls, rc = self.run_main([], [])
        self.assertEqual(rc, 0)
        for call in calls:
            self.assertNotIn("AUTHORIZATION", " ".join(call))
            self.assertNotIn("extraheader", " ".join(call))
        pushes = [i for i, c in enumerate(calls) if c[:2] == ("git", "push")]
        self.assertEqual(len(pushes), 1)
        self.assertIn("AUTHORIZATION: basic", self.envs[pushes[0]]["GIT_CONFIG_VALUE_0"])

    def test_a_failed_push_does_not_print_the_token(self) -> None:
        import base64, os, subprocess
        token = "ghp_SECRETSECRET"
        header = "AUTHORIZATION: basic " + base64.b64encode(f"x-access-token:{token}".encode()).decode()
        script = f"import sys; sys.stderr.write({header!r} + ' ' + {token!r}); sys.exit(1)"
        with unittest.mock.patch.dict(os.environ, {"GH_TOKEN": token}):
            with self.assertRaises(RuntimeError) as ctx:
                bump.run(sys.executable, "-c", script,
                         env={"GIT_CONFIG_VALUE_0": header})
        text = str(ctx.exception)
        self.assertNotIn(token, text)
        self.assertNotIn(header, text)
        self.assertNotIn(base64.b64encode(f"x-access-token:{token}".encode()).decode(), text)

    def test_open_or_decided_or_dry_run_make_no_changes(self) -> None:
        self.assertEqual(self.run_main([pr(1, BRANCH)], []), ([], 0))
        self.assertEqual(self.run_main([], [pr(2, BRANCH)]), ([], 0))
        self.assertEqual(self.run_main([], [], dry=True), ([], 0))

    def test_a_branch_left_by_a_failed_run_gets_its_pr_without_a_second_push(self) -> None:
        calls, rc = self.run_main([], [], branch_exists=True)
        self.assertEqual(rc, 0)
        self.assertEqual([c[:3] for c in calls if c[0] == "gh" and c[1] == "pr"], [("gh", "pr", "create")])
        self.assertFalse([c for c in calls if c[0] == "git"], "no git write when the branch is already pushed")

    def test_a_pr_whose_head_is_not_the_verified_commit_is_closed_and_supersedes_nothing(self) -> None:
        calls, rc = self.run_main([pr(5, bump.branch_for("v1.2.3"))], [], head_sha="b" * 40)
        self.assertEqual(rc, 1)
        closed = [c for c in calls if c[:3] == ("gh", "pr", "close")]
        self.assertEqual([c[3] for c in closed], ["77"], "only the unverified PR is closed, not the older bump")

    def test_an_existing_branch_that_pins_another_tag_is_left_alone(self) -> None:
        calls, rc = self.run_main([], [], branch_exists=True, matches="")
        self.assertEqual(rc, 1)
        self.assertFalse([c for c in calls if c[:3] == ("gh", "pr", "create")])


class PlanBranchTests(unittest.TestCase):
    def test_existing_branch_without_a_pr_is_not_pushed_again(self) -> None:
        self.assertEqual(bump.plan(TAG, [], [], branch_exists=True, bot=BOT),
                         {"action": "create", "supersede": [], "push": False})
        self.assertTrue(bump.plan(TAG, [], [], bot=BOT)["push"])

    def test_an_existing_branch_is_adopted_only_when_it_is_the_verified_commit(self) -> None:
        import os, tempfile
        files = {p: f"content of {p}\n" for p in bump.FILES}
        compare = {"ahead_by": 1, "commits": [{"sha": "f" * 40}], "files": [{"filename": p} for p in bump.FILES]}

        def check(cmp: dict, remote: dict[str, str]) -> bool:
            def fake(*a, **k):
                if "compare" in a[-1]:
                    return json.dumps(cmp)
                path, ref = a[-1].split("/contents/")[1].split("?ref=")
                self.assertEqual(ref, "f" * 40, "contents are read at the commit the compare named, not the branch")
                return remote[path]
            old = os.getcwd()
            with tempfile.TemporaryDirectory() as d:
                for p, c in files.items():
                    Path(d, p).parent.mkdir(parents=True, exist_ok=True)
                    Path(d, p).write_text(c, encoding="utf-8")
                os.chdir(d)
                try:
                    with unittest.mock.patch.object(bump, "run", fake):
                        return bool(bump.branch_matches("o/r", BRANCH))
                finally:
                    os.chdir(old)

        self.assertTrue(check(compare, files))
        self.assertFalse(check(compare, {**files, "pulp.lock": "other digests\n"}))
        self.assertFalse(check({**compare, "ahead_by": 2}, files))
        self.assertFalse(check({**compare, "files": compare["files"] + [{"filename": "x.sh"}]}, files))
        self.assertFalse(check({**compare, "files": [{"filename": "evil.py"}]}, files))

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

    def test_triggers_are_a_push_to_main_a_slow_schedule_and_an_optional_dispatch(self) -> None:
        triggers = self.doc.get("on", self.doc.get(True))
        # GitHub drops scheduled runs; a push to main is the trigger that reliably notices a release.
        self.assertEqual(triggers["push"], {"branches": ["main"]})
        minute, hour = triggers["schedule"][0]["cron"].split()[:2]
        self.assertRegex(hour, r"^\*/([6-9]|\d\d)$", "slower than hourly, so it needs no schedule-backstop entry")
        self.assertFalse(triggers["workflow_dispatch"]["inputs"]["tag"]["required"])
        self.assertEqual(set(triggers), {"push", "schedule", "workflow_dispatch"})

    def test_the_token_step_runs_only_when_the_lock_changed(self) -> None:
        # A push-triggered run that finds nothing new never reaches RELEASE_BOT_TOKEN.
        step = self.steps[self.index("Open or leave")]
        self.assertEqual(step["if"], "steps.update.outputs.changed == 'true'")
        self.assertIn("secrets.RELEASE_BOT_TOKEN", str(step["env"]))

    def test_a_push_run_does_not_repeat_a_standing_refusal(self) -> None:
        step = self.steps[self.index("Track a refusal")]
        self.assertIn("github.event_name == 'push'", step["env"]["QUIET"])
        self.assertIn("--no-repeat", step["env"]["QUIET"])
        self.assertIn("$QUIET", step["run"])

    def test_least_privilege_and_serialised(self) -> None:
        self.assertEqual(self.doc["permissions"], {"contents": "read", "issues": "write"})
        self.assertFalse(self.doc["concurrency"]["cancel-in-progress"])
        self.assertIn("PULP_PRIMARY_REPO", self.job["if"])

    def test_untrusted_downloads_happen_before_any_secret_exists(self) -> None:
        holders = [i for i, step in enumerate(self.steps) if "secrets." in str(step)]
        self.assertEqual(holders, [self.index("Open or leave")], "only the PR step may reference a secret")
        before = "\n".join(str(step) for step in self.steps[:holders[0]])
        self.assertIn("pulp_lock_update.py", before)
        self.assertLess(self.index("Resolve, download"), holders[0])

    def test_pr_step_uses_the_existing_release_bot_token_only(self) -> None:
        text = WORKFLOW.read_text(encoding="utf-8")
        self.assertEqual(set(re.findall(r"secrets\.(\w+)", text)), {"RELEASE_BOT_TOKEN"})
        self.assertNotIn("create-github-app-token", text)

    def test_a_refusal_is_tracked_and_still_fails_the_run(self) -> None:
        names = [s.get("name", "") for s in self.steps]
        self.assertIn("Track a refusal in one issue", names)
        close = self.index("Close the tracking issue")
        self.assertGreater(close, self.index("Open or leave"), "the issue closes only after the PR step succeeded")
        self.assertEqual(self.steps[close]["if"], "steps.update.outputs.failed != 'true'")
        last = self.steps[-1]
        self.assertEqual(last["if"], "steps.update.outputs.failed == 'true'")
        self.assertEqual(last["run"], "exit 1")

    def test_no_step_arms_or_merges(self) -> None:
        for forbidden in ("--auto", "pr merge", "enqueue", "gh pr review"):
            self.assertNotIn(forbidden, WORKFLOW.read_text(encoding="utf-8") + HELPER.read_text(encoding="utf-8"))


@unittest.skipIf(yaml is None, "PyYAML is required to check the workflow structure")
class PinCheckWorkflowTests(unittest.TestCase):
    """The pull-request check runs the base's updater against the pull request's lock."""

    def setUp(self) -> None:
        self.doc = yaml.safe_load(CHECK_WORKFLOW.read_text(encoding="utf-8"))
        self.steps = self.doc["jobs"]["check"]["steps"]

    def run_check(self, changes: dict[str, str], event: str = "pull_request", merge: bool = True,
                  base_exit: int = 0):
        """Run the step in a merge of <changes>; each stub updater prints its name and the lock."""
        stub = "import sys, pathlib\nprint({!r}, sys.argv[1], (pathlib.Path(sys.argv[3]) / 'pulp.lock').read_text())\n"
        updater = "tools/deps/pulp_lock_update.py"
        with tempfile.TemporaryDirectory() as raw:
            root, temp = Path(raw) / "repo", Path(raw) / "temp"
            (root / updater).parent.mkdir(parents=True)
            temp.mkdir()
            env = {**{k: v for k, v in os.environ.items() if not k.startswith("GIT_")},
                   "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_NOSYSTEM": "1",
                   "RUNNER_TEMP": str(temp), "EVENT_NAME": event, "GITHUB_STEP_SUMMARY": str(temp / "summary")}

            def git(*args: str) -> None:
                subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                               cwd=root, env=env, check=True, capture_output=True)

            git("init", "-q", "-b", "main")
            (root / updater).write_text(stub.format("base updater") + f"sys.exit({base_exit})\n", encoding="utf-8")
            (root / "pulp.lock").write_text("old lock", encoding="utf-8")
            git("add", ".")
            git("commit", "-q", "-m", "base")
            git("checkout", "-q", "-b", "change")
            for name, text in changes.items():
                (root / name).write_text(stub.format(text) if name == updater else text, encoding="utf-8")
            git("commit", "-q", "-am", "change")
            if merge:
                git("checkout", "-q", "main")
                git("merge", "-q", "--no-ff", "-m", "merge", "change")
            return subprocess.run(["bash", "-c", self.steps[-1]["run"]], cwd=root, env=env,
                                  capture_output=True, text=True, encoding="utf-8", check=False)

    def test_a_changed_lock_is_judged_by_the_base_updater(self) -> None:
        done = self.run_check({"pulp.lock": "new lock", "tools/deps/pulp_lock_update.py": "edited updater"})
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("base updater --check new lock", done.stdout)
        self.assertNotIn("edited updater", done.stdout)

    def test_an_updater_change_alone_runs_the_changed_updater(self) -> None:
        done = self.run_check({"tools/deps/pulp_lock_update.py": "edited updater"})
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("edited updater --check old lock", done.stdout)

    def test_a_checkout_that_is_not_a_merge_fails(self) -> None:
        self.assertNotEqual(self.run_check({"pulp.lock": "new lock"}, merge=False).returncode, 0)

    def test_a_refusal_fails_the_step(self) -> None:
        self.assertEqual(self.run_check({"pulp.lock": "new lock"}, base_exit=1).returncode, 1)

    def test_a_dispatch_checks_the_checkout_it_was_given(self) -> None:
        done = self.run_check({"pulp.lock": "new lock"}, event="workflow_dispatch", merge=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("base updater --check new lock", done.stdout)

    def test_it_runs_on_every_lock_change_without_a_secret_or_write_access(self) -> None:
        triggers = self.doc.get("on", self.doc.get(True))
        self.assertIn("pulp.lock", triggers["pull_request"]["paths"])
        self.assertNotIn("pull_request_target", triggers)
        self.assertEqual(self.doc["permissions"], {"contents": "read"})
        self.assertNotIn("secrets.", CHECK_WORKFLOW.read_text(encoding="utf-8"))
        self.assertEqual(self.steps[0]["with"], {"fetch-depth": 2, "persist-credentials": False})


GHA = {"login": "app/github-actions"}


class IssueTests(unittest.TestCase):
    def test_an_issue_with_the_title_from_another_author_is_not_ours(self) -> None:
        stranger = {"number": 4, "title": issue.TITLE, "author": {"login": "mallory"}}
        self.assertEqual(self.run_main("failed", [stranger])[0][2], "create")
        self.assertEqual(self.run_main("ok", [stranger]), [])

    def run_main(self, state: str, existing: list[dict], *extra: str) -> list[tuple]:
        import json, tempfile
        calls: list[tuple] = []

        def fake(*a):
            calls.append(a)
            return json.dumps(existing) if a[:3] == ("gh", "issue", "list") else ""

        with tempfile.TemporaryDirectory() as d, unittest.mock.patch.object(issue, "run", fake):
            log = Path(d, "log")
            log.write_text("refused: digest mismatch", encoding="utf-8")
            self.assertEqual(issue.main(["--state", state, "--log", str(log), "--repo", "o/r", "--run-url", "U",
                                         *extra]), 0)
        return [c for c in calls if c[:3] != ("gh", "issue", "list")]

    def test_failure_opens_one_issue_then_comments_on_it(self) -> None:
        opened = self.run_main("failed", [])
        self.assertEqual(opened[0][:3], ("gh", "issue", "create"))
        self.assertIn("digest mismatch", " ".join(opened[0]))
        again = self.run_main("failed", [{"number": 9, "title": issue.TITLE, "author": GHA}, {"number": 12, "title": issue.TITLE, "author": GHA}])
        self.assertEqual(again[0][:4], ("gh", "issue", "comment", "9"))

    def test_no_repeat_opens_once_then_leaves_the_open_issue_alone(self) -> None:
        opened = self.run_main("failed", [], "--no-repeat")
        self.assertEqual(opened[0][:3], ("gh", "issue", "create"))
        self.assertEqual(self.run_main("failed", [{"number": 9, "title": issue.TITLE, "author": GHA}], "--no-repeat"), [])

    def test_other_issues_are_ignored_and_success_closes(self) -> None:
        self.assertEqual(self.run_main("failed", [{"number": 3, "title": "Vellum pin bump failed later"}])[0][2], "create")
        self.assertEqual(self.run_main("ok", [])[:], [])
        closed = self.run_main("ok", [{"number": 9, "title": issue.TITLE, "author": GHA}])
        self.assertEqual(closed[0][:4], ("gh", "issue", "close", "9"))


class InputsTests(unittest.TestCase):
    def test_named_inputs_exist(self) -> None:
        for path in (WORKFLOW, CHECK_WORKFLOW, UPDATER, HELPER, ISSUE_HELPER):
            self.assertTrue(path.is_file(), path)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
