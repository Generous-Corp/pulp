#!/usr/bin/env python3
"""Editor-host symbol census checks on planted Mach-O tool output.

Each check must hold for a correct library in either mirror spelling and fail
for the defect it exists to catch, so none of them can pass by matching
nothing.
"""

from __future__ import annotations

import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_symbols as cs  # noqa: E402


def results(spelling: str, undefined: list[str], exported: list[str]) -> dict[str, bool]:
    return {what.split(" (first:")[0]: ok
            for ok, what in cs.vellum_ui_checks(spelling, undefined, exported)}


BOUNDARY = ["slice_vellum_ui::KnobPanel::create(unsigned int, unsigned int, float, "
            "slice_vellum_ui::PanelCallbacks)"]


class ReferencesTheSdksMirror(unittest.TestCase):
    def test_a_vellum_sdk_library_that_references_vellum_view_passes(self):
        got = results("vellum", ["vellum::view::View::layout_children()",
                                 "typeinfo for vellum::view::View"], BOUNDARY)
        self.assertTrue(all(got.values()), got)

    def test_a_pulp_sdk_library_that_references_pulp_view_passes(self):
        got = results("pulp", ["pulp::view::View::layout_children()",
                               "vtable for pulp::canvas::Canvas"], BOUNDARY)
        self.assertTrue(all(got.values()), got)

    def test_a_vellum_sdk_library_that_reached_pulps_own_view_fails_both_ways(self):
        got = results("vellum", ["pulp::view::View::layout_children()"], BOUNDARY)
        self.assertFalse(got["vellum-ui: control - it references mirrored vellum::view names"])
        self.assertFalse(got["vellum-ui: references no pulp::view/canvas/render name"])

    def test_a_vellum_sdk_library_with_a_stray_pulp_reference_fails(self):
        got = results("vellum", ["vellum::view::View::layout_children()",
                                 "pulp::canvas::Canvas::fill_rect(float, float, float, float)"],
                      BOUNDARY)
        self.assertTrue(got["vellum-ui: control - it references mirrored vellum::view names"])
        self.assertFalse(got["vellum-ui: references no pulp::view/canvas/render name"])

    def test_a_pulp_sdk_library_that_references_only_vellum_names_fails_its_control(self):
        got = results("pulp", ["vellum::view::View::layout_children()"], BOUNDARY)
        self.assertFalse(got["vellum-ui: control - it references mirrored pulp::view names"])

    def test_a_library_that_references_no_mirror_at_all_fails_its_control(self):
        for spelling in cs.MIRROR_SPELLINGS:
            got = results(spelling, ["std::terminate()"], BOUNDARY)
            self.assertFalse(got[f"vellum-ui: control - it references mirrored {spelling}::view names"])


class ExportsNoMirroredSymbol(unittest.TestCase):
    EXPORT_CHECK = "vellum-ui: exports no mirrored UI symbol in either spelling"

    def test_an_export_in_either_spelling_fails_under_either_sdk(self):
        for sdk in cs.MIRROR_SPELLINGS:
            for leaked in ("vtable for vellum::view::Knob", "pulp::canvas::Color::rgba8(int, int, int)"):
                with self.subTest(sdk=sdk, leaked=leaked):
                    got = results(sdk, [f"{sdk}::view::View::layout_children()"], BOUNDARY + [leaked])
                    self.assertFalse(got[self.EXPORT_CHECK])

    def test_the_librarys_own_boundary_is_not_a_mirrored_export(self):
        got = results("vellum", ["vellum::view::View::layout_children()"], BOUNDARY)
        self.assertTrue(got[self.EXPORT_CHECK])


class MirrorBinding(unittest.TestCase):
    VIEW = "vellum::view::View::layout_children()"
    LEGACY = "libvellum-mirror-view-core-19a58d542efa"
    COMBINED = "libvellum-skia-dawn-provider-477808669dd1"

    def test_view_binding_passes_with_legacy_and_combined_sdk(self):
        for source in (self.LEGACY, self.COMBINED):
            with self.subTest(source=source):
                listing = (
                    f"                 (undefined) external __ZN6vellum4view4View15layout_childrenEv (from {source})\n"
                    "                 (undefined) external __ZN6vellum6canvas6Canvas9fill_rectEv "
                    "(from libvellum-mirror-canvas)\n"
                )
                demangled = f"{self.VIEW}\nvellum::canvas::Canvas::fill_rect()\n"
                with mock.patch.object(cs, "run", side_effect=[listing, demangled]) as run:
                    imports = cs.import_sources(Path("libpulp-slice-vellum-ui.dylib"))
                run.assert_called_with("c++filt", "-n",
                                       input="_ZN6vellum4view4View15layout_childrenEv\n"
                                             "_ZN6vellum6canvas6Canvas9fill_rectEv\n")
                checks = cs.mirror_image_checks(["@rpath/libpulp-slice-vellum-ui.dylib"],
                                                imports, "vellum")
                self.assertTrue(all(ok for ok, _ in checks), checks)

    def test_view_binding_from_an_unexpected_image_fails_with_the_symbol_and_source(self):
        imports = [(self.VIEW, "libunrelated")]
        direct, binding = cs.mirror_image_checks([], imports, "vellum")
        self.assertTrue(direct[0])
        self.assertFalse(binding[0])
        self.assertIn(f"{self.VIEW} from libunrelated", binding[1])

    def test_no_view_binding_fails(self):
        _, binding = cs.mirror_image_checks([], [], "vellum")
        self.assertFalse(binding[0])

    def test_executable_cannot_load_either_sdk_image_directly(self):
        for image in (self.LEGACY, self.COMBINED):
            with self.subTest(image=image):
                library = f"@rpath/{image}.dylib"
                direct, binding = cs.mirror_image_checks([library], [(self.VIEW, image)], "vellum")
                self.assertFalse(direct[0])
                self.assertIn(library, direct[1])
                self.assertTrue(binding[0])


class HeadlessCensus(unittest.TestCase):
    def test_clean_link_passes_and_the_same_probe_reports_static_and_dynamic_leaks(self):
        base_nm = (
            "0000000100000000 T pulp::format::Processor::hook(pulp::view::View*)\n"
            "0000000100000004 T pulp::slice::render()\n"
        )
        leak = "0000000100000008 T SkCanvas::drawRect()\n"
        archive = "../libskia.a(SkCanvas.cpp.o)"
        import_symbol = "_wgpuDeviceCreateBuffer"
        image = "libdawn"
        with tempfile.TemporaryDirectory() as tmp:
            link_map = Path(tmp) / "pulp-slice-headless.map"
            link_map.write_text(
                "# Object files:\n"
                "[  1] ../libpulp-format-core.a(format.cpp.o)\n"
                f"[  2] {archive}\n"
                "# Symbols:\n"
                "0x100000008  0x10  [  2] __ZN8SkCanvas8drawRectEv\n"
                "# Dead Stripped Symbols:\n"
                "<<dead>>    0x10  [  1] __ZN8SkCanvas8drawRectEv\n",
                encoding="utf-8",
            )
            for contaminated in (False, True):
                with self.subTest(contaminated=contaminated):
                    def tool_output(tool, *args, input=None):
                        if tool == "c++filt":
                            return input
                        if tool == "otool":
                            return "pulp-slice-headless:\n\t/usr/lib/libc++.1.dylib (compatibility version 1.0.0)\n"
                        if "-U" in args:
                            return base_nm + leak if contaminated else base_nm
                        if contaminated and "-m" in args:
                            return f"                 (undefined) external {import_symbol} (from {image})\n"
                        return import_symbol if contaminated else ""

                    with (mock.patch.object(cs, "run", side_effect=tool_output),
                          mock.patch.object(cs, "failures", []) as failures,
                          contextlib.redirect_stdout(io.StringIO())):
                        cs.census_executable("headless", Path("pulp-slice-headless"), link_map)
                        if contaminated:
                            self.assertEqual(len(failures), 2, failures)
                            self.assertIn(f"SkCanvas::drawRect() from {archive}", failures[0])
                            self.assertIn(f"{import_symbol} from {image}", failures[1])
                        else:
                            self.assertEqual(failures, [])


class MirrorSpelling(unittest.TestCase):
    def make_sdk(self, root: Path, *spellings: str) -> Path:
        for spelling in spellings:
            header = root / "mirror/include" / spelling / "canvas/canvas.hpp"
            header.parent.mkdir(parents=True)
            header.write_text("#pragma once\n", encoding="utf-8")
        return root

    def test_reads_the_spelling_from_the_installed_headers(self):
        for spelling in cs.MIRROR_SPELLINGS:
            with self.subTest(spelling=spelling), tempfile.TemporaryDirectory() as text:
                self.assertEqual(cs.mirror_spelling(self.make_sdk(Path(text), spelling)), spelling)

    def test_refuses_an_sdk_with_no_mirror_or_both_spellings(self):
        for spellings in ((), cs.MIRROR_SPELLINGS):
            with self.subTest(spellings=spellings), tempfile.TemporaryDirectory() as text:
                with self.assertRaises(ValueError):
                    cs.mirror_spelling(self.make_sdk(Path(text), *spellings))


if __name__ == "__main__":
    unittest.main()
