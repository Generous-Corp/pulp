#!/usr/bin/env python3
"""Static, no-build regression checks for the Phase 1 A1 build paths."""

from __future__ import annotations

import json
import re
import subprocess
import sys
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "local-ci"))
from desktop_video_matrix_commands_cli import VIDEO_PROOF_DEMO_SCENARIOS  # noqa: E402


def xcode_build_violations(source: str, relative: str = "fixture.sh") -> list[str]:
    """Return uncapped build commands in a shell script that uses Xcode."""
    uses_xcode_generator = re.search(r"-G\s+['\"]?Xcode\b", source)
    has_direct_xcodebuild = re.search(r"\bxcodebuild\s+(?:build|archive)\b", source)
    if not uses_xcode_generator and not has_direct_xcodebuild:
        return []
    violations = []
    logical_lines = re.sub(r"\\\n\s*", " ", source).splitlines()
    for line_number, line in enumerate(logical_lines, 1):
        stripped = line.lstrip()
        if stripped.startswith("#"):
            continue
        if "cmake --build" not in line and "xcodebuild" not in line:
            continue
        if "governed-build.sh" in line:
            continue
        if re.search(r"(?:--parallel(?:=|\s+)|-j(?:\s*\S)|-jobs(?:=|\s+))", line):
            continue
        if re.search(r"xcodebuild\s+-(?:version|license)\b", line):
            continue
        violations.append(f"{relative}:{line_number}: {line.strip()}")
    return violations


def read_source(relative: str) -> str:
    return (ROOT / relative).read_text()


class BuildGovernancePathTests(unittest.TestCase):
    def test_xcode_generator_scripts_bound_every_build(self) -> None:
        """Xcode defaults to all available cores unless the build is governed."""
        violations = []
        for root in (ROOT / "test", ROOT / "tools"):
            for path in root.rglob("*.sh"):
                violations.extend(xcode_build_violations(
                    path.read_text(encoding="utf-8"), str(path.relative_to(ROOT))))
        self.assertEqual(
            [],
            violations,
            "Xcode-generator build is not fair-share governed:\n" + "\n".join(violations),
        )

    def test_xcode_generator_build_negative_control(self) -> None:
        source = "cmake -S . -B build -G Xcode\ncmake --build build\n"
        self.assertEqual(
            ["fixture.sh:2: cmake --build build"],
            xcode_build_violations(source),
        )
        self.assertEqual(
            ["fixture.sh:1: xcodebuild build -project Pulp.xcodeproj"],
            xcode_build_violations("xcodebuild build -project Pulp.xcodeproj\n"),
        )

    def test_downstream_validation_recipes_route_every_build_through_governor(self) -> None:
        manifests = (
            "tools/validation/downstream/consumer-validation.json",
            "test/fixtures/refactor-baselines/downstream-consumers.json",
        )
        checked = 0
        for relative in manifests:
            manifest = json.loads(read_source(relative))
            if "canonical_sdk_recipe" in manifest:
                commands = [" ".join(manifest["canonical_sdk_recipe"]["build"])]
                commands.extend(
                    check["command"]
                    for consumer in manifest["consumers"]
                    for check in consumer["required_checks"]
                )
            else:
                commands = [manifest["sdk_recipe"]["build_command"]]
                commands.extend(
                    command["command"]
                    for consumer in manifest["consumers"]
                    for command in consumer["required_commands"]
                )
            for command in commands:
                if "cmake --build" not in command:
                    continue
                checked += 1
                self.assertIn(
                    "governed-build.sh cmake --build",
                    command,
                    f"{relative} has an ungoverned downstream build: {command}",
                )
                self.assertNotRegex(
                    command,
                    r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))",
                )
        self.assertEqual(11, checked)

    def test_validate_build_routes_every_build_through_governor(self) -> None:
        source = read_source("validate-build.sh")
        build_lines = [line for line in source.splitlines() if "cmake --build" in line]
        self.assertGreaterEqual(len(build_lines), 2)
        for line in build_lines:
            self.assertIn("governed-build.sh", line)
            self.assertNotRegex(line, r"(?:^|\s)(?:-j\S*|--parallel(?:=|\s))")

    def test_windows_validate_build_routes_every_build_through_governor(self) -> None:
        source = read_source("validate-build.ps1")
        build_lines = [line for line in source.splitlines() if "cmake --build" in line]
        self.assertEqual(len(build_lines), 2)
        for line in build_lines:
            self.assertIn("governed-build.sh", line)
            self.assertNotRegex(line, r"(?:^|\s)(?:-j\S*|--parallel(?:=|\s))")

    def test_desktop_video_build_recipes_route_through_governor(self) -> None:
        # Exercise the published scenario data, rather than merely checking a
        # comment or a single fixture. Design/video-only scenarios have no
        # prepare build and are intentionally skipped.
        checked = 0
        for scenario in VIDEO_PROOF_DEMO_SCENARIOS:
            for field in ("prepare_command", "command"):
                command = scenario.get(field, "")
                build_count = command.count("cmake --build")
                if not build_count:
                    continue
                checked += build_count
                self.assertEqual(
                    build_count,
                    command.count("governed-build.sh cmake --build"),
                    f"{scenario['id']} {field} has an ungoverned build",
                )
                self.assertNotRegex(command, r"cmake --build[^'\n]*(?:-j\S*|--parallel(?:=|\s))")
        self.assertGreaterEqual(checked, 1)

    def test_gcc_compile_workflow_builds_use_governor(self) -> None:
        source = read_source(".github/workflows/gcc-compile-gate.yml")
        build_lines = [
            line for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 1)
        self.assertIn("tools/ci/governed-build.sh cmake --build", build_lines[0])
        self.assertNotRegex(
            build_lines[0], r"(?:^|\s)(?:-j\S*|--parallel(?:=|\s))"
        )

    def test_build_workflow_windows_emitters_use_governor(self) -> None:
        source = read_source(".github/workflows/build.yml")
        build_lines = [
            line.strip()
            for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        # Every build in this workflow must use the governor so a new matrix
        # or advisory Windows gate cannot silently bypass the shared policy.
        self.assertEqual([], [line for line in build_lines if "governed-build.sh" not in line])
        # A dispatch may supply a custom runner selector. There must be no
        # selector-dependent direct build branch for that path to reach.
        self.assertNotIn("--parallel 4", source)
        governed = [line for line in build_lines if "governed-build.sh" in line]
        self.assertGreaterEqual(len(governed), 5)
        self.assertIn(
            "bash tools/ci/governed-build.sh cmake --build build --config Release",
            source,
        )
        self.assertIn(
            "bash tools/ci/governed-build.sh cmake --build build-midi2 --config Release --target pulp-midi",
            source,
        )
        self.assertIn(
            "bash tools/ci/governed-build.sh cmake --build build-ble --config Release --target pulp-midi",
            source,
        )

    def test_installed_sdk_validation_caps_governor_without_parallel_flag(self) -> None:
        source = read_source("tools/validation/sample_region_installed_sdk.py")
        wrapper_calls = '["bash", str(args.build_wrapper.resolve()), args.cmake, "--build"'
        self.assertEqual(source.count(wrapper_calls), 2)
        self.assertNotIn('"--parallel"', source)
        self.assertEqual(source.count("PULP_BUILD_JOBS=str(args.build_jobs)"), 2)

    def test_android_fixture_build_uses_governor(self) -> None:
        source = read_source(".github/workflows/android.yml")
        build_lines = [
            line
            for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 1)
        self.assertIn(
            "tools/ci/governed-build.sh cmake --build build-android-fixtures",
            build_lines[0],
        )
        self.assertNotRegex(
            build_lines[0], r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
        )

    def test_cross_platform_builds_use_governor(self) -> None:
        source = read_source(".github/workflows/cross-platform-check.yml")
        build_lines = [
            line
            for line in source.splitlines()
            if "governed-build.sh cmake --build" in line
        ]
        self.assertEqual(len(build_lines), 4)
        for line in build_lines:
            self.assertNotRegex(
                line, r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
            )
        self.assertNotRegex(
            source,
            r"(?m)^\s*(?:run:\s*)?cmake --build\s+\"\$PULP_BUILD_DIR\"",
        )

    def test_windows_cli_build_uses_governor(self) -> None:
        source = read_source(".github/workflows/windows-cli-compile.yml")
        build_lines = [
            line
            for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 1)
        self.assertIn(
            "bash tools/ci/governed-build.sh cmake --build build-win-cli --target pulp-cli pulp-mcp pulp-lv2-ttlgen -- -k 0",
            build_lines[0],
        )
        self.assertNotRegex(
            build_lines[0], r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
        )

    def test_macos_retarget_build_uses_governor_inside_untrusted_runner(self) -> None:
        source = read_source(".github/workflows/build-macos.yml")
        self.assertIn(
            '"$PULP_UNTRUSTED_RUNNER" bash \\\n            "$PULP_UNTRUSTED_SOURCE/tools/ci/governed-build.sh" \\\n            cmake --build "$PULP_BUILD_DIR" --config Release',
            source,
        )
        self.assertNotIn(
            '"$PULP_UNTRUSTED_RUNNER" cmake --build',
            source,
        )

    def test_visual_harness_build_uses_governor(self) -> None:
        source = read_source(".github/workflows/visual-harness.yml")
        build_lines = [
            line for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 1)
        self.assertIn(
            "tools/ci/governed-build.sh cmake --build build-visual --config Release --target pulp-test-visual",
            build_lines[0],
        )
        self.assertNotRegex(
            build_lines[0], r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
        )

    def test_sanitizers_are_schedule_only(self) -> None:
        sanitizer = read_source(".github/workflows/sanitizers.yml")
        self.assertNotIn("  pull_request:", sanitizer)
        self.assertIn("  schedule:", sanitizer)

    def _fold(self, **results: str) -> dict[str, str]:
        import os
        import subprocess
        import tempfile
        text = read_source(".github/workflows/sanitizers.yml")
        block = text.split("\n  verdict:\n", 1)[1].split("\n  offgate-report:\n", 1)[0]
        script = re.sub(r"(?m)^          ", "", block.split("        run: |\n", 1)[1])
        env = {"RESOLVE_RESULT": "success", "ASAN_RESULT": "success", "TSAN_RESULT": "success",
               "UBSAN_RESULT": "success", "RTSAN_RESULT": "skipped"}
        env.update({f"{name.upper()}_RESULT": value for name, value in results.items()})
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "out")
            Path(out).write_text("", encoding="utf-8")
            proc = subprocess.run(["bash", "-c", script], env={**os.environ, **env, "GITHUB_OUTPUT": out},
                                  capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            return dict(line.split("=", 1) for line in Path(out).read_text(encoding="utf-8").splitlines())

    def test_nightly_verdict_folds_job_results(self) -> None:
        self.assertEqual(self._fold()["conclusion"], "success")
        self.assertEqual(self._fold(ubsan="failure")["conclusion"], "failure")
        self.assertIn("ubsan", self._fold(ubsan="failure")["detail"])
        self.assertEqual(self._fold(resolve="failure")["conclusion"], "failure")
        # A cancelled job is red, not ignored; failure still wins over it.
        self.assertEqual(self._fold(tsan="cancelled")["conclusion"], "cancelled")
        self.assertEqual(self._fold(tsan="cancelled", asan="failure")["conclusion"], "failure")
        # Skipped jobs prove nothing, so they report nothing.
        self.assertEqual(self._fold(tsan="skipped")["conclusion"], "skipped")
        self.assertEqual(self._fold(asan="skipped", tsan="skipped", ubsan="skipped")["conclusion"], "skipped")

    def test_nightly_reports_through_the_shared_trusted_reporter(self) -> None:
        text = read_source(".github/workflows/sanitizers.yml")
        self.assertNotIn("\n  watchdog:\n", text)
        verdict = text.split("\n  verdict:\n", 1)[1].split("\n  offgate-report:\n", 1)[0]
        self.assertIn("\n    if: always()\n", verdict)
        report = text.split("\n  offgate-report:\n", 1)[1]
        self.assertIn("uses: ./.github/workflows/offgate-report.yml", report)
        self.assertIn("lane: sanitizers-nightly", report)
        self.assertIn("conclusion: ${{ needs.verdict.outputs.conclusion || needs.verdict.result }}", report)
        self.assertIn("report_issue: ${{ github.event_name == 'schedule'", report)
        manifest = json.loads(read_source("tools/ci/offgate-lanes.json"))["lanes"]
        self.assertIn(("sanitizers-nightly", "sanitizers.yml", "offgate-report"),
                      [(lane["lane"], lane["workflow"], lane["job"]) for lane in manifest])

    def test_a_manual_dispatch_cannot_cancel_the_nightly_run(self) -> None:
        head = read_source(".github/workflows/sanitizers.yml").split("\njobs:\n", 1)[0]
        self.assertIn("group: sanitizers-${{ github.ref }}-${{ github.event_name }}", head)
        self.assertIn("cancel-in-progress: ${{ github.event_name != 'schedule' }}", head)

    def test_sanitizer_workflow_builds_use_governor(self) -> None:
        source = read_source(".github/workflows/sanitizers.yml")
        build_lines = [line for line in source.splitlines() if "cmake --build" in line]
        self.assertGreaterEqual(len(build_lines), 5)
        for line in build_lines:
            self.assertIn("tools/ci/governed-build.sh", line)
            self.assertNotRegex(line, r"(?:^|\s)(?:-j\S*|--parallel(?:=|\s))")

    def test_tsan_selects_signal_graph_reprepare_race_hammers(self) -> None:
        source = read_source(".github/workflows/sanitizers.yml")
        self.assertIn(
            "SignalGraph re-prepare while the (executor|parallel) path renders is race-free",
            source,
        )

    def test_generated_wasm_fixture_build_uses_governor(self) -> None:
        source = read_source("test/cmake/gpu_audio_web_tests.cmake")
        self.assertIn(
            '"$PULP_ROOT/tools/ci/governed-build.sh" cmake --build "$WORK"',
            source,
        )
        self.assertNotRegex(source, r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))")

    def test_mcp_build_keeps_governor_and_exit_status(self) -> None:
        source = read_source("tools/mcp/mcp_tools.cpp")
        self.assertIn('"tools" / "ci" / "governed-build.sh"', source)
        self.assertIn("exec_with_status(build)", source)
        self.assertIn("classify_command_run(result, \"governed build\", governor)", source)
        self.assertNotRegex(source, r'exec\(\s*"cmake --build')

    def test_design_build_keeps_governor_wrapper(self) -> None:
        source = read_source("tools/cli/cmd_design.cpp")
        self.assertIn('"tools" / "ci" / "governed-build.sh"', source)
        self.assertIn("run_with_spinner(build_command", source)
        self.assertNotIn('run_with_spinner("cmake --build', source)

    def test_import_validation_pulp_builds_route_through_governor(self) -> None:
        scripts = (
            "v0-roundtrip.sh",
            "figma-roundtrip.sh",
            "pencil-roundtrip.sh",
            "stitch-roundtrip.sh",
            "rn-roundtrip.sh",
            "designmd-roundtrip.sh",
            "jsx-roundtrip.sh",
        )
        for name in scripts:
            source = read_source(f"tools/import-validation/{name}")
            build_lines = [
                line
                for line in source.splitlines()
                if "cmake --build" in line and "Skip the cmake" not in line
            ]
            self.assertGreaterEqual(len(build_lines), 1, name)
            for line in build_lines:
                self.assertIn("governed-build.sh", line, name)
                self.assertNotRegex(line, r"(?:^|\s)(?:-j\S*|--parallel(?:=|\s))", name)
            if "PULP_BUILD_JOBS" in source:
                self.assertIn("deprecated; governed-build selects parallelism", source, name)

    def test_wasm_fixture_lane_routes_build_through_governor(self) -> None:
        source = read_source("tools/ci/wasm-fixture-lane.sh")
        build_lines = [
            line for line in source.splitlines()
            if "cmake --build" in line
        ]
        self.assertGreaterEqual(len(build_lines), 1)
        for line in build_lines:
            self.assertIn("governed-build.sh", line)
            self.assertNotRegex(line, r"(?:^|\s)(?:-j\S*|--parallel(?:=|\s))")
        self.assertIn('PULP_BUILD_JOBS="$jobs"', source)

    def test_tart_guest_build_routes_through_governor(self) -> None:
        source = read_source("tools/ci/tart-run-job.sh")
        build_lines = [
            line
            for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 1)
        self.assertIn("governed-build.sh\" cmake --build", build_lines[0])
        self.assertNotRegex(
            build_lines[0], r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
        )

    def test_wclap_cloudflare_builds_route_through_governor(self) -> None:
        source = read_source(".github/workflows/wclap-cloudflare.yml")
        build_lines = [
            line for line in source.splitlines() if "cmake --build" in line
        ]
        # UI-off assembly builds only the WAM tree. The editor and GPU-DSP
        # trees were removed when Pulp stopped shipping its browser UI.
        self.assertEqual(len(build_lines), 2)
        for line in build_lines:
            self.assertIn('bash "$GITHUB_WORKSPACE/tools/ci/governed-build.sh" cmake --build', line)
            self.assertNotRegex(
                line, r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
            )

    def test_sanitizer_and_coverage_helpers_route_builds_through_governor(self) -> None:
        """Local diagnostic lanes must keep their --jobs cap at the governor boundary."""
        for relative in (
            "scripts/run_asan.sh",
            "scripts/run_tsan.sh",
            "scripts/run_ubsan.sh",
            "scripts/run_coverage.sh",
        ):
            source = read_source(relative)
            build_lines = [
                line for line in source.splitlines() if "cmake --build" in line
            ]
            self.assertEqual(len(build_lines), 1, relative)
            self.assertIn("governed-build.sh", source, relative)
            self.assertIn('PULP_BUILD_JOBS="${JOBS}"', source, relative)
            self.assertNotRegex(
                source,
                r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))",
                relative,
            )

    def test_contributor_check_routes_target_build_through_governor(self) -> None:
        source = read_source("tools/scripts/contributor_check.sh")
        build_lines = [
            line
            for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 1)
        self.assertIn('bash "$ROOT/tools/ci/governed-build.sh" cmake --build', source)
        self.assertIn("PULP_BUILD_JOBS=", source)
        self.assertNotRegex(
            source,
            r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))",
        )

    def test_governor_probe_is_bounded_and_has_a_receipt(self) -> None:
        source = read_source("tools/ci/governed-build.sh")
        self.assertIn('export CMAKE_BUILD_PARALLEL_LEVEL="$jobs"', source)
        self.assertIn('"$@" || rc=$?', source)
        self.assertIn('exit "$rc"', source)
        self.assertIn('if [ "${1:-}" = "--dry-run" ]', source)
        self.assertIn('if [ "${1:-}" = "--probe-jobs" ]', source)

        result = subprocess.run(
            ["bash", str(ROOT / "tools" / "ci" / "governed-build.sh"), "--probe-jobs"],
            cwd=ROOT,
            env={"PULP_TARTCI_LEASES": "0", "PULP_BUILD_METRICS": "0"},
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout.strip(), r"^jobs=[1-9][0-9]* grant=tier0$")

        dry_run = subprocess.run(
            [
                "bash",
                str(ROOT / "tools" / "ci" / "governed-build.sh"),
                "--dry-run",
                "cmake",
                "--build",
                "build",
                "--target",
                "pulp-test-state",
            ],
            cwd=ROOT,
            env={"PULP_TARTCI_LEASES": "0", "PULP_BUILD_METRICS": "0"},
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(dry_run.returncode, 0, dry_run.stderr)
        self.assertRegex(
            dry_run.stdout.strip(),
            r"^governed-build dry-run receipt: jobs=[1-9][0-9]* grant=tier0 command=.*cmake --build build --target pulp-test-state$",
        )

    def test_intel_portability_build_routes_through_governor(self) -> None:
        source = read_source(".github/workflows/intel-portability.yml")
        build_lines = [
            line for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 1)
        self.assertIn("tools/ci/governed-build.sh cmake --build", build_lines[0])
        self.assertNotRegex(
            build_lines[0], r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
        )

    def test_web_plugins_builds_route_through_governor(self) -> None:
        source = read_source(".github/workflows/web-plugins.yml")
        build_lines = [
            line for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertGreaterEqual(len(build_lines), 10)
        for line in build_lines:
            self.assertIn("governed-build.sh", line)
            self.assertNotRegex(
                line, r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
            )
        # These two jobs set a nested working-directory; the wrapper must be
        # reached through the workspace root rather than that directory.
        self.assertIn(
            'bash "$GITHUB_WORKSPACE/tools/ci/governed-build.sh" cmake --build build',
            build_lines[0],
        )
        self.assertIn(
            'bash "$GITHUB_WORKSPACE/tools/ci/governed-build.sh" cmake --build build',
            build_lines[1],
        )

    def test_timeline_fuzz_builds_route_through_governor(self) -> None:
        source = read_source(".github/workflows/timeline-fuzz.yml")
        build_lines = [
            line for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 2)
        for line in build_lines:
            self.assertIn("tools/ci/governed-build.sh", line)
            self.assertNotRegex(
                line, r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
            )

    def test_local_release_builds_route_through_governor(self) -> None:
        source = read_source("tools/scripts/release-cli-local.sh")

        build_lines = [
            line
            for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 4)
        for line in build_lines:
            self.assertIn("governed-build.sh", line)
            self.assertNotRegex(
                line, r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
            )

    def test_sdk_consumer_sweep_build_uses_governor_and_job_cap(self) -> None:
        source = read_source("tools/scripts/sdk_consumer_sweep.py")
        self.assertIn('REPO / "tools" / "ci" / "governed-build.sh"', source)
        self.assertIn('"PULP_BUILD_JOBS": str(jobs)', source)
        self.assertNotIn('"-j", str(jobs)', source)

    def test_confirm_failure_build_routes_through_governor(self) -> None:
        source = read_source("tools/scripts/confirm_failure.sh")
        build_lines = [
            line
            for line in source.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]
        self.assertEqual(len(build_lines), 1)
        self.assertIn('PULP_BUILD_JOBS="$JOBS"', source)
        self.assertIn('bash "$GOVERNED_BUILD"', source)
        self.assertIn('cmake --build "$BUILD_DIR" --target "$TARGET"', source)
        self.assertNotRegex(
            source, r"cmake --build[^\n]*(?:-j\S*|--parallel(?:=|\s))"
        )

    def test_hot_reload_rebuild_scripts_route_through_governor(self) -> None:
        for relative, target in (
            ("examples/hot-reload-demo/rebuild_logic.sh", "hot-reload-demo-logic"),
            ("examples/hot-reload-synth/rebuild_logic.sh", "hot-reload-synth-logic"),
        ):
            with self.subTest(relative=relative):
                source = read_source(relative)
                build_lines = [
                    line for line in source.splitlines()
                    if "cmake --build" in line and not line.lstrip().startswith("#")
                ]
                self.assertEqual(len(build_lines), 1)
                # No lease wait: an edit-then-rebuild hot swap must not stall
                # for the interactive wait (90 s) on a busy host.
                self.assertIn(
                    'PULP_GOVERNED_BUILD_WAIT_SECS=0 bash "$GOVERNED_BUILD" cmake --build '
                    f'"$BUILD_DIR" --target {target}',
                    build_lines[0],
                )
                self.assertNotRegex(source, r"(?m)^\s*cmake --build")


if __name__ == "__main__":
    unittest.main()
