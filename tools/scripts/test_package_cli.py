#!/usr/bin/env python3
"""Unit tests for tools/scripts/package_cli.py."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from unittest import mock


SCRIPT = pathlib.Path(__file__).parent / "package_cli.py"
spec = importlib.util.spec_from_file_location("package_cli", SCRIPT)
assert spec and spec.loader
pc = importlib.util.module_from_spec(spec)
sys.modules["package_cli"] = pc
spec.loader.exec_module(pc)


@contextlib.contextmanager
def argv(args: list[str]):
    old = sys.argv[:]
    sys.argv = args[:]
    try:
        yield
    finally:
        sys.argv = old


class FindWgpuLibTests(unittest.TestCase):
    def test_find_wgpu_lib_selects_platform_suffix_from_build_dir(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            build = pathlib.Path(td) / "build"
            nested = build / "_deps" / "wgpu"
            nested.mkdir(parents=True)
            lib = nested / "libwgpu_native.so"
            lib.write_text("so", encoding="utf-8")
            (nested / "libwgpu_native.dylib").write_text("dylib", encoding="utf-8")

            self.assertEqual(pc.find_wgpu_lib(build, "linux-x64"), lib)

    def test_find_wgpu_lib_searches_isolated_fetchcontent_roots(self) -> None:
        for var in ("PULP_SHARED_FETCHCONTENT_SOURCE_DIR", "PULP_FETCHCONTENT_BASE_DIR"):
            with self.subTest(var=var), tempfile.TemporaryDirectory() as td:
                root = pathlib.Path(td)
                build = root / "build"
                build.mkdir()
                isolated = root / "isolated"
                lib = isolated / "wgpu-linux-x86_64-release-v24.0.3.1" / "lib" / "libwgpu_native.so"
                lib.parent.mkdir(parents=True)
                lib.write_text("so", encoding="utf-8")
                # A different build in a shared home cache must not win.
                home = root / "home"
                stale = home / ".cache" / "pulp" / "old" / "libwgpu_native.so"
                stale.parent.mkdir(parents=True)
                stale.write_text("stale", encoding="utf-8")
                env = {k: v for k, v in os.environ.items()
                       if k not in ("PULP_SHARED_FETCHCONTENT_SOURCE_DIR",
                                    "PULP_FETCHCONTENT_BASE_DIR",
                                    "XDG_CACHE_HOME", "LOCALAPPDATA")}
                env[var] = str(isolated)
                with mock.patch.dict(os.environ, env, clear=True), \
                        mock.patch.object(pathlib.Path, "home", return_value=home):
                    self.assertEqual(pc.find_wgpu_lib(build, "linux-x64"), lib)

    def test_find_wgpu_lib_ignores_shared_caches_when_isolated(self) -> None:
        # The isolated root is empty and only a shared home cache holds a
        # runtime: a release must refuse rather than bundle that copy.
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            build = root / "build"
            build.mkdir()
            isolated = root / "isolated"
            isolated.mkdir()
            home = root / "home"
            shared = []
            for cache in (home / ".cache" / "pulp", home / "Library" / "Caches" / "Pulp",
                          root / "xdg" / "pulp", root / "appdata" / "Pulp"):
                lib = cache / "fetchcontent-src" / "libwgpu_native.so"
                lib.parent.mkdir(parents=True)
                lib.write_text("shared", encoding="utf-8")
                shared.append(lib)
            env = {k: v for k, v in os.environ.items()
                   if k not in ("PULP_SHARED_FETCHCONTENT_SOURCE_DIR",
                                "PULP_FETCHCONTENT_BASE_DIR")}
            env.update({
                "PULP_SHARED_FETCHCONTENT_SOURCE_DIR": str(isolated),
                "XDG_CACHE_HOME": str(root / "xdg"),
                "LOCALAPPDATA": str(root / "appdata"),
            })
            with mock.patch.object(pathlib.Path, "home", return_value=home):
                # Control: without the isolation variable the shared copy is found.
                control = {k: v for k, v in env.items()
                           if k != "PULP_SHARED_FETCHCONTENT_SOURCE_DIR"}
                with mock.patch.dict(os.environ, control, clear=True):
                    self.assertIn(pc.find_wgpu_lib(build, "linux-x64"), shared)
                with mock.patch.dict(os.environ, env, clear=True):
                    self.assertIsNone(pc.find_wgpu_lib(build, "linux-x64"))

    def test_find_wgpu_lib_finds_windows_dll_name(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            build = pathlib.Path(td) / "build"
            nested = build / "bin"
            nested.mkdir(parents=True)
            dll = nested / "wgpu_native.dll"
            dll.write_text("dll", encoding="utf-8")

            self.assertEqual(pc.find_wgpu_lib(build, "windows-x64"), dll)

    def test_find_wgpu_lib_darwin_prefers_matching_arch(self) -> None:
        # A warm macOS cache holds both arch slices; the packager must bundle
        # the dylib whose Mach-O arch matches the target, not just candidates[0].
        with tempfile.TemporaryDirectory() as td:
            build = pathlib.Path(td) / "build"
            arm_dir = build / "_deps" / "wgpu-arm"
            x64_dir = build / "_deps" / "wgpu-x64"
            arm_dir.mkdir(parents=True)
            x64_dir.mkdir(parents=True)
            arm_lib = arm_dir / "libwgpu_native.dylib"
            x64_lib = x64_dir / "libwgpu_native.dylib"
            arm_lib.write_text("arm", encoding="utf-8")
            x64_lib.write_text("x64", encoding="utf-8")

            def fake_lipo(cmd, **kwargs):
                target = pathlib.Path(cmd[-1])
                arch = "arm64" if target == arm_lib else "x86_64"
                return mock.Mock(stdout=arch + "\n")

            with mock.patch.object(pc.subprocess, "run", side_effect=fake_lipo):
                self.assertEqual(pc.find_wgpu_lib(build, "darwin-x64"), x64_lib)
                self.assertEqual(pc.find_wgpu_lib(build, "darwin-arm64"), arm_lib)

    def test_find_wgpu_lib_darwin_falls_back_when_lipo_missing(self) -> None:
        # No lipo (non-macOS / broken env) → keep prior behavior (candidates[0]),
        # never drop the dylib; the release smoke gate's arch assert is backstop.
        with tempfile.TemporaryDirectory() as td:
            build = pathlib.Path(td) / "build"
            nested = build / "_deps" / "wgpu"
            nested.mkdir(parents=True)
            lib = nested / "libwgpu_native.dylib"
            lib.write_text("dylib", encoding="utf-8")

            with mock.patch.object(pc.subprocess, "run",
                                   side_effect=OSError("no lipo")):
                self.assertEqual(pc.find_wgpu_lib(build, "darwin-x64"), lib)


class RpathTests(unittest.TestCase):
    def test_fix_rpath_macos_deletes_absolute_rpaths_and_adds_loader_path(self) -> None:
        otool_output = """
Load command 1
          cmd LC_RPATH
      cmdsize 48
         path /Users/runner/Library/Caches/Pulp/wgpu (offset 12)
Load command 2
          cmd LC_RPATH
      cmdsize 32
         path @loader_path (offset 12)
        """
        binary = pathlib.Path("/tmp/pulp")

        with mock.patch.object(pc.subprocess, "check_output", return_value=otool_output):
            with mock.patch.object(pc.subprocess, "check_call") as check_call:
                with mock.patch.object(pc.shutil, "which", return_value="/usr/bin/codesign"):
                    with mock.patch.object(
                        pc.subprocess, "run", return_value=mock.Mock(returncode=0),
                    ) as run:
                        pc.fix_rpath_macos(binary)

        check_call.assert_called_once_with(
            [
                "install_name_tool",
                "-delete_rpath",
                "/Users/runner/Library/Caches/Pulp/wgpu",
                str(binary),
            ]
        )
        self.assertEqual(run.call_args_list, [
            mock.call(
                ["install_name_tool", "-add_rpath", "@loader_path", str(binary)],
                check=False,
            ),
            mock.call(["codesign", "--force", "--sign", "-", str(binary)]),
        ])

    def test_fix_rpath_macos_fails_when_codesign_fails(self) -> None:
        binary = pathlib.Path("/tmp/pulp")

        with mock.patch.object(pc.subprocess, "check_output", return_value=""):
            with mock.patch.object(pc.subprocess, "check_call"):
                with mock.patch.object(pc.shutil, "which", return_value="/usr/bin/codesign"):
                    with mock.patch.object(pc.subprocess, "run") as run:
                        run.side_effect = [
                            mock.Mock(returncode=0),
                            mock.Mock(returncode=1),
                        ]
                        with self.assertRaises(SystemExit) as cm:
                            pc.fix_rpath_macos(binary)

        self.assertIn("codesign of", str(cm.exception))

    def test_fix_rpath_linux_skips_when_patchelf_is_missing(self) -> None:
        out = io.StringIO()
        with mock.patch.object(pc.shutil, "which", return_value=None):
            with mock.patch.object(pc.subprocess, "check_call") as check_call:
                with contextlib.redirect_stdout(out):
                    pc.fix_rpath_linux(pathlib.Path("/tmp/pulp"))

        check_call.assert_not_called()
        self.assertIn("patchelf not on PATH", out.getvalue())

    def test_fix_rpath_linux_sets_origin_when_patchelf_exists(self) -> None:
        binary = pathlib.Path("/tmp/pulp")
        with mock.patch.object(pc.shutil, "which", return_value="/usr/bin/patchelf"):
            with mock.patch.object(pc.subprocess, "check_call") as check_call:
                pc.fix_rpath_linux(binary)

        check_call.assert_called_once_with(["patchelf", "--set-rpath", "$ORIGIN", str(binary)])


class ArchiveTests(unittest.TestCase):
    def test_write_tarball_and_zip_preserve_inner_names(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            a = root / "a.bin"
            b = root / "b.bin"
            a.write_text("a", encoding="utf-8")
            b.write_text("b", encoding="utf-8")

            tar_path = root / "out" / "pulp.tar.gz"
            pc.write_tarball(tar_path, [a, b], ["pulp", "libwgpu_native.so"])
            with tarfile.open(tar_path, "r:gz") as tar:
                self.assertEqual(sorted(tar.getnames()), ["libwgpu_native.so", "pulp"])

            zip_path = root / "out" / "pulp.zip"
            pc.write_zip(zip_path, [a, b], ["pulp.exe", "wgpu_native.dll"])
            with zipfile.ZipFile(zip_path) as z:
                self.assertEqual(sorted(z.namelist()), ["pulp.exe", "wgpu_native.dll"])


class MainTests(unittest.TestCase):
    def test_main_packages_the_cli_cache_mode_in_tarballs_and_zips(self) -> None:
        for platform, mode in (("darwin-arm64", "ON"), ("linux-x64", "OFF"),
                               ("windows-arm64", "ON")):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as td:
                root = pathlib.Path(td)
                binary = root / "pulp-built"
                binary.write_text("binary", encoding="utf-8")
                build = root / "build"
                build.mkdir()
                (build / "CMakeCache.txt").write_text(
                    f"PULP_UI_FROM_VELLUM_IN_TREE:BOOL={mode}\n", encoding="utf-8"
                )
                sdk_build = root / "build-sdk"
                sdk_build.mkdir()
                opposite_mode = "OFF" if mode == "ON" else "ON"
                (sdk_build / "CMakeCache.txt").write_text(
                    f"PULP_UI_FROM_VELLUM_IN_TREE:BOOL={opposite_mode}\n", encoding="utf-8"
                )
                runtime = root / {
                    "darwin-arm64": "libwgpu_native.dylib",
                    "linux-x64": "libwgpu_native.so",
                    "windows-arm64": "wgpu_native.dll",
                }[platform]
                runtime.write_text("wgpu", encoding="utf-8")
                out = root / ("pulp.zip" if platform.startswith("windows") else "pulp.tar.gz")
                with mock.patch.object(pc, "find_wgpu_lib", return_value=runtime), \
                     mock.patch.object(pc, "fix_rpath_macos"), \
                     mock.patch.object(pc, "fix_rpath_linux"), argv([
                         "package_cli.py", "--binary", str(binary),
                         "--build-dir", str(build), "--platform", platform, "--out", str(out),
                     ]):
                    self.assertEqual(pc.main(), 0)
                if platform.startswith("windows"):
                    with zipfile.ZipFile(out) as archive:
                        record = archive.read("pulp-cli-ui-mode.json")
                else:
                    with tarfile.open(out) as archive:
                        record = archive.extractfile("pulp-cli-ui-mode.json").read()
                payload = json.loads(record)
                self.assertEqual(payload["schema"], "pulp.cli-ui-mode.v1")
                self.assertIs(payload["ui_from_vellum"], mode == "ON")

    def test_main_refuses_ambiguous_or_invalid_cache_modes(self) -> None:
        key = "PULP_UI_FROM_VELLUM_IN_TREE"
        for cache in (f"{key}:BOOL=maybe\n", f"{key}:STRING=ON\n",
                      f"{key}:BOOL=ON\n{key}:BOOL=OFF\n"):
            with self.subTest(cache=cache), tempfile.TemporaryDirectory() as td:
                root = pathlib.Path(td)
                binary = root / "pulp.exe"
                binary.touch()
                (root / "CMakeCache.txt").write_text(cache, encoding="utf-8")
                out = root / "pulp.zip"
                err = io.StringIO()
                runtime = root / "wgpu_native.dll"
                runtime.touch()
                with mock.patch.object(pc, "find_wgpu_lib", return_value=runtime), \
                     contextlib.redirect_stderr(err), argv([
                    "package_cli.py", "--binary", str(binary),
                    "--build-dir", str(root), "--platform", "windows-x64", "--out", str(out),
                ]):
                    self.assertEqual(pc.main(), 2)
                self.assertIn(key, err.getvalue())
                self.assertFalse(out.exists())

    def test_main_returns_missing_binary_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            err = io.StringIO()
            with argv(
                [
                    "package_cli.py",
                    "--binary",
                    str(root / "missing-pulp"),
                    "--build-dir",
                    str(root / "build"),
                    "--platform",
                    "linux-x64",
                    "--out",
                    str(root / "pulp.tar.gz"),
                ]
            ):
                with contextlib.redirect_stderr(err):
                    rc = pc.main()

        self.assertEqual(rc, 2)
        self.assertIn("FAIL: binary not at", err.getvalue())

    def test_main_refuses_to_package_without_wgpu_library(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            binary = root / "pulp"
            binary.write_text("binary", encoding="utf-8")
            err = io.StringIO()

            with mock.patch.object(pc, "find_wgpu_lib", return_value=None):
                with argv(
                    [
                        "package_cli.py",
                        "--binary",
                        str(binary),
                        "--build-dir",
                        str(root / "build"),
                        "--platform",
                        "linux-x64",
                        "--out",
                        str(root / "pulp.tar.gz"),
                    ]
                ):
                    with contextlib.redirect_stderr(err):
                        rc = pc.main()

        self.assertEqual(rc, 1)
        self.assertIn("wgpu native library not found", err.getvalue())

    def test_main_packages_linux_tarball_with_bundled_wgpu(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            binary = root / "pulp-built"
            binary.write_text("binary", encoding="utf-8")
            wgpu = root / "libwgpu_native.so"
            wgpu.write_text("wgpu", encoding="utf-8")
            out = root / "pulp-linux-x64.tar.gz"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with mock.patch.object(pc, "fix_rpath_linux") as fix_rpath:
                    with argv(
                        [
                            "package_cli.py",
                            "--binary",
                            str(binary),
                            "--build-dir",
                            str(root / "build"),
                            "--platform",
                            "linux-x64",
                            "--out",
                            str(out),
                        ]
                    ):
                        rc = pc.main()

            self.assertEqual(rc, 0)
            fix_rpath.assert_called_once()
            with tarfile.open(out, "r:gz") as tar:
                self.assertEqual(sorted(tar.getnames()), ["libwgpu_native.so", "pulp"])

    def test_main_packages_dual_binary_tarball_with_cpp_binary(self) -> None:
        # Dual-binary archives bundle `pulp-cpp` alongside `pulp` so
        # upgrade --install can land both binaries from one archive.
        # rpath rewrite runs on both.
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built"
            cpp = root / "pulp-cpp-built"
            pulp.write_text("rust-binary", encoding="utf-8")
            cpp.write_text("cpp-binary", encoding="utf-8")
            wgpu = root / "libwgpu_native.dylib"
            wgpu.write_text("wgpu", encoding="utf-8")
            out = root / "pulp-darwin-arm64.tar.gz"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with mock.patch.object(pc, "fix_rpath_macos") as fix_rpath:
                    with mock.patch.object(pc, "resign_macos") as resign:
                        with argv(
                            [
                                "package_cli.py",
                                "--binary",
                                str(pulp),
                                "--cpp-binary",
                                str(cpp),
                                "--build-dir",
                                str(root / "build"),
                                "--platform",
                                "darwin-arm64",
                                "--out",
                                str(out),
                            ]
                        ):
                            rc = pc.main()

            self.assertEqual(rc, 0)
            resign.assert_called_once()
            self.assertEqual(resign.call_args.args[0].name, "libwgpu_native.dylib")
            # Both binaries must get rpath rewriting, otherwise the
            # delegate path (pulp-cpp) crashes on a clean machine.
            self.assertEqual(fix_rpath.call_count, 2)
            with tarfile.open(out, "r:gz") as tar:
                names = sorted(tar.getnames())
            self.assertEqual(
                names, ["libwgpu_native.dylib", "pulp", "pulp-cpp"]
            )

    def test_main_dual_binary_uses_exe_suffix_on_windows(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built.exe"
            cpp = root / "pulp-cpp-built.exe"
            pulp.write_text("rust", encoding="utf-8")
            cpp.write_text("cpp", encoding="utf-8")
            wgpu = root / "wgpu_native.dll"
            wgpu.write_text("wgpu", encoding="utf-8")
            out = root / "pulp-windows-x64.zip"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with argv(
                    [
                        "package_cli.py",
                        "--binary",
                        str(pulp),
                        "--cpp-binary",
                        str(cpp),
                        "--build-dir",
                        str(root / "build"),
                        "--platform",
                        "windows-x64",
                        "--out",
                        str(out),
                    ]
                ):
                    rc = pc.main()

            self.assertEqual(rc, 0)
            with zipfile.ZipFile(out) as z:
                names = sorted(z.namelist())
            self.assertEqual(
                names, ["pulp-cpp.exe", "pulp.exe", "wgpu_native.dll"]
            )

    def test_main_returns_missing_cpp_binary_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built"
            pulp.write_text("rust", encoding="utf-8")
            err = io.StringIO()
            with argv(
                [
                    "package_cli.py",
                    "--binary",
                    str(pulp),
                    "--cpp-binary",
                    str(root / "missing-pulp-cpp"),
                    "--build-dir",
                    str(root / "build"),
                    "--platform",
                    "linux-x64",
                    "--out",
                    str(root / "pulp.tar.gz"),
                ]
            ):
                with contextlib.redirect_stderr(err):
                    rc = pc.main()

        self.assertEqual(rc, 2)
        self.assertIn("FAIL: --cpp-binary not at", err.getvalue())

    def test_main_packages_triple_binary_tarball_with_mcp_binary(self) -> None:
        # #2067 contract: --mcp-binary bundles `pulp-mcp` alongside
        # `pulp` (and optionally `pulp-cpp`) so a fresh install drops
        # the Claude Code plugin's MCP server into ~/.pulp/bin/. rpath
        # rewrite runs on the MCP binary too so its bundled wgpu dylib
        # resolves via @loader_path on a clean user machine.
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built"
            cpp = root / "pulp-cpp-built"
            mcp = root / "pulp-mcp-built"
            pulp.write_text("rust-binary", encoding="utf-8")
            cpp.write_text("cpp-binary", encoding="utf-8")
            mcp.write_text("mcp-binary", encoding="utf-8")
            wgpu = root / "libwgpu_native.dylib"
            wgpu.write_text("wgpu", encoding="utf-8")
            out = root / "pulp-darwin-arm64.tar.gz"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with mock.patch.object(pc, "fix_rpath_macos") as fix_rpath:
                    with mock.patch.object(pc, "resign_macos") as resign:
                        with argv(
                            [
                                "package_cli.py",
                                "--binary",
                                str(pulp),
                                "--cpp-binary",
                                str(cpp),
                                "--mcp-binary",
                                str(mcp),
                                "--build-dir",
                                str(root / "build"),
                                "--platform",
                                "darwin-arm64",
                                "--out",
                                str(out),
                            ]
                        ):
                            rc = pc.main()

            self.assertEqual(rc, 0)
            resign.assert_called_once()
            self.assertEqual(resign.call_args.args[0].name, "libwgpu_native.dylib")
            # All three binaries must get rpath rewriting, otherwise the
            # MCP binary crashes on a clean machine when the plugin
            # launcher exec's it.
            self.assertEqual(fix_rpath.call_count, 3)
            with tarfile.open(out, "r:gz") as tar:
                names = sorted(tar.getnames())
            self.assertEqual(
                names,
                ["libwgpu_native.dylib", "pulp", "pulp-cpp", "pulp-mcp"],
            )

    def test_main_mcp_binary_uses_exe_suffix_on_windows(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built.exe"
            mcp = root / "pulp-mcp-built.exe"
            pulp.write_text("rust", encoding="utf-8")
            mcp.write_text("mcp", encoding="utf-8")
            wgpu = root / "wgpu_native.dll"
            wgpu.write_text("wgpu", encoding="utf-8")
            out = root / "pulp-windows-x64.zip"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with argv(
                    [
                        "package_cli.py",
                        "--binary",
                        str(pulp),
                        "--mcp-binary",
                        str(mcp),
                        "--build-dir",
                        str(root / "build"),
                        "--platform",
                        "windows-x64",
                        "--out",
                        str(out),
                    ]
                ):
                    rc = pc.main()

            self.assertEqual(rc, 0)
            with zipfile.ZipFile(out) as z:
                names = sorted(z.namelist())
            self.assertEqual(
                names, ["pulp-mcp.exe", "pulp.exe", "wgpu_native.dll"]
            )

    def test_main_packages_and_rewrites_darwin_control_broker(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built"
            broker = root / "pulp-control-broker-built"
            host = root / "pulp-control-standalone-host-built"
            manifest = root / "pulp-control-standalone-host.inspector-capabilities.json"
            wgpu = root / "libwgpu_native.dylib"
            for path in (pulp, broker, host, manifest, wgpu):
                path.write_text(path.name, encoding="utf-8")
            out = root / "pulp-darwin-arm64.tar.gz"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with mock.patch.object(pc, "fix_rpath_macos") as fix_rpath:
                    with mock.patch.object(pc, "resign_macos"):
                        with argv(
                            [
                                "package_cli.py",
                                "--binary", str(pulp),
                                "--control-broker-binary", str(broker),
                                "--control-standalone-host-binary", str(host),
                                "--control-standalone-manifest", str(manifest),
                                "--build-dir", str(root / "build"),
                                "--platform", "darwin-arm64",
                                "--out", str(out),
                            ]
                        ):
                            rc = pc.main()

            self.assertEqual(rc, 0)
            self.assertEqual(fix_rpath.call_count, 3)
            self.assertEqual(
                {call.args[0].name for call in fix_rpath.call_args_list},
                {"pulp", "pulp-control-broker", "pulp-control-standalone-host"},
            )
            with tarfile.open(out, "r:gz") as tar:
                self.assertIn("pulp-control-broker", tar.getnames())
                self.assertIn("pulp-control-standalone-host", tar.getnames())
                self.assertIn(
                    "pulp-control-standalone-host.inspector-capabilities.json",
                    tar.getnames(),
                )
                self.assertEqual(
                    tar.getmember("pulp-control-standalone-host").mode & 0o777,
                    0o700,
                )
                self.assertEqual(
                    tar.getmember(
                        "pulp-control-standalone-host.inspector-capabilities.json"
                    ).mode & 0o777,
                    0o600,
                )

    def test_main_preserves_broker_only_historical_darwin_payload(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built"
            broker = root / "pulp-control-broker-built"
            wgpu = root / "libwgpu_native.dylib"
            for path in (pulp, broker, wgpu):
                path.write_text(path.name, encoding="utf-8")
            out = root / "pulp-darwin-arm64.tar.gz"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with mock.patch.object(pc, "fix_rpath_macos"):
                    with mock.patch.object(pc, "resign_macos"):
                        with argv(
                            [
                                "package_cli.py",
                                "--binary", str(pulp),
                                "--control-broker-binary", str(broker),
                                "--build-dir", str(root / "build"),
                                "--platform", "darwin-arm64",
                                "--out", str(out),
                            ]
                        ):
                            rc = pc.main()

            self.assertEqual(rc, 0)
            with tarfile.open(out, "r:gz") as tar:
                names = set(tar.getnames())
            self.assertIn("pulp-control-broker", names)
            self.assertNotIn("pulp-control-standalone-host", names)
            self.assertNotIn(
                "pulp-control-standalone-host.inspector-capabilities.json", names
            )

    def test_main_rejects_control_broker_on_non_darwin_archive(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built"
            broker = root / "pulp-control-broker-built"
            host = root / "pulp-control-standalone-host-built"
            manifest = root / "pulp-control-standalone-host.inspector-capabilities.json"
            pulp.write_text("pulp", encoding="utf-8")
            broker.write_text("broker", encoding="utf-8")
            host.write_text("host", encoding="utf-8")
            manifest.write_text("{}", encoding="utf-8")
            err = io.StringIO()
            with argv(
                [
                    "package_cli.py",
                    "--binary", str(pulp),
                    "--control-broker-binary", str(broker),
                    "--control-standalone-host-binary", str(host),
                    "--control-standalone-manifest", str(manifest),
                    "--build-dir", str(root / "build"),
                    "--platform", "linux-x64",
                    "--out", str(root / "pulp-linux-x64.tar.gz"),
                ]
            ):
                with contextlib.redirect_stderr(err):
                    rc = pc.main()

            self.assertEqual(rc, 2)
            self.assertIn("supported only for Darwin", err.getvalue())

    def test_main_returns_missing_mcp_binary_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built"
            pulp.write_text("rust", encoding="utf-8")
            err = io.StringIO()
            with argv(
                [
                    "package_cli.py",
                    "--binary",
                    str(pulp),
                    "--mcp-binary",
                    str(root / "missing-pulp-mcp"),
                    "--build-dir",
                    str(root / "build"),
                    "--platform",
                    "linux-x64",
                    "--out",
                    str(root / "pulp.tar.gz"),
                ]
            ):
                with contextlib.redirect_stderr(err):
                    rc = pc.main()

        self.assertEqual(rc, 2)
        self.assertIn("FAIL: --mcp-binary not at", err.getvalue())

    def test_main_packages_import_design_helper_and_runtime(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built"
            importer = root / "pulp-import-design-built"
            illustrator_helper = root / "illustrator_to_svg.py"
            runtime = root / "browser_capture"
            pulp.write_text("rust", encoding="utf-8")
            importer.write_text("importer", encoding="utf-8")
            illustrator_helper.write_text("#!/usr/bin/env python3\n", encoding="utf-8")
            contract = root / "materialized_binding_contract.mjs"
            contract.write_text("export const fixtureContract = true;\n", encoding="utf-8")
            emitter = root / "materialized_source_emitter.mjs"
            emitter.write_text("export const fixtureEmitter = true;\n", encoding="utf-8")
            ids_map = root / "materialized_ids_map.mjs"
            ids_map.write_text("export const fixtureIds = true;\n", encoding="utf-8")
            node_runtime = root / "node"
            node_runtime.write_text("node", encoding="utf-8")
            node_license = root / "node.LICENSE"
            node_license.write_text("license", encoding="utf-8")
            runtime.mkdir()
            source_runtime = (
                pathlib.Path(__file__).parents[1]
                / "import-design" / "browser_capture"
            )
            runtime_names = tuple(
                name.strip()
                for name in (source_runtime / "runtime_manifest.txt").read_text(
                    encoding="utf-8"
                ).splitlines()
                if name.strip() and not name.lstrip().startswith("#")
            )
            for name in runtime_names:
                shutil.copy2(source_runtime / name, runtime / name)
            wgpu = root / "libwgpu_native.so"
            wgpu.write_text("wgpu", encoding="utf-8")
            out = root / "pulp-linux-x64.tar.gz"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with mock.patch.object(pc, "fix_rpath_linux"):
                    with argv(
                        [
                            "package_cli.py",
                            "--binary",
                            str(pulp),
                            "--import-design-binary",
                            str(importer),
                            "--import-design-runtime-dir",
                            str(runtime),
                            "--import-design-illustrator-helper",
                            str(illustrator_helper),
                            "--import-design-contract",
                            str(contract),
                            "--import-design-source-emitter",
                            str(emitter),
                            "--import-design-ids-map",
                            str(ids_map),
                            "--node-runtime",
                            str(node_runtime),
                            "--node-license",
                            str(node_license),
                            "--build-dir",
                            str(root / "build"),
                            "--platform",
                            "linux-x64",
                            "--out",
                            str(out),
                        ]
                    ):
                        rc = pc.main()

            self.assertEqual(rc, 0)
            extracted = root / "extracted"
            with tarfile.open(out, "r:gz") as tar:
                names = sorted(tar.getnames())
                tar.extractall(extracted, filter="data")
            expected = [f"browser_capture/{name}" for name in runtime_names]
            expected += [
                "browser_capture/node",
                "browser_capture/node.LICENSE",
                "libwgpu_native.so",
                "pulp",
                "pulp-import-design",
                "import-design/illustrator_to_svg.py",
                "jsx-runtime/materialized_binding_contract.mjs",
                "jsx-runtime/materialized_source_emitter.mjs",
                "jsx-runtime/materialized_ids_map.mjs",
            ]
            self.assertEqual(names, sorted(expected))
            node = shutil.which("node")
            if node:
                probe = subprocess.run(
                    [
                        node,
                        str(extracted / "browser_capture" / "capture.mjs"),
                        "probe",
                        "--browser",
                        str(root / "missing-browser"),
                        "--timeout-ms",
                        "1000",
                    ],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertNotEqual(probe.returncode, 0)
                self.assertNotIn("ERR_MODULE_NOT_FOUND", probe.stderr)

    def test_main_rejects_import_design_without_materialized_contract(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp"
            importer = root / "pulp-import-design"
            runtime = root / "browser_capture"
            for path in (pulp, importer):
                path.write_text("fixture", encoding="utf-8")
            runtime.mkdir()
            err = io.StringIO()
            with argv(
                [
                    "package_cli.py",
                    "--binary", str(pulp),
                    "--import-design-binary", str(importer),
                    "--import-design-runtime-dir", str(runtime),
                    "--build-dir", str(root / "build"),
                    "--platform", "linux-x64",
                    "--out", str(root / "pulp.tar.gz"),
                ]
            ), contextlib.redirect_stderr(err):
                rc = pc.main()

            self.assertEqual(rc, 2)
            self.assertIn("materialized binding contract", err.getvalue())

    def test_main_rejects_missing_materialized_contract(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp"
            importer = root / "pulp-import-design"
            runtime = root / "browser_capture"
            for path in (pulp, importer):
                path.write_text("fixture", encoding="utf-8")
            runtime.mkdir()
            missing = root / "missing-materialized-binding-contract.mjs"
            err = io.StringIO()
            with argv(
                [
                    "package_cli.py",
                    "--binary", str(pulp),
                    "--import-design-binary", str(importer),
                    "--import-design-runtime-dir", str(runtime),
                    "--import-design-contract", str(missing),
                    "--build-dir", str(root / "build"),
                    "--platform", "linux-x64",
                    "--out", str(root / "pulp.tar.gz"),
                ]
            ), contextlib.redirect_stderr(err):
                rc = pc.main()

            self.assertEqual(rc, 2)
            self.assertIn("--import-design-contract not at", err.getvalue())

    def test_main_rejects_missing_materialized_runtime_sibling(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp"
            importer = root / "pulp-import-design"
            runtime = root / "browser_capture"
            contract = root / "materialized_binding_contract.mjs"
            emitter = root / "materialized_source_emitter.mjs"
            for path in (pulp, importer, contract, emitter):
                path.write_text("fixture", encoding="utf-8")
            runtime.mkdir()
            err = io.StringIO()
            with argv(
                [
                    "package_cli.py",
                    "--binary", str(pulp),
                    "--import-design-binary", str(importer),
                    "--import-design-runtime-dir", str(runtime),
                    "--import-design-contract", str(contract),
                    "--import-design-source-emitter", str(emitter),
                    "--build-dir", str(root / "build"),
                    "--platform", "linux-x64",
                    "--out", str(root / "pulp.tar.gz"),
                ]
            ), contextlib.redirect_stderr(err):
                rc = pc.main()

            self.assertEqual(rc, 2)
            self.assertIn("all materialized JSX runtime siblings", err.getvalue())

    def test_main_rejects_bundled_node_without_importer(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp"
            node = root / "node"
            license_file = root / "node.LICENSE"
            for path in (pulp, node, license_file):
                path.write_text("fixture", encoding="utf-8")
            err = io.StringIO()
            with argv(
                [
                    "package_cli.py",
                    "--binary",
                    str(pulp),
                    "--node-runtime",
                    str(node),
                    "--node-license",
                    str(license_file),
                    "--build-dir",
                    str(root / "build"),
                    "--platform",
                    "linux-x64",
                    "--out",
                    str(root / "pulp.tar.gz"),
                ]
            ), contextlib.redirect_stderr(err):
                rc = pc.main()
            self.assertEqual(rc, 2)
            self.assertIn("requires --import-design-binary", err.getvalue())

    def test_main_packages_without_mcp_when_flag_omitted(self) -> None:
        # Pre-#2067 release lanes still call package_cli.py with only
        # --binary and --cpp-binary. Make sure that contract is byte-
        # identical to the previous behavior — no pulp-mcp entry, no
        # error.
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pulp = root / "pulp-built"
            pulp.write_text("rust", encoding="utf-8")
            wgpu = root / "libwgpu_native.so"
            wgpu.write_text("wgpu", encoding="utf-8")
            out = root / "pulp-linux-x64.tar.gz"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with mock.patch.object(pc, "fix_rpath_linux"):
                    with argv(
                        [
                            "package_cli.py",
                            "--binary",
                            str(pulp),
                            "--build-dir",
                            str(root / "build"),
                            "--platform",
                            "linux-x64",
                            "--out",
                            str(out),
                        ]
                    ):
                        rc = pc.main()

            self.assertEqual(rc, 0)
            with tarfile.open(out, "r:gz") as tar:
                names = sorted(tar.getnames())
            self.assertNotIn("pulp-mcp", names)

    def test_main_packages_windows_zip_without_rpath_rewrite(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            binary = root / "pulp.exe-built"
            binary.write_text("binary", encoding="utf-8")
            wgpu = root / "wgpu_native.dll"
            wgpu.write_text("wgpu", encoding="utf-8")
            out = root / "pulp-windows-x64.zip"

            with mock.patch.object(pc, "find_wgpu_lib", return_value=wgpu):
                with mock.patch.object(pc, "fix_rpath_linux") as linux_rpath:
                    with mock.patch.object(pc, "fix_rpath_macos") as mac_rpath:
                        with argv(
                            [
                                "package_cli.py",
                                "--binary",
                                str(binary),
                                "--build-dir",
                                str(root / "build"),
                                "--platform",
                                "windows-x64",
                                "--out",
                                str(out),
                            ]
                        ):
                            rc = pc.main()

            self.assertEqual(rc, 0)
            linux_rpath.assert_not_called()
            mac_rpath.assert_not_called()
            with zipfile.ZipFile(out) as z:
                self.assertEqual(sorted(z.namelist()), ["pulp.exe", "wgpu_native.dll"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
