#!/usr/bin/env python3
"""Check the committed Pulp public-header inventory and changes since the merge base."""

from __future__ import annotations

import argparse
import json
import posixpath
import re
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Any

POLICY = "docs/policies/sdk-public-surface.json"
INVENTORY = "docs/status/consumption-profiles.json"


def _git(root: Path, *args: str) -> bytes:
    result = subprocess.run(["git", *args], cwd=root, capture_output=True)
    if result.returncode:
        raise ValueError(result.stderr.decode("utf-8", "replace").strip() or f"git {args[0]} failed")
    return result.stdout


@dataclass(frozen=True)
class TreeEntry:
    path: str
    mode: str
    kind: str
    object_id: str

    @property
    def regular_blob(self) -> bool:
        return self.mode == "100644" and self.kind == "blob"


class Revision:
    """Resolve the ref once. Read blobs by object ID, including in a dirty worktree."""

    def __init__(self, root: Path, ref: str):
        self.root = root
        self.name = _git(root, "rev-parse", "--verify", "--end-of-options",
                         f"{ref}^{{commit}}").decode("ascii").strip()
        self._entries: dict[str, TreeEntry] = {}
        for row in _git(root, "ls-tree", "-r", "-z", self.name).decode("utf-8").split("\0"):
            if row:
                meta, path = row.split("\t", 1)
                mode, kind, oid = meta.split()
                self._entries[path] = TreeEntry(path, mode, kind, oid)

    def entries(self) -> dict[str, TreeEntry]:
        return self._entries

    def entry(self, path: str) -> TreeEntry | None:
        return self._entries.get(path)

    def bytes(self, path: str) -> bytes:
        entry = self.entry(path)
        if not entry or not entry.regular_blob:
            raise ValueError(f"missing or not a regular Git blob: {path}")
        return _git(self.root, "cat-file", "blob", entry.object_id)

    def text(self, path: str) -> str:
        return self.bytes(path).decode("utf-8")

    def document(self, path: str) -> dict:
        def unique(pairs):
            obj = dict(pairs)
            if len(obj) != len(pairs):
                raise ValueError(f"duplicate field in {path}")
            return obj

        data = json.loads(self.text(path), object_pairs_hook=unique)
        if not isinstance(data, dict):
            raise ValueError(f"expected object in {path}")
        return data


def _safe_exact_relative(path: Any) -> bool:
    return (isinstance(path, str) and bool(re.fullmatch(r"[A-Za-z0-9_./-]+", path))
            and not any(part in {"", ".", ".."} for part in path.split("/")))


def _normalise_term(value: str) -> str:
    value = re.sub(r"([a-z0-9])([A-Z])", r"\1 \2", value)
    value = re.sub(r"([A-Z]+)([A-Z][a-z])", r"\1 \2", value)
    return " ".join(re.findall(r"[a-z0-9]+", value.lower()))


def _term_count(value: str, term: str) -> int:
    return len(re.findall(r"(?=\b" + re.escape(term) + r"\b)", _normalise_term(value)))


def _validate_policy(policy: dict) -> list[str]:
    required = {"schema_version", "public_header_roots", "inventory", "inventory_root_aliases",
                "inventory_exceptions", "product_terms"}
    errors = [f"policy missing field: {k}" for k in sorted(required - policy.keys())]
    errors.extend(f"policy unknown field: {k}" for k in sorted(policy.keys() - required))
    if type(policy.get("schema_version")) is not int or policy["schema_version"] != 1:
        errors.append("invalid SDK policy version")
    if policy.get("inventory") != INVENTORY:
        errors.append(f"inventory path cannot change from {INVENTORY}")
    for key in ("public_header_roots", "inventory_exceptions", "product_terms"):
        values = policy.get(key)
        if (not isinstance(values, list) or not all(isinstance(x, str) for x in values)
                or len(set(values)) != len(values) or (not values and key != "inventory_exceptions")):
            errors.append(f"invalid or duplicate entries in {key}")
    aliases = policy.get("inventory_root_aliases")
    if not isinstance(aliases, dict):
        errors.append("inventory_root_aliases must be an object")
    if errors:
        return errors
    for alias, target in aliases.items():
        # Only the historical census spelling may contain a parent component.
        if (not _safe_exact_relative(target) or not _safe_exact_relative(alias.replace("/../", "/"))
                or "/../" not in alias or posixpath.normpath(alias) != target):
            errors.append(f"invalid inventory root alias: {alias}")
    for path in policy["inventory_exceptions"]:
        if not _safe_exact_relative(path):
            errors.append(f"invalid inventory exception: {path}")
    for term in policy["product_terms"]:
        if not term or _normalise_term(term) != term:
            errors.append(f"invalid product term: {term}")
    return errors


def _inventory_entries(document: dict, inventory_root_aliases: dict | None = None):
    sources, destinations, owners, errors = set(), set(), {}, []
    rows = document.get("public_headers_by_root")
    if not isinstance(rows, dict):
        return set(), set(), ["missing public_headers_by_root inventory"]
    aliases = inventory_root_aliases or {}
    for raw, names in rows.items():
        root = aliases.get(raw, raw)
        if not _safe_exact_relative(root) or not isinstance(names, list):
            errors.append(f"invalid inventory root or names: {raw}")
            continue
        # Empty SDK dependency rows need no public include directory. Every
        # actual destination is already relative to its declared include root.
        if names and posixpath.basename(root) != "include":
            errors.append(f"inventory root must be an include directory: {raw}")
            continue
        for name in names:
            if not _safe_exact_relative(name):
                errors.append(f"invalid inventory name: {name!r}")
                continue
            source = f"{root}/{name}"
            # Inventory names are ASCII. The same SDK must install on
            # case-insensitive volumes, even when CI runs on a Linux host.
            key = name.casefold()
            if owners.setdefault(key, source) != source:
                errors.append(f"multiple sources for {key}: {owners[key]}, {source}")
            sources.add(source)
            destinations.add(name)
    # A file in one root can shadow a parent directory in another. Inspect
    # the assembled destination tree so row order cannot hide a conflict.
    for key, source in owners.items():
        parent = posixpath.dirname(key)
        while parent:
            if parent in owners:
                errors.append(f"{parent} is both a file and a directory: {owners[parent]}, {source}")
            parent = posixpath.dirname(parent)
    for alias in aliases.keys() - rows.keys():
        errors.append(f"unused inventory root alias: {alias}")
    return sources, destinations, errors


def _root_pattern(root: str):
    return re.compile(re.escape(root).replace(r"\*", "[^/]+") + r"(?:/|$)")


def _public_symlinks(revision: Revision, roots=()) -> list[str]:
    # Tree listings never descend through a link. Inspect every link before
    # selecting leaves by suffix, including an include directory itself. A
    # link can also hide an entire registered root when it is an ancestor of
    # that root, so compare each link component against both literal and
    # wildcard root components before accepting the inventory.
    registered = [_root_pattern(root) for root in roots]

    def is_root_ancestor(path: str, root: str) -> bool:
        link_parts = path.split("/")
        root_parts = root.split("/")
        if len(link_parts) > len(root_parts):
            return False
        return all(expected == "*" or actual == expected
                   for actual, expected in zip(link_parts, root_parts))

    return [f"public include symlink: {path}" for path, entry in revision.entries().items()
            if entry.mode == "120000" and (
                re.search(r"(?:^|/)include(?:$|/(?:pulp|pulp_tooling)(?:/|$))", path)
                or any(pattern.match(path) for pattern in registered)
                or any(is_root_ancestor(path, root) for root in roots))]


def _headers(revision: Revision, roots, errors: list[str], *, optional=False) -> set[str]:
    paths = [p for p in revision.entries() if p.endswith((".h", ".hpp", ".inc"))]
    headers = set()
    for root in roots:
        if not _safe_exact_relative(root.replace("*", "x")):
            errors.append(f"noncanonical public root: {root}")
            continue
        prefix = _root_pattern(root)
        matches = {path for path in paths if prefix.match(path)}
        if not matches and not optional:
            errors.append(f"public root matches no headers: {root}")
        headers.update(matches)
    return headers


def _continuity(previous: dict, current: dict) -> list[str]:
    errors = []
    if previous["inventory_root_aliases"] != current["inventory_root_aliases"]:
        errors.append("inventory root aliases path cannot change")
    for name, label in [("public_header_roots", "public root"), ("product_terms", "product term")]:
        for item in set(previous[name]) - set(current[name]):
            errors.append(f"policy removed required {label}: {item}")
    for exception in set(current["inventory_exceptions"]) - set(previous["inventory_exceptions"]):
        errors.append(f"new inventory exception: {exception}")
    return errors


def check(root: Path, base: str, candidate: str) -> list[str]:
    revision = Revision(root, candidate)
    base_sha = _git(root, "rev-parse", "--verify", "--end-of-options", f"{base}^{{commit}}").strip()
    common = _git(root, "merge-base", base_sha.decode("ascii"), revision.name).decode("ascii").strip()
    return _compare(revision, Revision(root, common))


def _conventional_headers(revision: Revision) -> set[str]:
    """Recognize the public include layout without relying on policy data."""
    return {p for p in revision.entries()
            if p.endswith((".h", ".hpp", ".inc"))
            and re.search(r"(?:^|/)include/(?:pulp|pulp_tooling)/", p)}


def _compare(revision: Revision, before: Revision) -> list[str]:
    if not revision.entry(POLICY):
        if before.entry(POLICY):
            return [f"cannot remove SDK policy: {POLICY}"]
        return sorted(_public_symlinks(revision) + _header_changes(revision, before, set(), set(), []))

    policy = revision.document(POLICY)
    errors = _validate_policy(policy)
    if errors:
        return errors
    previous_roots = []
    if before.entry(POLICY):
        previous = before.document(POLICY)
        errors = _validate_policy(previous)
        if errors:
            return errors
        previous_roots = previous["public_header_roots"]
        errors.extend(_continuity(previous, policy))

    sources, _, problems = _inventory_entries(revision.document(INVENTORY),
                                              policy["inventory_root_aliases"])
    errors.extend(problems)
    errors.extend(_public_symlinks(revision, policy["public_header_roots"]))
    headers = _headers(revision, policy["public_header_roots"], errors)
    exceptions = set(policy["inventory_exceptions"])
    for path in headers - sources - exceptions:
        errors.append(f"public header is absent from the installed-SDK inventory: {path}")
    for path in sources - headers:
        errors.append(f"inventory references a missing public header: {path}")
    for path in exceptions - (headers - sources):
        errors.append(f"unused inventory exception: {path}")

    # Only registered roots and conventional paths at the base can grandfather a header.
    original_headers = _headers(before, previous_roots, errors, optional=True)
    errors.extend(_header_changes(revision, before, headers, original_headers, policy["product_terms"]))
    return sorted(errors)


def _header_changes(revision: Revision, before: Revision, registered: set[str],
                    previous: set[str], product_terms: list[str]) -> list[str]:
    headers = _conventional_headers(revision) | registered
    original_headers = _conventional_headers(before) | previous
    errors = []
    groups: dict[str, list[str]] = {}
    changed = set()
    for path in sorted(headers):
        entry = revision.entry(path)
        if not entry.regular_blob:
            errors.append(f"public header is not a regular Git blob: {path}")
            continue
        groups.setdefault(entry.object_id, []).append(path)
        prior = before.entry(path) if path in original_headers else None
        if prior == entry:
            continue
        changed.add(path)
        if not prior and {"example", "examples", "test", "tests"}.intersection(path.casefold().split("/")[:-1]):
            errors.append(f"new test or example directory: {path}")
        if not product_terms:
            continue
        old = before.text(path) if prior and prior.regular_blob else ""
        new = revision.text(path)
        for term in product_terms:
            if ((not prior and _term_count(path, term))
                    or _term_count(new, term) > _term_count(old, term)):
                errors.append(f"changed public header introduces product term {term!r}: {path}")
    for paths in groups.values():
        if len(paths) > 1 and changed.intersection(paths):
            errors.append(f"changed public headers are exact duplicates: {', '.join(paths)}")
    return sorted(errors)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--base", required=True)
    parser.add_argument("--candidate", required=True)
    args = parser.parse_args()
    try:
        errors = check(args.root.resolve(), args.base, args.candidate)
    except (OSError, ValueError) as exc:
        errors = [str(exc)]
    if errors:
        print("sdk-public-surface: FAIL")
        print("\n".join(f"  - {error}" for error in errors))
        return 1
    print("sdk-public-surface: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
