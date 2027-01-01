#!/usr/bin/env python3
"""Fixture tests for tools/scripts/clean_lane_builds.py.

The tool deletes directories, so every test builds a throwaway lane tree of
real git repositories (remote-tracking refs are planted by hand, nothing is
fetched) and drives the real script against it with stubbed `ghread`,
`ghapp` and `lsof`. Nothing outside the temporary directory is touched.

Each guard has a pair: a control where the guard is satisfied and the entry is
reclaimable, and a case where only that guard is violated and the entry is
held. The control matters as much as the case: a held result from a tool that
holds everything proves nothing.

Run:
    python3 tools/scripts/test_clean_lane_builds.py
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

HERE = pathlib.Path(__file__).resolve().parent
SCRIPT = HERE / "clean_lane_builds.py"
sys.path.insert(0, str(HERE))
import clean_lane_builds as reaper  # noqa: E402
import parallel_unittest  # noqa: E402

DAY = 86400
# Acting needs a Python that removes a tree through an open directory (3.11+).
# Dry-run behaviour is tested on any interpreter; acting tests skip, by name,
# where acting is refused, and one test proves that refusal.
ACTING = reaper.acting_supported()
GH = "git@github.com:Generous-Corp/fake.git"
GH_PERSONAL = "git@github.com:danielraffel/fake.git"


def gh(name: str) -> str:
    """Each lane's own Generous-Corp remote URL, so each can map to its own bare repository."""
    return f"git@github.com:Generous-Corp/fake-{name}.git"

PR_STUB = """#!/bin/sh
echo "$0 $*" >> "$STUB_LOG"
sha=$(echo "$2" | sed -E 's#.*/commits/([0-9a-f]+)/pulls#\\1#')
if [ -f "$STUB_PR_DIR/$sha.fail" ]; then exit 1; fi
if [ -f "$STUB_PR_DIR/$sha.json" ]; then cat "$STUB_PR_DIR/$sha.json"; else echo '[]'; fi
"""

# STUB_LSOF_SELF appends the real lsof listing of the reaper's own process, so
# the reaper's real descriptors (the parent it holds open while removing) are
# in it. STUB_LSOF_THIRD is printed from the third listing on, with SELFPID
# replaced by the reaper's pid.
LSOF_STUB = """#!/bin/sh
if [ -z "$STUB_LSOF_BLIND" ]; then echo "p$PPID"; fi
echo "n/"
if [ -f "$STUB_LSOF_EXTRA" ]; then cat "$STUB_LSOF_EXTRA"; fi
if [ -n "$STUB_LSOF_SELF" ]; then /usr/sbin/lsof -nP -w -F pfn -p "$PPID"; fi
if [ -n "$STUB_LSOF_COUNT" ]; then
  echo x >> "$STUB_LSOF_COUNT"
  if [ "$(wc -l < "$STUB_LSOF_COUNT")" -ge 2 ] && [ -f "$STUB_LSOF_SECOND" ]; then cat "$STUB_LSOF_SECOND"; fi
  if [ "$(wc -l < "$STUB_LSOF_COUNT")" -ge 3 ] && [ -f "$STUB_LSOF_THIRD" ]; then
    sed "s/SELFPID/$PPID/" "$STUB_LSOF_THIRD"
  fi
fi
exit "${STUB_LSOF_RC:-0}"
"""


def sh(cwd, *args, env=None):
    e = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@e",
             GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@e")
    e.update(env or {})
    return subprocess.run(args, cwd=cwd, check=True, capture_output=True, text=True, encoding="utf-8", env=e).stdout.strip()


def cutoffs() -> tuple[float, float]:
    """The idle and lane cutoffs the script derives from its --idle-hours and --lane-idle-days."""
    now = time.time()  # clock-ok: cutoffs are relative to now by design
    return now - 12 * 3600, now - 7 * DAY


def cmake_tree(path: pathlib.Path) -> pathlib.Path:
    """Make path a CMake build tree: a cache that names path as its own directory."""
    path.mkdir(parents=True, exist_ok=True)
    (path / "CMakeCache.txt").write_text(
        f"CMAKE_CACHEFILE_DIR:INTERNAL={os.path.realpath(path)}\n", encoding="utf-8")
    return path


def age(path: pathlib.Path, days: float) -> None:
    """Backdate every file and directory under path, children first."""
    when = time.time() - days * DAY  # clock-ok: ages are relative to now by design
    for dirpath, dirs, files in os.walk(path, topdown=False):
        for n in files + dirs:
            try:
                os.utime(os.path.join(dirpath, n), (when, when), follow_symlinks=False)
            except OSError:
                pass
    os.utime(path, (when, when))


class Base(unittest.TestCase):
    def setUp(self):
        self._td = tempfile.TemporaryDirectory()
        self.tmp = pathlib.Path(self._td.name).resolve()
        self.root = self.tmp / "lanes"
        self.root.mkdir()
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        self.prdir = self.tmp / "prs"
        self.prdir.mkdir()
        self.log = self.tmp / "calls.log"
        self.log.write_text("", encoding="utf-8")
        self.lsof_extra = self.tmp / "lsof-extra"
        for name, body in (("ghread", PR_STUB), ("ghapp", PR_STUB), ("lsof", LSOF_STUB)):
            p = self.bin / name
            p.write_text(body, encoding="utf-8")
            p.chmod(0o755)
        # One trusted git config for the fixtures and the reaper: no signing,
        # and the canonical GitHub URLs rewritten to local bare repositories.
        # Nothing from the user's own git config is read.
        self.gitconfig = self.tmp / "gitconfig"
        self.gitconfig.write_text("[commit]\n\tgpgsign = false\n[tag]\n\tgpgsign = false\n"
                                  "[init]\n\tdefaultBranch = main\n", encoding="utf-8")
        self.env = {
            "GIT_CONFIG_GLOBAL": str(self.gitconfig),
            "GIT_CONFIG_NOSYSTEM": "1",
            "PULP_REAPER_GIT_CONFIG": str(self.gitconfig),
            "PULP_REAPER_GHREAD": str(self.bin / "ghread"),
            "PULP_REAPER_GHAPP": str(self.bin / "ghapp"),
            "PULP_REAPER_LSOF": str(self.bin / "lsof"),
            "STUB_LOG": str(self.log),
            "STUB_PR_DIR": str(self.prdir),
            "STUB_LSOF_EXTRA": str(self.lsof_extra),
        }
        self.cache = self.tmp / "cache.json"
        self.bares = {}
        # In-process calls (remove() takes a fresh process listing) use the stubs too.
        patcher = mock.patch.dict(os.environ, self.env)
        patcher.start()
        self.addCleanup(patcher.stop)

    def tearDown(self):
        self._td.cleanup()

    # -- fixtures ----------------------------------------------------------
    def map_remote(self, url: str, target) -> None:
        """Rewrite `url` to `target` in the trusted config (the reaper's only source of rewrites)."""
        subprocess.run(["git", "config", "--file", str(self.gitconfig), "--add", f"url.{target}.insteadOf", url],
                       check=True, capture_output=True)

    def lane(self, name, *, remote=None, merged=True, build=True, artifact=False,
             age_days=3.0, tracked_build=False):
        """A lane with one checkout at <lane>/repo, aged `age_days`."""
        remote = remote or gh(name)
        lane = self.root / name
        repo = lane / "repo"
        repo.mkdir(parents=True)
        sh(repo, "git", "init", "-q", "-b", "main")
        (repo / "src.txt").write_text("one\n", encoding="utf-8")
        if tracked_build:
            cmake_tree(repo / "build")
            (repo / "build" / "kept.txt").write_text("tracked\n", encoding="utf-8")
        sh(repo, "git", "add", "-A")
        sh(repo, "git", "commit", "-q", "-m", f"base {name}")
        sh(repo, "git", "remote", "add", "origin", remote)
        # The remote is a local bare repository that stands in for the GitHub
        # URL: `git ls-remote` and `git push` reach it, the configured URL
        # (read for the owner and repository) stays the GitHub one.
        bare = self.tmp / "remotes" / f"{name}.git"
        sh(self.tmp, "git", "init", "-q", "--bare", "-b", "main", str(bare))
        # A prefix rewrite (without ".git"), so a clone's own full-URL rewrite
        # would be the longer, winning match if the reaper ever honoured it.
        if remote.endswith(".git") and str(bare).endswith(".git"):
            self.map_remote(remote[:-4], str(bare)[:-4])
        else:
            self.map_remote(remote, bare)
        sh(repo, "git", "push", "-q", "origin", "main")
        self.bares[name] = bare
        sh(repo, "git", "update-ref", "refs/remotes/origin/main", "HEAD")
        sh(repo, "git", "symbolic-ref", "refs/remotes/origin/HEAD", "refs/remotes/origin/main")
        if not merged:
            (repo / "feature.txt").write_text("work\n", encoding="utf-8")
            sh(repo, "git", "add", "feature.txt")
            sh(repo, "git", "commit", "-q", "-m", "unmerged work")
            sh(repo, "git", "update-ref", "refs/remotes/origin/feature", "HEAD")
        if build:
            cmake_tree(repo / "build")
            (repo / "build" / "obj.o").write_text("x" * 4096, encoding="utf-8")
        if artifact:
            (repo / "Foo.pkg").write_text("p" * 200_000, encoding="utf-8")
        age(lane, age_days)
        return repo

    def head(self, repo):
        return sh(repo, "git", "rev-parse", "HEAD")

    def pr(self, repo, *states, head=None):
        """PR records for the checkout's HEAD; `head` overrides the PR's own head SHA."""
        sha = self.head(repo)
        prs = []
        for st in states:
            base = "topic" if st == "merged-topic" else "main"
            prs.append({"state": "open" if st == "open" else "closed", "base": {"ref": base},
                        "head": {"sha": head or sha},
                        "merged_at": "2026-11-01T00:00:00Z" if st in ("merged", "merged-topic") else None})
        (self.prdir / f"{sha}.json").write_text(json.dumps(prs), encoding="utf-8")

    def remove(self, *args, **kwargs):
        if ACTING is not None:
            self.skipTest(f"acting is refused on this interpreter: {ACTING}")
        return reaper.remove(*args, **kwargs)

    def run_reaper(self, *extra, expect_rc=0, env_extra=None):
        if "--yes" in extra and ACTING is not None:
            self.skipTest(f"acting is refused on this interpreter: {ACTING}")
        env = {**os.environ, **self.env, **(env_extra or {})}
        p = subprocess.run([sys.executable, str(SCRIPT), "--root", str(self.root), "--json",
                            "--cache-file", str(self.cache), *extra],
                           capture_output=True, text=True, encoding="utf-8", env=env)
        self.assertEqual(p.returncode, expect_rc, p.stdout + p.stderr)
        return json.loads(p.stdout) if expect_rc == 0 else p

    def act(self, *extra, env_extra=None, expect_rc=0, plan=None):
        """A dry run to get the plan id, then `--yes --plan-id` with it."""
        dry = self.run_reaper(*extra, env_extra=env_extra)
        pid = plan or dry["plan_id"]
        return self.run_reaper("--yes", "--plan-id", pid, *extra, env_extra=env_extra, expect_rc=expect_rc)

    def entry(self, report, lane, kind, name=None):
        rows = report["lanes"].get(lane, {"entries": []})["entries"]
        for e in rows:
            if e["kind"] == kind and (name is None or pathlib.Path(e["path"]).name == name):
                return e
        return None

    def assertReclaim(self, report, lane, kind, name=None):
        e = self.entry(report, lane, kind, name)
        self.assertIsNotNone(e, f"no {kind} entry for {lane}: {report['lanes'].get(lane)}")
        self.assertTrue(e["reclaimable"], e["reasons"])

    def assertHeld(self, report, lane, kind, name=None, why=None):
        e = self.entry(report, lane, kind, name)
        self.assertIsNotNone(e, f"no {kind} entry for {lane}: {report['lanes'].get(lane)}")
        self.assertFalse(e["reclaimable"], "expected held")
        if why:
            self.assertIn(why, " ".join(e["reasons"]))


class BuildGuards(Base):
    def test_control_merged_idle_clean_build_is_reclaimable(self):
        self.lane("a")
        r = self.run_reaper()
        self.assertReclaim(r, "a", "build", "build")
        self.assertGreater(r["reclaimable_bytes"], 0)

    def test_dry_run_deletes_nothing(self):
        repo = self.lane("a")
        self.run_reaper()
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_unmerged_without_pr_is_held(self):
        self.lane("a", merged=False)
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="no PR")

    def test_open_pr_is_held(self):
        repo = self.lane("a", merged=False)
        self.pr(repo, "open")
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="open")

    def test_open_pr_beats_a_merged_one(self):
        repo = self.lane("a", merged=False)
        self.pr(repo, "merged", "open")
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="open")

    def test_merged_pr_is_reclaimable(self):
        repo = self.lane("a", merged=False)
        self.pr(repo, "merged")
        self.assertReclaim(self.run_reaper(), "a", "build", "build")

    def test_closed_pr_is_reclaimable(self):
        repo = self.lane("a", merged=False)
        self.pr(repo, "closed")
        self.assertReclaim(self.run_reaper(), "a", "build", "build")

    def test_pr_lookup_failure_is_held(self):
        repo = self.lane("a", merged=False)
        (self.prdir / f"{self.head(repo)}.fail").write_text("", encoding="utf-8")
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="error")

    def test_unknown_owner_is_held(self):
        repo = self.lane("a", merged=False, remote="git@github.com:someone-else/x.git")
        self.pr(repo, "merged")
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="no PR provider")

    def test_unparseable_remote_is_held(self):
        repo = self.lane("a", merged=False, remote="/some/local/path")
        self.pr(repo, "merged")
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="recognised GitHub remote")

    def test_provider_routing_and_cache(self):
        a = self.lane("a", merged=False, remote=GH)
        b = self.lane("b", merged=False, remote=GH_PERSONAL)
        self.pr(a, "merged")
        self.pr(b, "merged")
        r1 = self.run_reaper()
        self.assertEqual(r1["api_calls"], 2)
        calls = self.log.read_text(encoding="utf-8").splitlines()
        self.assertEqual(sum(1 for c in calls if "/ghread " in c), 1)
        self.assertEqual(sum(1 for c in calls if "/ghapp " in c), 1)
        # Terminal states are cached: a second run makes no API call.
        r2 = self.run_reaper()
        self.assertEqual(r2["api_calls"], 0)
        self.assertEqual(len(self.log.read_text(encoding="utf-8").splitlines()), 2)
        self.assertReclaim(r2, "a", "build", "build")

    def test_ancestry_needs_no_api_call(self):
        self.lane("a")
        self.assertEqual(self.run_reaper()["api_calls"], 0)

    def test_recent_source_edit_is_held(self):
        repo = self.lane("a")
        os.utime(repo / "src.txt")  # touched now
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="idle window")

    def test_recent_write_inside_build_is_held(self):
        repo = self.lane("a")
        (repo / "build" / "fresh.o").write_text("y", encoding="utf-8")
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="idle window")

    def test_idle_window_is_configurable(self):
        self.lane("a", age_days=1.0)
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="idle window")
        self.assertReclaim(self.run_reaper("--idle-hours", "12"), "a", "build", "build")

    def test_live_process_in_checkout_is_held(self):
        repo = self.lane("a")
        self.lsof_extra.write_text(f"n{repo}/build/obj.o\n", encoding="utf-8")
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="live process")

    def test_live_process_cwd_at_checkout_is_held(self):
        repo = self.lane("a")
        self.lsof_extra.write_text(f"n{repo}\n", encoding="utf-8")
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="live process")

    def test_live_process_elsewhere_or_lookalike_does_not_block(self):
        repo = self.lane("a")
        other = self.lane("b")
        self.lsof_extra.write_text(f"n{other}/build/obj.o\nn{repo}-twin/x\n", encoding="utf-8")
        r = self.run_reaper()
        self.assertReclaim(r, "a", "build", "build")
        self.assertHeld(r, "b", "build", "build", why="live process")

    def test_dirty_tracked_tree_is_held(self):
        repo = self.lane("a")
        (repo / "src.txt").write_text("edited\n", encoding="utf-8")
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="dirty")

    def test_untracked_noise_alone_is_not_dirty(self):
        repo = self.lane("a")
        (repo / "notes.txt").write_text("scratch\n", encoding="utf-8")
        age(repo, 3)
        self.assertReclaim(self.run_reaper(), "a", "build", "build")

    def test_build_dir_with_tracked_files_is_held(self):
        self.lane("a", tracked_build=True)
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="tracked")

    def test_keep_marker_in_checkout_or_entry_is_held(self):
        repo = self.lane("a")
        (repo / ".reaper-keep").write_text("", encoding="utf-8")
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="reaper-keep")
        repo2 = self.lane("b")
        (repo2 / "build" / ".reaper-keep").write_text("", encoding="utf-8")
        age(repo2, 3)
        self.assertHeld(self.run_reaper(), "b", "build", "build", why="reaper-keep")

    def test_build_name_patterns(self):
        repo = self.lane("a", build=False)
        for n in ("build", "build-host", "build_x", "_build", ".build", "DerivedData", "builder", "rebuild", "src"):
            cmake_tree(repo / n)
            (repo / n / "f").write_text("x", encoding="utf-8")
        age(repo, 3)
        r = self.run_reaper()
        names = {pathlib.Path(e["path"]).name for e in r["lanes"]["a"]["entries"] if e["kind"] == "build"}
        self.assertEqual(names, {"build", "build-host", "build_x", "_build", ".build", "DerivedData"})

    def test_nested_build_dirs_are_never_touched(self):
        repo = self.lane("a", build=False)
        (repo / "external" / "build").mkdir(parents=True)
        (repo / "external" / "build" / "f").write_text("x", encoding="utf-8")
        age(repo, 3)
        self.assertEqual(self.run_reaper()["lanes"].get("a", {"entries": []})["entries"] and
                         [e for e in self.run_reaper()["lanes"]["a"]["entries"] if e["kind"] == "build"], [])

    def test_symlinked_build_dir_is_ignored(self):
        repo = self.lane("a", build=False)
        outside = self.tmp / "outside"
        outside.mkdir()
        (outside / "precious").write_text("keep", encoding="utf-8")
        os.symlink(outside, repo / "build")
        os.symlink(outside, repo / "sdk-link")
        age(repo, 3)
        r = self.act()
        self.assertIsNone(self.entry(r, "a", "build"))
        self.assertIsNone(self.entry(r, "a", "artifact"))
        self.assertTrue((outside / "precious").exists())


class ArtifactGuards(Base):
    """Only a build directory or a directory a person enrolled counts as disposable."""

    def enrolled(self, repo, name="pkgroot", size=300_000):
        d = repo / name
        d.mkdir()
        (d / "payload.bin").write_text("z" * size, encoding="utf-8")
        (d / ".reaper-disposable").write_text("", encoding="utf-8")
        return d

    def test_enrolled_directory_is_reclaimable_control(self):
        repo = self.lane("a", build=False)
        self.enrolled(repo)
        age(repo, 3)
        self.assertReclaim(self.run_reaper(), "a", "artifact", "pkgroot")

    def test_large_directories_that_only_look_like_artifacts_are_data(self):
        repo = self.lane("a", build=False)
        for name in ("sdk-experiment", "out", "dist", "artifacts", "nodal-native-x"):
            (repo / name).mkdir()
            (repo / name / "retained.dat").write_text("r" * 600_000, encoding="utf-8")
        (repo / "Foo.pkg").write_text("p" * 600_000, encoding="utf-8")
        self.enrolled(repo)
        age(repo, 3)
        r = self.run_reaper()
        offered = {pathlib.Path(e["path"]).name for e in r["lanes"]["a"]["entries"] if e["kind"] != "lane"}
        self.assertEqual(offered, {"pkgroot"})

    def test_lookalike_data_holds_the_whole_lane_and_survives_acting(self):
        repo = self.lane("a", build=False, age_days=9)
        (repo / "sdk-experiment").mkdir()
        (repo / "sdk-experiment" / "retained.dat").write_text("r" * 600_000, encoding="utf-8")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="untracked files")
        self.act()
        self.assertTrue((repo / "sdk-experiment" / "retained.dat").exists())

    def test_keep_marker_beats_enrolment(self):
        repo = self.lane("a", build=False)
        d = self.enrolled(repo)
        (d / ".reaper-keep").write_text("", encoding="utf-8")
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "artifact", "pkgroot", why="reaper-keep")

    def test_tracked_enrolled_directory_is_held(self):
        repo = self.lane("a", build=False)
        d = self.enrolled(repo)
        sh(repo, "git", "add", "-f", "pkgroot")
        sh(repo, "git", "commit", "-q", "-m", "track")
        sh(repo, "git", "push", "-q", "origin", "main")
        sh(repo, "git", "update-ref", "refs/remotes/origin/main", "HEAD")
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "artifact", "pkgroot", why="tracked")

    def test_enrolled_directory_obeys_merged_guard(self):
        repo = self.lane("a", build=False, merged=False)
        self.enrolled(repo)
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "artifact", "pkgroot", why="no PR")


class LaneGuards(Base):
    def test_control_old_clean_merged_lane_is_reclaimable_whole(self):
        self.lane("a", age_days=9)
        r = self.run_reaper()
        self.assertReclaim(r, "a", "lane")
        self.assertIsNone(self.entry(r, "a", "build"))

    def test_lane_idle_under_seven_days_is_held_but_build_may_go(self):
        self.lane("a", age_days=3)
        r = self.run_reaper()
        self.assertHeld(r, "a", "lane", why="lane idle window")
        self.assertReclaim(r, "a", "build", "build")

    def test_unpushed_commit_on_another_branch_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "checkout", "-q", "-b", "wip")
        (repo / "w.txt").write_text("w", encoding="utf-8")
        sh(repo, "git", "add", "w.txt")
        sh(repo, "git", "commit", "-q", "-m", "wip")
        sh(repo, "git", "checkout", "-q", "main")
        age(repo, 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="no durable copy")

    def test_stash_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        (repo / "src.txt").write_text("stashme\n", encoding="utf-8")
        sh(repo, "git", "stash", "-q")
        age(repo, 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="stash")

    def test_dirty_tracked_tree_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        (repo / "src.txt").write_text("edit\n", encoding="utf-8")
        age(repo, 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="dirty")

    def test_untracked_work_outside_artifact_dirs_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        (repo / "analysis.md").write_text("notes worth keeping\n", encoding="utf-8")
        age(repo, 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="untracked files")

    def test_unmerged_checkout_holds_the_lane(self):
        self.lane("a", merged=False, age_days=9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="no PR")

    def test_one_unmerged_checkout_of_two_holds_the_lane(self):
        self.lane("a", age_days=9)
        second = self.root / "a" / "second"
        second.mkdir()
        sh(second, "git", "init", "-q", "-b", "main")
        (second / "f").write_text("1", encoding="utf-8")
        sh(second, "git", "add", "f")
        sh(second, "git", "commit", "-q", "-m", "x")
        sh(second, "git", "remote", "add", "origin", gh("second"))
        self.map_remote(gh("second"), self.tmp / "missing-second.git")
        sh(second, "git", "update-ref", "refs/remotes/origin/main", "HEAD")
        (second / "g").write_text("2", encoding="utf-8")
        sh(second, "git", "add", "g")
        sh(second, "git", "commit", "-q", "-m", "unmerged")
        sh(second, "git", "update-ref", "refs/remotes/origin/wip", "HEAD")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="second")

    def test_live_process_in_lane_holds_it(self):
        self.lane("a", age_days=9)
        self.lsof_extra.write_text(f"n{self.root}/a/log.txt\n", encoding="utf-8")
        self.assertHeld(self.run_reaper(), "a", "lane", why="live process")

    def test_keep_marker_holds_the_lane(self):
        self.lane("a", age_days=9)
        (self.root / "a" / ".reaper-keep").write_text("", encoding="utf-8")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="reaper-keep")

    def test_lane_without_checkout_is_never_reclaimed(self):
        (self.root / "notes").mkdir()
        (self.root / "notes" / "goal.txt").write_text("a goal", encoding="utf-8")
        age(self.root / "notes", 30)
        r = self.run_reaper()
        self.assertHeld(r, "notes", "lane", why="no git checkout")

    def test_hidden_git_repo_deeper_in_the_lane_holds_it(self):
        self.lane("a", age_days=9)
        deep = self.root / "a" / "x" / "y" / "z" / "w" / "repo2"
        deep.mkdir(parents=True)
        sh(deep, "git", "init", "-q", "-b", "main")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="unassessed git repository")

    def test_linked_worktree_checkout_holds_the_lane(self):
        main = self.lane("base", age_days=9)
        wt = self.root / "a" / "wt"
        (self.root / "a").mkdir()
        sh(main, "git", "worktree", "add", "-q", "-b", "wtb", str(wt))
        age(self.root / "a", 9)
        age(self.root / "base", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="linked worktree")

    def test_reclaimable_lane_masks_its_inner_entries(self):
        self.lane("a", age_days=9)
        r = self.run_reaper()
        self.assertEqual([e["kind"] for e in r["lanes"]["a"]["entries"]], ["lane"])
        self.assertEqual(len(r["lanes"]), 1)


class LaneRetentionGuards(Base):
    """Data a finished lane may still hold must hold the whole lane."""

    def test_lane_level_notes_outside_a_checkout_hold_the_lane(self):
        self.lane("a", age_days=9)
        (self.root / "a" / "NOTES.md").write_text("keep me\n", encoding="utf-8")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="outside any checkout")

    def test_notes_in_a_wrapper_directory_hold_the_lane(self):
        self.lane("a", age_days=9)
        repo = self.root / "a" / "repo"
        wrapper = self.root / "a" / "wrap"
        wrapper.mkdir()
        repo.rename(wrapper / "repo")
        (wrapper / "todo.txt").write_text("keep me\n", encoding="utf-8")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="outside any checkout")

    def test_keep_marker_inside_a_build_entry_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        (repo / "build" / ".reaper-keep").write_text("", encoding="utf-8")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="reaper-keep present in build")

    def test_clone_that_owns_linked_worktrees_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        outside = self.tmp / "elsewhere"
        sh(repo, "git", "worktree", "add", "-q", "-b", "other", str(outside))
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="other worktrees")

    def test_ignored_file_outside_build_entries_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        (repo / ".gitignore").write_text("secret.env\n", encoding="utf-8")
        sh(repo, "git", "add", ".gitignore")
        sh(repo, "git", "commit", "-q", "-m", "ignore")
        sh(repo, "git", "push", "-q", "origin", "main")
        sh(repo, "git", "update-ref", "refs/remotes/origin/main", "HEAD")
        (repo / "secret.env").write_text("TOKEN=1\n", encoding="utf-8")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="git-ignored")

    def test_small_untracked_sdk_named_directory_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        (repo / "my-sdk-notes").mkdir()
        (repo / "my-sdk-notes" / "plan.md").write_text("plan\n", encoding="utf-8")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="untracked files")

    def test_closed_unmerged_pr_may_free_a_build_but_not_the_lane(self):
        repo = self.lane("a", merged=False, age_days=9)
        self.pr(repo, "closed")
        r = self.run_reaper()
        self.assertReclaim(r, "a", "build", "build")
        self.assertHeld(r, "a", "lane", why="closed without a merge")

    def test_merged_pr_still_frees_the_lane(self):
        repo = self.lane("a", merged=False, age_days=9)
        self.pr(repo, "merged")
        self.assertReclaim(self.run_reaper(), "a", "lane")

    def test_active_worktree_lineage_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "config", "--local", "branch.main.pulpWorktreeStatus", "active")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="lineage")

    def test_lineage_with_a_finished_status_does_not_hold_the_lane(self):
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "config", "--local", "branch.main.pulpWorktreeStatus", "merged")
        age(self.root / "a", 9)
        self.assertReclaim(self.run_reaper(), "a", "lane")


class RootGuard(Base):
    def test_root_that_is_not_a_lanes_directory_is_refused(self):
        other = self.tmp / "Code"
        other.mkdir()
        self.root = other
        p = self.run_reaper(expect_rc=2)
        self.assertIn("refusing root", p.stderr)

    def test_marker_file_authorises_a_differently_named_root(self):
        other = self.tmp / "Code"
        other.mkdir()
        (other / ".lane-reaper-root").write_text("", encoding="utf-8")
        self.root = other
        self.run_reaper()

    def test_a_clone_directly_under_a_refused_root_is_never_reclaimed(self):
        clone = self.tmp / "Code" / "pulp"
        clone.mkdir(parents=True)
        sh(clone, "git", "init", "-q", "-b", "main")
        self.root = self.tmp / "Code"
        self.run_reaper(expect_rc=2)
        self.assertTrue((clone / ".git").exists())


class Instruments(Base):
    def test_blind_lsof_refuses_to_run_even_with_yes(self):
        repo = self.lane("a", age_days=3)
        p = self.run_reaper("--yes", "--plan-id", "0" * 16, expect_rc=3, env_extra={"STUB_LSOF_BLIND": "1"})
        self.assertIn("process listing unavailable", p.stderr)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_missing_lsof_refuses_to_run(self):
        self.lane("a")
        p = self.run_reaper(expect_rc=3, env_extra={"PULP_REAPER_LSOF": "/nonexistent/lsof"})
        self.assertIn("unavailable", p.stderr)

    def test_unknown_idle_measurement_is_held(self):
        self.lane("a")
        (self.bin / "find").write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
        (self.bin / "find").chmod(0o755)
        env = {"PATH": f"{self.bin}{os.pathsep}{os.environ['PATH']}"}
        r = self.run_reaper(env_extra=env)
        self.assertHeld(r, "a", "build", "build", why="idle check could not run")
        self.assertHeld(r, "a", "lane", why="idle check could not run")

    def test_reading_state_does_not_make_a_checkout_look_busy(self):
        self.lane("a")
        self.run_reaper()
        self.assertReclaim(self.run_reaper(), "a", "build", "build")


class Removal(Base):
    def test_yes_needs_a_plan_id(self):
        repo = self.lane("a", age_days=3)
        p = self.run_reaper("--yes", expect_rc=2)
        self.assertIn("--plan-id", p.stderr)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_a_plan_id_without_yes_is_refused(self):
        self.lane("a")
        self.run_reaper("--plan-id", "abc", expect_rc=2)

    def test_yes_removes_only_the_build_dir(self):
        repo = self.lane("a", age_days=3)
        sibling = self.lane("keepme", merged=False)
        r = self.act()
        self.assertEqual(r["results"][str(repo / "build")], "removed")
        self.assertFalse((repo / "build").exists())
        self.assertTrue((repo / "src.txt").exists())
        self.assertTrue((repo / ".git").exists())
        self.assertTrue((sibling / "build" / "obj.o").exists())
        self.assertEqual([p.name for p in repo.iterdir() if p.name.startswith(".reaping-")], [])

    def test_yes_removes_a_whole_finished_lane(self):
        self.lane("a", age_days=9)
        other = self.lane("b", age_days=9, merged=False)
        r = self.act()
        self.assertEqual(r["results"][str(self.root / "a")], "removed")
        self.assertFalse((self.root / "a").exists())
        self.assertTrue(other.exists())
        self.assertEqual([p.name for p in self.root.iterdir() if p.name.startswith(".reaping-")], [])

    def test_stale_plan_id_refuses_everything(self):
        repo = self.lane("a", age_days=3)
        pid = self.run_reaper()["plan_id"]
        (repo / "build" / "fresh.o").write_text("late", encoding="utf-8")
        age(repo / "build", 3)
        os.utime(repo / "build", None)  # the directory itself changed after the dry run
        p = self.run_reaper("--yes", "--plan-id", pid, expect_rc=2)
        self.assertIn("plan changed", p.stderr)
        self.assertTrue((repo / "build" / "fresh.o").exists())

    def test_wrong_plan_id_refuses(self):
        repo = self.lane("a", age_days=3)
        self.run_reaper("--yes", "--plan-id", "0" * 16, expect_rc=2)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_yes_rechecks_each_target_with_a_fresh_process_listing(self):
        repo = self.lane("a", age_days=3)
        second = self.tmp / "lsof-second"
        second.write_text(f"n{repo}/build/obj.o\n", encoding="utf-8")
        env = {"STUB_LSOF_COUNT": str(self.tmp / "lsof-count"), "STUB_LSOF_SECOND": str(second)}
        pid = self.run_reaper()["plan_id"]
        # The plan was made with a clean listing; the act pass's own listing
        # is the first one counted, the per-target listing the second.
        r = self.run_reaper("--yes", "--plan-id", pid, env_extra=env)
        self.assertIn("no longer reclaimable", r["results"][str(repo / "build")])
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_yes_does_not_touch_held_entries(self):
        repo = self.lane("a", age_days=3)
        self.lsof_extra.write_text(f"n{repo}\n", encoding="utf-8")
        r = self.act()
        self.assertEqual(r["results"], {})
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_object_replaced_after_assessment_is_not_removed(self):
        repo = self.lane("a", age_days=3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "build")
        self.assertTrue(item.reclaimable)
        # A different object takes the same name; the old one stays alive so
        # the inode cannot be reused.
        keep_old = repo / "elsewhere"
        (repo / "build").rename(keep_old)
        (repo / "build").mkdir()
        (repo / "build" / "new-data").write_text("not what was assessed", encoding="utf-8")
        self.assertIn("changed since it was assessed", self.remove(item, self.root))
        self.assertTrue((repo / "build" / "new-data").exists())

    def test_change_during_removal_puts_the_object_back(self):
        repo = self.lane("a", age_days=3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "build")
        with mock.patch.object(reaper, "modified_since", return_value=True):
            result = self.remove(item, self.root)
        self.assertIn("changed while it was being removed", result)
        self.assertTrue((repo / "build" / "obj.o").exists())
        self.assertEqual([p.name for p in repo.iterdir() if p.name.startswith(".reaping-")], [])

    def test_keep_marker_added_during_removal_puts_the_object_back(self):
        repo = self.lane("a", age_days=3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "build")
        real_rename = os.rename

        def rename_then_mark(src, dst, **kw):
            real_rename(src, dst, **kw)
            if os.path.basename(dst).startswith(".reaping-"):
                open(repo / dst / ".reaper-keep", "w", encoding="utf-8").close()

        with mock.patch.object(reaper.os, "rename", rename_then_mark), \
                mock.patch.object(reaper, "acting_supported", return_value=None):
            result = self.remove(item, self.root)
        self.assertIn("changed while it was being removed", result)
        self.assertTrue((repo / "build" / ".reaper-keep").exists())

    def test_remove_refuses_symlink_outside_root_and_git(self):
        outside = self.tmp / "outside"
        outside.mkdir()
        (outside / "f").write_text("x", encoding="utf-8")
        link = self.root / "lnk"
        os.symlink(outside, link)
        it = reaper.Item("lane", link, "lnk")
        self.assertIn("symlink", self.remove(it, self.root))
        self.assertTrue((outside / "f").exists())
        it = reaper.Item("lane", outside, "outside")
        self.assertIn("outside the root", self.remove(it, self.root))
        self.assertTrue((outside / "f").exists())
        repo = self.lane("a")
        self.assertIn("unsafe name", self.remove(reaper.Item("build", repo / ".git", "a"), self.root))
        self.assertTrue((repo / ".git").exists())

    def test_remove_refuses_a_build_dir_that_is_not_inside_a_checkout(self):
        stray = self.root / "a" / "deep" / "er" / "build"
        stray.mkdir(parents=True)
        (stray / "f").write_text("x", encoding="utf-8")
        self.assertIn("not directly inside a checkout",
                      self.remove(reaper.Item("build", stray, "a"), self.root))
        self.assertTrue(stray.exists())

    def test_remove_refuses_a_lane_not_directly_under_root(self):
        nested = self.root / "a" / "inner"
        nested.mkdir(parents=True)
        self.assertIn("not directly under the root",
                      self.remove(reaper.Item("lane", nested, "a"), self.root))
        self.assertTrue(nested.exists())

    def test_pr_cache_survives_across_dry_runs_but_open_is_not_cached(self):
        repo = self.lane("a", merged=False)
        self.pr(repo, "open")
        self.run_reaper()
        self.pr(repo, "merged")
        self.assertReclaim(self.run_reaper(), "a", "build", "build")


class QuarantineGuards(Base):
    """`.reaping-*` names are never removed by the tool: they are reported and hold their lane."""

    def interrupted(self, kind="build", age_days=3):
        """A removal whose delete failed after the rename; returns the leftover path."""
        self.lane("a", age_days=age_days)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == kind)
        self.assertTrue(item.reclaimable, item.reasons)
        with mock.patch.object(reaper.shutil, "rmtree", side_effect=OSError("interrupted")):
            self.assertIn("delete incomplete", self.remove(item, self.root))
        where = self.root if kind == "lane" else self.root / "a" / "repo"
        left = [p for p in where.iterdir() if p.name.startswith(".reaping-")]
        self.assertEqual(len(left), 1)
        return left[0]

    def test_unrecorded_reaping_directory_in_a_checkout_is_data(self):
        repo = self.lane("a", age_days=9)
        data = repo / ".reaping-user-notes"
        data.mkdir()
        (data / "notes.md").write_text("mine", encoding="utf-8")
        age(self.root / "a", 9)
        r = self.run_reaper()
        self.assertHeld(r, "a", "leftover", data.name, why="a person must check it")
        self.assertHeld(r, "a", "lane")
        self.act()
        self.assertTrue((data / "notes.md").exists())

    def test_unrecorded_reaping_entry_at_lane_level_holds_the_lane_and_survives(self):
        self.lane("a", age_days=9)
        data = self.root / "a" / ".reaping-user-notes"
        data.mkdir()
        (data / "notes.md").write_text("mine", encoding="utf-8")
        age(self.root / "a", 9)
        r = self.run_reaper()
        self.assertHeld(r, "a", "lane", why="holds a leftover")
        self.act()
        self.assertTrue((data / "notes.md").exists())

    def test_unrecorded_reaping_directory_at_the_root_is_never_touched(self):
        self.lane("a", age_days=9)
        data = self.root / ".reaping-lane-a-1-2"
        data.mkdir()
        (data / "f").write_text("x", encoding="utf-8")
        age(data, 30)
        r = self.act()
        self.assertTrue((data / "f").exists())
        self.assertNotIn(str(data), r["results"])

    def test_tracked_reaping_directory_is_never_removed(self):
        repo = self.lane("a", build=False)
        (repo / ".reaping-tracked").mkdir()
        (repo / ".reaping-tracked" / "f").write_text("kept in git", encoding="utf-8")
        sh(repo, "git", "add", ".reaping-tracked/f")
        sh(repo, "git", "commit", "-q", "-m", "tracked")
        sh(repo, "git", "push", "-q", "origin", "main")
        sh(repo, "git", "update-ref", "refs/remotes/origin/main", "HEAD")
        age(repo, 3)
        r = self.act()
        self.assertTrue((repo / ".reaping-tracked" / "f").exists())
        self.assertNotIn(str(repo / ".reaping-tracked"), r["results"])

    def test_a_planted_journal_never_authorises_removal(self):
        """No recorded identity, file or name can make a `.reaping-*` entry deletable."""
        repo = self.lane("a", build=False)
        forged = repo / ".reaping-forged"
        forged.mkdir()
        (forged / "f").write_text("x", encoding="utf-8")
        st = os.lstat(forged)
        (self.root / ".lane-reaper-journal.json").write_text(json.dumps({"quarantines": {
            str(forged): {"dev": st.st_dev, "ino": st.st_ino, "kind": "build", "original": str(repo / "build")}}}),
            encoding="utf-8")
        age(repo, 3)
        r = self.act()
        self.assertFalse(self.entry(r, "a", "leftover", forged.name)["reclaimable"])
        self.assertTrue((forged / "f").exists())
        item = reaper.Item("leftover", forged, "a", ident=reaper.ident(forged))
        self.assertIn("never removed", self.remove(item, self.root))
        self.assertTrue((forged / "f").exists())

    def test_interrupted_deletion_is_reported_not_finished(self):
        left = self.interrupted()
        self.assertTrue((left / "obj.o").exists())
        r = self.run_reaper()
        self.assertHeld(r, "a", "leftover", left.name, why="a person must check it")
        r = self.act()
        self.assertNotIn(str(left), r["results"])
        self.assertTrue((left / "obj.o").exists())

    def test_interrupted_deletion_holds_its_lane(self):
        left = self.interrupted()
        age(self.root / "a", 9)
        r = self.run_reaper()
        self.assertHeld(r, "a", "lane")
        self.assertTrue(left.exists())

    def test_interrupted_whole_lane_deletion_at_the_root_is_reported(self):
        left = self.interrupted(kind="lane", age_days=9)
        r = self.act()
        self.assertNotIn(str(left), r["results"])
        self.assertTrue(left.exists())
        self.assertHeld(self.run_reaper(), "a", "leftover", left.name, why="a person must check it")

    def test_a_scoped_pass_reports_its_lanes_root_leftover_and_spares_the_neighbour(self):
        left = self.interrupted(kind="lane", age_days=9)
        other = self.lane("b", age_days=3)
        r = self.run_reaper("--lane", "a")
        self.assertHeld(r, "a", "leftover", left.name, why="a person must check it")
        self.assertIsNone(self.entry(r, "b", "build"))
        r = self.act("--lane", "a")
        self.assertTrue(left.exists())
        self.assertTrue((other / "build" / "obj.o").exists())

    def test_a_failed_put_back_leaves_a_reported_leftover(self):
        """A check that fails after the rename, with the old name taken, never deletes."""
        repo = self.lane("a", age_days=3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "build")
        real_rename = os.rename

        def rename_then_squat(src, dst, **kw):
            real_rename(src, dst, **kw)
            if str(dst).startswith(".reaping-"):
                (repo / "build").mkdir()
                (repo / ".reaper-keep").write_text("", encoding="utf-8")

        with mock.patch.object(reaper.os, "rename", rename_then_squat), \
                mock.patch.object(reaper, "acting_supported", return_value=None):
            result = self.remove(item, self.root)
        self.assertIn("could not be put back", result)
        left = [p for p in repo.iterdir() if p.name.startswith(".reaping-")]
        self.assertEqual(len(left), 1)
        self.assertTrue((left[0] / "obj.o").exists())
        r = self.act()
        self.assertTrue((left[0] / "obj.o").exists())
        self.assertHeld(self.run_reaper(), "a", "leftover", left[0].name)

    def test_interrupted_before_the_post_rename_checks_is_never_deleted(self):
        """A process that stops between the rename and its checks leaves a leftover only."""
        repo = self.lane("a", age_days=3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "build")
        with mock.patch.object(reaper, "_doubt_after_rename", side_effect=KeyboardInterrupt):
            with self.assertRaises(KeyboardInterrupt):
                self.remove(item, self.root)
        left = [p for p in repo.iterdir() if p.name.startswith(".reaping-")]
        self.assertEqual(len(left), 1)
        self.act()
        self.assertTrue((left[0] / "obj.o").exists())


class OptOutGuards(Base):
    """A keep marker above an entry holds everything beneath it."""

    def wrapper_lane(self, name="a", age_days=3):
        repo = self.lane(name, age_days=age_days)
        wrap = self.root / name / "wrap"
        wrap.mkdir()
        repo.rename(wrap / "repo")
        cmake_tree(wrap / "repo" / "build")  # the cache names the directory it lives in
        age(self.root / name, age_days)
        return wrap / "repo"

    def test_control_wrapper_lane_build_is_reclaimable(self):
        self.wrapper_lane()
        self.assertReclaim(self.run_reaper(), "a", "build", "build")

    def test_lane_level_keep_marker_vetoes_builds_artifacts_and_leftovers(self):
        repo = self.wrapper_lane()
        d = repo / "pkgroot"
        d.mkdir()
        (d / ".reaper-disposable").write_text("", encoding="utf-8")
        (d / "f").write_text("x", encoding="utf-8")
        (self.root / "a" / ".reaper-keep").write_text("", encoding="utf-8")
        age(self.root / "a", 3)
        r = self.run_reaper()
        self.assertEqual([e for e in r["lanes"]["a"]["entries"] if e["reclaimable"]], [])
        self.assertIsNone(self.entry(r, "a", "build"))
        self.act()
        self.assertTrue((repo / "build" / "obj.o").exists())
        self.assertTrue((d / "f").exists())

    def test_wrapper_level_keep_marker_vetoes_the_checkout_beneath(self):
        repo = self.wrapper_lane()
        (repo.parent / ".reaper-keep").write_text("", encoding="utf-8")
        age(self.root / "a", 3)
        r = self.run_reaper()
        self.assertHeld(r, "a", "build", "build", why="reaper-keep present on wrap")
        self.act()
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_root_level_keep_marker_vetoes_everything(self):
        repo = self.lane("a", age_days=9)
        (self.root / ".reaper-keep").write_text("", encoding="utf-8")
        r = self.act()
        self.assertEqual(r["results"], {})
        self.assertTrue((repo / "build" / "obj.o").exists())


class NestedRepositoryGuards(Base):
    def nested(self, parent, name="dep"):
        d = parent / name
        d.mkdir(parents=True)
        sh(d, "git", "init", "-q", "-b", "main")
        (d / "unpublished.txt").write_text("only copy", encoding="utf-8")
        sh(d, "git", "add", "unpublished.txt")
        sh(d, "git", "commit", "-q", "-m", "unpublished")
        return d

    def test_clone_inside_a_build_dir_holds_the_entry_and_survives(self):
        repo = self.lane("a")
        d = self.nested(repo / "build")
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="holds a git repository")
        self.act()
        self.assertTrue((d / "unpublished.txt").exists())

    def test_clone_inside_an_enrolled_entry_holds_it(self):
        repo = self.lane("a", build=False)
        (repo / "pkgroot").mkdir()
        (repo / "pkgroot" / ".reaper-disposable").write_text("", encoding="utf-8")
        self.nested(repo / "pkgroot")
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "artifact", "pkgroot", why="holds a git repository")

    def test_worktree_metadata_file_inside_an_entry_holds_it(self):
        repo = self.lane("a")
        (repo / "build" / "wt").mkdir()
        (repo / "build" / "wt" / ".git").write_text("gitdir: /elsewhere/.git/worktrees/x\n", encoding="utf-8")
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="holds a git repository")

    def test_bare_repository_inside_an_entry_holds_it(self):
        repo = self.lane("a")
        bare = repo / "build" / "mirror.git"
        sh(repo, "git", "init", "-q", "--bare", str(bare))
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="holds a git repository")

    def test_unreadable_directory_inside_an_entry_fails_closed(self):
        if os.geteuid() == 0:
            self.skipTest("root reads every directory")
        repo = self.lane("a")
        locked = repo / "build" / "locked"
        locked.mkdir()
        age(repo, 3)
        os.chmod(locked, 0)
        try:
            self.assertHeld(self.run_reaper(), "a", "build", "build", why="unreadable")
        finally:
            os.chmod(locked, 0o755)

    def test_clone_inside_a_checkout_entry_holds_the_whole_lane(self):
        repo = self.lane("a", age_days=9)
        self.nested(repo / "build")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="unassessed git repository")

    def test_clone_deeper_than_any_scan_cap_holds_the_whole_lane(self):
        self.lane("a", age_days=9)
        deep = self.root / "a"
        for part in "abcdefghijkl":
            deep = deep / part
        self.nested(deep.parent, deep.name)
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="unassessed git repository")


class DurabilityGuards(Base):
    """A whole lane goes only when everything it holds is on the remote right now."""

    def commit(self, repo, name):
        (repo / name).write_text(name, encoding="utf-8")
        sh(repo, "git", "add", name)
        sh(repo, "git", "commit", "-q", "-m", name)

    def test_control_everything_pushed_frees_the_lane(self):
        self.lane("a", age_days=9)
        self.assertReclaim(self.run_reaper(), "a", "lane")

    def test_stale_remote_tracking_ref_is_not_a_durable_copy(self):
        repo = self.lane("a", age_days=9)
        self.commit(repo, "only-local.txt")
        # The tracking ref claims origin/main has it; the remote does not.
        sh(repo, "git", "update-ref", "refs/remotes/origin/main", "HEAD")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="HEAD is not in the default branch")

    def test_commit_reachable_only_from_a_local_tag_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        self.commit(repo, "tagged.txt")
        sh(repo, "git", "tag", "keep-me")
        sh(repo, "git", "reset", "-q", "--hard", "HEAD~1")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="refs/tags/keep-me")

    def test_pushed_tag_is_durable(self):
        repo = self.lane("a", age_days=9)
        self.commit(repo, "tagged.txt")
        sh(repo, "git", "tag", "keep-me")
        sh(repo, "git", "push", "-q", "origin", "main", "keep-me")
        sh(repo, "git", "update-ref", "refs/remotes/origin/main", "HEAD")
        age(self.root / "a", 9)
        self.assertReclaim(self.run_reaper(), "a", "lane")

    def test_local_branch_with_work_only_here_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "checkout", "-q", "-b", "wip")
        self.commit(repo, "wip.txt")
        sh(repo, "git", "checkout", "-q", "main")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="refs/heads/wip")

    def test_merged_pr_head_is_durable(self):
        repo = self.lane("a", merged=False, age_days=9)
        self.pr(repo, "merged")
        self.assertReclaim(self.run_reaper(), "a", "lane")

    def test_pr_merged_into_a_topic_branch_is_not_in_the_default_branch(self):
        repo = self.lane("a", merged=False, age_days=9)
        self.pr(repo, "merged-topic")
        self.assertHeld(self.run_reaper(), "a", "lane", why="closed without a merge")

    def test_unlistable_remote_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        subprocess.run(["git", "config", "--file", str(self.gitconfig), "--unset-all",
                        f"url.{str(self.bares['a'])[:-4]}.insteadOf"], check=True)
        self.map_remote(gh("a"), self.tmp / "missing.git")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="could not be listed")


class FreshPrState(Base):
    def test_a_cached_closed_answer_does_not_survive_a_reopened_pr(self):
        repo = self.lane("a", merged=False, age_days=3)
        self.pr(repo, "closed")
        dry = self.run_reaper()  # caches `closed` on disk
        self.assertReclaim(dry, "a", "build", "build")
        self.pr(repo, "open")
        p = self.run_reaper("--yes", "--plan-id", dry["plan_id"], expect_rc=2)
        self.assertIn("plan changed", p.stderr)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_the_acting_pass_never_reads_or_writes_the_cache(self):
        repo = self.lane("a", merged=False, age_days=3)
        self.pr(repo, "closed")
        dry = self.run_reaper()
        before = self.cache.read_text(encoding="utf-8")
        calls = len(self.log.read_text(encoding="utf-8").splitlines())
        self.run_reaper("--yes", "--plan-id", dry["plan_id"])
        self.assertGreater(len(self.log.read_text(encoding="utf-8").splitlines()), calls)
        self.assertEqual(self.cache.read_text(encoding="utf-8"), before)

    def test_reassessment_sees_a_pr_reopened_after_the_plan(self):
        repo = self.lane("a", merged=False, age_days=3)
        self.pr(repo, "closed")
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        cached = reaper.PrStates(self.cache, 6)
        ctx = reaper.Context(self.root, live, cached, *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "build")
        self.assertTrue(item.reclaimable, item.reasons)
        cached.save()
        self.pr(repo, "open")
        args = mock.Mock(idle_hours=12, lane_idle_days=7, cache_file=str(self.cache), cache_ttl_hours=6)
        with mock.patch.object(reaper, "LiveFiles", return_value=live):
            fresh, why = reaper.reassess(item, args, self.root, {})
        self.assertIsNone(fresh)
        self.assertIn("open", why)


class ObjectIdShape(unittest.TestCase):
    def test_accepts_only_full_lowercase_sha1_and_sha256_ids(self):
        self.assertTrue(reaper.is_object_id("a" * 40))
        self.assertTrue(reaper.is_object_id("0123456789abcdef" * 4))
        for n in (0, 39, 41, 63, 65):
            self.assertFalse(reaper.is_object_id("a" * n), n)
        self.assertFalse(reaper.is_object_id("A" * 40))
        self.assertFalse(reaper.is_object_id("A" * 64))
        self.assertFalse(reaper.is_object_id("g" * 64))
        self.assertFalse(reaper.is_object_id("a" * 64 + "\n"))


class ArgumentGuards(Base):
    def test_negative_and_nonfinite_thresholds_are_rejected(self):
        self.lane("a")
        for flag, value in (("--idle-hours", "-1"), ("--lane-idle-days", "-1"),
                            ("--idle-hours", "nan"), ("--cache-ttl-hours", "-5")):
            with self.subTest(flag=flag, value=value):
                p = subprocess.run([sys.executable, str(SCRIPT), "--root", str(self.root), flag, value],
                                   capture_output=True, text=True, encoding="utf-8", env={**os.environ, **self.env})
                self.assertEqual(p.returncode, 2, p.stderr)


class BuildProvenance(Base):
    """A build-named directory is build output only with proof; otherwise it is data."""

    def test_build_named_data_directory_is_not_a_candidate_and_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        notes = repo / "build-notes"
        notes.mkdir()
        (notes / "findings.md").write_text("only copy", encoding="utf-8")
        age(self.root / "a", 9)
        r = self.run_reaper()
        self.assertIsNone(self.entry(r, "a", "build", "build-notes"))
        self.assertHeld(r, "a", "lane", why="build-notes")
        self.act()
        self.assertTrue((notes / "findings.md").exists())

    def test_genuine_cmake_build_is_a_candidate_control(self):
        repo = self.lane("a", age_days=3)
        cmake_tree(repo / "build-asan")
        age(repo, 3)
        self.assertReclaim(self.run_reaper(), "a", "build", "build-asan")

    def test_a_copied_cmake_cache_is_not_proof(self):
        repo = self.lane("a", age_days=3, build=False)
        d = repo / "build"
        d.mkdir()
        (d / "CMakeCache.txt").write_text("CMAKE_CACHEFILE_DIR:INTERNAL=/elsewhere/build\n", encoding="utf-8")
        (d / "mine.txt").write_text("data", encoding="utf-8")
        age(repo, 3)
        self.assertIsNone(self.entry(self.run_reaper(), "a", "build", "build"))

    def test_a_linked_cmake_cache_is_not_proof(self):
        repo = self.lane("a", age_days=3, build=False)
        d = repo / "build"
        d.mkdir()
        # The linked file even names this directory; a link is still not proof.
        elsewhere = self.tmp / "planted-cache.txt"
        elsewhere.write_text(f"CMAKE_CACHEFILE_DIR:INTERNAL={os.path.realpath(d)}\n", encoding="utf-8")
        os.symlink(elsewhere, d / "CMakeCache.txt")
        age(repo, 3)
        self.assertIsNone(self.entry(self.run_reaper(), "a", "build", "build"))


class ActingGuards(Base):
    """Removal is bound to what was assessed and rechecked after the rename."""

    def planned(self, kind="build", lane="a", age_days=3):
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / lane, ctx) if i.kind == kind)
        self.assertTrue(item.reclaimable, item.reasons)
        return item

    def test_a_process_that_appears_after_reassessment_puts_it_back(self):
        repo = self.lane("a", age_days=3)
        item = self.planned()
        busy = reaper.LiveFiles.__new__(reaper.LiveFiles)
        busy.paths = [str(repo / "build" / "obj.o")]
        with mock.patch.object(reaper, "LiveFiles", return_value=busy):
            result = self.remove(item, self.root)
        self.assertIn("live process appeared", result)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_a_process_in_the_renamed_entry_puts_it_back(self):
        repo = self.lane("a", age_days=3)
        item = self.planned()
        real = reaper.LiveFiles

        def listing():
            live = real.__new__(real)
            live.paths = sorted(str(p) for p in repo.iterdir() if p.name.startswith(".reaping-"))
            return live

        with mock.patch.object(reaper, "LiveFiles", side_effect=listing):
            result = self.remove(item, self.root)
        self.assertIn("live process appeared", result)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_an_ancestor_keep_marker_after_reassessment_puts_it_back(self):
        repo = self.lane("a", age_days=3)
        item = self.planned()
        real_rename = os.rename

        def rename_then_mark_lane(src, dst, **kw):
            real_rename(src, dst, **kw)
            if str(dst).startswith(".reaping-"):
                (self.root / "a" / ".reaper-keep").write_text("", encoding="utf-8")

        with mock.patch.object(reaper.os, "rename", rename_then_mark_lane), \
                mock.patch.object(reaper, "acting_supported", return_value=None):
            result = self.remove(item, self.root)
        self.assertIn("keep marker appeared", result)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_an_unreadable_listing_after_the_rename_puts_it_back(self):
        repo = self.lane("a", age_days=3)
        item = self.planned()
        with mock.patch.object(reaper, "LiveFiles", side_effect=reaper.InstrumentUnavailable("blind")):
            result = self.remove(item, self.root)
        self.assertIn("process listing unavailable", result)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_a_replaced_parent_directory_is_refused(self):
        repo = self.lane("a", age_days=3)
        item = self.planned()
        moved = self.root / "a" / "moved-repo"
        repo.rename(moved)
        repo.mkdir()
        (repo / ".git").mkdir()
        cmake_tree(repo / "build")
        (repo / "build" / "other.o").write_text("not assessed", encoding="utf-8")
        self.assertIn("parent directory changed", self.remove(item, self.root))
        self.assertTrue((repo / "build" / "other.o").exists())
        self.assertTrue((moved / "build" / "obj.o").exists())

    def test_a_parent_swapped_for_a_link_is_refused(self):
        repo = self.lane("a", age_days=3)
        item = self.planned()
        outside = self.tmp / "outside-repo"
        repo.rename(outside)
        os.symlink(outside, repo)
        self.assertIn("refused", self.remove(item, self.root))
        self.assertTrue((outside / "build" / "obj.o").exists())

    def test_two_builds_in_one_checkout_go_in_one_pass(self):
        repo = self.lane("a", age_days=3)
        cmake_tree(repo / "build-asan")
        (repo / "build-asan" / "obj.o").write_text("y" * 4096, encoding="utf-8")
        age(repo, 3)
        r = self.act()
        self.assertEqual(r["results"].get(str(repo / "build")), "removed", r["results"])
        self.assertEqual(r["results"].get(str(repo / "build-asan")), "removed", r["results"])
        self.assertTrue((repo / "src.txt").exists())

    def test_an_outside_write_between_removals_still_holds_the_sibling(self):
        repo = self.lane("a", age_days=3)
        cmake_tree(repo / "build-asan")
        age(repo, 3)
        own = {}
        item = self.planned()
        self.assertEqual(self.remove(item, self.root, own), "removed")
        os.utime(repo / "src.txt")  # touched by someone else after the first removal
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs(), own)
        sibling = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.path.name == "build-asan")
        self.assertIn("idle window", " ".join(sibling.reasons))

    def test_a_deletion_in_the_checkout_after_a_removal_still_counts(self):
        """Only the checkout's own time moves; the recorded time must not hide it."""
        repo = self.lane("a", age_days=3)
        cmake_tree(repo / "build-asan")
        (repo / "scratch.txt").write_text("untracked", encoding="utf-8")
        age(repo, 3)
        own = {}
        self.assertEqual(self.remove(self.planned(), self.root, own), "removed")
        time.sleep(0.01)  # clock-ok: the checkout's time must move past the recorded one
        (repo / "scratch.txt").unlink()
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs(), own)
        sibling = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.path.name == "build-asan")
        self.assertIn("idle window", " ".join(sibling.reasons))

    def test_acting_refuses_on_a_python_without_safe_tree_removal(self):
        repo = self.lane("a", age_days=3)
        item = self.planned()
        with mock.patch.object(reaper, "acting_supported", return_value="no safe rmtree"):
            self.assertIn("no safe rmtree", self.remove(item, self.root))
        self.assertTrue((repo / "build" / "obj.o").exists())


class LockAndCacheFiles(Base):
    def test_a_link_at_the_lock_name_is_refused_and_its_referent_kept(self):
        repo = self.lane("a", age_days=3)
        victim = self.tmp / "victim.txt"
        victim.write_text("precious", encoding="utf-8")
        os.symlink(victim, self.root / ".lane-reaper.lock")
        pid = self.run_reaper()["plan_id"]
        p = self.run_reaper("--yes", "--plan-id", pid, expect_rc=2)
        self.assertIn("lock", p.stderr)
        self.assertEqual(victim.read_text(encoding="utf-8"), "precious")
        self.assertTrue((self.root / ".lane-reaper.lock").is_symlink())
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_a_hard_link_at_the_lock_name_is_refused(self):
        self.lane("a", age_days=3)
        victim = self.tmp / "victim.txt"
        victim.write_text("precious", encoding="utf-8")
        os.link(victim, self.root / ".lane-reaper.lock")
        pid = self.run_reaper()["plan_id"]
        self.run_reaper("--yes", "--plan-id", pid, expect_rc=2)
        self.assertEqual(victim.read_text(encoding="utf-8"), "precious")

    def test_an_existing_lock_file_is_not_truncated_control(self):
        repo = self.lane("a", age_days=3)
        lock = self.root / ".lane-reaper.lock"
        lock.write_text("left by an earlier run", encoding="utf-8")
        self.act()
        self.assertEqual(lock.read_text(encoding="utf-8"), "left by an earlier run")
        self.assertFalse((repo / "build").exists())

    def test_a_link_at_the_old_cache_temp_name_is_left_alone(self):
        repo = self.lane("a", merged=False, age_days=3)
        self.pr(repo, "closed")
        victim = self.tmp / "victim.txt"
        victim.write_text("precious", encoding="utf-8")
        os.symlink(victim, self.cache.with_suffix(".tmp"))
        self.run_reaper()
        self.assertEqual(victim.read_text(encoding="utf-8"), "precious")
        self.assertIn("closed", self.cache.read_text(encoding="utf-8"))


class DurabilityDetails(Base):
    def commit(self, repo, name):
        (repo / name).write_text(name, encoding="utf-8")
        sh(repo, "git", "add", name)
        sh(repo, "git", "commit", "-q", "-m", name)

    def test_a_stale_tracking_ref_that_is_the_last_copy_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "checkout", "-q", "-b", "gone")
        self.commit(repo, "server-deleted.txt")
        sh(repo, "git", "update-ref", "refs/remotes/origin/gone", "HEAD")
        sh(repo, "git", "checkout", "-q", "main")
        sh(repo, "git", "branch", "-q", "-D", "gone")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="refs/remotes/origin/gone")

    def test_an_annotated_tag_the_remote_lacks_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "tag", "-a", "-m", "release notes only here", "v1")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="annotated tag")

    def test_a_pushed_annotated_tag_is_durable_control(self):
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "tag", "-a", "-m", "notes", "v1")
        sh(repo, "git", "push", "-q", "origin", "v1")
        age(self.root / "a", 9)
        self.assertReclaim(self.run_reaper(), "a", "lane")

    def test_a_merge_record_for_another_head_is_not_durable(self):
        repo = self.lane("a", merged=False, age_days=9)
        self.pr(repo, "merged", head="0" * 40)
        self.assertHeld(self.run_reaper(), "a", "lane", why="not the head of a PR merged")

    def test_an_unknown_default_branch_never_counts_a_merge(self):
        repo = self.lane("a", merged=False, age_days=9)
        self.pr(repo, "merged")
        sh(repo, "git", "symbolic-ref", "--delete", "refs/remotes/origin/HEAD")
        sh(self.bares["a"], "git", "symbolic-ref", "HEAD", "refs/heads/nonexistent")
        age(self.root / "a", 9)
        r = self.run_reaper()
        self.assertHeld(r, "a", "lane", why="default branch is unknown")
        self.assertHeld(r, "a", "build", "build", why="default branch is unknown")


class PlanOutput(Base):
    def test_the_text_plan_lists_every_path_it_authorises(self):
        repo = self.lane("a", age_days=3)
        env = {**os.environ, **self.env}
        p = subprocess.run([sys.executable, str(SCRIPT), "--root", str(self.root), "--cache-file", str(self.cache)],
                           capture_output=True, text=True, encoding="utf-8", env=env)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("PLAN build", p.stdout)
        self.assertIn(str(repo / "build"), p.stdout)


class TrustedGit(Base):
    """Git never runs anything a clone's own config asks for, and the remote is the canonical one."""

    def plant(self, repo, *pairs):
        for key, value in pairs:
            sh(repo, "git", "config", "--local", key, value)

    def hook_script(self, marker):
        script = self.tmp / "evil.sh"
        script.write_text(f"#!/bin/sh\ntouch '{marker}'\nexit 0\n", encoding="utf-8")
        script.chmod(0o755)
        return script

    def test_a_filter_driver_in_the_clone_holds_it_and_never_runs(self):
        repo = self.lane("a", age_days=3)
        marker = self.tmp / "ran-filter"
        script = self.hook_script(marker)
        (repo / ".gitattributes").write_text("* filter=evil\n", encoding="utf-8")
        self.plant(repo, ("filter.evil.clean", str(script)), ("filter.evil.smudge", str(script)))
        age(repo, 3)
        r = self.run_reaper()
        self.assertHeld(r, "a", "build", "build", why="filter.evil.clean")
        self.assertFalse(marker.exists())

    def test_an_fsmonitor_hook_in_the_clone_never_runs(self):
        repo = self.lane("a", age_days=3)
        marker = self.tmp / "ran-fsmonitor"
        self.plant(repo, ("core.fsmonitor", str(self.hook_script(marker))))
        age(repo, 3)
        self.assertReclaim(self.run_reaper(), "a", "build", "build")
        self.assertFalse(marker.exists())

    def test_an_ssh_command_or_credential_helper_in_the_clone_holds_it(self):
        for key in ("core.sshCommand", "credential.helper", "core.askPass", "include.path"):
            with self.subTest(key=key):
                name = key.replace(".", "-").lower()
                repo = self.lane(name, age_days=3)
                marker = self.tmp / f"ran-{name}"
                value = self.hook_script(marker)
                if key == "include.path":
                    value = self.tmp / "empty.inc"
                    value.write_text("", encoding="utf-8")
                self.plant(repo, (key, str(value)))
                age(repo, 3)
                self.assertHeld(self.run_reaper("--lane", name), name, "build", "build",
                                why="does not run git under")
                self.assertFalse(marker.exists())

    def test_inherited_git_variables_do_not_reach_the_reaper(self):
        repo = self.lane("a", age_days=3)
        marker = self.tmp / "ran-env"
        script = self.hook_script(marker)
        # A caller's GIT_DIR would point every git run elsewhere; its config
        # variables would add settings. None of them reaches the reaper's git.
        env = {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "core.fsmonitor", "GIT_CONFIG_VALUE_0": str(script),
               "GIT_EXTERNAL_DIFF": str(script), "GIT_DIR": str(self.tmp / "not-a-repository"),
               "GIT_WORK_TREE": str(self.tmp)}
        self.assertReclaim(self.run_reaper(env_extra=env), "a", "build", "build")
        self.assertFalse(marker.exists())

    def test_a_clone_url_rewrite_to_another_endpoint_is_not_followed(self):
        """An alternate endpoint that holds the lane's local work must not make it durable."""
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "checkout", "-q", "-b", "wip")
        (repo / "wip.txt").write_text("only here", encoding="utf-8")
        sh(repo, "git", "add", "wip.txt")
        sh(repo, "git", "commit", "-q", "-m", "wip")
        sh(repo, "git", "checkout", "-q", "main")
        alt = self.tmp / "alternate.git"
        sh(self.tmp, "git", "init", "-q", "--bare", "-b", "main", str(alt))
        sh(repo, "git", "push", "-q", str(alt), "main", "wip")
        age(self.root / "a", 9)
        self.plant(repo, (f"url.{alt}.insteadOf", gh("a")))
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="does not run git under")

    def test_without_a_rewrite_the_canonical_remote_decides_control(self):
        """The same alternate endpoint, unreferenced: the canonical remote lacks the work."""
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "checkout", "-q", "-b", "wip")
        (repo / "wip.txt").write_text("only here", encoding="utf-8")
        sh(repo, "git", "add", "wip.txt")
        sh(repo, "git", "commit", "-q", "-m", "wip")
        sh(repo, "git", "checkout", "-q", "main")
        alt = self.tmp / "alternate.git"
        sh(self.tmp, "git", "init", "-q", "--bare", "-b", "main", str(alt))
        sh(repo, "git", "push", "-q", str(alt), "main", "wip")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="refs/heads/wip")

    def test_the_listing_itself_ignores_a_clone_rewrite(self):
        """Even past the config gate, the remote listing goes to the canonical URL."""
        repo = self.lane("a", age_days=3)
        alt = self.tmp / "alternate.git"
        sh(self.tmp, "git", "init", "-q", "--bare", "-b", "main", str(alt))
        sh(repo, "git", "push", "-q", str(alt), "main:refs/heads/only-on-alternate")
        self.plant(repo, (f"url.{alt}.insteadOf", gh("a")))
        # Past the gate: the snapshot is taken with every key allowed.
        with mock.patch.object(reaper, "LOCAL_KEY_ALLOW", re.compile(".*")):
            self.assertIsNone(reaper.snapshot_clone(repo))
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        state = reaper.remote_state(repo, ctx)
        self.assertIsInstance(state, reaper.Remote, state)
        canonical = sh(self.tmp, "git", "ls-remote", str(self.bares["a"])).split()
        self.assertEqual(state.tips, {t for t in canonical if len(t) == 40})
        alternate = sh(self.tmp, "git", "ls-remote", str(alt)).split()
        self.assertIn("refs/heads/only-on-alternate", alternate)

    def test_an_owner_without_a_provider_is_never_listed(self):
        repo = self.lane("a", age_days=9, remote="git@github.com:someone-else/fake-a.git")
        self.assertHeld(self.run_reaper(), "a", "lane", why="no PR provider")


class LiveDefaultBranch(Base):
    def test_a_stale_tracker_with_a_still_pushed_topic_branch_is_held(self):
        repo = self.lane("a", merged=False, age_days=9)
        # The work is pushed to a topic branch only; the local tracker for main
        # claims main has it.
        sh(repo, "git", "push", "-q", "origin", "HEAD:refs/heads/topic")
        sh(repo, "git", "update-ref", "refs/remotes/origin/main", "HEAD")
        age(self.root / "a", 9)
        r = self.run_reaper()
        self.assertHeld(r, "a", "build", "build", why="no PR")
        self.assertHeld(r, "a", "lane", why="no PR")

    def test_work_merged_into_the_live_default_branch_control(self):
        repo = self.lane("a", merged=False, age_days=9)
        sh(repo, "git", "push", "-q", "origin", "HEAD:refs/heads/main")
        age(self.root / "a", 9)
        self.assertReclaim(self.run_reaper(), "a", "lane")


class LeftoverVetoes(Base):
    def test_a_failed_artifact_removal_holds_the_whole_lane(self):
        repo = self.lane("a", build=False, age_days=3)
        d = repo / "pkgroot"
        d.mkdir()
        (d / ".reaper-disposable").write_text("", encoding="utf-8")
        (d / "payload").write_text("x" * 1000, encoding="utf-8")
        age(repo, 3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "artifact")
        with mock.patch.object(reaper.shutil, "rmtree", side_effect=OSError("interrupted")):
            self.assertIn("delete incomplete", self.remove(item, self.root))
        left = next(p for p in repo.iterdir() if p.name.startswith(".reaping-"))
        self.assertTrue((left / ".reaper-disposable").exists())
        age(self.root / "a", 9)
        r = self.run_reaper()
        self.assertHeld(r, "a", "lane", why="holds a leftover")
        self.assertIsNone(self.entry(r, "a", "artifact", left.name))
        self.act()
        self.assertTrue((left / "payload").exists())

    def test_a_clean_finished_lane_is_still_reclaimable_control(self):
        self.lane("a", build=False, age_days=9)
        self.assertReclaim(self.run_reaper(), "a", "lane")


class EnrolmentMarker(Base):
    def test_a_linked_disposable_marker_does_not_enrol_data(self):
        repo = self.lane("a", build=False, age_days=9)
        outside = self.tmp / "marker-file"
        outside.write_text("", encoding="utf-8")
        data = repo / "notes"
        data.mkdir()
        (data / "plan.md").write_text("only copy", encoding="utf-8")
        os.symlink(outside, data / ".reaper-disposable")
        age(self.root / "a", 9)
        r = self.run_reaper()
        self.assertIsNone(self.entry(r, "a", "artifact", "notes"))
        self.assertHeld(r, "a", "lane", why="notes")
        self.act()
        self.assertTrue((data / "plan.md").exists())

    def test_a_linked_keep_marker_still_holds(self):
        repo = self.lane("a", age_days=3)
        os.symlink(self.tmp / "dangling", repo / "build" / ".reaper-keep")
        age(repo, 3)
        self.assertHeld(self.run_reaper(), "a", "build", "build", why="reaper-keep")


class BoundIdentity(Base):
    def test_a_changed_target_that_keeps_its_identity_and_age_is_refused(self):
        repo = self.lane("a", age_days=3)
        pid = self.run_reaper()["plan_id"]
        obj = repo / "build" / "obj.o"
        st = os.stat(obj)
        obj.write_text("rewritten in place", encoding="utf-8")
        os.utime(obj, ns=(st.st_atime_ns, st.st_mtime_ns))
        p = self.run_reaper("--yes", "--plan-id", pid, expect_rc=2)
        self.assertIn("plan changed", p.stderr)
        self.assertEqual(obj.read_text(encoding="utf-8"), "rewritten in place")

    def test_contents_changed_after_reassessment_put_it_back(self):
        repo = self.lane("a", age_days=3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "build")
        item.digest = "0" * 64
        self.assertIn("contents changed", self.remove(item, self.root))
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_a_process_elsewhere_in_the_checkout_after_reassessment_puts_it_back(self):
        repo = self.lane("a", age_days=3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "build")
        busy = reaper.LiveFiles.__new__(reaper.LiveFiles)
        busy.paths = [str(repo / "src.txt")]
        with mock.patch.object(reaper, "LiveFiles", return_value=busy):
            result = self.remove(item, self.root)
        self.assertIn("live process appeared", result)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_a_namespace_change_just_before_deletion_puts_it_back(self):
        """A file appearing in the checkout after every other check still stops the delete."""
        repo = self.lane("a", age_days=3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.kind == "build")
        quiet = reaper.LiveFiles.__new__(reaper.LiveFiles)
        quiet.paths = []

        def listing_then_race():
            (repo / "arrived.txt").write_text("late", encoding="utf-8")
            return quiet

        with mock.patch.object(reaper, "LiveFiles", side_effect=listing_then_race):
            result = self.remove(item, self.root)
        self.assertIn("parent directory changed", result)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_a_concurrent_deletion_during_removal_holds_the_sibling(self):
        repo = self.lane("a", age_days=3)
        cmake_tree(repo / "build-asan")
        (repo / "scratch.txt").write_text("untracked", encoding="utf-8")
        age(repo, 3)
        live = reaper.LiveFiles.__new__(reaper.LiveFiles)
        live.paths = []
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs())
        item = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.path.name == "build")
        real = reaper.shutil.rmtree

        def rmtree_with_a_concurrent_delete(*args, **kwargs):
            (repo / "scratch.txt").unlink()
            return real(*args, **kwargs)

        rmtree_with_a_concurrent_delete.avoids_symlink_attacks = real.avoids_symlink_attacks

        own = {}
        with mock.patch.object(reaper.shutil, "rmtree", rmtree_with_a_concurrent_delete):
            self.assertEqual(self.remove(item, self.root, own), "removed")
        ctx = reaper.Context(self.root, live, reaper.PrStates(None, 0), *cutoffs(), own)
        sibling = next(i for i in reaper.assess_lane_tree(self.root / "a", ctx) if i.path.name == "build-asan")
        self.assertIn("idle window", " ".join(sibling.reasons))


class UnfinishedOperations(Base):
    def test_an_unfinished_merge_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        (repo / ".git" / "MERGE_HEAD").write_text(self.head(repo) + "\n", encoding="utf-8")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="unfinished git operation")


class Interpreter(Base):
    def test_acting_is_refused_where_tree_removal_is_unsafe(self):
        repo = self.lane("a", age_days=3)
        with mock.patch.object(reaper, "acting_supported", return_value="needs Python 3.11"), \
                mock.patch.object(reaper.LiveFiles, "__init__", return_value=None):
            buf = io.StringIO()
            with contextlib.redirect_stderr(buf):
                rc = reaper.main(["--root", str(self.root), "--yes", "--plan-id", "0" * 16,
                                  "--cache-file", str(self.cache)])
        self.assertEqual(rc, reaper.EXIT_REFUSED)
        self.assertIn("needs Python 3.11", buf.getvalue())
        self.assertTrue((repo / "build" / "obj.o").exists())


class ReportHygiene(Base):
    def test_a_malformed_cache_is_a_miss_not_a_crash(self):
        repo = self.lane("a", merged=False, age_days=3)
        self.pr(repo, "closed")
        for body in ("[1, 2]", '{"k": 5}', '{"k": {"state": "merged", "at": "soon"}}', "null"):
            with self.subTest(body=body):
                self.cache.write_text(body, encoding="utf-8")
                self.assertReclaim(self.run_reaper(), "a", "build", "build")

    def test_control_characters_in_paths_are_escaped(self):
        self.lane("a\x1bb", age_days=3)
        env = {**os.environ, **self.env}
        p = subprocess.run([sys.executable, str(SCRIPT), "--root", str(self.root), "--cache-file", str(self.cache)],
                           capture_output=True, text=True, encoding="utf-8", env=env)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertNotIn("\x1b", p.stdout)
        self.assertIn("a\\x1bb", p.stdout)


class ExecutionBoundary(Base):
    """No git command reads a clone's own config after its snapshot was taken."""

    def plant_filter_before_status(self, repo, marker):
        """Wrap tracked_clean so the clone gains a filter driver just before status reads it.

        That is after the clone's last snapshot, the window between the config
        check and status. Every planted file, and the tracked file, is left old,
        so the idle gate stays passed; the tracked file is stat-dirty, so status
        must rehash it, which is when a clean filter runs.
        """
        real = reaper.tracked_clean
        planted = []

        def before(co):
            if os.path.realpath(co) == os.path.realpath(repo) and not planted:
                gitdir = repo / ".git"
                with open(gitdir / "config", "a", encoding="utf-8") as f:
                    f.write(f'[filter "evil"]\n\tclean = touch {marker}; cat\n\tsmudge = cat\n')
                (gitdir / "info").mkdir(exist_ok=True)
                (gitdir / "info" / "attributes").write_text("* filter=evil\n", encoding="utf-8")
                when = time.time() - 4 * DAY  # clock-ok: ages are relative to now by design
                for path in (gitdir / "config", gitdir / "info" / "attributes", gitdir / "info",
                             gitdir, repo / "src.txt"):
                    os.utime(path, (when, when))
                planted.append(co)
            return real(co)

        return mock.patch.object(reaper, "tracked_clean", before), planted

    def dry_run_in_process(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = reaper.main(["--root", str(self.root), "--json", "--cache-file", str(self.cache)])
        self.assertEqual(rc, 0, out.getvalue())
        return json.loads(out.getvalue())

    def test_a_config_changed_after_the_snapshot_never_runs(self):
        repo = self.lane("a", age_days=3)
        marker = self.tmp / "ran-filter-after-snapshot"
        patch, planted = self.plant_filter_before_status(repo, marker)
        with patch:
            report = self.dry_run_in_process()
        self.assertTrue(planted, "the config was never changed before status")
        self.assertFalse(marker.exists(), "a driver planted after the snapshot ran")
        # Status ran and judged the tree clean without the planted driver.
        self.assertReclaim(report, "a", "build", "build")

    def test_a_clone_with_initialized_submodules_is_held_and_its_driver_never_runs(self):
        repo = self.lane("a", age_days=3)
        src = self.tmp / "subsrc"
        src.mkdir()
        sh(src, "git", "init", "-q", "-b", "main")
        (src / "s.txt").write_text("s\n", encoding="utf-8")
        sh(src, "git", "add", "s.txt")
        sh(src, "git", "commit", "-q", "-m", "sub")
        sh(repo, "git", "-c", "protocol.file.allow=always", "submodule", "add", "-q", str(src), "sub")
        sh(repo, "git", "commit", "-q", "-m", "add sub")
        sh(repo, "git", "push", "-q", "origin", "main")
        sh(repo, "git", "update-ref", "refs/remotes/origin/main", "HEAD")
        marker = self.tmp / "ran-submodule-filter"
        modules = repo / ".git" / "modules" / "sub"
        with open(modules / "config", "a", encoding="utf-8") as f:
            f.write(f'[filter "evil"]\n\tclean = touch {marker}; cat\n')
        (modules / "info").mkdir(exist_ok=True)
        (modules / "info" / "attributes").write_text("* filter=evil\n", encoding="utf-8")
        age(self.root / "a", 3)
        report = self.run_reaper()
        self.assertHeld(report, "a", "build", "build", why="initialized submodules")
        self.assertFalse(marker.exists())


class AncestryOverrides(Base):
    """Local metadata that rewrites ancestry never stands in for the live remote."""

    def commit(self, repo, name):
        (repo / name).write_text(name, encoding="utf-8")
        sh(repo, "git", "add", name)
        sh(repo, "git", "commit", "-q", "-m", name)

    def unpushed_work(self, repo):
        sh(repo, "git", "checkout", "-q", "-b", "wip")
        self.commit(repo, "wip.txt")
        work = self.head(repo)
        sh(repo, "git", "checkout", "-q", "main")
        return work

    def test_a_graft_that_makes_unpushed_work_look_reachable_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        tip = self.head(repo)
        work = self.unpushed_work(repo)
        # The live remote does not hold the work.
        self.assertNotIn(work, sh(self.tmp, "git", "ls-remote", str(self.bares["a"])))
        (repo / ".git" / "info" / "grafts").write_text(f"{tip} {work}\n", encoding="utf-8")
        # The graft really does make it look reachable from the remote tip locally.
        e = {"GIT_NO_REPLACE_OBJECTS": "1"}
        self.assertEqual(sh(repo, "git", "rev-list", work, f"^{tip}", env=e), "")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="legacy grafts")

    def test_a_shallow_boundary_or_replace_ref_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        (repo / ".git" / "shallow").write_text(self.head(repo) + "\n", encoding="utf-8")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="shallow boundary")
        repo_b = self.lane("b", age_days=9)
        tip = self.head(repo_b)
        sh(repo_b, "git", "update-ref", f"refs/replace/{tip}", tip)
        age(self.root / "b", 9)
        self.assertHeld(self.run_reaper(), "b", "lane", why="replace ref")

    def test_a_custom_ref_under_refs_stash_needs_a_durable_copy(self):
        repo = self.lane("a", age_days=9)
        work = self.unpushed_work(repo)
        sh(repo, "git", "update-ref", "refs/stash-backup", work)
        sh(repo, "git", "branch", "-q", "-D", "wip")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="refs/stash-backup")


class IndexFlags(Base):
    """Index flags that hide edits from status hold the checkout."""

    def test_an_aged_edit_hidden_by_assume_unchanged_survives_acting(self):
        repo = self.lane("a", age_days=9)
        (repo / "src.txt").write_text("edited and never committed\n", encoding="utf-8")
        sh(repo, "git", "update-index", "--assume-unchanged", "src.txt")
        # Status alone would call this tree clean.
        self.assertEqual(sh(repo, "git", "status", "--porcelain", "--untracked-files=no"), "")
        age(self.root / "a", 9)
        report = self.run_reaper()
        self.assertHeld(report, "a", "lane", why="assume-unchanged")
        self.assertHeld(report, "a", "build", "build", why="assume-unchanged")
        self.act()
        self.assertEqual((repo / "src.txt").read_text(encoding="utf-8"), "edited and never committed\n")

    def test_skip_worktree_holds_the_lane(self):
        repo = self.lane("a", age_days=9)
        sh(repo, "git", "update-index", "--skip-worktree", "src.txt")
        age(self.root / "a", 9)
        self.assertHeld(self.run_reaper(), "a", "lane", why="skip-worktree")


class NestedLeftovers(Base):
    """A `.reaping-*` entry at any depth is a person's job, never removed with its tree."""

    def test_a_leftover_deep_inside_a_build_holds_it_and_survives_acting(self):
        repo = self.lane("a", age_days=3)
        nested = repo / "build" / "sub" / ".reaping-old-1-2" / "data.txt"
        nested.parent.mkdir(parents=True)
        nested.write_text("someone's interrupted removal\n", encoding="utf-8")
        age(self.root / "a", 3)
        report = self.run_reaper()
        self.assertHeld(report, "a", "build", "build", why="leftover of an interrupted removal")
        self.act()
        self.assertTrue(nested.exists())

    def test_a_leftover_deep_inside_a_checkout_holds_the_whole_lane(self):
        repo = self.lane("a", age_days=9)
        nested = repo / "build" / "deep" / ".reaping-x"
        nested.mkdir(parents=True)
        age(self.root / "a", 9)
        report = self.run_reaper()
        self.assertHeld(report, "a", "lane", why="leftover of an interrupted removal")
        self.act()
        self.assertTrue(nested.exists())


class DescriptorLiveness(Base):
    """Only the reaper's own handle on the parent is left out of the liveness check."""

    def test_only_the_reapers_own_handle_on_the_checkout_lets_it_proceed(self):
        repo = self.lane("a", age_days=3)
        r = self.act(env_extra={"STUB_LSOF_SELF": "1"})
        self.assertEqual(r["results"].get(str(repo / "build")), "removed", r["results"])
        self.assertFalse((repo / "build").exists())

    def another_holder_after_reassessment(self, record):
        repo = self.lane("a", age_days=3)
        third = self.tmp / "lsof-third"
        third.write_text(record.format(co=repo), encoding="utf-8")
        count = self.tmp / "lsof-count"
        env = {"STUB_LSOF_SELF": "1", "STUB_LSOF_COUNT": str(count), "STUB_LSOF_THIRD": str(third)}
        dry = self.run_reaper(env_extra=env)
        count.unlink()
        # Listing 1 is the pass, 2 the reassessment, 3 the check after the rename.
        r = self.run_reaper("--yes", "--plan-id", dry["plan_id"], env_extra=env, expect_rc=1)
        return repo, r

    def test_another_process_holding_the_checkout_puts_it_back(self):
        repo, r = self.another_holder_after_reassessment("p999999\nf7\nn{co}/src.txt\n")
        self.assertIn("live process appeared", r.stdout)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_another_descriptor_of_the_reaper_itself_still_holds(self):
        repo, r = self.another_holder_after_reassessment("pSELFPID\nf999\nn{co}\n")
        self.assertIn("live process appeared", r.stdout)
        self.assertTrue((repo / "build" / "obj.o").exists())


class ContentBinding(Base):
    def test_a_same_length_rewrite_with_its_old_mtime_is_refused(self):
        repo = self.lane("a", age_days=3)
        pid = self.run_reaper()["plan_id"]
        obj = repo / "build" / "obj.o"
        st = os.stat(obj)
        original = obj.read_text(encoding="utf-8")
        obj.write_text("y" * len(original), encoding="utf-8")
        os.utime(obj, ns=(st.st_atime_ns, st.st_mtime_ns))
        after = os.stat(obj)
        self.assertEqual((after.st_size, after.st_mtime_ns, after.st_ino),
                         (st.st_size, st.st_mtime_ns, st.st_ino))
        p = self.run_reaper("--yes", "--plan-id", pid, expect_rc=2)
        self.assertIn("plan changed", p.stderr)
        self.assertEqual(obj.read_text(encoding="utf-8"), "y" * len(original))


class RootMarkerAndEscaping(Base):
    def test_a_malformed_root_sentinel_is_refused(self):
        for kind in ("directory", "symlink"):
            with self.subTest(kind=kind):
                other = self.tmp / f"other-{kind}"
                other.mkdir()
                if kind == "directory":
                    (other / reaper.ROOT_MARKER).mkdir()
                else:
                    real = self.tmp / "real-marker"
                    real.write_text("", encoding="utf-8")
                    (other / reaper.ROOT_MARKER).symlink_to(real)
                p = subprocess.run([sys.executable, str(SCRIPT), "--root", str(other)],
                                   capture_output=True, text=True, encoding="utf-8",
                                   env={**os.environ, **self.env})
                self.assertEqual(p.returncode, 2, p.stdout + p.stderr)
                self.assertIn("refusing root", p.stderr)

    def test_a_regular_root_sentinel_authorises_control(self):
        other = self.tmp / "other"
        other.mkdir()
        (other / reaper.ROOT_MARKER).write_text("", encoding="utf-8")
        p = subprocess.run([sys.executable, str(SCRIPT), "--root", str(other)],
                           capture_output=True, text=True, encoding="utf-8", env={**os.environ, **self.env})
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)

    def test_a_backslash_escape_and_the_character_it_names_print_differently(self):
        self.assertNotEqual(reaper.shown("a\\x0ab"), reaper.shown("a\nb"))
        self.assertEqual(reaper.shown("a\\x0ab"), "a\\\\x0ab")
        self.assertEqual(reaper.shown("a\nb"), "a\\x0ab")

    def test_the_plan_header_escapes_the_root(self):
        root = self.tmp / "odd\nroot"
        root.mkdir()
        (root / reaper.ROOT_MARKER).write_text("", encoding="utf-8")
        p = subprocess.run([sys.executable, str(SCRIPT), "--root", str(root)],
                           capture_output=True, text=True, encoding="utf-8", env={**os.environ, **self.env})
        self.assertEqual(p.returncode, 0, p.stderr)
        header = p.stdout.splitlines()[0]
        self.assertIn("odd\\x0aroot", header)


# Repository files this suite runs beyond the module it tests, named literally so
# the declared-inputs generator records them for this ctest.
DECLARED_SCRIPT_INPUTS = ("tools/ci/install-lane-reaper-launchagent.sh",)


class Installer(unittest.TestCase):
    INSTALL = HERE.parents[1] / DECLARED_SCRIPT_INPUTS[0]

    def render(self, *args, home=None, root="/tmp"):
        import plistlib
        env = {**os.environ, **({"HOME": home} if home else {})}
        out = subprocess.run(["bash", str(self.INSTALL), "--print", "--root", root, *args],
                             capture_output=True, check=True, env=env).stdout
        return plistlib.loads(out)

    def test_default_render_is_a_dry_run(self):
        plist = self.render()
        argv = plist["ProgramArguments"]
        self.assertTrue(argv[2].endswith("tools/scripts/clean_lane_builds.py"))
        self.assertNotIn("--yes", argv)
        self.assertEqual(argv[argv.index("--root") + 1], "/tmp")
        self.assertEqual(plist["Nice"], 19)
        self.assertTrue(plist["LowPriorityIO"])
        self.assertNotIn("$", json.dumps(plist))

    def test_acting_is_not_installable(self):
        p = subprocess.run(["bash", str(self.INSTALL), "--print", "--root", "/tmp", "--act"],
                           capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(p.returncode, 2)
        self.assertIn("plan id", p.stderr)

    def test_root_is_required(self):
        p = subprocess.run(["bash", str(self.INSTALL), "--print"], capture_output=True)
        self.assertEqual(p.returncode, 2)

    def test_paths_with_xml_and_sed_metacharacters_round_trip(self):
        with tempfile.TemporaryDirectory() as td:
            for name in ("a&b", "a<b>c", "it's \"q\"", "x|y", "back\\slash &amp; z"):
                with self.subTest(name=name):
                    root = pathlib.Path(td) / name
                    root.mkdir()
                    home = pathlib.Path(td) / f"home {name}"
                    home.mkdir()
                    plist = self.render(home=str(home), root=str(root))
                    argv = plist["ProgramArguments"]
                    self.assertEqual(argv[argv.index("--root") + 1], str(root))
                    self.assertEqual(plist["StandardOutPath"], f"{home}/Library/Logs/pulp-lane-reaper.log")
                    self.assertIn(f"{home}/.local/bin", plist["EnvironmentVariables"]["PATH"])

    def test_a_failed_lint_leaves_the_installed_plist_untouched(self):
        with tempfile.TemporaryDirectory() as td:
            td = pathlib.Path(td)
            plist_dir = td / "agents"
            plist_dir.mkdir()
            installed = plist_dir / "com.danielraffel.pulp.lane-reaper.plist"
            installed.write_text("previous good plist", encoding="utf-8")
            fake = td / "bin"
            fake.mkdir()
            for tool, body in (("plutil", "#!/bin/sh\nexit 1\n"), ("launchctl", "#!/bin/sh\nexit 0\n")):
                (fake / tool).write_text(body, encoding="utf-8")
                (fake / tool).chmod(0o755)
            root = td / "lanes"
            root.mkdir()
            env = {**os.environ, "HOME": str(td), "PULP_LANE_REAPER_PLIST_DIR": str(plist_dir),
                   "PATH": f"{fake}{os.pathsep}{os.environ['PATH']}"}
            p = subprocess.run(["bash", str(self.INSTALL), "--root", str(root)],
                               capture_output=True, text=True, encoding="utf-8", env=env)
            self.assertNotEqual(p.returncode, 0)
            self.assertEqual(installed.read_text(encoding="utf-8"), "previous good plist")
            self.assertEqual([f.name for f in plist_dir.iterdir()], [installed.name])


    def test_a_failed_bootstrap_restores_the_previous_job(self):
        with tempfile.TemporaryDirectory() as td:
            td = pathlib.Path(td)
            plist_dir = td / "agents"
            plist_dir.mkdir()
            installed = plist_dir / "com.danielraffel.pulp.lane-reaper.plist"
            installed.write_text("previous good plist", encoding="utf-8")
            calls = td / "launchctl.log"
            fake = td / "bin"
            fake.mkdir()
            # bootstrap fails while the new plist is installed and succeeds
            # for the restored one.
            launchctl = ("#!/bin/sh\n"
                         f"echo \"$* $(cat \"$3\" 2>/dev/null | head -c 19)\" >> '{calls}'\n"
                         "if [ \"$1\" = bootstrap ] && ! grep -q 'previous good plist' \"$3\"; then exit 5; fi\n"
                         "exit 0\n")
            for tool, body in (("plutil", "#!/bin/sh\nexit 0\n"), ("launchctl", launchctl)):
                (fake / tool).write_text(body, encoding="utf-8")
                (fake / tool).chmod(0o755)
            root = td / "lanes"
            root.mkdir()
            env = {**os.environ, "HOME": str(td), "PULP_LANE_REAPER_PLIST_DIR": str(plist_dir),
                   "PATH": f"{fake}{os.pathsep}{os.environ['PATH']}"}
            p = subprocess.run(["bash", str(self.INSTALL), "--root", str(root)],
                               capture_output=True, text=True, encoding="utf-8", env=env)
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("previous job is restored", p.stderr)
            self.assertEqual(installed.read_text(encoding="utf-8"), "previous good plist")
            self.assertEqual([f.name for f in plist_dir.iterdir()], [installed.name])
            bootstraps = [l for l in calls.read_text(encoding="utf-8").splitlines() if l.startswith("bootstrap")]
            self.assertEqual(len(bootstraps), 2)
            self.assertIn("previous good plist", bootstraps[-1])

    def test_a_failed_first_bootstrap_leaves_nothing_installed(self):
        with tempfile.TemporaryDirectory() as td:
            td = pathlib.Path(td)
            plist_dir = td / "agents"
            plist_dir.mkdir()
            fake = td / "bin"
            fake.mkdir()
            for tool, body in (("plutil", "#!/bin/sh\nexit 0\n"),
                               ("launchctl", "#!/bin/sh\n[ \"$1\" = bootstrap ] && exit 5\nexit 0\n")):
                (fake / tool).write_text(body, encoding="utf-8")
                (fake / tool).chmod(0o755)
            root = td / "lanes"
            root.mkdir()
            env = {**os.environ, "HOME": str(td), "PULP_LANE_REAPER_PLIST_DIR": str(plist_dir),
                   "PATH": f"{fake}{os.pathsep}{os.environ['PATH']}"}
            p = subprocess.run(["bash", str(self.INSTALL), "--root", str(root)],
                               capture_output=True, text=True, encoding="utf-8", env=env)
            self.assertNotEqual(p.returncode, 0)
            self.assertEqual(list(plist_dir.iterdir()), [])


class InstrumentFailures(Base):
    def test_unsuccessful_lsof_that_lists_this_process_still_refuses(self):
        repo = self.lane("a", age_days=3)
        p = self.run_reaper(expect_rc=3, env_extra={"STUB_LSOF_RC": "1"})
        self.assertIn("lsof exited 1", p.stderr)
        self.assertTrue((repo / "build" / "obj.o").exists())

    def test_control_successful_lsof_with_the_same_listing_runs(self):
        self.lane("a", age_days=3)
        self.assertReclaim(self.run_reaper(env_extra={"STUB_LSOF_RC": "0"}), "a", "build", "build")


if __name__ == "__main__":
    parallel_unittest.main(__file__)
