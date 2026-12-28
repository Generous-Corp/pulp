#!/usr/bin/env python3
"""Generate the changed-surface families for Python tool scripts and skill docs.

The changed-surface selector (`[targets.mac.changed_surface_selection]` in
`.shipyard/config.toml`) can bound a pull request's tests only when every
changed path belongs to a reviewed family that names the literal tests able
to observe that path. Python tool scripts already have that map: the
script-driven ctests record their entry script and every input they import or
name in `test/ctest_script_inputs/`. This tool turns that map into one
family per group of scripts sharing the same readers, so a change to
`tools/scripts/foo.py` selects exactly the ctests that read it, and builds the
CMake targets whose products those ctests run.

A script is mapped only when nothing outside that map can reach it. It stays
unmapped, and the selector falls back to the full suite, when:

- native code, a shell script or a JavaScript file names it (a compiled test or
  a `pulp` command can run it, and no ctest input list records that), or CMake
  names it other than as the entry of a declared script test; this closes over
  every script such a script names in turn;
- one of its readers requires a CTest fixture, which a bounded run does not
  set up, or runs a build product no non-example target produces;
- it has no reader in the authoritative CTest corpus.

`.agents/skills/*/SKILL.md` maps to the declared script tests whose inputs
name the skills tree. Whole-tree tests (drift, lint, registry, sync, guard,
census, inventory and probe checks, the same names the test-receipt shadow
always runs) and environment-bound tests (a RESOURCE_LOCK, or a gpu,
browser-capture or audio-device label) are added through families whose paths
are every mapped path, so any bounded script or skill change also runs them.
Both sets are taken from the declared script tests, which exist in every
configuration; an undeclared environment-bound test reads nothing a mapped
script can reach without naming it.

    changed_surface_script_families.py --build-dir <dir> --write   # rewrite the block
    changed_surface_script_families.py --build-dir <dir> --check   # drift check
    changed_surface_script_families.py --configure-only --write    # no build dir at hand: a
        # temporary, governed, configure-only tree under the checkout, removed
        # afterwards; allowed on the gate and dev-overflow hosts (configure_only.py)
    changed_surface_script_families.py --static --base origin/main # no build: map flips only

The selector's `families_file` or `families_dir` setting chooses the output.
`--check` is diff-scoped like
`script_test_inputs.py --check`: drift blocks a change that touches a script,
a skill doc, the script-inputs list, this generator, the config or the
families file, because
that is when a stale family could bound the change wrongly; other drift (a
native file that started naming a script, say) is reported and blocks the
next change touching that script. The families ctest runs strict in a merge
group (`PULP_SCRIPT_INPUTS_STRICT=1`, set in `test/cmake/quality_tests.cmake`):
a change fresh on its own branch can be stale combined with one already on
main, and the group is the only place that combination is built.

`--static` needs no build: it predicts the mapping of each script the change
adds, removes or re-reads, at the merge base and at HEAD, and blocks a mapping
flip the families file does not carry. It runs in the pre-push hook and in
gates.sh; the configured `--check` stays the authority when the two disagree.

Exit codes: 0 in sync, advisory drift, or written; 1 blocking drift; 2 an
input could not be read; 77 the build directory has no codemodel reply (a
skip, which ctest reports as one).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path, PurePosixPath
from typing import Any, Iterable

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "ci"))
import changed_surface_inventory as inventory  # noqa: E402
import script_test_inputs  # noqa: E402  (base resolution and merge-group advisory)
import script_inputs_store  # noqa: E402

CONFIG = Path(".shipyard") / "config.toml"
SCRIPT_INPUTS = script_inputs_store.FRAGMENT_DIR
FAMILIES_FILE = Path(inventory.LEGACY_FAMILIES_FILE)
FAMILIES_DIR = Path(inventory.FAMILIES_DIR)
REGENERATE = "python3 tools/scripts/changed_surface_script_families.py --configure-only --write"
SHARD_MAX_LINES = 1000
SHARD_MAX_BYTES = 60_000
# A shard that fills past this share of either cap fails the headroom check
# while it still has room, so no unrelated change is the one that tips it over.
SHARD_HEADROOM_FRACTION = 0.85
# Reader families spread over this many hash buckets by their first path.
SHARD_BUCKETS = 64
FAMILY_TABLE = "[[families]]"
SCRIPT_DIR = "tools/scripts/"
SKILL_DOC_PATTERN = ".agents/skills/*/SKILL.md"
SKILL_DOC_RE = re.compile(r"^\.agents/skills/[^/]+/SKILL\.md$")
SKILL_READER_RE = re.compile(r"\.agents|SKILL\.md")
# The test-receipt shadow's whole-tree names (tools/ci/test_receipts_shadow.py).
WHOLE_TREE_NAME_RE = re.compile(r"drift|census|registry|sync|guard|lint|inventory|probe", re.I)
NATIVE_SUFFIXES = (".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".mm", ".m", ".swift",
                   ".sh", ".bash", ".zsh", ".js", ".mjs", ".cjs", ".ts")
CMAKE_SUFFIXES = (".cmake", "CMakeLists.txt")
# Labels that tie a test to a shared host resource (the reuse replay's
# environment rule, plus audio devices).
ENVIRONMENT_LABELS = frozenset({"gpu", "browser-capture", "audio-device", "environment-bound"})
# Build-tree directories that hold example executables and plugin bundles.
EXAMPLE_PRODUCT_ROOTS = frozenset({"examples", "AU", "AUv3", "CLAP", "VST3", "LV2"})
# Prose and workflow files name scripts without executing them in a ctest.
NON_EXECUTING_PREFIXES = ("docs/", ".github/", "planning/", ".agents/", ".claude/", ".codex/")


SKIP_EXIT = 77
# The artifact `shipyard apply-derived` reads (`[[derived_files.artifacts]]` in
# .shipyard/config.toml): its root is .shipyard/, so it holds the families
# file at its top level.
EXPECTED_ARTIFACT = "changed-surface-families-expected"


class GenerationError(RuntimeError):
    pass


def tracked_files(root: Path) -> list[str]:
    result = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], check=True,
                            capture_output=True)
    return sorted(p for p in result.stdout.decode("utf-8", "replace").split("\0") if p)


def read_text(root: Path, rel: str) -> str:
    try:
        return (root / rel).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def top_level_scripts(tracked: Iterable[str]) -> list[str]:
    return sorted(p for p in tracked
                  if p.startswith(SCRIPT_DIR) and p.endswith(".py") and "/" not in p[len(SCRIPT_DIR):])


def _without_comments_and_add_tests(cmake: str) -> str:
    """CMake text minus `#` comments and every add_test(...) call: what is
    left can run a script at configure or build time."""
    lines = []
    for line in cmake.splitlines():
        quoted = False
        for i, ch in enumerate(line):
            if ch == '"':
                quoted = not quoted
            elif ch == "#" and not quoted:
                line = line[:i]
                break
        lines.append(line)
    text, kept, pos = "\n".join(lines), [], 0
    for match in re.finditer(r"\badd_test\s*\(", text):
        if match.start() < pos:
            continue
        kept.append(text[pos:match.start()])
        depth, pos = 1, match.end()
        while pos < len(text) and depth:
            depth += {"(": 1, ")": -1}.get(text[pos], 0)
            pos += 1
    kept.append(text[pos:])
    return "".join(kept)


def seeds_reachability(script: str, native_text: str, cmake_text: str, cmake_running: str,
                       entries: set[str]) -> bool:
    """Whether code outside the declared script tests names `script` directly:
    native code at all, CMake anywhere for a script that is no test's entry,
    and CMake outside add_test and comments for one that is (a custom command
    or a configure-time call still runs it). native_reachable() and the
    static Prediction both decide their seeds here, so they cannot disagree."""
    name = os.path.basename(script)
    return name in native_text or (name in cmake_text and script not in entries) \
        or (script in entries and name in cmake_running)


_WORD = re.compile(r"\w+")


def word_set(text: str) -> frozenset[str]:
    return frozenset(_WORD.findall(text))


def names_stem(stem: str, text: str, words: frozenset[str]) -> bool:
    """Whether `text` names `stem` as a whole word, as `\\bstem\\b` decides.
    A stem made only of word characters matches exactly when it is one of the
    text's maximal word runs, so `words` (word_set(text)) answers it without a
    regex scan; any other stem falls back to the regex."""
    if _WORD.fullmatch(stem):
        return stem in words
    return re.search(r"\b" + re.escape(stem) + r"\b", text) is not None


def native_reachable(scripts: list[str], tracked: list[str], entries: set[str],
                     text: Any) -> set[str]:
    """Scripts that code outside the declared script tests can run."""
    native = [p for p in tracked if p.endswith(NATIVE_SUFFIXES)
              and not p.startswith(NON_EXECUTING_PREFIXES)]
    cmake = [p for p in tracked if p.endswith(CMAKE_SUFFIXES) and not p.startswith(NON_EXECUTING_PREFIXES)]
    native_text = "\n".join(text(p) for p in native)
    cmake_text = "\n".join(text(p) for p in cmake)
    cmake_running = "\n".join(_without_comments_and_add_tests(text(p)) for p in cmake)
    reached = {script for script in scripts
               if seeds_reachability(script, native_text, cmake_text, cmake_running, entries)}
    pending = sorted(reached)
    while pending:
        body = text(pending.pop())
        words = word_set(body)
        for script in scripts:
            if script in reached:
                continue
            if names_stem(os.path.basename(script)[:-3], body, words):
                reached.add(script)
                pending.append(script)
    return reached


def readers_of(path: str, declared: dict[str, dict]) -> set[str]:
    readers = set()
    for name, entry in declared.items():
        inputs = [i.rstrip("/") for i in entry.get("inputs") or []] + [entry.get("entry") or ""]
        if any(path == i or path.startswith(i + "/") for i in inputs if i):
            readers.add(name)
    return readers


def producer_targets(tests: list[dict], model: inventory.CodeModel) -> tuple[dict[str, set[str]], set[str]]:
    """The CMake targets whose products each test runs, and the tests a
    bounded run cannot be trusted to satisfy.

    A test is unsatisfiable when it needs a CTest fixture whose setup is not
    registered in this CTest inventory, or names a build-tree file that no
    non-example target produces. CTest runs a registered FIXTURES_SETUP test
    automatically for a bounded selection, so a complete fixture graph is
    safe to map. Example targets exist only when examples are configured, so a
    reader of their products would map differently per configuration; it
    blocks instead, in every configuration alike."""
    owner: dict[str, str] = {}
    for target in model.targets.values():
        if target.source_dir == "examples" or target.source_dir.startswith("examples/"):
            continue
        for artifact in target.artifacts:
            path = artifact if os.path.isabs(artifact) else os.path.join(model.build_root, artifact)
            owner[os.path.normpath(path)] = target.name
    build_root = os.path.normpath(model.build_root)
    targets: dict[str, set[str]] = {}
    unsatisfiable: set[str] = set()
    fixture_setup_tests: dict[str, set[str]] = {}
    provided_fixtures: set[str] = set()
    for test in tests:
        props = {p.get("name"): p.get("value") for p in test.get("properties") or []}
        setup = props.get("FIXTURES_SETUP")
        if isinstance(setup, list):
            fixtures = {str(fixture) for fixture in setup}
        elif setup:
            fixtures = {str(setup)}
        else:
            fixtures = set()
        provided_fixtures.update(fixtures)
        for fixture in fixtures:
            fixture_setup_tests.setdefault(fixture, set()).add(test["name"])
    for test in tests:
        props = {p.get("name"): p.get("value") for p in test.get("properties") or []}
        required = props.get("FIXTURES_REQUIRED")
        if isinstance(required, list):
            required_fixtures = {str(fixture) for fixture in required}
        elif required:
            required_fixtures = {str(required)}
        else:
            required_fixtures = set()
        if required_fixtures - provided_fixtures:
            unsatisfiable.add(test["name"])
        words = list(test.get("command") or [])
        for key in ("ENVIRONMENT", "REQUIRED_FILES"):
            value = props.get(key)
            words.extend(value if isinstance(value, list) else [value] if value else [])
        needed = targets.setdefault(test["name"], set())
        for word in words:
            for token in re.split(r"[=:;,\s]", str(word)):
                if not token or not os.path.isabs(token):
                    continue
                path = os.path.normpath(token)
                if path in owner:
                    needed.add(owner[path])
                elif path.startswith(build_root + os.sep) and (
                        Path(path).relative_to(build_root).parts[0] in EXAMPLE_PRODUCT_ROOTS
                        or os.path.splitext(path)[1] not in (".json", ".txt", ".log", "")):
                    # A build product nothing in this configuration owns.
                    unsatisfiable.add(test["name"])
    # CTest executes registered FIXTURES_SETUP tests as part of a bounded
    # reader selection. Include their executable targets in the family so the
    # setup product is built before the reader runs.
    for test in tests:
        props = {p.get("name"): p.get("value") for p in test.get("properties") or []}
        required = props.get("FIXTURES_REQUIRED")
        if isinstance(required, list):
            required_fixtures = {str(fixture) for fixture in required}
        elif required:
            required_fixtures = {str(required)}
        else:
            required_fixtures = set()
        needed = targets.setdefault(test["name"], set())
        for fixture in required_fixtures:
            for setup_name in fixture_setup_tests.get(fixture, set()):
                needed.update(targets.get(setup_name, set()))
    return targets, unsatisfiable


def generate(root: Path, tests: list[dict], model: inventory.CodeModel) -> list[dict[str, Any]]:
    declared_all = (script_inputs_store.load(root) or {})["tests"]
    authoritative = {t["name"] for t in inventory.authoritative_tests(tests)}
    counts = Counter(t["name"] for t in tests)
    duplicated = {name for name, count in counts.items() if count > 1}
    products, unsatisfiable = producer_targets(tests, model)
    # A reader outside the authoritative corpus does not run in the full suite
    # either, so it is dropped rather than counted. A reader the bounded run
    # cannot satisfy, or whose name is ambiguous, blocks every path it reads.
    declared = {n: e for n, e in declared_all.items() if n in authoritative}
    blocked_readers = (duplicated | unsatisfiable) & set(declared)

    tracked = tracked_files(root)
    cache: dict[str, str] = {}

    def text(rel: str) -> str:
        if rel not in cache:
            cache[rel] = read_text(root, rel)
        return cache[rel]

    scripts = top_level_scripts(tracked)
    entries = {e.get("entry") for e in declared_all.values()}
    reached = native_reachable(scripts, tracked, entries, text)

    groups: dict[tuple[str, ...], list[str]] = {}
    for script in scripts:
        if script in reached:
            continue
        readers = readers_of(script, declared)
        if not readers or readers & blocked_readers:
            continue
        groups.setdefault(tuple(sorted(readers)), []).append(script)

    skill_readers = set()
    for name, entry in declared.items():
        for rel in [entry.get("entry") or ""] + list(entry.get("inputs") or []):
            if rel and (root / rel).is_file() and SKILL_READER_RE.search(text(rel)):
                skill_readers.add(name)
                break
    skill_docs = [p for p in tracked if SKILL_DOC_RE.match(p)]
    families: list[dict[str, Any]] = []
    for readers, paths in sorted(groups.items(), key=lambda item: item[1][0]):
        families.append(_family(reader_family_name(paths), paths, list(readers), products))
    names = [family["name"] for family in families]
    if len(names) != len(set(names)):
        raise GenerationError("two script reader groups share a first script stem: "
                              + ", ".join(sorted({n for n in names if names.count(n) > 1})))
    if skill_docs and skill_readers and not skill_readers & blocked_readers:
        families.append(_family("agent-skill-docs", [SKILL_DOC_PATTERN], sorted(skill_readers), products))

    whole_tree = sorted(n for n in declared if WHOLE_TREE_NAME_RE.search(n))
    if families:
        if not whole_tree or set(whole_tree) & blocked_readers:
            raise GenerationError("whole-tree tests are missing or cannot run bounded; "
                                  "refusing to bound script changes")
        env_bound = sorted(n for n in declared if n in environment_bound(tests))
        if set(env_bound) & blocked_readers:
            raise GenerationError("environment-bound tests cannot run bounded: "
                                  + ", ".join(sorted(set(env_bound) & blocked_readers)))
        covered = sorted({p for f in families for p in f["paths"]})
        families.append(_family("script-surface-whole-tree", covered, whole_tree, products))
        if env_bound:
            families.append(_family("script-surface-environment-bound", covered, env_bound, products))
    return families


def environment_bound(tests: list[dict]) -> set[str]:
    """Tests whose outcome depends on a shared host resource rather than on
    their inputs: a RESOURCE_LOCK, or a gpu, browser-capture or audio-device
    label, or the explicit `environment-bound` label for a test whose host
    dependence no other label states. Their failures cannot be predicted from a diff, so a bounded run
    always includes them."""
    bound = set()
    for test in tests:
        props = {p.get("name"): p.get("value") for p in test.get("properties") or []}
        # CTest's JSON export serializes cache/property booleans as strings in
        # some generators (for example ``"TRUE"``), while synthetic fixtures
        # and older exports may carry a native bool.  Normalize both forms so
        # an optional browser/GPU test cannot accidentally become a bounded
        # required test merely because the exporter changed representation.
        optional = props.get("PULP_OPTIONAL")
        if optional is True or (
                isinstance(optional, str) and optional.strip().upper() == "TRUE"):
            continue
        labels = props.get("LABELS") or []
        if props.get("RESOURCE_LOCK") or ENVIRONMENT_LABELS & set(labels):
            bound.add(test["name"])
    return bound


def reader_family_name(paths: Iterable[str]) -> str:
    """Name a reader group after its first script, never after its readers.

    Adding or removing a reader then edits only the family's `tests` list. A
    name derived from the reader set renamed the family instead, and that
    rename conflicted with any concurrent change that inserted a family next
    to it. Groups partition the top-level scripts, so the name is unique."""
    return "script-readers-" + PurePosixPath(min(paths)).stem


def _digest(readers: Iterable[str]) -> str:
    return hashlib.sha256("\0".join(sorted(readers)).encode()).hexdigest()[:12]


def _family(name: str, paths: list[str], tests: list[str],
            products: dict[str, set[str]]) -> dict[str, Any]:
    build_targets = {"pulp-cli"}.union(*(products.get(test, set()) for test in tests))
    return {
        "name": name,
        "paths": sorted(paths),
        "tests": sorted(set(tests)),
        "build_targets": sorted(build_targets),
        "supported_build_types": ["debug", "release"],
        "risk_class": "low",
    }


def _toml_list(key: str, values: list[str]) -> list[str]:
    if len(values) == 1:
        return [f"{key} = [{json.dumps(values[0])}]"]
    return [f"{key} = ["] + [f"  {json.dumps(v)}," for v in values] + ["]"]


def render(families: list[dict[str, Any]]) -> str:
    lines = ["# Generated by tools/scripts/changed_surface_script_families.py --write.",
             "# Do not edit by hand. Regenerate after test/ctest_script_inputs/ or a",
             "# script's callers change; `changed-surface-script-families-drift` checks it.",
             "# Resolve a merge conflict in this file by regenerating, never by hand."]
    for family in families:
        lines += ["", FAMILY_TABLE, f"name = {json.dumps(family['name'])}"]
        lines += _toml_list("paths", family["paths"])
        lines += _toml_list("tests", family["tests"])
        lines += _toml_list("build_targets", family["build_targets"])
        lines += _toml_list("supported_build_types", family["supported_build_types"])
        lines.append(f"risk_class = {json.dumps(family['risk_class'])}")
    return "\n".join(lines) + "\n"


def shard_bucket(anchor: str) -> int:
    """Stable bucket for a reader family, from its first path alone."""
    return int(_digest([anchor]), 16) % SHARD_BUCKETS


def shard_headroom_problems(shards: dict[str, str]) -> list[str]:
    """Name every shard past SHARD_HEADROOM_FRACTION of its line or byte cap."""
    problems = []
    for name, body in sorted(shards.items()):
        lines, size = body.count("\n"), len(body.encode("utf-8"))
        if (lines > SHARD_HEADROOM_FRACTION * SHARD_MAX_LINES
                or size > SHARD_HEADROOM_FRACTION * SHARD_MAX_BYTES):
            problems.append(
                f"{name} holds {lines}/{SHARD_MAX_LINES} lines and "
                f"{size}/{SHARD_MAX_BYTES} bytes (over {SHARD_HEADROOM_FRACTION:.0%})")
    return problems


def render_shards(families: list[dict[str, Any]]) -> dict[str, str]:
    groups: dict[str, list[dict[str, Any]]] = {}
    for family in families:
        name = family["name"]
        # A group's reader set can change without moving its shard.
        if name.startswith("script-readers-"):
            anchor = family["paths"][0]
            name = f"script-readers-{shard_bucket(anchor):02d}"
        groups.setdefault(name, []).append(family)
    shards = {}
    for group, members in sorted(groups.items()):
        body = render(sorted(members, key=lambda family: family["name"]))
        name = group + ".toml"
        if body.count("\n") >= SHARD_MAX_LINES or len(body.encode("utf-8")) >= SHARD_MAX_BYTES:
            raise GenerationError(f"shard {name} exceeds the line or byte limit")
        shards[name] = body
    return shards


def configured_storage(root: Path) -> Path:
    import tomllib

    config = root / CONFIG
    sharded = False
    if config.exists():
        policy = tomllib.loads(config.read_text(encoding="utf-8")).get(
            "targets", {}).get("mac", {}).get("changed_surface_selection", {})
        sharded = "families_dir" in policy
        if sharded and ("families_file" in policy or policy["families_dir"] != FAMILIES_DIR.as_posix()):
            raise GenerationError(f"set only families_dir = {FAMILIES_DIR.as_posix()!r} for shards")
    if (root / FAMILIES_FILE).exists() and ((root / FAMILIES_DIR).exists() or sharded):
        raise GenerationError(f"{FAMILIES_FILE} conflicts with {FAMILIES_DIR}")
    if not sharded and (root / FAMILIES_DIR).exists():
        raise GenerationError(f"{FAMILIES_DIR} requires the families_dir selector setting")
    return FAMILIES_DIR if sharded else FAMILIES_FILE


def read_outputs(root: Path, storage: Path) -> dict[str, str]:
    if storage == FAMILIES_FILE:
        path = root / storage
        return {storage.name: path.read_text(encoding="utf-8")} if path.is_file() else {}
    directory = root / storage
    if directory.is_symlink():
        raise GenerationError(f"{directory} must be a directory of regular TOML files")
    if not directory.exists():
        return {}
    outputs = {}
    for path in sorted(directory.iterdir()):
        if path.suffix != ".toml" or path.is_symlink() or not path.is_file():
            raise GenerationError(f"unexpected entry in families directory: {path}")
        outputs[path.name] = path.read_bytes().decode("utf-8")
    return outputs


def write_outputs(directory: Path, current: dict[str, str], updated: dict[str, str]) -> None:
    directory.mkdir(parents=True, exist_ok=True)
    for name, text in updated.items():
        if current.get(name) != text:
            target = directory / name
            with tempfile.NamedTemporaryFile(dir=directory, delete=False) as stream:
                staged = Path(stream.name)
                try:
                    stream.write(text.encode("utf-8"))
                    stream.close()
                    staged.chmod(0o644)
                    staged.replace(target)
                finally:
                    staged.unlink(missing_ok=True)
    for name in sorted(current.keys() - updated.keys()):
        (directory / name).unlink()


# Static pre-check. `--check` needs a configured build (the ctest inventory and
# the codemodel reply), so a fresh worktree cannot run it before a push, and a
# script added without regenerating the families file used to surface only on
# the required gate. `--static` predicts each affected script's mapping from
# the committed test/ctest_script_inputs/ and the tree, with the reader and
# reachability rules generate() uses, at the merge base and at HEAD. What the
# prediction cannot see without a build (the authoritative corpus, fixtures,
# build products) is cancelled by comparing against the base: a script is
# flagged only when its prediction agreed with the families file at the base
# and disagrees at HEAD. A mapping flip blocks; a reader-set change is
# reported, since a reader the full suite excludes by label would not appear in
# a regenerated file.

def _git(root: Path, *args: str, stdin: bytes | None = None) -> bytes:
    command = ["git", "-C", str(root), *args]
    if stdin is None:
        return subprocess.run(command, check=True, capture_output=True).stdout
    # Keep both sides out of pipes.  `git cat-file --batch` can emit a large
    # response before consuming all object IDs; feeding it through
    # subprocess.run(input=...) or capturing its response through a pipe can
    # then deadlock when either pipe fills.
    with tempfile.TemporaryFile() as request, tempfile.TemporaryFile() as response:
        request.write(stdin)
        request.seek(0)
        subprocess.run(command, stdin=request, stdout=response, check=True,
                       stderr=subprocess.PIPE)
        response.seek(0)
        return response.read()


class Snapshot:
    """A revision's tracked files, read from the object store in one batch."""

    def __init__(self, root: Path, rev: str, blobs: dict[str, str]) -> None:
        self.root = root
        self.files: dict[str, str] = {}
        for record in _git(root, "ls-tree", "-r", "-z", rev).decode("utf-8", "replace").split("\0"):
            meta, _, path = record.partition("\t")
            parts = meta.split()
            if len(parts) == 3 and parts[1] == "blob":
                self.files[path] = parts[2]
        self.blobs = blobs

    def load(self, paths: Iterable[str]) -> None:
        wanted = sorted({self.files[p] for p in paths if p in self.files} - set(self.blobs))
        if not wanted:
            return
        out = _git(self.root, "cat-file", "--batch", stdin=("\n".join(wanted) + "\n").encode())
        pos = 0
        while pos < len(out):
            end = out.index(b"\n", pos)
            header = out[pos:end].split()
            pos = end + 1
            if len(header) < 3:
                continue
            size = int(header[2])
            self.blobs[header[0].decode()] = out[pos:pos + size].decode("utf-8", "replace")
            pos += size + 1

    def text(self, rel: str) -> str:
        sha = self.files.get(rel)
        if sha is None:
            return ""
        if sha not in self.blobs:
            self.load([rel])
        return self.blobs.get(sha, "")


def snapshot_families(snap: Snapshot) -> str:
    paths = sorted(p for p in snap.files if inventory.is_generated_families_path(p))
    if FAMILIES_FILE.as_posix() in paths and len(paths) > 1:
        raise GenerationError(f"{FAMILIES_FILE} conflicts with {FAMILIES_DIR}")
    snap.load(paths)
    return "\n".join(snap.text(path) for path in paths)


class Prediction:
    """generate()'s mapping rule for one revision, without a configured build."""

    def __init__(self, snap: Snapshot, declared: dict[str, dict]) -> None:
        self.snap = snap
        self.declared = declared
        files = sorted(snap.files)
        self.scripts = top_level_scripts(files)
        self.entries = {e.get("entry") for e in declared.values()}
        native = [p for p in files if p.endswith(NATIVE_SUFFIXES) and not p.startswith(NON_EXECUTING_PREFIXES)]
        cmake = [p for p in files if p.endswith(CMAKE_SUFFIXES) and not p.startswith(NON_EXECUTING_PREFIXES)]
        snap.load(native + cmake + self.scripts)
        self.native_text = "\n".join(snap.text(p) for p in native)
        self.cmake_text = "\n".join(snap.text(p) for p in cmake)
        self.cmake_running = "\n".join(_without_comments_and_add_tests(snap.text(p)) for p in cmake)
        self.memo: dict[str, bool] = {}
        self.words: dict[str, frozenset[str]] = {}

    def _words(self, script: str) -> frozenset[str]:
        if script not in self.words:
            self.words[script] = word_set(self.snap.text(script))
        return self.words[script]

    def _seed(self, script: str) -> bool:
        return seeds_reachability(script, self.native_text, self.cmake_text, self.cmake_running,
                                  self.entries)

    def reached(self, script: str) -> bool:
        """native_reachable() for one script, walked backwards: it is reached
        when it is a seed or a reached script names its stem."""
        if script in self.memo:
            return self.memo[script]
        seen, queue = {script}, [script]
        while queue:
            node = queue.pop()
            if self.memo.get(node) or self._seed(node):
                self.memo[script] = True
                return True
            stem = os.path.basename(node)[:-3]
            for other in self.scripts:
                if other in seen or self.memo.get(other) is False:
                    continue
                if names_stem(stem, self.snap.text(other), self._words(other)):
                    seen.add(other)
                    queue.append(other)
        for node in seen:
            self.memo[node] = False
        return False

    def readers(self, script: str) -> frozenset[str] | None:
        """The predicted readers, or None when the script stays unmapped."""
        if script not in self.snap.files:
            return None
        readers = readers_of(script, self.declared)
        if not readers or self.reached(script):
            return None
        return frozenset(readers)


def parse_families(text: str) -> dict[str, frozenset[str]]:
    """Each script's readers in the generated file (its script-readers family)."""
    try:
        import tomllib
        body = tomllib.loads(text) if text else {}
        families = body.get("families", [])
    except ModuleNotFoundError:
        families = _parse_rendered(text)
    owners: dict[str, frozenset[str]] = {}
    for family in families:
        if str(family.get("name", "")).startswith("script-readers-"):
            for path in family.get("paths", []):
                owners[path] = frozenset(family.get("tests", []))
    return owners


def _parse_rendered(text: str) -> list[dict[str, Any]]:
    """render()'s output read back without tomllib (Python before 3.11): one
    key per line, a list either inline or one JSON string per line."""
    families: list[dict[str, Any]] = []
    key, values = None, []
    for line in text.splitlines():
        stripped = line.strip()
        if stripped == FAMILY_TABLE:
            families.append({})
        elif key is not None:
            if stripped == "]":
                families[-1][key], key = values, None
            else:
                values.append(json.loads(stripped.rstrip(",")))
        elif families and " = " in stripped:
            name, _, value = stripped.partition(" = ")
            if value == "[":
                key, values = name, []
            else:
                families[-1][name] = json.loads(value)
    return families


def static_drift(root: Path, base: str, head: str = "HEAD") -> tuple[list[str], list[str], int]:
    """(blocking lines, advisory lines, scripts examined) for ``head`` against ``base``."""
    mb = subprocess.run(["git", "-C", str(root), "merge-base", base, head], capture_output=True, text=True)
    anchor = mb.stdout.strip() if mb.returncode == 0 and mb.stdout.strip() else base
    changed = {p for p in _git(root, "diff", "--name-only", "-z", anchor, head)
               .decode("utf-8", "replace").split("\0") if p}
    blobs: dict[str, str] = {}
    snaps = {"base": Snapshot(root, anchor, blobs), "head": Snapshot(root, head, blobs)}
    declared, owners = {}, {}
    revs = {"base": anchor, "head": head}
    for side, snap in snaps.items():
        listing = script_inputs_store.load_ref(root, revs[side])
        declared[side] = listing["tests"] if listing else {}
        owners[side] = parse_families(snapshot_families(snap))
    scripts = set(top_level_scripts(snaps["base"].files)) | set(top_level_scripts(snaps["head"].files))
    affected = {p for p in changed if p in scripts}
    if declared["base"] != declared["head"]:
        affected |= {s for s in scripts
                     if readers_of(s, declared["base"]) != readers_of(s, declared["head"])}
    affected |= {s for s in scripts if owners["base"].get(s) != owners["head"].get(s)}
    if not affected:
        return [], [], 0
    predict = {side: Prediction(snaps[side], declared[side]) for side in snaps}
    blocking, advisory = [], []
    for script in sorted(affected):
        pb, ph = predict["base"].readers(script), predict["head"].readers(script)
        fb, fh = owners["base"].get(script), owners["head"].get(script)
        if (pb is None) == (fb is None) and (ph is None) != (fh is None):
            blocking.append(f"{script}: {'newly mapped' if ph else 'no longer mapped'}")
        elif ph and fh and ph != fh and not (pb and fb and (pb - fb, fb - pb) == (ph - fh, fh - ph)):
            advisory.append(f"{script}: readers +{sorted(ph - fh)[:3]} -{sorted(fh - ph)[:3]}")
    return blocking, advisory, len(affected)


def static_main(root: Path, base: str | None, head: str = "HEAD") -> int:
    if base is None:
        print("changed-surface script families (static): no base to compare against; pass --base")
        return 2
    try:
        blocking, advisory, examined = static_drift(root, base, head)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError, GenerationError) as error:
        print(f"changed-surface script families (static): cannot predict: {error}", file=sys.stderr)
        return 2
    for line in advisory:
        print(f"changed-surface script families (static): note: {line} (a regeneration may "
              "differ; the configured --check decides)")
    if advisory and not blocking:
        print("changed-surface script families (static): the tests that read the script(s) above "
              f"changed. Regenerate now and commit the result:\n  {REGENERATE}")
    if not blocking:
        print(f"changed-surface script families (static): OK, {examined} affected script(s) "
              f"predicted against {base}")
        return 0
    print("changed-surface script families (static): the families were not regenerated for "
          f"{len(blocking)} script(s) this change maps or unmaps:", file=sys.stderr)
    for line in blocking[:12]:
        print(f"  {line}", file=sys.stderr)
    print("  `git add` the new scripts first (the generator maps tracked files only), then "
          "regenerate on any fleet host, gate hosts included, and commit the file:\n"
          f"  {REGENERATE}\n"
          "  (or --build-dir <configured dir> --write)",
          file=sys.stderr)
    if script_test_inputs.advisory_here():
        return 0
    return 1


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo-root", type=Path, default=HERE.parents[1])
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--build-dir", type=Path,
                        help="a configured build with a codemodel reply (required except with "
                             "--static or --configure-only)")
    source.add_argument("--configure-only", action="store_true",
                        help="configure the gate's tree in a temporary directory under the "
                             "checkout (governed, no compile; allowed on gate and dev-overflow "
                             "hosts), run against it, and remove it")
    parser.add_argument("--base", default=None,
                        help="diff-scope --check to changes since this ref (default: as "
                             "script_test_inputs.py --check resolves it; none means a full check)")
    parser.add_argument("--head", default="HEAD", help="--static: the revision to check (default HEAD)")
    parser.add_argument("--emit-expected", default=os.environ.get("PULP_FAMILIES_EMIT_DIR") or None,
                        metavar="DIR", help="with --check, write the expected replacements "
                        "under DIR in the `" + EXPECTED_ARTIFACT + "` artifact layout "
                        "(rooted at .shipyard/; default: "
                        "$PULP_FAMILIES_EMIT_DIR when set; never implied by RUNNER_TEMP, so a "
                        "fixture run cannot write into the uploaded artifact)")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--write", action="store_true")
    mode.add_argument("--check", action="store_true")
    mode.add_argument("--static", action="store_true",
                      help="predict, without a build, whether this change maps or unmaps a script "
                           "the families file was not regenerated for")
    args = parser.parse_args(argv)
    root = args.repo_root.resolve()
    if args.static:
        return static_main(root, script_test_inputs.resolve_base(root, args.base), args.head)
    if args.configure_only:
        import configure_only  # noqa: PLC0415  (only this path needs it)
        with configure_only.configured(root) as (build, why, code):
            if build is None:
                print(f"changed-surface script families: configure-only build failed: {why}",
                      file=sys.stderr)
                return code
            return run_against(root, build, args)
    if args.build_dir is None:
        parser.error("--build-dir or --configure-only is required with --write and --check")
    return run_against(root, args.build_dir, args)


def run_against(root: Path, build_dir: Path, args: argparse.Namespace) -> int:
    """--write or --check against the configured build ``build_dir``."""
    args.build_dir = build_dir
    try:
        storage = configured_storage(root)
        current_files = read_outputs(root, storage)
    except (OSError, ValueError, GenerationError) as error:
        print(f"changed-surface script families: cannot read outputs: {error}", file=sys.stderr)
        return 2
    if not inventory.codemodel_reply_available(args.build_dir):
        # Without the file-API reply the producer targets cannot be read. The
        # gate and the Shipyard lane both request it before configuring.
        print(f"changed-surface script families: SKIP: {args.build_dir} has no CMake file-API "
              "codemodel reply (touch .cmake/api/v1/query/codemodel-v2 and reconfigure)")
        return SKIP_EXIT
    try:
        tests = inventory.load_ctest_json(args.build_dir)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"changed-surface script families: cannot read CTest inventory: {error}", file=sys.stderr)
        return 2
    # Hardware-evidence registrations never run in CI; see GPU_PROOF_LABEL.
    tests = script_test_inputs.without_gpu_proof(tests)
    off_profile = outside_gate_profile(args.build_dir, tests)
    if off_profile:
        # The environment-bound family lists every declared test the configure
        # registers, so a build the gate does not make writes a file the gate
        # reads as drift (or reads drift in the gate's file). Only a
        # gate-profile build may write or judge it.
        reasons = "; ".join(off_profile)
        if args.write:
            print(f"changed-surface script families: refusing to write file={storage}; "
                  f"cause_class=INCOMPLETE_CONFIGURE; evidence={reasons}; "
                  "fix=`pulp build --clean`; safe_to_auto_apply=no; "
                  "verify=`python3 tools/scripts/changed_surface_script_families.py "
                  "--build-dir <gate-build> --check` after regeneration.",
                  file=sys.stderr)
            return 2
        if args.check:
            gate_build = gate_profile_build(root, args.build_dir)
            if gate_build is not None:
                print(f"changed-surface script families: rerunning against gate-profile build "
                      f"{gate_build} (requested build {args.build_dir} is not gate-profile)")
                args.build_dir = gate_build
                return run_against(root, gate_build, args)
        print(f"changed-surface script families: SKIP: {args.build_dir} is not a gate-profile "
              f"build ({reasons}); the families file holds the gate's and is checked on one")
        return SKIP_EXIT
    try:
        model = inventory.load_codemodel_targets(args.build_dir)
        generated = generate(root, tests, model)
        updated_files = (render_shards(generated) if storage == FAMILIES_DIR
                         else {storage.name: render(generated)})
        if storage == FAMILIES_DIR and not updated_files:
            raise GenerationError("the selector requires at least one families shard")
        if args.write:
            directory = root / (storage if storage == FAMILIES_DIR else storage.parent)
            write_outputs(directory, current_files, updated_files)
            return 0
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError, GenerationError) as error:
        print(f"changed-surface script families: cannot generate: {error}", file=sys.stderr)
        return 2
    if updated_files == current_files:
        print(f"changed-surface script families: OK, {len(generated)} "
              f"generated families checked against {args.build_dir}")
        return 0
    current = "\n".join(current_files.values())
    updated = "\n".join(updated_files.values())
    fix = ("regenerate with\n  python3 tools/scripts/changed_surface_script_families.py "
           "--configure-only --write   (or --build-dir <configured dir> --write)")
    base = script_test_inputs.resolve_base(root, args.base)
    touched = sorted(script_test_inputs.changed_files(root, base)) if base else None
    scope = set(touched) if touched is not None else None
    try:
        removed = globally_removed_registered_tests(root, base, current, updated)
    except GenerationError as error:
        print(f"changed-surface script families: cannot read base outputs: {error}", file=sys.stderr)
        return 2
    if removed:
        print("changed-surface script families: file=" + str(storage) +
              "; cause_class=REMOVED_BASE_ENTRY; test=" + ",".join(removed) +
              "; evidence=tests remain registered on main and current CTest output but are absent "
              "from the committed inventory; fix=`pulp build --clean`; safe_to_auto_apply=no; "
              "verify=`python3 tools/scripts/changed_surface_script_families.py --build-dir "
              "<gate-build> --check`", file=sys.stderr)
        print("This is always blocking on pull-request heads; regenerate from a complete "
              "gate-profile configure.", file=sys.stderr)
        if not script_test_inputs.advisory_here():
            # Blocking whatever the diff scope; whether fragment drift defers
            # the artifact still uses the fragment check's own scope.
            emit_families(root, args, tests, storage, current_files, updated_files, base, scope)
            return 1
    if touched is not None and not any(blocks_on(path) for path in touched):
        print(f"changed-surface script families: file={storage}; cause_class=ADVISORY_DRIFT; "
              f"evidence=generated family mapping differs but this change touches none of its inputs; "
              f"fix={fix}; safe_to_auto_apply=no; verify=`python3 tools/scripts/changed_surface_script_families.py "
              "--build-dir <gate-build> --check`")
        return 0
    print(f"changed-surface script families: file={storage}; cause_class=INVENTORY_DRIFT; "
          f"evidence=generated family mapping differs; fix={fix}; safe_to_auto_apply=no; "
          "verify=`python3 tools/scripts/changed_surface_script_families.py --build-dir <gate-build> --check`",
          file=sys.stderr)
    stale_outputs = sorted(name for name in current_files.keys() | updated_files.keys()
                           if current_files.get(name) != updated_files.get(name))
    for name in stale_outputs[:12]:
        print(f"  stale output: {name}", file=sys.stderr)
    for line in describe_drift(current, updated)[:12]:
        print(f"  {line}", file=sys.stderr)
    emit_families(root, args, tests, storage, current_files, updated_files, base, scope)
    if script_test_inputs.advisory_here():
        print("::warning title=changed-surface script families stale (advisory in a merge group)::"
              "regenerate on the next push")
        return 0
    return 1


def emit_families(root: Path, args: argparse.Namespace, tests: list[dict], storage: Path,
                  current: dict[str, str], updated: dict[str, str],
                  base: str | None, touched: set[str] | None) -> None:
    """Emit replacements that apply-derived can repair without deleting files."""
    if not getattr(args, "emit_expected", None):
        return
    refusal = emit_refusal(root, args.build_dir, tests, base, touched)
    if current.keys() - updated.keys():
        refusal = "regeneration must remove obsolete files"
    if refusal:
        print(f"changed-surface script families: no expected {storage} written to "
              f"{args.emit_expected}: {refusal}", file=sys.stderr)
        return
    directory = Path(args.emit_expected)
    if storage == FAMILIES_DIR:
        directory /= storage.name
    replacements = {name: text for name, text in updated.items() if current.get(name) != text}
    write_outputs(directory, {}, replacements)
    print(f"changed-surface script families: expected {storage} written under {directory}. "
          f"Apply with `shipyard apply-derived --pr <n> --push` using the "
          f"`{EXPECTED_ARTIFACT}` artifact.", file=sys.stderr)


def emit_refusal(root: Path, build_dir: Path, tests: list[dict], base: str | None,
                 touched: set[str] | None) -> str | None:
    """Why --check must not emit the expected families file, or None.

    The file is generated from the checked-in script-input fragments. When this
    configure would change them, script-test-inputs-drift fails in the same
    run and emits replacement fragments, and a families file from the old
    fragments would already be stale against them: defer the families repair
    until CI checks the head that holds the fragment repair. A merge group's
    advisory run never emits (an unrelated job failure would publish it).
    Only fragment drift this change owns defers it: that is exactly what the
    fragment check blocks on and emits, so advisory drift elsewhere never
    withholds a families repair. A stale configure never emits either: it can
    omit a newly registered test and so drop that test's mappings."""
    if script_test_inputs.advisory_here():
        return "a merge group's drift is advisory and leaves nothing to apply"
    stale_note = script_test_inputs.stale_build_reason(build_dir, root)
    if stale_note:
        return "this build tree may be stale (" + stale_note.split("; ")[0] + "); reconfigure first"
    declared = (script_inputs_store.load(root) or {}).get("tests") or {}
    current = {"tests": script_test_inputs.script_entries({"tests": tests}, root, build_dir)}
    try:
        stale = sorted(name for kind, name, paths in script_test_inputs.drift(current, {"tests": declared})
                       if script_test_inputs.drift_owned(kind, name, paths, current, root, base, touched))
    except script_inputs_store.StoreError as exc:
        return f"cannot read the requested base: {exc}"
    if stale:
        return ("the checked-in script-input fragments differ from this configure ("
                + ", ".join(stale[:5]) + (", ..." if len(stale) > 5 else "")
                + "); repair them first, then the families file is checked again on that head")
    return None


def outside_gate_profile(build_dir: Path, tests: dict | None = None) -> list[str]:
    """Why this build registers a different test set from the required gate's
    configure: script_test_inputs' gate-profile switches (the one rule both
    generated manifests share) and another platform. Empty for a gate-profile
    build."""
    reasons = script_test_inputs.outside_gate_profile_build(build_dir, tests)
    platform = script_test_inputs.outside_gate_platform(build_dir)
    if platform:
        reasons.append(platform)
    return reasons


def gate_profile_build(root: Path, current: Path) -> Path | None:
    """Find a configured sibling build that can authoritatively run the gate check."""
    def configure_stamp(build: Path) -> float:
        cache_stamp = (build / "CMakeCache.txt").stat().st_mtime
        reply_stamp = inventory.codemodel_reply_mtime(build)
        return max(cache_stamp, reply_stamp or 0)

    candidates: list[Path] = []
    current = current.resolve()
    cmake_inputs: list[Path] | None = []
    cmake_inputs_error: str | None = None
    try:
        tracked = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], check=True,
                                 capture_output=True).stdout.decode("utf-8", "replace").split("\0")
        cmake_inputs = [root / rel for rel in tracked
                        if rel == "CMakeLists.txt" or rel.endswith("/CMakeLists.txt")
                        or rel.endswith(".cmake")]
    except (OSError, subprocess.CalledProcessError) as error:
        cmake_inputs = None
        cmake_inputs_error = str(error)
    for candidate in sorted(root.glob("build*")):
        if not candidate.is_dir() or candidate.resolve() == current:
            continue
        if not (candidate / "CTestTestfile.cmake").is_file():
            continue
        if not inventory.codemodel_reply_available(candidate):
            continue
        if outside_gate_profile(candidate):
            continue
        cache = candidate / "CMakeCache.txt"
        if not cache.is_file():
            print(f"changed-surface script families: rejecting gate-profile candidate "
                  f"{candidate}: missing CMakeCache.txt")
            continue
        if cmake_inputs is None:
            print(f"changed-surface script families: rejecting gate-profile candidate "
                  f"{candidate}: cannot enumerate tracked CMake inputs ({cmake_inputs_error})")
            continue
        stamp = configure_stamp(candidate)
        stale_input = next((path for path in cmake_inputs
                            if path.is_file() and path.stat().st_mtime > stamp), None)
        if stale_input is not None:
            print(f"changed-surface script families: rejecting gate-profile candidate "
                  f"{candidate}: configure stamp predates tracked CMake input {stale_input}")
            continue
        candidates.append(candidate.resolve())
    if not candidates:
        return None
    return max(candidates, key=configure_stamp)


def describe_drift(current: str, regenerated: str) -> list[str]:
    """Which mapped paths a regeneration would add, drop or move."""
    def mapping(text: str) -> dict[str, set[str]]:
        import tomllib
        try:
            body = tomllib.loads(text)
        except tomllib.TOMLDecodeError:
            return {}
        owners: dict[str, set[str]] = {}
        for family in body.get("families", []):
            for path in family["paths"]:
                owners.setdefault(path, set()).update(family["tests"])
        return owners
    old, new = mapping(current), mapping(regenerated)
    lines = []
    for path in sorted(set(old) | set(new)):
        if path not in new:
            lines.append(f"{path}: no longer mapped")
        elif path not in old:
            lines.append(f"{path}: newly mapped")
        elif old[path] != new[path]:
            added, dropped = sorted(new[path] - old[path]), sorted(old[path] - new[path])
            lines.append(f"{path}: readers +{added[:3]} -{dropped[:3]}")
    return lines


def family_tests(text: str) -> set[str]:
    """Return the tests represented by a generated families file."""
    import tomllib
    try:
        body = tomllib.loads(text)
    except tomllib.TOMLDecodeError:
        return set()
    return {test for family in body.get("families", [])
            for test in family.get("tests", [])}


def globally_removed_registered_tests(root: Path, base: str | None,
                                      committed: str, regenerated: str) -> list[str]:
    """Find tests still represented on main and current CTest output but
    absent from the committed generated inventory, independent of diff paths."""
    if not base:
        return []
    try:
        baseline = family_tests(snapshot_families(Snapshot(root, base, {})))
    except (OSError, subprocess.CalledProcessError):
        return []
    current = family_tests(regenerated)
    present = family_tests(committed)
    return sorted((baseline & current) - present)


def blocks_on(path: str) -> bool:
    """A changed path that a stale generated family could bound wrongly."""
    return (path in {str(CONFIG), "tools/scripts/changed_surface_script_families.py"}
            or inventory.is_generated_families_path(path)
            or script_inputs_store.is_store_path(path)
            or (path.startswith(SCRIPT_DIR) and path.endswith(".py"))
            or bool(SKILL_DOC_RE.match(path)))


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
