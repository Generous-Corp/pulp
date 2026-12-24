#!/bin/sh
# Copy a Vellum-UI pulp-cpp into a build-tree layout whose `vellum-sdk-root`
# names a stub SDK, and check that `pulp design-debug` and `pulp export-tokens`
# reach it with their arguments and exit status intact.
set -eu
pulp_cpp=$1
work=$(mktemp -d "${TMPDIR:-/tmp}/pulp-vellum-design-forward.XXXXXX")
work=$(cd "$work" && pwd -P)
trap 'rm -rf "$work"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

cli="$work/build/tools/cli"
sdk="$work/stub sdk"
project="$work/project"
mkdir -p "$cli" "$sdk/sdk/bin" "$work/cwd" "$project/core" "$project/examples/design-tool"
cp "$pulp_cpp" "$cli/pulp-cpp"
cat > "$sdk/vellum_cli.py" <<'STUB'
import os, sys
with open(os.environ["VELLUM_STUB_ARGV"], "w", encoding="utf-8") as out:
    out.write(os.environ.get("VELLUM_SDK_ROOT", "") + "\n")
    out.write(os.environ.get("VELLUM_DESIGN_DEBUG", "") + "\n")
    out.write("\n".join(sys.argv[1:]) + "\n")
sys.exit(5)
STUB
: > "$sdk/sdk/bin/vellum-design-debug"
: > "$project/CMakeLists.txt"
: > "$project/examples/design-tool/design-tool-core.js"

search_path=/usr/bin:/bin
other_cli=
pulp() {
  rm -f "$work/argv"
  status=0
  env -u VELLUM_SDK_ROOT -u VELLUM_DESIGN_DEBUG PULP_VELLUM_CLI="$other_cli" \
    VELLUM_STUB_ARGV="$work/argv" PATH="$search_path" \
    "$cli/pulp-cpp" "$@" > "$work/out" 2>&1 || status=$?
}
expect() {
  [ "$status" = 5 ] || fail "$1 returned $status, expected the stub's 5: $(cat "$work/out")"
  cmp -s "$work/argv" "$work/expected" || fail "$1 sent: $(cat "$work/argv")"
}

# Without the file, nothing is found: the control for every case below.
cd "$work/cwd"
pulp export-tokens --dry-run
[ "$status" = 2 ] || fail "export-tokens without Vellum returned $status, expected 2"
printf '%s\n' "$sdk" > "$cli/vellum-sdk-root"

pulp export-tokens --file "my theme.json" --tokens out.json
printf '%s\n' "$sdk" "" design export-tokens --file "my theme.json" --tokens out.json > "$work/expected"
expect export-tokens

tool="$sdk/sdk/bin/vellum-design-debug"
pulp design-debug --prompt "warm EQ"
printf '%s\n' "$sdk" "$tool" design-debug --prompt "warm EQ" > "$work/expected"
expect "design-debug outside a checkout"

cd "$project"
pulp design-debug --prompt "warm EQ"
printf '%s\n' --script "$project/examples/design-tool/design-tool-core.js" >> "$work/expected"
expect "design-debug in a checkout"

pulp design-debug --prompt "warm EQ" --script mine.js
printf '%s\n' "$sdk" "$tool" design-debug --prompt "warm EQ" --script mine.js > "$work/expected"
expect "design-debug with its own script"

pulp design-debug --prompt "warm EQ" --script=mine.js
printf '%s\n' "$sdk" "$tool" design-debug --prompt "warm EQ" --script=mine.js > "$work/expected"
expect "design-debug with --script=mine.js"

# A vellum on PATH does not displace this build's SDK. One chosen by
# PULP_VELLUM_CLI does, and is not handed this SDK's tool.
mkdir -p "$work/other"
printf '#!/bin/sh\nexec /usr/bin/env python3 "%s" "$@"\n' "$sdk/vellum_cli.py" > "$work/other/vellum"
chmod +x "$work/other/vellum"
printf '%s\n' "$sdk" "$tool" design-debug --script mine.js > "$work/expected"
search_path="$work/other:/usr/bin:/bin"
pulp design-debug --script mine.js
expect "design-debug with another vellum on PATH"
printf '%s\n' "" "" design-debug --script mine.js > "$work/expected"
search_path=/usr/bin:/bin
other_cli="$work/other/vellum"
pulp design-debug --script mine.js
expect "design-debug through PULP_VELLUM_CLI"
other_cli=

# The file counts only in a build tree's tools/cli.
mkdir -p "$work/bin"
cp "$cli/pulp-cpp" "$cli/vellum-sdk-root" "$work/bin/"
cli="$work/bin"
pulp export-tokens --dry-run
[ "$status" = 2 ] || fail "a vellum-sdk-root outside a build tree was used: $status"
echo "PASS: the design tools reach Vellum"
