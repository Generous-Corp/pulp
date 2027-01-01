#!/bin/bash
# Pulp development environment setup
# Run this after cloning to bootstrap a working build environment.
#
# Usage:
#   ./setup.sh              # Interactive setup
#   ./setup.sh --ci         # Non-interactive (CI/automation)
#   ./setup.sh --deps-only  # Bootstrap dependencies without configuring/building
#   ./setup.sh --non-interactive # Never prompt or install system packages
#   ./setup.sh --dry-run    # Show what would be done without doing it
#   ./setup.sh --debug      # Configure/build Debug instead of Release
#   ./setup.sh --examples   # Also build the example projects
#   ./setup.sh --link-cached-sdks # Link VST3/AudioUnit SDKs from the shared cache
#   ./setup.sh --print-plan # Print the resolved configure/build plan and exit
#   ./setup.sh --print-skia-ci-dest # Resolve the exact CI cache generation

set -e

# Give up on a git connection that has gone silent for a minute, so the retries
# below can start instead of waiting forever.
export GIT_HTTP_LOW_SPEED_LIMIT="${GIT_HTTP_LOW_SPEED_LIMIT:-1}"
export GIT_HTTP_LOW_SPEED_TIME="${GIT_HTTP_LOW_SPEED_TIME:-60}"

# ── Configuration ────────────────────────────────────────────────────────────

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DRY_RUN=false
CI_MODE=false
DEPS_ONLY=false
NON_INTERACTIVE=false
PRINT_SKIA_CI_DEST=false
PRINT_PLAN=false
LINK_CACHED_SDKS=false
ERRORS=0
PULP_UI="${PULP_UI:-vellum}"

case "$PULP_UI" in
    vellum|none) ;;
    *)
        echo "setup.sh: unknown PULP_UI=$PULP_UI (expected vellum or none)" >&2
        exit 2
        ;;
esac

# Bootstrap builds Release without examples. Release is this repo's documented
# default build type, and a from-scratch examples tree is a long cost nobody
# asked for when the goal is a working checkout. Both are opt-in below, and the
# resulting configure matches the required CI gate's own arguments.
BUILD_TYPE=Release
BUILD_EXAMPLES=OFF

for arg in "$@"; do
    case "$arg" in
        --dry-run) DRY_RUN=true ;;
        --ci)      CI_MODE=true ;;
        --deps-only) DEPS_ONLY=true ;;
        --non-interactive) NON_INTERACTIVE=true ;;
        --print-skia-ci-dest) PRINT_SKIA_CI_DEST=true ;;
        --debug)   BUILD_TYPE=Debug ;;
        --release) BUILD_TYPE=Release ;;
        --examples) BUILD_EXAMPLES=ON ;;
        --no-examples) BUILD_EXAMPLES=OFF ;;
        --print-plan) PRINT_PLAN=true ;;
        --link-cached-sdks) LINK_CACHED_SDKS=true ;;
        --help|-h)
            echo "Usage: ./setup.sh [--ci] [--deps-only] [--non-interactive] [--dry-run]"
            echo ""
            echo "Options:"
            echo "  --ci        Non-interactive CI mode; validates host tools and provisions Skia/LFS"
            echo "  --deps-only Bootstrap external dependencies and stop before configure/build"
            echo "  --non-interactive Never prompt or install missing system packages"
            echo "  --dry-run   Show what would be done without doing it"
            echo "  --debug     Configure/build Debug (default: Release)"
            echo "  --release   Configure/build Release (the default)"
            echo "  --examples  Also build the example projects (default: off)"
            echo "  --no-examples Skip the example projects (the default)"
            echo "  --link-cached-sdks Link the VST3 and AudioUnit SDKs from the shared cache, then exit (3 if the cache lacks them)"
            echo "  --print-plan Print the resolved configure/build plan and exit"
            echo "  --print-skia-ci-dest Print the manifest-selected CI Skia cache and exit"
            exit 0
            ;;
    esac
done

# A fresh build dir gets Ninja when it is available, like `pulp build`: the
# default Makefiles generator rebuilds and relinks far more slowly. CMake cannot
# switch an existing cache's generator, so an existing dir keeps its own.
GENERATOR=""
if [ ! -f "$REPO_ROOT/build/CMakeCache.txt" ] && command -v ninja >/dev/null 2>&1; then
    GENERATOR=Ninja
fi

# The resolved plan is the one testable artifact of the argument parsing above,
# so expose it directly instead of making a caller infer it from a full run.
if $PRINT_PLAN; then
    echo "build_type=$BUILD_TYPE"
    echo "examples=$BUILD_EXAMPLES"
    echo "deps_only=$DEPS_ONLY"
    echo "ui=$PULP_UI"
    echo "generator=${GENERATOR:-default}"
    echo "configure=cmake ${GENERATOR:+-G $GENERATOR }-S $REPO_ROOT -B $REPO_ROOT/build -DCMAKE_BUILD_TYPE=$BUILD_TYPE -DPULP_BUILD_EXAMPLES=$BUILD_EXAMPLES"
    exit 0
fi

# ── Helpers ──────────────────────────────────────────────────────────────────

info()  { echo "  ✓ $*"; }
warn()  { echo "  ⚠ $*"; }
fail()  { echo "  ✗ $*"; ERRORS=$((ERRORS + 1)); }
step()  { echo ""; echo "── $* ──"; }

# SDK destinations must stay in the checkout, even when its tracked external
# entry is a symlink. An absent directory may be created by the writer later.
check_external_directory() {
    local root="$1" physical_root physical_external
    # A root that does not exist yet has no external entry to follow.
    [ -e "$root" ] || [ -L "$root" ] || return 0
    physical_root="$(cd "$root" 2>/dev/null && pwd -P)" || return 4
    if [ -L "$physical_root/external" ] || { [ -e "$physical_root/external" ] && [ ! -d "$physical_root/external" ]; }; then
        echo "setup.sh: external must be a real directory inside the checkout" >&2
        return 4
    fi
    if [ -d "$physical_root/external" ]; then
        physical_external="$(cd "$physical_root/external" && pwd -P)" || return 4
        if [ "$physical_external" != "$physical_root/external" ]; then
            echo "setup.sh: external must be a real directory inside the checkout" >&2
            return 4
        fi
    fi
}
dry()   { if $DRY_RUN; then echo "  [dry-run] $*"; return 0; fi; return 1; }

# Pulp redistributes VST3 headers inside its own MIT-licensed SDK artifacts, so
# the checked-out tree must be MIT. Tags before v3.8.0 licensed the SDK under
# "Steinberg VST3 License OR GPLv3", which is incompatible with that. Fail
# loudly rather than let a drifted pin ship a non-redistributable tree.
#
# The license is declared in per-directory LICENSE.txt files, not in source
# headers (which only reference the nearest LICENSE), so the LICENSE files are
# what gets scanned. Match on "General Public License": v3.7.12 words it
# "General Public License (GPL) Version 3", never "GNU General Public License",
# and a bare "GPL" would false-positive on identifiers like gPluginFactory.
# Only the directories Pulp compiles and installs are scanned — doc/ ships
# dual-licensed jquery.js and the samples vendor their own third-party deps.
assert_vst3_license_is_mit() {
    local dir="$1"
    local license="$dir/LICENSE.txt"

    if [ ! -f "$license" ]; then
        fail "VST3 SDK: LICENSE.txt missing at $license — cannot verify license"
        return 1
    fi

    if ! grep -q "MIT License" "$license"; then
        fail "VST3 SDK: $license is not MIT — pin must stay at v3.8.0 or newer"
        return 1
    fi

    local f
    for f in "$dir/LICENSE.txt" "$dir/pluginterfaces/LICENSE.txt" \
             "$dir/base/LICENSE.txt" "$dir/public.sdk/LICENSE.txt"; do
        [ -f "$f" ] || continue
        if grep -q "General Public License" "$f"; then
            fail "VST3 SDK: ${f#"$dir"/} offers a GPL alternative — tree is not MIT-only"
            return 1
        fi
    done

    info "VST3 SDK license verified MIT"
    return 0
}

prepend_path_if_dir() {
    local dir="$1"
    [ -n "$dir" ] || return 0
    [ -d "$dir" ] || return 0

    case ":$PATH:" in
        *":$dir:"*) ;;
        *) PATH="$dir:$PATH" ;;
    esac
}

prompt_yn() {
    if $NON_INTERACTIVE; then return 1; fi
    if $CI_MODE; then return 0; fi
    local prompt="$1 [Y/n] "
    read -r -p "$prompt" response
    case "$response" in
        [nN]*) return 1 ;;
        *) return 0 ;;
    esac
}

dependency_bootstrap_error_count() {
    echo $((ERRORS - DEPENDENCY_ERRORS_START))
}

dependency_bootstrap_exit_error_count() {
    if $CI_MODE; then
        # CI uses --deps-only as both dependency materialization and host
        # admission, so compiler/CMake/LFS failures must remain fatal.
        echo "$ERRORS"
    else
        dependency_bootstrap_error_count
    fi
}

skia_has_lfs_pointer() {
    local skia_check="$1"
    local candidate

    candidate="$(find "$skia_check" \( -name "*.a" -o -name "*.lib" \) -print -quit 2>/dev/null || true)"
    [ -n "$candidate" ] || return 1
    [ -f "$candidate" ] || return 1
    head -1 "$candidate" 2>/dev/null | grep -q "version https://git-lfs"
}

resolve_skia_ci_dest() {
    if [ "${PULP_SETUP_SKIA_PER_WORKTREE:-0}" = 1 ]; then
        printf '%s\n' "$REPO_ROOT/external/skia-build"
    elif [ "${PULP_SKIA_CACHE_KEYING:-1}" = 1 ]; then
        local cache_root="${PULP_SKIA_CACHE_ROOT:-$HOME/.cache/pulp/skia}"
        (cd "$REPO_ROOT" && python3 tools/scripts/fetch_skia_for_release.py \
            darwin-arm64 --cache-root "$cache_root" --print-cache-dest)
    else
        printf '%s\n' "${PULP_SKIA_CACHE:-$HOME/.cache/pulp/skia-build}"
    fi
}

if $PRINT_SKIA_CI_DEST; then
    resolve_skia_ci_dest
    exit 0
fi

fetchcontent_cache_root() {
    if [ -n "${PULP_SHARED_FETCHCONTENT_SOURCE_DIR:-}" ]; then
        # Absolute, because callers change directory (the primer works inside its
        # staging checkout) and derive the target, stage and lock paths from it.
        case "$PULP_SHARED_FETCHCONTENT_SOURCE_DIR" in
            /*|[A-Za-z]:*) echo "$PULP_SHARED_FETCHCONTENT_SOURCE_DIR" ;;
            *) echo "$PWD/$PULP_SHARED_FETCHCONTENT_SOURCE_DIR" ;;
        esac
        return
    fi

    case "$PLATFORM" in
        macOS)
            echo "$HOME/Library/Caches/Pulp/fetchcontent-src"
            ;;
        Windows)
            if [ -n "${LOCALAPPDATA:-}" ]; then
                echo "$LOCALAPPDATA/Pulp/fetchcontent-src"
            else
                echo "$HOME/AppData/Local/Pulp/fetchcontent-src"
            fi
            ;;
        *)
            echo "${XDG_CACHE_HOME:-$HOME/.cache}/pulp/fetchcontent-src"
            ;;
    esac
}

fetchcontent_cache_dir_name() {
    local base_name="$1"
    local ref="$2"
    local sanitized_ref

    sanitized_ref="$(printf '%s' "$ref" | tr -c 'A-Za-z0-9._-' '_' | tr -s '_')"
    sanitized_ref="${sanitized_ref#_}"
    sanitized_ref="${sanitized_ref%_}"

    if [ -n "$sanitized_ref" ]; then
        printf '%s-%s\n' "$base_name" "$sanitized_ref"
    else
        printf '%s\n' "$base_name"
    fi
}

find_local_git_seed() {
    local repo="$1"
    local exclude_path="$2"
    local candidate
    local remote

    if [ -d "$FETCHCONTENT_CACHE_ROOT" ]; then
        while IFS= read -r -d '' candidate; do
            [ "$candidate" = "$exclude_path" ] && continue
            [ -d "$candidate/.git" ] || continue
            remote="$(git -C "$candidate" remote get-url origin 2>/dev/null || true)"
            if [ "$remote" = "$repo" ]; then
                printf '%s\n' "$candidate"
                return 0
            fi
        done < <(find "$FETCHCONTENT_CACHE_ROOT" -mindepth 1 -maxdepth 1 -type d -print0 2>/dev/null)
    fi

    if [ -d "$REPO_ROOT/build/_deps" ]; then
        while IFS= read -r -d '' candidate; do
            [ -d "$candidate/.git" ] || continue
            remote="$(git -C "$candidate" remote get-url origin 2>/dev/null || true)"
            if [ "$remote" = "$repo" ]; then
                printf '%s\n' "$candidate"
                return 0
            fi
        done < <(find "$REPO_ROOT/build/_deps" -mindepth 1 -maxdepth 1 -type d -name '*-src' -print0 2>/dev/null)
    fi

    if [ -d "$REPO_ROOT/external" ]; then
        while IFS= read -r -d '' candidate; do
            [ -d "$candidate/.git" ] || continue
            remote="$(git -C "$candidate" remote get-url origin 2>/dev/null || true)"
            if [ "$remote" = "$repo" ]; then
                printf '%s\n' "$candidate"
                return 0
            fi
        done < <(find "$REPO_ROOT/external" -mindepth 1 -maxdepth 1 -type d -print0 2>/dev/null)
    fi

    return 1
}

# Whether a real (non-symlink) dependency checkout sits on the same commit as
# the shared cache for the CURRENT pin. Answers "yes" whenever it cannot tell —
# a tree with no .git (an unpacked release), or a cache not provisioned yet — so
# an honest unknown never fails the setup.
git_checkout_matches_cache() {
    local local_dir="$1"
    local shared_dir="$2"

    git -C "$local_dir" rev-parse --git-dir >/dev/null 2>&1 || return 0
    [ -d "$shared_dir/.git" ] || return 0

    local have want
    have="$(git -C "$local_dir" rev-parse HEAD 2>/dev/null || true)"
    want="$(git -C "$shared_dir" rev-parse HEAD 2>/dev/null || true)"
    [ -n "$have" ] && [ -n "$want" ] || return 0
    [ "$have" = "$want" ]
}

replace_shared_source_link() (
    local shared_dir="$1" local_dir="$2" staging_dir
    check_external_directory "$(dirname "$(dirname "$local_dir")")" || return 4
    staging_dir="$(mktemp -d "${local_dir}.link.XXXXXX")" || return 1
    trap 'rm -f "$staging_dir/link"; rmdir "$staging_dir"' EXIT

    # Stage beside the destination so the rename stays on the same filesystem.
    MSYS=winsymlinks:nativestrict ln -s "$shared_dir" "$staging_dir/link" || return 1
    [ -L "$local_dir" ] || return 1
    case "$OSTYPE" in
        darwin*|*bsd*) mv -fh "$staging_dir/link" "$local_dir" ;;
        *)             mv -fT "$staging_dir/link" "$local_dir" ;;
    esac
)

reuse_shared_git_source() {
    local label="$1"
    local shared_dir="$2"
    local local_dir="$3"
    local marker_path="$4"

    check_external_directory "$(dirname "$(dirname "$local_dir")")" || return 4

    if [ ! -L "$local_dir" ] && [ -e "$local_dir" ]; then
        # A real directory is developer-managed (a hand clone, an unpacked
        # release), so never delete it, but say so loudly: a stale one builds
        # everything against the wrong version in silence.
        if [ ! -e "$local_dir/$marker_path" ]; then
            fail "$label at $local_dir is missing $marker_path — remove the directory and re-run ./setup.sh"
            return 1
        fi
        if ! git_checkout_matches_cache "$local_dir" "$shared_dir"; then
            fail "$label at $local_dir is not at the pinned ref (pin: $shared_dir) — remove the directory and re-run ./setup.sh"
            return 1
        fi
        info "$label present"
        return 0
    fi

    if [ ! -d "$shared_dir/.git" ]; then
        warn "Shared $label cache at $shared_dir is missing .git"
        return 1
    fi
    if [ ! -e "$shared_dir/$marker_path" ]; then
        warn "Shared $label cache at $shared_dir is missing $marker_path"
        return 1
    fi

    # A symlink is current only if it points at the shared cache for the ref
    # pinned now. The cache directory name embeds the ref, so after a re-pin an
    # old link keeps resolving and the build silently uses the previous SDK
    # version. Repoint it. The shared cache is validated above first, and the
    # replacement is a same-filesystem rename, so a failed or invalid cache
    # never leaves the link missing.
    if [ -L "$local_dir" ]; then
        if [ "$(readlink "$local_dir")" = "$shared_dir" ]; then
            info "$label linked from shared cache"
            return 0
        fi
        info "Relinking $label from shared cache..."
        if ! dry "replace link $local_dir with $shared_dir" &&
            ! replace_shared_source_link "$shared_dir" "$local_dir"; then
            fail "Could not replace $label link at $local_dir"
            return 1
        fi
    elif ! mkdir -p "$(dirname "$local_dir")"; then
        return 1
    elif [ "$PLATFORM" = "Windows" ]; then
        info "Cloning $label from shared cache..."
        dry "git -c protocol.file.allow=always clone --local --no-hardlinks $shared_dir $local_dir" || {
            if ! git -c protocol.file.allow=always clone --local --no-hardlinks "$shared_dir" "$local_dir" >/dev/null 2>&1; then
                git -c protocol.file.allow=always clone "$shared_dir" "$local_dir" || return 1
            fi
        }

        if [ -f "$local_dir/.gitmodules" ]; then
            while read -r key submodule_path; do
                submodule_name="${key#submodule.}"
                submodule_name="${submodule_name%.path}"
                git -C "$local_dir" config "submodule.${submodule_name}.url" "${shared_dir}/${submodule_path}" || return 1
            done < <(git -C "$local_dir" config --file .gitmodules --get-regexp '^submodule\..*\.path$')

            dry "git -c protocol.file.allow=always -C $local_dir submodule update --init --recursive" || \
                git -c protocol.file.allow=always -C "$local_dir" submodule update --init --recursive || {
                    fail "$label submodules are incomplete at $local_dir — remove the directory and re-run ./setup.sh"
                    return 1
                }
        fi
    else
        info "Linking $label from shared cache..."
        dry "ln -sn $shared_dir $local_dir" || ln -sn "$shared_dir" "$local_dir" || return 1
    fi

    if [ -e "$local_dir/$marker_path" ]; then
        info "$label ready"
    else
        fail "$label setup incomplete at $local_dir"
        return 1
    fi
}

wgpu_runtime_url_name() {
    local url_os=""
    local url_arch=""
    local url_compiler=""

    case "$PLATFORM" in
        macOS)
            url_os="macos"
            ;;
        Linux)
            url_os="linux"
            ;;
        Windows)
            url_os="windows"
            if command -v cl >/dev/null 2>&1; then
                url_compiler="msvc"
            else
                url_compiler="gnu"
            fi
            ;;
        *)
            return 1
            ;;
    esac

    case "$ARCH" in
        x86_64|amd64)
            url_arch="x86_64"
            ;;
        arm64|aarch64)
            url_arch="aarch64"
            ;;
        x86|i686)
            url_arch="i686"
            ;;
        *)
            return 1
            ;;
    esac

    if [ -n "$url_compiler" ]; then
        printf 'wgpu-%s-%s-%s-release\n' "$url_os" "$url_arch" "$url_compiler"
    else
        printf 'wgpu-%s-%s-release\n' "$url_os" "$url_arch"
    fi
}

# ── Shared source cache: locks and completion markers ───────────────────────
#
# A priming step holds `.<dir>.lock` (an mkdir lock) while it populates a cache
# directory. The lock records its owner so a lock left by a killed run is
# reclaimed instead of waited on forever, and a finished cache gets
# `.<dir>.complete` written LAST, so a directory that a killed run left empty or
# half-written never reads as ready.

# Only for a lock whose owner's liveness cannot be checked from this host (an
# owner on another machine, an unreadable pid, or no owner record): past this
# bound it is treated as abandoned. A live owner on this host is never reclaimed.
SOURCE_CACHE_LOCK_STALE_SECONDS="${PULP_SOURCE_CACHE_LOCK_STALE_SECONDS:-7200}"

source_cache_host() {
    hostname 2>/dev/null || uname -n 2>/dev/null || echo unknown
}

source_cache_pid_alive() {
    ps -p "$1" >/dev/null 2>&1
}

source_cache_owner_field() {
    printf '%s\n' "$1" | sed -n "s/^$2=//p" | head -1
}

# reclaim_stale_source_cache_lock <lockdir> <label>
# Returns 0 after removing a lock whose owner is gone or which is past the
# staleness bound; 1 when the lock is live, already gone, or someone else is
# reclaiming it. Only the exact lock judged stale is removed: the owner record
# is re-read under a short reclaim mutex and must be unchanged.
reclaim_stale_source_cache_lock() {
    local lockdir="$1" label="$2" mutex="$1.reclaim"
    local owner pid host started now reason="" stale_minutes
    [ -d "$lockdir" ] || return 1
    owner="$(cat "$lockdir/owner" 2>/dev/null || true)"
    now="$(date +%s)"
    stale_minutes=$(( (SOURCE_CACHE_LOCK_STALE_SECONDS + 59) / 60 ))
    if [ -n "$owner" ]; then
        pid="$(source_cache_owner_field "$owner" pid)"
        host="$(source_cache_owner_field "$owner" host)"
        started="$(source_cache_owner_field "$owner" started)"
        if [ "$host" = "$(source_cache_host)" ] && [[ "$pid" =~ ^[0-9]+$ ]]; then
            # Liveness is knowable here, so it alone decides: a slow priming run
            # on a loaded host keeps its lock however long it takes.
            source_cache_pid_alive "$pid" \
                || reason="its owner (pid $pid) is no longer running"
        elif [[ "$started" =~ ^[0-9]+$ ]] \
            && [ $((now - started)) -ge "$SOURCE_CACHE_LOCK_STALE_SECONDS" ]; then
            # Another host, or an unreadable pid: age is the only evidence.
            reason="it has been held for $((now - started))s, past the ${SOURCE_CACHE_LOCK_STALE_SECONDS}s bound, by an owner whose liveness cannot be checked here"
        fi
    elif [ -n "$(find "$lockdir" -maxdepth 0 -mmin "+$stale_minutes" 2>/dev/null)" ]; then
        # The owner record is written just after mkdir, so a lock without one is
        # either being created right now or was left by a setup.sh that wrote no
        # owner. Only its age can tell those apart.
        reason="it has no owner record and is older than ${SOURCE_CACHE_LOCK_STALE_SECONDS}s"
    fi
    [ -n "$reason" ] || return 1

    if ! mkdir "$mutex" 2>/dev/null; then
        # A reclaim takes milliseconds; a mutex older than a minute is itself left over.
        if [ -n "$(find "$mutex" -maxdepth 0 -mmin +1 2>/dev/null)" ]; then
            rm -rf "$mutex"
        fi
        return 1
    fi
    if [ -d "$lockdir" ] && [ "$(cat "$lockdir/owner" 2>/dev/null || true)" = "$owner" ]; then
        warn "Reclaiming the shared $label source cache lock because $reason: $lockdir"
        rm -rf "$lockdir"
        rm -rf "$mutex"
        return 0
    fi
    rm -rf "$mutex"
    return 1
}

# describe_source_cache_lock_owner <lockdir>: one line naming who holds it.
# A live same-host owner is never reclaimed, so if its pid was reused by an
# unrelated long-lived process after the real owner died, the wait has no end.
# Naming the pid, its age and the command now running under it is what lets an
# operator see that case.
describe_source_cache_lock_owner() {
    local owner pid host started command age="?"
    owner="$(cat "$1/owner" 2>/dev/null || true)"
    [ -n "$owner" ] || { printf 'no owner record'; return; }
    pid="$(source_cache_owner_field "$owner" pid)"
    host="$(source_cache_owner_field "$owner" host)"
    started="$(source_cache_owner_field "$owner" started)"
    [[ "$started" =~ ^[0-9]+$ ]] && age="$(( $(date +%s) - started ))s"
    printf 'pid %s on %s, held %s' "${pid:-?}" "${host:-?}" "$age"
    if [ "$host" = "$(source_cache_host)" ] && [[ "$pid" =~ ^[0-9]+$ ]]; then
        command="$(ps -p "$pid" -o comm= 2>/dev/null | head -1)"
        [ -z "$command" ] || printf ', running %s' "$command"
    fi
}

# acquire_source_cache_lock <lockdir> <label>: blocks until this shell owns it.
acquire_source_cache_lock() {
    local lockdir="$1" label="$2" waited=0 misses=0 reason
    while ! reason="$(mkdir "$lockdir" 2>&1)"; do
        # An owner can release the lock between mkdir and the directory test.
        if [ ! -d "$lockdir" ]; then
            misses=$((misses + 1))
            if [ "$misses" -lt 4 ]; then continue; fi
            fail "Cannot create shared $label source cache lock $lockdir ($reason)" >&2
            return 73
        fi
        misses=0
        if reclaim_stale_source_cache_lock "$lockdir" "$label"; then
            continue
        fi
        # Say who holds it at once, then again every five minutes of waiting.
        if [ $((waited % 300)) -eq 0 ]; then
            info "Waiting for shared $label source cache lock ($(describe_source_cache_lock_owner "$lockdir")): $lockdir"
        fi
        waited=$((waited + 1))
        sleep 1
    done
    # The owner is this shell. In a ( ... ) subshell $$ still names the parent
    # and bash 3.2 (macOS /bin/bash) has no $BASHPID, so a child started
    # directly by this shell (not inside $( ), which would add a short-lived
    # intermediate process) reports it as its parent.
    {
        printf 'pid='
        sh -c 'echo $PPID'
        printf 'host=%s\nstarted=%s\n' "$(source_cache_host)" "$(date +%s)"
    } > "$lockdir/owner" || {
        release_source_cache_lock "$lockdir"
        return 73
    }
}

release_source_cache_lock() {
    rm -rf "$1" >/dev/null 2>&1 || true
}

source_cache_marker() {
    printf '%s/.%s.complete\n' "$FETCHCONTENT_CACHE_ROOT" "$1"
}

# Written as the last step of a successful priming, never before.
# An optional third argument records the verified archive digest.
mark_source_cache_complete() {
    {
        printf 'ref=%s\n' "$2"
        if [ -n "${3:-}" ]; then
            printf 'sha256=%s\n' "$3"
        fi
        printf 'completed=%s\n' "$(date +%s)"
    } > "$(source_cache_marker "$1").tmp" \
        && mv -f "$(source_cache_marker "$1").tmp" "$(source_cache_marker "$1")"
}

# Move an untrusted cache directory out of the way so the caller re-fetches it.
# Renaming first means a failed delete can never leave it looking ready.
discard_incomplete_source_cache() {
    local target="$1" label="$2" aside
    aside="${target}.incomplete.${RANDOM}${RANDOM}"
    warn "Shared $label source cache at $target is incomplete; re-fetching it"
    mv "$target" "$aside" || { fail "cannot move incomplete $label cache aside: $target"; return 1; }
    rm -rf "$aside" || warn "could not delete $aside; remove it by hand"
}

# A git cache is complete when HEAD resolves, the index equals HEAD's tree, and
# every tracked file exists. A clone killed before its first checkout has an
# empty index, so the worktree check alone (which reads the index) would pass it
# with no files on disk. Local modifications do not fail it: an older live
# worktree may legitimately have edited a legacy shared cache.
git_source_cache_is_complete() {
    local dir="$1"
    [ -d "$dir/.git" ] || return 1
    git -C "$dir" rev-parse -q --verify HEAD^{commit} >/dev/null 2>&1 || return 1
    git -C "$dir" diff-index --cached --quiet HEAD -- 2>/dev/null || return 1
    git_worktree_is_complete "$dir"
}

# SHA-256 of a file, with whichever tool this host has.
sha256_of_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    elif command -v openssl >/dev/null 2>&1; then
        openssl dgst -sha256 -r "$1" | awk '{print $1}'
    else
        return 1
    fi
}

# Digest of an extracted archive tree: SHA-256 over one "<path> <sha256>" line
# per regular file, sorted bytewise by path. Same value as
# tools/deps/wgpu_native_digests.py and pulp_wgpu_native_tree_sha256 in
# tools/cmake/PulpWgpuNative.cmake.
tree_sha256_of_dir() {
    local dir="$1" rel listing
    listing="$(mktemp "${TMPDIR:-/tmp}/pulp-tree.XXXXXX")" || return 1
    (
        cd "$dir" || exit 1
        find . -type f | sed 's|^\./||' | LC_ALL=C sort | while IFS= read -r rel; do
            printf '%s %s\n' "$rel" "$(sha256_of_file "$rel")" || exit 1
        done
    ) > "$listing" || { rm -f "$listing"; return 1; }
    sha256_of_file "$listing"
    local rc=$?
    rm -f "$listing"
    return $rc
}

# The pinned digests of a wgpu-native release asset, read from
# tools/deps/manifest.json (the wgpu-native entry's `artifacts`): prints
# "<archive sha256> <tree sha256>". Prints nothing and fails when the manifest
# has no pin for that asset and version.
wgpu_native_pinned_sha256() {
    local asset="$1" version="$2" py
    py="$(command -v python3 || command -v python || true)"
    [ -n "$py" ] || return 1
    "$py" -I - "$REPO_ROOT/tools/deps/manifest.json" "$asset" "$version" <<'PY'
import json, sys
manifest, asset, version = sys.argv[1:4]
for dep in json.load(open(manifest, encoding="utf-8"))["dependencies"]:
    if dep["name"] != "wgpu-native" or dep.get("version") != version:
        continue
    for art in dep.get("artifacts", []):
        if art.get("name") == asset:
            print(art["sha256"].lower(), art["tree_sha256"].lower())
            raise SystemExit(0)
raise SystemExit(1)
PY
}

fetchcontent_disconnected() {
    case "$(printf '%s' "${FETCHCONTENT_FULLY_DISCONNECTED:-}" | tr '[:upper:]' '[:lower:]')" in
        1|on|yes|true|y) return 0 ;;
        *) return 1 ;;
    esac
}

# Prime a shared cache directory from a release archive.
#   expected_sha256 (optional) — when set, the download is refused unless its
#   SHA-256 matches, an unverifiable local seed is never used, and the cache is
#   reused only if its completion marker records that same digest.
#   expected_tree_sha256 (optional) — lets a cache primed before the digest was
#   pinned be adopted in place when its files match, instead of re-fetched.
# FETCHCONTENT_FULLY_DISCONNECTED (ON/1/TRUE/YES in the environment) forbids the
# download: a cache that is not already complete is an error instead.
ensure_shared_archive_source() {
    local label="$1"
    local url="$2"
    local dir_name="$3"
    local seed_dir="$4"
    local expected_sha256="${5:-}"
    local expected_tree_sha256="${6:-}"
    local target="$FETCHCONTENT_CACHE_ROOT/$dir_name"
    local lockdir="$FETCHCONTENT_CACHE_ROOT/.${dir_name}.lock"

    local marker
    marker="$(source_cache_marker "$dir_name")"
    if [ ! -d "$lockdir" ] && [ -d "$target" ] && [ -f "$marker" ] \
        && { [ -z "$expected_sha256" ] || grep -Fqx "sha256=$expected_sha256" "$marker" 2>/dev/null; } \
        && [ -d "$target" ] && [ ! -d "$lockdir" ]; then
        return 0
    fi
    mkdir -p "$FETCHCONTENT_CACHE_ROOT" || return 73

    (
        set -e
        acquire_source_cache_lock "$lockdir" "$label" || exit 73
        # Expanded now: the trap runs after this function's locals are gone.
        # shellcheck disable=SC2064
        trap "release_source_cache_lock '$lockdir'" EXIT

        if [ -d "$target" ] && [ -e "$marker" ]; then
            if [ -z "$expected_sha256" ] || grep -qx "sha256=$expected_sha256" "$marker"; then
                return 0
            fi
            # Primed before its digest was pinned (or for another digest). Its
            # extracted files can still be checked against the pinned tree;
            # adopting a match in place keeps builds that read it undisturbed.
            if [ -n "$expected_tree_sha256" ] \
                && [ "$(tree_sha256_of_dir "$target" 2>/dev/null)" = "$expected_tree_sha256" ]; then
                info "Shared $label source cache matches its pinned tree digest; recording it"
                mark_source_cache_complete "$dir_name" "$url" "$expected_sha256" || exit 1
                return 0
            fi
            warn "Shared $label source cache at $target does not match the pinned digest; re-fetching it"
            rm -f "$marker"
        fi
        if [ -e "$target" ]; then
            discard_incomplete_source_cache "$target" "$label"
        fi

        if [ -z "$expected_sha256" ] && [ -d "$seed_dir" ]; then
            info "Seeding shared $label source cache from local directory: $seed_dir"
            if ! dry "cp -R $seed_dir $target"; then
                rm -rf "$target.partial"
                cp -R "$seed_dir" "$target.partial" || exit 1
                mv "$target.partial" "$target" || exit 1
                mark_source_cache_complete "$dir_name" "$url"
            fi
            return 0
        fi

        if fetchcontent_disconnected; then
            echo "  ✗ FETCHCONTENT_FULLY_DISCONNECTED is set, but the shared $label cache ($target) is not primed. Unset it and re-run ./setup.sh --deps-only while online." >&2
            exit 1
        fi

        info "Downloading shared $label source cache..."
        if dry "curl -L --fail --retry 5 --retry-all-errors --retry-delay 10 --connect-timeout 30 --speed-limit 1 --speed-time 60 $url -o $target.zip && verify sha256=${expected_sha256:-none} && extract $target.zip into $target"; then
            return 0
        fi

        local tmpdir
        tmpdir="$(mktemp -d "${TMPDIR:-/tmp}/pulp-${dir_name}.XXXXXX")"
        # shellcheck disable=SC2064
        trap "rm -rf '$tmpdir' >/dev/null 2>&1 || true; release_source_cache_lock '$lockdir'" EXIT
        # Release-asset hosts return transient 5xx and drop connections; one
        # such blip used to fail the whole bootstrap. --retry-all-errors also
        # retries HTTP errors that --fail turns into a non-zero exit, and each
        # attempt rewrites the same output file from the start.
        # Every step checks its own status. This subshell's `set -e` is inert
        # whenever a caller tests the result (`ensure_... || rc=$?`), and a
        # failed download must never be followed by a completion marker.
        curl -L --fail --retry 5 --retry-all-errors --retry-delay 10 --connect-timeout 30 --speed-limit 1 --speed-time 60 \
            "$url" -o "$tmpdir/archive.zip" || exit 1
        if [ -n "$expected_sha256" ]; then
            local found_sha256
            found_sha256="$(sha256_of_file "$tmpdir/archive.zip")" || {
                echo "  ✗ cannot verify $label: no sha256sum, shasum or openssl on PATH. Install one and re-run ./setup.sh." >&2
                exit 1
            }
            if [ "$found_sha256" != "$expected_sha256" ]; then
                {
                    echo "  ✗ refusing $label archive from $url: its SHA-256 does not match the pin."
                    echo "      expected: $expected_sha256"
                    echo "      found:    $found_sha256"
                    echo "    Nothing was extracted. If upstream legitimately republished the asset, verify it"
                    echo "    independently and update its sha256 in tools/deps/manifest.json; otherwise treat"
                    echo "    the download as compromised."
                } >&2
                exit 1
            fi
        fi
        # Extract beside the target and rename it into place, so a killed
        # extraction leaves only a .partial directory, never a half-filled cache.
        rm -rf "$target.partial"
        mkdir -p "$target.partial" || exit 1
        if command -v unzip >/dev/null 2>&1; then
            unzip -q "$tmpdir/archive.zip" -d "$target.partial" || exit 1
        else
            # Git Bash installations may omit unzip.
            local archive_path
            archive_path="$(CDPATH= cd -- "$tmpdir" && pwd -P)/archive.zip" || exit 1
            (CDPATH= cd -- "$target.partial" && cmake -E tar xf "$archive_path") || exit 1
        fi
        mv "$target.partial" "$target" || exit 1
        mark_source_cache_complete "$dir_name" "$url" "$expected_sha256" || exit 1
        rm -rf "$tmpdir"
    )
}

# The first retry delay in seconds: PULP_RETRY_SLEEP when it is a nonnegative
# integer (tests set 0), else 5. A malformed value must not break the
# arithmetic the backoff does with it.
retry_sleep_seconds() {
    case "${PULP_RETRY_SLEEP:-5}" in
        ''|*[!0-9]*) echo 5 ;;
        *) echo "$((10#${PULP_RETRY_SLEEP:-5}))" ;;
    esac
}

# Retry a git network command up to 3 times with exponential backoff.
# GitHub occasionally returns 5xx on git-over-https; without retry any
# transient outage fails the whole CI job. Applies to clone/fetch/
# submodule-update (the VST3 SDK in particular has five sub-submodules,
# any of which failing aborts the lot). See #418.
retry_git() {
    local label="$1"
    shift
    local attempts=3
    local sleep_s
    sleep_s="$(retry_sleep_seconds)"
    local i
    for i in $(seq 1 $attempts); do
        if "$@"; then
            return 0
        fi
        if [ "$i" -lt "$attempts" ]; then
            info "$label git attempt $i/$attempts failed; retrying in ${sleep_s}s..."
            sleep "$sleep_s"
            sleep_s=$((sleep_s * 2))
        fi
    done
    warn "$label git command failed after $attempts attempts"
    return 1
}

# git clone refuses to write into a non-empty target, so a generic
# retry_git around `git clone URL DEST` fails on attempt 2+ with
# "destination path already exists" instead of actually retrying
# the network fetch. Wrap clone with a clean-target-between-attempts
# shim so every retry starts from an empty destination.
retry_git_clone() {
    local label="$1"
    local target="${@: -1}"   # last positional arg is the destination
    shift
    local attempts=3
    local sleep_s
    sleep_s="$(retry_sleep_seconds)"
    local i
    for i in $(seq 1 $attempts); do
        if "$@"; then
            return 0
        fi
        if [ "$i" -lt "$attempts" ]; then
            # Scrub partial clone — safe because we're inside
            # ensure_shared_git_source's per-target lock and the
            # target only exists because an earlier attempt partially
            # wrote it.
            if [ -n "$target" ] && [ -e "$target" ]; then
                rm -rf "$target"
            fi
            info "$label clone attempt $i/$attempts failed; retrying in ${sleep_s}s..."
            sleep "$sleep_s"
            sleep_s=$((sleep_s * 2))
        fi
    done
    warn "$label clone failed after $attempts attempts"
    return 1
}

# Retry-on-failure wrapper around `ensure_shared_git_source`.
#
# Motivating incident (#1375): the v0.74.0 + v0.74.1 release-cli runs
# both died at the same point on the `windows-arm64` matrix leg —
# `Priming shared Yoga source cache...` immediately followed by
# `##[error]Process completed with exit code 127.`. 127 is the standard
# "command not found" exit, almost always a transient PATH / shell
# wrapper hiccup on Windows runners (cmd-vs-bash, MSYS-vs-Git-Bash,
# etc). The same priming step succeeded for the 5 deps before it on
# both runs, and succeeded entirely on v0.75.0 — so this is flaky,
# not deterministic, and the natural mitigation is a retry.
#
# Doing the retry inside `ensure_shared_git_source` doesn't help — the
# subshell uses `set -e` and a 127 inside it tears the function down
# before any inner retry can engage. Wrap the WHOLE call instead, and
# scrub any half-written target between attempts so the next try gets
# a clean clone path.
#
# Every shared-source priming call goes through this wrapper so the
# same flake doesn't migrate to a different dep next release.
ensure_shared_git_source_with_retry() {
    local label="$1"
    local repo="$2"
    local ref="$3"
    local dir_name="$4"
    local source_options="${5:-}"
    local target="$FETCHCONTENT_CACHE_ROOT/$dir_name"
    local lockdir="$FETCHCONTENT_CACHE_ROOT/.${dir_name}.lock"
    local attempts="${PULP_PRIMING_RETRY_ATTEMPTS:-3}"
    local sleep_s
    sleep_s="$(retry_sleep_seconds)"
    local i rc

    for i in $(seq 1 "$attempts"); do
        rc=0
        ensure_shared_git_source "$label" "$repo" "$ref" "$dir_name" "$source_options" || rc=$?
        # EX_CANTCREAT means we never owned the lock. Leave the target alone.
        if [ "$rc" -eq 73 ]; then return 73; fi
        if [ "$rc" -eq 0 ]; then
            if [ "$i" -gt 1 ]; then
                info "$label priming succeeded on attempt $i/$attempts"
            fi
            return 0
        fi
        if [ "$i" -lt "$attempts" ]; then
            warn "$label priming attempt $i/$attempts failed (exit=$rc) — retrying after ${sleep_s}s"
            # Scrub any partial target so the next attempt sees a clean
            # state. Mirrors retry_git_clone's per-attempt cleanup.
            if [ -e "$target" ]; then
                # Never remove a checkout that has reached the requested
                # commit: another worktree may already compile through it.
                # A failed submodule/network update is retried in place. A
                # checkout is discarded only when its own tracked files are
                # incomplete; a complete cache may already be in active use.
                if [ -d "$target/.git" ] \
                    && git -C "$target" cat-file -e "${ref}^{commit}" 2>/dev/null \
                    && git_worktree_is_complete "$target"; then
                    warn "$label cache reached $ref; retaining it for other worktrees during retry"
                else
                    rm -rf "$target"
                fi
            fi
            # The inner subshell may have died before its EXIT trap ran (SIGKILL,
            # 127); its lock names a pid that is gone, so reclaim exactly that.
            reclaim_stale_source_cache_lock "$lockdir" "$label" || true
            sleep "$sleep_s"
            sleep_s=$((sleep_s * 2))
        else
            fail "$label priming failed after $attempts attempts (last exit=$rc)"
            return "$rc"
        fi
    done
}

# A source cache is seeded by cloning any existing cache with the same
# origin, which can be a different version (find_local_git_seed matches on
# origin URL alone). Those caches are `--filter=blob:none` partial clones, and
# `git clone --local` copies the incomplete object store WITHOUT the promisor
# configuration that tells git it may still fetch the missing blobs on demand.
# Re-point the copy at the real remote so a checkout can materialize blobs the
# seed never had.
restore_partial_clone_wiring() {
    local dir="$1"
    local filter="$2"
    git -C "$dir" config extensions.partialClone origin
    git -C "$dir" config remote.origin.promisor true
    git -C "$dir" config remote.origin.partialclonefilter "${filter:-blob:none}"
}

git_partial_clone_filter() {
    git -C "$1" config remote.origin.partialclonefilter 2>/dev/null || true
}

# `git checkout` exits 0 even when it cannot read a blob: it prints
# "unable to read sha1 file", leaves that path deleted in the worktree, and
# still reports success. The exit code therefore proves nothing — a checkout
# has to be verified against the worktree afterwards.
#
# Submodules are excluded: they are still at the previous ref's commits until
# the `submodule update` below runs, so a re-pin legitimately leaves them
# reported as modified. Only the repo's own blobs are in question here.
git_worktree_is_complete() {
    # Completeness means every tracked file exists. Do not equate it with a
    # clean tree: an older live worktree may still have modified or untracked
    # files in a legacy shared cache, and retry cleanup must never delete that
    # cache merely because it is dirty.
    [ -z "$(git -C "$1" ls-files --deleted 2>/dev/null)" ]
}

# A source cache whose files are verified against pinned content digests must
# hold EXACTLY upstream's bytes. Git for Windows defaults core.autocrlf=true, so
# an ordinary checkout rewrites every LF to CRLF and each pinned SHA-256 then
# describes a file the checkout can never produce. Pin the conversion off for
# the one cache that is digest-verified, and leave every other clone — and the
# machine's own git config — untouched.
#
# The repo-local config covers every later checkout in this cache; the clone
# that first writes the worktree predates it and takes -c flags instead.
pin_source_cache_verbatim_eol() {
    local dir="$1"
    git -C "$dir" config core.autocrlf false
    git -C "$dir" config core.eol lf
}

# True when the worktree holds CRLF for a file the index stores as LF — the
# signature of a checkout written before the pin above was in place. Reported
# by git itself rather than inferred from a byte scan, so it cannot mistake a
# file that is genuinely CRLF upstream (i/crlf) for damage.
source_cache_has_converted_eol() {
    git -C "$1" ls-files --eol 2>/dev/null \
        | grep -qE '^i/lf[[:space:]]+w/crlf'
}

# Rewrite a converted worktree from the index, using the pin above.
#
# `git checkout --force -- .` is NOT enough and fails silently: git decides a
# file is already current from the index's cached stat data, and a CRLF checkout
# recorded its own stat when it was written. The comparison never reads the
# bytes, so an old cache is skipped and reports success. (It appears to work
# right after the bad checkout only because git still distrusts a stat from the
# same timestamp granularity and falls back to comparing content.)
# Dropping the index forces the re-scan; `reset --hard` then rebuilds both the
# index and the worktree from HEAD. This is gitattributes(5)'s own recipe for
# renormalising a checkout, and it needs no network even on a partial clone.
restore_source_cache_verbatim_eol() {
    local dir="$1"
    local index_path
    # --git-path answers relative to the repository unless GIT_DIR is absolute.
    index_path="$(git -C "$dir" rev-parse --git-path index)" || return 1
    case "$index_path" in /*) ;; *) index_path="$dir/$index_path" ;; esac
    # The index is rebuilt by the very next command; a failure between the two
    # leaves a cache the completeness check re-primes rather than trusts.
    rm -f "$index_path"
    git -C "$dir" reset --hard --quiet
}

# gpu_runtime_source_is_pin <dir> <commit>
#
# True only when <dir> IS the pinned gpu-runtime checkout in content: HEAD is the
# commit (replace refs off), every file of the sparse set hashes to the blob the
# pinned tree names, nothing untracked or ignored sits under it, and no
# skip-worktree or assume-unchanged bit hides an edit. The same predicate as
# pulp_check_shared_gpu_runtime_source in tools/cmake/PulpGpuRuntimeRecord.cmake,
# which the test suite runs against the same fixtures.
gpu_runtime_source_is_pin() (
    local dir="$1" ref="$2" flags status tree want have disk treefiles
    local -a g=(env -u GIT_DIR -u GIT_WORK_TREE -u GIT_INDEX_FILE
        GIT_NO_REPLACE_OBJECTS=1 GIT_OPTIONAL_LOCKS=0
        git --no-replace-objects -c core.quotepath=false
        "--git-dir=$dir/.git" "--work-tree=$dir")
    # A real .git directory: a file or symlink (or core.worktree in its config,
    # which --work-tree overrides) would point git at another tree than this one.
    [ -d "$dir/.git" ] && [ ! -L "$dir/.git" ] || return 1
    cd "$dir" 2>/dev/null || return 1
    [ "$("${g[@]}" rev-parse HEAD 2>/dev/null)" = "$ref" ] || return 1
    "${g[@]}" fsck --no-dangling >/dev/null 2>&1 || return 1
    flags="$("${g[@]}" ls-files -v -- gpu-runtime CMakeLists.txt cmake 2>/dev/null)" || return 1
    [ -n "$flags" ] || return 1
    if printf '%s\n' "$flags" | grep -qv '^H '; then return 1; fi
    # git's own result first: an unreadable status is not a clean one. Only the
    # exact Finder basename is ignored, as the CMake check does.
    status="$("${g[@]}" status --porcelain --untracked-files=all --ignored \
        -- gpu-runtime CMakeLists.txt cmake 2>/dev/null)" || return 1
    status="$(printf '%s\n' "$status" | grep -Ev '^.. (.*/)?\.DS_Store$' || true)"
    [ -z "$status" ] || return 1
    tree="$("${g[@]}" ls-tree -r "$ref" -- gpu-runtime CMakeLists.txt cmake 2>/dev/null)" || return 1
    [ -n "$tree" ] || return 1
    if printf '%s\n' "$tree" | grep -qv '^[0-7]* blob [0-9a-f]*	'; then return 1; fi
    want="$(printf '%s\n' "$tree" | sed -n 's/^[0-7]* blob \([0-9a-f]*\)	.*/\1/p')"
    treefiles="$(printf '%s\n' "$tree" | sed -n 's/^[0-7]* blob [0-9a-f]*	//p')"
    have="$(printf '%s\n' "$treefiles" | "${g[@]}" hash-object --no-filters --stdin-paths 2>/dev/null)" || return 1
    [ "$want" = "$have" ] || return 1
    # The files on disk are exactly the tree's files (.DS_Store is Finder noise).
    disk="$({ find gpu-runtime cmake \( -type f -o -type l \) 2>/dev/null; \
        [ -e CMakeLists.txt ] && echo CMakeLists.txt; } | grep -Ev '(^|/)\.DS_Store$' | LC_ALL=C sort)"
    [ "$disk" = "$(printf '%s\n' "$treefiles" | LC_ALL=C sort)" ] && [ . -ef "$dir" ]
)

# prime_gpu_runtime_source <repo-url> <commit> <dir-name>
#
# Primes the shared cache entry PulpGpuRuntime.cmake registers for the Vellum
# gpu-runtime source build (pulp_register_fetchcontent_source(vellum_gpu_runtime
# REF <pulp.lock vellum.sha>)). It is deliberately NOT ensure_shared_git_source:
# that helper keeps full history (hundreds of MiB, rsynced into every gate guest)
# and seeds from any local clone of the same origin, which could carry unpushed
# local branches into a guest. This one fetches exactly one commit, shallow,
# from the named repository only, and checks out only gpu-runtime/ plus the
# root CMakeLists.txt and cmake/ it reads through ../ (version, Skia/Dawn
# platform module). The entry is
# built beside its final name and renamed into place, so a half-written checkout
# is never visible (an old entry is absent for the instant between two renames). Network git runs with credential helpers emptied and no
# terminal prompt, so an auth challenge fails in seconds instead of hanging.
prime_gpu_runtime_source() {
    local repo="$1" ref="$2" dir_name="$3"
    local target="$FETCHCONTENT_CACHE_ROOT/$dir_name"
    local lockdir="$FETCHCONTENT_CACHE_ROOT/.${dir_name}.lock"

    if ! printf '%s' "$ref" | grep -Eq '^[0-9a-f]{40}$'; then
        fail "gpu-runtime pin '$ref' is not a full 40-character commit hash"
        return 1
    fi
    # A plan touches nothing: no lock, no cache root, no verification of an entry.
    if $DRY_RUN; then
        dry "verify the shared Vellum gpu-runtime source cache $target is $ref, or fetch that one commit (sparse) into it"
        return 0
    fi
    # A rename during verification must send us through the locked check.
    if [ ! -d "$lockdir" ] && gpu_runtime_source_is_pin "$target" "$ref" && [ ! -d "$lockdir" ]; then
        info "Shared Vellum gpu-runtime source cache already at $ref"
        return 0
    fi
    mkdir -p "$FETCHCONTENT_CACHE_ROOT" || return 73

    (
        set -e
        stage=""
        aside=""
        acquire_source_cache_lock "$lockdir" "Vellum gpu-runtime" || exit 73
        trap 'release_source_cache_lock "$lockdir"; [ -z "$stage" ] || rm -rf "$stage"; [ -z "$aside" ] || rm -rf "$aside"' EXIT

        if gpu_runtime_source_is_pin "$target" "$ref"; then
            info "Shared Vellum gpu-runtime source cache already at $ref"
            exit 0
        fi

        info "Priming shared Vellum gpu-runtime source cache (one commit, sparse)..."
        # A leftover entry that is not at the pin is replaced, never reused.
        stage="$target.stage.$$"
        rm -rf "$stage"
        mkdir -p "$stage"
        git -C "$stage" init -q
        # Byte-verified cache: no end-of-line conversion, whatever the user's
        # git configuration says, so the checkout hashes to the pinned blobs.
        pin_source_cache_verbatim_eol "$stage"
        git -C "$stage" remote add origin "$repo"
        git -C "$stage" sparse-checkout set --no-cone '/gpu-runtime/' '/CMakeLists.txt' '/cmake/'
        retry_git "Vellum gpu-runtime fetch $ref" \
            env GIT_TERMINAL_PROMPT=0 GIT_ASKPASS=/usr/bin/false \
                GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=credential.helper GIT_CONFIG_VALUE_0= \
                git -C "$stage" fetch -q --depth 1 origin "$ref"
        git -C "$stage" checkout -q --detach FETCH_HEAD
        if ! (cd "$stage" && gpu_runtime_source_is_pin "$stage" "$ref"); then
            fail "Vellum gpu-runtime checkout is not a clean copy of $ref"
            exit 1
        fi
        # Replace with the shortest gap git and mv allow: the old entry moves
        # aside, the verified one moves in, and the old one is removed. This is
        # not atomic. A configure that looks in that gap finds no shared entry
        # and fetches the pinned commit itself, which is slower but still the
        # pin. Each step is checked, because this runs inside an OR-list where
        # errexit is off.
        if [ -e "$target" ]; then
            aside="$target.old.$$"
            rm -rf "$aside"
            mv "$target" "$aside" || { fail "cannot move $target aside"; exit 1; }
            if ! mv "$stage" "$target"; then
                mv "$aside" "$target" || warn "could not restore $target from $aside"
                aside=""
                fail "cannot move the verified Vellum gpu-runtime checkout into $target"
                exit 1
            fi
            rm -rf "$aside"
            aside=""
        else
            mv "$stage" "$target" || { fail "cannot move the verified Vellum gpu-runtime checkout into $target"; exit 1; }
        fi
        stage=""
        mark_source_cache_complete "$dir_name" "$ref" || { fail "cannot record $target as complete"; exit 1; }
    )
}

git_source_cache_is_pin() (
    local target="$1" repo="$2" ref="$3" marker="$4" options="$5" modules
    export GIT_OPTIONAL_LOCKS=0 GIT_NO_LAZY_FETCH=1
    [ -d "$target/.git" ] && [ -f "$marker" ] || return 1
    cd "$target" 2>/dev/null || return 1
    [ "$(git remote get-url origin)" = "$repo" ] || return 1
    [ "$(git rev-parse --verify HEAD)" = "$(git rev-parse --verify "${ref}^{commit}")" ] || return 1
    git_source_cache_is_complete . || return 1
    if [[ " $options " == *" verbatim-eol "* ]]; then
        [ "$(git config --local core.autocrlf)" = false ] || return 1
        [ "$(git config --local core.eol)" = lf ] || return 1
        if source_cache_has_converted_eol .; then return 1; fi
    fi
    if [ -f .gitmodules ] && [[ " $options " != *" no-submodules "* ]]; then
        modules="$(git submodule status --recursive)" || return 1
        if printf '%s\n' "$modules" | grep -q '^[-+U]'; then return 1; fi
    fi
    grep -Fqx "ref=$ref" "$marker" && [ . -ef "$target" ]
)

ensure_shared_git_source() {
    local label="$1"
    local repo="$2"
    local ref="$3"
    local dir_name="$4"
    # Space-separated options:
    #   verbatim-eol   opt this cache out of git's end-of-line conversion; see
    #                  pin_source_cache_verbatim_eol.
    #   no-submodules  never initialize submodules. For a dependency whose
    #                  submodules Pulp does not compile, and whose CMake
    #                  declaration sets GIT_SUBMODULES "" to match, so priming
    #                  never reaches a network host the build does not need.
    local source_options="${5:-}"
    local verbatim_eol=""
    local init_submodules=true
    case " $source_options " in *" verbatim-eol "*) verbatim_eol="verbatim-eol" ;; esac
    case " $source_options " in *" no-submodules "*) init_submodules=false ;; esac
    local target="$FETCHCONTENT_CACHE_ROOT/$dir_name"
    local lockdir="$FETCHCONTENT_CACHE_ROOT/.${dir_name}.lock"
    local current_remote=""
    local seed_repo=""
    local checkout_ref="$ref"

    # The ${arr[@]+...} guard is what makes an EMPTY array safe to expand under
    # `set -u`, which the unit-test harness enables when it sources this file.
    local -a eol_cfg=()
    if [ "$verbatim_eol" = "verbatim-eol" ]; then
        eol_cfg=(-c core.autocrlf=false -c core.eol=lf)
    fi

    local marker
    marker="$(source_cache_marker "$dir_name")"
    if [ ! -d "$lockdir" ] && git_source_cache_is_pin "$target" "$repo" "$ref" "$marker" "$source_options" 2>/dev/null \
        && [ ! -d "$lockdir" ]; then
        return 0
    fi
    mkdir -p "$FETCHCONTENT_CACHE_ROOT" || return 73

    (
        set -e
        acquire_source_cache_lock "$lockdir" "$label" || exit 73
        trap 'release_source_cache_lock "$lockdir"' EXIT

        if git_source_cache_is_pin "$target" "$repo" "$ref" "$marker" "$source_options" 2>/dev/null; then
            exit 0
        fi

        # Without a completion marker a cache is trusted only if it verifies:
        # a run killed mid-clone leaves .git with an empty index and no files.
        # A legacy cache from before markers existed that verifies is adopted
        # rather than re-downloaded; one that does not is re-fetched.
        if [ -e "$target" ] && [ ! -e "$(source_cache_marker "$dir_name")" ] \
            && ! git_source_cache_is_complete "$target"; then
            discard_incomplete_source_cache "$target" "$label"
        fi
        rm -f "$(source_cache_marker "$dir_name")"

        if [ -d "$target/.git" ]; then
            current_remote="$(git -C "$target" remote get-url origin 2>/dev/null || true)"
            if [ -n "$current_remote" ] && [ "$current_remote" != "$repo" ]; then
                info "Updating shared $label cache origin to $repo"
                dry "git -C $target remote set-url origin $repo" || git -C "$target" remote set-url origin "$repo"
            fi
        else
            info "Priming shared $label source cache..."
            seed_repo="$(find_local_git_seed "$repo" "$target" || true)"
            if [ -n "$seed_repo" ]; then
                info "Seeding shared $label source cache from local clone: $seed_repo"
                if ! dry "git clone --local --no-hardlinks $seed_repo $target"; then
                    if ! git ${eol_cfg[@]+"${eol_cfg[@]}"} clone --local --no-hardlinks \
                            "$seed_repo" "$target" >/dev/null 2>&1; then
                        git ${eol_cfg[@]+"${eol_cfg[@]}"} clone "$seed_repo" "$target"
                    fi
                fi
            elif ! dry "git clone --filter=blob:none $repo $target"; then
                # Network clone: retry to tolerate transient GitHub
                # blips. retry_git_clone removes a partial $target
                # between attempts so the second try can actually
                # re-run the network fetch.
                retry_git_clone "$label" \
                    git ${eol_cfg[@]+"${eol_cfg[@]}"} clone --filter=blob:none "$repo" "$target"
            fi

            current_remote="$(git -C "$target" remote get-url origin 2>/dev/null || true)"
            if [ -n "$current_remote" ] && [ "$current_remote" != "$repo" ]; then
                info "Updating shared $label cache origin to $repo"
                dry "git -C $target remote set-url origin $repo" || git -C "$target" remote set-url origin "$repo"
            fi

            if [ -n "$seed_repo" ] && \
               [ "$(git -C "$seed_repo" config remote.origin.promisor 2>/dev/null)" = "true" ]; then
                dry "git -C $target config extensions.partialClone origin" || \
                    restore_partial_clone_wiring "$target" "$(git_partial_clone_filter "$seed_repo")"
            fi
        fi

        if [ "$verbatim_eol" = "verbatim-eol" ] && [ -d "$target/.git" ]; then
            pin_source_cache_verbatim_eol "$target"
            # A cache primed before the pin existed still holds CRLF, and
            # `checkout --detach` at the ref it is already on rewrites nothing —
            # so that damage would outlive every later run on the same machine.
            # Rewrite the tracked files once, and only when git reports the
            # conversion actually happened.
            if source_cache_has_converted_eol "$target"; then
                warn "$label source cache was written with EOL conversion; restoring upstream bytes"
                restore_source_cache_verbatim_eol "$target"
            fi
        fi

        if ! git -C "$target" cat-file -e "${ref}^{commit}" 2>/dev/null; then
            info "Updating shared $label source cache to include $ref..."
            dry "git -C $target fetch --tags origin" || \
                retry_git "$label fetch --tags" git -C "$target" fetch --tags origin
        fi

        if ! git -C "$target" cat-file -e "${ref}^{commit}" 2>/dev/null; then
            info "Fetching explicit shared $label ref $ref..."
            dry "git -C $target fetch --force origin $ref" || \
                retry_git "$label fetch $ref" git -C "$target" fetch --force origin "$ref"
            checkout_ref="FETCH_HEAD"
        fi

        if dry "git -C $target checkout --detach $checkout_ref"; then
            :
        else
            git -C "$target" checkout --detach "$checkout_ref"

            # Self-heal a cache already left incomplete by an earlier run:
            # restoring the promisor wiring lets a forced re-checkout fetch
            # the blobs the first attempt could not read.
            if ! git_worktree_is_complete "$target"; then
                warn "Shared $label source cache is missing objects; repairing"
                restore_partial_clone_wiring "$target" "$(git_partial_clone_filter "$target")"
                # forced-restore: content-absent reason="git_worktree_is_complete just
                # reported blobs the first attempt could not read, so the files are
                # missing rather than converted and git sees the difference"
                git -C "$target" checkout --force "$checkout_ref" -- . || true
            fi

            if ! git_worktree_is_complete "$target"; then
                fail "$label source cache at $target is incomplete after checking out $ref"
                git -C "$target" status --porcelain | head -5
                exit 1
            fi
        fi

        if $init_submodules && [ -f "$target/.gitmodules" ]; then
            # submodule update fetches over the network per sub-submodule
            # (e.g. VST3 SDK has 5 sub-submodules). Retry the whole thing
            # so one transient failure doesn't cost a full CI cycle (#402).
            dry "git -c protocol.file.allow=always -C $target submodule update --init --recursive" || \
                retry_git "$label submodule update" \
                    git -c protocol.file.allow=always -C "$target" submodule update --init --recursive
        fi

        if ! $DRY_RUN; then
            git_source_cache_is_complete "$target" || {
                fail "$label source cache at $target is incomplete after priming $ref"
                exit 1
            }
            mark_source_cache_complete "$dir_name" "$ref"
        fi
    )
}

# Everything above is definitions; everything below performs setup. Sourcing
# with PULP_SETUP_LIB_ONLY=1 exposes the helpers to tests without bootstrapping
# a machine.
if [ -n "${PULP_SETUP_LIB_ONLY:-}" ]; then
    return 0 2>/dev/null || exit 0
fi

# A dedicated-builder host reserves capacity for required gate VMs. Full setup
# configures and builds the whole checkout, so starting it there can starve the
# gate. Dependency bootstrap remains safe; an explicit override is required
# for a deliberate full setup on that host.
refuse_full_setup_on_gate_host() {
    $DEPS_ONLY && return 0
    $DRY_RUN && return 0
    $PRINT_PLAN && return 0
    $LINK_CACHED_SDKS && return 0
    [ "${PULP_SETUP_ALLOW_FULL:-0}" = 1 ] && return 0
    local tartci_bin profile reserved
    tartci_bin="$(command -v tartci 2>/dev/null || true)"
    [ -n "$tartci_bin" ] || return 0
    profile="$($tartci_bin host-profile --json 2>/dev/null || true)"
    reserved="$(printf '%s\n' "$profile" | sed -n 's/.*"reserved_gate_cores"[[:space:]]*:[[:space:]]*\([0-9][0-9]*\).*/\1/p' | sed -n 1p)"
    case "$reserved" in
        ''|0) return 0 ;;
    esac
    echo "setup.sh: refusing full setup on a gate host (reserved_gate_cores=$reserved). Use ./setup.sh --deps-only, then pulp build. Set PULP_SETUP_ALLOW_FULL=1 only for an explicit exception." >&2
    exit 75
}

refuse_full_setup_on_gate_host


# Link-only mode, used by .githooks/post-checkout on a fresh worktree.
# It only links SDKs the shared cache already holds at the pinned refs (from
# tools/deps/shared-source-contract.txt); it never audits the host or touches any
# other dependency. PULP_LINK_SDKS_ROOT names another checkout to read the pins
# from and link into, so that the hook never has to run that checkout's own
# setup.sh. On Windows it clones from the cache instead of linking, and a nested
# submodule of an SDK may then be fetched from its own URL.
# Exit codes: 3 the cache lacks a pinned SDK, so `./setup.sh --deps-only` is
# needed; 5 anything else (no usable pins, a link that could not be made).
# The last output line gives the reason.
LINK_ROOT="$REPO_ROOT"
if $LINK_CACHED_SDKS; then LINK_ROOT="${PULP_LINK_SDKS_ROOT:-$REPO_ROOT}"; fi
check_external_directory "$LINK_ROOT" || exit 4

if $LINK_CACHED_SDKS; then
    case "$(uname -s)" in Darwin) PLATFORM=macOS ;; Linux) PLATFORM=Linux ;; MINGW*|MSYS*|CYGWIN*) PLATFORM=Windows ;; *) PLATFORM=Unknown ;; esac
    FETCHCONTENT_CACHE_ROOT="$(fetchcontent_cache_root)"
    LINK_CONTRACT="$LINK_ROOT/tools/deps/shared-source-contract.txt"
    if [ ! -f "$LINK_CONTRACT" ] || [ -L "$LINK_CONTRACT" ] || [ -L "$LINK_ROOT/tools" ] || [ -L "$LINK_ROOT/tools/deps" ]; then
        echo "setup.sh: this commit has no regular tools/deps/shared-source-contract.txt to read the SDK pins from" >&2
        exit 5
    fi
    link_cached_sdk() {
        local label="$1" base="$2" pin="$3" local_dir="$LINK_ROOT/external/$2" marker_path="$4" ref dir_name shared_dir
        ref="$(tr ';' '\n' < "$LINK_CONTRACT" | sed -n "s/^$pin=//p" | sed -n 1p)"
        [ -n "$ref" ] || { warn "no $label pin in the dependency contract"; return 5; }
        dir_name="$(fetchcontent_cache_dir_name "$base" "$ref")"
        shared_dir="$FETCHCONTENT_CACHE_ROOT/$dir_name"
        # Two refs can share a directory name, so the marker must record this one.
        if ! grep -qxF "ref=$ref" "$(source_cache_marker "$dir_name")" 2>/dev/null \
            || [ ! -d "$shared_dir/.git" ] || [ ! -e "$shared_dir/$marker_path" ]; then
            warn "$label ($ref) is not in the shared cache $FETCHCONTENT_CACHE_ROOT"
            return 3
        fi
        reuse_shared_git_source "$label" "$shared_dir" "$local_dir" "$marker_path" || return 5
    }
    LINK_RC=0
    link_cached_sdk "VST3 SDK" "vst3sdk" vst3 "pluginterfaces" || LINK_RC=$?
    if [ "$PLATFORM" = "macOS" ] && [ "$LINK_RC" != 5 ]; then
        link_cached_sdk "AudioUnitSDK" "AudioUnitSDK" ausdk "include/AudioUnitSDK/AUBase.h" || LINK_RC=$?
    fi
    exit "$LINK_RC"
fi

# ── Platform detection ───────────────────────────────────────────────────────

step "Detecting platform"

OS="$(uname -s)"
ARCH="$(uname -m)"

case "$OS" in
    Darwin)  PLATFORM="macOS" ;;
    Linux)   PLATFORM="Linux" ;;
    MINGW*|MSYS*|CYGWIN*) PLATFORM="Windows" ;;
    *)       PLATFORM="Unknown" ;;
esac

info "$PLATFORM ($ARCH)"

if [ "$PLATFORM" = "Windows" ]; then
    if command -v cl >/dev/null 2>&1; then
        info "MSVC toolchain already available in PATH"
    else
        warn "MSVC environment not loaded; prefer `powershell -ExecutionPolicy Bypass -File .\\setup.ps1` or run from a Developer PowerShell/Command Prompt"
    fi
fi

if [ "$PLATFORM" = "Linux" ]; then
    # Non-interactive SSH shells often omit ~/.local/bin even when user tools
    # such as git-lfs are installed there. Prefer the common user-local bin
    # path before dependency checks so direct setup.sh and doctor agree.
    prepend_path_if_dir "$HOME/.local/bin"
fi

# `pulp build` uses --deps-only as a narrow, non-interactive source-cache
# bootstrap. Compiler, CMake, LFS, and hook audits belong to full setup and can
# require unrelated tools or network access, so do not run them in that mode.
# CI's existing `--ci --deps-only` contract is intentionally broader: host
# admission and validation lanes depend on these checks and on Skia/LFS
# materialization before they register or configure a fresh checkout.
if ! $DEPS_ONLY || $CI_MODE; then

# ── Check: C++20 compiler ───────────────────────────────────────────────────

step "Checking C++20 compiler"

if command -v clang++ &>/dev/null; then
    CLANG_VERSION=$(clang++ --version 2>&1 | head -1)
    info "clang++: $CLANG_VERSION"
elif command -v g++ &>/dev/null; then
    GCC_VERSION=$(g++ --version 2>&1 | head -1)
    info "g++: $GCC_VERSION"
elif [ "$PLATFORM" = "Windows" ] && command -v cl &>/dev/null; then
    CL_VERSION=$(cl 2>&1 | head -1)
    info "cl: $CL_VERSION"
else
    fail "No C++20 compiler found"
    if [ "$PLATFORM" = "macOS" ]; then
        echo "    Fix: xcode-select --install"
    elif [ "$PLATFORM" = "Linux" ]; then
        echo "    Fix: sudo apt install g++-13  (or equivalent for your distro)"
    elif [ "$PLATFORM" = "Windows" ]; then
        echo "    Fix: install Visual Studio Build Tools with C++ workload or run from a Developer Command Prompt"
    fi
fi

# macOS: check Xcode CLT
if [ "$PLATFORM" = "macOS" ]; then
    if xcode-select -p &>/dev/null; then
        info "Xcode Command Line Tools installed"
    else
        warn "Xcode Command Line Tools not found"
        if prompt_yn "Install Xcode Command Line Tools?"; then
            dry "xcode-select --install" || xcode-select --install
        else
            echo "    Manual fix: xcode-select --install"
        fi
    fi
fi

# ── Check: CMake ────────────────────────────────────────────────────────────

step "Checking CMake"

if command -v cmake &>/dev/null; then
    CMAKE_VERSION=$(cmake --version 2>&1 | head -1 | grep -oE '[0-9]+\.[0-9]+\.[0-9]+')
    CMAKE_MAJOR=$(echo "$CMAKE_VERSION" | cut -d. -f1)
    CMAKE_MINOR=$(echo "$CMAKE_VERSION" | cut -d. -f2)

    if [ "$CMAKE_MAJOR" -gt 3 ] || { [ "$CMAKE_MAJOR" -eq 3 ] && [ "$CMAKE_MINOR" -ge 24 ]; }; then
        info "cmake $CMAKE_VERSION"
    else
        fail "cmake $CMAKE_VERSION is too old (need 3.24+)"
        if [ "$PLATFORM" = "macOS" ]; then
            echo "    Fix: brew upgrade cmake"
        else
            echo "    Fix: install CMake 3.24+ from https://cmake.org/download/"
        fi
    fi
else
    fail "CMake not found"
    if [ "$PLATFORM" = "macOS" ]; then
        echo "    Fix: brew install cmake"
    elif [ "$PLATFORM" = "Linux" ]; then
        echo "    Fix: sudo apt install cmake  (or snap install cmake --classic)"
    fi
fi

# ── Check: git-lfs ──────────────────────────────────────────────────────────

step "Checking git-lfs"

if command -v git-lfs &>/dev/null || git lfs version &>/dev/null; then
    GIT_LFS_VERSION=$(git lfs version 2>&1 | head -1)
    info "git-lfs: $GIT_LFS_VERSION"

    # Force local filter repair without touching hooks. This repo intentionally
    # uses core.hooksPath=/dev/null, so we only want the filter config needed
    # for checkout/pull on fresh worktrees and SSH sessions.
    info "Ensuring git-lfs filters are initialized for this repository..."
    if dry "git -C $REPO_ROOT lfs install --local --force --skip-repo"; then
        :
    elif git -C "$REPO_ROOT" lfs install --local --force --skip-repo; then
        info "git-lfs filters initialized for $REPO_ROOT"
    else
        fail "git-lfs filter setup failed for this repository"
        echo "    Fix: git -C \"$REPO_ROOT\" lfs install --local --force --skip-repo"
    fi
else
    fail "git-lfs not found"
    if [ "$PLATFORM" = "macOS" ]; then
        if command -v brew &>/dev/null; then
            if prompt_yn "Install git-lfs via Homebrew?"; then
                dry "brew install git-lfs && git lfs install" || {
                    brew install git-lfs
                    git lfs install
                }
                info "git-lfs installed"
            fi
        else
            echo "    Fix: brew install git-lfs && git lfs install"
            echo "    Or: https://git-lfs.com"
        fi
    elif [ "$PLATFORM" = "Linux" ]; then
        echo "    Fix: sudo apt install git-lfs && git lfs install"
    fi
fi

# ── Check: git-lfs files pulled ─────────────────────────────────────────────

step "Checking git-lfs files"

# In CI on Apple Silicon, provision the pinned prebuilt Skia into the shared,
# pin-validated cache used by PulpDependencies.cmake.  A tracked worktree has a
# headers-only external/skia-build directory, so downloading the same 1+ GiB
# slice into every worktree wasted disk and made cleanup unsafe.  The fetcher
# validates both the exact manifest digest and the expected library before it
# accepts a cache hit.  Release x64/universal jobs remain isolated because they
# call fetch_skia_for_release.py directly with their matrix-specific slice.
if [ "$PULP_UI" != "none" ] && $CI_MODE && [ "$(uname -s)" = "Darwin" ] && [ "$(uname -m)" = "arm64" ]; then
    step "Provisioning prebuilt Skia (CI macOS arm64)"
    if [ "${PULP_USE_BAKED_SKIA:-0}" = 1 ] && [ -n "${SKIA_DIR:-}" ]; then
        # Tart goldens already carry the pinned materialized Skia/Dawn bundle.
        # Validate that durable image asset in place; do not populate an
        # ephemeral keyed cache the configure will not consume.
        SKIA_CI_DEST="$SKIA_DIR"
        SKIA_FETCH_ARGS=(--dest "$SKIA_CI_DEST")
    else
        SKIA_CI_DEST="$(resolve_skia_ci_dest)"
    fi
    if [ "${PULP_USE_BAKED_SKIA:-0}" = 1 ] && [ -n "${SKIA_DIR:-}" ]; then
        : # SKIA_FETCH_ARGS selected above.
    elif [ "${PULP_SETUP_SKIA_PER_WORKTREE:-0}" = 1 ]; then
        SKIA_FETCH_ARGS=(--dest "$SKIA_CI_DEST")
        warn "PULP_SETUP_SKIA_PER_WORKTREE=1: using legacy per-worktree Skia destination"
    elif [ "${PULP_SKIA_CACHE_KEYING:-1}" = 1 ]; then
        SKIA_CACHE_ROOT="${PULP_SKIA_CACHE_ROOT:-$HOME/.cache/pulp/skia}"
        SKIA_FETCH_ARGS=(--cache-root "$SKIA_CACHE_ROOT")
    else
        SKIA_CI_DEST="${PULP_SKIA_CACHE:-$HOME/.cache/pulp/skia-build}"
        SKIA_FETCH_ARGS=(--dest "$SKIA_CI_DEST")
        warn "PULP_SKIA_CACHE_KEYING=0: legacy mutable-cache rollback is active"
    fi
    SKIA_LOCK_ARGS=()
    if [ "${PULP_SKIA_CACHE_KEYING:-1}" = 1 ] || [ "${PULP_SKIA_CACHE_LOCKING:-1}" = 1 ]; then
        SKIA_LOCK_ARGS=(--cache-lock-timeout "${PULP_SKIA_CACHE_LOCK_TIMEOUT_SECS:-300}")
    else
        warn "PULP_SKIA_CACHE_LOCKING=0: shared-cache serialization rollback is active"
    fi
    if dry "python3 tools/scripts/fetch_skia_for_release.py darwin-arm64 ${SKIA_FETCH_ARGS[*]} ${SKIA_LOCK_ARGS[*]}"; then
        :
    elif (cd "$REPO_ROOT" && python3 tools/scripts/fetch_skia_for_release.py \
            darwin-arm64 "${SKIA_FETCH_ARGS[@]}" "${SKIA_LOCK_ARGS[@]}"); then
        info "Skia provisioned at $SKIA_CI_DEST (pinned asset from tools/deps/manifest.json)"
        # The destination has just passed the exact pin plus materialized
        # Skia/Dawn validation (whether baked, keyed, or legacy).
        export SKIA_DIR="$SKIA_CI_DEST"
    else
        warn "Skia fetch failed; GPU/examples build may fail the PULP_HAS_SKIA gate"
    fi
fi

# Check if Skia files are actual binaries or just LFS pointers. Audio-only
# setup must not even pull a tracked Skia LFS pointer.
if [ "$PULP_UI" != "none" ]; then
SKIA_CHECK="${SKIA_CI_DEST:-$REPO_ROOT/external/skia-build}"
if [ -d "$SKIA_CHECK" ]; then
    if skia_has_lfs_pointer "$SKIA_CHECK"; then
        warn "Skia files are LFS pointers (not actual binaries)"
        echo "    Pulling LFS files..."
        if dry "git -C $REPO_ROOT lfs pull"; then
            :
        elif git -C "$REPO_ROOT" lfs pull; then
            if skia_has_lfs_pointer "$SKIA_CHECK"; then
                fail "Skia files are still LFS pointers after git lfs pull"
                echo "    Fix: git -C \"$REPO_ROOT\" lfs install --local && git -C \"$REPO_ROOT\" lfs pull"
            else
                info "LFS files pulled"
            fi
        else
            fail "git-lfs pull failed"
            echo "    Fix: git -C \"$REPO_ROOT\" lfs install --local && git -C \"$REPO_ROOT\" lfs pull"
        fi
    else
        info "Skia binaries present"
    fi
else
    info "Skia build directory not found (GPU rendering stays disabled unless Skia is present)"
fi
else
    info "PULP_UI=none: skipping Skia/Dawn provisioning"
fi

# ── Install agent-agnostic git hooks ───────────────────────────────────────
# Wires core.hooksPath at .githooks so every push runs the versioning +
# skill-sync gates (advisory by default; CI sets PULP_ENFORCE_PREPUSH=1
# to upgrade to hard fail). Idempotent — safe to rerun.

if [ -x "$REPO_ROOT/tools/scripts/install-githooks.sh" ]; then
    step "Installing git hooks"
    "$REPO_ROOT/tools/scripts/install-githooks.sh" || {
        info "install-githooks exited non-zero; continuing setup."
    }
fi

fi # full environment audit (full setup, or CI --deps-only host admission)

# ── Report: host tools against the toolchain manifest ──────────────────────
# Names every tool whose version differs from tools/toolchain/manifest.toml,
# with the fix. It only reads (no install, no network). While the manifest is
# in warn mode it never fails setup; in enforce mode a difference stops it
# here, before any dependency is fetched. CI runs the same check as its own
# build step, so --ci skips it here.
TOOLCHAIN_CHECK="$REPO_ROOT/tools/toolchain/check_env.py"
if ! $CI_MODE && [ -f "$TOOLCHAIN_CHECK" ]; then
    step "Comparing host tools with tools/toolchain/manifest.toml"
    if TOOLCHAIN_PY="$(command -v python3 || command -v python)"; then
        TOOLCHAIN_RC=0
        "$TOOLCHAIN_PY" "$TOOLCHAIN_CHECK" --root "$REPO_ROOT" || TOOLCHAIN_RC=$?
        case "$TOOLCHAIN_RC" in
            0) ;;
            1)
                echo "  ✗ The toolchain differs from tools/toolchain/manifest.toml (enforce mode); fix the lines above." >&2
                exit 1
                ;;
            *) warn "the toolchain check could not run (exit $TOOLCHAIN_RC); continuing without it" ;;
        esac
    else
        warn "no python3 on PATH; the toolchain check did not run"
    fi
fi

# ── Check: External SDKs ───────────────────────────────────────────────────

step "Setting up external SDKs"

# `--deps-only` is consumed by `pulp build`, so unrelated environment audit
# findings (for example missing lcov or git-lfs when the checkout has no LFS
# pointers) must not turn a successful dependency provision into a build
# failure. Track only errors raised by the provisioning block below.
DEPENDENCY_ERRORS_START=$ERRORS
FETCHCONTENT_CACHE_ROOT="$(fetchcontent_cache_root)"
info "Shared FetchContent source cache: $FETCHCONTENT_CACHE_ROOT"

vellum_lock_value() {
    python3 - "$REPO_ROOT/pulp.lock" "$@" <<'PY'
import json, sys

def no_repeats(pairs):
    seen = set()
    for key, _ in pairs:
        if key in seen:
            raise ValueError("repeated JSON key %r" % key)
        seen.add(key)
    return dict(pairs)

try:
    with open(sys.argv[1], encoding="utf-8") as handle:
        value = json.load(handle, object_pairs_hook=no_repeats)["vellum"]
except (OSError, ValueError, KeyError, TypeError) as exc:
    print("pulp.lock is unreadable or ambiguous: %s" % exc, file=sys.stderr)
    sys.exit(2)
try:
    for key in sys.argv[2:]:
        value = value[key]
except (KeyError, TypeError):
    sys.exit(1)
print(value)
PY
}

if [ "$PULP_UI" = "vellum" ]; then
    # A malformed or ambiguous pulp.lock must fail the requested Vellum setup,
    # not fall through to the audio-only branch below (a missing key exits 1).
    LOCK_RC=0
    vellum_lock_value tag >/dev/null || LOCK_RC=$?
    if [ "$LOCK_RC" -ne 0 ]; then
        fail "pulp.lock is unreadable, ambiguous or has no vellum.tag; cannot set up PULP_UI=vellum"
    fi
    VELLUM_PLATFORM=""
    # The key PulpVellumLock.cmake derives for a native build on this host.
    case "$OS-$ARCH" in
        Darwin-arm64) VELLUM_PLATFORM="darwin-arm64" ;;
        Darwin-x86_64) VELLUM_PLATFORM="darwin-x64" ;;
        Linux-aarch64|Linux-arm64) VELLUM_PLATFORM="linux-arm64" ;;
        Linux-x86_64) VELLUM_PLATFORM="linux-x64" ;;
    esac
    # A lock that lists this platform's SDK but gives it no readable url is
    # invalid, not "not yet available": fail rather than continue audio-only.
    if [ -n "$VELLUM_PLATFORM" ] \
        && vellum_lock_value sdk "$VELLUM_PLATFORM" >/dev/null 2>&1 \
        && ! vellum_lock_value sdk "$VELLUM_PLATFORM" url >/dev/null 2>&1; then
        fail "pulp.lock lists a $VELLUM_PLATFORM Vellum SDK without a url; cannot set up PULP_UI=vellum"
    fi
    if [ -n "$VELLUM_PLATFORM" ] \
        && VELLUM_SDK_URL="$(vellum_lock_value sdk "$VELLUM_PLATFORM" url 2>/dev/null)"; then
        # The same helper and cache configure uses when it fetches Vellum on
        # demand (tools/cmake/PulpVellumResolve.cmake), so a staged SDK serves both.
        step "Staging the pinned Vellum SDK"
        VELLUM_TAG="$(vellum_lock_value tag)"
        VELLUM_SDK_CACHE="${PULP_VELLUM_SDK_CACHE:-${HOME}/.cache/pulp/vellum-sdk}"
        VELLUM_SDK_ROOT="${PULP_VELLUM_SDK_ROOT:-${HOME}/.local/share/pulp/vellum}"
        # Configure stages every platform but darwin-arm64 in its own directory.
        if [ "$VELLUM_PLATFORM" != "darwin-arm64" ]; then
            VELLUM_SDK_ROOT="$VELLUM_SDK_ROOT/$VELLUM_PLATFORM"
        fi
        VELLUM_PREFIX="${PULP_VELLUM_SDK_PREFIX:-${VELLUM_SDK_ROOT}/${VELLUM_TAG}}"
        VELLUM_STAGED="$VELLUM_PREFIX/share/pulp/vellum-sdk/${VELLUM_TAG#v}"
        if dry "python3 tools/scripts/bundle_vellum_sdk.py --vellum pinned --cache-dir $VELLUM_SDK_CACHE --prefix $VELLUM_PREFIX ($(basename "$VELLUM_SDK_URL"))"; then
            :
        elif python3 tools/scripts/bundle_vellum_sdk.py --vellum pinned \
                --lock "$REPO_ROOT/pulp.lock" --cache-dir "$VELLUM_SDK_CACHE" \
                --prefix "$VELLUM_PREFIX" --platform "$VELLUM_PLATFORM" \
                --integrations "$REPO_ROOT/integrations"; then
            info "Vellum UI projects find it with CMAKE_PREFIX_PATH=$VELLUM_STAGED/sdk"
        else
            fail "Vellum SDK staging failed (set PULP_UI=none to continue audio-only)"
        fi
    else
        info "Vellum SDK not yet available for $OS-$ARCH; continuing audio-only"
    fi
fi

# The gpu-runtime source build clones Vellum at the pulp.lock commit. Prime it
# here so a nested configure never goes to the network for it. The directory
# name must equal the one pulp_register_fetchcontent_source(vellum_gpu_runtime
# REF <sha>) derives: test_setup_source_cache.sh pins the pairing.
# Only a build with Skia/Dawn (darwin-arm64, PULP_UI is not none) reaches the gpu-runtime
# source branch of PulpGpuRuntime.cmake; an audio-only checkout returns before
# it, so a Vellum fetch failure must not fail its setup.
if [ "$OS" = "Darwin" ] && [ "$ARCH" = "arm64" ] && [ "$PULP_UI" != "none" ] && [ -f "$REPO_ROOT/pulp.lock" ]; then
    GPU_RUNTIME_COMMIT="$(vellum_lock_value sha)"
    prime_gpu_runtime_source "https://github.com/Generous-Corp/vellum.git" \
        "$GPU_RUNTIME_COMMIT" "$(fetchcontent_cache_dir_name "vellum_gpu_runtime" "$GPU_RUNTIME_COMMIT")" \
        || {
            if [ "$?" -eq 73 ]; then exit 73; fi
            fail "Vellum gpu-runtime source priming failed"
        }
fi

ensure_shared_git_source_with_retry "CHOC" "https://github.com/danielraffel/choc.git" \
    "b586f33d1c9e8bee98c2b420a5b20bf525c3c7be" "$(fetchcontent_cache_dir_name "choc" "b586f33d1c9e8bee98c2b420a5b20bf525c3c7be")"

if [ "$PULP_UI" != "none" ]; then
    ensure_shared_git_source_with_retry "WebGPU-distribution" "https://github.com/eliemichel/WebGPU-distribution.git" \
        "17dcd42a7683355e7a40ac4e97e77f36dff5b5ab" "$(fetchcontent_cache_dir_name "webgpu" "17dcd42a7683355e7a40ac4e97e77f36dff5b5ab")"
fi

WGPU_NATIVE_VERSION="v24.0.3.1"
WGPU_RUNTIME_NAME="$(wgpu_runtime_url_name || true)"
if [ -n "$WGPU_RUNTIME_NAME" ] && [ "$PULP_UI" != "none" ]; then
    # Digest-pinned in tools/deps/manifest.json; configure verifies the same pin.
    if WGPU_RUNTIME_PINS="$(wgpu_native_pinned_sha256 "$WGPU_RUNTIME_NAME" "$WGPU_NATIVE_VERSION")" \
        && [ -n "$WGPU_RUNTIME_PINS" ]; then
        read -r WGPU_RUNTIME_SHA256 WGPU_RUNTIME_TREE_SHA256 <<< "$WGPU_RUNTIME_PINS"
        ensure_shared_archive_source "wgpu-native runtime" \
            "https://github.com/gfx-rs/wgpu-native/releases/download/${WGPU_NATIVE_VERSION}/${WGPU_RUNTIME_NAME}.zip" \
            "$(fetchcontent_cache_dir_name "$WGPU_RUNTIME_NAME" "$WGPU_NATIVE_VERSION")" \
            "$REPO_ROOT/build/_deps/${WGPU_RUNTIME_NAME}-src" \
            "$WGPU_RUNTIME_SHA256" "$WGPU_RUNTIME_TREE_SHA256"
    else
        echo "  ✗ no pinned sha256 for wgpu-native ${WGPU_RUNTIME_NAME} ${WGPU_NATIVE_VERSION} in tools/deps/manifest.json (reading it needs python3). wgpu-native may not publish this asset; if it does, add it to the wgpu-native artifacts list." >&2
        exit 1
    fi
fi

ensure_shared_git_source_with_retry "SDL3" "https://github.com/libsdl-org/SDL.git" \
    "release-3.4.22" "$(fetchcontent_cache_dir_name "sdl3" "release-3.4.22")"

ensure_shared_git_source_with_retry "CLAP" "https://github.com/free-audio/clap.git" \
    "1.2.11" "$(fetchcontent_cache_dir_name "clap" "1.2.11")"

ensure_shared_git_source_with_retry "LV2" "https://github.com/lv2/lv2.git" \
    "v1.18.10" "$(fetchcontent_cache_dir_name "lv2" "v1.18.10")"

ensure_shared_git_source_with_retry "Yoga" "https://github.com/facebook/yoga.git" \
    "v3.2.1" "$(fetchcontent_cache_dir_name "yoga" "v3.2.1")"

ensure_shared_git_source_with_retry "Catch2" "https://github.com/catchorg/Catch2.git" \
    "v3.16.1" "$(fetchcontent_cache_dir_name "catch2" "v3.16.1")"

# three.js is by far the largest FetchContent source (~2.2 GB of history). Left
# unseeded it clones per BUILD DIRECTORY, not per machine, so every worktree
# re-pays the download and the disk. Seeding it here is what makes
# pulp_register_fetchcontent_source(threejs …) in PulpDependencies.cmake resolve
# to the shared cache instead. Keep this ref equal to the GIT_TAG there —
# test_setup_source_cache.sh fails if they drift, because a mismatched cache
# directory name is a SILENT miss: the cache is populated, CMake ignores it, and
# the clone happens anyway.
# "verbatim-eol": PulpDependencies.cmake verifies these files against the
# SHA-256 digests in threejs-runtime-manifest.json, which are upstream's own
# LF bytes. Git for Windows converts LF to CRLF on checkout by default, which
# changes every digest and fails the pin — so this one cache checks out
# verbatim. No other dependency is content-digest verified.
ensure_shared_git_source_with_retry "three.js" "https://github.com/mrdoob/three.js.git" \
    "077dd13c0e869d9f3dbe55875686f920367de457" \
    "$(fetchcontent_cache_dir_name "threejs" "077dd13c0e869d9f3dbe55875686f920367de457")" \
    "verbatim-eol"

# Every dependency PulpDependencies.cmake fetches unconditionally is primed
# here, so a configure after setup never clones from the network. Configure-time
# clones have no retry of their own, and a DNS or connect blip there fails the
# whole build (the iOS-simulator configure in the macos gate re-resolves every
# unprimed dependency a second time). Each ref is the exact GIT_TAG CMake
# declares; the directory name is the REF its pulp_register_fetchcontent_source
# call derives. test_setup_source_cache.sh fails if either drifts, because a
# mismatched directory is a SILENT miss that brings the network clone back.
# Opt-in dependencies (draco, simdjson, fastgltf, MTS-ESP, tuning-library) are
# left to configure: most builds never fetch them.
ensure_shared_git_source_with_retry "Highway" "https://github.com/google/highway.git" \
    "2607d3b5b0113992fe84d3848859eae13b3b52c1" "$(fetchcontent_cache_dir_name "highway" "1.4.0")"

ensure_shared_git_source_with_retry "Mbed TLS" "https://github.com/Mbed-TLS/mbedtls.git" \
    "82e69999f91126589a28b70dd75b69fbcabe2711" "$(fetchcontent_cache_dir_name "mbedtls" "82e69999f91126589a28b70dd75b69fbcabe2711")"

ensure_shared_git_source_with_retry "SheenBidi" "https://github.com/Tehreer/SheenBidi.git" \
    "c0aa79da5b5ff44bd2cbd9ce92963f81e4de6b1e" "$(fetchcontent_cache_dir_name "sheenbidi" "v3.0.0")"

ensure_shared_git_source_with_retry "muFFT" "https://github.com/Themaister/muFFT.git" \
    "47bb08652eab399c2c7d460abe5184857110f130" "$(fetchcontent_cache_dir_name "mufft" "47bb08652eab399c2c7d460abe5184857110f130")"

ensure_shared_git_source_with_retry "Brotli" "https://github.com/google/brotli.git" \
    "db24a98aed38a16de78cc05ca15cdd8dc2a0d92d" "$(fetchcontent_cache_dir_name "brotli" "v1.2.1")" \
    "no-submodules"

# woff2's own brotli submodule (and that submodule's libdivsufsort) is never
# compiled: Pulp builds the decoder from the brotli source above.
ensure_shared_git_source_with_retry "woff2" "https://github.com/google/woff2.git" \
    "fb9c3379f2605b10f3e8f1d9636664ab5576775c" "$(fetchcontent_cache_dir_name "woff2" "fb9c3379f2605b10f3e8f1d9636664ab5576775c")" \
    "no-submodules"

ensure_shared_git_source_with_retry "yaml-cpp" "https://github.com/jbeder/yaml-cpp.git" \
    "yaml-cpp-0.9.0" "$(fetchcontent_cache_dir_name "yaml-cpp" "yaml-cpp-0.9.0")"

# VST3 SDK
# MIT only from v3.8.0 onward. Every earlier tag (including v3.7.12) ships
# pluginterfaces under "Steinberg VST3 License OR GPLv3", which Pulp may not
# redistribute in its MIT-licensed SDK artifacts. Do not move this pin below
# v3.8.0; assert_vst3_license_is_mit below fails the setup if it drifts.
VST3_SDK_REF="v3.8.1_build_84"
VST3_SHARED_DIR="$FETCHCONTENT_CACHE_ROOT/$(fetchcontent_cache_dir_name "vst3sdk" "$VST3_SDK_REF")"
ensure_shared_git_source_with_retry "VST3 SDK" "https://github.com/steinbergmedia/vst3sdk.git" \
    "$VST3_SDK_REF" "$(fetchcontent_cache_dir_name "vst3sdk" "$VST3_SDK_REF")"
VST3_DIR="$REPO_ROOT/external/vst3sdk"
reuse_shared_git_source "VST3 SDK" "$VST3_SHARED_DIR" "$VST3_DIR" "pluginterfaces"
assert_vst3_license_is_mit "$VST3_DIR" || true

# AudioUnit SDK (macOS only)
if [ "$PLATFORM" = "macOS" ]; then
    # Pinned to 1.3.0 — the 1.4.0 release started including <expected>
    # (C++23) in its headers, but the AppleClang/libc++ shipping on
    # GitHub-hosted macOS-14 runners doesn't yet expose std::expected
    # even at -std=c++23. 1.3.0 is the last C++17/20-friendly tag;
    # bump to 1.4.x when AppleClang catches up. See issue #155.
    AU_SDK_REF="AudioUnitSDK-1.3.0"
    AU_SHARED_DIR="$FETCHCONTENT_CACHE_ROOT/$(fetchcontent_cache_dir_name "AudioUnitSDK" "$AU_SDK_REF")"
    ensure_shared_git_source_with_retry "AudioUnitSDK" "https://github.com/apple/AudioUnitSDK.git" \
        "$AU_SDK_REF" "$(fetchcontent_cache_dir_name "AudioUnitSDK" "$AU_SDK_REF")"
    AU_DIR="$REPO_ROOT/external/AudioUnitSDK"
    reuse_shared_git_source "AudioUnitSDK" "$AU_SHARED_DIR" "$AU_DIR" "include/AudioUnitSDK/AUBase.h"
fi

if $DEPS_ONLY; then
    DEPENDENCY_ERRORS="$(dependency_bootstrap_exit_error_count)"
    if [ "$DEPENDENCY_ERRORS" -gt 0 ]; then
        echo ""
        echo "Dependency bootstrap found $DEPENDENCY_ERRORS issue(s)."
        exit 1
    fi
    if $DRY_RUN; then
        echo ""
        echo "Dependency bootstrap dry run complete. No changes were made."
        exit 0
    fi
    step "Dependency bootstrap complete"
    echo ""
    echo "  Dependencies are ready. Skipping configure/build because --deps-only was requested."
    exit 0
fi

# Linux: check ALSA dev headers
if [ "$PLATFORM" = "Linux" ]; then
    if pkg-config --exists alsa 2>/dev/null; then
        info "ALSA dev headers present"
    else
        fail "ALSA dev headers not found"
        echo "    Fix: sudo apt install libasound2-dev"
    fi

    # SDL3 pulls in desktop windowing backends on Linux. CI and first-time
    # contributors hit configure failures if the X11/Wayland development
    # headers are missing, so surface that early with a targeted fix hint.
    MISSING_LINUX_DESKTOP_DEPS=()
    for pkg in x11 xext xrandr xrender xfixes xi xinerama xkbcommon wayland-client egl gbm libdrm; do
        if ! pkg-config --exists "$pkg" 2>/dev/null; then
            MISSING_LINUX_DESKTOP_DEPS+=("$pkg")
        fi
    done
    if [ ${#MISSING_LINUX_DESKTOP_DEPS[@]} -gt 0 ]; then
        warn "Missing Linux desktop dependencies: ${MISSING_LINUX_DESKTOP_DEPS[*]}"
        echo "    These are required for full native UI/GPU-capable builds on a fresh Linux machine."
        echo "    Common Ubuntu fix: sudo apt install libx11-dev libxext-dev libxrandr-dev libxrender-dev libxfixes-dev libxi-dev libxinerama-dev libxkbcommon-dev libwayland-dev wayland-protocols libegl1-mesa-dev libgl1-mesa-dev libgbm-dev libdrm-dev libdbus-1-dev"
    else
        info "Linux desktop development headers present"
    fi
fi

# ── Optional: lcov (for full LCOV_EXCL_* marker support) ──────────────────
#
# Issue #1058: Pulp's coverage pipeline (scripts/run_coverage.sh +
# tools/scripts/local_diff_cover.sh) pipes the raw .lcov from
# `llvm-cov export` through `lcov --filter region` so source-level
# `LCOV_EXCL_START` / `LCOV_EXCL_STOP` markers actually propagate to
# diff-cover. The pipeline still works without lcov (it falls back to
# the unfiltered .lcov + a warning); installing lcov just unlocks the
# per-block exclusions.

step "Checking lcov (optional, for LCOV_EXCL markers)"

if command -v lcov &>/dev/null; then
    info "lcov: $(lcov --version 2>&1 | head -1)"
else
    warn "lcov not found — LCOV_EXCL_START/STOP markers won't be honored in coverage reports"
    if [ "$PLATFORM" = "macOS" ]; then
        echo "    Optional fix: brew install lcov"
    elif [ "$PLATFORM" = "Linux" ]; then
        echo "    Optional fix: sudo apt install lcov"
    fi
fi

# ── Summary before build ───────────────────────────────────────────────────

if [ $ERRORS -gt 0 ]; then
    echo ""
    echo "Found $ERRORS issue(s). Fix them and re-run ./setup.sh"
    echo "Or run: pulp doctor  (after building)"
    exit 1
fi

if $DRY_RUN; then
    echo ""
    echo "Dry run complete. No changes were made."
    echo "Run ./setup.sh without --dry-run to execute."
    exit 0
fi

# ── Preflight ───────────────────────────────────────────────────────────────

# Name the failures this checkout is already destined for, BEFORE cmake reports
# them accurately and late. The archive-floor error names the archive, not the
# stale cache behind it — and never the fact that $SKIA_DIR may be silently
# redirecting this build to a different checkout's cache entirely. Advisory: the
# problems it finds are real, but a preflight that can block setup is a
# preflight that gets bypassed.
step "Checking for known configure blockers"
if python3 "$REPO_ROOT/tools/scripts/checkout_preflight.py"; then
    :
else
    warn "preflight found problems that will fail configure (see above)"
fi

# ── Configure ───────────────────────────────────────────────────────────────

step "Configuring CMake"

cmake ${GENERATOR:+-G "$GENERATOR"} -S "$REPO_ROOT" -B "$REPO_ROOT/build" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DPULP_BUILD_EXAMPLES="$BUILD_EXAMPLES"

# ── Build ───────────────────────────────────────────────────────────────────

step "Building"

# Route through the host build governor rather than claiming every core: this
# script runs on shared machines where a whole-machine build starves the other
# work already in flight. The wrapper supplies the parallelism, so the build
# command must not carry its own -j.
bash "$REPO_ROOT/tools/ci/governed-build.sh" cmake --build "$REPO_ROOT/build"

# ── Test ────────────────────────────────────────────────────────────────────

step "Running tests"

CTEST_ARGS=(--test-dir "$REPO_ROOT/build" --output-on-failure)
if [ "$OS" = "windows" ]; then
    CTEST_ARGS+=(-C "$BUILD_TYPE")
fi
ctest "${CTEST_ARGS[@]}"

# ── Report ──────────────────────────────────────────────────────────────────

step "Setup complete"

echo ""
echo "  Build artifacts:"

for fmt_dir in VST3 CLAP AU; do
    dir="$REPO_ROOT/build/$fmt_dir"
    if [ -d "$dir" ]; then
        for plugin in "$dir"/*; do
            [ -e "$plugin" ] && echo "    $fmt_dir: $(basename "$plugin")"
        done
    fi
done

# Find standalone binaries
for example_dir in "$REPO_ROOT/build/examples"/*/; do
    for bin in "$example_dir"Pulp* "$example_dir"pulp-*; do
        [ -x "$bin" ] && [ ! -d "$bin" ] && echo "    Standalone: $(basename "$bin")"
    done
done

if [ "$BUILD_EXAMPLES" = "OFF" ]; then
    echo "    (no example projects — re-run with --examples to build them)"
fi

echo ""
echo "  CLI:  $REPO_ROOT/build/tools/cli/pulp"
echo ""
echo "  Next steps:"
echo "    pulp build          # rebuild after changes"
echo "    pulp test           # run tests"
echo "    pulp doctor         # diagnose environment issues"
echo "    pulp validate       # validate plugin formats"
echo ""
