#!/usr/bin/env python3
"""Unit tests for version_at_land.py.

The bot must reproduce what a hand-bump wrote, so it derives the level from the
SAME path + conventional-commit heuristic (`assess_surfaces`) the version-bump
gate and the `--mode=apply` writer use — NOT from positive `Version-Bump:`
intent trailers, which the hand-bump model uses only as `skip`/override escapes.

The source-driven cases build a real one-PR git range against the production
`versioning.json` surfaces and assert the assignment for each signal class:
feat -> minor, fix -> patch, public-API path -> minor, `skip` -> no bump,
positive override trailer -> that exact level. Against the previous
positive-trailer-only implementation every source-driven case here yields NO
assignment (the release-stranding defect), so they are RED before the fix.

Driven through a real git repo (not injected dicts), the fixture tests also
cover the single-writer transaction's release-critical invariant: two
concurrent post-merge drains must not lose or duplicate a version (the
`--ff-only` + recompute-per-attempt + `Version-Bump-Applied` marker path).
"""

from __future__ import annotations

import contextlib
from dataclasses import replace
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import time
import tempfile
import unittest
import unittest.mock
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from fixtures.release_spacing_fixture import ReleaseEvidenceFixture
import parallel_unittest  # noqa: E402
import version_at_land as val  # noqa: E402
from version_bump_surfaces import load_config  # noqa: E402
from gate_common import git_diff_names  # noqa: E402
from version_bump_heuristics import filter_generated  # noqa: E402

CONFIG = load_config(HERE / "versioning.json")


def _git(repo: Path, *args: str, env=None) -> str:
    return subprocess.run(["git", "-C", str(repo), *args], check=True,
                          capture_output=True, text=True, env=env).stdout.strip()


class RangeRepo:
    """A throwaway git repo seeded with the two versioned surfaces, plus helpers
    to add commits and produce a (base, head) range like a single rebased PR."""

    def __init__(self, tmp: Path):
        self.repo = tmp
        env = os.environ.copy()
        env.update(GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@e",
                   GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@e")
        self.env = env
        _git(tmp, "init", "-q", "-b", "main", env=env)
        self.write("CMakeLists.txt",
                   "cmake_minimum_required(VERSION 3.20)\n"
                   "project(Pulp VERSION 1.2.3 LANGUAGES CXX)\n")
        self.write(".claude-plugin/plugin.json", '{\n  "version": "0.5.0"\n}\n')
        self.write(".claude-plugin/marketplace.json",
                   '{\n  "version": "0.5.0",\n'
                   '  "plugins": [\n    { "version": "0.5.0" }\n  ]\n}\n')
        self.commit("seed base state")
        self.base = self.head()

    def write(self, rel: str, content: str) -> None:
        p = self.repo / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)

    def commit(self, subject: str, body: str = "") -> str:
        _git(self.repo, "add", "-A", env=self.env)
        msg = subject if not body else f"{subject}\n\n{body}"
        _git(self.repo, "commit", "-q", "-m", msg, env=self.env)
        return self.head()

    def head(self) -> str:
        return _git(self.repo, "rev-parse", "HEAD", env=self.env)

    def plan(self):
        head = self.head()
        changed = filter_generated(git_diff_names(self.base, head),
                                   CONFIG.generated_globs)
        return val.plan_assignments(CONFIG, changed, self.base, head, self.repo)

    def assigned(self):
        return {a.surface: a.assigned for a in self.plan()}


class VersionAtLandTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        # Resolve symlinks (macOS /var -> /private/var) so git range refs and
        # `git -C` agree with cwd-relative helpers.
        self.repo = Path(self._tmp.name).resolve()
        self._cwd = os.getcwd()
        self.r = RangeRepo(self.repo)
        os.chdir(self.repo)  # assess_surfaces' git helpers run in cwd

    def tearDown(self):
        os.chdir(self._cwd)
        self._tmp.cleanup()

    # ── source-driven signal classes (RED before the fix) ─────────────────
    def test_feat_touching_src_is_minor(self):
        self.r.write("core/audio/src/mixer.cpp", "int mix() { return 1; }\n")
        self.r.commit("feat(audio): add a mixer")
        self.assertEqual(self.r.assigned(), {"sdk": "1.3.0"})

    def test_fix_touching_src_is_patch(self):
        self.r.write("core/audio/src/mixer.cpp", "int mix() { return 2; }\n")
        self.r.commit("fix(audio): correct the mixer")
        self.assertEqual(self.r.assigned(), {"sdk": "1.2.4"})

    def test_public_api_header_is_minor(self):
        self.r.write("core/audio/include/pulp/audio/mixer.hpp",
                     "#pragma once\nint mix();\n")
        self.r.commit("chore(audio): expose mixer header")  # no feat/fix subject
        self.assertEqual(self.r.assigned(), {"sdk": "1.3.0"})

    def test_plugin_command_public_api_is_minor(self):
        self.r.write(".claude/commands/newcmd.md",
                     "Run the new command and report status.\n")
        self.r.commit("docs(plugin): add a command")
        self.assertEqual(self.r.assigned(), {"plugin": "0.6.0"})

    def test_plugin_skill_internal_is_patch(self):
        self.r.write(".agents/skills/demo/SKILL.md", "# demo skill\nbody\n")
        self.r.commit("docs(skill): tweak demo skill")
        self.assertEqual(self.r.assigned(), {"plugin": "0.5.1"})

    # ── trailer overrides (skip suppresses, explicit level is authoritative) ─
    def test_skip_trailer_suppresses_bump(self):
        self.r.write("core/audio/src/mixer.cpp", "int mix() { return 3; }\n")
        self.r.commit("feat(audio): mixer with skip",
                      'Version-Bump: sdk=skip reason="generated artifact identical"')
        self.assertEqual(self.r.assigned(), {})

    def test_positive_override_wins(self):
        # Heuristic would be patch (internal src) but the author declared major.
        self.r.write("core/audio/src/mixer.cpp", "int mix() { return 4; }\n")
        self.r.commit("fix(audio): mixer",
                      'Version-Bump: sdk=major reason="breaks ABI"')
        self.assertEqual(self.r.assigned(), {"sdk": "2.0.0"})

    def test_override_can_lower_below_heuristic(self):
        # Public-API header heuristic is minor; author judges it patch.
        self.r.write("core/audio/include/pulp/audio/mixer.hpp",
                     "#pragma once\nint mix(int);\n")
        self.r.commit("feat(audio): mixer header",
                      'Version-Bump: sdk=patch reason="additive, still patch"')
        self.assertEqual(self.r.assigned(), {"sdk": "1.2.4"})

    # ── no-op / independence ──────────────────────────────────────────────
    def test_non_trigger_change_is_noop(self):
        self.r.write("docs/guide.md", "just docs\n")
        self.r.commit("docs: unrelated")
        self.assertEqual(self.r.assigned(), {})

    def test_both_surfaces_independent(self):
        self.r.write("core/audio/src/mixer.cpp", "int mix() { return 5; }\n")
        self.r.write(".claude/commands/newcmd.md", "Run the command.\n")
        self.r.commit("feat: sdk + plugin",
                      body="feat(audio): mixer\n\nfeat(plugin): command")
        self.assertEqual(self.r.assigned(), {"sdk": "1.3.0", "plugin": "0.6.0"})

    def test_bumps_from_base_not_head(self):
        # A hand-bump already sitting in the range must NOT be re-bumped off the
        # HEAD value: the floor is read at base (1.2.3), never the mid-range 9.9.9.
        self.r.write("core/audio/src/mixer.cpp", "int mix() { return 6; }\n")
        self.r.commit("feat(audio): mixer")
        self.r.write("CMakeLists.txt",
                     "cmake_minimum_required(VERSION 3.20)\n"
                     "project(Pulp VERSION 9.9.9 LANGUAGES CXX)\n")
        self.r.commit("chore: bump versions")
        self.assertEqual(self.r.assigned()["sdk"], "1.3.0")

    def _integrate_marker_pr(self) -> str:
        _git(self.repo, "switch", "-q", "-c", "release-bump", env=self.r.env)
        self.r.write(".claude-plugin/plugin.json", '{\n  "version": "0.5.1"\n}\n')
        self.r.write(".claude-plugin/marketplace.json",
                     '{\n  "version": "0.5.1",\n'
                     '  "plugins": [\n    { "version": "0.5.1" }\n  ]\n}\n')
        marker = self.r.commit(
            "chore: bump versions", "Version-Bump-Applied: prior",
        )
        _git(self.repo, "switch", "-q", "main", env=self.r.env)
        _git(self.repo, "merge", "-q", "--no-ff", "release-bump",
             "-m", "Merge release bump", env=self.r.env)
        return marker

    def test_pr_route_marker_and_skip_only_remain_noop(self):
        marker = self._integrate_marker_pr()
        _git(self.repo, "switch", "-q", "-c", "sdk-skip", env=self.r.env)
        self.r.write("core/audio/src/mixer.cpp", "int mix() { return 7; }\n")
        self.r.commit(
            "fix(audio): internal generated refresh",
            'Version-Bump: sdk=skip reason="generated artifact identical"',
        )
        _git(self.repo, "switch", "-q", "main", env=self.r.env)
        _git(self.repo, "merge", "-q", "--no-ff", "sdk-skip",
             "-m", "Merge sdk-skip", env=self.r.env)

        self.assertEqual(
            val.plan_for_range(self.repo, CONFIG, marker, self.r.head()), [],
        )

    def test_skip_in_one_pr_cannot_suppress_later_sdk_pr(self):
        marker = self._integrate_marker_pr()

        _git(self.repo, "switch", "-q", "-c", "sdk-skip", env=self.r.env)
        self.r.write("core/audio/src/generated.cpp", "int generated() { return 1; }\n")
        self.r.commit(
            "fix(audio): generated refresh",
            'Version-Bump: sdk=skip reason="generated artifact identical"',
        )
        _git(self.repo, "switch", "-q", "main", env=self.r.env)
        _git(self.repo, "merge", "-q", "--no-ff", "sdk-skip",
             "-m", "Merge sdk-skip", env=self.r.env)

        _git(self.repo, "switch", "-q", "-c", "sdk-real", env=self.r.env)
        self.r.write("core/audio/include/pulp/audio/new_api.hpp",
                     "#pragma once\nint new_api();\n")
        self.r.commit("feat(audio): add public API")
        _git(self.repo, "switch", "-q", "main", env=self.r.env)
        _git(self.repo, "merge", "-q", "--no-ff", "sdk-real",
             "-m", "Merge sdk-real", env=self.r.env)

        plan = val.plan_for_range(
            self.repo, CONFIG, marker, self.r.head(),
        )
        self.assertEqual(
            {(a.surface, a.current, a.assigned) for a in plan},
            {("sdk", "1.2.3", "1.3.0")},
        )


    def test_stale_bump_landing_leaves_later_merges_to_the_next_drain(self):
        """A bump PR cut before a later merge must not swallow that merge.

        The bump is cut at H; a feat merges; then the bump PR merges. The next
        drain starts from the bump's marker. Starting after the bump's
        integration merge would skip the feat, which sits before it on the
        first-parent chain, and the SDK would never be released. The window
        starts after the cut point instead and skips only the bump merge."""
        g = lambda *a: _git(self.repo, *a, env=self.r.env)  # noqa: E731
        g("switch", "-q", "-c", "release-bump")
        self.r.write(".claude-plugin/plugin.json", '{\n  "version": "0.5.1"\n}\n')
        marker = self.r.commit("chore: bump versions", "Version-Bump-Applied: H")
        g("switch", "-q", "main")
        g("switch", "-q", "-c", "feat")
        self.r.write("core/audio/src/mixer.cpp", "int mix() { return 8; }\n")
        self.r.commit("feat(audio): mixer")
        g("switch", "-q", "main")
        g("merge", "-q", "--no-ff", "feat", "-m", "Merge feat")
        g("merge", "-q", "--no-ff", "release-bump", "-m", "Merge release bump")

        head = self.r.head()
        base = val.drain_base(self.repo, head)
        self.assertEqual(base, marker)
        plan = val.plan_for_range(self.repo, CONFIG, base, head)
        self.assertEqual(
            {(a.surface, a.current, a.assigned) for a in plan},
            {("sdk", "1.2.3", "1.3.0")},
            "the feat that merged while the bump PR was open was dropped",
        )

    def test_bump_landing_with_nothing_in_between_keeps_the_old_window(self):
        """Identity control: when no merge lands between a bump's cut and its
        landing, the window is exactly the first-parent units after the bump's
        integration merge, as it was before the cut-point window existed."""
        marker = self._integrate_marker_pr()
        boundary = self.r.head()
        for name in ("after-a", "after-b"):
            _git(self.repo, "switch", "-q", "-c", name, env=self.r.env)
            self.r.write(f"core/audio/src/{name}.cpp", "int f() { return 1; }\n")
            self.r.commit(f"fix(audio): {name}")
            _git(self.repo, "switch", "-q", "main", env=self.r.env)
            _git(self.repo, "merge", "-q", "--no-ff", name, "-m", f"Merge {name}",
                 env=self.r.env)
        head = self.r.head()
        expected = _git(self.repo, "rev-list", "--first-parent", "--reverse",
                        f"{boundary}..{head}").split()
        self.assertEqual(len(expected), 2)
        self.assertEqual(val._undrained_units(self.repo, marker, head), expected)

# ── Git-fixture tests (real range walk + real push transaction) ──────────

# NOTE: only `Fixture` is imported here — the module-local `_git` above returns
# stdout (needed by `RangeRepo` to read SHAs) and is a superset of
# gate_test_support's `_git`, so importing the latter would shadow it.
from gate_test_support import Fixture  # noqa: E402

SCRIPT = HERE / "version_at_land.py"


def _run_script(repo: Path, *args: str) -> tuple[int, str, str]:
    p = subprocess.run(
        ["python3", str(SCRIPT), "--config",
         str(repo / "tools/scripts/versioning.json"), *args],
        cwd=repo, capture_output=True, text=True,
    )
    return p.returncode, p.stdout, p.stderr


class ScriptDryRunTest(unittest.TestCase):
    """End-to-end through the CLI (`main`/argparse), not just in-process
    `plan_assignments`: a real one-commit range drives an assignment via the
    live heuristic."""

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="pulp-val-cli-"))
        self.f = Fixture(self.tmp)
        self.f.init()
        self.base = subprocess.run(
            ["git", "-C", str(self.tmp), "rev-parse", "HEAD"],
            capture_output=True, text=True, check=True).stdout.strip()

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_source_change_drives_an_assignment(self) -> None:
        # A genuine user-facing change over the range must drive an assignment
        # through the full CLI path (feat on a public source path -> minor).
        (self.tmp / "core/runtime/src/foo.cpp").write_text("int foo(){return 3;}\n")
        _git(self.tmp, "add", "--", "core/runtime/src/foo.cpp")
        _git(self.tmp, "commit", "-q", "-m", "feat(core): real change")
        rc, out, err = _run_script(
            self.tmp, "--base", self.base, "--head", "HEAD",
            "--mode", "dry-run", "--json")
        self.assertEqual(rc, 0, err)
        plan = json.loads(out)
        self.assertEqual(len(plan), 1)
        self.assertEqual((plan[0]["surface"], plan[0]["assigned"]),
                         ("sdk", "0.2.0"))

    def test_non_source_change_is_noop(self) -> None:
        (self.tmp / "docs" / "guide.md").parent.mkdir(parents=True, exist_ok=True)
        (self.tmp / "docs" / "guide.md").write_text("just docs\n")
        _git(self.tmp, "add", "--", "docs/guide.md")
        _git(self.tmp, "commit", "-q", "-m", "docs: unrelated")
        rc, out, err = _run_script(
            self.tmp, "--base", self.base, "--head", "HEAD",
            "--mode", "dry-run", "--json")
        self.assertEqual(rc, 0, err)
        self.assertEqual(json.loads(out), [])


class ConcurrentDrainRaceTest(unittest.TestCase):
    """Two post-merge drains racing on the same origin must apply the bump
    exactly once — no lost update, no double bump."""

    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pulp-val-race-"))
        # 1. Seed repo (Fixture) → 2. bare origin → 3. two clones.
        self.seed = self.root / "seed"
        self.seed.mkdir()
        Fixture(self.seed).init()

        self.origin = self.root / "origin.git"
        subprocess.run(["git", "clone", "--bare", "-q",
                        str(self.seed), str(self.origin)], check=True)

        # A fix PR lands on origin: an intent trailer, NO version-file edit.
        land = self.root / "land"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(land)],
                       check=True)
        self._config(land)
        (land / "core/runtime/src/foo.cpp").write_text("int foo(){return 9;}\n")
        _git(land, "add", "--", "core/runtime/src/foo.cpp")
        _git(land, "commit", "-q", "-m",
             "feat(core): user-facing change\n\nVersion-Bump: sdk=minor\n")
        _git(land, "push", "-q", "origin", "HEAD:main")

        self.cloneA = self.root / "cloneA"
        self.cloneB = self.root / "cloneB"
        # Distinct identities so the two bots' bump commits get DIFFERENT SHAs
        # even when produced in the same second — otherwise identical
        # tree+parent+message+time collapse to one SHA and B's push degenerates
        # into a fast-forward no-op, masking the non-ff rejection we test.
        subprocess.run(["git", "clone", "-q", str(self.origin), str(self.cloneA)],
                       check=True)
        self._config(self.cloneA, "bot-a")
        subprocess.run(["git", "clone", "-q", str(self.origin), str(self.cloneB)],
                       check=True)
        self._config(self.cloneB, "bot-b")

    def tearDown(self) -> None:
        shutil.rmtree(self.root, ignore_errors=True)

    @staticmethod
    def _config(repo: Path, who: str = "bot") -> None:
        _git(repo, "config", "user.email", f"{who}@example.com")
        _git(repo, "config", "user.name", who)
        _git(repo, "config", "commit.gpgsign", "false")

    def _load_for(self, repo: Path):
        return load_config(repo / "tools/scripts/versioning.json")

    def _origin_cmake_version(self) -> str:
        import re
        show = subprocess.run(
            ["git", "-C", str(self.origin), "show", "main:CMakeLists.txt"],
            capture_output=True, text=True, check=True).stdout
        return re.search(r"VERSION (\d+\.\d+\.\d+)", show).group(1)

    def _origin_bump_commit_count(self) -> int:
        out = subprocess.run(
            ["git", "-C", str(self.origin), "log", "main",
             "--grep", "chore: bump versions", "--format=%H"],
            capture_output=True, text=True, check=True).stdout
        return len([x for x in out.splitlines() if x.strip()])

    def test_concurrent_runs_apply_once(self) -> None:
        # Run B, but on B's first push attempt, land A's whole transaction
        # first so B's push loses the fast-forward race.
        a_status = {}

        def land_A_first(attempt: int) -> None:
            if attempt != 0 or a_status:
                return
            cfgA = self._load_for(self.cloneA)
            a_status["status"], a_status["plan"] = val.apply_and_push(
                self.cloneA, cfgA, remote="origin", branch="main",
                max_retries=3)

        cfgB = self._load_for(self.cloneB)
        b_status, b_plan = val.apply_and_push(
            self.cloneB, cfgB, remote="origin", branch="main",
            max_retries=3, on_before_push=land_A_first)

        # A won the race and applied; B recomputed and no-oped.
        self.assertEqual(a_status.get("status"), "applied", a_status)
        self.assertEqual(b_status, "noop",
                         "B double-bumped or clobbered A's push")
        # Applied EXACTLY once: 0.1.0 -> 0.2.0 (never 0.3.0), one bump commit.
        self.assertEqual(self._origin_cmake_version(), "0.2.0")
        self.assertEqual(self._origin_bump_commit_count(), 1)

    def test_push_rejection_detail_is_surfaced(self) -> None:
        # A rejected push must print git's real reason, not just the caller's
        # generic "branch kept moving" summary — otherwise a NON-race rejection
        # (branch ruleset / merge-queue / auth) is invisible in the run log.
        a_status = {}

        def land_A_first(attempt: int) -> None:
            if attempt != 0 or a_status:
                return
            cfgA = self._load_for(self.cloneA)
            a_status["status"], a_status["plan"] = val.apply_and_push(
                self.cloneA, cfgA, remote="origin", branch="main",
                max_retries=3)

        cfgB = self._load_for(self.cloneB)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            b_status, _ = val.apply_and_push(
                self.cloneB, cfgB, remote="origin", branch="main",
                max_retries=3, on_before_push=land_A_first)
        self.assertEqual(b_status, "noop")

        captured = err.getvalue()
        # The attempt-level line names the losing attempt and its exit code.
        self.assertIn("push attempt 0 rejected", captured)
        # And git's own rejection text is echoed (a non-ff push says "rejected"
        # and hints "fetch first" / "[rejected]").
        self.assertRegex(captured.lower(), r"reject|fetch first|non-fast")

    def test_single_run_applies_and_is_idempotent_on_rerun(self) -> None:
        cfgA = self._load_for(self.cloneA)
        status, plan = val.apply_and_push(self.cloneA, cfgA)
        self.assertEqual(status, "applied")
        self.assertEqual(self._origin_cmake_version(), "0.2.0")
        # Re-run against an origin that already carries the marker → no-op.
        status2, _ = val.apply_and_push(self.cloneB, self._load_for(self.cloneB))
        self.assertEqual(status2, "noop")
        self.assertEqual(self._origin_cmake_version(), "0.2.0")
        self.assertEqual(self._origin_bump_commit_count(), 1)


def _check(name: str, conclusion: str | None, *, required: bool = True,
           at: str = "2026-10-02T10:00:00Z") -> dict:
    """One CheckRun node of a statusCheckRollup, as the liveness query reads it.
    A None conclusion is a check still queued or running."""
    return {"__typename": "CheckRun", "name": name, "conclusion": conclusion,
            "startedAt": at, "isRequired": required}


def _ejection_timeline(ejected: bool, *, all_items: int = 8) -> dict:
    """The liveness query's `timelineItems(itemTypes:[REMOVED_FROM_MERGE_QUEUE_EVENT])`
    answer, shaped as GitHub really returns it: `totalCount` ignores `itemTypes`
    and counts every timeline item (8 on never-queued #9736, 17 on dequeued
    #9255), while `filteredCount` and `nodes` honour the filter."""
    nodes = [{"__typename": "RemovedFromMergeQueueEvent"}] if ejected else []
    return {"totalCount": all_items + len(nodes), "filteredCount": len(nodes),
            "nodes": nodes}


class _FakeGh:
    """Stub for `version_at_land._gh`. The PR-route's git ops (push to the bump
    branch) hit a real local bare remote; only the GitHub-facing `gh` calls are
    faked so the transaction is exercised end-to-end without network.

    `open_prs_seq` overrides `open_prs` for successive `pr list` calls (to model
    a PR appearing mid-transaction — the concurrent-clobber race)."""

    def __init__(self, *, open_prs: int = 0, open_prs_seq: list[int] | None = None,
                 list_rc: int = 0, list_rc_seq: list[int] | None = None,
                 create_rc: int = 0, create_stderr: str = "",
                 merge_rc: int = 0, draft_pr: bool = False,
                 covers: bool = True, armed: bool = True,
                 in_queue: bool = False, graphql_rc: int = 0,
                 close_rc: int = 0, ejected: bool = False,
                 checks: list[dict] | None = None, hold: bool = False,
                 body: str = "", body_get_rc: int = 0,
                 body_get_stderr: str = "", body_patch_rc: int = 0,
                 body_patch_stderr: str = "") -> None:
        # In-flight state of the open bump PR, read by the stale-PR liveness
        # check. The default (armed, never ejected, no check reported yet) is a
        # PR still on its way to landing. `checks` is the head commit's
        # statusCheckRollup context list; None means nothing has reported.
        self.armed = armed
        self.hold = hold
        self.in_queue = in_queue
        self.ejected = ejected
        self.checks = checks
        self.graphql_rc = graphql_rc
        self.close_rc = close_rc
        # Does the open bump PR's branch already contain the merge being
        # deferred for? Default True so existing deferral tests keep expressing
        # the SAFE case; the stale-defer regression sets it False.
        self.covers = covers
        self.open_prs = open_prs
        self.open_prs_seq = list(open_prs_seq) if open_prs_seq else None
        self.list_rc = list_rc
        self.list_rc_seq = list(list_rc_seq) if list_rc_seq else None
        self.create_rc = create_rc
        self.create_stderr = create_stderr
        self.merge_rc = merge_rc
        self.draft_pr = draft_pr
        # The open bump PR's description. `pr create --body` sets it and a
        # REST PATCH replaces it; `pr edit` fails, as it does for the release
        # bot's token in the workflow.
        self.body = body
        self.body_get_rc = body_get_rc
        self.body_get_stderr = body_get_stderr
        self.body_patch_rc = body_patch_rc
        self.body_patch_stderr = body_patch_stderr
        self.calls: list[tuple[str, ...]] = []

    def __call__(self, repo, *args, check: bool = True):
        self.calls.append(tuple(args))
        head = tuple(args[:2])
        if head == ("pr", "list"):
            rc = (self.list_rc_seq.pop(0) if self.list_rc_seq
                  else self.list_rc)
            if rc != 0:
                return subprocess.CompletedProcess(
                    args, rc, stdout="", stderr="gh: API error")
            n = (self.open_prs_seq.pop(0) if self.open_prs_seq
                 else self.open_prs)
            payload = json.dumps([{"number": i + 1} for i in range(n)])
            return subprocess.CompletedProcess(args, 0, stdout=payload, stderr="")
        if head == ("pr", "create"):
            if self.create_rc == 0 and "--body" in args:
                self.body = args[args.index("--body") + 1]
            return subprocess.CompletedProcess(
                args, self.create_rc, stdout="", stderr=self.create_stderr)
        if head == ("pr", "edit"):
            return subprocess.CompletedProcess(
                args, 1, stdout="", stderr="GraphQL: edit refused")
        if (args[:3] == ("api", "--method", "PATCH")
                and "/pulls/" in args[3]):
            if self.body_patch_rc:
                return subprocess.CompletedProcess(
                    args, self.body_patch_rc, stdout="",
                    stderr=self.body_patch_stderr)
            field = next(a for a in args if a.startswith("body="))
            self.body = field[len("body="):]
            return subprocess.CompletedProcess(args, 0, stdout="{}", stderr="")
        if args[:1] == ("api",) and "/pulls/" in args[1] and ".body" in args:
            if self.body_get_rc:
                return subprocess.CompletedProcess(
                    args, self.body_get_rc, stdout="",
                    stderr=self.body_get_stderr)
            return subprocess.CompletedProcess(
                args, 0, stdout=self.body + "\n", stderr="")
        if head == ("pr", "view"):
            if "comments,headRefOid" in args:
                tip = "c" * 40
                body = ("findings\n\nverdict: HOLD head:" + tip) if self.hold else ""
                return subprocess.CompletedProcess(
                    args, 0, stderr="", stdout=json.dumps({
                        "headRefOid": tip, "comments": [{
                            "author": {"login": "shipyard-local"},
                            "body": "<!-- session: x -->\n" + body}]}))
            if "headRefOid" in args:
                # Model the PR branch tip against the REAL repo, so the guard's
                # `merge-base --is-ancestor` is exercised for real rather than
                # stubbed: covering => the current head (an ancestor of itself),
                # stale => the root commit, which cannot contain a later merge.
                rev = "HEAD" if self.covers else "HEAD"
                if self.covers:
                    oid = subprocess.run(
                        ["git", "-C", str(repo), "rev-parse", "HEAD"],
                        capture_output=True, text=True).stdout.strip()
                else:
                    oid = subprocess.run(
                        ["git", "-C", str(repo), "rev-list", "--max-parents=0",
                         "HEAD"], capture_output=True, text=True
                    ).stdout.strip().splitlines()[0]
                return subprocess.CompletedProcess(
                    args, 0, stdout=json.dumps({"headRefOid": oid}), stderr="")
            return subprocess.CompletedProcess(
                args, 0, stdout=("true\n" if self.draft_pr else "false\n"),
                stderr="")
        if head == ("pr", "merge"):
            return subprocess.CompletedProcess(
                args, self.merge_rc, stdout="", stderr="")
        if head == ("api", "graphql"):
            if self.graphql_rc != 0:
                return subprocess.CompletedProcess(
                    args, self.graphql_rc, stdout="", stderr="gh: API error")
            pr = {"state": "OPEN", "isDraft": self.draft_pr,
                  "isInMergeQueue": self.in_queue,
                  "autoMergeRequest": ({"enabledAt": "2026-09-26T01:26:01Z"}
                                       if self.armed else None),
                  "timelineItems": _ejection_timeline(self.ejected),
                  "commits": {"nodes": [{"commit": {"statusCheckRollup": (
                      None if self.checks is None else
                      {"contexts": {"pageInfo": {"hasNextPage": False},
                                    "nodes": self.checks}})}}]}}
            return subprocess.CompletedProcess(
                args, 0, stderr="",
                stdout=json.dumps({"data": {"repository": {"pullRequest": pr}}}))
        if head == ("pr", "close"):
            return subprocess.CompletedProcess(
                args, self.close_rc, stdout="", stderr="")
        return subprocess.CompletedProcess(args, 0, stdout="", stderr="")

    def did(self, *prefix: str) -> bool:
        return any(c[:len(prefix)] == prefix for c in self.calls)

    def body_writes(self) -> int:
        """How many times the PR description was replaced."""
        return len([c for c in self.calls
                    if c[:3] == ("api", "--method", "PATCH")])


class PrRouteTest(unittest.TestCase):
    """`apply_via_pr` (PULP_BUMP_ROUTE=pr): build the bump on a dedicated branch,
    open a PR, arm auto-merge. The lock (one open bump PR at a time) and
    double-bump safety are the load-bearing behaviors."""

    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pulp-val-pr-"))
        self.seed = self.root / "seed"
        self.seed.mkdir()
        Fixture(self.seed).init()
        self.origin = self.root / "origin.git"
        subprocess.run(["git", "clone", "--bare", "-q",
                        str(self.seed), str(self.origin)], check=True)
        # A fix PR lands on origin: intent trailer, NO version-file edit.
        land = self.root / "land"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(land)],
                       check=True)
        self._config(land)
        (land / "core/runtime/src/foo.cpp").write_text("int foo(){return 9;}\n")
        _git(land, "add", "--", "core/runtime/src/foo.cpp")
        _git(land, "commit", "-q", "-m",
             "feat(core): user-facing change\n\nVersion-Bump: sdk=minor\n")
        _git(land, "push", "-q", "origin", "HEAD:main")
        # The commit BEFORE the feat landed — the original drain base, used to
        # replay an intent range whose marker was later lost.
        self.pre_feat = subprocess.run(
            ["git", "-C", str(self.origin), "rev-parse", "main~1"],
            capture_output=True, text=True, check=True).stdout.strip()
        self.clone = self.root / "clone"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(self.clone)],
                       check=True)
        self._config(self.clone, "release-bot")
        self._orig_gh = val._gh

    def tearDown(self) -> None:
        val._gh = self._orig_gh
        shutil.rmtree(self.root, ignore_errors=True)

    @staticmethod
    def _config(repo: Path, who: str = "bot") -> None:
        _git(repo, "config", "user.email", f"{who}@example.com")
        _git(repo, "config", "user.name", who)
        _git(repo, "config", "commit.gpgsign", "false")

    def _cfg(self):
        return load_config(self.clone / "tools/scripts/versioning.json")

    def _origin_has_branch(self, ref: str) -> bool:
        return subprocess.run(
            ["git", "-C", str(self.origin), "rev-parse", "--verify", "-q", ref],
            capture_output=True).returncode == 0

    def _branch_cmake_version(self, ref: str) -> str:
        import re
        show = subprocess.run(
            ["git", "-C", str(self.origin), "show", f"{ref}:CMakeLists.txt"],
            capture_output=True, text=True, check=True).stdout
        return re.search(r"VERSION (\d+\.\d+\.\d+)", show).group(1)

    def test_pr_route_opens_and_arms_bump_pr(self) -> None:
        fake = _FakeGh(open_prs=0)
        val._gh = fake
        status, plan = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "pr-opened", plan)
        # The bump landed on the dedicated branch (0.1.0 -> 0.2.0), NOT on main.
        self.assertTrue(self._origin_has_branch(f"refs/heads/{val.BUMP_BRANCH}"))
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "0.2.0")
        # main is untouched — the PR, not a direct push, carries the bump.
        self.assertEqual(self._branch_cmake_version("main"), "0.1.0")
        # A PR was opened and NOT armed: the merge steward is the only
        # admission writer, and its sweep disarms any arm made here.
        self.assertTrue(fake.did("pr", "create"))
        create_call = next(
            call for call in fake.calls if call[:2] == ("pr", "create")
        )
        self.assertIn("--label", create_call)
        self.assertEqual(create_call[create_call.index("--label") + 1], "automation")
        self.assertFalse(fake.did("pr", "merge"))
        # The bump commit carries the applied marker.
        msg = subprocess.run(
            ["git", "-C", str(self.origin), "log", "-1", "--format=%B",
             val.BUMP_BRANCH], capture_output=True, text=True, check=True).stdout
        self.assertIn(f"{val.APPLIED_MARKER}:", msg)

    def test_pr_route_defers_and_rearms_when_open_bump_pr_exists(self) -> None:
        fake = _FakeGh(open_prs=1)  # a bump PR is already open
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "pending")
        # The lock held: no branch pushed, no PR created.
        self.assertFalse(self._origin_has_branch(f"refs/heads/{val.BUMP_BRANCH}"))
        self.assertFalse(fake.did("pr", "create"))
        # ...and it never arms the existing PR: the steward admits it.
        self.assertFalse(fake.did("pr", "merge"))

    def _land_plugin_patch(self, *, level: str = "patch",
                           age_seconds: int = 0) -> None:
        work = self.root / "land-plugin-patch"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(work)],
                       check=True)
        self._config(work)
        target = work / ".claude-plugin/hooks.json"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text("# patch\n", encoding="utf-8")
        _git(work, "add", "--", str(target.relative_to(work)))
        subject = "feat(plugin): new hook" if level == "minor" else "fix(plugin): patch skill"
        env = None
        if age_seconds:
            when = f"{int(time.time()) - age_seconds} +0000"  # clock-ok: ages a fixture commit relative to the drain clock the test also reads
            env = dict(os.environ, GIT_COMMITTER_DATE=when, GIT_AUTHOR_DATE=when)
        _git(work, "commit", "-q", "-m",
             f"{subject}\n\nVersion-Bump: plugin={level}\n", env=env)
        _git(work, "push", "-q", "origin", "HEAD:main")

    def test_plugin_only_patch_is_held_without_opening_a_pr(self) -> None:
        # First drain the fixture's SDK intent so only the plugin patch remains.
        val._gh = _FakeGh(open_prs=0)
        self.assertEqual(val.apply_via_pr(self.clone, self._cfg())[0], "pr-opened")
        subprocess.run(["git", "-C", str(self.origin), "update-ref",
                        "refs/heads/main", val.BUMP_BRANCH], check=True)
        self._land_plugin_patch()
        fake = _FakeGh(open_prs=0)
        val._gh = fake
        report: dict[str, str] = {}
        status, plan = val.apply_via_pr(self.clone, self._cfg(), report=report)
        self.assertEqual(status, "held", plan)
        self.assertEqual(report["hold"], val.PLUGIN_PATCH_HOLD_MESSAGE)
        self.assertFalse(fake.did("pr", "create"))

    def _fixture_with_held_plugin_patch(self) -> tuple[_FakeGh, int]:
        val._gh = _FakeGh(open_prs=0)
        self.assertEqual(val.apply_via_pr(self.clone, self._cfg())[0], "pr-opened")
        subprocess.run(["git", "-C", str(self.origin), "update-ref",
                        "refs/heads/main", val.BUMP_BRANCH], check=True)
        self._land_plugin_patch()
        landed = int(_git(self.origin, "log", "-1", "--format=%ct", "main"))
        fake = _FakeGh(open_prs=0)
        val._gh = fake
        return fake, landed

    def test_held_plugin_patch_is_released_at_24_hours_not_before(self) -> None:
        day = 20_000 * 86400
        landed = day + 6 * 3600 + 1800  # just after a drain: next 06:00 is 23.5 h on
        self.assertFalse(val.plugin_patch_drain_due(landed, landed + 23 * 3600))
        self.assertTrue(val.plugin_patch_drain_due(landed, landed + 24 * 3600))
        fake, real_landed = self._fixture_with_held_plugin_patch()
        status, _ = val.apply_via_pr(self.clone, self._cfg(),
                                     now=real_landed + 24 * 3600)
        self.assertEqual(status, "pr-opened")
        self.assertTrue(fake.did("pr", "create"))

    def test_drain_decision_follows_the_06_utc_boundary(self) -> None:
        day = 20_000 * 86400
        drain = day + 6 * 3600
        # Landed 05:00, now 07:00 the same day: held across 06:00, so due.
        self.assertTrue(val.plugin_patch_drain_due(day + 5 * 3600, day + 7 * 3600))
        # Landed 07:00, still 08:00 the same day: nothing to release yet.
        self.assertFalse(val.plugin_patch_drain_due(day + 7 * 3600, day + 8 * 3600))
        # Landed 07:00 stays held all day and into 05:59 next day...
        self.assertFalse(val.plugin_patch_drain_due(day + 7 * 3600, day + 29 * 3600 - 61))
        # ...and is released by the next day's 06:00 drain (23 h old here).
        self.assertTrue(val.plugin_patch_drain_due(day + 7 * 3600, drain + 86400))
        # Not twice in one day: an intent landed after today's drain waits.
        self.assertFalse(val.plugin_patch_drain_due(drain + 600, drain + 3 * 3600))
        self.assertFalse(val.plugin_patch_drain_due(drain + 600, drain + 23 * 3600))

    def test_held_plugin_patch_released_by_the_route_after_06_utc(self) -> None:
        fake, landed = self._fixture_with_held_plugin_patch()
        # Any clock reading past the next 06:00 UTC releases it, on any event.
        later = landed - landed % 86400 + 86400 + 6 * 3600 + 60
        status, _ = val.apply_via_pr(self.clone, self._cfg(), now=later)
        self.assertEqual(status, "pr-opened")
        self.assertTrue(fake.did("pr", "create"))

    def test_open_bump_pr_is_driven_even_for_a_plugin_only_patch(self) -> None:
        fake, landed = self._fixture_with_held_plugin_patch()
        val._gh = _FakeGh(open_prs=1)
        status, _ = val.apply_via_pr(self.clone, self._cfg(), now=landed)
        self.assertNotEqual(status, "held")

    def test_unknown_bump_pr_state_is_not_reported_as_held(self) -> None:
        """A failed open-PR lookup is not a confirmed absence: the hold does
        not apply, so a standing bump PR is never ignored."""
        self._fixture_with_held_plugin_patch()
        val._gh = _FakeGh(open_prs=0, list_rc=1)
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertNotEqual(status, "held")

    def test_due_plugin_release_skips_new_pr_coalescing(self) -> None:
        """Past the drain cutoff, queued PRs and a recent bump must not hold
        the plugin patch another window."""
        val._gh = _FakeGh(open_prs=0)
        self.assertEqual(val.apply_via_pr(self.clone, self._cfg())[0], "pr-opened")
        subprocess.run(["git", "-C", str(self.origin), "update-ref",
                        "refs/heads/main", val.BUMP_BRANCH], check=True)
        self._land_plugin_patch(age_seconds=25 * 3600)  # past 24 h and the cutoff
        fake = _FakeGh(open_prs=0)
        val._gh = fake
        status, _ = val.apply_via_pr(
            self.clone, self._cfg(), coalesce_window=120,
            queue_reader=lambda repo, branch: 3)
        self.assertEqual(status, "pr-opened")
        # The same queue and a recent bump still hold a non-plugin bump.
        self.assertTrue(fake.did("pr", "create"))

    def test_release_now_bypasses_the_plugin_patch_hold(self) -> None:
        fake, landed = self._fixture_with_held_plugin_patch()
        status, _ = val.apply_via_pr(self.clone, self._cfg(), release_now=True,
                                     now=landed)
        self.assertEqual(status, "pr-opened")

    def test_plugin_minor_is_applied_immediately(self) -> None:
        val._gh = _FakeGh(open_prs=0)
        self.assertEqual(val.apply_via_pr(self.clone, self._cfg())[0], "pr-opened")
        subprocess.run(["git", "-C", str(self.origin), "update-ref",
                        "refs/heads/main", val.BUMP_BRANCH], check=True)
        self._land_plugin_patch(level="minor")
        fake = _FakeGh(open_prs=0)
        val._gh = fake
        status, plan = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "pr-opened", plan)
        self.assertTrue(fake.did("pr", "create"))

    def test_pr_route_never_reports_a_stale_bump_pr_as_covering(self) -> None:
        """A bump PR cut before this merge does not carry its intent.

        The 2026-09-03 sequence: #8041 was opened at 09:05 for an earlier
        change; #8031 merged at 09:39 touching an SDK trigger path; the run
        deferred to #8041 as if it covered the merge; #8041 landed at 10:20
        carrying only its own range; and the next run reported "no version
        intent in range". Main stayed at VERSION 0.829.0, and because Forge
        pins Pulp by exact SHA to a released tag the change could never be
        adopted downstream.

        A stale PR that can still land is waited for ("stale-wait"), never
        treated as covering ("pending"): it is not re-armed as the carrier,
        and the drain after it lands bumps the remainder (see
        test_stale_bump_landing_leaves_later_merges_to_the_next_drain).
        """
        fake = _FakeGh(open_prs=1, covers=False)
        val._gh = fake
        report: dict[str, str] = {}
        status, plan = val.apply_via_pr(self.clone, self._cfg(), report=report)
        self.assertEqual(status, "stale-wait")
        self.assertEqual(report.get("pr"), "1")
        # The plan is still returned, so the intent is visible rather than lost.
        self.assertTrue(plan)
        # The lock is respected either way: no rival PR is opened.
        self.assertFalse(fake.did("pr", "create"))
        self.assertFalse(fake.did("pr", "merge"))

    def test_pr_route_treats_unknown_pr_coverage_as_unsafe(self) -> None:
        """An unresolvable PR tip must not be read as "covers"."""
        fake = _FakeGh(open_prs=1)
        val._gh = fake
        original = val._bump_pr_covers
        val._bump_pr_covers = lambda repo, number, head: None  # query failed
        try:
            status, _ = val.apply_via_pr(self.clone, self._cfg())
        finally:
            val._bump_pr_covers = original
        self.assertEqual(
            status, "stale-defer",
            "unknown coverage must fail closed: a red run retries, a green "
            "defer loses the intent permanently",
        )

    def _push_stale_bump_branch(self) -> str:
        """Leave an older bump commit on the bump branch, as a PR cut before the
        latest merge would, and return its SHA."""
        _git(self.clone, "checkout", "-q", "-b", "stale-bump", "HEAD~1")
        (self.clone / "STALE_BUMP.txt").write_text("ejected bump PR head\n")
        _git(self.clone, "add", "--", "STALE_BUMP.txt")
        _git(self.clone, "commit", "--no-verify", "-q", "-m", "stale bump")
        _git(self.clone, "push", "-q", "origin", f"HEAD:{val.BUMP_BRANCH}")
        sha = _git(self.clone, "rev-parse", "HEAD").strip()
        _git(self.clone, "switch", "-q", "main")
        return sha

    def _tip(self) -> str:
        return subprocess.run(
            ["git", "-C", str(self.origin), "rev-parse", val.BUMP_BRANCH],
            capture_output=True, text=True, encoding="utf-8",
            check=True).stdout.strip()

    def _message(self, ref: str) -> str:
        return subprocess.run(
            ["git", "-C", str(self.origin), "log", "-1", "--format=%B", ref],
            capture_output=True, text=True, encoding="utf-8",
            check=True).stdout

    def _assert_repaired_in_place(self, fake, before: str) -> None:
        """The standing PR kept its number and got a new head: nothing was
        closed, nothing was opened, and the branch now carries the bump built
        on the latest main."""
        self.assertFalse(fake.did("pr", "close"))
        self.assertFalse(fake.did("pr", "create"))
        tip = self._tip()
        self.assertEqual(val._marker_line(fake.body),
                         val._marker_line(self._message(tip)))
        self.assertNotEqual(tip, before)
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "0.2.0")
        main_sha = subprocess.run(
            ["git", "-C", str(self.origin), "rev-parse", "main"],
            capture_output=True, text=True, encoding="utf-8",
            check=True).stdout.strip()
        self.assertEqual(subprocess.run(
            ["git", "-C", str(self.origin), "merge-base", "--is-ancestor",
             main_sha, tip]).returncode, 0)

    def test_heal_repairs_a_stale_bump_pr_ejected_from_the_queue_in_place(self) -> None:
        """A merge-queue ejection leaves the bump PR open, unarmed and unqueued.

        Without the heal every drain stale-defers against it forever, because
        the only exit ("once that PR lands") never happens: on 2026-09-26 #8874
        sat ejected for ~17.6h and on 2026-09-27 #8925 for ~14h until a human
        closed each one. With the heal the drain replaces its head with the
        bump that carries the whole range. The PR itself is never closed.
        """
        stale_sha = self._push_stale_bump_branch()
        fake = _FakeGh(open_prs=1, covers=False, armed=False, ejected=True)
        val._gh = fake
        status, plan = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "pr-updated", plan)
        self._assert_repaired_in_place(fake, stale_sha)

    def _push_covering_bump_branch(self) -> str:
        """Leave a bump commit cut FROM the current main on the bump branch, as
        a PR that already covers the latest merge would, and return its SHA."""
        _git(self.clone, "checkout", "-q", "-b", "covering-bump", "HEAD")
        (self.clone / "COVERING_BUMP.txt").write_text("red bump PR head\n",
                                                     encoding="utf-8")
        _git(self.clone, "add", "--", "COVERING_BUMP.txt")
        _git(self.clone, "commit", "--no-verify", "-q", "-m", "covering bump")
        _git(self.clone, "push", "-q", "origin", f"HEAD:{val.BUMP_BRANCH}")
        sha = _git(self.clone, "rev-parse", "HEAD").strip()
        _git(self.clone, "switch", "-q", "main")
        return sha

    def test_heal_repairs_a_covering_bump_pr_with_a_failed_required_check(self) -> None:
        """A bump PR that covers main but went red never enqueues; re-arming it
        waited for nothing until main moved (median 17 min, up to 124, from red
        check to close, e.g. #9719). With the heal its head is replaced, which
        reruns the checks, once the coalesce window allows it."""
        covering_sha = self._push_covering_bump_branch()
        fake = _FakeGh(open_prs=1, covers=True, armed=True,
                       checks=[_check("macos", "FAILURE"),
                               _check("drift-fast", "SUCCESS")])
        val._gh = fake
        status, plan = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "pr-updated", plan)
        self.assertFalse(fake.did("pr", "close"))
        self.assertFalse(fake.did("pr", "create"))
        self.assertNotEqual(self._tip(), covering_sha)
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "0.2.0")

    def test_heal_rearms_a_covering_bump_pr_that_is_not_confirmed_red(self) -> None:
        """Queued, green, pending, unknown, or heal-off covering PRs are re-armed
        and deferred to, never closed."""
        red = [_check("macos", "FAILURE")]
        cases = (({"in_queue": True, "checks": red}, True),
                 ({"checks": [_check("macos", None)]}, True),
                 ({"checks": [_check("macos", "SUCCESS")]}, True),
                 ({"checks": None}, True),
                 ({"graphql_rc": 1}, True),
                 ({"checks": red}, False))
        for kwargs, heal in cases:
            with self.subTest(heal=heal, **{k: str(v) for k, v in kwargs.items()}):
                fake = _FakeGh(open_prs=1, covers=True, armed=True, **kwargs)
                val._gh = fake
                status, _ = val.apply_via_pr(self.clone, self._cfg(),
                                             heal_stale=heal)
                self.assertEqual(status, "pending")
                self.assertFalse(fake.did("pr", "close"))
                self.assertFalse(fake.did("pr", "create"))
                self.assertFalse(fake.did("pr", "merge"))

    def test_heal_keeps_a_never_queued_stale_bump_pr(self) -> None:
        """A stale bump PR that was never in the merge queue is not "ejected".

        Its timeline has other items (8 on #9736), so a `totalCount` read of
        the filtered connection reports 8 and called it ejected: 42 of 45 heal
        closes after the heal shipped hit PRs that had never been queued."""
        fake = _FakeGh(open_prs=1, covers=False, armed=True,
                       checks=[_check("macos", None)])
        val._gh = fake
        status, plan = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "stale-wait", plan)
        self.assertFalse(fake.did("pr", "close"))
        self.assertFalse(fake.did("pr", "create"))

    def test_heal_is_off_by_default(self) -> None:
        """Without the opt-in the ejected PR is left alone (stale-defer)."""
        fake = _FakeGh(open_prs=1, covers=False, armed=False, hold=True)
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "stale-defer")
        self.assertFalse(fake.did("pr", "close"))
        self.assertFalse(fake.did("pr", "create"))

    def test_heal_repairs_an_armed_stale_bump_pr_with_a_failed_required_check(self) -> None:
        """Armed is not a reason to keep a stale bump PR whose checks failed.

        An armed PR whose required checks failed never enqueues, so it never
        lands: #9038 on 2026-09-29 was stale, armed, not queued, with red
        required checks, and every drain stale-deferred against it."""
        stale_sha = self._push_stale_bump_branch()
        fake = _FakeGh(open_prs=1, covers=False, armed=True,
                       checks=[_check("macos", "FAILURE"),
                               _check("drift-fast", "SUCCESS")])
        val._gh = fake
        status, plan = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "pr-updated", plan)
        self._assert_repaired_in_place(fake, stale_sha)

    def test_heal_repairs_an_ejected_stale_bump_pr_even_if_armed(self) -> None:
        stale_sha = self._push_stale_bump_branch()
        fake = _FakeGh(open_prs=1, covers=False, armed=True,
                       ejected=True, checks=[_check("macos", "SUCCESS")])
        val._gh = fake
        status, plan = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "pr-updated", plan)
        self._assert_repaired_in_place(fake, stale_sha)

    def test_heal_repairs_a_held_stale_bump_pr(self) -> None:
        stale_sha = self._push_stale_bump_branch()
        fake = _FakeGh(open_prs=1, covers=False, armed=False,
                       checks=[_check("macos", None)], hold=True)
        val._gh = fake
        status, plan = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "pr-updated", plan)
        self._assert_repaired_in_place(fake, stale_sha)

    def test_heal_keeps_a_healthy_stale_bump_pr(self) -> None:
        """A stale bump PR that is armed with required checks pending or green
        will enqueue on its own. Closing it restarts 8 to 36 minutes of checks,
        long enough for the next main push to stale the replacement too (20 of
        21 heal closes between 2026-09-29 and 2026-10-02 hit PRs that had not
        yet reached the queue). It is waited for instead."""
        for checks in (None,
                       [_check("macos", None), _check("drift-fast", "SUCCESS")],
                       [_check("macos", "SUCCESS"), _check("drift-fast", "SKIPPED")],
                       # A failed check that is not required does not block.
                       [_check("advisory", "FAILURE", required=False),
                        _check("macos", None)],
                       # A cancelled run that was re-run is judged by the re-run.
                       [_check("macos", "CANCELLED", at="2026-10-02T10:00:00Z"),
                        _check("macos", None, at="2026-10-02T10:05:00Z")]):
            with self.subTest(checks=checks):
                fake = _FakeGh(open_prs=1, covers=False, armed=True,
                               checks=checks)
                val._gh = fake
                status, _ = val.apply_via_pr(self.clone, self._cfg(),
                                             heal_stale=True)
                self.assertEqual(status, "stale-wait")
                self.assertFalse(fake.did("pr", "close"))
                self.assertFalse(fake.did("pr", "create"))

    def test_heal_leaves_an_armed_covering_bump_pr_alone(self) -> None:
        """A bump PR that already covers the merge is deferred to and re-armed."""
        fake = _FakeGh(open_prs=1, covers=True, armed=True)
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "pending")
        self.assertFalse(fake.did("pr", "close"))
        self.assertFalse(fake.did("pr", "create"))
        self.assertFalse(fake.did("pr", "merge"))

    def test_heal_never_closes_a_queued_or_draft_or_unknown_pr(self) -> None:
        """In the merge queue it is waited for; a draft or unreadable state
        fails closed. None of them is ever closed."""
        cases = (({"armed": True, "in_queue": True}, "stale-wait"),
                 ({"armed": False, "in_queue": True,
                   "checks": [_check("macos", "FAILURE")]}, "stale-wait"),
                 ({"armed": False, "draft_pr": True}, "stale-defer"),
                 ({"armed": True, "draft_pr": True}, "stale-defer"),
                 ({"armed": False, "graphql_rc": 1}, "stale-defer"))
        for kwargs, expected in cases:
            with self.subTest(**kwargs):
                fake = _FakeGh(open_prs=1, covers=False, **kwargs)
                val._gh = fake
                status, _ = val.apply_via_pr(self.clone, self._cfg(),
                                             heal_stale=True)
                self.assertEqual(status, expected)
                self.assertFalse(fake.did("pr", "close"))
                self.assertFalse(fake.did("pr", "create"))

    def test_incomplete_check_list_is_unknown_not_healthy(self) -> None:
        fake = _FakeGh(open_prs=1, covers=False, checks=[])
        val._gh = fake
        payload = {"data": {"repository": {"pullRequest": {
            "state": "OPEN", "isDraft": False, "isInMergeQueue": False,
            "autoMergeRequest": {"enabledAt": "x"},
            "timelineItems": _ejection_timeline(False),
            "commits": {"nodes": [{"commit": {"statusCheckRollup": {
                "contexts": {"pageInfo": {"hasNextPage": True},
                             "nodes": []}}}}]}}}}}
        original = fake.__call__
        val._gh = lambda repo, *a, check=True: (
            subprocess.CompletedProcess(a, 0, stdout=json.dumps(payload),
                                        stderr="")
            if a[:2] == ("api", "graphql") else original(repo, *a, check=check))
        status, _ = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "stale-defer")
        self.assertFalse(fake.did("pr", "close"))

    def test_heal_needs_confirmed_staleness(self) -> None:
        """Unknown coverage is not proof the PR is stale; never close on it."""
        fake = _FakeGh(open_prs=1, armed=False)
        val._gh = fake
        original = val._bump_pr_covers
        val._bump_pr_covers = lambda repo, number, head: None
        try:
            status, _ = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        finally:
            val._bump_pr_covers = original
        self.assertEqual(status, "stale-defer")
        self.assertFalse(fake.did("pr", "close"))

    def test_heal_keeps_an_unarmed_unreviewed_stale_bump_pr(self) -> None:
        """A fresh bump PR is unarmed until the steward admits it. Heal must
        wait for review, never close and recut it."""
        fake = _FakeGh(open_prs=1, covers=False, armed=False)
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "stale-wait")
        self.assertFalse(fake.did("pr", "close"))
        self.assertFalse(fake.did("pr", "create"))

    def test_a_repair_that_loses_its_lease_stays_red_and_changes_nothing(self) -> None:
        """The branch moved between the read and the push: the compare-and-swap
        refuses, the run is red so it retries, and nothing is clobbered."""
        stale_sha = self._push_stale_bump_branch()
        fake = _FakeGh(open_prs=1, covers=False, armed=False, hold=True)
        val._gh = fake
        original = val._fetch_bump_tip
        val._fetch_bump_tip = lambda repo, remote: (
            original(repo, remote) and "0" * 40)
        try:
            status, _ = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        finally:
            val._fetch_bump_tip = original
        self.assertEqual(status, "exhausted")
        self.assertEqual(self._tip(), stale_sha)
        self.assertFalse(fake.did("pr", "close"))
        self.assertFalse(fake.did("pr", "create"))

    def _main_exit(self, status: str, report: dict[str, str]) -> tuple[int, str, str]:
        """Run the CLI's --push --route pr outcome handling for `status`."""
        original = val.apply_via_pr

        def fake_apply(*args, **kwargs):
            kwargs["report"].update(report)
            return status, [val.Assignment("sdk", "minor", "0.1.0", "0.2.0")]

        val.apply_via_pr = fake_apply
        # The selftest lanes run this file from a copy outside any checkout,
        # so the CLI's repo-root probe is pointed at the fixture clone.
        root_probe = val._repo_root
        val._repo_root = lambda: self.clone
        out, err = io.StringIO(), io.StringIO()
        summary = self.root / "summary.md"
        env_prev = os.environ.get("GITHUB_STEP_SUMMARY")
        os.environ["GITHUB_STEP_SUMMARY"] = str(summary)
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                rc = val.main(["--push", "--route", "pr", "--config",
                               str(HERE / "versioning.json")])
        finally:
            val.apply_via_pr = original
            val._repo_root = root_probe
            if env_prev is None:
                os.environ.pop("GITHUB_STEP_SUMMARY", None)
            else:
                os.environ["GITHUB_STEP_SUMMARY"] = env_prev
        text = summary.read_text() if summary.exists() else ""
        return rc, out.getvalue() + err.getvalue(), text

    def test_waiting_for_a_live_stale_bump_pr_is_not_a_failed_run(self) -> None:
        """Waiting for a bump PR that is queued or on its way is routine: every
        such wait used to fail the run (18 red drains in 3.4 days, all waits)."""
        rc, out, summary = self._main_exit(
            "stale-wait", {"pr": "9243", "reason": "the bump PR is in the merge queue"})
        self.assertEqual(rc, 0, out)
        self.assertIn("::notice", out)
        self.assertIn("#9243", summary)

    def test_a_drain_that_cannot_move_past_its_bump_pr_still_fails(self) -> None:
        for reason in ("the bump PR is a draft", "the bump PR state query failed"):
            with self.subTest(reason=reason):
                rc, out, _ = self._main_exit("stale-defer",
                                             {"pr": "9", "reason": reason})
                self.assertEqual(rc, 1)
                self.assertIn(reason, out)
                self.assertIn("was cut BEFORE this merge", out)

    def test_a_queued_stale_bump_landing_leaves_the_rest_to_the_next_drain(self) -> None:
        """End to end on the live path: a bump PR is open, another feat lands,
        the drain waits for the queued bump, the bump lands through a merge
        commit, and the next drain bumps the feat that landed while it was
        queued. Starting that drain after the bump's integration merge instead
        reports nothing to bump, and the feat ships unversioned."""
        val._gh = _FakeGh(open_prs=0)
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "pr-opened")
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "0.2.0")

        land = self.root / "land2"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(land)],
                       check=True)
        self._config(land)
        (land / "core/runtime/src/bar.cpp").write_text("int bar(){return 1;}\n")
        _git(land, "add", "--", "core/runtime/src/bar.cpp")
        _git(land, "commit", "-q", "-m",
             "feat(core): lands while the bump PR is queued\n\n"
             "Version-Bump: sdk=minor\n")
        _git(land, "push", "-q", "origin", "HEAD:main")

        fake = _FakeGh(open_prs=1, covers=False, in_queue=True)
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg(), heal_stale=True)
        self.assertEqual(status, "stale-wait")
        self.assertFalse(fake.did("pr", "close"))

        # The merge queue lands the stale bump as a merge commit on main.
        _git(land, "fetch", "-q", "origin", val.BUMP_BRANCH)
        _git(land, "merge", "-q", "--no-ff", "FETCH_HEAD",
             "-m", "Merge pull request from release/version-bump")
        _git(land, "push", "-q", "origin", "HEAD:main")
        _git(self.clone, "push", "-q", "origin", f":{val.BUMP_BRANCH}")

        val._gh = _FakeGh(open_prs=0)
        status, plan = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "pr-opened", plan)
        self.assertEqual({(a.surface, a.current, a.assigned) for a in plan
                          if a.surface == "sdk"}, {("sdk", "0.2.0", "0.3.0")})
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "0.3.0")

    def test_pr_route_defers_when_create_races(self) -> None:
        # Lock check passes but `pr create` loses the race → GitHub rejects the
        # duplicate head. The confirm-list then finds the rival PR → re-arm it
        # and defer. (top list=0 to proceed, confirm list=1 finds the PR.)
        fake = _FakeGh(open_prs_seq=[0, 1], create_rc=1,
                       create_stderr="a pull request for branch already exists")
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "pending")
        self.assertFalse(fake.did("pr", "merge"))  # never armed the rival PR

    def test_pr_route_never_calls_merge_even_if_it_would_fail(self) -> None:
        # No arm call exists on the pr route, so a failing `gh pr merge` cannot
        # turn a freshly opened bump PR into an error.
        fake = _FakeGh(open_prs=0, merge_rc=1)
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "pr-opened")
        self.assertTrue(fake.did("pr", "create"))
        self.assertFalse(fake.did("pr", "merge"))

    def test_pr_route_no_clobber_when_pr_appears_after_lock_check(self) -> None:
        # The concurrent race: a queued bump PR's head already sits on the
        # branch, but the top-of-function `pr list` momentarily reports none (a
        # real API race). The plain push must be REJECTED by divergence and we
        # must NOT force over the queued PR's head.
        other = self.root / "other"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(other)],
                       check=True)
        self._config(other)
        _git(other, "checkout", "-q", "-b", val.BUMP_BRANCH)
        (other / "QUEUED.txt").write_text("queued PR head\n")
        _git(other, "add", "-A")
        _git(other, "commit", "--no-verify", "-q", "-m", "queued bump PR head")
        _git(other, "push", "-q", "origin", f"HEAD:{val.BUMP_BRANCH}")
        queued_sha = _git(other, "rev-parse", "HEAD").strip()

        fake = _FakeGh(open_prs_seq=[0, 1, 1])  # invisible, then visible
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "pending")
        origin_sha = subprocess.run(
            ["git", "-C", str(self.origin), "rev-parse", val.BUMP_BRANCH],
            capture_output=True, text=True, check=True).stdout.strip()
        self.assertEqual(origin_sha, queued_sha,
                         "clobbered the queued bump PR head with a force-push")
        self.assertFalse(fake.did("pr", "merge"))  # never armed theirs

    def test_pr_route_unknown_pr_state_never_forces(self) -> None:
        # A divergent branch exists, but the PR lookup ERRORS (unknown state).
        # We must fail closed — never force over a branch that might carry a
        # queued PR head.
        other = self.root / "otherapi"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(other)],
                       check=True)
        self._config(other)
        _git(other, "checkout", "-q", "-b", val.BUMP_BRANCH)
        (other / "MAYBE_QUEUED.txt").write_text("could be a queued PR head\n")
        _git(other, "add", "-A")
        _git(other, "commit", "--no-verify", "-q", "-m", "maybe-queued head")
        _git(other, "push", "-q", "origin", f"HEAD:{val.BUMP_BRANCH}")
        pre_sha = _git(other, "rev-parse", "HEAD").strip()

        fake = _FakeGh(list_rc=1)  # every `pr list` errors → unknown
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "exhausted")
        origin_sha = subprocess.run(
            ["git", "-C", str(self.origin), "rev-parse", val.BUMP_BRANCH],
            capture_output=True, text=True, check=True).stdout.strip()
        self.assertEqual(origin_sha, pre_sha,
                         "force-reclaimed a branch while PR state was unknown")

    def test_pr_route_create_race_unknown_lookup_fails_closed(self) -> None:
        # `pr create` says a PR exists, but the confirming lookup ERRORS. We must
        # NOT report a green "pending" for a PR we cannot confirm or arm.
        # First list (top lock check) → ok/0 PRs (proceed); second list (the
        # create-race confirm) → API error.
        fake = _FakeGh(list_rc_seq=[0, 1], create_rc=1,
                       create_stderr="a pull request for branch already exists")
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "exhausted")

    def test_pr_route_open_bump_pr_is_pending_without_an_arm(self) -> None:
        fake = _FakeGh(open_prs=1, merge_rc=1)
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "pending")
        self.assertFalse(fake.did("pr", "merge"))

    def test_open_bump_pr_query_rejects_a_fork_head(self) -> None:
        original_git, original_gh = val._git, val._gh
        calls: list[tuple[str, ...]] = []

        def fake_git(repo, *args, check=False):
            if args == ("remote", "get-url", "origin"):
                return subprocess.CompletedProcess(
                    args, 0, stdout="git@github.com:Generous-Corp/pulp.git\n",
                    stderr="")
            return original_git(repo, *args, check=check)

        def fake_gh(repo, *args, check=False):
            calls.append(tuple(args))
            return subprocess.CompletedProcess(
                args, 0, stdout=json.dumps([
                    {"number": 1, "headRepositoryOwner": {"login": "fork"}},
                    {"number": 2, "headRepositoryOwner": {"login": "Generous-Corp"}},
                ]), stderr="")

        val._git, val._gh = fake_git, fake_gh
        try:
            ok, number = val._list_open_bump_pr(self.clone)
        finally:
            val._git, val._gh = original_git, original_gh
        self.assertTrue(ok)
        self.assertEqual(number, "2")
        self.assertIn("--head", calls[0])
        self.assertEqual(calls[0][calls[0].index("--head") + 1],
                         val.BUMP_BRANCH)
        self.assertIn("number,headRepositoryOwner", calls[0])

    def test_pr_route_preserves_draft_hold_and_fails_closed(self) -> None:
        _git(self.clone, "checkout", "-q", "-b", val.BUMP_BRANCH)
        (self.clone / "STALE_BUMP.txt").write_text("held draft head\n")
        _git(self.clone, "add", "--", "STALE_BUMP.txt")
        _git(self.clone, "commit", "--no-verify", "-q", "-m", "held draft")
        _git(self.clone, "push", "-q", "origin", f"HEAD:{val.BUMP_BRANCH}")
        held_sha = _git(self.clone, "rev-parse", "HEAD").strip()
        _git(self.clone, "switch", "-q", "main")

        held_body = "owner hold notes\n"
        fake = _FakeGh(open_prs=1, draft_pr=True, body=held_body)
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "arm-failed")
        self.assertFalse(fake.did("pr", "merge"))
        self.assertFalse(fake.did("pr", "create"))
        self.assertEqual(fake.body, held_body)
        self.assertFalse(any(c[:1] == ("api",) and ".body" in c
                             for c in fake.calls))
        self.assertEqual(_git(self.clone, "ls-remote", "origin",
                              val.BUMP_BRANCH).split()[0], held_sha)

        # Once the owner closes the held draft, the next drain reclaims the
        # now-unowned bump branch and opens the coherent replacement. The hold
        # is fail-closed, not a permanent poison pill for later drains.
        replacement = _FakeGh(open_prs=0)
        val._gh = replacement
        status2, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status2, "pr-opened")
        self.assertTrue(replacement.did("pr", "create"))
        self.assertFalse(replacement.did("pr", "merge"))
        replacement_sha = _git(self.clone, "ls-remote", "origin",
                               val.BUMP_BRANCH).split()[0]
        self.assertNotEqual(replacement_sha, held_sha)

    def test_pr_route_draft_stale_defer_does_not_reconcile_description(self) -> None:
        """A draft is an owner's hold, so its hand-written body is preserved."""
        _git(self.clone, "checkout", "-q", "-b", val.BUMP_BRANCH)
        (self.clone / "STALE_BUMP.txt").write_text(
            "held draft head\n", encoding="utf-8")
        _git(self.clone, "add", "--", "STALE_BUMP.txt")
        _git(self.clone, "commit", "--no-verify", "-q", "-m", "held draft")
        _git(self.clone, "push", "-q", "origin", f"HEAD:{val.BUMP_BRANCH}")
        _git(self.clone, "switch", "-q", "main")

        held_body = "owner hold notes\n"
        fake = _FakeGh(open_prs=1, draft_pr=True, covers=False, body=held_body)
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "stale-defer")
        self.assertEqual(fake.body, held_body)
        self.assertFalse(any(c[:1] == ("api",) and ".body" in c
                             for c in fake.calls))

    def test_pr_route_noop_without_intent(self) -> None:
        # Drain an origin that already carries the marker → nothing to bump.
        fake1 = _FakeGh(open_prs=0)
        val._gh = fake1
        self.assertEqual(val.apply_via_pr(self.clone, self._cfg())[0], "pr-opened")
        # Simulate the bump PR having merged: fast-forward main to the branch.
        subprocess.run(["git", "-C", str(self.origin), "update-ref",
                        "refs/heads/main", val.BUMP_BRANCH], check=True)
        fake2 = _FakeGh(open_prs=0)
        val._gh = fake2
        status, _ = val.apply_via_pr(self.clone, self._cfg())
        self.assertEqual(status, "noop")
        self.assertFalse(fake2.did("pr", "create"),
                         "opened a redundant bump PR after the range drained")

    def test_pr_route_regression_guard_no_backward_bump_if_marker_lost(self) -> None:
        # Squash can drop the marker. Land the bump content (0.2.0) on main
        # WITHOUT the marker, then REPLAY the original intent range (fallback
        # base = pre-feat). The plan recomputes 0.2.0 but the fresh head is
        # already 0.2.0 → _strictly_increasing drops it → noop. The ordinal
        # guard (not marker survival) is what prevents the double/backward bump.
        fake1 = _FakeGh(open_prs=0)
        val._gh = fake1
        self.assertEqual(val.apply_via_pr(self.clone, self._cfg())[0], "pr-opened")
        squash = self.root / "squash"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(squash)],
                       check=True)
        self._config(squash)
        _git(squash, "checkout", "-q", f"origin/{val.BUMP_BRANCH}",
             "--", "CMakeLists.txt")
        _git(squash, "commit", "--no-verify", "-q", "-m",
             "chore: bump versions (squashed, marker dropped)")
        _git(squash, "push", "-q", "origin", "HEAD:main")
        subprocess.run(["git", "-C", str(self.origin), "branch", "-D", "-q",
                        val.BUMP_BRANCH], check=True)
        fake2 = _FakeGh(open_prs=0)
        val._gh = fake2
        status, _ = val.apply_via_pr(self.clone, self._cfg(),
                                     fallback_base=self.pre_feat)
        self.assertEqual(status, "noop",
                         "regressed/double-bumped: ordinal guard failed")
        self.assertFalse(fake2.did("pr", "create"))

    def test_semver_compares_numerically_not_lexically(self) -> None:
        self.assertGreater(val._semver("0.10.0"), val._semver("0.9.9"))
        self.assertGreater(val._semver("1.0.0"), val._semver("0.99.99"))
        self.assertFalse(val._semver("0.2.0") > val._semver("0.2.0"))


class StandingBumpPrTest(unittest.TestCase):
    """One standing bump PR: it is updated in place as merges land, never
    recut, spaced by the coalesce window, and a no-op once it merges."""

    setUp = PrRouteTest.setUp
    tearDown = PrRouteTest.tearDown
    _config = staticmethod(PrRouteTest._config)
    _cfg = PrRouteTest._cfg
    _branch_cmake_version = PrRouteTest._branch_cmake_version
    _tip = PrRouteTest._tip
    _message = PrRouteTest._message

    def _land(self, name: str, rel: str, subject: str, body: str = "") -> None:
        """Land one change on origin's main, as a merged PR would."""
        work = self.root / f"land-{name}"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(work)],
                       check=True)
        self._config(work)
        target = work / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(f"// {name}\n", encoding="utf-8")
        _git(work, "add", "--", rel)
        _git(work, "commit", "-q", "-m", f"{subject}\n\n{body}" if body else subject)
        _git(work, "push", "-q", "origin", "HEAD:main")

    def _drain(self, fake, **kwargs):
        val._gh = fake
        kwargs.setdefault("fallback_base", self.pre_feat)
        return val.apply_via_pr(self.clone, self._cfg(), **kwargs)

    def _tip_time(self) -> int:
        return int(subprocess.run(
            ["git", "-C", str(self.origin), "log", "-1", "--format=%ct",
             val.BUMP_BRANCH], capture_output=True, text=True,
            encoding="utf-8", check=True).stdout.strip())

    def test_one_pr_covers_several_landings_updated_in_place(self) -> None:
        calls: list[tuple[str, ...]] = []
        pr = {"body": ""}

        def drain(**fake_kwargs):
            fake = _FakeGh(body=pr["body"], **fake_kwargs)
            result = self._drain(fake)
            calls.extend(fake.calls)
            pr["body"] = fake.body
            return result

        status, _ = drain(open_prs=0)
        self.assertEqual(status, "pr-opened")
        first = self._tip()
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "0.2.0")

        # A landing that needs a version the PR lacks (the plugin surface)
        # replaces the PR's head; the PR stays.
        self._land("skill", ".claude-plugin/hooks.json", "fix(plugin): tweak",
                   "Version-Bump: plugin=patch")
        status, plan = drain(open_prs=1, covers=False)
        self.assertEqual(status, "pr-updated", plan)
        second = self._tip()
        self.assertNotEqual(second, first)
        self.assertEqual({a.surface for a in plan}, {"sdk", "plugin"})

        # A landing that needs no new version keeps the head a reviewer may
        # have approved.
        self._land("docs", "docs/note.md", "docs: unrelated note")
        status, _ = drain(open_prs=1, covers=False)
        self.assertEqual(status, "stale-wait")
        self.assertEqual(self._tip(), second)
        self._land("feat2", "core/runtime/src/bar.cpp", "feat(core): another",
                   "Version-Bump: sdk=minor")
        status, _ = drain(open_prs=1, covers=False)
        self.assertEqual(status, "stale-wait", "same versions: keep the head")
        self.assertEqual(self._tip(), second)

        # A landing that raises a level updates the same PR again.
        self._land("major", "core/runtime/src/baz.cpp", "feat(core): breaking",
                   "Version-Bump: sdk=major")
        status, _ = drain(open_prs=1, covers=False)
        self.assertEqual(status, "pr-updated")
        self.assertNotEqual(self._tip(), second)
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "1.0.0")

        creates = [c for c in calls if c[:2] == ("pr", "create")]
        self.assertEqual(len(creates), 1, "a second bump PR was opened")
        self.assertFalse([c for c in calls if c[:2] == ("pr", "close")],
                         "the standing bump PR was closed and recut")
        self.assertEqual(len([c for c in calls
                              if c[:3] == ("api", "--method", "PATCH")]), 2)
        self.assertEqual(val._marker_line(pr["body"]),
                         val._marker_line(self._message(val.BUMP_BRANCH)))
        self.assertFalse([c for c in calls if c[:2] == ("pr", "merge")])

    def test_update_is_spaced_by_the_window_unless_a_level_rises(self) -> None:
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        built = self._tip()
        stamp = self._tip_time()

        # Repairing a dead head with identical content waits out the window.
        dead = dict(open_prs=1, covers=False, ejected=True, armed=False)
        fake = _FakeGh(body=self._message(built), **dead)
        status, _ = self._drain(fake, heal_stale=True, coalesce_window=120,
                                now=stamp + 10 * 60)
        self.assertEqual(status, "standing-held")
        self.assertEqual(self._tip(), built)
        self.assertEqual(fake.body_writes(), 0)

        # A level rise inside the window updates at once.
        self._land("major", "core/runtime/src/baz.cpp", "feat(core): breaking",
                   "Version-Bump: sdk=major")
        fake = _FakeGh(open_prs=1, covers=False)
        status, _ = self._drain(fake, coalesce_window=120, now=stamp + 10 * 60)
        self.assertEqual(status, "pr-updated")
        self.assertNotEqual(self._tip(), built)
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "1.0.0")

        # Past the window the same repair goes through.
        held = self._tip()
        fake = _FakeGh(**dead)
        status, _ = self._drain(fake, heal_stale=True, coalesce_window=120,
                                now=self._tip_time() + 121 * 60)
        self.assertEqual(status, "pr-updated")
        self.assertNotEqual(self._tip(), held)

    def _carry_capability_assignment(self) -> None:
        """Make the standing head carry a capability counter assignment, as
        `--assign-pending` writes one: a new history entry in the bump commit
        itself, so the head is still one marker commit on its cut."""
        work = self.root / "carry-assignment"
        subprocess.run(["git", "clone", "-q", "-b", val.BUMP_BRANCH,
                        str(self.origin), str(work)], check=True)
        self._config(work)
        entry = work / "tools/agent-capabilities/history/assigned.json"
        entry.parent.mkdir(parents=True, exist_ok=True)
        entry.write_text('{"inventory_version": 2}\n', encoding="utf-8")
        _git(work, "add", "--", str(entry))
        _git(work, "commit", "-q", "--amend", "--no-edit")
        _git(work, "push", "-q", "--force", "origin", f"HEAD:{val.BUMP_BRANCH}")

    def test_a_capability_landing_updates_a_head_that_assigns_capabilities(self) -> None:
        """A bump whose capability assignment main has outgrown fails
        `agent_capability_manifest.py --check` in every merge group, so it is
        rebuilt at once instead of waiting out the coalesce window."""
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        self._carry_capability_assignment()
        carried = self._tip()
        stamp = self._tip_time()

        # Control: a landing that leaves the capability records alone keeps
        # the head for the window.
        self._land("docs", "docs/note.md", "docs: unrelated note")
        status, _ = self._drain(_FakeGh(open_prs=1, covers=False),
                                coalesce_window=120, now=stamp + 10 * 60)
        self.assertEqual(status, "standing-held")
        self.assertEqual(self._tip(), carried)

        # A landing that changes capability material inside the window.
        self._land("header", "docs/status/agent-capability-surface/headers/pulp/a.hpp.json",
                   "feat(signal): a public header")
        fake = _FakeGh(open_prs=1, covers=False)
        status, _ = self._drain(fake, coalesce_window=120, now=stamp + 10 * 60)
        self.assertEqual(status, "pr-updated")
        self.assertNotEqual(self._tip(), carried)
        self.assertEqual(val._marker_line(fake.body),
                         val._marker_line(self._message(self._tip())))

    def test_a_doomed_ejected_head_is_repaired_without_the_heal_opt_in(self) -> None:
        """An ejected bump whose capability assignment main has outgrown can
        never land; it is rebuilt even with the heal off, while an ejected
        head that could still land keeps waiting for its owner."""
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        self._carry_capability_assignment()
        carried = self._tip()
        dead = dict(open_prs=1, covers=False, ejected=True, armed=False)

        self._land("docs", "docs/note.md", "docs: unrelated note")
        status, _ = self._drain(_FakeGh(**dead), coalesce_window=0)
        self.assertEqual(status, "stale-defer")
        self.assertEqual(self._tip(), carried)

        self._land("header", "docs/status/agent-capability-surface/headers/pulp/a.hpp.json",
                   "feat(signal): a public header")
        status, _ = self._drain(_FakeGh(**dead), coalesce_window=0)
        self.assertEqual(status, "pr-updated")
        self.assertNotEqual(self._tip(), carried)

    def _merge_header_after_cut(self, *, fail_assignment=False):
        cfg = replace(self._cfg(), writer_allowed_globs=CONFIG.writer_allowed_globs)
        self._cfg = lambda: cfg
        work = self.root / "header"
        _git(self.origin, "clone", "-q", str(self.origin), str(work))
        self._config(work)
        script = work / val.CAPABILITY_SCRIPT
        script.parent.mkdir(parents=True, exist_ok=True)
        script.write_text("""
import json, sys
from pathlib import Path
header = Path("core/runtime/include/pulp/api.hpp")
record = Path("docs/status/agent-capabilities.json")
inventory = 274 if "new_api" in header.read_text(encoding="utf-8") else 273
if "--assign-pending" in sys.argv:
    if Path("fail-assignment").exists():
        sys.exit(1)
    record.write_text(str(inventory), encoding="utf-8")
value = int(record.read_text(encoding="utf-8"))
state = "assigned" if value == inventory else "pending"
if "--status" in sys.argv:
    print(json.dumps({"inventory_version": {"state": state, "value": value},
                      "manifest_revision": {"state": "assigned", "value": 103}}))
elif "--require-assigned" in sys.argv:
    sys.exit(int(state == "pending"))
""", encoding="utf-8")
        header = work / "core/runtime/include/pulp/api.hpp"
        header.parent.mkdir(parents=True, exist_ok=True)
        header.write_text("void api();\n", encoding="utf-8")
        record = work / "docs/status/agent-capabilities.json"
        record.parent.mkdir(parents=True, exist_ok=True)
        record.write_text("273", encoding="utf-8")
        _git(work, "add", "--", str(script), str(header), str(record))
        _git(work, "commit", "-qm", "feat: expose public API")
        _git(work, "push", "-q", "origin", "HEAD:main")
        self.assertEqual(self._drain(_FakeGh())[0], "pr-opened")
        tip = self._tip()
        self.assertEqual(_git(self.origin, "rev-parse", f"{tip}^"), _git(work, "rev-parse", "HEAD"))
        _git(work, "fetch", "-q", "origin", val.BUMP_BRANCH)
        _git(work, "checkout", "-q", "--detach", tip)
        self._check_assignment(work, 0)
        _git(work, "checkout", "-qb", "header", "main")
        header.write_text("void api();\nvoid new_api();\n", encoding="utf-8")
        if fail_assignment:
            (work / "fail-assignment").touch()
            _git(work, "add", "fail-assignment")
        _git(work, "commit", "-qam", "feat: extend public API")
        _git(work, "checkout", "-q", "main")
        _git(work, "merge", "-q", "--no-ff", "header", "-m", "Merge public API change")
        _git(work, "push", "-q", "origin", "HEAD:main")
        _git(work, "merge", "-q", "--no-ff", tip, "-m", "Preview standing bump")
        self._check_assignment(work, 1)
        return work, tip

    def _check_assignment(self, work, expected):
        result = subprocess.run([sys.executable, val.CAPABILITY_SCRIPT, "--require-assigned"],
                                cwd=work, capture_output=True)
        self.assertEqual(result.returncode, expected, result.stderr)

    def test_header_merge_refreshes_assigned_bump_inside_window(self):
        work, tip = self._merge_header_after_cut()
        fake = _FakeGh(open_prs=1, covers=False)
        status, _ = self._drain(fake, coalesce_window=120, now=self._tip_time() + 60)
        self.assertEqual(status, "pr-updated")
        self.assertNotEqual(self._tip(), tip)
        _git(work, "fetch", "-q", "origin", val.BUMP_BRANCH)
        _git(work, "checkout", "-q", "--detach", "FETCH_HEAD")
        self._check_assignment(work, 0)
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "0.2.0")

    def _check_pending_assignment_repairs_dead_head_without_heal(self, **dead):
        work, tip = self._merge_header_after_cut()
        fake = _FakeGh(open_prs=1, covers=False, armed=False, **dead)
        status, _ = self._drain(fake, heal_stale=False, coalesce_window=120,
                                now=self._tip_time() + 60)
        self.assertEqual(status, "pr-updated")
        self.assertNotEqual(self._tip(), tip)
        _git(work, "fetch", "-q", "origin", val.BUMP_BRANCH)
        _git(work, "checkout", "-q", "--detach", "FETCH_HEAD")
        self._check_assignment(work, 0)

    def test_pending_assignment_repairs_ejected_head_without_heal(self):
        self._check_pending_assignment_repairs_dead_head_without_heal(ejected=True)

    def test_pending_assignment_repairs_hold_head_without_heal(self):
        self._check_pending_assignment_repairs_dead_head_without_heal(hold=True)

    def _edit_build_settings(self, work):
        _git(work, "checkout", "-q", "--detach", "origin/main")
        with (work / "CMakeLists.txt").open("a", encoding="utf-8") as out:
            out.write("\n# Unrelated build setting\n")
        _git(work, "commit", "-qam", "fix: update build settings")
        _git(work, "push", "-q", "origin", "HEAD:main")

    def test_assigned_head_survives_unrelated_cmake_edit(self):
        work, _ = self._merge_header_after_cut()
        fake = _FakeGh(open_prs=1, covers=False)
        self.assertEqual(self._drain(fake)[0], "pr-updated")
        assigned = self._tip()
        self._edit_build_settings(work)
        for dead in (False, True):
            fake = _FakeGh(open_prs=1, covers=False, ejected=dead, armed=not dead)
            status, _ = self._drain(fake, coalesce_window=120, now=self._tip_time() + 60)
            self.assertEqual(status, "stale-defer" if dead else "standing-held")
            self.assertEqual(self._tip(), assigned)

    def test_failed_assignment_alone_keeps_tip(self):
        work, tip = self._merge_header_after_cut(fail_assignment=True)
        fake = _FakeGh(open_prs=1, covers=False, body=self._message(tip))
        status, plan = self._drain(fake, coalesce_window=120, now=self._tip_time() + 60)
        self.assertEqual(status, "pending-counters")
        self.assertEqual(self._tip(), tip)
        self.assertEqual(fake.body_writes(), 0)
        with contextlib.chdir(work):
            for flags in ([], ["--json"]):
                with unittest.mock.patch.object(val, "apply_via_pr", return_value=(status, plan)), \
                        contextlib.redirect_stdout(io.StringIO()) as out, \
                        contextlib.redirect_stderr(io.StringIO()) as err:
                    self.assertEqual(val.main(["--push", "--route", "pr", *flags]), 1)
                self.assertIn("pending capability counters", err.getvalue())
                if flags:
                    self.assertEqual(json.loads(out.getvalue())["status"], status)

    def test_unconfirmed_assignment_keeps_unrelated_edit_inside_window(self):
        work, tip = self._merge_header_after_cut()
        self._edit_build_settings(work)
        fake = _FakeGh(open_prs=1, covers=False, body=self._message(tip))
        with unittest.mock.patch.object(val, "_pending_capabilities", side_effect=[True, None]):
            status, _ = self._drain(fake, coalesce_window=120, now=self._tip_time() + 60)
        self.assertEqual(status, "pending-counters")
        self.assertEqual(self._tip(), tip)
        self.assertEqual(fake.body_writes(), 0)

    def test_failed_assignment_release_now_keeps_current_head(self):
        _, tip = self._merge_header_after_cut(fail_assignment=True)
        fake = _FakeGh(open_prs=1, covers=False, body=self._message(tip))
        status, _ = self._drain(fake, release_now=True, now=self._tip_time() + 60)
        self.assertEqual(status, "pending-counters")
        self.assertEqual(self._tip(), tip)

    def test_failed_assignment_allows_changed_release_now(self):
        self._check_failed_assignment_update(major=True, release_now=True)

    def test_pending_counters_reconciles_stale_description(self):
        _, tip = self._merge_header_after_cut(fail_assignment=True)
        fake = _FakeGh(open_prs=1, covers=False, body="stale description")
        status, _ = self._drain(fake, now=self._tip_time() + 60)
        self.assertEqual(status, "pending-counters")
        self.assertEqual(self._tip(), tip)
        self.assertEqual(fake.body_writes(), 1)
        self.assertEqual(val._marker_line(fake.body), val._marker_line(self._message(tip)))

    def test_failed_assignment_allows_level_rise(self):
        self._check_failed_assignment_update(major=True)

    def test_failed_assignment_allows_due_dead_repair(self):
        self._check_failed_assignment_update(dead=True)

    def _check_failed_assignment_update(self, *, major=False, release_now=False, dead=False):
        _, tip = self._merge_header_after_cut(fail_assignment=True)
        if major:
            self._land("major", "core/runtime/src/baz.cpp", "feat: breaking",
                       "Version-Bump: sdk=major")
        fake = _FakeGh(open_prs=1, covers=False, ejected=dead, armed=not dead)
        status, _ = self._drain(fake, heal_stale=dead, release_now=release_now,
                                coalesce_window=120, now=self._tip_time() + (7300 if dead else 60))
        self.assertEqual(status, "pr-updated")
        self.assertNotEqual(self._tip(), tip)
        self.assertEqual(self._branch_cmake_version(val.BUMP_BRANCH), "1.0.0" if major else "0.2.0")

    def test_missing_local_pr_object_waits_while_progressing(self):
        fake = _FakeGh(open_prs=1, covers=False)
        def missing(repo, *args, **kwargs):
            if "headRefOid" in args:
                return subprocess.CompletedProcess(args, 0, stdout=json.dumps({"headRefOid": "f" * 40}))
            return fake(repo, *args, **kwargs)

        self.assertEqual(self._drain(missing)[0], "stale-wait")
        self.assertFalse(PrRouteTest._origin_has_branch(self, val.BUMP_BRANCH))

    def test_real_manifest_status(self):
        root = HERE.parents[1]
        command = [sys.executable, val.CAPABILITY_SCRIPT, "--status"]
        result = subprocess.run(command, cwd=root, capture_output=True, check=True,
                                timeout=val.CAPABILITY_ASSIGN_TIMEOUT_SECS)
        counters = json.loads(result.stdout)
        expected = any(c["state"] == "pending" for c in counters.values())
        with unittest.mock.patch.object(subprocess, "run", return_value=result) as run:
            self.assertIs(val._pending_capabilities(root), expected)
        self.assertEqual(run.call_args.args[0], command)

    def test_incomplete_counter_status_cannot_trigger_refresh(self):
        for status in ({}, {"inventory_version": {"value": 1, "state": "pending"}}):
            reply = subprocess.CompletedProcess([], 0, stdout=json.dumps(status))
            with unittest.mock.patch.object(subprocess, "run", return_value=reply):
                self.assertIsNone(val._pending_capabilities(HERE.parents[1]))

    def test_queued_during_rebuild_keeps_head_and_body(self):
        _, tip = self._merge_header_after_cut()
        fake = _FakeGh(open_prs=1, covers=False)
        with unittest.mock.patch.object(val, "_bump_pr_liveness", side_effect=[
                ("progressing", "pending"), ("queued", "the bump PR is in the merge queue")]):
            self.assertEqual(self._drain(fake)[0], "stale-wait")
        self.assertEqual(self._tip(), tip)
        self.assertFalse(fake.did("api", "--method", "PATCH"))

    def test_dead_or_red_during_rebuild_requires_heal_or_assignment(self):
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        tip = self._tip()
        self._land("major", "core/runtime/src/baz.cpp", "feat: breaking",
                   "Version-Bump: sdk=major")
        for latest in ("dead", "red"):
            fake = _FakeGh(open_prs=1, covers=False, body=self._message(tip))
            with self.subTest(latest=latest), unittest.mock.patch.object(
                    val, "_bump_pr_liveness", side_effect=[("progressing", "pending"),
                                                          (latest, "new failure")]):
                self.assertEqual(self._drain(fake, heal_stale=False, release_now=True)[0],
                                 "stale-defer")
            self.assertEqual(self._tip(), tip)

    def test_queued_covering_head_keeps_its_description(self):
        self.assertEqual(self._drain(_FakeGh())[0], "pr-opened")
        for queued in (True, False):
            fake = _FakeGh(open_prs=1, covers=True, in_queue=queued, body="older text")
            self.assertEqual(self._drain(fake)[0], "pending")
            self.assertEqual(fake.did("api", "--method", "PATCH"), not queued)

    def test_unusable_head_or_failed_ancestry_is_unknown(self):
        head = _git(self.clone, "rev-parse", "HEAD")
        for oid in ("HEAD", head[:12], 123, "f" * len(head)):
            reply = subprocess.CompletedProcess([], 0, stdout=json.dumps({"headRefOid": oid}))
            with self.subTest(oid=oid), unittest.mock.patch.object(val, "_gh", return_value=reply):
                tip = val._bump_pr_oid(self.clone, "1")
                self.assertIsNone(val._bump_pr_covers(self.clone, tip, head))

    def test_a_capability_landing_leaves_a_head_without_an_assignment_held(self) -> None:
        """Control: the same landing cannot doom a bump that assigns no
        capability counter, so the window still spaces its updates."""
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        built = self._tip()
        stamp = self._tip_time()
        self._land("header", "docs/status/agent-capability-surface/headers/pulp/a.hpp.json",
                   "docs: a header record")
        fake = _FakeGh(open_prs=1, covers=False, body=self._message(built))
        status, _ = self._drain(fake, coalesce_window=120, now=stamp + 10 * 60)
        self.assertEqual(status, "stale-wait")
        self.assertEqual(self._tip(), built)
        self.assertEqual(fake.body_writes(), 0)

    def test_a_rebuild_identical_to_the_standing_head_is_not_an_update(self) -> None:
        """Nothing changed since the head was built (same tree, parent, message
        and time): the force push would be a no-op, so it must not be reported
        or edited as an update."""
        moment = 1_800_000_000
        self.assertEqual(self._drain(_FakeGh(open_prs=0), now=moment)[0],
                         "pr-opened")
        built = self._tip()
        fake = _FakeGh(open_prs=1, covers=False, ejected=True, armed=False,
                       body=self._message(built))
        status, _ = self._drain(fake, heal_stale=True, coalesce_window=0,
                                now=moment)
        self.assertEqual(status, "stale-wait")
        self.assertEqual(self._tip(), built)
        self.assertEqual(fake.body_writes(), 0)
        # Control: a later clock reading is a different commit and does update.
        fake = _FakeGh(open_prs=1, covers=False, ejected=True, armed=False)
        status, _ = self._drain(fake, heal_stale=True, coalesce_window=0,
                                now=moment + 60)
        self.assertEqual(status, "pr-updated")
        self.assertNotEqual(self._tip(), built)

    def test_a_queued_standing_pr_is_never_pushed_to(self) -> None:
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        built = self._tip()
        self._land("major", "core/runtime/src/baz.cpp", "feat(core): breaking",
                   "Version-Bump: sdk=major")
        fake = _FakeGh(open_prs=1, covers=False, in_queue=True)
        status, _ = self._drain(fake)
        self.assertEqual(status, "stale-wait")
        self.assertEqual(self._tip(), built)
        self.assertFalse(fake.did("pr", "close"))

    def test_the_standing_prs_own_merge_is_a_noop(self) -> None:
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        self._land("skill", ".claude-plugin/hooks.json", "fix(plugin): tweak",
                   "Version-Bump: plugin=patch")
        self.assertEqual(self._drain(_FakeGh(open_prs=1, covers=False))[0],
                         "pr-updated")
        # The merge queue lands the updated PR as a merge commit.
        land = self.root / "land-merge"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(land)],
                       check=True)
        self._config(land)
        _git(land, "fetch", "-q", "origin", val.BUMP_BRANCH)
        _git(land, "merge", "-q", "--no-ff", "FETCH_HEAD",
             "-m", "Merge pull request from release/version-bump")
        _git(land, "push", "-q", "origin", "HEAD:main")
        _git(self.clone, "push", "-q", "origin", f":{val.BUMP_BRANCH}")
        fake = _FakeGh(open_prs=0)
        status, plan = self._drain(fake)
        self.assertEqual(status, "noop", plan)
        self.assertFalse(fake.did("pr", "create"))

    def test_an_in_place_update_describes_the_new_head(self) -> None:
        """The description names the versions the head assigns. `pr edit`
        fails for the bot's token, so an update that relied on it left the
        description of the first cut while the head assigned a higher level,
        and the reviewer held the correct head against the stale text."""
        fake = _FakeGh(open_prs=0)
        self.assertEqual(self._drain(fake)[0], "pr-opened")
        first = fake.body
        self._land("skill", ".claude-plugin/hooks.json", "fix(plugin): tweak",
                   "Version-Bump: plugin=minor")
        fake = _FakeGh(open_prs=1, covers=False, body=first)
        status, _ = self._drain(fake)
        self.assertEqual(status, "pr-updated")
        head_message = self._message(self._tip())
        self.assertIn("plugin 0.1.0->0.2.0 (minor)", head_message)
        self.assertNotEqual(val._marker_line(first),
                            val._marker_line(head_message))
        self.assertEqual(val._marker_line(fake.body),
                         val._marker_line(head_message))
        self.assertIn("plugin 0.1.0->0.2.0 (minor)", fake.body)

    def test_a_later_drain_repairs_a_stale_description(self) -> None:
        """A description an earlier drain failed to refresh is rewritten by
        the next drain that keeps the head, and left alone once it matches."""
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        built = self._tip()
        marker = val._marker_line(self._message(built))
        stale = f"manually edited release text\n\n{marker}\n"
        fake = _FakeGh(open_prs=1, covers=True, body=stale)
        status, _ = self._drain(fake, heal_stale=True)
        self.assertEqual(status, "pending")
        self.assertEqual(self._tip(), built)
        self.assertEqual(val._marker_line(fake.body),
                         val._marker_line(self._message(built)))
        self.assertEqual(fake.body_writes(), 1)
        again = _FakeGh(open_prs=1, covers=True, body=fake.body)
        self.assertEqual(self._drain(again, heal_stale=True)[0], "pending")
        self.assertEqual(again.body_writes(), 0)

    def test_description_patch_failure_is_a_visible_failed_reconcile(self) -> None:
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        self._land("feature", "core/runtime/src/new.cpp", "feat(core): new")
        fake = _FakeGh(open_prs=1, covers=False, body_patch_rc=1,
                       body_patch_stderr="PATCH refused")
        summary = self.root / "body-patch-summary.md"
        previous = os.environ.get("GITHUB_STEP_SUMMARY")
        os.environ["GITHUB_STEP_SUMMARY"] = str(summary)
        try:
            with contextlib.redirect_stdout(io.StringIO()) as out:
                status, _ = self._drain(fake)
        finally:
            if previous is None:
                os.environ.pop("GITHUB_STEP_SUMMARY", None)
            else:
                os.environ["GITHUB_STEP_SUMMARY"] = previous
        self.assertEqual(status, "body-reconcile-failed")
        self.assertIn("::error title=version-at-land::", out.getvalue())
        self.assertIn("PATCH refused", summary.read_text(encoding="utf-8"))
        patch = next(c for c in fake.calls
                     if c[:3] == ("api", "--method", "PATCH"))
        self.assertTrue(patch[3].endswith("/pulls/1"), patch)

    def test_description_get_failure_is_a_visible_failed_reconcile(self) -> None:
        self.assertEqual(self._drain(_FakeGh(open_prs=0))[0], "pr-opened")
        self._land("feature", "core/runtime/src/new.cpp", "feat(core): new")
        fake = _FakeGh(open_prs=1, covers=True, body_get_rc=1,
                       body_get_stderr="GET refused")
        summary = self.root / "body-get-summary.md"
        previous = os.environ.get("GITHUB_STEP_SUMMARY")
        os.environ["GITHUB_STEP_SUMMARY"] = str(summary)
        try:
            with contextlib.redirect_stdout(io.StringIO()) as out:
                status, _ = self._drain(fake, heal_stale=True)
        finally:
            if previous is None:
                os.environ.pop("GITHUB_STEP_SUMMARY", None)
            else:
                os.environ["GITHUB_STEP_SUMMARY"] = previous
        self.assertEqual(status, "body-reconcile-failed")
        self.assertIn("::error title=version-at-land::", out.getvalue())
        self.assertIn("GET refused", summary.read_text(encoding="utf-8"))
        get = next(c for c in fake.calls
                   if c[:1] == ("api",) and ".body" in c)
        self.assertTrue(get[1].endswith("/pulls/1"), get)


class CoalesceDecisionTest(unittest.TestCase):
    """`coalesce_decision`: a new bump PR is held only while other PRs wait in
    the merge queue AND the last bump landed inside the window, and never when
    a release needs the number or a fact could not be read."""

    def decide(self, **overrides):
        args = dict(other_queue_entries=3, minutes_since_last_bump=30,
                    window_minutes=120, release_now=False)
        args.update(overrides)
        return val.coalesce_decision(**args)

    def test_holds_while_the_queue_is_busy_inside_the_window(self) -> None:
        hold, why = self.decide()
        self.assertTrue(hold)
        self.assertIn("3 other PR(s)", why)

    def test_each_opening_condition_opens_the_bump(self) -> None:
        # Negative controls: change exactly one input of the holding case.
        for name, overrides in (
                ("empty queue", dict(other_queue_entries=0)),
                ("window reached", dict(minutes_since_last_bump=120)),
                ("window passed", dict(minutes_since_last_bump=500)),
                ("release needs the number", dict(release_now=True)),
                ("coalescing off", dict(window_minutes=0))):
            with self.subTest(name):
                hold, why = self.decide(**overrides)
                self.assertFalse(hold, why)

    def test_an_unreadable_fact_never_holds(self) -> None:
        for overrides in (dict(other_queue_entries=None),
                          dict(minutes_since_last_bump=None)):
            with self.subTest(**{k: str(v) for k, v in overrides.items()}):
                self.assertFalse(self.decide(**overrides)[0])

    def test_one_minute_inside_the_window_still_holds(self) -> None:
        self.assertTrue(self.decide(minutes_since_last_bump=119)[0])


class MergeQueueReaderTest(unittest.TestCase):
    """`_other_merge_queue_entries` counts queue entries other than the bump PR
    and reports None for anything it cannot read."""

    def setUp(self) -> None:
        self._orig_gh = val._gh
        self._env = mock_env = dict(os.environ)
        mock_env["GITHUB_REPOSITORY"] = "owner/repo"
        self._patch = unittest.mock.patch.dict(os.environ, mock_env, clear=True)
        self._patch.start()

    def tearDown(self) -> None:
        val._gh = self._orig_gh
        self._patch.stop()

    def answer(self, stdout: str, rc: int = 0) -> None:
        val._gh = lambda repo, *a, check=True: subprocess.CompletedProcess(
            a, rc, stdout=stdout, stderr="")

    @staticmethod
    def queue(*heads: str, total: int | None = None) -> str:
        nodes = [{"pullRequest": {"headRefName": h}} for h in heads]
        return json.dumps({"data": {"repository": {"mergeQueue": {"entries": {
            "totalCount": len(nodes) if total is None else total,
            "nodes": nodes}}}}})

    def test_counts_entries_other_than_the_bump_pr(self) -> None:
        self.answer(self.queue("feature/a", val.BUMP_BRANCH, "fix/b"))
        self.assertEqual(val._other_merge_queue_entries(Path("."), "main"), 2)
        self.answer(self.queue(val.BUMP_BRANCH))
        self.assertEqual(val._other_merge_queue_entries(Path("."), "main"), 0)
        self.answer(self.queue())
        self.assertEqual(val._other_merge_queue_entries(Path("."), "main"), 0)

    def test_entries_beyond_the_first_page_still_count(self) -> None:
        self.answer(self.queue("feature/a", total=140))
        self.assertEqual(val._other_merge_queue_entries(Path("."), "main"), 140)

    def test_an_unreadable_queue_is_none(self) -> None:
        for stdout, rc in (("", 1), ("not json", 0),
                           (json.dumps({"data": {"repository": None}}), 0),
                           (json.dumps({"data": {"repository": {"mergeQueue": None}}}), 0)):
            with self.subTest(stdout=stdout[:30], rc=rc):
                self.answer(stdout, rc)
                self.assertIsNone(val._other_merge_queue_entries(Path("."), "main"))

    def test_no_repository_identity_is_none(self) -> None:
        os.environ.pop("GITHUB_REPOSITORY", None)
        self.answer(self.queue("feature/a"))
        self.assertIsNone(val._other_merge_queue_entries(Path("."), "main"))


class PrRouteCoalesceTest(unittest.TestCase):
    """`apply_via_pr` with coalescing on: a bump landed recently and another
    fix merged after it. While other PRs wait in the queue the drain holds
    the new bump PR; any opening condition opens it as before."""

    setUp = PrRouteTest.setUp
    tearDown = PrRouteTest.tearDown
    _config = staticmethod(PrRouteTest._config)
    _cfg = PrRouteTest._cfg
    _origin_has_branch = PrRouteTest._origin_has_branch

    def _land_bump_then_fix(self) -> int:
        """A bump lands, then a fix carrying intent. Returns the bump's
        committer time, the 'last bump landed' instant the drain measures."""
        land = self.root / "land2"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(land)],
                       check=True)
        self._config(land)
        _git(land, "commit", "-q", "--allow-empty", "-m",
             f"chore: bump versions\n\n{val.APPLIED_MARKER}: prior\n")
        landed = int(_git(land, "log", "-1", "--format=%ct").strip())
        (land / "core/runtime/src/foo.cpp").write_text("int foo(){return 10;}\n", encoding="utf-8")
        _git(land, "add", "--", "core/runtime/src/foo.cpp")
        _git(land, "commit", "-q", "-m",
             "fix(core): later change\n\nVersion-Bump: sdk=patch\n")
        _git(land, "push", "-q", "origin", "HEAD:main")
        return landed

    def drain(self, *, queue: int | None, minutes_after: int, **kw):
        landed = self._land_bump_then_fix()
        fake = _FakeGh(open_prs=kw.pop("open_prs", 0))
        val._gh = fake
        report: dict[str, str] = {}
        status, plan = val.apply_via_pr(
            self.clone, self._cfg(), report=report, coalesce_window=120,
            queue_reader=lambda repo, branch: queue,
            now=landed + minutes_after * 60, **kw)
        return status, plan, fake, report

    def test_holds_the_new_bump_pr_while_the_queue_is_busy(self) -> None:
        status, plan, fake, report = self.drain(queue=4, minutes_after=20)
        self.assertEqual(status, "coalesced")
        self.assertTrue(plan, "the held bump still has intent to apply")
        self.assertIn("4 other PR(s)", report["coalesce"])
        self.assertFalse(fake.did("pr", "create"))
        self.assertFalse(self._origin_has_branch(f"refs/heads/{val.BUMP_BRANCH}"))

    def test_opens_the_bump_pr_when_any_condition_holds(self) -> None:
        # Negative controls for the hold above, one condition at a time.
        for name, kw in (("queue empty", dict(queue=0, minutes_after=20)),
                         ("window over", dict(queue=4, minutes_after=121)),
                         ("queue unreadable", dict(queue=None, minutes_after=20)),
                         ("release now", dict(queue=4, minutes_after=20,
                                              release_now=True))):
            with self.subTest(name):
                self.tearDown()
                self.setUp()
                status, _, fake, _ = self.drain(**kw)
                self.assertEqual(status, "pr-opened")
                self.assertTrue(fake.did("pr", "create"))

    def test_an_open_bump_pr_is_never_held(self) -> None:
        # Coalescing only gates opening a NEW PR; an open one is still re-armed.
        status, _, fake, _ = self.drain(queue=4, minutes_after=20, open_prs=1)
        self.assertEqual(status, "pending")
        self.assertFalse(fake.did("pr", "merge"))

    def test_coalescing_off_by_default_in_the_function(self) -> None:
        self._land_bump_then_fix()
        fake = _FakeGh(open_prs=0)
        val._gh = fake
        status, _ = val.apply_via_pr(self.clone, self._cfg(),
                                     queue_reader=lambda repo, branch: 9)
        self.assertEqual(status, "pr-opened")


class SpacingDecisionTest(unittest.TestCase):
    """`spacing_decision`: a new bump PR waits until the release spacing has
    passed since the last verified bump landed. It fails closed: with no
    verified landing it holds. Only `release_now` or a spacing of 0 opens the
    bump without one."""

    def decide(self, **overrides):
        args = dict(minutes_since_last_bump=30, spacing_minutes=360,
                    release_now=False)
        args.update(overrides)
        return val.spacing_decision(**args)

    def test_holds_inside_the_spacing(self) -> None:
        hold, why = self.decide()
        self.assertTrue(hold)
        self.assertIn("360 min", why)
        self.assertIn("release_now", why)

    def test_one_minute_inside_the_spacing_still_holds(self) -> None:
        self.assertTrue(self.decide(minutes_since_last_bump=359)[0])

    def test_an_unverified_landing_holds(self) -> None:
        # 13843-r1-f1: an unread landing is not a first release.
        hold, why = self.decide(minutes_since_last_bump=None)
        self.assertTrue(hold)
        self.assertIn("no verified release-bot bump", why)

    def test_each_opening_condition_opens_the_bump(self) -> None:
        # Negative controls: change exactly one input of the holding case.
        for name, overrides in (
                ("spacing reached", dict(minutes_since_last_bump=360)),
                ("spacing passed", dict(minutes_since_last_bump=2000)),
                ("release needs the number", dict(release_now=True)),
                ("spacing off", dict(spacing_minutes=0)),
                ("release now without a landing",
                 dict(minutes_since_last_bump=None, release_now=True)),
                ("spacing off without a landing",
                 dict(minutes_since_last_bump=None, spacing_minutes=0))):
            with self.subTest(name):
                hold, why = self.decide(**overrides)
                self.assertFalse(hold, why)

    def test_the_workflow_default_matches_the_script_default(self) -> None:
        wf = (Path(__file__).resolve().parents[2]
              / ".github/workflows/version-at-land.yml").read_text(encoding="utf-8")
        self.assertIn("PULP_RELEASE_MIN_SPACING_MINUTES || "
                      f"'{val.RELEASE_MIN_SPACING_MINUTES}'", wf)

    def test_the_spacing_caps_releases_at_four_a_day(self) -> None:
        self.assertGreaterEqual(val.RELEASE_MIN_SPACING_MINUTES, 6 * 60)


class SpacingValueTest(unittest.TestCase):
    """13843-r1-f3: a spacing that is not a whole, non-negative number of
    minutes is rejected, from the CLI, the environment and the function, and
    never silently turns spacing off."""

    def test_valid_values_parse(self) -> None:
        for text, want in (("0", 0), ("360", 360), (" 1440 ", 1440), (90, 90)):
            with self.subTest(text=text):
                self.assertEqual(val.parse_spacing_minutes(text), want)

    def test_invalid_values_are_rejected(self) -> None:
        for text in ("-1", -1, "abc", "", "1.5", "6h", "+5"):
            with self.subTest(text=text):
                with self.assertRaises(ValueError) as ctx:
                    val.parse_spacing_minutes(text)
                self.assertIn(val.SPACING_ENV, str(ctx.exception))

    def _main_rc(self, argv: list[str], env: str | None) -> tuple[int, str, list[str]]:
        calls: list[str] = []
        prev = os.environ.get(val.SPACING_ENV)
        if env is None:
            os.environ.pop(val.SPACING_ENV, None)
        else:
            os.environ[val.SPACING_ENV] = env
        root_probe, apply_prev = val._repo_root, val.apply_via_pr
        val._repo_root = lambda: calls.append("repo") or HERE.parents[1]

        def fake_apply(*args, **kwargs):
            calls.append(f"apply:{kwargs['release_spacing']}")
            return "noop", []

        val.apply_via_pr = fake_apply
        err = io.StringIO()
        try:
            with contextlib.redirect_stderr(err), \
                    contextlib.redirect_stdout(io.StringIO()):
                try:
                    rc = val.main(["--push", "--route", "pr", "--config",
                                   str(HERE / "versioning.json"), *argv])
                except SystemExit as exc:
                    rc = exc.code
        finally:
            val._repo_root, val.apply_via_pr = root_probe, apply_prev
            if prev is None:
                os.environ.pop(val.SPACING_ENV, None)
            else:
                os.environ[val.SPACING_ENV] = prev
        return rc, err.getvalue(), calls

    def test_a_bad_value_exits_2_before_any_work(self) -> None:
        for argv, env in ((["--release-spacing-minutes", "-1"], None),
                          ([], "-1"), ([], "abc")):
            with self.subTest(argv=argv, env=env):
                rc, err, calls = self._main_rc(argv, env)
                self.assertEqual(rc, 2, err)
                self.assertIn(val.SPACING_ENV, err)
                self.assertEqual(calls, [], "nothing may run on a bad value")

    def test_good_values_reach_the_drain(self) -> None:
        # Negative control for the rejection above.
        for argv, env, want in (([], "0", 0), ([], "360", 360), ([], None, 360),
                                (["--release-spacing-minutes", "45"], "-1", 45)):
            with self.subTest(argv=argv, env=env):
                rc, err, calls = self._main_rc(argv, env)
                self.assertEqual(rc, 0, err)
                self.assertIn(f"apply:{want}", calls)

    def test_the_function_rejects_a_negative_spacing(self) -> None:
        with self.assertRaises(ValueError):
            val.apply_via_pr(Path("/nonexistent"), None, release_spacing=-5)


def _ssh_keygen(directory: Path, name: str) -> tuple[Path, str]:
    key = directory / name
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", name,
                    "-f", str(key)], check=True, capture_output=True)
    return key, (directory / f"{name}.pub").read_text(encoding="utf-8").strip()


class VerifiedBumpLandingTest(unittest.TestCase):
    """13843-r1-f2: the spacing clock starts only at a bump the release bot
    made: signed by a key main pins, the bot as author and committer, the bump
    subject, and a version-file change. Any other marker commit is skipped."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.keys = Path(tempfile.mkdtemp(prefix="pulp-val-keys-"))
        cls.bot_key, cls.bot_pub = _ssh_keygen(cls.keys, "bot")
        cls.other_key, _ = _ssh_keygen(cls.keys, "other")

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.keys, ignore_errors=True)

    def setUp(self) -> None:
        self.repo = Path(tempfile.mkdtemp(prefix="pulp-val-verified-"))
        _git(self.repo, "init", "-q", "-b", "main")
        _git(self.repo, "config", "user.name", "dev")
        _git(self.repo, "config", "user.email", "dev@example.com")
        _git(self.repo, "config", "commit.gpgsign", "false")
        (self.repo / val.RELEASE_BOT_SIGNING_PIN).parent.mkdir(parents=True)
        shutil.copy(HERE / "versioning.json",
                    self.repo / "tools/scripts/versioning.json")
        (self.repo / val.RELEASE_BOT_SIGNING_PIN).write_text(json.dumps(
            {"ssh_signing_keys": [{"public_key": self.bot_pub}]}),
            encoding="utf-8")
        (self.repo / "CMakeLists.txt").write_text(
            "project(Pulp VERSION 0.1.0)\n", encoding="utf-8")
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m", "seed")
        self.cfg = load_config(self.repo / "tools/scripts/versioning.json")
        self.clock = 1_900_000_000
        self.n = 0

    def tearDown(self) -> None:
        shutil.rmtree(self.repo, ignore_errors=True)

    def commit(self, *, key: Path | None, bot: bool = True,
               subject: str = val.BUMP_SUBJECT, bump_version: bool = True) -> int:
        self.n += 1
        self.clock += 600
        if bump_version:
            (self.repo / "CMakeLists.txt").write_text(
                f"project(Pulp VERSION 0.{self.n + 1}.0)\n", encoding="utf-8")
        else:
            (self.repo / f"note{self.n}.txt").write_text("x", encoding="utf-8")
        _git(self.repo, "add", "-A")
        who = ((val.RELEASE_BOT_NAME, val.RELEASE_BOT_EMAIL) if bot
               else ("someone", "someone@example.com"))
        env = dict(os.environ, GIT_AUTHOR_NAME=who[0], GIT_AUTHOR_EMAIL=who[1],
                   GIT_COMMITTER_NAME=who[0], GIT_COMMITTER_EMAIL=who[1],
                   GIT_AUTHOR_DATE=f"{self.clock} +0000",
                   GIT_COMMITTER_DATE=f"{self.clock} +0000")
        sign = (["-c", "gpg.format=ssh", "-c", f"user.signingkey={key}",
                 "commit", "-S"] if key else ["commit"])
        subprocess.run(["git", "-C", str(self.repo), *sign, "-q", "-m",
                        f"{subject}\n\n{val.APPLIED_MARKER}: sdk=0.{self.n}\n"],
                       check=True, capture_output=True, env=env)
        return self.clock

    def landing(self) -> int | None:
        return val.verified_last_bump_landing(self.repo, self.cfg, "HEAD")

    def test_a_signed_release_bot_bump_starts_the_clock(self) -> None:
        when = self.commit(key=self.bot_key)
        self.assertEqual(self.landing(), when)

    def test_markers_that_fail_any_check_are_not_trusted(self) -> None:
        for name, kw in (("unsigned", dict(key=None)),
                         ("an unpinned key", dict(key=self.other_key)),
                         ("not the bot", dict(key=self.bot_key, bot=False)),
                         ("another subject", dict(key=self.bot_key,
                                                  subject="fix: tweak")),
                         ("no version change", dict(key=self.bot_key,
                                                    bump_version=False))):
            with self.subTest(name):
                self.tearDown()
                self.setUp()
                self.commit(**kw)
                self.assertIsNone(self.landing())

    def test_a_newer_forged_marker_is_skipped(self) -> None:
        verified = self.commit(key=self.bot_key)
        self.commit(key=None)             # same text, no signature
        self.commit(key=self.other_key)   # signed, but not by the pinned key
        self.assertEqual(self.landing(), verified)

    def test_no_pin_means_no_verified_landing(self) -> None:
        self.commit(key=self.bot_key)
        _git(self.repo, "rm", "-q", val.RELEASE_BOT_SIGNING_PIN)
        _git(self.repo, "commit", "-q", "-m", "drop the pin")
        self.assertIsNone(self.landing())

    def test_two_failed_bumps_each_keep_an_hour_floor(self) -> None:
        with unittest.mock.patch.object(val, "_release_outcome", return_value=("failed", 0)) as outcome:
            for version in ("v0.2.0", "v0.3.0"):
                landed = self.commit(key=self.bot_key)
                self.assertEqual(val.release_spacing_epoch(
                    self.repo, self.cfg, "HEAD", landed, 360, landed + 3600), (landed + 3600, "failed"))
                outcome.assert_called_with(self.repo, version, landed)
                self.clock += 3600

    def test_failed_release_grace_starts_at_completion(self) -> None:
        landed = self.commit(key=self.bot_key)
        finished = landed + 2 * 3600
        with unittest.mock.patch.object(val, "_release_outcome",
                                        return_value=("failed", finished)):
            self.assertEqual(val.release_spacing_epoch(
                self.repo, self.cfg, "HEAD", landed, 360, landed + 3 * 3600),
                (finished, "failed"))


class FailedReleaseEvidenceTest(ReleaseEvidenceFixture, unittest.TestCase):
    def outcome(self):
        with unittest.mock.patch.object(val, "_gh", side_effect=self.gh):
            return val._release_outcome(Path("."), "v1.2.0", 1798583200)

    def spacing(self):
        landed = 1798583200
        with unittest.mock.patch.object(val, "_verified_last_bump", return_value=("bump", landed)), \
             unittest.mock.patch.object(val, "_current_at_base", side_effect=["1.2.0", "1.1.0"]):
            return val.release_spacing_epoch(Path("."), CONFIG, "HEAD", landed, 360, landed + 3600)

    def test_real_jobs_fallback_and_decision_parity(self):
        import release_reconcile as rr
        fixture = json.loads((HERE / "fixtures" / "release-spacing.json").read_text(encoding="utf-8"))
        self.runs, self.jobs = fixture["runs"], fixture["jobs"]
        landed = int(rr.parse_ts(self.runs[-1]["created_at"]).timestamp())
        finished = max(int(rr.parse_ts(r["updated_at"]).timestamp()) for r in self.runs)
        self.calls = []
        with unittest.mock.patch.object(val, "_gh", side_effect=self.old_gh), \
             unittest.mock.patch.object(rr, "gh_json", side_effect=self.reconcile_read), \
             unittest.mock.patch.object(rr, "fetch_job_log", wraps=rr.fetch_job_log) as fetch:
            for log, expected in ((self.log, "failed"), ("connection reset", "pending")):
                self.log = log
                with unittest.mock.patch.object(rr, "read_pin_file", return_value=""), \
                     unittest.mock.patch.object(rr, "sign_and_release_failures", return_value=()), \
                     unittest.mock.patch.object(rr, "fetch_job_log", return_value=(log, "")):
                    state = rr.collect("example/project", [("v1.327.0", rr.parse_ts(self.runs[-1]["created_at"]))],
                                       rr.parse_ts(self.runs[-1]["created_at"]))[0]
                    action = rr.decide(state, state.created_at, grace_minutes=0,
                                       max_age_hours=72, max_attempts=rr.DEFAULT_MAX_ATTEMPTS).action
                outcome = val._release_outcome(Path("."), "v1.327.0", landed)
                self.assertEqual(outcome[0], expected)
                self.assertEqual(outcome[0] == "failed", action in (rr.CIRCUIT_OPEN, rr.ESCALATE))
                if expected == "failed":
                    self.assertEqual(outcome[1], finished)
                    with unittest.mock.patch.object(val, "_verified_last_bump", return_value=("bump", landed)), \
                         unittest.mock.patch.object(val, "_current_at_base", side_effect=["1.327.0", "1.326.0"]):
                        self.assertEqual(val.release_spacing_epoch(Path("."), CONFIG, "HEAD", landed, 360,
                                         landed + 3600), (min(landed + 21600, max(landed + 3600, finished)), "failed"))
            self.assertTrue(fetch.called)
            self.assertTrue(any("--allow-escape-sequences" in c for c in self.calls))
            for conclusion in ("neutral", "unknown", None):
                self.jobs[str(self.runs[0]["id"])][0]["conclusion"] = conclusion
                self.assertEqual(val._release_outcome(Path("."), "v1.327.0", landed)[0],
                                 "pending" if conclusion == "neutral" else "unverified")
            self.jobs[str(self.runs[0]["id"])][0]["conclusion"] = "success"
            self.bad = "/logs"
            self.assertEqual(val._release_outcome(Path("."), "v1.327.0", landed)[0], "unverified")

    def test_failed_immutable_release_is_final(self):
        self.assertEqual(self.outcome()[0], "failed")

    def test_published_release_keeps_normal_spacing(self):
        self.releases = [[dict(tag_name="v1.2.0", draft=False)]]
        self.assertEqual(self.outcome()[0], "published")
        self.releases[0][0]["draft"] = True
        self.assertEqual(self.outcome()[0], "failed")

    def test_live_unknown_and_successful_runs_never_count_as_failed(self):
        for status, conclusion in (("queued", None), ("waiting", None),
                ("in_progress", None), ("new_state", None), ("completed", "success")):
            with self.subTest(status=status, conclusion=conclusion):
                self.runs = [self.run, dict(self.run, id=2, status=status, conclusion=conclusion)]
                self.assertNotEqual(self.outcome()[0], "failed")
        self.runs = []
        self.assertEqual(self.outcome()[0], "pending")

    def test_transient_failure_and_timeout_keep_retry_path(self):
        self.log = "connection reset"
        self.assertEqual(self.outcome()[0], "pending")
        self.job["steps"][0]["name"] = "Smoke CLI"
        self.annotations = [[dict(message="The action has timed out.")]]
        self.assertEqual(self.outcome()[0], "pending")
        self.job["conclusion"] = "timed_out"
        self.annotations = [[]]
        self.assertEqual(self.outcome()[0], "pending")

    def test_exhausted_dispatches_have_no_retry_due(self):
        import release_reconcile as rr
        self.log = "connection reset"
        self.job["name"] = "Resolve macOS runner v1.2.0"
        self.runs = [dict(self.run, id=i, event="workflow_dispatch",
                         created_at=f"2026-12-29T22:2{i + 6}:50Z")
                     for i in range(1, rr.DEFAULT_MAX_ATTEMPTS + 1)]
        self.jobs = {str(run["id"]): [dict(self.job, id=10 + run["id"])] for run in self.runs}
        self.assertEqual(self.outcome()[0], "failed")
        self.annotations = [[dict(message="The action has timed out.")]]
        self.assertEqual(self.outcome()[0], "pending")

    def test_dispatch_from_main_cannot_hide_a_live_retry(self):
        self.job["name"] = "Resolve macOS runner v1.2.0"
        self.runs.append(dict(self.run, id=2, event="workflow_dispatch",
                              head_branch="main", status="in_progress", conclusion=None))
        self.jobs = {"2": [dict(self.job, id=11)]}
        self.assertEqual(self.outcome()[0], "pending")
        self.jobs["2"][0]["name"] = "Unresolved target"
        self.assertEqual(self.outcome()[0], "unverified")

    def test_unreadable_evidence_fails_closed(self):
        for path in ("releases?", "runs?", "jobs?", "annotations?", "/logs"):
            with self.subTest(path=path):
                self.bad = path
                self.assertEqual(self.outcome()[0], "unverified")
        self.bad = None
        del self.run["status"]
        self.assertEqual(self.outcome()[0], "unverified")

    def test_incomplete_pages_and_malformed_release_are_unknown(self):
        self.releases = []
        self.assertEqual(self.outcome()[0], "unverified")
        self.releases = [[dict(tag_name="v1.2.0", draft="false")]]
        self.assertEqual(self.outcome()[0], "unverified")
        self.releases = [[]]
        self.run["updated_at"] = None
        self.assertEqual(self.outcome()[0], "unverified")
        self.run["updated_at"] = "2026-12-29T23:29:05Z"
        original = self.gh
        def missing_page(repo, *args, **kwargs):
            done = original(repo, *args, **kwargs)
            if any("/runs?" in arg for arg in args):
                pages = json.loads(done.stdout)
                pages[0]["total_count"] += 1
                return subprocess.CompletedProcess(args, 0, json.dumps(pages), "")
            return done
        with unittest.mock.patch.object(val, "_gh", side_effect=missing_page):
            self.assertEqual(val._release_outcome(Path("."), "v1.2.0", 1798583200)[0], "unverified")

    def test_malformed_identifiers_and_attempts_are_unknown(self):
        cases = (
            ("null head branch", lambda: self.run.update(head_branch=None)),
            ("invalid created timestamp", lambda: self.run.update(created_at="later")),
            ("naive created timestamp", lambda: self.run.update(created_at="2026-12-29T22:27:50")),
            ("completion before start", lambda: self.run.update(updated_at="2026-12-29T22:27:00Z")),
            ("start before landing", lambda: self.run.update(created_at="2026-12-29T22:26:00Z")),
            ("string run ID", lambda: self.run.update(id="1")),
            ("boolean run ID", lambda: self.run.update(id=True)),
            ("string run attempt", lambda: self.run.update(run_attempt="1")),
            ("boolean job ID", lambda: self.job.update(id=True)),
            ("string job attempt", lambda: self.job.update(run_attempt="1")),
            ("zero job attempt", lambda: self.job.update(run_attempt=0)),
            ("duplicate run ID", lambda: self.runs.append(
                dict(self.run, created_at="2026-12-29T22:30:00Z"))),
            ("duplicate job ID", lambda: self.jobs.update({"1": [self.job, dict(self.job)]})),
            ("mixed future attempt", lambda: self.jobs.update(
                {"1": [self.job, dict(self.job, id=11, run_attempt=2)]})),
            ("missing current attempt", lambda: self.run.update(run_attempt=2)),
            ("empty jobs", lambda: self.jobs.update({"1": []})),
            ("numeric release tag", lambda: self.releases[0].append(dict(tag_name=123, draft=False))),
            ("duplicate release tag", lambda: self.releases[0].extend(
                [dict(tag_name="v1.2.0", draft=True)] * 2)),
        )
        original_run, original_job = dict(self.run), dict(self.job)
        for name, mutate in cases:
            with self.subTest(name):
                self.run.update(original_run)
                self.job.update(original_job)
                self.runs = [self.run]
                self.jobs = {}
                self.releases = [[]]
                mutate()
                self.assertEqual(self.outcome(), ("unverified", 0))

    def test_dispatch_target_conflict_cannot_count_as_the_tag(self):
        self.runs.append(dict(self.run, id=2, event="workflow_dispatch",
                              status="in_progress", conclusion=None))
        self.jobs = {"1": [self.job], "2": [dict(self.job, id=11)]}
        for branch, target, expected in (
            ("v1.2.0", "v9.9.9", "unverified"),
            ("v9.9.9", "v1.2.0", "unverified"),
            ("v1.2.0", "v1.2.0", "pending"),
            ("v1.2.0", "", "unverified"),
        ):
            with self.subTest(branch=branch, target=target):
                self.runs[1]["head_branch"] = branch
                self.jobs["2"][0]["name"] = f"Resolve macOS runner {target}"
                with unittest.mock.patch.object(val, "_gh", side_effect=self.gh):
                    self.assertEqual(val._release_outcome(Path("."), "v1.2.0", 1798583200),
                                     (expected, 0))
                    self.assertEqual(self.spacing(), (1798583200 + 21600, expected))

    def test_paginated_jobs_and_annotations_keep_the_retry_decision_in_sync(self):
        import release_reconcile as rr
        self.log = "connection reset"
        self.job["steps"][0]["name"] = "Smoke CLI"
        self.jobs = {"1": [dict(self.job, id=1000 + i, name=f"setup {i}", conclusion="success",
                                  steps=[]) for i in range(100)] + [self.job]}
        original = self.gh

        def paged(repo, *args, **kwargs):
            done = original(repo, *args, **kwargs)
            if any("/jobs?" in arg for arg in args):
                done.stdout = json.dumps([dict(total_count=101, jobs=jobs)
                                          for jobs in (self.jobs["1"][:100], self.jobs["1"][100:])])
            return done

        def reconcile_read(args):
            pages = json.loads(paged(None, *args).stdout)
            return pages if "--slurp" in args else pages[0]

        for annotations, action, outcome in (
            ([[]], rr.CIRCUIT_OPEN, "failed"),
            ([[dict(message="Starting job")] * 100,
              [dict(message="The action has timed out.")]], rr.RERUN_TIMED_OUT, "pending"),
        ):
            with self.subTest(action=action):
                self.annotations = annotations
                with unittest.mock.patch.object(val, "_gh", side_effect=paged), \
                     unittest.mock.patch.object(rr, "gh_json", side_effect=reconcile_read), \
                     unittest.mock.patch.object(rr, "fetch_job_log", return_value=(self.log, "")):
                    created = rr.parse_ts(self.run["created_at"])
                    state, = rr.collect("example/project", [("v1.2.0", created)], created)
                    decision = rr.decide(state, created, grace_minutes=0, max_age_hours=72,
                                         max_attempts=rr.DEFAULT_MAX_ATTEMPTS)
                    self.assertEqual(decision.action, action)
                    self.assertEqual(val._release_outcome(Path("."), "v1.2.0", 1798583200)[0],
                                     outcome)

    def test_cancelled_job_uses_annotations_without_reading_a_log(self):
        self.job["conclusion"] = "cancelled"
        self.annotations = [[dict(message="The action has timed out.")]]
        self.bad = "/logs"
        self.assertEqual(self.outcome(), ("pending", 0))

    def test_publication_is_rechecked_after_failure_evidence(self):
        original = self.gh
        for initial, final, expected in (
            ("draft", "published", "unverified"),
            ("draft", "absent", "unverified"),
            ("absent", "draft", "unverified"),
            ("draft", "unreadable", "unverified"),
            ("draft", "draft", "failed"),
            ("absent", "absent", "failed"),
        ):
            with self.subTest(initial=initial, final=final):
                def release_page(state):
                    return [[dict(tag_name="v1.2.0", draft=state == "draft")]] if state in (
                        "draft", "published") else [[]]

                def racing(repo, *args, **kwargs):
                    if any(arg.endswith("/logs") for arg in args):
                        self.releases = release_page(final)
                        self.bad = "/releases?" if final == "unreadable" else None
                    return original(repo, *args, **kwargs)

                with unittest.mock.patch.object(val, "_gh", side_effect=racing):
                    self.releases, self.bad = release_page(initial), None
                    deadline, result = self.spacing()
                    self.assertEqual(result, expected)
                    if expected == "unverified":
                        self.assertEqual(deadline, 1798583200 + 21600)
                    else:
                        self.assertLess(deadline, 1798583200 + 21600)

    def test_retry_starting_during_reads_holds(self):
        original = self.gh
        reads = 0
        def racing(repo, *args, **kwargs):
            nonlocal reads
            if any("/runs?" in arg for arg in args):
                reads += 1
                if reads == 2:
                    self.run["status"] = "queued"
                    self.run["conclusion"] = None
            return original(repo, *args, **kwargs)
        with unittest.mock.patch.object(val, "_gh", side_effect=racing):
            self.assertEqual(val._release_outcome(Path("."), "v1.2.0", 1798583200)[0], "unverified")

    def test_conflicting_run_order_is_unknown(self):
        self.runs.append(dict(self.run, id=2))
        self.assertEqual(self.outcome()[0], "unverified")

    def test_retry_starting_during_failure_evidence_holds(self):
        original = self.gh
        for path in ("/annotations?", "/logs"):
            for new_run in (False, True):
                with self.subTest(path=path, new_run=new_run):
                    self.runs = [dict(self.run)]
                    started = False

                    def racing(repo, *args, **kwargs):
                        nonlocal started
                        if not started and any(path in arg for arg in args):
                            started = True
                            if new_run:
                                self.runs.append(dict(self.run, id=2, status="queued", conclusion=None))
                            else:
                                self.runs[0].update(status="queued", conclusion=None, run_attempt=2)
                        return original(repo, *args, **kwargs)

                    with unittest.mock.patch.object(val, "_gh", side_effect=racing):
                        self.assertEqual(val._release_outcome(Path("."), "v1.2.0", 1798583200),
                                         ("unverified", 0))
                    self.assertTrue(started)

    def test_retry_budget_matches_workflow(self):
        import release_reconcile as rr
        workflow = (HERE.parents[1] / ".github/workflows/release-reconcile.yml").read_text(encoding="utf-8")
        self.assertIn(f"MAX_ATTEMPTS: '{rr.DEFAULT_MAX_ATTEMPTS}'", workflow)


class PrRouteSpacingTest(unittest.TestCase):
    """`apply_via_pr` with release spacing on. On 2026-12-15/16 the merge queue
    was usually empty, so the coalescing window never held and a bump PR (and
    with it a Mac release build) opened after nearly every merge. The spacing
    holds a new bump PR even on an empty queue, and fails closed on any state
    it cannot read (13843-r1-f1)."""

    setUp = PrRouteTest.setUp
    tearDown = PrRouteTest.tearDown
    _config = staticmethod(PrRouteTest._config)
    _cfg = PrRouteTest._cfg
    _origin_has_branch = PrRouteTest._origin_has_branch
    _land_bump_then_fix = PrRouteCoalesceTest._land_bump_then_fix
    _land_plugin_patch = PrRouteTest._land_plugin_patch

    # Each fixture clones repositories, and this suite runs close to its
    # ctest timeout on a loaded host, so the held drains share one fixture: a
    # held drain pushes nothing, so the next drain sees the same state. The
    # fixture's bump is unsigned, so the verified landing is injected here;
    # VerifiedBumpLandingTest covers the verification itself.

    def _drain(self, landed: int | None, *, queue: int | None,
               minutes_after: int, fake: "_FakeGh | None" = None, **kw):
        fake = fake or _FakeGh(open_prs=0)
        val._gh = fake
        report: dict[str, str] = {}
        kw.setdefault("release_spacing", 360)
        kw.setdefault("landing_reader", lambda repo, config, head: landed)
        clock = (landed if landed is not None else int(time.time()))  # clock-ok: a fixed drain clock for an unknown landing
        status, plan = val.apply_via_pr(
            self.clone, self._cfg(), report=report, coalesce_window=120,
            queue_reader=lambda repo, branch: queue,
            now=clock + minutes_after * 60, **kw)
        return status, plan, fake, report

    def test_holds_inside_the_spacing_until_it_passes(self) -> None:
        landed = self._land_bump_then_fix()
        # An empty queue no longer opens the bump inside the spacing.
        status, plan, fake, report = self._drain(landed, queue=0,
                                                 minutes_after=150)
        self.assertEqual(status, "spaced")
        self.assertTrue(plan, "the held bump still has intent to apply")
        self.assertIn("150 min ago", report["spacing"])
        self.assertFalse(fake.did("pr", "create"))
        self.assertFalse(self._origin_has_branch(f"refs/heads/{val.BUMP_BRANCH}"))
        # An unreadable queue does not release it early either.
        self.assertEqual(self._drain(landed, queue=None, minutes_after=30)[0],
                         "spaced")
        # One minute short still holds; reaching the spacing opens it.
        self.assertEqual(self._drain(landed, queue=4, minutes_after=359)[0],
                         "spaced")
        status, _, fake, _ = self._drain(landed, queue=0, minutes_after=360)
        self.assertEqual(status, "pr-opened")
        self.assertTrue(fake.did("pr", "create"))

    def test_indeterminate_state_fails_closed(self) -> None:
        landed = self._land_bump_then_fix()
        # The verified landing cannot be read: hold, red.
        status, _, fake, report = self._drain(None, queue=0, minutes_after=30)
        self.assertEqual(status, "spacing-unverified")
        self.assertIn("no verified release-bot bump", report["spacing"])
        self.assertFalse(fake.did("pr", "create"))
        # The open-PR lookup fails: hold, red.
        status, _, fake, report = self._drain(
            landed, queue=0, minutes_after=400, fake=_FakeGh(list_rc=1))
        self.assertEqual(status, "spacing-unverified")
        self.assertIn("lookup failed", report["spacing"])
        self.assertFalse(fake.did("pr", "create"))
        self.assertFalse(self._origin_has_branch(f"refs/heads/{val.BUMP_BRANCH}"))
        # Main moves between the fetch and the lookup (a bump landing): hold.
        fake = _FakeGh(open_prs=0)
        inner = fake.__call__

        def advancing(repo, *args, check=True):
            if tuple(args[:2]) == ("pr", "list"):
                mover = self.root / "mover"
                if not mover.exists():
                    subprocess.run(["git", "clone", "-q", str(self.origin),
                                    str(mover)], check=True)
                    self._config(mover)
                _git(mover, "commit", "-q", "--allow-empty", "-m", "landed")
                _git(mover, "push", "-q", "origin", "HEAD:main")
            return inner(repo, *args, check=check)

        val._gh = advancing
        report: dict[str, str] = {}
        status, _ = val.apply_via_pr(
            self.clone, self._cfg(), report=report, release_spacing=360,
            landing_reader=lambda repo, config, head: landed,
            now=landed + 400 * 60)
        self.assertEqual(status, "spaced")
        self.assertIn("main moved", report["spacing"])
        self.assertFalse(fake.did("pr", "create"))
        # Control: the same past-spacing drain with a still main opens.
        status, _, fake, _ = self._drain(landed, queue=0, minutes_after=400)
        self.assertEqual(status, "pr-opened")

    def test_negative_control_the_old_rule_opens_on_an_empty_queue(self) -> None:
        # Spacing off reproduces the behavior this change replaces: an empty
        # queue opened the bump PR at once, inside the coalescing window, even
        # with no verified landing.
        self._land_bump_then_fix()
        status, _, fake, _ = self._drain(None, queue=0, minutes_after=30,
                                         release_spacing=0)
        self.assertEqual(status, "pr-opened")
        self.assertTrue(fake.did("pr", "create"))

    def test_release_now_opens_inside_the_spacing(self) -> None:
        self._land_bump_then_fix()
        status, _, fake, _ = self._drain(None, queue=0, minutes_after=30,
                                         release_now=True)
        self.assertEqual(status, "pr-opened")
        self.assertTrue(fake.did("pr", "create"))

    def test_release_evidence_only_shortens_spacing(self) -> None:
        landed = self._land_bump_then_fix()
        with unittest.mock.patch.object(val, "_verified_last_bump", return_value=("bump", landed)), \
             unittest.mock.patch.object(val, "_current_at_base", side_effect=lambda sha, sdk: "1.2.0" if sha == "bump" else "1.1.0"), \
             unittest.mock.patch.object(val, "_release_outcome") as evidence:
            for state in ("published", "pending", "unverified", "failed"):
                evidence.return_value = (state, landed + 3600)
                for minute in (59, 60, 359, 360, 400):
                    with self.subTest(state=state, minute=minute):
                        evidence.reset_mock()
                        result = self._drain(landed, queue=0, minutes_after=minute,
                                             spacing_reader=val.release_spacing_epoch)
                        opens = minute >= 360 or (state == "failed" and minute >= 60)
                        self.assertEqual(result[0], "pr-opened" if opens else "spaced")
                        self.assertEqual(result[2].did("pr", "create"), opens)
                        self.assertEqual(evidence.call_count, int(60 <= minute < 360))
                        if 60 <= minute < 360:
                            self.assertIn(state, result[3]["spacing"])

    def test_plugin_only_and_unreadable_sdk_keep_normal_spacing(self) -> None:
        landed = self._land_bump_then_fix()
        deadline = landed + 360 * 60
        now = landed + 150 * 60
        config = self._cfg()
        no_sdk = replace(config, surfaces=[s for s in config.surfaces if s.name != "sdk"])
        with unittest.mock.patch.object(val, "_verified_last_bump", return_value=("bump", landed)), \
             unittest.mock.patch.object(val, "_current_at_base") as current, \
             unittest.mock.patch.object(val, "_release_outcome",
                                        return_value=("failed", landed + 3600)) as evidence:
            for cfg, versions, reason in (
                (config, ("1.2.0", "1.2.0"), "plugin-only"),
                (no_sdk, (), "unverified"),
                (config, (None, "1.2.0"), "unverified"),
                (config, ("1.2.0", None), "unverified"),
            ):
                with self.subTest(versions=versions, reason=reason):
                    current.reset_mock(side_effect=True)
                    current.side_effect = versions
                    evidence.reset_mock()
                    self.assertEqual(val.release_spacing_epoch(
                        self.clone, cfg, "HEAD", landed, 360, now), (deadline, reason))
                    evidence.assert_not_called()
                    self.assertEqual(current.call_count, len(versions))

            current.side_effect = lambda sha, sdk: "1.2.0"
            status, _, fake, report = self._drain(
                landed, queue=0, minutes_after=150,
                spacing_reader=val.release_spacing_epoch)
            self.assertEqual(status, "spaced")
            self.assertIn("plugin-only", report["spacing"])
            self.assertFalse(fake.did("pr", "create"))
            evidence.assert_not_called()

    def test_a_due_plugin_patch_waits_out_the_spacing(self) -> None:
        val._gh = _FakeGh(open_prs=0)
        self.assertEqual(val.apply_via_pr(self.clone, self._cfg())[0], "pr-opened")
        subprocess.run(["git", "-C", str(self.origin), "update-ref",
                        "refs/heads/main", val.BUMP_BRANCH], check=True)
        self._land_plugin_patch(age_seconds=25 * 3600)  # past 24 h and the cutoff
        fake = _FakeGh(open_prs=0)
        val._gh = fake
        now = int(time.time())  # clock-ok: the landing is injected relative to the same clock
        status, _ = val.apply_via_pr(self.clone, self._cfg(),
                                     release_spacing=360, now=now,
                                     landing_reader=lambda r, c, h: now - 60,
                                     queue_reader=lambda repo, branch: 0)
        self.assertEqual(status, "spaced")
        self.assertFalse(fake.did("pr", "create"))

    def _cli(self, spacing: str, landed: int) -> tuple[int, str]:
        """13843-r1-f5: the CLI path the workflow runs, with the workflow's
        environment value and the real `apply_via_pr`."""
        prev = {k: os.environ.get(k) for k in (val.SPACING_ENV,
                                                "PULP_BUMP_RELEASE_NOW",
                                                "PULP_BUMP_COALESCE_MINUTES",
                                                "GITHUB_STEP_SUMMARY")}
        os.environ[val.SPACING_ENV] = spacing
        os.environ["PULP_BUMP_COALESCE_MINUTES"] = "0"
        os.environ.pop("PULP_BUMP_RELEASE_NOW", None)
        os.environ["GITHUB_STEP_SUMMARY"] = str(self.root / "summary.md")
        root_probe, reader = val._repo_root, val.verified_last_bump_landing
        val._repo_root = lambda: self.clone
        val.verified_last_bump_landing = lambda repo, config, head: landed
        out = io.StringIO()
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                rc = val.main(["--push", "--route", "pr", "--config",
                               str(HERE / "versioning.json")])
        finally:
            val._repo_root, val.verified_last_bump_landing = root_probe, reader
            for k, v in prev.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v
        return rc, out.getvalue()

    def test_the_cli_spaces_with_the_workflow_value(self) -> None:
        self._land_bump_then_fix()
        fake = _FakeGh(open_prs=0)
        val._gh = fake
        recent = int(time.time()) - 30 * 60  # clock-ok: the CLI reads the wall clock
        rc, out = self._cli("360", recent)
        self.assertEqual(rc, 0, out)
        self.assertIn("holding the bump PR to space releases", out)
        self.assertFalse(fake.did("pr", "create"))
        self.assertFalse(self._origin_has_branch(f"refs/heads/{val.BUMP_BRANCH}"))
        # Control: the workflow value 0 turns spacing off and the same CLI
        # run opens the bump PR.
        rc, out = self._cli("0", recent)
        self.assertEqual(rc, 0, out)
        self.assertTrue(fake.did("pr", "create"))
        self.assertTrue(self._origin_has_branch(f"refs/heads/{val.BUMP_BRANCH}"))


class BumpPrLivenessTest(unittest.TestCase):
    """`_bump_pr_liveness` against realistic GraphQL payloads for the
    merge-queue ejection history."""

    def setUp(self) -> None:
        self._orig_gh = val._gh

    def tearDown(self) -> None:
        val._gh = self._orig_gh

    def _liveness(self, timeline, *, rc: int = 0):
        pr = {"state": "OPEN", "isDraft": False, "isInMergeQueue": False,
              "autoMergeRequest": {"enabledAt": "2026-10-06T10:00:00Z"},
              "commits": {"nodes": [{"commit": {"statusCheckRollup": None}}]}}
        if timeline is not _MISSING:
            pr["timelineItems"] = timeline
        out = json.dumps({"data": {"repository": {"pullRequest": pr}}})
        val._gh = lambda repo, *a, check=True: subprocess.CompletedProcess(
            a, rc, stdout=out if rc == 0 else "", stderr="")
        return val._bump_pr_liveness(Path("."), "1")

    def test_never_queued_pr_is_not_ejected(self) -> None:
        state, reason = self._liveness(
            {"totalCount": 8, "filteredCount": 0, "nodes": []})
        self.assertEqual(state, "progressing", reason)

    def test_dequeued_pr_is_ejected(self) -> None:
        state, reason = self._liveness(
            {"totalCount": 17, "filteredCount": 1,
             "nodes": [{"__typename": "RemovedFromMergeQueueEvent"}]})
        self.assertEqual(state, "dead")
        self.assertIn("ejected", reason)

    def test_failed_required_check_is_red_ahead_of_other_dead_ends(self) -> None:
        for conclusion in ("FAILURE", "CANCELLED", "TIMED_OUT"):
            with self.subTest(conclusion=conclusion):
                self._assert_red(conclusion)

    def _assert_red(self, conclusion: str) -> None:
        pr = {"state": "OPEN", "isDraft": False, "isInMergeQueue": False,
              "autoMergeRequest": None,
              "timelineItems": _ejection_timeline(True),
              "commits": {"nodes": [{"commit": {"statusCheckRollup": {
                  "contexts": {"pageInfo": {"hasNextPage": False},
                               "nodes": [_check("macos", conclusion)]}}}}]}}
        out = json.dumps({"data": {"repository": {"pullRequest": pr}}})
        val._gh = lambda repo, *a, check=True: subprocess.CompletedProcess(
            a, 0, stdout=out, stderr="")
        state, reason = val._bump_pr_liveness(Path("."), "1")
        self.assertEqual(state, "red")
        self.assertIn("macos", reason)

    def _unarmed(self, hold, *, ejected=False, checks=None):
        pr = {"state": "OPEN", "isDraft": False, "isInMergeQueue": False,
              "autoMergeRequest": None,
              "timelineItems": _ejection_timeline(ejected),
              "commits": {"nodes": [{"commit": {"statusCheckRollup": {
                  "contexts": {"pageInfo": {"hasNextPage": False},
                               "nodes": checks or [_check("macos", None)]}}}}]}}
        out = json.dumps({"data": {"repository": {"pullRequest": pr}}})
        val._gh = lambda repo, *a, check=True: subprocess.CompletedProcess(
            a, 0, stdout=out, stderr="")
        orig = val._head_hold
        val._head_hold = lambda repo, n: hold
        self.addCleanup(setattr, val, "_head_hold", orig)
        return val._bump_pr_liveness(Path("."), "1")

    def test_unarmed_unreviewed_pr_is_live(self) -> None:
        state, _ = self._unarmed(False)
        self.assertEqual(state, "progressing")

    def test_unarmed_held_pr_is_dead(self) -> None:
        state, reason = self._unarmed(True)
        self.assertEqual(state, "dead")
        self.assertIn("HOLD", reason)

    def test_unreadable_hold_state_is_live(self) -> None:
        state, _ = self._unarmed(None)
        self.assertEqual(state, "progressing")

    def test_unarmed_ejected_pr_is_dead(self) -> None:
        state, reason = self._unarmed(False, ejected=True)
        self.assertEqual(state, "dead")
        self.assertIn("ejected", reason)

    def test_unarmed_failed_check_is_red(self) -> None:
        state, _ = self._unarmed(False, checks=[_check("macos", "FAILURE")])
        self.assertEqual(state, "red")

    HEAD = "a" * 40
    OLD = "b" * 40

    def _hold_for(self, comments, *, rc=0, head=None):
        stamp = "\n<!-- session: m3/abc agent: pulp-review -->\n"
        out = json.dumps({"headRefOid": head or self.HEAD, "comments": [
            {"author": {"login": "shipyard-local"},
             "body": b.replace("verdict:", stamp + "verdict:", 1)}
            for b in comments]})
        val._gh = lambda repo, *a, check=True: subprocess.CompletedProcess(
            a, rc, stdout=out if rc == 0 else "", stderr="")
        return val._head_hold(Path("."), "1")

    def _raw(self, login, body):
        out = json.dumps({"headRefOid": self.HEAD, "comments": [
            {"author": {"login": login}, "body": body}]})
        val._gh = lambda repo, *a, check=True: subprocess.CompletedProcess(
            a, 0, stdout=out, stderr="")
        return val._head_hold(Path("."), "1")

    def test_hold_from_a_foreign_login_is_ignored(self) -> None:
        body = ("x\n<!-- session: m3/abc agent: pulp-review -->\n"
                f"verdict: HOLD head:{self.HEAD}")
        self.assertFalse(self._raw("some-outsider", body))

    def test_hold_from_the_app_without_the_stamp_is_ignored(self) -> None:
        self.assertFalse(self._raw("shipyard-local",
                                   f"verdict: HOLD head:{self.HEAD}"))

    def test_stamped_hold_from_the_app_is_a_hold(self) -> None:
        body = ("x\n<!-- session: m3/abc agent: pulp-review -->\n"
                f"verdict: HOLD head:{self.HEAD}")
        for login in ("shipyard-local", "shipyard-local[bot]"):
            self.assertTrue(self._raw(login, body))

    def test_hold_at_current_head_is_a_hold(self) -> None:
        self.assertTrue(self._hold_for(
            [f"findings\n\nverdict: HOLD head:{self.HEAD}"]))

    def test_hold_on_older_head_leaves_current_head_live(self) -> None:
        self.assertFalse(self._hold_for(
            [f"findings\n\nverdict: HOLD head:{self.OLD}"]))

    def test_sha256_head_rejects_a_forty_char_prefix(self) -> None:
        full_head = "a" * 64
        self.assertTrue(self._hold_for(
            [f"findings\n\nverdict: HOLD head:{full_head}"], head=full_head))
        self.assertFalse(self._hold_for(
            [f"findings\n\nverdict: HOLD head:{full_head[:40]}"], head=full_head))
        for length in range(41, 64):
            with self.subTest(length=length):
                self.assertFalse(self._hold_for(
                    [f"findings\n\nverdict: HOLD head:{full_head[:length]}"], head=full_head))

    def test_malformed_head_is_unreadable_not_unheld(self) -> None:
        # 13441-r7-f7: a malformed head cannot be matched by any verdict, so
        # it must read as unknown (None) rather than as an unheld head.
        for head in ("g" * 64, "z" * 40, "a" * 63 + "-", "a" * 41, "a" * 39):
            with self.subTest(head=head):
                self.assertIsNone(self._hold_for(
                    [f"findings\n\nverdict: HOLD head:{head}"], head=head))
        self.assertTrue(self._hold_for(
            [f"findings\n\nverdict: HOLD head:{'c' * 64}"], head="C" * 64))

    def test_later_approval_at_current_head_clears_a_hold(self) -> None:
        self.assertFalse(self._hold_for(
            [f"verdict: HOLD head:{self.HEAD}",
             f"ok\n\nverdict: APPROVE head:{self.HEAD}"]))

    def test_hold_text_not_on_the_last_line_is_ignored(self) -> None:
        self.assertFalse(self._hold_for(
            [f"verdict: HOLD head:{self.HEAD}\nmore prose after it"]))

    def test_unreadable_comments_give_unknown(self) -> None:
        self.assertIsNone(self._hold_for([], rc=1))
        self.assertIsNone(self._hold_for([], head="short"))

    def test_unknown_or_errored_history_fails_closed(self) -> None:
        for timeline in (_MISSING, None, {"totalCount": 8},
                         {"nodes": None}, {"nodes": [{}]}, {"nodes": ["x"]}):
            with self.subTest(timeline=timeline):
                state, _ = self._liveness(timeline)
                self.assertIsNone(state)
        state, _ = self._liveness({"nodes": []}, rc=1)
        self.assertIsNone(state)


_MISSING = object()


WORKFLOW = HERE.parent.parent / ".github" / "workflows" / "version-at-land.yml"


def _folded(text: str, key: str, until: str) -> str:
    """The folded (`>-`) scalar after `key` in the workflow, as one line."""
    block = text.split(f"{key} >-\n", 1)[1].split(until, 1)[0]
    joined = " ".join(line.strip() for line in block.splitlines()
                      if line.strip() and not line.strip().startswith("#"))
    return joined.removeprefix("${{").removesuffix("}}").strip()


def _evaluate(expr: str, ctx: dict) -> object:
    """Evaluate the GitHub expression subset the workflow uses: string
    literals, dotted context paths, `==`, `!=`, `&&`, `||`, parentheses and
    `format()`. `&&` / `||` return an operand, as GitHub's do and Python's
    `and` / `or` do; a missing context path is null."""
    import re
    tokens = re.findall(r"'[^']*'|&&|\|\||==|!=|[()]|,|[A-Za-z_][\w.-]*", expr)
    if "".join(tokens) != re.sub(r"\s+", "", expr):
        raise ValueError(f"unsupported expression syntax: {expr}")
    out = []
    for tok in tokens:
        if tok == "&&":
            out.append(" and ")
        elif tok == "||":
            out.append(" or ")
        elif tok == "format":
            out.append("_fmt")
        elif tok[0].isalpha() or tok[0] == "_":
            out.append(f"_ctx({tok!r})")
        else:
            out.append(tok)

    def _ctx(path: str) -> object:
        return ctx.get(path)

    def _fmt(template: str, *args: object) -> str:
        for i, a in enumerate(args):
            template = template.replace("{%d}" % i, str(a))
        return template
    return eval("".join(out), {"__builtins__": {}},
                {"_ctx": _ctx, "_fmt": _fmt})


class WorkflowConcurrencyTest(unittest.TestCase):
    """Only an event whose drain job runs may join the PR-route serial group.

    A concurrency group keeps ONE pending run and a new arrival cancels it, so
    every run that enters the group and then skips its job can cancel a pending
    push drain: after the heal events were added, 10 push drains were cancelled
    in 3.9 days by `pull_request: dequeued` for unrelated PRs and by green
    bump-branch `workflow_run` completions."""

    REPO = "Generous-Corp/pulp"
    BUMP = "release/version-bump"

    def setUp(self) -> None:
        text = WORKFLOW.read_text(encoding="utf-8")
        self.group = _folded(text, "group:", "cancel-in-progress")
        self.job_if = _folded(text, "    if:", "    runs-on:")

    def _events(self):
        base = {"github.repository": self.REPO, "github.run_id": "4242",
                "vars.PULP_PRIMARY_REPO": self.REPO}
        yield "push", {**base, "github.event_name": "push"}
        yield "dispatch", {**base, "github.event_name": "workflow_dispatch"}
        yield "schedule", {**base, "github.event_name": "schedule"}
        yield "schedule-fork", {**base, "github.event_name": "schedule",
                                "github.repository": "someone/pulp"}
        for ref, repo in ((self.BUMP, self.REPO), (self.BUMP, "fork/pulp"),
                          ("feature/x", self.REPO)):
            yield f"dequeued {ref} {repo}", {
                **base, "github.event_name": "pull_request",
                "github.event.pull_request.head.ref": ref,
                "github.event.pull_request.head.repo.full_name": repo}
        for conclusion in ("success", "skipped", "neutral", "failure",
                           "cancelled", "timed_out"):
            for repo in (self.REPO, "fork/pulp"):
                yield f"workflow_run {conclusion} {repo}", {
                    **base, "github.event_name": "workflow_run",
                    "github.event.workflow_run.conclusion": conclusion,
                    "github.event.workflow_run.head_repository.full_name": repo}

    def test_serial_group_holds_exactly_the_runs_whose_job_runs(self) -> None:
        for route in ("pr", ""):
            for name, ctx in self._events():
                ctx = {**ctx, "vars.PULP_BUMP_ROUTE": route}
                with self.subTest(route=route, event=name):
                    runs = bool(_evaluate(self.job_if, ctx))
                    group = _evaluate(self.group, ctx)
                    if route == "pr":
                        self.assertEqual(group == "version-at-land-serial",
                                         runs, group)
                    if not runs:
                        # A skipped run must never share a group with anything.
                        self.assertIn("4242", group)

    def test_drain_triggers_keep_their_groups(self) -> None:
        cases = {("pr", "push"): "version-at-land-serial",
                 ("pr", "dispatch"): "version-at-land-serial",
                 ("pr", "schedule"): "version-at-land-serial",
                 ("", "push"): "version-at-land-push",
                 ("", "schedule"): "version-at-land-schedule",
                 ("", "dispatch"): "version-at-land-workflow_dispatch"}
        events = dict(self._events())
        for (route, name), expected in cases.items():
            with self.subTest(route=route, event=name):
                ctx = {**events[name], "vars.PULP_BUMP_ROUTE": route}
                self.assertEqual(_evaluate(self.group, ctx), expected)
                self.assertTrue(_evaluate(self.job_if, ctx))

    def test_heal_events_that_run_share_the_serial_group(self) -> None:
        events = dict(self._events())
        for name in (f"dequeued {self.BUMP} {self.REPO}",
                     f"workflow_run failure {self.REPO}",
                     f"workflow_run cancelled {self.REPO}"):
            with self.subTest(event=name):
                ctx = {**events[name], "vars.PULP_BUMP_ROUTE": "pr"}
                self.assertTrue(_evaluate(self.job_if, ctx))
                self.assertEqual(_evaluate(self.group, ctx),
                                 "version-at-land-serial")


class RefreshDerivedTest(unittest.TestCase):
    """`_write_plan` must refresh files that embed a version it writes.

    A derived inventory left stale by the bump the bot itself produced fails
    the freeze gate on the bump commit, so the bump cannot merge and releases
    stop by default rather than on purpose.
    """

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self._tmp.name).resolve()
        self._cwd = os.getcwd()
        self.r = RangeRepo(self.repo)
        os.chdir(self.repo)
        self.derived = self.repo / "docs/status/pulp-tooling-disposition.json"
        self.derived.parent.mkdir(parents=True, exist_ok=True)
        self.derived.write_text('{"version": "STALE"}\n')
        self.r.commit("seed derived inventory")

    def tearDown(self):
        os.chdir(self._cwd)
        self._tmp.cleanup()

    def _install_regenerator(self, body: str) -> None:
        """Stand in for pulp_tooling_disposition.py, so the test pins the
        contract (`_write_plan` runs it and reports what moved) rather than the
        real inventory's content."""
        script = self.repo / "tools/scripts/pulp_tooling_disposition.py"
        script.parent.mkdir(parents=True, exist_ok=True)
        script.write_text(body)
        self.r.commit("install stub regenerator")

    def _install_ledger_regenerator(self, body: str) -> None:
        """Stand in for gpu_handoff_provenance.py, whose real run needs a full
        pinned-path inventory and a git log per row."""
        script = self.repo / "tools/scripts/gpu_handoff_provenance.py"
        script.parent.mkdir(parents=True, exist_ok=True)
        script.write_text(body)
        self.r.commit("install stub ledger regenerator")

    def test_refreshes_derived_file_when_a_version_moves(self):
        self._install_regenerator(
            "import pathlib\n"
            "p = pathlib.Path('docs/status/pulp-tooling-disposition.json')\n"
            "p.write_text('{\"version\": \"REGENERATED\"}\\n')\n"
        )
        plan = [val.Assignment(surface="plugin", level="patch",
                               current="0.5.0", assigned="0.5.1")]
        edited = val._write_plan(self.repo, CONFIG, plan)
        self.assertIn("docs/status/pulp-tooling-disposition.json", edited,
                      "a regenerated derived file must be reported as edited, "
                      "or the bump commit will not include it")
        self.assertIn("REGENERATED", self.derived.read_text())

    def test_no_version_moved_means_no_regeneration(self):
        # Regenerating on a no-op plan would sweep unrelated working-tree drift
        # into a bump commit.
        self._install_regenerator(
            "import pathlib\n"
            "pathlib.Path('docs/status/pulp-tooling-disposition.json')"
            ".write_text('{\"version\": \"SHOULD-NOT-RUN\"}\\n')\n"
        )
        edited = val._write_plan(self.repo, CONFIG, [])
        self.assertEqual(edited, [])
        self.assertNotIn("SHOULD-NOT-RUN", self.derived.read_text())

    def test_unchanged_derived_file_is_not_reported_as_edited(self):
        # The real regenerator is idempotent, so an unchanged file is the norm
        # and must not show up as an edit.
        self._install_regenerator("pass\n")
        plan = [val.Assignment(surface="plugin", level="patch",
                               current="0.5.0", assigned="0.5.1")]
        edited = val._write_plan(self.repo, CONFIG, plan)
        self.assertNotIn("docs/status/pulp-tooling-disposition.json", edited)

    def test_refreshes_the_gpu_ledger_pair_when_a_version_moves(self):
        # The ledger and its receipt are one regenerator writing two files, so
        # both must land in the bump commit; reporting only the first would
        # commit a ledger whose receipt still names the previous bytes.
        ledger = self.repo / "docs/status/gpu-vellum-handoff.yaml"
        receipt = self.repo / "docs/validation/gpu-handoff-provenance/receipt.json"
        for f in (ledger, receipt):
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_text("STALE\n")
        self._install_regenerator("pass\n")
        self._install_ledger_regenerator(
            "import pathlib\n"
            "pathlib.Path('docs/status/gpu-vellum-handoff.yaml')"
            ".write_text('REPINNED\\n')\n"
            "pathlib.Path('docs/validation/gpu-handoff-provenance/receipt.json')"
            ".write_text('REPINNED\\n')\n"
        )
        plan = [val.Assignment(surface="plugin", level="patch",
                               current="0.5.0", assigned="0.5.1")]
        edited = val._write_plan(self.repo, CONFIG, plan)
        self.assertIn("docs/status/gpu-vellum-handoff.yaml", edited)
        self.assertIn("docs/validation/gpu-handoff-provenance/receipt.json",
                      edited)
        self.assertIn("REPINNED", ledger.read_text())
        self.assertIn("REPINNED", receipt.read_text())

    # ── receipt churn ──────────────────────────────────────────────────────
    #
    # `write --receipt` restamps `source_commit` unconditionally, so on a bump
    # that re-pins nothing it produces a receipt-only diff claiming a re-pin
    # that did not happen. At ~4 bumps a day that diff is also what makes the
    # bot's bump PR go DIRTY against any open PR touching the receipt — the
    # collision moving the re-pin onto the bump was meant to end.

    def _seed_bound_pair(self, ledger_text: str = "LEDGER\n") -> tuple[Path, Path]:
        """A committed ledger and a receipt that binds it, as main carries them."""
        ledger = self.repo / "docs/status/gpu-vellum-handoff.yaml"
        receipt = self.repo / "docs/validation/gpu-handoff-provenance/receipt.json"
        for f in (ledger, receipt):
            f.parent.mkdir(parents=True, exist_ok=True)
        ledger.write_text(ledger_text)
        receipt.write_text(json.dumps({
            "handoff_sha256": hashlib.sha256(ledger_text.encode()).hexdigest(),
            "source_commit": "0" * 40,
        }, indent=2) + "\n", encoding="utf-8")
        self.r.commit("seed a bound ledger pair")
        return ledger, receipt

    def _install_restamping_regenerator(self, ledger_text: str | None = None) -> None:
        """A stub that restamps `source_commit`, as the real `write --receipt`
        does — optionally moving the ledger too."""
        body = (
            "import hashlib, json, pathlib\n"
            "r = pathlib.Path('docs/validation/gpu-handoff-provenance/receipt.json')\n"
            "l = pathlib.Path('docs/status/gpu-vellum-handoff.yaml')\n"
        )
        if ledger_text is not None:
            body += f"l.write_text({ledger_text!r})\n"
        body += (
            "r.write_text(json.dumps({\n"
            "    'handoff_sha256': hashlib.sha256(l.read_text().encode()).hexdigest(),\n"
            "    'source_commit': 'f' * 40,\n"
            "}, indent=2) + '\\n')\n"
        )
        self._install_ledger_regenerator(body)

    def _bump(self) -> list[str]:
        self._install_regenerator("pass\n")
        return val._write_plan(self.repo, CONFIG, [val.Assignment(
            surface="plugin", level="patch", current="0.5.0", assigned="0.5.1")])

    def test_a_source_commit_only_receipt_rewrite_is_not_carried(self):
        ledger, receipt = self._seed_bound_pair()
        before = receipt.read_text()
        self._install_restamping_regenerator()
        edited = self._bump()
        self.assertNotIn("docs/validation/gpu-handoff-provenance/receipt.json",
                         edited,
                         "a source_commit-only rewrite would put a churn diff "
                         "in every bump commit")
        self.assertEqual(receipt.read_text(), before,
                         "HEAD's receipt bytes must be restored")
        self.assertIn(".claude-plugin/plugin.json", edited,
                      "the version write itself must still be reported")

    def test_a_real_re_pin_still_carries_its_receipt(self):
        """POSITIVE CONTROL: without this the guard could restore every
        receipt and the test above would still pass, leaving the bump
        committing a ledger whose receipt names the previous bytes."""
        ledger, receipt = self._seed_bound_pair()
        self._install_restamping_regenerator(ledger_text="LEDGER MOVED\n")
        edited = self._bump()
        self.assertIn("docs/status/gpu-vellum-handoff.yaml", edited)
        self.assertIn("docs/validation/gpu-handoff-provenance/receipt.json",
                      edited)
        self.assertIn("f" * 40, receipt.read_text())

    def test_an_unbound_committed_receipt_is_still_rewritten(self):
        """The guard's second condition, controlled: an unmoved ledger whose
        committed receipt does NOT bind it is the shape `resolve` calls REBIND.
        Restoring there would re-commit a receipt describing other bytes."""
        ledger, receipt = self._seed_bound_pair()
        receipt.write_text(json.dumps({
            "handoff_sha256": "deadbeef", "source_commit": "0" * 40,
        }, indent=2) + "\n", encoding="utf-8")
        self.r.commit("break the binding")
        self._install_restamping_regenerator()
        edited = self._bump()
        self.assertIn("docs/validation/gpu-handoff-provenance/receipt.json",
                      edited)
        self.assertIn("f" * 40, receipt.read_text())

    def test_absent_ledger_is_not_an_error(self):
        # Most fixture repos carry no ledger at all. An entry whose subject is
        # absent is skipped outright rather than running a regenerator that has
        # nothing to regenerate.
        self._install_regenerator("pass\n")
        self._install_ledger_regenerator(
            "import pathlib\n"
            "pathlib.Path('ledger-regenerator-ran').write_text('x\\n')\n"
        )
        plan = [val.Assignment(surface="plugin", level="patch",
                               current="0.5.0", assigned="0.5.1")]
        edited = val._write_plan(self.repo, CONFIG, plan)
        self.assertIn(".claude-plugin/plugin.json", edited)
        self.assertNotIn("docs/status/gpu-vellum-handoff.yaml", edited)
        self.assertFalse((self.repo / "ledger-regenerator-ran").exists(),
                         "the regenerator ran against a repo with no ledger")

    def test_refreshes_the_changelog_when_a_version_moves(self):
        # The changelog lands with the bump rather than in a post-tag PR of its
        # own, so a bump that skips it leaves CHANGELOG.md behind the tags.
        changelog = self.repo / "CHANGELOG.md"
        changelog.write_text("# Changelog\n\nSTALE\n")
        self._install_regenerator("pass\n")
        bindir = self.repo.parent / f"{self.repo.name}-bin"
        bindir.mkdir()
        shim = bindir / "shipyard"
        shim.write_text(
            "#!/bin/sh\n"
            '[ "$1 $2" = "changelog regenerate" ] || exit 64\n'
            "printf '# Changelog\\n\\n## [0.5.1]\\n' > CHANGELOG.md\n", encoding="utf-8"
        )
        shim.chmod(0o755)
        old_path = os.environ.get("PATH", "")
        os.environ["PATH"] = f"{bindir}{os.pathsep}{old_path}"
        try:
            plan = [val.Assignment(surface="plugin", level="patch",
                                   current="0.5.0", assigned="0.5.1")]
            edited = val._write_plan(self.repo, CONFIG, plan)
        finally:
            os.environ["PATH"] = old_path
            shutil.rmtree(bindir)
        self.assertIn("CHANGELOG.md", edited)
        self.assertIn("## [0.5.1]", changelog.read_text())

    def test_a_failing_regenerator_does_not_abort_the_bump(self):
        # The bot is the single writer for versions; a wedged bot stops every
        # release. A broken regenerator must degrade to the old stale-file
        # behaviour, not take the bump down with it.
        self._install_regenerator("import sys\nsys.exit(3)\n")
        plan = [val.Assignment(surface="plugin", level="patch",
                               current="0.5.0", assigned="0.5.1")]
        edited = val._write_plan(self.repo, CONFIG, plan)
        self.assertIn(".claude-plugin/plugin.json", edited,
                      "the version write itself must still be reported")
        self.assertNotIn("docs/status/pulp-tooling-disposition.json", edited)

    def test_a_failing_regenerator_names_its_own_cause(self):
        # The regenerator's output is captured, so the one-line notice is the
        # only trace a failure leaves in a bump or verifier log. Without the
        # tail a shallow-history refusal reads like any other failure.
        self._install_regenerator(
            "import sys\n"
            "print('noise before the cause', file=sys.stderr)\n"
            "sys.exit('history is truncated at the graft boundary')\n"
        )
        plan = [val.Assignment(surface="plugin", level="patch",
                               current="0.5.0", assigned="0.5.1")]
        captured = io.StringIO()
        with contextlib.redirect_stderr(captured):
            val._write_plan(self.repo, CONFIG, plan)
        notice = [line for line in captured.getvalue().splitlines()
                  if "derived regenerator failed" in line
                  and "pulp_tooling_disposition.py" in line]
        self.assertEqual(len(notice), 1, captured.getvalue())
        self.assertIn("(exit 1)", notice[0])
        self.assertIn("history is truncated at the graft boundary", notice[0])


class MigrationNoteFoldTest(unittest.TestCase):
    """The bump that assigns the SDK version folds unreleased migration notes.

    A pull request cannot know its version, so its note waits in
    docs/migrations/unreleased/; the bump commit is the first place the
    version exists, and it must carry the fold or the note never ships."""

    NOTE = "docs/migrations/unreleased/knob-rename.md"

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self._tmp.name).resolve()
        self._cwd = os.getcwd()
        self.r = RangeRepo(self.repo)
        os.chdir(self.repo)

    def tearDown(self):
        os.chdir(self._cwd)
        self._tmp.cleanup()

    def _note(self, frontmatter: str) -> None:
        self.r.write(self.NOTE, f"---\n{frontmatter}\n---\n\n## Migration steps\n- rename it\n")
        self.r.commit("docs: add an unreleased note")

    def _sdk_plan(self):
        return [val.Assignment(surface="sdk", level="minor", current="1.2.3", assigned="1.3.0")]

    def test_an_sdk_bump_folds_the_notes_into_its_commit(self):
        self._note('breaking = true\nsummary = "Knob renamed"')
        edited = val._write_plan(self.repo, CONFIG, self._sdk_plan())
        self.assertIn("docs/migrations/v1.3.0.md", edited)
        self.assertIn(self.NOTE, edited)
        # The bump stages exactly `edited`; the deletion must be staged too, or
        # main would carry the note twice.
        _git(self.repo, "add", "--", *dict.fromkeys(edited), env=self.r.env)
        _git(self.repo, "commit", "-q", "-m", "chore: bump versions", env=self.r.env)
        self.assertEqual(_git(self.repo, "status", "--porcelain", "--", "docs"), "")
        released = (self.repo / "docs/migrations/v1.3.0.md").read_text(encoding="utf-8")
        self.assertIn('version = "1.3.0"', released)
        self.assertIn("cli_version_from < 1.3.0 && cli_version_to >= 1.3.0", released)

    def test_a_bump_without_the_sdk_leaves_the_notes_unreleased(self):
        self._note('summary = "Knob renamed"')
        plan = [val.Assignment(surface="plugin", level="patch", current="0.5.0", assigned="0.5.1")]
        edited = val._write_plan(self.repo, CONFIG, plan)
        self.assertNotIn(self.NOTE, edited)
        self.assertTrue((self.repo / self.NOTE).exists())

    def test_a_bad_note_does_not_stop_the_bump(self):
        self._note('version = "9.9.9"\nsummary = "Knob renamed"')
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            edited = val._write_plan(self.repo, CONFIG, self._sdk_plan())
        self.assertIn("CMakeLists.txt", edited)
        self.assertNotIn(self.NOTE, edited)
        self.assertTrue((self.repo / self.NOTE).exists())
        self.assertFalse((self.repo / "docs/migrations/v1.3.0.md").exists())
        self.assertIn("could not fold", err.getvalue())


class CapabilityCounterAssignTest(unittest.TestCase):
    """The SDK bump assigns pending agent-capability counters.

    The repo's own `agent_capability_manifest.py --assign-pending` does the
    assignment; a stub stands in for it so this pins the bot's contract (run it
    on an SDK bump, carry what it changed, survive its failure)."""

    SNAPSHOT = "docs/status/agent-capabilities.json"

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self._tmp.name).resolve()
        self._cwd = os.getcwd()
        self.r = RangeRepo(self.repo)
        os.chdir(self.repo)
        self.r.write(self.SNAPSHOT, '{"manifest_revision": 1}\n')
        self.r.commit("seed capability snapshot")

    def tearDown(self):
        os.chdir(self._cwd)
        self._tmp.cleanup()

    def _stub(self, exit_code: int) -> None:
        self.r.write(val.CAPABILITY_SCRIPT,
                     "import pathlib, sys\n"
                     "assert sys.argv[1:] == ['--assign-pending']\n"
                     f"pathlib.Path({self.SNAPSHOT!r}).write_text('{{\"manifest_revision\": 2}}\\n')\n"
                     f"sys.exit({exit_code})\n")
        self.r.commit("install stub capability script")

    def _sdk(self):
        return [val.Assignment(surface="sdk", level="minor", current="1.2.3", assigned="1.3.0")]

    def test_an_sdk_bump_carries_the_assigned_counters(self):
        self._stub(0)
        edited = val._write_plan(self.repo, CONFIG, self._sdk())
        self.assertIn(self.SNAPSHOT, edited)
        self.assertIn('"manifest_revision": 2', (self.repo / self.SNAPSHOT).read_text(encoding="utf-8"))
        message = val._bump_message(self._sdk(), "a" * 40, "b" * 40, edited)
        self.assertIn("Skill-Update: skip skill=agent-capabilities", message)
        self.assertIn(f"{val.APPLIED_MARKER}: {'b' * 40}", message)

    def test_a_plugin_only_bump_leaves_the_counters_pending(self):
        self._stub(0)
        plan = [val.Assignment(surface="plugin", level="patch", current="0.5.0", assigned="0.5.1")]
        edited = val._write_plan(self.repo, CONFIG, plan)
        self.assertNotIn(self.SNAPSHOT, edited)
        self.assertIn('"manifest_revision": 1', (self.repo / self.SNAPSHOT).read_text(encoding="utf-8"))

    def test_a_failed_assignment_is_reverted_and_does_not_stop_the_bump(self):
        self._stub(1)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            edited = val._write_plan(self.repo, CONFIG, self._sdk())
        self.assertIn("CMakeLists.txt", edited)
        self.assertNotIn(self.SNAPSHOT, edited)
        self.assertIn('"manifest_revision": 1', (self.repo / self.SNAPSHOT).read_text(encoding="utf-8"))
        self.assertIn("could not assign pending capability counters", err.getvalue())

    def test_a_hung_assignment_times_out_and_does_not_hold_the_bump(self):
        self.r.write(val.CAPABILITY_SCRIPT,
                     "import pathlib, time\n"
                     f"pathlib.Path({self.SNAPSHOT!r}).write_text('partial\\n')\n"
                     "time.sleep(30)\n")
        self.r.commit("install hanging stub")
        err = io.StringIO()
        original = val.CAPABILITY_ASSIGN_TIMEOUT_SECS
        val.CAPABILITY_ASSIGN_TIMEOUT_SECS = 1
        try:
            with contextlib.redirect_stderr(err):
                edited = val._write_plan(self.repo, CONFIG, self._sdk())
        finally:
            val.CAPABILITY_ASSIGN_TIMEOUT_SECS = original
        self.assertIn("CMakeLists.txt", edited)
        self.assertNotIn(self.SNAPSHOT, edited)
        self.assertIn('"manifest_revision": 1', (self.repo / self.SNAPSHOT).read_text(encoding="utf-8"))
        self.assertIn("timed out", err.getvalue())

    def test_an_assignment_carries_its_new_history_entry_and_a_failure_removes_it(self):
        """An assignment adds one history entry file; a failed one leaves none behind."""
        entry = "tools/agent-capabilities/history/" + "e" * 64 + ".json"
        meta = "docs/status/agent-capability-surface/meta.json"
        self.r.write(meta, '{"inventory_version": 1}\n')
        self.r.commit("seed surface meta")
        for exit_code in (1, 0):
            self.r.write(val.CAPABILITY_SCRIPT,
                         "import pathlib, sys\n"
                         f"pathlib.Path({entry!r}).parent.mkdir(parents=True, exist_ok=True)\n"
                         f"pathlib.Path({entry!r}).write_text('{{}}\\n')\n"
                         f"pathlib.Path({meta!r}).write_text('{{\"inventory_version\": 2}}\\n')\n"
                         f"sys.exit({exit_code})\n")
            self.r.commit(f"install stub exiting {exit_code}")
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                edited = val._write_plan(self.repo, CONFIG, self._sdk())
            if exit_code:
                self.assertNotIn(entry, edited)
                self.assertFalse((self.repo / entry).exists(), "a failed assignment left its entry")
                self.assertIn('"inventory_version": 1', (self.repo / meta).read_text(encoding="utf-8"))
                _git(self.repo, "checkout", "--", ".", env=self.r.env)
            else:
                self.assertIn(entry, edited)
                self.assertIn(meta, edited)
                self.assertEqual(val.paths_outside_writer_allowlist(
                    load_config(Path(__file__).with_name("versioning.json")), [entry, meta]), [])

    def test_an_assignment_that_rewrites_a_header_record_is_discarded(self):
        """Drift on main is not the bump's to carry: the counters stay pending."""
        record = "docs/status/agent-capability-surface/headers/pulp/a.hpp.json"
        self.r.write(record, '{"fingerprint": "old"}\n')
        self.r.commit("seed a header record")
        self.r.write(val.CAPABILITY_SCRIPT,
                     "import pathlib\n"
                     f"pathlib.Path({self.SNAPSHOT!r}).write_text('{{\"manifest_revision\": 2}}\\n')\n"
                     f"pathlib.Path({record!r}).write_text('{{\"fingerprint\": \"new\"}}\\n')\n")
        self.r.commit("install stub that also rewrites a record")
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            edited = val._write_plan(self.repo, CONFIG, self._sdk())
        self.assertNotIn(self.SNAPSHOT, edited)
        self.assertNotIn(record, edited)
        self.assertIn('"old"', (self.repo / record).read_text(encoding="utf-8"))
        self.assertIn('"manifest_revision": 1', (self.repo / self.SNAPSHOT).read_text(encoding="utf-8"))
        self.assertIn("also rewrote " + record, err.getvalue())

    def test_control_a_bump_without_capability_edits_carries_no_skill_trailer(self):
        message = val._bump_message(self._sdk(), "a" * 40, "b" * 40, ["CMakeLists.txt"])
        self.assertNotIn("Skill-Update", message)
class MigrationFoldRouteTest(unittest.TestCase):
    """The fold runs inside the real bump transaction on both routes.

    A bare origin, a landed `feat:` with an unreleased note, and the real
    `apply_and_push` / `apply_via_pr` (only `gh` is faked); the assertions read
    what reached the remote."""

    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pulp-val-fold-"))
        self.seed = self.root / "seed"
        self.seed.mkdir()
        Fixture(self.seed).init()
        self.origin = self.root / "origin.git"
        subprocess.run(["git", "clone", "--bare", "-q", str(self.seed), str(self.origin)],
                       check=True)
        self.land = self._clone("land", "dev")
        self._orig_gh = val._gh

    def tearDown(self) -> None:
        val._gh = self._orig_gh
        shutil.rmtree(self.root, ignore_errors=True)

    def _clone(self, name: str, who: str) -> Path:
        path = self.root / name
        subprocess.run(["git", "clone", "-q", str(self.origin), str(path)], check=True)
        _git(path, "config", "user.email", f"{who}@example.com")
        _git(path, "config", "user.name", who)
        _git(path, "config", "commit.gpgsign", "false")
        # A host-wide tag.gpgsign would make `git tag` demand a message.
        _git(path, "config", "tag.gpgsign", "false")
        return path

    def _land_feat(self, topic: str) -> None:
        _git(self.land, "pull", "-q", "--ff-only", "origin", "main")
        note = self.land / f"docs/migrations/unreleased/{topic}.md"
        note.parent.mkdir(parents=True, exist_ok=True)
        note.write_text(f'---\nsummary = "{topic} changed"\n---\n\n- migrate {topic}\n',
                        encoding="utf-8")
        src = self.land / f"core/runtime/src/{topic}.cpp"
        src.write_text(f"int {topic}(){{return 1;}}\n", encoding="utf-8")
        _git(self.land, "add", "--", str(note), str(src))
        _git(self.land, "commit", "-q", "-m", f"feat(core): {topic}\n\nVersion-Bump: sdk=minor\n")
        _git(self.land, "push", "-q", "origin", "HEAD:main")

    def _show(self, ref: str, path: str) -> str | None:
        out = subprocess.run(["git", "-C", str(self.origin), "show", f"{ref}:{path}"],
                             capture_output=True, text=True, encoding="utf-8")
        return out.stdout if out.returncode == 0 else None

    def _cfg(self, repo: Path):
        return load_config(repo / "tools/scripts/versioning.json")

    def test_push_route_commits_the_folded_note_and_removes_the_source(self) -> None:
        self._land_feat("knob")
        bot = self._clone("bot", "release-bot")
        status, _ = val.apply_and_push(bot, self._cfg(bot))
        self.assertEqual(status, "applied")
        released = self._show("main", "docs/migrations/v0.2.0.md")
        self.assertIsNotNone(released, "the bump commit must carry the folded note")
        self.assertIn('version = "0.2.0"', released)
        self.assertIn("knob changed", released)
        self.assertIsNone(self._show("main", "docs/migrations/unreleased/knob.md"))

    def test_pr_route_commits_the_folded_note_on_the_bump_branch(self) -> None:
        self._land_feat("knob")
        bot = self._clone("bot", "release-bot")
        val._gh = _FakeGh(open_prs=0)
        status, _ = val.apply_via_pr(bot, self._cfg(bot))
        self.assertEqual(status, "pr-opened")
        released = self._show(val.BUMP_BRANCH, "docs/migrations/v0.2.0.md")
        self.assertIsNotNone(released)
        self.assertIn("knob changed", released)
        self.assertIsNone(self._show(val.BUMP_BRANCH, "docs/migrations/unreleased/knob.md"))
        # main is untouched until the bump PR merges.
        self.assertIsNotNone(self._show("main", "docs/migrations/unreleased/knob.md"))

    def _bump_pr_lands_after(self, late_topic: str, tag: bool) -> Path:
        """Cut a bump PR, land another change, then merge the bump PR (and tag
        its release) the way the merge queue would."""
        self._land_feat("knob")
        bot = self._clone("bot", "release-bot")
        val._gh = _FakeGh(open_prs=0)
        self.assertEqual(val.apply_via_pr(bot, self._cfg(bot))[0], "pr-opened")
        self._land_feat(late_topic)
        merger = self._clone("merger", "queue")
        _git(merger, "fetch", "-q", "origin", val.BUMP_BRANCH)
        _git(merger, "merge", "-q", "--no-ff", "-m", "Merge bump PR", f"origin/{val.BUMP_BRANCH}")
        _git(merger, "push", "-q", "origin", "HEAD:main")
        if tag:
            _git(merger, "tag", "v0.2.0")
            _git(merger, "push", "-q", "origin", "v0.2.0")
        next_bot = self._clone("bot2", "release-bot")
        self.assertEqual(val.apply_and_push(next_bot, self._cfg(next_bot))[0], "applied")
        return next_bot

    def test_a_change_merged_while_the_bump_pr_waited_keys_to_that_release(self) -> None:
        self._bump_pr_lands_after("fader", tag=True)
        # fader's code is in the v0.2.0 tag, so its note belongs to 0.2.0.
        released = self._show("main", "docs/migrations/v0.2.0.md")
        self.assertIn("knob changed", released)
        self.assertIn("fader changed", released)
        self.assertIsNone(self._show("main", "docs/migrations/v0.3.0.md"))
        self.assertIsNone(self._show("main", "docs/migrations/unreleased/fader.md"))

    def test_control_without_the_release_tag_the_note_takes_the_next_version(self) -> None:
        self._bump_pr_lands_after("fader", tag=False)
        self.assertIn("fader changed", self._show("main", "docs/migrations/v0.3.0.md") or "")
        self.assertNotIn("fader changed", self._show("main", "docs/migrations/v0.2.0.md") or "")


class WriterAllowlistTest(unittest.TestCase):
    def test_release_outputs_are_allowed(self) -> None:
        val._validate_writer_paths(CONFIG, [
            "CMakeLists.txt",
            "CHANGELOG.md",
            "docs/migrations/v1.2.3.md",
            "docs/migrations/unreleased/note.md",
        ])

    def test_unapproved_path_fails_closed(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "unapproved release paths"):
            val._validate_writer_paths(CONFIG, ["core/runtime/src/evil.cpp"])

    def test_empty_allowlist_fails_closed(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "allowlist is empty"):
            val._validate_writer_paths(
                replace(CONFIG, writer_allowed_globs=[]), ["CMakeLists.txt"])


class WriterAllowlistHelpersTest(unittest.TestCase):
    """The allowlist CI applies to a bump's diff is the writer's own."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.config = load_config(Path(__file__).with_name("versioning.json"))

    def test_bump_only_paths_are_inside_the_allowlist(self) -> None:
        self.assertEqual(val.paths_outside_writer_allowlist(
            self.config,
            ["CMakeLists.txt", "CHANGELOG.md", "docs/migrations/unreleased/x.md"]), [])

    def test_a_capability_assignment_is_inside_and_a_header_record_is_not(self) -> None:
        """The bump may write the surface counter and one history entry; it never
        rewrites a header's record or its reviewed fingerprint."""
        inside = ["docs/status/agent-capability-surface/meta.json",
                  "tools/agent-capabilities/history/" + "a" * 64 + ".json",
                  "docs/status/agent-capabilities.json",
                  "tools/scripts/agent_capability_manifest.py"]
        self.assertEqual(val.paths_outside_writer_allowlist(self.config, inside), [])
        outside = ["docs/status/agent-capability-surface/headers/pulp/midi/strum.hpp.json",
                   "tools/agent-capabilities/fingerprints/pulp/midi/strum.hpp.json"]
        self.assertEqual(val.paths_outside_writer_allowlist(self.config, outside), sorted(outside))

    def test_any_other_path_is_reported_sorted(self) -> None:
        self.assertEqual(val.paths_outside_writer_allowlist(
            self.config, ["core/z.cpp", "CMakeLists.txt", "core/a.cpp"]),
            ["core/a.cpp", "core/z.cpp"])

    def test_empty_allowlist_approves_nothing(self) -> None:
        empty = replace(self.config, writer_allowed_globs=[])
        self.assertEqual(
            val.paths_outside_writer_allowlist(empty, ["CMakeLists.txt"]),
            ["CMakeLists.txt"])

    def test_writer_validation_uses_the_shared_allowlist(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "unapproved release paths: core/a.cpp"):
            val._validate_writer_paths(self.config, ["CMakeLists.txt", "core/a.cpp"])

    def test_marker_must_be_a_trailer_line(self) -> None:
        self.assertTrue(val.has_applied_marker(
            "chore: bump versions\n\nVersion-Bump-Applied: abc\n"))
        self.assertFalse(val.has_applied_marker("chore: bump versions\n\nno marker"))
        self.assertFalse(val.has_applied_marker(
            "chore: bump versions\n\nmentions Version-Bump-Applied: inline"))


if __name__ == "__main__":
    parallel_unittest.main(__file__)
