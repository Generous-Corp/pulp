#!/usr/bin/env python3
"""Fail closed when a Pulp SDK public surface becomes product-specific.

The source scan is intentionally narrow. It protects the shared SDK boundary
without trying to infer product ownership from every word in the repository.
Changed public headers may not introduce a product term, an exact duplicate
public implementation, or a control contract that is absent from the unified
controls manifest. The installed-prefix mode additionally checks inventory
parity and rejects product/example directories in the shipped include tree.
"""

from __future__ import annotations

import argparse
import fnmatch
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

POLICY = Path("docs/policies/sdk-public-surface.json")
CONTROL_MANIFEST = Path("docs/status/sdk-unified-controls.json")
INVENTORY = Path("docs/status/consumption-profiles.json")
HEADER_SUFFIXES = {".h", ".hpp", ".inc"}
HEADER_RE = re.compile(r"^core/[^/]+/include/pulp/.*\.(?:h|hpp|inc)$")


def load_json(root: Path, relative: Path) -> dict:
    value = json.loads((root / relative).read_text(encoding="utf-8"))
    if not isinstance(value, dict):
        raise ValueError(f"{relative} must contain an object")
    return value


def headers(root: Path) -> list[Path]:
    return sorted(
        path
        for path in root.glob("core/*/include/pulp/**/*")
        if path.is_file() and path.suffix in HEADER_SUFFIXES
    )


def relative(root: Path, path: Path) -> str:
    return path.relative_to(root).as_posix()


def changed_paths(root: Path, base: str | None) -> set[str]:
    if not base:
        return set()
    result = subprocess.run(
        ["git", "diff", "--name-only", f"{base}...HEAD"],
        cwd=root,
        text=True,
        encoding="utf-8",
        capture_output=True,
        check=False,
    )
    if result.returncode != 0:
        raise RuntimeError(result.stderr.strip() or "git diff failed")
    return {line.strip() for line in result.stdout.splitlines() if line.strip()}


def source_inventory(root: Path, document: dict) -> set[str]:
    inventory: set[str] = set()
    for root_name, names in document.get("public_headers_by_root", {}).items():
        for name in names:
            inventory.add(f"{root_name}/{name}")
    return inventory


def matches_any(path: str, patterns: list[str]) -> bool:
    return any(fnmatch.fnmatch(path, pattern) for pattern in patterns)


def control_rows(root: Path, manifest: dict) -> tuple[dict[str, dict], list[str]]:
    errors: list[str] = []
    rows = manifest.get("controls")
    if not isinstance(rows, list):
        return {}, [f"{CONTROL_MANIFEST}: controls must be a list"]
    found: dict[str, dict] = {}
    for row in rows:
        if not isinstance(row, dict):
            errors.append("unified control row must be an object")
            continue
        identity = row.get("id")
        if not isinstance(identity, str) or not identity:
            errors.append("unified control row has no id")
            continue
        if identity in found:
            errors.append(f"duplicate unified control id: {identity}")
            continue
        found[identity] = row
        for field in ("headers", "unified_controls", "consumers"):
            if not isinstance(row.get(field), list) or not row[field]:
                errors.append(f"{identity}: {field} must be a non-empty list")
        doc = row.get("docs")
        if not isinstance(doc, str) or not (root / "docs" / doc).is_file():
            errors.append(f"{identity}: docs path is missing or unreadable: {doc!r}")
        for header in row.get("headers", []):
            if not isinstance(header, str):
                errors.append(f"{identity}: header path must be a string")
                continue
            if not any((root / f"core/{part}/include/{header}").is_file()
                       for part in [p.name for p in (root / "core").iterdir() if p.is_dir()]):
                errors.append(f"{identity}: public header does not exist: {header}")
    return found, errors


def check(root: Path, base: str | None, sdk_prefix: Path | None) -> list[str]:
    policy = load_json(root, POLICY)
    manifest = load_json(root, CONTROL_MANIFEST)
    inventory_document = load_json(root, INVENTORY)
    errors: list[str] = []
    if policy.get("schema_version") != 1:
        errors.append(f"{POLICY}: unsupported schema_version")
    if manifest.get("schema_version") != 1:
        errors.append(f"{CONTROL_MANIFEST}: unsupported schema_version")

    rows, row_errors = control_rows(root, manifest)
    errors.extend(row_errors)
    all_headers = headers(root)
    all_relative = {relative(root, path): path for path in all_headers}
    inventory = source_inventory(root, inventory_document)
    exceptions = policy.get("inventory_exceptions", [])
    for path in sorted(all_relative):
        if path not in inventory and not matches_any(path, exceptions):
            errors.append(f"public header is absent from the installed-SDK inventory: {path}")

    changed = changed_paths(root, base)
    changed_headers = sorted(path for path in changed if HEADER_RE.match(path))
    product_terms = [str(term).lower() for term in policy.get("product_terms", [])]
    compatibility = policy.get("compatibility_terms", {})
    for path in changed_headers:
        source = root / path
        if not source.is_file():
            continue
        text = source.read_text(encoding="utf-8", errors="replace").lower()
        for term in product_terms:
            if re.search(r"(?<![a-z0-9])" + re.escape(term) + r"(?![a-z0-9])", text):
                errors.append(f"changed public header introduces product term {term!r}: {path}")
        for term, allowed in compatibility.items():
            if re.search(r"(?<![a-z0-9])" + re.escape(str(term).lower()) + r"(?![a-z0-9])", text):
                if not matches_any(path, [str(item) for item in allowed]):
                    errors.append(f"changed public header introduces compatibility term {term!r} outside its allowlist: {path}")

        marker_text = " ".join([path.lower(), text])
        if any(marker in marker_text for marker in policy.get("control_markers", [])):
            referenced = [
                identity for identity, row in rows.items()
                if path.removeprefix("core/").split("/include/", 1)[-1] in row.get("headers", [])
            ]
            if len(referenced) != 1:
                errors.append(
                    f"changed reusable control header must have exactly one unified-controls row: {path}"
                )

    changed_bytes: dict[str, str] = {}
    for path in changed_headers:
        source = root / path
        if source.is_file():
            digest = hashlib.sha256(source.read_bytes()).hexdigest()
            if digest in changed_bytes.values():
                other = next(name for name, value in changed_bytes.items() if value == digest)
                errors.append(f"changed public headers are exact duplicates: {other} and {path}")
            changed_bytes[path] = digest

    if sdk_prefix is not None:
        prefix = sdk_prefix.resolve()
        for path in all_headers:
            installed = prefix / "include" / path.relative_to(path.parents[2])
            # core/<module>/include/pulp/... -> include/pulp/...
            installed = prefix / "include" / Path(*path.parts[3:])
            if not installed.is_file():
                errors.append(f"installed SDK is missing public header: {installed.relative_to(prefix)}")
        include_root = prefix / "include"
        if include_root.is_dir():
            for path in include_root.rglob("*"):
                if not path.is_file():
                    continue
                rel = path.relative_to(include_root).as_posix().lower()
                if any(token in rel.split("/") for token in ("examples", "physical-studio", "swam", "pms")):
                    errors.append(f"installed SDK include tree contains product/example content: {rel}")

    return errors


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--base", default="origin/main")
    parser.add_argument("--sdk-prefix", type=Path)
    args = parser.parse_args(argv)
    try:
        errors = check(args.root.resolve(), args.base, args.sdk_prefix)
    except (OSError, ValueError, RuntimeError) as error:
        print(f"sdk-public-surface: FAIL: {error}", file=sys.stderr)
        return 2
    if errors:
        print("sdk-public-surface: FAIL", file=sys.stderr)
        for error in errors:
            print(f"  - {error}", file=sys.stderr)
        return 1
    print("sdk-public-surface: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
