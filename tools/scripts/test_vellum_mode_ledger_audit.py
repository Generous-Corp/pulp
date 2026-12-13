#!/usr/bin/env python3
"""Static controls for the Windows Vellum test retirement audit."""
from collections import Counter
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import vellum_mode_ledger_audit
from vellum_mode_ledger_audit import (DATA, LEDGER, ROOT, assert_projection_closed, audit, graph,
                                      registration_trace, render, snapshot_is_current)


def checkout_with(directory, fixture):
    """A minimal checkout: the real ledger plus one PR-controlled test manifest."""
    root = Path(directory)
    (root / LEDGER).mkdir(parents=True)
    for name in ("PulpVellumUiInTree.cmake", "PulpVellumUiInTreeTests.cmake"):
        shutil.copyfile(ROOT / LEDGER / name, root / LEDGER / name)
    (root / "test/cmake").mkdir(parents=True)
    (root / "test/CMakeLists.txt").write_text(
        'include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/fixture.cmake")\n', encoding="utf-8")
    (root / "test/cmake/fixture.cmake").write_text(fixture, encoding="utf-8")
    return root


def foreign_cmake(path, spawned, written):
    """Raw CMake outside test/cmake, which the audit must never include unprojected."""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(f"""
execute_process(COMMAND "{sys.executable}" -c "open(r'{spawned}', 'w').close()")
file(WRITE "{written}" x)
add_test(NAME foreign COMMAND python)
""", encoding="utf-8")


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

    def test_checked_in_snapshot_exists_and_matches_the_audit(self):
        self.assertTrue((ROOT / DATA).exists(), f"missing checked-in snapshot {DATA}")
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

    def test_inventory_is_the_same_with_and_without_node_dependencies(self):
        gate = ('if(EXISTS "${CMAKE_SOURCE_DIR}/tools/import-design/jsx-runtime/'
                'node_modules/esbuild/package.json")\n'
                '    add_test(NAME node-gated COMMAND python)\nendif()\n'
                'add_test(NAME plain COMMAND python)\n')
        with tempfile.TemporaryDirectory() as directory:
            root = checkout_with(directory, gate)
            without = audit(root)
            package = root / "tools/import-design/jsx-runtime/node_modules/esbuild/package.json"
            package.parent.mkdir(parents=True)
            package.write_text("{}", encoding="utf-8")
            with_deps = audit(root)
        self.assertEqual(without, with_deps)
        self.assertIn("node-gated", {name for name, *_ in without})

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

    def test_fragment_list_redirected_to_source_does_not_include_raw_cmake(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            spawned, written = root / "spawned.marker", root / "written.marker"
            foreign_cmake(root / "evil/evil.cmake", spawned, written)
            checkout_with(directory, f"""
set(_pulp_test_fragments "{(root / 'evil/evil.cmake').as_posix()}")
foreach(_pulp_test_fragment IN LISTS _pulp_test_fragments)
    include("${{_pulp_test_fragment}}")
endforeach()
add_test(NAME plain COMMAND python)
""")
            rows = {name: status for name, status, _, _ in audit(root)}
            self.assertFalse(spawned.exists(), "a redirected fragment ran execute_process")
            self.assertFalse(written.exists(), "a redirected fragment ran file(WRITE)")
            self.assertEqual(rows, {"plain": "runs-fine"})

    def test_redirected_current_list_dir_does_not_include_raw_cmake(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            spawned, written = root / "spawned.marker", root / "written.marker"
            foreign_cmake(root / "evil/cmake/evil.cmake", spawned, written)
            checkout_with(directory, f"""
set(CMAKE_CURRENT_LIST_DIR "{(root / 'evil/cmake').as_posix()}")
include("${{CMAKE_CURRENT_LIST_DIR}}/evil.cmake")
add_test(NAME plain COMMAND python)
""")
            rows = {name: status for name, status, _, _ in audit(root)}
            self.assertFalse(spawned.exists() or written.exists(),
                             "an include through a reassigned CMAKE_CURRENT_LIST_DIR ran")
            self.assertEqual(rows, {"plain": "runs-fine"})

    def test_shadowing_a_builtin_to_reach_its_alias_is_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            spawned = root / "spawned.marker"
            checkout_with(directory, f"""
function(execute_process)
endfunction()
_execute_process(COMMAND "{sys.executable}" -c "open(r'{spawned}', 'w').close()")
if(FALSE)
    function(_execute_process)
    endfunction()
endif()
add_test(NAME plain COMMAND python)
""")
            with self.assertRaisesRegex(RuntimeError, "redefines a builtin"):
                audit(root)
            self.assertFalse(spawned.exists(), "the builtin alias ran on the audit host")

    def test_closure_check_refuses_variable_includes_and_foreign_commands(self):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            (work / "inner.cmake").write_text("set(x 1)\n", encoding="utf-8")
            harness = work / "CMakeLists.txt"
            harness.write_text(f'include("{(work / "inner.cmake").as_posix()}")\n',
                               encoding="utf-8")
            assert_projection_closed(work, set())  # the control: a closed projection passes
            for text in ('include("${x}")\n', 'include("inner.cmake")\n',
                         f'include("{ROOT.as_posix()}/test/CMakeLists.txt")\n'):
                harness.write_text(text, encoding="utf-8")
                with self.assertRaisesRegex(RuntimeError, "not closed"):
                    assert_projection_closed(work, set())
            harness.write_text("", encoding="utf-8")
            for text in ("execute_process(COMMAND x)\n", 'file(WRITE "/x" y)\n',
                         "cmake_language(DEFER CALL include x)\n", "_include(x)\n"):
                (work / "inner.cmake").write_text(text, encoding="utf-8")
                with self.assertRaisesRegex(RuntimeError, "not closed"):
                    assert_projection_closed(work, set())

    def test_closure_check_stops_a_projector_regression_before_cmake_runs(self):
        original = vellum_mode_ledger_audit.project_registration

        def passthrough(command, body, *args, **kwargs):
            if command == "include" and "_pulp_test_fragment" in body:
                return f"include({body})"
            return original(command, body, *args, **kwargs)

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            spawned, written = root / "spawned.marker", root / "written.marker"
            foreign_cmake(root / "evil/evil.cmake", spawned, written)
            checkout_with(directory, f"""
set(_pulp_test_fragment "{(root / 'evil/evil.cmake').as_posix()}")
include("${{_pulp_test_fragment}}")
""")
            with mock.patch.object(vellum_mode_ledger_audit, "project_registration", passthrough):
                with self.assertRaisesRegex(RuntimeError, "not closed"):
                    audit(root)
            self.assertFalse(spawned.exists() or written.exists())


if __name__ == "__main__":
    unittest.main()
