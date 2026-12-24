#!/usr/bin/env python3
"""Describe and verify a published pulp-view-audio archive.

A downstream package that carries a view unit proves its inertness against the
symbols pulp-view-audio defines, so it needs the archive itself, built from an
exact Pulp commit. This tool writes the manifest that travels with that archive
and checks an archive against a manifest:

    view_audio_archive_manifest.py describe --platform linux-arm64
        --archive libpulp-view-audio.a --source-sha <40-hex> --source-root <checkout>
        --floor-out floor.txt --gate-out gate.txt [--check NAME=ARCHIVE ...] --output manifest.json

    view_audio_archive_manifest.py verify --archive libpulp-view-audio.a
        --manifest manifest.json --floor floor.txt --gate gate.txt
        --source-sha <40-hex> [--platform linux-arm64]
        [--require-gate-pass] [--require-identical-rebuild]

    view_audio_archive_manifest.py verify-release --dir <downloaded assets>
        --source-sha <40-hex> --repository Generous-Corp/pulp
        [--platform linux-arm64] [--gh gh]

    view_audio_archive_manifest.py platforms --source-sha <40-hex>

    view_audio_archive_manifest.py check-draft --releases releases.json
        --out <asset dir> --source-sha <40-hex>
    view_audio_archive_manifest.py check-release --releases releases.json
        --tag-ref tag.tsv --out <asset dir> --source-sha <40-hex>

Each platform in PLATFORMS has a release of its own, under its own tag prefix,
with the same six assets. A symbol floor only fits the object format and C++
library it was read from, so a consumer needs the archive for its platform.
The manifest records `platform`, and describe and verify read the machine from
every object in the archive and refuse one built for anything else. --platform
defaults to darwin-arm64 for the consumer commands, and only darwin-arm64
accepts a manifest without the field: the first releases were macOS only and
do not carry it.

platforms prints that table for one commit as JSON: the platform, release tag,
archive name and hosted runner of each. The workflow takes its matrix from it.

verify-release is the consumer check, in one command: the six release assets
are exactly present, SHA256SUMS holds, `gh attestation verify` accepts all five
attested files from the bundle alone (no token, the signer workflow on
refs/heads/main at the source commit, a GitHub-hosted runner), and `verify`
passes with the floor, the gate output, a passing gate and an identical
rebuild.

check-draft and check-release read what the GitHub API reports for the
release tag (every release using it, and the tag ref) and hold it to the
assets in --out: a draft may be reused only if it targets the source commit
and holds exactly these bytes plus a Sigstore bundle; a published release must
be immutable, a prerelease, at a commit tag on the source commit, with exactly
these assets.

The symbol floor is the demangled list of symbols the archive provides, read
from `nm -A -P -g` through nm_symbols.defined_any(): every type except U, w
and v, so weak (W/V), GNU unique (u) and indirect (i) definitions count,
because a class's typeinfo or vtable is often weak and is still the archive's.
It is the same rule as the view-audio floor gate and Vellum's inertness floor. The gate output is view_audio_symbol_floor.py's own verdict, run
from the source checkout against the named libraries.

The attestation binds the files to the workflow run; the manifest records the
source commit, the gate verdict and the rebuild comparison. A consumer checks
both, which is what verify-release does.

Exit codes: 0 = ok, 1 = verification mismatch, 2 = unusable input.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import tempfile
from typing import NamedTuple

SCHEMA = "pulp.view-audio-archive.v1"
SHA_RE = re.compile(r"^([0-9a-f]{64}|[0-9a-f]{40})$")
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import nm_symbols  # noqa: E402


class Platform(NamedTuple):
    tag_prefix: str
    archive: str
    runner: str


# A new platform needs a row here and its object format in object_platform().
# The prefixes are siblings because git cannot hold both artifact/x/<sha> and
# artifact/x/<sha>/<platform>.
LEGACY_PLATFORM = "darwin-arm64"
PLATFORMS = {
    LEGACY_PLATFORM: Platform("artifact/pulp-view-audio", "libpulp-view-audio.a", "macos-15"),
    "linux-arm64": Platform("artifact/pulp-view-audio-linux-arm64", "libpulp-view-audio.a", "ubuntu-24.04-arm"),
    "linux-x64": Platform("artifact/pulp-view-audio-linux-x64", "libpulp-view-audio.a", "ubuntu-24.04"),
    "windows-arm64": Platform("artifact/pulp-view-audio-windows-arm64", "pulp-view-audio.lib", "windows-11-arm"),
    "windows-x64": Platform("artifact/pulp-view-audio-windows-x64", "pulp-view-audio.lib", "windows-2022"),
}
# IMAGE_FILE_MACHINE values. ARM64EC is absent on purpose: its symbols do not
# link into a native ARM64 image.
COFF_MACHINES = {0x8664: "windows-x64", 0xAA64: "windows-arm64"}
SIGNER_WORKFLOW = ".github/workflows/view-audio-archive.yml"


class InputError(RuntimeError):
    pass


def attested(platform_name: str) -> tuple[str, ...]:
    """The five attested assets of a platform's release, SHA256SUMS last."""
    return (PLATFORMS[platform_name].archive, "pulp-view-audio-archive.manifest.json",
            "pulp-view-audio-symbol-floor.txt", "pulp-view-audio-symbol-floor-gate.txt", "SHA256SUMS")


def object_platform(data: bytes) -> str | None:
    """The PLATFORMS key an object file was compiled for, or None."""
    if data[:4] == b"\xcf\xfa\xed\xfe":
        return {0x0100000C: "darwin-arm64"}.get(int.from_bytes(data[4:8], "little"))
    if data[:6] == b"\x7fELF\x02\x01":  # 64-bit, little-endian
        return {183: "linux-arm64", 62: "linux-x64"}.get(int.from_bytes(data[18:20], "little"))
    if data[:4] == b"\0\0\xff\xff":
        # An anonymous object header: version 2 and later is /bigobj, with the
        # machine after the version. Version 0 is an import record and 1 is
        # link-time code generation, and neither carries compiled symbols.
        if len(data) < 56 or int.from_bytes(data[4:6], "little") < 2:
            return None
        return COFF_MACHINES.get(int.from_bytes(data[6:8], "little"))
    if len(data) >= 20:
        return COFF_MACHINES.get(int.from_bytes(data[:2], "little"))
    return None


def archive_objects(path: pathlib.Path) -> dict[str, bytes]:
    """'<index>:<name>' -> contents for every object in a static archive."""
    data = path.read_bytes()
    if data[:8] != b"!<arch>\n":
        raise InputError(f"{path} is not a static archive")
    objects, offset = {}, 8
    while offset < len(data):
        header = data[offset:offset + 60]
        size_field = header[48:58].strip()
        if header[58:] != b"`\n" or not size_field.isdigit():
            raise InputError(f"{path} has a damaged member header at byte {offset}")
        size = int(size_field)
        body = data[offset + 60:offset + 60 + size]
        if len(body) != size:
            raise InputError(f"{path} is truncated at byte {offset}")
        offset += 60 + size + size % 2
        name = header[:16].rstrip()
        if name.startswith(b"#1/") and name[3:].isdigit():  # BSD: the name leads the contents
            length = int(name[3:])
            name, body = body[:length].rstrip(b"\0"), body[length:]
        # The symbol tables and GNU's long-name table hold no code.
        if name in (b"/", b"//", b"/SYM64/") or name.startswith(b"__.SYMDEF"):
            continue
        objects[f"{len(objects)}:{name.decode('utf-8', 'replace')}"] = body
    return objects


def platform_problem(path: pathlib.Path, expected: str) -> str | None:
    """Why an archive is not one for `expected`, read from its objects."""
    try:
        found = {name: object_platform(body) for name, body in archive_objects(path).items()}
    except InputError as exc:
        return str(exc)
    if not found:
        return f"archive {path.name} holds no object"
    other = {name: kind for name, kind in found.items() if kind != expected}
    if not other:
        return None
    name, kind = next(iter(other.items()))
    return (f"archive {path.name} is not a {expected} archive: {len(other)} of {len(found)} objects "
            f"are for another platform, first {name} ({kind or 'unrecognized format'})")


def sha256_file(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(command, capture_output=True, text=True, encoding="utf-8",
                          errors="replace", check=False, **kwargs)


def defined_symbols(listing: str) -> list[str]:
    """Sorted symbols an `nm -A -P -g` listing provides: every type but U/w/v."""
    return sorted(nm_symbols.defined_any(listing))


def demangle(symbols: list[str], cxxfilt: str | None) -> list[str]:
    if not symbols:
        return symbols
    if not cxxfilt:
        raise InputError("c++filt (or llvm-cxxfilt) is required to demangle the floor")
    stem = pathlib.Path(cxxfilt).stem.lower()
    if stem == "llvm-undname":
        return undname(symbols, cxxfilt)
    if stem == "undname":
        return msvc_undname(symbols, cxxfilt)
    proc = run([cxxfilt], input="\n".join(symbols))
    out = proc.stdout.splitlines()
    if proc.returncode != 0 or len(out) != len(symbols) or any(
            not result or (symbol.startswith("?") and result == symbol)
            for symbol, result in zip(symbols, out)):
        raise InputError(f"{cxxfilt} did not demangle {len(symbols)} symbols one-to-one")
    return out


def undname(symbols: list[str], tool: str) -> list[str]:
    """Demangle MSVC names with llvm-undname; other names pass through.

    It echoes each name, then its demangling, then a blank line, and rejects a
    C name, so only "?" names are sent and every echo is checked.
    """
    mangled = [name for name in symbols if name.startswith("?")]
    demangled: dict[str, str] = {}
    if mangled:
        proc = run([tool], input="".join(f"{name}\n" for name in mangled))
        blocks = [block.splitlines() for block in proc.stdout.split("\n\n") if block.strip()]
        if proc.returncode != 0 or [block[0] for block in blocks] != mangled \
                or any(len(block) != 2 or not block[1] or block[1] == block[0] for block in blocks):
            raise InputError(f"{tool} did not demangle {len(mangled)} symbols one-to-one: {proc.stderr.strip()}")
        demangled = {block[0]: block[1] for block in blocks}
    return [demangled.get(name, name) for name in symbols]


# undname.exe takes names as arguments, and Windows caps a command line at 32767
# characters.
UNDNAME_ARGUMENT_BUDGET = 24000
UNDNAME_PAIR = re.compile(r'^Undecoration of :- "(.*)"\r?\nis :- "(.*)"\r?$', re.MULTILINE)


def msvc_undname(symbols: list[str], tool: str) -> list[str]:
    """Demangle MSVC names with the toolset's undname.exe; other names pass through."""
    mangled = [name for name in symbols if name.startswith("?")]
    batches: list[list[str]] = []
    size = UNDNAME_ARGUMENT_BUDGET
    for name in mangled:
        if size + len(name) + 3 > UNDNAME_ARGUMENT_BUDGET:
            batches.append([])
            size = 0
        batches[-1].append(name)
        size += len(name) + 3
    demangled: dict[str, str] = {}
    for batch in batches:
        proc = run([tool, *batch])
        pairs = UNDNAME_PAIR.findall(proc.stdout)
        if proc.returncode != 0 or [name for name, _ in pairs] != batch \
                or any(not result or result == name for name, result in pairs):
            raise InputError(f"{tool} did not demangle {len(batch)} symbols one-to-one: {proc.stderr.strip()}")
        demangled.update(pairs)
    return [demangled.get(name, name) for name in symbols]


def visual_studio_root() -> pathlib.Path | None:
    """The newest Visual Studio installation vswhere reports, if any."""
    vswhere = pathlib.Path(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)"),
                           "Microsoft Visual Studio", "Installer", "vswhere.exe")
    if not vswhere.is_file():
        return None
    lines = run([str(vswhere), "-latest", "-products", "*", "-property", "installationPath"]).stdout.splitlines()
    return pathlib.Path(lines[0].strip()) if lines and lines[0].strip() else None


def find_msvc_tools(platform_name: str, search_path: str, vs_root: pathlib.Path | None) -> tuple[str, str]:
    """(nm, demangler) for a COFF archive, from tools the runner image already has.

    Each LLVM tool is taken from the search path, then from the LLVM that ships
    with Visual Studio. Without llvm-undname, the demangler is the undname.exe
    of the default MSVC toolset, the one the build compiles with. Nothing is
    downloaded or installed.
    """
    arch = "arm64" if platform_name.endswith("arm64") else "x64"
    llvm_dirs: list[pathlib.Path] = []
    toolset_dirs: list[pathlib.Path] = []
    if vs_root is not None:
        llvm = vs_root / "VC" / "Tools" / "Llvm"
        llvm_dirs = [llvm / ("ARM64" if arch == "arm64" else "x64") / "bin", llvm / "bin"]
        default = vs_root / "VC" / "Auxiliary" / "Build" / "Microsoft.VCToolsVersion.default.txt"
        if default.is_file():
            version = default.read_text(encoding="utf-8-sig").strip()
            toolset_dirs = [vs_root / "VC" / "Tools" / "MSVC" / version / "bin" / f"Host{arch}" / arch]

    def find(name: str, on_path: bool, directories: list[pathlib.Path]) -> str | None:
        if on_path and (found := shutil.which(name, path=search_path)):
            return found
        for directory in directories:
            for candidate in (directory / f"{name}.exe", directory / name):
                if candidate.is_file():
                    return str(candidate)
        return None

    nm = find("llvm-nm", True, llvm_dirs)
    demangler = find("llvm-undname", True, llvm_dirs) or find("undname", False, toolset_dirs)
    searched = ", ".join(str(path) for path in [*llvm_dirs, *toolset_dirs]) or "no Visual Studio installation"
    if nm is None:
        raise InputError(f"llvm-nm is not on PATH or in {searched}")
    if demangler is None:
        raise InputError(f"neither llvm-undname nor undname.exe is on PATH or in {searched}")
    return nm, demangler


def msvc_tools(args: argparse.Namespace) -> int:
    root = args.vs_root or visual_studio_root()
    nm, demangler = find_msvc_tools(args.platform, os.environ.get("PATH", ""), root)
    # One name through the chosen demangler, so a tool that cannot run fails here.
    probe = demangle(["?probe@@YAXXZ"], demangler)
    if "probe" not in probe[0] or probe[0].startswith("?"):
        raise InputError(f"{demangler} did not demangle a probe name: {probe[0]}")
    lines = f"NM_TOOL={nm}\nCXXFILT_TOOL={demangler}\n"
    print(lines, end="")
    if args.env_file:
        with args.env_file.open("a", encoding="utf-8", newline="\n") as handle:
            handle.write(lines)
    return 0


def symbol_floor(archive: pathlib.Path, nm: str, cxxfilt: str | None) -> str:
    proc = run([nm, "-A", "-P", "-g", str(archive)])
    if proc.returncode != 0:
        raise InputError(f"{nm} failed on {archive}: {proc.stderr.strip()}")
    symbols = defined_symbols(proc.stdout)
    if not symbols:
        # An empty floor would let every downstream inertness check pass vacuously.
        raise InputError(f"{archive} defines no symbol")
    return "".join(f"{name}\n" for name in sorted(demangle(symbols, cxxfilt)))


def tool_version(command: list[str]) -> str | None:
    if not shutil.which(command[0]):
        return None
    proc = run(command)
    text = (proc.stdout or proc.stderr).strip()
    return text if proc.returncode == 0 and text else None


def os_release() -> str | None:
    """The Linux distribution, whose compiler and libstdc++ shape the archive."""
    try:
        return platform.freedesktop_os_release().get("PRETTY_NAME")
    except OSError:
        return None


def toolchain(cache: pathlib.Path | None) -> dict:
    """Compiler, archiver, SDK and CMake identity of the building host."""
    cached: dict[str, str] = {}
    if cache and cache.is_file():
        wanted = ("CMAKE_BUILD_TYPE", "CMAKE_CXX_COMPILER", "CMAKE_AR", "CMAKE_RANLIB",
                  "CMAKE_OSX_ARCHITECTURES", "CMAKE_OSX_DEPLOYMENT_TARGET",
                  "CMAKE_OSX_SYSROOT", "CMAKE_GENERATOR")
        for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
            key, sep, value = line.partition("=")
            name = key.split(":", 1)[0]
            if sep and name in wanted:
                cached[name] = value
    compiler = cached.get("CMAKE_CXX_COMPILER") or "c++"
    return {
        "host": {"system": platform.system(), "release": platform.release(),
                 "machine": platform.machine()},
        "cmake_cache": cached,
        "compiler": tool_version([compiler, "--version"]),
        "xcode": tool_version(["xcodebuild", "-version"]),
        "sdk_version": tool_version(["xcrun", "--show-sdk-version"]),
        "sdk_build": tool_version(["xcrun", "--show-sdk-build-version"]),
        "cmake": tool_version(["cmake", "--version"]),
        "ninja": tool_version(["ninja", "--version"]),
        "os_release": os_release(),
        "zero_ar_date": os.environ.get("ZERO_AR_DATE"),
    }


def run_gate(source_root: pathlib.Path, nm: str, archive: pathlib.Path,
             checks: list[str]) -> tuple[int, str]:
    # The gate runs from the source checkout, so every path it is handed must
    # survive the change of working directory.
    source_root = source_root.resolve()
    script = source_root / "tools/scripts/view_audio_symbol_floor.py"
    if not script.is_file():
        raise InputError(f"{script} is missing from the source checkout")
    if os.sep in nm:
        nm = str(pathlib.Path(nm).resolve())
    command = [sys.executable, str(script), "--nm", nm, "--audio", str(archive.resolve())]
    for item in checks:
        name, sep, path = item.partition("=")
        if not sep or not name or not path:
            raise InputError(f"--check {item!r} is not NAME=ARCHIVE")
        command.extend(["--check", f"{name}={pathlib.Path(path).resolve()}"])
    proc = run(command, cwd=source_root)
    return proc.returncode, proc.stdout + proc.stderr


def git_head(root: pathlib.Path) -> str:
    proc = run(["git", "-C", str(root), "rev-parse", "HEAD"])
    if proc.returncode != 0:
        raise InputError(f"cannot read HEAD of {root}: {proc.stderr.strip()}")
    return proc.stdout.strip()


# A second clean build at the first build's path. Accepted for Windows alone:
# MSVC writes each object's absolute path into it.
SAME_PATH_REBUILD = "same-path-rebuild"


def describe_rebuild(build_dir: pathlib.Path | None, rebuild_dir: pathlib.Path | None,
                     rebuilt: pathlib.Path, archive_sha: str) -> dict:
    """What the second build was, derived from where it ran rather than declared."""
    if build_dir is None or rebuild_dir is None:
        raise InputError("--rebuild-archive needs --build-dir and --rebuild-dir")
    first, second = build_dir.resolve(), rebuild_dir.resolve()
    for directory in (first, second):
        if not (directory / "CMakeCache.txt").is_file():
            raise InputError(f"{directory} is not a configured build directory")
    first_configured, second_configured = configured_at(first), configured_at(second)
    if first_configured is None or second_configured is None:
        raise InputError("both build caches must record one configured path")
    if first_configured != first:
        raise InputError(f"first build cache was configured at {first_configured}, not {first}")
    if second_configured not in (first, second):
        raise InputError(f"second build cache was configured at {second_configured}, not {first} or {second}")
    if second not in rebuilt.resolve().parents:
        raise InputError(f"{rebuilt} was not produced in {second}")
    sha = sha256_file(rebuilt)
    kind = "same-build-dir" if first == second else "separate-build-dir"
    if first != second and configured_at(second) == first:
        # The second build ran at the first one's path and was moved here. The
        # path is then part of the recipe: an archive that records its own
        # object paths cannot repeat anywhere else.
        kind = SAME_PATH_REBUILD
    return {"kind": kind, "build_dir": first.name, "rebuild_dir": second.name,
            "sha256": sha, "identical": sha == archive_sha}


def configured_at(directory: pathlib.Path) -> pathlib.Path | None:
    """The path CMake configured this build directory at, from its own cache."""
    text = (directory / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    matches = re.findall(r"^CMAKE_CACHEFILE_DIR:INTERNAL=(.*?)\r?$", text, re.MULTILINE)
    if len(matches) != 1 or not matches[0].strip():
        return None
    return pathlib.Path(matches[0].strip()).resolve()


BUNDLE = "pulp-view-audio-archive.sigstore.json"


def asset_digests(out: pathlib.Path) -> dict[str, str]:
    return {path.name: "sha256:" + sha256_file(path) for path in sorted(out.iterdir()) if path.is_file()}


def releases_for_tag(path: pathlib.Path) -> list[dict]:
    try:
        rows = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise InputError(f"cannot read {path}: {exc}") from exc
    if not isinstance(rows, list):
        raise InputError(f"{path} is not a list of releases")
    return rows


def published_assets(release: dict) -> dict[str, str | None]:
    return {asset["name"]: asset.get("digest") for asset in release.get("assets", [])}


def draft_problems(rows: list[dict], ours: dict[str, str], source_sha: str) -> tuple[list[str], bool]:
    """(refusals, whether a reusable draft exists) for the releases using the tag."""
    if not rows:
        return [], False
    if len(rows) > 1:
        return [f"{len(rows)} releases already use the tag"], False
    row = rows[0]
    if row.get("draft") is not True:
        return ["the release is already published"], False
    problems = []
    if row.get("target_commitish") != source_sha:
        problems.append(f"draft targets {row.get('target_commitish')!r}, not {source_sha}")
    # Nothing is ever uploaded onto a draft: it is reused only when it already
    # holds exactly these bytes plus a bundle, which every attestation mints anew.
    theirs = published_assets(row)
    if set(theirs) != set(ours) | {BUNDLE}:
        problems.append(f"draft assets {sorted(theirs)} are not {sorted(set(ours) | {BUNDLE})}")
    changed = sorted(name for name, digest in ours.items() if name in theirs and theirs[name] != digest)
    if changed:
        problems.append(f"draft holds other bytes for {changed}")
    return problems, not problems


def release_problems(rows: list[dict], tag_ref: str, ours: dict[str, str], source_sha: str) -> list[str]:
    problems = []
    if tag_ref.split() != ["commit", source_sha]:
        problems.append(f"tag resolves to {tag_ref.strip()!r}, not commit {source_sha}")
    if len(rows) != 1:
        return problems + [f"{len(rows)} releases use the tag"]
    release = rows[0]
    for key, want in (("immutable", True), ("draft", False), ("prerelease", True)):
        if release.get(key) is not want:
            problems.append(f"release {key} is {release.get(key)!r}")
    if published_assets(release) != ours:
        problems.append(f"published assets {sorted(published_assets(release).items())} "
                        f"!= {sorted(ours.items())}")
    return problems


def check_draft(args: argparse.Namespace) -> int:
    problems, reusable = draft_problems(releases_for_tag(args.releases), asset_digests(args.out),
                                        args.source_sha)
    for problem in problems:
        print(f"view-audio-archive: {problem}", file=sys.stderr)
    if not problems:
        print(f"draft={'true' if reusable else 'false'}")
    return 1 if problems else 0


def check_release(args: argparse.Namespace) -> int:
    try:
        tag_ref = args.tag_ref.read_text(encoding="utf-8")
    except OSError as exc:
        raise InputError(f"cannot read {args.tag_ref}: {exc}") from exc
    problems = release_problems(releases_for_tag(args.releases), tag_ref, asset_digests(args.out),
                                args.source_sha)
    for problem in problems:
        print(f"view-audio-archive: {problem}", file=sys.stderr)
    if not problems:
        print(f"view-audio-archive: release is immutable at {args.source_sha} with its exact assets")
    return 1 if problems else 0


def describe(args: argparse.Namespace) -> int:
    if not SHA_RE.fullmatch(args.source_sha):
        raise InputError(f"--source-sha must be a full 40-hex commit, got {args.source_sha!r}")
    head = git_head(args.source_root)
    if head != args.source_sha:
        raise InputError(f"source checkout is at {head}, not {args.source_sha}")
    if not args.archive.is_file():
        raise InputError(f"archive {args.archive} does not exist")
    if args.archive.name != PLATFORMS[args.platform].archive:
        raise InputError(f"a {args.platform} archive is named {PLATFORMS[args.platform].archive}, "
                         f"not {args.archive.name}")
    problem = platform_problem(args.archive, args.platform)
    if problem:
        raise InputError(problem)
    nm = args.nm or shutil.which("nm")
    if not nm:
        raise InputError("nm is required")
    cxxfilt = args.cxxfilt or shutil.which("c++filt") or shutil.which("llvm-cxxfilt")

    floor_text = symbol_floor(args.archive, nm, cxxfilt)
    args.floor_out.write_text(floor_text, encoding="utf-8")
    gate_status, gate_text = run_gate(args.source_root, nm, args.archive, args.check)
    if gate_status == 2:
        raise InputError(f"view_audio_symbol_floor.py could not run:\n{gate_text}")
    args.gate_out.write_text(gate_text, encoding="utf-8")

    env = os.environ
    manifest = {
        "schema": SCHEMA,
        "source": {"repository": env.get("GITHUB_REPOSITORY", "Generous-Corp/pulp"),
                   "sha": args.source_sha},
        "target": "pulp-view-audio",
        "platform": args.platform,
        "configure": args.configure,
        "archive": {"name": args.archive.name, "sha256": sha256_file(args.archive),
                    "size": args.archive.stat().st_size},
        "symbol_floor": {"name": args.floor_out.name, "rule": "nm -A -P -g; every type except U, w, v (weak, unique and indirect definitions included); demangled",
                         "sha256": sha256_file(args.floor_out),
                         "symbols": floor_text.count("\n")},
        "symbol_floor_gate": {"name": args.gate_out.name, "script": "tools/scripts/view_audio_symbol_floor.py",
                              "checks": [item.split("=", 1)[0] for item in args.check],
                              "exit_code": gate_status, "sha256": sha256_file(args.gate_out)},
        "rebuild": None,
        "toolchain": toolchain(args.cmake_cache),
        "workflow": {"run_id": env.get("GITHUB_RUN_ID"), "run_attempt": env.get("GITHUB_RUN_ATTEMPT"),
                     "workflow_ref": env.get("GITHUB_WORKFLOW_REF"), "workflow_sha": env.get("GITHUB_SHA"),
                     "server_url": env.get("GITHUB_SERVER_URL")},
    }
    if args.rebuild_archive:
        manifest["rebuild"] = describe_rebuild(args.build_dir, args.rebuild_dir,
                                               args.rebuild_archive, manifest["archive"]["sha256"])
    args.output.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"view-audio-archive: {args.archive.name} sha256={manifest['archive']['sha256']} "
          f"floor={manifest['symbol_floor']['symbols']} symbols gate_exit={gate_status}")
    return 0


def verify(args: argparse.Namespace) -> int:
    try:
        manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise InputError(f"cannot read manifest {args.manifest}: {exc}") from exc
    if manifest.get("schema") != SCHEMA:
        raise InputError(f"manifest schema is {manifest.get('schema')!r}, not {SCHEMA}")
    if not args.archive.is_file():
        raise InputError(f"archive {args.archive} does not exist")
    errors = []
    recorded_sha = manifest.get("source", {}).get("sha")
    if not isinstance(recorded_sha, str) or not SHA_RE.fullmatch(recorded_sha):
        errors.append(f"manifest source sha {recorded_sha!r} is not a full commit")
    if recorded_sha != args.source_sha:
        errors.append(f"manifest source sha {recorded_sha} != expected {args.source_sha}")
    recorded_platform = manifest.get("platform", LEGACY_PLATFORM)
    if recorded_platform != args.platform:
        errors.append(f"manifest platform {recorded_platform!r} != expected {args.platform!r}")
    problem = platform_problem(args.archive, args.platform)
    if problem:
        errors.append(problem)
    archive = manifest.get("archive", {})
    actual = sha256_file(args.archive)
    if archive.get("sha256") != actual:
        errors.append(f"archive sha256 {actual} != manifest {archive.get('sha256')}")
    if archive.get("size") != args.archive.stat().st_size:
        errors.append(f"archive size {args.archive.stat().st_size} != manifest {archive.get('size')}")
    for path in (args.floor, args.gate):
        if not path.is_file():
            raise InputError(f"{path} does not exist")
    floor = manifest.get("symbol_floor", {})
    floor_sha = sha256_file(args.floor)
    if floor.get("sha256") != floor_sha:
        errors.append(f"symbol floor sha256 {floor_sha} != manifest")
    floor_lines = len(args.floor.read_text(encoding="utf-8").splitlines())
    if floor_lines == 0 or floor.get("symbols") != floor_lines:
        errors.append(f"symbol floor has {floor_lines} symbols, manifest records {floor.get('symbols')!r}")
    gate = manifest.get("symbol_floor_gate", {})
    gate_sha = sha256_file(args.gate)
    if gate.get("sha256") != gate_sha:
        errors.append(f"symbol floor gate sha256 {gate_sha} != manifest")
    if args.require_gate_pass and (type(gate.get("exit_code")) is not int or gate.get("exit_code") != 0):
        errors.append(f"symbol floor gate exit code is {gate.get('exit_code')!r}, not 0")
    if args.require_identical_rebuild:
        rebuild = manifest.get("rebuild") or {}
        kinds = ["separate-build-dir"]
        if args.platform.startswith("windows-"):
            kinds.append(SAME_PATH_REBUILD)
        if (rebuild.get("kind") not in kinds or rebuild.get("identical") is not True
                or rebuild.get("sha256") != actual):
            errors.append(f"no identical rebuild in a separate build directory was recorded: {rebuild or None}")
    for error in errors:
        print(f"view-audio-archive: {error}", file=sys.stderr)
    if not errors:
        print(f"view-audio-archive: {args.archive.name} matches {args.manifest.name} "
              f"for {recorded_platform} at {recorded_sha}")
    return 1 if errors else 0


def verify_release(args: argparse.Namespace) -> int:
    """The consumer check: exact assets, checksums, attestation, manifest."""
    directory = args.dir.resolve()
    if not SHA_RE.fullmatch(args.source_sha):
        raise InputError(f"--source-sha must be a full 40-hex commit, got {args.source_sha!r}")
    present = {path.name for path in directory.iterdir() if path.is_file()} if directory.is_dir() else set()
    files = attested(args.platform)
    expected = set(files) | {BUNDLE}
    if present != expected:
        print(f"view-audio-archive: {directory} holds {sorted(present)}, not {sorted(expected)}",
              file=sys.stderr)
        return 1
    errors = []
    sums = {}
    for line in (directory / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
        digest, _, name = line.partition("  ")
        sums[name] = digest
    for name in files[:-1]:
        if sums.get(name) != sha256_file(directory / name):
            errors.append(f"SHA256SUMS does not hold for {name}")
    if set(sums) != set(files[:-1]):
        errors.append(f"SHA256SUMS lists {sorted(sums)}")
    # Token-free on purpose: the bundle alone must be enough for a consumer.
    env = {key: value for key, value in os.environ.items() if key not in ("GH_TOKEN", "GITHUB_TOKEN")}
    with tempfile.TemporaryDirectory() as config:
        env["GH_CONFIG_DIR"] = config
        for name in files:
            proc = run([args.gh, "attestation", "verify", str(directory / name),
                        "--bundle", str(directory / BUNDLE),
                        "--repo", args.repository,
                        "--signer-workflow", f"{args.repository}/{SIGNER_WORKFLOW}",
                        "--source-ref", "refs/heads/main",
                        "--source-digest", args.source_sha,
                        "--deny-self-hosted-runners"], env=env)
            if proc.returncode != 0:
                errors.append(f"attestation rejected {name}: {(proc.stderr or proc.stdout).strip()}")
    for error in errors:
        print(f"view-audio-archive: {error}", file=sys.stderr)
    if errors:
        return 1
    return verify(argparse.Namespace(
        archive=directory / files[0], manifest=directory / files[1],
        floor=directory / files[2], gate=directory / files[3], source_sha=args.source_sha,
        platform=args.platform,
        require_gate_pass=True, require_identical_rebuild=True))


def platforms(args: argparse.Namespace) -> int:
    if not SHA_RE.fullmatch(args.source_sha):
        raise InputError(f"--source-sha must be a full 40-hex commit, got {args.source_sha!r}")
    print(json.dumps([{"platform": name, "tag": f"{row.tag_prefix}/{args.source_sha}",
                       "archive": row.archive, "runner": row.runner}
                      for name, row in PLATFORMS.items()]))
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    desc = sub.add_parser("describe", help="write the manifest for a freshly built archive")
    desc.add_argument("--platform", choices=tuple(PLATFORMS), required=True)
    desc.add_argument("--archive", type=pathlib.Path, required=True)
    desc.add_argument("--source-sha", required=True)
    desc.add_argument("--source-root", type=pathlib.Path, required=True)
    desc.add_argument("--floor-out", type=pathlib.Path, required=True)
    desc.add_argument("--gate-out", type=pathlib.Path, required=True)
    desc.add_argument("--output", type=pathlib.Path, required=True)
    desc.add_argument("--check", action="append", default=[], metavar="NAME=ARCHIVE")
    desc.add_argument("--configure", action="append", default=[], metavar="-DNAME=VALUE",
                      help="a configure argument the archive was built with (pass as --configure=-DX=Y)")
    desc.add_argument("--cmake-cache", type=pathlib.Path)
    desc.add_argument("--rebuild-archive", type=pathlib.Path,
                      help="a second build of the same source, compared byte for byte")
    desc.add_argument("--build-dir", type=pathlib.Path,
                      help="the build directory the archive came from")
    desc.add_argument("--rebuild-dir", type=pathlib.Path,
                      help="the build directory --rebuild-archive came from")
    desc.add_argument("--nm")
    desc.add_argument("--cxxfilt")
    desc.set_defaults(func=describe)

    ver = sub.add_parser("verify", help="check an archive against its manifest")
    ver.add_argument("--archive", type=pathlib.Path, required=True)
    ver.add_argument("--manifest", type=pathlib.Path, required=True)
    ver.add_argument("--floor", type=pathlib.Path, required=True)
    ver.add_argument("--source-sha", required=True)
    ver.add_argument("--gate", type=pathlib.Path, required=True, help="the floor gate output")
    ver.add_argument("--require-gate-pass", action="store_true",
                     help="fail unless the recorded floor gate exited 0")
    ver.add_argument("--require-identical-rebuild", action="store_true",
                     help="fail unless a second clean build was recorded byte-identical: in a separate build "
                          "directory, or for Windows at the same path")
    ver.add_argument("--platform", choices=tuple(PLATFORMS), default=LEGACY_PLATFORM,
                     help="the platform the archive must be for (default: %(default)s)")
    ver.set_defaults(func=verify)

    rel = sub.add_parser("verify-release", help="the consumer check of a downloaded release")
    rel.add_argument("--dir", type=pathlib.Path, required=True, help="the downloaded release assets")
    rel.add_argument("--source-sha", required=True)
    rel.add_argument("--repository", required=True)
    rel.add_argument("--gh", default=shutil.which("gh") or "gh")
    rel.add_argument("--platform", choices=tuple(PLATFORMS), default=LEGACY_PLATFORM,
                     help="the platform the archive must be for (default: %(default)s)")
    rel.set_defaults(func=verify_release)

    found = sub.add_parser("msvc-tools", help="find the COFF symbol tools before a Windows build")
    found.add_argument("--platform", choices=tuple(p for p in PLATFORMS if p.startswith("windows-")), required=True)
    found.add_argument("--vs-root", type=pathlib.Path, help="default: what vswhere reports")
    found.add_argument("--env-file", type=pathlib.Path, help="append NM_TOOL and CXXFILT_TOOL to this file")
    found.set_defaults(func=msvc_tools)

    plat = sub.add_parser("platforms", help="print the platforms this commit is published for")
    plat.add_argument("--source-sha", required=True)
    plat.set_defaults(func=platforms)

    for name, func, help_text in (("check-draft", check_draft, "refuse a draft that is not exactly ours"),
                                  ("check-release", check_release, "check the published release")):
        chk = sub.add_parser(name, help=help_text)
        chk.add_argument("--releases", type=pathlib.Path, required=True,
                         help="JSON list of every release using the tag")
        chk.add_argument("--out", type=pathlib.Path, required=True, help="the assets this run publishes")
        chk.add_argument("--source-sha", required=True)
        if name == "check-release":
            chk.add_argument("--tag-ref", type=pathlib.Path, required=True,
                             help="'<object type> <sha>' of the tag ref")
        chk.set_defaults(func=func)

    args = parser.parse_args(argv)
    if args.command == "describe" and not args.check:
        parser.error("describe needs at least one --check library for the floor gate")
    try:
        return args.func(args)
    except InputError as exc:
        print(f"view-audio-archive: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
