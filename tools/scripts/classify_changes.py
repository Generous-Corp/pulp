#!/usr/bin/env python3
"""Classify a PR's changed files to decide whether a native build is required.

Single source of truth for the `classify` gate in
`.github/workflows/build.yml`. Pure function: a list of changed file
paths -> `native_build_required` (bool). When false, the build.yml
`build` matrix (Linux + Windows + macOS Skia/Dawn compile) and the
`windows-msvc-release-gate` job are skipped at the job level — they
never get allocated a runner.

FAIL-CLOSED CONTRACT
--------------------
Skipping the native build is the optimization; running it is the safe
default. Any uncertainty, error, or empty input -> `native_build_required
= True`. A misclassification that wrongly *skips* a build lets a real
regression merge — so the skip-safe set is a deliberately small,
conservative allowlist. The native build is required UNLESS *every*
changed file is provably irrelevant to the C++/Swift build.

WHAT IS SKIP-SAFE
-----------------
- Any `*.md` file, anywhere (README, CHANGELOG, CONTRIBUTING, SKILL.md, ...).
- Files under `docs/`, `planning/`, `.githooks/`, `.shipyard/`,
  `.shipyard.local/` — none are CMake/build inputs.
- A short exact-name list (`.gitignore`, `.gitattributes`, `CODEOWNERS`,
  and the `planning` submodule gitlink).

IMPACT CLASS
------------
`impact_class()` names what a change touches, so jobs other than the native
build can scale with it: `docs-only`, `ci-only`, or `code:<surfaces>` (the
sorted top-level directories of the non-docs files; `code:unknown` when the
diff could not be read). `docs-only` is a strict subset of "native build not
required": every file is Markdown, under `docs/`, or the `planning` gitlink, no
file is a FORCE_BUILD_PREFIXES input, and the installed-SDK capability proof is
not selected. Consumers:
  - `codeql-advanced.yml` skips docs-only pull requests through
    `paths-ignore` (DOCS_PATHS_IGNORE; test_classify_changes.py proves every
    docs-only diff is skipped and nothing outside those paths is);
  - `tools/ci/source_selftests.py run --impact-scope` and
    `tools/ci/drift_fast.py scope` run, for a docs-only diff, only the checks
    that can read a changed file. Every other class runs everything.
Only pull requests scope: a merge group lands every entry queued ahead of it
(resolve_classify_base.py), and main pushes and the nightly run everything.

EVERYTHING ELSE forces the native build — including `core/**`,
`apple/**`, `examples/**`, `test/**`, every `CMakeLists.txt`,
`tools/cmake/**`, `.github/workflows/**` (a `build.yml` change MUST get
a real run to validate itself), `tools/scripts/**` (some are
build-coupled), `*.toml`/`*.json` config, this classifier itself, and two deny-list
exceptions that override the `.md`/`docs/` skip-safe rules:
`docs/migrations/*.md` (globbed with CONFIGURE_DEPENDS into the
generated `migration_index.cpp` by `tools/cli/CMakeLists.txt`) and
`docs/status/consumption-profiles.*` (the published consumption census
and its schema, whose only gates — `consumption-census-drift` and its
siblings — live inside a configured build tree).
That is intentional: the conservative allowlist IS the fail-closed
mechanism — anything we did not explicitly reason about runs the build.

OPT-IN WIDENING
---------------
`--wide-non-native` (passed by build.yml only when the repository variable
`PULP_CLASSIFY_WIDE_NON_NATIVE` is `1`) additionally admits tooling files that
no test left on the native gate can observe; see wide_non_native.py. Without
the flag this module never imports it and its output is unchanged.

Modes:
  --mode=diff --base <ref>   diff `<ref>...HEAD` for the changed-file set
  --mode=diff --comparison=trees --base <ref>
                             diff the exact `<ref>` and `HEAD` trees without
                             requiring their intervening history
  --mode=files <path> ...    classify an explicit file list (tests + CI)

Output:
  Writes `native_build_required=true|false` to $GITHUB_OUTPUT when set
  (GitHub Actions job output), and always prints a human-readable
  summary to stderr. `--json` prints a JSON object to stdout instead.

Exit code is always 0 unless invoked incorrectly (exit 2) — the
classification is data, not a pass/fail signal.
"""
from __future__ import annotations

import argparse
import fnmatch
import json
import os
import subprocess
import sys
import tomllib
from pathlib import Path


# build.yml runs a copy of this file from a bare mktemp path, which on Linux
# (/tmp/tmp.X) has only two directories above it.
_SELF = Path(__file__).resolve()
REPO_ROOT = _SELF.parents[min(2, len(_SELF.parents) - 1)]
CHANGED_SURFACE_CONFIG = REPO_ROOT / ".shipyard" / "config.toml"

# Prefixes whose files never feed the C++/Swift build.
SKIP_SAFE_PREFIXES = (
    "docs/",
    "planning/",
    ".githooks/",
    ".shipyard/",
    ".shipyard.local/",
)

# Exact paths that never feed the build.
SKIP_SAFE_EXACT = {
    ".gitignore",
    ".gitattributes",
    "CODEOWNERS",
    # Pure-Python regression coverage for the skip-safe .githooks supervisor.
    # Keep this exact: neighboring tools/scripts files can affect native builds.
    "tools/scripts/test_prepush_gate_supervisor.py",
    # The private planning submodule's gitlink. The `planning/` prefix already
    # covers its contents; a pointer bump changes no build input either, and
    # the planning-gitlink guard on the required version/skill-sync context
    # still checks it.
    "planning",
}

# Paths that LOOK skip-safe (e.g. a `.md` file under `docs/`) but are in
# fact native build inputs. Checked FIRST so they override every
# skip-safe rule below.
#
# `docs/migrations/*.md` is globbed with CONFIGURE_DEPENDS by
# tools/cli/CMakeLists.txt and compiled into pulp-cli as
# `migration_index.cpp` — editing one genuinely changes compiled C++.
#
# `docs/status/consumption-profiles.*` is the published consumption census and
# its schema. Neither is compiled, but both are the SUBJECT of gates that exist
# only inside a configured build tree: `consumption-census-drift` regenerates
# the census from the tree's own target graph and compares, and
# `consumption-census-schema` / `-negative-contract` read the same pair. The
# census records counts nothing else in the repo can confirm, so a census-only
# change that classifies skip-safe is a claim about the build graph that
# nothing ever checks — it reaches main unmeasured and then fails every later
# merge group, whose batches did not touch it. The prefix deliberately stops at
# the filename stem so the document, its schema, and any future sibling are all
# covered by one entry; tools/scripts/test_classify_changes.py re-derives the
# pair from consumption_census.py, so a rename fails that test rather than
# silently reopening the hole.
#
# `docs/status/examples-manifest.json` is read at configure time by
# examples/vellum_mode.cmake to pick the examples a tree with the UI from
# Vellum in tree adds, so a manifest-only change changes what that tree
# builds.
FORCE_BUILD_PREFIXES = (
    "docs/migrations/",
    "docs/status/consumption-profiles.",
    "docs/status/examples-manifest.json",
)

# The installed-SDK capability proof installs Pulp, then compiles and runs one
# independent consumer per exported capability/binding. It measured about 12
# minutes on a warm Apple runner, so it is selected only when one of its source
# contracts changes.
# Unknown diff state remains fail-closed in main().
AGENT_CAPABILITY_INSTALLED_SDK_PATTERNS = (
    ".agents/skills/agent-capabilities/**",
    "CMakeLists.txt",
    "*.cmake",
    "*.cmake.in",
    "**/CMakeLists.txt",
    "**/*.cmake",
    "**/*.cmake.in",
    "docs/status/agent-capabilit*.json",
    "test/test_agent_capability_compile.cpp",
    "test/cmake/quality_tests.cmake",
    "tools/agent-capabilities/**",
    "tools/cmake/PulpInstallRules.cmake",
    "tools/dsp_vocabulary.py",
    "tools/scripts/agent_capability*.py",
    "tools/scripts/test_agent_capability*.py",
)


def is_skip_safe(path: str) -> bool:
    """True if this single file provably does not affect the native build."""
    if not path:
        return False
    # Deny-list wins over every skip-safe rule: some docs feed codegen.
    if any(path.startswith(prefix) for prefix in FORCE_BUILD_PREFIXES):
        return False
    # Markdown anywhere — docs, never compiled, never embedded.
    if path.endswith(".md"):
        return True
    if path in SKIP_SAFE_EXACT:
        return True
    return any(path.startswith(prefix) for prefix in SKIP_SAFE_PREFIXES)


def native_build_required(files: list[str]) -> bool:
    """Fail-closed: native build required unless EVERY file is skip-safe.

    Empty input -> True (we could not determine the diff; build to be safe).
    """
    if not files:
        return True
    return not all(is_skip_safe(f) for f in files)


# The impact classes. DOCS_ONLY is the docs fast path; CI_ONLY is reported but
# not yet used to scope anything.
DOCS_ONLY = "docs-only"
CI_ONLY = "ci-only"
CODE_PREFIX = "code:"
CI_ONLY_PREFIXES = (".github/", ".githooks/", ".shipyard/", ".shipyard.local/")

# GitHub `paths-ignore` patterns for a non-required workflow that has nothing
# to do for documentation (CodeQL). A workflow using them is skipped when every
# changed file matches one, which every docs-only diff does. They are wider than
# DOCS_ONLY: the FORCE_BUILD_PREFIXES documents and the capability JSON feed
# the native build but are not source CodeQL analyzes. Only a workflow that is
# NOT a required status check may use them: a required check that never
# reports holds the pull request on "Expected".
DOCS_PATHS_IGNORE = ("**.md", "docs/**", "planning")


def is_docs_only_path(path: str) -> bool:
    """True if this file is documentation that feeds no build input."""
    if not path or any(path.startswith(prefix) for prefix in FORCE_BUILD_PREFIXES):
        return False
    return (
        path.endswith(".md")
        or path.startswith(("docs/", "planning/"))
        or path == "planning"
    )


def impact_class(files: list[str] | None) -> str:
    """Name what a change touches: DOCS_ONLY, CI_ONLY or ``code:<surfaces>``.

    Fail-closed: an unreadable (None) or empty diff is ``code:unknown``, which
    every consumer treats as "run everything".
    """
    if not files:
        return CODE_PREFIX + "unknown"
    if all(is_docs_only_path(f) for f in files):
        if agent_capability_installed_sdk_required(files):
            return CODE_PREFIX + "docs"
        return DOCS_ONLY
    rest = [f for f in files if not is_docs_only_path(f)]
    if all(f.startswith(CI_ONLY_PREFIXES) for f in rest):
        return CI_ONLY
    surfaces = sorted({f.split("/", 1)[0] if "/" in f else "root" for f in rest})
    return CODE_PREFIX + ",".join(surfaces)


def agent_capability_installed_sdk_required(files: list[str]) -> bool:
    """Select the expensive installed capability proof for affected diffs."""
    return any(
        fnmatch.fnmatchcase(path, pattern)
        for path in files
        for pattern in AGENT_CAPABILITY_INSTALLED_SDK_PATTERNS
    )


# Paths that the iOS compile gate reads even though they sit under a prefix
# `ios_compile_skip_safe_paths` authorizes. Checked before that allowlist, so a
# match always runs the gate. The gate configures with PULP_BUILD_TESTS=OFF, so
# most of test/ and docs/ never reaches it; these are the exceptions:
#   - the gate's own scripts, which build.yml executes;
#   - sources core/midi compiles into the iOS CoreMIDI contract and harness;
#   - every test/ and docs/ path a non-test CMake file the iOS configure
#     reaches names (examples, bindings, install rules, gpu_health), because
#     the GPU leg configures with examples ON and a missing or renamed file
#     fails configure. The desktop CLI (tools/cli, tools/cli/gpu_probe) is
#     added only for non-iOS builds, so its references are out of scope.
# test_classify_changes.py re-derives the last group from the live CMake tree,
# so a new reference that is not listed here fails that test.
IOS_COMPILE_REQUIRED_PATTERNS = (
    # The gate's own scripts.
    "test/cmake/test_ios_*",
    # Compiled into the iOS CoreMIDI contract and Simulator harness.
    "test/ios/**",
    "test/test_coremidi_shared_client.cpp",
    # Named by non-test CMake the iOS configure reaches.
    "test/design_ab_forward_test.sh",
    "test/harness/**",
    "test/support/**",
    "test/native_components/**",
    "test/fixtures/**",
    "test/*_bundle_lifecycle.cpp",
    "test/gpu_health_scene3d_acceptance.cpp",
    "test/test_gpu_health_*.cpp",
    "test/test_python_bindings*",
    "test/test_pulp_vellum_param_bridge.cpp",
    "test/test_pulp_vellum_audio.cpp",
    "test/test_pulp_vellum_editor.cpp",
    "test/test_editor_open_first_frame_ab_macos.mm",
    "test/test_editor_view_fills_host.mm",
    "test/test_pulp_vellum_about_notices.cpp",
    "test/test_aax_editor.cpp",
    "test/test_au_v2_contract_view.mm",
    "test/test_au_v3_contract_view.mm",
    "test/test_standalone_contract_editor.mm",
    "test/test_editor_formats_x11.cpp",
    "test/cmake/au_v2_vellum_view_tests.cmake",
    "test/test_control_phase15_aggregate_e2e.cpp",
    "test/mac_objc_coload_probe.cpp",
    "test/cmake/plugin_lab_clap_roundtrip.cmake",
    "test/cmake/check_bundle_build_info.cmake",
    "test/cmake/test_icu_beside_executable.cmake",
    "test/cmake/check_plugin_module_dead_strip.cmake",
    "test/cmake/check_plugin_module_editor_stack.cmake",
    "test/cmake/check_plugin_module_no_script_runtime.cmake",
    "test/cmake/check_plugin_module_no_unresolved.cmake",
    "test/cmake/x9_hosted_format_receipt.cmake",
    # examples/vellum_mode.cmake reads it to pick the examples a tree with the
    # UI from Vellum in tree adds.
    "docs/status/examples-manifest.json",
    # The isolated CLAP consumer and its worker/protocol tests are compiled
    # by the hosted-worker CMake registration reached by the iOS configure.
    "test/cmake/test_g9_isolated_clap_sdk_consumer.cmake",
    "test/cmake/render_gpu_neutral_sources_tests.cmake",
    "test/test_isolated_clap_protocol.cpp",
    "test/test_isolated_clap_launch_budget.cpp",
    "test/test_isolated_clap_worker.cpp",
    "test/test_isolated_clap_worker_windows.cpp",
    # The release-pair Python harness is named by the non-test CMake
    # registration and must keep the iOS compile gate selected with it.
    "test/test_audio_release_pair.py",
    "test/cmake/pulp_state_link_closure.cmake.in",
    "docs/contracts/**",
    "docs/status/*.schema.json",
    "docs/status/gpu-recipes.yaml",
    "docs/status/agent-capabilities.json",
    "docs/status/authority-navigation.json",
    "docs/status/dsp-capabilities.json",
    "docs/status/forge-catalog.json",
    "docs/guides/intel-support.md",
)


# Surfaces only the iOS compile gate builds. The macOS gate compiles every
# shared source (core/**, the AUv3 adapter, public headers) for macOS, so a
# break there fails the macOS build as well and the per-PR iOS gate adds
# nothing for it; over 14 days its 1,374 per-PR runs caught no break the macOS
# build would have missed. The gate stays required only for what the macOS
# build never compiles or never reads, and runs in full nightly on main and on
# every release tag.
IOS_SURFACE_PATTERNS = (
    # Apple app, extension and template sources.
    "apple/**",
    "examples/ios-*",
    "examples/ios-*/**",
    "templates/ios-*/**",
    "tools/templates/auv3/**",
    # iOS platform sources by path convention.
    "*/platform/ios/**",
    "*/ios/*",
    "*_ios.*",
    "*_ios_*",
    "*/ios_*",
    # CMake: iOS configure branches (`if(IOS)`, PULP_IOS, the toolchain and
    # the AUv3 packaging module) live in shared CMake files.
    "CMakeLists.txt",
    "cmake/**",
    "tools/cmake/**",
    # Dependency pins and bootstrap that feed the iOS configure, and the
    # simulator Skia slice the GPU leg fetches.
    "setup.sh",
    "tools/deps/**",
    ".gitmodules",
    "tools/scripts/fetch_skia_for_release.py",
    # The gate itself: where it runs, the rule that selects it, and its
    # reviewed skip allowlist.
    ".github/workflows/build.yml",
    ".github/workflows/ios-*.yml",
    "tools/ci/ios_gate_digest.py",
    "tools/scripts/classify_changes.py",
    "tools/scripts/test_ios_compile_gate_legs.py",
    ".shipyard/config.toml",
)

# A source that branches on an iOS target contains code the macOS build
# preprocesses away, so its content decides, not its path.
IOS_SOURCE_MARKERS = (
    "TARGET_OS_IPHONE",
    "TARGET_OS_IOS",
    "TARGET_OS_SIMULATOR",
    "PULP_IOS",
    "UIKit",
)
IOS_MARKER_SUFFIXES = (".c", ".cc", ".cpp", ".h", ".hpp", ".m", ".mm", ".swift",
                       ".cmake", ".in")


def _is_cmake(path: str) -> bool:
    name = path.rsplit("/", 1)[-1]
    return name == "CMakeLists.txt" or name.endswith((".cmake", ".cmake.in"))


def _carries_ios_markers(path: str, root: Path) -> bool:
    """True when the source branches on iOS, or cannot be read (fail closed)."""
    if not path.endswith(IOS_MARKER_SUFFIXES):
        return False
    try:
        text = (root / path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        # Deleted or unreadable: the macOS build cannot vouch for it.
        return True
    return any(marker in text for marker in IOS_SOURCE_MARKERS)


def ios_surface(path: str, root: Path = REPO_ROOT) -> bool:
    """Does this path reach code or configuration only the iOS gate builds?"""
    if _matches(path, list(IOS_COMPILE_REQUIRED_PATTERNS)):
        return True
    if _matches(path, list(IOS_SURFACE_PATTERNS)):
        return True
    # Non-test CMake reaches the iOS configure; test/ CMake does not (the gate
    # configures PULP_BUILD_TESTS=OFF) except the top-level test manifest.
    if _is_cmake(path) and (not path.startswith("test/") or path == "test/CMakeLists.txt"):
        return True
    return _carries_ios_markers(path, root)


def _matches(path: str, patterns: list[str]) -> bool:
    return any(fnmatch.fnmatchcase(path, pattern) for pattern in patterns)


def _mobile_skip_authorized(policy: dict, path: str) -> bool:
    """Accept only paths with independent, explicit mobile-skip review.

    Changed-surface ``families`` authorize bounded macOS tests, not omission
    of a mobile compile. Keeping a separate allowlist prevents a future family
    expansion from silently acquiring this second authorization meaning.
    """
    if path == ".shipyard/config.toml" or _matches(path, policy["policy_paths"]):
        return False
    if _matches(path, policy["full_required_paths"]):
        return False
    # Test-topology paths (test/cmake manifests, tools/scripts/test_*.py)
    # change which ctests exist, not what the iOS gate compiles: that gate
    # configures with PULP_BUILD_TESTS=OFF. The ones it does read are denied
    # here explicitly rather than through the topology list.
    if _matches(path, list(IOS_COMPILE_REQUIRED_PATTERNS)):
        return False
    return _matches(path, policy["ios_compile_skip_safe_paths"])


def ios_compile_required(
    files: list[str], *, config_path: Path = CHANGED_SURFACE_CONFIG,
    root: Path = REPO_ROOT,
) -> bool:
    """Run the per-PR iOS gate only when a path reaches an iOS-only surface.

    Fails closed on an empty diff or an unreadable policy. A path with
    reviewed non-mobile authorization never runs it; any other path runs it
    when `ios_surface` says only the iOS gate would build it.
    """
    if not files:
        return True
    try:
        with config_path.open("rb") as config_file:
            policy = tomllib.load(config_file)["targets"]["mac"][
                "changed_surface_selection"
            ]
        return any(
            not _mobile_skip_authorized(policy, path) and ios_surface(path, root)
            for path in files
        )
    except (OSError, KeyError, TypeError, tomllib.TOMLDecodeError):
        return True


def _wide_decisions(files: list[str]) -> dict:
    """Per-file wide-non-native decisions; any failure keeps every file native."""
    try:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import wide_non_native

        decisions = wide_non_native.classify(files)
        if set(decisions) != set(files):
            raise ValueError("wide-non-native returned an incomplete decision set")
        return decisions
    except Exception as exc:  # noqa: BLE001 - fail closed on any error
        sys.stderr.write(f"[classify] wide-non-native unavailable: {exc}\n")

        class _Kept:
            admitted = False
            reason = "wide-non-native unavailable"

        return {f: _Kept() for f in files}


def _changed_files_from_diff(
    base: str, *, comparison: str = "merge-base"
) -> list[str] | None:
    """Return changed files for the requested exact comparison.

    ``merge-base`` preserves the historical local-caller contract. ``trees``
    compares the two exact commit trees and is appropriate when CI already
    received an immutable event-pinned base SHA. It lets a shallow checkout
    remain shallow instead of downloading the repository's full history merely
    to rediscover a base GitHub already supplied.
    """
    # `--no-renames`: with rename detection on, a rename such as
    # `core/x.cpp -> docs/x.md` collapses to only the new path and would
    # wrongly classify skip-safe. Disabling it reports the rename as a
    # delete of the old path + an add of the new — so `core/x.cpp`
    # surfaces and forces the native build (fail-closed).
    separator = "..." if comparison == "merge-base" else ".."
    proc = subprocess.run(
        ["git", "diff", "--no-renames", "--name-only", f"{base}{separator}HEAD"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        sys.stderr.write(
            f"[classify] git diff failed (exit {proc.returncode}): "
            f"{(proc.stderr or '').strip()[:200]}\n"
        )
        return None
    return [line.strip() for line in proc.stdout.splitlines() if line.strip()]


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--mode", choices=("diff", "files"), default="diff")
    parser.add_argument(
        "--base",
        default="origin/main",
        help="for --mode=diff, the base ref (default origin/main)",
    )
    parser.add_argument(
        "--comparison",
        choices=("merge-base", "trees"),
        default="merge-base",
        help="for --mode=diff, compare from a merge base or two exact trees",
    )
    parser.add_argument(
        "--json", action="store_true", help="print a JSON object to stdout"
    )
    parser.add_argument(
        "--wide-non-native",
        action="store_true",
        help=(
            "also admit tooling files that no test left on the native gate "
            "can observe (tools/scripts/wide_non_native.py); build.yml passes "
            "it only when PULP_CLASSIFY_WIDE_NON_NATIVE=1"
        ),
    )
    parser.add_argument("files", nargs="*", help="for --mode=files, the file list")
    args = parser.parse_args(argv)

    if args.mode == "files":
        files: list[str] | None = args.files
    else:
        files = _changed_files_from_diff(args.base, comparison=args.comparison)

    # Fail-closed: a None (git error) is treated as "unknown" -> build.
    resolved_files = files or []
    change_class = impact_class(files)
    mobile_required = ios_compile_required(resolved_files)
    capability_installed_required = (
        True
        if files is None or not resolved_files
        else agent_capability_installed_sdk_required(resolved_files)
    )
    if files is None:
        required = True
        files = []
        reason = "git diff failed — defaulting to native build (fail-closed)"
    elif not files:
        required = True
        reason = "no changed files resolved — defaulting to native build (fail-closed)"
    else:
        # The installed-SDK proof lives in the native build job.  Any path
        # selecting that proof must therefore allocate the job even when the
        # path would otherwise be skip-safe documentation.
        required = native_build_required(files) or capability_installed_required
        non_safe = [f for f in files if not is_skip_safe(f)]
        widened: list[str] = []
        if (
            args.wide_non_native
            and required
            and not capability_installed_required
            and non_safe
        ):
            wide_decisions = _wide_decisions(non_safe)
            if all(d.admitted for d in wide_decisions.values()):
                required = False
                widened = sorted(wide_decisions)
            else:
                non_safe = [f for f in non_safe if not wide_decisions[f].admitted]
                for path in non_safe[:8]:
                    sys.stderr.write(
                        f"[classify] wide-non-native keeps {path}: "
                        f"{wide_decisions[path].reason}\n"
                    )
        if required:
            if non_safe:
                shown = ", ".join(non_safe[:8])
                extra = f" (+{len(non_safe) - 8} more)" if len(non_safe) > 8 else ""
                reason = f"native build inputs changed: {shown}{extra}"
            else:
                reason = "installed-SDK capability proof selected"
        elif widened:
            reason = (
                f"all {len(files)} changed file(s) are skip-safe; "
                f"{len(widened)} tooling file(s) are observed only by checks on "
                "the required hosted context (wide-non-native)"
            )
        else:
            reason = f"all {len(files)} changed file(s) are skip-safe (docs/config only)"

    sys.stderr.write(
        f"[classify] native_build_required={str(required).lower()} — {reason}\n"
    )
    sys.stderr.write(f"[classify] impact_class={change_class}\n")

    github_output = os.environ.get("GITHUB_OUTPUT")
    if github_output:
        with open(github_output, "a", encoding="utf-8") as fh:
            fh.write(f"native_build_required={str(required).lower()}\n")
            fh.write(f"impact_class={change_class}\n")
            fh.write(f"ios_compile_required={str(mobile_required).lower()}\n")
            fh.write(
                "agent_capability_installed_sdk_required="
                f"{str(capability_installed_required).lower()}\n"
            )

    if args.json:
        print(
            json.dumps(
                {
                    "native_build_required": required,
                    "impact_class": change_class,
                    "ios_compile_required": mobile_required,
                    "agent_capability_installed_sdk_required": (
                        capability_installed_required
                    ),
                    "changed_file_count": len(files),
                    "reason": reason,
                }
            )
        )

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
