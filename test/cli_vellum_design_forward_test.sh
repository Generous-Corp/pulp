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

# The staged release has no activation manifest. Exercise its actual dispatcher
# with an unverified local project, then the same project with an artifact pin.
if [ "$#" -eq 2 ]; then
  real_sdk=$2
  panel="$work/editor's panel"
  source_file="$work/panel's source.json"
  cat > "$source_file" <<'FIGMA'
{
  "source": {
    "key": "main",
    "namespace": "main",
    "adapter": "figma-plugin",
    "adapterVersion": "1.0.0",
    "formatVersion": "figma-plugin-export-v1",
    "revision": "archive-check",
    "snapshotHash": "sha256:archive-check",
    "sourceUri": "figma://fixture/archive-check"
  },
  "root": {
    "kind": "view",
    "sourceId": "root",
    "name": "Archive Panel",
    "properties": {},
    "children": []
  }
}
FIGMA
  env -u VELLUM_SDK_ROOT -u VELLUM_BACKEND PYTHONDONTWRITEBYTECODE=1 \
    python3 "$real_sdk/vellum_cli.py" create fixture --directory "$panel" --json > "$work/create"
  cp -R "$panel" "$work/verified"
  mkdir -p "$panel/nested"
  archive_import() {
    status=0
    env -u PULP_VELLUM_CLI VELLUM_SDK_ROOT="$work/unrelated" VELLUM_BACKEND="$work/missing" \
      "$pulp_cpp" import-design "$@" --source-type figma "$source_file" --json > "$work/out" 2>&1 || status=$?
  }
  archive_import --project "$panel/nested"
  ir="$panel/design/ir/sources/main.designir.json"
  [ "$status" = 0 ] && grep -q '"status":"imported"' "$work/out" && grep -q 'Archive Panel' "$ir" ||
    fail "the staged archive did not import into the project: $(cat "$work/out")"
  cp "$ir" "$work/expected-ir"
  archive_import --project "$panel" "--project=$work/other"
  [ "$status" = 2 ] || fail "two project selectors reached the importer"
  panel="$work/verified"
  ir="$panel/design/ir/sources/main.designir.json"
  python3 - "$panel/framework.lock" "$real_sdk" <<'PY'
import json, sys
from pathlib import Path
path, sdk = map(Path, sys.argv[1:])
lock = json.loads(path.read_text(encoding="utf-8"))
metadata = json.loads((sdk / "metadata.json").read_text(encoding="utf-8"))
receipt = sdk.parent.parent / "vellum-sdk-manifest.txt"
if not receipt.exists():
    receipt = sdk / "pulp-sdk-manifest.txt"
digest = receipt.read_text(encoding="utf-8").splitlines()[0].split("\t")[1]
artifact = lock["framework"]["artifact"]
artifact.update(verified=True, sha256=digest, target=metadata["target"], sourceCommit=metadata["source_commit"])
path.write_text(json.dumps(lock), encoding="utf-8")
artifact["sha256"] = "0" * 64
path.with_suffix(".wrong").write_text(json.dumps(lock), encoding="utf-8")
PY
  archive_import "--project=$panel"
  [ "$status" = 0 ] && cmp -s "$ir" "$work/expected-ir" ||
    fail "the matching artifact failed: $(cat "$work/out")"

  # Each archive and project identity guard gets an independent negative
  # control while every other input remains valid.
  cp "$panel/framework.lock" "$work/valid-framework.lock"
  archive_refusal() {
    archive_import --project "$panel"
    [ "$status" = "$1" ] && grep -q "$2" "$work/out" && cmp -s "$ir" "$work/expected-ir" ||
      fail "$3: $(cat "$work/out")"
    cp "$work/valid-framework.lock" "$panel/framework.lock"
  }
  cp "$real_sdk/design-ir/bin/vellum-backend.js" "$work/valid-importer.js"
  printf '\n' >> "$real_sdk/design-ir/bin/vellum-backend.js"
  archive_refusal 3 invalid_sdk_artifact "changed importer bytes were accepted"
  cp "$work/valid-importer.js" "$real_sdk/design-ir/bin/vellum-backend.js"
  mkdir -p "$real_sdk/bin"
  : > "$real_sdk/bin/vellum-import-backend"
  archive_refusal 3 invalid_sdk_artifact "an unexpected launcher was accepted"
  rm "$real_sdk/bin/vellum-import-backend"
  rmdir "$real_sdk/bin"

  for identity in version target sourceCommit sha256; do
    python3 - "$panel/framework.lock" "$identity" <<'PY'
import json, sys
from pathlib import Path
path, identity = Path(sys.argv[1]), sys.argv[2]
lock = json.loads(path.read_text(encoding="utf-8"))
if identity == "version":
    lock["framework"]["version"] = "0.0.0-invalid"
else:
    lock["framework"]["artifact"][identity] = "0" * 64
path.write_text(json.dumps(lock), encoding="utf-8")
PY
    if [ "$identity" = version ]; then
      archive_refusal 3 sdk_version_mismatch "a mismatched project version was accepted"
    else
      archive_refusal 3 sdk_artifact_mismatch "a mismatched project $identity was accepted"
    fi
  done

  python3 - "$panel/framework.lock" <<'PY'
import json, sys
from pathlib import Path
path = Path(sys.argv[1])
lock = json.loads(path.read_text(encoding="utf-8"))
framework = json.dumps(lock["framework"], separators=(",", ":"))
path.write_text('{"framework":' + framework + ',"framework":' + framework + '}', encoding="utf-8")
PY
  archive_refusal 3 invalid_project_lock "duplicate valid project fields were accepted"

  # The unverified local-development form is valid only with its complete
  # identity tuple. Test each of its constrained fields independently.
  python3 - "$panel/framework.lock" <<'PY'
import json, sys
from pathlib import Path
path = Path(sys.argv[1])
lock = json.loads(path.read_text(encoding="utf-8"))
artifact = lock["framework"]["artifact"]
artifact.update(verified=False, target="local-development", sha256=None, sourceCommit=None)
path.write_text(json.dumps(lock), encoding="utf-8")
PY
  cp "$panel/framework.lock" "$work/valid-unverified.lock"
  for identity in target sha256 sourceCommit; do
    cp "$work/valid-unverified.lock" "$panel/framework.lock"
    python3 - "$panel/framework.lock" "$identity" <<'PY'
import json, sys
from pathlib import Path
path, identity = Path(sys.argv[1]), sys.argv[2]
lock = json.loads(path.read_text(encoding="utf-8"))
lock["framework"]["artifact"][identity] = "invalid" if identity == "target" else "not-null"
path.write_text(json.dumps(lock), encoding="utf-8")
PY
    archive_refusal 3 sdk_artifact_mismatch "an invalid unverified project $identity was accepted"
  done

  cp "$work/valid-framework.lock" "$panel/framework.lock"
  mv "$panel/framework.wrong" "$panel/framework.lock"
  archive_import --project "$panel"
  [ "$status" = 3 ] && grep -q 'sdk_artifact_mismatch' "$work/out" && cmp -s "$ir" "$work/expected-ir" ||
    fail "a mismatched project pin was accepted: $(cat "$work/out")"
  printf '%s\n' '{"framework":{},"framework":{}}' > "$panel/framework.lock"
  archive_import --project "$panel"
  [ "$status" = 3 ] && grep -q 'invalid_project_lock' "$work/out" && cmp -s "$ir" "$work/expected-ir" ||
    fail "a duplicate project field did not produce a lock error: $(cat "$work/out")"
  echo "PASS: staged project import, matching artifact and mismatch refusal"
fi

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
