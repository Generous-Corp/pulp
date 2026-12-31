#!/usr/bin/env python3
"""vellum_suite_lane.py: the accounting check, the respelling, the blocker
scan and the generated lane project."""

from __future__ import annotations

import contextlib
import io
import json
import re
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import vellum_suite_lane as lane  # noqa: E402

RETIRED = """
set(PULP_VELLUM_IN_TREE_RETIRED_TESTS
    "pulp-test-a|pulp-ui"
    "pulp-test-b|design-import"
    "pulp-test-c|respell:source:test/test_c.cpp"
    "pulp-test-d|gate-inventory"
)
"""


class AccountTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.list = Path(self.tmp.name) / "list.cmake"
        self.list.write_text(RETIRED, encoding="utf-8")

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_only_ui_reasons_are_accounted(self) -> None:
        self.assertEqual(lane.retired_ui_suites(self.list), {"pulp-test-a": "pulp-ui", "pulp-test-b": "design-import"})

    def test_an_option_gated_entry_is_still_retired(self) -> None:
        self.list.write_text('set(_l\n    "pulp-test-gpu|pulp-ui|PULP_ENABLE_GPU"\n'
                             '    "pulp-test-mac-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"\n'
                             '    "pulp-test-cli|control-full:pulp-standalone"\n)\n',
                             encoding="utf-8")
        self.assertEqual(lane.retired_ui_suites(self.list),
                         {"pulp-test-gpu": "pulp-ui", "pulp-test-mac-gpu": "pulp-ui"})

    def test_complete_manifest_passes(self) -> None:
        manifest = {"pulp-test-a": {"disposition": "lane"}, "pulp-test-b": {"disposition": "lane-queued"}}
        self.assertEqual(lane.account(lane.retired_ui_suites(self.list), manifest, gate=False), [])

    def test_a_suite_with_no_disposition_fails(self) -> None:
        errors = lane.account(lane.retired_ui_suites(self.list), {"pulp-test-a": {"disposition": "lane"}}, False)
        self.assertTrue(any("pulp-test-b" in e and "no disposition" in e for e in errors), errors)

    def test_a_stale_entry_fails(self) -> None:
        manifest = {"pulp-test-a": {"disposition": "lane"}, "pulp-test-b": {"disposition": "lane"},
                    "pulp-test-gone": {"disposition": "lane"}}
        errors = lane.account(lane.retired_ui_suites(self.list), manifest, False)
        self.assertTrue(any("pulp-test-gone" in e and "stale" in e for e in errors), errors)

    def test_unknown_disposition_and_missing_note_fail(self) -> None:
        manifest = {"pulp-test-a": {"disposition": "maybe"}, "pulp-test-b": {"disposition": "covered-elsewhere"}}
        errors = lane.account(lane.retired_ui_suites(self.list), manifest, False)
        self.assertTrue(any("unknown disposition" in e for e in errors), errors)
        self.assertTrue(any("needs a note" in e for e in errors), errors)

    def test_the_gate_refuses_waiting_suites(self) -> None:
        manifest = {"pulp-test-a": {"disposition": "lane"}, "pulp-test-b": {"disposition": "triage-pending"}}
        retired = lane.retired_ui_suites(self.list)
        self.assertEqual(lane.account(retired, manifest, gate=False), [])
        self.assertTrue(any("still triage-pending" in e for e in lane.account(retired, manifest, gate=True)))

    def test_the_repository_manifest_accounts_for_every_retired_suite(self) -> None:
        self.assertEqual(lane.account(lane.retired_ui_suites(), lane.load_manifest(), gate=False), [])


class RespellTests(unittest.TestCase):
    def test_includes_namespaces_and_using(self) -> None:
        source = ('#include <pulp/view/view.hpp>\n#include "pulp/canvas/canvas.hpp"\n'
                  "#include <pulp/runtime/log.hpp>\nusing namespace pulp;\n"
                  "pulp::view::View v; pulp::state::StateStore s; pulp::runtime::Clock c;\n"
                  "namespace pulp::view { void f(); }\n")
        out = lane.respell(source)
        self.assertIn("#include <vellum/view/view.hpp>", out)
        self.assertIn('#include "vellum/canvas/canvas.hpp"', out)
        self.assertIn("#include <pulp/runtime/log.hpp>", out)
        self.assertIn("using namespace pulp;\nusing namespace vellum;", out)
        self.assertIn("vellum::view::View v; vellum::state::StateStore s; pulp::runtime::Clock c;", out)
        self.assertIn("namespace vellum::view {", out)

    def test_vellum_namespaces_are_aliased_inside_pulp(self) -> None:
        out = lane.respell("namespace pulp::test {\ninline view::KeyEvent k(canvas::Canvas& c);\n}\n")
        self.assertIn("namespace pulp::test {\nnamespace view = ::vellum::view; namespace canvas = ::vellum::canvas;", out)
        self.assertNotIn("namespace view =", lane.respell("namespace pulp::test { int x; }\n"))

    def test_blocker_scan(self) -> None:
        self.assertEqual(lane.blockers(["#include <pulp/render/skia_surface.hpp>\n"]), ["vellum-side-render"])
        self.assertEqual(lane.blockers(["SkString s;\nauto t = SkString(\"x\");\n"]), ["vellum-side-skia"])
        self.assertEqual(lane.blockers(['#include "include/core/SkCanvas.h"\n']), ["vellum-side-skia"])
        self.assertEqual(lane.blockers(["#include <pulp/view/view.hpp>\nSkiaThing x;\n"]), [])

    def test_audio_respelling_moves_legacy_svg_declarations_to_provider_namespace(self) -> None:
        source = ('#include <pulp/view/musical_typing_keyboard.hpp>\n'
                  'namespace pulp::view::detail { const char* musical_typing_typing_svg_b64(); }\n')
        out = lane.respell(source)
        self.assertIn("#include <pulp/vellum_audio/musical_typing_keyboard.hpp>", out)
        self.assertIn("namespace pulp::vellum_audio::detail", out)
        self.assertNotIn("namespace vellum::view::detail", out)


class GenerateTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        src = self.root / "src"
        (src / "test/harness").mkdir(parents=True)
        (src / "test/test_a.cpp").write_text(
            '#include <pulp/view/view.hpp>\n#include "harness/h.hpp"\nint a = 1;\n', encoding="utf-8")
        (src / "test/harness/h.hpp").write_text("#include <pulp/canvas/canvas.hpp>\n", encoding="utf-8")
        (src / "test/harness/h.cpp").write_text('#include "harness/h.hpp"\n', encoding="utf-8")
        (src / "test/test_r.cpp").write_text("#include <pulp/render/gpu_surface.hpp>\n", encoding="utf-8")
        self.reg = self.root / "reg.json"
        self.reg.write_text(json.dumps({
            "schema": lane.REGISTRATIONS_SCHEMA, "source_dir": str(src),
            "suites": {
                "pulp-test-a": {"name": "pulp-test-a", "directory": str(src / "test"),
                                "sources": [str(src / "test/test_a.cpp"), str(src / "test/harness/h.cpp")],
                                "libraries": ["pulp::view"], "include_dirs": [],
                                "compile_definitions": ['FIX="/x"'], "test_spec": ""},
                "pulp-test-r": {"name": "pulp-test-r", "directory": str(src / "test"),
                                "sources": [str(src / "test/test_r.cpp")], "libraries": [],
                                "include_dirs": [], "compile_definitions": [], "test_spec": ""},
            }}), encoding="utf-8")

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_lane_suites_are_respelt_with_their_registration(self) -> None:
        out = self.root / "out"
        built = lane.generate(self.reg, {"pulp-test-a": {"disposition": "lane"},
                                         "pulp-test-r": {"disposition": "lane-queued"}},
                              out, self.root / "catch2")
        self.assertEqual(built, ["pulp-test-a"])
        suites = json.loads((out / "suites.json").read_text(encoding="utf-8"))
        self.assertEqual([s["name"] for s in suites], ["pulp-test-a"])
        src = self.root / "src"
        self.assertEqual(suites[0]["definitions"], ['FIX="/x"', f'PULP_SOURCE_DIR="{src.as_posix()}"'])
        # The originals' directories, so their quoted relative includes resolve.
        self.assertIn(str(src / "test"), suites[0]["include_dirs"])
        self.assertIn(str(src / "test/harness"), suites[0]["include_dirs"])
        self.assertEqual(len(suites[0]["sources"]), 2)
        respelt = (out / suites[0]["sources"][0]).read_text(encoding="utf-8")
        self.assertIn("#include <vellum/view/view.hpp>", respelt)
        # The test-local header is respelt into the overlay that shadows it.
        self.assertIn("vellum/canvas/canvas.hpp", (out / "overlay/harness/h.hpp").read_text(encoding="utf-8"))
        self.assertIn("find_package(Pulp CONFIG REQUIRED)", (out / "CMakeLists.txt").read_text(encoding="utf-8"))

    def test_a_lane_suite_with_a_blocker_is_refused(self) -> None:
        with self.assertRaisesRegex(lane.LaneError, "pulp-test-r: marked lane, but the scan finds vellum-side-render"):
            lane.generate(self.reg, {"pulp-test-r": {"disposition": "lane"}}, self.root / "out", self.root / "c")

    def test_a_lane_suite_with_no_registration_is_refused(self) -> None:
        with self.assertRaisesRegex(lane.LaneError, "no recorded registration"):
            lane.generate(self.reg, {"pulp-test-x": {"disposition": "lane"}}, self.root / "out", self.root / "c")

    def test_cases_newer_than_the_pinned_vellum_are_left_out_and_named(self) -> None:
        guard, (header, _) = next(iter(lane.NEWER_API.items()))
        source = self.root / "src/test/test_a.cpp"
        source.write_text(f"int old_case;\n#ifndef {guard}\nint new_case;\n#endif\n", encoding="utf-8")
        build = self.root / "build"
        build.mkdir()
        sdk = self.root / "sdk"
        (build / "CMakeCache.txt").write_text(f"Vellum_DIR:PATH={sdk}/lib/cmake/Vellum\n", encoding="utf-8")
        include = lane.sdk_include_from_cache(build)
        manifest = {"pulp-test-a": {"disposition": "lane"}}

        def run() -> tuple[bool, str]:
            log = io.StringIO()
            with contextlib.redirect_stdout(log):
                lane.generate(self.reg, manifest, self.root / "out", self.root / "c", sdk_include=include)
            suites = json.loads((self.root / "out/suites.json").read_text(encoding="utf-8"))
            return guard in suites[0]["definitions"], log.getvalue()

        # Without the header nothing is known, so nothing is left out quietly.
        with self.assertRaisesRegex(lane.LaneError, "cannot tell what the pinned Vellum has"):
            run()
        (include / header).parent.mkdir(parents=True)
        (include / header).write_text("/// EditorCallScope is only named here.\n", encoding="utf-8")
        left_out, log = run()
        self.assertTrue(left_out)
        self.assertIn(f"NOT RUN: the cases of pulp-test-a under {guard}", log)
        (include / header).write_text("class EditorCallScope {\n};\n", encoding="utf-8")
        self.assertEqual(run(), (False, ""))

    def test_the_guards_in_the_tests_are_the_ones_the_lane_knows(self) -> None:
        # A misspelt guard would never be defined, so its cases would not build.
        sources = [(lane.REPO / path).read_text(encoding="utf-8") for path in (
            "test/test_view_lifecycle_contract.cpp", "test/test_widget_bridge_dispatch_global_key.cpp")]
        used = {name for text in sources for name in re.findall(r"\bPULP_LANE_VELLUM_LACKS_\w+", text)}
        self.assertEqual(used, set(lane.NEWER_API))

    def test_empty_lane_generates_a_zero_suite_guard(self) -> None:
        out = self.root / "empty-out"
        lane.generate(self.reg, {}, out, self.root / "catch2")
        cmake = (out / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("if(_count GREATER 0)", cmake)
        self.assertIn("endif()\n", cmake)

    def test_installed_lane_attaches_png_helper_only_to_affected_suites(self) -> None:
        cmake = lane._lane_cmake(self.root / "catch2", self.root / "src/test", self.root / "src")
        self.assertIn('if(APPLE AND (_name STREQUAL "pulp-test-auto-ui"', cmake)
        self.assertIn('OR _name STREQUAL "pulp-test-css-gradient-interpolation"', cmake)
        self.assertIn('"' + str(self.root / "src/test/png_rgba_decode_apple.cpp") + '"', cmake)
        self.assertEqual(cmake.count("png_rgba_decode_apple.cpp"), 1)
        self.assertEqual(cmake.count('"-framework ImageIO"'), 1)


if __name__ == "__main__":
    unittest.main()
