#!/usr/bin/env python3
"""Static controls for the platform Vellum test retirement audit."""
from collections import Counter
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import vellum_mode_ledger_audit
from vellum_mode_ledger_audit import (LEDGER, ROOT, assert_projection_closed, audit, graph,
                                      registration_trace, render)

# The test list selects this test on a change to the root file (script_test_inputs.py).
DECLARED_SCRIPT_INPUTS = ("CMakeLists.txt",)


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
            with self.assertRaisesRegex(RuntimeError, "audit cannot replay"):
                audit(root)
            self.assertFalse(spawned.exists() or written.exists(),
                             "an include through a reassigned CMAKE_CURRENT_LIST_DIR ran")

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

    def test_unsupported_registration_forms_stop_the_audit_instead_of_vanishing(self):
        forms = {
            "unknown command": 'pulp_register_hidden_tests(a b)',
            "eval code": 'cmake_language(EVAL CODE "add_test(NAME hidden COMMAND x)")',
            "deferred external call": 'cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL hidden_registrar)',
            "deferred execute_process": 'cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL execute_process COMMAND x)',
            "relative include": 'include("sibling/hidden.cmake")',
            "variable include": 'include("${_somewhere}")',
        }
        for label, fixture in forms.items():
            with self.subTest(label), tempfile.TemporaryDirectory() as directory:
                checkout_with(directory, fixture + "\n")
                with self.assertRaisesRegex(RuntimeError, "audit cannot replay"):
                    audit(Path(directory))

    def test_eval_wrapped_defer_of_a_registering_local_function_is_refused(self):
        registering = """
function(_hidden_reg)
    add_test(NAME hidden COMMAND python)
endfunction()
cmake_language(EVAL CODE "
    cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]] CALL _hidden_reg)")
"""
        quiet = registering.replace("add_test(NAME hidden COMMAND python)", "message(STATUS x)")
        with tempfile.TemporaryDirectory() as directory:
            checkout_with(directory, registering)
            with self.assertRaisesRegex(RuntimeError, "audit cannot replay"):
                audit(Path(directory))
        with tempfile.TemporaryDirectory() as directory:
            checkout_with(directory, quiet + "add_test(NAME plain COMMAND python)\n")
            rows = {name: status for name, status, _, _ in audit(Path(directory))}
            self.assertEqual(rows, {"plain": "runs-fine"})

    def test_deferral_cannot_smuggle_a_registration_past_the_audit(self):
        quiet = 'function(_quiet)\nmessage(STATUS x)\nendfunction()\n'
        indirect = ('function(_a)\nadd_test(NAME hidden COMMAND python)\nendfunction()\n'
                    'function(_b)\n_a()\nendfunction()\n'
                    'cmake_language(EVAL CODE "cmake_language(DEFER DIRECTORY '
                    '[[${CMAKE_SOURCE_DIR}]] CALL _b)")\n')
        second = (quiet + 'cmake_language(EVAL CODE "cmake_language(DEFER DIRECTORY '
                  '[[${CMAKE_SOURCE_DIR}]] CALL _quiet) add_test(NAME hidden COMMAND x)")\n')
        module = 'include(Registrar)\n'
        for label, fixture in {"indirect": indirect, "second statement": second,
                               "module path include": module}.items():
            with self.subTest(label), tempfile.TemporaryDirectory() as directory:
                checkout_with(directory, fixture)
                with self.assertRaisesRegex(RuntimeError, "audit cannot replay"):
                    audit(Path(directory))

    def test_classified_no_op_commands_do_not_stop_the_audit(self):
        with tempfile.TemporaryDirectory() as directory:
            checkout_with(directory, 'message(STATUS "x")\n'
                          'set_tests_properties(a PROPERTIES TIMEOUT 5)\n'
                          'include("${CMAKE_SOURCE_DIR}/tools/cmake/Shared.cmake")\n')
            audit(Path(directory))

    def test_harness_minimum_cmake_is_not_above_the_repository_minimum(self):
        def minimum(text):
            found = re.search(r"cmake_minimum_required\(VERSION\s+([0-9]+(?:\.[0-9]+)*)", text)
            self.assertIsNotNone(found)
            return tuple(int(part) for part in found.group(1).split("."))

        repository = minimum((ROOT / "CMakeLists.txt").read_text(encoding="utf-8"))
        self.assertLessEqual(minimum(vellum_mode_ledger_audit.HARNESS), repository)


class LinuxLedgerAuditTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.rows = audit(ROOT, "linux")
        cls.by_name = {name: status for name, status, _, _ in cls.rows}

    def test_linux_inventory_has_host_classifications(self):
        self.assertEqual(self.by_name["pulp-test-linux-backends"], "needs-porting")
        self.assertEqual(self.by_name["pulp-test-native-gl-surface-x11"], "needs-porting")
        self.assertEqual(self.by_name["pulp-test-plugin-view-host-factory"], "needs-porting")
        self.assertEqual(self.by_name["pulp-test-text-accessibility-linux"], "needs-porting")
        self.assertEqual(self.by_name["pulp-test-x11-resize-echo"], "needs-porting")
        self.assertEqual(self.by_name["pulp-test-native-x11-translate"], "runs-fine")

    def test_linux_cli_prints_inventory_and_check_is_clean(self):
        tool = str(ROOT / "tools/scripts/vellum_mode_ledger_audit.py")
        listing = subprocess.run(
            [sys.executable, tool, "--platform", "linux"],
            capture_output=True, text=True, encoding="utf-8", cwd=ROOT)
        self.assertEqual(listing.returncode, 0, listing.stderr)
        self.assertEqual(listing.stdout, render(self.rows))
        checked = subprocess.run(
            [sys.executable, tool, "--platform", "linux", "--check"],
            capture_output=True, text=True, encoding="utf-8", cwd=ROOT)
        self.assertEqual(checked.returncode, 0, checked.stderr)

    def test_platform_branch_is_seen_only_by_linux_profile(self):
        fixture = """
if(LINUX OR CMAKE_SYSTEM_NAME STREQUAL \"Linux\")
    add_test(NAME linux-only COMMAND python)
endif()
if(WIN32)
    add_test(NAME windows-only COMMAND python)
endif()
"""
        with tempfile.TemporaryDirectory() as directory:
            root = checkout_with(directory, fixture)
            linux = {name for name, *_ in audit(root, "linux")}
            windows = {name for name, *_ in audit(root, "windows")}
            self.assertIn("linux-only", linux)
            self.assertNotIn("linux-only", windows)
            self.assertIn("windows-only", windows)
            self.assertNotIn("windows-only", linux)

    def test_unknown_platform_is_refused(self):
        with self.assertRaises(ValueError):
            audit(ROOT, "freebsd")


if __name__ == "__main__":
    unittest.main()
