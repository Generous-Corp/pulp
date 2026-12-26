#!/usr/bin/env python3
"""Fail closed when a Pulp SDK public surface becomes product-specific.

The checker reads the candidate Git revision, rather than mixing Git path
selection with working-tree bytes. Its policy document declares the public
roots, inventory and unified-control manifest, so a missing or malformed field
cannot silently widen or narrow the protected surface.
"""

from __future__ import annotations

import argparse
import difflib
import fnmatch
import hashlib
import json
import posixpath
import re
import subprocess
import sys
from pathlib import Path, PurePosixPath
from typing import Any

POLICY = Path("docs/policies/sdk-public-surface.json")
HEADER_SUFFIXES = {".h", ".hpp", ".inc"}
SAFE_RELATIVE = re.compile(r"^[A-Za-z0-9._/-]+$")
CANONICAL_ID = re.compile(r"^[a-z0-9]+(?:-[a-z0-9]+)*$")
CANONICAL_HEADER = re.compile(r"^pulp/[A-Za-z0-9._/-]+\.(?:h|hpp|inc)$")


def _git(root: Path, *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(
        ["git", *args], cwd=root, text=True, encoding="utf-8", errors="replace",
        capture_output=True, check=False,
    )
    if check and result.returncode != 0:
        raise RuntimeError(result.stderr.strip() or f"git {' '.join(args)} failed")
    return result


def _git_bytes(root: Path, *args: str, check: bool = True) -> subprocess.CompletedProcess[bytes]:
    result = subprocess.run(
        ["git", *args], cwd=root, capture_output=True, check=False,
    )
    if check and result.returncode != 0:
        raise RuntimeError(result.stderr.decode("utf-8", "replace").strip()
                           or f"git {' '.join(args)} failed")
    return result


class Revision:
    """Lossless file and path access to one committed Git tree."""

    def __init__(self, root: Path, name: str = "HEAD") -> None:
        self.root = root
        self.name = _git(root, "rev-parse", "--verify", f"{name}^{{commit}}").stdout.strip()

    def files(self) -> list[str]:
        result = _git_bytes(self.root, "ls-tree", "-r", "-z", "--name-only", self.name)
        paths: list[str] = []
        for raw in result.stdout.split(b"\0"):
            if not raw:
                continue
            try:
                path = raw.decode("utf-8", "strict")
            except UnicodeDecodeError as error:
                raise RuntimeError(f"unsupported non-UTF-8 Git path: {raw!r}") from error
            if "\n" in path or "\r" in path:
                raise RuntimeError(f"unsupported newline in Git path: {path!r}")
            paths.append(path)
        return paths

    def exists(self, path: str) -> bool:
        result = _git(self.root, "cat-file", "-e", f"{self.name}:{path}", check=False)
        return result.returncode == 0

    def bytes(self, path: str) -> bytes:
        result = subprocess.run(
            ["git", "show", f"{self.name}:{path}"], cwd=self.root,
            capture_output=True, check=False,
        )
        if result.returncode != 0:
            raise RuntimeError(result.stderr.decode("utf-8", "replace").strip() or f"cannot read {path}")
        return result.stdout

    def text(self, path: str) -> str:
        try:
            return self.bytes(path).decode("utf-8", "strict")
        except UnicodeDecodeError as error:
            raise RuntimeError(f"unsupported non-UTF-8 contents: {path}") from error


def _normalise_path(path: str) -> str:
    return posixpath.normpath(path.replace("\\", "/")).lstrip("./")


def _safe_relative(value: str) -> bool:
    return bool(value) and bool(SAFE_RELATIVE.fullmatch(value)) and not value.startswith("/") and ".." not in PurePosixPath(value).parts


def _safe_pattern(value: str) -> bool:
    return bool(value) and not value.startswith("/") and ".." not in PurePosixPath(value.replace("*", "x").replace("?", "x")).parts and "\\" not in value


def _normalise_term(value: str) -> str:
    # Product vocabulary also appears in C++ identifiers and filenames. Split
    # the two common CamelCase boundaries before lower-casing so
    # `PhysicalStudioKnob`, `SWAMReference`, and `GestureChordJam` cannot evade
    # a multi-word policy term while ordinary punctuation remains a separator.
    separated = re.sub(r"([a-z0-9])([A-Z])", r"\1 \2", value)
    separated = re.sub(r"([A-Z]+)([A-Z][a-z])", r"\1 \2", separated)
    return " ".join(re.findall(r"[a-z0-9]+", separated.lower()))


def _contains_term(value: str, term: str) -> bool:
    needle = _normalise_term(term)
    haystack = _normalise_term(value)
    if not needle:
        return False
    words = haystack.split()
    target = needle.split()
    return any(words[index:index + len(target)] == target for index in range(len(words) - len(target) + 1))


def _matches(path: str, patterns: list[str]) -> bool:
    return any(fnmatch.fnmatch(path, pattern) for pattern in patterns)


def _under_declared_root(path: str, pattern: str) -> bool:
    prefix = pattern.rstrip("/")
    escaped = re.escape(prefix).replace(r"\*", "[^/]*").replace(r"\?", "[^/]")
    return bool(re.fullmatch(escaped + r"/.*", path))


def _installed_name(source_path: str) -> str:
    marker = "/include/"
    if marker not in source_path:
        raise ValueError(f"public header root has no include segment: {source_path}")
    return source_path.split(marker, 1)[1]


def _validate_policy(policy: dict[str, Any]) -> list[str]:
    required = {
        "schema_version", "public_header_roots", "inventory", "product_terms",
        "compatibility_terms", "staged_path_compatibility", "inventory_exceptions", "control_markers",
        "control_header_patterns", "unified_control_seams", "unified_control_manifest",
        "staged_header_allowlist", "consumer_evidence",
    }
    errors: list[str] = []
    missing = sorted(required - set(policy))
    if missing:
        errors.append(f"policy is missing required fields: {', '.join(missing)}")
    unknown = sorted(set(policy) - required)
    if unknown:
        errors.append(f"policy has unknown fields: {', '.join(unknown)}")
    if policy.get("schema_version") != 1:
        errors.append("policy schema_version must be 1")
    list_fields = (
        "public_header_roots", "product_terms", "control_markers",
        "control_header_patterns", "unified_control_seams", "consumer_evidence",
    )
    for field in list_fields:
        value = policy.get(field)
        if not isinstance(value, list) or not value or not all(isinstance(item, str) and item for item in value):
            errors.append(f"policy {field} must be a non-empty list of strings")
    for root in policy.get("public_header_roots", []) if isinstance(policy.get("public_header_roots"), list) else []:
        if not isinstance(root, str) or not _safe_pattern(root):
            errors.append(f"policy public_header_roots contains an unsafe pattern: {root!r}")
    for field in ("product_terms", "control_markers"):
        for term in policy.get(field, []) if isinstance(policy.get(field), list) else []:
            if not _normalise_term(term):
                errors.append(f"policy {field} contains an unusable term: {term!r}")
    allowlist = policy.get("staged_header_allowlist")
    if not isinstance(allowlist, list) or not allowlist or not all(
        isinstance(pattern, str) and _safe_pattern(pattern) for pattern in allowlist
    ):
        errors.append("policy staged_header_allowlist must be a non-empty list of safe patterns")
    exceptions = policy.get("inventory_exceptions")
    if not isinstance(exceptions, list) or not all(isinstance(item, str) and item for item in exceptions):
        errors.append("policy inventory_exceptions must be a list of strings")
    for field in ("inventory", "unified_control_manifest"):
        value = policy.get(field)
        if not isinstance(value, str) or not _safe_relative(value):
            errors.append(f"policy {field} must be a safe relative path")
    compatibility = policy.get("compatibility_terms")
    valid_compatibility = isinstance(compatibility, dict) and all(
        isinstance(term, str) and bool(term) and isinstance(patterns, list) and bool(patterns)
        and all(isinstance(pattern, str) and _safe_pattern(pattern) for pattern in patterns)
        for term, patterns in (compatibility.items() if isinstance(compatibility, dict) else [])
    )
    if not valid_compatibility:
        errors.append("policy compatibility_terms must map terms to non-empty safe path lists")
    staged_compatibility = policy.get("staged_path_compatibility")
    valid_staged_compatibility = isinstance(staged_compatibility, dict) and all(
        isinstance(term, str) and bool(term) and isinstance(patterns, list) and bool(patterns)
        and all(isinstance(pattern, str) and _safe_pattern(pattern) for pattern in patterns)
        for term, patterns in (
            staged_compatibility.items() if isinstance(staged_compatibility, dict) else []
        )
    )
    if not valid_staged_compatibility:
        errors.append("policy staged_path_compatibility must map terms to non-empty safe path lists")
    for pattern in policy.get("inventory_exceptions", []) if isinstance(policy.get("inventory_exceptions"), list) else []:
        if not _safe_relative(pattern):
            errors.append(f"policy inventory exception is not a safe relative path: {pattern!r}")
        if any(char in pattern for char in "*?["):
            errors.append(f"policy inventory exception must be exact, not a wildcard: {pattern}")
    if isinstance(policy.get("unified_control_seams"), list) and len(set(policy["unified_control_seams"])) != len(policy["unified_control_seams"]):
        errors.append("policy unified_control_seams contains duplicates")
    if (
        isinstance(policy.get("control_markers"), list)
        and isinstance(policy.get("control_header_patterns"), list)
        and policy.get("control_markers")
        and policy.get("control_header_patterns")
    ):
        for pattern in policy["control_header_patterns"]:
            if not any(_contains_term(pattern, marker) for marker in policy["control_markers"]):
                errors.append(f"control header pattern has no declared control marker: {pattern}")
    return errors


def _load_json(revision: Revision, path: str) -> tuple[dict[str, Any] | None, list[str]]:
    if not revision.exists(path):
        return None, [f"declared file is missing: {path}"]
    try:
        value = json.loads(revision.text(path))
    except (OSError, json.JSONDecodeError) as error:
        return None, [f"{path} is not valid JSON: {error}"]
    if not isinstance(value, dict):
        return None, [f"{path} must contain an object"]
    return value, []


def _changed_paths(root: Path, base: str | None, revision_name: str) -> set[str]:
    if not base:
        return set()
    result = _git_bytes(root, "diff", "--name-only", "-z", "--diff-filter=ACMRTUXB", f"{base}...{revision_name}")
    paths: set[str] = set()
    for raw in result.stdout.split(b"\0"):
        if not raw:
            continue
        try:
            path = raw.decode("utf-8", "strict")
        except UnicodeDecodeError as error:
            raise RuntimeError(f"unsupported non-UTF-8 changed path: {raw!r}") from error
        if "\n" in path or "\r" in path:
            raise RuntimeError(f"unsupported newline in changed path: {path!r}")
        paths.add(path)
    return paths


def _added_lines(base_revision: Revision | None, revision: Revision, path: str) -> list[str]:
    """Return candidate lines that are absent from the same path in the base blob."""
    if base_revision is None or not base_revision.exists(path):
        return revision.text(path).splitlines()
    before = base_revision.text(path).splitlines()
    after = revision.text(path).splitlines()
    added: list[str] = []
    for tag, _i1, _i2, j1, j2 in difflib.SequenceMatcher(None, before, after).get_opcodes():
        if tag in {"replace", "insert"}:
            added.extend(after[j1:j2])
    return added


def _source_headers(revision: Revision, roots: list[str]) -> list[str]:
    return sorted(
        path for path in revision.files()
        if Path(path).suffix in HEADER_SUFFIXES and any(_under_declared_root(path, root) for root in roots)
    )


def _adapter_source_digests(revision: Revision) -> dict[str, str]:
    """Digest adapter headers from the exact candidate tree, never the worktree."""
    digests: dict[str, str] = {}
    for path in revision.files():
        if not path.startswith("integrations/pulp-vellum") or "/include/pulp/" not in path:
            continue
        if Path(path).suffix not in HEADER_SUFFIXES:
            continue
        installed = f"pulp/{path.split('/include/pulp/', 1)[1]}"
        digests[installed] = hashlib.sha256(revision.bytes(path)).hexdigest()
    return digests


def _inventory_entries(document: dict[str, Any]) -> tuple[set[str], set[str], list[str]]:
    errors: list[str] = []
    roots = document.get("public_headers_by_root")
    if not isinstance(roots, dict):
        return set(), set(), ["inventory public_headers_by_root must be an object"]
    entries: set[str] = set()
    installed_entries: set[str] = set()
    for root_name, names in roots.items():
        normalised_root = _normalise_path(root_name) if isinstance(root_name, str) else ""
        if not isinstance(root_name, str) or not _safe_relative(normalised_root):
            errors.append(f"inventory root is not a safe relative path: {root_name!r}")
            continue
        if not isinstance(names, list) or not all(isinstance(name, str) for name in names):
            errors.append(f"inventory root must contain a list of names: {root_name}")
            continue
        for name in names:
            if not _safe_relative(name):
                errors.append(f"inventory header name is unsafe: {name}")
                continue
            path = _normalise_path(f"{normalised_root}/{name}")
            if not _safe_relative(path):
                errors.append(f"inventory header path is unsafe: {path}")
            elif path not in entries:
                entries.add(path)
                try:
                    installed_entries.add(_installed_name(path))
                except ValueError as error:
                    errors.append(str(error))
    return entries, installed_entries, errors


def _control_rows(
    revision: Revision,
    manifest: dict[str, Any],
    policy: dict[str, Any],
    source_headers: set[str],
    inventory: set[str],
) -> tuple[dict[str, dict[str, Any]], list[str]]:
    errors: list[str] = []
    rows = manifest.get("controls")
    if manifest.get("schema_version") != 1:
        errors.append("unified-control manifest schema_version must be 1")
    if not isinstance(rows, list):
        return {}, errors + ["unified-control manifest controls must be a list"]
    found: dict[str, dict[str, Any]] = {}
    header_owner: dict[str, str] = {}
    allowed_seams = set(policy["unified_control_seams"])
    consumer_evidence = set(policy["consumer_evidence"])
    docs_index = revision.text("docs/status/docs-index.yaml")
    for row in rows:
        if not isinstance(row, dict):
            errors.append("unified-control row must be an object")
            continue
        identity = row.get("id")
        if not isinstance(identity, str) or not CANONICAL_ID.fullmatch(identity):
            errors.append(f"unified-control row id is not canonical: {identity!r}")
            continue
        if identity in found:
            errors.append(f"duplicate unified control id: {identity}")
            continue
        found[identity] = row
        for field in ("headers", "unified_controls", "consumers"):
            value = row.get(field)
            if not isinstance(value, list) or not value or not all(isinstance(item, str) and item.strip() for item in value):
                errors.append(f"{identity}: {field} must be a non-empty list of strings")
        if row.get("classification") != "reusable-control":
            errors.append(f"{identity}: classification must be reusable-control")
        seams = row.get("unified_controls", [])
        for seam in seams if isinstance(seams, list) else []:
            if seam not in allowed_seams:
                errors.append(f"{identity}: non-canonical unified control seam: {seam!r}")
        consumers = row.get("consumers", [])
        for consumer in consumers if isinstance(consumers, list) else []:
            if consumer not in consumer_evidence:
                errors.append(f"{identity}: consumer is not in the declared evidence set: {consumer!r}")
        docs = row.get("docs")
        docs_path = f"docs/{docs}" if isinstance(docs, str) else ""
        indexed = bool(re.search(rf"(?m)^\s*path:\s*{re.escape(docs)}\s*$", docs_index))
        is_file = revision.exists(docs_path) and _git(
            revision.root, "cat-file", "-t", f"{revision.name}:{docs_path}"
        ).stdout.strip() == "blob"
        if (not isinstance(docs, str) or not _safe_relative(docs) or not docs.startswith("guides/")
                or not docs.endswith(".md") or not indexed or not is_file):
            errors.append(f"{identity}: docs must reference an existing docs/guides Markdown file: {docs!r}")
        headers = row.get("headers", [])
        for header in headers if isinstance(headers, list) else []:
            if not isinstance(header, str) or not CANONICAL_HEADER.fullmatch(header) or ".." in PurePosixPath(header).parts:
                errors.append(f"{identity}: header path is not canonical: {header!r}")
                continue
            if header not in inventory:
                errors.append(f"{identity}: header is absent from the installed-SDK inventory: {header}")
            if not any(_installed_name(path) == header for path in source_headers):
                errors.append(f"{identity}: public header does not exist: {header}")
            if header in header_owner:
                errors.append(f"header is listed by multiple unified-control rows: {header}")
            else:
                header_owner[header] = identity
    return found, errors


def _load_staged_context(path: Path | None) -> tuple[dict[str, Any], list[str]]:
    if path is None:
        return {"mode": "source", "dropped_headers": [], "generated_headers": {}}, []
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        return {}, [f"staged SDK context is not valid JSON: {error}"]
    if not isinstance(document, dict):
        return {}, ["staged SDK context must contain an object"]
    mode = document.get("mode")
    dropped = document.get("dropped_headers", [])
    generated = document.get("generated_headers", {})
    adapters = document.get("adapter_headers", {})
    revision = document.get("revision")
    installed_headers = document.get("installed_headers", [])
    errors: list[str] = []
    if not isinstance(mode, str) or mode not in {"source", "framework-in-tree"}:
        errors.append(f"staged SDK context mode is invalid: {mode!r}")
    if revision is not None and (not isinstance(revision, str) or not re.fullmatch(r"[0-9a-f]{40}", revision)):
        errors.append("staged SDK context revision must be a full commit SHA")
    if not isinstance(installed_headers, list) or not all(
        isinstance(item, str) and _safe_relative(item) for item in installed_headers
    ):
        errors.append("staged SDK context installed_headers must be a list of safe relative paths")
    if not isinstance(dropped, list) or not all(isinstance(item, str) and _safe_relative(item) for item in dropped):
        errors.append("staged SDK context dropped_headers must be a list of safe relative paths")
    if not isinstance(generated, dict) or not all(
        isinstance(key, str) and _safe_relative(key) and isinstance(value, str)
        and bool(re.fullmatch(r"[0-9a-f]{64}", value))
        for key, value in (generated.items() if isinstance(generated, dict) else [])
    ):
        errors.append("staged SDK context generated_headers must map safe paths to SHA-256 values")
    if not isinstance(adapters, dict) or not all(
        isinstance(key, str) and _safe_relative(key) and isinstance(value, str)
        and bool(re.fullmatch(r"[0-9a-f]{64}", value))
        for key, value in (adapters.items() if isinstance(adapters, dict) else [])
    ):
        errors.append("staged SDK context adapter_headers must map safe paths to SHA-256 values")
    return document, errors


def _check_staged_prefix(
    prefix: Path,
    source_headers: set[str],
    inventory: set[str],
    exceptions: set[str],
    product_terms: list[str],
    compatibility: dict[str, list[str]],
    staged_path_compatibility: dict[str, list[str]],
    staged_header_allowlist: list[str],
    staged_context: dict[str, Any],
) -> list[str]:
    errors: list[str] = []
    include_root = prefix / staged_context.get("include_dir", "include")
    if not include_root.is_dir():
        return [f"staged SDK is missing include directory: {include_root}"]
    dropped = {
        _normalise_path(path) for path in staged_context.get("dropped_headers", [])
    }
    dropped_installed = {
        path.removeprefix("include/") if path.startswith("include/") else path
        for path in dropped
    }
    adapter_headers = staged_context.get("adapter_headers", {})
    expected = {
        _installed_name(path) for path in source_headers
        if path not in exceptions and _installed_name(path) not in dropped_installed
    }
    configured = {
        _normalise_path(path).removeprefix("include/")
        for path in staged_context.get("installed_headers", [])
    }
    if configured:
        expected = configured | {
            _installed_name(path) for path in source_headers
            if path in exceptions or _installed_name(path) in dropped_installed
        }
    allowed_exception_headers = {
        _installed_name(path) for path in source_headers if path in exceptions
    }
    for header in sorted(inventory):
        if header in dropped_installed:
            continue
        installed = include_root / header
        if not installed.is_file():
            errors.append(f"installed SDK is missing public header: include/{header}")
    actual = {
        path.relative_to(include_root).as_posix()
        for path in include_root.rglob("*")
        if path.is_file() and path.suffix in HEADER_SUFFIXES
        and (path.relative_to(include_root).as_posix().startswith("pulp/")
             or path.relative_to(include_root).as_posix().startswith("pulp_tooling/"))
    }
    for header in sorted(expected - actual):
        errors.append(f"installed SDK is missing source public header: include/{header}")
    for extra in sorted((actual - expected) - dropped_installed):
        if extra in allowed_exception_headers or extra in adapter_headers or _matches(extra, staged_header_allowlist):
            continue
        errors.append(f"installed SDK contains a non-inventoried public header: include/{extra}")
    for dropped_header in sorted(dropped_installed & actual):
        errors.append(f"installed Vellum-mode SDK contains intentionally dropped header: include/{dropped_header}")
    for path in prefix.rglob("*"):
        if not path.is_file():
            continue
        rel = path.relative_to(prefix).as_posix()
        try:
            content = path.read_bytes().decode("utf-8", "strict")
        except UnicodeDecodeError:
            content = ""
        for term in product_terms:
            if not (_contains_term(rel, term) or _contains_term(content, term)):
                continue
            installed_header = rel.removeprefix("include/") if rel.startswith("include/") else ""
            source_path = next((source for source in source_headers if _installed_name(source) == installed_header), "")
            if term in staged_path_compatibility and _matches(rel, staged_path_compatibility[term]):
                continue
            if term in compatibility and _matches(source_path, compatibility[term]):
                continue
            errors.append(f"staged SDK contains product-specific path term {term!r}: {rel}")
    for installed_name, expected_digest in staged_context.get("generated_headers", {}).items():
        generated = include_root / installed_name
        if not generated.is_file():
            errors.append(f"installed SDK is missing generated public header: include/{installed_name}")
        elif hashlib.sha256(generated.read_bytes()).hexdigest() != expected_digest:
            errors.append(f"installed generated public header differs from configure output: include/{installed_name}")
    for installed_name, expected_digest in adapter_headers.items():
        adapter = include_root / installed_name
        if not adapter.is_file():
            errors.append(f"installed SDK is missing configured Vellum adapter header: include/{installed_name}")
        elif hashlib.sha256(adapter.read_bytes()).hexdigest() != expected_digest:
            errors.append(f"installed Vellum adapter header differs from configure output: include/{installed_name}")
    if adapter_headers:
        actual_adapter_headers = {
            path.relative_to(include_root).as_posix()
            for path in include_root.rglob("*")
            if path.is_file() and path.suffix in HEADER_SUFFIXES
            and path.relative_to(include_root).as_posix() in adapter_headers
        }
        missing_membership = sorted(actual_adapter_headers - set(adapter_headers))
        for installed_name in missing_membership:
            errors.append(f"installed Vellum adapter header was not enabled in configure context: include/{installed_name}")
    return errors


def check(
    root: Path,
    base: str | None,
    sdk_prefix: Path | None,
    staged_context_path: Path | None = None,
    candidate: str = "HEAD",
) -> list[str]:
    revision = Revision(root, candidate)
    policy, errors = _load_json(revision, POLICY.as_posix())
    if policy is None:
        return errors
    errors.extend(_validate_policy(policy))
    if errors:
        return errors
    inventory_document, inventory_errors = _load_json(revision, policy["inventory"])
    manifest, manifest_errors = _load_json(revision, policy["unified_control_manifest"])
    errors.extend(inventory_errors)
    errors.extend(manifest_errors)
    if inventory_document is None or manifest is None:
        return errors
    inventory_sources, inventory, inventory_errors = _inventory_entries(inventory_document)
    errors.extend(inventory_errors)
    source_headers = _source_headers(revision, policy["public_header_roots"])
    source_set = set(source_headers)
    for root_pattern in policy["public_header_roots"]:
        if not any(_under_declared_root(path, root_pattern) for path in source_headers):
            errors.append(f"policy public_header_roots pattern matches no committed public header: {root_pattern}")
    for term, patterns in policy["compatibility_terms"].items():
        if not _normalise_term(term):
            errors.append(f"policy compatibility term is unusable: {term!r}")
        if not any(_matches(path, patterns) for path in source_headers):
            errors.append(f"policy compatibility term has no matching source path: {term!r}")
    exceptions = {_normalise_path(item) for item in policy["inventory_exceptions"]}
    for path in source_headers:
        installed = _installed_name(path)
        if path not in exceptions and installed not in inventory:
            errors.append(f"public header is absent from the installed-SDK inventory: {path}")
    for source_path in sorted(inventory_sources):
        if source_path not in source_set:
            errors.append(f"installed-SDK inventory references a missing public header: {source_path}")
    rows, row_errors = _control_rows(revision, manifest, policy, source_set, inventory)
    errors.extend(row_errors)
    # The manifest is an inventory of every reusable control header, not only
    # headers changed in this revision. Keep the invariant fail-closed when a
    # row is deleted in a docs-only or install-rule change.
    for source_path in sorted(source_headers):
        if not _matches(source_path, policy["control_header_patterns"]):
            continue
        installed_name = _installed_name(source_path)
        referenced = [
            identity for identity, row in rows.items()
            if installed_name in row.get("headers", [])
        ]
        if len(referenced) != 1:
            errors.append(
                f"reusable control header must have exactly one unified-controls row: {source_path}"
            )
    changed = _changed_paths(root, base, revision.name)
    changed_headers = sorted(path for path in changed if path in source_set)
    base_revision = Revision(root, base) if base else None
    product_terms = policy["product_terms"]
    compatibility = policy["compatibility_terms"]
    staged_path_compatibility = policy["staged_path_compatibility"]
    for path in changed_headers:
        added_text = "\n".join(_added_lines(base_revision, revision, path))
        for term in product_terms:
            new_path_reference = _contains_term(path, term) and (base_revision is None or not base_revision.exists(path))
            new_content_reference = _contains_term(added_text, term)
            if new_path_reference or new_content_reference:
                # Compatibility paths cover historical product vocabulary that
                # already exists in the candidate's base. They never authorize
                # a newly added path or content reference.
                errors.append(f"changed public header introduces product term {term!r}: {path}")
        # Public control classification is persisted in the manifest and the
        # policy's explicit pattern set. Incidental marker text is never a
        # substitute for an explicit reusable-control row.
        if _matches(path, policy["control_header_patterns"]):
            referenced = [
                identity for identity, row in rows.items()
                if any(_installed_name(path) == header for header in row.get("headers", []))
            ]
            if len(referenced) != 1:
                errors.append(f"changed reusable control header must have exactly one unified-controls row: {path}")
    digests = {path: hashlib.sha256(revision.bytes(path)).hexdigest() for path in source_headers}
    for path in changed_headers:
        duplicate = next((other for other, digest in digests.items() if other != path and digest == digests[path]), None)
        if duplicate:
            errors.append(f"changed public header duplicates an existing public header: {duplicate} and {path}")
    if sdk_prefix is not None:
        prefix = sdk_prefix.resolve()
        staged_context, context_errors = _load_staged_context(staged_context_path)
        errors.extend(context_errors)
        if context_errors:
            return sorted(set(errors))
        context_dropped = {
            _normalise_path(path).removeprefix("include/")
            for path in staged_context.get("dropped_headers", [])
        }
        source_installed = {_installed_name(path) for path in source_headers}
        generated_installed = set(staged_context.get("generated_headers", {}))
        if staged_context.get("mode") == "framework-in-tree":
            unknown_generated = generated_installed - {"pulp/view/script_inspector_bridge.hpp"}
            for generated_header in sorted(unknown_generated):
                errors.append(f"staged SDK context names an unsupported generated header: include/{generated_header}")
        for dropped_header in sorted(context_dropped - source_installed):
            errors.append(f"staged SDK context names a non-source header: include/{dropped_header}")
        if staged_context.get("mode") == "source" and (
            context_dropped or staged_context.get("generated_headers") or staged_context.get("adapter_headers")
        ):
            errors.append("source-mode SDK context cannot omit or synthesize public headers")
        if staged_context.get("revision") and staged_context["revision"] != revision.name:
            errors.append(
                "staged SDK context was generated for a different candidate revision: "
                f"{staged_context['revision']} != {revision.name}"
            )
        allowed_drop_prefixes = (
            "pulp/format/", "pulp/render/", "pulp/view/", "pulp/canvas/",
            "pulp/timeline_view/", "pulp/editor/",
        )
        for dropped_header in sorted(context_dropped):
            if not dropped_header.startswith(allowed_drop_prefixes):
                errors.append(f"staged SDK context cannot omit an arbitrary source header: include/{dropped_header}")
        adapter_sources = _adapter_source_digests(revision)
        for adapter_path, expected_digest in staged_context.get("adapter_headers", {}).items():
            source_digest = adapter_sources.get(adapter_path)
            if source_digest is None:
                errors.append(f"staged SDK context names a non-Pulp Vellum adapter: include/{adapter_path}")
            elif source_digest != expected_digest:
                errors.append(f"staged SDK context adapter digest is stale: include/{adapter_path}")
        errors.extend(_check_staged_prefix(
            prefix, source_set, inventory, exceptions, product_terms, compatibility,
            staged_path_compatibility, policy["staged_header_allowlist"], staged_context,
        ))
        include_root = prefix / staged_context.get("include_dir", "include")
        for source_path in sorted(source_headers):
            installed_name = _installed_name(source_path)
            if source_path in exceptions or installed_name in context_dropped or installed_name in generated_installed:
                continue
            installed = include_root / installed_name
            if installed.is_file() and hashlib.sha256(installed.read_bytes()).hexdigest() != digests[source_path]:
                errors.append(f"installed SDK header differs from source revision: include/{_installed_name(source_path)}")
    return sorted(set(errors))


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--base", default="origin/main")
    parser.add_argument("--candidate", default="HEAD",
                        help="exact candidate commit to inspect")
    parser.add_argument("--sdk-prefix", type=Path)
    parser.add_argument("--staged-context", type=Path,
                        help="configure-time JSON describing release-only dropped/generated headers")
    args = parser.parse_args(argv)
    try:
        errors = check(args.root.resolve(), args.base, args.sdk_prefix, args.staged_context, args.candidate)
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
