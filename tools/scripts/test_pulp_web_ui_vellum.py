#!/usr/bin/env python3
"""pulp_add_web_ui() on a Vellum SDK: what it asks of the SDK's helper, and what it refuses.

Configures a small project with a stand-in for the SDK's package. No Emscripten.
"""
from __future__ import annotations

import pathlib
import re
import subprocess
import tempfile
import unittest

# A change to any of these runs this test.
DECLARED_SCRIPT_INPUTS = (
    "tools/cmake/PulpWebOptions.cmake", "tools/cmake/PulpWebUi.cmake", "integrations/pulp-vellum/cmake/PulpWebUiVellum.cmake",
    "examples/web-demos/super-convolver-ui/CMakeLists.txt", "examples/web-demos/wasm-build/browser-test/CMakeLists.txt")
ROOT = pathlib.Path(__file__).resolve().parents[2]
PROJECT = """cmake_minimum_required(VERSION 3.24)
project(web_ui CXX)
include("{root}/tools/cmake/PulpWebUi.cmake")
pulp_add_web_ui(Editor ENTRY entry.cpp INCLUDES more ASSETS a.wav b.wav)
get_target_property(_definitions Editor COMPILE_DEFINITIONS)
message(STATUS "definitions=${{_definitions}}")
"""
PACKAGE = """function(vellum_add_web_editor name)
    message(STATUS "helper=${name};${ARGN}")
    add_library(${name} STATIC entry.cpp)
endfunction()
"""


class WebUiFromVellum(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name)
        files = {"CMakeLists.txt": PROJECT.format(root=ROOT.as_posix()), "entry.cpp": "",
                 "choc/text/choc_JSON.h": "",
                 "sdk/lib/cmake/VellumWebView/VellumWebViewConfig.cmake": PACKAGE}
        for name, text in files.items():
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")

    def configure(self, project: str = "", **changes: str) -> tuple[int, str]:
        options = {"EMSCRIPTEN": "1", "PULP_WEB_UI": "ON", "PULP_WEB_UI_FROM_VELLUM": "ON",
                   "VellumWebView_ROOT": f"{self.root}/sdk", "PULP_WEBUI_CHOC_INCLUDE": str(self.root), **changes}
        build = tempfile.mkdtemp(dir=self.root)
        result = subprocess.run(
            ["cmake", "-S", str(ROOT / project) if project else str(self.root), "-B", build,
             *(f"-D{name}={value}" for name, value in options.items())],
            text=True, encoding="utf-8", capture_output=True, check=False)
        return result.returncode, " ".join((result.stdout + result.stderr).split())

    def test_the_editor_is_handed_to_the_sdk_helper(self) -> None:
        code, output = self.configure()
        self.assertEqual(code, 0, output)
        call = re.search(r"helper=(\S+)", output).group(1).split(";")
        self.assertEqual(call[:3], ["Editor", "SOURCES", "entry.cpp"])
        self.assertEqual(call[call.index("ASSETS"):], ["ASSETS", "a.wav", "b.wav"])
        exports = call[call.index("EXPORTED_FUNCTIONS") + 1:call.index("ASSETS")]
        listed = re.search(r"_PULP_WEBUI_EXPORTED_FUNCTIONS\s+\"\[(.*?)\]\"",
                           (ROOT / "tools/cmake/PulpWebUi.cmake").read_text(encoding="utf-8")).group(1)
        self.assertEqual({"malloc", "free", *exports}, {name.strip("'").lstrip("_") for name in listed.split(",")})
        for source in call[3:call.index("EXPORTED_FUNCTIONS")]:
            self.assertTrue(pathlib.Path(source).is_file(), source)
            self.assertNotRegex(source, r"/core/(view|canvas|render)/|/legacy-platform-hosts/")
        self.assertIn("definitions=PULP_WEB_UI_VELLUM_SPELLING=1", output)

    def test_what_a_vellum_sdk_cannot_do_is_an_error(self) -> None:
        for changes, message in (({"PULP_WEBUI_SKIA_SIMD": "ON"}, "carries no SIMD Skia"),
                                 ({"VellumWebView_ROOT": "/absent"}, "VellumWebView"),
                                 ({"PULP_WEBUI_CHOC_INCLUDE": "/absent"}, "PULP_WEBUI_CHOC_INCLUDE"),
                                 ({"PULP_WEB_UI": "OFF"}, "Turn PULP_WEB_UI on"),
                                 ({"project": "examples/web-demos/super-convolver-ui",
                                   "PULP_WEBUI_GANESH_TEST": "ON"}, "PULP_WEBUI_GANESH_TEST tests Pulp's own"),
                                 ({"project": "examples/web-demos/wasm-build/browser-test"},
                                  "Vellum has its own copy")):
            with self.subTest(message):
                code, output = self.configure(**changes)
                self.assertNotEqual(code, 0)
                self.assertIn(message, output)


if __name__ == "__main__":
    unittest.main()
