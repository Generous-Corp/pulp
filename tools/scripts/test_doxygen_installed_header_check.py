#!/usr/bin/env python3
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import doxygen_installed_header_check as checker  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def write(path: Path, text: str = "// header\n") -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def tooling_contract(namespace: str) -> str:
    return f"""/**
 * @namespace {namespace}
 * @par Ownership and lifetime
 * Contract fixture.
 * @par Threading and real-time safety
 * Contract fixture.
 * @par Determinism and units
 * Contract fixture.
 * @par Results, unavailable evidence, and errors
 * Contract fixture.
 */
"""


def fixture(root: Path) -> None:
    write(root / "core/a/include/pulp/a/a.hpp")
    write(root / "core/a/include/pulp/a/detail/support.hpp")
    write(root / "core/a/include/pulp/a/src/internal.hpp")
    write(root / "core/runtime/include/pulp/runtime/build_info.hpp.in")
    write(root / "core/runtime/CMakeLists.txt",
          "build_info.hpp.in -> pulp/runtime/build_info.hpp\n")
    write(root / "inspect/include/pulp/inspect/protocol.hpp")
    write(root / "inspect/include/pulp/inspect/full_only.hpp")
    write(root / "inspect/include/pulp/inspect/methods.inc")
    write(
        root / "tools/cli/gpu_health/include/pulp_tooling/gpu_health/health_result.hpp",
        tooling_contract("pulp::tooling::gpu_health"),
    )
    write(root / "tools/cli/gpu_health/include/pulp_tooling/gpu_health/health_read_result.hpp")
    write(
        root / "tools/cli/gpu_probe/include/pulp_tooling/gpu_probe/probe_result.hpp",
        tooling_contract("pulp::tooling::gpu_probe"),
    )
    write(root / "tools/cli/gpu_probe/include/pulp_tooling/gpu_probe/recipes.hpp")
    for name in ("arranger_view.hpp", "piano_roll_view.hpp"):
        write(root / f"core/timeline_view/include/pulp/timeline_view/{name}")
    write(root / "core/timeline_view/include/pulp/timeline_view/detail/internal.hpp")
    write(root / "core/timeline_view/include/pulp/timeline_view/src/internal.hpp")
    write(root / "docs/doxygen/Doxyfile", """INPUT = ../../core/a/include \\
        ../../inspect/include \\
        ../../tools/cli/gpu_health/include \\
        ../../tools/cli/gpu_probe/include \\
        ../../core/runtime/include \\
        ../../core/timeline_view/include
RECURSIVE = YES
FILE_PATTERNS = *.hpp *.h *.inc *.hpp.in
EXCLUDE_PATTERNS = */src/* */detail/*
""")
    write(root / "tools/cmake/PulpInstallRules.cmake", """include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
set(_pulp_sdk_header_subsystems a runtime)
foreach(subsystem IN LISTS _pulp_sdk_header_subsystems)
  set(_inc_dir "${CMAKE_CURRENT_SOURCE_DIR}/core/${subsystem}/include")
  if(EXISTS "${_inc_dir}")
    install(DIRECTORY "${_inc_dir}/pulp/"
      DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
      FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
  endif()
endforeach()
install(DIRECTORY
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/cli/gpu_health/include/pulp_tooling/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp_tooling"
  FILES_MATCHING PATTERN "*.hpp")
elseif(TARGET pulp-inspect-protocol)
  install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/protocol.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/inspect/methods.inc")
""")
    write(root / checker.POLICY, json.dumps({
        "schema_version": 1,
        "documented_source_only": [
            "core/timeline_view/include/pulp/timeline_view/arranger_view.hpp",
            "core/timeline_view/include/pulp/timeline_view/piano_roll_view.hpp",
            "tools/cli/gpu_probe/include/pulp_tooling/gpu_probe/probe_result.hpp",
            "tools/cli/gpu_probe/include/pulp_tooling/gpu_probe/recipes.hpp",
        ],
    }))


def integration_and_legacy_cases() -> None:
    integrations = {
        "pulp-vellum": "vellum",
        "pulp-vellum-audio": "vellum_audio",
        "pulp-vellum-components": "vellum_components",
    }
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        fixture(root)
        rules = root / checker.INSTALL_RULES
        doxy = root / checker.DOXYFILE
        for name, namespace in integrations.items():
            include = checker.OPTIONAL_INTEGRATION_ROOTS[name]
            write(root / include / f"pulp/{namespace}/bridge.hpp")
            rules.write_text(rules.read_text(encoding="utf-8") + (
                f'install(DIRECTORY "${{CMAKE_CURRENT_SOURCE_DIR}}/{include}/pulp/"\n'
                '  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"\n'
                '  FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")\n'
            ), encoding="utf-8")
            doxy.write_text(doxy.read_text(encoding="utf-8").replace(
                "INPUT = ", f"INPUT = ../../{include} "
            ), encoding="utf-8")
        legacy = root / checker.LEGACY_HOSTS_ROOT
        write(legacy / "CMakeLists.txt", """foreach(_legacy_platform win)
    install(DIRECTORY "${_legacy_hosts}/${_legacy_platform}/include/pulp/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
        FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
endforeach()
""")
        write(legacy / "win/include/pulp/view/host.hpp")
        require(any("missing from Doxygen" in item and "host.hpp" in item
                    for item in checker.check(root)),
                "legacy host header outside Doxygen escaped")
        doxy.write_text(doxy.read_text(encoding="utf-8").replace(
            "INPUT = ", f"INPUT = ../../{checker.LEGACY_HOSTS_ROOT}/win/include "
        ), encoding="utf-8")
        require(not checker.check(root), "integration and legacy fixture must pass")

        prefix = root / "prefix"
        for relative in (
            "pulp/a/a.hpp", "pulp/a/detail/support.hpp", "pulp/a/src/internal.hpp",
            "pulp/runtime/build_info.hpp", "pulp/inspect/protocol.hpp",
            "pulp/inspect/full_only.hpp", "pulp/inspect/methods.inc",
            "pulp_tooling/gpu_health/health_result.hpp",
            "pulp_tooling/gpu_health/health_read_result.hpp",
            "pulp/view/host.hpp",
        ):
            write(prefix / "include" / relative)
        every = frozenset(integrations)
        require(not checker.check(root, prefix, "on", every),
                "a build without the integrations must not require their headers")
        require(any("missing authority header" in item and "vellum/bridge.hpp" in item
                    for item in checker.check(root, prefix, "on")),
                "a build with the integrations accepted a missing header")
        for name, namespace in integrations.items():
            header = prefix / f"include/pulp/{namespace}/bridge.hpp"
            write(header)
            require(any("unsupported public header" in item
                        for item in checker.check(root, prefix, "on", every)),
                    f"header of the absent {name} escaped")
            require(not checker.check(root, prefix, "on", every - {name}),
                    f"{name} present alone was rejected")
            header.unlink()
            require(any("missing authority header" in item
                        for item in checker.check(root, prefix, "on", every - {name})),
                    f"missing {name} header escaped")

        cli = subprocess.run(
            [sys.executable, str(Path(checker.__file__)), "--repo-root", str(root),
             "--installed-prefix", str(prefix)]
            + [arg for name in integrations for arg in ("--absent-integration", name)],
            text=True, encoding="utf-8", capture_output=True, check=False,
        )
        require(cli.returncode == 0, f"--absent-integration CLI failed: {cli.stderr}")

        (prefix / "include/pulp/view/host.hpp").unlink()
        require(any("missing authority header" in item and "view/host.hpp" in item
                    for item in checker.check(root, prefix, "on", every)),
                "missing legacy host header escaped")

        listing = legacy / "CMakeLists.txt"
        listing.write_text(listing.read_text(encoding="utf-8").replace('PATTERN "*.h")', 'PATTERN "*.inl")'), encoding="utf-8")
        require(any("canonical loop" in item for item in checker.check(root)),
                "unrecognised legacy header install escaped")


def main() -> int:
    integration_and_legacy_cases()
    require(not checker.check(ROOT), "live repository parity must pass")

    def mutated(change):
        temporary = tempfile.TemporaryDirectory()
        root = Path(temporary.name)
        fixture(root)
        change(root)
        return temporary, root, checker.check(root)

    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        fixture(root)
        require(not checker.check(root), "positive fixture must pass")
        contract = (
            root
            / "tools/cli/gpu_probe/include/pulp_tooling/gpu_probe/probe_result.hpp"
        )
        contract.write_text(
            contract.read_text().replace(
                "@par Threading and real-time safety",
                "@par Threading",
            )
        )
        require(
            any("Threading and real-time safety" in item for item in checker.check(root)),
            "missing GPU tooling Doxygen content escaped",
        )
        for breadcrumb in ("A2T trace", "A3 acceptance", "plan-defined verifier"):
            fixture(root)
            public_header = root / "inspect/include/pulp/inspect/protocol.hpp"
            public_header.write_text(f"/// {breadcrumb}\n")
            require(
                any("planning breadcrumb" in item for item in checker.check(root)),
                f"installed public Doxygen breadcrumb escaped: {breadcrumb}",
            )
        fixture(root)
        public_header = root / "inspect/include/pulp/inspect/protocol.hpp"
        public_header.write_text("// A3 is an internal implementation token.\n")
        require(
            not checker.check(root),
            "ordinary non-Doxygen implementation comment was treated as public API",
        )
        fixture(root)
        cli = subprocess.run(
            [sys.executable, str(Path(checker.__file__)), "--repo-root", str(root), "--check"],
            text=True, capture_output=True, check=False,
        )
        require(cli.returncode == 0 and "parity: OK" in cli.stdout,
                f"--check compatibility CLI failed: {cli.stdout}{cli.stderr}")
        cli_bad = subprocess.run(
            [sys.executable, str(Path(checker.__file__)), "--repo-root",
             str(root / "missing"), "--check"],
            text=True, capture_output=True, check=False,
        )
        require(cli_bad.returncode == 1 and "parity: FAILED" in cli_bad.stderr,
                "--check compatibility CLI did not preserve failing exit status")

        doxy = root / checker.DOXYFILE
        original = doxy.read_text()
        doxy.write_text(original.replace("../../core/a/include \\\n", ""))
        require(any("missing from Doxygen" in item for item in checker.check(root)),
                "missing Doxygen root escaped")
        doxy.write_text(original.replace(
            "        ../../tools/cli/gpu_health/include \\\n", ""
        ))
        require(any("health_read_result.hpp" in item and "missing from Doxygen" in item
                    for item in checker.check(root)),
                "missing GPU health tooling Doxygen root escaped")
        doxy.write_text(original + "INPUT = ../../core/a/include\n")
        require(checker.check(root), "dynamic/duplicate Doxygen authority escaped")
        doxy.write_text(original)

        doxy.write_text(original + "INPUT += ../../core/a/include\n")
        require(any("unsupported INPUT accumulation" in item for item in checker.check(root)),
                "Doxygen INPUT accumulation escaped")
        doxy.write_text(original + "  INPUT += ../../core/a/include\n")
        require(any("unsupported INPUT accumulation" in item for item in checker.check(root)),
                "indented Doxygen INPUT accumulation escaped")
        doxy.write_text(original + "EXCLUDE = ../../core/a/include/pulp/a/a.hpp\n")
        require(any("EXCLUDE must be empty" in item for item in checker.check(root)),
                "nonempty Doxygen EXCLUDE escaped")
        doxy.write_text(original + "@INCLUDE = hidden.conf\n")
        require(any("unsupported active @INCLUDE directive" in item
                    for item in checker.check(root)),
                "active Doxygen @INCLUDE escaped")
        doxy.write_text(original + "@INCLUDE_PATH = ../../hidden\n")
        require(any("unsupported active @INCLUDE_PATH directive" in item
                    for item in checker.check(root)),
                "active Doxygen @INCLUDE_PATH escaped")
        doxy.write_text(original)

        policy = json.loads((root / checker.POLICY).read_text())
        policy["documented_source_only"].append("core/a/include/pulp/a/a.hpp")
        (root / checker.POLICY).write_text(json.dumps(policy))
        require(any("now installed" in item for item in checker.check(root)),
                "stale exception escaped")
        fixture(root)

        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text().replace(" a runtime)", " ${DYNAMIC})"))
        require(any("dynamic construct" in item for item in checker.check(root)),
                "dynamic CMake authority escaped")
        fixture(root)

        prefix = root / "prefix"
        write(prefix / "include/pulp/a/a.hpp")
        write(prefix / "include/pulp/a/detail/support.hpp")
        write(prefix / "include/pulp/a/src/internal.hpp")
        write(prefix / "include/pulp/runtime/build_info.hpp")
        write(prefix / "include/pulp/inspect/protocol.hpp")
        write(prefix / "include/pulp/inspect/methods.inc")
        write(prefix / "include/pulp_tooling/gpu_health/health_result.hpp")
        write(prefix / "include/pulp_tooling/gpu_health/health_read_result.hpp")
        require(not checker.check(root, prefix, "off"),
                "matching inspector-off installed prefix failed")
        write(prefix / "include/pulp/inspect/full_only.hpp")
        require(not checker.check(root, prefix, "on"),
                "matching inspector-on installed prefix failed")
        detail = prefix / "include/pulp/a/detail/support.hpp"
        detail.unlink()
        require(any("detail/support.hpp" in item for item in checker.check(root, prefix, "on")),
                "missing installed detail header escaped live proof")
        write(detail)
        write(prefix / "include/pulp/a/rogue.hpp")
        require(any("unsupported public header" in item for item in checker.check(root, prefix, "on")),
                "unexpected installed header escaped")
        (prefix / "include/pulp/a/rogue.hpp").unlink()
        tooling = prefix / "include/pulp_tooling/gpu_health/health_read_result.hpp"
        tooling.unlink()
        require(any("health_read_result.hpp" in item for item in checker.check(root, prefix, "on")),
                "missing installed pulp_tooling header escaped")
        write(tooling)
        write(prefix / "include/pulp_tooling/gpu_health/rogue.hpp")
        require(any("unsupported public header" in item and "rogue.hpp" in item
                    for item in checker.check(root, prefix, "on")),
                "unexpected installed pulp_tooling header escaped")
        (prefix / "include/pulp_tooling/gpu_health/rogue.hpp").unlink()
        (prefix / "include/pulp/a/a.hpp").unlink()
        require(any("missing authority header" in item for item in checker.check(root, prefix, "on")),
                "missing installed header escaped")

        fixture(root)
        prefix = root / "prefix-symlink"
        write(prefix / "include/pulp/a/a.hpp")
        (prefix / "include/pulp/a/link.hpp").symlink_to("a.hpp")
        require(any("installed prefix contains a symlink" in item
                    for item in checker.check(root, prefix, "on")),
                "installed-prefix file symlink escaped")
        (prefix / "include/pulp/a/link.hpp").unlink()
        (prefix / "include/pulp/a/broken.hpp").symlink_to("../../../../outside.hpp")
        require(any("installed prefix contains a symlink" in item
                    for item in checker.check(root, prefix, "on")),
                "broken/out-of-prefix installed symlink escaped")

        actual_prefix = root / "actual-prefix"
        write(actual_prefix / "include/pulp/a/a.hpp")
        linked_prefix = root / "linked-prefix"
        linked_prefix.symlink_to(actual_prefix, target_is_directory=True)
        require(any("installed prefix root is a symlink" in item
                    for item in checker.check(root, linked_prefix, "on")),
                "symlinked installed-prefix root escaped")

        component_prefix = root / "component-prefix"
        outside_include = root / "outside-include"
        write(outside_include / "pulp/a/a.hpp")
        component_prefix.mkdir()
        (component_prefix / "include").symlink_to(
            outside_include, target_is_directory=True
        )
        require(any("installed prefix contains a symlink component" in item
                    for item in checker.check(root, component_prefix, "on")),
                "out-of-prefix symlinked include component escaped")

    doxy_mutations = [
        ("RECURSIVE = YES", "RECURSIVE = NO", "RECURSIVE"),
        ("*.hpp *.h *.inc *.hpp.in", "*.hpp *.inc *.hpp.in", "FILE_PATTERNS"),
        ("*.hpp *.h *.inc *.hpp.in", "*.h *.inc *.hpp.in", "FILE_PATTERNS"),
        ("*.hpp *.h *.inc *.hpp.in", "*.hpp *.h *.inc", "FILE_PATTERNS"),
        ("*/src/* */detail/*", "*/src/* */detail/* */internal/*", "EXCLUDE_PATTERNS"),
        ("../../core/a/include", "../../../outside", "not in the subpath"),
        ("../../core/a/include", "../../core/missing/include", "does not exist"),
    ]
    for old, new, expected in doxy_mutations:
        temporary, root, errors = mutated(
            lambda root, old=old, new=new: (root / checker.DOXYFILE).write_text(
                (root / checker.DOXYFILE).read_text().replace(old, new)
            )
        )
        require(any(expected in item for item in errors), f"Doxygen mutation escaped: {new}")
        temporary.cleanup()

    temporary, root, errors = mutated(
        lambda root: (root / checker.DOXYFILE).write_text(
            (root / checker.DOXYFILE).read_text().replace(
                "../../inspect/include", "../../inspect/include ../../core/a/include"
            )
        )
    )
    require(any("duplicate Doxygen INPUT roots" in item for item in errors),
            "duplicate Doxygen root escaped")
    temporary.cleanup()

    def comment_noise(root: Path) -> None:
        doxy = root / checker.DOXYFILE
        doxy.write_text("# INPUT = ../../../escape\n" + doxy.read_text())
        rules = root / checker.INSTALL_RULES
        rules.write_text("# list(APPEND _pulp_sdk_header_subsystems ${DYNAMIC})\n" + rules.read_text())

    temporary, root, errors = mutated(comment_noise)
    require(not errors, f"commented syntax changed authority: {errors}")
    temporary.cleanup()

    def add_installed_root(root: Path) -> None:
        write(root / "core/b/include/pulp/b/b.hpp")
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text().replace(
            "set(_pulp_sdk_header_subsystems a runtime)",
            "set(_pulp_sdk_header_subsystems a runtime b)",
        ))

    temporary, root, errors = mutated(add_installed_root)
    require(any("missing from Doxygen" in item for item in errors),
            "new installed root absent from Doxygen escaped")
    temporary.cleanup()

    def replace_consumer(root: Path) -> None:
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text().replace(
            'install(DIRECTORY "${_inc_dir}/pulp/"',
            'message(STATUS "${_inc_dir}/pulp/") #',
        ))

    temporary, root, errors = mutated(replace_consumer)
    require(any("canonical install loop" in item for item in errors),
            "missing canonical SDK subsystem consumer escaped")
    temporary.cleanup()

    def disable_consumer_guard(root: Path) -> None:
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text().replace(
            'if(EXISTS "${_inc_dir}")', "if(FALSE)",
        ))

    temporary, root, errors = mutated(disable_consumer_guard)
    require(any("canonical install loop" in item for item in errors),
            "disabled SDK subsystem consumer guard escaped")
    temporary.cleanup()

    def wrap_consumer_in_disabled_guard(root: Path) -> None:
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text().replace(
            "foreach(subsystem IN LISTS _pulp_sdk_header_subsystems)\n",
            "foreach(subsystem IN LISTS _pulp_sdk_header_subsystems)\n  if(FALSE)\n",
        ).replace(
            "endforeach()\n",
            "  endif()\nendforeach()\n",
            1,
        ))

    temporary, root, errors = mutated(wrap_consumer_in_disabled_guard)
    require(any("canonical install loop" in item for item in errors),
            "outer disabled SDK subsystem consumer guard escaped")
    temporary.cleanup()

    def add_independent_install(root: Path) -> None:
        write(root / "core/b/include/pulp/b/b.hpp")
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text() + '''
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/core/b/include/pulp/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
  FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
''')

    temporary, root, errors = mutated(add_independent_install)
    require(any("unsupported independent public-header install authority" in item
                for item in errors),
            "independent Pulp public-header install escaped")
    temporary.cleanup()

    def redirect_tooling_install(root: Path) -> None:
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text().replace(
            "tools/cli/gpu_health/include/pulp_tooling/",
            "tools/cli/other/include/pulp_tooling/",
        ))

    temporary, root, errors = mutated(redirect_tooling_install)
    require(any("pulp_tooling public-header install authority" in item for item in errors),
            "redirected pulp_tooling install authority escaped")
    temporary.cleanup()

    def add_variable_install(root: Path) -> None:
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text() + '''
install(DIRECTORY "${_extra_public_root}/pulp/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp"
  FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h")
''')

    temporary, root, errors = mutated(add_variable_install)
    require(any("unsupported independent public-header install authority" in item
                for item in errors),
            "variable-based public-header install escaped")
    temporary.cleanup()

    def add_kept_bridge_install(root: Path) -> None:
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text(encoding="utf-8") + (
            '\ninstall(FILES "${_pulp_inspect_kept_bridge}"\n'
            '  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/view")\n'), encoding="utf-8")

    temporary, root, errors = mutated(add_kept_bridge_install)
    require(not any("unsupported independent public-header install authority" in item
                for item in errors), "the kept bridge header install was refused")
    temporary.cleanup()

    def redirect_kept_bridge_install(root: Path) -> None:
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text(encoding="utf-8") + (
            '\ninstall(FILES "${_pulp_inspect_kept_bridge}"\n'
            '  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/format")\n'), encoding="utf-8")

    temporary, root, errors = mutated(redirect_kept_bridge_install)
    require(any("unsupported independent public-header install authority" in item
                for item in errors), "the kept bridge header installed elsewhere escaped")
    temporary.cleanup()

    def add_other_variable_file_install(root: Path) -> None:
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text(encoding="utf-8") + (
            '\ninstall(FILES "${_some_other_header}"\n'
            '  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pulp/view")\n'), encoding="utf-8")

    temporary, root, errors = mutated(add_other_variable_file_install)
    require(any("unsupported independent public-header install authority" in item
                for item in errors), "another variable header install escaped")
    temporary.cleanup()

    def add_local_include(root: Path) -> None:
        rules = root / checker.INSTALL_RULES
        rules.write_text(rules.read_text() + "\ninclude(extra-public.cmake)\n")

    temporary, root, errors = mutated(add_local_include)
    require(any("may include only" in item for item in errors),
            "local CMake include authority escaped")
    temporary.cleanup()

    temporary, root, errors = mutated(
        lambda root: write(root / "core/a/include/foreign.hpp")
    )
    require(any("Doxygen public header is not installed" in item and "foreign.hpp" in item
                for item in errors),
            "foreign header beneath an installed include root escaped")
    temporary.cleanup()

    def source_symlink(root: Path) -> None:
        (root / "core/a/include/pulp/a/link.hpp").symlink_to("a.hpp")

    temporary, root, errors = mutated(source_symlink)
    require(any("authority root contains a symlink" in item for item in errors),
            "source file symlink escaped")
    temporary.cleanup()

    def broken_source_symlink(root: Path) -> None:
        (root / "core/a/include/pulp/a/broken.hpp").symlink_to("../../outside.hpp")

    temporary, root, errors = mutated(broken_source_symlink)
    require(any("authority root contains a symlink" in item for item in errors),
            "broken/out-of-root source symlink escaped")
    temporary.cleanup()

    def add_doxygen_only(root: Path) -> None:
        write(root / "core/b/include/pulp/b/b.hpp")
        doxy = root / checker.DOXYFILE
        doxy.write_text(doxy.read_text().replace(
            "../../inspect/include", "../../inspect/include ../../core/b/include"
        ))

    temporary, root, errors = mutated(add_doxygen_only)
    require(any("not installed" in item for item in errors),
            "Doxygen-only header without exception escaped")
    temporary.cleanup()

    def stale_missing_exception(root: Path) -> None:
        policy = json.loads((root / checker.POLICY).read_text())
        policy["documented_source_only"].append("core/missing/include/pulp/missing.hpp")
        (root / checker.POLICY).write_text(json.dumps(policy))

    temporary, root, errors = mutated(stale_missing_exception)
    require(any("not documented" in item for item in errors),
            "nonexistent exception escaped")
    temporary.cleanup()

    def new_headers(root: Path) -> None:
        write(root / "core/a/include/pulp/a/new.hpp")
        write(root / "inspect/include/pulp/inspect/new.inc")

    temporary, root, errors = mutated(new_headers)
    require(not errors, f"recursive new installed headers were not covered: {errors}")
    temporary.cleanup()

    print("doxygen installed-header parity selftest: OK (45 controls)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
