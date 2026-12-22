#!/usr/bin/env python3
"""Fetch the prebuilt Skia release asset for the release-cli workflow.

Reads the per-platform URL + sha256 from `tools/deps/manifest.json` and
unpacks the archive into `external/skia-build/` so that `FindSkia.cmake`
locates `libskia.a` at `external/skia-build/build/<platform>-gpu/lib/Release/`.

This step is the root fix for pulp #1817: prior to this script, the
release workflow shipped SDK tarballs with **zero** Skia binaries
because `.gitattributes` declared them LFS-tracked but they were never
committed. CMake's `FindSkia.cmake` therefore set `PULP_HAS_SKIA=FALSE`,
the entire `MacGpuWindowHost` translation unit was `#ifdef`'d out, and
every SDK consumer passing `use_gpu=true` silently fell back to the
CoreGraphics CPU path.

Usage:
    python3 tools/scripts/fetch_skia_for_release.py <matrix-platform>
    python3 tools/scripts/fetch_skia_for_release.py <matrix-platform> \
        --cache-root ~/.cache/pulp/skia --cache-lock-timeout 300

`--cache-root` is the host/worktree mode: it resolves an immutable
`<platform>-<asset-sha256>-receipt-v3` generation, downloads into private sibling staging,
and atomically renames the validated generation into place. Release workflows
continue to use the default or explicit `--dest` mode for isolated matrix trees.

Where `<matrix-platform>` is one of the release-cli.yml matrix values:
    darwin-arm64, darwin-x64, darwin-universal, linux-x64, linux-arm64,
    windows-x64, windows-arm64, android-arm64-v8a, android-x86_64,
    ios-device-arm64, ios-simulator-arm64-x86_64, wasm

iOS slices intentionally keep the per-arch subdir under
`build/ios-gpu/lib/Release/` (device-arm64, simulator-arm64,
simulator-x86_64) so the device and simulator zips can co-exist in one
unpack tree. FindSkia.cmake selects the right subdir based on the
active SDK.

If the manifest has no asset for the requested platform (e.g. windows-*),
the script exits 0 with a message — those platforms keep their current
CG-only behavior until skia-builder publishes assets for them. Platforms
that DO have assets must succeed (sha256 verified + expected library on
disk) or the script exits non-zero.

This script intentionally avoids stderr-only output so the workflow log
shows progress on stdout for either bash or PowerShell.

### Skia-builder zip layout (pulp #1962)

Earlier skia-builder chrome/* releases unpacked libs flat under
`build/<plat>-gpu/lib/Release/libskia.a`. Starting in the chrome/m144
series (the pinned release for Pulp), libs ship under an **arch
subdirectory** — e.g. `build/mac-gpu/lib/Release/arm64/libskia.a` and
`build/linux-gpu/lib/Release/x64/libskia.a`. This regression caused
release-cli to fail for v0.95.0..v0.97.0 with `expected library not
found at <flat path> after unpack`, leaving every SDK/CLI release after
v0.94.0 unpublished.

Fix: after extracting, if the libraries are in an arch subdir, move
them up to the flat `Release/` directory so `FindSkia.cmake`'s existing
`${SKIA_DIR}/build/<plat>-gpu/lib/Release` probe (line 61) finds them
without further changes. This keeps the FindSkia surface stable for
both fresh release-cli unpacks AND existing local checkouts that were
arranged manually.
"""
from __future__ import annotations

from contextlib import contextmanager
from contextvars import ContextVar
import hashlib
import json
import math
import os
import re
import shutil
import socket
import sys
import tempfile
import time
import http.client
import urllib.error
import urllib.request
import zipfile
from pathlib import Path, PurePosixPath, PureWindowsPath
try:
    import download_retry
except ImportError:  # imported as tools.scripts.*, or loaded by path
    try:
        from tools.scripts import download_retry
    except ImportError:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import download_retry
try:
    from process_liveness import pid_alive
except ImportError:  # imported as tools.scripts.*, or copied without its sibling
    try:
        from tools.scripts.process_liveness import pid_alive
    except ImportError:
        def pid_alive(pid):  # type: ignore[no-redef]
            """No probe available: say "unknown", so a lock is never judged stale."""
            return None

# Matrix platform (release-cli.yml) → manifest release_assets key.
# Matrix uses `darwin-*` and `windows-*`; manifest uses `mac-*` and `win-*`.
MATRIX_TO_MANIFEST = {
    "darwin-arm64": "mac-arm64",
    # Both thin macOS platforms resolve the universal archive (see the manifest
    # keys): gpu-runtime's renderer lock pins that one macOS asset's Dawn.
    "darwin-x64": "mac-x86_64",
    "darwin-universal": "mac-universal",  # fat arm64+x86_64 mac slice (G3)
    "linux-x64": "linux-x64",
    "linux-arm64": "linux-arm64",
    "windows-x64": "win-x64",
    "windows-arm64": "win-arm64",
    "android-arm64-v8a": "android-arm64-v8a",
    "android-x86_64": "android-x86_64",
    # iOS device + simulator slices share the build/ios-gpu/lib/Release/
    # tree but keep their arch subdir intact (see expected_library_path
    # and the post-unpack flatten guard).
    "ios-device-arm64": "ios-device-arm64",
    "ios-simulator-arm64-x86_64": "ios-simulator-arm64-x86_64",
    # Emscripten/wasm slice. Ganesh + WebGL2 (no Dawn, no Graphite); libs ship
    # flat under build/wasm-gpu/lib/Release/, so the flatten step is a no-op.
    "wasm": "wasm-wasm32",
}

# Matrix platform -> archive layout under build/. Keep this table aligned with
# FindSkia.cmake so every selector has one explicit materialized library path.
_PLATFORM_LAYOUT = {
    "darwin-arm64": ("mac-gpu", "libskia.a", ""),
    "darwin-x64": ("mac-gpu", "libskia.a", ""),
    "darwin-universal": ("mac-gpu", "libskia.a", ""),
    "linux-x64": ("linux-gpu", "libskia.a", ""),
    "linux-arm64": ("linux-gpu", "libskia.a", ""),
    "windows-x64": ("win-gpu", "skia.lib", ""),
    "windows-arm64": ("win-gpu", "skia.lib", "arm64"),
    "android-arm64-v8a": ("android-gpu", "libskia.a", ""),
    "android-x86_64": ("android-gpu-x86_64", "libskia.a", ""),
    "wasm": ("wasm-gpu", "libskia.a", ""),
    "ios-device-arm64": ("ios-gpu", "libskia.a", "device-arm64"),
    "ios-simulator-arm64-x86_64": ("ios-gpu", "libskia.a", "simulator-arm64"),
}

# iOS keeps its per-arch subdir under Release/ (device-arm64,
# simulator-arm64, simulator-x86_64) because flattening would collide
# library names across slices. Windows ARM64 keeps `arm64/` because
# FindSkia.cmake selects that slice by target architecture and refuses the
# flat path, so an ARM64 configure can never pick up x64 archives; flattening
# it made every windows-arm64 release leg fail configure ("Windows ARM64
# archive slice is missing"). The flatten step below is skipped for any
# matrix entry in this set.
_PRESERVE_ARCH_SUBDIR = {
    "ios-device-arm64",
    "ios-simulator-arm64-x86_64",
    "windows-arm64",
}

# Each main() invocation owns only the unique archives it creates. This keeps
# recursive keyed-cache publication and concurrent processes isolated while
# guaranteeing cleanup from one outer finally on every return or exception.
_ACTIVE_ARCHIVES: ContextVar[list[Path] | None] = ContextVar(
    "skia_active_archives", default=None
)


def validate_windows_arm64_toolchain_receipt(dest: Path) -> None:
    """Require authenticated MSVC provenance for the native ARM64 archive.

    The ARM64 Skia/Dawn libraries are static and intentionally leave MSVC STL
    ``__std_*`` helpers for the consumer linker.  An archive produced by a
    newer STL therefore cannot be consumed safely by an older Windows guest.
    Reject the archive while fetching it when its receipt is missing or still
    contains the builder's ``unknown`` placeholders; otherwise the eventual
    Spectr link failure is both late and misleading.
    """
    receipt_path = dest / "build" / "win-gpu" / "msvc-toolchain.json"
    if not receipt_path.is_file():
        raise ValueError(
            "Windows ARM64 Skia archive is missing build/win-gpu/msvc-toolchain.json"
        )
    try:
        receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise ValueError(f"invalid Windows ARM64 Skia toolchain receipt: {error}") from error
    target = receipt.get("target") or {}
    producer = receipt.get("producer") or {}
    if target.get("platform") != "windows" or target.get("architecture") != "arm64":
        raise ValueError(
            "Windows ARM64 Skia archive toolchain receipt does not identify native ARM64"
        )
    required = {
        "producer.msvc_toolset_version": producer.get("msvc_toolset_version"),
        "producer.windows_sdk_version": producer.get("windows_sdk_version"),
        "producer.skia_gn_compiler.version": (producer.get("skia_gn_compiler") or {}).get("version"),
        "producer.dawn_cmake_compiler.version": (producer.get("dawn_cmake_compiler") or {}).get("version"),
    }
    invalid = [name for name, value in required.items()
               if not isinstance(value, str) or not value.strip()
               or re.search(r"unknown|error|no input files|not found", value, re.IGNORECASE)]
    if invalid:
        raise ValueError(
            "Windows ARM64 Skia archive has unproven MSVC/STL provenance: "
            + ", ".join(invalid)
        )


@contextmanager
def cache_lock(dest_root: str, timeout_secs: float):
    """Serialize publication into one cache root with bounded stale recovery."""
    dest = Path(dest_root).absolute()
    dest.parent.mkdir(parents=True, exist_ok=True)
    lock_dir = dest.parent / f".{dest.name}.fetch.lock"
    owner_path = lock_dir / "owner.json"
    deadline = time.monotonic() + timeout_secs
    owner = {"pid": os.getpid(), "host": socket.gethostname(), "dest": str(dest)}
    while True:
        try:
            lock_dir.mkdir()
            try:
                owner_path.write_text(json.dumps(owner, sort_keys=True) + "\n", encoding="utf-8")
            except OSError:
                lock_dir.rmdir()
                raise
            break
        except FileExistsError:
            stale = False
            try:
                current = json.loads(owner_path.read_text(encoding="utf-8"))
                if current.get("host") == socket.gethostname():
                    if pid_alive(int(current["pid"])) is False:
                        stale = True
            except (OSError, ValueError, KeyError, json.JSONDecodeError):
                # The owner may still be writing. Only treat an unreadable lock
                # as stale after the entire bounded wait has elapsed.
                stale = time.monotonic() >= deadline
            if stale:
                try:
                    owner_path.unlink(missing_ok=True)
                    lock_dir.rmdir()
                    continue
                except OSError:
                    pass
            if time.monotonic() >= deadline:
                raise TimeoutError(
                    f"timed out after {timeout_secs:g}s waiting for Skia cache lock {lock_dir}"
                )
            time.sleep(0.1)
    try:
        yield
    finally:
        try:
            owner_path.unlink(missing_ok=True)
            lock_dir.rmdir()
        except OSError as error:
            print(f"WARNING: could not release Skia cache lock {lock_dir}: {error}", file=sys.stderr)


CANDIDATE_RELEASE = "chrome/m161-attested.3"
CANDIDATE_RECORD = "tools/deps/render-toolchain-candidate.json"
CANDIDATE_SKIA_COMMIT = "140960a2cd66c39054175e602f777a818bc24432"
CANDIDATE_DAWN_COMMIT = "34b40be8613254ef6e726db2c1f856707f9fbfb5"
CANDIDATE_ARCHIVES = {
    "darwin-arm64": "mac-universal",
    "linux-x64": "linux-x64",
    "linux-arm64": "linux-arm64",
    "windows-x64": "win-x64",
    "windows-arm64": "win-arm64",
    "android-arm64-v8a": "android-arm64-v8a",
    "android-x86_64": "android-x86_64",
    "ios-device-arm64": "ios-device-arm64",
    "ios-simulator-arm64": "ios-simulator-arm64-x86_64",
}
# Candidate workflow keys are user-facing matrix names. The simulator archive
# uses the canonical release selector for cache and staged-fetch operations.
CANDIDATE_SKIA_SELECTORS = {
    "darwin-arm64": "darwin-arm64",
    "linux-x64": "linux-x64",
    "linux-arm64": "linux-arm64",
    "windows-x64": "windows-x64",
    "windows-arm64": "windows-arm64",
    "android-arm64-v8a": "android-arm64-v8a",
    "android-x86_64": "android-x86_64",
    "ios-device-arm64": "ios-device-arm64",
    "ios-simulator-arm64": "ios-simulator-arm64-x86_64",
    "ios-simulator-arm64-x86_64": "ios-simulator-arm64-x86_64",
}
# The CLI also accepts the canonical selector emitted by the workflow.
CANDIDATE_ARCHIVES["ios-simulator-arm64-x86_64"] = CANDIDATE_ARCHIVES["ios-simulator-arm64"]
CANDIDATE_ASSET_SHA256 = {
    "mac-arm64": "e9ea44a53827884fea838ff6603e6a7203b4c9002855f5729f99d3b9fbbc92dc",
    "linux-x64": "160e69ee2e39e7ad1cdd538564cc5625c08fdb28f160fa4bf27a209846bc35fd",
    "linux-arm64": "28bb03d51d36288418de67f93c48e8102bbd0127b29bd8b2e7dc81d32c71388c",
    "win-x64": "57436033c670e1fe42155046e16cc2c1e40bb59ffbb9b8ddad1770ac96753883",
    "win-arm64": "e0c9cd3f7cd96adebee32e4ea02e89a5028be66e62d96a4fce0c79c2e68a8d87",
    "android-arm64-v8a": "3937ef24b187020a5dfa46fea6c0412b7c11eb277d32676a607afee543039d65",
    "android-x86_64": "a912b1b6c70b5acdc8220834940a918f9ccf199b7645d5e3aa739b44844c9162",
    "ios-device-arm64": "bd775440cc435c490d7447bf5168a773e11680f62d125e6ce6df550c242ef123",
    "ios-simulator-arm64-x86_64": "9eaeac48f387c4751bb2920735b010eb6b3471d9854b11728bd401ac457b60c6",
}
CANDIDATE_EXPORT_KEYS = {
    "darwin-arm64": "macos-arm64",
    **{platform: platform for platform in CANDIDATE_SKIA_SELECTORS if platform != "darwin-arm64"},
    "ios-simulator-arm64-x86_64": "ios-simulator-arm64",
}
CANDIDATE_WORKFLOW_KEYS = {
    platform: platform for platform in CANDIDATE_SKIA_SELECTORS
}
CANDIDATE_WORKFLOW_KEYS["ios-simulator-arm64-x86_64"] = "ios-simulator-arm64"


def _unique_candidate_fields(pairs: list[tuple[str, object]]) -> dict:
    fields = {}
    for name, value in pairs:
        if name in fields:
            raise ValueError(f"duplicate candidate field {name!r}")
        fields[name] = value
    return fields


def candidate_renderer(matrix_platform: str, source_root: Path = Path(".")) -> dict:
    """Resolve one platform in the checked-in M161 candidate record."""
    selector = CANDIDATE_SKIA_SELECTORS.get(matrix_platform, matrix_platform)
    key = MATRIX_TO_MANIFEST.get(selector)
    archive = CANDIDATE_ARCHIVES.get(matrix_platform)
    if archive is None:
        raise ValueError(f"M161 candidate closures do not support {matrix_platform!r}")
    try:
        record = json.loads((source_root / CANDIDATE_RECORD).read_text(encoding="utf-8"),
                            object_pairs_hook=_unique_candidate_fields)
        skia = record["skia"]
        asset = skia["release_assets"][key]
        if type(record["schema"]) is not int or record["schema"] != 1:
            raise ValueError("expected schema 1")
        if skia["release_tag"] != CANDIDATE_RELEASE:
            raise ValueError(f"expected release {CANDIDATE_RELEASE}")
        for field in ("skia_commit", "built_dawn"):
            if not re.fullmatch(r"[0-9a-f]{40}", skia[field]):
                raise ValueError(f"invalid {field}")
        if skia["skia_commit"] != CANDIDATE_SKIA_COMMIT or skia["built_dawn"] != CANDIDATE_DAWN_COMMIT:
            raise ValueError("candidate source revisions do not match M161")
        name = f"skia-build-{archive}-gpu-release.zip"
        url = f"https://github.com/danielraffel/skia-builder/releases/download/{CANDIDATE_RELEASE}/{name}"
        if asset["url"] != url or asset["sha256"] != CANDIDATE_ASSET_SHA256[key]:
            raise ValueError(f"invalid M161 archive pin for {key}")
    except (OSError, KeyError, TypeError, ValueError) as error:
        raise ValueError(f"{CANDIDATE_RECORD}: {error}") from error
    return {"release_tag": CANDIDATE_RELEASE, "skia_commit": skia["skia_commit"],
            "built_dawn": skia["built_dawn"], "asset": asset}


def manifest_asset(matrix_platform: str, source_root: Path = Path("."),
                   *, candidate_m161: bool = False,
                   closure_m161: bool = False) -> tuple[str, dict[str, str] | None]:
    """Return the manifest key and exact release asset for one matrix platform."""
    if candidate_m161:
        renderer = candidate_renderer(matrix_platform, source_root)
        selector = CANDIDATE_SKIA_SELECTORS.get(matrix_platform, matrix_platform)
        return MATRIX_TO_MANIFEST[selector], renderer["asset"]
    manifest_key = MATRIX_TO_MANIFEST[matrix_platform]
    manifest_path = source_root / "tools/deps/manifest.json"
    if not manifest_path.is_file():
        raise ValueError(f"{manifest_path} not found (run from repo root)")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if (closure_m161 and matrix_platform == "darwin-arm64" and
            manifest.get("render_toolchain_candidates", {}).get("chrome/m161") and
            (source_root / CANDIDATE_RECORD).is_file()):
        renderer = candidate_renderer(matrix_platform, source_root)
        return MATRIX_TO_MANIFEST[matrix_platform], renderer["asset"]
    skia_entry = next(
        (entry for entry in manifest.get("dependencies", [])
         if isinstance(entry, dict) and entry.get("name", "").lower() == "skia"),
        None,
    )
    if skia_entry is None:
        raise ValueError("no 'Skia' dependency entry in manifest.json")
    return manifest_key, skia_entry.get("determinism", {}).get("release_assets", {}).get(manifest_key)


RECEIPT_SCHEMA_VERSION = 3


def keyed_cache_dest(cache_root: str, matrix_platform: str, asset_sha: str) -> Path:
    """Immutable cache generation selected by platform and exact asset identity."""
    if not re.fullmatch(r"[0-9a-fA-F]{64}", asset_sha):
        raise ValueError("cache asset SHA-256 must contain exactly 64 hexadecimal characters")
    # Receipt format is part of the immutable generation identity. Adding a
    # stronger validator must publish beside old generations, never mutate one
    # that an active compiler may still have open.
    return Path(cache_root).absolute() / (
        f"{matrix_platform}-{asset_sha.lower()}-receipt-v{RECEIPT_SCHEMA_VERSION}"
    )


_ASSET_STAMP = ".skia-asset-sha256"
GENERATION_RECEIPT = ".skia-generation-manifest.json"
_GENERATION_RECEIPT_TMP = GENERATION_RECEIPT + ".tmp"
SOURCE_ARCHIVE = ".skia-source-archive.zip"


def _file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _generation_payload(
    dest: Path, archive_roots: set[str] | None = None
) -> list[dict[str, str | int]]:
    """Describe every extracted provider file, rejecting symlink substitution.

    Legacy checkout materializations may make only ``build`` a symlink to the
    machine-local shared provider tree. Seal the resolved tree under the logical
    ``build/`` prefix, while immutable keyed generations still reject every
    symlink (including nested links in the shared tree).
    """
    entries: list[dict[str, str | int]] = []

    def append_tree(root: Path, logical_prefix: Path | None = None) -> None:
        for path in sorted(root.rglob("*")):
            if path.is_symlink():
                raise ValueError(f"Skia generation contains symlink: {path}")
            if not path.is_file() or path.name in {
                _ASSET_STAMP, GENERATION_RECEIPT, _GENERATION_RECEIPT_TMP,
                SOURCE_ARCHIVE,
            }:
                continue
            relative = path.relative_to(root)
            logical = relative if logical_prefix is None else logical_prefix / relative
            entries.append({
                "path": logical.as_posix(),
                "sha256": _file_sha256(path),
                "size": path.stat().st_size,
            })

    excluded = {_ASSET_STAMP, GENERATION_RECEIPT, _GENERATION_RECEIPT_TMP,
                SOURCE_ARCHIVE}
    selected_roots = archive_roots or {
        child.name for child in dest.iterdir() if child.name not in excluded
    }
    for name in sorted(selected_roots):
        entry = dest / name
        if entry.is_symlink():
            if name != "build":
                raise ValueError(f"Skia generation contains symlink: {entry}")
            resolved = entry.resolve(strict=True)
            if not resolved.is_dir():
                raise ValueError(
                    f"Skia build symlink does not resolve to a directory: {entry}"
                )
            append_tree(resolved, Path(name))
        elif entry.is_dir():
            append_tree(entry, Path(name))
        elif entry.is_file():
            entries.append({
                "path": name,
                "sha256": _file_sha256(entry),
                "size": entry.stat().st_size,
            })
        else:
            raise ValueError(f"Skia generation archive root is missing: {entry}")
    # ``Path`` ordering follows the host filesystem flavour. In particular,
    # Windows compares paths case-insensitively, while the authenticated ZIP
    # payload below is ordered by case-sensitive POSIX member names. Canonicalize
    # the serialized path strings so identical trees seal identically on every
    # host.
    return _canonical_generation_payload(entries)


def _canonical_generation_payload(
    entries: list[dict[str, str | int]],
) -> list[dict[str, str | int]]:
    return sorted(entries, key=lambda item: str(item["path"]))


def write_generation_receipt(dest: Path, matrix_platform: str, asset_sha: str) -> None:
    """Seal the extracted provider tree before it becomes a reusable warm hit."""
    archive_payload = _archive_generation_payload(dest / SOURCE_ARCHIVE, matrix_platform)
    archive_roots = sorted({PurePosixPath(str(item["path"])).parts[0]
                            for item in archive_payload})
    disk_payload = _generation_payload(dest, set(archive_roots))
    if disk_payload != archive_payload:
        raise ValueError("extracted Skia payload differs from authenticated source archive")
    receipt = {
        "schema_version": RECEIPT_SCHEMA_VERSION,
        "platform": matrix_platform,
        "asset_sha256": asset_sha,
        "archive_roots": archive_roots,
        "files": disk_payload,
    }
    path = dest / GENERATION_RECEIPT
    temporary = dest / _GENERATION_RECEIPT_TMP
    temporary.unlink(missing_ok=True)
    temporary.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(temporary, path)


def _archive_generation_payload(
    archive_path: Path, matrix_platform: str
) -> list[dict[str, str | int]]:
    """Derive the normalized provider payload from the trusted source archive."""
    release_dir = expected_library_path(matrix_platform, ".").parent.as_posix().removeprefix("./")
    entries: dict[str, dict[str, str | int]] = {}
    with zipfile.ZipFile(archive_path) as archive:
        file_names = {
            PurePosixPath(info.filename.replace("\\", "/")).as_posix()
            for info in archive.infolist()
            if not info.is_dir()
        }
        expected_library = expected_library_path(
            matrix_platform, "."
        ).as_posix().removeprefix("./")
        flatten_arch_subdirs = expected_library not in file_names
        for info in archive.infolist():
            if info.is_dir():
                continue
            raw_path = PurePosixPath(info.filename.replace("\\", "/"))
            parts = raw_path.parts
            release_parts = PurePosixPath(release_dir).parts
            logical = raw_path
            if (matrix_platform not in _PRESERVE_ARCH_SUBDIR
                    and flatten_arch_subdirs):
                tail = parts[len(release_parts):] if parts[:len(release_parts)] == release_parts else ()
                if len(tail) == 2:
                    flat = PurePosixPath(*release_parts, tail[1])
                    if flat.as_posix() not in file_names:
                        logical = flat
            digest = hashlib.sha256()
            size = 0
            with archive.open(info) as source:
                for chunk in iter(lambda: source.read(1024 * 1024), b""):
                    digest.update(chunk)
                    size += len(chunk)
            key = logical.as_posix()
            if key in entries:
                raise ValueError(f"archive normalizes multiple files to {key}")
            entries[key] = {"path": key, "sha256": digest.hexdigest(), "size": size}
    return _canonical_generation_payload(list(entries.values()))


def generation_receipt_valid(dest: Path, matrix_platform: str, asset_sha: str) -> bool:
    path = dest / GENERATION_RECEIPT
    archive_path = dest / SOURCE_ARCHIVE
    try:
        if _file_sha256(archive_path) != asset_sha:
            return False
        archive_payload = _archive_generation_payload(archive_path, matrix_platform)
        archive_roots = sorted({PurePosixPath(str(item["path"])).parts[0]
                                for item in archive_payload})
        disk_payload = _generation_payload(dest, set(archive_roots))
        receipt = json.loads(path.read_text(encoding="utf-8"))
        return (
            receipt.get("schema_version") == RECEIPT_SCHEMA_VERSION
            and receipt.get("platform") == matrix_platform
            and receipt.get("asset_sha256") == asset_sha
            and receipt.get("archive_roots") == archive_roots
            and receipt.get("files") == disk_payload
            and disk_payload == archive_payload
        )
    except (OSError, ValueError, zipfile.BadZipFile, json.JSONDecodeError):
        return False


def cache_generation_valid(dest: Path, matrix_platform: str, expected_sha: str) -> bool:
    stamp = dest / _ASSET_STAMP
    try:
        if matrix_platform == "windows-arm64":
            # A predicate: a cold or unproven generation is simply not valid,
            # so the caller fetches. The fetch itself refuses a bad receipt
            # with a named error before anything is published.
            try:
                validate_windows_arm64_toolchain_receipt(dest)
            except ValueError:
                return False
        return (cache_generation_materialized(dest, matrix_platform) and stamp.is_file()
                and stamp.read_text(encoding="utf-8").strip() == expected_sha
                and generation_receipt_valid(dest, matrix_platform, expected_sha))
    except OSError:
        return False


def cache_generation_materialized(dest: Path, matrix_platform: str) -> bool:
    expected_lib = expected_library_path(matrix_platform, str(dest))
    expected_dawn = expected_dawn_library_path(matrix_platform, str(dest))
    required = [expected_lib] + ([] if expected_dawn is None else [expected_dawn])
    return all(_materialized_archive(path) for path in required)


def _materialized_archive(path: Path) -> bool:
    """Reject absent/empty archives and Git LFS pointer placeholders."""
    if not path.is_file() or path.stat().st_size == 0:
        return False
    with path.open("rb") as archive:
        return not archive.read(128).startswith(
            b"version https://git-lfs.github.com/spec/v1"
        )


def _archive_member_target(dest: Path, member_name: str) -> Path:
    """Resolve one ZIP member beneath dest or reject path traversal."""
    posix_name = member_name.replace("\\", "/")
    relative = PurePosixPath(posix_name)
    if (not posix_name or relative.is_absolute() or ".." in relative.parts
            or PureWindowsPath(member_name).is_absolute()):
        raise ValueError(f"unsafe archive member path: {member_name!r}")
    target = dest.joinpath(*relative.parts)
    target_resolved = target.resolve(strict=False)
    allowed_root = dest.resolve()
    try:
        target_resolved.relative_to(allowed_root)
    except ValueError as error:
        raise ValueError(f"archive member escapes destination: {member_name!r}") from error
    return target


def publish_keyed_cache(matrix_platform: str, cache_root: str,
                        timeout_secs: float, expected_sha: str, *, candidate_m161: bool = False,
                        closure_m161: bool = False) -> int:
    """Build privately, validate, then atomically publish one immutable generation."""
    dest = keyed_cache_dest(cache_root, matrix_platform, expected_sha)
    # Immutable warm generations can be deep-verified concurrently. Only a
    # missing/invalid generation needs the publication lock; the lock owner
    # rechecks before creating anything.
    if cache_generation_valid(dest, matrix_platform, expected_sha):
        print(f"OK: immutable Skia cache generation ready at {dest}")
        return 0
    try:
        with cache_lock(str(dest), timeout_secs):
            if cache_generation_valid(dest, matrix_platform, expected_sha):
                print(f"OK: immutable Skia cache generation ready at {dest}")
                return 0
            if dest.exists():
                print(
                    f"ERROR: immutable Skia cache generation exists but is invalid: {dest}; "
                    "refusing in-place mutation while consumers may be bound to it. "
                    "Move that exact generation aside, then rerun the fetcher to republish it",
                    file=sys.stderr,
                )
                return 1
            dest.parent.mkdir(parents=True, exist_ok=True)
            stage = Path(tempfile.mkdtemp(prefix=f".{dest.name}.staging-", dir=dest.parent))
            try:
                baked = os.environ.pop("PULP_USE_BAKED_SKIA", None)
                inherited_skia = os.environ.pop("SKIA_DIR", None)
                try:
                    rc = main([sys.argv[0], matrix_platform, "--dest", str(stage)],
                              candidate_m161=candidate_m161, closure_m161=closure_m161)
                finally:
                    if baked is not None:
                        os.environ["PULP_USE_BAKED_SKIA"] = baked
                    if inherited_skia is not None:
                        os.environ["SKIA_DIR"] = inherited_skia
                if rc != 0 or not cache_generation_valid(stage, matrix_platform, expected_sha):
                    print("ERROR: private Skia cache staging failed validation", file=sys.stderr)
                    return 1
                # Same-parent rename is the publication boundary. Readers see
                # either no generation or the complete, validated generation.
                try:
                    stage.rename(dest)
                except FileExistsError:
                    if cache_generation_valid(dest, matrix_platform, expected_sha):
                        print(f"OK: concurrent publisher completed immutable cache at {dest}")
                        return 0
                    print(
                        f"ERROR: publication destination appeared invalid during rename: {dest}",
                        file=sys.stderr,
                    )
                    return 1
                print(f"OK: atomically published immutable Skia cache at {dest}")
                return 0
            finally:
                if stage.exists():
                    shutil.rmtree(stage)
    except TimeoutError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1

# Expected on-disk relative library path under external/skia-build/.
# Matches the layout produced by skia-builder release zips and probed by
# FindSkia.cmake's `${SKIA_DIR}/build/<plat>-gpu/lib/Release/` branch.
def expected_library_path(matrix_platform: str, dest_root: str = "external/skia-build") -> Path:
    try:
        plat_dir, lib_name, arch_subdir = _PLATFORM_LAYOUT[matrix_platform]
    except KeyError:
        raise SystemExit(f"unknown matrix platform: {matrix_platform!r}")
    parts = [dest_root, "build", plat_dir, "lib", "Release"]
    if arch_subdir:
        parts.append(arch_subdir)
    parts.append(lib_name)
    return Path(*parts)


def expected_dawn_library_path(
    matrix_platform: str, dest_root: str = "external/skia-build"
) -> Path | None:
    if matrix_platform == "wasm":
        return None
    skia = expected_library_path(matrix_platform, dest_root)
    dawn_name = "dawn_combined.lib" if matrix_platform.startswith("windows") else "libdawn_combined.a"
    return skia.with_name(dawn_name)


# Names the fallback layer below uses to decide what moves on to the next source.
_TRANSIENT_DOWNLOAD_ERRORS = download_retry.TRANSIENT_ERRORS
_DOWNLOAD_ATTEMPTS = download_retry.DEFAULT_ATTEMPTS


def download_release_asset(url: "str | urllib.request.Request",
                           zip_path: Path,
                           *,
                           attempts: int = download_retry.DEFAULT_ATTEMPTS,
                           sleep=time.sleep) -> None:
    """Download `url` into `zip_path` under the shared retry policy.

    The pinned Skia asset is a few hundred megabytes fetched from a release
    CDN, and a single 5xx on that request fails the required macOS gate and
    ejects the pull request from the merge queue. The policy lives in
    `download_retry`; the caller's sha256 check remains the authority on
    integrity.
    """
    download_retry.download(url, zip_path, attempts=attempts, sleep=sleep)


# The browser download URL and the REST API asset endpoint are served by
# different GitHub front ends, so an outage of one (a run of 504s on
# github.com/.../releases/download/) does not take the other down with it.
_RELEASE_DOWNLOAD_URL = re.compile(
    r"^https://github\.com/(?P<owner>[A-Za-z0-9_.-]+)/(?P<repo>[A-Za-z0-9_.-]+)"
    r"/releases/download/(?P<tag>.+)/(?P<name>[^/]+)$"
)
_GITHUB_API = "https://api.github.com"


class AssetDownloadError(RuntimeError):
    """Every source for the pinned asset failed; the message names each one."""


def _github_token() -> str | None:
    for name in ("GITHUB_TOKEN", "GH_TOKEN"):
        value = os.environ.get(name, "").strip()
        if value:
            return value
    return None


def _api_request(url: str, accept: str, token: str | None) -> urllib.request.Request:
    request = urllib.request.Request(url, headers={
        "Accept": accept,
        "User-Agent": "pulp-fetch-skia",
        "X-GitHub-Api-Version": "2022-11-28",
    })
    if token:
        # Unredirected: the asset endpoint answers with a redirect to a signed
        # storage URL, and the token must never travel to that host.
        request.add_unredirected_header("Authorization", f"Bearer {token}")
    return request


def download_via_github_api(url: str, zip_path: Path, *, sleep=None) -> str:
    """Fetch the same release asset through the REST API asset endpoint.

    Looks the release up by tag, picks the asset whose name matches the
    download URL, and downloads it with `Accept: application/octet-stream`.
    Uses GITHUB_TOKEN or GH_TOKEN when one is set and retries anonymously if
    the token is refused; the asset is public either way. Returns the API URL
    the bytes came from. The caller still checks the pinned SHA-256.
    """
    sleep = sleep or time.sleep
    match = _RELEASE_DOWNLOAD_URL.match(url)
    if match is None:
        raise ValueError(f"not a GitHub release download URL: {url}")
    owner, repo, tag, name = match.group("owner", "repo", "tag", "name")
    release_url = f"{_GITHUB_API}/repos/{owner}/{repo}/releases/tags/{tag}"
    token = _github_token()
    meta_path = zip_path.with_name(zip_path.name + ".release.json")
    try:
        try:
            download_release_asset(
                _api_request(release_url, "application/vnd.github+json", token),
                meta_path, sleep=sleep)
        except urllib.error.HTTPError as err:
            # 401: a stale token. 403: a job token without access to this
            # repository, or one whose own budget is spent. The asset is
            # public, so one anonymous retry is strictly better than failing.
            if not token or err.code not in (401, 403):
                raise
            token = None
            download_release_asset(
                _api_request(release_url, "application/vnd.github+json", None),
                meta_path, sleep=sleep)
        release = json.loads(meta_path.read_text(encoding="utf-8"))
    finally:
        meta_path.unlink(missing_ok=True)
    if not isinstance(release, dict):
        raise AssetDownloadError(
            f"release lookup for {tag!r} returned {type(release).__name__}, not an object")
    assets = release.get("assets")
    if not isinstance(assets, list):
        raise AssetDownloadError(f"release lookup for {tag!r} returned no asset list")
    asset_ids = [asset.get("id") for asset in assets
                 if isinstance(asset, dict) and asset.get("name") == name]
    if len(asset_ids) != 1 or not isinstance(asset_ids[0], int):
        raise AssetDownloadError(f"release {tag!r} has no single asset named {name!r}")
    asset_url = f"{_GITHUB_API}/repos/{owner}/{repo}/releases/assets/{asset_ids[0]}"
    download_release_asset(_api_request(asset_url, "application/octet-stream", token),
                           zip_path, sleep=sleep)
    return asset_url


def _describe_api_error(error: BaseException) -> str:
    """Name a GitHub API rate limit instead of reporting a bare 403/429."""
    if not isinstance(error, urllib.error.HTTPError) or error.code not in (403, 429):
        return str(error)
    headers = error.headers
    if headers is None:
        return str(error)
    remaining = headers.get("X-RateLimit-Remaining")
    retry_after = headers.get("Retry-After")
    if str(remaining).strip() != "0" and retry_after is None:
        return str(error)
    reset = headers.get("X-RateLimit-Reset")
    if reset is not None:
        try:
            when = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(int(str(reset).strip())))
        except (ValueError, OverflowError, OSError):
            when = str(reset)
        detail = f"resets at {when}"
    elif retry_after is not None:
        detail = f"retry after {str(retry_after).strip()}s"
    else:
        detail = "no reset time given"
    return (f"GitHub API rate limit reached (HTTP {error.code}; {detail}); "
            "an anonymous caller gets 60 requests per hour per IP")


def download_with_fallback(url: str, zip_path: Path, *, sleep=None) -> str:
    """Download the pinned asset, falling back to a second source.

    Order: the manifest's browser download URL (retried on 5xx, 429 and
    dropped connections), then, for a GitHub release URL, the REST API asset
    endpoint (same retries). A 4xx on the first source moves to the next at
    once. A local error such as a full disk is raised immediately, because
    another source would hit it too. Returns the URL that delivered the bytes;
    the caller verifies their SHA-256 exactly as it does for the first source.
    """
    sleep = sleep or time.sleep
    try:
        download_release_asset(url, zip_path, sleep=sleep)
        return url
    except (urllib.error.HTTPError, *_TRANSIENT_DOWNLOAD_ERRORS) as primary_error:
        if _RELEASE_DOWNLOAD_URL.match(url) is None:
            raise
        primary = primary_error
    print(f"  release download URL failed ({primary}); trying the GitHub API "
          "asset endpoint", flush=True)
    try:
        return download_via_github_api(url, zip_path, sleep=sleep)
    except (urllib.error.HTTPError, *_TRANSIENT_DOWNLOAD_ERRORS, AssetDownloadError,
            ValueError) as fallback_error:
        raise AssetDownloadError(
            "every Skia asset source failed: "
            f"release download URL {url}: {primary}; "
            f"GitHub API asset endpoint: {_describe_api_error(fallback_error)}"
        ) from fallback_error


def artifact_cache_blob(expected_sha: str) -> Path | None:
    """The host artifact cache's copy of the pinned archive, when one exists.

    A tartci gate VM may mount a read-only host directory and name it in
    TARTCI_ARTIFACT_CACHE; its `sha256/<hex>` entries are files whose SHA-256
    is their name. The digest looked up is the one the manifest already pins,
    and the caller still verifies the copied bytes, so the cache only decides
    where the bytes come from.
    """
    root = os.environ.get("TARTCI_ARTIFACT_CACHE", "").strip()
    if not root or not re.fullmatch(r"[0-9a-f]{64}", expected_sha):
        return None
    blob = Path(root) / "sha256" / expected_sha
    try:
        # A stale or disconnected share can raise EIO/ESTALE here rather than
        # report absence; either way there is nothing usable to copy.
        return blob if blob.is_file() else None
    except OSError:
        return None


def obtain_release_asset(url: str, zip_path: Path, expected_sha: str) -> str:
    """Fill `zip_path` with the pinned asset and return the SHA-256 it holds.

    Prefers the host artifact cache and downloads when the cache has no entry,
    cannot be read, or holds bytes that do not match the pin: the cache is an
    accelerator, and a bad entry must cost a download, never the build.
    """
    blob = artifact_cache_blob(expected_sha)
    if blob is not None:
        try:
            shutil.copyfile(blob, zip_path)
        except OSError as error:
            print(f"  host artifact cache unreadable ({error}); downloading instead")
        else:
            actual = _file_sha256(zip_path)
            if actual == expected_sha:
                print(f"Copied from host artifact cache: {blob} "
                      f"({zip_path.stat().st_size} bytes, no download)")
                return actual
            print(f"  host artifact cache entry {blob} hashes to {actual}; "
                  "downloading instead")
    source = download_with_fallback(url, zip_path)
    print(f"Downloaded {zip_path.stat().st_size} bytes from {source}")
    return _file_sha256(zip_path)


def _main(argv: list[str], *, candidate_m161: bool = False,
          closure_m161: bool = False) -> int:
    dest_root = "external/skia-build"
    args = argv[1:]
    candidate_flag = "--candidate-m161" in args
    closure_flag = "--closure-m161" in args
    if candidate_flag:
        args.remove("--candidate-m161")
    if closure_flag:
        args.remove("--closure-m161")
    candidate_m161 = candidate_m161 or candidate_flag
    closure_m161 = closure_m161 or closure_flag
    cache_root = None
    print_cache_dest = False
    validate_only = False
    if "--dest" in args:
        di = args.index("--dest")
        if di + 1 >= len(args):
            print(f"usage: {argv[0]} <matrix-platform> [--dest DIR]", file=sys.stderr)
            return 2
        dest_root = args[di + 1]
        del args[di:di + 2]
    if "--cache-root" in args:
        ci = args.index("--cache-root")
        if ci + 1 >= len(args):
            print(f"usage: {argv[0]} <matrix-platform> [--cache-root DIR]", file=sys.stderr)
            return 2
        cache_root = args[ci + 1]
        del args[ci:ci + 2]
    if "--print-cache-dest" in args:
        print_cache_dest = True
        args.remove("--print-cache-dest")
    if "--validate-only" in args:
        validate_only = True
        args.remove("--validate-only")
    if cache_root is not None and "--dest" in argv:
        print("ERROR: --cache-root and --dest are mutually exclusive", file=sys.stderr)
        return 2
    lock_timeout = None
    if "--cache-lock-timeout" in args:
        li = args.index("--cache-lock-timeout")
        if li + 1 >= len(args):
            print(f"usage: {argv[0]} <matrix-platform> [--dest DIR] [--cache-lock-timeout SECS]", file=sys.stderr)
            return 2
        try:
            lock_timeout = float(args[li + 1])
        except ValueError:
            print("ERROR: --cache-lock-timeout must be numeric", file=sys.stderr)
            return 2
        del args[li:li + 2]
        if not math.isfinite(lock_timeout) or lock_timeout <= 0:
            print("ERROR: --cache-lock-timeout must be finite and positive", file=sys.stderr)
            return 2
    if len(args) != 1:
        print(f"usage: {argv[0]} <matrix-platform> [--dest DIR]", file=sys.stderr)
        return 2
    matrix_platform = args[0]

    if candidate_flag and cache_root is None:
        print("ERROR: --candidate-m161 requires --cache-root", file=sys.stderr)
        return 2
    if candidate_m161 and matrix_platform not in CANDIDATE_ARCHIVES:
        print(f"ERROR: M161 candidate closures do not support {matrix_platform!r}", file=sys.stderr)
        return 2

    if candidate_m161:
        matrix_platform = CANDIDATE_SKIA_SELECTORS.get(matrix_platform, matrix_platform)

    if validate_only and cache_root is not None:
        print("ERROR: --validate-only requires an explicit --dest", file=sys.stderr)
        return 2

    if cache_root is not None:
        if matrix_platform not in MATRIX_TO_MANIFEST:
            print(f"ERROR: keyed cache requires a known platform: {matrix_platform}", file=sys.stderr)
            return 2
        try:
            _, keyed_asset = manifest_asset(matrix_platform, candidate_m161=candidate_m161,
                                            closure_m161=closure_m161)
        except (OSError, ValueError, json.JSONDecodeError) as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 1
        if keyed_asset is None:
            print(f"ERROR: keyed cache has no asset for {matrix_platform}", file=sys.stderr)
            return 1
        try:
            resolved = keyed_cache_dest(cache_root, matrix_platform, keyed_asset["sha256"])
        except (KeyError, ValueError) as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 1
        if print_cache_dest:
            print(resolved)
            return 0
        return publish_keyed_cache(
            matrix_platform, cache_root, lock_timeout or 300.0, keyed_asset["sha256"],
            candidate_m161=candidate_m161, closure_m161=closure_m161,
        )

    if lock_timeout is not None:
        try:
            with cache_lock(dest_root, lock_timeout):
                # Re-enter without the lock option. The current cache is
                # rechecked only after ownership is acquired, so a waiter sees
                # the first publisher's exact stamp/library and skips download.
                return main([argv[0], matrix_platform, "--dest", dest_root],
                            candidate_m161=candidate_m161)
        except TimeoutError as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 1

    if matrix_platform not in MATRIX_TO_MANIFEST:
        print(
            f"WARNING: unknown matrix platform {matrix_platform!r}; "
            f"known values are {sorted(MATRIX_TO_MANIFEST)}",
            file=sys.stderr,
        )
        return 0

    try:
        manifest_key, asset = manifest_asset(matrix_platform, candidate_m161=candidate_m161,
                                             closure_m161=closure_m161)
    except (OSError, ValueError, json.JSONDecodeError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    if asset is None:
        # Not every release-cli matrix platform has a published skia-builder
        # asset. windows-* is not currently published — those platforms
        # keep their existing CG-only behavior. Exit 0 so the workflow
        # step succeeds; PULP_REQUIRE_GPU_FOR_SDK must NOT be set for these
        # platforms (release-cli.yml gates it appropriately).
        print(
            f"INFO: no Skia release asset for matrix={matrix_platform} "
            f"(manifest key {manifest_key!r}); skipping fetch — this "
            f"platform will continue to build without GPU support."
        )
        return 0

    url = asset["url"]
    expected_sha = asset["sha256"]
    expected_lib = expected_library_path(matrix_platform, dest_root)

    if validate_only:
        if cache_generation_valid(Path(dest_root), matrix_platform, expected_sha):
            print(f"OK: complete pinned Skia/Dawn generation validated at {dest_root}")
            return 0
        print(
            f"ERROR: {dest_root} is not a complete materialized generation for "
            f"{matrix_platform} sha256 {expected_sha}",
            file=sys.stderr,
        )
        return 1

    print(f"Skia fetch: matrix={matrix_platform}, manifest={manifest_key}")
    print(f"  url: {url}")
    print(f"  sha256: {expected_sha}")
    print(f"  expected lib: {expected_lib}")

    # Opt-in baked-Skia short-circuit (PULP_USE_BAKED_SKIA — set ONLY by the
    # Tart VM runner golden, never by releases or clean GitHub runners). The
    # golden bakes Skia at $SKIA_DIR, so the workflow's fetch is redundant:
    # FindSkia.cmake reads $SKIA_DIR before the checkout's external/skia-build.
    # We skip the ~250-500 MiB download ONLY when the baked Skia's stamp matches
    # the current manifest pin — so a pin bump on a not-yet-rebaked golden falls
    # through to a normal fetch and is NEVER stuck on stale baked Skia. The same
    # stamp invariant as the dest guard below, applied to $SKIA_DIR.
    baked_dir = os.environ.get("SKIA_DIR", "").strip()
    if os.environ.get("PULP_USE_BAKED_SKIA") and baked_dir:
        baked_root = Path(baked_dir)
        if cache_generation_valid(baked_root, matrix_platform, expected_sha):
            print(
                f"OK: using baked Skia at {baked_dir} "
                f"(complete Skia/Dawn generation matches sha256 {expected_sha}); "
                "skipping fetch "
                f"(PULP_USE_BAKED_SKIA)"
            )
            return 0
        print(
            "PULP_USE_BAKED_SKIA set but baked Skia is missing or stale "
            "(stamp != current pin) — re-fetching the pinned asset."
        )

    # Idempotency stamp. A self-hosted CI runner checks out with
    # `clean: false`, so `external/skia-build/` persists between jobs;
    # re-downloading the ~250-500 MiB asset every build is wasteful. But a
    # naive "is libskia.a present?" guard is *wrong*: when
    # tools/deps/manifest.json bumps the pinned Skia asset, a stale local
    # library would silently shadow the new pin and CI would build against
    # the wrong Skia. The stamp records the sha256
    # actually unpacked here, so the download is skipped only when that
    # sha matches the current pin — a pin bump changes expected_sha, the
    # stamp no longer matches, and the asset is re-fetched.
    stamp_path = Path(dest_root) / _ASSET_STAMP
    if expected_lib.is_file():
        if cache_generation_valid(Path(dest_root), matrix_platform, expected_sha):
            print(
                f"OK: complete Skia/Dawn generation already unpacked from the pinned asset "
                f"(sha256 {expected_sha}); skipping download"
            )
            return 0
        if stamp_path.is_file():
            print(
                "Skia stamp does not match the pinned asset — the manifest "
                "pin changed since the last fetch; re-downloading."
            )
        else:
            print(
                "Skia libraries are present without a verified asset stamp; "
                "re-downloading the pinned archive instead of trusting "
                "checkout metadata."
            )

    zip_fd, zip_name = tempfile.mkstemp(prefix=".skia-release-asset-", suffix=".zip", dir=".")
    os.close(zip_fd)
    zip_path = Path(zip_name)
    archives = _ACTIVE_ARCHIVES.get()
    if archives is None:
        raise RuntimeError("Skia archive created outside the main() cleanup scope")
    archives.append(zip_path)
    print(f"Downloading -> {zip_path}")
    # Verify sha256 BEFORE unpacking.
    actual_sha = obtain_release_asset(url, zip_path, expected_sha)
    if actual_sha != expected_sha:
        print(
            f"ERROR: sha256 mismatch\n  expected: {expected_sha}\n  actual:   {actual_sha}",
            file=sys.stderr,
        )
        return 1
    print(f"sha256 verified: {actual_sha}")

    dest = Path(dest_root)
    try:
        with zipfile.ZipFile(zip_path) as archive:
            validation_root = dest.parent / f".{dest.name}.archive-validation-root"
            for member in archive.infolist():
                _archive_member_target(validation_root, member.filename)
    except ValueError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1

    # A direct refetch replaces every top-level tree supplied by the provider
    # archive. Otherwise files from the prior pin can survive and shadow the
    # new arch-subdir libraries. Preserve checkout-owned siblings such as
    # VERSION.md and the tracked source headers: current release assets contain
    # only build/, and deleting the entire default external/skia-build directory
    # would dirty the checkout without those files being restored by the ZIP.
    absolute_dest = dest.absolute()
    forbidden = {Path("/").absolute(), Path.cwd().absolute(), Path.home().absolute()}
    if absolute_dest in forbidden:
        print(f"ERROR: refusing to replace unsafe Skia destination {absolute_dest}", file=sys.stderr)
        return 1
    if dest.is_symlink():
        dest.unlink()
    dest.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(zip_path) as archive:
        archive_roots = {
            PurePosixPath(member.filename.replace("\\", "/")).parts[0]
            for member in archive.infolist()
            if PurePosixPath(member.filename.replace("\\", "/")).parts
        }
    for name in sorted(archive_roots):
        child = dest / name
        # A verified symlink-backed generation returned above. A refetch must
        # never unpack through an unverified/stale symlink and mutate a shared
        # cache in place; detach the checkout entry and materialize privately.
        if child.is_symlink() or child.is_file():
            child.unlink()
        elif child.exists():
            shutil.rmtree(child)
    for generated_name in (_ASSET_STAMP, GENERATION_RECEIPT,
                           _GENERATION_RECEIPT_TMP, SOURCE_ARCHIVE):
        (dest / generated_name).unlink(missing_ok=True)
    # Self-heal a corrupted warm cache: a dangling `build` symlink (its target
    # gone) makes mkdir see the path as both present (the link exists) and
    # unusable (a child cannot be created because the target is missing), which
    # aborts unpacking. Remove ONLY a broken link — a healthy cache is left
    # intact, so this costs nothing on a good runner.
    build_entry = dest / "build"
    if build_entry.is_symlink() and not build_entry.exists():
        build_entry.unlink()
    print(f"Unpacking -> {dest}")
    # Idempotent extract. A prior cache restore may already have populated the
    # destination tree; zipfile.extractall raises FileExistsError on a directory
    # member whose target already exists. Create directories with exist_ok and
    # overwrite files so unpacking over a warm/cached checkout succeeds.
    with zipfile.ZipFile(zip_path) as zf:
        validated_members = [
            (member, _archive_member_target(dest, member.filename))
            for member in zf.infolist()
        ]
        for member, target in validated_members:
            if member.is_dir():
                target.mkdir(parents=True, exist_ok=True)
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            with zf.open(member) as src, target.open("wb") as out:
                while True:
                    chunk = src.read(1024 * 1024)
                    if not chunk:
                        break
                    out.write(chunk)

    # Normalize skia-builder chrome/m144+ layout (pulp #1962).
    #
    # The expected library lives at:
    #   external/skia-build/build/<plat>-gpu/lib/Release/<lib>
    # but chrome/m144 zips place it one directory deeper, under an arch
    # subdir:
    #   external/skia-build/build/<plat>-gpu/lib/Release/<arch>/<lib>
    # Flatten that arch directory into Release/ so FindSkia.cmake's
    # existing layout probe matches without further changes.
    #
    # iOS and Windows ARM64 are the deliberate exceptions (see
    # _PRESERVE_ARCH_SUBDIR): expected_lib already points inside the arch
    # subdir, so the flatten loop must be skipped entirely.
    if matrix_platform in _PRESERVE_ARCH_SUBDIR:
        # Nothing to do — the upstream layout is exactly what FindSkia
        # expects. Drop into the sanity check below.
        pass
    elif not expected_lib.is_file():
        release_dir = expected_lib.parent
        if release_dir.is_dir():
            arch_subdirs = [p for p in release_dir.iterdir() if p.is_dir()]
            # Walk only direct subdirs of Release/ — the upstream layout
            # is exactly one arch level deep. Move every regular file
            # inside up to Release/, then drop the now-empty arch dir.
            for arch_dir in arch_subdirs:
                moved = 0
                for item in arch_dir.iterdir():
                    if item.is_file():
                        target = release_dir / item.name
                        # Refuse to clobber an already-flat duplicate.
                        if target.exists():
                            continue
                        item.rename(target)
                        moved += 1
                if moved:
                    print(
                        f"Flattened skia-builder arch layout: moved "
                        f"{moved} file(s) from {arch_dir} -> {release_dir}"
                    )
                # rmdir succeeds only if empty; that's exactly what we want.
                try:
                    arch_dir.rmdir()
                except OSError:
                    # Non-empty (e.g. obj/ subfolder) — leave in place.
                    pass

    # Sanity check the complete generation, not merely libskia. A missing,
    # empty, or LFS-placeholder Dawn archive is equally unusable and must not
    # receive a valid pin stamp.
    if not cache_generation_materialized(dest, matrix_platform):
        print(
            f"ERROR: expected materialized Skia/Dawn archives not found under "
            f"{dest_root} after unpack",
            file=sys.stderr,
        )
        # Help the human debug.
        print(f"Contents of {dest_root}/ (depth 3):", file=sys.stderr)
        for p in sorted(dest.rglob("*"))[:50]:
            print(f"  {p}", file=sys.stderr)
        return 1

    if matrix_platform == "windows-arm64":
        try:
            validate_windows_arm64_toolchain_receipt(dest)
        except ValueError as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 1

    # Retain the exact SHA-verified archive as the independent trust anchor.
    # Warm validation intentionally pays one bounded deep verification so
    # rewriting the adjacent receipt cannot bless a same-size poisoned shared
    # cache. The archive is excluded from installed SDKs but retained in host
    # and Tart cache generations where that integrity property is required.
    shutil.copyfile(zip_path, dest / SOURCE_ARCHIVE)

    # Seal the complete extracted tree as well as the archive identity. A
    # matching archive stamp alone cannot detect a later library/header swap.
    try:
        write_generation_receipt(dest, matrix_platform, expected_sha)
    except (OSError, ValueError) as error:
        print(f"ERROR: could not seal extracted Skia generation: {error}", file=sys.stderr)
        return 1

    # Record the asset identity last: readers never accept a generation before
    # both its extracted-file receipt and archive identity are durable.
    stamp_path.write_text(expected_sha + "\n", encoding="utf-8")

    print(f"OK: {expected_lib} present ({expected_lib.stat().st_size:,} bytes)")
    return 0


def main(argv: list[str], *, candidate_m161: bool = False,
         closure_m161: bool = False) -> int:
    """Run one fetch and unlink only its exact private archives on every exit."""
    archives: list[Path] = []
    token = _ACTIVE_ARCHIVES.set(archives)
    try:
        return _main(argv, candidate_m161=candidate_m161, closure_m161=closure_m161)
    finally:
        for archive in archives:
            archive.unlink(missing_ok=True)
        _ACTIVE_ARCHIVES.reset(token)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
