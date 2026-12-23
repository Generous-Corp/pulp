#!/usr/bin/env bash
# Shared policy for expensive local gates on tartci hosts that serve the gate.
# Host identity comes from tartci's profile, never from the macOS hostname.

# The tartci binary, or nothing. tartci installs to ~/.local/bin, which a
# launchd job, a sandboxed agent shell or a stripped-PATH hook may not have
# on PATH, so that location is checked too. PULP_TARTCI_BIN is a test hook:
# it names a fake profile, and one that does not exist is ignored rather than
# read as "no tartci", so it cannot hide the real binary.
pulp_gate_host_tartci() {
    local candidate
    for candidate in "${PULP_TARTCI_BIN:-}" "$(command -v tartci 2>/dev/null || true)" \
            "${HOME:+$HOME/.local/bin/tartci}"; do
        if [ -n "$candidate" ] && [ -x "$candidate" ] && [ ! -d "$candidate" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    return 1
}

# Prints the profile. Returns 1 when there is no tartci (not a fleet host) and
# 2 when a tartci exists but its profile cannot be read.
pulp_gate_host_profile() {
    local tartci_bin profile
    tartci_bin="$(pulp_gate_host_tartci)" || return 1
    profile="$("$tartci_bin" host-profile 2>/dev/null)" || return 2
    printf '%s\n' "$profile"
}

pulp_gate_host_profile_value() {
    awk -F= -v key="$1" '$1 == key { sub(/^[^=]*=/, ""); print; exit }' <<<"$2"
}

# Every fleet host reports TARTCI_SERVES_GATE=1, so that field alone cannot
# pick the hosts to protect. TARTCI_ROLE does: `light` hosts lend spare
# capacity to the gate and keep room for local suites, while
# `dedicated-builder` and `dev-overflow` hosts carry the required gate VMs and
# a local suite competes with them. It fails closed: an unknown role, a
# profile without TARTCI_SERVES_GATE, or a tartci whose host-profile fails is
# treated as reserved. Only the absence of tartci means "not a fleet host".
pulp_gate_host_builds_reserved() {
    local profile rc serves role
    if [ -n "${PULP_GATE_CALLER_LEASE:-}" ]; then
        pulp_gate_host_use_lease || exit 75
    fi
    profile="$(pulp_gate_host_profile)"
    rc=$?
    if [ "$rc" -eq 1 ]; then
        return 1
    fi
    if [ "$rc" -ne 0 ]; then
        PULP_GATE_HOST_ROLE="unknown: tartci host-profile failed"
        return 0
    fi
    serves="$(pulp_gate_host_profile_value TARTCI_SERVES_GATE "$profile")"
    case "$serves" in
        0) return 1 ;;
        1) ;;
        *)
            PULP_GATE_HOST_ROLE="unknown: profile has no TARTCI_SERVES_GATE"
            return 0 ;;
    esac
    role="$(pulp_gate_host_profile_value TARTCI_ROLE "$profile")"
    PULP_GATE_HOST_ROLE="${role:-unknown}"
    case "$role" in
        light) return 1 ;;
        dedicated-builder|dev-overflow)
            if pulp_gate_host_use_lease; then return 1; fi ;;
    esac
    return 0
}

# Read both sides of renames and keep Git errors distinct from an empty diff.
pulp_gate_host_diff_needs_compiles() {
    local base path diff_status needed=1
    base="$(git merge-base "$1" "$2")" || return 2
    git diff --no-renames --name-only -z "$base" "$2" -- | (
        while IFS= read -r -d '' path; do
            case "$path" in
                *.c|*.cc|*.cpp|*.m|*.mm|*.h|*.hpp|*.inl|*.cmake|CMakeLists.txt|*/CMakeLists.txt)
                    needed=0 ;;
            esac
        done
        exit "$needed"
    )
    diff_status=("${PIPESTATUS[@]}")
    [ "${diff_status[0]}" -eq 0 ] || return 2
    return "${diff_status[1]}"
}

# The one local CMake run a reserved host still allows: a configure-only tree
# for the generated test manifests (the changed-surface families, the script
# inputs, the source-selftest manifest, the consumption census), which their
# generators read from the CTest inventory and the file-API codemodel and never
# from a compile. Its bounds, enforced by tools/scripts/configure_only.py:
#   - configure only: no build step runs. A build command is refused up front,
#     and a .ninja_log or an object file outside CMake's own configure probes
#     fails the run, checked after the configure and again after the command
#     run against the tree;
#   - a temporary build-configure-only.* directory under the worktree, removed
#     afterwards (success, failure or SIGTERM, which TERMs the governor so it
#     releases its lease); a leftover tree is swept at the next start;
#   - governed: the configure AND the command run under
#     tools/ci/governed-build.sh with PULP_BUILD_CLASS=background and
#     PULP_BUILD_JOBS=1 (one background core), at nice 10. The dependency
#     steps before it (setup.sh --deps-only, npm ci for the jsx runtime) run at
#     nice 10 outside the governor: shared-cache fetches, no compile.
# Compiles, a kept build tree and diff-coverage stay refused (pulp_gate_host_skip_line).
# The build-free Python lanes run here under gates.sh at nice 19 and background
# QoS, at most two suites at a time, each lane under a wall-time cap that holds
# even if the wrapper is killed (tools/scripts/run_capped.py). The suites that
# configure or compile something are left out (source_selftests.py --no-compile).
# There is no tartci lease on these lanes; the bound is priority, not a share.
pulp_gate_host_configure_only_allowance() {
    echo "[gate-host] ALLOWED configure-only for the generated test manifests: a temporary build-configure-only.* tree under the worktree, governed (one background core), no compile, removed afterwards (tools/scripts/configure_only.py). Regenerate the families file here with: python3 tools/scripts/changed_surface_script_families.py --configure-only --write" >&2
}

pulp_gate_host_skip_line() {
    local skipped="$1"
    echo "[gate-host] REFUSED ${skipped}: tartci host-profile says this host serves the required gate (TARTCI_ROLE=${PULP_GATE_HOST_ROLE:-unknown}), and a local suite here starves its gate VMs. Run ${2:-tools/scripts/gates.sh origin/main} from a Pulp worktree on a TARTCI_ROLE=light host (m1) or a disposable VM; CI runs these suites on the PR either way." >&2
}

# A supplied ID must resolve to the live caller before it changes gate policy.
pulp_gate_host_use_lease() {
    [ -n "${LEASED_BUILD_ID:-}" ] || { [ -z "${PULP_GATE_CALLER_LEASE:-}" ] || exit 75; return 1; }
    local jobs binary
    binary="$(pulp_gate_host_tartci)" || { [ -z "${PULP_GATE_CALLER_LEASE:-}" ] || exit 75; return 1; }
    jobs="$(PULP_TARTCI_BIN="$binary" bash "$(dirname "${BASH_SOURCE[0]}")/../ci/governed-build.sh" --held-lease-jobs)" || {
        [ -z "${PULP_GATE_CALLER_LEASE:-}" ] || exit 75
        return 1
    }
    export PULP_TARTCI_BIN="$binary" PULP_TARTCI_LEASE_HELD=1 PULP_GATE_CALLER_LEASE=1
    export PULP_BUILD_JOBS="$jobs" CMAKE_BUILD_PARALLEL_LEVEL="$jobs"
    export CTEST_PARALLEL_LEVEL="$jobs" CARGO_BUILD_JOBS="$jobs"
    export PULP_DIFF_COVER_TEST_JOBS="$jobs"
}

pulp_gate_host_compiles_possible() {
    local profile role
    profile="$(pulp_gate_host_profile)" || return 1
    role="$(pulp_gate_host_profile_value TARTCI_ROLE "$profile")"
    case "$role" in
        light) return 0 ;;
        dedicated-builder|dev-overflow)
            [ -f "$HOME/bin/leased-build" ] && [ -x "$HOME/bin/leased-build" ] && command -v tartci >/dev/null ;;
        *) return 1 ;;
    esac
}
