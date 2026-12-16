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

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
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

    def test_the_default_grace_clears_the_release_spacing(self) -> None:
        """A new bump PR also waits out the release spacing, the longer
        hold, so the grace must clear it plus the drain and validation."""
        import version_at_land as val
        floor = (max(val.RELEASE_MIN_SPACING_MINUTES, val.COALESCE_WINDOW_MINUTES)
                 + self.DRAIN_CADENCE_MINUTES + self.QUEUE_VALIDATION_MINUTES)
        self.assertGreater(pil.DEFAULT_GRACE_MINUTES, floor)

    def test_the_workflow_grace_clears_the_workflow_spacing(self) -> None:
        root = Path(__file__).resolve().parents[2]
        val_wf = (root / ".github/workflows/version-at-land.yml").read_text(
            encoding="utf-8")
        m = re.search(r"PULP_RELEASE_MIN_SPACING_MINUTES \|\| '(\d+)'", val_wf)
        self.assertIsNotNone(m, "version-at-land.yml lost its spacing default")
        spacing = int(m.group(1))
        self.assertGreater(pil.DEFAULT_GRACE_MINUTES,
                           spacing + self.DRAIN_CADENCE_MINUTES
                           + self.QUEUE_VALIDATION_MINUTES)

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


if __name__ == "__main__":
    unittest.main()
