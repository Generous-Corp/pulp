#!/usr/bin/env bash
# gates.sh — fast pre-push safety net for the cheap CI gates.
#
# Naming: aligned with Shipyard's planned `shipyard gates` subcommand.
# Avoids collision with Shipyard's existing `preflight` namespace,
# which is exclusively about SSH backend reachability checks.
#
# Runs the cheap, offline gates. Most are the same checks
# `.githooks/pre-push` runs in `--mode=report`; a few self-test lanes
# (deps-audit, worktree-lineage, shared-cache, setup.sh) run only here,
# so a green gates.sh is a superset of the hook's fast half, never a
# subset of it:
#   - skill-sync (catches missing SKILL.md updates for mapped paths)
#   - SDK public headers, exact copies, test directories and registered policy
#   - skill-path-map lint (the map's own rules match real files, validate
#     against its schema, and don't quietly widen a subsystem claim)
#   - version-bump (catches feat:/fix: PRs without a chore: bump versions commit)
#   - yoga-oracle lockstep (the web-compat Yoga oracle matches the Yoga pin)
#   - compat-sync (mapped compat paths require matrix/docs/tests or a skip trailer)
#   - config-doc (mapped config surfaces require their guide doc or a skip trailer)
#   - compat-aggregate (compat.json stays byte-identical to compat/ parts)
#   - node-ABI (Processor/PluginSlot virtual methods are append-only)
#   - hotspot-size (known refactor hotspots must not exceed frozen LOC baselines)
#   - planning-gitlink (no accidental `planning` submodule pointer bump)
#   - vellum export event + unit header lists (an exported path edited without
#     a vellum_inherits decision, or a public header under core/runtime, canvas,
#     events, platform or simd missing from its PULP_*_UNIT_HEADERS list: the
#     exact event JSON or list line is printed; --fix-export-event writes it)
#   - vellum-watch (a range touching a watched capability-family path owes a
#     committed watch event, and one touching a transferred-slice path owes a
#     committed change event; prints the exact event JSON to add)
#   - gpu-handoff-pin (a pinned gpu-vellum-handoff path changed without the
#     ledger being refreshed in the same range)
#   - gpu-ledger-sentinel (the pulp-gpu-ledger merge driver resolved a ledger
#     collision and the result was never regenerated)
#   - silent-revert (no byte-exact undo of a recently-landed commit)
#   - deps-audit (catches DEPENDENCIES.md / NOTICE.md drift, and checks the
#     attribution text against the license files actually on disk)
#   - deps-audit self-tests (tools/deps/test_audit.py — the coverage lane runs
#     them behind continue-on-error, so nothing enforced them)
#   - vendored-patch verifier (tools/deps/check_patches.py: each vendored file
#     minus its recorded patches equals upstream, so an unrecorded edit fails)
#   - dead-test guard (every test source under test/ is named by a CMake file)
#   - examples index guard (examples/README.md lists every examples/ directory once)
#   - worktree-lineage self-tests (continuity metadata cannot silently rot)
#   - codecov-config (codecov.yml flags/components mirror the live core/* tree
#     with no double-counts, and its ignore list mirrors diff_cover_excludes)
#   - framework-neutrality (Pulp's own source names no other framework, and
#     adopts none of their class names into its API)
#   - sequencer-exposure (the cross-surface exposure ledger stays schema-valid,
#     its released evidence still resolves, and removed rows keep tombstones)
#   - negative-capability (every authorable playback-compile refusal carries a
#     written reason and an owner, and no allowlist entry outlives its raise)
#   - ctest label-exclusion (no Catch2 suite is registered only behind a label
#     that both the required gate and the coverage lane drop)
#   - the required sync job's own commands (every `python3 <script>` command of
#     `Enforce version & skill sync` that no block here runs: docs-sync,
#     screenshot-sync, release-tag report, CLI/MCP parity, source contracts and
#     the gate-script fixture tests; read from version-skill-check.yml so a new
#     step reaches this script. tools/ci/sync_job_parity.json names the rest)
#   - drift-fast (the required `drift-fast` job's selection,
#     tools/ci/drift_fast.json: the pr-fast tier plus its named tests; a test
#     that needs a configured build is listed NOT CHECKED, as the job lists it)
#   - script-test inputs (test/ctest_script_inputs/ matches the ctest
#     inventory for scripts the diff touches; configures build-gate, no
#     compile, when no current build exists — PULP_GATES_NO_CONFIGURE=1 opts out;
#     the changed-surface families check fails rather than NOT CHECKED when it
#     cannot run on a change to a script, skill doc or generated file)
#   - consumption census (docs/status/consumption-profiles.json lists every
#     public header under an exported include root; a header added, deleted or
#     renamed, or a CMake change, runs `consumption_census.py --check` in the
#     same lane and prints the --write command on drift)
#
# Does NOT run:
#   - local diff-coverage (slow — builds the cov target, hits ring crate
#     compile failures on macOS, eats ~10 minutes). Use
#     `tools/scripts/local_diff_cover.sh` directly when you need it.
#   - build / test targets (the agent/developer should already be running
#     these in their dev loop).
#
# Why this script exists: the pre-push hook already runs all of these
# gates, but the bypass env vars are easy to
# misuse — `PULP_SKIP_PREPUSH=1` (nuclear) skips skill-sync along with
# diff-cover, even though skill-sync is fast and catches real problems.
# Running gates.sh BEFORE git push gives you the skill-sync /
# version-bump signal without needing to push (which then triggers a
# 15-30 min CI roundtrip if a gate fails). Surgical alternative to
# `PULP_SKIP_PREPUSH=1`.
#
# Usage:
#     ./tools/scripts/gates.sh                     # uses origin/main as base
#     ./tools/scripts/gates.sh main                # custom base
#     ./tools/scripts/gates.sh --bootstrap         # also install what preflight finds missing
#     ./tools/scripts/gates.sh --require-compiles # exit 75 if host policy refuses a compiled diff
#     ./tools/scripts/gates.sh --local-only       # leave covered suites to required CI
#     ./tools/scripts/gates.sh --keep-going       # run the long stages even after a quick check failed
#     PULP_GATES_BASE=develop ./tools/scripts/gates.sh
#     ./tools/scripts/gates.sh --rerun-failed build/gates-last-run.json
#
# Exit codes:
#   0 — all gates pass
#   1 — one or more gates failed; output above shows which
#   2 — internal error (script couldn't find the gate tools)
#  75 - --require-compiles needs a host that allows compiles

set -u

# Short `pulp` commands started by tests would each ask GitHub for the latest
# release, without a token (see the build job in .github/workflows/build.yml).
export PULP_UPDATE_CHECK_DISABLED=1

ROOT="$(git rev-parse --show-toplevel 2>/dev/null)"
if [ -z "$ROOT" ]; then
    echo "gates.sh: not in a git working tree" >&2
    exit 2
fi
cd "$ROOT" || exit 2

# A rerun is handled before preflight and all other gates. The helper validates
# the exact HEAD and refuses any non-timeout failure.
rerun_summary=""
next_args=()
while [ "$#" -gt 0 ]; do
    case "$1" in
        --rerun-failed)
            [ "$#" -ge 2 ] || { echo "gates.sh: --rerun-failed needs a summary file" >&2; exit 2; }
            rerun_summary="$2"
            shift 2 ;;
        *) next_args+=("$1"); shift ;;
    esac
done
if [ -z "$rerun_summary" ] && [ -n "${PULP_GATES_RERUN_FAILED:-}" ]; then
    rerun_summary="$PULP_GATES_RERUN_FAILED"
fi
if [ -n "$rerun_summary" ]; then
    exec "${PYTHON:-python3}" "$ROOT/tools/scripts/gates_rerun_failed.py" "$rerun_summary" --repo-root "$ROOT"
fi
if [ "${#next_args[@]}" -gt 0 ]; then
    set -- "${next_args[@]}"
else
    set --
fi

# Every prerequisite is checked once, up front, and reported as one list with
# its fix command (gates_preflight.py); --bootstrap also performs the safe
# fixes. PULP_GATES_SKIP_PREFLIGHT=1 skips it and is listed as NOT CHECKED.
gates_bootstrap_args=()
gates_positional=()
require_compiles=0
local_only=0
keep_going=0
for gates_arg in "$@"; do
    case "$gates_arg" in
        --bootstrap) gates_bootstrap_args+=(--bootstrap) ;;
        --require-compiles) require_compiles=1 ;;
        --local-only) local_only=1 ;;
        --keep-going) keep_going=1 ;;
        *) gates_positional+=("$gates_arg") ;;
    esac
done
set -- ${gates_positional[@]+"${gates_positional[@]}"}
BASE="${1:-${PULP_GATES_BASE:-origin/main}}"

# stage-timing begin
# Timing only: these helpers never change what runs or the exit code. Each run
# appends JSON lines to build/gates-stages/<run id>.jsonl: run_start, one
# stage_start before and one stage_end after every stage, then run_end. A killed
# run keeps every line written so far, so a stage_start without its stage_end
# names the stage that was running. Pure bash (3.2 too): PYTHON is not yet chosen
# when the first stage starts.
stage_log=""
stage_open=""
stage_note=""
stage_table=""
stage_summary_printed=0

stage_now() {
    local now="${EPOCHREALTIME:-}" frac
    if [ -z "$now" ]; then
        if command -v python3 >/dev/null 2>&1; then
            now="$(python3 -c 'import time; print("%.3f" % time.time())')"
        else
            now="$(date +%s).000"
        fi
    fi
    now="${now/,/.}"
    frac="${now#*.}000"
    stage_now_ms="${now%.*}${frac:0:3}"
    stage_now_iso="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
}

stage_secs() { printf '%d.%03d' "$(($1 / 1000))" "$(($1 % 1000))"; }

stage_write() {
    [ -n "$stage_log" ] || return 0
    printf '%s\n' "$1" >>"$stage_log" 2>/dev/null || stage_log=""
}

stage_counts() {
    stage_nfail=0
    [ -n "${failed_gates+x}" ] && stage_nfail=${#failed_gates[@]}
    stage_nnc=0
    if [ -n "${not_checked_log:-}" ] && [ -f "$not_checked_log" ]; then
        stage_nnc=$(($(grep -c "NOT CHECKED" "$not_checked_log")))
    fi
}

stage_run_start() {
    local dir="$ROOT/build/gates-stages" head base
    stage_now
    stage_run_start_ms="$stage_now_ms"
    stage_run_id="$(date -u +%Y%m%dT%H%M%SZ)-$$"
    head="$(git rev-parse --verify --quiet HEAD)"
    base="${BASE//[\"\\]/_}"
    if mkdir -p "$dir" 2>/dev/null; then
        stage_log="$dir/$stage_run_id.jsonl"
    fi
    stage_write "{\"type\":\"run_start\",\"run\":\"$stage_run_id\",\"head\":\"$head\",\"base\":\"$base\",\"started\":\"$stage_now_iso\"}"
    [ -z "$stage_log" ] || echo "gates: stage timings in $stage_log" >&2
}

# stage_begin NAME: ends the open stage, then starts NAME.
stage_begin() {
    stage_end
    stage_open="${1//[\"\\]/_}"
    stage_note=""
    stage_counts
    stage_start_nfail=$stage_nfail
    stage_start_nnc=$stage_nnc
    stage_now
    stage_start_ms="$stage_now_ms"
    stage_start_iso="$stage_now_iso"
    stage_write "{\"type\":\"stage_start\",\"run\":\"$stage_run_id\",\"stage\":\"$stage_open\",\"started\":\"$stage_start_iso\"}"
    echo "  [stage] start $stage_start_iso $stage_open" >&2
}

# stage_end [RESULT]: without RESULT it is read from what the stage recorded.
stage_end() {
    [ -n "$stage_open" ] || return 0
    local result="${1:-}" ms secs
    if [ -z "$result" ]; then
        stage_counts
        if [ "$stage_nfail" -gt "$stage_start_nfail" ]; then
            result=fail
        elif [ "$stage_nnc" -gt "$stage_start_nnc" ]; then
            result=not_checked
        else
            result="${stage_note:-pass}"
        fi
    fi
    stage_now
    ms=$((stage_now_ms - stage_start_ms))
    [ "$ms" -ge 0 ] || ms=0
    secs="$(stage_secs "$ms")"
    stage_write "{\"type\":\"stage_end\",\"run\":\"$stage_run_id\",\"stage\":\"$stage_open\",\"started\":\"$stage_start_iso\",\"ended\":\"$stage_now_iso\",\"duration_s\":$secs,\"result\":\"$result\"}"
    echo "  [stage] end   $stage_now_iso $stage_open: $result in ${secs}s" >&2
    stage_table="$stage_table$ms $result $stage_open"$'\n'
    stage_open=""
}

stage_summary() {
    [ "$stage_summary_printed" -eq 0 ] && [ -n "$stage_table" ] || return 0
    stage_summary_printed=1
    local ms result name
    echo "" >&2
    echo "gates: slowest stages (seconds, result, stage)" >&2
    printf '%s' "$stage_table" | sort -k1,1nr | head -n 5 |
        while read -r ms result name; do
            printf '  %10s  %-11s %s\n' "$(stage_secs "$ms")" "$result" "$name" >&2
        done
}

# EXIT trap. A stage still open here was cut short (signal or abort): every
# deliberate early exit ends its stage first.
stage_on_exit() {
    local rc="$1" result=passed
    [ "$rc" -eq 0 ] || result=failed
    if [ -n "$stage_open" ]; then
        result=interrupted
        stage_end interrupted
    fi
    stage_summary
    stage_now
    stage_write "{\"type\":\"run_end\",\"run\":\"$stage_run_id\",\"result\":\"$result\",\"ended\":\"$stage_now_iso\",\"duration_s\":$(stage_secs $((stage_now_ms - stage_run_start_ms)))}"
}
# stage-timing end

stage_run_start
trap 'stage_on_exit $?' EXIT

refresh_base() {
    if git remote get-url origin >/dev/null 2>&1 && ! git fetch --quiet origin main; then
        echo "gates.sh: could not refresh origin/main; refusing to validate a stale base" >&2
        stage_end fail
        exit 2
    fi
}

base_refreshed=0
early_compile_policy=unchecked
if [ "$require_compiles" -eq 1 ]; then
    stage_begin "compile host policy"
    source "$ROOT/tools/scripts/gate_host_policy.sh" || { stage_end fail; exit 2; }
    early_compile_policy=allowed
    if pulp_gate_host_builds_reserved; then
        early_compile_policy=reserved
        head_sha="$(git rev-parse --verify HEAD)" || { stage_end fail; exit 2; }
        if [ "${LANE_FINISHER_COMPILES_ATTESTED:-}" != "$head_sha" ]; then
            refresh_base
            base_refreshed=1
            pulp_gate_host_diff_needs_compiles "$BASE" "$head_sha"
            case "$?" in
                0)
                    echo "gates: NOT CHECKED: compiles; --require-compiles needs a host that allows compiles" >&2
                    stage_end not_checked
                    exit 75 ;;
                1) ;;
                *) echo "gates: could not determine whether the diff needs compiles" >&2; stage_end fail; exit 2 ;;
            esac
        fi
    fi
    stage_end
fi

stage_begin "gate python selection and deps"
if [ -f "$ROOT/tools/scripts/pick_yaml_python.sh" ]; then
    # shellcheck source=pick_yaml_python.sh
    source "$ROOT/tools/scripts/pick_yaml_python.sh"
    gates_python="$(pulp_pick_yaml_python)"
    # Preserve the configured PYTHON until bootstrap has tried it as a venv base.
    if [ "${gates_bootstrap_args[0]:-}" = "--bootstrap" ] && ! pulp_gate_python_has_deps "$gates_python"; then
        pulp_bootstrap_gate_python || { stage_end fail; exit 1; }
        gates_python="$(pulp_pick_yaml_python)"
    fi
    PYTHON="$gates_python"
fi
if [ -f "$ROOT/tools/scripts/gate_python_deps_check.py" ]; then
    "$PYTHON" "$ROOT/tools/scripts/gate_python_deps_check.py" || { _stage_rc=$?; stage_end fail; exit "$_stage_rc"; }
fi
stage_begin "preflight"
gates_preflight_skipped=0
if [ "${PULP_GATES_SKIP_PREFLIGHT:-}" = "1" ]; then
    gates_preflight_skipped=1
    stage_note=skipped
elif [ -f "$ROOT/tools/scripts/gates_preflight.py" ]; then
    "${PYTHON:-python3}" "$ROOT/tools/scripts/gates_preflight.py" --repo-root "$ROOT" \
        --base "$BASE" \
        ${gates_bootstrap_args[@]+"${gates_bootstrap_args[@]}"} || { _stage_rc=$?; stage_end fail; exit "$_stage_rc"; }
fi

stage_begin "base refresh"
[ "$base_refreshed" -eq 1 ] || refresh_base

PYTHON="${PYTHON:-python3}"

ci_covered_suites=""
if [ "$local_only" -eq 1 ]; then
    stage_begin "CI-covered suite selection"
    ci_covered_suites="$("$PYTHON" "$ROOT/tools/ci/ci_covered_suites.py" "$BASE")" || { stage_end fail; exit 2; }
fi

covered_by_required_ci() {
    local suite job
    while IFS=$'\t' read -r suite job; do
        if [ "$suite" = "$1" ]; then
            printf '%s: skipped: covered by required CI job %s\n' "$suite" "$job" >&2
            return 0
        fi
    done <<<"$ci_covered_suites"
    return 1
}

MERGE_TREE_SCRIPT_STATE="$ROOT/tools/scripts/merge_tree_script_state.py"
if [ -f "$MERGE_TREE_SCRIPT_STATE" ]; then
    stage_begin "merge-tree script state"
    # Exit 4 means a check did not run (a timeout on a loaded host): that is
    # not a pass, and it keeps its own code so it never reads as one.
    "$PYTHON" "$MERGE_TREE_SCRIPT_STATE" --repo-root "$ROOT" --base "$BASE" --head HEAD || {
        _merge_tree_rc=$?
        [ "$_merge_tree_rc" -eq 4 ] && echo "gates: ✗ NOT CHECKED — a merge-tree check did not run (see above); exit 4, not a pass." >&2
        if [ "$_merge_tree_rc" -eq 4 ]; then stage_end not_checked; else stage_end fail; fi
        exit "$_merge_tree_rc"
    }
    stage_end
fi

# A tartci host that carries the required gate VMs refuses the heavy local
# lanes (gate_host_policy.sh); the cheap gates below still run. The profile
# decides, not the hostname.
# shellcheck source=gate_host_policy.sh
source "$ROOT/tools/scripts/gate_host_policy.sh"
gate_host_builds_skipped=0
gate_host_skipped_what="compiles, a kept build-gate configure and diff-coverage"
# The build-free Python suites (source-selftest lanes, the sync job's fixture
# tests) still run on a gate host: they compile nothing, and both of the
# 2026-11-26 misses were suites of that kind. They run at nice 19, two at a
# time, each lane under a wall-time cap (PULP_GATES_GATE_HOST_CAP_S, default
# 600); a lane that hits the cap is listed NOT CHECKED, never passed.
# PULP_GATES_GATE_HOST_PYTHON=0 restores the old refusal, listed NOT CHECKED.
gate_host_python_lanes=1
gate_host_cap_s="${PULP_GATES_GATE_HOST_CAP_S:-600}"
gate_python_runner=()
gate_python_jobs=()
if [ -n "${LEASED_BUILD_ID:-}" ]; then gate_python_jobs=(--jobs 1); fi
if [ "${early_compile_policy:-unchecked}" = reserved ] ||
        { [ "${early_compile_policy:-unchecked}" = unchecked ] && pulp_gate_host_builds_reserved; }; then
    gate_host_builds_skipped=1
    if [ "${PULP_GATES_GATE_HOST_PYTHON:-1}" = "0" ]; then
        gate_host_python_lanes=0
        gate_host_skipped_what="$gate_host_skipped_what and the source-selftest suites (source-only, workflow-lint, pr-fast ctest, ctest-registered Python, sync-job fixtures)"
    else
        # nice 19 (no QoS clamp: run_capped.py says why), never above two concurrent suites (or the
        # operator's lower PULP_BUILD_JOBS), and no suite that compiles. There is
        # no tartci lease here: the configure-only lane takes one, these do not.
        gate_host_jobs=2
        case "${PULP_BUILD_JOBS:-}" in 1) gate_host_jobs=1 ;; esac
        gate_python_runner=("$PYTHON" "$ROOT/tools/scripts/run_capped.py" --seconds "$gate_host_cap_s" --nice 19 --)
        # A suite's time limit is sized for a CI runner. At nice 19 on a loaded host a passing
        # suite can need three times as long; the cap on the whole lane stays.
        gate_python_jobs=(--jobs "$gate_host_jobs" --no-compile --shared-host-labels --time-limit-scale 3)
    fi
    pulp_gate_host_skip_line "$gate_host_skipped_what" "tools/scripts/gates.sh $BASE"
fi

VBC="$ROOT/tools/scripts/version_bump_check.py"
SSC="$ROOT/tools/scripts/skill_sync_check.py"
SPML="$ROOT/tools/scripts/skill_path_map_lint.py"
SPC="$ROOT/tools/scripts/sdk_public_surface_check.py"
CSC="$ROOT/tools/scripts/compat_sync_check.py"
CDC="$ROOT/tools/scripts/config_doc_check.py"
CDC_MAP="$ROOT/tools/scripts/config_doc_map.json"
COMPAT_AGG="$ROOT/tools/scripts/compat_aggregate.py"
NAG="$ROOT/tools/scripts/node_abi_gate.py"
HSG="$ROOT/tools/scripts/hotspot_size_guard.py"
HSG_CFG="$ROOT/tools/scripts/hotspot_size_guard.json"
HFG="$ROOT/tools/scripts/header_fanout_guard.py"
HFG_CFG="$ROOT/tools/scripts/header_fanout_guard.json"
PGL="$ROOT/tools/scripts/planning_gitlink_guard.py"
GHP="$ROOT/tools/scripts/gpu_handoff_pin_freshness.py"
SRG="$ROOT/tools/scripts/silent_revert_guard.py"
GLS="$ROOT/tools/scripts/gpu_ledger_sentinel_check.py"
GPV="$ROOT/tools/scripts/hydrate_gpu_provenance_commits.py"
CFG="$ROOT/tools/scripts/versioning.json"
DEPS_AUDIT="$ROOT/tools/deps/audit.py"
MANIFEST_MIRRORS="$ROOT/tools/scripts/check_manifest_mirrors.py"
IMPORT_PROV="$ROOT/tools/scripts/check_import_provenance.py"
CODECOV_CFG_TEST="$ROOT/tools/scripts/test_codecov_config.py"
CODECOV_COMP_TEST="$ROOT/tools/scripts/test_codecov_components.py"
CODECOV_SURFACE_TEST="$ROOT/tools/scripts/test_coverage_surface_contract.py"
TERMS_LINT="$ROOT/tools/scripts/processing_model_terms_lint.py"
SINGLE_BACKEND_GUARD="$ROOT/tools/scripts/single_backend_guard.py"
CONFLICT_MARKER_GUARD="$ROOT/tools/scripts/conflict_marker_check.py"
LIVE_BUILD_CHECK="$ROOT/tools/scripts/live_build_check.py"
DESIGNATED_INIT_LINT="$ROOT/tools/scripts/designated_initializer_lint.py"
WIN32_INCLUDE_LINT="$ROOT/tools/scripts/win32_include_lint.py"
FOUNDATION_INCLUDE_LINT="$ROOT/tools/scripts/foundation_include_lint.py"
CORE_VELLUM_DIRECTION="$ROOT/tools/scripts/core_vellum_direction.py"
LEGACY_HOSTS_GUARD="$ROOT/tools/scripts/legacy_platform_hosts_guard.py"
SAFE_PATH_LINT="$ROOT/tools/scripts/safe_path_guard_lint.py"
TEXT_ENCODING_LINT="$ROOT/tools/scripts/text_encoding_lint.py"
PYTHON_FLOOR_SYNTAX="$ROOT/tools/scripts/python_floor_syntax_check.py"
FORK_GUARD="$ROOT/tools/scripts/scheduled_workflow_fork_guard_check.py"
FORK_RUNNER_GUARD="$ROOT/tools/scripts/fork_runner_guard_check.py"
SCHEDULE_BACKSTOP="$ROOT/tools/scripts/schedule_backstop_check.py"
THREAD_ASSERT_GUARD="$ROOT/tools/scripts/thread_assert_check.py"
UNBOUNDED_WAIT_LINT="$ROOT/tools/scripts/unbounded_wait_lint.py"
RAW_PID_PROBE_LINT="$ROOT/tools/scripts/raw_pid_probe_lint.py"
FORCED_RESTORE_LINT="$ROOT/tools/scripts/forced_restore_lint.py"
FRAMEWORK_NEUTRALITY="$ROOT/tools/scripts/framework_neutrality_check.py"
SHIPYARD_WATCHDOG_TEST="$ROOT/tools/scripts/test_shipyard_pr_watchdog.py"
SEQ_EXPOSURE="$ROOT/tools/scripts/sequencer_exposure_check.py"
NEG_CAPABILITY="$ROOT/tools/scripts/negative_capability_check.py"
LABEL_EXCLUSION="$ROOT/tools/scripts/ctest_label_exclusion_guard.py"
CLOCK_IN_TESTS="$ROOT/tools/scripts/clock_in_tests_lint.py"
PYTHON_TEST_ENTRYPOINT_LINT="$ROOT/tools/scripts/python_test_entrypoint_lint.py"
VELLUM_HINT="$ROOT/tools/scripts/vellum_watch_preflight.py"
VELLUM_BOUNDARY="$ROOT/tools/scripts/vellum_boundary_lint.py"
CLEAN_OUTPUT_LINT="$ROOT/tools/ui-build/lint/clean_output_lint.py"
CLEAN_OUTPUT_CORPUS="$ROOT/tools/ui-build/lint/fixtures/generated"
CAPABILITY_CONTRACT="$ROOT/tools/scripts/agent_capability_manifest.py"

if [ ! -f "$VBC" ] || [ ! -f "$SSC" ] || [ ! -f "$CFG" ]; then
    echo "gates.sh: gate scripts not found (expected at tools/scripts/)" >&2
    exit 2
fi

# PR title detection (the sync job's release-tag report reads it). Mirrors how
# the CI workflow sets GITHUB_PR_TITLE. Local-only nuance: if the branch has
# NO commits ahead of base, the tip commit IS the base commit, and using
# its subject would falsely trip the gate when the base happens to be a
# fix:/feat: merge. So we only synthesize a title from the FIRST commit
# ON THIS BRANCH (which is what the PR title will most likely match).
# If no commits are ahead, leave the title empty — the gate is then a
# no-op for the local run, and the pre-push hook / CI will still enforce
# it from the real PR title once you actually open one.
if [ -z "${GITHUB_PR_TITLE:-}" ]; then
    first_branch_commit="$(git rev-list --reverse "$BASE..HEAD" 2>/dev/null | head -1)"
    if [ -n "$first_branch_commit" ]; then
        GITHUB_PR_TITLE="$(git log -1 --pretty=%s "$first_branch_commit" 2>/dev/null || echo "")"
    else
        GITHUB_PR_TITLE=""
    fi
    export GITHUB_PR_TITLE
fi

fail=0
failed_gates=()
gate_fail() { fail=1; failed_gates+=("$1"); }
# Every suite a lane could not run locally, collected for the summary.
not_checked_log="$(mktemp "${TMPDIR:-/tmp}/pulp-gates-not-checked.XXXXXX")"
ctest_failure_log="$(mktemp "${TMPDIR:-/tmp}/pulp-gates-ctest-failures.XXXXXX")"
ctest_failure_recording_error_log="$(mktemp "${TMPDIR:-/tmp}/pulp-gates-ctest-recording-errors.XXXXXX")"
record_ctest_failures() {
    local suite="$1" log="$2" ctest_rc="$3" line payload name status result
    local recorded_count=0 summary_count="" error=""
    local failure_pattern='^[[:space:]]*[0-9]+/[0-9]+[[:space:]]+Test[[:space:]]+#[0-9]+:[[:space:]]+(.*)$'
    local summary_pattern='^[[:space:]]*[0-9]+% tests passed, ([0-9]+) tests failed out of [0-9]+[[:space:]]*$'
    local timeout_pattern='^\*\*\*Timeout[[:space:]]+[0-9]+(\.[0-9]+)?[[:space:]]+sec[[:space:]]*$'
    while IFS= read -r line || [ -n "$line" ]; do
        if [[ "$line" =~ $summary_pattern ]]; then
            [ -z "$summary_count" ] || error="found multiple CTest summaries"
            summary_count="${BASH_REMATCH[1]}"
        fi
        [[ "$line" =~ $failure_pattern ]] || continue
        payload="${BASH_REMATCH[1]}"
        case "$payload" in
            *'***'*) ;;
            *) continue ;;
        esac
        name="${payload%%\*\*\**}"
        result="${payload#"$name"}"
        case "$name" in
            *'Subprocess aborted') name="${name%Subprocess aborted}" ;;
        esac
        name="$(printf '%s' "$name" | sed 's/[.[:space:]]*$//')"
        [ -n "$name" ] || continue
        status=failed
        if [[ "$result" =~ $timeout_pattern ]]; then
            status=timeout
        fi
        printf '%s\t%s\t%s\n' "$suite" "$status" "$name" >>"$ctest_failure_log"
        recorded_count=$((recorded_count + 1))
    done <"$log"
    if [ "$ctest_rc" -ne 0 ]; then
        if [ -z "$summary_count" ]; then
            error='exited without an "N tests failed out of M" summary'
        elif [ "$recorded_count" -ne "$summary_count" ]; then
            error="reported $summary_count failed tests but recorded $recorded_count"
        fi
        if [ -n "$error" ]; then
            printf '%s: %s. Run the full gates.\n' "$suite" "$error" | tee -a "$ctest_failure_recording_error_log" >&2
        fi
    fi
}
if [ "$gates_preflight_skipped" -eq 1 ]; then
    echo "[preflight] NOT CHECKED: prerequisites (PULP_GATES_SKIP_PREFLIGHT=1); a gate below can fail on a missing SDK, package, merge driver or history" >>"$not_checked_log"
fi
if [ "$gate_host_builds_skipped" -eq 1 ]; then
    # Listed in the summary, so the verdict reads "not a full pass" here.
    echo "[gate-host] NOT CHECKED: $gate_host_skipped_what — refused on this gate host (TARTCI_ROLE=${PULP_GATE_HOST_ROLE:-unknown}); run tools/scripts/gates.sh $BASE on a TARTCI_ROLE=light host (m1) or a disposable VM" >>"$not_checked_log"
fi
trap 'stage_on_exit $?; rm -f "$not_checked_log" "$ctest_failure_log" "$ctest_failure_recording_error_log"' EXIT

# yaml-guard begin
# A gate whose checker imports PyYAML runs only when "$PYTHON" has it. Without
# it the checker dies on ModuleNotFoundError, which reads as a red gate that is
# not about the change. Say so by name and list the gate NOT CHECKED (CI runs
# it); never pass it silently and never fail it. Returns 0 when it skipped.
yaml_unavailable() {
    if "$PYTHON" -c "import yaml" >/dev/null 2>&1; then
        return 1
    fi
    echo "  $1: NOT CHECKED (PyYAML is not installed for $PYTHON; CI enforces it)." >&2
    echo "[$1] NOT CHECKED: PyYAML is not installed for $PYTHON (CI runs it); install it or set PYTHON to an interpreter that has it" >>"$not_checked_log"
    return 0
}
# yaml-guard end

echo "gates: base = $BASE" >&2

# First, because it takes seconds and the exact check runs minutes later
# ("generated test manifests" below, which stays the authority). It fails only
# for a script the change maps or unmaps, as that stage and the pre-push hook
# do, and prints the command that regenerates the files.
SURFACE_FAMILIES="$ROOT/tools/scripts/changed_surface_script_families.py"
if [ -f "$SURFACE_FAMILIES" ]; then
    echo "" >&2
    stage_begin "changed-surface families, quick prediction"
    echo "▸ changed-surface script families, quick prediction (no build)" >&2
    # Exit 2 means that it could not predict: the later stage decides then.
    families_rc=0
    "$PYTHON" "$SURFACE_FAMILIES" --repo-root "$ROOT" --static --base "$BASE" >&2 || families_rc=$?
    if [ "$families_rc" -eq 1 ]; then
        gate_fail "changed-surface script families"
    fi
fi

echo "" >&2
stage_begin "shipyard PR stall-watchdog self-tests"
echo "▸ shipyard PR stall-watchdog self-tests" >&2
if ! "$PYTHON" "$SHIPYARD_WATCHDOG_TEST"; then
    gate_fail "shipyard PR stall-watchdog self-tests"
fi

# ── 0. host-vitals (ADVISORY) ──────────────────────────────────────────────
# A pushing developer/agent on a self-hosted CI host is often the SAME machine
# that runs the required macos gate. If that host is shedding memory (jetsam) or
# at critical pressure, piling a foreground build/ship on top risks an unclean
# reboot that kills the in-flight CI job. This banner surfaces that BEFORE the
# push so you can ship via GitHub-native auto-merge (survives a restart) instead
# of a foreground watch. Advisory only — it never changes the exit code.
HOST_VITALS="$ROOT/tools/scripts/host_vitals.sh"
if [ -x "$HOST_VITALS" ]; then
    echo "" >&2
    stage_begin "host-vitals (advisory)"
    echo "▸ host-vitals (advisory)" >&2
    vitals_out="$("$HOST_VITALS" 2>/dev/null)"; vitals_code=$?
    echo "  $vitals_out" >&2
    if [ "$vitals_code" -ge 20 ]; then
        echo "  ⚠︎ host is CRITICAL — prefer 'shipyard pr' / GitHub auto-merge over a" >&2
        echo "    foreground watch, and shed idle load (RepoPrompt/Figma/MCP) before builds." >&2
    fi
fi

# ── 0b. shipyard-local mac routing (ADVISORY) ──────────────────────────────
# The required `macos` check is posted ONLY by the local self-hosted runner.
# A `[targets.mac]` override in the gitignored .shipyard.local/config.toml can
# silently route that lane to a cloud provider, and the failure looks like a
# hang, not a misconfiguration: shipyard watches a redundant cloud run and
# times out at 3600s while the required check never appears. Surfacing it here
# costs a millisecond and saves an hour. Read-only and advisory — a deliberate
# cloud macOS lane is legitimate, and this must never strand a push.
SHIPYARD_LOCAL="$ROOT/tools/scripts/shipyard_local_check.py"
if [ -f "$SHIPYARD_LOCAL" ]; then
    echo "" >&2
    stage_begin "shipyard-local mac routing (advisory)"
    echo "▸ shipyard-local mac routing (advisory)" >&2
    if "$PYTHON" "$SHIPYARD_LOCAL" --repo-root "$ROOT"; then
        echo "  mac → local self-hosted runners (required 'macos' check will post)." >&2
    fi
fi

# ── 0c. vellum watch-event gate ────────────────────────────────────────────
# The required `Vellum freeze` / `Vellum trusted freeze` checks demand a
# hand-authored watch event when a change touches one of the pinned
# capability-family path globs — and the trigger is PATHS, not intent, so a
# one-line edit under e.g. `tools/import-design/**` qualifies with nothing in
# the diff to warn you. As an advisory hint this still cost three pull requests
# a CI round trip each on 2026-10-02, so an owed event now FAILS here and the
# script prints the exact event JSON to commit (or writes it with
# `--write-event --rationale "..."`). Only a positive "event owed" verdict
# (exit 10) fails; "no verdict" (20) never does. The trusted-root CI run stays
# the authority — a local refusal can only stop what CI would also refuse.
# `--inventories` also runs the freeze job's inventory verifiers (cut manifest,
# ownership projection, tooling disposition) and prints the regenerate command
# for a stale one (exit 11), or names the interpreter when a verifier cannot
# run at all, e.g. without PyYAML (exit 13). It also runs the job's change-event checker,
# `vellum_freeze_check.py`: a touched path in a transferred slice of
# `.github/vellum-ownership.json` owes a `.github/vellum-change-events/` event,
# and the script prints that JSON (or writes it with `--write-change-event
# --rationale "..."`) — exit 12.
if [ -f "$VELLUM_HINT" ]; then
    echo "" >&2
    stage_begin "vellum watch-event coverage"
    echo "▸ vellum watch-event coverage (merge-base $BASE..HEAD)" >&2
    "$PYTHON" "$VELLUM_HINT" --repo "$ROOT" --base "$BASE" --enforce --inventories
    vellum_rc=$?
    if [ "$vellum_rc" -eq 10 ] || [ "$vellum_rc" -eq 11 ] || [ "$vellum_rc" -eq 12 ] ||
       [ "$vellum_rc" -eq 14 ] || [ "$vellum_rc" -eq 15 ]; then
        gate_fail "vellum watch-event coverage"
    elif [ "$vellum_rc" -eq 13 ]; then
        echo "[vellum-inventories] NOT CHECKED: a freeze-inventory verifier could not run under $PYTHON (exit 13, named above); CI runs it" >>"$not_checked_log"
    fi
fi

# ── 0d. extractable UI package boundary ────────────────────────────────────
# Keep the importer/compiler/SDK portable for the eventual Vellum extraction:
# package source may include only public Pulp view headers, and core/view may
# not reach back into an extractable package.  This is source-only and needs no
# configured build, so run it in the same cheap gate as the watch preflight.
if [ ! -f "$VELLUM_BOUNDARY" ]; then
    stage_begin "Vellum extractable-package boundary"
    echo "gates: Vellum boundary linter is missing: $VELLUM_BOUNDARY" >&2
    gate_fail "Vellum extractable-package boundary"
else
    echo "" >&2
    stage_begin "Vellum extractable-package boundary"
    echo "▸ Vellum extractable-package boundary" >&2
    if ! "$PYTHON" "$VELLUM_BOUNDARY"; then
        gate_fail "Vellum extractable-package boundary"
    fi
fi

# ── 0e. clean-output source fixture ────────────────────────────────────────
# Exercise the reusable importer-output lint in the cheap gate against both the
# small semantic fixture and the captured generated-output corpus. The linter
# is fail-closed for both a missing and an empty source root, so invoke it even
# when either checked-in root has disappeared. A conditional directory check
# would turn that omission into a silent green gate. The companion unittest
# plants every lint class and the missing/empty negative controls.
if [ ! -f "$CLEAN_OUTPUT_LINT" ]; then
    stage_begin "clean-output source root"
    echo "gates: clean-output linter is missing: $CLEAN_OUTPUT_LINT" >&2
    gate_fail "clean-output source root"
else
    for clean_output_root in \
        "$ROOT/tools/ui-build/lint/fixtures/clean" \
        "$CLEAN_OUTPUT_CORPUS"; do
        echo "" >&2
        stage_begin "clean-output source root: ${clean_output_root##*/}"
        echo "▸ clean-output source root: $clean_output_root" >&2
        clean_output_args=("$clean_output_root")
        if [ "$clean_output_root" = "$CLEAN_OUTPUT_CORPUS" ]; then
            clean_output_args+=(--manifest "$CLEAN_OUTPUT_CORPUS/manifest.json")
        fi
        if ! "$PYTHON" "$CLEAN_OUTPUT_LINT" "${clean_output_args[@]}"; then
            gate_fail "clean-output source root"
        fi
    done
fi

# ── 1. skill-sync ──────────────────────────────────────────────────────────
echo "" >&2
stage_begin "skill-sync check"
echo "▸ skill-sync check" >&2
if ! "$PYTHON" "$SSC" --base "$BASE" --config "$CFG" --mode=report; then
    gate_fail "skill-sync check"
fi

# ── 1a. SDK public-surface policy ─────────────────────────────────────────
# Use the same committed range as the required workflow.
echo "" >&2
stage_begin "SDK public-surface policy"
echo "▸ SDK public-surface policy" >&2
if ! "$PYTHON" "$SPC" --root "$ROOT" --base "$BASE" --candidate HEAD; then
    gate_fail "SDK public-surface policy"
fi

# ── 1b. skill-path-map lint ────────────────────────────────────────────────
# skill-sync above is only as good as the map it reads. A pattern that matches
# no tracked file reports nothing, which is indistinguishable from a clean run —
# three sat on main unnoticed, including one pointing inside the `planning`
# submodule, whose paths never appear in a superproject diff at all. Whole-tree
# for the rules that catch rot the tree drifted into, diff-scoped for the one
# that catches a claim being widened. Sub-second, pure stdlib.
if [ -f "$SPML" ]; then
    echo "" >&2
    stage_begin "skill-path-map lint"
    echo "▸ skill-path-map lint (patterns match real files; map matches its schema)" >&2
    if ! "$PYTHON" "$SPML" --base "$BASE" --mode=report; then
        gate_fail "skill-path-map lint"
    fi
fi

# ── 2. version-bump ────────────────────────────────────────────────────────
echo "" >&2
stage_begin "version-bump check"
echo "▸ version-bump check (fix:/feat: titles require a chore: bump versions commit)" >&2
# CI's pull_request run passes --accept-intent-trailers here (a release-worthy PR
# declares `Version-Bump: <surface>=<level>` and the post-merge bot assigns the
# number). It is NOT paired with --require-bump-for-fix-feat: that flag accepts
# only a bump commit or a skip trailer, so it would fail an intent-only PR that
# CI passes (tools/ci/sync_job_parity.json pins this command to CI's).
if ! "$PYTHON" "$VBC" --base "$BASE" --config "$CFG" --mode=report \
        --accept-intent-trailers; then
    gate_fail "version-bump check"
fi

# ── 2c. yoga-oracle lockstep ──────────────────────────────────────
# The web-compat harness decides whether a CSS property is in scope by looking
# it up BY NAME in a hand-transcribed table of one Yoga release
# (tools/harness/oracles/yoga/yoga-supported.json); the adapter reports anything
# absent as out-of-scope rather than as a gap. Bumping the Yoga pin without
# re-transcribing that table therefore reclassifies every newly gained property
# as out-of-scope, and the compat numbers improve because the measurement went
# blind. Sub-second, offline, no build.
YOGA_ORACLE_PIN="$ROOT/tools/scripts/check_yoga_oracle_pin.py"
if [ -f "$YOGA_ORACLE_PIN" ]; then
    echo "" >&2
    stage_begin "yoga-oracle lockstep check"
    echo "▸ yoga-oracle lockstep check (compat oracle matches the Yoga pin)" >&2
    if ! "$PYTHON" "$YOGA_ORACLE_PIN"; then
        gate_fail "yoga-oracle lockstep check"
    fi
fi

# ── 3. compat-sync (optional — only if both files exist) ───────────────────
COMPAT_MAP="$ROOT/tools/scripts/compat_path_map.json"
if [ -f "$CSC" ] && [ -f "$COMPAT_MAP" ]; then
    echo "" >&2
    stage_begin "compat-sync check"
    echo "▸ compat-sync check" >&2
    if ! "$PYTHON" "$CSC" --base "$BASE" --mode=report --enforce; then
        gate_fail "compat-sync check"
    fi
fi

# ── 3b. config→doc drift ────────────────────────────────────────────────────
if [ -f "$CDC" ] && [ -f "$CDC_MAP" ]; then
    echo "" >&2
    stage_begin "config→doc drift check"
    echo "▸ config→doc drift check" >&2
    if ! "$PYTHON" "$CDC" --base "$BASE" --mode=report; then
        gate_fail "config→doc drift check"
    fi
fi

# ── 4. compat aggregate/part consistency ───────────────────────────────────
if [ -f "$COMPAT_AGG" ] && [ -f "$ROOT/compat.json" ] && [ -d "$ROOT/compat" ]; then
    echo "" >&2
    stage_begin "compat aggregate check"
    echo "▸ compat aggregate check" >&2
    if ! "$PYTHON" "$COMPAT_AGG" check; then
        gate_fail "compat aggregate check"
    fi
fi

# ── 5. node ABI virtual-order gate ─────────────────────────────────────────
if [ -f "$NAG" ]; then
    echo "" >&2
    stage_begin "node-ABI virtual-order check"
    echo "▸ node-ABI virtual-order check" >&2
    if ! "$PYTHON" "$NAG" --base "$BASE" --mode=report; then
        gate_fail "node-ABI virtual-order check"
    fi
fi

# ── 6. hotspot-size guard ──────────────────────────────────────────────────
if [ -f "$HSG" ] && [ -f "$HSG_CFG" ]; then
    echo "" >&2
    stage_begin "hotspot-size guard"
    echo "▸ hotspot-size guard" >&2
    if ! "$PYTHON" "$HSG" --base "$BASE" --config "$HSG_CFG" --mode=report \
            --require-ceiling-reduction; then
        gate_fail "hotspot-size guard"
    fi
fi

# ── 6a. header fan-out guard ────────────────────────────────────────────────
if [ -f "$HFG" ] && [ -f "$HFG_CFG" ]; then
    echo "" >&2
    stage_begin "header fan-out guard"
    echo "▸ header fan-out guard (no new umbrella include of a tracked header)" >&2
    if ! "$PYTHON" "$HFG" --base "$BASE" --config "$HFG_CFG" --mode=report; then
        gate_fail "header fan-out guard"
    fi
fi

# ── 6b. planning-gitlink guard ──────────────────────────────────────────────
if [ -f "$PGL" ]; then
    echo "" >&2
    stage_begin "planning-gitlink guard"
    echo "▸ planning-gitlink guard (no accidental submodule pointer bump)" >&2
    if ! "$PYTHON" "$PGL" --base "$BASE" --mode=report; then
        gate_fail "planning-gitlink guard"
    fi
fi

# ── 6c. diff-scoped clang-format ────────────────────────────────────────────
# Touched lines only; existing formatting debt is grandfathered. Blocking by
# default, like the pre-push hook; PULP_ENFORCE_PREPUSH_FORMAT=0 demotes exit 1
# to advisory. Exit 3 (no clang-format 21 here) is infrastructure, not a
# verdict.
FMT="$ROOT/tools/scripts/format_changed.sh"
if [ -f "$FMT" ]; then
    echo "" >&2
    stage_begin "diff-scoped clang-format check"
    echo "▸ diff-scoped clang-format check (touched lines only)" >&2
    bash "$FMT" --check --base "$BASE"
    case $? in
        0) ;;
        1)
            if [ "${PULP_ENFORCE_PREPUSH_FORMAT:-1}" = "1" ]; then
                echo "format_changed: touched lines are not clang-format clean." >&2
                echo "  Fix: tools/scripts/format_changed.sh, then stage the files it rewrote (git status) and commit" >&2
                echo "  Demote to advisory: PULP_ENFORCE_PREPUSH_FORMAT=0" >&2
                gate_fail "diff-scoped clang-format check"
            else
                stage_note=advisory
                echo "format_changed: ADVISORY (PULP_ENFORCE_PREPUSH_FORMAT=0) — touched lines are not clang-format clean; run tools/scripts/format_changed.sh" >&2
            fi
            ;;
        3) stage_note=skipped; echo "format_changed: SKIPPED — no clang-format 21 on this machine (INFRASTRUCTURE, not a formatting verdict)" >&2 ;;
        *) stage_note=skipped; echo "format_changed: internal error (not a formatting verdict)" >&2 ;;
    esac
fi

# ── 6b2. gpu-handoff pin freshness ──────────────────────────────────────────
# A PR does not re-pin docs/status/gpu-vellum-handoff.yaml or its receipt. The
# version bot's bump commit does, inside the transaction it already writes to
# main (version_at_land._refresh_derived), because that commit is the one place
# a re-pin costs nobody a rebase. Re-pinning in a PR re-creates what the move
# removed: ~148 non-merge commits in 25 days changed only those two generated
# files, and they collide on github.com, where the local pulp-gpu-ledger merge
# driver cannot run. So this rejects an identity-only re-pin — the ledger or
# receipt moved while the pinned-path INVENTORY did not.
# It separately rejects a pinned path deleted or renamed while the inventory
# still lists it. That asymmetry is deliberate: a stale pin survives (provenance
# is ancestral, and currency is opt-in behind PULP_GPU_HANDOFF_REQUIRE_CURRENT,
# which nothing in .github sets), but a MISSING path turns the required gate
# red, and no regenerator can decide whether the row should move or be dropped.
# An inventory change is still a legitimate in-PR ledger edit, and it still owes
# `gpu_handoff_provenance.py write --receipt`. This gate does not re-verify the
# identity fields — that is `gpu_handoff_provenance.py check`, ~25s because it
# runs a git log per pinned path. Diff-scoped and sub-second: an ls-tree/show
# pair per side of the range plus one git diff --name-status. The pre-push hook
# runs the same script, so the rule holds whether or not anyone ran this one.
#
# It exits 2 for "git could not answer, so nothing was checked" — distinct from
# 0, because an empty changed-path list is how this gate spells clean and a
# swallowed git failure would therefore read as a pass. `if !` below already
# fails on every non-zero; the pre-push hook has to name the code explicitly.
if [ -f "$GHP" ]; then
    echo "" >&2
    stage_begin "gpu-handoff pin freshness"
    echo "▸ gpu-handoff pin freshness (no in-PR re-pin; no orphaned pinned path)" >&2
    if ! "$PYTHON" "$GHP" --base "$BASE" --mode=report; then
        gate_fail "gpu-handoff pin freshness"
    fi
fi

# ── 6b3. gpu-handoff merge sentinel ─────────────────────────────────────────
# The pulp-gpu-ledger merge driver resolves a ledger/receipt collision to an
# identity that is invalid on purpose, so it cannot be committed in silence the
# way a merged-looking pin would be. Nothing else catches it: 6b2 fires when a
# pinned path changes and the ledger does NOT, and a sentinel merge changes the
# ledger. The pre-push hook runs the same script, so the rule holds whether or
# not anyone ran this one.
if [ -f "$GLS" ]; then
    echo "" >&2
    stage_begin "gpu-ledger sentinel"
    echo "▸ gpu-ledger sentinel (no unregenerated ledger from a merge)" >&2
    if ! "$PYTHON" "$GLS" --root "$ROOT" --mode=report; then
        gate_fail "gpu-ledger sentinel"
    fi
fi

# ── 6b4. gpu-provenance reachability ────────────────────────────────────────
# A ledger can name a commit that exists in this object store and still will not
# exist on the remote: an amend or rebase rewrites the commit CARRYING the
# ledger after the ledger named it, orphaning the sha recorded inside. Asking
# whether the object exists cannot see that, because the orphan is still an
# object here; the question is reachability from HEAD or a remote-tracking ref.
# The rewrite happens after authoring, so the push is the only place that can
# catch it. A truncated clone cannot tell an orphan from history it never
# fetched, and says so rather than inventing a finding.
if [ -f "$GPV" ]; then
    echo "" >&2
    stage_begin "gpu-provenance reachability"
    echo "▸ gpu-provenance reachability (no pin that will not exist on the remote)" >&2
    if ! "$PYTHON" "$GPV" --root "$ROOT" --verify-only; then
        gate_fail "gpu-provenance reachability"
    fi
fi

# ── 6c. silent-revert guard ────────────────────────────────────────────────
# Rejects a push whose diff byte-exactly restores the pre-landing bytes of every
# file a recent commit changed. That shape reads as ordinary work in review, so
# no other gate catches it; it has landed on main and erased a real change.
# Pure blob-sha comparison against local git — no build, no network.
if [ -f "$SRG" ]; then
    echo "" >&2
    stage_begin "silent-revert guard"
    echo "▸ silent-revert guard (no byte-exact undo of a recent landing)" >&2
    if ! "$PYTHON" "$SRG" --base "$BASE" --mode=report; then
        gate_fail "silent-revert guard"
    fi
fi

# ── 7. deps-audit ──────────────────────────────────────────────────────────
# --verify-licenses additionally checks the attribution text against the license
# files on disk. Without it the audit only asks whether a dependency is *named*
# in each file, which is how a truncated NOTICE and an MIT-labelled GPL-or-
# proprietary VST3 pin both passed a green --strict run. Offline and sub-second:
# it reads checked-out trees and never queries upstream (that is --check-upstream).
if [ -f "$DEPS_AUDIT" ]; then
    echo "" >&2
    stage_begin "forge-descriptor coverage"
    echo "▸ forge-descriptor coverage (indexed packs carry semantic descriptors)" >&2
    if ! "$PYTHON" "$ROOT/tools/scripts/forge_descriptor_coverage.py" --root "$ROOT" >/dev/null 2>&1; then
        echo "  forge-descriptor-coverage: the 77-family semantic manifest, descriptor sources, or export registry drifted — run \`python3 tools/scripts/forge_descriptor_coverage.py\` for details." >&2
        gate_fail "forge-descriptor coverage"
    else
        echo "  forge-descriptor-coverage: ok" >&2
    fi

    stage_begin "deps-audit"
    echo "▸ deps-audit (attribution + license truthfulness + pin reads)" >&2
    if ! _deps_audit_out="$("$PYTHON" "$DEPS_AUDIT" --strict --verify-licenses 2>&1)"; then
        echo "  deps-audit: failed; last lines of its output:" >&2
        printf '%s\n' "$_deps_audit_out" | tail -n 40 | sed 's/^/    /' >&2
        gate_fail "deps-audit"
    else
        echo "  deps-audit: ok" >&2
    fi
fi

# ── 7a. deps-audit self-tests ──────────────────────────────────────────────
# The audit's own tests rotted — two assertions were failing on main (manifest
# ordering, a missing source_files key) — because nothing ENFORCED them. The
# Python coverage lane does run them, but behind `continue-on-error: true` and
# on a workflow that does not gate merge, so a failure there reddens nothing.
# No ctest registers them. Run them where a red result stops a push.
if [ -f "$ROOT/tools/deps/test_audit.py" ]; then
    echo "" >&2
    stage_begin "deps-audit self-tests"
    echo "▸ deps-audit self-tests" >&2
    if ! "$PYTHON" "$ROOT/tools/deps/test_audit.py" >/dev/null 2>&1; then
        echo "  deps-audit self-tests: failing — run \`python3 tools/deps/test_audit.py\` for details." >&2
        gate_fail "deps-audit self-tests"
    else
        echo "  deps-audit self-tests: ok" >&2
    fi
fi

# ── 7a-patches. vendored-patch verifier, dead-test guard, examples index guard ────────────────
# Each reads only the checkout and finishes in seconds, so they run here
# directly as well as inside the source-selftest suites below: a gate host that
# skips those suites still refuses an unrecorded edit under external/, a test
# source no CMake file names, and an example directory missing from the index.
for _guard in "tools/deps/check_patches.py:vendored-patch verifier" \
              "tools/scripts/dead_test_guard.py:dead-test guard" \
              "tools/scripts/examples_index_guard.py:examples index guard"; do
    _guard_path="${_guard%%:*}"
    _guard_label="${_guard#*:}"
    if [ -f "$ROOT/$_guard_path" ]; then
        echo "" >&2
        stage_begin "$_guard_label"
        echo "▸ $_guard_label" >&2
        if ! _guard_out="$("$PYTHON" "$ROOT/$_guard_path" 2>&1)"; then
            echo "$_guard_out" | tail -n 20 >&2
            echo "  $_guard_label: failing — run \`python3 $_guard_path\` for details." >&2
            gate_fail "$_guard_label"
        else
            echo "  $_guard_label: ok" >&2
        fi
    fi
done

# A failed quick check already decides the result, and the stages guarded by
# run_long_stages take 20 to 75 minutes. So they do not run after one, unless
# --keep-going asks for every failure at once. The quick checks below still run.
run_long_stages=1
if [ "$fail" -ne 0 ] && [ "$keep_going" -eq 0 ]; then
    run_long_stages=0
    stage_end # so the line below is not counted against the stage before it
    echo "" >&2
    echo "gates: a quick check failed; skipping the long stages (--keep-going runs them)" >&2
    echo "[long stages] NOT CHECKED: generated test manifests, source suites, sync job commands and shell cache tests; a quick check failed first" >>"$not_checked_log"
fi

# ── 7a-inputs. generated test manifests (configures build-gate if needed) ──
# The same lane also checks tools/ci/source_selftests.json against the
# registrations and the generated changed-surface script families in
# .shipyard/config.toml, both of which drift when a Python test or script is
# added without running their generators (tools/scripts/gates_script_inputs.py).
# `script-test-inputs-drift` reads the ctest inventory, so without a configured
# build it used to be NOT CHECKED here and a stale or hand-edited
# test/ctest_script_inputs/ surfaced only on the PR head. When the diff can
# drift the list, this lane reuses a current build or configures `build-gate`
# (configure only, no compile) and runs the diff-scoped check; a diff that
# cannot drift it costs nothing. It runs before the pr-fast lane below so that
# lane finds the configured build too. PULP_GATES_NO_CONFIGURE=1 keeps it
# NOT CHECKED instead of configuring. The families check runs a build-free
# prediction first and, when its configured half cannot run on a change to a
# surface it blocks, FAILS instead of NOT CHECKED (the required gate checks it).
# On a gate host (dedicated-builder, dev-overflow) the lane takes the one
# allowance gate_host_policy.sh names: a configure-only tree in a temporary
# build-configure-only.* directory under the worktree, governed as one
# background core, checked for any compile and removed when the lane ends.
# PULP_GATES_NO_CONFIGURE=1 still keeps it build-free there.
sti_temp_configure=""
if [ -f "$ROOT/tools/scripts/gates_script_inputs.py" ] && [ "${run_long_stages:-1}" -eq 1 ]; then
    stage_begin "generated test manifests"
    echo "" >&2
    sti_no_configure="${PULP_GATES_NO_CONFIGURE:-}"
    if [ "$gate_host_builds_skipped" -eq 1 ]; then
        sti_temp_configure=1
        echo "▸ generated test manifests: script inputs, source-selftest manifest, changed-surface families (gate host: configure-only in a temporary tree when the diff can drift them; never compiles)" >&2
        pulp_gate_host_configure_only_allowance
    else
        echo "▸ generated test manifests: script inputs, source-selftest manifest, changed-surface families (configures build-gate when the diff can drift them)" >&2
    fi
    sti_log="$(mktemp "${TMPDIR:-/tmp}/pulp-gates-script-inputs.XXXXXX")"
    if ! PULP_GATES_NO_CONFIGURE="$sti_no_configure" PULP_GATES_CONFIGURE_ONLY_TEMP="$sti_temp_configure" \
            "$PYTHON" "$ROOT/tools/scripts/gates_script_inputs.py" --base "$BASE" --repo-root "$ROOT" >"$sti_log" 2>&1; then
        gate_fail "generated test manifests"
        run_long_stages="$keep_going"
    fi
    grep -v "^NOT CHECKED locally: " "$sti_log" >&2
    sed -n "s/^\(NOT CHECKED locally: .*\)/[script-inputs] \1/p" "$sti_log" >>"$not_checked_log"
    rm -f "$sti_log"
    if [ "$run_long_stages" -eq 0 ]; then
        stage_end # so the line below is not counted against this stage
        echo "gates: the generated test manifests failed; skipping the long stages after them (--keep-going runs them)" >&2
        echo "[long stages] NOT CHECKED: source suites, sync job commands and shell cache tests; the generated test manifests failed first" >>"$not_checked_log"
    fi
fi

# ── 7a-src. Python contract suites the diff can reach ─────────────────────
# Two required-or-main-guarding lanes run Python suites no gate above ran, so a
# change under tools/** or test/cmake/** could pass this script and still go
# red there: the source-only selftests (tools/ci/source_selftests.json, on the
# required `Enforce version & skill sync`) and every `python3 <script>` line in
# .github/workflows/workflow-lint.yml. A pre-push hook edit broke
# prepush-gate-output the first way; a ctest-property change broke
# test_ci_throughput_workflows.py on main the second way. Two more lanes cover
# the ctest-registered Python contracts: the pr-fast tier runs whole (it is a
# few seconds of static checks), and every other ctest that runs a checkout
# Python script runs when the diff can reach it; that is the class the merge
# group alone used to catch (wide-non-native-selftest). Run the entries the
# diff can plausibly reach, selected by source_selftests.py; the workflow list
# is read from the workflow file itself, so the two cannot diverge. A change to
# a lane runs all of it. A failing suite is re-run on the merge-base; when every
# test it fails also fails there, it prints PRE-EXISTING ON BASE and does not
# fail this script, so a red main is not chased as the branch's fault. A new
# failing test inside that suite still fails. PULP_SKIP_SOURCE_SELFTESTS=1 skips both.
if [ "$gate_host_python_lanes" -eq 1 ] && [ -f "$ROOT/tools/ci/source_selftests.py" ] && [ "${PULP_SKIP_SOURCE_SELFTESTS:-0}" != "1" ] && [ "${run_long_stages:-1}" -eq 1 ]; then
    for src_lane in manifest workflow-lint pr-fast ctest-python; do
        if covered_by_required_ci "$src_lane"; then continue; fi
        stage_begin "source suites: $src_lane"
        echo "" >&2
        src_lane_args=()
        case "$src_lane" in
            workflow-lint)
                [ -f "$ROOT/.github/workflows/workflow-lint.yml" ] || { stage_note=skipped; continue; }
                echo "▸ workflow-lint Python contracts (diff-scoped; read from workflow-lint.yml)" >&2
                src_lane_args=(--workflow "$ROOT/.github/workflows/workflow-lint.yml") ;;
            pr-fast)
                # `auto`: PULP_GATES_BUILD_DIR, else the newest current Ninja
                # build*/ in the checkout; the lane names the one it chose.
                # The required `drift-fast` job's own selection
                # (tools/ci/drift_fast.json): the pr-fast tier plus its named
                # tests. A listed test that cannot run here is printed as NOT
                # CHECKED with why, as the job prints it.
                echo "▸ drift-fast selection (pr-fast tier + tools/ci/drift_fast.json tests; from a configured build when one is usable, else the manifests)" >&2
                src_lane_args=(--drift-fast --build-dir auto) ;;
            ctest-python)
                echo "▸ other ctest-registered Python contracts (diff-scoped; merge-group only in CI)" >&2
                src_lane_args=(--ctest-python) ;;
            *)
                echo "▸ source-only selftests (diff-scoped; required on Enforce version & skill sync)" >&2 ;;
        esac
        src_selftest_log="$(mktemp "${TMPDIR:-/tmp}/pulp-gates-source-selftests.XXXXXX")"
        src_rc=0
        ${gate_python_runner[@]+"${gate_python_runner[@]}"} "$PYTHON" "$ROOT/tools/ci/source_selftests.py" run \
                ${src_lane_args[@]+"${src_lane_args[@]}"} --changed-from "$BASE" --label-base-failures \
                ${PULP_BUILD_JOBS:+--jobs "$PULP_BUILD_JOBS"} ${gate_python_jobs[@]+"${gate_python_jobs[@]}"} \
                >"$src_selftest_log" 2>&1 || src_rc=$?
        if [ "$src_rc" -eq 0 ]; then
            sed -n 's/^source-selftests: /  source-selftests: /p' "$src_selftest_log" >&2
        elif [ "$src_rc" -eq 124 ] && [ "$gate_host_builds_skipped" -eq 1 ] \
                && ! grep -qE '\*\*\*Failed|^FAIL:' "$src_selftest_log"; then
            tail -n 5 "$src_selftest_log" >&2
            echo "[$src_lane] NOT CHECKED: exceeded the ${gate_host_cap_s}s gate-host wall-time cap; CI runs it" >>"$not_checked_log"
        else
            [ "$src_rc" -eq 124 ] && echo "  $src_lane: hit the ${gate_host_cap_s}s cap with failures already seen (not yet judged against the base):" >&2 \
                && grep -E '\*\*\*Failed|^FAIL:' "$src_selftest_log" | head -n 20 >&2
            tail -n 40 "$src_selftest_log" >&2
            echo "  $src_lane: failing — CI runs these; fix before pushing." >&2
            gate_fail "$src_lane"
            record_ctest_failures "$src_lane" "$src_selftest_log" "$src_rc"
        fi
        # A suite that did not run is not a pass; the summary lists every one.
        sed -n "s/^source-selftests: \(NOT CHECKED locally: .*\)/[$src_lane] \1/p; s/^source-selftests: \(NO USABLE BUILD: .*\)/[$src_lane] \1/p" \
            "$src_selftest_log" >>"$not_checked_log"
        rm -f "$src_selftest_log"
    done
fi

# ── 7a-sync. the required sync job's own commands ─────────────────────────
# `Enforce version & skill sync` (.github/workflows/version-skill-check.yml)
# runs more than the blocks above: the docs-sync, screenshot-sync, release-tag,
# CLI/MCP-parity and source-contract checks, and every gate-script fixture test.
# Those used to run only there, and failed a push the local gates had called
# clean. This lane reads every `python3 <script>` command from that job and
# runs the ones no block above runs, with CI's own arguments, so a step added
# to the workflow reaches this script with no edit here
# (tools/ci/sync_job_parity.json names the ones gates.sh runs itself;
# tools/scripts/test_gates_sync_parity.py fails when the two disagree). Every
# command runs every time except the two the manifest names as minutes long,
# which run when the diff can reach them. A failing command is not re-run on the
# base here: CI fails the same command. A gate host runs the whole lane too, at
# nice 19 under the wall-time cap; unless PULP_GATES_GATE_HOST_PYTHON=0, which
# keeps the checks (a second each) and lists the fixture tests NOT CHECKED.
# PULP_SKIP_SOURCE_SELFTESTS=1 skips the lane.
if [ -f "$ROOT/tools/ci/sync_job_parity.json" ] && [ "${PULP_SKIP_SOURCE_SELFTESTS:-0}" != "1" ] && ! covered_by_required_ci sync-job && [ "${run_long_stages:-1}" -eq 1 ]; then
    echo "" >&2
    stage_begin "required sync job commands"
    sync_job_args=()
    if [ "$gate_host_python_lanes" -eq 0 ]; then
        sync_job_args=(--sync-job-checks-only)
        echo "▸ required sync job's checks (read from version-skill-check.yml; docs-sync, screenshot-sync, release tags, CLI/MCP parity, source contracts; gate host: fixture tests not run)" >&2
    else
        echo "▸ required sync job's own commands (read from version-skill-check.yml; docs-sync, screenshot-sync, release tags, CLI/MCP parity, source contracts, gate-script tests)" >&2
    fi
    sync_job_log="$(mktemp "${TMPDIR:-/tmp}/pulp-gates-sync-job.XXXXXX")"
    sync_job_base="$(git -C "$ROOT" merge-base "$BASE" HEAD)"
    sync_rc=0
    ${gate_python_runner[@]+"${gate_python_runner[@]}"} "$PYTHON" "$ROOT/tools/ci/source_selftests.py" run \
            --sync-job "$sync_job_base" --pr-title "${GITHUB_PR_TITLE:-}" \
            ${sync_job_args[@]+"${sync_job_args[@]}"} ${PULP_BUILD_JOBS:+--jobs "$PULP_BUILD_JOBS"} \
            ${gate_python_jobs[@]+"${gate_python_jobs[@]}"} >"$sync_job_log" 2>&1 || sync_rc=$?
    if [ "$sync_rc" -eq 0 ]; then
        sed -n 's/^source-selftests: /  source-selftests: /p' "$sync_job_log" | tail -n 12 >&2
    elif [ "$sync_rc" -eq 124 ] && [ "$gate_host_builds_skipped" -eq 1 ] \
            && ! grep -qE '\*\*\*Failed|^FAIL:' "$sync_job_log"; then
        tail -n 5 "$sync_job_log" >&2
        echo "[sync-job] NOT CHECKED: exceeded the ${gate_host_cap_s}s gate-host wall-time cap; CI runs it" >>"$not_checked_log"
    else
        tail -n 60 "$sync_job_log" >&2
        echo "  sync-job: failing — the required \`Enforce version & skill sync\` check runs these; fix before pushing." >&2
        gate_fail "required sync job checks"
    fi
    sed -n "s/^source-selftests: \(NOT CHECKED locally: .*\)/[sync-job] \1/p" "$sync_job_log" >>"$not_checked_log"
    rm -f "$sync_job_log"
fi

# ── 7a-bis. setup.sh shared-source-cache tests ─────────────────────────────
# Guards the cross-version cache seeding path, which only misbehaves when a
# dependency is re-pinned on a machine that already cached the old version —
# a state no cold CI runner reproduces.
if [ -f "$ROOT/tools/scripts/test_setup_source_cache.sh" ] && [ "${run_long_stages:-1}" -eq 1 ]; then
    echo "" >&2
    stage_begin "setup.sh source-cache tests"
    echo "▸ setup.sh source-cache tests" >&2
    if ! bash "$ROOT/tools/scripts/test_setup_source_cache.sh" >/dev/null 2>&1; then
        echo "  setup.sh source-cache tests: failing — run \`bash tools/scripts/test_setup_source_cache.sh\` for details." >&2
        gate_fail "setup.sh source-cache tests"
    else
        echo "  setup.sh source-cache tests: ok" >&2
    fi
fi

# ── 7a-ter. worktree-lineage tests ─────────────────────────────────────────
if [ -f "$ROOT/tools/scripts/test_worktree_lineage.sh" ] && [ "${run_long_stages:-1}" -eq 1 ]; then
    echo "" >&2
    stage_begin "worktree-lineage tests"
    echo "▸ worktree-lineage tests" >&2
    if ! bash "$ROOT/tools/scripts/test_worktree_lineage.sh" >/dev/null 2>&1; then
        echo "  worktree-lineage tests: failing — run \`bash tools/scripts/test_worktree_lineage.sh\` for details." >&2
        gate_fail "worktree-lineage tests"
    else
        echo "  worktree-lineage tests: ok" >&2
    fi
fi

# ── 7a-quater. immutable shared-cache tests ────────────────────────────────
if [ -f "$ROOT/tools/scripts/test_skia_cross_process_cache.py" ] && [ "${run_long_stages:-1}" -eq 1 ]; then
    echo "" >&2
    stage_begin "immutable shared-cache tests"
    echo "▸ immutable shared-cache tests" >&2
    if ! "$PYTHON" "$ROOT/tools/scripts/test_setup_shared_skia.py" >/dev/null 2>&1 ||
       ! "$PYTHON" "$ROOT/tools/scripts/test_skia_cross_process_cache.py" >/dev/null 2>&1 ||
       ! "$PYTHON" "$ROOT/tools/ci/test_pulp_worktree_cache_env.py" >/dev/null 2>&1 ||
       ! "$PYTHON" "$ROOT/tools/ci/test_pulp_worktree_gc.py" >/dev/null 2>&1 ||
       ! "$PYTHON" "$ROOT/tools/ci/test_cache_routing_contract.py" >/dev/null 2>&1; then
        echo "  immutable shared-cache tests: failing — run the five focused Python tests for details." >&2
        gate_fail "immutable shared-cache tests"
    else
        echo "  immutable shared-cache tests: ok" >&2
    fi
fi

# ── 7b. manifest-mirror drift (tooling-consumed pin mirrors) ────────────────
# Global invariant — the Skia/V8 pin data is hand-mirrored into files that
# tooling actually trusts: external/skia-build/VERSION.md's digest table is a
# fetch cache-skip oracle, and DEPENDENCIES.md's version cells are the license
# inventory of record. A hand-sync typo there is a silent behavioural bug, so
# assert both match tools/deps/manifest.json. Sub-second.
if [ -f "$MANIFEST_MIRRORS" ]; then
    echo "" >&2
    stage_begin "manifest-mirror drift"
    echo "▸ manifest-mirror drift (VERSION.md digests + DEPENDENCIES.md versions)" >&2
    if ! "$PYTHON" "$MANIFEST_MIRRORS" >/dev/null 2>&1; then
        echo "  manifest-mirrors: drift detected — run \`python3 tools/scripts/check_manifest_mirrors.py\` for details." >&2
        gate_fail "manifest-mirror drift"
    else
        echo "  manifest-mirrors: ok" >&2
    fi
fi

# ── 8. codecov-config drift ────────────────────────────────────────────────
# Global invariant — runs unconditionally (not diff-scoped), because the
# usual way codecov.yml goes stale is a NEW core/<sub>/ subsystem landing
# with no codecov.yml edit at all (graph/scene drifted onto main exactly
# this way). The contract tests assert codecov.yml's flags + components
# mirror the live core/* tree with no double-counts, and that its `ignore:`
# list mirrors coverage_config.json's diff_cover_excludes. Sub-second.
# Needs PyYAML; skip cleanly if the local interpreter lacks it (CI's
# codecov-config-validation job is the authoritative gate).
if [ -f "$CODECOV_CFG_TEST" ] && [ -f "$CODECOV_COMP_TEST" ] && [ -f "$CODECOV_SURFACE_TEST" ]; then
    echo "" >&2
    stage_begin "codecov-config drift"
    echo "▸ codecov-config drift (flags/components mirror core/*; ignore mirrors diff_cover_excludes)" >&2
    if yaml_unavailable "codecov-config"; then
        :
    elif ! "$PYTHON" "$CODECOV_SURFACE_TEST" >/dev/null 2>&1 \
            || ! "$PYTHON" "$CODECOV_CFG_TEST" >/dev/null 2>&1 \
            || ! "$PYTHON" "$CODECOV_COMP_TEST" >/dev/null 2>&1; then
        echo "  codecov-config: drift detected — codecov.yml is stale. Run:" >&2
        echo "    python3 tools/scripts/test_coverage_surface_contract.py" >&2
        echo "    python3 tools/scripts/test_codecov_config.py" >&2
        echo "    python3 tools/scripts/test_codecov_components.py" >&2
        gate_fail "codecov-config drift"
    else
        echo "  codecov-config: ok" >&2
    fi
fi

# ── 9. SignalGraph single-backend governance ──────────────────────────────
# Global structural invariants (not diff-scoped): one routing backend
# (GraphRuntimeExecutor), no second authoring surface, no unsanctioned
# generated-DSP ABI entrypoint, and the differential parity safety-net stays
# wired into the build. Plus the reserved-terminology lint. Sub-second; these
# protect the convergence work from silently regrowing a second runtime.
if [ -f "$TERMS_LINT" ] && [ -f "$SINGLE_BACKEND_GUARD" ]; then
    echo "" >&2
    stage_begin "SignalGraph governance"
    echo "▸ SignalGraph governance (single-backend + reserved terminology)" >&2
    if ! "$PYTHON" "$TERMS_LINT" >/dev/null; then
        echo "  terminology lint: reserved-phrase violation — run \`python3 tools/scripts/processing_model_terms_lint.py\` for details." >&2
        gate_fail "SignalGraph governance"
    fi
    if ! "$PYTHON" "$SINGLE_BACKEND_GUARD"; then
        gate_fail "SignalGraph governance"
    fi
fi

# ── 9b. MSVC-only designated-initializer breaks ───────────────────────────
# Duplicate designators compile fine under Clang and break only on MSVC, so
# they pass every blocking gate (all macOS) and surface hours later as an
# unrelated-looking Windows library failure. Diff-scoped and sub-second.
if [ -f "$DESIGNATED_INIT_LINT" ]; then
    echo "" >&2
    stage_begin "designated-initializer lint"
    echo "▸ designated-initializer lint (MSVC C7560)" >&2
    if ! "$PYTHON" "$DESIGNATED_INIT_LINT" --mode=changed --base "$BASE" >&2; then
        gate_fail "designated-initializer lint"
    fi
fi

# ── 9b. win32 include lint (MSVC C2589 min/max macro leak) ─────────────────
# A public header that includes <windows.h> raw leaks the min/max macros into
# every consumer. <windows.h> has an include guard, so the FIRST header to
# reach it decides NOMINMAX for the whole TU — a raw include breaks a consumer
# only when it wins that race, which no macOS gate can observe. Whole-tree
# (the installed header surface is small) and sub-second.
if [ -f "$WIN32_INCLUDE_LINT" ]; then
    echo "" >&2
    stage_begin "win32 include lint"
    echo "▸ win32 include lint (MSVC C2589 min/max leak)" >&2
    if ! "$PYTHON" "$WIN32_INCLUDE_LINT" --root "$ROOT" >&2; then
        gate_fail "win32 include lint"
    fi
fi

# ── 9c. foundation include lint (core/platform, runtime, simd stay bottom) ──
# The foundation layer is linked by every other subsystem, so an upper-layer
# include here (audio, view, format, ...) leaks that layer into audio-free
# consumers. Lexical, whole-tree, sub-second.
if [ -f "$FOUNDATION_INCLUDE_LINT" ]; then
    echo "" >&2
    stage_begin "foundation include lint"
    echo "▸ foundation include lint (no upper-layer includes in core/platform|runtime|simd)" >&2
    if ! "$PYTHON" "$FOUNDATION_INCLUDE_LINT" --root "$ROOT" >&2; then
        gate_fail "foundation include lint"
    fi
fi

# ── 9d. core -> Vellum direction (Pulp core knows nothing about Vellum) ──
# No source under core/ includes a vellum/ header and no CMake file under core/
# finds, fetches, adds or links Vellum. Lexical, whole-tree, sub-second.
if [ -f "$CORE_VELLUM_DIRECTION" ]; then
    echo "" >&2
    stage_begin "core to Vellum direction"
    echo "▸ core -> Vellum direction (no vellum/ include or Vellum link under core/)" >&2
    if ! "$PYTHON" "$CORE_VELLUM_DIRECTION" --root "$ROOT" >&2; then
        gate_fail "core → Vellum direction"
    fi
fi

# ── 9e. legacy platform hosts quarantine ──
# Nothing outside integrations/legacy-platform-hosts/ includes, names or links
# the quarantined Windows, Linux, iOS, Android or web UI hosts. Known edges
# carry an exact count. Lexical, whole-tree, a few seconds.
if [ -f "$LEGACY_HOSTS_GUARD" ]; then
    echo "" >&2
    stage_begin "legacy platform hosts guard"
    echo "▸ legacy platform hosts guard (no new dependency on the quarantined hosts)" >&2
    if ! "$PYTHON" "$LEGACY_HOSTS_GUARD" --root "$ROOT" >&2; then
        gate_fail "legacy platform hosts guard"
    fi
fi

if [ -f "$SAFE_PATH_LINT" ]; then
    echo "" >&2
    stage_begin "safe-path guard lint"
    echo "▸ safe-path guard lint (untrusted paths screened by the shared helper)" >&2
    if ! "$PYTHON" "$SAFE_PATH_LINT" --root "$ROOT" >&2; then
        gate_fail "safe-path guard lint"
    fi
fi

if [ -f "$TEXT_ENCODING_LINT" ]; then
    echo "" >&2
    stage_begin "text-encoding lint"
    echo "▸ text-encoding lint (Python text I/O names its encoding; per-file ratchet)" >&2
    if ! "$PYTHON" "$TEXT_ENCODING_LINT" --root "$ROOT" --base "$(git -C "$ROOT" merge-base "$BASE" HEAD)" >&2; then
        gate_fail "text-encoding lint"
    fi
fi

# Whole-tree, a few seconds. Python 3.12 accepts f-strings that 3.11, the
# gates' floor, rejects; one such file breaks every 3.11 run of a gate that
# parses it, while the 3.12 CI runner stays green.
if [ -f "$PYTHON_FLOOR_SYNTAX" ]; then
    echo "" >&2
    stage_begin "Python floor syntax"
    echo "▸ Python floor syntax (every tracked *.py parses on Python 3.11)" >&2
    if ! "$PYTHON" "$PYTHON_FLOOR_SYNTAX" >&2; then
        gate_fail "Python floor syntax"
    fi
fi

# ── 10. import-provenance (opt-in) ─────────────────────────────────────────
# Audits that any emitted/migrated project carries a well-formed independent
# provenance marker. No-op for normal Pulp-repo pushes; set
# PULP_IMPORT_PROVENANCE_DIRS (space-separated project dirs) on a PR that lands
# a migrated project to enforce it here.
if [ -f "$IMPORT_PROV" ] && [ -n "${PULP_IMPORT_PROVENANCE_DIRS:-}" ]; then
    echo "" >&2
    stage_begin "import-provenance check"
    echo "▸ import-provenance check" >&2
    # shellcheck disable=SC2086
    if ! "$PYTHON" "$IMPORT_PROV" $PULP_IMPORT_PROVENANCE_DIRS; then
        gate_fail "import-provenance check"
    fi
fi

# ── 11. scheduled-workflow fork guard ──────────────────────────────────────
# Every `on: schedule` workflow's entry jobs must carry the fork guard so a
# fork's copy doesn't cron-run our monitors and email the fork owner on failure.
if [ -f "$FORK_GUARD" ]; then
    echo "" >&2
    stage_begin "scheduled-workflow fork-guard check"
    echo "▸ scheduled-workflow fork-guard check" >&2
    if yaml_unavailable "scheduled-workflow fork-guard check"; then
        :
    elif ! "$PYTHON" "$FORK_GUARD"; then
        gate_fail "scheduled-workflow fork-guard check"
    fi
fi

# A fork pull request, deleted or not, never gets a variable-selected runner.
if [ -f "$FORK_RUNNER_GUARD" ]; then
    echo "" >&2
    stage_begin "fork-runner guard check"
    echo "▸ fork-runner guard check" >&2
    if yaml_unavailable "fork-runner guard check"; then
        :
    elif ! "$PYTHON" "$FORK_RUNNER_GUARD"; then
        gate_fail "fork-runner guard check"
    fi
fi

# Every hourly-or-faster cron is either dispatched by the external schedule
# backstop (and then must match what that dispatcher assumes) or excluded.
if [ -f "$SCHEDULE_BACKSTOP" ]; then
    echo "" >&2
    stage_begin "schedule-backstop manifest check"
    echo "▸ schedule-backstop manifest check" >&2
    if yaml_unavailable "schedule-backstop manifest check"; then
        :
    elif ! "$PYTHON" "$SCHEDULE_BACKSTOP" --root "$ROOT"; then
        gate_fail "schedule-backstop manifest check"
    fi
fi

# ── 11b. live-build check (advisory) ───────────────────────────────────────
# Shipyard's `local` mac backend builds IN the checkout. Editing the tree under a
# running CMake does not fail cleanly — the build slows, dies on the lane
# timeout, and reports the target rather than the cause (2026-08-16: two merges
# into a live checkout, 11% in two hours, `Validation timed out`).
#
# Advisory on purpose: a build in your own checkout is a fact to know, not a
# policy violation, and this must never be the reason a push fails.
#
# It reaps a marker it proves dead, so the dead-build line appears once and then
# stops. A non-zero exit is the check saying it could NOT act on what it saw (a
# malformed marker, or one it could not delete) — still not grounds to block a
# push, but it must not be swallowed either: a silent `|| true` here would make
# a permanently stuck marker read exactly like a clean run.
if [ -f "$LIVE_BUILD_CHECK" ]; then
    stage_begin "live-build check (advisory)"
    if ! "$PYTHON" "$LIVE_BUILD_CHECK" --quiet-when-idle >&2; then
        echo "  (live-build check could not act on the marker above; not blocking)" >&2
    fi
fi

# ── 12. conflict-marker guard ──────────────────────────────────────────────
# Global invariant (not diff-scoped): no tracked file may carry a git conflict
# marker. A squash-merge whose stale side collided with an advanced line can
# write markers straight onto main (it happened to CMakeLists.txt's VERSION
# line). Sub-second whole-tree scan; zero-false-positive on the start/base/end
# markers.
if [ -f "$CONFLICT_MARKER_GUARD" ]; then
    echo "" >&2
    stage_begin "conflict-marker guard"
    echo "▸ conflict-marker guard (no committed <<<<<<< / ======= / >>>>>>>)" >&2
    if ! "$PYTHON" "$CONFLICT_MARKER_GUARD"; then
        gate_fail "conflict-marker guard"
    fi
fi

# ── 13. thread-safe-assertions guard ───────────────────────────────────────
# Catch2 assertion macros aren't thread-safe (Pulp leaves
# CATCH_CONFIG_THREAD_SAFE_ASSERTIONS off); a REQUIRE/CHECK inside a
# std::thread/async lambda in test/ is UB that bare metal tolerates but VM
# scheduler timing trips (it reddened the required macOS gate on the Tart-VM
# graduation). Also a ctest case, but running it here catches it pre-push.
if [ -f "$THREAD_ASSERT_GUARD" ]; then
    echo "" >&2
    stage_begin "thread-safe-assertions guard"
    echo "▸ thread-safe-assertions guard (no Catch2 assert in a worker thread)" >&2
    if ! "$PYTHON" "$THREAD_ASSERT_GUARD"; then
        gate_fail "thread-safe-assertions guard"
    fi
fi

# ── 14. unbounded-wait lint (diff-scoped) ──────────────────────────────────
# A test wait that cannot time out — `while (!flag.load())`, a bare
# `future.wait()`, `cv.wait(lock, pred)` — turns a real regression into a CI job
# timeout with no output, which is worse than the flake such waits are usually
# added to fix. Diff-scoped on purpose: it stops the population growing without
# blocking on the pre-existing backlog, which needs a reproduction per site.
if [ -f "$UNBOUNDED_WAIT_LINT" ]; then
    echo "" >&2
    stage_begin "unbounded-wait lint"
    echo "▸ unbounded-wait lint (a test wait must be able to time out)" >&2
    if ! "$PYTHON" "$UNBOUNDED_WAIT_LINT" --base "$BASE"; then
        gate_fail "unbounded-wait lint"
    fi
fi

# A liveness probe written as os.kill(pid, 0) sends Ctrl+C to the whole console
# on Windows and kills the ctest run that started it. Whole-tree: there is no
# backlog, every probe goes through process_liveness.pid_alive.
if [ -f "$RAW_PID_PROBE_LINT" ]; then
    echo "" >&2
    stage_begin "raw pid-probe lint"
    echo "▸ raw pid-probe lint (no os.kill(pid, 0); Ctrl+C on Windows)" >&2
    if ! "$PYTHON" "$RAW_PID_PROBE_LINT" --root "$ROOT" >&2; then
        gate_fail "raw pid-probe lint"
    fi
fi

# ── 15. framework-neutrality guard ─────────────────────────────────────────
# Global invariant (not diff-scoped): Pulp's own source names no other
# framework, and adopts none of their class names into its API. A comment that
# says "mirrors the X class of the same name" is a written admission of
# derivation in an MIT, public repo; an adopted type name is that same
# admission shipped in a public header. Scans core/inspect/ship/packages/
# experimental/test/apple; docs/, tools/, and .agents/ legitimately DISCUSS
# interop and are out of scope.
if [ -f "$FRAMEWORK_NEUTRALITY" ]; then
    echo "" >&2
    stage_begin "framework-neutrality guard"
    echo "▸ framework-neutrality guard (no foreign-framework vocabulary in Pulp source)" >&2
    if ! "$PYTHON" "$FRAMEWORK_NEUTRALITY" --mode=report; then
        gate_fail "framework-neutrality guard"
    fi
fi

# ── 16. forced-restore lint ────────────────────────────────────────────────
# Global invariant: a forced worktree restore used as a repair says which state
# it repairs. `checkout --force -- .` restores nothing when git already believes
# the worktree matches the index, and exits 0 while doing it, so a cache
# re-normalised by a line-ending config change survives its own repair. Also
# checks that restore_source_cache_verbatim_eol() still drops the index, which
# is the half no comment can satisfy.
if [ -f "$FORCED_RESTORE_LINT" ]; then
    echo "" >&2
    stage_begin "forced-restore lint"
    echo "▸ forced-restore lint (a forced worktree restore declares what it repairs)" >&2
    if ! "$PYTHON" "$FORCED_RESTORE_LINT"; then
        gate_fail "forced-restore lint"
    fi
fi

# ── 17. sequencer-exposure ledger ──────────────────────────────────────────
# The ledger at docs/status/sequencer-exposure.json is the record of which
# sequencer capability reaches which surface. It is enforced in CI, so a bad row
# was previously found ~20 minutes after the push rather than before it. Runs
# base-aware so the append-only history and tombstone rules apply, matching the
# CI invocation exactly rather than a weaker subset.
#
# Cost: this is the most expensive gate here (~20s). It resolves every released
# row's evidence out of git, which is hundreds of short git invocations, and
# that read is the point — it is what catches a row citing evidence that no
# longer exists. Still three orders of magnitude cheaper than the CI roundtrip
# it replaces.
if [ -f "$SEQ_EXPOSURE" ]; then
    echo "" >&2
    stage_begin "sequencer-exposure ledger"
    echo "▸ sequencer-exposure ledger (schema, evidence, append-only tombstones)" >&2
    "$PYTHON" "$SEQ_EXPOSURE" --base "$BASE"
    seq_exposure_rc=$?
    case "$seq_exposure_rc" in
        0) ;;
        3) echo "[sequencer-exposure] NOT CHECKED (timeout; CI runs it)" >>"$not_checked_log" ;;
        *) gate_fail "sequencer-exposure ledger" ;;
    esac
fi

# ── 18. negative-capability registry ───────────────────────────────────────
# A negative capability is a construct a user can author that the playback
# compiler then refuses; authoring one is worse than the feature not existing.
# The registry makes adding one cost a written reason and an owner, and fails on
# an entry whose raise site is gone so the reasons cannot outlive the code.
# Whole-tree and sub-second. A ctest covers this, which means it was only
# reachable from a full build — this puts it in the fast local lane too.
if [ -f "$NEG_CAPABILITY" ]; then
    echo "" >&2
    stage_begin "negative-capability registry"
    echo "▸ negative-capability registry (an authorable refusal carries a reason)" >&2
    if ! "$PYTHON" "$NEG_CAPABILITY" --repo-root "$ROOT"; then
        gate_fail "negative-capability registry"
    fi
fi

# ── 19. ctest label-exclusion guard ────────────────────────────────────────
# A Catch2 suite whose EVERY registration carries a label the coverage policy
# excludes reaches neither lane that gates a PR: the required macos gate drops
# those labels with `-LE`, and the diff-coverage lane drops them with
# `--label-exclude`. Its cases are then enforced by nothing while the lines they
# cover report as uncovered, so the coverage gate calls the change untested and
# the required gate never runs the tests that test it. Both readings are
# correct, and together they read as a missing test rather than a missing lane.
# Whole-tree rather than diff-scoped: the condition is a property of a target's
# whole registration set, which can live in a file this push never touched.
# The same script also rejects a registration that raises TIMEOUT above the
# gate's 120s default without a gate-excluded label, and (with --runtime-base)
# a newly added test whose local timing data shows it over 30s unlabelled.
if [ -f "$LABEL_EXCLUSION" ]; then
    echo "" >&2
    stage_begin "ctest label-exclusion guard"
    echo "▸ ctest label-exclusion guard (a suite must reach the gate or coverage)" >&2
    label_exclusion_rc=0
    "$PYTHON" "$LABEL_EXCLUSION" --runtime-base "$BASE" || label_exclusion_rc=$?
    case $label_exclusion_rc in
        0) ;;
        3) echo "[ctest-label-exclusion] NOT CHECKED: slow-test runtime of changed registrations (no local CTest timing data); the static label and TIMEOUT checks passed" >>"$not_checked_log" ;;
        *) gate_fail "ctest label-exclusion guard" ;;
    esac
fi

# Clock-in-tests lint: a Python test under tools/ that reads the real clock
# beside a pinned date passes until the calendar crosses a window it assumed,
# then fails every run at once. Diff-scoped: every added or edited line is
# judged, including lines in the baseline; the baseline is used only by --all.
if [ -f "$CLOCK_IN_TESTS" ]; then
    echo "" >&2
    stage_begin "clock-in-tests lint"
    echo "▸ clock-in-tests lint (a test must not read the real clock unmarked)" >&2
    if ! "$PYTHON" "$CLOCK_IN_TESTS" --base "$BASE"; then
        gate_fail "clock-in-tests lint"
    fi
fi

if [ -f "$PYTHON_TEST_ENTRYPOINT_LINT" ]; then
    echo "" >&2
    stage_begin "Python test entrypoint lint"
    echo "▸ Python test entrypoint lint (the __main__ block must be last)" >&2
    if ! "$PYTHON" "$PYTHON_TEST_ENTRYPOINT_LINT" --root "$ROOT"; then
        gate_fail "Python test entrypoint lint"
    fi
fi


# ── 19. agent-capability contract ──────────────────────────────────────────
# The installed public surface and its capability manifest are versioned by two
# counters that a branch RESERVES and the base keeps moving. Nothing else here
# catches a stale reservation, and the failure is unusually expensive: it is
# detectable only in the merge group, ~52 minutes in, and a PR that has entered
# the merge queue CANNOT be repaired — pushing to a queued branch is refused
# with GH006, so the fix is locked out by the same queue that will reject it.
#
# The worst shape is silent. Two branches can hold the same
# SURFACE_INVENTORY_VERSION over different surfaces; the counter lines are
# byte-identical, so git merges them without a conflict and each branch passes
# --check on its own. Only a run against the CURRENT base sees it.
#
# The base must be passed explicitly. A bare local run resolves `merge_base`
# while CI forces `exact_base`, and the two disagree: measured on one tree in
# one second, 80 against the merge base and 82 against the base tip — and 80
# was exactly the doomed number a PR had already carried into the queue.
#
# Cost ~15s. Repair is `tools/scripts/agent_capability_rederive.py`, which
# resolves the protected tip rather than picking an integer by hand.
capability_paths_touched() {
    git diff --name-only "$1"...HEAD 2>/dev/null | grep -qE \
        '^(core/[^/]+/include/|tools/scripts/agent_capability_|tools/scripts/(json_schema_lite|gate_common)\.py$|tools/agent-capabilities/|docs/status/agent-capabilit|tools/dsp_vocabulary\.py$|docs/status/forge-catalog\.json$|test/test_agent_capability_compile\.cpp$)'
}

if [ -f "$CAPABILITY_CONTRACT" ]; then
    echo "" >&2
    stage_begin "agent-capability contract"
    echo "▸ agent-capability contract (counters re-derived against the current base)" >&2
    capability_base="$(git rev-parse --verify --quiet "$BASE^{commit}" || true)"
    if [ -z "$capability_base" ]; then
        stage_note=skipped
        echo "agent-capabilities: SKIPPED — base '$BASE' does not resolve to a commit." >&2
        echo "  A skip is not a pass. Fetch the base and re-run." >&2
    elif ! capability_paths_touched "$capability_base"; then
        stage_note=skipped
        echo "agent-capabilities: skipped — no installed public header and no capability" >&2
        echo "  registry/manifest path changed against $BASE. A branch that adds no surface" >&2
        echo "  cannot take a counter, so there is nothing here to go stale." >&2
    elif ! PULP_AGENT_CAPABILITY_BASE_REF="$capability_base" \
            "$PYTHON" "$CAPABILITY_CONTRACT" --check; then
        echo "" >&2
        echo "  Counters are assigned at land: leave MANIFEST_REVISION and" >&2
        echo "  SURFACE_INVENTORY_VERSION at the base value and rerun --write." >&2
        echo "  For a branch that already hand-bumped, re-derive instead:" >&2
        echo "    PULP_AGENT_CAPABILITY_BASE_REF=$capability_base \\" >&2
        echo "      python3 tools/scripts/agent_capability_rederive.py" >&2
        echo "  If it lands on an integer an open branch already claimed, skip past it:" >&2
        echo "  reset the generated artifacts to the base FIRST, then set the higher" >&2
        echo "  constant and --write. Bumping the constant after a re-derive fails the" >&2
        echo "  opposite rule ('changed without a surface change')." >&2
        gate_fail "agent-capability contract"
    fi
fi


# ── 20. pre-queue static guards (diff-scoped) ──────────────────────────────
# Two whole-tree text scans the required gate already runs as ctests: a literal
# TIMEOUT inside catch_discover_tests, and an unmet precondition reported as a
# pass instead of a SKIP. Together they cost ~2s and need no build tree, but
# reaching them any other way costs a merge-group batch — and a batch failure is
# not confined to its author, because a batch is main plus every entry ahead of
# it, so one bad test registration ejects innocent PRs and the queue re-forms on
# the same failure until somebody reads a log. A literal TIMEOUT did exactly
# that, and the scan that names it runs in a tenth of a second.
#
# Diff-scoped for the same reason as the unbounded-wait lint: fatal only when the
# violation sits on a path this push changes, so a pre-existing backlog on the
# base cannot block every developer's push. A violation elsewhere is reported and
# not fatal. That is deliberate, and it is not a pass.
if [ -n "${PULP_SKIP_PREQUEUE_GUARDS:-}" ]; then
    echo "" >&2
    stage_begin "pre-queue static guards"
    echo "▸ pre-queue static guards: SKIPPED via PULP_SKIP_PREQUEUE_GUARDS." >&2
    echo "  A skip is not a pass — both still run as ctests in the required gate." >&2
    stage_note=skipped
else
    prequeue_changed="$(git diff --name-only "$BASE"...HEAD 2>/dev/null || true)"
    for prequeue_guard in catch_discover_timeout_guard.py catch_test_name_guard.py clock_only_temp_key_guard.py check_skip_not_pass.py; do
        prequeue_path="$ROOT/tools/scripts/$prequeue_guard"
        [ -f "$prequeue_path" ] || continue
        echo "" >&2
        stage_begin "pre-queue guard: ${prequeue_guard%.py}"
        echo "▸ pre-queue guard: ${prequeue_guard%.py}" >&2
        if prequeue_out="$("$PYTHON" "$prequeue_path" 2>&1)"; then
            continue
        fi
        prequeue_hit=0
        while IFS= read -r prequeue_file; do
            [ -n "$prequeue_file" ] || continue
            case "$prequeue_out" in
                *"$prequeue_file"*) prequeue_hit=1; break ;;
            esac
        done <<EOF
$prequeue_changed
EOF
        printf '%s\n' "$prequeue_out" >&2
        if [ "$prequeue_hit" -eq 1 ]; then
            echo "  ^ this violation is on a path THIS push changes." >&2
            echo "    The merge queue rejects it and ejects the PRs batched with you." >&2
            gate_fail "pre-queue guard: ${prequeue_guard%.py}"
        else
            stage_note=advisory
            echo "  ^ pre-existing on $BASE; not on a path this push changes." >&2
            echo "    Not fatal here, and not a pass: it still reds the required gate." >&2
        fi
    done
fi

# ── 21. migration notes, text encoding, script inputs (diff-scoped) ────────
# Each fails a required CI check and costs about a second here. A hand-written
# docs/migrations/vX.Y.Z.md guesses a version that version-at-land assigns later;
# the text-encoding lint refuses text I/O without encoding= beyond the committed
# baseline; a new script-driven add_test() with no test/ctest_script_inputs/
# entry fails script-test-inputs-drift, which needs a configured build and so ran
# only in CI. Each went red there on a push the local gates had called clean.
# script_inputs_offline recomputes the fragments the diff can reach with no
# configure, so a stale entry fails here too (NOT CHECKED where it cannot).
# hotspot_edit_guard refuses a direct edit to a registered shared aggregate
# (tools/scripts/hotspot_edit_guard.json) and names the fragment to write.
for local_gate in migration_note_guard.py text_encoding_lint.py script_inputs_precheck.py \
        script_inputs_offline.py hotspot_edit_guard.py; do
    local_path="$ROOT/tools/scripts/$local_gate"
    [ -f "$local_path" ] || continue
    echo "" >&2
    stage_begin "local gate: ${local_gate%.py}"
    echo "▸ ${local_gate%.py}" >&2
    if ! "$PYTHON" "$local_path" --root "$ROOT" --base "$BASE" >&2; then
        gate_fail "${local_gate%.py}"
    fi
done

stage_end
stage_summary

# ── Summary ────────────────────────────────────────────────────────────────
write_gate_summary() {
    local result="$1" summary="$ROOT/build/gates-last-run.json"
    mkdir -p "${summary%/*}"
    "$PYTHON" - "$summary" "$BASE" "$result" "$ctest_failure_log" "$ctest_failure_recording_error_log" "${failed_gates[*]-}" <<'PY_SUMMARY'
import json, pathlib, subprocess, sys
summary, base, result, failures, recording_errors, failed_gates_text = sys.argv[1:]
head = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
items = []
path = pathlib.Path(failures)
if path.exists():
    for line in path.read_text(encoding="utf-8").splitlines():
        suite, status, name = line.split("\t", 2)
        items.append({"suite": suite, "status": status, "name": name})
failed_gates = failed_gates_text.split() if failed_gates_text else []
suites = [{"name": "gates", "result": result}]
for suite in sorted({item["suite"] for item in items}):
    suites.append({"name": suite, "type": "ctest", "result": "failed"})
error_path = pathlib.Path(recording_errors)
errors = error_path.read_text(encoding="utf-8").splitlines() if error_path.exists() else []
out = {"base": base, "head": head, "suites": suites,
       "failed_gates": failed_gates, "ctest_failures": items,
       "ctest_failure_recording_errors": errors, "result": result}
pathlib.Path(summary).write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8")
PY_SUMMARY
}
diff_cover_hint() {
    if [ "$gate_host_builds_skipped" -eq 1 ]; then
        echo "  Diff-coverage NOT run, and refused on this gate host. Run it on a" >&2
        echo "  TARTCI_ROLE=light host (m1) or a disposable VM:" >&2
    else
        echo "  Diff-coverage NOT run (slow). When you want it:" >&2
    fi
    echo "    tools/scripts/local_diff_cover.sh [test_target ...]" >&2
}
echo "" >&2
not_checked=0
if [ -s "$not_checked_log" ]; then
    not_checked="$(grep -c "NOT CHECKED" "$not_checked_log" || true)"
    echo "▸ NOT CHECKED here (${not_checked}): these did not run, so the verdict below does not cover them" >&2
    sed 's/^/  /' "$not_checked_log" >&2
    echo "" >&2
fi
no_build="$(sed -n 's/^\[[^]]*\] NO USABLE BUILD: //p' "$not_checked_log" | head -n 1)"
if [ "$fail" -eq 0 ] && { [ "$not_checked" -gt 0 ] || [ -n "$no_build" ]; }; then
    echo "gates: ✓ PASSED WITH ${not_checked} NOT CHECKED (listed above) — not a full pass." >&2
    if [ -n "$no_build" ]; then
        echo "gates: no usable configured build: ${no_build}" >&2
        echo "       Configure one with Ninja (pulp build), or set PULP_GATES_BUILD_DIR." >&2
    fi
    echo "" >&2
    write_gate_summary "passed-with-not-checked"
    diff_cover_hint
    exit 0
elif [ "$fail" -eq 0 ]; then
    if [ "$local_only" -eq 1 ]; then
        echo "gates: local checks passed" >&2
    else
        echo "gates: ✓ all gates pass — safe to push." >&2
    fi
    echo "" >&2
    write_gate_summary "passed"
    diff_cover_hint
    exit 0
else
    write_gate_summary "failed"
    failed_gates_joined=$(printf '%s, ' ${failed_gates[@]+"${failed_gates[@]}"})
    failed_gates_joined=${failed_gates_joined%, }
    echo "gates: failed: ${failed_gates_joined}" >&2
    echo "gates: ✗ one or more gates failed (see above)." >&2
    echo "" >&2
    echo "  Fix the listed gate(s), then re-run gates.sh. After it goes" >&2
    echo "  green, the pre-push hook will pass and you avoid burning a" >&2
    echo "  15-30 min CI roundtrip on the same problem." >&2
    echo "" >&2
    echo "  If you genuinely need to push past a single gate (e.g., diff-cover" >&2
    echo "  build-cov hits the ring crate compile bug), use the SURGICAL bypass:" >&2
    echo "    PULP_DISABLE_PREPUSH_DIFF_COVER=1 git push    # diff-cover only" >&2
    echo "  NOT the nuclear bypass:" >&2
    echo "    PULP_SKIP_PREPUSH=1 git push                  # also skips fast checks (avoid)" >&2
    exit 1
fi
