#!/usr/bin/env bash
#
# Confirm a test actually fails without the fix it claims to cover.
#
# A passing test proves nothing on its own — it may assert the same thing the
# code assumes, or never reach the code at all. The check is to break the fix,
# watch the test fail, put it back, and watch it pass. Done by hand that loop
# has a silent failure mode which has produced wrong conclusions in both
# directions:
#
#   The build does not pick up the edit. Restoring a file and rebuilding within
#   the same filesystem second leaves make comparing equal mtimes and deciding
#   the object is current, so the binary still holds the OLD code. Touching the
#   source does not reliably fix this — the touch lands in the same second. A
#   stale binary during the break step makes the control falsely PASS, which
#   reads as "my test does not cover this" and sends you off to rewrite a test
#   that was fine. A stale binary during the restore step reports a failure that
#   is not real.
#
# So this never trusts the timestamps. It deletes the object files for the
# edited source, and then VERIFIES the compiler actually rebuilt it by looking
# for the file in the build output. If the recompile is not observed, it stops
# and says so rather than reporting a result it cannot stand behind.
#
# Usage:
#   confirm_failure.sh --file <path> --break <sed/perl cmd> \
#                      --build-dir <dir> --target <cmake target> \
#                      --test <command> [--jobs N] [--object <basename>] \
#                      [--subject <binary>] [--keep-logs]
#
# --keep-logs keeps the per-phase test logs after a CONFIRMED run too.
#
# The purge touches only archives and libraries the build graph produces (read
# from `ninja -t targets all`), so a third-party library a project copies into
# its build directory at configure time survives. With another generator the
# graph cannot be listed and every archive and library is purged.
#
# --subject names the compiled binary the edit must reach when it is not the
# test's own executable: a CLI shell-out suite fingerprints as
# pulp-test-cli-shellout while the edited code is compiled into pulp-cpp.
# Without it the loop fingerprints the wrong file, never sees the edit land,
# and reports INCONCLUSIVE by construction - which reads as "the test does not
# cover this" when the truth is "the wrong file was fingerprinted". With
# --subject the test executable is left in place (it only drives the subject),
# so --target may name the subject's target alone, unless the driver links the
# edited source too: then the run stops INCONCLUSIVE and asks for a --target
# that rebuilds the driver as well. The link is read from the build graph, and
# the run is also INCONCLUSIVE when the graph cannot answer: no word of --test
# is a binary in the build dir (a script or ctest wrapping the driver), or a
# header is edited in a Makefile build, which records no header dependencies.
#
# A Catch2 test spec splits on commas, so a --test naming a test case whose
# name contains a comma matches nothing and the baseline comes back
# INCONCLUSIVE. Select such a case by a comma-free tag or a wildcard instead
# ("[my-tag]", "Name up to the comma*").
#
#   confirm_failure.sh --file <path> --break <sed/perl cmd> \
#                      --no-build --test <command>
#
# --no-build is the lane for a test whose subject is INTERPRETED — a Node
# `.test.mjs`, a Python test, a shell script. There is no object, archive, or
# executable between the edited source and the test, so the stale-artifact trap
# this script exists to defeat cannot arise: a fresh process re-reads the file
# at import. The compiled lane's binary fingerprint has no analogue there (the
# interpreter is the same bytes either way), so the evidence that the edit
# reached the test is the edited file's content hash changing, which is checked
# in both lanes. Without this lane every interpreted test in the tree is
# un-negative-controllable by the one instrument the repo mandates for it.
#
# A failing test proves nothing when the broken code never ran. In the compiled
# lane that is a break that does not compile; in the --python lane it is a break
# that no longer parses (SyntaxError, IndentationError) or no longer imports:
# the test then dies at import, which reads exactly like an assertion failure.
# So after the break, --python byte-compiles the edited .py in memory, and, when
# the unbroken module could be loaded standalone at baseline, loads the broken
# one the same way. Either failure is INCONCLUSIVE, never CONFIRMED. The load
# executes the module's top level once more, as the test itself would, in a
# child process with a time limit; a module that cannot be loaded standalone
# at baseline (relative imports, required environment) gets the parse check
# only, and the run says so.
#
# --no-build is mutually exclusive with --build-dir/--target/--jobs/--object:
# a caller must not be able to think a build happened when none did.
#
#   confirm_failure.sh --file <path.py> --break <sed/perl cmd> \
#                      --python --test "python3 tools/scripts/test_foo.py"
#
# --python is the --no-build lane for Python, which is NOT free of the stale
# artifact trap: importlib accepts a cached .pyc whose header matches the
# source's mtime (one-second granularity) and size, never its content. A
# length-preserving break restored within the same second therefore leaves the
# broken bytecode running against a clean tree. So every run in this mode first
# deletes __pycache__ under the edited file's directory and then runs with
# PYTHONDONTWRITEBYTECODE=1 and a fresh, empty PYTHONPYCACHEPREFIX, so no cached
# bytecode from before, or from the previous run, can be imported.
#
# --object names the source whose object file carries the edited file, for a
# source the compiler never sees directly. A JS prelude under core/view/js is
# embedded into web_compat_preludes_gen.cpp at build time, so there is no
# web-compat-foo.js.o to watch for and the recompile evidence must be
# `--object web_compat_preludes_gen.cpp` instead. With --subject, an --object
# that names an existing source path identifies that one source exactly; a bare
# name matches any object of that name, which can refuse a driver that compiles
# an unrelated source of the same name.
#
# The break command is run with the file path appended, e.g.
#   --break "perl -0pi -e 's/policy.priority/0/'"
#
# Exit codes:
#   0  CONFIRMED  — passed before, failed while broken, passes again after
#   1  NOT CONFIRMED — the test passed while the fix was broken; it does not
#      cover the change
#   2  INCONCLUSIVE — the loop could not be run honestly (dirty file, build
#      never picked up the edit, test already failing, restore failed)
#
# Each phase's test output (baseline, broken, restored) goes to its own log in
# a temp directory. A NOT CONFIRMED or INCONCLUSIVE verdict keeps the directory
# and prints the log of the phase that decided it with its tail, so a wrong
# verdict leaves its evidence. CONFIRMED removes it, unless --keep-logs is
# given, in which case it keeps it and prints its path.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
GOVERNED_BUILD="$SCRIPT_DIR/../ci/governed-build.sh"

FILE=""
BREAK_CMD=""
BUILD_DIR=""
TARGET=""
TEST_CMD=""
SUBJECT=""
JOBS=""
OBJECT=""
NO_BUILD=0
PYTHON_MODE=0
KEEP_LOGS=0

while [ $# -gt 0 ]; do
    case "$1" in
        --file)      FILE="$2"; shift 2 ;;
        --break)     BREAK_CMD="$2"; shift 2 ;;
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        --target)    TARGET="$2"; shift 2 ;;
        --subject)   SUBJECT="$2"; shift 2 ;;
        --test)      TEST_CMD="$2"; shift 2 ;;
        --jobs)      JOBS="$2"; shift 2 ;;
        --object)    OBJECT="$2"; shift 2 ;;
        --no-build)  NO_BUILD=1; shift ;;
        --python)    NO_BUILD=1; PYTHON_MODE=1; shift ;;
        --keep-logs) KEEP_LOGS=1; shift ;;
        -h|--help)   sed -n '3,40p' "$0"; exit 0 ;;
        *) echo "confirm-failure: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

missing=""
[ -n "$FILE" ]      || missing="$missing --file"
[ -n "$BREAK_CMD" ] || missing="$missing --break"
[ -n "$TEST_CMD" ]  || missing="$missing --test"
if [ "$NO_BUILD" -eq 0 ]; then
    [ -n "$BUILD_DIR" ] || missing="$missing --build-dir"
    [ -n "$TARGET" ]    || missing="$missing --target"
fi
if [ -n "$missing" ]; then
    echo "confirm-failure: required argument(s):$missing" >&2
    exit 2
fi

if [ "$NO_BUILD" -eq 1 ]; then
    conflict=""
    [ -z "$BUILD_DIR" ] || conflict="$conflict --build-dir"
    [ -z "$TARGET" ]    || conflict="$conflict --target"
    [ -z "$JOBS" ]      || conflict="$conflict --jobs"
    [ -z "$OBJECT" ]    || conflict="$conflict --object"
    if [ -n "$conflict" ]; then
        echo "confirm-failure: --no-build cannot be combined with:$conflict" >&2
        exit 2
    fi
fi

if [ -z "$JOBS" ]; then
    JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
fi

say() { printf 'confirm-failure: %s\n' "$1"; }

# Created by the first test run, so a run that stops before any test leaves
# nothing behind.
TEST_LOG_DIR=""
LAST_TEST_LOG=""

# Name the log of the phase that decided the verdict and show its tail.
show_test_log() {
    [ -n "$LAST_TEST_LOG" ] || return 0
    say "test output ($(basename "$LAST_TEST_LOG" .log)): $LAST_TEST_LOG"
    tail -n 20 "$LAST_TEST_LOG" | sed 's/^/    | /'
}
die_inconclusive() { say "INCONCLUSIVE — $1"; show_test_log; exit 2; }

[ -f "$FILE" ] || die_inconclusive "no such file: $FILE"

# Git runs in the file's own repository, never the caller's working directory:
# ctest starts a test in its build directory, which need not be inside the
# checkout, and git run there would find no repository (or a different one).
FILE_DIR="$(cd "$(dirname "$FILE")" && pwd -P)"
FILE="$FILE_DIR/$(basename "$FILE")"
fgit() { git -C "$FILE_DIR" "$@"; }

# Restoring through git is exact, where a hand-kept .bak can silently drift.
if ! fgit ls-files --error-unmatch "$FILE" >/dev/null 2>&1; then
    die_inconclusive "$FILE is not tracked by git, so it cannot be restored exactly"
fi
if ! fgit diff --quiet -- "$FILE"; then
    die_inconclusive "$FILE has uncommitted changes; commit or stash them so the
    restore is exact"
fi

BUILD_LOG="$(mktemp)"
# Pristine bytes of the clean file, for a restore that needs no git lock.
PRISTINE="$(mktemp)"
cp -p "$FILE" "$PRISTINE"

# Artifacts the first invalidate() removes are moved here instead of deleted.
# They were built from the committed source, which is what the tree holds again
# after the restore, so any the final --target build did not recreate go back
# where they were on exit. Without this a header run deleted every object and
# archive in the build dir and rebuilt only --target's closure, leaving the rest
# of the tree to rebuild on the next build with nothing saying so.
STASH=""
[ "$NO_BUILD" -eq 1 ] || STASH="$BUILD_DIR/.confirm-failure-stash.$$"
STASHED=0

put_back_stash() {
    [ -n "$STASH" ] && [ -d "$STASH" ] || return 0
    local counts
    counts="$(python3 - "$STASH" "$BUILD_DIR" <<'PY'
import os, sys
stash, build = sys.argv[1], sys.argv[2]
restored = rebuilt = 0
for root, _, files in os.walk(stash):
    for name in files:
        src = os.path.join(root, name)
        dst = os.path.join(build, os.path.relpath(src, stash))
        if os.path.lexists(dst):
            rebuilt += 1
            continue
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        os.rename(src, dst)
        restored += 1
print(restored, rebuilt)
PY
)" || { say "could not put the removed artifacts back; they are under $STASH"; return 1; }
    rm -rf "$STASH"
    set -- $counts
    say "build dir: $2 removed artifact(s) rebuilt by --target, $1 outside it put back as they were"
}

REBUILDABLE_LIST=""
trap 'rm -f "$BUILD_LOG" "$PRISTINE" "$REBUILDABLE_LIST"; put_back_stash' EXIT

# Delete the objects built from this source so the rebuild cannot be skipped on
# a timestamp comparison. Header-only edits have no object of their own, so the
# recompile is verified by observing that SOMETHING was rebuilt.
BASE="$(basename "$FILE")"
IS_HEADER=0
case "$BASE" in *.h|*.hpp|*.hh|*.hxx|*.inc) IS_HEADER=1 ;; esac

# The object to delete and to watch for in the build log. Normally that is the
# edited file's own object; --object redirects it when the edited source is
# embedded into a generated translation unit and has no object of its own.
OBJ_BASE="$(basename "${OBJECT:-$BASE}")"

# The binary the test runs. Verifying an OBJECT recompiled is not enough: the
# archive can relink while the executable's link is skipped, because make
# compares the archive's mtime against the executable's and they can land in the
# same second. That leaves the test running old code with a fresh object beside
# it — the same stale-artifact trap this script exists to catch, one level up.
TEST_BINARY="$(printf '%s' "$TEST_CMD" | awk '{print $1}')"
# What must change when the edit lands: the subject when the test drives
# another binary, otherwise the test executable itself.
FINGERPRINTED="${SUBJECT:-$TEST_BINARY}"

# Without --subject the build lane deletes $TEST_BINARY to force a relink, so it
# must be the compiled test, not a driver script that runs one: a script there
# was deleted, and every later run of it failed before the edit as "the test
# already fails". A token that is not a file (a command found on PATH, or a
# binary not built yet) deletes nothing and is left alone.
is_compiled_binary() {
    local magic
    magic="$(od -An -tx1 -N4 "$1" 2>/dev/null | tr -d ' \n')"
    case "$magic" in
        7f454c46) return 0 ;;                                      # ELF
        feedface|feedfacf|cefaedfe|cffaedfe|cafebabe|bebafeca) return 0 ;; # Mach-O, universal
        4d5a*) return 0 ;;                                         # PE (Windows)
        *) return 1 ;;
    esac
}
# Checked here, and again in invalidate() right before the delete, because a
# driver the build generates (./build/run.sh) only exists after a build.
refuse_driver_script() {
    [ "$NO_BUILD" -eq 0 ] && [ -z "$SUBJECT" ] && [ -f "$TEST_BINARY" ] || return 0
    is_compiled_binary "$TEST_BINARY" && return 0
    echo "confirm-failure: --test starts with '$TEST_BINARY', which is not a compiled binary (Mach-O, ELF or PE)." >&2
    echo "  Without --subject this script deletes that file to force a relink." >&2
    echo "  When --test runs a driver script, name the compiled binary it runs: --subject <binary>." >&2
    # Refused after a break (a driver the build generated): put the source back.
    if [ -n "${PRISTINE:-}" ] && [ -f "$PRISTINE" ] && ! cmp -s "$PRISTINE" "$FILE"; then
        cp -p "$PRISTINE" "$FILE"
    fi
    exit 2
}
refuse_driver_script

binary_fingerprint() {
    # An interpreted test runs through a shared interpreter whose bytes never
    # change, so fingerprinting it would compare a constant against itself and
    # report "the edit did not reach the test" for every honest run. The edited
    # file's own content hash is the evidence in that lane, and it is checked
    # for both lanes at the break step.
    [ "$NO_BUILD" -eq 1 ] && { echo "source-is-the-artifact"; return; }
    [ -f "$FINGERPRINTED" ] || { echo "absent"; return; }
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$FINGERPRINTED" | awk '{print $1}'
    else
        cksum "$FINGERPRINTED" | awk '{print $1 $2}'
    fi
}

# Push the edited file's mtime a few seconds into the future.
#
# This is the whole reason the hand-run loop is unreliable. macOS ships GNU make
# 3.81, which compares mtimes at ONE-SECOND granularity, and a build rebuilds a
# source only when it is strictly NEWER than its object. An edit landing in the
# same second as the previous build therefore looks current: make prints "Built
# target" and compiles nothing, and the test runs the old code. Deleting objects
# does not save you — the target-level check short-circuits before the missing
# object is ever noticed. `touch` to NOW does not save you either, for exactly
# the same reason.
bump_mtime() {
    local stamp
    stamp="$(date -v+5S '+%Y%m%d%H%M.%S' 2>/dev/null ||
             date -d '+5 seconds' '+%Y%m%d%H%M.%S' 2>/dev/null || true)"
    if [ -n "$stamp" ]; then
        touch -t "$stamp" "$FILE" 2>/dev/null || touch "$FILE"
    else
        touch "$FILE"
    fi
}

# Remove every artifact between the edited source and the test binary.
#
# Bumping the source's mtime is necessary but NOT sufficient: it forces the
# object to recompile, and then the fresh object ties its archive's mtime, and
# the archive ties the executable's, so the cascade stalls one level up and the
# test runs old code with a fresh object sitting beside it. Nothing survives a
# comparison that has no artifact to compare against, so the archives and the
# binary go too.
#
# The first pass moves the pristine artifacts to $STASH rather than deleting
# them, and the exit trap puts back whichever ones the --target build did not
# recreate, so the rest of the build dir ends as it began.
invalidate() {
    [ "$NO_BUILD" -eq 1 ] && return 0
    # With --subject the edit lands in the subject, and the test executable is
    # only the driver that runs it. --target may build the subject alone, so a
    # deleted driver would never come back; leave it and invalidate the
    # subject instead.
    if [ -n "$SUBJECT" ]; then
        rm -f "$SUBJECT" 2>/dev/null || true
    else
        refuse_driver_script
        rm -f "$TEST_BINARY" 2>/dev/null || true
    fi
    local objects="${OBJ_BASE}.o"
    # A header's dependents are unknown here, so every object goes.
    [ "$IS_HEADER" -eq 1 ] && objects='*.o'
    if [ "$STASHED" -eq 0 ]; then
        # First pass: these were built from the committed source; keep them.
        STASHED=1
        record_rebuildable_outputs
        purge_artifacts stash "$objects"
        return 0
    fi
    purge_artifacts delete "$objects"
}

# The archives, libraries and objects the build graph produces, one build-dir
# relative path per line, so the purge touches only what a rebuild can recreate.
# A downstream project can copy third-party libraries into its build directory
# at configure time (FreeType, libpng); no build rule makes them, so purging
# one leaves the baseline build with nothing to recreate it from and the whole
# verdict INCONCLUSIVE. Ninja can list its outputs; for another generator the
# list is unknown and every archive and library is purged, as before.
record_rebuildable_outputs() {
    [ -f "$BUILD_DIR/build.ninja" ] && command -v ninja >/dev/null 2>&1 || return 0
    local list
    list="$(mktemp "${TMPDIR:-/tmp}/confirm-failure-outputs.XXXXXX")" || return 0
    if ( cd "$BUILD_DIR" && ninja -t targets all 2>/dev/null ) | sed 's/: .*$//' > "$list" &&
        [ -s "$list" ]; then
        REBUILDABLE_LIST="$list"
    else
        rm -f "$list"
    fi
}

# Stash (first pass) or delete (second pass) the artifacts between the edited
# source and the test binary. An archive or library the build graph does not
# produce stays where it is.
purge_artifacts() {
    local mode="$1" objects="$2"
    find "$BUILD_DIR" -path "$STASH" -prune -o \
        \( -name '*.a' -o -name '*.dylib' -o -name '*.so' -o -name "$objects" \) \
        -type f -print0 2>/dev/null |
        python3 -c '
import os, sys
mode, build, stash, listing = sys.argv[1:5]
known = None
if listing:
    with open(listing) as f:
        known = {line.strip() for line in f if line.strip()}
kept = 0
for p in filter(None, sys.stdin.buffer.read().split(b"\0")):
    p = p.decode()
    rel = os.path.relpath(p, build)
    if known is not None and rel.endswith((".a", ".dylib", ".so")) and rel not in known:
        kept += 1
        continue
    if mode == "stash":
        dst = os.path.join(stash, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        os.rename(p, dst)
    else:
        try:
            os.remove(p)
        except OSError:
            pass
if kept and mode == "stash":
    print(f"confirm-failure: left {kept} archive/library file(s) in place that the build graph does not produce", file=sys.stderr)
' "$mode" "$BUILD_DIR" "$STASH" "$REBUILDABLE_LIST" || true
}

# Build, and require evidence that the edited file was actually compiled. This
# is the check the hand-run loop does not have.
build_and_verify_recompile() {
    local phase="$1"
    if [ "$NO_BUILD" -eq 1 ]; then
        if [ "$PYTHON_MODE" -eq 1 ]; then
            say "$phase: no build step -- __pycache__ purged and bytecode caching bypassed, so the test re-reads $BASE"
        else
            say "$phase: no build step -- the test re-reads $BASE from disk"
        fi
        return 0
    fi
    if ! PULP_BUILD_JOBS="$JOBS" bash "$GOVERNED_BUILD" \
        cmake --build "$BUILD_DIR" --target "$TARGET" > "$BUILD_LOG" 2>&1; then
        if grep -qE '\berror:' "$BUILD_LOG"; then
            # A break that does not compile proves nothing about the test: the
            # binary it would run was never built. The caller treats it as
            # INCONCLUSIVE.
            say "$phase: the edit does not compile"
            return 1
        fi
        say "$phase: build failed for a reason other than the edit"
        sed -n '$p' "$BUILD_LOG" >&2
        return 2
    fi
    # Echo the compile line that was matched. The verdict already depends on
    # it, but a reader of the transcript cannot see a grep that happened inside
    # a temp file this script deletes -- and "Built target" is not evidence, so
    # the line itself has to reach the log.
    local evidence=""
    if [ "$IS_HEADER" -eq 1 ]; then
        evidence="$(grep -m1 -E 'Building [A-Z]+ object' "$BUILD_LOG")"
    else
        evidence="$(grep -m1 -F "${OBJ_BASE}.o" "$BUILD_LOG")"
    fi
    if [ -n "$evidence" ]; then
        say "$phase: recompiled -- ${evidence#"${evidence%%[![:space:]]*}"}"
        return 0
    fi
    say "$phase: the build did NOT recompile $OBJ_BASE"
    say "  The binary still holds the old code, so any result now is meaningless."
    say "  This is the stale-object trap: an edit landing in the same filesystem"
    say "  second as the previous build leaves the object looking current."
    return 2
}

# Remove every bytecode cache under the edited file's directory.
purge_pycache() {
    find "$(dirname "$FILE")" -type d -name __pycache__ -prune \
        -exec rm -rf {} + 2>/dev/null || true
}

# Parse the edited file without writing bytecode. Prints the error on failure.
python_parses() {
    python3 -I - "$FILE" <<'PY'
import sys
path = sys.argv[1]
try:
    with open(path, "rb") as stream:
        compile(stream.read(), path, "exec", dont_inherit=True)
except (SyntaxError, ValueError) as exc:
    print(f"{type(exc).__name__}: {exc}")
    sys.exit(1)
PY
}

# Load the edited file standalone in a child process with a time limit.
# Exit 0 loaded, 1 raised while loading (the error is printed), 3 timed out.
python_loads() {
    python3 -I - "$FILE" <<'PY'
import os, signal, subprocess, sys
path = os.path.abspath(sys.argv[1])
probe = r"""
import importlib.util, os, sys
path = sys.argv[1]
sys.path.insert(0, os.path.dirname(path))
name = "_confirm_failure_probe_" + os.path.splitext(os.path.basename(path))[0]
spec = importlib.util.spec_from_file_location(name, path)
module = importlib.util.module_from_spec(spec)
sys.modules[name] = module
spec.loader.exec_module(module)
"""
env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
timeout = float(os.environ.get("CONFIRM_FAILURE_PYTHON_LOAD_TIMEOUT", "60"))
process = subprocess.Popen(
    [sys.executable, "-c", probe, path], cwd=os.path.dirname(path), env=env,
    stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    text=True, start_new_session=True)
try:
    stdout, stderr = process.communicate(timeout=timeout)
except subprocess.TimeoutExpired:
    # The module may have spawned descendants. Kill the whole process group,
    # then reap the probe so a timed-out import cannot leak into later phases.
    try:
        os.killpg(process.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    process.communicate()
    print(f"timed out after {timeout:g} seconds")
    sys.exit(3)
result = subprocess.CompletedProcess(process.args, process.returncode, stdout, stderr)
if result.returncode != 0:
    lines = (result.stderr or result.stdout).strip().splitlines()
    print(lines[-1] if lines else f"exit {result.returncode}")
    sys.exit(1)
PY
}

run_test() {
    [ -n "$TEST_LOG_DIR" ] ||
        TEST_LOG_DIR="$(mktemp -d "${TMPDIR:-/tmp}/confirm-failure.XXXXXX")"
    LAST_TEST_LOG="$TEST_LOG_DIR/$1.log"
    if [ "$PYTHON_MODE" -eq 1 ]; then
        purge_pycache
        local prefix rc
        prefix="$(mktemp -d)"
        ( export PYTHONDONTWRITEBYTECODE=1 PYTHONPYCACHEPREFIX="$prefix"
          eval "$TEST_CMD" ) > "$LAST_TEST_LOG" 2>&1
        rc=$?
        rm -rf "$prefix"
        return "$rc"
    fi
    ( eval "$TEST_CMD" ) > "$LAST_TEST_LOG" 2>&1
}

restore() {
    # Copy the pristine bytes back rather than "git checkout", which takes
    # .git/index.lock and fails while any other git process holds it; the
    # git diff below (no lock needed) proves the result matches the index.
    cp -p "$PRISTINE" "$FILE" || return 1
    fgit diff --quiet -- "$FILE" || return 1
    [ "$PYTHON_MODE" -eq 0 ] || purge_pycache
    bump_mtime
    invalidate
}

# ── 1. Positive control: green before we touch anything ──────────────────────
say "checking the test passes before the edit"
invalidate
build_and_verify_recompile "baseline" || die_inconclusive "could not build a clean baseline"
if ! run_test baseline; then
    die_inconclusive "the test already fails before any edit; fix that first"
fi
PYTHON_SOURCE=0
LOAD_PROBE=0
if [ "$PYTHON_MODE" -eq 1 ] && [ "${FILE##*.}" = "py" ]; then
    PYTHON_SOURCE=1
    if python_loads >/dev/null 2>&1; then
        LOAD_PROBE=1
    else
        say "baseline: $BASE does not load standalone, so the broken module gets the parse check only"
    fi
fi
BASELINE_BINARY="$(binary_fingerprint)"
if [ "$BASELINE_BINARY" = "absent" ]; then
    [ -z "$SUBJECT" ] ||
        die_inconclusive "cannot find the subject binary '$SUBJECT' to fingerprint"
    die_inconclusive "cannot find the test binary '$TEST_BINARY' to fingerprint -
    if the test shells out to another compiled binary, name it with
    --subject <path> (e.g. build/tools/cli/pulp-cpp); if it is a script, use
    --no-build"
fi

# With --subject the driver is left in place, so it must not carry the edited
# code itself: --target rebuilds the subject only, and a driver that also links
# the edited object (or includes the edited header) would run the stale copy
# and could pass with the fix broken (a false NOT CONFIRMED).
#
# confirm_failure_driver_link.py answers that from the build's own graph, not
# from symbol names, and documents the graph rules and the CMake layout they
# rely on. It treats every word of --test that is a file under --build-dir as a
# driver; a --test with no such word (a script, ctest), a driver no object is
# linked into, a header edit in a Makefile build, and any build dir whose graph
# cannot be read are INCONCLUSIVE. Exit status: 0 a driver carries the edited
# code, 1 none does ("rebuilt-by-target" when --target rebuilds the one that
# does), 2 the graph cannot answer. Any other status is treated as 2.
driver_link_status() {
    [ -n "$SUBJECT" ] && [ "$NO_BUILD" -eq 0 ] || return 1
    python3 "$SCRIPT_DIR/confirm_failure_driver_link.py" \
        --build-dir "$BUILD_DIR" --file "$FILE" --obj-name "${OBJ_BASE}.o" \
        --object "$OBJECT" --test "$TEST_CMD" --target "$TARGET" \
        --subject "$SUBJECT" --stash "$STASH" --header "$IS_HEADER"
}
DRIVER_LINK="$(driver_link_status)"
DRIVER_LINK_STATUS=$?
case "$DRIVER_LINK_STATUS" in
    0) die_inconclusive "the test driver also carries $BASE (through
    $DRIVER_LINK), and with --subject the driver is not rebuilt, so it would
    run the unbroken copy. Pass a --target that builds the driver as well as
    the subject (the driver's own target usually does)" ;;
    1) [ "$DRIVER_LINK" != "rebuilt-by-target" ] ||
           say "the test driver carries $BASE, and --target '$TARGET' rebuilds it too" ;;
    *) die_inconclusive "cannot tell whether the test driver carries $BASE:
    ${DRIVER_LINK:-the check exited $DRIVER_LINK_STATUS}. A driver that does
    would run the unbroken copy, so no verdict is possible without that answer" ;;
esac

# ── 2. Break the fix ─────────────────────────────────────────────────────────
say "breaking the fix in $FILE"
BEFORE_HASH="$(fgit hash-object "$FILE")"
if ! eval "$BREAK_CMD \"$FILE\""; then
    restore
    die_inconclusive "the break command failed to run"
fi
if [ "$(fgit hash-object "$FILE")" = "$BEFORE_HASH" ]; then
    restore
    die_inconclusive "the break command changed nothing — check the pattern matches"
fi

bump_mtime
invalidate
build_and_verify_recompile "broken"
BUILD_STATUS=$?
if [ "$BUILD_STATUS" -eq 2 ]; then
    restore
    exit 2
fi

BREAK_UNRUNNABLE=""
if [ "$BUILD_STATUS" -eq 0 ] && [ "$PYTHON_SOURCE" -eq 1 ]; then
    if ! PARSE_ERROR="$(python_parses 2>&1)"; then
        BREAK_UNRUNNABLE="no longer parses ($PARSE_ERROR)"
    elif [ "$LOAD_PROBE" -eq 1 ]; then
        LOAD_ERROR="$(python_loads 2>&1)"
        LOAD_STATUS=$?
        [ "$LOAD_STATUS" -eq 0 ] || BREAK_UNRUNNABLE="no longer imports ($LOAD_ERROR)"
    fi
    if [ -n "$BREAK_UNRUNNABLE" ]; then
        say "broken: $BASE $BREAK_UNRUNNABLE"
        BUILD_STATUS=1
    fi
fi

BROKEN_PASSES=0
BROKEN_TEST_LOG=""
if [ "$BUILD_STATUS" -eq 0 ]; then
    # The binary must differ from the one the baseline ran. If it does not, the
    # edit never reached what the test executes and any verdict here would be
    # about the old code.
    if [ "$NO_BUILD" -eq 0 ] &&
       [ "$(binary_fingerprint)" = "$BASELINE_BINARY" ]; then
        restore
        die_inconclusive "'$FINGERPRINTED' is unchanged after breaking $BASE - the
    edit did not reach what the test runs, so no verdict is possible. If the
    test drives a different compiled binary, name it with --subject <path>"
    fi
    if run_test broken; then BROKEN_PASSES=1; fi
    BROKEN_TEST_LOG="$LAST_TEST_LOG"
fi

# ── 3. Put it back and prove we are green again ──────────────────────────────
say "restoring $FILE"
restore || die_inconclusive "could not restore $FILE — the tree is left dirty"
build_and_verify_recompile "restored" || die_inconclusive "could not rebuild after restoring"
if ! run_test restored; then
    die_inconclusive "the test does not pass after restoring; the tree may be inconsistent"
fi

# ── 4. Verdict ───────────────────────────────────────────────────────────────
if [ -n "$BREAK_UNRUNNABLE" ]; then
    die_inconclusive "the broken $BASE $BREAK_UNRUNNABLE, so a failing test would
    only show that it could not load the module, not that it checks the fix.
    Write a --break that still parses and imports (change a value or a branch)"
fi
if [ "$BUILD_STATUS" -eq 1 ]; then
    die_inconclusive "the break does not compile, so the test never ran against
    broken code. Write a --break that still builds (change a value or a branch,
    not a signature)"
fi
if [ "$BROKEN_PASSES" -eq 1 ]; then
    say "NOT CONFIRMED — the test passed with the fix broken."
    say "  It does not cover this change. Common causes: the assertion restates"
    say "  what the code assumes, the broken path is never reached by the inputs"
    say "  under test, or a guard skips the check when the thing it needs is absent."
    LAST_TEST_LOG="$BROKEN_TEST_LOG"
    show_test_log
    exit 1
fi

say "CONFIRMED — the test passes with the fix and fails without it."
if [ "$KEEP_LOGS" -eq 1 ]; then
    say "test output: $TEST_LOG_DIR"
else
    rm -rf "$TEST_LOG_DIR"
fi
exit 0
