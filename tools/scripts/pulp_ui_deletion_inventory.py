#!/usr/bin/env python3
"""Regenerate the static Pulp UI deletion inventory from a Git checkout.

Nothing here is checked in. The inventory and its summary depend on every
consumer of the UI subsystems, so a committed copy would change in nearly every
UI pull request and conflict whenever main moved. Generate either view on
demand from the tree you are looking at:

    python3 tools/scripts/pulp_ui_deletion_inventory.py            # full inventory
    python3 tools/scripts/pulp_ui_deletion_inventory.py --summary  # counts + digest
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
import textwrap
from collections import Counter, defaultdict
from pathlib import Path, PurePosixPath

from changed_surface_inventory import _CMakeSyntaxError, _cmake_commands

ROOT = Path(__file__).resolve().parents[2]
COMMAND = "python3 tools/scripts/pulp_ui_deletion_inventory.py"
SUBSYSTEMS = (
    "core/canvas", "core/render", "core/view", "core/view/js",
    "core/timeline_view", "tools/import-design", "tools/design-ab", "tools/design",
)
LEDGER = "integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake"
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
RENDER_2D = set("""
    atlas_inventory dirty_tracker gpu_capabilities graphite_image_provider
    headless_surface render_loop render_loop_android render_loop_apple
    render_loop_emscripten render_loop_state render_pass sdl3_surface
    skia_surface skia_surface_ganesh skp_capture texture_atlas
""".split())
RENDER_HOLD = set("""
    draco_decoder gpu_pass gpu_pass_internal gpu_readback gpu_readback_layout
    ktx2_decoder renderer3d renderer3d_internal renderer3d_probe renderer3d_scene
    wgsl_compile wgsl_diagnostics
""".split())
RENDER_HOLD_TARGETS = {"pulp-renderer3d-probe", "pulp-scene3d-inspect-native", "pulp-wgsl-validate"}

SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx",
                   ".inc", ".m", ".mm", ".inl", ".ipp", ".tpp"}
TEXT_SUFFIXES = SOURCE_SUFFIXES | {
    ".cmake", ".in", ".py", ".sh", ".ps1", ".js", ".mjs", ".cjs", ".jsx", ".ts",
    ".tsx", ".rs", ".swift", ".kt", ".java", ".gradle", ".json", ".yaml", ".yml",
    ".toml", ".html", ".css", ".xml",
}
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


def subsystem(path: str) -> str | None:
    for prefix in reversed(SUBSYSTEMS):
        if not path.startswith(prefix + "/"):
            continue
        if prefix != "core/render" or PurePosixPath(path).stem in RENDER_2D | RENDER_HOLD:
            return prefix
    return None


def deletion_candidate(path: str, owner: str | None) -> bool:
    """True when `path` is a source candidate deleted together with `owner`."""
    return bool(owner) and path.startswith(owner + "/") and (
        (owner != "core/render" or PurePosixPath(path).stem in RENDER_2D)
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


def disposition(path: str, target: str, references: set[str], retirement: set[str]) -> tuple:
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
    if (path == "inspect/CMakeLists.txt" or target == "pulp-inspect-runtime-eval") and any(
            "script_inspector_bridge" in ref or ref == "core/view" for ref in references):
        return ("blocks_deletion", DESKTOP,
                "Relocate the retained inspector bridge sources before removing core/view.")
    if path == "core/view/platform/mac/plugin_view_host_mac.mm":
        return ("blocks_deletion", ("darwin-arm64", "darwin-x64"),
                "Port the post-export macOS host fixes to Vellum's GPU editor host.")
    if "pulp/view/editor_bridge.hpp" in references and path.endswith("PulpVellumUiInTree.cmake"):
        return ("blocks_deletion", DESKTOP,
                "Drop the legacy view attachment and remove the retained SDK header from the orphan list.")
    if retained_view_path(path):
        return ("blocks_deletion", DESKTOP,
                "Relocate the retained inspector bridge sources before removing core/view.")
    if (PurePosixPath(path).stem in RENDER_HOLD or target in RENDER_HOLD_TARGETS
            or any(ref.startswith(("core/render/", "pulp/render/"))
                   and PurePosixPath(ref).stem in RENDER_HOLD for ref in references)):
        return ("blocks_deletion", DESKTOP,
                "Resolve the retained GPU-pass, 3D or shared shader path before removing its renderer dependency.")
    if retirement and retirement <= {"retired", "container", "default-only"}:
        return ("deleted_with_it", (), "The in-tree Vellum test ledger identifies a legacy-only test or group.")
    owner = subsystem(path)
    if owner == "core/timeline_view":
        return ("moves_to_vellum", (), "Move the view layer while retaining the Pulp timeline kernel.")
    if owner and owner.startswith("core/"):
        return ("moves_to_vellum", (), "Use Vellum's implementation for this UI-layer dependency.")
    if owner and owner.startswith("tools/"):
        return ("moves_to_vellum", (), "Move the design implementation behind the Pulp command forwarder.")
    return ("becomes_forwarder", (),
            "Keep the consumer and route this dependency through the Vellum API, tool or build adapter.")


def inventory(root: Path) -> dict:
    paths = tracked_files(root)
    texts = {
        path: (root / path).read_text(encoding="utf-8", errors="replace")
        for path in sorted(paths)
        if path not in {"tools/scripts/pulp_ui_deletion_inventory.py",
                        "tools/scripts/test_pulp_ui_deletion_inventory.py"}
        and (not path.startswith("docs/") or path == "docs/status/cli-commands.yaml")
        and not path.startswith(".github/vellum-export-receipt/")
        and (cmake_file(path) or PurePosixPath(path).suffix in TEXT_SUFFIXES)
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

    owned_paths = {path: subsystem(path) for path in texts}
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
            if owner and not target.startswith("$"):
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
        if basenames[name] == 1 and name != "CMakeLists.txt":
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
    if LEDGER not in parsed:
        raise SystemExit(f"inventory error: retirement ledger {LEDGER} is "
                         + (f"not parseable: {unparsed[LEDGER]}" if LEDGER in unparsed
                            else "not a tracked file"))
    for command, args in parsed[LEDGER]:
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

    def add(owner: str, path: str, kind: str, target: str, reference: str) -> None:
        # A consumer that is itself deleted with the same subsystem is not a
        # blocker; a retained file in that subsystem still depends on it.
        if not deletion_candidate(path, owner) or path in {
                "inspect/CMakeLists.txt", "core/view/platform/mac/plugin_view_host_mac.mm"}:
            entries[owner, path, kind, target].add(reference)
            if kind != "reference":
                structured[owner, path].add(reference)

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
        retirement = {retirements[target]} if target in retirements else set()
        if not retirement and path_kind(path) == "test":
            consumers = source_consumers.get(path, [])
            if consumers and all(consumers):
                retirement = set(consumers)
        action, platforms, reason = disposition(path, target, refs, retirement)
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

    return {
        "schema_version": 1,
        "regenerate": COMMAND,
        "scope": [
            "Static direct edges and operational references in tracked checkout files. "
            "Conditional CMake branches are a union of possible configurations.",
            "cmake_link is a target link declaration or a link helper invocation; cmake_use "
            "covers other build and test commands. reference includes metadata and guard matches "
            "and is not proof of a live dependency.",
            "CMake variables use file-local literal alternatives and standard directory anchors. Computed targets, "
            "generated files, downstream repositories and configured transitive closures need host verification.",
            "deletion_paths lists tracked source candidates. Core/render lists only the explicit "
            "2D set, with retained shader, 3D and GPU-pass paths called out separately.",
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
                                                  and PurePosixPath(path).stem in RENDER_HOLD),
            "policy": "Resolve 3D, GPU pass, readback and shared shader code before deleting the "
                      "2D renderer. Preserve the GPU-audio provider on every platform.",
        },
        "retained_view_paths_to_relocate": sorted(
            path for path in paths if path.startswith("core/view/")
            and PurePosixPath(path).stem == "script_inspector_bridge"),
        "unparsed_cmake": unparsed,
        "deletion_paths": {
            owner: sorted(path for path in paths if deletion_candidate(path, owner))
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
    return json.dumps(summary, indent=2, sort_keys=True) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--summary", action="store_true",
                        help="print the counts and full-inventory digest instead of the inventory")
    args = parser.parse_args()
    document = inventory(ROOT)
    full_inventory = render_json(document).encode("utf-8")
    output = render_summary(document, full_inventory).encode("utf-8") if args.summary else full_inventory
    sys.stdout.buffer.write(output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
