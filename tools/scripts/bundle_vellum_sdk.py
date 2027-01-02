#!/usr/bin/env python3
"""Verify and stage a darwin-arm64 Vellum SDK.

Two callers, one verifier:

* The darwin-arm64 release leg runs this after ``cmake --install`` with
  ``--prefix``; the installed ``PulpConfig.cmake`` hints
  ``share/pulp/vellum-sdk/<version>/sdk`` when it looks for the Vellum package.
* ``setup.sh`` and configure (tools/cmake/PulpVellumResolve.cmake) run it with
  ``--vellum pinned|latest|vX.Y.Z``. That mode stages into
  ``<prefix-root>/<tag>``, caches archives in ``--cache-dir``, and writes the
  chosen tag and SDK directory to ``--result`` as JSON.

``pinned`` uses pulp.lock's tag and ``sdk_digest``; a staged SDK whose digest
marker matches is used with no network access. Every download is checked
against the release's published SHA256SUMS, and a pinned download must also
match the lock.
"""
from __future__ import annotations

import argparse
import contextlib
import hashlib
import importlib.util
import json
import os
import re
import shutil
import stat
import sys
import tarfile
import tempfile
import time
import urllib.request
from pathlib import Path, PurePosixPath

RELEASE_MODULE = Path(__file__).resolve().parents[2] / "tools/deps/vellum_release.py"
sys.path.insert(0, str(RELEASE_MODULE.parent))
import pulp_lock  # noqa: E402
import vellum_release  # noqa: E402

HEX64 = re.compile(r"^[0-9a-f]{64}$")


def locked_sdk(path: Path, platform: str) -> tuple[str, dict]:
    lock = pulp_lock.load(path)  # rejects repeated keys
    if not isinstance(lock, dict) or lock.get("schema") != "pulp.lock.v2":
        raise ValueError(f"{path} has an invalid pulp.lock schema")
    vellum = lock.get("vellum")
    if not isinstance(vellum, dict):
        raise ValueError(f"{path} has no vellum object")
    platforms = vellum.get("sdk")
    if not isinstance(platforms, dict):
        raise ValueError(f"{path} vellum.sdk must be a platform map")
    if not re.fullmatch(r"wasm32|[a-z0-9]+(?:-[a-z0-9_]+)+", platform):
        raise ValueError(f"invalid Vellum SDK platform: {platform!r}")
    if platform not in platforms:
        raise ValueError(f"pulp.lock has no Vellum SDK for {platform}")
    sdk = platforms[platform]
    if not isinstance(sdk, dict):
        raise ValueError(f"{path} vellum.sdk.{platform} must be an object")
    return vellum["tag"], sdk


def _lock(path: Path, platform: str) -> tuple[str, str, str]:
    tag, sdk = locked_sdk(path, platform)
    digest, url = sdk.get("digest"), sdk.get("url")
    if (not isinstance(tag, str) or not isinstance(digest, str) or not HEX64.fullmatch(digest)
            or not isinstance(url, str) or not url.startswith("https://")):
        raise ValueError(f"{path} has an invalid Vellum tag, digest or https URL for {platform}")
    return tag, digest, url


def lock_manifest_digest(path: Path, platform: str) -> str:
    """Return the lock's anchor for the selected platform's staging manifest."""
    _, sdk = locked_sdk(path, platform)
    value = sdk.get("manifest_digest")
    if not isinstance(value, str) or not HEX64.fullmatch(value):
        raise vellum_release.Refusal(
            "pulp.lock has no valid vellum.sdk_manifest_digest, so a staged Vellum SDK's "
            "manifest cannot be anchored; fill it with tools/deps/pulp_lock_update.py --anchor-only")
    return value


def archive_name(tag: str, platform: str) -> str:
    return f"vellum-sdk-{tag.removeprefix('v')}-{platform}.tar.gz"


def resolve_archive(lock_path: Path, platform: str, archive: Path | None,
                    archive_dir: Path | None, fetch: bool = False) -> tuple[Path | None, str]:
    tag, digest, url = _lock(lock_path, platform)
    candidate = archive
    if candidate is None and archive_dir is not None:
        candidate = archive_dir / archive_name(tag, platform)
    if fetch and (candidate is None or not candidate.is_file()):
        if archive_dir is None:
            return None, f"missing Vellum SDK archive for {tag}; expected sha256 vellum.sdk_digest {digest}"
        archive_dir.mkdir(parents=True, exist_ok=True)
        candidate = archive_dir / archive_name(tag, platform)
        try:
            urllib.request.urlretrieve(url, candidate)
        except OSError as exc:
            return None, f"could not fetch Vellum SDK archive ({url}): {exc}; expected sha256 vellum.sdk_digest {digest}"
    if candidate is None or not candidate.is_file():
        return None, f"missing Vellum SDK archive for {tag}; expected sha256 vellum.sdk_digest {digest}"
    actual = hashlib.sha256(candidate.read_bytes()).hexdigest()
    if actual != digest:
        raise ValueError(
            f"Vellum SDK archive digest mismatch for vellum.sdk_digest: lock {digest}, file {actual}"
        )
    platform_problem = pulp_lock.archive_platform_error(candidate, platform)
    if platform_problem:
        raise ValueError(platform_problem)
    return candidate, digest


PUBLISH_PENDING = ".vellum-sdk-publish-pending"


def _publish_step() -> None:
    """Between the two publication renames; a test hook for interruption."""


def _canonical(name: str) -> Path:
    """Archive member name without "." segments or a leading "/"."""
    return Path(*[part for part in PurePosixPath(name).parts if part not in (".", "/")])


def _safe_extract(archive: Path, destination: Path, *, regular_only: bool = False) -> None:
    with tarfile.open(archive, "r:gz") as bundle:
        root = destination.resolve()
        members = bundle.getmembers()
        symlinks: set[Path] = set()
        names: set[str] = set()
        for member in members:
            if regular_only:
                name = member.name
                # Tar directory members commonly carry a trailing slash.  It
                # is metadata for extraction, not part of the canonical path
                # we compare or use for collision detection.
                canonical_name = name.rstrip("/") if member.isdir() else name
                if (not (member.isreg() or member.isdir()) or not canonical_name
                        or canonical_name != _canonical(canonical_name).as_posix()
                        or "\\" in name or canonical_name.casefold() in names):
                    raise ValueError(f"invalid or repeated web SDK member: {name!r}")
                names.add(canonical_name.casefold())
            target = (destination / member.name).resolve()
            if target != root and root not in target.parents:
                raise ValueError(f"archive member escapes destination: {member.name}")
            if ".." in PurePosixPath(member.name).parts:
                # A ".." segment can step back through a symlink member that
                # the ancestor check below compares by canonical name.
                raise ValueError(f"archive member name is not canonical: {member.name}")
            parts = _canonical(member.name).parts
            if any(Path(*parts[:index]) in symlinks for index in range(1, len(parts))):
                raise ValueError(f"archive member follows symlink: {member.name}")
            if not (member.isreg() or member.isdir() or member.issym() or member.islnk()):
                # Python < 3.12 has no extraction filter, so refuse device
                # files and FIFOs here on every interpreter.
                raise ValueError(f"archive member is not a regular file, directory or link: {member.name}")
            if member.islnk():
                # Tar hardlink names are rooted at the archive extraction root.
                link = (destination / member.linkname).resolve()
                if link != root and root not in link.parents:
                    raise ValueError(f"archive link escapes destination: {member.name}")
                if ".." in PurePosixPath(member.linkname).parts:
                    raise ValueError(f"archive hardlink name is not canonical: {member.name}")
                if _canonical(member.linkname) in symlinks:
                    raise ValueError(f"archive hardlink targets a symlink: {member.name}")
            elif member.issym():
                if ".." in PurePosixPath(member.linkname).parts or member.linkname.startswith("/"):
                    raise ValueError(f"archive symlink target is not canonical: {member.name}")
                link = (target.parent / member.linkname).resolve()
                if root not in link.parents and link != root:
                    raise ValueError(f"archive link escapes destination: {member.name}")
                symlinks.add(_canonical(member.name))
            if not member.issym():
                # Match the "data" filter on every interpreter: no setuid,
                # setgid or sticky bits, and no group/other write.
                member.mode &= 0o755
        if sys.version_info >= (3, 12):
            bundle.extractall(destination, members=members, filter="data")
        else:
            bundle.extractall(destination, members=members)
    normalise_modes(destination)


def normalise_modes(root: Path) -> None:
    """Drop group/other write and the setuid, setgid and sticky bits under <root>.

    The same modes on every interpreter: 3.12's "data" extraction filter already
    drops them, 3.11 keeps the archive's. Reuse refuses anything else.
    """
    for here, dirs, files in os.walk(root, followlinks=False):
        for name in [*dirs, *files]:
            path = Path(here) / name
            info = path.lstat()
            if not stat.S_ISLNK(info.st_mode) and info.st_mode & 0o7022:
                os.chmod(path, stat.S_IMODE(info.st_mode) & ~0o7022)


def _merge_notice(prefix: Path, vellum_root: Path) -> None:
    problem = notice_error(vellum_root)
    if problem:
        raise ValueError(problem)
    source = vellum_root / REQUIRED_NOTICE
    notice = prefix / "NOTICE.md"
    existing = notice.read_text(encoding="utf-8") if notice.exists() else ""
    text = source.read_text(encoding="utf-8").strip()
    marker = "## Vellum SDK"
    if marker not in existing:
        if existing and not existing.endswith("\n"):
            existing += "\n"
        existing += f"\n{marker}\n\n{text}\n"
        notice.write_text(existing, encoding="utf-8")


def installed_pinned_sdk(prefix: Path, tag: str, digest: str, manifest: str) -> bool:
    """Whether ``cmake --install`` already carried the verified pinned Vellum into <prefix>.

    An SDK installed from a tree built with PULP_UI_FROM_VELLUM_IN_TREE stages
    its own Vellum and records it in pulp-vellum-provenance.json. When that
    record is the verified pinned release, staging only adds what the install
    does not: the integrations and the merged NOTICE.
    """
    record_path = staged_sdk_root(prefix, tag) / PROVENANCE_NAME
    if record_path.is_symlink():
        raise ValueError(f"the installed Vellum SDK's {PROVENANCE_NAME} is a symlink; "
                         f"the record must be a regular file inside the SDK")
    if not record_path.is_file():
        return False
    record = json.loads(record_path.read_text(encoding="utf-8"))
    if not isinstance(record, dict):
        raise ValueError(f"the installed Vellum SDK's {PROVENANCE_NAME} is not a JSON object")
    if (record.get("source") == "pinned-release" and record.get("verified") is True
            and record.get("tag") == tag and record.get("archive_sha256") == digest
            and record.get("manifest_sha256") == manifest):
        return True
    raise ValueError(
        f"the installed Vellum SDK at {staged_sdk_root(prefix, tag)} is "
        f"{record.get('source')!r} (verified={record.get('verified')!r}), not pulp.lock's "
        f"verified pinned release {tag}; reinstall from a tree built against that release")


def _finish_installed(prefix: Path, tag: str, integrations: Path) -> Path:
    sdk_root = staged_sdk_root(prefix, tag)
    integration_dest = prefix / "share" / "pulp" / "integrations"
    if integration_dest.exists():
        raise FileExistsError(f"refusing to overwrite staged integrations: {integration_dest}")
    shutil.copytree(integrations, integration_dest, symlinks=True)
    _merge_notice(prefix, sdk_root)
    return sdk_root


def bundle(*, lock_path: Path, prefix: Path, platform: str, archive: Path | None,
           archive_dir: Path | None, integrations: Path, fetch: bool = False) -> Path:
    resolved, digest = resolve_archive(lock_path, platform, archive, archive_dir, fetch)
    if resolved is None:
        raise FileNotFoundError(digest)
    tag, lock_digest, _ = _lock(lock_path, platform)
    if installed_pinned_sdk(prefix, tag, lock_digest, lock_manifest_digest(lock_path, platform)):
        # The record is the install's own claim; the installed files are checked
        # against the pinned archive itself before staging builds on them.
        problem = installed_tree_error(staged_sdk_root(prefix, tag), resolved, digest)
        if problem:
            raise ValueError(f"the installed Vellum SDK at {staged_sdk_root(prefix, tag)}: {problem}; "
                             f"reinstall from a tree built against pulp.lock's {tag}")
        return _finish_installed(prefix, tag, integrations)
    return _publish(resolved, digest, tag, prefix, integrations, platform,
                    lock_manifest_digest(lock_path, platform))


def staged_sdk_root(prefix: Path, tag: str) -> Path:
    return prefix / "share" / "pulp" / "vellum-sdk" / tag.removeprefix("v")


def staged_digest(prefix: Path, tag: str) -> str | None:
    """The digest a completed staging recorded, or None when nothing finished staging."""
    marker = staged_sdk_root(prefix, tag) / "pulp-sdk-digest.txt"
    if (prefix / "share" / "pulp" / PUBLISH_PENDING).exists() or not marker.is_file():
        return None
    # A staging from before the current manifest (none, or one that covers only
    # sdk/) cannot be re-checked whole by an install, so it does not count;
    # _publish stages it again.
    if not current_manifest(staged_sdk_root(prefix, tag)):
        return None
    return marker.read_text(encoding="utf-8").strip() or None


MANIFEST_NAME = "pulp-sdk-manifest.txt"
# pulp.lock's vellum.sdk_manifest_digest is the sha256 of this format's bytes
# for the pinned archive, so any change to what the manifest records (a new
# schema, file modes) must regenerate that field (tools/deps/pulp_lock_update.py).
# v3 records the owner-execute bit of every regular file (`exec` against
# `file`), so the anchor authenticates it. Directory modes are not recorded:
# extracted ones follow the extractor's umask, and file permissions beyond
# owner-execute are policy, not content (see PulpVellumSdkProvenance.cmake).
MANIFEST_SCHEMA = "pulp.vellum-sdk-manifest.v3"


def current_manifest(staged: Path) -> bool:
    """Whether <staged> has a current-schema manifest of the archive its marker names.

    The header must carry the digest in pulp-sdk-digest.txt: a manifest left
    from another archive describes other files, so the staging is not complete.
    """
    manifest = staged / MANIFEST_NAME
    marker = staged / "pulp-sdk-digest.txt"
    if not manifest.is_file() or not marker.is_file():
        return False
    try:
        recorded = marker.read_text(encoding="utf-8").strip()
        if not recorded:
            return False
        with manifest.open(encoding="utf-8") as handle:
            return handle.readline().rstrip("\n") == f"{MANIFEST_SCHEMA}\t{recorded}"
    except UnicodeDecodeError:
        return False  # not a manifest this script wrote; staging replaces it


def write_sdk_manifest(staged: Path, digest: str) -> Path:
    """Record every file and symlink of the extracted archive, so a copy can be re-checked.

    The archive digest proves what was extracted, once, here. An install that
    later copies the staged Vellum (sdk/ and the CLI and tooling beside it) into
    a Pulp SDK re-hashes the copy against this manifest before it records the
    Vellum as verified (PulpVellumSdkProvenance.cmake). Lines are tab-separated:
    the schema and archive digest, then one ``file<TAB>sha256<TAB>path`` or
    ``link<TAB>target<TAB>path`` per entry (``exec`` in place of ``file`` when
    the file's owner-execute bit is set), with paths relative to <staged> in
    sorted order. Call it before the digest marker and the manifest itself are
    written into <staged>.
    """
    manifest = staged.parent / MANIFEST_NAME
    manifest.write_bytes(manifest_bytes(staged, digest))
    return manifest


# Bracket pairs are fine (Vellum ships fonts such as NotoSansJP[wght].ttf), but a
# lone bracket regroups a CMake list when the install reads the manifest.
_BALANCED_BRACKETS = re.compile(r"[^\[\]]*(?:\[[^\[\]]*\][^\[\]]*)*")


def _recordable(text: str) -> str:
    """<text> unchanged when the manifest and its CMake reader can carry it; otherwise ValueError."""
    if (any(ord(ch) < 32 or ord(ch) == 127 for ch in text) or ";" in text or "\\" in text
            or not _BALANCED_BRACKETS.fullmatch(text)):
        raise ValueError(f"Vellum SDK path cannot be recorded in the manifest: {text!r}")
    return text


def manifest_bytes(staged: Path, digest: str, exclude: frozenset[str] = frozenset()) -> bytes:
    """The manifest write_sdk_manifest records for the tree at <staged>, as bytes.

    <exclude> names paths relative to <staged> that are not part of the archive
    (a staging's own digest marker and manifest, an install's provenance record).
    """
    lines = [f"{MANIFEST_SCHEMA}\t{digest}"]
    for root, dirs, files in os.walk(staged, followlinks=False):
        here = Path(root)
        for name in sorted(dirs):
            path = here / name
            if path.is_symlink():
                relative = _recordable(path.relative_to(staged).as_posix())
                lines.append(f"link\t{_recordable(os.readlink(path))}\t{relative}")
        dirs[:] = sorted(d for d in dirs if not (here / d).is_symlink())
        for name in sorted(files):
            path = here / name
            relative = path.relative_to(staged).as_posix()
            if relative in exclude:
                continue
            _recordable(relative)
            mode = path.lstat().st_mode
            if stat.S_ISLNK(mode):
                lines.append(f"link\t{_recordable(os.readlink(path))}\t{relative}")
            elif stat.S_ISREG(mode):
                kind = "exec" if mode & stat.S_IXUSR else "file"
                lines.append(f"{kind}\t{vellum_release.file_digest(path)}\t{relative}")
            else:
                # Never opened: a FIFO or device would block or read something else.
                raise ValueError(f"Vellum SDK path is not a file, directory or link: {relative!r}")
    return ("\n".join(lines) + "\n").encode("utf-8")


def file_sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


# What a staging adds beside the archive's own files.
STAGING_FILES = frozenset({MANIFEST_NAME, "pulp-sdk-digest.txt"})
PROVENANCE_NAME = "pulp-vellum-provenance.json"
# Names staging or an install writes at the top of the tree; an archive may not ship them.
RESERVED_NAMES = STAGING_FILES | {PROVENANCE_NAME}
REQUIRED_NOTICE = "sdk/share/doc/Vellum/NOTICE.md"


def staging_layout_error(tree: Path) -> str | None:
    """Why an extracted archive at <tree> cannot be staged, or None.

    The one check the stager, the updater and an install share: staging needs
    Vellum's notice as UTF-8 text, and the archive may not ship a file at a
    name staging writes itself.
    """
    reserved = {name.casefold() for name in RESERVED_NAMES}
    for entry in sorted(os.listdir(tree)):
        if entry.casefold() in reserved:
            return f"Vellum SDK archive ships {entry}, a name staging reserves for itself"
    # Names that differ only in case are one file on a case-insensitive volume
    # (APFS), so the anchor computed elsewhere would not describe the staging.
    seen: dict[str, str] = {}
    for root, dirs, files in os.walk(tree, followlinks=False):
        for name in [*dirs, *files]:
            relative = (Path(root) / name).relative_to(tree).as_posix()
            other = seen.setdefault(relative.casefold(), relative)
            if other != relative:
                return f"Vellum SDK archive has {other} and {relative}, which differ only in case"
    return notice_error(tree)


def notice_error(tree: Path) -> str | None:
    """Why <tree> lacks Vellum's notice as UTF-8 text, or None; publication merges it."""
    notice = tree / REQUIRED_NOTICE
    if notice.is_symlink() or not notice.is_file():
        return f"Vellum SDK archive has no {REQUIRED_NOTICE}"
    try:
        notice.read_bytes().decode("utf-8")
    except UnicodeDecodeError as error:
        return f"Vellum SDK archive's {REQUIRED_NOTICE} is not UTF-8 ({error.reason})"
    return None


def _raise(error: OSError) -> None:
    raise error


def tree_entries(root: Path) -> dict[str, tuple[str, str, int]]:
    """Every directory, file and symlink under <root>: (kind, sha256 or link target, mode).

    A directory that cannot be read raises rather than reading as empty.
    """
    entries: dict[str, tuple[str, str, int]] = {}
    for here, dirs, files in os.walk(root, followlinks=False, onerror=_raise):
        base = Path(here)
        for name in [*dirs, *files]:
            path = base / name
            relative = path.relative_to(root).as_posix()
            info = path.lstat()
            if stat.S_ISLNK(info.st_mode):
                entries[relative] = ("link", os.readlink(path), 0)
            elif stat.S_ISREG(info.st_mode):
                digest = hashlib.sha256(path.read_bytes()).hexdigest()
                entries[relative] = ("file", digest, stat.S_IMODE(info.st_mode))
            elif stat.S_ISDIR(info.st_mode):
                entries[relative] = ("dir", "", stat.S_IMODE(info.st_mode))
            else:
                entries[relative] = ("other", "", stat.S_IMODE(info.st_mode))
        dirs[:] = [d for d in dirs if not (base / d).is_symlink()]
    return entries




# Windows reports every writable file as 0666 and has no group, other or special
# bits to compare. Reuse still re-hashes every file against the manifest there.
HAS_POSIX_MODES = os.name == "posix"


def unsafe_entry(root: Path) -> str | None:
    """The first entry under <root> another user could swap or that staging never writes, or None.

    The manifest records only the owner-execute bit, so reuse checks the rest
    here: no entry writable by group or others, no setuid, setgid or sticky bit, and nothing
    but regular files, directories and symlinks. Staging normalises extracted
    modes the same way (_safe_extract), so a staging it wrote always passes.
    """
    for here, dirs, files in os.walk(root, followlinks=False):
        for name in [*dirs, *files]:
            path = Path(here) / name
            mode = path.lstat().st_mode
            relative = path.relative_to(root).as_posix()
            if stat.S_ISLNK(mode):
                continue
            if not (stat.S_ISREG(mode) or stat.S_ISDIR(mode)):
                return f"{relative} is not a file, directory or link"
            if HAS_POSIX_MODES and mode & 0o7022:
                return f"{relative} has mode {stat.S_IMODE(mode):o} (writable by others, or a special bit)"
    return None


def remove_cached_bytecode(sdk_root: Path, snapshot: bytes) -> bool:
    """Delete the interpreter's `*.pyc` files under <sdk_root>; whether any were removed.

    Only a regular file named `*.pyc` directly inside a real `__pycache__`
    directory is removed, and never one the manifest <snapshot> lists (an
    archive's own files are not derived). Links, other names and other places
    are left for the comparison to refuse. A `__pycache__` directory this
    leaves empty is removed too, so the tree matches the staging it came from.
    """
    listed = {line.rpartition("\t")[2] for line in snapshot.decode("utf-8").splitlines()}
    removed = False
    for here, dirs, files in os.walk(sdk_root, followlinks=False):
        directory = Path(here)
        if directory.name != "__pycache__" or directory.is_symlink():
            continue
        for name in files:
            path = directory / name
            if (name.endswith(".pyc") and path.relative_to(sdk_root).as_posix() not in listed
                    and stat.S_ISREG(path.lstat().st_mode)):
                path.unlink()
                removed = True
        try:
            directory.rmdir()
        except OSError:
            pass
    return removed


def staged_tree_error(sdk_root: Path, digest: str, expected_manifest: str) -> str | None:
    """Why the staging at <sdk_root> is not exactly the archive pulp.lock anchors, or None.

    The manifest is read once: that one snapshot is both hashed against the lock
    and compared with a fresh manifest of the staged tree, so the files a build
    is about to load are the anchored archive's, byte for byte.
    """
    manifest = sdk_root / MANIFEST_NAME
    if manifest.is_symlink() or not manifest.is_file():
        return "its staging manifest is missing or not a regular file"
    unsafe = unsafe_entry(sdk_root)
    if unsafe:
        return unsafe
    snapshot = manifest.read_bytes()
    actual = hashlib.sha256(snapshot).hexdigest()
    if actual != expected_manifest:
        return (f"its staging manifest hashes to {actual}, not pulp.lock's "
                f"vellum.sdk_manifest_digest {expected_manifest}")
    if manifest_bytes(sdk_root, digest, STAGING_FILES) != snapshot:
        # Running a staged script without -B leaves cached bytecode beside it.
        # That is derived, not part of the archive: remove it, then require the
        # exact match, so the verified tree is always the anchored one.
        if not remove_cached_bytecode(sdk_root, snapshot) or \
                manifest_bytes(sdk_root, digest, STAGING_FILES) != snapshot:
            return "its files differ from the anchored staging manifest"
    return None


def installed_reference_entries(unpacked: Path) -> dict[str, tuple[str, str, int]]:
    """Apply CMake's DIRECTORY_PERMISSIONS only to the comparison reference.

    Python's tar data filter creates directories using the caller's umask.
    Both Vellum install rules specify 0755. Keep file modes and link targets
    from the verified archive, and always read the installed tree as-is.
    """
    entries = tree_entries(unpacked)
    if os.name == "posix":
        for name, entry in entries.items():
            if entry[0] == "dir":
                entries[name] = ("dir", "", 0o755)
    return entries


def installed_tree_error(sdk_root: Path, archive: Path, digest: str) -> str | None:
    """Why an installed Vellum at <sdk_root> differs from the pinned <archive>, or None.

    The whole tree is compared, as the release gate compares it: every path,
    directory (empty ones too), file content, symlink target and mode. The
    install's provenance record is the one addition, and only as a regular file.
    """
    record = sdk_root / PROVENANCE_NAME
    if record.is_symlink() or not record.is_file():
        return f"its {PROVENANCE_NAME} is not a regular file inside the SDK"
    with tempfile.TemporaryDirectory(prefix="pulp-vellum-installed-") as raw:
        unpacked = Path(raw) / "vellum"
        unpacked.mkdir()
        _safe_extract(_private_copy(archive, Path(raw) / "archive.tar.gz", digest), unpacked)
        problem = staging_layout_error(unpacked)
        if problem:
            return problem
        expected = installed_reference_entries(unpacked)
    try:
        present = tree_entries(sdk_root)
    except OSError as error:
        return f"its tree cannot be read completely: {error}"
    present.pop(PROVENANCE_NAME, None)
    for relative in sorted(expected.keys() | present.keys()):
        if expected.get(relative) != present.get(relative):
            return f"{relative} differs from pulp.lock's pinned archive (paths, contents, links and modes)"
    return None


def archive_manifest_digest(archive: Path, digest: str, *, platform: str = "",
                            source_commit: str = "") -> str:
    """Hash the manifest of the files consumers load from the pinned SDK.

    The archive is hashed against <digest> and extracted the way staging does,
    so the value matches what staging checks on any host. A standalone web SDK
    carries its own manifest for the web/ tree. It has no native installation.
    """
    with tempfile.TemporaryDirectory(prefix="pulp-vellum-manifest-") as raw:
        unpacked = Path(raw) / "vellum"
        unpacked.mkdir()
        web = platform == vellum_release.WEB_SDK
        _safe_extract(_private_copy(archive, Path(raw) / "archive.tar.gz", digest),
                      unpacked, regular_only=web)
        if web:
            from vellum_web_sdk import web_manifest_digest
            return web_manifest_digest(unpacked / "web", source_commit)
        problem = staging_layout_error(unpacked)
        if problem:
            raise ValueError(problem)
        return hashlib.sha256(manifest_bytes(unpacked, digest)).hexdigest()


def manifest_anchor_error(manifest: Path, expected: str) -> str | None:
    """Why the staged manifest at <manifest> is not pulp.lock's anchored one, or None."""
    actual = file_sha256(manifest)
    if actual == expected:
        return None
    return (f"its staging manifest hashes to {actual}, not pulp.lock's "
            f"vellum.sdk_manifest_digest {expected}")


def _private_copy(source: Path, destination: Path, digest: str) -> Path:
    """Copy <source> while hashing it; the copy is what gets extracted.

    Hashing and extracting the same private bytes means a cached archive that is
    swapped after its check can never reach the staging tree.
    """
    hasher = hashlib.sha256()
    with source.open("rb") as handle, destination.open("wb") as out:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            hasher.update(chunk)
            out.write(chunk)
    if hasher.hexdigest() != digest:
        raise ValueError(f"Vellum SDK archive {source.name} changed: expected {digest}, "
                         f"read {hasher.hexdigest()}")
    return destination


def _publish(resolved: Path, digest: str, tag: str, prefix: Path, integrations: Path,
             platform: str, expected_manifest: str | None = None) -> Path:
    prefix.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pulp-vellum-stage-", dir=prefix.parent) as raw:
        unpacked = Path(raw) / "vellum"
        unpacked.mkdir()
        _safe_extract(_private_copy(resolved, Path(raw) / "archive.tar.gz", digest), unpacked)
        problem = staging_layout_error(unpacked) or pulp_lock.tree_platform_error(unpacked, platform)
        if problem:
            raise ValueError(problem)
        sdk_root = staged_sdk_root(prefix, tag)
        sdk_root.parent.mkdir(parents=True, exist_ok=True)
        integration_dest = prefix / "share" / "pulp" / "integrations"
        # Publication renames the integrations, then the SDK, then writes the
        # SDK digest marker that setup.sh treats as "staged". The pending
        # marker spans that window, so a run interrupted inside it is redone
        # here instead of being accepted (or refused) as a staged SDK.
        pending = prefix / "share" / "pulp" / PUBLISH_PENDING
        digest_marker = sdk_root / "pulp-sdk-digest.txt"
        with tempfile.TemporaryDirectory(prefix=f".{sdk_root.name}-", dir=sdk_root.parent) as staging:
            staging_root = Path(staging)
            interrupted = pending.exists() and not digest_marker.exists()
            # A completed staging from before the current manifest: its digest
            # marker proves this script published it, but no install can
            # re-check a whole copy of it, so it is replaced like an
            # interrupted one.
            unmanifested = (not pending.exists() and digest_marker.is_file()
                            and not current_manifest(sdk_root))
            if interrupted or unmanifested:
                for leftover, name in ((sdk_root, "stale-sdk"), (integration_dest, "stale-integrations")):
                    if leftover.exists() or leftover.is_symlink():
                        leftover.rename(staging_root / name)
                if pending.exists():
                    pending.unlink()
            if sdk_root.exists():
                raise FileExistsError(f"refusing to overwrite staged Vellum SDK: {sdk_root}")
            if integration_dest.exists():
                raise FileExistsError(f"refusing to overwrite staged integrations: {integration_dest}")
            staged_sdk = staging_root / sdk_root.name
            staged_integrations = staging_root / "integrations"
            shutil.copytree(unpacked, staged_sdk, symlinks=True)
            shutil.copytree(integrations, staged_integrations, symlinks=True)
            if (prefix / "NOTICE.md").exists():
                shutil.copy2(prefix / "NOTICE.md", staging_root / "NOTICE.md")
            _merge_notice(staging_root, staged_sdk)
            staged_notice = staging_root / "NOTICE.md"
            staged_manifest = write_sdk_manifest(staged_sdk, digest)
            if expected_manifest is not None:
                # The pinned archive must stage to exactly the manifest the lock
                # names, before anything that means "staged" is written.
                problem = manifest_anchor_error(staged_manifest, expected_manifest)
                if problem:
                    raise ValueError(f"the pinned Vellum SDK {tag}: {problem}")
            staged_digest = staging_root / "pulp-sdk-digest.txt"
            staged_digest.write_text(digest + "\n", encoding="utf-8")
            # unsafe_entry refuses a file its group may write, which umask 002 makes.
            for added in (staged_manifest, staged_digest):
                added.chmod(0o644)
            pending.write_text(sdk_root.name + "\n", encoding="utf-8")
            staged_integrations.rename(integration_dest)
            _publish_step()
            staged_sdk.rename(sdk_root)
            if staged_notice.exists():
                os.replace(staged_notice, prefix / "NOTICE.md")
            # The manifest lands before the digest marker, so a staged SDK
            # always has one.
            os.replace(staged_manifest, sdk_root / MANIFEST_NAME)
            os.replace(staged_digest, digest_marker)
            pending.unlink()
    return sdk_root


def _pinned_archive(fetcher: vellum_release.Fetcher, tag: str, digest: str, url: str,
                    cache_dir: Path, platform: str) -> Path:
    """The lock's archive from the cache, else downloaded; it must match the lock and SHA256SUMS."""
    name = PurePosixPath(url).name or archive_name(tag, platform)
    archive = cache_dir / name
    if archive.is_file() and vellum_release.file_digest(archive) == digest:
        return archive
    with tempfile.TemporaryDirectory(prefix="pulp-vellum-sums-") as raw:
        sums_path = Path(raw) / "SHA256SUMS"
        fetcher.download(vellum_release.download_url(tag, "SHA256SUMS"), sums_path)
        sums = vellum_release.parse_sums(sums_path.read_text(encoding="utf-8"))
    published = sums.get(name)
    if published is None:
        raise vellum_release.Refusal(f"SHA256SUMS for {tag} does not list {name}")
    if published != digest:
        raise vellum_release.Refusal(
            f"{tag} publishes {name} as {published}, but pulp.lock vellum.sdk_digest is {digest}")
    # A cached file that does not match (a cut-off or replaced download) is
    # fetched again; only a fresh download that still mismatches is refused.
    fetcher.download(url, archive)
    actual = vellum_release.file_digest(archive)
    if actual != digest:
        archive.unlink(missing_ok=True)
        raise vellum_release.Refusal(
            f"{name} digest mismatch: pulp.lock {digest}, downloaded {actual}")
    return archive


LOCK_NAME = ".pulp-vellum-stage.lock"


@contextlib.contextmanager
def staging_lock(root: Path, timeout: float = 1800):
    """Serialise staging under <root>, which setup.sh and configure share."""
    root.mkdir(parents=True, exist_ok=True)
    try:
        import fcntl
    except ImportError:  # no flock; only darwin-arm64 stages a prebuilt SDK
        yield
        return
    with (root / LOCK_NAME).open("a+", encoding="utf-8") as handle:
        deadline = time.monotonic() + timeout
        while True:
            try:
                fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() > deadline:
                    raise vellum_release.Refusal(f"timed out waiting for {root / LOCK_NAME}")
                time.sleep(0.5)
        try:
            yield
        finally:
            fcntl.flock(handle.fileno(), fcntl.LOCK_UN)


def staged_tags(prefix_root: Path) -> list[str]:
    """Tags with a completed staging under <prefix_root>, newest first."""
    found = []
    if prefix_root.is_dir():
        for child in prefix_root.iterdir():
            if vellum_release.TAG.fullmatch(child.name) and staged_digest(child, child.name):
                found.append(child.name)
    return sorted(found, key=vellum_release.semver, reverse=True)


def select(*, selection: str, lock_path: Path, cache_dir: Path, prefix_root: Path | None,
           prefix: Path | None, platform: str, integrations: Path,
           fetcher: vellum_release.Fetcher | None = None) -> dict[str, str]:
    """Stage the selected Vellum SDK (or find it already staged) and describe it.

    ``selection`` is ``pinned``, ``latest`` or a release tag. Returns tag,
    digest, the staged SDK directory, and whether it came from the cache or was
    fetched. Raises vellum_release.Refusal when it cannot be had or verified.
    """
    lock_pin = _lock(lock_path, platform)
    if prefix_root is not None and platform != "darwin-arm64":
        prefix_root = prefix_root / platform
    if prefix is None and prefix_root is None:
        raise vellum_release.Refusal("name --prefix or --prefix-root")
    with staging_lock(prefix_root if prefix_root is not None else prefix.parent):
        return _select(selection=selection, lock_path=lock_path, cache_dir=cache_dir,
                       prefix_root=prefix_root, prefix=prefix, platform=platform,
                       integrations=integrations, fetcher=fetcher or vellum_release.Fetcher(),
                       lock_pin=lock_pin)


def _select(*, selection: str, lock_path: Path, cache_dir: Path, prefix_root: Path | None,
            prefix: Path | None, platform: str, integrations: Path,
            fetcher: vellum_release.Fetcher, lock_pin: tuple[str, str, str]) -> dict[str, str]:
    lock_tag, lock_digest, lock_url = lock_pin
    if selection == "pinned":
        tag = lock_tag
    elif selection == "latest":
        try:
            tag = vellum_release.latest_tag(fetcher, platform)
        except vellum_release.Refusal as error:
            staged = staged_tags(prefix_root) if prefix_root is not None else []
            if staged:
                raise vellum_release.Refusal(
                    f"{error}; staged here: {', '.join(staged)} "
                    f"(select one with PULP_VELLUM={staged[0]})") from error
            raise
    else:
        vellum_release.semver(selection)
        tag = selection
    if prefix is None:
        assert prefix_root is not None
        prefix = prefix_root / tag
    pinned = tag == lock_tag
    lock_manifest = lock_manifest_digest(lock_path, platform) if pinned else None
    recorded = staged_digest(prefix, tag)
    if recorded is not None:
        if pinned and recorded != lock_digest:
            raise vellum_release.Refusal(
                f"the Vellum SDK staged at {staged_sdk_root(prefix, tag)} has digest {recorded}, "
                f"not pulp.lock's {lock_digest}; remove {prefix} (the staged SDK and its integrations) "
                f"and configure again")
        try:
            problem = pulp_lock.tree_platform_error(staged_sdk_root(prefix, tag), platform)
            if problem is None and lock_manifest is not None:
                problem = staged_tree_error(staged_sdk_root(prefix, tag), recorded, lock_manifest)
        except (OSError, ValueError) as error:
            problem = f"it cannot be verified ({error})"
        if problem:
            raise vellum_release.Refusal(
                f"the Vellum SDK staged at {staged_sdk_root(prefix, tag)}: {problem}; "
                f"remove {prefix} (the staged SDK and its integrations) and configure again")
        source = "cache"
        digest = recorded
    else:
        cache_dir.mkdir(parents=True, exist_ok=True)
        if pinned:
            archive = _pinned_archive(fetcher, tag, lock_digest, lock_url, cache_dir, platform)
            digest = lock_digest
        else:
            name = vellum_release.sdk_asset_name(tag, platform)
            archive = cache_dir / name
            with tempfile.TemporaryDirectory(prefix="pulp-vellum-release-") as raw:
                release = vellum_release.read_release(fetcher, tag, Path(raw), platform=platform,
                                                      need_gpu=False)
            digest = release.digests[name]
            if not (archive.is_file() and vellum_release.file_digest(archive) == digest):
                release.fetch(fetcher, name, archive)
        try:
            _publish(archive, digest, tag, prefix, integrations, platform, lock_manifest)
        except (OSError, ValueError) as error:
            raise vellum_release.Refusal(f"could not stage Vellum {tag}: {error}") from error
        source = "fetched"
    return {
        "tag": tag,
        "digest": digest,
        "pinned_tag": lock_tag,
        # Forward slashes on Windows too: configure reads this into CMake code,
        # where the backslashes of C:\Users are escapes and stop it.
        "sdk_dir": (staged_sdk_root(prefix, tag) / "sdk").as_posix(),
        "source": source,
    }


def _test_fetcher() -> vellum_release.Fetcher | None:
    """The fake network the resolver's selftest installs, or None.

    PULP_VELLUM_TEST_FETCHER names a Python file defining ``Fetcher``. It
    replaces only the transport: every digest check above still runs on what
    it returns, so it cannot make an unverified archive staged.
    """
    path = os.environ.get("PULP_VELLUM_TEST_FETCHER")
    if not path:
        return None
    spec = importlib.util.spec_from_file_location("pulp_vellum_test_fetcher", path)
    if spec is None or spec.loader is None:
        raise vellum_release.Refusal(f"cannot load PULP_VELLUM_TEST_FETCHER={path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.Fetcher()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--lock", type=Path, required=True)
    parser.add_argument("--prefix", type=Path)
    parser.add_argument("--platform", required=True)
    parser.add_argument("--vellum", help="pinned, latest or a release tag such as v0.2.4")
    parser.add_argument("--cache-dir", type=Path, help="archive cache for --vellum")
    parser.add_argument("--prefix-root", type=Path, help="stage --vellum into <prefix-root>/<tag>")
    parser.add_argument("--result", type=Path, help="write the --vellum result as JSON")
    parser.add_argument("--archive", type=Path)
    parser.add_argument("--archive-dir", type=Path)
    parser.add_argument("--fetch", action="store_true", help="fetch the lock-named release archive when absent")
    parser.add_argument("--integrations", type=Path, required=True)
    args = parser.parse_args()
    if args.vellum:
        if args.cache_dir is None or (args.prefix is None and args.prefix_root is None):
            parser.error("--vellum needs --cache-dir and --prefix or --prefix-root")
        try:
            result = select(selection=args.vellum, lock_path=args.lock, cache_dir=args.cache_dir,
                            prefix_root=args.prefix_root, prefix=args.prefix,
                            platform=args.platform, integrations=args.integrations,
                            fetcher=_test_fetcher())
        except (vellum_release.Refusal, OSError, ValueError, KeyError) as exc:
            print(f"bundle-vellum-sdk: {exc}", flush=True)
            return 1
        if args.result:
            args.result.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(f"bundle-vellum-sdk: Vellum {result['tag']} ({result['source']}) at {result['sdk_dir']}")
        return 0
    if args.prefix is None:
        parser.error("--prefix is required without --vellum")
    try:
        staged = bundle(lock_path=args.lock, prefix=args.prefix, platform=args.platform,
                        archive=args.archive, archive_dir=args.archive_dir,
                        integrations=args.integrations, fetch=args.fetch)
    except (vellum_release.Refusal, OSError, ValueError, KeyError, json.JSONDecodeError) as exc:
        print(f"bundle-vellum-sdk: {exc}", flush=True)
        return 1
    print(f"bundle-vellum-sdk: staged {staged}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
