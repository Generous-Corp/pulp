#!/bin/sh
# Shell out to the built pulp-cpp with a stub `vellum` and check that `pulp ui`
# and `pulp design-debug` forward their arguments and exit status, and that
# `pulp import-design`
# without the importer names the `vellum import` spelling instead. Then lay the
# copy out like an installed SDK and check that, with no `vellum` on PATH,
# `pulp ui` reaches the Vellum the SDK carries for exactly the pinned version.
set -eu
pulp_cpp=$1
pin=$2
[ -n "$pin" ] || { echo "FAIL: no pinned Vellum version was passed" >&2; exit 1; }
work=$(mktemp -d "${TMPDIR:-/tmp}/pulp-vellum-forward.XXXXXX")
trap 'rm -rf "$work"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

# A copy outside any build tree has no sibling importer to find.
mkdir -p "$work/bin" "$work/cwd"
cp "$pulp_cpp" "$work/bin/pulp-cpp"
cat > "$work/vellum" <<'STUB'
#!/bin/sh
printf '%s\n' "$@" > "$VELLUM_STUB_ARGV"
exit 7
STUB
chmod +x "$work/vellum"

cd "$work/cwd"
status=0
VELLUM_STUB_ARGV="$work/argv" PULP_VELLUM_CLI="$work/vellum" \
  "$work/bin/pulp-cpp" ui build --source "native ui/src" --out out > "$work/out" 2>&1 || status=$?
[ "$status" = 7 ] || fail "pulp ui returned $status, expected the stub's 7: $(cat "$work/out")"
printf '%s\n' ui build --source "native ui/src" --out out > "$work/expected"
cmp -s "$work/argv" "$work/expected" || fail "forwarded argv differs: $(cat "$work/argv")"

status=0
PULP_VELLUM_CLI="$work/missing-vellum" PATH=/usr/bin:/bin \
  "$work/bin/pulp-cpp" ui build > "$work/out" 2>&1 || status=$?
[ "$status" = 2 ] || fail "pulp ui without vellum returned $status, expected 2"
grep -q "provided by the Vellum CLI, which was not found" "$work/out" ||
  fail "missing-vellum message absent: $(cat "$work/out")"
grep -qF "sh \"\$bootstrap_dir/install.sh\" --version $pin" "$work/out" ||
  fail "missing-vellum message does not name the pinned install command: $(cat "$work/out")"

# design-debug has no Pulp runner: it reaches `vellum design-debug` unchanged.
rm -f "$work/argv"
status=0
VELLUM_STUB_ARGV="$work/argv" PULP_VELLUM_CLI="$work/vellum" \
  "$work/bin/pulp-cpp" design-debug --prompt "warm analog EQ" --target k1 > "$work/out" 2>&1 || status=$?
[ "$status" = 7 ] || fail "pulp design-debug returned $status, expected the stub's 7: $(cat "$work/out")"
printf '%s\n' design-debug --prompt "warm analog EQ" --target k1 > "$work/expected"
cmp -s "$work/argv" "$work/expected" || fail "design-debug forwarded argv differs: $(cat "$work/argv")"

status=0
PULP_VELLUM_CLI="$work/missing-vellum" PATH=/usr/bin:/bin \
  "$work/bin/pulp-cpp" design-debug --prompt x > "$work/out" 2>&1 || status=$?
[ "$status" = 2 ] || fail "pulp design-debug without vellum returned $status, expected 2"
grep -q "run: vellum design-debug" "$work/out" ||
  fail "missing-vellum message does not name vellum design-debug: $(cat "$work/out")"

rm -f "$work/argv"
status=0
VELLUM_STUB_ARGV="$work/argv" PULP_VELLUM_CLI="$work/vellum" \
  "$work/bin/pulp-cpp" import-design --from pencil --file panel.pen > "$work/out" 2>&1 || status=$?
[ "$status" = 2 ] || fail "import-design returned $status, expected 2: $(cat "$work/out")"
grep -q "Equivalent: vellum import pencil panel.pen" "$work/out" ||
  fail "import-design spelling absent: $(cat "$work/out")"
[ ! -e "$work/argv" ] || fail "import-design must not forward its arguments"
# The bundled Vellum: <prefix>/share/pulp/vellum-sdk/<pin>/vellum_cli.py beside
# <prefix>/bin/pulp-cpp, run by python3 with VELLUM_SDK_ROOT set.
sdk="$work/share/pulp/vellum-sdk/$pin"
mkdir -p "$sdk"
cat > "$sdk/vellum_cli.py" <<'STUB'
import os, sys
with open(os.environ["VELLUM_STUB_ARGV"], "w", encoding="utf-8") as out:
    out.write(os.environ.get("VELLUM_SDK_ROOT", "") + "\n")
    out.write("\n".join(sys.argv[1:]) + "\n")
sys.exit(5)
STUB
real_sdk=$(cd "$sdk" && pwd -P)

bundled() {
  rm -f "$work/argv"
  status=0
  env -u PULP_VELLUM_CLI VELLUM_STUB_ARGV="$work/argv" PATH=/usr/bin:/bin \
    "$work/bin/pulp-cpp" ui build --out out > "$work/out" 2>&1 || status=$?
}

bundled
[ "$status" = 5 ] || fail "pulp ui with the bundled Vellum returned $status, expected 5: $(cat "$work/out")"
printf '%s\n' "$real_sdk" ui build --out out > "$work/expected"
cmp -s "$work/argv" "$work/expected" ||
  fail "bundled Vellum got: $(cat "$work/argv"); expected: $(cat "$work/expected")"

# design-debug through the bundle names the SDK's runner in sdk/bin, where the
# SDK installs it; Vellum 0.2.6 itself only looks in <root>/bin.
mkdir -p "$sdk/sdk/bin"
printf '#!/bin/sh\nexit 0\n' > "$sdk/sdk/bin/vellum-design-debug"
chmod +x "$sdk/sdk/bin/vellum-design-debug"
cat > "$sdk/vellum_cli.py" <<'STUB'
import os, sys
with open(os.environ["VELLUM_STUB_ARGV"], "w", encoding="utf-8") as out:
    out.write(os.environ.get("VELLUM_DESIGN_DEBUG", "") + "\n")
    out.write("\n".join(sys.argv[1:]) + "\n")
sys.exit(5)
STUB
rm -f "$work/argv"
status=0
env -u PULP_VELLUM_CLI -u VELLUM_DESIGN_DEBUG VELLUM_STUB_ARGV="$work/argv" PATH=/usr/bin:/bin \
  "$work/bin/pulp-cpp" design-debug --prompt x > "$work/out" 2>&1 || status=$?
[ "$status" = 5 ] || fail "design-debug with the bundled Vellum returned $status: $(cat "$work/out")"
printf '%s\n' "$real_sdk/sdk/bin/vellum-design-debug" design-debug --prompt x > "$work/expected"
cmp -s "$work/argv" "$work/expected" ||
  fail "bundled design-debug got: $(cat "$work/argv"); expected: $(cat "$work/expected")"
# A runner the caller names wins.
rm -f "$work/argv"
status=0
env -u PULP_VELLUM_CLI VELLUM_DESIGN_DEBUG=/opt/own-runner VELLUM_STUB_ARGV="$work/argv" PATH=/usr/bin:/bin \
  "$work/bin/pulp-cpp" design-debug --prompt x > "$work/out" 2>&1 || status=$?
[ "$(head -1 "$work/argv")" = /opt/own-runner ] ||
  fail "a caller's VELLUM_DESIGN_DEBUG was replaced: $(cat "$work/argv")"
cat > "$sdk/vellum_cli.py" <<'STUB'
import os, sys
with open(os.environ["VELLUM_STUB_ARGV"], "w", encoding="utf-8") as out:
    out.write(os.environ.get("VELLUM_SDK_ROOT", "") + "\n")
    out.write("\n".join(sys.argv[1:]) + "\n")
sys.exit(5)
STUB
rm -rf "$sdk/sdk"

# PULP_VELLUM_CLI, then PATH, still win over the bundle.
rm -f "$work/argv"
status=0
VELLUM_STUB_ARGV="$work/argv" PULP_VELLUM_CLI="$work/vellum" PATH=/usr/bin:/bin \
  "$work/bin/pulp-cpp" ui build > "$work/out" 2>&1 || status=$?
[ "$status" = 7 ] || fail "PULP_VELLUM_CLI did not win over the bundle: $status"
mkdir -p "$work/path"
cp "$work/vellum" "$work/path/vellum"
rm -f "$work/argv"
status=0
env -u PULP_VELLUM_CLI VELLUM_STUB_ARGV="$work/argv" PATH="$work/path:/usr/bin:/bin" \
  "$work/bin/pulp-cpp" ui build > "$work/out" 2>&1 || status=$?
[ "$status" = 7 ] || fail "vellum on PATH did not win over the bundle: $status"

# A vellum_cli.py that is a symlink out of the pinned directory is not run.
mkdir -p "$work/elsewhere"
mv "$sdk/vellum_cli.py" "$work/elsewhere/vellum_cli.py"
ln -s "$work/elsewhere/vellum_cli.py" "$sdk/vellum_cli.py"
bundled
[ "$status" = 2 ] || fail "a vellum_cli.py symlinked out of the SDK ran: $status $(cat "$work/out")"
[ ! -e "$work/argv" ] || fail "a vellum_cli.py symlinked out of the SDK ran"
rm "$sdk/vellum_cli.py"

# A pinned directory that is a symlink to another directory is not used.
mv "$work/elsewhere/vellum_cli.py" "$work/elsewhere/vellum_cli.py.tmp"
mkdir -p "$work/outside/$pin"
mv "$work/elsewhere/vellum_cli.py.tmp" "$work/outside/$pin/vellum_cli.py"
rmdir "$sdk"
ln -s "$work/outside/$pin" "$sdk"
bundled
[ "$status" = 2 ] || fail "a symlinked pinned directory was used: $status $(cat "$work/out")"
rm "$sdk"

# Only the exact pinned version is used, never another staged version.
mkdir -p "$work/share/pulp/vellum-sdk/9.9.9"
mv "$work/outside/$pin/vellum_cli.py" "$work/share/pulp/vellum-sdk/9.9.9/vellum_cli.py"
bundled
[ "$status" = 2 ] || fail "a Vellum other than the pinned $pin was used: $status $(cat "$work/out")"

# Negative control: with the bundle removed, the install command and exit 2.
rm -rf "$work/share"
bundled
[ "$status" = 2 ] || fail "pulp ui without any Vellum returned $status, expected 2"
grep -qF "install.sh\" --version $pin" "$work/out" ||
  fail "no-Vellum message does not name the pinned install command: $(cat "$work/out")"
echo "PASS: pulp ui forwards to vellum, including the Vellum the SDK bundles; design-debug forwards to vellum design-debug; import-design names vellum import"
