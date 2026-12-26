#!/usr/bin/env python3
"""The Vellum-side symbol checks in check_symbols.py, on planted symbol lists.

Each check must hold for a correct library in either mirror spelling and fail
for the defect it exists to catch, so none of them can pass by matching
nothing.
"""

from __future__ import annotations

from pathlib import Path
import contextlib
import errno
import io
import platform
import struct
import sys
import tempfile
import unittest
from unittest import mock
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_symbols as cs  # noqa: E402


def results(spelling: str, undefined: list[str], exported: list[str]) -> dict[str, bool]:
    return {what.split(" (first:")[0]: ok
            for ok, what in cs.vellum_ui_checks(spelling, {name: name for name in undefined},
                                               {name: name for name in exported})}


BOUNDARY = ["slice_vellum_ui::KnobPanel::create(unsigned int, unsigned int, float, "
            "slice_vellum_ui::PanelCallbacks)"]


FAT_MAGICS = (b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca", b"\xca\xfe\xba\xbf", b"\xbf\xba\xfe\xca")


class ReferencesTheSdksMirror(unittest.TestCase):
    def test_a_vellum_sdk_library_that_references_vellum_view_passes(self):
        got = results("vellum", ["vellum::view::View::layout_children()",
                                 "typeinfo for vellum::view::View"], BOUNDARY)
        self.assertTrue(all(got.values()), got)


class ObjectiveCClassCensus(unittest.TestCase):
    def test_reads_runtime_classlist_when_release_symbols_are_stripped(self):
        def tool_output(tool, *args, **kwargs):
            if tool == "nm":
                return ""
            if tool == "otool":
                return (
                    "Contents of (__DATA_CONST,__objc_classlist) section\n"
                    "    name       0x1234 VellumProviderClass\n"
                    "Contents of (__DATA,__objc_classrefs) section\n"
                    "    0x5678 _OBJC_CLASS_$_ReferencedOnly\n"
                )
            raise AssertionError((tool, args))

        with patch.object(cs, "run", side_effect=tool_output):
            self.assertEqual(cs.objc_classes(Path("libvellum-provider.dylib")),
                             {"VellumProviderClass"})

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
                        if "-j" in args:
                            if "-u" in args:
                                return import_symbol if contaminated else ""
                            names = ["pulp::format::Processor::hook(pulp::view::View*)",
                                     "pulp::slice::render()"]
                            return "\n".join(names + (["SkCanvas::drawRect()"] if contaminated else []))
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




class UiStackMatcher(unittest.TestCase):
    def test_short_c_symbols_from_vendored_decoders_are_not_ui_symbols(self):
        for name in ("_skip", "skip", "_skipping", "skew", "desk_lamp", "sk", "_sketch",
                     "stb_vorbis_seek"):
            with self.subTest(name=name):
                self.assertIsNone(cs.UI_STACK.search(name.removeprefix("_")), name)

    def test_real_skia_dawn_rmlui_and_vellum_symbols_match(self):
        for name in ("SkCanvas::drawRect()", "_SkPath::moveTo", "sk_canvas_draw_rect",
                     "skgpu::graphite::Context::submit()", "skcms_Transform", "SkSL::Compiler",
                     "wgpuDeviceCreateBuffer", "dawn::native::Instance::Instance()",
                     "Rml::Element::GetId() const", "vellum::view::View::layout_children()",
                     "../libskia.a(SkCanvas.cpp.o)"):
            with self.subTest(name=name):
                self.assertIsNotNone(cs.UI_STACK.search(name.removeprefix("_")), name)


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
        with tempfile.TemporaryDirectory() as directory:
            provider = Path(directory) / self.PROVIDER.name
            ui = Path(directory) / "libpulp-slice-vellum-ui.dylib"
            provider.touch()
            ui.touch()
            ok, _ = cs.direct_provider_check(
                {f"@rpath/{ui.name}": ui}, {provider: f"@rpath/{provider.name}"})
            self.assertTrue(ok)

    def test_a_direct_dependency_on_the_combined_provider_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            provider = Path(directory) / self.PROVIDER.name
            provider.touch()
            alias = Path(directory) / "alias.dylib"
            alias.hardlink_to(provider)
            ok, what = cs.direct_provider_check(
                {f"@rpath/{alias.name}": alias}, {provider: f"@rpath/{provider.name}"})
            self.assertFalse(ok, what)

    def test_a_direct_dependency_on_a_mirror_library_fails(self):
        ok, _ = cs.direct_provider_check({"@rpath/libvellum-mirror-view-core.dylib": None}, {})
        self.assertFalse(ok)

    def test_unresolved_provider_loads_fail_but_unrelated_weak_load_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            provider = Path(directory) / "libvellum-skia-dawn-provider-58490c5d53ce.dylib"
            provider.touch()
            providers = {provider: f"@rpath/{provider.name}"}
            for name in ("libvellum-skia-dawn-provider.dylib", provider.name, "libvellum-mirror-view-core.dylib"):
                with self.subTest(name=name):
                    install_name = f"@rpath/{name}"
                    ok, what = cs.direct_provider_check(
                        {install_name: None}, providers, {install_name})
                    self.assertFalse(ok, what)

            optional = "@rpath/liboptional-helper.dylib"
            ok, what = cs.direct_provider_check({optional: None}, providers, {optional})
            self.assertTrue(ok, what)


    def test_an_unresolved_weak_load_of_the_combined_provider_fails(self):
        lib = "@rpath/libvellum-skia-dawn-provider.dylib"
        ok, what = cs.direct_provider_check({lib: None}, set(), weak_loads={lib})
        self.assertFalse(ok, what)

    def test_an_unresolved_weak_load_of_an_unrelated_library_passes(self):
        lib = "@rpath/libsomething-optional.dylib"
        ok, what = cs.direct_provider_check({lib: None}, set(), weak_loads={lib})
        self.assertTrue(ok, what)


class UniversalExportInspection(unittest.TestCase):
    def test_every_fat_magic_is_thinned_before_reading_exports(self):
        for magic in FAT_MAGICS:
            with self.subTest(magic=magic.hex()), tempfile.TemporaryDirectory() as directory:
                fat = Path(directory) / "libfat.dylib"
                fat.write_bytes(magic + bytes(28))
                thinned = []

                def fake_run(*args):
                    if "-output" not in args:
                        return ""
                    thinned.append(args)
                    Path(args[args.index("-output") + 1]).write_bytes(b"\xcf\xfa\xed\xfe")
                    return ""

                with patch.object(cs, "run", fake_run):
                    with self.assertRaisesRegex(ValueError, "export trie|load command|range"):
                        cs.strong_exports(fat, "arm64")
                self.assertTrue(thinned, "fat image was not thinned")


class SharedCacheInspection(unittest.TestCase):
    def test_cache_candidate_requires_matching_process_architecture(self):
        alias = Path("/System/Library/Frameworks/Foundation.framework/Foundation")
        canonical = alias.parent / "Versions/C/Foundation"
        with (
            patch.object(cs.sys, "platform", "darwin"),
            patch.object(cs, "is_disk_file", return_value=False),
            patch("platform.machine", return_value="arm64"),
            patch.object(cs.ctypes, "CDLL") as cdll,
        ):
            cdll.return_value._dyld_shared_cache_contains_path.return_value = True
            cdll.return_value._dyld_shared_cache_real_path.return_value = bytes(canonical)
            for candidate in (alias, canonical):
                self.assertEqual(cs.unique_disk_image(str(candidate), [candidate], "arm64"), canonical)
            cdll.reset_mock()
            for arch in ("x86_64", "i386"):
                with self.subTest(arch=arch):
                    with self.assertRaisesRegex(ValueError, "cannot inspect dyld shared cache candidate"):
                        cs.unique_disk_image(str(alias), [alias], arch)
            cdll.assert_not_called()

    def verify_foreign_cache_candidate(self, *, has_disk_file):
        candidate = Path("/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation")
        request = "@rpath/Foundation"
        with tempfile.TemporaryDirectory() as directory:
            fallback = Path(directory) / candidate.name
            fallback.touch()
            is_disk_file = cs.is_disk_file
            with (
                patch.object(cs, "is_disk_file",
                             lambda path: has_disk_file if path == candidate else is_disk_file(path)),
                patch.object(cs, "image_supports_macos",
                             side_effect=lambda path, arch, *, dylib: path == fallback),
                patch.object(cs.sys, "platform", "darwin"),
                patch.object(platform, "machine", return_value="arm64"),
                patch.object(cs, "shared_cache_contains", wraps=cs.shared_cache_contains) as cache,
            ):
                self.assertEqual(cs.unique_disk_image(request, [fallback], "x86_64"), fallback.resolve())
                with self.assertRaisesRegex(ValueError, "cannot inspect dyld shared cache candidate"):
                    cs.unique_disk_image(request, [candidate, fallback], "x86_64")
                cache.assert_called_once_with(candidate, "x86_64")

                cache.return_value = False
                self.assertEqual(cs.unique_disk_image(request, [candidate, fallback], "x86_64"),
                                 fallback.resolve())
                cache.return_value = True
                with patch.object(cs, "shared_cache_identity", return_value=candidate):
                    self.assertEqual(cs.unique_disk_image(request, [candidate, fallback], "x86_64"),
                                     candidate)

    def test_foreign_cache_candidate_with_ineligible_disk_file(self):
        self.verify_foreign_cache_candidate(has_disk_file=True)

    def test_foreign_cache_candidate_without_disk_file(self):
        self.verify_foreign_cache_candidate(has_disk_file=False)

    def test_unavailable_cache_api_is_unknown(self):
        with patch.object(cs.sys, "platform", "darwin"), patch.object(platform, "machine", return_value="arm64"):
            for error in (AttributeError("unavailable"), OSError("unavailable")):
                with self.subTest(error=type(error).__name__), patch.object(cs.ctypes, "CDLL", side_effect=error):
                    self.assertIsNone(cs.shared_cache_contains(Path("/usr/lib/libSystem.B.dylib"), "arm64"))

    @unittest.skipUnless(sys.platform == "darwin", "requires the running macOS shared cache")
    def test_native_cache_presence_and_absence(self):
        present = Path("/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation")
        arch = platform.machine()
        if cs.shared_cache_contains(present, arch) is None:
            self.skipTest("shared cache inspection API is unavailable")
        self.assertTrue(cs.shared_cache_contains(present, arch))
        absent = Path("/usr/lib/swift/libpulp-census-absent-control.dylib")
        self.assertFalse(cs.shared_cache_contains(absent, arch))
        with tempfile.TemporaryDirectory() as directory:
            installed = Path(directory) / absent.name
            installed.touch()
            with patch.object(cs, "image_supports_macos", return_value=True):
                self.assertEqual(cs.unique_disk_image("@rpath/" + absent.name, [absent, installed], arch),
                                 installed.resolve())
                self.assertEqual(cs.unique_disk_image("@rpath/" + present.name, [present, installed], arch),
                                 present)

    @unittest.skipUnless(sys.platform == "darwin", "requires the running macOS shared cache")
    def test_native_cache_alias_identity(self):
        arch = platform.machine()
        alias = Path("/System/Library/Frameworks/Foundation.framework/Foundation")
        canonical = Path("/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation")
        if cs.shared_cache_contains(alias, arch) is None:
            self.skipTest("shared cache inspection API is unavailable")
        self.assertTrue(cs.shared_cache_contains(alias, arch))
        self.assertTrue(cs.shared_cache_contains(canonical, arch))
        self.assertEqual(cs.shared_cache_identity(alias), cs.shared_cache_identity(canonical))
        other = Path("/usr/lib/libSystem.B.dylib")
        self.assertNotEqual(cs.shared_cache_identity(alias), cs.shared_cache_identity(other))


class MachOBindingCensus(unittest.TestCase):
    # Constructor variants with identical demangled names.
    IMPORT = "__ZN6vellum4view4ViewC1Ev"
    OTHER_CTOR = "__ZN6vellum4view4ViewC2Ev"
    UNATTRIBUTED = "__ZTVN6vellum4view4ViewE"
    TEMPLATE = "__ZN6vellum4view4makeIiEEvT_"
    OTHER_TEMPLATE = "__ZN5other4makeIiEEN6vellum4view4ViewET_"
    CALL_TEMPLATE = "__ZN6vellum4view6FilterclIiEEvT_"
    LESS_TEMPLATE = "__ZN6vellum4view6FilterltIiEEvT_"
    SHIFT_TEMPLATE = "__ZN6vellum4view6FilterlsIiEEvT_"
    NEW_TEMPLATE = "__ZN6vellum4view6FilternwIiEEPvmT_"
    DELETE_TEMPLATE = "__ZN6vellum4view6FilterdlIiEEvPvT_"
    CONVERSION_TEMPLATE = "__ZNK6vellum4view6FiltercvT_IiEEv"
    FUNCTION_POINTER_TEMPLATE = "__ZN6vellum4view6FilterclIiEEPFviET_"
    OPERATOR_TEMPLATES = (CALL_TEMPLATE, LESS_TEMPLATE, SHIFT_TEMPLATE, NEW_TEMPLATE,
                          DELETE_TEMPLATE, CONVERSION_TEMPLATE, FUNCTION_POINTER_TEMPLATE)
    NAMES = {
        CALL_TEMPLATE: "void vellum::view::Filter::operator()<int>(int)",
        LESS_TEMPLATE: "void vellum::view::Filter::operator<<int>(int)",
        SHIFT_TEMPLATE: "void vellum::view::Filter::operator<<<int>(int)",
        NEW_TEMPLATE: "void* vellum::view::Filter::operator new<int>(unsigned long, int)",
        DELETE_TEMPLATE: "void vellum::view::Filter::operator delete<int>(void*, int)",
        CONVERSION_TEMPLATE: "vellum::view::Filter::operator int<int>() const",
        FUNCTION_POINTER_TEMPLATE: "void (*vellum::view::Filter::operator()<int>(int))(int)",
        IMPORT: "vellum::view::View::View()",
        OTHER_CTOR: "vellum::view::View::View()",
        UNATTRIBUTED: "vtable for vellum::view::View",
        TEMPLATE: "void vellum::view::make<int>(int)",
        OTHER_TEMPLATE: "vellum::view::View other::make<int>(int)",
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
        self.extra_images = {}
        self.ui_argument = None
        self.lazy_library = None
        self.load_kinds = {}
        self.legacy_bind_row = ""
        self.legacy_export_range = False
        self.arch = "arm64"
        self.platforms = {}
        self.export_blob = None
        self.per_thread_exports = set()
        self.ui_libs = [str(self.provider)]
        self.ui_rpaths = []
        self.imports = {self.IMPORT: 1}
        self.fixup_targets = None
        self.fixup_indexes = None
        self.import_format = 1
        self.has_chained_fixups = True
        self.weak_exports = set()
        self.ui_exports = {name: name for name in BOUNDARY}
        self.exports = {self.IMPORT}

    def plant(self, path):
        path.parent.mkdir(parents=True, exist_ok=True)
        if not path.exists():
            path.write_bytes(b"\xcf\xfa\xed\xfe")

    def chained_payload(self):
        targets = self.fixup_targets if self.fixup_targets is not None else list(self.imports.items())
        names = bytearray()
        entries = bytearray()
        for raw, ordinal in targets:
            if self.import_format == 1:
                entries += struct.pack("<I", (len(names) << 9) | (ordinal & 0xff))
            elif self.import_format == 2:
                entries += struct.pack("<Ii", (len(names) << 9) | (ordinal & 0xff), 0)
            else:
                entries += struct.pack("<Qq", (len(names) << 32) | (ordinal & 0xffff), 0)
            names += raw.encode() + b"\0"
        starts = struct.pack("<I", 0)
        imports_offset = 28 + len(starts)
        return (struct.pack("<7I", 0, 28, imports_offset, imports_offset + len(entries),
                            len(targets), self.import_format, 0) + starts + entries + names)

    def export_payload(self):
        if self.export_blob is not None:
            return self.export_blob

        def uleb(value):
            result = bytearray()
            while value >= 0x80:
                result.append((value & 0x7f) | 0x80)
                value >>= 7
            return result + bytes([value])

        root_size = 0
        while True:
            root = bytearray([0, len(self.exports)])
            leaves = bytearray()
            for name in sorted(self.exports):
                root += name.encode() + b"\0" + uleb(root_size + len(leaves))
                flags = (1 if name in self.per_thread_exports else 0) | (4 if name in self.weak_exports else 0)
                leaves += bytes([2, flags, 0x20, 0])
            if len(root) == root_size:
                return root + leaves
            root_size = len(root)

    def tool_output(self, *args):
        command, *flags, target = args
        path = Path(target)
        if command == "xcrun" and flags == ["lipo", "-archs"]:
            return f"{self.arch}\n"
        if command == "xcrun" and flags == ["dyld_info", "-arch", "arm64", "-fixup_chain_details"]:
            self.assertEqual(cs.file_identity(path), cs.file_identity(self.ui))
            targets = self.fixup_targets if self.fixup_targets is not None else list(self.imports.items())
            indexes = self.fixup_indexes if self.fixup_indexes is not None else range(len(targets))
            row = self.legacy_bind_row or "bind: (next: 000, bindOrdinal: 0x{index:06x})"
            return (f"{path} [arm64]:\n    -fixup_chain_details:\n"
                    + "".join(f"  0x{address:08x}:  raw: 0x8000000000000000         "
                              + row.format(index=index) + "\n"
                              for address, index in enumerate(indexes, start=0x1000)))
        if command == "xcrun" and flags == ["dyld_info", "-arch", "arm64", "-exports"]:
            self.assertEqual(path, self.provider)
            lines = []
            for name in sorted(self.exports):
                flags = []
                # dyld_info can omit the weak flag when it prints a TLS export.
                if name in self.weak_exports and name not in self.per_thread_exports:
                    flags.append("weak_def" if self.legacy_bind_row else "weak-def")
                if name in self.per_thread_exports:
                    flags.append("per-thread")
                suffix = f" [{', '.join(flags)}]" if flags else ""
                lines.append(f"        0x00001000  {name}{suffix}")
            return "\n".join([f"{path} [arm64]:", "    -exports:", "        offset      symbol", *lines])
        if command == "otool":
            if flags == ["-hv"]:
                return "MH_MAGIC_64 ARM64 ALL 0x00 DYLIB 20 1712 DYLDLINK TWOLEVEL\n"
            image = path.resolve()
            install_name, libs, rpaths = {
                self.exe: (None, self.exe_libs, self.exe_rpaths),
                self.ui: (f"@rpath/{self.ui.name}", self.ui_libs, self.ui_rpaths),
                self.provider: (f"@rpath/{self.provider.name}", [], []),
                self.root / "headless": (None, ["/usr/lib/libc++.1.dylib"], []),
                self.root / "rmlui": (None, ["/sdk/libvellum-rmlui-core.dylib"], []),
                **self.extra_images,
            }.get(image, (str(image), [], []))
            if flags == ["-L"]:
                images = ([install_name] if install_name else []) + libs
                return f"{path}:\n" + "".join(f"\t{image} (compatibility version 1.0.0)\n"
                                               for image in images)
            if flags in (["-l"], ["-arch", self.arch, "-l"], ["-arch", self.arch, "-hvl"]):
                rows = [f"cmd LC_ID_DYLIB\n name {install_name} (offset 24)"] if install_name else []
                rows.append(f"cmd LC_BUILD_VERSION\n platform {self.platforms.get(image, 1)}")
                rows += [f"cmd LC_RPATH\n path {entry} (offset 12)" for entry in rpaths]
                if image == self.ui and self.lazy_library:
                    rows.append(f"cmd LC_LAZY_LOAD_DYLIB\n name {self.lazy_library} (offset 24)")
                rows += [f"cmd {self.load_kinds.get(lib, 'LC_LOAD_DYLIB')}\n name {lib} (offset 24)"
                         for lib in libs]
                if image in (self.ui, self.ui_argument) and self.has_chained_fixups:
                    rows.append("cmd LC_DYLD_CHAINED_FIXUPS\n cmdsize 16\n dataoff 32\n"
                                f" datasize {len(self.chained_payload())}")
                if image == self.provider:
                    if self.legacy_export_range:
                        rows.append(f"cmd LC_DYLD_INFO_ONLY\n cmdsize 48\n export_off 32\n"
                                    f" export_size {len(self.export_payload())}")
                    else:
                        rows.append(f"cmd LC_DYLD_EXPORTS_TRIE\n cmdsize 16\n dataoff 32\n"
                                    f" datasize {len(self.export_payload())}")
                header = f"{path}:\n"
                if flags[-1] == "-hvl":
                    header += f"MH_MAGIC_64 {self.arch.upper()} ALL 0x00 DYLIB 20 1712 DYLDLINK TWOLEVEL\n"
                return header + "".join(f"Load command {i}\n {row}\n" for i, row in enumerate(rows))
        if command == "nm" and path.resolve() in (self.ui, self.ui_argument):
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
        if path.resolve() in (self.ui, self.ui_argument):
            return self.ui_exports if defined else {raw: self.NAMES[raw] for raw in self.imports}
        if path == self.provider:
            return {raw: self.NAMES[raw] for raw in self.exports}
        return {"__ZN4pulp5slice3runEv": "pulp::slice::run()"}

    def demangle(self, args, *, input, **kwargs):
        self.assertEqual(args, ["c++filt", "--strip-underscore"])
        return cs.subprocess.CompletedProcess(args, 0,
                                              "\n".join(self.NAMES[raw] for raw in input.splitlines()))

    def census(self):
        self.plant(self.exe)
        self.plant(self.ui)
        # Store the import table only. The chain walk is injected as tool metadata.
        self.ui.write_bytes(b"\xcf\xfa\xed\xfe" + bytes(28) + self.chained_payload())
        self.plant(self.provider)
        self.provider.write_bytes(b"\xcf\xfa\xed\xfe" + bytes(28) + self.export_payload())
        argv = ["check_symbols.py", "--vellum", str(self.exe), "--vellum-ui", str(self.ui_argument or self.ui),
                "--vellum-prefix", str(self.sdk), "--headless", str(self.root / "headless"),
                "--rmlui", str(self.root / "rmlui"), "--map-dir", str(self.root)]
        output = io.StringIO()
        with (
            patch.object(sys, "argv", argv),
            patch.object(cs, "failures", []),
            patch.object(cs, "run", side_effect=self.tool_output),
            patch.object(cs, "symbols", side_effect=self.symbol_names),
            patch.object(cs.subprocess, "run", side_effect=self.demangle),
            patch.object(cs, "mirror_spelling", return_value=getattr(self, "spelling", "vellum")),
            patch.object(cs, "shared_cache_contains", return_value=getattr(self, "cached", True)),
            patch.object(cs, "shared_cache_identity", create=True, side_effect=lambda path: getattr(self, "cache_aliases", {}).get(path, path)),
            patch.object(cs, "census_executable"),
            patch.object(cs, "map_objects", return_value=["knob_panel.o"]),
            patch.object(cs, "objc_classes", side_effect=lambda path: {"Class"} if path.resolve() in (self.ui, self.ui_argument) else set()),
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

    def test_ordinal_two_selects_sdk_in_fixed_same_basename_order(self):
        outside = self.root / "outside" / self.provider.name
        self.plant(outside)
        self.ui_libs = [str(outside), str(self.provider)]
        # Hold the display label, nlist ordinal and load order fixed.
        self.imports[self.IMPORT] = 2
        self.fixup_targets = [(self.IMPORT, 2)]
        self.assert_census_passes()
        self.fixup_targets = [(self.IMPORT, 1)]
        self.assert_census_fails(self.BINDING_FAILURE)

    def test_lazy_direct_provider_is_rejected_independently_of_bindings(self):
        harmless = self.root / "ordinary.dylib"
        self.plant(harmless)
        self.exe_rpaths = [str(self.root), str(self.sdk)]
        for kind in ("LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB",
                     "LC_LOAD_UPWARD_DYLIB", "LC_LAZY_LOAD_DYLIB"):
            with self.subTest(kind=kind):
                self.exe_libs = [str(self.ui), str(harmless)]
                self.load_kinds[str(harmless)] = kind
                self.assert_census_passes()
                # The UI still binds ordinal 1 through its own direct dependency.
                direct = f"@rpath/{self.provider.name}"
                self.exe_libs[-1] = direct
                self.load_kinds[direct] = kind
                self.assert_census_fails(self.DIRECT_FAILURE)

        unused_mirror = self.sdk / "libvellum-mirror-unused.dylib"
        self.plant(unused_mirror)
        self.exe_libs[-1] = str(unused_mirror)
        self.load_kinds[str(unused_mirror)] = "LC_LAZY_LOAD_DYLIB"
        self.assert_census_fails(self.DIRECT_FAILURE)

    def test_unresolved_weak_provider_is_rejected_by_the_census(self):
        self.exe_rpaths = [str(self.root)]
        for name, allowed in (("liboptional-helper.dylib", True), (self.provider.name, False)):
            with self.subTest(name=name):
                load = f"@rpath/{name}"
                self.load_kinds[load] = "LC_LOAD_WEAK_DYLIB"
                self.exe_libs = [str(self.ui), load]
                if allowed:
                    self.assert_census_passes()
                else:
                    self.assert_census_fails(self.DIRECT_FAILURE)

    def test_unresolved_weak_load_uses_provider_install_name(self):
        self.provider = self.sdk / "libgraphics.dylib"
        self.ui_libs = [str(self.provider)]
        install_name = "@rpath/libregistered-graphics.dylib"
        self.extra_images[self.provider] = (install_name, [], [])
        optional = str(self.root / "optional" / self.provider.name)
        for load, allowed in ((install_name, False), (optional, True), (f"@rpath/{self.provider.name}", True)):
            with self.subTest(load=load):
                self.exe_libs = [str(self.ui), load]
                self.load_kinds[load] = "LC_LOAD_WEAK_DYLIB"
                if allowed:
                    self.assert_census_passes()
                else:
                    self.assert_census_fails(self.DIRECT_FAILURE)

    def test_unmodeled_lazy_linkedit_dependencies_are_rejected(self):
        self.assert_census_passes()
        name = str(self.root / "ordinary.dylib")
        self.plant(Path(name))
        self.exe_libs.append(name)
        for kind in ("LC_LAZY_LOAD_DYLIB_INFO", "?(0x0000003a) Unknown load command",
                     "?(0x0000003a)"):
            with self.subTest(kind=kind):
                self.load_kinds[name] = kind
                self.assert_census_fails("cannot verify load paths with LC_LAZY_LOAD_DYLIB_INFO")

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_native_load_command_paths_preserve_dylib_ordinals(self):
        image = self.root / "commands.dylib"
        dependencies = ("ordinary", "weak", "reexport", "upward")

        def command(kind, name):
            path = name.encode() + b"\0"
            path = path.ljust((len(path) + 7) & ~7, b"\0")
            return struct.pack("<6I", kind, 24 + len(path), 24, 0, 0, 0) + path

        # The same on-disk records produce the tool text used by the census.
        commands = [
            command(kind, name) for kind, name in
            ((0xd, "image"), (0xc, dependencies[0]), (0x20, "unused"), (0x80000018, dependencies[1]),
             (0x8000001f, dependencies[2]), (0x80000023, dependencies[3]))
        ]
        image.write_bytes(struct.pack("<8I", 0xfeedfacf, 0x0100000c, 0, 6, len(commands),
                                      sum(map(len, commands)), 0, 0) + b"".join(commands))
        lazy = []
        weak = set()
        output = cs.run("otool", "-l", str(image))
        self.assertEqual(cs.load_command_paths(output, weak_loads=weak, lazy_loads=lazy),
                         (list(dependencies), [], "image"))
        self.assertEqual(lazy, ["unused"])
        self.assertEqual(weak, {"weak"})

    def test_lazy_load_command_does_not_shift_binding_ordinals(self):
        self.lazy_library = str(self.root / "unused.dylib")
        for kind in ("LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB", "LC_LOAD_UPWARD_DYLIB"):
            other = self.root / f"{kind}.dylib"
            self.plant(other)
            self.ui_libs.insert(-1, str(other))
            self.load_kinds[str(other)] = kind
        ordinal = len(self.ui_libs)
        self.fixup_targets = [(self.IMPORT, ordinal)]
        self.assert_census_passes()
        self.fixup_targets = [(self.IMPORT, ordinal + 1)]
        self.assert_census_fails("no unique positive dylib ordinal in dyld fixups")

    def test_loader_path_comes_from_direct_image_even_with_an_argument_alias(self):
        alias = self.root / "alias" / "nested" / self.ui.name
        alias.parent.mkdir(parents=True)
        self.plant(self.ui)
        alias.hardlink_to(self.ui)
        self.extra_images[alias] = (f"@rpath/{self.ui.name}", self.ui_libs, [])
        self.ui_argument = alias
        self.ui_libs[:] = [f"@loader_path/../sdk/{self.provider.name}"]
        self.assert_census_passes()
        self.ui_libs[:] = [f"@loader_path/{self.provider.name}"]
        self.provider = alias.parent / self.provider.name
        self.sdk = alias.parent
        self.assert_census_fails("cannot verify dependency")

    def test_transitive_install_name_collision_makes_runpath_binding_unverified(self):
        sibling = self.root / "sibling.dylib"
        foreign = self.root / "another-name.dylib"
        self.plant(sibling)
        self.plant(foreign)
        self.exe_libs.insert(0, str(sibling))
        self.extra_images[sibling] = (str(sibling), [str(foreign)], [])
        install_name = f"@rpath/{self.provider.name}"
        self.ui_libs = [install_name]
        self.ui_rpaths = [str(self.sdk)]
        self.extra_images[foreign] = ("@rpath/unrelated.dylib", [], [])
        self.assert_census_passes()
        self.extra_images[foreign] = (install_name, [], [])
        self.assert_census_fails(f"ambiguous Mach-O load identity for {install_name}")

    def test_earlier_system_runpath_cannot_prove_sdk_binding(self):
        self.ui_libs = [f"@rpath/{self.provider.name}"]
        self.ui_rpaths = [str(self.sdk), "/usr/lib/swift"]
        self.assert_census_passes()
        self.ui_rpaths.reverse()
        self.cached = None
        self.assert_census_fails("cannot inspect dyld shared cache candidate")

    def test_cache_framework_redirect_can_only_resolve_into_system_roots(self):
        webkit = Path("/System/Library/Frameworks/WebKit.framework/Versions/A/WebKit")
        cryptex = Path("/System/Volumes/Preboot/Cryptexes/OS")
        resolved = cryptex / webkit.relative_to("/")
        self.extra_images[self.provider] = (f"@rpath/{self.provider.name}", [str(webkit)], [])
        is_disk_file = cs.is_disk_file
        resolve = Path.resolve
        outside = self.root / "unverified" / webkit.name
        with (
            patch.object(cs, "is_disk_file", lambda path: path != webkit and is_disk_file(path)),
            patch.object(Path, "resolve", lambda path, **kwargs: resolved if path == webkit else resolve(path, **kwargs)),
        ):
            self.assert_census_passes()
            self.extra_images[self.provider] = (str(self.provider),
                ["@rpath/WebKit.framework/Versions/A/WebKit"], ["/System/Library/Frameworks"])
            self.assert_census_passes()
            self.extra_images[self.provider] = (str(self.provider), [str(webkit)], [])
            resolved = outside
            self.assert_census_fails(f"cannot verify dependency {webkit}")

    def test_mirrored_operator_templates_require_sdk_binding(self):
        outside = self.root / "outside.dylib"
        self.plant(outside)
        self.ui_libs = [str(self.provider), str(outside)]
        for raw in self.OPERATOR_TEMPLATES:
            with self.subTest(raw=raw):
                self.imports = {self.IMPORT: 1, raw: 1}
                self.exports = set(self.imports)
                self.fixup_targets = None
                self.assert_census_passes()
                self.fixup_targets = [(self.IMPORT, 1), (raw, 2)]
                self.assert_census_fails(f"{self.NAMES[raw]} [{raw}]")

    def test_mirrored_operator_template_exports_fail(self):
        self.assert_census_passes()
        for raw in self.OPERATOR_TEMPLATES:
            with self.subTest(raw=raw):
                self.ui_exports[raw] = self.NAMES[raw]
                self.assert_census_fails(f"exports no mirrored UI symbol in either spelling (first: {self.NAMES[raw]})")
                del self.ui_exports[raw]

    def test_special_name_ownership_in_bindings_and_exports(self):
        specials = {
            "__ZTch0_h8_N6vellum4view4View5cloneEv":
                "covariant return thunk to vellum::view::View::clone()",
            "__ZGVZN6vellum4view4makeIiEEvT_E5local":
                "guard variable for void vellum::view::make<int>(int)::local",
        }
        specials.update({raw.replace("6vellum", "4pulp"): name.replace("vellum::", "pulp::")
                         for raw, name in list(specials.items())})
        self.NAMES = {**self.NAMES, **specials}
        for raw, name in specials.items():
            with self.subTest(raw=raw):
                self.spelling = "pulp" if "4pulp" in raw else "vellum"
                correct = self.IMPORT.replace("6vellum", "4pulp") if self.spelling == "pulp" else self.IMPORT
                self.NAMES[correct] = f"{self.spelling}::view::View::View()"
                self.imports = {correct: 1, raw: 1}
                self.exports = set(self.imports)
                self.fixup_targets = None
                self.assert_census_passes()
                self.fixup_targets = [(correct, 1), (raw, -3)]
                self.assert_census_fails(self.BINDING_FAILURE)
                self.fixup_targets = None
                self.ui_exports[raw] = name
                self.assert_census_fails("exports no mirrored UI symbol")
                del self.ui_exports[raw]
        for raw, name in specials.items():
            pulp_raw = raw.replace("6vellum", "4pulp")
            self.assertEqual(cs.ui_namespace(pulp_raw, name.replace("vellum::", "pulp::")), "pulp")
        other = "__ZGVZN5other4makeIiEEN6vellum4view4ViewET_E5local"
        name = "guard variable for vellum::view::View other::make<int>(int)::local"
        self.assertIsNone(cs.ui_namespace(other, name))
        self.NAMES[other] = name
        self.imports[other] = 0
        self.ui_exports[other] = name
        self.assert_census_passes()

    def test_nested_local_ownership_in_bindings_and_exports(self):
        for spelling, encoded in (("vellum", "6vellum"), ("pulp", "4pulp")):
            for depth in (1, 2, 3):
                enclosing = f"N{encoded}4view4makeIiEEvT_"
                for _ in range(depth):
                    enclosing = f"Z{enclosing}ENKUlvE_clEv"
                for special in (f"GVZ{enclosing}E5local",
                                f"Tch0_h8_Z{enclosing}EN5Local5cloneEv",
                                f"TVZ{enclosing}E5Local"):
                    raw = "__Z" + special
                    # Native demangling validates the fixture grammar without compiling.
                    name = cs.demangle([raw])[raw]
                    self.assertNotEqual(name, raw)
                    self.assertIn(f"{spelling}::view::make<int>", name)
                    with self.subTest(raw=raw):
                        self.NAMES = {**self.NAMES, raw: name}
                        self.spelling = spelling
                        correct = self.IMPORT.replace("6vellum", encoded)
                        self.NAMES[correct] = f"{spelling}::view::View::View()"
                        self.imports = {correct: 1, raw: 1}
                        self.exports = set(self.imports)
                        self.fixup_targets = None
                        self.assert_census_passes()
                        self.fixup_targets = [(correct, 1), (raw, -3)]
                        self.assert_census_fails(self.BINDING_FAILURE)
                        self.fixup_targets = None
                        self.ui_exports[raw] = name
                        self.assert_census_fails("exports no mirrored UI symbol")
                        del self.ui_exports[raw]

    def test_global_template_return_type_does_not_own_function_or_guard(self):
        for encoded in ("6vellum", "4pulp"):
            function = f"4makeIiEN{encoded}4view4ViewET_"
            for entity in (function, f"GVZ{function}E5local",
                           f"GVZZ{function}ENKUlvE_clEvE5local"):
                raw = "__Z" + entity
                name = cs.demangle([raw])[raw]
                self.assertNotEqual(name, raw)
                self.assertIsNone(cs.ui_namespace(raw, name))
                self.NAMES = {**self.NAMES, raw: name}
                self.imports[raw] = 0
                self.ui_exports[raw] = name
                self.assert_census_passes()

    def test_cache_runpath_install_name_collision_is_rejected(self):
        requested = "@rpath/Foundation.framework/Versions/C/Foundation"
        sibling = self.root / "sibling.dylib"
        self.plant(sibling)
        self.extra_images[sibling] = (requested, [], [])
        self.exe_rpaths = ["/System/Library/Frameworks"]
        self.exe_libs += [str(sibling), requested]
        self.assert_census_fails("ambiguous Mach-O load identity")
        self.extra_images[sibling] = (str(sibling), [], [])
        self.assert_census_passes()

    def test_unreachable_runpath_candidate_does_not_claim_cache_identity(self):
        requested = "@rpath/Foundation.framework/Versions/C/Foundation"
        later = self.root / "later" / requested.removeprefix("@rpath/")
        self.plant(later)
        self.extra_images[later] = ("@rpath/distinct.dylib", [], [])
        self.exe_rpaths = ["/System/Library/Frameworks", str(self.root / "later")]
        self.exe_libs += [str(later), requested]
        self.assert_census_passes()
        self.exe_rpaths.reverse()
        self.extra_images[later] = (requested, [], [])
        self.assert_census_passes()

    def test_absent_required_system_load_fails_direct_and_transitive(self):
        missing = "/usr/lib/libPulpDefinitelyAbsent.dylib"
        for direct in (True, False):
            with self.subTest(direct=direct):
                libs = self.exe_libs if direct else self.ui_libs
                libs.append(missing)
                self.cached = False
                self.assert_census_fails("cannot verify")
                self.load_kinds[missing] = "LC_LOAD_WEAK_DYLIB"
                self.assert_census_passes()
                self.cached = None
                self.assert_census_fails("cannot inspect dyld shared cache candidate")
                self.cached = True
                self.assert_census_passes()
                del self.load_kinds[missing]
                libs.remove(missing)

    def test_wrong_spelling_with_positive_sdk_ordinal_is_rejected(self):
        for spelling in ("vellum", "pulp"):
            correct = self.IMPORT if spelling == "vellum" else self.IMPORT.replace("6vellum", "4pulp")
            wrong = self.IMPORT.replace("6vellum", "4pulp") if spelling == "vellum" else self.IMPORT
            self.NAMES = {**self.NAMES, correct: f"{spelling}::view::View::View()",
                          wrong: f"{'pulp' if spelling == 'vellum' else 'vellum'}::view::View::View()"}
            self.spelling = spelling
            self.imports = {correct: 1}
            self.exports = {correct, wrong}
            self.fixup_targets = [(correct, 1)]
            self.assert_census_passes()
            for chain_only in (True, False):
                with self.subTest(spelling=spelling, chain_only=chain_only):
                    self.imports = {correct: 1} if chain_only else {correct: 1, wrong: 1}
                    self.fixup_targets = [(correct, 1), (wrong, 1)]
                    self.assert_census_fails("wrong mirror spelling")

    def test_absent_cache_candidate_allows_later_sdk_provider(self):
        self.ui_libs = [f"@rpath/{self.provider.name}"]
        self.ui_rpaths = ["/usr/lib/swift", str(self.sdk)]
        self.cached = False
        self.assert_census_passes()
        self.cached = True
        self.assert_census_fails("outside the installed SDK")
        self.cached = None
        self.assert_census_fails("cannot inspect dyld shared cache candidate")

    def test_non_image_stubs_reach_cache_before_later_disk_candidate(self):
        candidate = self.root / "system" / self.provider.name
        candidate.parent.mkdir()
        self.plant(self.provider)
        request = f"@rpath/{candidate.name}"

        def tool_output(*args):
            if Path(args[-1]) == candidate:
                raise cs.subprocess.CalledProcessError(1, args, stderr="not a mach-o")
            return self.tool_output(*args)

        with (
            patch.object(cs, "run", side_effect=tool_output) as run,
            patch.object(cs, "system_library", side_effect=lambda path: Path(path) == candidate),
            patch.object(cs, "shared_cache_contains", return_value=False) as cache,
            patch.object(cs, "shared_cache_identity", return_value=candidate) as identity,
        ):
            candidates = [candidate, self.provider]
            self.assertEqual(cs.unique_disk_image(request, candidates, self.arch), self.provider)
            cache.assert_called_once_with(candidate, self.arch)
            for contents in (b"ordinary text stub\n", b""):
                with self.subTest(contents=contents):
                    candidate.write_bytes(contents)
                    cache.reset_mock()
                    cache.return_value = False
                    self.assertEqual(cs.unique_disk_image(request, candidates, self.arch), self.provider)
                    cache.assert_called_once_with(candidate, self.arch)

                    run.reset_mock()
                    identity.reset_mock()
                    cache.return_value = True
                    self.assertEqual(cs.unique_disk_image(request, candidates, self.arch), candidate)
                    identity.assert_called_once_with(candidate)
                    cache.return_value = None
                    with self.assertRaisesRegex(ValueError, "cannot inspect dyld shared cache candidate"):
                        cs.unique_disk_image(request, candidates, self.arch)
                    run.assert_not_called()

    def test_disk_inspection_errors_stop_dependency_resolution(self):
        candidate = self.root / self.provider.name
        self.plant(self.provider)
        candidates = [candidate, self.provider]
        request = f"@rpath/{candidate.name}"
        lipo = ("xcrun", "lipo", "-archs", str(candidate))
        with (
            patch.object(cs, "system_library", return_value=True),
            patch.object(cs, "shared_cache_contains") as cache,
        ):
            for header in (b"\xcf\xfa\xed", b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"!<arch>\n"):
                candidate.write_bytes(header)
                error = cs.subprocess.CalledProcessError(1, lipo, stderr="not a mach-o")
                with self.subTest(header=header), patch.object(cs, "run", side_effect=error) as run:
                    with self.assertRaises(cs.subprocess.CalledProcessError) as caught:
                        cs.unique_disk_image(request, candidates, self.arch)
                    self.assertIs(caught.exception, error)
                    run.assert_called_once_with(*lipo)

            with patch.object(cs, "run", side_effect=FileNotFoundError("xcrun")):
                with self.assertRaisesRegex(FileNotFoundError, "xcrun"):
                    cs.unique_disk_image(request, candidates, self.arch)

            with (
                patch.object(Path, "open", side_effect=PermissionError("unreadable disk candidate")),
                patch.object(cs, "run") as run,
            ):
                with self.assertRaisesRegex(PermissionError, "unreadable disk candidate"):
                    cs.unique_disk_image(request, candidates, self.arch)
                run.assert_not_called()
            cache.assert_not_called()

    def test_cache_only_runpath_dependency_resolves_in_search_order(self):
        cache_name = "@rpath/Foundation.framework/Versions/C/Foundation"
        self.extra_images[self.provider] = (str(self.provider), [cache_name],
                                            ["/System/Library/Frameworks"])
        self.assert_census_passes()
        self.exe_libs.append(cache_name)
        self.exe_rpaths = ["/System/Library/Frameworks"]
        self.assert_census_passes()
        self.cached = False
        self.assert_census_fails("cannot verify dependency")

    @unittest.skipUnless(sys.platform == "darwin", "requires the running macOS shared cache")
    def test_native_cache_identity_and_required_absence(self):
        present = Path("/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation")
        missing = Path("/usr/lib/libPulpDefinitelyAbsent.dylib")
        self.arch = platform.machine()
        if cs.shared_cache_contains(present, self.arch) is None:
            self.skipTest("shared cache inspection API is unavailable")
        self.assertTrue(cs.shared_cache_contains(present, self.arch))
        self.assertFalse(missing.is_file())
        self.assertFalse(cs.shared_cache_contains(missing, self.arch))
        self.plant(self.exe)
        self.plant(self.ui)
        self.plant(self.provider)
        with patch.object(cs, "run", side_effect=self.tool_output):
            self.exe_rpaths = ["/System/Library/Frameworks"]
            self.exe_libs.append("@rpath/" + str(present.relative_to("/System/Library/Frameworks")))
            cs.verify_load_identities(self.exe, self.arch)
            for libs in (self.exe_libs, self.ui_libs):
                libs.append(str(missing))
                with self.assertRaisesRegex(ValueError, "cannot verify dependency"):
                    cs.verify_load_identities(self.exe, self.arch)
                self.load_kinds[str(missing)] = "LC_LOAD_WEAK_DYLIB"
                cs.verify_load_identities(self.exe, self.arch)
                del self.load_kinds[str(missing)]
                libs.remove(str(missing))

    def test_tls_and_reference_temporaries_keep_their_owner(self):
        for spelling, encoded in (("vellum", "6vellum"), ("pulp", "4pulp")):
            self.spelling = spelling
            correct = self.IMPORT.replace("6vellum", encoded)
            for special in ("TW", "TH", "GR"):
                raw = f"__Z{special}N{encoded}4view5valueE" + ("_" if special == "GR" else "")
                # GNU c++filt cannot read a reference temporary, so that name is
                # planted; ownership is read from the raw name either way.
                if special == "GR":
                    name = f"reference temporary for {spelling}::view::value"
                else:
                    name = cs.demangle([raw])[raw]
                    self.assertNotEqual(name, raw)
                self.NAMES = {**self.NAMES, raw: name, correct: f"{spelling}::view::View::View()"}
                with self.subTest(raw=raw):
                    self.imports = {correct: 1, raw: 1}
                    self.exports = set(self.imports)
                    self.assert_census_passes()
                    self.imports[raw] = -3
                    self.assert_census_fails(self.BINDING_FAILURE)
                    self.imports[raw] = 1
                    self.ui_exports[raw] = name
                    self.assert_census_fails("exports no mirrored UI symbol")
                    del self.ui_exports[raw]
                    other = f"__Z{special}N5other5valueE" + ("_" if special == "GR" else "")
                    self.assertIsNone(cs.ui_namespace(other, "other::value"))

    def test_chain_only_import_satisfies_the_top_level_receipt(self):
        for spelling, encoded in (("vellum", "6vellum"), ("pulp", "4pulp")):
            raw = self.IMPORT.replace("6vellum", encoded)
            self.spelling = spelling
            self.NAMES = {**self.NAMES, raw: f"{spelling}::view::View::View()"}
            self.imports = {}
            self.fixup_targets = [(raw, 1)]
            self.exports = {raw}
            self.assert_census_passes()
            self.spelling = "pulp" if spelling == "vellum" else "vellum"
            self.assert_census_fails("wrong mirror spelling")

    def test_provider_platform_is_checked_before_export_attribution(self):
        self.assert_census_passes()
        for platform in (2, 7, "IOSSIMULATOR"):
            self.platforms[self.provider] = platform
            self.assert_census_fails("cannot verify dependency")
        self.platforms[self.provider] = "MACOS"
        self.assert_census_passes()

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_native_tools_read_provider_platform_and_identical_exports(self):
        # Encode metadata directly: these fixtures are inspected, never linked or loaded.
        self.sdk.mkdir()
        payload = self.export_payload()
        for platform in (1, 7):
            path = self.sdk / f"provider-{platform}.dylib"
            commands = (struct.pack("<6I", 0x32, 24, platform, 0x000D0000, 0x000D0000, 0)
                        + struct.pack("<4I", 0x80000033, 16, 72, len(payload)))
            header = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 6, 2, len(commands), 0x80, 0)
            path.write_bytes(header + commands + payload)
            self.assertEqual(cs.strong_exports(path, "arm64"), self.exports)
            self.assertEqual(cs.image_supports_macos(path, "arm64"), platform == 1)
            self.assertFalse(cs.image_supports_macos(path, "x86_64"))
        mac = self.sdk / "provider-1.dylib"
        simulator = self.sdk / "provider-7.dylib"
        self.assertEqual(cs.unique_disk_image("@rpath/provider.dylib", [simulator, mac], "arm64"), mac)
        self.assertIsNone(cs.unique_disk_image("@rpath/provider.dylib", [simulator], "arm64"))
        # A universal file must be judged on the requested slice only.
        x86 = bytearray(simulator.read_bytes())
        struct.pack_into("<2I", x86, 4, 0x01000007, 3)
        universal = self.sdk / "universal.dylib"
        fat = (struct.pack(">2I", 0xCAFEBABE, 2)
               + struct.pack(">5I", 0x0100000C, 0, 4096, mac.stat().st_size, 12)
               + struct.pack(">5I", 0x01000007, 3, 8192, len(x86), 12))
        universal.write_bytes(fat.ljust(4096, b"\0") + mac.read_bytes().ljust(4096, b"\0") + x86)
        self.assertTrue(cs.image_supports_macos(universal, "arm64"))
        self.assertFalse(cs.image_supports_macos(universal, "x86_64"))

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_compatible_arm64e_slice_does_not_hide_earlier_provider(self):
        def image(subtype, filetype, platform):
            command = struct.pack("<6I", 0x32, 24, platform, 0x000D0000, 0x000D0000, 0)
            return (struct.pack("<8I", 0xFEEDFACF, 0x0100000C, subtype, filetype,
                                1, len(command), 0x80, 0) + command)

        candidate = self.root / "earlier.dylib"
        fallback = self.root / "later.dylib"
        fallback.write_bytes(image(0, 6, 1))
        request = "@rpath/provider.dylib"
        for filetype, platform in ((6, 7), (1, 1)):
            with self.subTest(filetype=filetype, platform=platform):
                candidate.write_bytes(image(2, filetype, platform))
                self.assertEqual(cs.unique_disk_image(request, [candidate, fallback], "arm64"),
                                 fallback)

        for subtype in (0x80000002, 0x81000002):
            with self.subTest(subtype=subtype):
                candidate.write_bytes(image(subtype, 6, 1))
                with self.assertRaisesRegex(ValueError, "cannot verify compatible.*arm64e"):
                    cs.unique_disk_image(request, [candidate, fallback], "arm64")

        universal = self.root / "universal.dylib"
        cs.run("xcrun", "lipo", "-create", str(fallback), str(candidate), "-output", str(universal))
        with self.assertRaisesRegex(ValueError, "cannot verify compatible.*arm64e"):
            cs.unique_disk_image(request, [universal, fallback], "arm64")

    def write_intel_slice(self, path, subtype, *, filetype=6, platform=1):
        payload = self.export_payload()
        commands = (struct.pack("<6I", 0x32, 24, platform, 0x000D0000, 0x000D0000, 0)
                    + struct.pack("<4I", 0x80000033, 16, 72, len(payload)))
        header = struct.pack("<8I", 0xFEEDFACF, 0x01000007, subtype, filetype,
                             2, len(commands), 0x80, 0)
        path.write_bytes(header + commands + payload)

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_haswell_slice_does_not_hide_earlier_provider(self):
        haswell = self.root / "haswell.dylib"
        generic = self.root / "generic.dylib"
        universal = self.root / "universal.dylib"
        later = self.root / "later.dylib"
        self.write_intel_slice(generic, 3)
        self.write_intel_slice(later, 3)
        self.exports = {self.OTHER_CTOR}
        request = "@rpath/provider.dylib"
        self.assertEqual(cs.unique_disk_image(request, [later], "x86_64"), later)

        def combine():
            cs.run("xcrun", "lipo", "-create", str(generic), str(haswell), "-output", str(universal))

        for filetype, platform in ((6, 7), (1, 1)):
            with self.subTest(filetype=filetype, platform=platform):
                self.write_intel_slice(haswell, 8, filetype=filetype, platform=platform)
                combine()
                self.assertEqual(cs.unique_disk_image(request, [haswell, later], "x86_64"), later)
                with self.assertRaisesRegex(ValueError, "cannot verify Intel slice selection"):
                    cs.unique_disk_image(request, [universal, later], "x86_64")

        self.write_intel_slice(haswell, 8)
        combine()
        self.assertEqual(cs.run("xcrun", "lipo", "-archs", str(haswell)).split(), ["x86_64h"])
        self.assertEqual(cs.strong_exports(universal, "x86_64"), {self.IMPORT})
        self.assertEqual(cs.strong_exports(universal, "x86_64h"), {self.OTHER_CTOR})
        self.assertEqual(cs.unique_disk_image(request, [later, haswell], "x86_64"), later)
        self.assertEqual(cs.unique_disk_image(request, [universal, later], "x86_64h"), universal)
        for candidate in (haswell, universal):
            with self.subTest(candidate=candidate.name):
                with self.assertRaisesRegex(ValueError, "cannot verify compatible x86_64h slice"):
                    cs.unique_disk_image(request, [candidate, later], "x86_64")

        self.write_intel_slice(haswell, 8, platform=0)
        with self.assertRaisesRegex(ValueError, "cannot verify compatible x86_64h slice"):
            cs.unique_disk_image(request, [haswell, later], "x86_64")

        self.write_intel_slice(haswell, 8, filetype=1)
        self.write_intel_slice(generic, 3, platform=7)
        combine()
        self.assertEqual(cs.unique_disk_image(request, [universal, later], "x86_64"), later)

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_haswell_executable_with_generic_dependency(self):
        generic = self.root / "generic.dylib"
        haswell = self.root / "haswell.dylib"
        self.write_intel_slice(haswell, 8)
        request = "@rpath/provider.dylib"

        self.write_intel_slice(generic, 3, platform=7)
        self.assertEqual(cs.unique_disk_image(request, [generic, haswell], "x86_64h"), haswell)
        self.write_intel_slice(generic, 3)
        with self.assertRaisesRegex(ValueError, "cannot verify compatible x86_64 slice"):
            cs.unique_disk_image(request, [generic, haswell], "x86_64h")

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_unidentified_intel_subtype_stops_resolution(self):
        earlier = self.root / "earlier.dylib"
        later = self.root / "later.dylib"
        self.write_intel_slice(earlier, 4)
        request = "@rpath/provider.dylib"
        for arch, subtype in (("x86_64", 3), ("x86_64h", 8)):
            with self.subTest(arch=arch):
                self.write_intel_slice(later, subtype)
                self.assertEqual(cs.unique_disk_image(request, [later], arch), later)
                with self.assertRaisesRegex(ValueError, "cannot verify architecture"):
                    cs.unique_disk_image(request, [earlier, later], arch)

    def test_intel_subtype_evidence_survives_lipo_spelling_changes(self):
        earlier = self.root / "earlier.dylib"
        later = self.root / "later.dylib"
        request = "@rpath/provider.dylib"
        archs = ("x86_64", "x86_64h")
        for arch, subtype in zip(archs, (3, 8)):
            self.write_intel_slice(later, subtype)
            for report in ("unknown", "unknown(16777223,4)", arch):
                with self.subTest(arch=arch, report=report):
                    def tool_output(*args):
                        if args[:3] == ("xcrun", "lipo", "-archs"):
                            return report if Path(args[-1]) == earlier else arch
                        token = "4" if Path(args[-1]) == earlier else {3: "ALL", 8: "Haswell"}[subtype]
                        return (f"MH_MAGIC_64 X86_64 {token} 0x00 DYLIB 1 24 TWOLEVEL\n"
                                "Load command 0\n cmd LC_BUILD_VERSION\n platform MACOS\n")

                    with patch.object(cs, "run", side_effect=tool_output):
                        self.assertEqual(cs.unique_disk_image(request, [later], arch), later)
                        self.write_intel_slice(earlier, 4)
                        with self.assertRaisesRegex(ValueError, "cannot verify architecture"):
                            cs.unique_disk_image(request, [earlier, later], arch)

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_unclassifiable_slice_does_not_hide_later_provider(self):
        def image(platform):
            commands = b""
            if platform is not None:
                commands = struct.pack("<6I", 0x32, 24, platform, 0x000D0000, 0x000D0000, 0)
            return (struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 6,
                                1 if commands else 0, len(commands), 0x80, 0) + commands)

        earlier = self.root / "earlier.dylib"
        later = self.root / "later.dylib"
        later.write_bytes(image(1))
        request = "@rpath/provider.dylib"
        # Control: a proven non-macOS earlier image is skipped.
        earlier.write_bytes(image(7))
        self.assertEqual(cs.unique_disk_image(request, [earlier, later], "arm64"), later)
        # No platform command: the slice cannot be classified, so resolution stops.
        earlier.write_bytes(image(None))
        with self.assertRaisesRegex(ValueError, "cannot classify macOS slice"):
            cs.unique_disk_image(request, [earlier, later], "arm64")

    def check_earlier_slice(self, *, recognized, unknown, write_candidate):
        leaf = Path("Provider.framework/Versions/A/Provider")
        earlier = self.root / "override" / leaf
        later = self.sdk / leaf
        for image in (earlier, later):
            image.parent.mkdir(parents=True)
            self.write_slice(image)
        request = f"@rpath/{leaf}"
        self.assertEqual(cs.unique_disk_image(request, [later], "arm64"), later)
        for value in recognized:
            with self.subTest(known_incompatible=value):
                write_candidate(earlier, value)
                self.assertEqual(cs.unique_disk_image(request, [earlier, later], "arm64"), later)
        for value in unknown:
            with self.subTest(unverified=value):
                write_candidate(earlier, value)
                with self.assertRaisesRegex(ValueError, "cannot classify macOS slice"):
                    cs.unique_disk_image(request, [earlier, later], "arm64")

    @staticmethod
    def write_slice(path, platform_id=1, filetype=6):
        commands = struct.pack("<6I", 0x32, 24, platform_id, 0x000D0000, 0x000D0000, 0)
        path.write_bytes(struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, filetype,
                                     1, len(commands), 0x80, 0) + commands)

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_unknown_platform_does_not_hide_later_sdk_dylib(self):
        self.check_earlier_slice(
            recognized=(7, 24, *range(25, 31)), unknown=(0, 2147483646, 0xFFFFFFFF),
            write_candidate=lambda path, value: self.write_slice(path, platform_id=value))

    def test_kernelkit_platform_tokens_allow_later_sdk_dylib(self):
        kernelkit_names = ("MACOS_KERNELKIT", "IOS_KERNELKIT", "TVOS_KERNELKIT",
                           "WATCHOS_KERNELKIT", "VISIONOS_KERNELKIT", "BRIDGEOS_KERNELKIT")

        def set_platform(path, token):
            self.platforms[path] = token

        with patch.object(cs, "run", side_effect=self.tool_output):
            self.check_earlier_slice(
                recognized=("7", "IOSSIMULATOR", *(str(value) for value in range(25, 31)),
                            *kernelkit_names),
                unknown=("0", "4294967295", "2147483646", "NEWOS"),
                write_candidate=set_platform)

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_unknown_filetype_does_not_hide_later_sdk_dylib(self):
        self.check_earlier_slice(
            recognized=(1, 9), unknown=(0, 0xFF),
            write_candidate=lambda path, value: self.write_slice(path, filetype=value))

    def test_platform_tokens_and_mixed_commands(self):
        def classify(*blocks):
            output = "".join(f"Load command {index}\n{block}\n"
                             for index, block in enumerate(blocks))
            return cs.macos_slice(output, dylib=False)

        def build(token):
            return f"cmd LC_BUILD_VERSION\n platform {token}"

        for token in ("1", "MACOS", "macos", "macOSX"):
            with self.subTest(compatible=token):
                self.assertIs(classify(build(token)), True)
        for token in ("7", "IOSSIMULATOR", "IOSMAC", "xrOS", "XROS_SIMULATOR", "VISIONOS_EXCLAVEKIT"):
            with self.subTest(incompatible=token):
                self.assertIs(classify(build(token)), False)
        for token in ("0", "PLATFORM_UNKNOWN", "UNKNOWN", "2147483646", "NEWOS",
                      "4294967295", "0xffffffff", "PLATFORM_ANY"):
            with self.subTest(unverified=token):
                self.assertIsNone(classify(build(token)))
                self.assertIsNone(classify(build("MACOS"), build(token)))
        for platforms in (("MACOS", "MACCATALYST"), ("6", "1")):
            self.assertIs(classify(*(build(token) for token in platforms)), True)
        for platforms in (("MACOS", "7"), ("7", "1"), ("IOS", "TVOS")):
            self.assertIsNone(classify(*(build(token) for token in platforms)))
        self.assertIs(classify("cmd LC_VERSION_MIN_MACOSX"), True)
        self.assertIs(classify("cmd LC_VERSION_MIN_IPHONEOS"), False)
        self.assertIsNone(classify("cmd LC_VERSION_MIN_MACOSX", build("7")))
        self.assertIsNone(classify(build("MACOS"), "cmd LC_BUILD_VERSION"))

    def test_filetype_tokens(self):
        for expected, tokens in ((True, ("DYLIB", "6")),
                                 (False, ("OBJECT", "1", "KEXTBUNDLE", "KEXT_BUNDLE",
                                          "GPU_DYLIB", "14")),
                                 (None, ("UNKNOWN", "0", "NEWTYPE", "255"))):
            for token in tokens:
                with self.subTest(filetype=token):
                    output = (f"MH_MAGIC_64 ARM64 ALL 0x00 {token} 1 24 DYLDLINK\n"
                              "Load command 0\n cmd LC_BUILD_VERSION\n platform MACOS\n")
                    self.assertIs(cs.macos_slice(output, dylib=True), expected)

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple Mach-O tools")
    def test_static_archive_does_not_hide_later_dylib(self):
        runtime = Path(cs.run("xcrun", "clang", "-print-resource-dir").strip()) / "lib/darwin"
        archive = runtime / "libclang_rt.osx.a"
        dylib = runtime / "libclang_rt.asan_osx_dynamic.dylib"
        if not archive.is_file() or not dylib.is_file():
            self.skipTest("requires the macOS Clang runtime libraries")
        arch = platform.machine()
        if len(cs.run("xcrun", "lipo", "-archs", str(dylib)).split()) > 1:
            # Isolate archive rejection from subtype selection in the fallback.
            exact_slice = self.root / dylib.name
            cs.run("xcrun", "lipo", str(dylib), "-thin", arch, "-output", str(exact_slice))
            dylib = exact_slice
        request = "@rpath/libprovider.dylib"
        self.assertEqual(cs.unique_disk_image(request, [dylib], arch), dylib.resolve())
        self.assertEqual(cs.unique_disk_image(request, [archive, dylib], arch), dylib.resolve())
        self.assertIsNone(cs.unique_disk_image(request, [archive], arch))

    def test_immediate_dependencies_are_registered_before_children(self):
        sibling = self.root / "sibling.dylib"
        self.plant(sibling)
        request = "@rpath/loaded.dylib"
        self.extra_images[sibling] = (request, [], [])
        self.extra_images[self.provider] = (str(self.provider), [request], [])
        self.exe_libs.append(str(sibling))
        self.assert_census_passes()
        self.exe_libs.remove(str(sibling))
        self.assert_census_fails("cannot verify dependency")

    def test_ineligible_platform_does_not_hide_later_runpath(self):
        wrong = self.root / "simulator" / self.provider.name
        self.plant(wrong)
        self.extra_images[wrong] = ("@rpath/" + self.provider.name, [], [])
        self.platforms[wrong] = 7
        self.ui_libs = ["@rpath/" + self.provider.name]
        self.ui_rpaths = [str(wrong.parent), str(self.sdk)]
        self.assert_census_passes()
        self.platforms[wrong] = 1
        self.assert_census_fails("outside the installed SDK")

    def test_unreadable_early_runpath_cannot_credit_later_provider(self):
        early = self.root / "early" / self.provider.name
        self.ui_libs = [f"@rpath/{self.provider.name}"]
        self.ui_rpaths = [str(early.parent), str(self.sdk)]
        self.assert_census_passes()
        early.parent.touch()
        self.assert_census_passes()
        early.parent.unlink()
        original_stat = Path.stat

        for code in (errno.EACCES, errno.EIO, errno.ELOOP):
            with self.subTest(code=code):
                def stat(path, **kwargs):
                    if path == early:
                        raise OSError(code, "cannot inspect early candidate", str(path))
                    return original_stat(path, **kwargs)

                with patch.object(Path, "stat", stat):
                    self.assert_census_fails("cannot inspect early candidate")

    def test_cache_aliases_share_one_image_identity(self):
        canonical = Path("/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation")
        alias = Path("/System/Library/Frameworks/Foundation.framework/Foundation")
        self.cache_aliases = {alias: canonical}
        request = "@rpath/Foundation"
        first = self.root / "first.dylib"
        second = self.root / "second.dylib"
        for path in (first, second):
            self.plant(path)
        self.extra_images[first] = (str(first), [request], [str(alias.parent)])
        self.extra_images[second] = (str(second), [request], [str(canonical.parent)])
        self.exe_libs += [str(first), str(second)]
        self.assert_census_passes()
        competing = self.root / "competing" / "Foundation"
        self.plant(competing)
        self.extra_images[competing] = (request, [], [])
        self.extra_images[second] = (str(second), [request], [str(competing.parent)])
        self.assert_census_fails("ambiguous Mach-O load identity")

    def test_required_runpath_reuses_prior_install_name(self):
        sibling = self.root / "sibling.dylib"
        self.plant(sibling)
        request = "@rpath/" + self.provider.name
        self.extra_images[sibling] = (str(sibling), [request], [])
        self.exe_libs.append(str(sibling))
        self.assert_census_passes()
        self.exe_libs = [str(sibling), str(self.ui)]
        self.assert_census_fails("cannot verify dependency")
        self.load_kinds[request] = "LC_LOAD_WEAK_DYLIB"
        self.assert_census_passes()

    def test_xcode_15_bind_indexes_are_hexadecimal(self):
        for row in (
            "bind: (next: 000, ordinal: {index:06X}, addend: 0)",
            "auth-bind: (next: 000, key: IA, addrDiv: 1, diversity: 0x0000, ordinal: {index:04X})",
            "bind: (next:00 ordinal:{index:05X} addend:0)",
        ):
            with self.subTest(row=row):
                self.legacy_bind_row = row
                self.fixup_targets = [(self.IMPORT, -3)] * 16 + [(self.IMPORT, 1)]
                self.fixup_indexes = [16]
                self.assert_census_passes()
                self.fixup_indexes = [15]
                self.assert_census_fails("no unique positive dylib ordinal in dyld fixups")

    def test_per_thread_export_is_strong_only_without_other_flags(self):
        self.per_thread_exports = {self.IMPORT}
        for legacy_range in (False, True):
            with self.subTest(legacy_range=legacy_range):
                self.legacy_export_range = legacy_range
                self.weak_exports = set()
                self.assert_census_passes()
                self.weak_exports = {self.IMPORT}
                self.assert_census_fails(self.BINDING_FAILURE)

    def test_malformed_export_trie_is_unverified(self):
        self.assert_census_passes()
        for blob in (b"\x80", b"\x00\x01_x\x00\x00", b"\x00\x01_x\x00\x7f"):
            with self.subTest(blob=blob):
                self.export_blob = blob
                self.assert_census_fails("cannot verify Mach-O bindings")

    def test_weak_lookup_fixup_refuses_nominal_sdk_ordinal(self):
        for form in (1, 2, 3):
            with self.subTest(import_format=form):
                self.import_format = form
                self.fixup_targets = [(self.IMPORT, 1), (self.IMPORT, -3)]
                self.fixup_indexes = [0]
                self.assert_census_passes()
                self.fixup_indexes = [0, 1]
                self.assert_census_fails("no unique positive dylib ordinal in dyld fixups")
                self.fixup_indexes = [1]
                self.assert_census_fails("no unique positive dylib ordinal in dyld fixups")

    def test_unused_table_entry_does_not_prove_a_binding(self):
        self.fixup_indexes = []
        self.assert_census_fails(self.BINDING_FAILURE)

    def test_fixups_without_nlist_entries_are_checked(self):
        self.fixup_targets = [(self.IMPORT, 1), (self.UNATTRIBUTED, -3)]
        self.assert_census_fails(self.BINDING_FAILURE)

    def test_missing_chain_metadata_is_unverified(self):
        self.has_chained_fixups = False
        self.assert_census_fails("cannot verify Mach-O bindings")

    def test_invalid_fixup_target_index_is_unverified(self):
        self.fixup_indexes = [1]
        self.assert_census_fails("invalid dyld_info bind target index")

    def test_weak_sdk_export_does_not_prove_provider(self):
        self.weak_exports = {self.IMPORT}
        self.assert_census_fails(self.BINDING_FAILURE)

    def test_template_import_with_return_type_is_checked(self):
        self.imports[self.TEMPLATE] = 0
        self.assert_census_fails(self.BINDING_FAILURE)
        self.imports[self.TEMPLATE] = 1
        self.exports.add(self.TEMPLATE)
        self.assert_census_passes()

    def test_mirrored_template_export_with_return_type_fails(self):
        self.ui_exports[self.TEMPLATE] = self.NAMES[self.TEMPLATE]
        self.assert_census_fails("FAIL: vellum-ui: exports no mirrored UI symbol")

    def test_other_template_returning_mirror_type_passes(self):
        self.imports[self.OTHER_TEMPLATE] = 0
        self.ui_exports[self.OTHER_TEMPLATE] = self.NAMES[self.OTHER_TEMPLATE]
        self.assert_census_passes()

    def test_other_operator_template_returning_mirror_type_passes(self):
        self.ui_exports.update({
            "__ZN5other6FilterltIiEEN6vellum4view4ViewET_":
                "vellum::view::View other::Filter::operator<<int>(int)",
            "__ZN5other6FiltercvN6vellum4view4ViewEEv":
                "other::Filter::operator vellum::view::View()",
        })
        self.assert_census_passes()

    def test_a_valid_import_does_not_mask_an_unattributed_import(self):
        self.imports[self.UNATTRIBUTED] = 0
        self.assert_census_fails(self.BINDING_FAILURE)

    def test_ui_uses_executable_runpath_and_executable_directory(self):
        self.exe_rpaths = ["@executable_path/../sdk"]
        self.ui_libs = [f"@rpath/{self.provider.name}"]
        self.assert_census_passes()

    def test_bare_loader_path_is_a_valid_runpath(self):
        self.ui = self.sdk / self.ui.name
        self.exe_libs = [str(self.ui)]
        self.ui_rpaths = ["@loader_path"]
        self.ui_libs = [f"@rpath/{self.provider.name}"]
        self.assert_census_passes()

    def test_invalid_load_paths_remain_unverified(self):
        for entry in ("@loader_path_extra", f"@loader_path/{self.provider}", "@rpath/"):
            with self.subTest(entry=entry):
                self.ui_libs = [entry]
                self.assert_census_fails("unsupported Mach-O load path")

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

    def test_direct_dependency_through_provider_hard_link_fails(self):
        self.plant(self.provider)
        alias = self.root / "different-name.dylib"
        alias.hardlink_to(self.provider)
        self.exe_libs.append(str(alias))
        self.assert_census_fails("cannot verify loader paths through hard links")

    def test_unresolved_direct_dependency_is_unverified(self):
        self.exe_libs.append("/usr/lib/libSystem.B.dylib")
        self.assert_census_passes()
        self.exe_libs.append("@rpath/unavailable.dylib")
        self.assert_census_fails("cannot verify dependency @rpath/unavailable.dylib")

    def test_demangled_constructor_match_does_not_satisfy_raw_import(self):
        self.exports = {self.OTHER_CTOR}
        self.assert_census_fails(self.BINDING_FAILURE)


if __name__ == "__main__":
    unittest.main()
