#!/usr/bin/env bash
# local_diff_cover.sh — local mirror of the CI diff-cover gate.
#
# Catches the same `Diff coverage required` failure CI catches, but
# locally before push. Saves the ~20-min CI roundtrip on coverage-only
# failures.
#
# Single source of truth for threshold + filters lives in
# tools/scripts/coverage_config.json. Both this script and
# .github/workflows/coverage.yml read from there, so editing the JSON
# in one place keeps CI + local + the pre-push hook in lockstep.
#
# Required deps (lazy-prompts if missing):
#   pip install --user 'diff-cover>=9' gcovr jq-not-needed-on-macos
#   (jq is only needed if your shell can't parse JSON via python3,
#    which it always can — see read_config_value below.)
#
# Usage:
#   tools/scripts/local_diff_cover.sh                      # targets the diff reaches (default)
#   PULP_DIFF_COVER_SELECT=all tools/scripts/local_diff_cover.sh   # whole tree (slow)
#   tools/scripts/local_diff_cover.sh pulp-test-state      # targeted (fast)
#   PULP_DIFF_COVER_CTEST_REGEX='State|WidgetBridge' tools/scripts/local_diff_cover.sh pulp-test-state
#   PULP_SKIP_DIFF_COVER=1 tools/scripts/local_diff_cover.sh   # bypass
#   PULP_DIFF_COVER_HTML_REPORT=/path/report.html tools/scripts/local_diff_cover.sh
#   PULP_DIFF_COVER_MIN_FREE_GIB=5 tools/scripts/local_diff_cover.sh  # 0 disables
#
# Exit codes:
#   0 — diff coverage at or above threshold (or skipped)
#   1 — diff coverage below threshold, or a hard error during the run
#   2 — missing required dependency, or evidence invalidated by a worktree
#       change during the run (both require an explicit rerun/remediation)
#   3 — not enough free disk space to run the coverage build (nothing built)
#   4 — skipped, NOT passed: PULP_DIFF_COVER_SKIP_WHEN_STARVED=1 (the pre-push
#       hook sets it) and the host governor would grant this build no more than
#       PULP_DIFF_COVER_STARVED_MAX_JOBS (default 2) jobs; or tartci's profile
#       marks this a gate host (gate_host_policy.sh); nothing built
#  10 — preflight-only mode found potentially coverable lines (caller should run)
#
# Design (mirrors CI):
#   1. Read threshold + filters from coverage_config.json.
#   2. If PULP_SKIP_DIFF_COVER=1 → exit 0 with a clear message.
#   2b. Refuse to start when the coverage build volume is nearly full, before
#      any configure or compile — a full disk otherwise surfaces minutes later
#      as a coverage gate failure that never mentions disk.
#   3. Configure build-cov/ separately from build/ to avoid churning
#      the user's main CMake cache (Coverage requires Clang +
#      PULP_ENABLE_COVERAGE=ON which conflicts with the default debug
#      build's settings).
#   4. Build user-supplied targets; with none given, build the targets the
#      diff reaches (tools/scripts/diff_cover_targets.py over the CMake File
#      API codemodel), or `all` when that mapping is ambiguous.
#   5. Run the test binaries (ctest) under LLVM_PROFILE_FILE — only the tests
#      whose command runs a built target when the build was narrowed.
#   6. Convert llvm-cov export → Cobertura XML using the same
#      lcov_cobertura.py path scripts/run_coverage.sh uses.
#   7. Run diff-cover with --fail-under from the JSON.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
CONFIG_JSON="${REPO_ROOT}/tools/scripts/coverage_config.json"
BUILD_DIR="${REPO_ROOT}/build-cov"
BUILD_COV_LOCK="${BUILD_DIR}.lock"
BUILD_ID_FILE="${BUILD_DIR}/.pulp-diff-cover-build-id"
COVERAGE_BUILD_IDENTITY_START=""
GOVERNED_BUILD="${REPO_ROOT}/tools/ci/governed-build.sh"

# shellcheck source=../../scripts/coverage_ctest_policy.sh
source "${REPO_ROOT}/scripts/coverage_ctest_policy.sh"

# Diff coverage is a local pre-push mirror of the required PR gate, not the
# full/nightly test lane. Source the same CTest policy as run_coverage.sh so
# local and SSH hooks cannot spend tens of minutes in an unrelated slow
# platform smoke or validator. Full/nightly/main CI invoke CTest separately.
DIFF_COVER_CTEST_LABEL_EXCLUDE="${PULP_DIFF_COVER_CTEST_LABEL_EXCLUDE:-${PULP_COVERAGE_CTEST_LABEL_EXCLUDE}}"
DIFF_COVER_CTEST_NAME_EXCLUDE="${PULP_DIFF_COVER_CTEST_NAME_EXCLUDE:-${PULP_COVERAGE_CTEST_NAME_EXCLUDE}}"
DIFF_COVER_TEST_JOBS="${PULP_DIFF_COVER_TEST_JOBS:-${PULP_COVERAGE_TEST_JOBS:-8}}"
DIFF_COVER_PER_TEST_TIMEOUT="${PULP_DIFF_COVER_CTEST_TIMEOUT:-${PULP_COVERAGE_CTEST_TIMEOUT:-600}}"
if ! [[ "${DIFF_COVER_TEST_JOBS}" =~ ^[1-9][0-9]*$ ]]; then
    echo "[local_diff_cover] invalid PULP_DIFF_COVER_TEST_JOBS: '${DIFF_COVER_TEST_JOBS}'" >&2
    return 2 2>/dev/null || exit 2
fi
if [[ "${DIFF_COVER_TEST_JOBS}" -gt 8 ]]; then DIFF_COVER_TEST_JOBS=8; fi

run_coverage_ctest() {
    local build_dir="$1"
    local test_regex="${2:-}"
    local tests_file="${3:-}"
    local test_jobs="$DIFF_COVER_TEST_JOBS" leased_jobs
    if [ -n "${PULP_GATE_LEASE_ID:-}" ]; then
        leased_jobs="$(pulp_gate_host_lease_jobs)" || return 75
        [ "$test_jobs" -le "$leased_jobs" ] || test_jobs="$leased_jobs"
    fi
    # Match scripts/run_coverage.sh and the primary CI lanes: enough parallelism
    # to avoid launching nearly 19k discovered Catch2 cases serially, without
    # oversubscribing memory on M1/M3 or SSH/self-hosted builders.
    local args=(
        --test-dir "${build_dir}"
        --output-on-failure
        --label-exclude "${DIFF_COVER_CTEST_LABEL_EXCLUDE}"
        --exclude-regex "${DIFF_COVER_CTEST_NAME_EXCLUDE}"
        --parallel "$test_jobs"
        --timeout "${DIFF_COVER_PER_TEST_TIMEOUT}"
    )
    if [ -n "${test_regex}" ]; then
        echo "[local_diff_cover] limiting ctest to regex: ${test_regex}" >&2
        args+=(-R "${test_regex}")
    elif [ -n "${tests_file}" ]; then
        args+=(--tests-from-file "${tests_file}")
    fi
    ctest "${args[@]}"
}

# Starved-host skip, for the pre-push hook only. A coverage build at the
# governor's -j2 floor runs for hours on a host whose cores are leased to gate
# VMs, and the push waits on it for a check CI already runs. The hook opts in
# with PULP_DIFF_COVER_SKIP_WHEN_STARVED=1; a direct run (or
# PULP_DIFF_COVER_IGNORE_STARVATION=1) always builds. The probe acquires
# nothing, so deciding costs milliseconds. Returns 0 (and says so, loudly) when
# the build should be skipped.
starved_host_skip() {
    if [ -n "${PULP_GATE_LEASE_ID:-}" ]; then
        pulp_gate_host_lease_jobs >/dev/null || exit 75
        return 1
    fi
    [ "${PULP_DIFF_COVER_SKIP_WHEN_STARVED:-0}" = "1" ] || return 1
    [ "${PULP_DIFF_COVER_IGNORE_STARVATION:-0}" != "1" ] || return 1
    local max_jobs="${PULP_DIFF_COVER_STARVED_MAX_JOBS:-2}"
    local probe jobs
    probe="$("${GOVERNED_BUILD}" --probe-jobs 2>/dev/null || true)"
    jobs="${probe#jobs=}"
    jobs="${jobs%% *}"
    [[ "${jobs}" =~ ^[0-9]+$ ]] && [[ "${max_jobs}" =~ ^[0-9]+$ ]] || return 1
    [ "${jobs}" -le "${max_jobs}" ] || return 1
    echo "[local_diff_cover] SKIPPED, NOT PASSED: the host governor would grant this coverage" >&2
    echo "[local_diff_cover]   build only -j${jobs} right now (${probe}); at that share it" >&2
    echo "[local_diff_cover]   takes hours. Diff coverage was NOT checked for this push." >&2
    echo "[local_diff_cover]   Run it when the host is quieter:  tools/scripts/local_diff_cover.sh" >&2
    echo "[local_diff_cover]   Or build it now regardless:       PULP_DIFF_COVER_IGNORE_STARVATION=1 git push" >&2
    return 0
}

run_coverage_build() {
    # Coverage is a mandatory pre-push gate and may run directly on a shared
    # fleet host, outside the pulp CLI. Negotiate one governed host share for
    # every build phase; governed-build retains the bounded core/memory fallback
    # for ordinary clones and CI hosts without tartci lease state.
    "${GOVERNED_BUILD}" cmake --build "$@"
}

# CTest script fixtures can consume an archive or executable that is not a
# dependency of the selected test target.  A focused build then reaches CTest
# with a green compile but fails late inside `cmake --install` (usually after
# the test has already staged several files).  Probe the configured CTest
# commands and install scripts before launching any test.  Missing targets are
# repaired through the same governed builder as the primary build; an unmapped
# or still-missing path leaves a durable BLOCKED receipt and stops the gate.
run_artifact_closure_guard() {
    local receipt="${BUILD_DIR}/coverage/diff-cover-artifact-closure.json"
    if [ ! -f "${DIFF_COVER_PLAN_FILE}" ]; then
        # Explicit-target invocations do not run the planner.  Give the probe
        # the exact target set requested by the caller instead of silently
        # treating the closure as empty.
        python3 - "${DIFF_COVER_PLAN_FILE}" "${BUILD_TARGETS[@]:-}" <<'PY'
import json
import pathlib
import sys
out = pathlib.Path(sys.argv[1])
targets = [arg for arg in sys.argv[2:] if arg]
out.parent.mkdir(parents=True, exist_ok=True)
out.write_text(json.dumps({"schema": "pulp.diff-cover-plan/v1", "mode": "targeted",
                           "targets": targets}) + "\n", encoding="utf-8")
PY
    fi
    local args=(
        artifacts
        --build-dir "${BUILD_DIR}"
        --plan "${DIFF_COVER_PLAN_FILE}"
        --receipt "${receipt}"
    )
    if [ -n "${SELECTED_TESTS_FILE:-}" ]; then
        args+=(--tests-file "${SELECTED_TESTS_FILE}")
    elif [ -n "${PULP_DIFF_COVER_CTEST_REGEX:-}" ]; then
        args+=(--regex "${PULP_DIFF_COVER_CTEST_REGEX}")
    fi

    local probe_rc=0
    python3 "${DIFF_COVER_TARGETS_PY}" "${args[@]}" >/dev/null || probe_rc=$?
    [ "${probe_rc}" -eq 0 ] && return 0
    if [ "${probe_rc}" -ne 3 ]; then
        echo "[local_diff_cover] artifact-closure probe failed; receipt: ${receipt}" >&2
        return 4
    fi

    local targets=""
    if [ -f "${receipt}" ]; then
        targets="$(python3 - "${receipt}" <<'PY'
import json
import sys
try:
    report = json.load(open(sys.argv[1], encoding="utf-8"))
except (OSError, ValueError):
    report = {}
for target in report.get("missing_targets", []):
    if isinstance(target, str) and target:
        print(target)
PY
)"
    fi
    if [ -n "${targets}" ]; then
        closure_targets=()
        while IFS= read -r target; do
            [ -n "${target}" ] && closure_targets+=("${target}")
        done <<<"${targets}"
        echo "[local_diff_cover] artifact closure missing target(s); building: ${targets//$'\n'/ }" >&2
        if ! run_coverage_build "${BUILD_DIR}" --target "${closure_targets[@]}"; then
            echo "[local_diff_cover] BLOCKED: governed build could not repair artifact closure" >&2
            echo "[local_diff_cover] receipt: ${receipt}" >&2
            return 4
        fi
        probe_rc=0
        python3 "${DIFF_COVER_TARGETS_PY}" "${args[@]}" >/dev/null || probe_rc=$?
        [ "${probe_rc}" -eq 0 ] && return 0
    fi

    echo "[local_diff_cover] BLOCKED: selected CTest artifact closure is incomplete" >&2
    echo "[local_diff_cover] receipt: ${receipt}" >&2
    if [ -f "${receipt}" ]; then
        python3 - "${receipt}" <<'PY' >&2
import json
import sys
try:
    report = json.load(open(sys.argv[1], encoding="utf-8"))
except (OSError, ValueError):
    report = {}
for row in report.get("missing", []):
    print("[local_diff_cover]   missing target=%s path=%s test=%s" %
          (row.get("target") or "<unmapped>", row.get("path", ""), row.get("test", "")))
print("[local_diff_cover]   next action: %s" % report.get("next_action", "inspect receipt"))
PY
    fi
    return 4
}

# Merge every profile written by this gate in one llvm-profdata invocation.
#
# --input-files accepts one input per line, avoiding ARG_MAX without the
# overwrite hazard of xargs batches.  Its entries can optionally begin with a
# weight followed by a comma, however, so absolute paths are not safe when a
# worktree name contains a comma.  Run from the controlled profile directory
# and write only our generated relative names; the list itself, output, and
# log remain absolute paths and may safely contain arbitrary characters.
merge_coverage_profiles() {
    local profraw_dir="$1"
    local profile_list="$2"
    local profdata="$3"
    local merge_log="$4"
    (
        cd "${profraw_dir}"
        find . -maxdepth 1 -type f -name 'pulp-*.profraw' -print | LC_ALL=C sort > "${profile_list}"
        llvm-profdata merge -sparse --failure-mode=all --num-threads=1 \
            --input-files="${profile_list}" -o "${profdata}" 2>"${merge_log}"
    )
}

# The report lives beside the coverage data it describes, under this
# worktree's build-cov. $TMPDIR is per-USER, not per-worktree, so a fixed
# filename under it is a shared mailbox: concurrent runs from other worktrees
# (several agent sessions, plus shipyard's local validation, routinely run at
# once) overwrite each other, and a report read as evidence for the wrong
# branch is a correctness failure, not clutter. build-cov is per-worktree,
# single-writer while the lock below is held, and already reclaimed by
# clean_build_cov.sh.
HTML_REPORT="${PULP_DIFF_COVER_HTML_REPORT:-${BUILD_DIR}/coverage/diff-cover.html}"

# Scrub any inherited git environment. When this script runs from a git hook
# (e.g. pre-push) or another git-invoked context, GIT_DIR / GIT_WORK_TREE are
# set — and a set GIT_DIR OVERRIDES `git -C <dir>` discovery, so the test
# binaries ctest runs below (which shell out to `git -C <tempdir> …`) would
# operate on THIS worktree's repo instead of their throwaway temp repos,
# corrupting it (stray "initial" commits, throwaway branches, core.bare flips).
# This script discovers the repo from cwd, so unsetting these is also correct
# for its own `git`/diff-cover calls. Root-caused: a full-suite ctest under the
# pre-push hook mutated a live worktree's .git.
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY \
      GIT_COMMON_DIR GIT_PREFIX GIT_NAMESPACE GIT_QUARANTINE_PATH

# ── build-cov mutual exclusion ─────────────────────────────────────────────
# Everything below shares one build-cov directory: a CMake cache, an object
# tree, and a .profraw set that is deleted and re-accumulated per run. Two runs
# racing in the same worktree — a hand-run racing shipyard's local validation,
# which invokes this script too — interleave all three and report a coverage
# number that measures neither run's change set. That reads as a real coverage
# failure and sends someone debugging code that is fine.
#
# mkdir is the atomic primitive because flock(1) is not on stock macOS. The
# lockdir records its owner's pid so a run killed before its EXIT trap can fire
# (SIGKILL, a reboot) leaves a lock later runs can prove is dead and reclaim,
# rather than wedging every future run.
release_build_cov_lock() {
    rm -rf "${BUILD_COV_LOCK}" >/dev/null 2>&1 || true
}

acquire_build_cov_lock() {
    local announced=0 owner recheck
    mkdir -p "$(dirname "${BUILD_COV_LOCK}")"
    while ! mkdir "${BUILD_COV_LOCK}" 2>/dev/null; do
        owner="$(cat "${BUILD_COV_LOCK}/pid" 2>/dev/null || true)"
        if [ -n "${owner}" ] && ! kill -0 "${owner}" 2>/dev/null; then
            # Reclaim only after re-reading: if another waiter won the lock in
            # between, the pid changes and we must not delete its live lock.
            sleep 1
            recheck="$(cat "${BUILD_COV_LOCK}/pid" 2>/dev/null || true)"
            if [ "${recheck}" = "${owner}" ] && ! kill -0 "${owner}" 2>/dev/null; then
                echo "[local_diff_cover] reclaiming stale lock left by dead pid ${owner}" >&2
                rm -rf "${BUILD_COV_LOCK}"
            fi
            continue
        fi
        if [ "${announced}" -eq 0 ]; then
            echo "[local_diff_cover] waiting for another diff-coverage run to finish${owner:+ (pid ${owner})}…" >&2
            echo "[local_diff_cover] lock: ${BUILD_COV_LOCK}" >&2
            announced=1
        fi
        sleep 2
    done
    # Arm the release before recording the owner: writing the pid can itself
    # fail (a full disk is the usual way, since build-cov accumulates), and
    # under `set -e` that exits — with the trap already armed, it releases the
    # lock instead of stranding a pid-less one no later run could reclaim.
    trap release_build_cov_lock EXIT
    echo "$$" > "${BUILD_COV_LOCK}/pid"
}

# The likely tier runs a guessed subset of tests. Fewer tests can only cover
# fewer lines, so its pass stands for the closure; its shortfall does not. Widen
# once to every transitive consumer, reusing the objects already built (the
# identity is recorded so the re-run keeps this build-cov). The re-run pins the
# closure tier, so it cannot widen again.
widen_if_likely() {
    if [ "${plan_tier}" != "likely" ] || [ "${DIFF_COVER_SELECT}" != "affected" ]; then
        return 0
    fi
    if [ "$(coverage_build_identity)" = "${COVERAGE_BUILD_IDENTITY_START}" ]; then
        printf '%s\n' "${COVERAGE_BUILD_IDENTITY_START}" > "${BUILD_ID_FILE}"
    fi
    echo ""
    echo "[local_diff_cover] likely tests: $1 — widening to every consumer of the changed targets"
    release_build_cov_lock
    trap - EXIT
    exec env PULP_DIFF_COVER_SELECT=closure bash "${BASH_SOURCE[0]}"
}

# A coverage build is only reusable when it was produced by this worktree's
# current source state. Reusing a prior branch's objects/profiles can make
# llvm-cov silently discard mismatched data and report a false low percentage.
# The identity is deliberately written only after a successful diff-cover run;
# an interrupted or failed run is therefore rebuilt from a clean directory on
# the next attempt.
coverage_build_identity() {
    {
        printf 'head=%s\n' "$(git -C "${REPO_ROOT}" rev-parse HEAD)"
        # Status alone is not an identity: two edits to the same dirty path
        # have identical porcelain output. Hash the complete tracked diff and
        # every non-ignored untracked file so profile/object evidence cannot
        # cross source edits. Ignored generated/dependency inputs remain owned
        # by their generators and are intentionally outside this identity.
        printf 'tracked-diff=%s\n' "$(git -C "${REPO_ROOT}" diff --binary HEAD | git hash-object --stdin)"
        printf 'untracked-files=\n'
        git -C "${REPO_ROOT}" ls-files --others --exclude-standard -z |
            while IFS= read -r -d '' path; do
                printf '%s %s\n' "$(git -C "${REPO_ROOT}" hash-object -- "${path}")" "${path}"
            done
    }
}

prepare_coverage_build_identity() {
    local expected actual
    expected="$(coverage_build_identity)"
    COVERAGE_BUILD_IDENTITY_START="${expected}"
    if [ ! -d "${BUILD_DIR}" ]; then
        return 0
    fi
    if [ ! -f "${BUILD_ID_FILE}" ]; then
        echo "[local_diff_cover] build-cov has no successful-run identity; removing it before rebuild" >&2
        rm -rf "${BUILD_DIR}"
        return 0
    fi
    actual="$(cat "${BUILD_ID_FILE}")"
    if [ "${actual}" != "${expected}" ]; then
        echo "[local_diff_cover] build-cov identity differs from the current worktree; removing stale coverage state" >&2
        rm -rf "${BUILD_DIR}"
    fi
}

# ── Free-disk precondition ─────────────────────────────────────────────────
# A coverage build writes tens of GB into build-cov. When the volume is
# already full, the configure below dies with its output redirected to
# /dev/null and the pre-push hook reports `gate failure(s) above; blocking
# push` — after ~20 minutes, and without the word "disk" anywhere in the
# output. That has cost real sessions ~25 minutes each: the stated reason is
# the coverage gate, so the natural next move is to go debug the diff.
# Measuring free space first turns that into a one-line answer.
diff_cover_disk_stats() {
    # Print "<available-KiB>\t<mount-point>" for the filesystem holding $1.
    # Walks up to the nearest EXISTING ancestor, because build-cov does not
    # exist yet on a first run. `df -Pk` is the POSIX form: a header line then
    # exactly one unwrapped record whose 4th field is available 1024-blocks.
    # The mount point is everything from field 6 on, so a path with a space in
    # it survives.
    local dir="$1"
    while [ -n "${dir}" ] && [ ! -d "${dir}" ] && [ "${dir}" != "/" ]; do
        dir="$(dirname "${dir}")"
    done
    df -Pk "${dir}" 2>/dev/null | awk '
        NR == 2 {
            mount = $6
            for (i = 7; i <= NF; i++) mount = mount " " $i
            printf "%s\t%s\n", $4, mount
        }'
}

require_free_disk() {
    # $1 = directory the coverage build writes into, $2 = required whole GiB.
    # Returns 0 when there is room, when the requirement is 0 (disabled), or
    # when free space cannot be measured — an instrument that cannot read must
    # never block a push. Returns 3 when the volume is too full to proceed.
    local dir="$1" min_gib="$2" stats avail_kib mount min_kib avail_gib
    [ "${min_gib}" -le 0 ] && return 0
    # `|| true` because the script runs under `set -e -o pipefail`: a df that
    # exits non-zero would otherwise kill the whole run right here with a bare
    # exit 1 and no message — the same unexplained failure this check exists to
    # replace. An unreadable instrument degrades to "skip", never to "block".
    stats="$(diff_cover_disk_stats "${dir}" || true)"
    avail_kib="${stats%%$'\t'*}"
    mount="${stats#*$'\t'}"
    if ! [[ "${avail_kib}" =~ ^[0-9]+$ ]]; then
        echo "[local_diff_cover] note: could not measure free disk space for ${dir}; skipping the disk precondition" >&2
        return 0
    fi
    min_kib=$(( min_gib * 1024 * 1024 ))
    [ "${avail_kib}" -ge "${min_kib}" ] && return 0

    avail_gib="$(awk -v kb="${avail_kib}" 'BEGIN{printf "%.1f", kb/1024/1024}')"
    # Loud, in the same register as the pre-push hook's build banner, because
    # this is read in a wall of gate output by someone who is one step away
    # from going and debugging the wrong thing.
    echo "" >&2
    echo "┌──────────────────────────────────────────────────────────────────────┐" >&2
    echo "│ local_diff_cover: NOT ENOUGH FREE DISK SPACE. Nothing was built.     │" >&2
    echo "│ This is a DISK problem, NOT a coverage or code problem.              │" >&2
    echo "└──────────────────────────────────────────────────────────────────────┘" >&2
    echo "[local_diff_cover] free disk space below the diff-coverage precondition:" >&2
    echo "[local_diff_cover]   coverage build dir : ${dir}" >&2
    echo "[local_diff_cover]   volume             : ${mount}" >&2
    echo "[local_diff_cover]   free disk space    : ${avail_gib} GiB" >&2
    echo "[local_diff_cover]   required           : ${min_gib} GiB" >&2
    echo "" >&2
    echo "[local_diff_cover] Reclaim stale coverage build dirs across worktrees:" >&2
    echo "[local_diff_cover]     tools/scripts/clean_build_cov.sh          # dry-run: what it would free" >&2
    echo "[local_diff_cover]     tools/scripts/clean_build_cov.sh --yes    # delete (idle-gated)" >&2
    echo "" >&2
    echo "[local_diff_cover] To lower or disable this precondition for one run:" >&2
    echo "[local_diff_cover]     PULP_DIFF_COVER_MIN_FREE_GIB=5 …   (0 disables the check)" >&2
    echo "[local_diff_cover] The default lives in coverage_config.json (min_free_disk_gib)." >&2
    return 3
}

# Return 0 only when the exact merge-base-to-working-tree diff is proven to
# contain no potentially coverable C/C++ production lines. Return non-zero for
# coverable input and for every uncertainty: the caller then runs the existing
# coverage build. This is deliberately conservative. Renames, copies, deletions,
# type changes, binary diffs, missing refs, and parser failures all keep the gate
# on; a suffix is the only positive evidence used to classify text as definitely
# outside the native coverage surface.
diff_cover_has_no_coverable_lines() {
    local compare_branch="$1"
    python3 - "${REPO_ROOT}" "${compare_branch}" <<'PY'
import pathlib
import re
import subprocess
import sys

repo = pathlib.Path(sys.argv[1])
compare_branch = sys.argv[2]
coverable_suffixes = {
    ".c", ".cc", ".cpp", ".cxx", ".m", ".mm",
    ".h", ".hh", ".hpp", ".hxx", ".inc", ".inl", ".ipp", ".tpp",
    ".ixx", ".cppm",
}
known_non_native_suffixes = {
    ".css", ".html", ".js", ".json", ".md", ".mjs", ".py", ".rst",
    ".sh", ".toml", ".ts", ".tsx", ".txt", ".xml", ".yaml", ".yml",
}
known_non_native_paths = {
    ".githooks/pre-push",
}
registration_only_cmake_paths = {
    # This file is deliberately a pure-Python CTest registrar. Keep the
    # exception exact: other CMake files may compile or instrument native code.
    "test/cmake/rack_portmap_tests.cmake",
}


def git(*args: str) -> bytes:
    return subprocess.run(
        ["git", "-C", str(repo), *args],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    ).stdout


def potentially_coverable(path: str) -> bool:
    lowered = path.lower()
    suffixes = pathlib.PurePosixPath(lowered).suffixes
    return any(suffix in coverable_suffixes for suffix in suffixes)


def definitely_non_native(path: str) -> bool:
    if path in known_non_native_paths:
        return True
    suffixes = pathlib.PurePosixPath(path.lower()).suffixes
    return bool(suffixes) and suffixes[-1] in known_non_native_suffixes


def cmake_commands(source: bytes) -> list[tuple[str, str]]:
    """Parse the tiny, deliberately bounded CMake registrar dialect.

    This is not a general CMake parser. Unknown syntax, bracket arguments,
    unterminated strings/comments, or stray text all fail closed.
    """
    text = source.decode("utf-8", "strict")
    if "#[" in text or "[[" in text or "]=" in text:
        raise ValueError("unsupported CMake bracket syntax")

    uncommented: list[str] = []
    for line in text.splitlines():
        quoted = False
        escaped = False
        kept: list[str] = []
        for char in line:
            if escaped:
                kept.append(char)
                escaped = False
                continue
            if char == "\\" and quoted:
                kept.append(char)
                escaped = True
                continue
            if char == '"':
                quoted = not quoted
                kept.append(char)
                continue
            if char == "#" and not quoted:
                break
            kept.append(char)
        if quoted:
            raise ValueError("unterminated quoted string")
        uncommented.append("".join(kept))
    text = "\n".join(uncommented)

    commands: list[tuple[str, str]] = []
    cursor = 0
    while cursor < len(text):
        while cursor < len(text) and text[cursor].isspace():
            cursor += 1
        if cursor == len(text):
            break
        match = re.match(r"[A-Za-z_][A-Za-z0-9_]*", text[cursor:])
        if match is None:
            raise ValueError("stray text outside a CMake command")
        name = match.group(0).lower()
        cursor += len(match.group(0))
        while cursor < len(text) and text[cursor].isspace():
            cursor += 1
        if cursor == len(text) or text[cursor] != "(":
            raise ValueError(f"command {name} has no argument list")
        cursor += 1
        start = cursor
        depth = 1
        quoted = False
        escaped = False
        while cursor < len(text) and depth:
            char = text[cursor]
            if escaped:
                escaped = False
            elif char == "\\" and quoted:
                escaped = True
            elif char == '"':
                quoted = not quoted
            elif not quoted and char == "(":
                depth += 1
            elif not quoted and char == ")":
                depth -= 1
                if depth == 0:
                    break
            cursor += 1
        if depth != 0 or quoted:
            raise ValueError(f"unterminated {name} command")
        commands.append((name, text[start:cursor]))
        cursor += 1
    return commands


def is_python_ctest_registrar(source: bytes) -> bool:
    """Prove the whole file can only register Python CTests."""
    allowed = {"if", "endif", "foreach", "endforeach", "string",
               "add_test", "set_tests_properties"}
    commands = cmake_commands(source)
    if not commands or any(name not in allowed for name, _ in commands):
        return False

    saw_test = False
    blocks: list[str] = []
    for name, raw_args in commands:
        args = " ".join(raw_args.split())
        if name == "if" and args != "Python3_Interpreter_FOUND":
            return False
        if name == "if":
            blocks.append(name)
        if name == "foreach":
            blocks.append(name)
        if name in {"endif", "endforeach"}:
            expected = "if" if name == "endif" else "foreach"
            if args or not blocks or blocks.pop() != expected:
                return False
        if name == "foreach":
            if not re.fullmatch(
                r"_rack_safety_test IN ITEMS(?: [a-z0-9_-]+)+", args
            ):
                return False
        if name == "string":
            if args != 'REPLACE "-" "_" _rack_safety_file "${_rack_safety_test}"':
                return False
        if name == "add_test":
            if not re.fullmatch(
                r"NAME [A-Za-z0-9_${}-]+ COMMAND "
                r"\$\{Python3_EXECUTABLE\} "
                r"\$\{CMAKE_CURRENT_SOURCE_DIR\}/\.\./tools/rack/"
                r"test_[A-Za-z0-9_${}-]+\.py",
                args,
            ):
                return False
            saw_test = True
        if name == "set_tests_properties":
            if not re.fullmatch(
                r"[A-Za-z0-9_${}-]+ PROPERTIES "
                r"LABELS \"[A-Za-z0-9_;-]+\" TIMEOUT [1-9][0-9]*",
                args,
            ):
                return False
    return saw_test and not blocks


def layer_blob(layer: str, path: str) -> bytes:
    if layer == "committed":
        return git("show", f"HEAD:{path}")
    if layer == "staged":
        return git("show", f":{path}")
    return (repo / path).read_bytes()


try:
    merge_base = git("merge-base", compare_branch, "HEAD").decode().strip()
    if not merge_base:
        raise RuntimeError("empty merge base")

    # Inspect each layer independently. A net merge-base-to-working-tree diff
    # is unsafe here: an unstaged restoration can cancel a native change that
    # remains committed in the HEAD being pushed. Independent layers can only
    # add reasons to retain coverage; they can never erase one another.
    layers = (
        ("committed", (merge_base, "HEAD")),
        ("staged", ("--cached", "HEAD")),
        ("unstaged", ()),
    )
    for layer, diff_args in layers:
        raw = git(
            "diff", "--name-status", "-z", "--find-renames", "--find-copies",
            *diff_args, "--",
        ).split(b"\0")
        if raw and raw[-1] == b"":
            raw.pop()

        i = 0
        while i < len(raw):
            status = raw[i].decode("ascii", "strict")
            i += 1
            kind = status[:1]
            if kind not in {"A", "M"}:
                print(
                    f"[local_diff_cover] preflight: {layer} {status} change is "
                    "not safely classifiable; retaining native coverage",
                    file=sys.stderr,
                )
                raise SystemExit(1)
            if i >= len(raw):
                raise RuntimeError(f"truncated {layer} name-status record")
            path = raw[i].decode("utf-8", "surrogateescape")
            i += 1
            if potentially_coverable(path):
                print(
                    f"[local_diff_cover] preflight: potentially coverable native "
                    f"change in {layer} path {path}",
                    file=sys.stderr,
                )
                raise SystemExit(1)
            if path in registration_only_cmake_paths:
                if not is_python_ctest_registrar(layer_blob(layer, path)):
                    print(
                        f"[local_diff_cover] preflight: {layer} path {path} "
                        "is not safely registration-only; retaining native coverage",
                        file=sys.stderr,
                    )
                    raise SystemExit(1)
                print(
                    f"[local_diff_cover] preflight: {layer} path {path} is a "
                    "registration-only Python CTest change",
                    file=sys.stderr,
                )
                continue
            if not definitely_non_native(path):
                print(
                    f"[local_diff_cover] preflight: unknown or extensionless "
                    f"{layer} path {path}; retaining native coverage",
                    file=sys.stderr,
                )
                raise SystemExit(1)

    raise SystemExit(0)
except SystemExit:
    raise
except Exception as exc:
    print(
        f"[local_diff_cover] preflight: could not prove the diff is outside "
        f"native coverage ({exc}); retaining native coverage",
        file=sys.stderr,
    )
    raise SystemExit(1)
PY
}

# Let tests source the helpers above without running a coverage build.
if [ "${PULP_DIFF_COVER_LIB_ONLY:-0}" = "1" ]; then
    return 0 2>/dev/null || exit 0
fi

# A malformed checkout is still a heavy-lane refusal on a reserved host. This
# keeps the refusal diagnostic available before config/dependency checks while
# normal doc-only diffs reach the no-coverable-lines proof below.
source "${SCRIPT_DIR}/gate_host_policy.sh"
if [ ! -f "${CONFIG_JSON}" ] && pulp_gate_host_builds_reserved; then
    pulp_gate_host_enter "${BASH_SOURCE[0]}" "$@"
    pulp_gate_host_skip_line "local diff-coverage configure/build" "tools/scripts/local_diff_cover.sh"
    exit 4
fi

# ── PULP_SKIP_DIFF_COVER bypass ─────────────────────────────────────────────
# Honor PULP_SKIP_DIFF_COVER=1 before doing ANY other work (no config
# read, no dep check) so a workflow-only or doc-only PR can bypass even
# from a checkout that's missing diff-cover entirely.
if [ "${PULP_SKIP_DIFF_COVER:-0}" = "1" ]; then
    echo "[local_diff_cover] skipped via PULP_SKIP_DIFF_COVER=1" >&2
    exit 0
fi

# ── Gate-host refusal ───────────────────────────────────────────────────────
# A tartci host that carries the required gate VMs (see gate_host_policy.sh)
# requires a background lease for the full coverage run. The profile decides,
# not the hostname. Exit 4: refused, not passed.
# shellcheck source=gate_host_policy.sh
source "${SCRIPT_DIR}/gate_host_policy.sh"

# ── Read configuration via python3 (no jq dep needed) ──────────────────────
read_config_value() {
    # Read a top-level scalar key from coverage_config.json.
    # python3 is already a build prerequisite for Pulp, so this avoids
    # adding jq as a hard dep on every developer machine.
    local key="$1"
    python3 -c "
import json, sys
with open('${CONFIG_JSON}') as f:
    cfg = json.load(f)
v = cfg.get('${key}')
if v is None:
    sys.exit(1)
print(v)
"
}

if [ ! -f "${CONFIG_JSON}" ]; then
    echo "[local_diff_cover] missing config: ${CONFIG_JSON}" >&2
    exit 1
fi

THRESHOLD="$(read_config_value diff_coverage_fail_under)"
COMPARE_BRANCH="${PULP_DIFF_COVER_COMPARE_BRANCH:-$(read_config_value compare_branch)}"
COMPARE_BRANCH_DISPLAY="${COMPARE_BRANCH}"

if ! [[ "${THRESHOLD}" =~ ^[0-9]+$ ]]; then
    echo "[local_diff_cover] invalid diff_coverage_fail_under in ${CONFIG_JSON}: '${THRESHOLD}'" >&2
    exit 1
fi

# Refresh and then pin a remote compare ref before it is allowed to authorize a
# skip. A stale origin/main can otherwise erase a native revert from the diff.
# Network failure is conservative: retain coverage rather than trust stale
# local state. Local refs need no network and are still pinned against movement
# between this classification and diff-cover itself.
COMPARE_REF_READY=1
compare_ref_full="$(git rev-parse --symbolic-full-name "${COMPARE_BRANCH}" 2>/dev/null || true)"
compare_remote=""
remote_branch=""
case "${compare_ref_full}" in
    refs/remotes/*/*)
        compare_remote="${compare_ref_full#refs/remotes/}"
        compare_remote="${compare_remote%%/*}"
        remote_branch="${compare_ref_full#refs/remotes/${compare_remote}/}"
        ;;
    "")
        # Only unresolved shorthand may be interpreted as <remote>/<branch>.
        # A resolved refs/heads/upstream/topic is a local branch even when a
        # remote named "upstream" also exists.
        case "${COMPARE_BRANCH}" in
            refs/remotes/*/*)
                compare_remote="${COMPARE_BRANCH#refs/remotes/}"
                compare_remote="${compare_remote%%/*}"
                remote_branch="${COMPARE_BRANCH#refs/remotes/${compare_remote}/}"
                ;;
            */*)
                compare_remote_candidate="${COMPARE_BRANCH%%/*}"
                if git remote get-url "${compare_remote_candidate}" >/dev/null 2>&1; then
                    compare_remote="${compare_remote_candidate}"
                    remote_branch="${COMPARE_BRANCH#${compare_remote}/}"
                fi
                ;;
        esac
        ;;
esac
if [ -n "${compare_remote}" ]; then
    if [ -z "${remote_branch}" ] || ! git fetch --no-tags --quiet "${compare_remote}" \
        "+refs/heads/${remote_branch}:refs/remotes/${compare_remote}/${remote_branch}" 2>/dev/null; then
        echo "[local_diff_cover] WARN: could not refresh ${COMPARE_BRANCH}; retaining coverage" >&2
        COMPARE_REF_READY=0
    fi
fi
if [ "${COMPARE_REF_READY}" = "1" ]; then
    if pinned_compare_branch="$(git rev-parse --verify "${COMPARE_BRANCH}^{commit}" 2>/dev/null)"; then
        COMPARE_BRANCH="${pinned_compare_branch}"
    else
        echo "[local_diff_cover] WARN: could not resolve ${COMPARE_BRANCH_DISPLAY}; retaining coverage" >&2
        COMPARE_REF_READY=0
    fi
fi
unset compare_ref_full compare_remote compare_remote_candidate remote_branch pinned_compare_branch

if [ "${COMPARE_REF_READY}" != "1" ]; then
    if [ "${PULP_DIFF_COVER_PREFLIGHT_ONLY:-0}" = "1" ]; then
        # Exit 10 means the caller must retain the normal coverage gate.
        exit 10
    fi
    echo "[local_diff_cover] ERROR: fresh compare authority is unavailable; refusing stale coverage" >&2
    exit 4
fi

# This proof runs before disk/dependency checks, locking, configuring, or
# compiling. A policy/test/config-only diff therefore exits in milliseconds
# after the one freshness check needed to make that skip authoritative.
# Pre-push uses preflight-only mode to avoid printing its long-build banner when
# this script already knows no native coverage can be attributed.
if [ "${COMPARE_REF_READY}" = "1" ] && diff_cover_has_no_coverable_lines "${COMPARE_BRANCH}"; then
    echo "[local_diff_cover] skipped: exact diff has no potentially coverable C/C++ lines" >&2
    exit 0
fi

# Only the native coverage path needs a compile lease. Keep docs and other
# cheap diffs on the normal gate path even when this host serves CI VMs.
if pulp_gate_host_builds_reserved; then
    pulp_gate_host_enter "${BASH_SOURCE[0]}" "$@"
    if pulp_gate_host_builds_reserved; then
        pulp_gate_host_skip_line "local diff-coverage configure/build" "tools/scripts/local_diff_cover.sh"
        exit 4
    fi
fi
# Target selection. The default narrows the build and the CTest run to the part
# of the graph the diff reaches; PULP_DIFF_COVER_SELECT=all restores the whole
# tree. A diff whose native changes all sit under ignored trees or
# diff_cover_excludes gives diff-cover nothing to measure, so no build can
# change its verdict and the gate skips here, before any configure.
DIFF_COVER_SELECT="${PULP_DIFF_COVER_SELECT:-affected}"
DIFF_COVER_TARGETS_PY="${REPO_ROOT}/tools/scripts/diff_cover_targets.py"
case "${DIFF_COVER_SELECT}" in
    affected|closure|all) ;;
    *)
        echo "[local_diff_cover] invalid PULP_DIFF_COVER_SELECT='${DIFF_COVER_SELECT}' (want affected|closure|all)" >&2
        exit 1
        ;;
esac
diff_cover_plan() {
    local tier="likely"
    [ "${DIFF_COVER_SELECT}" = "closure" ] && tier="closure"
    python3 "${DIFF_COVER_TARGETS_PY}" plan --repo "${REPO_ROOT}" \
        --build-dir "${BUILD_DIR}" --base "${COMPARE_BRANCH}" --config "${CONFIG_JSON}" \
        --tier "${tier}"
}
plan_field() {
    python3 -c 'import json,sys; v=json.load(open(sys.argv[1])).get(sys.argv[2]); print("\n".join(v) if isinstance(v,list) else (v or ""))' "$1" "$2"
}
if [ "${DIFF_COVER_SELECT}" != "all" ]; then
    _early_plan="$(mktemp "${TMPDIR:-/tmp}/pulp-diff-cover-plan.XXXXXX")"
    if diff_cover_plan > "${_early_plan}" 2>/dev/null \
        && [ "$(plan_field "${_early_plan}" mode)" = "none" ]; then
        echo "[local_diff_cover] skipped: $(plan_field "${_early_plan}" reason)" >&2
        rm -f "${_early_plan}"
        exit 0
    fi
    rm -f "${_early_plan}"
fi

if [ "${PULP_DIFF_COVER_PREFLIGHT_ONLY:-0}" = "1" ]; then
    exit 10
fi

if starved_host_skip; then
    exit 4
fi

# Disk precondition, ahead of the dependency preflight, the fetch, the lock and
# every line of build below — the whole point is to answer in milliseconds
# rather than after a 20-minute configure + compile.
MIN_FREE_GIB="${PULP_DIFF_COVER_MIN_FREE_GIB:-$(read_config_value min_free_disk_gib || echo "")}"
if ! [[ "${MIN_FREE_GIB}" =~ ^[0-9]+$ ]]; then
    echo "[local_diff_cover] invalid free-disk requirement '${MIN_FREE_GIB}': want whole GiB, from" >&2
    echo "[local_diff_cover] PULP_DIFF_COVER_MIN_FREE_GIB or min_free_disk_gib in ${CONFIG_JSON}" >&2
    exit 1
fi
require_free_disk "${BUILD_DIR}" "${MIN_FREE_GIB}" || exit 3

# Per-file exclusions from the same source-of-truth (kept in lockstep
# with .github/workflows/coverage.yml). diff-cover's `--exclude` flag
# uses argparse `nargs='+'` and matches via fnmatch against (a)
# basename and (b) absolute path. TWO subtleties matter for callers:
#   1. With repeated `--exclude=foo --exclude=bar`, argparse keeps
#      only the LAST entry (default action; not 'append'). So we
#      must pass ALL exclusions in a SINGLE `--exclude val1 val2 ...`
#      flag.
#   2. A literal relative path like `tools/cli/cmd_loop.cpp` matches
#      NEITHER the basename (no slash to strip) NOR the absolute path
#      (which has the repo prefix). Patterns must be a basename
#      (`cmd_loop.cpp`) or a glob (`**/cmd_loop.cpp`) — that's the
#      contract documented in coverage_config.json's _comment.
DIFF_COVER_EXCLUDE_ARGS=()
if command -v jq >/dev/null 2>&1; then
    EXCLUDE_LIST=()
    while IFS= read -r excl; do
        [ -n "${excl}" ] && EXCLUDE_LIST+=("${excl}")
    done < <(jq -r '.diff_cover_excludes // [] | .[]' "${CONFIG_JSON}")
    if [ ${#EXCLUDE_LIST[@]} -gt 0 ]; then
        DIFF_COVER_EXCLUDE_ARGS=("--exclude" "${EXCLUDE_LIST[@]}")
    fi
fi

# ── Dependency preflight ────────────────────────────────────────────────────
# Xcode installs llvm-cov/llvm-profdata behind xcrun on many macOS shells.
if command -v xcrun >/dev/null 2>&1 && xcrun -f llvm-cov >/dev/null 2>&1; then
    LLVM_TOOL_DIR="$(dirname "$(xcrun -f llvm-cov)")"
    case ":${PATH}:" in
        *":${LLVM_TOOL_DIR}:"*) ;;
        *) export PATH="${LLVM_TOOL_DIR}:${PATH}" ;;
    esac
fi

missing=()
for tool in clang llvm-profdata llvm-cov cmake ctest python3 git; do
    command -v "${tool}" >/dev/null 2>&1 || missing+=("${tool}")
done

# diff-cover is a Python module — `python3 -m diff_cover` works whether
# it's installed via pip or pipx.
if ! python3 -c "import diff_cover" 2>/dev/null; then
    missing+=("python3-module:diff_cover")
fi

if [ "${#missing[@]}" -gt 0 ]; then
    echo "[local_diff_cover] missing required deps:" >&2
    for m in "${missing[@]}"; do
        echo "  - ${m}" >&2
    done
    echo "" >&2
    echo "Install:" >&2
    echo "  pip install --user 'diff-cover>=9'" >&2
    echo "  # clang/llvm-cov/llvm-profdata: ship with Xcode (macOS) or apt install clang llvm (Linux)" >&2
    exit 2
fi

# ── Build coverage ──────────────────────────────────────────────────────────
# build-cov/ lives separately from build/ so we don't trash the
# developer's main CMake cache (which is non-coverage).
#
# Taken after the dependency preflight so a missing-dep exit 2 never makes a
# concurrent run wait on a lock this one was never going to use.
acquire_build_cov_lock
prepare_coverage_build_identity

echo "=== Configuring coverage build in ${BUILD_DIR} ==="
# The target selector reads the codemodel; the query must exist before
# configure for CMake to write the reply.
mkdir -p "${BUILD_DIR}/.cmake/api/v1/query"
: > "${BUILD_DIR}/.cmake/api/v1/query/codemodel-v2"

# Pick the right Clang driver per platform — clang-cl on Windows accepts
# MSVC-style flags from bundled deps; plain clang fails on /W3 etc.
if [ "${OS:-}" = "Windows_NT" ] || [ -n "${MSYSTEM:-}" ]; then
    CLANG_C=clang-cl
    CLANG_CXX=clang-cl
elif [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1 \
    && xcrun -f clang >/dev/null 2>&1 && xcrun -f clang++ >/dev/null 2>&1; then
    CLANG_C="$(xcrun -f clang)"
    CLANG_CXX="$(xcrun -f clang++)"
else
    CLANG_C=clang
    CLANG_CXX=clang++
fi
CI_PYTHON="$(python3 "${REPO_ROOT}/tools/ci/find_python311.py")"

cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DPULP_ENABLE_COVERAGE=ON \
    -DPULP_ENABLE_GPU=OFF \
    -DPULP_BUILD_EXAMPLES=OFF \
    -DCMAKE_C_COMPILER="${CLANG_C}" \
    -DCMAKE_CXX_COMPILER="${CLANG_CXX}" \
    -DPython3_EXECUTABLE="${CI_PYTHON}" >/dev/null

# Stale-cache guard (issue #570 in scripts/run_coverage.sh) — same hazard
# applies here.
if ! grep -q '^PULP_ENABLE_COVERAGE:BOOL=ON$' "${BUILD_DIR}/CMakeCache.txt" 2>/dev/null; then
    echo "[local_diff_cover] PULP_ENABLE_COVERAGE=ON did not stick — remove ${BUILD_DIR} and retry" >&2
    exit 1
fi

# ── Importer CLI coverage auto-inclusion ────────────────────────────────────
# The framework-importer SDK CLI helpers (tools/cli/import_*.cpp,
# importer_install.cpp, tool_registry.cpp, cmd_import.cpp) are in the measured
# diff-coverage surface (NOT excluded in coverage_config.json), but they are
# exercised by pure-in-process Catch2 tests whose binaries COMPILE those .cpp
# files directly (parse_manifest / compute_write_plan / scan / detection /
# sha256 / version-window / terms-store). Those test cases use lowercase
# Catch2 titles ("import emit …", "tool registry …", "sha256 …", "install
# from …") that no obvious `-R Import` regex matches, so a targeted
# `local_diff_cover.sh` invocation (the path the pre-push hook and
# `pulp coverage diff` use) silently skipped them — the diff-cover gate then
# saw 0% patch coverage on every importer PR and was admin-bypassed even
# though the code IS tested. Wire the canonical importer test targets + their
# ctest case regex in here so any diff touching the importer CLI source builds
# and runs them, and the gate measures the importer code legitimately.
#
# The five targets each link the relevant import helper TU directly:
#   pulp-test-cli-import            ← import_detect.cpp, import_spi.cpp
#   pulp-test-cli-import-emit       ← import_emit.cpp, import_emit_scan.cpp, import_detect.cpp
#   pulp-test-cli-import-terms      ← import_terms.cpp
#   pulp-test-cli-tool-registry     ← tool_registry.cpp, importer_install.cpp, import_spi.cpp
#   pulp-test-cli-importer-install  ← importer_install.cpp, tool_registry.cpp, import_spi.cpp
# (cmd_import.cpp / import_run.cpp are dispatcher/orchestrator TUs only
# reached via a CLI shell-out, so they are NOT attributable to these
# in-process tests; their lines stay measured-but-shell-out-covered.)
IMPORTER_COVERAGE_TARGETS=(
    pulp-test-cli-import
    pulp-test-cli-import-emit
    pulp-test-cli-import-terms
    pulp-test-cli-tool-registry
    pulp-test-cli-importer-install
)
# Catch2 case titles for the targets above. These titles are lowercase, so the
# regex is lowercase too — the extra ctest pass below runs them regardless of
# the caller-supplied PULP_DIFF_COVER_CTEST_REGEX (which an `-R Import`-style
# uppercase value would never have matched — the original 0%-patch root cause).
IMPORTER_COVERAGE_CTEST_REGEX='import |tool registry |tool lookup |tool install |tool uninstall |tool command |sha256 |install from |install refuses |uninstall removes |pulp tool |pulp add '
# Source paths whose coverage these targets attribute. A diff touching any of
# them auto-includes the importer targets in a targeted build.
IMPORTER_COVERAGE_PATHS_REGEX='^tools/cli/(import_|importer_install\.cpp|tool_registry\.cpp|cmd_import\.cpp)'

# Match the SAME change set diff-cover measures: the merge-base diff PLUS
# staged and unstaged working-tree changes. `diff-cover` reports over
# "<base>...HEAD, staged and unstaged changes", so a working-tree-only edit to
# an importer file (the common pre-push case) must still trip auto-inclusion.
# Union three name-only diffs: committed (merge-base), staged, and unstaged.
importer_diff_touched=0
changed_for_importer="$(
    {
        git diff --name-only "${COMPARE_BRANCH}...HEAD" 2>/dev/null
        git diff --name-only "${COMPARE_BRANCH}" 2>/dev/null
        git diff --name-only --cached "${COMPARE_BRANCH}" 2>/dev/null
    } | sort -u
)"
if echo "${changed_for_importer}" | grep -qE "${IMPORTER_COVERAGE_PATHS_REGEX}"; then
    importer_diff_touched=1
fi

# ── Hosted plugin-slot RT-safety coverage auto-inclusion ────────────────────
# core/host/src/plugin_slot_*.cpp RT-safety (the prepare()-reserve / no-alloc
# contract) is exercised by tests that LOAD a real plugin fixture
# (PulpGain.clap / .vst3). This fast local build sets PULP_BUILD_EXAMPLES=OFF
# for speed, so those fixtures aren't built and the tests skip — making a
# plugin-slot diff read ~0% patch even though CI's full coverage build
# (run_coverage.sh leaves PULP_BUILD_EXAMPLES at its default ON) measures them.
# When a slot file changes, reconfigure build-cov with examples ON (GPU stays
# OFF; the GPU-only examples self-skip on PULP_ENABLE_GPU. Design-import stays
# ON — PULP_BUILD_TESTS=ON requires it — but in this targeted run we build only
# the PulpGain fixtures + host test, never the design-import examples) so the
# fixture coverage is attributed.
HOSTED_SLOT_PATHS_REGEX='^core/host/src/plugin_slot_'
HOSTED_SLOT_COVERAGE_TARGETS=(PulpGain_CLAP pulp-test-host)
HOSTED_SLOT_COVERAGE_CTEST_REGEX='allocation-free after prepare'
hosted_slot_diff_touched=0
if echo "${changed_for_importer}" | grep -qE "${HOSTED_SLOT_PATHS_REGEX}"; then
    hosted_slot_diff_touched=1
fi

SELECTED_TESTS_FILE=""
DIFF_COVER_PLAN_FILE="${BUILD_DIR}/coverage/diff-cover-plan.json"
plan_tier=""
if [ "$#" -eq 0 ] && [ "${DIFF_COVER_SELECT}" != "all" ]; then
    mkdir -p "${BUILD_DIR}/coverage"
    if ! diff_cover_plan > "${DIFF_COVER_PLAN_FILE}"; then
        echo '{"mode": "all", "reason": "selector crashed"}' > "${DIFF_COVER_PLAN_FILE}"
    fi
    plan_mode="$(plan_field "${DIFF_COVER_PLAN_FILE}" mode)"
    plan_reason="$(plan_field "${DIFF_COVER_PLAN_FILE}" reason)"
    plan_tier="$(plan_field "${DIFF_COVER_PLAN_FILE}" tier)"
    if [ "${plan_mode}" = "none" ]; then
        echo "[local_diff_cover] skipped: ${plan_reason}" >&2
        exit 0
    fi
    if [ "${plan_mode}" = "targeted" ]; then
        echo "[local_diff_cover] FOCUSED coverage build: ${plan_reason}" >&2
        echo "[local_diff_cover]   plan: ${DIFF_COVER_PLAN_FILE}  (PULP_DIFF_COVER_SELECT=all for the whole tree)" >&2
        plan_targets=()
        while IFS= read -r t; do
            [ -n "${t}" ] && plan_targets+=("${t}")
        done < <(plan_field "${DIFF_COVER_PLAN_FILE}" targets)
        set -- "${plan_targets[@]}"
        SELECTED_TESTS_FILE="${BUILD_DIR}/coverage/selected-tests.txt"
    else
        echo "[local_diff_cover] target selection fell back to ALL targets: ${plan_reason}" >&2
    fi
fi

if [ "$#" -gt 0 ]; then
    BUILD_TARGETS=("$@")
    # Targeted build that touches importer CLI source: ensure the importer
    # test binaries are built so their in-process coverage is attributable.
    if [ "${importer_diff_touched}" -eq 1 ]; then
        for t in "${IMPORTER_COVERAGE_TARGETS[@]}"; do
            case " ${BUILD_TARGETS[*]} " in
                *" ${t} "*) ;;
                *) BUILD_TARGETS+=("${t}") ;;
            esac
        done
        echo "[local_diff_cover] importer CLI source changed — added importer test targets to the build set" >&2
    fi
    echo "=== Building targets: ${BUILD_TARGETS[*]} ==="
    run_coverage_build "${BUILD_DIR}" --target "${BUILD_TARGETS[@]}"
else
    echo "=== Building all targets (slow) ==="
    run_coverage_build "${BUILD_DIR}"
fi

# Plugin-slot diff: the main build above ran with PULP_BUILD_EXAMPLES=OFF (no
# plugin fixtures), so the slot no-alloc tests would skip and the slot lines
# read uncovered. Reconfigure with examples ON and build ONLY the PulpGain
# fixtures + host test (never the GPU/design-import examples, which the no-GPU
# build can't link) so the fixture-gated tests run and their coverage counts.
# Done as a post-pass so the main build stays examples-OFF/safe for both the
# targeted and the no-args (pre-push) paths, and only fires for slot diffs.
if [ "${hosted_slot_diff_touched}" -eq 1 ]; then
    echo "[local_diff_cover] plugin-slot source changed — building PulpGain fixtures for hosted-slot coverage" >&2
    cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" -DPULP_BUILD_EXAMPLES=ON >/dev/null
    run_coverage_build "${BUILD_DIR}" --target "${HOSTED_SLOT_COVERAGE_TARGETS[@]}"
fi

# ── Run tests with profile output ───────────────────────────────────────────
PROFRAW_DIR="${BUILD_DIR}/profraw"
mkdir -p "${PROFRAW_DIR}"
find "${PROFRAW_DIR}" -name '*.profraw' -type f -delete
# One profile per PROCESS, with a merge pool inside it.
#
# `%m` alone is a ONE-file pool, and parallel exits corrupted that sole file on
# Linux — which is why it was abandoned. `%Nm` was the replacement, but an
# N-file pool is shared by every binary that writes into the directory, and
# profiles with different counter layouts cannot merge into one file. ctest runs
# hundreds of DIFFERENT test binaries, so all but a handful of their profiles
# were silently discarded: a full run left SEVEN profraw files, and the gate
# reported 71% where the same tests run serially measured 91%. Nothing failed —
# the number was simply wrong, and it went DOWN when coverage was added, which
# is how it was noticed.
#
# `%p-%m` gives each process its own file and keeps online merging inside it, so
# the original one-shared-file corruption cannot recur and cross-binary
# collision is gone. The file count is the ordinary LLVM workflow; the merge
# step below already handles thousands of shards and says so.
export LLVM_PROFILE_FILE="${PROFRAW_DIR}/pulp-%p-%m.profraw"

if [ -n "${SELECTED_TESTS_FILE}" ] && [ -z "${PULP_DIFF_COVER_CTEST_REGEX:-}" ]; then
    if selected_count="$(python3 "${DIFF_COVER_TARGETS_PY}" tests --build-dir "${BUILD_DIR}" \
            --plan "${DIFF_COVER_PLAN_FILE}" --out "${SELECTED_TESTS_FILE}")"; then
        echo "[local_diff_cover] ${selected_count} CTest name(s) run a built target: ${SELECTED_TESTS_FILE}" >&2
        if [ "${selected_count}" = "0" ]; then
            echo "[local_diff_cover] no CTest runs the changed targets — their changed lines will read uncovered" >&2
        fi
    else
        echo "[local_diff_cover] test selection failed; running every built test" >&2
        SELECTED_TESTS_FILE=""
    fi
fi

# Do this after target compilation and CTest selection, but before any test can
# start a staging/install script.  A regex-selected run has no tests file, so
# the guard receives the same regex and inspects those registrations directly.
if [ -n "${SELECTED_TESTS_FILE:-}" ] || [ -n "${PULP_DIFF_COVER_CTEST_REGEX:-}" ]; then
    if ! run_artifact_closure_guard; then
        exit 4
    fi
fi

echo "=== Running tests ==="
if [ -n "${SELECTED_TESTS_FILE}" ] && [ -z "${PULP_DIFF_COVER_CTEST_REGEX:-}" ] \
    && [ "${selected_count:-0}" = "0" ]; then
    : # Nothing selected: the report still carries the built owners' lines.
else
    run_coverage_ctest "${BUILD_DIR}" "${PULP_DIFF_COVER_CTEST_REGEX:-}" "${SELECTED_TESTS_FILE}" || \
        echo "[local_diff_cover] WARN: ctest exited non-zero — generating partial report" >&2
fi

# Second ctest pass for the importer CLI cases. ctest's `-R` takes a single
# regex, so when the run above was narrowed by PULP_DIFF_COVER_CTEST_REGEX the
# lowercase importer titles would be filtered out — leaving the importer .cpp
# coverage maps present (the binaries link them) but unexecuted, i.e. 0%
# patch coverage. Run the importer cases case-insensitively into the SAME
# profraw dir so their hits merge with the rest before export. Only fires
# when the diff touched importer CLI source AND the run above was narrowed;
# an un-narrowed full run already covers these.
if [ "${importer_diff_touched}" -eq 1 ] && [ -n "${PULP_DIFF_COVER_CTEST_REGEX:-}" ]; then
    echo "[local_diff_cover] running importer CLI ctest cases so their in-process coverage is attributed" >&2
    run_coverage_ctest "${BUILD_DIR}" "${IMPORTER_COVERAGE_CTEST_REGEX}" \
        || echo "[local_diff_cover] WARN: importer ctest pass exited non-zero — continuing with partial report" >&2
fi

# Second ctest pass for the hosted-slot no-alloc cases, for the same reason as
# the importer pass: when narrowed by PULP_DIFF_COVER_CTEST_REGEX their titles
# would be filtered out, leaving the slot coverage maps present but unexecuted.
if [ "${hosted_slot_diff_touched}" -eq 1 ] && [ -n "${PULP_DIFF_COVER_CTEST_REGEX:-}" ]; then
    echo "[local_diff_cover] running hosted-slot no-alloc ctest cases for coverage attribution" >&2
    run_coverage_ctest "${BUILD_DIR}" "${HOSTED_SLOT_COVERAGE_CTEST_REGEX}" \
        || echo "[local_diff_cover] WARN: hosted-slot ctest pass exited non-zero — continuing with partial report" >&2
fi

# ── Merge profiles ──────────────────────────────────────────────────────────
PROFDATA="${BUILD_DIR}/coverage/pulp.profdata"
mkdir -p "${BUILD_DIR}/coverage"
echo "=== Merging profiles ==="
MERGE_LOG="${BUILD_DIR}/coverage/llvm-profdata-merge.log"
PROFILE_SHARDS=$(find "${PROFRAW_DIR}" -maxdepth 1 -name 'pulp-*.profraw' -type f | wc -l | tr -d ' ')
if [[ "${PROFILE_SHARDS}" -eq 0 ]]; then
    widen_if_likely "no raw profile shards were produced"
    echo "[local_diff_cover] no raw profile shards were produced" >&2
    if [ -n "${SELECTED_TESTS_FILE}" ]; then
        echo "[local_diff_cover] (focused run: no selected CTest ran; PULP_DIFF_COVER_SELECT=all runs the whole suite)" >&2
    fi
    exit 1
fi
# Do not pipe this through xargs. A full suite creates far more profile paths
# than one argv can hold; xargs then invokes llvm-profdata repeatedly and every
# invocation overwrites the same output, silently retaining only its final
# batch. llvm-profdata's native input-file list makes this one merge over every
# shard. Generate controlled relative entries inside PROFRAW_DIR because a
# comma in an absolute worktree path is parsed as a profile weight delimiter.
PROFILE_LIST="${BUILD_DIR}/coverage/profraw-files.txt"
if ! merge_coverage_profiles "${PROFRAW_DIR}" "${PROFILE_LIST}" "${PROFDATA}" "${MERGE_LOG}"; then
    cat "${MERGE_LOG}" >&2
    exit 1
fi
cat "${MERGE_LOG}" >&2
INVALID_PROFILE_SHARDS=$(grep -Ec '^(warning|error): .*\.profraw:' "${MERGE_LOG}" || true)
if [[ "${INVALID_PROFILE_SHARDS}" -gt 25 \
      && $((INVALID_PROFILE_SHARDS * 100)) -gt $((PROFILE_SHARDS * 5)) ]]; then
    echo "[local_diff_cover] ${INVALID_PROFILE_SHARDS}/${PROFILE_SHARDS} raw profile shards were invalid (>5%) — refusing to publish incomplete coverage" >&2
    exit 1
fi
echo "=== Merged ${PROFILE_SHARDS} raw profile shard(s); ignored ${INVALID_PROFILE_SHARDS} invalid shard(s) ==="

# ── Gather binaries for llvm-cov -object ────────────────────────────────────
# Mirror scripts/run_coverage.sh's binary discovery so we cover the same
# surface CI does. Without the non-test executable / loadable-module
# passes below, llvm-cov sees only test binaries — coverage data from
# CLI shell-out tests (cmd_coverage.cpp, cmd_loop.cpp, etc.) never
# propagates, and any first-party file exercised end-to-end through
# pulp-cli / pulp-standalone / pulp-inspect is silently dropped from
# the diff-cover gate. See issue #919.
BINARIES=()

# 1. Test executables — primary coverage drivers. Keep them before
#    archive-only coverage maps so files linked into both a static
#    archive and a test binary keep the executed test binary's counters.
#
# 2. First-party static archives below still expose every instrumented TU
#    when no test transitively links it.
while IFS= read -r f; do BINARIES+=("-object" "$f"); done < <(
    find "${BUILD_DIR}/test" -maxdepth 2 -type f -perm -u+x \
        ! -name '*.cmake' ! -name '*.txt' 2>/dev/null || true
)

# 2. First-party static archives — expose every instrumented TU even
#    when no test transitively links it. `pulp-*.lib` covers Windows
#    where clang-cl emits MSVC-style archives.
while IFS= read -r f; do BINARIES+=("-object" "$f"); done < <(
    find "${BUILD_DIR}" -type f \
        \( -name 'libpulp-*.a' -o -name 'pulp-*.lib' \) \
        2>/dev/null || true
)

# 3. First-party non-test executables — CLI, standalone host, inspector.
#    These are the targets shell-out tests actually invoke; without them
#    cmd_coverage.cpp et al. never accumulate coverage.
while IFS= read -r f; do BINARIES+=("-object" "$f"); done < <(
    find "${BUILD_DIR}/tools" "${BUILD_DIR}/inspect" \
        -maxdepth 3 -type f -perm -u+x \
        ! -name '*.cmake' ! -name '*.txt' ! -name '*.o' \
        2>/dev/null || true
)

# 4. Loadable first-party modules under bindings/ that execute
#    instrumented code under test (Python smoke target etc.).
while IFS= read -r f; do BINARIES+=("-object" "$f"); done < <(
    find "${BUILD_DIR}/bindings" -type f \
        \( -name 'pulp*.so' -o -name 'pulp*.pyd' -o -name 'pulp*.dylib' \) \
        ! -path "${BUILD_DIR}/bindings/python/*" \
        2>/dev/null || true
)

if [ "${#BINARIES[@]}" -eq 0 ]; then
    echo "[local_diff_cover] no binaries found under ${BUILD_DIR}" >&2
    exit 1
fi

# ── Pre-flight probe to drop unloadable archives (#566 pattern) ────────────
PROBED=()
prev=""
for tok in "${BINARIES[@]}"; do
    if [[ "${prev}" == "-object" ]]; then
        if llvm-cov report --num-threads=1 -object="${tok}" -instr-profile="${PROFDATA}" \
                >/dev/null 2>&1; then
            PROBED+=("-object" "${tok}")
        fi
    fi
    prev="${tok}"
done
BINARIES=("${PROBED[@]}")
if [ "${#BINARIES[@]}" -eq 0 ]; then
    echo "[local_diff_cover] pre-flight left zero loadable -object entries" >&2
    exit 1
fi

# ── Generate Cobertura XML via lcov_cobertura.py ───────────────────────────
# Same pipeline scripts/run_coverage.sh uses — `llvm-cov export --format=lcov`
# then the vendored lcov_cobertura.py converter.
#
# Issue #1058: `llvm-cov export --format=lcov` is not gcov-aware and does NOT
# honor `LCOV_EXCL_START` / `LCOV_EXCL_STOP` markers in source. Without the
# `lcov --remove` pass below, those markers are silently documentation-only
# and excluded ranges still appear as Missing in diff-cover output. We pipe
# through `lcov --remove <raw> '*'` (which exercises lcov's gcov parser
# WITHOUT actually removing any files via the wildcard) so excluded ranges
# get stripped before the Cobertura conversion. Falls back to a straight
# copy + warning when `lcov` isn't installed (CI / Linux dev machines often
# lack it) so the existing pipeline keeps working with the prior behavior.
COVERAGE_IGNORE_REGEX='(^|/)(_deps|external|test|[Cc]atch2|build|build-cov|build-coverage|examples|fetchcontent-src|sandbox-e2e)/'
RAW_LCOV_FILE="${BUILD_DIR}/coverage/coverage.raw.lcov"
LCOV_FILE="${BUILD_DIR}/coverage/coverage.lcov"
COBERTURA_XML="${BUILD_DIR}/coverage.cobertura.xml"
LCOV_COBERTURA="${REPO_ROOT}/tools/scripts/lcov_cobertura.py"

if [ ! -f "${LCOV_COBERTURA}" ]; then
    echo "[local_diff_cover] missing converter: ${LCOV_COBERTURA}" >&2
    exit 1
fi

echo "=== llvm-cov export → LCOV ==="
llvm-cov export --format=lcov --num-threads=1 \
    "${BINARIES[@]}" \
    -instr-profile="${PROFDATA}" \
    -ignore-filename-regex="${COVERAGE_IGNORE_REGEX}" \
    > "${RAW_LCOV_FILE}"

echo "=== LCOV → LCOV (honor LCOV_EXCL markers via lcov --filter region) ==="
if command -v lcov >/dev/null 2>&1; then
    # The dummy `--remove` pattern matches no real source path, so the
    # remove step is a no-op file-wise; what we actually want is the
    # source-aware re-read triggered by `--filter region`, which scans
    # the SF: source files for LCOV_EXCL_START/STOP and drops the
    # excluded line ranges. `--ignore-errors unused` keeps the dummy
    # pattern from being a fatal error in lcov 2.x. If the lcov binary
    # is too old to recognize `--filter region` (lcov 1.x), fall back
    # to a straight copy and print a hint.
    if ! lcov --remove "${RAW_LCOV_FILE}" '/__pulp_unmatched__/*' \
              --output-file "${LCOV_FILE}" --parallel 1 \
              --filter region \
              --ignore-errors unused \
              --rc branch_coverage=1 \
              >/dev/null 2>&1; then
        cp "${RAW_LCOV_FILE}" "${LCOV_FILE}"
        echo "[local_diff_cover] WARN: lcov --filter region failed; falling back to raw .lcov" >&2
        echo "[local_diff_cover]       (LCOV_EXCL markers will not be honored — needs lcov >= 2.0)" >&2
    fi
else
    cp "${RAW_LCOV_FILE}" "${LCOV_FILE}"
    echo "[local_diff_cover] note: lcov not installed — LCOV_EXCL markers won't be honored." >&2
    echo "[local_diff_cover] install with: brew install lcov  /  sudo apt install lcov" >&2
fi

echo "=== LCOV → Cobertura XML ==="
python3 "${LCOV_COBERTURA}" "${LCOV_FILE}" \
    --output "${COBERTURA_XML}" \
    --base-dir "${REPO_ROOT}"

# ── Run diff-cover ──────────────────────────────────────────────────────────
if [ ${#DIFF_COVER_EXCLUDE_ARGS[@]} -gt 0 ]; then
    echo "=== diff-cover (--compare-branch=${COMPARE_BRANCH} --fail-under=${THRESHOLD} excludes=${#DIFF_COVER_EXCLUDE_ARGS[@]}) ==="
else
    echo "=== diff-cover (--compare-branch=${COMPARE_BRANCH} --fail-under=${THRESHOLD}) ==="
fi
mkdir -p "$(dirname "${HTML_REPORT}")"
set +e
python3 -m diff_cover.diff_cover_tool \
    "${COBERTURA_XML}" \
    --compare-branch="${COMPARE_BRANCH}" \
    --fail-under="${THRESHOLD}" \
    "${DIFF_COVER_EXCLUDE_ARGS[@]}" \
    --html-report="${HTML_REPORT}"
rc=$?
set -e

if [ "${rc}" -eq 0 ]; then
    final_identity="$(coverage_build_identity)"
    if [ "${final_identity}" != "${COVERAGE_BUILD_IDENTITY_START}" ]; then
        echo "[local_diff_cover] worktree changed during coverage; refusing to publish mixed evidence" >&2
        exit 2
    fi
    identity_tmp="${BUILD_ID_FILE}.tmp.$$"
    printf '%s\n' "${final_identity}" > "${identity_tmp}"
    mv -f "${identity_tmp}" "${BUILD_ID_FILE}"
    echo ""
    echo "[local_diff_cover] OK — diff coverage at or above ${THRESHOLD}%."
    echo "[local_diff_cover] HTML report: ${HTML_REPORT}"
    exit 0
fi

widen_if_likely "diff coverage fell short of ${THRESHOLD}%"

echo ""
echo "[local_diff_cover] FAIL — diff coverage below ${THRESHOLD}%."
echo "[local_diff_cover] HTML report: ${HTML_REPORT}"
if [ -n "${SELECTED_TESTS_FILE}" ]; then
    echo "[local_diff_cover] This was a FOCUSED run (plan: ${DIFF_COVER_PLAN_FILE}). A test that reaches"
    echo "[local_diff_cover] the change only through an undeclared runtime path is not selected;"
    echo "[local_diff_cover] confirm with the whole suite: PULP_DIFF_COVER_SELECT=all"
fi
echo "[local_diff_cover] To bypass for this push: PULP_SKIP_DIFF_COVER=1"
exit 1
