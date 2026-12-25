#!/usr/bin/env python3
"""Check file-granular parity between installed Pulp headers and Doxygen."""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

HEADER_SUFFIXES = {".h", ".hpp", ".inc"}
GENERATED_TEMPLATE = "core/runtime/include/pulp/runtime/build_info.hpp.in"
GENERATED_HEADER = "core/runtime/include/pulp/runtime/build_info.hpp"
POLICY = Path("docs/doxygen/installed-public-header-policy.json")
DOXYFILE = Path("docs/doxygen/Doxyfile")
INSTALL_RULES = Path("tools/cmake/PulpInstallRules.cmake")
# The audio-UI widget headers (GraphEditorView) live outside view-core's include
# root so view-core stays audio-free, and install under the same pulp/ prefix.
VIEW_AUDIO_ROOT = "core/view/audio/include"
NATIVE_SURFACE_ROOT = "integrations/pulp-native/include"
PULP_VELLUM_ROOT = "integrations/pulp-vellum/include"
PULP_VELLUM_AUDIO_ROOT = "integrations/pulp-vellum-audio/include"
PULP_VELLUM_COMPONENTS_ROOT = "integrations/pulp-vellum-components/include"
RT_ALLOCATION_PROBE_ROOT = "tools/testing/rt_allocation_probe/include"
GPU_HEALTH_TOOLING_ROOT = "tools/cli/gpu_health/include"
# The quarantined platform hosts install their own public headers from their
# own CMakeLists.txt, outside the install rules.
LEGACY_HOSTS_ROOT = "integrations/legacy-platform-hosts"
# Roots whose headers install only when the integration's target exists, so a
# build configured without the Vellum SDK carries none of them.
OPTIONAL_INTEGRATION_ROOTS = {
    "pulp-vellum": PULP_VELLUM_ROOT,
    "pulp-vellum-audio": PULP_VELLUM_AUDIO_ROOT,
    "pulp-vellum-components": PULP_VELLUM_COMPONENTS_ROOT,
}
# The one header installed from a build-tree path: inspect's rewritten copy of
# pulp/view/script_inspector_bridge.hpp in the in-tree Vellum mode.
KEPT_BRIDGE_SOURCE = "${_pulp_inspect_kept_bridge}"
GPU_TOOLING_DOCUMENTATION_CONTRACTS = {
    Path("tools/cli/gpu_health/include/pulp_tooling/gpu_health/health_result.hpp"): (
        "@namespace pulp::tooling::gpu_health",
        "@par Ownership and lifetime",
        "@par Threading and real-time safety",
        "@par Determinism and units",
        "@par Results, unavailable evidence, and errors",
    ),
    Path("tools/cli/gpu_probe/include/pulp_tooling/gpu_probe/probe_result.hpp"): (
        "@namespace pulp::tooling::gpu_probe",
        "@par Ownership and lifetime",
        "@par Threading and real-time safety",
        "@par Determinism and units",
        "@par Results, unavailable evidence, and errors",
    ),
}
PUBLIC_DOXYGEN_BREADCRUMBS = (
    re.compile(r"\b(?:A2T|A3)\b"),
    re.compile(r"\bplan-defined\b", re.IGNORECASE),
)
PUBLIC_DOXYGEN_STABLE_SEMANTICS_ROOTS = (
    "inspect/include/pulp/inspect/",
    "tools/cli/gpu_health/include/pulp_tooling/gpu_health/",
)


def _reject_symlink_components(root: Path, relative: Path) -> None:
    current = root
    for part in relative.parts:
        current /= part
        if current.is_symlink():
            raise ValueError(f"authority path contains a symlink: {current.relative_to(root)}")


def _headers(root: Path, relative_root: str,
             suffixes: set[str] = HEADER_SUFFIXES,
             doxygen_excludes: bool = False,
             pulp_only: bool = False,
             include_templates: bool = False) -> set[str]:
    relative = Path(relative_root)
    _reject_symlink_components(root, relative)
    directory = root / relative
    if not directory.is_dir():
        raise ValueError(f"authority root does not exist: {relative_root}")
    directory = directory / "pulp" if pulp_only else directory
    if not directory.is_dir():
        raise ValueError(f"authority root has no pulp directory: {relative_root}")
    for path in directory.rglob("*"):
        if path.is_symlink():
            raise ValueError(f"authority root contains a symlink: {path.relative_to(root)}")
    found = {
        path.relative_to(root).as_posix()
        for path in directory.rglob("*")
        if path.is_file() and (path.suffix in suffixes or
        (include_templates and path.name.endswith(".hpp.in"))) and
        (not doxygen_excludes or not ({"src", "detail"} & set(path.parts)))
    }
    return {
        GENERATED_HEADER if path == GENERATED_TEMPLATE else path
        for path in found
    }


def _doxy_assignments(text: str) -> dict[str, str]:
    clean = "\n".join(line.split("#", 1)[0] for line in text.splitlines())
    logical = clean.replace("\\\n", " ")
    directive = re.search(r"(?m)^\s*@(INCLUDE(?:_PATH)?)\b", logical)
    if directive:
        raise ValueError(
            f"Doxyfile has unsupported active @{directive.group(1)} directive"
        )
    assignments: dict[str, str] = {}
    for key, operator, value in re.findall(
        r"(?m)^[ \t]*([A-Z][A-Z0-9_]*)\s*(\+?=)\s*(.*)$", logical
    ):
        if operator != "=":
            raise ValueError(f"Doxyfile has unsupported {key} accumulation")
        if key in assignments:
            raise ValueError(f"Doxyfile has duplicate {key} assignments")
        assignments[key] = value.strip()
    return assignments


def _gpu_tooling_documentation_errors(root: Path) -> list[str]:
    errors: list[str] = []
    for relative, markers in GPU_TOOLING_DOCUMENTATION_CONTRACTS.items():
        path = root / relative
        try:
            text = path.read_text()
        except OSError as error:
            errors.append(f"GPU tooling Doxygen contract is unreadable: {relative}: {error}")
            continue
        for marker in markers:
            if marker not in text:
                errors.append(
                    f"GPU tooling Doxygen contract missing {marker!r}: {relative}"
                )
    return errors


def _public_doxygen_breadcrumb_errors(root: Path, headers: set[str]) -> list[str]:
    errors: list[str] = []
    for relative in sorted(headers):
        if not relative.startswith(PUBLIC_DOXYGEN_STABLE_SEMANTICS_ROOTS):
            continue
        source = GENERATED_TEMPLATE if relative == GENERATED_HEADER else relative
        text = (root / source).read_text()
        comments = "\n".join(
            match.group(0)
            for match in re.finditer(
                r"///[^\n]*|//![^\n]*|/\*\*.*?\*/|/\*!.*?\*/",
                text,
                flags=re.DOTALL,
            )
        )
        for pattern in PUBLIC_DOXYGEN_BREADCRUMBS:
            match = pattern.search(comments)
            if match:
                errors.append(
                    "installed public Doxygen contains a planning breadcrumb "
                    f"{match.group(0)!r}: {relative}"
                )
    return errors


def _doxygen_roots(root: Path) -> list[str]:
    text = (root / DOXYFILE).read_text()
    assignments = _doxy_assignments(text)
    if "INPUT" not in assignments:
        raise ValueError("Doxyfile has no static INPUT assignment")
    if assignments.get("RECURSIVE") != "YES":
        raise ValueError("Doxyfile must set RECURSIVE = YES")
    if set(assignments.get("FILE_PATTERNS", "").split()) != {
        "*.h", "*.hpp", "*.inc", "*.hpp.in"
    }:
        raise ValueError(
            "Doxyfile FILE_PATTERNS must be exactly *.h *.hpp *.inc *.hpp.in"
        )
    if set(assignments.get("EXCLUDE_PATTERNS", "").split()) != {"*/src/*", "*/detail/*"}:
        raise ValueError("Doxyfile EXCLUDE_PATTERNS must be exactly */src/* */detail/*")
    if assignments.get("EXCLUDE", ""):
        raise ValueError("Doxyfile EXCLUDE must be empty; use the reviewed static roots")
    tokens = assignments["INPUT"].split()
    if not tokens or any("$" in token or "*" in token for token in tokens):
        raise ValueError("Doxyfile INPUT must contain only static directory roots")
    roots = []
    for token in tokens:
        candidate = root / "docs/doxygen" / token
        if candidate.is_symlink():
            raise ValueError(f"Doxygen INPUT root is a symlink: {token}")
        resolved = candidate.resolve().relative_to(root.resolve())
        _reject_symlink_components(root, resolved)
        roots.append(resolved.as_posix())
    duplicates = sorted({item for item in roots if roots.count(item) > 1})
    if duplicates:
        raise ValueError("duplicate Doxygen INPUT roots: " + ", ".join(duplicates))
    return roots


def _legacy_host_roots(root: Path) -> list[str]:
    listing = root / LEGACY_HOSTS_ROOT / "CMakeLists.txt"
    if not listing.is_file():
        return []
    text = "\n".join(
        line.split("#", 1)[0] for line in listing.read_text(encoding="utf-8").splitlines()
    )
    loops = re.findall(
        r'''(?x)
        foreach\(_legacy_platform\s+([a-z ]+)\)\s*
        install\(DIRECTORY\s+"\$\{_legacy_hosts\}/\$\{_legacy_platform\}/include/pulp/"\s+
          DESTINATION\s+"\$\{CMAKE_INSTALL_INCLUDEDIR\}/pulp"\s+
          FILES_MATCHING\s+PATTERN\s+"\*\.hpp"\s+PATTERN\s+"\*\.h"\s*\)\s*
        endforeach\(\)
        ''',
        text,
    )
    if len(loops) != 1 or len(re.findall(r"install\s*\(", text)) != 1:
        raise ValueError("legacy platform host header install is not the canonical loop")
    return [f"{LEGACY_HOSTS_ROOT}/{name}/include" for name in loops[0].split()]


def _install_roots(root: Path) -> tuple[list[str], set[str], set[str]]:
    raw_text = (root / INSTALL_RULES).read_text()
    text = "\n".join(line.split("#", 1)[0] for line in raw_text.splitlines())
    includes = re.findall(r"(?i)(?<![A-Za-z0-9_])include\s*\(\s*([^\s)]+)", text)
    if sorted(includes) != ["CMakePackageConfigHelpers", "GNUInstallDirs"]:
        raise ValueError(
            "install rules may include only GNUInstallDirs and CMakePackageConfigHelpers"
        )
    consumers = re.findall(
        r"(?ms)foreach\(subsystem\s+IN\s+LISTS\s+_pulp_sdk_header_subsystems\)(.*?)endforeach\(\)",
        text,
    )
    if len(consumers) != 1:
        raise ValueError("install rules must have exactly one SDK header subsystem consumer")
    consumer = consumers[0]
    canonical_consumer = re.fullmatch(
        r'''(?msx)
        set\(_inc_dir\s+"\$\{CMAKE_CURRENT_SOURCE_DIR\}/core/\$\{subsystem\}/include"\)\s*
        if\(EXISTS\s+"\$\{_inc_dir\}"\)\s*
        install\(DIRECTORY\s+"\$\{_inc_dir\}/pulp/"\s+
          DESTINATION\s+"\$\{CMAKE_INSTALL_INCLUDEDIR\}/pulp"\s+
          FILES_MATCHING\s+PATTERN\s+"\*\.hpp"\s+PATTERN\s+"\*\.h"\s*\)\s*
        endif\(\)
        ''',
        consumer.strip(),
    )
    if canonical_consumer is None:
        raise ValueError("SDK header subsystem consumer is not the canonical install loop")
    if text.count('install(DIRECTORY "${_inc_dir}/pulp/"') != 1:
        raise ValueError("install rules must have one canonical SDK header directory install")
    blocks = re.findall(
        r"(?ms)(?:set\(|list\(APPEND\s+)_pulp_sdk_header_subsystems\s+(.*?)\)", text
    )
    if not blocks:
        raise ValueError("install rules have no static SDK header subsystem authority")
    subsystems: list[str] = []
    for block in blocks:
        block = re.sub(r"#.*", "", block)
        tokens = block.split()
        if any(not re.fullmatch(r"[A-Za-z0-9_-]+", token) for token in tokens):
            raise ValueError("SDK header subsystem authority contains a dynamic construct")
        subsystems.extend(tokens)
    if len(subsystems) != len(set(subsystems)):
        raise ValueError("SDK header subsystem authority contains duplicates")
    install_blocks = re.findall(r"(?ms)install\((?:DIRECTORY|FILES)\s+(.*?)\)", text)
    for block in install_blocks:
        pulp_destination = re.search(
            r'DESTINATION\s+"?\$\{CMAKE_INSTALL_INCLUDEDIR\}/pulp(?:/[^"\s)]*)?"?',
            block,
        )
        tooling_destination = re.search(
            r'DESTINATION\s+"?\$\{CMAKE_INSTALL_INCLUDEDIR\}/pulp_tooling"?',
            block,
        )
        if not pulp_destination and not tooling_destination:
            continue
        source_text = block.split("DESTINATION", 1)[0]
        sources = re.findall(r'"([^"]+)"', source_text)
        if tooling_destination:
            if sources == [
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/cli/gpu_health/include/pulp_tooling/"
            ]:
                continue
            raise ValueError(
                "unsupported independent pulp_tooling public-header install authority"
            )
        if sources == ["${_inc_dir}/pulp/"]:
            continue
        if sources == ["${CMAKE_CURRENT_SOURCE_DIR}/tools/audio/analysis/include/pulp/"]:
            continue
        if sources == [f"${{CMAKE_CURRENT_SOURCE_DIR}}/{VIEW_AUDIO_ROOT}/pulp/"]:
            continue
        if sources == [f"${{CMAKE_CURRENT_SOURCE_DIR}}/{NATIVE_SURFACE_ROOT}/pulp/"]:
            continue
        if sources == [f"${{CMAKE_CURRENT_SOURCE_DIR}}/{PULP_VELLUM_ROOT}/pulp/"]:
            continue
        if sources == [f"${{CMAKE_CURRENT_SOURCE_DIR}}/{PULP_VELLUM_AUDIO_ROOT}/pulp/"]:
            continue
        if sources == [f"${{CMAKE_CURRENT_SOURCE_DIR}}/{PULP_VELLUM_COMPONENTS_ROOT}/pulp/"]:
            continue
        if sources == [f"${{CMAKE_CURRENT_SOURCE_DIR}}/{RT_ALLOCATION_PROBE_ROOT}/pulp/"]:
            continue
        if sources and all(
            source.startswith("${CMAKE_CURRENT_SOURCE_DIR}/inspect/include/pulp/")
            for source in sources
        ):
            continue
        # The in-tree Vellum mode installs inspect's rewritten copy of
        # core/view's script_inspector_bridge.hpp, which core/view's own
        # subsystem entry already documents. Only that exact form is accepted.
        if (sources == [KEPT_BRIDGE_SOURCE]
                and text.count(f'install(FILES "{KEPT_BRIDGE_SOURCE}"') == 1
                and re.fullmatch(r'"[^"]+"\s+DESTINATION\s+"\$\{CMAKE_INSTALL_INCLUDEDIR\}/pulp/view"\s*',
                                 block)):
            continue
        raise ValueError("unsupported independent public-header install authority (possibly dynamic)")
    public_install_sources = set().union(*(set(re.findall(
        r'"\$\{CMAKE_CURRENT_SOURCE_DIR\}/([^"\n]*include/(?:pulp|pulp_tooling)(?:/[^"\n]*)?)"',
        block,
    )) for block in install_blocks))
    for source in public_install_sources:
        if not (source.startswith("inspect/include/pulp/") or
                source == "tools/audio/analysis/include/pulp/" or
                source == f"{VIEW_AUDIO_ROOT}/pulp/" or
                source == f"{NATIVE_SURFACE_ROOT}/pulp/" or
                source == f"{PULP_VELLUM_ROOT}/pulp/" or
                source == f"{PULP_VELLUM_AUDIO_ROOT}/pulp/" or
                source == f"{PULP_VELLUM_COMPONENTS_ROOT}/pulp/" or
                source == f"{RT_ALLOCATION_PROBE_ROOT}/pulp/" or
                source == "tools/cli/gpu_health/include/pulp_tooling/"):
            raise ValueError(f"unsupported independent public-header install authority: {source}")
    roots = [f"core/{name}/include" for name in subsystems]
    if 'tools/audio/analysis/include/pulp/' in text:
        roots.append("tools/audio/analysis/include")
    if f"{VIEW_AUDIO_ROOT}/pulp/" in text:
        roots.append(VIEW_AUDIO_ROOT)
    if f"{NATIVE_SURFACE_ROOT}/pulp/" in text:
        roots.append(NATIVE_SURFACE_ROOT)
    if f"{PULP_VELLUM_ROOT}/pulp/" in text:
        roots.append(PULP_VELLUM_ROOT)
    if f"{PULP_VELLUM_AUDIO_ROOT}/pulp/" in text:
        roots.append(PULP_VELLUM_AUDIO_ROOT)
    if f"{PULP_VELLUM_COMPONENTS_ROOT}/pulp/" in text:
        roots.append(PULP_VELLUM_COMPONENTS_ROOT)
    if f"{RT_ALLOCATION_PROBE_ROOT}/pulp/" in text:
        roots.append(RT_ALLOCATION_PROBE_ROOT)
    if 'tools/cli/gpu_health/include/pulp_tooling/' in text:
        roots.append(GPU_HEALTH_TOOLING_ROOT)
    roots.extend(_legacy_host_roots(root))
    roots.append("inspect/include")

    marker = "elseif(TARGET pulp-inspect-protocol)"
    if marker not in text:
        raise ValueError("inspector-off install authority is missing")
    tail = text.split(marker, 1)[1]
    pattern = r'"\$\{CMAKE_CURRENT_SOURCE_DIR\}/(inspect/include/pulp/inspect/[^"$]+\.(?:h|hpp|inc))"'
    off_allowed = set(re.findall(pattern, tail))
    mandatory_tail = tail.split("if(TARGET", 1)[0]
    off_required = set(re.findall(pattern, mandatory_tail))
    if not off_required:
        raise ValueError("inspector-off header authority is not statically readable")
    return roots, off_required, off_allowed


def check(root: Path, installed_prefix: Path | None = None,
          inspector_mode: str = "on",
          absent_integrations: frozenset[str] = frozenset()) -> list[str]:
    errors: list[str] = []
    try:
        policy = json.loads((root / POLICY).read_text())
        if set(policy) != {"schema_version", "documented_source_only"} or policy["schema_version"] != 1:
            raise ValueError("policy must have exactly schema_version=1 and documented_source_only")
        exceptions = policy["documented_source_only"]
        if not isinstance(exceptions, list) or len(exceptions) != len(set(exceptions)) or not all(
            isinstance(item, str) for item in exceptions
        ):
            raise ValueError("documented_source_only must be a unique string list")
        doxy_roots = _doxygen_roots(root)
        install_roots, inspector_off_required, inspector_off_allowed = _install_roots(root)
        documented = set().union(*(
            _headers(root, item, doxygen_excludes=True, include_templates=True)
            for item in doxy_roots
        ))
        installed_by_root = {
            item: _headers(
                root, item,
                HEADER_SUFFIXES if item == "inspect/include" else {".h", ".hpp"},
                pulp_only=item != GPU_HEALTH_TOOLING_ROOT,
            )
            for item in install_roots
        }
        installed_on = set().union(*installed_by_root.values())
        if (root / GENERATED_TEMPLATE).is_file():
            generated_cmake = (root / "core/runtime/CMakeLists.txt").read_text()
            if "build_info.hpp.in" not in generated_cmake or "pulp/runtime/build_info.hpp" not in generated_cmake:
                raise ValueError("generated build_info header authority is not statically readable")
            installed_on.add(GENERATED_HEADER)
        tooling_documentation_errors = _gpu_tooling_documentation_errors(root)
    except (OSError, json.JSONDecodeError, ValueError) as error:
        return [str(error)]

    errors.extend(tooling_documentation_errors)
    errors.extend(_public_doxygen_breadcrumb_errors(root, installed_on))
    exception_set = set(exceptions)
    for path in sorted(exception_set):
        if path not in documented:
            errors.append(f"stale documented_source_only exception (not documented): {path}")
        if path in installed_on:
            errors.append(f"stale documented_source_only exception (now installed): {path}")
    installed_documentable = {
        path for path in installed_on
        if not ({"src", "detail"} & set(Path(path).parts))
    }
    for path in sorted(installed_documentable - documented):
        errors.append(f"installed public header missing from Doxygen: {path}")
    for path in sorted(documented - installed_documentable - exception_set):
        errors.append(f"Doxygen public header is not installed: {path}")
    if not inspector_off_allowed <= installed_on:
        errors.append("inspector-off authority contains headers absent from inspector-on authority")

    if installed_prefix is not None:
        include = installed_prefix / "include"
        if installed_prefix.is_symlink():
            errors.append(f"installed prefix root is a symlink: {installed_prefix}")
            return errors
        try:
            _reject_symlink_components(installed_prefix, Path("include"))
        except ValueError as error:
            errors.append(f"installed prefix contains a symlink component: {error}")
            return errors
        namespace_roots = [include / "pulp", include / "pulp_tooling"]
        for namespace_root in namespace_roots:
            relative = namespace_root.relative_to(installed_prefix)
            try:
                _reject_symlink_components(installed_prefix, relative)
            except ValueError as error:
                errors.append(f"installed prefix contains a symlink component: {error}")
                return errors
        missing_namespaces = [
            path.relative_to(installed_prefix).as_posix()
            for path in namespace_roots
            if not path.is_dir()
        ]
        symlinks = [
            path
            for namespace_root in namespace_roots
            if namespace_root.is_dir()
            for path in namespace_root.rglob("*")
            if path.is_symlink()
        ]
        if symlinks:
            errors.append(f"installed prefix contains a symlink: {symlinks[0]}")
            return errors
        if missing_namespaces:
            for path in missing_namespaces:
                errors.append(
                    f"installed prefix has no {path} directory: {installed_prefix}"
                )
        else:
            live = {
                path.relative_to(include).as_posix()
                for namespace_root in namespace_roots
                for path in namespace_root.rglob("*")
                if path.is_file() and path.suffix in HEADER_SUFFIXES
            }
            selected = set(installed_on)
            for name in absent_integrations:
                selected -= installed_by_root.get(OPTIONAL_INTEGRATION_ROOTS[name], set())
            if inspector_mode == "off":
                selected -= installed_by_root["inspect/include"]
                required = set(selected) | inspector_off_required
                selected |= inspector_off_allowed
            else:
                required = set(selected)
            authority = set()
            for path in selected:
                if "/include/pulp/" in path:
                    authority.add("pulp/" + path.split("/include/pulp/", 1)[1])
                elif "/include/pulp_tooling/" in path:
                    authority.add(
                        "pulp_tooling/" + path.split("/include/pulp_tooling/", 1)[1]
                    )
            for path in sorted(live - authority):
                errors.append(f"installed prefix contains unsupported public header: {path}")
            required_authority = set()
            for path in required:
                if "/include/pulp/" in path:
                    required_authority.add(
                        "pulp/" + path.split("/include/pulp/", 1)[1]
                    )
                elif "/include/pulp_tooling/" in path:
                    required_authority.add(
                        "pulp_tooling/" + path.split("/include/pulp_tooling/", 1)[1]
                    )
            for path in sorted(required_authority - live):
                errors.append(f"installed prefix is missing authority header: {path}")
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--installed-prefix", type=Path)
    parser.add_argument("--inspector-mode", choices=("on", "off"), default="on")
    parser.add_argument("--absent-integration", action="append", default=[],
                        choices=sorted(OPTIONAL_INTEGRATION_ROOTS),
                        help="integration the installed build left out; its headers "
                             "must then be absent from the prefix")
    parser.add_argument("--check", action="store_true",
                        help="compatibility no-op; checking is always performed")
    args = parser.parse_args(argv)
    errors = check(args.repo_root.resolve(), args.installed_prefix, args.inspector_mode,
                   frozenset(args.absent_integration))
    if errors:
        print("doxygen installed-header parity: FAILED", file=sys.stderr)
        for error in errors:
            print(f"- {error}", file=sys.stderr)
        return 1
    print("doxygen installed-header parity: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
