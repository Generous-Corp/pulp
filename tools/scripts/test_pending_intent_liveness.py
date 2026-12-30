#!/usr/bin/env python3
"""Tests for pending_intent_liveness.py — the time-based backstop that catches
a positive version intent the version-at-land bot never applied.

Load-bearing behavior: a positive ``Version-Bump: <surface>=<level>`` intent
after the newest ``Version-Bump-Applied`` marker must ALARM once it is older
than the grace window, and must stay quiet when (a) it is younger than the
window, (b) it has since been applied (a newer marker exists), (c) there is no
intent at all (a no-intent fix/feat is the stranded-fix DETECTOR's job, not
this alarm's — they must not double-fire), or (d) the only intent lives on a
re-sync merge commit (``--no-merges`` scoping).
"""
from __future__ import annotations

import contextlib
import io
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import unittest.mock
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import pending_intent_liveness as pil  # noqa: E402


def _git(repo: Path, *args: str) -> None:
    subprocess.run(["git", "-C", str(repo), *args], check=True,
                   capture_output=True, text=True)


def _rev(repo: Path, ref: str = "HEAD") -> str:
    return subprocess.run(["git", "-C", str(repo), "rev-parse", ref],
                          capture_output=True, text=True, check=True).stdout.strip()


def _ct(repo: Path, ref: str = "HEAD") -> int:
    return int(subprocess.run(
        ["git", "-C", str(repo), "show", "-s", "--format=%ct", ref],
        capture_output=True, text=True, check=True).stdout)


class GraceAboveCoalescingWindowTests(unittest.TestCase):
    """version-at-land holds a new bump PR up to COALESCE_WINDOW_MINUTES after
    the last bump landed; the scheduled drain then opens it within 15 minutes
    and the PR still has to validate in the merge queue. A grace at or under
    that sum would page on a healthy coalesced bump."""

    DRAIN_CADENCE_MINUTES = 15
    QUEUE_VALIDATION_MINUTES = 45

    def test_the_default_grace_clears_the_coalescing_window(self) -> None:
        import version_at_land as val
        floor = (val.COALESCE_WINDOW_MINUTES + self.DRAIN_CADENCE_MINUTES
                 + self.QUEUE_VALIDATION_MINUTES)
        self.assertGreater(pil.DEFAULT_GRACE_MINUTES, floor)

    def test_both_workflows_read_the_same_spacing(self) -> None:
        """13843-r1-f4: the alarm and the drain read one spacing value, so a
        repository variable that changes it moves both deadlines together."""
        root = Path(__file__).resolve().parents[2] / ".github/workflows"
        pattern = re.compile(r"PULP_RELEASE_MIN_SPACING_MINUTES: (\$\{\{.*\}\})")
        found = [pattern.findall((root / name).read_text(encoding="utf-8"))
                 for name in ("version-at-land.yml", "pending-intent-liveness.yml")]
        self.assertEqual(len(found[0]), 1, found)
        self.assertEqual(found[0], found[1])

    def test_the_workflow_grace_matches_the_script_default(self) -> None:
        wf = (Path(__file__).resolve().parents[2]
              / ".github/workflows/pending-intent-liveness.yml").read_text(encoding="utf-8")
        self.assertIn(f'default: "{pil.DEFAULT_GRACE_MINUTES}"', wf)
        self.assertIn(f"|| '{pil.DEFAULT_GRACE_MINUTES}' }}}}", wf)


class LivenessAlarmTests(unittest.TestCase):
    def setUp(self) -> None:
        self.repo = Path(tempfile.mkdtemp(prefix="pulp-liveness-"))
        self._n = 0
        cfg = HERE / "versioning.json"
        (self.repo / "tools/scripts").mkdir(parents=True)
        shutil.copy(cfg, self.repo / "tools/scripts/versioning.json")
        self.cfg = self.repo / "tools/scripts/versioning.json"
        _git(self.repo, "init", "-q", "-b", "main")
        _git(self.repo, "config", "user.email", "t@t")
        _git(self.repo, "config", "user.name", "t")
        _git(self.repo, "config", "commit.gpgsign", "false")
        (self.repo / "CMakeLists.txt").write_text("project(Pulp VERSION 0.1.0)\n")
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m", "seed")

    def tearDown(self) -> None:
        shutil.rmtree(self.repo, ignore_errors=True)

    def _commit(self, msg: str, f: str = "core/runtime/src/x.cpp") -> str:
        self._n += 1
        p = self.repo / f
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(f"// {msg} {self._n}\nint x{self._n}(){{return {self._n};}}\n")
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m", msg)
        return _rev(self.repo)

    def _commit_after_first_intent(self, msg: str, f: str, minutes: int) -> None:
        """Commit with a committer date `minutes` after the first intent."""
        import os
        when = f"{self._intent_epoch + minutes * 60} +0000"
        env = dict(os.environ, GIT_COMMITTER_DATE=when, GIT_AUTHOR_DATE=when)
        p = self.repo / f
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(f"// {msg}\n", encoding="utf-8")
        subprocess.run(["git", "-C", str(self.repo), "add", "-A"],
                       check=True, env=env)
        subprocess.run(["git", "-C", str(self.repo), "commit", "-q", "-m", msg],
                       check=True, env=env, capture_output=True)

    def _marker(self, ver: str) -> str:
        self._n += 1
        (self.repo / f"marker{self._n}.txt").write_text(ver)
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m",
             f"chore: bump versions\n\nVersion-Bump-Applied: sdk={ver}\n")
        return _rev(self.repo)

    def _assess(self, now_off_min: int, grace: int = 45,
                route: str = "pr") -> dict:
        started = self._intent_epoch
        return pil.assess(self.repo, self.cfg, "HEAD", grace_minutes=grace,
                          now_epoch=started + now_off_min * 60, route=route)

    def _merge_feature(self, msg: str, f: str, *, commit_off_min: int,
                       land_off_min: int) -> None:
        """Land a feature-branch commit made at `commit_off_min` by a merge
        commit made at `land_off_min` (offsets from the first intent)."""
        import os
        _git(self.repo, "checkout", "-q", "-b", f"feat{self._n}")
        self._n += 1
        when = f"{self._intent_epoch + commit_off_min * 60} +0000"
        env = dict(os.environ, GIT_COMMITTER_DATE=when, GIT_AUTHOR_DATE=when)
        p = self.repo / f
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(f"// {msg}\n", encoding="utf-8")
        for args in (["add", "-A"], ["commit", "-q", "-m", msg]):
            subprocess.run(["git", "-C", str(self.repo), *args], check=True,
                           env=env, capture_output=True)
        branch = subprocess.run(
            ["git", "-C", str(self.repo), "rev-parse", "--abbrev-ref", "HEAD"],
            capture_output=True, text=True, encoding="utf-8",
            check=True).stdout.strip()
        _git(self.repo, "checkout", "-q", "main")
        when = f"{self._intent_epoch + land_off_min * 60} +0000"
        env = dict(os.environ, GIT_COMMITTER_DATE=when, GIT_AUTHOR_DATE=when)
        subprocess.run(["git", "-C", str(self.repo), "merge", "-q", "--no-ff",
                        "-m", f"Merge {branch}", branch],
                       check=True, env=env, capture_output=True)

    def test_aged_intent_alarms(self) -> None:
        self._marker("0.1.0")
        self._commit("feat(core): new API\n\nVersion-Bump: sdk=minor\n")
        self._intent_epoch = _ct(self.repo)
        r = self._assess(now_off_min=60)
        self.assertTrue(r["overdue"], "aged pending intent must alarm")
        self.assertEqual(r["overdue"][0]["surface"], "sdk")

    def test_fresh_intent_is_quiet(self) -> None:
        self._marker("0.1.0")
        self._commit("feat(core): new API\n\nVersion-Bump: sdk=minor\n")
        self._intent_epoch = _ct(self.repo)
        r = self._assess(now_off_min=5)
        self.assertFalse(r["overdue"], "within-grace intent must not alarm")
        self.assertTrue(r["pending"], "within-grace intent should be reported pending")

    def test_held_plugin_patch_has_a_24_hour_bound(self) -> None:
        self._marker("0.1.0")
        self._commit("fix(plugin): tweak skill\n\nVersion-Bump: plugin=patch\n",
                     f".agents/skills/demo/SKILL.md")
        self._intent_epoch = _ct(self.repo)
        self.assertFalse(self._assess(now_off_min=23 * 60)["overdue"])
        self.assertTrue(self._assess(now_off_min=25 * 60)["overdue"])

    def test_sdk_intent_keeps_the_old_bound(self) -> None:
        self._marker("0.1.0")
        self._commit("feat(core): new API\n\nVersion-Bump: sdk=minor\n")
        self._intent_epoch = _ct(self.repo)
        self.assertTrue(self._assess(now_off_min=60)["overdue"])

    def test_plugin_patch_with_sdk_intent_keeps_the_old_bound(self) -> None:
        self._marker("0.1.0")
        self._commit("fix(plugin): tweak skill\n\nVersion-Bump: plugin=patch\n",
                     ".agents/skills/demo/SKILL.md")
        self._commit("fix(core): tweak SDK\n\nVersion-Bump: sdk=patch\n")
        self._intent_epoch = _ct(self.repo)
        result = self._assess(now_off_min=60)
        self.assertTrue(result["overdue"])

    def test_held_plugin_patch_has_margin_for_the_bump_pr_to_validate(self) -> None:
        """Landed just after a drain and held a full day, the bump PR still
        needs the normal grace to open and validate."""
        self._marker("0.1.0")
        self._commit("fix(plugin): tweak skill\n\nVersion-Bump: plugin=patch\n",
                     ".agents/skills/demo/SKILL.md")
        self._intent_epoch = _ct(self.repo)
        self.assertFalse(self._assess(now_off_min=24 * 60 + 45, grace=210)["overdue"])
        self.assertFalse(self._assess(now_off_min=24 * 60 + 209, grace=210)["overdue"])
        self.assertTrue(self._assess(now_off_min=24 * 60 + 211, grace=210)["overdue"])

    def test_held_plugin_patch_ages_from_the_landed_unit_not_the_commit(self) -> None:
        """A PR commit made 7 hours before its merge lands is held from the
        merge, the clock the drain decision uses."""
        import os
        self._marker("0.1.0")
        base = _rev(self.repo)
        _git(self.repo, "checkout", "-q", "-b", "feature")
        self._commit("fix(plugin): tweak skill\n\nVersion-Bump: plugin=patch\n",
                     ".agents/skills/demo/SKILL.md")
        commit_epoch = _ct(self.repo)
        _git(self.repo, "checkout", "-q", "main")
        land_epoch = commit_epoch + 7 * 3600
        when = f"{land_epoch} +0000"
        env = dict(os.environ, GIT_COMMITTER_DATE=when, GIT_AUTHOR_DATE=when)
        subprocess.run(["git", "-C", str(self.repo), "merge", "-q", "--no-ff",
                        "-m", "Merge feature", "feature"],
                       check=True, env=env, capture_output=True)
        self.assertNotEqual(_rev(self.repo), base)
        self._intent_epoch = commit_epoch
        # land + 17.5 h is commit + 24.5 h: held, not overdue.
        r = self._assess(now_off_min=int(24.5 * 60), grace=210)
        self.assertFalse(r["overdue"], r)
        # land + 24 h + 209 min is commit + 31 h + 209 min: still inside the
        # bound measured from the landing, past it if measured from the commit.
        r = self._assess(now_off_min=7 * 60 + 24 * 60 + 209, grace=210)
        self.assertFalse(r["overdue"], r)
        # Land + 24 h + 211 min is overdue.
        self.assertTrue(self._assess(now_off_min=7 * 60 + 24 * 60 + 211, grace=210)["overdue"])

    def test_restart_clock_is_the_unheld_landing_not_its_commit(self) -> None:
        """An SDK PR whose commit predates its merge by hours restarts the
        plugin grace at the merge."""
        self._marker("0.1.0")
        self._commit("fix(plugin): tweak skill\n\nVersion-Bump: plugin=patch\n",
                     ".agents/skills/demo/SKILL.md")
        self._intent_epoch = _ct(self.repo)
        self._merge_feature("fix(core): y\n\nVersion-Bump: sdk=patch\n",
                            "core/runtime/src/y.cpp", commit_off_min=60, land_off_min=600)
        # Landed at +600 min: +600+209 is inside the normal 210 min grace
        # (counted from the commit at +60 it would be 749 min over).
        r = self._assess(now_off_min=600 + 209, grace=210)
        self.assertFalse([x for x in r["overdue"] if x["surface"] == "plugin"], r)
        self.assertTrue(self._assess(now_off_min=600 + 211, grace=210)["overdue"])

    def test_unheld_arrival_after_the_deadline_keeps_the_alarm(self) -> None:
        """Once a held patch is past its 24 h + grace deadline, a later SDK
        intent must not reset the clock and clear the alarm."""
        self._marker("0.1.0")
        self._commit("fix(plugin): tweak skill\n\nVersion-Bump: plugin=patch\n",
                     ".agents/skills/demo/SKILL.md")
        self._intent_epoch = _ct(self.repo)
        deadline = 24 * 60 + 210
        self.assertTrue(self._assess(now_off_min=deadline + 5, grace=210)["overdue"])
        self._commit_after_first_intent(
            "fix(core): y\n\nVersion-Bump: sdk=patch\n", "core/runtime/src/y.cpp",
            deadline + 60)
        r = self._assess(now_off_min=deadline + 61, grace=210)
        self.assertIn("plugin", {x["surface"] for x in r["overdue"]}, r)

    def test_direct_route_never_holds_so_keeps_the_normal_grace(self) -> None:
        self._marker("0.1.0")
        self._commit("fix(plugin): tweak skill\n\nVersion-Bump: plugin=patch\n",
                     ".agents/skills/demo/SKILL.md")
        self._intent_epoch = _ct(self.repo)
        self.assertTrue(self._assess(now_off_min=300, grace=210,
                                     route="direct")["overdue"])
        self.assertFalse(self._assess(now_off_min=300, grace=210,
                                      route="pr")["overdue"])

    def test_sdk_arrival_restarts_the_held_plugin_patch_clock(self) -> None:
        """A plugin patch held 300 minutes is not overdue the minute an SDK
        intent lands: the patch now rides that bump and gets the normal grace
        from the SDK intent's land time."""
        self._marker("0.1.0")
        self._commit("fix(plugin): tweak skill\n\nVersion-Bump: plugin=patch\n",
                     ".agents/skills/demo/SKILL.md")
        self._intent_epoch = _ct(self.repo)
        self.assertFalse(self._assess(now_off_min=300, grace=210)["overdue"])
        self._commit_after_first_intent(
            "fix(core): y\n\nVersion-Bump: sdk=patch\n", "core/runtime/src/y.cpp", 300)
        r = self._assess(now_off_min=301, grace=210)
        self.assertFalse(r["overdue"], r)
        self.assertEqual({row["surface"] for row in r["pending"]},
                         {"plugin", "sdk"})
        self.assertTrue(self._assess(now_off_min=300 + 211, grace=210)["overdue"])

    def test_plugin_minor_after_a_held_patch_restarts_the_clock(self) -> None:
        self._marker("0.1.0")
        self._commit("fix(plugin): tweak skill\n\nVersion-Bump: plugin=patch\n",
                     ".agents/skills/demo/SKILL.md")
        self._intent_epoch = _ct(self.repo)
        self._commit_after_first_intent(
            "feat(plugin): new hook\n\nVersion-Bump: plugin=minor\n",
            ".agents/skills/demo/b.md", 300)
        r = self._assess(now_off_min=301, grace=210)
        self.assertFalse(r["overdue"], r)
        self.assertTrue(self._assess(now_off_min=300 + 211, grace=210)["overdue"])

    def test_applied_intent_is_quiet(self) -> None:
        self._marker("0.1.0")
        self._commit("feat(core): new API\n\nVersion-Bump: sdk=minor\n")
        self._intent_epoch = _ct(self.repo)
        self._marker("0.2.0")  # bot applied it — newer marker moves the base past it
        r = self._assess(now_off_min=60)
        self.assertFalse(r["overdue"], "an applied intent must not alarm")

    def test_no_intent_fixfeat_is_quiet(self) -> None:
        # A user-facing fix/feat with NO intent is the stranded-fix detector's
        # job; this alarm must stay quiet so the two don't double-fire.
        self._marker("0.1.0")
        d = self._commit("feat(core): change with no intent trailer")
        self._intent_epoch = _ct(self.repo, d)
        r = self._assess(now_off_min=60)
        self.assertFalse(r["overdue"], "no-intent fix/feat is not this alarm's concern")

    def test_merge_only_intent_is_quiet(self) -> None:
        # Intent that only exists on a re-sync MERGE commit is not an authored
        # release intent (--no-merges scoping), so it must not alarm.
        self._marker("0.1.0")
        base = _rev(self.repo)
        _git(self.repo, "checkout", "-q", "-b", "side")
        self._commit("chore(core): side work")
        _git(self.repo, "checkout", "-q", "main")
        _git(self.repo, "merge", "--no-ff", "-q", "side", "-m",
             "Merge side into main\n\nVersion-Bump: sdk=minor\n")
        self._intent_epoch = _ct(self.repo)
        r = self._assess(now_off_min=60)
        self.assertFalse(r["overdue"], "merge-commit-only intent must not alarm")

    def test_no_marker_yet_is_quiet(self) -> None:
        # Before the first apply there is no established "processed up to here"
        # line; the alarm stays quiet (the flip canary bootstraps the marker).
        self._commit("feat(core): new API\n\nVersion-Bump: sdk=minor\n")
        self._intent_epoch = _ct(self.repo)
        r = self._assess(now_off_min=600)
        self.assertIsNone(r["base"])
        self.assertFalse(r["overdue"])


class SpacingAlignedLivenessTests(unittest.TestCase):
    """13843-r1-f4: on the PR route the alarm counts its grace from when
    release spacing makes an intent eligible, measured from the intent's
    landing on main and the last verified bump landing, the same clocks the
    drain uses."""

    setUp = LivenessAlarmTests.setUp
    tearDown = LivenessAlarmTests.tearDown
    _marker = LivenessAlarmTests._marker
    _merge_feature = LivenessAlarmTests._merge_feature

    BUMP_AT_MIN = 420  # the last verified bump lands 7 h after the commit

    def _fixture(self) -> int:
        """A feat committed at 0, merged one minute after a bump that landed
        at BUMP_AT_MIN. Returns the epoch of minute 0."""
        self._marker("0.1.0")
        self._intent_epoch = _ct(self.repo) + 3600
        self._merge_feature("feat(core): new API\n\nVersion-Bump: sdk=minor\n",
                            "core/runtime/src/late.cpp", commit_off_min=0,
                            land_off_min=self.BUMP_AT_MIN + 1)
        return self._intent_epoch

    def _assess(self, zero: int, at_min: int, *, spacing: int,
                bump_known: bool = True, failed: bool = False) -> dict:
        bump = zero + self.BUMP_AT_MIN * 60 if bump_known else None
        return pil.assess(self.repo, self.cfg, "HEAD", grace_minutes=210,
                          now_epoch=zero + at_min * 60, route="pr",
                          spacing_minutes=spacing,
                          landing_reader=lambda repo, cfg, head: bump,
                          spacing_reader=lambda r, c, h, t, m, now:
                          (None if t is None else t + (60 if failed else m) * 60,
                           "failed" if failed else "published"))

    def test_a_late_merged_intent_waits_for_spacing_eligibility(self) -> None:
        zero = self._fixture()
        landed = self.BUMP_AT_MIN + 1
        # An hour after it merged, the healthy drain still has five hours to
        # wait: not overdue.
        self.assertFalse(self._assess(zero, landed + 60, spacing=360)["overdue"])
        # Overdue only after spacing + grace from the bump landing.
        due = self.BUMP_AT_MIN + 360 + 210
        self.assertFalse(self._assess(zero, due - 1, spacing=360)["overdue"])
        self.assertTrue(self._assess(zero, due + 1, spacing=360)["overdue"])

    def test_failed_release_starts_grace_after_one_hour(self) -> None:
        zero = self._fixture()
        due = self.BUMP_AT_MIN + 60 + 210
        self.assertFalse(self._assess(zero, due - 1, spacing=360, failed=True)["overdue"])
        self.assertTrue(self._assess(zero, due, spacing=360, failed=True)["overdue"])

    def test_pending_and_unknown_use_normal_deadline_without_late_reads(self) -> None:
        zero = self._fixture()
        bump = zero + self.BUMP_AT_MIN * 60
        import version_at_land as val
        with unittest.mock.patch.object(val, "_verified_last_bump", return_value=("bump", bump)), \
             unittest.mock.patch.object(val, "_current_at_base", side_effect=lambda sha, sdk: "1.2.0" if sha == "bump" else "1.1.0"), \
             unittest.mock.patch.object(val, "_release_outcome") as evidence:
            for state in ("pending", "unverified", "failed"):
                evidence.return_value = (state, bump + 3600)
                for minute in (59, 60, 270, 359, 360, 569, 570):
                    evidence.reset_mock()
                    result = pil.assess(self.repo, self.cfg, "HEAD", grace_minutes=210,
                        now_epoch=bump + minute * 60, route="pr", spacing_minutes=360,
                        landing_reader=lambda *args: bump)
                    self.assertEqual(bool(result["overdue"]),
                                     minute >= 570 or (state == "failed" and 270 <= minute < 360))
                    self.assertEqual(evidence.call_count, int(60 <= minute < 360))

    def test_a_daily_spacing_moves_the_alarm_with_it(self) -> None:
        zero = self._fixture()
        self.assertFalse(self._assess(zero, self.BUMP_AT_MIN + 9 * 60,
                                      spacing=1440)["overdue"])
        self.assertTrue(self._assess(zero, self.BUMP_AT_MIN + 1440 + 211,
                                     spacing=1440)["overdue"])

    def test_an_unverified_bump_still_alarms(self) -> None:
        # The drain holds without a verified landing, so the alarm counts one
        # spacing from the intent's landing and still fires.
        zero = self._fixture()
        landed = self.BUMP_AT_MIN + 1
        self.assertFalse(self._assess(zero, landed + 360 + 209, spacing=360,
                                      bump_known=False)["overdue"])
        self.assertTrue(self._assess(zero, landed + 360 + 211, spacing=360,
                                     bump_known=False)["overdue"])

    def test_negative_control_without_spacing_the_commit_time_rules(self) -> None:
        # Spacing 0 keeps the committer-time clock: the 7-hour-old commit is
        # overdue an hour after it merged, which is what the spacing clock fixes.
        zero = self._fixture()
        self.assertTrue(self._assess(zero, self.BUMP_AT_MIN + 61,
                                     spacing=0)["overdue"])

    def test_the_cli_rejects_a_bad_spacing(self) -> None:
        for argv in (["--release-spacing-minutes", "-1"],
                     ["--release-spacing-minutes", "abc"]):
            with self.subTest(argv=argv):
                with self.assertRaises(SystemExit) as ctx, \
                        contextlib.redirect_stderr(io.StringIO()):
                    pil.main(["--repo", str(self.repo), *argv])
                self.assertEqual(ctx.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
