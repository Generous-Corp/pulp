#!/usr/bin/env python3
"""Tests for tools/ci/a2t_repin.py: when the re-pin PR opens, and when it does not."""
from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import a2t_repin as rp  # noqa: E402

LIMIT = 512
REVS = [f"{i:040x}" for i in range(1, 400)]  # oldest first


class FakeGitHub:
    def __init__(self, prs: list[dict] | None = None, comments: list[dict] | None = None) -> None:
        self.prs = prs or []
        self.comments = comments or []
        self.posted: list[tuple[str, dict]] = []

    def __call__(self, args: list[str], stdin: str | None = None) -> object:
        url = next(a for a in args if a.startswith("/repos/"))
        page = int(next((a.split("=")[1] for a in args if a.startswith("page=")), "1"))
        if url.endswith("/pulls"):
            return self.prs[(page - 1) * rp.PAGE_SIZE:page * rp.PAGE_SIZE]
        if url.endswith("/comments") and "GET" in args:
            return self.comments[(page - 1) * rp.PAGE_SIZE:page * rp.PAGE_SIZE]
        self.posted.append((url, json.loads(stdin or "{}")))
        return {}


class Opener:
    def __init__(self) -> None:
        self.calls: list[tuple[str, int, int]] = []

    def __call__(self, base: str, count: int, limit: int) -> str:
        self.calls.append((base, count, limit))
        return f"opened {rp.BRANCH_PREFIX}-{base[:10]}"


def repin_pr(number: int = 7) -> dict:
    return {"number": number, "base": {"ref": "main"},
            "head": {"ref": f"{rp.BRANCH_PREFIX}-abc", "repo": {"full_name": "o/r"}}}


def bot_comment(body: str, login: str = "shipyard-local[bot]") -> dict:
    return {"body": body, "user": {"login": login}}


def run(count: int, gh: FakeGitHub, opener: Opener, write: bool = True) -> str:
    return rp.reconcile(count, LIMIT, lambda: REVS[:count], "o/r", gh, opener, write=write)


class ThresholdTests(unittest.TestCase):
    def test_below_60_percent_does_nothing(self) -> None:
        gh, op = FakeGitHub(), Opener()
        self.assertEqual(run(307, gh, op), "none")  # 307 < 307.2
        self.assertEqual(op.calls, [])
        self.assertEqual(gh.posted, [])

    def test_at_60_percent_opens_the_repin(self) -> None:
        gh, op = FakeGitHub(), Opener()
        self.assertTrue(run(308, gh, op).startswith("opened "))
        base = REVS[308 - 128 - 1]
        self.assertEqual(op.calls, [(base, 308, LIMIT)])

    def test_new_base_leaves_a_quarter_of_the_window(self) -> None:
        for count in (308, 340, 385):
            revs = REVS[:count]
            base = rp.plan(revs, LIMIT)
            self.assertEqual(len(revs) - revs.index(base) - 1, 128)

    def test_a_window_smaller_than_the_retained_share_cannot_be_repinned(self) -> None:
        self.assertIsNone(rp.plan(REVS[:100], LIMIT))


class DuplicateAndAlertTests(unittest.TestCase):
    def test_no_duplicate_while_one_is_open(self) -> None:
        gh, op = FakeGitHub([repin_pr()]), Opener()
        self.assertEqual(run(330, gh, op), "pr-open #7")
        self.assertEqual(op.calls, [])
        self.assertEqual(gh.posted, [])

    def test_unrelated_open_prs_do_not_count(self) -> None:
        gh, op = FakeGitHub([{"number": 3, "head": {"ref": "feature/x"}}]), Opener()
        self.assertTrue(run(330, gh, op).startswith("opened "))

    def test_at_70_percent_with_the_pr_open_it_alerts_once(self) -> None:
        gh, op = FakeGitHub([repin_pr()]), Opener()
        count = 359  # 359 >= 358.4
        self.assertEqual(run(count, gh, op), "alert #7")
        self.assertEqual(op.calls, [])
        url, body = gh.posted[0]
        self.assertEqual(url, "/repos/o/r/issues/7/comments")
        self.assertIn(rp.ALERT_MARKER, body["body"])
        self.assertIn("384", body["body"])
        # The next pass finds its own marker and stays quiet.
        again = FakeGitHub([repin_pr()], comments=[bot_comment(body["body"])])
        self.assertEqual(run(count, again, op), "pr-open #7")
        self.assertEqual(again.posted, [])

    def test_just_under_70_percent_with_the_pr_open_does_not_alert(self) -> None:
        gh = FakeGitHub([repin_pr()])
        self.assertEqual(run(358, gh, Opener()), "pr-open #7")
        self.assertEqual(gh.posted, [])


class TrustTests(unittest.TestCase):
    def test_a_fork_with_the_matching_prefix_does_not_suppress_the_repin(self) -> None:
        fork = repin_pr(9)
        fork["head"]["repo"] = {"full_name": "attacker/r"}
        gh, op = FakeGitHub([fork]), Opener()
        self.assertTrue(run(330, gh, op).startswith("opened "))
        self.assertEqual(gh.posted, [])

    def test_a_pr_not_based_on_main_does_not_count(self) -> None:
        other = repin_pr(9)
        other["base"] = {"ref": "release"}
        self.assertTrue(run(330, FakeGitHub([other]), Opener()).startswith("opened "))

    def test_a_genuine_repin_is_found_beyond_the_first_page(self) -> None:
        filler = [{"number": i, "head": {"ref": "feature/x"}, "base": {"ref": "main"}}
                  for i in range(rp.PAGE_SIZE)]
        gh, op = FakeGitHub(filler + [repin_pr(150)]), Opener()
        self.assertEqual(run(330, gh, op), "pr-open #150")

    def test_an_untrusted_comment_does_not_acknowledge_the_alert(self) -> None:
        forged = FakeGitHub([repin_pr()], comments=[bot_comment(rp.ALERT_MARKER, "someone")])
        self.assertEqual(run(359, forged, Opener()), "alert #7")
        self.assertEqual(len(forged.posted), 1)

    def test_a_trusted_marker_beyond_the_first_page_deduplicates(self) -> None:
        filler = [bot_comment("hi", "someone") for _ in range(rp.PAGE_SIZE)]
        gh = FakeGitHub([repin_pr()], comments=filler + [bot_comment(rp.ALERT_MARKER)])
        self.assertEqual(run(359, gh, Opener()), "pr-open #7")
        self.assertEqual(gh.posted, [])

    def test_dry_run_posts_nothing_even_when_an_alert_is_due(self) -> None:
        gh = FakeGitHub([repin_pr()])
        self.assertIn("dry run", run(359, gh, Opener(), write=False))
        self.assertEqual(gh.posted, [])


class MeasureTrustTests(unittest.TestCase):
    def test_the_supplied_checkout_is_not_imported(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            planted = Path(tmp) / "tools" / "scripts"
            planted.mkdir(parents=True)
            marker = Path(tmp) / "ran"
            (planted / "gpu_trace_overhead_acceptance.py").write_text(
                f"open({str(marker)!r}, 'w').write('x')\nA2T_SCOPE_HISTORY_LIMIT = 1\n",
                encoding="utf-8")
            sys.modules.pop("gpu_trace_overhead_acceptance", None)
            try:
                rp.measure(Path(tmp))
            except Exception:
                pass  # no git history there; only the import matters
            self.assertFalse(marker.exists(), "measure imported code from the supplied checkout")


class RewriteTests(unittest.TestCase):
    def test_rewrite_changes_only_the_history_base_in_the_real_file(self) -> None:
        text = (ROOT / rp.PIN_FILE).read_text(encoding="utf-8")
        new = "f" * 40
        out = rp.rewrite(text, new)
        diff = [(a, b) for a, b in zip(text.splitlines(), out.splitlines()) if a != b]
        self.assertEqual(len(diff), 1)
        self.assertTrue(diff[0][1].startswith("A2T_SCOPE_HISTORY_BASE"))
        self.assertIn(new, diff[0][1])
        self.assertEqual(re.findall(r'A2T_SCOPE_BASE = "(\w+)"', out),
                         re.findall(r'A2T_SCOPE_BASE = "(\w+)"', text))
        self.assertIn("A2T_SCOPE_HISTORY_LIMIT = 512", out)

    def test_rewrite_refuses_a_file_without_exactly_one_pin(self) -> None:
        line = 'A2T_SCOPE_HISTORY_BASE = "' + "a" * 40 + '"\n'
        for text in ("", line * 2):
            with self.assertRaises(ValueError):
                rp.rewrite(text, "b" * 40)


class DryRunCliTests(unittest.TestCase):
    def test_open_pr_requires_a_workdir(self) -> None:
        proc = subprocess.run([sys.executable, str(HERE / "a2t_repin.py"), "--repo-path", ".",
                               "--repo", "o/r", "--open-pr"], capture_output=True, text=True, encoding="utf-8", timeout=60)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("--workdir", proc.stderr)


if __name__ == "__main__":
    unittest.main()
