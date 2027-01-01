#!/usr/bin/env python3
"""The pinned Vellum version lives only in pulp.lock."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

# The test list selects this test on a change to the root file (script_test_inputs.py).
DECLARED_SCRIPT_INPUTS = ("CMakeLists.txt",)

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import vellum_version_gate as gate  # noqa: E402


class VellumVersionGateTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="pulp-vellum-gate-")
        self.root = Path(self.tmp.name)
        self.write("pulp.lock", json.dumps({"vellum": {"tag": "v4.5.6"}}))
        # The strict audit's agreement files may name the version.
        self.write("tools/deps/manifest.json", '{"name": "vellum-sdk", "version": "4.5.6"}\n')
        self.write("DEPENDENCIES.md", "| vellum-sdk | 4.5.6 |\n")
        self.write("CHANGELOG.md", "- pin vellum v4.5.6\n")
        self.write("setup.sh", 'VELLUM_TAG="$(vellum_lock_value tag)"\n')
        self.write("tools/templates/effect/CMakeLists.txt.template", "find_package(Vellum CONFIG)\n")
        self.write("docs/guides/ui.md", "Vellum is fetched from the release pulp.lock pins.\n")
        # A different dependency at the same version number is not Vellum.
        self.write("tools/cmake/PulpOther.cmake", 'set(OTHER_VERSION "4.5.6")\n')

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def write(self, path: str, text: str) -> None:
        target = self.root / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")
        subprocess.run(["git", "-C", str(self.root), "init", "-q"], check=True)
        subprocess.run(["git", "-C", str(self.root), "add", path], check=True)

    def run_gate(self) -> subprocess.CompletedProcess[str]:
        return subprocess.run([sys.executable, str(HERE / "vellum_version_gate.py"), "--root", str(self.root)],
                              capture_output=True, text=True, encoding="utf-8")

    def test_clean_tree_passes(self) -> None:
        result = self.run_gate()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_tag_in_a_template_fails(self) -> None:
        self.write("tools/templates/effect/CMakeLists.txt.template",
                   "find_package(Vellum 4.5.6 CONFIG)  # vellum pin\n")
        result = self.run_gate()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("tools/templates/effect/CMakeLists.txt.template:1", result.stdout)

    def test_tag_in_setup_cmake_and_docs_fails(self) -> None:
        self.write("setup.sh", "VELLUM_TAG=v4.5.6\n")
        self.write("tools/cmake/PulpVellumThing.cmake", 'set(VELLUM_URL ".../download/v4.5.6/x")\n')
        self.write("docs/guides/ui.md", "Pulp uses Vellum 4.5.6.\n")
        self.write("README.md", "Vellum v4.5.6 provides the UI.\n")
        result = self.run_gate()
        self.assertEqual(result.returncode, 1, result.stdout)
        for path in ("setup.sh:1", "tools/cmake/PulpVellumThing.cmake:1", "docs/guides/ui.md:1", "README.md:1"):
            self.assertIn(path, result.stdout)

    def test_other_versions_are_not_flagged(self) -> None:
        self.write("tools/cmake/PulpVellumThing.cmake", "# Vellum v4.5.60 and v14.5.6 are not the pin.\n")
        self.assertEqual(self.run_gate().returncode, 0)

    def test_prose_may_not_name_any_vellum_release(self) -> None:
        for path in ("README.md", "docs/guides/ui.md", ".agents/skills/x/SKILL.md"):
            for version in ("v4.5.7", "4.6.0", "v4.5.5"):
                with self.subTest(path=path, version=version):
                    self.write(path, f"Vellum {version} cannot take text input.\n")
                    result = self.run_gate()
                    self.assertEqual(result.returncode, 1, result.stdout)
                    self.assertIn(f"{path}:1: names a Vellum version", result.stdout)
            self.write(path, "Vellum vX.Y.Z needs CMake 3.24.0.\n")
            self.assertEqual(self.run_gate().returncode, 0)

    def test_history_and_code_may_name_another_release(self) -> None:
        self.write("docs/reports/bench.md", "Measured with Vellum v4.5.7.\n")
        self.write("CHANGELOG.md", "- pin vellum v4.5.7\n")
        self.write("tools/cmake/PulpVellumThing.cmake", "# Vellum 4.5.5 shipped this first.\n")
        self.assertEqual(self.run_gate().returncode, 0, self.run_gate().stdout)

    def test_same_version_of_another_dependency_is_not_flagged(self) -> None:
        for pin, line in (("v3.2.1", "    GIT_TAG v3.2.1  # yoga\n"),
                          ("v3.0.0", "set(SHEENBIDI_VERSION v3.0.0)\n")):
            with self.subTest(pin=pin):
                self.write("pulp.lock", json.dumps({"vellum": {"tag": pin}}))
                self.write("tools/cmake/PulpOther.cmake", line)
                result = self.run_gate()
                self.assertEqual(result.returncode, 0, result.stdout)
                # Control: the same version on a Vellum line is a finding.
                self.write("tools/cmake/PulpOther.cmake",
                           f"set(URL https://github.com/Generous-Corp/vellum/releases/download/{pin}/x)\n")
                self.assertEqual(self.run_gate().returncode, 1)
                self.write("tools/cmake/PulpOther.cmake", 'set(OTHER_VERSION "1.0")\n')

    def test_unreadable_lock_is_an_error(self) -> None:
        self.write("pulp.lock", "{}")
        self.assertEqual(self.run_gate().returncode, 2)

    def test_quoted_git_paths_reach_the_scan_literally(self) -> None:
        path = "docs/na\u00efve \"vellum\" notes.md"
        self.write(path, "Pulp uses Vellum v4.5.6.\n")
        # Control: line-mode git output spells this path quoted and escaped,
        # which no scope pattern would match.
        listed = subprocess.run(["git", "-C", str(self.root), "-c", "core.quotePath=true",
                                 "diff", "--cached", "--name-only"], capture_output=True, text=True,
                                encoding="utf-8", check=True).stdout.splitlines()
        self.assertNotIn(path, listed)
        self.assertIn(path, gate.tracked(self.root))
        result = self.run_gate()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(f"{path}:1: names Vellum v4.5.6", result.stdout)

    def test_carriage_return_in_git_path_reaches_tracked(self) -> None:
        path = "docs/vellum\rnotes.md"
        self.write(path, "Pulp uses Vellum v4.5.6.\n")
        self.assertIn(path, gate.tracked(self.root))

    def test_undecodable_in_scope_file_fails_with_its_path(self) -> None:
        self.write("docs/guides/binary.md", "placeholder\n")
        (self.root / "docs/guides/binary.md").write_bytes(b"Vellum \xff\xfe v4.5.6\n")
        result = self.run_gate()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("docs/guides/binary.md: cannot read as UTF-8 text", result.stdout)

    def test_unreadable_in_scope_file_fails_with_its_path(self) -> None:
        self.write("tools/cmake/PulpGone.cmake", "set(X 1)\n")
        (self.root / "tools/cmake/PulpGone.cmake").unlink()
        result = self.run_gate()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("tools/cmake/PulpGone.cmake: cannot read as UTF-8 text", result.stdout)

    def test_unreadable_out_of_scope_file_is_ignored(self) -> None:
        self.write("test/fixtures/gone.cmake", "set(X 1)\n")
        (self.root / "test/fixtures/gone.cmake").unlink()
        self.assertEqual(self.run_gate().returncode, 0)

    def test_repository_passes_and_scans_its_surfaces(self) -> None:
        root = HERE.parents[1]
        scanned = [path for path in gate.tracked(root) if gate.in_scope(path)]
        # Control: the scope really covers setup.sh, CMake, templates and docs.
        self.assertIn("setup.sh", scanned)
        self.assertTrue(any(path.startswith("tools/templates/") for path in scanned))
        self.assertTrue(any(path.endswith(".cmake") for path in scanned))
        self.assertTrue(any(path.startswith("docs/") for path in scanned))
        self.assertEqual(gate.scan(root), [])


if __name__ == "__main__":
    unittest.main()
