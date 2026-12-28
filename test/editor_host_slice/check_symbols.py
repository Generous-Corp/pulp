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
import ctypes
import platform
import re
import stat
import struct
import subprocess
import sys
import tempfile
from collections.abc import Callable
from collections import defaultdict
from pathlib import Path

# The owner is the first scope in the encoding, before template arguments,
# return types or local entities. Local names embed their enclosing encoding.
CALL_OFFSET = r"(?:h[n]?\d+_|v[n]?\d+_[n]?\d+_)"
SPECIAL_NAME = re.compile(rf"(?:Tc{CALL_OFFSET}{CALL_OFFSET}|T{CALL_OFFSET}|G[VR]|T[VISTCWH])")
NAME_QUALIFIERS = re.compile(r"[rVK]*[RO]?")
UI_SCOPE = re.compile(r"(4pulp|6vellum)(?:4view|6canvas|6render)(?=[^EI])")
DEMANGLED_UI = re.compile(
    r"^(?:(?:vtable|typeinfo|typeinfo name|VTT|construction vtable|guard variable) for |"
    r"(?:non-)?virtual thunk to )?(pulp|vellum)::(?:view|canvas|render)::")
MENTIONS_UI = re.compile(r"\bpulp::(view|canvas|render)::")
MIRROR_SPELLINGS = ("pulp", "vellum")

# Mach-O nm output and linker-map records used to explain a rejected symbol.
NM_LINE = re.compile(r"^\s*(?:([0-9a-f]+)\s+)?[A-Za-z]\s+(.+)$")
IMPORT_SOURCE = re.compile(r"\(undefined\).*?\bexternal\s+(.+) \(from (.+)\)$")
MIRROR_IMAGE = re.compile(r"^libvellum-(?:mirror-view-core|skia-dawn-provider)(?:-[^.]+)?(?:\.dylib)?$")
MAP_OBJECT = re.compile(r"^\[\s*(\d+)\]\s+(.+)$")
MAP_SYMBOL = re.compile(r"^(0x[0-9a-fA-F]+)\s+0x[0-9a-fA-F]+\s+\[\s*(\d+)\]\s+")

VELLUM_PROVIDER_INSTALL_NAME = re.compile(r"libvellum-skia-dawn-provider(?:-[^/]+)?\.dylib")


def ui_namespace(raw: str, name: str) -> str | None:
    """Read the outermost owner, never a demangled return type."""
    mangled = re.match(r"^__?Z", raw)
    if mangled is None:
        scope = DEMANGLED_UI.match(name)
        return scope[1] if scope else None
    cursor = mangled.end()
    if special := SPECIAL_NAME.match(raw, cursor):
        cursor = special.end()
    while cursor < len(raw):
        if raw[cursor] == "Z":
            # local-name ::= Z <encoding> E <entity-name>
            cursor += 1
        elif raw[cursor] == "N":
            # A nested prefix can itself start with a local name.
            cursor = NAME_QUALIFIERS.match(raw, cursor + 1).end()
            if scope := UI_SCOPE.match(raw, cursor):
                return scope[1][1:]
            if raw[cursor:cursor + 1] != "Z":
                return None
        else:
            return None
    return None


def mirror_spelling(prefix: Path) -> str:
    """The spelling of the SDK's mirror, read from the headers it installs."""
    found = [s for s in MIRROR_SPELLINGS
             if (prefix / "mirror/include" / s / "canvas/canvas.hpp").is_file()]
    if len(found) != 1:
        raise ValueError(f"{prefix}: expected one mirror spelling, found {found or 'none'}")
    return found[0]


def vellum_ui_checks(spelling: str, undefined: dict[str, str],
                     exported: dict[str, str]) -> list[tuple[bool, str]]:
    """The Vellum-side library's symbol checks, for an SDK of `spelling`.

    Every mirrored reference must use the SDK's spelling, with at least one
    such reference as a control. It must export no mirrored UI symbol in
    either spelling.
    """
    checks = [(any(ui_namespace(raw, name) == spelling for raw, name in undefined.items()),
               f"vellum-ui: control - it references mirrored {spelling}::view names")]
    for other in set(MIRROR_SPELLINGS) - {spelling}:
        wrong_refs = [name for raw, name in undefined.items() if ui_namespace(raw, name) == other]
        checks.append((not wrong_refs, f"vellum-ui: references no {other}::view/canvas/render name"
                       + (f" (first: {wrong_refs[0]})" if wrong_refs else "")))
    leaked = [name for raw, name in exported.items() if ui_namespace(raw, name)]
    checks.append((not leaked, "vellum-ui: exports no mirrored UI symbol in either spelling"
                   + (f" (first: {leaked[0]})" if leaked else "")))
    return checks


# dyld's forEachLinkedDylib walks these commands in file order. Delayed
# initialization in dylib_use_command still uses one of these command IDs.
ORDINAL_DYLIB_COMMANDS = {"LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB",
                          "LC_LOAD_UPWARD_DYLIB"}
LAZY_DYLIB_COMMAND = "LC_LAZY_LOAD_DYLIB"


def load_command_paths(
    output: str, *, weak_loads: set[str] | None = None, lazy_loads: list[str] | None = None,
) -> tuple[list[str], list[str], str | None]:
    """Read dependencies in ordinal order and collect lazy paths separately."""
    dylibs, rpaths = [], []
    install_name = None
    required_loads: set[str] = set()
    for block in re.split(r"^Load command \d+$", output, flags=re.MULTILINE)[1:]:
        command = re.search(r"^[ \t]*cmd[ \t]+(\S+)", block, flags=re.MULTILINE)
        kind = command[1] if command else ""
        # Older otool prints the new linkedit command as an unknown numeric ID.
        if re.fullmatch(r"\?\(0x0*3[aA]\)", kind):
            kind = "LC_LAZY_LOAD_DYLIB_INFO"
        # The linkedit lazy-load format carries paths this census cannot resolve.
        # Fixed-VM libraries use a legacy loader. LC_PREBOUND_DYLIB only records
        # prebinding for libraries declared by other commands (loader.h).
        if kind in ("LC_DYLD_ENVIRONMENT", "LC_LAZY_LOAD_DYLIB_INFO", "LC_LOADFVMLIB"):
            raise ValueError(f"cannot verify load paths with {kind}")
        if kind not in ORDINAL_DYLIB_COMMANDS and kind not in ("LC_RPATH", "LC_ID_DYLIB", LAZY_DYLIB_COMMAND):
            continue
        field = "path" if kind == "LC_RPATH" else "name"
        path = re.search(rf"^\s*{field} (.+) \(offset \d+\)$", block, flags=re.MULTILINE)
        if path is None:
            raise ValueError(f"cannot read {field} from {kind}")
        if kind == "LC_ID_DYLIB":
            if install_name is not None:
                raise ValueError("multiple LC_ID_DYLIB commands")
            install_name = path[1]
        elif kind == LAZY_DYLIB_COMMAND:
            if lazy_loads is not None:
                lazy_loads.append(path[1])
        else:
            if kind == "LC_LOAD_WEAK_DYLIB" and weak_loads is not None:
                weak_loads.add(path[1])
            elif kind in ORDINAL_DYLIB_COMMANDS:
                required_loads.add(path[1])
            (rpaths if kind == "LC_RPATH" else dylibs).append(path[1])
    if weak_loads is not None:
        weak_loads.difference_update(required_loads)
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


def is_disk_file(path: Path) -> bool:
    # Path.is_file() can suppress I/O and permission errors.
    try:
        return stat.S_ISREG(path.stat().st_mode)
    except (FileNotFoundError, NotADirectoryError):
        return False


def unique_disk_image(install_name: str, candidates: list[Path], arch: str) -> Path | None:
    """Resolve the first disk or proven cache candidate in runpath order."""
    for candidate in candidates:
        if is_disk_file(candidate) and image_supports_macos(candidate, arch, dylib=True):
            return candidate.resolve(strict=True)
        # An ineligible disk image tells us nothing about this path in the cache.
        if system_library(str(candidate)):
            cached = shared_cache_contains(candidate, arch)
            if cached is None:
                raise ValueError(f"{install_name}: cannot inspect dyld shared cache candidate {candidate}")
            if cached:
                return shared_cache_identity(candidate)
    return None


def shared_cache_contains(path: Path, arch: str) -> bool | None:
    """Query cache membership for the requested architecture when available."""
    # dyld queries this process's cache, including when Python runs under Rosetta.
    if sys.platform != "darwin" or arch != platform.machine():
        return None
    try:
        contains = ctypes.CDLL(None)._dyld_shared_cache_contains_path
        contains.argtypes = [ctypes.c_char_p]
        contains.restype = ctypes.c_bool
        return bool(contains(str(path).encode("utf-8")))
    except (AttributeError, OSError):
        return None


def shared_cache_identity(path: Path) -> Path:
    """Ask dyld for the cache image's canonical name without loading it."""
    try:
        real_path = ctypes.CDLL(None)._dyld_shared_cache_real_path
        real_path.argtypes = [ctypes.c_char_p]
        real_path.restype = ctypes.c_char_p
        canonical = real_path(str(path).encode("utf-8"))
    except (AttributeError, OSError) as error:
        raise ValueError(f"cannot inspect dyld shared cache identity for {path}") from error
    if not canonical:
        raise ValueError(f"cannot inspect dyld shared cache identity for {path}")
    return Path(canonical.decode("utf-8"))


# loader.h IDs in order, with the spellings emitted by Apple's otool.
MACHO_FILETYPES = (
    "OBJECT", "EXECUTE", "FVMLIB", "CORE", "PRELOAD", "DYLIB", "DYLINKER",
    "BUNDLE", "DYLIB_STUB", "DSYM", "KEXTBUNDLE", "FILESET", "GPU_EXECUTE", "GPU_DYLIB",
)
MACHO_FILETYPE_IDS = {name: value for value, name in enumerate(MACHO_FILETYPES, 1)}
MACHO_FILETYPE_IDS.update({str(value): value for value in MACHO_FILETYPE_IDS.values()})
MACHO_FILETYPE_IDS["KEXT_BUNDLE"] = 11  # loader.h spelling

# Platform IDs in order, with the verbose spellings emitted by Apple's otool.
BUILD_PLATFORMS = (
    "MACOS", "IOS", "TVOS", "WATCHOS", "BRIDGEOS", "MACCATALYST",
    "IOSSIMULATOR", "TVOSSIMULATOR", "WATCHOSSIMULATOR", "DRIVERKIT",
    "VISIONOS", "VISIONOSSIMULATOR", "FIRMWARE", "SEPOS",
    "MACOS_EXCLAVECORE", "MACOS_EXCLAVEKIT", "IOS_EXCLAVECORE", "IOS_EXCLAVEKIT",
    "TVOS_EXCLAVECORE", "TVOS_EXCLAVEKIT", "WATCHOS_EXCLAVECORE", "WATCHOS_EXCLAVEKIT",
    "VISIONOS_EXCLAVECORE", "VISIONOS_EXCLAVEKIT",
    "MACOS_KERNELKIT", "IOS_KERNELKIT", "TVOS_KERNELKIT", "WATCHOS_KERNELKIT",
    "VISIONOS_KERNELKIT", "BRIDGEOS_KERNELKIT",
)
BUILD_PLATFORM_IDS = {name: value for value, name in enumerate(BUILD_PLATFORMS, 1)}
BUILD_PLATFORM_IDS.update({str(value): value for value in BUILD_PLATFORM_IDS.values()})
# Published loader.h, dyld PlatformInfo and LLVM spellings.
BUILD_PLATFORM_IDS.update({
    "IOSMAC": 6, "MACOSX": 1, "MAC CATALYST": 6, "FREE STANDING": 13,
    "IOS-SIMULATOR": 7, "TVOS-SIMULATOR": 8, "WATCHOS-SIMULATOR": 9,
    "VISIONOS-SIMULATOR": 12, "XROS": 11, "XROS_SIMULATOR": 12, "XROS-SIMULATOR": 12,
    "XROS_EXCLAVECORE": 23, "XROS_EXCLAVEKIT": 24,
})
LEGACY_PLATFORM_IDS = {
    "LC_VERSION_MIN_MACOSX": 1, "LC_VERSION_MIN_IPHONEOS": 2,
    "LC_VERSION_MIN_TVOS": 3, "LC_VERSION_MIN_WATCHOS": 4,
}


def macos_slice(commands: str, *, dylib: bool) -> bool | None:
    """Return True for compatible, False for known incompatible, or None for unverified."""
    if dylib:
        if commands.startswith("Archive :"):
            return False
        filetypes = re.findall(
            r"^(?:MH_MAGIC(?:_64)?|0xfeedfac[ef])[ \t]+\S+[ \t]+\S+[ \t]+\S+[ \t]+(\S+)",
            commands, re.MULTILINE)
        if len(filetypes) != 1:
            return None
        filetype = MACHO_FILETYPE_IDS.get(filetypes[0].removeprefix("MH_"))
        if filetype is None:
            return None
        if filetype != 6:
            return False

    platforms: set[int] = set()
    for block in re.split(r"^Load command \d+$", commands, flags=re.MULTILINE)[1:]:
        command = re.search(r"^[ \t]*cmd (\S+)$", block, re.MULTILINE)
        if command is None:
            continue
        if command[1] == "LC_BUILD_VERSION":
            fields = re.findall(r"^[ \t]*platform[ \t]+([^\r\n]+)$", block, re.MULTILINE)
            if len(fields) != 1:
                return None
            token = fields[0].strip().upper().removeprefix("PLATFORM_")
            platform_id = BUILD_PLATFORM_IDS.get(token.replace("-EXCLAVE", "_EXCLAVE"))
            if platform_id is None:
                return None
            platforms.add(platform_id)
        elif command[1] in LEGACY_PLATFORM_IDS:
            platforms.add(LEGACY_PLATFORM_IDS[command[1]])

    # Apple's dyld combines macOS and Mac Catalyst into a zippered platform.
    if platforms == {1, 6}:
        return True
    return 1 in platforms if len(platforms) == 1 else None


def image_magic(path: Path) -> bytes:
    with path.open("rb") as image:
        return image.read(4)


INTEL_SLICE_NAMES = {3: "x86_64", 8: "x86_64h"}
FAT_ARCH_RECORDS = {
    b"\xca\xfe\xba\xbe": ">IIIII",
    b"\xbe\xba\xfe\xca": "<IIIII",
    b"\xca\xfe\xba\xbf": ">IIQQII",
    b"\xbf\xba\xfe\xca": "<IIQQII",
}


def verify_intel_slice_names(path: Path, magic: bytes, reported: list[str]) -> None:
    """Cross-check lipo's Intel names against numeric Mach-O architecture records."""
    error = f"cannot verify architecture for {path}"
    if magic.startswith(b"!<"):
        return  # Native tools handle archive members and filetype.
    with path.open("rb") as image:
        image.seek(4)
        if layout := FAT_ARCH_RECORDS.get(magic):
            count_bytes = image.read(4)
            if len(count_bytes) != 4:
                raise ValueError(error)
            count, = struct.unpack(layout[0] + "I", count_bytes)
            if not 0 < count <= len(reported):
                raise ValueError(error)
            row = struct.Struct(layout)
        else:
            row = struct.Struct("<II" if magic[0] in (0xce, 0xcf) else ">II")
            count = 1
        table = image.read(count * row.size)
    if len(table) != count * row.size:
        raise ValueError(error)
    names = []
    for cpu_type, cpu_subtype, *_ in row.iter_unpack(table):
        if cpu_type == 0x01000007:  # CPU_TYPE_X86_64
            name = INTEL_SLICE_NAMES.get(cpu_subtype & 0x00ffffff)  # Strip CPU_SUBTYPE_MASK.
            if name is None:
                raise ValueError(error)
            names.append(name)
    if sorted(names) != sorted(name for name in reported if name in INTEL_SLICE_NAMES.values()):
        raise ValueError(error)


def require_ineligible_dylib_slice(path: Path, arch: str, subtype: str) -> None:
    # Dependency traversal and export checks both read the executable's architecture.
    message = f"cannot verify compatible {subtype} slice for {arch} dependency {path}"
    try:
        commands = run("otool", "-arch", subtype, "-hvl", str(path))
    except (OSError, subprocess.CalledProcessError) as error:
        raise ValueError(message) from error
    if macos_slice(commands, dylib=True) is not False:
        raise ValueError(message)


def image_supports_macos(path: Path, arch: str, *, dylib: bool = False) -> bool:
    """Check the exact slice and refuse uncertain compatible dylib selection."""
    if dylib:
        magic = image_magic(path)
        if not magic:
            return False
        # Leave thin, universal, and archive inspection to the native tools,
        # including headers truncated within the magic bytes.
        signatures = (
            b"\xfe\xed\xfa\xce", b"\xce\xfa\xed\xfe", b"\xfe\xed\xfa\xcf", b"\xcf\xfa\xed\xfe",
            b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca", b"\xca\xfe\xba\xbf", b"\xbf\xba\xfe\xca",
            b"!<ar", b"!<th",
        )
        if not any(signature.startswith(magic) for signature in signatures):
            return False
    slices = run("xcrun", "lipo", "-archs", str(path)).split()
    if arch == "unknown":
        raise ValueError(f"cannot verify architecture for {path}")
    if dylib and arch in INTEL_SLICE_NAMES.values():
        verify_intel_slice_names(path, magic, slices)
    preferred = {"arm64": "arm64e", "x86_64": "x86_64h"}.get(arch)
    if dylib and preferred:
        # dyld can prefer a specialized slice even for a generic executable.
        for subtype in slices:
            if subtype.split(".", 1)[0] == preferred:
                require_ineligible_dylib_slice(path, arch, subtype)
    if arch in slices:
        commands = run("otool", "-arch", arch, "-hvl" if dylib else "-l", str(path))
        result = macos_slice(commands, dylib=dylib)
        if result is None and dylib:
            # Skipping unclassified metadata could credit a later provider.
            raise ValueError(f"cannot classify macOS slice of dependency {path}")
        if result is True:
            if dylib and arch == "x86_64" and "x86_64h" in slices:
                # Haswell dyld selects x86_64h before validation. If that slice fails,
                # dyld rejects the whole image even when its generic slice is loadable.
                raise ValueError(f"cannot verify Intel slice selection for {arch} dependency {path}")
            return True
    if dylib and arch == "x86_64h" and "x86_64" in slices:
        # Haswell dyld falls back to generic Intel when no Haswell slice is eligible.
        require_ineligible_dylib_slice(path, arch, "x86_64")
    return False


def system_library(path: str) -> bool:
    original = Path(path)
    if not original.is_absolute():
        return False
    resolved = original.resolve()
    cryptex = Path("/System/Volumes/Preboot/Cryptexes/OS")
    # Cache install names use system paths even when macOS redirects the directory.
    return any(resolved.is_relative_to(root)
               or (original.is_relative_to(root) and ".." not in original.parts
                   and resolved.is_relative_to(cryptex / root.relative_to("/")))
               for root in (Path("/usr/lib"), Path("/System/Library")))


def verify_load_identities(executable: Path, arch: str
                           ) -> tuple[dict[Path, dict[str, Path | None]], dict[str, Path | None],
                                      dict[Path, str]]:
    """Resolve startup identities and the executable's declared lazy loads."""
    claims: dict[str, set[Path]] = defaultdict(set)
    lookups: list[tuple[str, set[str], Path]] = []
    visited: set[Path] = set()
    images_by_file: dict[tuple[int, int], Path] = {}
    dependencies: dict[Path, dict[str, Path | None]] = {}
    install_names: dict[Path, str] = {}
    metadata: dict[Path, tuple[list[str], list[str], set[str]]] = {}
    lazy_loads: list[str] = []

    def register(image: Path) -> None:
        if image in metadata or system_library(str(image)):
            return
        if not image_supports_macos(image, arch):
            raise ValueError(f"cannot verify macOS platform for {image}")
        if images_by_file.setdefault(file_identity(image), image) != image:
            raise ValueError(f"cannot verify loader paths through hard links to {image}")
        weak: set[str] = set()
        libs, rpaths, install_name = load_command_paths(
            run("otool", "-arch", arch, "-l", str(image)), weak_loads=weak,
            lazy_loads=lazy_loads if image == executable else None)
        metadata[image] = libs, rpaths, weak
        if image != executable:
            if install_name is None:
                raise ValueError(f"cannot read LC_ID_DYLIB from {image}")
            install_names[image] = install_name
            claims[install_name].add(image)
            claims[str(image)].add(image)

    def resolve_dependency(
        lib: str, loader: Path, search: list[Path],
    ) -> tuple[Path | None, list[Path]]:
        prior = claims.get(lib, set()) if lib.startswith("@rpath/") else set()
        candidates = dependency_candidates(lib, loader, executable, search)
        image = unique_disk_image(lib, candidates, arch)
        if len(prior) > 1 or (image is not None and prior - {image}):
            raise ValueError(f"ambiguous Mach-O load identity for {lib}")
        return (next(iter(prior)) if prior else image), candidates

    def record_lookup(lib: str, candidates: list[Path], image: Path) -> None:
        keys = {lib} if lib.startswith("@rpath/") else set()
        for candidate in candidates:
            keys.update((str(candidate), str(candidate.resolve())))
            if (candidate == image or candidate.resolve() == image
                    or (system_library(str(candidate)) and shared_cache_contains(candidate, arch)
                        and shared_cache_identity(candidate) == image)):
                break
        lookups.append((lib, keys, image))

    def visit(loader: Path, inherited: tuple[Path, ...]) -> None:
        if loader in visited:
            return
        visited.add(loader)
        register(loader)
        libs, rpaths, weak_loads = metadata[loader]
        dependencies[loader] = {}
        local = [expand_load_path(entry, loader, executable, rpath=True) for entry in rpaths]
        search = list(dict.fromkeys([*local, *inherited]))
        children = []
        for lib in libs:
            image, candidates = resolve_dependency(lib, loader, search)
            dependencies[loader][lib] = image
            if image is None:
                if lib in weak_loads:
                    continue
                raise ValueError(f"cannot verify dependency {lib} of {loader}")
            record_lookup(lib, candidates, image)
            if lib.startswith("@rpath/"):
                claims[lib].add(image)
            if not system_library(str(image)):
                register(image)
                children.append(image)
        # dyld registers each immediate dependency before traversing its children.
        for image in children:
            visit(image, tuple(search))

    visit(executable, ())
    # Inspect lazy declarations without registering them as startup images or
    # letting them supply a dependency used by the UI binding proof.
    lazy = {}
    if lazy_loads:
        search = list(dict.fromkeys(expand_load_path(entry, executable, executable, rpath=True)
                                    for entry in metadata[executable][1]))
        for lib in lazy_loads:
            image = dependencies[executable].get(lib)
            if image is None:
                image, candidates = resolve_dependency(lib, executable, search)
                if image is not None:
                    record_lookup(lib, candidates, image)
            lazy[lib] = image
    for lib, keys, image in lookups:
        if any(claims[key] - {image} for key in keys):
            raise ValueError(f"ambiguous Mach-O load identity for {lib}")
    return dependencies, lazy, install_names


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
    namespaces = {raw: ui_namespace(raw, name) for raw, name in undefined.items()}
    control = spelling in namespaces.values()
    bad = []
    providers = set()
    for raw, name in undefined.items():
        if namespaces[raw] is None:
            continue
        image = bindings.get(raw)
        path = resolved.get(image) if image is not None else None
        if namespaces[raw] != spelling:
            reason = f"wrong mirror spelling; expected {spelling}::"
        elif image is None:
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


# Install names that identify a Vellum mirror provider even when the file cannot be resolved:
# the legacy per-module mirrors and the combined provider (libvellum-skia-dawn-provider).
PROVIDER_NAME = re.compile(r"vellum-mirror|vellum-[\w-]*provider")


def direct_provider_check(executable_libraries: dict[str, Path | None],
                          providers: dict[Path, str] | set[Path], weak_loads: set[str] | frozenset[str] = frozenset()
                          ) -> tuple[bool, str]:
    identities = {file_identity(path) for path in providers}
    install_names = set(providers.values()) if isinstance(providers, dict) else set()
    for lib, path in executable_libraries.items():
        name = Path(lib).name
        if (PROVIDER_NAME.search(lib) or VELLUM_PROVIDER_INSTALL_NAME.fullmatch(name)
                or lib in install_names
                or (path is not None and is_disk_file(path) and file_identity(path) in identities)):
            return False, f"vellum: loads no mirror provider directly (first: {lib})"
    # Cache hits already have a resolved path; only optional loads may be absent.
    unresolved = [lib for lib, path in executable_libraries.items()
                  if path is None and lib not in weak_loads]
    if unresolved:
        return False, f"vellum: cannot verify direct dependency {unresolved[0]}"
    return True, "vellum: loads no mirror provider directly"


# Skia names are case-sensitive on purpose: Skia's classes are `SkFoo` and its C
# API is `sk_foo`, while an unrelated C symbol such as stb_vorbis's `skip` must
# not read as Skia. Only the whole-word product names are matched without case.
UI_STACK = re.compile(
    r"(?i:vellum|rmlui|skia|\bwgpu|\bdawn)"
    r"|\bRml::|\bSk[A-Z]\w*|\bsk_|\b(?:skgpu|skcms|skvx|sktext|skunicode|skshaper|skottie)"
)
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


def symbols(binary: Path, *, defined: bool, exported_only: bool = False) -> dict[str, str]:
    """Map raw symbol names to demangled names. `exported_only` keeps external definitions."""
    flags = ["-U"] if defined else ["-u"]
    if exported_only:
        flags.append("-g")
    return demangle(run("nm", "-j", *flags, str(binary)).splitlines())


def demangle(names: list[str]) -> dict[str, str]:
    # The names are Mach-O names, with one leading underscore more than the ABI's.
    # Apple's c++filt strips it by default; GNU c++filt has to be told to.
    output = subprocess.run(["c++filt", "--strip-underscore"], input="\n".join(names), check=True,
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
    magic = image_magic(binary)
    if magic in FAT_ARCH_RECORDS:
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


def audit_mirror_bindings(spelling: str, ui: Path, executable: Path, sdk_prefix: Path) -> dict[str, str]:
    executable = executable.resolve()
    archs = run("xcrun", "lipo", "-archs", str(executable)).split()
    if len(archs) != 1 or run("xcrun", "lipo", "-archs", str(ui)).split() != archs:
        raise ValueError("expected the executable and UI library to share one architecture")
    arch = archs[0]
    ui_header = run("otool", "-hv", str(ui)).split()
    exe_header = run("otool", "-hv", str(executable)).split()
    if "TWOLEVEL" not in ui_header or any("FORCE_FLAT" in h for h in (ui_header, exe_header)):
        raise ValueError("expected two-level namespace bindings for the UI library")

    weak_loads: set[str] = set()
    load_command_paths(
        run("otool", "-l", str(executable)), weak_loads=weak_loads)
    dependencies, lazy, install_names = verify_load_identities(executable, arch)
    direct = dependencies[executable]
    ui_identity = file_identity(ui)
    ui_paths = {path for path in direct.values()
                if path is not None and is_disk_file(path) and file_identity(path) == ui_identity}
    if len(ui_paths) != 1:
        raise ValueError(f"expected a unique resolved direct dependency for {ui} in {executable}")
    ui = ui_paths.pop()

    ui_commands = run("otool", "-l", str(ui))
    ui_libs, _, _ = load_command_paths(ui_commands)
    fixups = chained_bindings(ui, arch, ui_commands)
    bindings = fixup_load_commands(fixups, ui_libs)
    # The undefined symbol table helps detect missing fixup evidence. It can
    # also omit names that are still present in dyld's chains.
    raw_names = dict.fromkeys(run("nm", "-u", str(ui)).splitlines() + list(fixups))
    undefined = demangle(list(raw_names))
    bound_images = {bindings.get(raw) for raw, name in undefined.items()
                    if ui_namespace(raw, name)}
    resolved = {lib: dependencies[ui].get(lib) for lib in bound_images if lib is not None}
    sdk_root = sdk_prefix.resolve()
    exports = {path: strong_exports(path, arch)
               for path in set(resolved.values()) if sdk_image(path, sdk_root)}

    binding, providers = mirror_binding_checks(spelling, undefined, bindings, resolved, sdk_root, exports)
    if not providers <= install_names.keys():
        raise ValueError("cannot verify LC_ID_DYLIB for every SDK provider")
    provider_names = {path: install_names[path] for path in providers}
    direct_check = direct_provider_check(direct | lazy, provider_names, weak_loads - lazy.keys())
    for ok, what in binding:
        check(ok, what)
    check(*direct_check)
    return undefined


def linked_libraries(binary: Path) -> list[str]:
    return [line.rsplit(" (", 1)[0].strip() for line in run("otool", "-L", str(binary)).splitlines()[1:]]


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
    names = [name[1:] if name.startswith("__Z") else name for name, _ in imports]
    demangled = run("c++filt", "-n", input="\n".join(names) + "\n").splitlines()
    return [(name, source) for name, (_, source) in zip(demangled, imports, strict=True)]


def mirror_image_checks(exe_libs: list[str], ui_imports: list[tuple[str, str]],
                        spelling: str) -> list[tuple[bool, str]]:
    """Check direct SDK image loads and symbol binding provenance."""
    direct = [lib for lib in exe_libs
              if "vellum-mirror" in Path(lib).name or MIRROR_IMAGE.fullmatch(Path(lib).name)]
    view_symbol = re.compile(r"(?:^|::)" + re.escape(spelling) + r"::view::")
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
    classes = {m.group(1) for m in re.finditer(r"_OBJC_CLASS_\$_(\w+)", out)}

    # Vellum's Release provider strips local symbols with ld's -x, while the
    # Objective-C runtime class list remains in the dylib. Read that metadata
    # so the control checks the classes the image actually registers.
    metadata = run("otool", "-ov", str(binary))
    in_classlist = False
    for line in metadata.splitlines():
        if line.startswith("Contents of "):
            in_classlist = "__objc_classlist" in line
            continue
        if in_classlist:
            match = re.match(r"\s+name\s+0x[0-9a-fA-F]+\s+(\w+)$", line)
            if match:
                classes.add(match.group(1))
    return classes


def census_executable(name: str, exe: Path, link_map: Path) -> None:
    defined = symbols(exe, defined=True)
    undefined = symbols(exe, defined=False)
    check(any("pulp::format::" in s for s in (*defined.values(), *undefined.values())),
          f"{name}: control - the census sees pulp::format symbols")
    check(any(MENTIONS_UI.search(s) for s in defined.values()),
          f"{name}: control - the census sees view types in Processor's legacy UI virtuals")
    offenders = [symbol for raw, symbol in defined.items() if ui_namespace(raw, symbol) == "pulp"]
    check_no_symbols(f"{name}: defines no pulp::view/canvas/render symbol", offenders,
                     lambda symbol: definition_source(symbol, exe, link_map))
    imports = [symbol for raw, symbol in undefined.items() if ui_namespace(raw, symbol) == "pulp"]
    check_no_symbols(f"{name}: references no pulp::view/canvas/render symbol", imports,
                     lambda symbol: dict(import_sources(exe)).get(symbol, "unknown import image"))
    objects = map_objects(link_map)
    check(any("pulp-format-core" in o for o in objects),
          f"{name}: control - the link map lists pulp-format-core objects")
    offenders = [o for o in objects if IN_TREE_UI_OBJECTS.search(o)]
    check(not offenders, f"{name}: links no object from Pulp's canvas/render/view"
          + (f" (first: {offenders[0]})" if offenders else ""))

    if name == "headless":
        check(any("pulp::slice::" in s for s in (*defined.values(), *undefined.values())),
              "headless: control - the census sees the slice's own symbols")
        check_no_symbols("headless: defines no Vellum, RmlUi, Skia or Dawn symbol",
                         [s for s in defined.values() if UI_STACK.search(s.removeprefix("_"))],
                         lambda symbol: definition_source(symbol, exe, link_map))
        check_no_symbols("headless: imports no Vellum, RmlUi, Skia or Dawn symbol",
                         [s for s in undefined.values() if UI_STACK.search(s.removeprefix("_"))],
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
    ui_exported = symbols(args.vellum_ui, defined=True, exported_only=True)
    check(any(s.startswith("slice_vellum_ui::") for s in ui_exported.values()),
          "vellum-ui: control - it exports its own boundary")
    # Inline mirror functions it instantiates are local (hidden) copies; what
    # must not happen is exporting one, which another image could bind to.
    if spelling:
        try:
            ui_undefined = audit_mirror_bindings(spelling, args.vellum_ui, args.vellum, args.vellum_prefix)
            for ok, what in vellum_ui_checks(spelling, ui_undefined, ui_exported):
                check(ok, what)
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
