#!/usr/bin/env python3
"""Symbol and link census for the editor-host slice (macOS).

Proves, from the built binaries rather than from CMake's description of them:

* no slice executable links Pulp's in-tree canvas, render or view: their link
  maps load no object from those libraries, and the executables neither
  define nor reference a `pulp::view`, `pulp::canvas` or `pulp::render` name;
* the headless executable carries no Vellum, RmlUi, Skia or Dawn symbol and
  loads no such library;
* the Vellum UI library is built from the installed Vellum SDK alone: its link
  map loads nothing from Pulp's tree, and it reaches the mirrored view names
  (`pulp::view` or `vellum::view`, as the SDK spells them) only through
  Vellum's shared libraries;
* no Objective-C class is defined both in an executable and in a library it
  loads.

Every absence is paired with a control on the same instrument that must find
something, so a probe that silently matches nothing fails instead of passing.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from collections.abc import Callable
from pathlib import Path

# A symbol whose own qualified name is in one of those namespaces (including
# its vtable, typeinfo and thunks), as opposed to a pulp::format function that
# merely takes a view type as a parameter.
IN_TREE_UI = re.compile(
    r"^(?:(?:vtable|typeinfo|typeinfo name|VTT|construction vtable|guard variable) for |"
    r"(?:non-)?virtual thunk to )?pulp::(view|canvas|render)::")
# Any mention at all, for the control that the pattern can match.
MENTIONS_UI = re.compile(r"\bpulp::(view|canvas|render)::")
# The Vellum SDK's mirrored units are spelled pulp:: (SDK 0.1.10 and older) or
# vellum:: (later SDKs). A name in them, in one spelling or in either, has the
# same shape as IN_TREE_UI.
_QUALIFIED = (r"^(?:(?:vtable|typeinfo|typeinfo name|VTT|construction vtable|guard variable) for |"
              r"(?:non-)?virtual thunk to )?")
MIRROR_SPELLINGS = ("pulp", "vellum")
MIRROR_UI_ANY = re.compile(_QUALIFIED + r"(?:pulp|vellum)::(view|canvas|render)::")


def mirror_ui(spelling: str) -> re.Pattern:
    return re.compile(_QUALIFIED + re.escape(spelling) + r"::(view|canvas|render)::")


def mirror_spelling(prefix: Path) -> str:
    """The spelling of the SDK's mirror, read from the headers it installs."""
    found = [s for s in MIRROR_SPELLINGS
             if (prefix / "mirror/include" / s / "canvas/canvas.hpp").is_file()]
    if len(found) != 1:
        raise ValueError(f"{prefix}: expected one mirror spelling, found {found or 'none'}")
    return found[0]


def vellum_ui_checks(spelling: str, undefined: list[str], exported: list[str]) -> list[tuple[bool, str]]:
    """The Vellum-side library's symbol checks, for an SDK of `spelling`.

    It must reference the mirror in the SDK's own spelling, so the control
    cannot pass on a library that reached Pulp's view instead. With a vellum::
    SDK any pulp:: UI reference is Pulp's own and fails. It must export no
    mirrored UI symbol in either spelling.
    """
    checks = [(any(mirror_ui(spelling).search(s) for s in undefined),
               f"vellum-ui: control - it references mirrored {spelling}::view names")]
    if spelling != "pulp":
        pulp_refs = [s for s in undefined if IN_TREE_UI.search(s)]
        checks.append((not pulp_refs, "vellum-ui: references no pulp::view/canvas/render name"
                       + (f" (first: {pulp_refs[0]})" if pulp_refs else "")))
    leaked = [s for s in exported if MIRROR_UI_ANY.search(s)]
    checks.append((not leaked, "vellum-ui: exports no mirrored UI symbol in either spelling"
                   + (f" (first: {leaked[0]})" if leaked else "")))
    return checks
UI_STACK = re.compile(r"vellum|\bRml::|\bSk[A-Z]\w*|\bsk_|\bwgpu|\bdawn", re.IGNORECASE)
IN_TREE_UI_OBJECTS = re.compile(
    r"/(libpulp-(view|canvas|render)[\w-]*\.a|core/(view|canvas|render)/)"
)

failures: list[str] = []


def check(ok: bool, what: str) -> None:
    print(("ok: " if ok else "FAIL: ") + what)
    if not ok:
        failures.append(what)


def run(*args: str, input: str | None = None) -> str:
    return subprocess.run(args, input=input, check=True, capture_output=True, text=True, encoding="utf-8",
                          errors="replace").stdout


NM_LINE = re.compile(r"^\s*(?:([0-9a-f]+)\s+)?[A-Za-z]\s+(.+)$")
IMPORT_SOURCE = re.compile(r"\(undefined\).*?\bexternal\s+(.+) \(from (.+)\)$")
MIRROR_IMAGE = re.compile(r"^libvellum-(?:mirror-view-core|skia-dawn-provider)(?:-[^.]+)?(?:\.dylib)?$")
MAP_OBJECT = re.compile(r"^\[\s*(\d+)\]\s+(.+)$")
MAP_SYMBOL = re.compile(r"^(0x[0-9a-fA-F]+)\s+0x[0-9a-fA-F]+\s+\[\s*(\d+)\]\s+")


def symbols(binary: Path, *, defined: bool, exported_only: bool = False) -> list[str]:
    """Demangled symbol names. `exported_only` keeps external definitions."""
    flags = ["-U"] if defined else ["-u"]
    if exported_only:
        flags.append("-g")
    names = []
    for line in run("nm", "-C", *flags, str(binary)).splitlines():
        line = line.rstrip()
        if not line:
            continue
        match = NM_LINE.match(line) if defined else None
        names.append(match.group(2) if match else line.strip())
    return names


def linked_libraries(binary: Path) -> list[str]:
    return [line.split(" (")[0].strip() for line in run("otool", "-L", str(binary)).splitlines()[1:]]


def map_inputs(lines: list[str]) -> dict[str, str]:
    inputs, inside = {}, False
    for line in lines:
        if line.startswith("# Object files:"):
            inside = True
            continue
        if inside and line.startswith("# "):
            break
        if inside and (match := MAP_OBJECT.match(line)):
            inputs[match[1]] = match[2]
    return inputs


def map_objects(link_map: Path) -> list[str]:
    lines = link_map.read_text(encoding="utf-8", errors="replace").splitlines()
    return list(map_inputs(lines).values())


def definition_source(symbol: str, exe: Path, link_map: Path) -> str:
    addresses = set()
    for line in run("nm", "-C", "-U", str(exe)).splitlines():
        match = NM_LINE.match(line.rstrip())
        if match and match[1] and match[2] == symbol:
            addresses.add(int(match[1], 16))
    lines = link_map.read_text(encoding="utf-8", errors="replace").splitlines()
    inputs = map_inputs(lines)
    sources = set()
    for line in lines:
        if line.startswith("# Dead Stripped Symbols:"):
            break
        match = MAP_SYMBOL.match(line)
        if match and int(match[1], 16) in addresses and match[2] in inputs:
            sources.add(inputs[match[2]])
    return ", ".join(sorted(sources)) or "no matching link-map object"


def import_sources(exe: Path) -> list[tuple[str, str]]:
    imports = [match.groups() for line in run("nm", "-m", "-u", str(exe)).splitlines()
               if (match := IMPORT_SOURCE.search(line))]
    if not imports:
        return []
    # Apple's nm keeps Mach-O names mangled in -m output even with -C.
    # Remove the Mach-O prefix from C++ names before c++filt demangles them.
    names = [name[1:] if name.startswith("__Z") else name for name, _ in imports]
    demangled = run("c++filt", "-n", input="\n".join(names) + "\n").splitlines()
    return [(name, source) for name, (_, source) in zip(demangled, imports, strict=True)]


def mirror_image_checks(exe_libs: list[str], ui_imports: list[tuple[str, str]],
                        spelling: str) -> list[tuple[bool, str]]:
    # Older SDKs export view-core as a dylib. The combined macOS SDK exports
    # its symbols from the provider. The import ordinal names the actual image.
    direct = [lib for lib in exe_libs
              if "vellum-mirror" in Path(lib).name or MIRROR_IMAGE.fullmatch(Path(lib).name)]
    view_symbol = re.compile(_QUALIFIED + re.escape(spelling) + r"::view::")
    bindings = [(symbol, source) for symbol, source in ui_imports if view_symbol.search(symbol)]
    wrong = [(symbol, source) for symbol, source in bindings
             if not MIRROR_IMAGE.fullmatch(Path(source).name)]
    detail = ", ".join(f"{symbol} from {source}" for symbol, source in wrong[:3])
    return [
        (not direct, "vellum: does not load Vellum mirror or provider images directly"
         + (f" (first: {direct[0]})" if direct else "")),
        (bool(bindings) and not wrong, "vellum-ui: binds mirrored UI symbols from the installed SDK"
         + (f" ({detail})" if detail else "")),
    ]


def objc_classes(binary: Path) -> set[str]:
    out = run("nm", "-U", str(binary))
    return {m.group(1) for m in re.finditer(r"_OBJC_CLASS_\$_(\w+)", out)}


def census_executable(name: str, exe: Path, link_map: Path) -> None:
    defined = symbols(exe, defined=True)
    undefined = symbols(exe, defined=False)
    check(any("pulp::format::" in s for s in defined + undefined),
          f"{name}: control - the census sees pulp::format symbols")
    check(any(MENTIONS_UI.search(s) for s in defined),
          f"{name}: control - the census sees view types in Processor's legacy UI virtuals")
    offenders = [s for s in defined if IN_TREE_UI.search(s)]
    check_no_symbols(f"{name}: defines no pulp::view/canvas/render symbol", offenders,
                     lambda symbol: definition_source(symbol, exe, link_map))
    imports = [s for s in undefined if IN_TREE_UI.search(s)]
    check_no_symbols(f"{name}: references no pulp::view/canvas/render symbol", imports,
                     lambda symbol: dict(import_sources(exe)).get(symbol, "unknown import image"))
    objects = map_objects(link_map)
    check(any("pulp-format-core" in o for o in objects),
          f"{name}: control - the link map lists pulp-format-core objects")
    offenders = [o for o in objects if IN_TREE_UI_OBJECTS.search(o)]
    check(not offenders, f"{name}: links no object from Pulp's canvas/render/view"
          + (f" (first: {offenders[0]})" if offenders else ""))

    if name == "headless":
        check(any("pulp::slice::" in s for s in defined + undefined),
              "headless: control - the census sees the slice's own symbols")
        check_no_symbols("headless: defines no Vellum, RmlUi, Skia or Dawn symbol",
                         [s for s in defined if UI_STACK.search(s.removeprefix("_"))],
                         lambda symbol: definition_source(symbol, exe, link_map))
        check_no_symbols("headless: imports no Vellum, RmlUi, Skia or Dawn symbol",
                         [s for s in undefined if UI_STACK.search(s.removeprefix("_"))],
                         lambda symbol: dict(import_sources(exe)).get(symbol, "unknown import image"))
        libs = linked_libraries(exe)
        check(any("libc++" in lib for lib in libs), "headless: control - otool lists libc++")
        offenders = [lib for lib in libs if UI_STACK.search(lib)]
        check(not offenders, "headless: loads no UI library"
              + (f" (first: {offenders[0]})" if offenders else ""))


def check_no_symbols(what: str, offenders: list[str], source: Callable[[str], str]) -> None:
    if offenders:
        first = offenders[0]
        what += f" (first: {first} from {source(first)})"
    check(not offenders, what)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--headless", type=Path, required=True)
    parser.add_argument("--vellum", type=Path, required=True)
    parser.add_argument("--rmlui", type=Path, required=True)
    parser.add_argument("--vellum-ui", type=Path, required=True, help="the Vellum-side shared library")
    parser.add_argument("--map-dir", type=Path, required=True)
    parser.add_argument("--vellum-prefix", type=Path, required=True)
    args = parser.parse_args()

    for name, exe in (("headless", args.headless), ("vellum", args.vellum), ("rmlui", args.rmlui)):
        census_executable(name, exe, args.map_dir / f"{exe.name}.map")

    # The Vellum executable reaches Vellum only through the slice's UI library.
    vellum_libs = linked_libraries(args.vellum)
    check(any("pulp-slice-vellum-ui" in lib for lib in vellum_libs),
          "vellum: loads the Vellum-side UI library")
    rmlui_libs = linked_libraries(args.rmlui)
    check(any("vellum-rmlui-core" in lib for lib in rmlui_libs), "rmlui: loads VellumRmlUi::Core")

    # The Vellum-side library is built from the installed SDK alone.
    try:
        spelling = mirror_spelling(args.vellum_prefix)
    except ValueError as error:
        check(False, f"vellum-ui: the SDK's mirror spelling is known ({error})")
        spelling = ""
    else:
        check(True, f"vellum-ui: the SDK's mirror is spelled {spelling}::")
    ui_undefined = symbols(args.vellum_ui, defined=False)
    ui_exported = symbols(args.vellum_ui, defined=True, exported_only=True)
    check(any(s.startswith("slice_vellum_ui::") for s in ui_exported),
          "vellum-ui: control - it exports its own boundary")
    # Inline mirror functions it instantiates are local (hidden) copies; what
    # must not happen is exporting one, which another image could bind to.
    if spelling:
        for ok, what in (vellum_ui_checks(spelling, ui_undefined, ui_exported)
                         + mirror_image_checks(vellum_libs, import_sources(args.vellum_ui), spelling)):
            check(ok, what)
    ui_objects = map_objects(args.map_dir / f"{args.vellum_ui.name}.map")
    check(any("knob_panel" in o for o in ui_objects), "vellum-ui: control - its link map lists knob_panel")
    pulp_objects = [o for o in ui_objects if re.search(r"/libpulp-[\w-]+\.a|/core/", o)]
    check(not pulp_objects, "vellum-ui: links no object from Pulp's tree"
          + (f" (first: {pulp_objects[0]})" if pulp_objects else ""))

    # No Objective-C class is defined twice in one process.
    sdk_libs = sorted(args.vellum_prefix.rglob("*.dylib"))
    library_classes: set[str] = set()
    for lib in sdk_libs + [args.vellum_ui]:
        if lib.is_symlink():
            continue
        library_classes |= objc_classes(lib)
    check(bool(library_classes), "objc: control - Vellum's libraries define Objective-C classes")
    for name, exe in (("headless", args.headless), ("vellum", args.vellum), ("rmlui", args.rmlui)):
        clash = objc_classes(exe) & library_classes
        check(not clash, f"{name}: defines no Objective-C class a Vellum library also defines"
              + (f" ({sorted(clash)[:3]})" if clash else ""))

    print("PASS" if not failures else f"FAIL ({len(failures)})")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
