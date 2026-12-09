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
import struct
import subprocess
import sys
import tempfile
from collections import defaultdict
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


# An operator token can end just before the '<' that starts its template arguments.
QUALIFIED_NAME_TOKEN = re.compile(r"(?<=::operator)(\(\)|<=>|<<=?|>>=?|[<>]=?)\s*(?=[<(])|.")


def qualified_symbol(name: str) -> str:
    """Find the qualified name when a demangled function template includes its return type."""
    angle_depth = paren_depth = start = 0
    for token in QUALIFIED_NAME_TOKEN.finditer(name):
        if token[1] is not None:
            continue
        char = token[0]
        index = token.start()
        if char == "(" and angle_depth == paren_depth == 0:
            candidate = name[start:index]
            if start and candidate.endswith(">"):
                return candidate
            if candidate != "decltype":
                break
        if char == "<" and not paren_depth:
            angle_depth += 1
        elif char == ">" and angle_depth and not paren_depth:
            angle_depth -= 1
        elif char == "(":
            paren_depth += 1
        elif char == ")" and paren_depth:
            paren_depth -= 1
        elif char.isspace() and angle_depth == paren_depth == 0:
            start = index + 1
    return name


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
    checks = [(any(mirror_ui(spelling).search(qualified_symbol(s)) for s in undefined),
               f"vellum-ui: control - it references mirrored {spelling}::view names")]
    if spelling != "pulp":
        pulp_refs = [s for s in undefined if IN_TREE_UI.search(qualified_symbol(s))]
        checks.append((not pulp_refs, "vellum-ui: references no pulp::view/canvas/render name"
                       + (f" (first: {pulp_refs[0]})" if pulp_refs else "")))
    leaked = [s for s in exported if MIRROR_UI_ANY.search(qualified_symbol(s))]
    checks.append((not leaked, "vellum-ui: exports no mirrored UI symbol in either spelling"
                   + (f" (first: {leaked[0]})" if leaked else "")))
    return checks


# dyld Header::forEachLinkedDylib skips LC_LAZY_LOAD_DYLIB when assigning ordinals.
DYLIB_LOAD_COMMANDS = {"LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB",
                       "LC_LOAD_UPWARD_DYLIB"}


def load_command_paths(output: str) -> tuple[list[str], list[str], str | None]:
    """Read the ordinal-ordered dependencies, runpaths and install name."""
    dylibs, rpaths = [], []
    install_name = None
    for block in re.split(r"^Load command \d+$", output, flags=re.MULTILINE)[1:]:
        command = re.search(r"^\s*cmd (\S+)$", block, flags=re.MULTILINE)
        kind = command[1] if command else ""
        if kind == "LC_DYLD_ENVIRONMENT":
            raise ValueError("cannot verify load paths with LC_DYLD_ENVIRONMENT")
        if kind not in DYLIB_LOAD_COMMANDS and kind not in ("LC_RPATH", "LC_ID_DYLIB"):
            continue
        field = "path" if kind == "LC_RPATH" else "name"
        path = re.search(rf"^\s*{field} (.+) \(offset \d+\)$", block, flags=re.MULTILINE)
        if path is None:
            raise ValueError(f"cannot read {field} from {kind}")
        if kind == "LC_ID_DYLIB":
            if install_name is not None:
                raise ValueError("multiple LC_ID_DYLIB commands")
            install_name = path[1]
        else:
            (rpaths if kind == "LC_RPATH" else dylibs).append(path[1])
    return dylibs, rpaths, install_name


def chained_imports(data: bytes) -> list[tuple[str, int]]:
    """Read raw symbol names and library ordinals from the chained import table."""
    header = struct.Struct("<7I")
    if len(data) < header.size:
        raise ValueError("truncated chained fixups header")
    version, starts, imports, symbols, count, form, compression = header.unpack_from(data)
    record = {1: "<I", 2: "<Ii", 3: "<Qq"}.get(form)
    if version != 0 or compression != 0 or record is None:
        raise ValueError("unsupported chained fixup import format")
    row = struct.Struct(record)
    if not header.size <= starts < imports <= imports + count * row.size <= symbols <= len(data):
        raise ValueError("invalid chained fixup import table bounds")

    targets = []
    for fields in row.iter_unpack(data[imports:imports + count * row.size]):
        bits = fields[0]
        # The 8- and 16-bit formats reserve the high values for special ordinals.
        width = 16 if form == 3 else 8
        ordinal = bits & ((1 << width) - 1)
        if ordinal > (1 << width) - 16:
            ordinal -= 1 << width
        name_offset = bits >> (32 if form == 3 else 9)
        start = symbols + name_offset
        end = data.find(b"\0", start)
        if end <= start:
            raise ValueError("invalid chained fixup symbol name")
        targets.append((data[start:end].decode("utf-8"), ordinal))
    return targets


CHAINED_FIXUPS_COMMAND = re.compile(
    r"^\s*cmd LC_DYLD_CHAINED_FIXUPS\n\s*cmdsize 16\n"
    r"\s*dataoff (\d+)\n\s*datasize (\d+)$", re.MULTILINE)
CHAIN_DETAIL = re.compile(
    r"\s*0x[0-9a-fA-F]+:\s+raw: 0x[0-9a-fA-F]+\s+"
    r"(rebase|auth-rebase|bind|auth-bind): \((.*)\)")


def chained_bindings(binary: Path, arch: str, load_commands: str) -> dict[str, set[int]]:
    """Use dyld_info to walk the live chains, then map target indexes to numeric ordinals."""
    commands = CHAINED_FIXUPS_COMMAND.findall(load_commands)
    if len(commands) != 1 or re.search(r"^\s*cmd LC_DYLD_INFO(?:_ONLY)?$", load_commands, re.MULTILINE):
        raise ValueError("expected standalone LC_DYLD_CHAINED_FIXUPS metadata")
    offset, size = map(int, commands[0])
    with binary.open("rb") as image:
        if image.read(4) != b"\xcf\xfa\xed\xfe":
            raise ValueError("expected a thin little-endian 64-bit Mach-O image")
        if offset < 32 or size > image.seek(0, 2) - offset:
            raise ValueError("invalid chained fixup data range")
        image.seek(offset)
        targets = chained_imports(image.read(size))

    lines = run("xcrun", "dyld_info", "-arch", arch, "-fixup_chain_details", str(binary)).splitlines()
    if len(lines) < 2 or lines[0] != f"{binary} [{arch}]:" or lines[1].strip() != "-fixup_chain_details:":
        raise ValueError("unrecognized dyld_info chained fixup output")
    bindings: dict[str, set[int]] = defaultdict(set)
    for line in lines[2:]:
        if not line.strip():
            continue
        match = CHAIN_DETAIL.fullmatch(line)
        if match is None:
            raise ValueError(f"unrecognized dyld_info fixup row: {line.strip()}")
        if match[1] in ("bind", "auth-bind"):
            # Xcode 15 prints ordinal in hex without a 0x prefix.
            indexes = re.findall(r"(?:^|[,\s])(?:bindOrdinal: (0x[0-9a-fA-F]+)|"
                                 r"ordinal:\s*([0-9a-fA-F]+))(?=[,\s]|$)", match[2])
            if len(indexes) != 1 or (index := int("".join(indexes[0]), 16)) >= len(targets):
                raise ValueError("invalid dyld_info bind target index")
            name, ordinal = targets[index]
            bindings[name].add(ordinal)
    return bindings


def fixup_load_commands(fixups: dict[str, set[int]], dylibs: list[str]) -> dict[str, str | None]:
    bindings = {}
    for name, ordinals in fixups.items():
        ordinal = next(iter(ordinals))
        bindings[name] = dylibs[ordinal - 1] if len(ordinals) == 1 and 0 < ordinal <= len(dylibs) else None
    return bindings


def load_path_suffix(entry: str, token: str) -> Path:
    suffix = entry.removeprefix(token + "/")
    if not suffix or suffix.startswith(("/", "@")):
        raise ValueError(f"unsupported Mach-O load path {entry!r}")
    return Path(suffix)


def expand_load_path(entry: str, loader: Path, executable: Path, *, rpath: bool = False) -> Path:
    for token, image in (("@loader_path", loader), ("@executable_path", executable)):
        if rpath and entry == token:
            return image.absolute().parent
        if entry.startswith(token + "/"):
            return image.absolute().parent / load_path_suffix(entry, token)
    path = Path(entry)
    if not path.is_absolute():
        raise ValueError(f"unsupported Mach-O load path {entry!r} in {loader}")
    return path


def dependency_candidates(install_name: str, loader: Path, executable: Path,
                          runpaths: list[Path]) -> list[Path]:
    if install_name.startswith("@rpath/"):
        leaf = load_path_suffix(install_name, "@rpath")
        return [entry / leaf for entry in runpaths]
    return [expand_load_path(install_name, loader, executable)]


def unique_disk_image(install_name: str, candidates: list[Path]) -> Path | None:
    image = None
    possible_cache_image = None
    for candidate in candidates:
        if candidate.is_file():
            resolved = candidate.resolve()
            if possible_cache_image is not None:
                raise ValueError(f"{install_name}: earlier runpath candidate may be in the dyld shared cache"
                                 f" ({possible_cache_image})")
            if image is not None and image != resolved:
                raise ValueError(f"ambiguous Mach-O load identity for {install_name}")
            image = resolved
        elif image is None and system_library(str(candidate)):
            # A missing file under a system root can still win this lookup.
            possible_cache_image = candidate
    return image


def system_library(path: str) -> bool:
    if not Path(path).is_absolute():
        return False
    resolved = Path(path).resolve()
    return any(resolved.is_relative_to(root) for root in ("/usr/lib", "/System/Library"))


def verify_load_identities(executable: Path, arch: str) -> None:
    """Reject competing image identities at startup, assuming the stock system cache."""
    claims: dict[str, set[Path]] = defaultdict(set)
    lookups: list[tuple[str, set[str], Path]] = []
    visited: set[tuple[Path, tuple[Path, ...]]] = set()
    images_by_file: dict[tuple[int, int], Path] = {}

    def visit(loader: Path, inherited: tuple[Path, ...], ancestors: frozenset[Path]) -> None:
        if loader in ancestors or (loader, inherited) in visited:
            return
        visited.add((loader, inherited))
        if images_by_file.setdefault(file_identity(loader), loader) != loader:
            raise ValueError(f"cannot verify loader paths through hard links to {loader}")
        libs, rpaths, install_name = load_command_paths(
            run("otool", "-arch", arch, "-l", str(loader)))
        if loader != executable:
            if install_name is None:
                raise ValueError(f"cannot read LC_ID_DYLIB from {loader}")
            claims[install_name].add(loader)
            claims[str(loader)].add(loader)
        local = [expand_load_path(entry, loader, executable, rpath=True) for entry in rpaths]
        search = list(dict.fromkeys([*local, *inherited]))
        for lib in libs:
            candidates = dependency_candidates(lib, loader, executable, search)
            image = unique_disk_image(lib, candidates)
            keys = {str(path) for path in candidates} | {str(path.resolve()) for path in candidates}
            if system_library(lib) and (image is None or system_library(str(image))):
                lookups.append((lib, keys, Path(lib).resolve()))
                continue
            if image is None:
                raise ValueError(f"cannot verify dependency {lib} of {loader}")
            if lib.startswith("@rpath/"):
                # dyld can reuse an already loaded install name before searching LC_RPATH.
                keys.add(lib)
                claims[lib].add(image)
            lookups.append((lib, keys, image))
            visit(image, tuple(search), ancestors | {loader})

    visit(executable, (), frozenset())
    for lib, keys, image in lookups:
        if any(claims[key] - {image} for key in keys):
            raise ValueError(f"ambiguous Mach-O load identity for {lib}")


def sdk_image(path: Path | None, sdk_root: Path) -> bool:
    return path is not None and sdk_root in path.parents


def mirror_binding_checks(
    spelling: str,
    undefined: dict[str, str],
    bindings: dict[str, str | None],
    resolved: dict[str, Path | None],
    sdk_root: Path,
    exports: dict[Path, set[str]],
) -> tuple[list[tuple[bool, str]], set[Path]]:
    """Check every mirrored undefined name against the exports of its bound file."""
    pattern = mirror_ui(spelling)
    control = any(pattern.search(qualified_symbol(name)) for name in undefined.values())
    bad = []
    providers = set()
    for raw, name in undefined.items():
        if not MIRROR_UI_ANY.search(qualified_symbol(name)):
            continue
        image = bindings.get(raw)
        path = resolved.get(image) if image is not None else None
        if image is None:
            reason = "no unique positive dylib ordinal in dyld fixups"
        elif path is None:
            reason = f"{image} could not be resolved"
        elif not sdk_image(path, sdk_root):
            reason = f"{path} is outside the installed SDK"
        elif raw not in exports.get(path, set()):
            reason = f"{path} has no direct strong export for it"
        else:
            providers.add(path)
            continue
        bad.append(f"{name} [{raw}]: {reason}")
    return [
        (control, f"vellum-ui: control - it imports mirrored {spelling}:: names"),
        (
            control and not bad,
            "vellum-ui: every mirrored import binds to an installed Vellum SDK library that exports it"
            + (f" (first: {bad[0]})" if bad else ""),
        ),
    ], providers


def file_identity(path: Path) -> tuple[int, int]:
    info = path.stat()
    return info.st_dev, info.st_ino


def direct_provider_check(executable_libraries: dict[str, Path | None],
                          providers: set[Path]) -> tuple[bool, str]:
    identities = {file_identity(path) for path in providers}
    direct = [lib for lib, path in executable_libraries.items()
              if "vellum-mirror" in lib or (path is not None and file_identity(path) in identities)]
    if direct:
        return False, f"vellum: loads no mirror provider directly (first: {direct[0]})"
    # System libraries can exist only in the dyld shared cache. An unresolved
    # non-system path leaves an alias to an SDK image unverified.
    unresolved = [lib for lib, path in executable_libraries.items()
                  if path is None and not system_library(lib)]
    if unresolved:
        return False, f"vellum: cannot verify direct dependency {unresolved[0]}"
    return True, "vellum: loads no mirror provider directly"


UI_STACK = re.compile(r"vellum|\bRml::|\bSk[A-Z]\w*|\bsk_|\bwgpu|\bdawn", re.IGNORECASE)
IN_TREE_UI_OBJECTS = re.compile(
    r"/(libpulp-(view|canvas|render)[\w-]*\.a|core/(view|canvas|render)/)"
)

failures: list[str] = []


def check(ok: bool, what: str) -> None:
    print(("ok: " if ok else "FAIL: ") + what)
    if not ok:
        failures.append(what)


def run(*args: str) -> str:
    return subprocess.run(args, check=True, capture_output=True, text=True, encoding="utf-8",
                          errors="replace").stdout


NM_LINE = re.compile(r"^\s*(?:[0-9a-f]+\s+)?([A-Za-z])\s+(.+)$")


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


def demangle(names: list[str]) -> dict[str, str]:
    output = subprocess.run(["c++filt"], input="\n".join(names), check=True,
                            capture_output=True, text=True, encoding="utf-8").stdout.splitlines()
    return dict(zip(names, output, strict=True))


def export_uleb(data: bytes, offset: int, limit: int) -> tuple[int, int]:
    value = 0
    for shift in range(0, 64, 7):
        if offset >= limit or (shift == 63 and data[offset] > 1):
            raise ValueError("invalid ULEB128 in Mach-O export trie")
        byte = data[offset]
        offset += 1
        value |= (byte & 0x7f) << shift
        if byte < 0x80:
            return value, offset
    raise ValueError("invalid ULEB128 in Mach-O export trie")


def direct_trie_exports(data: bytes) -> set[str]:
    """Read export flags from the trie, where weak and thread-local can coexist."""
    strong = set()
    names = set()
    nodes = {}
    pending = [(0, b"")]
    while pending:
        start, prefix = pending.pop()
        if start in nodes:
            raise ValueError("repeated node in Mach-O export trie")
        size, cursor = export_uleb(data, start, len(data))
        end = cursor + size
        if end >= len(data):
            raise ValueError("invalid terminal bounds in Mach-O export trie")
        if size:
            if not prefix or prefix in names:
                raise ValueError("invalid or duplicate name in Mach-O export trie")
            names.add(prefix)
            flags, cursor = export_uleb(data, cursor, end)
            # Only the kind bits may be set for a direct strong definition.
            # Regular, thread-local and absolute exports each carry one value.
            if flags in (0, 1, 2):
                _, cursor = export_uleb(data, cursor, end)
                if cursor != end:
                    raise ValueError("invalid definition in Mach-O export trie")
                strong.add(prefix.decode("utf-8"))

        children = data[end]
        cursor = end + 1
        labels = []
        for _ in range(children):
            edge_end = data.find(b"\0", cursor)
            if edge_end <= cursor:
                raise ValueError("invalid edge in Mach-O export trie")
            label = data[cursor:edge_end]
            if any(label.startswith(other) or other.startswith(label) for other in labels):
                raise ValueError("overlapping edges in Mach-O export trie")
            labels.append(label)
            child, cursor = export_uleb(data, edge_end + 1, len(data))
            pending.append((child, prefix + label))
        nodes[start] = cursor

    previous_end = 0
    for start, end in sorted(nodes.items()):
        if start < previous_end:
            raise ValueError("overlapping nodes in Mach-O export trie")
        previous_end = end
    return strong


def strong_exports(binary: Path, arch: str) -> set[str]:
    with binary.open("rb") as image:
        magic = image.read(4)
    if magic in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        with tempfile.TemporaryDirectory() as directory:
            thin = Path(directory) / binary.name
            run("xcrun", "lipo", "-thin", arch, str(binary), "-output", str(thin))
            return strong_exports(thin, arch)
    if magic != b"\xcf\xfa\xed\xfe":
        raise ValueError(f"expected little-endian 64-bit Mach-O export metadata in {binary}")

    commands = run("otool", "-arch", arch, "-l", str(binary))
    ranges = set()
    for block in re.split(r"^Load command \d+$", commands, flags=re.MULTILINE)[1:]:
        command = re.search(r"^\s*cmd (\S+)$", block, flags=re.MULTILINE)
        kind = command[1] if command else ""
        if kind == "LC_DYLD_EXPORTS_TRIE":
            field = "data"
        elif kind in ("LC_DYLD_INFO", "LC_DYLD_INFO_ONLY"):
            field = "export_"
        else:
            continue
        match = re.search(rf"^\s*{field}off (\d+)\n\s*{field}size (\d+)$", block, flags=re.MULTILINE)
        if match is None:
            raise ValueError(f"cannot read export trie range from {kind} in {binary}")
        offset, size = map(int, match.groups())
        if size:
            ranges.add((offset, size))
    if len(ranges) != 1:
        raise ValueError(f"expected one Mach-O export trie range in {binary}")
    offset, size = ranges.pop()
    with binary.open("rb") as image:
        if offset < 32 or size > image.seek(0, 2) - offset:
            raise ValueError(f"invalid Mach-O export trie range in {binary}")
        image.seek(offset)
        return direct_trie_exports(image.read(size))


def audit_mirror_bindings(spelling: str, ui: Path, executable: Path, sdk_prefix: Path) -> None:
    executable = executable.resolve()
    archs = run("xcrun", "lipo", "-archs", str(executable)).split()
    if len(archs) != 1 or run("xcrun", "lipo", "-archs", str(ui)).split() != archs:
        raise ValueError("expected the executable and UI library to share one architecture")
    arch = archs[0]
    ui_header = run("otool", "-hv", str(ui)).split()
    exe_header = run("otool", "-hv", str(executable)).split()
    if "TWOLEVEL" not in ui_header or any("FORCE_FLAT" in h for h in (ui_header, exe_header)):
        raise ValueError("expected two-level namespace bindings for the UI library")

    exe_libs, exe_rpaths, _ = load_command_paths(run("otool", "-l", str(executable)))
    exe_search = [expand_load_path(entry, executable, executable, rpath=True) for entry in exe_rpaths]
    direct = {lib: unique_disk_image(lib, dependency_candidates(lib, executable, executable, exe_search))
              for lib in exe_libs}
    ui_identity = file_identity(ui)
    ui_paths = {path for path in direct.values()
                if path is not None and file_identity(path) == ui_identity}
    if len(ui_paths) != 1:
        raise ValueError(f"expected a unique resolved direct dependency for {ui} in {executable}")
    ui = ui_paths.pop()

    ui_commands = run("otool", "-l", str(ui))
    ui_libs, ui_rpaths, _ = load_command_paths(ui_commands)
    # Each LC_RPATH expands relative to the image that contributed it.
    search = [expand_load_path(entry, ui, executable, rpath=True) for entry in ui_rpaths] + exe_search
    fixups = chained_bindings(ui, arch, ui_commands)
    bindings = fixup_load_commands(fixups, ui_libs)
    # The undefined symbol table helps detect missing fixup evidence. It can
    # also omit names that are still present in dyld's chains.
    raw_names = dict.fromkeys(run("nm", "-u", str(ui)).splitlines() + list(fixups))
    undefined = demangle(list(raw_names))
    bound_images = {bindings.get(raw) for raw, name in undefined.items()
                    if MIRROR_UI_ANY.search(qualified_symbol(name))}
    resolved = {lib: unique_disk_image(lib, dependency_candidates(lib, ui, executable, search))
                for lib in bound_images if lib is not None}
    sdk_root = sdk_prefix.resolve()
    exports = {path: strong_exports(path, arch)
               for path in set(resolved.values()) if sdk_image(path, sdk_root)}

    binding, providers = mirror_binding_checks(spelling, undefined, bindings, resolved, sdk_root, exports)
    direct_check = direct_provider_check(direct, providers)
    if all(ok for ok, _ in binding) and direct_check[0]:
        verify_load_identities(executable, arch)
    for ok, what in binding:
        check(ok, what)
    check(*direct_check)


def linked_libraries(binary: Path) -> list[str]:
    return [line.rsplit(" (", 1)[0].strip() for line in run("otool", "-L", str(binary)).splitlines()[1:]]


def map_objects(link_map: Path) -> list[str]:
    objects, inside = [], False
    for line in link_map.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("# Object files:"):
            inside = True
            continue
        if inside and line.startswith("# "):
            break
        if inside and line.startswith("["):
            objects.append(line.split("]", 1)[1].strip())
    return objects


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
    offenders = [s for s in defined if IN_TREE_UI.search(qualified_symbol(s))]
    check(not offenders, f"{name}: defines no pulp::view/canvas/render symbol"
          + (f" (first: {offenders[0]})" if offenders else ""))
    check(not any(IN_TREE_UI.search(qualified_symbol(s)) for s in undefined),
          f"{name}: references no pulp::view/canvas/render symbol")
    objects = map_objects(link_map)
    check(any("pulp-format-core" in o for o in objects),
          f"{name}: control - the link map lists pulp-format-core objects")
    offenders = [o for o in objects if IN_TREE_UI_OBJECTS.search(o)]
    check(not offenders, f"{name}: links no object from Pulp's canvas/render/view"
          + (f" (first: {offenders[0]})" if offenders else ""))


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

    # The headless binary carries no UI stack at all.
    headless_syms = symbols(args.headless, defined=True) + symbols(args.headless, defined=False)
    check(any("pulp::slice::" in s for s in headless_syms),
          "headless: control - the census sees the slice's own symbols")
    stack = [s for s in headless_syms if UI_STACK.search(s)]
    check(not stack, "headless: no Vellum, RmlUi, Skia or Dawn symbol"
          + (f" (first: {stack[0]})" if stack else ""))
    headless_libs = linked_libraries(args.headless)
    check(any("libc++" in lib for lib in headless_libs), "headless: control - otool lists libc++")
    check(not any(UI_STACK.search(lib) or "slice-vellum" in lib for lib in headless_libs),
          "headless: loads no UI library")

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
        for ok, what in vellum_ui_checks(spelling, ui_undefined, ui_exported):
            check(ok, what)
    if spelling:
        try:
            audit_mirror_bindings(spelling, args.vellum_ui, args.vellum, args.vellum_prefix)
        except (OSError, ValueError, subprocess.CalledProcessError) as error:
            check(False, f"vellum-ui: cannot verify Mach-O bindings ({error})")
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
