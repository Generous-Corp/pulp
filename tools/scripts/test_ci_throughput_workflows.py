#!/usr/bin/env python3
"""Pin the CI-throughput workflow decisions and Linux example coverage."""

from __future__ import annotations

import json
import os
import pathlib
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

import verify_example_validation_inventory as validator_inventory
from ctest_scheduling_policy import (
    BROWSER_LIFECYCLE,
    BROWSER_LOCK,
    BROWSER_SUITE,
    LONG_TESTS,
    MAX_LONG_TEST_PROCESSORS,
    NON_DEVICE_WEIGHTED_SUITES,
    QUALITY_WEIGHTED_SUITES,
    SERIAL_FIRST_TESTS,
    SPLIT_CORE_AUDIO_SERIAL_SUITES,
    WEIGHTED_CORE_AUDIO_SERIAL_SUITES,
    consistency_errors,
    weighted_suites,
)

try:
    import yaml
except ImportError:  # Required macOS CTest runners do not install PyYAML.
    yaml = None


ROOT = pathlib.Path(__file__).resolve().parents[2]
WORKFLOW = ROOT / ".github" / "workflows" / "examples-validation.yml"
EXAMPLES_CMAKE = ROOT / "examples" / "CMakeLists.txt"
SANITIZERS = ROOT / ".github" / "workflows" / "sanitizers.yml"
ADVISORY_WORKFLOWS = {
    "coverage": ROOT / ".github" / "workflows" / "coverage.yml",
    "intel": ROOT / ".github" / "workflows" / "intel-portability.yml",
    "scene3d": ROOT / ".github" / "workflows" / "scene3d-advisory.yml",
    "examples": ROOT / ".github" / "workflows" / "examples-validation.yml",
    "control": ROOT / ".github" / "workflows" / "control-shipping-native.yml",
}
SCHEDULED_REPO_GUARD_WORKFLOWS = {
    **ADVISORY_WORKFLOWS,
    "codeql": ROOT / ".github" / "workflows" / "codeql-advanced.yml",
}
ANDROID = ROOT / ".github" / "workflows" / "android.yml"
TOPOLOGY = ROOT / "tools" / "scripts" / "runner_topology.json"
SHIPYARD_PROFILE = ROOT / ".shipyard" / "ci-profiles" / "normal-local-fast.toml"
CORE_AUDIO_SERIAL_SUITES = {
    ROOT / "test" / "cmake" / "app_audio_host_tests.cmake": (
        "pulp-test-coreaudio-default-follow",
        "pulp-test-coreaudio-input-only",
    ),
    ROOT / "test" / "cmake" / "core_audio_platform_format_tests.cmake": (
        "pulp-test-audio",
    ),
    ROOT / "test" / "cmake" / "core_runtime_canvas_signal_tests.cmake": (
        "pulp-test-standalone-apply-config",
        "pulp-test-standalone-audio-inspector",
    ),
}
def load_workflow(path: pathlib.Path) -> dict:
    if yaml is None:
        raise unittest.SkipTest("PyYAML unavailable; workflow-lint enforces YAML contracts")
    parsed = yaml.safe_load(path.read_text(encoding="utf-8"))
    if not isinstance(parsed, dict):
        raise TypeError(f"{path} did not parse as a mapping")
    return parsed


def trigger_map(workflow: dict) -> dict:
    # PyYAML 1.1 treats the unquoted key `on` as boolean true.
    return workflow.get("on", workflow.get(True, {}))


def step_script(job: dict) -> str:
    return "\n".join(str(step.get("run", "")) for step in job["steps"])


def named_step(job: dict, name: str) -> dict:
    matches = [step for step in job["steps"] if step.get("name") == name]
    if len(matches) != 1:
        raise AssertionError(f"expected exactly one {name!r} step")
    return matches[0]


def toml_table(text: str, header: str) -> str:
    match = re.search(
        rf"^\[{re.escape(header)}\]\n(.*?)(?=^\[|\Z)",
        text,
        re.M | re.S,
    )
    if match is None:
        raise AssertionError(f"missing TOML table [{header}]")
    return match.group(1)


def toml_json_value(table: str, key: str):
    match = re.search(rf"^{re.escape(key)}\s*=\s*(.+)$", table, re.M)
    if match is None:
        raise AssertionError(f"missing TOML key {key}")
    return json.loads(match.group(1))


def shipyard_ctest_contract_errors(command: str) -> list[str]:
    argv = shlex.split(command)
    errors = []
    # A Shipyard stage declares its build class as a leading assignment; it
    # changes the governor's share and QoS, never whether the governor runs.
    while argv and argv[0].startswith("PULP_BUILD_CLASS="):
        if argv[0] not in ("PULP_BUILD_CLASS=background", "PULP_BUILD_CLASS=interactive"):
            errors.append(f"unknown build class {argv[0]}")
        argv = argv[1:]
    lock_prefix = ["python3", "tools/ci/build_dir_lock.py"]
    if argv[:2] == lock_prefix:
        try:
            separator = argv.index("--", 2)
        except ValueError:
            errors.append("build-directory lock wrapper has no command separator")
            separator = len(argv)
        lock_args = argv[2:separator]
        if (
            len(lock_args) != 2
            or lock_args[0] != "--build-dir"
            or not lock_args[1]
        ):
            errors.append("build-directory lock wrapper has an invalid build directory")
        argv = argv[separator + 1 :]
    if argv[:2] != ["tools/ci/governed-build.sh", "ctest"]:
        errors.append("CTest is not routed through the host-share governor")
    if any(
        # CTest also accepts signed positive levels (`-j+8`, `-j=+8`). Reject
        # the option families fail-closed instead of cloning its numeric grammar.
        arg.startswith("--parallel") or arg.startswith("-j")
        for arg in argv
    ):
        errors.append("CTest overrides the governor-provided parallelism")
    return errors


def pulp_test_suite_call(text: str, name: str) -> str:
    # End the name at whitespace or ")": a word boundary also matches before
    # the hyphen of a longer suite name such as pulp-test-audio-reader.
    match = re.search(
        rf"pulp_add_test_suite\(\s*{re.escape(name)}(?=[\s)]).*?\)",
        text,
        re.S,
    )
    if match is None:
        raise AssertionError(f"missing pulp_add_test_suite registration for {name}")
    return match.group(0)


def catch_test_suite_call(text: str, name: str, test_spec: str) -> str:
    # A split suite registers its second tag spec either as a raw
    # catch_discover_tests() call on a standalone target or as a second
    # pulp_add_test_suite() call when the suite is a grouped member; both
    # carry the spec as TEST_SPEC.
    calls = re.findall(
        rf"(?:catch_discover_tests|pulp_add_test_suite)\(\s*{re.escape(name)}(?![\w-]).*?\)",
        text,
        re.S,
    )
    matches = [
        call
        for call in calls
        if re.search(rf'\bTEST_SPEC\s+"{re.escape(test_spec)}"', call)
    ]
    if len(matches) != 1:
        raise AssertionError(
            f"expected one registration for {name} with TEST_SPEC {test_spec}"
        )
    return matches[0]


class ExamplesValidationWorkflowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = load_workflow(WORKFLOW)
        cls.jobs = cls.workflow["jobs"]

    def test_linux_job_builds_the_full_examples_tree(self) -> None:
        linux_job = self.jobs["build-linux"]
        self.assertIn("PULP_LOCAL_LINUX_RUNS_ON_JSON", linux_job["runs-on"])
        self.assertIn("github.event_name == 'workflow_dispatch'", linux_job["runs-on"])
        self.assertIn("ubuntu-latest", linux_job["runs-on"])
        self.assertTrue(
            any(
                step.get("uses") == "./.github/actions/install-linux-build-deps"
                for step in linux_job["steps"]
            )
        )
        self.assertIn(
            "fetch_skia_for_release.py linux-x64",
            named_step(linux_job, "Fetch Skia (linux-x64)")["run"],
        )
        self.assertIn(
            "-DPULP_BUILD_EXAMPLES=ON",
            named_step(linux_job, "Configure (examples ON)")["run"],
        )
        self.assertIn(
            "tools/ci/governed-build.sh cmake --build build --config Release "
            "--target pulp-examples-all",
            named_step(linux_job, "Build all examples")["run"],
        )

    def test_macos_job_builds_only_the_full_examples_aggregate(self) -> None:
        macos_job = self.jobs["validate"]
        build = named_step(macos_job, "Build all examples")["run"]
        self.assertIn(
            "tools/ci/governed-build.sh cmake --build build "
            "--target pulp-example-validation-all",
            build,
        )
        self.assertIn("df -h .", build)
        self.assertIn("GITHUB_STEP_SUMMARY", build)
        self.assertIn("trap finish EXIT", build)

    def test_example_validation_aggregate_keeps_registered_tool_prerequisites(self) -> None:
        root_cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("add_custom_target(pulp-example-validation-all)", root_cmake)
        self.assertIn(
            "add_dependencies(pulp-example-validation-all pulp-examples-all)",
            root_cmake,
        )
        for target in (
            "pulp-cli",
            "PulpGain_CLAP",
            "PulpTone_CLAP",
            "pulp-sync-soak-capture",
        ):
            self.assertIn(target, root_cmake)

    def test_macos_job_verifies_configured_validator_inventory(self) -> None:
        step = named_step(self.jobs["validate"], "Verify validator inventory")
        self.assertEqual(
            step["run"],
            "python3 tools/scripts/verify_example_validation_inventory.py "
            "--build-dir build",
        )

    def test_example_aggregate_preserves_macos_auv3_embedding(self) -> None:
        cmake = EXAMPLES_CMAKE.read_text(encoding="utf-8")
        self.assertIn("TYPES UTILITY", cmake)
        self.assertIn(
            'list(FILTER pulp_example_utility_targets INCLUDE REGEX "_AUv3Host_Embed$")',
            cmake,
        )
        self.assertIn(
            "list(APPEND pulp_example_targets ${pulp_example_utility_targets})",
            cmake,
        )


    def test_private_example_selectors_are_dispatch_only(self) -> None:
        resolver = next(
            step
            for step in self.jobs["resolve-advisory-macos"]["steps"]
            if step.get("id") == "resolve"
        )
        self.assertIn(
            "resolve_advisory_macos_runner.py",
            resolver["run"],
        )
        self.assertIn('--event-name "${{ github.event_name }}"', resolver["run"])

    def test_stable_report_requires_linux_and_macos(self) -> None:
        gate = self.jobs["gate"]
        self.assertEqual(gate["needs"], ["changes", "validate", "build-linux"])
        report = named_step(gate, "Report validation outcome")["run"]
        self.assertIn("needs.changes.result", report)
        self.assertIn("needs.changes.outputs.examples", report)
        self.assertIn("needs.build-linux.result", report)
        self.assertIn("needs.validate.result", report)

    def test_stable_report_decision_table(self) -> None:
        cases = (
            (("failure", "", "skipped", "skipped"), False),
            (("success", "false", "skipped", "skipped"), True),
            (("success", "true", "success", "success"), True),
            (("success", "true", "failure", "success"), False),
            (("success", "true", "success", "failure"), False),
            (("success", "true", "skipped", "skipped"), False),
        )
        for inputs, expected in cases:
            with self.subTest(inputs=inputs):
                script = named_step(
                    self.jobs["gate"], "Report validation outcome"
                )["run"]
                for expression, value in zip(
                    (
                        "${{ needs.changes.result }}",
                        "${{ needs.changes.outputs.examples }}",
                        "${{ needs.validate.result }}",
                        "${{ needs.build-linux.result }}",
                    ),
                    inputs,
                ):
                    script = script.replace(expression, value)
                result = subprocess.run(
                    ["bash", "-c", script],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(result.returncode == 0, expected, result.stdout)

    def test_change_detector_executes_the_canonical_classifier(self) -> None:
        changes = self.jobs["changes"]
        base_policy = named_step(changes, "Check out base-pinned example-path policy")
        self.assertEqual(base_policy["with"]["ref"],
                         "${{ github.event.pull_request.base.sha || github.sha }}")
        self.assertEqual(base_policy["with"]["path"], ".base-ci-control")
        self.assertIn(
            ".base-ci-control/tools/scripts/example_validation_paths.py",
            step_script(changes),
        )
        self.assertIn(
            'classifier="tools/scripts/example_validation_paths.py"',
            step_script(changes),
        )


class _Ctx:
    """Attribute bag for the tiny GitHub-expression evaluator below."""

    def __init__(self, **values):
        self._values = values

    def __getattr__(self, name):
        value = self._values.get(name, "")
        return _Ctx(**value) if isinstance(value, dict) else value


class PushLinuxTestsOptInTests(unittest.TestCase):
    """`Test (non-Windows)` does not run on push unless PULP_PUSH_LINUX_TESTS is 1."""

    def condition(self) -> str:
        data = yaml.safe_load((ROOT / ".github" / "workflows" / "build.yml").read_text(encoding="utf-8"))
        steps = data["jobs"]["build"]["steps"]
        step = [x for x in steps if x.get("name") == "Test (non-Windows)"]
        self.assertEqual(len(step), 1)
        return step[0]["if"]

    def evaluate(self, event: str, push_var: str, suite: str = "full") -> bool:
        expr = " ".join(self.condition().split())
        expr = expr.replace("&&", " and ").replace("||", " or ")
        env = {
            "runner": _Ctx(os="Linux"),
            "github": _Ctx(event_name=event),
            "matrix": _Ctx(lane="gate"),
            "vars": _Ctx(PULP_PUSH_LINUX_TESTS=push_var),
            "steps": _Ctx(
                pr_suite={"outputs": {"suite": suite}},
                clean_merge={"outputs": {"lane": ""}},
            ),
        }
        return bool(eval(expr, {"__builtins__": {}}, env))  # noqa: S307 - fixed workflow text

    def test_push_skips_the_tests_unless_the_variable_is_one(self) -> None:
        self.assertFalse(self.evaluate("push", ""))
        self.assertFalse(self.evaluate("push", "0"))
        self.assertFalse(self.evaluate("push", "true"))
        self.assertTrue(self.evaluate("push", "1"))

    def test_other_events_are_unchanged_by_the_variable(self) -> None:
        for var in ("", "1"):
            self.assertTrue(self.evaluate("merge_group", var))
            self.assertTrue(self.evaluate("workflow_dispatch", var))
            self.assertTrue(self.evaluate("pull_request", var, suite="full"))
            self.assertFalse(self.evaluate("pull_request", var, suite="fast"))

    def test_push_keeps_feeding_the_a2t_headroom_issue(self) -> None:
        data = yaml.safe_load((ROOT / ".github" / "workflows" / "build.yml").read_text(encoding="utf-8"))
        steps = {x.get("id") or x.get("name"): x for x in data["jobs"]["build"]["steps"]}
        measure = steps["a2t_push_measure"]
        self.assertTrue(measure["continue-on-error"])
        self.assertIn("vars.PULP_PUSH_LINUX_TESTS != '1'", measure["if"])
        self.assertIn("-L '^pr-guard$'", measure["run"])
        upload = steps["Upload A2T scope-history headroom"]
        self.assertIn("steps.a2t_push_measure.outcome != 'skipped'", upload["if"])

    def test_push_still_saves_the_caches(self) -> None:
        text = (ROOT / ".github" / "workflows" / "build.yml").read_text(encoding="utf-8")
        self.assertIn("Save ccache (main push, GitHub-hosted Linux/Windows)", text)
        self.assertIn("Save FetchContent sources (main push, GitHub-hosted Linux/Windows)", text)

    def test_the_compiler_cache_is_refreshed_by_what_it_missed(self) -> None:
        data = yaml.safe_load((ROOT / ".github" / "workflows" / "build.yml").read_text(encoding="utf-8"))
        steps = data["jobs"]["build"]["steps"]
        names = [step.get("name") for step in steps]
        restore = steps[names.index("Restore ccache (GitHub-hosted)")]
        stats = names.index("Ccache stats")
        save = names.index("Save ccache (main push, GitHub-hosted Linux/Windows)")
        # An exact key would keep an entry that is out of date until the key changes.
        self.assertIn("github.run_id", restore["with"]["key"])
        self.assertNotIn("hashFiles", restore["with"]["key"] + restore["with"]["restore-keys"])
        prefix = restore["with"]["restore-keys"].strip()
        self.assertTrue(restore["with"]["key"].startswith(prefix))
        self.assertLess(stats, save)
        self.assertIn('--github-output "$GITHUB_OUTPUT"', steps[stats]["run"])
        condition = steps[save]["if"]
        self.assertIn("github.event_name == 'push' && github.ref == 'refs/heads/main'", condition)
        self.assertIn(f"fromJSON(steps.{steps[stats]['id']}.outputs.misses || '0') >= 150", condition)
        self.assertIn(f"steps.{restore['id']}.outputs.cache-matched-key == ''", condition)

    def test_main_only_workflows_do_not_store_an_entry_per_commit(self) -> None:
        workflows = ROOT / ".github" / "workflows"
        guard = yaml.safe_load((workflows / "non-skia-build-guard.yml").read_text(encoding="utf-8"))
        cache = [s for s in guard["jobs"]["core-view-no-skia"]["steps"] if "actions/cache" in s.get("uses", "")]
        self.assertEqual(len(cache), 1)
        self.assertNotIn("github.", cache[0]["with"]["key"])
        codeql = yaml.safe_load((workflows / "codeql-advanced.yml").read_text(encoding="utf-8"))
        # Its overlay databases only serve pull request analysis.
        self.assertNotIn("pull_request", codeql[True])
        self.assertEqual(codeql["env"]["CODEQL_ACTION_OVERLAY_ANALYSIS"], "false")


class ExampleValidatorInventoryTests(unittest.TestCase):
    def test_enabled_formats_require_their_validators(self) -> None:
        cache = "PULP_HAS_CLAP:INTERNAL=TRUE\nPULP_HAS_AUSDK:INTERNAL=ON\n"
        inventory = {
            "tests": [
                {"name": "clap-dlopen-PulpGain"},
                {"name": "auval-PulpGain"},
            ]
        }
        self.assertEqual(
            validator_inventory.missing_expected_tests(cache, inventory), []
        )

    def test_missing_enabled_validator_fails_closed(self) -> None:
        cache = "PULP_HAS_CLAP:INTERNAL=TRUE\nPULP_HAS_AUSDK:INTERNAL=ON\n"
        inventory = {"tests": [{"name": "clap-dlopen-PulpGain"}]}
        self.assertEqual(
            validator_inventory.missing_expected_tests(cache, inventory),
            ["auval-PulpGain"],
        )

    def test_disabled_format_does_not_require_a_validator(self) -> None:
        cache = "PULP_HAS_CLAP:INTERNAL=FALSE\nPULP_HAS_AUSDK:INTERNAL=OFF\n"
        self.assertEqual(
            validator_inventory.missing_expected_tests(cache, {"tests": []}), []
        )


class SanitizerCadenceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = load_workflow(SANITIZERS)

    def test_automatic_matrix_is_nightly_only(self) -> None:
        triggers = trigger_map(self.workflow)
        self.assertIn("schedule", triggers)
        self.assertIn("workflow_dispatch", triggers)
        self.assertNotIn("pull_request", triggers)
        self.assertNotIn("push", triggers)

    def test_sanitizer_jobs_carry_no_pull_request_conditions(self) -> None:
        for name in ("asan", "tsan", "ubsan"):
            with self.subTest(job=name):
                self.assertNotIn(
                    "pull_request", str(self.workflow["jobs"][name].get("if", ""))
                )

    def test_nightly_entry_job_is_fork_guarded(self) -> None:
        condition = self.workflow["jobs"]["resolve-runners"]["if"]
        self.assertIn(
            "github.event_name != 'schedule' || "
            "github.repository == 'Generous-Corp/pulp'",
            condition,
        )

    def test_memory_sanitizers_skip_non_sanitizer_ios_builds(self) -> None:
        for job_name, display_name in (("asan", "ASan"), ("ubsan", "UBSan")):
            with self.subTest(job=job_name):
                script = named_step(
                    self.workflow["jobs"][job_name],
                    f"Test with {display_name}",
                )["run"]
                self.assertIn("cmake-ios-auv3-configure", script)
                self.assertIn("cmake-ios-hostapp-links", script)

    def test_asan_skips_optimized_fdn_stability_certification(self) -> None:
        script = named_step(
            self.workflow["jobs"]["asan"], "Test with ASan"
        )["run"]
        self.assertIn(
            "fdn reverb stays bounded and decaying for every parameter vector",
            script,
        )


IWYU = ROOT / ".github" / "workflows" / "iwyu.yml"
NIGHTLY_ONLY_WORKFLOWS = {
    "tracing": ROOT / ".github" / "workflows" / "tracing-build.yml",
    "install-consumer": ROOT / ".github" / "workflows" / "install-consumer-smoke.yml",
    "sandbox-e2e": ROOT / ".github" / "workflows" / "sandbox-e2e.yml",
}


class AdvisoryNightlyCadenceTests(unittest.TestCase):
    """Advisory lanes that judge main once a night instead of every merge."""

    def test_push_lanes_run_nightly_and_on_dispatch_only(self) -> None:
        for name, path in NIGHTLY_ONLY_WORKFLOWS.items():
            with self.subTest(workflow=name):
                workflow = load_workflow(path)
                triggers = trigger_map(workflow)
                self.assertNotIn("push", triggers)
                self.assertNotIn("pull_request", triggers)
                self.assertIn("schedule", triggers)
                self.assertIn("workflow_dispatch", triggers)
                text = path.read_text(encoding="utf-8")
                self.assertIn("github.repository == vars.PULP_PRIMARY_REPO", text)

    def test_iwyu_scans_main_nightly_and_prs_only_for_its_own_files(self) -> None:
        workflow = load_workflow(IWYU)
        triggers = trigger_map(workflow)
        self.assertNotIn("push", triggers)
        self.assertIn("schedule", triggers)
        self.assertIn("workflow_dispatch", triggers)
        self.assertEqual(
            sorted(triggers["pull_request"]["paths"]),
            sorted([
                ".github/workflows/iwyu.yml",
                ".iwyu-mappings.imp",
                "tools/scripts/iwyu_annotate.py",
                "tools/scripts/test_iwyu_annotate.py",
            ]),
        )
        self.assertIn(
            "github.repository == vars.PULP_PRIMARY_REPO",
            workflow["jobs"]["iwyu"]["if"],
        )


class AdvisoryMacOSCadenceTests(unittest.TestCase):
    def test_advisory_workflows_are_nightly_dispatch_and_arm_triggered(self) -> None:
        for name, path in ADVISORY_WORKFLOWS.items():
            with self.subTest(workflow=name):
                workflow = load_workflow(path)
                triggers = trigger_map(workflow)
                self.assertIn("pull_request", triggers)
                self.assertEqual(
                    triggers["pull_request"].get("types"), ["auto_merge_enabled"]
                )
                self.assertIn("schedule", triggers)
                self.assertIn("workflow_dispatch", triggers)
                if name == "coverage":
                    self.assertNotIn("push", triggers)
                group = workflow["concurrency"]["group"]
                self.assertIn("'nightly'", group)
                self.assertIn("'arm-{0}'", group)

    def test_scheduled_guards_use_the_configured_primary_repository(self) -> None:
        stale = "github.repository == 'danielraffel/pulp'"
        for name, path in SCHEDULED_REPO_GUARD_WORKFLOWS.items():
            with self.subTest(workflow=name):
                text = path.read_text(encoding="utf-8")
                self.assertNotIn(stale, text)
                self.assertIn("github.repository == vars.PULP_PRIMARY_REPO", text)

    def test_coverage_matrix_is_bounded(self) -> None:
        strategy = load_workflow(ADVISORY_WORKFLOWS["coverage"])["jobs"]["coverage"]["strategy"]
        self.assertEqual(strategy["max-parallel"], 2)


class AndroidFixtureWorkflowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.job = load_workflow(ANDROID)["jobs"]["android-run-fixtures"]

    def test_emulator_uses_one_explicit_avd_home(self) -> None:
        step = named_step(self.job, "Create and boot x86_64 emulator")
        self.assertEqual(
            step["env"]["ANDROID_AVD_HOME"],
            "${{ runner.temp }}/android-avd",
        )
        script = step["run"]
        self.assertIn('-p "$ANDROID_AVD_HOME/pulp-fixtures.avd"', script)
        self.assertIn("emulator\" -list-avds | grep -Fx pulp-fixtures", script)

    def test_emulator_readiness_is_bounded_and_diagnostic(self) -> None:
        script = named_step(
            self.job, "Create and boot x86_64 emulator"
        )["run"]
        self.assertNotIn("adb wait-for-device", script)
        self.assertIn("adb get-state", script)
        self.assertIn("kill -0 \"$emulator_pid\"", script)
        self.assertIn("pulp-emulator.log", script)


class ShipyardTopologyContractTests(unittest.TestCase):
    def test_required_shipyard_macos_validation_keeps_examples_until_promotion(self) -> None:
        config = (ROOT / ".shipyard" / "config.toml").read_text(encoding="utf-8")
        default = toml_table(config, "validation.default")
        self.assertIn(
            "-DPULP_BUILD_EXAMPLES=ON",
            toml_json_value(default, "configure"),
        )

    def test_required_shipyard_ctest_uses_the_governed_host_share(self) -> None:
        config = (ROOT / ".shipyard" / "config.toml").read_text(encoding="utf-8")
        default = toml_table(config, "validation.default")
        command = toml_json_value(default, "test")

        self.assertEqual(
            shlex.split(command)[:8],
            [
                "PULP_BUILD_CLASS=background",
                "python3",
                "tools/ci/build_dir_lock.py",
                "--build-dir",
                "build",
                "--",
                "tools/ci/governed-build.sh",
                "ctest",
            ],
        )
        self.assertEqual(shipyard_ctest_contract_errors(command), [])
        for preserved in (
            "--repeat until-pass:2",
            "--exclude-regex AudioWorkgroup",
            '--label-exclude "validation|slow|performance|bench|quality-lab"',
        ):
            self.assertIn(preserved, command)

    def test_every_shipyard_governed_stage_runs_in_the_background_class(self) -> None:
        # A validation nobody is watching must not compete with an awaited
        # build: every governed-build call in a Shipyard stage string carries
        # PULP_BUILD_CLASS=background (the wrapper defaults to interactive).
        config = (ROOT / ".shipyard" / "config.toml").read_text(encoding="utf-8")
        stage_lines = [
            line for line in config.splitlines()
            if "tools/ci/governed-build.sh" in line and not line.lstrip().startswith("#")
        ]
        self.assertGreaterEqual(len(stage_lines), 4)
        for line in stage_lines:
            for segment in line.split("&&"):
                if "tools/ci/governed-build.sh" not in segment:
                    continue
                with self.subTest(segment=segment.strip()):
                    self.assertIn("PULP_BUILD_CLASS=background", segment)

    def test_parser_shipyard_ctest_uses_the_governed_host_share(self) -> None:
        config = (ROOT / ".shipyard" / "config.toml").read_text(encoding="utf-8")
        parser = toml_table(config, "validation.parser")
        command = toml_json_value(parser, "test")

        self.assertEqual(shipyard_ctest_contract_errors(command), [])
        for preserved in (
            "--label-include parser-import",
            "--exclude-regex AudioWorkgroup",
            "--label-exclude slow",
        ):
            self.assertIn(preserved, command)

    def test_shipyard_ctest_contract_accepts_governed_environment_only(self) -> None:
        for command in (
            "tools/ci/governed-build.sh ctest --test-dir build",
            "tools/ci/governed-build.sh ctest --test-dir build-jobs",
            "tools/ci/governed-build.sh ctest --test-dir build "
            '--label-exclude "slow|parallel"',
            "python3 tools/ci/build_dir_lock.py --build-dir build -- "
            "tools/ci/governed-build.sh ctest --test-dir build",
        ):
            with self.subTest(command=command):
                self.assertEqual(shipyard_ctest_contract_errors(command), [])

    def test_shipyard_ctest_contract_requires_lock_outside_the_governor(self) -> None:
        for command in (
            "python3 tools/ci/build_dir_lock.py --build-dir build -- ctest "
            "--test-dir build",
            "python3 tools/ci/build_dir_lock.py -- tools/ci/governed-build.sh "
            "ctest --test-dir build",
            "python3 tools/ci/build_dir_lock.py --build-dir build "
            "tools/ci/governed-build.sh ctest --test-dir build",
            "tools/ci/governed-build.sh python3 tools/ci/build_dir_lock.py "
            "--build-dir build -- ctest --test-dir build",
        ):
            with self.subTest(command=command):
                self.assertTrue(shipyard_ctest_contract_errors(command))

    def test_shipyard_ctest_contract_rejects_every_explicit_parallel_form(self) -> None:
        suffix = "--test-dir build --output-on-failure"
        for command in (
            f"ctest {suffix}",
            f"tools/ci/governed-build.sh ctest -j {suffix}",
            f"tools/ci/governed-build.sh ctest -j8 {suffix}",
            f"tools/ci/governed-build.sh ctest -j=8 {suffix}",
            f"tools/ci/governed-build.sh ctest -j+8 {suffix}",
            f"tools/ci/governed-build.sh ctest -j=+8 {suffix}",
            f"tools/ci/governed-build.sh ctest --parallel {suffix}",
            f"tools/ci/governed-build.sh ctest --parallel 8 {suffix}",
            f"tools/ci/governed-build.sh ctest --parallel=8 {suffix}",
            f"tools/ci/governed-build.sh ctest --parallel=+8 {suffix}",
        ):
            with self.subTest(command=command):
                self.assertTrue(shipyard_ctest_contract_errors(command))

    def test_shipyard_required_macos_targets_match_topology_contract(self) -> None:
        profile = SHIPYARD_PROFILE.read_text(encoding="utf-8")
        topology = json.loads(TOPOLOGY.read_text(encoding="utf-8"))
        contracted = next(
            lane["expect"]
            for lane in topology["lanes"]
            if lane["variable"] == "PULP_LOCAL_MACOS_RUNS_ON_JSON"
        )
        route_text = toml_table(profile, 'repo."Generous-Corp/pulp".pr.macos')
        self.assertIn(
            'github_variable = "PULP_LOCAL_MACOS_RUNS_ON_JSON"',
            route_text,
        )
        targets = toml_json_value(route_text, "targets")
        declared_selectors = {
            json.dumps(lane["expect"], sort_keys=True)
            for lane in topology["lanes"]
        }
        declared_selectors.update(
            json.dumps(label)
            for label in topology["github_hosted_labels"]
        )
        selectors = []
        for target in targets:
            with self.subTest(target=target):
                target_block = toml_table(profile, f'targets."{target}"')
                selector = toml_json_value(target_block, "runs_on_json")
                selectors.append(selector)
                self.assertIn(
                    json.dumps(selector, sort_keys=True),
                    declared_selectors,
                    "fallback target must use a selector declared in topology",
                )
        self.assertEqual(selectors[0], contracted)


class CTestIsolationContractTests(unittest.TestCase):
    def test_browser_suites_run_serial_first(self) -> None:
        # Both browser suites need the VM to themselves; the highest COSTs make
        # ctest start them while every slot is free instead of at the end.
        manifest = (
            ROOT / "test" / "cmake" / "design_import_tool_cli_tests.cmake"
        ).read_text(encoding="utf-8")
        self.assertRegex(
            manifest,
            r"set\(_PULP_BROWSER_CAPTURE_PROCESS_LIFECYCLE_TEST\s+"
            r"\$\{CMAKE_SOURCE_DIR\}/tools/import-design/browser_capture/"
            r"browser_process\.test\.mjs\)",
        )
        unit = re.search(
            r"add_test\(NAME pulp-browser-capture-node-unit.*?\)",
            manifest,
            re.S,
        )
        self.assertIsNotNone(unit)
        self.assertNotIn("browser_process.test.mjs", unit.group(0))

        serial_first = {entry["name"] for entry in SERIAL_FIRST_TESTS}
        self.assertEqual(serial_first, {BROWSER_SUITE, BROWSER_LIFECYCLE})
        other_costs = []
        for path in (ROOT / "test" / "cmake").glob("*.cmake"):
            text = path.read_text(encoding="utf-8")
            for match in re.finditer(
                r"set_tests_properties\(\s*([^\s)]+)(.*?)\)", text, re.S
            ):
                if match.group(1) in serial_first:
                    continue
                other_costs += [
                    float(value)
                    for value in re.findall(r"\bCOST\s+([\d.]+)", match.group(2))
                ]
        self.assertTrue(other_costs, "control: other tests carry COST")
        budgets = {BROWSER_LIFECYCLE: 60, BROWSER_SUITE: 600}
        for name in sorted(serial_first):
            with self.subTest(test=name):
                registration = re.search(
                    rf"add_test\(NAME {re.escape(name)}\b.*?"
                    rf"set_tests_properties\({re.escape(name)} "
                    r"PROPERTIES(?P<properties>.*?)\)",
                    manifest,
                    re.S,
                )
                self.assertIsNotNone(registration)
                properties = registration.group("properties")
                self.assertRegex(properties, r"\bRUN_SERIAL\s+TRUE\b")
                self.assertRegex(properties, rf"\bRESOURCE_LOCK\s+{BROWSER_LOCK}\b")
                self.assertRegex(properties, rf"\bTIMEOUT\s+{budgets[name]}\b")
                cost = re.search(r"\bCOST\s+([\d.]+)", properties)
                self.assertIsNotNone(cost)
                self.assertGreater(float(cost.group(1)), max(other_costs))

    def test_scheduling_policy_classes_do_not_contradict(self) -> None:
        self.assertEqual(consistency_errors(), [])
        self.assertTrue(
            consistency_errors(weighted={"x"}, browser=set(), long={"x"},
                               serial_first=set()),
            "negative control: a weighted long test must be rejected",
        )

    def test_long_quality_tests_carry_cost_without_the_whole_machine(self) -> None:
        quality = (ROOT / "test" / "cmake" / "quality_tests.cmake").read_text(
            encoding="utf-8"
        )
        checked = 0
        for entry in LONG_TESTS:
            registration = re.search(
                rf"set_tests_properties\({re.escape(entry['name'])}\s+"
                r"PROPERTIES(?P<properties>[^)]*)\)",
                quality,
            )
            if registration is None:
                continue
            checked += 1
            with self.subTest(test=entry["name"]):
                properties = registration.group("properties")
                self.assertRegex(properties, r"\bCOST\s+\d")
                self.assertNotIn("RUN_SERIAL", properties)
                processors = re.search(r"\bPROCESSORS\s+(\d+)", properties)
                if processors:
                    self.assertLessEqual(
                        int(processors.group(1)), MAX_LONG_TEST_PROCESSORS
                    )
        self.assertGreaterEqual(checked, 2, "control: quality_tests.cmake long rows")

    def test_real_dmg_creators_share_only_the_hdiutil_resource_lock(self) -> None:
        manifests = (
            (ROOT / "test" / "cmake" / "cli_tests.cmake",
             "pulp-test-cli-shellout", False),
            (ROOT / "test" / "cmake" / "cli_tests.cmake",
             "pulp-test-cli-ship-shellout", False),
            (ROOT / "test" / "cmake" / "format_reload_tests.cmake",
             "pulp-test-codesign", True),
        )
        for manifest, target, ordinary_uses_helper in manifests:
            text = manifest.read_text(encoding="utf-8")
            with self.subTest(manifest=manifest.name, target=target):
                if ordinary_uses_helper:
                    ordinary = pulp_test_suite_call(text, target)
                else:
                    ordinary = catch_test_suite_call(text, target, "~[hdiutil]")
                self.assertRegex(ordinary, r'\bTEST_SPEC\s+"~\[hdiutil\]"')
                guarded = catch_test_suite_call(text, target, "[hdiutil]")
                self.assertNotIn("RESOURCE_LOCK", ordinary)
                self.assertRegex(
                    guarded, r"\bRESOURCE_LOCK\s+pulp_hdiutil\b"
                )
                self.assertNotIn("RUN_SERIAL", guarded)

        tagged_cases = (
            (ROOT / "test" / "test_cli_shellout.cpp",
             "pulp ship share requires inspector acknowledgements before dry run"),
            (ROOT / "test" / "test_cli_ship_shellout.cpp",
             "pulp ship release --dmg builds the disk image and refuses to notarize it unsigned"),
            (ROOT / "test" / "test_codesign.cpp",
             "create_dmg produces a file from valid source"),
            (ROOT / "test" / "test_codesign.cpp",
             "a failed dmg build hands back what hdiutil said"),
            (ROOT / "test" / "test_codesign.cpp",
             "create_dmg fails when the source is missing"),
            (ROOT / "test" / "test_codesign.cpp",
             "codesign failure paths leave requested outputs absent"),
        )
        for source, case_name in tagged_cases:
            text = source.read_text(encoding="utf-8")
            with self.subTest(source=source.name, case=case_name):
                case = re.search(
                    rf'TEST_CASE(?:_METHOD)?\([^{{]*?{re.escape(case_name)}'
                    rf'[^{{]*?\)\s*\{{',
                    text,
                    re.S,
                )
                self.assertIsNotNone(case)
                self.assertIn("[hdiutil]", case.group(0))

        codesign = (ROOT / "test" / "test_codesign.cpp").read_text(
            encoding="utf-8"
        )
        parser_case = re.search(
            r'TEST_CASE\([^\{]*?a busy hdiutil failure names the unmount '
            r'dissenter; other failures do not[^\{]*?\)\s*\{',
            codesign,
            re.S,
        )
        self.assertIsNotNone(parser_case)
        self.assertNotIn("[hdiutil]", parser_case.group(0))

    def test_every_processors_eight_registration_is_classified(self) -> None:
        expected = weighted_suites()
        actual = set()
        for path in (ROOT / "test" / "cmake").glob("*.cmake"):
            text = path.read_text(encoding="utf-8")
            for match in re.finditer(
                r"pulp_add_test_suite\(\s*([^\s)]+).*?\)", text, re.S
            ):
                if re.search(r"\bPROCESSORS\s+8\b", match.group(0)):
                    actual.add(match.group(1))
            for match in re.finditer(
                r"set_tests_properties\(\s*([^\s)]+).*?\)", text, re.S
            ):
                if re.search(r"\bPROCESSORS\s+8\b", match.group(0)):
                    actual.add(match.group(1))
        self.assertEqual(actual, expected)

    def test_real_coreaudio_suites_are_capacity_independently_serial(self) -> None:
        for path, names in CORE_AUDIO_SERIAL_SUITES.items():
            text = path.read_text(encoding="utf-8")
            for name in names:
                with self.subTest(path=path.name, suite=name):
                    if name in SPLIT_CORE_AUDIO_SERIAL_SUITES:
                        call = catch_test_suite_call(text, name, "[hardware]")
                    else:
                        call = pulp_test_suite_call(text, name)
                    self.assertRegex(call, r"\bRUN_SERIAL\s+TRUE\b")
                    if name in WEIGHTED_CORE_AUDIO_SERIAL_SUITES:
                        self.assertRegex(call, r"\bPROCESSORS\s+8\b")
                    else:
                        self.assertNotRegex(call, r"\bPROCESSORS\b")

    def test_non_device_weighted_suites_are_not_serialized(self) -> None:
        path = ROOT / "test" / "cmake" / "core_runtime_canvas_signal_tests.cmake"
        text = path.read_text(encoding="utf-8")
        for name in NON_DEVICE_WEIGHTED_SUITES:
            with self.subTest(suite=name):
                call = pulp_test_suite_call(text, name)
                self.assertRegex(call, r"\bPROCESSORS\s+8\b")
                self.assertNotRegex(call, r"\bRUN_SERIAL\b")

    def test_split_hardware_suites_leave_ordinary_cases_non_serial(self) -> None:
        for path, names in CORE_AUDIO_SERIAL_SUITES.items():
            text = path.read_text(encoding="utf-8")
            for name in names:
                if name not in SPLIT_CORE_AUDIO_SERIAL_SUITES:
                    continue
                with self.subTest(path=path.name, suite=name):
                    call = pulp_test_suite_call(text, name)
                    self.assertRegex(call, r'\bTEST_SPEC\s+"~\[hardware\]"')
                    self.assertRegex(call, r"\bPROCESSORS\s+8\b")
                    self.assertNotRegex(call, r"\bRUN_SERIAL\b")

    def test_unrelated_quality_weights_are_not_globally_serialized(self) -> None:
        quality = (ROOT / "test" / "cmake" / "quality_tests.cmake").read_text(
            encoding="utf-8"
        )
        for name in QUALITY_WEIGHTED_SUITES:
            with self.subTest(suite=name):
                registration = re.search(
                    rf"set_tests_properties\({re.escape(name)}\s+"
                    r"PROPERTIES(?P<properties>[^)]*)\)",
                    quality,
                )
                self.assertIsNotNone(registration)
                properties = registration.group("properties")
                self.assertRegex(properties, r"\bPROCESSORS\s+8\b")
                self.assertNotIn("RUN_SERIAL", properties)
                if name == "gpu-dpr-runner-selftest":
                    self.assertRegex(properties, r"\bTIMEOUT\s+300\b")

    @staticmethod
    def _run_serial_scheduler_fixture(
        run_serial: bool,
    ) -> tuple[subprocess.CompletedProcess, bool]:
        with tempfile.TemporaryDirectory() as raw_tmp:
            tmp = pathlib.Path(raw_tmp)
            marker = tmp / "isolated-running"
            overlap = tmp / "witness-overlapped"
            worker = tmp / "worker.py"
            worker.write_text(
                """#!/usr/bin/env python3
import pathlib
import sys
import time

mode, marker_arg, overlap_arg = sys.argv[1:]
marker = pathlib.Path(marker_arg)
overlap = pathlib.Path(overlap_arg)
if mode == "isolated":
    marker.write_text("running", encoding="utf-8")
    time.sleep(1.0)
    marker.unlink(missing_ok=True)
else:
    deadline = time.monotonic() + 1.5
    while time.monotonic() < deadline:
        if marker.exists():
            overlap.write_text("overlap", encoding="utf-8")
            break
        time.sleep(0.01)
""",
                encoding="utf-8",
            )
            q = json.dumps
            properties = 'PROCESSORS "8" COST "1000"'
            if run_serial:
                properties += ' RUN_SERIAL "TRUE"'
            lines = [
                f"add_test(isolated {q(sys.executable)} {q(str(worker))} isolated "
                f"{q(str(marker))} {q(str(overlap))})",
                f"set_tests_properties(isolated PROPERTIES {properties})",
            ]
            for index in range(4):
                lines.append(
                    f"add_test(witness-{index} {q(sys.executable)} {q(str(worker))} "
                    f"witness {q(str(marker))} {q(str(overlap))})"
                )
            (tmp / "CTestTestfile.cmake").write_text(
                "\n".join(lines) + "\n", encoding="utf-8"
            )
            result = subprocess.run(
                ["ctest", "--test-dir", str(tmp), "--output-on-failure"],
                capture_output=True,
                text=True,
                check=False,
                env={**os.environ, "CTEST_PARALLEL_LEVEL": "12"},
            )
            return result, overlap.exists()

    def test_run_serial_prevents_overlap_above_the_historical_width(self) -> None:
        governed, governed_overlap = self._run_serial_scheduler_fixture(True)
        self.assertEqual(governed.returncode, 0, governed.stdout + governed.stderr)
        self.assertFalse(governed_overlap, governed.stdout + governed.stderr)

        control, control_overlap = self._run_serial_scheduler_fixture(False)
        self.assertEqual(control.returncode, 0, control.stdout + control.stderr)
        self.assertTrue(
            control_overlap,
            "negative control did not reproduce overlap without RUN_SERIAL\n"
            + control.stdout
            + control.stderr,
        )


class HostedAdvisoryTriggerPolicyTests(unittest.TestCase):
    """Non-required, zero-catch hosted jobs stay off pull_request and merge_group.

    A job here ran hundreds of hosted minutes a week and never failed (or never
    passed), and none is a required check. They run on push to main, the
    schedule and manual dispatch.
    """

    NO_PR_WORKFLOWS = {
        "sanitizers": SANITIZERS,
        "codeql": ROOT / ".github" / "workflows" / "codeql-advanced.yml",
    }
    FORBIDDEN = ("pull_request", "pull_request_target", "merge_group")

    @staticmethod
    def forbidden_triggers(workflow: dict) -> list[str]:
        # PyYAML reads the bare `on:` key as boolean True.
        triggers = workflow.get(True, workflow.get("on")) or {}
        return [t for t in HostedAdvisoryTriggerPolicyTests.FORBIDDEN if t in triggers]

    def test_advisory_workflows_do_not_run_on_pull_requests(self) -> None:
        for name, path in self.NO_PR_WORKFLOWS.items():
            with self.subTest(workflow=name):
                self.assertEqual(self.forbidden_triggers(load_workflow(path)), [])

    def test_negative_control_detects_a_pull_request_trigger(self) -> None:
        self.assertEqual(
            self.forbidden_triggers({True: {"push": {}, "pull_request": {}}}),
            ["pull_request"],
        )

    def test_iwyu_pull_requests_only_for_its_own_machinery(self) -> None:
        triggers = load_workflow(ROOT / ".github" / "workflows" / "iwyu.yml")[True]
        self.assertNotIn("merge_group", triggers)
        self.assertEqual(
            sorted(triggers["pull_request"]["paths"]),
            sorted(
                [
                    ".github/workflows/iwyu.yml",
                    ".iwyu-mappings.imp",
                    "tools/scripts/iwyu_annotate.py",
                    "tools/scripts/test_iwyu_annotate.py",
                ]
            ),
        )

    def test_release_path_gate_builds_darwin_only_off_the_pr_path(self) -> None:
        path = ROOT / ".github" / "workflows" / "release-path-pr-gate.yml"
        workflow = load_workflow(path)
        self.assertIn("schedule", workflow[True])
        include = workflow["jobs"]["release-build"]["strategy"]["matrix"]["include"]
        # The expression picks linux-only for pull_request and merge_group.
        self.assertIn(
            "(github.event_name == 'pull_request' || github.event_name == 'merge_group') &&",
            include,
        )
        linux_only, both = include.split(" || '[", 1)
        self.assertNotIn("darwin-arm64", linux_only)
        self.assertIn("darwin-arm64", both)

    # -- release-path gate: concurrency, reporting and schedule eligibility --

    RELEASE_PATH = ROOT / ".github" / "workflows" / "release-path-pr-gate.yml"

    @staticmethod
    def _expr(text: str, event: str, repo: str = "Generous-Corp/pulp",
              primary: str = "Generous-Corp/pulp", ref: str = "refs/heads/main") -> object:
        """Evaluate the small ${{ }} subset the gate uses (no calls, no !)."""
        text = text.strip()
        if text.startswith("${{") and text.endswith("}}"):
            text = text[3:-2].strip()
        for src, val in (
            ("github.event_name", repr(event)),
            ("github.repository", repr(repo)),
            ("vars.PULP_PRIMARY_REPO", repr(primary)),
            ("github.workflow", repr("wf")),
            ("github.ref", repr(ref)),
        ):
            text = text.replace(src, val)
        text = text.replace("&&", " and ").replace("||", " or ").replace("!=", " != ")
        return eval(text, {"__builtins__": {}}, {"true": True, "false": False})  # noqa: S307 - fixed workflow text

    @staticmethod
    def _group(group: str, event: str, ref: str = "refs/heads/main") -> str:
        return (group.replace("${{ github.workflow }}", "wf")
                .replace("${{ github.event_name }}", event)
                .replace("${{ github.ref }}", ref))

    def test_release_path_schedule_and_dispatch_never_share_a_cancelling_group(self) -> None:
        conc = load_workflow(self.RELEASE_PATH)["concurrency"]
        sched = self._group(conc["group"], "schedule")
        disp = self._group(conc["group"], "workflow_dispatch")
        self.assertNotEqual(sched, disp)
        for event, cancels in (("pull_request", True), ("merge_group", True),
                               ("schedule", False), ("workflow_dispatch", False)):
            with self.subTest(event=event):
                self.assertEqual(
                    bool(self._expr(str(conc["cancel-in-progress"]), event)), cancels)
        # Negative control: the earlier key puts both on one group.
        old = "release-path-pr-gate-${{ github.workflow }}-${{ github.ref }}"
        self.assertEqual(self._group(old, "schedule"), self._group(old, "workflow_dispatch"))

    def test_release_path_nightly_reports_through_the_offgate_reporter(self) -> None:
        job = load_workflow(self.RELEASE_PATH)["jobs"]["offgate-report"]
        self.assertEqual(job["uses"], "./.github/workflows/offgate-report.yml")
        self.assertEqual(job["with"]["lane"], "release-path-nightly")
        self.assertEqual(job["if"], "always()")
        report = job["with"]["report_issue"]
        self.assertFalse(self._expr(report, "pull_request"))
        self.assertTrue(self._expr(report, "schedule"))
        self.assertFalse(self._expr(report, "workflow_dispatch"))
        self.assertFalse(self._expr(report, "schedule", repo="someone/fork"))
        lanes = json.loads((ROOT / "tools" / "ci" / "offgate-lanes.json").read_text(encoding="utf-8"))["lanes"]
        lane = next(l for l in lanes if l["lane"] == "release-path-nightly")
        self.assertEqual((lane["workflow"], lane["job"], lane["event"]),
                         ("release-path-pr-gate.yml", "offgate-report", "schedule"))

    def test_release_path_schedule_runs_in_the_primary_repo_not_a_fork(self) -> None:
        guard = load_workflow(self.RELEASE_PATH)["jobs"]["classify"]["if"]
        self.assertTrue(self._expr(guard, "schedule"))
        self.assertFalse(self._expr(guard, "schedule", repo="someone/fork"))
        self.assertTrue(self._expr(guard, "workflow_dispatch", repo="someone/fork"))
        self.assertTrue(self._expr(guard, "pull_request", repo="someone/fork"))
        # Negative control: with the guard removed a fork's schedule builds, so
        # the assertion above would fail.
        self.assertTrue(self._expr("true", "schedule", repo="someone/fork"))


    def test_build_matrix_never_asks_github_for_a_newer_pulp(self) -> None:
        text = (ROOT / ".github" / "workflows" / "build.yml").read_text(encoding="utf-8")
        job = re.search(r"(?ms)^  build:\n(.*?)(?=^  [A-Za-z0-9_-]+:\n)", text)[1]
        env = re.search(r"(?ms)^    env:\n(.*?)(?=^    \S)", job)[1]
        self.assertRegex(env, r'(?m)^      PULP_UPDATE_CHECK_DISABLED: "1"$')

    def test_local_test_runs_never_ask_github_for_a_newer_pulp(self) -> None:
        for name, runs in (("gates.sh", "gates_rerun_failed.py"), ("local_diff_cover.sh", "ctest")):
            with self.subTest(script=name):
                code = [
                    line.strip()
                    for line in (ROOT / "tools" / "scripts" / name).read_text(encoding="utf-8").splitlines()
                    if not line.lstrip().startswith("#")
                ]
                switch = code.index("export PULP_UPDATE_CHECK_DISABLED=1")
                self.assertLess(switch, next(i for i, line in enumerate(code) if runs in line))

    def test_build_merge_group_omits_the_advisory_linux_leg(self) -> None:
        text = (ROOT / ".github" / "workflows" / "build.yml").read_text(encoding="utf-8")
        self.assertIn('if macos_only or EVENT_NAME == "merge_group":', text)


if __name__ == "__main__":
    unittest.main()
