#!/usr/bin/env python3
"""Static controls for the Windows Vellum test retirement audit."""
from collections import Counter
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from vellum_mode_ledger_audit import LEDGER, ROOT, audit, graph, registration_trace, render


class WindowsLedgerAuditTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.rows = audit(ROOT)
        cls.by_name = {name: status for name, status, _, _ in cls.rows}

    def test_has_no_unbuilt_binary_registration(self):
        self.assertTrue(render(self.rows).startswith("test\tclassification\t"))
        self.assertFalse([row for row in self.rows if row[1] == "needs-ledger"])
        self.assertEqual(Counter(name for name, *_ in self.rows).most_common(1)[0][1], 1)

    def test_cli_prints_the_inventory_and_check_gates_on_needs_ledger(self):
        tool = str(ROOT / "tools/scripts/vellum_mode_ledger_audit.py")
        run = lambda *extra: subprocess.run(
            [sys.executable, tool, "--platform", "windows", *extra],
            capture_output=True, text=True, encoding="utf-8", cwd=ROOT)
        listing = run()
        self.assertEqual(listing.returncode, 0, listing.stderr)
        self.assertEqual(listing.stdout, render(self.rows))
        self.assertEqual(run("--check").returncode, 0)
        self.assertNotEqual(run("--write").returncode, 0)

    def test_windows_inventory_has_both_control_and_affected_suites(self):
        self.assertEqual(self.by_name["pulp-test-native-gl-surface-win32"], "runs-fine")
        self.assertNotIn("pulp-test-native-gl-surface-x11", self.by_name)
        self.assertEqual(self.by_name["import-layout-parity"], "runs-fine")
        self.assertEqual(self.by_name["import-layout-parity-gate"], "already-retired")
        self.assertEqual(self.by_name["import-design-ir-observe-variable-font-label"],
                         "already-retired")
        self.assertEqual(self.by_name["pulp-test-plugin-view-host-factory"], "needs-porting")
        self.assertEqual(self.by_name["pulp-test-win-pointer-input"], "needs-porting")
        active, _ = graph(ROOT, vellum=True)
        self.assertIn("import-layout-parity", active)
        self.assertNotIn("import-layout-parity-gate", active)
        self.assertNotIn("pulp-test-plugin-view-host-factory", active)
        configured_targets = {
            args[0] for _, command, args in registration_trace(ROOT, vellum=True)
            if command == "add_executable" and args
        }
        self.assertNotIn("pulp-test-plugin-view-host-factory", configured_targets)

    def test_missing_entry_or_guard_leaves_an_unbuilt_binary_registered(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / LEDGER).mkdir(parents=True)
            for name in ("PulpVellumUiInTree.cmake", "PulpVellumUiInTreeTests.cmake"):
                shutil.copyfile(ROOT / LEDGER / name, root / LEDGER / name)
            (root / "test/cmake").mkdir(parents=True)
            (root / "test/CMakeLists.txt").write_text(
                'include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/fixture.cmake")\n',
                encoding="utf-8",
            )
            manifest = root / "test/cmake/fixture.cmake"
            registration = """
foreach(suffix IN ITEMS parity)
    if(WIN32 AND MSVC)
        add_test(NAME import-layout-${suffix}-gate
                 COMMAND python --tool $<TARGET_FILE:pulp-import-design>)
    elseif(UNIX)
        add_test(NAME unix-only COMMAND do-not-register)
    endif()
endforeach()
add_executable(forwarder)
add_dependencies(forwarder pulp-design-ir-observe)
function(register_late)
    add_test(NAME forwarded COMMAND forwarder)
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL register_late)
add_test(NAME plain COMMAND python)
"""
            manifest.write_text(registration, encoding="utf-8")
            rows = {name: status for name, status, _, _ in audit(root)}
            self.assertEqual(rows, {"forwarded": "needs-ledger",
                                    "import-layout-parity-gate": "needs-ledger",
                                    "plain": "runs-fine"})
            manifest.write_text(registration.replace(
                "if(WIN32 AND MSVC)",
                "pulp_test_retired_in_vellum_mode(import-layout-${suffix}-gate retired)\n"
                "    if(WIN32 AND MSVC AND NOT retired)",
            ), encoding="utf-8")
            rows = {name: status for name, status, _, _ in audit(root)}
            self.assertEqual(rows["import-layout-parity-gate"], "already-retired")
            ledger = root / LEDGER / "PulpVellumUiInTreeTests.cmake"
            ledger.write_text("".join(
                line for line in ledger.read_text(encoding="utf-8").splitlines(keepends=True)
                if not line.lstrip().startswith('"import-layout-parity-gate|')
            ), encoding="utf-8")
            rows = {name: status for name, status, _, _ in audit(root)}
            self.assertEqual(rows["import-layout-parity-gate"], "needs-ledger")

    def test_deferred_calls_to_foreign_commands_are_not_executed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / LEDGER).mkdir(parents=True)
            for name in ("PulpVellumUiInTree.cmake", "PulpVellumUiInTreeTests.cmake"):
                shutil.copyfile(ROOT / LEDGER / name, root / LEDGER / name)
            (root / "test/cmake").mkdir(parents=True)
            (root / "test/CMakeLists.txt").write_text(
                'include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/fixture.cmake")\n', encoding="utf-8")
            marker = root / "executed.marker"
            (root / "test/cmake/fixture.cmake").write_text(f"""
cmake_language(DEFER DIRECTORY "${{CMAKE_SOURCE_DIR}}" CALL execute_process
               COMMAND "{sys.executable}" -c "open(r'{marker}', 'w').close()")
cmake_language(DEFER DIRECTORY "${{CMAKE_SOURCE_DIR}}" CALL "file" WRITE "{marker}" x)
function(register_late)
    add_test(NAME late COMMAND python)
endfunction()
cmake_language(DEFER DIRECTORY "${{CMAKE_SOURCE_DIR}}" CALL register_late)
""", encoding="utf-8")
            rows = {name: status for name, status, _, _ in audit(root)}
            self.assertFalse(marker.exists(), "a deferred foreign command ran on the audit host")
            self.assertEqual(rows, {"late": "runs-fine"})

    def test_top_level_foreign_commands_in_the_ledger_are_not_executed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / LEDGER).mkdir(parents=True)
            for name in ("PulpVellumUiInTree.cmake", "PulpVellumUiInTreeTests.cmake"):
                shutil.copyfile(ROOT / LEDGER / name, root / LEDGER / name)
            (root / "test/cmake").mkdir(parents=True)
            (root / "test/CMakeLists.txt").write_text(
                'include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/fixture.cmake")\n', encoding="utf-8")
            (root / "test/cmake/fixture.cmake").write_text("""
pulp_test_retired_in_vellum_mode(import-layout-parity-gate retired)
if(NOT retired)
    add_test(NAME import-layout-parity-gate COMMAND python)
endif()
add_test(NAME plain COMMAND python)
""", encoding="utf-8")
            spawned = root / "spawned.marker"
            written = root / "written.marker"
            ledger = root / LEDGER / "PulpVellumUiInTreeTests.cmake"
            ledger.write_text(ledger.read_text(encoding="utf-8") + f"""
execute_process(COMMAND "{sys.executable}" -c "open(r'{spawned}', 'w').close()")
file(WRITE "{written}" x)
""", encoding="utf-8")
            rows = {name: status for name, status, _, _ in audit(root)}
            self.assertFalse(spawned.exists(), "execute_process in the ledger ran on the audit host")
            self.assertFalse(written.exists(), "file(WRITE) in the ledger ran on the audit host")
            # The ledger's data and retirement function still reach the replay.
            self.assertEqual(rows, {"import-layout-parity-gate": "already-retired",
                                    "plain": "runs-fine"})


if __name__ == "__main__":
    unittest.main()
