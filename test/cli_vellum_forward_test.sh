#!/bin/sh
# Shell out to the built pulp-cpp with a stub `vellum` and check that `pulp ui`
# forwards its arguments and exit status, and that `pulp import-design`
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

status=0
PULP_VELLUM_CLI="$work/missing-vellum" PATH=/usr/bin:/bin \
  "$work/bin/pulp-cpp" import-design --project "$work/project" --from html --file panel.html > "$work/out" 2>&1 || status=$?
[ "$status" = 2 ] || fail "import-design without Vellum returned $status, expected 2"
grep -q "pulp import-design: this command is provided by the Vellum CLI, which was not found" "$work/out" ||
  fail "import-design missing-vellum message absent: $(cat "$work/out")"
grep -qF "sh \"\$bootstrap_dir/install.sh\" --version $pin" "$work/out" ||
  fail "missing-vellum message does not name the pinned install command: $(cat "$work/out")"

rm -f "$work/argv"
status=0
VELLUM_STUB_ARGV="$work/argv" PULP_VELLUM_CLI="$work/vellum" \
  "$work/bin/pulp-cpp" import-design --from pencil --file panel.pen > "$work/out" 2>&1 || status=$?
[ "$status" = 2 ] || fail "import-design returned $status, expected 2: $(cat "$work/out")"
grep -q "Equivalent: vellum import pencil panel.pen" "$work/out" ||
  fail "import-design spelling absent: $(cat "$work/out")"
[ ! -e "$work/argv" ] || fail "import-design must not forward its arguments"

# Installed Pulp includes a sibling legacy importer. Project imports must
# reach Vellum, while legacy file imports still use that sibling.
cat > "$work/bin/pulp-import-design" <<'STUB'
#!/bin/sh
printf '%s\n' "$@" > "$LEGACY_STUB_ARGV"
exit 8
STUB
chmod +x "$work/bin/pulp-import-design"
export LEGACY_STUB_ARGV="$work/legacy-argv"
for spelling in separate equals; do
  if [ "$spelling" = separate ]; then
    set -- --project "vellum project"
  else
    set -- "--project=vellum project"
  fi
  status=0
  VELLUM_STUB_ARGV="$work/argv" PULP_VELLUM_CLI="$work/vellum" \
    "$work/bin/pulp-cpp" import-design "$@" --source-type html --interaction-plan "plan file.json" \
    --fail-on-unbound-interactions "Instrument Design.dc.html" > "$work/out" 2>&1 || status=$?
  [ "$status" = 7 ] || fail "project import-design returned $status, expected the stub's 7"
  [ ! -e "$work/legacy-argv" ] || fail "project mode invoked the legacy helper"
  printf '%s\n' import "$@" --source-type html --interaction-plan "plan file.json" \
    --fail-on-unbound-interactions "Instrument Design.dc.html" > "$work/expected"
  cmp -s "$work/argv" "$work/expected" || fail "project import argv differs: $(cat "$work/argv")"
done

rm -f "$work/argv"
status=0
VELLUM_STUB_ARGV="$work/argv" PULP_VELLUM_CLI="$work/vellum" \
  "$work/bin/pulp-cpp" import-design --from pencil --file panel.pen > "$work/out" 2>&1 || status=$?
[ "$status" = 8 ] || fail "legacy import-design returned $status, expected the helper's 8"
printf '%s\n' --from pencil --file panel.pen > "$work/expected"
cmp -s "$work/legacy-argv" "$work/expected" || fail "legacy import argv differs: $(cat "$work/legacy-argv")"
[ ! -e "$work/argv" ] || fail "legacy file import invoked Vellum"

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

# Only a Pulp staging receipt authorizes the unpacked archive. A nominal
# version and a plausible folder layout alone cannot substitute for it.
mkdir -p "$sdk/design-ir/bin"
: > "$sdk/vellum_backend.py"
: > "$sdk/design-ir/bin/vellum-backend.js"
printf '{"schema":"vellum.sdk-artifact.v1","framework_version":"%s","cli_api":1}\n' "$pin" > "$sdk/metadata.json"
bundle_import() {
  rm -f "$work/argv" "$work/legacy-argv"
  status=0
  env -u PULP_VELLUM_CLI VELLUM_STUB_ARGV="$work/argv" VELLUM_SDK_ROOT="$work/unrelated" \
    PATH=/usr/bin:/bin "$work/bin/pulp-cpp" import-design "$@" > "$work/out" 2>&1 || status=$?
  [ ! -e "$work/legacy-argv" ] || fail "a bundled project import reached the legacy helper"
}
bundle_import --project "$work/project" panel.json --json
[ "$status" = 3 ] && [ ! -f "$work/argv" ] && grep -q 'invalid_sdk_artifact' "$work/out" ||
  fail "missing archive receipt reached the CLI: $(cat "$work/out")"
printf 'untrusted\n' > "$sdk/pulp-sdk-manifest.txt"
bundle_import --project="$work/project" panel.json
[ "$status" = 3 ] && [ ! -f "$work/argv" ] || fail "an unpinned receipt reached the CLI"
rm "$sdk/pulp-sdk-manifest.txt"
for entry in vellum_backend.py design-ir/bin/vellum-backend.js; do
  mv "$sdk/$entry" "$work/absent"
  bundle_import --project "$work/project" panel.json
  [ "$status" = 2 ] && [ ! -f "$work/argv" ] && grep -qF "$entry" "$work/out" ||
    fail "missing $entry was not reported: $(cat "$work/out")"
  mv "$work/absent" "$sdk/$entry"
done

# Activated SDKs still own their own validation, even for a malformed manifest.
printf 'invalid\n' > "$sdk/install-manifest.json"
bundle_import --project "$work/project" panel.json
printf '%s\n' "$real_sdk" import --project "$work/project" panel.json > "$work/expected"
[ "$status" = 5 ] && cmp -s "$work/argv" "$work/expected" ||
  fail "activation was ignored: $(cat "$work/out")"
rm "$sdk/install-manifest.json" "$sdk/vellum_backend.py" "$sdk/design-ir/bin/vellum-backend.js" "$sdk/metadata.json"
rmdir "$sdk/design-ir/bin" "$sdk/design-ir"

# PULP_VELLUM_CLI wins over the bundle.
rm -f "$work/argv"
status=0
VELLUM_STUB_ARGV="$work/argv" PULP_VELLUM_CLI="$work/vellum" PATH=/usr/bin:/bin \
  "$work/bin/pulp-cpp" ui build > "$work/out" 2>&1 || status=$?
[ "$status" = 7 ] || fail "PULP_VELLUM_CLI did not win over the bundle: $status"

# A `vellum` on PATH that reports $1, forwards like the stub, and marks any run.
mkdir -p "$work/path"
vellum_on_path() {
  cat > "$work/path/vellum" <<STUB
#!/bin/sh
: > "$work/path-ran"
if [ "\$1" = --version ]; then echo "$1"; exit 0; fi
exec "$work/vellum" "\$@"
STUB
  chmod +x "$work/path/vellum"
}
through_path() {
  rm -f "$work/argv" "$work/path-ran"
  status=0
  env -u PULP_VELLUM_CLI VELLUM_STUB_ARGV="$work/argv" PATH="$work/path:/usr/bin:/bin" \
    "$work/bin/pulp-cpp" ui build --out out > "$work/out" 2>&1 || status=$?
}

# The bundle wins over a vellum on PATH, which is not even asked its version.
vellum_on_path "vellum 0.1.7"
through_path
[ "$status" = 5 ] || fail "an old vellum on PATH won over the bundle: $status $(cat "$work/out")"
[ ! -e "$work/path-ran" ] || fail "the vellum on PATH ran although the bundle is present"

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

# Without a bundle, PATH is used only when it is the pinned version.
vellum_on_path "vellum $pin"
through_path
[ "$status" = 7 ] || fail "the pinned vellum on PATH was not used: $status $(cat "$work/out")"
printf '%s\n' ui build --out out > "$work/expected"
cmp -s "$work/argv" "$work/expected" || fail "vellum on PATH got: $(cat "$work/argv")"
for reported in "vellum 0.1.7" "vellum $pin.1" "something else"; do
  vellum_on_path "$reported"
  through_path
  [ "$status" = 2 ] || fail "a PATH vellum reporting '$reported' returned $status, expected 2"
  [ ! -e "$work/argv" ] || fail "a PATH vellum reporting '$reported' was given the command"
  case "$reported" in
    vellum*) says="($work/path/vellum) is version ${reported#vellum }." ;;
    *) says="($work/path/vellum) did not report its version." ;;
  esac
  grep -qF "$says" "$work/out" || fail "found version not named: $(cat "$work/out")"
  grep -qF "This Pulp uses Vellum $pin." "$work/out" || fail "needed version not named: $(cat "$work/out")"
  grep -qF "install.sh\" --version $pin" "$work/out" || fail "install command absent: $(cat "$work/out")"
done
# The same old vellum runs when it is named on purpose.
vellum_on_path "vellum 0.1.7"
rm -f "$work/argv"
status=0
VELLUM_STUB_ARGV="$work/argv" PULP_VELLUM_CLI="$work/path/vellum" PATH=/usr/bin:/bin \
  "$work/bin/pulp-cpp" ui build > "$work/out" 2>&1 || status=$?
[ "$status" = 7 ] || fail "PULP_VELLUM_CLI naming an old vellum returned $status, expected 7"
echo "PASS: pulp ui forwards to vellum, including the Vellum the SDK bundles; import-design names vellum import"
