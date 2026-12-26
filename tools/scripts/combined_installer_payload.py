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
import sys
import unicodedata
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


def verify_vellum_providers(lock: Path, architectures: str, bundles: list[Path]) -> None:
    bundle_suffixes = {".app", ".component", ".vst3", ".clap", ".aaxplugin",
                       ".bundle", ".appex", ".xpc", ".plugin"}
    expected = None
    for bundle in bundles:
        bundle = bundle.absolute()
        if not bundle.exists():
            raise ValueError(f"missing provider scan root: {bundle}")
        if not stat.S_ISDIR(bundle.lstat().st_mode):
            raise ValueError(f"provider scan root must be a real directory: {bundle}")

        def has_provider(path: Path) -> bool:
            for current, _, names in os.walk(path, followlinks=False):
                if any(name.casefold() == VELLUM_PROVIDER.casefold() for name in names):
                    return True
            return False

        def walk(path: Path) -> list[Path]:
            found: list[Path] = []
            with os.scandir(path) as entries:
                children = sorted(entries, key=lambda entry: entry.name.casefold())
                for entry in children:
                    child = Path(entry.path)
                    mode = entry.stat(follow_symlinks=False).st_mode
                    if stat.S_ISLNK(mode):
                        # A linked ancestor can hide a provider outside the
                        # private staging tree. Follow only to determine
                        # whether it contains the provider; ordinary framework
                        # links such as Versions/Current remain supported.
                        if entry.is_dir(follow_symlinks=True):
                            target = child.resolve(strict=True)
                            if has_provider(target):
                                raise ValueError(f"unexpected Vellum UI provider path: {child}")
                            continue
                        if entry.name.casefold() == VELLUM_PROVIDER.casefold():
                            found.append(child)
                        continue
                    if stat.S_ISDIR(mode):
                        found.extend(walk(child))
                    elif entry.name.casefold() == VELLUM_PROVIDER.casefold():
                        found.append(child)
            return found

        for provider in walk(bundle):
            if tuple(part.casefold() for part in provider.parts[-3:-1]) == ("contents", "macos"):
                raise ValueError(f"development-only Vellum D15 GPU-audio runtime found in {bundle}")
            relative = provider.relative_to(bundle)
            if relative.parts[-3:] != ("Contents", "Frameworks", VELLUM_PROVIDER):
                raise ValueError(f"unexpected Vellum UI provider path: {provider}")
            # The scan root may be a bundle or a generic content component.
            # Derive the containing bundle from the literal Contents boundary
            # so content roots receive the same policy as top-level bundles.
            containing = bundle.joinpath(*relative.parts[:-3]) if len(relative.parts) > 3 else bundle
            containing_is_bundle = containing.suffix.casefold() in bundle_suffixes
            if not containing_is_bundle or not stat.S_ISREG(provider.lstat().st_mode):
                raise ValueError(f"unexpected Vellum UI provider path: {provider}")
            if expected is None:
                expected = pinned_vellum_provider_digest(lock, architectures)
            if file_digest(provider) != expected:
                raise ValueError(f"Vellum UI provider does not match the pinned SDK: {provider}")


def signed_payload_manifest(roots: list[Path], filters: list[str]) -> dict[str, list[str]]:
    """Return install-relative file/link identities from private component roots.

    Directory entries are retained so extracted payloads can be checked for
    mode and install-path identity. Shared directories are allowed; any file,
    link, or directory conflict is rejected across component roots.
    """
    patterns = [re.compile(pattern) for pattern in filters]
    result: dict[str, list[str]] = {}
    paths: dict[str, tuple[str, str]] = {}

    def key_for(relative: str) -> str:
        return unicodedata.normalize("NFC", relative).casefold()

    def add_entry(relative: str, identity: list[str]) -> None:
        folded = key_for(relative)
        kind = identity[0]
        previous = paths.get(folded)
        if previous is not None and not (kind == previous[0] == "dir"):
            raise ValueError(f"signed payload roots overlap at {relative}")
        ancestors = folded.split("/")
        for index in range(1, len(ancestors)):
            ancestor = paths.get("/".join(ancestors[:index]))
            if ancestor is not None and ancestor[0] != "dir":
                raise ValueError(f"signed payload roots overlap at {relative}")
        prefix = folded + "/"
        if kind != "dir" and any(existing.startswith(prefix) for existing in paths):
            raise ValueError(f"signed payload roots overlap at {relative}")
        paths[folded] = (kind, relative)
        result[relative] = identity

    def walk(root: Path, path: Path) -> None:
        relative = path.relative_to(root).as_posix()
        if relative != "." and any(pattern.search(relative) for pattern in patterns):
            return
        mode = path.lstat().st_mode
        if stat.S_ISLNK(mode):
            add_entry(relative, ["link", os.readlink(path)])
        elif stat.S_ISREG(mode):
            add_entry(relative, ["file", file_digest(path)])
        elif stat.S_ISDIR(mode):
            if relative != ".":
                add_entry(relative, ["dir", str(stat.S_IMODE(mode))])
            with os.scandir(path) as entries:
                children = sorted(entry.name for entry in entries)
            for name in children:
                walk(root, path / name)
        else:
            raise ValueError(f"unsupported signed payload entry: {path}")

    for root in roots:
        root = root.absolute()
        if not stat.S_ISDIR(root.lstat().st_mode):
            raise ValueError(f"signed payload root must be a real directory: {root}")
        walk(root, root)
    return dict(sorted(result.items()))


def write_signed_payload_manifest(output: Path, roots: list[Path], filters: list[str]) -> None:
    payload = signed_payload_manifest(roots, filters)
    document = {
        "schema": SIGNED_PAYLOAD_MANIFEST_SCHEMA,
        "payload": payload,
    }
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def verify_component_payload(expanded: Path, package: str, identifier: str,
                             staged_root: Path, filters: list[str]) -> None:
    """Compare one extracted component's identity and every payload entry."""
    component = expanded / package
    info = ET.parse(component / "PackageInfo").getroot()
    if (info.tag != "pkg-info" or info.get("identifier") != identifier
            or info.get("install-location") != "/"):
        raise ValueError(f"component identity/install-location mismatch: {package}")
    distribution = ET.parse(expanded / "Distribution").getroot()
    refs = [ref for ref in distribution.findall("pkg-ref") if ref.get("id") == identifier]
    if len(refs) != 1 or (refs[0].text or "").strip() not in (package, "#" + package):
        raise ValueError(f"component archive reference mismatch: {package}")
    choices = [choice for choice in distribution.findall("choice")
               if any(ref.get("id") == identifier for ref in choice.findall("pkg-ref"))]
    if len(choices) != 1:
        raise ValueError(f"component choice mapping mismatch: {package}")
    payload = component / "Payload"
    if not stat.S_ISDIR(payload.lstat().st_mode):
        raise ValueError(f"component payload was not expanded: {package}")
    expected = signed_payload_manifest([staged_root], filters)
    actual = signed_payload_manifest([payload], filters)
    if actual != expected:
        raise ValueError(f"component payload differs from staged root: {package}")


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
    info = ET.parse(expanded / package / "PackageInfo").getroot()
    if info.tag != "pkg-info" or info.get("identifier") != identifier or info.get("install-location") != "/":
        raise ValueError(f"packaged component identity/install-location mismatch: {package}")
    distribution = ET.parse(expanded / "Distribution").getroot()
    # productbuild appends a metadata-only pkg-ref for the same receipt.
    # Count archive locations separately, including any competing locations.
    refs = [(ref.text or "").strip() for ref in distribution.findall("pkg-ref")
            if ref.get("id") == identifier and (ref.text or "").strip()]
    choices = [node for node in distribution.findall("choice") if node.get("id") == choice]
    outline_entries = [node for node in distribution.findall("./choices-outline//line")
                       if node.get("choice") == choice]
    if (len(refs) != 1 or refs[0] not in (package, "#" + package, "#" + quote(package, safe=""))
            or len(choices) != 1
            or len(outline_entries) != 1
            or [ref.get("id") for ref in choices[0].findall("pkg-ref")] != [identifier]):
        raise ValueError(f"packaged component choice/reference mismatch: {package}")
    # Every component this recipe builds installs its staged tree at /. Another
    # component must not overwrite a verified bundle or replace its ancestors.
    for other in expanded.iterdir():
        if other.suffix != ".pkg" or other.name == package:
            continue
        if not stat.S_ISDIR(other.lstat().st_mode):
            raise ValueError(f"component must be a real directory: {other}")
        other_info = ET.parse(other / "PackageInfo").getroot()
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
    payload = commands.add_parser("payload")
    payload.add_argument("expanded", type=Path)
    payload.add_argument("package")
    payload.add_argument("identifier")
    payload.add_argument("staged_root", type=Path)
    payload.add_argument("--filter", action="append", default=[])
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
        elif args.command == "payload":
            verify_component_payload(args.expanded, args.package, args.identifier,
                                     args.staged_root, args.filter)
        else:
            verify_component(args.expanded, args.package, args.identifier, args.choice,
                             args.install_dir, args.bundle, args.executable)
    except (OSError, ValueError, ET.ParseError) as error:
        print(f"error: packaged payload verification: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
