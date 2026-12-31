#!/usr/bin/env python3
"""Contract tests for verified, explicit, observable Codecov uploads."""

from __future__ import annotations

import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import textwrap
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
ACTION = REPO_ROOT / ".github" / "actions" / "upload-codecov-report" / "action.yml"
WORKFLOWS = REPO_ROOT / ".github" / "workflows"
sys.path.insert(0, str(REPO_ROOT / "tools" / "scripts"))

from check_codecov_receipts import (  # noqa: E402
    processed_upload_counts,
    receipt_counts,
    receipt_summary,
)


class SharedUploadActionTests(unittest.TestCase):
    def setUp(self) -> None:
        self.action = ACTION.read_text(encoding="utf-8")

    def test_action_owns_the_only_direct_codecov_invocation(self) -> None:
        direct = []
        for path in (REPO_ROOT / ".github").rglob("*.yml"):
            if "uses: codecov/codecov-action@" in path.read_text(encoding="utf-8"):
                direct.append(path.relative_to(REPO_ROOT).as_posix())
        self.assertEqual(
            direct, [".github/actions/upload-codecov-report/action.yml"]
        )

    def test_action_requires_explicit_files_and_surfaces_transport_failure(self) -> None:
        self.assertIn("Validate explicit report files", self.action)
        self.assertIn("disable_search: true", self.action)
        self.assertIn("fail_ci_if_error: true", self.action)
        self.assertIn("continue-on-error: true", self.action)
        self.assertIn("required:", self.action)
        self.assertIn(
            "Codecov transport failed after local reports were verified; required upload has no receipt.",
            self.action,
        )
        self.assertIn("steps.upload.outcome == 'success'", self.action)
        self.assertIn("actions/upload-artifact@v6", self.action)


class CoverageWorkflowTests(unittest.TestCase):
    def setUp(self) -> None:
        self.coverage = (WORKFLOWS / "coverage.yml").read_text(encoding="utf-8")
        self.watchdog = (WORKFLOWS / "coverage-upload-watchdog.yml").read_text(
            encoding="utf-8"
        )

    def test_coverage_is_dispatch_schedule_and_arm_only(self) -> None:
        self.assertIn("\n  pull_request:\n    types: [auto_merge_enabled]", self.coverage)
        self.assertIn(
            "not in protected main's required-check set",
            self.coverage,
            "PR coverage must remain advisory and off the merge critical path",
        )
        self.assertIn("name: Diff coverage advisory", self.coverage)
        self.assertIn("--advisory", self.coverage)
        self.assertNotIn("--no-advisory", self.coverage)
        self.assertIn("after_n_builds: 1", self.coverage)
        self.assertNotIn("after_n_builds: 4", self.coverage)
        self.assertIn('macos=\'"macos-15"\'', self.coverage)

    def test_native_upload_requires_semantically_verified_report(self) -> None:
        self.assertIn("id: native_cobertura", self.coverage)
        self.assertIn(
            "if: always() && (steps.coverage-suite.outputs.budget_hit != 'true' || matrix.os != 'windows')",
            self.coverage,
        )
        self.assertNotIn("steps.coverage-suite.outcome", self.coverage)
        self.assertIn(
            "if: always() && steps.native_cobertura.outcome == 'success' && "
            "github.event.pull_request.head.repo.fork != true",
            self.coverage,
        )
        self.assertIn(
            "uses: ./.github/actions/upload-codecov-report", self.coverage
        )

    def test_secondary_main_uploads_cannot_publish_partial_native_coverage(self) -> None:
        # React and Android used to upload independently while a native leg had
        # failed or Codecov transport had returned no receipt. That made main's
        # tree look current while containing only a subset of the codebase.
        self.assertIn("coverage_publish_barrier:", self.coverage)
        self.assertIn(
            "needs: [resolve-runners, classify, coverage_publish_barrier]",
            self.coverage,
        )
        self.assertIn(
            "needs.coverage_publish_barrier.result == 'success'",
            self.coverage,
        )
        self.assertIn("coverage-cobertura-macos-${{ github.sha }}", self.coverage)
        self.assertIn("Native coverage publish barrier satisfied (Linux + macOS reports)", self.coverage)
        self.assertIn(
            "required: ${{ matrix.os != 'windows' }}",
            self.coverage,
        )
        self.assertGreaterEqual(self.coverage.count("required: true"), 4)

    def test_publish_barrier_fails_instead_of_skipping_on_a_failed_native_leg(self) -> None:
        # Gating the barrier on `needs.coverage.result == 'success'` skipped it
        # when a native leg failed, and a skipped barrier reads green. Run
        # 40162878355 read green with its explicitly dispatched Windows leg
        # failed before the build started.
        start = self.coverage.index("\n  coverage_publish_barrier:\n")
        end = self.coverage.index("\n  android-kotlin-coverage:\n")
        barrier = self.coverage[start:end]
        self.assertIn("    needs: [classify, coverage]\n", barrier)
        self.assertIn("    if: github.head_ref != 'release/version-bump' && (always() && ", barrier)
        self.assertIn("needs.classify.outputs.native_build_required == 'true'", barrier)
        self.assertNotIn("needs.coverage.result == 'success'", barrier)
        self.assertIn("COVERAGE_RESULT: ${{ needs.coverage.result }}", barrier)
        self.assertIn('if [ "${COVERAGE_RESULT}" != "success" ]; then', barrier)
        self.assertLess(
            barrier.index("Require every native coverage leg to succeed"),
            barrier.index("Download Linux native coverage artifact"),
        )
        # Default events omit Windows. An explicit Windows dispatch must
        # pass its job and produce its report artifact before publishing.
        self.assertIn(
            "WINDOWS_REQUIRED: ${{ (inputs.windows_runner_selector_json || '') != '' }}",
            barrier,
        )
        self.assertIn("if: env.WINDOWS_REQUIRED == 'true'", barrier)
        self.assertIn("coverage-cobertura-windows-${{ github.sha }}", barrier)
        self.assertIn("reports+=(native-coverage/windows/coverage.cobertura.xml)", barrier)
        self.assertNotIn("continue-on-error: ${{ matrix.os == 'windows' }}", self.coverage)

    def test_required_native_lanes_skip_slow_proofs_and_fail_on_budget_miss(self) -> None:
        self.assertIn("scripts/run_coverage.sh owns the bounded CTest policy", self.coverage)
        self.assertNotIn("PULP_COVERAGE_CTEST_ARGS:", self.coverage)
        self.assertIn(
            "receipt-authoritative native lanes",
            self.coverage,
        )
        self.assertNotIn(
            "marking this leg as a non-fatal skip",
            self.coverage,
        )

    def test_native_budget_terminates_the_full_process_tree(self) -> None:
        self.assertIn("os.setsid()", self.coverage)
        self.assertIn('kill -TERM -- "-${cov}"', self.coverage)
        self.assertIn('$i == "WINPID"', self.coverage)
        self.assertIn('taskkill.exe //PID "${cov_winpid}" //T //F', self.coverage)

    def test_main_watchdog_requires_reliable_uploads_and_monitors_windows(self) -> None:
        self.assertIn("tools/scripts/check_codecov_receipts.py", self.watchdog)
        self.assertIn('"linux=${linux_attempt}" "macos=${macos_attempt}"', self.watchdog)
        self.assertNotIn('"windows=${windows_attempt}"', self.watchdog)
        self.assertIn('windows_attempt=', self.watchdog)
        self.assertIn('"python-tools=${linux_attempt}" "apple-swift=${macos_attempt}"', self.watchdog)
        self.assertIn('"android-kotlin=${android_attempt}" "pulp-react=${react_attempt}"', self.watchdog)
        self.assertIn('-f filter=all', self.watchdog)
        self.assertIn('Coverage report (Linux, Clang)', self.watchdog)
        self.assertIn('Coverage report (macOS, Clang)', self.watchdog)
        self.assertIn('name: Coverage report (${{ matrix.label }}, Clang)', self.coverage)
        self.assertIn('label:"Linux"', self.coverage)
        self.assertIn('label:"macOS"', self.coverage)
        self.assertIn('select(.status=="completed")', self.watchdog)
        self.assertNotIn('select(.conclusion=="success")', self.watchdog)
        self.assertIn("github.event.inputs.max_age_hours || '34'", self.watchdog)
        self.assertIn("--paginate --slurp", self.watchdog)
        self.assertNotIn("--slurp \\\n            --jq", self.watchdog)
        self.assertIn("| jq -c '[.[].workflow_runs[]", self.watchdog)
        self.assertIn('-f created=">=${scan_cutoff}"', self.watchdog)
        self.assertIn(".oldest_created_at", self.watchdog)
        self.assertIn(
            "once freshness itself is proven",
            self.watchdog,
        )
        self.assertIn("candidate_age_seconds", self.watchdog)
        self.assertIn('[[ "${candidate_at}" > "${last_success_at}" ]]', self.watchdog)
        self.assertIn("scan_incomplete=1", self.watchdog)
        self.assertIn("leaving watchdog issue state unchanged", self.watchdog)
        self.assertIn(
            "api.codecov.io/api/v2/github/${owner}/repos/${repo_name}/commits/${head_sha}/uploads/",
            self.watchdog,
        )
        self.assertIn("--codecov-processed-run-id", self.watchdog)
        self.assertIn('"os-linux=${linux_started_at}" "os-macos=${macos_started_at}"', self.watchdog)
        self.assertIn('"apple-swift=${macos_started_at}" "android-kotlin=${android_started_at}"', self.watchdog)
        self.assertIn('codecov_page_url="$(jq -r', self.watchdog)
        self.assertIn('repos/${REPO}/compare/${last_success_sha}...${current_main_sha}', self.watchdog)
        self.assertIn("current-main lag ${coverage_lag}", self.watchdog)
        self.assertRegex(
            self.watchdog,
            r'if \[ "\$\{DRY_RUN\}" != "true" \]; then\n'
            r' +python3 tools/ci/bookkeeping_issue\.py coverage-upload-watchdog --state failed \\\n'
            r' +--error-file "\$RUNNER_TEMP/pulp-bookkeeping-error"\n +exit 1\n +fi',
        )
        self.assertIn(
            'if [ "${DRY_RUN}" != "true" ]; then\n'
            '              python3 tools/ci/bookkeeping_issue.py coverage-upload-watchdog --state ok\n'
            '            fi',
            self.watchdog,
        )

    def test_receipt_checker_rejects_prefix_wrong_sha_and_expired(self) -> None:
        sha = "abc123"
        artifacts = [
            {"name": f"codecov-upload-linux-{sha}-attempt-2", "expired": False, "created_at": "2026-08-05T10:00:00Z"},
            {"name": f"codecov-upload-macos-{sha}-attempt-2-extra", "expired": False},
            {"name": "codecov-upload-macos-oldsha", "expired": False},
            {"name": f"codecov-upload-python-tools-{sha}-attempt-1", "expired": False},
            {"name": f"codecov-upload-python-tools-{sha}-attempt-2", "expired": True},
        ]
        self.assertEqual(
            receipt_counts(artifacts, sha, {"linux": 2, "macos": 2, "python-tools": 2}),
            {"linux": 1, "macos": 0, "python-tools": 0},
        )

    def test_processed_uploads_require_exact_run_merged_flags(self) -> None:
        repo = "Generous-Corp/pulp"
        run_id = 123
        exact_url = f"https://github.com/{repo}/actions/runs/{run_id}"
        payload = {
            "count": 5,
            "results": [
                {"build_url": exact_url, "state_name": "MERGED", "flags": ["os-linux"], "created_at": "2026-08-26T10:01:00Z"},
                {"build_url": exact_url, "state": "merged", "flags": ["os-macos"], "created_at": "2026-08-26T10:02:00Z"},
                {"build_url": exact_url, "state": "merged", "flags": ["python-tools"], "created_at": "2026-08-26T10:03:00Z"},
                {"build_url": exact_url, "state": "merged", "flags": ["pulp-react"], "created_at": "2026-08-26T10:04:00Z"},
                {"build_url": exact_url, "state": "merged", "flags": [], "created_at": "2026-08-26T10:05:00Z"},
            ],
        }
        self.assertEqual(
            processed_upload_counts(
                payload,
                repo,
                run_id,
                {
                    "os-linux": "2026-08-26T10:00:00Z",
                    "os-macos": "2026-08-26T10:00:00Z",
                    "python-tools": "2026-08-26T10:00:00Z",
                },
            ),
            {
                "counts": {"os-linux": 1, "os-macos": 1, "python-tools": 1},
                "complete_page": True,
            },
        )

    def test_processed_uploads_reject_wrong_run_pending_and_truncated_page(self) -> None:
        repo = "Generous-Corp/pulp"
        run_id = 123
        exact_url = f"https://github.com/{repo}/actions/runs/{run_id}"
        payload = {
            "count": 4,
            "results": [
                {"build_url": exact_url, "state": "merged", "flags": ["os-linux"], "created_at": "2026-08-26T09:59:00Z"},
                {"build_url": exact_url, "state": "pending", "flags": ["os-macos"], "created_at": "2026-08-26T10:01:00Z"},
                {
                    "build_url": f"https://github.com/{repo}/actions/runs/999",
                    "state": "merged",
                    "flags": ["python-tools"],
                    "created_at": "2026-08-26T10:02:00Z",
                },
            ],
        }
        self.assertEqual(
            processed_upload_counts(
                payload,
                repo,
                run_id,
                {
                    "os-linux": "2026-08-26T10:00:00Z",
                    "os-macos": "2026-08-26T10:00:00Z",
                    "python-tools": "2026-08-26T10:00:00Z",
                },
            ),
            {
                "counts": {"os-linux": 0, "os-macos": 0, "python-tools": 0},
                "complete_page": False,
            },
        )

    def test_receipt_checker_accepts_one_exact_current_receipt_per_axis(self) -> None:
        sha = "abc123"
        artifacts = [
            {"name": f"codecov-upload-linux-{sha}-attempt-2", "expired": False, "created_at": "2026-08-05T10:02:00Z"},
            {"name": f"codecov-upload-macos-{sha}-attempt-2", "expired": False, "created_at": "2026-08-05T10:03:00Z"},
            {"name": f"codecov-upload-python-tools-{sha}-attempt-2", "expired": False, "created_at": "2026-08-05T10:01:00Z"},
        ]
        self.assertEqual(
            receipt_counts(artifacts, sha, {"linux": 2, "macos": 2, "python-tools": 2}),
            {"linux": 1, "macos": 1, "python-tools": 1},
        )
        self.assertEqual(
            receipt_summary(artifacts, sha, {"linux": 2, "macos": 2, "python-tools": 2})["oldest_created_at"],
            "2026-08-05T10:01:00Z",
        )

    def test_receipt_summary_rejects_missing_creation_time(self) -> None:
        sha = "abc123"
        artifacts = [
            {"name": f"codecov-upload-linux-{sha}-attempt-2", "expired": False},
            {"name": f"codecov-upload-macos-{sha}-attempt-2", "expired": False, "created_at": "2026-08-05T10:00:00Z"},
            {"name": f"codecov-upload-python-tools-{sha}-attempt-2", "expired": False, "created_at": "2026-08-05T10:00:00Z"},
        ]
        self.assertIsNone(
            receipt_summary(artifacts, sha, {"linux": 2, "macos": 2, "python-tools": 2})["oldest_created_at"]
        )

    def test_receipt_summary_accepts_mixed_latest_axis_attempts(self) -> None:
        sha = "abc123"
        artifacts = [
            {"name": f"codecov-upload-linux-{sha}-attempt-1", "expired": False, "created_at": "2026-08-05T10:00:00Z"},
            {"name": f"codecov-upload-python-tools-{sha}-attempt-1", "expired": False, "created_at": "2026-08-05T10:01:00Z"},
            {"name": f"codecov-upload-macos-{sha}-attempt-2", "expired": False, "created_at": "2026-08-05T10:05:00Z"},
        ]
        summary = receipt_summary(
            artifacts, sha, {"linux": 1, "macos": 2, "python-tools": 1}
        )
        self.assertEqual(summary["counts"], {"linux": 1, "macos": 1, "python-tools": 1})

    def test_native_graph_preserves_example_driven_core_coverage(self) -> None:
        self.assertIn("-DPULP_BUILD_EXAMPLES=ON", self.coverage)
        self.assertIn("-DPULP_BUILD_PYTHON=ON -DPULP_BUILD_EXAMPLES=ON", self.coverage)
        self.assertIn(
            "matrix.os == 'windows' && '-DPULP_BUILD_EXAMPLES=OFF' || '-DPULP_BUILD_EXAMPLES=ON'",
            self.coverage,
        )
        self.assertIn("timeout-minutes: 300", self.coverage)
        self.assertIn("budget=$(( 240 * 60 ))", self.coverage)
        self.assertIn("PULP_COVERAGE_JOBS: '2'", self.coverage)
        self.assertIn(
            "PULP_COVERAGE_TEST_JOBS: ${{ matrix.os == 'linux' && '2' || '4' }}",
            self.coverage,
        )
        self.assertIn("leaves 60 min for post-suite work", self.coverage)
        self.assertNotIn("coverage_args+=(--test-jobs", self.coverage)
        self.assertNotIn("steps.coverage-suite.outcome }} != \"success\"", self.coverage)
        self.assertNotIn("steps.python_coverage.outcome }} != \"success\"", self.coverage)
        self.assertNotIn(
            "files=\"${files},build-coverage/python/coverage.python.xml\"",
            self.coverage,
        )

    def test_advisory_swift_coverage_cannot_strand_native_upload(self) -> None:
        self.assertIn("timeout_seconds = 10 * 60", self.coverage)
        self.assertIn("start_new_session=True", self.coverage)
        self.assertIn("stdout=subprocess.DEVNULL", self.coverage)
        self.assertIn("stderr=subprocess.DEVNULL", self.coverage)
        self.assertIn("os.killpg(process.pid, signal.SIGTERM)", self.coverage)
        self.assertIn("continuing so native coverage can upload", self.coverage)

    def test_python_upload_is_independent_from_native_report(self) -> None:
        self.assertIn("id: python_coverage", self.coverage)
        self.assertNotIn("steps.python_coverage.outcome", self.coverage)
        self.assertIn("name: Upload Python tools coverage to Codecov", self.coverage)
        self.assertIn(
            "if: always() && steps.python_cobertura.outcome == 'success'",
            self.coverage,
        )
        self.assertIn("flags: python-tools", self.coverage)
        self.assertIn(
            "receipt-name: codecov-upload-python-tools-${{ github.sha }}-attempt-${{ github.run_attempt }}",
            self.coverage,
        )
        self.assertIn(
            "if: always() && steps.native_cobertura.outcome == 'success'",
            self.coverage,
            "a Python verifier failure must not suppress valid native coverage",
        )

    def test_watchdog_has_no_legacy_artifact_fallback(self) -> None:
        self.assertNotIn("legacy_count", self.watchdog)
        self.assertNotIn('startswith("coverage-cobertura-")', self.watchdog)

    def test_watchdog_counts_a_run_that_has_no_windows_job(self) -> None:
        # Scheduled Coverage runs carry no Windows matrix leg at all.
        start = self.watchdog.index('            linux_attempt="$(')
        end = self.watchdog.index('            if ! receipts="$(', start)
        jobs = json.dumps([
            {"name": name, "run_attempt": 1, "started_at": "2026-01-01T00:00:00Z"}
            for name in ("Coverage report (Linux, Clang)",
                         "Coverage report (macOS, Clang)",
                         "Coverage report (Android, Kotlin)",
                         "Coverage report (@pulp/react, Vitest)")])
        script = ("for rid in 1; do\n" + textwrap.dedent(self.watchdog[start:end])
                  + "echo COUNTED\ndone\n")
        result = subprocess.run(
            ["bash", "-euo", "pipefail", "-c", script],
            env={**os.environ, "jobs": jobs},
            capture_output=True, text=True, encoding="utf-8", check=True)
        self.assertIn("COUNTED", result.stdout)

    def test_watchdog_with_no_success_states_the_window_not_a_sentinel(self) -> None:
        start = self.watchdog.index('          if [ -n "${last_success_at}" ]; then\n'
                                    '            succ_epoch=')
        end = self.watchdog.index('          current_main_sha=', start)
        line = re.search(r'error_line="(::error::Coverage uploads stalled:[^"]*)"',
                         self.watchdog).group(1)
        script = textwrap.dedent(self.watchdog[start:end]) + f'\necho "{line}"\n'
        result = subprocess.run(
            ["bash", "-euo", "pipefail", "-c", script],
            env={**os.environ, "last_success_at": "", "MAX_AGE_HOURS": "14"},
            capture_output=True, text=True, encoding="utf-8", check=True)
        self.assertIn("in the last 44h", result.stdout)
        self.assertNotIn("99999", result.stdout)

    def test_success_only_staleness_watchdog_is_retired(self) -> None:
        self.assertFalse(
            (WORKFLOWS / "coverage-staleness-check.yml").exists(),
            "a success-only watchdog can contradict the receipt authority",
        )

    def test_all_coverage_call_sites_use_shared_action(self) -> None:
        expected = {
            "coverage.yml": 5,
            "pulp-react-build.yml": 1,
        }
        for name, count in expected.items():
            text = (WORKFLOWS / name).read_text(encoding="utf-8")
            self.assertEqual(
                text.count("uses: ./.github/actions/upload-codecov-report"),
                count,
                name,
            )


class CoverageRoutingExecutionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = (WORKFLOWS / "coverage.yml").read_text(encoding="utf-8")

    def workflow_shell(self, job: str, step: str) -> str:
        # Execute the checked-in workflow shell, not a reimplementation.
        start = self.workflow.index(f"\n  {job}:\n")
        section = re.split(r"\n  \S", self.workflow[start + 1 :], maxsplit=1)[0]
        start = section.index(f"\n      - {step}\n")
        step_body = section[start:].split("\n      - ", 2)[1]
        run = re.search(r"(?m)^        run: \|\n((?:          [^\n]*\n|\n)+)", step_body)
        self.assertIsNotNone(run, step)
        return textwrap.dedent(run.group(1))

    def test_windows_opt_in_is_wired_to_dispatch_input(self) -> None:
        expression = "WINDOWS_REQUIRED: ${{ (inputs.windows_runner_selector_json || '') != '' }}"
        # The matrix, queue watchdog, and publish barrier share the input.
        self.assertEqual(self.workflow.count(expression), 3)

    def execute_matrix(self, event: str, requested: bool, route: str) -> tuple:
        script = self.workflow_shell("matrix-config", "id: build")
        with tempfile.TemporaryDirectory() as tmp:
            output = pathlib.Path(tmp) / "output"
            proc = subprocess.run(
                ["bash", "-c", script],
                env={
                    "PATH": os.environ["PATH"],
                    "GITHUB_OUTPUT": str(output),
                    "EVENT_NAME": event,
                    "LINUX_RUNS_ON_JSON": '"ubuntu-latest"',
                    "MACOS_RUNS_ON_JSON": '["self-hosted", "pulp-coverage-vm-macos"]',
                    "WINDOWS_RUNS_ON_JSON": '{"group":"windows-proof","labels":"clang"}',
                    "WINDOWS_REQUIRED": str(requested).lower(),
                    "WINDOWS_ROUTE": route,
                },
                capture_output=True,
                text=True,
                encoding="utf-8",
                timeout=10,
                check=False,
            )
            recorded = output.read_text(encoding="utf-8") if output.exists() else ""
            return proc, json.loads(recorded.removeprefix("matrix=")) if recorded else None

    def test_default_coverage_events_omit_windows(self) -> None:
        for event, route in (
            ("schedule", "self-hosted"),
            ("pull_request", "skip"),
            ("workflow_dispatch", "github-hosted"),
        ):
            with self.subTest(event=event):
                proc, matrix = self.execute_matrix(event, False, route)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual([leg["os"] for leg in matrix["include"]], ["linux", "macos"])
                self.assertEqual(json.loads(matrix["include"][0]["runs_on_json"]), "ubuntu-latest")
                self.assertEqual(
                    json.loads(matrix["include"][1]["runs_on_json"]),
                    ["self-hosted", "pulp-coverage-vm-macos"],
                )

    def test_explicit_windows_dispatch_adds_windows_with_resolved_selector(self) -> None:
        proc, matrix = self.execute_matrix("workflow_dispatch", True, "self-hosted")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual([leg["os"] for leg in matrix["include"]], ["linux", "macos", "windows"])
        self.assertEqual(
            json.loads(matrix["include"][-1]["runs_on_json"]),
            {"group": "windows-proof", "labels": "clang"},
        )

    def test_explicit_windows_dispatch_without_a_route_fails_closed(self) -> None:
        proc, matrix = self.execute_matrix("workflow_dispatch", True, "skip")
        self.assertEqual(proc.returncode, 1, proc.stderr)
        self.assertIn("no Windows runner route resolved", proc.stdout)
        self.assertIsNone(matrix)

    def test_queue_watchdog_cancels_only_for_required_native_legs(self) -> None:
        script = self.workflow_shell(
            "coverage-queue-watchdog", "name: Reap a coverage leg stuck in the runner queue"
        )
        self.assertIn("QUEUED_GRACE_MINUTES: '150'", self.workflow)
        # Record POST attempts offline, with no token. Age from run start.
        stub = r"""
        gh() {
          case "$*" in
            *--method\ POST*"runs/123/cancel") printf 'cancel\n' > "$CANCEL_LOG" ;;
            *"runs/123/jobs?per_page=100"*) printf '%s\n' "$JOBS_TSV" ;;
            *"runs/123 --jq"*) printf '1970-01-01T00:00:00Z\n' ;;
            *) printf 'Unexpected gh call: %s\n' "$*" >&2; return 1 ;;
          esac
        }
        date() {
          case "$*" in
            '-u +%s') printf '%s\n' "$NOW_EPOCH" ;;
            '-u -d 1970-01-01T00:00:00Z +%s') printf '0\n' ;;
            *) return 1 ;;
          esac
        }
        sleep() { :; }
        """
        for label, requested, age, should_cancel in (
            ("Windows", False, 151, False),
            ("Linux", False, 151, True),
            ("macOS", False, 151, True),
            ("Windows", True, 151, True),
            ("Linux", False, 149, False),
        ):
            with self.subTest(label=label, requested=requested, age=age), tempfile.TemporaryDirectory() as tmp:
                cancel_log = pathlib.Path(tmp) / "cancel"
                name = f"Coverage report ({label}, Clang)"
                proc = subprocess.run(
                    ["bash", "-c", textwrap.dedent(stub) + "\n" + script],
                    env={
                        "PATH": os.environ["PATH"],
                        "REPO": "example/test",
                        "RUN_ID": "123",
                        "SELF_JOB_NAME": "Coverage queue watchdog",
                        "WINDOWS_REQUIRED": str(requested).lower(),
                        "QUEUED_GRACE_MINUTES": "150",
                        "POLL_SECONDS": "0",
                        "MAX_POLLS": "1",
                        "NOW_EPOCH": str(age * 60),
                        "CANCEL_LOG": str(cancel_log),
                        "JOBS_TSV": (
                            "Coverage queue watchdog\tin_progress\n"
                            "Coverage report (macOS, Clang)\tin_progress\n"
                            f"{name}\tqueued"
                        ),
                    },
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    timeout=10,
                    check=False,
                )
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertEqual(cancel_log.exists(), should_cancel, proc.stdout)
                if should_cancel:
                    self.assertIn(f"'{name}' has been queued", proc.stdout)
                elif age >= 150:
                    self.assertIn("Watchdog done.", proc.stdout)
                else:
                    self.assertIn("nothing reaped.", proc.stdout)


if __name__ == "__main__":
    unittest.main()
