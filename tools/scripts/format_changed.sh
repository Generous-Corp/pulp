#!/usr/bin/env bash
# Diff-scoped clang-format: format (or check) ONLY the lines you changed.
#
# The committed tree does not round-trip under `.clang-format` — 85% of files
# (3,743 of 4,415 as of 2026-09-14) reflow under every clang-format 19/21
# binary, because the config was authored without ever being applied. A
# whole-file `clang-format -i` on a file you touched therefore rewrites
# hundreds of lines nobody asked you to change, and nothing in CI runs
# clang-format at all, so there is no gate to tell you which side is right.
#
# This wrapper is the honest middle: it reads the hunks that differ from a
# base ref (committed since the base AND uncommitted, plus untracked new
# files) and passes them to clang-format as `--lines=` ranges, so untouched
# lines are never judged and never rewritten. New files are formatted whole.
#
#   tools/scripts/format_changed.sh                 # rewrite changed lines vs origin/main
#   tools/scripts/format_changed.sh --check         # print the diff, exit 1 if any
#   tools/scripts/format_changed.sh --base HEAD~1   # different base
#   tools/scripts/format_changed.sh -- core/x.cpp   # restrict to paths
#
# Binary resolution, first hit wins: --binary, $PULP_CLANG_FORMAT, `clang-format`
# on PATH, then the toolchains that ship one on a Mac (Homebrew llvm@21, the
# selected Xcode toolchain, CommandLineTools) and /usr/lib/llvm-21 on Linux.
# The pinned major is 21: every macOS toolchain in 2026 ships LLVM 21, and the
# three local 21.x binaries were measured byte-identical over the whole tree
# (clang-format 19 differed on 2 of 4,415 files). Another major reflows
# differently, so its answer is not about .clang-format as pinned: --check
# refuses it as infrastructure, while a local rewrite warns and proceeds
# because the author sees the warning and owns the result.
#
# Exit: 0 clean / rewritten · 1 --check found changes · 2 usage or repo error ·
#       3 no usable clang-format (absent, or the wrong major under --check).
#       Only 1 is a formatting verdict; 2 and 3 are infrastructure and say so on
#       stderr, so a gate can never report a tooling gap as "your code is
#       misformatted".
#
# Runs under bash 3.2 (macOS default) — no mapfile, no associative arrays.

set -uo pipefail

PULP_CLANG_FORMAT_MAJOR="${PULP_CLANG_FORMAT_MAJOR:-21}"

check=0
base=""
binary="${PULP_CLANG_FORMAT:-}"
# --rev: judge that commit's blobs, not the working tree (the pre-push hook
# passes the pushed commit). Untracked and uncommitted edits are ignored.
rev=""
paths=""

usage() {
    sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --check) check=1 ;;
        --base) shift; [ $# -gt 0 ] || { echo "format_changed: --base needs a ref" >&2; exit 2; }; base="$1" ;;
        --base=*) base="${1#--base=}" ;;
        --binary) shift; [ $# -gt 0 ] || { echo "format_changed: --binary needs a path" >&2; exit 2; }; binary="$1" ;;
        --binary=*) binary="${1#--binary=}" ;;
        --rev) shift; [ $# -gt 0 ] || { echo "format_changed: --rev needs a commit" >&2; exit 2; }; rev="$1" ;;
        --rev=*) rev="${1#--rev=}" ;;
        -h|--help) usage; exit 0 ;;
        --) shift; paths="$*"; break ;;
        -*) echo "format_changed: unknown flag: $1" >&2; usage >&2; exit 2 ;;
        *) paths="$paths $1" ;;
    esac
    shift
done

root="$(git rev-parse --show-toplevel 2>/dev/null)" || {
    echo "format_changed: not inside a git repository" >&2
    exit 2
}
cd "$root" || exit 2
[ -f .clang-format ] || {
    echo "format_changed: no .clang-format at $root" >&2
    exit 2
}

# ── Resolve the binary ──────────────────────────────────────────────────────
# PULP_CLANG_FORMAT_CANDIDATES (colon-separated dirs) overrides the built-in
# fallback list; set it empty to disable fallbacks (the self-test does).
resolve_binary() {
    if [ -n "$binary" ]; then
        [ -x "$binary" ] && { echo "$binary"; return 0; }
        echo "format_changed: clang-format not executable: $binary" >&2
        return 1
    fi
    if command -v clang-format >/dev/null 2>&1; then
        command -v clang-format
        return 0
    fi
    local dirs d
    if [ "${PULP_CLANG_FORMAT_CANDIDATES+set}" = set ]; then
        dirs="$PULP_CLANG_FORMAT_CANDIDATES"
    else
        dirs="/opt/homebrew/opt/llvm@${PULP_CLANG_FORMAT_MAJOR}/bin:/opt/homebrew/opt/llvm/bin"
        if command -v xcode-select >/dev/null 2>&1; then
            d="$(xcode-select -p 2>/dev/null || true)"
            [ -n "$d" ] && dirs="$dirs:$d/Toolchains/XcodeDefault.xctoolchain/usr/bin:$d/usr/bin"
        fi
        dirs="$dirs:/Library/Developer/CommandLineTools/usr/bin"
        dirs="$dirs:/usr/lib/llvm-${PULP_CLANG_FORMAT_MAJOR}/bin:/usr/local/opt/llvm@${PULP_CLANG_FORMAT_MAJOR}/bin"
    fi
    local IFS=:
    for d in $dirs; do
        [ -n "$d" ] && [ -x "$d/clang-format" ] && { echo "$d/clang-format"; return 0; }
    done
    return 1
}

bin="$(resolve_binary)" || {
    cat >&2 <<EOF
format_changed: INFRASTRUCTURE: no clang-format found — this is NOT a formatting verdict.
  Nothing about the touched lines was judged.
  Install one (pinned major ${PULP_CLANG_FORMAT_MAJOR}):
    macOS:  brew install llvm@${PULP_CLANG_FORMAT_MAJOR}   (or: xcode-select --install)
    Linux:  apt install clang-format-${PULP_CLANG_FORMAT_MAJOR}
  or point PULP_CLANG_FORMAT / --binary at one.
EOF
    exit 3
}

version_line="$("$bin" --version 2>/dev/null | head -1)"
major="$(printf '%s\n' "$version_line" | sed -n 's/.*clang-format version \([0-9][0-9]*\)\..*/\1/p')"
# A binary of the wrong major formats differently from the pinned one, so in
# --check it would emit a verdict that is not about the pinned config at all.
# Refuse there (INFRASTRUCTURE, never a formatting verdict); keep rewriting
# locally, where the warning is visible and the author owns the result.
if [ -z "$major" ] || [ "$major" != "$PULP_CLANG_FORMAT_MAJOR" ]; then
    if [ -z "$major" ]; then
        detail="could not parse a version from: $bin ($version_line)"
    else
        detail="$bin is clang-format $major, not the pinned major ${PULP_CLANG_FORMAT_MAJOR}"
    fi
    if [ "$check" -eq 1 ]; then
        cat >&2 <<EOF
format_changed: INFRASTRUCTURE: $detail — this is NOT a formatting verdict.
  Nothing about the touched lines was judged: another major reflows differently,
  so its answer would not be about .clang-format as pinned.
  Install the pinned major ${PULP_CLANG_FORMAT_MAJOR}:
    macOS:  brew install llvm@${PULP_CLANG_FORMAT_MAJOR}   (or: xcode-select --install)
    Linux:  apt install clang-format-${PULP_CLANG_FORMAT_MAJOR}
    any:    pip install clang-format==${PULP_CLANG_FORMAT_MAJOR}.1.8
  or point PULP_CLANG_FORMAT / --binary at one.
EOF
        exit 3
    fi
    echo "format_changed: WARNING: $detail (output may differ on a few files)" >&2
fi
echo "format_changed: using $bin ($version_line)" >&2

# ── Pick the base ───────────────────────────────────────────────────────────
if [ -z "$base" ]; then
    if git rev-parse --verify -q origin/main >/dev/null; then
        base=origin/main
    else
        base=HEAD
    fi
fi
git rev-parse --verify -q "$base^{commit}" >/dev/null || {
    echo "format_changed: unknown base ref: $base" >&2
    exit 2
}
# Compare against the merge base, not the base tip. `git diff <base>` on a
# branch that is merely BEHIND main reports main's own commits as "your
# changes", so the tool then reformats lines the branch never touched.
if [ -n "$rev" ]; then
    [ "$check" -eq 1 ] || { echo "format_changed: --rev reads a commit; it only checks (--check)" >&2; exit 2; }
    git rev-parse --verify -q "$rev^{commit}" >/dev/null || {
        echo "format_changed: unknown commit: $rev" >&2
        exit 2
    }
fi
base_mb="$(git merge-base "$base" "${rev:-HEAD}" 2>/dev/null)" || base_mb=""
[ -n "$base_mb" ] || base_mb="$base"
echo "format_changed: base $base (merge-base ${base_mb%%
*})" >&2

# ── Collect candidate files ─────────────────────────────────────────────────
is_source() {
    case "$1" in
        *.cpp|*.hpp|*.h|*.mm|*.cc|*.cxx) ;;
        *) return 1 ;;
    esac
    # Faithful-vector SVG payloads are generated from base64 chunks. Their
    # compact wrapping is part of the generator's reproducible output; asking
    # clang-format to reflow those literals would make regeneration drift.
    case "$1" in
        core/view/src/*_svg.cpp|core/view/*/src/*_svg.cpp) return 1 ;;
    esac
    # test_vellum_closure.py pins this copy to Vellum's source bytes.
    case "$1" in
        tools/cmake/windows_std_exceptions.cpp) return 1 ;;
    esac
    case "/$1" in
        /external/*|*/external/*|*/build/*|*/_deps/*|*/generated/*) return 1 ;;
    esac
    return 0
}

# shellcheck disable=SC2086  # $paths is a deliberate word list
if [ -n "$rev" ]; then
    changed="$(git diff --name-only --diff-filter=ACMR "$base_mb" "$rev" -- $paths | sort -u)"
    untracked=""
else
    changed="$( { git diff --name-only --diff-filter=ACMR "$base_mb" -- $paths; git ls-files --others --exclude-standard -- $paths; } | sort -u )"
    untracked="$(git ls-files --others --exclude-standard -- $paths)"
fi

is_untracked() {
    printf '%s\n' "$untracked" | grep -Fxq -- "$1"
}

# A moved file is an edited file, not a new one: its hunks are the lines that
# differ from its source path at the base, so a `git mv` with a one-line fix-up
# is judged on that one line rather than reformatted whole.
# shellcheck disable=SC2086  # $paths is a deliberate word list
if [ -n "$rev" ]; then
    renames="$(git diff --name-status --find-renames --diff-filter=R "$base_mb" "$rev" -- $paths)"
else
    renames="$(git diff --name-status --find-renames --diff-filter=R "$base_mb" -- $paths)"
fi

renamed_from() {
    printf '%s\n' "$renames" | awk -F '\t' -v f="$1" '$3 == f { print $2; exit }'
}

# The line a hunk starting at $2 in file $1 must be formatted from. clang-format
# indents the first declaration under an access specifier relative to where that
# specifier actually sits, not where the config would put it. So when the
# specifier is outside --lines, a column-0 `private:` (AccessModifierOffset -2
# wants it at 2) re-indents that declaration and every member after it to 2
# spaces, lines outside the range included, while a whole-file format leaves
# them at 4. Walking up over blank and comment lines to a governing specifier
# and starting the range there formats the block the way the whole-file run
# does; the price is that the specifier line itself is judged too.
anchor_start() {
    awk -v s="$2" '
        NR < s { line[NR] = $0 }
        NR >= s { exit }
        END {
            i = s - 1
            while (i > 0 && (line[i] ~ /^[ \t]*$/ || line[i] ~ /^[ \t]*(\/\/|\/\*|\*)/)) i--
            if (i > 0 && line[i] ~ /^[ \t]*(public|protected|private)([ \t]+(Q_SLOTS|slots))?[ \t]*:[ \t]*(\/\/.*)?$/)
                print i
            else
                print s
        }' "$1"
}

# Lines of `--lines=a:b` for the hunks of $1 that differ from base; $2 is the
# file holding the content those hunks number (the blob under --rev).
hunk_ranges() {
    content="${2:-$1}"
    # Name the source path too, or the pathspec hides it and the rename reads
    # as a whole new file.
    origin="$(renamed_from "$1")"
    if [ -n "$rev" ]; then
        git diff -U0 --find-renames "$base_mb" "$rev" -- ${origin:+"$origin"} "$1"
    else
        git diff -U0 --find-renames "$base_mb" -- ${origin:+"$origin"} "$1"
    fi | sed -n 's/^@@ -[0-9][0-9,]* +\([0-9][0-9,]*\) @@.*/\1/p' | while IFS= read -r range; do
        start="${range%%,*}"
        if [ "$range" = "$start" ]; then
            count=1
        else
            count="${range#*,}"
        fi
        [ "$count" -gt 0 ] || continue
        end=$((start + count - 1))
        start="$(anchor_start "$content" "$start")"
        printf -- '--lines=%s:%s\n' "$start" "$end"
    done
}

dirty=0
touched=0
report="${TMPDIR:-/tmp}/format_changed.$$"
: > "$report" 2>/dev/null || {
    echo "format_changed: INFRASTRUCTURE: cannot create the scan report at $report — this is NOT a formatting verdict." >&2
    exit 2
}
printf 'SCANNED\n' > "$report"

{ printf '%s\n' "$changed" | while IFS= read -r f; do
    [ -n "$f" ] || continue
    is_source "$f" || continue
    src="$f"
    if [ -n "$rev" ]; then
        # The pushed blob, in a scratch file; clang-format still reads the
        # repository's .clang-format through --assume-filename.
        src="$report.blob"
        git show "$rev:$f" > "$src" 2>/dev/null || { echo "FAILED $f"; echo "TOUCHED $f"; continue; }
    else
        [ -f "$f" ] || continue
    fi
    if is_untracked "$f" || { ! git cat-file -e "$base_mb:$f" 2>/dev/null \
            && [ -z "$(renamed_from "$f")" ]; }; then
        ranges=""
    else
        ranges="$(hunk_ranges "$f" "$src")"
        [ -n "$ranges" ] || continue
        # Include sorting ignores --lines: one new #include re-sorts its whole
        # block, rewriting (and, in --check, blaming) lines nobody touched. An
        # edited file keeps its include order; a new file is sorted whole.
        ranges="$ranges
--sort-includes=false"
    fi
    # shellcheck disable=SC2086  # ranges are one --lines= per word
    if [ "$check" -eq 1 ]; then
        # Run the formatter on its own first. Piping it straight into diff hides
        # its exit status behind diff's, so a formatter that died would be
        # reported as "every line of your file is misformatted" — an
        # infrastructure failure wearing a formatting verdict's clothes.
        # The trailing x survives the command substitution, which would
        # otherwise strip the file's trailing blank lines and report every file
        # that ends in one as dirty, a verdict the rewrite mode never clears.
        if [ -n "$rev" ]; then
            formatted="$("$bin" --style=file --assume-filename="$f" $ranges < "$src" 2>/dev/null && printf x)"
        else
            formatted="$("$bin" --style=file $ranges "$f" 2>/dev/null && printf x)"
        fi || {
            echo "FAILED $f"
            echo "TOUCHED $f"
            continue
        }
        formatted="${formatted%x}"
        if ! printf '%s' "$formatted" | diff -u --label "a/$f" --label "b/$f" "$src" - ; then
            echo "DIRTY $f"
        fi
        echo "TOUCHED $f"
    else
        "$bin" --style=file -i $ranges "$f" || echo "FAILED $f"
        echo "TOUCHED $f"
    fi
done; } >> "$report" 2>&1

# An unreadable report and a clean tree produce identical tallies — every
# `grep -c` returns 0 — so without this the tool reports "clean" for a scan it
# never performed. A missing TMPDIR or a full disk both land here. The sentinel
# is written unconditionally before the loop, so its ABSENCE proves the report
# is untrustworthy rather than empty.
if [ ! -s "$report" ] || ! grep -q '^SCANNED$' "$report"; then
    echo "format_changed: INFRASTRUCTURE: the scan report at $report is missing or truncated — this is NOT a formatting verdict." >&2
    echo "  Nothing about the touched lines was judged. Check that TMPDIR exists and the volume is not full." >&2
    rm -f "$report"
    exit 2
fi

# The loop ran in a subshell (pipe), so tally from its report rather than from
# variables it could not hand back.
touched=$(grep -c '^TOUCHED ' "$report")
dirty=$(grep -c '^DIRTY ' "$report")
failed=$(grep -c '^FAILED ' "$report")
grep -v -E '^(SCANNED|TOUCHED|DIRTY|FAILED)' "$report"
rm -f "$report" "$report.blob"

if [ "$touched" -eq 0 ]; then
    echo "format_changed: no changed C++ lines vs $base — nothing to format." >&2
    exit 0
fi
if [ "$failed" -gt 0 ]; then
    echo "format_changed: clang-format failed on $failed file(s)" >&2
    exit 2
fi
if [ "$check" -eq 1 ]; then
    if [ "$dirty" -gt 0 ]; then
        echo "format_changed: $dirty of $touched changed file(s) need formatting on the lines you touched. Run tools/scripts/format_changed.sh to fix." >&2
        exit 1
    fi
    echo "format_changed: $touched changed file(s) clean on touched lines." >&2
    exit 0
fi
echo "format_changed: formatted changed lines in $touched file(s)." >&2
# A per-file formatter failure already exited 2 above, so reaching here means
# every touched file was rewritten.
exit 0
