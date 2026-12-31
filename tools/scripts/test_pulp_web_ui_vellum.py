#!/usr/bin/env python3
"""pulp_add_web_ui() on a Vellum SDK: what it asks of the SDK's helper, and what it refuses.

Builds a small project with a stand-in for the SDK's package. No Emscripten.
"""
from __future__ import annotations

import hashlib
import json
import os
import pathlib
import re
import subprocess
import tarfile
import tempfile
import unittest
from unittest import mock

import vellum_web_sdk

# A change to any of these runs this test.
DECLARED_SCRIPT_INPUTS = (
    "tools/ci/governed-build.sh",
    "tools/scripts/vellum_web_sdk.py", "tools/scripts/bundle_vellum_sdk.py",
    "tools/deps/pulp_lock.py", "tools/deps/vellum_release.py",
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
        self.lock = self.root / "pulp.lock"
        self.data = {"schema": "pulp.lock.v2", "render_toolchain": {"lock_digest": "0" * 64},
                     "vellum": {"tag": "v1.2.3", "sha": "a" * 40, "sdk": {}, "gpu_runtime": {}}}
        files = {"CMakeLists.txt": PROJECT.format(root=ROOT.as_posix()), "entry.cpp": "",
                 "choc/text/choc_JSON.h": "",
                 "sdk/lib/cmake/VellumWebView/VellumWebViewConfig.cmake": PACKAGE}
        for name, text in files.items():
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")

    def configure(self, project: str = "", build=None, **changes: str) -> tuple[int, str]:
        self.lock.write_text(json.dumps(self.data), encoding="utf-8")
        options = {"EMSCRIPTEN": "1", "PULP_WEB_UI": "ON", "PULP_WEB_UI_FROM_VELLUM": "ON",
                   "PULP_VELLUM_LOCK_FILE": str(self.lock),
                   "VellumWebView_ROOT": f"{self.root}/sdk", "PULP_WEBUI_CHOC_INCLUDE": str(self.root), **changes}
        build = build or tempfile.mkdtemp(dir=self.root)
        result = subprocess.run(
            ["cmake", "-S", str(ROOT / project) if project else str(self.root), "-B", build,
             *(f"-D{name}={value}" for name, value in options.items())],
            text=True, encoding="utf-8", capture_output=True, check=False)
        return result.returncode, " ".join((result.stdout + result.stderr).split())

    def package(self):
        web = self.root / "web"
        view = web / "view"
        files = {"NOTICE.md": "notice", "include/vellum/web/browser_window_host.hpp": "// editor",
                 "lib/libvellum_web_view.a": "view"}
        for part in ("Config", "Editor", "Targets", "Targets-release"):
            files[f"lib/cmake/VellumWebView/VellumWebView{part}.cmake"] = (
                PACKAGE + 'message(STATUS "locked-editor")' if part == "Config" else "# helper")
        entries = {}
        for name, text in files.items():
            path = view / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(text.encode())
            entries[f"view/{name}"] = {"size": len(text), "sha256": hashlib.sha256(text.encode()).hexdigest()}
        manifest = json.dumps({"schema": "vellum.web-payload.v1", "source_commit": "a" * 40,
                               "files": {}, "view": entries}).encode()
        (web / "manifest.json").write_bytes(manifest)
        archive = self.root / "archive.tar.gz"
        with tarfile.open(archive, "w:gz") as target:
            target.add(web, arcname="web")
        pin = {"url": "https://github.com/Generous-Corp/vellum/releases/download/v1.2.3/"
                      "vellum-sdk-1.2.3-web-wasm32.tar.gz",
               "digest": hashlib.sha256(archive.read_bytes()).hexdigest(),
               "manifest_digest": hashlib.sha256(manifest).hexdigest()}
        self.data["vellum"]["sdk"]["web-wasm32"] = pin
        return archive, pin

    def test_locked_package_wins_over_a_cached_config_and_checks_every_reuse(self):
        archive, pin = self.package()
        build = self.root / "editor build"
        args = {"build": build, "VellumWebView_ROOT": "", "PULP_VELLUM_SDK_ARCHIVE": str(archive),
                "VellumWebView_DIR": str(self.root / "sdk/lib/cmake/VellumWebView")}
        code, out = self.configure(**args)
        self.assertEqual(code, 0, out)
        self.assertIn("locked-editor", out)
        staged = build / "_deps/vellum-web" / pin["digest"]
        config = staged / "view/lib/cmake/VellumWebView/VellumWebViewConfig.cmake"
        original = config.read_bytes()
        config.write_text('message(FATAL_ERROR "executed changed package")', encoding="utf-8")
        code, out = self.configure(**args)
        self.assertNotEqual(code, 0)
        self.assertIn("changed or unexpected web SDK file", out)
        self.assertNotIn("executed changed package", out)
        config.write_bytes(original)
        code, out = self.configure(**args)
        self.assertEqual(code, 0, out)
        archive.write_bytes(archive.read_bytes() + b"x")
        code, out = self.configure(**args)
        self.assertNotEqual(code, 0)
        self.assertIn("archive digest differs", out)

    def test_editor_rechecks_the_staged_library_on_an_incremental_build(self):
        archive, pin = self.package()
        build = self.root / "editor build"
        code, out = self.configure(build=build, VellumWebView_ROOT="", PULP_VELLUM_SDK_ARCHIVE=str(archive))
        self.assertEqual(code, 0, out)
        self.assertIn("locked-editor", out)

        # Build just the consumer. The stand-in never links the staged library,
        # so a missing verification dependency would leave Editor up to date.
        command = ["cmake", "--build", str(build), "--target", "Editor", "--parallel", "1"]
        if os.name == "posix":
            command.insert(0, str(ROOT / "tools/ci/governed-build.sh"))

        def build_editor():
            result = subprocess.run(command, text=True, encoding="utf-8", capture_output=True)
            return result.returncode, " ".join((result.stdout + result.stderr).split())

        code, out = build_editor()
        self.assertEqual(code, 0, out)
        library = build / "_deps/vellum-web" / pin["digest"] / "view/lib/libvellum_web_view.a"
        self.assertEqual(library.read_bytes(), b"view")
        library.write_bytes(b"edit")
        code, out = build_editor()
        self.assertNotEqual(code, 0, out)
        self.assertNotIn("locked-editor", out)
        self.assertIn("changed or unexpected web SDK file: view/lib/libvellum_web_view.a", out)

    def test_locked_archive_checks_the_manifest_and_refuses_duplicate_members_and_links(self):
        archive, pin = self.package()

        def errors():
            return vellum_web_sdk.pulp_lock.validate(
                self.data, platform="web-wasm32", sdk_archive=archive)

        self.assertEqual(errors(), [])
        digest = pin["manifest_digest"]
        pin["manifest_digest"] = "1" * 64
        self.assertIn("manifest_digest mismatch", str(errors()))
        pin["manifest_digest"] = digest

        web = self.root / "web"
        for repeated in (True, False):
            with self.subTest(repeated=repeated):
                with tarfile.open(archive, "w:gz") as target:
                    target.add(web, arcname="web")
                    if repeated:
                        target.add(web / "manifest.json", arcname="web/manifest.json")
                    else:
                        link = tarfile.TarInfo("web/link")
                        link.type = tarfile.SYMTYPE
                        link.linkname = "manifest.json"
                        target.addfile(link)
                pin["digest"] = hashlib.sha256(archive.read_bytes()).hexdigest()
                self.assertIn("invalid or repeated web SDK member", str(errors()))

    def test_locked_archive_accepts_trailing_slash_directory_members(self):
        archive, pin = self.package()
        # The stdlib strips a directory member's trailing slash while reading
        # the header, so restore it at the TarInfo seam to exercise the archive
        # shape accepted by other tar readers.
        getmembers = tarfile.TarFile.getmembers

        def trailing_slash_members(bundle):
            members = getmembers(bundle)
            for member in members:
                if member.isdir():
                    member.name += "/"
            return members

        with mock.patch.object(tarfile.TarFile, "getmembers", trailing_slash_members):
            self.assertEqual(
                vellum_web_sdk.pulp_lock.validate(
                    self.data, platform="web-wasm32", sdk_archive=archive), []
            )

    def test_a_local_package_cannot_override_the_pin(self):
        archive, pin = self.package()
        args = {"VellumWebView_ROOT": str(self.root / "web/view")}
        code, out = self.configure(**args)
        self.assertEqual(code, 0, out)
        self.assertIn("locked-editor", out)
        for field, value, reason in (("manifest_digest", "1" * 64, "manifest digest differs"),
                                     ("url", pin["url"].replace("web-wasm32", "linux-x64"), "release asset")):
            old, pin[field] = pin[field], value
            code, out = self.configure(**args)
            self.assertNotEqual(code, 0)
            self.assertIn(reason, out)
            pin[field] = old
        library = self.root / "web/view/lib/libvellum_web_view.a"
        library.write_bytes(b"edit")
        code, out = self.configure(**args)
        self.assertNotEqual(code, 0)
        self.assertIn("changed or unexpected web SDK file", out)
        self.data["vellum"]["sdk"].clear()
        code, out = self.configure(PULP_VELLUM_SDK_ARCHIVE=str(archive))
        self.assertNotEqual(code, 0)
        self.assertIn("no web-wasm32 SDK", out)

    def test_pinned_download_checks_published_checksum_then_reuses_only_the_verified_payload(self):
        archive, pin = self.package()
        self.lock.write_text(json.dumps(self.data), encoding="utf-8")
        build = self.root / "consumer"
        url = pin["url"]
        base, name = url.rsplit("/", 1)
        sums = f"{base}/SHA256SUMS"
        assets = {sums: f"{'b' * 64}  {name}\n".encode(), url: archive.read_bytes()}
        calls = []

        def download(source, path):
            calls.append(source)
            path.write_bytes(assets[source])

        with mock.patch.object(vellum_web_sdk.release.Fetcher, "download", side_effect=download):
            with self.assertRaisesRegex(vellum_web_sdk.release.Refusal, "publishes"):
                vellum_web_sdk.resolve(self.lock, build, None, None)
            self.assertEqual(calls, [sums])
            assets[sums] = f"{pin['digest']}  {name}\n".encode()
            view = vellum_web_sdk.resolve(self.lock, build, None, None)
            self.assertTrue((view / "lib/libvellum_web_view.a").is_file())
            self.assertEqual(vellum_web_sdk.resolve(self.lock, build, None, None), view)
            (view / "extra.hpp").write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "unexpected web SDK file"):
                vellum_web_sdk.resolve(self.lock, build, None, None)
            self.assertEqual(calls, [sums, sums, url])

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
