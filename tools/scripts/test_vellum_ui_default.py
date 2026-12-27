#!/usr/bin/env python3
"""Tests for which UI a build gets when nobody says.

PulpVellumUiDefault.cmake (a source build) and release_build_matrix.py (the
release legs and the required gate) each read ui_from_vellum_platforms and
pulp.lock. These run both on the same files and compare the answers.
"""

from __future__ import annotations

import json
import os
import subprocess
import tempfile
import unittest
import unittest.mock
from pathlib import Path

import release_build_matrix
from release_artifact_contents import DEFAULT_MATRIX_PATH, ContentError, ProductMatrix

DECLARED_SCRIPT_INPUTS = (
    "pulp.lock",
    "tools/cmake/PulpVellumLock.cmake",
    "tools/deps/pulp_lock.py",
    "tools/scripts/release_product_matrix.json",
)

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "tools/cmake/PulpVellumUiDefault.cmake"
CMAKE = os.environ.get("PULP_TEST_CMAKE", "cmake")
MODE = "PULP_UI_FROM_VELLUM_IN_TREE"
NEEDED = ("PULP_ENABLE_PULP_VELLUM", "PULP_ENABLE_PULP_VELLUM_AUDIO", "PULP_ENABLE_PULP_VELLUM_GRAPH")

# Release platform -> what CMake sees when it targets it.
TARGETS = {
    "darwin-arm64": ("Darwin", "arm64"),
    "darwin-x64": ("Darwin", "x86_64"),
    "linux-arm64": ("Linux", "aarch64"),
    "linux-x64": ("Linux", "x86_64"),
    "windows-arm64": ("Windows", "ARM64"),
    "windows-x64": ("Windows", "AMD64"),
}

SCRIPT = f"""cmake_minimum_required(VERSION 3.24)
include("{MODULE.as_posix()}")
pulp_vellum_ui_for_platform(rule)
message(STATUS "RESULT rule=${{rule}}")
pulp_default_vellum_ui()
foreach(name {MODE} {' '.join(NEEDED)})
    if(DEFINED ${{name}})
        message(STATUS "RESULT ${{name}}=${{${{name}}}}")
    endif()
endforeach()
"""


class DefaultCase(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="pulp-vellum-ui-default-")
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.script = self.base / "default.cmake"
        self.script.write_text(SCRIPT, encoding="utf-8")
        self.lock = self.base / "pulp.lock"
        self.matrix = self.base / "matrix.json"
        self.write(listed=["darwin-arm64"], locked=["darwin-arm64"])

    def write(self, *, listed: list[str], locked: list[str]) -> None:
        lock = json.loads((ROOT / "pulp.lock").read_text(encoding="utf-8"))
        entry = {"url": "https://example.invalid/sdk.tar.gz", "digest": "a" * 64,
                 "manifest_digest": "b" * 64}
        lock["vellum"]["sdk"] = {platform: entry for platform in locked}
        self.lock.write_text(json.dumps(lock), encoding="utf-8")
        matrix = json.loads(DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
        matrix["ui_from_vellum_platforms"] = listed
        self.matrix.write_text(json.dumps(matrix), encoding="utf-8")

    def cmake(self, *args: str, platform: str = "darwin-arm64",
              error: str | None = None) -> tuple[dict[str, str], str]:
        system, processor = TARGETS[platform]
        done = subprocess.run(
            [CMAKE, f"-DCMAKE_SYSTEM_NAME={system}", f"-DCMAKE_SYSTEM_PROCESSOR={processor}",
             f"-DPULP_VELLUM_LOCK_FILE={self.lock}", f"-DPULP_VELLUM_UI_MATRIX_FILE={self.matrix}",
             *args, "-P", str(self.script)],
            capture_output=True, text=True, encoding="utf-8", timeout=120)
        output = done.stdout + done.stderr
        if error is not None:
            self.assertNotEqual(done.returncode, 0, output)
            self.assertIn(error, " ".join(output.split()))
            return {}, output
        self.assertEqual(done.returncode, 0, output)
        results = [line.split("RESULT ", 1)[1] for line in output.splitlines() if "RESULT " in line]
        return dict(result.split("=", 1) for result in results), output


class RuleAgreement(DefaultCase):
    def answers(self) -> tuple[dict[str, str], dict[str, str]]:
        # Whether a release leg has a Vellum recipe is a release question; the
        # rule under test is the same for every platform.
        recipes = frozenset(TARGETS)
        matrix = ProductMatrix.load(self.matrix)
        with unittest.mock.patch.object(release_build_matrix, "VELLUM_UI_RECIPE_LEGS", recipes):
            python = {p: release_build_matrix.vellum_ui_mode(matrix, p, self.lock) for p in TARGETS}
        return {p: self.cmake(platform=p)[0]["rule"] for p in TARGETS}, python

    def test_a_platform_needs_the_list_and_the_lock(self) -> None:
        everything = list(TARGETS)
        cases = {
            "listed and locked": (["darwin-arm64"], ["darwin-arm64"], {"darwin-arm64"}),
            # The case a multi-platform lock creates.
            "every platform locked, one listed": (["darwin-arm64"], everything, {"darwin-arm64"}),
            "every platform listed, one locked": (everything, ["linux-x64"], {"linux-x64"}),
            "locked only": ([], everything, set()),
            "listed only": (everything, [], set()),
            "both everywhere": (everything, everything, set(everything)),
        }
        for name, (listed, locked, expected) in cases.items():
            with self.subTest(case=name):
                self.write(listed=listed, locked=locked)
                cmake, python = self.answers()
                self.assertEqual(cmake, python)
                self.assertEqual({p for p, mode in cmake.items() if mode == "ON"}, expected)

    def test_the_repository_files_agree_on_list_and_lock_intersection(self) -> None:
        self.lock, self.matrix = ROOT / "pulp.lock", DEFAULT_MATRIX_PATH
        self.assert_listed_platforms_are_on()

    def test_an_empty_policy_agrees_without_sdk_pins(self) -> None:
        self.write(listed=[], locked=[])
        self.assert_listed_platforms_are_on()

    def test_malformed_list_element_is_rejected_before_enabling_ui(self) -> None:
        self.write(listed=["darwin-arm64", "darwin-arm64;linux-x64"], locked=["darwin-arm64"])
        with self.assertRaisesRegex(ContentError, "not in the platform inventory"):
            ProductMatrix.load(self.matrix)
        self.cmake(error="not in the platform inventory")

    def assert_listed_platforms_are_on(self) -> None:
        cmake, python = self.answers()
        self.assertEqual(cmake, python)
        listed = set(ProductMatrix.load(self.matrix).ui_from_vellum_platforms)
        locked = set(json.loads(self.lock.read_text(encoding="utf-8"))["vellum"]["sdk"])
        self.assertEqual({p for p, mode in python.items() if mode == "ON"}, listed & locked)

    def test_a_listed_platform_without_a_pin_agrees(self) -> None:
        self.write(listed=["darwin-arm64"], locked=[])
        self.assert_listed_platforms_are_on()

    def test_invalid_matrix_json_is_refused(self) -> None:
        self.matrix.write_text("{invalid", encoding="utf-8")
        self.cmake(error="Invalid release matrix JSON")

    def test_an_unreadable_file_is_refused(self) -> None:
        matrix = ProductMatrix.load(self.matrix)
        self.lock.write_text('{"vellum": {}}', encoding="utf-8")
        with self.assertRaises(release_build_matrix.MatrixLegError):
            release_build_matrix.vellum_ui_mode(matrix, "darwin-arm64", self.lock)
        self.write(listed=["darwin-arm64"], locked=["darwin-arm64"])
        self.matrix.write_text("{}", encoding="utf-8")
        self.assertEqual(self.cmake()[0]["rule"], "OFF")


class SourceDefault(DefaultCase):
    def test_the_mode_brings_the_packages_it_needs(self) -> None:
        self.assertEqual(
            self.cmake()[0], {"rule": "ON", MODE: "ON", **dict.fromkeys(NEEDED, "ON")})

    def test_a_platform_the_rule_leaves_out_changes_nothing_else(self) -> None:
        self.assertEqual(self.cmake(platform="linux-x64")[0], {"rule": "OFF", MODE: "OFF"})

    def test_the_developers_mode_wins(self) -> None:
        self.assertEqual(self.cmake(f"-D{MODE}=OFF")[0], {"rule": "ON", MODE: "OFF"})
        on = self.cmake(f"-D{MODE}=ON", platform="linux-x64")[0]
        self.assertEqual(on, {"rule": "OFF", MODE: "ON", **dict.fromkeys(NEEDED, "ON")})

    def test_an_option_the_mode_cannot_be_combined_with_keeps_pulps_ui(self) -> None:
        for option in (*(f"{name}=OFF" for name in NEEDED),
                       "PULP_ENABLE_PULP_VELLUM_COMPONENTS=OFF",
                       "PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=ON"):
            with self.subTest(option=option):
                result, output = self.cmake(f"-D{option}")
                self.assertEqual(result[MODE], "OFF")
                self.assertIn(option.split("=")[0], output)
                # Nothing is turned on behind the developer's back.
                self.assertNotIn("ON", [v for k, v in result.items() if k in NEEDED])
        # Controls: the same options, set the way the mode wants them.
        for option in (f"{NEEDED[0]}=ON", "PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=OFF"):
            with self.subTest(control=option):
                self.assertEqual(self.cmake(f"-D{option}")[0][MODE], "ON")
        # The components package is only needed with the GPU on.
        without_gpu = self.cmake("-DPULP_ENABLE_PULP_VELLUM_COMPONENTS=OFF", "-DPULP_ENABLE_GPU=OFF")
        self.assertEqual(without_gpu[0][MODE], "ON")

    def test_an_explicit_mode_with_a_package_off_is_left_for_configure_to_refuse(self) -> None:
        result = self.cmake(f"-D{MODE}=ON", f"-D{NEEDED[1]}=OFF")[0]
        self.assertEqual((result[MODE], result[NEEDED[1]]), ("ON", "OFF"))


if __name__ == "__main__":
    unittest.main()
