#!/usr/bin/env bash
# test_setup_source_cache.sh — unit tests for setup.sh's shared source cache.
#
# Covers the case where a dependency is re-pinned to a new version while a cache
# for the OLD version is already on the machine. find_local_git_seed matches on
# origin URL alone, so the old cache seeds the new one; the caches are
# `--filter=blob:none` partial clones, and a local clone of one copies the
# incomplete object store but not the promisor configuration. Everything here
# runs against throwaway file:// repos — no network, no real cache.

set -uo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SETUP_SH="$REPO_ROOT/setup.sh"

# Keep fixture-owned cache roots authoritative when this test runs on a host
# whose provider exports the machine-local shared cache into every job.
unset PULP_SHARED_FETCHCONTENT_SOURCE_DIR

# Ignore the developer's git config: a global tag.forceSignAnnotated or
# commit.gpgsign would break fixture creation, and a fixture that fails to
# build silently is worse than one that fails loudly (a missing tag makes the
# seed clone land on the default branch, which already holds v2's blobs — the
# tests then pass without ever exercising the bug).
export GIT_CONFIG_GLOBAL=/dev/null
export GIT_CONFIG_SYSTEM=/dev/null
# retry_git backs off 5 s then 10 s between attempts; the tests that exercise a
# failing fetch do not need to wait for it.
export PULP_RETRY_SLEEP=0

PASS=0
FAIL=0

ok()   { echo "  ✓ $*"; PASS=$((PASS + 1)); }
bad()  { echo "  ✗ $*"; FAIL=$((FAIL + 1)); }
check() { if [ "$1" = "$2" ]; then ok "$3"; else bad "$3 (want '$2', got '$1')"; fi; }

# Sourced with no positional args: setup.sh parses "$@" at file scope.
load_setup_lib() {
    set --
    # shellcheck disable=SC1090
    PULP_SETUP_LIB_ONLY=1 . "$SETUP_SH"
    set +e  # setup.sh sets -e; the harness runs assertions past failures.
}

# An upstream whose LICENSE.txt CHANGES between the two tags, so v2's blob can
# never be present in a v1 clone — the exact shape of the VST3 3.7.12 -> 3.8.0
# re-pin, where 3.8.0 relicensed LICENSE.txt and added README.md.
make_upstream() {
    local dir="$1"
    git init -q "$dir"
    git -C "$dir" config user.email t@t.t
    git -C "$dir" config user.name t
    # Partial clone over file:// requires the server side to allow filtering.
    git -C "$dir" config uploadpack.allowFilter true
    git -C "$dir" config uploadpack.allowAnySHA1InWant true

    printf 'OLD LICENSE\n' > "$dir/LICENSE.txt"
    git -C "$dir" add LICENSE.txt
    git -C "$dir" commit -qm v1
    git -C "$dir" tag v1

    printf 'NEW LICENSE\n' > "$dir/LICENSE.txt"
    printf 'readme\n' > "$dir/README.md"
    git -C "$dir" add LICENSE.txt README.md
    git -C "$dir" commit -qm v2
    git -C "$dir" tag v2
}

# The v1 cache as setup.sh would have left it: a blob:none partial clone that
# has only ever checked out v1, so v2's differing blobs were never fetched.
# --no-checkout matters: a plain clone would check out the default branch (v2)
# and lazily fetch exactly the blobs whose absence these tests depend on.
make_v1_cache() {
    local upstream="$1" cache="$2"
    git clone -q --filter=blob:none --no-checkout "file://$upstream" "$cache/dep-v1" 2>/dev/null || {
        echo "FIXTURE ERROR: could not partial-clone upstream"; exit 1; }
    git -C "$cache/dep-v1" checkout -q --detach v1 || {
        echo "FIXTURE ERROR: could not check out v1"; exit 1; }
    # The seed must NOT already hold v2's LICENSE.txt blob, or the tests below
    # would pass without ever exercising the missing-blob path.
    if [ "$(cat "$cache/dep-v1/LICENSE.txt")" != "OLD LICENSE" ]; then
        echo "FIXTURE ERROR: seed is not at v1"; exit 1
    fi
}

echo "== ensure_shared_git_source: re-pin with an old-version cache present"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    make_upstream "$tmp/upstream"
    export FETCHCONTENT_CACHE_ROOT="$tmp/cache"
    mkdir -p "$FETCHCONTENT_CACHE_ROOT"
    make_v1_cache "$tmp/upstream" "$FETCHCONTENT_CACHE_ROOT"

    # Precondition: the seed really is a partial clone missing v2's blobs.
    check "$(git -C "$FETCHCONTENT_CACHE_ROOT/dep-v1" config remote.origin.promisor)" \
        "true" "v1 cache is a partial clone (test precondition)"

    rc=0
    out="$(ensure_shared_git_source "Dep" "file://$tmp/upstream" "v2" "dep-v2" 2>&1)" || rc=$?
    new="$FETCHCONTENT_CACHE_ROOT/dep-v2"

    check "$rc" "0" "priming v2 from the v1 cache succeeds"
    # The seed's promisor wiring is carried over up front, so the first
    # checkout materializes v2's blobs directly and the repair path never runs.
    check "$(printf '%s' "$out" | grep -c 'missing objects')" "0" \
        "a fresh seed needs no repair pass"
    check "$(printf '%s' "$out" | grep -c 'unable to read sha1')" "0" \
        "a fresh seed reports no unreadable objects"
    check "$([ -f "$new/LICENSE.txt" ] && echo yes || echo no)" "yes" \
        "v2 LICENSE.txt is materialized, not left deleted"
    check "$(cat "$new/LICENSE.txt" 2>/dev/null)" "NEW LICENSE" \
        "v2 LICENSE.txt has v2's content, not the seed's"
    check "$([ -f "$new/README.md" ] && echo yes || echo no)" "yes" \
        "a file that exists only in v2 is materialized"
    check "$(git -C "$new" status --porcelain 2>/dev/null | wc -l | tr -d ' ')" "0" \
        "v2 worktree is complete (nothing left deleted)"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== ensure_shared_git_source: self-heals a cache poisoned by an earlier run"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    make_upstream "$tmp/upstream"
    export FETCHCONTENT_CACHE_ROOT="$tmp/cache"
    mkdir -p "$FETCHCONTENT_CACHE_ROOT"
    make_v1_cache "$tmp/upstream" "$FETCHCONTENT_CACHE_ROOT"

    # Reproduce the damage a pre-fix run left behind: object store copied from
    # the v1 partial clone, promisor wiring dropped, files missing.
    # `git clone --local` copies the seed's blob-less object store and drops its
    # promisor config, so v2's commit is present but its blobs are neither
    # available nor fetchable. Checking out v2 then deletes those paths.
    poisoned="$FETCHCONTENT_CACHE_ROOT/dep-v2"
    git clone -q --local --no-hardlinks "$FETCHCONTENT_CACHE_ROOT/dep-v1" "$poisoned" 2>/dev/null
    git -C "$poisoned" remote set-url origin "file://$tmp/upstream"
    git -C "$poisoned" checkout -q --detach v2 2>/dev/null
    check "$(git -C "$poisoned" status --porcelain | wc -l | tr -d ' ')" "2" \
        "poisoned cache starts with deleted files (test precondition)"

    rc=0
    ensure_shared_git_source "Dep" "file://$tmp/upstream" "v2" "dep-v2" >/dev/null 2>&1 || rc=$?
    check "$rc" "0" "re-priming repairs rather than failing"
    check "$(cat "$poisoned/LICENSE.txt" 2>/dev/null)" "NEW LICENSE" \
        "poisoned cache's missing blobs are restored"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== git_worktree_is_complete"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    git init -q "$tmp/r"
    git -C "$tmp/r" config user.email t@t.t
    git -C "$tmp/r" config user.name t
    printf 'x\n' > "$tmp/r/f.txt"
    git -C "$tmp/r" add f.txt
    git -C "$tmp/r" commit -qm c

    git_worktree_is_complete "$tmp/r" && r=yes || r=no
    check "$r" "yes" "a clean checkout reads as complete"

    rm "$tmp/r/f.txt"
    git_worktree_is_complete "$tmp/r" && r=yes || r=no
    check "$r" "no" "a checkout with a deleted file reads as incomplete"

    git -C "$tmp/r" checkout -q -- f.txt
    printf 'developer modification\n' > "$tmp/r/f.txt"
    printf 'untracked\n' > "$tmp/r/other.txt"
    git_worktree_is_complete "$tmp/r" && r=yes || r=no
    check "$r" "yes" "modified or untracked files do not authorize cache deletion"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== retry discards a cache whose commit exists but worktree is incomplete"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    export FETCHCONTENT_CACHE_ROOT="$tmp/cache"
    mkdir -p "$FETCHCONTENT_CACHE_ROOT/dep-v2"
    git init -q "$FETCHCONTENT_CACHE_ROOT/dep-v2"
    git -C "$FETCHCONTENT_CACHE_ROOT/dep-v2" config user.email t@t.t
    git -C "$FETCHCONTENT_CACHE_ROOT/dep-v2" config user.name t
    printf 'complete\n' > "$FETCHCONTENT_CACHE_ROOT/dep-v2/tracked.txt"
    git -C "$FETCHCONTENT_CACHE_ROOT/dep-v2" add tracked.txt
    git -C "$FETCHCONTENT_CACHE_ROOT/dep-v2" commit -qm fixture
    ref="$(git -C "$FETCHCONTENT_CACHE_ROOT/dep-v2" rev-parse HEAD)"
    rm "$FETCHCONTENT_CACHE_ROOT/dep-v2/tracked.txt"

    calls=0
    ensure_shared_git_source() {
        calls=$((calls + 1))
        if [ "$calls" -eq 1 ]; then
            return 1
        fi
        [ ! -e "$FETCHCONTENT_CACHE_ROOT/dep-v2" ] || return 2
        mkdir -p "$FETCHCONTENT_CACHE_ROOT/dep-v2"
        return 0
    }
    sleep() { :; }
    PULP_PRIMING_RETRY_ATTEMPTS=2
    rc=0
    ensure_shared_git_source_with_retry "Dep" fixture "$ref" dep-v2 >/dev/null 2>&1 || rc=$?
    check "$rc" "0" "an incomplete worktree is scrubbed before the retry"
    check "$calls" "2" "the clean retry runs exactly once"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== git_worktree_is_complete: submodules pending update are not incompleteness"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT

    git init -q "$tmp/sub"
    git -C "$tmp/sub" config user.email t@t.t
    git -C "$tmp/sub" config user.name t
    printf 'one\n' > "$tmp/sub/s.txt"
    git -C "$tmp/sub" add s.txt; git -C "$tmp/sub" commit -qm s1
    printf 'two\n' > "$tmp/sub/s.txt"
    git -C "$tmp/sub" add s.txt; git -C "$tmp/sub" commit -qm s2
    sub2="$(git -C "$tmp/sub" rev-parse HEAD)"
    sub1="$(git -C "$tmp/sub" rev-parse HEAD~1)"

    # A parent whose submodule pointer MOVES between the two tags — the shape
    # of the VST3 SDK, which carries five sub-submodules across a re-pin.
    git init -q "$tmp/par"
    git -C "$tmp/par" config user.email t@t.t
    git -C "$tmp/par" config user.name t
    # Build the gitlink fixture directly. `git submodule add` shells out to a
    # nested clone and can hang indefinitely on hosts with a shared Git source
    # cache lock; the test only needs the recorded gitlink and a checked-out
    # old submodule worktree.
    printf '[submodule "sub"]\n\tpath = sub\n\turl = %s\n' "$tmp/sub" > "$tmp/par/.gitmodules"
    git -C "$tmp/par" add .gitmodules
    git -C "$tmp/par" update-index --add --cacheinfo "160000,$sub1,sub"
    git -C "$tmp/par" commit -qm v1
    git clone -q "$tmp/sub" "$tmp/par/sub"
    git -C "$tmp/par/sub" checkout -q "$sub1"
    git -C "$tmp/par" tag v1
    git -C "$tmp/par/sub" checkout -q "$sub2"
    git -C "$tmp/par" update-index --add --cacheinfo "160000,$sub2,sub"
    git -C "$tmp/par" commit -qm v2; git -C "$tmp/par" tag v2

    # Re-pin v1 -> v2 with the submodule not yet updated: `submodule update`
    # runs after the checkout, so this state is normal, not damage.
    git -C "$tmp/par" checkout -q --detach v1
    # The checked-out submodule is already at v1's gitlink. Avoid invoking
    # `submodule update` here: that command recursively clones the local
    # fixture and can block on the host's shared source-cache lock. The test
    # only needs the parent worktree to report the pending gitlink change.
    git -C "$tmp/par/sub" checkout -q "$sub1"
    git -C "$tmp/par" checkout -q --detach v2

    check "$(git -C "$tmp/par" status --porcelain | wc -l | tr -d ' ')" "1" \
        "a pending submodule does show as modified (test precondition)"
    git_worktree_is_complete "$tmp/par" && r=yes || r=no
    check "$r" "yes" "a pending submodule is not mistaken for a missing blob"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== reuse_shared_git_source: links survive invalid caches and failed replacement"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    PLATFORM=macOS

    original="$tmp/cache/dep-v1"
    replacement="$tmp/second cache/dep-v1"
    sdk_link="$tmp/repo/external/dep"
    mkdir -p "$original/.git" "$replacement/.git" "$tmp/missing-.git" "$tmp/missing-marker/.git"
    touch "$original/marker" "$replacement/marker" "$tmp/missing-.git/marker"

    rc=0
    reuse_shared_git_source "Dep" "$original" "$sdk_link" marker >/dev/null || rc=$?
    check "$rc" "0" "a valid shared cache can be linked"
    check "$(readlink "$sdk_link")" "$original" "the new SDK link points at the cache"

    for missing in .git marker; do
        invalid="$tmp/missing-$missing"
        rc=0
        out="$(reuse_shared_git_source "Dep" "$invalid" "$sdk_link" marker 2>&1)" || rc=$?
        check "$rc" "1" "a cache missing $missing is rejected"
        check "$(printf '%s' "$out" | grep -Fc "$invalid is missing $missing")" "1" \
            "the warning identifies the cache and its missing $missing"
        check "$(readlink "$sdk_link")" "$original" "the original link survives a cache missing $missing"
        [ "$(readlink "$sdk_link")" = "$original" ] || ln -sfn "$original" "$sdk_link"
    done

    # Refuse replacement at the rename boundary, where the old link must still exist.
    allow_rename=no
    mv() {
        [ "$(readlink "$sdk_link")" = "$original" ] &&
            [ "$allow_rename" = yes ] &&
            command mv "$@"
    }
    rc=0
    reuse_shared_git_source "Dep" "$replacement" "$sdk_link" marker >/dev/null 2>&1 || rc=$?
    check "$rc" "1" "a refused rename fails setup"
    check "$(readlink "$sdk_link")" "$original" "a refused rename preserves the original link"
    allow_rename=yes
    rc=0
    reuse_shared_git_source "Dep" "$replacement" "$sdk_link" marker >/dev/null || rc=$?
    check "$rc" "0" "relinking to a different shared root succeeds"
    check "$(readlink "$sdk_link")" "$replacement" "the link points at the replacement cache"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== reuse_shared_git_source: an already-correct link is left alone"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    PLATFORM=macOS

    mkdir -p "$tmp/cache/dep-v2/marker" "$tmp/repo/external"
    git init -q "$tmp/cache/dep-v2"
    ln -s "$tmp/cache/dep-v2" "$tmp/repo/external/dep"
    before="$(readlink "$tmp/repo/external/dep")"

    rc=0
    out="$(reuse_shared_git_source "Dep" "$tmp/cache/dep-v2" "$tmp/repo/external/dep" "marker" 2>&1)" || rc=$?

    check "$rc" "0" "a current link succeeds"
    check "$(readlink "$tmp/repo/external/dep")" "$before" "a current link is not touched"
    check "$(printf '%s' "$out" | grep -c 'stale')" "0" "a current link is not called stale"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== reuse_shared_git_source: a drifted REAL directory is reported, never deleted"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    PLATFORM=macOS

    # Shared cache at the pinned ref, and a hand-managed checkout a commit behind.
    git init -q "$tmp/cache/dep-v2"
    git -C "$tmp/cache/dep-v2" config user.email t@t.t
    git -C "$tmp/cache/dep-v2" config user.name t
    mkdir -p "$tmp/cache/dep-v2/marker"
    printf 'v2\n' > "$tmp/cache/dep-v2/marker/f"
    git -C "$tmp/cache/dep-v2" add -A; git -C "$tmp/cache/dep-v2" commit -qm v2

    mkdir -p "$tmp/repo/external"
    git clone -q "$tmp/cache/dep-v2" "$tmp/repo/external/dep"
    printf 'v1\n' > "$tmp/repo/external/dep/marker/f"
    git -C "$tmp/repo/external/dep" -c user.email=t@t.t -c user.name=t commit -qam drift

    ERRORS=0
    rc=0
    out="$(reuse_shared_git_source "Dep" "$tmp/cache/dep-v2" "$tmp/repo/external/dep" "marker" 2>&1)" || rc=$?

    check "$rc" "1" "a drifted real checkout fails rather than being used"
    check "$(printf '%s' "$out" | grep -c 'not at the pinned ref')" "1" \
        "the failure names the drift"
    check "$([ -d "$tmp/repo/external/dep" ] && echo yes || echo no)" "yes" \
        "a developer-managed directory is never deleted"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== reuse_shared_git_source: a real directory AT the pin is accepted"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    PLATFORM=macOS

    git init -q "$tmp/cache/dep-v2"
    git -C "$tmp/cache/dep-v2" config user.email t@t.t
    git -C "$tmp/cache/dep-v2" config user.name t
    mkdir -p "$tmp/cache/dep-v2/marker"
    printf 'v2\n' > "$tmp/cache/dep-v2/marker/f"
    git -C "$tmp/cache/dep-v2" add -A; git -C "$tmp/cache/dep-v2" commit -qm v2

    mkdir -p "$tmp/repo/external"
    git clone -q "$tmp/cache/dep-v2" "$tmp/repo/external/dep"

    ERRORS=0
    rc=0
    reuse_shared_git_source "Dep" "$tmp/cache/dep-v2" "$tmp/repo/external/dep" "marker" >/dev/null 2>&1 || rc=$?
    check "$rc" "0" "a real checkout on the pinned commit is accepted"
    check "$ERRORS" "0" "and is not reported as an error"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== git_checkout_matches_cache: an unknowable tree is never called drifted"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT

    # An unpacked release with no .git — the setup cannot tell, so it must not
    # guess "drifted" and delete a developer's tree out from under them.
    mkdir -p "$tmp/plain" "$tmp/cache"
    git_checkout_matches_cache "$tmp/plain" "$tmp/cache/dep" && r=yes || r=no
    check "$r" "yes" "a non-git tree is treated as matching"

    git init -q "$tmp/real"
    git_checkout_matches_cache "$tmp/real" "$tmp/cache/missing" && r=yes || r=no
    check "$r" "yes" "an unprovisioned cache is treated as matching"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== the three.js seed and the CMake registration agree on a cache directory"
(
    load_setup_lib
    repo_root="$(cd "$(dirname "$0")/../.." && pwd)"

    # three.js is the largest FetchContent source. Its ref lives in setup.sh (to
    # seed the shared cache) and in PulpDependencies.cmake (to register the
    # override). If those drift, nothing fails loudly — the cache is populated
    # under one directory name, CMake looks for another, and every build dir
    # silently re-clones ~2.2 GB forever. Pin the agreement.
    cmake_ref="$(sed -n 's/.*pulp_register_fetchcontent_source(threejs REF \([0-9a-f]*\)).*/\1/p' \
        "$repo_root/tools/cmake/PulpDependencies.cmake" | head -1)"
    setup_ref="$(grep -A2 'mrdoob/three\.js\.git' "$repo_root/setup.sh" \
        | grep -oE '([0-9a-f]{64}|[0-9a-f]{40})' | head -1)"

    check "$(test -n "$cmake_ref" && echo found || echo missing)" "found" \
        "PulpDependencies.cmake registers a threejs ref"
    check "$(test -n "$setup_ref" && echo found || echo missing)" "found" \
        "setup.sh seeds a three.js source"
    check "$setup_ref" "$cmake_ref" "setup.sh and PulpDependencies.cmake pin the same three.js ref"
    contract_ref="$(tr ';' '\n' < "$repo_root/tools/deps/shared-source-contract.txt" \
        | sed -n 's/^threejs=//p' | head -1)"
    check "$contract_ref" "$cmake_ref" "dependency contract records three.js pin"

    # And the directory name setup.sh writes must be the one CMake reads.
    check "$(fetchcontent_cache_dir_name "threejs" "$setup_ref")" "threejs-$cmake_ref" \
        "the seeded cache directory is the one the CMake override resolves to"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== all shared FetchContent registrations seeded by setup agree with CMake"
(
    load_setup_lib
    repo_root="$(cd "$(dirname "$0")/../.." && pwd)"
    deps="$repo_root/tools/cmake/PulpDependencies.cmake"
    root_cmake="$repo_root/CMakeLists.txt"
    contract="$repo_root/tools/deps/shared-source-contract.txt"

    registered_ref() {
        local name="$1" file="$2"
        sed -n "s/.*pulp_register_fetchcontent_source(${name}\( DIR [^ ]*\)\{0,1\} REF \([^)]*\)).*/\2/p" "$file" | head -1
    }
    seeded_ref() {
        local url_pattern="$1"
        grep -A1 "$url_pattern" "$repo_root/setup.sh" \
            | tail -1 | sed -n 's/.*"\([^"]*\)" "$(fetchcontent.*/\1/p'
    }
    contract_ref() {
        local name="$1"
        tr ';' '\n' < "$contract" | sed -n "s/^${name}=//p" | head -1
    }

    seeded_names="$(grep -oE 'fetchcontent_cache_dir_name "[^"]+"' "$repo_root/setup.sh" \
        | cut -d'"' -f2 | grep -v '^\$' | sort -fu | tr '\n' ' ' | sed 's/ $//')"
    check "$seeded_names" "AudioUnitSDK brotli catch2 choc clap highway lv2 mbedtls mufft sdl3 sheenbidi threejs vellum_gpu_runtime vst3sdk webgpu woff2 yaml-cpp yoga" \
        "pin guard enumerates every statically named setup source seed"
    contract_names="$(tr ';' '\n' < "$contract" | sed -n 's/^\([^=]*\)=.*/\1/p' \
        | sort -fu | tr '\n' ' ' | sed 's/ $//')"
    check "$contract_names" "ausdk brotli catch2 choc clap highway lv2 mbedtls mufft sdl3 sheenbidi threejs vst3 webgpu wgpu-native woff2 yaml-cpp yoga" \
        "dependency contract enumerates every provisioned source and runtime"

    # These two previously drifted while the three.js-only contract remained
    # green. Setup then populated a cache directory CMake never consulted, so
    # every build directory could silently clone another dependency copy.
    choc_cmake_ref="$(sed -n 's/.*pulp_register_fetchcontent_source(choc REF \([^)]*\)).*/\1/p' "$deps" | head -1)"
    choc_setup_cache_ref="$(grep -A1 'danielraffel/choc\.git' "$repo_root/setup.sh" \
        | grep -oE '([0-9a-f]{64}|[0-9a-f]{40})' | head -1)"
    clap_cmake_ref="$(registered_ref clap "$deps")"
    clap_setup_ref="$(seeded_ref 'free-audio/clap\.git')"

    check "$(test -n "$choc_cmake_ref" && echo found || echo missing)" "found" \
        "PulpDependencies.cmake registers a CHOC ref"
    check "$(test -n "$choc_setup_cache_ref" && echo found || echo missing)" "found" \
        "setup.sh names a CHOC cache ref"
    check "$choc_setup_cache_ref" "$choc_cmake_ref" \
        "setup.sh and PulpDependencies.cmake pin the same CHOC cache"
    check "$(contract_ref choc)" "$choc_cmake_ref" "dependency contract records CHOC pin"
    check "$(test -n "$clap_cmake_ref" && echo found || echo missing)" "found" \
        "PulpDependencies.cmake registers a CLAP ref"
    check "$(test -n "$clap_setup_ref" && echo found || echo missing)" "found" \
        "setup.sh seeds a CLAP source"
    check "$clap_setup_ref" "$clap_cmake_ref" \
        "setup.sh and PulpDependencies.cmake pin the same CLAP source"
    check "$(contract_ref clap)" "$clap_cmake_ref" "dependency contract records CLAP pin"

    for spec in \
        'webgpu|eliemichel/WebGPU-distribution\.git|webgpu|tools' \
        'SDL3|libsdl-org/SDL\.git|SDL3|tools' \
        'lv2|github.com/lv2/lv2\.git|lv2|tools' \
        'yoga|facebook/yoga\.git|yoga|tools' \
        'Catch2|catchorg/Catch2\.git|Catch2|root'; do
        IFS='|' read -r display url name cmake_file <<< "$spec"
        if [ "$cmake_file" = "root" ]; then
            expected="$(registered_ref "$name" "$root_cmake")"
        else
            expected="$(registered_ref "$name" "$deps")"
        fi
        actual="$(seeded_ref "$url")"
        check "$(test -n "$expected" && test -n "$actual" && echo found || echo missing)" "found" \
            "$display has both a setup seed and CMake registration"
        check "$actual" "$expected" "$display setup and CMake pins agree"
        check "$(contract_ref "$(printf '%s' "$name" | tr '[:upper:]' '[:lower:]')")" "$expected" \
            "$display pin is recorded in the dependency contract"
    done

    check "$(contract_ref wgpu-native)" "$(grep '^WGPU_NATIVE_VERSION=' "$repo_root/setup.sh" | head -1 | cut -d'"' -f2)" \
        "dependency contract records wgpu-native runtime pin"
    check "$(contract_ref vst3)" "$(grep '^VST3_SDK_REF=' "$repo_root/setup.sh" | head -1 | cut -d'"' -f2)" \
        "dependency contract records VST3 pin"
    check "$(contract_ref ausdk)" "$(grep '^    AU_SDK_REF=' "$repo_root/setup.sh" | head -1 | cut -d'"' -f2)" \
        "dependency contract records AudioUnitSDK pin"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== configure-time dependencies are primed at CMake's exact GIT_TAG and cache directory"
(
    load_setup_lib
    repo_root="$(cd "$(dirname "$0")/../.." && pwd)"
    deps="$repo_root/tools/cmake/PulpDependencies.cmake"
    contract="$repo_root/tools/deps/shared-source-contract.txt"

    # These dependencies register a REF (which names the cache directory) that
    # can differ from the GIT_TAG CMake actually checks out. A primed cache is
    # used only if the directory matches the REF, and it is only correct if its
    # checkout matches the GIT_TAG — so pin both, from the files themselves.
    for spec in \
        'highway|google/highway\.git' \
        'mbedtls|Mbed-TLS/mbedtls\.git' \
        'SheenBidi|Tehreer/SheenBidi\.git' \
        'mufft|Themaister/muFFT\.git' \
        'brotli|google/brotli\.git' \
        'woff2|google/woff2\.git' \
        'yaml-cpp|jbeder/yaml-cpp\.git'; do
        IFS='|' read -r name url <<< "$spec"
        lower="$(printf '%s' "$name" | tr '[:upper:]' '[:lower:]')"
        cmake_ref="$(sed -n "s/^[[:space:]]*pulp_register_fetchcontent_source(${name} REF \([^)]*\)).*/\1/p" "$deps" | head -1)"
        cmake_tag="$(awk -v url="$url" '
            $0 ~ "GIT_REPOSITORY https://github.com/" url { found = 1; next }
            found && /GIT_TAG/ { print $2; exit }' "$deps")"
        call="$(grep -A1 "\"https://github.com/${url//\\/}\"" "$repo_root/setup.sh" | tr '\n' ' ')"
        setup_ref="$(printf '%s' "$call" | sed -n 's/.*\\ *"\([^"]*\)" "$(fetchcontent_cache_dir_name.*/\1/p')"
        setup_dir_args="$(printf '%s' "$call" | sed -n 's/.*fetchcontent_cache_dir_name "\([^"]*\)" "\([^"]*\)").*/\1 \2/p')"

        check "$(test -n "$cmake_ref" && test -n "$cmake_tag" && echo found || echo missing)" "found" \
            "$name is registered for the shared cache and has a GIT_TAG"
        check "$setup_ref" "$cmake_tag" "$name is primed at CMake's GIT_TAG"
        # shellcheck disable=SC2086
        check "$(fetchcontent_cache_dir_name $setup_dir_args)" \
            "$(fetchcontent_cache_dir_name "$lower" "$cmake_ref")" \
            "$name is primed into the directory its registration resolves to"
        check "$(tr ';' '\n' < "$contract" | sed -n "s/^${lower}=//p" | head -1)" "$cmake_tag" \
            "$name pin is recorded in the dependency contract"
    done

    # Every dependency fetched unconditionally must be registered, or setup can
    # never make its configure network-free. Opt-in ones sit inside if() blocks.
    unregistered="$(awk '
        /^if\(|^    if\(/ { depth++ } /^endif\(|^    endif\(/ { depth-- }
        depth == 0 && /^pulp_register_fetchcontent_source\(/ {
            split($0, a, /[( ]/); reg[tolower(a[2])] = 1 }
        depth == 0 && /^FetchContent_Declare\(/ { getline; gsub(/ /, ""); decl[tolower($0)] = 1 }
        END { for (d in decl) if (!(d in reg)) print d }' "$deps" | sort | tr '\n' ' ' | sed 's/ $//')"
    check "$unregistered" "" \
        "every unconditional FetchContent dependency is registered for the shared cache"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== the Vellum gpu-runtime source is primed shallow, sparse and at the pin"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    FETCHCONTENT_CACHE_ROOT="$tmp/cache"; DRY_RUN=false
    up="$tmp/upstream"
    git init -q "$up"
    git -C "$up" config user.email t@t.t
    git -C "$up" config user.name t
    git -C "$up" config uploadpack.allowFilter true
    git -C "$up" config uploadpack.allowAnySHA1InWant true
    mkdir -p "$up/gpu-runtime" "$up/other" "$up/cmake"
    printf 'project(x)\n' > "$up/gpu-runtime/CMakeLists.txt"
    printf 'project(vellum VERSION 1)\n' > "$up/CMakeLists.txt"
    printf '# platform\n' > "$up/cmake/VellumSkiaDawnPlatform.cmake"
    printf 'unrelated\n' > "$up/other/big.txt"
    git -C "$up" add -A; git -C "$up" commit -qm one
    old="$(git -C "$up" rev-parse HEAD)"
    printf 'two\n' > "$up/gpu-runtime/new.txt"
    git -C "$up" add -A; git -C "$up" commit -qm two
    pin="$(git -C "$up" rev-parse HEAD)"
    git -C "$up" checkout -q -b unpushed-local-branch
    printf 'secret\n' > "$up/other/unpushed.txt"
    git -C "$up" add -A; git -C "$up" commit -qm unpushed
    git -C "$up" checkout -q -
    dir="$(fetchcontent_cache_dir_name vellum_gpu_runtime "$pin")"

    # A dry run plans only: no cache root, lock or entry appears.
    DRY_RUN=true prime_gpu_runtime_source "file://$up" "$pin" "$dir" >"$tmp/dry.log" 2>&1; rc=$?
    check "$rc" "0" "a dry run of priming succeeds"
    check "$(test -e "$tmp/cache" && echo touched || echo untouched)" "untouched" \
        "a dry run leaves the cache untouched"
    check "$(grep -c '\[dry-run\]' "$tmp/dry.log")" "1" "a dry run says what it would do"

    prime_gpu_runtime_source "file://$up" "$pin" "$dir" >"$tmp/prime.log" 2>&1; rc=$?
    check "$rc" "0" "priming succeeds"
    t="$tmp/cache/$dir"
    check "$(git -C "$t" rev-parse HEAD)" "$pin" "the cache entry is exactly the pinned commit"
    check "$(git -C "$t" rev-list --count HEAD)" "1" "history is one commit deep"
    check "$(test -f "$t/gpu-runtime/new.txt" && echo present || echo absent)" "present" "gpu-runtime/ is checked out"
    check "$(test -f "$t/CMakeLists.txt" && test -f "$t/cmake/VellumSkiaDawnPlatform.cmake" && echo present || echo absent)" "present" \
        "the root CMakeLists.txt and cmake/ that gpu-runtime reads through ../ are checked out"
    check "$(test -e "$t/other" && echo present || echo absent)" "absent" "nothing else is checked out"
    check "$(git -C "$t" branch -a --list '*unpushed*' | wc -l | tr -d ' ')" "0" "no branch of the source repository is carried along"
    check "$(test -e "$tmp/cache/.$dir.complete" && echo marked || echo unmarked)" "marked" "the completion marker is written"
    check "$(ls -d "$tmp/cache"/*.stage.* 2>/dev/null | wc -l | tr -d ' ')" "0" "no staging directory is left"

    # A second run keeps the entry; a stale entry at another commit is replaced.
    touch "$t/.keep-marker"
    prime_gpu_runtime_source "file://$up" "$pin" "$dir" >/dev/null 2>&1
    check "$(test -e "$t/.keep-marker" && echo kept || echo replaced)" "kept" "a primed entry is reused"
    rm -rf "$t"; mkdir -p "$t"
    git -C "$t" init -q; git -C "$t" remote add origin "file://$up"
    git -C "$t" sparse-checkout set --no-cone '/gpu-runtime/'
    git -C "$t" fetch -q --depth 1 origin "$old"; git -C "$t" checkout -q --detach FETCH_HEAD
    prime_gpu_runtime_source "file://$up" "$pin" "$dir" >/dev/null 2>&1
    check "$(git -C "$t" rev-parse HEAD)" "$pin" "an entry on another commit is replaced by the pin"

    # A pin that is not a full commit hash, or one the remote lacks, never primes.
    prime_gpu_runtime_source "file://$up" "main" other-dir >/dev/null 2>&1; rc=$?
    check "$([ "$rc" -ne 0 ] && echo refused || echo accepted)" "refused" "a symbolic pin is refused"
    prime_gpu_runtime_source "file://$up" "0123456789abcdef0123456789abcdef01234567" missing-dir >/dev/null 2>&1; rc=$?
    check "$([ "$rc" -ne 0 ] && echo refused || echo accepted)" "refused" "a commit the remote lacks is refused"
    check "$(test -e "$tmp/cache/missing-dir" && echo present || echo absent)" "absent" "a failed priming leaves no entry"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== the gpu-runtime registration, the lock pin and setup priming agree"
(
    load_setup_lib
    repo_root="$(cd "$(dirname "$0")/../.." && pwd)"
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    lock_sha="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["vellum"]["sha"])' "$repo_root/pulp.lock")"
    gpu="$repo_root/tools/cmake/PulpGpuRuntime.cmake"
    check "$(grep -c 'pulp_register_fetchcontent_source(vellum_gpu_runtime REF ${PULP_GPU_RUNTIME_COMMIT})' "$gpu")" "1" \
        "PulpGpuRuntime.cmake registers the source at the pulp.lock commit"
    check "$(grep -A1 'prime_gpu_runtime_source "https://github.com/Generous-Corp/vellum.git"' "$repo_root/setup.sh" \
        | grep -c 'fetchcontent_cache_dir_name "vellum_gpu_runtime" "$GPU_RUNTIME_COMMIT"')" "1" \
        "setup.sh primes the directory name derived from the same commit"
    check "$(grep -c 'GPU_RUNTIME_COMMIT="$(vellum_lock_value sha)"' "$repo_root/setup.sh")" "1" \
        "setup.sh reads that commit from pulp.lock vellum.sha"
    check "$(grep -c 'FETCHCONTENT_FULLY_DISCONNECTED' "$gpu")" "0" "this change does not disconnect FetchContent"

    # Run the real registration against a cache laid out the way setup lays it
    # out: the directory must be the one CMake selects, and a missing one is a miss.
    dir="$(fetchcontent_cache_dir_name vellum_gpu_runtime "$lock_sha")"
    mkdir -p "$tmp/cache/$dir" "$tmp/src"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(gpu_pairing NONE)
set(PULP_SHARED_FETCHCONTENT_SOURCE_DIR "$tmp/cache")
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
include("$repo_root/tools/cmake/PulpFetchContent.cmake")
include("$repo_root/tools/cmake/PulpVellumLock.cmake")
pulp_register_fetchcontent_source(vellum_gpu_runtime REF \${PULP_GPU_RUNTIME_COMMIT})
file(WRITE "\${CMAKE_BINARY_DIR}/selected.txt" "\${FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME}")
EOF
    cmake -S "$tmp/src" -B "$tmp/b1" >"$tmp/b1.log" 2>&1
    check "$(cat "$tmp/b1/selected.txt" 2>/dev/null)" "$tmp/cache/$dir" \
        "the registration selects the directory setup.sh primes"
    rmdir "$tmp/cache/$dir"
    cmake -S "$tmp/src" -B "$tmp/b2" >"$tmp/b2.log" 2>&1
    check "$(cat "$tmp/b2/selected.txt" 2>/dev/null)" "" "an unprimed cache is a miss, not another directory"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== a shared gpu-runtime source off the pinned commit is refused"
(
    repo_root="$(cd "$(dirname "$0")/../.." && pwd)"
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    git init -q "$tmp/co"
    git -C "$tmp/co" config user.email t@t.t
    git -C "$tmp/co" config user.name t
    mkdir -p "$tmp/co/gpu-runtime"
    printf 'project(x)\n' > "$tmp/co/gpu-runtime/CMakeLists.txt"
    printf 'project(vellum)\n' > "$tmp/co/CMakeLists.txt"
    git -C "$tmp/co" add -A; git -C "$tmp/co" commit -qm one
    old="$(git -C "$tmp/co" rev-parse HEAD)"
    printf 'two\n' > "$tmp/co/gpu-runtime/new.txt"
    git -C "$tmp/co" add -A; git -C "$tmp/co" commit -qm two
    pin="$(git -C "$tmp/co" rev-parse HEAD)"
    mkdir -p "$tmp/src"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(gpu_pin_check NONE)
include("$repo_root/tools/cmake/PulpGpuRuntimeRecord.cmake")
pulp_check_shared_gpu_runtime_source("$tmp/co" "\${TEST_PIN}" ON)
EOF
    cmake -S "$tmp/src" -B "$tmp/b-ok" -DTEST_PIN="$pin" >"$tmp/ok.log" 2>&1; rc=$?
    check "$rc" "0" "a checkout on the pinned commit is accepted"
    cmake -S "$tmp/src" -B "$tmp/b-stale" -DTEST_PIN="$old" >"$tmp/stale.log" 2>&1; rc=$?
    check "$([ "$rc" -eq 0 ] && echo accepted || echo refused)" "refused" "a stale cache entry is refused"
    joined="$(tr -s '\n ' '  ' < "$tmp/stale.log")"
    check "$(printf '%s' "$joined" | grep -c "is at $pin, not the pinned $old; run ./setup.sh --deps-only")" "1" \
        "the refusal names both commits and setup.sh --deps-only"
    printf 'drift\n' >> "$tmp/co/gpu-runtime/new.txt"
    cmake -S "$tmp/src" -B "$tmp/b-dirty" -DTEST_PIN="$pin" >"$tmp/dirty.log" 2>&1; rc=$?
    check "$([ "$rc" -eq 0 ] && echo accepted || echo refused)" "refused" "local changes under gpu-runtime/ are refused"
    printf 'drift\n' > "$tmp/co/CMakeLists.txt"
    git -C "$tmp/co" checkout -q -- gpu-runtime
    cmake -S "$tmp/src" -B "$tmp/b-dirty2" -DTEST_PIN="$pin" >"$tmp/dirty2.log" 2>&1; rc=$?
    check "$([ "$rc" -eq 0 ] && echo accepted || echo refused)" "refused" "local changes to the root CMakeLists.txt are refused"
    # The pin-bump scenario through the real registration: configure with the
    # old pin primed, then reconfigure the same build directory at a new pin
    # whose cache entry was never primed. The registration keeps the old path;
    # the check PulpGpuRuntime.cmake runs on a shared selection must refuse it.
    mkdir -p "$tmp/cache2" "$tmp/src2"
    cp -R "$tmp/co" "$tmp/cache2/gr-$old"
    git -C "$tmp/cache2/gr-$old" checkout -q -f "$old"
    cat > "$tmp/src2/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(gpu_stale NONE)
set(PULP_SHARED_FETCHCONTENT_SOURCE_DIR "$tmp/cache2")
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
include("$repo_root/tools/cmake/PulpFetchContent.cmake")
include("$repo_root/tools/cmake/PulpGpuRuntimeRecord.cmake")
pulp_register_fetchcontent_source(gr DIR gr REF \${TEST_PIN})
pulp_check_shared_gpu_runtime_source("\${FETCHCONTENT_SOURCE_DIR_GR}" "\${TEST_PIN}"
    "\${PULP_FETCHCONTENT_SOURCE_IS_SHARED_GR}")
EOF
    cmake -S "$tmp/src2" -B "$tmp/b-bump" -DTEST_PIN="$old" >"$tmp/bump1.log" 2>&1; rc=$?
    check "$rc" "0" "the primed old pin configures"
    cmake -S "$tmp/src2" -B "$tmp/b-bump" -DTEST_PIN="$pin" >"$tmp/bump2.log" 2>&1; rc=$?
    check "$([ "$rc" -eq 0 ] && echo accepted || echo refused)" "refused" \
        "a pin bump with the new entry unprimed is refused, not built from the old commit"
    check "$(tr -s '\n ' '  ' < "$tmp/bump2.log" | grep -c 'run ./setup.sh --deps-only')" "1" \
        "the refusal names setup.sh --deps-only"
    # The consumer wiring is proven behaviourally by tools/deps/audit.py (it
    # runs the pin file against a stale checkout); here, only that it is called.
    gpu="$repo_root/tools/cmake/PulpGpuRuntime.cmake"
    check "$(grep -c 'pulp_check_shared_gpu_runtime_source(' "$gpu")" "1" \
        "PulpGpuRuntime.cmake calls the shared-source check"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== the gpu-runtime source check and the primer refuse content that is not the pin"
(
    load_setup_lib
    repo_root="$(cd "$(dirname "$0")/../.." && pwd)"
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    FETCHCONTENT_CACHE_ROOT="$tmp/cache"; DRY_RUN=false
    up="$tmp/upstream"
    git init -q "$up"
    git -C "$up" config user.email t@t.t; git -C "$up" config user.name t
    git -C "$up" config uploadpack.allowAnySHA1InWant true
    mkdir -p "$up/gpu-runtime/cmake" "$up/cmake" "$up/other"
    printf 'project(x)\n' > "$up/gpu-runtime/CMakeLists.txt"
    printf '{"tracked":true}\n' > "$up/gpu-runtime/renderer-lock.json"
    printf 'a\n' > "$up/gpu-runtime/cmake/GpuRuntimeRendererLock.cmake"
    printf 'project(vellum VERSION 1)\n' > "$up/CMakeLists.txt"
    printf '# platform\n' > "$up/cmake/VellumSkiaDawnPlatform.cmake"
    printf 'unrelated\n' > "$up/other/big.txt"
    git -C "$up" add -A; git -C "$up" commit -qm pin
    pin="$(git -C "$up" rev-parse HEAD)"
    printf 'evil\n' >> "$up/gpu-runtime/cmake/GpuRuntimeRendererLock.cmake"
    git -C "$up" commit -qam evil
    evil="$(git -C "$up" rev-parse HEAD)"
    git -C "$up" reset -q --hard "$pin"

    mkdir -p "$tmp/src"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(gpu_content NONE)
include("$repo_root/tools/cmake/PulpGpuRuntimeRecord.cmake")
pulp_check_shared_gpu_runtime_source("\${TEST_DIR}" "$pin" "\${TEST_SHARED}")
EOF
    n=0
    cmake_check() {  # <dir> [shared]: 0 when the CMake check accepts it
        n=$((n + 1))
        cmake -S "$tmp/src" -B "$tmp/b$n" -DTEST_DIR="$1" -DTEST_SHARED="${2:-ON}" >"$tmp/cm$n.log" 2>&1
    }
    # A fresh entry exactly as the primer lays it out.
    fresh() {
        rm -rf "$1"; mkdir -p "$1"
        git -C "$1" init -q; git -C "$1" remote add origin "file://$up"
        git -C "$1" sparse-checkout set --no-cone '/gpu-runtime/' '/CMakeLists.txt' '/cmake/'
        git -C "$1" fetch -q --depth 1 origin "$pin"; git -C "$1" checkout -q --detach FETCH_HEAD
    }
    verdict() {  # <label> <dir> <want: accepted|refused>
        local c=refused s=refused
        cmake_check "$2" && c=accepted
        gpu_runtime_source_is_pin "$2" "$pin" && s=accepted
        check "$c" "$3" "$1: the configure check $3 it"
        check "$s" "$3" "$1: the setup predicate $3 it"
    }
    e="$tmp/entry"
    fresh "$e"; verdict "a clean sparse entry" "$e" accepted

    fresh "$e"; printf '{"evil":true}\n' > "$e/gpu-runtime/cmake/renderer-lock.json"
    verdict "an untracked gpu-runtime/cmake/renderer-lock.json" "$e" refused
    fresh "$e"; printf 'x\n' > "$e/cmake/extra.cmake"
    verdict "an untracked file under cmake/" "$e" refused
    fresh "$e"; printf 'x\n' >> "$e/gpu-runtime/renderer-lock.json"
    verdict "an edited tracked file" "$e" refused
    fresh "$e"; rm "$e/gpu-runtime/cmake/GpuRuntimeRendererLock.cmake"
    verdict "a deleted tracked file" "$e" refused
    fresh "$e"; git -C "$e" update-index --skip-worktree gpu-runtime/renderer-lock.json
    printf 'x\n' >> "$e/gpu-runtime/renderer-lock.json"
    verdict "a skip-worktree file with an edit" "$e" refused
    fresh "$e"; git -C "$e" update-index --assume-unchanged gpu-runtime/renderer-lock.json
    printf 'x\n' >> "$e/gpu-runtime/renderer-lock.json"
    verdict "an assume-unchanged file with an edit" "$e" refused
    fresh "$e"; git -C "$e" fetch -q --depth 1 origin "$evil"
    git -C "$e" replace "$pin" "$evil" 2>/dev/null || git -C "$e" replace -f "$pin" "$evil"
    git -C "$e" checkout -q -f --detach "$pin"
    check "$(grep -c evil "$e/gpu-runtime/cmake/GpuRuntimeRendererLock.cmake")" "1" "the replace-ref fixture checked out the evil content"
    verdict "a git replace of the pin" "$e" refused
    fresh "$e"; git -C "$e" sparse-checkout set --no-cone '/gpu-runtime/' '/cmake/'
    verdict "an entry missing the root CMakeLists.txt" "$e" refused

    # Finder noise is not source.
    fresh "$e"; printf 'x' > "$e/gpu-runtime/.DS_Store"; printf 'x' > "$e/cmake/.DS_Store"
    verdict "a .DS_Store beside the source" "$e" accepted

    # core.worktree redirects git to another work tree than the directory on
    # disk: the redirect is a clean copy while the entry's own files are tampered.
    fresh "$e"; rm -rf "$tmp/wt"; mkdir "$tmp/wt"
    cp -R "$e/gpu-runtime" "$e/cmake" "$e/CMakeLists.txt" "$tmp/wt/"
    git -C "$e" config core.worktree "$tmp/wt"
    mkdir -p "$e/gpu-runtime/cmake"; printf '{"shadow":true}\n' > "$e/gpu-runtime/cmake/renderer-lock.json"
    verdict "a core.worktree redirect over a shadow lock" "$e" refused
    printf '{"evil":true}\n' > "$e/gpu-runtime/renderer-lock.json"
    verdict "a core.worktree redirect over a shadow lock and an edited file" "$e" refused
    # A .git that is a symlink to a repository elsewhere.
    fresh "$e"; mv "$e/.git" "$tmp/elsewhere.git"; ln -s "$tmp/elsewhere.git" "$e/.git"
    verdict "a .git symlink" "$e" refused

    # A forged subtree: the gpu-runtime tree object is replaced by one that names
    # an edited blob, and the index and file agree with it. Status, the hashes
    # and HEAD all look clean; only the object store is wrong.
    fresh "$e"
    printf '{"forged":true}\n' > "$e/gpu-runtime/renderer-lock.json"
    git -C "$e" add gpu-runtime/renderer-lock.json
    real="$(git -C "$e" rev-parse "${pin}:gpu-runtime")"
    forged="$(git -C "$e" write-tree --prefix=gpu-runtime/)"
    rm -f "$e/.git/objects/${real:0:2}/${real:2}"
    cp "$e/.git/objects/${forged:0:2}/${forged:2}" "$e/.git/objects/${real:0:2}/${real:2}"
    check "$(git -C "$e" status --porcelain -- gpu-runtime | wc -l | tr -d ' ')" "0" "the forged-subtree fixture looks clean to status"
    verdict "a forged gpu-runtime subtree object" "$e" refused

    # A source that is not from the shared cache is a developer override; CI refuses it.
    fresh "$e"; git -C "$e" checkout -q --detach "$pin"
    env -u CI -u GITHUB_ACTIONS cmake -S "$tmp/src" -B "$tmp/bo1" -DTEST_DIR="$tmp/upstream" -DTEST_SHARED=OFF >"$tmp/o1.log" 2>&1
    check "$?" "0" "outside CI a developer override is left alone"
    CI=true GITHUB_ACTIONS= cmake -S "$tmp/src" -B "$tmp/bo2" -DTEST_DIR="$tmp/upstream" -DTEST_SHARED=OFF >"$tmp/o2.log" 2>&1
    check "$([ "$?" -eq 0 ] && echo accepted || echo refused)" "refused" "CI refuses a source override"
    check "$(tr -s '\n ' '  ' < "$tmp/o2.log" | grep -c 'CI builds gpu-runtime from the pinned')" "1" "the CI refusal says why"
    CI= GITHUB_ACTIONS=true cmake -S "$tmp/src" -B "$tmp/bo5" -DTEST_DIR="$tmp/upstream" -DTEST_SHARED=OFF >"$tmp/o5.log" 2>&1
    check "$([ "$?" -eq 0 ] && echo accepted || echo refused)" "refused" "GITHUB_ACTIONS=true is CI too"
    CI=0 GITHUB_ACTIONS= cmake -S "$tmp/src" -B "$tmp/bo3" -DTEST_DIR="$tmp/upstream" -DTEST_SHARED=OFF >"$tmp/o3.log" 2>&1
    check "$?" "0" "CI=0 is not CI"
    CI=true GITHUB_ACTIONS=true cmake -S "$tmp/src" -B "$tmp/bo4" -DTEST_DIR="" -DTEST_SHARED=OFF >"$tmp/o4.log" 2>&1
    check "$?" "0" "CI with no source selected is fine"

    # The primer heals what it used to keep. Replacement moves the old entry
    # aside and the new one in, checking each step; it is not atomic.
    dir="$(fetchcontent_cache_dir_name vellum_gpu_runtime "$pin")"
    for bad in shadow-lock no-root; do
        fresh "$FETCHCONTENT_CACHE_ROOT/$dir"
        if [ "$bad" = shadow-lock ]; then
            printf '{"evil":true}\n' > "$FETCHCONTENT_CACHE_ROOT/$dir/gpu-runtime/cmake/renderer-lock.json"
        else
            git -C "$FETCHCONTENT_CACHE_ROOT/$dir" sparse-checkout set --no-cone '/gpu-runtime/' '/cmake/'
        fi
        prime_gpu_runtime_source "file://$up" "$pin" "$dir" >"$tmp/heal.log" 2>&1
        check "$(gpu_runtime_source_is_pin "$FETCHCONTENT_CACHE_ROOT/$dir" "$pin" && echo pin || echo bad)" "pin" \
            "the primer replaces an entry with $bad"
        check "$(ls -d "$FETCHCONTENT_CACHE_ROOT"/*.old.* "$FETCHCONTENT_CACHE_ROOT"/*.stage.* 2>/dev/null | wc -l | tr -d ' ')" "0" \
            "no aside or staging directory is left after replacing ($bad)"
    done
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== the test knob removes the retry backoff"
(
    load_setup_lib
    start=$SECONDS
    PULP_RETRY_SLEEP=0 retry_git "knob" false >/dev/null 2>&1
    check "$([ $((SECONDS - start)) -lt 4 ] && echo fast || echo slow)" "fast" \
        "a failing retry_git does not back off when PULP_RETRY_SLEEP=0"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== no-submodules priming never initializes submodules"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    export FETCHCONTENT_CACHE_ROOT="$tmp/cache"
    mkdir -p "$FETCHCONTENT_CACHE_ROOT"
    git init -q "$tmp/sub"
    git -C "$tmp/sub" -c user.email=t@t.t -c user.name=t commit -q --allow-empty -m sub
    git init -q "$tmp/upstream"
    git -C "$tmp/upstream" config uploadpack.allowFilter true
    git -C "$tmp/upstream" config uploadpack.allowAnySHA1InWant true
    printf '[submodule "nested"]\n\tpath = nested\n\turl = file://%s\n' "$tmp/sub" > "$tmp/upstream/.gitmodules"
    git -C "$tmp/upstream" add .gitmodules
    sub_sha="$(git -C "$tmp/sub" rev-parse HEAD)"
    git -C "$tmp/upstream" update-index --add --cacheinfo "160000,$sub_sha,nested"
    git -C "$tmp/upstream" -c user.email=t@t.t -c user.name=t commit -qm with-submodule
    sha="$(git -C "$tmp/upstream" rev-parse HEAD)"

    # Prove the fixture has a materializable submodule before exercising the
    # no-submodules branch. Apple Git 2.54's `git submodule init` hangs even on
    # an empty repository on this host, so use the equivalent plumbing that
    # setup's submodule update ultimately performs (clone plus the recorded
    # gitlink checkout) for this positive control. The production no-submodules
    # path below still goes through ensure_shared_git_source unchanged.
    control_url="$(git -C "$tmp/upstream" config --file .gitmodules --get submodule.nested.url)"
    control_gitlink="$(git -C "$tmp/upstream" ls-tree HEAD -- nested | awk '{print $1 ":" $3 ":" $4}')"
    check "$control_url" "file://$tmp/sub" \
        "control: parent records the expected submodule URL"
    check "$control_gitlink" "160000:${sub_sha}:nested" \
        "control: parent records the expected submodule gitlink"
    mkdir -p "$FETCHCONTENT_CACHE_ROOT/control"
    git clone -q "$control_url" "$FETCHCONTENT_CACHE_ROOT/control/nested"
    git -C "$FETCHCONTENT_CACHE_ROOT/control/nested" checkout -q "$sub_sha"
    check "$([ -e "$FETCHCONTENT_CACHE_ROOT/control/nested/.git" ] && echo yes || echo no)" "yes" \
        "control: the fixture submodule materializes at its gitlink"
    check "$(git -C "$FETCHCONTENT_CACHE_ROOT/control/nested" rev-parse HEAD)" "$sub_sha" \
        "control: parent gitlink materializes at its recorded commit"

    ensure_shared_git_source "Bare" "file://$tmp/upstream" "$sha" "bare" "no-submodules" >/dev/null 2>&1
    check "$?" "0" "no-submodules priming succeeds"
    check "$([ -f "$FETCHCONTENT_CACHE_ROOT/bare/.gitmodules" ] && echo yes || echo no)" "yes" \
        "no-submodules priming checked out the superproject"
    check "$(ls -A "$FETCHCONTENT_CACHE_ROOT/bare/nested" 2>/dev/null | wc -l | tr -d ' ')" "0" \
        "no-submodules priming leaves the submodule path empty"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== archive downloads retry every transient failure"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    export FETCHCONTENT_CACHE_ROOT="$tmp/cache"
    mkdir -p "$tmp/bin"
    python3 -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1], "w").writestr("lib/runtime.txt", "ok\n")' \
        "$tmp/fixture.zip"
    # A stub curl records the arguments the real function passes and serves the
    # fixture archive, so the flags are checked where they are used rather than
    # restated from the source text.
    cat > "$tmp/bin/curl" <<STUB
#!/usr/bin/env bash
printf '%s\n' "\$@" > "$tmp/curl.args"
out=""
while [ \$# -gt 0 ]; do [ "\$1" = "-o" ] && out="\$2"; shift; done
cp "$tmp/fixture.zip" "\$out"
STUB
    chmod +x "$tmp/bin/curl"
    PATH="$tmp/bin:$PATH" ensure_shared_archive_source "Runtime" "https://example.invalid/r.zip" \
        "runtime-v1" "$tmp/no-seed" >/dev/null 2>&1
    check "$?" "0" "archive priming succeeds through the stub"
    check "$(cat "$FETCHCONTENT_CACHE_ROOT/runtime-v1/lib/runtime.txt" 2>/dev/null)" "ok" \
        "control: the stub's archive was downloaded and unpacked"
    args="$(tr '\n' ' ' < "$tmp/curl.args" 2>/dev/null)"
    # A 5xx, a DNS failure and a connection reset each failed a release or the
    # required bootstrap; plain --retry treats none of them as transient.
    for flag in "--fail" "--retry-all-errors" "--connect-timeout"; do
        check "$(printf '%s' "$args" | grep -c -- "$flag ")" "1" "the archive curl passes $flag"
    done
    retries="$(printf '%s' "$args" | sed -n 's/.*--retry \([0-9][0-9]*\) .*/\1/p')"
    check "$([ "${retries:-0}" -ge 5 ] && echo yes || echo no)" "yes" \
        "the archive curl retries at least five times (got '${retries}')"

    # Every curl in setup.sh, not only this one, must survive the same blips.
    unretried="$(sed -e ':a' -e '/\\$/N; s/\\\n//; ta' "$SETUP_SH" \
        | grep -E '(^|[[:space:]"(])curl[[:space:]]' | grep -v '^[[:space:]]*#' \
        | grep -v -- '--retry-all-errors' | grep -v 'command -v curl' || true)"
    check "$unretried" "" "every curl invocation in setup.sh names --retry-all-errors"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== a digest-pinned archive is refused unless its SHA-256 matches"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    export FETCHCONTENT_CACHE_ROOT="$tmp/cache"
    mkdir -p "$tmp/bin" "$tmp/seed/lib"
    printf 'unverifiable\n' > "$tmp/seed/lib/runtime.txt"
    python3 - "$tmp/fixture.zip" <<'PY'
import sys
from zipfile import ZIP_DEFLATED, ZipFile

with ZipFile(sys.argv[1], "w", ZIP_DEFLATED) as archive:
    archive.writestr("lib/runtime.txt", "ok\n")
    archive.writestr("include/header name.h", "fixture header\n")
PY
    good="$(sha256_of_file "$tmp/fixture.zip")"
    wrong="0000000000000000000000000000000000000000000000000000000000000000"
    cat > "$tmp/bin/curl" <<STUB
#!/usr/bin/env bash
echo call >> "$tmp/curl.calls"
out=""
while [ \$# -gt 0 ]; do [ "\$1" = "-o" ] && out="\$2"; shift; done
cp "$tmp/fixture.zip" "\$out"
STUB
    chmod +x "$tmp/bin/curl"
    check "$(printf '%s' "$good" | grep -cE '^[0-9a-f]{64}$')" "1" "control: sha256_of_file yields a digest"

    err="$(PATH="$tmp/bin:$PATH" ensure_shared_archive_source "Runtime" "https://example.invalid/r.zip" \
        "pinned-v1" "$tmp/seed" "$wrong" 2>&1 >/dev/null)"
    rc=$?
    check "$([ "$rc" -ne 0 ] && echo refused || echo accepted)" "refused" "a wrong digest is refused"
    check "$(printf '%s' "$err" | grep -c "expected: $wrong")" "1" "the refusal names the expected digest"
    check "$(printf '%s' "$err" | grep -c "found:    $good")" "1" "the refusal names the digest it found"
    check "$(printf '%s' "$err" | grep -c 'deps/manifest.json')" "1" "the refusal says where the pin lives"
    check "$([ -e "$FETCHCONTENT_CACHE_ROOT/pinned-v1" ] && echo present || echo absent)" "absent" \
        "a refused archive is never extracted (and the unverifiable seed is not used)"
    check "$([ -e "$FETCHCONTENT_CACHE_ROOT/.pinned-v1.complete" ] && echo present || echo absent)" "absent" \
        "a refused archive never gets a completion marker"
    check "$([ -e "$FETCHCONTENT_CACHE_ROOT/.pinned-v1.lock" ] && echo held || echo released)" "released" \
        "a refused archive releases its cache lock"

    PATH="$tmp/bin:$PATH" ensure_shared_archive_source "Runtime" "https://example.invalid/r.zip" \
        "pinned-v1" "$tmp/seed" "$good" >/dev/null 2>&1
    check "$?" "0" "the pinned digest is accepted"
    check "$(cat "$FETCHCONTENT_CACHE_ROOT/pinned-v1/lib/runtime.txt" 2>/dev/null)" "ok" \
        "the verified archive (not the seed) was unpacked"
    check "$(grep -cx "sha256=$good" "$FETCHCONTENT_CACHE_ROOT/.pinned-v1.complete")" "1" \
        "the completion marker records the verified digest"

    # A cache primed before the pin carries a marker with no digest; it is
    # re-fetched rather than trusted.
    printf 'ref=https://example.invalid/r.zip\ncompleted=1\n' > "$FETCHCONTENT_CACHE_ROOT/.pinned-v1.complete"
    rm -f "$tmp/curl.calls"
    PATH="$tmp/bin:$PATH" ensure_shared_archive_source "Runtime" "https://example.invalid/r.zip" \
        "pinned-v1" "$tmp/seed" "$good" >/dev/null 2>&1
    check "$?" "0" "a legacy cache is re-primed"
    check "$(wc -l < "$tmp/curl.calls" 2>/dev/null | tr -d ' ')" "1" "a legacy marker forces a verified re-download"

    # With the pinned tree digest, a legacy cache whose files match is adopted
    # in place (no download, no directory churn under concurrent builds) and
    # one whose files differ is re-fetched.
    tree="$(tree_sha256_of_dir "$FETCHCONTENT_CACHE_ROOT/pinned-v1")"
    check "$tree" "$(python3 -I "$REPO_ROOT/tools/deps/wgpu_native_digests.py" "$tmp/fixture.zip" \
        | python3 -I -c 'import json,sys; print(json.load(sys.stdin)["tree_sha256"])')" \
        "setup's tree digest equals wgpu_native_digests.py's"
    printf 'ref=https://example.invalid/r.zip\ncompleted=1\n' > "$FETCHCONTENT_CACHE_ROOT/.pinned-v1.complete"
    rm -f "$tmp/curl.calls"
    PATH="$tmp/bin:$PATH" ensure_shared_archive_source "Runtime" "https://example.invalid/r.zip" \
        "pinned-v1" "$tmp/seed" "$good" "$tree" >/dev/null 2>&1
    check "$?" "0" "a legacy cache with matching files is adopted"
    check "$([ -e "$tmp/curl.calls" ] && echo downloaded || echo adopted)" "adopted" \
        "a legacy cache with matching files is not downloaded again"
    check "$(grep -cx "sha256=$good" "$FETCHCONTENT_CACHE_ROOT/.pinned-v1.complete")" "1" \
        "an adopted cache's marker now records the verified digest"
    printf 'ref=https://example.invalid/r.zip\ncompleted=1\n' > "$FETCHCONTENT_CACHE_ROOT/.pinned-v1.complete"
    printf 'tampered\n' > "$FETCHCONTENT_CACHE_ROOT/pinned-v1/lib/runtime.txt"
    PATH="$tmp/bin:$PATH" ensure_shared_archive_source "Runtime" "https://example.invalid/r.zip" \
        "pinned-v1" "$tmp/seed" "$good" "$tree" >/dev/null 2>&1
    check "$(cat "$FETCHCONTENT_CACHE_ROOT/pinned-v1/lib/runtime.txt" 2>/dev/null)" "ok" \
        "a legacy cache whose files differ is replaced by the verified archive"

    rm -f "$tmp/curl.calls"
    PATH="$tmp/bin:$PATH" ensure_shared_archive_source "Runtime" "https://example.invalid/r.zip" \
        "pinned-v1" "$tmp/seed" "$good" >/dev/null 2>&1
    check "$?" "0" "a verified cache is reused"
    check "$([ -e "$tmp/curl.calls" ] && echo downloaded || echo reused)" "reused" \
        "a cache whose marker records the pin is not downloaded again"

    err="$(FETCHCONTENT_FULLY_DISCONNECTED=ON PATH="$tmp/bin:$PATH" ensure_shared_archive_source \
        "Runtime" "https://example.invalid/r.zip" "pinned-v2" "$tmp/seed" "$good" 2>&1 >/dev/null)"
    rc=$?
    check "$([ "$rc" -ne 0 ] && echo refused || echo accepted)" "refused" \
        "FETCHCONTENT_FULLY_DISCONNECTED refuses to download an unprimed cache"
    check "$([ -e "$tmp/curl.calls" ] && echo downloaded || echo offline)" "offline" \
        "FETCHCONTENT_FULLY_DISCONNECTED never reaches the network"
    check "$(printf '%s' "$err" | grep -c 'FETCHCONTENT_FULLY_DISCONNECTED')" "1" \
        "the disconnected refusal names the setting"

    check "$(wgpu_native_pinned_sha256 wgpu-macos-aarch64-release v24.0.3.1)" \
        "$(python3 -I -c 'import json,sys; d=[x for x in json.load(open(sys.argv[1]))["dependencies"] if x["name"]=="wgpu-native"][0]; a=[a for a in d["artifacts"] if a["name"]=="wgpu-macos-aarch64-release"][0]; print(a["sha256"], a["tree_sha256"])' "$REPO_ROOT/tools/deps/manifest.json")" \
        "setup reads the wgpu-native pins from the manifest"
    wgpu_native_pinned_sha256 wgpu-macos-aarch64-release v0.0.0 >/dev/null 2>&1
    check "$?" "1" "a version the manifest does not pin has no digest"

    # Some Git Bash installations have no unzip. Use only the tools needed
    # to prime a fresh cache, plus the existing CMake dependency.
    fallback_bin="$tmp/no-unzip"
    mkdir -p "$fallback_bin" "$tmp/download scratch"
    for tool in bash sh mkdir hostname date tr mktemp awk cp rm mv cmake; do
        tool_path="$(type -P "$tool")" && ln -s "$tool_path" "$fallback_bin/$tool" || exit 1
    done
    for tool in sha256sum shasum openssl; do
        if tool_path="$(type -P "$tool")"; then
            ln -s "$tool_path" "$fallback_bin/$tool" || exit 1
        fi
    done
    ln -s "$tmp/bin/curl" "$fallback_bin/curl" || exit 1
    check "$(PATH="$fallback_bin" command -v unzip)" "" "fallback control has no unzip on PATH"
    (
        cd "$tmp" || exit 1
        TMPDIR="download scratch" PATH="$fallback_bin" ensure_shared_archive_source \
            "Runtime" "https://example.invalid/r.zip" "cmake-fallback" "$tmp/seed" "$good"
    )
    check "$?" "0" "a digest-pinned ZIP primes without unzip"
    diff -r "$FETCHCONTENT_CACHE_ROOT/pinned-v1" "$FETCHCONTENT_CACHE_ROOT/cmake-fallback"
    check "$?" "0" "the fallback produces the same archive files and bytes"
    check "$(grep -cx "sha256=$good" "$FETCHCONTENT_CACHE_ROOT/.cmake-fallback.complete" 2>/dev/null)" "1" \
        "the fallback publishes the same digest marker"

    mv "$tmp/fixture.zip" "$tmp/valid.zip"
    printf 'not a ZIP archive\n' > "$tmp/fixture.zip"
    invalid="$(sha256_of_file "$tmp/fixture.zip")"
    PATH="$fallback_bin" ensure_shared_archive_source "Runtime" "https://example.invalid/r.zip" \
        "invalid-zip" "$tmp/seed" "$invalid" >/dev/null 2>&1
    check "$([ "$?" -ne 0 ] && echo refused || echo accepted)" "refused" \
        "an invalid ZIP is refused even when its digest matches"
    check "$([ -e "$FETCHCONTENT_CACHE_ROOT/invalid-zip" ] && echo present || echo absent)" "absent" \
        "failed extraction does not publish a cache directory"
    check "$([ -e "$FETCHCONTENT_CACHE_ROOT/.invalid-zip.complete" ] && echo present || echo absent)" "absent" \
        "failed extraction does not publish its completion marker"
    check "$([ -e "$FETCHCONTENT_CACHE_ROOT/.invalid-zip.lock" ] && echo held || echo released)" "released" \
        "failed extraction releases the cache lock"
    mv "$tmp/valid.zip" "$tmp/fixture.zip"
    PATH="$fallback_bin" ensure_shared_archive_source "Runtime" "https://example.invalid/r.zip" \
        "invalid-zip" "$tmp/seed" "$good" >/dev/null 2>&1
    check "$?" "0" "a valid ZIP retries after an extraction failure"
    check "$([ -e "$FETCHCONTENT_CACHE_ROOT/invalid-zip.partial" ] && echo present || echo absent)" "absent" \
        "successful retry leaves no partial cache"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== non-interactive setup never accepts an install prompt"
(
    load_setup_lib
    NON_INTERACTIVE=true
    CI_MODE=false
    prompt_yn "install fixture" && result=yes || result=no
    check "$result" "no" "--non-interactive declines package installation"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== dependency-only status ignores unrelated earlier audit findings"
(
    load_setup_lib
    CI_MODE=false
    ERRORS=4
    DEPENDENCY_ERRORS_START=$ERRORS
    check "$(dependency_bootstrap_error_count)" "0" \
        "earlier environment findings do not fail dependency bootstrap"
    ERRORS=$((ERRORS + 1))
    check "$(dependency_bootstrap_error_count)" "1" \
        "a provisioning failure still fails dependency bootstrap"
    check "$(dependency_bootstrap_exit_error_count)" "1" \
        "local dependency-only exit ignores earlier host audit findings"
    CI_MODE=true
    check "$(dependency_bootstrap_exit_error_count)" "5" \
        "CI dependency-only host admission preserves every audit failure"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== shared cache location is machine-configurable"
(
    load_setup_lib
    PLATFORM=macOS
    PULP_SHARED_FETCHCONTENT_SOURCE_DIR="/example/mounted-volume/pulp-cache"
    check "$(fetchcontent_cache_root)" "$PULP_SHARED_FETCHCONTENT_SOURCE_DIR" \
        "explicit cache root wins without machine-name or checkout-path assumptions"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== explicit source override below the cache root remains developer-managed"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/cache/choc-dev" "$tmp/src"
    printf 'developer edit\n' > "$tmp/cache/choc-dev/value.txt"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(explicit_override NONE)
set(PULP_SHARED_FETCHCONTENT_SOURCE_DIR "$tmp/cache")
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
set(FETCHCONTENT_SOURCE_DIR_CHOC "$tmp/cache/choc-dev" CACHE PATH "")
include("$REPO_ROOT/tools/cmake/PulpFetchContent.cmake")
pulp_register_fetchcontent_source(choc REF fixture)
pulp_materialize_mutable_fetchcontent_source(choc PATCH_KEY fixture)
file(WRITE "\${CMAKE_BINARY_DIR}/selected.txt" "\${FETCHCONTENT_SOURCE_DIR_CHOC}")
EOF
    cmake -S "$tmp/src" -B "$tmp/build" >/dev/null 2>&1
    check "$(cat "$tmp/build/selected.txt")" "$tmp/cache/choc-dev" \
        "an explicit override is not replaced with a frozen build-local copy"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== a patched shared source updates FetchContent's cache path"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/cache/choc-v1" "$tmp/src"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(mutable_cache_path NONE)
set(PULP_SHARED_FETCHCONTENT_SOURCE_DIR "$tmp/cache")
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
include("$REPO_ROOT/tools/cmake/PulpFetchContent.cmake")
pulp_register_fetchcontent_source(choc REF v1)
pulp_materialize_mutable_fetchcontent_source(choc PATCH_KEY fixture)
get_property(cache_source CACHE FETCHCONTENT_SOURCE_DIR_CHOC PROPERTY VALUE)
file(WRITE "\${CMAKE_BINARY_DIR}/cache-source.txt" "\${cache_source}")
EOF
    cmake -S "$tmp/src" -B "$tmp/build" >/dev/null 2>&1
    check "$(cat "$tmp/build/cache-source.txt" 2>/dev/null)" "$tmp/build/_deps/pulp-mutable-choc-src" \
        "FetchContent cache consumers use the patched build-local source"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== a warm configure keeps shared CHOC origin and honors a hand-written override"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/cache/choc-v1" "$tmp/src" "$tmp/operator"
    printf 'v1\n' > "$tmp/cache/choc-v1/value.txt"
    printf 'operator\n' > "$tmp/operator/value.txt"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(shared_reconfigure NONE)
set(PULP_SHARED_FETCHCONTENT_SOURCE_DIR "$tmp/cache")
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
include("$REPO_ROOT/tools/cmake/PulpFetchContent.cmake")
pulp_register_fetchcontent_source(choc REF v1)
file(WRITE "\${CMAKE_BINARY_DIR}/registered.txt" "\${FETCHCONTENT_SOURCE_DIR_CHOC}")
pulp_materialize_mutable_fetchcontent_source(choc PATCH_KEY "\${TEST_KEY}")
file(WRITE "\${CMAKE_BINARY_DIR}/selected.txt" "\${FETCHCONTENT_SOURCE_DIR_CHOC}")
EOF

    cmake -S "$tmp/src" -B "$tmp/build" -DTEST_KEY=one >/dev/null 2>&1
    check "$(cat "$tmp/build/registered.txt")" "$tmp/cache/choc-v1" \
        "the first configure registers the shared checkout"
    check "$(cat "$tmp/build/selected.txt")" "$tmp/build/_deps/pulp-mutable-choc-src" \
        "the first configure exposes the mutable consumer copy"
    check "$(cat "$tmp/build/_deps/pulp-mutable-choc-src/value.txt")" "v1" \
        "the first mutable copy is stamped from the shared checkout"

    printf 'v2\n' > "$tmp/cache/choc-v1/value.txt"
    cmake -S "$tmp/src" -B "$tmp/build" -DTEST_KEY=two >/dev/null 2>&1
    check "$(cat "$tmp/build/registered.txt")" "$tmp/cache/choc-v1" \
        "the second configure still registers the shared checkout"
    check "$(cat "$tmp/build/selected.txt")" "$tmp/build/_deps/pulp-mutable-choc-src" \
        "the second configure keeps the mutable consumer copy"
    check "$(cat "$tmp/build/_deps/pulp-mutable-choc-src/value.txt")" "v2" \
        "the second configure re-stamps the intact mutable copy"

    cmake -S "$tmp/src" -B "$tmp/build" -DTEST_KEY=three \
        -DFETCHCONTENT_SOURCE_DIR_CHOC="$tmp/operator" >/dev/null 2>&1
    check "$(cat "$tmp/build/registered.txt")" "$tmp/operator" \
        "a hand-written source path remains an operator override"
    check "$(cat "$tmp/build/selected.txt")" "$tmp/operator" \
        "the operator override is the consumer path"
    check "$(cat "$tmp/operator/value.txt")" "operator" \
        "the operator override is not replaced or patched"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== a warm build follows shared cache pin changes without exposing the cache"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/cache/choc-v1" "$tmp/cache/choc-v2" "$tmp/src"
    printf 'v1\n' > "$tmp/cache/choc-v1/value.txt"
    printf 'v2\n' > "$tmp/cache/choc-v2/value.txt"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(shared_pin_change NONE)
set(PULP_SHARED_FETCHCONTENT_SOURCE_DIR "$tmp/cache")
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
include("$REPO_ROOT/tools/cmake/PulpFetchContent.cmake")
pulp_register_fetchcontent_source(choc REF "\${TEST_REF}")
file(WRITE "\${CMAKE_BINARY_DIR}/registered.txt" "\${FETCHCONTENT_SOURCE_DIR_CHOC}")
pulp_materialize_mutable_fetchcontent_source(choc PATCH_KEY "\${TEST_REF}")
file(WRITE "\${CMAKE_BINARY_DIR}/selected.txt" "\${FETCHCONTENT_SOURCE_DIR_CHOC}")
EOF
    cmake -S "$tmp/src" -B "$tmp/build" -DTEST_REF=v1 >/dev/null 2>&1
    cmake -S "$tmp/src" -B "$tmp/build" -DTEST_REF=v2 >/dev/null 2>&1
    selected="$(cat "$tmp/build/selected.txt")"
    check "$selected" "$tmp/build/_deps/pulp-mutable-choc-src" \
        "a pin bump keeps the patched dependency build-local"
    check "$(cat "$selected/value.txt")" "v2" \
        "the build-local copy refreshes from the newly pinned cache"
    check "$(cat "$tmp/build/registered.txt")" "$tmp/cache/choc-v2" \
        "the automatic shared selection advances to the new pin"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== a reconfigure with another cache root never exposes the previous shared selection"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/cache-a/choc-v1" "$tmp/cache-b" "$tmp/src"
    printf 'v1\n' > "$tmp/cache-a/choc-v1/value.txt"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(shared_root_change NONE)
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
include("$REPO_ROOT/tools/cmake/PulpFetchContent.cmake")
pulp_register_fetchcontent_source(choc REF v1)
pulp_materialize_mutable_fetchcontent_source(choc PATCH_KEY fixture)
file(WRITE "\${CMAKE_BINARY_DIR}/selected.txt" "\${FETCHCONTENT_SOURCE_DIR_CHOC}")
EOF
    PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$tmp/cache-a" cmake -S "$tmp/src" -B "$tmp/build" >/dev/null 2>&1
    PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$tmp/cache-b" cmake -S "$tmp/src" -B "$tmp/build" >/dev/null 2>&1
    check "$(cat "$tmp/build/selected.txt")" "$tmp/build/_deps/pulp-mutable-choc-src" \
        "the patched dependency stays build-local after the cache root changes"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== a git shared cache is copied from its object store, not its working tree"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/cache/choc-v1" "$tmp/src"
    printf 'v1\n' > "$tmp/cache/choc-v1/value.txt"
    git init -q "$tmp/cache/choc-v1"
    git -C "$tmp/cache/choc-v1" config user.email fixture@pulp.audio
    git -C "$tmp/cache/choc-v1" config user.name fixture
    git -C "$tmp/cache/choc-v1" add value.txt
    git -C "$tmp/cache/choc-v1" commit -qm fixture
    printf 'patched in place\n' > "$tmp/cache/choc-v1/value.txt"
    printf 'junk\n' > "$tmp/cache/choc-v1/.DS_Store"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(shared_object_store NONE)
set(PULP_SHARED_FETCHCONTENT_SOURCE_DIR "$tmp/cache")
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
include("$REPO_ROOT/tools/cmake/PulpFetchContent.cmake")
pulp_register_fetchcontent_source(choc REF v1)
pulp_materialize_mutable_fetchcontent_source(choc PATCH_KEY fixture)
file(WRITE "\${CMAKE_BINARY_DIR}/selected.txt" "\${FETCHCONTENT_SOURCE_DIR_CHOC}")
EOF
    cmake -S "$tmp/src" -B "$tmp/build" >/dev/null 2>&1
    selected="$(cat "$tmp/build/selected.txt")"
    check "$(cat "$selected/value.txt")" "v1" "the copy holds the committed bytes, not a working-tree edit"
    check "$([ -e "$selected/.DS_Store" ] && echo present || echo absent)" "absent" \
        "an untracked file in the shared cache does not reach the copy"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== a git shared cache must sit on the registered commit pin"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/cache/choc-seed" "$tmp/src"
    printf 'pinned\n' > "$tmp/cache/choc-seed/value.txt"
    git init -q "$tmp/cache/choc-seed"
    git -C "$tmp/cache/choc-seed" config user.email fixture@pulp.audio
    git -C "$tmp/cache/choc-seed" config user.name fixture
    git -C "$tmp/cache/choc-seed" add value.txt
    git -C "$tmp/cache/choc-seed" commit -qm fixture
    head="$(git -C "$tmp/cache/choc-seed" rev-parse HEAD)"
    other="0123456789abcdef0123456789abcdef01234567"
    # Three cache entries holding the same checkout: one keyed by its own
    # commit, one keyed by a commit it is not on, one keyed by a tag name.
    cp -R "$tmp/cache/choc-seed" "$tmp/cache/choc-$head"
    cp -R "$tmp/cache/choc-seed" "$tmp/cache/choc-$other"
    cp -R "$tmp/cache/choc-seed" "$tmp/cache/choc-v1"
    cat > "$tmp/src/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.24)
project(shared_pin_check NONE)
set(PULP_SHARED_FETCHCONTENT_SOURCE_DIR "$tmp/cache")
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
include("$REPO_ROOT/tools/cmake/PulpFetchContent.cmake")
pulp_register_fetchcontent_source(choc REF "\${TEST_REF}")
pulp_materialize_mutable_fetchcontent_source(choc PATCH_KEY fixture)
file(WRITE "\${CMAKE_BINARY_DIR}/selected.txt" "\${FETCHCONTENT_SOURCE_DIR_CHOC}")
EOF
    # Control: the pin that matches HEAD configures and materializes.
    cmake -S "$tmp/src" -B "$tmp/build-ok" -DTEST_REF="$head" >"$tmp/ok.log" 2>&1; rc=$?
    check "$rc" "0" "a checkout on the registered commit configures"
    check "$(cat "$tmp/build-ok/selected.txt" 2>/dev/null)" "$tmp/build-ok/_deps/pulp-mutable-choc-src" \
        "the matching checkout is still copied build-local"
    # A checkout that drifted from its pin fails closed, naming both commits.
    cmake -S "$tmp/src" -B "$tmp/build-drift" -DTEST_REF="$other" >"$tmp/drift.log" 2>&1; rc=$?
    check "$([ "$rc" -eq 0 ] && echo configured || echo refused)" "refused" \
        "a checkout off the registered commit fails configure"
    # CMake re-wraps message() text, so compare against the joined log.
    joined="$(tr -s '\n ' '  ' < "$tmp/drift.log")"
    check "$(printf '%s' "$joined" | grep -c "is at commit $head, but pulp_register_fetchcontent_source pinned $other")" "1" \
        "the refusal names the checkout commit and the registered pin"
    check "$([ -e "$tmp/build-drift/_deps/pulp-mutable-choc-src" ] && echo copied || echo absent)" "absent" \
        "no build-local copy is made from a drifted checkout"
    # A symbolic pin has no commit to compare and stays keyed by name only.
    cmake -S "$tmp/src" -B "$tmp/build-tag" -DTEST_REF=v1 >"$tmp/tag.log" 2>&1; rc=$?
    check "$rc" "0" "a symbolic pin does not trip the commit check"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== the CHOC patch set applies once, is idempotent, and fails closed"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    # Every anchor below is copied from the pinned CHOC source, so a patch that
    # matches here matches the header Pulp actually fetches.
    write_choc_fixture() {
        local root="$1"
        mkdir -p "$root/choc/javascript" "$root/choc/text" "$root/choc/platform"
        cat > "$root/choc/platform/choc_FileWatcher.h" <<'EOF'
        FSEventStreamSetDispatchQueue (eventStream, dispatchQueue);
        FSEventStreamStart (eventStream);
            FSEventStreamStop (eventStream);
            FSEventStreamInvalidate (eventStream);
            FSEventStreamRelease (eventStream);
EOF
        cat > "$root/choc/javascript/choc_javascript_V8.h" <<'EOF'
#include "choc_javascript.h"
        isolate->SetHostImportModuleDynamicallyCallback (+[] (v8::Local<v8::Context> c,
                                                              v8::Local<v8::Data> /*hostOptions*/,
                                                              v8::Local<v8::Value> /*resourceName*/,
                                                              v8::Local<v8::String> specifier,
                                                              v8::Local<v8::FixedArray> /*importAssertions*/)
        {
            return static_cast<V8Context*> (c->GetIsolate()->GetData (0))
                ->loadDynamicModule (c, specifier);
        });
    std::string v8StringToStd (v8::String& s)
    {
        std::string result;
        auto len = s.Utf8Length (isolate);
        result.resize (static_cast<std::string::size_type> (len));
        s.WriteUtf8 (isolate, result.data(), len);
        return result;
    }
        auto data = info.Data()->Int32Value (localContext);
            {
                using IteratorType = decltype (iterator);

                propNames.ToLocalChecked()->Iterate (c, +[] (uint32_t, v8::Local<v8::Value> key, void* i)
                {
                    (*static_cast<IteratorType*> (i)) (key);
                    return v8::Array::CallbackResult::kContinue;
                },
                std::addressof (iterator));
            }
        auto ok = mod.ToLocalChecked()->InstantiateModule (localContext, +[] (v8::Local<v8::Context> c, v8::Local<v8::String> specifier,
                                                                              v8::Local<v8::FixedArray>, v8::Local<v8::Module>)
        {
            return static_cast<V8Context*> (c->GetIsolate()->GetData (0))
                ->loadStaticModule (c, specifier);
        });
EOF
        cat > "$root/choc/text/choc_JSON.h" <<'EOF'
                    hadExponent = true;
                    popIf ('-');
                    continue;
EOF
    }
    write_patch_script() {
        cat > "$1/patch.cmake" <<EOF
include("$REPO_ROOT/tools/cmake/PulpPatchChoc.cmake")
pulp_patch_choc_v8("$1/choc-src")
pulp_patch_choc_json_number_exponent("$1/choc-src")
pulp_patch_choc_file_watcher("$1/choc-src")
EOF
    }

    mkdir -p "$tmp/good"
    write_choc_fixture "$tmp/good/choc-src"
    write_patch_script "$tmp/good"
    v8h="$tmp/good/choc-src/choc/javascript/choc_javascript_V8.h"
    jsonh="$tmp/good/choc-src/choc/text/choc_JSON.h"
    watchh="$tmp/good/choc-src/choc/platform/choc_FileWatcher.h"
    cmake -P "$tmp/good/patch.cmake" >/dev/null 2>&1
    check "$?" "0" "the patch set applies to a header carrying every reviewed anchor"
    once="$(cat "$v8h" "$jsonh" "$watchh" | cksum)"
    check "$(grep -c 'v8-version.h' "$v8h")" "1" "the V8 version include is applied exactly once"
    check "$(grep -c -- '-> v8::MaybeLocal<v8::Promise>' "$v8h")" "1" \
        "the dynamic-import callback patch is applied exactly once"
    check "$(grep -c -- '-> v8::MaybeLocal<v8::Module>' "$v8h")" "1" \
        "the static-module callback patch is applied exactly once"
    check "$(grep -c 'GetIsolate()' "$v8h")" "0" "no callback still reads Context::GetIsolate"
    check "$(grep -c 'Utf8LengthV2' "$v8h")" "1" "the V8 string patch is applied exactly once"
    check "$(grep -c -- '->Iterate (' "$v8h")" "0" \
        "the v8ToChoc property walk no longer uses Array::Iterate"
    check "$(grep -c 'i < names->Length()' "$v8h")" "1" \
        "the index-loop property walk is applied exactly once"
    check "$(grep -c -F 'info.Data().As<v8::Value>()->Int32Value' "$v8h")" "1" \
        "the native-callback data cast is applied exactly once"
    check "$(grep -c "popIf ('+')" "$jsonh")" "1" "the JSON exponent patch is applied exactly once"
    check "$(grep -c 'dispatch_queue_set_specific' "$watchh")" "1" \
        "the file watcher queue tag is applied exactly once"
    check "$(grep -c 'dispatch_sync_f (dispatchQueue' "$watchh")" "1" \
        "the file watcher drain is applied exactly once"

    cmake -P "$tmp/good/patch.cmake" >/dev/null 2>&1
    check "$?" "0" "a second configure over the patched headers succeeds"
    twice="$(cat "$v8h" "$jsonh" "$watchh" | cksum)"
    check "$twice" "$once" "a second configure leaves the patched headers unchanged"

    # A header an earlier Windows configure wrote with CRLF must migrate to LF
    # on the next configure instead of stopping at an anchor that no longer matches.
    for crlf_header in "$v8h" "$jsonh" "$watchh"; do
        awk '{printf "%s\r\n", $0}' "$crlf_header" > "$crlf_header.crlf" && mv "$crlf_header.crlf" "$crlf_header"
    done
    check "$(LC_ALL=C cat "$v8h" "$jsonh" "$watchh" | LC_ALL=C grep -c $'\r')" "$(cat "$v8h" "$jsonh" "$watchh" | wc -l | tr -d ' ')" \
        "the patched headers now carry CRLF line endings"
    cmake -P "$tmp/good/patch.cmake" >/dev/null 2>&1
    check "$?" "0" "a configure over CRLF-patched headers succeeds"
    check "$(LC_ALL=C cat "$v8h" "$jsonh" "$watchh" | LC_ALL=C grep -c $'\r')" "0" \
        "a configure over CRLF-patched headers rewrites them with LF"
    check "$(cat "$v8h" "$jsonh" "$watchh" | cksum)" "$once" \
        "the migrated headers match the bytes a fresh configure writes"

    # Each anchor removed on its own must stop the configure and name its patch.
    # The pattern deletes one line that only that anchor contains.
    for case in \
        'include|^#include "choc_javascript.h"$|V8 version include' \
        'dynamic|SetHostImportModuleDynamicallyCallback|V8 dynamic-import callback' \
        'utf8|auto len = s.Utf8Length (isolate);|V8 UTF-8 string conversion' \
        'iterate|using IteratorType = decltype (iterator);|V8 v8ToChoc property walk' \
        'static|loadStaticModule (c, specifier);|V8 static-module instantiate callback' \
        'callback|auto data = info.Data()|V8 native-callback data' \
        'json|popIf (.-.);|JSON exponent parser' \
        'watchtag|FSEventStreamStart (eventStream);|file watcher queue tag' \
        'watchdrain|FSEventStreamInvalidate (eventStream);|file watcher drain on destruction'
    do
        label="${case%%|*}"; rest="${case#*|}"
        pattern="${rest%%|*}"; patch_name="${rest#*|}"
        mkdir -p "$tmp/$label"
        write_choc_fixture "$tmp/$label/choc-src"
        write_patch_script "$tmp/$label"
        case "$label" in
            json) target="$tmp/$label/choc-src/choc/text/choc_JSON.h" ;;
            watch*) target="$tmp/$label/choc-src/choc/platform/choc_FileWatcher.h" ;;
            *) target="$tmp/$label/choc-src/choc/javascript/choc_javascript_V8.h" ;;
        esac
        grep -v -- "$pattern" "$target" > "$target.new" && mv "$target.new" "$target"
        out="$(cmake -P "$tmp/$label/patch.cmake" 2>&1)"; rc=$?
        check "$([ "$rc" -ne 0 ] && echo failed || echo passed)" "failed" \
            "a header missing the $patch_name anchor stops the configure"
        # CMake wraps long messages, so join the lines before matching.
        check "$(printf '%s' "$out" | tr '\n' ' ' | tr -s ' ' | grep -c -F "CHOC $patch_name")" "1" \
            "the failure names the $patch_name patch"
    done

    mkdir -p "$tmp/noheader"
    write_choc_fixture "$tmp/noheader/choc-src"
    write_patch_script "$tmp/noheader"
    rm "$tmp/noheader/choc-src/choc/javascript/choc_javascript_V8.h"
    out="$(cmake -P "$tmp/noheader/patch.cmake" 2>&1)"; rc=$?
    check "$([ "$rc" -ne 0 ] && echo failed || echo passed)" "failed" \
        "a CHOC checkout without the V8 header stops the configure"
    check "$(printf '%s' "$out" | tr '\n' ' ' | tr -s ' ' | grep -c -F "CHOC V8 header not found")" "1" \
        "the failure names the missing V8 header"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== configure-time patches write dependency headers byte for byte"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    # file(WRITE) opens its stream in text mode, so on Windows it turns every
    # LF into CRLF and a patched header stops matching the bytes the other
    # platforms record. A configure-time patch file must write through its
    # binary-mode helper. A raw file(WRITE) or file(APPEND) still produces LF
    # on macOS and Linux, so this check reads the patch source, not the output.
    scan_raw_writes() {
        python3 -I -c '
import re, sys
text = open(sys.argv[1], encoding="utf-8").read()
text = "\n".join(re.sub(r"(?<!\\)#.*", "", line) for line in text.splitlines())
print(len(re.findall(r"\bfile\s*\(\s*(?:WRITE|APPEND)\b", text, re.IGNORECASE)))
' "$1"
    }
    patch_files="$(python3 -I -c '
import json, sys
seen = set()
def walk(node):
    if isinstance(node, dict):
        entry = node.get("configure_time_patches")
        if isinstance(entry, dict) and entry.get("file"):
            seen.add(entry["file"])
        for value in node.values():
            walk(value)
    elif isinstance(node, list):
        for value in node:
            walk(value)
walk(json.load(open(sys.argv[1], encoding="utf-8")))
print("\n".join(sorted(seen)))
' "$REPO_ROOT/tools/deps/patches.json")"
    check "$(printf '%s\n' "$patch_files" | grep -c -x -F tools/cmake/PulpPatchChoc.cmake)" "1" \
        "patches.json names the CHOC configure-time patch file"
    for rel in $patch_files; do
        check "$(scan_raw_writes "$REPO_ROOT/$rel")" "0" \
            "$rel writes no dependency source through file(WRITE) or file(APPEND)"
    done
    # The scan must see a command split across lines, and ignore a comment.
    printf 'file(\n  WRITE x y)\n# file(WRITE a b)\nfile( APPEND\n  c d)\n' > "$tmp/multiline.cmake"
    check "$(scan_raw_writes "$tmp/multiline.cmake")" "2" \
        "the write scan finds file(WRITE) and file(APPEND) split across lines and skips comments"

    # The helper must not transform what it writes: no @VAR@ or ${VAR}
    # expansion, no #cmakedefine handling, no line-ending change.
    printf 'a @FOO@ b\n${BAR} $<X> \\n\n#cmakedefine FOO\n#cmakedefine01 BAR\n@_pulp_choc_body@\n;semi;\n"q"\n\n' > "$tmp/expected.h"
    printf 'no final newline' > "$tmp/unterminated.h"
    cat > "$tmp/write.cmake" <<EOF
include("$REPO_ROOT/tools/cmake/PulpPatchChoc.cmake")
set(FOO expanded)
set(BAR expanded)
file(READ "\${INPUT}" _text)
_pulp_choc_write_header("\${OUTPUT}" "\${_text}")
EOF
    cmake -DINPUT="$tmp/expected.h" -DOUTPUT="$tmp/written.h" -P "$tmp/write.cmake" >/dev/null 2>&1
    check "$?" "0" "the header writer accepts text ending in a newline"
    check "$(cmp -s "$tmp/expected.h" "$tmp/written.h" && echo same || echo different)" "same" \
        "the header writer writes its text byte for byte"
    check "$(LC_ALL=C grep -c $'\r' "$tmp/written.h")" "0" "the header writer writes no carriage return"
    out="$(cmake -DINPUT="$tmp/unterminated.h" -DOUTPUT="$tmp/unterminated-out.h" -P "$tmp/write.cmake" 2>&1)"; rc=$?
    check "$([ "$rc" -ne 0 ] && echo failed || echo passed)" "failed" \
        "a header without a final newline stops the configure instead of gaining one"
    check "$(printf '%s' "$out" | tr '\n' ' ' | tr -s ' ' | grep -c -F 'does not end with a newline')" "1" \
        "the failure says the header does not end with a newline"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== shared dependency links are location-independent"
(
    load_setup_lib
    PLATFORM=macOS
    temp_root="${TMPDIR:-/tmp}"
    checkout_root="${PULP_TEST_SECOND_VOLUME_ROOT:-$temp_root}"
    shared="$(mktemp -d "$temp_root/pulp-shared-cache-fixture.XXXXXX")"
    checkout="$(mktemp -d "$checkout_root/pulp-worktree-fixture.XXXXXX")"
    trap 'rm -rf "$shared" "$checkout"' EXIT
    mkdir -p "$shared/marker" "$checkout/external"
    printf 'shared\n' > "$shared/marker/value"
    git init -q "$shared"
    git -C "$shared" config user.email fixture@pulp.audio
    git -C "$shared" config user.name fixture
    git -C "$shared" add marker/value
    git -C "$shared" commit -qm fixture

    ERRORS=0
    reuse_shared_git_source "location-independent fixture" "$shared" \
        "$checkout/external/dependency" "marker/value" >/dev/null
    check "$(cat "$checkout/external/dependency/marker/value")" "shared" \
        "worktree link resolves a cache outside the checkout"
    check "$ERRORS" "0" "location-independent link reports no setup error"
    if [ -n "${PULP_TEST_SECOND_VOLUME_ROOT:-}" ]; then
        if stat -f '%d' "$shared" >/dev/null 2>&1; then
            shared_device="$(stat -f '%d' "$shared")"
            checkout_device="$(stat -f '%d' "$checkout")"
        else
            shared_device="$(stat -c '%d' "$shared")"
            checkout_device="$(stat -c '%d' "$checkout")"
        fi
        if [ "$shared_device" != "$checkout_device" ]; then
            ok "explicit second-volume fixture really crosses filesystems"
        else
            bad "PULP_TEST_SECOND_VOLUME_ROOT must identify a different filesystem"
        fi
    fi
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

# Git for Windows ships core.autocrlf=true, so an ordinary checkout rewrites
# every LF to CRLF. The three.js runtime cache is the one dependency verified
# against SHA-256 digests of upstream's own bytes
# (tools/cmake/threejs-runtime-manifest.json), so a converted checkout can never
# match its pin and the Windows release leg fails on the first pinned file.
# These tests simulate that config on any host, and prove both halves of the
# fix: the opted-in cache keeps the bytes verbatim, and a cache that did NOT opt
# in still behaves exactly as stock git would.

sha256_stdin() {
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 | cut -d' ' -f1
    else
        sha256sum | cut -d' ' -f1
    fi
}
sha256_of()  { sha256_stdin < "$1"; }
crlf_count() { LC_ALL=C tr -dc '\r' < "$1" | wc -c | tr -d ' '; }

# An upstream that publishes LF text (what three.js does) plus one file that is
# genuinely CRLF upstream, so the damage detector can be shown not to fire on
# bytes that were always CRLF.
make_eol_upstream() {
    local dir="$1"
    mkdir -p "$dir/build"
    git init -q "$dir"
    git -C "$dir" config user.email t@t.t
    git -C "$dir" config user.name t
    git -C "$dir" config uploadpack.allowFilter true
    git -C "$dir" config uploadpack.allowAnySHA1InWant true
    # Commit exactly these bytes rather than whatever the ambient config wants.
    git -C "$dir" config core.autocrlf false
    printf 'line one\nline two\n'          > "$dir/LICENSE"
    printf 'export const three = 1;\n'     > "$dir/build/three.module.js"
    printf 'crlf one\r\ncrlf two\r\n'      > "$dir/crlf-upstream.txt"
    git -C "$dir" add LICENSE build/three.module.js crlf-upstream.txt
    git -C "$dir" commit -qm runtime
}

echo "== verbatim-eol keeps upstream bytes under a Windows-style git config"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    make_eol_upstream "$tmp/upstream"
    sha="$(git -C "$tmp/upstream" rev-parse HEAD)"

    # A manifest digest is SHA-256 over upstream's own bytes, which is exactly
    # what the blob holds — so the blob digest IS the pin this cache must match.
    pinned_license="$(git -C "$tmp/upstream" cat-file blob HEAD:LICENSE | sha256_stdin)"
    pinned_module="$(git -C "$tmp/upstream" cat-file blob HEAD:build/three.module.js | sha256_stdin)"
    pinned_crlf="$(git -C "$tmp/upstream" cat-file blob HEAD:crlf-upstream.txt | sha256_stdin)"

    # Simulate Git for Windows for every git invocation below.
    printf '[core]\n\tautocrlf = true\n' > "$tmp/gitconfig.windows"
    export GIT_CONFIG_GLOBAL="$tmp/gitconfig.windows"

    # Control first: a cache that does NOT opt in must STILL be converted. If it
    # is not, the simulated Windows config never took effect and every "no CRLF"
    # assertion below would pass for the wrong reason.
    export FETCHCONTENT_CACHE_ROOT="$tmp/control-cache"
    mkdir -p "$FETCHCONTENT_CACHE_ROOT"
    ensure_shared_git_source "Control" "file://$tmp/upstream" "$sha" "control" >/dev/null 2>&1
    control="$FETCHCONTENT_CACHE_ROOT/control"
    check "$(crlf_count "$control/LICENSE")" "2" \
        "an unrelated checkout still converts (the simulated Windows config is live)"
    # --local: the simulated Windows config is global, so a plain read would
    # report its value for every repo and prove nothing about the pin.
    check "$(git -C "$control" config --local core.autocrlf || true)" "" \
        "an unrelated cache carries no end-of-line pin of its own"

    # Subject: the same upstream, opted in.
    export FETCHCONTENT_CACHE_ROOT="$tmp/pinned-cache"
    mkdir -p "$FETCHCONTENT_CACHE_ROOT"
    rc=0
    ensure_shared_git_source "Pinned" "file://$tmp/upstream" "$sha" "pinned" "verbatim-eol" \
        >"$tmp/prime.log" 2>&1 || rc=$?
    pinned="$FETCHCONTENT_CACHE_ROOT/pinned"
    check "$rc" "0" "priming a verbatim-eol cache succeeds"
    # The clone itself must write upstream bytes. Without this the repair path
    # would mask a clone that still converts: the files end up correct either
    # way, and only the absence of a repair distinguishes the two.
    grep -q "EOL conversion" "$tmp/prime.log" && r=repaired || r=clean
    check "$r" "clean" "the clone writes verbatim bytes with no repair needed"
    check "$(crlf_count "$pinned/LICENSE")" "0" "no CRLF is written into the pinned cache"
    check "$(sha256_of "$pinned/LICENSE")" "$pinned_license" \
        "the checked-out file hashes to upstream's own bytes"
    check "$(sha256_of "$pinned/build/three.module.js")" "$pinned_module" \
        "a nested runtime file hashes to upstream's own bytes"
    check "$(git -C "$pinned" config --local core.autocrlf)" "false" \
        "the cache carries its own pin for every later checkout"

    # A file that is CRLF upstream must keep its own bytes, and must not read as
    # damage — otherwise the repair path would rewrite what the pin protects.
    check "$(sha256_of "$pinned/crlf-upstream.txt")" "$pinned_crlf" \
        "a genuinely-CRLF upstream file keeps its own bytes"
    source_cache_has_converted_eol "$pinned" && r=yes || r=no
    check "$r" "no" "CRLF that came from upstream is not reported as conversion damage"

    # Seeding from a local clone is a different clone invocation; cover it too.
    ensure_shared_git_source "Pinned" "file://$tmp/upstream" "$sha" "pinned-seeded" "verbatim-eol" \
        >"$tmp/seed.log" 2>&1
    check "$(crlf_count "$FETCHCONTENT_CACHE_ROOT/pinned-seeded/LICENSE")" "0" \
        "a cache seeded from a local clone is verbatim too"
    grep -q "EOL conversion" "$tmp/seed.log" && r=repaired || r=clean
    check "$r" "clean" "the seeded clone writes verbatim bytes with no repair needed"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== verbatim-eol repairs a cache written before the pin existed"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    make_eol_upstream "$tmp/upstream"
    sha="$(git -C "$tmp/upstream" rev-parse HEAD)"
    pinned_license="$(git -C "$tmp/upstream" cat-file blob HEAD:LICENSE | sha256_stdin)"

    printf '[core]\n\tautocrlf = true\n' > "$tmp/gitconfig.windows"
    export GIT_CONFIG_GLOBAL="$tmp/gitconfig.windows"
    export FETCHCONTENT_CACHE_ROOT="$tmp/cache"
    mkdir -p "$FETCHCONTENT_CACHE_ROOT"

    # Exactly what a pre-fix run left behind on a persistent Windows runner.
    poisoned="$FETCHCONTENT_CACHE_ROOT/pinned"
    git clone -q --filter=blob:none "file://$tmp/upstream" "$poisoned" 2>/dev/null
    git -C "$poisoned" checkout -q --detach "$sha"
    # Age the checkout and let the index record that stat, which is the settled
    # state of any cache a previous CI run left behind. It matters: while a
    # file's timestamp is still within the index's own granularity git distrusts
    # the stat and compares content, which makes a repair that only works by
    # accident look correct here and fail on every real runner.
    find "$poisoned" -type f -not -path '*/.git/*' -exec touch -t 202001010000 {} +
    git -C "$poisoned" update-index --refresh >/dev/null 2>&1 || true
    check "$(crlf_count "$poisoned/LICENSE")" "2" \
        "the cache starts converted (test precondition)"
    source_cache_has_converted_eol "$poisoned" && r=yes || r=no
    check "$r" "yes" "the damage detector sees the conversion (test precondition)"

    # `checkout --detach` at the sha the cache is already on rewrites nothing, so
    # a clone-time-only fix would leave this damage in place forever.
    rc=0
    ensure_shared_git_source "Pinned" "file://$tmp/upstream" "$sha" "pinned" "verbatim-eol" \
        >/dev/null 2>&1 || rc=$?
    check "$rc" "0" "re-priming a poisoned cache succeeds"
    check "$(crlf_count "$poisoned/LICENSE")" "0" \
        "the poisoned cache is restored to upstream bytes"
    check "$(sha256_of "$poisoned/LICENSE")" "$pinned_license" \
        "the repaired file hashes to upstream's own bytes"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== only the digest-verified dependency opts in to a verbatim checkout"
(
    # The helper above is inert unless the one dependency whose files are
    # checked against pinned digests actually asks for it, and no unit test of
    # the helper can see that. Fails closed: a renamed or removed call site
    # produces no match and reports a miss rather than a pass.
    # Fold each invocation onto one line so a reformatted call site reads the
    # same way, then report the label of every cache that opted in.
    opted_in="$(awk '
        /^ *ensure_shared_git_source(_with_retry)? / {
            buf = $0
            while (buf ~ /\\$/) { sub(/\\$/, "", buf); getline nxt; buf = buf " " nxt }
            if (buf ~ /verbatim-eol/) {
                match(buf, /"[^"]+"/)
                print substr(buf, RSTART + 1, RLENGTH - 2)
            }
        }
    ' "$SETUP_SH")"
    check "$opted_in" "three.js" \
        "the three.js source cache — and only it — opts in to a verbatim checkout"

    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== the gpu-runtime primer: relative roots, line endings, unreadable status, odd names, renames"
(
    load_setup_lib
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    DRY_RUN=false
    up="$tmp/upstream"
    git init -q "$up"
    git -C "$up" config user.email t@t.t; git -C "$up" config user.name t
    mkdir -p "$up/gpu-runtime" "$up/cmake"
    printf 'project(x)\nline two\n' > "$up/gpu-runtime/CMakeLists.txt"
    printf 'project(vellum VERSION 1)\n' > "$up/CMakeLists.txt"
    printf '# platform\n' > "$up/cmake/VellumSkiaDawnPlatform.cmake"
    git -C "$up" add -A; git -C "$up" commit -qm pin
    pin="$(git -C "$up" rev-parse HEAD)"
    dir="$(fetchcontent_cache_dir_name vellum_gpu_runtime "$pin")"

    # A relative override is resolved before any path is derived from it.
    (
        cd "$tmp" || exit 1
        PULP_SHARED_FETCHCONTENT_SOURCE_DIR="rel-cache"
        FETCHCONTENT_CACHE_ROOT="$(fetchcontent_cache_root)"
        case "$FETCHCONTENT_CACHE_ROOT" in /*) echo abs ;; *) echo rel ;; esac > "$tmp/root-kind"
        prime_gpu_runtime_source "file://$up" "$pin" "$dir" >"$tmp/rel1.log" 2>&1; echo $? > "$tmp/rel1.rc"
        touch "$FETCHCONTENT_CACHE_ROOT/$dir/.keep"
        prime_gpu_runtime_source "file://$up" "$pin" "$dir" >"$tmp/rel2.log" 2>&1; echo $? > "$tmp/rel2.rc"
    )
    check "$(cat "$tmp/root-kind")" "abs" "a relative PULP_SHARED_FETCHCONTENT_SOURCE_DIR becomes absolute"
    check "$(cat "$tmp/rel1.rc")" "0" "priming under a relative override succeeds"
    check "$(test -e "$tmp/rel-cache/$dir/.keep" && echo kept || echo gone)" "kept" "a second priming under it reuses the entry"
    check "$(cat "$tmp/rel2.rc")" "0" "reuse under a relative override succeeds"

    FETCHCONTENT_CACHE_ROOT="$tmp/cache"
    # A user git configuration that converts line endings must not change the bytes.
    printf '[core]\n\tautocrlf = true\n\teol = crlf\n' > "$tmp/gitconfig-crlf"
    GIT_CONFIG_GLOBAL="$tmp/gitconfig-crlf" prime_gpu_runtime_source "file://$up" "$pin" "$dir" >"$tmp/crlf.log" 2>&1
    check "$?" "0" "priming succeeds under core.autocrlf=true"
    check "$(grep -c "$(printf '\r')" "$tmp/cache/$dir/gpu-runtime/CMakeLists.txt")" "0" "the checkout holds the LF bytes of the pinned blob"

    # An unreadable git status is not a clean one.
    e="$tmp/cache/$dir"
    mkdir -p "$tmp/shim"
    cat > "$tmp/shim/git" <<EOF
#!/bin/sh
for a in "\$@"; do [ "\$a" = status ] && exit 128; done
exec "$(command -v git)" "\$@"
EOF
    chmod +x "$tmp/shim/git"
    check "$(PATH="$tmp/shim:$PATH" gpu_runtime_source_is_pin "$e" "$pin" && echo accepted || echo refused)" "refused" \
        "an entry whose git status cannot be read is not reused"
    check "$(gpu_runtime_source_is_pin "$e" "$pin" && echo accepted || echo refused)" "accepted" "the same entry is accepted with a readable status"

    # Only the exact Finder name is noise; a name that merely ends in .DS_Store is an extra file.
    printf 'x' > "$e/gpu-runtime/.DS_Store"
    check "$(gpu_runtime_source_is_pin "$e" "$pin" && echo accepted || echo refused)" "accepted" "the Finder file .DS_Store is ignored"
    printf 'x' > "$e/gpu-runtime/evil.DS_Store"
    check "$(gpu_runtime_source_is_pin "$e" "$pin" && echo accepted || echo refused)" "refused" "a file named evil.DS_Store is not ignored"
    rm -f "$e/gpu-runtime/evil.DS_Store" "$e/gpu-runtime/.DS_Store"

    # A rename that fails stops the priming; the entry stays as it was and no
    # checkout is nested inside it or marked complete.
    printf 'stale\n' > "$e/gpu-runtime/extra.txt"
    rm -f "$tmp/shim/git"
    cat > "$tmp/shim/mv" <<EOF
#!/bin/sh
case "\$1" in "$e") exit 1 ;; esac
exec /bin/mv "\$@"
EOF
    chmod +x "$tmp/shim/mv"
    PATH="$tmp/shim:$PATH" prime_gpu_runtime_source "file://$up" "$pin" "$dir" >"$tmp/mv.log" 2>&1; rc=$?
    check "$([ "$rc" -ne 0 ] && echo failed || echo succeeded)" "failed" "a failed rename fails the priming"
    check "$(ls -d "$tmp/cache/$dir"/"$dir"* "$tmp/cache/$dir"/*.stage.* 2>/dev/null | wc -l | tr -d ' ')" "0" "no checkout is nested in the entry"
    check "$(ls -d "$tmp/cache"/*.stage.* "$tmp/cache"/*.old.* 2>/dev/null | wc -l | tr -d ' ')" "0" "no staging or aside directory is left"

    # PULP_RETRY_SLEEP is a nonnegative integer or the default.
    got=""
    for v in 0 7 07 abc "" -1 1.5 "1 2"; do got="$got [$(PULP_RETRY_SLEEP="$v" retry_sleep_seconds)]"; done
    check "$got" " [0] [7] [7] [5] [5] [5] [5] [5]" "a malformed retry delay falls back to 5"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== an audio-only setup does not prime the gpu-runtime source"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    if [ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ]; then
        run_setup() {  # <PULP_UI>
            HOME="$tmp/home" PULP_UI="$1" PULP_SHARED_FETCHCONTENT_SOURCE_DIR="$tmp/cache" \
                bash "$SETUP_SH" --deps-only --dry-run --non-interactive 2>&1
        }
        mkdir -p "$tmp/home"
        check "$(run_setup none | grep -c 'Vellum gpu-runtime source cache')" "0" \
            "PULP_UI=none never reaches the gpu-runtime priming"
        check "$([ "$(run_setup vellum | grep -c 'Vellum gpu-runtime source cache')" -ge 1 ] && echo primes || echo skips)" "primes" \
            "a Vellum UI setup primes it"
    else
        echo "  - skipped: the gpu-runtime priming is darwin-arm64-only"
    fi
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo "== vellum_lock_value refuses an ambiguous or unreadable pulp.lock"
(
    tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
    eval "$(sed -n '/^vellum_lock_value() {/,/^}/p' "$SETUP_SH")"
    REPO_ROOT="$tmp"
    printf '{"vellum": {"tag": "v1.0.0", "tag": "v2.0.0"}}' > "$tmp/pulp.lock"
    rc=0; vellum_lock_value tag >/dev/null 2>&1 || rc=$?
    check "$rc" "2" "a repeated key in pulp.lock exits 2 (not a missing key)"
    printf '{"vellum": {"tag": "v1.0.0"}}' > "$tmp/pulp.lock"
    check "$(vellum_lock_value tag)" "v1.0.0" "a valid lock still reads"
    rc=0; vellum_lock_value sdk url >/dev/null 2>&1 || rc=$?
    check "$rc" "1" "a missing key exits 1"
    printf '{"vellum": {"tag": "v1.0.0", "sdk": {"darwin-arm64": {"digest": "x"}}}}' > "$tmp/pulp.lock"
    rc=0; vellum_lock_value sdk darwin-arm64 >/dev/null 2>&1 || rc=$?
    check "$rc" "0" "a listed platform SDK entry is found"
    rc=0; vellum_lock_value sdk darwin-arm64 url >/dev/null 2>&1 || rc=$?
    check "$rc" "1" "a listed SDK entry without a url is distinguishable from an absent one"
    printf '{not json' > "$tmp/pulp.lock"
    rc=0; vellum_lock_value tag >/dev/null 2>&1 || rc=$?
    check "$rc" "2" "malformed pulp.lock exits 2"
    exit $((FAIL > 0))
) || FAIL=$((FAIL + 1))

echo
if [ "$FAIL" -gt 0 ]; then
    echo "FAILED ($FAIL failing group(s))"
    exit 1
fi
echo "All setup.sh source-cache tests passed."
