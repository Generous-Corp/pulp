#!/usr/bin/env bash
# Runs the two RUN_SERIAL browser-capture suites outside CTest, the way
# test/cmake/design_import_tool_cli_tests.cmake registers them:
#   pulp-browser-capture-process-lifecycle  node --test browser_process.test.mjs
#   pulp-browser-capture-node-integration   node run_integration.mjs *.integration.test.mjs
# They need only Node and the pinned Chrome (PULP_DESIGN_BROWSER), not the
# C++ build, so a GitHub-hosted macOS runner can run them beside the gate.
#
# Exits non-zero when either suite fails, when PULP_DESIGN_BROWSER is not an
# executable, or when any case skipped because it found no browser: such a
# run would be green without having captured anything.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
suite_dir="$root/tools/import-design/browser_capture"
no_browser="no compatible system browser is installed"

browser="${PULP_DESIGN_BROWSER:-}"
if [ -z "$browser" ] || [ ! -x "$browser" ]; then
  echo "::error title=browser-capture::PULP_DESIGN_BROWSER is not an executable ('$browser'); install the pinned Chrome first"
  exit 1
fi

shopt -s nullglob
integration=("$suite_dir"/*.integration.test.mjs)
shopt -u nullglob
if [ "${#integration[@]}" -eq 0 ]; then
  echo "::error title=browser-capture::no *.integration.test.mjs files under $suite_dir"
  exit 1
fi

logs="${BROWSER_CAPTURE_LOG_DIR:-${RUNNER_TEMP:-$root}/browser-capture-logs}"
mkdir -p "$logs"
# CTest runs each command from the build tree; run from an empty directory so
# nothing a suite writes relative to its cwd lands in the checkout.
work="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/browser-capture-cwd.XXXXXX")"

rc=0
run_suite() {
  local name="$1"; shift
  local start=$SECONDS status
  echo "::group::$name"
  set +e
  (cd "$work" && "$@") 2>&1 | tee "$logs/$name.log"
  status=${PIPESTATUS[0]}
  set -e
  echo "::endgroup::"
  echo "browser-capture: $name exit=$status seconds=$((SECONDS - start))"
  [ "$status" -eq 0 ] || rc=1
}

run_suite process-lifecycle node --test "$suite_dir/browser_process.test.mjs"
run_suite node-integration node "$suite_dir/run_integration.mjs" "${integration[@]}"
if grep -l -F "$no_browser" "$logs"/*.log >/dev/null 2>&1; then
  echo "::error title=browser-capture::a case skipped with '$no_browser'; the suite captured nothing there"
  rc=1
fi
exit "$rc"
