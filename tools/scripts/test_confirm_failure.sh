#!/usr/bin/env bash
#
# Exercise confirm_failure.sh against a real, tiny CMake project.
#
# A gate script that is never executed is not a gate, so these build and run
# genuine binaries rather than asserting on the script's text. Each case sets up
# a throwaway git repo so the script's git-based restore is the real one.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
UNDER_TEST="$SCRIPT_DIR/confirm_failure.sh"
# confirm_failure.sh runs this for every --subject check.
DRIVER_LINK_HELPER="$SCRIPT_DIR/confirm_failure_driver_link.py"
[ -f "$DRIVER_LINK_HELPER" ] || { echo "missing $DRIVER_LINK_HELPER" >&2; exit 1; }

FAILURES=0
check() {
    local what="$1" expected="$2" actual="$3"
    if [ "$expected" = "$actual" ]; then
        printf '  ok   %s\n' "$what"
    else
        printf '  FAIL %s (expected %s, got %s)\n' "$what" "$expected" "$actual"
        FAILURES=$((FAILURES + 1))
    fi
}

# A project whose test either does or does not depend on the value it checks.
make_project() {
    local root="$1" meaningful="$2"
    mkdir -p "$root"
    cat > "$root/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(confirm_failure_fixture CXX)
set(CMAKE_CXX_STANDARD 17)
add_library(fixture_lib value.cpp)
add_executable(fixture_test test.cpp)
target_link_libraries(fixture_test PRIVATE fixture_lib)
EOF
    cat > "$root/value.hpp" <<'EOF'
int answer();
EOF
    cat > "$root/value.cpp" <<'EOF'
#include "value.hpp"
int answer() { return 42; }
EOF
    if [ "$meaningful" = "meaningful" ]; then
        cat > "$root/test.cpp" <<'EOF'
#include "value.hpp"
int main() { return answer() == 42 ? 0 : 1; }
EOF
    else
        # Passes no matter what answer() returns — the shape of a test that
        # cannot fail, which is exactly what this script exists to expose.
        cat > "$root/test.cpp" <<'EOF'
#include "value.hpp"
int main() { (void)answer(); return 0; }
EOF
    fi
    ( cd "$root" \
      && git init -q . \
      && git config user.email t@example.com \
      && git config user.name test \
      && git add -A \
      && git commit -qm fixture ) >/dev/null 2>&1
    cmake -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1
}

run_under_test() {
    local root="$1"
    ( cd "$root" && "$UNDER_TEST" \
        --file value.cpp \
        --break "perl -pi -e 's/return 42;/return 7;/'" \
        --build-dir build \
        --target fixture_test \
        --test ./build/fixture_test \
        --jobs 2 ) >/dev/null 2>&1
    echo $?
}

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
# Every run's kept logs land under $TMP and vanish with it.
export TMPDIR="$TMP"

echo "confirm_failure.sh"

# A test that genuinely depends on the value: breaking it must be caught.
make_project "$TMP/covered" meaningful
check "a covering test is CONFIRMED" 0 "$(run_under_test "$TMP/covered")"

# A test that cannot fail: the script must say so rather than bless it.
make_project "$TMP/uncovered" vacuous
check "a vacuous test is NOT CONFIRMED" 1 "$(run_under_test "$TMP/uncovered")"

# A dirty file cannot be restored exactly, so the loop must refuse to run.
make_project "$TMP/dirty" meaningful
echo "// uncommitted" >> "$TMP/dirty/value.cpp"
check "a dirty file is INCONCLUSIVE" 2 "$(run_under_test "$TMP/dirty")"

# A break pattern that matches nothing would otherwise look like a passing
# control, since nothing changed and the test still passes.
make_project "$TMP/nomatch" meaningful
NOMATCH=$( ( cd "$TMP/nomatch" && "$UNDER_TEST" \
    --file value.cpp \
    --break "perl -pi -e 's/no_such_text/x/'" \
    --build-dir build --target fixture_test --test ./build/fixture_test --jobs 2 \
  ) >/dev/null 2>&1; echo $? )
check "a break that changes nothing is INCONCLUSIVE" 2 "$NOMATCH"

# A break that does not compile never produced a broken binary, so no test ran
# against it. That is not evidence the test covers the change.
make_project "$TMP/nocompile" meaningful
NOCOMPILE=$( ( cd "$TMP/nocompile" && "$UNDER_TEST" \
    --file value.cpp \
    --break "perl -pi -e 's/return 42;/return not_declared;/'" \
    --build-dir build --target fixture_test --test ./build/fixture_test --jobs 2 \
  ) >/dev/null 2>&1; echo $? )
check "a break that does not compile is INCONCLUSIVE" 2 "$NOCOMPILE"
check "the tree is restored after a break that does not compile" "" \
    "$(cd "$TMP/nocompile" && git status --porcelain -- value.cpp)"

# A downstream project copies a third-party library into its build directory at
# configure time, and a post-build step needs it. No build rule produces it, so
# purging it leaves the baseline build with nothing to recreate it from. The
# purge must leave such a file alone, or the loop reports INCONCLUSIVE for a
# test that does cover the change.
if command -v ninja >/dev/null 2>&1; then
    make_prebuilt_project() {
        local root="$1"
        mkdir -p "$root/prebuilt"
        echo "not a real library" > "$root/prebuilt/libthird.dylib"
        cat > "$root/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(confirm_failure_prebuilt CXX)
set(CMAKE_CXX_STANDARD 17)
file(COPY ${CMAKE_SOURCE_DIR}/prebuilt/libthird.dylib DESTINATION ${CMAKE_BINARY_DIR})
add_library(fixture_lib STATIC value.cpp)
add_executable(fixture_test test.cpp)
target_link_libraries(fixture_test PRIVATE fixture_lib)
add_custom_command(TARGET fixture_test POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_BINARY_DIR}/libthird.dylib
            ${CMAKE_BINARY_DIR}/bundled_libthird.dylib)
EOF
        printf 'int answer();\n' > "$root/value.hpp"
        printf '#include "value.hpp"\nint answer() { return 42; }\n' > "$root/value.cpp"
        printf '#include "value.hpp"\nint main() { return answer() == 42 ? 0 : 1; }\n' > "$root/test.cpp"
        ( cd "$root" && git init -q . && git config user.email t@example.com \
            && git config user.name test && git add -A && git commit -qm fixture ) >/dev/null 2>&1
        cmake -G Ninja -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1
        cmake --build "$root/build" >/dev/null 2>&1
    }
    make_prebuilt_project "$TMP/prebuilt"
    check "the fixture's post-build step works before any purge" yes \
        "$([ -f "$TMP/prebuilt/build/bundled_libthird.dylib" ] && echo yes || echo no)"
    check "a configure-time library the build cannot recreate does not make the loop INCONCLUSIVE" 0 \
        "$(run_under_test "$TMP/prebuilt")"
    check "the configure-time library is still there afterwards" yes \
        "$([ -f "$TMP/prebuilt/build/libthird.dylib" ] && echo yes || echo no)"
else
    echo "  skip a configure-time library case (ninja is not installed)"
fi

# ── The --no-build lane, for a test whose subject is interpreted ────────────
#
# A Node/Python/shell test has no object or binary between the edited source and
# the run, so the compiled lane's build-and-fingerprint evidence cannot apply.
# Without these cases the lane could regress into one that never fails, which is
# precisely the shape of instrument this script exists to expose.
make_script_project() {
    local root="$1" meaningful="$2"
    mkdir -p "$root"
    cat > "$root/value.mjs" <<'EOF'
export function answer() { return 42; }
EOF
    if [ "$meaningful" = "meaningful" ]; then
        cat > "$root/value.test.mjs" <<'EOF'
import assert from 'node:assert/strict';
import { answer } from './value.mjs';
assert.equal(answer(), 42);
EOF
    else
        # Imports the subject but asserts nothing about it.
        cat > "$root/value.test.mjs" <<'EOF'
import { answer } from './value.mjs';
answer();
EOF
    fi
    ( cd "$root" \
      && git init -q . \
      && git config user.email t@example.com \
      && git config user.name test \
      && git add -A \
      && git commit -qm fixture ) >/dev/null 2>&1
}

run_script_under_test() {
    local root="$1"
    ( cd "$root" && "$UNDER_TEST" \
        --file value.mjs \
        --break "perl -pi -e 's/return 42;/return 7;/'" \
        --no-build \
        --test "node value.test.mjs" ) >/dev/null 2>&1
    echo $?
}

if command -v node >/dev/null 2>&1; then
    make_script_project "$TMP/script-covered" meaningful
    check "a covering script test is CONFIRMED" 0 \
        "$(run_script_under_test "$TMP/script-covered")"

    make_script_project "$TMP/script-vacuous" vacuous
    check "a vacuous script test is NOT CONFIRMED" 1 \
        "$(run_script_under_test "$TMP/script-vacuous")"

    # --no-build and the build flags describe two different runs. Accepting both
    # would let a caller read a build into a transcript where none happened.
    make_script_project "$TMP/script-conflict" meaningful
    CONFLICT=$( ( cd "$TMP/script-conflict" && "$UNDER_TEST" \
        --file value.mjs --break "perl -pi -e 's/42/7/'" \
        --no-build --build-dir build --test "node value.test.mjs" \
      ) >/dev/null 2>&1; echo $? )
    check "--no-build with --build-dir is rejected" 2 "$CONFLICT"

    # Another git process holding .git/index.lock (as a parallel ctest or an
    # agent's git status does) must not stop the restore, and the tree must end
    # clean.
    make_script_project "$TMP/script-locked" meaningful
    : > "$TMP/script-locked/.git/index.lock"
    check "a held git index lock does not block the restore" 0 \
        "$(run_script_under_test "$TMP/script-locked")"
    rm -f "$TMP/script-locked/.git/index.lock"
    LOCKED_CLEAN=$( ( cd "$TMP/script-locked" && git diff --quiet ) ; echo $? )
    check "the restore under a held lock leaves the file clean" 0 "$LOCKED_CLEAN"
else
    # A skip is not a pass, so it is reported rather than counted as one.
    printf '  SKIP script-test lane (no node on PATH)\n'
fi

# ── The --python lane, for a Python test ─────────────────────────────────────
#
# Python caches bytecode and accepts a .pyc whose header matches the source's
# mtime (to the second) and size, whatever the content. A stale .pyc compiled
# from different source therefore runs silently against a clean tree. The
# poisoned case plants exactly that: bytecode for `return 41` carrying the
# committed file's own mtime and size. Plain --no-build runs it and cannot even
# get a green baseline (the control); --python must purge and bypass it.
make_python_project() {
    local root="$1" meaningful="$2"
    mkdir -p "$root"
    printf 'def answer():\n    return 42\n' > "$root/value.py"
    if [ "$meaningful" = "meaningful" ]; then
        cat > "$root/test_value.py" <<'EOF'
import sys
from value import answer
sys.exit(0 if answer() == 42 else 1)
EOF
    else
        cat > "$root/test_value.py" <<'EOF'
from value import answer
answer()
EOF
    fi
    ( cd "$root" \
      && git init -q . \
      && git config user.email t@example.com \
      && git config user.name test \
      && git add -A \
      && git commit -qm fixture ) >/dev/null 2>&1
}

poison_pycache() {
    ( cd "$1" && python3 - <<'EOF'
import importlib.util, os, py_compile, struct, tempfile
st = os.stat("value.py")
broken = open("value.py").read().replace("return 42", "return 41")
with tempfile.NamedTemporaryFile("w", suffix=".py", delete=False) as f:
    f.write(broken)
target = importlib.util.cache_from_source(os.path.abspath("value.py"))
os.makedirs(os.path.dirname(target), exist_ok=True)
py_compile.compile(f.name, cfile=target, doraise=True)
os.unlink(f.name)
raw = bytearray(open(target, "rb").read())
raw[4:16] = struct.pack("<III", 0, int(st.st_mtime), st.st_size & 0xFFFFFFFF)
open(target, "wb").write(bytes(raw))
EOF
    )
}

run_python_under_test() {
    local root="$1" mode="$2"
    ( cd "$root" && "$UNDER_TEST" \
        --file value.py \
        --break "perl -pi -e 's/return 42/return 41/'" \
        "$mode" \
        --test "python3 test_value.py" ) >/dev/null 2>&1
    echo $?
}

make_python_project "$TMP/py-covered" meaningful
check "a covering Python test is CONFIRMED" 0 \
    "$(run_python_under_test "$TMP/py-covered" --python)"

make_python_project "$TMP/py-vacuous" vacuous
check "a vacuous Python test is NOT CONFIRMED" 1 \
    "$(run_python_under_test "$TMP/py-vacuous" --python)"

make_python_project "$TMP/py-poison-control" meaningful
poison_pycache "$TMP/py-poison-control"
check "a planted stale .pyc defeats the plain --no-build lane (control)" 2 \
    "$(run_python_under_test "$TMP/py-poison-control" --no-build)"

make_python_project "$TMP/py-poison" meaningful
poison_pycache "$TMP/py-poison"
check "--python purges and bypasses a planted stale .pyc" 0 \
    "$(run_python_under_test "$TMP/py-poison" --python)"

# ctest runs a test in its build directory, which need not be inside the
# checkout: git must run in the file's own repository, not the caller's
# working directory, which here is in no repository at all.
make_python_project "$TMP/py-outside" meaningful
mkdir -p "$TMP/outside-cwd"
OUTSIDE=$( ( cd "$TMP/outside-cwd" && "$UNDER_TEST" \
    --file "$TMP/py-outside/value.py" \
    --break "perl -pi -e 's/return 42/return 41/'" \
    --python \
    --test "python3 $TMP/py-outside/test_value.py" ) >/dev/null 2>&1; echo $?)
check "a run from a working directory outside the file's repository is CONFIRMED" 0 "$OUTSIDE"

make_python_project "$TMP/py-conflict" meaningful
PYCONFLICT=$( ( cd "$TMP/py-conflict" && "$UNDER_TEST" \
    --file value.py --break "perl -pi -e 's/42/41/'" \
    --python --build-dir build --test "python3 test_value.py" \
  ) >/dev/null 2>&1; echo $? )
check "--python with --build-dir is rejected" 2 "$PYCONFLICT"

# A break that stops the module parsing or importing makes the test die at
# import, which exits nonzero exactly like an assertion failure. It proves
# nothing about the test, so it must be INCONCLUSIVE, never CONFIRMED.
run_python_break() {
    local root="$1" break_cmd="$2"
    ( cd "$root" && "$UNDER_TEST" --file value.py --break "$break_cmd" \
        --python --test "python3 test_value.py" ) 2>&1
    echo "exit=$?"
}

make_python_project "$TMP/py-indent" meaningful
PYINDENT="$(run_python_break "$TMP/py-indent" "perl -pi -e 's/^    return 42/return 42/'")"
check "--python: a break that leaves an IndentationError is INCONCLUSIVE" "exit=2" \
    "$(printf '%s\n' "$PYINDENT" | tail -n 1)"
case "$PYINDENT" in
    *"no longer parses (IndentationError"*) ;;
    *) printf '  FAIL the IndentationError verdict does not name the parse error\n'
       FAILURES=$((FAILURES + 1)) ;;
esac
( cd "$TMP/py-indent" && git diff --quiet ) || {
    printf '  FAIL the tree is left dirty after an unparseable break\n'
    FAILURES=$((FAILURES + 1)); }

make_python_project "$TMP/py-unimportable" meaningful
check "--python: a break that makes the module fail to import is INCONCLUSIVE" "exit=2" \
    "$(run_python_break "$TMP/py-unimportable" \
        "perl -pi -e 's/^def answer/import confirm_failure_no_such_module\ndef answer/'" \
        | tail -n 1)"

# A module that hangs during import must be classified like any other failed
# load, and the probe must be bounded. The timeout override keeps this
# regression fast while the production default remains one minute.
make_python_project "$TMP/py-import-timeout" meaningful
PYTIMEOUT="$( ( cd "$TMP/py-import-timeout" && \
    CONFIRM_FAILURE_PYTHON_LOAD_TIMEOUT=1 "$UNDER_TEST" \
      --file value.py \
      --break "perl -0pi -e 's/^/import time\\ntime.sleep(30)\\n/'" \
      --python --test "python3 test_value.py" ) 2>&1; echo "exit=$?" )"
check "--python: a timed-out import is INCONCLUSIVE" "exit=2" \
    "$(printf '%s\n' "$PYTIMEOUT" | tail -n 1)"
case "$PYTIMEOUT" in
    *"no longer imports (timed out after 1 seconds)"*) ;;
    *) printf '  FAIL the timeout verdict does not name the bounded import probe\n'
       FAILURES=$((FAILURES + 1)) ;;
esac

# Control: a module that cannot be loaded standalone at baseline (here it
# insists on its own import name) gets the parse check only, so an ordinary
# value break is still CONFIRMED rather than refused.
make_python_project "$TMP/py-standalone-only" meaningful
( cd "$TMP/py-standalone-only" \
  && printf 'if __name__ != "value":\n    raise ImportError("import me as value")\ndef answer():\n    return 42\n' > value.py \
  && git commit -qam "named import only" ) >/dev/null 2>&1
PYSTANDALONE="$(run_python_break "$TMP/py-standalone-only" "perl -pi -e 's/return 42/return 41/'")"
check "--python: a module that only loads by its own name is still CONFIRMED" "exit=0" \
    "$(printf '%s\n' "$PYSTANDALONE" | tail -n 1)"
case "$PYSTANDALONE" in
    *"gets the parse check only"*) ;;
    *) printf '  FAIL the run does not say the load probe was skipped\n'
       FAILURES=$((FAILURES + 1)) ;;
esac

# A test that drives another binary: the fingerprint must follow the edit,
# not the test's own executable. Here the "test" is a shell script that runs
# the compiled subject, the shape of every CLI shell-out suite (the suite is
# one binary, the edited code is compiled into pulp-cpp).
make_shellout_project() {
    local root="$1"
    mkdir -p "$root"
    cat > "$root/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(confirm_failure_shellout_fixture CXX)
set(CMAKE_CXX_STANDARD 17)
add_library(fixture_lib value.cpp)
add_executable(fixture_subject subject.cpp)
target_link_libraries(fixture_subject PRIVATE fixture_lib)
EOF
    cat > "$root/value.hpp" <<'EOF'
int answer();
EOF
    cat > "$root/value.cpp" <<'EOF'
#include "value.hpp"
int answer() { return 42; }
EOF
    cat > "$root/subject.cpp" <<'EOF'
#include "value.hpp"
int main() { return answer() == 42 ? 0 : 1; }
EOF
    cat > "$root/run_test.sh" <<'EOF'
#!/bin/sh
exec ./build/fixture_subject
EOF
    ( cd "$root" \
      && git init -q . \
      && git config user.email t@example.com \
      && git config user.name test \
      && git add -A \
      && git commit -qm fixture ) >/dev/null 2>&1
    cmake -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1
}

run_shellout_under_test() {
    local root="$1"; shift
    ( cd "$root" && "$UNDER_TEST" \
        --file value.cpp \
        --break "perl -pi -e 's/return 42;/return 7;/'" \
        --build-dir build \
        --target fixture_subject \
        --test "sh ./run_test.sh" \
        --jobs 2 "$@" ) >/dev/null 2>&1
    echo $?
}

make_shellout_project "$TMP/shellout"
# Without --subject the loop fingerprints `sh`, which never changes, and must
# refuse a verdict rather than bless or blame the test.
check "a shell-out test without --subject is INCONCLUSIVE" 2 \
    "$(run_shellout_under_test "$TMP/shellout")"
# A script may run any binary, including one that links the edited code, and
# the build graph cannot see inside it, so --subject refuses rather than guess.
check "a script --test with --subject is INCONCLUSIVE" 2 \
    "$(run_shellout_under_test "$TMP/shellout" --subject ./build/fixture_subject)"
SUBJECT_DIRECT=$( ( cd "$TMP/shellout" && "$UNDER_TEST" \
    --file value.cpp --break "perl -pi -e 's/return 42;/return 7;/'" \
    --build-dir build --target fixture_subject \
    --subject ./build/fixture_subject --test ./build/fixture_subject --jobs 2 \
  ) >/dev/null 2>&1; echo $? )
check "a --test that runs the subject itself is CONFIRMED" 0 "$SUBJECT_DIRECT"

# A compiled driver that runs the subject, with --target building the subject
# alone: the driver must survive the run (it used to be deleted and never
# rebuilt, so the next baseline failed with "No such file").
make_shellout_project "$TMP/driver"
printf 'add_executable(fixture_driver driver.cpp)\n' >> "$TMP/driver/CMakeLists.txt"
printf '#include <cstdlib>\nint main() { return std::system("./build/fixture_subject") == 0 ? 0 : 1; }\n' \
    > "$TMP/driver/driver.cpp"
( cd "$TMP/driver" && git add -A && git commit -qm driver ) >/dev/null 2>&1
cmake -S "$TMP/driver" -B "$TMP/driver/build" -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1
cmake --build "$TMP/driver/build" --target fixture_driver >/dev/null 2>&1
DRIVER=$( ( cd "$TMP/driver" && "$UNDER_TEST" \
    --file value.cpp --break "perl -pi -e 's/return 42;/return 7;/'" \
    --build-dir build --target fixture_subject \
    --subject ./build/fixture_subject \
    --test ./build/fixture_driver --jobs 2 \
  ) >/dev/null 2>&1; echo $? )
check "a driver test with --subject and a subject-only --target is CONFIRMED" 0 "$DRIVER"
if [ -x "$TMP/driver/build/fixture_driver" ]; then
    printf '  ok   the driver binary survives a --subject run\n'
else
    printf '  FAIL the driver binary is gone after a --subject run\n'
    FAILURES=$((FAILURES + 1))
fi

# The compiled-binary check recognises every format a test executable comes in.
# Sourced from a file: bash 3.2 (macOS /bin/bash) does not source a <(...).
sed -n '/^is_compiled_binary()/,/^}/p' "$UNDER_TEST" > "$TMP/is_compiled_binary.sh"
FORMATS_OK=1
for magic in '\0177ELF' '\0317\0372\0355\0376' '\0312\0376\0272\0276' 'MZ\0220\0000'; do
    printf '%b' "$magic" > "$TMP/magic.bin"
    ( . "$TMP/is_compiled_binary.sh"; is_compiled_binary "$TMP/magic.bin" ) || FORMATS_OK=0
done
printf '#!/bin/sh\n' > "$TMP/magic.bin"
( . "$TMP/is_compiled_binary.sh"; is_compiled_binary "$TMP/magic.bin" ) && FORMATS_OK=0
check "ELF, Mach-O, universal and PE are binaries; a script is not" 1 "$FORMATS_OK"

# A driver SCRIPT as --test without --subject: the build lane would delete it as
# "the test binary", so the run is refused up front, before any edit, and the
# script is left where it was.
printf '#!/bin/sh\nexec ./build/fixture_subject\n' > "$TMP/driver/run_subject.sh"
chmod +x "$TMP/driver/run_subject.sh"
SCRIPT_ERR="$TMP/driver-script.err"
SCRIPT_NO_SUBJECT=$( ( cd "$TMP/driver" && "$UNDER_TEST" \
    --file value.cpp --break "perl -pi -e 's/return 42;/return 7;/'" \
    --build-dir build --target fixture_subject \
    --test ./run_subject.sh --jobs 2 \
  ) >/dev/null 2>"$SCRIPT_ERR"; echo $? )
check "a driver script as --test without --subject is refused" 2 "$SCRIPT_NO_SUBJECT"
if grep -q -- "--subject <binary>" "$SCRIPT_ERR" && grep -q "not a compiled binary" "$SCRIPT_ERR"; then
    printf '  ok   the refusal names the script and asks for --subject\n'
else
    printf '  FAIL the refusal does not explain itself: %s\n' "$(head -1 "$SCRIPT_ERR")"
    FAILURES=$((FAILURES + 1))
fi
if [ -x "$TMP/driver/run_subject.sh" ] && ( cd "$TMP/driver" && git diff --quiet -- value.cpp ); then
    printf '  ok   the driver script survives and the source is untouched\n'
else
    printf '  FAIL the refused run deleted the driver script or edited the source\n'
    FAILURES=$((FAILURES + 1))
fi

# A driver script the build GENERATES only exists after the baseline build, so
# the upfront check cannot see it; the check before each delete must, and must
# leave the source restored when it stops after the break.
make_shellout_project "$TMP/gendriver"
cat >> "$TMP/gendriver/CMakeLists.txt" <<'CMAKE'
file(WRITE ${CMAKE_BINARY_DIR}/run.sh.in "#!/bin/sh\nexec ${CMAKE_BINARY_DIR}/fixture_subject\n")
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/run.sh
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_BINARY_DIR}/run.sh.in ${CMAKE_BINARY_DIR}/run.sh
    COMMAND chmod +x ${CMAKE_BINARY_DIR}/run.sh
    DEPENDS fixture_subject ${CMAKE_BINARY_DIR}/run.sh.in)
add_custom_target(fixture_run_script ALL DEPENDS ${CMAKE_BINARY_DIR}/run.sh)
CMAKE
( cd "$TMP/gendriver" && git add -A && git commit -qm gendriver ) >/dev/null 2>&1
rm -rf "$TMP/gendriver/build"
cmake -S "$TMP/gendriver" -B "$TMP/gendriver/build" -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1
GEN=$( ( cd "$TMP/gendriver" && "$UNDER_TEST" \
    --file value.cpp --break "perl -pi -e 's/return 42;/return 7;/'" \
    --build-dir build --target fixture_run_script \
    --test ./build/run.sh --jobs 2 \
  ) >/dev/null 2>&1; echo $? )
check "a build-generated driver script without --subject is refused" 2 "$GEN"
if [ -f "$TMP/gendriver/build/run.sh" ] && ( cd "$TMP/gendriver" && git diff --quiet -- value.cpp ); then
    printf '  ok   the generated script survives and the source is restored\n'
else
    printf '  FAIL the generated script was deleted or the source was left broken\n'
    FAILURES=$((FAILURES + 1))
fi

# ── Driver-link detection reads the build graph, under both generators ──────
#
# Inline functions and template instantiations from a header the driver and the
# edited source both include are emitted into both objects, and Mach-O nm
# prints them as strong "T". A symbol comparison therefore saw a link that did
# not exist and refused every CLI shell-out run. The build graph has no such
# ambiguity; these cases hold it to both answers and to failing closed.
#
# make_graph_project <root> <generator> <variant>...
#   links            the driver links fixture_lib (and so value.cpp)
#   no-driver-header the driver does not include shared.hpp
#   own-value        the driver compiles its own, unrelated driver_src/value.cpp
#   object           value.cpp embeds value_data.txt, the file a run edits
#   custom-script    a custom command writes build/run.sh, which runs the driver
make_graph_project() {
    local root="$1" generator="$2"; shift 2
    local links=0 driver_header=1 own_value=0 object=0 custom_script=0 variant
    for variant in "$@"; do
        case "$variant" in
            links) links=1 ;;
            no-driver-header) driver_header=0 ;;
            own-value) own_value=1 ;;
            object) object=1 ;;
            custom-script) custom_script=1 ;;
        esac
    done
    mkdir -p "$root/driver_src"
    cat > "$root/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(confirm_failure_graph_fixture CXX)
set(CMAKE_CXX_STANDARD 17)
add_library(fixture_lib value.cpp)
add_executable(fixture_subject subject.cpp)
target_link_libraries(fixture_subject PRIVATE fixture_lib)
EOF
    # The driver target builds the subject first, as a CLI shell-out suite's
    # target builds the CLI it launches.
    if [ "$own_value" -eq 1 ]; then
        printf 'add_executable(fixture_driver driver.cpp driver_src/value.cpp)\n' >> "$root/CMakeLists.txt"
        printf 'int driver_value() { return 5; }\n' > "$root/driver_src/value.cpp"
    else
        printf 'add_executable(fixture_driver driver.cpp)\n' >> "$root/CMakeLists.txt"
    fi
    printf 'add_dependencies(fixture_driver fixture_subject)\n' >> "$root/CMakeLists.txt"
    [ "$links" -eq 1 ] &&
        printf 'target_link_libraries(fixture_driver PRIVATE fixture_lib)\n' >> "$root/CMakeLists.txt"
    if [ "$custom_script" -eq 1 ]; then
        printf '#!/bin/sh\nexec ./build/fixture_driver\n' > "$root/run.sh.in"
        cat >> "$root/CMakeLists.txt" <<'EOF'
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/run.sh
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/run.sh.in ${CMAKE_BINARY_DIR}/run.sh
    DEPENDS ${CMAKE_SOURCE_DIR}/run.sh.in fixture_driver)
add_custom_target(fixture_script ALL DEPENDS ${CMAKE_BINARY_DIR}/run.sh)
EOF
    fi
    cat > "$root/shared.hpp" <<'EOF'
#include <string>
#include <vector>
template <typename T> struct Box { T v; __attribute__((noinline)) T get() const { return v; } };
inline __attribute__((noinline)) int shared_helper(int x) { return x * 3; }
inline int use_shared(const std::string& s) {
    std::vector<std::string> v{s};
    Box<int> b{shared_helper(static_cast<int>(v.size()))};
    return b.get();
}
EOF
    printf 'int answer();\n' > "$root/value.hpp"
    if [ "$object" -eq 1 ]; then
        printf '42\n' > "$root/value_data.txt"
        cat > "$root/value.cpp" <<'EOF'
#include "value.hpp"
#include "shared.hpp"
int answer() {
    return use_shared("x") == 3 ?
#include "value_data.txt"
    : 0;
}
EOF
    else
        cat > "$root/value.cpp" <<'EOF'
#include "value.hpp"
#include "shared.hpp"
int answer() { return use_shared("x") == 3 ? 42 : 0; }
EOF
    fi
    printf '#include "value.hpp"\nint main() { return answer() == 42 ? 0 : 1; }\n' > "$root/subject.cpp"
    if [ "$driver_header" -eq 1 ]; then
        cat > "$root/driver.cpp" <<'EOF'
#include <cstdlib>
#include "shared.hpp"
int main() {
    if (use_shared("y") != 3) return 2;
    return std::system("./build/fixture_subject") == 0 ? 0 : 1;
}
EOF
    else
        printf '#include <cstdlib>\nint main() { return std::system("./build/fixture_subject") == 0 ? 0 : 1; }\n' \
            > "$root/driver.cpp"
    fi
    ( cd "$root" \
      && git init -q . \
      && git config user.email t@example.com \
      && git config user.name test \
      && git add -A \
      && git commit -qm fixture ) >/dev/null 2>&1
    cmake -G "$generator" -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1
    cmake --build "$root/build" -j 2 >/dev/null 2>&1
}

# run_graph_under_test <root> <target> [--test <cmd>] [extra args...]
run_graph_under_test() {
    local root="$1" target="$2"; shift 2
    local test_cmd="./build/fixture_driver"
    if [ "${1:-}" = "--test" ]; then test_cmd="$2"; shift 2; fi
    ( cd "$root" && "$UNDER_TEST" \
        --file value.cpp --break "perl -pi -e 's/42 : 0/7 : 0/'" \
        --build-dir build --target "$target" \
        --subject ./build/fixture_subject \
        --test "$test_cmd" --jobs 2 "$@" ) >/dev/null 2>&1
    echo $?
}

# A header break: shared_helper feeds answer(), so the subject fails with it.
run_header_under_test() {
    local root="$1" target="$2"
    ( cd "$root" && "$UNDER_TEST" \
        --file shared.hpp --break "perl -pi -e 's/x \* 3/x * 4/'" \
        --build-dir build --target "$target" \
        --subject ./build/fixture_subject \
        --test ./build/fixture_driver --jobs 2 ) >/dev/null 2>&1
    echo $?
}

# Each line below needs a real generator; the parsers and driver selection
# behind them are unit-tested over captured output in
# test_confirm_failure_driver_link.py. Cases that do not depend on the
# generator run once, under Unix Makefiles, which every host has.
GENERATORS="Unix Makefiles"
if command -v ninja >/dev/null 2>&1; then
    GENERATORS="$GENERATORS|Ninja"
else
    printf '  skip Ninja graph cases: no ninja on PATH\n'
fi
IFS='|' read -r -a GENERATOR_LIST <<< "$GENERATORS"
for generator in "${GENERATOR_LIST[@]}"; do
    tag="$(printf '%s' "$generator" | tr 'A-Z ' 'a-z-')"

    make_graph_project "$TMP/graph-shared-$tag" "$generator"
    # Control: the shape really is the one that fooled nm - on Mach-O the
    # edited object and the driver both carry the header's definitions as
    # strong text symbols (ELF marks them weak, so the control is Mach-O only).
    shared_obj="$(find "$TMP/graph-shared-$tag/build" -name 'value.cpp.o' | head -1)"
    if [ "$(uname -s)" != Darwin ]; then
        printf '  skip (%s) the Mach-O shared-symbol control on %s\n' "$generator" "$(uname -s)"
    elif [ -n "$shared_obj" ] &&
       nm "$shared_obj" | grep -q ' T __Z13shared_helperi$' &&
       nm "$TMP/graph-shared-$tag/build/fixture_driver" | grep -q ' [Tt] __Z13shared_helperi$'; then
        printf '  ok   (%s) the edited object and the driver share header symbols (control)\n' "$generator"
    else
        printf '  FAIL (%s) the shared-header fixture does not share symbols (control)\n' "$generator"
        FAILURES=$((FAILURES + 1))
    fi
    check "($generator) a driver sharing only header definitions with the edited source is CONFIRMED" 0 \
        "$(run_graph_under_test "$TMP/graph-shared-$tag" fixture_subject)"

    make_graph_project "$TMP/graph-links-$tag" "$generator" links
    check "($generator) a driver that links the edited source, with a subject-only --target, is INCONCLUSIVE" 2 \
        "$(run_graph_under_test "$TMP/graph-links-$tag" fixture_subject)"
    # A --target that rebuilds the driver makes the link harmless: the stale
    # copy is relinked from the broken object, so the run gets a verdict.
    check "($generator) a linking driver whose own target is --target is CONFIRMED" 0 \
        "$(run_graph_under_test "$TMP/graph-links-$tag" fixture_driver)"

    # The driver's own value.cpp shares the edited file's basename, so only
    # the source match (build.make here, ninja's graph there) keeps it from
    # reading as a link.
    make_graph_project "$TMP/graph-own-value-$tag" "$generator" own-value
    check "($generator) a driver compiling its own same-named source is CONFIRMED" 0 \
        "$(run_graph_under_test "$TMP/graph-own-value-$tag" fixture_subject)"

    # A build-dir file that no object is linked into (a custom command's
    # output) may run anything, here the linking driver.
    make_graph_project "$TMP/graph-script-$tag" "$generator" links custom-script
    check "($generator) a custom-command script that runs the driver is INCONCLUSIVE" 2 \
        "$(run_graph_under_test "$TMP/graph-script-$tag" fixture_subject --test "sh ./build/run.sh")"
done

MK="$TMP/graph-links-unix-makefiles"
# A wrapper or a chain in front of the driver does not hide it, and a --test
# with no binary from the build dir cannot be checked at all.
check "a linking driver behind an env prefix is INCONCLUSIVE" 2 \
    "$(run_graph_under_test "$MK" fixture_subject --test "env ./build/fixture_driver")"
check "a linking driver chained after the subject is INCONCLUSIVE" 2 \
    "$(run_graph_under_test "$MK" fixture_subject --test "./build/fixture_subject && ./build/fixture_driver")"
check "ctest as --test with --subject is INCONCLUSIVE" 2 \
    "$(run_graph_under_test "$MK" fixture_subject --test "ctest --test-dir build")"
# The default target relinks every target, the driver included.
check "(Unix Makefiles) a linking driver with --target all is CONFIRMED" 0 \
    "$(run_graph_under_test "$MK" all)"

# --object: the edited file is embedded into value.cpp's object. Named by its
# path, the embedding source is matched exactly, so a driver compiling its
# own value.cpp is not a link.
run_object_under_test() {
    ( cd "$1" && "$UNDER_TEST" \
        --file value_data.txt --object value.cpp --break "perl -pi -e 's/42/7/'" \
        --build-dir build --target fixture_subject \
        --subject ./build/fixture_subject \
        --test ./build/fixture_driver --jobs 2 ) >/dev/null 2>&1
    echo $?
}
make_graph_project "$TMP/graph-object-own-value" "Unix Makefiles" object own-value
check "--object with a driver compiling its own same-named source is CONFIRMED" 0 \
    "$(run_object_under_test "$TMP/graph-object-own-value")"
make_graph_project "$TMP/graph-object-links" "Unix Makefiles" object links
check "--object with a driver that links the embedding object is INCONCLUSIVE" 2 \
    "$(run_object_under_test "$TMP/graph-object-links")"

# The Makefile lane records no header dependencies, so a header edit cannot be
# checked there.
check "(Unix Makefiles) a header edit with --subject is INCONCLUSIVE" 2 \
    "$(run_header_under_test "$TMP/graph-shared-unix-makefiles" fixture_subject)"
# Without the driver's link.txt the graph cannot say what it links.
rm -f "$TMP/graph-shared-unix-makefiles/build/CMakeFiles/fixture_driver.dir/link.txt"
check "(Unix Makefiles) an unreadable graph (no link.txt) is INCONCLUSIVE" 2 \
    "$(run_graph_under_test "$TMP/graph-shared-unix-makefiles" fixture_subject)"

if command -v ninja >/dev/null 2>&1; then
    # A header edit reaches every object that includes it, which ninja's
    # dependency log records.
    check "(Ninja) a header the driver includes is INCONCLUSIVE" 2 \
        "$(run_header_under_test "$TMP/graph-shared-ninja" fixture_subject)"
    make_graph_project "$TMP/graph-nohdr-ninja" Ninja no-driver-header
    check "(Ninja) a header the driver does not include is CONFIRMED" 0 \
        "$(run_header_under_test "$TMP/graph-nohdr-ninja" fixture_subject)"
    # Without the dependency log, whether the driver includes it is unknown.
    rm -f "$TMP/graph-nohdr-ninja/build/.ninja_deps"
    check "(Ninja) a header with no dependency log is INCONCLUSIVE" 2 \
        "$(run_header_under_test "$TMP/graph-nohdr-ninja" fixture_subject)"
    # No ninja to read build.ninja with: the question is unanswerable, so the
    # run must refuse rather than assume the driver links nothing.
    check "(Ninja) an unreadable graph (no ninja) is INCONCLUSIVE" 2 \
        "$(CONFIRM_FAILURE_NINJA=/nonexistent/ninja \
           run_graph_under_test "$TMP/graph-shared-ninja" fixture_subject)"
    # A crash inside the check (here, ninja output that is not text) must not
    # read as "the driver links nothing".
    printf '#!/bin/sh\nprintf "\\377\\376\\n"\n' > "$TMP/garbage-ninja"
    chmod +x "$TMP/garbage-ninja"
    check "(Ninja) a crash in the link check is INCONCLUSIVE" 2 \
        "$(CONFIRM_FAILURE_NINJA="$TMP/garbage-ninja" \
           run_graph_under_test "$TMP/graph-shared-ninja" fixture_subject)"
fi

# An INCONCLUSIVE exit must not leave the subject built from broken source.
# Only the --test binary used to be invalidated on restore, so the next run's
# "baseline" fingerprint was the contaminated artifact, the hash never moved
# when the source was broken, and the loop reported a structural failure that
# read as a harness limitation rather than as stale state. Provoke a restore
# path (a break that changes nothing) and require the subject to be gone.
make_shellout_project "$TMP/shellout-stale"
STALE=$( ( cd "$TMP/shellout-stale" && "$UNDER_TEST" \
    --file value.cpp \
    --break "perl -pi -e 's/no_such_text/x/'" \
    --build-dir build --target fixture_subject \
    --subject ./build/fixture_subject \
    --test ./build/fixture_subject --jobs 2 \
  ) >/dev/null 2>&1; echo $? )
check "a no-op break with --subject is INCONCLUSIVE" 2 "$STALE"
if [ -e "$TMP/shellout-stale/build/fixture_subject" ]; then
    printf '  FAIL the subject binary survives an INCONCLUSIVE exit (stale-baseline hazard)\n'
    FAILURES=$((FAILURES + 1))
else
    printf '  ok   the subject binary is invalidated on an INCONCLUSIVE exit\n'
fi

# ── The build dir outside --target is left as it was found ──────────────────
#
# A header break invalidates every object and archive, because the header's
# dependents are unknown; the loop then rebuilds only --target. Anything outside
# that target used to stay deleted, so the next ordinary build silently paid for
# a rebuild the script never declared. Here `other_lib` is outside the target:
# its object and archive must be back afterwards, and the script must say how
# many artifacts it rebuilt and how many it put back.
make_header_project() {
    local root="$1"
    mkdir -p "$root"
    cat > "$root/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(confirm_failure_header_fixture CXX)
set(CMAKE_CXX_STANDARD 17)
add_executable(fixture_test test.cpp)
add_library(other_lib other.cpp)
EOF
    cat > "$root/value.hpp" <<'EOF'
inline int answer() { return 42; }
EOF
    cat > "$root/test.cpp" <<'EOF'
#include "value.hpp"
int main() { return answer() == 42 ? 0 : 1; }
EOF
    cat > "$root/other.cpp" <<'EOF'
int other() { return 1; }
EOF
    ( cd "$root" \
      && git init -q . \
      && git config user.email t@example.com \
      && git config user.name test \
      && git add -A \
      && git commit -qm fixture ) >/dev/null 2>&1
    cmake -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1
    cmake --build "$root/build" -j 2 >/dev/null 2>&1
}

make_header_project "$TMP/header"
OTHER_OBJ="$(cd "$TMP/header/build" && find . -name 'other.cpp.o' | head -1)"
OTHER_LIB="$(cd "$TMP/header/build" && find . -name 'libother_lib.a' | head -1)"
if [ -z "$OTHER_OBJ" ] || [ -z "$OTHER_LIB" ]; then
    printf '  FAIL the header fixture did not build other_lib (control)\n'
    FAILURES=$((FAILURES + 1))
fi
HEADER_OUT="$(cd "$TMP/header" && "$UNDER_TEST" \
    --file value.hpp \
    --break "perl -pi -e 's/return 42;/return 7;/'" \
    --build-dir build --target fixture_test --test ./build/fixture_test --jobs 2 2>&1)"
check "a covering header test is CONFIRMED" 0 "$?"
for artifact in "$OTHER_OBJ" "$OTHER_LIB"; do
    if [ -n "$artifact" ] && [ -f "$TMP/header/build/$artifact" ]; then
        printf '  ok   %s outside --target is back after the run\n' "$(basename "$artifact")"
    else
        printf '  FAIL %s outside --target was left deleted\n' "$(basename "${artifact:-other_lib}")"
        FAILURES=$((FAILURES + 1))
    fi
done
if printf '%s\n' "$HEADER_OUT" | grep -qE 'build dir: [1-9][0-9]* removed artifact\(s\) rebuilt by --target, [1-9][0-9]* outside it put back'; then
    printf '  ok   the run says what it rebuilt and what it put back\n'
else
    printf '  FAIL the run does not say what it did with the removed artifacts\n'
    FAILURES=$((FAILURES + 1))
fi
if find "$TMP/header/build" -name '.confirm-failure-stash.*' | grep -q .; then
    printf '  FAIL a stash directory is left in the build dir\n'
    FAILURES=$((FAILURES + 1))
else
    printf '  ok   no stash directory is left behind\n'
fi

# ── Each phase's test output is kept, and shown when the verdict is bad ─────
#
# A verdict nobody can audit is how a good test gets rewritten: the output of
# the phase that decided it must survive the run. The test here prints a marker
# naming the value it saw, so the log shown can be matched to its phase.
make_log_project() {
    local root="$1" value="$2" check_value="$3"
    mkdir -p "$root"
    printf '%s\n' "$value" > "$root/value.txt"
    if [ "$check_value" = "checks" ]; then
        printf '%s\n' 'v=$(cat value.txt); echo "log-marker saw $v"; [ "$v" = 42 ]' > "$root/check.sh"
    else
        printf '%s\n' 'v=$(cat value.txt); echo "log-marker saw $v"; exit 0' > "$root/check.sh"
    fi
    ( cd "$root" \
      && git init -q . \
      && git config user.email t@example.com \
      && git config user.name test \
      && git add -A \
      && git commit -qm fixture ) >/dev/null 2>&1
}

run_log_under_test() {
    ( cd "$1" && "$UNDER_TEST" \
        --file value.txt \
        --break "perl -pi -e 's/42/7/'" \
        --no-build \
        --test "sh check.sh" ) 2>&1
}

contains() {
    local what="$1" needle="$2" haystack="$3"
    case "$haystack" in
        *"$needle"*) printf '  ok   %s\n' "$what" ;;
        *) printf '  FAIL %s (no "%s" in output)\n' "$what" "$needle"
           FAILURES=$((FAILURES + 1)) ;;
    esac
}
lacks() {
    local what="$1" needle="$2" haystack="$3"
    case "$haystack" in
        *"$needle"*) printf '  FAIL %s (unexpected "%s" in output)\n' "$what" "$needle"
                     FAILURES=$((FAILURES + 1)) ;;
        *) printf '  ok   %s\n' "$what" ;;
    esac
}

log_dirs() { find "$TMP" -maxdepth 1 -name 'confirm-failure.*' -type d | wc -l | tr -d ' '; }

make_log_project "$TMP/log-vacuous" 42 ignores
BEFORE="$(log_dirs)"
OUT="$(run_log_under_test "$TMP/log-vacuous")"; RC=$?
check "a NOT CONFIRMED run keeps exactly one log directory" "$((BEFORE + 1))" "$(log_dirs)"
check "a vacuous test with logs is still NOT CONFIRMED" 1 "$RC"
contains "NOT CONFIRMED names the broken phase's log" "test output (broken): " "$OUT"
contains "NOT CONFIRMED shows what the broken run printed" "| log-marker saw 7" "$OUT"
BROKEN_LOG="$(printf '%s\n' "$OUT" | sed -n 's/^confirm-failure: test output (broken): //p')"
check "the broken phase's log is kept on disk" "log-marker saw 7" "$(cat "$BROKEN_LOG" 2>/dev/null)"

make_log_project "$TMP/log-baseline" 7 checks
OUT="$(run_log_under_test "$TMP/log-baseline")"; RC=$?
check "a test failing before the edit is still INCONCLUSIVE" 2 "$RC"
contains "INCONCLUSIVE names the baseline phase's log" "test output (baseline): " "$OUT"
contains "INCONCLUSIVE shows what the baseline run printed" "| log-marker saw 7" "$OUT"

make_log_project "$TMP/log-covered" 42 checks
BEFORE="$(log_dirs)"
OUT="$(run_log_under_test "$TMP/log-covered")"; RC=$?
check "a covering test with logs is still CONFIRMED" 0 "$RC"
check "a CONFIRMED run leaves no log directory behind" "$BEFORE" "$(log_dirs)"
lacks "CONFIRMED prints no log path" "test output" "$OUT"
lacks "CONFIRMED prints no test output" "| log-marker" "$OUT"

make_log_project "$TMP/log-kept" 42 checks
OUT="$( ( cd "$TMP/log-kept" && "$UNDER_TEST" --file value.txt \
    --break "perl -pi -e 's/42/7/'" --no-build --test "sh check.sh" --keep-logs ) 2>&1)"
check "--keep-logs does not change the verdict" 0 "$?"
LOG_DIR="$(printf '%s\n' "$OUT" | sed -n 's/^confirm-failure: test output: //p')"
check "--keep-logs keeps one log per phase" "baseline.log broken.log restored.log" \
    "$(for phase in baseline broken restored; do [ -f "$LOG_DIR/$phase.log" ] && printf '%s.log ' "$phase"; done | sed 's/ $//')"

# The tree must be left exactly as it was found, whatever the verdict.
if git -C "$TMP/uncovered" diff --quiet; then
    printf '  ok   the tree is restored after a NOT CONFIRMED run\n'
else
    printf '  FAIL the tree is left dirty after a NOT CONFIRMED run\n'
    FAILURES=$((FAILURES + 1))
fi

if [ "$FAILURES" -eq 0 ]; then
    echo "all confirm_failure.sh cases passed"
    exit 0
fi
echo "$FAILURES case(s) failed"
exit 1
