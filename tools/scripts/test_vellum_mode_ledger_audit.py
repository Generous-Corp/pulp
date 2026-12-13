#!/usr/bin/env python3
"""Static controls for the Windows Vellum test retirement audit."""
from collections import Counter
from pathlib import Path
import shutil
import tempfile
import unittest

from vellum_mode_ledger_audit import (DATA, LEDGER, ROOT, audit, graph, registration_trace,
                                      render, snapshot_is_current)

# Unbuilt-binary registrations the checked-in ledger does not yet cover. This is a
# ceiling: a registration outside it fails, and the change that records an entry
# for each of these empties the set.
PENDING_LEDGER = {"import-layout-parity-gate", "pulp-test-plugin-view-host-factory"}


class WindowsLedgerAuditTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.rows = audit(ROOT)
        cls.by_name = {name: status for name, status, _, _ in cls.rows}

    def test_no_new_unbuilt_binary_registration_outside_the_ledger(self):
        needs = {name for name, status, _, _ in self.rows if status == "needs-ledger"}
        self.assertEqual(needs - PENDING_LEDGER, set())
        self.assertEqual(Counter(name for name, *_ in self.rows).most_common(1)[0][1], 1)

    def test_checked_in_snapshot_matches_the_audit_when_present(self):
        # The snapshot lands after the rule; once it exists it must be current.
        if (ROOT / DATA).exists():
            self.assertTrue(snapshot_is_current(ROOT, self.rows))

    def test_stale_or_missing_snapshot_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertFalse(snapshot_is_current(root, self.rows))
            (root / DATA).parent.mkdir(parents=True)
            (root / DATA).write_text(render(self.rows), encoding="utf-8")
            self.assertTrue(snapshot_is_current(root, self.rows))
            (root / DATA).write_text(render(self.rows) + "stale\t\t\t\n", encoding="utf-8")
            self.assertFalse(snapshot_is_current(root, self.rows))

    def test_windows_inventory_has_both_control_and_affected_suites(self):
        self.assertEqual(self.by_name["pulp-test-native-gl-surface-win32"], "runs-fine")
        self.assertNotIn("pulp-test-native-gl-surface-x11", self.by_name)
        self.assertEqual(self.by_name["import-layout-parity"], "runs-fine")
        self.assertEqual(self.by_name["import-design-ir-observe-variable-font-label"],
                         "already-retired")
        self.assertEqual(self.by_name["pulp-test-win-pointer-input"], "needs-porting")
        active, _ = graph(ROOT, vellum=True)
        self.assertIn("import-layout-parity", active)
        self.assertNotIn("import-design-ir-observe-variable-font-label", active)
        configured_targets = {
            args[0] for _, command, args in registration_trace(ROOT, vellum=True)
            if command == "add_executable" and args
        }
        self.assertNotIn("pulp-test-win-pointer-input", configured_targets)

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
            ledger = root / LEDGER / "PulpVellumUiInTreeTests.cmake"
            entry = '    "import-layout-parity-gate|unbuilt-tool:pulp-import-design|PULP_ENABLE_GPU"\n'
            text = ledger.read_text(encoding="utf-8")
            opening = "set(PULP_VELLUM_IN_TREE_RETIRED_TESTS\n"
            self.assertIn(opening, text)
            ledger.write_text(text.replace(opening, opening + entry, 1), encoding="utf-8")
            rows = {name: status for name, status, _, _ in audit(root)}
            self.assertEqual(rows["import-layout-parity-gate"], "already-retired")
            ledger.write_text("".join(
                line for line in ledger.read_text(encoding="utf-8").splitlines(keepends=True)
                if not line.lstrip().startswith('"import-layout-parity-gate|')
            ), encoding="utf-8")
            rows = {name: status for name, status, _, _ in audit(root)}
            self.assertEqual(rows["import-layout-parity-gate"], "needs-ledger")

    def audit_fixture(self, registration, extra_files=()):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        (root / LEDGER).mkdir(parents=True)
        for name in ("PulpVellumUiInTree.cmake", "PulpVellumUiInTreeTests.cmake"):
            shutil.copyfile(ROOT / LEDGER / name, root / LEDGER / name)
        (root / "test/cmake").mkdir(parents=True)
        (root / "test/CMakeLists.txt").write_text(
            'include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/fixture.cmake")\n', encoding="utf-8")
        (root / "test/cmake/fixture.cmake").write_text(registration, encoding="utf-8")
        return root

    def test_deferred_call_to_an_undefined_function_is_not_run(self):
        marker = Path(tempfile.gettempdir()) / "vellum-audit-defer-marker"
        marker.unlink(missing_ok=True)
        root = self.audit_fixture(
            'cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL execute_process '
            f'COMMAND "${{CMAKE_COMMAND}}" -E touch {marker.as_posix()})\n')
        self.addCleanup(marker.unlink, missing_ok=True)
        audit(root)
        self.assertFalse(marker.exists(), "the audit ran a command named by the audited tree")

    def test_deferred_call_to_a_manifest_function_is_still_audited(self):
        root = self.audit_fixture(
            'function(register_late)\n    add_test(NAME late COMMAND python)\nendfunction()\n'
            'cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL register_late)\n')
        self.assertEqual({name for name, *_ in audit(root)}, {"late"})

    def test_fragment_include_cannot_leave_the_generated_directory(self):
        marker = Path(tempfile.gettempdir()) / "vellum-audit-include-marker"
        marker.unlink(missing_ok=True)
        outside = Path(tempfile.gettempdir()) / "vellum-audit-outside.cmake"
        outside.write_text(f'file(WRITE "{marker.as_posix()}" x)\n', encoding="utf-8")
        self.addCleanup(outside.unlink, missing_ok=True)
        self.addCleanup(marker.unlink, missing_ok=True)
        root = self.audit_fixture(
            f'set(_pulp_test_fragment "{outside.as_posix()}")\n'
            'include("${_pulp_test_fragment}")\n'
            'add_test(NAME plain COMMAND python)\n')
        try:
            audit(root)
        except RuntimeError:
            pass
        self.assertFalse(marker.exists(), "the harness executed a file outside its work tree")

    def test_sibling_include_cannot_traverse_out_of_the_work_tree(self):
        marker = Path(tempfile.gettempdir()) / "vellum-audit-sibling-marker"
        marker.unlink(missing_ok=True)
        self.addCleanup(marker.unlink, missing_ok=True)
        root = self.audit_fixture(
            'set(EVIL "../../../../../../../../../../../tmp/vellum-audit-sibling")\n'
            'include("${CMAKE_CURRENT_LIST_DIR}/${EVIL}.cmake")\n'
            'add_test(NAME plain COMMAND python)\n')
        outside = Path(tempfile.gettempdir()) / "vellum-audit-sibling.cmake"
        outside.write_text(f'file(WRITE "{marker.as_posix()}" x)\n', encoding="utf-8")
        self.addCleanup(outside.unlink, missing_ok=True)
        audit(root)
        self.assertFalse(marker.exists(), "the harness executed a file outside its work tree")

    def test_selftest_manifest_read_ignores_a_variable_the_tree_sets(self):
        secret = Path(tempfile.gettempdir()) / "vellum-audit-secret.json"
        secret.write_text("{}", encoding="utf-8")
        self.addCleanup(secret.unlink, missing_ok=True)
        root = self.audit_fixture(
            f'set(_pulp_source_selftest_manifest "{secret.as_posix()}")\n'
            'file(READ "${_pulp_source_selftest_manifest}" _pulp_source_selftest_json)\n'
            'if(_pulp_source_selftest_json STREQUAL "{}")\n'
            '    add_test(NAME read-host-file COMMAND python)\n'
            'endif()\n'
            'add_test(NAME plain COMMAND python)\n')
        (root / "tools/ci").mkdir(parents=True)
        (root / "tools/ci/source_selftests.json").write_text("[]", encoding="utf-8")
        self.assertEqual({name for name, *_ in audit(root)}, {"plain"})


if __name__ == "__main__":
    unittest.main()
