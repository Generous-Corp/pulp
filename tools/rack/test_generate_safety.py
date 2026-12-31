#!/usr/bin/env python3
"""Destructive-path checks for Forge's generated-module writer."""

from __future__ import annotations

import base64
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import generate  # noqa: E402
import patch  # noqa: E402
import rack_open  # noqa: E402


class SdkIsolatedTestCase(unittest.TestCase):
    """A base that undoes `generate.main()`'s rebinding of the module SDK.

    `generate.py` declares `global SDK` and reassigns it from `resolve_sdk()`,
    so any test that mocks `resolve_sdk` and reaches `main()` leaves its stub
    path bound for every test that runs afterwards. That was invisible while
    SDK only fed `-I` include paths (a bad one is a warning); it became two
    failures the moment the link line started using it, in a test that passes
    on its own and fails in the suite. Restore it per test.
    """

    def setUp(self) -> None:
        super().setUp()
        sdk = generate.SDK
        self.addCleanup(setattr, generate, "SDK", sdk)


class RackPluginDiscoverySafety(SdkIsolatedTestCase):
    @staticmethod
    def write_plugin(directory: pathlib.Path, slug: str = "MakerPack") -> None:
        package = directory / slug
        package.mkdir(parents=True)
        (package / "plugin.json").write_text(json.dumps({
            "slug": slug,
            "name": "Maker Pack",
            "brand": "Named Maker",
            "version": "2.0.0",
            "modules": [{"slug": "Voice", "name": "Voice"}],
        }))

    def test_plugin_directory_created_after_import_is_discovered(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            home = pathlib.Path(tmp) / "home"
            home.mkdir()
            with mock.patch.dict(os.environ, {"HOME": str(home)}, clear=False):
                os.environ.pop("RACK_PLUGIN_DIR", None)
                self.assertEqual([], patch.rack_plugin_dirs())

                plugin_dir = (home / "Library/Application Support/Rack2" /
                              f"plugins-{patch.rack_arch()}")
                self.write_plugin(plugin_dir)

                self.assertEqual([str(plugin_dir)], patch.rack_plugin_dirs())
                with mock.patch.object(
                        patch, "_repair_bundled_pack", return_value=False):
                    inventory = patch.inventory()
                self.assertIn("Voice", inventory["MakerPack"]["modules"])

    def test_explicit_plugin_directory_is_exclusive_and_installable(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            home_plugins = (root / "home/Library/Application Support/Rack2" /
                            f"plugins-{patch.rack_arch()}")
            override = root / "host-visible-plugins"
            self.write_plugin(home_plugins, "IgnoredPack")
            self.write_plugin(override, "MakerPack")
            with mock.patch.dict(os.environ, {
                    "HOME": str(root / "home"),
                    "RACK_PLUGIN_DIR": str(override),
            }, clear=False):
                self.assertEqual(str(override), patch.rack_plugin_dir())
                self.assertEqual([str(override)], patch.rack_plugin_dirs())
                self.assertEqual(str(override), generate.plugin_dir())
                with mock.patch.object(
                        patch, "_repair_bundled_pack", return_value=False):
                    inventory = patch.inventory()
            self.assertIn("MakerPack", inventory)
            self.assertNotIn("IgnoredPack", inventory)

    def test_bundled_pack_repair_targets_explicit_plugin_directory(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            home = root / "home"
            app = root / "Forge Modular.app"
            rack = app / "Contents/Resources/rack"
            rack.mkdir(parents=True)
            (rack / "ForgeModular-2.0.0-mac-arm64.vcvplugin").write_bytes(
                b"pack bytes")
            placer = app / "Contents/Resources/install_pack.sh"
            source_placer = (pathlib.Path(__file__).parents[2] /
                             "examples/forge-modular/install_pack.sh")
            shutil.copy2(source_placer, placer)
            placer.chmod(0o755)
            override = root / "host-visible-plugins"
            with mock.patch.dict(os.environ, {
                    "HOME": str(home),
                    "FORGE_MODULAR_APP": str(app),
                    "RACK_PLUGIN_DIR": str(override),
            }, clear=False):
                self.assertTrue(patch._repair_bundled_pack())
                self.assertTrue((override /
                    "ForgeModular-2.0.0-mac-arm64.vcvplugin").is_file())
                default = (home / "Library/Application Support/Rack2" /
                           f"plugins-{patch.rack_arch()}")
                self.assertFalse(default.exists())

    def test_explicit_destination_backs_up_within_its_grant(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            app = root / "Forge Modular.app"
            rack = app / "Contents/Resources/rack"
            rack.mkdir(parents=True)
            (rack / "ForgeModular-2.0.0-mac-arm64.vcvplugin").write_bytes(
                b"pack bytes")
            placer = pathlib.Path(__file__).parents[2] / \
                "examples/forge-modular/install_pack.sh"
            override = root / "host-visible-plugins"
            unpacked = override / "ForgeModular"
            unpacked.mkdir(parents=True)
            (unpacked / "plugin.json").write_text(
                '{"slug":"ForgeModular","version":"1.0.0"}\n')

            result = __import__("subprocess").run([
                str(placer), "--source", str(app), "--home", str(root / "home"),
                "--dest", str(override),
            ], capture_output=True, text=True)

            self.assertEqual(0, result.returncode, result.stderr)
            backups = override / ".Forge-Modular-replaced-packs"
            self.assertEqual(1, len(list(backups.glob("ForgeModular-*"))))
            self.assertFalse((root / ".Forge-Modular-replaced-packs").exists())


class ExclusiveMakerSafety(SdkIsolatedTestCase):
    mentions = {
        "Named Maker": {
            "slugs": ["MakerPack", "MakerUtilities"],
            "exhaustive": False,
            "exclusive": True,
        },
    }

    def test_named_maker_modules_and_core_are_the_complete_allowlist(self) -> None:
        candidate = {"modules": [
            {"id": 1, "plugin": "MakerPack", "model": "Voice"},
            {"id": 2, "plugin": "MakerUtilities", "model": "Mixer"},
            {"id": 3, "plugin": "Core", "model": "AudioInterface2"},
        ]}
        self.assertEqual(
            [], patch.exclusive_maker_errors(candidate, self.mentions))

    def test_prefix_exclusive_multi_maker_list_forms_one_allowlist(self) -> None:
        catalog = {
            "Bogaudio": {"brand": "Bogaudio", "arches": ["mac-arm64"]},
            "Valley": {"brand": "Valley", "arches": ["mac-arm64"]},
        }
        mentions = patch.brand_mentions("use only Bogaudio and Valley", catalog)
        self.assertEqual(
            {"Bogaudio", "Valley"}, patch.exclusive_maker_plugins(mentions))

    def test_substitution_and_zero_named_modules_are_both_rejected(self) -> None:
        candidate = {"modules": [
            {"id": 1, "plugin": "LookalikePack", "model": "Voice"},
            {"id": 2, "plugin": "Core", "model": "AudioInterface2"},
        ]}
        errors = patch.exclusive_maker_errors(candidate, self.mentions)
        self.assertTrue(any("LookalikePack" in error for error in errors))
        self.assertTrue(any("at least one module" in error for error in errors))

    def test_malformed_model_shapes_are_retryable_errors(self) -> None:
        self.assertTrue(patch.exclusive_maker_errors([], self.mentions))
        self.assertTrue(patch.exclusive_maker_errors(
            {"modules": "bad"}, self.mentions))
        self.assertTrue(patch.exclusive_maker_errors(
            {"modules": ["bad"]}, self.mentions))
        self.assertTrue(patch.exclusive_maker_errors(
            {"modules": [{"plugin": []}]}, self.mentions))

    def test_nonexclusive_mention_does_not_restrict_the_patch(self) -> None:
        mentions = {
            "Named Maker": {
                "slugs": ["MakerPack"],
                "exhaustive": False,
                "exclusive": False,
            },
        }
        candidate = {"modules": [
            {"id": 1, "plugin": "LookalikePack", "model": "Voice"},
        ]}
        self.assertEqual([], patch.exclusive_maker_errors(candidate, mentions))

    def test_missing_named_maker_inventory_stops_before_generation(self) -> None:
        empty = {"MakerPack": {"modules": {}}}
        self.assertTrue(patch.exclusive_maker_inventory_errors(
            empty, self.mentions))
        available = {
            "MakerPack": {"modules": {"Voice": {}}},
            "Core": {"modules": {"AudioInterface2": {}}},
        }
        self.assertEqual([], patch.exclusive_maker_inventory_errors(
            available, self.mentions))


class ToolchainHeaderClosureSafety(SdkIsolatedTestCase):
    def test_curated_symbol_completes_its_public_header_without_model_repair(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            registry = root / "tools/rack/knowledge/module/dsp-primitives.json"
            registry.parent.mkdir(parents=True)
            registry.write_text(json.dumps({"capabilities": [{
                "class": "HystereticTriggerDetectT",
                "include": "trigger.hpp",
            }]}))
            source = (
                '#include "plugin.hpp"\n\n'
                'pulp::signal::HystereticTriggerDetectT<float> edge;\n')

            completed, added = generate.toolchain_headers.complete_known_public_headers(
                str(root), source)

            self.assertEqual(["pulp/signal/trigger.hpp"], added)
            self.assertIn("#include <pulp/signal/trigger.hpp>\n", completed)
            self.assertEqual(1, completed.count("pulp/signal/trigger.hpp"))

            unchanged, duplicate = generate.toolchain_headers.complete_known_public_headers(
                str(root), completed)
            self.assertEqual([], duplicate)
            self.assertEqual(completed, unchanged)

            commented_include = (
                '/*\n#include <pulp/signal/trigger.hpp>\n*/\n'
                'pulp::signal::HystereticTriggerDetectT<float> edge;\n')
            completed, added = generate.toolchain_headers.complete_known_public_headers(
                str(root), commented_include)
            self.assertEqual(["pulp/signal/trigger.hpp"], added)
            self.assertTrue(completed.startswith(
                "#include <pulp/signal/trigger.hpp>\n\n"))

            later_include = (
                'pulp::signal::HystereticTriggerDetectT<float> edge;\n'
                '#if OPTIONAL_HEADER\n'
                '#include <pulp/signal/trigger.hpp>\n'
                '#endif\n')
            completed, added = generate.toolchain_headers.complete_known_public_headers(
                str(root), later_include)
            self.assertEqual(["pulp/signal/trigger.hpp"], added)
            self.assertTrue(completed.startswith(
                "#include <pulp/signal/trigger.hpp>\n\n"))
            unchanged, duplicate = generate.toolchain_headers.complete_known_public_headers(
                str(root), completed)
            self.assertEqual([], duplicate)
            self.assertEqual(completed, unchanged)

    def test_current_curated_dsp_headers_resolve_with_generator_include_roots(self) -> None:
        root = HERE.parent.parent
        self.assertEqual([], generate.missing_public_header_dependencies(str(root)))
        # Prove the check catches the real SIMD dependency, not an empty registry.
        without_simd = [path for path in generate.INCLUDES if path != "core/simd"]
        with mock.patch.object(generate, "INCLUDES", without_simd):
            missing = generate.missing_public_header_dependencies(str(root))
        self.assertTrue(any("pulp/simd/simd.hpp" in path for path in missing), missing)

    def test_curated_dsp_transitive_headers_must_ship_before_provider_use(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            signal = root / "core/signal/include/pulp/signal"
            signal.mkdir(parents=True)
            (signal / "primitive.hpp").write_text(
                "#include <pulp/timebase/beat_division.hpp>\n")
            registry = root / "tools/rack/knowledge/module/dsp-primitives.json"
            registry.parent.mkdir(parents=True)
            registry.write_text(json.dumps({
                "capabilities": [{"include": "primitive.hpp"}],
            }))

            with mock.patch.object(generate, "INCLUDES", ["core/signal"]):
                self.assertEqual(
                    [f"pulp/timebase/beat_division.hpp (required by "
                     f"{signal / 'primitive.hpp'})"],
                    generate.missing_public_header_dependencies(str(root)))

            timebase = root / "core/timebase/include/pulp/timebase"
            timebase.mkdir(parents=True)
            (timebase / "beat_division.hpp").write_text("#pragma once\n")
            with mock.patch.object(
                    generate, "INCLUDES", ["core/signal", "core/timebase"]):
                self.assertEqual(
                    [], generate.missing_public_header_dependencies(str(root)))


class DocumentOpenColdLaunch(unittest.TestCase):
    def test_cold_launch_runs_the_executable_with_the_patch(self):
        with tempfile.TemporaryDirectory() as root:
            app = pathlib.Path(root) / "Rack.app"
            exe = app / "Contents" / "MacOS" / "Rack"
            exe.parent.mkdir(parents=True)
            exe.write_text("#!/bin/sh\n", encoding="utf-8")
            with mock.patch.object(rack_open, "rack_running",
                                   return_value=False), \
                    mock.patch.object(rack_open.subprocess, "Popen") as popen, \
                    mock.patch.object(rack_open.subprocess, "run") as run:
                rack_open._document_open(str(app), "/p/a.vcv")
            popen.assert_called_once()
            self.assertEqual(popen.call_args.args[0], [str(exe), "/p/a.vcv"])
            run.assert_not_called()

    def test_warm_handoff_still_uses_launchservices(self):
        with tempfile.TemporaryDirectory() as root:
            app = pathlib.Path(root) / "Rack.app"
            exe = app / "Contents" / "MacOS" / "Rack"
            exe.parent.mkdir(parents=True)
            exe.write_text("#!/bin/sh\n", encoding="utf-8")
            with mock.patch.object(rack_open, "rack_running",
                                   return_value=True), \
                    mock.patch.object(rack_open.subprocess, "Popen") as popen, \
                    mock.patch.object(rack_open.subprocess, "run") as run:
                rack_open._document_open(str(app), "/p/a.vcv")
            popen.assert_not_called()
            run.assert_called_once_with(
                ["/usr/bin/open", "-a", str(app), "/p/a.vcv"], check=True)

    def test_missing_executable_falls_back_to_launchservices(self):
        with mock.patch.object(rack_open, "rack_running", return_value=False), \
                mock.patch.object(rack_open.subprocess, "Popen") as popen, \
                mock.patch.object(rack_open.subprocess, "run") as run:
            rack_open._document_open("/nonexistent/Rack.app", "/p/a.vcv")
        popen.assert_not_called()
        run.assert_called_once()


class RackLaunchSafety(SdkIsolatedTestCase):
    # Synthetic equivalents of the exact macOS copyfile(3) members found in
    # M5 patch 1787949832935-001 (archive SHA-256
    # 9b63d6a521b711376278dd73c0dd916ee7ac6ef2dcfcb8e67df0b8c15b478410).
    # Keeping the fixture inline avoids committing the user's patch while
    # retaining its otherwise invisible ._. / ._patch.json member layout.
    APPLEDOUBLE_VALID = (
        "KLUv/QRYBQcAgokgIiDFbA4UrT2/XuirQbgAbj0FBEjjwDDIUiQACJIAAI2jmQId"
        "5aAWZKhOMl2U4BWBXEOCFZtsV0aBXPTHGaPzWMmqZCGWRgGqbXY+y0dozuj/m8Ue"
        "tBYU03SwbYPtRdoe2F78GG+ReBZF2IsFhMAdQLW6+c/ykdBvO9H//3mg//dWGyIg"
        "8AKxIJrkAYZLD9JCizAg5nlgZFV63Q3oDWPQAZhAWVXqgCSKTSAAA6/yB0BBCZCYT"
        "DsyuKAc7CBwfsLyBAd0UTWIREPD5G62kU4B8U4NkDyGrSaOuUxPlwj+MJLq")
    APPLEDOUBLE_BAD_MAGIC = (
        "KLUv/QRYjQYAIkkfIDCvjgGgPgYYM/X/UEf13FMgVvVgizDMPwQhHhLC5UgB2wSx"
        "FGymbTabjGA1gZojgteqZNVlgRr0y3q5LiVKKMxinFif5+VTK/T/TrQi9hYWkoSw7Y"
        "NtN20PbDu/xmMoHmUTtrOAEADcGYvdzH+edD6/bYD+/5Q+/+/4iAEeAIQPerAYBMJA"
        "YZ5lYGRAJdDdgHmMzhGwWG/yB8gUgACJMdNeMrggc7CCwHlBWIIJwIAvoAaQqKFhJ"
        "fcgWwhQQLwhNQAkBxhAqwGOlcv0BIgbH5E9")
    APPLEDOUBLE_RESOURCE_FORK = (
        "KLUv/QRYXQYA8sgeHyDP5hSt/tWh3e9oYAaRDkbDyDAMaYJXRyiEgFYNYinf5aAYb"
        "K5PNt9DwSwCPQYFqzbpso0CPTn9DzQrW5VECMZRixPnWv6Zc/p/J1rag9aCoqoOANs"
        "G24y0PbDNeNfaRWIxirAZCwiB3xfK1e5rKJLS9P+PIun/HRsxHAB8D3owIMTEQA2eZ"
        "WBjQNVAxgFzDBVHpwQGVA2QX7ggc7CCwHlBWIIJwIBjoMItx6JhJfdg2G6OAgAwCIE"
        "3ZtpQGfwsBsCxcpmeABE6B8Il")
    APPLEDOUBLE_WRONG_NAME = (
        "KLUv/QRYrQYAYkkgIiDFbA4UrdFPb6q/RrAAbj0FBEjTi6HKJjhwRCGAZMWQSQHd"
        "BKEUZKZumc6JYCWBnCOC1aJsFVaB3M7fkQBYncSL0mhAE+Xz3oGknP/fRCtCa2EhS"
        "QjbPthe1vbA9uLXeAzFo2jCXiwgBO6ManXzn6Hd+duG+f9/Huj/nVmXhj1iHgCED3q"
        "wGATCQGGeZWBjQFXQ8YB5tM5RsFhv8gfIFIAAiTHTXjK4IHOwgsB5QViCCcCALqAGk"
        "aihYSV3INsIUEC8ITUAJAcYQKsBjpXL5AS4IBf6dA==")

    def _archive_runtime(self, directory: pathlib.Path) -> str:
        decoder = directory / "rack_patch_decode"
        completed = subprocess.run(
            [str(HERE / "build_rack_patch_decode.sh"), str(decoder)],
            capture_output=True, text=True, timeout=60)
        self.assertEqual(0, completed.returncode, completed.stderr)
        return str(decoder)

    def test_decoder_build_rejects_directory_output(self) -> None:
        # mv treats a directory as a container and succeeds at the wrong path.
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            directory = root / "target"
            directory.mkdir()
            sentinel = directory / "rack_patch_decode"
            link = root / "redirect"
            link.symlink_to(directory, target_is_directory=True)
            for output in (directory, link):
                with self.subTest(output=output.name):
                    sentinel.write_bytes(b"keep")
                    result = subprocess.run(
                        [str(HERE / "build_rack_patch_decode.sh"), str(output)],
                        capture_output=True, encoding="utf-8", timeout=60)
                    self.assertEqual(b"keep", sentinel.read_bytes()[:8])
                    self.assertNotEqual(0, result.returncode)
                    self.assertIn("directory", result.stderr)
                    self.assertEqual([sentinel], list(directory.iterdir()))

    @unittest.skipUnless(sys.platform == "darwin",
                         "Forge compares the saved-patch decoder's Mach-O identity")
    def test_decoder_rebuild_retains_its_stamp_identity(self) -> None:
        # The linker folds the output basename into its ad-hoc signature
        # and UUID. Repackaging identical inputs must not signal drift.
        with tempfile.TemporaryDirectory() as tmp:
            base = pathlib.Path(tmp)
            first = pathlib.Path(self._archive_runtime(base / "original"))
            second = pathlib.Path(self._archive_runtime(base / "rebuild"))
            self.assertEqual(hashlib.sha256(first.read_bytes()).hexdigest(),
                             hashlib.sha256(second.read_bytes()).hexdigest())

    @unittest.skipUnless(sys.platform == "darwin",
                         "requested Mach-O architecture is a macOS surface")
    def test_decoder_build_honors_requested_architecture(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            decoder = pathlib.Path(tmp) / "rack_patch_decode"
            environment = os.environ.copy()
            environment["PULP_RACK_PATCH_DECODE_ARCH"] = "x86_64"
            completed = subprocess.run(
                [str(HERE / "build_rack_patch_decode.sh"), str(decoder)],
                env=environment, capture_output=True, text=True, timeout=60)
            self.assertEqual(0, completed.returncode, completed.stderr)
            architecture = subprocess.run(
                ["/usr/bin/lipo", "-archs", str(decoder)],
                capture_output=True, text=True, timeout=10)
            self.assertEqual(0, architecture.returncode, architecture.stderr)
            self.assertEqual("x86_64", architecture.stdout.strip())

    def launch_fixture(self, artifact_name="demo.vcv", module_count=1):
        temp = tempfile.TemporaryDirectory()
        root = pathlib.Path(temp.name)
        app = root / "VCV Rack 2 Free.app"
        app.mkdir()
        artifact = root / artifact_name
        artifact.write_text(json.dumps({
            "modules": [{"id": index, "plugin": "Core",
                         "model": "AudioInterface2"}
                        for index in range(1, module_count + 1)],
            "cables": []}))
        log = root / "log.txt"
        log.write_text("")
        return temp, str(app), str(artifact), str(log)

    def test_macos_launch_delivers_patch_as_a_document(self) -> None:
        artifact = "/tmp/a generated patch.vcv"
        app = "/Applications/VCV Rack 2 Free.app"
        self.assertEqual(
            [sys.executable, str(HERE / "rack_open.py"), "--app",
             app, "--patch", artifact],
            generate.rack_launch_command(artifact, platform="darwin", app=app))
        self.assertEqual(
            [generate.RACK_APP, artifact],
            generate.rack_launch_command(artifact, platform="linux"))
        self.assertEqual(
            "open it with:  " + pathlib.Path(sys.executable).as_posix() + " " +
            str(HERE / "rack_open.py") + " --app "
            "'/Applications/VCV Rack 2 Free.app' --patch "
            "'/tmp/a generated patch.vcv'",
            generate.rack_open_instruction(
                artifact, platform="darwin", app=app))

    def test_patch_count_and_hash_come_from_one_byte_snapshot(self) -> None:
        payload = json.dumps({
            "modules": [{"id": 1}, {"id": 2}], "cables": []}).encode()
        with mock.patch.object(pathlib.Path, "read_bytes",
                               return_value=payload) as read:
            modules, digest = rack_open._patch_identity("/tmp/changing.vcv")
        read.assert_called_once_with()
        self.assertEqual(2, modules)
        self.assertEqual(hashlib.sha256(payload).hexdigest(), digest)

    @unittest.skipUnless(sys.platform == "darwin",
                         "Rack's packaged launcher is a macOS surface")
    def test_rack_saved_zstd_tar_uses_raw_archive_identity(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            decoder = self._archive_runtime(pathlib.Path(tmp))
            for name in ("rack-saved-rack2-valid.vcv",
                         "rack-saved-valid.vcv"):
                with self.subTest(name=name):
                    fixture = HERE / "test_fixtures/rack-open" / name
                    payload = fixture.read_bytes()
                    modules, digest = rack_open._patch_identity(
                        str(fixture), _decoder=decoder)
                    self.assertEqual(2, modules)
                    self.assertEqual(
                        hashlib.sha256(payload).hexdigest(), digest)

    @unittest.skipUnless(sys.platform == "darwin",
                         "Rack's packaged launcher is a macOS surface")
    def test_rack_saved_patch_accepts_only_metadata_only_appledouble(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            decoder = self._archive_runtime(pathlib.Path(tmp) / "build")
            valid = base64.b64decode(self.APPLEDOUBLE_VALID)
            archive = pathlib.Path(tmp) / "appledouble.vcv"
            archive.write_bytes(valid)
            modules, digest = rack_open._patch_identity(
                str(archive), _decoder=decoder)
            self.assertEqual(2, modules)
            self.assertEqual(hashlib.sha256(valid).hexdigest(), digest)

            cases = {
                self.APPLEDOUBLE_BAD_MAGIC: "AppleDouble member ._. has the wrong magic",
                self.APPLEDOUBLE_RESOURCE_FORK:
                    "contains a resource fork rather than metadata only",
                self.APPLEDOUBLE_WRONG_NAME:
                    "unsupported regular member: ._other",
            }
            for encoded, message in cases.items():
                with self.subTest(message=message):
                    completed = subprocess.run(
                        [decoder], input=base64.b64decode(encoded),
                        capture_output=True, timeout=10)
                    self.assertEqual(1, completed.returncode)
                    self.assertIn(message, completed.stderr.decode())

    @unittest.skipUnless(sys.platform == "darwin",
                         "Rack's packaged launcher is a macOS surface")
    def test_packaged_launcher_reads_saved_patch_without_tool_path(self) -> None:
        fixture = HERE / "test_fixtures/rack-open/rack-saved-rack2-valid.vcv"
        with tempfile.TemporaryDirectory() as tmp:
            isolated_root = pathlib.Path(tmp)
            built_decoder = self._archive_runtime(isolated_root / "build")
            isolated = isolated_root / "rack_open.py"
            shutil.copy2(HERE / "rack_open.py", isolated)
            shutil.copy2(built_decoder, isolated_root / "rack_patch_decode")
            probe = (
                "import importlib.util,json,sys;"
                "s=importlib.util.spec_from_file_location('rack_open',sys.argv[1]);"
                "m=importlib.util.module_from_spec(s);s.loader.exec_module(m);"
                "print(json.dumps(m._patch_identity(sys.argv[2])))")
            completed = subprocess.run(
                [sys.executable, "-I", "-c", probe,
                 str(isolated), str(fixture)],
                env={"PATH": "/usr/bin:/bin:/usr/sbin:/sbin"},
                capture_output=True, text=True, timeout=30)
        self.assertEqual(0, completed.returncode, completed.stderr)
        modules, digest = json.loads(completed.stdout)
        self.assertEqual(2, modules)
        self.assertEqual(hashlib.sha256(fixture.read_bytes()).hexdigest(), digest)

    @unittest.skipUnless(sys.platform == "darwin",
                         "Rack's packaged launcher is a macOS surface")
    def test_saved_archive_bundled_decoder_is_relative_to_resources(self) -> None:
        fixture = HERE / "test_fixtures/rack-open/rack-saved-rack2-valid.vcv"
        with tempfile.TemporaryDirectory() as tmp:
            resources = pathlib.Path(tmp) / "Fixture.component/Contents/Resources"
            scripts = resources / "tools/rack"
            scripts.mkdir(parents=True)
            self._archive_runtime(resources / "build")
            with mock.patch.object(rack_open, "__file__", str(scripts / "rack_open.py")):
                self.assertEqual((2, hashlib.sha256(fixture.read_bytes()).hexdigest()),
                                 rack_open._patch_identity(str(fixture)))
                with self.assertRaisesRegex(ValueError, "unavailable"):
                    rack_open._patch_identity(str(fixture), _decoder=str(scripts / "missing"))

            # A loose script must not discover an executable by climbing out
            # of its directory, even if a build directory happens to exist.
            other = resources / "misc/rack/rack_open.py"
            with mock.patch.object(rack_open, "__file__", str(other)):
                with self.assertRaisesRegex(ValueError, "unavailable"):
                    rack_open._patch_identity(str(fixture))

    @staticmethod
    def _saved_wavetable_archive(entries: list[tuple[str, bytes | None]]) -> bytes:
        # A single raw Zstandard block around a tiny USTAR, so these fixtures
        # require neither the zstd executable nor Python's optional bindings.
        import io
        import tarfile
        dest = io.BytesIO()
        with tarfile.open(fileobj=dest, mode="w", format=tarfile.USTAR_FORMAT) as tar:
            for name, payload in entries:
                info = tarfile.TarInfo(name)
                info.type = tarfile.DIRTYPE if payload is None else tarfile.REGTYPE
                info.size = len(payload or b"")
                tar.addfile(info, io.BytesIO(payload or b""))
        raw = dest.getvalue()
        assert len(raw) < 128 * 1024
        return (b"\x28\xb5\x2f\xfd\xa0" + len(raw).to_bytes(4, "little") +
                (len(raw) * 8 + 1).to_bytes(3, "little") + raw)

    @unittest.skipUnless(sys.platform == "darwin",
                         "Rack's packaged launcher is a macOS surface")
    def test_saved_rack_wavetable_is_not_extracted_or_mistaken_for_patch(self) -> None:
        import io
        import wave
        wav = io.BytesIO()
        with wave.open(wav, "wb") as audio:
            audio.setparams((1, 2, 256, 0, "NONE", "uncompressed"))
            audio.writeframes(b"\x02\x00\x03\x00" * 512)
        table = wav.getvalue()
        module = "./modules/1878679374588749/"
        data = b'{"modules":[{"id":1878679374588749,"plugin":"Fundamental","model":"VCO2"}]}'
        root = [("./", None), ("./modules/", None), ("./patch.json", data)]
        saved = root + [(module, None), (module + "wavetable.wav", table)]
        with tempfile.TemporaryDirectory() as tmp:
            base = pathlib.Path(tmp)
            decoder = self._archive_runtime(base / "build")
            archive = base / "template.vcv"
            original = self._saved_wavetable_archive(saved)
            archive.write_bytes(original)
            self.assertEqual(
                (1, hashlib.sha256(original).hexdigest()),
                rack_open._patch_identity(str(archive), _decoder=decoder))
            self.assertEqual(data, rack_open._read_archived_patch_json(original, _decoder=decoder))
            self.assertEqual(original, archive.read_bytes())
            for label, entries in {
                "orphaned modules": root,
                "missing table": saved[:-1],
                "duplicate": saved + [saved[-1]],
                "repeated modules": saved + [("./modules/", None)],
                "oversize id": root + [("./modules/9007199254740992/", None),
                                       ("./modules/9007199254740992/wavetable.wav", table)],
                "duplicate directory": saved + [saved[-2]],
                "non-numeric": root + [("./modules/ab/", None),
                                       ("./modules/ab/wavetable.wav", table)],
                "alias": root + [("./modules/001/", None),
                                 ("./modules/001/wavetable.wav", table)],
                "missing parent": root + [saved[-1]],
                "unknown file": saved + [(module + "notes.txt", b"hello")],
                "other JSON": saved + [(module + "patch.json", data)],
                "empty table": saved[:-1] + [(module + "wavetable.wav", b"")],
                "wrong type": saved[:-1] + [(module + "wavetable.wav", data)],
                "truncated wave": saved[:-1] + [(module + "wavetable.wav", table[:-1])],
                "subdirectory": saved + [(module + "other/", None)],
            }.items():
                with self.subTest(label=label), self.assertRaisesRegex(ValueError, "malformed"):
                    rack_open._read_archived_patch_json(
                        self._saved_wavetable_archive(entries), _decoder=decoder)
            self.assertFalse((base / "modules").exists())

    @unittest.skipUnless(sys.platform == "darwin",
                         "Rack's packaged launcher is a macOS surface")
    def test_saved_archive_failures_are_specific(self) -> None:
        fixtures = HERE / "test_fixtures/rack-open"
        with tempfile.TemporaryDirectory() as tmp:
            decoder = self._archive_runtime(pathlib.Path(tmp) / "build")
            cases = [
                ("rack-saved-missing.vcv",
                 "unsupported regular member: readme.txt"),
                ("rack-saved-malformed.vcv", "patch.json is not valid JSON"),
            ]
            for name, message in cases:
                with self.subTest(name=name), self.assertRaisesRegex(
                        ValueError, message):
                    rack_open._patch_identity(
                        str(fixtures / name), _decoder=decoder)

            valid = (fixtures / "rack-saved-valid.vcv").read_bytes()
            truncated = pathlib.Path(tmp) / "truncated.vcv"
            truncated.write_bytes(valid[:32])
            with self.assertRaisesRegex(ValueError, "malformed"):
                rack_open._patch_identity(
                    str(truncated), _decoder=decoder)

    @unittest.skipUnless(sys.platform == "darwin",
                         "Rack's packaged launcher is a macOS surface")
    def test_saved_archive_decoder_rejects_unsafe_members_without_writes(
            self) -> None:
        fixtures = HERE / "test_fixtures/rack-open"
        cases = {
            "rack-saved-traversal.vcv": "traverses its root",
            "rack-saved-absolute.vcv": "absolute",
            "rack-saved-symlink.vcv": "non-regular",
            "rack-saved-hardlink.vcv": "non-regular",
            "rack-saved-oversized.vcv": "exceeds the safety limit",
            "rack-saved-duplicate.vcv": "duplicate patch.json",
            "rack-saved-checksum.vcv": "checksum does not match",
            "rack-saved-trailing.vcv": "ambiguous trailing data",
            "rack-saved-nonregular.vcv": "unsupported directory",
            "rack-saved-root-directory-payload.vcv": "unsupported directory",
            "rack-saved-nested-directory.vcv": "unsupported directory",
            "rack-saved-extra-root-regular.vcv":
                "unsupported regular member: readme.txt",
            "rack-saved-extra-nested-regular.vcv":
                "unsupported regular member: metadata/readme.txt",
        }
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            decoder = self._archive_runtime(root / "build")
            sentinel = root / "escape"
            sentinel.write_bytes(b"unchanged sentinel")
            before = {
                path.relative_to(root): path.read_bytes()
                for path in root.rglob("*") if path.is_file()
            }
            environment = {
                "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
                "TMPDIR": str(root / "private"),
            }
            (root / "private").mkdir()
            for name, message in cases.items():
                with self.subTest(name=name):
                    completed = subprocess.run(
                        [decoder], input=(fixtures / name).read_bytes(),
                        env=environment, capture_output=True, timeout=10)
                    self.assertEqual(1, completed.returncode)
                    self.assertIn(message, completed.stderr.decode())
            after = {
                path.relative_to(root): path.read_bytes()
                for path in root.rglob("*")
                if path.is_file() and path != pathlib.Path(decoder)
            }
            before.pop(pathlib.Path(decoder).relative_to(root))
            self.assertEqual(before, after)

    def test_rack_edition_selection_prefers_the_installed_pro_product(self) -> None:
        pro, free, generic = generate.RACK_APPS
        self.assertEqual(
            pro, generate.select_rack_app([pro, free], [pro]))
        self.assertEqual(
            pro, generate.select_rack_app([pro, free], [free]))
        self.assertEqual(
            pro, generate.select_rack_app([pro, free], []))
        self.assertEqual(
            pro, generate.select_rack_app([pro, generic, free], [pro, free]))
        self.assertEqual(
            pro, generate.select_rack_app([pro, generic, free], [generic]))
        self.assertEqual(
            free, generate.select_rack_app([generic, free], []))
        self.assertIsNone(generate.select_rack_app([], []))

        # Exhaust the small state space. A stale sibling process cannot override
        # the installed preference: Pro, Free, then the legacy generic bundle.
        for installed_bits in range(8):
            installed = [app for i, app in enumerate(generate.RACK_APPS)
                         if installed_bits & (1 << i)]
            for running_bits in range(8):
                running = [app for i, app in enumerate(generate.RACK_APPS)
                           if running_bits & (1 << i) and app in installed]
                expected = next((app for app in generate.RACK_APPS
                                 if app in installed), None)
                self.assertEqual(
                    expected, generate.select_rack_app(installed, running))

    def test_macos_rack_detector_error_never_launches_an_edition(self) -> None:
        pro = generate.RACK_APPS[0]
        with mock.patch.object(generate.sys, "platform", "darwin"), \
                mock.patch.object(generate.os.path, "isdir",
                               side_effect=lambda path: path == pro), \
                mock.patch.object(rack_open, "rack_running",
                                  side_effect=RuntimeError("pgrep exit 2")), \
                mock.patch.object(generate.subprocess, "Popen") as popen:
            with self.assertRaisesRegex(RuntimeError, "pgrep exit 2"):
                generate.launch("/tmp/demo.vcv")
        popen.assert_not_called()

    def test_module_and_patch_generators_share_the_edition_policy(self) -> None:
        app_names = tuple(pathlib.Path(app).name.removesuffix(".app")
                          for app in generate.RACK_APPS)
        self.assertEqual(app_names, patch.RACK_APPS)
        pro, free, generic = patch.RACK_APPS
        self.assertEqual(
            pro, patch.rack_app_name(
                running=lambda name: False,
                installed=lambda name: name in {pro, free}))
        self.assertEqual(
            pro, patch.rack_app_name(
                running=lambda name: name == free,
                installed=lambda name: name in {pro, free}))
        self.assertEqual(
            pro, patch.rack_app_name(
                running=lambda name: name == generic,
                installed=lambda name: name in {pro, free, generic}))
        self.assertEqual(
            free, patch.rack_app_name(
                running=lambda name: False,
                installed=lambda name: name in {free, generic}))
        self.assertEqual(
            generic, patch.rack_app_name(
                running=lambda name: False,
                installed=lambda name: name == generic))

    def test_module_restart_never_treats_detector_error_as_stopped(self) -> None:
        name = "VCV Rack 2 Pro"
        app = "/Applications/VCV Rack 2 Pro.app"
        with mock.patch.object(patch, "rack_app_name", return_value=name), \
                mock.patch.object(rack_open, "rack_running",
                                  side_effect=[True,
                                               RuntimeError("pgrep exit 2")]), \
                mock.patch("subprocess.run",
                           return_value=mock.Mock(returncode=0)) as run:
            with self.assertRaisesRegex(RuntimeError, "pgrep exit 2"):
                patch.restart_rack()
        self.assertEqual(
            [mock.call(["osascript", "-e",
                        'tell application "VCV Rack 2 Pro" to quit'],
                       capture_output=True)],
            run.call_args_list)
        self.assertNotIn(mock.call(["open", "-a", name], capture_output=True),
                         run.call_args_list)

        # A different running edition is not confused with the selected app.
        with mock.patch.object(patch, "rack_app_name", return_value=name), \
                mock.patch.object(rack_open, "rack_running",
                                  return_value=False) as running, \
                mock.patch("subprocess.run") as run:
            self.assertEqual(
                (True, "Rack was not running; it will pick the module up next launch"),
                patch.restart_rack())
        running.assert_called_once_with(app)
        run.assert_not_called()

    def test_rack_evidence_is_exact_ordered_and_complete(self) -> None:
        expected = "/tmp/demo.vcv"
        self.assertTrue(rack_open.open_evidence(
            "Loading patch /tmp/demo.vcv\nCreating module Forge A\n"
            "Creating module Core Audio\n", expected, 2))
        self.assertFalse(rack_open.open_evidence(
            "Loading patch /tmp/demo.vcv.old\nCreating module Forge A\n",
            expected, 1))
        self.assertFalse(rack_open.open_evidence(
            "Creating module Forge AUTOSAVE\nLoading patch /tmp/demo.vcv\n",
            expected, 1))
        self.assertFalse(rack_open.open_evidence(
            "Loading patch /tmp/demo.vcv\nCreating module Forge A\n",
            expected, 2))
        self.assertFalse(rack_open.open_evidence(
            "Loading patch /tmp/demo.vcv\nCreating module Forge A\n"
            "Loading patch /tmp/other.vcv\nCreating module Forge B\n",
            expected, 2))

    def test_latest_evidence_requires_latest_exact_patch_and_module_count(self) -> None:
        expected = "/tmp/a generated patch.vcv"
        earlier_only = (
            f'Loading patch "{expected}"\n'
            "Creating module Forge A\nCreating module Forge B\n"
            "Loading patch /tmp/other.vcv\nCreating module Forge C\n")
        self.assertFalse(
            rack_open.latest_open_evidence(earlier_only, expected, 2))

        latest_exact = (
            "Loading patch /tmp/other.vcv\nCreating module Forge C\n"
            f'Loading patch "{expected}"\n'
            "Creating module widget Forge A\n"
            "Creating module Forge A\nCreating module Forge B\n")
        self.assertEqual(
            [f'Loading patch "{expected}"',
             "Creating module Forge A", "Creating module Forge B"],
            rack_open.latest_open_evidence(latest_exact, expected, 2))
        self.assertFalse(
            rack_open.latest_open_evidence(latest_exact, expected, 3))

    def test_running_rack_detection_uses_macos_supported_regex(self) -> None:
        app = "/Applications/VCV Rack 2 Free.app"
        with mock.patch.object(rack_open.subprocess, "run",
                               return_value=mock.Mock(returncode=0)) as run:
            self.assertTrue(rack_open.rack_running(app))
        self.assertEqual(
            ["pgrep", "-f",
             r"^/Applications/VCV\ Rack\ 2\ Free\.app/Contents/MacOS/Rack($| )"],
            run.call_args.args[0])

        with mock.patch.object(rack_open.subprocess, "run",
                               return_value=mock.Mock(returncode=1)):
            self.assertFalse(rack_open.rack_running(app))
        with mock.patch.object(rack_open.subprocess, "run",
                               return_value=mock.Mock(returncode=2)):
            with self.assertRaisesRegex(RuntimeError, "pgrep exit 2"):
                rack_open.rack_running(app)

    def test_rack_process_identity_binds_pid_and_start_time(self) -> None:
        app = "/Applications/VCV Rack 2 Pro.app"
        process = "72076:1786570779.435535"
        with mock.patch.object(
                rack_open.subprocess, "run",
                return_value=mock.Mock(returncode=0, stdout="72076\n")) as run, \
                mock.patch.object(
                    rack_open, "_native_process_identity",
                    return_value=process) as native_identity:
            self.assertEqual(
                process, rack_open._rack_process_identity(app))
        run.assert_called_once_with(
            ["pgrep", "-f",
             r"^/Applications/VCV\ Rack\ 2\ Pro\.app/Contents/MacOS/Rack($| )"],
            capture_output=True, text=True, timeout=2.0)
        native_identity.assert_called_once_with(
            72076, rack_open._app_binary(app))

        with mock.patch.object(
                rack_open.subprocess, "run",
                return_value=mock.Mock(returncode=0, stdout="41\n42\n")), \
                mock.patch.object(
                    rack_open, "_native_process_identity") as native_identity:
            self.assertIsNone(rack_open._rack_process_identity(app))
        native_identity.assert_not_called()

    def test_native_process_identity_revalidates_binary_and_start_time(self) -> None:
        pid = 72076
        binary = "/Applications/VCV Rack 2 Pro.app/Contents/MacOS/Rack"
        library = mock.Mock()

        def read_path(actual_pid, buffer, _buffer_size):
            self.assertEqual(pid, actual_pid)
            buffer.value = os.fsencode(binary)
            return len(buffer.value)

        def read_info(actual_pid, flavor, argument, buffer, buffer_size):
            self.assertEqual(pid, actual_pid)
            self.assertEqual(rack_open._PROC_PIDTBSDINFO, flavor)
            self.assertEqual(0, argument)
            self.assertEqual(
                rack_open.ctypes.sizeof(rack_open._ProcBsdInfo), buffer_size)
            info = rack_open.ctypes.cast(
                buffer,
                rack_open.ctypes.POINTER(rack_open._ProcBsdInfo)).contents
            info.pbi_pid = pid
            info.pbi_start_tvsec = 1786570779
            info.pbi_start_tvusec = 435535
            return buffer_size

        library.proc_pidpath.side_effect = read_path
        library.proc_pidinfo.side_effect = read_info
        self.assertEqual(
            "72076:1786570779.435535",
            rack_open._native_process_identity(
                pid, binary, _library=library))
        library.proc_pidpath.assert_called_once()
        library.proc_pidinfo.assert_called_once()

    def test_native_process_identity_rejects_mismatch_or_denied_info(self) -> None:
        pid = 72076
        binary = "/Applications/VCV Rack 2 Pro.app/Contents/MacOS/Rack"

        wrong_binary = mock.Mock()

        def read_wrong_path(_pid, buffer, _buffer_size):
            buffer.value = b"/Applications/VCV Rack 2 Free.app/Contents/MacOS/Rack"
            return len(buffer.value)

        wrong_binary.proc_pidpath.side_effect = read_wrong_path
        self.assertIsNone(rack_open._native_process_identity(
            pid, binary, _library=wrong_binary))
        wrong_binary.proc_pidinfo.assert_not_called()

        denied = mock.Mock()

        def read_expected_path(_pid, buffer, _buffer_size):
            buffer.value = os.fsencode(binary)
            return len(buffer.value)

        denied.proc_pidpath.side_effect = read_expected_path
        denied.proc_pidinfo.return_value = -1
        self.assertIsNone(rack_open._native_process_identity(
            pid, binary, _library=denied))

        with mock.patch.object(rack_open, "_load_libproc", return_value=None):
            self.assertIsNone(rack_open._native_process_identity(pid, binary))

    def test_focus_activates_the_exact_app_without_a_document(self) -> None:
        app = "/Applications/VCV Rack 2 Pro.app"
        with mock.patch.object(rack_open.subprocess, "run") as run:
            rack_open._focus(app)
        run.assert_called_once_with(
            ["/usr/bin/open", "-a", app], check=True)

    def test_cold_and_warm_success_never_quit(self) -> None:
        for already_running in (False, True):
            with self.subTest(already_running=already_running):
                temp, app, artifact, log = self.launch_fixture()
                with temp, \
                        mock.patch.object(rack_open, "rack_running",
                                          return_value=already_running), \
                        mock.patch.object(rack_open, "_document_open") as opened, \
                        mock.patch.object(rack_open, "_wait_for_evidence",
                                          return_value=["proved"]), \
                        mock.patch.object(rack_open, "_quit") as quit_app:
                    self.assertEqual(
                        ["proved"], rack_open.open_patch(app, artifact, log))
                opened.assert_called_once_with(app, os.path.realpath(artifact))
                quit_app.assert_not_called()

    def test_running_exact_patch_focuses_without_handoff_or_quit(self) -> None:
        temp, app, artifact, log = self.launch_fixture(
            artifact_name="a generated patch.vcv", module_count=2)
        pathlib.Path(log).write_text(
            f'Loading patch "{os.path.realpath(artifact)}"\n'
            "Creating module Forge A\nCreating module Core Audio\n")
        with mock.patch.object(rack_open, "_rack_process_identity",
                               return_value="72076:Sat Aug  8 18:00:00 2026"):
            rack_open._record_verified_open(
                app, artifact, 2, log, rack_open._file_sha256(artifact))
        with temp, \
                mock.patch.object(rack_open, "rack_running", return_value=True), \
                mock.patch.object(rack_open, "_rack_process_identity",
                                  return_value="72076:Sat Aug  8 18:00:00 2026"), \
                mock.patch.object(rack_open, "_focus") as focus, \
                mock.patch.object(rack_open, "_document_open") as opened, \
                mock.patch.object(rack_open, "_wait_for_evidence") as waited, \
                mock.patch.object(rack_open, "_quit") as quit_app, \
                mock.patch.object(rack_open, "_wait_stopped") as stopped:
            evidence = rack_open.open_patch(app, artifact, log)
        self.assertEqual(
            [f'Loading patch "{os.path.realpath(artifact)}"',
             "Creating module Forge A", "Creating module Core Audio"],
            evidence)
        focus.assert_called_once_with(app)
        opened.assert_not_called()
        waited.assert_not_called()
        quit_app.assert_not_called()
        stopped.assert_not_called()

    def test_unrelated_trailing_log_growth_preserves_same_patch_focus(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        process = "72076:Sat Aug  8 18:00:00 2026"
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        with mock.patch.object(rack_open, "_rack_process_identity",
                               return_value=process):
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))
        with pathlib.Path(log).open("a") as stream:
            stream.write(
                "Creating module widget Forge A\n"
                "Loaded SVG res/panel.svg\n"
                "Network request completed\n"
                "Autosaving patch\nSaving settings\n")
        with temp, \
                mock.patch.object(rack_open, "rack_running", return_value=True), \
                mock.patch.object(rack_open, "_rack_process_identity",
                                  return_value=process), \
                mock.patch.object(rack_open, "_focus") as focus, \
                mock.patch.object(rack_open, "_document_open") as opened, \
                mock.patch.object(rack_open, "_quit") as quit_app:
            evidence = rack_open.open_patch(app, artifact, log)
        self.assertEqual(
            [f"Loading patch {os.path.realpath(artifact)}",
             "Creating module Forge A"], evidence)
        focus.assert_called_once_with(app)
        opened.assert_not_called()
        quit_app.assert_not_called()

    def test_identity_settle_is_bounded_when_segment_never_stabilizes(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        process = "72076:Sat Aug  8 18:00:00 2026"
        selected = rack_open._file_sha256(artifact)
        logs = [
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n",
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge B\n",
        ]
        reads = 0
        now = 0.0

        def changing_log(_path):
            nonlocal reads
            value = logs[reads % 2]
            reads += 1
            return value

        def clock():
            return now

        def sleep(seconds):
            nonlocal now
            now += seconds

        with temp, \
                mock.patch.object(rack_open, "_read",
                                  side_effect=changing_log), \
                mock.patch.object(rack_open, "_rack_process_identity",
                                  return_value=process):
            rack_open._record_verified_open(
                app, artifact, 1, log, selected,
                settle_timeout=0.2, poll_interval=0.05,
                _clock=clock, _sleep=sleep)
            self.assertFalse(rack_open._identity_path(log).exists())
        self.assertGreaterEqual(reads, 2)
        self.assertLessEqual(now, 0.2)

    def test_record_never_rebinds_to_a_later_completed_load(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        process = "72076:Sat Aug  8 18:00:00 2026"
        selected = rack_open._file_sha256(artifact)
        proven = [
            f"Loading patch {os.path.realpath(artifact)}",
            "Creating module Forge Original",
        ]
        # A second same-path load completed before recording began. Path,
        # process, module count and selected bytes all still agree; only the
        # invocation-owned evidence prevents rebinding to this later load.
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge Replacement\n")
        with temp, mock.patch.object(rack_open, "_rack_process_identity",
                                     return_value=process):
            rack_open._record_verified_open(
                app, artifact, 1, log, selected,
                proven_evidence=proven)
            self.assertFalse(rack_open._identity_path(log).exists())

    def test_invalid_second_snapshot_aborts_without_rebinding(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        selected = rack_open._file_sha256(artifact)
        identity = {
            "version": 3, "app": os.path.realpath(app),
            "patch": os.path.realpath(artifact),
            "patch_sha256": selected, "modules": 1,
            "log_inode": os.stat(log).st_ino, "load_count": 1,
            "evidence_sha256": "proof", "process_identity": "41:start",
        }
        evidence = ["Loading patch exact", "Creating module Forge A"]
        with temp, \
                mock.patch.object(
                    rack_open, "_open_identity_snapshot",
                    side_effect=[(identity, evidence), None]) as sampled, \
                mock.patch.object(rack_open, "_write_identity") as written:
            rack_open._record_verified_open(
                app, artifact, 1, log, selected,
                settle_timeout=0.2, poll_interval=0.0)
        self.assertEqual(2, sampled.call_count)
        written.assert_not_called()

    def test_patch_change_during_recording_fails_exact_open_verification(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        selected = rack_open._file_sha256(artifact)
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        pathlib.Path(artifact).write_text(json.dumps({
            "modules": [{"id": 1, "plugin": "Fundamental", "model": "VCO"}],
            "cables": []}))
        with temp, self.assertRaisesRegex(RuntimeError,
                                          "selected Rack patch changed"):
            rack_open._record_verified_open(
                app, artifact, 1, log, selected,
                proven_evidence=[
                    f"Loading patch {os.path.realpath(artifact)}",
                    "Creating module Forge A",
                ])

    def test_unreadable_patch_during_recording_fails_exact_open_verification(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        selected = rack_open._file_sha256(artifact)
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        pathlib.Path(artifact).unlink()
        with temp, self.assertRaisesRegex(RuntimeError,
                                          "selected Rack patch became unreadable"):
            rack_open._record_verified_open(
                app, artifact, 1, log, selected,
                proven_evidence=[
                    f"Loading patch {os.path.realpath(artifact)}",
                    "Creating module Forge A",
                ])

    def test_snapshot_finishing_at_deadline_cannot_publish_identity(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        selected = rack_open._file_sha256(artifact)
        identity = {
            "version": 3, "app": os.path.realpath(app),
            "patch": os.path.realpath(artifact),
            "patch_sha256": selected, "modules": 1,
            "log_inode": os.stat(log).st_ino, "load_count": 1,
            "evidence_sha256": "proof", "process_identity": "41:start",
        }
        evidence = ["Loading patch exact", "Creating module Forge A"]
        now = 0.0

        def clock():
            return now

        def slow_snapshot(*_args, **_kwargs):
            nonlocal now
            now += 0.06
            return identity, evidence

        with temp, \
                mock.patch.object(rack_open, "_open_identity_snapshot",
                                  side_effect=slow_snapshot), \
                mock.patch.object(rack_open, "_write_identity") as written:
            rack_open._record_verified_open(
                app, artifact, 1, log, selected,
                settle_timeout=0.1, poll_interval=0.0,
                _clock=clock, _sleep=lambda _seconds: None)
        self.assertGreaterEqual(now, 0.1)
        written.assert_not_called()

    def test_same_path_rewrite_with_same_module_count_is_not_existing_identity(self) -> None:
        temp, app, artifact, log = self.launch_fixture(
            artifact_name="refined patch.vcv")
        pathlib.Path(log).write_text(
            f'Loading patch "{os.path.realpath(artifact)}"\n'
            "Creating module Forge Before\n")
        with mock.patch.object(rack_open, "_rack_process_identity",
                               return_value="72076:Sat Aug  8 18:00:00 2026"):
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))
        # Normal refinement overwrites patch.vcv in place. Keeping one module
        # proves path + module count is not content identity.
        pathlib.Path(artifact).write_text(json.dumps({
            "modules": [{"id": 1, "plugin": "Fundamental", "model": "VCO"}],
            "cables": []}))
        with temp, \
                mock.patch.object(rack_open, "rack_running", return_value=True), \
                mock.patch.object(rack_open, "_focus") as focus, \
                mock.patch.object(rack_open, "_document_open") as opened, \
                mock.patch.object(rack_open, "_wait_for_evidence",
                                  return_value=["proved fresh"]), \
                mock.patch.object(rack_open, "_quit") as quit_app:
            self.assertEqual(
                ["proved fresh"], rack_open.open_patch(app, artifact, log))
        focus.assert_not_called()
        opened.assert_called_once_with(app, os.path.realpath(artifact))
        quit_app.assert_not_called()

    def test_focus_is_bound_to_the_invocation_selected_digest(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        original = pathlib.Path(artifact).read_bytes()
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge Original\n")
        process = "41:Sat Aug  8 18:00:00 2026"
        with mock.patch.object(rack_open, "_rack_process_identity",
                               return_value=process):
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))

        # Select replacement bytes, then simulate a concurrent rollback to the
        # cached bytes before the shortcut checks the path again.
        pathlib.Path(artifact).write_text(json.dumps({
            "modules": [{"id": 1, "plugin": "Fundamental", "model": "VCO"}],
            "cables": []}))
        _, selected_replacement = rack_open._patch_identity(artifact)
        pathlib.Path(artifact).write_bytes(original)
        with temp, mock.patch.object(rack_open, "_rack_process_identity",
                                     return_value=process):
            self.assertFalse(rack_open._verified_existing_evidence(
                app, artifact, 1, log, selected_replacement))

    def test_same_inode_log_truncation_cannot_reuse_prior_rack_identity(self) -> None:
        temp, app, artifact, log = self.launch_fixture(
            artifact_name="same path.vcv")
        original = pathlib.Path(artifact).read_bytes()
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge Original\n")
        original_inode = os.stat(log).st_ino
        with mock.patch.object(rack_open, "_rack_process_identity",
                               return_value="41:Sat Aug  8 18:00:00 2026"):
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))

        # Rack truncates log.txt in place on restart. Simulate a new run that
        # loaded different bytes at the same path, then the file being restored
        # to the old bytes. Inode, load count, path, hash and module count now
        # all collide; only process start identity distinguishes the Rack run.
        pathlib.Path(artifact).write_text(json.dumps({
            "modules": [{"id": 1, "plugin": "Fundamental", "model": "VCO"}],
            "cables": []}))
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge Replacement\n")
        self.assertEqual(original_inode, os.stat(log).st_ino)
        pathlib.Path(artifact).write_bytes(original)

        with temp, \
                mock.patch.object(rack_open, "rack_running", return_value=True), \
                mock.patch.object(rack_open, "_rack_process_identity",
                                  return_value="42:Sat Aug  8 18:05:00 2026"), \
                mock.patch.object(rack_open, "_focus") as focus, \
                mock.patch.object(rack_open, "_document_open") as opened, \
                mock.patch.object(rack_open, "_wait_for_evidence",
                                  return_value=["proved fresh"]), \
                mock.patch.object(rack_open, "_quit") as quit_app:
            self.assertEqual(
                ["proved fresh"], rack_open.open_patch(app, artifact, log))
        focus.assert_not_called()
        opened.assert_called_once_with(app, os.path.realpath(artifact))
        quit_app.assert_not_called()

    def test_same_process_log_replacement_cannot_reuse_verified_record(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge Original\n")
        process = "41:Sat Aug  8 18:00:00 2026"
        with mock.patch.object(rack_open, "_rack_process_identity",
                               return_value=process):
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))
        # Same inode, process, path and load count, but this text did not
        # produce the verified record and must not inherit it.
        original_inode = os.stat(log).st_ino
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge Replacement\n")
        self.assertEqual(original_inode, os.stat(log).st_ino)
        with temp, mock.patch.object(rack_open, "_rack_process_identity",
                                     return_value=process):
            self.assertFalse(rack_open._matches_recorded_identity(
                app, artifact, 1, log, rack_open._file_sha256(artifact)))

    def test_unwritable_identity_cache_does_not_fail_verified_open(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        with temp, \
                mock.patch.object(rack_open, "_rack_process_identity",
                                  return_value="41:Sat Aug  8 18:00:00 2026"), \
                mock.patch.object(rack_open.tempfile, "mkstemp",
                                  side_effect=PermissionError("read only")):
            # Persistence is only a prerequisite for a later focus shortcut;
            # it cannot invalidate the exact load that already succeeded.
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))

    def test_process_change_while_recording_does_not_publish_identity(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        with temp, mock.patch.object(
                rack_open, "_rack_process_identity",
                side_effect=["41:Sat Aug  8 18:00:00 2026",
                             "42:Sat Aug  8 18:00:01 2026"]):
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))
            self.assertFalse(rack_open._identity_path(log).exists())

    def test_unavailable_process_identity_does_not_publish_identity_cache(
            self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        with temp, mock.patch.object(
                rack_open, "_rack_process_identity", return_value=None):
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))
            self.assertFalse(rack_open._identity_path(log).exists())

    def test_missing_process_identity_cannot_enable_focus_shortcut(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        with mock.patch.object(rack_open, "_rack_process_identity",
                               return_value="41:Sat Aug  8 18:00:00 2026"):
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))
        identity_path = rack_open._identity_path(log)
        identity = json.loads(identity_path.read_text())
        identity["process_identity"] = None
        identity_path.write_text(json.dumps(identity))
        with temp, mock.patch.object(rack_open, "_rack_process_identity",
                                     return_value=None):
            self.assertFalse(rack_open._matches_recorded_identity(
                app, artifact, 1, log, rack_open._file_sha256(artifact)))

    def test_log_change_during_identity_check_abandons_focus(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        process = "41:Sat Aug  8 18:00:00 2026"
        with mock.patch.object(rack_open, "_rack_process_identity",
                               return_value=process):
            rack_open._record_verified_open(
                app, artifact, 1, log, rack_open._file_sha256(artifact))
        snapshot = pathlib.Path(log).read_text()
        with temp, \
                mock.patch.object(rack_open, "_rack_process_identity",
                                  return_value=process), \
                mock.patch.object(rack_open, "_read",
                                  return_value=snapshot +
                                  "Loading patch /tmp/other.vcv\n"):
            self.assertFalse(rack_open._matches_recorded_identity(
                app, artifact, 1, log, rack_open._file_sha256(artifact)))

    def test_patch_rewrite_during_identity_check_abandons_focus(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        process = "41:Sat Aug  8 18:00:00 2026"
        selected_hash = rack_open._file_sha256(artifact)
        with mock.patch.object(rack_open, "_rack_process_identity",
                               return_value=process):
            rack_open._record_verified_open(
                app, artifact, 1, log, selected_hash)
        with temp, \
                mock.patch.object(rack_open, "_rack_process_identity",
                                  return_value=process), \
                mock.patch.object(rack_open, "_file_sha256",
                                  side_effect=[selected_hash, "changed"]):
            self.assertFalse(rack_open._matches_recorded_identity(
                app, artifact, 1, log, selected_hash))

    def test_stale_matching_load_does_not_bypass_different_latest_patch(self) -> None:
        temp, app, artifact, log = self.launch_fixture(
            artifact_name="a generated patch.vcv")
        pathlib.Path(log).write_text(
            f'Loading patch "{os.path.realpath(artifact)}"\n'
            "Creating module Forge A\n"
            "Loading patch /tmp/a different patch.vcv\n"
            "Creating module Forge B\n")
        evidence_attempt = mock.Mock(side_effect=[[], ["proved cold"]])
        with temp, \
                mock.patch.object(rack_open, "rack_running", return_value=True), \
                mock.patch.object(rack_open, "_focus") as focus, \
                mock.patch.object(rack_open, "_document_open") as opened, \
                mock.patch.object(rack_open, "_wait_for_evidence",
                                  evidence_attempt), \
                mock.patch.object(rack_open, "_quit") as quit_app, \
                mock.patch.object(rack_open, "_wait_stopped",
                                  return_value=True) as stopped:
            self.assertEqual(
                ["proved cold"], rack_open.open_patch(app, artifact, log))
        canonical = os.path.realpath(artifact)
        focus.assert_not_called()
        self.assertEqual(
            [mock.call(app, canonical), mock.call(app, canonical)],
            opened.call_args_list)
        quit_app.assert_called_once_with(app)
        stopped.assert_called_once_with(app, 15.0)

    def test_incomplete_existing_module_evidence_uses_document_handoff(self) -> None:
        temp, app, artifact, log = self.launch_fixture(module_count=2)
        pathlib.Path(log).write_text(
            f"Loading patch {os.path.realpath(artifact)}\n"
            "Creating module Forge A\n")
        with temp, \
                mock.patch.object(rack_open, "rack_running", return_value=True), \
                mock.patch.object(rack_open, "_focus") as focus, \
                mock.patch.object(rack_open, "_document_open") as opened, \
                mock.patch.object(rack_open, "_wait_for_evidence",
                                  return_value=["proved fresh"]), \
                mock.patch.object(rack_open, "_quit") as quit_app:
            self.assertEqual(
                ["proved fresh"], rack_open.open_patch(app, artifact, log))
        focus.assert_not_called()
        opened.assert_called_once_with(app, os.path.realpath(artifact))
        quit_app.assert_not_called()

    def test_different_patch_with_unsaved_dialog_fails_closed(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        pathlib.Path(log).write_text(
            "Loading patch /tmp/unsaved-current.vcv\n"
            "Creating module Forge A\n")
        with temp, \
                mock.patch.object(rack_open, "rack_running", return_value=True), \
                mock.patch.object(rack_open, "_focus") as focus, \
                mock.patch.object(rack_open, "_document_open") as opened, \
                mock.patch.object(rack_open, "_wait_for_evidence",
                                  return_value=[]), \
                mock.patch.object(rack_open, "_quit") as quit_app, \
                mock.patch.object(rack_open, "_wait_stopped",
                                  return_value=False) as stopped:
            with self.assertRaisesRegex(RuntimeError, "close/save Rack"):
                rack_open.open_patch(app, artifact, log)
        focus.assert_not_called()
        opened.assert_called_once_with(app, os.path.realpath(artifact))
        quit_app.assert_called_once_with(app)
        stopped.assert_called_once_with(app, 15.0)

    def test_warm_miss_retries_cold_after_nonzero_quit_race(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        events = []
        evidence_attempt = 0
        real_quit = rack_open._quit

        def opened_exact(selected_app, selected_patch):
            events.append(("open", selected_app, selected_patch))

        def evidence_exact(log_path, before, selected_patch, modules, timeout):
            nonlocal evidence_attempt
            evidence_attempt += 1
            events.append(("evidence", evidence_attempt, selected_patch))
            return [] if evidence_attempt == 1 else ["proved cold"]

        def quit_exact(selected_app):
            events.append(("quit", selected_app))
            real_quit(selected_app)

        def stopped_exact(selected_app, timeout):
            events.append(("stopped", selected_app, timeout))
            return True

        with temp, \
                mock.patch.object(rack_open, "rack_running", return_value=True), \
                mock.patch.object(rack_open, "_document_open",
                                  side_effect=opened_exact) as opened, \
                mock.patch.object(rack_open, "_wait_for_evidence",
                                  side_effect=evidence_exact), \
                mock.patch.object(rack_open, "_quit",
                                  side_effect=quit_exact), \
                mock.patch.object(rack_open, "_wait_stopped",
                                  side_effect=stopped_exact) as stopped, \
                mock.patch.object(rack_open.subprocess, "run",
                                  return_value=mock.Mock(returncode=1)) as run:
            self.assertEqual(
                ["proved cold"], rack_open.open_patch(app, artifact, log))
        canonical = os.path.realpath(artifact)
        self.assertEqual(
            [mock.call(app, canonical), mock.call(app, canonical)],
            opened.call_args_list)
        stopped.assert_called_once_with(app, 15.0)
        self.assertIn(
            mock.call(
                ["osascript", "-e",
                 'tell application "VCV Rack 2 Free" to quit'],
                check=False, stdout=rack_open.subprocess.DEVNULL,
                stderr=rack_open.subprocess.DEVNULL),
            run.call_args_list)
        self.assertEqual([
            ("open", app, canonical),
            ("evidence", 1, canonical),
            ("quit", app),
            ("stopped", app, 15.0),
            ("open", app, canonical),
            ("evidence", 2, canonical),
        ], events)

    def test_detector_error_after_warm_miss_never_opens_again(self) -> None:
        temp, app, artifact, log = self.launch_fixture()
        running = mock.Mock(side_effect=[True,
                                        RuntimeError("pgrep exit 2")])
        with temp, \
                mock.patch.object(rack_open, "rack_running", running), \
                mock.patch.object(rack_open, "_document_open") as opened, \
                mock.patch.object(rack_open, "_wait_for_evidence",
                                  return_value=[]), \
                mock.patch.object(rack_open, "_quit"):
            with self.assertRaisesRegex(RuntimeError, "pgrep exit 2"):
                rack_open.open_patch(app, artifact, log)
        opened.assert_called_once_with(app, os.path.realpath(artifact))


class GeneratedSlugSafety(SdkIsolatedTestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.pack = pathlib.Path(self.temp.name)
        (self.pack / "modules").mkdir()
        (self.pack / "src").mkdir()
        self.pack_patch = mock.patch.object(generate, "PACK", str(self.pack))
        self.pack_patch.start()

    def tearDown(self) -> None:
        self.pack_patch.stop()
        self.temp.cleanup()

    def write_manifest(self, filename: str, slug: str) -> pathlib.Path:
        path = self.pack / "modules" / filename
        path.write_text(json.dumps({"modules": [{"slug": slug}]}))
        return path

    def test_existing_manifest_path_is_never_truncated(self) -> None:
        path = self.write_manifest("vco.json", "VCO")
        before = path.read_bytes()

        with self.assertRaisesRegex(generate.ExistingModuleSlug,
                                    "manifest already exists"):
            generate._write_generated_module({"slug": "VCO"}, "replacement")

        self.assertEqual(path.read_bytes(), before)
        self.assertFalse((self.pack / "src" / "VCO.cpp").exists())

    def test_slug_identity_is_refused_across_manifest_filenames_and_case(self) -> None:
        path = self.write_manifest("legacy-name.json", "ExistingVoice")
        before = path.read_bytes()

        with self.assertRaisesRegex(generate.ExistingModuleSlug,
                                    "already declared"):
            generate._write_generated_module(
                {"slug": "EXISTINGVOICE"}, "replacement")

        self.assertEqual(path.read_bytes(), before)
        self.assertEqual(list((self.pack / "src").iterdir()), [])

    def test_existing_source_or_symlink_is_never_followed(self) -> None:
        source = self.pack / "src" / "ORPHAN.cpp"
        source.write_text("keep me")
        with self.assertRaisesRegex(generate.ExistingModuleSlug,
                                    "source file already exists"):
            generate._write_generated_module({"slug": "ORPHAN"}, "replace")
        self.assertEqual(source.read_text(), "keep me")

        dangling = self.pack / "modules" / "linked.json"
        os.symlink(self.pack / "missing-target", dangling)
        with self.assertRaisesRegex(generate.ExistingModuleSlug,
                                    "manifest already exists"):
            generate._write_generated_module({"slug": "LINKED"}, "body")

    def test_unique_slug_writes_both_new_files(self) -> None:
        generate._write_generated_module(
            {"slug": "FRESHVOICE", "name": "Fresh Voice"}, "// dsp\n")

        manifest = json.loads(
            (self.pack / "modules" / "freshvoice.json").read_text())
        self.assertTrue(manifest["forge_generated"])
        self.assertEqual(manifest["modules"][0]["slug"], "FRESHVOICE")
        self.assertEqual((self.pack / "src" / "FRESHVOICE.cpp").read_text(),
                         "// dsp\n")

    def test_invalid_slug_never_constructs_or_escapes_output_paths(self) -> None:
        outside = self.pack.parent / "escaped.cpp"
        for slug in ("../escaped", "/tmp/escaped", "A/B", "A\\B", ".",
                     "MixedCase", "WITH SPACE", ""):
            with self.subTest(slug=slug):
                with self.assertRaisesRegex(generate.InvalidModuleSlug,
                                            "A-Z0-9 only"):
                    generate._write_generated_module(
                        {"slug": slug, "name": "Bad"}, "escape")
                self.assertEqual(list((self.pack / "modules").iterdir()), [])
                self.assertEqual(list((self.pack / "src").iterdir()), [])
                self.assertFalse(outside.exists())


class PromptBudgetSafety(SdkIsolatedTestCase):
    def test_repeated_defaults_use_the_contracts_compact_lossless_form(self) -> None:
        inventory = {"Fixture": {"name": "Fixture", "modules": {
            "Voice": {"name": "Voice", "params": [
                {"id": 3, "name": "Level", "min": 0.0, "max": 1.0,
                 "default": 0.5},
            ]},
        }}}

        rendered = patch.render_inventory(inventory)
        contract = pathlib.Path(patch.CONTRACT).read_text()

        self.assertIn("3=Level[0..1,d=0.5]", rendered)
        self.assertNotIn(", default ", rendered)
        self.assertIn("`d=` is that knob's default value", contract)


class BundledToolchainSafety(SdkIsolatedTestCase):
    def test_installer_copies_prebuilt_decoder_without_compiler_and_preserves_it(
            self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp)
            source = root / "source"
            here = source / "tools/rack"
            here.mkdir(parents=True)
            for name in ("install_toolchain.sh", "build_rack_patch_decode.sh",
                         "rack_patch_decode.cpp"):
                shutil.copy2(HERE / name, here / name)
            shutil.copytree(HERE / "vendor", here / "vendor")
            fixture_dir = here / "test_fixtures/rack-open"
            fixture_dir.mkdir(parents=True)
            shutil.copy2(
                HERE / "test_fixtures/rack-open/rack-saved-rack2-valid.vcv",
                fixture_dir)
            (here / "generate.py").write_text(
                "ROOT = 'fixture'\n"
                "def preflight(root):\n    return None\n")
            (here / "forge_modular.py").write_text(
                "import sys\nraise SystemExit(0)\n")
            vocabulary = source / "tools/dsp_vocabulary.py"
            vocabulary.write_text(
                "for index in range(25): print(f'capability-{index}')\n")
            capability = source / "docs/status/agent-capabilities.json"
            capability.parent.mkdir(parents=True)
            capability.write_text("{}\n")
            (source / "external/fonts").mkdir(parents=True)
            (source / "external/fonts/fixture.txt").write_text("font fixture\n")
            modules = source / "examples/forge-modular/modules"
            modules.mkdir(parents=True)
            (modules / "_plugin.json").write_text("{}\n")
            (modules / "sample.json").write_text("{}\n")
            (source / "examples/forge-modular/src").mkdir()
            for component in ("signal", "simd", "format", "audio", "state",
                              "platform", "runtime", "timebase"):
                include = source / f"core/{component}/include"
                include.mkdir(parents=True)
                (include / "fixture.hpp").write_text("// fixture\n")
            shaper = source / "build/shape_text"
            shaper.parent.mkdir()
            shaper.write_text("#!/bin/sh\nexit 0\n")
            shaper.chmod(0o755)
            decoder = source / "build/rack_patch_decode"
            built = subprocess.run(
                [str(here / "build_rack_patch_decode.sh"), str(decoder)],
                capture_output=True, text=True, timeout=60)
            self.assertEqual(0, built.returncode, built.stderr)

            destination = root / "Application Support/Forge Modular"
            environment = os.environ.copy()
            environment.update({
                "HOME": str(root / "home"),
                "FORGE_MODULAR_HOME": str(destination),
                "CC": "/compiler/must/not/be-used",
                "CXX": "/compiler/must/not/be-used",
            })
            command = ["/bin/bash", str(here / "install_toolchain.sh")]
            first = subprocess.run(
                command, env=environment, capture_output=True,
                text=True, timeout=120)
            self.assertEqual(0, first.returncode, first.stderr)
            self.assertIn(
                "verified the self-contained Rack saved-patch decoder",
                first.stdout)
            installed_decoder = destination / "tools/rack/rack_patch_decode"
            self.assertEqual(0o755, installed_decoder.stat().st_mode & 0o777)
            installed_hash = hashlib.sha256(
                installed_decoder.read_bytes()).hexdigest()

            preserved_patch = destination / "examples/forge-modular/patches/user.vcv"
            preserved_patch.parent.mkdir(parents=True, exist_ok=True)
            preserved_patch.write_bytes(b"user patch")
            valid_decoder = decoder.read_bytes()
            decoder.write_bytes(b"not an executable")
            decoder.chmod(0o755)
            rejected = subprocess.run(
                command, env=environment, capture_output=True,
                text=True, timeout=120)
            self.assertNotEqual(0, rejected.returncode)
            self.assertEqual(
                installed_hash,
                hashlib.sha256(installed_decoder.read_bytes()).hexdigest())
            self.assertEqual(b"user patch", preserved_patch.read_bytes())
            decoder.write_bytes(valid_decoder)
            decoder.chmod(0o755)
            repeated = subprocess.run(
                command, env=environment, capture_output=True,
                text=True, timeout=120)
            self.assertEqual(0, repeated.returncode, repeated.stderr)
            decoded = subprocess.run(
                [str(installed_decoder)], input=(
                    fixture_dir / "rack-saved-rack2-valid.vcv").read_bytes(),
                env={"PATH": "/usr/bin:/bin:/usr/sbin:/sbin"},
                capture_output=True, timeout=10)
            self.assertEqual(0, decoded.returncode, decoded.stderr.decode())
            self.assertEqual(2, len(json.loads(decoded.stdout)["modules"]))
            self.assertEqual(b"user patch", preserved_patch.read_bytes())

    def test_writable_developer_bundle_still_seeds_application_support(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp) / "Forge Modular.app" / "Contents" / "Resources"
            here = root / "tools" / "rack"
            pack = root / "examples" / "forge-modular"
            installed = pathlib.Path(temp) / "Application Support" / "Forge Modular"
            (pack / "modules").mkdir(parents=True)
            (pack / "src").mkdir()
            here.mkdir(parents=True)
            (here / "install_toolchain.sh").write_text("#!/bin/sh\n")
            target = installed / "tools" / "rack" / "generate.py"
            target.parent.mkdir(parents=True)
            target.write_text("# installed\n")
            completed = mock.Mock(returncode=0, stdout="installed\n", stderr="")

            with mock.patch.object(generate, "ROOT", str(root)), \
                    mock.patch.object(generate, "HERE", str(here)), \
                    mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate, "INSTALLED_HOME", str(installed)), \
                    mock.patch.object(generate.subprocess, "run",
                                      return_value=completed) as run, \
                    mock.patch.object(generate.os, "execve",
                                      side_effect=RuntimeError("re-executed")) as execve, \
                    mock.patch.dict(os.environ,
                                    {"FORGE_TOOLCHAIN_SEEDED": ""}):
                with self.assertRaisesRegex(RuntimeError, "re-executed"):
                    generate.ensure_writable_toolchain(
                        ["generate.py", "clock"])

            run.assert_called_once_with(
                ["/bin/bash", str(here / "install_toolchain.sh")],
                capture_output=True, text=True)
            self.assertEqual(sys.executable, execve.call_args.args[0])
            self.assertEqual(
                [sys.executable, str(target), "clock"],
                execve.call_args.args[1])
            self.assertEqual(
                "1", execve.call_args.args[2]["FORGE_TOOLCHAIN_SEEDED"])

    def test_writable_non_bundle_toolchain_stays_in_place(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp) / "toolchain"
            pack = root / "examples" / "forge-modular"
            (pack / "modules").mkdir(parents=True)
            (pack / "src").mkdir()
            with mock.patch.object(generate, "ROOT", str(root)), \
                    mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate.subprocess, "run") as run:
                generate.ensure_writable_toolchain(["generate.py", "clock"])
            run.assert_not_called()


class ExplicitRequestContract(SdkIsolatedTestCase):
    def setUp(self) -> None:
        self.prompt = (
            "Create a 6HP clock. RATE -3..3 default 0; WIDTH 0.05..0.95 "
            "default 0.5; normalled RATE CV input; RESET input; CLOCK 10V "
            "output; PHASE 0..10V output.")
        self.module = {
            "hp": 6,
            "params": [
                {"name": "RATE", "min_value": -3, "max_value": 3,
                 "default_value": 0},
                {"name": "WIDTH", "min_value": 0.05, "max_value": 0.95,
                 "default_value": 0.5},
            ],
            "inputs": [
                {"name": "RATE CV", "normal_volts": 0},
                {"name": "RESET"},
            ],
            "outputs": [
                {"name": "CLOCK", "role": "Clock"},
                {"name": "PHASE", "role": "Cv"},
            ],
        }

    def test_exact_manifest_satisfies_prompt_derived_contract(self) -> None:
        self.assertEqual([], generate.module_intent_problems(
            self.prompt, self.module))

    def test_explicit_width_carries_an_auditable_density_waiver(self) -> None:
        sparse = {
            "hp": 10,
            "params": [{"name": "RATE"}, {"name": "CHARACTER"}],
            "inputs": [{"name": "RATE CV"}, {"name": "CHARACTER CV"}],
            "outputs": [{"name": "ONE"}, {"name": "TWO"}],
        }
        generate.honor_explicit_panel_width(
            "a 10 HP chaotic modulation source", sparse)
        self.assertEqual(
            "User explicitly requested a 10HP panel.",
            sparse["width_waiver"])

    def test_unrequested_width_does_not_bypass_density_gate(self) -> None:
        sparse = {"hp": 10, "params": [], "inputs": [], "outputs": []}
        generate.honor_explicit_panel_width("a chaotic modulation source", sparse)
        self.assertNotIn("width_waiver", sparse)

    def test_model_authored_width_waiver_is_preserved(self) -> None:
        sparse = {"hp": 10, "width_waiver": "Wide touch controller"}
        generate.honor_explicit_panel_width("a 10HP controller", sparse)
        self.assertEqual("Wide touch controller", sparse["width_waiver"])

    def test_empty_model_waiver_does_not_erase_request_authority(self) -> None:
        sparse = {"hp": 10, "width_waiver": ""}
        generate.honor_explicit_panel_width("a 10HP controller", sparse)
        self.assertEqual(
            "User explicitly requested a 10HP panel.",
            sparse["width_waiver"])

    def test_wrong_or_missing_explicit_facts_fail_closed(self) -> None:
        broken = json.loads(json.dumps(self.module))
        broken["hp"] = 8
        broken["params"][1]["default_value"] = 0.25
        broken["inputs"] = broken["inputs"][:1]
        broken["outputs"][0]["role"] = "Gate"
        broken["outputs"] = broken["outputs"][:1]
        problems = generate.module_intent_problems(self.prompt, broken)
        self.assertTrue(any("requested 6HP" in problem for problem in problems))
        self.assertTrue(any("WIDTH requested range/default" in problem
                            for problem in problems))
        self.assertIn("requested RESET input is missing", problems)
        self.assertTrue(any("CLOCK must declare role Clock" in problem
                            for problem in problems))
        self.assertIn("requested output PHASE is missing", problems)


class FailedGenerationTransaction(SdkIsolatedTestCase):
    def test_restore_covers_every_emitter_mutation(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root)
            for sub in ("modules", "src", "res"):
                (pack / sub).mkdir()
                (pack / sub / "original.txt").write_text(sub)
            (pack / "plugin.json").write_text('{"modules": []}\n')
            before = {
                path.relative_to(pack): path.read_bytes()
                for path in pack.rglob("*") if path.is_file()
            }

            transaction = generate.PackSnapshot(pack)
            (pack / "modules" / "new.json").write_text("new")
            (pack / "src" / "generated_modules.hpp").write_text("new")
            (pack / "res" / "NEW.svg").write_text("new")
            (pack / "plugin.json").write_text('{"modules": ["NEW"]}\n')
            transaction.restore()
            transaction.close()

            after = {
                path.relative_to(pack): path.read_bytes()
                for path in pack.rglob("*") if path.is_file()
            }
            self.assertEqual(before, after)

    def test_attempt_artifacts_are_immutable_and_exact(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            path = generate.retain_attempt_text(root, 1, "model-response",
                                                "exact answer\n")
            self.assertEqual("exact answer\n", pathlib.Path(path).read_text())
            with self.assertRaises(FileExistsError):
                generate.retain_attempt_text(root, 1, "model-response",
                                             "replacement")

    def test_unexpected_exception_restores_pack_byte_for_byte(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root)
            for sub in ("modules", "src", "res"):
                (pack / sub).mkdir()
                (pack / sub / "original.bin").write_bytes(sub.encode())
            (pack / "plugin.json").write_text('{"modules": []}\n')
            before = {path.relative_to(pack): path.read_bytes()
                      for path in pack.rglob("*") if path.is_file()}

            def explode(_argv, _resources):
                (pack / "modules" / "orphan.json").write_text("orphan")
                (pack / "res" / "orphan.svg").write_text("orphan")
                (pack / "plugin.json").write_text('{"modules": ["ORPHAN"]}\n')
                raise RuntimeError("unexpected packaging failure")

            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate, "_main", side_effect=explode):
                with self.assertRaisesRegex(RuntimeError,
                                            "unexpected packaging failure"):
                    generate.main(["generate.py", "fixture"])

            after = {path.relative_to(pack): path.read_bytes()
                     for path in pack.rglob("*") if path.is_file()}
            self.assertEqual(before, after)


class BehaviourGateInfrastructureSafety(SdkIsolatedTestCase):
    def setUp(self) -> None:
        super().setUp()
        # These drive the gate with subprocess mocked. Off macOS the gate
        # fails closed without sandbox-exec, so take the logged opt-out here;
        # on macOS it changes nothing. test_gate_sandbox.py holds the fence.
        opt_out = mock.patch.dict(
            os.environ, {generate.UNSANDBOXED_GATE_OPT_OUT: "1"})
        opt_out.start()
        self.addCleanup(opt_out.stop)

    @unittest.skipUnless(sys.platform == "darwin", "Mach-O dependency proof")
    def test_real_plugin_records_accelerate_load_dependency(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            root_path = pathlib.Path(root)
            pack = root_path / "pack"
            sdk = root_path / "rack-sdk"
            (pack / "src").mkdir(parents=True)
            sdk.mkdir()
            # This is a real Mach-O link inspection, but it must not depend on
            # a developer's live Forge Modular Rack-SDK installation.  The
            # generated source below references no Rack symbols, so a tiny
            # dylib with Rack's real install name is the complete hermetic
            # link fixture needed to prove the separate Accelerate load
            # command.  Product loadability is covered by the dedicated
            # generated-plugin/Rack load probes.
            subprocess.run(
                ["clang++", "-dynamiclib", "-x", "c++", "-",
                 "-install_name", "libRack.dylib",
                 "-o", str(sdk / "libRack.dylib")],
                input="extern \"C\" void rack_test_fixture() {}\n",
                text=True, capture_output=True, check=True)
            (pack / "src" / "FFTUSER.cpp").write_text(
                "#include <pulp/signal/fft.hpp>\n"
                "extern \"C\" __attribute__((visibility(\"default\"))) "
                "void init() { pulp::signal::FftT<double> fft(8); }\n")
            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate, "SDK", str(sdk)):
                ok, dylib, _objects = generate.compile_all(root)

            self.assertTrue(ok, dylib)
            dependencies = __import__("subprocess").run(
                ["otool", "-L", dylib], capture_output=True, text=True,
                check=True).stdout
            self.assertIn("Accelerate.framework", dependencies)

    def test_plugin_links_public_signal_platform_dependencies(self) -> None:
        commands, link = self._linked_plugin_commands()
        framework = link.index("-framework")
        self.assertEqual("Accelerate", link[framework + 1])

    def test_plugin_links_librack_as_well_as_flat_namespace_lookup(self) -> None:
        """`-undefined dynamic_lookup` is additive; it does not replace -lRack.

        The SDK's plugin.mk applies `-L$(RACK_DIR) -lRack` unconditionally and
        THEN adds the flat-namespace flag on macOS. Taking only the flag ships
        a plugin Rack refuses with `symbol not found in flat namespace`, which
        is what happened -- for a month, with every other gate green, because
        they all dlopen the plugin inside a host that already links libRack.
        """
        commands, link = self._linked_plugin_commands()
        self.assertIn("-lRack", link)
        self.assertIn("-L/rack-sdk", link)
        self.assertIn("-undefined", link)
        self.assertEqual("dynamic_lookup", link[link.index("-undefined") + 1])

    def test_plugin_repoints_the_librack_load_command(self) -> None:
        """libRack's bare install name never consults LC_RPATH.

        So linking alone is not enough: the load command has to name the path
        Rack symlinks at startup, which is what plugin.mk's `dist:` target
        does and why all 251 working plugins show it.
        """
        commands, _link = self._linked_plugin_commands()
        change = next((c for c in commands if c[0] == "install_name_tool"), None)
        self.assertIsNotNone(change, f"no install_name_tool call in {commands}")
        self.assertIn("libRack.dylib", change)
        self.assertIn(generate.RACK_RUNTIME_LIB, change)

    def _linked_plugin_commands(self):
        """`(every command run, the clang++ link command)` for one pack build."""
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            (pack / "src").mkdir(parents=True)
            (pack / "src" / "DUBECHO.cpp").write_text("// generated\n")
            commands = []

            def run(command, **_kwargs):
                commands.append(command)
                if command[0] == "nm":
                    stdout = " T _init\n"
                elif command[0] == "otool":
                    # What a correctly linked plugin's load commands look like.
                    # Returning "" here made the whole suite pass while the
                    # shipped plugin could not load.
                    stdout = f"\t{generate.RACK_RUNTIME_LIB} (compat 0.0.0)\n"
                else:
                    stdout = ""
                return mock.Mock(returncode=0, stdout=stdout, stderr="")

            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate, "SDK", "/rack-sdk"), \
                    mock.patch.object(generate.sys, "platform", "darwin"), \
                    mock.patch.object(generate.subprocess, "run", side_effect=run):
                ok, output, _objects = generate.compile_all(root)

            self.assertTrue(ok, output)
            link = next(command for command in commands
                        if command[0] == "clang++" and "-shared" in command)
            return commands, link

    def test_gate_links_public_signal_platform_dependencies(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            (pack / "src").mkdir(parents=True)
            commands = []

            def run(command, **_kwargs):
                commands.append(command)
                return mock.Mock(returncode=0, stdout="gate passed\n", stderr="")

            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate, "SDK", "/rack-sdk"), \
                    mock.patch.object(generate.sys, "platform", "darwin"), \
                    mock.patch.object(generate.subprocess, "run", side_effect=run):
                result = generate.run_behaviour_gate(
                    root, "DUBECHO", {"inputs": [], "outputs": []},
                    ["DUBECHO.o"])

            self.assertTrue(result.ok, result.output)
            self.assertEqual("clang++", commands[0][0])
            self.assertIn("-framework", commands[0])
            framework = commands[0].index("-framework")
            self.assertEqual("Accelerate", commands[0][framework + 1])

    def test_gate_process_failure_always_has_a_diagnostic(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            (pack / "src").mkdir(parents=True)
            results = [
                mock.Mock(returncode=0, stdout="", stderr=""),
                mock.Mock(returncode=-11, stdout="", stderr=""),
            ]
            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate, "SDK", "/rack-sdk"), \
                    mock.patch.object(generate.subprocess, "run",
                                      side_effect=results):
                result = generate.run_behaviour_gate(
                    root, "DUBECHO", {"inputs": [], "outputs": []},
                    ["DUBECHO.o"])

            self.assertFalse(result.ok)
            self.assertIn("FAIL  behavioural gate process exited with status -11",
                          result.output)
            self.assertEqual("generated-runtime", result.failure_kind)

    def test_gate_preflight_executes_with_the_runtime_loader_path(self) -> None:
        results = [
            mock.Mock(returncode=0, stdout="", stderr=""),
            mock.Mock(returncode=0, stdout="gate passed\n", stderr=""),
        ]
        with mock.patch.object(generate, "SDK", "/rack-sdk"), \
                mock.patch.dict(generate.os.environ,
                                {"ANTHROPIC_API_KEY": "sk-secret"}), \
                mock.patch.object(generate.subprocess, "run", side_effect=results) as run:
            generate.preflight_behaviour_gate()

        runtime = run.call_args_list[1]
        argv, env = runtime.args[0], runtime.kwargs["env"]
        # The gate executable runs last, through gate_launch(): inside
        # sandbox-exec (the loader path then rides /usr/bin/env, because DYLD_*
        # is stripped when a protected binary starts) or directly without it.
        self.assertTrue(argv[-1].endswith("gate-preflight"))
        self.assertTrue("DYLD_LIBRARY_PATH=/rack-sdk" in argv or
                        env.get("DYLD_LIBRARY_PATH") == "/rack-sdk")
        self.assertNotIn("ANTHROPIC_API_KEY", env)
        self.assertEqual(30, runtime.kwargs["timeout"])

    def test_gate_preflight_runtime_failure_stops_before_a_model_call(self) -> None:
        results = [
            mock.Mock(returncode=0, stdout="", stderr=""),
            mock.Mock(returncode=-6, stdout="", stderr="dyld: Library not loaded"),
        ]
        with mock.patch.object(generate, "SDK", "/rack-sdk"), \
                mock.patch.object(generate.subprocess, "run", side_effect=results):
            with self.assertRaisesRegex(
                    generate.BehaviourGateUnavailable, "could not run"):
                generate.preflight_behaviour_gate()

    def test_gate_preflight_timeout_is_infrastructure_unavailable(self) -> None:
        results = [
            mock.Mock(returncode=0, stdout="", stderr=""),
            __import__("subprocess").TimeoutExpired("gate-preflight", 30),
        ]
        with mock.patch.object(generate, "SDK", "/rack-sdk"), \
                mock.patch.object(generate.subprocess, "run", side_effect=results):
            with self.assertRaisesRegex(
                    generate.BehaviourGateUnavailable, "hung"):
                generate.preflight_behaviour_gate()

    def test_unavailable_gate_stops_before_a_model_call(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            for subdir in ("modules", "src", "res"):
                (pack / subdir).mkdir(parents=True)

            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate.fetch_sdk, "compiler_missing",
                                      return_value=None), \
                    mock.patch.object(generate, "preflight"), \
                    mock.patch.object(generate, "ensure_writable_toolchain"), \
                    mock.patch.object(generate, "resolve_sdk", return_value="/sdk"), \
                    mock.patch.object(
                        generate, "preflight_behaviour_gate",
                        side_effect=generate.BehaviourGateUnavailable(
                            "linker could not resolve a platform dependency")), \
                    mock.patch.object(generate, "ask_model", side_effect=AssertionError(
                        "provider call is forbidden")):
                with self.assertRaisesRegex(
                        SystemExit, "no model call was made"):
                    generate.main([
                        "generate.py", "VCA with gain CV and audio input",
                        "--retries", "4"])

    def test_generated_link_failure_prints_the_linker_tail(self) -> None:
        response_text = (
            "```json manifest\n"
            '{"slug":"REPLAYVCA","name":"Replay VCA","hp":4,'
            '"params":[],"inputs":[],"outputs":[],"tags":[]}'
            "\n```\n```cpp dsp\n"
            "#include <pulp/signal/vca.hpp>\n"
            "pulp::signal::VcaT<float> amplifier;\n"
            "```\n")
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            for subdir in ("modules", "src", "res"):
                (pack / subdir).mkdir(parents=True)
            response = pathlib.Path(root) / "response.txt"
            response.write_text(response_text)
            messages = []
            result = generate.BehaviourGateResult(
                False,
                "the generated module could not be linked into the behavioural "
                "gate:\nUndefined symbols for architecture arm64:\n"
                "_missing_generated_symbol\nlinker command failed\n",
                "generated-link")

            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate.fetch_sdk, "compiler_missing",
                                      return_value=None), \
                    mock.patch.object(generate, "preflight"), \
                    mock.patch.object(generate, "ensure_writable_toolchain"), \
                    mock.patch.object(generate, "resolve_sdk", return_value="/sdk"), \
                    mock.patch.object(generate, "preflight_behaviour_gate"), \
                    mock.patch.object(generate, "_write_generated_module"), \
                    mock.patch.object(generate, "_wire_entry"), \
                    mock.patch.object(generate, "_assert_no_duplicate_models"), \
                    mock.patch.object(generate, "run_emitter",
                                      return_value=(True, "validated")), \
                    mock.patch.object(generate, "compile_all",
                                      return_value=(True, "/tmp/plugin.dylib", [])), \
                    mock.patch.object(generate, "run_behaviour_gate",
                                      return_value=result), \
                    mock.patch.object(generate, "log", side_effect=messages.append):
                with self.assertRaisesRegex(SystemExit, "gave up after 1 attempts"):
                    generate.main([
                        "generate.py", "VCA with gain CV and audio input",
                        "--response-file", str(response)])

            output = "\n".join(messages)
            self.assertIn("generated module did not link into the gate", output)
            self.assertIn("Undefined symbols for architecture arm64", output)
            self.assertIn("_missing_generated_symbol", output)


class ZeroModelReplay(SdkIsolatedTestCase):
    def test_normal_module_build_spends_one_provider_call_by_default(self) -> None:
        response_text = (
            "```json manifest\n"
            '{"slug":"WRONGVCA","name":"Wrong VCA","hp":4,'
            '"params":[],"inputs":[],"outputs":[],"tags":[]}'
            "\n```\n```cpp dsp\n"
            "#include <pulp/signal/vca.hpp>\n"
            "pulp::signal::VcaT<float> amplifier;\n"
            "```\n")
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            for subdir in ("modules", "src", "res"):
                (pack / subdir).mkdir(parents=True)
            provider = mock.Mock(return_value=response_text)
            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate.fetch_sdk, "compiler_missing",
                                      return_value=None), \
                    mock.patch.object(generate, "preflight"), \
                    mock.patch.object(generate, "ensure_writable_toolchain"), \
                    mock.patch.object(generate, "resolve_sdk", return_value="/sdk"), \
                    mock.patch.object(generate, "preflight_behaviour_gate"), \
                    mock.patch.object(generate, "ask_model", provider):
                with self.assertRaisesRegex(
                        SystemExit, "gave up after 1 attempts"):
                    generate.main([
                        "generate.py",
                        "an 8 HP slew limiter with separate rise and fall and "
                        "an end-of-rise gate"])

            self.assertEqual(1, provider.call_count)

    def test_failed_provider_partial_response_is_retained(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            (pack / "modules").mkdir(parents=True)
            (pack / "src").mkdir()
            attempts = pathlib.Path(root) / "attempts"
            with mock.patch.dict(
                    os.environ, {"FORGE_ATTEMPT_DIR": str(attempts)}), \
                    mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate.fetch_sdk, "compiler_missing",
                                      return_value=None), \
                    mock.patch.object(generate, "preflight"), \
                    mock.patch.object(generate, "ensure_writable_toolchain"), \
                    mock.patch.object(generate, "resolve_sdk", return_value="/sdk"), \
                    mock.patch.object(generate, "preflight_behaviour_gate"), \
                    mock.patch.object(
                        generate, "ask_model",
                        side_effect=generate.ModelCallFailed(
                            "provider failed", "partial paid response")):
                with self.assertRaisesRegex(SystemExit, "provider failed"):
                    generate.main(["generate.py", "clock generator"])

            self.assertEqual(
                "partial paid response",
                (attempts / "attempt01-model-response.txt").read_text())

    def test_unusable_evidence_root_fails_before_module_provider_call(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            (pack / "modules").mkdir(parents=True)
            (pack / "src").mkdir()
            blocked = pathlib.Path(root) / "not-a-directory"
            blocked.write_text("occupied")
            with mock.patch.dict(
                    os.environ, {"FORGE_ATTEMPT_DIR": str(blocked)}), \
                    mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate.fetch_sdk, "compiler_missing",
                                      return_value=None), \
                    mock.patch.object(generate, "preflight"), \
                    mock.patch.object(generate, "ensure_writable_toolchain"), \
                    mock.patch.object(generate, "resolve_sdk", return_value="/sdk"), \
                    mock.patch.object(generate, "preflight_behaviour_gate"), \
                    mock.patch.object(
                        generate, "ask_model",
                        side_effect=AssertionError("provider call is forbidden")):
                with self.assertRaisesRegex(
                        SystemExit, "cannot reserve generation evidence"):
                    generate.main(["generate.py", "clock generator"])

    def test_invalid_model_slug_fails_cleanly_and_restores_pack(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            (pack / "modules").mkdir(parents=True)
            (pack / "src").mkdir()
            response = pathlib.Path(root) / "response.txt"
            response.write_text(
                "```json manifest\n"
                '{"slug":"BAD/SLUG","name":"Bad","hp":4,'
                '"params":[],"inputs":[],"outputs":[],"tags":[]}'
                "\n```\n```cpp dsp\n// must not be written\n```\n")
            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate.fetch_sdk, "compiler_missing",
                                      return_value=None), \
                    mock.patch.object(generate, "preflight"), \
                    mock.patch.object(generate, "ensure_writable_toolchain"), \
                    mock.patch.object(generate, "resolve_sdk", return_value="/sdk"), \
                    mock.patch.object(generate, "preflight_behaviour_gate"):
                with self.assertRaisesRegex(
                        SystemExit, "gave up after 1 attempts; pack restored unchanged"):
                    generate.main([
                        "generate.py", "clock generator", "--response-file",
                        str(response), "--install-dir", str(pathlib.Path(root) / "install")])

            self.assertEqual([], list((pack / "modules").iterdir()))
            self.assertEqual([], list((pack / "src").iterdir()))
            self.assertFalse((pathlib.Path(root) / "install").exists())

    def test_saved_response_runs_normal_module_pipeline_without_provider(self) -> None:
        with tempfile.TemporaryDirectory() as root:
            pack = pathlib.Path(root) / "pack"
            (pack / "modules").mkdir(parents=True)
            (pack / "src").mkdir()
            response = pathlib.Path(root) / "response.txt"
            response.write_text(
                "```json manifest\n"
                '{"modules":[{"slug":"REPLAYVCA","name":"Replay VCA",'
                '"hp":4,"params":[],"inputs":[],"outputs":[],"tags":[]}]}'
                "\n```\n```cpp dsp\n"
                "#include <pulp/signal/vca.hpp>\n"
                "pulp::signal::VcaT<float> amplifier;\n"
                "```\n")
            with mock.patch.object(generate, "PACK", str(pack)), \
                    mock.patch.object(generate.fetch_sdk, "compiler_missing",
                                      return_value=None), \
                    mock.patch.object(generate, "preflight"), \
                    mock.patch.object(generate, "ensure_writable_toolchain"), \
                    mock.patch.object(generate, "resolve_sdk", return_value="/sdk"), \
                    mock.patch.object(generate, "preflight_behaviour_gate"), \
                    mock.patch.object(generate, "ask_model", side_effect=AssertionError(
                        "provider must not run during response replay")), \
                    mock.patch.object(generate, "run_emitter",
                                      return_value=(True, "validated")), \
                    mock.patch.object(generate, "compile_all",
                                      return_value=(True, "/tmp/plugin.dylib", [])), \
                    mock.patch.object(generate, "run_behaviour_gate",
                                      return_value=generate.BehaviourGateResult(
                                          True, "gate passed")), \
                    mock.patch.object(generate, "install",
                                      return_value="/tmp/replay.vcvplugin") as install:
                rc = generate.main([
                    "generate.py", "VCA with gain CV and audio input", "--retries", "9",
                    "--response-file", str(response),
                    "--install-dir", str(pathlib.Path(root) / "install")])

            self.assertEqual(0, rc)
            self.assertTrue((pack / "modules" / "replayvca.json").is_file())
            self.assertTrue((pack / "src" / "REPLAYVCA.cpp").is_file())
            self.assertTrue((pack / "patches" / "replayvca.vcv").is_file())
            install.assert_called_once_with(
                "/tmp/plugin.dylib", str(pathlib.Path(root) / "install"))


class PulpDspUseGate(SdkIsolatedTestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.pack = pathlib.Path(self.temp.name)
        (self.pack / "src").mkdir()
        self.pack_patch = mock.patch.object(generate, "PACK", str(self.pack))
        self.pack_patch.start()

    def tearDown(self) -> None:
        self.pack_patch.stop()
        self.temp.cleanup()

    def test_include_and_comment_do_not_count_as_using_pulp_dsp(self) -> None:
        source = self.pack / "src" / "INCLUDEONLY.cpp"
        source.write_text(
            "#include <pulp/signal/vca.hpp>\n"
            "// pulp::signal::VcaT<float> only_in_a_comment;\n")
        ok, message = generate.check_uses_pulp_dsp(
            "INCLUDEONLY", {}, "VCA with gain CV and audio input")
        self.assertFalse(ok)
        self.assertIn("does not use the primary Pulp DSP capability", message)

        source.write_text(
            "#include <pulp/signal/vca.hpp>\n"
            "pulp::signal::VcaT<float> amplifier;\n")
        ok, message = generate.check_uses_pulp_dsp(
            "INCLUDEONLY", {}, "VCA with gain CV and audio input")
        self.assertTrue(ok)
        self.assertIn("vca", message)



class GenerationLockSafety(unittest.TestCase):
    """Two generations against one pack must not both proceed. The lock is
    taken through file_lock, so it holds on Windows too (no fcntl there)."""

    def test_a_second_claim_on_the_same_lock_exits(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "pack.lock")
            with open(path, "w", encoding="utf-8") as first, \
                    open(path, "w", encoding="utf-8") as second:
                generate.claim_generation_lock(first)
                with self.assertRaisesRegex(SystemExit, "already running"):
                    generate.claim_generation_lock(second)

    def test_the_lock_frees_when_its_holder_closes(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "pack.lock")
            with open(path, "w", encoding="utf-8") as first:
                generate.claim_generation_lock(first)
            with open(path, "w", encoding="utf-8") as again:
                generate.claim_generation_lock(again)


if __name__ == "__main__":
    unittest.main()
