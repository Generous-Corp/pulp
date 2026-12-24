#!/usr/bin/env python3
"""Inventory platform test registrations without configuring or building Pulp.

Replay the registration statements in a compiler-free CMake project so CMake
expands names, loops, functions, platform branches and deferred registrations.
The profiles model the GPU-enabled build.yml test legs with examples off. Catch
discovery is counted by suite, and groups are counted by member.
"""
from __future__ import annotations

import argparse
from collections import defaultdict
import csv
import io
import json
from pathlib import Path
import re
import subprocess
import tempfile
from dataclasses import dataclass

from core_vellum_direction import cmake_commands, first_cmake_argument, strip_cmake_comments

ROOT = Path(__file__).resolve().parents[2]
# Whole repository paths, written out so the ctest input generator sees every file
# the audit reads.
LEDGER = Path("integrations/pulp-vellum/cmake")
IN_TREE = Path("integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake")
IN_TREE_TESTS = Path("integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake")
PARSE_ONLY = set("""
    if elseif else endif foreach endforeach while endwhile break continue
    function endfunction macro endmacro return include_guard set unset list
    string math option get_property get_target_property get_test_property
    cmake_parse_arguments get_filename_component separate_arguments
""".split())
REGISTRATIONS = {
    "pulp_add_test_suite", "catch_discover_tests", "add_test",
    "pulp_add_quality_lab_pytest", "pulp_add_header_weight_test",
    "pulp_register_tests_all_built",
}
TARGET_DECLARATIONS = {
    "add_executable", "add_library", "add_custom_target", "pulp_add_test_group",
}
EDGES = {
    "target_link_libraries", "target_compile_definitions", "add_dependencies",
    "pulp_test_spawns",
}
RETIRE = {"pulp_test_retired_in_vellum_mode", "pulp_tests_retired_in_vellum_mode"}
# Commands the replay leaves out because they register no test and declare no target the
# audit counts, or are helpers defined in CMake the replay never loads. A command in
# neither this set nor the sets above stops the audit: a PR must not add a registration
# path the replay would silently skip.
UNPROJECTED = set("""
    add_custom_command add_subdirectory cmake_minimum_required configure_file execute_process
    file find_file find_library find_package find_path install message
    set_property set_source_files_properties set_target_properties set_tests_properties target_compile_features
    target_compile_options target_include_directories target_link_options target_sources
    pulp_add_binary_data pulp_add_cargo_staticlib pulp_add_js_bytecode pulp_add_libfuzzer_target
    pulp_bind_cli_shellout_target pulp_cli_vellum_pin pulp_consumer_link_closure
    pulp_define_vellum_ui_compat_targets pulp_ensure_aax_sdk_targets pulp_fuzz_instrument_target
    pulp_gpu_boundary_provider_cases pulp_gpu_proof_begin pulp_gpu_proof_end
    pulp_check_gpu_neutral_sources
    pulp_gpu_runtime_write_carriers pulp_legacy_view_slot_probe pulp_link_closure
    pulp_release_artifact_active_gates pulp_release_artifact_forbid pulp_release_artifact_load
    pulp_release_artifact_probe pulp_release_artifact_require pulp_release_artifact_select
    pulp_release_artifact_validate_marker pulp_release_artifact_write_fixture
    pulp_release_matrix_floor pulp_resolve_timeline_sources pulp_scaled_test_timeout
    pulp_stage_runtime_dependencies pulp_test_data pulp_test_deterministic_link
    pulp_tests_all_built_generate
    _pulp_add_standalone_panel_registrar _pulp_attach_control_shipping
    _pulp_attach_inspector_shipping _pulp_cache_control_declarations
    _pulp_cache_control_vendor_operations _pulp_configure_control_shipping
    _pulp_configure_inspector_shipping _pulp_declare_commit_bound _pulp_vellum_directories
    _pulp_vellum_in_tree_dependents _pulp_vellum_link_tokens pulp_vellum_in_tree_test_retired
""".split())
# Includes the replay does not follow: shared CMake modules and sources outside test/cmake.
EXTERNAL_INCLUDES = re.compile(
    r'^(?:\$\{(?:CMAKE_SOURCE_DIR|PROJECT_SOURCE_DIR|PULP_SOURCE_DIR|PULP_ROOT_DIR)\}/'
    r'(?:tools|examples|core)/|\$\{PULP_ROOT_DIR\}/test/support/|'
    r'\$\{_legacy_view_dir\}/)[\w./+-]+\.cmake$')
# CMake modules shipped with CMake itself, found without CMAKE_MODULE_PATH.
SYSTEM_MODULES = {"CTest", "GNUInstallDirs"}
# Deferred callees defined outside the replayed manifests, which never run in the replay.
EXTERNAL_DEFERRED = {"pulp_legacy_view_check_definitions"}

# Configure facts normally supplied by the top level, CI and package discovery.
COMMON_FACTS = """
    Python3_Interpreter_FOUND PULP_ENABLE_GPU
    PULP_HAS_SKIA PULP_HAS_SDL3 PULP_HAS_VST3 PULP_HAS_CLAP PULP_ENABLE_INSPECTOR
    PULP_ENABLE_DESIGN_IMPORT PULP_ENABLE_PROJECT_PACKAGE
    PULP_ENABLE_AUTHORING_CAPSULE PULP_ENABLE_DEVICE_PACKAGE
    PULP_ENABLE_JS PULP_DEV_BUILD PULP_BUILD_TESTS GIT_FOUND
""".split()
# These guards refer to optional dependencies or targets of other platforms.
ABSENT = set("""
    pulp::ableton-link pulp-aax-sdk-interface pulp-lv2-ttlgen lv2-headers
    pulp-clap-conformance pulp-canvas-lite-objects pulp-rt-allocation-probe
    pulp-scene3d-inspect-native VellumRmlUi::VellumRenderer pulp::vellum-audio
    pulp-native-standalone pulp-inspect-ui-runtime
""".split())
# Windows host coverage also includes portable probes of Windows-only code.
WINDOWS_UI = {
    "pulp-test-plugin-view-host-factory",
    "pulp-test-text-accessibility-windows", "pulp-test-uia-mapping",
    "pulp-test-win-plugin-input-router", "pulp-test-win-pointer-input",
}

LINUX_UI = {
    "pulp-test-linux-backends",
    "pulp-test-linux-pure-helpers",
    "pulp-test-native-gl-surface-x11",
    "pulp-test-plugin-view-host-factory",
    "pulp-test-atspi-mapping",
    "pulp-test-text-accessibility-linux",
    "pulp-test-x11-resize-echo",
    "pulp-test-webview-backend-detect",
    "pulp-test-webview-backend-platform",
    "view-webview-detector-owner",
}

UI_EVIDENCE = {
    "pulp-test-linux-backends": "integrations/legacy-platform-hosts/linux (Avahi/libnotify)",
    "pulp-test-linux-pure-helpers": "integrations/legacy-platform-hosts/linux",
    "pulp-test-native-gl-surface-x11": "X11 host surface",
    "pulp-test-plugin-view-host-factory": "integrations/legacy-platform-hosts/linux (X11)",
    "pulp-test-atspi-mapping": "integrations/legacy-platform-hosts/linux (AT-SPI)",
    "pulp-test-text-accessibility-linux": "integrations/legacy-platform-hosts/linux (AT-SPI)",
    "pulp-test-x11-resize-echo": "integrations/legacy-platform-hosts/linux (X11)",
    "pulp-test-webview-backend-detect": "integrations/legacy-platform-hosts/linux (WebKitGTK)",
    "pulp-test-webview-backend-platform": "integrations/legacy-platform-hosts/linux (WebKitGTK)",
    "view-webview-detector-owner": "integrations/legacy-platform-hosts/linux (WebKitGTK)",
}


@dataclass(frozen=True)
class PlatformProfile:
    facts: tuple[str, ...]
    ui: frozenset[str]
    evidence: dict[str, str]
    system_name: str
    compiler_id: str


PLATFORMS = {
    "windows": PlatformProfile(
        facts=tuple(COMMON_FACTS) + ("WIN32", "MSVC", "PULP_WINDOWS"),
        ui=frozenset(WINDOWS_UI), evidence={}, system_name="Windows", compiler_id="MSVC",
    ),
    "linux": PlatformProfile(
        facts=tuple(COMMON_FACTS) + ("UNIX", "LINUX", "PULP_LINUX", "X11_FOUND",
                                     "PULP_NATIVE_HAS_X11"),
        ui=frozenset(LINUX_UI), evidence=UI_EVIDENCE, system_name="Linux", compiler_id="GNU",
    ),
}

HARNESS = r"""
cmake_minimum_required(VERSION 3.24)
project(VellumLedgerAudit LANGUAGES NONE)
enable_testing()
macro(_audit_noop)
endmacro()
macro(_audit_target _audit_name)
    if(NOT "${_audit_name}" STREQUAL "" AND NOT TARGET "${_audit_name}")
        add_library("${_audit_name}" INTERFACE IMPORTED)
    endif()
endmacro()
macro(_audit_test)
    if("${ARGV0}" STREQUAL "NAME")
        add_test(NAME "${ARGV1}" COMMAND "${CMAKE_COMMAND}" -E true)
    else()
        add_test(NAME "${ARGV0}" COMMAND "${CMAKE_COMMAND}" -E true)
    endif()
endmacro()
function(_audit_is_retired name out)
    set(retired FALSE)
    if(PULP_UI_FROM_VELLUM_IN_TREE AND DEFINED "_audit_retired_${name}")
        set(PULP_VELLUM_IN_TREE_RETIRED_TESTS "${_audit_retired_${name}}")
        pulp_vellum_in_tree_test_retired("${name}" retired)
    endif()
    set(${out} ${retired} PARENT_SCOPE)
endfunction()
function(_audit_suite name)
    _audit_is_retired("${name}" retired)
    if(NOT retired)
        if(NOT "GROUP" IN_LIST ARGN)
            _audit_target("${name}")
        endif()
        _audit_registered()
    endif()
endfunction()
function(_audit_discover name)
    _audit_is_retired("${name}" retired)
    if(NOT retired)
        _audit_registered()
    endif()
endfunction()
function(_audit_group name)
    _audit_is_retired("${name}" retired)
    if(NOT retired)
        _audit_target("${name}")
    endif()
endfunction()
function(_audit_retire name out)
    _audit_is_retired("${name}" retired)
    set(${out} ${retired} PARENT_SCOPE)
endfunction()
function(_audit_retire_block out)
    set(retired TRUE)
    foreach(name IN LISTS ARGN)
        _audit_is_retired("${name}" one)
        if(NOT one)
            set(retired FALSE)
        endif()
    endforeach()
    set(${out} ${retired} PARENT_SCOPE)
endfunction()
function(_audit_registered)
endfunction()
macro(_audit_find_program _audit_out)
    set(${_audit_out} "${_audit_out}")
endmacro()
"""


def read_commands(path):
    return cmake_commands(strip_cmake_comments(path.read_text(encoding="utf-8")))


def cmake_list(path, name):
    for _, command, body in read_commands(path):
        if command.lower() == "set" and first_cmake_argument(body) == name:
            return re.findall(r'"([^"]+)"|([^\s"]+)', body)[1:]
    raise ValueError(f"{path}: missing {name}")


def ledger_entries(root):
    return {
        item.split("|")[0]: item.split("|")[1:]
        for name in ("PULP_VELLUM_IN_TREE_RETIRED_TESTS",
                     "PULP_VELLUM_IN_TREE_WINDOWS_RETIRED_TESTS")
        for item, _ in cmake_list(root / IN_TREE_TESTS, name)
    }


def target_names(root):
    source = root / IN_TREE
    unbuilt = {
        item.split("|")[0]
        for item, _ in cmake_list(source, "PULP_VELLUM_IN_TREE_UNBUILT_TARGETS")
    }
    skipped = {
        item or bare for item, bare in cmake_list(source, "PULP_VELLUM_IN_TREE_UI_TARGETS")
    }
    default_only = {
        item or bare for item, bare in cmake_list(
            root / IN_TREE_TESTS,
            "PULP_VELLUM_IN_TREE_DEFAULT_ONLY_TARGETS",
        )
    }
    return unbuilt, skipped | default_only | {"pulp-render", "pulp-timeline-view"}


def literal_include(path):
    return f'include("{path.as_posix()}")'


def registering_functions(calls):
    """Functions that register a test, declare a target or defer a call, directly or by
    calling another such function."""
    direct, called, current = set(), {}, None
    for _, command, body in calls:
        command = command.lower()
        if command in {"function", "macro"}:
            current = first_cmake_argument(body).lower()
            called[current] = set()
        elif command in {"endfunction", "endmacro"}:
            current = None
        elif current:
            called[current].add(command)
            if command in REGISTRATIONS | TARGET_DECLARATIONS | RETIRE | {"cmake_language", "include"}:
                direct.add(current)
    names = set(direct)
    while grown := {name for name, commands in called.items()
                    if name not in names and commands & names}:
        names |= grown
    return names


def drop_or_refuse(command, body, local_functions, registering=None):
    """Decide what an unprojected command means: a known no-op, or a path to refuse."""
    arg = first_cmake_argument(body)
    flat = " ".join(body.split())
    if command == "include":
        if EXTERNAL_INCLUDES.match(arg) or arg in SYSTEM_MODULES:
            return ""
        if arg in {"${_pulp_test_fragment}", "${_scanner}"}:
            return ""
    elif command == "cmake_language":
        # One deferred call and nothing else: an EVAL string carrying a second statement
        # must not ride in behind a harmless first one.
        deferred = re.fullmatch(
            r'(?:EVAL\s+CODE\s+"\s*cmake_language\(\s*DEFER\s+DIRECTORY\s+'
            r'(?:\[\[[^\]]*\]\]|\$\{\w+\})\s+CALL\s+([A-Za-z_]\w*)(?:\s[^")]*)?\)"'
            r'|DEFER\s+DIRECTORY\s+(?:\[\[[^\]]*\]\]|"?\$\{\w+\}"?)\s+CALL\s+'
            r'"?([A-Za-z_]\w*)"?(?:\s.*)?)', flat)
        callee = deferred and (deferred[1] or deferred[2])
        # A local callee is dropped only when its body is known to register nothing, so
        # the deferral cannot hide a test; without that knowledge it is refused.
        if callee and (callee in EXTERNAL_DEFERRED
                       or (callee.lower() in local_functions and registering is not None
                           and callee.lower() not in registering)):
            return ""
    elif command in UNPROJECTED or command in PARSE_ONLY:
        return ""
    raise RuntimeError(
        f"audit cannot replay {command}({flat[:100]}): it may register a test the replay "
        "would skip; model it in project_registration or classify it in UNPROJECTED")


def project_registration(command, body, local_functions, here=None, outputs=frozenset(),
                         root=None, registering=None):
    """Keep control flow and record registration inputs without side effects.

    ``here`` is the directory of the projected file being written and ``outputs`` every
    file the projector writes. An include survives only as an absolute literal path to
    one of those outputs, computed here and never taken from a CMake variable, because
    the replayed manifests may set any variable (CMAKE_CURRENT_LIST_DIR included).
    """
    if command == "include":
        arg = first_cmake_argument(body)
        match = re.search(r'(?:/cmake/|CURRENT_LIST_DIR\}/)([A-Za-z0-9_.+-]+\.cmake)$', arg)
        if match and here is not None and (here / match[1]) in outputs:
            return literal_include(here / match[1])
    elif command == "file":
        if first_cmake_argument(body) == "GLOB" and "fragments/*.cmake" in body and here:
            # The fragment loop in the source includes each globbed path; here the list
            # is resolved in Python, so the loop that follows iterates an unset list.
            fragments = sorted(path for path in outputs if path.parent == here / "fragments")
            return "\n".join(map(literal_include, fragments)) or ""
        if (body.strip() == 'READ "${_pulp_source_selftest_manifest}" _pulp_source_selftest_json'
                and root is not None):
            manifest = (root / "tools/ci/source_selftests.json").as_posix()
            return f'file(READ "{manifest}" _pulp_source_selftest_json)'
    elif command == "cmake_language":
        if match := re.match(r'\s*DEFER\s+DIRECTORY\s+"?\$\{\w+\}"?\s+CALL\s+(.*)', body, re.S):
            # Only a function defined in the replayed manifests may be deferred: its body is
            # projected like any other command. Any other callee (execute_process, file, ...)
            # would run PR-controlled CMake on the audit host.
            callee = re.match(r'"?([A-Za-z_]\w*)"?(?:\s|$)', match[1])
            if callee and callee[1].lower() in local_functions:
                return f"cmake_language(DEFER CALL {match[1]})"
    elif command in {"get_property", "set_property"}:
        if "GLOBAL PROPERTY" in " ".join(body.split()):
            return f"{command}({body})"
    elif command == "add_test":
        return f"_audit_test({body})"
    elif command == "pulp_add_test_group":
        return f"_audit_group({body})"
    elif command in TARGET_DECLARATIONS:
        return f"_audit_target({body})"
    elif command == "pulp_add_test_suite":
        return f"_audit_suite({body})"
    elif command == "catch_discover_tests":
        return f"_audit_discover({body})"
    elif command == "pulp_register_tests_all_built":
        return "_audit_noop(tests-all-built check-tests-all-built-selftest)"
    elif command in REGISTRATIONS or command in EDGES:
        return f"_audit_noop({body})"
    elif command in RETIRE:
        stub = "_audit_retire" if command == "pulp_test_retired_in_vellum_mode" else "_audit_retire_block"
        return f"{stub}({body})"
    elif command == "find_program":
        return f"_audit_find_program({body})"
    elif command in PARSE_ONLY or command in local_functions:
        return f"{command}({body})"
    return drop_or_refuse(command, body, local_functions, registering)


def builtin_commands():
    run = subprocess.run(["cmake", "--help-command-list"], capture_output=True,
                         encoding="utf-8", check=True)
    commands = {line.strip().lower() for line in run.stdout.splitlines() if line.strip()}
    if not {"include", "execute_process", "file"} <= commands:
        raise RuntimeError("cmake --help-command-list did not list its builtin commands")
    return commands


def defined_functions(calls, builtins=None):
    """Names a file defines. Redefining a CMake builtin is refused: the builtin would live
    on as ``_name`` and a definition that never runs would still look local here."""
    names = {first_cmake_argument(body).lower() for _, command, body in calls
             if command.lower() in {"function", "macro"}}
    builtins = builtin_commands() if builtins is None else builtins
    shadowing = sorted(name for name in names
                       if name.lstrip("_") in builtins or name.startswith("_audit"))
    if shadowing:
        raise RuntimeError("replayed CMake redefines a builtin or audit command: "
                           + ", ".join(shadowing))
    return names


def project_file(calls, local_functions=None, **context):
    """Project one PR-controlled CMake file; by default it may call only its own functions."""
    local_functions = defined_functions(calls) if local_functions is None else local_functions
    return "\n".join(filter(None, (
        project_registration(command.lower(), body, local_functions, **context)
        for _, command, body in calls
    )))


AUDIT_COMMANDS = {
    "_audit_noop", "_audit_target", "_audit_test", "_audit_suite", "_audit_discover",
    "_audit_group", "_audit_retire", "_audit_retire_block", "_audit_find_program",
}


def assert_projection_closed(work, local_functions):
    """Refuse a generated project that could reach CMake the projector did not write.

    Every include must name an absolute literal path inside ``work``, and every
    command in the projected files must be one the projector emits.
    """
    base = work.resolve()
    allowed = PARSE_ONLY | AUDIT_COMMANDS | local_functions | {
        "include", "file", "cmake_language", "get_property", "set_property"}
    problems = []
    for path in sorted(work.rglob("*")):
        if path.suffix != ".cmake" and path.name != "CMakeLists.txt":
            continue
        harness = path == work / "CMakeLists.txt"
        for _, command, body in read_commands(path):
            command = command.lower()
            where = f"{path.relative_to(work)}: {command}({' '.join(body.split())[:80]})"
            if command.lstrip("_") == "include":
                arg = first_cmake_argument(body)
                target = Path(arg)
                if ("$" in arg or "@" in arg or not target.is_absolute()
                        or not target.resolve().is_relative_to(base) or not target.is_file()):
                    problems.append(where)
            elif harness:
                continue
            elif command not in allowed:
                problems.append(where)
            elif command == "file" and first_cmake_argument(body) != "READ":
                problems.append(where)
            elif command == "cmake_language":
                deferred = re.match(r'\s*DEFER\s+CALL\s+"?([A-Za-z_]\w*)"?(?:\s|$)', body)
                if not deferred or deferred[1].lower() not in local_functions:
                    problems.append(where)
    if problems:
        raise RuntimeError("audit projection is not closed:\n  " + "\n  ".join(problems))


def registration_trace(root, *, vellum, platform="windows"):
    profile = PLATFORMS[platform]
    raw_files = [root / "test/CMakeLists.txt", *sorted((root / "test/cmake").rglob("*.cmake"))]
    manifests = {
        file: read_commands(file) for file in raw_files
        if not file.name.startswith(("test_", "check_"))
    }
    builtins = builtin_commands()
    ledger_calls = read_commands(root / IN_TREE_TESTS)
    ledger_functions = defined_functions(ledger_calls, builtins)
    local_functions = defined_functions(
        [call for calls in manifests.values() for call in calls], builtins)
    registering = registering_functions([call for calls in manifests.values() for call in calls])
    local_targets = {
        first_cmake_argument(body) for calls in manifests.values() for _, command, body in calls
        if command.lower() in TARGET_DECLARATIONS | {"pulp_add_test_suite"}
    }
    external_targets = {
        target for calls in manifests.values() for _, command, body in calls
        if command.lower() in {"if", "elseif"}
        for target in re.findall(r'\bTARGET\s+"?([\w:.-]+)', body)
    } - local_targets - ABSENT

    unbuilt, skipped = target_names(root)
    if vellum:
        external_targets -= skipped
        external_targets -= {"pulp-view-audio", "pulp::view-graph-editor"}
    with tempfile.TemporaryDirectory(prefix="vellum-ledger-") as tmp:
        work = Path(tmp)
        projections = {
            source: work / ("registrations.cmake" if source.name == "CMakeLists.txt"
                            else source.relative_to(root / "test/cmake"))
            for source in manifests
        }
        ledger_path = work / "vellum-ledger.cmake"
        outputs = frozenset(projections.values()) | {ledger_path}
        facts = [
            HARNESS,
            "set(APPLE FALSE)\nset(ANDROID FALSE)\n"
            + "set(UNIX " + ("TRUE" if "UNIX" in profile.facts else "FALSE") + ")\n"
            + "set(WIN32 " + ("TRUE" if "WIN32" in profile.facts else "FALSE") + ")\n"
            + "set(LINUX " + ("TRUE" if "LINUX" in profile.facts else "FALSE") + ")",
            f"set(CMAKE_SYSTEM_NAME {profile.system_name})\n"
            f"set(CMAKE_CXX_COMPILER_ID {profile.compiler_id})",
            "set(CMAKE_BUILD_TYPE Release)\nset(Python3_VERSION 3.12)",
            'set(Python3_EXECUTABLE python3)\nset(GIT_EXECUTABLE "C:/Git/bin/git.exe")',
            'set(PULP_TEST_STANDALONE ' + ("pulp::standalone-contract)" if vellum else "pulp::standalone)"),
            'set(SKIA_INCLUDE_DIRS "${CMAKE_BINARY_DIR}/skia")\n'
            'file(MAKE_DIRECTORY "${SKIA_INCLUDE_DIRS}/dawn")',
            literal_include(ledger_path),
            r'''foreach(entry IN LISTS PULP_VELLUM_IN_TREE_RETIRED_TESTS)
                string(REGEX REPLACE "\\|.*$" "" name "${entry}")
                set("_audit_retired_${name}" "${entry}")
            endforeach()''',

            f'set(PULP_ROOT_DIR "{root.as_posix()}")',
            'set(CMAKE_SOURCE_DIR "${PULP_ROOT_DIR}")',
            'set(CMAKE_CURRENT_SOURCE_DIR "${PULP_ROOT_DIR}/test")',
            'set(PULP_VELLUM_LEDGER_AUDIT ON)',
            "_audit_target(pulp-gpu-device-api)\n_audit_target(pulp-platform)",
            *(f"set({name} ON)" for name in profile.facts),
            *(f"_audit_target({target})" for target in sorted(external_targets)),
            *(["set(PULP_UI_FROM_VELLUM_IN_TREE ON)", "set(PULP_HAS_GPU_RUNTIME ON)",
               "set(PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF OFF)"] if vellum else []),
            literal_include(work / "registrations.cmake"),

        ]
        (work / "CMakeLists.txt").write_text("\n".join(facts), encoding="utf-8")
        # The ledger is PR-controlled too, so it is projected like the manifests rather
        # than included: only its lists, control flow and its own functions survive.
        ledger_path.write_text(
            project_file(ledger_calls, ledger_functions, here=work, outputs=outputs, root=root),
            encoding="utf-8")
        sources = {}
        for source, calls in manifests.items():
            relative = source.relative_to(root)
            projected = projections[source]
            projected.parent.mkdir(parents=True, exist_ok=True)
            # One projected line per original command, including multiline calls.
            lines = {}
            output = []
            next_line = 1
            for _, command, body in calls:
                command = command.lower()
                statement = project_registration(command, body, local_functions,
                                                 here=projected.parent, outputs=outputs,
                                                 root=root, registering=registering)
                if statement:
                    lines[next_line] = command
                    output.append(statement)
                    next_line += statement.count("\n") + 1
            projected.write_text("\n".join(output), encoding="utf-8")
            sources[projected.as_posix()] = relative.as_posix(), lines
        assert_projection_closed(work, local_functions | ledger_functions)
        trace = work / "trace.jsonl"
        run = subprocess.run(
            ["cmake", "-S", str(work), "-B", str(work / "build"), "--trace-expand",
             "--trace-format=json-v1", f"--trace-redirect={trace}",
             f"--trace-source={work / 'CMakeLists.txt'}",
             *(f"--trace-source={path}" for path in sources)],
            capture_output=True, encoding="utf-8", errors="replace", check=False,
        )
        if run.returncode:
            raise RuntimeError(run.stderr)
        for line in trace.read_text(encoding="utf-8").splitlines():
            # A suite/discovery wrapper emits this marker only when it registers.
            # Its caller in the trace carries the fully expanded arguments.
            event = json.loads(line)
            if event.get("file") in sources:
                source, lines = sources[event["file"]]
                command = lines.get(event["line"])
                if command in {"pulp_add_test_suite", "catch_discover_tests"}:
                    suite = (source, command, event["args"])
                elif command:
                    yield source, command, event["args"]
            elif event.get("cmd") == "_audit_registered":
                yield suite


def graph(root, *, vellum, platform="windows"):
    tests = {}
    deps = defaultdict(set)
    for source, command, args in registration_trace(root, vellum=vellum, platform=platform):
        if not args:
            continue
        name, *args = args
        if command in REGISTRATIONS:
            if command == "add_test" and name == "NAME":
                name, *args = args
            if not name:
                raise ValueError(f"{source}: empty {command} name in Windows profile")
            tests[name] = source
            if command == "pulp_register_tests_all_built":
                tests[args[0]] = source
            if "GROUP" in args:
                deps[name].add(args[args.index("GROUP") + 1])
            if command == "add_test":
                executable = args[args.index("COMMAND") + 1] if "COMMAND" in args else args[0]
                deps[name].add(executable)
        if command == "pulp_test_spawns" and args and args[0] in {"NONE", "NOT_RUN"}:
            continue
        if command in {"target_link_libraries", "add_dependencies", "pulp_test_spawns"}:
            deps[name].update(arg for value in args for arg in value.split(";"))
        if command in {"pulp_add_test_suite", "pulp_add_test_group"} and "LIBRARIES" in args:
            libraries = args[args.index("LIBRARIES") + 1:]
            for item in libraries:
                if re.fullmatch(r"[A-Z][A-Z_]+", item):
                    break
                deps[name].add(item)
        if command == "add_test" or command in REGISTRATIONS - {"catch_discover_tests"} or command in EDGES:
            deps[name].update(re.findall(r'\$<TARGET_FILE:([^>]+)>', " ".join(args)))
    return tests, deps


def target_closure(name, deps):
    closure = set()
    pending = list(deps[name])
    while pending:
        target = pending.pop()
        if target not in closure:
            closure.add(target)
            pending.extend(deps.get(target, ()))
    return closure


def audit(root, platform="windows"):
    if platform not in PLATFORMS:
        raise ValueError(f"unknown platform: {platform}")
    profile = PLATFORMS[platform]
    retired = ledger_entries(root)
    unbuilt, skipped = target_names(root)
    default_tests, _ = graph(root, vellum=False, platform=platform)
    mode_tests, mode_deps = graph(root, vellum=True, platform=platform)
    rows = []
    for name, source in sorted(default_tests.items()):
        blockers = target_closure(name, mode_deps) & (unbuilt | skipped)
        if name in mode_tests and blockers:
            status, evidence = "needs-ledger", ",".join(sorted(blockers))
        elif name in profile.ui:
            status, evidence = "needs-porting", profile.evidence.get(
                name, retired.get(name, [f"{platform}-legacy-host"])[0])
        elif name in retired and name not in mode_tests:
            status, evidence = "already-retired", retired[name][0]
        else:
            status, evidence = "runs-fine", "-"
        rows.append((name, status, source, evidence))
    # A Vellum-only registration can also accidentally run an unbuilt tool.
    for name in sorted(mode_tests.keys() - default_tests.keys()):
        blockers = target_closure(name, mode_deps) & (unbuilt | skipped)
        if blockers:
            rows.append((name, "needs-ledger", mode_tests[name], ",".join(sorted(blockers))))
    return sorted(rows)


def render(rows):
    output = io.StringIO()
    writer = csv.writer(output, delimiter="\t", lineterminator="\n")
    writer.writerow(("test", "classification", "manifest", "reason_or_targets"))
    writer.writerows(rows)
    return output.getvalue()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--platform", required=True, choices=sorted(PLATFORMS))
    parser.add_argument("--check", action="store_true",
                        help="exit 1 when a registration still needs a ledger entry")
    args = parser.parse_args()
    rows = audit(ROOT, args.platform)
    if args.check:
        missing = [name for name, status, _, _ in rows if status == "needs-ledger"]
        if missing:
            parser.exit(1, "Missing retirement entries: " + ", ".join(missing) + "\n")
    else:
        print(render(rows), end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
