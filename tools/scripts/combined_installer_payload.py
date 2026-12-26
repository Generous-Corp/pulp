#!/usr/bin/env python3
"""Bind a combined installer's bundles to their component and filesystem identity."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import shutil
import signal
import tempfile
import unicodedata
import sys
from urllib.parse import quote
import xml.etree.ElementTree as ET


def file_digest(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


VELLUM_PROVIDER = "libvellum-gpu.dylib"

# The optional signed-payload manifest is a JSON object with this wrapper:
#   {"schema": "pulp.signed-payload-manifest.v1", "payload": {
#       "Applications/Foo.app/Contents/Info.plist": ["file", "<sha256>"],
#       "Library/.../Current": ["link", "Versions/A"]}}
# `payload` uses the standard file/link identity values consumed by downstream
# package verifiers. It is generated from the private signed component
# roots, before productbuild, and is therefore independent of the source build
# tree and of the later package extraction.
SIGNED_PAYLOAD_MANIFEST_SCHEMA = "pulp.signed-payload-manifest.v1"


def pinned_vellum_provider_digest(lock: Path, architectures: str) -> str:
    from bundle_vellum_sdk import (
        HEX64, MANIFEST_NAME, MANIFEST_SCHEMA, locked_sdk, staged_sdk_root,
    )
    import pulp_lock

    lock_data = pulp_lock.load(lock)
    provenance_errors = pulp_lock.validate(lock_data)
    if provenance_errors:
        raise ValueError(
            f"invalid Vellum release provenance in {lock}: {'; '.join(provenance_errors)}"
        )

    platform = {
        frozenset({"arm64"}): "darwin-arm64",
        frozenset({"x86_64"}): "darwin-x64",
        frozenset({"arm64", "x86_64"}): "darwin-universal",
    }[frozenset(architectures.split(","))]
    tag, sdk = locked_sdk(lock, platform)
    if not isinstance(tag, str) or not re.fullmatch(r"v[0-9]+\.[0-9]+\.[0-9]+", tag):
        raise ValueError("invalid pinned Vellum release tag")
    archive_digest = sdk.get("digest")
    anchor = sdk.get("manifest_digest")
    if not all(isinstance(value, str) and HEX64.fullmatch(value)
               for value in (archive_digest, anchor)):
        raise ValueError(f"missing or invalid Vellum SDK provenance in {lock} for {platform}")
    root = Path(os.environ.get("PULP_VELLUM_SDK_ROOT") or Path.home() / ".local/share/pulp/vellum")
    if platform != "darwin-arm64":
        root /= platform
    manifest = staged_sdk_root(root / tag, tag) / MANIFEST_NAME
    try:
        data = manifest.read_bytes()
    except FileNotFoundError as error:
        raise ValueError(f"missing pinned Vellum SDK manifest at {manifest}; stage the pinned SDK") from error
    if hashlib.sha256(data).hexdigest() != anchor:
        raise ValueError(f"Vellum SDK manifest does not match pulp.lock: {manifest}")
    header, _, records = data.decode("utf-8").partition("\n")
    if header != f"{MANIFEST_SCHEMA}\t{archive_digest}":
        raise ValueError(f"invalid pinned Vellum SDK manifest header: {manifest}")
    member = f"sdk/lib/{VELLUM_PROVIDER}"
    matches = [row.split("\t") for row in records.splitlines() if row.endswith(f"\t{member}")]
    if len(matches) != 1 or len(matches[0]) != 3:
        raise ValueError(f"expected one {member} record in {manifest}")
    kind, digest, _ = matches[0]
    if kind not in ("file", "exec") or not HEX64.fullmatch(digest):
        raise ValueError(f"invalid {member} record in {manifest}")
    return digest


def literal_directory(path: Path) -> Path:
    """Require real ancestors, including the scan root, before enumerating it."""
    path = path.absolute()
    # macOS creates its own temporary directories through these system aliases.
    # Do not resolve user-supplied path components or accept other symlinks.
    if sys.platform == "darwin" and path.parts[1:2] in (("tmp",), ("var",)):
        alias = Path("/", path.parts[1])
        if alias.is_symlink() and os.readlink(alias) in (
                "private/" + alias.name, "/private/" + alias.name):
            path = Path("/private", *path.parts[1:])
    for parent in (*reversed(path.parents), path):
        if parent.name == ".." or not stat.S_ISDIR(parent.lstat().st_mode):
            raise ValueError(f"provider scan requires real directories: {parent}")
    return path


def literal_entries(root: Path, filters: list[str]):
    """Enumerate the literal tree, propagating errors and pruning filtered subtrees."""
    patterns = [re.compile(pattern) for pattern in filters]

    def visit(directory: Path):
        with os.scandir(directory) as entries:
            names = sorted(entry.name for entry in entries)
        for name in names:
            path = directory / name
            relative = path.relative_to(root)
            if any(pattern.search(relative.as_posix()) for pattern in patterns):
                continue
            mode = path.lstat().st_mode
            yield relative, mode
            if stat.S_ISDIR(mode):
                yield from visit(path)

    if not stat.S_ISDIR(root.lstat().st_mode):
        raise ValueError(f"signed payload root must be a real directory: {root}")
    yield from visit(root)


def check_private_link(root: Path, link: Path, entries: dict[Path, int]) -> None:
    """Only inspect links against the literal inventory, never traverse a target."""
    remaining = list(link.parts)
    current = Path()
    followed = set()
    while remaining:
        part = remaining.pop(0)
        if part == "..":
            if not current.parts:
                raise ValueError(f"link leaves private staging: {root / link}")
            current = current.parent
            continue
        candidate = current / part
        mode = entries.get(candidate)
        if mode is None or candidate in followed:
            raise ValueError(f"unresolved or cyclic staging link: {root / link}")
        if stat.S_ISLNK(mode):
            followed.add(candidate)
            target = Path(os.readlink(root / candidate))
            if target.is_absolute():
                raise ValueError(f"link leaves private staging: {root / link}")
            remaining = list(target.parts) + remaining
        else:
            if remaining and not stat.S_ISDIR(mode):
                raise ValueError(f"invalid staging link: {root / link}")
            current = candidate
    if stat.S_ISREG(entries.get(current, 0)):
        return
    # macOS frameworks expose a literal version directory via Versions/Current
    # and top-level aliases such as Resources -> Versions/Current/Resources.
    # Every real version has already been enumerated. Do not treat linked
    # bundles, Contents or Frameworks directories as framework aliases.
    for parent in link.parents:
        if parent.suffix.casefold() == ".framework":
            relative = link.relative_to(parent)
            if (stat.S_ISDIR(entries.get(current, 0))
                    and current.is_relative_to(parent / "Versions")
                    and len(current.relative_to(parent / "Versions").parts) >= 1
                    and (relative == Path("Versions/Current")
                         or (len(relative.parts) == 1
                             and relative.name.casefold() in {
                                 "resources", "headers", "privateheaders", "modules",
                                 "libraries", "helpers", "xpcservices"}))):
                return
            break
    raise ValueError(f"unexpected linked provider ancestor: {root / link}")


def verify_vellum_providers(lock: Path, architectures: str, bundles: list[Path]) -> None:
    bundle_suffixes = {".app", ".component", ".vst3", ".clap", ".aaxplugin",
                       ".bundle", ".appex", ".xpc", ".plugin"}
    expected = None
    for bundle in bundles:
        root = literal_directory(bundle)
        entries = dict(literal_entries(root, []))
        for relative, mode in entries.items():
            if relative.name.casefold() != VELLUM_PROVIDER:
                continue
            provider = root / relative
            if tuple(part.casefold() for part in relative.parts[-3:-1]) == ("contents", "macos"):
                raise ValueError(f"development-only Vellum D15 GPU-audio runtime found in {bundle}")
            if (relative.parts[-3:] != ("Contents", "Frameworks", VELLUM_PROVIDER)
                    or provider.parents[2].suffix.casefold() not in bundle_suffixes
                    or not stat.S_ISREG(mode)):
                raise ValueError(f"unexpected Vellum UI provider path: {provider}")
            if expected is None:
                expected = pinned_vellum_provider_digest(lock, architectures)
            if file_digest(provider) != expected:
                raise ValueError(f"Vellum UI provider does not match the pinned SDK: {provider}")
        for relative, mode in entries.items():
            if stat.S_ISLNK(mode):
                check_private_link(root, relative, entries)


def validate_destinations(destinations: list[str]) -> None:
    for destination in destinations:
        if (not destination.startswith("/") or destination.startswith("//")
                or any(part in ("", ".", "..") for part in destination.split("/")[1:])
                or any(ord(char) < 32 for char in destination)):
            raise ValueError(f"invalid content install destination: {destination!r}")


def volume_key(path: str) -> str:
    return unicodedata.normalize("NFD", path.casefold())


def component_entries(root: Path, filters: list[str]) -> dict[str, list]:
    entries = {}
    for path, mode in literal_entries(root, filters):
        permissions = stat.S_IMODE(mode)
        if stat.S_ISDIR(mode):
            row = ["directory", permissions]
        elif stat.S_ISREG(mode):
            row = ["file", permissions, file_digest(root / path)]
        elif stat.S_ISLNK(mode):
            row = ["link", permissions, os.readlink(root / path)]
        else:
            raise ValueError(f"unsupported signed payload entry: {root / path}")
        entries[path.as_posix()] = row
    return entries


def public_payload(components) -> dict[str, list[str]]:
    """Check all installed paths, then project only file/link identities for v1."""
    installed = {}
    result = {}
    for entries in components:
        for relative, identity in entries.items():
            key = volume_key(relative)
            if key in installed and not (identity[0] == "directory" and installed[key] == identity):
                raise ValueError(f"signed payload roots overlap at {relative}")
            installed[key] = identity
            if identity[0] != "directory":
                result[relative] = [identity[0], identity[2]]
    # Each literal directory is included, even an empty one. Also reject
    # sparse maps and non-directory parents independently of input order.
    for key in installed:
        parent, _, _ = key.rpartition("/")
        if parent and (parent not in installed or installed[parent][0] != "directory"):
            raise ValueError(f"signed payload roots overlap or omit a parent at {key}")
    return dict(sorted(result.items()))


def signed_payload_manifest(roots: list[Path], filters: list[str]) -> dict[str, list[str]]:
    return public_payload(component_entries(root, filters) for root in roots)


def write_manifest(output: Path, payload: dict[str, list[str]]) -> None:
    document = {"schema": SIGNED_PAYLOAD_MANIFEST_SCHEMA, "payload": payload}
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def write_signed_payload_manifest(output: Path, roots: list[Path], filters: list[str]) -> None:
    write_manifest(output, signed_payload_manifest(roots, filters))


def freeze_components(snapshot: Path, manifest: Path | None, components: list[str],
                      filters: list[str], version: str) -> None:
    """Take one private pre-productbuild snapshot, even without a public sidecar."""
    if not components or len(components) % 4:
        raise ValueError("expected package, receipt, choice and root for each component")
    records = {}
    packages, identifiers, choices = set(), set(), set()
    for index in range(0, len(components), 4):
        package, identifier, choice, directory = components[index:index+4]
        if (not package.endswith(".pkg") or "/" in package or not identifier or not choice
                or volume_key(package) in packages or identifier in identifiers or choice in choices):
            raise ValueError(f"duplicate or invalid component mapping: {package}")
        packages.add(volume_key(package))
        identifiers.add(identifier)
        choices.add(choice)
        records[package] = {
            "identifier": identifier, "choice": choice, "version": version,
            "entries": component_entries(Path(directory), filters),
        }
    payload = public_payload(record["entries"] for record in records.values())
    snapshot.write_text(json.dumps(records, sort_keys=True) + "\n", encoding="utf-8")
    if manifest:
        write_manifest(manifest, payload)


def read_xml(path: Path) -> ET.Element:
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"expected regular package metadata: {path}")
    return ET.parse(path).getroot()


def verify_snapshot(expanded: Path, snapshot: Path, manifest: Path | None) -> None:
    """Bind the extracted graph and payload to the single frozen inventory."""
    records = json.loads(snapshot.read_text(encoding="utf-8"))
    if not stat.S_ISDIR(expanded.lstat().st_mode):
        raise ValueError(f"product must be an expanded directory: {expanded}")
    names = {node.name for node in expanded.iterdir()
             if node.name not in ("Distribution", "Resources")}
    if names != records.keys():
        raise ValueError(f"unexpected component inventory: {sorted(names ^ records.keys())}")
    distribution = read_xml(expanded / "Distribution")
    if (distribution.tag != "installer-gui-script"
            or len(distribution.findall("choices-outline")) != 1):
        raise ValueError("invalid product distribution")
    # Group choices have no pkg-ref. Only payload choices bind a receipt.
    choices = [c for c in distribution.findall("choice") if c.findall("pkg-ref")]
    refs = distribution.findall("pkg-ref")
    ids = {record["identifier"] for record in records.values()}
    if (len(choices) != len(records) or {ref.get("id") for ref in refs} != ids
            or len(distribution.findall(".//pkg-ref")) != len(refs) + len(records)):
        raise ValueError("unexpected distribution receipt or choice inventory")
    for package, record in records.items():
        component = expanded / package
        if not stat.S_ISDIR(component.lstat().st_mode):
            raise ValueError(f"component must be a real directory: {component}")
        info = read_xml(component / "PackageInfo")
        identifier = record["identifier"]
        choice = record["choice"]
        if (info.tag != "pkg-info" or info.get("identifier") != identifier
                or info.get("install-location") != "/" or info.get("version") != record["version"]):
            raise ValueError(f"component identity/install-location mismatch: {package}")
        verify_reference(distribution, package, identifier, choice)
        # Filters apply only at packaging time. Unexpected extracted paths
        # must fail even if their names would have been filtered from staging.
        actual = component_entries(component / "Payload", [])
        if actual != record["entries"]:
            paths = actual.keys() | record["entries"].keys()
            mismatch = next(p for p in sorted(paths) if actual.get(p) != record["entries"].get(p))
            raise ValueError(f"component payload differs from frozen root: {package}/{mismatch}")
    if manifest:
        expected = public_payload(record["entries"] for record in records.values())
        if json.loads(manifest.read_text(encoding="utf-8")) != {
                "schema": SIGNED_PAYLOAD_MANIFEST_SCHEMA, "payload": expected}:
            raise ValueError("signed payload manifest does not match frozen inventory")


def verify_reference(distribution: ET.Element, package: str, identifier: str, choice: str) -> None:
    # productbuild may append metadata-only refs for the same receipt.
    refs = [(ref.text or "").strip() for ref in distribution.findall("pkg-ref")
            if ref.get("id") == identifier and (ref.text or "").strip()]
    choices = [node for node in distribution.findall("choice") if node.get("id") == choice]
    lines = [node for node in distribution.findall("./choices-outline//line")
             if node.get("choice") == choice]
    if (len(refs) != 1 or refs[0] not in (package, "#" + package, "#" + quote(package, safe=""))
            or len(choices) != 1 or len(lines) != 1
            or [ref.get("id") for ref in choices[0].findall("pkg-ref")] != [identifier]
            or any((ref.text or "").strip() for ref in choices[0].findall("pkg-ref"))):
        raise ValueError(f"packaged component choice/reference mismatch: {package}")


def validate_outputs(outputs: list[Path]) -> None:
    """Check aliases before creating even the parents of a prospective pair."""
    seen: list[Path] = []
    for path in outputs:
        if path.is_symlink() or (path.exists() and not path.is_file()):
            raise ValueError(f"installer output must be a regular file: {path}")
        real = path.resolve()
        key = Path(volume_key(str(real)))
        for other in seen:
            other_key = Path(volume_key(str(other)))
            if (key == other_key or key in other_key.parents or other_key in key.parents
                    or (real.exists() and other.exists() and real.samefile(other))):
                raise ValueError("signed payload manifest must not alias the installer package")
        seen.append(real)


def publish_outputs(pairs: list[tuple[Path, Path]]) -> None:
    """Prepare same-filesystem replacements, restoring both on a failed rename."""
    destinations = [dst for _, dst in pairs]
    validate_outputs(destinations)
    pending = []
    changed = []
    scratch = []
    retain = set()

    def interrupt(signum, _frame):
        raise InterruptedError(f"publication interrupted by signal {signum}")

    signals = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)
    handlers = {sig: signal.signal(sig, interrupt) for sig in signals}
    try:
        for source, target in pairs:
            target.parent.mkdir(parents=True, exist_ok=True)
            work = Path(tempfile.mkdtemp(prefix=".pulp-publish-", dir=target.parent))
            scratch.append(work)
            staged = work / "new"
            shutil.copy2(source, staged)
            if file_digest(staged) != file_digest(source):
                raise ValueError(f"installer output copy mismatch: {target}")
            pending.append((staged, target))
        validate_outputs(destinations)
        for staged, target in pending:
            backup = None
            if target.exists():
                backup = staged.parent / "previous"
                os.link(target, backup)
            # Register before the rename: interruption can arrive immediately
            # after the system call, before Python executes the next line.
            changed.append((target, backup))
            os.replace(staged, target)
    except BaseException:
        for sig in handlers:
            signal.signal(sig, signal.SIG_IGN)
        for target, backup in reversed(changed):
            try:
                if backup is None:
                    target.unlink(missing_ok=True)
                elif not (target.exists() and target.samefile(backup)):
                    os.replace(backup, target)
            except OSError as error:
                if backup is not None:
                    retain.add(backup.parent)
                print(f"error: could not restore {target} from {backup}: {error}", file=sys.stderr)
        raise
    finally:
        for sig, handler in handlers.items():
            signal.signal(sig, handler)
        for work in scratch:
            if work not in retain:
                shutil.rmtree(work, ignore_errors=True)


def bundle_digest(bundle: Path, filters: list[str]) -> str:
    """Hash literal entries, including empty directories and links, without following links.

    scandir and file reads raise on failure. No digest is emitted for a partial
    traversal. JSON framing preserves arbitrary filenames, including newlines.
    The regexes are the same --filter arguments passed to pkgbuild.
    """
    patterns = [re.compile(pattern) for pattern in filters]
    digest = hashlib.sha256()

    def visit(path: Path) -> None:
        relative = path.relative_to(bundle).as_posix()
        if any(pattern.search(relative) for pattern in patterns):
            return
        mode = path.lstat().st_mode
        row = [relative, stat.S_IFMT(mode), stat.S_IMODE(mode)]
        if stat.S_ISREG(mode):
            row.append(file_digest(path))
        elif stat.S_ISLNK(mode):
            row.append(os.readlink(path))
        elif not stat.S_ISDIR(mode):
            raise ValueError(f"unsupported bundle entry: {path}")
        digest.update(json.dumps(row, ensure_ascii=True).encode("ascii") + b"\0")
        if stat.S_ISDIR(mode):
            with os.scandir(path) as entries:
                children = sorted(entry.name for entry in entries)
            for name in children:
                visit(path / name)

    if not stat.S_ISDIR(bundle.lstat().st_mode):
        raise ValueError(f"bundle must be a real directory: {bundle}")
    visit(bundle)
    return digest.hexdigest()


def verify_component(expanded: Path, package: str, identifier: str, choice: str,
                     install_dir: str, bundle: str, executable: str) -> None:
    for name in (package, bundle, executable):
        if not name or name in (".", "..") or "/" in name:
            raise ValueError(f"invalid literal payload name: {name!r}")
    if not install_dir.startswith("/") or ".." in install_dir.split("/"):
        raise ValueError("invalid installed directory")
    # Check each directory before opening metadata or following the executable.
    current = expanded
    for part in (package, "Payload", *Path(install_dir).parts[1:], bundle, "Contents", "MacOS"):
        current = current / part
        if not stat.S_ISDIR(current.lstat().st_mode):
            raise ValueError(f"installed payload path must use real directories: {current}")
    if not stat.S_ISREG((current / executable).lstat().st_mode):
        raise ValueError("expected exactly one packaged payload executable as a regular file")
    info = read_xml(expanded / package / "PackageInfo")
    if info.tag != "pkg-info" or info.get("identifier") != identifier or info.get("install-location") != "/":
        raise ValueError(f"packaged component identity/install-location mismatch: {package}")
    verify_reference(read_xml(expanded / "Distribution"), package, identifier, choice)
    # Every component this recipe builds installs its staged tree at /. Another
    # component must not overwrite a verified bundle or replace its ancestors.
    for other in expanded.iterdir():
        if other.suffix != ".pkg" or other.name == package:
            continue
        if not stat.S_ISDIR(other.lstat().st_mode):
            raise ValueError(f"component must be a real directory: {other}")
        other_info = read_xml(other / "PackageInfo")
        if other_info.tag != "pkg-info" or other_info.get("install-location") != "/":
            raise ValueError(f"packaged component install-location mismatch: {other.name}")
        cursor = other
        parts = ("Payload", *Path(install_dir).parts[1:], bundle)
        for index, part in enumerate(parts):
            cursor = cursor / part
            try:
                mode = cursor.lstat().st_mode
            except FileNotFoundError:
                break
            if index == len(parts) - 1 or not stat.S_ISDIR(mode):
                raise ValueError(f"another component overwrites verified payload: {cursor}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    digest = commands.add_parser("digest")
    digest.add_argument("bundle", type=Path)
    digest.add_argument("--filter", action="append", default=[])
    component = commands.add_parser("component")
    component.add_argument("expanded", type=Path)
    for name in ("package", "identifier", "choice", "install_dir", "bundle", "executable"):
        component.add_argument(name)
    provider = commands.add_parser("verify-vellum-provider")
    provider.add_argument("lock", type=Path)
    provider.add_argument("architectures")
    provider.add_argument("bundles", nargs="*", type=Path)
    manifest = commands.add_parser("write-manifest")
    manifest.add_argument("output", type=Path)
    manifest.add_argument("roots", nargs="*", type=Path)
    manifest.add_argument("--filter", action="append", default=[])
    destination = commands.add_parser("destinations")
    destination.add_argument("paths", nargs="+")
    outputs = commands.add_parser("outputs")
    outputs.add_argument("paths", type=Path, nargs="+")
    freeze = commands.add_parser("freeze")
    freeze.add_argument("--filter", action="append", default=[])
    freeze.add_argument("--manifest", type=Path)
    freeze.add_argument("snapshot", type=Path)
    freeze.add_argument("version")
    freeze.add_argument("components", nargs="+")
    verify = commands.add_parser("verify-snapshot")
    verify.add_argument("--manifest", type=Path)
    verify.add_argument("expanded", type=Path)
    verify.add_argument("snapshot", type=Path)
    publish = commands.add_parser("publish")
    publish.add_argument("paths", type=Path, nargs="+")
    args = parser.parse_args()
    if args.command == "verify-vellum-provider":
        try:
            verify_vellum_providers(args.lock, args.architectures, args.bundles)
        except (OSError, ValueError, KeyError, RuntimeError) as error:
            print(f"error: Vellum provider verification: {error}", file=sys.stderr)
            return 2
        return 0
    try:
        if args.command == "digest":
            print(bundle_digest(args.bundle, args.filter))
        elif args.command == "write-manifest":
            write_signed_payload_manifest(args.output, args.roots, args.filter)
        elif args.command == "destinations":
            validate_destinations(args.paths)
        elif args.command == "outputs":
            validate_outputs(args.paths)
        elif args.command == "freeze":
            freeze_components(args.snapshot, args.manifest, args.components, args.filter, args.version)
        elif args.command == "verify-snapshot":
            verify_snapshot(args.expanded, args.snapshot, args.manifest)
        elif args.command == "publish":
            if len(args.paths) not in (2, 4):
                parser.error("expected one or two source and destination pairs")
            publish_outputs(list(zip(args.paths[::2], args.paths[1::2])))
        else:
            verify_component(args.expanded, args.package, args.identifier, args.choice,
                             args.install_dir, args.bundle, args.executable)
    except (OSError, ValueError, ET.ParseError) as error:
        print(f"error: packaged payload verification: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
