#!/usr/bin/env bash
# Self-tests for format_changed.sh.
#
# Each case builds a throwaway git repo and a FAKE clang-format that marks the
# line ranges it was asked to format, so the assertions are about the wrapper's
# plumbing — which files it picks, which `--lines=` ranges it derives from the
# hunks, and that untouched lines are never handed to the formatter — and never
# about which real clang-format this machine happens to have.
#
#   tools/scripts/test_format_changed.sh
#
# Runs under bash 3.2 (macOS default) — no mapfile, no associative arrays.

set -uo pipefail

SCRIPT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/format_changed.sh"
[ -x "$SCRIPT" ] || { echo "not executable: $SCRIPT" >&2; exit 1; }

pass=0
fail=0

# A clang-format stand-in. Prefixes every line inside the requested
# `--lines=a:b` ranges (all lines when none are given) with `F:`, honours -i,
# logs its argv, and reports the version FAKE_MAJOR (default 21).
make_fake() {
    local dir="$1"
    mkdir -p "$dir"
    cat > "$dir/clang-format" <<'EOF'
#!/usr/bin/env bash
log="${FAKE_LOG:-/dev/null}"
echo "$@" >> "$log"
if [ "${1:-}" = "--version" ]; then
    echo "clang-format version ${FAKE_MAJOR:-21}.0.0 (fake)"
    exit 0
fi
inplace=0; ranges=""; file=""
for a in "$@"; do
    case "$a" in
        -i) inplace=1 ;;
        --lines=*) ranges="$ranges ${a#--lines=}" ;;
        --style=*|--sort-includes=*|--assume-filename=*) ;;
        *) file="$a" ;;
    esac
done
out="$(awk -v R="$ranges" '
    BEGIN { n = split(R, parts, " "); for (i = 1; i <= n; i++) { split(parts[i], ab, ":"); lo[i] = ab[1]; hi[i] = ab[2] } }
    {
        hit = (n == 0)
        for (i = 1; i <= n; i++) if (NR >= lo[i] && NR <= hi[i]) hit = 1
        if (hit && $0 !~ /^F:/) print "F:" $0; else print
    }' "${file:--}"; printf x)"
# The x keeps the command substitution from stripping trailing blank lines:
# a formatter that leaves a file alone must hand it back byte-for-byte.
out="${out%x}"
if [ "$inplace" -eq 1 ]; then printf '%s' "$out" > "$file"; else printf '%s' "$out"; fi
EOF
    chmod +x "$dir/clang-format"
}

# Build a repo on branch `work` whose `main` holds a 5-line C++ file plus
# `.clang-format`. Echoes the repo path.
make_repo() {
    local d
    d="$(mktemp -d)"
    git -C "$d" init -q -b main
    git -C "$d" config user.email t@example.com
    git -C "$d" config user.name test
    echo "BasedOnStyle: LLVM" > "$d/.clang-format"
    mkdir -p "$d/core" "$d/external/vendor"
    printf 'line1\nline2\nline3\nline4\nline5\n' > "$d/core/a.cpp"
    printf 'v1\nv2\n' > "$d/external/vendor/v.cpp"
    echo "seed" > "$d/README.md"
    git -C "$d" add .clang-format core external README.md >/dev/null
    git -C "$d" commit -qm seed
    git -C "$d" checkout -q -b work
    echo "$d"
}

# A PATH containing exactly the tools format_changed.sh shells out to, and
# provably NOT clang-format. `PATH=/usr/bin:/bin` is an ASSUMPTION about the
# host, not a construction: /usr/bin/clang-format is absent on macOS and present
# (v18) on Ubuntu, so the "no binary" cases below silently stopped testing
# absence on Linux while staying green on the macOS gate. Build the directory
# instead, then prove it is clang-format-free before asserting anything about
# what happens when none is found.
make_sandbox_path() {
    local dir="$1" t src
    mkdir -p "$dir"
    for t in cat diff git grep head printf sed sort; do
        src="$(command -v "$t" 2>/dev/null)" || continue
        [ -n "$src" ] && ln -sf "$src" "$dir/$t"
    done
    echo "$dir"
}

# The control for every "no clang-format" assertion. If this fails, the cases
# below are measuring a host that HAS a binary, and their verdicts mean nothing.
expect_sandbox_is_bare() { # <name> <sandbox-bin-dir>
    local found
    found="$(PATH="$2" command -v clang-format 2>/dev/null || true)"
    if [ -z "$found" ]; then
        ok "$1"
    else
        bad "$1" "sandbox PATH still resolves clang-format at $found — the absence was never created"
    fi
}

# run <repo> <fake-dir> [args...]  → stdout+stderr in $out, exit in $rc
run() {
    local repo="$1" fake="$2"; shift 2
    out="$(cd "$repo" && PATH=/usr/bin:/bin FAKE_LOG="$repo/fake.log" PULP_CLANG_FORMAT="$fake/clang-format" \
        PULP_CLANG_FORMAT_CANDIDATES="" /bin/bash "$SCRIPT" --base main "$@" 2>&1)"
    rc=$?
}

ok()   { printf '  ok    %s\n' "$1"; pass=$((pass + 1)); }
bad()  { printf '  FAIL  %s\n        %s\n' "$1" "$2"; printf '%s\n' "${out:-}" | sed 's/^/        | /'; fail=$((fail + 1)); }

expect_rc() { # <name> <want>
    if [ "$rc" -eq "$2" ]; then ok "$1"; else bad "$1" "expected exit $2, got $rc"; fi
}
expect_out() { # <name> <needle>
    if grep -Fq -- "$2" <<<"$out"; then ok "$1"; else bad "$1" "output missing: $2"; fi
}
expect_no_out() { # <name> <needle>
    if grep -Fq -- "$2" <<<"$out"; then bad "$1" "output must not contain: $2"; else ok "$1"; fi
}

echo "format_changed.sh self-tests"

# ── no binary anywhere → exit 3 with install guidance ───────────────────────
repo="$(make_repo)"
# An explicit --binary/PULP_CLANG_FORMAT that does not exist. resolve_binary
# short-circuits on it, so this never reaches the PATH lookup — deterministic on
# every host, and the case the next block cannot cover.
out="$(cd "$repo" && PATH=/usr/bin:/bin PULP_CLANG_FORMAT="$repo/missing-clang-format" PULP_CLANG_FORMAT_CANDIDATES="" \
    /bin/bash "$SCRIPT" --base main 2>&1)"; rc=$?
expect_rc "explicit missing binary → exit 3" 3

# Nothing named clang-format anywhere on PATH, which is the branch the case above
# short-circuits past. The control proves the sandbox really is bare first.
sandbox="$(make_sandbox_path "$repo/sandbox-bin")"
expect_sandbox_is_bare "no-clang-format control: the sandbox PATH really has none" "$sandbox"
out="$(cd "$repo" && PATH="$sandbox" PULP_CLANG_FORMAT="" PULP_CLANG_FORMAT_CANDIDATES="" \
    /bin/bash "$SCRIPT" --base main 2>&1)"; rc=$?
expect_rc "no clang-format → exit 3" 3
expect_out "no clang-format → names the pinned major" "pinned major 21"
expect_out "no clang-format → labelled INFRASTRUCTURE, not a formatting verdict" "INFRASTRUCTURE: no clang-format found"
rm -rf "$repo"

# ── nothing changed → exit 0, nothing invoked ───────────────────────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
run "$repo" "$fake" --check
expect_rc "clean tree → exit 0" 0
expect_out "clean tree → says nothing to format" "nothing to format"
rm -rf "$repo"

# ── one changed line: only that line is judged (the whole point) ────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'line1\nline2\nCHANGED\nline4\nline5\n' > "$repo/core/a.cpp"
run "$repo" "$fake" --check
expect_rc "--check with a dirty changed line → exit 1" 1
expect_out "--check diff covers the changed line" "+F:CHANGED"
expect_no_out "--check diff never touches an untouched line" "+F:line1"
if grep -q -- '--lines=3:3' "$repo/fake.log"; then ok "hunk → --lines=3:3"; else bad "hunk → --lines=3:3" "log: $(cat "$repo/fake.log")"; fi
run "$repo" "$fake"
expect_rc "rewrite → exit 0" 0
if [ "$(cat "$repo/core/a.cpp")" = "$(printf 'line1\nline2\nF:CHANGED\nline4\nline5')" ]; then
    ok "rewrite formats the changed line and leaves the other four byte-identical"
else
    bad "rewrite formats the changed line and leaves the other four byte-identical" "$(cat "$repo/core/a.cpp")"
fi
rm -rf "$repo"

# ── a multi-line hunk maps to an inclusive range ────────────────────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'line1\nA\nB\nC\nline5\n' > "$repo/core/a.cpp"
run "$repo" "$fake" --check
if grep -q -- '--lines=2:4' "$repo/fake.log"; then ok "3-line hunk → --lines=2:4"; else bad "3-line hunk → --lines=2:4" "log: $(cat "$repo/fake.log")"; fi
expect_no_out "3-line hunk leaves line5 alone" "+F:line5"
rm -rf "$repo"

# ── two hunks in one file → two ranges, both in one invocation ──────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'X\nline2\nline3\nline4\nY\n' > "$repo/core/a.cpp"
run "$repo" "$fake" --check
if grep -q -- '--lines=1:1 --lines=5:5' "$repo/fake.log"; then ok "two hunks → two --lines on one call"; else bad "two hunks → two --lines on one call" "log: $(cat "$repo/fake.log")"; fi
expect_no_out "two hunks leave the middle alone" "+F:line3"
rm -rf "$repo"

# ── commits since base count, not only the working tree ────────────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'line1\nline2\nline3\nline4\nCOMMITTED\n' > "$repo/core/a.cpp"
git -C "$repo" commit -qam "touch line 5"
run "$repo" "$fake" --check
expect_rc "committed-since-base change → still judged" 1
if grep -q -- '--lines=5:5' "$repo/fake.log"; then ok "committed hunk → --lines=5:5"; else bad "committed hunk → --lines=5:5" "log: $(cat "$repo/fake.log")"; fi
rm -rf "$repo"

# ── a moved file is judged on its edits, not reformatted whole ──────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
mkdir -p "$repo/core/moved"
git -C "$repo" mv core/a.cpp core/moved/a.cpp
printf 'line1\nline2\nline3\nEDITED\nline5\n' > "$repo/core/moved/a.cpp"
git -C "$repo" commit -qam "move a.cpp and edit line 4"
run "$repo" "$fake" --check
expect_rc "moved file with one edited line → exit 1" 1
if grep -q -- '--lines=4:4' "$repo/fake.log"; then ok "moved file → --lines=4:4"; else bad "moved file → --lines=4:4" "log: $(cat "$repo/fake.log")"; fi
expect_no_out "moved file leaves untouched lines alone" "+F:line1"
rm -rf "$repo"

# ── an untracked new file is formatted whole ────────────────────────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'n1\nn2\n' > "$repo/core/new.cpp"
run "$repo" "$fake" --check
expect_rc "new file → judged" 1
expect_out "new file → whole file formatted (last line)" "+F:n2"
if grep -q -- '--lines=' "$repo/fake.log"; then bad "new file → no --lines" "log: $(cat "$repo/fake.log")"; else ok "new file → no --lines"; fi
rm -rf "$repo"

# ── vendored and non-C++ changes are ignored ────────────────────────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'v1\nVCHANGED\n' > "$repo/external/vendor/v.cpp"
echo "doc change" >> "$repo/README.md"
printf 'p1\n' > "$repo/core/notes.py"
run "$repo" "$fake" --check
expect_rc "external/ + .md + .py changes → nothing to format" 0
expect_out "external/ + .md + .py changes → says so" "nothing to format"
rm -rf "$repo"

# ── generated SVG sources are excluded from diff-scoped formatting ───────────
# Their base64 payloads are emitted by the checked-in generator; formatting the
# changed literal would make the source drift from reproducible generator
# output. Keep the exclusion covered for the extracted view/audio location.
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
mkdir -p "$repo/core/view/audio/src"
printf 'const char* payload = "changed";\n' > "$repo/core/view/audio/src/example_svg.cpp"
run "$repo" "$fake" --check
expect_rc "generated SVG source → exit 0" 0
expect_out "generated SVG source → nothing to format" "nothing to format"
if grep -Fq -- "example_svg.cpp" "$repo/fake.log"; then
    bad "generated SVG source → formatter not invoked" "log: $(cat "$repo/fake.log")"
else
    ok "generated SVG source → formatter not invoked"
fi
rm -rf "$repo"

# The MSVC compatibility source keeps the exact bytes pinned by Vellum.
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
mkdir -p "$repo/tools/cmake"
mirror="$repo/tools/cmake/windows_std_exceptions.cpp"
neighbor="$repo/tools/cmake/other.cpp"
printf 'int mirror;\n' > "$mirror"
printf 'int other;\n' > "$neighbor"
run "$repo" "$fake" --check
expect_rc "neighboring C++ source still fails the format check" 1
expect_out "neighboring source appears in the diff" "+F:int other;"
expect_no_out "mirrored source stays out of the format diff" "+F:int mirror;"
run "$repo" "$fake"
expect_rc "rewrite beside the mirrored source succeeds" 0
if cmp -s "$mirror" <(printf 'int mirror;\n') && cmp -s "$neighbor" <(printf 'F:int other;\n'); then
    ok "rewrite preserves the mirrored bytes and formats the neighboring source"
else
    bad "rewrite preserves the mirrored bytes and formats the neighboring source" "unexpected file contents"
fi
rm -rf "$repo"

# ── another major: refused under --check, allowed for a local rewrite ───────
# A binary of the wrong major reflows differently, so under --check its answer
# would not be about .clang-format as pinned. That is the "measurement that
# succeeds without measuring" shape, so --check must refuse rather than emit a
# verdict. A rewrite still runs: the warning is visible and the author owns it.
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'line1\nline2\nCHANGED\nline4\nline5\n' > "$repo/core/a.cpp"
out="$(cd "$repo" && PATH=/usr/bin:/bin FAKE_MAJOR=19 FAKE_LOG="$repo/fake.log" PULP_CLANG_FORMAT="$fake/clang-format" \
    PULP_CLANG_FORMAT_CANDIDATES="" /bin/bash "$SCRIPT" --base main --check 2>&1)"; rc=$?
expect_rc "clang-format 19 under --check → exit 3, not a verdict" 3
expect_out "clang-format 19 under --check → labelled INFRASTRUCTURE" "INFRASTRUCTURE"
expect_out "clang-format 19 under --check → names the pinned major" "not the pinned major 21"
expect_no_out "clang-format 19 under --check → emits no formatting diff" "+F:"
rm -rf "$repo"

# The same binary must NOT block a local rewrite — only the verdict path.
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'line1\nline2\nCHANGED\nline4\nline5\n' > "$repo/core/a.cpp"
out="$(cd "$repo" && PATH=/usr/bin:/bin FAKE_MAJOR=19 FAKE_LOG="$repo/fake.log" PULP_CLANG_FORMAT="$fake/clang-format" \
    PULP_CLANG_FORMAT_CANDIDATES="" /bin/bash "$SCRIPT" --base main 2>&1)"; rc=$?
expect_rc "clang-format 19 rewriting → still runs (exit 0)" 0
expect_out "clang-format 19 rewriting → warns about the pinned major" "not the pinned major 21"
if grep -Fq "F:CHANGED" "$repo/core/a.cpp"; then
    ok "clang-format 19 rewriting → the changed line was actually formatted"
else
    bad "clang-format 19 rewriting → the changed line was actually formatted" "core/a.cpp was not rewritten"
fi
rm -rf "$repo"

# ── an unwritable report is INFRASTRUCTURE, never a clean verdict ───────────
# Every tally is a `grep -c` over one report file, so an unreadable report and a
# clean tree produce identical counts. Without a sentinel the tool reports
# "clean" for a scan it never ran — a missing TMPDIR and a full disk both land
# here. This is the exact shape the wrapper exists to prevent elsewhere.
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'line1\nline2\nCHANGED\nline4\nline5\n' > "$repo/core/a.cpp"
out="$(cd "$repo" && TMPDIR=/tmp/pulp-no-such-dir-$$/ PATH=/usr/bin:/bin FAKE_LOG="$repo/fake.log" \
    PULP_CLANG_FORMAT="$fake/clang-format" PULP_CLANG_FORMAT_CANDIDATES="" \
    /bin/bash "$SCRIPT" --base main --check 2>&1)"; rc=$?
expect_rc "unwritable report → exit 2, not a verdict" 2
expect_out "unwritable report → labelled INFRASTRUCTURE" "INFRASTRUCTURE"
expect_no_out "unwritable report → never claims the tree is clean" "clean on touched lines"
rm -rf "$repo"

# ── a formatter that dies under --check is INFRASTRUCTURE, not "misformatted" ─
# Piping the formatter straight into diff hides its exit status behind diff's,
# so a dead formatter reads as "every line of your file is wrong".
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
cat > "$fake/clang-format" <<'EOF'
#!/usr/bin/env bash
[ "${1:-}" = "--version" ] && { echo "clang-format version 21.0.0 (fake)"; exit 0; }
echo "boom" >&2; exit 1
EOF
chmod +x "$fake/clang-format"
printf 'line1\nline2\nCHANGED\nline4\nline5\n' > "$repo/core/a.cpp"
out="$(cd "$repo" && PATH=/usr/bin:/bin PULP_CLANG_FORMAT="$fake/clang-format" \
    PULP_CLANG_FORMAT_CANDIDATES="" /bin/bash "$SCRIPT" --base main --check 2>&1)"; rc=$?
expect_rc "formatter dies under --check → exit 2, not exit 1" 2
expect_out "formatter dies under --check → reported as a failure, not a diff" "clang-format failed"
expect_no_out "formatter dies under --check → emits no formatting verdict" "need formatting"
rm -rf "$repo"

# ── a touched file that ends in a blank line ────────────────────────────────
# Already formatted (the fake leaves `F:` lines alone), so --check must be
# clean. Reading the formatter's output through `$(...)` strips the trailing
# blank line and reported every such file dirty, while the rewrite mode left
# it as is: a verdict the fix could never clear.
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
git -C "$repo" checkout -q main
printf 'line1\nline2\nline3\nline4\nline5\n\n' > "$repo/core/a.cpp"
git -C "$repo" commit -qam "trailing blank line"
git -C "$repo" branch -qf work main
git -C "$repo" checkout -q work
printf 'line1\nline2\nF:CHANGED\nline4\nline5\n\n' > "$repo/core/a.cpp"
run "$repo" "$fake" --check
expect_rc "trailing blank line, touched lines already formatted → --check clean" 0
expect_no_out "trailing blank line → no spurious end-of-file hunk" "need formatting"
rm -rf "$repo"

# ── include sorting stays off for an edited file, on for a new one ─────────
# clang-format sorts a whole include block even under --lines, so one added
# #include would rewrite lines nobody touched. The fake logs its argv.
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'line1\nline2\nCHANGED\nline4\nline5\n' > "$repo/core/a.cpp"
printf 'n1\n' > "$repo/core/new.cpp"
run "$repo" "$fake" --check
if grep -E -- 'core/a\.cpp' "$repo/fake.log" | grep -q -- '--sort-includes=false'; then
    ok "edited file → formatter called with --sort-includes=false"
else
    bad "edited file → formatter called with --sort-includes=false" "$(cat "$repo/fake.log")"
fi
if grep -E -- 'core/new\.cpp' "$repo/fake.log" | grep -q -- '--sort-includes=false'; then
    bad "new file → include sorting left on" "$(cat "$repo/fake.log")"
else
    ok "new file → include sorting left on"
fi
rm -rf "$repo"

# ── a change under an access specifier starts the range at the specifier ────
# clang-format indents the first declaration under `private:` relative to where
# the specifier sits. Left outside --lines, a column-0 specifier re-indents the
# whole member block to 2 spaces, which the whole-file run never does.
# add_class_fixture <repo> <relative-path>: commit a class on main whose
# `private:` sits at column 0, as most of the tree's classes do, then return to
# `work`.
add_class_fixture() {
    git -C "$1" checkout -q main
    mkdir -p "$(dirname "$1/$2")"
    printf 'class Widget {\n  public:\n    void paint();\n\nprivate:\n    // Cached extent.\n    int width_ = 0;\n    int height_ = 0;\n    bool dirty_ = false;\n};\n' > "$1/$2"
    git -C "$1" add "$2" && git -C "$1" commit -qm "class fixture"
    git -C "$1" branch -qf work main
    git -C "$1" checkout -q work
}

repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
add_class_fixture "$repo" core/w.hpp
# Line 7 is the first declaration under `private:` (line 5), past a comment.
sed -i.bak 's/int width_ = 0;/int width_ = 1;/' "$repo/core/w.hpp" && rm -f "$repo/core/w.hpp.bak"
run "$repo" "$fake" --check
if grep -q -- '--lines=5:7' "$repo/fake.log"; then
    ok "first member under private: → range starts at the specifier (5:7)"
else
    bad "first member under private: → range starts at the specifier (5:7)" "log: $(cat "$repo/fake.log")"
fi
git -C "$repo" checkout -q -- core/w.hpp
# Line 8 is not the first declaration, so the specifier does not govern it.
sed -i.bak 's/int height_ = 0;/int height_ = 1;/' "$repo/core/w.hpp" && rm -f "$repo/core/w.hpp.bak"
run "$repo" "$fake" --check
if grep -q -- '--lines=8:8' "$repo/fake.log"; then
    ok "a later member keeps its own range (8:8)"
else
    bad "a later member keeps its own range (8:8)" "log: $(cat "$repo/fake.log")"
fi
rm -rf "$repo"

# The same change through the pinned real clang-format, against the repo's own
# .clang-format: the touched block must come out exactly as a whole-file format
# leaves it. Skipped, loudly and uncounted, without a clang-format 21.
real_cf=""
for c in "${PULP_CLANG_FORMAT:-}" "$(command -v clang-format 2>/dev/null || true)" \
    /opt/homebrew/opt/llvm@21/bin/clang-format /usr/lib/llvm-21/bin/clang-format; do
    [ -n "$c" ] && [ -x "$c" ] || continue
    "$c" --version 2>/dev/null | grep -q 'clang-format version 21\.' || continue
    real_cf="$c"; break
done
if [ -z "$real_cf" ]; then
    echo "  SKIP  real clang-format 21 matches whole-file formatting under private: (no clang-format 21 found)"
else
    repo="$(make_repo)"
    # The repo's own .clang-format on main, so the verdict is about the pinned
    # config; add_class_fixture then rebases `work` onto it.
    git -C "$repo" checkout -q main
    cp "$(dirname "$SCRIPT")/../../.clang-format" "$repo/.clang-format"
    git -C "$repo" commit -qam "repo config"
    add_class_fixture "$repo" core/w.hpp
    sed -i.bak 's/int width_ = 0;/int width_ = 1;/' "$repo/core/w.hpp" && rm -f "$repo/core/w.hpp.bak"
    whole="$("$real_cf" --style=file "$repo/core/w.hpp" 2>/dev/null; printf x)"; whole="${whole%x}"
    out="$(cd "$repo" && PATH=/usr/bin:/bin PULP_CLANG_FORMAT="$real_cf" PULP_CLANG_FORMAT_CANDIDATES="" \
        /bin/bash "$SCRIPT" --base main 2>&1)"; rc=$?
    expect_rc "real clang-format 21 rewrite under private: → exit 0" 0
    # Compare from the specifier down; the whole-file run also re-indents the
    # untouched `public:` above, which the wrapper rightly leaves alone.
    got_block="$(sed -n '5,$p' "$repo/core/w.hpp")"
    want_block="$(printf '%s' "$whole" | sed -n '5,$p')"
    if [ "$got_block" = "$want_block" ]; then
        ok "real clang-format 21: block under private: matches whole-file formatting"
    else
        bad "real clang-format 21: block under private: matches whole-file formatting" \
            "got: $(printf '%s' "$got_block" | tr '\n' '|') want: $(printf '%s' "$want_block" | tr '\n' '|')"
    fi
    rm -rf "$repo"
fi

# ── --rev judges the pushed commit, not the working tree ────────────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'line1\nline2\nCHANGED\nline4\nline5\n' > "$repo/core/a.cpp"
git -C "$repo" commit -qam "a misformatted change"
# Fixed on disk, not committed: the push still sends the misformatted line.
printf 'line1\nline2\nF:CHANGED\nline4\nline5\n' > "$repo/core/a.cpp"
run "$repo" "$fake" --check --rev HEAD
expect_rc "--rev: a misformatted commit fails though the working tree is clean" 1
expect_out "--rev: the diff names the committed line" "+F:CHANGED"
run "$repo" "$fake" --check
expect_rc "control: the working-tree read passes it" 0
# And an uncommitted mess does not fail a clean commit.
git -C "$repo" commit -qam "fix it"
printf 'line1\nline2\nCHANGED\nline4\nline5\nUNCOMMITTED\n' > "$repo/core/a.cpp"
run "$repo" "$fake" --check --rev HEAD
expect_rc "--rev: uncommitted edits do not fail a clean commit" 0
run "$repo" "$fake" --rev HEAD
expect_rc "--rev without --check is refused (it never rewrites)" 2
rm -rf "$repo"

# ── path restriction ────────────────────────────────────────────────────────
repo="$(make_repo)"; fake="$repo/fake"; make_fake "$fake"
printf 'line1\nline2\nCHANGED\nline4\nline5\n' > "$repo/core/a.cpp"
printf 'o1\n' > "$repo/core/other.cpp"
run "$repo" "$fake" --check -- core/other.cpp
expect_no_out "path restriction → a.cpp not judged" "+F:CHANGED"
expect_out "path restriction → other.cpp judged" "+F:o1"
rm -rf "$repo"

echo
echo "passed=$pass failed=$fail"
[ "$fail" -eq 0 ]
