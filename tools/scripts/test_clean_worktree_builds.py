#!/usr/bin/env python3
"""Fixture tests for tools/scripts/clean_worktree_builds.sh.

The script deletes directories, so the tests build a real throwaway repository
— a bare origin, a clone that plays the main checkout, and real
`git worktree add` worktrees in each state the gate distinguishes — and drive
the script against that. Nothing outside the temporary directory is touched.

What is proved here, in rough order of how much it matters:

  1. The safety invariant refuses every shape of wrong path, including the one
     from the near-miss this script encodes: a path handed in from a list some
     other process wrote.
  2. `--yes` removes `build/` and nothing else: source, uncommitted work, the
     worktree, `.git`, and lookalike directories all survive.
  3. Each gate independently keeps a directory, including unique history,
     missing/stale lineage, active use, and recent writes.
  4. The main checkout is never reaped, even when its branch is gone from
     origin — the case a live host cannot demonstrate on demand.

Run:
    python3 tools/scripts/test_clean_worktree_builds.py
"""

from __future__ import annotations

import os
import pathlib
import selectors
import shutil
import subprocess
import tempfile
import time
import unittest

import parallel_unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
SCRIPT = REPO_ROOT / "tools" / "scripts" / "clean_worktree_builds.sh"


def git(cwd: pathlib.Path, *args: str) -> str:
    env = dict(
        os.environ,
        GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@e",
        GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@e",
    )
    # A parent git hook environment would redirect these at the real repo.
    for var in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR"):
        env.pop(var, None)
    res = subprocess.run(
        ["git", *args], cwd=str(cwd), env=env,
        capture_output=True, text=True, check=True,
    )
    return res.stdout


class Fixture:
    """A bare origin, a main checkout holding the script, and worktrees."""

    _template: tempfile.TemporaryDirectory | None = None

    def __init__(self, tmp: pathlib.Path) -> None:
        # Match Git's physical spelling on macOS (/private/var, not /var).
        self._paths(tmp.resolve())
        # Every test starts from the same two commits, so they are made once
        # and copied. The copy gets its own origin URL and a fresh index.
        if Fixture._template is None:
            Fixture._template = tempfile.TemporaryDirectory()
            Fixture.__new__(Fixture)._build(pathlib.Path(Fixture._template.name).resolve())
        shutil.copytree(Fixture._template.name, self.tmp, symlinks=True, dirs_exist_ok=True)
        git(self.main, "remote", "set-url", "origin", str(self.origin))
        git(self.main, "update-index", "-q", "--refresh")

    def _paths(self, tmp: pathlib.Path) -> None:
        self.tmp = tmp
        # Spelled so the reconciler can derive OWNER/REPO from the origin URL:
        # it matches `github.com/<owner>/<name>` at the end of the URL, so a
        # purely local path satisfies it with no network and no production change.
        self.origin = self.tmp / "github.com" / "acme" / "widget.git"
        self.main = self.tmp / "main-checkout"
        self.wts = self.tmp / "wts"

    def _build(self, tmp: pathlib.Path) -> None:
        self._paths(tmp)
        self.origin.parent.mkdir(parents=True, exist_ok=True)
        self.wts.mkdir()

        subprocess.run(
            ["git", "init", "--bare", "-b", "main", str(self.origin)],
            check=True, capture_output=True,
        )
        subprocess.run(
            ["git", "clone", str(self.origin), str(self.main)],
            check=True, capture_output=True,
        )
        (self.main / "README").write_text("seed\n")
        # The gate takes git's ignore rules as the per-item evidence that a
        # build directory is regenerable, so the fixture has to carry the same
        # ignore rule the real repository does. Without it every fixture build
        # dir is unignored, the gate keeps all of them, and every deletion test
        # fails while asserting nothing about deletion.
        (self.main / ".gitignore").write_text("build/\nbuild-*/\n")
        git(self.main, "add", "README", ".gitignore")
        git(self.main, "commit", "-m", "seed")
        git(self.main, "push", "-u", "origin", "main")

        scripts = self.main / "tools" / "scripts"
        scripts.mkdir(parents=True)
        (scripts / "clean_worktree_builds.sh").write_text(SCRIPT.read_text())
        shutil.copy(REPO_ROOT / "tools" / "scripts" / "build_hand_made.py", scripts)
        # The reaper reconciles lineage before deciding, so the fixture carries
        # the reconciler too. Without it the reconcile step is a silent no-op and
        # the squash assertion below would pass for the wrong reason.
        _lin = scripts / "worktree_lineage.sh"
        _lin.write_text((REPO_ROOT / "tools" / "scripts" / "worktree_lineage.sh").read_text())
        _lin.chmod(0o755)
        ci = self.main / "tools" / "ci"
        ci.mkdir(parents=True)
        (ci / "build_dir_lock.py").write_text(
            (REPO_ROOT / "tools" / "ci" / "build_dir_lock.py").read_text())
        git(self.main, "add", "tools")
        git(self.main, "commit", "-m", "script")
        git(self.main, "push")

    @property
    def script(self) -> pathlib.Path:
        return self.main / "tools" / "scripts" / "clean_worktree_builds.sh"

    def advance_main(self, marker: str) -> str:
        (self.main / marker).write_text(marker)
        git(self.main, "add", marker)
        git(self.main, "commit", "-m", marker)
        git(self.main, "push")
        return git(self.main, "rev-parse", "HEAD").strip()

    def mark_lineage(self, worktree: pathlib.Path, *, status: str = "merged",
                     durable_sha: str | None = None,
                     pr: str = "https://github.com/example/pulp/pull/1") -> None:
        branch = git(worktree, "branch", "--show-current").strip()
        head = durable_sha or git(worktree, "rev-parse", "HEAD").strip()
        git(self.main, "config", "--local",
            f"branch.{branch}.pulpWorktreeStatus", status)
        git(self.main, "config", "--local",
            f"branch.{branch}.pulpWorktreeDurableSha", head)
        if pr:
            git(self.main, "config", "--local",
                f"branch.{branch}.pulpWorktreePr", pr)

    def merge_and_mark(self, worktree: pathlib.Path) -> None:
        branch = git(worktree, "branch", "--show-current").strip()
        git(self.main, "merge", "--ff-only", branch)
        git(self.main, "push")
        self.mark_lineage(worktree)
        self.advance_main(f"after-{branch}.txt")

    def add_worktree(self, name: str, *, branch: str | None = None,
                     commit: bool = True, push: bool = False,
                     detach: bool = False, build: bool = True) -> pathlib.Path:
        path = self.wts / name
        if detach:
            git(self.main, "worktree", "add", "--detach", str(path), "HEAD")
        else:
            git(self.main, "worktree", "add", "-b", branch or name, str(path))
        if commit and not detach:
            (path / f"{name}.txt").write_text(name)
            git(path, "add", f"{name}.txt")
            git(path, "commit", "-m", name)
        if push and not detach:
            git(path, "push", "-u", "origin", branch or name)
        if build:
            self.make_build(path)
        # Source and uncommitted work that must survive every run.
        (path / "src").mkdir(exist_ok=True)
        (path / "src" / "keep.txt").write_text("source")
        (path / "uncommitted.txt").write_text("never committed")
        return path

    @staticmethod
    def make_build(worktree: pathlib.Path, *, stale: bool = True) -> pathlib.Path:
        build = worktree / "build"
        (build / "obj").mkdir(parents=True, exist_ok=True)
        (build / "obj" / "a.o").write_text("x" * 64)
        (build / "CMakeCache.txt").write_text("cache")
        if stale:
            # Older than any idle window the tests use.
            old = time.time() - 86_400
            for p in (build / "obj" / "a.o", build / "CMakeCache.txt",
                      build / "obj", build):
                os.utime(p, (old, old))
        return build


def run_script(fx: Fixture, *args: str, env_extra: dict | None = None,
               timeout: float = 120) -> subprocess.CompletedProcess:
    env = dict(os.environ)
    for var in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR",
                "PULP_WORKTREES_ROOT", "PULP_WORKTREE_BUILD_IDLE_HOURS",
                "PULP_REAP_LIB_ONLY", "PULP_REAP_SAME_DEVICE_AS",
                "PULP_REAP_STOP_AT_FREE_BYTES", "PULP_REAP_STOP_AT_PATH",
                "PULP_REAP_TEST_QUARANTINE_BARRIER",
                "PULP_REAP_TEST_QUARANTINE_BARRIER_TIMEOUT"):
        env.pop(var, None)
    env["PULP_BUILD_DIR_LOCK_ROOT"] = str(fx.tmp / "build-dir-locks")
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        ["bash", str(fx.script), *args], cwd=str(fx.main), env=env,
        capture_output=True, text=True, timeout=timeout,
    )


def start_quarantine_watcher(wt: pathlib.Path, action: str,
                             barrier: pathlib.Path, *, hold: float = 0.0,
                             env_extra: dict | None = None,
                             ready_timeout: float = 60.0) -> subprocess.Popen:
    """Spawn a helper that acts inside the reaper's quarantine window.

    The window between the rename of `build/` and the safety gates that close
    it is well under a second, so a helper that merely polls for the quarantine
    entry races the reaper: on a loaded host the reaper's re-checks can finish
    before the helper acts, and the test then reads its own missed cue as the
    script having done the wrong thing. Polling is also visible to the reaper:
    `glob` holds the worktree directory open while it scans it, and the
    reaper's `lsof` snapshot correctly reads an open descriptor on the worktree
    as a live process working in it. Caught before the rename that keeps the
    directory without ever opening the window; caught after it, it restores
    the build before the helper's own event lands. So the helper never touches
    the worktree while it waits; it watches only the barrier file, which lives
    outside it. Both ends are handshaken instead:

      * startup -- the helper announces itself after its imports, and this
        returns only once that announcement arrives;
      * the window -- the reaper, run with PULP_REAP_TEST_QUARANTINE_BARRIER
        set to `barrier` (see `barrier_env`), writes `<barrier>.ready` naming
        the quarantine and waits; the helper acts, then creates
        `<barrier>.done`, and only then does the reaper re-check.

    `action` is the already-indented body to run once the quarantine entry
    exists, with `root` bound to the worktree path and `p` to a one-element
    list holding the quarantine path. `hold` keeps the helper alive for that
    many seconds AFTER it signals, so state the action opened (a file handle)
    is still live when the reaper re-checks.
    """
    src = (
        "import os, pathlib, subprocess, sys, time\n"
        "root=pathlib.Path(os.environ['WATCH_ROOT'])\n"
        "barrier=os.environ['WATCH_BARRIER']\n"
        "sys.stdout.write('ready\\n'); sys.stdout.flush()\n"
        "deadline=time.time()+120\n"
        "while time.time()<deadline:\n"
        " if os.path.exists(barrier+'.ready'):\n"
        "  p=[pathlib.Path(barrier+'.ready').read_text().strip()]\n"
        + action +
        "  pathlib.Path(barrier+'.done').write_text('done')\n"
        f"  time.sleep({float(hold)!r})\n"
        "  break\n"
        " time.sleep(0.001)\n"
    )
    env = {**os.environ, "WATCH_ROOT": str(wt), "WATCH_BARRIER": str(barrier)}
    if env_extra:
        env.update(env_extra)
    proc = subprocess.Popen(
        ["python3", "-c", src], env=env,
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
    )
    with selectors.DefaultSelector() as sel:
        sel.register(proc.stdout, selectors.EVENT_READ)
        if sel.select(timeout=ready_timeout) and proc.stdout.readline().strip() == "ready":
            return proc
    proc.kill()
    proc.wait()
    raise AssertionError("quarantine watcher never signalled readiness")


BARRIER_VAR = "PULP_REAP_TEST_QUARANTINE_BARRIER"
BARRIER_TIMEOUT_VAR = "PULP_REAP_TEST_QUARANTINE_BARRIER_TIMEOUT"


def barrier_env(barrier: pathlib.Path, timeout: int | None = None) -> dict:
    """Environment that makes the reaper rendezvous at `barrier`."""
    env = {BARRIER_VAR: str(barrier)}
    if timeout is not None:
        env[BARRIER_TIMEOUT_VAR] = str(timeout)
    return env


def lib_eval(fx: Fixture, snippet: str) -> subprocess.CompletedProcess:
    """Source the script in lib-only mode and exercise its helpers."""
    env = dict(os.environ, PULP_REAP_LIB_ONLY="1")
    for var in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR"):
        env.pop(var, None)
    return subprocess.run(
        ["bash", "-c", f'source "{fx.script}"\n{snippet}'],
        cwd=str(fx.main), env=env, capture_output=True, text=True, timeout=60,
    )


class FixtureTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self._td.name).resolve()
        self.fx = Fixture(self.root)

    def tearDown(self) -> None:
        self._td.cleanup()


class SafetyInvariantTests(FixtureTestCase):
    """`assert_reapable_path` refuses everything that is not a worktree build."""

    def _roots_file(self, *roots: pathlib.Path) -> pathlib.Path:
        f = self.root / "roots"
        f.write_text("".join(f"{r}\n" for r in roots))
        return f

    def _check(self, path, roots) -> subprocess.CompletedProcess:
        return lib_eval(
            self.fx,
            f'rc=0; assert_reapable_path "{path}" "{roots}" || rc=$?; echo "rc=$rc"',
        )

    def test_accepts_a_real_worktree_build(self) -> None:
        wt = self.fx.add_worktree("wt-ok")
        r = self._check(wt / "build", self._roots_file(wt))
        self.assertIn("rc=0", r.stdout, r.stderr)

    def test_refuses_a_path_that_is_not_a_build_dir(self) -> None:
        # The near-miss shape: a destructive loop handed a path from a list
        # another process wrote. Nothing about it is a build directory.
        wt = self.fx.add_worktree("wt-x")
        foreign = self.root / "GB|LIVE|AGE_D|BRANCH_STATE"
        foreign.mkdir()
        r = self._check(foreign, self._roots_file(wt))
        self.assertIn("rc=1", r.stdout, r.stderr)
        self.assertIn("not an absolute path ending in a build artifact dir", r.stderr)
        self.assertTrue(foreign.is_dir(), "the refused path must be untouched")

    def test_refuses_a_relative_path(self) -> None:
        wt = self.fx.add_worktree("wt-rel")
        r = self._check("build", self._roots_file(wt))
        self.assertIn("rc=1", r.stdout, r.stderr)

    def test_refuses_a_symlink_named_build(self) -> None:
        wt = self.fx.add_worktree("wt-link", build=False)
        victim = self.root / "victim"
        victim.mkdir()
        (victim / "precious.txt").write_text("do not delete")
        (wt / "build").symlink_to(victim)
        r = self._check(wt / "build", self._roots_file(wt))
        self.assertIn("rc=1", r.stdout, r.stderr)
        self.assertIn("symlink", r.stderr)

    def test_refuses_when_the_parent_is_not_a_git_worktree(self) -> None:
        plain = self.root / "plain"
        (plain / "build").mkdir(parents=True)
        r = self._check(plain / "build", self._roots_file(plain))
        self.assertIn("rc=1", r.stdout, r.stderr)
        self.assertIn("not a git worktree", r.stderr)

    def test_refuses_a_worktree_this_run_did_not_enumerate(self) -> None:
        # Even a genuine worktree build is refused if it is not in the list this
        # run produced — the defence against acting on someone else's data.
        wt = self.fx.add_worktree("wt-unlisted")
        other = self.fx.add_worktree("wt-listed")
        r = self._check(wt / "build", self._roots_file(other))
        self.assertIn("rc=1", r.stdout, r.stderr)
        self.assertIn("not an enumerated worktree", r.stderr)

    def test_refuses_when_the_roots_file_is_missing(self) -> None:
        wt = self.fx.add_worktree("wt-noroots")
        r = self._check(wt / "build", self.root / "nope")
        self.assertIn("rc=1", r.stdout, r.stderr)

    def test_refuses_a_registered_root_replaced_by_a_symlink(self) -> None:
        wt = self.fx.add_worktree("wt-root-link")
        real = wt.with_name("wt-root-link-real")
        roots = self._roots_file(wt)
        wt.rename(real)
        wt.symlink_to(real, target_is_directory=True)
        try:
            r = self._check(wt / "build", roots)
            self.assertIn("rc=1", r.stdout, r.stderr)
            self.assertIn("symlink/replacement component", r.stderr)
            self.assertTrue((real / "build").is_dir())
        finally:
            wt.unlink()
            real.rename(wt)


class PathAliasTests(FixtureTestCase):
    """The /private spelling problem, tested where it is deterministic.

    macOS resolves /tmp, /var and /etc through /private. `git worktree list`
    reports the physical path; a build command line usually carries whatever the
    caller typed. Matching only one spelling made the process gate miss a live
    build in a /tmp worktree — and this repo really does keep worktrees there.
    On Linux the two spellings coincide, so the end-to-end process test cannot
    exercise this; these cases can, on any platform.
    """

    def _aliases(self, path: str) -> list[str]:
        r = lib_eval(self.fx, f'path_aliases "{path}"')
        self.assertEqual(r.returncode, 0, r.stderr)
        return [l for l in r.stdout.splitlines() if l]

    def test_private_spelling_yields_the_bare_one(self) -> None:
        self.assertEqual(
            self._aliases("/private/tmp/wt-x"), ["/private/tmp/wt-x", "/tmp/wt-x"])

    def test_bare_spelling_yields_the_private_one(self) -> None:
        self.assertEqual(
            self._aliases("/var/folders/x/wt"), ["/var/folders/x/wt", "/private/var/folders/x/wt"])

    def test_an_ordinary_path_has_exactly_one_spelling(self) -> None:
        self.assertEqual(
            self._aliases("/Volumes/Workshop/Code/wt"), ["/Volumes/Workshop/Code/wt"])

    def test_process_match_crosses_the_two_spellings(self) -> None:
        snap = self.root / "ps"
        snap.write_text("cmake --build /tmp/wt-busy/build -j8\n/sbin/launchd\n")
        hit = lib_eval(
            self.fx,
            f'PS_SNAPSHOT="{snap}"; LSOF_SNAPSHOT="{snap}.lsof"; : > "$LSOF_SNAPSHOT"; rc=0; '
            f'a_live_process_is_using "/private/tmp/wt-busy" || rc=$?; echo "rc=$rc"',
        )
        self.assertIn("rc=0", hit.stdout, hit.stderr)

    def test_process_match_does_not_fire_on_an_unrelated_path(self) -> None:
        # The other direction: without this the matcher could return 0 always
        # and the test above would prove nothing.
        snap = self.root / "ps"
        snap.write_text("cmake --build /tmp/wt-busy/build -j8\n")
        miss = lib_eval(
            self.fx,
            f'PS_SNAPSHOT="{snap}"; LSOF_SNAPSHOT="{snap}.lsof"; : > "$LSOF_SNAPSHOT"; rc=0; '
            f'a_live_process_is_using "/private/tmp/wt-idle" || rc=$?; echo "rc=$rc"',
        )
        self.assertIn("rc=1", miss.stdout, miss.stderr)


class GateTests(FixtureTestCase):
    """Each condition of the five-part gate keeps a directory on its own."""

    def test_branch_gone_with_unique_history_is_kept(self) -> None:
        wt = self.fx.add_worktree("wt-gone")
        # Even a forged/stale terminal record cannot override unique history.
        self.fx.mark_lineage(wt)
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("unique or unproven history", r.stdout)
        self.assertTrue((wt / "build").is_dir())

    def test_branch_live_on_origin_is_kept(self) -> None:
        wt = self.fx.add_worktree("wt-live", push=True)
        r = run_script(self.fx, "--verbose")
        self.assertNotIn(f"would remove {wt}", r.stdout)
        self.assertIn("unique or unproven history", r.stdout)
        self.assertTrue((wt / "build").is_dir())

    def test_merged_branch_is_reapable_even_while_it_still_exists(self) -> None:
        wt = self.fx.add_worktree("wt-merged", push=True)
        merged_tip = git(wt, "rev-parse", "HEAD").strip()
        # Land it, then move main past it so the worktree is a strict ancestor.
        git(self.fx.main, "merge", "--ff-only", "wt-merged")
        git(self.fx.main, "push")
        self.fx.mark_lineage(wt)
        self.fx.advance_main("later.txt")
        r = run_script(self.fx)
        self.assertIn(str(wt / "build"), r.stdout)
        self.assertIn("(merged, lineage-proven)", r.stdout)
        self.assertTrue(merged_tip)

    def test_squash_merged_head_is_reapable_with_live_pr_proof(self) -> None:
        wt = self.fx.add_worktree("wt-squash")
        source_head = git(wt, "rev-parse", "HEAD").strip()
        self.fx.advance_main("concurrent-main.txt")
        git(self.fx.main, "cherry-pick", source_head)
        merge_sha = git(self.fx.main, "rev-parse", "HEAD").strip()
        self.assertNotEqual(source_head, merge_sha)
        git(self.fx.main, "push")
        self.fx.mark_lineage(wt, pr="https://github.com/example/pulp/pull/77")
        self.fx.advance_main("after-squash.txt")
        shim = self.root / "bin"
        shim.mkdir()
        gh = shim / "gh"
        gh.write_text(
            "#!/bin/sh\n"
            "printf 'closed\\t2026-08-25T00:00:00Z\\t%s\\tmain\\t%s\\n' "
            '"$PR_HEAD" "$MERGE_SHA"\n'
        )
        gh.chmod(0o755)
        r = run_script(
            self.fx,
            env_extra={
                "PATH": f"{shim}:{os.environ['PATH']}",
                "PR_HEAD": source_head,
                "MERGE_SHA": merge_sha,
            },
        )
        self.assertIn(str(wt / "build"), r.stdout)
        self.assertIn("(merged, lineage-proven)", r.stdout)

    def test_merged_history_without_lineage_is_reaped(self) -> None:
        wt = self.fx.add_worktree("wt-unclassified")
        branch = git(wt, "branch", "--show-current").strip()
        git(self.fx.main, "merge", "--ff-only", branch)
        git(self.fx.main, "push")
        self.fx.advance_main("later-unclassified.txt")
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertIn("git-ancestry-proven", r.stdout)
        self.assertFalse((wt / "build").is_dir())
        self.assertTrue((wt / "src" / "keep.txt").exists())

    def test_active_lineage_is_kept(self) -> None:
        # The invariant this name states survives the ancestry relaxation. The
        # head IS a strict ancestor of the tip here, so git alone would call it
        # merged; an explicit `active` row still vetoes. Ancestry proves the
        # head landed, never that work in the worktree stopped.
        wt = self.fx.add_worktree("wt-active")
        self.fx.merge_and_mark(wt)
        self.fx.mark_lineage(wt, status="active")
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertIn("records it active", r.stdout)
        self.assertTrue((wt / "build").is_dir())

    def test_unmarked_merged_head_is_reaped_with_no_lineage_row_at_all(self) -> None:
        # The case the fleet actually produces. Closing a worktree out is a step
        # someone has to take and most agent sessions end without it, so the
        # common shape is not a stale row — it is NO row. "Absence of a record is
        # not evidence of non-merge": git can answer this on demand, and nobody
        # should have to run worktree_lineage.sh by hand first.
        #
        # Measured 2026-09-25: a host running a build of this script from before
        # the ancestry relaxation reported 0 of 54 build dirs reapable and held
        # ~192 GB, because every candidate was waiting on bookkeeping.
        wt = self.fx.add_worktree("wt-unmarked")
        branch = git(wt, "branch", "--show-current").strip()
        git(self.fx.main, "merge", "--ff-only", branch)
        git(self.fx.main, "push")
        self.fx.advance_main("after-unmarked.txt")
        # No mark_lineage() anywhere, and assert that rather than trusting it:
        # a fixture that quietly wrote a row would make this pass for the wrong
        # reason and the break-confirm below would still look correct.
        for field in ("Status", "DurableSha", "Pr"):
            self.assertEqual(
                git(self.fx.main, "config", "--local", "--default", "", "--get",
                    f"branch.{branch}.pulpWorktree{field}").strip(), "",
                f"fixture must leave branch.{branch}.pulpWorktree{field} unset")
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("git-ancestry-proven", r.stdout)
        self.assertFalse(
            (wt / "build").exists(),
            "an unmarked worktree whose head landed must be reapable without a "
            "manual reconcile:\n" + r.stdout + r.stderr)
        # Only build/ goes; the checkout and its committed work stay.
        self.assertTrue((wt / "wt-unmarked.txt").is_file())

    def _squash_landed(self, name: str) -> pathlib.Path:
        """A worktree whose branch landed as a SQUASH commit on main.

        A squash rewrites history, so the head is deliberately NOT an ancestor of
        main and no merge commit names it as a second parent. Git ancestry cannot
        prove it and neither can the merge-commit reconcile; before
        --squash-patch-id these build dirs were kept forever.
        """
        wt = self.fx.add_worktree(name, build=False)
        branch = git(wt, "branch", "--show-current").strip()
        # Squash the branch onto main the way GitHub does: one commit carrying
        # the branch's whole diff, subject ending in `(#N)`.
        git(self.fx.main, "merge", "--squash", branch)
        git(self.fx.main, "commit", "-m", f"{name}: squashed (#4242)")
        git(self.fx.main, "push")
        self.fx.advance_main(f"after-{name}.txt")
        head = git(wt, "rev-parse", "HEAD").strip()
        tip = git(self.fx.main, "rev-parse", "origin/main").strip()
        self.assertNotEqual(head, tip)
        # The premise: ancestry genuinely cannot prove this one.
        anc = subprocess.run(["git", "-C", str(wt), "merge-base",
                              "--is-ancestor", head, tip], capture_output=True)
        self.assertNotEqual(anc.returncode, 0,
                            "fixture must produce a head that is NOT an ancestor")
        for field in ("Status", "DurableSha", "Pr"):
            self.assertEqual(
                git(self.fx.main, "config", "--local", "--default", "", "--get",
                    f"branch.{branch}.pulpWorktree{field}").strip(), "",
                f"fixture must leave pulpWorktree{field} unset")
        Fixture.make_build(wt, stale=True)
        return wt

    def test_squash_landed_worktree_is_reaped_without_a_manual_reconcile(self) -> None:
        wt = self._squash_landed("wt-squashed")
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("lineage reconciled", r.stdout)
        self.assertFalse(
            (wt / "build").exists(),
            "a squash-landed worktree must be reapable without anyone running "
            "worktree_lineage.sh by hand:\n" + r.stdout + r.stderr)
        self.assertTrue((wt / "wt-squashed.txt").is_file())

    def test_without_the_reconcile_the_squash_landed_worktree_is_kept(self) -> None:
        # The control. Same fixture, same gates, one variable. If this also
        # reaped, the test above would prove nothing about the reconcile.
        wt = self._squash_landed("wt-squashed")
        r = run_script(self.fx, "--verbose", "--yes",
                       env_extra={"PULP_REAP_SKIP_RECONCILE": "1"})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue(
            (wt / "build").is_dir(),
            "with the reconcile skipped nothing can prove a squash landing, so "
            "the build dir must be kept:\n" + r.stdout + r.stderr)

    def test_stale_lineage_head_is_reaped_on_git_ancestry(self) -> None:
        # The row records `merged` against a sha that is not this head, so the
        # registry proves nothing. It is a bookkeeping gap, not a claim that
        # somebody is here, and git can answer the question the row cannot.
        wt = self.fx.add_worktree("wt-stale-lineage")
        self.fx.merge_and_mark(wt)
        self.fx.mark_lineage(wt, durable_sha="0" * 40)
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertIn("git-ancestry-proven", r.stdout)
        self.assertFalse((wt / "build").is_dir())
        self.assertTrue((wt / "src" / "keep.txt").exists())
        self.assertTrue((wt / "uncommitted.txt").exists())

    def test_same_head_branch_switch_invalidates_final_identity(self) -> None:
        wt = self.fx.add_worktree("wt-original")
        head = git(wt, "rev-parse", "HEAD").strip()
        self.fx.merge_and_mark(wt)
        git(wt, "switch", "-c", "wt-new-active")
        self.fx.mark_lineage(wt)
        r = lib_eval(
            self.fx,
            f'DEFAULT_BRANCH=main; rc=0; '
            f'current_worktree_identity_proves_merge "{wt}" "{head}" "wt-original" '
            f'"$(git rev-parse refs/remotes/origin/main)" || rc=$?; '
            f'echo "rc=$rc"',
        )
        self.assertIn("rc=1", r.stdout, r.stderr)
        self.assertTrue((wt / "build").is_dir())

    def test_changed_origin_tip_invalidates_final_identity(self) -> None:
        wt = self.fx.add_worktree("wt-tip-moved")
        head = git(wt, "rev-parse", "HEAD").strip()
        self.fx.merge_and_mark(wt)
        expected_tip = git(self.fx.main, "rev-parse", "refs/remotes/origin/main").strip()
        git(self.fx.main, "update-ref", "refs/remotes/origin/main", head)
        r = lib_eval(
            self.fx,
            f'DEFAULT_BRANCH=main; rc=0; '
            f'current_worktree_identity_proves_merge "{wt}" "{head}" "wt-tip-moved" '
            f'"{expected_tip}" || rc=$?; echo "rc=$rc"',
        )
        self.assertIn("rc=1", r.stdout, r.stderr)
        self.assertTrue((wt / "build").is_dir())

    def test_merged_lineage_without_pr_provenance_is_reaped(self) -> None:
        # A PR URL is the only proof a SQUASH-landed head can have, because its
        # source head is deliberately not an ancestor. This head is an ancestor,
        # so the missing URL costs nothing — git answers directly.
        wt = self.fx.add_worktree("wt-no-pr")
        self.fx.merge_and_mark(wt)
        branch = git(wt, "branch", "--show-current").strip()
        git(self.fx.main, "config", "--local", "--unset-all",
            f"branch.{branch}.pulpWorktreePr")
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertIn("git-ancestry-proven", r.stdout)
        self.assertFalse((wt / "build").is_dir())

    def test_worktree_sitting_at_the_main_tip_is_kept(self) -> None:
        # No commits of its own: indistinguishable from one created minutes ago,
        # and ancestry alone would call it merged.
        wt = self.fx.add_worktree("wt-at-tip", commit=False)
        r = run_script(self.fx, "--verbose")
        self.assertIn("no commits of its own", r.stdout)
        self.assertTrue((wt / "build").is_dir())

    def test_recently_modified_build_is_kept(self) -> None:
        wt = self.fx.add_worktree("wt-fresh")
        self.fx.merge_and_mark(wt)
        (wt / "build" / "CMakeCache.txt").write_text("touched now")
        r = run_script(self.fx, "--verbose")
        self.assertIn("modified within 2h", r.stdout)
        self.assertTrue((wt / "build").is_dir())

    def test_deep_recent_output_is_kept(self) -> None:
        wt = self.fx.add_worktree("wt-deep-fresh")
        self.fx.merge_and_mark(wt)
        deep = wt / "build" / "CMakeFiles" / "target.dir" / "src"
        deep.mkdir(parents=True)
        (deep / "fresh.o").write_text("fresh")
        old = time.time() - 86_400
        for directory in (deep, deep.parent, deep.parent.parent, wt / "build"):
            os.utime(directory, (old, old))
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertIn("modified within 2h", r.stdout)
        self.assertTrue((wt / "build").is_dir())

    def test_idle_window_is_configurable(self) -> None:
        wt = self.fx.add_worktree("wt-window")
        self.fx.merge_and_mark(wt)
        # The build is a day old, so a 48h window must keep it and the default
        # 2h window must not.
        wide = run_script(
            self.fx, "--verbose",
            env_extra={"PULP_WORKTREE_BUILD_IDLE_HOURS": "48"})
        self.assertIn("modified within 48h", wide.stdout)
        narrow = run_script(self.fx)
        self.assertIn(str(wt / "build"), narrow.stdout)

    def test_a_live_process_in_the_worktree_keeps_it(self) -> None:
        wt = self.fx.add_worktree("wt-busy")
        self.fx.merge_and_mark(wt)
        # Announce-then-sleep, not sleep-and-hope: the script only sees this
        # process once the interpreter is actually up, and a fixed grace period
        # is a guess about how long that takes on the slowest host that will
        # ever run this.
        proc = subprocess.Popen(
            ["python3", "-c",
             "import sys, time; sys.stdout.write('ready\\n'); sys.stdout.flush();"
             " time.sleep(30)"],
            cwd=str(wt), stdout=subprocess.PIPE, text=True)
        try:
            self.assertEqual(proc.stdout.readline().strip(), "ready",
                             "fixture process never started")
            r = run_script(self.fx, "--verbose")
            self.assertIn("a live process is working in it", r.stdout)
            self.assertTrue((wt / "build").is_dir())
        finally:
            proc.terminate()
            proc.wait()

    def test_detached_and_unmerged_is_kept(self) -> None:
        wt = self.fx.add_worktree("wt-detached", detach=True, build=False)
        (wt / "extra.txt").write_text("x")
        git(wt, "add", "extra.txt")
        git(wt, "commit", "-m", "detached work")
        self.fx.make_build(wt)
        r = run_script(self.fx, "--verbose")
        self.assertIn("unique or unproven history", r.stdout)
        self.assertTrue((wt / "build").is_dir())

    def test_a_detached_worktree_is_enumerated_and_judged(self) -> None:
        # A detached worktree has no branch, so its candidate row carries an
        # empty middle field. A tab-collapsing read silently shifted every
        # later field left and dropped the artifact name, which made every
        # detached worktree's build directory invisible to the whole gate
        # chain -- a no-op that reported itself as a clean sweep. The row must
        # parse, reach the gates, and be judged on evidence.
        wt = self.fx.add_worktree("wt-detached-merged", detach=True)
        head = git(wt, "rev-parse", "HEAD").strip()
        self.fx.advance_main("after-detached.txt")
        self.assertEqual(
            0, subprocess.run(
                ["git", "-C", str(self.fx.main), "merge-base",
                 "--is-ancestor", head, "refs/remotes/origin/main"],
            ).returncode, "fixture precondition: the detached head must have landed")
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertIn("git-ancestry-proven", r.stdout)
        self.assertFalse((wt / "build").is_dir())
        self.assertTrue((wt / "src" / "keep.txt").exists())

    def test_the_main_checkout_is_never_reaped(self) -> None:
        # The branch is gone from origin, the build is stale, nothing is running
        # in it — every other condition says reap. It must still be kept: that
        # build is a human's interactive rebuild cost.
        git(self.fx.main, "checkout", "-b", "local-only-branch")
        self.fx.make_build(self.fx.main)
        r = run_script(self.fx, "--verbose", "--yes")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("primary checkout", r.stdout)
        self.assertTrue(
            (self.fx.main / "build").is_dir(),
            "the main checkout's build directory was deleted",
        )


class DeletionTests(FixtureTestCase):
    """`--yes` removes build directories and nothing else."""

    def assert_watcher_acted(self, barrier: pathlib.Path,
                             r: subprocess.CompletedProcess) -> None:
        """The in-window event happened, and happened inside the window.

        Without this a watcher that never ran would leave the restore
        assertions below reading a gate's keep as the veto under test.
        """
        self.assertTrue(
            barrier.with_name(barrier.name + ".ready").exists(),
            "the reaper never reached the quarantine barrier; with --verbose its\n"
            "keep reason is in the output:\n" + r.stdout + r.stderr)
        self.assertTrue(
            barrier.with_name(barrier.name + ".done").exists(),
            "the watcher never signalled that it acted:\n" + r.stdout + r.stderr)
        self.assertNotIn("barrier timed out", r.stderr)

    def test_quarantine_barrier_holds_the_reaper_until_signalled(self) -> None:
        wt = self.fx.add_worktree("wt-barrier-holds")
        self.fx.merge_and_mark(wt)
        barrier = self.root / "quarantine-barrier"
        # The watcher waits well past the reaper's own re-check time before it
        # signals, then records whether the quarantine was still intact. It is
        # only intact if the reaper really waited at the barrier.
        watcher = start_quarantine_watcher(wt, (
            "  time.sleep(3)\n"
            "  pathlib.Path(barrier+'.seen').write_text(\n"
            "      str(os.path.isfile(p[0]+'/CMakeCache.txt')))\n"
        ), barrier)
        try:
            r = run_script(self.fx, "--yes", "--verbose",
                           env_extra=barrier_env(barrier))
            watcher.wait(timeout=120)
            self.assert_watcher_acted(barrier, r)
            self.assertEqual(
                pathlib.Path(str(barrier) + ".seen").read_text(), "True",
                "the reaper deleted the quarantine without waiting at the barrier")
            ready = pathlib.Path(str(barrier) + ".ready").read_text().strip()
            self.assertRegex(pathlib.Path(ready).name, r"^\.pulp-reap-build-\d+$")
            self.assertEqual(pathlib.Path(ready).parent, wt.resolve())
            # With nothing vetoing inside the window, the reap still completes.
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("removed 1 build dir(s)", r.stdout)
            self.assertFalse((wt / "build").exists())
            self.assertEqual(list(wt.glob(".pulp-reap-build-*")), [])
        finally:
            if watcher.poll() is None:
                watcher.terminate()
                watcher.wait()

    def test_quarantine_barrier_timeout_proceeds_and_says_so(self) -> None:
        wt = self.fx.add_worktree("wt-barrier-timeout")
        self.fx.merge_and_mark(wt)
        barrier = self.root / "quarantine-barrier"
        started = time.monotonic()
        r = run_script(self.fx, "--yes", "--verbose",
                       env_extra=barrier_env(barrier, timeout=1))
        elapsed = time.monotonic() - started
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue(pathlib.Path(str(barrier) + ".ready").exists())
        self.assertIn("quarantine test barrier timed out after 1s; proceeding",
                      r.stderr)
        # Proceeding means the ordinary gates decide; nothing vetoed here.
        self.assertIn("removed 1 build dir(s)", r.stdout)
        self.assertFalse((wt / "build").exists())
        self.assertLess(elapsed, 60, "the timeout did not bound the wait")

    def test_without_the_barrier_variable_nothing_waits_or_is_written(self) -> None:
        wt = self.fx.add_worktree("wt-barrier-unset")
        self.fx.merge_and_mark(wt)
        # A path the reaper would write beside if it consulted anything but the
        # variable. run_script strips the variables from the ambient
        # environment, so this run is the production configuration.
        barrier = self.root / "quarantine-barrier"
        r = run_script(self.fx, "--yes", "--verbose")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("removed 1 build dir(s)", r.stdout)
        self.assertNotIn("quarantine test barrier", r.stdout + r.stderr)
        self.assertEqual(list(self.root.glob(barrier.name + "*")), [])
        self.assertEqual(list(wt.glob(".pulp-reap-build-*")), [])
        # The helper itself is inert without the variable: sourced in lib-only
        # mode it returns at once, prints nothing and creates nothing.
        probe = lib_eval(self.fx, (
            "unset PULP_REAP_TEST_QUARANTINE_BARRIER\n"
            "PULP_REAP_TEST_QUARANTINE_BARRIER_TIMEOUT=0\n"
            f"cd '{self.root}'\n"
            "start=$SECONDS; quarantine_test_barrier q; rc=$?\n"
            "echo rc=$rc elapsed=$((SECONDS - start))\n"
        ))
        self.assertEqual(probe.stdout.strip(), "rc=0 elapsed=0", probe.stderr)
        self.assertEqual(probe.stderr, "")
        self.assertEqual(list(self.root.glob("*.ready*")), [])

    def test_a_hand_made_file_keeps_the_build_and_is_named(self) -> None:
        wt = self.fx.add_worktree("wt-notes")
        self.fx.merge_and_mark(wt)
        note = wt / "build" / "design.md"
        note.write_text("the only copy\n", encoding="utf-8")
        old = time.time() - 86_400  # clock-ok: the script compares file ages with now
        for path in (note, wt / "build"):
            os.utime(path, (old, old))
        for args in ((), ("--yes",)):
            r = run_script(self.fx, *args)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("holds a hand-made file: design.md", r.stdout)
            self.assertEqual(note.read_text(encoding="utf-8"), "the only copy\n")

    def test_a_build_that_cannot_be_searched_is_kept(self) -> None:
        wt = self.fx.add_worktree("wt-no-search")
        self.fx.merge_and_mark(wt)
        self.fx.script.with_name("build_hand_made.py").unlink()
        r = run_script(self.fx, "--yes")
        self.assertIn("could not be searched for hand-made files", r.stdout)
        self.assertTrue((wt / "build" / "CMakeCache.txt").exists())

    def test_the_last_check_before_removal_sees_a_hand_made_file(self) -> None:
        # The first search passed; the file arrived with an old date after it.
        wt = self.fx.add_worktree("wt-late-note")
        self.fx.merge_and_mark(wt)
        search = self.fx.script.with_name("build_hand_made.py")
        search.write_text(
            "import os, sys\n"
            f"mark = {str(self.fx.tmp / 'searched')!r}\n"
            "if os.path.exists(mark):\n"
            "    print('late.md'); sys.exit(1)\n"
            "open(mark, 'w').close()\n", encoding="utf-8")
        r = run_script(self.fx, "--yes", "--verbose")
        self.assertIn("final safety gate 21 refused deletion", r.stdout)
        self.assertTrue((wt / "build" / "CMakeCache.txt").exists())

    def test_dry_run_deletes_nothing(self) -> None:
        wt = self.fx.add_worktree("wt-dry")
        self.fx.merge_and_mark(wt)
        r = run_script(self.fx)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("would remove", r.stdout)
        self.assertIn("re-run with --yes", r.stdout)
        self.assertTrue((wt / "build").is_dir(), "dry run deleted a build dir")

    def test_apply_removes_the_build_and_preserves_everything_else(self) -> None:
        wt = self.fx.add_worktree("wt-apply")
        self.fx.merge_and_mark(wt)
        r = run_script(self.fx, "--yes", "--verbose")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("removed", r.stdout)
        self.assertFalse((wt / "build").exists(), "build/ survived --yes")
        # The worktree, its source, its uncommitted work and its git link stay.
        self.assertTrue(wt.is_dir())
        self.assertTrue((wt / "src" / "keep.txt").exists())
        self.assertEqual((wt / "uncommitted.txt").read_text(), "never committed")
        self.assertTrue((wt / ".git").exists())
        self.assertTrue((wt / "wt-apply.txt").exists())

    def test_shared_build_lock_prevents_removal(self) -> None:
        wt = self.fx.add_worktree("wt-build-locked")
        self.fx.merge_and_mark(wt)
        ready = self.root / "build-lock-held"
        release = self.root / "build-lock-release"
        build_alias = self.root / "locked-build"
        build_alias.symlink_to(wt / "build", target_is_directory=True)
        lock_root = self.fx.tmp / "build-dir-locks"
        # The holder keeps the lock until the test releases it, not for a fixed
        # time: at background QoS the reaper takes over 30 s to reach this
        # worktree, and a timed hold had already expired by then.
        holder = subprocess.Popen(
            ["python3", str(self.fx.main / "tools" / "ci" / "build_dir_lock.py"),
             "--build-dir", str(build_alias), "--", "python3", "-c",
             "import pathlib,time,sys\n"
             "pathlib.Path(sys.argv[1]).write_text('held')\n"
             "end = time.monotonic() + 600\n"
             "while not pathlib.Path(sys.argv[2]).exists() and time.monotonic() < end:\n"
             "    time.sleep(0.05)\n",
             str(ready), str(release)],
            env={**os.environ, "PULP_BUILD_DIR_LOCK_ROOT": str(lock_root)},
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            deadline = time.time() + 10
            while time.time() < deadline and not ready.exists():
                time.sleep(0.01)
            self.assertTrue(ready.exists(), "fixture never acquired the build lock")
            r = run_script(self.fx, "--yes", "--verbose")
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn(
                "FAILED to remove", r.stdout,
                "the reaper never reported a restore. With --verbose its keep\n"
                "reason is in the output above: if it says the dir was kept,\n"
                "the quarantine window never opened and this test's writer\n"
                "never ran -- that is a gate upstream of the restore logic,\n"
                "not the restore logic failing.\n\nscript output:\n" + r.stdout + r.stderr)
            self.assertIn("kept 1 of 1", r.stdout)
            self.assertTrue((wt / "build").is_dir())
        finally:
            release.write_text("done", encoding="utf-8")
            try:
                holder.wait(timeout=30)
            except subprocess.TimeoutExpired:
                holder.terminate()
                holder.wait()

    def test_process_entering_after_quarantine_forces_restore(self) -> None:
        wt = self.fx.add_worktree("wt-post-rename-busy")
        self.fx.merge_and_mark(wt)
        barrier = self.root / "quarantine-barrier"
        watcher = start_quarantine_watcher(wt, (
            "  f=open(p[0]+'/CMakeCache.txt','rb')\n"
        ), barrier, hold=30)
        try:
            r = run_script(self.fx, "--yes", "--verbose",
                           env_extra=barrier_env(barrier))
            self.assert_watcher_acted(barrier, r)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn(
                "FAILED to remove", r.stdout,
                "the reaper never reported a restore. With --verbose its keep\n"
                "reason is in the output above: if it says the dir was kept,\n"
                "the quarantine window never opened and this test's writer\n"
                "never ran -- that is a gate upstream of the restore logic,\n"
                "not the restore logic failing.\n\nscript output:\n" + r.stdout + r.stderr)
            self.assertTrue((wt / "build" / "CMakeCache.txt").exists())
        finally:
            watcher.terminate()
            watcher.wait()

    def test_short_lived_writer_after_quarantine_forces_restore(self) -> None:
        wt = self.fx.add_worktree("wt-post-rename-write")
        self.fx.merge_and_mark(wt)
        barrier = self.root / "quarantine-barrier"
        watcher = start_quarantine_watcher(wt, (
            "  pathlib.Path(p[0], 'late-object.o').write_text('new')\n"
        ), barrier)
        try:
            r = run_script(self.fx, "--yes", "--verbose",
                           env_extra=barrier_env(barrier))
            # The watcher exits the moment it signals, which is before the
            # reaper resumes, so this cannot wait on the reaper.
            watcher.wait(timeout=120)
            self.assert_watcher_acted(barrier, r)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn(
                "FAILED to remove", r.stdout,
                "the reaper never reported a restore. With --verbose its keep\n"
                "reason is in the output above: if it says the dir was kept,\n"
                "the quarantine window never opened and this test's writer\n"
                "never ran -- that is a gate upstream of the restore logic,\n"
                "not the restore logic failing.\n\nscript output:\n" + r.stdout + r.stderr)
            self.assertEqual((wt / "build" / "late-object.o").read_text(), "new")
        finally:
            if watcher.poll() is None:
                watcher.terminate()
                watcher.wait()

    def test_quarantine_entry_replacement_is_never_deleted(self) -> None:
        wt = self.fx.add_worktree("wt-quarantine-replaced")
        self.fx.merge_and_mark(wt)
        precious = wt / "precious-source"
        precious.mkdir()
        (precious / "unique.txt").write_text("keep")
        old = time.time() - 86_400
        os.utime(precious / "unique.txt", (old, old))
        os.utime(precious, (old, old))
        barrier = self.root / "quarantine-barrier"
        watcher = start_quarantine_watcher(wt, (
            "  q=pathlib.Path(p[0])\n"
            "  q.rename(root/'saved-original-build')\n"
            "  (root/'precious-source').rename(q)\n"
        ), barrier)
        try:
            r = run_script(self.fx, "--yes", "--verbose",
                           env_extra=barrier_env(barrier))
            watcher.wait(timeout=120)
            self.assert_watcher_acted(barrier, r)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn(
                "FAILED to remove", r.stdout,
                "the reaper never reported a restore. With --verbose its keep\n"
                "reason is in the output above: if it says the dir was kept,\n"
                "the quarantine window never opened and this test's writer\n"
                "never ran -- that is a gate upstream of the restore logic,\n"
                "not the restore logic failing.\n\nscript output:\n" + r.stdout + r.stderr)
            quarantines = list(wt.glob(".pulp-reap-build-*"))
            self.assertEqual(len(quarantines), 1)
            self.assertEqual((quarantines[0] / "unique.txt").read_text(), "keep")
            self.assertTrue((wt / "saved-original-build" / "CMakeCache.txt").exists())
        finally:
            if watcher.poll() is None:
                watcher.terminate()
                watcher.wait()

    def test_lineage_change_after_quarantine_forces_restore(self) -> None:
        wt = self.fx.add_worktree("wt-lineage-changed-late")
        self.fx.merge_and_mark(wt)
        branch = git(wt, "branch", "--show-current").strip()
        barrier = self.root / "quarantine-barrier"
        watcher = start_quarantine_watcher(wt, (
            "  subprocess.run(['git','-C',os.environ['MAIN_ROOT'],'config','--local',"
            "os.environ['KEY'],'active'],check=True)\n"
        ), barrier, env_extra={"MAIN_ROOT": str(self.fx.main),
                               "KEY": f"branch.{branch}.pulpWorktreeStatus"})
        try:
            r = run_script(self.fx, "--yes", "--verbose",
                           env_extra=barrier_env(barrier))
            watcher.wait(timeout=120)
            self.assert_watcher_acted(barrier, r)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn(
                "FAILED to remove", r.stdout,
                "the reaper never reported a restore. With --verbose its keep\n"
                "reason is in the output above: if it says the dir was kept,\n"
                "the quarantine window never opened and this test's writer\n"
                "never ran -- that is a gate upstream of the restore logic,\n"
                "not the restore logic failing.\n\nscript output:\n" + r.stdout + r.stderr)
            self.assertTrue((wt / "build" / "CMakeCache.txt").exists())
        finally:
            if watcher.poll() is None:
                watcher.terminate()
                watcher.wait()

    def test_lookalike_directories_are_never_touched(self) -> None:
        wt = self.fx.add_worktree("wt-lookalike")
        self.fx.merge_and_mark(wt)
        for name in ("build2", "buildx", "build-cov", "prebuild"):
            d = wt / name
            d.mkdir()
            (d / "f").write_text(name)
        # A `build/` that belongs to no registered worktree.
        stray = self.root / "not-a-worktree"
        (stray / "build").mkdir(parents=True)
        (stray / "build" / "f").write_text("stray")

        r = run_script(self.fx, "--yes", "--verbose")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertFalse((wt / "build").exists())
        for name in ("build2", "buildx", "build-cov", "prebuild"):
            self.assertTrue((wt / name / "f").exists(), f"{name} was removed")
        self.assertTrue((stray / "build" / "f").exists(),
                        "a build dir outside every worktree was removed")

    def test_a_worktree_with_no_build_is_left_alone(self) -> None:
        wt = self.fx.add_worktree("wt-nobuild", build=False)
        r = run_script(self.fx, "--yes", "--verbose")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertTrue(wt.is_dir())


class ScopeAndReportingTests(FixtureTestCase):
    """The run states its own scope; a filtered total is not a host total."""

    def test_root_filter_limits_the_sweep_and_says_so(self) -> None:
        inside = self.fx.add_worktree("wt-inside")
        self.fx.merge_and_mark(inside)
        outside_root = self.root / "elsewhere"
        outside_root.mkdir()
        outside = outside_root / "wt-outside"
        git(self.fx.main, "worktree", "add", "-b", "wt-outside", str(outside))
        (outside / "f.txt").write_text("f")
        git(outside, "add", "f.txt")
        git(outside, "commit", "-m", "f")
        self.fx.make_build(outside)
        self.fx.merge_and_mark(outside)

        r = run_script(self.fx, env_extra={"PULP_WORKTREES_ROOT": str(self.fx.wts)})
        self.assertIn("LIMITED to worktrees under", r.stdout)
        self.assertIn(str(self.fx.wts), r.stdout)
        self.assertIn(str(inside / "build"), r.stdout)
        self.assertNotIn(str(outside / "build"), r.stdout)

    def test_unfiltered_run_does_not_claim_to_be_limited(self) -> None:
        self.fx.add_worktree("wt-any")
        r = run_script(self.fx)
        self.assertNotIn("LIMITED", r.stdout)
        self.assertIn("registered worktree(s)", r.stdout)

    def test_header_states_the_idle_window_and_default_branch(self) -> None:
        wt = self.fx.add_worktree("wt-hdr")
        self.fx.merge_and_mark(wt)
        r = run_script(self.fx, env_extra={"PULP_WORKTREE_BUILD_IDLE_HOURS": "7"})
        self.assertIn("idle window 7h", r.stdout)
        self.assertIn("default branch main", r.stdout)


class FailureModeTests(FixtureTestCase):
    """Unknown state fails closed; bad input fails loudly."""

    def test_unreachable_origin_removes_nothing(self) -> None:
        # Current merged ancestry is unknowable. It must refuse instead.
        wt = self.fx.add_worktree("wt-offline")
        git(self.fx.main, "remote", "set-url", "origin",
            str(self.root / "no-such-repo.git"))
        r = run_script(self.fx, "--yes", "--verbose")
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertIn("could not refresh origin/main", r.stderr)
        self.assertIn("Nothing removed", r.stderr)
        self.assertTrue((wt / "build").is_dir())

    def test_origin_with_no_branches_removes_nothing(self) -> None:
        # An origin without main cannot supply current ancestry authority.
        wt = self.fx.add_worktree("wt-emptyremote")
        empty = self.root / "empty-origin.git"
        subprocess.run(["git", "init", "--bare", "-b", "main", str(empty)],
                       check=True, capture_output=True)
        git(self.fx.main, "remote", "set-url", "origin", str(empty))
        r = run_script(self.fx, "--yes", "--verbose")
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertIn("could not refresh origin/main", r.stderr)
        self.assertTrue((wt / "build").is_dir())

    def test_unreadable_process_list_removes_nothing(self) -> None:
        # Without a process list the "nothing is running in it" condition
        # cannot be evaluated, and an unreadable gate passes everything —
        # exactly when a build might be in flight. It must refuse instead.
        wt = self.fx.add_worktree("wt-nops")
        shim = self.root / "shim"
        shim.mkdir()
        # Partial stdout from a failed ps must not count as a full snapshot.
        (shim / "ps").write_text("#!/bin/sh\necho '999 partial-process'\nexit 1\n")
        (shim / "ps").chmod(0o755)
        r = run_script(
            self.fx, "--yes",
            env_extra={"PATH": f"{shim}:{os.environ['PATH']}"})
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertIn("could not read process argv/cwd/open-file state", r.stderr)
        self.assertTrue((wt / "build").is_dir())

    def test_failed_find_without_stderr_is_not_treated_as_idle(self) -> None:
        wt = self.fx.add_worktree("wt-find-fails")
        self.fx.merge_and_mark(wt)
        shim = self.root / "find-shim"
        shim.mkdir()
        (shim / "find").write_text("#!/bin/sh\nexit 42\n")
        (shim / "find").chmod(0o755)
        r = run_script(
            self.fx, "--verbose", "--yes",
            env_extra={"PATH": f"{shim}:{os.environ['PATH']}"})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("build freshness is unreadable", r.stdout)
        self.assertTrue((wt / "build").is_dir())

    def test_unreadable_same_device_path_refuses_rather_than_unfiltered(self) -> None:
        # Falling back to "no filter" is exactly the cross-volume overshoot the
        # filter exists to prevent, so an unreadable device is a stop.
        wt = self.fx.add_worktree("wt-dev-unreadable")
        self.fx.merge_and_mark(wt)
        r = run_script(self.fx, "--verbose", "--yes", env_extra={
            "PULP_REAP_SAME_DEVICE_AS": str(self.root / "no-such-path")})
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("cannot read the filesystem", r.stderr)
        self.assertTrue((wt / "build").is_dir())

    def test_candidates_on_another_filesystem_are_skipped(self) -> None:
        # The branch that matters: deleting a build on a volume the caller is
        # not trying to relieve frees nothing it can measure, so it must not
        # happen at all. `/dev` is its own filesystem on both macOS (devfs) and
        # Linux (devtmpfs), which gives a real second device without mounting
        # one. The precondition is asserted rather than assumed -- if the two
        # ever landed on the same device this test would pass vacuously.
        wt = self.fx.add_worktree("wt-dev-other")
        self.fx.merge_and_mark(wt)
        if os.stat("/dev").st_dev == os.stat(wt).st_dev:
            self.skipTest("/dev is not a distinct filesystem on this host")
        r = run_script(self.fx, "--verbose", "--yes",
                       env_extra={"PULP_REAP_SAME_DEVICE_AS": "/dev"})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("different filesystem", r.stdout)
        self.assertIn("removed 0 build dir", r.stdout)
        self.assertTrue((wt / "build").is_dir())

    def test_same_device_filter_still_reaps_on_that_device(self) -> None:
        # The control for the refusal above: pointed at the volume the
        # candidates are actually on, the filter must not block anything.
        wt = self.fx.add_worktree("wt-dev-same")
        self.fx.merge_and_mark(wt)
        r = run_script(self.fx, "--verbose", "--yes", env_extra={
            "PULP_REAP_SAME_DEVICE_AS": str(wt)})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("removed 1 build dir", r.stdout)
        self.assertNotIn("different filesystem", r.stdout)
        self.assertFalse((wt / "build").is_dir())

    def test_unknown_argument_exits_2(self) -> None:
        r = run_script(self.fx, "--delete-everything")
        self.assertEqual(r.returncode, 2)
        self.assertIn("unknown argument", r.stderr)

    def test_invalid_idle_window_exits_2(self) -> None:
        r = run_script(self.fx, env_extra={"PULP_WORKTREE_BUILD_IDLE_HOURS": "two"})
        self.assertEqual(r.returncode, 2)
        self.assertIn("invalid PULP_WORKTREE_BUILD_IDLE_HOURS", r.stderr)

    def test_help_exits_0(self) -> None:
        r = run_script(self.fx, "--help")
        self.assertEqual(r.returncode, 0)
        self.assertIn("clean_worktree_builds", r.stdout)

    def test_script_is_executable(self) -> None:
        self.assertTrue(SCRIPT.exists(), f"missing {SCRIPT}")
        self.assertTrue(os.access(SCRIPT, os.X_OK), "script is not executable")


if __name__ == "__main__":
    parallel_unittest.main(__file__)
