#!/usr/bin/env python3
"""Tests for review_items.py against a real git repository and recorded comments."""
from __future__ import annotations

import contextlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import review_items as ri  # noqa: E402

GIT_ENV = {"PATH": "/usr/bin:/bin:/opt/homebrew/bin:/usr/local/bin", "HOME": "/nonexistent",
           "GIT_CONFIG_NOSYSTEM": "1", "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t",
           "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t"}
HEAVY = "core/a/include/pulp/a/heavy.hpp"
UMBRELLA = "core/a/include/pulp/a/umbrella.hpp"
CENSUS = "docs/status/consumption-profiles.json"
AGGREGATE = "test/agg.json"
FANOUT_LEDGER = "tools/scripts/header_fanout_guard.json"
HOTSPOT_LEDGER = "tools/scripts/hotspot_edit_guard.json"
HOTSPOT_ID = f"hotspot:{CENSUS}"
FANOUT_ID = f"fanout:{HEAVY}:+30"
CONFIG = """[auto_merge]
reviewer_signers = ["pulp-review", "infra-review2"]
reviewer_stamp_sessions = ["fleet-pass-reviewer-*"]
"""
REVIEWER_STAMP = ("<!-- session: Daniels-Mac-Studio-m3/fleet-pass-reviewer-m3-20261126T045514Z-1 "
                  "agent: pulp-review -->")


def git(root: Path, *args: str) -> str:
    return subprocess.run(["git", "-C", str(root), *args], env=GIT_ENV, capture_output=True,
                          text=True, encoding="utf-8", check=True).stdout


def write(root: Path, rel: str, text: str) -> None:
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def fixture(root: Path) -> None:
    """main with both ledgers; the branch regenerates the census and adds an umbrella include."""
    git(root, "init", "-q", "-b", "main")
    for key, value in (("maintenance.auto", "false"), ("gc.auto", "0"), ("commit.gpgsign", "false")):
        git(root, "config", key, value)
    write(root, "tools/scripts/hotspot_edit_guard.json", json.dumps({
        "schema": "pulp-hotspot-edit-guard/v1",
        "hotspots": [{"mode": "serialized", "path": CENSUS, "writer": "census --write"},
                     {"path": AGGREGATE, "fragments": "test/agg/", "writer": "agg --write"}]}))
    write(root, "tools/scripts/header_fanout_guard.json", json.dumps({
        "schema_version": 1, "headers": [{"path": HEAVY, "max_tus": 5}]}))
    write(root, ".shipyard/config.toml", CONFIG)
    write(root, CENSUS, "{}\n")
    write(root, HEAVY, "#pragma once\nstruct Heavy {};\n")
    write(root, UMBRELLA, "#pragma once\nstruct Umbrella {};\n")
    for i in range(30):
        write(root, f"test/test_u{i}.cpp", '#include <pulp/a/umbrella.hpp>\n')
    write(root, "core/a/src/heavy.cpp", '#include "pulp/a/heavy.hpp"\n')
    git(root, "add", ".")
    git(root, "commit", "-q", "-m", "base")
    git(root, "checkout", "-q", "-b", "topic")


def grow(root: Path, message: str = "regenerate the census and add an umbrella include") -> str:
    write(root, CENSUS, '{"changed": true}\n')
    write(root, UMBRELLA, "#pragma once\n#include <pulp/a/heavy.hpp>\n")
    git(root, "add", ".")
    git(root, "commit", "-q", "-m", message)
    return git(root, "rev-parse", "HEAD").strip()


def verdict(head: str, *accepts: str, login: str = "shipyard-local[bot]", kind: str = "Bot",
            stamp: str = REVIEWER_STAMP, signer: str = "pulp-review", comment_id: int = 1,
            created: str = "2026-11-27T10:00:00Z", updated: str | None = None,
            extra: str = "") -> dict:
    body = "Reviewed.\n" + extra + "".join(f"accept-review-item: {a}\n" for a in accepts)
    body += f"\nreviewer: {signer}\n{stamp}\nverdict: APPROVE head:{head}"
    return {"id": comment_id, "user": {"login": login, "type": kind}, "body": body,
            "created_at": created, "updated_at": updated or created}


class RepoCase(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.addCleanup(self._td.cleanup)
        self.root = Path(self._td.name) / "repo"
        self.root.mkdir()
        fixture(self.root)

    def check(self, head: str, comments: list[dict], *extra: str) -> tuple[int, str]:
        path = Path(self._td.name) / "comments.json"
        path.write_text(json.dumps(comments), encoding="utf-8")
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            rc = ri.main(["review_items.py", "check", "--root", str(self.root), "--base", "main",
                          "--head", head, "--repo", "o/r", "--pr", "7",
                          "--comments-json", str(path), *extra])
        return rc, out.getvalue()


class CheckCli(RepoCase):
    def test_the_branch_has_both_review_items(self) -> None:
        head = grow(self.root)
        items, failures = ri.collect_items(self.root, "main", head)
        self.assertEqual(sorted(i["id"] for i in items), sorted([HOTSPOT_ID, FANOUT_ID]))
        self.assertEqual(failures, [])

    def test_an_unacknowledged_item_fails(self) -> None:
        head = grow(self.root)
        rc, out = self.check(head, [verdict(head)])
        self.assertEqual(rc, 1, out)
        self.assertIn(HOTSPOT_ID, out)
        self.assertIn(FANOUT_ID, out)

    def test_a_partial_acknowledgement_fails_on_the_rest(self) -> None:
        head = grow(self.root)
        rc, out = self.check(head, [verdict(head, HOTSPOT_ID)])
        self.assertEqual(rc, 1, out)
        self.assertIn(f"unaccepted: {FANOUT_ID}", out)

    def test_an_acknowledged_item_passes(self) -> None:
        head = grow(self.root)
        rc, out = self.check(head, [verdict(head, HOTSPOT_ID, FANOUT_ID)])
        self.assertEqual(rc, 0, out)

    def test_an_ack_from_a_non_reviewer_identity_is_ignored(self) -> None:
        head = grow(self.root)
        accepts = (HOTSPOT_ID, FANOUT_ID)
        cases = {
            "a human account": verdict(head, *accepts, login="danielraffel", kind="User"),
            "a user account named like the App": verdict(head, *accepts, kind="User"),
            "the Actions bot (pull request code)": verdict(head, *accepts, login="github-actions[bot]"),
            "an author session": verdict(head, *accepts, stamp=REVIEWER_STAMP.replace(
                "fleet-pass-reviewer-", "fleet-author-")),
            "no session stamp": verdict(head, *accepts, stamp=""),
            "a stamp-like variant": verdict(head, *accepts, stamp=REVIEWER_STAMP.replace(
                "<!-- session:", "<!--  session:")),
            "an unlisted signer": verdict(head, *accepts, signer="someone-else"),
            "an edited comment": verdict(head, *accepts, updated="2026-11-27T11:00:00Z"),
        }
        for name, comment in cases.items():
            with self.subTest(name):
                rc, out = self.check(head, [comment])
                self.assertEqual(rc, 1, out)
                self.assertIn("no qualifying reviewer verdict", out)

    def test_an_ack_for_a_different_head_is_ignored(self) -> None:
        head = grow(self.root)
        other = "0" * 40
        rc, out = self.check(head, [verdict(other, HOTSPOT_ID, FANOUT_ID)])
        self.assertEqual(rc, 1, out)
        # The same acknowledgement on an earlier head of the same branch does
        # not carry to the next one either.
        write(self.root, "README.md", "x\n")
        git(self.root, "add", "README.md")
        git(self.root, "commit", "-q", "-m", "another commit")
        later = git(self.root, "rev-parse", "HEAD").strip()
        rc, out = self.check(later, [verdict(head, HOTSPOT_ID, FANOUT_ID)])
        self.assertEqual(rc, 1, out)

    def test_the_trailers_still_accept_without_any_verdict(self) -> None:
        head = grow(self.root, "regenerate\n\nSerialized-Hotspot: " + CENSUS + " reason=single writer\n"
                    f"Fanout-Grow: {HEAVY} reason=\"intended\"")
        rc, out = self.check(head, [])
        self.assertEqual(rc, 0, out)
        self.assertIn("accepted by a commit trailer", out)

    def test_quoted_or_fenced_acks_do_not_count(self) -> None:
        head = grow(self.root)
        lines = f"accept-review-item: {HOTSPOT_ID}\naccept-review-item: {FANOUT_ID}\n"
        quoted = "".join("> " + line + "\n" for line in lines.splitlines())
        for name, pasted in (("fenced", "```\n" + lines + "```\n"), ("quoted", quoted)):
            with self.subTest(name):
                rc, out = self.check(head, [verdict(head, extra=pasted)])
                self.assertEqual(rc, 1, out)
        # The same lines outside the fence do count.
        rc, out = self.check(head, [verdict(head, extra="```\nlog\n```\n" + lines)])
        self.assertEqual(rc, 0, out)

    def test_acks_hidden_from_a_reader_do_not_count(self) -> None:
        head = grow(self.root)
        lines = f"accept-review-item: {HOTSPOT_ID}\naccept-review-item: {FANOUT_ID}\n"
        indented = "".join("    " + line + "\n" for line in lines.splitlines())
        cases = {
            "fence closed by a shorter fence": "````\n```\n" + lines + "````\n",
            "fence closed by another character": "```\n~~~\n" + lines + "```\n",
            "html comment": "<!--\n" + lines + "-->\n",
            "pre block": "<pre>\n" + lines + "</pre>\n",
            "indented code": indented,
        }
        for name, pasted in cases.items():
            with self.subTest(name):
                rc, out = self.check(head, [verdict(head, extra=pasted)])
                self.assertEqual(rc, 1, out)
        # A fence closed by an equal fence ends the hidden region.
        rc, out = self.check(head, [verdict(head, extra="```\nlog\n```\n" + lines)])
        self.assertEqual(rc, 0, out)

    def test_a_reviewer_line_inside_a_fence_is_not_a_signature(self) -> None:
        head = grow(self.root)
        body = verdict(head, HOTSPOT_ID, FANOUT_ID, signer="not-a-signer")
        body["body"] = body["body"].replace(
            "reviewer: not-a-signer", "```\nreviewer: pulp-review\n```\nreviewer: not-a-signer")
        rc, out = self.check(head, [body])
        self.assertEqual(rc, 1, out)

    def test_a_second_session_stamp_disqualifies_the_verdict(self) -> None:
        head = grow(self.root)
        second = "<!-- session: host/author-session-1 -->\n"
        rc, out = self.check(head, [verdict(head, HOTSPOT_ID, FANOUT_ID, stamp=REVIEWER_STAMP + "\n" + second)])
        self.assertEqual(rc, 1, out)
        self.assertIn("more than one session stamp", out)

    def test_the_newest_qualifying_verdict_decides(self) -> None:
        head = grow(self.root)
        older = verdict(head, HOTSPOT_ID, FANOUT_ID, comment_id=1, created="2026-11-27T10:00:00Z")
        newer = verdict(head, comment_id=2, created="2026-11-27T12:00:00Z")
        rc, out = self.check(head, [older, newer])
        self.assertEqual(rc, 1, out)
        rc, out = self.check(head, [newer | {"id": 1, "created_at": "2026-11-27T09:00:00Z",
                                             "updated_at": "2026-11-27T09:00:00Z"},
                                    older | {"id": 2}])
        self.assertEqual(rc, 0, out)

    def test_a_base_config_without_reviewer_keys_fails_closed(self) -> None:
        head = grow(self.root)
        write(self.root, ".shipyard/config.toml", "[auto_merge]\nreviewer_signers = [\"pulp-review\"]\n")
        rc, out = self.check(head, [verdict(head, HOTSPOT_ID, FANOUT_ID)])
        self.assertEqual(rc, 2, out)
        self.assertIn("reviewer_stamp_sessions", out)

    def test_a_short_head_is_refused(self) -> None:
        head = grow(self.root)
        rc, out = self.check(head[:12], [])
        self.assertEqual(rc, 2, out)

    def test_post_status_posts_failure_and_writes_the_marker(self) -> None:
        head = grow(self.root)
        marker = Path(self._td.name) / "posted"
        posted: list[list[str]] = []
        original = ri.gh_json
        ri.gh_json = lambda args: posted.append(args) or {}
        try:
            rc, out = self.check(head, [verdict(head, HOTSPOT_ID, FANOUT_ID)], "--post-status",
                                 "--posted-marker", str(marker))
            self.assertEqual(rc, 0, out)
            self.assertFalse(marker.exists(), "an accepted head posts nothing")
            rc, out = self.check(head, [verdict(head)], "--post-status", "--posted-marker", str(marker))
            self.assertEqual(rc, 1, out)
        finally:
            ri.gh_json = original
        self.assertTrue(marker.exists(), out)
        self.assertEqual(len(posted), 1)
        args = posted[0]
        self.assertIn(f"repos/o/r/statuses/{head}", args)
        self.assertIn("state=failure", args)
        self.assertIn("context=review-verdict", args)
        description = next(a for a in args if a.startswith("description="))
        self.assertLessEqual(len(description) - len("description="), ri.DESCRIPTION_LIMIT)

    def test_a_failed_post_writes_no_marker(self) -> None:
        head = grow(self.root)
        marker = Path(self._td.name) / "posted"

        def refuse(args: list[str]) -> None:
            raise ri.ReviewItemError("HTTP 500")

        original = ri.gh_json
        ri.gh_json = refuse
        try:
            rc, out = self.check(head, [verdict(head)], "--post-status", "--posted-marker", str(marker))
        finally:
            ri.gh_json = original
        self.assertEqual(rc, 2, out)
        self.assertFalse(marker.exists(), out)

class HardFailures(RepoCase):
    """A guard's outright refusal fails the check whatever the verdict says."""

    def commit(self, message: str = "change") -> str:
        git(self.root, "add", "--all")
        git(self.root, "commit", "-q", "-m", message)
        return git(self.root, "rev-parse", "HEAD").strip()

    def accept_all(self, head: str) -> list[dict]:
        items, _ = ri.collect_items(self.root, "main", head)
        return [verdict(head, *[i["id"] for i in items])]

    def test_a_missing_tracked_header_fails_even_when_every_item_is_accepted(self) -> None:
        git(self.root, "rm", "-q", HEAVY)
        head = self.commit("remove the heavy header but keep its ledger entry")
        rc, out = self.check(head, self.accept_all(head))
        self.assertEqual(rc, 1, out)
        self.assertIn("no longer exists", out)

    def test_a_fragment_hotspot_edit_fails_even_when_every_item_is_accepted(self) -> None:
        write(self.root, AGGREGATE, "{}\n")
        head = self.commit("re-add the split aggregate")
        rc, out = self.check(head, self.accept_all(head))
        self.assertEqual(rc, 1, out)
        self.assertIn(f"hotspot edit refused: {AGGREGATE}", out)

    def test_a_ledger_edit_cannot_hide_a_fragment_hotspot_edit(self) -> None:
        # The head drops the aggregate from its own registry, so the head's
        # guard passes; the default branch's registry still refuses it.
        write(self.root, HOTSPOT_LEDGER, json.dumps({
            "schema": "pulp-hotspot-edit-guard/v1",
            "hotspots": [{"mode": "serialized", "path": CENSUS, "writer": "census --write"}]}))
        write(self.root, AGGREGATE, "{}\n")
        head = self.commit("unregister the aggregate and edit it")
        rc, out = self.check(head, self.accept_all(head))
        self.assertEqual(rc, 1, out)
        self.assertIn(f"hotspot edit refused: {AGGREGATE}", out)

    def test_a_raised_ceiling_in_the_head_ledger_is_still_measured_against_main(self) -> None:
        write(self.root, FANOUT_LEDGER, json.dumps({
            "schema_version": 1, "headers": [{"path": HEAVY, "max_tus": 500}]}))
        head = grow(self.root, "raise the ceiling and add an umbrella include")
        rc, out = self.check(head, [verdict(head, HOTSPOT_ID, f"ledger:{FANOUT_LEDGER}")])
        self.assertEqual(rc, 1, out)
        self.assertIn(f"unaccepted: {FANOUT_ID}", out)

    def test_removing_a_header_with_its_ledger_entry_is_a_ledger_review_item(self) -> None:
        git(self.root, "rm", "-q", HEAVY, "core/a/src/heavy.cpp")
        write(self.root, FANOUT_LEDGER, json.dumps({
            "schema_version": 1, "headers": [{"path": UMBRELLA, "max_tus": 100}]}))
        head = self.commit("remove the heavy header and its ledger entry")
        rc, out = self.check(head, [verdict(head)])
        self.assertEqual(rc, 1, out)
        self.assertIn(f"unaccepted: ledger:{FANOUT_LEDGER}", out)
        rc, out = self.check(head, [verdict(head, f"ledger:{FANOUT_LEDGER}")])
        self.assertEqual(rc, 0, out)

    def test_the_ledgers_come_from_the_base_ref_not_the_working_tree(self) -> None:
        head = grow(self.root)
        # An uncommitted, looser ledger in the checkout changes nothing.
        write(self.root, FANOUT_LEDGER, json.dumps({
            "schema_version": 1, "headers": [{"path": HEAVY, "max_tus": 500}]}))
        items, _ = ri.collect_items(self.root, "main", head)
        self.assertIn(FANOUT_ID, [i["id"] for i in items])

    def test_a_header_main_tracks_after_the_branch_point_is_not_missing(self) -> None:
        newer = "core/a/include/pulp/a/newer.hpp"
        git(self.root, "checkout", "-q", "main")
        write(self.root, newer, "#pragma once\n")
        write(self.root, FANOUT_LEDGER, json.dumps({
            "schema_version": 1, "headers": [{"path": HEAVY, "max_tus": 5},
                                             {"path": newer, "max_tus": 5}]}))
        self.commit("main tracks a new header")
        git(self.root, "checkout", "-q", "topic")
        write(self.root, "README.md", "x\n")
        head = self.commit("unrelated change on the older branch")
        items, failures = ri.collect_items(self.root, "main", head)
        self.assertEqual(failures, [])
        rc, out = self.check(head, [])
        self.assertEqual(rc, 0, out)

    def test_a_hard_failure_posts_a_failure_status(self) -> None:
        write(self.root, AGGREGATE, "{}\n")
        head = self.commit("re-add the split aggregate")
        posted: list[list[str]] = []
        original = ri.gh_json
        ri.gh_json = lambda args: posted.append(args) or {}
        try:
            rc, out = self.check(head, [], "--post-status")
        finally:
            ri.gh_json = original
        self.assertEqual(rc, 1, out)
        self.assertEqual(len(posted), 1, out)
        self.assertIn("state=failure", posted[0])


class ItemsRoundTrip(RepoCase):
    def test_the_printed_lines_pasted_into_a_verdict_satisfy_check(self) -> None:
        head = grow(self.root)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = ri.main(["review_items.py", "items", "--root", str(self.root), "--base", "main",
                          "--head", head])
        self.assertEqual(rc, 0, out.getvalue())
        pasted = "".join(line + "\n" for line in out.getvalue().splitlines()
                         if line.startswith("accept-review-item:"))
        self.assertEqual(pasted.count("accept-review-item:"), 2, out.getvalue())
        rc, check_out = self.check(head, [verdict(head, extra=pasted)])
        self.assertEqual(rc, 0, out.getvalue() + check_out)


class Parsing(unittest.TestCase):
    POLICY = {"signers": ["pulp-review"], "sessions": ["fleet-pass-reviewer-*"]}

    def test_acks_a_reader_sees_inside_a_quote_or_list_code_do_not_count(self) -> None:
        line = "accept-review-item: x"
        for name, body in {
            "lazy quote continuation": "> quoted\n" + line + "\n",
            "quote runs on to a second line": "> quoted\nplain\n" + line + "\n",
            "fence in a list item": "- item\n\n    ```\n  " + line + "\n    ```\n",
            "script block": "<script>\n" + line + "\n</script>\n",
            "style block": "<style>\n" + line + "\n</style>\n",
            "next-line separator": "code\x85" + line + "\n",
            "line separator": "text\u2028" + line + "\n",
        }.items():
            with self.subTest(name):
                self.assertEqual(ri.accepted_ids(body), set())
        self.assertEqual(ri.accepted_ids("> quoted\n\n" + line + "\n"), {"x"})
        self.assertEqual(ri.accepted_ids("a\r\n" + line + "\r\n"), {"x"})

    def test_a_stamp_variant_next_to_the_canonical_stamp_is_refused(self) -> None:
        head = "d" * 40
        variant = REVIEWER_STAMP + "\n<!--  Session: host/x -->"
        why = ri.disqualification(verdict(head, stamp=variant), head, self.POLICY)
        self.assertIn("non-canonical", why)

    def test_an_unexpected_exception_exits_two_not_one(self) -> None:
        original = ri.cmd_items
        ri.cmd_items = lambda a: (_ for _ in ()).throw(TypeError("boom"))
        try:
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(ri.main(["review_items.py", "items"]), 2)
        finally:
            ri.cmd_items = original

    def test_a_closing_fence_indented_four_spaces_does_not_close(self) -> None:
        line = "accept-review-item: x\n"
        self.assertEqual(ri.accepted_ids("```log\n    ```\n" + line + "```\n"), set())
        self.assertEqual(ri.accepted_ids("```log\n   ```\n" + line), {"x"})

    def test_a_hold_written_with_an_uppercase_head_still_decides(self) -> None:
        head = "e" * 40
        approve = verdict(head, comment_id=1, created="2026-11-27T10:00:00Z")
        hold = verdict(head, comment_id=2, created="2026-11-27T11:00:00Z")
        hold["body"] = hold["body"].replace("verdict: APPROVE head:" + head, "verdict: HOLD head:" + head.upper())
        found, _ = ri.deciding_verdict([approve, hold], head, self.POLICY)
        self.assertIsNone(found)

    def test_a_hold_newer_than_the_approve_decides(self) -> None:
        head = "a" * 40
        approve = verdict(head, comment_id=1, created="2026-11-27T10:00:00Z")
        hold = verdict(head, comment_id=2, created="2026-11-27T11:00:00Z")
        hold["body"] = hold["body"].replace("verdict: APPROVE", "verdict: HOLD")
        found, why = ri.deciding_verdict([approve, hold], head, self.POLICY)
        self.assertIsNone(found)
        self.assertIn("HOLD", why[0])
        later = verdict(head, comment_id=3, created="2026-11-27T12:00:00Z")
        found, _ = ri.deciding_verdict([approve, hold, later], head, self.POLICY)
        self.assertEqual(found["id"], 3)

    def test_an_edited_newer_approve_does_not_bring_back_an_older_one(self) -> None:
        head = "b" * 40
        older = verdict(head, comment_id=1, created="2026-11-27T10:00:00Z")
        newer = verdict(head, comment_id=2, created="2026-11-27T11:00:00Z", updated="2026-11-27T11:30:00Z")
        found, why = ri.deciding_verdict([older, newer], head, self.POLICY)
        self.assertIsNone(found)
        self.assertIn("edited", why[0])

    def test_a_sha256_head_is_a_full_head(self) -> None:
        head = "c" * 64
        self.assertEqual(ri.approve_head(f"x\nverdict: APPROVE head:{head}"), head)
        self.assertIsNone(ri.approve_head("x\nverdict: APPROVE head:" + "c" * 63))
        self.assertIsNone(ri.approve_head("x\nverdict: APPROVE head:" + "c" * 41))
        found, _ = ri.deciding_verdict([verdict(head)], head, self.POLICY)
        self.assertIsNotNone(found)

    def test_a_fence_closes_only_on_an_equal_or_longer_fence_of_its_own_character(self) -> None:
        line = "accept-review-item: x\n"
        self.assertEqual(ri.accepted_ids("````\n```\n" + line + "````\n"), set())
        self.assertEqual(ri.accepted_ids("```\n~~~\n" + line + "```\n"), set())
        self.assertEqual(ri.accepted_ids("```\nlog\n````\n" + line), {"x"})

    def test_gh_json_flattens_paginated_arrays(self) -> None:
        original = subprocess.run
        subprocess.run = lambda *a, **k: subprocess.CompletedProcess(a, 0, '[{"id":1}]\n[{"id":2}]', "")
        try:
            self.assertEqual(ri.gh_json(["x"]), [{"id": 1}, {"id": 2}])
        finally:
            subprocess.run = original

    def test_glob_match_stays_within_one_segment(self) -> None:
        self.assertTrue(ri.glob_match("fleet-pass-reviewer-*", "fleet-pass-reviewer-m3-1"))
        self.assertFalse(ri.glob_match("fleet-pass-reviewer-*", "fleet-pass-reviewer-x/evil"))
        self.assertFalse(ri.glob_match("fleet-pass-reviewer-*", "author-fleet-pass-reviewer-1"))


class WorkflowShape(unittest.TestCase):
    """The review-item steps must not be skippable once Shipyard has posted success."""

    @classmethod
    def setUpClass(cls) -> None:
        text = (Path(__file__).resolve().parents[2] / ".github/workflows/review-verdict.yml").read_text(encoding="utf-8")
        job = text[text.index("\n  review-verdict:\n"):]
        job = job[:job.index("\n  backfill") if "\n  backfill" in job else len(job)]
        cls.steps = {}
        for block in job.split("\n      - name: ")[1:]:
            name, _, body = block.partition("\n")
            cls.steps[name.strip()] = body

    def step(self, name: str) -> str:
        return self.steps[name]

    def test_the_allowed_head_is_read_even_when_the_posting_step_failed(self) -> None:
        self.assertIn("\n        if: always()\n", self.step("Find the head Shipyard's rule allowed"))

    def test_the_outputs_are_written_before_any_validation_exit(self) -> None:
        run = self.step("Find the head Shipyard's rule allowed")
        self.assertLess(run.index('echo "head=$head"'), run.index("exit 1"))

    def run_step(self, name: str, out_text: str | None, head: str = "", *, gh: str = "", files: dict | None = None,
                 env: dict | None = None) -> tuple[int, str, str]:
        """Run a step's script as GitHub runs `shell: bash` (`-eo pipefail`) with a fake `gh`;
        (exit code, $GITHUB_OUTPUT, gh calls). `gh` is extra shell run for each call, before it
        is logged; `files` are written under the step's working directory."""
        body = self.step(name)
        script = body.split("        run: |\n", 1)[1]
        script = "\n".join(line[10:] if line.startswith("          ") else line for line in script.splitlines())
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            (tmp_path / "gh").write_text(
                '#!/bin/sh\necho "$@" >> "$RUNNER_TEMP/gh-calls"\n' + gh + "\n", encoding="utf-8")
            (tmp_path / "gh").chmod(0o755)
            if out_text is not None:
                (tmp_path / "review-verdict.txt").write_text(out_text, encoding="utf-8")
            for rel, content in (files or {}).items():
                (tmp_path / rel).parent.mkdir(parents=True, exist_ok=True)
                (tmp_path / rel).write_text(content, encoding="utf-8")
            run_env = {"PATH": f"{tmp}:/usr/bin:/bin", "RUNNER_TEMP": tmp, "GITHUB_OUTPUT": str(tmp_path / "out"),
                       "GITHUB_REPOSITORY": "o/r", "HEAD_SHA": head, "RUN_URL": "u", "GH_TOKEN": "t"} | (env or {})
            result = subprocess.run(["/bin/bash", "--noprofile", "--norc", "-eo", "pipefail", "-c", script],
                                    env=run_env, cwd=tmp, capture_output=True, text=True, encoding="utf-8")
            output = (tmp_path / "out").read_text(encoding="utf-8") if (tmp_path / "out").exists() else ""
            calls = (tmp_path / "gh-calls").read_text(encoding="utf-8") if (tmp_path / "gh-calls").exists() else ""
            return result.returncode, output, calls + result.stdout + result.stderr

    FIND = "Find the head Shipyard's rule allowed"
    REFUSE = "Refuse the head when the review-item rule could not run"

    def test_find_reads_a_sha1_and_a_sha256_head(self) -> None:
        for head in ("a" * 40, "b" * 64):
            rc, output, _ = self.run_step(
                self.FIND, f"review-verdict: success on {head}\nreview-verdict: PR #7: allowed: ok\n")
            self.assertEqual(rc, 0)
            self.assertIn(f"head={head}\n", output)
            self.assertIn("prs=7 ", output)

    def test_find_fails_when_success_names_no_readable_head(self) -> None:
        rc, output, _ = self.run_step(self.FIND, "review-verdict: success on abc123\n")
        self.assertEqual(rc, 1)
        self.assertIn("head=\n", output)

    def test_find_fails_on_two_different_success_heads(self) -> None:
        text = f"review-verdict: success on {'a' * 40}\nreview-verdict: success on {'b' * 40}\n"
        rc, output, _ = self.run_step(self.FIND, text)
        self.assertEqual(rc, 1)
        self.assertIn("head=\n", output)

    def test_find_writes_its_outputs_before_failing_on_a_head_with_no_pull_request(self) -> None:
        rc, output, _ = self.run_step(self.FIND, f"review-verdict: success on {'a' * 40}\n")
        self.assertEqual(rc, 1)
        self.assertIn(f"head={'a' * 40}\n", output)

    def test_find_with_no_output_file_allows_nothing(self) -> None:
        rc, output, _ = self.run_step(self.FIND, None)
        self.assertEqual(rc, 0)
        self.assertIn("head=\n", output)

    def test_refuse_reads_the_head_itself_when_the_find_step_wrote_none(self) -> None:
        for head in ("a" * 40, "b" * 64):
            rc, _, calls = self.run_step(self.REFUSE, f"review-verdict: success on {head}\n")
            self.assertEqual(rc, 1)
            self.assertIn(f"statuses/{head}", calls)
            self.assertIn("state=failure", calls)

    def test_refuse_refuses_every_distinct_success_head(self) -> None:
        text = f"review-verdict: success on {'a' * 40}\nreview-verdict: success on {'b' * 40}\n"
        rc, _, calls = self.run_step(self.REFUSE, text)
        self.assertEqual(rc, 1)
        self.assertIn("a" * 40, calls)
        self.assertIn("b" * 40, calls)

    def test_refuse_posts_nothing_when_shipyard_allowed_no_head(self) -> None:
        rc, _, calls = self.run_step(self.REFUSE, "review-verdict: HOLD on x\n")
        self.assertEqual(rc, 0)
        self.assertNotIn("state=failure", calls)

    def test_refuse_cannot_name_an_unreadable_success_and_fails(self) -> None:
        rc, _, calls = self.run_step(self.REFUSE, "review-verdict: success on nonsense\n")
        self.assertEqual(rc, 1)
        self.assertNotIn("state=failure", calls)

    ITEMS = "Require the verdict to accept every review item"
    OWN_PENDING = "pending|judging review items for head aaaaaaaaaaaa (run 1.1)"
    HASH = "a" * 40

    def items_step(self, exit_code: int, status: str, *, marker: bool = False) -> tuple[int, str]:
        fake = ("import sys\nargs = sys.argv\n"
                + ("open(args[args.index('--posted-marker') + 1], 'w').write('x')\n" if marker else "")
                + f"sys.exit({exit_code})\n")
        gh = f'case "$*" in *commits/*) echo "{status}";; esac'
        rc, _, calls = self.run_step(
            self.ITEMS, None, self.HASH, gh=gh, files={"tools/scripts/review_items.py": fake},
            env={"PYTHON": "python3", "PRS": "7", "EVENT_NAME": "issue_comment", "BASE_BRANCH": "main",
                 "GITHUB_RUN_ID": "1", "GITHUB_RUN_ATTEMPT": "1"})
        return rc, calls

    def test_success_is_restored_only_while_the_status_is_still_our_pending(self) -> None:
        rc, calls = self.items_step(0, self.OWN_PENDING)
        self.assertEqual(rc, 0, calls)
        self.assertIn("state=success", calls)

    def test_success_is_not_restored_over_another_runs_pending(self) -> None:
        rc, calls = self.items_step(0, "pending|judging review items for head aaaaaaaaaaaa (run 2.1)")
        self.assertEqual(rc, 0, calls)
        self.assertNotIn("state=success", calls)

    def test_success_is_not_restored_over_a_hold_posted_meanwhile(self) -> None:
        rc, calls = self.items_step(0, "failure|not approved")
        self.assertEqual(rc, 0, calls)
        self.assertNotIn("state=success", calls)

    def test_a_crash_exit_one_without_a_posted_failure_fails_the_step(self) -> None:
        rc, calls = self.items_step(1, self.OWN_PENDING)
        self.assertNotEqual(rc, 0, calls)
        self.assertNotIn("state=success", calls)

    def test_a_refusal_with_its_failure_posted_does_not_fail_a_comment_run(self) -> None:
        rc, calls = self.items_step(1, "failure|x", marker=True)
        self.assertEqual(rc, 0, calls)

    def test_refuse_still_refuses_the_other_heads_when_one_post_fails(self) -> None:
        text = f"review-verdict: success on {'a' * 40}\nreview-verdict: success on {'b' * 40}\n"
        rc, _, calls = self.run_step(self.REFUSE, text, gh='case "$*" in *' + "a" * 40 + '*) exit 1;; esac')
        self.assertEqual(rc, 1)
        self.assertIn("statuses/" + "b" * 40, calls)

    def test_the_refuse_step_runs_after_any_failure_or_cancel(self) -> None:
        self.assertIn("\n        if: failure() || cancelled()\n", self.step(self.REFUSE))

    def test_the_backfill_leaves_a_cancelled_head_pending_and_has_room_to_finish(self) -> None:
        text = (Path(__file__).resolve().parents[2] / ".github/workflows/review-verdict.yml").read_text(encoding="utf-8")
        backfill = text[text.index("\n  backfill-review-verdict:"):]
        self.assertIn("if: cancelled()", backfill)
        self.assertIn("state=pending", backfill[backfill.index("if: cancelled()"):])
        minutes = int(backfill.split("timeout-minutes: ", 1)[1].split()[0])
        self.assertGreaterEqual(minutes, 90)

    def test_the_head_is_held_on_every_event(self) -> None:
        body = self.step("Hold the head while its review items are judged")
        condition = [line for line in body.splitlines() if line.strip().startswith("if:")][0]
        self.assertNotIn("pull_request_target", condition)

    def test_an_accepted_head_gets_its_success_back_on_every_event(self) -> None:
        run = self.step("Require the verdict to accept every review item")
        self.assertLess(run.index("state=success"), run.index('"$EVENT_NAME" = pull_request_target'))


class BackfillRestore(unittest.TestCase):
    """The backfill job restores a head's success only over its own pending hold."""

    STEP = "Post review-verdict for every open pull request"
    HEAD = "a" * 40
    GH = r"""#!/bin/sh
echo "$@" >> "$RUNNER_TEMP/gh-calls"
case "$*" in
  *"pulls?state=open"*) echo 7 ;;
  *"-X POST"*statuses/*)
    case "$*" in
      *state=pending*)
        for arg in "$@"; do
          case "$arg" in description=*) printf '%s' "${arg#description=}" > "$RUNNER_TEMP/pending"; esac
        done ;;
    esac ;;
  *commits/*) if [ -n "$TAMPER" ]; then echo "$TAMPER"; else echo "pending|$(cat "$RUNNER_TEMP/pending")"; fi ;;
esac
"""

    def run_backfill(self, tamper: str = "") -> tuple[int, str]:
        text = (Path(__file__).resolve().parents[2] / ".github/workflows/review-verdict.yml").read_text(encoding="utf-8")
        job = text[text.index("\n  backfill-review-verdict:"):]
        body = job.split("\n      - name: " + self.STEP + "\n", 1)[1]
        script = body.split("        run: |\n", 1)[1].split("\n      - name: ", 1)[0]
        script = "\n".join(line[10:] if line.startswith("          ") else line for line in script.splitlines())
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bin_dir = tmp_path / "bin"
            bin_dir.mkdir()
            fakes = {
                "gh": self.GH,
                "base64": "#!/bin/sh\ncat\n",
                "timeout": "#!/bin/sh\nshift\nexec \"$@\"\n",
                "git": "#!/bin/sh\nexit 0\n",
                "py": ("#!/bin/sh\ncase \"$*\" in\n"
                       f"  *review_verdict_status*) echo 'review-verdict: success on {self.HEAD}' ;;\n"
                       "  *review_items*) exit 0 ;;\nesac\n"),
            }
            for name, content in fakes.items():
                (bin_dir / name).write_text(content, encoding="utf-8")
                (bin_dir / name).chmod(0o755)
            (tmp_path / "pulp-base").mkdir()
            env = {"PATH": f"{bin_dir}:/usr/bin:/bin", "RUNNER_TEMP": tmp, "GITHUB_REPOSITORY": "o/r",
                   "GITHUB_RUN_ID": "1", "GITHUB_RUN_ATTEMPT": "1", "GH_TOKEN": "t", "RUN_URL": "u",
                   "BASE_BRANCH": "main", "PYTHON": str(bin_dir / "py"), "TAMPER": tamper}
            result = subprocess.run(["/bin/bash", "--noprofile", "--norc", "-e", "-c", script], env=env, cwd=tmp,
                                    capture_output=True, text=True, encoding="utf-8")
            calls = (tmp_path / "gh-calls").read_text(encoding="utf-8") if (tmp_path / "gh-calls").exists() else ""
            return result.returncode, calls + result.stdout + result.stderr

    def test_an_accepted_head_gets_its_success_back_over_its_own_hold(self) -> None:
        rc, output = self.run_backfill()
        self.assertEqual(rc, 0, output)
        self.assertIn("state=success", output)
        self.assertNotIn("unbound variable", output)

    def test_success_is_not_restored_over_another_runs_hold(self) -> None:
        rc, output = self.run_backfill("pending|judging review items for head aaaaaaaaaaaa (run 2.1 PR #7)")
        self.assertNotIn("state=success", output)
        self.assertIn("review-verdict status changed while judging", output)


if __name__ == "__main__":
    unittest.main()
