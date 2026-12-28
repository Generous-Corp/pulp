#!/usr/bin/env python3
"""Tests for tools/ci/pr_head_affected_tests.py."""

from __future__ import annotations

import contextlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import cmake_registration_impact as impact  # noqa: E402
import pr_head_affected_tests as step  # noqa: E402

REPO = HERE.parent.parent
BUILD_YML = REPO / ".github" / "workflows" / "build.yml"


def selection(mode: str, tests: list[str], reason: str = "r") -> step.inventory.Selection:
    return step.inventory.Selection(mode=mode, reason=reason, changed_files=[], targets=[],
                                    tests=tests, total_targets=0, total_tests=0,
                                    unmapped=[], threshold=0.0)


NAMES = {
    "unit-a": set(), "unit-b": set(), "fast-one": {"pr-fast"},
    "cmake-install-layout": set(), "cmake-sdk-smoke": set(),
    "wide-non-native-selftest": set(), "other": set(),
    "sample-region-compat-baseline": set(),
    "no-editor-plugin-link-floor-artifacts": set(),
    "pulp-gpu-host-mapped-pointer-probe": set(), "pulp-gpu-audio-provider-identity": set(),
    "pulp-gpu-dawn-shared-io-provider-probe": set(), "pulp-gpu-compute-unrelated": set(),
    "cmake-ios-auv3-control-shipping": set(),
    "pulp-test-cli-migration-index": set(),
    "pulp-rust-cli-cargo-tests": set(), "pulp-rust-cli-doc-tests": set(),
    "pulp-rust-gpu-trace-analysis-unit": set(), "pulp-rust-stale-cli-guard": set(),
    "TripleBuffer hammer: writer + reader for 500ms": set(),
    "SeqLock hammer: 1 writer + 2 readers for 500ms": set(),
    "SpscQueue hammer: producer + consumer for 500ms": set(),
    "TripleBuffer<MeterFrame> never tears a frame under a 2-thread hammer": set(),
    "TripleBuffer basic read/write": set(),
    "buffer_ops::apply_gain scales every sample in a span": set(),
    "buffer_ops SIMD-equivalence: clip matches scalar baseline": set(),
}


class SelectionTests(unittest.TestCase):
    def plan(self, paths: list[str], projected: step.inventory.Selection,
             *, scripts: list[str] = (), inputs: list[str] = (), own: list[str] = (),
             rebuilt: list[str] = (), registered: list[str] = (),
             cases: list[str] = (), referenced: list[str] = ()) -> dict:
        with mock.patch.object(step, "project", return_value=projected) as project, \
                mock.patch.object(step, "edited_case_tests", return_value=list(cases)), \
                mock.patch.object(step, "script_reference_tests", return_value=list(scripts)), \
                mock.patch.object(step, "script_input_tests", return_value=list(inputs)), \
                mock.patch.object(step, "own_tests", return_value=list(own)), \
                mock.patch.object(step, "rebuilt_binary_tests", return_value=list(rebuilt)), \
                mock.patch.object(step, "registration_tests", return_value=list(registered)), \
                mock.patch.object(step, "command_reference_tests", return_value=list(referenced)):
            plan = step.select(Path("/b"), paths, NAMES)
        plan["_projected"] = project.called
        return plan

    def test_a_focused_projection_selects_its_tests_minus_the_fast_tier(self) -> None:
        plan = self.plan(["core/x/a.cpp"], selection("focused", ["unit-a", "fast-one", "gone"]))
        self.assertEqual(plan["tests"], ["unit-a"])

    def test_an_all_fallback_selects_nothing_on_a_pull_request_head(self) -> None:
        plan = self.plan(["core/x/a.cpp"], selection("all", ["unit-a", "unit-b"], "unmapped"))
        self.assertEqual((plan["mode"], plan["tests"]), ("all", []))

    def test_a_docs_workflow_only_diff_selects_nothing_without_projecting(self) -> None:
        plan = self.plan([".github/workflows/x.yml", "docs/a.md", ".agents/skills/ci/SKILL.md",
                          "README.md"], selection("focused", ["unit-a"]))
        self.assertEqual(plan["tests"], [])
        self.assertFalse(plan["_projected"])

    def test_control_one_code_path_is_enough_to_project(self) -> None:
        plan = self.plan(["docs/a.md", "core/x/a.cpp"], selection("focused", ["unit-a"]))
        self.assertEqual(plan["tests"], ["unit-a"])

    def test_tools_cmake_reaches_the_cmake_fixtures(self) -> None:
        plan = self.plan(["tools/cmake/PulpPlugin.cmake"], selection("all", []))
        self.assertEqual(sorted(plan["tests"]), ["cmake-install-layout",
                                                   "cmake-ios-auv3-control-shipping",
                                                   "cmake-sdk-smoke"])

    def test_the_tier_manifest_classifier_and_registrations_reach_wide_non_native(self) -> None:
        for path in ("tools/ci/wide_non_native_checks.json", "tools/scripts/classify_changes.py",
                     "test/cmake/cmake_smoke_tests.cmake", "test/CMakeLists.txt"):
            with self.subTest(path=path):
                plan = self.plan([path], selection("focused", []))
                self.assertIn("wide-non-native-selftest", plan["tests"])

    def test_a_provider_identity_producer_reaches_the_provider_probes(self) -> None:
        probes = ["pulp-gpu-audio-provider-identity", "pulp-gpu-dawn-shared-io-provider-probe",
                  "pulp-gpu-host-mapped-pointer-probe"]
        for path in ("core/gpu_audio/CMakeLists.txt", "tools/cmake/PulpGpuAudioProviderIdentity.cmake",
                     "tools/scripts/gpu_audio_provider_identity.py", "tools/deps/manifest.json"):
            with self.subTest(path=path):
                plan = self.plan([path], selection("all", []))
                self.assertEqual(sorted(t for t in plan["tests"] if t.startswith("pulp-gpu")), probes)

    def test_control_other_gpu_audio_code_does_not_reach_the_provider_probes(self) -> None:
        plan = self.plan(["core/gpu_audio/src/other.cpp"], selection("focused", []))
        self.assertEqual(plan["tests"], [])

    def test_ios_control_shipping_fixture_reaches_its_cmake_probe(self) -> None:
        for path in ("test/cmake/test_ios_auv3_control_shipping.cmake",
                     "test/cmake/cmake_smoke_tests.cmake"):
            with self.subTest(path=path):
                plan = self.plan([path], selection("all", []))
                self.assertIn("cmake-ios-auv3-control-shipping", plan["tests"])

    def test_a_sync_primitive_header_runs_its_hammers_first(self) -> None:
        for header in ("triple_buffer", "seqlock", "spsc_queue"):
            with self.subTest(header=header):
                plan = self.plan([f"core/runtime/include/pulp/runtime/{header}.hpp"],
                                 selection("focused", ["unit-a", "TripleBuffer basic read/write"]))
                hammers = sorted(n for n in NAMES if "hammer" in n)
                self.assertEqual(sorted(plan["merge_only"]), hammers)
                self.assertEqual(sorted(plan["tests"][:len(hammers)]), hammers)

    def test_buffer_ops_runs_its_own_cases_first(self) -> None:
        for path in ("core/audio/include/pulp/audio/buffer_ops.hpp",
                     "core/audio/src/buffer_ops.cpp"):
            with self.subTest(path=path):
                plan = self.plan([path], selection("focused", ["unit-a"]))
                cases = sorted(n for n in NAMES if n.startswith("buffer_ops"))
                self.assertEqual(sorted(plan["merge_only"]), cases)
                self.assertEqual(plan["tests"][-1], "unit-a")

    def test_control_other_runtime_and_audio_files_do_not_reach_them(self) -> None:
        plan = self.plan(["core/runtime/include/pulp/runtime/simd.hpp",
                          "core/audio/src/buffer.cpp"], selection("focused", ["unit-a"]))
        self.assertEqual(plan["merge_only"], [])
        self.assertEqual(plan["tests"], ["unit-a"])

    PULP_RS_TESTS = ["pulp-rust-cli-cargo-tests", "pulp-rust-cli-doc-tests",
                     "pulp-rust-gpu-trace-analysis-unit", "pulp-rust-stale-cli-guard"]

    def test_a_pulp_rs_edit_runs_the_cargo_tests_first(self) -> None:
        # The crate owns no CMake sources, so the projection selects nothing.
        for path in ("experimental/pulp-rs/src/main.rs", "experimental/pulp-rs/Cargo.toml",
                     "experimental/pulp-rs/tests/cli_smoke.rs",
                     # Markdown fixtures that tests/phase6d_parity_test.rs reads.
                     "experimental/pulp-rs/tests/fixtures/docs/mini_docs_tree/docs/reference/cli.md",
                     *step.PULP_RS_EXTERNAL_INPUTS, *step.PULP_RS_TEST_TIME_INPUTS):
            with self.subTest(path=path):
                plan = self.plan([path], selection("focused", ["unit-a"]))
                self.assertEqual(sorted(plan["merge_only"]), self.PULP_RS_TESTS)
                count = len(self.PULP_RS_TESTS)
                self.assertEqual(sorted(plan["tests"][:count]), self.PULP_RS_TESTS)
                # A diff of skills or Markdown alone is never projected.
                projected = [] if step.is_non_test_path(path) else ["unit-a"]
                self.assertEqual(plan["tests"][count:], projected)

    def test_the_pulp_rs_family_names_the_tests_the_crate_registers(self) -> None:
        # Every ctest that runs cargo or a crate test script must match, so a
        # new or renamed one cannot drop out silently. The crate's
        # Python-driven checks of tools/scripts reach a PR head through their
        # declared script inputs instead.
        text = (REPO / "experimental/pulp-rs/CMakeLists.txt").read_text(encoding="utf-8")
        blocks = [b.split(None, 1) for b in text.split("add_test(NAME")[1:]]
        crate = [name for name, body in blocks
                 if "CARGO_EXECUTABLE" in body.split("set_tests_properties")[0]
                 or "CMAKE_CURRENT_SOURCE_DIR}/tests/" in body.split("set_tests_properties")[0]]
        test_re = next(t for f, _, t in step.PATH_FAMILIES if f == "pulp-rs-cargo")
        self.assertGreaterEqual(len(crate), 6)
        self.assertEqual([n for n in crate if not test_re.search(n)], [])
        self.assertTrue(set(self.PULP_RS_TESTS) <= set(crate))

    def test_control_non_pulp_rs_paths_do_not_run_the_cargo_tests(self) -> None:
        for path in ("tools/cli/src/main.cpp", "experimental/other/src/main.rs",
                     "experimental/pulp-rs/README.md", "experimental/pulp-rs/UPSTREAM_SYNC.md",
                     "docs/reference/pulp-rs/cli.rs", "tools/packages/other.json",
                     ".agents/skills/trace-sql/other.sql"):
            with self.subTest(path=path):
                plan = self.plan([path], selection("focused", ["unit-a"]))
                self.assertNotIn("pulp-rust-cli-cargo-tests", plan["tests"])
                self.assertNotIn("pulp-rs-cargo", plan["families"])

    def test_no_editor_fixture_reaches_its_artifact_probe(self) -> None:
        plan = self.plan(["test/fixtures/no_editor_link_floor/scan_no_editor_link_floor.cmake"],
                         selection("all", []))
        self.assertIn("no-editor-link-floor", plan["families"])

    def test_p0_2_replay_set_selects_each_merge_group_only_check(self) -> None:
        cases = {
            # #10053(a): the scanner is in the fixture tree, so the family rule
            # reaches the platform link-floor artifact probe.
            "10053a": (["test/fixtures/no_editor_link_floor/scan_no_editor_link_floor.cmake"],
                        "no-editor-plugin-link-floor-artifacts"),
            # #8926 and #9015: the wide tier walks every tools/scripts file;
            # its directory declaration is generated into the input manifest.
            "8926": (["tools/scripts/test_sdk_development_provenance.py"],
                      "wide-non-native-selftest"),
            "9015": (["tools/scripts/gate_python_imports_check.py"],
                      "wide-non-native-selftest"),
            # #9177: the compatibility baseline declares its fixture directory.
            "9177": (["test/fixtures/sample-region-compat/expected/abi.txt"],
                      "sample-region-compat-baseline"),
            # An import-validation-only change: the undefined-name scan declares
            # the directory it scans, so the pull-request head runs it.
            "import-validation": (["tools/import-validation/importer_differential/core.py"],
                                  "import-validation-undefined-names"),
        }
        for case, (paths, expected) in cases.items():
            with self.subTest(case=case):
                declared = step.script_input_tests(paths, REPO)
                families = step.family_tests(paths, sorted(NAMES))
                selected = set(declared)
                selected.update(name for names in families.values() for name in names)
                self.assertIn(expected, selected,
                              f"replay {case} did not select {expected}: {selected}")

    def test_script_tests_are_added_even_for_a_docs_only_diff(self) -> None:
        # A census test parses docs/status: the declared inputs apply where the
        # build projection does not run at all.
        plan = self.plan(["docs/status/consumption-profiles.json"], selection("focused", []),
                         inputs=["unit-a"], scripts=["unit-b"])
        self.assertEqual(sorted(plan["tests"]), ["unit-a", "unit-b"])
        self.assertFalse(plan["_projected"])

    def test_a_too_wide_projection_still_runs_the_tests_the_diff_edits(self) -> None:
        plan = self.plan(["core/x/a.cpp", "test/test_a.cpp"],
                         selection("all", [], "670 affected targets exceed 40% of 774"),
                         own=["unit-a"])
        self.assertEqual(plan["tests"], ["unit-a"])

    def test_control_a_focused_projection_does_not_add_own_tests_twice(self) -> None:
        plan = self.plan(["test/test_a.cpp"], selection("focused", ["unit-a"]), own=["unit-b"])
        self.assertEqual(plan["tests"], ["unit-a"])

    def test_an_unrelated_tools_change_defers_to_the_merge_queue(self) -> None:
        plan = self.plan(["tools/scripts/unknown_reader.py"], selection("focused", []))
        self.assertEqual(plan["tests"], [])
        self.assertTrue(plan["selection_unknown"])

    def test_sample_region_include_closure_paths_select_the_baseline(self) -> None:
        for path in ("core/host/include/pulp/host/custom_node_type.hpp",
                     "core/host/include/pulp/host/signal_graph.hpp",
                     "test/sample_region_compat/compat_runner.cpp"):
            with self.subTest(path=path):
                plan = self.plan([path], selection("focused", []),
                                 inputs=["sample-region-compat-baseline"])
                self.assertIn("sample-region-compat-baseline", plan["tests"])


    def test_merge_only_checks_run_before_ordinary_affected_tests(self) -> None:
        # The projection's own test and a rebuilt binary come first in selection
        # order; the declared-input and path-family checks must still lead the
        # run list, so a budget that fits only them still runs them.
        plan = self.plan(["tools/cmake/PulpPlugin.cmake", "core/x/a.cpp"],
                         selection("focused", ["unit-a"]), rebuilt=["unit-b"],
                         inputs=["sample-region-compat-baseline"])
        merge_only = ["sample-region-compat-baseline", "cmake-install-layout",
                      "cmake-ios-auv3-control-shipping", "cmake-sdk-smoke"]
        self.assertEqual(sorted(plan["merge_only"]), sorted(merge_only))
        self.assertEqual(sorted(plan["tests"][:len(merge_only)]), sorted(merge_only))
        self.assertEqual(sorted(plan["tests"][len(merge_only):]), ["unit-a", "unit-b"])
        self.assertEqual(plan["priority_tests"], plan["tests"][:len(merge_only)])

    def test_priority_count_requires_an_intact_prefix(self) -> None:
        priority = ["sample-region-compat-baseline", "cmake-install-layout"]
        plan = {"priority_tests": priority, "merge_only": []}
        self.assertEqual(step.priority_count(plan, priority + ["ordinary-a"]), 2)
        self.assertEqual(step.priority_count(plan, ["ordinary-a"] + priority), 0)

    def test_priority_count_filters_passed_priority_tests_after_admission(self) -> None:
        plan = {"priority_tests": ["p1", "p2"], "merge_only": []}
        self.assertEqual(step.priority_count(plan, ["p2", "ordinary-a"]), 1)

    def test_a_registration_the_diff_adds_is_a_merge_only_check(self) -> None:
        # A brand-new test has no declared inputs yet; its registration is the
        # only edge that reaches it.
        plan = self.plan(["core/x/a.cpp"], selection("focused", ["unit-a"]),
                         registered=["other"])
        self.assertEqual(plan["merge_only"], ["other"])
        self.assertEqual(plan["tests"][0], "other")

    def test_the_diffs_own_tests_run_right_after_the_merge_only_checks(self) -> None:
        # A rebuilt binary is collected before the own tests; the plan moves the
        # tests built from the edited sources ahead of it.
        plan = self.plan(["core/x/a.cpp", "test/test_a.cpp"],
                         selection("all", [], "too wide"), rebuilt=["unit-b"],
                         own=["unit-a"], inputs=["sample-region-compat-baseline"])
        self.assertEqual(plan["tests"], ["sample-region-compat-baseline", "unit-a", "unit-b"])

    def test_edited_cases_run_after_merge_only_checks_and_before_the_projection(self) -> None:
        # A header edit can make the projection select thousands of tests; the
        # cases the diff itself writes must not depend on the budget reaching
        # them in projection order.
        plan = self.plan(["core/x/a.hpp", "test/test_a.cpp"],
                         selection("focused", ["unit-a", "other", "unit-b"]),
                         inputs=["sample-region-compat-baseline"], cases=["unit-b"])
        self.assertEqual(plan["tests"],
                         ["sample-region-compat-baseline", "unit-b", "unit-a", "other"])
        self.assertEqual(plan["edited_cases"], 1)
        self.assertEqual(plan["priority_tests"],
                         ["sample-region-compat-baseline", "unit-b"])

    def test_control_a_plan_without_merge_only_checks_keeps_its_order(self) -> None:
        plan = self.plan(["core/x/a.cpp"], selection("focused", ["unit-a"]), rebuilt=["unit-b"])
        self.assertEqual(plan["merge_only"], [])
        self.assertEqual(plan["tests"], ["unit-b", "unit-a"])

    def test_budget_skips_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            with mock.patch.object(step.time, "monotonic", side_effect=[0.0, 2.0, 2.0]):
                result = step.run_budgeted(Path("/build"), ["unit-a"], 1.0, 1, "", root, 1)
        self.assertEqual(result["skipped"], ["unit-a"])

    def test_rebuilt_binary_tests_are_added_even_without_source_projection(self) -> None:
        plan = self.plan(["core/other.cpp"], selection("focused", []),
                         rebuilt=["pulp-test-cli-migration-index"])
        self.assertEqual(plan["tests"], ["pulp-test-cli-migration-index"])

    def test_docs_only_diff_does_not_add_warm_build_rebuilt_tests(self) -> None:
        plan = self.plan(["docs/a.md"], selection("focused", []),
                         rebuilt=["pulp-test-cli-migration-index"])
        self.assertEqual(plan["tests"], [])


MANIFEST = """\
add_executable(pulp-probe probe.cpp)
foreach(key sha dir)
    get_target_property(_provider_id_${key} pulp-lib "PROVIDER_${key}")
endforeach()
target_compile_definitions(pulp-probe PRIVATE
    SHA="${_provider_id_sha}")
add_test(NAME probe-run COMMAND pulp-probe)
# a comment that names nothing
add_test(NAME unrelated COMMAND other)
set_tests_properties(unrelated PROPERTIES TIMEOUT 5)
if(_arm_only)
    add_test(NAME arm-control COMMAND pulp-probe --arm)
endif()
"""


class PulpRsEmbeddedInputTests(unittest.TestCase):
    """Files the crate compiles in from outside experimental/pulp-rs.

    include_str!/include_bytes! targets and the build script's
    cargo:rerun-if-changed inputs become part of the binaries the cargo tests
    run, so an edit to one must select them too.
    """

    CRATE = "experimental/pulp-rs"
    MACRO = re.compile(r"\binclude_(?:str|bytes)!\s*\(")
    LITERAL = re.compile(r"\binclude_(?:str|bytes)!\s*\(\s*\"([^\"]+)\"\s*[,)]")
    # build.rs paths resolve against CARGO_MANIFEST_DIR, the crate root.
    BUILD_SCRIPT = f"{CRATE}/build.rs"
    RERUN = re.compile(r"cargo:rerun-if-changed=([^\"]*)\"\s*(?:,\s*(\w+))?")
    BINDING = re.compile(r"\blet\s+(\w+)\s*=\s*\w+\s*\.join\(\s*\"([^\"]+)\"\s*\)\s*;")
    # Repo-root reads in the crate's tests: `repo_root()` chains, a
    # CARGO_MANIFEST_DIR join of "../.." then a literal or a `const` path, and
    # a single "../../<path>" join literal.
    ROOT_CHAIN = re.compile(r"repo_root\(\)((?:\s*\.join\(\s*\"[^\"]+\"\s*\))+)")
    UPWARD_JOIN = re.compile(r"\.join\(\s*\"\.\./\.\./([^\"]+)\"\s*\)")
    UPWARD_THEN = re.compile(r"\.join\(\s*\"\.\./\.\.\"\s*\)\s*\.join\(\s*([\w:]+|\"[^\"]+\")\s*\)")
    CONST = re.compile(r"\bconst\s+(\w+)\s*:\s*&str\s*=\s*\"([^\"]+)\"")
    JOIN_ARG = re.compile(r"\.join\(\s*\"([^\"]+)\"\s*\)")

    def crate_sources(self) -> dict[str, str]:
        root = REPO / self.CRATE
        return {f.relative_to(REPO).as_posix(): f.read_text(encoding="utf-8")
                for f in sorted(root.rglob("*.rs")) if "target" not in f.relative_to(root).parts}

    def external_inputs(self, sources: dict[str, str]) -> set[str]:
        found: set[str] = set()
        for rel, text in sources.items():
            # A computed path (concat!, env!) cannot be checked statically.
            self.assertEqual(len(self.MACRO.findall(text)), len(self.LITERAL.findall(text)),
                             f"{rel}: an include_str!/include_bytes! without a literal path")
            literals = [os.path.join(os.path.dirname(rel), lit) for lit in self.LITERAL.findall(text)]
            if rel == self.BUILD_SCRIPT:
                literals += self.build_script_inputs(text)
            for literal in literals:
                path = os.path.normpath(literal)
                if not path.startswith(self.CRATE + "/"):
                    found.add(path.replace(os.sep, "/"))
        return found

    def build_script_inputs(self, text: str) -> list[str]:
        """The crate-root-relative paths build.rs watches.

        A watched path is either literal or interpolated from a variable bound
        by `let <var> = <dir>.join("<literal>");`. Any other interpolation is a
        computed path this read cannot resolve, and fails."""
        bound = dict(self.BINDING.findall(text))
        paths = []
        for watched, var in self.RERUN.findall(text):
            if "{" not in watched:
                paths.append(watched)
                continue
            name = var or watched.strip("{}")
            self.assertIn(name, bound, f"build.rs watches {watched!r} from {name!r}, "
                                       "which is not bound to a .join(\"<literal>\")")
            paths.append(bound[name])
        return [os.path.join(self.CRATE, p) for p in paths]

    def repo_root_reads(self, sources: dict[str, str]) -> set[str]:
        """Repo-relative paths the crate's code joins under the repo root."""
        consts = {name: value for text in sources.values() for name, value in self.CONST.findall(text)}
        found: set[str] = set()
        for text in sources.values():
            for chain in self.ROOT_CHAIN.findall(text):
                found.add("/".join(self.JOIN_ARG.findall(chain)))
            found.update(self.UPWARD_JOIN.findall(text))
            for arg in self.UPWARD_THEN.findall(text):
                literal = arg.strip('"') if arg.startswith('"') else consts.get(arg.split("::")[-1])
                self.assertIsNotNone(literal, f"a repo-root join of {arg!r} cannot be resolved")
                found.add(literal)
        return {os.path.normpath(p).replace(os.sep, "/") for p in found}

    @staticmethod
    def listed(path: str) -> bool:
        return any(path == entry or (entry.endswith("/") and (path + "/").startswith(entry))
                   for entry in step.PULP_RS_EXTERNAL_INPUTS + step.PULP_RS_TEST_TIME_INPUTS)

    def test_the_build_script_matrix_is_found(self) -> None:
        self.assertIn("tools/scripts/release_product_matrix.json",
                      self.external_inputs(self.crate_sources()))

    def test_every_external_embedded_file_selects_the_family(self) -> None:
        found = self.external_inputs(self.crate_sources())
        self.assertEqual(found, set(step.PULP_RS_EXTERNAL_INPUTS))
        for path in found:
            self.assertTrue((REPO / path).is_file(), path)
            self.assertIn("pulp-rs-cargo", step.family_tests([path], ["pulp-rust-cli-cargo-tests"]))

    def test_planted_new_embedded_file_is_detected(self) -> None:
        # Negative control: a new embed outside the crate must not pass unseen.
        sources = self.crate_sources()
        sources[f"{self.CRATE}/src/planted.rs"] = (
            'const X: &str = include_str!("../../../tools/scripts/planted.json");\n')
        found = self.external_inputs(sources)
        self.assertNotEqual(found, set(step.PULP_RS_EXTERNAL_INPUTS))
        self.assertIn("tools/scripts/planted.json", found)
        self.assertNotIn("pulp-rs-cargo", step.family_tests(["tools/scripts/planted.json"],
                                                            ["pulp-rust-cli-cargo-tests"]))

    def test_planted_new_build_script_input_is_detected(self) -> None:
        # Negative control: a new file build.rs reads with std::fs and watches.
        sources = self.crate_sources()
        sources[self.BUILD_SCRIPT] += (
            'fn planted(m: &std::path::Path) {\n'
            '    let p = m.join("../../tools/scripts/planted_build.json");\n'
            '    println!("cargo:rerun-if-changed={}", p.display());\n}\n')
        found = self.external_inputs(sources)
        self.assertIn("tools/scripts/planted_build.json", found)
        self.assertNotEqual(found, set(step.PULP_RS_EXTERNAL_INPUTS))

    def test_the_test_time_inputs_exist_and_select_the_family(self) -> None:
        for path in step.PULP_RS_TEST_TIME_INPUTS:
            with self.subTest(path=path):
                exists = (REPO / path).is_dir() if path.endswith("/") else (REPO / path).is_file()
                self.assertTrue(exists, path)
                probe = path + "x.bin" if path.endswith("/") else path
                self.assertIn("pulp-rs-cargo",
                              step.family_tests([probe], ["pulp-rust-cli-cargo-tests"]))

    def test_every_repo_root_read_is_a_listed_input(self) -> None:
        reads = self.repo_root_reads(self.crate_sources())
        # Positive control: the reads this check exists for are found at all.
        for expected in ("tools/ci/record_build_metric.sh",
                         "tools/packages/chrome-for-testing-verification.md",
                         "tools/packages/packages.lock.schema.json"):
            self.assertIn(expected, reads)
        self.assertEqual(sorted(r for r in reads if not self.listed(r)), [])

    def test_every_test_time_input_is_still_read(self) -> None:
        # A stale entry selects the crate's tests for an edit nothing reads.
        reads = self.repo_root_reads(self.crate_sources())
        for entry in step.PULP_RS_TEST_TIME_INPUTS:
            with self.subTest(entry=entry):
                self.assertTrue(any(r == entry or (r + "/").startswith(entry) for r in reads),
                                f"{entry} is listed but no crate source reads it")

    def test_planted_new_repo_root_read_is_detected(self) -> None:
        sources = self.crate_sources()
        sources[f"{self.CRATE}/tests/planted.rs"] = (
            'fn f() { let _ = repo_root().join("tools").join("planted.json"); }\n'
            'const P: &str = "tools/ci/planted.sh";\n'
            'fn g() { let _ = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..").join(P); }\n')
        reads = self.repo_root_reads(sources)
        self.assertIn("tools/planted.json", reads)
        self.assertIn("tools/ci/planted.sh", reads)
        self.assertFalse(self.listed("tools/planted.json"))

    def test_build_script_watch_without_a_literal_join_fails(self) -> None:
        sources = self.crate_sources()
        sources[self.BUILD_SCRIPT] += (
            'fn planted(m: &std::path::Path) {\n'
            '    let p = m.join(std::env::var("X").unwrap());\n'
            '    println!("cargo:rerun-if-changed={}", p.display());\n}\n')
        with self.assertRaises(AssertionError):
            self.external_inputs(sources)


class CommandReferenceTests(unittest.TestCase):
    """Direct edges from a test's command to a file the diff edits."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        (self.root / "test/cmake").mkdir(parents=True)
        (self.root / "tools/cmake").mkdir(parents=True)
        self.smoke = self.root / "test/cmake/test_simd.cmake"
        self.smoke.write_text('include("${CMAKE_CURRENT_LIST_DIR}/../../tools/cmake/PulpSimdSupport.cmake")\n',
                              encoding="utf-8")
        cmake = "/usr/bin/cmake"
        self.entries = step.inventory.projection_ctest_entries([
            {"name": "simd-smoke", "command": [cmake, "-P", str(self.smoke)]},
            {"name": "guard-define", "command": [
                cmake, f"-DGUARD={self.root}/tools/cmake/CheckGuard.cmake",
                "-P", str(self.root / "test/cmake/run.cmake")]},
            {"name": "unrelated", "command": [cmake, "-P", str(self.root / "test/cmake/other.cmake")]},
        ])

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def select(self, paths: list[str]) -> list[str]:
        with mock.patch.object(step.inventory, "load_projection_ctest_entries",
                               return_value=self.entries):
            return step.command_reference_tests(Path("/b"), paths, self.root)

    def test_a_module_a_cmake_script_includes_selects_the_script_test(self) -> None:
        self.assertEqual(self.select(["tools/cmake/PulpSimdSupport.cmake"]), ["simd-smoke"])

    def test_a_file_passed_as_a_define_selects_its_test(self) -> None:
        self.assertEqual(self.select(["tools/cmake/CheckGuard.cmake"]), ["guard-define"])

    def test_control_an_unrelated_module_selects_nothing(self) -> None:
        self.assertEqual(self.select(["tools/cmake/PulpOther.cmake"]), [])
        self.assertEqual(self.select(["core/runtime/src/log.cpp"]), [])

    def test_selected_references_run_first_as_merge_only_checks(self) -> None:
        plan = SelectionTests.plan(SelectionTests(), ["tools/cmake/PulpSimdSupport.cmake"],
                                   selection("all", []), referenced=["unit-b"])
        self.assertIn("unit-b", plan["merge_only"])
        self.assertIn("unit-b", plan["tests"][:len(plan["merge_only"])])


class FamilyMessageTests(unittest.TestCase):
    def test_an_unconfigured_component_is_named_not_a_rename(self) -> None:
        message = step.empty_family_message("pulp-rs-cargo")
        self.assertIn("pulp-rs is not configured on this lane", message)
        self.assertNotIn("renamed", message)

    def test_other_required_families_still_point_at_a_rename(self) -> None:
        self.assertIn("renamed", step.empty_family_message("runtime-sync-hammers"))

    def test_the_no_editor_fixture_reaches_its_runtime_pattern_selftest(self) -> None:
        tests = step.family_tests(["test/fixtures/no_editor_link_floor/no_editor_runtime_deps.cmake"],
                                  ["no-editor-link-floor-runtime-pattern",
                                   "no-editor-plugin-link-floor-artifacts", "other"])
        self.assertEqual(sorted(tests["no-editor-link-floor"]),
                         ["no-editor-link-floor-runtime-pattern",
                          "no-editor-plugin-link-floor-artifacts"])


class RequiredFamilyTests(unittest.TestCase):
    """The required families against the real test sources, not a fixture."""

    SOURCES = ("test/test_sync_race_hammer.cpp", "test/test_buffer_ops.cpp",
               "test/test_meter_source.cpp")

    def real_case_names(self, rename: tuple[str, str] | None = None) -> list[str]:
        names = []
        for rel in self.SOURCES:
            text = (REPO / rel).read_text(encoding="utf-8")
            if rename:
                text = text.replace(*rename)
            names.extend(name for _line, name in step.catch_case_names(text))
        # The Rust CLI's tests are CMake add_test registrations, not Catch2 cases.
        cmake = (REPO / "experimental/pulp-rs/CMakeLists.txt").read_text(encoding="utf-8")
        if rename:
            cmake = cmake.replace(*rename)
        names.extend(re.findall(r"add_test\(NAME\s+(\S+)", cmake))
        return names

    def resolve(self, names: list[str]) -> dict[str, list[str]]:
        paths = {"runtime-sync-hammers": "core/runtime/include/pulp/runtime/seqlock.hpp",
                 "audio-buffer-ops": "core/audio/include/pulp/audio/buffer_ops.hpp",
                 "pulp-rs-cargo": "experimental/pulp-rs/src/main.rs"}
        out = {}
        for family, path in paths.items():
            out.update({k: v for k, v in step.family_tests([path], names).items()
                        if k == family})
        return out

    def test_every_required_family_resolves_against_the_real_sources(self) -> None:
        resolved = self.resolve(self.real_case_names())
        self.assertEqual(set(resolved), set(step.REQUIRED_FAMILIES))
        self.assertEqual(step.empty_required_families(resolved), [])
        hammers = resolved["runtime-sync-hammers"]
        for primitive in ("TripleBuffer", "SeqLock", "SpscQueue"):
            self.assertTrue(any(h.startswith(primitive) for h in hammers), (primitive, hammers))
        self.assertGreaterEqual(len(resolved["audio-buffer-ops"]), 1)
        self.assertTrue({"pulp-rust-cli-cargo-tests", "pulp-rust-gpu-trace-analysis-unit",
                         "pulp-rust-stale-cli-guard"} <= set(resolved["pulp-rs-cargo"]))

    def test_planted_rename_of_the_pulp_rs_tests_is_detected(self) -> None:
        resolved = self.resolve(self.real_case_names(rename=("pulp-rust-", "pulp-rs-")))
        self.assertEqual(step.empty_required_families(resolved), ["pulp-rs-cargo"])

    def test_planted_rename_of_the_hammers_is_detected(self) -> None:
        # Negative control: rename every hammer case the way a refactor might.
        resolved = self.resolve(self.real_case_names(rename=(" hammer", " stress run")))
        self.assertEqual(resolved["runtime-sync-hammers"], [])
        self.assertEqual(step.empty_required_families(resolved), ["runtime-sync-hammers"])

    def test_planted_rename_of_the_buffer_ops_cases_is_detected(self) -> None:
        resolved = self.resolve(self.real_case_names(rename=('"buffer_ops', '"bufferops')))
        self.assertEqual(step.empty_required_families(resolved), ["audio-buffer-ops"])

    def test_select_reports_an_empty_required_family(self) -> None:
        names = {"unit-a": set()}
        with mock.patch.object(step, "project", return_value=selection("focused", ["unit-a"])), \
                mock.patch.object(step, "script_reference_tests", return_value=[]), \
                mock.patch.object(step, "script_input_tests", return_value=[]), \
                mock.patch.object(step, "own_tests", return_value=[]), \
                mock.patch.object(step, "rebuilt_binary_tests", return_value=[]), \
                mock.patch.object(step, "registration_tests", return_value=[]), \
                mock.patch.object(step, "edited_case_tests", return_value=[]):
            plan = step.select(Path("/b"), ["core/runtime/include/pulp/runtime/seqlock.hpp"],
                               names)
        self.assertEqual(plan["empty_required_families"], ["runtime-sync-hammers"])


class EditedCaseTests(unittest.TestCase):
    SOURCE = (
        '#include <catch2/catch_test_macros.hpp>\n'   # 1
        '\n'                                         # 2
        'TEST_CASE("first case", "[x]") {\n'         # 3
        '    REQUIRE(true);\n'                       # 4
        '}\n'                                        # 5
        '\n'                                         # 6
        'TEST_CASE("second \\"quoted\\" case",\n'  # 7
        '          "[x]") {\n'                       # 8
        '    REQUIRE(1 == 1);\n'                     # 9
        '}\n'                                        # 10
        '\n'                                         # 11
        'TEMPLATE_TEST_CASE("templated", "[x]", int, float) {\n'  # 12
        '    REQUIRE(TestType{} == TestType{});\n'   # 13
        '}\n'                                        # 14
        '\n'                                         # 15
        'TEST_CASE_METHOD(audio::Fixture, "fixture case", "[x]") {\n'  # 16
        '    REQUIRE(ready());\n'                     # 17
        '}\n'                                        # 18
    )
    # catch_discover_tests registers the unescaped literal, and each template
    # instantiation as "name - Type".
    NAMES = {"first case": set(), 'second "quoted" case': set(),
             'gain: second "quoted" case': set(), "templated - int": set(),
             "templated - float": set(), "fixture case": set(), "unrelated": set()}

    def cases(self, rel: str, touched: set[int]) -> list[str]:
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            (root / "test").mkdir()
            (root / "test" / "test_x.cpp").write_text(self.SOURCE, encoding="utf-8")
            return step.edited_case_tests([rel], self.NAMES, {rel: (touched, [])}, root)

    def test_a_touched_line_selects_the_case_that_contains_it(self) -> None:
        self.assertEqual(self.cases("test/test_x.cpp", {9}),
                         ['gain: second "quoted" case', 'second "quoted" case'])

    def test_a_template_case_selects_every_instantiation(self) -> None:
        self.assertEqual(self.cases("test/test_x.cpp", {13}),
                         ["templated - float", "templated - int"])

    def test_a_namespaced_fixture_case_owns_its_own_lines(self) -> None:
        self.assertEqual(self.cases("test/test_x.cpp", {17}), ["fixture case"])

    def test_a_touched_case_header_selects_that_case(self) -> None:
        self.assertEqual(self.cases("test/test_x.cpp", {3}), ["first case"])

    def test_control_lines_before_the_first_case_select_nothing(self) -> None:
        self.assertEqual(self.cases("test/test_x.cpp", {1, 2}), [])

    def test_control_a_non_test_path_selects_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            (root / "core").mkdir()
            (root / "core" / "x.cpp").write_text(self.SOURCE, encoding="utf-8")
            self.assertEqual(step.edited_case_tests(
                ["core/x.cpp"], self.NAMES, {"core/x.cpp": ({3, 9}, [])}, root), [])

    def test_control_no_line_changes_selects_nothing(self) -> None:
        self.assertEqual(step.edited_case_tests(["test/test_x.cpp"], self.NAMES, None), [])


class RegistrationImpactTests(unittest.TestCase):
    def reach(self, touched: set[int], removed: list[str] = ()) -> impact.Impact:
        return impact.impact(MANIFEST, touched, removed)

    def test_an_edited_add_test_reaches_that_test_only(self) -> None:
        self.assertEqual(self.reach({7}).tests, {"probe-run"})

    def test_an_edited_properties_call_reaches_its_tests(self) -> None:
        self.assertEqual(self.reach({10}).tests, {"unrelated"})

    def test_a_templated_variable_write_reaches_the_target_that_reads_it(self) -> None:
        # The loop body writes _provider_id_${key}; the probe's definitions read it.
        reached = self.reach({3})
        self.assertIn("pulp-probe", reached.targets)
        self.assertNotIn("unrelated", reached.tests)

    def test_a_removed_variable_write_reaches_the_block_it_conditions(self) -> None:
        # Only the comment line is touched; the removed write is the edge.
        reached = self.reach({8}, removed=["set(_arm_only TRUE)"])
        self.assertEqual(reached.tests, {"arm-control"})

    def test_an_edited_block_header_reaches_the_block(self) -> None:
        self.assertIn("arm-control", self.reach({11}).tests)

    def test_control_an_edited_comment_reaches_nothing(self) -> None:
        reached = self.reach({8})
        self.assertEqual((reached.tests, reached.targets), (set(), set()))

    def test_control_a_parenthesis_in_a_quoted_argument_does_not_end_the_call(self) -> None:
        text = 'add_test(NAME q COMMAND x ")"\n    --flag)\nadd_test(NAME r COMMAND y)\n'
        self.assertEqual(impact.impact(text, {2}).tests, {"q"})


class ChangedLinesTests(unittest.TestCase):
    def test_hunks_give_head_lines_and_removed_text(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            git = lambda *a: subprocess.run(["git", "-C", tmp, *a], check=True,  # noqa: E731
                                            capture_output=True, text=True).stdout.strip()
            git("init", "-q")
            (repo / "t.cmake").write_text("a\nb\nc\nd\n")
            git("add", "t.cmake")
            git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "base")
            base = git("rev-parse", "HEAD")
            (repo / "t.cmake").write_text("a\nB\nd\n")
            git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qam", "head")
            touched, removed = step.changed_lines(base, "HEAD", ["t.cmake"], repo)["t.cmake"]
        self.assertEqual((touched, removed), ({2}, ["b", "c"]))


class DirectEdgeTests(unittest.TestCase):
    VELLUM_INPUTS = {
        "vellum-suite-lane-selftest": (
            "test/vellum-suite-lane/manifest.json",
            "integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake",
        ),
        "vellum-version-gate": (
            "pulp.lock",
            "tools/cli/cmake/PulpCliVellumPin.cmake",
            "setup.sh",
            "README.md",
            "tools/templates/effect/CMakeLists.txt.template",
            "docs/guides/local-ci.md",
            ".agents/skills/ci/SKILL.md",
        ),
    }

    def assert_vellum_input_selected(self, path: str, expected: str, build: Path,
                                     root: Path) -> None:
        plan = step.select(build, [path], {expected: {"tools", "selftest"}}, root=root)
        self.assertIn(expected, plan["tests"])
        self.assertIn(expected, plan["merge_only"])

    def test_vellum_inputs_run_their_checks_on_the_pr_head(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            for name, paths in self.VELLUM_INPUTS.items():
                for path in paths:
                    with self.subTest(path=path, test=name):
                        self.assert_vellum_input_selected(path, name, Path(tmp), REPO)

    def test_vellum_input_rule_removal_breaks_the_selection(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, paths in self.VELLUM_INPUTS.items():
                path = paths[0]
                with self.subTest(path=path, test=name):
                    self.assert_vellum_input_selected(path, name, root, root)
                    with mock.patch.dict(step.SCRIPT_INPUT_RULES, clear=True):
                        with self.assertRaises(AssertionError):
                            self.assert_vellum_input_selected(path, name, root, root)

    def test_vellum_version_scan_exclusions_do_not_select_the_gate(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            for path in ("docs/reports/vellum.md", "external/vendor/Vellum.cmake",
                         "test/vellum-suite-lane/manifest.json"):
                with self.subTest(path=path):
                    plan = step.select(Path(tmp), [path], {"vellum-version-gate": set()}, root=REPO)
                    self.assertEqual(plan["tests"], [])

    def test_declared_script_inputs_match_files_and_directories(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            import script_inputs_store
            script_inputs_store.write_path(root / step.SCRIPT_INPUTS_LIST, {"tests": {
                "census": {"inputs": ["docs/status/", "x.json"]}, "other": {"inputs": ["y.json"]}}})
            self.assertEqual(step.script_input_tests(["docs/status/a.yaml"], root), ["census"])
            self.assertEqual(step.script_input_tests(["docs/statusx"], root), [])
            # A revision older than the fragments holds the single file; it still reads.
            legacy = Path(tmp) / "legacy"
            (legacy / "test").mkdir(parents=True)
            (legacy / script_inputs_store.LEGACY_LIST).write_text(
                '{"tests": {"census": {"inputs": ["docs/status/"]}}}', encoding="utf-8")
            self.assertEqual(step.script_input_tests(["docs/status/a.yaml"], legacy), ["census"])

    def test_rebuilt_binary_output_reaches_its_registered_test(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "build"
            build.mkdir()
            (build / ".ninja_log").write_text(
                "# ninja log v5\n0\t12\t0\tbin/pulp-test-cli-migration-index\t1\n",
                encoding="utf-8")
            (build / ".pulp-build-start").write_text("start\n", encoding="utf-8")
            output = build / "bin/pulp-test-cli-migration-index"
            output.parent.mkdir()
            output.write_text("binary\n", encoding="utf-8")
            model = step.inventory.CodeModel(
                targets={"pulp-test-cli-migration-index": step.inventory.Target(
                    "pulp-test-cli-migration-index", "EXECUTABLE", "", "",
                    ["test/migration.cpp"], artifacts=[str(build / "bin/pulp-test-cli-migration-index")])},
                source_root=str(REPO), build_root=str(build))
            entries = [step.inventory.CTestEntry(
                "migration-round-trip", [str(build / "bin/pulp-test-cli-migration-index"), "--check"], {})]
            with mock.patch.object(step.inventory, "codemodel_reply_available", return_value=True), \
                    mock.patch.object(step.inventory, "load_codemodel_targets", return_value=model), \
                    mock.patch.object(step.inventory, "load_projection_ctest_entries", return_value=entries):
                    self.assertEqual(step.rebuilt_binary_tests(build), ["migration-round-trip"])

    def test_rebuilt_binary_from_a_previous_warm_build_is_not_claimed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "build"
            (build / "bin").mkdir(parents=True)
            (build / ".ninja_log").write_text(
                "# ninja log v5\n0\t12\t0\tbin/pulp-test-cli-migration-index\t1\n",
                encoding="utf-8")
            output = build / "bin/pulp-test-cli-migration-index"
            output.write_text("old\n", encoding="utf-8")
            marker = build / ".pulp-build-start"
            marker.write_text("start\n", encoding="utf-8")
            os.utime(marker, (output.stat().st_mtime + 10, output.stat().st_mtime + 10))
            with mock.patch.object(step.inventory, "codemodel_reply_available", return_value=True):
                self.assertEqual(step.rebuilt_binary_tests(build), [])

    def _rebuilt_fixture(self, build: Path, count: int):
        """A build whose last Ninja invocation rebuilt ``count`` test executables."""
        (build / "bin").mkdir(parents=True)
        marker = build / ".pulp-build-start"
        marker.write_text("start\n", encoding="utf-8")
        before = marker.stat().st_mtime - 100
        os.utime(marker, (before, before))
        names = [f"pulp-test-{i}" for i in range(count)]
        log = "# ninja log v5\n" + "".join(
            f"0\t{i + 1}\t0\tbin/{name}\t{i}\n" for i, name in enumerate(names))
        (build / ".ninja_log").write_text(log, encoding="utf-8")
        T = step.inventory.Target
        targets = {}
        entries = []
        for name in names:
            out = build / "bin" / name
            out.write_text("binary\n", encoding="utf-8")
            targets[name] = T(name, "EXECUTABLE", "", "", [f"test/{name}.cpp"],
                              artifacts=[str(out)])
            entries.append(step.inventory.CTestEntry(f"{name}-run", [str(out)], {}))
        model = step.inventory.CodeModel(targets=targets, source_root=str(REPO),
                                         build_root=str(build))
        return names, mock.patch.multiple(
            step.inventory,
            codemodel_reply_available=mock.DEFAULT, load_codemodel_targets=mock.DEFAULT,
            load_projection_ctest_entries=mock.DEFAULT), model, entries

    def _rebuilt(self, count: int, *, regenerate: str | None = None) -> tuple[list[str], list[str]]:
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "build"
            _, patcher, model, entries = self._rebuilt_fixture(build, count)
            if regenerate:
                (build / regenerate).write_text("regenerated\n", encoding="utf-8")
            why: list[str] = []
            with patcher as mocks:
                mocks["codemodel_reply_available"].return_value = True
                mocks["load_codemodel_targets"].return_value = model
                mocks["load_projection_ctest_entries"].return_value = entries
                return step.rebuilt_binary_tests(build, why), why

    def test_a_narrow_rebuilt_set_is_selected(self) -> None:
        # Control for the cap: up to REBUILT_EXECUTABLE_CAP rebuilt
        # executables still reach their tests.
        tests, why = self._rebuilt(step.REBUILT_EXECUTABLE_CAP)
        self.assertEqual(len(tests), step.REBUILT_EXECUTABLE_CAP)
        self.assertEqual(why, [])

    def test_a_directory_wide_rebuild_adds_nothing(self) -> None:
        # A cold, reconfigured or stale warm directory rebuilds every test
        # executable; the diff reached none of that, so none is selected.
        tests, why = self._rebuilt(40)
        self.assertEqual(tests, [])
        self.assertIn("40 rebuilt executable(s) ignored", why[0])

    def test_a_regenerated_build_system_adds_nothing(self) -> None:
        for name in ("build.ninja", "CMakeCache.txt"):
            with self.subTest(regenerated=name):
                tests, why = self._rebuilt(2, regenerate=name)
                self.assertEqual(tests, [])
                self.assertIn(f"{name} was regenerated", why[0])

    def test_select_keeps_only_the_projection_when_the_rebuild_is_wide(self) -> None:
        # End to end through select(): the last invocation rebuilt every
        # executable, the diff projects onto one test, and only that runs.
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "build"
            names, patcher, model, entries = self._rebuilt_fixture(build, 40)
            all_names = {**NAMES, **{e.name: set() for e in entries}}
            with patcher as mocks, \
                    mock.patch.object(step, "project", return_value=selection("focused", ["unit-a"])), \
                    mock.patch.object(step, "script_reference_tests", return_value=[]), \
                    mock.patch.object(step, "script_input_tests", return_value=[]), \
                    mock.patch.object(step, "registration_tests", return_value=[]):
                mocks["codemodel_reply_available"].return_value = True
                mocks["load_codemodel_targets"].return_value = model
                mocks["load_projection_ctest_entries"].return_value = entries
                plan = step.select(build, ["core/a.cpp"], all_names)
        self.assertEqual(plan["tests"], ["unit-a"])
        self.assertEqual(plan["rebuilt_binaries"], 0)
        self.assertIn("ignored", plan["rebuilt_binaries_ignored"])

    def test_rebuilt_binary_without_a_ninja_log_is_not_claimed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "build"
            build.mkdir()
            with mock.patch.object(step.inventory, "codemodel_reply_available", return_value=True):
                self.assertEqual(step.rebuilt_binary_tests(build), [])

    def model(self) -> step.inventory.CodeModel:
        T = step.inventory.Target
        return step.inventory.CodeModel(
            targets={"pulp-probe": T("pulp-probe", "EXECUTABLE", "", "", ["test/probe.cpp"],
                                     artifacts=["bin/pulp-probe"]),
                     "lib": T("lib", "STATIC_LIBRARY", "", "", ["core/lib.cpp"],
                              artifacts=["lib/liblib.a"])},
            source_root="/s", build_root="/b")

    def entries(self) -> list:
        E = step.inventory.CTestEntry
        return [E("probe-run", ["bin/pulp-probe"], {}), E("other", ["bin/x"], {})]

    def patched(self):
        stack = contextlib.ExitStack()
        stack.enter_context(mock.patch.object(step.inventory, "codemodel_reply_available",
                                              return_value=True))
        stack.enter_context(mock.patch.object(step.inventory, "load_codemodel_targets",
                                              return_value=self.model()))
        stack.enter_context(mock.patch.object(step.inventory, "load_projection_ctest_entries",
                                              return_value=self.entries()))
        return stack

    def test_an_edited_program_source_selects_the_tests_that_run_it(self) -> None:
        with self.patched():
            self.assertEqual(step.own_tests(Path("/b"), REPO, ["test/probe.cpp"]), ["probe-run"])
            self.assertEqual(step.own_tests(Path("/b"), REPO, ["core/lib.cpp"]), [])

    def test_a_registration_edit_reaches_the_tests_that_run_its_target(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "test" / "cmake").mkdir(parents=True)
            (root / "test" / "cmake" / "m.cmake").write_text(MANIFEST)
            with self.patched():
                reached = step.registration_tests(Path("/b"), ["test/cmake/m.cmake"], root,
                                                  {"test/cmake/m.cmake": ({3}, [])})
                untouched = step.registration_tests(Path("/b"), ["test/cmake/m.cmake"], root,
                                                    {"test/cmake/m.cmake": ({8}, [])})
        self.assertIn("probe-run", reached)
        self.assertEqual(untouched, [])

    def test_editing_a_lane_entry_script_reaches_the_lane_contract(self) -> None:
        names = ["source-selftest-lane-contract", "unit-a"]
        # Both entry shapes: a `{repo}/x.py` script and a `-m unittest` module.
        for entry in ("tools/ci/test_pr_head_affected_tests.py",
                      "tools/scripts/test_build_time_report.py"):
            self.assertEqual(step.source_lane_contract_tests([entry], names, REPO),
                             ["source-selftest-lane-contract"], entry)
        self.assertEqual(step.source_lane_contract_tests(["docs/a.md"], names, REPO), [])

    def test_an_unowned_file_is_set_aside_and_the_rest_projected(self) -> None:
        calls: list[list[str]] = []

        def project_affected(model, changed, *rest, hosted):
            self.assertTrue(hosted)
            calls.append(list(changed))
            if "core/new.cpp" in changed:
                return selection("all", [], "source not owned by any configured target: core/new.cpp")
            return selection("focused", ["unit-a"])

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for rel in ("core/new.cpp", "core/lib.cpp"):
                (root / rel).parent.mkdir(parents=True, exist_ok=True)
                (root / rel).write_text("")
            with self.patched(), \
                    mock.patch.object(step.affected_targets, "policy_families", return_value=[]), \
                    mock.patch.object(step.inventory, "header_owners", return_value={}), \
                    mock.patch.object(step.inventory, "project_affected",
                                      side_effect=project_affected):
                chosen = step.project(Path("/b"), root, ["core/new.cpp", "core/lib.cpp"])
        self.assertEqual((chosen.mode, chosen.tests), ("focused", ["unit-a"]))
        self.assertEqual(calls[-1], ["core/lib.cpp"])


class BudgetTests(unittest.TestCase):
    """Batches stop starting once the budget is spent; leftovers are skipped."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        # A ctest stand-in: reads the listed tests and writes a JUnit file in
        # which a test named `bad-*` fails, `skip-*` self-skips, and the rest pass.
        (self.bin / "ctest").write_text(
            "#!/usr/bin/env python3\n"
            "import sys, time\n"
            "a = sys.argv\n"
            "names = open(a[a.index('--tests-from-file') + 1]).read().split()\n"
            "time.sleep(float(__import__('os').environ.get('FAKE_CTEST_SLEEP', '0')))\n"
            "cases = ''.join(f'<testcase name=\"{n}\" time=\"{__import__(\"os\").environ.get(\"FAKE_CTEST_SLEEP\", \"0\")}\" status=\"{\"fail\" if n.startswith(\"bad\") else \"notrun\" if n.startswith(\"skip\") else \"run\"}\">'\n"
            "                + ('<failure message=\"Timeout\"/>' if n.startswith('timeout') else '<failure/>' if n.startswith('bad') else '<skipped/>' if n.startswith('skip') else '') + '</testcase>' for n in names)\n"
            "open(a[a.index('--output-junit') + 1], 'w').write(f'<testsuite>{cases}</testsuite>')\n")
        (self.bin / "ctest").chmod(0o755)
        self.env = mock.patch.dict(os.environ, {"PATH": f"{self.bin}{os.pathsep}{os.environ['PATH']}"})
        self.env.start()

    def tearDown(self) -> None:
        self.env.stop()
        self._tmp.cleanup()

    def test_failures_are_reported_and_passes_counted(self) -> None:
        results = step.run_budgeted(self.tmp, ["a", "bad-b", "c"], 60, 1, "", self.tmp, 2)
        self.assertEqual(results["failed"], ["bad-b"])
        self.assertEqual(results["failure_evidence"]["bad-b"],
                         "ctest reported a failure without detail")
        self.assertEqual(sorted(results["passed"]), ["a", "c"])
        self.assertEqual(results["skipped"], [])

    def test_failure_evidence_uses_the_first_failing_line_from_real_junit(self) -> None:
        junit = self.tmp / "evidence.xml"
        junit.write_text('<testsuite><testcase name="bad"><failure>assert x == y\nsecond line</failure></testcase></testsuite>',
                         encoding="utf-8")
        self.assertEqual(step.junit_failure_evidence(junit), {"bad": "assert x == y"})

    def test_annotation_evidence_is_safe_for_one_line_workflow_commands(self) -> None:
        self.assertEqual(step.annotation_escape("100%\nnext"), "100%25%0Anext")

    def test_no_batch_starts_after_the_budget(self) -> None:
        with mock.patch.dict(os.environ, {"FAKE_CTEST_SLEEP": "0.3"}):
            results = step.run_budgeted(self.tmp, ["a", "b", "c", "d"], 0.2, 1, "", self.tmp, 2)
        self.assertEqual(sorted(results["passed"]), ["a", "b"])
        self.assertEqual(results["skipped"], ["c", "d"])

    def test_a_budget_that_fits_only_the_merge_only_checks_still_runs_them(self) -> None:
        # Path-family checks are collected after the projection's tests; the
        # plan moves them ahead, so one batch is enough to run them.
        with mock.patch.object(step, "project", return_value=selection("focused", ["unit-a", "unit-b"])), \
                mock.patch.object(step, "script_reference_tests", return_value=[]), \
                mock.patch.object(step, "script_input_tests", return_value=[]), \
                mock.patch.object(step, "own_tests", return_value=[]), \
                mock.patch.object(step, "rebuilt_binary_tests", return_value=[]), \
                mock.patch.object(step, "registration_tests", return_value=[]):
            plan = step.select(Path("/b"), ["tools/cmake/PulpPlugin.cmake", "core/x/a.cpp"], NAMES)
        family = ["cmake-install-layout", "cmake-ios-auv3-control-shipping", "cmake-sdk-smoke"]
        with mock.patch.dict(os.environ, {"FAKE_CTEST_SLEEP": "0.3"}):
            results = step.run_budgeted(self.tmp, plan["tests"], 0.2, 1, "", self.tmp, len(family))
        self.assertEqual(sorted(results["passed"]), family)
        self.assertEqual(results["skipped"], ["unit-a", "unit-b"])

    def test_early_timeout_is_not_erased_by_later_budget_expiry(self) -> None:
        calls = 0
        def fake_ctest(command, check=False):
            nonlocal calls
            calls += 1
            junit = Path(command[command.index("--output-junit") + 1])
            if calls == 1:
                junit.write_text("<testsuite><testcase name=\"early\" time=\"120\" status=\"fail\"><failure message=\"Timeout\"/></testcase></testsuite>", encoding="utf-8")
            else:
                junit.write_text("<testsuite><testcase name=\"late\" time=\"0.16\" status=\"run\"/></testsuite>", encoding="utf-8")
        # The clock is scripted, so the outcome does not depend on how fast a
        # loaded or background-QoS host schedules the test: the first batch
        # ends at 0.01 s, well inside the 0.15 s budget, and the second at
        # 0.17 s, past it. Reads: start, batch 1 (budget check, start, end),
        # batch 2 (budget check, start, end), total.
        clock = [0.0, 0.0, 0.0, 0.01, 0.01, 0.01, 0.17, 0.17]
        with mock.patch.object(step.subprocess, "run", side_effect=fake_ctest), \
                mock.patch.object(step.time, "monotonic", side_effect=clock):
            results = step.run_budgeted(self.tmp, ["early", "late"], 0.15, 1, "", self.tmp, 1,
                                        priority_count=1)
        self.assertEqual(results["failed"], ["early"])
        self.assertEqual(results["passed"], ["late"])

    def test_late_started_timeout_at_batch_end_is_budget_skipped(self) -> None:
        def fake_ctest(command, check=False):
            junit = Path(command[command.index("--output-junit") + 1])
            junit.write_text(
                "<testsuite><testcase name=\"late-timeout\" time=\"3.96\" "
                "status=\"fail\"><failure message=\"Timeout\"/></testcase></testsuite>",
                encoding="utf-8",
            )

        # The test started about four seconds before the batch stopped at its
        # eight-second deadline, so it was queued behind earlier work rather
        # than reaching its own 120-second ctest timeout.
        with mock.patch.object(step.subprocess, "run", side_effect=fake_ctest), \
                mock.patch.object(step.time, "monotonic", side_effect=[0.0, 0.0, 0.0, 8.0, 8.0]):
            results = step.run_budgeted(self.tmp, ["late-timeout"], 8.0, 1, "", self.tmp, 1)
        self.assertEqual(results["failed"], [])
        self.assertEqual(results["skipped"], ["late-timeout"])

    def test_missing_junit_is_not_budget_skipped(self) -> None:
        def no_junit(*args, **kwargs):
            time.sleep(0.1)
        with mock.patch.object(step.subprocess, "run", side_effect=no_junit):
            results = step.run_budgeted(self.tmp, ["missing-junit"], 0.05, 1, "", self.tmp, 1)
        self.assertEqual(results["skipped"], [])
        self.assertEqual(results["excluded_or_absent"], ["missing-junit"])

    def test_ctest_deadline_timeout_is_budget_skipped(self) -> None:
        with mock.patch.dict(os.environ, {"FAKE_CTEST_SLEEP": "0.1"}):
            results = step.run_budgeted(self.tmp, ["timeout-self"], 0.05, 1, "", self.tmp, 1)
        self.assertEqual(results["failed"], [])
        self.assertEqual(results["skipped"], ["timeout-self"])

    def test_ctest_self_skips_are_reported_notrun_not_budget_skipped(self) -> None:
        results = step.run_budgeted(self.tmp, ["skip-self"], 60, 1, "", self.tmp, 1)
        self.assertEqual(results["notrun"], ["skip-self"])
        self.assertEqual(results["skipped"], [])

    def test_priority_batch_is_separate_from_fixed_ordinary_batches(self) -> None:
        tests = ["bad-priority-a", "priority-b", "priority-c"] + [
            f"ordinary-{i}" for i in range(6)]
        with mock.patch.dict(os.environ, {"FAKE_CTEST_SLEEP": "0.1"}):
            results = step.run_budgeted(self.tmp, tests, 0.05, 1, "", self.tmp, 2,
                                       priority_count=3)
        self.assertEqual((self.tmp / "batch-0.txt").read_text(encoding="utf-8").split(),
                         ["bad-priority-a", "priority-b", "priority-c"])
        self.assertEqual(results["failed"], ["bad-priority-a"])
        self.assertEqual(sorted(results["passed"]), ["priority-b", "priority-c"])
        self.assertEqual(results["skipped"], [f"ordinary-{i}" for i in range(6)])
        self.assertFalse((self.tmp / "batch-1.txt").exists())


class WorkflowWiringTests(unittest.TestCase):
    def test_the_step_gates_the_pull_request_head_after_the_fast_tier(self) -> None:
        text = BUILD_YML.read_text(encoding="utf-8")
        fast = text.index("- name: Test fast deterministic tier (pull request head)")
        step_at = text.index("- name: Test what this pull request reaches (pull request head)")
        full = text.index("- name: Test (non-Windows)")
        self.assertLess(fast, step_at)
        self.assertLess(step_at, full)
        # The step itself: the summary upload that follows it is not gating.
        block = text[step_at:text.index("\n      - name:", step_at + 10)]
        self.assertIn("github.event_name == 'pull_request'", block)
        self.assertIn("tools/ci/pr_head_affected_tests.py", block)
        self.assertIn("--budget-secs 600", block)
        self.assertIn("--base HEAD^1 --head HEAD", block)
        # Gating: a failure here must fail the required check, while a selector
        # that could not read its inputs is named as such rather than a verdict.
        self.assertNotIn("continue-on-error", block)
        self.assertIn("1) exit 1 ;;", block)
        self.assertRegex(block, r"2\) echo \"::warning")

    def test_configure_asks_cmake_for_the_codemodel(self) -> None:
        text = BUILD_YML.read_text(encoding="utf-8")
        configure = text[text.index("      - name: Configure\n"):]
        configure = configure[:configure.index("\n      - name:", 10)]
        query = configure.index(".cmake/api/v1/query/codemodel-v2")
        self.assertLess(query, configure.index('cmake -S . -B "$PULP_BUILD_DIR"'))


class BaseRedTests(unittest.TestCase):
    """Only a script test that fails the same way on the base is exempted."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name).resolve()
        self.build = self.tmp / "build"
        (self.build / "test").mkdir(parents=True)
        binary = self.build / "test" / "pulp-test-x"
        binary.write_text("")
        inventory = {"tests": [
            {"name": "script-red", "command": ["/usr/bin/python3", str(REPO / "tools/scripts/a.py")]},
            {"name": "script-flake", "command": ["/usr/bin/python3", str(REPO / "tools/scripts/b.py")]},
            {"name": "script-new", "command": ["/usr/bin/python3", str(REPO / "tools/scripts/c.py")]},
            {"name": "compiled", "command": [str(binary), "Some case"]},
            {"name": "script-diff-scoped",
             "command": ["/usr/bin/python3", str(REPO / "tools/scripts/d.py"), "--check"],
             "properties": [{"name": "PULP_DIFF_SCOPED", "value": "TRUE"}]},
        ]}
        bindir = self.tmp / "bin"
        bindir.mkdir()
        (bindir / "ctest").write_text(f"#!/bin/sh\ncat {self.tmp / 'inv.json'}\n")
        (bindir / "ctest").chmod(0o755)
        (self.tmp / "inv.json").write_text(__import__("json").dumps(inventory))
        self.env = mock.patch.dict(os.environ, {"PATH": f"{bindir}{os.pathsep}{os.environ['PATH']}"})
        self.env.start()
        self.lane = mock.MagicMock()
        self.lane._entry_from_command.side_effect = (
            lambda name, argv, props, repo, build: {"name": name, "raw": True, "argv": [
                a.replace(str(repo), "{repo}") for a in argv]})
        self.lane.run.side_effect = lambda entries, **kw: [
            {"name": e["name"], "returncode": 0 if e["name"] == "script-flake" else 1,
             "output": "FAIL: t (m.T.t)\n"} for e in entries]
        # A diff-scoped check sees an empty diff on the base checkout, so its
        # base re-run passes whatever the base's state.
        self.lane.rerun_on_base.side_effect = lambda still, entries, ref: {
            r["name"]: ((False, "passes on the base") if r["name"] == "script-diff-scoped"
                        else (r["name"] == "script-red", "why")) for r in still}
        self.modules = mock.patch.dict(sys.modules, {"source_selftests": self.lane})
        self.modules.start()

    def tearDown(self) -> None:
        self.modules.stop()
        self.env.stop()
        self._tmp.cleanup()

    def test_only_a_script_test_red_on_the_base_is_exempted(self) -> None:
        verdicts = step.label_base_failures(
            self.build, ["script-red", "script-flake", "script-new", "compiled"], "HEAD^1")
        self.assertEqual({k: v[0] for k, v in verdicts.items()},
                         {"script-red": True, "script-flake": False,
                          "script-new": False, "compiled": False})
        self.assertIn("compiled test", verdicts["compiled"][1])
        self.assertIn("flake", verdicts["script-flake"][1])
        # The base re-run is asked only about scripts still failing here.
        still = self.lane.rerun_on_base.call_args[0][0]
        self.assertEqual(sorted(r["name"] for r in still), ["script-new", "script-red"])


    def test_a_diff_scoped_check_is_not_judged_by_its_base_rerun(self) -> None:
        verdicts = step.label_base_failures(
            self.build, ["script-red", "script-diff-scoped"], "HEAD^1")
        self.assertEqual(verdicts["script-diff-scoped"], (False, step.NOT_COMPARABLE))
        self.assertIn("not comparable", verdicts["script-diff-scoped"][1])
        self.assertNotIn("passes on the base", verdicts["script-diff-scoped"][1])
        # Neither re-run here nor on the base: no run can speak for it.
        ran = [e["name"] for call in self.lane.run.call_args_list for e in call[0][0]]
        self.assertEqual(ran, ["script-red"])
        still = self.lane.rerun_on_base.call_args[0][0]
        self.assertEqual([r["name"] for r in still], ["script-red"])
        self.assertEqual(verdicts["script-red"][0], True)

    def test_control_without_the_property_the_base_rerun_decides(self) -> None:
        inventory = __import__("json").loads((self.tmp / "inv.json").read_text(encoding="utf-8"))
        for test in inventory["tests"]:
            test.pop("properties", None)
        (self.tmp / "inv.json").write_text(__import__("json").dumps(inventory), encoding="utf-8")
        verdicts = step.label_base_failures(self.build, ["script-diff-scoped"], "HEAD^1")
        self.assertEqual(verdicts["script-diff-scoped"], (False, "passes on the base"))


class DiffScopedRegistrationTests(unittest.TestCase):
    @staticmethod
    def registration(name: str, marked: bool | None) -> dict:
        props = [] if marked is None else [{"name": "PULP_DIFF_SCOPED",
                                             "value": "TRUE" if marked else "FALSE"}]
        return {"name": name, "properties": props}

    def test_both_marked_is_clean(self) -> None:
        tests = [self.registration(n, True) for n in step.DIFF_SCOPED_TESTS]
        self.assertEqual(step.diff_scoped_registration_problems(tests), [])

    def test_an_unmarked_registration_is_named(self) -> None:
        for missing in (None, False):
            with self.subTest(missing=missing):
                tests = [self.registration("script-test-inputs-drift", True),
                         self.registration("changed-surface-script-families-drift", missing)]
                problems = step.diff_scoped_registration_problems(tests)
                self.assertEqual(len(problems), 1)
                self.assertIn("changed-surface-script-families-drift", problems[0])

    def test_a_check_this_configure_does_not_register_is_not_judged(self) -> None:
        tests = [self.registration("script-test-inputs-drift", True)]
        self.assertEqual(step.diff_scoped_registration_problems(tests), [])

    def test_a_retired_anchor_moves_to_the_next_kept_check(self) -> None:
        retired = frozenset({"script-test-inputs-drift", "changed-surface-script-families-drift"})
        tests = [self.registration("hotspot-edit-guard", True)]
        self.assertEqual(step.diff_scoped_registration_problems(tests, retired), [])
        # Control: the kept anchor missing too still fails.
        problems = step.diff_scoped_registration_problems(
            [self.registration("other", None)], retired)
        self.assertEqual(len(problems), 1)
        self.assertIn("hotspot-edit-guard is not registered", problems[0])

    def test_control_an_inventory_without_the_anchor_check_fails(self) -> None:
        problems = step.diff_scoped_registration_problems([self.registration("other", None)])
        self.assertEqual(len(problems), 1)
        self.assertIn("wrong build directory", problems[0])


class ExitCodeTests(unittest.TestCase):
    """A red main does not fail the pull request; its own failure does."""

    def _main(self, verdicts: dict, *, skipped: list[str] | None = None,
              notrun: list[str] | None = None, merge_only: list[str] | None = None) -> int:
        plan = {"changed": 1, "mode": "focused", "reason": "r", "families": {},
                "tests": ["a", "b", "c"], "merge_only": merge_only or []}
        results = {"passed": [], "failed": list(verdicts), "skipped": skipped or [],
                   "notrun": notrun or [],
                   "excluded_or_absent": [], "seconds": 1.0}
        out = io.StringIO()
        with mock.patch.object(step, "diff_paths", return_value=["x.py"]), \
                mock.patch.object(step, "inventory_tests", return_value={}), \
                mock.patch.object(step, "select", return_value=plan), \
                mock.patch.object(step, "run_budgeted", return_value=results), \
                mock.patch.object(step, "label_base_failures", return_value=verdicts), \
                contextlib.redirect_stdout(out):
            code = step.main(["--build-dir", "/nonexistent"])
        self.output = out.getvalue()
        return code

    def test_every_failure_pre_existing_passes(self) -> None:
        self.assertEqual(self._main({"a": (True, "same on base")}), 0)

    def test_control_one_branch_caused_failure_fails(self) -> None:
        self.assertEqual(self._main({"a": (True, "same"), "b": (False, "passes on base")}), 1)

    def test_budget_skipped_selection_fails_the_real_step(self) -> None:
        # A merge-only check the budget pushed out has run nowhere yet.
        self.assertEqual(self._main({}, skipped=["b"], merge_only=["b"]), 1)
        self.assertIn("SKIPPED, NOT RUN", self.output)
        self.assertNotIn("the merge group runs them", self.output)

    def test_ordinary_budget_skips_defer_to_the_merge_queue(self) -> None:
        self.assertEqual(self._main({}, skipped=["b", "c"], merge_only=["a"]), 0)
        self.assertIn("::warning title=pr-head-affected-tests::2 affected test(s) deferred to "
                      "merge queue (budget spent): b, c", self.output)
        self.assertIn('"deferred_to_merge_queue": 2', self.output)
        self.assertIn('"skipped_for_budget": 2', self.output)

    def test_a_merge_only_skip_fails_even_beside_ordinary_deferrals(self) -> None:
        self.assertEqual(self._main({}, skipped=["b", "c"], merge_only=["b"]), 1)
        self.assertIn('"merge_only_skipped_for_budget": 1', self.output)

    def test_a_newly_registered_test_skipped_for_budget_fails_the_real_step(self) -> None:
        # The plan comes from the real select(): the diff registers "other",
        # which has no declared inputs, and the budget pushes it out.
        with mock.patch.object(step, "project", return_value=selection("focused", ["unit-a"])), \
                mock.patch.object(step, "script_reference_tests", return_value=[]), \
                mock.patch.object(step, "script_input_tests", return_value=[]), \
                mock.patch.object(step, "own_tests", return_value=[]), \
                mock.patch.object(step, "rebuilt_binary_tests", return_value=[]), \
                mock.patch.object(step, "registration_tests", return_value=["other"]):
            plan = step.select(Path("/b"), ["core/x/a.cpp"], NAMES)
        results = {"passed": ["unit-a"], "failed": [], "skipped": ["other"], "notrun": [],
                   "excluded_or_absent": [], "seconds": 1.0}
        out = io.StringIO()
        with mock.patch.object(step, "diff_paths", return_value=["x.py"]), \
                mock.patch.object(step, "inventory_tests", return_value={}), \
                mock.patch.object(step, "select", return_value=plan), \
                mock.patch.object(step, "run_budgeted", return_value=results), \
                contextlib.redirect_stdout(out):
            self.assertEqual(step.main(["--build-dir", "/nonexistent"]), 1)
        self.assertIn("SKIPPED, NOT RUN", out.getvalue())

    def _main_plan(self, plan: dict, results: dict, *, dry_run: bool = False) -> int:
        out = io.StringIO()
        argv = ["--build-dir", "/nonexistent"] + (["--dry-run"] if dry_run else [])
        with mock.patch.object(step, "diff_paths", return_value=["x.py"]), \
                mock.patch.object(step, "inventory_tests", return_value={}), \
                mock.patch.object(step, "select", return_value=plan), \
                mock.patch.object(step, "run_budgeted", return_value=results), \
                contextlib.redirect_stdout(out):
            code = step.main(argv)
        self.output = out.getvalue()
        return code

    def test_a_required_family_that_selects_nothing_fails_the_step(self) -> None:
        plan = {"changed": 1, "mode": "focused", "reason": "r",
                "families": {"runtime-sync-hammers": 0}, "tests": [], "merge_only": [],
                "empty_required_families": ["runtime-sync-hammers"],
                "required_family_tests": []}
        results = {"passed": [], "failed": [], "skipped": [], "notrun": [],
                   "excluded_or_absent": [], "seconds": 0.0}
        self.assertEqual(self._main_plan(plan, results), 1)
        self.assertIn("path family runtime-sync-hammers matched this diff but selected no test",
                      self.output)
        self.assertEqual(self._main_plan(plan, results, dry_run=True), 1)

    def test_a_required_family_test_excluded_by_label_fails_the_step(self) -> None:
        plan = {"changed": 1, "mode": "focused", "reason": "r",
                "families": {"runtime-sync-hammers": 1}, "tests": ["hammer"],
                "merge_only": ["hammer"], "empty_required_families": [],
                "required_family_tests": ["hammer"]}
        results = {"passed": [], "failed": [], "skipped": [], "notrun": [],
                   "excluded_or_absent": ["hammer"], "seconds": 0.0}
        self.assertEqual(self._main_plan(plan, results), 1)
        self.assertIn('"required_family_excluded": 1', self.output)

    def test_control_other_excluded_tests_stay_neutral(self) -> None:
        plan = {"changed": 1, "mode": "focused", "reason": "r", "families": {},
                "tests": ["slow-one"], "merge_only": ["slow-one"],
                "empty_required_families": [], "required_family_tests": []}
        results = {"passed": [], "failed": [], "skipped": [], "notrun": [],
                   "excluded_or_absent": ["slow-one"], "seconds": 0.0}
        self.assertEqual(self._main_plan(plan, results), 0)

    def test_control_a_real_failure_still_fails_beside_ordinary_deferrals(self) -> None:
        self.assertEqual(self._main({"a": (False, "passes on base")}, skipped=["c"]), 1)

    def test_ctest_self_skip_does_not_fail_the_real_step(self) -> None:
        self.assertEqual(self._main({}, notrun=["b"]), 0)

    def test_unknown_selection_defers_neutrally_to_the_merge_queue(self) -> None:
        plan = {"changed": 1, "mode": "focused", "reason": "r", "families": {},
                "tests": [], "selection_unknown": True}
        with mock.patch.object(step, "diff_paths", return_value=["tools/scripts/new.py"]), \
                mock.patch.object(step, "inventory_tests", return_value={}), \
                mock.patch.object(step, "select", return_value=plan), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(step.main(["--build-dir", "/nonexistent"]), 0)

    def test_unknown_selection_keeps_known_tests(self) -> None:
        plan = {"changed": 1, "mode": "focused", "reason": "r", "families": {},
                "tests": ["known"], "selection_unknown": True}
        results = {"passed": ["known"], "failed": [], "skipped": [], "notrun": [],
                   "excluded_or_absent": [], "seconds": 0.1}
        with mock.patch.object(step, "diff_paths", return_value=["tools/scripts/new.py"]), \
                mock.patch.object(step, "inventory_tests", return_value={}), \
                mock.patch.object(step, "select", return_value=plan), \
                mock.patch.object(step, "run_budgeted", return_value=results) as run, \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(step.main(["--build-dir", "/nonexistent"]), 0)
        run.assert_called_once()


class UnbuiltPrerequisiteTests(unittest.TestCase):
    """A declared, missing build artifact is NOT CHECKED locally; a real failure still fails."""

    def _tree(self, tmp: str) -> Path:
        root = Path(tmp).resolve()
        (root / "build").mkdir()
        (root / "junit").mkdir()
        return root

    def _declared(self, root: Path, *names: str) -> frozenset[str]:
        return frozenset(str(root / "build" / name) for name in names)

    # The classifier on its own.

    def test_a_declared_missing_artifact_named_on_a_missing_line_is_unbuilt(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            declared = self._declared(root, "_deps/mbedtls-build/libeverest.a")
            found = step.unbuilt_prerequisite(
                f'file INSTALL cannot find "{root}/build/_deps/mbedtls-build/libeverest.a": No such file.',
                declared)
            self.assertEqual(found, f"{root}/build/_deps/mbedtls-build/libeverest.a")

    def test_cmake_wrapped_install_message_is_unbuilt(self) -> None:
        # The real `cmake --install` failure splits the marker, the path and the
        # reason over three lines (pulp-prepush-sdk-consumer-deps gate log).
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            path = f"{root}/build/_deps/mbedtls-build/3rdparty/everest/libeverest.a"
            declared = self._declared(root, "_deps/mbedtls-build/3rdparty/everest/libeverest.a")
            output = ("  CMake Error at build/_deps/mbedtls-build/cmake_install.cmake:52 (file):\n"
                      "    file INSTALL cannot find\n"
                      f'    "{path}":\n'
                      "    No such file or directory.\n")
            self.assertEqual(step.unbuilt_prerequisite(output, declared), path)
            # Control: the same wrapped path with no missing-file wording nearby stays a failure.
            unrelated = ("    file INSTALL cannot find\n" + "\n".join(["    ..."] * 5) +
                         f'\n    "{path}" linked\n')
            self.assertIsNone(step.unbuilt_prerequisite(unrelated, declared))

    def test_control_a_path_the_build_does_not_declare_stays_a_failure(self) -> None:
        # An install script that looks for the wrong library filename meets the
        # missing-file phrase and an absent path under the build tree.
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            declared = self._declared(root, "lib/libreal.a")
            self.assertIsNone(step.unbuilt_prerequisite(
                f'file INSTALL cannot find "{root}/build/lib/libwrong.a": No such file.', declared))

    def test_control_a_declared_artifact_that_exists_stays_a_failure(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            (root / "build" / "lib").mkdir()
            (root / "build" / "lib" / "libreal.a").write_text("", encoding="utf-8")
            self.assertIsNone(step.unbuilt_prerequisite(
                f"cannot find {root}/build/lib/libreal.a",
                self._declared(root, "lib/libreal.a")))

    def test_the_whole_path_is_matched_not_a_prefix_cut_at_a_space_or_comma(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            declared = self._declared(root, "out dir/lib a,b.a")
            self.assertEqual(step.unbuilt_prerequisite(
                f'cannot find "{root}/build/out dir/lib a,b.a"', declared),
                f"{root}/build/out dir/lib a,b.a")
            # A declared name that is only the front of a longer, undeclared one.
            self.assertIsNone(step.unbuilt_prerequisite(
                f"cannot find {root}/build/out dir/lib a,b.a.orig", declared))
            self.assertIsNone(step.unbuilt_prerequisite(
                f"cannot find {root}/build/out dir/lib a", self._declared(root, "out dir/lib a,b.a")))

    def test_a_declared_path_without_a_missing_phrase_is_not_evidence(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            self.assertIsNone(step.unbuilt_prerequisite(
                f"assertion failed for {root}/build/lib/libreal.a",
                self._declared(root, "lib/libreal.a")))

    # The real CTest report layout, through run_budgeted.

    def _ctest_tree(self, root: Path, commands: dict[str, str]) -> Path:
        source = root / "src"
        source.mkdir()
        lines = ["cmake_minimum_required(VERSION 3.20)", "project(P NONE)", "enable_testing()"]
        for name, path in commands.items():
            lines.append(f"add_test(NAME {name} COMMAND ${{CMAKE_COMMAND}} -E cat {path})")
        (source / "CMakeLists.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
        build = root / "ctest-build"
        subprocess.run(["cmake", "-S", str(source), "-B", str(build)], check=True,
                       capture_output=True)
        return build

    def test_a_real_ctest_report_is_classified_from_its_system_out(self) -> None:
        if shutil.which("ctest") is None or shutil.which("cmake") is None:
            self.skipTest("needs cmake and ctest")
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            built = root / "ctest-build"
            declared_missing = built / "lib" / "libdeclared.a"
            wrong = built / "lib" / "libwrong.a"
            build = self._ctest_tree(root, {"needs-artifact": str(declared_missing),
                                            "wrong-name": str(wrong)})
            results = step.run_budgeted(build, ["needs-artifact", "wrong-name"], 60, 1, "",
                                        root / "junit", 8,
                                        declared_artifacts=frozenset({str(declared_missing)}))
            self.assertEqual(results["unbuilt"], {"needs-artifact": str(declared_missing)})
            self.assertEqual(results["failed"], ["wrong-name"])

    def test_a_leftover_batch_report_never_reclassifies_a_current_failure(self) -> None:
        if shutil.which("ctest") is None or shutil.which("cmake") is None:
            self.skipTest("needs cmake and ctest")
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            built = root / "ctest-build"
            missing = built / "lib" / "libdeclared.a"
            # Earlier run: "t" sat in batch 1 and reported the declared artifact missing.
            (root / "junit" / "batch-1.xml").write_text(
                '<testsuite><testcase name="t"><failure message="Failed"/>'
                f"<system-out>cannot find {missing}</system-out></testcase></testsuite>",
                encoding="utf-8")
            # Now "t" runs first and fails for a different reason.
            build = self._ctest_tree(root, {"t": str(built / "lib" / "other.a")})
            results = step.run_budgeted(build, ["t"], 60, 1, "", root / "junit", 8,
                                        declared_artifacts=frozenset({str(missing)}))
            self.assertEqual(results["failed"], ["t"])
            self.assertEqual(results["unbuilt"], {})

    def test_a_report_left_in_a_reused_directory_is_not_this_batchs_result(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            stale = root / "junit" / "batch-0.xml"
            stale.write_text('<testsuite><testcase name="t"><failure message="Failed"/>'
                             "</testcase></testsuite>", encoding="utf-8")
            with mock.patch.object(step.subprocess, "run"):  # ctest writes nothing
                results = step.run_budgeted(root / "build", ["t"], 60, 1, "", root / "junit", 8)
            self.assertEqual(results["failed"], [])
            self.assertEqual(results["excluded_or_absent"], ["t"])

    # main()

    def _main(self, tmp: Path, results: dict, *, flag: bool = True,
              required: list[str] | None = None) -> int:
        tests = results["failed"] + list(results.get("unbuilt", {}))
        plan = {"changed": 1, "mode": "focused", "reason": "r", "families": {},
                "tests": tests, "merge_only": [], "required_input_tests": required or []}
        results = {"passed": [], "skipped": [], "notrun": [], "excluded_or_absent": [],
                   "seconds": 1.0, **results}
        out = io.StringIO()
        argv = ["--build-dir", str(tmp / "build"), "--junit-dir", str(tmp / "junit")]
        with mock.patch.object(step, "diff_paths", return_value=["x.py"]), \
                mock.patch.object(step, "inventory_tests", return_value={t: {} for t in tests}), \
                mock.patch.object(step, "select", return_value=plan), \
                mock.patch.object(step, "run_budgeted", return_value=results) as run, \
                mock.patch.object(step, "declared_build_artifacts", return_value=frozenset({"/x"})), \
                mock.patch.object(step, "label_base_failures", return_value={}), \
                contextlib.redirect_stdout(out):
            code = step.main(argv + (["--unbuilt-not-checked"] if flag else []))
        self.output = out.getvalue()
        self.run_args = run.call_args
        return code

    def test_an_unbuilt_test_alone_exits_not_checked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            self.assertEqual(self._main(root, {"failed": [], "unbuilt": {"a": "/b/lib/x.a"}}),
                             step.NOT_CHECKED)
            self.assertIn("NOT CHECKED (unbuilt prerequisite): a needs /b/lib/x.a", self.output)
            self.assertIn('"unbuilt_not_checked": 1', self.output)
            self.assertNotIn("CTEST_FAILURE", self.output)

    def test_a_real_failure_beside_an_unbuilt_one_still_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            self.assertEqual(self._main(root, {"failed": ["b"], "unbuilt": {"a": "/b/lib/x.a"}}), 1)
            self.assertIn("NOT CHECKED (unbuilt prerequisite): a needs", self.output)
            self.assertIn("CTEST_FAILURE", self.output)

    def test_an_unbuilt_required_check_is_not_checked_and_not_also_unexecuted(self) -> None:
        # The diagnostics and the exit code agree: no "did not execute" error
        # beside NOT CHECKED, and 77 rather than 1.
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            code = self._main(root, {"failed": [], "unbuilt": {"req": "/b/lib/x.a"}},
                              required=["req"])
            self.assertEqual(code, step.NOT_CHECKED)
            self.assertNotIn("did not execute", self.output)
            self.assertIn('"required_input_not_executed": []', self.output)

    def test_control_a_required_check_that_never_ran_still_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            code = self._main(root, {"failed": [], "unbuilt": {"a": "/b/lib/x.a"}},
                              required=["req"])
            self.assertEqual(code, 1)

    def test_the_flag_alone_hands_run_budgeted_the_declared_artifacts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._tree(tmp)
            self._main(root, {"failed": ["a"]}, flag=True)
            self.assertEqual(self.run_args.args[-1], frozenset({"/x"}))
            self._main(root, {"failed": ["a"]}, flag=False)
            self.assertEqual(self.run_args.args[-1], frozenset())
            self.assertEqual(self.run_args.kwargs, {})


class AdmissionTests(unittest.TestCase):
    """An approved head's attempt runs what the budgeted attempt deferred."""

    PLAN = {"changed": 1, "mode": "focused", "reason": "r", "families": {},
            "tests": ["p1", "p2", "d1", "d2"], "merge_only": []}

    def _run(self, argv: list[str], *, tested: str = "c" * 40,
             results: dict | None = None) -> tuple[int, mock.MagicMock, str]:
        results = results or {"passed": ["d1", "d2"], "failed": [], "skipped": [], "notrun": [],
                              "excluded_or_absent": [], "seconds": 1.0}
        out = io.StringIO()
        with mock.patch.object(step, "diff_paths", return_value=["x.py"]), \
                mock.patch.object(step, "inventory_tests", return_value={}), \
                mock.patch.object(step, "select", return_value=json.loads(json.dumps(self.PLAN))), \
                mock.patch.object(step, "resolve_sha", return_value=tested), \
                mock.patch.object(step, "run_budgeted", return_value=results) as run, \
                contextlib.redirect_stdout(out):
            code = step.main(["--build-dir", "/nonexistent"] + argv)
        return code, run, out.getvalue()

    def _prior(self, tmp: Path, **over) -> Path:
        record = {"schema": step.SCHEMA, "tested_sha": "c" * 40, "passed_tests": ["p1", "p2"],
                  "admission": False}
        record.update(over)
        path = tmp / "prior.json"
        path.write_text(json.dumps(record), encoding="utf-8")
        return path

    def test_admission_runs_exactly_what_the_prior_attempt_did_not_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            prior = self._prior(Path(tmp))
            code, run, out = self._run(["--admission", "--prior-summary", str(prior)])
        self.assertEqual(code, 0)
        tests, budget = run.call_args.args[1], run.call_args.args[2]
        self.assertEqual(tests, ["d1", "d2"])
        self.assertEqual(budget, step.ADMISSION_BUDGET_SECS)
        self.assertIn('"admission": true', out)
        self.assertIn('"prior_passed_not_rerun": 2', out)

    def test_control_a_budgeted_run_ignores_the_prior_summary(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            prior = self._prior(Path(tmp))
            _, run, out = self._run(["--prior-summary", str(prior)])
        self.assertEqual(run.call_args.args[1], ["p1", "p2", "d1", "d2"])
        self.assertEqual(run.call_args.args[2], step.DEFAULT_BUDGET_SECS)
        self.assertIn('"admission": false', out)

    def test_a_prior_summary_of_another_commit_drops_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            prior = self._prior(Path(tmp), tested_sha="d" * 40)
            _, run, _ = self._run(["--admission", "--prior-summary", str(prior)])
        self.assertEqual(run.call_args.args[1], ["p1", "p2", "d1", "d2"])

    def test_an_unreadable_or_foreign_prior_drops_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "bad.json"
            bad.write_text("{", encoding="utf-8")
            self.assertEqual(step.prior_passed(bad, "c" * 40), [])
            self.assertEqual(step.prior_passed(self._prior(Path(tmp), schema="x/v1"), "c" * 40), [])
            self.assertEqual(step.prior_passed(self._prior(Path(tmp)), ""), [])
            self.assertEqual(step.prior_passed(Path(tmp) / "missing.json", "c" * 40), [])

    def test_the_summary_file_carries_what_the_dispatcher_reads(self) -> None:
        results = {"passed": ["p1"], "failed": [], "skipped": ["d1", "d2"], "notrun": [],
                   "excluded_or_absent": [], "seconds": 600.0}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "nested" / "summary.json"
            code, _, _ = self._run(["--summary-json", str(path)], results=results)
            record = json.loads(path.read_text(encoding="utf-8"))
        self.assertEqual(code, 0)
        self.assertEqual(record["schema"], step.SCHEMA)
        self.assertFalse(record["admission"])
        self.assertEqual(record["skipped_for_budget"], 2)
        self.assertEqual(record["deferred_to_merge_queue"], 2)
        self.assertEqual(record["deferred_tests"], ["d1", "d2"])
        self.assertEqual(record["passed_tests"], ["p1"])
        self.assertEqual(record["tested_sha"], "c" * 40)

    def test_a_deferred_test_the_rerun_plan_lost_still_runs(self) -> None:
        # A warm re-run rebuilds less, so the rebuilt-executable edge can drop
        # a test the budgeted attempt selected and deferred.
        with tempfile.TemporaryDirectory() as tmp:
            prior = self._prior(Path(tmp), deferred_tests=["d1", "d2", "lost"])
            names = {"lost": set(), "d1": set(), "d2": set(), "p1": set(), "p2": set()}
            with mock.patch.object(step, "inventory_tests", return_value=names):
                out = io.StringIO()
                results = {"passed": [], "failed": [], "skipped": [], "notrun": [],
                           "excluded_or_absent": [], "seconds": 1.0}
                with mock.patch.object(step, "diff_paths", return_value=["x.py"]), \
                        mock.patch.object(step, "select", return_value=json.loads(json.dumps(self.PLAN))), \
                        mock.patch.object(step, "resolve_sha", return_value="c" * 40), \
                        mock.patch.object(step, "run_budgeted", return_value=results) as run, \
                        contextlib.redirect_stdout(out):
                    step.main(["--build-dir", "/nonexistent", "--admission",
                               "--prior-summary", str(prior)])
        self.assertEqual(run.call_args.args[1], ["d1", "d2", "lost"])

    def test_control_a_deferred_test_ctest_no_longer_knows_is_not_added(self) -> None:
        self.assertEqual(step.admission_tests(["a"], [], ["gone"], {"a": set()}), ["a"])
        self.assertEqual(step.admission_tests(["a", "b"], ["a"], ["b", "c"], {"a": set(), "b": set(), "c": set()}),
                         ["b", "c"])

    def test_admission_restores_priority_prefix_before_deferred_ordinary_tests(self) -> None:
        self.assertEqual(
            step.admission_tests(["priority-a", "ordinary-a"], [], ["priority-b", "ordinary-b"],
                                 {"priority-a": set(), "priority-b": set(),
                                  "ordinary-a": set(), "ordinary-b": set()},
                                 ["priority-a", "priority-b"]),
            ["priority-a", "priority-b", "ordinary-a", "ordinary-b"])

    def test_an_admission_run_that_still_runs_out_of_time_defers_not_fails(self) -> None:
        # Past the admission budget the rest goes to the merge queue as before:
        # never worse than a budgeted run.
        results = {"passed": ["d1"], "failed": [], "skipped": ["d2"], "notrun": [],
                   "excluded_or_absent": [], "seconds": 2400.0}
        code, _, out = self._run(["--admission"], results=results)
        self.assertEqual(code, 0)
        self.assertIn('"deferred_to_merge_queue": 1', out)



class DeclaredInputInventoryTests(unittest.TestCase):
    """An unreadable inventory fails the check instead of reading as empty."""

    def write_legacy(self, root: Path, text: str) -> None:
        import script_inputs_store
        (root / script_inputs_store.LEGACY_LIST).parent.mkdir(parents=True, exist_ok=True)
        (root / script_inputs_store.LEGACY_LIST).write_text(text, encoding="utf-8")

    def test_explicit_empty_inventory_is_valid(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            import script_inputs_store
            root = Path(tmp)
            script_inputs_store.write_path(root / step.SCRIPT_INPUTS_LIST, {"tests": {}})
            self.assertEqual(step.declared_script_inputs(root), {})
            self.assertEqual(step.script_input_tests(["core/a.cpp"], root), [])

    def test_absent_malformed_or_misshapen_inventory_raises(self) -> None:
        cases = {
            "absent": None,
            "not json": "{",
            "not a mapping": "[]",
            "no tests": '{"other": 1}',
            "tests a list": '{"tests": []}',
            "entry a string": '{"tests": {"t": "x"}}',
            "inputs a string": '{"tests": {"t": {"inputs": "x"}}}',
            "inputs not paths": '{"tests": {"t": {"inputs": [1]}}}',
            "inputs false": '{"tests": {"t": {"inputs": false}}}',
            "inputs empty string": '{"tests": {"t": {"inputs": ""}}}',
            "inputs empty mapping": '{"tests": {"t": {"inputs": {}}}}',
        }
        for label, text in cases.items():
            with self.subTest(label), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                if text is not None:
                    self.write_legacy(root, text)
                with self.assertRaises(step.ScriptInputsError):
                    step.declared_script_inputs(root)
                # Control: the same root with a valid inventory reads.
                self.write_legacy(root, '{"tests": {"t": {"inputs": ["x/"]}}}')
                self.assertEqual(step.declared_script_inputs(root), {"t": ["x"]})

    def test_inconsistent_fragment_directory_raises(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / step.SCRIPT_INPUTS_LIST / "tests").mkdir(parents=True)
            (root / step.SCRIPT_INPUTS_LIST / "tests" / "t.json").write_text("{}", encoding="utf-8")
            with self.assertRaises(step.ScriptInputsError):
                step.declared_script_inputs(root)

    def test_select_records_the_error_and_keeps_rule_checks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.write_legacy(root, "{")
            plan = step.select(Path(tmp) / "build", ["pulp.lock"],
                               {"vellum-version-gate": {"tools"}}, root=root)
            self.assertIn("declared-input inventory", plan["script_inputs_error"])
            self.assertEqual(plan["tests"], ["vellum-version-gate"])
            # Control: a valid empty inventory records no error.
            self.write_legacy(root, '{"tests": {}}')
            plan = step.select(Path(tmp) / "build", ["pulp.lock"],
                               {"vellum-version-gate": {"tools"}}, root=root)
            self.assertNotIn("script_inputs_error", plan)

    def test_main_fails_on_an_inventory_error(self) -> None:
        def run(error: str) -> int:
            plan = {"changed": 1, "mode": "focused", "reason": "r", "families": {},
                    "tests": ["a"], "merge_only": []}
            if error:
                plan["script_inputs_error"] = error
            results = {"passed": ["a"], "failed": [], "skipped": [], "notrun": [],
                       "excluded_or_absent": [], "seconds": 1.0}
            with mock.patch.object(step, "diff_paths", return_value=["x.py"]), \
                    mock.patch.object(step, "inventory_tests", return_value={"a": set()}), \
                    mock.patch.object(step, "select", return_value=plan), \
                    mock.patch.object(step, "run_budgeted", return_value=results), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                code = step.main(["--build-dir", "/nonexistent"])
            self.output = out.getvalue()
            return code
        self.assertEqual(run("test/ctest_script_inputs: cannot read"), 1)
        self.assertIn("declared script inputs unreadable", self.output)
        self.assertEqual(run(""), 0)


class ConfiguredOnlyTests(unittest.TestCase):
    """A tree that was configured and not built runs only the script tests the diff's inputs name."""

    NAMES = {"reads-x": set(), "fast": {"pr-fast"}, "guard": {"pr-guard"}, "reads-y": set(),
             "Compiled case": set()}

    def _root(self, tmp: str) -> Path:
        import script_inputs_store
        root = Path(tmp)
        script_inputs_store.write_path(root / step.SCRIPT_INPUTS_LIST, {"tests": {
            name: {"inputs": inputs} for name, inputs in (
                ("reads-x", ["tools/deps/x.py"]), ("fast", ["tools/deps/x.py"]),
                ("guard", ["tools/deps/x.py"]), ("absent", ["tools/deps/x.py"]),
                ("reads-y", ["tools/deps/y"]))}})
        return root

    def test_it_selects_by_declared_input_and_leaves_the_other_tiers_out(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = self._root(tmp)
            for path, expected in (("tools/deps/x.py", ["reads-x"]), ("tools/deps/y/z.json", ["reads-y"]),
                                   ("core/a.cpp", []), ("tools/deps/x.pyc", [])):
                with self.subTest(path=path):
                    plan = step.select_configured([path], self.NAMES, root)
                    self.assertEqual(plan["tests"], expected)

    def _main(self, plan: dict, results: dict, verdicts: dict | None = None,
              deferred: dict | None = None) -> int:
        out = io.StringIO()
        full = {"passed": [], "failed": [], "skipped": [], "notrun": [], "excluded_or_absent": [],
                "seconds": 1.0, **results}
        with mock.patch.object(step, "diff_paths", return_value=["x.py"]), \
                mock.patch.object(step, "inventory_tests", return_value={}), \
                mock.patch.object(step, "select", side_effect=AssertionError("the built-tree selection")), \
                mock.patch.object(step, "select_configured", return_value=plan), \
                mock.patch.object(step, "tests_needing_targets", return_value=deferred or {}), \
                mock.patch.object(step, "declared_build_artifacts", return_value=frozenset()), \
                mock.patch.object(step, "run_budgeted", return_value=full) as self.run_budgeted, \
                mock.patch.object(step, "label_base_failures", return_value=verdicts or {}), \
                contextlib.redirect_stdout(out):
            code = step.main(["--build-dir", "/nonexistent", "--configured-only"])
        self.output = out.getvalue()
        return code

    PLAN = {"changed": 1, "mode": "configured-only", "reason": "r", "families": {}, "tests": ["a", "b"]}

    def test_only_a_failure_of_this_change_fails_the_step(self) -> None:
        self.assertEqual(self._main(self.PLAN, {"failed": ["a"]}, {"a": (False, "passes on base")}), 1)
        # A test that fails for want of a build fails on the base too.
        self.assertEqual(self._main(self.PLAN, {"failed": ["a"]}, {"a": (True, "same on base")}), 0)
        for state in ("skipped", "notrun", "excluded_or_absent"):
            with self.subTest(state=state):
                self.assertEqual(self._main(self.PLAN, {state: ["a"]}), 0)
        self.assertEqual(self._main(self.PLAN, {"unbuilt": {"a": "/b/lib.a"}}), 0)
        self.assertIn("let the merge queue run it", self.output)

    def test_a_test_that_needs_a_built_target_is_not_run(self) -> None:
        self.assertEqual(self._main(self.PLAN, {}, deferred={"b": {"pulp-cli"}}), 0)
        self.assertEqual(self.run_budgeted.call_args.args[1], ["a"])
        self.assertIn("NOT CHECKED here: b (needs targets pulp-cli built; the merge queue runs it)",
                      self.output)

    def test_a_failure_that_cannot_be_compared_says_to_check_main_first(self) -> None:
        self.assertEqual(self._main(self.PLAN, {"failed": ["a"]}, {"a": (False, step.NO_CHECKOUT_FILE)}), 1)
        self.assertIn("::a may already fail on main; check main first.", self.output)
        self._main(self.PLAN, {"failed": ["a"]}, {"a": (False, "passes on base")})
        self.assertNotIn("check main first", self.output)

    def test_the_job_summary_names_every_test_left_out(self) -> None:
        late = [f"late-{n}" for n in range(60)]
        with tempfile.TemporaryDirectory() as tmp:
            page = Path(tmp) / "summary.md"
            with mock.patch.dict(os.environ, {"GITHUB_STEP_SUMMARY": str(page)}):
                self._main(self.PLAN, {"passed": ["a"], "skipped": late}, deferred={"b": {"pulp-cli"}})
                text = page.read_text(encoding="utf-8")
                for test in late:
                    self.assertIn(f"- `{test}`: the time limit was reached\n", text)
                self.assertIn("- `b`: needs a build\n", text)
                self.assertNotIn("`a`", text)
                page.unlink()
                self._main(self.PLAN, {"passed": ["a", "b"]})
                self.assertFalse(page.exists())

    def test_an_unreadable_inventory_fails_the_step(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            plan = step.select_configured(["x.py"], self.NAMES, Path(tmp))
        self.assertEqual(plan["tests"], [])
        self.assertEqual(self._main(plan, {}), 1)


class RequiredInputCheckTests(unittest.TestCase):
    """A check a path rule selects must be registered and execute."""

    GATE = "vellum-version-gate"

    def _main(self, names: dict, results: dict, argv: list[str] | None = None) -> int:
        plan = {"changed": 1, "mode": "focused", "reason": "r", "families": {},
                "tests": [self.GATE] if self.GATE in names else [],
                "merge_only": [self.GATE] if self.GATE in names else [],
                "required_input_tests": [self.GATE]}
        full = {"passed": [], "failed": [], "skipped": [], "notrun": [],
                "excluded_or_absent": [], "seconds": 1.0}
        full.update(results)
        with mock.patch.object(step, "diff_paths", return_value=["pulp.lock"]), \
                mock.patch.object(step, "inventory_tests", return_value=names), \
                mock.patch.object(step, "select", return_value=plan), \
                mock.patch.object(step, "run_budgeted", return_value=full), \
                mock.patch.object(step, "label_base_failures", return_value={}), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            code = step.main(["--build-dir", "/nonexistent"] + (argv or []))
        self.output = out.getvalue()
        return code

    def test_passed_check_is_green(self) -> None:
        self.assertEqual(self._main({self.GATE: set()}, {"passed": [self.GATE]}), 0)

    def test_unregistered_check_fails(self) -> None:
        self.assertEqual(self._main({"other": set()}, {}), 1)
        self.assertIn("not registered in this build: vellum-version-gate", self.output)

    def test_retired_check_is_not_required(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            retired = Path(tmp) / "retired.txt"
            retired.write_text(f"{self.GATE}\n", encoding="utf-8")
            self.assertEqual(self._main({"other": set()}, {}, ["--retired-file", str(retired)]), 0)

    def test_excluded_absent_or_self_skipped_check_fails(self) -> None:
        for key in ("excluded_or_absent", "notrun"):
            with self.subTest(key):
                self.assertEqual(self._main({self.GATE: set()}, {key: [self.GATE]}), 1)
                self.assertIn("did not execute", self.output)
        with self.subTest("no result at all"):
            self.assertEqual(self._main({self.GATE: set()}, {}), 1)

    def test_check_failure_is_reported_once_as_a_failure(self) -> None:
        self.assertEqual(self._main({self.GATE: set()}, {"failed": [self.GATE]}), 1)
        self.assertNotIn("did not execute", self.output)

    def test_check_another_lane_runs_is_satisfied(self) -> None:
        self.assertEqual(self._main({self.GATE: {step.PR_FAST_LABEL}}, {}), 1)

    def test_fast_lane_result_on_this_head_is_satisfied(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            report = Path(tmp) / "fast.junit.xml"
            report.write_text(
                '<testsuite tests="1"><testcase name="vellum-version-gate"/></testsuite>\n',
                encoding="utf-8")
            self.assertEqual(self._main({self.GATE: {step.PR_FAST_LABEL}}, {},
                                        ["--fast-junit", str(report)]), 0)

    def test_select_keeps_the_requirement_when_inventory_lacks_the_check(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            plan = step.select(Path(tmp), ["pulp.lock"], {"other": set()}, root=REPO)
        self.assertEqual(plan["required_input_tests"], [self.GATE])
        self.assertNotIn(self.GATE, plan["tests"])


class GitPathSpellingTests(unittest.TestCase):
    """Paths Git would quote reach the selector literally."""

    def test_quoted_paths_reach_the_vellum_predicate(self) -> None:
        path = 'docs/naïve "vellum" notes.md'
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            git = lambda *a: subprocess.run(["git", "-C", tmp, "-c", "core.quotePath=true", *a],  # noqa: E731
                                            check=True, capture_output=True, text=True,
                                            encoding="utf-8").stdout
            git("init", "-q")
            (repo / "base.txt").write_text("x\n", encoding="utf-8")
            git("add", "base.txt")
            git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "base")
            (repo / "docs").mkdir()
            (repo / path).write_text("Vellum\n", encoding="utf-8")
            git("add", "--", path)
            git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "head")
            # Control: line-mode output spells the path quoted and escaped.
            line_mode = git("diff", "--name-only", "HEAD^", "HEAD").splitlines()
            self.assertNotIn(path, line_mode)
            paths = step.diff_paths("HEAD^", "HEAD", repo)
        self.assertEqual(paths, [path])
        self.assertTrue(step.vellum_version_gate.reads_path(paths[0]))
        self.assertIn("vellum-version-gate", step.script_input_rule_tests(paths))

    def test_carriage_return_in_git_path_reaches_both_readers(self) -> None:
        path = "test/fixture\rname.txt"
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            git = lambda *a: subprocess.run(["git", "-C", tmp, *a], check=True,
                                            capture_output=True).stdout  # noqa: E731
            git("init", "-q")
            (repo / "base.txt").write_text("x\n", encoding="utf-8")
            git("add", "base.txt")
            subprocess.run(["git", "-C", tmp, "-c", "user.name=t", "-c",
                            "user.email=t@t", "commit", "-qm", "base"], check=True)
            (repo / "test").mkdir()
            (repo / path).write_text("x\n", encoding="utf-8")
            git("add", "--", path)
            subprocess.run(["git", "-C", tmp, "-c", "user.name=t", "-c",
                            "user.email=t@t", "commit", "-qm", "head"], check=True)
            paths = step.diff_paths("HEAD^", "HEAD", repo)
            changes = step.changed_lines("HEAD^", "HEAD", paths, repo)
        self.assertEqual(paths, [path])
        self.assertIn(path, changes)

    def test_deleted_file_does_not_shift_later_paths(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            git = lambda *a: subprocess.run(["git", "-C", tmp, *a], check=True,  # noqa: E731
                                            capture_output=True)
            git("init", "-q")
            (repo / "test").mkdir()
            (repo / "test/a.txt").write_text("a\n", encoding="utf-8")
            (repo / "test/b.txt").write_text("b\n", encoding="utf-8")
            git("add", ".")
            git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "base")
            (repo / "test/a.txt").unlink()
            (repo / "test/b.txt").write_text("b2\n", encoding="utf-8")
            git("add", "-A")
            git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "head")
            paths = step.diff_paths("HEAD^", "HEAD", repo)
            changes = step.changed_lines("HEAD^", "HEAD", paths, repo)
        self.assertEqual(sorted(paths), ["test/a.txt", "test/b.txt"])
        self.assertEqual(changes["test/b.txt"], ({1}, ["b"]))
        self.assertNotIn("test/a.txt", changes)


if __name__ == "__main__":
    unittest.main()
