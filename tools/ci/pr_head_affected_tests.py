#!/usr/bin/env python3
"""Run, on a pull-request head, the ctests the pull request's own diff reaches.

A pull-request head runs only the `pr-fast` tier; the full suite runs in the
merge group, where one failing test ejects every pull request batched with it.
Over a week, most merge-group `macos` failures were a pull request's OWN test,
one its diff plainly reaches, failing there instead of on its head. This step
closes that gap without bringing the full suite back to pull requests: after
the fast tier, it runs the tests `pulp affected` selects for the pull
request's base→head diff, and a failure fails the required check.

Selection is the one `pulp affected` already uses
(tools/scripts/affected_targets.py → changed_surface_inventory.project_affected,
with the Shipyard changed-surface families), plus these rules:

  * a diff that touches only docs, agent skills, workflows or planning selects
    nothing extra, and so does a selection the projection could not focus:
    its "all" fallback is never taken on a pull request head (it would cost
    about 12 minutes on a third of pull requests);
  * path families the projection cannot see: `tools/cmake/**` reaches the
    `cmake-*` fixture tests, and the wide non-native tier's manifest, classifier
    or any ctest registration under `test/` reaches `wide-non-native-selftest`,
    and `experimental/pulp-rs/**` or a file the crate embeds reaches the
    `pulp-rust-*` tests;
  * `pr-fast` members already ran and are left out;
  * the extra time is capped: head-critical tests run together in the first
    concurrent batch, ordinary tests follow in bounded batches, no batch starts
    once the budget is spent, and every test that did not run is listed as
    skipped;
  * merge-only checks (selected because the diff changes their declared
    inputs, adds or edits their registration, or by a path family) run first,
    then the Catch2 cases whose lines the diff adds or edits, then the tests
    built from the sources the diff edits. If the budget still pushes one
    out, the step fails, because nothing else runs it before the merge group.
    An ordinary affected test the budget pushes out is deferred to the merge
    queue, which runs the full suite, and the step stays neutral.

A failing script-driven test is re-run from a checkout of the base; when every
test it fails also fails there, main was already red and the failure is
reported as PRE-EXISTING ON BASE instead of failing this pull request.
Compiled tests are never exempted (their binary is this pull request's).

An approved head is the exception to the budget. `--admission` (build.yml
passes it when the head's `review-verdict` check is green) raises the budget
to `--admission-budget-secs` and, with `--prior-summary`, drops the tests an
earlier attempt of the same run already passed on the same tested commit, so
the run executes exactly what that attempt deferred. The workflow
deferred-tests-admission.yml re-runs an approved head's `macos` job when its
budgeted attempt deferred tests, so those tests run on the head before the
merge queue does instead of first in a merge group (tools/ci/deferred_admission.py).
`--summary-json` writes the summary with the test lists for that workflow.

Output: one `::notice title=pr-head-affected-tests::` JSON line
(`pulp-pr-head-affected-tests/v1`) with the counts and minutes, then any
failures. Exit 1 when a selected test failed because of this pull request, a
selected merge-only check was skipped for budget, a required path family
reached by the diff selected no test, or a test such a family selected did
not run (excluded by label or absent); 0 otherwise (including when
nothing was selected or only ordinary affected tests were deferred), 2 when an
input could not be read. Local pre-push uses `--unbuilt-not-checked` to defer
tests with unbuilt declared targets before CTest runs. Those deferrals leave
the exit status unchanged. A failure whose batch report names a missing build
artifact is also NOT CHECKED and returns 77 if nothing else failed.

`--configured-only` is for the macOS lane that configures and does not build.
It runs only the script-driven tests whose declared inputs the diff touches and
that need no built target. A failing test whose command names a script in the
checkout has to pass on the base to count; one that names no such script cannot
be compared and counts. Only a
failure or an unreadable input inventory fails the step; whatever did not run
is left to the merge queue.
"""

from __future__ import annotations

import argparse
import io
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools" / "scripts"))

import affected_targets  # noqa: E402
import build_time_report  # noqa: E402
import changed_surface_inventory as inventory  # noqa: E402
import cmake_registration_impact as registration_impact  # noqa: E402
import vellum_suite_lane  # noqa: E402
import vellum_version_gate  # noqa: E402

SCHEMA = "pulp-pr-head-affected-tests/v1"
# The pre-push hook reads 77 as NOT CHECKED (see tools/scripts/prepush_affected_tests.py).
NOT_CHECKED = 77
DEFAULT_BUDGET_SECS = 600
# An approved head's attempt runs what the budgeted attempt deferred. Past this
# it defers the rest to the merge queue as before, never fails for time.
ADMISSION_BUDGET_SECS = 2400
PR_FAST_LABEL = "pr-fast"
# Tiers with a step of their own on every macOS pull-request head.
PR_HEAD_TIERS = frozenset({PR_FAST_LABEL, "pr-guard"})

# A diff made only of these selects nothing extra: none of them is an input to
# a test the projection could name, and the fast tier already reads them.
NON_TEST_PREFIXES = (".agents/", ".claude", ".codex", ".github/", "docs/", "planning")
NON_TEST_SUFFIXES = (".md",)

# Files outside experimental/pulp-rs that the crate compiles in: the
# include_str!/include_bytes! targets and the build script's
# cargo:rerun-if-changed inputs. A test derives this set from the crate's
# sources and requires an exact match, so a new compile-time input cannot be
# missed.
PULP_RS_EXTERNAL_INPUTS = (
    ".agents/skills/trace-sql/pulp_gpu_health_transitions.sql",
    ".agents/skills/trace-sql/pulp_gpu_probe_correlation.sql",
    ".agents/skills/trace-sql/pulp_gpu_startup_breakdown.sql",
    "tools/audio_validation_catalog.inc",
    "tools/import-design/browser_capture/runtime_manifest.txt",
    "tools/packages/pulp-packages-verify.cmake",
    "tools/packages/tool-registry.json",
    "tools/scripts/release_product_matrix.json",
)

# Files outside the crate that its tests open at run time through
# CARGO_MANIFEST_DIR (a trailing `/` names a directory). A test reads the
# crate's sources for repo-root joins it can resolve statically (string
# literals and `const` paths) and requires each to be listed here. A path
# built at run time from anything else is outside that check, so this list is
# still the coverage boundary for such a read.
PULP_RS_TEST_TIME_INPUTS = (
    "test/fixtures/perfetto-gpu/",
    "tools/ci/record_build_metric.sh",
    "tools/packages/chrome-for-testing-verification.md",
    "tools/packages/packages.lock.schema.json",
    "tools/packages/tool-registry.json",
)

# Paths the build graph cannot connect to the tests that read them.
PATH_FAMILIES = (
    ("cmake-fixtures", re.compile(r"^tools/cmake/"), re.compile(r"^cmake-")),
    # The wide non-native tier's contract reads its own manifest and classifier
    # and every ctest registration (it accounts for each tree-walking scanner a
    # registration adds), so a new registration can break it with no edit to
    # the tier itself.
    ("wide-non-native",
     re.compile(r"^(tools/(ci/wide_non_native_checks\.json|scripts/(classify_changes|wide_non_native)\.py)"
                r"|test/(CMakeLists\.txt|.*\.cmake))$"),
     re.compile(r"^wide-non-native-selftest$")),
    # The GPU-audio provider probes compare their compiled-in Dawn/Skia identity
    # with the pinned provider. That identity is produced at configure time by
    # CMake and the identity script and read back through target properties or
    # definitions, so no source dependency links a producer edit to the probes.
    ("gpu-audio-provider-identity",
     re.compile(r"^(core/gpu_audio/CMakeLists\.txt|tools/cmake/PulpGpuAudioProvider\w*\.cmake"
                r"|tools/scripts/gpu_audio_provider_identity\.py|tools/deps/manifest\.json"
                r"|test/cmake/verify_gpu_audio_provider\w*\.cmake)$"),
     re.compile(r"^pulp-gpu-(audio-provider-identity|host-mapped-pointer-|dawn-shared-io-provider-)")),
    # The iOS control-shipping probe is a cmake-driven fixture, so its source
    # files are invisible to the Python input inventory. Keep edits to the
    # fixture and its registration connected to the test on PR heads.
    ("ios-auv3-control-shipping",
     re.compile(r"^(test/cmake/(cmake_smoke_tests\.cmake|test_ios_auv3_control_shipping\.cmake)|"
                r"test/fixtures/ios-auv3-control-shipping/.*)$"),
     re.compile(r"^cmake-ios-auv3-control-shipping$")),
    ("no-editor-link-floor",
     re.compile(r"^test/fixtures/no_editor_link_floor/"),
     re.compile(r"^no-editor-(plugin-link-floor-artifacts|link-floor-runtime-pattern)$")),
    # The Rust CLI is built and tested by cargo, not by CMake targets, so the
    # crate owns no CMake sources and the projection never reaches its cargo
    # tests. Without this an edit to the crate, or to a file it reads, runs
    # them only in the merge group, where a failure ejects the whole batch.
    # Only the crate's top-level prose selects nothing; Markdown under
    # tests/fixtures is test input.
    ("pulp-rs-cargo",
     re.compile(r"^(experimental/pulp-rs/(?!(README|UPSTREAM_SYNC)\.md$)"
                r"|(" + "|".join(re.escape(p) + ("" if p.endswith("/") else "$") for p in
                                 PULP_RS_EXTERNAL_INPUTS + PULP_RS_TEST_TIME_INPUTS) + r"))"),
     re.compile(r"^pulp-rust-")),
    # The sync primitives are included by most of the tree, so an edit to one
    # selects thousands of tests and the budget reaches their own concurrency
    # hammers only by luck. The hammers are the one proof those edits did not
    # break publication ordering, so they run first.
    ("runtime-sync-hammers",
     re.compile(r"^core/runtime/include/pulp/runtime/(triple_buffer|seqlock|spsc_queue)\.hpp$"),
     re.compile(r"^(TripleBuffer|SeqLock|SpscQueue)\b.*\bhammer\b")),
    # Same shape: buffer_ops.hpp reaches every processor, and its own cases
    # (named `buffer_ops...`) are what check the helpers it declares.
    ("audio-buffer-ops",
     re.compile(r"^core/audio/(include/pulp/audio/buffer_ops\.hpp|src/buffer_ops\.cpp)$"),
     re.compile(r"^buffer_ops\b")),
)


def diff_paths(base: str, head: str, repo: Path = REPO_ROOT) -> list[str]:
    # NUL-delimited: line mode quotes a path with a quote, control or
    # non-ASCII character, and the quoted spelling matches no path rule.
    out = subprocess.run(["git", "diff", "--name-only", "-z", "--no-renames", base, head],
                         cwd=repo, capture_output=True, check=True).stdout
    return [os.path.normpath(p.decode("utf-8", "surrogateescape"))
            for p in out.split(b"\0") if p]


def changed_lines(base: str, head: str, paths: list[str],
                  repo: Path = REPO_ROOT) -> dict[str, tuple[set[int], list[str]]]:
    """Per path: the head-side lines each hunk touches, and the removed lines.

    A pure deletion touches the lines on either side of where it was.
    """
    if not paths:
        return {}
    out = subprocess.run(["git", "diff", "-U0", "--no-renames", base, head, "--", *paths],
                         cwd=repo, capture_output=True, check=True).stdout.decode(
                             "utf-8", "surrogateescape")
    changes: dict[str, tuple[set[int], list[str]]] = {}
    current: tuple[set[int], list[str]] | None = None
    requested = set(paths)
    exact_paths = (p for p in diff_paths(base, head, repo) if p in requested)
    pending: str | None = None
    for row in out.split("\n"):
        if row.startswith("diff --git "):
            # One section per file, in diff_paths() order; a deleted file has a
            # section but no '+++ ' path, so advance here, not on the header.
            pending = next(exact_paths, None)
            current = None
            continue
        if row.startswith("+++ "):
            name = row[4:]
            current = None if name == "/dev/null" or pending is None else changes.setdefault(
                os.path.normpath(pending), (set(), []))
            continue
        if row.startswith("--- ") or current is None:
            continue
        hunk = _HUNK.match(row)
        if hunk:
            start, count = int(hunk.group(1)), int(hunk.group(2) or 1)
            current[0].update(range(start, start + count) if count else (start, start + 1))
        elif row.startswith("-"):
            current[1].append(row[1:])
    return changes


def is_non_test_path(path: str) -> bool:
    return path.startswith(NON_TEST_PREFIXES) or path.endswith(NON_TEST_SUFFIXES)


def source_lane_contract_tests(paths: list[str], names: list[str],
                               root: Path = REPO_ROOT) -> list[str]:
    """The source-selftest lane's own contract tests, when the diff edits a lane entry.

    The lane contract reads every entry's script (it rejects platform gates and
    third-party imports), so editing any script in tools/ci/source_selftests.json
    can break it without touching the lane itself.
    """
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    try:
        import source_selftests as lane
        entries = lane.load_manifest(root / "tools" / "ci" / "source_selftests.json")
        # entry_sources resolves both `{repo}/x.py` and `-m unittest <module>` entries.
        scripts = {src.resolve().relative_to(root.resolve()).as_posix()
                   for e in entries for src in lane.entry_sources(e, root)}
    except Exception:  # noqa: BLE001 - an unreadable manifest is the lane's own failure
        return []
    finally:
        sys.path.pop(0)
    scripts |= {"tools/ci/source_selftests.json", "tools/ci/source_selftests.py"}
    if not any(p in scripts for p in paths):
        return []
    return [n for n in names if n.startswith("source-selftest-lane-")]


# Families whose tests are registered on every platform the step runs on. One
# of them selecting nothing means its test names drifted from its pattern (a
# renamed case), which would silently reopen the gap it closes, so the step
# fails. The other families name platform- or configuration-specific tests
# that are legitimately absent from some builds.
REQUIRED_FAMILIES = frozenset({"runtime-sync-hammers", "audio-buffer-ops", "pulp-rs-cargo"})


# A required family whose tests exist only when an optional component is
# configured. When none is registered the lane lacks the component, and saying
# the case was renamed sends the reader to the wrong fix.
UNCONFIGURED_FAMILY_REASONS = {
    "pulp-rs-cargo": "no pulp-rust-* test is registered: pulp-rs is not configured on this lane "
                     "(cargo or rustc not found, PULP_BUILD_RUST_CLI=OFF, or PULP_SKIP_RUST_CLI set)",
}


def empty_family_message(family: str) -> str:
    reason = UNCONFIGURED_FAMILY_REASONS.get(
        family, "its test-name pattern no longer matches the registered cases (a renamed "
                "case?); update PATH_FAMILIES so the diff's own checks run")
    return f"path family {family} matched this diff but selected no test: {reason}"


def empty_required_families(families: dict[str, list[str]]) -> list[str]:
    """Required families the diff reached that select no inventory test."""
    return sorted(f for f, tests in families.items() if f in REQUIRED_FAMILIES and not tests)


def family_tests(paths: list[str], names: list[str]) -> dict[str, list[str]]:
    """Family name → inventory tests it adds for these changed paths."""
    added: dict[str, list[str]] = {}
    for family, path_re, test_re in PATH_FAMILIES:
        if any(path_re.search(p) for p in paths):
            added[family] = [n for n in names if test_re.search(n)]
    return added


def inventory_tests(build: Path) -> dict[str, set[str]]:
    """Every registered test name → its labels."""
    out = subprocess.run(["ctest", "--test-dir", str(build), "-N", "--show-only=json-v1"],
                         capture_output=True, text=True, check=True).stdout
    tests = {}
    for test in json.loads(out).get("tests", []):
        labels: set[str] = set()
        for prop in test.get("properties", []):
            if prop.get("name") == "LABELS":
                labels = set(prop.get("value") or [])
        tests[test["name"]] = labels
    return tests


_UNOWNED = re.compile(r"^(?:source not owned by any configured target|"
                      r"header without an owning target): (.+)$")
_HUNK = re.compile(r"^@@ -\S+ \+(\d+)(?:,(\d+))? @@")
SCRIPT_INPUTS_LIST = Path("test/ctest_script_inputs")

# Reuse the repository reads that the generated literal-input inventory
# cannot infer from the version scan and the retired-suite list.
VELLUM_SUITE_INPUTS = frozenset(
    path.relative_to(vellum_suite_lane.REPO).as_posix()
    for path in (vellum_suite_lane.MANIFEST, vellum_suite_lane.RETIRED_LIST)
)
SCRIPT_INPUT_RULES = {
    "vellum-suite-lane-selftest": VELLUM_SUITE_INPUTS.__contains__,
    "vellum-version-gate": vellum_version_gate.reads_path,
}


class ScriptInputsError(RuntimeError):
    """The declared-input inventory is missing, unreadable or the wrong shape."""


def script_input_rule_tests(paths: list[str]) -> list[str]:
    """Checks a path rule in SCRIPT_INPUT_RULES selects; each must execute."""
    return sorted(name for name, reads_path in SCRIPT_INPUT_RULES.items()
                  if any(reads_path(path) for path in paths))


def declared_script_inputs(root: Path = REPO_ROOT) -> dict[str, list[str]]:
    """Test name to declared inputs, from test/ctest_script_inputs/.

    An inventory that is absent, unreadable or malformed raises: reading it
    as empty would silently drop every check it declares. An explicit empty
    inventory (``{"tests": {}}``) is valid.
    """
    import script_inputs_store
    where = script_inputs_store.location(root).as_posix()
    try:
        document = script_inputs_store.load(root)
    except (OSError, ValueError) as exc:
        raise ScriptInputsError(f"{where}: cannot read the declared-input inventory: {exc}") from exc
    if document is None:
        raise ScriptInputsError(f"{where}: no readable declared-input inventory")
    tests = document.get("tests") if isinstance(document, dict) else None
    if not isinstance(tests, dict):
        raise ScriptInputsError(f"{where}: the inventory has no `tests` mapping")
    declared: dict[str, list[str]] = {}
    for name, entry in tests.items():
        if not isinstance(entry, dict):
            raise ScriptInputsError(f"{where}: {name}: the entry is not a mapping")
        inputs = entry["inputs"] if "inputs" in entry else []
        if not isinstance(inputs, list) or not all(isinstance(i, str) for i in inputs):
            raise ScriptInputsError(f"{where}: {name}: `inputs` is not a list of paths")
        declared[name] = [i.rstrip("/") for i in inputs]
    return declared


def script_input_tests(paths: list[str], root: Path = REPO_ROOT) -> list[str]:
    """Script-driven ctests whose declared inputs the diff touches.

    test/ctest_script_inputs/ records what each script test reads (its
    imports, fixtures, the files it parses), which the build graph cannot see.
    Raises ScriptInputsError when that inventory cannot be read.
    """
    picked = set(script_input_rule_tests(paths))
    for name, inputs in declared_script_inputs(root).items():
        if any(p == i or p.startswith(i + "/") for p in paths for i in inputs):
            picked.add(name)
    return sorted(picked)


# A Catch2 case header and its name. Discovery registers each case as a ctest
# of that name, optionally behind a TEST_PREFIX.
_CATCH_CASE = re.compile(
    r'\b(?:TEST_CASE|TEST_CASE_METHOD|SCENARIO|TEMPLATE_TEST_CASE|TEMPLATE_TEST_CASE_METHOD)'
    r'\s*\((?:\s*[\w:<>]+\s*,)?\s*"((?:[^"\\]|\\.)*)"')
_CATCH_SOURCE_EXTENSIONS = (".cpp", ".cc", ".cxx", ".mm")


def catch_case_names(text: str) -> list[tuple[int, str]]:
    """(1-based line, registered name) for each Catch2 case header in ``text``.

    The name is the string literal with its C++ escapes undone (`\\"` reads
    as `"`), which is the name catch_discover_tests registers.
    """
    return [(text.count("\n", 0, m.start()) + 1, re.sub(r"\\(.)", r"\1", m.group(1)))
            for m in _CATCH_CASE.finditer(text)]


def _matches_case(name: str, case: str) -> bool:
    """A ctest name registered for Catch2 case ``case``: the bare name, the
    name behind a TEST_PREFIX, or a TEMPLATE_TEST_CASE instantiation
    (`case - Type`)."""
    for candidate in (name, name.split(": ", 1)[1] if ": " in name else None):
        if candidate is not None and (candidate == case or candidate.startswith(case + " - ")):
            return True
    return False


def edited_case_tests(paths: list[str], names: dict[str, set[str]],
                      changes: dict[str, tuple[set[int], list[str]]] | None,
                      root: Path = REPO_ROOT) -> list[str]:
    """Ctests for the Catch2 cases whose lines the diff adds or edits.

    A test the pull request writes or rewrites is the one most likely to fail
    on its head, but a header edit can make the projection select thousands of
    tests, and the budget then reaches it only by luck. Each case spans from
    its TEST_CASE line to the next one; a touched line inside that span selects
    the ctest of that name (or one that ends with it, for a TEST_PREFIX).
    """
    if not changes:
        return []
    wanted: set[str] = set()
    for rel in paths:
        if not rel.startswith("test/") or not rel.endswith(_CATCH_SOURCE_EXTENSIONS):
            continue
        touched = changes.get(rel, (set(), []))[0]
        if not touched:
            continue
        try:
            text = (root / rel).read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        starts = catch_case_names(text)
        for index, (line, case) in enumerate(starts):
            end = starts[index + 1][0] if index + 1 < len(starts) else text.count("\n") + 2
            if any(line <= t < end for t in touched):
                wanted.add(case)
    return sorted(n for n in names if any(_matches_case(n, case) for case in wanted))


def own_tests(build: Path, root: Path, paths: list[str]) -> list[str]:
    """Tests run by the programs whose own sources the diff edits.

    A pull request that edits a test file, or the source of a probe program a
    test runs, is the likeliest to break that test, and the projection loses it
    when the rest of the diff is too wide to focus. Only executables that
    compile an edited source count, not every library dependent.
    """
    if not inventory.codemodel_reply_available(build):
        return []
    model = inventory.load_codemodel_targets(build)
    edited = {p for p in paths if os.path.splitext(p)[1] in inventory.SOURCE_EXTENSIONS}
    owners = {t.name for t in model.targets.values()
              if t.type == "EXECUTABLE" and edited & set(t.sources)}
    index = inventory.artifact_index(model)
    entries = inventory.load_projection_ctest_entries(build) or []
    return sorted({e.name for e in entries if inventory.command_owners(e.command, index) & owners})


# A diff reaches only a handful of test executables through a CMake or
# dependency edge. A larger rebuilt set means the directory, not the diff,
# drove the build: a cold or reconfigured directory, or a warm one last used
# for another branch or an older main. Those rebuild every executable that
# differs, and the step must not widen to the suite on their account.
REBUILT_EXECUTABLE_CAP = 8


def rebuilt_binary_tests(build: Path, why: list[str] | None = None) -> list[str]:
    """Tests whose executable was rebuilt by the current Ninja invocation.

    Source projection misses tests whose binary is rebuilt through a CMake or
    dependency edge, which is exactly how a rebuilt migration-index test was
    omitted from a PR head. Ninja's latest log invocation is the build's own
    ground truth for outputs actually produced. Map those executable outputs
    back through the CTest command inventory.

    The rebuilt set is bound to this diff only when it is narrow: none when
    the build system was regenerated during this build, and none when more
    than REBUILT_EXECUTABLE_CAP executables were rebuilt. ``why`` receives the
    reason when the set is dropped.
    """
    why = why if why is not None else []
    log = build / ".ninja_log"
    build_start = build / ".pulp-build-start"
    if not log.is_file() or not build_start.is_file() or not inventory.codemodel_reply_available(build):
        return []
    try:
        runs = build_time_report.parse_ninja_log(log.read_text(encoding="utf-8", errors="replace"))
        model = inventory.load_codemodel_targets(build)
        entries = inventory.load_projection_ctest_entries(build) or []
    except (OSError, ValueError, inventory.InventoryError):
        return []
    if not runs:
        return []

    def key(path: str) -> str:
        value = Path(path)
        if not value.is_absolute():
            value = build / value
        return os.path.normpath(str(value))

    try:
        build_start_mtime = build_start.stat().st_mtime
    except OSError:
        return []
    # Ninja logs are cumulative on warm self-hosted runners. The marker is
    # written immediately before this PR head's build, so only artifacts whose
    # mtime belongs to this invocation may be treated as rebuilt. Without this
    # proof, a previous branch's output could select unrelated tests.
    built = {key(entry.output) for entry in runs[-1]
             if Path(key(entry.output)).is_file() and
             Path(key(entry.output)).stat().st_mtime >= build_start_mtime}
    executable_artifacts = {
        key(artifact)
        for target in model.targets.values()
        if target.type == "EXECUTABLE"
        for artifact in target.artifacts
    }
    rebuilt = built & executable_artifacts
    if not rebuilt:
        return []
    regenerated = [name for name in ("build.ninja", "CMakeCache.txt")
                   if (build / name).is_file()
                   and (build / name).stat().st_mtime >= build_start_mtime]
    if regenerated:
        why.append(f"{len(rebuilt)} rebuilt executable(s) ignored: {regenerated[0]} was "
                   "regenerated during this build, so every output is new")
        return []
    if len(rebuilt) > REBUILT_EXECUTABLE_CAP:
        why.append(f"{len(rebuilt)} rebuilt executable(s) ignored: more than "
                   f"{REBUILT_EXECUTABLE_CAP}, so the directory's history drove the "
                   "build, not this diff")
        return []
    # A rebuilt binary inside a bundle is reached through the bundle path too.
    rebuilt |= {bundle for artifact in rebuilt for bundle in inventory.bundle_dirs(artifact)}
    selected = []
    for entry in entries:
        if any(key(ref) in rebuilt for ref in inventory.command_path_refs(entry.command)):
            selected.append(entry.name)
    return sorted(set(selected))


def registration_tests(build: Path, paths: list[str], root: Path = REPO_ROOT,
                       changes: dict[str, tuple[set[int], list[str]]] | None = None
                       ) -> list[str]:
    """Tests whose registration the diff edits.

    Editing a registration changes a test's command, properties, build flags
    or the variables they read, and none of that reaches the test through a
    source dependency. `cmake_registration_impact` names the tests and targets
    the edited lines reach (with no `changes`, every line of an edited `test/`
    CMake file counts); a target's tests are the ctest entries that run it.
    """
    edited = [p for p in paths if p.startswith("test/")
              and (p.endswith(".cmake") or p.endswith("CMakeLists.txt"))]
    if not edited:
        return []
    names: set[str] = set()
    targets: set[str] = set()
    for rel in edited:
        try:
            text = (root / rel).read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        if changes is None:
            touched, removed = set(range(1, text.count("\n") + 2)), []
        else:
            touched, removed = changes.get(rel, (set(), []))
        reached = registration_impact.impact(text, touched, removed)
        names |= reached.tests
        targets |= reached.targets
    if targets and inventory.codemodel_reply_available(build):
        index = inventory.artifact_index(inventory.load_codemodel_targets(build))
        for entry in inventory.load_projection_ctest_entries(build) or []:
            if inventory.command_owners(entry.command, index) & targets:
                names.add(entry.name)
    return sorted(names)


_CMAKE_MODULE = re.compile(r"[\w.-]+\.cmake\b")


def command_reference_tests(build: Path, paths: list[str], root: Path = REPO_ROOT) -> list[str]:
    """Tests whose command names a file the diff edits, directly or through a
    `cmake -P` script that includes it.

    A `-D<VAR>=<file>` argument or a module a `cmake -P` script include()s is
    an input no build edge records, and an edit under tools/cmake/ makes the
    projection too wide to use, so these run as direct edges. A script's
    modules are matched by file name: include() paths are built from
    CMAKE_CURRENT_LIST_DIR and variables, which a static read cannot resolve.
    """
    changed = {os.path.normpath(str(root / p)) for p in paths}
    modules = {os.path.basename(p) for p in paths if p.endswith(".cmake")}
    if not changed:
        return []
    picked: set[str] = set()
    for entry in inventory.load_projection_ctest_entries(build) or []:
        refs = inventory.command_path_refs(entry.command)
        if changed & set(refs):
            picked.add(entry.name)
            continue
        if not modules or "-P" not in entry.command:
            continue
        script = entry.command[entry.command.index("-P") + 1:][:1]
        if not script:
            continue
        try:
            text = Path(script[0]).read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        if modules & set(_CMAKE_MODULE.findall(text)):
            picked.add(entry.name)
    return sorted(picked)


def script_reference_tests(paths: list[str], root: Path = REPO_ROOT) -> list[str]:
    """Script-driven ctests the gates.sh lanes would select for this diff.

    The same rules: the script itself changed, it loads a changed module
    through repo imports, its source names a changed file, or it walks a
    directory the diff changed something in.
    """
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    try:
        import source_selftests as lane
        entries = lane.python_ctest_entries(root)
        # No lane-file rule: editing the lane runner is a reason to run the
        # whole lane locally, not every script test on a pull-request head.
        return sorted(e["name"] for e in lane.select_for_changes(entries, paths, root,
                                                                 lane_files=()))
    except Exception:  # noqa: BLE001 - a helper that cannot read the tree selects nothing
        return []
    finally:
        sys.path.pop(0)


def project(build: Path, root: Path, paths: list[str]) -> inventory.Selection:
    """`pulp affected`'s projection of these paths onto the configured build.

    The step runs right after configuring and building the pull-request head,
    so the build system is current by construction; the staleness check the
    development loop needs (an edit since the last configure) does not apply.
    """
    families = affected_targets.policy_families(root)
    if not inventory.codemodel_reply_available(build):
        return inventory.all_selection(
            "no CMake codemodel reply in the build directory", [], 0, 0,
            inventory.DEFAULT_PROJECTION_THRESHOLD)
    model = inventory.load_codemodel_targets(build)
    changed = [p for p in paths if (root / p).is_file()]
    deleted = [p for p in paths if not (root / p).exists()]
    headers = {f for f in changed if os.path.splitext(f)[1] in inventory.HEADER_EXTENSIONS}
    deps_db = inventory.header_owners(build, model, headers)
    tests = inventory.load_projection_ctest_entries(build)
    # The development loop builds everything when one changed source has no
    # owning target, which is right for a build. Here it would throw away every
    # other file's tests, so an unowned file is set aside and the rest are
    # projected: that can only add tests the fallback would have dropped.
    set_aside: list[str] = []
    while True:
        selection = inventory.project_affected(
            model, changed, deleted, deps_db, tests,
            inventory.DEFAULT_PROJECTION_THRESHOLD, [], families, hosted=True)
        unowned = _UNOWNED.match(selection.reason) if selection.mode == "all" else None
        if not unowned or unowned.group(1) not in changed or len(set_aside) >= 200:
            break
        set_aside.append(unowned.group(1))
        changed = [p for p in changed if p != unowned.group(1)]
    if set_aside and selection.mode == "focused":
        selection.reason += f" (set aside {len(set_aside)} unowned file(s))"
    return selection


def select(build: Path, paths: list[str], names: dict[str, set[str]],
           root: Path = REPO_ROOT,
           changes: dict[str, tuple[set[int], list[str]]] | None = None) -> dict:
    """The extra tests for this diff, and why."""
    plan: dict = {"changed": len(paths), "mode": "none", "reason": "", "families": {},
                  "tests": []}
    if not paths:
        plan["reason"] = "the diff is empty"
        return plan
    chosen: list[str] = []
    own: list[str] = []
    docs_only = all(is_non_test_path(p) for p in paths)
    rebuilt_why: list[str] = []
    rebuilt = [] if docs_only else rebuilt_binary_tests(build, rebuilt_why)
    plan["rebuilt_binaries"] = len(rebuilt)
    if rebuilt_why:
        plan["rebuilt_binaries_ignored"] = rebuilt_why[0]
    chosen.extend(rebuilt)
    # Declared script inputs are exact, so they apply even where the build
    # projection does not (a docs/status file a census test parses).
    # A rule-matched check must execute on this head; main() fails the step
    # when it is missing from the inventory, excluded or not run.
    plan["required_input_tests"] = script_input_rule_tests(paths)
    try:
        inputs = script_input_tests(paths, root)
    except ScriptInputsError as exc:
        plan["script_inputs_error"] = str(exc)
        inputs = list(plan["required_input_tests"])
    plan["script_inputs"] = len(inputs)
    chosen.extend(inputs)
    scripts = script_reference_tests(paths, root)
    plan["script_references"] = len(scripts)
    chosen.extend(scripts)
    referenced = command_reference_tests(build, paths, root)
    plan["command_references"] = len(referenced)
    chosen.extend(referenced)
    # Unknown or undeclared script inputs are unsafe to skip. Run every
    # script-driven test when a tools/ script changed without a known edge.
    script_paths = [p for p in paths if p.startswith(("tools/ci/", "tools/scripts/"))]
    if script_paths and not inputs and not scripts:
        # The broad fallback is intentionally deferred: running every script
        # test cannot fit the PR-head budget reliably. The merge queue still
        # runs the full script tier, so this is a neutral, visible deferral.
        plan["selection_unknown"] = True
    registered = registration_tests(build, paths, root, changes)
    plan["registrations"] = len(registered)
    chosen.extend(registered)
    edited_cases = edited_case_tests(paths, names, changes, root)
    plan["edited_cases"] = len(edited_cases)
    chosen.extend(edited_cases)
    if all(is_non_test_path(p) for p in paths):
        plan["reason"] = "docs, skills, workflows or planning only"
    else:
        selection = project(build, root, paths)
        plan["mode"] = selection.mode
        plan["reason"] = selection.reason
        if selection.mode == "focused":
            chosen.extend(selection.tests)
        else:
            # Too wide to focus: still run what the diff edits directly.
            own = own_tests(build, root, paths)
            plan["own_tests"] = len(own)
            chosen.extend(own)
    families = family_tests(paths, sorted(names))
    lane_tests = source_lane_contract_tests(paths, sorted(names), root)
    if lane_tests:
        families["source-selftest-lane"] = lane_tests
    plan["families"] = {k: len(v) for k, v in families.items()}
    plan["empty_required_families"] = empty_required_families(families)
    plan["required_family_tests"] = sorted(
        {t for f, ts in families.items() if f in REQUIRED_FAMILIES for t in ts})
    for tests in families.values():
        chosen.extend(tests)
    # Merge-only checks reach a pull-request head only through their declared
    # inputs, a path family, or a registration the diff adds or edits (a new
    # test has no declared inputs until the manifest is regenerated). Nothing
    # else runs them before the merge group, so they go first, where the
    # budget is sure to reach them. The tests built from the sources the diff
    # edits come next, ahead of the wider projection.
    merge_only = set(inputs) | set(registered) | set(referenced)
    for tests in families.values():
        merge_only.update(tests)
    seen: set[str] = set()
    tests = [t for t in chosen if t in names and PR_FAST_LABEL not in names[t]
             and not (t in seen or seen.add(t))]
    plan["merge_only"] = [t for t in tests if t in merge_only]
    # The cases the diff itself writes come next, then the tests built from the
    # sources it edits, then the wider projection.
    first = set(merge_only)
    cases_first = [t for t in tests if t in set(edited_cases) and t not in first]
    first |= set(cases_first)
    own_first = [t for t in tests if t in set(own) and t not in first]
    first |= set(own_first)
    plan["priority_tests"] = plan["merge_only"] + cases_first + own_first
    plan["tests"] = plan["priority_tests"] + [
        t for t in tests if t not in first]
    return plan


def junit_outcomes(path: Path) -> dict[str, str]:
    """Test name → `run`, `fail` or `notrun` from a ctest JUnit file."""
    outcomes: dict[str, str] = {}
    if not path.is_file():
        return outcomes
    for case in ET.parse(path).getroot().iter("testcase"):
        status = case.get("status", "")
        failed = case.find("failure") is not None or case.find("error") is not None
        if status == "fail" or failed:
            outcomes[case.get("name", "")] = "fail"
        elif status in ("notrun", "disabled") or case.find("skipped") is not None:
            outcomes[case.get("name", "")] = "notrun"
        else:
            outcomes[case.get("name", "")] = "run"
    return outcomes


def fast_lane_executed(build: Path, required: set[str], report: Path | None = None) -> set[str]:
    """Required checks proved executed by this head's fast-tier JUnit report."""
    report = report or build / "ctest-pr-fast.junit.xml"
    outcomes = junit_outcomes(report)
    return {name for name in required if outcomes.get(name) in {"run", "fail"}}


def junit_timeout_tests(path: Path, batch_started: float, batch_ended: float) -> set[str]:
    """Return timeout tests that were running when the batch hit stop-time."""
    if not path.is_file():
        return set()
    timed_out: set[str] = set()
    for case in ET.parse(path).getroot().iter("testcase"):
        failure = case.find("failure")
        try:
            duration = float(case.get("time", "0"))
        except (TypeError, ValueError):
            duration = 0.0
        estimated_start = batch_ended - duration
        if (failure is not None and failure.get("message", "").strip().lower() == "timeout"
                and estimated_start + 1.0 >= batch_started):
            timed_out.add(case.get("name", ""))
    return timed_out


def junit_failure_evidence(path: Path) -> dict[str, str]:
    """Return the first useful failure line for each failed testcase."""
    evidence: dict[str, str] = {}
    if not path.is_file():
        return evidence
    for case in ET.parse(path).getroot().iter("testcase"):
        failure = case.find("failure")
        if failure is None:
            failure = case.find("error")
        if failure is None:
            continue
        text = (failure.text or "").strip()
        evidence[case.get("name", "")] = next((line.strip() for line in text.splitlines() if line.strip()),
                                               "ctest reported a failure without detail")
    return evidence


_MISSING_MARKERS = ("cannot find", "no such file", "not found", "does not exist")
_PATH_CHARS = r"\w./+@%=,-"
_MESSAGE_LINES = 3


def junit_case_output(case: ET.Element) -> str:
    """Everything one testcase reported: CTest puts the output in system-out/err
    beside an empty failure element, so the failure text alone is not enough."""
    parts = []
    for tag in ("failure", "error", "system-out", "system-err"):
        for node in case.findall(tag):
            parts.append(node.text or "")
    return "\n".join(parts)


def junit_case_outputs(path: Path) -> dict[str, str]:
    """Output of each failed testcase in one batch report."""
    outputs: dict[str, str] = {}
    if not path.is_file():
        return outputs
    for case in ET.parse(path).getroot().iter("testcase"):
        if case.find("failure") is not None or case.find("error") is not None:
            outputs[case.get("name", "")] = junit_case_output(case)
    return outputs


def write_left_out(deferred: list[str], unbuilt: list[str]) -> None:
    """Name every selected test this lane did not run on the job's summary page."""
    target = os.environ.get("GITHUB_STEP_SUMMARY")
    lines = [f"- `{test}`: {why}" for tests, why in (
        (deferred, "the time limit was reached"), (unbuilt, "needs a build")) for test in tests]
    if not target or not lines:
        return
    with open(target, "a", encoding="utf-8") as out:
        out.write("### Script tests not run on this pull request head\n\n"
                  "The merge queue runs them.\n\n" + "\n".join(lines) + "\n\n")


def select_configured(paths: list[str], names: dict[str, set[str]],
                      root: Path = REPO_ROOT) -> dict:
    """The tests a tree that was configured and not built can run for this diff."""
    plan: dict = {"changed": len(paths), "mode": "configured-only", "families": {}, "tests": [],
                  "reason": "script tests whose declared inputs the diff touches"}
    try:
        inputs = script_input_tests(paths, root)
    except ScriptInputsError as exc:
        plan["script_inputs_error"] = str(exc)
        return plan
    plan["tests"] = [t for t in inputs if t in names and not names[t] & PR_HEAD_TIERS]
    return plan


def declared_build_artifacts(build: Path) -> frozenset[str]:
    """Normalized absolute paths the build graph declares it produces.

    Empty when the file-API reply cannot be read: with no declaration there is
    no evidence, so no failure is ever called an unbuilt prerequisite.
    """
    try:
        model = inventory.load_codemodel_targets(build)
    except (OSError, ValueError, inventory.InventoryError):
        return frozenset()
    root = os.path.normpath(os.path.abspath(build))
    paths = set()
    for target in model.targets.values():
        for artifact in target.artifacts:
            path = os.path.normpath(os.path.join(root, artifact))
            if path.startswith(root + os.sep):
                paths.add(path)
    return frozenset(paths)


def target_outputs_exist(name: str, targets: dict[str, inventory.Target]) -> bool:
    # Aggregate targets have no artifact of their own.
    pending = [name]
    visited: set[str] = set()
    outputs: set[str] = set()
    while pending:
        current = pending.pop()
        if current in visited:
            continue
        visited.add(current)
        target = targets.get(current)
        if target is None:
            return False
        outputs.update(target.artifacts)
        pending.extend(target.dependencies)
    return bool(outputs) and all(Path(path).exists() for path in outputs)


def ninja_target_outputs(build: Path, name: str) -> set[Path] | None:
    """Return the generated Ninja inputs for a declared target when available.

    Aggregate CMake targets can have install prerequisites represented by the
    Ninja edge rather than by file-API target dependencies. Reading that edge
    keeps the local check aligned with the build the gate will actually use.
    """
    ninja = os.environ.get("NINJA", "ninja")
    visited: set[str] = set()

    def query(target: str) -> tuple[set[str], bool | None]:
        """Return the target's inputs and whether its rule is phony.

        The second value is None when Ninja does not know the target.
        """
        if target in visited:
            return set(), True
        visited.add(target)
        try:
            result = subprocess.run(
                [ninja, "-C", str(build), "-t", "query", target],
                capture_output=True, encoding="utf-8", check=False,
            )
        except OSError:
            return set(), None
        if result.returncode != 0:
            return set(), None
        inputs: set[str] = set()
        in_inputs = False
        phony = False
        for line in result.stdout.splitlines():
            if line.startswith("  input:"):
                in_inputs = True
                phony = line.split(":", 1)[1].strip() == "phony"
                continue
            if line.startswith("  ") and not line.startswith("    "):
                in_inputs = False
            if in_inputs and line.startswith("    "):
                # Implicit and order-only inputs carry a "| " or "|| " prefix.
                value = line.strip().lstrip("|").strip()
                if value and value not in {"phony", "validations:"}:
                    inputs.add(value)
        return inputs, phony

    def leaves(target: str) -> set[Path] | None:
        inputs, phony = query(target)
        if phony is None:
            return None
        if not phony:
            return {(build / target).resolve()}
        outputs: set[Path] = set()
        for value in inputs:
            path = (build / value).resolve()
            # A phony edge only names other outputs and never becomes a file. A
            # custom target in a subdirectory is one with a path-shaped name, so
            # ask Ninja for the rule instead of guessing from the spelling. A
            # built file needs no query.
            nested = None if path.is_file() else leaves(value)
            if nested is None:
                outputs.add(path)
            else:
                outputs.update(nested)
        return outputs

    return leaves(name)


def tests_needing_targets(build: Path, tests: list[str]) -> dict[str, set[str]]:
    # Explicit selection can reach tests and fixture providers outside the
    # authoritative corpus, including slow-affected SDK tests.
    entries = inventory.load_projection_ctest_entries(build, include_excluded=True)
    if entries is None:
        raise inventory.InventoryError("configured CTest selection data is unavailable")
    declarations = [(entry, inventory.declared_targets(entry)) for entry in entries]
    declared = set().union(*(targets for _, targets in declarations))
    if not declared:
        return {}
    try:
        targets = inventory.load_codemodel_targets(build).targets
    except (OSError, ValueError, inventory.InventoryError):
        targets = {}
    missing = set()
    for name in declared:
        ninja_outputs = ninja_target_outputs(build, name)
        if ninja_outputs is not None:
            if not ninja_outputs or not all(path.exists() for path in ninja_outputs):
                missing.add(name)
        elif not target_outputs_exist(name, targets):
            missing.add(name)
    blocked: dict[str, set[str]] = {}
    for entry, needed in declarations:
        if needed & missing:
            blocked.setdefault(entry.name, set()).update(needed & missing)
    if not blocked:
        return {}
    # CTest can add fixture providers even when they are absent from the test list.
    blocked_fixtures = any(entry.name in blocked and
                           ("FIXTURES_SETUP" in entry.properties or "FIXTURES_CLEANUP" in entry.properties)
                           for entry in entries)
    if not blocked_fixtures:
        return {name: blocked[name] for name in tests if name in blocked}
    deferred = {}
    for name in tests:
        closure, _ = inventory.follow_fixtures({name}, entries, {})
        needed = set().union(*(blocked[test] for test in closure if test in blocked))
        if needed:
            deferred[name] = needed
    return deferred


def unbuilt_prerequisite(output: str, declared: frozenset[str]) -> str | None:
    """The declared build artifact, missing on disk, that this output says is missing.

    A configured but unbuilt tree lacks artifacts a selected test installs or
    runs. Such a test could not run; it did not fail on the change. Three things
    must hold together: the complete normalized path is one the build graph
    declares, it does not exist, and the same message (one line, or CMake's
    wrapped block of up to three lines) says something is missing.
    A path the graph does not declare (a wrong library filename in an install
    script, say) is never matched, so a real regression stays a failure, and
    matching whole declared paths cannot cut a name at a space or comma.
    """
    lines = output.splitlines()
    # CMake wraps a long message: "file INSTALL cannot find" on one line, the
    # quoted path on the next and "No such file or directory." after it. The
    # marker and the path must then fall inside one block of at most
    # _MESSAGE_LINES consecutive lines.
    for index in range(len(lines)):
        block = " ".join(lines[index:index + _MESSAGE_LINES])
        lowered = block.lower()
        if not any(marker in lowered for marker in _MISSING_MARKERS):
            continue
        for path in sorted(declared):
            if os.path.lexists(path):
                continue
            if re.search(rf"(?<![{_PATH_CHARS}])" + re.escape(path) + rf"(?![{_PATH_CHARS}])", block):
                return path
    return None


def annotation_escape(value: str) -> str:
    """Keep GitHub workflow-command fields one-line and lossless."""
    return value.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")


def run_budgeted(build: Path, tests: list[str], budget: float, jobs: int,
                 label_exclude: str, junit_dir: Path, chunk: int,
                 priority_count: int = 0,
                 declared_artifacts: frozenset[str] = frozenset()) -> dict:
    """Run one priority batch, then fixed-size ordinary batches.

    ``declared_artifacts`` (the build graph's outputs) lets a failure whose own
    batch report names a declared, missing artifact be returned under
    ``unbuilt`` instead of ``failed``; empty means every failure stays one.
    """
    start = time.monotonic()
    deadline = start + budget
    deadline_wall = time.time() + budget
    results = {"passed": [], "failed": [], "skipped": [], "notrun": [],
               "excluded_or_absent": [], "failure_evidence": {}, "unbuilt": {}}
    index = min(priority_count, len(tests)) if priority_count > 0 else 0
    batches = []
    if priority_count > 0:
        batches.append((0, tests[:priority_count]))
    batches.extend((index, tests[index:index + chunk])
                   for index in range(index, len(tests), chunk))
    for batch_index, (index, batch) in enumerate(batches):
        if time.monotonic() - start >= budget:
            results["skipped"].extend(batch)
            continue
        listing = junit_dir / f"batch-{batch_index}.txt"
        listing.write_text("".join(f"{t}\n" for t in batch), encoding="utf-8")
        junit = junit_dir / f"batch-{batch_index}.xml"
        # A report left by an earlier run in a reused directory is not this
        # batch's result: remove it so only what this ctest wrote is read.
        junit.unlink(missing_ok=True)
        stop_time = time.strftime("%H:%M:%S", time.localtime(deadline_wall + 0.999))
        command = ["ctest", "--test-dir", str(build), "--tests-from-file", str(listing),
                   "--output-on-failure", "-C", "Release", "--timeout", "120",
                   "--stop-time", stop_time,
                   "--repeat", "until-pass:2", "-j", str(jobs), "--output-junit", str(junit)]
        if label_exclude:
            command += ["-LE", label_exclude]
        batch_started = time.monotonic()
        subprocess.run(command, check=False)
        batch_ended = time.monotonic()
        outcomes = junit_outcomes(junit)
        timeout_tests = junit_timeout_tests(junit, batch_started, batch_ended)
        budget_timeout = batch_ended >= deadline
        results["failure_evidence"].update(junit_failure_evidence(junit))
        outputs = junit_case_outputs(junit) if declared_artifacts else {}
        for test in batch:
            state = outcomes.get(test)
            if state == "fail" and budget_timeout and test in timeout_tests:
                results["skipped"].append(test)
            elif state == "fail":
                artifact = unbuilt_prerequisite(outputs.get(test, ""), declared_artifacts)
                if artifact:
                    results["unbuilt"][test] = artifact
                else:
                    results["failed"].append(test)
            elif state == "run":
                results["passed"].append(test)
            elif state == "notrun":
                # CTest's SKIP_RETURN_CODE is a self-reported notrun, not a
                # budget omission.  It is useful evidence but must not make
                # the PR-head step red.
                results["notrun"].append(test)
            elif budget_timeout and junit.is_file():
                # CTest may omit tests it never started after --stop-time.
                results["skipped"].append(test)
            else:
                results["excluded_or_absent"].append(test)
    results["seconds"] = round(time.monotonic() - start, 1)
    return results


def priority_count(plan: dict, tests: list[str]) -> int:
    """Return the contiguous head-critical prefix, refusing reordered plans."""
    priority = plan.get("priority_tests")
    if not isinstance(priority, list):
        priority = plan.get("merge_only", [])
    remaining = set(tests)
    expected = [name for name in priority if isinstance(name, str) and name in remaining]
    prefix = tests[:len(expected)]
    return len(expected) if prefix == expected else 0


# Checks that block only drift the change reaches; each must carry
# PULP_DIFF_SCOPED where it is registered, or its base re-run is believed.
DIFF_SCOPED_TESTS = ("script-test-inputs-drift", "changed-surface-script-families-drift",
                     "hotspot-edit-guard")
NO_CHECKOUT_FILE = "its command names no checkout file to take from the base"
NOT_COMPARABLE = ("base verdict not comparable (diff-scoped check): its base re-run sees an "
                  "empty diff and passes by construction")


def label_base_failures(build: Path, failed: list[str], base_ref: str) -> dict[str, tuple[bool, str]]:
    """Which failures main already had: test name → (pre-existing, why).

    Only a script-driven test can be judged: its script is re-run from a
    checkout of the base, against the same build, with the source_selftests
    lane's base re-run and verdict. A compiled test's binary comes from this
    pull request's build, so running it "on the base" would compare the pull
    request with itself; it stays a failure. So does a script test that passes
    when re-run here (a flake is not evidence about the base).
    """
    sys.path.insert(0, str(REPO_ROOT / "tools" / "ci"))
    try:
        import source_selftests as lane
    finally:
        sys.path.pop(0)
    out = subprocess.run(["ctest", "--test-dir", str(build), "-N", "--show-only=json-v1"],
                         capture_output=True, text=True, check=True).stdout
    entries = {}
    diff_scoped = set()
    for test in json.loads(out).get("tests", []):
        if test.get("name") in failed and test.get("command"):
            props = {p["name"]: p["value"] for p in test.get("properties", [])}
            if _diff_scoped(props):
                diff_scoped.add(test["name"])
            entries[test["name"]] = lane._entry_from_command(
                test["name"], test["command"], props, REPO_ROOT, build)
    verdicts: dict[str, tuple[bool, str]] = {}
    scripts = []
    for name in failed:
        entry = entries.get(name)
        executable = Path(entry["argv"][0]) if entry else None
        if entry is None:
            verdicts[name] = (False, "not in the ctest inventory")
        elif name in diff_scoped:
            # The base checkout sits at the merge-base, so a check that blocks
            # only on what the change touches sees no change there and passes
            # whatever the base's state; its base run is no evidence either way.
            verdicts[name] = (False, NOT_COMPARABLE)
        elif executable is not None and executable.resolve().is_relative_to(build.resolve()):
            verdicts[name] = (False, "a compiled test; its binary comes from this build")
        elif not any("{repo}" in arg for arg in entry["argv"][1:]):
            verdicts[name] = (False, NO_CHECKOUT_FILE)
        else:
            scripts.append(entry)
    if scripts:
        again = lane.run(scripts, stream=io.StringIO())
        still = [r for r in again if r["returncode"] != 0]
        for r in again:
            if r["returncode"] == 0:
                verdicts[r["name"]] = (False, "passed when re-run here; a flake, not the base")
        if still:
            verdicts.update(lane.rerun_on_base(still, scripts, base_ref))
    return verdicts


def _diff_scoped(props: dict) -> bool:
    return str(props.get("PULP_DIFF_SCOPED", "")).strip().upper() in ("TRUE", "ON", "1")


def diff_scoped_registration_problems(tests: list[dict],
                                      retired: frozenset[str] = frozenset()) -> list[str]:
    """Each known diff-scoped check registered in this configure must carry
    PULP_DIFF_SCOPED. A check this configure does not register is not judged,
    but script-test-inputs-drift registers everywhere, so its absence means
    the inventory was not read. A configure that retires checks by name (the
    in-tree Vellum UI mode) names them in ``retired``; the first diff-scoped
    check it keeps is then the one that must be there."""
    by_name = {t.get("name"): t for t in tests}
    anchors = [name for name in DIFF_SCOPED_TESTS if name not in retired]
    if not anchors:
        return ["every diff-scoped check is retired here, so the inventory cannot be judged"]
    if anchors[0] not in by_name:
        return [f"{anchors[0]} is not registered here; wrong build directory?"]
    problems = []
    for name in DIFF_SCOPED_TESTS:
        test = by_name.get(name)
        if test is None:
            continue
        props = {p["name"]: p["value"] for p in test.get("properties", [])}
        if not _diff_scoped(props):
            problems.append(f"{name} is diff-scoped but does not carry PULP_DIFF_SCOPED TRUE")
    return problems


def resolve_sha(rev: str) -> str:
    """The commit ``rev`` names, or "" when git cannot say."""
    out = subprocess.run(["git", "rev-parse", "--verify", f"{rev}^{{commit}}"],
                         cwd=REPO_ROOT, capture_output=True, text=True, encoding="utf-8",
                         check=False)
    return out.stdout.strip() if out.returncode == 0 else ""


def prior_lists(path: Path, tested_sha: str) -> tuple[list[str], list[str]]:
    """(passed, deferred) from an earlier attempt's summary on ``tested_sha``.

    Only a summary of this schema that tested the same commit counts;
    anything else (unreadable, another commit, no tested commit on either
    side) gives nothing, so the whole selection runs.
    """
    try:
        prior = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return [], []
    if not isinstance(prior, dict) or prior.get("schema") != SCHEMA:
        return [], []
    if not tested_sha or prior.get("tested_sha") != tested_sha:
        return [], []

    def names(key: str) -> list[str]:
        value = prior.get(key)
        return [t for t in value if isinstance(t, str)] if isinstance(value, list) else []

    return names("passed_tests"), names("deferred_tests") + names("merge_only_skipped_tests")


def prior_passed(path: Path, tested_sha: str) -> list[str]:
    """Tests an earlier attempt's summary says passed on ``tested_sha``."""
    return prior_lists(path, tested_sha)[0]


def admission_tests(planned: list[str], passed: list[str], deferred: list[str],
                    names: dict[str, set[str]], priority: list[str] | None = None) -> list[str]:
    """What an admission attempt runs: the plan plus what was deferred, minus what passed.

    The earlier attempt's deferred tests are added back even when this
    attempt's plan lost them (a warm re-run rebuilds less, so the
    rebuilt-executable edge selects less), as long as ctest still knows them.
    """
    done = set(passed)
    out = [t for t in planned if t not in done]
    have = set(out)
    for test in deferred:
        if test not in done and test not in have and (not names or test in names):
            out.append(test)
            have.add(test)
    if priority:
        priority_set = set(priority)
        out = [test for test in priority if test in out] + [
            test for test in out if test not in priority_set]
    return out


def write_summary(path: Path, summary: dict, tested_sha: str, results: dict,
                  deferred: list[str], blocking: list[str]) -> None:
    """The summary plus the lists deferred-tests-admission.yml reads."""
    record = dict(summary)
    record.update({
        "tested_sha": tested_sha,
        "passed_tests": sorted(results["passed"]),
        "failed_tests": sorted(results["failed"]),
        "deferred_tests": deferred,
        "merge_only_skipped_tests": blocking,
    })
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(record, indent=1, sort_keys=True) + "\n", encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--base", default="HEAD^1",
                        help="base revision; on a pull-request merge ref, its first parent")
    parser.add_argument("--head", default="HEAD")
    parser.add_argument("--budget-secs", type=float, default=DEFAULT_BUDGET_SECS)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--chunk", type=int, default=0,
                        help="tests per batch (default: 8 per job)")
    parser.add_argument("--label-exclude", default="")
    parser.add_argument("--junit-dir", type=Path)
    parser.add_argument("--fast-junit", type=Path,
                        help="the same-head pr-fast JUnit report used as execution evidence")
    parser.add_argument("--admission", action="store_true",
                        help="the head is approved: use --admission-budget-secs and run "
                             "what an earlier attempt deferred")
    parser.add_argument("--admission-budget-secs", type=float, default=ADMISSION_BUDGET_SECS)
    parser.add_argument("--prior-summary", type=Path,
                        help="an earlier attempt's --summary-json; with --admission, the "
                             "tests it passed on the same tested commit are not run again")
    parser.add_argument("--summary-json", type=Path,
                        help="write the summary and the test lists here")
    parser.add_argument("--unbuilt-not-checked", action="store_true",
                        help="defer tests with unbuilt declared targets and report failures "
                             "caused by missing build artifacts as NOT CHECKED (local pre-push)")
    parser.add_argument("--configured-only", action="store_true",
                        help="the tree was configured, not built: run only the script tests "
                             "whose declared inputs the diff touches")
    parser.add_argument("--dry-run", action="store_true", help="print the selection only")
    parser.add_argument("--check-diff-scoped", action="store_true",
                        help="only check that the diff-scoped checks carry PULP_DIFF_SCOPED")
    parser.add_argument("--retired-file", type=Path,
                        help="one test name per line that this configure retired instead "
                             "of registering; a retired check is not required to run")
    args = parser.parse_args(argv)
    args.unbuilt_not_checked |= args.configured_only
    where, elsewhere = ("here", "the merge queue") if args.configured_only else ("locally", "CI")

    build = args.build_dir.resolve()
    retired: frozenset[str] = frozenset()
    if args.retired_file:
        try:
            retired = frozenset(line.strip() for line in
                                args.retired_file.read_text(encoding="utf-8").splitlines()
                                if line.strip())
        except OSError as exc:
            print(f"pr-head-affected-tests: cannot read the retired-test list: {exc}",
                  file=sys.stderr)
            return 2
    if args.check_diff_scoped:
        out = subprocess.run(["ctest", "--test-dir", str(build), "-N", "--show-only=json-v1"],
                             capture_output=True, text=True, encoding="utf-8", check=False)
        if out.returncode != 0:
            print(f"pr-head-affected-tests: cannot read the ctest inventory: {out.stderr.strip()}",
                  file=sys.stderr)
            return 2
        problems = diff_scoped_registration_problems(
            json.loads(out.stdout).get("tests", []), retired)
        for problem in problems:
            print(f"pr-head-affected-tests: {problem}", file=sys.stderr)
        if not problems:
            print("pr-head-affected-tests: every registered diff-scoped check carries PULP_DIFF_SCOPED")
        return 1 if problems else 0
    try:
        paths = diff_paths(args.base, args.head)
        changes = changed_lines(args.base, args.head,
                              [p for p in paths if p.startswith("test/")])
        names = inventory_tests(build)
    except (subprocess.CalledProcessError, OSError, json.JSONDecodeError) as exc:
        print(f"pr-head-affected-tests: cannot read the diff or the ctest inventory: {exc}",
              file=sys.stderr)
        return 2
    plan = (select_configured(paths, names) if args.configured_only
            else select(build, paths, names, changes=changes))
    print(f"pr-head-affected-tests: {len(plan['tests'])} extra test(s); mode={plan['mode']} "
          f"({plan['reason']}); rebuilt-binary-tests={plan.get('rebuilt_binaries', 0)}; "
          f"families={plan['families']}", flush=True)
    if plan.get("rebuilt_binaries_ignored"):
        print(f"pr-head-affected-tests: {plan['rebuilt_binaries_ignored']}", flush=True)
    for family in plan.get("empty_required_families", []):
        print(f"::error title=pr-head-affected-tests::{empty_family_message(family)}")
    inputs_error = plan.get("script_inputs_error", "")
    if inputs_error:
        print(f"::error title=pr-head-affected-tests::declared script inputs unreadable, so the "
              f"checks they declare cannot be selected: {annotation_escape(inputs_error)}")
    # A check a path rule selects is a requirement, not a preference: it must
    # be registered here and execute, unless this configure retires it.
    required_inputs = [t for t in plan.get("required_input_tests", []) if t not in retired]
    missing_required = [t for t in required_inputs if t not in names]
    if missing_required:
        print(f"::error title=pr-head-affected-tests::{len(missing_required)} check(s) this diff's "
              f"inputs require are not registered in this build: {', '.join(missing_required)}")
    if args.dry_run:
        print(json.dumps(plan, indent=2))
        return 1 if (plan.get("empty_required_families") or inputs_error
                     or missing_required) else 0
    if plan.get("selection_unknown"):
        # Keep running selections established by declared inputs, registrations,
        # and the build projection. Only the unknown portion is deferred to the
        # merge queue; an unknown script must not discard known coverage.
        print("::warning title=pr-head-affected-tests::selection unknown, deferred to merge queue")

    budget = args.admission_budget_secs if args.admission else args.budget_secs
    tested_sha = resolve_sha(args.head)
    dropped: list[str] = []
    if args.admission and args.prior_summary:
        dropped, earlier_deferred = prior_lists(args.prior_summary, tested_sha)
        if dropped or earlier_deferred:
            plan["tests"] = admission_tests(plan["tests"], dropped, earlier_deferred, names,
                                             plan.get("priority_tests"))
            print(f"pr-head-affected-tests: admission run: {len(plan['tests'])} test(s), "
                  f"including {len(earlier_deferred)} an earlier attempt deferred; "
                  f"{len(dropped)} it passed on {tested_sha[:12]} are not run again", flush=True)

    results = {"passed": [], "failed": [], "skipped": [], "notrun": [],
               "excluded_or_absent": [],
               "seconds": 0.0}
    tests = plan["tests"]
    deferred_targets = {}
    if tests and args.unbuilt_not_checked:
        try:
            deferred_targets = tests_needing_targets(build, tests)
        except (OSError, ValueError, subprocess.CalledProcessError, inventory.InventoryError) as exc:
            print(f"pr-head-affected-tests: cannot read test prerequisites: {exc}", file=sys.stderr)
            return 2
    for test, targets in sorted(deferred_targets.items()):
        print(f"NOT CHECKED {where}: {test} (needs targets {', '.join(sorted(targets))} built; {elsewhere} runs it)",
              flush=True)
    runnable = [test for test in tests if test not in deferred_targets]
    if runnable:
        junit_dir = args.junit_dir or Path(tempfile.mkdtemp(prefix="pr-head-affected-"))
        junit_dir.mkdir(parents=True, exist_ok=True)
        chunk = args.chunk or max(8 * args.jobs, 16)
        critical = priority_count(plan, runnable)
        results = run_budgeted(build, runnable, budget, args.jobs,
                               args.label_exclude, junit_dir, chunk, critical,
                               declared_build_artifacts(build) if args.unbuilt_not_checked
                               else frozenset())
    unbuilt: dict[str, str] = dict(results.get("unbuilt", {}))
    for test, artifact in sorted(unbuilt.items()):
        print(f"pr-head-affected-tests: NOT CHECKED (unbuilt prerequisite): {test} needs "
              f"{artifact}, which this tree has not built; build it or let {elsewhere} run it.")
    pre_existing: list[str] = []
    uncompared: set[str] = set()
    if results["failed"]:
        try:
            verdicts = label_base_failures(build, results["failed"], args.base)
        except (subprocess.CalledProcessError, OSError, json.JSONDecodeError) as exc:
            print(f"pr-head-affected-tests: could not re-run failures on the base ({exc}); "
                  "they stay failures")
            verdicts = {}
        for test in results["failed"]:
            on_base, why = verdicts.get(test, (False, "not re-run on the base"))
            if on_base:
                pre_existing.append(test)
                print(f"::warning title=pr-head-affected-tests::PRE-EXISTING ON BASE: {test} fails "
                      f"on the base too — not caused by this pull request ({why})")
            else:
                print(f"pr-head-affected-tests: {test}: {why}")
                if why == NO_CHECKOUT_FILE:
                    uncompared.add(test)
        results["failed"] = [t for t in results["failed"] if t not in pre_existing]
    # A merge-only check the budget pushed out has not run anywhere yet, so it
    # fails the step. An ordinary affected test is deferred to the merge queue.
    merge_only = set(plan.get("merge_only", []))
    blocking = [t for t in results["skipped"] if t in merge_only]
    # A required family's test that ctest did not run (a label the run
    # excludes, such as one relabelled `slow`) leaves the edit it guards
    # unchecked just as a budget skip would.
    required = set(plan.get("required_family_tests", []))
    excluded_required = [t for t in results["excluded_or_absent"] if t in required]
    deferred = [t for t in results["skipped"] if t not in merge_only]
    # A required check is satisfied only by a result from this run, a same-head
    # fast-tier JUnit report, or an earlier attempt passed on this commit.
    executed = (set(results["passed"]) | set(results["failed"]) | set(pre_existing)
                | set(dropped) | set(blocking))
    executed |= fast_lane_executed(build, set(required_inputs), args.fast_junit)
    # The local diagnostics already account for these required tests.
    unexecuted_required = [t for t in required_inputs
                           if t in names and t not in executed and t not in unbuilt
                           and t not in deferred_targets]
    summary = {
        "schema": SCHEMA, "mode": plan["mode"], "reason": plan["reason"],
        "changed_files": plan["changed"], "families": plan["families"],
        "selected": len(plan["tests"]), "passed": len(results["passed"]),
        "failed": len(results["failed"]), "pre_existing_on_base": len(pre_existing),
        "unbuilt_not_checked": len(unbuilt) + len(deferred_targets),
        "skipped_for_budget": len(results["skipped"]),
        "merge_only_skipped_for_budget": len(blocking),
        "deferred_to_merge_queue": len(deferred),
        "notrun": len(results["notrun"]),
        "excluded_or_absent": len(results["excluded_or_absent"]),
        "required_family_excluded": len(excluded_required),
        "empty_required_families": plan.get("empty_required_families", []),
        "required_input_missing": missing_required,
        "required_input_not_executed": unexecuted_required,
        "script_inputs_error": inputs_error,
        "minutes": round(results["seconds"] / 60, 2), "budget_minutes": budget / 60,
        "admission": bool(args.admission), "prior_passed_not_rerun": len(dropped),
    }
    print(f"::notice title=pr-head-affected-tests::{json.dumps(summary, sort_keys=True)}")
    if args.summary_json:
        write_summary(args.summary_json, summary, tested_sha, results, deferred, blocking)
    if blocking:
        shown = ", ".join(blocking[:40])
        more = len(blocking) - 40
        print(f"pr-head-affected-tests: SKIPPED, NOT RUN (budget spent before these merge-only "
              f"checks ran; this diff changes their inputs and nothing else runs them before "
              f"the merge group, so this step fails): {shown}"
              f"{f' and {more} more' if more > 0 else ''}")
        print(f"::error title=pr-head-affected-tests::{len(blocking)} merge-only check(s) the "
              f"diff selected were skipped for budget: {', '.join(blocking[:10])}")
    if excluded_required:
        print(f"::error title=pr-head-affected-tests::{len(excluded_required)} test(s) a required "
              f"path family selected did not run (excluded by label or absent): "
              f"{', '.join(excluded_required[:10])}")
    if unexecuted_required:
        print(f"::error title=pr-head-affected-tests::{len(unexecuted_required)} check(s) this "
              f"diff's inputs require did not execute (excluded, self-skipped or absent from the "
              f"results): {', '.join(unexecuted_required)}")
    if deferred:
        shown = ", ".join(deferred[:40])
        more = len(deferred) - 40
        print(f"pr-head-affected-tests: DEFERRED TO MERGE QUEUE (budget spent; ordinary affected "
              f"tests): {shown}{f' and {more} more' if more > 0 else ''}")
        print(f"::warning title=pr-head-affected-tests::{len(deferred)} affected test(s) deferred "
              f"to merge queue (budget spent): {', '.join(deferred[:10])}")
    if args.configured_only:
        write_left_out(deferred, sorted({*deferred_targets, *unbuilt}))
    if results["notrun"]:
        shown = ", ".join(results["notrun"][:40])
        more = len(results["notrun"]) - 40
        print(f"pr-head-affected-tests: NOTRUN (self-skipped by ctest; not a budget omission): "
              f"{shown}{f' and {more} more' if more > 0 else ''}")
    for test in results["failed"]:
        evidence = results.get("failure_evidence", {}).get(test, "ctest reported a failure without detail")
        reproduce = f"ctest --test-dir {build} -R '^{re.escape(test)}$' --output-on-failure -C Release"
        message = (f"test={test}; evidence={annotation_escape(evidence)}; cause_class=CTEST_FAILURE; "
                   f"reproduce=`{reproduce}`; safe_to_auto_apply=no; "
                   f"verify=`{reproduce}` passes")
        if test in uncompared:
            message = f"{test} may already fail on main; check main first. {message}"
        print(f"::error title=pr-head-affected-tests::{message}")
    if (results["failed"] or blocking or excluded_required
            or plan.get("empty_required_families") or inputs_error
            or missing_required or unexecuted_required):
        return 1
    # Nothing failed, but a test could not run: not a pass, and not a failure.
    return NOT_CHECKED if unbuilt and not args.configured_only else 0


if __name__ == "__main__":
    raise SystemExit(main())
