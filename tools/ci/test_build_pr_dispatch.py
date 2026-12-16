#!/usr/bin/env python3
"""build.yml's `pr_number` dispatch tests the pull request's merge ref.

The fleet App moves an approved head to the full lane by dispatching
build.yml. Without `pr_number` a dispatch tests the bare branch head, so a
head that is behind main fails freshness checks, and its Linux leg asks for an
operator runner nothing serves. With it the run binds the dispatch to the pull
request's head, checks out refs/pull/<n>/merge, records the ref and merge sha
it tested, and routes Linux as a pull_request run does. Without it nothing
changes. Runs the workflow's own bash and resolver, against a fake `gh` and a
throwaway git repository.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import re
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / ".github/workflows/build.yml"
REPO = "Generous-Corp/pulp"
CLASSIFY_REF = "${{ steps.pr_dispatch.outputs.tested_sha || '' }}"
BUILD_REF = "${{ needs.classify.outputs.tested_sha || '' }}"
PR_DISPATCH = "github.event_name == 'workflow_dispatch' && inputs.pr_number != ''"
LOCAL_LINUX = ["self-hosted", "Linux", "X64", "pulp-build-linux-x64", "pulp-host-macpro"]

# Answers `gh api <path>` from FAKE_GH_ANSWERS ({path-substring: body}); a
# body of "!FAIL" exits non-zero.
FAKE_GH = """#!/usr/bin/env python3
import json, os, sys
answers = json.loads(os.environ["FAKE_GH_ANSWERS"])
text = " ".join(sys.argv[1:])
for key, body in answers.items():
    if key in text:
        if body == "!FAIL":
            sys.stderr.write("HTTP 404: Not Found\\n")
            sys.exit(1)
        sys.stdout.write(body)
        break
"""


def workflow() -> dict:
    return yaml.safe_load(BUILD.read_text(encoding="utf-8"))


def steps(job: str) -> dict[str, dict]:
    return {step.get("name") or step.get("id") or step.get("uses"): step
            for step in workflow()["jobs"][job]["steps"]}


def bash(script: str, env: dict[str, str]) -> tuple[subprocess.CompletedProcess, dict[str, str]]:
    with tempfile.TemporaryDirectory() as tmp:
        output, summary = Path(tmp) / "output", Path(tmp) / "summary"
        output.write_text("", encoding="utf-8")
        summary.write_text("", encoding="utf-8")
        proc = subprocess.run(["bash", "-c", script],
                              env={**os.environ, "GITHUB_OUTPUT": str(output),
                                   "GITHUB_STEP_SUMMARY": str(summary), **env},
                              cwd=env.get("PWD_OVERRIDE", tmp), capture_output=True,
                              text=True, encoding="utf-8", check=False)
        outputs = dict(line.split("=", 1) for line in output.read_text(encoding="utf-8").splitlines())
        outputs["<summary>"] = summary.read_text(encoding="utf-8")
        return proc, outputs


def merge_repo(tmp: Path) -> dict[str, str]:
    """A repository whose HEAD merges `topic` onto a `main` that moved."""
    def git(*args: str) -> str:
        return subprocess.run(["git", "-C", str(tmp), *args], check=True, capture_output=True,
                              text=True, encoding="utf-8",
                              env={**os.environ, "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t",
                                   "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t"}).stdout.strip()
    git("init", "-q", "-b", "main")
    git("commit", "-q", "--allow-empty", "-m", "base")
    git("checkout", "-q", "-b", "topic")
    git("commit", "-q", "--allow-empty", "-m", "head")
    head = git("rev-parse", "HEAD")
    git("checkout", "-q", "main")
    git("commit", "-q", "--allow-empty", "-m", "main moved")
    base = git("rev-parse", "HEAD")
    git("merge", "-q", "--no-ff", "-m", "merge", "topic")
    return {"head": head, "base": base, "merge": git("rev-parse", "HEAD")}


class InputAndCheckoutTest(unittest.TestCase):
    def test_the_input_is_an_optional_string(self) -> None:
        triggers = workflow().get("on", workflow().get(True, {}))
        pr_number = triggers["workflow_dispatch"]["inputs"]["pr_number"]
        self.assertEqual((pr_number["type"], pr_number["default"], pr_number["required"]),
                         ("string", "", False))

    def test_both_jobs_check_out_the_one_bound_merge_commit(self) -> None:
        # Resolved once, in classify's bind step; build checks out classify's
        # output. Neither checks out the moving refs/pull/<n>/merge.
        jobs = workflow()["jobs"]
        checkouts = {job: next(step for step in jobs[job]["steps"]
                               if str(step.get("uses", "")).startswith("actions/checkout"))
                     for job in ("classify", "build")}
        self.assertEqual(checkouts["classify"]["with"]["ref"], CLASSIFY_REF)
        self.assertEqual(checkouts["build"]["with"]["ref"], BUILD_REF)
        outputs = jobs["classify"]["outputs"]
        for name in ("tested_ref", "tested_sha", "merged_base"):
            self.assertEqual(outputs[name], f"${{{{ steps.pr_dispatch.outputs.{name} }}}}")
        self.assertIn("classify", jobs["build"]["needs"])
        self.assertNotIn("refs/pull/{0}/merge", BUILD.read_text(encoding="utf-8"))

    def test_the_bind_runs_before_classify_checks_anything_out(self) -> None:
        first = workflow()["jobs"]["classify"]["steps"][0]
        self.assertEqual((first["name"], first["id"]), ("Bind the pull-request dispatch to its head",
                                                       "pr_dispatch"))
        self.assertEqual(first["if"], PR_DISPATCH)
        self.assertNotIn("Bind the pull-request dispatch to its head", steps("resolve-provider"))

    def test_the_tested_ref_is_verified_and_recorded_before_anything_uses_the_tree(self) -> None:
        names = [step.get("name") for step in workflow()["jobs"]["build"]["steps"]]
        checkout = next(i for i, step in enumerate(workflow()["jobs"]["build"]["steps"])
                        if str(step.get("uses", "")).startswith("actions/checkout"))
        self.assertEqual(names[checkout + 1], "Verify the tested merge ref")
        self.assertTrue(names[checkout + 2].startswith("Tested ${{ steps.tested.outputs.tested_ref }}"))
        self.assertEqual(names[checkout + 3], "Fetch protected capability base")
        verify = steps("build")["Verify the tested merge ref"]
        self.assertEqual(verify["if"], PR_DISPATCH)
        self.assertEqual(
            steps("build")["Fetch protected capability base"]["env"]["PULP_CAPABILITY_PR_BASE_SHA"],
            "${{ github.event.pull_request.base.sha || steps.tested.outputs.merged_base }}")


class VerifyMergeRefTest(unittest.TestCase):
    """The verify step's own bash, on a real merge commit."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.script = steps("build")["Verify the tested merge ref"]["run"]

    def test_a_merge_of_this_head_is_recorded(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            shas = merge_repo(Path(tmp))
            proc, outputs = bash(self.script, {"GITHUB_SHA": shas["head"], "BOUND_SHA": shas["merge"],
                                               "TESTED_REF": "refs/pull/7/merge", "PWD_OVERRIDE": tmp})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual((outputs["tested_ref"], outputs["tested_sha"], outputs["merged_base"]),
                         ("refs/pull/7/merge", shas["merge"], shas["base"]))
        self.assertIn(f"| tested_sha | `{shas['merge']}` |", outputs["<summary>"])

    def test_a_merge_of_another_head_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            shas = merge_repo(Path(tmp))
            proc, outputs = bash(self.script, {"GITHUB_SHA": "f" * 40, "BOUND_SHA": shas["merge"],
                                               "TESTED_REF": "refs/pull/7/merge", "PWD_OVERRIDE": tmp})
        self.assertEqual(proc.returncode, 1)
        self.assertIn("does not merge this run's head", proc.stdout)
        self.assertNotIn("tested_sha", outputs)

    def test_a_checkout_other_than_the_bound_sha_fails(self) -> None:
        # Belt and braces: build re-checks classify's binding.
        with tempfile.TemporaryDirectory() as tmp:
            shas = merge_repo(Path(tmp))
            for bound in ("e" * 40, ""):
                with self.subTest(bound=bound):
                    proc, outputs = bash(self.script, {"GITHUB_SHA": shas["head"], "BOUND_SHA": bound,
                                                       "TESTED_REF": "refs/pull/7/merge",
                                                       "PWD_OVERRIDE": tmp})
                    self.assertEqual(proc.returncode, 1)
                    self.assertIn("not the merge commit classify bound", proc.stdout)
                    self.assertNotIn("tested_sha", outputs)

    def test_it_reads_the_binding_from_classify(self) -> None:
        env = steps("build")["Verify the tested merge ref"]["env"]
        self.assertEqual(env["BOUND_SHA"], "${{ needs.classify.outputs.tested_sha }}")
        self.assertEqual(env["TESTED_REF"], "${{ needs.classify.outputs.tested_ref }}")


class ClassifyBaseTest(unittest.TestCase):
    """classify diffs a PR dispatch's merge commit against its bound base."""

    START = 'if [ "$EVENT_NAME" = workflow_dispatch ] && [ -n "${DISPATCH_PR_NUMBER:-}" ]; then'

    @classmethod
    def setUpClass(cls) -> None:
        step = next(s for s in workflow()["jobs"]["classify"]["steps"] if s.get("id") == "classify")
        cls.env = step["env"]
        lines = step["run"].splitlines()
        start = next(i for i, line in enumerate(lines) if line.strip() == cls.START)
        end = next(i for i in range(start, len(lines)) if lines[i].strip() == "fi")
        cls.snippet = "\n".join(lines[start:end + 1])

    def _base(self, event: str, pr_number: str, merged_base: str) -> str:
        script = f"set -euo pipefail\nbase=origin/main\n{self.snippet}\necho \"BASE=$base\""
        proc, _ = bash(script, {"EVENT_NAME": event, "DISPATCH_PR_NUMBER": pr_number,
                                "DISPATCH_MERGED_BASE": merged_base})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return next(line for line in proc.stdout.splitlines() if line.startswith("BASE="))[5:]

    def test_a_pr_dispatch_diffs_against_the_bound_base(self) -> None:
        self.assertEqual(self.env["DISPATCH_MERGED_BASE"], "${{ steps.pr_dispatch.outputs.merged_base }}")
        self.assertEqual(self._base("workflow_dispatch", "7", "c" * 40), "c" * 40)
        # Not a PR dispatch: the resolver's base stands.
        self.assertEqual(self._base("workflow_dispatch", "", ""), "origin/main")
        self.assertEqual(self._base("pull_request", "7", "c" * 40), "origin/main")
        # No bound base: no sha, so the caller requires the native build.
        self.assertEqual(self._base("workflow_dispatch", "7", ""), "")


class BindingTest(unittest.TestCase):
    """classify's bind step: the pull request, its head and its merge commit."""

    HEAD, MERGE, BASE = "a" * 40, "d" * 40, "c" * 40

    @classmethod
    def setUpClass(cls) -> None:
        cls.step = steps("classify")["Bind the pull-request dispatch to its head"]

    def _pull(self, state="open", repo=REPO, ref="topic", head=None, merge=None, mergeable="true"):
        merge = self.MERGE if merge is None else merge
        return f"{state} {repo} {ref} {head or self.HEAD} {merge} {mergeable}\n"

    def _run(self, pull: str, parents: str | None = None, pr_number: str = "7",
             ref_name: str = "topic", default_branch: str = "main",
             protected: str = "false\n", rules: str = "0\n"):
        # First match wins, so the rules path goes before the branch path.
        answers = {"/rules/branches/": rules, "/branches/": protected, "/pulls/": pull,
                   "/commits/": parents if parents is not None else f"{self.BASE} {self.HEAD}\n"}
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp) / "bin"
            bin_dir.mkdir()
            (bin_dir / "gh").write_text(FAKE_GH, encoding="utf-8")
            (bin_dir / "gh").chmod(0o755)
            # The wait for GitHub's mergeability is real time; tests skip it.
            # Actions substitutes the token expression before bash runs.
            script = (self.step["run"].replace("sleep $((attempt * 5))", ":")
                      .replace("${{ github.token }}", "x"))
            return bash(script, {
                "PATH": f"{bin_dir}{os.pathsep}{os.environ['PATH']}",
                "FAKE_GH_ANSWERS": json.dumps(answers), "DISPATCH_PR_NUMBER": pr_number,
                "GITHUB_REPOSITORY": REPO, "GITHUB_REF_NAME": ref_name, "GITHUB_SHA": self.HEAD,
                "DEFAULT_BRANCH": default_branch, "GH_TOKEN": "x"})

    def test_it_runs_only_on_a_pr_dispatch(self) -> None:
        self.assertEqual(self.step["if"], PR_DISPATCH)
        # The token reaches its reads only, never the job's env.
        self.assertNotIn("GH_TOKEN", self.step.get("env", {}))

    def test_a_dispatch_on_the_pull_requests_head_binds_its_merge_commit(self) -> None:
        proc, outputs = self._run(self._pull())
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual((outputs["tested_ref"], outputs["tested_sha"], outputs["merged_base"]),
                         ("refs/pull/7/merge", self.MERGE, self.BASE))

    def test_a_protected_or_release_ref_is_refused(self) -> None:
        for case, kwargs in (
                ("release branch", {"ref_name": "release/1.2"}),
                ("classic protection", {"protected": "true\n"}),
                ("a ruleset applies", {"rules": "2\n"}),
                ("protection unreadable", {"protected": "!FAIL"}),
                ("rules unreadable", {"rules": "!FAIL"})):
            with self.subTest(case=case):
                ref_name = kwargs.get("ref_name", "topic")
                proc, outputs = self._run(self._pull(ref=ref_name), **kwargs)
                self.assertEqual(proc.returncode, 1, proc.stdout)
                self.assertNotIn("tested_sha", outputs)

    def test_a_dispatch_on_the_default_branch_is_refused(self) -> None:
        # Its caches would land in the default branch's scope. Even a pull
        # request headed by main itself (into develop/**) is refused.
        for ref_name, default_branch in (("main", "main"), ("topic", "")):
            with self.subTest(ref_name=ref_name, default_branch=default_branch):
                proc, outputs = self._run(self._pull(ref=ref_name), ref_name=ref_name,
                                          default_branch=default_branch)
                self.assertEqual(proc.returncode, 1, proc.stdout)
                self.assertNotIn("tested_sha", outputs)
        self.assertEqual(self.step["env"]["DEFAULT_BRANCH"],
                         "${{ github.event.repository.default_branch }}")

    def test_anything_else_fails_closed(self) -> None:
        cases = (
            ("closed", self._pull(state="closed"), None, "7"),
            ("fork head", self._pull(repo="someone/pulp"), None, "7"),
            ("another branch", self._pull(ref="other"), None, "7"),
            ("head moved", self._pull(head="b" * 40), None, "7"),
            ("unreadable", "!FAIL", None, "7"),
            ("not digits", self._pull(), None, "7; rm -rf /"),
            ("zero", self._pull(), None, "0"),
            ("conflicting", self._pull(mergeable="false"), None, "7"),
            ("never computed", self._pull(mergeable="null"), None, "7"),
            ("no merge commit", self._pull(merge=""), None, "7"),
            ("merges another head", self._pull(), f"{self.BASE} {'b' * 40}\n", "7"),
            ("head as first parent", self._pull(), f"{self.HEAD} {self.BASE}\n", "7"),
            ("three parents", self._pull(), f"{self.BASE} {self.HEAD} {'e' * 40}\n", "7"),
            ("one parent", self._pull(), f"{self.HEAD}\n", "7"),
            ("unreadable merge commit", self._pull(), "!FAIL", "7"),
        )
        for case, pull, parents, pr_number in cases:
            with self.subTest(case=case):
                proc, outputs = self._run(pull, parents, pr_number)
                self.assertEqual(proc.returncode, 1, proc.stdout)
                self.assertNotIn("tested_sha", outputs)


class LinuxRoutingTest(unittest.TestCase):
    """The real resolver: a PR dispatch routes Linux as a pull_request run."""

    @classmethod
    def setUpClass(cls) -> None:
        for step in workflow()["jobs"]["resolve-provider"]["steps"]:
            body = step.get("run", "")
            if "matrix_json=" in body:
                cls.resolver = textwrap.dedent(body.split("python3 - <<'PY'", 1)[1].rsplit("PY", 1)[0])
                cls.env = step["env"]
                return
        raise AssertionError("resolve-provider matrix step not found")

    def _legs(self, event: str, run_macos: str, pr_number: str = "") -> list[str]:
        """Leg keys the resolver emits for an event with the given run_macos input."""
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("GITHUB_", "PULP_", "EXPLICIT_", "NAMESPACE_"))}
        env.update({
            "REQUESTED_PROVIDER": "github-hosted", "GITHUB_EVENT_NAME": event,
            "PR_HEAD_REPO": REPO if event == "pull_request" else "",
            "GITHUB_REPOSITORY": REPO, "GITHUB_WORKSPACE": str(ROOT),
            "WORKFLOW_REF": f"{REPO}/.github/workflows/build.yml@refs/heads/topic",
            "EXPLICIT_LINUX_RUNNER_SELECTOR_JSON":
                json.dumps(LOCAL_LINUX) if event == "workflow_dispatch" else "",
            "EXPLICIT_WINDOWS_RUNNER_SELECTOR_JSON": "",
            "CONFIGURED_LINUX_RUNNER_SELECTOR_JSON": json.dumps(LOCAL_LINUX),
            "WORKFLOW_DISPATCH_LINUX_SELECTOR": "", "DISPATCH_PR_NUMBER": pr_number,
            "WORKFLOW_DISPATCH_RUN_WINDOWS": "false",
            # The value comes from build.yml's own env mapping, evaluated with the
            # dispatch input the launcher sends, so a removed or miswired mapping
            # changes the matrix this helper builds.
            "WORKFLOW_DISPATCH_RUN_MACOS": self._mapped_run_macos(run_macos),
            "WORKFLOW_DISPATCH_MACOS_SELECTOR": "",
            "LOCAL_MACOS_RUNS_ON_JSON": json.dumps(["self-hosted", "macOS", "ARM64", "pulp-build"]),
            "OVERFLOW_MACOS_RUNS_ON_JSON": "local-only",
            "NAMESPACE_LINUX_RUNS_ON_JSON": "", "NAMESPACE_WINDOWS_RUNS_ON_JSON": "",
            "WORKFLOW_DISPATCH_ALLOW_HOSTED_WINDOWS": "", "ALLOW_HOSTED_WINDOWS_VAR": "",
        })
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "out"
            output.write_text("", encoding="utf-8")
            env["GITHUB_OUTPUT"] = str(output)
            proc = subprocess.run([sys.executable, "-c", self.resolver], cwd=ROOT, env=env,
                                  capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            for line in output.read_text(encoding="utf-8").splitlines():
                if line.startswith("matrix_json="):
                    return [leg["key"] for leg in json.loads(line.split("=", 1)[1])["include"]]
        raise AssertionError("resolver emitted no matrix_json")

    def _mapped_run_macos(self, run_macos: str) -> str:
        mapping = self.env.get("WORKFLOW_DISPATCH_RUN_MACOS", "")
        if run_macos == "":
            return ""
        value = _eval(mapping, {"inputs.run_macos": run_macos == "true"}) if mapping else ""
        return "" if value is None else str(value).lower()

    def test_the_resolver_reads_run_macos_and_run_windows_from_the_dispatch_inputs(self) -> None:
        self.assertEqual(self.env["WORKFLOW_DISPATCH_RUN_MACOS"], "${{ inputs.run_macos }}")
        self.assertEqual(self.env["WORKFLOW_DISPATCH_RUN_WINDOWS"], "${{ inputs.run_windows }}")
        inputs = workflow()[True]["workflow_dispatch"]["inputs"]
        self.assertIs(inputs["run_macos"]["default"], True)
        self.assertEqual(inputs["run_macos"]["type"], "boolean")
        # The launcher's two opt-outs are inputs build.yml declares.
        launcher = yaml.safe_load(LINUX_NIGHTLY.read_text(encoding="utf-8"))
        watch = next(st for st in launcher["jobs"]["dispatch"]["steps"] if st.get("id") == "watch")
        for name in re.findall(r"-f \"?(\w+)=", watch["run"]):
            self.assertIn(name, inputs)

    def test_run_macos_false_drops_the_macos_leg_of_a_dispatch_only(self) -> None:
        self.assertEqual(self._legs("workflow_dispatch", "false"), ["linux"])
        # Controls: the default and every other event keep the macOS leg.
        self.assertEqual(self._legs("workflow_dispatch", "true"), ["macos", "linux"])
        self.assertEqual(self._legs("workflow_dispatch", ""), ["macos", "linux"])
        for event in ("pull_request", "merge_group"):
            with self.subTest(event=event):
                self.assertIn("macos", self._legs(event, "false"))
        # A pr_number dispatch is the required macOS gate and keeps the leg.
        self.assertIn("macos", self._legs("workflow_dispatch", "false", pr_number="11053"))

    def _linux(self, event: str, *, pr_number: str = "", explicit: str = "",
               dispatch_selector: str = "") -> list | str:
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("GITHUB_", "PULP_", "EXPLICIT_", "NAMESPACE_"))}
        env.update({
            "REQUESTED_PROVIDER": "github-hosted", "GITHUB_EVENT_NAME": event,
            # A same-repository pull request's payload names its own repository.
            "PR_HEAD_REPO": REPO if event == "pull_request" else "",
            "GITHUB_REPOSITORY": REPO, "GITHUB_WORKSPACE": str(ROOT),
            "WORKFLOW_REF": f"{REPO}/.github/workflows/build.yml@refs/heads/topic",
            "EXPLICIT_LINUX_RUNNER_SELECTOR_JSON": explicit,
            "EXPLICIT_WINDOWS_RUNNER_SELECTOR_JSON": "",
            "CONFIGURED_LINUX_RUNNER_SELECTOR_JSON": json.dumps(LOCAL_LINUX),
            "WORKFLOW_DISPATCH_LINUX_SELECTOR": dispatch_selector,
            "DISPATCH_PR_NUMBER": pr_number, "WORKFLOW_DISPATCH_RUN_WINDOWS": "true",
            "WORKFLOW_DISPATCH_MACOS_SELECTOR": "",
            "LOCAL_MACOS_RUNS_ON_JSON": json.dumps(["self-hosted", "macOS", "ARM64", "pulp-build"]),
            # Keeps macOS local, so the resolver never probes runners live.
            "OVERFLOW_MACOS_RUNS_ON_JSON": "local-only",
            "NAMESPACE_LINUX_RUNS_ON_JSON": "", "NAMESPACE_WINDOWS_RUNS_ON_JSON": "",
            "WORKFLOW_DISPATCH_ALLOW_HOSTED_WINDOWS": "", "ALLOW_HOSTED_WINDOWS_VAR": "",
        })
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "out"
            output.write_text("", encoding="utf-8")
            env["GITHUB_OUTPUT"] = str(output)
            proc = subprocess.run([sys.executable, "-c", self.resolver], cwd=ROOT, env=env,
                                  capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            for line in output.read_text(encoding="utf-8").splitlines():
                if line.startswith("matrix_json="):
                    legs = json.loads(line.split("=", 1)[1])["include"]
                    linux = next(leg for leg in legs if leg["key"] == "linux")
                    return json.loads(linux["runs_on_json"])
        raise AssertionError("resolver emitted no matrix_json")

    def test_a_pr_dispatch_routes_linux_to_hosted(self) -> None:
        # The workflow's own expressions blank both operator selectors here.
        self.assertEqual(self._linux("workflow_dispatch", pr_number="11040"), "ubuntu-latest")

    def test_a_plain_dispatch_keeps_todays_operator_route(self) -> None:
        # Control: today's dispatch, with the operator selector its
        # expression supplies, still routes to the local runner.
        self.assertEqual(self._linux("workflow_dispatch", explicit=json.dumps(LOCAL_LINUX)),
                         LOCAL_LINUX)

    def test_the_operator_selectors_are_blanked_on_a_pr_dispatch(self) -> None:
        self.assertEqual(self.env["EXPLICIT_LINUX_RUNNER_SELECTOR_JSON"],
                         "${{ inputs.pr_number == '' && (inputs.linux_runner_selector_json || "
                         "(github.event_name == 'workflow_dispatch' && !contains(vars.PULP_LOCAL_LINUX_RUNS_ON_JSON, 'pulp-host-macpro') && vars.PULP_LOCAL_LINUX_RUNS_ON_JSON)) || '' }}")
        self.assertEqual(self.env["WORKFLOW_DISPATCH_LINUX_SELECTOR"],
                         "${{ inputs.pr_number == '' && inputs.linux_runner_selector_json || '' }}")
        self.assertEqual(self.env["DISPATCH_PR_NUMBER"], "${{ inputs.pr_number }}")



class NoCacheOrArtifactWriteTest(unittest.TestCase):
    """A pr_number dispatch runs a pull request's code: it writes nothing a
    later run reads. Its caches only restore, and its consumable artifacts are
    not uploaded."""

    NO_PR = "inputs.pr_number == ''"
    # The SDK upload's retry runs only when that upload failed, so it is
    # skipped with it.
    SKIPPED_UPLOADS = ("Record iOS gate digest", "Upload exact GPU-audio SDK (macOS ARM64)",
                       "Upload reuse replay record (macOS)", "Upload plugin bundles (macOS)",
                       "Upload plugin bundles (Windows)", "Upload plugin bundles (Linux)")

    @classmethod
    def setUpClass(cls) -> None:
        cls.jobs = workflow()["jobs"]

    def _condition(self, step: dict) -> str:
        return " ".join(str(step.get("if", "")).split())

    def test_no_cache_step_can_save_on_the_pr_dispatch_path(self) -> None:
        seen = 0
        for job in ("classify", "build"):
            for step in self.jobs[job]["steps"]:
                uses = str(step.get("uses", ""))
                with self.subTest(job=job, step=step.get("name") or uses):
                    if uses.startswith("actions/cache/restore@"):
                        seen += 1
                        continue  # restore-only by construction
                    if uses.startswith(("actions/cache@", "actions/cache/save@")) \
                            or "cache-action" in uses or "namespace-macos-cache" in uses:
                        seen += 1
                        condition = self._condition(step)
                        # Either push-to-main only, or explicitly off a pr_number dispatch.
                        self.assertTrue("github.event_name == 'push'" in condition
                                        or self.NO_PR in condition, condition)
                    self.assertNotIn("actions/cache@", uses,
                                     "actions/cache saves in its post step; use cache/restore")
        self.assertGreaterEqual(seen, 4, "control: the scan found the cache steps")

    def test_setup_actions_do_not_save_caches_on_the_pr_dispatch_path(self) -> None:
        for job in ("classify", "build"):
            for step in self.jobs[job]["steps"]:
                uses = str(step.get("uses", ""))
                cache = (step.get("with") or {}).get("cache")
                if uses.startswith("actions/setup-") and cache:
                    with self.subTest(step=step["name"]):
                        self.assertEqual(cache, "${{ inputs.pr_number == '' && 'npm' || '' }}")

    def test_consumable_artifacts_are_not_uploaded_on_the_pr_dispatch_path(self) -> None:
        build = steps("build")
        for name in self.SKIPPED_UPLOADS:
            with self.subTest(step=name):
                self.assertIn(self.NO_PR, self._condition(build[name]))
        self.assertEqual(build["Upload exact GPU-audio SDK (macOS ARM64, retry)"]["if"],
                         "steps.gpu_audio_sdk_upload.outcome == 'failure'")
        # The protected receipt and the A2T attestation are pull_request-only already.
        self.assertIn("github.event_name == 'pull_request'",
                      self._condition(build["Issue exact protected-validation receipt"]))


class RoutingParityTest(LinuxRoutingTest):
    """A pr_number dispatch routes like a pull_request run: macOS on the PR-head
    class, Linux hosted, no Windows, and no operator routing input applies."""

    def _matrix(self, event: str, **env: str) -> dict:
        base = {k: v for k, v in os.environ.items()
                if not k.startswith(("GITHUB_", "PULP_", "EXPLICIT_", "NAMESPACE_"))}
        base.update({
            "REQUESTED_PROVIDER": "github-hosted", "GITHUB_EVENT_NAME": event,
            # A same-repository pull request's payload names its own repository.
            "PR_HEAD_REPO": REPO if event == "pull_request" else "",
            "GITHUB_REPOSITORY": REPO, "GITHUB_WORKSPACE": str(ROOT),
            "WORKFLOW_REF": f"{REPO}/.github/workflows/build.yml@refs/heads/topic",
            "EXPLICIT_LINUX_RUNNER_SELECTOR_JSON": "", "EXPLICIT_WINDOWS_RUNNER_SELECTOR_JSON": "",
            "CONFIGURED_LINUX_RUNNER_SELECTOR_JSON": json.dumps(LOCAL_LINUX),
            "WORKFLOW_DISPATCH_LINUX_SELECTOR": "", "WORKFLOW_DISPATCH_RUN_WINDOWS": "true",
            "WORKFLOW_DISPATCH_MACOS_SELECTOR": "",
            "LOCAL_MACOS_RUNS_ON_JSON": json.dumps(["self-hosted", "macOS", "ARM64", "pulp-build"]),
            "OVERFLOW_MACOS_RUNS_ON_JSON": "local-only",
            "NAMESPACE_LINUX_RUNS_ON_JSON": "", "NAMESPACE_WINDOWS_RUNS_ON_JSON": "",
            "WORKFLOW_DISPATCH_ALLOW_HOSTED_WINDOWS": "", "ALLOW_HOSTED_WINDOWS_VAR": "",
            "DISPATCH_PR_NUMBER": "",
        })
        base.update(env)
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "out"
            output.write_text("", encoding="utf-8")
            base["GITHUB_OUTPUT"] = str(output)
            proc = subprocess.run([sys.executable, "-c", self.resolver], cwd=ROOT, env=base,
                                  capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            for line in output.read_text(encoding="utf-8").splitlines():
                if line.startswith("matrix_json="):
                    return {leg["key"]: json.loads(leg["runs_on_json"])
                            for leg in json.loads(line.split("=", 1)[1])["include"]}
        raise AssertionError("resolver emitted no matrix_json")

    def test_a_pr_dispatch_matches_a_pull_request_runs_legs(self) -> None:
        pr_run = self._matrix("pull_request")
        dispatch = self._matrix("workflow_dispatch", DISPATCH_PR_NUMBER="11053",
                                # Even with every Windows opt-in a plain dispatch honours:
                                WORKFLOW_DISPATCH_ALLOW_HOSTED_WINDOWS="true",
                                ALLOW_HOSTED_WINDOWS_VAR="1")
        self.assertEqual(sorted(dispatch), sorted(pr_run))
        self.assertNotIn("windows", dispatch)
        self.assertIn("pulp-build-pr-head", dispatch["macos"])
        self.assertNotIn("pulp-build-merge-group", dispatch["macos"])
        self.assertEqual(dispatch["macos"], pr_run["macos"])
        self.assertEqual(dispatch["linux"], "ubuntu-latest")
        # Control: a plain dispatch with the same opt-ins does schedule Windows.
        # (with the operator Linux selector a plain dispatch's expression supplies).
        self.assertIn("windows", self._matrix("workflow_dispatch", WORKFLOW_DISPATCH_ALLOW_HOSTED_WINDOWS="true",
                                              EXPLICIT_LINUX_RUNNER_SELECTOR_JSON=json.dumps(LOCAL_LINUX)))

    def test_no_operator_routing_input_reaches_the_pr_dispatch(self) -> None:
        env = self.env
        for key, expected in (
                ("REQUESTED_PROVIDER", "${{ inputs.pr_number == '' && inputs.runner_provider || vars.PULP_DEFAULT_RUNNER_PROVIDER || 'github-hosted' }}"),
                ("EXPLICIT_WINDOWS_RUNNER_SELECTOR_JSON", "${{ inputs.pr_number == '' && inputs.windows_runner_selector_json || '' }}"),
                ("WORKFLOW_DISPATCH_MACOS_SELECTOR", "${{ inputs.pr_number == '' && inputs.macos_runner_selector_json || '' }}")):
            with self.subTest(key=key):
                self.assertEqual(env[key], expected)

    def test_the_build_dir_is_the_same_on_every_event(self) -> None:
        # The self-hosted warm dir and host caches follow the PR-head class
        # and the matrix key, never the event.
        self.assertEqual(workflow()["jobs"]["build"]["env"]["PULP_BUILD_DIR"], "build-${{ matrix.key }}")


class TrustAndIsolationTest(unittest.TestCase):
    """No trust-bearing output, no cancelled PR or queue run, no extra secret."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = workflow()
        cls.text = BUILD.read_text(encoding="utf-8")

    @staticmethod
    def _condition(step: dict) -> str:
        return " ".join(str(step.get("if", "")).split())

    def test_only_diagnostic_artifacts_upload_on_the_pr_dispatch_path(self) -> None:
        reachable = set()
        for step in self.workflow["jobs"]["build"]["steps"]:
            if not str(step.get("uses", "")).startswith("actions/upload-artifact"):
                continue
            condition = self._condition(step)
            if any(gate in condition for gate in (
                    "inputs.pr_number == ''", "github.event_name == 'pull_request'",
                    "github.event_name == 'push'", "github.event_name == 'merge_group'",
                    "steps.gpu_audio_sdk_upload.outcome == 'failure'",
                    # Publishes only what the pull_request-only issue step made.
                    "steps.protected_receipt.outcome == 'success'",
                    "a2t_receipt_attestation_required == 'true'")):
                continue
            reachable.add(step["name"])
        self.assertEqual(reachable, DIAGNOSTIC_UPLOADS)

    def test_expected_derived_file_uploads_match_the_config_and_ctest_dirs(self) -> None:
        """Each expected-file upload is macOS-only and failure-only, uploads the
        directory its drift ctest emits to, and carries the artifact name
        `shipyard apply-derived` reads from .shipyard/config.toml."""
        import tomllib
        config = tomllib.loads((ROOT / ".shipyard/config.toml").read_text(encoding="utf-8"))
        names = {a["name"] for a in config["derived_files"]["artifacts"]}
        self.assertEqual(names, {"script-inputs-expected", "changed-surface-families-expected"})
        cmake = {"script-inputs-expected": ("test/cmake/pr_fast_tests.cmake", "PULP_SCRIPT_INPUTS_EMIT_DIR"),
                 "changed-surface-families-expected": ("test/cmake/quality_tests.cmake",
                                                       "PULP_FAMILIES_EMIT_DIR")}
        uploads = {step["with"]["name"]: step for step in self.workflow["jobs"]["build"]["steps"]
                   if str(step.get("uses", "")).startswith("actions/upload-artifact")
                   and step.get("with", {}).get("name") in names}
        self.assertEqual(set(uploads), names)
        for name, step in uploads.items():
            with self.subTest(artifact=name):
                self.assertEqual(self._condition(step), "failure() && matrix.key == 'macos'")
                self.assertIs(step.get("continue-on-error"), True)
                self.assertEqual(step["with"]["path"], "${{ runner.temp }}/" + name)
                # A rerun attempt keeps the run id; its upload must replace the earlier one.
                self.assertIs(step["with"].get("overwrite"), True)
                source, var = cmake[name]
                text = " ".join((ROOT / source).read_text(encoding="utf-8").split())
                self.assertIn(f'"{var}=$ENV{{RUNNER_TEMP}}/{name}"', text)

    def test_the_protected_receipt_is_pull_request_only(self) -> None:
        build = steps("build")
        self.assertIn("github.event_name == 'pull_request'",
                      self._condition(build["Issue exact protected-validation receipt"]))
        self.assertEqual(build["Publish exact protected-validation receipt"]["if"],
                         "steps.protected_receipt.outcome == 'success'")

    def test_no_workflow_run_consumer_of_build_and_test_reads_artifacts(self) -> None:
        for path in sorted((ROOT / ".github/workflows").glob("*.y*ml")):
            data = yaml.safe_load(path.read_text(encoding="utf-8")) or {}
            triggers = data.get("on", data.get(True)) or {}
            if isinstance(triggers, dict) and "Build and Test" in ((triggers.get("workflow_run") or {}).get("workflows") or []):
                with self.subTest(workflow=path.name):
                    text = path.read_text(encoding="utf-8")
                    self.assertNotIn("download-artifact", text)
                    self.assertNotIn("/artifacts", text)

    def test_artifact_consumers_never_read_dispatch_runs(self) -> None:
        # Each reads only the trusted gate events, so even an artifact a
        # dispatch did upload (the earlier proof run's reuse record) is never
        # consumed.
        sys.path.insert(0, str(ROOT / "tools/ci"))
        import ios_gate_digest  # noqa: E402
        self.assertEqual(ios_gate_digest.TRUSTED_EVENTS, ("merge_group", "pull_request"))
        for rel in ("tools/scripts/reuse_replay_collect.py", "tools/ci/binary_identity_shadow.py",
                    "tools/ci/base_poison_detector.py", "tools/ci/ios_gate_digest.py",
                    "tools/scripts/protected_merge_receipt.py"):
            with self.subTest(consumer=rel):
                self.assertNotIn("workflow_dispatch", (ROOT / rel).read_text(encoding="utf-8"))
        collect = (ROOT / "tools/scripts/reuse_replay_collect.py").read_text(encoding="utf-8")
        self.assertEqual(sorted(set(__import__("re").findall(r'self\.list_runs\("([a-z_]+)"', collect))),
                         ["merge_group", "pull_request"])
        # The `push` event is listed only by main_push_runs, for run metadata
        # (ids, shas, conclusions); no artifact reader may name it.
        self.assertEqual(collect.count("PUSH_METADATA_EVENT"), 2)
        self.assertNotIn("download", collect.split("def main_push_runs")[1].split("def first_push_containing")[0])

    def test_a_pr_dispatch_has_its_own_concurrency_group(self) -> None:
        # The group's discriminator is github.ref: refs/heads/<branch> for the
        # dispatch, refs/pull/<n>/merge for the PR run, the queue ref for a
        # merge group. pr_number never enters it, so the dispatch cannot
        # cancel either.
        group = self.workflow["concurrency"]["group"]
        self.assertTrue(group.startswith("build-${{") and group.rstrip().endswith("|| github.ref }}"), group)
        # pr_number appears only to EXCLUDE a bound PR dispatch from the Linux-only
        # group (LinuxOnlyDispatchTest checks every case); it is never a discriminator.
        self.assertEqual(group.count("pr_number"), 1)
        self.assertIn("inputs.pr_number == ''", group)
        refs = {"dispatch": "refs/heads/topic", "pull_request": "refs/pull/7/merge",
                "merge_group": "refs/heads/gh-readonly-queue/main/pr-7-" + "c" * 40}
        self.assertEqual(len({f"build-{ref}" for ref in refs.values()}), 3)

    def test_no_secret_or_environment_beyond_a_pull_request_run(self) -> None:
        self.assertNotIn("secrets.", self.text)
        for name, job in self.workflow["jobs"].items():
            with self.subTest(job=name):
                self.assertNotIn("environment", job)
        # The jobs that raise their own token scope never run on a dispatch's
        # PR path: merge-group, push-to-main and local-proof only.
        raised = {name: self._condition(job) for name, job in self.workflow["jobs"].items()
                  if job.get("permissions")}
        self.assertEqual(set(raised), {"queue-breaker-notify", "a2t-headroom-issue"})
        self.assertIn("github.event_name == 'merge_group'", raised["queue-breaker-notify"])
        self.assertIn("github.event_name == 'push'", raised["a2t-headroom-issue"])


class WindowsAliasTest(unittest.TestCase):
    """The windows alias passes a pr_number dispatch exactly as it does a PR.

    resolve-provider omits the Windows leg for both. The alias used to early-
    pass only `pull_request`, so a pr_number dispatch (run_windows defaults to
    true) failed it with "Windows leg not found" (proof run 40225987931).
    """

    @classmethod
    def setUpClass(cls) -> None:
        cls.job = workflow()["jobs"]["windows"]
        cls.step = cls.job["steps"][0]

    def _run(self, event: str, pr_number: str, run_windows: str, windows_leg: str,
             gh_conclusion: str = "") -> subprocess.CompletedProcess:
        values = {"needs.classify.result": "success",
                  "needs.classify.outputs.native_build_required": "true",
                  "github.event_name": event, "inputs.run_windows": run_windows,
                  "github.repository": REPO, "github.run_id": "1",
                  "needs.windows-msvc-release-gate.result": "skipped"}
        script = self.step["run"]
        for expr, value in values.items():
            script = script.replace("${{ " + expr + " }}", value)
        self.assertNotIn("${{", script, "every expression the alias uses is substituted")
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp) / "bin"
            bin_dir.mkdir()
            (bin_dir / "gh").write_text(f"#!/bin/sh\nprintf '%s' '{gh_conclusion}'\n", encoding="utf-8")
            (bin_dir / "gh").chmod(0o755)
            proc, _ = bash(script, {"PATH": f"{bin_dir}{os.pathsep}{os.environ['PATH']}",
                                    "WINDOWS_LEG": windows_leg, "HOSTED_WINDOWS_ALLOWED": "false",
                                    "DISPATCH_PR_NUMBER": pr_number, "GH_TOKEN": "x"})
            return proc

    def test_a_pr_dispatch_passes_like_a_pull_request(self) -> None:
        omitted = "omitted: pull request or merge group"
        for event, pr_number in (("pull_request", ""), ("workflow_dispatch", "11053")):
            with self.subTest(event=event):
                proc = self._run(event, pr_number, run_windows="true", windows_leg=omitted)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn("not on the PR head — windows alias ✓", proc.stdout)
        self.assertEqual(self.step["env"]["DISPATCH_PR_NUMBER"], "${{ inputs.pr_number }}")

    def test_a_plain_dispatch_still_requires_its_windows_leg(self) -> None:
        # Control: no early pass; with no Windows job found it fails as before.
        proc = self._run("workflow_dispatch", "", run_windows="true", windows_leg="included")
        self.assertEqual(proc.returncode, 1, proc.stdout)
        self.assertIn("Windows leg not found", proc.stdout)

    def test_no_hosted_windows_gate_runs_on_a_pr_dispatch(self) -> None:
        for name in ("windows-msvc-release-gate", "windows-midi2-gate", "windows-ble-gate"):
            with self.subTest(job=name):
                self.assertIn("&& inputs.pr_number == ''",
                              " ".join(str(workflow()["jobs"][name]["if"]).split()))

    def test_the_intel_canary_lints_a_pr_dispatchs_change_against_its_merged_base(self) -> None:
        step = steps("build")["Intel canary — lint + x86_64 GPU-off compile"]
        self.assertEqual(step["env"]["INTEL_CANARY_PR_BASE"],
                         "${{ github.event.pull_request.base.sha || steps.tested.outputs.merged_base }}")
        self.assertNotIn('"${{ github.event_name }}" = "pull_request"', step["run"])


# --- Static reachability on a pr_number dispatch ---------------------------
#
# A three-valued evaluator for GitHub expressions: the facts a pr_number
# dispatch fixes are known, and everything an operator or the run itself
# decides (other inputs, vars, needs, steps, matrix entries) is UNKNOWN. A job
# or step whose `if:` is not definitely false counts as reachable.

class _Unknown:
    def __repr__(self) -> str:
        return "UNKNOWN"


UNKNOWN = _Unknown()
_EXPR_TOKEN = re.compile(r"\s*(?:(\d+\.\d+|\d+)|('(?:[^']|'')*')|(&&|\|\||==|!=|<=|>=|[!<>(),\[\]]|\.)"
                         r"|([A-Za-z_][A-Za-z0-9_\-]*|\*))")


def _tokens(text: str) -> list[tuple[str, object]]:
    pos, out, text = 0, [], text.strip()
    while pos < len(text):
        match = _EXPR_TOKEN.match(text, pos)
        if not match or match.end() == pos:
            raise ValueError(f"cannot tokenize {text[pos:pos + 30]!r}")
        number, string, op, ident = match.groups()
        if number is not None:
            out.append(("lit", float(number) if "." in number else int(number)))
        elif string is not None:
            out.append(("lit", string[1:-1].replace("''", "'")))
        elif op is not None:
            out.append(("op", op))
        elif ident in ("true", "false"):
            out.append(("lit", ident == "true"))
        elif ident == "null":
            out.append(("lit", None))
        else:
            out.append(("id", ident))
        pos = match.end()
    return out


def _truthy(value):
    return UNKNOWN if value is UNKNOWN else (bool(value) and value != 0)


class _Expr:
    def __init__(self, text: str, resolve):
        self.tokens, self.i, self.resolve = _tokens(text), 0, resolve

    def peek(self):
        return self.tokens[self.i] if self.i < len(self.tokens) else (None, None)

    def take(self, value=None):
        token = self.peek()
        if value is not None and token[1] != value:
            raise ValueError(f"expected {value!r}, got {token}")
        self.i += 1
        return token

    def run(self):
        value = self.or_()
        if self.i != len(self.tokens):
            raise ValueError(f"trailing {self.tokens[self.i:]}")
        return value

    def or_(self):
        a = self.and_()
        while self.peek() == ("op", "||"):
            self.take()
            b = self.and_()
            ta = _truthy(a)
            a = a if ta is True else b if ta is False else (b if _truthy(b) is True else UNKNOWN)
        return a

    def and_(self):
        a = self.cmp()
        while self.peek() == ("op", "&&"):
            self.take()
            b = self.cmp()
            ta = _truthy(a)
            a = a if ta is False else b if ta is True else (b if _truthy(b) is False else UNKNOWN)
        return a

    def cmp(self):
        a = self.unary()
        while self.peek()[0] == "op" and self.peek()[1] in ("==", "!=", "<", "<=", ">", ">="):
            op = self.take()[1]
            b = self.unary()
            if a is UNKNOWN or b is UNKNOWN:
                a = UNKNOWN
                continue
            x, y = a, b
            if isinstance(x, str) and isinstance(y, str):
                x, y = x.lower(), y.lower()
            elif type(x) is not type(y):
                def num(v):
                    if v is None or v == "":
                        return 0
                    if isinstance(v, (bool, int, float)):
                        return float(v)
                    try:
                        return float(v)
                    except ValueError:
                        return float("nan")
                x, y = num(x), num(y)
            a = {"==": x == y, "!=": x != y, "<": x < y, "<=": x <= y, ">": x > y, ">=": x >= y}[op]
        return a

    def unary(self):
        if self.peek() == ("op", "!"):
            self.take()
            value = _truthy(self.unary())
            return UNKNOWN if value is UNKNOWN else not value
        return self.primary()

    def primary(self):
        kind, value = self.peek()
        if kind == "lit":
            self.take()
            return value
        if (kind, value) == ("op", "("):
            self.take()
            inner = self.or_()
            self.take(")")
            return inner
        if kind != "id":
            raise ValueError(f"unexpected {kind} {value}")
        self.take()
        if self.peek() == ("op", "("):
            self.take()
            args = []
            if self.peek() != ("op", ")"):
                args.append(self.or_())
                while self.peek() == ("op", ","):
                    self.take()
                    args.append(self.or_())
            self.take(")")
            if value in ("contains", "startsWith", "endsWith") and UNKNOWN not in args:
                a, b = (str(arg).lower() for arg in args)
                return {"contains": b in a, "startsWith": a.startswith(b), "endsWith": a.endswith(b)}[value]
            return UNKNOWN  # status functions, fromJSON, format, ... decide at run time
        path = [value]
        while self.peek() in (("op", "."), ("op", "[")):
            if self.take()[1] == ".":
                path.append(str(self.take()[1]))
            else:
                path.append(str(self.or_()))
                self.take("]")
        return self.resolve(".".join(path))


def _can_be_true(condition, resolve) -> bool:
    if condition is None or condition == "":
        return True
    if isinstance(condition, bool):
        return condition
    text = str(condition).strip()
    if text.startswith("${{") and text.endswith("}}"):
        text = text[3:-2]
    return _truthy(_Expr(text, resolve).run()) is not False


# What a pr_number dispatch fixes. The bind refuses the default branch, so the
# ref is a pull request's branch; the lane is `full` (the contract lane is
# pull_request-only); event payload fields of other events are null.
PR_DISPATCH_FACTS = {
    "github.event_name": "workflow_dispatch", "inputs.pr_number": "11053",
    "github.event.action": None, "github.event.label.name": None,
    "github.ref": "refs/heads/topic", "github.ref_name": "topic",
    "github.repository": REPO, "matrix.lane": "full",
}
# The build matrix's legs on this path (RoutingParityTest): macOS on the
# PR-head pool or its hosted overflow, and hosted Linux. No Windows leg.
PR_DISPATCH_LEGS = (
    {"matrix.key": "macos", "runner.os": "macOS", "runner.environment": "self-hosted"},
    {"matrix.key": "macos", "runner.os": "macOS", "runner.environment": "github-hosted"},
    {"matrix.key": "linux", "runner.os": "Linux", "runner.environment": "github-hosted"},
)


def _resolver(extra: dict):
    facts = {**PR_DISPATCH_FACTS, **extra}

    def resolve(path: str):
        if path in facts:
            return facts[path]
        if path.startswith(("github.event.pull_request.", "github.event.merge_group.")):
            return None
        return UNKNOWN
    return resolve


def _label(step: dict) -> str:
    return step.get("name") or step.get("id") or step.get("uses")


def reachable_on_pr_dispatch(data: dict) -> dict[tuple[str, str], dict]:
    """Every (job, step) a pr_number dispatch can run, with what it is."""
    found: dict[tuple[str, str], dict] = {}
    for job_name, job in data["jobs"].items():
        for leg in (PR_DISPATCH_LEGS if job_name == "build" else ({},)):
            resolve = _resolver(leg)
            if not _can_be_true(job.get("if"), resolve):
                continue
            job_inputs = set(re.findall(r"inputs\.([a-z_]+)", json.dumps(job.get("env") or {})))
            for step in job.get("steps") or []:
                if _can_be_true(step.get("if"), resolve):
                    inputs = job_inputs | set(re.findall(r"inputs\.([a-z_]+)", json.dumps(step)))
                    cache = (step.get("with") or {}).get("cache")
                    found[(job_name, _label(step))] = {
                        "uses": str(step.get("uses", "")), "inputs": tuple(sorted(inputs)),
                        "saves_cache": bool(cache) and _can_be_true(cache, resolve),
                        "permissions": job.get("permissions")}
    return found


TESTED_STEP = ("Tested ${{ steps.tested.outputs.tested_ref }} at ${{ steps.tested.outputs.tested_sha }}"
               " onto ${{ steps.tested.outputs.merged_base }}")
BOOTSTRAP_TESTED_STEP = (
    "Tested ${{ needs.classify.outputs.tested_ref }} at ${{ needs.classify.outputs.tested_sha }}"
    " onto ${{ needs.classify.outputs.merged_base }}")
RESOLVER_INPUTS = ("allow_hosted_windows", "linux_runner_selector_json", "local_proof",
                   "macos_runner_selector_json", "mise_candidate", "pr_number", "run_macos",
                   "run_windows",
                   "runner_provider", "windows_runner_selector_json")

# Every step a pr_number dispatch can run, reviewed. Each entry names the
# `inputs.*` it reads (an input reaching a new step must be reviewed) and why
# the step is safe to run on a pull request's code. A new step on this path,
# or one that newly reads an input, fails the test until it is added here.
PR_DISPATCH_ALLOWLIST: dict[tuple[str, str], tuple[tuple[str, ...], str]] = {
    ("resolve-provider", "actions/checkout@v7.0.1"): ((), "checks out the dispatched branch to read the resolver scripts"),
    ("resolve-provider", "resolve"): (RESOLVER_INPUTS, "routes legs; on this path every operator input is blanked (RoutingParityTest)"),
    ("classify", "Bind the pull-request dispatch to its head"): (("pr_number",), "the fail-closed bind; read-only token passed to its reads only"),
    ("classify", "actions/checkout@v7.0.1"): ((), "checks out the bound merge sha"),
    ("classify", "classify"): (("pr_number",), "diffs the bound merge against its merged base; read-only"),
    ("protected-receipt-reuse", "actions/checkout@v7.0.1"): ((), "reads the reuse scripts; the decision itself is merge_group-only"),
    ("protected-receipt-reuse", "reuse"): ((), "merge_group-only logic; on a dispatch it passes the matrix through"),
    ("build", "Mark job start for the reuse replay record"): ((), "writes a timestamp to the job's own env"),
    ("build", "Seed the checkout from the host git mirror (tartci macOS)"): ((), "reads the host mirror as a PR-head job does"),
    ("build", "actions/checkout@v7.0.1"): ((), "checks out the merge sha classify bound"),
    ("build", "Verify the tested merge ref"): (("pr_number",), "re-checks the bound sha and its parents; outputs only"),
    ("build", TESTED_STEP): ((), "names the tested ref and sha for the jobs API; echo only"),
    ("build", "Fetch protected capability base"): ((), "fetches the merged base read-only"),
    ("build", "Hydrate bounded GPU provenance commits"): ((), "read-only history fetch, as on a PR run"),
    ("build", "brew update (macOS)"): ((), "advisory toolchain refresh on the VM, as on a PR run"),
    ("build", "Install ccache (macOS)"): ((), "VM-local install, as on a PR run"),
    ("build", "Bootstrap repository dependencies"): ((), "fetches pinned deps, as on a PR run"),
    ("build", "Install pinned Chrome for browser-source fidelity (macOS ARM64)"): ((), "VM-ephemeral install, as on a PR run"),
    ("build", "Provide the pinned Rust toolchain"): ((), "VM-local toolchain, as on a PR run"),
    ("build", "Fetch pulp-rs crates"): ((), "read-only crate fetch, as on a PR run"),
    ("build", "Fetch prebuilt Skia (macOS)"): ((), "fetches the pinned Skia, as on a PR run"),
    ("build", "Intel canary — lint + x86_64 GPU-off compile"): ((), "lints against the merged base, as a PR against base.sha"),
    ("build", "Ccache effective config (proof of override)"): ((), "prints ccache config"),
    ("build", "Install materialized runtime Node test dependencies (macOS)"): ((), "workspace-local install, as on a PR run"),
    ("build", "Install materialized runtime Node test dependencies (Linux)"): ((), "workspace-local install, as on a PR run"),
    ("build", "Toolchain report against the manifest (warn only)"): ((), "report only"),
    ("build", "Configure"): ((), "configures the build dir, identical on every event"),
    ("build", "Verify GPU-audio proof targets are configured and never run"): ((), "reads the configured tree"),
    ("build", "Install visual-analysis Python dependencies"): ((), "pinned lock into the job's venv, as on a PR run"),
    ("build", "Install build-time Node dependencies"): ((), "workspace-local install, as on a PR run"),
    ("build", "Build"): ((), "the build itself; ccache writes stay in the PR-head pool's namespace"),
    ("build", "Ccache stats"): ((), "prints ccache stats"),
    ("build", "Test (non-Windows)"): (("pr_number",), "the full suite; pr_number only selects the verified merge base for the A2T soft budget"),
    ("build", "Announce A2T scope-history headroom"): ((), "annotation only"),
    ("build", "Observe ctest non-runs (non-Windows)"): ((), "writes the job summary"),
    ("build", "Quarantined flaky tests (advisory)"): ((), "runs only on a count from Resolve flake quarantine, which is merge_group or full-tier pull_request only: dead on this path"),
    ("build", "Observe GPU adapter contract (self-hosted macOS)"): ((), "observation, continue-on-error"),
    ("build", "Install and publish exact GPU-audio SDK (macOS ARM64)"): ((), "installs into runner.temp; its upload is skipped on this path"),
    ("build", "Wait before retrying the GPU-audio SDK upload"): ((), "runs only if the skipped upload failed: dead on this path"),
    ("build", "Upload exact GPU-audio SDK (macOS ARM64, retry)"): ((), "runs only if the skipped upload failed: dead on this path"),
    ("build", "Test A2T structural receipt issuer"): ((), "self-test of the issuer"),
    ("build", "Verify A2T structural receipt"): ((), "verify-only off a pull_request event: issues nothing"),
    ("build", "Publish A2T structural verification"): ((), "classify sets attestation_required only on pull_request: dead on this path"),
    ("build", "Surface ctest failures (non-Windows)"): ((), "writes the job summary"),
    ("build", "Upload ctest logs and JUnit report"): ((), "diagnostic upload (7 days); no run consumes it"),
    ("build", "Upload expected script-inputs fragments (macos)"): ((), "failure-only diagnostic upload (7 days) of the expected script-inputs fragments, macos leg; `shipyard apply-derived` reads it and only the base branch's [derived_files] paths can be committed from it"),
    ("build", "Upload expected changed-surface families (macos)"): ((), "failure-only diagnostic upload (7 days) of the expected changed-surface families, macos leg; `shipyard apply-derived` reads it and only the base branch's [derived_files] paths can be committed from it"),
    ("build", "Record per-test results for reuse replay (macOS)"): ((), "writes a local record; its upload is skipped on this path"),
    ("build", "Publish exact protected-validation receipt"): ((), "publishes only the pull_request-only issuer's output: dead on this path"),
    ("build", "Restore FetchContent sources (GitHub-hosted)"): ((), "restore-only cache"),
    ("build", "Restore ccache (GitHub-hosted)"): ((), "restore-only cache"),
    ("build", "Install Linux dependencies"): ((), "apt install on the hosted runner, as on a PR run"),
    ("build", "Set up Node.js for materialized runtime tests (Linux)"): (("pr_number",), "its npm cache is off on this path"),
    ("macos", "macOS PR/dispatch bootstrap (required when native leg is absent)"): ((), "skip-safe or fail-closed verdict; no build"),
    ("macos", BOOTSTRAP_TESTED_STEP): (("pr_number",), "names the merge ref, sha and base classify bound, for the tier record; echo only, the values reach the script through env"),
    ("macos", "Check out the reuse record writer"): ((), "sparse checkout of one script"),
    ("macos", "Record that no suite ran, for reuse replay"): ((), "writes a local record; its upload is skipped on this path"),
    ("linux", "Linux leg outcome (advisory)"): ((), "reads this run's jobs"),
    ("windows", "Windows leg outcome (advisory)"): (("pr_number", "run_windows"), "passes a pr_number dispatch as it does a PR"),
    ("ci-cause", "actions/checkout@v7.0.1"): ((), "sparse checkout of the cause script"),
    ("ci-cause", "Name the cause of each failed job"): ((), "advisory; reads this run's logs, writes annotations"),
    ("cheap-first", "actions/checkout@v7.0.1"): ((), "sparse checkout of the cheap-first gate script"),
    ("cheap-first", "Wait for the cheap required checks at this head"): (("pr_number",), "passes a pr_number dispatch to the gate as its dispatch PR so it reads that PR's head; read-only, withholds the native build only on an explicit block verdict"),
    ("macos-cheap-first-blocked", "Refuse a head whose cheap required check is red"): ((), "prints an annotation and fails; reads only the cheap-first verdict and reason"),
}
DIAGNOSTIC_UPLOADS = {"Upload ctest logs and JUnit report", "Upload expected script-inputs fragments (macos)",
                       "Upload expected changed-surface families (macos)"}
DEAD_UPLOADS = {"Upload exact GPU-audio SDK (macOS ARM64, retry)", "Publish A2T structural verification",
                "Publish exact protected-validation receipt"}


class EveryJobReachabilityTest(unittest.TestCase):
    """Every job and step a pr_number dispatch can run is reviewed."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.reachable = reachable_on_pr_dispatch(workflow())

    def test_every_reachable_step_is_in_the_reviewed_allowlist(self) -> None:
        unreviewed = sorted(set(self.reachable) - set(PR_DISPATCH_ALLOWLIST))
        stale = sorted(set(PR_DISPATCH_ALLOWLIST) - set(self.reachable))
        self.assertEqual(unreviewed, [], "new steps on the pr_number path need a review and an entry")
        self.assertEqual(stale, [], "entries for steps no longer on the path: remove them")
        for key, (_, reason) in PR_DISPATCH_ALLOWLIST.items():
            with self.subTest(step=key):
                self.assertTrue(reason.strip())

    def test_every_input_a_reachable_step_reads_is_reviewed(self) -> None:
        for key, found in self.reachable.items():
            with self.subTest(step=key):
                self.assertEqual(found["inputs"], PR_DISPATCH_ALLOWLIST[key][0])

    def test_no_reachable_step_saves_a_cache(self) -> None:
        for key, found in self.reachable.items():
            with self.subTest(step=key):
                uses = found["uses"]
                self.assertFalse(uses.startswith(("actions/cache@", "actions/cache/save@")), uses)
                self.assertNotIn("cache-action", uses)
                self.assertNotIn("namespace-macos-cache", uses)
                self.assertFalse(found["saves_cache"], "a setup-* cache: that saves on this path")

    def test_reachable_uploads_are_only_diagnostics_or_dead(self) -> None:
        uploads = {step for (_, step), found in self.reachable.items()
                   if found["uses"].startswith("actions/upload-artifact")}
        self.assertEqual(uploads, DIAGNOSTIC_UPLOADS | DEAD_UPLOADS)

    def test_no_reachable_job_raises_its_token_scope(self) -> None:
        for key, found in self.reachable.items():
            with self.subTest(step=key):
                self.assertIsNone(found["permissions"], "the read-only workflow block applies")

    def test_the_scan_catches_a_planted_step(self) -> None:
        # Positive control: an unguarded step and a guarded one, in two jobs.
        data = workflow()
        data["jobs"]["build"]["steps"].append({"name": "planted upload", "uses": "actions/upload-artifact@v7"})
        data["jobs"]["linux"]["steps"].append({"name": "planted but guarded",
                                               "if": "inputs.pr_number == ''", "run": "true"})
        found = reachable_on_pr_dispatch(data)
        self.assertIn(("build", "planted upload"), found)
        self.assertNotIn(("linux", "planted but guarded"), found)

    def test_the_evaluator_is_three_valued(self) -> None:
        resolve = _resolver({})
        self.assertFalse(_can_be_true("github.event_name == 'pull_request'", resolve))
        self.assertTrue(_can_be_true("success() && github.event_name != 'push'", resolve))
        self.assertTrue(_can_be_true("vars.X == '1'", resolve), "unknown is reachable")
        self.assertFalse(_can_be_true("vars.X == '1' && inputs.pr_number == ''", resolve))
        self.assertFalse(_can_be_true("${{ !cancelled() && matrix.lane == 'contract' }}", resolve))
        self.assertTrue(_can_be_true("contains(github.ref, 'topic')", resolve))


def self_legs() -> list[str]:
    case = LinuxRoutingTest("test_a_pr_dispatch_routes_linux_to_hosted")
    LinuxRoutingTest.setUpClass()
    return case._legs("workflow_dispatch", "false")


LINUX_NIGHTLY = ROOT / ".github" / "workflows" / "linux-nightly.yml"


# The launcher's only write grants, by job: everything else is read-only.
LAUNCHER_WRITES = {("dispatch", "actions"), ("offgate-report", "issues")}


def launcher_permission_problems(launcher) -> list[str]:
    """Why ``launcher`` could hand a write token to code from a selectable ref.

    A schedule runs the default branch's latest commit; any other trigger can
    run a ref someone else picks. Each job declares its permissions, so none
    inherits the repository default token, whatever that is.
    """
    problems = []
    triggers = launcher.get(True, launcher.get("on"))
    triggers = set(triggers) if isinstance(triggers, (dict, list)) else {triggers}
    if triggers != {"schedule"}:
        problems.append(f"triggers {sorted(map(str, triggers))} are not exactly schedule")
    top = launcher.get("permissions")
    if not isinstance(top, dict):
        problems.append("no explicit top-level permissions map")
    elif any(value != "read" and value != "none" for value in top.values()):
        problems.append(f"top-level permissions grant more than read: {top}")
    writes = set()
    for name, job in launcher.get("jobs", {}).items():
        grants = job.get("permissions")
        if not isinstance(grants, dict):
            problems.append(f"job {name} does not declare its permissions")
            continue
        writes |= {(name, scope) for scope, value in grants.items() if value not in ("read", "none")}
    if writes != LAUNCHER_WRITES:
        problems.append(f"write grants {sorted(writes)} != {sorted(LAUNCHER_WRITES)}")
    return problems


def _eval(expression, facts: dict):
    """Evaluate a workflow expression against fixed facts (unknown paths are null)."""
    def resolve(path: str):
        if path in facts:
            return facts[path]
        if path.startswith(("github.event.pull_request.", "github.event.merge_group.")):
            return None
        return None
    text = str(expression).strip()
    if text.startswith("${{") and text.endswith("}}"):
        text = text[3:-2]
    # The shared evaluator has no format(); fold each call to its literal.
    text = re.sub(r"format\('([^']*)\{0\}', ([a-z_.]+)\)",
                  lambda m: "'" + m.group(1) + str(facts.get(m.group(2))) + "'", text)
    return _Expr(text, resolve).run()


# Facts by event. A dispatch carries every input; other events carry none.
_BASE = {"github.repository": REPO, "github.ref": "refs/heads/main", "github.run_id": "7",
         "github.event.action": None, "vars.PULP_MACOS_PR_GATING": "true"}
_EVENTS = {
    "push": {**_BASE, "github.event_name": "push"},
    "pull_request": {**_BASE, "github.event_name": "pull_request", "github.ref": "refs/pull/9/merge"},
    "merge_group": {**_BASE, "github.event_name": "merge_group"},
    "plain_dispatch": {**_BASE, "github.event_name": "workflow_dispatch", "inputs.run_macos": True,
                       "inputs.pr_number": "", "inputs.local_proof": False},
    "pr_dispatch": {**_BASE, "github.event_name": "workflow_dispatch", "inputs.run_macos": True,
                    "inputs.pr_number": "11053", "inputs.local_proof": False},
    "linux_only": {**_BASE, "github.event_name": "workflow_dispatch", "inputs.run_macos": False,
                   "inputs.pr_number": "", "inputs.local_proof": False},
    # A pr_number dispatch that also (wrongly) sets run_macos=false still gates the PR.
    "pr_dispatch_no_macos": {**_BASE, "github.event_name": "workflow_dispatch",
                             "inputs.run_macos": False, "inputs.pr_number": "11053",
                             "inputs.local_proof": False},
}


class LinuxOnlyDispatchTest(unittest.TestCase):
    """A Linux-only dispatch (run_macos=false, no pr_number) never owns `macos`,
    never shares the push concurrency group, and the daily launcher is wired to it."""

    def test_the_concurrency_group_is_separate_only_for_a_linux_only_dispatch(self) -> None:
        group = workflow()["concurrency"]["group"]
        prefix, body = group.split("${{", 1)
        groups = {name: prefix + str(_eval(body.rsplit("}}", 1)[0], facts))
                  for name, facts in _EVENTS.items()}
        self.assertEqual(groups["push"], "build-refs/heads/main")
        self.assertEqual(groups["plain_dispatch"], "build-refs/heads/main")
        self.assertEqual(groups["linux_only"], "build-linux-only-refs/heads/main")
        self.assertEqual(groups["pr_dispatch"], "build-refs/heads/main")
        # A pr_number dispatch is the required PR gate: it keeps its usual group
        # whatever run_macos says, so a Linux-only group can never cancel it.
        self.assertEqual(groups["pr_dispatch_no_macos"], groups["pr_dispatch"])
        # Both arrival orders: the push and the nightly never share a group, so
        # neither can cancel nor replace the other.
        self.assertNotEqual(groups["push"], groups["linux_only"])

    def test_macos_aliases_do_not_run_or_take_the_name_on_a_linux_only_dispatch(self) -> None:
        jobs = workflow()["jobs"]
        resolved = {"needs.resolve-provider.result": "failure", "needs.classify.result": "failure",
                    "needs.classify.outputs.native_build_required": "true",
                    "needs.protected-receipt-reuse.result": "success",
                    "needs.protected-receipt-reuse.outputs.build_required": "true",
                    "needs.protected-receipt-reuse.outputs.macos_reused": "false",
                    "needs.cheap-first.outputs.verdict": "block"}
        skip_safe = {**resolved, "needs.resolve-provider.result": "success",
                     "needs.classify.result": "success",
                     "needs.classify.outputs.native_build_required": "false"}
        cheap_first = {**resolved, "needs.resolve-provider.result": "success",
                       "needs.classify.result": "success"}
        cases = (("macos", resolved), ("macos", skip_safe), ("macos-cheap-first-blocked", cheap_first))
        for job, extra in cases:
            for event, owns in (("linux_only", False), ("plain_dispatch", True),
                                ("pr_dispatch", True), ("pr_dispatch_no_macos", True)):
                with self.subTest(job=job, event=event, extra=sorted(extra)[:1]):
                    facts = {**_EVENTS[event], **extra}
                    name = _eval(jobs[job]["name"], facts)
                    runs = _truthy(_eval(jobs[job]["if"], facts)) is not False
                    if owns:
                        # The alias owns the name AND runs, or the required
                        # context goes missing or runs under the wrong name.
                        self.assertEqual(name, "macos")
                        self.assertTrue(runs)
                    else:
                        self.assertNotEqual(name, "macos")
                        self.assertFalse(runs)

    def test_the_scheduled_launcher_dispatches_build_on_main_with_both_opt_outs(self) -> None:
        launcher = yaml.safe_load(LINUX_NIGHTLY.read_text(encoding="utf-8"))
        self.assertEqual(launcher[True]["schedule"], [{"cron": "7 10 * * *"}])
        job = launcher["jobs"]["dispatch"]
        self.assertEqual(job["if"], "github.repository == 'Generous-Corp/pulp' && github.event_name == 'schedule'")
        # Schedule only: a dispatch would run the selected ref's copy with
        # actions: write (13793-r4-f1); a schedule runs from main.
        self.assertEqual(set(launcher[True]), {"schedule"})
        watch = next(step for step in job["steps"] if step.get("id") == "watch")
        script = " ".join(watch["run"].replace("\\\n", " ").split())
        self.assertIn('gh workflow run build.yml --repo "$GITHUB_REPOSITORY" --ref main '
                      '-f run_windows=false -f run_macos=false -f "correlation_id=$nonce"', script)
        self.assertNotIn("pr_number", script)
        # The run is bound by its correlation id, never "the newest dispatch".
        self.assertIn('python3 tools/ci/bind_dispatch_run.py --repo "$GITHUB_REPOSITORY" '
                      '--nonce "$nonce" --started "$started"', script)
        self.assertNotIn("gh run list", script)
        # The resolver turns exactly this input set into a Linux-only matrix.
        self.assertEqual(self_legs(), ["linux"])

    def test_the_dispatch_correlation_job_names_the_run_for_the_binder(self) -> None:
        import importlib.util
        spec = importlib.util.spec_from_file_location("bind_dispatch_run", ROOT / "tools/ci/bind_dispatch_run.py")
        binder = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(binder)
        job = workflow()["jobs"]["dispatch-correlation"]
        # The job's name is static; its step's evaluated name is the binder's
        # prefix plus the id.
        self.assertEqual(job["name"], "dispatch-correlation")
        facts = {**_EVENTS["linux_only"], "inputs.correlation_id": "n1"}
        self.assertEqual(_eval(job["steps"][0]["name"], facts), binder.JOB_PREFIX + "n1")
        # It runs only on a plain dispatch that carries an id.
        self.assertTrue(_truthy(_eval(job["if"], facts)))
        for event in ("push", "pull_request", "merge_group", "pr_dispatch", "pr_dispatch_no_macos"):
            with self.subTest(event=event):
                self.assertFalse(_truthy(_eval(job["if"], {**_EVENTS[event], "inputs.correlation_id": "n1"})))
        # Two concurrent dispatches: each nonce binds only its own run, whichever
        # run is newer or listed first, and an id with no run yet binds nothing.
        names = {1: ["resolve-provider", binder.JOB_PREFIX + "nonce-a"],
                 2: ["resolve-provider", binder.JOB_PREFIX + "nonce-b"],
                 3: ["resolve-provider"]}
        for runs in ([{"id": 1}, {"id": 2}, {"id": 3}], [{"id": 3}, {"id": 2}, {"id": 1}]):
            self.assertEqual(binder.bind(runs, names.__getitem__, "nonce-a")["id"], 1)
            self.assertEqual(binder.bind(runs, names.__getitem__, "nonce-b")["id"], 2)
            self.assertIsNone(binder.bind(runs, names.__getitem__, "nonce-c"))
        # A nonce that is a prefix of another never matches it.
        self.assertIsNone(binder.bind([{"id": 1}], names.__getitem__, "nonce"))
        # Two runs carrying the same id: the binder refuses to pick either.
        twins = {1: [binder.JOB_PREFIX + "dup"], 2: [binder.JOB_PREFIX + "dup"]}
        with self.assertRaises(binder.AmbiguousBinding):
            binder.bind([{"id": 1}, {"id": 2}], twins.__getitem__, "dup")
        runs = lambda: [{"id": 1, "created_at": "t"}, {"id": 2, "created_at": "t"}]
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(binder.poll(runs, twins.__getitem__, "dup", 60, 15,
                                         clock=lambda: 0.0, sleep=lambda _: None), 2)
        self.assertEqual(out.getvalue(), "")

    def test_the_launcher_reports_the_linux_runs_outcome_and_the_lane_is_registered(self) -> None:
        launcher = yaml.safe_load(LINUX_NIGHTLY.read_text(encoding="utf-8"))
        report = launcher["jobs"]["offgate-report"]
        self.assertEqual(report["uses"], "./.github/workflows/offgate-report.yml")
        self.assertEqual(report["needs"], ["dispatch"])
        self.assertIn("always()", report["if"])
        self.assertEqual(report["with"]["lane"], "linux-nightly")
        self.assertIn("needs.dispatch.outputs.conclusion", report["with"]["conclusion"])
        script = next(step for step in launcher["jobs"]["dispatch"]["steps"]
                      if step.get("id") == "watch")["run"]
        # A run that never appears or never concludes is red ("missing"), and
        # only a success conclusion makes the launcher green.
        self.assertIn('echo "conclusion=missing" >> "$GITHUB_OUTPUT"', script)
        # The reporter reads that literal as red, and success as green.
        import offgate_report
        self.assertEqual(offgate_report.classify("missing"), "red")
        self.assertEqual(offgate_report.classify("success"), "green")
        self.assertIn('[ "$conclusion" = "success" ]', script)
        lanes = json.loads((ROOT / "tools/ci/offgate-lanes.json").read_text(encoding="utf-8"))["lanes"]
        lane = next(item for item in lanes if item["lane"] == "linux-nightly")
        self.assertEqual((lane["workflow"], lane["job"]), ("linux-nightly.yml", "offgate-report"))
        self.assertLessEqual(lane["max_hours"], 36)
        # Freshness counts only scheduled runs, so a manual run cannot hide a
        # broken cron.
        self.assertEqual(lane["event"], "schedule")
        # The watch waits for a completed status and retries a failed read; it
        # never reads a still-running child's empty conclusion as the outcome.
        self.assertIn("--json status,conclusion", script)
        self.assertIn('if [ "${state%% *}" = "completed" ]; then', script)
        self.assertNotIn("|| true", script)

    def test_the_launcher_writes_only_from_a_schedule_and_only_where_needed(self) -> None:
        import copy
        launcher = yaml.safe_load(LINUX_NIGHTLY.read_text(encoding="utf-8"))
        self.assertEqual(launcher_permission_problems(launcher), [])
        # Negative controls: each way a selectable ref or an inherited token
        # could reach a write grant is caught.
        def mutated(change):
            copy_ = copy.deepcopy(launcher)
            change(copy_)
            return launcher_permission_problems(copy_)
        controls = {
            "workflow_dispatch back": lambda w: w[True].__setitem__("workflow_dispatch", None),
            "pull_request_review added": lambda w: w[True].__setitem__("pull_request_review", {"types": ["submitted"]}),
            "top-level write": lambda w: w["permissions"].__setitem__("actions", "write"),
            "top-level write-all": lambda w: w.__setitem__("permissions", "write-all"),
            "dispatch job inherits": lambda w: w["jobs"]["dispatch"].pop("permissions"),
            "reporter job inherits": lambda w: w["jobs"]["offgate-report"].pop("permissions"),
            "extra job grant": lambda w: w["jobs"]["offgate-report"]["permissions"].__setitem__("actions", "write"),
        }
        for label, change in controls.items():
            with self.subTest(control=label):
                self.assertNotEqual(mutated(change), [])

    def test_the_binder_retries_a_failed_read_until_its_deadline(self) -> None:
        import importlib.util
        spec = importlib.util.spec_from_file_location("bind_dispatch_run", ROOT / "tools/ci/bind_dispatch_run.py")
        binder = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(binder)
        now = [0.0]
        calls = []

        def candidates():
            calls.append(now[0])
            if len(calls) < 3:
                raise subprocess.CalledProcessError(1, ["gh", "run", "list"])
            return [{"id": 7, "created_at": "2026-12-16T10:07:00Z"}]

        names = {7: [binder.JOB_PREFIX + "n1"]}
        sleep = lambda seconds: now.__setitem__(0, now[0] + seconds)
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(binder.poll(candidates, names.__getitem__, "n1", 600, 15,
                                         clock=lambda: now[0], sleep=sleep), 0)
        self.assertEqual(out.getvalue().split(), ["7", "2026-12-16T10:07:00Z"])
        self.assertEqual(len(calls), 3)
        # Reads that keep failing end at the deadline as "never appeared".
        def broken():
            raise subprocess.CalledProcessError(1, ["gh"])
        now[0] = 0.0
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(binder.poll(broken, names.__getitem__, "n1", 60, 15,
                                         clock=lambda: now[0], sleep=sleep), 1)
        self.assertGreaterEqual(now[0], 60)


if __name__ == "__main__":
    unittest.main()
