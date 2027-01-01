#!/usr/bin/env python3
"""Structural invariants for exact protected receipt reuse in build.yml."""

from pathlib import Path
import json
import os
import re
import subprocess
import tempfile
import unittest

import yaml


WORKFLOW = (Path(__file__).parents[2] / ".github/workflows/build.yml").read_text(
    encoding="utf-8"
)
WGPU_NATIVE_DIAGNOSTIC_WORKFLOW_PATH = (
    Path(__file__).parents[2] / ".github/workflows/wgpu-native-diagnostic.yml"
)
SANITIZERS_WORKFLOW_PATH = Path(__file__).parents[2] / ".github/workflows/sanitizers.yml"


def _workflow() -> dict[str, object]:
    return yaml.safe_load(WORKFLOW)


def _sanitizers_workflow() -> dict[str, object]:
    return yaml.safe_load(SANITIZERS_WORKFLOW_PATH.read_text(encoding="utf-8"))


def _wgpu_native_diagnostic_workflow() -> dict[str, object]:
    return yaml.safe_load(
        WGPU_NATIVE_DIAGNOSTIC_WORKFLOW_PATH.read_text(encoding="utf-8")
    )


# A proof job names the proof or runs its script; prose that mentions a same-sha
# dispatch (a cadence check, a comment) is not one.
_SAME_SHA_MARKER = re.compile(r"same[-_ ]sha[-_ ]proof|flake[_-]same[_-]sha", re.IGNORECASE)
_WRITE_USES = (
    "actions/cache/save@",
    "actions/cache@",  # a plain cache step also saves in its post-job step
    "actions/upload-artifact@",
    "actions/github-script@",
    "softprops/action-gh-release@",
)
# A command position: start of a line, or after a shell separator or `$(`.
_CMD = r"(?m)(?:^|[;&|(`]|\$\()[ \t]*(?:if[ \t]+|![ \t]+)?"
_WRITE_RUN_PATTERNS = (
    re.compile(_CMD + r"gh\s+release\s+upload\b"),
    re.compile(_CMD + r"gh\s+(?:pr|issue)\s+comment\b"),
    re.compile(_CMD + r"gh\s+workflow\s+run\b"),
    re.compile(
        _CMD + r"gh\s+api\b[^\n]*"
        r"(?:\s-X(?:\s+|)POST\b|\s--method(?:=|\s+)POST\b|"
        r"\s(?:-f|-F|--field|--raw-field|--input)\b)"
    ),
    re.compile(
        _CMD + r"curl\b[^\n]*?"
        r"(?:\s-T(?:\s|=|[^ \t-])|\s--upload-file(?:\s|=))"
    ),
)


def _same_sha_proof_writes(workflow: dict[str, object]) -> list[tuple[str, str, str]]:
    """Return every write sink reachable from a same-SHA proof job."""
    writes = []
    for job_name, job in workflow.get("jobs", {}).items():
        steps = job.get("steps", [])
        if not any(
            _SAME_SHA_MARKER.search(str(step.get("name", "")))
            or _SAME_SHA_MARKER.search(str(step.get("run", "")))
            for step in steps
        ):
            continue
        for step in steps:
            name = str(step.get("name", "<unnamed step>"))
            uses = str(step.get("uses", ""))
            for prefix in _WRITE_USES:
                if uses.startswith(prefix):
                    writes.append((job_name, name, uses))
            run = str(step.get("run", ""))
            for pattern in _WRITE_RUN_PATTERNS:
                if pattern.search(run):
                    writes.append((job_name, name, pattern.pattern))
    return writes


class ToolchainReportWorkflowTest(unittest.TestCase):
    def test_report_runs_after_node_install_in_each_job(self) -> None:
        install = "Install build-time Node dependencies"
        report = "Toolchain report against the manifest (warn only)"
        checked_jobs = []
        for job_name, job in _workflow()["jobs"].items():
            names = [step.get("name") for step in job.get("steps", [])]
            if install in names and report in names:
                checked_jobs.append(job_name)
                with self.subTest(job=job_name):
                    self.assertLess(names.index(install), names.index(report))

        self.assertIn("build", checked_jobs, "the build job must have both steps")


class MiseCandidateWorkflowTest(unittest.TestCase):
    """The M1 pinned-mise lane is explicit, main-only, and ordered safely."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = _workflow()
        trigger = cls.workflow.get("on", cls.workflow.get(True, {}))
        cls.dispatch = trigger["workflow_dispatch"]
        cls.steps = cls.workflow["jobs"]["build"]["steps"]

    def test_dispatch_is_explicitly_opt_in(self) -> None:
        candidate = self.dispatch["inputs"]["mise_candidate"]
        self.assertEqual(candidate["type"], "boolean")
        self.assertFalse(candidate["default"])
        self.assertIn("main-only", candidate["description"])

    def test_resolver_requires_main_and_pilot_selector(self) -> None:
        step = next(
            s for s in self.workflow["jobs"]["resolve-provider"]["steps"]
            if s.get("id") == "resolve"
        )
        text = step["run"]
        for marker in (
            "WORKFLOW_DISPATCH_MISE_CANDIDATE",
            "WORKFLOW_DISPATCH_LOCAL_PROOF",
            "mise_candidate is main-only workflow_dispatch",
            "mise_candidate cannot combine with local_proof",
            "pulp-build-vm-mise",
            "pulp-build-pr-head",
            "pulp-build-merge-group",
            "required_candidate_labels",
        ):
            self.assertIn(marker, text)
        guard = text.split("required_candidate_labels = {", 1)[1].split("}", 1)[0]
        self.assertIn('"pulp-build-pr-head"', guard)
        self.assertNotIn('"pulp-build-merge-group"', guard)

    def test_event_class_replaces_any_existing_managed_class(self) -> None:
        resolver = next(
            s for s in self.workflow["jobs"]["resolve-provider"]["steps"]
            if s.get("id") == "resolve"
        )["run"]
        self.assertIn("managed_event_classes = {", resolver)
        self.assertIn('"pulp-build-pr-head"', resolver)
        self.assertIn('"pulp-build-merge-group"', resolver)
        self.assertIn("label not in managed_event_classes", resolver)

    def test_activation_precedes_all_build_tool_use(self) -> None:
        names = [step.get("name") for step in self.steps]
        activate = names.index("Activate pinned mise candidate toolchain")
        enforce = names.index("Enforce pinned mise candidate toolchain")
        bootstrap = names.index("Bootstrap repository dependencies")
        report = names.index("Toolchain report against the manifest (warn only)")
        configure = names.index("Configure")
        self.assertLess(activate, bootstrap)
        self.assertLess(activate, enforce)
        self.assertLess(enforce, bootstrap)
        self.assertLess(activate, report)
        self.assertLess(activate, configure)
        self.assertNotIn("continue-on-error", self.steps[enforce])
        self.assertIn(
            "python3 tools/toolchain/check_env.py --require-tools --format github",
            self.steps[enforce]["run"],
        )
        text = json.dumps(self.steps[activate], sort_keys=True)
        for marker in (
            "mise-2026.10.17/bin/mise",
            'RUNNER_ARCH',
            "expected_mise_version",
            "expected_mise_sha",
            "shasum -a 256",
            "actual_mise_version",
            "MISE_ENV=toolchain",
            "MISE_TRUSTED_CONFIG_PATHS",
            "PATH=$HOME/.local/opt/mise-2026.10.17/bin:$HOME/.cargo/bin:$tool_path",
            "GITHUB_ENV",
        ):
            self.assertIn(marker, text)
        self.assertNotIn("runner.arch == 'ARM64'", self.steps[activate]["if"])
        self.assertNotIn("runner.arch == 'ARM64'", self.steps[enforce]["if"])

    def test_candidate_mise_runs_locked_with_auto_install_off(self) -> None:
        run = self.steps[
            [step.get("name") for step in self.steps].index(
                "Activate pinned mise candidate toolchain"
            )
        ]["run"]
        first_mise = run.index('"$mise" exec')
        for setting in ("MISE_LOCKED=1", "MISE_AUTO_INSTALL=0"):
            # Set before the first mise call, and exported to every later step.
            self.assertLess(run.index(f"export {setting}"), first_mise, setting)
            self.assertIn(f'echo "{setting}"', run.split(">> \"$GITHUB_ENV\"")[0], setting)

    def test_non_arm_candidate_fails_before_build(self) -> None:
        activation = self.steps[
            [step.get("name") for step in self.steps].index(
                "Activate pinned mise candidate toolchain"
            )
        ]
        run = activation["run"]
        self.assertIn('RUNNER_ARCH', run)
        self.assertIn('= "ARM64"', run)
        self.assertIn('exit 1', run)


class WgpuNativeDiagnosticWorkflowTest(unittest.TestCase):
    """The native callback diagnostic is advisory and fail-closed."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = _wgpu_native_diagnostic_workflow()
        cls.text = WGPU_NATIVE_DIAGNOSTIC_WORKFLOW_PATH.read_text(encoding="utf-8")

    def test_build_gate_does_not_run_the_advisory_diagnostic(self) -> None:
        build_steps = _build_steps()
        self.assertNotIn(
            "Run wgpu-native staged device-loss diagnostic (macOS)", build_steps
        )
        self.assertNotIn("pulp-gpu-wgpu-native-staged-diagnostic", WORKFLOW)

    def test_advisory_workflow_has_pull_request_paths_and_manual_dispatch(self) -> None:
        triggers = self.workflow.get("on", self.workflow.get(True, {}))
        self.assertIn("pull_request", triggers)
        self.assertIn("workflow_dispatch", triggers)
        paths = triggers["pull_request"]["paths"]
        self.assertIn(".github/workflows/wgpu-native-diagnostic.yml", paths)
        self.assertIn("test/cmake/render_gpu_surface_tests.cmake", paths)
        dispatch = triggers["workflow_dispatch"]["inputs"]["run_diagnostic"]
        self.assertEqual(dispatch["type"], "boolean")
        self.assertIs(dispatch["default"], True)

    def test_unavailable_runtime_is_a_typed_advisory_skip(self) -> None:
        self.assertIn('"status": "provider_unavailable"', self.text)
        self.assertIn('"reason": "provider_unavailable"', self.text)
        self.assertIn('"claim": "device_loss_callback_unavailable_after_destroy"', self.text)
        self.assertIn('"device_loss_observation": "probe_timeout_after_destroy"', self.text)
        self.assertIn("test -s \"$receipt\"", self.text)

    def test_receipt_checks_preserve_typed_callback_scope(self) -> None:
        for field in (
            '"status": "provider_unavailable"',
            '"device_loss_callback": "unavailable"',
            '"device_loss_proof": "unavailable"',
            '"device_loss_no_output_leases": "unavailable"',
            '"status": "passed"',
            '"device_loss_callback": "registered"',
            '"device_loss_scenario": "triggered"',
            '"device_loss_reason": "destroyed"',
            '"device_loss_proof": "callback_terminal_no_output_lease"',
            '"device_loss_no_output_leases": True',
            '"device_loss_reprime": "unavailable"',
            '"callback_fallback_proof": "unavailable"',
            '"product_proof": False',
        ):
            self.assertIn(field, self.text)
        self.assertIn("device_loss_terminal_records", self.text)
        self.assertIn("architecture-only", self.text)
        self.assertIn("does not prove a production", self.text)

    def test_advisory_runner_is_resolved_and_not_required_build_host(self) -> None:
        job = self.workflow["jobs"]["diagnostic"]
        self.assertEqual(job["needs"], "resolve-advisory-macos")
        self.assertIn("fromJSON(needs.resolve-advisory-macos.outputs.selector_json)", job["runs-on"])
        self.assertEqual(self.workflow["jobs"]["resolve-advisory-macos"]["runs-on"], "ubuntu-latest")
        self.assertIn("resolve_advisory_macos_runner.py", self.text)


class ProtectedReceiptWorkflowTest(unittest.TestCase):
    def test_pr_head_receipt_measurement_never_uploads_trusted_receipts(self) -> None:
        self.assertIn("name: Upload pull-request receipt measurement (shadow)", WORKFLOW)
        pr = WORKFLOW.split("name: Upload pull-request receipt measurement (shadow)", 1)[1].split(
            "      # Every excusal", 1
        )[0]
        self.assertIn("name: test-receipts-eval-macos-pr", pr)
        self.assertIn("retention-days: 3", pr)
        self.assertNotIn("name: test-receipts-macos", pr)
        trusted = WORKFLOW.split("name: Record per-test receipts (shadow)", 1)[1].split(
            "      # The receipts instrument", 1
        )[0]
        self.assertIn("github.event_name == 'merge_group'", trusted)

    def test_pr_receipt_measurement_keys_the_tested_merge_commit(self) -> None:
        step = WORKFLOW.split("name: Measure per-test receipts on pull-request head (shadow)", 1)[1].split(
            "name: Upload pull-request receipt measurement (shadow)", 1
        )[0]
        self.assertIn('--merge-sha "$GITHUB_SHA"', step)
        self.assertNotIn("pull_request.head.sha", step)
        self.assertIn('[ "$tested_sha" != "$GITHUB_SHA" ]', step)

    def test_verifier_comes_from_exact_protected_base(self) -> None:
        self.assertIn(
            'git show "$base:tools/scripts/protected_merge_receipt.py"', WORKFLOW
        )
        self.assertIn('--group-sha "$group"', WORKFLOW)

    def test_any_unavailable_receipt_retains_full_target(self) -> None:
        reuse_block = WORKFLOW.split("  protected-receipt-reuse:", 1)[1].split(
            "\n  build:", 1
        )[0]
        # Reuse (dropping the target from the matrix) happens only in the
        # branch where the protected-base copy both downloaded and verified.
        self.assertRegex(
            reuse_block,
            re.compile(
                r'if ! python3 "\$RUNNER_TEMP/protected_merge_receipt.py" download .*'
                r'elif python3 "\$RUNNER_TEMP/protected_merge_receipt.py" verify [^\n]*(\n[^\n]*)*?'
                r'\n\s*matrix="\$\(MATRIX_JSON=.*macos_reused=true.*\n\s*else\n',
                re.DOTALL,
            ),
        )
        # The checked-out copy only renders decision notes; it never decides.
        workspace_calls = re.findall(
            r"python3 tools/scripts/protected_merge_receipt.py (\S+)", reuse_block)
        self.assertEqual(set(workspace_calls), {"note", "publish-notes"})
        self.assertIn("--summary", reuse_block)
        self.assertIn(
            "receipt reuse unavailable for ${target}; full validation retained",
            reuse_block,
        )
        self.assertIn('matrix="$ORIGINAL_MATRIX"', reuse_block)
        build = WORKFLOW.split("\n  build:", 1)[1].split(
            "\n  windows-msvc-release-gate:", 1
        )[0]
        self.assertIn("always()", build)
        self.assertIn("protected-receipt-reuse.result != 'success'", build)
        self.assertIn(
            "protected-receipt-reuse.outputs.matrix_json || needs.resolve-provider.outputs.matrix_json",
            build,
        )

    def test_required_macos_alias_needs_subject_bound_reuse(self) -> None:
        alias = WORKFLOW.split("\n  macos-merge-group:", 1)[1].split(
            "\n  linux:", 1
        )[0]
        self.assertIn("protected-receipt-reuse.outputs.macos_reused == 'true'", alias)
        # The verdict lives in the script the job runs.
        self.assertIn("run: bash tools/ci/macos_merge_group_bootstrap.sh", alias)
        verdict = (Path(__file__).parents[2] / "tools/ci/macos_merge_group_bootstrap.sh").read_text(
            encoding="utf-8"
        )
        self.assertIn("protected receipt decision unavailable", verdict)

    def test_receipts_are_only_published_after_successful_pr_validation(self) -> None:
        issue = WORKFLOW.split("- name: Issue exact protected-validation receipt", 1)[1].split(
            "\n      - name:", 1
        )[0]
        condition = issue.split("run: |", 1)[0]
        self.assertIn("github.event_name == 'pull_request'", condition)
        self.assertIn("success()", condition)
        # success() alone also holds when the Test step was skipped; the
        # receipt must require that the tests actually ran and passed.
        self.assertIn("steps.ctest.outcome == 'success'", condition)
        for flag in ("--ctest-exit-file", "--ctest-selection", "--ctest-selected-json", "--ctest-junit"):
            self.assertIn(flag, issue)

    def test_ctest_step_records_receipt_evidence(self) -> None:
        test_step = WORKFLOW.split("- name: Test (non-Windows)", 1)[1].split(
            "\n      - name:", 1
        )[0]
        self.assertIn("id: ctest", test_step)
        self.assertIn('"$evidence_dir/selection.json"', test_step)
        self.assertIn("ctest --show-only=json-v1 --test-dir", test_step)
        self.assertIn('"$evidence_dir/exit-code"', test_step)
        self.assertIn("--output-junit", test_step)
        self.assertIn("id: protected_receipt", WORKFLOW)
        self.assertIn("steps.protected_receipt.outcome == 'success'", WORKFLOW)
        self.assertIn("steps.protected_receipt.outputs.path", WORKFLOW)
        self.assertNotIn("steps.protected-receipt", WORKFLOW)
        self.assertIn("retention-days: 2", WORKFLOW)

    def test_receipt_uses_the_checkout_that_was_built_not_event_sha(self) -> None:
        issuer = WORKFLOW.split(
            "      - name: Issue exact protected-validation receipt", 1
        )[1].split("      - name: Publish exact protected-validation receipt", 1)[0]
        self.assertIn(
            "checkout_sha=\"$(git rev-parse --verify 'HEAD^{commit}')\"", issuer
        )
        self.assertIn('--checkout-sha "$checkout_sha"', issuer)
        self.assertNotIn('--checkout-sha "$GITHUB_SHA"', issuer)
        self.assertIn('--base-sha "$PR_BASE_SHA" --head-sha "$PR_HEAD_SHA"', issuer)


class LinuxRuntimeNodeProvisioningTest(unittest.TestCase):
    """The Linux matrix must provision Node before materialized-runtime npm ci."""

    _SUPPORTED_SETUP_NODE_USES = {
        "actions/setup-node@v4",
        "actions/setup-node@v7",
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls.steps = _build_steps()
        cls.setup = cls.steps["Set up Node.js for materialized runtime tests (Linux)"]
        cls.install = cls.steps["Install materialized runtime Node test dependencies (Linux)"]

    def test_setup_node_is_linux_only_and_pinned(self) -> None:
        self.assertEqual(self.setup["if"], "runner.os == 'Linux'")
        self.assertIn(self.setup["uses"], self._SUPPORTED_SETUP_NODE_USES)
        self.assertEqual(self.setup["with"]["node-version"], "22.15.0")
        # npm, except a pr_number dispatch, which saves no cache.
        self.assertEqual(self.setup["with"]["cache"], "${{ inputs.pr_number == '' && 'npm' || '' }}")
        self.assertEqual(
            self.setup["with"]["cache-dependency-path"],
            "tools/import-design/jsx-runtime/package-lock.json",
        )

    def test_runtime_install_is_linux_only_and_follows_provisioning(self) -> None:
        self.assertEqual(self.install["if"], "runner.os == 'Linux'")
        self.assertIn("npm ci --prefix tools/import-design/jsx-runtime", self.install["run"])
        names = [step.get("name") for step in _workflow()["jobs"]["build"]["steps"]]
        self.assertLess(names.index(self.setup["name"]), names.index(self.install["name"]))

    def test_runtime_install_is_present_for_macos(self) -> None:
        steps = _build_steps()
        install = steps["Install materialized runtime Node test dependencies (macOS)"]
        self.assertEqual(install["if"], "runner.os == 'macOS'")
        self.assertIn("npm ci --prefix tools/import-design/jsx-runtime", install["run"])

    def test_other_matrix_legs_do_not_claim_linux_runtime_install(self) -> None:
        self.assertNotIn("runner.os != 'Linux'", str(self.install["if"]))
        self.assertNotIn("npm ci --prefix tools/import-design/jsx-runtime", self.setup.get("run", ""))


class SanitizerRuntimeNodeProvisioningTest(unittest.TestCase):
    """ASan and UBSan provision JSX runtime dependencies before CTest."""

    _SUPPORTED_SETUP_NODE_USES = {
        "actions/setup-node@v4",
        "actions/setup-node@v7",
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = _sanitizers_workflow()

    def test_asan_and_ubsan_install_locked_runtime_dependencies_before_ctest(self) -> None:
        for job_name in ("asan", "ubsan"):
            with self.subTest(job=job_name):
                steps = self.workflow["jobs"][job_name]["steps"]
                names = [step.get("name") for step in steps]
                setup_name = "Set up Node.js for materialized runtime tests"
                install_name = "Install materialized runtime Node test dependencies"
                self.assertIn(setup_name, names)
                self.assertIn(install_name, names)
                setup = next(step for step in steps if step.get("name") == setup_name)
                install = next(step for step in steps if step.get("name") == install_name)
                self.assertIn(setup.get("uses"), self._SUPPORTED_SETUP_NODE_USES)
                self.assertEqual(setup["with"].get("node-version"), "22.15.0")
                self.assertEqual(setup["with"].get("cache"), "npm")
                self.assertEqual(
                    setup["with"].get("cache-dependency-path"),
                    "tools/import-design/jsx-runtime/package-lock.json",
                )
                self.assertIn(
                    "npm ci --prefix tools/import-design/jsx-runtime --no-audit --no-fund",
                    install.get("run", ""),
                )
                first_ctest = next(
                    index for index, step in enumerate(steps)
                    if "ctest" in str(step.get("run", ""))
                )
                self.assertLess(names.index(setup_name), first_ctest)
                self.assertLess(names.index(install_name), first_ctest)


class SameShaProofPlacementTest(unittest.TestCase):
    """A same-SHA proof must not publish through any workflow write sink."""

    @staticmethod
    def _repo_workflows() -> list[tuple[str, dict[str, object]]]:
        folder = Path(__file__).parents[2] / ".github/workflows"
        return [(path.name, yaml.safe_load(path.read_text(encoding="utf-8")))
                for path in sorted(folder.glob("*.yml"))]

    def test_no_real_workflow_publishes_from_a_same_sha_proof_job(self) -> None:
        workflows = self._repo_workflows()
        self.assertGreater(len(workflows), 20, "the workflow folder was not read")
        for name, workflow in workflows:
            with self.subTest(workflow=name):
                self.assertEqual(_same_sha_proof_writes(workflow), [])

    def test_prose_about_a_same_sha_dispatch_is_not_a_proof_job(self) -> None:
        workflow = self._workflow_with_steps([
            {"name": "Note", "run": "echo 'a same-sha dispatch replaced it'"},
            {"name": "Upload ledger", "uses": "actions/upload-artifact@v7"},
        ])
        self.assertEqual(_same_sha_proof_writes(workflow), [])

    def test_chained_and_implicit_sinks_are_caught(self) -> None:
        for step in (
            {"uses": "actions/cache@v4"},
            {"uses": "softprops/action-gh-release@v2"},
            {"run": "set -e; gh release upload tag proof.json"},
            {"run": "x=$(gh api -X POST repos/example/issues)"},
            {"run": "gh pr comment 1 --body proof"},
            {"run": "foo && gh workflow run build.yml"},
        ):
            with self.subTest(step=step):
                writes = _same_sha_proof_writes(self._workflow_with_steps([
                    {"name": "same-sha proof", "run": "true"}, step]))
                self.assertTrue(writes)

    @staticmethod
    def _workflow_with_steps(steps: list[dict[str, object]]) -> dict[str, object]:
        return {"jobs": {"proof": {"steps": steps}}}

    def test_neutral_named_upload_is_rejected(self) -> None:
        workflow = self._workflow_with_steps([
            {"name": "Run same-SHA proof", "run": "python3 tools/ci/flake_same_sha.py"},
            {"name": "Collect diagnostics", "uses": "actions/upload-artifact@v7"},
        ])
        self.assertEqual(
            _same_sha_proof_writes(workflow),
            [("proof", "Collect diagnostics", "actions/upload-artifact@v7")],
        )

    def test_shell_uploads_are_rejected_under_neutral_names(self) -> None:
        commands = (
            "gh release upload tag proof.json",
            "gh api --method POST repos/example/releases",
            "gh api --method=POST repos/example/releases",
            "gh api -XPOST repos/example/releases",
            "gh api -f body=proof repos/example/releases",
            "curl --upload-file proof.json https://example.test/upload",
            "curl -T proof.json https://example.test/upload",
            "curl -Tproof.json https://example.test/upload",
            "uses: actions/cache/save@v7",
        )
        for command in commands:
            with self.subTest(command=command):
                step = {"name": "Record details", "run": command}
                if command.startswith("uses:"):
                    step = {"name": "Record details", "uses": command.removeprefix("uses: ").strip()}
                writes = _same_sha_proof_writes(self._workflow_with_steps([
                    {"name": "same-sha proof", "run": "true"}, step
                ]))
                self.assertEqual(len(writes), 1, command)

    def test_upload_like_text_in_comments_is_not_a_write(self) -> None:
        workflow = self._workflow_with_steps([
            {"name": "same-sha proof", "run": "true"},
            {"name": "Record details", "run": "# gh api --method POST repos/example/releases\necho 'curl -Tproof.json'"},
        ])
        self.assertEqual(_same_sha_proof_writes(workflow), [])

    def test_unrelated_workflows_are_not_scanned(self) -> None:
        workflow = self._workflow_with_steps([
            {"name": "Ordinary test", "run": "gh release upload tag proof.json"},
        ])
        self.assertEqual(_same_sha_proof_writes(workflow), [])

def _build_steps() -> dict[str, dict[str, object]]:
    steps = _workflow()["jobs"]["build"]["steps"]
    return {step["name"]: step for step in steps if "name" in step}


def _evaluate_if(expression: object, context: dict[str, object]) -> bool:
    """Evaluate a GitHub Actions step condition over a small literal context."""
    return bool(_evaluate(expression, context))


def _evaluate(expression: object, context: dict[str, object]) -> object:
    """Evaluate a GitHub Actions expression over a small literal context.

    Returns the expression's value, so `a && 'x' || 'y'` yields the string a
    job `name:` would get.

    Supports exactly what these step conditions use: `&&`, `||`, `!`, `==`,
    `!=`, parentheses, single-quoted strings, dotted context names, and the
    status functions. An unknown name is '' (GitHub reads a missing step
    output as an empty string), so a condition that forgets a clause cannot
    pass by raising.
    """
    if isinstance(expression, bool):  # YAML reads a bare `true` as a bool
        return expression
    expression = expression.replace("${{", "").replace("}}", "")
    tokens = re.findall(
        r"\s+|&&|\|\||!=|==|!|\(|\)|'[^']*'|[A-Za-z_][A-Za-z0-9_.\-]*(?:\(\))?",
        expression)
    assert "".join(tokens) == expression, f"unparsed condition: {expression!r}"
    python = []
    for token in tokens:
        if token.isspace():
            python.append(" ")
        elif token in ("&&", "||", "!"):
            python.append({"&&": " and ", "||": " or ", "!": " not "}[token])
        elif token in ("==", "!=", "(", ")") or token.startswith("'"):
            python.append(token)
        elif token in ("true", "false"):
            python.append(repr(token == "true"))
        else:
            python.append(repr(context.get(token, "")))
    return eval("".join(python), {"__builtins__": {}})  # noqa: S307


class ReadyPullRequestReceiptTest(unittest.TestCase):
    """The receipt is issued from a ready head's full run, and from nothing else."""

    @classmethod
    def setUpClass(cls) -> None:
        steps = _build_steps()
        cls.decide = steps["Decide pull-request test suite"]
        cls.fast = steps["Test fast deterministic tier (pull request head)"]
        cls.full = steps["Test (non-Windows)"]
        cls.issue = steps["Issue exact protected-validation receipt"]
        cls.publish = steps["Publish exact protected-validation receipt"]

    def _context(self, event, suite="", ctest_outcome="", success=True, key="macos",
                 os_name="macOS"):
        return {
            "runner.os": os_name, "github.event_name": event, "matrix.key": key,
            "steps.pr_suite.outputs.suite": suite,
            "steps.ctest.outcome": ctest_outcome,
            "success()": success, "failure()": not success,
        }

    def test_ready_pull_request_runs_the_full_suite_as_evidence(self) -> None:
        ready = self._context("pull_request", suite="full")
        self.assertTrue(_evaluate_if(self.decide["if"], ready))
        self.assertTrue(_evaluate_if(self.fast["if"], ready))
        self.assertTrue(_evaluate_if(self.full["if"], ready))
        self.assertEqual(
            _evaluate_if(self.full["continue-on-error"], ready), False,
            "an armed head's full run must gate queue admission")

    def test_ordinary_pull_request_push_keeps_only_the_fast_tier(self) -> None:
        for suite in ("fast", ""):
            ordinary = self._context("pull_request", suite=suite)
            self.assertTrue(_evaluate_if(self.fast["if"], ordinary))
            self.assertFalse(_evaluate_if(self.full["if"], ordinary), suite)
            self.assertTrue(
                _evaluate_if(self.full["continue-on-error"], ordinary),
                "ordinary pull-request runs keep the skipped full step non-gating")

    def test_armed_full_suite_failure_is_not_downgraded_to_green(self) -> None:
        armed = self._context("pull_request", suite="full", ctest_outcome="failure")
        self.assertFalse(
            _evaluate_if(self.full["continue-on-error"], armed),
            "a failed armed full suite must make the required check red")

    def test_audited_ejected_heads_would_be_blocked(self) -> None:
        # Replay the six armed heads named by the fleet-completion audit. Their
        # full-suite evidence was red while the required check stayed green.
        for pr in (8933, 9036, 9283, 9577, 10084, 10115):
            with self.subTest(pr=pr):
                armed_failure = self._context(
                    "pull_request", suite="full", ctest_outcome="failure")
                self.assertFalse(
                    _evaluate_if(self.full["continue-on-error"], armed_failure),
                    f"audit PR #{pr} must be refused before queue admission")

    def test_merge_group_and_opted_in_push_run_the_full_suite_as_the_gate(self) -> None:
        for event, push_var in (("merge_group", ""), ("push", "1")):
            ctx = {**self._context(event), "vars.PULP_PUSH_LINUX_TESTS": push_var}
            self.assertTrue(_evaluate_if(self.full["if"], ctx), event)
            self.assertFalse(_evaluate_if(self.fast["if"], ctx))
            self.assertFalse(_evaluate_if(self.full["continue-on-error"], ctx), event)

    def test_push_skips_the_full_suite_unless_opted_in(self) -> None:
        ctx = {**self._context("push"), "vars.PULP_PUSH_LINUX_TESTS": ""}
        self.assertFalse(_evaluate_if(self.full["if"], ctx))

    def test_issuer_runs_only_after_a_ready_heads_full_suite_passed(self) -> None:
        passed = self._context("pull_request", suite="full", ctest_outcome="success")
        self.assertTrue(_evaluate_if(self.issue["if"], passed))
        self.assertTrue(_evaluate_if(self.issue["if"], {**passed, "matrix.key": "linux"}))
        refused = {
            "fast tier (Test skipped)": self._context(
                "pull_request", suite="fast", ctest_outcome="skipped"),
            "full suite failed (continue-on-error)": self._context(
                "pull_request", suite="full", ctest_outcome="failure"),
            "earlier step failed": self._context(
                "pull_request", suite="full", ctest_outcome="success", success=False),
            "merge group": self._context("merge_group", ctest_outcome="success"),
            "push": self._context("push", ctest_outcome="success"),
            "windows leg": self._context(
                "pull_request", suite="full", ctest_outcome="success", key="windows"),
        }
        for label, ctx in refused.items():
            self.assertFalse(_evaluate_if(self.issue["if"], ctx), label)

    def test_published_name_is_the_one_the_merge_group_looks_up(self) -> None:
        # The consumer's lookup is the exact-match binding: same target, the
        # PR head the group merged, and the base it merged onto. A receipt
        # published under any other name is simply never found.
        published = self.publish["with"]["name"]
        self.assertEqual(
            published,
            "protected-validation-${{ matrix.key }}-"
            "${{ github.event.pull_request.head.sha }}-"
            "${{ github.event.pull_request.base.sha }}",
        )
        self.assertIn(
            'artifact_name="protected-validation-${target}-${head}-${base}"', WORKFLOW)
        self.assertIn('read -r group base head extra <<< "$parents"', WORKFLOW)


class NoPrGateSettleTest(unittest.TestCase):
    """The PR gate settle window is gone and nothing waits on it.

    A superseding push that lands inside about five minutes cancels the run
    before its macOS leg claims a gate VM anyway, and pushes that cancel a
    claimed VM arrive many minutes apart, so a wait long enough to catch them
    costs every native pull-request run more latency than the VM time it
    saves. The measurement is in docs/guides/local-ci.md.
    """

    def test_no_settle_job_and_build_needs_only_the_preamble(self) -> None:
        jobs = _workflow()["jobs"]
        self.assertNotIn("pr-gate-settle", jobs)
        # `cheap-first` is no settle window: it waits on the cheap required
        # checks' verdict, not a clock (CheapFirstGateTest).
        self.assertEqual(jobs["build"]["needs"],
                         ["resolve-provider", "classify", "protected-receipt-reuse", "cheap-first"])
        self.assertNotIn("PULP_PR_GATE_SETTLE_SECONDS", WORKFLOW)
        # A skipped `needs` entry (local_proof skips the reuse job) must not
        # skip the native matrix; the status function is what prevents it.
        self.assertIn("!cancelled()", " ".join(jobs["build"]["if"].split()))


class LocalProofWorkflowTest(unittest.TestCase):
    def setUp(self) -> None:
        self.workflow = _workflow()
        self.jobs = self.workflow["jobs"]

    def test_local_proof_is_default_off_and_dispatch_only(self) -> None:
        triggers = self.workflow.get("on", self.workflow.get(True, {}))
        local_proof = triggers["workflow_dispatch"]["inputs"]["local_proof"]
        self.assertIs(local_proof["default"], False)
        self.assertEqual(local_proof["type"], "boolean")

        job = self.jobs["local-proof"]
        condition = job["if"]
        self.assertIn("github.event_name == 'workflow_dispatch'", condition)
        self.assertIn("github.ref == 'refs/heads/main'", condition)
        self.assertIn("inputs.local_proof", condition)
        self.assertEqual(job["permissions"], {})

    def test_local_proof_requests_exact_protected_m1_assignment(self) -> None:
        runs_on = self.jobs["local-proof"]["runs-on"]
        self.assertEqual(runs_on["group"], "pulp-trusted-build")
        self.assertEqual(
            runs_on["labels"],
            [
                "self-hosted",
                "macOS",
                "ARM64",
                "pulp-build",
                "pulp-build-vm",
                "pulp-build-merge-group",
            ],
        )

    def test_local_proof_executes_no_repository_source_and_is_bounded(self) -> None:
        job = self.jobs["local-proof"]
        self.assertEqual(job["timeout-minutes"], 12)
        self.assertEqual(len(job["steps"]), 1)
        step = job["steps"][0]
        self.assertNotIn("uses", step)
        self.assertIn("sleep 600", step["run"])
        text = json.dumps(job, sort_keys=True)
        for forbidden in (
            "actions/checkout",
            "github.token",
            "GITHUB_TOKEN",
            "GH_TOKEN",
            "git ",
            "cmake",
            "python",
        ):
            self.assertNotIn(forbidden, text)

    def test_local_proof_has_a_unique_non_cancelling_concurrency_domain(self) -> None:
        concurrency = self.workflow["concurrency"]
        self.assertIn("inputs.local_proof", concurrency["group"])
        self.assertIn("github.run_id", concurrency["group"])
        self.assertIn("github.ref", concurrency["group"])
        self.assertIn("!inputs.local_proof", concurrency["cancel-in-progress"])

    def test_no_job_gates_itself_on_always(self) -> None:
        # `always()` runs a job even when the run has been CANCELLED, so a superseded
        # run keeps building and keeps holding its concurrency group. Every newer head
        # then waits at `pending`, which is indistinguishable from runner starvation,
        # and only a force-cancel (which bypasses `always()`) releases it.
        # `!cancelled()` buys the same thing the `always()` here was for: it still
        # evaluates when an upstream need failed or was skipped.
        offenders = {
            name: " ".join(str(job.get("if", "")).split())
            for name, job in self.jobs.items()
            if "always()" in str(job.get("if", ""))
        }
        self.assertEqual(
            offenders,
            {},
            "job-level `always()` keeps a cancelled run alive and holds the "
            f"concurrency group; use `!cancelled()`. offenders: {offenders}",
        )

    def test_the_always_scan_reaches_the_jobs(self) -> None:
        # Guards the scan above: an empty job map would pass it vacuously.
        self.assertGreater(len(self.jobs), 5)
        self.assertIn("build", self.jobs)
        self.assertEqual(
            {n for n, j in {"a": {"if": "always() && x"}, "b": {"if": "!cancelled()"}}.items()
             if "always()" in str(j.get("if", ""))},
            {"a"},
        )

    def test_cancellation_sensitive_jobs_still_run_on_upstream_failure(self) -> None:
        # `!cancelled()` must not regress the reason the gate was permissive: the
        # alias jobs report an outcome when an upstream need did NOT succeed.
        for name in ("macos", "linux", "windows"):
            with self.subTest(job=name):
                condition = " ".join(str(self.jobs[name].get("if", "")).split())
                self.assertIn("!cancelled()", condition)
                self.assertNotIn("always()", condition)

    def test_local_proof_structurally_suppresses_every_ordinary_job(self) -> None:
        ordinary = set(self.jobs) - {"local-proof"}
        self.assertTrue(ordinary)
        for name in sorted(ordinary):
            with self.subTest(job=name):
                condition = " ".join(str(self.jobs[name].get("if", "")).split())
                # Dispatch inputs are absent on pull_request/merge_group events.
                # The workflow therefore uses an event-aware equivalent guard;
                # retain acceptance of the original direct negation as well.
                self.assertTrue(
                    "!inputs.local_proof" in condition
                    or (
                        "inputs.local_proof != true" in condition
                        and "inputs.local_proof != 'true'" in condition
                    ),
                    condition,
                )


class CtestParallelismTest(unittest.TestCase):
    """The non-Windows ctest -j follows a declared tartci lease, capped at 8.

    Runs the derivation lines exactly as build.yml declares them, with a stub
    getconf standing in for the runner's core count. A runner that declares no
    lease keeps the prior -j8, so the change rolls out host by host.
    """

    @classmethod
    def setUpClass(cls) -> None:
        match = re.search(
            r'^( *ctest_jobs=8$.*?)^ *echo "ctest parallelism',
            WORKFLOW,
            re.DOTALL | re.MULTILINE,
        )
        assert match, "build.yml no longer derives ctest_jobs"
        cls.snippet = match.group(1) + 'echo "$ctest_jobs"\n'

    def _jobs(self, cores: str | None, guest: str | None = None) -> int:
        import os
        import subprocess
        import tempfile

        with tempfile.TemporaryDirectory() as tmp:
            stub = Path(tmp) / "getconf"
            body = f"echo {cores}" if cores is not None else "exit 1"
            stub.write_text(f"#!/bin/bash\n{body}\n", encoding="utf-8")
            stub.chmod(0o755)
            env = {**os.environ, "PATH": f"{tmp}{os.pathsep}{os.environ['PATH']}"}
            env.pop("TARTCI_GUEST_CORES", None)
            if guest is not None:
                env["TARTCI_GUEST_CORES"] = guest
            proc = subprocess.run(
                ["bash", "-c", "set -euo pipefail\n" + self.snippet],
                env=env, capture_output=True, text=True, check=True,
            )
        return int(proc.stdout.strip())

    def test_undeclared_runner_keeps_the_prior_parallelism(self) -> None:
        self.assertEqual(self._jobs("3"), 8)
        self.assertEqual(self._jobs("28"), 8)

    def test_small_guest_is_not_oversubscribed(self) -> None:
        self.assertEqual(self._jobs("3", guest="3"), 3)
        self.assertEqual(self._jobs("6", guest="6"), 6)

    def test_large_guest_is_capped_at_eight(self) -> None:
        self.assertEqual(self._jobs("12", guest="12"), 8)

    def test_declared_lease_can_only_narrow(self) -> None:
        self.assertEqual(self._jobs("12", guest="3"), 3)
        self.assertEqual(self._jobs("6", guest="16"), 6)
        self.assertEqual(self._jobs(None, guest="3"), 3)

    def test_garbage_is_ignored(self) -> None:
        for bad in ("", "0", "abc", "-2"):
            with self.subTest(value=bad):
                self.assertEqual(self._jobs("6", guest=bad), 8)

    def test_non_windows_ctest_uses_the_derived_value(self) -> None:
        self.assertIn('-j"$ctest_jobs" --timeout 120', WORKFLOW)



class ArtifactUploadResilienceTest(unittest.TestCase):
    """An artifact-service reset after green tests must not red the gate."""

    SDK = "Upload exact GPU-audio SDK (macOS ARM64)"
    WAIT = "Wait before retrying the GPU-audio SDK upload"
    SDK_RETRY = "Upload exact GPU-audio SDK (macOS ARM64, retry)"
    CTEST_LOGS = "Upload ctest logs and JUnit report"

    @classmethod
    def setUpClass(cls) -> None:
        cls.steps = _build_steps()
        cls.order = [step.get("name") for step in _workflow()["jobs"]["build"]["steps"]]

    def test_ctest_log_upload_is_diagnostic_only(self) -> None:
        step = self.steps[self.CTEST_LOGS]
        self.assertIs(step.get("continue-on-error"), True)
        self.assertIn("always()", str(step["if"]))

    def test_sdk_upload_failure_is_retried_after_a_pause(self) -> None:
        first = self.steps[self.SDK]
        step_id = first.get("id")
        self.assertTrue(step_id, "the first SDK upload needs an id the retry can read")
        # Without continue-on-error a failed first attempt fails the job and the
        # retry, which runs only on success(), would never start.
        self.assertIs(first.get("continue-on-error"), True)
        for name in (self.WAIT, self.SDK_RETRY):
            with self.subTest(step=name):
                condition = self.steps[name]["if"]
                self.assertEqual(condition, f"steps.{step_id}.outcome == 'failure'")
                self.assertTrue(_evaluate_if(condition, {f"steps.{step_id}.outcome": "failure"}))
                for outcome in ("success", "skipped", ""):
                    self.assertFalse(
                        _evaluate_if(condition, {f"steps.{step_id}.outcome": outcome}))
        self.assertEqual(
            self.order.index(self.SDK) + 2, self.order.index(self.SDK_RETRY))
        self.assertEqual(self.order.index(self.SDK) + 1, self.order.index(self.WAIT))
        self.assertRegex(self.steps[self.WAIT]["run"], r"sleep [1-9][0-9]+")

    def test_sdk_retry_keeps_the_published_artifact_contract(self) -> None:
        first = self.steps[self.SDK]["with"]
        retry_step = self.steps[self.SDK_RETRY]
        retry = retry_step["with"]
        self.assertEqual(retry_step["uses"], self.steps[self.SDK]["uses"])
        for key in ("name", "path", "if-no-files-found", "retention-days", "compression-level"):
            with self.subTest(key=key):
                self.assertEqual(retry.get(key), first.get(key))
        self.assertIn("pulp-gpu-audio-sdk-${{ github.sha }}-", retry["name"])
        # A reset can land after the artifact record exists.
        self.assertIs(retry.get("overwrite"), True)
        # Consumers rely on the artifact: a job that never published it fails.
        self.assertNotIn("continue-on-error", retry_step)

    def test_who_publishes_the_sdk_when_a_pull_request_does_not_build(self) -> None:
        # Most heads build nothing (tools/ci/macos_pr_lane.py), so the merge
        # group must publish, and so must a dispatch of the branch, which is how
        # a consumer gets an unmerged SDK. A `pr_number` dispatch publishes none.
        full = {"runner.os": "macOS", "matrix.key": "macos", "matrix.lane": "full",
                "needs.classify.outputs.agent_capability_installed_sdk_required": "true",
                "inputs.pr_number": ""}
        condition = self.steps[self.SDK]["if"]
        for event in ("merge_group", "workflow_dispatch", "pull_request"):
            with self.subTest(event=event):
                self.assertTrue(_evaluate_if(condition, {**full, "github.event_name": event}))
        for change in ({"github.event_name": "workflow_dispatch", "inputs.pr_number": "42"},
                       {"github.event_name": "pull_request", "matrix.lane": "contract"}):
            with self.subTest(change=change):
                self.assertFalse(_evaluate_if(condition, {**full, **change}))

    def test_unread_uploads_never_red_the_gate(self) -> None:
        # Nothing gates on these: the plugin bundles are a human download and
        # a lost iOS marker only costs a later rebuild.
        for name in ("Upload plugin bundles (macOS)", "Record iOS gate digest"):
            with self.subTest(step=name):
                self.assertIs(self.steps[name].get("continue-on-error"), True)

    def test_macos_plugin_bundles_stay_off_the_merge_group_gate(self) -> None:
        # The bundles are a human download; uploading them on merge_group held
        # the required `macos` verdict for 69-104 s. A plain dispatch still
        # produces them.
        cond = " ".join(str(self.steps["Upload plugin bundles (macOS)"].get("if", "")).split())
        self.assertIn("github.event_name != 'merge_group'", cond)
        self.assertIn("github.event_name != 'pull_request'", cond)
        self.assertNotIn("workflow_dispatch", cond)

    def test_evidence_publishes_still_fail_the_job(self) -> None:
        # Receipts and verification evidence are read by merge decisions; a
        # job that did not publish them must not look green.
        for name in ("Publish exact protected-validation receipt",
                     "Publish A2T structural verification"):
            with self.subTest(step=name):
                self.assertNotIn("continue-on-error", self.steps[name])


class MacosApprovalGateTest(unittest.TestCase):
    """An unapproved PR head's macOS leg runs only its contract lane.

    Most pull-request heads never merge, and their full macOS runs were the
    largest share of the eight-VM fleet. Without `macos-ci` the leg configures,
    runs the pr-fast and pr-guard tiers (the PR-caused failures that otherwise
    eject merge-group batches) and stops; the build and the tests it feeds wait
    for the label the arm sweep applies to an approved head. Any other label
    starts a run that does nothing.
    """

    APP = "shipyard-local[bot]"
    NOOP = {"github.event_name": "pull_request", "github.event.action": "labeled",
            "github.event.label.name": "queue-unblock", "github.event.sender.login": APP,
            "vars.PULP_MACOS_PR_GATING": "true"}
    APPROVAL = {**NOOP, "github.event.label.name": "macos-ci"}
    CONTRACT = {"github.event_name": "pull_request", "runner.os": "macOS",
                "matrix.key": "macos", "matrix.lane": "contract",
                "runner.environment": "self-hosted",
                "needs.classify.outputs.agent_capability_installed_sdk_required": "true",
                "success()": True, "failure()": False}
    # Steps that need the build, or are the expensive tests it feeds.
    BUILD_FED = (
        "Build",
        "Decide pull-request test suite",
        "Test what this pull request reaches (pull request head)",
        "Test (non-Windows)",
        "Observe GPU adapter contract (self-hosted macOS)",
        "Test installed SDK capability contract (affected changes)",
        "Install and publish exact GPU-audio SDK (macOS ARM64)",
        "Upload exact GPU-audio SDK (macOS ARM64)",
        "Record per-test results for reuse replay (macOS)",
    )

    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = _workflow()
        cls.jobs = cls.workflow["jobs"]
        cls.triggers = cls.workflow.get("on", cls.workflow.get(True, {}))
        cls.steps = _build_steps()

    def test_a_label_event_starts_no_run(self) -> None:
        # A label event's run is a newer check suite with no `macos` check run,
        # and it shadows the head's required `macos` context for the merge queue.
        self.assertEqual(self.triggers["pull_request"]["types"],
                         ["opened", "synchronize", "reopened"])
        # merge_group and push keep every event; nothing about them is labelled.
        self.assertIsNone(self.triggers["merge_group"])
        self.assertEqual(self.triggers["push"], {"branches": ["main"]})

    def test_only_the_apps_approval_shares_the_pull_requests_concurrency_group(self) -> None:
        group = self.workflow["concurrency"]["group"]
        noop = "build-label-noop-42"
        for context, expected in (
                (self.APPROVAL, "build-refs/pull/1/merge"),
                (self.NOOP, noop),
                ({**self.APPROVAL, "github.event.sender.login": "a-maintainer"}, noop),
                ({**self.APPROVAL, "vars.PULP_MACOS_PR_GATING": ""}, noop),
                ({"github.event_name": "pull_request", "github.event.action": "synchronize"},
                 "build-refs/pull/1/merge")):
            with self.subTest(context=context):
                # The Linux-only dispatch clause is dispatch-only; it is evaluated
                # in test_build_pr_dispatch.LinuxOnlyDispatchTest.
                value = (group.replace("(github.event_name == 'workflow_dispatch' && !inputs.run_macos && inputs.pr_number == '')"
                                       " && format('linux-only-{0}', github.ref) || ", "")
                         .replace("format('label-noop-{0}', github.run_id)", "'label-noop-42'")
                         .replace("format('local-proof-{0}', github.run_id)", "'local-proof-42'"))
                value = "build-" + str(_evaluate(value.split("build-", 1)[1],
                                                 {**context, "github.ref": "refs/pull/1/merge"}))
                self.assertEqual(value, expected)

    def test_another_label_skips_every_job_that_survives_a_skipped_need(self) -> None:
        # The roots skip outright. The aliases evaluate after a skipped need
        # (`!cancelled()`), so each needs the clause itself or it fails closed
        # on the head. Everything else needs a root and is skipped with it.
        skipped = {**self.NOOP, "needs.resolve-provider.result": "skipped",
                   "needs.classify.result": "skipped"}
        approval = {**skipped, "github.event.label.name": "macos-ci"}
        for name in ("resolve-provider", "classify", "cheap-first", "macos", "linux", "windows"):
            with self.subTest(job=name):
                self.assertFalse(_evaluate_if(self.jobs[name]["if"], skipped))
                for untrusted in ({"github.event.sender.login": "a-maintainer"},
                                  {"vars.PULP_MACOS_PR_GATING": ""}):
                    self.assertFalse(_evaluate_if(self.jobs[name]["if"],
                                                  {**approval, **untrusted}))
        # The App's approval runs the preamble and the macOS alias; Linux and
        # Windows stay no-ops, because a label event's run is macOS-only.
        for name in ("resolve-provider", "classify", "cheap-first", "macos"):
            with self.subTest(job=name):
                self.assertTrue(_evaluate_if(self.jobs[name]["if"], approval))
        for name in ("linux", "windows"):
            with self.subTest(job=name):
                self.assertFalse(_evaluate_if(self.jobs[name]["if"], approval))
        for name, job in self.jobs.items():
            if name in ("local-proof", "resolve-provider", "classify", "cheap-first"):
                continue
            with self.subTest(job=name):
                self.assertTrue(job.get("needs"), f"{name} must hang off a root")

    def test_a_skipped_alias_never_carries_a_reporting_name(self) -> None:
        skipped = {**self.NOOP, "needs.resolve-provider.result": "skipped",
                   "needs.classify.result": "skipped"}
        for name, unused in (("macos", "macos-pr-unused"),
                             ("linux", "linux-label-noop"),
                             ("windows", "windows-label-noop")):
            with self.subTest(job=name):
                self.assertEqual(_evaluate(self.jobs[name]["name"], skipped), unused)
        self.assertEqual(_evaluate(self.jobs["linux"]["name"], {"github.event_name": "push"}),
                         "linux")

    def test_the_resolver_hands_the_lane_rule_its_inputs(self) -> None:
        env = self.jobs["resolve-provider"]["steps"][1]["env"]
        self.assertEqual(env["PULP_MACOS_PR_GATING"], "${{ vars.PULP_MACOS_PR_GATING || '' }}")
        self.assertEqual(env["PR_SENDER"], "${{ github.event.sender.login }}")
        self.assertEqual(env["PR_EVENT_ACTION"], "${{ github.event.action }}")
        self.assertIn('"macos_pr_lane.py"', self.jobs["resolve-provider"]["steps"][1]["run"])

    def test_the_contract_lane_skips_the_build_and_what_it_feeds(self) -> None:
        for name in self.BUILD_FED:
            with self.subTest(step=name):
                condition = self.steps[name].get("if")
                self.assertFalse(_evaluate_if(condition, self.CONTRACT))
        # Control: the full lane still builds on the same event.
        self.assertTrue(_evaluate_if(self.steps["Build"]["if"],
                                     {**self.CONTRACT, "matrix.lane": "full"}))

    def test_the_contract_lane_still_configures_and_runs_both_cheap_tiers(self) -> None:
        for name in ("Configure", "Test fast deterministic tier (pull request head)",
                     "Test merge-queue ejection guards (pull request head)"):
            with self.subTest(step=name):
                self.assertTrue(_evaluate_if(self.steps[name].get("if", True), self.CONTRACT))
        # The guard tier is macOS-only, so Linux keeps its current shape.
        self.assertFalse(_evaluate_if(
            self.steps["Test merge-queue ejection guards (pull request head)"]["if"],
            {**self.CONTRACT, "runner.os": "Linux", "matrix.key": "linux"}))

    def test_the_contract_lane_runs_the_script_tests_the_diff_reaches(self) -> None:
        step = self.steps["Test the scripts this pull request reaches (contract lane)"]
        ready = {**self.CONTRACT, "steps.configure.outcome": "success", "cancelled()": False}
        self.assertTrue(_evaluate_if(step["if"], ready))
        for off in ({"matrix.lane": "full"}, {"steps.configure.outcome": "failure"},
                    {"github.event_name": "merge_group"}, {"matrix.key": "linux"}):
            with self.subTest(off=off):
                self.assertFalse(_evaluate_if(step["if"], {**ready, **off}))
        self.assertEqual(self.steps["Configure"]["id"], "configure")
        self.assertIn("pr_head_affected_tests.py --configured-only", step["run"])
        self.assertIn("--budget-secs 180", step["run"])
        self.assertNotIn("continue-on-error", step)

    def test_the_contract_lanes_green_is_marked_deferred(self) -> None:
        body = self.steps["Test fast deterministic tier (pull request head)"]["run"]
        self.assertIn('label_exclude="${label_exclude}|^needs-build$"', body)
        self.assertIn('\\"tier\\":\\"deferred\\"', body)
        self.assertIn('"tier":"fast"', body, "control: the full lane keeps its own tier")
        self.assertEqual(
            self.steps["Test fast deterministic tier (pull request head)"]["env"]["PULP_MACOS_LANE"],
            "${{ matrix.lane }}")

    def test_the_bootstrap_alias_never_claims_a_deferral(self) -> None:
        # The native leg owns `macos` on every native PR head; a second
        # `macos` from the bootstrap would collide with it.
        self.assertNotIn("deferred", json.dumps(self.jobs["macos"]))

    def test_the_label_reset_runs_from_main_and_checks_out_nothing(self) -> None:
        reset = yaml.safe_load((Path(__file__).parents[2]
                                / ".github/workflows/macos-ci-label-reset.yml").read_text(encoding="utf-8"))
        triggers = reset.get("on", reset.get(True, {}))
        self.assertEqual(list(triggers), ["pull_request_target"])
        self.assertEqual(triggers["pull_request_target"]["types"], ["synchronize"])
        self.assertEqual(reset["permissions"], {"pull-requests": "write"})
        text = json.dumps(reset)
        self.assertNotIn("actions/checkout", text)
        self.assertIn("labels/macos-ci", text)
        # Default off, like the lane itself.
        self.assertEqual(reset["jobs"]["reset"]["if"], "vars.PULP_MACOS_PR_GATING == 'true'")

    def test_a_push_disarms_an_armed_pull_request(self) -> None:
        # Otherwise the new head's contract-lane green would auto-merge it.
        reset = yaml.safe_load((Path(__file__).parents[2]
                                / ".github/workflows/macos-ci-label-reset.yml").read_text(encoding="utf-8"))
        steps = {step["name"]: step for step in reset["jobs"]["reset"]["steps"]}
        disarm = steps["Disable auto-merge"]
        self.assertEqual(disarm["if"], "github.event.pull_request.auto_merge != null")
        self.assertIn("disablePullRequestAutoMerge", disarm["run"])
        self.assertEqual(disarm["env"]["PR_NODE_ID"], "${{ github.event.pull_request.node_id }}")
        self.assertIn("!cancelled()", steps["Remove the label"]["if"])



# Answers the disarm step's `gh` calls from a JSON fixture and logs each call,
# so the step's own bash runs unchanged. Responses are what `--jq` would print.
FAKE_GH = """#!/usr/bin/env python3
import json, os, sys
args = sys.argv[1:]
fixture = json.load(open(os.environ["FAKE_GH_FIXTURE"], encoding="utf-8"))
with open(os.environ["FAKE_GH_LOG"], "a", encoding="utf-8") as log:
    log.write(json.dumps(args) + "\\n")
text = " ".join(args)
for key, answer in fixture.items():
    if key in text:
        if answer == "!FAIL":
            sys.stderr.write("HTTP 502: Bad Gateway\\n")
            sys.exit(1)
        sys.stdout.write(answer)
        break
"""


class CleanMergeLaneTest(unittest.TestCase):
    """A clean merge of main into a full-lane-green head takes the contract
    lane's steps (decisions contract row 31, tools/ci/clean_merge_lane.py).

    The decision runs on the head, after hydration and before anything it
    gates; every build-fed step reads it beside the contract lane through one
    expression, and a skipped or failed decision leaves the full lane.
    """

    NAME = "Decide the clean-merge lane (pull request head)"
    CONDITION = "matrix.lane != 'contract' && steps.clean_merge.outputs.lane != 'clean-merge'"
    FULL = {"github.event_name": "pull_request", "github.event.action": "synchronize",
            "runner.os": "macOS", "matrix.key": "macos", "matrix.lane": "full",
            "runner.environment": "self-hosted",
            "needs.classify.outputs.agent_capability_installed_sdk_required": "true",
            "vars.PULP_INTEL_CANARY": "1", "success()": True, "failure()": False}
    CLEAN = {**FULL, "steps.clean_merge.outputs.lane": "clean-merge"}
    # Reads only the checkout and what Configure wrote, so a clean merge runs it
    # like the contract lane's other cheap checks; the fast tier then leaves its
    # members out.
    PREBUILD_DRIFT = "Test configure-only drift checks before the build (pull request head)"
    # Reads the open quarantine issues only; it needs no build, so it does not
    # read the clean-merge lane.
    FLAKE_QUARANTINE = "Resolve flake quarantine"

    @classmethod
    def setUpClass(cls) -> None:
        cls.steps = _build_steps()
        cls.order = [step.get("name") for step in _workflow()["jobs"]["build"]["steps"]]

    def test_the_decision_runs_after_hydration_and_before_every_reader(self) -> None:
        at = self.order.index(self.NAME)
        self.assertEqual(self.order[at - 1], "Hydrate bounded GPU provenance commits")
        self.assertEqual(self.steps[self.NAME]["id"], "clean_merge")
        readers = [i for i, step in enumerate(_workflow()["jobs"]["build"]["steps"])
                   if "steps.clean_merge." in json.dumps(step)]
        self.assertTrue(readers)
        self.assertGreater(min(readers), at)
        self.assertLess(at, self.order.index("Configure"))

    def test_the_decision_runs_only_on_a_full_lane_synchronize_head(self) -> None:
        condition = self.steps[self.NAME]["if"]
        self.assertTrue(_evaluate_if(condition, self.FULL))
        for off in ({"github.event.action": "opened"}, {"github.event_name": "merge_group"},
                    {"github.event_name": "workflow_dispatch"}, {"matrix.lane": "contract"},
                    {"runner.os": "Linux", "matrix.key": "linux"}):
            with self.subTest(off=off):
                self.assertFalse(_evaluate_if(condition, {**self.FULL, **off}))

    def test_the_decision_never_fails_the_job_and_defaults_to_shadow(self) -> None:
        step = self.steps[self.NAME]
        self.assertIs(step["continue-on-error"], True)
        self.assertEqual(step["env"]["CLEAN_MERGE_MODE"],
                         "${{ vars.PULP_CLEAN_MERGE_LANE_MODE || 'shadow' }}")
        self.assertEqual(step["env"]["PR_BEFORE_SHA"], "${{ github.event.before }}")
        self.assertEqual(step["env"]["PR_HEAD_SHA"], "${{ github.event.pull_request.head.sha }}")
        self.assertIn("tools/ci/clean_merge_lane.py decide", step["run"])
        self.assertIn('--github-output "$GITHUB_OUTPUT"', step["run"])
        # The token reaches the module through the environment, never argv.
        self.assertEqual(step["env"]["GITHUB_TOKEN"], "${{ github.token }}")
        self.assertNotIn("--token", step["run"])

    def test_every_contract_lane_site_also_reads_the_clean_merge_lane(self) -> None:
        sites = {}
        for name, step in self.steps.items():
            condition = str(step.get("if", ""))
            if "matrix.lane" in condition and name != self.NAME:
                sites[name] = condition
        gated = {name for name, cond in sites.items() if "matrix.lane != 'contract'" in cond}
        self.assertEqual(set(MacosApprovalGateTest.BUILD_FED)
                         | {"Intel canary — lint + x86_64 GPU-off compile", self.PREBUILD_DRIFT,
                            self.FLAKE_QUARANTINE},
                         gated)
        for name in gated - {self.PREBUILD_DRIFT, self.FLAKE_QUARANTINE}:
            with self.subTest(step=name):
                self.assertIn(self.CONDITION, sites[name])
        self.assertNotIn("clean_merge", sites[self.PREBUILD_DRIFT])
        self.assertNotIn("clean_merge", sites[self.FLAKE_QUARANTINE])
        # The contract lane's own steps are the only other readers.
        self.assertEqual(set(sites) - gated, {
            "Refuse a head armed before approval (contract lane)",
            "Test the scripts this pull request reaches (contract lane)"})

    def test_the_clean_merge_lane_skips_the_build_and_what_it_feeds(self) -> None:
        for name in (*MacosApprovalGateTest.BUILD_FED, "Intel canary — lint + x86_64 GPU-off compile"):
            with self.subTest(step=name):
                self.assertFalse(_evaluate_if(self.steps[name]["if"], self.CLEAN))
        # Control: shadow mode, a `full` decision, or a skipped decision builds.
        for lane in ("full", ""):
            with self.subTest(lane=lane):
                self.assertTrue(_evaluate_if(self.steps["Build"]["if"],
                                             {**self.FULL, "steps.clean_merge.outputs.lane": lane}))

    def test_the_clean_merge_lane_still_configures_and_runs_both_cheap_tiers(self) -> None:
        for name in ("Configure", self.PREBUILD_DRIFT, "Test fast deterministic tier (pull request head)",
                     "Test merge-queue ejection guards (pull request head)"):
            with self.subTest(step=name):
                self.assertTrue(_evaluate_if(self.steps[name].get("if", True), self.CLEAN))
        self.assertFalse(_evaluate_if(
            self.steps["Refuse a head armed before approval (contract lane)"]["if"],
            {**self.CLEAN, "vars.PULP_MACOS_PR_GATING": "true"}))

    def test_the_clean_merge_lanes_green_says_so(self) -> None:
        step = self.steps["Test fast deterministic tier (pull request head)"]
        self.assertEqual(step["env"]["PULP_CLEAN_MERGE_LANE"], "${{ steps.clean_merge.outputs.lane }}")
        self.assertEqual(step["env"]["PULP_CLEAN_MERGE_FROM"],
                         "${{ steps.clean_merge.outputs.carried_from }}")
        body = step["run"]
        self.assertIn('[ "$PULP_MACOS_LANE" = contract ] || [ "$PULP_CLEAN_MERGE_LANE" = clean-merge ]',
                      body)
        self.assertIn('\\"tier\\":\\"clean-merge\\"', body)
        self.assertIn('\\"carried_from\\":\\"$PULP_CLEAN_MERGE_FROM\\"', body)
        # One tier notice per lane: deferred, clean-merge, or fast.
        self.assertEqual(body.count("title=shipyard-test-tier::"), 3)

    def test_merge_queue_wording_names_every_way_a_merge_group_passes(self) -> None:
        body = self.steps["Test fast deterministic tier (pull request head)"]["run"]
        summary = body[body.index("contract lane, the merge queue builds and tests"):]
        summary = summary[:summary.index("GITHUB_STEP_SUMMARY")]
        for path in ("a full build and test", "a skip-safe result", "exact-tree receipt"):
            self.assertIn(path, summary)
        root = Path(__file__).resolve().parents[2]
        for doc in ("docs/guides/local-ci.md", ".agents/skills/ci/SKILL.md"):
            text = " ".join((root / doc).read_text(encoding="utf-8").split())
            with self.subTest(doc=doc):
                # Stale since `merge-queue` exists: unset is not "every pull request full".
                self.assertNotIn("Unless it is exactly `true`, every pull request takes the full lane", text)
                self.assertNotIn("exactly `true`, every pull request runs the full macOS lane", text)
                self.assertNotIn("Every pull request then takes the full lane", text)

    def test_the_contract_lanes_notice_is_valid_json_in_both_modes(self) -> None:
        body = self.steps["Test fast deterministic tier (pull request head)"]["run"]
        script = body[body.index('if [ "$PULP_MACOS_LANE" = contract ]; then'):]
        script = script[:script.index('elif [ "$PULP_CLEAN_MERGE_LANE" = clean-merge ]')] + "fi\n"
        base = {"schema": "shipyard-test-tier/v1", "tier": "deferred",
                "selector": "pr-fast+pr-guard", "full_suite_runs_in": "merge_group"}
        for mode, expected in (("merge-queue", base), ("true", {**base, "label": "macos-ci"})):
            with self.subTest(mode=mode):
                out = subprocess.run(
                    ["bash", "-c", "set -euo pipefail\n" + script], capture_output=True,
                    text=True, encoding="utf-8", check=True,
                    env={**os.environ, "PULP_MACOS_LANE": "contract",
                         "PULP_MACOS_PR_GATING": mode, "GITHUB_STEP_SUMMARY": "/dev/null"})
                self.assertEqual(json.loads(out.stdout.strip().split("::", 2)[2]), expected)

    def test_the_tier_notice_is_valid_json(self) -> None:
        body = self.steps["Test fast deterministic tier (pull request head)"]["run"]
        script = body[body.index('elif [ "$PULP_CLEAN_MERGE_LANE" = clean-merge ]'):]
        script = script[:script.index("else\n")]
        script = script.replace('elif [ "$PULP_CLEAN_MERGE_LANE" = clean-merge ]; then', "", 1)
        out = subprocess.run(
            ["bash", "-c", script], capture_output=True, text=True, encoding="utf-8", check=True,
            env={**os.environ, "PULP_CLEAN_MERGE_FROM": "b" * 40, "GITHUB_STEP_SUMMARY": "/dev/null"})
        notice = out.stdout.strip().split("::", 2)[2]
        self.assertEqual(json.loads(notice), {
            "schema": "shipyard-test-tier/v1", "tier": "clean-merge", "selector": "pr-fast+pr-guard",
            "carried_from": "b" * 40, "full_suite_runs_in": "merge_group"})


class MacosDeferredDisarmTest(unittest.TestCase):
    """A pull request armed before its checks ran is disarmed on a deferred green.

    The arm-side guard refuses to arm a `deferred` head, but a pull request
    armed on open has nothing for it to read yet, and native auto-merge would
    enqueue it on the contract lane's green.
    """

    PATH = Path(__file__).parents[2] / ".github/workflows/macos-ci-deferred-disarm.yml"
    HEAD = "a" * 40

    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = yaml.safe_load(cls.PATH.read_text(encoding="utf-8"))
        cls.job = cls.workflow["jobs"]["disarm"]
        cls.step = cls.job["steps"][0]

    def test_it_runs_from_main_on_completed_build_runs_and_checks_out_nothing(self) -> None:
        triggers = self.workflow.get("on", self.workflow.get(True, {}))
        self.assertEqual(triggers, {"workflow_run": {"workflows": ["Build and Test"],
                                                     "types": ["completed"]}})
        self.assertEqual(self.workflow["permissions"],
                         {"actions": "read", "checks": "read", "pull-requests": "write"})
        self.assertNotIn("actions/checkout", json.dumps(self.workflow))

    def test_it_is_default_off_pull_request_only_and_same_repository_only(self) -> None:
        condition = self.job["if"]
        on = {"vars.PULP_MACOS_PR_GATING": "true", "github.event.workflow_run.event": "pull_request",
              "github.event.workflow_run.head_repository.full_name": "Generous-Corp/pulp",
              "github.repository": "Generous-Corp/pulp"}
        self.assertTrue(_evaluate_if(condition, on))
        for off in ({"vars.PULP_MACOS_PR_GATING": ""},
                    {"github.event.workflow_run.event": "merge_group"},
                    {"github.event.workflow_run.head_repository.full_name": "someone/pulp"}):
            with self.subTest(off=off):
                self.assertFalse(_evaluate_if(condition, {**on, **off}))

    def test_a_run_from_another_repository_touches_nothing(self) -> None:
        # Even at a commit a queued, armed same-repository pull request shares.
        fixture = self._fixture("deferred", armed="true", queued="true")
        for run_prs in ("7", ""):
            with self.subTest(run_prs=run_prs):
                calls = self._run(fixture, run_prs=run_prs, head_repo="someone/pulp")
                self.assertEqual(calls, [], "no API call at all, let alone a mutation")
        # Control: the same fixture from this repository is dequeued and disarmed.
        calls = self._run(fixture)
        self.assertTrue(any("dequeuePullRequest" in " ".join(call) for call in calls))
        self.assertTrue(self._disarmed(calls))

    def test_only_same_repository_pull_requests_are_acted_on(self) -> None:
        # The commit fallback keeps only this repository's heads, and the
        # per-pull-request read checks the head repository again.
        self.assertIn('.head.repo.full_name == \\"$repo\\"', self.step["run"])
        calls = self._run(self._fixture("deferred", armed="true", queued="true",
                                        pr_repo="someone/pulp"), run_prs="")
        self.assertFalse(any("mutation(" in " ".join(call) for call in calls))

    def _run(self, fixture: dict[str, str], run_prs: str = "7",
             head_repo: str = "Generous-Corp/pulp") -> list[list[str]]:
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp) / "bin"
            bin_dir.mkdir()
            gh = bin_dir / "gh"
            gh.write_text(FAKE_GH, encoding="utf-8")
            gh.chmod(0o755)
            (Path(tmp) / "fixture.json").write_text(json.dumps(fixture), encoding="utf-8")
            log = Path(tmp) / "log"
            log.write_text("", encoding="utf-8")
            env = {**os.environ, "PATH": f"{bin_dir}{os.pathsep}{os.environ['PATH']}",
                   "FAKE_GH_FIXTURE": str(Path(tmp) / "fixture.json"), "FAKE_GH_LOG": str(log),
                   "GITHUB_REPOSITORY": "Generous-Corp/pulp", "RUN_ID": "99",
                   "HEAD_SHA": self.HEAD, "RUN_PRS": run_prs, "HEAD_REPO": head_repo,
                   "GH_TOKEN": "x"}
            proc = subprocess.run(["bash", "-c", self.step["run"]], env=env, capture_output=True,
                                  text=True, encoding="utf-8", check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            return [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()]

    def _fixture(self, tier: str, armed: str = "true", head: str = HEAD,
                 queued: str = "false", pr_repo: str = "Generous-Corp/pulp") -> dict[str, str]:
        return {
            "actions/runs/99/jobs": "123\n",
            "check-runs/123/annotations": '{"schema":"shipyard-test-tier/v1","tier":"%s"}\n' % tier,
            "commits/": "7\n",
            "mutation(": "",
            "query(": f"PR_NODE {head} {pr_repo} {armed} {queued}\n",
        }

    @staticmethod
    def _disarmed(calls: list[list[str]]) -> bool:
        return any("disablePullRequestAutoMerge" in " ".join(call) for call in calls)

    def test_an_armed_pull_request_on_a_deferred_green_is_disarmed(self) -> None:
        calls = self._run(self._fixture("deferred"))
        self.assertTrue(self._disarmed(calls))
        self.assertIn("id=PR_NODE", " ".join(" ".join(call) for call in calls))

    def test_a_deferred_head_already_in_the_queue_is_dequeued(self) -> None:
        # A queued pull request's arm reads as unarmed; the entry is what counts.
        calls = self._run(self._fixture("deferred", armed="false", queued="true"))
        dequeues = [call for call in calls if "dequeuePullRequest" in " ".join(call)]
        self.assertEqual(len(dequeues), 1)
        self.assertIn("id=PR_NODE", " ".join(dequeues[0]))
        self.assertFalse(self._disarmed(calls), "control: an unarmed entry has nothing to disarm")
        # Not deferred: a queued full-lane head is left in the queue.
        self.assertFalse(any("dequeuePullRequest" in " ".join(call) for call in
                             self._run(self._fixture("fast", armed="false", queued="true"))))

    def test_an_app_opened_pull_request_is_found_through_its_commit(self) -> None:
        calls = self._run(self._fixture("deferred"), run_prs="")
        self.assertTrue(any("commits/" + self.HEAD + "/pulls" in " ".join(call) for call in calls))
        self.assertTrue(self._disarmed(calls))

    def test_nothing_is_disarmed_unless_deferred_armed_and_still_at_that_head(self) -> None:
        for label, fixture in (("full lane", self._fixture("fast")),
                               ("skip-safe", self._fixture("not-required")),
                               ("not armed", self._fixture("deferred", armed="false")),
                               ("moved on", self._fixture("deferred", head="b" * 40))):
            with self.subTest(case=label):
                self.assertFalse(self._disarmed(self._run(fixture)))


class ContractLaneArmedHeadTest(unittest.TestCase):
    """The contract lane fails a head that was armed before approval.

    Its green satisfies the required `macos` check without a build, so an
    arm-on-open pull request would be enqueued on it.
    """

    NAME = "Refuse a head armed before approval (contract lane)"
    HEAD = "c" * 40

    @classmethod
    def setUpClass(cls) -> None:
        cls.step = _build_steps()[cls.NAME]

    def test_it_is_the_jobs_last_step(self) -> None:
        # Anything after it, always() steps included, widens the window between
        # this check and the job's conclusion.
        steps = _workflow()["jobs"]["build"]["steps"]
        self.assertEqual(steps[-1]["name"], self.NAME)

    def test_it_runs_only_on_the_gated_contract_lane(self) -> None:
        on = {"vars.PULP_MACOS_PR_GATING": "true", "github.event_name": "pull_request",
              "matrix.lane": "contract"}
        self.assertTrue(_evaluate_if(self.step["if"], on))
        for off in ({"vars.PULP_MACOS_PR_GATING": ""}, {"matrix.lane": "full"},
                    {"github.event_name": "merge_group"}):
            with self.subTest(off=off):
                self.assertFalse(_evaluate_if(self.step["if"], {**on, **off}))

    def test_it_reads_arm_state_with_graphql_and_a_read_only_token(self) -> None:
        # REST `auto_merge` reads null for a pull request the queue holds.
        self.assertIn("autoMergeRequest", self.step["run"])
        self.assertIn("mergeQueueEntry", self.step["run"])
        self.assertNotIn("permissions", _workflow()["jobs"]["build"])
        self.assertEqual(_workflow()["permissions"]["pull-requests"], "read")

    def _run(self, answer: str | None) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp) / "bin"
            bin_dir.mkdir()
            gh = bin_dir / "gh"
            if answer is None:
                gh.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
            else:
                gh.write_text(FAKE_GH, encoding="utf-8")
            gh.chmod(0o755)
            fixture = Path(tmp) / "fixture.json"
            fixture.write_text(json.dumps({"query(": answer or ""}), encoding="utf-8")
            log = Path(tmp) / "log"
            log.write_text("", encoding="utf-8")
            env = {**os.environ, "PATH": f"{bin_dir}{os.pathsep}{os.environ['PATH']}",
                   "FAKE_GH_FIXTURE": str(fixture), "FAKE_GH_LOG": str(log),
                   "GITHUB_REPOSITORY": "Generous-Corp/pulp", "PR_NUMBER": "7",
                   "PR_HEAD_SHA": self.HEAD, "GH_TOKEN": "x"}
            # The retry back-off sleeps; a test does not need to wait for it.
            run = self.step["run"].replace("sleep $((attempt * 5))", ":")
            return subprocess.run(["bash", "-c", run], env=env, capture_output=True,
                                  text=True, encoding="utf-8", check=False)

    def test_an_armed_head_fails(self) -> None:
        proc = self._run(f"{self.HEAD} true false\n")
        self.assertEqual(proc.returncode, 1, proc.stdout)
        self.assertIn("armed before approval and a full macOS run: remove auto-merge, "
                      "get a trusted APPROVE; the fleet App applies macos-ci for the full lane",
                      proc.stdout)

    def test_a_head_already_in_the_queue_fails(self) -> None:
        # A queued pull request's arm reads as unarmed, so the queue entry is
        # checked on its own.
        proc = self._run(f"{self.HEAD} false true\n")
        self.assertEqual(proc.returncode, 1, proc.stdout)
        self.assertIn("armed before approval", proc.stdout)

    def test_an_unarmed_head_passes(self) -> None:
        proc = self._run(f"{self.HEAD} false false\n")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_an_armed_pull_request_that_moved_on_is_its_new_heads_business(self) -> None:
        proc = self._run(f"{'d' * 40} true false\n")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_an_unreadable_arm_state_fails_closed(self) -> None:
        proc = self._run(None)
        self.assertEqual(proc.returncode, 1, proc.stdout)
        self.assertIn("arm state unreadable", proc.stdout)


class MacosArmRefusalTest(unittest.TestCase):
    """An arm made before a full-lane macos success is refused at once.

    Arm-on-open, or an arm while the full lane still runs, would otherwise let
    native auto-merge enqueue the head on a contract-lane green.
    """

    PATH = Path(__file__).parents[2] / ".github/workflows/macos-ci-arm-refusal.yml"
    HEAD = "e" * 40

    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = yaml.safe_load(cls.PATH.read_text(encoding="utf-8"))
        cls.job = cls.workflow["jobs"]["refuse"]
        cls.step = cls.job["steps"][0]

    def test_it_fires_on_auto_merge_enabled_from_main_without_a_checkout(self) -> None:
        triggers = self.workflow.get("on", self.workflow.get(True, {}))
        self.assertEqual(list(triggers), ["pull_request_target"])
        self.assertEqual(triggers["pull_request_target"]["types"], ["auto_merge_enabled"])
        self.assertEqual(self.workflow["permissions"],
                         {"actions": "read", "checks": "read", "pull-requests": "write"})
        self.assertNotIn("actions/checkout", json.dumps(self.workflow))
        self.assertEqual(self.job["if"], "vars.PULP_MACOS_PR_GATING == 'true'")

    URL = "https://github.com/Generous-Corp/pulp/actions/runs/{run}/job/{check}"

    def _run(self, latest: str, tier: str = "",
             run_repos: dict[str, str] | None = None, annotations: str | None = None,
             listing: str | None = None, live_head: str | None = None) -> list[list[str]]:
        # `latest` is the check runs newest first, `<id> <status> <conclusion>
        # [<run id> | <details url>]` per line; a bare line belongs to run
        # 1<id>. `listing`, `annotations` or a run_repos value of "!FAIL" makes
        # that read fail.
        lines, runs = [], {}
        for line in latest.splitlines():
            check, status, conclusion, *rest = line.split()
            where = rest[0] if rest else "1" + check
            url = where if "/" in where else self.URL.format(run=where, check=check)
            if "/" not in where:
                runs[where] = "Generous-Corp/pulp"
            lines.append(f"{check} {status} {conclusion} {url}")
        runs.update(run_repos or {})
        if annotations is None:
            annotations = ('{"schema":"shipyard-test-tier/v1","tier":"%s"}\n' % tier) if tier else ""
        fixture = {
            "/annotations": annotations,
            "mutation(": "",
            # The pull request's live head.
            "query(": live_head if live_head == "!FAIL" else f"{live_head or self.HEAD}\n",
            "/comments": "",
            **{f"actions/runs/{run} ": (answer if answer == "!FAIL" else f"{answer}\n")
               for run, answer in runs.items()},
            "commits/": listing if listing is not None else "".join(line + "\n" for line in lines),
        }
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp) / "bin"
            bin_dir.mkdir()
            gh = bin_dir / "gh"
            gh.write_text(FAKE_GH, encoding="utf-8")
            gh.chmod(0o755)
            (Path(tmp) / "fixture.json").write_text(json.dumps(fixture), encoding="utf-8")
            log = Path(tmp) / "log"
            log.write_text("", encoding="utf-8")
            env = {**os.environ, "PATH": f"{bin_dir}{os.pathsep}{os.environ['PATH']}",
                   "FAKE_GH_FIXTURE": str(Path(tmp) / "fixture.json"), "FAKE_GH_LOG": str(log),
                   "GITHUB_REPOSITORY": "Generous-Corp/pulp", "PR_NUMBER": "7",
                   "PR_NODE_ID": "PR_NODE", "EVENT_HEAD_SHA": self.HEAD, "GH_TOKEN": "x",
                   "GITHUB_SERVER_URL": "https://github.com"}
            proc = subprocess.run(["bash", "-c", self.step["run"]], env=env, capture_output=True,
                                  text=True, encoding="utf-8", check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            return [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()]

    @staticmethod
    def _refused(calls: list[list[str]]) -> bool:
        text = [" ".join(call) for call in calls]
        disarmed = any("disablePullRequestAutoMerge" in call and "id=PR_NODE" in call for call in text)
        commented = any("issues/7/comments" in call for call in text)
        assert disarmed == commented, text  # a refusal always says why
        return disarmed

    @staticmethod
    def _comment(calls: list[list[str]]) -> str:
        return next(" ".join(call) for call in calls if "issues/7/comments" in " ".join(call))

    def test_an_arm_with_no_macos_check_yet_is_refused(self) -> None:
        self.assertTrue(self._refused(self._run("")))

    def test_an_arm_while_macos_still_runs_is_refused(self) -> None:
        self.assertTrue(self._refused(self._run("5 in_progress null\n")))

    def test_an_arm_on_a_failed_macos_is_refused(self) -> None:
        self.assertTrue(self._refused(self._run("5 completed failure\n")))

    def test_an_arm_on_a_deferred_green_is_refused(self) -> None:
        self.assertTrue(self._refused(self._run("5 completed success\n", tier="deferred")))

    def test_a_dispatch_runs_full_suite_success_stays_armed(self) -> None:
        # A workflow_dispatch run skips pr-fast and emits only tier `full`.
        self.assertFalse(self._refused(self._run("5 completed success\n", tier="full")))

    def test_a_newer_run_for_a_head_in_another_repository_is_ignored(self) -> None:
        # Ignored, not trusted: the older same-repository run decides.
        newest_fork = "9 completed success 900\n5 completed success 500\n"
        fork = {"900": "someone/pulp", "500": "Generous-Corp/pulp"}
        calls = self._run(newest_fork, tier="full", run_repos=fork)
        self.assertFalse(self._refused(calls))
        self.assertTrue(any("check-runs/5/annotations" in " ".join(c) for c in calls))
        self.assertFalse(any("check-runs/9/annotations" in " ".join(c) for c in calls))
        # And with only the other repository's run, nothing counts: refused.
        self.assertTrue(self._refused(self._run("9 completed success 900\n", tier="full",
                                                run_repos={"900": "someone/pulp"})))

    def test_a_newest_check_run_from_elsewhere_is_refused_not_passed_over(self) -> None:
        # An older same-repository success must not decide for it.
        calls = self._run("9 completed success https://example.com/x/actions/runs/900/job/9\n"
                          "5 completed success\n", tier="full")
        self.assertTrue(self._refused(calls))
        self.assertIn("could not verify", self._comment(calls))
        self.assertFalse(any("check-runs/5/annotations" in " ".join(c) for c in calls))

    def test_a_check_run_with_no_readable_run_id_is_refused(self) -> None:
        bad = "https://github.com/Generous-Corp/pulp/actions/runs/abc/job/9"
        calls = self._run(f"9 completed success {bad}\n5 completed success\n", tier="full")
        self.assertTrue(self._refused(calls))
        self.assertIn("could not verify", self._comment(calls))

    def test_a_failed_run_lookup_is_refused(self) -> None:
        for answer in ("!FAIL", ""):
            with self.subTest(answer=answer):
                calls = self._run("9 completed success 900\n5 completed success\n", tier="full",
                                  run_repos={"900": answer})
                self.assertTrue(self._refused(calls))
                self.assertIn("could not verify", self._comment(calls))

    def test_a_failed_check_run_listing_is_refused(self) -> None:
        calls = self._run("", listing="!FAIL")
        self.assertTrue(self._refused(calls))
        self.assertIn("could not verify", self._comment(calls))

    def test_unreadable_annotations_are_refused(self) -> None:
        calls = self._run("5 completed success\n", annotations="!FAIL")
        self.assertTrue(self._refused(calls))
        self.assertIn("could not verify", self._comment(calls))

    def test_every_page_of_check_runs_is_read_and_the_newest_decides(self) -> None:
        # Pages arrive in API order, not newest first; the newest (9, still
        # running) must decide, not the older full-lane success on page one.
        calls = self._run("5 completed success\n9 in_progress null\n", tier="full")
        self.assertTrue(self._refused(calls))
        listing = next(" ".join(c) for c in calls if "/check-runs?" in " ".join(c))
        self.assertIn("--paginate", listing)

    def test_the_pull_requests_current_head_is_judged_not_the_events(self) -> None:
        moved = "b" * 40
        calls = self._run("5 completed success\n", tier="full", live_head=moved)
        self.assertFalse(self._refused(calls))
        listings = [" ".join(c) for c in calls if "/check-runs?" in " ".join(c)]
        self.assertEqual(len(listings), 1)
        self.assertIn(f"commits/{moved}/", listings[0])
        self.assertNotIn(self.HEAD, listings[0])

    def test_an_unreadable_current_head_is_refused(self) -> None:
        for live_head in ("!FAIL", "not-a-sha"):
            with self.subTest(live_head=live_head):
                calls = self._run("5 completed success\n", tier="full", live_head=live_head)
                self.assertTrue(self._refused(calls))
                self.assertIn("could not verify", self._comment(calls))
                self.assertFalse(any("/check-runs?" in " ".join(c) for c in calls))

    def test_a_success_without_an_allowed_tier_is_refused(self) -> None:
        # Only an explicit `full`, `fast` or `not-required` tier passes.
        self.assertTrue(self._refused(self._run("5 completed success\n")))
        self.assertTrue(self._refused(self._run("5 completed success\n", tier="receipt-reused")))

    def test_it_reads_only_this_repositorys_actions_check_runs(self) -> None:
        run = self.step["run"]
        self.assertIn('select(.app.slug == "github-actions")', run)
        self.assertIn('runs_prefix="$GITHUB_SERVER_URL/$repo/actions/runs/"', run)
        # No errexit: a failed read must still reach the disable.
        self.assertIn("set -uo pipefail", run)
        self.assertNotIn("set -e", run)

    def test_its_comment_says_what_it_checked(self) -> None:
        # It checks the macos run, not approval, and says only that.
        run = self.step["run"]
        self.assertIn("Auto-merge disabled: this head has no completed full macOS run yet", run)
        self.assertNotIn("APPROVE", run)

    def test_an_arm_on_a_full_lane_success_is_left_alone(self) -> None:
        self.assertFalse(self._refused(self._run("5 completed success\n", tier="fast")))
        # A skip-safe head's green ran no macOS by design and is not deferred.
        self.assertFalse(self._refused(self._run("5 completed success\n", tier="not-required")))

class CheapFirstGateTest(unittest.TestCase):
    """The native matrix starts only after the cheap required checks pass.

    `cheap-first` (tools/ci/cheap_first_gate.py) publishes `verdict`. Only an
    explicit `block` withholds the matrix; an empty verdict (the job skipped,
    crashed or timed out) starts it, so the gate can never hold `macos`. A
    withheld native leg reports as a red `macos` from `macos-cheap-first-blocked`;
    the skip-safe aliases never wait for the gate.
    """

    def setUp(self) -> None:
        self.jobs = _workflow()["jobs"]

    def _ctx(self, event: str, **extra: str) -> dict[str, object]:
        return {
            "github.event_name": event,
            # A plain dispatch keeps the macOS leg (run_macos defaults to true).
            "inputs.run_macos": True,
            "inputs.pr_number": "",
            "needs.resolve-provider.result": "success",
            "needs.classify.result": "success",
            "needs.classify.outputs.native_build_required": "true",
            "needs.protected-receipt-reuse.result": "success",
            "needs.protected-receipt-reuse.outputs.build_required": "true",
            "needs.protected-receipt-reuse.outputs.macos_reused": "false",
            **extra,
        }

    def test_the_gate_runs_beside_the_preamble_and_reads_required_checks(self) -> None:
        job = self.jobs["cheap-first"]
        self.assertNotIn("needs", job, "a need would serialize the wait behind the preamble")
        self.assertEqual(job["if"], self.jobs["classify"]["if"])
        self.assertIn("PULP_PREAMBLE_RUNS_ON_JSON", job["runs-on"])
        run = job["steps"][-1]["run"]
        self.assertIn("cd /tmp", run)
        self.assertIn("tools/ci/cheap_first_gate.py", run)
        self.assertEqual(job["steps"][-1]["env"]["HEAD_SHA"],
                         "${{ github.event.pull_request.head.sha || github.sha }}")
        self.assertIn("vars.PULP_CHEAP_FIRST_MODE", job["steps"][-1]["env"]["CHEAP_FIRST_MODE"])

    def test_build_starts_unless_the_verdict_is_block(self) -> None:
        cond = self.jobs["build"]["if"]
        for event in ("pull_request", "merge_group", "workflow_dispatch"):
            for verdict, starts in (("", True), ("pass", True), ("unknown", True),
                                    ("block", False)):
                with self.subTest(event=event, verdict=verdict):
                    ctx = self._ctx(event, **{"needs.cheap-first.outputs.verdict": verdict,
                                              "needs.cheap-first.result": "failure"})
                    self.assertEqual(_evaluate_if(cond, ctx), starts)
        self.assertNotIn("needs.cheap-first.result", cond,
                         "build must read the verdict, not the job result, to fail open")

    def test_the_skip_safe_aliases_do_not_wait_for_the_gate(self) -> None:
        # A job starts only after every `needs` entry finishes, so an alias
        # that needed `cheap-first` would hold a docs-only head's or a
        # receipt-reused group's `macos` until the gate's polling deadline.
        for name in ("macos", "macos-merge-group"):
            with self.subTest(job=name):
                job = self.jobs[name]
                self.assertNotIn("cheap-first", job["needs"])
                for text in (job["name"], job["if"],
                             *(str(step) for step in job["steps"])):
                    self.assertNotIn("cheap-first", str(text))

    def test_a_blocked_native_head_reports_a_red_macos(self) -> None:
        job = self.jobs["macos-cheap-first-blocked"]
        self.assertEqual(job["needs"], ["resolve-provider", "classify",
                                        "protected-receipt-reuse", "cheap-first"])
        self.assertNotIn("PULP_ALIAS_RUNS_ON_JSON", job["runs-on"])
        for event in ("pull_request", "workflow_dispatch", "merge_group"):
            with self.subTest(event=event):
                ctx = self._ctx(event, **{"needs.cheap-first.outputs.verdict": "block"})
                self.assertTrue(_evaluate_if(job["if"], ctx))
                self.assertEqual(_evaluate(job["name"], ctx), "macos")
        refuse = job["steps"][0]
        self.assertIn("exit 1", refuse["run"])
        self.assertIn("CHEAP_FIRST_REASON", refuse["run"])

    def test_exactly_one_job_owns_macos(self) -> None:
        # Every combination the preamble can produce: the native leg (`build`)
        # or exactly one bootstrap owns `macos`, and a blocked native head is
        # never left with no `macos` at all.
        import itertools
        owners = ("macos", "macos-merge-group", "macos-cheap-first-blocked")
        for (event, provider, classify, native, reuse, build_req, reused,
             verdict) in itertools.product(
                ("pull_request", "workflow_dispatch", "merge_group"),
                ("success", "failure"), ("success", "failure"), ("true", "false"),
                ("success", "skipped"), ("true", "false"), ("true", "false"),
                ("", "pass", "unknown", "block")):
            # Only reachable preamble states: receipt reuse exists only in a
            # merge group, a skipped reuse job publishes nothing, and a build
            # with nothing left to run means macOS itself was reused.
            if reuse != "success" and (build_req, reused) != ("true", "false"):
                continue
            if event != "merge_group" and (reused == "true" or build_req != native):
                continue
            if build_req == "false" and native == "true" and reused != "true":
                continue
            ctx = self._ctx(event, **{
                "needs.resolve-provider.result": provider,
                "needs.classify.result": classify,
                "needs.classify.outputs.native_build_required": native,
                "needs.protected-receipt-reuse.result": reuse,
                "needs.protected-receipt-reuse.outputs.build_required": build_req,
                "needs.protected-receipt-reuse.outputs.macos_reused": reused,
                "needs.cheap-first.outputs.verdict": verdict,
            })
            with self.subTest(event=event, provider=provider, classify=classify,
                              native=native, reuse=reuse, build_required=build_req,
                              macos_reused=reused, verdict=verdict):
                running = [name for name in owners
                           if _evaluate_if(self.jobs[name]["if"], ctx)]
                named = [name for name in owners
                         if _evaluate(self.jobs[name]["name"], ctx) == "macos"]
                self.assertEqual(running, named, "a skipped job must not own `macos`")
                native = _evaluate_if(self.jobs["build"]["if"], ctx)
                if reused == "true":
                    # The receipt owns `macos`; `build` may still run Linux.
                    self.assertEqual(running, ["macos-merge-group"])
                    continue
                self.assertEqual(len(running) + int(native), 1, (running, native))
                blocked = running == ["macos-cheap-first-blocked"]
                self.assertEqual(blocked, verdict == "block" and not native
                                 and "macos" not in running
                                 and "macos-merge-group" not in running)



class TestStepExitCodeTest(unittest.TestCase):
    """A failing ctest must fail the Test step on every event that gates."""

    @staticmethod
    def _run_step(event: str, suite: str, matrix_key: str) -> subprocess.CompletedProcess:
        script = _build_steps()["Test (non-Windows)"]["run"]
        script = script.replace("${{ steps.pr_suite.outputs.suite }}", suite)
        self_root = Path(__file__).parents[2]
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp) / "bin"
            bin_dir.mkdir()
            ctest = bin_dir / "ctest"
            ctest.write_text(
                "#!/bin/bash\n"
                'case "$*" in *--show-only*) echo "{}"; exit 0;; esac\n'
                "exit 1\n",
                encoding="utf-8",
            )
            ctest.chmod(0o755)
            env = {
                "PATH": f"{bin_dir}:{os.environ['PATH']}",
                "HOME": tmp,
                "RUNNER_OS": "macOS",
                "RUNNER_TEMP": tmp,
                "GITHUB_EVENT_NAME": event,
                "GITHUB_WORKSPACE": str(self_root),
                "GITHUB_REPOSITORY": "example/repo",
                "GITHUB_SHA": "0" * 40,
                "PULP_BUILD_DIR": str(Path(tmp) / "build"),
                "MATRIX_KEY": matrix_key,
                "TRUSTED_BASE_SHA": "",
            }
            (Path(tmp) / "build" / "Testing" / "Temporary").mkdir(parents=True)
            result = subprocess.run(
                ["bash", "-c", script], cwd=self_root, env=env,
                capture_output=True, text=True, encoding="utf-8", timeout=120,
                check=False,
            )
            result.evidence = (Path(tmp) / "ctest-evidence" / "exit-code").read_text(encoding="utf-8").strip()
            return result

    def test_failing_ctest_fails_the_step_on_every_gating_event(self) -> None:
        for event, suite in (("pull_request", "full"), ("merge_group", ""), ("push", "")):
            with self.subTest(event=event):
                result = self._run_step(event, suite, "macos")
                self.assertEqual(result.evidence, "1", result.stderr)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)

    def test_an_unavailable_exoneration_base_excuses_nothing(self) -> None:
        result = self._run_step("merge_group", "", "macos")
        self.assertIn("no exoneration applied", result.stdout)
        self.assertEqual(result.returncode, 1)

    def test_fast_tier_pull_request_never_reaches_the_step(self) -> None:
        condition = _build_steps()["Test (non-Windows)"]["if"]
        base = {"runner.os": "macOS", "matrix.lane": "", "steps.clean_merge.outputs.lane": ""}
        fast = {**base, "github.event_name": "pull_request",
                "steps.pr_suite.outputs.suite": "fast"}
        full = {**fast, "steps.pr_suite.outputs.suite": "full"}
        self.assertFalse(_evaluate_if(condition, fast))
        self.assertTrue(_evaluate_if(condition, full))



REPO_ROOT = Path(__file__).parents[2]
CHROME_STEP_NAME = "Install pinned Chrome for browser-source fidelity (macOS ARM64)"
BROWSER_SUITE = REPO_ROOT / "tools/ci/run_browser_capture_suite.sh"


class BrowserCaptureHostedJobTest(unittest.TestCase):
    """The RUN_SERIAL browser-capture suites also run on a hosted Mac, advisory."""

    def setUp(self) -> None:
        self.jobs = _workflow()["jobs"]
        self.job = self.jobs.get("browser-capture")
        self.assertIsNotNone(self.job, "build.yml has no browser-capture job")

    def test_job_is_advisory_and_nothing_waits_for_it(self) -> None:
        self.assertIs(self.job.get("continue-on-error"), True)
        for name, job in self.jobs.items():
            needs = job.get("needs") or []
            needs = [needs] if isinstance(needs, str) else needs
            with self.subTest(job=name):
                self.assertNotIn("browser-capture", needs)
        required = (REPO_ROOT / ".shipyard/config.toml").read_text(encoding="utf-8")
        self.assertNotIn('"browser-capture"', required)

    def test_job_runs_on_a_hosted_mac_when_the_native_suite_runs(self) -> None:
        self.assertEqual(self.job["runs-on"], "macos-15")
        native = {
            "github.event_name": "merge_group",
            "needs.resolve-provider.result": "success",
            "needs.classify.result": "success",
            "needs.classify.outputs.native_build_required": "true",
            "needs.cheap-first.outputs.verdict": "pass",
            "needs.protected-receipt-reuse.result": "success",
            "needs.protected-receipt-reuse.outputs.build_required": "true",
            "needs.protected-receipt-reuse.outputs.macos_reused": "false",
        }
        cases = (
            ({}, True),
            # A pull request head's gate runs the pr-fast tier, without either suite.
            ({"github.event_name": "pull_request"}, False),
            ({"github.event_name": "push"}, False),
            ({"github.event_name": "workflow_dispatch"}, False),
            ({"needs.classify.outputs.native_build_required": "false"}, False),
            ({"needs.cheap-first.outputs.verdict": "block"}, False),
            # A reused macOS proof makes `macos` a seconds-long alias; this job
            # must not spend a hosted Mac on tests that receipt covered.
            ({"needs.protected-receipt-reuse.outputs.macos_reused": "true"}, False),
            ({"needs.protected-receipt-reuse.outputs.build_required": "false"}, False),
            ({"needs.protected-receipt-reuse.result": "failure"}, True),
            # Fails closed: the first step refuses these verdicts.
            ({"needs.classify.result": "failure"}, True),
            ({"needs.resolve-provider.result": "failure"}, True),
        )
        for change, expected in cases:
            with self.subTest(change=change):
                self.assertIs(_evaluate_if(self.job["if"], {**native, **change}), expected)
        build_if = " ".join(str(self.jobs["build"]["if"]).split())
        for clause in ("needs.cheap-first.outputs.verdict != 'block'",
                       "needs.protected-receipt-reuse.outputs.build_required == 'true'"):
            self.assertIn(clause, build_if)

    def test_first_step_fails_closed_without_provider_and_classify_verdicts(self) -> None:
        first = self.job["steps"][0]
        script = first["run"]
        for provider, classify, code in (("success", "failure", 1), ("success", "skipped", 1),
                                         ("failure", "success", 1), ("skipped", "success", 1),
                                         ("success", "success", 0)):
            with self.subTest(provider=provider, classify=classify):
                env = {"PROVIDER_RESULT": provider, "CLASSIFY_RESULT": classify, "PATH": os.environ["PATH"]}
                proc = subprocess.run(["bash", "-c", script], env=env, capture_output=True, text=True,
                                      encoding="utf-8", timeout=30, check=False)
                self.assertEqual(proc.returncode, code, proc.stdout)

    def test_node_matches_the_toolchain_manifest(self) -> None:
        import tomllib
        manifest = tomllib.loads((REPO_ROOT / "tools/toolchain/manifest.toml").read_text(encoding="utf-8"))
        node = [s for s in self.job["steps"] if str(s.get("uses", "")).startswith("actions/setup-node@")]
        self.assertEqual(len(node), 1)
        self.assertEqual(str(node[0]["with"]["node-version"]), manifest["toolchain"]["node"])

    def test_chrome_install_is_the_gate_step_byte_for_byte(self) -> None:
        def chrome(job: str) -> list[dict]:
            return [s for s in self.jobs[job]["steps"] if s.get("name") == CHROME_STEP_NAME]
        gate, hosted = chrome("build"), chrome("browser-capture")
        self.assertEqual((len(gate), len(hosted)), (1, 1))
        self.assertEqual(hosted[0]["run"], gate[0]["run"])
        runs = [s.get("run", "") for s in self.job["steps"]]
        self.assertIn("bash tools/ci/run_browser_capture_suite.sh", runs)

    def test_suite_runs_what_ctest_registers(self) -> None:
        cmake = (REPO_ROOT / "test/cmake/design_import_tool_cli_tests.cmake").read_text(encoding="utf-8")
        runner = BROWSER_SUITE.read_text(encoding="utf-8")
        for fragment in ("browser_process.test.mjs", "run_integration.mjs", "*.integration.test.mjs"):
            with self.subTest(fragment=fragment):
                self.assertIn(fragment, cmake)
                self.assertIn(fragment, runner)

    def _run_suite(self, node_output: str, node_exit: int = 0, browser: bool = True) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp) / "bin"
            bin_dir.mkdir()
            node = bin_dir / "node"
            node.write_text(f"#!/bin/bash\necho {node_output!r}\nexit {node_exit}\n", encoding="utf-8")
            node.chmod(0o755)
            fake_browser = Path(tmp) / "chrome"
            fake_browser.write_text("#!/bin/sh\n", encoding="utf-8")
            fake_browser.chmod(0o755)
            env = {"PATH": f"{bin_dir}:/usr/bin:/bin", "RUNNER_TEMP": tmp, "HOME": tmp}
            if browser:
                env["PULP_DESIGN_BROWSER"] = str(fake_browser)
            return subprocess.run(["bash", str(BROWSER_SUITE)], env=env, capture_output=True,
                                  text=True, encoding="utf-8", timeout=60, check=False)

    def test_suite_passes_when_every_case_ran(self) -> None:
        proc = self._run_suite("ok 1 - captured")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("browser-capture: node-integration exit=0", proc.stdout)

    def test_a_case_skipped_for_want_of_a_browser_fails_the_suite(self) -> None:
        proc = self._run_suite("ok 1 - capture # SKIP no compatible system browser is installed")
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertIn("captured nothing there", proc.stdout)

    def test_a_failing_suite_fails(self) -> None:
        proc = self._run_suite("not ok 1 - capture", node_exit=1)
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)

    def test_a_missing_browser_fails_before_running(self) -> None:
        proc = self._run_suite("ok 1 - captured", browser=False)
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertIn("PULP_DESIGN_BROWSER is not an executable", proc.stdout)
        self.assertNotIn("browser-capture: process-lifecycle", proc.stdout)


if __name__ == "__main__":
    unittest.main()
