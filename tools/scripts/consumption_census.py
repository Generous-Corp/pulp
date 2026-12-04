#!/usr/bin/env python3
"""Measure what a consumer of one installed Pulp target actually has to take.

Pulp exports ~55 targets from one monorepo, and a project that wants only the
DSP or only the timebase still inherits whatever those targets link. This
script turns that inheritance into numbers: for every installed target, the set
of targets its consumers reach, the third-party archives and system libraries
that land on their link line, and how much public header surface the target
offers in exchange.

The measurement is BUILD-TIME DERIVED. Its input is the target-property graph a
configured CMake build tree writes to `consumption-census-facts.json`, not a
reading of the CMakeLists files: a static approximation of a graph CMake builds
out of generator expressions, aliases and namespaced imports would be a guess
wearing a number's clothes. A build tree is therefore required, and one
configured with `PULP_BUILD_TESTS=ON` (the facts dump lives in the test
manifest, so a tests-off tree writes no facts).

Modes:

    --write         regenerate docs/status/consumption-profiles.json
    --check         regenerate in memory and diff against the committed file
    --cross-check   verify the closure against `cmake --graphviz`, which is
                    CMake's own answer to the same question
    --link-probe    measure a trivial consumer of each target against an
                    installed SDK: configure time, link time, binary size
    --report        print the ranked human summary
"""

from __future__ import annotations

import argparse
import collections
import json
import platform
import posixpath
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import json_schema_lite  # noqa: E402  (needs the path insert above)

FACTS_NAME = "consumption-census-facts.json"
CENSUS_RELPATH = Path("docs/status/consumption-profiles.json")
SCHEMA_RELPATH = Path("docs/status/consumption-profiles.schema.json")
CENSUS_SCHEMA_VERSION = 1

# Generator-expression heads the link properties actually use. An unknown head
# is an error rather than a silent pass-through: a genex this does not
# understand is a dependency edge measured wrong, and a census that quietly
# mismeasures is worse than one that refuses to run.
GENEX_PASSTHROUGH = {"LINK_ONLY", "TARGET_NAME", "BUILD_INTERFACE"}
GENEX_DROP = {"INSTALL_INTERFACE"}
GENEX_LINK_LIBRARY = "LINK_LIBRARY"
FRAMEWORK_FEATURES = {"FRAMEWORK", "WEAK_FRAMEWORK", "NEEDED_FRAMEWORK", "REEXPORT_FRAMEWORK"}
# The one GENEX_EVAL form the census understands: an entry that stands for
# another build-tree target's whole link list, its link interface
# (INTERFACE_LINK_LIBRARIES) or what it links itself (LINK_LIBRARIES). It is
# expanded to that target's own entries, so the census reads the same edges
# CMake evaluates. Any other GENEX_EVAL still refuses to run.
GENEX_EVAL_LINK_LIST_RE = re.compile(
    r"^\$<GENEX_EVAL:\$<TARGET_PROPERTY:([A-Za-z0-9_.+:-]+),(INTERFACE_LINK_LIBRARIES|LINK_LIBRARIES)>>$"
)
GENEX_EVAL_LINK_LIST_FACT = {
    "INTERFACE_LINK_LIBRARIES": "interface_link_libraries",
    "LINK_LIBRARIES": "link_libraries",
}

# Directories whose targets are Pulp's own code. Anything else a build tree
# defines (fetched dependencies, vendored sources) is third-party weight from a
# consumer's point of view even when the target carries a `pulp-` name.
# Switches that decide which CONSUMERS a build tree builds, not what the
# exported targets link. Examples and tests depend on the SDK, never the other
# way round, so they cannot change a closure — verified by generating the
# census from an examples-on and an examples-off tree and comparing. They are
# recorded for provenance but excluded from profile matching, so the gate stays
# live on both the examples-off required lane and the examples-on local one.
BUILD_SCOPE_FEATURES = ("PULP_BUILD_TESTS", "PULP_BUILD_EXAMPLES")

# A prebuilt library reaches the link line as an absolute path. CMake writes
# them with forward slashes on every platform, Windows drive letters included.
ABSOLUTE_PATH_RE = re.compile(r"^(?:/|[A-Za-z]:/|\\\\)")

PULP_SOURCE_ROOTS = ("core/", "inspect/", "ship/", "tools/", "apple/", "bindings/", "experimental/")


class CensusError(RuntimeError):
    """A measurement could not be made. Never a partial or guessed result."""


# ── generator expressions ───────────────────────────────────────────────────


def _balanced(text: str) -> bool:
    depth = 0
    index = 0
    while index < len(text):
        if text.startswith("$<", index):
            depth += 1
            index += 2
            continue
        if text[index] == ">":
            depth -= 1
            if depth < 0:
                return False
        index += 1
    return depth == 0


def _genex_parts(text: str) -> tuple[str, str | None]:
    """Split one balanced generator expression at its top-level colon."""
    if not text.startswith("$<") or not text.endswith(">") or not _balanced(text):
        raise CensusError(f"unparsable generator expression in link property: {text!r}")
    inner = text[2:-1]
    if not _balanced(inner):
        raise CensusError(f"expected one complete generator expression: {text!r}")
    depth = 0
    index = 0
    while index < len(inner):
        if inner.startswith("$<", index):
            depth += 1
            index += 2
            continue
        if inner[index] == ">":
            depth -= 1
            if depth < 0:
                raise CensusError(f"unparsable generator expression in link property: {text!r}")
        elif inner[index] == ":" and depth == 0:
            return inner[:index], inner[index + 1 :]
        index += 1
    return inner, None


def _genex_arguments(body: str) -> list[str]:
    """Split comma-separated generator-expression arguments at top level."""
    arguments: list[str] = []
    start = 0
    depth = 0
    index = 0
    while index < len(body):
        if body.startswith("$<", index):
            depth += 1
            index += 2
            continue
        if body[index] == ">":
            depth -= 1
            if depth < 0:
                raise CensusError(f"unparsable generator expression arguments: {body!r}")
        elif body[index] == "," and depth == 0:
            arguments.append(body[start:index].strip())
            start = index + 1
        index += 1
    if depth:
        raise CensusError(f"unparsable generator expression arguments: {body!r}")
    arguments.append(body[start:].strip())
    return arguments


def _cmake_bool(value: str) -> bool:
    """Apply CMake's documented false-value set to a literal condition."""
    normalized = value.strip().upper()
    return bool(normalized) and normalized not in {
        "0", "OFF", "NO", "FALSE", "N", "IGNORE", "NOTFOUND"
    } and not normalized.endswith("-NOTFOUND")


def _condition_value(expression: str) -> bool:
    """Evaluate the boolean generator expressions used in link properties."""
    text = expression.strip()
    if not text.startswith("$<"):
        if text not in {"0", "1"}:
            raise CensusError(f"boolean operand must be 0 or 1: {expression!r}")
        return text == "1"
    head, body = _genex_parts(text)
    if body is None:
        raise CensusError(f"unsupported generator-expression condition {expression!r}")
    if head == "BOOL":
        return _condition_value(body) if body.strip().startswith("$<") else _cmake_bool(body)
    if head == "NOT":
        return not _condition_value(body)
    if head in {"AND", "OR"}:
        arguments = _genex_arguments(body)
        if not arguments:
            raise CensusError(f"empty ${head} generator-expression condition")
        values = [_condition_value(argument) for argument in arguments]
        return all(values) if head == "AND" else any(values)
    raise CensusError(f"unsupported generator-expression condition {expression!r}")


def resolve_genex(entry: str) -> tuple[str, str] | None:
    """Reduce one raw link entry to a ``(kind, name)`` pair.

    ``kind`` is ``"name"`` for something that may name a target and
    ``"framework"`` for an Apple framework. ``None`` means the entry does not
    apply to this build tree (an install-interface-only dependency).
    """
    text = entry.strip()
    for _ in range(16):
        if not text.startswith("$<"):
            break
        head, body = _genex_parts(text)
        if head in GENEX_DROP:
            return None
        if head in GENEX_PASSTHROUGH:
            if body is None:
                raise CensusError(f"missing body for generator expression in {entry!r}")
            text = body.strip()
            continue
        if head.startswith("$<"):
            if body is None:
                raise CensusError(f"missing conditional body in {entry!r}")
            if _condition_value(head):
                text = body.strip()
                continue
            return None
        if head == "IF":
            if body is None:
                raise CensusError(f"missing IF arguments in {entry!r}")
            arguments = _genex_arguments(body)
            if len(arguments) != 3:
                raise CensusError(f"$<IF:...> requires three arguments in {entry!r}")
            text = (arguments[1] if _condition_value(arguments[0]) else arguments[2]).strip()
            continue
        if head == GENEX_LINK_LIBRARY:
            if body is None:
                raise CensusError(f"missing LINK_LIBRARY arguments in {entry!r}")
            feature, _, argument = body.partition(",")
            if feature in FRAMEWORK_FEATURES:
                return ("framework", argument.strip())
            raise CensusError(f"unsupported $<LINK_LIBRARY:{feature}> feature in {entry!r}")
        raise CensusError(f"unsupported generator-expression head $<{head}:...> in {entry!r}")
    else:
        raise CensusError(f"generator expression nested past the unwrap limit: {entry!r}")

    if text.startswith("$<"):
        raise CensusError(f"generator expression left unresolved: {entry!r}")
    return ("name", text) if text else None


# ── graph ───────────────────────────────────────────────────────────────────


def node_id(kind: str, name: str) -> str:
    return name if kind == "target" else f"{kind}:{name}"


def raw_framework_flag(name: str) -> str | None:
    """The framework a raw `-framework Foo` link flag names, else None."""
    for flag in ("-framework ", "-weak_framework "):
        if name.startswith(flag):
            return name[len(flag):].strip()
    return None


class Graph:
    """The consumer-visible link graph of one configured build tree."""

    def __init__(self, facts: dict):
        self.facts = facts
        self.targets: dict[str, dict] = facts["targets"]
        self.resolution: dict[str, dict] = facts["name_resolution"]
        self.edges: dict[str, list[str]] = {}
        self.node_kind: dict[str, str] = {}
        for name in self.targets:
            self.node_kind[name] = "target"
        self.absorbed_edges: dict[str, list[str]] = {}
        for name, target in self.targets.items():
            self.edges[name] = self._resolve_edges(target["interface_link_libraries"])
            # Object libraries absorbed as $<TARGET_OBJECTS:...> plus build-order
            # dependencies. Neither reaches a consumer's link line, so neither is
            # part of a closure; they exist so the cross-check can account for
            # every edge `cmake --graphviz` draws.
            self.absorbed_edges[name] = sorted(
                set(target.get("absorbed_object_libraries", ()))
                | set(target.get("manually_added_dependencies", ()))
            )

    def _resolve_edges(self, entries: list[str], expanding: tuple[str, ...] = ()) -> list[str]:
        out: list[str] = []
        for entry in entries:
            forwarded = GENEX_EVAL_LINK_LIST_RE.match(entry.strip())
            if forwarded is not None:
                name = forwarded.group(1)
                resolution = self.resolution.get(name)
                real = resolution["target"] if resolution is not None else name
                if real not in self.targets:
                    raise CensusError(
                        f"{entry!r} forwards the link interface of {name!r}, which is not "
                        f"a target in this build tree"
                    )
                fact = GENEX_EVAL_LINK_LIST_FACT[forwarded.group(2)]
                if fact not in self.targets[real]:
                    raise CensusError(
                        f"{entry!r} forwards {forwarded.group(2)} of {real!r}, which the "
                        f"facts dump does not record (an imported target)"
                    )
                if real in expanding:
                    raise CensusError(f"{entry!r} forwards a link list that forwards itself")
                out.extend(self._resolve_edges(self.targets[real][fact], (*expanding, real)))
                continue
            resolved = resolve_genex(entry)
            if resolved is None:
                continue
            kind, name = resolved
            if kind == "framework":
                identifier = node_id("framework", name)
                self.node_kind[identifier] = "framework"
                out.append(identifier)
                continue
            framework = raw_framework_flag(name)
            if framework is not None:
                identifier = node_id("framework", framework)
                self.node_kind[identifier] = "framework"
                out.append(identifier)
                continue
            if ABSOLUTE_PATH_RE.match(name):
                # An absolute archive path is machine-specific; the census
                # records the archive, never where this host happened to
                # unpack it.
                identifier = node_id("archive", name.rsplit("/", 1)[-1])
                self.node_kind[identifier] = "archive"
                out.append(identifier)
                continue
            entry_resolution = self.resolution.get(name)
            if entry_resolution is not None:
                real = entry_resolution["target"]
                if real in self.targets:
                    out.append(real)
                    continue
                identifier = node_id("imported", real)
                self.node_kind[identifier] = "imported"
                out.append(identifier)
                continue
            identifier = node_id("system", name)
            self.node_kind[identifier] = "system"
            out.append(identifier)
        # A target may name the same dependency through several genex wrappers.
        return sorted(dict.fromkeys(out))

    def closure(self, root: str) -> set[str]:
        """Every node a consumer of ``root`` reaches, ``root`` included."""
        if root not in self.targets:
            raise CensusError(f"no such target in the build tree: {root}")
        seen = {root}
        stack = [root]
        while stack:
            current = stack.pop()
            for dependency in self.edges.get(current, ()):
                if dependency not in seen:
                    seen.add(dependency)
                    stack.append(dependency)
        return seen

    def accounted_closure(self, root: str) -> set[str]:
        """The closure plus every non-link edge `cmake --graphviz` also draws."""
        seen = {root}
        stack = [root]
        while stack:
            current = stack.pop()
            for dependency in list(self.edges.get(current, ())) + list(
                self.absorbed_edges.get(current, ())
            ):
                if dependency not in seen:
                    seen.add(dependency)
                    stack.append(dependency)
        return seen

    def is_pulp_target(self, name: str) -> bool:
        target = self.targets.get(name)
        if target is None:
            return False
        source_dir = target["source_dir"]
        return bool(source_dir) and source_dir.startswith(PULP_SOURCE_ROOTS)


# ── inputs ──────────────────────────────────────────────────────────────────


def load_facts(build_dir: Path) -> dict:
    path = build_dir / FACTS_NAME
    if not path.is_file():
        raise CensusError(
            f"{path} is missing. The census reads the target graph a configure writes, so "
            f"point --build-dir at a tree configured with PULP_BUILD_TESTS=ON and reconfigure it "
            f"(cmake -S <source> -B {build_dir})."
        )
    facts = json.loads(path.read_text())
    if facts.get("facts_schema") != 1:
        raise CensusError(f"{path} has facts_schema {facts.get('facts_schema')}, expected 1")
    return facts


def stale_facts_reason(build_dir: Path, source_root: Path) -> str | None:
    """Why the facts dump cannot be trusted, or None when it is current.

    The dump is rewritten only by a configure. After merging main, a tree that
    was not reconfigured still holds the older target graph, and a `--write`
    from it silently reverts main's newer census entries. A facts file older
    than any tracked CMake input is that tree.
    """
    facts = build_dir / FACTS_NAME
    try:
        facts_mtime = facts.stat().st_mtime
        out = subprocess.run(
            ["git", "-C", str(source_root), "ls-files", "-z"],
            capture_output=True,
            check=True,
        ).stdout
    except (OSError, subprocess.CalledProcessError):
        return None
    newest, newest_mtime = None, facts_mtime
    for raw in out.split(b"\0"):
        rel = raw.decode("utf-8", "replace")
        name = rel.rsplit("/", 1)[-1]
        if not (name == "CMakeLists.txt" or name.endswith(".cmake")):
            continue
        try:
            mtime = (source_root / rel).stat().st_mtime
        except OSError:
            continue
        if mtime > newest_mtime:
            newest, newest_mtime = rel, mtime
    if newest is None:
        return None
    return (
        f"build tree is older than {newest}: {facts} predates it, so it still describes the "
        f"target graph from before the last merge. Reconfigure first: "
        f"cmake -S {source_root} -B {build_dir} -DCMAKE_BUILD_TYPE=Release -DPULP_BUILD_TESTS=ON"
    )


def find_export_file(build_dir: Path) -> Path:
    candidates = sorted(build_dir.glob("CMakeFiles/Export/*/PulpTargets.cmake"))
    if not candidates:
        raise CensusError(
            f"no generated PulpTargets.cmake under {build_dir}/CMakeFiles/Export — the build tree "
            f"has no Pulp SDK export, so there is no installed public surface to census."
        )
    # A reconfigure that changes the install destination leaves the previous
    # export directory behind. Identical leftovers are harmless; genuinely
    # different ones mean the build tree exports two different SDKs and no
    # closure read from it could be trusted.
    contents = {path.read_text() for path in candidates}
    if len(contents) > 1:
        raise CensusError(
            f"{build_dir} carries {len(candidates)} PulpTargets.cmake exports that disagree; "
            f"reconfigure into a clean build tree before measuring."
        )
    return candidates[0]


def installed_targets(build_dir: Path, graph: Graph) -> list[tuple[str, str]]:
    """Pair every exported ``Pulp::<name>`` with the target that produces it.

    The exported set is read from the export file CMake generates, so it cannot
    drift from what `cmake --install` actually ships.
    """
    text = find_export_file(build_dir).read_text()
    exported = sorted(set(re.findall(r"^add_library\(Pulp::([^\s)]+)", text, re.M)))
    if not exported:
        raise CensusError("the generated PulpTargets.cmake exports no libraries")

    by_export_name: dict[str, str] = {}
    for name, target in graph.targets.items():
        export_name = target.get("export_name") or ""
        if export_name:
            by_export_name.setdefault(export_name, name)

    pairs: list[tuple[str, str]] = []
    unmatched: list[str] = []
    for export_name in exported:
        target = by_export_name.get(export_name)
        if target is None and export_name in graph.targets:
            target = export_name
        if target is None:
            unmatched.append(export_name)
            continue
        pairs.append((export_name, target))
    if unmatched:
        raise CensusError(
            "exported names with no library target in the facts dump: "
            + ", ".join(unmatched)
            + " — the facts dump and the export set disagree, so the census would be incomplete."
        )
    return pairs


def public_header_roots(target: dict, source_root: Path, binary_dir: Path) -> tuple[list[str], int]:
    """Exported include roots inside the source tree, and how many were not.

    Generated and fetched include roots live under the build directory, whose
    NAME is a local choice (`build`, `build-cov`, `build-<ci-key>`). Recording
    them would publish one machine's directory layout and make every other
    build directory read as drift, so they are counted rather than named.
    """
    roots: list[str] = []
    excluded = 0
    for entry in target["interface_include_directories"]:
        resolved = resolve_genex(entry)
        if resolved is None:
            continue
        kind, value = resolved
        if kind != "name":
            continue
        path = Path(value)
        if not path.is_absolute():
            continue
        if path == binary_dir or binary_dir in path.parents:
            excluded += 1
            continue
        try:
            relative = path.relative_to(source_root)
        except ValueError:
            excluded += 1
            continue
        roots.append(relative.as_posix())
    return sorted(dict.fromkeys(roots)), excluded


_TRACKED_FILES: dict[Path, tuple[str, ...]] = {}


def tracked_files(source_root: Path) -> tuple[str, ...]:
    """Every path git tracks in the checkout, relative to `source_root`.

    Read from the index (`git ls-files`), so a clone that setup or a developer
    drops into the tree without committing it — the VST3 and AudioUnit SDKs
    under `external/` — is not part of it. Those clones exist on some hosts and
    not others; walking the filesystem recorded whatever one machine happened
    to hold and made every other machine read as drift. Submodule contents are
    not listed: whether a submodule is initialised is a per-checkout choice too.
    """
    key = source_root.resolve()
    cached = _TRACKED_FILES.get(key)
    if cached is not None:
        return cached
    try:
        result = subprocess.run(
            ["git", "ls-files", "-z", "--cached"],
            cwd=key, capture_output=True, check=False,
        )
    except OSError as error:
        raise CensusError(f"cannot run git to list tracked headers: {error}") from error
    if result.returncode != 0:
        raise CensusError(
            f"{key} is not a git checkout (git ls-files: "
            f"{result.stderr.decode(errors='replace').strip()}); the census lists "
            "public headers from git's index so an untracked SDK clone cannot "
            "reach the published file"
        )
    paths = tuple(sorted(p for p in result.stdout.decode().split("\0") if p))
    _TRACKED_FILES[key] = paths
    return paths


def header_names(source_root: Path, root: str) -> list[str]:
    """The tracked public headers under one exported include root, as sorted paths.

    The census records these names rather than a count. Two pull requests that
    each add a header under the same root then each add their own line, which
    git merges into the true set; a count would have both write the same N+1
    and merge cleanly into a number that is wrong for the merged tree.

    Only files git tracks count (see `tracked_files`), so a new header is
    recorded once it is staged, and an ignored SDK clone under an exported root
    contributes nothing on any host.
    """
    directory = source_root / root
    if not directory.is_dir():
        return []
    prefix = posixpath.normpath(Path(root).as_posix())
    prefix = "" if prefix == "." else prefix + "/"
    return sorted(
        path[len(prefix):]
        for path in tracked_files(source_root)
        if path.startswith(prefix)
        and posixpath.splitext(path)[1] in (".h", ".hpp")
        and (source_root / path).is_file()
    )


def profile_roots(profile: dict) -> set[str]:
    return {
        root
        for row in profile["targets"].values()
        for root in row["public_headers"]["roots"]
    }


def headers_by_root(source_root: Path, roots: set[str]) -> dict[str, list[str]]:
    return {root: header_names(source_root, root) for root in sorted(roots)}


# ── census ──────────────────────────────────────────────────────────────────


# Prefixes a feature switch's name carries for CMake's benefit rather than the
# census's. Stripping them keys a profile on what the switch turns on, so the
# key stays short enough to read in a diff.
FEATURE_NAME_PREFIXES = ("PULP_HAS_", "PULP_ENABLE_", "PULP_BUILD_", "PULP_")


def feature_token(name: str) -> str:
    for prefix in FEATURE_NAME_PREFIXES:
        if name.startswith(prefix):
            return name[len(prefix):].lower().replace("_", "-")
    return name.lower().replace("_", "-")


def feature_suffix(features: dict) -> str:
    """The enabled feature set, as the readable half of a profile key.

    Only the switches that are ON appear: the census records a fixed set of
    switches, so naming the enabled ones states the whole configuration. Two
    switches that abbreviate to one token would make two configurations share a
    key, which is the collision this suffix exists to prevent, so that is an
    error rather than a key the census cannot tell apart.
    """
    tokens: dict[str, str] = {}
    enabled = []
    for name in sorted(features):
        if name in BUILD_SCOPE_FEATURES:
            continue
        token = feature_token(name)
        if token in tokens:
            raise CensusError(
                f"feature switches {tokens[token]} and {name} both shorten to {token!r}; "
                "a profile key must name each switch it records exactly once"
            )
        tokens[token] = name
        if features[name] == "ON":
            enabled.append(token)
    return "+".join(sorted(enabled)) or "none"


def profile_key(facts: dict) -> str:
    """The identity of one configured build tree: its platform AND its features.

    Keying on the platform alone lets a tree configured with different switches
    overwrite a profile it never measured. The two closures genuinely differ, so
    the census would carry one configuration's numbers under another's name with
    nothing recorded to say they disagree.
    """
    system = facts["system_name"].lower()
    processor = facts["system_processor"].lower()
    return f"{system}-{processor}-{feature_suffix(facts['features'])}"


def build_profile(build_dir: Path, source_root: Path) -> dict:
    """Measure the one consumption profile this build tree represents."""
    facts = load_facts(build_dir)
    graph = Graph(facts)
    pairs = installed_targets(build_dir, graph)
    binary_dir = Path(facts["binary_dir"])

    rows: dict[str, dict] = {}
    for export_name, target_name in pairs:
        target = graph.targets[target_name]
        closure = graph.closure(target_name)

        pulp_targets = sorted(n for n in closure if graph.is_pulp_target(n))
        third_party = sorted(
            n for n in closure if n in graph.targets and not graph.is_pulp_target(n)
        )
        frameworks = sorted(n.split(":", 1)[1] for n in closure if graph.node_kind.get(n) == "framework")
        imported = sorted(n.split(":", 1)[1] for n in closure if graph.node_kind.get(n) == "imported")
        system_libs = sorted(n.split(":", 1)[1] for n in closure if graph.node_kind.get(n) == "system")
        archives = sorted(n.split(":", 1)[1] for n in closure if graph.node_kind.get(n) == "archive")

        roots, generated_roots = public_header_roots(target, source_root, binary_dir)

        rows[export_name] = {
            "target": target_name,
            "exported_as": f"Pulp::{export_name}",
            "type": target["type"],
            "source_dir": target["source_dir"],
            "closure": {
                "node_count": len(closure),
                "pulp_targets": pulp_targets,
                "third_party_targets": third_party,
            },
            "external_dependencies": {
                "count": (
                    len(frameworks)
                    + len(imported)
                    + len(system_libs)
                    + len(third_party)
                    + len(archives)
                ),
                "third_party_targets": third_party,
                "prebuilt_archives": archives,
                "imported_targets": imported,
                "frameworks": frameworks,
                "system_libraries": system_libs,
            },
            "public_headers": {
                "roots": roots,
                "generated_include_roots": generated_roots,
            },
            "direct_dependencies": sorted(graph.edges.get(target_name, ())),
        }

    ranked = sorted(
        rows.items(),
        key=lambda item: (-item[1]["closure"]["node_count"], item[0]),
    )
    return {
        "key": profile_key(facts),
        "system_name": facts["system_name"],
        "system_processor": facts["system_processor"],
        "features": {
            name: value
            for name, value in facts["features"].items()
            if name not in BUILD_SCOPE_FEATURES
        },
        "build_scope": {
            name: facts["features"][name]
            for name in BUILD_SCOPE_FEATURES
            if name in facts["features"]
        },
        "summary": {
            "installed_target_count": len(rows),
            "ranked_by_closure": [
                {
                    "exported_as": row["exported_as"],
                    "closure_node_count": row["closure"]["node_count"],
                }
                for _, row in ranked
            ],
        },
        "targets": rows,
    }


DERIVATION = {
    "method": "cmake-target-property-graph",
    "input": f"<build-dir>/{FACTS_NAME}, written by every configure",
    "build_time_derived": True,
    "closure_definition": (
        "Nodes reachable from the target through INTERFACE_LINK_LIBRARIES, the target itself "
        "included. This is what a consumer inherits from "
        "target_link_libraries(app PRIVATE Pulp::<name>); a static library's PRIVATE "
        "dependencies are part of it, because CMake records them for consumers as "
        "$<LINK_ONLY:...>."
    ),
    "limitations": [
        "Each profile is one configured build tree: one platform, one feature set, and its "
        "key names both. A tree whose feature set the census has not measured is a profile it "
        "does not record, so the drift gate skips rather than comparing it against another "
        "configuration's numbers. A tree that defines different feature SWITCHES than the "
        "census records is not an unmeasured configuration but a stale census, and fails.",
        "$<INSTALL_INTERFACE:...> dependencies are dropped and $<BUILD_INTERFACE:...> kept, "
        "so the graph is the build tree's. Where the two name the same library under "
        "different aliases (Pulp::yogacore vs yogacore) the build-tree name is recorded.",
        "Closure counts declared link dependencies, not symbols. It is the weight a consumer "
        "inherits on the link line, not the weight the linker keeps after dead-stripping; "
        "link_probe measures the latter.",
        "Object libraries absorbed as $<TARGET_OBJECTS:...> and build-order dependencies from "
        "add_dependencies() are deliberately not closure members: neither reaches a "
        "consumer's link line.",
        "Public headers are recorded by name, once per exported include root in "
        "public_headers_by_root, and come from each target's exported include directories, "
        "so headers a target ships but does not export are not listed. Names rather than "
        "counts, so parallel additions merge as separate lines instead of colliding on one "
        "number.",
        "Include roots under the build directory (generated headers, fetched dependencies) "
        "are counted, not named, and their headers are not counted: the build directory's "
        "name is a local choice and must not reach a published file.",
    ],
}


def census_document(profiles: dict[str, dict], source_root: Path) -> dict:
    """Wrap one or more measured profiles in the published document.

    Header names are walked from the checkout for every root any recorded
    profile exports, including profiles carried through from other hosts: the
    headers under a root are a fact of the source tree, not of the platform.
    """
    roots: set[str] = set()
    for profile in profiles.values():
        roots |= profile_roots(profile)
    return {
        "$schema": "./consumption-profiles.schema.json",
        "schema": CENSUS_SCHEMA_VERSION,
        "generated_by": "tools/scripts/consumption_census.py",
        "derivation": DERIVATION,
        "public_headers_by_root": headers_by_root(source_root, roots),
        "profiles": {key: profiles[key] for key in sorted(profiles)},
    }


# ── cross-check ─────────────────────────────────────────────────────────────


def graphviz_closures(source_root: Path, build_dir: Path) -> dict[str, set[str]]:
    """Closures as `cmake --graphviz` computes them, for cross-checking.

    CMake resolves aliases, namespaced imports and generator expressions
    itself, so its graph is an instrument this script does not share any code
    with. Disagreement means this script's genex handling is wrong.
    """
    with tempfile.TemporaryDirectory() as tmp:
        dot_path = Path(tmp) / "pulp.dot"
        subprocess.run(
            ["cmake", f"--graphviz={dot_path}", "-S", str(source_root), "-B", str(build_dir)],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.STDOUT,
        )
        dot = dot_path.read_text()

    names: dict[str, str] = {}
    for match in re.finditer(r'"(node\d+)"\s*\[\s*label\s*=\s*"([^"]*)"', dot):
        names[match.group(1)] = match.group(2).split("\\n")[0]
    edges: dict[str, set[str]] = {}
    for match in re.finditer(r'"(node\d+)"\s*->\s*"(node\d+)"', dot):
        edges.setdefault(match.group(1), set()).add(match.group(2))

    by_name = {}
    for identifier, name in names.items():
        by_name.setdefault(name, identifier)

    def walk(root_name: str) -> set[str]:
        start = by_name[root_name]
        seen = {start}
        stack = [start]
        while stack:
            current = stack.pop()
            for dependency in edges.get(current, ()):
                if dependency not in seen:
                    seen.add(dependency)
                    stack.append(dependency)
        return {normalise_graphviz_name(names[n]) for n in seen}

    return {name: walk(name) for name in by_name}


def bare_name(name: str) -> str:
    """Reduce a node name to something both instruments spell the same way.

    `cmake --graphviz` writes a framework as `-framework Cocoa` when the link
    property held a raw flag and as `Cocoa` when it held
    `$<LINK_LIBRARY:FRAMEWORK,Cocoa>`, and writes prebuilt archives as absolute
    paths. The cross-check is about which nodes are reachable, not about how
    either instrument spells them.
    """
    for prefix in ("-weak_framework ", "-framework ", "-l"):
        if name.startswith(prefix):
            name = name[len(prefix):].strip()
            break
    for prefix in ("framework:", "imported:", "system:", "archive:"):
        if name.startswith(prefix):
            name = name[len(prefix):]
            break
    return name.rsplit("/", 1)[-1]


def normalise_graphviz_name(name: str) -> str:
    return bare_name(name)


def cross_check(source_root: Path, build_dir: Path, profile: dict) -> list[str]:
    facts = load_facts(build_dir)
    graph = Graph(facts)
    reference = graphviz_closures(source_root, build_dir)
    problems: list[str] = []
    for export_name, row in sorted(profile["targets"].items()):
        target = row["target"]
        if target not in reference:
            problems.append(f"{target}: absent from the cmake --graphviz graph")
            continue
        mine = {bare_name(n) for n in graph.closure(target)}
        accounted = {bare_name(n) for n in graph.accounted_closure(target)}
        theirs = reference[target]
        unaccounted = theirs - accounted
        invented = mine - theirs
        if unaccounted:
            problems.append(
                f"{target}: cmake --graphviz reaches nodes this census cannot account for: "
                f"{sorted(unaccounted)}"
            )
        if invented:
            problems.append(
                f"{target}: this census reaches nodes cmake --graphviz does not: "
                f"{sorted(invented)}"
            )
    return problems


# ── link probe ──────────────────────────────────────────────────────────────


PROBE_MAIN = "int main() { return 0; }\n"

PROBE_CMAKE = """cmake_minimum_required(VERSION 3.20)
project(pulp_consumption_probe CXX)
find_package(Pulp REQUIRED)
{targets}
"""


ARCHIVE_RE = re.compile(r"(?:^|\s)(/\S+\.a)")
FRAMEWORK_RE = re.compile(r"-framework\s+(\S+)")


def read_link_line(build: Path, target: str) -> dict:
    """Read the link command CMake generated for one probe executable.

    This is the census's third instrument and the only one that looks at the
    INSTALLED export rather than the build tree: it is the literal argument
    list the linker receives when somebody writes
    target_link_libraries(app PRIVATE Pulp::<name>) against a shipped SDK.
    """
    link_txt = build / "CMakeFiles" / f"{target}.dir" / "link.txt"
    if not link_txt.is_file():
        return {"link_line": "unavailable"}
    text = link_txt.read_text()
    archives = sorted(dict.fromkeys(ARCHIVE_RE.findall(text)))
    total = 0
    for archive in archives:
        path = Path(archive)
        if path.is_file():
            total += path.stat().st_size
    return {
        "link_line_archives": len(archives),
        "link_line_archive_bytes": total,
        "link_line_frameworks": len(set(FRAMEWORK_RE.findall(text))),
    }


def cmake_version(cmake: str) -> str:
    result = subprocess.run([cmake, "--version"], capture_output=True, text=True)
    first = result.stdout.splitlines()[0] if result.stdout else ""
    return first.replace("cmake version ", "").strip()


def link_probe(sdk_prefix: Path, profile: dict, build_type: str) -> dict:
    """Configure and link a trivial consumer of each exported target.

    Closure counts what a consumer declares. This counts what the toolchain
    then does with it: how long `find_package` plus one link takes, and how
    large a binary that calls nothing at all still ends up.
    """
    cmake = shutil.which("cmake")
    if cmake is None:
        raise CensusError("cmake not found on PATH")
    exported = sorted(profile["targets"])
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "main.cpp").write_text(PROBE_MAIN)
        blocks = []
        for export_name in exported:
            safe = re.sub(r"[^A-Za-z0-9_]", "_", export_name)
            blocks.append(
                f"add_executable(probe_{safe} EXCLUDE_FROM_ALL main.cpp)\n"
                f"target_link_libraries(probe_{safe} PRIVATE Pulp::{export_name})"
            )
        (root / "CMakeLists.txt").write_text(PROBE_CMAKE.format(targets="\n".join(blocks)))

        build = root / "build"
        started = time.monotonic()
        configure = subprocess.run(
            [
                cmake,
                "-S",
                str(root),
                "-B",
                str(build),
                f"-DCMAKE_BUILD_TYPE={build_type}",
                f"-DCMAKE_PREFIX_PATH={sdk_prefix}",
            ],
            capture_output=True,
            text=True,
        )
        configure_seconds = time.monotonic() - started
        if configure.returncode != 0:
            raise CensusError(
                "the trivial-consumer probe project failed to configure against "
                f"{sdk_prefix}:\n{configure.stdout}\n{configure.stderr}"
            )

        results: dict[str, dict] = {}
        for export_name in exported:
            safe = re.sub(r"[^A-Za-z0-9_]", "_", export_name)
            link_line = read_link_line(build, f"probe_{safe}")
            started = time.monotonic()
            built = subprocess.run(
                [cmake, "--build", str(build), "--target", f"probe_{safe}"],
                capture_output=True,
                text=True,
            )
            elapsed = time.monotonic() - started
            if built.returncode != 0:
                results[export_name] = {"status": "link-failed", "detail": built.stderr[-2000:]}
                continue
            binary = build / f"probe_{safe}"
            results[export_name] = {
                "status": "ok",
                "link_seconds": round(elapsed, 3),
                "binary_bytes": binary.stat().st_size if binary.is_file() else None,
                **link_line,
            }
    return {
        "status": "measured",
        "measured_on": {
            "system": platform.system(),
            "machine": platform.machine(),
            "cmake": cmake_version(cmake),
        },
        "sdk_prefix_build_type": build_type,
        "configure_seconds_all_targets": round(configure_seconds, 3),
        "measured_target_count": len(results),
        "note": (
            "Host-measured wall-clock and byte counts. They are not compared by the drift gate: "
            "they move with the machine, the toolchain and the disk cache, so a CI difference "
            "would say nothing about the SDK. A graph-only regeneration carries this block "
            "forward unchanged, so it is a snapshot that can predate the closures beside it; "
            "re-run with --link-probe to refresh it."
        ),
        "targets": results,
    }


# ── entry points ────────────────────────────────────────────────────────────


def validate_schema(census: dict, schema_path: Path) -> list[str]:
    if not schema_path.is_file():
        raise CensusError(f"{schema_path} is missing; the census has no schema to validate against")
    schema = json.loads(schema_path.read_text())
    return list(json_schema_lite.validate(census, schema))


def render(document: dict) -> str:
    return json.dumps(document, indent=2, sort_keys=False) + "\n"


def diffable(profile: dict) -> dict:
    """The part of a profile the drift gate compares.

    Host measurements and the build-scope switches are provenance, not
    findings: comparing them would fail a build tree that measured the same
    SDK on a different machine or with examples enabled.
    """
    return {
        key: value
        for key, value in profile.items()
        if key not in ("link_probe", "build_scope")
    }


def report(profile: dict, header_sets: dict[str, list[str]]) -> str:
    lines = [
        f"profile={profile['key']} "
        f"targets={profile['summary']['installed_target_count']}",
        f"{'exported':34s} {'closure':>7s} {'external':>9s} {'headers':>7s}",
    ]
    for entry in profile["summary"]["ranked_by_closure"]:
        row = profile["targets"][entry["exported_as"].removeprefix("Pulp::")]
        lines.append(
            f"{entry['exported_as']:34s} "
            f"{entry['closure_node_count']:7d} "
            f"{row['external_dependencies']['count']:9d} "
            f"{sum(len(header_sets.get(r, [])) for r in row['public_headers']['roots']):7d}"
        )
    return "\n".join(lines)


# A drift line naming every member of a large closure is a wall of text nobody
# reads. Naming the first few and counting the rest keeps the cause visible.
MEMBERSHIP_NAMES_SHOWN = 6

# Membership lists a target row carries, as (path-into-the-row, what one entry
# is). Each is diffed by name so a drift says which entry arrived or left.
MEMBERSHIP_FIELDS: tuple[tuple[tuple[str, ...], str], ...] = (
    (("closure", "pulp_targets"), "closure Pulp target"),
    (("closure", "third_party_targets"), "closure third-party target"),
    (("external_dependencies", "prebuilt_archives"), "prebuilt archive"),
    (("external_dependencies", "imported_targets"), "imported target"),
    (("external_dependencies", "frameworks"), "framework"),
    (("external_dependencies", "system_libraries"), "system library"),
    (("public_headers", "roots"), "exported include root"),
    (("direct_dependencies",), "direct dependency"),
)

# Scalars whose change is a finding on its own, as (path, how to say it).
SCALAR_FIELDS: tuple[tuple[tuple[str, ...], str], ...] = (
    (("closure", "node_count"), "closure node count"),
    (("external_dependencies", "count"), "external dependency count"),
    (("public_headers", "generated_include_roots"), "generated include root count"),
    (("type",), "target type"),
    (("source_dir",), "source directory"),
)



def dig(row: dict, path: tuple[str, ...]):
    """Read a nested value, or None where the row does not carry it."""
    value: object = row
    for key in path:
        if not isinstance(value, dict) or key not in value:
            return None
        value = value[key]
    return value


def name_list(entries: list[str]) -> str:
    if len(entries) <= MEMBERSHIP_NAMES_SHOWN:
        return ", ".join(entries)
    shown = ", ".join(entries[:MEMBERSHIP_NAMES_SHOWN])
    return f"{shown} (+{len(entries) - MEMBERSHIP_NAMES_SHOWN} more)"


def describe_membership(old: object, new: object, label: str) -> list[str]:
    """Which entries arrived and which left, counted rather than set-compared.

    A list that gained a SECOND copy of an entry it already carried differs
    without either set differing, and reporting that as "order changed" would
    hide a duplicate edge.
    """
    if not isinstance(old, list) or not isinstance(new, list) or old == new:
        return []
    old_counts = collections.Counter(old)
    new_counts = collections.Counter(new)
    added = list((new_counts - old_counts).elements())
    removed = list((old_counts - new_counts).elements())
    lines = []
    if added:
        lines.append(f"{label} added: {name_list(added)}")
    if removed:
        lines.append(f"{label} removed: {name_list(removed)}")
    if not lines:
        lines.append(f"{label} order changed")
    return lines


def describe_target_drift(old: dict, new: dict) -> list[str]:
    """Every recorded field this target disagrees about, named.

    A blanket "closure detail changed" is worse than no detail: calling a
    change a closure change when it is not sends the reader to the link graph.
    Header names are compared separately, per root (describe_header_drift).
    """
    reasons: list[str] = []
    for path, label in SCALAR_FIELDS:
        old_value = dig(old, path)
        new_value = dig(new, path)
        if old_value != new_value:
            reasons.append(f"{label} {old_value} -> {new_value}")
    for path, label in MEMBERSHIP_FIELDS:
        reasons.extend(describe_membership(dig(old, path), dig(new, path), label))
    if not reasons:
        changed = sorted(
            key for key in set(old) | set(new) if old.get(key) != new.get(key)
        )
        reasons.append(f"recorded detail changed: {name_list(changed)}")
    return reasons


# Said once when a header set moved. The census lists headers by walking the
# exported include roots, so this drift needs no target, symbol or CMake edit —
# which is exactly why it reads as a mystery when the message does not say so.
HEADER_DRIFT_CAUSE = (
    "a public header added, removed or renamed under an already-exported include "
    "root changes public_headers_by_root on its own: no target, symbol or CMake "
    "change is involved; the names come from git's index, so stage a new header "
    "before regenerating"
)


def describe_header_drift(
    recorded: dict[str, list[str]], live: dict[str, list[str]], profile: dict
) -> list[str]:
    """Every header name the census and the tree disagree about, per root.

    `live` holds the roots this profile exports. A root the census does not
    list at all is drift too: its headers are unrecorded.
    """
    exporters: dict[str, list[str]] = {}
    for name, row in sorted(profile["targets"].items()):
        for root in row["public_headers"]["roots"]:
            exporters.setdefault(root, []).append(f"Pulp::{name}")
    lines: list[str] = []
    for root in sorted(live):
        who = name_list(exporters.get(root, []))
        if root not in recorded:
            lines.append(f"exported include root {root} ({who}) has no header list")
            continue
        old, new = set(recorded[root]), set(live[root])
        added, removed = sorted(new - old), sorted(old - new)
        if added:
            lines.append(f"public header added under {root} ({who}): {name_list(added)}")
        if removed:
            lines.append(f"public header removed under {root} ({who}): {name_list(removed)}")
        if not added and not removed and recorded[root] != live[root]:
            lines.append(f"header list for {root} is not sorted and de-duplicated")
    if lines:
        lines.append(HEADER_DRIFT_CAUSE)
    return lines


def describe_drift(committed: dict, current: dict) -> list[str]:
    """Name what changed, so the failure says more than "they differ"."""
    lines: list[str] = []
    old_targets = committed.get("targets", {})
    new_targets = current["targets"]
    for name in sorted(set(new_targets) - set(old_targets)):
        lines.append(f"new exported target: Pulp::{name}")
    for name in sorted(set(old_targets) - set(new_targets)):
        lines.append(f"exported target gone: Pulp::{name}")
    for name in sorted(set(old_targets) & set(new_targets)):
        if old_targets[name] == new_targets[name]:
            continue
        for reason in describe_target_drift(old_targets[name], new_targets[name]):
            lines.append(f"Pulp::{name}: {reason}")
    if committed.get("features") != current.get("features"):
        lines.append("the profile's feature set changed")
    if lines:
        return lines

    # Keep an otherwise-unclassified drift actionable.  The profile contains
    # provenance fields as well as the target graph; when one of those changes
    # the old generic message sent CI readers back to a local regeneration
    # without identifying what differed between machines.
    def changed_paths(old: object, new: object, path: str) -> None:
        if type(old) is not type(new):
            lines.append(f"profile field changed: {path}")
            return
        if isinstance(old, dict):
            for key in sorted(set(old) | set(new)):
                if key not in old or key not in new:
                    lines.append(f"profile field changed: {path}.{key}")
                else:
                    changed_paths(old[key], new[key], f"{path}.{key}")
            return
        if isinstance(old, list):
            if old != new:
                first_difference = next(
                    (
                        index
                        for index, (old_item, new_item) in enumerate(zip(old, new))
                        if old_item != new_item
                    ),
                    min(len(old), len(new)),
                )
                old_item = old[first_difference] if first_difference < len(old) else "<missing>"
                new_item = new[first_difference] if first_difference < len(new) else "<missing>"
                lines.append(
                    f"profile field changed: {path}[{first_difference}] "
                    f"({old_item!r} -> {new_item!r}); lengths {len(old)} -> {len(new)}"
                )
            return
        if old != new:
            lines.append(f"profile field changed: {path} ({old!r} -> {new!r})")

    for key in sorted(set(committed) | set(current)):
        if key in {"targets", "features", "link_probe"}:
            continue
        if key not in committed or key not in current:
            lines.append(f"profile field changed: {key}")
        else:
            changed_paths(committed[key], current[key], key)
    return lines or ["the profile differs from the build tree"]


def without_header_counts(profile: dict) -> dict:
    """Drop the per-target header counts an older census recorded.

    Profiles measured on another host are carried through a rewrite untouched;
    this is the one change applied to them, because the header names that
    replace the counts are recorded once per root at the top of the document.
    """
    profile = json.loads(json.dumps(profile))
    for row in profile.get("targets", {}).values():
        row.get("public_headers", {}).pop("count", None)
    for entry in profile.get("summary", {}).get("ranked_by_closure", []):
        entry.pop("public_header_count", None)
    return profile


def carried_profiles_without_counts(census_path: Path) -> dict[str, dict]:
    """Profiles from a census that no longer validates only because it still
    records header counts; anything else wrong starts the rewrite from scratch.
    """
    try:
        document = json.loads(census_path.read_text())
        profiles = document["profiles"]
    except (OSError, ValueError, KeyError, TypeError):
        return {}
    if not isinstance(profiles, dict):
        return {}
    return {k: without_header_counts(v) for k, v in profiles.items() if isinstance(v, dict)}


def load_document(census_path: Path, schema_path: Path) -> dict:
    if not census_path.is_file():
        raise CensusError(f"{census_path} is missing")
    document = json.loads(census_path.read_text())
    problems = validate_schema(document, schema_path)
    if problems:
        # Name the repair. The most common way to reach this is a census
        # written before a schema change, where the violation describes a
        # committed file the reader did not touch and the fix is not obvious
        # from the violation alone.
        raise CensusError(
            f"{census_path} violates its schema: " + "; ".join(problems[:5])
            + "; if it was generated before the schema changed, regenerate it with: "
            "python3 tools/scripts/consumption_census.py --build-dir <build-dir> --write"
        )
    return document


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--source-root", type=Path, default=None)
    parser.add_argument("--census", type=Path, default=None)
    parser.add_argument("--schema", type=Path, default=None)
    parser.add_argument("--write", action="store_true", help="rewrite this host's profile")
    parser.add_argument("--check", action="store_true", help="diff against the committed profile")
    parser.add_argument("--cross-check", action="store_true", help="verify against cmake --graphviz")
    parser.add_argument("--report", action="store_true", help="print the ranked summary")
    parser.add_argument(
        "--validate-only",
        action="store_true",
        help="validate the committed census against its schema, without a build tree",
    )
    parser.add_argument("--link-probe", action="store_true")
    parser.add_argument("--sdk-prefix", type=Path, default=None)
    parser.add_argument("--build-type", default="Release")
    return parser.parse_args(argv)


def run_validate_only(census_path: Path, schema_path: Path) -> int:
    """Schema-check the committed document without measuring anything.

    This needs no build tree, so it still runs on a platform whose profile the
    census does not record and whose drift check therefore skips.
    """
    document = load_document(census_path, schema_path)
    profiles = document["profiles"]
    print(
        "consumption_census_schema_valid=true "
        f"profiles={len(profiles)} keys={','.join(sorted(profiles))}"
    )
    return 0


def check_profile_recorded(build_dir: Path, census_path: Path, schema_path: Path) -> int | None:
    """Exit status to return without measuring, or None to go on and measure.

    Reads only the facts dump's header — the platform and the feature switches
    — so a host the census does not cover costs a file read rather than a full
    graph resolution.
    """
    facts = load_facts(build_dir)
    key = profile_key(facts)
    # A census that is missing or invalid is a broken artifact, not a broken
    # instrument, so it reports as drift rather than as "could not measure".
    try:
        document = load_document(census_path, schema_path)
    except CensusError as error:
        print(f"consumption_census: {error}", file=sys.stderr)
        return 1
    features = {
        name: value
        for name, value in facts["features"].items()
        if name not in BUILD_SCOPE_FEATURES
    }
    recorded = document["profiles"].get(key)
    if recorded is None:
        # A key the census does not record is normally a configuration nobody
        # has measured, which is a skip. But a census whose profiles all name a
        # DIFFERENT set of switches predates this tree's feature list, so it
        # describes no configuration of this tree at all. Skipping that would
        # retire the gate the moment someone adds a switch defaulting ON, which
        # moves every key at once and would otherwise read as an unmeasured
        # configuration rather than a census that needs regenerating.
        rosters = [set(profile["features"]) for profile in document["profiles"].values()]
        if rosters and not any(roster == set(features) for roster in rosters):
            unmeasured = sorted(set(features).difference(*rosters))
            retired = sorted(set().union(*rosters) - set(features))
            print(
                "consumption_census: the census records a different set of feature "
                "switches than this build tree defines",
                file=sys.stderr,
            )
            if unmeasured:
                print(f"  switches no profile records: {', '.join(unmeasured)}", file=sys.stderr)
            if retired:
                print(f"  switches the tree no longer defines: {', '.join(retired)}", file=sys.stderr)
            print(
                "  regenerate with: python3 tools/scripts/consumption_census.py "
                f"--build-dir {build_dir} --write",
                file=sys.stderr,
            )
            return 1
        print(
            f"consumption_census_skipped reason=profile-not-recorded host={key} "
            f"recorded={','.join(sorted(document['profiles']))}"
        )
        return 77
    # The key already names the enabled feature set, so a profile found under
    # this tree's key that disagrees about its features is an inconsistent
    # artifact rather than a different configuration — the two halves of the
    # census contradict each other. That is a broken file, and reporting it as
    # "nothing to compare" would retire the gate on the very lane it covers.
    if recorded["features"] != features:
        differing = sorted(
            name
            for name in set(recorded["features"]) | set(features)
            if recorded["features"].get(name) != features.get(name)
        )
        print(
            f"consumption_census: profile {key} records a feature set its own key "
            "does not describe",
            file=sys.stderr,
        )
        print(f"  disagreeing switches: {', '.join(differing)}", file=sys.stderr)
        print(
            "  regenerate with: python3 tools/scripts/consumption_census.py "
            f"--build-dir {build_dir} --write",
            file=sys.stderr,
        )
        return 1
    return None


def run_check(
    profile: dict, census_path: Path, schema_path: Path, build_dir: Path, source_root: Path
) -> int:
    document = load_document(census_path, schema_path)
    recorded = document["profiles"][profile["key"]]
    lines: list[str] = []
    if diffable(recorded) != diffable(profile):
        lines.extend(describe_drift(recorded, profile))
    live_headers = headers_by_root(source_root, profile_roots(profile))
    lines.extend(
        describe_header_drift(document.get("public_headers_by_root", {}), live_headers, profile)
    )
    if lines:
        print("consumption_census: the census no longer matches the build tree", file=sys.stderr)
        for line in lines:
            print(f"  {line}", file=sys.stderr)
        stale = stale_facts_reason(build_dir, source_root)
        if stale:
            print(f"  note: {stale}", file=sys.stderr)
            print("  the drift above may be this stale tree, not the census.", file=sys.stderr)
            return 1
        print(
            "  regenerate with: python3 tools/scripts/consumption_census.py "
            f"--build-dir {build_dir} --write",
            file=sys.stderr,
        )
        return 1
    print(
        f"consumption_census_verified=true targets={profile['summary']['installed_target_count']} "
        f"profile={profile['key']}"
    )
    return 0


def main(argv: list[str]) -> int:
    args = parse_args(argv)
    source_root = (args.source_root or Path(__file__).resolve().parents[2]).resolve()
    census_path = args.census or (source_root / CENSUS_RELPATH)
    schema_path = args.schema or (source_root / SCHEMA_RELPATH)
    build_dir = args.build_dir.resolve()

    try:
        if args.validate_only:
            return run_validate_only(census_path, schema_path)

        if args.check:
            # Decide whether this host has a profile to compare BEFORE
            # measuring one. Measuring first would make every platform the
            # census does not record run the full graph resolution only to
            # throw it away — and turn any platform-specific surprise in that
            # resolution into a red check on a lane that could never have
            # compared anything anyway.
            skip = check_profile_recorded(build_dir, census_path, schema_path)
            if skip is not None:
                return skip

        if args.write:
            stale = stale_facts_reason(build_dir, source_root)
            if stale:
                print(f"consumption_census: refusing to write: {stale}", file=sys.stderr)
                return 2

        profile = build_profile(build_dir, source_root)

        if args.cross_check:
            problems = cross_check(source_root, build_dir, profile)
            if problems:
                print("consumption_census: cross-check FAILED", file=sys.stderr)
                for problem in problems:
                    print(f"  {problem}", file=sys.stderr)
                return 1
            print(f"consumption_census_cross_check=agreed targets={len(profile['targets'])}")

        if args.check:
            return run_check(profile, census_path, schema_path, build_dir, source_root)

        # Profiles other than this host's are carried through untouched: a
        # macOS run must not silently delete a Linux profile it cannot measure.
        profiles: dict[str, dict] = {}
        if census_path.is_file():
            try:
                profiles = dict(load_document(census_path, schema_path)["profiles"])
            except CensusError:
                # Regenerating over a census that no longer validates is the
                # documented repair path, so a rewrite starts from scratch --
                # unless the only thing wrong is the header counts an older
                # census recorded, which are dropped and the profiles kept.
                profiles = carried_profiles_without_counts(census_path)
                if validate_schema(census_document(profiles, source_root), schema_path):
                    profiles = {}
            else:
                profiles = {k: without_header_counts(v) for k, v in profiles.items()}

        if args.link_probe:
            if args.sdk_prefix is None:
                raise CensusError("--link-probe requires --sdk-prefix pointing at an installed SDK")
            profile["link_probe"] = link_probe(args.sdk_prefix.resolve(), profile, args.build_type)
        else:
            previous = profiles.get(profile["key"], {}).get("link_probe")
            if previous is not None:
                profile["link_probe"] = previous

        profiles[profile["key"]] = profile
        document = census_document(profiles, source_root)

        problems = validate_schema(document, schema_path)
        if problems:
            print(
                "consumption_census: the generated census violates its own schema",
                file=sys.stderr,
            )
            for problem in problems:
                print(f"  {problem}", file=sys.stderr)
            return 2

        if args.report:
            print(report(profile, document["public_headers_by_root"]))

        if args.write:
            census_path.write_text(render(document))
            print(
                f"consumption_census_written={census_path} "
                f"profile={profile['key']} targets={len(profile['targets'])}"
            )
            return 0

        if not (args.report or args.cross_check):
            print(render(document), end="")
        return 0
    except CensusError as error:
        print(f"consumption_census: {error}", file=sys.stderr)
        return 2
    except subprocess.CalledProcessError as error:
        print(f"consumption_census: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
