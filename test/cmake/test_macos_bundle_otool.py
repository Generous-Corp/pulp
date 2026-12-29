"""Exercise the macOS bundle scanners and installed SDK package."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

CMAKE = sys.argv.pop(1) if len(sys.argv) > 1 else "cmake"
SOURCE = (Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1
          else Path(__file__).resolve().parents[2])
MODULES = SOURCE / "tools/cmake"


def run(*args, **kwargs):
    return subprocess.run(args, encoding="utf-8", capture_output=True, **kwargs)


class MacOSBundleTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name)
        cls.runtime = cls.root / "libfixture.dylib"
        cls.image = cls.root / "Fixture (Pulp)"
        library = cls.root / "library.c"
        plugin = cls.root / "plugin.c"
        library.write_text("int fixture(void) { return 1; }\n", encoding="utf-8")
        plugin.write_text("extern int fixture(void); int use_fixture(void) { return fixture(); }\n",
                          encoding="utf-8")
        subprocess.run(["cc", "-dynamiclib", library, "-o", cls.runtime,
                        "-install_name", "@rpath/libfixture.dylib"], check=True)
        subprocess.run(["cc", "-bundle", plugin, cls.runtime, "-o", cls.image,
                        "-Wl,-rpath,@loader_path"], check=True)

    def setUp(self):
        temp = tempfile.TemporaryDirectory(dir=self.root)
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)
        self.bundle = self.directory / "Fixture (Pulp).component"
        self.macos = self.bundle / "Contents/MacOS"
        self.macos.mkdir(parents=True)
        self.binary = self.macos / self.image.name
        shutil.copyfile(self.image, self.binary)
        (self.macos / "LICENSE").write_text("Resource fixture\n", encoding="utf-8")

    def check_bundle(self, **kwargs):
        return run(sys.executable, MODULES / "scripts/check_bundle_relocatable.py",
                   self.bundle, "--strict", **kwargs)

    def test_missing_and_staged_runtime(self):
        result = self.check_bundle()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("libfixture.dylib is missing", result.stderr)
        shutil.copyfile(self.runtime, self.macos / self.runtime.name)
        result = self.check_bundle()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_otool_read_errors(self):
        for option in ("-l", "-L"):
            for status in (0, 42):
                with self.subTest(option=option, status=status):
                    # Use real otool for the other option and fail only this read.
                    otool = self.directory / "otool"
                    otool.write_text(
                        f'#!/bin/sh\nfor arg do\n  if [ "$arg" = "{option}" ]; then\n'
                        f'    echo "fixture read failure"\n    exit {status}\n  fi\ndone\n'
                        'exec /usr/bin/otool "$@"\n', encoding="utf-8")
                    otool.chmod(0o755)
                    env = dict(os.environ, PATH=f"{self.directory}:{os.environ['PATH']}")
                    result = self.check_bundle(env=env)
                    self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                    self.assertIn("fixture read failure", result.stderr)
                    self.assertIn(self.binary.name, result.stderr)

    def stage(self):
        return run(CMAKE, f"-DPULP_LINKED_IMAGE={self.binary}",
                   f"-DPULP_LINKED_RUNTIME={self.runtime}",
                   f"-DPULP_LINKED_RUNTIME_NAME={self.runtime.name}",
                   f"-DPULP_STAGING_DIR={self.macos}",
                   f"-DPULP_STAGING_OWNERSHIP_DIR={self.directory / 'owners'}",
                   "-DPULP_STAGING_LABEL=fixture",
                   "-P", MODULES / "PulpStageMachOLinkedRuntime.cmake")

    def test_stage_runtime(self):
        result = self.stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual((self.macos / self.runtime.name).read_bytes(),
                         self.runtime.read_bytes())

    def test_named_runtime_and_peer_are_read(self):
        named_runtime = self.directory / "libfixture.dylib (Pulp)"
        shutil.copyfile(self.runtime, named_runtime)
        self.runtime = named_runtime
        result = self.stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        staged = self.macos / named_runtime.name
        self.assertTrue(staged.exists())
        shutil.copyfile(self.binary, self.macos / "Peer (Pulp)")
        shutil.copyfile("/usr/bin/true", self.binary)
        result = self.stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(staged.exists(), "the peer still loads the staged runtime")

    def test_stage_rejects_unreadable_image(self):
        self.binary.write_bytes(self.image.read_bytes()[:4])
        result = self.stage()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("otool -L failed", result.stderr)

    def test_release_scan_reads_named_binary(self):
        policy = self.directory / "markers.json"
        policy.write_text(json.dumps({
            "schema": "dev.pulp.release/forbidden-markers@1",
            "gates": {"fixture": "Dependency scan fixture."},
            "markers": [{"id": "fixture.runtime", "kind": "dependency",
                         "pattern": "@rpath/libfixture.dylib", "gates": ["fixture"],
                         "reason": "Detect the runtime linked by the fixture."}],
        }), encoding="utf-8")
        result = run(CMAKE, f"-DBIN={self.binary}", f"-DLIST={policy}",
                     "-DGATES=fixture", "-P", MODULES / "PulpReleaseArtifactScan.cmake")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("forbidden marker(s) present", result.stderr)
        self.assertIn("@rpath/libfixture.dylib", result.stdout + result.stderr)


class InstalledPackageTests(unittest.TestCase):
    def test_vellum_provider_registered_once(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            prefix = root / "sdk"
            package = prefix / "lib/cmake/Pulp"
            package.mkdir(parents=True)
            for module in MODULES.glob("Pulp*.cmake"):
                shutil.copyfile(module, package / module.name)
            shutil.copyfile(SOURCE / "tools/deps/min_os.json", package / "min_os.json")
            editor = SOURCE / "integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake"
            shutil.copyfile(editor, package / editor.name)
            (package / "PulpTargets.cmake").write_text(
                "add_library(Pulp::format INTERFACE IMPORTED)\n", encoding="utf-8")
            sheen = prefix / "lib/cmake/SheenBidi"
            sheen.mkdir()
            (sheen / "SheenBidiConfig.cmake").write_text("", encoding="utf-8")
            vellum = prefix / "share/pulp/vellum-sdk/fixture/sdk/lib/cmake/Vellum"
            vellum.mkdir(parents=True)
            (vellum / "VellumConfig.cmake").write_text(
                "add_library(Vellum::SkiaDawnProvider SHARED IMPORTED)\n", encoding="utf-8")
            (root / "CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.24)
project(installed_provider LANGUAGES C)
include(CMakePackageConfigHelpers)
set(CMAKE_INSTALL_LIBDIR lib)
set(PULP_SYSTEM_ICU OFF)
set(PULP_SDK_HAS_VELLUM_BRIDGE ON)
set(PULP_SDK_HAS_THREEJS_RUNTIME OFF)
set(prefix "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
configure_package_config_file("${PULP_TEMPLATE}"
    "${prefix}/lib/cmake/Pulp/PulpConfig.cmake"
    INSTALL_PREFIX "${prefix}" INSTALL_DESTINATION lib/cmake/Pulp)
find_package(Pulp CONFIG REQUIRED PATHS "${prefix}" NO_DEFAULT_PATH)
if(NOT TARGET Vellum::SkiaDawnProvider)
    message(FATAL_ERROR "Fixture Vellum provider was not found")
endif()
function(expect_single_provider)
    get_property(targets GLOBAL PROPERTY PULP_MACHO_LINKED_RUNTIME_DEPENDENCY_TARGETS)
    if(NOT targets STREQUAL "Vellum::SkiaDawnProvider")
        message(FATAL_ERROR "Expected one registered Vellum provider, got '${targets}'")
    endif()
endfunction()
expect_single_provider()
pulp_register_macho_linked_runtime_dependency_target(Vellum::SkiaDawnProvider)
expect_single_provider()
""", encoding="utf-8")
            result = run(CMAKE, "-S", root, "-B", root / "build",
                         f"-DPULP_TEMPLATE={MODULES / 'PulpConfig.cmake.in'}")
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
