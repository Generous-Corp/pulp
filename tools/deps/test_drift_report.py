#!/usr/bin/env python3
"""Tests for tools/deps/drift_report.py. No network: every lookup is replaced."""

from __future__ import annotations

import contextlib
import io
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "deps"))
import audit  # noqa: E402
import drift_report as dr  # noqa: E402

PIN_SHA = "a" * 40
MOVED_SHA = "b" * 40


def dep(kind: str = "git-tag", ref: str = "v1.2.0", name: str = "lib", **upstream) -> dict:
    return {"name": name, "version": ref, "repository": "https://github.com/o/r",
            "upstream": {"kind": kind, "ref": ref, **upstream}}


def tag_listing(*tags: str) -> str:
    return "\n".join(f"{i:040x}\trefs/tags/{tag}" for i, tag in enumerate(tags))


def check(item: dict, *, refs: str | Exception = "", released: str | None | Exception = None) -> dict:
    def ls_remote(repo, *patterns, options=()):
        if isinstance(refs, Exception):
            raise refs
        return refs

    def latest_release(repo):
        if isinstance(released, Exception):
            raise released
        return released

    with mock.patch.object(audit, "run_git_ls_remote", ls_remote), \
         mock.patch.object(audit, "github_latest_release", latest_release):
        return dr.check_dependency(item, sleep=lambda _: None)


def item(name: str = "lib", state: str = "current", in_line: str | None = "v1.2.0",
         overall: str | None = "v1.2.0", attempted: bool = True, pinned: str = "v1.2.0",
         detail: str = "") -> dict:
    return dr.row(name, pinned, state, detail, attempted=attempted,
                  latest_in_line=in_line, latest_overall=overall)


class CheckTests(unittest.TestCase):
    def test_pin_equal_to_branch_tip_is_current(self) -> None:
        branch = dep("git-branch", "main", commit=PIN_SHA)
        self.assertEqual(check(branch, refs=f"{PIN_SHA}\trefs/heads/main")["state"], "current")
        self.assertEqual(check(branch, refs=f"{MOVED_SHA}\trefs/heads/main")["state"], "behind")

    def test_branch_with_no_recorded_commit_is_not_checked(self) -> None:
        row = check(dep("git-branch", "master") | {"version": "2021-03-27"}, refs="ignored")
        self.assertEqual((row["state"], row["attempted"]), ("not_checked", False))

    def test_commit_pin_behind_the_tip_is_not_reported_missing(self) -> None:
        row = check(dep("git-commit", PIN_SHA), refs=f"{MOVED_SHA}\tHEAD")
        self.assertEqual(row["state"], "not_checked")
        self.assertIn("age not compared", row["detail"])
        self.assertEqual(check(dep("git-commit", PIN_SHA), refs=f"{PIN_SHA}\tHEAD")["state"], "current")

    def test_reports_both_the_pinned_line_and_the_newest_major(self) -> None:
        row = check(dep(ref="v3.6.2"), released="mbedtls-4.3.0",
                    refs=tag_listing("v3.6.2", "mbedtls-3.6.8", "v3.7.0", "mbedtls-4.3.0",
                                     "v3.6.9-rc1", "mbedos-16.03-release"))
        self.assertEqual(row["state"], "behind")
        self.assertEqual(row["latest_in_line"], "mbedtls-3.6.8")
        self.assertEqual(row["latest_overall"], "mbedtls-4.3.0")

    def test_fourth_version_part_and_build_number_count(self) -> None:
        for pin, later in (("v24.0.3.1", "v24.0.3.2"), ("v3.8.1_build_84", "v3.8.1_build_90")):
            row = check(dep(ref=pin), refs=tag_listing(pin, later))
            self.assertEqual((row["state"], row["latest_in_line"]), ("behind", later))

    def test_tag_order_fallback_keeps_to_the_pinned_tag_prefix(self) -> None:
        row = check(dep(ref="mbedtls-3.6.0"), released=None,
                    refs=tag_listing("mbedtls-3.6.0", "mbedos-16.03-release"))
        self.assertEqual((row["state"], row["latest_overall"]), ("current", "mbedtls-3.6.0"))
        self.assertIn("higher tag in another series: mbedos-16.03-release, not compared", row["detail"])

    def test_lower_tag_in_another_series_is_not_mentioned(self) -> None:
        row = check(dep(ref="v3.6.0"), released=None,
                    refs=tag_listing("v3.6.0", "mbedtls-2.28.0"))
        self.assertNotIn("another series", row["detail"])

    def test_date_version_is_not_compared_as_a_commit(self) -> None:
        row = check(dep("git-branch", "master") | {"version": "20260101"},
                    refs=f"{PIN_SHA}\trefs/heads/master")
        self.assertEqual((row["state"], row["attempted"]), ("not_checked", False))

    def test_older_release_answer_is_not_behind(self) -> None:
        row = check(dep(), refs=tag_listing("v1.1.0", "v1.2.0"), released="v1.1.0")
        self.assertEqual(row["state"], "current")

    def test_prerelease_release_answer_is_ignored(self) -> None:
        row = check(dep(), refs=tag_listing("v1.2.0"), released="v2.0.0-alpha.1")
        self.assertEqual((row["state"], row["latest_overall"]), ("current", "v1.2.0"))

    def test_failed_lookup_is_neither_current_nor_missing(self) -> None:
        failure = audit.GitLookupFailed("git ls-remote: CalledProcessError")
        for item_ in (dep(), dep("git-commit", PIN_SHA), dep("git-branch", "main", commit=PIN_SHA),
                      dep("github_release", "v1.2.0")):
            self.assertEqual(check(item_, refs=failure)["state"], "lookup_failed", item_)

    def test_git_failure_raises_out_of_the_real_lookup(self) -> None:
        error = subprocess.CalledProcessError(128, ["git"])
        with mock.patch.object(audit.subprocess, "run", side_effect=error):
            self.assertEqual(dr.check_dependency(dep(), sleep=lambda _: None)["state"], "lookup_failed")
            self.assertTrue(audit.upstream_status(dep()).startswith("lookup failed"))

    def test_transient_failure_is_retried(self) -> None:
        answers = [audit.GitLookupFailed("x"), tag_listing("v1.2.0")]

        def ls_remote(repo, *patterns, options=()):
            answer = answers.pop(0)
            if isinstance(answer, Exception):
                raise answer
            return answer

        with mock.patch.object(audit, "run_git_ls_remote", ls_remote), \
             mock.patch.object(audit, "github_latest_release", return_value=None):
            self.assertEqual(dr.check_dependency(dep(), sleep=lambda _: None)["state"], "current")

    def test_rate_limit_with_unrankable_tags_is_not_current(self) -> None:
        limited = audit.ReleaseLookupUnavailable("403")
        row = check(dep(ref="r183"), refs=tag_listing("r183", "r184"), released=limited)
        self.assertEqual(row["state"], "lookup_failed")
        with mock.patch.object(audit, "run_git_ls_remote", return_value=tag_listing("r183")), \
             mock.patch.object(audit, "github_latest_release", side_effect=limited):
            status = audit.upstream_status(dep(ref="r183"))
        self.assertIn("lookup failed", status)
        self.assertNotEqual(status, "present")

    def test_rate_limit_still_proves_behind_from_a_newer_tag_in_line(self) -> None:
        row = check(dep(), refs=tag_listing("v1.2.0", "v1.2.1"),
                    released=audit.ReleaseLookupUnavailable("403"))
        self.assertEqual((row["state"], row["latest_overall"]), ("behind", None))

    def test_unchecked_kinds_are_listed(self) -> None:
        for kind in ("none", "url-snapshot"):
            self.assertEqual(check(dep(kind))["state"], "not_checked")
        markdown = dr.render_markdown([check(dep("none", name="vendored"))], "now")
        self.assertIn("1 not checked", markdown)
        self.assertIn("| vendored |", markdown)


class CommandLineTests(unittest.TestCase):
    def test_only_the_literal_false_writes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            report = Path(td) / "r.json"
            report.write_text('{"generated": "now", "rows": []}', encoding="utf-8")
            for value, dry in (("false", False), ("False", False), ("true", True), ("yes", True), ("", True)):
                with mock.patch.object(dr, "publish", return_value=0) as publish_:
                    dr.main(["publish", "--report", str(report), "--dry-run-value", value])
                self.assertIs(publish_.call_args.args[2], dry, value)


class FakeApi:
    repo = "o/r"

    def __init__(self, issues=()):
        self.issues = list(issues)
        self.writes: list[tuple[str, str, dict]] = []

    def search_issues(self, query):
        return self.issues

    def call(self, method, path, body=None, query=None):
        self.writes.append((method, path, body))

    def comments(self):
        return [b["body"] for _, path, b in self.writes if path.endswith("/comments")]


def tracker(state: dict | None, status: str = "open", author: str = "github-actions[bot]") -> dict:
    body = "old report\n" + (dr.state_comment(state) if state is not None else "")
    return {"number": 7, "title": dr.ISSUE_TITLE, "state": status, "user": {"login": author}, "body": body}


def publish(rows: list[dict], issue: dict | None, ref: str = "refs/heads/main",
            dry_run: bool = False) -> tuple[int, FakeApi]:
    api = FakeApi([issue] if issue else [])
    with contextlib.redirect_stdout(io.StringIO()):
        code = dr.publish({"generated": "now", "rows": rows}, {"GITHUB_REF": ref}, dry_run, api)
    return code, api


def stored(api: FakeApi) -> dict:
    return dr.read_state(next(b["body"] for _, _, b in api.writes if b and "body" in b and "deps-drift-state" in b["body"]))


class PublishTests(unittest.TestCase):
    def test_newly_behind_posts_one_comment_then_stays_quiet(self) -> None:
        rows = [item("a", "behind", "v1.2.1"), item("b", "behind", "v1.2.4")]
        _, first = publish(rows, tracker({"a": {"state": "current"}, "b": {"state": "current"}}))
        self.assertEqual(len(first.comments()), 1)
        self.assertIn("newly behind: a v1.2.0 -> v1.2.1", first.comments()[0])
        self.assertIn("newly behind: b", first.comments()[0])
        # Saving the state first would lose the alert if the comment then failed.
        self.assertEqual([m for m, _, _ in first.writes], ["POST", "PATCH"])
        _, second = publish(rows, tracker(stored(first)))
        self.assertEqual(second.comments(), [])

    def test_a_newer_patch_on_an_already_behind_row_is_news(self) -> None:
        before = {"lib": {"state": "behind", "latest_in_line": "v1.2.1"}}
        _, api = publish([item(state="behind", in_line="v1.2.2")], tracker(before))
        self.assertIn("newer in the pinned line: lib v1.2.1 -> v1.2.2", api.comments()[0])
        _, api = publish([item(state="behind", in_line="v1.2.1", overall="v9.0.0")], tracker(before))
        self.assertEqual(api.comments(), [])

    def test_date_versioned_releases_do_not_repeat_the_alert(self) -> None:
        before = {"lib": {"state": "behind", "latest_in_line": "v2026.10.2"}}
        _, api = publish([item(state="behind", in_line="v2026.12.23")], tracker(before))
        self.assertEqual(api.comments(), [])

    def test_lookup_that_starts_failing_is_news_once_and_keeps_the_last_answer(self) -> None:
        before = {"lib": {"state": "behind", "latest_in_line": "v1.2.1"}}
        failed = [item(state="lookup_failed", in_line=None), item("other")]
        _, first = publish(failed, tracker(before))
        self.assertIn("lookup started failing: lib", first.comments()[0])
        self.assertEqual(stored(first)["lib"], {"state": "behind", "latest_in_line": "v1.2.1", "failing": True})
        _, second = publish(failed, tracker(stored(first)))
        self.assertEqual(second.comments(), [])
        _, third = publish([item(state="behind", in_line="v1.2.1"), item("other")], tracker(stored(first)))
        self.assertEqual(third.comments(), [])

    def test_total_failure_leaves_the_issue_and_its_state_alone(self) -> None:
        rows = [item(state="lookup_failed"), item("vendored", "not_checked", attempted=False)]
        code, api = publish(rows, tracker({"lib": {"state": "behind"}}))
        self.assertEqual((code, api.writes), (1, []))

    def test_closes_only_when_everything_checked_is_current(self) -> None:
        current = [item(), item("vendored", "not_checked", attempted=False)]
        _, api = publish(current, tracker({"lib": {"state": "behind"}}))
        self.assertIn(("PATCH", "/issues/7", {"state": "closed", "state_reason": "completed"}), api.writes)
        _, api = publish([item(), item("b", "lookup_failed")], tracker({}))
        self.assertNotIn("closed", [b.get("state") for _, _, b in api.writes])
        _, api = publish(current, tracker({}, status="closed"))
        self.assertEqual(api.writes, [])

    def test_drift_returning_reopens_and_reports(self) -> None:
        _, api = publish([item(state="behind", in_line="v1.2.1")],
                         tracker({"lib": {"state": "current"}}, status="closed"))
        self.assertEqual(len(api.comments()), 1)
        self.assertEqual([b.get("state") for m, _, b in api.writes if m == "PATCH"], ["open"])

    def test_first_run_records_a_baseline_without_a_comment(self) -> None:
        _, api = publish([item(state="behind", in_line="v1.2.1")], tracker(None))
        self.assertEqual(api.comments(), [])
        self.assertEqual(stored(api)["lib"]["state"], "behind")

    def test_same_title_issue_from_someone_else_is_never_written(self) -> None:
        _, api = publish([item(state="behind")], tracker({}, author="stranger"))
        self.assertEqual([(m, p) for m, p, _ in api.writes], [("POST", "/issues")])

    def test_dry_run_and_other_branches_write_nothing(self) -> None:
        rows = [item(state="behind", in_line="v1.2.1")]
        for kwargs in ({"dry_run": True}, {"ref": "refs/heads/topic"}):
            _, api = publish(rows, tracker({}), **kwargs)
            self.assertEqual(api.writes, [], kwargs)

    def test_partial_search_answer_writes_nothing(self) -> None:
        api = dr.IssueApi("o/r", "token", "https://api.invalid")
        answer = io.BytesIO(b'{"incomplete_results": true, "items": []}')
        report = {"generated": "now", "rows": [item(state="behind")]}
        with mock.patch.object(dr.urllib.request, "urlopen", return_value=answer), \
             mock.patch.object(api, "call") as write, self.assertRaises(RuntimeError):
            dr.publish(report, {"GITHUB_REF": "refs/heads/main"}, False, api)
        write.assert_not_called()

    def test_state_survives_hostile_names(self) -> None:
        state = {"x --> y <!-- @team": {"state": "current"}}
        comment = dr.state_comment(state)
        self.assertEqual(comment.count("-->"), 1)
        self.assertEqual(dr.read_state("text\n" + comment), state)
        self.assertNotIn("@team", dr.plain("@team | <b>"))


if __name__ == "__main__":
    unittest.main()
