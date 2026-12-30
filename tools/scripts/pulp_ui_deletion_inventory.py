#!/usr/bin/env python3
"""Regenerate the static Pulp UI deletion inventory from a Git checkout.

Nothing here is checked in. The inventory and its summary depend on every
consumer of the UI subsystems, so a committed copy would change in nearly every
UI pull request and conflict whenever main moved. Generate either view on
demand from the tree you are looking at:

    python3 tools/scripts/pulp_ui_deletion_inventory.py            # full inventory
    python3 tools/scripts/pulp_ui_deletion_inventory.py --summary  # counts + digest
    python3 tools/scripts/pulp_ui_deletion_inventory.py --census  # cutover references
    python3 tools/scripts/pulp_ui_deletion_inventory.py --check-zero  # fail on remaining references
    python3 tools/scripts/pulp_ui_deletion_inventory.py --check-canvas-removal
    python3 tools/scripts/pulp_ui_deletion_inventory.py --check-view-removal [core/view/path]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import posixpath
import re
import subprocess
import sys
import textwrap
from collections import Counter, defaultdict
from pathlib import Path, PurePosixPath

from changed_surface_inventory import _CMakeSyntaxError, _cmake_commands
from pulp_ui_render_boundary import RENDER_2D, RENDER_HOLD, RenderBoundary
from core_ui_ownership import (
    DATA_PATH, PIN_PATH, ROOTS, STAYS, OwnershipError, ownership, repository_file,
)
from pulp_ui_removal import VIEW, ViewPacket, platform_blockers, verified_exports

ROOT = Path(__file__).resolve().parents[2]
COMMAND = "python3 tools/scripts/pulp_ui_deletion_inventory.py"
ORIGINAL_SUBSYSTEMS = (
    "core/canvas", "core/render", "core/view", "core/view/js",
    "core/timeline_view", "tools/import-design", "tools/design-ab", "tools/design",
)
# Whole-subsystem boundaries with a dedicated target or tool entry point.
SCOPED_PATHS = {
    "core/timeline_editor": ("kept_in_pulp", "The editor kernel links timeline and timebase. Its floor excludes view and canvas."),
    "core/timeline_agent_view": ("kept_in_pulp", "The timeline CLI uses this projection over timeline and runtime."),
    "core/native-components": ("kept_in_pulp", "The host and format targets use the native component ABI."),
    "core/editor_bridge": ("kept_in_pulp", "The dispatch core links runtime. View attachments live in view-tooling."),
    "core/authoring_capsule": ("kept_in_pulp", "The capsule target links runtime and audio for canonical PCM."),
    "core/scene": ("blocks_deletion", "The scene library and glTF tools share the pending renderer3d boundary."),
    "tools/scene3d": ("blocks_deletion", "The scene3d tools share the pending renderer3d boundary."),
    "inspect": ("unclassified", "Inspect shares files across its UI and headless targets."),
    "integrations/pulp-native": ("blocks_deletion", "The native surface and input target has platform users, including X11."),
    "apple": ("unclassified", "The Swift package compiles UI and audio bindings together."),
    "tools/figma-plugin": ("moves_to_vellum", "The Figma plugin exports UI design inputs."),
    "tools/figma-import": ("moves_to_vellum", "The Figma capture helpers prepare design inputs."),
    "packages/pulp-import-ir": ("moves_to_vellum", "The import IR package defines the UI design input contract."),
    "tools/import-validation": ("moves_to_vellum", "The import validators check design and rendering output."),
    "tools/ui-build": ("moves_to_vellum", "The UI build package bundles and lints editor assets."),
    "tools/harness/visual": ("moves_to_vellum", "The visual harness compares Skia and Vellum rendering output."),
    "examples": ("becomes_forwarder", "Editor examples must use Vellum while preserving their processor code."),
    "integrations/legacy-platform-hosts": ("deleted_with_it", "Remove each legacy host after its platform cutover."),
    "integrations/pulp-vellum": ("kept_in_pulp", "The bridge links the Vellum SDK into Pulp."),
}
SUBSYSTEMS = ORIGINAL_SUBSYSTEMS + tuple(SCOPED_PATHS)
# Exact link inputs and prefixes of imported target namespaces.
DEPENDENCIES = {
    "Skia": ("skia::skia",),
    "Skia-bundled ICU": ("skia::skia",),
    "Skia-bundled Dawn": ("skia::dawn",),
    "V8": ("v8::v8",),
    "QuickJS": (),
    "Yoga": ("yogacore", "Pulp::yogacore"),
    "SheenBidi": ("SheenBidi::SheenBidi",),
    "msdfgen": ("msdfgen", "msdfgen::"),
    "nanosvg": (),
    "Brotli": ("brotlidec", "brotlicommon"),
    "WOFF2": ("woff2dec", "woff2common"),
    "fonts": ("pulp-bundled-fonts",),
    "SDL3": ("SDL3::SDL3", "SDL3::SDL3-static", "Pulp::sdl3-static"),
    "React": (),
    "react-reconciler": (),
    "Babel": (),
    "esbuild": (),
    "css-tree": (),
    "TypeScript": (),
    "Remotion": (),
    "three.js": (),
    "DRACO": ("draco::draco", "draco"),
    "fastgltf": ("fastgltf::fastgltf",),
    "KTX2 decoder": (),
    "wgpu-native": ("webgpu", "Pulp::webgpu"),
    "WebGPU-distribution": ("webgpu", "Pulp::webgpu"),
    "vellum-sdk": ("Vellum::",),
    "vellum-gpu-runtime": ("VellumGpuRuntime::",),
    "vellum-rmlui-sdk": ("VellumRmlUi::",),
}
JS_PACKAGES = {
    "React": "react", "react-reconciler": "react-reconciler", "Babel": "@babel/",
    "esbuild": "esbuild", "css-tree": "css-tree", "TypeScript": "typescript",
    "Remotion": "remotion", "three.js": "three",
}
COMPILED_INPUTS = {
    "Brotli": "${PULP_BROTLI_SOURCE_DIR}/", "WOFF2": "${PULP_WOFF2_SOURCE_DIR}/",
    "KTX2 decoder": "src/ktx2_decoder.cpp", "nanosvg": "/external/nanosvg",
    "fonts": "/external/fonts/", "three.js": "${threejs_SOURCE_DIR}",
}
UI_SCOPES = {"core/canvas", "core/render", "core/view", "core/view/js",
             "core/timeline_view"}
GPU_TARGETS = {"pulp-gpu-audio", "pulp-gpu-device", "pulp-gpu-device-api", "pulp-gpu-compute"}

LEDGER = "integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake"
ROUTE = "integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake"
UNIT_NAMES = {
    "14": "Canvas and 2D render",
    "15": "View and script UI",
    "16": "Inspector, timeline, examples and design tools",
    "17": "Transitional route and test ledger",
    "18": "Renderer and V8 pins",
}
UNIT_ROOTS = {
    "14": ("core/canvas", "pulp/canvas"),
    "15": ("core/view", "pulp/view"),
    "16": ("core/timeline_view", "pulp/timeline_view", "tools/import-design", "tools/design-ab",
           "tools/design", "tools/figma-plugin", "tools/figma-import", "tools/import-validation",
           "packages/pulp-import-ir", "tools/ui-build", "tools/harness/visual"),
    "17": (),
    "18": ("external/skia-build", "external/v8-build"),
}
UNIT_FILES = {
    ROUTE: "17", LEDGER: "17",
    "tools/cmake/FindSkia.cmake": "18", "tools/cmake/FindV8.cmake": "18",
    "tools/cmake/PulpV8Windows.cmake": "18", "tools/cmake/PulpV8ConsumerDefines.cmake": "18",
    "tools/cmake/PulpSkiaCache.cmake": "18",
    "tools/scripts/fetch_skia_for_release.py": "18", "tools/scripts/fetch_v8_for_release.py": "18",
}
UNIT_SYMBOLS = {
    "17": re.compile(r"(?:PULP_UI_FROM_VELLUM_IN_TREE|_pulp_add_ui_subdirectory|"
                     r"PULP_VELLUM_IN_TREE_\w+|_?pulp_vellum_in_tree_\w+)"),
    "18": re.compile(r"(?:PULP_(?:SKIA|V8)_\w+|SKIA_DIR|V8_(?:DIR|LIB_DIR|INCLUDE_DIR|"
                     r"RUNTIME_LIBRARY|IMPORT_LIBRARY)|render_toolchain|v8\.h|v8-[\w-]+\.h)"),
}
CENSUS_TARGETS = {
    "14": re.compile(r"(?:pulp-|[Pp]ulp::)(?:canvas|render)"),
    "15": re.compile(r"(?:pulp-|[Pp]ulp::)(?:view(?:-[\w-]+)?|design-ir|design-import|quickjs-bytecode)"),
    "16": re.compile(r"(?:pulp-|[Pp]ulp::)(?:timeline-view|inspect-ui-runtime|inspect)"),
    "18": re.compile(r"(?:skia::(?:skia|dawn)|v8::v8)"),
}
CENSUS_KINDS = ("include", "cmake_target", "path", "configuration")
HOST_ROOT = "integrations/legacy-platform-hosts/"
HOST_PLATFORMS = {
    "win": ("windows-x64", "windows-arm64"),
    "linux": ("linux-x64", "linux-arm64"),
    "ios": ("ios-device-arm64", "ios-simulator-arm64"),
    "android": ("android-arm64-v8a", "android-x86_64"),
    "web": ("wasm32",),
}
DESKTOP = ("darwin-arm64", "darwin-x64", *HOST_PLATFORMS["win"], *HOST_PLATFORMS["linux"])

# Keep the scope explicit: pulp-render also compiles code that outlives the 2D
# renderer. In particular, a pulp/render include is not necessarily a UI edge.
RENDER_HOLD_REASON = "Resolve the retained GPU-pass, 3D or shared shader path before removing its renderer dependency."

SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx",
                   ".inc", ".m", ".mm", ".inl", ".ipp", ".tpp"}
TEXT_SUFFIXES = SOURCE_SUFFIXES | {
    ".cmake", ".in", ".py", ".sh", ".ps1", ".js", ".mjs", ".cjs", ".jsx", ".ts",
    ".tsx", ".rs", ".swift", ".kt", ".java", ".gradle", ".json", ".yaml", ".yml",
    ".toml", ".html", ".css", ".xml",
}
CENSUS_SUFFIXES = TEXT_SUFFIXES | {".md", ".rst", ".txt", ".lock", ".expect", ".cfg", ".ini", ".bat"}
INCLUDE = re.compile(r'^\s*#\s*(?:include|import)\s*[<"]([^">\n]+)[">]', re.M)
PUBLIC_HEADER = re.compile(r"(?:^|/)include/(pulp/.*)$")
VARIABLE = re.compile(r"\$\{(\w+)\}")
PATH_TOKEN = re.compile(r"[\w./@+-]+")
C_COMMENT = re.compile(
    r"""(?P<literal>"(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)*')|//[^\n]*|/\*.*?\*/""", re.S
)
TOOL_INVOCATION = re.compile(
    r"""\bpulp["']?(?:\s+|\s*,\s*["'])(import-design|export-tokens|design-debug)\b"""
)


HELPER_LINKS = {
    "_pulp_configure_standalone_target", "pulp_add_test_suite", "pulp_add_test_group",
    "pulp_add_plugin", "pulp_add_plugin_bundle", "pulp_add_app",
}
LINK_PROPERTIES = {"LINK_LIBRARIES", "INTERFACE_LINK_LIBRARIES"}
TARGET_DEFINITIONS = HELPER_LINKS | {"add_library", "add_executable", "add_custom_target",
                                    "add_test", "pulp_add_web_ui"}


def file_references(source: str, tokens: dict[str, str]):
    for match in PATH_TOKEN.finditer(source):
        reference = match[0].strip("/")
        owner = tokens.get(reference)
        if owner:
            yield reference, owner
            continue
        if "/" not in reference:
            continue
        components = reference.split("/")
        for index, component in enumerate(components[:-1]):
            if component in {"pulp", "core", "tools", "integrations"}:
                candidate = "/".join(components[index:])
                if candidate in tokens:
                    yield candidate, tokens[candidate]
                    break
        else:
            name = reference.rsplit("/", 1)[1]
            if name in tokens:
                yield name, tokens[name]

def tracked_files(root: Path) -> set[str]:
    listing = subprocess.check_output(["git", "ls-files", "-z", "--cached", "--"], cwd=root)
    return {path.decode() for path in listing.split(b"\0") if path}


def subsystem(path: str, scopes=SUBSYSTEMS, *, render_stems=RENDER_2D | RENDER_HOLD) -> str | None:
    for prefix in reversed(scopes):
        if not path.startswith(prefix + "/"):
            continue
        if prefix != "core/render" or PurePosixPath(path).stem in render_stems:
            return prefix
    return None


def deletion_candidate(path: str, owner: str | None, render: RenderBoundary) -> bool:
    """True when `path` is a source candidate deleted together with `owner`."""
    return owner in ORIGINAL_SUBSYSTEMS and path.startswith(owner + "/") and (
        (owner != "core/render" or PurePosixPath(path).stem in render.deletion_stems)
        and (owner != "core/view" or not path.startswith("core/view/js/"))
        and PurePosixPath(path).stem != "script_inspector_bridge")


def retained_view_path(path: str) -> bool:
    return path.startswith("core/view/") and PurePosixPath(path).stem == "script_inspector_bridge"


def resolve_source(name: str, source_dir: str, paths: set[str], basenames: Counter) -> str | None:
    """Resolve a CMake source argument to one tracked path, or None if ambiguous."""
    clean = name.strip("\"")
    candidates = [PurePosixPath(source_dir, clean).as_posix(), clean]
    for candidate in candidates:
        normalized = PurePosixPath(*(part for part in PurePosixPath(candidate).parts if part != "."))
        parts: list[str] = []
        for part in normalized.parts:
            if part == "..":
                if parts:
                    parts.pop()
            else:
                parts.append(part)
        if "/".join(parts) in paths:
            return "/".join(parts)
    base = PurePosixPath(clean).name
    if "$" not in clean and basenames[base] == 1:
        return next((path for path in paths if PurePosixPath(path).name == base), None)
    return None


def cmake_file(path: str) -> bool:
    return path.endswith(("CMakeLists.txt", ".cmake", ".cmake.in"))


def cmake_calls(path: str, source: str) -> list[tuple[str, list[str]]]:
    try:
        return _cmake_commands(source.replace("@PACKAGE_INIT@", ""))
    except _CMakeSyntaxError as exc:
        raise ValueError(f"{path}: {exc}") from exc


def cmake_variables(calls: list[tuple[str, list[str]]]) -> dict[str, set[str]]:
    """Collect literal alternatives across conditionals, without evaluating CMake."""
    values: dict[str, set[str]] = defaultdict(set)
    for name, args in calls:
        if name == "set" and len(args) > 1:
            values[args[0]].update(args[1:])
        elif name == "list" and len(args) > 2 and args[0] in {"APPEND", "PREPEND"}:
            values[args[1]].update(args[2:])
        elif name == "file" and len(args) > 2 and args[0] in {"GLOB", "GLOB_RECURSE"}:
            values[args[1]].update(args[2:])
        elif name == "foreach" and len(args) > 1 and args[1] != "RANGE":
            if args[1:3] == ["IN", "LISTS"]:
                values[args[0]].update("${" + item + "}" for item in args[3:])
            else:
                values[args[0]].update(args[1:])
    return values


def expand(argument: str, values: dict[str, set[str]], seen: frozenset[str] = frozenset(),
           start: int = 0) -> set[str]:
    """Expand every known variable; keep unresolved ones (for example a condition
    supplied by an enclosing CMake file) literal and continue past them."""
    match = VARIABLE.search(argument, start)
    if not match:
        return {argument}
    variable = match[1]
    if variable in seen or variable not in values:
        return expand(argument, values, seen, match.end())
    return {
        expanded
        for value in values[variable]
        for expanded in expand(argument[:match.start()] + value + argument[match.end():],
                               values, seen | {variable}, match.start())
    }


def token_pattern(tokens: dict[str, str]) -> re.Pattern[str]:
    if not tokens:
        return re.compile(r"(?!)")
    alternatives = "|".join(re.escape(item) for item in sorted(tokens, key=lambda s: (-len(s), s)))
    return re.compile(r"(?<![\w.+-])(?:" + alternatives + r")(?![\w.+:-])")


def target_name(command: str, args: list[str]) -> str:
    return args[1] if command == "add_test" and args[0] == "NAME" and len(args) > 1 else args[0]


def path_kind(path: str) -> str:
    parts = path.split("/")
    if path.startswith(HOST_ROOT):
        return "platform_host"
    if parts[0] == "test" or "tests" in parts or parts[-1].startswith("test_"):
        return "test"
    if parts[0] == "examples":
        return "example"
    if parts[0] == "tools":
        return "tool"
    return "source"


def disposition(path: str, target: str, references: set[str], retirement: set[str],
                render: RenderBoundary) -> tuple:
    if target == "pulp-jni" or path == "tools/cmake/PulpAndroid.cmake":
        return ("becomes_forwarder", HOST_PLATFORMS["android"],
                "Keep the JNI/audio build and remove its legacy editor inputs on the UI-off route.")
    if path == "tools/cmake/PulpWebUi.cmake":
        return ("becomes_forwarder", HOST_PLATFORMS["web"],
                "Gate the legacy editor sources on the UI-off route and preserve both WASM audio ABIs.")
    hosts = {ref.split("/")[2] for ref in references | {path}
             if ref.startswith(HOST_ROOT) and ref.split("/")[2] in HOST_PLATFORMS}
    port_hosts = hosts - {"android", "web"}
    if port_hosts:
        platforms = tuple(platform for host in sorted(hosts) for platform in HOST_PLATFORMS[host])
        return ("blocks_deletion", platforms,
                "Port the legacy host and its platform behavior, then remove it after the soak.")
    if hosts:
        platforms = tuple(platform for host in sorted(hosts) for platform in HOST_PLATFORMS[host])
        return ("deleted_with_it", platforms,
                "Remove the legacy editor after UI-off is wired. Preserve audio and web WASM lanes.")
    if path == "core/view/platform/mac/plugin_view_host_mac.mm" and not any(
            ref.startswith(("core/render/", "pulp/render/")) for ref in references):
        return ("becomes_forwarder", ("darwin-arm64", "darwin-x64"),
                "Vellum owns the macOS GPU editor host after the post-export fixes; keep Pulp's supported host surface as a forwarder.")
    if path == "core/view/platform/mac/plugin_view_host_mac.mm":
        return ("blocks_deletion", ("darwin-arm64", "darwin-x64"),
                "Port the post-export macOS host fixes to Vellum's GPU editor host.")
    if "pulp/view/editor_bridge.hpp" in references and path.endswith("PulpVellumUiInTree.cmake"):
        return ("blocks_deletion", DESKTOP,
                "Drop the legacy view attachment and remove the retained SDK header from the orphan list.")
    if (PurePosixPath(path).stem in render.held_stems or target in render.held_targets
            or any(ref.startswith(("core/render/", "pulp/render/"))
                   and PurePosixPath(ref).stem in render.held_stems for ref in references)):
        return ("blocks_deletion", DESKTOP, RENDER_HOLD_REASON)
    if retirement and retirement <= {"retired", "container", "default-only"}:
        return ("deleted_with_it", (), "The in-tree Vellum test ledger identifies a legacy-only test or group.")
    stems = {PurePosixPath(ref).stem for ref in references | {path}}
    if stems & render.held_stems:
        return ("unclassified", (), "Resolve the bare render filename before assigning a source boundary.")
    if stems & render.ported_stems:
        return ("moves_to_vellum", (), "Use the ported GPU pass, readback or decoder support.")
    if stems & render.relocated_stems or (references | {target}) & render.relocated_targets:
        return ("kept_in_pulp", (), "Use the relocated Pulp implementation.")
    owner = subsystem(path, ORIGINAL_SUBSYSTEMS)
    if owner == "core/timeline_view":
        return ("moves_to_vellum", (), "Move the view layer while retaining the Pulp timeline kernel.")
    if owner and owner.startswith("core/"):
        return ("moves_to_vellum", (), "Use Vellum's implementation for this UI-layer dependency.")
    if owner and owner.startswith("tools/"):
        return ("moves_to_vellum", (), "Move the design implementation behind the Pulp command forwarder.")
    return ("becomes_forwarder", (),
            "Keep the consumer and route this dependency through the Vellum API, tool or build adapter.")


def example_root(path: str) -> str | None:
    parts = path.split("/")
    depth = 3 if path.startswith("examples/web-demos/") else 2
    return "/".join(parts[:depth]) if len(parts) > depth and parts[0] == "examples" else None


def example_editor(command: str, args: list[str]) -> bool:
    if command == "pulp_add_web_ui":
        return True
    if command not in {"pulp_add_app", "pulp_add_plugin", "pulp_add_plugin_bundle"}:
        return False
    flags = set(args[1:])
    if flags & {"NO_EDITOR", "AAX_HEADLESS"}:
        return False
    if "UI" in flags:
        index = args.index("UI") + 1
        return index < len(args) and args[index].lower() != "none" and "$" not in args[index]
    return bool(flags & {"NATIVE_UI", "LITE_EDITOR", "GPU_UI", "FULL_EDITOR", "UI_SCRIPT"})


def link_items(value: str) -> list[str]:
    value = re.sub(r"\$<(?:TARGET_EXISTS|BOOL|PLATFORM_ID|CONFIG):[^<>]*>", "", value)
    return re.findall(r"[\w.+-]+(?:::[\w.+-]+)*", value)


def attachment_only_include(path: str, kind: str, refs: set[str], texts: dict[str, str]) -> bool:
    # The tooling target opts into this header through its public compile definition.
    return (
        kind == "include" and path == "core/editor_bridge/include/pulp/view/editor_bridge.hpp"
        and refs == {"pulp/view/editor_bridge_attach.hpp"}
        and re.search(
            r"^#if defined\(PULP_EDITOR_BRIDGE_VIEW_ATTACHMENTS\) && PULP_EDITOR_BRIDGE_VIEW_ATTACHMENTS\n"
            r"#include <pulp/view/editor_bridge_attach.hpp>\n#endif\b", texts[path], re.M
        ) is not None
    )


def classify_paths(paths, texts, links, aliases, source_targets, entries, ui_examples) -> dict:
    inspect_targets = {
        target for target, declarations in links.items()
        if any(path == "inspect/CMakeLists.txt" for path, _ in declarations)
    }
    inspect_ui = {
        target for target in inspect_targets if target != "pulp-inspect-standalone-runtime"
        and any(aliases.get(item, item) in {"pulp-view", "pulp-render"}
                or item in {"pulp::view", "pulp::render"}
                for _, value in links[target] for item in link_items(value))
    }
    groups = {owner: defaultdict(list) for owner in SCOPED_PATHS}
    scope_links = defaultdict(set)
    for target, declarations in links.items():
        for path, value in declarations:
            owner = subsystem(path)
            if owner in SCOPED_PATHS:
                scope_links[owner].update((path, target, item) for item in link_items(value)
                                          if item.startswith(("pulp::", "Pulp::", "Vellum::")))
    witnessed = {
        "core/timeline_editor": {"pulp::timeline", "pulp::timebase"},
        "core/timeline_agent_view": {"pulp::timeline", "pulp::runtime"},
        "core/editor_bridge": {"pulp::runtime"},
        "core/authoring_capsule": {"pulp::audio", "pulp::runtime"},
    }
    ui_consumers = {subsystem(path) for (owner, path, kind, _), refs in entries.items()
                    if owner in UI_SCOPES and kind in {"include", "cmake_link"}
                    and not attachment_only_include(path, kind, refs, texts)}
    for path in sorted(paths):
        owner = subsystem(path)
        if owner not in groups:
            continue
        category, _ = SCOPED_PATHS[owner]
        if owner in witnessed and (owner in ui_consumers
                                   or witnessed[owner] != {item for _, _, item in scope_links[owner]}):
            category = "unclassified"
        if owner == "examples" and example_root(path) not in ui_examples:
            continue
        if owner == "apple":
            source = texts.get(path, "")
            if re.search(r"^import SwiftUI\b", source, re.M) and re.search(r":\s*(?:View|ViewModifier)\s*\{", source):
                category = "moves_to_vellum"
            elif re.search(r"^import (?:AVFoundation|CoreMotion)\b|#include <pulp/format/|"
                           r"\b(?:pulp_(?:param|swift)_|PulpBridge\.)", source, re.M) and "import SwiftUI" not in source:
                category = "kept_in_pulp"
        if owner == "inspect":
            targets = source_targets[path]
            if targets and targets <= inspect_ui:
                category = "moves_to_vellum"
            elif targets and not targets & (inspect_ui | {"pulp-inspect-standalone-runtime"}) and targets <= inspect_targets:
                category = "kept_in_pulp"
        groups[owner][category].append(path)
    result = {
        owner: {
            "reason": reason, "paths_by_class": dict(groups[owner]),
            "cmake_links": [{"path": path, "target": target, "input": item}
                            for path, target, item in sorted(scope_links[owner])],
        }
        for owner, (_, reason) in SCOPED_PATHS.items()
    }
    for owner in SCOPED_PATHS:
        if groups[owner].get("unclassified"):
            result[owner]["unclassified_reason"] = (SCOPED_PATHS[owner][1] if owner in {"apple", "inspect"}
                                                    else "The observed links or includes differ from the expected portable target boundary.")
    result["inspect"]["ui_targets"] = sorted(inspect_ui)
    result["examples"]["editor_evidence"] = {
        root: sorted(evidence) for root, evidence in sorted(ui_examples.items())
    }
    return result


def classify_dependencies(texts, links, inputs, source_targets) -> dict:
    evidence = defaultdict(set)
    names = defaultdict(set)
    for name, tokens in DEPENDENCIES.items():
        for token in tokens:
            names[token].add(name)
    namespaces = [token for token in names if token.endswith("::")]
    for target, declarations in links.items():
        for path, value in declarations:
            for token in link_items(value):
                keys = [token, *(key for key in namespaces if token.startswith(key))]
                for key in keys:
                    for name in names.get(key, ()):
                        evidence[name].add((path, target, "cmake_link", token))
    for target, declarations in inputs.items():
        for path, value in declarations:
            for name, marker in COMPILED_INPUTS.items():
                if marker in value:
                    evidence[name].add((path, target, "cmake_input", value))
    for path, source in texts.items():
        if path.endswith("/package.json"):
            try:
                manifest = json.loads(source)
            except json.JSONDecodeError:
                continue
            if not isinstance(manifest, dict):
                continue
            for section in ("dependencies", "devDependencies", "peerDependencies", "optionalDependencies"):
                packages = manifest.get(section)
                if isinstance(packages, dict):
                    for name, package in JS_PACKAGES.items():
                        for key in packages:
                            if key == package or (package.endswith("/") and key.startswith(package)):
                                evidence[name].add((path, "", section, key))
        if PurePosixPath(path).suffix in SOURCE_SUFFIXES and "choc_javascript_QuickJS.h" in source:
            for header in INCLUDE.findall(C_COMMENT.sub(lambda m: m["literal"] or "", source)):
                if header == "choc/javascript/choc_javascript_QuickJS.h":
                    for target in source_targets[path] or {""}:
                        evidence["QuickJS"].add((path, target, "include", header))

    result = {}
    for name in DEPENDENCIES:
        records = evidence[name]
        targets = {target for _, target, kind, _ in records if target and kind == "cmake_link"}
        if not records:
            category, reason = "unclassified", "No matching link, build input, include or package declaration."
        elif name in {"Skia", "Skia-bundled Dawn", "Skia-bundled ICU"} and targets & GPU_TARGETS:
            category = "blocks_deletion"
            reason = "GPU targets still have a conditional Skia provider link. Verify the provider per platform."
            if name == "Skia-bundled ICU":
                reason = "Skia link users inherit the bundled archive. Direct ICU symbol use varies by target."
        elif name in {"wgpu-native", "WebGPU-distribution", "vellum-sdk", "vellum-gpu-runtime",
                      "vellum-rmlui-sdk"} and targets:
            category = "kept_in_pulp"
            reason = "Preserve the linked GPU provider or SDK where the listed targets use it."
        elif name in {"DRACO", "fastgltf", "KTX2 decoder"}:
            category = "blocks_deletion"
            reason = "The listed inputs belong to the renderer3d or glTF build boundary."
        elif name == "SDL3" and targets & {"pulp-standalone", "pulp-standalone-native"}:
            category = "unclassified"
            reason = "The desktop standalone shell and UI link SDL3. Verify the audio-only closure before removal."
        elif name == "msdfgen":
            category, reason = "unclassified", "A link declaration needs a verified consumer boundary."
        elif all(subsystem(path) in UI_SCOPES | {"tools/figma-plugin", "tools/import-design"}
                 or target in {"pulp-view-script", "pulp-quickjs-bytecode",
                               "pulp-standalone", "pulp-standalone-native"}
                 or path in {"tools/cmake/PulpWebUi.cmake", "tools/cmake/PulpV8Windows.cmake"}
                 or path.startswith(("packages/pulp-react/", "packages/pulp-import-ir/",
                                     "tools/figma-import/", "tools/import-validation/"))
                 for path, target, _, _ in records):
            category, reason = "moves_to_vellum", "The observed consumers are UI builds or design packages."
        else:
            category = "unclassified"
            reason = "The listed consumers include shared tooling or targets outside the known UI scope."
        result[name] = {
            "class": category, "reason": reason,
            "consumers": [{"path": path, "target": target, "kind": kind, "input": item}
                          for path, target, kind, item in sorted(records)],
        }
    return result


def deletion_census(paths, texts, parsed, unparsed, render, scope, target_tokens, rows,
                    retained, ownership_problems, view_packet: ViewPacket | None = None) -> dict:
    roots = {prefix: unit for unit, prefixes in UNIT_ROOTS.items() for prefix in prefixes}
    exact = dict(UNIT_FILES)
    exact.update({PurePosixPath(path).name: unit for path, unit in UNIT_FILES.items()})
    example_roots = scope["examples"]["editor_evidence"]
    inspect_paths = set(scope["inspect"]["paths_by_class"].get("moves_to_vellum", []))
    exact.update(dict.fromkeys(inspect_paths, "16"))
    tool_names = dict.fromkeys(inspect_paths, "inspect")
    # Keep the public command spellings recognizable even after their local
    # target declarations have been removed.
    executables = {
        "pulp-design-ab": "tools/design-ab", "pulp-design-debug": "tools/design",
        "pulp-import-design": "tools/import-design",
    }
    for path in paths:
        header = PUBLIC_HEADER.search(path)
        if header:
            if path in inspect_paths:
                exact[header[1]] = "16"
                tool_names[header[1]] = "inspect"
            elif not path.startswith("core/view/") and not path.startswith(HOST_ROOT):
                if header[1].startswith("pulp/view/"):
                    exact[header[1]] = None
        if path.startswith("external/skia-build/include/"):
            exact[path.removeprefix("external/skia-build/")] = "18"

    def path_unit(path):
        if path in exact:
            return exact[path]
        if path.startswith(("core/render/", "pulp/render/")):
            return "14" if PurePosixPath(path).stem in RENDER_2D else None
        if retained_view_path(path) or (
                path.startswith("pulp/view/") and PurePosixPath(path).stem == "script_inspector_bridge"):
            return None
        while path.strip("/") not in {"", "."}:
            if path in roots:
                return roots[path]
            if path in example_roots:
                return "16"
            path = posixpath.dirname(path)
        return None

    def tool_owner(reference):
        if reference in tool_names:
            return tool_names[reference]
        for prefix in UNIT_ROOTS["16"]:
            if reference == prefix or reference.startswith(prefix + "/"):
                return "core/timeline_view" if prefix == "pulp/timeline_view" else prefix
        if CENSUS_TARGETS["16"].fullmatch(reference):
            return "core/timeline_view" if reference.endswith("timeline-view") else "inspect"
        return target_tokens.get(reference)

    basenames = Counter(posixpath.basename(path) for path in paths)
    for path in paths:
        name = posixpath.basename(path)
        unit = path_unit(path)
        if unit and basenames[name] == 1 and PurePosixPath(path).suffix in SOURCE_SUFFIXES:
            exact[name] = unit
            if unit == "16":
                tool_names[name] = tool_owner(path)

    packet_targets = set()
    if view_packet:
        # A packet may contain only a source file while its target is declared
        # in a parent CMakeLists.txt. Resolve every parsed CMake command before
        # scanning consumers so those target names remain visible.
        basenames = Counter(PurePosixPath(path).name for path in paths)
        for path, calls in parsed.items():
            values = cmake_variables(calls)
            parent = PurePosixPath(path).parent
            source_dir = next((str(directory) for directory in (parent, *parent.parents)
                               if str(directory / "CMakeLists.txt") in paths), ".")
            for command, args in calls:
                if not args or not (command in TARGET_DEFINITIONS or command.startswith("target_")):
                    continue
                target_values = expand(target_name(command, args), values)
                if any("$" in target for target in target_values):
                    continue
                if path in view_packet.files and command in TARGET_DEFINITIONS:
                    packet_targets.update(target_values)
                    continue
                inputs = args[1:]
                if any(resolve_source(value, source_dir, paths, basenames) in view_packet.files
                       for argument in inputs for value in expand(argument, values)):
                    packet_targets.update(target_values)
        view_packet.spellings.update(packet_targets)

    def target_unit(token):
        for unit, pattern in CENSUS_TARGETS.items():
            if pattern.fullmatch(token):
                return unit
        owner = target_tokens.get(token)
        if owner == "core/canvas":
            return "14"
        if owner in {"core/view", "core/view/js"}:
            return "15"
        if owner in UNIT_ROOTS["16"]:
            return "16"
        return None

    def internal(path, unit, reference, owner):
        if path in retained or path_unit(path) != unit or path.startswith("examples/"):
            return False
        if unit == "16":
            # Each tool moves independently. A validator can outlive the importer.
            provider = owner or tool_owner(reference)
            return provider is not None and provider == tool_owner(path)
        return True

    def normalized_paths(value, anchors, local=None):
        for match in PATH_TOKEN.finditer(value):
            token = match[0].rstrip(".")
            suffix = view_packet and token in view_packet.spellings and token not in packet_targets
            if "/" not in token and token not in exact and not suffix:
                continue
            # A quoted include or CMake source resolves locally before a private
            # include suffix. A local non-UI file shadows a packet file too.
            if local is not None:
                concrete = posixpath.normpath(posixpath.join(local, token))
                if concrete in paths:
                    if path_unit(concrete):
                        yield concrete
                    continue
            if suffix:
                yield token
                continue
            candidate = next((candidate for anchor in anchors
                              if path_unit(candidate := posixpath.normpath(posixpath.join(anchor, token)))),
                             None)
            if candidate is not None:
                yield candidate
                continue
            for prefix in ("core/", "tools/", "integrations/", "packages/", "examples/", "external/", "pulp/"):
                index = token.find("/" + prefix)
                if index >= 0 and path_unit(candidate := posixpath.normpath(token[index + 1:])):
                    yield candidate
                    break

    references = {unit: defaultdict(set) for unit in UNIT_NAMES}
    packet_refs = defaultdict(set)
    ambiguous_refs = defaultdict(set)
    platform_refs = defaultdict(set)

    def record(unit, path, kind, reference, command="", target="", owner=None):
        if not unit:
            return
        key = (path, kind, command, target)
        platform = unit in {"14", "15"} and (
                path.startswith(HOST_ROOT) or "platform" in path.split("/")
                or path in {"tools/cmake/PulpAndroid.cmake", "tools/cmake/PulpWebUi.cmake"}
                or target == "pulp-jni")
        if platform:
            platform_refs[key].add(reference)
        if view_packet and unit == "15" and view_packet.references(path, reference):
            if reference in view_packet.ambiguous and kind != "cmake_target":
                ambiguous_refs[key].add(reference)
            else:
                packet_refs[key].add(reference)
        if platform or not internal(path, unit, reference, owner):
            references[unit][key].add(reference)

    words = re.compile(r"(?<![\w.+-])(?:[Pp]ulp(?:[-_]|::)|_pulp_|PULP_|skia::|v8::|SKIA_DIR|V8_|"
                       r"render_toolchain|v8[.-])[\w.+-]*")
    tool_targets = {name: owner for name, owner in target_tokens.items()
                    if owner in UNIT_ROOTS["16"] or name in scope["inspect"]["ui_targets"]}
    targets = {**executables, **tool_targets, **dict.fromkeys(packet_targets, VIEW)}
    target_match = token_pattern(targets)

    def record_path(path, kind, ref, command="", target=""):
        unit = "15" if view_packet and ref in view_packet.spellings else path_unit(ref)
        record(unit, path, kind, ref, command, target)

    def record_targets(path, value, command="", target=""):
        for token in target_match.findall(value):
            record("15" if token in packet_targets else "16", path, "cmake_target",
                   token, command, target, owner=targets[token])
        for token in words.findall(value):
            record(target_unit(token), path, "cmake_target", token, command, target)

    for path, source in texts.items():
        parent = posixpath.dirname(path)
        if path in parsed:
            calls = parsed[path]
            values = cmake_variables(calls)
            source_dir = next((str(directory) for directory in PurePosixPath(path).parents
                               if str(directory / "CMakeLists.txt") in paths), ".")
            for variable, anchor in (("CMAKE_CURRENT_SOURCE_DIR", source_dir),
                                     ("CMAKE_CURRENT_LIST_DIR", parent or "."),
                                     ("CMAKE_SOURCE_DIR", "."), ("PROJECT_SOURCE_DIR", "."),
                                     ("PULP_ROOT_DIR", "."), ("PULP_SOURCE_DIR", ".")):
                values.setdefault(variable, {anchor})
            for command, args in calls:
                target = (target_name(command, args) if args and
                          (command in TARGET_DEFINITIONS or command.startswith("target_")) else "")
                if "$" in target and "pulp-jni" in expand(target, values):
                    target = "pulp-jni"
                if command == "add_subdirectory" and args:
                    for directory in expand(args[0], values):
                        child = posixpath.normpath(posixpath.join(source_dir, directory))
                        if child + "/CMakeLists.txt" not in paths and directory + "/CMakeLists.txt" in paths:
                            child = directory
                        record(path_unit(child), path, "path", child, command)
                        if view_packet and child + "/CMakeLists.txt" == view_packet.prefix:
                            record("15", path, "path", view_packet.prefix, command)
                for value in {item for arg in args for item in {arg, *expand(arg, values)}}:
                    for ref in normalized_paths(value, ("", parent, source_dir), source_dir):
                        record_path(path, "path", ref, command, target)
                    record_targets(path, value, command, target)
                    for token in words.findall(value):
                        for unit, pattern in UNIT_SYMBOLS.items():
                            if pattern.fullmatch(token):
                                record(unit, path, "configuration", token, command, target)
                for unit, pattern in UNIT_SYMBOLS.items():
                    if pattern.fullmatch(command) or pattern.fullmatch(command.upper()):
                        record(unit, path, "configuration", command, command)
                if command == "find_package" and args and args[0] in {"Skia", "V8"}:
                    record("18", path, "configuration", args[0], command)
            continue

        if PurePosixPath(path).suffix in SOURCE_SUFFIXES:
            source = C_COMMENT.sub(lambda m: m["literal"] or ("\n" * m[0].count("\n")), source)
            for directive in INCLUDE.finditer(source):
                header = directive[1]
                local = parent if directive[0].endswith('"') else None
                matched = False
                for ref in normalized_paths(header, ("", parent), local):
                    record_path(path, "include", ref)
                    matched = True
                if not matched and UNIT_SYMBOLS["18"].fullmatch(header):
                    record("18", path, "include", header)
            source = INCLUDE.sub("", source)
        for ref in normalized_paths(source, ("", parent)):
            record_path(path, "path", ref)
        target_source = source
        if PurePosixPath(path).suffix in SOURCE_SUFFIXES:
            target_source = " ".join(match["literal"] or "" for match in C_COMMENT.finditer(source))
        record_targets(path, target_source)
        for token in words.findall(source):
            for unit, pattern in UNIT_SYMBOLS.items():
                if pattern.fullmatch(token):
                    record(unit, path, "configuration", token)
        if path == "tools/deps/manifest.json":
            manifest = json.loads(source)
            for pin in manifest["dependencies"]:
                if pin["name"] in {"Skia", "V8"}:
                    record("18", path, "configuration", pin["name"])
            if "render_toolchain_candidates" in manifest:
                record("18", path, "configuration", "render_toolchain_candidates")

    for owner in ("tools/design", "tools/import-design"):
        for row in rows[owner]:
            if row["kind"] == "tool_invocation":
                for ref in row["references"]:
                    record("16", row["path"], "configuration", ref, owner=owner)

    def entries_for(group):
        return [
            {"path": path, "kind": kind, **({"command": command} if command else {}),
             **({"target": target} if target else {}), "references": sorted(refs)}
            for (path, kind, command, target), refs in sorted(group.items())
        ]

    units = {}
    for unit, name in UNIT_NAMES.items():
        entries = entries_for(references[unit])
        counts = {kind: sum(len(row["references"]) for row in entries if row["kind"] == kind)
                  for kind in CENSUS_KINDS}
        units[unit] = {
            "name": name,
            "path_prefixes": sorted(UNIT_ROOTS[unit]),
            "named_paths": sorted(path for path, owner in UNIT_FILES.items() if unit == owner),
            "zero_references": not entries and not unparsed and not ownership_problems,
            "counts": counts,
            "remaining_references": entries,
        }
    return {
        "schema_version": 1,
        "regenerate": f"{COMMAND} --census",
        "scope": [
            "Distinct static references per tracked consumer file and CMake command or target.",
            "Includes operational metadata and documentation. Export receipts and symlinks are outside the scan.",
            "CMake covers literal branches and local variables.",
            "References within one unit are omitted except for retained files, platform consumers and "
            "cross-tool edges. Inspector headless sources, example "
            "consumers and the retained GPU, 3D and shader paths can still contribute references.",
            "Unit 18 tracks shared provider consumers that must be accounted for before a pin can leave.",
            "Generated files, configured transitive closures and other repositories need separate verification.",
        ],
        "unparsed_cmake": unparsed,
        "platform_ui_edges": entries_for(platform_refs),
        "ownership_problems": ownership_problems,
        **({"view_packet_references": entries_for(packet_refs),
            "ambiguous_references": entries_for(ambiguous_refs)} if view_packet else {}),
        "editor_examples": sorted(example_roots),
        "inspector_ui_paths": sorted(inspect_paths),
        "retained_render_paths": sorted(path for path in paths if path.startswith("core/render/")
                                        and PurePosixPath(path).stem in render.held_stems),
        "units": units,
    }


def canvas_removal_readiness(root: Path) -> dict:
    """Refuse Canvas/2D deletion while platform UI or export pins remain."""
    census = inventory(root, census=True)
    tracked = tracked_files(root)
    blockers = platform_blockers(root, tracked, census)
    problems = blockers["problems"]
    if census["units"]["14"]["remaining_references"]:
        problems.append("Canvas/2D references remain")
    pin_file = root / PIN_PATH
    unpinned = []
    missing = []
    if not pin_file.is_file():
        unpinned.append(PIN_PATH)
    else:
        try:
            frozen, exported = verified_exports(root, tracked)
            for path in exported:
                if not (path.startswith("core/canvas/") or
                        (path.startswith("core/render/") and
                         PurePosixPath(path).stem in RENDER_2D)):
                    continue
                try:
                    repository_file(root, path, "export source", tracked)
                except OwnershipError:
                    missing.append(path)
                if not any(path == item or item.endswith("/") and path.startswith(item)
                           for item in frozen):
                    unpinned.append(path)
        except (OSError, KeyError, TypeError, ValueError, OwnershipError, json.JSONDecodeError) as error:
            unpinned.append(f"{PIN_PATH}: {error}")
    if unpinned:
        problems.append("exported Canvas/2D sources are not pinned")
    if missing:
        problems.append("exported Canvas/2D sources are missing")

    return {
        "schema_version": 1,
        "regenerate": f"{COMMAND} --check-canvas-removal",
        **blockers,
        "missing_export_sources": missing,
        "unpinned_export_sources": unpinned,
        "census": census,
        "ready": not problems,
    }


def view_removal_readiness(root: Path, prefix: str = VIEW) -> dict:
    """Check a tracked packet, including references by the rest of core/view."""
    tracked = tracked_files(root)
    packet = ViewPacket.select(root, tracked, prefix)
    census = inventory(root, census=True, view_packet=packet)
    blockers = platform_blockers(root, tracked, census)
    problems = blockers["problems"]
    problems.extend(problem for problem in packet.problems if problem not in problems)
    if census["view_packet_references"]:
        problems.append("view references remain")
    if census["ambiguous_references"]:
        problems.append("ambiguous view references require resolution")
    return {
        "schema_version": 1,
        "regenerate": f"{COMMAND} --check-view-removal {prefix}",
        "packet": prefix,
        "candidates": sorted(packet.files.difference(packet.protected)),
        "protected": packet.protected,
        "remaining_references": census["view_packet_references"],
        "ambiguous_references": census["ambiguous_references"],
        "unparsed_cmake": census["unparsed_cmake"],
        **blockers,
        "ready": not problems,
    }


def inventory(root: Path, *, census=False, view_packet=None) -> dict:
    paths = tracked_files(root)
    retained = {path for path in paths if retained_view_path(path)}
    ownership_problems = []
    roots = tuple(directory + "/" for directory in ROOTS)
    if (census or DATA_PATH in paths or PIN_PATH in paths) and any(path.startswith(roots) for path in paths):
        try:
            owners, ownership_problems = ownership(root)
            retained.update(path for path, row in owners.items() if row["owner"] == STAYS)
        except OwnershipError as error:
            ownership_problems.append(f"cannot determine UI ownership: {error}")
        if ownership_problems and not census:
            raise SystemExit("inventory error: " + "; ".join(ownership_problems))
    texts = {
        path: (root / path).read_text(encoding="utf-8", errors="replace")
        for path in sorted(paths)
        if path not in {"tools/scripts/pulp_ui_deletion_inventory.py",
                        "tools/scripts/pulp_ui_render_boundary.py",
                        "tools/scripts/pulp_ui_removal.py",
                        "tools/scripts/test_pulp_ui_deletion_inventory.py",
                        # The ownership list and its checker name these trees file by file.
                        "tools/scripts/core_ui_ownership.json",
                        "tools/scripts/core_ui_ownership.py",
                        "tools/scripts/test_core_ui_ownership.py"}
        and (census or not path.startswith("docs/") or path == "docs/status/cli-commands.yaml")
        and not path.startswith(".github/vellum-export-receipt/")
        and (cmake_file(path) or PurePosixPath(path).suffix in (CENSUS_SUFFIXES if census else TEXT_SUFFIXES)
             or (census and PurePosixPath(path).name in {"Dockerfile", "Makefile", "Brewfile", "Brewfile.dev"}))
        and not (root / path).is_symlink()
    }
    # Some test fixtures embed deliberately invalid CMake. Preserve their
    # literal references and report files the CMake lexer cannot interpret.
    parsed = {}
    unparsed = {}
    for path, source in texts.items():
        if cmake_file(path):
            try:
                parsed[path] = cmake_calls(path, source)
            except ValueError as exc:
                unparsed[path] = str(exc)
    render = RenderBoundary.from_build(parsed, {path: texts[path] for path in unparsed})

    # Host references also belong to core/view's legacy platform cutover.
    render_stems = render.deletion_stems | render.held_stems
    owned_paths = {path: None if path.startswith(HOST_ROOT) else subsystem(path, render_stems=render_stems)
                   for path in texts}
    targets = defaultdict(set)
    target_owners = {}
    for path, calls in parsed.items():
        for command, args in calls:
            if not args or command not in TARGET_DEFINITIONS:
                continue
            target = target_name(command, args)
            targets[target].add(path)
            owner = owned_paths[path]
            if path == "core/render/CMakeLists.txt" and target == "pulp-render":
                owner = "core/render"
            if owner and owner != "examples" and not target.startswith("$"):
                target_owners[target] = owner

    # Pulp's installed namespace uses the same leaf as its build-tree alias.
    target_tokens = dict(target_owners)
    for path, calls in parsed.items():
        for command, args in calls:
            if command == "add_library" and len(args) == 3 and args[1] == "ALIAS":
                if args[2] in target_owners:
                    target_tokens[args[0]] = target_owners[args[2]]
                    if args[0].startswith("pulp::"):
                        target_tokens["P" + args[0][1:]] = target_owners[args[2]]
    target_match = token_pattern(target_tokens)

    headers = {}
    legacy_spellings = {}
    file_tokens = {prefix: prefix for prefix in SUBSYSTEMS if prefix != "core/render"}
    basenames = Counter(PurePosixPath(path).name for path in paths)
    for path, owner in owned_paths.items():
        if not owner:
            header = PUBLIC_HEADER.search(path)
            if path.startswith(HOST_ROOT):
                file_tokens[path] = "core/view"
                if header:
                    headers[header[1]] = "core/view"
                    file_tokens[header[1]] = "core/view"
                    legacy_spellings[header[1]] = path
                name = PurePosixPath(path).name
                if basenames[name] == 1:
                    file_tokens[name] = "core/view"
                    legacy_spellings[name] = path
            continue
        file_tokens[path] = owner
        header = PUBLIC_HEADER.search(path)
        if header:
            headers[header[1]] = owner
            file_tokens[header[1]] = owner
        name = PurePosixPath(path).name
        if owner != "examples" and basenames[name] == 1 and name != "CMakeLists.txt":
            file_tokens[name] = owner
    for owner in SUBSYSTEMS:
        if owner != "core/render":
            file_tokens[owner + "/include"] = owner
    file_tokens[HOST_ROOT + "web/src"] = "core/view"
    for generated in ("web_compat_preludes_gen.hpp", "web_compat_preludes_gen.cpp",
                      "PULP_VIEW_JS_DIR", "PULP_JS_PRELUDES"):
        file_tokens[generated] = "core/view/js"
    retirements = {}
    retirement_reasons = {}
    if LEDGER not in parsed and (not census or LEDGER in texts):
        raise SystemExit(f"inventory error: retirement ledger {LEDGER} is "
                         + (f"not parseable: {unparsed[LEDGER]}" if LEDGER in unparsed
                            else "not a tracked file"))
    for command, args in parsed.get(LEDGER, []):
        if command != "set" or not args:
            continue
        if args[0] == "PULP_VELLUM_IN_TREE_TEST_RETIREMENT_REASONS":
            for row in args[1:]:
                reason, category, _ = row.split("|", 2)
                retirement_reasons[reason] = category
        if args[0] == "PULP_VELLUM_IN_TREE_RETIRED_TESTS":
            for row in args[1:]:
                test, reason, *_ = row.split("|")
                retirements[test] = retirement_reasons[reason.split(":")[0]]

    entries = defaultdict(set)
    structured = defaultdict(set)
    # Resolved source path -> retirement category of each consuming target
    # (None for a live consumer). A source retires only if all of them do.
    source_consumers = defaultdict(list)
    source_targets = defaultdict(set)
    links = defaultdict(set)
    inputs = defaultdict(set)
    ui_examples = defaultdict(set)
    aliases = {args[0]: args[2] for calls in parsed.values() for command, args in calls
               if command == "add_library" and len(args) == 3 and args[1] == "ALIAS"}

    def add(owner: str, path: str, kind: str, target: str, reference: str) -> None:
        # A consumer that is itself deleted with the same subsystem is not a
        # blocker; a retained file in that subsystem still depends on it.
        if path in retained or not deletion_candidate(path, owner, render) or path in {
                "inspect/CMakeLists.txt", "core/view/platform/mac/plugin_view_host_mac.mm"}:
            entries[owner, path, kind, target].add(reference)
            if kind != "reference":
                structured[owner, path].add(reference)

    standalone_targets = {args[0] for calls in parsed.values() for name, args in calls
                          if name == "_pulp_configure_standalone_target" and args}
    web_ui_targets = {args[0] for calls in parsed.values() for name, args in calls
                      if name == "pulp_add_web_ui" and args}
    for path, calls in parsed.items():
        values = cmake_variables(calls)
        parent = PurePosixPath(path).parent
        source_dir = next((str(directory) for directory in (parent, *parent.parents)
                           if str(directory / "CMakeLists.txt") in paths), ".")
        for variable, directory in (("CMAKE_CURRENT_SOURCE_DIR", source_dir),
                                    ("CMAKE_CURRENT_LIST_DIR", str(parent)),
                                    ("CMAKE_SOURCE_DIR", "."), ("PULP_ROOT_DIR", "."),
                                    ("PULP_SOURCE_DIR", ".")):
            values.setdefault(variable, {directory})
        if path == "tools/cmake/PulpWebUi.cmake" and web_ui_targets:
            values["NAME"] = web_ui_targets
        for command, args in calls:
            if not args:
                continue
            example = example_root(path)
            if example and example_editor(command, args):
                ui_examples[example].add(path)
            if command in TARGET_DEFINITIONS or command == "target_sources":
                test = target_name(command, args)
                retired = retirements.get(test)
                names = {value for item in args for value in expand(item, values)
                         if PurePosixPath(value).suffix in SOURCE_SUFFIXES}
                if test.startswith("pulp-test-"):
                    stem = test.removeprefix("pulp-test-").replace("-", "_")
                    names.add(f"test_{stem}.cpp")
                for name in names:
                    resolved = resolve_source(name, source_dir, paths, basenames)
                    if resolved:
                        source_consumers[resolved].append(retired)
                        source_targets[resolved].update(expand(test, values))
            if command in {"target_sources", "target_include_directories", "add_library",
                           "target_compile_definitions", "pulp_add_binary_data"}:
                for argument in args[1:]:
                    inputs[args[0]].update(
                        (path, value) for value in {argument, *expand(argument, values)}
                        if any(marker in value for marker in COMPILED_INPUTS.values())
                    )
            if command == "target_link_libraries" or command in HELPER_LINKS:
                kind, consumers, dependencies = "cmake_link", expand(args[0], values), args[1:]
            elif command in {"set_property", "set_target_properties"} and any(
                    item in {"LINK_LIBRARIES", "INTERFACE_LINK_LIBRARIES"} for item in args):
                marker = "PROPERTIES" if command == "set_target_properties" else "PROPERTY"
                if marker not in args:
                    continue
                split = args.index(marker)
                consumers = [item for item in args[:split]
                             if item not in {"TARGET", "APPEND", "APPEND_STRING"}]
                properties = args[split + 1:]
                if marker == "PROPERTY":
                    dependencies = properties[1:] if properties[0] in LINK_PROPERTIES else []
                else:
                    dependencies = [value for index in range(0, len(properties) - 1, 2)
                                    if properties[index] in LINK_PROPERTIES
                                    for value in properties[index + 1:index + 2]]
                kind = "cmake_link"
            elif command in {"target_sources", "target_include_directories", "add_executable",
                             "add_library", "add_dependencies", "add_custom_target", "add_test",
                             "pulp_add_web_ui", "_pulp_add_lite_editor_objects"}:
                target = target_name(command, args)
                kind, consumers, dependencies = "cmake_use", expand(target, values), args[1:]
                if "ALIAS" in args:
                    continue
            else:
                continue
            for argument in dependencies:
                for value in expand(argument, values):
                    matches = {m[0]: target_tokens[m[0]] for m in target_match.finditer(value)}
                    if kind == "cmake_use":
                        matches.update(file_references(value, file_tokens))
                    for consumer in consumers:
                        if consumer == "TARGET" or consumer in matches:
                            continue
                        if kind == "cmake_link":
                            link_consumers = (standalone_targets if path == "CMakeLists.txt"
                                              and consumer == "${target}" else {consumer})
                            for link_consumer in link_consumers:
                                if "$" not in link_consumer:
                                    links[link_consumer].add((path, value))
                            if example and set(matches.values()) & UI_SCOPES:
                                ui_examples[example].add(path)
                        for reference, owner in matches.items():
                            if target_tokens.get(consumer) != owner:
                                add(owner, path, kind, consumer, reference)

    for path, source in texts.items():
        if path.startswith(HOST_ROOT) and path.split("/")[2] in HOST_PLATFORMS:
            add("core/view", path, "platform_host", "", path)
        if PurePosixPath(path).suffix in SOURCE_SUFFIXES:
            source = C_COMMENT.sub(lambda m: m["literal"] or ("\n" * m[0].count("\n")), source)
            for name in INCLUDE.findall(source):
                owner = headers.get(name) or file_tokens.get(name)
                example = example_root(path)
                if example and owner in UI_SCOPES:
                    ui_examples[example].add(path)
                if owner:
                    add(owner, path, "include", "", name)
                    if name in legacy_spellings:
                        add(owner, path, "include", "", legacy_spellings[name])
                else:
                    for reference, owner in file_references(name, file_tokens):
                        add(owner, path, "include", "", reference)
        if path == "core/view/platform/mac/plugin_view_host_mac.mm":
            add("core/view", path, "retained_dependency", "", path)
        if (path == "integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake"
                and '"pulp/view/editor_bridge.hpp|' in source):
            add("core/view", path, "retained_dependency", "", "pulp/view/editor_bridge.hpp")
        if path == "inspect/CMakeLists.txt" and "script_inspector_bridge.cpp" in source:
            add("core/view", path, "retained_dependency", "pulp-inspect-runtime-eval",
                "core/view/src/script_inspector_bridge.cpp")
        # Keep literal path, target and generated prelude references that do
        # not appear in a direct link or include (tool runners, packaging,
        # guards, source lists, test fixtures and variable-driven CMake).
        if cmake_file(path):
            search = "\n".join(arg for _, args in parsed.get(path, []) for arg in args)
            if path in unparsed:
                search = source
        else:
            search = source
        for reference, owner in file_references(search, file_tokens):
            if reference not in structured[owner, path]:
                add(owner, path, "reference", "", reference)
        for match in target_match.finditer(search):
            reference = match[0]
            owner = target_tokens[reference]
            if reference not in structured[owner, path]:
                add(owner, path, "reference", "", reference)
        for command in TOOL_INVOCATION.findall(source):
            owner = "tools/design" if command == "design-debug" else "tools/import-design"
            add(owner, path, "tool_invocation", "", "pulp " + command)

    result = {owner: [] for owner in SUBSYSTEMS}
    for (owner, path, kind, target), refs in sorted(entries.items()):
        if owner == "examples":
            refs = {ref for ref in refs if example_root(ref) in ui_examples}
        if not refs:
            continue
        retirement = {retirements[target]} if target in retirements else set()
        if not retirement and path_kind(path) == "test":
            consumers = source_consumers.get(path, [])
            if consumers and all(consumers):
                retirement = set(consumers)
        action, platforms, reason = disposition(path, target, refs, retirement, render)
        row = {"path": path, "kind": kind, "consumer": path_kind(path), "disposition": action}
        if target:
            row["target"] = target
            if target in targets:
                row["target_definitions"] = sorted(targets[target])
        if platforms:
            row["platforms"] = list(platforms)
        row["reason"] = reason
        row["references"] = sorted(refs)
        result[owner].append(row)

    scope = classify_paths(paths, texts, links, aliases, source_targets, entries, ui_examples)
    if census:
        return deletion_census(paths, texts, parsed, unparsed, render, scope, target_tokens,
                               result, retained, ownership_problems, view_packet)

    return {
        "schema_version": 1,
        "regenerate": COMMAND,
        "scope": [
            "Path classifications describe the source boundary. Dependency classifications cite "
            "direct links, compiled inputs, includes or package declarations where available.",
            "Static direct edges and operational references in tracked checkout files. "
            "Conditional CMake branches are a union of possible configurations.",
            "cmake_link is a target link declaration or a link helper invocation; cmake_use "
            "covers other build and test commands. reference includes metadata and guard matches "
            "and is not proof of a live dependency.",
            "CMake variables use file-local literal alternatives and standard directory anchors. Computed targets, "
            "generated files, downstream repositories and configured transitive closures need host verification.",
            "deletion_paths lists tracked source candidates. Core/render includes 2D sources and "
            "legacy copies with a verified replacement. Held paths are listed separately.",
            "legacy_host_deletion_paths lists platform-specific removal candidates after their cutover. "
            "Shared host build and test files still need review.",
            "Dispositions describe the action for the cited dependency. A forwarder keeps the "
            "consumer and reroutes or conditionally drops that edge.",
            "Android and web remove their legacy UI through the owner-approved UI-off route; "
            "the legacy source edges remain until that route is wired. visionOS is out of scope.",
        ],
        "retained_render_boundary": {
            "device_only_targets_excluded": ["pulp::gpu-device", "pulp::gpu-device-api", "pulp::gpu-compute"],
            "renderer_paths_under_review": sorted(path for path in paths if path.startswith("core/render/")
                                                  and PurePosixPath(path).stem in render.held_stems),
            "policy": "Resolve 3D, GPU pass, readback and shared shader code before deleting the "
                      "2D renderer. Preserve the GPU-audio provider on every platform.",
        },
        "retained_view_paths_to_relocate": sorted(path for path in retained if path.startswith(VIEW + "/")),
        "unparsed_cmake": unparsed,
        "path_classification": scope,
        "dependencies": classify_dependencies(texts, links, inputs, source_targets),
        "deletion_paths": {
            owner: (scope[owner]["paths_by_class"].get("moves_to_vellum", [])
                    if owner in scope else sorted(path for path in paths - retained
                                                  if deletion_candidate(path, owner, render)))
            for owner in SUBSYSTEMS
        },
        "legacy_host_deletion_paths": {
            host: sorted(path for path in paths if path.startswith(f"{HOST_ROOT}{host}/"))
            for host in HOST_PLATFORMS
        },
        "subsystems": result,
    }


def render_json(document: dict) -> str:
    """Keep each consumer on one line so inventory diffs show the changed edges."""
    sections = []
    for key, value in document.items():
        if key == "subsystems":
            groups = []
            for owner, rows in value.items():
                contents = ",\n".join("      " + json.dumps(row) for row in rows)
                groups.append(f"    {json.dumps(owner)}: [\n{contents}\n    ]")
            body = "{\n" + ",\n".join(groups) + "\n  }"
        else:
            body = textwrap.indent(json.dumps(value, indent=2), "  ").lstrip()
        sections.append(f"  {json.dumps(key)}: {body}")
    return "{\n" + ",\n".join(sections) + "\n}\n"


def render_summary(document: dict, full_inventory: bytes) -> str:
    platforms = dict.fromkeys((*DESKTOP, *(platform for group in HOST_PLATFORMS.values()
                                          for platform in group), "unspecified"), 0)
    subsystems = {}
    for owner, rows in document["subsystems"].items():
        subsystems[owner] = {
            "deletion_paths": len(document["deletion_paths"][owner]),
            "consumer_edges": len(rows),
            "blocking_edges": sum(row["disposition"] == "blocks_deletion" for row in rows),
        }
        for row in rows:
            for platform in row.get("platforms", ("unspecified",)):
                platforms[platform] += 1

    summary = {
        "schema_version": 1,
        "generate_full_inventory": COMMAND,
        "generate_summary": f"{COMMAND} --summary",
        "full_inventory_sha256": hashlib.sha256(full_inventory).hexdigest(),
        "subsystems": subsystems,
        "consumer_edges_by_platform": platforms,
        "legacy_host_deletion_paths_by_platform": {
            platform: len(document["legacy_host_deletion_paths"][host])
            for host, group in HOST_PLATFORMS.items()
            for platform in group
        },
    }
    summary["path_classification"] = {
        owner: {category: len(paths) for category, paths in row["paths_by_class"].items()}
        for owner, row in document["path_classification"].items()
    }
    summary["path_classification"]["core/render (retained)"] = {
        "blocks_deletion": len(document["retained_render_boundary"]["renderer_paths_under_review"]),
    }
    summary["dependencies"] = {name: row["class"] for name, row in document["dependencies"].items()}
    return json.dumps(summary, indent=2, sort_keys=True) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--summary", action="store_true",
                        help="print the counts and full-inventory digest instead of the inventory")
    mode.add_argument("--census", action="store_true",
                      help="list references that remain for deletion units 14 through 18")
    mode.add_argument("--check-zero", action="store_true",
                      help="print the census and fail if any unit has a remaining reference or scan error")
    mode.add_argument("--check-canvas-removal", action="store_true",
                      help="fail while platform UI edges or unpinned Canvas/2D exports remain")
    mode.add_argument("--check-view-removal", nargs="?", const=VIEW, metavar="PATH",
                      help="fail for retained files, platform dependencies or references to a view subtree")
    args = parser.parse_args()
    if args.check_view_removal is not None:
        document = view_removal_readiness(ROOT, args.check_view_removal)
        sys.stdout.write(json.dumps(document, indent=2) + "\n")
        return int(not document["ready"])
    if args.census or args.check_zero or args.check_canvas_removal:
        if args.check_canvas_removal:
            document = canvas_removal_readiness(ROOT)
            sys.stdout.write(json.dumps(document, indent=2) + "\n")
            return int(not document["ready"])
        document = inventory(ROOT, census=True)
        sys.stdout.write(json.dumps(document, indent=2) + "\n")
        if args.check_zero:
            if document["unparsed_cmake"] or document["ownership_problems"]:
                return 2
            return int(any(not unit["zero_references"] for unit in document["units"].values()))
        return 0
    document = inventory(ROOT)
    full_inventory = render_json(document).encode("utf-8")
    output = render_summary(document, full_inventory).encode("utf-8") if args.summary else full_inventory
    sys.stdout.buffer.write(output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
