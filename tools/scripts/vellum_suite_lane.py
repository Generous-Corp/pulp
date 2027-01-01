#!/usr/bin/env python3
"""The Vellum suite lane: Pulp's retired UI suites, rebuilt against an installed
Vellum-mode SDK.

An SDK built with PULP_UI_FROM_VELLUM_IN_TREE serves Pulp's view, canvas and
2D-renderer names from the Vellum it bundles, and the mode retires Pulp's own
suites for that code (integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake).
The code they tested ships from Vellum's mirror, so the lane rebuilds them
against the installed SDK, respelt to Vellum's names, and runs them.

  account   Check that every suite the mode retires as Pulp-UI code
            (retirement reasons pulp-ui, design-import, view-seam,
            plugin-editor, renderer3d) has exactly one disposition in
            test/vellum-suite-lane/manifest.json, and nothing else does.
            With --gate, also fail while any suite waits (lane-queued,
            split-pending, triage-pending): the flip gate.
  generate  Write a CMake project that builds the manifest's `lane` suites.
            It reads each suite's registration from the
            pulp-vellum-in-tree-retired-suites.json a mode configure with
            tests on writes, so the sources, include directories and
            compile definitions are the registration's own. Sources and the
            test headers they include are copied with the respelling below;
            nothing respelt is checked in.

Respelling: <pulp/{view,canvas,render,state,design}/...> becomes
<vellum/...>, and pulp::{view,canvas,render,state,design} becomes vellum::...
After `using namespace pulp;` a `using namespace vellum;` is added, for code
that spells render:: or canvas:: unqualified.

A lane suite must not include the render unit's surfaces, which the installed
mirror refuses outside a Vellum build, or call Skia directly, which the SDK
keeps inside Vellum's provider. Such a suite is Vellum-side; generate refuses
to put it in the lane.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
RETIRED_LIST = REPO / "integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake"
MANIFEST = REPO / "test/vellum-suite-lane/manifest.json"
MANIFEST_SCHEMA = "pulp.vellum-suite-lane.v1"
REGISTRATIONS_SCHEMA = "pulp.vellum-in-tree-retired-suites.v1"

# The retirement reasons whose subject is Pulp's own UI code, which ships from
# Vellum after the flip.
UI_REASONS = ("pulp-ui", "design-import", "view-seam", "plugin-editor", "renderer3d")

DISPOSITIONS = {
    "lane": "built and run by this lane against the installed SDK",
    "lane-queued": "builds in the lane by the blocker scan; not enabled yet",
    "vellum-side-skia": "calls Skia directly, which the SDK keeps inside Vellum's provider",
    "vellum-side-render": "includes the render unit's surfaces, which the installed mirror refuses",
    "split-pending": "mixes Vellum-served and Pulp-only code; split before the lane takes it",
    "covered-elsewhere": "its subject ships with its own tests elsewhere (the note names where)",
    "not-shipping": "its subject leaves with Pulp's UI and ships nowhere",
    "mis-retired": "tests code Pulp keeps; it returns to Pulp's own run (the note says how)",
    "triage-pending": "not yet read",
}
WAITING = ("lane-queued", "split-pending", "triage-pending")
NEEDS_NOTE = ("covered-elsewhere", "not-shipping", "mis-retired")

# "name|reason", "name|reason:detail", or "name|reason|OPTION" for an entry in
# force only when that CMake option is on (a GPU-only suite).
ENTRY_RE = re.compile(r'^\s*"([^"|]+)\|([a-z0-9-]+)(?::[^"|]*)?(?:\|[A-Z0-9_+]+)?"\s*$', re.M)
RESPELL_INCLUDE = re.compile(r"([<\"])pulp/(view|canvas|render|state|design)/")
RESPELL_NAMESPACE = re.compile(r"\bpulp::(view|canvas|render|state|design)\b")
RESPELL_NAMESPACE_DECL = re.compile(r"\bnamespace\s+pulp::(view|canvas|render|state|design)\b")
USING_PULP = re.compile(r"^(\s*)using namespace pulp;\s*$", re.M)
INCLUDE_RE = re.compile(r'^\s*#\s*(?:include|import)\s*([<"])([^>"]+)[>"]', re.M)

# Headers a lane suite must not include, and the disposition that names why.
RENDER_SURFACE_HEADERS = {
    "pulp/render/gpu_surface.hpp", "pulp/render/skia_surface.hpp", "pulp/render/gpu_compute.hpp",
    "pulp/render/headless_surface.hpp", "pulp/render/render_loop.hpp", "pulp/render/gpu_pass.hpp",
}

# Cases that need something newer than the pinned Vellum sit in
# `#ifndef <guard>`. generate looks for the declaration in the SDK's own header:
# without it, the guard is defined and the suite's cases are named in the log.
# They come back by themselves with the first pin that has it.
NEWER_API = {
    "PULP_LANE_VELLUM_LACKS_EDITOR_CALL_SCOPE":
        ("vellum/view/view_lifecycle.hpp", re.compile(r"^class EditorCallScope\b", re.M)),
}
SKIA_INCLUDE = re.compile(r"^(?:include/(?:core|gpu|effects|utils|ports)/|modules/sk)")
SKIA_CALL = re.compile(r"\bSk[A-Z]\w*(?:::|\s*[({<])")


class LaneError(Exception):
    pass


def retired_ui_suites(list_path: Path = RETIRED_LIST) -> dict[str, str]:
    """Every retired entry whose reason is Pulp-UI code, with its reason key."""
    text = list_path.read_text(encoding="utf-8")
    return {name: key for name, key in ENTRY_RE.findall(text) if key in UI_REASONS}


def load_manifest(path: Path = MANIFEST) -> dict[str, dict]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema") != MANIFEST_SCHEMA:
        raise LaneError(f"{path.name}: schema must be {MANIFEST_SCHEMA}")
    suites = data.get("suites")
    if not isinstance(suites, dict):
        raise LaneError(f"{path.name}: suites must be an object")
    return suites


def account(retired: dict[str, str], manifest: dict[str, dict], gate: bool) -> list[str]:
    """Problems with the manifest's accounting of the retired Pulp-UI suites."""
    errors = []
    for name in sorted(set(retired) - set(manifest)):
        errors.append(f"{name} ({retired[name]}) is retired as Pulp-UI code but has no disposition")
    for name in sorted(set(manifest) - set(retired)):
        errors.append(f"{name} has a disposition but is not a retired Pulp-UI suite (stale entry)")
    for name, entry in sorted(manifest.items()):
        disposition = entry.get("disposition") if isinstance(entry, dict) else None
        if disposition not in DISPOSITIONS:
            errors.append(f"{name}: unknown disposition {disposition!r}")
            continue
        if disposition in NEEDS_NOTE and not entry.get("note"):
            errors.append(f"{name}: {disposition} needs a note naming where or why")
        if gate and disposition in WAITING:
            errors.append(f"{name} is still {disposition}")
    return errors


def counts(manifest: dict[str, dict]) -> dict[str, int]:
    out = {key: 0 for key in DISPOSITIONS}
    for entry in manifest.values():
        out[entry.get("disposition", "")] = out.get(entry.get("disposition", ""), 0) + 1
    return out


# Pulp's audio views (core/view/audio) ship on Vellum as pulp::vellum_audio
# (integrations/pulp-vellum-audio, Pulp::vellum-audio in the SDK). A header with
# a pulp-vellum-audio counterpart is respelt to it, and the suite also sees
# that namespace.
VELLUM_AUDIO_HEADERS = {
    "audio_inspector_panel.hpp": "audio_inspector_panel.hpp",
    "audio_widgets.hpp": "audio_widgets.hpp",
    "eq_curve_view.hpp": "eq_curve_view.hpp",
    "midi_keyboard.hpp": "audio_widgets.hpp",
    "musical_typing.hpp": "musical_typing.hpp",
    "musical_typing_keyboard.hpp": "musical_typing_keyboard.hpp",
    "step_grid_view.hpp": "step_grid_view.hpp",
    "visualizers.hpp": "audio_widgets.hpp",
    "waveform_gpu_primitives.hpp": "waveform_gpu_primitives.hpp",
    "waveform_gpu_render_controller.hpp": "waveform_gpu_render_controller.hpp",
    "waveform_headless_render_backend.hpp": "waveform_headless_render_backend.hpp",
    "waveform_overview_view.hpp": "waveform_view.hpp",
    "waveform_recorder_view.hpp": "waveform_recorder_view.hpp",
}
AUDIO_INCLUDE = re.compile(r"([<\"])pulp/view/(" + "|".join(re.escape(h) for h in VELLUM_AUDIO_HEADERS) + r")([>\"])")


def uses_vellum_audio(text: str) -> bool:
    return bool(AUDIO_INCLUDE.search(text))


def respell(text: str) -> str:
    audio = uses_vellum_audio(text)
    text = AUDIO_INCLUDE.sub(lambda m: f"{m.group(1)}pulp/vellum_audio/{VELLUM_AUDIO_HEADERS[m.group(2)]}{m.group(3)}", text)
    # The legacy source keeps these SVG declarations beside the Pulp audio
    # view. The installed provider exports the same assets from its retained
    # audio namespace, so adapt the declaration while copying an audio suite.
    if audio:
        text = re.sub(r"\bnamespace pulp::view::detail\b",
                      "namespace pulp::vellum_audio::detail", text)
    text = RESPELL_INCLUDE.sub(lambda m: f"{m.group(1)}vellum/{m.group(2)}/", text)
    text = RESPELL_NAMESPACE_DECL.sub(lambda m: f"namespace vellum::{m.group(1)}", text)
    text = RESPELL_NAMESPACE.sub(lambda m: f"vellum::{m.group(1)}", text)
    text = USING_PULP.sub(lambda m: f"{m.group(1)}using namespace pulp;\n{m.group(1)}using namespace vellum;", text)
    # Code inside `namespace pulp {` (or a namespace nested in it) that spells view:: or canvas:: relative to
    # pulp now names Vellum's, through a namespace alias at the top of the block.
    if re.search(r"^\s*namespace pulp(?:::\w+)*\s*\{", text, re.M):
        aliases = [f"namespace {ns} = ::vellum::{ns};" for ns in ("view", "canvas", "render")
                   if re.search(rf"(?<![:\w]){ns}::", text)]
        if aliases:
            text = re.sub(r"^(\s*)namespace pulp(?:::\w+)*\s*\{", lambda m: f"{m.group(0)}\n{m.group(1)}" + " ".join(aliases),
                          text, count=1, flags=re.M)
    if audio:
        text = re.sub(r"^(\s*)using namespace vellum::view;\s*$",
                      lambda m: f"{m.group(1)}using namespace vellum::view;\n{m.group(1)}using namespace pulp::vellum_audio;",
                      text, flags=re.M)
    return text


def blockers(texts: list[str]) -> list[str]:
    """Why a suite cannot build against the installed SDK: the dispositions that apply."""
    found = []
    includes = {inc for text in texts for _, inc in INCLUDE_RE.findall(text)}
    if includes & RENDER_SURFACE_HEADERS:
        found.append("vellum-side-render")
    if any(SKIA_INCLUDE.match(inc) for inc in includes) or any(SKIA_CALL.search(t) for t in texts):
        found.append("vellum-side-skia")
    return found


def missing_api(texts: list[str], sdk_include: Path | None) -> list[str]:
    """The NEWER_API guards `texts` uses whose declaration the SDK does not have."""
    missing = []
    for guard, (header, declaration) in NEWER_API.items():
        if not any(re.search(rf"^#ifndef {guard}$", text, re.M) for text in texts):
            continue
        path = sdk_include / header if sdk_include else None
        if path is None or not path.is_file():
            raise LaneError(f"{guard}: cannot tell what the pinned Vellum has, no {header} in {sdk_include}")
        if not declaration.search(path.read_text(encoding="utf-8")):
            missing.append(guard)
    return missing


def _local_includes(text: str, roots: list[Path]) -> list[Path]:
    """Test-local headers a file includes, found under one of `roots`."""
    out = []
    for _, inc in INCLUDE_RE.findall(text):
        if inc.startswith(("pulp/", "vellum/", "catch2/")):
            continue
        for root in roots:
            candidate = root / inc
            if candidate.is_file():
                out.append(candidate)
                break
    return out


def generate(registrations: Path, manifest: dict[str, dict], out: Path, catch2_source: Path,
             source_dir: Path | None = None, sdk_include: Path | None = None) -> list[str]:
    """Write the lane project into `out`; return the suites it builds."""
    data = json.loads(registrations.read_text(encoding="utf-8"))
    if data.get("schema") != REGISTRATIONS_SCHEMA:
        raise LaneError(f"{registrations.name}: schema must be {REGISTRATIONS_SCHEMA}")
    source_root = Path(source_dir or data["source_dir"])
    test_root = source_root / "test"
    suites = data["suites"]
    lane = sorted(name for name, entry in manifest.items() if entry.get("disposition") == "lane")
    missing = [name for name in lane if name not in suites]
    if missing:
        raise LaneError("lane suites with no recorded registration (not pulp_add_test_suite() "
                        "suites, or not retired in this configure): " + ", ".join(missing))
    if out.exists():
        shutil.rmtree(out)
    overlay = out / "overlay"
    (out / "suites").mkdir(parents=True)
    overlay.mkdir()
    problems = []
    targets = []
    copied: dict[Path, Path] = {}

    def copy_respelt(path: Path, dest: Path, texts: list[str]) -> None:
        text = path.read_text(encoding="utf-8", errors="replace")
        texts.append(text)
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(respell(text), encoding="utf-8")

    for name in lane:
        suite = suites[name]
        if not suite["sources"]:
            problems.append(f"{name}: its registration records no sources")
            continue
        texts: list[str] = []
        sources = []
        roots = [Path(suite["directory"]), test_root, source_root] + \
            [Path(src).parent for src in suite["sources"] if "$<" not in src] + \
            [Path(d) for d in suite["include_dirs"] if "$<" not in d]
        pending = []
        for i, src in enumerate(suite["sources"]):
            if "$<" in src:
                problems.append(f"{name}: source {src} is a generator expression")
                continue
            path = Path(src)
            dest = out / "suites" / name / f"{i}_{path.name}"
            copy_respelt(path, dest, texts)
            sources.append(dest)
            pending.append(path)
        # Test-local headers the sources reach, respelt into one overlay tree
        # that shadows the originals on the include path.
        while pending:
            current = pending.pop()
            for header in _local_includes(current.read_text(encoding="utf-8", errors="replace"), roots):
                if header in copied:
                    continue
                try:
                    rel = header.relative_to(test_root)
                except ValueError:
                    try:
                        rel = header.relative_to(source_root)
                    except ValueError:
                        continue
                copied[header] = overlay / rel
                copy_respelt(header, overlay / rel, texts)
                pending.append(header)
        found = blockers(texts)
        if found:
            problems.append(f"{name}: marked lane, but the scan finds {', '.join(found)}")
        defs = [d for d in suite["compile_definitions"] if "$<" not in d]
        for guard in missing_api(texts, sdk_include):
            defs.append(guard)
            print(f"vellum-suite-lane: NOT RUN: the cases of {name} under {guard}; "
                  "the pinned Vellum is older than they need")
        # Every Pulp test target sees the source root (test/CMakeLists.txt).
        if not any(d.startswith("PULP_SOURCE_DIR=") for d in defs):
            defs.append(f'PULP_SOURCE_DIR="{source_root.as_posix()}"')
        # The copies live elsewhere, so a quoted include that the original
        # resolved beside itself ("sibling.hpp", "../../tools/...") is found
        # through the original's directory instead.
        incs = [d for d in suite["include_dirs"] if "$<" not in d]
        dirs = {Path(src).parent for src in suite["sources"] if "$<" not in src}
        dirs |= {Path(d) for d in suite["include_dirs"] if "$<" not in d}
        for original in sorted(dirs):
            # The respelt copies of headers beside the original come first.
            try:
                shadow = overlay / original.relative_to(test_root)
            except ValueError:
                try:
                    shadow = overlay / original.relative_to(source_root)
                except ValueError:
                    shadow = None
            if shadow is not None and str(shadow) not in incs:
                incs.insert(0, str(shadow))
            if str(original) not in incs:
                incs.append(str(original))
        targets.append({"name": name, "sources": [s.relative_to(out).as_posix() for s in sources],
                        "definitions": defs, "include_dirs": incs,
                        "libraries": suite["libraries"], "test_spec": suite["test_spec"]})
    if problems:
        raise LaneError("\n".join(problems))
    (out / "suites.json").write_text(json.dumps(targets, indent=1) + "\n", encoding="utf-8")
    (out / "CMakeLists.txt").write_text(_lane_cmake(catch2_source, test_root, source_root),
                                        encoding="utf-8")
    return lane


def _lane_cmake(catch2_source: Path, test_root: Path, source_root: Path) -> str:
    return f"""# GENERATED by tools/scripts/vellum_suite_lane.py; do not edit.
cmake_minimum_required(VERSION 3.24)
project(pulp_vellum_suite_lane LANGUAGES C CXX OBJCXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(Pulp CONFIG REQUIRED)
if(NOT PULP_SDK_UI_FROM_VELLUM)
    message(FATAL_ERROR "the Vellum suite lane needs a Vellum-mode Pulp SDK")
endif()
add_subdirectory("{catch2_source.as_posix()}" catch2 EXCLUDE_FROM_ALL)
include(CTest)
# For a trial of suites not yet in the lane: report a suite whose library the
# SDK does not export, and leave that suite out, instead of failing.
option(VELLUM_SUITE_LANE_TRIAL "skip suites the SDK cannot link instead of failing" OFF)
file(READ "${{CMAKE_CURRENT_SOURCE_DIR}}/suites.json" _suites)
string(JSON _count LENGTH "${{_suites}}")
if(_count GREATER 0)
    math(EXPR _last "${{_count}} - 1")
    foreach(_i RANGE ${{_last}})
    string(JSON _name GET "${{_suites}}" ${{_i}} name)
    foreach(_field sources definitions include_dirs libraries)
        set(_${{_field}} "")
        string(JSON _n LENGTH "${{_suites}}" ${{_i}} ${{_field}})
        if(_n GREATER 0)
            math(EXPR _m "${{_n}} - 1")
            foreach(_j RANGE ${{_m}})
                string(JSON _v GET "${{_suites}}" ${{_i}} ${{_field}} ${{_j}})
                list(APPEND _${{_field}} "${{_v}}")
            endforeach()
        endif()
    endforeach()
    list(TRANSFORM _sources PREPEND "${{CMAKE_CURRENT_SOURCE_DIR}}/")
    set(_missing "")
    foreach(_lib IN LISTS _libraries)
        string(REGEX REPLACE "^pulp::|^pulp-" "Pulp::" _sdk "${{_lib}}")
        if(NOT TARGET "${{_sdk}}" AND NOT _lib MATCHES "^Catch2::")
            list(APPEND _missing "${{_sdk}}")
        endif()
    endforeach()
    if(_missing)
        if(VELLUM_SUITE_LANE_TRIAL)
            message(WARNING "lane suite ${{_name}}: skipped, the installed SDK exports no ${{_missing}}")
            continue()
        endif()
        message(SEND_ERROR "lane suite ${{_name}}: the installed SDK exports no ${{_missing}}")
    endif()
    add_executable(${{_name}} ${{_sources}})
    # These two suites decode PNG screenshots directly. Their installed-lane
    # registrations do not carry the grouped target's Apple helper source, so
    # attach it only to the standalone targets that use it.
    if(APPLE AND (_name STREQUAL "pulp-test-auto-ui"
                  OR _name STREQUAL "pulp-test-css-gradient-interpolation"))
        target_sources(${{_name}} PRIVATE
            "{(source_root / 'test/png_rgba_decode_apple.cpp').as_posix()}")
        target_link_libraries(${{_name}} PRIVATE
            "-framework ImageIO" "-framework CoreGraphics" "-framework CoreFoundation")
    endif()
    target_include_directories(${{_name}} PRIVATE
        "${{CMAKE_CURRENT_SOURCE_DIR}}/overlay" ${{_include_dirs}}
        "{test_root.as_posix()}" "{source_root.as_posix()}")
    target_compile_definitions(${{_name}} PRIVATE ${{_definitions}})
    target_link_libraries(${{_name}} PRIVATE Catch2::Catch2WithMain)
    # The registration's libraries, by their installed Pulp:: names (checked above).
    foreach(_lib IN LISTS _libraries)
        string(REGEX REPLACE "^pulp::|^pulp-" "Pulp::" _sdk "${{_lib}}")
        if(TARGET "${{_sdk}}")
            target_link_libraries(${{_name}} PRIVATE "${{_sdk}}")
        endif()
    endforeach()
    foreach(_ui Pulp::view Pulp::canvas Pulp::render Pulp::vellum-audio)
        if(TARGET ${{_ui}})
            target_link_libraries(${{_name}} PRIVATE ${{_ui}})
        endif()
    endforeach()
    string(JSON _spec GET "${{_suites}}" ${{_i}} test_spec)
    if(_spec)
        add_test(NAME ${{_name}} COMMAND ${{_name}} "${{_spec}}")
    else()
        add_test(NAME ${{_name}} COMMAND ${{_name}})
    endif()
        set_tests_properties(${{_name}} PROPERTIES LABELS "vellum-suite-lane" TIMEOUT 300)
    endforeach()
endif()
"""


def _cached_path(build: Path, *names: str) -> Path:
    for line in (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith(tuple(f"{name}:" for name in names)):
            return Path(line.split("=", 1)[1])
    raise LaneError(f"{build}/CMakeCache.txt names no {names[0]}")


def catch2_source_from_cache(build: Path) -> Path:
    return _cached_path(build, "Catch2_SOURCE_DIR", "catch2_SOURCE_DIR")


def sdk_include_from_cache(build: Path) -> Path:
    # <sdk>/lib/cmake/Vellum holds the package, <sdk>/mirror/include its headers.
    return _cached_path(build, "Vellum_DIR").parents[2] / "mirror/include"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    acc = sub.add_parser("account")
    acc.add_argument("--manifest", type=Path, default=MANIFEST)
    acc.add_argument("--retired-list", type=Path, default=RETIRED_LIST)
    acc.add_argument("--gate", action="store_true",
                     help="also fail while any suite is lane-queued, split-pending or triage-pending")
    gen = sub.add_parser("generate")
    gen.add_argument("--registration-build", type=Path, required=True,
                     help="a PULP_UI_FROM_VELLUM_IN_TREE build configured with tests on")
    gen.add_argument("--manifest", type=Path, default=MANIFEST)
    gen.add_argument("--out", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        if args.command == "account":
            manifest = load_manifest(args.manifest)
            errors = account(retired_ui_suites(args.retired_list), manifest, args.gate)
            summary = ", ".join(f"{k} {v}" for k, v in counts(manifest).items() if v)
            if errors:
                for error in errors:
                    print(f"vellum-suite-lane: ERROR: {error}")
                return 1
            print(f"vellum-suite-lane: {len(manifest)} retired Pulp-UI suites accounted ({summary})")
            return 0
        build = args.registration_build
        lane = generate(build / "pulp-vellum-in-tree-retired-suites.json", load_manifest(args.manifest),
                        args.out, catch2_source_from_cache(build), sdk_include=sdk_include_from_cache(build))
        print(f"vellum-suite-lane: generated {len(lane)} lane suites in {args.out}")
        return 0
    except (LaneError, OSError, json.JSONDecodeError, KeyError) as error:
        print(f"vellum-suite-lane: ERROR: {error}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
