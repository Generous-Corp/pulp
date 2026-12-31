#!/usr/bin/env python3
"""Exercise the release recipe and ELF checks without a Linux or Windows toolchain."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import shutil
import tempfile
import unittest
from unittest.mock import patch

from archive_sdk import archive_tree
from check_linux_sdk_elf import MACHINES, check
from test_release_build_matrix import _run_block, RELEASE_CLI
import test_check_vellum_sdk_staging as staging_fixture

REPO = Path(__file__).resolve().parents[2]
RECIPE = REPO / "tools/scripts/release_vellum_sdk.sh"


def write_windows_tools(folder, strip_drive=False):
    """cygpath -m and python as Git Bash on Windows has them; python3 is the Store's stub."""
    answer = '"$2"' if strip_drive else '"C:$2"'
    for name, body in (("cygpath", f'[ "$1" = -m ] && printf "%s\\r\\n" {answer} | tr -d "\\r"'),
                       ("python", f'exec "{sys.executable}" "$@"'),
                       ("python3", 'echo "Python was not found" >&2; exit 9009')):
        path = folder / name
        path.write_text(f"#!/bin/bash\n{body}\n", encoding="utf-8")
        path.chmod(0o755)


class ConfigureRecipe(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        cmake = self.root / "cmake"
        cmake.write_text(
            '#!/bin/bash\nprintf "%s\\n" "$PULP_VELLUM_SDK_CACHE" "$@"\n', encoding="utf-8"
        )
        cmake.chmod(0o755)
        self.env = dict(os.environ, PATH=f"{self.root}:{os.environ['PATH']}",
                        RUNNER_TEMP=str(self.root), RELEASE_TAG="v1.0.0")
        self.env["PULP_RELEASE_VELLUM_LOCK"] = str(self.root / "trial.lock")

    def test_the_configure_of_both_linux_legs(self):
        work = self.root / "work with spaces"
        for platform in ("linux-x64", "linux-arm64"):
            with self.subTest(platform=platform):
                run = subprocess.check_output(
                    ["bash", str(RECIPE), "configure", platform, str(work), "build-sdk",
                     "-DPULP_ENABLE_INSPECTOR=ON"],
                    cwd=REPO, env=self.env, text=True, encoding="utf-8",
                ).splitlines()
                self.assertEqual(run[0], str(work.resolve() / "cache"))
                self.assertIn("-DPULP_UI_FROM_VELLUM_IN_TREE=ON", run)
                self.assertIn("-DPULP_VELLUM=pinned", run)
                self.assertIn(f"-DPULP_VELLUM_LOCK_FILE={self.env['PULP_RELEASE_VELLUM_LOCK']}", run)
                self.assertIn("-DPULP_ENABLE_INSPECTOR=ON", run)
                self.assertFalse(any(arg.startswith("-DCMAKE_PREFIX_PATH") for arg in run))

    def test_the_configure_of_both_windows_legs(self):
        write_windows_tools(self.root)
        for platform in ("windows-x64", "windows-arm64"):
            with self.subTest(platform=platform):
                run = subprocess.check_output(
                    ["bash", str(RECIPE), "configure", platform, str(self.root / "work"), "build-sdk"],
                    cwd=REPO, env=self.env, text=True, encoding="utf-8",
                ).splitlines()
                # CMake gets the path in the form Windows programs read.
                self.assertEqual(run[0], f"C:{(self.root / 'work').resolve()}/cache")
                self.assertIn("-DPULP_UI_FROM_VELLUM_IN_TREE=ON", run)
                self.assertIn("-DCMAKE_BUILD_TYPE=Release", run)

    def test_an_unknown_platform_is_refused(self):
        run = subprocess.run(["bash", str(RECIPE), "configure", "windows-x86", str(self.root), "b"],
                             cwd=REPO, env=self.env, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(run.returncode, 2)
        self.assertIn("Unsupported Vellum release platform", run.stderr)

    def test_linux_workflow_reaches_recipe_only_when_on(self):
        step = _run_block(RELEASE_CLI, "Prepare SDK build dir (Linux)")
        for platform in ("linux-x64", "linux-arm64"):
            source = step.replace("${{ matrix.platform }}", platform)
            source = source.split("\njobs=", 1)[0]
            for mode in ("OFF", "ON"):
                with self.subTest(platform=platform, mode=mode):
                    run = subprocess.check_output(
                        ["bash", "-eo", "pipefail", "-c", source],
                        cwd=REPO, env=dict(self.env, PULP_RELEASE_UI_FROM_VELLUM=mode), text=True, encoding="utf-8",
                    )
                    self.assertIn(f"-DPULP_UI_FROM_VELLUM_IN_TREE={mode}", run.splitlines())
                    self.assertEqual("-DPULP_VELLUM=pinned" in run, mode == "ON")


class StageRecipe(unittest.TestCase):
    def test_linux_uses_the_selected_pin_and_refuses_changed_archive_bytes(self):
        fixture = staging_fixture.CheckVellumSdkStagingTests()
        fixture.setUp()
        self.addCleanup(fixture.tearDown)
        prefix, lock, archive = fixture.make_archived_mode_prefix()
        platform = "linux-arm64"
        data = json.loads(lock.read_text(encoding="utf-8"))
        sdk = data["vellum"]["sdk"]
        sdk[platform] = sdk.pop("darwin-arm64")
        lock.write_text(json.dumps(data), encoding="utf-8")

        work = prefix / "work"
        (work / "cache").mkdir(parents=True)
        reference = work / "cache/v.tar.gz"
        shutil.copyfile(archive, reference)
        (prefix / "lib/libpulp-fixture.so").write_bytes(
            b"\x7fELF\x02\x01" + bytes(10) + b"\x03\x00" + MACHINES[platform].to_bytes(2, "little")
        )
        readelf = work / "readelf"
        readelf.write_text("#!/bin/bash\nexit 0\n", encoding="utf-8")
        readelf.chmod(0o755)
        env = dict(os.environ, PATH=f"{work}:{os.environ['PATH']}", PULP_RELEASE_VELLUM_LOCK=str(lock))
        command = ["bash", str(RECIPE), "stage", platform, str(work), str(prefix)]
        good = subprocess.run(command, cwd=REPO, env=env, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(good.returncode, 0, good.stdout + good.stderr)
        self.assertIn("Linux ELF audit passed", good.stdout)

        with reference.open("ab") as stream:
            stream.write(b"changed")
        bad = subprocess.run(command, cwd=REPO, env=env, capture_output=True, text=True, encoding="utf-8")
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("archive digest mismatch", bad.stderr + bad.stdout)


    def test_windows_stages_without_the_linux_audit_or_python3(self):
        fixture = staging_fixture.CheckVellumSdkStagingTests()
        fixture.setUp()
        self.addCleanup(fixture.tearDown)
        prefix, lock, archive = fixture.make_archived_mode_prefix()
        data = json.loads(lock.read_text(encoding="utf-8"))
        sdk = data["vellum"]["sdk"]
        sdk["windows-x64"] = sdk.pop("darwin-arm64")
        lock.write_text(json.dumps(data), encoding="utf-8")
        work = prefix.parent / f"{prefix.name}-work"
        self.addCleanup(shutil.rmtree, work)
        (work / "cache").mkdir(parents=True)
        reference = work / "cache/v.tar.gz"
        shutil.copyfile(archive, reference)
        write_windows_tools(work, strip_drive=True)
        env = dict(os.environ, PATH=f"{work}:{os.environ['PATH']}", PULP_RELEASE_VELLUM_LOCK=str(lock))
        command = ["bash", str(RECIPE), "stage", "windows-x64", str(work), str(prefix)]

        missing = subprocess.run(command, cwd=REPO, env=env, capture_output=True, text=True, encoding="utf-8")
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("lib/pulp-vellum.lib is missing", missing.stdout + missing.stderr)

        (prefix / "lib/libpulp-vellum.a").rename(prefix / "lib/pulp-vellum.lib")
        shutil.rmtree(prefix / "share/pulp/integrations", ignore_errors=True)
        good = subprocess.run(command, cwd=REPO, env=env, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(good.returncode, 0, good.stdout + good.stderr)
        self.assertNotIn("ELF", good.stdout)


class ElfArchive(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()

    def packed_sdk(self, platform):
        prefix = self.root / platform / "pulp-sdk"
        lib = prefix / "lib"
        lib.mkdir(parents=True)
        machine = MACHINES[platform].to_bytes(2, "little")
        elf = b"\x7fELF\x02\x01" + bytes(10) + b"\x03\x00" + machine
        self.consumer = prefix.parent / "vellum-consumer"
        for binary in (lib / "libprovider.so.1.2", lib / "libsupport.so", self.consumer):
            binary.write_bytes(elf)
        (lib / "libprovider.so.1").symlink_to("libprovider.so.1.2")
        out = prefix.parent / "sdk.tar.gz"
        archive_tree(prefix, out, 0)
        relocated = self.root / f"relocated-{platform}"
        with tarfile.open(out) as archive:
            archive.extractall(relocated)
        self.consumer.rename(relocated / self.consumer.name)
        self.consumer = relocated / self.consumer.name
        return relocated / "pulp-sdk"

    def report(self, path):
        return {
            "libprovider.so.1.2": """ 0x0000000000000001 (NEEDED) Shared library: [libsupport.so]
 0x000000000000000e (SONAME) Library soname: [libprovider.so.1]
 0x000000000000001d (RUNPATH) Library runpath: [$ORIGIN]
""",
            "libsupport.so": """ 0x0000000000000001 (NEEDED) Shared library: [libc.so.6]
Version needs section '.gnu.version_r' contains 1 entry:
  0x0010:   Name: GLIBC_2.34  Flags: none  Version: 2
""",
            "vellum-consumer": """ 0x0000000000000001 (NEEDED) Shared library: [libprovider.so.1]
 0x000000000000001d (RUNPATH) Library runpath: [$ORIGIN/pulp-sdk/lib]
""",
        }[path.name]

    def test_archives_preserve_soname_and_direct_dependencies(self):
        for platform in MACHINES:
            with self.subTest(platform=platform):
                prefix = self.packed_sdk(platform)
                with patch("check_linux_sdk_elf.metadata", side_effect=self.report):
                    check(prefix, platform, self.consumer)

    def test_missing_indirect_library_fails(self):
        prefix = self.packed_sdk("linux-x64")
        (prefix / "lib/libsupport.so").unlink()
        with patch("check_linux_sdk_elf.metadata", side_effect=self.report):
            with self.assertRaisesRegex(ValueError, "unresolved direct dependency libsupport.so"):
                check(prefix, "linux-x64", self.consumer)

    def test_removed_soname_link_fails(self):
        prefix = self.packed_sdk("linux-arm64")
        (prefix / "lib/libprovider.so.1").unlink()
        with patch("check_linux_sdk_elf.metadata", side_effect=self.report):
            with self.assertRaisesRegex(ValueError, "missing or incorrect SONAME entry libprovider.so.1"):
                check(prefix, "linux-arm64", self.consumer)

    def test_newer_glibc_and_absolute_runpath_fail(self):
        for platform, allowed, newer in (
            ("linux-x64", "GLIBC_2.35", "GLIBC_2.36"), ("linux-arm64", "GLIBC_2.39", "GLIBC_2.40"),
        ):
            prefix = self.packed_sdk(platform)
            for old, new, error in (
                ("GLIBC_2.34", allowed, None),
                ("GLIBC_2.34", newer, f"{newer} exceeds"),
                ("$ORIGIN/pulp-sdk/lib", "/tmp/pulp-sdk/lib", "non-relocatable RUNPATH"),
            ):
                with self.subTest(platform=platform, new=new), patch(
                    "check_linux_sdk_elf.metadata", side_effect=lambda p: self.report(p).replace(old, new)
                ):
                    if error is None:
                        check(prefix, platform, self.consumer)
                        continue
                    with self.assertRaisesRegex(ValueError, error):
                        check(prefix, platform, self.consumer)


if __name__ == "__main__":
    unittest.main()
