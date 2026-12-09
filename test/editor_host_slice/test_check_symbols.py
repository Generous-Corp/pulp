#!/usr/bin/env python3
"""The Vellum-side symbol checks in check_symbols.py, on planted symbol lists.

Each check must hold for a correct library in either mirror spelling and fail
for the defect it exists to catch, so none of them can pass by matching
nothing.
"""

from __future__ import annotations

from pathlib import Path
import contextlib
import io
import sys
import tempfile
import unittest
from unittest.mock import patch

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


class MirrorImportsBindToTheInstalledSdk(unittest.TestCase):
    SDK = Path("/sdk")
    PROVIDER = "libvellum-skia-dawn-provider-cec9b0edeb87"
    REFS = ["vellum::view::View::layout_children()", "typeinfo for vellum::view::View"]
    CONTROL = "vellum-ui: control - it imports mirrored vellum:: names"
    BINDS = "vellum-ui: every mirrored import binds to an installed Vellum SDK library that exports it"

    def got(self, imports, resolved, exports):
        undefined = {f"_raw{i}": name for i, (name, _) in enumerate(imports)}
        bindings = {f"_raw{i}": image for i, (_, image) in enumerate(imports)}
        raw_exports = {resolved[image]: {raw for raw, name in undefined.items() if name in names}
                       for image, names in exports.items()}
        checks, providers = cs.mirror_binding_checks("vellum", undefined, bindings, resolved,
                                                     self.SDK, raw_exports)
        return {what.split(" (first")[0]: ok for ok, what in checks}, providers

    def bound(self, image):
        return [(name, image) for name in self.REFS]

    def test_imports_bound_to_the_sdk_provider_pass(self):
        got, providers = self.got(self.bound(self.PROVIDER),
                                  {self.PROVIDER: self.SDK / "lib" / f"{self.PROVIDER}.dylib"},
                                  {self.PROVIDER: set(self.REFS)})
        self.assertTrue(all(got.values()), got)
        self.assertEqual(providers, {self.SDK / "lib" / f"{self.PROVIDER}.dylib"})

    def test_the_older_view_core_library_still_passes(self):
        image = "libvellum-mirror-view-core"
        got, _ = self.got(self.bound(image), {image: self.SDK / "mirror/lib" / f"{image}.dylib"},
                          {image: set(self.REFS)})
        self.assertTrue(all(got.values()), got)

    def test_an_import_bound_to_another_image_fails(self):
        # The SDK provider exports the name, but the import binds elsewhere.
        imports = [(self.REFS[0], self.PROVIDER), (self.REFS[1], "libother")]
        got, _ = self.got(imports,
                          {self.PROVIDER: self.SDK / "lib" / "p.dylib", "libother": Path("/elsewhere/libother.dylib")},
                          {self.PROVIDER: set(self.REFS)})
        self.assertFalse(got[self.BINDS])

    def test_a_same_named_dependency_outside_the_sdk_fails(self):
        got, _ = self.got(self.bound(self.PROVIDER),
                          {self.PROVIDER: Path(f"/tmp/elsewhere/{self.PROVIDER}.dylib")},
                          {self.PROVIDER: set(self.REFS)})
        self.assertFalse(got[self.BINDS])

    def test_an_unresolved_dependency_fails(self):
        got, _ = self.got(self.bound(self.PROVIDER), {self.PROVIDER: None}, {})
        self.assertFalse(got[self.BINDS])

    def test_a_name_the_bound_library_does_not_export_fails(self):
        got, _ = self.got(self.bound(self.PROVIDER), {self.PROVIDER: self.SDK / "lib" / "p.dylib"},
                          {self.PROVIDER: {self.REFS[0]}})
        self.assertFalse(got[self.BINDS])

    def test_no_mirrored_import_fails_its_control(self):
        got, _ = self.got([("std::terminate()", "libc++")], {}, {})
        self.assertFalse(got[self.CONTROL])
        self.assertFalse(got[self.BINDS])


class ExecutableReachesMirrorOnlyThroughTheUiLibrary(unittest.TestCase):
    PROVIDER = Path("/sdk/lib/libvellum-skia-dawn-provider.dylib")

    def test_loading_only_the_ui_library_passes(self):
        ok, _ = cs.direct_provider_check(
            {"@rpath/libpulp-slice-vellum-ui.dylib": Path("/build/libpulp-slice-vellum-ui.dylib")},
            {self.PROVIDER})
        self.assertTrue(ok)

    def test_a_direct_dependency_on_the_combined_provider_fails(self):
        ok, what = cs.direct_provider_check({f"@rpath/{self.PROVIDER.name}": self.PROVIDER}, {self.PROVIDER})
        self.assertFalse(ok, what)

    def test_a_direct_dependency_on_a_mirror_library_fails(self):
        ok, _ = cs.direct_provider_check({"@rpath/libvellum-mirror-view-core.dylib": None}, set())
        self.assertFalse(ok)


class MachOBindingCensus(unittest.TestCase):
    # Constructor variants with identical demangled names.
    IMPORT = "__ZN6vellum4view4ViewC1Ev"
    OTHER_CTOR = "__ZN6vellum4view4ViewC2Ev"
    UNATTRIBUTED = "__ZTVN6vellum4view4ViewE"
    NAMES = {
        IMPORT: "vellum::view::View::View()",
        OTHER_CTOR: "vellum::view::View::View()",
        UNATTRIBUTED: "vtable for vellum::view::View",
    }
    BINDING_FAILURE = "FAIL: vellum-ui: every mirrored import binds"
    DIRECT_FAILURE = "FAIL: vellum: loads no mirror provider directly"

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.sdk = self.root / "sdk"
        self.exe = self.root / "bin" / "vellum"
        self.ui = self.root / "ui" / "libpulp-slice-vellum-ui.dylib"
        self.provider = self.sdk / "libvellum-provider.dylib"
        self.exe_libs = [str(self.ui)]
        self.exe_rpaths = []
        self.ui_libs = [str(self.provider)]
        self.ui_rpaths = []
        self.imports = {self.IMPORT: 1}
        self.exports = {self.IMPORT}

    def plant(self, path):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.touch()

    def tool_output(self, *args):
        command, *flags, target = args
        path = Path(target)
        if command == "xcrun" and flags == ["lipo", "-archs"]:
            return "arm64\n"
        if command == "otool":
            if flags == ["-hv"]:
                return "MH_MAGIC_64 ARM64 ALL 0x00 DYLIB 20 1712 DYLDLINK TWOLEVEL\n"
            libs, rpaths = {
                self.exe: (self.exe_libs, self.exe_rpaths),
                self.ui: (self.ui_libs, self.ui_rpaths),
                self.root / "headless": (["/usr/lib/libc++.1.dylib"], []),
                self.root / "rmlui": (["/sdk/libvellum-rmlui-core.dylib"], []),
            }[path]
            if flags == ["-L"]:
                images = [str(self.ui)] + libs if path == self.ui else libs
                return f"{path}:\n" + "".join(f"\t{image} (compatibility version 1.0.0)\n"
                                               for image in images)
            if flags == ["-l"]:
                rows = ["cmd LC_ID_DYLIB\n name @rpath/libpulp-slice-vellum-ui.dylib (offset 24)"]
                rows += [f"cmd LC_RPATH\n path {entry} (offset 12)" for entry in rpaths]
                rows += [f"cmd LC_LOAD_DYLIB\n name {lib} (offset 24)" for lib in libs]
                return f"{path}:\n" + "".join(f"Load command {i}\n {row}\n"
                                               for i, row in enumerate(rows))
        if command == "nm" and path == self.ui:
            if flags == ["-u"]:
                return "\n".join(self.imports)
            if flags == ["-x"]:
                return "\n".join(f"0000000000000000 01 00 {ordinal:02x}00 00000018 {raw}"
                                 for raw, ordinal in self.imports.items())
            if flags == ["-m", "-u"]:
                rows = []
                for raw, ordinal in self.imports.items():
                    label = Path(self.ui_libs[ordinal - 1]).stem if ordinal else None
                    annotation = f" (from {label})" if label else ""
                    rows.append(f"                 (undefined) external {raw}{annotation}")
                return "\n".join(rows)
        if command == "nm" and flags == ["-arch", "arm64", "-gjU"] and path == self.provider:
            return "\n".join(sorted(self.exports))
        self.fail(f"unexpected tool invocation {args}")

    def symbol_names(self, path, *, defined, exported_only=False):
        if path == self.ui:
            return BOUNDARY if defined else [self.NAMES[raw] for raw in self.imports]
        if path == self.provider:
            return [self.NAMES[raw] for raw in sorted(self.exports)]
        return ["pulp::slice::run()"]

    def demangle(self, args, *, input, **kwargs):
        self.assertEqual(args, ["c++filt"])
        return cs.subprocess.CompletedProcess(args, 0,
                                              "\n".join(self.NAMES[raw] for raw in input.splitlines()))

    def census(self):
        self.plant(self.exe)
        self.plant(self.ui)
        self.plant(self.provider)
        argv = ["check_symbols.py", "--vellum", str(self.exe), "--vellum-ui", str(self.ui),
                "--vellum-prefix", str(self.sdk), "--headless", str(self.root / "headless"),
                "--rmlui", str(self.root / "rmlui"), "--map-dir", str(self.root)]
        output = io.StringIO()
        with (
            patch.object(sys, "argv", argv),
            patch.object(cs, "failures", []),
            patch.object(cs, "run", side_effect=self.tool_output),
            patch.object(cs, "symbols", side_effect=self.symbol_names),
            patch.object(cs.subprocess, "run", side_effect=self.demangle),
            patch.object(cs, "mirror_spelling", return_value="vellum"),
            patch.object(cs, "census_executable"),
            patch.object(cs, "map_objects", return_value=["knob_panel.o"]),
            patch.object(cs, "objc_classes", side_effect=lambda path: {"Class"} if path == self.ui else set()),
            contextlib.redirect_stdout(output),
        ):
            status = cs.main()
        return status, output.getvalue()

    def assert_census_fails(self, message):
        status, output = self.census()
        self.assertEqual(status, 1, output)
        self.assertIn(message, output)

    def assert_census_passes(self):
        status, output = self.census()
        self.assertEqual(status, 0, output)

    def test_ordinal_selects_outside_sdk_among_same_named_loads(self):
        outside = self.root / "outside" / self.provider.name
        self.plant(outside)
        self.ui_libs.insert(0, str(outside))
        self.assert_census_fails(self.BINDING_FAILURE)

    def test_a_valid_import_does_not_mask_an_unattributed_import(self):
        self.imports[self.UNATTRIBUTED] = 0
        self.assert_census_fails(self.BINDING_FAILURE)

    def test_ui_uses_executable_runpath_and_executable_directory(self):
        self.exe_rpaths = ["@executable_path/../sdk"]
        self.ui_libs = [f"@rpath/{self.provider.name}"]
        self.assert_census_passes()

    def test_ui_runpath_preserves_spaces(self):
        self.provider = self.sdk / "with spaces" / self.provider.name
        self.ui_rpaths = [str(self.provider.parent)]
        self.ui_libs = [f"@rpath/{self.provider.name}"]
        self.assert_census_passes()

    def test_sdk_provider_with_a_different_name_is_accepted(self):
        self.provider = self.sdk / "libgraphics.dylib"
        self.ui_libs = [str(self.provider)]
        self.assert_census_passes()

    def test_direct_dependency_through_provider_alias_fails(self):
        alias = self.root / "alias.dylib"
        alias.symlink_to(self.provider)
        self.exe_libs.append(str(alias))
        self.assert_census_fails(self.DIRECT_FAILURE)

    def test_demangled_constructor_match_does_not_satisfy_raw_import(self):
        self.exports = {self.OTHER_CTOR}
        self.assert_census_fails(self.BINDING_FAILURE)


if __name__ == "__main__":
    unittest.main()
