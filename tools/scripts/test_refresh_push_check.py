#!/usr/bin/env python3
"""Fixture-repo tests for the pre-push main-refresh telemetry and policy.

Each case builds a real Git repository with an `origin/main` that advanced
after the feature branch forked, then feeds Git's pushed-ref record to
`refresh_push_check.py` (and, for the wiring cases, to `.githooks/pre-push`
itself) with a fake `gh` standing in for GitHub. The fake is the only network:
it answers from a JSON fixture, fails, or hangs, so fail-open and the time
budget are exercised deterministically.

Every case asserts the telemetry line it expects, not just an exit code, so a
check that silently stopped classifying (and so logged nothing and warned
nothing) cannot pass as "allowed".
"""

from __future__ import annotations

import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/scripts/refresh_push_check.py"
HOOK = ROOT / ".githooks/pre-push"
HOOK_LIB = ROOT / ".githooks/lib"
MERGE_TREE_STATE = ROOT / "tools/scripts/merge_tree_script_state.py"
sys.path.insert(0, str(ROOT / "tools/scripts"))
import merge_tree_script_state as merge_tree_state  # noqa: E402

FAKE_GH = r"""#!/usr/bin/env python3
import json, os, sys, time
mode = os.environ.get("FAKE_GH_MODE", "ok")
query = " ".join(sys.argv[1:])
if mode == "fail":
    print("network unreachable", file=sys.stderr); sys.exit(1)
if mode == "hang":
    time.sleep(30)
# GitHub rejects a query whose braces do not balance ("Expected NAME") and
# `gh api` exits 1. Answering it from the fixture anyway hid exactly that bug
# in the required-ness query, so the fake refuses the same way.
body = next((a[len("query="):] for a in sys.argv if a.startswith("query=")), "")
depth = 0
for ch in body:
    depth += {"{": 1, "}": -1}.get(ch, 0)
    if depth < 0:
        break
if depth != 0:
    print("gh: Expected NAME, actual: (none)", file=sys.stderr); sys.exit(1)
fixture = json.loads(open(os.environ["FAKE_GH_FIXTURE"]).read())
key = "required" if "isRequired" in query else "pr"
print(json.dumps(fixture[key]))
"""

ZERO = "0" * 40


def pr_fixture(*, mergeable="MERGEABLE", gate="IN_PROGRESS", failing=None, required=True, ejected_head=None, head="HEAD"):
    contexts = [
        {
            "__typename": "CheckRun",
            "name": "macos",
            "status": gate,
            "conclusion": None if gate != "COMPLETED" else "SUCCESS",
            "checkSuite": {"workflowRun": {"workflow": {"name": "Build and Test"}}},
        }
    ]
    req_contexts = []
    if failing:
        contexts.append({"__typename": "CheckRun", "name": failing, "status": "COMPLETED", "conclusion": "FAILURE"})
        req_contexts.append({"__typename": "CheckRun", "name": failing, "conclusion": "FAILURE", "isRequired": required})
    timeline = [{"beforeCommit": {"oid": ejected_head}}] if ejected_head else []
    pr = {
        "number": 4242,
        "mergeable": mergeable,
        "headRefOid": head,
        "timelineItems": {"nodes": timeline},
        "commits": {"nodes": [{"commit": {"statusCheckRollup": {"contexts": {"nodes": contexts}}}}]},
    }
    return {
        "pr": {"data": {"repository": {"pullRequests": {"nodes": [pr]}}}},
        "required": {
            "data": {
                "repository": {
                    "pullRequest": {
                        "commits": {"nodes": [{"commit": {"statusCheckRollup": {"contexts": {"nodes": req_contexts}}}}]}
                    }
                }
            }
        },
    }


class Fixture:
    def __init__(self, tmp: Path):
        self.tmp = tmp
        self.origin = tmp / "origin.git"
        self.repo = tmp / "work"
        self.log = tmp / "state" / "refresh-pushes.jsonl"
        self.gh = tmp / "fake-gh"
        self.gh.write_text(FAKE_GH)
        self.gh.chmod(self.gh.stat().st_mode | stat.S_IEXEC)
        self.fixture_file = tmp / "gh-fixture.json"
        self.set_pr(pr_fixture())

    def git_env(self) -> dict[str, str]:
        env = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@t", GIT_COMMITTER_NAME="t",
                   GIT_COMMITTER_EMAIL="t@t", GIT_CONFIG_NOSYSTEM="1", HOME=str(self.tmp))
        for k in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE"):
            env.pop(k, None)
        return env

    def git(self, *args: str, cwd: Path | None = None, check: bool = True) -> str:
        res = subprocess.run(["git", *args], cwd=cwd or self.repo, capture_output=True, text=True, env=self.git_env())
        if check and res.returncode != 0:
            raise AssertionError(f"git {' '.join(args)} failed: {res.stderr}")
        return res.stdout.strip()

    def write(self, rel: str, text: str) -> None:
        p = self.repo / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)

    def commit(self, rel: str, text: str, msg: str) -> str:
        self.write(rel, text)
        self.git("add", rel)
        self.git("commit", "-q", "-m", msg)
        return self.git("rev-parse", "HEAD")

    def set_pr(self, fixture: dict) -> None:
        self.fixture_file.write_text(json.dumps(fixture))

    def setup(self, *, conflict: bool = False) -> str:
        """origin/main advanced after `feat` forked; returns feat's remote head."""
        self.git("init", "-q", "--bare", str(self.origin), cwd=self.tmp)
        self.git("init", "-q", "-b", "main", str(self.repo), cwd=self.tmp)
        self.write(".shipyard/config.toml", '[merge]\nrefresh_branch = "only-if-conflicting"\n')
        self.git("add", ".shipyard/config.toml")
        self.commit("shared.txt", "base\n", "base")
        self.git("remote", "add", "origin", str(self.origin))
        self.git("push", "-q", "origin", "main")
        self.git("checkout", "-q", "-b", "feat")
        feat = self.commit("shared.txt" if conflict else "feat.txt", "feature\n", "feature work")
        self.git("push", "-q", "origin", "feat")
        self.git("checkout", "-q", "main")
        self.commit("shared.txt" if conflict else "main.txt", "main moved\n", "main moves")
        self.git("push", "-q", "origin", "main")
        self.git("checkout", "-q", "feat")
        self.git("fetch", "-q", "origin")
        return feat

    def records(self, remote_sha: str) -> str:
        head = self.git("rev-parse", "HEAD")
        return f"refs/heads/feat {head} refs/heads/feat {remote_sha}\n"

    def env(self, **extra: str) -> dict:
        env = {k: v for k, v in os.environ.items() if not k.startswith(("PULP_", "SHIPYARD_", "GIT_"))}
        env.update(
            PULP_REFRESH_PUSH_LOG=str(self.log),
            PULP_REFRESH_PUSH_GH=str(self.gh),
            FAKE_GH_FIXTURE=str(self.fixture_file),
            PYTHONDONTWRITEBYTECODE="1",
        )
        env.update(extra)
        return env

    def run(self, remote_sha: str, **extra: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--root", str(self.repo),
             "--remote-url", "git@github.com:Generous-Corp/pulp.git"],
            input=self.records(remote_sha), capture_output=True, text=True, env=self.env(**extra), timeout=60,
        )

    def run_hook(self, remote_sha: str, records: str | None = None, **extra: str) -> subprocess.CompletedProcess:
        # The hook resolves helpers relative to the repo it runs in. Mirror
        # only what this path needs; the fixture has no versioning config, so
        # the hook stops after its pushed-ref guard, as on an old checkout.
        shutil.copytree(HOOK_LIB, self.repo / ".githooks/lib", dirs_exist_ok=True)
        shutil.copy2(HOOK, self.repo / ".githooks/pre-push")
        (self.repo / "tools/scripts").mkdir(parents=True, exist_ok=True)
        shutil.copy2(SCRIPT, self.repo / "tools/scripts/refresh_push_check.py")
        env = self.env(**extra)
        return subprocess.run(
            ["bash", str(self.repo / ".githooks/pre-push"), "origin", "git@github.com:Generous-Corp/pulp.git"],
            cwd=self.repo, input=self.records(remote_sha) if records is None else records, capture_output=True, text=True,
            encoding="utf-8", env=env, timeout=60,
        )

    def entries(self) -> list[dict]:
        if not self.log.exists():
            return []
        return [json.loads(l) for l in self.log.read_text().splitlines() if l.strip()]


def pure_refresh(fx: Fixture) -> str:
    feat = fx.setup()
    fx.git("merge", "-q", "--no-edit", "origin/main")
    fx.set_pr(pr_fixture(head=feat))
    return feat


# ── cases ──────────────────────────────────────────────────────────────────


def case_pure_refresh_logged_and_warned(fx: Fixture) -> None:
    feat = pure_refresh(fx)
    res = fx.run(feat)
    assert res.returncode == 0, res.stderr
    assert "pure main-refresh of PR #4242" in res.stderr, res.stderr
    (e,) = fx.entries()
    assert e["pure_refresh"] is True and e["decision"] == "warned", e
    assert e["pr"] == 4242 and e["gate_in_flight"] is True and e["policy"] == "only-if-conflicting", e
    assert e["head_before"] == feat and e["main_merges"] == 1 and e["lookup"] == "ok", e


def case_conflict_resolution_logged_not_warned(fx: Fixture) -> None:
    feat = fx.setup(conflict=True)
    r = subprocess.run(["git", "merge", "--no-edit", "origin/main"], cwd=fx.repo, capture_output=True, text=True)
    assert r.returncode != 0, "fixture must conflict"
    fx.write("shared.txt", "resolved\n")
    fx.git("add", "shared.txt")
    # Build the resolved merge explicitly. Git versions differ in whether a
    # plain commit after a conflicted merge consumes MERGE_HEAD, but the
    # classifier must always receive a real two-parent merge commit.
    feature_parent = fx.git("rev-parse", "HEAD")
    main_parent = fx.git("rev-parse", "origin/main")
    tree = fx.git("write-tree")
    merge = subprocess.run(
        ["git", "commit-tree", tree, "-p", feature_parent, "-p", main_parent],
        cwd=fx.repo,
        input="resolve conflict\n",
        capture_output=True,
        text=True,
        check=True,
        env=fx.git_env(),
    ).stdout.strip()
    fx.git("reset", "-q", merge)
    assert len(fx.git("rev-list", "--parents", "-n", "1", "HEAD").split()) == 3
    fx.git("update-ref", "refs/remotes/origin/main", main_parent)
    fx.set_pr(pr_fixture(head=feat))
    res = fx.run(feat)
    assert res.returncode == 0, res.stderr
    assert "pure main-refresh" not in res.stderr, res.stderr
    (e,) = fx.entries()
    assert e["pure_refresh"] is False and e["decision"] == "allowed:not-pure", e
    assert e["pr"] == 4242, e


def case_evil_merge_not_pure(fx: Fixture) -> None:
    """A clean merge that ALSO smuggles an edit into the merge commit."""
    feat = fx.setup()
    fx.git("merge", "-q", "--no-commit", "origin/main")
    fx.write("feat.txt", "edited during the merge\n")
    fx.git("add", "feat.txt")
    fx.git("commit", "-q", "--no-edit")
    res = fx.run(feat)
    (e,) = fx.entries()
    assert e["pure_refresh"] is False and "pure main-refresh" not in res.stderr, (e, res.stderr)


def case_refresh_plus_own_commit_not_pure(fx: Fixture) -> None:
    feat = pure_refresh(fx)
    fx.commit("feat.txt", "more feature\n", "more work")
    res = fx.run(feat)
    (e,) = fx.entries()
    assert e["pure_refresh"] is False and e["other_commits"] == 1, e
    assert "pure main-refresh" not in res.stderr


def case_a_new_branch_zero_id_is_no_previous_head_at_either_width(fx: Fixture) -> None:
    # A push that creates a branch sends the all-zero ID at the repository's
    # native width: 64 zeros in a SHA-256 repository. Neither names a head.
    pure_refresh(fx)
    for zero in ("0" * 40, "0" * 64):
        fx.log.unlink(missing_ok=True)
        res = fx.run(zero)
        assert res.returncode == 0, (zero, res.stderr)
        entries = fx.entries()
        assert entries and all(e["head_before"] is None for e in entries), (zero, entries)


def case_normal_commit_skipped(fx: Fixture) -> None:
    feat = fx.setup()
    fx.commit("feat.txt", "more feature\n", "more work")
    res = fx.run(feat, FAKE_GH_MODE="fail")
    assert res.returncode == 0 and res.stderr == "", res.stderr
    assert fx.entries() == [], fx.entries()


def case_refuse_mode_blocks(fx: Fixture) -> None:
    feat = pure_refresh(fx)
    res = fx.run(feat, PULP_REFRESH_PUSH_POLICY="refuse")
    assert res.returncode == 1, (res.returncode, res.stderr)
    assert "PULP_ALLOW_REFRESH_PUSH=1" in res.stderr
    (e,) = fx.entries()
    assert e["decision"] == "refused" and e["mode"] == "refuse", e


def case_override_allows(fx: Fixture) -> None:
    feat = pure_refresh(fx)
    res = fx.run(feat, PULP_REFRESH_PUSH_POLICY="refuse", PULP_ALLOW_REFRESH_PUSH="1")
    assert res.returncode == 0, res.stderr
    (e,) = fx.entries()
    assert e["decision"] == "overridden", e


def case_off_mode_logs_silently(fx: Fixture) -> None:
    feat = pure_refresh(fx)
    res = fx.run(feat, PULP_REFRESH_PUSH_POLICY="off")
    assert res.returncode == 0 and "pure main-refresh" not in res.stderr, res.stderr
    (e,) = fx.entries()
    assert e["decision"] == "off" and e["pure_refresh"] is True, e


def case_justified_refreshes_allowed(fx: Fixture) -> None:
    feat = pure_refresh(fx)
    for fixture, want in (
        (pr_fixture(head=feat, failing="macos-required", required=True), "allowed:failing-required-check"),
        (pr_fixture(head=feat, ejected_head=feat), "allowed:ejected-at-head"),
        (pr_fixture(head=feat, mergeable="CONFLICTING"), "allowed:conflicting"),
    ):
        fx.set_pr(fixture)
        res = fx.run(feat, PULP_REFRESH_PUSH_POLICY="refuse")
        assert res.returncode == 0, (want, res.stderr)
        assert fx.entries()[-1]["decision"] == want, (want, fx.entries()[-1])
    # A failing check that is NOT required does not justify the refresh.
    fx.set_pr(pr_fixture(head=feat, failing="advisory-lint", required=False))
    res = fx.run(feat, PULP_REFRESH_PUSH_POLICY="refuse")
    assert res.returncode == 1 and fx.entries()[-1]["decision"] == "refused", fx.entries()[-1]


def case_lookup_queries_are_well_formed(fx: Fixture) -> None:
    """Both GraphQL documents balance their braces and parentheses.

    A malformed required-ness query made every lookup on a PR with any failing
    check end `partial:exit:1`, which counts as a failing required check, so
    the policy allowed nearly every pure refresh without a word.
    """
    sys.path.insert(0, str(SCRIPT.parent))
    import refresh_push_check as rpc  # noqa: PLC0415

    for name in ("PR_QUERY", "REQUIRED_QUERY"):
        query = getattr(rpc, name)
        for open_ch, close_ch in (("{", "}"), ("(", ")")):
            depth = 0
            for ch in query:
                depth += 1 if ch == open_ch else -1 if ch == close_ch else 0
                assert depth >= 0, f"{name}: unmatched {close_ch!r}"
            assert depth == 0, f"{name}: {depth} unclosed {open_ch!r}"


def case_network_failure_fails_open(fx: Fixture) -> None:
    feat = pure_refresh(fx)
    res = fx.run(feat, PULP_REFRESH_PUSH_POLICY="refuse", FAKE_GH_MODE="fail")
    assert res.returncode == 0, res.stderr
    (e,) = fx.entries()
    assert e["decision"] == "allowed:lookup-failed" and e["lookup"].startswith("failed:"), e


def case_network_hang_is_bounded(fx: Fixture) -> None:
    feat = pure_refresh(fx)
    start = time.monotonic()
    res = fx.run(feat, PULP_REFRESH_PUSH_POLICY="refuse", FAKE_GH_MODE="hang", PULP_REFRESH_PUSH_TIMEOUT="1")
    elapsed = time.monotonic() - start
    assert res.returncode == 0, res.stderr
    assert elapsed < 6, f"lookup budget not enforced: {elapsed:.1f}s"
    (e,) = fx.entries()
    assert e["lookup"] == "failed:timeout" and e["decision"] == "allowed:lookup-failed", e


def case_hook_wiring(fx: Fixture) -> None:
    """The real hook runs the check, honours refuse, and the skip knob demotes it."""
    feat = pure_refresh(fx)
    res = fx.run_hook(feat)
    assert res.returncode == 0, res.stderr
    assert "pure main-refresh of PR #4242" in res.stderr, res.stderr
    res = fx.run_hook(feat, PULP_REFRESH_PUSH_POLICY="refuse")
    assert res.returncode == 1, (res.returncode, res.stderr)
    res = fx.run_hook(feat, PULP_REFRESH_PUSH_POLICY="refuse", PULP_SKIP_PREPUSH="1")
    assert res.returncode == 0 and "demoted to advisory" in res.stderr, res.stderr
    decisions = [e["decision"] for e in fx.entries()]
    assert decisions == ["warned", "refused", "refused"], decisions


STUB_SKILL_SYNC = """import os, sys
from pathlib import Path
Path(os.environ["STUB_SSC_MARKER"]).write_text(" ".join(sys.argv[1:]))
print("[playback] stub skill-sync verdict")
raise SystemExit(int(os.environ.get("STUB_SSC_RC", "0")))
"""


def case_agent_skip_still_runs_skill_sync(fx: Fixture) -> None:
    """PULP_SKIP_PREPUSH skips skill-sync for a human, never for an agent push."""
    feat = fx.setup()
    marker = fx.tmp / "skill-sync-ran"
    (fx.repo / "tools/scripts").mkdir(parents=True, exist_ok=True)
    (fx.repo / "tools/scripts/skill_sync_check.py").write_text(STUB_SKILL_SYNC, encoding="utf-8")
    (fx.repo / "tools/scripts/versioning.json").write_text("{}\n", encoding="utf-8")

    def push(**extra: str) -> subprocess.CompletedProcess:
        marker.unlink(missing_ok=True)
        return fx.run_hook(feat, PULP_SKIP_PREPUSH="1", STUB_SSC_MARKER=str(marker), **extra)

    res = push(SHIPYARD_AGENT_ID="repair-lane", STUB_SSC_RC="1")
    assert res.returncode == 1, (res.returncode, res.stderr)
    assert "does not skip skill-sync for an agent push" in res.stderr, res.stderr
    recorded = marker.read_text(encoding="utf-8")
    assert "--base origin/main" in recorded, recorded

    res = push(SHIPYARD_AGENT_ID="repair-lane", STUB_SSC_RC="0")
    assert res.returncode == 0 and "skipping gates" in res.stderr, res.stderr
    assert marker.exists()

    res = push(SHIPYARD_AGENT_ID="repair-lane", STUB_SSC_RC="2")
    assert res.returncode == 0 and "skill-sync could not run" in res.stderr, res.stderr

    # A human skip is unchanged: the check does not run at all.
    res = push(STUB_SSC_RC="1")
    assert res.returncode == 0 and "skipping gates" in res.stderr, res.stderr
    assert not marker.exists(), "skill-sync ran for a non-agent skip"


STUB_STATIC = """import os, sys
from pathlib import Path
name = Path(sys.argv[0]).name
with open(os.environ["STUB_SF_MARKER"], "a") as f:
    f.write(name + " " + " ".join(sys.argv[1:]) + "\\n")
rc = int(os.environ.get("STUB_SF_RC_" + name.split("_")[0].upper(), "0"))
print(f"stub {name} exit {rc}", file=sys.stderr)
raise SystemExit(rc)
"""


def case_agent_skip_and_disable_still_run_the_static_floor(fx: Fixture) -> None:
    """PULP_SKIP_PREPUSH / PULP_DISABLE_PREPUSH_GATES keep the static floor blocking for an agent push only."""
    feat = fx.setup()
    marker = fx.tmp / "static-floor-ran"
    scripts = fx.repo / "tools/scripts"
    scripts.mkdir(parents=True, exist_ok=True)
    for name in ("python_floor_syntax_check.py", "thread_assert_check.py"):
        (scripts / name).write_text(STUB_STATIC, encoding="utf-8")

    def push(**extra: str) -> subprocess.CompletedProcess:
        marker.unlink(missing_ok=True)
        return fx.run_hook(feat, STUB_SF_MARKER=str(marker), **extra)

    def ran() -> list[str]:
        return marker.read_text(encoding="utf-8").splitlines() if marker.exists() else []

    for knob in ("PULP_SKIP_PREPUSH", "PULP_DISABLE_PREPUSH_GATES"):
        for python_rc, thread_rc in (("1", "2"), ("2", "1")):
            res = push(**{knob: "1"}, SHIPYARD_AGENT_ID="repair-lane",
                       STUB_SF_RC_PYTHON=python_rc, STUB_SF_RC_THREAD=thread_rc)
            assert res.returncode == 1, (knob, python_rc, thread_rc, res.returncode, res.stderr)

        res = push(**{knob: "1"}, SHIPYARD_AGENT_ID="repair-lane", STUB_SF_RC_PYTHON="1")
        assert res.returncode == 1, (knob, res.returncode, res.stderr)
        assert "do not skip the static floor for an agent push" in res.stderr, res.stderr
        assert ran() == ["python_floor_syntax_check.py --changed-from origin/main",
                         "thread_assert_check.py --changed-from origin/main"], ran()

        res = push(**{knob: "1"}, SHIPYARD_AGENT_ID="repair-lane", STUB_SF_RC_THREAD="1")
        assert res.returncode == 1, (knob, res.returncode, res.stderr)

        res = push(**{knob: "1"}, SHIPYARD_AGENT_ID="repair-lane", STUB_SF_RC_PYTHON="2")
        assert res.returncode == 0 and "static floor could not run" in res.stderr, (knob, res.stderr)

    res = push(PULP_SKIP_PREPUSH="1", SHIPYARD_AGENT_ID="repair-lane")
    assert res.returncode == 0 and "skipping gates" in res.stderr, res.stderr
    assert len(ran()) == 2, ran()

    # A base override reaches both checks.
    push(PULP_SKIP_PREPUSH="1", SHIPYARD_AGENT_ID="repair-lane", PULP_PREPUSH_BASE="origin/feat")
    assert all(line.endswith("--changed-from origin/feat") for line in ran()), ran()

    # A push that does not send HEAD (a branch deletion, a tag) is not judged by HEAD's diff.
    head = fx.git("rev-parse", "HEAD")
    for records in (f"(delete) {ZERO} refs/heads/feat {feat}\n", f"refs/tags/v1 {head} refs/tags/v1 {ZERO}\n",
                    f"(delete) {'0' * 64} refs/heads/feat {feat}\n"):  # SHA-256 deletion
        marker.unlink(missing_ok=True)
        res = fx.run_hook(feat, records=records, STUB_SF_MARKER=str(marker), PULP_SKIP_PREPUSH="1",
                          SHIPYARD_AGENT_ID="repair-lane", STUB_SF_RC_PYTHON="1")
        assert res.returncode == 0 and ran() == [], (records, res.returncode, ran(), res.stderr[-2000:])

    # A human skip is unchanged: the floor does not run.
    res = push(PULP_SKIP_PREPUSH="1", STUB_SF_RC_PYTHON="1")
    assert res.returncode == 0 and "skipping gates" in res.stderr, res.stderr
    assert ran() == [], ran()


STUB_OK = "raise SystemExit(0)\n"


def case_normal_push_runs_the_static_floor_as_a_gate(fx: Fixture) -> None:
    """Without a skip, the floor is an ordinary gate: blocking, and demoted by PULP_DISABLE_PREPUSH_GATES for a human."""
    feat = fx.setup()
    marker = fx.tmp / "static-floor-ran"
    scripts = fx.repo / "tools/scripts"
    scripts.mkdir(parents=True, exist_ok=True)
    for name in ("python_floor_syntax_check.py", "thread_assert_check.py"):
        (scripts / name).write_text(STUB_STATIC, encoding="utf-8")
    # The hook runs its gates only on a checkout that has the versioning gates.
    for name in ("skill_sync_check.py", "version_bump_check.py"):
        (scripts / name).write_text(STUB_OK, encoding="utf-8")
    (scripts / "versioning.json").write_text("{}\n", encoding="utf-8")

    def push(**extra: str) -> subprocess.CompletedProcess:
        marker.unlink(missing_ok=True)
        return fx.run_hook(feat, STUB_SF_MARKER=str(marker), PULP_SKIP_DIFF_COVER="1", **extra)

    def ran() -> list[str]:
        return marker.read_text(encoding="utf-8").splitlines() if marker.exists() else []

    res = push(STUB_SF_RC_THREAD="1")
    assert res.returncode == 1, (res.returncode, res.stderr[-3000:])
    assert ran() == ["python_floor_syntax_check.py --changed-from origin/main",
                     "thread_assert_check.py --changed-from origin/main"], ran()

    res = push(STUB_SF_RC_THREAD="1", PULP_DISABLE_PREPUSH_GATES="1")
    assert len(ran()) == 2, ran()
    assert "stub thread_assert_check.py exit 1" in res.stderr, res.stderr[-3000:]
    assert res.returncode == 0, (res.returncode, res.stderr[-3000:])

    # An agent under PULP_DISABLE_PREPUSH_GATES runs the floor once (blocking, above), not twice.
    res = push(PULP_DISABLE_PREPUSH_GATES="1", SHIPYARD_AGENT_ID="repair-lane")
    assert len(ran()) == 2, ran()


def case_script_failure_is_not_masked_by_not_checked(fx: Fixture) -> None:
    script = fx.tmp / "failing.py"
    script.write_text("print('NOT CHECKED locally: compiled inventory'); raise SystemExit(1)\n", encoding="utf-8")
    assert merge_tree_state._run([sys.executable, str(script)], fx.tmp, os.environ.copy()) == 1


def case_ledger_checker_selected_from_merge_tree(fx: Fixture) -> None:
    fx.setup()
    checker = fx.repo / "tools/scripts/vellum_inheritance_ledger_check.py"
    checker.parent.mkdir(parents=True, exist_ok=True)
    checker.write_text("from pathlib import Path; raise SystemExit(1 if Path('ledger.drift').exists() else 0)\n", encoding="utf-8")
    checker.chmod(checker.stat().st_mode | stat.S_IXUSR)
    (fx.repo / "ledger.drift").write_text("drift\n", encoding="utf-8")
    fx.git("add", "tools/scripts/vellum_inheritance_ledger_check.py", "ledger.drift")
    fx.git("commit", "-qm", "ledger drift")
    result = subprocess.run(
        [sys.executable, str(MERGE_TREE_STATE), "--repo-root", str(fx.repo),
         "--base", "origin/main", "--head", "HEAD"],
        cwd=fx.repo, capture_output=True, text=True, encoding="utf-8", timeout=30,
    )
    assert result.returncode == 1, (result.returncode, result.stderr)
    assert "vellum-inheritance-ledger" in result.stderr, result.stderr
    assert "consumption-census-schema" not in result.stderr, result.stderr


def _merge_tree_with_checkers(fx: Fixture, **scripts: str) -> subprocess.CompletedProcess[str]:
    """Commit build-free checkers into the fixture and run the merge-tree check."""
    fx.setup()
    paths = {"ledger": "tools/scripts/vellum_inheritance_ledger_check.py",
             "families": "tools/scripts/changed_surface_script_families.py"}
    for name, body in scripts.items():
        checker = fx.repo / paths[name]
        checker.parent.mkdir(parents=True, exist_ok=True)
        checker.write_text(body, encoding="utf-8")
        fx.git("add", paths[name])
    fx.git("commit", "-qm", "checkers")
    return subprocess.run(
        [sys.executable, str(MERGE_TREE_STATE), "--repo-root", str(fx.repo),
         "--base", "origin/main", "--head", "HEAD"],
        cwd=fx.repo, capture_output=True, text=True, encoding="utf-8", timeout=60,
        env={**os.environ, "PULP_MERGE_TREE_CHECK_TIMEOUT": "1"},
    )


def case_a_timed_out_check_is_not_a_stale_verdict(fx: Fixture) -> None:
    """A check that times out exits NOT_CHECKED (4): never STALE, never a pass."""
    res = _merge_tree_with_checkers(fx, ledger="import time; time.sleep(5)\n")
    assert res.returncode == merge_tree_state.NOT_CHECKED == 4, (res.returncode, res.stderr)
    assert "timed out" in res.stderr, res.stderr
    assert "NOT CHECKED" in res.stderr, res.stderr
    assert "elapsed" in res.stderr and "1-min load" in res.stderr, res.stderr
    assert "PULP_MERGE_TREE_CHECK_TIMEOUT=" in res.stderr, res.stderr
    assert merge_tree_state.STALE not in res.stderr, res.stderr


def case_a_real_failure_outranks_a_timeout(fx: Fixture) -> None:
    """One check timing out cannot hide another check's real failure."""
    res = _merge_tree_with_checkers(fx, ledger="import time; time.sleep(5)\n",
                                    families="raise SystemExit(1)\n")
    assert res.returncode == 1, (res.returncode, res.stderr)
    assert merge_tree_state.STALE in res.stderr, res.stderr


def case_an_invalid_check_fails(fx: Fixture) -> None:
    """A check that reports INVALID and exits 1 fails the run (exit 1)."""
    res = _merge_tree_with_checkers(
        fx, families="import sys; print('agent-capabilities: INVALID: stale fingerprint', "
                     "file=sys.stderr); raise SystemExit(1)\n")
    assert res.returncode == 1, (res.returncode, res.stderr)
    assert "INVALID" in res.stderr, res.stderr


def case_the_overall_bound_is_advisory_not_a_pass_or_a_stale_verdict(fx: Fixture) -> None:
    """A check still running at the bound exits BOUND_EXCEEDED (5), well before
    its own timeout, never STALE and never 0."""
    fx.setup()
    path = "tools/scripts/vellum_inheritance_ledger_check.py"
    checker = fx.repo / path
    checker.parent.mkdir(parents=True, exist_ok=True)
    checker.write_text("import time; time.sleep(60)\n", encoding="utf-8")
    fx.git("add", path)
    fx.git("commit", "-qm", "slow checker")
    started = time.monotonic()
    res = subprocess.run(
        [sys.executable, str(MERGE_TREE_STATE), "--repo-root", str(fx.repo),
         "--base", "origin/main", "--head", "HEAD", "--overall-bound", "5"],
        cwd=fx.repo, capture_output=True, text=True, encoding="utf-8", timeout=55,
    )
    assert res.returncode == merge_tree_state.BOUND_EXCEEDED == 5, (res.returncode, res.stderr)
    assert time.monotonic() - started < 45
    assert "NOT CHECKED" in res.stderr and "ADVISORY" in res.stderr, res.stderr
    assert merge_tree_state.STALE not in res.stderr, res.stderr


def case_a_real_failure_still_refuses_under_the_bound(fx: Fixture) -> None:
    """The bound does not hide a failure that finished inside it."""
    fx.setup()
    path = "tools/scripts/vellum_inheritance_ledger_check.py"
    checker = fx.repo / path
    checker.parent.mkdir(parents=True, exist_ok=True)
    checker.write_text("raise SystemExit(1)\n", encoding="utf-8")
    fx.git("add", path)
    fx.git("commit", "-qm", "failing checker")
    res = subprocess.run(
        [sys.executable, str(MERGE_TREE_STATE), "--repo-root", str(fx.repo),
         "--base", "origin/main", "--head", "HEAD", "--overall-bound", "120"],
        cwd=fx.repo, capture_output=True, text=True, encoding="utf-8", timeout=125,
    )
    assert res.returncode == 1, (res.returncode, res.stderr)
    assert merge_tree_state.STALE in res.stderr, res.stderr


def _make_checkout_slow(fx: Fixture) -> None:
    """A smudge filter that sleeps keeps `git worktree add` inside its checkout,
    where git holds the "initializing" lock."""
    fx.commit(".gitattributes", "*.slow filter=slow\n", "attrs")
    fx.commit("a.slow", "x\n", "slow file")
    fx.git("config", "filter.slow.smudge", "sleep 60; cat")


def case_an_interrupted_worktree_add_leaves_no_record_or_directory(fx: Fixture) -> None:
    """A bound hit while `git worktree add` runs must not leave a locked
    "initializing" record or its directory in the shared repo."""
    fx.setup()
    _make_checkout_slow(fx)
    target = Path(tempfile.mkdtemp(prefix="pulp-merge-tree-", dir=fx.tmp))
    started = time.monotonic()
    res = merge_tree_state.add_worktree(fx.repo, target, "HEAD", 3.0)
    assert res is None, "the slow add should have hit the timeout"
    assert time.monotonic() - started < 30
    assert "locked" in fx.git("worktree", "list", "--porcelain"), "the add should leave a locked record"
    merge_tree_state.remove_worktree(fx.repo, target)
    assert str(target) not in fx.git("worktree", "list", "--porcelain")
    assert not target.exists(), target
    leftovers = list((fx.repo / ".git" / "worktrees").glob("*")) if (fx.repo / ".git" / "worktrees").exists() else []
    assert leftovers == [], leftovers


def case_the_overall_bound_during_the_add_exits_not_checked_and_cleans_up(fx: Fixture) -> None:
    fx.setup()
    _make_checkout_slow(fx)
    res = subprocess.run(
        [sys.executable, str(MERGE_TREE_STATE), "--repo-root", str(fx.repo),
         "--base", "origin/main", "--head", "HEAD", "--overall-bound", "3"],
        cwd=fx.repo, capture_output=True, text=True, encoding="utf-8", timeout=55)
    assert res.returncode == 5, (res.returncode, res.stderr)
    assert fx.git("worktree", "list", "--porcelain").count("worktree ") == 1, fx.git("worktree", "list")
    assert not list(fx.repo.parent.glob("pulp-merge-tree-*")), list(fx.repo.parent.glob("pulp-merge-tree-*"))



def case_the_check_bound_holds_when_a_descendant_keeps_the_pipes_open(fx: Fixture) -> None:
    """A checker's child that inherits stdout/stderr must not outlive the bound."""
    code = "import subprocess,sys,time; subprocess.Popen([sys.executable,'-c','import time; time.sleep(60)']); time.sleep(60)"
    start = time.monotonic()
    try:
        merge_tree_state._run_grouped([sys.executable, "-c", code], Path.cwd(), dict(os.environ), 1.0)
    except subprocess.TimeoutExpired:
        pass
    else:
        raise AssertionError("the checker was expected to time out")
    elapsed = time.monotonic() - start
    assert elapsed < 15, f"bound not enforced: {elapsed:.1f}s"


def case_cancellation_reaps_checkout_before_removing_its_worktree(fx: Fixture) -> None:
    """Deliver real signals inside add's communicate and observe teardown order."""
    import signal
    from unittest import mock

    fx.setup()
    real_popen = subprocess.Popen
    real_remove = merge_tree_state.remove_worktree
    for signum in (signal.SIGINT, signal.SIGTERM):
        children = []
        events = []

        def popen(*args, **kwargs):
            proc = real_popen(*args, **kwargs)
            if "worktree" in proc.args and "add" in proc.args:
                children.append(proc)
                communicate = proc.communicate

                def cancel_once(*a, **kw):
                    proc.communicate = communicate
                    os.kill(os.getpid(), signum)
                    raise AssertionError("signal did not interrupt checkout")

                proc.communicate = cancel_once
            return proc

        def remove(root, path):
            events.append("cleanup")
            assert children and children[-1].returncode is not None, "cleanup preceded checkout reap"
            real_remove(root, path)

        try:
            with mock.patch.object(subprocess, "Popen", side_effect=popen), \
                 mock.patch.object(merge_tree_state, "remove_worktree", side_effect=remove):
                try:
                    merge_tree_state.main(["--repo-root", str(fx.repo)])
                except SystemExit as exc:
                    assert exc.code == 128 + signum, exc.code
                else:
                    raise AssertionError("cancellation was swallowed")
            assert events == ["cleanup"], events
            assert fx.git("worktree", "list", "--porcelain").count("worktree ") == 1
            assert not list(fx.tmp.glob("pulp-merge-tree-*"))
        finally:
            # Also reap on the deliberately broken control implementation.
            for proc in children:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                proc.communicate()
            for path in fx.tmp.glob("pulp-merge-tree-*"):
                real_remove(fx.repo, path)


def case_the_capability_check_runs_only_when_the_range_touches_its_inputs(fx: Fixture) -> None:
    fx.setup()
    base = fx.git("rev-parse", "origin/main")
    head = fx.commit("docs/readme.txt", "x\n", "docs only")
    assert merge_tree_state._touches_capability_inputs(fx.repo, base, head) is False
    head2 = fx.commit("core/state/include/pulp/state/x.hpp", "// h\n", "header")
    assert merge_tree_state._touches_capability_inputs(fx.repo, base, head2) is True
    assert merge_tree_state._touches_capability_inputs(fx.repo, "nonexistent-ref", head2) is True


def case_both_capability_triggers_cover_manifest_data_and_helpers(fx: Fixture) -> None:
    fx.setup()
    hook = HOOK.read_text(encoding="utf-8")
    trigger = next(line for line in hook.splitlines()
                   if 'elif git diff --name-only "$capability_base"' in line)
    pattern = trigger.split("grep -qE '", 1)[1].split("'", 1)[0]
    paths = (
        "tools/dsp_vocabulary.py",
        "docs/status/forge-catalog.json",
        "test/test_agent_capability_compile.cpp",
        "tools/scripts/json_schema_lite.py",
        "tools/scripts/gate_common.py",
        "tools/scripts/agent_capability_manifest.py",
        "core/signal/include/pulp/signal/test.hpp",
        "tools/agent-capabilities/history/test.json",
        "docs/status/agent-capabilities.json",
        "docs/status/agent-capability-surface/test.json",
        "docs/readme.txt",
    )
    for path in paths:
        # Compare each change with its own parent: an earlier matching path
        # must not hide a missing dependency later in the table.
        base = fx.git("rev-parse", "HEAD")
        head = fx.commit(path, "fixture\n", "change one capability input")
        expected = path != "docs/readme.txt"
        assert merge_tree_state._touches_capability_inputs(fx.repo, base, head) is expected, path
        result = subprocess.run(["grep", "-qE", pattern], input=path + "\n", text=True, encoding="utf-8")
        assert result.returncode == (0 if expected else 1), path


def case_cheap_unrunnable_checks_come_before_the_slow_ones(fx: Fixture) -> None:
    src = MERGE_TREE_STATE.read_text(encoding="utf-8")
    body = src[src.index("checks: list[tuple[str, list[str]]] = []"):src.index("failed: list[str]")]
    order = [body.index(n) for n in ('"vellum-inheritance-ledger"', '"unregistered-tests"',
                                     '"changed-surface-script-families-drift"', '"agent-capability-manifest"')]
    assert order == sorted(order), order


def case_a_not_checked_merge_tree_is_recorded_and_named_in_the_verdict(fx: Fixture) -> None:
    hook = (ROOT / ".githooks/pre-push").read_text(encoding="utf-8")
    five = hook[hook.index("            5) echo"):hook.index("            3) echo")]
    assert 'prepush_receipt_note skipped merge-tree-script-state' in five and "_prepush_merge_tree_not_checked=1" in five, five
    four = hook[hook.index("            4)"):hook.index("            5) echo")]
    assert 'prepush_receipt_note skipped merge-tree-script-state' in four, four
    assert "    _prepush_final_verdict_line\n    exit 0" in hook
    start = hook.index("_prepush_final_verdict_line() {")
    func = hook[start:hook.index("\n}\n", start) + 3]
    def line(**env: str) -> str:
        script = func + "\n_prepush_final_verdict_line\n"
        res = subprocess.run(["bash", "-c", script], capture_output=True, text=True, encoding="utf-8",
                             env={"PATH": os.environ["PATH"], **env})
        return res.stderr.strip()
    assert line() == "[pre-push] gates clean."
    both = line(_prepush_merge_tree_not_checked="1", _prepush_fixtures_not_checked="a, b")
    assert both.startswith("[pre-push] gates passed except ") and "merge-tree script-state NOT CHECKED" in both \
        and "fixture tests: a, b NOT CHECKED" in both and "clean" not in both, both
    triple = line(_prepush_merge_tree_not_checked="1", _prepush_fixtures_not_checked="a",
                  _prepush_diff_cover_refused="1")
    assert "diff coverage: NOT CHECKED" in triple and "merge-tree script-state NOT CHECKED" in triple \
        and "fixture tests: a NOT CHECKED" in triple and triple.startswith("[pre-push] gates passed except"), triple
    only_mt = line(_prepush_merge_tree_not_checked="1")
    assert "merge-tree script-state NOT CHECKED" in only_mt and "gates clean" not in only_mt, only_mt


def case_advisory_merge_tree_outcomes_are_recorded_in_the_verdict(fx: Fixture) -> None:
    """An advisory error must not be reported as a fully clean push."""
    hook = (ROOT / ".githooks/pre-push").read_text(encoding="utf-8")
    c0 = hook.index('case "$_merge_tree_rc" in')
    case = hook[c0:hook.index("\n        esac", c0) + len("\n        esac")]
    start = hook.index("_prepush_final_verdict_line() {")
    func = hook[start:hook.index("\n}\n", start) + 3]
    for rc in (2, 3, 9):
        script = f"""
prepush_receipt_note() {{ :; }}
MERGE_TREE_BASE=origin/main
_merge_tree_rc={rc}; _prepush_merge_tree_not_checked=0
{case}
{func}
_prepush_final_verdict_line
"""
        res = subprocess.run(["bash", "-c", script], capture_output=True, text=True, encoding="utf-8")
        assert "merge-tree script-state NOT CHECKED" in res.stderr, (rc, res.stderr)
        assert "gates clean." not in res.stderr, (rc, res.stderr)


def _families_fast_path_run(fx: Fixture, merge_tree_rc: int, families_rc: int = 0, allow: str = "0"):
    """Run the hook's real merge-tree exit handling and then its real families
    step, with stubbed gates. Returns (families_ran, prepush_failed, exited_early)."""
    hook = (ROOT / ".githooks/pre-push").read_text(encoding="utf-8")
    c0 = hook.index('case "$_merge_tree_rc" in')
    case = hook[c0:hook.index("\n        esac", c0) + len("\n        esac")]
    f0 = hook.index('if [ -f "$SURFACE_FAMILIES" ]')
    f1 = hook.index('gate_could_not_run "changed_surface_script_families_static"', f0)
    fam = hook[f0:hook.index("\nfi\n", f1) + 4]
    marker = fx.tmp / "families-ran"
    marker.unlink(missing_ok=True)
    script = f"""
prepush_receipt_note() {{ :; }}
run_gate_captured() {{ echo ran >> {str(marker)!r}; return {families_rc}; }}
prepush_fail() {{ echo PREPUSH_FAIL; }}
gate_could_not_run() {{ echo COULD_NOT_RUN; }}
SURFACE_FAMILIES={str(marker.parent / "families.py")!r}; : > "$SURFACE_FAMILIES"
PYTHON=py; ROOT=.; BASE=origin/main; MERGE_TREE_BASE=origin/main; MERGE_TREE_BOUND=30
PULP_PREPUSH_ALLOW_NOT_CHECKED={allow}
_merge_tree_clean=0; _prepush_merge_tree_not_checked=0; _merge_tree_rc={merge_tree_rc}
{case}
{fam}
echo DONE
"""
    res = subprocess.run(["bash", "-c", script], capture_output=True, text=True, encoding="utf-8")
    return marker.exists(), "PREPUSH_FAIL" in res.stdout, "DONE" not in res.stdout


def case_a_clean_merge_tree_suppresses_the_duplicate_families_check(fx: Fixture) -> None:
    ran, failed, early = _families_fast_path_run(fx, 0)
    assert (ran, failed, early) == (False, False, False), (ran, failed, early)


def case_every_other_merge_tree_outcome_keeps_the_families_check(fx: Fixture) -> None:
    # 2 internal error (advisory), 3 conflict (advisory), 4 not checked with the
    # override, 5 bound ran out (advisory), and an unknown code.
    for rc, allow in ((2, "0"), (3, "0"), (4, "1"), (5, "0"), (9, "0")):
        ran, failed, early = _families_fast_path_run(fx, rc, allow=allow)
        assert ran and not failed and not early, (rc, ran, failed, early)


def case_a_failing_families_fallback_refuses_the_push(fx: Fixture) -> None:
    for rc in (3, 5):
        ran, failed, early = _families_fast_path_run(fx, rc, families_rc=1)
        assert ran and failed, (rc, ran, failed)
    ran, failed, _ = _families_fast_path_run(fx, 5, families_rc=2)
    assert ran and failed
    # After a clean merge-tree the duplicate is not run, so it cannot refuse.
    ran, failed, _ = _families_fast_path_run(fx, 0, families_rc=1)
    assert not ran and not failed


def case_the_check_timeout_scales_with_load(fx: Fixture) -> None:
    """60 s floor, scaled up past one runnable task per core, capped."""
    from unittest import mock
    with mock.patch.dict(os.environ, {}, clear=False):
        os.environ.pop("PULP_MERGE_TREE_CHECK_TIMEOUT", None)
        with mock.patch.object(os, "cpu_count", return_value=8):
            with mock.patch.object(os, "getloadavg", return_value=(4.0, 0, 0)):
                assert merge_tree_state._check_timeout() == 60.0
            with mock.patch.object(os, "getloadavg", return_value=(20.0, 0, 0)):
                assert merge_tree_state._check_timeout() == 180.0  # 2.5/core
            with mock.patch.object(os, "getloadavg", return_value=(8.0, 0, 0)):
                assert merge_tree_state._check_timeout() == 60.0  # 1/core
            with mock.patch.object(os, "getloadavg", return_value=(0.0, 0, 0)):
                assert merge_tree_state._check_timeout() == 60.0  # idle
            with mock.patch.object(os, "getloadavg", return_value=(800.0, 0, 0)):
                assert merge_tree_state._check_timeout() == merge_tree_state.MAX_CHECK_TIMEOUT == 240.0
        os.environ["PULP_MERGE_TREE_CHECK_TIMEOUT"] = "7"
        assert merge_tree_state._check_timeout() == 7.0


def case_a_timed_out_check_is_retried_once_with_double_the_limit(fx: Fixture) -> None:
    """A check slower than its limit but within twice it passes on the retry;
    one slower than both stays unavailable after exactly two attempts."""
    counter = fx.tmp / "attempts.txt"
    counter.write_text("", encoding="utf-8")
    body = (f"import time; open({str(counter)!r}, 'a').write('x'); time.sleep(%s)")
    env = dict(os.environ)
    slow_ok = [sys.executable, "-c", body % "1.5"]
    assert merge_tree_state._run(slow_ok, fx.tmp, env, 1.0) == 0
    assert counter.read_text(encoding="utf-8") == "xx"
    counter.write_text("", encoding="utf-8")
    too_slow = [sys.executable, "-c", body % "6"]
    assert merge_tree_state._run(too_slow, fx.tmp, env, 1.0) is merge_tree_state.UNAVAILABLE
    assert counter.read_text(encoding="utf-8") == "xx"
    counter.write_text("", encoding="utf-8")
    assert merge_tree_state._run([sys.executable, "-c", body % "0"], fx.tmp, env, 1.0) == 0
    assert counter.read_text(encoding="utf-8") == "x"


def case_gates_and_pre_push_fail_on_not_checked(fx: Fixture) -> None:
    """Both callers treat exit 4 as a failure, not an advisory pass."""
    gates = (ROOT / "tools/scripts/gates.sh").read_text(encoding="utf-8")
    call = gates[gates.index('"$MERGE_TREE_SCRIPT_STATE" --repo-root'):]
    assert 'exit "$_merge_tree_rc"' in call[:600], call[:600]
    hook = (ROOT / ".githooks/pre-push").read_text(encoding="utf-8")
    block = hook[hook.index("_merge_tree_rc=$?"):]
    block = block[:block.index("esac")]
    four = block[block.index("            4)"):]
    assert "exit 1" in four and "PULP_PREPUSH_ALLOW_NOT_CHECKED" in four, four


def case_merge_tree_conflict_refuses(fx: Fixture) -> None:
    """A real merge-tree conflict is refused before any script check runs."""
    repo = fx.tmp / "tree-state-repo"
    repo.mkdir()
    def g(*args: str) -> str:
        return subprocess.run(["git", *args], cwd=repo, check=True,
                              capture_output=True, text=True, encoding="utf-8").stdout.strip()
    g("init", "-q", "-b", "main")
    g("config", "user.email", "test@example.invalid")
    g("config", "user.name", "test")
    (repo / "marker.txt").write_text("base\n", encoding="utf-8")
    g("add", "."); g("commit", "-qm", "base")
    g("branch", "feature")
    (repo / "marker.txt").write_text("main\n", encoding="utf-8")
    g("commit", "-qam", "main change")
    g("checkout", "-q", "feature")
    (repo / "marker.txt").write_text("feature\n", encoding="utf-8")
    g("commit", "-qam", "feature change")
    base = g("rev-parse", "main")
    env = {**os.environ, "GIT_AUTHOR_NAME": "test", "GIT_AUTHOR_EMAIL": "test@example.invalid",
           "GIT_COMMITTER_NAME": "test", "GIT_COMMITTER_EMAIL": "test@example.invalid"}
    res = subprocess.run([sys.executable, str(MERGE_TREE_STATE), "--repo-root", str(repo),
                          "--base", base, "--head", "HEAD"], cwd=repo, env=env,
                         capture_output=True, text=True, encoding="utf-8")
    assert res.returncode == merge_tree_state.CONFLICT, (res.returncode, res.stdout, res.stderr)
    assert "your branch is stale against main; merge origin/main and regenerate" in res.stderr


CASES = [v for k, v in sorted(globals().items()) if k.startswith("case_")]


def main() -> int:
    failures = []
    for case in CASES:
        with tempfile.TemporaryDirectory(prefix="refresh-push-") as d:
            try:
                case(Fixture(Path(d)))
                print(f"PASS {case.__name__}")
            except AssertionError as exc:
                failures.append(case.__name__)
                print(f"FAIL {case.__name__}: {exc}")
    # Control: a suite that collected nothing would pass vacuously.
    if len(CASES) < 24:
        print(f"FAIL collected only {len(CASES)} cases")
        return 1
    print(f"{len(CASES) - len(failures)}/{len(CASES)} passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
