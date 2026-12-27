#!/usr/bin/env python3
"""Generate, gate, and export Vellum extraction closures.

The manifest is derived from CMake's file-api codemodel after a clean configure.
It is intentionally a receipt generator, not a source-authority switch: exports
must land on a protected mirror ref and never rewrite Vellum main.
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
from functools import lru_cache
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path, PureWindowsPath
from typing import Iterable

import vellum_policy
from include_boundary import include_edges

# Every forbidden-subsystem form below derives from tools/scripts/vellum_policy.json.
_FORBIDDEN = vellum_policy.alternation()
FORBIDDEN_TARGET = re.compile(rf"(?:^|[-_:])({_FORBIDDEN})(?:$|[-_:])", re.I)
FORBIDDEN_INCLUDE = re.compile(rf"^pulp/(?:{_FORBIDDEN})(?:/|$)", re.I)
FORBIDDEN_ROOTS = vellum_policy.roots()
TEXT_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".m", ".mm", ".cmake"}
RESOURCE_EXTS = {".sksl", ".glsl", ".frag", ".vert", ".ttf", ".otf", ".woff", ".woff2"}
FULL_SHA_RE = re.compile(r"^([0-9a-f]{64}|[0-9a-f]{40})$")
# The Pulp-built Skia support library; the extraction unit that carries it is
# where Skia enters the unit graph.
SKIA_SUPPORT_TARGET = "pulp-skia-chromium-raw-ptr-compat"
# A CMake reference to a Pulp target the extraction must not carry.
FORBIDDEN_CMAKE_TARGET = re.compile(rf"\bpulp(?:-|::)(?:{_FORBIDDEN})\b", re.I)
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
EXTERNAL_RE = re.compile(r"^@external/(?P<slug>[^/]+)/(?P<pin>[^/]+)(?:/|$)")
BUILD_DEPS_RE = re.compile(r"^@build/_deps/(?:pulp-mutable-)?(?P<name>[^/]+?)-(?:src|build)(?:/|$)")
SKIA_CACHE_RE = re.compile(r"[A-Za-z0-9_]+(?:-[A-Za-z0-9_]+)*-(?P<asset>[0-9a-f]{64})-receipt-v\d+")
SKIA_RECEIPT = ".skia-generation-manifest.json"
SKIA_ASSET_STAMP = ".skia-asset-sha256"
# Utility targets a CMake generator (Visual Studio, Xcode) adds on its own and
# lists as a dependency of every real target.
GENERATOR_UTILITY_TARGETS = frozenset({"ZERO_CHECK", "ALL_BUILD", "INSTALL", "PACKAGE", "RUN_TESTS"})

# Targets a closure leaves out because Vellum has its own copy of their sources,
# with exactly the sources left out. A target with any other source stays in the
# closure's links, where the gate and export refuse it.
#
# windows_std_exceptions.cpp keeps the exception classes of the Skia and Dawn
# archives out of a Windows image. Each repository links those archives itself,
# so each has the file: Vellum's is gpu-runtime/src/windows_std_exceptions.cpp.
# Both copies go when https://github.com/Generous-Corp/vellum/issues/1568 is done.
SOURCES_VELLUM_ALREADY_HAS = {
    "pulp-windows-std-exceptions": ("tools/cmake/windows_std_exceptions.cpp",),
}

# The static archive FindSkia.cmake links (libskia.a, or skia.lib on Windows).
SKIA_ARCHIVE_NAMES = frozenset({"libskia.a", "skia.lib"})
SYSTEM_RE = re.compile(r"^@system/(?P<package>[^/]+)/(?P<version>[^/]+)(?:/|$)")
SYSTEM_PROVIDERS = {"dpkg", "rpm", "pkg-config", "windows-sdk", "msvc", "apple-sdk", "emsdk"}
# A host location at the start of a value or after a delimiter (``=``, quote,
# whitespace, ``:`` not opening a URL, or a compiler ``-I``/``-isystem`` flag).
HOST_PATH_RE = re.compile(r"(?:^|[=\"'\s]|:(?!//)|-I|-isystem)(?:/|~[/\\]|[A-Za-z]:[/\\]|\\\\)")
# A host location embedded after a doubled separator or named through a
# home-directory variable.
HOST_EMBEDDED_RE = re.compile(r"(?<!:)//+(?:Users|home|Volumes|private|tmp|var|root|mnt|opt)/|\$\{?HOME\b|%USERPROFILE%|%HOMEPATH%", re.I)
PARENT_SEGMENT_RE = re.compile(r"(?:^|[/\\])\.\.(?:[/\\]|$)")


def run(*cmd: str, cwd: Path | None = None) -> str:
    return subprocess.check_output(cmd, cwd=cwd, text=True, encoding="utf-8", stderr=subprocess.STDOUT).strip()


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def find_reply(build: Path, prefix: str) -> Path:
    replies = sorted((build / ".cmake/api/v1/reply").glob(prefix + "*.json"))
    if not replies:
        raise SystemExit(f"missing CMake file-api reply {prefix}*.json; configure after creating query")
    return replies[-1]


def codemodel(build: Path) -> tuple[dict, dict]:
    index = json.loads(find_reply(build, "index-").read_text(encoding="utf-8"))
    cm = next((x for x in index["reply"].values() if x.get("kind") == "codemodel"), None)
    if not cm:
        raise SystemExit("CMake file-api index has no codemodel reply")
    model = json.loads((build / ".cmake/api/v1/reply" / cm["jsonFile"]).read_text(encoding="utf-8"))
    configurations = model.get("configurations", [])
    if not configurations:
        raise SystemExit("CMake codemodel has no configuration")
    config = configurations[0]
    targets: dict[str, dict] = {}
    for entry in config.get("targets", []):
        data = json.loads((build / ".cmake/api/v1/reply" / entry["jsonFile"]).read_text(encoding="utf-8"))
        targets[data["id"]] = data
    return config, targets


def codemodel_source_root(build: Path) -> Path:
    """The directory the configure's CMakeLists.txt is in (relative paths start there)."""
    index = json.loads(find_reply(build, "index-").read_text(encoding="utf-8"))
    cm = next((x for x in index["reply"].values() if x.get("kind") == "codemodel"), None)
    if not cm:
        raise SystemExit("CMake file-api index has no codemodel reply")
    model = json.loads((build / ".cmake/api/v1/reply" / cm["jsonFile"]).read_text(encoding="utf-8"))
    return Path(model["paths"]["source"])


WINDOWS_ABSOLUTE_RE = re.compile(r"^[A-Za-z]:/")


def is_host_absolute(path: str) -> bool:
    """True for a normalized absolute path outside the checkout, on POSIX or Windows."""
    return path.startswith("/") or WINDOWS_ABSOLUTE_RE.match(path) is not None


def codemodel_path(raw: str, source: Path) -> Path:
    path = Path(raw)
    if path.is_absolute():
        return path.resolve()
    windows = PureWindowsPath(raw)
    if windows.drive or windows.root:
        raise SystemExit(f"CMake file-api path cannot be resolved on this host: {raw}")
    return (source / path).resolve()


def norm_path(raw: str, source: Path, build: Path) -> str:
    p = Path(raw)
    if not p.is_absolute():
        # File-api paths are relative to the codemodel source root unless
        # explicitly rooted.  Resolving against cwd made the manifest depend
        # on where the script was launched.
        p = source / p
    # Build directories normally live below the source checkout.  Check the
    # build root first or generated/FetchContent files would be mislabeled as
    # repository paths and become export members.
    try:
        return "@build/" + p.resolve().relative_to(build.resolve()).as_posix()
    except ValueError:
        try:
            return p.resolve().relative_to(source.resolve()).as_posix()
        except ValueError:
            # Forward slashes on every host, so a Windows path is recognized
            # as absolute and classified as an external input.
            return p.resolve().as_posix()


def resolve_include(name: str, origin: Path, include_dirs: list[Path], source: Path) -> Path | None:
    candidates = [origin.parent / name] + [d / name for d in include_dirs] + [source / name]
    for candidate in candidates:
        if candidate.is_file():
            return candidate.resolve()
    return None


def collect_headers(files: set[Path], include_dirs: list[Path], source: Path) -> set[Path]:
    queue = list(files)
    seen = set(files)
    while queue:
        path = queue.pop()
        if path.suffix.lower() not in TEXT_EXTS or not path.is_file():
            continue
        try:
            edges = include_edges(path)
        except OSError:
            continue
        for _line, _delimiter, name in edges:
            found = resolve_include(name, path, include_dirs, source)
            if found and found not in seen:
                seen.add(found)
                queue.append(found)
    return seen


HEADER_EXTS = {".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp"}
UNIT_HEADERS_FILE = "vellum-unit-headers.txt"


def unit_header_manifests(build: Path) -> dict[str, tuple[Path, list[str]]]:
    """Each D3 unit target's PULP_UNIT_HEADERS, as configure wrote them.

    Returns target -> (source dir, headers relative to it). A target that
    declares no manifest maps to an empty list.
    """
    path = build / UNIT_HEADERS_FILE
    if not path.is_file():
        raise SystemExit(f"{path} is missing; reconfigure with PULP_BUILD_TESTS=ON to write the unit header manifests")
    manifests: dict[str, tuple[Path, list[str]]] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        target, directory, headers = (line.split("\t") + ["", ""])[:3]
        manifests[target] = (Path(directory), [h for h in headers.split(";") if h])
    return manifests


def unit_public_headers(targets: dict, names: Iterable[str], source: Path,
                        manifests: dict[str, tuple[Path, list[str]]]) -> tuple[set[Path], dict[str, list[str]]]:
    """The public headers the selected targets declare, checked against disk.

    A unit's public surface is its reviewed PULP_UNIT_HEADERS list, not only
    the headers its own sources happen to include: a header-only API or an
    umbrella header no unit source includes would otherwise be missing from the
    export. Every listed header must exist. Where every configured target of a
    source directory is selected and at least one declares a manifest, the
    manifests must together list every header under that directory's
    ``include/``; a directory that also holds other units' targets
    (``core/view``) cannot be checked by directory and relies on the list.
    """
    selected = set(names)
    by_dir: dict[str, set[str]] = {}
    for data in targets.values():
        directory = (data.get("paths") or {}).get("source")
        if directory and data.get("name"):
            by_dir.setdefault(directory, set()).add(data["name"])
    files: set[Path] = set()
    declared: dict[str, list[str]] = {}
    covered: dict[Path, set[Path]] = {}
    problems: list[str] = []
    for name in sorted(selected):
        directory, headers = manifests.get(name, (Path(), []))
        if not headers:
            continue
        rels = []
        for header in headers:
            path = (directory / header).resolve()
            if not path.is_file():
                problems.append(f"{name}: PULP_UNIT_HEADERS lists {header}, which does not exist")
                continue
            files.add(path)
            covered.setdefault(directory.resolve(), set()).add(path)
            rels.append(path.relative_to(source).as_posix())
        declared[name] = sorted(rels)
    for directory, listed in sorted(covered.items()):
        try:
            rel_dir = directory.relative_to(source).as_posix()
        except ValueError:
            continue
        if by_dir.get(rel_dir, set()) - selected:
            continue
        include_root = directory / "include"
        present = {p.resolve() for p in include_root.rglob("*") if p.is_file() and p.suffix.lower() in HEADER_EXTS} \
            if include_root.is_dir() else set()
        unlisted = sorted(p.relative_to(source).as_posix() for p in present - listed)
        problems += [f"{rel_dir}: public header {rel} is not in any PULP_UNIT_HEADERS" for rel in unlisted]
    if problems:
        raise SystemExit("unit header manifests are inconsistent:\n  " + "\n  ".join(problems))
    return files, declared


def fetchcontent_pins(source: Path, *, candidate_platform: str | None = None,
                      renderer_platform: str | None = None) -> dict[str, dict]:
    """Return repository and checked-in commit pins keyed by dependency name.

    The pin is the 40-hex commit the dependency must be built from: the
    manifest's ``upstream.commit`` when it records one, otherwise the full hash
    ``setup.sh`` seeds the shared cache with, otherwise a full hash in the
    manifest version. A dependency known only by tag keeps that tag, and the
    gate refuses any row that names it.
    """
    manifest = source / "tools" / "deps" / "manifest.json"
    try:
        payload = json.loads(manifest.read_text(encoding="utf-8"))
        rows = payload.get("dependencies", []) if isinstance(payload, dict) else payload
    except (OSError, json.JSONDecodeError):
        return {}
    pins: dict[str, dict] = {}
    setup_text = ""
    try:
        setup_text = (source / "setup.sh").read_text(encoding="utf-8")
    except OSError:
        pass
    for row in rows:
        name = str(row.get("name", "")).lower()
        determinism = row.get("determinism") if isinstance(row.get("determinism"), dict) else {}
        if name == "skia" and FULL_SHA_RE.fullmatch(str(determinism.get("skia_commit", ""))):
            # The prebuilt toolchain is identified by the Skia commit it was
            # built from plus the sha256 of the release asset that was unpacked.
            assets = sorted({
                str(asset.get("sha256", "")).lower()
                for asset in (determinism.get("release_assets") or {}).values()
                if isinstance(asset, dict) and SHA256_RE.fullmatch(str(asset.get("sha256", "")).lower())
            })
            pins[name] = {"source": str(row.get("repository")), "pin": determinism["skia_commit"], "assets": assets}
            continue
        if row.get("source_kind") != "fetchcontent":
            continue
        repository = row.get("repository")
        upstream = row.get("upstream") if isinstance(row.get("upstream"), dict) else {}
        match = re.search(r"\b(?:[0-9a-f]{64}|[0-9a-f]{40})\b", str(row.get("version", "")))
        pin = match.group(0) if match else str(upstream.get("ref", ""))
        setup_match = re.search(
            rf'ensure_shared_git_source_with_retry\s+"{re.escape(name)}"[^\n]*\n\s+"((?:[0-9a-f]{{64}}|[0-9a-f]{{40}}))"',
            setup_text,
            re.IGNORECASE,
        )
        if setup_match:
            pin = setup_match.group(1)
        if FULL_SHA_RE.fullmatch(str(upstream.get("commit", ""))):
            pin = str(upstream["commit"])
        if name and repository and pin:
            pins[name] = {"source": str(repository), "pin": pin}
    if candidate_platform is not None or renderer_platform is not None:
        from fetch_skia_for_release import candidate_renderer

        renderer = candidate_renderer(candidate_platform or renderer_platform, source)
        pins["skia"] = {"source": pins["skia"]["source"], "pin": renderer["skia_commit"],
                        "assets": [renderer["asset"]["sha256"]]}
    return pins


def _compact(value: str) -> str:
    return re.sub(r"[^a-z0-9]", "", value.lower())


def dependency_slug(name: str) -> str:
    """Stable path segment for a dependency name such as ``mbed tls``."""
    return re.sub(r"[^a-z0-9._-]+", "-", name.lower()).strip("-")


def dependency_key(name: str, pins: dict[str, dict]) -> str:
    """Map a FetchContent or cache directory name onto its manifest row."""
    wanted = _compact(name)
    if not wanted:
        return ""
    for candidate in pins:
        if _compact(candidate) == wanted or dependency_slug(candidate) == name.lower():
            return candidate
    prefixed = [candidate for candidate in pins if _compact(candidate).startswith(wanted)]
    return prefixed[0] if len(prefixed) == 1 else ""


def cmake_cache_entries(build: Path) -> dict[str, str]:
    """Return ``NAME:TYPE=value`` entries from a build's CMakeCache.txt."""
    try:
        text = (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return {}
    return {m.group(1): m.group(2).strip() for m in re.finditer(r"^([^#/\s][^:=]*):[A-Z]+=(.*)$", text, re.M)}


def _text_sha256(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def _try_run(*cmd: str, env: dict | None = None) -> str:
    try:
        return subprocess.check_output(cmd, text=True, encoding="utf-8", stderr=subprocess.DEVNULL, env=env).strip()
    except (subprocess.CalledProcessError, OSError):
        return ""


def _dpkg_owner(path: str) -> tuple[str, str] | None:
    """The single dpkg package that owns ``path`` and its version."""
    owners = _try_run("dpkg-query", "-S", path)
    lines = [line for line in owners.splitlines() if line.endswith(": " + path) and not line.startswith("diversion")]
    if len(lines) != 1:
        return None
    packages = [p.strip() for p in lines[0].rsplit(": ", 1)[0].split(",")]
    if len(packages) != 1 or not packages[0]:
        return None
    version = _try_run("dpkg-query", "-W", "-f", "${Version}", packages[0])
    return (packages[0].split(":", 1)[0], version) if version else None


def _rpm_owner(path: str) -> tuple[str, str] | None:
    """The single rpm package that owns ``path`` and its version."""
    owners = _try_run("rpm", "-qf", "--queryformat", "%{NAME}\t%{VERSION}-%{RELEASE}\n", path).splitlines()
    rows = [line.split("\t") for line in owners if "\t" in line]
    return (rows[0][0], rows[0][1]) if len(rows) == 1 and all(rows[0]) else None


PKG_CONFIG_SYSTEM_DIRS = ("/usr/lib", "/usr/lib64", "/usr/share/pkgconfig", "/usr/local/lib", "/usr/local/share/pkgconfig")


def _pkg_config_owner(path: str, module: str) -> tuple[str, str] | None:
    """A pkg-config module that declares the directory holding ``path``.

    Only the system search path counts: ``PKG_CONFIG_PATH`` and friends are
    removed so an environment cannot supply a module, and the module's ``.pc``
    file must itself live in a system pkgconfig directory.
    """
    env = {k: v for k, v in os.environ.items() if not k.startswith("PKG_CONFIG")}
    pc_dir = _try_run("pkg-config", "--variable=pcfiledir", module, env=env)
    if not pc_dir or not pc_dir.startswith(PKG_CONFIG_SYSTEM_DIRS):
        return None
    dirs = [flag[2:] for flag in _try_run("pkg-config", "--cflags-only-I", module, env=env).split() if flag.startswith("-I")]
    dirs.append(_try_run("pkg-config", "--variable=includedir", module, env=env))
    if not any(d and (path == d or path.startswith(d.rstrip("/") + "/")) for d in dirs):
        return None
    version = _try_run("pkg-config", "--modversion", module, env=env)
    return (module, version) if version else None


def system_identity(raw: str, probe=None) -> dict[str, str] | None:
    """Identify a toolchain or operating-system path by who owns it.

    System headers are not Pulp inputs and carry no Pulp pin, but a closure
    records the package that owns them: ``@system/<package>/<version>/<path>``.
    Ownership comes from the package database (dpkg, then rpm) for the exact
    path; a pkg-config module counts only when no package database owns the
    path and the module itself declares the directory. A Windows, MSVC or
    Apple SDK path is owned by the SDK it names. A path that does not exist,
    or that nothing owns, has no identity. ``probe`` replaces the host
    queries in tests.
    """
    value = raw.replace("\\", "/")
    probe = probe or {}
    exists = probe.get("exists", lambda p: Path(p).exists())
    windows_sdk = re.search(r"/Windows Kits/\d+/Include/(?P<version>[0-9.]+)(?:/(?P<rest>.*))?$", value, re.I)
    msvc = re.search(r"/VC/Tools/MSVC/(?P<version>[0-9.]+)(?:/(?P<rest>.*))?$", value, re.I)
    apple_sdk = re.search(r"/SDKs/(?P<platform>[A-Za-z]+?)(?P<version>[0-9.]+)\.sdk(?:/(?P<rest>.*))?$", value)
    unix = re.match(r"^/usr(?:/local)?/include(?:/(?P<rest>.*))?$", value)
    emsdk = re.search(r"^(?P<root>.+?/upstream/emscripten)/(?:cache/sysroot|system)/(?P<rest>include(?:/.*)?)$", value)
    if not (windows_sdk or msvc or apple_sdk or unix or emsdk) or not exists(raw):
        return None
    if emsdk:
        version = emsdk_version(emsdk.group("root"), probe)
        return _system_row("emsdk", version, emsdk.group("rest"), "emsdk") if version else None
    if windows_sdk:
        return _system_row("windows-sdk", windows_sdk.group("version"), windows_sdk.group("rest") or "", "windows-sdk")
    if msvc:
        return _system_row("msvc", msvc.group("version"), msvc.group("rest") or "", "msvc")
    if apple_sdk:
        return _system_row(f"{apple_sdk.group('platform').lower()}-sdk", apple_sdk.group("version"), apple_sdk.group("rest") or "", "apple-sdk")
    rest = unix.group("rest") or ""
    owner, provider = probe.get("dpkg", _dpkg_owner)(value), "dpkg"
    if not owner:
        owner, provider = probe.get("rpm", _rpm_owner)(value), "rpm"
    if not owner and rest:
        owner, provider = probe.get("pkg-config", _pkg_config_owner)(value, rest.split("/", 1)[0]), "pkg-config"
    if not owner:
        return None
    return _system_row(owner[0], owner[1], rest, provider)


def emsdk_version(root: str, probe: dict | None = None) -> str | None:
    """The Emscripten release an ``upstream/emscripten`` tree declares, or None.

    The tree's own ``emscripten-version.txt`` is the identity: a sysroot path
    is owned by the release that wrote it, not by a package database.
    """
    read = (probe or {}).get("read_text", lambda p: Path(p).read_text(encoding="utf-8"))
    try:
        text = read(f"{root}/emscripten-version.txt")
    except OSError:
        return None
    version = text.strip().strip('"')
    return version if re.fullmatch(r"\d+\.\d+\.\d+", version) else None


def _system_row(package: str, version: str, rest: str, provider: str) -> dict[str, str]:
    version = re.sub(r"[^A-Za-z0-9.+~_-]", "_", version)
    path = f"@system/{dependency_slug(package)}/{version}" + (f"/{rest}" if rest else "")
    return {"path": path, "source": "system", "pin": version, "package": dependency_slug(package), "provider": provider}


def git_blob_sha256(root: Path, commit: str, rels: Iterable[str]) -> dict[str, str]:
    """sha256 of each ``commit:rel`` blob in a checkout; missing blobs are omitted."""
    rels = list(dict.fromkeys(rels))
    if not rels:
        return {}
    try:
        out = subprocess.run(["git", "--no-optional-locks", "-C", str(root), "cat-file", "--batch"],
                             input="".join(f"{commit}:{rel}\n" for rel in rels).encode("utf-8"),
                             capture_output=True, check=True).stdout
    except (subprocess.CalledProcessError, OSError):
        return {}
    digests: dict[str, str] = {}
    offset = 0
    for rel in rels:
        end = out.index(b"\n", offset)
        header = out[offset:end].split()
        offset = end + 1
        if len(header) == 3 and header[1] == b"blob":
            size = int(header[2])
            digests[rel] = hashlib.sha256(out[offset:offset + size]).hexdigest()
            offset += size + 1
    return digests


def tree_sha256(root: Path, exclude: Iterable[str] = ()) -> str:
    """Digest of every file under ``root``: its relative path and its bytes."""
    skip = set(exclude)
    h = hashlib.sha256()
    for path in sorted(p for p in root.rglob("*") if p.is_file() and not p.is_symlink()):
        rel = path.relative_to(root).as_posix()
        if rel not in skip:
            h.update(f"{rel}\0{sha256(path)}\n".encode("utf-8"))
    return h.hexdigest()


PATCH_RECIPE_ID = "pulp.vellum.patch-id.v1"
PATCH_RECIPE_FORMULA = ("sha256(utf8('patch-set:' + patch_set.key + '\\nbase-modification:' + base_modification"
                        " + '\\ncopy-tree:' + copy_tree + '\\n'))")


def patch_id(key: str, base_modification: str, copy_tree: str) -> str:
    """The patch identity ``PATCH_RECIPE_ID`` defines over its recorded inputs."""
    return _text_sha256(f"patch-set:{key}\nbase-modification:{base_modification}\ncopy-tree:{copy_tree}\n")


def git_blob_id(data: bytes, expected: str = "") -> str:
    """The git blob id of ``data``, as ``git hash-object`` computes it.

    A 64-hex ``expected`` id or the ``sha256`` format name selects SHA-256. Anything else selects SHA-1.
    """
    algorithm = hashlib.sha256 if expected == "sha256" or len(expected) == 64 else hashlib.sha1
    return algorithm(b"blob %d\0" % len(data) + data).hexdigest()


def git_object_format(repository: Path) -> str:
    """Return the object format configured by a repository."""
    try:
        return run("git", "-C", str(repository), "rev-parse", "--show-object-format")
    except (subprocess.CalledProcessError, OSError):
        return "sha1"


def patch_set_source(source: Path, key: str) -> dict | None:
    """The repository patch-set file whose sha256 is the copy's patch-set key."""
    for candidate in sorted((source / "tools/cmake").glob("PulpPatch*.cmake")):
        data = candidate.read_bytes()
        if hashlib.sha256(data).hexdigest() == key:
            return {"pulp_path": candidate.relative_to(source).as_posix(), "pulp_blob": git_blob_id(data, git_object_format(source)), "key": key}
    return None


def patch_violations(row: dict, source: Path | None) -> list[str]:
    """A patched row must carry, and recompute from, every input of its id.

    With the repository at hand the patch-set file must still hash to the
    recorded key and blob.
    """
    path = row.get("path")
    patch_set = row.get("patch_set")
    recipe = row.get("patch_recipe")
    base = row.get("base_modification")
    copy = row.get("copy_tree")
    if not isinstance(patch_set, dict) or not isinstance(recipe, dict) or recipe.get("id") != PATCH_RECIPE_ID \
            or not SHA256_RE.fullmatch(str(patch_set.get("key", ""))) or not re.fullmatch(r"(?:[0-9a-f]{64}|[0-9a-f]{40})", str(patch_set.get("pulp_blob", ""))) \
            or not isinstance(patch_set.get("pulp_path"), str) or host_path(patch_set["pulp_path"]) \
            or not (base == "" or SHA256_RE.fullmatch(str(base))) or not SHA256_RE.fullmatch(str(copy)):
        return [f"patched external input lacks its patch-set provenance {path}"]
    violations: list[str] = []
    if row.get("patch") != patch_id(patch_set["key"], base, copy):
        violations.append(f"patched external input id does not recompute from its recorded inputs {path}")
    replay = recipe.get("replay")
    if not isinstance(replay, dict) or replay.get("method") != PATCH_REPLAY_METHOD \
            or replay.get("patch_set_blob") != patch_set["pulp_blob"] \
            or not isinstance(replay.get("functions"), list) or not replay["functions"] \
            or not all(isinstance(f, str) and re.fullmatch(r"pulp_patch_[A-Za-z0-9_]+", f) for f in replay["functions"]):
        violations.append(f"patched external input does not record a complete replay {path}")
    if source is not None:
        candidate = source / patch_set["pulp_path"]
        if candidate.is_file():
            data = candidate.read_bytes()
            if hashlib.sha256(data).hexdigest() != patch_set["key"] or git_blob_id(data, git_object_format(source)) != patch_set["pulp_blob"]:
                violations.append(f"patch-set source does not match its recorded key and blob {path}")
            elif isinstance(replay, dict) and replay.get("functions") != patch_functions(candidate):
                violations.append(f"replay functions are not the patch set's functions in order {path}")
        else:
            violations.append(f"patch-set source is missing {patch_set['pulp_path']} {path}")
    return violations


PATCH_REPLAY_METHOD = ("export the pinned commit with `git archive <pin>`; in a CMake -P script, include the "
                       "patch-set file whose git blob is patch_set_blob and call each name in functions, in "
                       "order, with the exported tree's root; copy_tree is the digest of the result")


def patch_functions(patch_file: Path) -> list[str]:
    """The ``pulp_patch_*`` functions a patch-set file defines, in definition order."""
    return re.findall(r"^\s*function\(\s*(pulp_patch_[A-Za-z0-9_]+)",
                      patch_file.read_text(encoding="utf-8", errors="replace"), re.M)


def patch_replay(patch_file: Path, blob: str) -> dict:
    """The replay a patched row records: everything needed to rebuild its bytes."""
    return {"method": PATCH_REPLAY_METHOD, "patch_set_blob": blob, "functions": patch_functions(patch_file)}


def replay_patch_set(base: Path, pin: str, patch_file: Path, cmake: str = "cmake") -> dict | None:
    """The tree a patched copy must hold: ``pin`` from ``base``'s object store
    with the patch set replayed. Returns its digest and per-file digests."""
    if not (base / ".git").exists() or not patch_file.is_file():
        return None
    functions = patch_functions(patch_file)
    import tarfile
    import tempfile
    with tempfile.TemporaryDirectory(prefix="pulp-patch-replay-") as td:
        tree = Path(td) / "tree"
        tree.mkdir()
        try:
            commit = run("git", "--no-optional-locks", "-C", str(base), "rev-parse", f"{pin}^{{commit}}")
            archive = subprocess.run(["git", "--no-optional-locks", "-C", str(base), "archive", "--format=tar", commit],
                                     capture_output=True, check=True).stdout
        except (subprocess.CalledProcessError, OSError):
            return None
        with tarfile.open(fileobj=__import__("io").BytesIO(archive)) as tar:
            if hasattr(tarfile, "data_filter"):
                tar.extractall(tree, filter="data")
            else:
                tar.extractall(tree)
        script = Path(td) / "replay.cmake"
        script.write_text(f'include("{patch_file.as_posix()}")\n' + "".join(
            f'{name}("{tree.as_posix()}")\n' for name in functions), encoding="utf-8")
        try:
            subprocess.run([cmake, "-P", str(script)], capture_output=True, check=True)
        except (subprocess.CalledProcessError, OSError):
            return None
        files = {path.relative_to(tree).as_posix(): sha256(path)
                 for path in tree.rglob("*") if path.is_file() and not path.is_symlink()}
        return {"commit": commit, "tree": tree_sha256(tree), "files": files}


class ExternalResolver:
    """Assign every build-machine input a host-independent identity.

    A FetchContent file becomes ``@external/<dependency>/<commit>/<path>``.
    The checkout must hold exactly the checked-in commit; each file row also
    records the sha256 of the bytes that were compiled. A source whose bytes
    differ from that commit (a Pulp-patched build-local copy, or a modified
    checkout) is recorded as ``patched`` under
    ``@external/<dependency>/<commit>+patch-<id>/``, where the patch identity
    covers the patch set and any local modification. A checkout that cannot
    prove its commit is left ``unresolved`` so the gate rejects it.

    The prebuilt Skia toolchain is keyed by its Skia commit and the release
    asset sealed in the cache generation's receipt; each file must match the
    receipt's digest. Toolchain and operating-system headers get an
    ``@system/`` identity.
    """

    def __init__(self, source: Path, build: Path | None, pins: dict[str, dict] | None = None, system_probe=None):
        self.source = source.resolve()
        self.build = build.resolve() if build else None
        self.pins = fetchcontent_pins(source) if pins is None else pins
        cache = cmake_cache_entries(build) if build else {}
        self.build_deps = self.build / "_deps" if self.build else None
        configured_base = cache.get("FETCHCONTENT_BASE_DIR")
        self.fetchcontent_base = Path(configured_base).resolve() if configured_base else self.build_deps
        self.roots: dict[Path, str] = {}
        for key, value in cache.items():
            if key.startswith("FETCHCONTENT_SOURCE_DIR_") and value:
                self.roots[Path(value).resolve()] = key.removeprefix("FETCHCONTENT_SOURCE_DIR_").lower()
        self.system_probe = system_probe
        self.cmake = cache.get("CMAKE_COMMAND") or shutil.which("cmake") or "cmake"
        self._states: dict[Path, dict] = {}
        self._skia: dict[Path, dict | None] = {}
        self.cache = cache
        # Absolute path of each Skia archive a link input names, so the closure can list it as a verified input.
        self.archive_paths: dict[str, Path] = {}

    def _git_state(self, root: Path, pin: str) -> dict | None:
        """Commit and local-modification identity of a git checkout.

        A checkout that converts line endings on checkout (``core.autocrlf
        true``) holds bytes that are not its commit's blobs, so it is never
        identified.
        """
        if not (root / ".git").exists():
            return None
        # Shared caches are read by concurrent builds: never take the index
        # lock, and treat a failed query as unproven rather than clean.
        git = ("git", "--no-optional-locks", "-C", str(root))
        try:
            head = run(*git, "rev-parse", "HEAD")
            target = run(*git, "rev-parse", f"{pin}^{{commit}}")
            diff = run(*git, "diff", "--binary", "HEAD")
            tracked = set(run(*git, "ls-files", "-z").split("\0"))
            autocrlf = _try_run(*git, "config", "--get", "core.autocrlf").lower()
        except (subprocess.CalledProcessError, OSError):
            return None
        if not FULL_SHA_RE.fullmatch(head) or head != target or autocrlf == "true":
            return None
        return {"commit": head, "modification": _text_sha256(diff) if diff else "", "tracked": tracked}

    def _state(self, root: Path, pin: str) -> dict | None:
        """Identity of the bytes under one dependency root, or None."""
        if root in self._states:
            return self._states[root]
        state = None
        if FULL_SHA_RE.fullmatch(pin):
            stamp = root / ".pulp-source-key"
            if stamp.is_file() and not (root / ".git").exists():
                # A build-local copy that Pulp patches: its stamp names the
                # shared checkout it was copied from and the patch-set key.
                lines = stamp.read_text(encoding="utf-8", errors="replace").splitlines()
                key = lines[1].strip().lower() if len(lines) >= 2 else ""
                source_of_patch = patch_set_source(self.source, key) if SHA256_RE.fullmatch(key) else None
                expected = (replay_patch_set(Path(lines[0]).resolve(), pin, self.source / source_of_patch["pulp_path"], self.cmake)
                            if source_of_patch and lines[0] else None)
                if expected:
                    # The copy's identity comes from the pinned commit in the
                    # base's object store with the patch set replayed onto it,
                    # so the base's working tree never affects it. Each row is
                    # then checked against the bytes that were compiled.
                    state = {"commit": expected["commit"], "tracked": None, "expected": expected["files"],
                             "patch": patch_id(key, "", expected["tree"]),
                             "patch_fields": {"patch_set": source_of_patch, "base_modification": "",
                                              "copy_tree": expected["tree"],
                                              "patch_recipe": {"id": PATCH_RECIPE_ID, "formula": PATCH_RECIPE_FORMULA,
                                                               "replay": patch_replay(self.source / source_of_patch["pulp_path"], source_of_patch["pulp_blob"])}}}
            else:
                base = self._git_state(root, pin)
                if base and not base["modification"]:
                    state = {"commit": base["commit"], "tracked": base["tracked"], "root": root, "patch": ""}
                elif base and base["modification"]:
                    actual = {
                        path.relative_to(root).as_posix(): sha256(path)
                        for path in root.rglob("*")
                        if path.is_file() and not path.is_symlink() and ".git" not in path.relative_to(root).parts
                    }
                    for patch_file in sorted((self.source / "tools/cmake").glob("PulpPatch*.cmake")):
                        expected = replay_patch_set(root, pin, patch_file, self.cmake)
                        if not expected or actual != expected["files"]:
                            continue
                        key = hashlib.sha256(patch_file.read_bytes()).hexdigest()
                        patch_set = patch_set_source(self.source, key)
                        if patch_set:
                            state = {"commit": expected["commit"], "tracked": None,
                                     "expected": expected["files"],
                                     "patch": patch_id(key, base["modification"], expected["tree"]),
                                     "patch_fields": {"patch_set": patch_set,
                                                      "base_modification": base["modification"],
                                                      "copy_tree": expected["tree"],
                                                      "patch_recipe": {"id": PATCH_RECIPE_ID,
                                                                       "formula": PATCH_RECIPE_FORMULA,
                                                                       "replay": patch_replay(patch_file, patch_set["pulp_blob"])}},
                                     }
                        break
        self._states[root] = state
        return state

    def _locate(self, path: Path) -> tuple[str, Path, str] | None:
        for base in dict.fromkeys((self.fetchcontent_base, self.build_deps)):
            if base is None:
                continue
            try:
                rel = path.relative_to(base)
            except ValueError:
                rel = None
            if rel is not None and rel.parts:
                match = re.fullmatch(r"(?:pulp-mutable-)?(?P<name>.+?)-src", rel.parts[0])
                if match:
                    return match.group("name"), base / rel.parts[0], Path(*rel.parts[1:]).as_posix() if len(rel.parts) > 1 else ""
        for root, name in self.roots.items():
            try:
                rel = path.relative_to(root)
            except ValueError:
                continue
            return name, root, "" if rel.as_posix() == "." else rel.as_posix()
        return None

    def fetchcontent_build_relative(self, path: Path) -> str | None:
        if self.fetchcontent_base is None:
            return None
        try:
            rel = path.relative_to(self.fetchcontent_base)
        except ValueError:
            return None
        # Keep the spelling the mirror uses for dependency-generated inputs,
        # even when CMake puts their build trees outside the Pulp build.
        if rel.parts and rel.parts[0].endswith("-build"):
            return "@build/_deps/" + rel.as_posix()
        return None

    def is_fetchcontent_source(self, path: Path) -> bool:
        return self._locate(path) is not None

    def _skia_root(self, path: Path) -> tuple[Path, str] | None:
        for parent in (path, *path.parents):
            if SKIA_CACHE_RE.fullmatch(parent.name) and (parent / SKIA_RECEIPT).is_file():
                rel = path.relative_to(parent).as_posix()
                return parent, "" if rel == "." else rel
            # Release workflows stage the same sealed generation at the fixed
            # checkout path external/skia-build instead of the host cache name.
            # The receipt and asset stamp are the identity in that mode.
            if ((parent / SKIA_RECEIPT).is_file()
                    and (parent / SKIA_ASSET_STAMP).is_file()
                    and re.fullmatch(r"[0-9a-f]{64}",
                                     (parent / SKIA_ASSET_STAMP).read_text(encoding="utf-8").strip())):
                rel = path.relative_to(parent).as_posix()
                return parent, "" if rel == "." else rel
        return None

    def _skia_receipt(self, root: Path) -> dict | None:
        if root not in self._skia:
            receipt = None
            try:
                data = json.loads((root / SKIA_RECEIPT).read_text(encoding="utf-8"))
                stamp = (root / SKIA_ASSET_STAMP).read_text(encoding="utf-8").strip()
                match = SKIA_CACHE_RE.fullmatch(root.name)
                asset = (match.group("asset") if match else
                         (root / SKIA_ASSET_STAMP).read_text(encoding="utf-8").strip())
                if data.get("asset_sha256") == asset == stamp:
                    receipt = {"asset": asset, "files": {row["path"]: row["sha256"] for row in data.get("files", []) if isinstance(row, dict)}}
            except (OSError, ValueError, KeyError, TypeError, json.JSONDecodeError):
                receipt = None
            self._skia[root] = receipt
        return self._skia[root]

    def identify(self, raw: str, digest: bool = True) -> dict[str, str]:
        """Return the external-input row for an absolute or ``@build/`` path."""
        value = raw.replace("\\", "/")
        system = system_identity(value, self.system_probe)
        if system:
            system_path = Path(value)
            return system | ({"sha256": sha256(system_path)} if digest and system_path.is_file() else {})
        if value.startswith("@build/") and self.build:
            path = (self.build / value.removeprefix("@build/")).resolve()
        else:
            path = Path(value).resolve() if Path(value).is_absolute() else Path(value)
        unresolved = {"path": value, "source": "build-tree", "pin": "unresolved"}
        file_digest = sha256(path) if digest and path.is_file() else ""
        skia_root = self._skia_root(path)
        metadata = self.pins.get("skia")
        if skia_root and metadata:
            root, rest = skia_root
            receipt = self._skia_receipt(root)
            if not receipt or (file_digest and receipt["files"].get(rest) != file_digest):
                return unresolved
            row = {"path": f"@external/skia/{metadata['pin']}" + (f"/{rest}" if rest else ""),
                   "source": metadata["source"], "pin": metadata["pin"], "asset_sha256": receipt["asset"]}
            return row | ({"sha256": file_digest} if file_digest else {})
        located = self._locate(path)
        key = dependency_key(located[0], self.pins) if located else ""
        if not located or not key:
            return unresolved
        _name, root, rel = located
        metadata = self.pins[key]
        state = self._state(root, str(metadata["pin"]))
        unproven = {"path": value, "source": metadata["source"], "pin": "unresolved"}
        if not state:
            reason = ("the patched copy's pin or patch set cannot be replayed from its base checkout"
                      if (root / ".pulp-source-key").is_file() else
                      "the checkout is not at its pin, is modified, or converts line endings")
            return unproven | {"reason": reason}
        if rel and path.is_file() and state["tracked"] is not None and rel not in state["tracked"]:
            # An untracked file in a checkout is not part of the pinned commit.
            return unproven | {"reason": "the file is not tracked at the pin"}
        if state["patch"] and file_digest and state["expected"].get(rel) != file_digest:
            return unproven | {"reason": "the bytes differ from the pin with its patch set replayed"}
        if not state["patch"] and file_digest and git_blob_sha256(state["root"], state["commit"], [rel]).get(rel) != file_digest:
            # A clean checkout's file must be the pinned blob byte for byte; a
            # difference git status hides (assume-unchanged) is not clean.
            return unproven | {"reason": "the bytes differ from the pinned blob"}
        marker = state["commit"] + (f"+patch-{state['patch'][:16]}" if state["patch"] else "")
        row = {"path": f"@external/{dependency_slug(key)}/{marker}" + (f"/{rel}" if rel else ""),
               "source": metadata["source"], "pin": state["commit"]}
        if state["patch"]:
            row |= {"patched": True, "patch": state["patch"], **state["patch_fields"]}
        return row | ({"sha256": file_digest} if file_digest else {})

    def external_link_input(self, path: Path) -> dict | None:
        """The prebuilt Skia toolchain an include directory reaches, as a link input."""
        located = self._skia_root(path)
        metadata = self.pins.get("skia")
        if not located or not metadata:
            return None
        root = located[0]
        receipt = self._skia_receipt(root)
        if not receipt:
            return None
        # The include directory alone proves nothing about what links. Bind the
        # row to the one Skia archive of this generation, by receipt and bytes.
        archives = sorted(rel for rel in receipt["files"] if Path(rel).name in SKIA_ARCHIVE_NAMES)
        if any("/ios-gpu/" in f"/{rel}" for rel in archives):
            # FindSkia.cmake links the per-arch directory the configure's SDK and architecture select.
            wanted = ios_skia_arch_dir(self.cache)
            archives = [rel for rel in archives if Path(rel).parent.name == wanted]
        if len(archives) != 1:
            return None
        archive = root / archives[0]
        digest = sha256(archive) if archive.is_file() and not archive.is_symlink() else ""
        if not digest or digest != receipt["files"][archives[0]]:
            return None
        name = f"@external/skia/{metadata['pin']}/{archives[0]}"
        self.archive_paths[name] = archive
        return {"dependency": "skia", "source": metadata["source"], "pin": metadata["pin"], "asset_sha256": receipt["asset"],
                "archive": {"path": name, "sha256": digest}}

    def portable(self, raw: str) -> str:
        """Express an include directory without host-specific prefixes."""
        system = system_identity(raw.replace("\\", "/"), self.system_probe)
        if system:
            return system["path"]
        path = codemodel_path(raw, self.source)
        if self.is_fetchcontent_source(path):
            return self.identify(path.as_posix(), digest=False)["path"]
        fetchcontent_build = self.fetchcontent_build_relative(path)
        if fetchcontent_build:
            return fetchcontent_build
        if self.build:
            try:
                return "@build/" + path.relative_to(self.build).as_posix()
            except ValueError:
                pass
        try:
            rel = path.relative_to(self.source).as_posix()
            return "." if rel == "." else rel
        except ValueError:
            return self.identify(str(path), digest=False)["path"]


def _npm_lock_pin(path: str) -> str:
    """The lockfile digest that pins an npm row, or "" when it has none."""
    if "/node_modules/" not in path:
        return ""
    lock = Path(__file__).resolve().parents[2] / path.split("/node_modules/", 1)[0] / "package-lock.json"
    return "sha256:" + sha256(lock) if lock.is_file() else ""


def external_input_violations(data: dict) -> list[str]:
    """Require every external row to carry a verified immutable identity.

    A FetchContent row needs the manifest's repository, the checked-in 40-hex
    commit, and a path marker naming that commit; a patched row also needs its
    patch identity and the digest of its bytes. The Skia row needs a release
    asset the manifest lists. A system row needs a package and version. npm
    rows need the digest of the lockfile they come from.
    """
    source_root = data.get("source_root")
    if source_root in (".", None):
        source_root = str(Path(__file__).resolve().parents[2])
    pins = fetchcontent_pins(Path(source_root))
    if not pins:
        pins = fetchcontent_pins(Path(__file__).resolve().parents[2])
    slugs = {dependency_slug(name): name for name in pins}
    violations: list[str] = []
    clean_rows: list[tuple[str, str, dict]] = []
    for row in data.get("external_inputs", []):
        if not isinstance(row, dict):
            violations.append("external input is not an object")
            continue
        path = str(row.get("path", ""))
        source = row.get("source")
        pin = row.get("pin")
        reason = f" ({row['reason']})" if isinstance(row.get("reason"), str) else ""
        if host_path(path):
            violations.append(f"external input is a host path {path}{reason}")
            continue
        if source == "npm":
            expected_lock = _npm_lock_pin(path)
            if path.startswith("@") or not expected_lock or pin != expected_lock:
                violations.append(f"npm external input does not match its lockfile digest {path}: {pin!r}")
            continue
        if source == "system":
            system = SYSTEM_RE.match(path)
            if not system or not pin or system.group("version") != pin or row.get("package") != system.group("package") \
                    or row.get("provider") not in SYSTEM_PROVIDERS:
                violations.append(f"system input lacks an ownership identity {path}")
            elif not SHA256_RE.fullmatch(str(row.get("sha256", ""))):
                violations.append(f"system input has no content digest {path}")
            continue
        if source == "build-tree" or pin == "unresolved":
            violations.append(f"unresolved build-tree external input {path}{reason}")
            continue
        marker = EXTERNAL_RE.match(path)
        legacy = BUILD_DEPS_RE.match(path)
        if marker:
            name = slugs.get(marker.group("slug"), "")
        elif legacy:
            name = dependency_key(legacy.group("name"), pins)
        else:
            violations.append(f"external input has no dependency identity {path}")
            continue
        expected = pins.get(name)
        if expected is None:
            violations.append(f"unknown FetchContent external input {path}")
            continue
        if source != expected["source"]:
            violations.append(f"external input repository mismatch {path}: {source!r}")
        declared = str(expected["pin"])
        if not isinstance(pin, str) or not FULL_SHA_RE.fullmatch(pin):
            violations.append(f"external input pin is not a full 40-hex SHA {path}: {pin!r}")
        elif not FULL_SHA_RE.fullmatch(declared):
            violations.append(f"dependency {name} has no checked-in 40-hex commit (declared {declared!r}) {path}")
        elif pin != declared:
            violations.append(f"external input pin mismatch {path}: {pin}")
        if (marker or row.get("sha256") is not None) and not SHA256_RE.fullmatch(str(row.get("sha256", ""))):
            violations.append(f"external input has no sha256 content digest {path}")
        if marker:
            patch = row.get("patch")
            expected_marker = f"{pin}+patch-{str(patch)[:16]}" if row.get("patched") else pin
            if marker.group("pin") != expected_marker:
                violations.append(f"external input path pin differs from its pin field {path}")
            if row.get("patched") and (not SHA256_RE.fullmatch(str(patch)) or not SHA256_RE.fullmatch(str(row.get("sha256", "")))):
                violations.append(f"patched external input needs a patch identity and a content digest {path}")
            elif row.get("patched"):
                violations.extend(patch_violations(row, Path(source_root)))
            elif any(key in row for key in ("patch", "patch_set", "base_modification", "copy_tree", "patch_recipe")):
                violations.append(f"unpatched external input carries patch fields {path}")
        if "assets" in expected and row.get("asset_sha256") not in expected["assets"]:
            violations.append(f"external input release asset is not a manifest asset {path}: {row.get('asset_sha256')!r}")
        if marker and not row.get("patched") and "assets" not in expected and FULL_SHA_RE.fullmatch(str(pin)):
            clean_rows.append((name, path[marker.end():], row))
    violations.extend(_clean_content_violations(data, clean_rows))
    return violations


def _clean_content_violations(data: dict, rows: list[tuple[str, str, dict]]) -> list[str]:
    """Check clean rows against their pinned blobs where the checkout exists.

    A row that claims a clean pin must hold that commit's bytes; this catches a
    patched file whose patch marker was stripped. Rows whose checkout is not on
    this host cannot be checked here and are left to the producer.
    """
    build = data.get("build_dir")
    if not rows or not build or not Path(str(build)).is_dir():
        return []
    resolver = ExternalResolver(Path(str(data.get("source_root") or Path(__file__).resolve().parents[2])), Path(str(build)))
    checkouts: dict[str, Path] = {}
    for root, name in resolver.roots.items():
        key = dependency_key(name, resolver.pins)
        if key and (root / ".git").exists():
            checkouts.setdefault(key, root)
    violations: list[str] = []
    by_dependency: dict[str, list[tuple[str, dict]]] = {}
    for name, rel, row in rows:
        if name in checkouts:
            by_dependency.setdefault(name, []).append((rel, row))
    for name, entries in by_dependency.items():
        pin = entries[0][1]["pin"]
        blobs = git_blob_sha256(checkouts[name], pin, [rel for rel, _row in entries])
        for rel, row in entries:
            if blobs.get(rel) is None or row.get("sha256") != blobs[rel]:
                violations.append(f"external input bytes differ from its pinned commit {row.get('path')}")
    return violations


def host_path(value: str) -> bool:
    """True when a string carries a host filesystem location."""
    return bool(HOST_PATH_RE.search(value) or HOST_EMBEDDED_RE.search(value) or PARENT_SEGMENT_RE.search(value))


def receipt_path_violations(document: dict) -> list[str]:
    """Reject host paths anywhere in a receipt or written closure manifest.

    ``source_root`` and ``build_dir`` are the only host fields a working
    manifest may carry; export clears both before it writes a closure.
    """
    violations: list[str] = []

    def walk(value, key: str) -> None:
        if isinstance(value, dict):
            for child_key, child in value.items():
                walk(child, child_key)
        elif isinstance(value, list):
            for child in value:
                walk(child, key)
        elif isinstance(value, str) and host_path(value):
            violations.append(f"host path in {key}: {value}")

    for key, value in document.items():
        if key not in {"source_root", "build_dir"}:
            walk(value, key)
    return violations


BUILD_TIMESTAMP_PLACEHOLDER = "<build-timestamp>"

PRELUDE_SOURCE = "@build/core/view/web_compat_preludes_gen.cpp"
PRELUDE_HEADER = "@build/core/view/web_compat_preludes_gen.hpp"
# The generated header around its per-prelude declarations; must match the
# _pulp_prelude_decls strings in core/view/cmake/PulpViewJsPreludes.cmake.
PRELUDE_HEADER_HEAD = "#pragma once\n// Auto-generated from the JS prelude file list — do not edit\n\n#include <cstddef>\n#include <string>\n\nnamespace pulp::view::preludes {\n\n// One JS prelude, stored as a zlib (RFC 1950) stream of its source text.\nstruct EmbeddedPrelude {\n    const char* file_name;\n    const unsigned char* deflated;\n    std::size_t deflated_size;\n    std::size_t source_size;\n    const char* sha256;\n};\n\n// Inflates the source text of a prelude on each call. Throws\n// std::runtime_error unless the stream inflates to exactly source_size bytes.\nstd::string source(const EmbeddedPrelude& prelude);\n\n"
PRELUDE_HEADER_TAIL = '\n// Every prelude, in the order the file list declares them.\nextern const EmbeddedPrelude* const kAll[];\nextern const std::size_t kAllCount;\n\n}  // namespace pulp::view::preludes\n'


def prelude_inputs(source: Path) -> list[Path] | None:
    """Return the ordered JS inputs declared by the prelude producer."""
    producer = source / "core/view/cmake/PulpViewJsPreludes.cmake"
    encoder = source / "core/view/js/embed_js.py"
    if not producer.is_file() or not encoder.is_file():
        return None
    try:
        with producer.open("r", encoding="utf-8", newline="") as handle:
            text = handle.read()
    except (OSError, UnicodeError):
        return None
    cmake_ws = " \t\r\n"
    # Comments are the only tolerated variation.  Parse balanced CMake
    # invocations after removing comments, then compare the complete command
    # recipe.  Marker searches are insufficient: they accept duplicate
    # APPENDs, changed NAME_WE/NAME, extra outputs, or a commented producer.
    # Strip comments in one lexical pass.  Bracket comments are recognized
    # only outside quoted arguments, so ``#`` and ``#[=[...]=]`` in a quoted
    # CMake string remain data.  An unterminated quote or bracket comment is
    # malformed input and must fail closed.
    def strip_comments(value: str) -> str | None:
        output: list[str] = []
        index = 0
        quote = False
        escaped = False
        while index < len(value):
            char = value[index]
            if quote:
                output.append(char)
                index += 1
                if escaped:
                    escaped = False
                elif char == "\\":
                    escaped = True
                elif char == '"':
                    quote = False
                continue
            if char == '"':
                quote = True
                output.append(char)
                index += 1
                continue
            bracket_argument = re.match(r"\[(=*)\[", value[index:])
            if bracket_argument:
                closing = "]" + bracket_argument.group(1) + "]"
                content_start = index + bracket_argument.end()
                content_end = value.find(closing, content_start)
                if content_end < 0:
                    return None
                end = content_end + len(closing)
                output.append(value[index:end])
                index = end
                continue
            if char == '#':
                bracket = re.match(r"#\[(=*)\[", value[index:])
                if bracket:
                    closing = "]" + bracket.group(1) + "]"
                    content_start = index + bracket.end()
                    content_end = value.find(closing, content_start)
                    if content_end < 0:
                        return None
                    index = content_end + len(closing)
                    # Keep bracket comments opaque.  CMake does not permit a
                    # command to follow a closing ')' until a real newline;
                    # replacing this comment with '\n' would manufacture one.
                    output.append("\x00")
                    continue
                newline = value.find("\n", index)
                if newline < 0:
                    break
                output.append("\n")
                index = newline + 1
                continue
            output.append(char)
            index += 1
        if quote or escaped:
            return None
        return "".join(output)

    uncommented = strip_comments(text)
    if uncommented is None:
        return None

    def commands(value: str) -> list[tuple[str, list[str]]] | None:
        found: list[tuple[str, list[str]]] = []
        cursor = 0
        while cursor < len(value):
            match = re.search(r"\b([A-Za-z_][A-Za-z0-9_]*)[ \t\r]*\(", value[cursor:])
            if match is None:
                break
            gap = value[cursor:cursor + match.start()]
            if found and ("\n" not in gap):
                return None
            if any(char not in cmake_ws for char in gap):
                return None
            name = match.group(1).lower()
            start = cursor + match.end()
            depth = 1
            index = start
            quote = False
            escaped = False
            while index < len(value) and depth:
                char = value[index]
                if quote:
                    if escaped:
                        escaped = False
                    elif char == "\\":
                        escaped = True
                    elif char == '"':
                        quote = False
                elif char == '"':
                    quote = True
                elif char == '(':
                    depth += 1
                elif char == ')':
                    depth -= 1
                index += 1
            if depth:
                return None
            body = value[start:index - 1]
            tokens: list[str] = []
            token_index = 0
            while token_index < len(body):
                while token_index < len(body) and body[token_index] in cmake_ws:
                    token_index += 1
                if token_index == len(body):
                    break
                token_start = token_index
                if body[token_index] == '"':
                    token_index += 1
                    escaped = False
                    while token_index < len(body):
                        char = body[token_index]
                        token_index += 1
                        if escaped:
                            escaped = False
                        elif char == "\\":
                            escaped = True
                        elif char == '"':
                            break
                else:
                    while token_index < len(body) and body[token_index] not in cmake_ws:
                        token_index += 1
                tokens.append(body[token_start:token_index])
            found.append((name, tokens))
            cursor = index
        if any(char not in cmake_ws for char in value[cursor:]):
            return None
        return found

    parsed = commands(uncommented)
    declarations = list(re.finditer(
        r"\bset\s*\(\s*PULP_JS_PRELUDES\b(?P<body>.*?)\n\s*\)",
        uncommented,
        re.S | re.I,
    ))
    set_count = len(re.findall(
        r"\bset\s*\(\s*PULP_JS_PRELUDES\b",
        uncommented,
        re.I,
    ))
    list_mutation = re.search(
        r"\blist\s*\([^)]*\bPULP_JS_PRELUDES\b",
        uncommented,
        re.S | re.I,
    )
    unset_mutation = re.search(
        r"\bunset\s*\(\s*PULP_JS_PRELUDES\b",
        uncommented,
        re.I,
    )
    if len(declarations) != 1 or set_count != 1 or list_mutation or unset_mutation:
        return None
    expected_names = [
        "set", "set", "set", "foreach", "if", "list", "endif", "endforeach",
        "if", "list", "message", "endif", "set", "set", "find_package", "set",
        "foreach", "get_filename_component", "string", "string", "endforeach", "string",
        "set", "if", "file", "endif", "if", "file", "endif", "add_custom_command",
        "target_sources",
    ]
    if parsed is None or [name for name, _ in parsed] != expected_names:
        return None
    # A stray CMake command keyword outside the parsed invocation (for
    # example, ``COMMAND echo ...`` appended after the recipe) would otherwise
    # be invisible to the balanced command scanner.
    if len(re.findall(r"(?i)\bCOMMAND\b", uncommented)) != 1:
        return None

    expected_preludes = ["PULP_JS_PRELUDES"]
    expected_commands = [
        ["PULP_VIEW_JS_DIR", '"${CMAKE_CURRENT_SOURCE_DIR}/js"', "CACHE", "PATH",
         '"Directory holding the embedded web-compat JS preludes"'],
        expected_preludes,
        ["_pulp_missing_preludes", '""'],
        ["_prelude", "IN", "LISTS", "PULP_JS_PRELUDES"],
        ["NOT", "EXISTS", '"${_prelude}"'],
        ["APPEND", "_pulp_missing_preludes", '"${_prelude}"'],
        [],
        [],
        ["_pulp_missing_preludes"],
        ["JOIN", "_pulp_missing_preludes", '"\\n  "', "_pulp_missing_list"],
        ["FATAL_ERROR", '"PULP_VIEW_JS_DIR (${PULP_VIEW_JS_DIR}) is missing embedded preludes:\\n  ${_pulp_missing_list}"'],
        [],
        ["PULP_JS_EMBEDDED_HEADER", "${CMAKE_CURRENT_BINARY_DIR}/web_compat_preludes_gen.hpp"],
        ["PULP_JS_EMBEDDED_SOURCE", "${CMAKE_CURRENT_BINARY_DIR}/web_compat_preludes_gen.cpp"],
        ["Python3", "REQUIRED", "COMPONENTS", "Interpreter"],
        ["_pulp_prelude_decls", '"#pragma once\\n// Auto-generated from the JS prelude file list — do not edit\\n\\n#include <cstddef>\\n#include <string>\\n\\nnamespace pulp::view::preludes {\\n\\n// One JS prelude, stored as a zlib (RFC 1950) stream of its source text.\\nstruct EmbeddedPrelude {\\n    const char* file_name;\\n    const unsigned char* deflated;\\n    std::size_t deflated_size;\\n    std::size_t source_size;\\n    const char* sha256;\\n};\\n\\n// Inflates the source text of a prelude on each call. Throws\\n// std::runtime_error unless the stream inflates to exactly source_size bytes.\\nstd::string source(const EmbeddedPrelude& prelude);\\n\\n"'],
        ["_prelude", "${PULP_JS_PRELUDES}"],
        ["_prelude_stem", '"${_prelude}"', "NAME_WE"],
        ["REPLACE", '"-"', '"_"', "_prelude_var", '"${_prelude_stem}"'],
        ["APPEND", "_pulp_prelude_decls", '"extern const EmbeddedPrelude ${_prelude_var};\\n"'],
        [],
        ["APPEND", "_pulp_prelude_decls", '"\\n// Every prelude, in the order the file list declares them.\\nextern const EmbeddedPrelude* const kAll[];\\nextern const std::size_t kAllCount;\\n\\n}  // namespace pulp::view::preludes\\n"'],
        ["_pulp_existing_decls", '""'],
        ["EXISTS", '"${PULP_JS_EMBEDDED_HEADER}"'],
        ["READ", '"${PULP_JS_EMBEDDED_HEADER}"', "_pulp_existing_decls"],
        [],
        ["NOT", '"${_pulp_existing_decls}"', "STREQUAL", '"${_pulp_prelude_decls}"'],
        ["WRITE", '"${PULP_JS_EMBEDDED_HEADER}"', '"${_pulp_prelude_decls}"'],
        [],
        ["OUTPUT", "${PULP_JS_EMBEDDED_SOURCE}", "COMMAND", "${Python3_EXECUTABLE}", "${CMAKE_CURRENT_SOURCE_DIR}/js/embed_js.py", "${PULP_JS_EMBEDDED_SOURCE}", "${PULP_JS_PRELUDES}", "DEPENDS", "${PULP_JS_PRELUDES}", "${CMAKE_CURRENT_SOURCE_DIR}/js/embed_js.py", "COMMENT", '"Embedding JS preludes into C++ source (UTF-8-safe Python chunker)"', "VERBATIM"],
        ["pulp-view-script", "PRIVATE", "${PULP_JS_EMBEDDED_SOURCE}"],
    ]
    if parsed is None or len(parsed) != len(expected_commands):
        return None
    for index, ((actual_name, actual), expected) in enumerate(zip(parsed, expected_commands)):
        if index == 1:
            if actual_name != "set" or not actual or actual[0] != "PULP_JS_PRELUDES":
                return None
            expected_preludes = actual
            continue
        if actual != expected:
            return None
    tokens = parsed[1][1][1:]
    prefixes = ("${PULP_VIEW_JS_DIR}/", "${CMAKE_CURRENT_SOURCE_DIR}/js/")
    paths: list[Path] = []
    for token in tokens:
        prefix = next((candidate for candidate in prefixes if token.startswith(candidate)), None)
        if prefix is None:
            return None
        rel = Path("js") / token.removeprefix(prefix)
        if rel.is_absolute() or ".." in rel.parts:
            return None
        path = source / "core/view" / rel
        if not path.is_file():
            return None
        paths.append(path)
    if len({path.relative_to(source / "core/view") for path in paths}) != len(paths):
        return None
    return paths or None


def mirrorable_generated_source(rel: str) -> bool:
    """Allow only the generated prelude TU as a target source."""
    return rel == PRELUDE_SOURCE


def generated_digest(rel: str, path: Path, source: Path) -> dict | None:
    """A generated input's digest that does not depend on when or whether it was built.

    ``build_info.hpp`` is hashed with its configure timestamp replaced by
    ``BUILD_TIMESTAMP_PLACEHOLDER``; a binary-data source is hashed by
    running its encoder on the recorded font input, so the digest is the same
    before and after a build. Returns None for any other input.
    """
    if re.fullmatch(r"@build/core/runtime/generated/(?:[^/]+/)?pulp/runtime/build_info\.hpp", rel):
        if not path.is_file():
            return None
        text = path.read_text(encoding="utf-8")
        stamp = re.search(r'kBuildIso8601\s*=\s*"([^"]*)"', text)
        if stamp and stamp.group(1):
            text = text.replace(stamp.group(1), BUILD_TIMESTAMP_PLACEHOLDER)
        return {"sha256": _text_sha256(text), "normalization": {"build_timestamp": BUILD_TIMESTAMP_PLACEHOLDER}}
    if rel in {PRELUDE_HEADER, PRELUDE_SOURCE}:
        inputs = prelude_inputs(source)
        if inputs is None:
            return None
        if rel == PRELUDE_HEADER:
            names = [input_path.stem.replace("-", "_") for input_path in inputs]
            text = PRELUDE_HEADER_HEAD
            text += "".join(f"extern const EmbeddedPrelude {name};\n" for name in names)
            text += PRELUDE_HEADER_TAIL
            return {"sha256": _text_sha256(text)}
        import tempfile
        with tempfile.TemporaryDirectory(prefix="pulp-preludes-") as td:
            output = Path(td) / "web_compat_preludes_gen.cpp"
            completed = subprocess.run(
                [sys.executable, str(source / "core/view/js/embed_js.py"), str(output), *map(str, inputs)],
                capture_output=True,
                check=False,
            )
            if completed.returncode or not output.is_file():
                return None
            return {"sha256": sha256(output)}
    shader = wgsl_embed(rel, source)
    if shader:
        import tempfile
        with tempfile.TemporaryDirectory(prefix="pulp-wgsl-") as td:
            output = Path(td) / Path(rel).name
            completed = subprocess.run(
                [sys.executable, str(source / WGSL_EMBED_SCRIPT), "--src", str(source / shader[1]),
                 "--out", str(output), "--namespace", shader[2], "--var", shader[3]],
                capture_output=True, check=False)
            return {"sha256": sha256(output)} if completed.returncode == 0 and output.is_file() else None
    data = re.fullmatch(r"@build/core/canvas/(?P<target>pulp-bundled-[A-Za-z0-9-]+?)_data_(?P<var>[A-Za-z0-9_]+)\.cpp", rel)
    if not data:
        return None
    namespaces = canvas_binary_namespaces(source)
    inputs = canvas_binary_data(source).get(data.group("target"), [])
    font = next((f for f in inputs if c_identifier(Path(f).name) == data.group("var")), None)
    encoder = source / "tools/cmake/scripts/encode_binary_data.py"
    if not font or data.group("target") not in namespaces or not encoder.is_file():
        return None
    import tempfile
    with tempfile.TemporaryDirectory(prefix="pulp-binary-data-") as td:
        out = Path(td) / "out.cpp"
        try:
            subprocess.run([sys.executable, str(encoder), "--src", str(source / font), "--out", str(out),
                            "--namespace", namespaces[data.group("target")], "--var", data.group("var")],
                           check=True, capture_output=True)
        except (subprocess.CalledProcessError, OSError):
            return None
        return {"sha256": sha256(out)}


def c_identifier(name: str) -> str:
    """CMake's string(MAKE_C_IDENTIFIER) for a file name."""
    ident = re.sub(r"[^A-Za-z0-9_]", "_", name)
    return f"_{ident}" if ident[:1].isdigit() else ident


def canvas_binary_namespaces(source: Path) -> dict[str, str]:
    """The NAMESPACE each pulp_add_binary_data call in core/canvas declares."""
    try:
        text = (source / "core/canvas/CMakeLists.txt").read_text(encoding="utf-8")
    except OSError:
        return {}
    result: dict[str, str] = {}
    for match in re.finditer(r"pulp_add_binary_data\(\s*(pulp-bundled-[A-Za-z0-9-]+)(.*?)\)", text, re.S):
        namespace = re.search(r"\bNAMESPACE\s+(\S+)", match.group(2))
        if namespace:
            result[match.group(1)] = namespace.group(1)
    return result


def canvas_binary_data(source: Path) -> dict[str, list[str]]:
    """Binary-data targets ``core/canvas/CMakeLists.txt`` declares, with their inputs."""
    try:
        text = (source / "core/canvas/CMakeLists.txt").read_text(encoding="utf-8")
    except OSError:
        return {}
    return {match.group(1): sorted(re.findall(r"\$\{PULP_ROOT_DIR\}/(\S+)", match.group(2)))
            for match in re.finditer(r"pulp_add_binary_data\(\s*(pulp-bundled-[A-Za-z0-9-]+)(.*?)\)", text, re.S)}


def generated_producers(rel: str, source: Path) -> list[str] | None:
    """The repository files that generate one build-tree input.

    Returns None for an input nothing in the repository generates: either a
    dependency's own build output (see ``generated_dependency``) or an input
    with no registered generator, which the gate rejects.
    """
    if rel.startswith("@build/core/runtime/generated/"):
        return ["core/runtime/CMakeLists.txt", "core/runtime/include/pulp/runtime/build_info.hpp.in"]
    if re.fullmatch(r"@build/core/view/web_compat_preludes_gen\.(?:hpp|cpp)", rel):
        return ["core/view/cmake/PulpViewJsPreludes.cmake", "core/view/js/embed_js.py"]
    # pulp_add_binary_data writes one header and one source per embedded file.
    data = re.fullmatch(r"@build/core/canvas/(?P<target>pulp-bundled-[A-Za-z0-9-]+?)_data(?:_[A-Za-z0-9_]+)?\.(?:hpp|cpp)", rel)
    if data and data.group("target") in canvas_binary_data(source):
        return ["core/canvas/CMakeLists.txt", "tools/cmake/PulpEmbedData.cmake", "tools/cmake/scripts/encode_binary_data.py",
                *canvas_binary_data(source)[data.group("target")]]
    shader = wgsl_embed(rel, source)
    if shader:
        return ["tools/cmake/PulpWgslShaders.cmake", WGSL_EMBED_SCRIPT, shader[1]]
    return None


WGSL_EMBED_SCRIPT = "tools/cmake/scripts/embed_wgsl.py"
WGSL_EMBED_OUTPUT = re.compile(r"@build/(?P<dir>.+)/pulp_wgsl/(?P<target>[^/]+)/(?P<var>[A-Za-z0-9_]+)\.hpp")
# pulp_add_wgsl_shaders' validation stamp: proof the shader compiled, never compiled or included itself.
WGSL_VALIDATION_STAMP = re.compile(r"(?:^|/)pulp_wgsl/[^/]+/[A-Za-z0-9_]+\.validated$")


def wgsl_shader_calls(source: Path, directory: str) -> dict[str, dict]:
    """``pulp_add_wgsl_shaders()`` calls in one directory's CMakeLists.txt: namespace and shader files by target."""
    try:
        text = (source / directory / "CMakeLists.txt").read_text(encoding="utf-8")
    except OSError:
        return {}
    calls = {}
    for match in re.finditer(r"pulp_add_wgsl_shaders\(\s*([A-Za-z0-9_.+-]+)(.*?)\)", text, re.S):
        words, files, namespace, mode = match.group(2).split(), [], None, None
        for word in words:
            if word in ("FILES", "NAMESPACE", "NO_VALIDATE"):
                mode = word
            elif mode == "FILES":
                files.append(word)
            elif mode == "NAMESPACE":
                namespace, mode = word, None
        calls[match.group(1)] = {"namespace": namespace or c_identifier(match.group(1) + "_wgsl"),
                                 "files": [f"{directory}/{f}" for f in files]}
    return calls


def wgsl_embed(rel: str, source: Path) -> tuple[str, str, str, str] | None:
    """(directory, shader, namespace, variable) for a header ``pulp_add_wgsl_shaders`` writes, or None."""
    match = WGSL_EMBED_OUTPUT.fullmatch(rel)
    if not match:
        return None
    call = wgsl_shader_calls(source, match.group("dir")).get(match.group("target"))
    for shader in (call or {}).get("files", []):
        if c_identifier(Path(shader).stem + "_wgsl") == match.group("var") and (source / shader).is_file():
            return match.group("dir"), shader, call["namespace"], match.group("var")
    return None


def all_registered_producers(source: Path) -> set[str]:
    """Every repository file that is in a closure only as a producer."""
    probes = ("@build/core/runtime/generated/x", "@build/core/view/web_compat_preludes_gen.hpp",
              *(f"@build/core/canvas/{target}_data.hpp" for target in canvas_binary_data(source)))
    return {path for probe in probes for path in (generated_producers(probe, source) or [])}


def generated_dependency(rel: str, resolver: "ExternalResolver") -> dict | None:
    """The dependency whose own build generates ``rel``, such as SDL's revision header."""
    match = re.match(r"^@build/_deps/(?P<name>[^/]+?)-build/", rel)
    if not match:
        return None
    key = dependency_key(match.group("name"), resolver.pins)
    if not key:
        return None
    metadata = resolver.pins[key]
    return {"name": dependency_slug(key), "source": metadata["source"], "pin": metadata["pin"]}


def _cmake_cache_typed(build: Path) -> dict[str, tuple[str, str]]:
    try:
        text = (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return {}
    return {m.group(1): (m.group(2), m.group(3).strip())
            for m in re.finditer(r"^([^#/\s][^:=]*):([A-Z]+)=(.*)$", text, re.M)}


def _truthy(value) -> bool:
    return str(value).strip().upper() in {"1", "ON", "TRUE", "YES", "Y"}


def configure_options_sha256(options: dict) -> str:
    return hashlib.sha256(json.dumps(options, sort_keys=True).encode("utf-8")).hexdigest()


def cxx_compiler_options(build: Path) -> dict[str, str]:
    """The C++ compiler's identity as CMake detected it, for conditions that read it.

    ``CMAKE_CXX_COMPILER_ID`` and ``CMAKE_CXX_SIMULATE_ID`` come from the
    build's ``CMakeFiles/<version>/CMakeCXXCompiler.cmake``. ``MSVC`` is what
    CMake derives from them: true for the MSVC compiler and for clang-cl,
    which simulates it. A configure with no detected compiler records nothing,
    so a closure never asserts a compiler it did not see.
    """
    found: dict[str, str] = {}
    for candidate in sorted((build / "CMakeFiles").glob("*/CMakeCXXCompiler.cmake")):
        text = candidate.read_text(encoding="utf-8", errors="replace")
        found = dict(re.findall(
            r'set\((CMAKE_CXX_COMPILER_ID|CMAKE_CXX_SIMULATE_ID|CMAKE_CXX_COMPILER_ARCHITECTURE_ID) "([^"]*)"\)',
            text,
        ))
    if "CMAKE_CXX_COMPILER_ID" not in found:
        return {}
    found.setdefault("CMAKE_CXX_SIMULATE_ID", "")
    found["MSVC"] = "1" if "MSVC" in (found["CMAKE_CXX_COMPILER_ID"], found["CMAKE_CXX_SIMULATE_ID"]) else "0"
    return dict(sorted(found.items()))


def emsdk_identity(toolchain_file: str) -> dict:
    """The Emscripten release and emsdk script commit a toolchain file belongs to.

    Sysroot headers are generated by the release and the SDK script, so the
    version alone does not identify them. ``commit`` is None when the SDK root
    is not a git checkout.
    """
    match = re.match(r"^(?P<root>.+?)/upstream/emscripten/cmake/Modules/Platform/Emscripten\.cmake$",
                     toolchain_file.replace("\\", "/"))
    if not match:
        return {"version": None, "commit": None}
    sdk = match.group("root")
    commit = _try_run("git", "-C", sdk, "rev-parse", "HEAD").strip()
    return {"version": emsdk_version(f"{sdk}/upstream/emscripten"),
            "commit": commit if FULL_SHA_RE.fullmatch(commit) else None}


def web_define_options(build: Path) -> dict[str, str]:
    """Options the browser project states as compile definitions, not cache entries.

    PulpWebUi.cmake sets no ``PULP_*`` cache options; the executable's
    ``PULP_*=value`` definitions are the configure's evidence. A text-shaping
    definition also stands for the ``PULP_TEXT_SHAPING`` option the identity
    reads. Empty when the build has no codemodel reply.
    """
    if not list((build / ".cmake/api/v1/reply").glob("index-*.json")):
        return {}
    _config, targets = codemodel(build)
    found: dict[str, str] = {}
    for data in targets.values():
        if data.get("type") != "EXECUTABLE":
            continue
        for group in data.get("compileGroups", []):
            for item in group.get("defines", []):
                match = re.fullmatch(r"(PULP_[A-Z0-9_]+)=(.*)", item.get("define", ""))
                if match:
                    found[match.group(1)] = match.group(2)
    if _truthy(found.get("PULP_HAS_TEXT_SHAPING")):
        found["PULP_TEXT_SHAPING"] = "ON"
    return dict(sorted(found.items()))


IOS_SDK_NAME = re.compile(r"(iphoneos|iphonesimulator)(?:[0-9]+(?:\.[0-9]+)*)?")
IOS_PLATFORM_SDK = {"ios-device-arm64": "iphoneos", "ios-simulator-arm64": "iphonesimulator"}
ANDROID_PLATFORM_ABI = {"android-arm64-v8a": "arm64-v8a", "android-x86_64": "x86_64"}
ANDROID_NDK_REVISION = "30.0.14904198"
ANDROID_API_LEVEL = "26"


def ios_sdk_family(value: str) -> str | None:
    match = IOS_SDK_NAME.fullmatch(Path(value).name.lower().removesuffix(".sdk"))
    return match[1] if match else None


IOS_DEFAULT_COMPILER = "/usr/bin/clang++"


def ios_target_flags_violation(flags: str, sdk: str, *, require_arch: bool = False,
                               compiler: str = IOS_DEFAULT_COMPILER) -> bool:
    """Require explicit architecture and SDK flags for compile recipes."""
    try:
        args = shlex.split(flags)
    except ValueError:
        return True
    # Clang expands response files before consuming option operands.
    if any(arg.startswith("@") or arg == "-I-" for arg in args):
        return True
    # Parse only known driver options. Unknown options may consume later tokens,
    # so accepting them could turn an include path into false target evidence.
    operands = {"-arch", "-isysroot", "-I", "-F", "-D", "-U", "-isystem",
                "-iquote", "-idirafter", "-iframework", "-include", "-imacros"}
    joined = ("-isysroot", "-I", "-F", "-D", "-U")
    switches = {"-g", "-g0", "-gline-tables-only", "-fPIC", "-fpic", "-fPIE", "-fpie",
                "-fvisibility-inlines-hidden", "-fno-exceptions", "-fexceptions",
                "-fno-rtti", "-frtti", "-fno-omit-frame-pointer", "-pthread",
                "-ffp-contract=on"}
    deployment = {"iphoneos": "-miphoneos-version-min=",
                  "iphonesimulator": "-mios-simulator-version-min="}
    architectures, sysroots = [], []
    index = 0
    while index < len(args):
        arg = args[index]
        index += 1
        if arg in operands:
            if index == len(args):
                return True
            option, value = arg, args[index]
            index += 1
        elif prefix := next((prefix for prefix in joined
                             if arg.startswith(prefix) and arg != prefix), None):
            option, value = prefix, arg[len(prefix):]
        elif (arg in switches or arg == "$(inherited)" and not require_arch
              or re.fullmatch(r"-O(?:[0-3szg]|fast)|-std=(?:gnu|c)\+\+(?:11|14|17|20|23|26)"
                              r"|-std=c\+\+2a"
                              r"|-fvisibility=(?:hidden|default|protected)"
                              r"|-m(?:iphoneos|ios-simulator)-version-min=[1-9][0-9]*(?:\.[0-9]+){0,2}"
                              # Ordinary warning groups are joined, operand-free options.
                              # Comma forwarding (-Wl/-Wa/-Wp) and = operands stay excluded.
                              r"|-W(?:(?:no-)?error=)?[a-z][a-z0-9-]*", arg)):
            if arg.startswith(("-miphoneos-version-min=", "-mios-simulator-version-min=")):
                if not arg.startswith(deployment[sdk]):
                    return True
            continue
        else:
            return True
        if option == "-arch":
            architectures.append(value)
        elif option == "-isysroot":
            sysroots.append(value)
    invalid = (any(ios_sdk_family(root) != sdk for root in sysroots)
            or any(arch != "arm64" for arch in architectures)
            or (require_arch and (not architectures or not sysroots)))
    if invalid or not require_arch:
        return invalid
    return ios_driver_violation(tuple(args), sdk, compiler)


@lru_cache(maxsize=256)
def ios_driver_output(args: tuple[str, ...], compiler: str = IOS_DEFAULT_COMPILER):
    return subprocess.run(
        [compiler, "-###", *args, "-x", "c++", "-c", "/dev/null"],
        env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"}, cwd="/",
        capture_output=True, text=True, encoding="utf-8", timeout=10)


def ios_driver_violation(args: tuple[str, ...], sdk: str, compiler: str = IOS_DEFAULT_COMPILER) -> bool:
    """Dry-run only allowlisted recipes with the configured Apple driver; never run their outputs."""
    try:
        result = ios_driver_output(args, compiler)
        if result.returncode or "Apple clang version" not in result.stderr:
            return True
        commands = [shlex.split(line) for line in result.stderr.splitlines()
                    if line.lstrip().startswith('"')]
        frontends = [command for command in commands if "-cc1" in command]
        if len(frontends) != 1:
            return True
        command = frontends[0]
        # These cc1 options consume the next token even when it looks like an option.
        operands = {"-triple", "-isysroot", "-I", "-F", "-D", "-U", "-isystem",
                    "-iquote", "-idirafter", "-iframework", "-include", "-imacros",
                    "-internal-isystem", "-internal-externc-isystem", "-internal-iframework",
                    "-resource-dir", "-main-file-name", "-target-cpu", "-target-feature",
                    "-tune-cpu", "-target-abi", "-o", "-x", "-debug-compilation-dir",
                    "-fdebug-compilation-dir", "-fcoverage-compilation-dir",
                    "-dependency-file", "-MT", "-MQ", "-serialize-diagnostic-file"}
        values = {"-triple": [], "-isysroot": []}
        index = 1
        while index < len(command):
            option = command[index]
            index += 1
            if option in operands:
                value = command[index]
                index += 1
                if option in values:
                    values[option].append(value)
        triples, roots = values["-triple"], values["-isysroot"]
        suffix = "-simulator" if sdk == "iphonesimulator" else ""
        return (len(triples) != 1
                or not re.fullmatch(r"arm64-apple-ios[1-9][0-9]*(?:\.[0-9]+){0,2}" + suffix, triples[0])
                or len(roots) != 1 or ios_sdk_family(roots[0]) != sdk
                or Path(roots[0]).suffix.lower() != ".sdk"
                or not Path(roots[0]).is_absolute() or not ios_sdk_directory_matches(Path(roots[0]), sdk))
    except (OSError, ValueError, IndexError, subprocess.TimeoutExpired):
        return True


def ios_skia_arch_dir(cache: dict[str, str]) -> str | None:
    """The per-arch Skia directory FindSkia.cmake selects for an arm64 iOS configure."""
    if cache.get("CMAKE_OSX_ARCHITECTURES") != "arm64":
        return None
    family = ios_sdk_family(cache.get("CMAKE_OSX_SYSROOT", ""))
    return {"iphoneos": "device-arm64", "iphonesimulator": "simulator-arm64"}.get(family)


def ios_sdk_directory_matches(path: Path, sdk: str) -> bool:
    """The canonical SDK directory is the family's SDK, by its own settings and not its name."""
    try:
        resolved = path.resolve(strict=True)
        if not resolved.is_dir() or resolved.suffix.lower() != ".sdk" or ios_sdk_family(str(resolved)) != sdk:
            return False
        settings = json.loads((resolved / "SDKSettings.json").read_text(encoding="utf-8"))
        canonical = IOS_SDK_NAME.fullmatch(str(settings.get("CanonicalName", "")).lower())
        return canonical is not None and canonical[1] == sdk
    except (OSError, ValueError, RuntimeError, AttributeError):
        return False


def ios_xcode_sdkroot_matches(value: str, sdk: str) -> bool:
    identifier = IOS_SDK_NAME.fullmatch(value.lower())
    if identifier:
        if identifier[1] != sdk:
            return False
        # A versioned identifier is only as good as the SDK the Apple toolchain resolves it to.
        try:
            result = subprocess.run(["xcrun", "--sdk", value.lower(), "--show-sdk-path"],
                                    capture_output=True, text=True, encoding="utf-8", timeout=10)
        except (OSError, subprocess.TimeoutExpired):
            return False
        root = result.stdout.strip()
        return result.returncode == 0 and Path(root).is_absolute() and ios_sdk_directory_matches(Path(root), sdk)
    path = Path(value)
    return path.is_absolute() and path.suffix.lower() == ".sdk" and ios_sdk_directory_matches(path, sdk)


def ios_xcode_violations(build: Path, sdk: str, target_names: set[str]) -> list[str]:
    # An xcconfig can replace the project and target settings.
    if os.environ.get("XCODE_XCCONFIG_FILE"):
        return ["XCODE_XCCONFIG_FILE can override the generated iOS Xcode settings"]
    projects = list(build.glob("*.xcodeproj/project.pbxproj"))
    if len(projects) != 1:
        return ["expected one generated iOS Xcode project"]
    raw = subprocess.check_output(["plutil", "-convert", "json", "-o", "-", str(projects[0])], timeout=10)
    project = json.loads(raw)
    objects = project["objects"]
    root = objects[project["rootObject"]]
    targets = {objects[key]["name"]: objects[key] for key in root["targets"]}
    missing = target_names - targets.keys()
    if missing:
        return [f"iOS Xcode project is missing targets: {', '.join(sorted(missing))}"]
    violations = []
    scopes = [("project", root)] + [(name, targets[name]) for name in sorted(target_names)]
    for name, node in scopes:
        configs = objects[node["buildConfigurationList"]]["buildConfigurations"]
        release = next((objects[key] for key in configs if objects[key]["name"] == "Release"), None)
        if release is None or any(key.startswith("baseConfigurationReference") for key in release):
            violations.append(f"{name}: expected inline Release Xcode settings")
            continue
        settings = release["buildSettings"]
        if node is root and not {"ARCHS", "SDKROOT"} <= settings.keys():
            violations.append("iOS Xcode project must set ARCHS=arm64 and SDKROOT")
        for key, value in settings.items():
            setting = key.split("[", 1)[0]
            words = value if isinstance(value, list) else str(value).split()
            if (setting in {"ARCHS", "CURRENT_ARCH"} and words != ["arm64"]
                or setting == "VALID_ARCHS" and "arm64" not in words
                or setting == "EXCLUDED_ARCHS" and any(word == "arm64" or "$" in word for word in words)
                or setting == "IPHONEOS_DEPLOYMENT_TARGET"
                and not re.fullmatch(r"[1-9][0-9]*(?:\.[0-9]+){0,2}", str(value))
                or setting == "SDKROOT" and not ios_xcode_sdkroot_matches(str(value), sdk)
                or setting == "SUPPORTED_PLATFORMS" and sdk not in words
                or setting.startswith("OTHER_") and "FLAGS" in setting
                and ios_target_flags_violation(" ".join(value) if isinstance(value, list) else str(value), sdk)):
                violations.append(f"{name}: Xcode {key}={value!r} conflicts with the arm64 {sdk} target")
    for name in sorted(target_names):
        for phase_id in targets[name].get("buildPhases", []):
            phase = objects[phase_id]
            if phase.get("isa") != "PBXSourcesBuildPhase":
                continue
            for file_id in phase.get("files", []):
                source = objects[file_id]
                settings = source.get("settings", {})
                for key, value in settings.items():
                    if key.split("[", 1)[0] != "COMPILER_FLAGS":
                        continue
                    flags = " ".join(value) if isinstance(value, list) else str(value)
                    if ios_target_flags_violation(flags, sdk):
                        violations.append(f"{name}: Xcode source {file_id} {key} conflicts with the arm64 {sdk} target")
    return violations


def ios_build_violations(platform: str, build: Path, target_names: set[str]) -> list[str]:
    sdk = IOS_PLATFORM_SDK.get(platform)
    if sdk is None:
        return []
    cache = cmake_cache_entries(build)
    for key, value in cache.items():
        if value and re.fullmatch(r"CMAKE_(?:C|CXX|OBJC|OBJCXX)_COMPILER_TARGET", key):
            return [f"{key} can override the configured iOS target"]
        if re.fullmatch(r"CMAKE_(?:C|CXX|OBJC|OBJCXX)_COMPILER_ARG1", key) and ios_target_flags_violation(value, sdk):
            return [f"{key} conflicts with the configured iOS target"]
    generator = cache.get("CMAKE_GENERATOR")
    if generator == "Xcode":
        return ios_xcode_violations(build, sdk, target_names)
    if generator not in {"Ninja", "Ninja Multi-Config", "Unix Makefiles"}:
        return [f"cannot verify effective iOS architecture for CMake generator {generator!r}"]
    # Resolve the selected SDK whether or not any target has a compile recipe to inspect.
    sysroot = cache.get("CMAKE_OSX_SYSROOT", "")
    if not ios_xcode_sdkroot_matches(sysroot, sdk):
        return [f"CMAKE_OSX_SYSROOT {sysroot!r} does not resolve to an installed {sdk} SDK"]
    _, targets = codemodel(build)
    violations = []
    for target in targets.values():
        if target["name"] not in target_names:
            continue
        groups = target.get("compileGroups", [])
        compiles = [item for item in target.get("sources", []) if isinstance(item, dict) and "compileGroupIndex" in item]
        if compiles and not groups:
            violations.append(f"{target['name']}: compiles sources but the codemodel records no compile recipe")
            continue
        compilable = [item for item in target.get("sources", [])
                      if isinstance(item, dict) and "compileGroupIndex" not in item
                      and Path(str(item.get("path", ""))).suffix.lower() in COMPILED_SOURCE_SUFFIXES]
        if compilable:
            violations.append(f"{target['name']}: {compilable[0].get('path')} is compiled but the codemodel records no compile recipe for it")
            continue
        if any(not isinstance(item["compileGroupIndex"], int) or not 0 <= item["compileGroupIndex"] < len(groups)
               for item in compiles):
            violations.append(f"{target['name']}: a source names a compile recipe the codemodel does not record")
            continue
        for group in groups:
            compiler = ios_configured_compiler(cache, str(group.get("language", "CXX")))
            if compiler is None:
                violations.append(
                    f"{target['name']}: the configured {group.get('language', 'CXX')} compiler is not an Apple "
                    "clang driver, or a compiler launcher can replace it")
                break
            flags = " ".join(entry["fragment"] for entry in group.get("compileCommandFragments", []))
            if ios_target_flags_violation(flags, sdk, require_arch=True, compiler=compiler):
                violations.append(
                    f"{target['name']}: iOS compile recipe requires -arch arm64 and a matching "
                    f"-isysroot for {sdk}, with no conflicting target flags")
                break
    return violations


COMPILED_SOURCE_SUFFIXES = frozenset({".c", ".cc", ".cpp", ".cxx", ".c++", ".m", ".mm"})
APPLE_COMPILER_NAMES = {"C": {"clang", "cc"}, "CXX": {"clang++", "c++"},
                        "OBJC": {"clang", "cc"}, "OBJCXX": {"clang++", "c++"}}


def ios_configured_compiler(cache: dict[str, str], language: str) -> str | None:
    """The compiler this configure selected, when it is an Apple clang driver nothing wraps."""
    names = APPLE_COMPILER_NAMES.get(language)
    if names is None or cache.get(f"CMAKE_{language}_COMPILER_LAUNCHER"):
        return None
    value = cache.get(f"CMAKE_{language}_COMPILER", "")
    path = Path(value)
    if not path.is_absolute() or path.name not in names:
        return None
    # The driver dry-run below fails closed when the file does not exist.
    resolved = Path(os.path.realpath(path))
    # The system shim or a clang inside an Apple developer directory; never a wrapper script.
    trusted = ("/usr/bin", "/Library/Developer/CommandLineTools/usr/bin")
    inside_xcode = ".app/Contents/Developer/" in path.as_posix() and ".app/Contents/Developer/" in resolved.as_posix()
    if not (path.parent.as_posix() in trusted or inside_xcode) or resolved.name not in {"clang", "clang++", "c++", "cc", "xcrun"}:
        return None
    return str(path)


def ios_platform_violations(platform: str, configure: dict) -> list[str]:
    expected = IOS_PLATFORM_SDK.get(platform)
    if expected is None:
        return []
    options, identity = configure["options"], configure["identity"]
    violations = []
    if identity.get("system") != "iOS" or options.get("CMAKE_SYSTEM_NAME") != "iOS":
        violations.append(f"{platform} requires CMAKE_SYSTEM_NAME=iOS and matching configure identity")
    processor = options.get("CMAKE_SYSTEM_PROCESSOR")
    if processor != "arm64" or identity.get("processor") != processor:
        violations.append(f"{platform} requires CMAKE_SYSTEM_PROCESSOR=arm64 and matching configure identity")
    architectures = options.get("CMAKE_OSX_ARCHITECTURES")
    if architectures != "arm64":
        violations.append(f"CMAKE_OSX_ARCHITECTURES {architectures!r} must be exactly 'arm64' for {platform}")
    sdk = options.get("CMAKE_OSX_SYSROOT", "")
    match = IOS_SDK_NAME.fullmatch(sdk)
    if not match or match[1] != expected:
        violations.append(f"CMAKE_OSX_SYSROOT {sdk!r} is not the {expected} SDK that {platform} needs")
    return violations


def android_platform_violations(platform: str, manifest: dict) -> list[str]:
    expected_abi = ANDROID_PLATFORM_ABI.get(platform)
    if expected_abi is None:
        return []
    configure = manifest.get("configure") or {}
    options = configure.get("options") or {}
    identity = configure.get("identity") or {}
    violations = []
    if identity.get("system") != "Android" or options.get("CMAKE_SYSTEM_NAME") != "Android":
        violations.append(f"{platform} requires an Android configure identity")
    toolchain = options.get("CMAKE_TOOLCHAIN_FILE", "")
    if toolchain not in {"android.toolchain.cmake", "/build/cmake/android.toolchain.cmake"} \
            and not toolchain.endswith("/build/cmake/android.toolchain.cmake"):
        violations.append("Android closure requires the NDK android.toolchain.cmake")
    if options.get("ANDROID_ABI") != expected_abi:
        violations.append(f"ANDROID_ABI {options.get('ANDROID_ABI')!r} must be {expected_abi!r} for {platform}")
    if options.get("ANDROID_PLATFORM") not in {f"android-{ANDROID_API_LEVEL}", ANDROID_API_LEVEL}:
        violations.append(f"ANDROID_PLATFORM must be android-{ANDROID_API_LEVEL} for {platform}")
    if options.get("CMAKE_ANDROID_NDK_VERSION") != ANDROID_NDK_REVISION:
        violations.append(f"Android closure requires NDK {ANDROID_NDK_REVISION}")
    expected_dir = "android-gpu" if expected_abi == "arm64-v8a" else "android-gpu-x86_64"
    targets = manifest.get("targets", [])
    links = [link for target in targets for link in target.get("external_link_inputs", [])
             if isinstance(link, dict) and link.get("dependency") == "skia"]
    if not links and any(target.get("name") == "pulp-canvas" for target in targets):
        violations.append("Android closure records no Skia link input")
    for link in links:
        path = str((link.get("archive") or {}).get("path", ""))
        if f"/{expected_dir}/" not in f"/{path}":
            violations.append(f"Android Skia link input does not use the {expected_dir} archive")
    return violations


def android_ndk_revision(ndk: Path) -> str | None:
    if not ndk.is_absolute():
        return None
    try:
        properties = (ndk / "source.properties").read_text(encoding="utf-8")
    except (OSError, UnicodeError):
        return None
    revisions = re.findall(r"^[ \t]*Pkg\.Revision[ \t]*=(.*)$", properties, re.M)
    # Preview NDKs report "30.0.14904198-beta1"; the build number already names the exact NDK.
    match = re.fullmatch(r"([0-9]+\.[0-9]+\.[0-9]+)(?:-(?:beta|rc)[0-9]+)?", revisions[0].strip()) \
        if len(revisions) == 1 else None
    return match.group(1) if match else None


def configure_record(build: Path) -> dict:
    """The configure a closure came from: its Pulp options and identity.

    Every ``PULP_*`` option (BOOL or STRING) is recorded, with the derived
    ``PULP_HAS_*`` results, the build type and the target system and
    processor. iOS also records the SDK name and requested architectures.
    An iOS SDK path becomes its SDK name. Android records the toolchain name
    and the NDK revision from its source.properties. Other host locations become
    ``@host-path``.
    """
    cache = _cmake_cache_typed(build)
    options: dict[str, str] = {}
    source_root = cache.get("CMAKE_HOME_DIRECTORY", ("", ""))[1]
    for key, (kind, value) in cache.items():
        if key == "PULP_VIEW_JS_DIR":
            # The prelude closure can reproduce only the tracked default
            # directory. Record it relative to the configured source root so
            # an external override can be rejected before export.
            try:
                options[key] = Path(value).resolve().relative_to(Path(source_root).resolve()).as_posix()
            except (OSError, ValueError):
                options[key] = "@host-path"
        elif (key.startswith("PULP_") and kind in {"BOOL", "STRING"}) or (key.startswith("PULP_HAS_") and kind == "INTERNAL") \
                or key in {"CMAKE_BUILD_TYPE", "ANDROID_ABI", "ANDROID_PLATFORM", "CMAKE_TOOLCHAIN_FILE"}:
            options[key] = "@host-path" if host_path(value) else value
    system = {}
    for candidate in sorted((build / "CMakeFiles").glob("*/CMakeSystem.cmake")):
        text = candidate.read_text(encoding="utf-8", errors="replace")
        system = dict(re.findall(r'set\((CMAKE_SYSTEM_NAME|CMAKE_SYSTEM_PROCESSOR) "([^"]*)"\)', text))
    if system.get("CMAKE_SYSTEM_NAME") == "Emscripten":
        # CMake reports an Emscripten target as x86; the closure records the
        # architecture the objects have.
        system["CMAKE_SYSTEM_PROCESSOR"] = "wasm32"
    if system.get("CMAKE_SYSTEM_NAME") == "iOS":
        if "CMAKE_OSX_SYSROOT" in cache:
            value = cache["CMAKE_OSX_SYSROOT"][1]
            basename = Path(value).name.lower()
            sdk = basename.removesuffix(".sdk")
            if IOS_SDK_NAME.fullmatch(sdk) and ("/" not in value or basename.endswith(".sdk")):
                options["CMAKE_OSX_SYSROOT"] = sdk
            else:
                options["CMAKE_OSX_SYSROOT"] = "@host-path" if "/" in value or host_path(value) else value
        if "CMAKE_OSX_ARCHITECTURES" in cache:
            value = cache["CMAKE_OSX_ARCHITECTURES"][1]
            options["CMAKE_OSX_ARCHITECTURES"] = "@host-path" if any(map(host_path, value.split(";"))) else value
            # CMake's iOS Ninja configure can leave the target processor empty.
            if value == "arm64" and not system.get("CMAKE_SYSTEM_PROCESSOR"):
                system["CMAKE_SYSTEM_PROCESSOR"] = value
    if system.get("CMAKE_SYSTEM_NAME") == "Android" and "CMAKE_TOOLCHAIN_FILE" in cache:
        toolchain = cache["CMAKE_TOOLCHAIN_FILE"][1].replace("\\", "/")
        options["CMAKE_TOOLCHAIN_FILE"] = "@host-path"
        if toolchain.endswith("/build/cmake/android.toolchain.cmake") and Path(toolchain).is_absolute():
            options["CMAKE_TOOLCHAIN_FILE"] = "android.toolchain.cmake"
            ndk = cache.get("ANDROID_NDK", ("", ""))[1]
            ndk_root = Path(ndk) if ndk else Path(toolchain).parents[2]
            if revision := android_ndk_revision(ndk_root):
                options["CMAKE_ANDROID_NDK_VERSION"] = revision
    options.update(system)
    compiler = cxx_compiler_options(build)
    compiler_arch = compiler.pop("CMAKE_CXX_COMPILER_ARCHITECTURE_ID", "")
    options.update(compiler)
    generator_platform = cache.get("CMAKE_GENERATOR_PLATFORM", ("", ""))[1]
    if system.get("CMAKE_SYSTEM_NAME") == "Windows" and generator_platform.upper() == "ARM64":
        options["CMAKE_GENERATOR_PLATFORM"] = generator_platform
        options["CMAKE_CXX_COMPILER_ARCHITECTURE_ID"] = compiler_arch
        if compiler_arch.upper() == "ARM64":
            # CMAKE_SYSTEM_PROCESSOR may describe the host on Windows.
            system["CMAKE_SYSTEM_PROCESSOR"] = options["CMAKE_SYSTEM_PROCESSOR"] = "arm64"
    if system.get("CMAKE_SYSTEM_NAME") == "Emscripten":
        options.update(web_define_options(build))
    identity = {
        "gpu": _truthy(options.get("PULP_ENABLE_GPU")),
        "skia": _truthy(options.get("PULP_HAS_SKIA")),
        "text_shaping": _truthy(options.get("PULP_TEXT_SHAPING")),
        "build_type": options.get("CMAKE_BUILD_TYPE", ""),
        "system": system.get("CMAKE_SYSTEM_NAME", ""),
        "processor": system.get("CMAKE_SYSTEM_PROCESSOR", ""),
    }
    if system.get("CMAKE_SYSTEM_NAME") == "Emscripten":
        identity["emsdk"] = emsdk_identity(cache.get("CMAKE_TOOLCHAIN_FILE", ("", ""))[1])
    return {"options": options, "options_sha256": configure_options_sha256(options), "identity": identity}


def gpu_skia_configure(data: dict) -> bool:
    identity = (data.get("configure") or {}).get("identity") or {}
    return identity.get("gpu") is True and identity.get("skia") is True


def windows_arm64_platform_violations(manifest: dict) -> list[str]:
    configure = manifest.get("configure") or {}
    options = configure.get("options") or {}
    identity = configure.get("identity") or {}
    violations = []
    if (
        identity.get("system") != "Windows" or identity.get("processor") != "arm64"
        or options.get("CMAKE_GENERATOR_PLATFORM", "").upper() != "ARM64"
        or options.get("CMAKE_CXX_COMPILER_ARCHITECTURE_ID", "").upper() != "ARM64"
    ):
        violations.append("windows-arm64 closure requires a native Windows ARM64 generator and compiler target")
    if not gpu_skia_configure(manifest):
        violations.append("windows-arm64 closure requires PULP_ENABLE_GPU and PULP_HAS_SKIA")
    return violations


def candidate_configure_violations(platform: str, data: dict, build: Path) -> list[str]:
    systems = {
        "darwin-arm64": ("Darwin", {"arm64"}),
        "linux-x64": ("Linux", {"x86_64", "amd64"}),
        "linux-arm64": ("Linux", {"aarch64", "arm64"}),
        "windows-x64": ("Windows", {"x86_64", "amd64"}),
        "windows-arm64": ("Windows", {"arm64", "aarch64"}),
        "android-arm64-v8a": ("Android", {"aarch64", "arm64"}),
        "android-x86_64": ("Android", {"x86_64", "amd64"}),
        "ios-device-arm64": ("iOS", {"arm64"}),
        "ios-simulator-arm64": ("iOS", {"arm64"}),
    }
    try:
        system, processors = systems[platform]
    except KeyError as error:
        raise ValueError(f"unsupported M161 candidate platform {platform!r}") from error
    identity = data["configure"]["identity"]
    cache = cmake_cache_entries(build)
    violations = []
    if identity["system"] != system or identity["processor"].lower() not in processors:
        violations.append(f"candidate configure does not target {platform}")
    if platform == "darwin-arm64":
        if cache.get("CMAKE_OSX_ARCHITECTURES") != "arm64":
            violations.append("Darwin candidate configure must select only arm64")
        if not _truthy((data["configure"].get("options") or {}).get("PULP_USE_GPU_RUNTIME")):
            violations.append("Darwin candidate configure requires PULP_USE_GPU_RUNTIME=ON")
    if platform == "windows-x64" and cache.get("CMAKE_GENERATOR_PLATFORM", "").lower() not in {"", "x64"}:
        violations.append("Windows candidate configure must use the x64 generator platform")
    if platform == "windows-arm64" and cache.get("CMAKE_GENERATOR_PLATFORM", "").lower() != "arm64":
        violations.append("Windows ARM64 candidate configure must use the ARM64 generator platform")
    if platform.startswith("ios-") and cache.get("CMAKE_OSX_ARCHITECTURES") != "arm64":
        violations.append("iOS candidate configure must select only arm64")
    if not gpu_skia_configure(data):
        violations.append("candidate closure requires a GPU and Skia configure")
    return violations


def darwin_arm64_platform_violations(data: dict, build: Path) -> list[str]:
    """Require the native arm64 GPU configure used by the Darwin export."""
    identity = data["configure"]["identity"]
    cache = cmake_cache_entries(build)
    violations = []
    if identity["system"] != "Darwin" or identity["processor"].lower() != "arm64":
        violations.append("Darwin arm64 closure requires a native arm64 configure")
    if cache.get("CMAKE_OSX_ARCHITECTURES") != "arm64":
        violations.append("Darwin arm64 closure must select only arm64")
    if not _truthy((data["configure"].get("options") or {}).get("PULP_USE_GPU_RUNTIME")):
        violations.append("Darwin arm64 closure requires PULP_USE_GPU_RUNTIME=ON")
    if not gpu_skia_configure(data):
        violations.append("Darwin arm64 closure requires a GPU and Skia configure")
    return violations


def configure_violations(data: dict) -> list[str]:
    """A recorded configure must agree with its own options and its targets."""
    configure = data.get("configure")
    if configure is None:
        return []
    if not isinstance(configure, dict) or not isinstance(configure.get("options"), dict) or not isinstance(configure.get("identity"), dict):
        return ["configure record is malformed"]
    options, identity = configure["options"], configure["identity"]
    violations: list[str] = []
    if options.get("PULP_VIEW_JS_DIR") not in {None, "core/view/js"}:
        violations.append("configure PULP_VIEW_JS_DIR points outside the tracked prelude directory")
    if configure.get("options_sha256") != configure_options_sha256(options):
        violations.append("configure options digest does not match the recorded options")
    for field, option in (("gpu", "PULP_ENABLE_GPU"), ("skia", "PULP_HAS_SKIA"), ("text_shaping", "PULP_TEXT_SHAPING")):
        if bool(identity.get(field)) != _truthy(options.get(option)):
            violations.append(f"configure identity {field} disagrees with {option}")
    for field, option in (("build_type", "CMAKE_BUILD_TYPE"), ("system", "CMAKE_SYSTEM_NAME"), ("processor", "CMAKE_SYSTEM_PROCESSOR")):
        if identity.get(field) != options.get(option):
            violations.append(f"configure identity {field} disagrees with {option}")
    if data.get("configuration") and identity.get("build_type") != data["configuration"]:
        violations.append("configure identity build_type disagrees with the codemodel configuration")
    build = data.get("build_dir")
    if build and Path(str(build)).is_dir() and (Path(str(build)) / "CMakeCache.txt").is_file():
        # The closure's build tree is at hand: regenerate the record from it.
        current = configure_record(Path(str(build)))
        if current["identity"] != identity:
            violations.append("configure identity disagrees with the build tree it names")
        if current["options_sha256"] != configure.get("options_sha256"):
            violations.append("configure options disagree with the build tree it names")
    for target in data.get("targets", []):
        if target.get("name") != "pulp-canvas":
            continue
        defines = set(target.get("compile_definitions", []))
        if ("PULP_HAS_SKIA=1" in defines) != bool(identity.get("skia")):
            violations.append("pulp-canvas compile definitions disagree with the configure's Skia identity")
        if ("PULP_HAS_TEXT_SHAPING=1" in defines) != bool(identity.get("text_shaping")):
            violations.append("pulp-canvas compile definitions disagree with the configure's text-shaping identity")
    return violations


def skia_archive_bound(link: dict, skia: dict) -> bool:
    """A Skia link input names its archive under the pinned Skia identity, with a digest."""
    archive = link.get("archive")
    if not isinstance(archive, dict):
        return False
    path, digest = archive.get("path"), archive.get("sha256")
    prefix = f"@external/skia/{skia.get('pin')}/"
    return (isinstance(path, str) and path.startswith(prefix) and Path(path).name in SKIA_ARCHIVE_NAMES
            and ".." not in Path(path).parts
            and isinstance(digest, str) and re.fullmatch(r"[0-9a-f]{64}", digest) is not None)


def external_link_violations(data: dict, *, skia_asset_sha256: str | None = None,
                             candidate_platform: str | None = None,
                             renderer_platform: str | None = None) -> list[str]:
    """A target that compiles against Skia records Skia as a link input, and only then."""
    pins = fetchcontent_pins(Path(__file__).resolve().parents[2], candidate_platform=candidate_platform,
                             renderer_platform=renderer_platform)
    skia = pins.get("skia") or {}
    # The export verified each archive against its generation receipt and listed it as an external
    # input; a link input must agree with that row, so a path and digest cannot be written by hand.
    verified = {(row.get("path"), row.get("sha256"), row.get("asset_sha256"), row.get("pin"))
                for row in data.get("external_inputs", []) if isinstance(row, dict)}
    violations: list[str] = []
    if candidate_platform is not None:
        for row in data.get("external_inputs", []):
            if row.get("path", "").startswith("@external/skia/") and (
                row.get("pin") != skia["pin"] or row.get("asset_sha256") not in skia["assets"]
            ):
                violations.append(f"{row['path']} does not come from the candidate platform asset")
    for target in data.get("targets", []):
        # An absent key is an empty list: omitting it must not skip the check.
        links = target.get("external_link_inputs", [])
        if not isinstance(links, list):
            violations.append(f"{target.get('name')} external_link_inputs is not a list")
            continue
        uses_skia = "PULP_HAS_SKIA=1" in set(target.get("compile_definitions", []))
        skia_links = [link for link in links if isinstance(link, dict) and link.get("dependency") == "skia"]
        if len(skia_links) != len(links):
            violations.append(f"{target.get('name')} records a link input other than Skia")
        if len(skia_links) > 1:
            violations.append(f"{target.get('name')} records more than one Skia link input")
        if uses_skia and not skia_links:
            violations.append(f"{target.get('name')} compiles against Skia but records no Skia link input")
        if skia_links and not uses_skia:
            violations.append(f"{target.get('name')} records a Skia link input but does not compile against Skia")
        for link in skia_links:
            if link.get("pin") != skia.get("pin") or link.get("source") != skia.get("source") \
                    or link.get("asset_sha256") not in skia.get("assets", []):
                violations.append(f"{target.get('name')} Skia link input does not match the manifest pin and assets")
            elif not skia_archive_bound(link, skia):
                violations.append(f"{target.get('name')} Skia link input does not name the Skia archive by path and digest")
            elif (link["archive"]["path"], link["archive"]["sha256"], link["asset_sha256"], link["pin"]) not in verified:
                violations.append(f"{target.get('name')} Skia archive is not a receipt-verified external input")
            elif skia_asset_sha256 is not None and link["asset_sha256"] != skia_asset_sha256:
                violations.append(f"{target.get('name')} Skia link input does not match the platform asset")
    return violations


def generated_input_violations(data: dict) -> list[str]:
    """Generated inputs name their real generator, and producers need outputs."""
    source = Path(str(data.get("source_root") or Path(__file__).resolve().parents[2]))
    if str(data.get("source_root")) == ".":
        source = Path(__file__).resolve().parents[2]
    violations: list[str] = []
    justified: set[str] = set()
    for row in data.get("generated_inputs", []):
        if not isinstance(row, dict):
            violations.append("generated input is not an object")
            continue
        rel = str(row.get("path", ""))
        expected = generated_producers(rel, source)
        claimed = sorted(set(row.get("producer_paths", [])))
        if expected is None:
            dependency = row.get("producer_dependency")
            if claimed:
                violations.append(f"generated input attributed to a non-producer {rel}: {claimed}")
            elif not re.match(r"^@build/_deps/[^/]+-build/", rel) or not isinstance(dependency, dict) or not dependency.get("name"):
                violations.append(f"generated input has no registered generator {rel}")
            continue
        if claimed != sorted(set(expected)):
            violations.append(f"generated input attributed to a non-producer {rel}: {claimed}")
        justified.update(expected)
    files = set(data.get("files", []))
    for producer in sorted((all_registered_producers(source) & files) - justified):
        violations.append(f"producer in closure without its generated input {producer}")
    return violations


MIRROR_EDGE_TABLE = Path(__file__).with_name("vellum_mirror_edge_patterns.json")


def mirror_edge_table(path: Path = MIRROR_EDGE_TABLE) -> dict:
    """The forbidden-mirror-edge table Pulp's gate and Vellum's extraction scan share.

    ``content_patterns`` apply to the text of every file whose suffix is in
    ``suffixes`` (``""`` is a file with no suffix), comments included;
    ``binary_suffixes`` name the only suffixes a closure may carry unscanned;
    ``path_patterns`` apply to a file's path relative to the mirror root;
    ``approved_exceptions`` exempt one exact line of one file from one
    content rule, each tied to a recorded view-audio seam debt. The Pulp-kept
    rules and the exceptions are generated by vellum_mirror_edge_table.py.
    """
    table = json.loads(path.read_text(encoding="utf-8"))
    if table.get("schema") != "pulp.vellum.mirror-edge-patterns.v1":
        raise SystemExit(f"invalid mirror edge table schema: {path}")
    if set(table["suffixes"]) & set(table["binary_suffixes"]):
        raise SystemExit(f"mirror edge table lists a suffix as both scanned and binary: {path}")
    return {
        "suffixes": set(table["suffixes"]),
        "binary_suffixes": set(table["binary_suffixes"]),
        "content": {name: re.compile(pattern) for name, pattern in table["content_patterns"].items()},
        "path": {name: re.compile(pattern) for name, pattern in table["path_patterns"].items()},
        "exceptions": {(row["rule"], row["path"], row["line"]) for row in table.get("approved_exceptions", [])},
    }


CLOSURE_SCHEMA = "pulp.vellum.closure.v1"
# The browser split adds link exports and per-source compile options; only
# web-manifest writes this schema, and `manifest` stays on v1.
CLOSURE_SCHEMA_V2 = "pulp.vellum.closure.v2"
LINK_EXPORT_KINDS = ("exported_function", "keepalive", "em_js")
V2_ONLY_FIELDS = ("link_exports", "source_compile_options")


def closure_source_root(data: dict) -> Path | None:
    """The checkout a closure's ``files`` are relative to, or None.

    ``"."`` names this checkout. Anything else must be an existing directory;
    a scan rooted at a missing one would read nothing and pass.
    """
    source = data.get("source_root")
    if source == ".":
        return Path(__file__).resolve().parents[2]
    if not isinstance(source, str) or not source or not Path(source).is_dir():
        return None
    return Path(source)


def link_export_violations(rows) -> list[str]:
    """Shape problems in a v2 closure's link_exports; empty when well formed and sorted."""
    if not isinstance(rows, list):
        return ["link_exports is not a list"]
    found: list[str] = []
    for index, row in enumerate(rows):
        if not isinstance(row, dict) or set(row) != {"name", "kind", "source"}:
            found.append(f"link_exports[{index}] must have exactly name, kind and source")
            continue
        if row["kind"] not in LINK_EXPORT_KINDS:
            found.append(f"link_exports[{index}] kind {row['kind']!r} is not one of {list(LINK_EXPORT_KINDS)}")
        if not isinstance(row["name"], str) or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", row["name"]) or row["name"].startswith("_") and row["kind"] == "exported_function":
            found.append(f"link_exports[{index}] name {row['name']!r} is not a C name without the export underscore")
        if (row["kind"] == "exported_function") != (row["source"] is None):
            found.append(f"link_exports[{index}]: source is null exactly for exported_function rows")
    keys = [(r.get("name", ""), r.get("kind", ""), r.get("source") or "") for r in rows if isinstance(r, dict)]
    if keys != sorted(keys):
        found.append("link_exports is not sorted by (name, kind, source)")
    if len(set(keys)) != len(keys):
        found.append("link_exports lists a row twice")
    return found


def closure_shape_violations(data: dict) -> list[str]:
    violations: list[str] = []
    schema = data.get("schema")
    if schema not in (CLOSURE_SCHEMA, CLOSURE_SCHEMA_V2):
        violations.append(f"closure schema must be {CLOSURE_SCHEMA} or {CLOSURE_SCHEMA_V2}, not {schema!r}")
    if schema == CLOSURE_SCHEMA:
        violations += [f"closure field {name} needs schema {CLOSURE_SCHEMA_V2}" for name in V2_ONLY_FIELDS if name in data]
    if schema == CLOSURE_SCHEMA_V2:
        violations += link_export_violations(data.get("link_exports", []))
    if closure_source_root(data) is None:
        violations.append(f"closure source_root is not an existing directory: {data.get('source_root')!r}")
    return violations


def closure_mention_violations(data: dict, table: dict | None = None) -> list[str]:
    """Every file a closure carries is free of forbidden mirror edges.

    A file is checked by path (a Pulp-kept file may not be mirrored at all)
    and by content, comments included. A file whose suffix is neither
    scanned nor declared binary is refused, so a new kind of file cannot
    ride along unchecked. The patterns are the ones Vellum's extraction scan
    applies to the mirror.
    """
    root = closure_source_root(data)
    if root is None:
        return [f"closure source_root is not an existing directory: {data.get('source_root')!r}"]
    table = table or mirror_edge_table()
    violations: list[str] = []
    for rel in data.get("files", []):
        for name, pattern in table["path"].items():
            if pattern.search(rel):
                violations.append(f"{name} {rel}")
        path = root / rel
        suffix = path.suffix.lower()
        if suffix in table["binary_suffixes"]:
            continue
        if suffix not in table["suffixes"]:
            violations.append(f"mirror-unclassified-suffix {rel}: {suffix} is neither scanned nor declared binary")
            continue
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            violations.append(f"mirror-unreadable-file {rel}: {exc}")
            continue
        lines = text.split("\n")
        for name, pattern in table["content"].items():
            for match in pattern.finditer(text):
                number = text.count("\n", 0, match.start()) + 1
                if (name, rel, lines[number - 1]) in table.get("exceptions", set()):
                    continue
                violations.append(f"{name} mention {rel}:{number}: {match.group(0)[:80]}")
    return violations


def cmake_reference_violations(data: dict, allowlist: list[dict] | None, used: set[str]) -> list[str]:
    """No CMake file in a closure may reference a forbidden Pulp target."""
    root = closure_source_root(data)
    if root is None:
        return []
    violations: list[str] = []
    for path in data.get("files", []):
        if path.startswith("@build/") or not (path.endswith(".cmake") or Path(path).name == "CMakeLists.txt"):
            continue
        try:
            text = (root / path).read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            violations.append(f"unreadable closure file {path}: {exc}")
            continue
        for line_no, line in enumerate(text.splitlines(), 1):
            code = line.split("#", 1)[0]
            for match in FORBIDDEN_CMAKE_TARGET.finditer(code):
                key = f"{path}:{match.group(0)}"
                if allowlist and allowlist_match(allowlist, "include", key, used):
                    continue
                violations.append(f"forbidden target reference {path}:{line_no}: {match.group(0)}")
    return violations


def target_manifest(source: Path, build: Path, names: list[str], synthetic: dict[str, dict] | None = None,
                    header_manifests: dict[str, tuple[Path, list[str]]] | None = None,
                    *, candidate_platform: str | None = None) -> dict:
    """The closure of the named targets in a configured build.

    ``synthetic`` adds codemodel-shaped targets that the configure does not
    define (the web split, which cuts one executable's sources into unit
    targets); ``header_manifests`` replaces the unit-header file a native
    configure writes, for a configure that does not write one.
    """
    config, targets = codemodel(build)
    # Generated sources a target compiles are build-step outputs; anything
    # else generated is written by the configure itself.
    built_outputs: set[str] = set()
    resolver = ExternalResolver(source, build, fetchcontent_pins(source, candidate_platform=candidate_platform))

    def normalized_path(path: Path) -> str:
        if resolver.is_fetchcontent_source(path):
            return path.as_posix()
        return resolver.fetchcontent_build_relative(path) or norm_path(str(path), source, build)

    by_name = {data.get("name"): data for data in targets.values()}
    by_name.update(synthetic or {})
    optional = {n.removeprefix(OPTIONAL_PREFIX) for n in names if n.startswith(OPTIONAL_PREFIX)}
    names = [n.removeprefix(OPTIONAL_PREFIX) for n in names if not n.startswith(OPTIONAL_PREFIX) or n.removeprefix(OPTIONAL_PREFIX) in by_name]
    selected: list[dict] = []
    missing: list[str] = []
    all_files: set[Path] = set()
    all_include_dirs: set[Path] = set()
    all_defines: set[str] = set()
    links: set[str] = set()
    generated: set[str] = set()
    resources: set[str] = set()
    external_paths: set[str] = set()
    for name in names:
        data = by_name.get(name)
        if not data:
            if name not in optional:
                missing.append(name)
            continue
        target_sources: set[str] = set()
        source_entries = data.get("sources", [])
        for group in data.get("sourceGroups", []):
            for index in group.get("sourceIndexes", []):
                item = source_entries[index] if index < len(source_entries) else {}
                raw = item.get("path")
                # A custom command's ``.rule`` pseudo-source and a custom
                # target's CMakeFiles stamp are CMake's own bookkeeping, not
                # inputs.
                if (raw and not raw.endswith(".rule") and "/CMakeFiles/" not in raw.replace("\\", "/")
                        and not WGSL_VALIDATION_STAMP.search(raw.replace("\\", "/"))):
                    p = codemodel_path(raw, source)
                    all_files.add(p)
                    rel = normalized_path(p)
                    if p.suffix.lower() in RESOURCE_EXTS and not is_host_absolute(rel):
                        resources.add(rel)
                    if mirrorable_generated_source(rel) or (not is_host_absolute(rel) and not rel.startswith("@build/")):
                        target_sources.add(rel)
                    if rel.startswith("@build/"):
                        generated.add(rel)
                        built_outputs.add(rel)
        includes: list[str] = []
        defines: list[str] = []
        # CMake's file API omits imported targets, so a prebuilt library a
        # target compiles against is recorded from the include directories
        # that reach it.
        external_links: list[dict] = []
        for group in data.get("compileGroups", []):
            for item in group.get("includes", []):
                raw = item.get("path")
                if raw:
                    p = codemodel_path(raw, source)
                    all_include_dirs.add(p)
                    includes.append(resolver.portable(raw))
                    link = resolver.external_link_input(p)
                    if link and link not in external_links:
                        external_links.append(link)
            for item in group.get("defines", []):
                value = item.get("define")
                if value:
                    all_defines.add(value)
                    defines.append(value)
        deps: list[str] = []
        for dep in data.get("dependencies", []):
            dep_data = targets.get(dep.get("id"))
            if dep_data and dep_data.get("type") == "EXECUTABLE":
                continue
            dep_name = dep_data.get("name") if dep_data else dep.get("id")
            # A Visual Studio or Xcode generator adds its own utility targets to
            # every target's dependencies; they are not part of the closure.
            if dep_name in GENERATOR_UTILITY_TARGETS:
                continue
            if dep_data and dep_name in SOURCES_VELLUM_ALREADY_HAS and SOURCES_VELLUM_ALREADY_HAS[dep_name] == tuple(
                    normalized_path(codemodel_path(item["path"], source)) for item in dep_data.get("sources", [])):
                continue
            if dep_name:
                links.add(dep_name)
                deps.append(dep_name)
        selected.append({"name": name, "type": data.get("type"), "sources": sorted(target_sources), "include_dirs": sorted(set(includes)), "compile_definitions": sorted(set(defines)), "link_targets": sorted(set(deps)), "external_link_inputs": external_links})
    public, declared = unit_public_headers(
        targets, names, source, header_manifests if header_manifests is not None else unit_header_manifests(build))
    for entry in selected:
        if entry["name"] in declared:
            entry["public_headers"] = declared[entry["name"]]
    all_files = collect_headers(all_files | public, sorted(all_include_dirs), source)
    normalized = [normalized_path(p) for p in all_files]
    # File-api does not list configure-time generated headers when they are
    # consumed only through an include directory. Add the known generated
    # products for the selected unit so the receipt remains reproducible.
    selected_names = set(names)
    if selected_names & {"pulp-runtime", "pulp-platform", "pulp-simd", "pulp-state"}:
        runtime_root = build / "core/runtime/generated"
        if runtime_root.is_dir():
            for candidate in runtime_root.rglob("*"):
                if candidate.is_file() and candidate.suffix.lower() in TEXT_EXTS:
                    normalized.append(norm_path(str(candidate), source, build))
                    all_files.add(candidate.resolve())
    if "pulp-canvas" in selected_names:
        # The declaration headers pulp_add_binary_data writes at configure
        # time, one per binary-data target this configure declares.
        for target_name in canvas_binary_data(source):
            candidate = build / "core/canvas" / f"{target_name}_data.hpp"
            if target_name in by_name and candidate.is_file():
                normalized.append(norm_path(str(candidate), source, build))
                all_files.add(candidate.resolve())
    if "pulp-view-script" in selected_names:
        # The prelude generator consumes tracked JavaScript inputs directly.
        # They are not reported by CMake's file API, so add the exact ordered
        # list declared by PulpViewJsPreludes.cmake to the closure.  Without
        # these source files a Vellum export carries only the generated C++
        # and header and cannot reproduce the prelude bytes.
        prelude_paths = prelude_inputs(source)
        if prelude_paths is None:
            raise SystemExit(
                "pulp-view-script prelude producer could not be parsed: "
                "core/view/cmake/PulpViewJsPreludes.cmake"
            )
        for input_path in prelude_paths:
            all_files.add(input_path.resolve())
            normalized.append(norm_path(str(input_path), source, build))
        for suffix in ("web_compat_preludes_gen.hpp", "web_compat_preludes_gen.cpp"):
            candidate = build / "core/view" / suffix
            if candidate.is_file():
                normalized.append(norm_path(str(candidate), source, build))
                all_files.add(candidate.resolve())
    # FetchContent source trees are reproducible external inputs.  Build-tree
    # products (including dependency build products such as SDL's generated
    # include revision) are generated inputs and must never become mirror files.
    for rel in normalized:
        if not rel.startswith("@build/"):
            continue
        if rel.startswith("@build/_deps/"):
            dep_path = rel.removeprefix("@build/_deps/")
            if re.search(r"(?:^|/)[^/]+-src/", dep_path):
                external_paths.add(rel)
                continue
        generated.add(rel)
    external_paths.update(p for p in normalized if is_host_absolute(p))
    # A Skia archive a link input names is listed as an input the receipt verified byte for byte.
    external_paths.update(path.as_posix() for path in resolver.archive_paths.values())
    external = [resolver.identify(p) for p in sorted(external_paths)]
    # Keep the exact CMake/script producers of the generated inputs this
    # closure actually holds, so the receipt can prove which repository rules
    # produced each build file. A producer joins the closure only with its
    # output.
    producer_map = {rel: generated_producers(rel, source) for rel in sorted(generated - external_paths)}
    producer_paths = {path for paths_for_input in producer_map.values() if paths_for_input for path in paths_for_input}
    for producer in producer_paths:
        candidate = source / producer
        if candidate.is_file():
            all_files.add(candidate.resolve())
            normalized.append(producer)
    files = sorted({p for p in normalized if p not in external_paths and not is_host_absolute(p) and not p.startswith("@build/")})
    generated_rows = []
    for rel in sorted(generated - external_paths):
        candidate = build / rel.removeprefix("@build/")
        dependency = generated_dependency(rel, resolver)
        if dependency and resolver.fetchcontent_base:
            external_candidate = resolver.fetchcontent_base / rel.removeprefix("@build/_deps/")
            if external_candidate.is_file():
                if (candidate.is_file() and candidate.resolve() != external_candidate.resolve()
                        and candidate.read_bytes() != external_candidate.read_bytes()):
                    raise SystemExit(
                        f"generated input {rel} exists in both the configured FetchContent base and "
                        f"the build tree with different bytes: {external_candidate} and {candidate}")
                candidate = external_candidate
        row = {"path": rel, "producer_paths": sorted(set(producer_map.get(rel) or []))}
        recipe = generated_digest(rel, candidate, source)
        if recipe:
            row |= recipe
        elif rel in built_outputs:
            # A build-step output with no recipe is listed by its declaration
            # alone; its bytes depend on whether the build has run.
            row["sha256"] = None
        elif candidate.is_file():
            row["sha256"] = sha256(candidate)
        else:
            continue
        if dependency:
            row["producer_dependency"] = dependency
        generated_rows.append(row)
    for rel in files:
        if Path(rel).suffix.lower() in RESOURCE_EXTS:
            resources.add(rel)
    return {"schema": "pulp.vellum.closure.v1", "source_root": str(source), "build_dir": str(build), "configuration": config.get("name", ""), "targets": selected, "missing_targets": missing, "files": files, "external_inputs": external, "public_include_dirs": sorted({resolver.portable(str(p)) for p in all_include_dirs}), "compile_definitions": sorted(all_defines), "transitive_link_targets": sorted(links), "resources": sorted(resources), "generated_inputs": generated_rows, "configure": configure_record(build)}



def js_runtime_manifest(source: Path, unit: str) -> dict:
    """Build a deterministic closure for the tracked JSX import runtime.

    JavaScript dependencies are installed inputs rather than mirror files.  The
    committed lockfile is part of the closure and its digest pins the complete
    node_modules graph that a Vellum consumer must provision.
    """
    if not source.is_dir():
        raise SystemExit(f"JSX runtime source root does not exist: {source}")
    try:
        repo_root = Path(run("git", "-C", str(source), "rev-parse", "--show-toplevel"))
        rel_root = source.resolve().relative_to(repo_root.resolve()).as_posix()
        tracked = run("git", "-C", str(repo_root), "ls-files", "--", rel_root).splitlines()
    except (subprocess.CalledProcessError, ValueError) as exc:
        raise SystemExit(f"cannot enumerate tracked JSX runtime files: {exc}") from exc
    files = []
    for rel in tracked:
        if not rel or rel == rel_root or rel.startswith(rel_root + "/node_modules/"):
            continue
        path = repo_root / rel
        if path.is_file():
            files.append(rel)
    lock_rel = f"{rel_root}/package-lock.json"
    lock_path = repo_root / lock_rel
    if not lock_path.is_file() or lock_rel not in files:
        raise SystemExit(f"tracked JSX runtime lockfile is required: {lock_rel}")
    try:
        lock = json.loads(lock_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise SystemExit(f"invalid JSX runtime package-lock.json: {exc}") from exc
    packages = lock.get("packages")
    if not isinstance(packages, dict):
        raise SystemExit("package-lock.json has no packages object")
    lock_pin = "sha256:" + sha256(lock_path)
    external = []
    for package_path, metadata in sorted(packages.items()):
        if not package_path.startswith("node_modules/"):
            continue
        row = {"path": f"{rel_root}/{package_path}", "source": "npm", "pin": lock_pin}
        external.append(row)
    if not external:
        raise SystemExit("package-lock.json contains no node_modules packages")
    return {
        "schema": "pulp.vellum.closure.v1",
        "unit": unit,
        "source_root": str(source),
        "build_dir": None,
        "configuration": "",
        "targets": [],
        "missing_targets": [],
        "files": sorted(set(files)),
        "external_inputs": external,
        "public_include_dirs": [],
        "compile_definitions": [],
        "transitive_link_targets": [],
        "resources": [],
        "generated_inputs": [],
    }


def cmd_js_manifest(args: argparse.Namespace) -> int:
    result = js_runtime_manifest(Path(args.source_root).resolve(), args.unit)
    Path(args.output).write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"closure_manifest={args.output} files={len(result['files'])} external_inputs={len(result['external_inputs'])}")
    return 0


OPTIONAL_PREFIX = "?"


def unit_manifest_layout(path: Path) -> list[dict]:
    """The D3 units in layer order: name, targets, and optional targets.

    A unit's ``owned_files`` names repository files it carries although they
    live under another unit's directory; each such file has one owner.
    A unit's ``retire_after`` marks a temporary unit: it names the export after
    which the unit leaves the mirror.

    A unit's ``optional_targets`` are targets only some configures create.
    Each is a name, or ``{"name": ..., "platforms": [CMake system names]}``
    when it belongs to the unit only on those platforms. The file order is the
    layering: a unit may link only its own targets and earlier units'.  An
    alias unit has no target of its own and reuses the target closure of the
    named earlier unit.  A carried unit has no target of its own and records
    the unit whose target closure carries it; this is used for INTERFACE
    targets omitted by a configure's CMake file-api reply.  These forms keep
    source slices distinct without assigning one CMake target to two owners.
    """
    try:
        payload = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise SystemExit(f"invalid Vellum unit manifest {path}: {exc}") from exc
    if payload.get("schema") != "pulp.vellum.d3-units.v1":
        raise SystemExit(f"invalid Vellum unit manifest schema: {path}")
    units = payload.get("units")
    if not isinstance(units, list) or not units:
        raise SystemExit("Vellum unit manifest must contain units")
    layout: list[dict] = []
    names: set[str] = set()
    target_owners: dict[str, str] = {}
    for entry in units:
        if not isinstance(entry, dict) or not isinstance(entry.get("name"), str):
            raise SystemExit("Vellum unit manifest units require a name")
        name = entry["name"]
        if name in names:
            raise SystemExit(f"duplicate Vellum unit name {name}")
        names.add(name)
        unit_targets = entry.get("targets")
        alias_of = entry.get("alias_of")
        carried_by = entry.get("carried_by")
        if alias_of is not None and carried_by is not None:
            raise SystemExit(f"Vellum unit {name} cannot declare both alias_of and carried_by")
        if alias_of is not None and (not isinstance(alias_of, str) or not alias_of or alias_of == name or alias_of not in names):
            raise SystemExit(f"Vellum unit {name} alias_of must name an earlier unit")
        if carried_by is not None and (not isinstance(carried_by, str) or not carried_by or carried_by == name):
            raise SystemExit(f"Vellum unit {name} carried_by must name another unit")
        if alias_of is None and carried_by is None:
            if not isinstance(unit_targets, list) or not unit_targets or not all(isinstance(t, str) and t for t in unit_targets):
                raise SystemExit(f"Vellum unit {name} requires non-empty targets")
        elif unit_targets not in (None, []):
            kind = "alias" if alias_of is not None else "carried"
            raise SystemExit(f"Vellum {kind} unit {name} must not declare targets")
        if alias_of is not None or carried_by is not None:
            unit_targets = []
        optional: dict[str, list[str] | None] = {}
        for item in entry.get("optional_targets", []):
            if isinstance(item, str) and item:
                optional[item] = None
            elif isinstance(item, dict) and isinstance(item.get("name"), str) and item["name"] \
                    and isinstance(item.get("platforms"), list) and item["platforms"] \
                    and all(isinstance(v, str) and v for v in item["platforms"]):
                optional[item["name"]] = list(item["platforms"])
            else:
                raise SystemExit(f"Vellum unit {name} optional_targets must be names or {{name, platforms}}")
        if (alias_of is not None or carried_by is not None) and optional:
            kind = "alias" if alias_of is not None else "carried"
            raise SystemExit(f"Vellum {kind} unit {name} must not declare optional_targets")
        owned = entry.get("owned_files", [])
        if not isinstance(owned, list) or not all(isinstance(v, str) and v and not host_path(v) for v in owned):
            raise SystemExit(f"Vellum unit {name} owned_files must be repository paths")
        for target in [*unit_targets, *optional]:
            previous = target_owners.get(target)
            if previous is not None:
                raise SystemExit(f"D3 target {target} is owned by both {previous} and {name}; use alias_of for a source slice alias")
            target_owners[target] = name
        retire_after = entry.get("retire_after")
        if retire_after is not None and (not isinstance(retire_after, str) or not retire_after.strip()):
            raise SystemExit(f"Vellum unit {name} retire_after must name the export that drops it")
        row = {"name": name, "targets": list(unit_targets), "optional": optional, "owned_files": list(owned)}
        if retire_after is not None:
            row["retire_after"] = retire_after
        if alias_of is not None:
            row["alias_of"] = alias_of
        if carried_by is not None:
            row["carried_by"] = carried_by
        layout.append(row)
    for row in layout:
        carrier = row.get("carried_by")
        if carrier is not None and carrier not in names:
            raise SystemExit(f"Vellum unit {row['name']} carried_by must name an existing unit")
    owners: dict[str, str] = {}
    for entry in layout:
        for path in entry["owned_files"]:
            if path in owners:
                raise SystemExit(f"{path} is owned by more than one D3 unit: {owners[path]}, {entry['name']}")
            owners[path] = entry["name"]
    return layout


def unit_manifest_targets(path: Path, unit: str | None = None) -> list[str]:
    """Return unique CMake targets named by the checked-in D3 unit manifest.

    With ``unit``, return only that unit's targets. Optional targets are
    returned with a leading ``?``; ``target_manifest`` takes them when the
    configure has them and does not report them missing.
    """
    layout = unit_manifest_layout(path)
    by_name = {entry["name"]: entry for entry in layout}

    def resolved(entry: dict, stack: tuple[str, ...] = ()) -> list[str]:
        if entry.get("alias_of") is None and entry.get("carried_by") is None:
            return [*entry["targets"], *(f"{OPTIONAL_PREFIX}{t}" for t in entry["optional"])]
        name = entry["name"]
        if name in stack:
            raise SystemExit("cyclic D3 unit alias/carried_by chain: " + " -> ".join((*stack, name)))
        return resolved(by_name[entry.get("alias_of") or entry["carried_by"]], (*stack, name))

    targets: list[str] = []
    found = False
    for entry in layout:
        if unit is None or entry["name"] == unit:
            found = True
            targets.extend(resolved(entry))
    if unit is not None and not found:
        raise SystemExit(f"Vellum unit manifest has no unit named {unit}")
    return list(dict.fromkeys(targets))


def unit_layer_violations(data: dict, layout: list[dict]) -> tuple[set[str], list[str]]:
    """Mirrored targets for this configure, and layering/platform violations.

    Every link between D3 targets must point to the same or an earlier unit,
    and the links among D3 targets must not form a cycle. A platform-scoped
    optional target is mirrored only on its platforms.
    """
    system = ((data.get("configure") or {}).get("identity") or {}).get("system")
    layer: dict[str, int] = {}
    restricted: dict[str, list[str]] = {}
    for index, entry in enumerate(layout):
        for name in entry["targets"]:
            layer.setdefault(name, index)
        for name, platforms in entry["optional"].items():
            layer.setdefault(name, index)
            if platforms:
                restricted[name] = platforms
    mirrored = {name for name in layer if name not in restricted or system in restricted[name]}
    violations: list[str] = []
    graph: dict[str, set[str]] = {}
    for target in data.get("targets", []):
        source = canonical_target(target.get("name", ""))
        if source in restricted and system not in restricted[source]:
            violations.append(f"{source} belongs to its D3 unit only on {', '.join(restricted[source])}")
        links = {canonical_target(link) for link in target.get("link_targets", [])}
        graph[source] = {link for link in links if link in layer}
        if source not in layer:
            continue
        for link in sorted(graph[source]):
            if layer[link] > layer[source]:
                violations.append(f"upward D3 link {source} ({layout[layer[source]]['name']}) -> "
                                  f"{link} ({layout[layer[link]]['name']})")
    # Skia enters the graph at the unit that owns its support library; no
    # target in an earlier unit may consume Skia.
    floor = layer.get(SKIA_SUPPORT_TARGET)
    if floor is not None:
        for target in data.get("targets", []):
            source = canonical_target(target.get("name", ""))
            defines = set(target.get("compile_definitions", []))
            links = {canonical_target(link) for link in target.get("link_targets", [])}
            if source in layer and layer[source] < floor and (
                    defines & {"PULP_HAS_SKIA=1", "SK_DAWN"} or SKIA_SUPPORT_TARGET in links):
                violations.append(f"Skia consumer {source} ({layout[layer[source]]['name']}) sits below "
                                  f"{layout[floor]['name']}, where Skia enters the D3 graph")
    state: dict[str, int] = {}

    def visit(node: str, stack: list[str]) -> None:
        state[node] = 1
        for nxt in sorted(graph.get(node, ())):
            if nxt == node:
                continue
            if state.get(nxt) == 1:
                cycle = stack[stack.index(nxt):] + [nxt] if nxt in stack else [node, nxt]
                violations.append("D3 link cycle " + " -> ".join(cycle))
            elif not state.get(nxt):
                visit(nxt, stack + [nxt])
        state[node] = 2

    for node in sorted(graph):
        if not state.get(node):
            visit(node, [node])
    return mirrored, violations


def ensure_codemodel_reply(source_root: str, build_dir: str) -> None:
    """Re-run the configure once when the file-api reply is missing.

    The codemodel query is written during configure, so the first configure of
    a fresh build directory finishes before CMake sees it and writes no reply.
    """
    if not list((Path(build_dir) / ".cmake/api/v1/reply").glob("index-*.json")):
        subprocess.run(["cmake", "-S", source_root, "-B", build_dir], check=True, stdout=subprocess.DEVNULL)


def cmd_manifest(args: argparse.Namespace) -> int:
    if args.unit and not args.unit_manifest:
        raise SystemExit("--unit requires --unit-manifest")
    targets = unit_manifest_targets(Path(args.unit_manifest), args.unit) if args.unit_manifest else args.target
    ensure_codemodel_reply(args.source_root, args.build_dir)
    result = target_manifest(Path(args.source_root).resolve(), Path(args.build_dir).resolve(), targets,
                             candidate_platform=args.candidate_platform)
    if args.portable:
        violations = receipt_path_violations(result)
        violations.extend(f"unresolved external input: {row['path']}" for row in result["external_inputs"]
                          if row["pin"] == "unresolved")
        if violations:
            raise SystemExit("platform closure contains nonportable paths: " + "; ".join(violations))
        result["source_root"] = result["build_dir"] = None
        result["source_roots"] = {
            "": "pulp-source",
            "@build/": "pulp-build",
            "@build/_deps/": "fetchcontent-build",
            "@external/<dependency>/<pin>/": "fetchcontent-source",
            "@external/skia/<pin>/": "renderer-archive",
            "@system/<package>/<version>/": "system-package",
        }
    Path(args.output).write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"closure_manifest={args.output} files={len(result['files'])} missing={len(result['missing_targets'])}")
    return 0


# ── Export metadata ────────────────────────────────────────────────────────
# What the platform-closure workflow records beside the manifests so Vellum can
# write the platform record from the artifact: the platform, the commit, the
# runner image and the renderer asset. The image is the one thing the exporter
# cannot read from the build, and a blank or placeholder image would let a
# record claim a reproducibility it does not have, so an image that is not
# fully named is refused.
UNNAMED_IMAGE = {"", "unknown", "none", "null", "n/a"}
EXPORT_SKIA_SELECTORS = {
    "darwin-arm64": "darwin-arm64",
    "linux-x64": "linux-x64",
    "linux-arm64": "linux-arm64",
    "windows-x64": "windows-x64",
    "windows-arm64": "windows-arm64",
    "ios-device-arm64": "ios-device-arm64",
    "ios-simulator-arm64": "ios-simulator-arm64-x86_64",
    "android-arm64-v8a": "android-arm64-v8a",
    "android-x86_64": "android-x86_64",
    "wasm32": "wasm",
}


def os_release_image_name(text: str) -> str:
    """`<ID>-<VERSION_ID>` from an os-release file, or '' when it names neither."""
    fields = {}
    for line in text.splitlines():
        key, sep, value = line.partition("=")
        if sep:
            fields[key.strip()] = value.strip().strip("\"'")
    if fields.get("ID") and fields.get("VERSION_ID"):
        return f"{fields['ID']}-{fields['VERSION_ID']}"
    return ""


def export_metadata(environ: dict, platform: str, renderer_asset: str,
                    image_name_input: str = "", os_release: str = "",
                    gpu_runtime_commit: str = "") -> dict:
    """The export.json document, or SystemExit when the runner image is not fully named."""
    # Windows environment names are case-insensitive and Python upper-cases
    # them in os.environ, so a hosted Windows runner's ImageVersion arrives as
    # IMAGEVERSION. Look every name up without regard to case.
    folded = {key.upper(): value for key, value in environ.items()}
    sha = folded.get("GITHUB_SHA", "")
    if not FULL_SHA_RE.match(sha):
        raise SystemExit("GITHUB_SHA is not a full commit id")
    from fetch_skia_for_release import CANDIDATE_ARCHIVES

    if platform not in EXPORT_SKIA_SELECTORS and platform not in CANDIDATE_ARCHIVES:
        raise SystemExit(f"{platform!r} is not a platform key")
    version = folded.get("IMAGEVERSION", "").strip()
    image_os = folded.get("IMAGEOS", "").strip()
    name = image_name_input.strip() or os_release_image_name(os_release)
    if version.lower() in UNNAMED_IMAGE:
        raise SystemExit("the runner image declares no ImageVersion (a self-hosted runner or VM does not set it); "
                         "a record cannot name an image it cannot identify")
    if name.lower() in UNNAMED_IMAGE:
        raise SystemExit("the runner image has no name: /etc/os-release gives none, so pass runner_image_name")
    if gpu_runtime_commit and not FULL_SHA_RE.fullmatch(gpu_runtime_commit):
        raise SystemExit("gpu_runtime_commit must be a full commit id")
    document = {
        "platform": platform,
        "pulp_sha": sha,
        "runner_image": {"name": name, "version": version},
        "renderer_asset_name": renderer_asset,
    }
    if platform == "darwin-arm64":
        if not gpu_runtime_commit:
            raise SystemExit("darwin-arm64 export metadata must record gpu_runtime_commit")
        document["gpu_runtime_commit"] = gpu_runtime_commit
    if image_os:
        document["image_os"] = image_os
    if platform in ANDROID_PLATFORM_ABI:
        ndk = folded.get("ANDROID_NDK_REVISION", "").strip()
        api = folded.get("ANDROID_API_LEVEL", "").strip()
        if ndk != ANDROID_NDK_REVISION or api != ANDROID_API_LEVEL:
            raise SystemExit("Android export metadata must record the pinned NDK revision and API level")
        document["android"] = {"ndk_revision": ndk, "api_level": api}
    return document


def only_staged_pins(sha: str, commit: str, version: str) -> bool:
    """Whether the tracked tree is `sha` plus exactly the gpu-runtime pins the export staged.

    prepare_vellum_gpu_runtime.py rewrites two files when a dispatch names a
    gpu_runtime_commit, and export.json records that commit. Replaying the edit
    on the committed files must give the bytes on disk; any other change fails.
    """
    from prepare_vellum_gpu_runtime import PINNED_FILES, stage_pins

    if not commit or not version:
        return False
    changed = subprocess.check_output(["git", "diff", "--name-only", "-z", sha, "--"], encoding="utf-8")
    if set(filter(None, changed.split("\0"))) != set(PINNED_FILES):
        return False
    with tempfile.TemporaryDirectory(prefix="staged-pins-") as scratch:
        replay = Path(scratch)
        for name in PINNED_FILES:
            (replay / name).parent.mkdir(parents=True, exist_ok=True)
            (replay / name).write_bytes(subprocess.check_output(["git", "show", f"{sha}:{name}"]))
        stage_pins(replay, commit, version)
        return all((replay / name).read_bytes() == Path(name).read_bytes() for name in PINNED_FILES)


def cmd_export_meta(args: argparse.Namespace) -> int:
    release = Path("/etc/os-release")
    text = release.read_text(encoding="utf-8", errors="replace") if release.is_file() else ""
    document = export_metadata(dict(os.environ), args.platform, args.renderer_asset, args.image_name, text, getattr(args, "gpu_runtime_commit", ""))
    if args.candidate_m161:
        from fetch_skia_for_release import CANDIDATE_EXPORT_KEYS, CANDIDATE_RECORD, candidate_renderer

        sha = document["pulp_sha"]
        head = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True, encoding="ascii").strip()
        if sha != head or (subprocess.run(["git", "diff", "--quiet", sha, "--"]).returncode != 0
                           and not only_staged_pins(sha, document.get("gpu_runtime_commit", ""),
                                                    os.environ.get("GPU_RUNTIME_VERSION", ""))):
            raise SystemExit("candidate export requires the tracked tree at GITHUB_SHA")
        recorded = subprocess.check_output(["git", "show", f"{sha}:{CANDIDATE_RECORD}"])
        if recorded != Path(CANDIDATE_RECORD).read_bytes():
            raise SystemExit("the candidate record differs from the export commit")
        renderer = candidate_renderer(args.platform)
        asset = renderer.pop("asset")
        if asset["url"].rsplit("/", 1)[-1] != args.renderer_asset:
            raise SystemExit("export metadata renderer does not match the M161 candidate")
        document["platform"] = CANDIDATE_EXPORT_KEYS[args.platform]
        document["candidate_toolchain"] = renderer | {"renderer_asset_sha256": asset["sha256"]}
    Path(args.output).write_text(json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"export_meta={args.output} image={document['runner_image']['name']} {document['runner_image']['version']}")
    return 0


# ── Web split ──────────────────────────────────────────────────────────────
# The browser build has no unit targets: PulpWebUi.cmake compiles curated
# core/ source lists straight into one executable. The split reads that
# executable from the real Emscripten configure and cuts its sources into the
# D3 units' closures, so the unit and target names stay the ones every other
# platform uses. Ownership comes from a native configure of the same Pulp
# commit: a file it compiles is owned by the target that compiles it; a file
# only the browser build compiles is owned by the unit target whose codemodel
# source directory is the longest prefix of its path.

# Include roots whose headers a unit's sources reach, and the unit target
# that carries them. A unit links the targets its own sources include from.
WEB_THIRD_PARTY_LINKS = {"yoga/": "yogacore"}
EM_JS_RE = re.compile(r"\bEM_JS(?:_DEPS)?\s*\(\s*[^,()]+(?:\([^)]*\))?\s*,\s*([A-Za-z_]\w*)")
KEEPALIVE_RE = re.compile(r"\bEMSCRIPTEN_KEEPALIVE\b[^;{(]*?\b([A-Za-z_]\w*)\s*\(")
EXPORTED_FUNCTIONS_RE = re.compile(r"-sEXPORTED_FUNCTIONS=\[([^\]]*)\]")
SOURCE_SUFFIXES = (".c", ".cc", ".cpp", ".cxx", ".m", ".mm")


def web_native_ownership(native_build: Path, source: Path, unit_targets: Iterable[str]) -> tuple[dict[str, set[str]], dict[str, str]]:
    """What a native configure says about ownership.

    Returns (claims, directories): each source file to every target of the
    native configure that compiles it, and each unit target to its codemodel
    source directory relative to the repository.
    """
    wanted = set(unit_targets)
    root = codemodel_source_root(native_build)
    _config, targets = codemodel(native_build)
    claims: dict[str, set[str]] = {}
    directories: dict[str, str] = {}
    for data in targets.values():
        name = data.get("name")
        if name in wanted:
            try:
                directories[name] = (root / (data.get("paths") or {}).get("source", ".")).resolve().relative_to(source).as_posix()
            except ValueError:
                pass
        for item in data.get("sources", []):
            raw = item.get("path")
            if not raw or not raw.endswith(SOURCE_SUFFIXES):
                continue
            path = Path(raw) if Path(raw).is_absolute() else root / raw
            try:
                claims.setdefault(path.resolve().relative_to(source).as_posix(), set()).add(name)
            except ValueError:
                pass
    return claims, directories


def web_directory_target(directory: str, targets: Iterable[str]) -> str | None:
    """The one unit target that stands for a directory, or None when it is ambiguous.

    Several unit targets can share a directory (core/render holds pulp-render
    and pulp-gpu-device). The one named for the directory (``pulp-render``,
    ``pulp-view-core``) stands for it; any other tie is left undecided.
    """
    candidates = sorted(targets)
    leaf = directory.rsplit("/", 1)[-1]
    named = [t for t in candidates if t in (f"pulp-{leaf}", f"pulp-{leaf}-core")]
    if len(named) == 1:
        return named[0]
    return candidates[0] if len(candidates) == 1 else None


def web_source_owner(rel: str, claims: dict[str, set[str]], directories: dict[str, str],
                     unit_targets: set[str]) -> tuple[str, object]:
    """Who owns a repository source: ("unit", target), ("kept", targets) or ("error", why)."""
    claimed = claims.get(rel, set())
    units = sorted(claimed & unit_targets)
    if len(units) == 1:
        return "unit", units[0]
    if len(units) > 1:
        return "error", f"{rel} is claimed by two unit targets: {', '.join(units)}"
    if claimed:
        return "kept", sorted(claimed)
    best = -1
    tied: list[str] = []
    for target, directory in directories.items():
        if rel == directory or rel.startswith(directory + "/"):
            if len(directory) > best:
                best, tied = len(directory), [target]
            elif len(directory) == best:
                tied.append(target)
    if not tied:
        return "error", f"{rel} is owned by no D3 unit target"
    if len(tied) == 1:
        return "unit", tied[0]
    chosen = web_directory_target(directories[tied[0]], tied)
    if chosen is None:
        return "error", f"{rel} is claimed by two unit targets: {', '.join(sorted(tied))}"
    return "unit", chosen


def web_link_exports(source: Path, owned: dict[str, str], link_flags: str) -> tuple[dict[str, list[dict]], list[str]]:
    """Link-visible names per unit target, and exported names no unit defines.

    ``owned`` maps a repository source to its unit target. A name is a link
    export when the executable's link flags export it
    (``-sEXPORTED_FUNCTIONS``) or a source declares it ``EMSCRIPTEN_KEEPALIVE``
    or as an ``EM_JS`` function. Names are C names: the underscore the flag
    adds is dropped. A flag row has no source file. Nothing is listed that the
    flags and sources do not name.
    """
    texts = {rel: (source / rel).read_text(encoding="utf-8", errors="replace") for rel in owned}
    rows: dict[str, list[dict]] = {}

    def add(target: str, name: str, kind: str, rel: str | None) -> None:
        row = {"name": name, "kind": kind, "source": rel}
        if row not in rows.setdefault(target, []):
            rows[target].append(row)

    for rel, text in texts.items():
        for match in EM_JS_RE.finditer(text):
            add(owned[rel], match.group(1), "em_js", rel)
        for match in KEEPALIVE_RE.finditer(text):
            add(owned[rel], match.group(1), "keepalive", rel)
    exported = []
    for match in EXPORTED_FUNCTIONS_RE.finditer(link_flags):
        exported += [n.strip().strip("'\"") for n in match.group(1).split(",") if n.strip()]
    entry_only: list[str] = []
    for name in exported:
        bare = name.removeprefix("_")
        # A definition starts a line with a return type (or EMSCRIPTEN_KEEPALIVE,
        # or extern "C") before the name and opens a body; a call inside a
        # condition or an expression statement does neither.
        definition = re.compile(
            rf"(?m)^[ \t]*(?:extern\s+\"C\"\s+)?(?:[A-Za-z_][\w:<>,]*[\s*&]+)+{re.escape(bare)}\s*"
            r"\([^;{}]*\)\s*(?:const\s*)?(?:noexcept\s*)?\{")
        definers = [rel for rel, text in texts.items() if definition.search(text)]
        if not definers:
            entry_only.append(bare)
            continue
        for rel in definers:
            add(owned[rel], bare, "exported_function", None)
    for target in rows:
        rows[target].sort(key=lambda r: (r["name"], r["kind"], r["source"] or ""))
    return rows, sorted(set(entry_only))


def web_unit_groups(groups: list[dict], source: Path, allowed_dirs: Iterable[str]) -> tuple[list[dict], list[str]]:
    """The executable's compile groups with only the include roots a unit may see.

    The executable also includes the demo's own directories and core/ trees no
    unit carries (signal, audio, midi, view/audio). A unit closure that kept
    them would pull those headers in through the textual include walk even
    where the preprocessor never reaches them. A core/ include root is kept
    only when it is ``<dir>/include`` for a unit target's source directory;
    anything outside the source root (Skia, CHOC, Yoga, the emsdk sysroot) is
    kept, and so is ``external/``. Returns the groups and the dropped roots.
    """
    allowed = {f"{directory}/include" for directory in allowed_dirs}
    dropped: list[str] = []
    result = []
    for group in groups:
        kept = []
        for item in group.get("includes", []):
            raw = item.get("path", "")
            try:
                rel = Path(raw).resolve().relative_to(source).as_posix() if Path(raw).is_absolute() else raw
            except ValueError:
                kept.append(item)
                continue
            if rel in allowed or rel.startswith("external/") or rel.startswith("@build/"):
                kept.append(item)
            else:
                dropped.append(rel)
        result.append({**group, "includes": kept})
    return result, sorted(set(dropped))


def web_source_options(exe: dict, source: Path, base: Path, owned: dict[str, str],
                       allowed_dirs: Iterable[str]) -> dict[str, dict]:
    """Per-source compile deltas: what a source's compile group adds to the common one.

    The common group is the one most sources use. A source in another group
    (PulpWebUi gives ``css_weight_font_manager.cpp`` ``-fno-rtti``) records the
    options, definitions and include roots that group has and the common one
    lacks. Only sources a unit owns are listed.
    """
    groups = exe.get("compileGroups", [])
    if not groups:
        return {}
    paths = []
    for item in exe.get("sources", []):
        raw = item.get("path", "")
        p = Path(raw) if Path(raw).is_absolute() else base / raw
        try:
            paths.append(p.resolve().relative_to(source).as_posix())
        except ValueError:
            paths.append(raw)
    allowed = {f"{directory}/include" for directory in allowed_dirs}

    def traits(group: dict) -> tuple[set[str], set[str], set[str]]:
        options = {tok for frag in group.get("compileCommandFragments", []) for tok in frag.get("fragment", "").split()}
        defines = {d.get("define", "") for d in group.get("defines", [])}
        includes = set()
        for item in group.get("includes", []):
            raw = item.get("path", "")
            try:
                rel = Path(raw).resolve().relative_to(source).as_posix() if Path(raw).is_absolute() else raw
            except ValueError:
                continue
            if rel in allowed:
                includes.add(rel)
        return options, defines, includes

    common = max(groups, key=lambda g: len(g.get("sourceIndexes", [])))
    base_options, base_defines, base_includes = traits(common)
    found: dict[str, dict] = {}
    for group in groups:
        if group is common:
            continue
        options, defines, includes = traits(group)
        delta = {"options": sorted(options - base_options), "definitions": sorted(defines - base_defines),
                 "include_dirs": sorted(includes - base_includes)}
        if not any(delta.values()):
            continue
        for index in group.get("sourceIndexes", []):
            rel = paths[index] if index < len(paths) else None
            if rel in owned:
                found[rel] = delta
    return dict(sorted(found.items()))


def web_relocate_binary_data(manifest: dict, source: Path, build: Path) -> None:
    """Re-root the canvas binary-data outputs under ``@build/core/canvas``.

    ``pulp_add_binary_data`` writes next to the CMakeLists.txt that calls it.
    The native configure calls it from core/canvas; the browser project calls
    it from its own root. The closure records the native location, because the
    mirror plan and the producer/recipe table are keyed by it.
    """
    known = canvas_binary_data(source)
    rows = []
    for row in manifest["generated_inputs"]:
        match = re.fullmatch(r"@build/(?P<name>(?P<target>pulp-bundled-[A-Za-z0-9-]+?)_data(?:_[A-Za-z0-9_]+)?\.(?:hpp|cpp))", row["path"])
        if not match or match.group("target") not in known:
            rows.append(row)
            continue
        rel = f"@build/core/canvas/{match.group('name')}"
        moved = {"path": rel, "producer_paths": sorted(generated_producers(rel, source) or [])}
        recipe = generated_digest(rel, build / match.group("name"), source)
        if recipe:
            moved |= recipe
        elif (build / match.group("name")).is_file():
            moved["sha256"] = sha256(build / match.group("name"))
        else:
            moved["sha256"] = None
        rows.append(moved)
    manifest["generated_inputs"] = sorted(rows, key=lambda r: r["path"])


def web_split(source: Path, build: Path, executable: str, unit_manifest: Path, native_build: Path,
              entry_prefixes: Iterable[str] = (), kept_targets: Iterable[str] = ()) -> dict:
    """Cut one Emscripten executable into per-unit closure manifests (schema v2).

    Returns ``{"units": {unit: manifest}, "entry_sources": [...],
    "kept_sources": [...], "entry_exports": [...], "dropped_include_dirs": [...]}``.
    Refuses a target that is not an executable, a source compiled by a Pulp-kept
    target (one the unit table does not carry) unless that target is named in
    ``kept_targets``, in which case the file is reported and not exported, a
    source two unit targets claim, a source nothing owns, and a source outside
    core/ that is not under an entry prefix. The executable's configure must
    record the Emscripten SDK commit. Relative source paths resolve against the
    configure's top-level source directory, as CMake's file API reports them.
    """
    source = source.resolve()
    config, targets = codemodel(build)
    exe = next((t for t in targets.values() if t.get("name") == executable), None)
    if exe is None:
        raise SystemExit(f"web split: the configure has no target named {executable}")
    if exe.get("type") != "EXECUTABLE":
        raise SystemExit(f"web split: {executable} is a {exe.get('type')}, not an EXECUTABLE")
    identity = configure_record(build)["identity"]
    if identity.get("system") != "Emscripten" or not (identity.get("emsdk") or {}).get("commit"):
        raise SystemExit("web split: the configure is not an Emscripten build with a recorded emsdk commit")
    layout = unit_manifest_layout(unit_manifest)
    unit_of: dict[str, str] = {}
    for entry in layout:
        for target in entry["targets"]:
            unit_of[target] = entry["name"]
    claims, directories = web_native_ownership(native_build, source, unit_of)
    prefixes = tuple(entry_prefixes)
    allowed_kept = set(kept_targets)
    base = codemodel_source_root(build)
    owned: dict[str, str] = {}
    entry_sources: list[str] = []
    kept_sources: list[dict] = []
    problems: list[str] = []
    for item in exe.get("sources", []):
        raw = item.get("path")
        if not raw or raw.endswith(".rule") or "/CMakeFiles/" in raw.replace("\\", "/"):
            continue
        path = Path(raw) if Path(raw).is_absolute() else base / raw
        try:
            rel = path.resolve().relative_to(source).as_posix()
        except ValueError:
            problems.append(f"{raw} is outside the source root")
            continue
        if not rel.startswith("core/"):
            if prefixes and rel.startswith(prefixes):
                entry_sources.append(rel)
            else:
                problems.append(f"{rel} is outside core/ and under no entry prefix")
            continue
        kind, value = web_source_owner(rel, claims, directories, set(unit_of))
        if kind == "unit":
            owned[rel] = value
        elif kind == "kept" and set(value) <= allowed_kept:
            kept_sources.append({"source": rel, "targets": list(value)})
        elif kind == "kept":
            problems.append(f"{rel} is compiled by Pulp-kept target {', '.join(value)}, which no unit carries")
        else:
            problems.append(str(value))
    if problems:
        raise SystemExit("web split refused:\n  " + "\n  ".join(sorted(problems)))
    link_flags = " ".join(f.get("fragment", "") for f in (exe.get("link") or {}).get("commandFragments", []))
    exports, entry_exports = web_link_exports(source, owned, link_flags)
    by_name = {t.get("name"): t for t in targets.values()}
    dir_targets: dict[str, list[str]] = {}
    for target, directory in directories.items():
        dir_targets.setdefault(directory, []).append(target)
    default_of = {d: web_directory_target(d, ts) for d, ts in dir_targets.items()}
    unit_groups, dropped_includes = web_unit_groups(exe.get("compileGroups", []), source, directories.values())
    options = web_source_options(exe, source, base, owned, directories.values())
    units: dict[str, dict] = {}
    for unit in layout:
        names = [t for t in unit["targets"] if any(o == t for o in owned.values())]
        real = [t for t in unit["targets"] if t in by_name and t != executable and t not in names]
        if not names and not real:
            continue
        synthetic: dict[str, dict] = {}
        for name in names:
            files = sorted(rel for rel, owner in owned.items() if owner == name)
            deps: set[str] = set()
            for rel in files:
                for _line, _delim, include in include_edges(source / rel):
                    for prefix, dep in WEB_THIRD_PARTY_LINKS.items():
                        if include.startswith(prefix) and dep in by_name:
                            deps.add(by_name[dep]["id"])
                    match = re.match(r"pulp/([a-z0-9_]+)/", include)
                    if match:
                        dep_target = default_of.get(f"core/{match.group(1)}")
                        if dep_target and dep_target != name:
                            deps.add(dep_target)
            real_ids = [d for d in deps if d in targets]
            names_linked = sorted(d for d in deps if d not in targets)
            synthetic[name] = {
                "name": name, "type": "STATIC_LIBRARY", "id": f"web-split::{name}",
                "sources": [{"path": str(source / rel)} for rel in files],
                "sourceGroups": [{"sourceIndexes": list(range(len(files)))}],
                "compileGroups": unit_groups,
                "dependencies": [{"id": i} for i in sorted(real_ids)] + [{"id": n} for n in names_linked],
            }
        manifest = target_manifest(source, build, [*names, *real], synthetic=synthetic, header_manifests={})
        if not any(e.get("path", "").startswith("@external/skia/") for e in manifest["external_inputs"]):
            # No Skia header is reached from this unit, so it is not a Skia
            # consumer: record it without the Skia include roots and definitions.
            resolver = ExternalResolver(source, build)
            for name, data in synthetic.items():
                data["compileGroups"] = [
                    {**group,
                     "includes": [i for i in group.get("includes", [])
                                  if not resolver.external_link_input(Path(i.get("path", "")))],
                     "defines": [d for d in group.get("defines", [])
                                 if not re.match(r"(?:PULP_HAS_SKIA\b|SK_)", d.get("define", ""))]}
                    for group in data["compileGroups"]]
            manifest = target_manifest(source, build, [*names, *real], synthetic=synthetic, header_manifests={})
        manifest["schema"] = CLOSURE_SCHEMA_V2
        web_relocate_binary_data(manifest, source, build)
        manifest["link_exports"] = sorted(
            (row for name in names for row in exports.get(name, [])),
            key=lambda r: (r["name"], r["kind"], r["source"] or ""))
        unit_files = {rel for rel, owner in owned.items() if owner in names}
        manifest["source_compile_options"] = [
            {"source": rel, **delta} for rel, delta in options.items() if rel in unit_files]
        units[unit["name"]] = manifest
    return {"units": units, "entry_sources": sorted(entry_sources), "kept_sources": sorted(kept_sources, key=lambda r: r["source"]),
            "entry_exports": entry_exports, "dropped_include_dirs": dropped_includes}


def cmd_web_manifest(args: argparse.Namespace) -> int:
    build = Path(args.build_dir).resolve()
    native_build = Path(args.ownership_build_dir).resolve()
    for label, directory in (("--build-dir", build), ("--ownership-build-dir", native_build)):
        if not list((directory / ".cmake/api/v1/reply").glob("index-*.json")):
            raise SystemExit(
                f"{label} {directory} has no CMake file-api reply; create .cmake/api/v1/query/codemodel-v2 "
                "there and configure before running web-manifest")
    result = web_split(Path(args.source_root), build, args.executable, Path(args.unit_manifest), native_build,
                       args.entry_prefix or [], args.kept_target or [])
    out = Path(args.output_dir)
    out.mkdir(parents=True, exist_ok=True)
    index = {"schema": "pulp.vellum.web-split.v1", "executable": args.executable,
             "units": {}, "entry_sources": result["entry_sources"], "kept_sources": result["kept_sources"],
             "dropped_include_dirs": result["dropped_include_dirs"], "entry_exports": result["entry_exports"]}
    for unit, manifest in sorted(result["units"].items()):
        path = out / f"{unit}.json"
        path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        index["units"][unit] = {"manifest": path.name, "sha256": sha256(path),
                                "sources": sum(len(t["sources"]) for t in manifest["targets"]),
                                "link_exports": len(manifest["link_exports"])}
    (out / "web-split.json").write_text(json.dumps(index, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"web_split={out} units={len(index['units'])} entry_sources={len(index['entry_sources'])}")
    return 0


def policy_target_forbidden(name: str) -> bool:
    return bool(FORBIDDEN_TARGET.search(name.removeprefix("pulp::")))


def policy_include_forbidden(name: str) -> bool:
    return bool(FORBIDDEN_INCLUDE.match(name))


def load_allowlist(path: Path) -> list[dict]:
    payload = json.loads(path.read_text(encoding="utf-8"))
    if payload.get("schema") != "pulp.vellum.closure.allowlist.v1":
        raise SystemExit(f"invalid closure allowlist schema: {path}")
    # An empty list is the debt-free state; a missing or non-list field is a
    # malformed file, not an empty allowlist.
    entries = payload.get("entries")
    if not isinstance(entries, list):
        raise SystemExit("closure allowlist entries must be a list")
    seen: set[str] = set()
    for entry in entries:
        if not isinstance(entry, dict) or not {"id", "owner", "debt_id", "kind", "match"} <= set(entry):
            raise SystemExit("closure allowlist entries require id, owner, debt_id, kind, and match")
        if entry["id"] in seen:
            raise SystemExit(f"duplicate closure allowlist id: {entry['id']}")
        seen.add(entry["id"])
        if entry["kind"] not in {"edge", "target", "include", "root"}:
            raise SystemExit(f"invalid closure allowlist kind: {entry['kind']}")
        if "approver" in entry and (not isinstance(entry["approver"], str) or not entry["approver"].strip()):
            raise SystemExit(f"allowlist approver must name who approved the exception: {entry['id']}")
        platforms = entry.get("platforms")
        if platforms is not None and (not isinstance(platforms, list) or not platforms or not all(isinstance(v, str) and v for v in platforms)):
            raise SystemExit(f"allowlist platforms must be a non-empty list of CMake system names: {entry['id']}")
        if entry["kind"] == "edge" and (
            not isinstance(entry.get("exit_criterion"), str) or not entry["exit_criterion"].strip()
        ):
            raise SystemExit(f"edge allowlist entry requires exit_criterion: {entry['id']}")
    return entries


def allowlist_match(entries: list[dict], kind: str, value: str, used: set[str]) -> bool:
    for entry in entries:
        if entry["kind"] != kind:
            continue
        match_type = entry.get("match_type", "exact")
        matched = value.startswith(entry["match"]) if match_type == "prefix" else value == entry["match"]
        if matched:
            used.add(entry["id"])
            return True
    return False


def canonical_target(name: str) -> str:
    """Spell a ``pulp::x`` CMake alias as the ``pulp-x`` target it names."""
    return "pulp-" + name.removeprefix("pulp::") if name.startswith("pulp::") else name


def edge_key(source: str, target: str) -> str:
    """Exact allowlist key for one link edge; distinct targets never merge."""
    return f"{canonical_target(source)}->{canonical_target(target)}"


def is_pulp_target(name: str) -> bool:
    return canonical_target(name).startswith(("pulp-", "pulp_"))


def unmirrored_link_violations(data: dict, mirrored: set[str], allowlist: list[dict] | None, used: set[str]) -> list[str]:
    """Every Pulp target a D3 unit links must itself be a D3 unit target.

    The only exception is an allowlisted edge naming that exact
    ``source -> target`` link; nothing passes through another edge's debt.
    """
    violations: list[str] = []
    for target in data.get("targets", []):
        for link in target.get("link_targets", []):
            name = canonical_target(link)
            if not is_pulp_target(name) or name in mirrored:
                continue
            if allowlist and allowlist_match(allowlist, "edge", edge_key(target["name"], name), used):
                continue
            violations.append(f"unmirrored Pulp target {target['name']} -> {name}")
    return violations


def cmd_gate(args: argparse.Namespace) -> int:
    failed = False
    full_allowlist = load_allowlist(Path(args.allowlist)) if args.allowlist else None
    used_allowlist: set[str] = set()
    gated_systems: set[str] = set()
    generated_targets = unit_manifest_targets(Path(args.unit_manifest)) if args.unit_manifest else args.target
    for raw in args.manifest:
        manifest_path = Path(raw)
        if not manifest_path.is_file() and args.generate:
            if not args.source_root or not args.build_dir or not generated_targets:
                raise SystemExit("--generate requires --source-root, --build-dir, and --target")
            ensure_codemodel_reply(args.source_root, args.build_dir)
            generated = target_manifest(
                Path(args.source_root).resolve(), Path(args.build_dir).resolve(), generated_targets
            )
            manifest_path.parent.mkdir(parents=True, exist_ok=True)
            manifest_path.write_text(json.dumps(generated, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        data = json.loads(Path(raw).read_text(encoding="utf-8"))
        name = Path(raw).name
        system = ((data.get("configure") or {}).get("identity") or {}).get("system")
        if system:
            gated_systems.add(system)
        # An entry scoped to platforms matches only a manifest from one of them.
        allowlist = None if full_allowlist is None else [
            entry for entry in full_allowlist if entry.get("platforms") is None or (system and system in entry["platforms"])]
        violations: list[str] = closure_shape_violations(data)
        root = closure_source_root(data)
        # A closure that names its build tree came from a CMake configure.
        if data.get("targets") and data.get("build_dir") and not args.unit_manifest:
            violations.append("a CMake closure is gated against the D3 units: pass --unit-manifest")
        violations.extend(external_input_violations(data))
        violations.extend(receipt_path_violations(data))
        violations.extend(configure_violations(data))
        violations.extend(external_link_violations(data))
        violations.extend(generated_input_violations(data))
        violations.extend(cmake_reference_violations(data, allowlist, used_allowlist))
        if args.unit_manifest:
            if not isinstance(data.get("configure"), dict):
                violations.append("closure does not record its configure")
            mirrored, layer_violations = unit_layer_violations(data, unit_manifest_layout(Path(args.unit_manifest)))
            violations.extend(layer_violations)
            violations.extend(unmirrored_link_violations(data, mirrored, allowlist, used_allowlist))
        if data.get("missing_targets"):
            violations.extend("missing target: " + x for x in data["missing_targets"])
        for target in data.get("targets", []):
            for link in target.get("link_targets", []):
                allowed = link in args.allow
                if allowlist:
                    allowed = allowed or allowlist_match(allowlist, "edge", edge_key(target["name"], link), used_allowlist)
                    allowed = allowed or allowlist_match(allowlist, "target", link, used_allowlist)
                if policy_target_forbidden(link) and not allowed:
                    violations.append(f"forbidden link {target['name']} -> {link}")
        if "undefined_symbols" in data:
            # This gate reads CMake edges and source text, never object files;
            # symbol closure is archive_symbol_closure_check.py's job.
            violations.append("undefined_symbols is not graded by the closure gate; check archives with archive_symbol_closure_check.py")
        for path in data.get("files", []):
            if path.startswith("@build/"):
                continue
            if path.startswith(FORBIDDEN_ROOTS):
                allowed_root = any(path.startswith(prefix) for prefix in args.allow_root_prefix)
                if allowlist:
                    allowed_root = allowed_root or allowlist_match(allowlist, "root", path, used_allowlist)
                if not allowed_root:
                    violations.append(f"forbidden closure root {path}")
                continue
            if root is None or Path(path).suffix.lower() not in TEXT_EXTS:
                continue
            try:
                edges = include_edges(root / path)
            except OSError as exc:
                violations.append(f"unreadable closure file {path}: {exc}")
                continue
            for line_no, _delimiter, include_name in edges:
                if policy_include_forbidden(include_name):
                    # A path exemption is only valid for the explicitly named edge. Never let
                    # one legacy file exemption accept every forbidden include in that file.
                    allowed = any(
                        path == allowed_path and include_name == allowed_include
                        for allowed_path, allowed_include in getattr(args, "allow_include_edge", [])
                    )
                    allowed = allowed or any(path.startswith(prefix) for prefix in args.allow_include_prefix)
                    if allowlist:
                        allowed = allowed or allowlist_match(allowlist, "include", f"{path}:{include_name}", used_allowlist)
                    if not allowed:
                        violations.append(f"forbidden include {path}:{line_no}: {include_name}")
        violations = list(dict.fromkeys(violations))
        status = "PASS" if not violations else ("REPORT-ONLY" if args.report_only else "FAIL")
        print(f"{name}: {status}")
        for violation in violations:
            print(f"  {violation}")
        failed |= bool(violations)
    if full_allowlist:
        # An entry scoped to platforms is only expected to be used when a gated
        # manifest comes from one of them.
        applicable = {entry["id"] for entry in full_allowlist
                      if entry.get("platforms") is None or set(entry["platforms"]) & gated_systems}
        unused = sorted(applicable - used_allowlist)
        for entry in unused:
            print(f"allowlist entry unused: {entry}")
        failed |= bool(unused)
    return 1 if failed and not args.report_only else 0


def git_blob_rows(repo: Path, commit: str, paths: Iterable[str], strict: bool = True) -> list[dict]:
    """(path, mode, blob) for each path tracked as a file at ``commit``.

    With ``strict`` a path that is not a tracked file there is an error: an
    export that silently dropped it would ship a receipt missing a file its
    closure lists. ``strict=False`` leaves the absence for the caller to report.
    """
    rows: list[dict] = []
    for path in paths:
        if path.startswith("@build/"):
            continue
        try:
            row = run("git", "-C", str(repo), "ls-tree", commit, "--", path)
        except subprocess.CalledProcessError:
            row = ""
        kind = ""
        if row:
            mode, kind, blob, name = row.split("\t", 1)[0].split(" ") + [row.split("\t", 1)[1]]
            if kind == "blob":
                rows.append({"path": name, "mode": mode, "blob": blob})
        if strict and kind != "blob":
            raise SystemExit(f"closure file is not a tracked file at {commit}: {path}")
    return rows


PRUNED_SHA = "0" * 40


def read_commit_map(data: bytes) -> list[tuple[str, str]]:
    """(old, new) rows of a git-filter-repo commit map, header excluded."""
    rows: list[tuple[str, str]] = []
    for line in data.decode("ascii", errors="replace").splitlines():
        fields = line.split()
        if len(fields) == 2 and all(FULL_SHA_RE.fullmatch(field) for field in fields):
            rows.append((fields[0], fields[1]))
    return rows


def export_commit_map(commit_map_src: Path, pulp_sha: str, mirror_sha: str) -> bytes:
    """The commit map git-filter-repo wrote, which must map the exported commit.

    The row is evidence from the rewrite itself; a map without it cannot be
    repaired by writing the row in, because nothing would then attest it.
    """
    if not commit_map_src.is_file():
        raise SystemExit(f"git-filter-repo wrote no commit map: {commit_map_src}")
    data = commit_map_src.read_bytes()
    if f"{pulp_sha} {mirror_sha}".encode() not in data.splitlines():
        raise SystemExit(f"git-filter-repo commit map does not map {pulp_sha} to {mirror_sha}")
    return data


EXPORT_SOURCE_REF = "refs/heads/export-source"


def read_ref_map(data: bytes) -> list[tuple[str, str, str]]:
    """(old, new, ref) rows of a git-filter-repo ref map, header excluded."""
    rows: list[tuple[str, str, str]] = []
    for line in data.decode("ascii", errors="replace").splitlines():
        fields = line.split()
        if len(fields) == 3 and FULL_SHA_RE.fullmatch(fields[0]) and FULL_SHA_RE.fullmatch(fields[1]):
            rows.append((fields[0], fields[1], fields[2]))
    return rows


def export_source_mapping(filter_repo_dir: Path, pulp_sha: str, mirror_sha: str,
                          repo: Path, paths: Iterable[str]) -> tuple[bytes, bytes | None, dict | None]:
    """The commit map git-filter-repo wrote, plus the ref map and proof for a pruned source.

    Normally the commit map carries ``pulp_sha mirror_sha``; the result is then
    ``(commit map, None, None)`` and the receipt is exactly as before. When the
    exported commit changes no exported path, git-filter-repo prunes it
    (``pulp_sha 0000...``) and the export ref lands on the rewrite of its
    nearest ancestor that does. That ancestor is taken from the commit map's
    own row for ``mirror_sha``, and is accepted only if it is a strict ancestor
    of ``pulp_sha`` and every exported path is identical in both. The rewrite's
    own ref map must record ``pulp_sha mirror_sha refs/heads/export-source``:
    together the two maps attest the export. A row is never written in:
    nothing would attest it.
    """
    commit_map_src = filter_repo_dir / "commit-map"
    if not commit_map_src.is_file():
        raise SystemExit(f"git-filter-repo wrote no commit map: {commit_map_src}")
    data = commit_map_src.read_bytes()
    rows = read_commit_map(data)
    # git-filter-repo writes a 40-zero "deleted" ID even in a SHA-256
    # repository; accept the native-width zero ID too, should a release emit it.
    pruned_ids = [zero for zero in dict.fromkeys((PRUNED_SHA, "0" * len(pulp_sha)))
                  if (pulp_sha, zero) in rows]
    if not pruned_ids:
        return export_commit_map(commit_map_src, pulp_sha, mirror_sha), None, None
    pruned_id = pruned_ids[0]
    ref_map_src = filter_repo_dir / "ref-map"
    if not ref_map_src.is_file():
        raise SystemExit(f"git-filter-repo pruned {pulp_sha} and wrote no ref map: {ref_map_src}")
    ref_map = ref_map_src.read_bytes()
    ref_row = (pulp_sha, mirror_sha, EXPORT_SOURCE_REF)
    if ref_row not in read_ref_map(ref_map):
        raise SystemExit(f"git-filter-repo ref map does not move {EXPORT_SOURCE_REF} from {pulp_sha} to {mirror_sha}")
    sources = sorted({old for old, new in rows if new == mirror_sha})
    if len(sources) != 1:
        raise SystemExit(f"git-filter-repo pruned {pulp_sha}, and its map names {len(sources)} source commit(s) "
                         f"for mirror commit {mirror_sha}, not exactly one")
    source = sources[0]
    paths = sorted(set(paths))
    if not paths:
        raise SystemExit(f"git-filter-repo pruned {pulp_sha}; there are no exported paths to compare")
    quiet = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
    if source == pulp_sha or subprocess.run(
            ["git", "-C", str(repo), "merge-base", "--is-ancestor", source, pulp_sha], **quiet).returncode != 0:
        raise SystemExit(f"mirror source commit {source} is not an ancestor of pruned export commit {pulp_sha}")
    if subprocess.run(["git", "--literal-pathspecs", "-C", str(repo), "diff", "--quiet", source, pulp_sha, "--", *paths], **quiet).returncode != 0:
        raise SystemExit(f"exported paths differ between mirror source commit {source} and pruned export commit {pulp_sha}")
    source_rows = git_blob_rows(repo, source, paths)
    if source_rows != git_blob_rows(repo, pulp_sha, paths):
        raise SystemExit(f"exported blobs differ between mirror source commit {source} and pruned export commit {pulp_sha}")
    listing = "".join(f"{row['path']} {row['mode']} {row['blob']}\n" for row in source_rows).encode()
    return data, ref_map, {
        "sha": source,
        "proof": {
            "commit_map_rows": [f"{pulp_sha} {pruned_id}", f"{source} {mirror_sha}"],
            "ref_map_row": " ".join(ref_row),
            "source_is_ancestor": True,
            "exported_paths_equal": True,
            "exported_path_count": len(source_rows),
            "exported_blobs_sha256": hashlib.sha256(listing).hexdigest(),
        },
    }


def claim_export_paths(paths: Iterable[Path]) -> None:
    """Refuse to overwrite an earlier export that shares this export id.

    The id is the day plus the Pulp SHA, a form Vellum's verifier requires, so
    a second export of one SHA on one day would replace the first's receipt.
    """
    existing = [str(path) for path in paths if path.exists()]
    if existing:
        raise SystemExit("an export with this id already exists; use another --landing: " + ", ".join(existing))


def export_owned_file_violations(manifests: list[dict], unit_names: list[str], units: Path | None = None) -> list[str]:
    """Check file ownership across one combined D3 export.

    A ``carried_by`` unit has no target of its own, so its target closure may
    also appear in the carrier's manifest.  The carried unit still owns its
    source files: a carrier may contain one of those files only when the
    carried unit is included in the same export.  A carrier-only export is
    rejected instead of silently attributing the file to the wrong unit.
    """
    layout = unit_manifest_layout(units or Path(__file__).with_name("vellum_d3_units.json"))
    by_name = {entry["name"]: entry for entry in layout}
    owner = {path: entry["name"] for entry in layout for path in entry["owned_files"]}
    selected = set(unit_names)

    def carrier_contains(owner_name: str, carrier_name: str) -> bool:
        """Whether carrier_name is in owner_name's carried_by chain."""
        seen: set[str] = set()
        current = owner_name
        while current in by_name and current not in seen:
            seen.add(current)
            current = by_name[current].get("carried_by")
            if current == carrier_name:
                return True
            if current is None:
                break
        return False

    violations: list[str] = []
    for manifest, unit in zip(manifests, unit_names):
        for path in manifest.get("files", []):
            source_owner = owner.get(path)
            if source_owner is not None and source_owner != unit:
                # A carrier's target closure can repeat the carried unit's
                # files.  Preserve the source owner and require that owner to
                # be present in this combined export before accepting it.
                if source_owner in selected and carrier_contains(source_owner, unit):
                    continue
                violations.append(f"{path} belongs to D3 unit {owner[path]}, not {unit}")
    return violations


def export_unmirrored_links(manifests: list[dict]) -> list[str]:
    """Pulp targets the exported closures link but none of them exports.

    There is no override: the mirror must carry every Pulp target its
    closures link.
    """
    exported = {canonical_target(t.get("name", "")) for m in manifests for t in m.get("targets", [])}
    missing: set[str] = set()
    for manifest in manifests:
        for link in manifest.get("transitive_link_targets", []):
            name = canonical_target(link)
            if is_pulp_target(name) and name not in exported:
                missing.add(name)
    return sorted(missing)


def exportable_closure(manifest: dict, unit_name: str, cpu_only_units: Iterable[str] = ()) -> dict:
    """Return the closure export writes for one manifest, or refuse it.

    Export never writes a closure whose inputs fail provenance, that still
    names a host path, that does not record its configure, whose generated
    inputs name the wrong producer, or whose files mention a Pulp-owned
    subsystem. The canvas is the GPU/Skia-backed graph:
    a canvas closure from any other configure is refused unless the unit is
    explicitly labelled ``cpu-only``, and the label travels with the closure.
    """
    normalized = dict(manifest)
    normalized["source_root"] = None
    normalized["build_dir"] = None
    violations = receipt_path_violations(normalized) + external_input_violations(manifest)
    violations += configure_violations(manifest) + generated_input_violations(manifest) + external_link_violations(manifest)
    for row in manifest.get("generated_inputs", []):
        if isinstance(row, dict) and not SHA256_RE.fullmatch(str(row.get("sha256"))):
            violations.append(f"generated input has no reproducible digest; it needs a recipe {row.get('path')}")
    violations += closure_mention_violations(manifest)
    for row in manifest.get("external_inputs", []):
        if isinstance(row, dict) and row.get("patched") and row.get("base_modification"):
            # The patch set can only be replayed onto an unmodified base.
            violations.append(f"patched input was copied from a modified base checkout {row.get('path')}")
    configure = manifest.get("configure")
    if not isinstance(configure, dict) or not isinstance(configure.get("identity"), dict):
        violations.append("closure does not record its configure")
    elif any(t.get("name") == "pulp-canvas" for t in manifest.get("targets", [])) and not gpu_skia_configure(manifest):
        if unit_name in set(cpu_only_units):
            normalized["configure"] = {**configure, "label": "cpu-only"}
        else:
            violations.append("canvas closure comes from a non-GPU or non-Skia configure; label the unit cpu-only to export it")
    if violations:
        raise SystemExit(f"closure {unit_name} fails provenance: " + "; ".join(violations))
    return normalized


def cmd_export(args: argparse.Namespace) -> int:
    if not re.fullmatch(r"(?:[0-9a-f]{64}|[0-9a-f]{40})", args.pulp_sha):
        raise SystemExit("--pulp-sha must be a full 40-or-64-hex commit SHA")
    manifests = [json.loads(Path(path).read_text(encoding="utf-8")) for path in args.manifest]
    closures = [
        exportable_closure(manifest, args.unit_name[index] if index < len(args.unit_name) else Path(args.manifest[index]).stem,
                           args.cpu_only_unit)
        for index, manifest in enumerate(manifests)
    ]
    owned_misplaced = export_owned_file_violations(manifests, [
        args.unit_name[index] if index < len(args.unit_name) else Path(args.manifest[index]).stem
        for index in range(len(manifests))])
    if owned_misplaced:
        raise SystemExit("; ".join(owned_misplaced))
    unmirrored = export_unmirrored_links(manifests)
    if unmirrored:
        raise SystemExit("exported closures link Pulp targets no exported closure carries: " + ", ".join(unmirrored))
    repo = Path(args.repo).resolve()
    out = Path(args.output).resolve()
    if out.exists() and any(out.iterdir()):
        raise SystemExit(f"output must be empty: {out}")
    out.parent.mkdir(parents=True, exist_ok=True)
    filter_repo = shutil.which("git-filter-repo") or shutil.which("git-filter-repo.py")
    if not filter_repo:
        raise SystemExit("git-filter-repo is required for export; refusing fallback projection")
    paths = sorted({p for manifest in manifests for p in manifest["files"] if not p.startswith("@build/")})
    rows = git_blob_rows(repo, args.pulp_sha, paths)
    by_path = {row["path"]: row["blob"] for row in rows}
    subprocess.run(["git", "clone", "--no-local", str(repo), str(out)], check=True, stdout=subprocess.DEVNULL)
    mirror_root = args.mirror_root.strip("/")
    if not mirror_root or mirror_root.startswith("@"):
        raise SystemExit("mirror-root must be a non-empty repository-relative directory")
    rename_map = args.rename_map or {}
    cmd = [filter_repo, "--force"]
    for path in paths:
        mirror_path = rename_map.get(path, path)
        if Path(mirror_path).is_absolute() or ".." in Path(mirror_path).parts:
            raise SystemExit(f"rename map escapes repository: {path} -> {mirror_path}")
        cmd.extend(["--path", path, "--path-rename", f"{path}:{mirror_root}/{mirror_path}"])
    run("git", "-C", str(out), "update-ref", "refs/heads/export-source", args.pulp_sha)
    run("git", "-C", str(out), "checkout", "--detach", "export-source")
    cmd.extend(["--refs", "export-source"])
    subprocess.run(cmd, cwd=out, check=True)
    run("git", "-C", str(out), "checkout", "--detach", "export-source")
    mirror_sha = run("git", "-C", str(out), "rev-parse", "refs/heads/export-source")
    mirror_tree = run("git", "-C", str(out), "rev-parse", f"{mirror_sha}:mirror")
    export_id = f"{datetime.now(timezone.utc):%Y%m%d}-{args.pulp_sha[:12]}"
    landing = Path(args.landing).resolve() if args.landing else out.parent / f"vellum-export-{export_id}"
    closure_dir = landing / "provenance" / "mirror" / "closures" / export_id
    commit_map_path = landing / "provenance" / "mirror" / "commit-maps" / f"{export_id}.txt"
    receipt_path = landing / "provenance" / "mirror" / "receipts" / f"{export_id}.json"
    ref_map_path = landing / "provenance" / "mirror" / "ref-maps" / f"{export_id}.txt"
    commit_map_bytes, ref_map_bytes, mirror_source = export_source_mapping(
        out / ".git" / "filter-repo", args.pulp_sha, mirror_sha, repo, paths)
    claim_export_paths([closure_dir, commit_map_path, receipt_path] + ([ref_map_path] if mirror_source else []))
    closure_dir.mkdir(parents=True)
    units = []
    for index, manifest in enumerate(manifests):
        unit_name = args.unit_name[index] if index < len(args.unit_name) else Path(args.manifest[index]).stem
        normalized = closures[index]
        closure_path = closure_dir / f"{unit_name}.json"
        closure_path.write_text(json.dumps(normalized, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        configure = normalized.get("configure", {})
        units.append({"name": unit_name, "closure_manifest": f"provenance/mirror/closures/{export_id}/{unit_name}.json", "closure_sha256": sha256(closure_path), "oracle_class": "identity",
                      "configure": {"identity": configure.get("identity"), "options_sha256": configure.get("options_sha256"), "label": configure.get("label", "")}})
    files = sorted(({"mirror_path": f"{mirror_root}/{rename_map.get(path, path)}", "pulp_path": path, "mode": next(row["mode"] for row in rows if row["path"] == path), "blob": by_path[path]} for path in paths if path in by_path), key=lambda row: row["mirror_path"])
    commit_map_path.parent.mkdir(parents=True, exist_ok=True)
    commit_map_path.write_bytes(commit_map_bytes)
    if mirror_source is not None:
        ref_map_path.parent.mkdir(parents=True, exist_ok=True)
        ref_map_path.write_bytes(ref_map_bytes)
    tool_rows = git_blob_rows(repo, args.pulp_sha, ["tools/scripts/vellum_closure.py"])
    receipt_rel = f"provenance/mirror/receipts/{export_id}.json"
    generated_inputs = []
    seen_generated = set()
    for manifest in manifests:
        for item in manifest.get("generated_inputs", []):
            if not isinstance(item, dict) or not {"path", "sha256", "producer_paths"} <= set(item):
                raise SystemExit("generated_inputs entries require path, sha256, and producer_paths")
            key = item["path"]
            if key in seen_generated and next(row for row in generated_inputs if row["path"] == key) != item:
                raise SystemExit(f"conflicting generated input: {key}")
            if key not in seen_generated:
                generated_row = {"path": key, "sha256": item["sha256"], "producer_paths": sorted(set(item["producer_paths"]))}
                for optional_key in ("normalization", "producer_dependency"):
                    if optional_key in item:
                        generated_row[optional_key] = item[optional_key]
                generated_inputs.append(generated_row)
                seen_generated.add(key)
    generated_inputs.sort(key=lambda row: row["path"])
    file_paths = {row["pulp_path"] for row in files}
    for item in generated_inputs:
        missing = sorted(set(item["producer_paths"]) - file_paths)
        if missing:
            raise SystemExit(f"generated input producers are not exported: {item['path']}: {missing}")
    receipt = {
        "schema": "pulp.vellum.export-receipt.v2",
        "pulp_repository": "Generous-Corp/pulp",
        "export_id": export_id,
        "pulp_sha": args.pulp_sha,
        "mirror_ref": args.mirror_ref,
        "mirror_sha": mirror_sha,
        "mirror_tree": mirror_tree,
        "rename": {"from_prefix": "", "to_prefix": "mirror/"},
        "commit_map": {"path": f"provenance/mirror/commit-maps/{export_id}.txt", "sha256": sha256(commit_map_path)},
        "units": units,
        "files": files,
        "generated_inputs": generated_inputs,
        "tool": {"path": "tools/scripts/vellum_closure.py", "pulp_blob": tool_rows[0]["blob"] if tool_rows else ""},
        "created_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }
    if mirror_source is not None:
        # pulp_sha stays the commit that was asked for (R); the mirror commit is
        # the rewrite of mirror_source.sha (A), which the proof shows equal to R
        # on every exported path. Absent for an unpruned export, so its receipt
        # keeps exactly the keys it always had.
        receipt["mirror_source"] = {
            "sha": mirror_source["sha"],
            "ref_map": {"path": f"provenance/mirror/ref-maps/{export_id}.txt", "sha256": sha256(ref_map_path)},
            "proof": mirror_source["proof"],
        }
    path_violations = receipt_path_violations(receipt)
    if path_violations:
        raise SystemExit("receipt contains host paths: " + "; ".join(path_violations))
    if args.dry_run:
        receipt["dry_run"] = True
    receipt_path.parent.mkdir(parents=True, exist_ok=True)
    receipt_path.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"export_receipt={receipt_path} mirror_sha={mirror_sha} blobs={len(files)}")
    return 0


def cmd_mentions(args: argparse.Namespace) -> int:
    """Scan the named D3 units' closures for Pulp-owned subsystem mentions."""
    ensure_codemodel_reply(args.source_root, args.build_dir)
    source, build, units = Path(args.source_root).resolve(), Path(args.build_dir).resolve(), Path(args.unit_manifest)
    problems: list[str] = []
    for unit in args.unit:
        manifest = target_manifest(source, build, unit_manifest_targets(units, unit))
        problems += [f"{unit}: {violation}" for violation in closure_mention_violations(manifest)]
    print(f"mentions {' '.join(args.unit)}: {'FAIL' if problems else 'PASS'}")
    for problem in problems:
        print(f"  {problem}")
    return 1 if problems else 0


def cmd_export_check(args: argparse.Namespace) -> int:
    """Run every check export applies, for the named D3 units, without exporting."""
    ensure_codemodel_reply(args.source_root, args.build_dir)
    source, build, units = Path(args.source_root).resolve(), Path(args.build_dir).resolve(), Path(args.unit_manifest)
    manifests = [target_manifest(source, build, unit_manifest_targets(units, unit)) for unit in args.unit]
    problems: list[str] = []
    for unit, manifest in zip(args.unit, manifests):
        try:
            exportable_closure(manifest, unit)
        except SystemExit as exc:
            problems.append(str(exc))
    problems += export_owned_file_violations(manifests, args.unit, units)
    unmirrored = export_unmirrored_links(manifests)
    if unmirrored:
        problems.append("exported closures link Pulp targets no exported closure carries: " + ", ".join(unmirrored))
    print(f"export-check {' '.join(args.unit)}: {'FAIL' if problems else 'PASS'}")
    for problem in problems:
        print(f"  {problem}")
    return 1 if problems else 0


def cmd_verify(args: argparse.Namespace) -> int:
    receipt = json.loads(Path(args.receipt).read_text(encoding="utf-8"))
    repo = Path(args.mirror).resolve()
    head = run("git", "-C", str(repo), "rev-parse", "HEAD")
    recorded_head = receipt.get("mirror_sha", receipt.get("mirror_commit"))
    if head != recorded_head:
        print(f"identity=FAIL\n  mirror HEAD {head} != receipt mirror commit {recorded_head}")
        return 1
    expected = {row["mirror_path"]: row["blob"] for row in receipt["files"]}
    actual = {row["path"]: row["blob"] for row in git_blob_rows(repo, head, expected, strict=False)}
    bad = [path for path, blob in expected.items() if actual.get(path) != blob]
    if bad:
        print("identity=FAIL")
        for path in bad[:20]: print(f"  mismatch: {path}")
        return 1
    print(f"identity=PASS blobs={len(expected)}")
    return 0


def _include_edge(value: str) -> tuple[str, str]:
    if "=" not in value:
        raise argparse.ArgumentTypeError("expected PATH=INCLUDE")
    path, include = value.split("=", 1)
    return path, include


def main() -> int:
    parser = argparse.ArgumentParser()
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("manifest"); p.add_argument("--source-root", required=True); p.add_argument("--build-dir", required=True); p.add_argument("--target", action="append"); p.add_argument("--unit-manifest"); p.add_argument("--unit"); p.add_argument("--output", required=True); p.add_argument("--portable", action="store_true", help="declare path roots and refuse host paths in a platform export"); p.set_defaults(func=cmd_manifest)
    p.add_argument("--candidate-platform")
    p = sub.add_parser("export-meta"); p.add_argument("--platform", required=True); p.add_argument("--renderer-asset", required=True); p.add_argument("--image-name", default=""); p.add_argument("--gpu-runtime-commit", default=""); p.add_argument("--output", required=True); p.set_defaults(func=cmd_export_meta)
    p.add_argument("--candidate-m161", action="store_true")
    p = sub.add_parser("web-manifest"); p.add_argument("--source-root", required=True); p.add_argument("--build-dir", required=True); p.add_argument("--executable", required=True); p.add_argument("--unit-manifest", required=True); p.add_argument("--output-dir", required=True); p.add_argument("--ownership-build-dir", required=True); p.add_argument("--entry-prefix", action="append"); p.add_argument("--kept-target", action="append"); p.set_defaults(func=cmd_web_manifest)
    p = sub.add_parser("js-manifest"); p.add_argument("--source-root", required=True); p.add_argument("--unit", default="design-import"); p.add_argument("--output", required=True); p.set_defaults(func=cmd_js_manifest)
    p = sub.add_parser("gate"); p.add_argument("--manifest", action="append", required=True); p.add_argument("--allow", action="append", default=[]); p.add_argument("--allow-include-edge", action="append", default=[], type=_include_edge); p.add_argument("--allow-include-prefix", action="append", default=[]); p.add_argument("--allow-root-prefix", action="append", default=[]); p.add_argument("--allowlist"); p.add_argument("--generate", action="store_true"); p.add_argument("--source-root"); p.add_argument("--build-dir"); p.add_argument("--target", action="append"); p.add_argument("--unit-manifest"); p.set_defaults(func=cmd_gate, report_only=False)
    p = sub.add_parser("report"); p.add_argument("--manifest", action="append", required=True); p.add_argument("--allow", action="append", default=[]); p.add_argument("--allow-include-edge", action="append", default=[], type=_include_edge); p.add_argument("--allow-include-prefix", action="append", default=[]); p.add_argument("--allow-root-prefix", action="append", default=[]); p.add_argument("--allowlist"); p.add_argument("--generate", action="store_true"); p.add_argument("--source-root"); p.add_argument("--build-dir"); p.add_argument("--target", action="append"); p.add_argument("--unit-manifest"); p.set_defaults(func=cmd_gate, report_only=True)
    p = sub.add_parser("export"); p.add_argument("--repo", required=True); p.add_argument("--manifest", action="append", required=True); p.add_argument("--unit-name", action="append", default=[]); p.add_argument("--pulp-sha", required=True); p.add_argument("--output", required=True); p.add_argument("--landing"); p.add_argument("--mirror-root", default="mirror"); p.add_argument("--mirror-ref", default="refs/heads/mirror/pulp-framework"); p.add_argument("--dry-run", action="store_true"); p.add_argument("--rename-map", type=json.loads, default=None); p.add_argument("--cpu-only-unit", action="append", default=[]); p.set_defaults(func=cmd_export)
    p = sub.add_parser("mentions"); p.add_argument("--source-root", required=True); p.add_argument("--build-dir", required=True); p.add_argument("--unit-manifest", required=True); p.add_argument("--unit", action="append", required=True); p.set_defaults(func=cmd_mentions)
    p = sub.add_parser("export-check"); p.add_argument("--source-root", required=True); p.add_argument("--build-dir", required=True); p.add_argument("--unit-manifest", required=True); p.add_argument("--unit", action="append", required=True); p.set_defaults(func=cmd_export_check)
    p = sub.add_parser("verify"); p.add_argument("--receipt", required=True); p.add_argument("--mirror", required=True); p.set_defaults(func=cmd_verify)
    args = parser.parse_args()
    return args.func(args)

if __name__ == "__main__":
    raise SystemExit(main())
