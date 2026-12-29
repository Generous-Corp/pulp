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
    echo "ref=$(contract_ref vst3)" > "$cache/.$VST3_NAME.complete"
    if $IS_MAC; then
        mkdir -p "$cache/$AU_NAME/.git" "$cache/$AU_NAME/include/AudioUnitSDK"
        : > "$cache/$AU_NAME/include/AudioUnitSDK/AUBase.h"
        echo "ref=$(contract_ref ausdk)" > "$cache/.$AU_NAME.complete"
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
check "$(printf '%s\n' "$ERR" | grep -c '^post-checkout: .*(setup.sh exit 5): .*no regular tools/deps/shared-source-contract.txt')" "1" "one line says so"

echo "== an empty pin file is an input error, not a cache miss"
NOPINS="$WORK/origin-empty-pins"; make_origin "$NOPINS"
: > "$NOPINS/tools/deps/shared-source-contract.txt"
LINE="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$CACHE" /bin/bash "$NOPINS/setup.sh" --link-cached-sdks 2>&1)"
check "$?" "5" "empty pins exit 5"
check "$(test -e "$NOPINS/external" && echo linked || echo absent)" "absent" "empty pins link nothing"
case "$LINE" in *"no VST3 SDK pin"*) ok "empty pins give the reason" ;; *) bad "empty pins give the reason" ;; esac

# add_worktree NAME [ORIGIN] [CACHE]: checks the checkout succeeds; leaves WT and
# the hook's one line in LINE.
add_worktree() {
    WT="$WORK/$1"
    LINE="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="${3:-$CACHE}" git -C "${2:-$ORIGIN}" worktree add --detach "$WT" 2>&1 >/dev/null)"
    check "$?" "0" "worktree add succeeds"
    LINE="$(printf '%s\n' "$LINE" | grep '^post-checkout:')"
}
said() { case "$LINE" in *$'\n'*) bad "$2 (more than one line: $LINE)" ;; *"$1"*) ok "$2" ;; *) bad "$2 (got: $LINE)" ;; esac; }

echo "== the cache is complete but the link cannot be made: not reported as a miss"
BLOCKED="$WORK/origin-blocked"; make_origin "$BLOCKED"
mkdir -p "$BLOCKED/external/vst3sdk"; : > "$BLOCKED/external/vst3sdk/not-the-sdk"
# On macOS the hook runs for the missing AudioUnit link; elsewhere, call setup.sh as it would.
git -C "$BLOCKED" add external; git -C "$BLOCKED" commit -q -m "a directory where the link belongs"
PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$CACHE" bash "$BLOCKED/setup.sh" --link-cached-sdks >/dev/null 2>&1
check "$?" "5" "the real setup.sh exits 5"
if $IS_MAC; then
    add_worktree wt-blocked "$BLOCKED"
    said "(setup.sh exit 5): " "the hook gives the exit code"
    said "missing pluginterfaces" "the hook gives the reason"
    case "$LINE" in *deps-only*) bad "no --deps-only advice" ;; *) ok "no --deps-only advice" ;; esac
fi

echo "== a cache directory that holds another ref of the same name is a miss"
OTHER="$WORK/cache-other-ref"; make_cache "$OTHER"; echo "ref=another" > "$OTHER/.$VST3_NAME.complete"
add_worktree wt-other-ref "$ORIGIN" "$OTHER"
said "not all in the shared cache" "one line says so"
check "$(test -e "$WT/external/vst3sdk" && echo linked || echo absent)" "absent" "it is not linked"

echo "== a pin file outside the checkout is not read"
for LINKED in tools/deps/shared-source-contract.txt tools/deps tools; do
    PINS="$WORK/origin-pins-$(basename "$LINKED")"; make_origin "$PINS"
    mv "$PINS/$LINKED" "$WORK/pins-$(basename "$LINKED")"
    ln -s "$WORK/pins-$(basename "$LINKED")" "$PINS/$LINKED"
    git -C "$PINS" add -A; git -C "$PINS" commit -q -m "symlinked $LINKED"
    add_worktree "wt-pins-$(basename "$LINKED")" "$PINS"
    said "no regular tools/deps/shared-source-contract.txt" "symlinked $LINKED: one line says so"
    check "$(test -e "$WT/external" && echo linked || echo absent)" "absent" "nothing is linked"
done

echo "== an external symlink cannot redirect SDK writes outside the checkout"
ESCAPE="$WORK/origin-escape"; make_origin "$ESCAPE"
OUTSIDE="$WORK/outside"; mkdir -p "$OUTSIDE"; echo sentinel > "$OUTSIDE/sentinel"
ln -s "$OUTSIDE" "$ESCAPE/external"
git -C "$ESCAPE" add external; git -C "$ESCAPE" commit -q -m 'symlinked external'
add_worktree wt-escape "$ESCAPE"
said "external must be a real directory" "the hook reports unsafe external"
check "$(cat "$OUTSIDE/sentinel")" "sentinel" "outside sentinel remains unchanged"
check "$(test -e "$OUTSIDE/vst3sdk" && echo linked || echo absent)" "absent" "no SDK is written outside the checkout"
LINE="$(PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$CACHE" bash "$ESCAPE/setup.sh" --deps-only 2>&1)"
check "$?" "4" "normal setup refuses unsafe external before provisioning"
check "$(cat "$OUTSIDE/sentinel")" "sentinel" "normal setup leaves the outside sentinel unchanged"

echo "== the hook cannot resolve its own folder: it starts nothing"
WT="$WORK/wt-pins-tools"
LINE="$(cd "$WT" && HOOK="$REPO_ROOT/.githooks/post-checkout" sh -c '. "$HOOK"' "$WORK/no-such/dir/hook" \
    0000000000000000000000000000000000000000 x 1 2>&1 | grep '^post-checkout:')"
said "found no setup.sh beside this hook" "one line says so"
# A failed dirname prints nothing; the folder must not become "/..".
mkdir -p "$WORK/no-dirname"
printf '#!/bin/sh\nexit 1\n' > "$WORK/no-dirname/dirname"
printf '#!/bin/sh\necho "$*" >> "%s"\n' "$WORK/cd-asked" > "$WORK/no-dirname/log-cd"
chmod +x "$WORK/no-dirname/dirname" "$WORK/no-dirname/log-cd"
LINE="$(cd "$WT" && HOOK="$REPO_ROOT/.githooks/post-checkout" PATH="$WORK/no-dirname:$PATH" \
    sh -c 'cd() { log-cd "$@"; command cd "$@"; }; . "$HOOK"' "$ORIGIN/.githooks/post-checkout" \
    0000000000000000000000000000000000000000 x 1 2>&1 | grep '^post-checkout:')"
said "found no setup.sh beside this hook" "a failed dirname: one line says so"
check "$(cat "$WORK/cd-asked" 2>/dev/null)" "" "a failed dirname: no folder is entered"

echo "== Windows clones from the cache: a failed submodule is not reported as success"
WINCACHE="$WORK/cache-windows"; make_cache "$WINCACHE"; SDK="$WINCACHE/$VST3_NAME"
rmdir "$SDK/.git"; git init -q "$SDK"; : > "$SDK/pluginterfaces/header.h"
printf '[submodule "base"]\n\tpath = base\n\turl = ./no-such\n' > "$SDK/.gitmodules"
git -C "$SDK" add .gitmodules pluginterfaces
git -C "$SDK" -c user.email=t@t.t -c user.name=t commit -q -m sdk
SDK_PLAIN="$WORK/cache-windows-plain"; cp -R "$WINCACHE" "$SDK_PLAIN"
git -C "$SDK" update-index --add --cacheinfo "160000,$(git -C "$SDK" rev-parse HEAD),base"
git -C "$SDK" -c user.email=t@t.t -c user.name=t commit -q -m "with a submodule the cache lacks"
mkdir -p "$WORK/windows"; printf '#!/bin/sh\necho MINGW64_NT-10.0\n' > "$WORK/windows/uname"
# git's own scripts ask uname too, so git gets the real one back.
printf '#!/bin/sh\nPATH="%s" exec git "$@"\n' "$PATH" > "$WORK/windows/git"
chmod +x "$WORK/windows/uname" "$WORK/windows/git"
for C in "$SDK_PLAIN" "$WINCACHE"; do
    WANT=0; [ "$C" = "$SDK_PLAIN" ] || WANT=5
    WINROOT="$WORK/origin-$(basename "$C")"; make_origin "$WINROOT"
    LINE="$(PATH="$WORK/windows:$PATH" PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$C" \
        bash "$WINROOT/setup.sh" --link-cached-sdks 2>&1)"
    check "$?" "$WANT" "$(basename "$C"): setup.sh exits $WANT"
    check "$(test -d "$WINROOT/external/vst3sdk/pluginterfaces" && echo cloned || echo no)" "cloned" "the SDK itself was cloned"
done
LINE="$(printf '%s\n' "$LINE" | grep . | tail -n 1)"
said "submodules are incomplete" "the last line gives the reason"

echo ""
echo "passed=$PASS failed=$FAIL"
exit $((FAIL > 0))
