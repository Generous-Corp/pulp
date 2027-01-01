#!/usr/bin/env python3
"""The installed CLI layout must satisfy every binary's @rpath dependencies.

Real Mach-O fixtures stand in for the release: a ``libwgpu_native.dylib`` with
an ``@rpath`` install name and a ``pulp-cpp`` that links it through
``LC_RPATH @loader_path``, which is how the release binaries ship. The
installer case runs the real ``tools/install/install.sh`` against a fixture
archive whose broker activation fails, the path that stranded ``pulp-cpp``
without its runtime.
"""

from __future__ import annotations

import os
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(HERE))

import check_installed_rpaths as checker  # noqa: E402

ON_MACOS = platform.system() == "Darwin" and shutil.which("clang") and shutil.which("otool")

# The broker reconcile fails the way m3's did: the service never reports
# healthy before the deadline.
MOCK_PULP = """#!/bin/sh
case "${1:-}" in
    __control-broker-reconcile)
        echo "pulp-rs: control broker did not become reachable-unverified before the health deadline" >&2
        exit 1 ;;
    --version) echo 0.0.0-test ;;
esac
"""

MOCK_UNAME = """#!/bin/sh
case "${1:-}" in
    -s) echo Darwin ;;
    -m) echo arm64 ;;
    *) echo Darwin ;;
esac
"""

# Serves the archive, and the SHA256SUMS file install.sh checks it against.
MOCK_CURL = """#!/bin/sh
output= url=
while [ "$#" -gt 0 ]; do
    case "$1" in
        -o) shift; output="$1" ;;
        -w) shift ;;
        -*) ;;
        *) url="$1" ;;
    esac
    shift
done
[ -n "$output" ] || exit 2
case "$url" in
    */SHA256SUMS)
        sum=$(shasum -a 256 < "$MOCK_ARCHIVE")
        echo "${sum%% *}  pulp-darwin-arm64.tar.gz" > "$output"
        printf 200 ;;
    *) cp "$MOCK_ARCHIVE" "$output" ;;
esac
"""


def _write_exec(path: Path, body: str) -> None:
    path.write_text(body)
    path.chmod(0o755)


def build_stale_runtime(out: Path) -> None:
    """An older runtime at the same install name, without today's symbol."""
    src = out / "stale.c"
    src.write_text("int wgpu_fixture_previous(void) { return 1; }\n")
    subprocess.run(
        [
            "clang", "-dynamiclib", str(src),
            "-install_name", "@rpath/libwgpu_native.dylib",
            "-o", str(out / "libwgpu_native.dylib"),
        ],
        check=True,
    )
    src.unlink()


def build_fixtures(out: Path) -> None:
    """Compile the runtime dylib and a binary that links it via @rpath."""
    src = out / "src"
    src.mkdir()
    (src / "runtime.c").write_text("int wgpu_fixture(void) { return 7; }\n")
    (src / "main.c").write_text(
        "#include <stdio.h>\n"
        "#include <string.h>\n"
        "int wgpu_fixture(void);\n"
        "int main(int argc, char **argv) {\n"
        "    if (argc > 1 && strcmp(argv[1], \"version\") == 0) {\n"
        "        puts(\"Pulp SDK version: 0.0.0-test\");\n"
        "        return 0;\n"
        "    }\n"
        "    return wgpu_fixture() == 7 ? 0 : 1;\n"
        "}\n"
    )
    subprocess.run(
        [
            "clang", "-dynamiclib", str(src / "runtime.c"),
            "-install_name", "@rpath/libwgpu_native.dylib",
            "-o", str(out / "libwgpu_native.dylib"),
        ],
        check=True,
    )
    subprocess.run(
        [
            "clang", str(src / "main.c"), "-L", str(out), "-lwgpu_native",
            "-Wl,-rpath,@loader_path", "-o", str(out / "pulp-cpp"),
        ],
        check=True,
    )
    shutil.rmtree(src)


@unittest.skipUnless(ON_MACOS, "needs macOS with clang and otool")
class CheckerTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp)
        build_fixtures(self.tmp)

    def test_flat_layout_resolves(self) -> None:
        checked, unresolved = checker.check_tree(self.tmp)
        self.assertEqual(checked, 2)
        self.assertEqual(unresolved, [])
        # The fixture really runs, so "resolves" means what dyld means.
        subprocess.run([str(self.tmp / "pulp-cpp")], check=True)

    def test_missing_runtime_is_reported(self) -> None:
        (self.tmp / "libwgpu_native.dylib").unlink()
        checked, unresolved = checker.check_tree(self.tmp)
        self.assertEqual(checked, 1)
        self.assertEqual(
            [(u.binary, u.dependency) for u in unresolved],
            [("pulp-cpp", "@rpath/libwgpu_native.dylib")],
        )
        self.assertEqual(checker.main([str(self.tmp)]), 1)

    def test_a_runtime_elsewhere_does_not_count(self) -> None:
        lib = self.tmp / "lib"
        lib.mkdir()
        (self.tmp / "libwgpu_native.dylib").rename(lib / "libwgpu_native.dylib")
        bin_dir = self.tmp / "bin"
        bin_dir.mkdir()
        (self.tmp / "pulp-cpp").rename(bin_dir / "pulp-cpp")
        _, unresolved = checker.check_tree(self.tmp)
        self.assertEqual([u.binary for u in unresolved], ["bin/pulp-cpp"])

    def test_an_empty_tree_is_not_a_pass(self) -> None:
        empty = self.tmp / "empty"
        empty.mkdir()
        self.assertEqual(checker.main([str(empty)]), 1)


@unittest.skipUnless(ON_MACOS, "needs macOS with clang and otool")
class InstallerLayoutTest(unittest.TestCase):
    """install.sh must leave every installed binary loadable, broker or not."""

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp)
        payload = self.tmp / "payload"
        payload.mkdir()
        build_fixtures(payload)
        _write_exec(payload / "pulp", MOCK_PULP)
        (payload / "pulp-control-broker").write_text("broker-fixture\n")
        (payload / "pulp-control-standalone-host").write_text("host-fixture\n")
        (payload / "pulp-control-standalone-host.inspector-capabilities.json").write_text(
            '{"schema_version":1}\n'
        )
        self.archive = self.tmp / "pulp.tar.gz"
        with tarfile.open(self.archive, "w:gz") as tar:
            for member in sorted(payload.iterdir()):
                tar.add(member, arcname=member.name)
        self.mock_bin = self.tmp / "mock-bin"
        self.mock_bin.mkdir()
        _write_exec(self.mock_bin / "uname", MOCK_UNAME)
        _write_exec(self.mock_bin / "curl", MOCK_CURL)

    def run_installer(self, install_dir: Path, **extra: str) -> subprocess.CompletedProcess[str]:
        home = self.tmp / "home"
        home.mkdir(exist_ok=True)
        env = dict(os.environ)
        env.update(
            HOME=str(home),
            PATH=f"{self.mock_bin}:{env.get('PATH', '/usr/bin:/bin')}",
            MOCK_ARCHIVE=str(self.archive),
            PULP_VERSION="0.0.0-test",
            PULP_INSTALL_DIR=str(install_dir),
            PULP_NO_MODIFY_PATH="1",
            PULP_SKIP_SDK_INSTALL="1",
        )
        env.pop("PULP_ACCEPT_CONTROL_BROKER_CUSTOM_INSTALL_ROOT", None)
        env.pop("PULP_INSTALL_ARCHIVE", None)
        env.update(extra)
        return subprocess.run(
            ["bash", str(REPO / "tools" / "install" / "install.sh")],
            env=env, capture_output=True, text=True, timeout=120,
        )

    def assert_loadable(self, install_dir: Path) -> None:
        checked, unresolved = checker.check_tree(install_dir)
        self.assertGreaterEqual(checked, 2, "the installed fixtures were not found")
        self.assertEqual(unresolved, [], [u.__dict__ for u in unresolved])
        # Running it proves the runtime is this release's: the stale one lacks
        # the symbol pulp-cpp binds, so dyld would refuse to launch it.
        subprocess.run([str(install_dir / "pulp-cpp")], check=True)

    def test_failed_broker_health_still_leaves_every_binary_loadable(self) -> None:
        install_dir = self.tmp / "home" / ".pulp" / "bin"
        result = self.run_installer(install_dir)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Warning: Pulp CLI installed, but control broker activation failed", result.stdout)
        self.assert_loadable(install_dir)

    def test_a_local_archive_installs_without_the_network(self) -> None:
        # The release smoke installs the artifact it is about to publish.
        install_dir = self.tmp / "home" / ".pulp" / "bin"
        (self.mock_bin / "curl").write_text("#!/bin/sh\necho curl-called >&2\nexit 7\n")
        result = self.run_installer(install_dir, PULP_INSTALL_ARCHIVE=str(self.archive))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Using local archive", result.stdout)
        self.assertNotIn("curl-called", result.stdout + result.stderr)
        self.assert_loadable(install_dir)

    def test_a_missing_local_archive_is_an_error(self) -> None:
        result = self.run_installer(
            self.tmp / "bin", PULP_INSTALL_ARCHIVE=str(self.tmp / "absent.tar.gz")
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("PULP_INSTALL_ARCHIVE is not a file", result.stdout)

    def test_a_stale_runtime_is_replaced_even_when_the_broker_fails(self) -> None:
        install_dir = self.tmp / "home" / ".pulp" / "bin"
        install_dir.mkdir(parents=True)
        build_stale_runtime(install_dir)
        stale = (install_dir / "libwgpu_native.dylib").read_bytes()
        result = self.run_installer(install_dir)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotEqual((install_dir / "libwgpu_native.dylib").read_bytes(), stale)
        self.assert_loadable(install_dir)


if __name__ == "__main__":
    unittest.main()
