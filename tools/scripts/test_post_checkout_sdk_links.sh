#!/usr/bin/env bash
# test_post_checkout_sdk_links.sh: .githooks/post-checkout links the VST3 and
# AudioUnit SDKs into a fresh worktree from the shared FetchContent cache, never
# downloads, never fails the checkout, and says so loudly when the cache lacks
# a pinned SDK.
#
# Builds a throwaway repo that carries the REAL hook, setup.sh and dependency
# contract, then runs a genuine `git worktree add` so git itself invokes the
# hook. The cache is a fixture (PULP_SHARED_FETCHCONTENT_SOURCE_DIR), so no
# network and no real cache. Fixtures live beside the checkout, never in /tmp:
# a Pulp worktree root must stay on the checkout's volume.

set -uo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
ROOT="${PULP_WORKTREES_ROOT:-$(dirname "$REPO_ROOT")}"
WORK="$(mktemp -d "$ROOT/.pulp-post-checkout-sdk.XXXXXX")" || exit 1
trap 'rm -rf "$WORK"' EXIT

export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
# `unset` keeps a host-exported shared cache from leaking into the fixture.
unset PULP_SHARED_FETCHCONTENT_SOURCE_DIR

PASS=0; FAIL=0
ok()  { echo "  ok   $*"; PASS=$((PASS + 1)); }
bad() { echo "  FAIL $*"; FAIL=$((FAIL + 1)); }
check() { if [ "$1" = "$2" ]; then ok "$3"; else bad "$3 (want '$2', got '$1')"; fi; }

contract_ref() {
    tr ';' '\n' < "$REPO_ROOT/tools/deps/shared-source-contract.txt" | sed -n "s/^$1=//p" | sed -n 1p
}
cache_name() { printf '%s-%s' "$1" "$(printf '%s' "$2" | tr -c 'A-Za-z0-9._-' '_' | tr -s '_')"; }

VST3_NAME="$(cache_name vst3sdk "$(contract_ref vst3)")"
AU_NAME="$(cache_name AudioUnitSDK "$(contract_ref ausdk)")"
IS_MAC=false; [ "$(uname -s)" = Darwin ] && IS_MAC=true

make_cache() {
    local cache="$1"
    mkdir -p "$cache/$VST3_NAME/.git" "$cache/$VST3_NAME/pluginterfaces"
    : > "$cache/.$VST3_NAME.complete"
    if $IS_MAC; then
        mkdir -p "$cache/$AU_NAME/.git" "$cache/$AU_NAME/include/AudioUnitSDK"
        : > "$cache/$AU_NAME/include/AudioUnitSDK/AUBase.h"
        : > "$cache/.$AU_NAME.complete"
    fi
}

make_origin() {
    local dir="$1"
    git init -q "$dir"
    git -C "$dir" config user.email t@t.t
    git -C "$dir" config user.name t
    git -C "$dir" config core.hooksPath .githooks
    mkdir -p "$dir/.githooks" "$dir/tools/deps"
    cp "$REPO_ROOT/.githooks/post-checkout" "$dir/.githooks/post-checkout"
    cp "$REPO_ROOT/setup.sh" "$dir/setup.sh"
    cp "$REPO_ROOT/tools/deps/shared-source-contract.txt" "$dir/tools/deps/"
    git -C "$dir" add .githooks setup.sh tools
    git -C "$dir" commit -q -m fixture
}

ORIGIN="$WORK/origin"
make_origin "$ORIGIN"

echo "== cache holds the pinned SDKs: a fresh worktree gets both links"
CACHE="$WORK/cache-full"; make_cache "$CACHE"
WT="$WORK/wt-full"
ERR="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$CACHE" git -C "$ORIGIN" worktree add --detach "$WT" 2>&1 >/dev/null)"
check "$?" "0" "worktree add succeeds"
check "$(readlink "$WT/external/vst3sdk")" "$CACHE/$VST3_NAME" "external/vst3sdk links to the cached pin"
if $IS_MAC; then
    check "$(readlink "$WT/external/AudioUnitSDK")" "$CACHE/$AU_NAME" "external/AudioUnitSDK links to the cached pin"
fi
case "$ERR" in *"deps-only"*) bad "no loud line when everything linked" ;; *) ok "no loud line when everything linked" ;; esac

echo "== cache lacks the SDKs: checkout still succeeds and names the fix"
EMPTY="$WORK/cache-empty"; mkdir -p "$EMPTY"
WT2="$WORK/wt-empty"
ERR="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$EMPTY" git -C "$ORIGIN" worktree add --detach "$WT2" 2>&1 >/dev/null)"
check "$?" "0" "worktree add still succeeds"
case "$ERR" in *"./setup.sh --deps-only"*) ok "stderr names ./setup.sh --deps-only" ;; *) bad "stderr names ./setup.sh --deps-only (got: $ERR)" ;; esac
check "$(test -e "$WT2/external/vst3sdk" && echo linked || echo absent)" "absent" "nothing was linked or downloaded"

echo "== a partially primed cache (no completion marker) is never linked"
PART="$WORK/cache-partial"; make_cache "$PART"; rm -f "$PART/.$VST3_NAME.complete"
WT3="$WORK/wt-partial"
ERR="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$PART" git -C "$ORIGIN" worktree add --detach "$WT3" 2>&1 >/dev/null)"
check "$?" "0" "worktree add succeeds"
check "$(test -e "$WT3/external/vst3sdk" && echo linked || echo absent)" "absent" "incomplete VST3 cache is not linked"

echo "== the warning names only the SDKs this platform needs"
if $IS_MAC; then WANT=yes; else WANT=no; fi
ERR="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$EMPTY" git -C "$ORIGIN" worktree add --detach "$WORK/wt-names" 2>&1 >/dev/null)"
check "$(printf '%s\n' "$ERR" | grep -c '^post-checkout:.*VST3')" "1" "one line names the VST3 SDK"
if printf '%s\n' "$ERR" | grep -q AudioUnit; then GOT=yes; else GOT=no; fi
check "$GOT" "$WANT" "AudioUnit is named on macOS only"

# Commits a stand-in setup.sh and goes back, so that the hook's own checkout keeps
# the real one. The commit's id is in OLD.
commit_old_setup() {
    printf '%s\n' "$1" > "$ORIGIN/setup.sh"
    git -C "$ORIGIN" commit -q -am "old setup.sh"
    OLD="$(git -C "$ORIGIN" rev-parse HEAD)"
    git -C "$ORIGIN" reset -q --hard HEAD~1
}

echo "== the new checkout's setup.sh is never started, whatever its text says"
commit_old_setup '# --link-cached-sdks) came later; this one would build everything
HELP="case: --link-cached-sdks) LINK_CACHED_SDKS=true ;;"
for arg in "$@"; do case "$arg" in --deps-only) exit 0 ;; esac; done
touch "$(dirname "$0")/full-build-started"'
WT4="$WORK/wt-old"
ERR="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$CACHE" git -C "$ORIGIN" worktree add --detach "$WT4" "$OLD" 2>&1 >/dev/null)"
check "$?" "0" "worktree add succeeds"
check "$(test -e "$WT4/full-build-started" && echo started || echo no)" "no" "the old setup.sh was not started"
check "$(readlink "$WT4/external/vst3sdk")" "$CACHE/$VST3_NAME" "its SDKs are linked all the same"
check "$(test -e "$ORIGIN/external" && echo linked || echo no)" "no" "nothing was linked into the hook's own checkout"

echo "== the pins come from the new checkout, not from the hook's own"
printf 'vst3=v0.0.1-other;ausdk=0.0.1-other\n' > "$ORIGIN/tools/deps/shared-source-contract.txt"
commit_old_setup 'exit 9'
WT5="$WORK/wt-other-pins"
ERR="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$CACHE" git -C "$ORIGIN" worktree add --detach "$WT5" "$OLD" 2>&1 >/dev/null)"
check "$(test -e "$WT5/external/vst3sdk" && echo linked || echo absent)" "absent" "an SDK at another pin is not linked"
case "$ERR" in *"not all in the shared cache"*) ok "one line says so" ;; *) bad "one line says so (got: $ERR)" ;; esac

echo "== a commit from before the pin file: one line, nothing started"
git -C "$ORIGIN" rm -q tools/deps/shared-source-contract.txt
commit_old_setup 'touch "$(dirname "$0")/full-build-started"'
WT6="$WORK/wt-no-pins"
ERR="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$CACHE" git -C "$ORIGIN" worktree add --detach "$WT6" "$OLD" 2>&1 >/dev/null)"
check "$?" "0" "worktree add succeeds"
check "$(test -e "$WT6/full-build-started" && echo started || echo no)" "no" "its setup.sh was not started"
check "$(printf '%s\n' "$ERR" | grep -c '^post-checkout: this commit has no ')" "1" "one line says so"

echo "== linking fails: checkout succeeds and one line gives the reason"
printf '%s\n' 'echo "first line"; echo "cache is unreadable" >&2; exit 7' > "$ORIGIN/setup.sh"
WT7="$WORK/wt-fail"
ERR="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$CACHE" git -C "$ORIGIN" worktree add --detach "$WT7" 2>&1 >/dev/null)"
check "$?" "0" "worktree add succeeds"
check "$(printf '%s\n' "$ERR" | grep '^post-checkout:')" \
    "post-checkout: setup.sh --link-cached-sdks failed (exit 7): cache is unreadable" "one line with exit code and reason"
case "$ERR" in *"first line"*) bad "the rest of the output stays out" ;; *) ok "the rest of the output stays out" ;; esac

echo "== a symlinked external directory never escapes the checkout"
ESCAPE_ORIGIN="$WORK/origin-escape"; make_origin "$ESCAPE_ORIGIN"
OUTSIDE="$WORK/outside"; mkdir -p "$OUTSIDE"; printf '%s\n' untouched > "$OUTSIDE/sentinel"
ln -s "$OUTSIDE" "$ESCAPE_ORIGIN/external"
git -C "$ESCAPE_ORIGIN" add external
git -C "$ESCAPE_ORIGIN" commit -q -m "external symlink"
WT_ESCAPE="$WORK/wt-escape"
ERR="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$CACHE" git -C "$ESCAPE_ORIGIN" worktree add --detach "$WT_ESCAPE" 2>&1 >/dev/null)"
check "$?" "0" "worktree add succeeds with symlinked external"
check "$(cat "$OUTSIDE/sentinel")" "untouched" "outside sentinel stays unchanged"
check "$(test -e "$OUTSIDE/vst3sdk" && echo changed || echo untouched)" "untouched" "outside SDK entry stays unchanged"

echo ""
echo "passed=$PASS failed=$FAIL"
exit $((FAIL > 0))
