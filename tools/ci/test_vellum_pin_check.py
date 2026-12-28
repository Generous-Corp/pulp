#!/usr/bin/env python3
"""Tests for vellum_pin_check.py and vellum-pin-check.yml: real Git merges, a release held in memory."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools" / "deps"))
import test_pulp_lock_update as release  # noqa: E402
import vellum_pin_check as check  # noqa: E402

try:
    import yaml  # type: ignore[import-untyped]
except ImportError:
    yaml = None

WORKFLOW = REPO / ".github/workflows/vellum-pin-check.yml"
PR = 7


def dump(lock: dict) -> str:
    return json.dumps(lock, indent=2) + "\n"


class Fetcher(release.FakeFetcher):
    """The in-memory release, plus one pull request and its workflow runs."""

    def __init__(self, head: str = "", labels: tuple[str, ...] = ()) -> None:
        super().__init__()
        self.pull = {"head": {"sha": head}, "base": {"ref": "main"}, "labels": [{"name": n} for n in labels]}
        self.runs: list[dict] = []
        self.main_lock = "c" * 40
        self.steps: dict[int, list[dict]] = {}

    def api(self, path: str):
        prefix = f"repos/{check.REPOSITORY}/"
        if path == f"{prefix}pulls/{PR}":
            return self.pull
        if path == f"{prefix}contents/pulp.lock?ref=main":
            return {"sha": self.main_lock}
        if path.endswith("/artifacts?per_page=100"):
            return {"artifacts": [{"name": "vellum-pin-main-lock-" + "c" * 40}]}
        if path.startswith(f"{prefix}actions/workflows/"):
            return {"workflow_runs": self.runs}
        if path.startswith(f"{prefix}actions/runs/"):
            run = int(path.removeprefix(f"{prefix}actions/runs/").partition("/")[0])
            return {"jobs": [{"name": check.JOB, "steps": self.steps[run]}]}
        return super().api(path)


class JudgeTests(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.repo = Path(scratch.name)
        self.env = {**{k: v for k, v in os.environ.items() if not k.startswith("GIT_")},
                    "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_NOSYSTEM": "1"}
        # The fake release publishes darwin-arm64 only, so <good> pins just that.
        case = release.UpdaterTests()
        case.tree = release.Tree(self)
        case.pin_fake_release()
        self.good = json.loads(case.tree.read("pulp.lock"))
        old = json.loads(dump(self.good))
        old["vellum"]["tag"], old["vellum"]["sha"] = "v0.0.1", "1" * 40
        self.git("init", "-q", "-b", "main")
        self.base = self.commit({"pulp.lock": dump(old), "other": "1"}, "base")
        self.lines: list[str] = []

    def git(self, *args: str) -> str:
        return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                              cwd=self.repo, env=self.env, check=True, capture_output=True,
                              text=True, encoding="utf-8").stdout.strip()

    def commit(self, files: dict[str, str], message: str) -> str:
        for name, text in files.items():
            (self.repo / name).write_text(text, encoding="utf-8", newline="")
        self.git("add", "-A")
        self.git("commit", "-q", "-m", message)
        return self.git("rev-parse", "HEAD")

    def propose(self, files: dict[str, str]) -> str:
        """A pull request's head with <files>; main stays checked out."""
        self.git("checkout", "-q", "-b", "change", self.base)
        head = self.commit(files, "change")
        self.git("checkout", "-q", "main")
        return head

    def judge(self, head: str, fetcher: Fetcher | None = None, **kwargs) -> str:
        return check.judge(self.repo, fetcher or Fetcher(head, **kwargs), PR, head, log=self.lines.append)

    def refuses(self, message: str, *args, **kwargs) -> None:
        with self.assertRaisesRegex(check.Refusal, message):
            self.judge(*args, **kwargs)

    def test_a_lock_that_matches_the_release_is_accepted(self) -> None:
        head = self.propose({"pulp.lock": dump(self.good)})
        self.assertTrue(check.changes_lock(self.repo, head))
        self.assertEqual(self.judge(head), self.git("rev-parse", "main:pulp.lock"))
        text = "\n".join(self.lines)
        for value in (head, self.base, release.NEW_SHA, release.sha(release.SDK_BYTES)):
            self.assertIn(value, text)

    def test_a_wrong_pin_is_refused(self) -> None:
        self.good["vellum"]["sdk"]["darwin-arm64"]["digest"] = "0" * 64
        self.refuses("no longer matches the lock", self.propose({"pulp.lock": dump(self.good)}))

    def test_a_line_ending_the_lock_may_not_have_is_seen(self) -> None:
        self.refuses("canonical formatting", self.propose({"pulp.lock": dump(self.good).replace("\n", "\r\n")}))

    def test_the_merge_with_the_checked_out_main_is_judged(self) -> None:
        # The pull request changes one pin; main moved another one meanwhile.
        good = dump(self.good)
        head = self.propose({"pulp.lock": good})
        moved = self.commit({"pulp.lock": self.git("show", f"{self.base}:pulp.lock").replace(
            self.good["render_toolchain"]["lock_digest"], "2" * 64) + "\n"}, "main moves on")
        self.refuses("render_toolchain.lock_digest", head)
        self.assertIn(moved, self.lines[0])

    def test_a_conflict_is_refused(self) -> None:
        head = self.propose({"pulp.lock": dump(self.good)})
        self.commit({"pulp.lock": self.git("show", f"{self.base}:pulp.lock").replace("v0.0.1", "v0.0.2")}, "main")
        self.refuses("do not merge cleanly", head)

    def test_a_head_that_is_no_longer_the_pull_requests_is_refused(self) -> None:
        self.refuses("is now at", self.propose({"pulp.lock": dump(self.good)}), Fetcher("3" * 40))

    def test_a_lock_that_is_a_link_or_gone_is_refused(self) -> None:
        # The link points at a file that would pass.
        self.git("checkout", "-q", "-b", "link")
        (self.repo / "pulp.lock").unlink()
        (self.repo / "pulp.lock").symlink_to("real.lock")
        head = self.commit({"real.lock": dump(self.good)}, "link")
        self.git("checkout", "-q", "main")
        self.assertTrue(check.changes_lock(self.repo, head))
        self.refuses("not a regular file .mode 120000", head)
        self.git("checkout", "-q", "-b", "gone")
        self.git("rm", "-q", "pulp.lock")
        self.git("commit", "-q", "-m", "gone")
        head = self.git("rev-parse", "HEAD")
        self.git("checkout", "-q", "main")
        self.assertTrue(check.changes_lock(self.repo, head))
        self.refuses("missing", head)

    def test_a_dropped_platform_needs_the_label(self) -> None:
        for pins, entry in (("sdk", {**self.good["vellum"]["sdk"]["darwin-arm64"]}),
                            ("gpu_runtime", {"digest": "4" * 64})):
            with self.subTest(pins=pins):
                more = json.loads(self.git("show", f"{self.base}:pulp.lock"))
                more["vellum"][pins]["linux-x64"] = entry
                self.git("checkout", "-q", "-B", "main", self.base)
                self.commit({"pulp.lock": dump(more)}, "pin linux-x64")
                self.git("checkout", "-q", "-b", f"drop-{pins}")
                head = self.commit({"pulp.lock": dump(self.good)}, "drop it")
                self.git("checkout", "-q", "main")
                self.refuses(f"drops {pins} linux-x64", head)
                self.judge(head, labels=(check.REMOVAL_LABEL,))
                self.assertIn(f"{pins} linux-x64", "\n".join(self.lines))

    def test_a_lock_change_is_seen_beside_any_number_of_files(self) -> None:
        many = {f"file{i}": "x" for i in range(400)}
        self.assertTrue(check.changes_lock(self.repo, self.propose({**many, "pulp.lock": dump(self.good)})))

    def test_a_lock_that_only_main_changed_is_not_the_pull_requests(self) -> None:
        head = self.propose({"other": "2"})
        self.commit({"pulp.lock": dump(self.good)}, "main pins")
        self.assertFalse(check.changes_lock(self.repo, head))


class EvidenceTests(unittest.TestCase):
    HEAD = "a" * 40

    def fetcher(self, *runs: dict, judged: str | None = "success") -> Fetcher:
        made = Fetcher(self.HEAD)
        for number, change in enumerate(runs, 1):
            made.runs.append({"id": number, "event": "pull_request_target", "path": check.WORKFLOW,
                              "head_sha": self.HEAD, "status": "completed", "conclusion": "success",
                              "repository": {"full_name": check.REPOSITORY}, "html_url": f"run {number}", **change})
            made.steps[number] = [{"name": check.JUDGE_STEP, "conclusion": judged}] if judged else []
        return made

    def test_the_protected_run_of_the_live_head_is_evidence(self) -> None:
        self.assertIn("run 1", check.evidence(self.fetcher({}), PR))

    def test_nothing_else_is(self) -> None:
        for name, message, fetcher in (
                ("no run", "has no run", self.fetcher()),
                ("the pull request's own workflow", "has no run", self.fetcher({"event": "pull_request"})),
                ("another workflow", "has no run", self.fetcher({"path": ".github/workflows/other.yml"})),
                ("an older head", "has no run", self.fetcher({"head_sha": "b" * 40})),
                ("a fork's run", "has no run", self.fetcher({"repository": {"full_name": "x/pulp"}})),
                ("still running", "in_progress", self.fetcher({"status": "in_progress", "conclusion": None})),
                ("a failure", "failure", self.fetcher({"conclusion": "failure"})),
                ("a later failure", "run 2 is failure", self.fetcher({}, {"conclusion": "failure"})),
                ("a lock left alone", "skipped", self.fetcher({}, judged="skipped")),
                ("a run without the step", "missing", self.fetcher({}, judged=None))):
            with self.subTest(name), self.assertRaisesRegex(check.Refusal, message):
                check.evidence(fetcher, PR)

    def test_a_title_edit_after_the_run_does_not_hide_it(self) -> None:
        self.assertIn("run 1", check.evidence(self.fetcher({}, {"conclusion": "skipped"}), PR))

    def test_a_run_against_a_lock_main_no_longer_has_is_stale(self) -> None:
        fetcher = self.fetcher({})
        fetcher.main_lock = "d" * 40
        with self.assertRaisesRegex(check.Refusal, "re-run its job"):
            check.evidence(fetcher, PR)

    def test_a_pull_request_to_another_branch_has_none(self) -> None:
        fetcher = self.fetcher({})
        fetcher.pull["base"]["ref"] = "side"
        with self.assertRaisesRegex(check.Refusal, "does not target main"):
            check.evidence(fetcher, PR)


@unittest.skipIf(yaml is None, "PyYAML is required to check the workflow structure")
class WorkflowTests(unittest.TestCase):
    def setUp(self) -> None:
        self.doc = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))
        self.job = self.doc["jobs"]["check"]

    def test_only_mains_definition_runs_and_every_pull_request_is_routed(self) -> None:
        triggers = self.doc.get("on", self.doc.get(True))
        self.assertEqual(triggers, {"pull_request_target": {
            "branches": ["main"], "types": ["opened", "synchronize", "reopened", "edited"]}})
        self.assertEqual(self.job["if"], "github.event.action != 'edited' || github.event.changes.base")
        self.assertIn("github.event.action == 'edited' && !github.event.changes.base && github.run_id",
                      self.doc["concurrency"]["group"])
        self.assertEqual(self.doc["permissions"], {"contents": "read", "pull-requests": "read"})
        self.assertNotIn("secrets.", WORKFLOW.read_text(encoding="utf-8"))

    def test_only_main_is_checked_out(self) -> None:
        checkouts = [step["with"] for step in self.job["steps"] if "checkout" in step.get("uses", "")]
        self.assertEqual([(c["ref"], c["persist-credentials"]) for c in checkouts], [("main", False)])
        for step in self.job["steps"]:
            for word in ("git checkout", "git switch", "git worktree", "git merge", "${{"):
                self.assertNotIn(word, step.get("run", ""))

    def test_the_evidence_reader_names_this_workflows_job_and_step(self) -> None:
        self.assertEqual(REPO / check.WORKFLOW, WORKFLOW)
        self.assertEqual(self.job["name"], check.JOB)
        judge, upload = self.job["steps"][-2:]
        self.assertEqual((judge["name"], judge["if"]),
                         (check.JUDGE_STEP, "steps.route.outputs.changed == 'true'"))
        self.assertIn("set -euo pipefail", judge["run"])
        self.assertEqual(upload["with"]["name"], "${{ steps.%s.outputs.artifact }}" % judge["id"])


if __name__ == "__main__":
    # The lock named on the command line is only an input CTest can see change.
    unittest.main(argv=sys.argv[:1])
