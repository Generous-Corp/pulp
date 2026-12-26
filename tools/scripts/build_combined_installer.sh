#!/bin/bash
# Build ONE component-selectable, signed + notarized macOS installer (.pkg) for a
# Pulp plugin: the standalone app, the AU/VST3/CLAP plugins, and any extra apps
# (e.g. a Diagnostics helper) — all selectable in the installer's Customize pane.
#
# This is the canonical Pulp packaging recipe. Earlier ad-hoc releases got it
# wrong by reaching for `pulp ship package` (a SEPARATE per-format .pkg) and
# `pulp ship share` (a SEPARATE per-app .dmg) piecemeal; the right shape for a
# user is a single installer. Use this instead. (Intended to graduate into
# `pulp ship package --combined`.)
#
# Each bundle is deep-signed (inner dylibs first → @loader_path relocatable) and
# validated with check_bundle_relocatable.py before packaging, so a build that
# only works on the build machine never ships.
#
# Usage:
#   build_combined_installer.sh \
#     --name NAME --version X.Y.Z \
#     --sign-identity <Developer ID Application hash> \
#     --installer-identity <Developer ID Installer hash> \
#     --out DIR \
#     [--architectures arm64|x86_64|arm64,x86_64]
#     [--plugin au|vst3|clap|aax PATH]... (repeatable; an aax bundle must
#                                          already be PACE-wrapped and
#                                          Developer-ID signed -- the recipe
#                                          verifies it and never re-signs it)
#     [--allow-unverified-aax-wrap]       (package an aax even when PACE's
#                                          wraptool is not installed to verify
#                                          the wrap; refused by default)
#     [--product-title BUNDLE "Display Title"]...  (repeatable; renames the
#                                                   expandable group for that
#                                                   plugin, e.g. PulpDesignSynth
#                                                   -> "Kelvin (instrument)")
#     [--app "Title" PATH [ENTITLEMENTS]]...  (repeatable; installs to /Applications)
#     [--app-for BUNDLE "Title" PATH [ENTITLEMENTS]]...  (repeatable; same, but
#                                                   nests the app INSIDE that
#                                                   plugin's group and makes it
#                                                   REQUIRED — use for a
#                                                   standalone that carries the
#                                                   uninstaller, which a user
#                                                   must not be able to skip)
#     [--app-scripts "Title" DIR]...      (repeatable; a pkgbuild --scripts
#                                          directory for the app of that title)
#     [--plugin-scripts KIND "Title" DIR] (repeatable; a pkgbuild --scripts
#                                          directory for one plugin format)
#     [--content "Title" "Desc" DEST SRCDIR]...  (repeatable; installs SRCDIR's
#                                                 contents to DEST, e.g. sample
#                                                 models/IRs into Application Support)
#     [--no-notarize]
#     [--keep-symbols]                    (ship au/vst3/clap modules without
#                                          stripping local symbols)
#     [--signed-payload-manifest PATH]     (write a normalized JSON manifest of
#                                          the exact private signed staging tree)
#
# Example (see examples/super-convolver/package.sh for a real invocation).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
VALIDATOR="$ROOT/tools/cmake/scripts/check_bundle_relocatable.py"
CLI="${PULP_CPP:-$ROOT/build/tools/cli/pulp-cpp}"
# Liveness heartbeat for the notarization wait. See the header of the library
# for why the wait needs one: notarytool's poll phase is a single unterminated
# line and the wrapper has exec'd, so neither the log nor the process name can
# distinguish a live run from a dead one for 5-30 minutes.
# shellcheck source=tools/scripts/lib/heartbeat_wait.sh
. "$HERE/lib/heartbeat_wait.sh"
NOTARIZE_HEARTBEAT_SECS="${PULP_NOTARIZE_HEARTBEAT_SECS:-30}"

NAME=""; VERSION=""; APP_ID=""; INST_ID=""; OUT=""; NOTARIZE=1
KEEP_SYMBOLS=0
SIGNED_PAYLOAD_MANIFEST=""
ALLOW_UNVERIFIED_AAX_WRAP=0
HOST_ARCHITECTURES=""
# Parallel arrays of components.
declare -a P_KIND=() P_PATH=()      # plugins: kind + bundle path
declare -a A_TITLE=() A_PATH=() A_ENT=()  # apps: choice title + bundle path + entitlements (or "")
# Every array starts empty, not merely declared: under `set -u`, bash 4.4 and
# later report `${#X[@]}` of a declared-but-unassigned array as an unbound
# variable, while macOS's /bin/bash 3.2 does not.
declare -a C_TITLE=() C_DESC=() C_DEST=() C_SRC=()  # content: title + description + install dest + source dir
declare -a A_GROUP=()                   # apps: plugin name to nest under ("" = top level)
declare -a C_PROVIDER_ROOTS=()          # content roots laid out at final install paths for provider scans
declare -a PT_NAME=() PT_TITLE=()       # product display titles: bundle name -> title
declare -a S_TITLE=() S_DIR=()          # app script directories: title -> directory
declare -a PS_KIND=() PS_TITLE=() PS_DIR=() PS_MATCHED=()  # plugin script directories

while [[ $# -gt 0 ]]; do
  case "$1" in
    --name) NAME="$2"; shift 2;;
    --version) VERSION="$2"; shift 2;;
    --sign-identity) APP_ID="$2"; shift 2;;
    --installer-identity) INST_ID="$2"; shift 2;;
    --out) OUT="$2"; shift 2;;
    --architectures) HOST_ARCHITECTURES="$2"; shift 2;;
    --no-notarize) NOTARIZE=0; shift;;
    --keep-symbols) KEEP_SYMBOLS=1; shift;;
    --signed-payload-manifest) SIGNED_PAYLOAD_MANIFEST="$2"; shift 2;;
    --allow-unverified-aax-wrap) ALLOW_UNVERIFIED_AAX_WRAP=1; shift;;
    --plugin) P_KIND+=("$2"); P_PATH+=("$3"); shift 3;;
    --product-title) PT_NAME+=("$2"); PT_TITLE+=("$3"); shift 3;;
    --uninstaller-in) UNINSTALL_IN="$2"; shift 2;;
    --welcome) WELCOME_FILE="$2"; shift 2;;
    --license) LICENSE_FILE="$2"; shift 2;;
    --readme) README_FILE="$2"; shift 2;;
    --conclusion) CONCLUSION_FILE="$2"; shift 2;;
    --app)
      A_TITLE+=("$2"); A_PATH+=("$3"); A_GROUP+=("")
      if [[ "${4:-}" == --* || -z "${4:-}" ]]; then A_ENT+=(""); shift 3; else A_ENT+=("$4"); shift 4; fi;;
    --app-for)
      A_GROUP+=("$2"); A_TITLE+=("$3"); A_PATH+=("$4")
      if [[ "${5:-}" == --* || -z "${5:-}" ]]; then A_ENT+=(""); shift 4; else A_ENT+=("$5"); shift 5; fi;;
    --app-scripts) S_TITLE+=("$2"); S_DIR+=("$3"); shift 3;;
    --plugin-scripts)
      PS_KIND+=("$2"); PS_TITLE+=("$3"); PS_DIR+=("$4"); PS_MATCHED+=(0); shift 4;;
    --content) C_TITLE+=("$2"); C_DESC+=("$3"); C_DEST+=("$4"); C_SRC+=("$5"); shift 5;;
    *) echo "unknown arg: $1" >&2; exit 2;;
  esac
done
[[ -n "$NAME" && -n "$VERSION" && -n "$APP_ID" && -n "$INST_ID" && -n "$OUT" ]] || {
  echo "missing required args (--name --version --sign-identity --installer-identity --out)" >&2; exit 2; }
if [[ -z "$HOST_ARCHITECTURES" ]]; then
  case "$(uname -m)" in
    arm64|aarch64) HOST_ARCHITECTURES="arm64" ;;
    x86_64|amd64) HOST_ARCHITECTURES="x86_64" ;;
    *) echo "unsupported installer host architecture: $(uname -m)" >&2; exit 2 ;;
  esac
fi
[[ "$HOST_ARCHITECTURES" =~ ^(arm64|x86_64)(,(arm64|x86_64))*$ ]] || {
  echo "invalid --architectures: $HOST_ARCHITECTURES" >&2; exit 2; }

UNINSTALL_IN="${UNINSTALL_IN:-}"
WELCOME_FILE="${WELCOME_FILE:-}"; LICENSE_FILE="${LICENSE_FILE:-}"
README_FILE="${README_FILE:-}"; CONCLUSION_FILE="${CONCLUSION_FILE:-}"

# Freeze every distribution input in a private staging tree before inspecting,
# signing, or packaging it.  The caller's build output is evidence and may be
# reused for a retry, so no release operation is allowed to mutate it in place.
# Content is staged too because a generic content component can carry a Vellum
# provider bundle just like a plug-in or standalone app can.
STAGE="$(mktemp -d)"; mkdir -p "$OUT" "$STAGE/comp" "$STAGE/input"
trap 'rm -rf "$STAGE"' EXIT   # clean the staging tree on any exit (success, error, signal)
stage_distribution_inputs() {
  local _src _dest _i
  for (( _i=0; _i<${#P_PATH[@]}; _i++ )); do
    _src="${P_PATH[$_i]}"
    [[ -d "$_src" ]] || { echo "missing: $_src" >&2; exit 2; }
    _dest="$STAGE/input/plugins/$_i/$(basename "$_src")"
    mkdir -p "$(dirname "$_dest")"
    ditto --norsrc "$_src" "$_dest" || {
      echo "error: could not stage plug-in input: $_src" >&2; exit 2; }
    P_PATH[$_i]="$_dest"
  done
  for (( _i=0; _i<${#A_PATH[@]}; _i++ )); do
    _src="${A_PATH[$_i]}"
    [[ -d "$_src" ]] || { echo "missing: $_src" >&2; exit 2; }
    _dest="$STAGE/input/apps/$_i/$(basename "$_src")"
    mkdir -p "$(dirname "$_dest")"
    ditto --norsrc "$_src" "$_dest" || {
      echo "error: could not stage app input: $_src" >&2; exit 2; }
    A_PATH[$_i]="$_dest"
  done
  for (( _i=0; _i<${#C_SRC[@]}; _i++ )); do
    _src="${C_SRC[$_i]}"
    [[ -d "$_src" ]] || { echo "missing: $_src" >&2; exit 2; }
    _dest="$STAGE/input/content/$_i"
    mkdir -p "$_dest"
    ditto --norsrc "$_src/." "$_dest/" || {
      echo "error: could not stage content input: $_src" >&2; exit 2; }
    C_SRC[$_i]="$_dest"
    validate_install_destination "${C_DEST[$_i]}"
    _provider_root="$STAGE/input/content-context/$_i"
    mkdir -p "$_provider_root${C_DEST[$_i]}"
    ditto --norsrc "$_dest/." "$_provider_root${C_DEST[$_i]}/" || {
      echo "error: could not prepare content provider scan root: $_src" >&2; exit 2; }
    C_PROVIDER_ROOTS+=("$_provider_root")
  done
}
validate_install_destination() {
  local destination="$1" part
  [[ "$destination" == /* && "$destination" != *$'\n'* ]] || {
    echo "error: install destination must be an absolute path: $destination" >&2
    exit 2
  }
  IFS='/' read -r -a _destination_parts <<< "$destination"
  for (( _destination_index=0; _destination_index<${#_destination_parts[@]}; _destination_index++ )); do
    part="${_destination_parts[$_destination_index]}"
    [[ "$_destination_index" == 0 || ( -n "$part" && "$part" != "." && "$part" != ".." ) ]] || {
      echo "error: install destination contains an unsafe path component: $destination" >&2
      exit 2
    }
  done
}

stage_distribution_inputs

# Verify frozen plug-in and app provider bytes before codesign replaces their
# original signatures. Generic content is verified after it is copied to its
# final install-relative component root, where bundle identity is known.
# The original content inputs remain in ${C_SRC[@]+"${C_SRC[@]}"}; provider
# scans use the parallel context roots so scratch-directory names cannot affect
# bundle detection.
python3 "$HERE/combined_installer_payload.py" verify-vellum-provider \
  "$ROOT/pulp.lock" "$HOST_ARCHITECTURES" -- \
  ${P_PATH[@]+"${P_PATH[@]}"} \
  ${A_PATH[@]+"${A_PATH[@]}"} \
  ${C_PROVIDER_ROOTS[@]+"${C_PROVIDER_ROOTS[@]}"}

for _distribution_input in \
    ${P_PATH[@]+"${P_PATH[@]}"} \
    ${A_PATH[@]+"${A_PATH[@]}"}; do
  [[ -e "$_distribution_input" ]] || continue
  # A PULP_DEV_SHARED_UI build links its modules against
  # libpulp-dev-shared-ui.<version>.dylib inside the build tree, so it loads
  # only on the machine that built it. Its install name is in the runtime and
  # in every linked module's load commands. A read error also refuses.
  _dev_shared_rc=0
  _dev_shared="$(LC_ALL=C grep -R -l -a -F -- 'libpulp-dev-shared-ui.' "$_distribution_input" 2>/dev/null)" \
    || _dev_shared_rc=$?
  if [[ -n "$_dev_shared" || "$_dev_shared_rc" -gt 1 ]]; then
    echo "[installer] ERROR: development-only dev-shared build (PULP_DEV_SHARED_UI=ON) found in $_distribution_input (${_dev_shared%%$'\n'*}); rebuild with \`pulp build\` before packaging, signing, or notarizing" >&2
    exit 1
  fi
done

# Control-shipping manifests and scan reports are build evidence, not Mach-O
# subcomponents, and Apple reserves Contents/MacOS for code: JSON there makes
# codesign report an unsigned subcomponent. The build writes them to
# Contents/Resources, where the signature seals them; a bundle that still has
# them beside its binary was built by an older SDK (or copied from one).
# Nested bundles (an AUv3 host app's extension and framework) are searched too;
# anywhere outside a Resources directory is a code directory to codesign.
for _distribution_input in \
    ${P_PATH[@]+"${P_PATH[@]}"} \
    ${A_PATH[@]+"${A_PATH[@]}"}; do
  [[ -d "$_distribution_input" ]] || continue
  _legacy_evidence="$(find "$_distribution_input" -type f \
    \( -name "*.inspector-capabilities.json" \
       -o -name "*.control-shipping.json" \
       -o -name "*.control-shipping-report.json" \) \
    -not -path "*/Resources/*" -print -quit)"
  if [[ -n "$_legacy_evidence" ]]; then
    echo "[installer] ERROR: $_distribution_input carries control evidence outside Resources (${_legacy_evidence#"$_distribution_input/"}); rebuild it with this SDK, which writes it to Contents/Resources (a code directory must hold only code to be signed)" >&2
    exit 1
  fi
done

# Re-read the frozen providers after all pre-signing scans. This catches a
# staging-side mutation before any release tool runs; final per-component scans
# below bind the check again after signing and preparation.
python3 "$HERE/combined_installer_payload.py" verify-vellum-provider \
  "$ROOT/pulp.lock" "$HOST_ARCHITECTURES" -- \
  ${P_PATH[@]+"${P_PATH[@]}"} \
  ${A_PATH[@]+"${A_PATH[@]}"} \
  ${C_PROVIDER_ROOTS[@]+"${C_PROVIDER_ROOTS[@]}"}

if [[ -f ~/.config/pulp/secrets/keychain.env ]]; then
  source ~/.config/pulp/secrets/keychain.env
fi

# Non-interactive signing preflight — reuse the codified `pulp ship doctor` setup
# (ensure_signing_ready.sh, the SAME script `pulp ship sign` runs) so a fresh
# agent / SSH / CI session gets the dedicated signing keychain created, unlocked,
# its inactivity auto-lock disabled, added to the search list, and authorized for
# codesign via set-key-partition-list — all from the stored secret. Without it,
# `codesign -s <hash>` falls through to the LOCKED login keychain and pops a GUI
# password dialog an unattended sign can't answer; worse, that dialog asks for the
# *dedicated* keychain's stored password, not the user's login password, so a
# login password is rejected. Single source of truth — no inline keychain juggling
# here, and it covers the fresh-machine case (keychain/.p12 not yet imported) too.
_self_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[[ -x "$_self_dir/ensure_signing_ready.sh" ]] || {
  echo "[installer] ERROR: unattended signing preflight is missing; refusing to invoke codesign" >&2
  exit 1
}
if ! "$_self_dir/ensure_signing_ready.sh" --quiet; then
  echo "[installer] ERROR: unattended signing preflight failed; refusing to invoke codesign. Run 'pulp ship doctor'." >&2
  exit 1
fi
echo "[installer] signing keychain ready (timestamped pulp ship doctor probe passed)"

# Sign every Contents/Frameworks/*.framework in $1 inside-out: XPC services
# (keeping their own entitlements), nested apps (Sparkle's Updater.app), helper
# executables in the version directory (Sparkle's Autoupdate), then the
# framework itself. Sparkle documents this order for Developer ID re-signing.
sign_embedded_frameworks() {  # $1=bundle
  local _frameworks="$1/Contents/Frameworks"
  [[ -d "$_frameworks" ]] || return 0
  local fw
  while IFS= read -r -d '' fw; do
    # Versions/Current is a symlink; `find -H` below follows it as a starting
    # point (plain `find` would list the link itself and nothing inside it).
    local vdir="$fw"
    [[ -d "$fw/Versions/Current" ]] && vdir="$fw/Versions/Current"
    local fw_name
    fw_name="$(basename "$fw" .framework)"
    if [[ -d "$vdir/XPCServices" ]]; then
      local xpc
      while IFS= read -r -d '' xpc; do
        echo "  signing framework XPC service: ${xpc#"$1/"}"
        codesign --force --options runtime --timestamp --preserve-metadata=entitlements \
          -s "$APP_ID" "$xpc"
      done < <(find "$vdir/XPCServices" -mindepth 1 -maxdepth 1 -name "*.xpc" -print0)
    fi
    local nested_app
    while IFS= read -r -d '' nested_app; do
      echo "  signing framework helper app: ${nested_app#"$1/"}"
      codesign --force --options runtime --timestamp -s "$APP_ID" "$nested_app"
    done < <(find -H "$vdir" -mindepth 1 -maxdepth 1 -name "*.app" -print0)
    local helper
    while IFS= read -r -d '' helper; do
      [[ "$(basename "$helper")" == "$fw_name" ]] && continue
      file -b "$helper" 2>/dev/null | grep -q "Mach-O" || continue
      echo "  signing framework helper: ${helper#"$1/"}"
      codesign --force --options runtime --timestamp -s "$APP_ID" "$helper"
    done < <(find -H "$vdir" -mindepth 1 -maxdepth 1 -type f -perm +111 -print0)
    echo "  signing framework: ${fw#"$1/"}"
    codesign --force --options runtime --timestamp -s "$APP_ID" "$fw"
    codesign --verify --deep --strict "$fw"
  done < <(find "$_frameworks" -mindepth 1 -maxdepth 1 -name "*.framework" -print0)
}

deep_sign() {  # $1=bundle  $2=entitlements(optional)
  local b="$1" ent="${2:-}"
  # An ABSOLUTE rpath in anything the bundle carries is a build-machine leak,
  # and it fails in two different ways that both look like a broken feature
  # rather than a packaging mistake. Where the path is missing, dyld reports
  # "Library not loaded" and the helper dies. Where it EXISTS -- any machine
  # that has also built the framework, which is precisely who tests a build --
  # dyld loads that copy instead, its signature carries a different Team ID
  # from this notarized bundle, and the kernel refuses the mapping. The second
  # case cannot be fixed by shipping the library alongside: the bundled copy is
  # never consulted while an absolute rpath still resolves.
  #
  # Checked here because this runs AFTER every helper has been staged. A
  # relocatability check that runs at link time cannot see a tool copied in
  # afterwards, which is how one shipped.
  local _leaked=0
  while IFS= read -r -d '' _macho; do
    file -b "$_macho" 2>/dev/null | grep -q "Mach-O" || continue
    while read -r _rp; do
      [[ "$_rp" == /* ]] || continue
      echo "  ABSOLUTE rpath in ${_macho#"$b/"}: $_rp" >&2
      _leaked=1
    done < <(otool -l "$_macho" 2>/dev/null |
             awk '/LC_RPATH/ {f=1; next} f && $1 == "path" {print $2; f=0}')
  done < <(find "$b" -type f -perm +111 -not -name "*.sh" -print0 2>/dev/null || true)
  if [[ "$_leaked" -ne 0 ]]; then
    echo "error: $b carries an absolute rpath; it will not run off this machine." >&2
    exit 2
  fi
  # Contents/lib too: a staged helper's rpath can point outside MacOS/, and an
  # unsigned dylib anywhere in the bundle fails notarization.
  for _libdir in "$b/Contents/MacOS" "$b/Contents/lib" "$b/Contents/Frameworks" "$b/Contents/Helpers"; do
    [[ -d "$_libdir" ]] || continue
    find "$_libdir" -name "*.dylib" -print0 2>/dev/null | while IFS= read -r -d '' d; do
      codesign --force --options runtime --timestamp -s "$APP_ID" "$d"; done
  done
  # Embedded FRAMEWORKS (Sparkle.framework from pulp_add_sparkle, or any other
  # Contents/Frameworks/*.framework). Their nested code must be signed inside-out
  # with this identity and the hardened runtime before the framework, and the
  # framework before the app: notarization rejects an ad hoc or third-party
  # signature anywhere in the archive, and signing the app without --deep never
  # reaches inside a framework.
  sign_embedded_frameworks "$b"
  # Helper EXECUTABLES the app carries (a CLI tool staged into Resources, a
  # sidecar in MacOS/ that is not the main binary). Signing the bundle does not
  # sign them, and notarization rejects the whole archive when it finds one:
  #
  #   The binary is not signed with a valid Developer ID certificate
  #   The signature does not include a secure timestamp
  #   The executable does not have the hardened runtime enabled
  #
  # naming a path inside Contents/Resources. They must be signed BEFORE the
  # bundle, or sealing captures an unsigned nested binary.
  # Only search directories that exist: `find` on a missing path exits nonzero,
  # and under `set -euo pipefail` that aborts the whole build for a bundle that
  # simply has no Resources directory.
  local _scan=()
  [[ -d "$b/Contents/Resources" ]] && _scan+=("$b/Contents/Resources")
  [[ -d "$b/Contents/MacOS" ]] && _scan+=("$b/Contents/MacOS")
  # Some products carry capture/preview helpers under Contents/Helpers.
  # These are nested app bundles and must be signed before the containing
  # plugin/app, just like helpers under Resources.  Leaving this directory out
  # produces a package that builds successfully but is rejected by notarization.
  [[ -d "$b/Contents/Helpers" ]] && _scan+=("$b/Contents/Helpers")
  # The bundle's CFBundleExecutable is signed as part of the outer bundle. Do
  # not sign it once as a nested helper first: `codesign` interprets adjacent
  # `<executable>.*` evidence files as subcomponents when handed the bare Mach-O
  # path, even though those JSON files are ordinary sealed bundle resources.
  # This applies to plugin bundles as well as apps, so deriving the executable
  # from a hard-coded `.app` suffix is insufficient.
  local _main_exec=""
  if [[ -f "$b/Contents/Info.plist" ]]; then
    _main_exec="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' \
      "$b/Contents/Info.plist" 2>/dev/null || true)"
  fi
  if [[ -z "$_main_exec" ]]; then
    local _bundle_leaf
    _bundle_leaf="$(basename "$b")"
    _main_exec="${_bundle_leaf%.*}"
  fi
  { [[ ${#_scan[@]} -gt 0 ]] &&
      find "${_scan[@]}" -type f -perm +111 \
           -not -name "*.dylib" -not -name "*.sh" -print0 2>/dev/null || true; } |
    while IFS= read -r -d '' x; do
      # Mach-O only: a shell script or a data file with the execute bit is not
      # something codesign should be handed.
      if file -b "$x" 2>/dev/null | grep -q "Mach-O"; then
        [[ "$x" == "$b/Contents/MacOS/$_main_exec" ]] && continue
        if [[ "$(basename "$x")" == node ]]; then
          # Preserve the official Node Foundation hardened-runtime signature
          # and its V8 JIT entitlements. Generic Developer-ID re-signing here
          # produces a valid-looking executable that fails during capture.
          codesign --verify --strict --verbose=2 "$x"
          codesign -d --entitlements :- "$x" 2>/dev/null \
            | grep -q 'com.apple.security.cs.allow-jit' \
            || { echo "error: bundled Node JIT entitlement missing" >&2; exit 2; }
          echo "  preserving verified Node runtime signature: ${x#"$b/"}"
          continue
        fi
        echo "  signing nested executable: ${x#"$b/"}"
        codesign --force --options runtime --timestamp -s "$APP_ID" "$x"
      fi
    done
  if [[ -n "$ent" ]]; then codesign --force --options runtime --timestamp --entitlements "$ent" -s "$APP_ID" "$b"
  else codesign --force --options runtime --timestamp -s "$APP_ID" "$b"; fi
  # codesign can restore com.apple.provenance on every file in the bundle.
  # pkgbuild serializes that xattr as AppleDouble members, even after ditto
  # omitted source metadata, so clear source xattrs after signing and before
  # the final verification/package step. The code signature is embedded.
  if command -v xattr >/dev/null 2>&1; then xattr -rc "$b"; fi
  codesign --verify --deep --strict "$b"
  [[ -f "$VALIDATOR" ]] && python3 "$VALIDATOR" "$b" --strict
}

# An AAX bundle is signed by PACE's wraptool, which wraps the main executable
# and seals the bundle under the Developer ID identity in one step; Pro Tools
# refuses an AAX that is merely codesigned. Re-running codesign --force here
# would strip that wrap and ship a plugin Pro Tools will not load, so an aax
# plugin arrives already signed and is only VERIFIED: Apple's seal, PACE's wrap
# by wraptool, and the same relocatability check every other bundle passes.
# Any failure refuses the package; nothing re-signs. Without wraptool the wrap
# cannot be checked, and a merely codesigned AAX would ship as if it were
# shippable, so that refuses too unless --allow-unverified-aax-wrap says the
# caller accepts an unverified wrap.
verify_presigned_aax() {
  local b="$1"
  echo "  verifying pre-signed AAX (not re-signed): $(basename "$b")"
  codesign --verify --deep --strict "$b" || {
    echo "error: $b is not signed; wrap and sign it with wraptool before packaging" >&2
    exit 2
  }
  local wraptool="${PULP_AAX_WRAPTOOL:-/Applications/PACEAntiPiracy/Eden/Fusion/Versions/6/bin/wraptool}"
  if [[ -x "$wraptool" ]]; then
    if ! "$wraptool" verify -i "$b"; then
      if [[ "$ALLOW_UNVERIFIED_AAX_WRAP" == 1 ]]; then
        echo "  warning: AAX has a valid Apple signature but no PACE copy-protection wrap; continuing (--allow-unverified-aax-wrap)" >&2
      else
        echo "error: $b fails wraptool verify; Pro Tools will not load it" >&2
        exit 2
      fi
    fi
  elif [[ "$ALLOW_UNVERIFIED_AAX_WRAP" == 1 ]]; then
    echo "  warning: wraptool not installed; PACE wrap NOT verified for $(basename "$b") (--allow-unverified-aax-wrap)" >&2
  else
    echo "error: cannot verify the PACE wrap of $b: wraptool not found at $wraptool." >&2
    echo "  Install PACE's tooling or point PULP_AAX_WRAPTOOL at wraptool; pass" >&2
    echo "  --allow-unverified-aax-wrap only to package it without that check." >&2
    exit 2
  fi
  [[ -f "$VALIDATOR" ]] && python3 "$VALIDATOR" "$b" --strict
}

clear_bundle_xattrs() {
  if command -v xattr >/dev/null 2>&1; then xattr -rc "$1"; fi
}

plugin_dir() { case "$1" in
    au) echo /Library/Audio/Plug-Ins/Components;; vst3) echo /Library/Audio/Plug-Ins/VST3;;
    clap) echo /Library/Audio/Plug-Ins/CLAP;;
    aax) echo "/Library/Application Support/Avid/Audio/Plug-Ins";;
    *) echo "bad plugin kind: $1" >&2; exit 2;; esac; }

# pkgbuild's --component mode has no filter support. Build every component from
# an install tree instead, so metadata sidecars are excluded consistently.
declare -a APPLEDOUBLE_FILTER_ARGS=(
  --filter '(^|/)\._.*$'
  --filter '(^|/)\.DS_Store$'
  --filter '(^|/)(\.svn|CVS)(/|$)'
)

xml_escape() {  # escape XML metacharacters so titles/descriptions with & < > " ' stay valid
  local s="$1"
  s="${s//&/&amp;}"; s="${s//</&lt;}"; s="${s//>/&gt;}"
  s="${s//\"/&quot;}"; s="${s//\'/&apos;}"
  printf '%s' "$s"
}

CHOICES=""; DEFS=""; REFS=""; APP_LINES=""
# Nested-app bookkeeping. Initialized because `set -u` is on and an installer
# built with no --app-for would otherwise abort on the first unset expansion.
APP_GROUP_LINES=""    # one "pluginName<TAB>choiceId" line per nested app
APP_TOP_LINES=""      # <line> elements for ungrouped apps
REQUIRED_APP_IDS=""   # choice ids to mark non-deselectable
UNINSTALL_PLACED=0    # did --uninstaller-in match an app we actually shipped?
# A choice with a real payload. $1=unique choice-id  $2=title  $3=desc  $4=pkgfile
add_ref() {
  local title desc; title="$(xml_escape "$2")"; desc="$(xml_escape "$3")"
  DEFS="$DEFS<choice id=\"$1\" title=\"$title\" description=\"$desc\"><pkg-ref id=\"com.pulp.$NAME.$1.pkg\"/></choice>"
  REFS="$REFS<pkg-ref id=\"com.pulp.$NAME.$1.pkg\" version=\"$VERSION\">$4</pkg-ref>"
}
# Plugin bundles are grouped by plugin name so the installer can nest formats
# under each plugin. Keying packages by plugin+format (not by format alone) is
# what makes a multi-plugin installer work at all -- otherwise every plugin's AU
# package shares one identifier and only the last survives. IDs use the plugin's
# first-seen index rather than a lossy name slug: "Foo-Bar" and "Foo Bar" must
# remain distinct products. macOS ships bash 3.2 (no associative arrays), so a
# small indexed-array lookup assigns each plugin its stable index.
PLUGIN_NAMES=()
PLUGIN_ENTRIES=""    # one "pluginIndex<TAB>pluginName<TAB>choiceId" line per format
# Release provenance captured after the source bundle has been signed.  These
# hashes are the guard against the failure mode where pkgbuild/productbuild
# silently packages a different bundle than the signed source bundle.
declare -a P_PAYLOAD_BUNDLE=() P_PAYLOAD_DIR=() P_PAYLOAD_EXECUTABLE=() P_PAYLOAD_SHA256=() P_PAYLOAD_DIGEST=() P_PAYLOAD_PACKAGE=() P_PAYLOAD_ID=() P_PAYLOAD_CHOICE=()
# Every component, including generic content, is bound to its private staged
# root and package receipt. The archive gate below compares all of them.
declare -a P_COMPONENT_ROOT=() P_COMPONENT_PACKAGE=() P_COMPONENT_ID=()
# Private component roots whose signed bytes will be packaged. The optional
# manifest is generated from these roots rather than from caller-owned inputs.
declare -a SIGNED_PAYLOAD_ROOTS=()

# The helper enumerates literal names and propagates read/traversal failures.
# Pass the exact pkgbuild exclusion arguments so signed metadata sidecars do
# not make the source manifest differ from the intentionally filtered payload.
bundle_payload_digest() {
  python3 "$HERE/combined_installer_payload.py" digest "$1" "${APPLEDOUBLE_FILTER_ARGS[@]}"
}

bundle_executable_path() {  # $1=bundle; prints the exact signed executable
  local bundle="$1" name
  name="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$bundle/Contents/Info.plist" 2>/dev/null)" || {
    echo "error: cannot read CFBundleExecutable from $bundle" >&2
    return 1
  }
  [[ -n "$name" ]] || { echo "error: empty CFBundleExecutable in $bundle" >&2; return 1; }
  local executable="$bundle/Contents/MacOS/$name"
  [[ -f "$executable" ]] || {
    echo "error: bundle executable is missing: $executable" >&2
    return 1
  }
  printf '%s\n' "$executable"
}

record_bundle_payload_identity() {  # bundle, install directory, package filename, choice id
  local bundle="$1" executable sha digest
  executable="$(bundle_executable_path "$bundle")" || exit 2
  sha="$(shasum -a 256 "$executable" | awk '{print $1}')" || exit 2
  [[ "$sha" =~ ^[0-9a-fA-F]{64}$ ]] || {
    echo "error: unable to hash signed bundle executable: $executable" >&2
    exit 2
  }
  digest="$(bundle_payload_digest "$bundle")" || exit 2
  [[ "$digest" =~ ^[0-9a-fA-F]{64}$ ]] || {
    echo "error: unable to digest signed bundle: $bundle" >&2
    exit 2
  }
  P_PAYLOAD_BUNDLE+=("$(basename "$bundle")")
  P_PAYLOAD_DIR+=("$2")
  P_PAYLOAD_PACKAGE+=("$3")
  P_PAYLOAD_ID+=("com.pulp.$NAME.$4.pkg")
  P_PAYLOAD_CHOICE+=("$4")
  P_PAYLOAD_EXECUTABLE+=("$(basename "$executable")")
  P_PAYLOAD_SHA256+=("$sha")
  P_PAYLOAD_DIGEST+=("$digest")
  echo "  source payload identity: $(basename "$bundle")/$(basename "$executable") sha256=$sha bundle-digest=$digest"
}

verify_product_payload_identities() {
  # Expand the unsigned product before productsign.  Verifying the unsigned
  # archive is intentional: productsign only wraps the archive and cannot fix
  # a stale component payload. Match the package's actual installed path as
  # well as the executable, so correct bytes in the wrong directory fail.
  local archive="$1" expanded="$STAGE/expanded-product" i bundle install_dir executable expected digest
  local component candidate match got packaged_digest
  [[ "${#P_COMPONENT_ROOT[@]}" -gt 0 ]] || return 0
  # pkgutil --expand-full requires a destination that does not already exist.
  # Do not pre-create it: the real macOS tool rejects an existing directory,
  # while a permissive test double would otherwise hide that release failure.
  pkgutil --expand-full "$archive" "$expanded" >/dev/null || {
    echo "error: pkgutil could not expand product archive for payload verification" >&2
    exit 2
  }
  actual_components=()
  while IFS= read -r component_path; do
    actual_components+=("$(basename "$component_path")")
  done < <(find "$expanded" -mindepth 1 -maxdepth 1 -type d -name '*.pkg' -print | sort)
  expected_components=()
  while IFS= read -r component_path; do
    expected_components+=("$component_path")
  done < <(printf '%s\n' "${P_COMPONENT_PACKAGE[@]}" | sort)
  [[ "${actual_components[*]}" == "${expected_components[*]}" ]] || {
    echo "error: product archive component inventory mismatch" >&2
    echo "  expected: ${expected_components[*]}" >&2
    echo "  archive:  ${actual_components[*]}" >&2
    exit 2
  }
  for ((i=0; i<${#P_PAYLOAD_BUNDLE[@]}; i++)); do
    bundle="${P_PAYLOAD_BUNDLE[$i]}"; executable="${P_PAYLOAD_EXECUTABLE[$i]}"
    install_dir="${P_PAYLOAD_DIR[$i]}"
    expected="${P_PAYLOAD_SHA256[$i]}"
    digest="${P_PAYLOAD_DIGEST[$i]}"
    # The selected choice must reference this exact component and receipt at /.
    # The helper rejects linked ancestors before any file is opened.
    python3 "$HERE/combined_installer_payload.py" component -- "$expanded" \
      "${P_PAYLOAD_PACKAGE[$i]}" "${P_PAYLOAD_ID[$i]}" "${P_PAYLOAD_CHOICE[$i]}" \
      "$install_dir" "$bundle" "$executable" || exit 2
    component="$expanded/${P_PAYLOAD_PACKAGE[$i]}"
    candidate="$component/Payload$install_dir/$bundle"
    match="$candidate/Contents/MacOS/$executable"
    got="$(shasum -a 256 "$match" | awk '{print $1}')"
    [[ "$got" == "$expected" ]] || {
      echo "error: packaged payload hash mismatch for $bundle/$executable" >&2
      echo "  source:  $expected" >&2
      echo "  archive: $got ($match)" >&2
      exit 2
    }
    packaged_digest="$(bundle_payload_digest "$candidate")"
    [[ "$packaged_digest" == "$digest" ]] || {
      echo "error: packaged bundle digest mismatch for $bundle" >&2
      echo "  source:  $digest" >&2
      echo "  archive: $packaged_digest ($match)" >&2
      exit 2
    }
    echo "  verified packaged payload: $bundle/$executable sha256=$got bundle-digest=$packaged_digest"
  done
  # Generic components have no bundle executable to bind, so compare their
  # complete extracted payload and PackageInfo after the bundle-specific gates.
  # This keeps the established executable diagnostics while covering
  # content-only and mixed installers.
  for ((i=0; i<${#P_COMPONENT_ROOT[@]}; i++)); do
    # Put option-like filter arguments before `--` so component package names
    # beginning with `--` remain literal positional values.  argparse honors
    # the terminator and passes the expanded archive identity through intact.
    python3 "$HERE/combined_installer_payload.py" payload \
      "${APPLEDOUBLE_FILTER_ARGS[@]}" -- "$expanded" \
      "${P_COMPONENT_PACKAGE[$i]}" "${P_COMPONENT_ID[$i]}" \
      "${P_COMPONENT_ROOT[$i]}" || exit 2
  done
}
# ── Installer panes ─────────────────────────────────────────────────────────
# Welcome / licence / read-me / conclusion. productbuild resolves these by
# BASENAME inside --resources, so each file is staged there under its own name;
# passing a path in the XML silently shows a blank pane.
PANES=""; RESOURCE_ARGS=""
stage_pane() {  # $1=element  $2=source file
  [[ -n "$2" ]] || return 0
  [[ -f "$2" ]] || { echo "missing $1 file: $2" >&2; exit 2; }
  mkdir -p "$STAGE/resources"
  cp "$2" "$STAGE/resources/$(basename "$2")"
  PANES="$PANES<$1 file=\"$(basename "$2")\"/>"
  RESOURCE_ARGS=1
}
stage_pane welcome    "$WELCOME_FILE"
stage_pane license    "$LICENSE_FILE"
stage_pane readme     "$README_FILE"
stage_pane conclusion "$CONCLUSION_FILE"

# ── Uninstall manifest ──────────────────────────────────────────────────────
# Computed up front, before anything is signed or staged, because the manifest
# has to be INSIDE the app before that app is signed and packaged — an app
# modified after signing has a broken signature.
#
# Every install path here is derived from the same rules the loops below use,
# so the manifest describes what the installer actually does rather than what
# someone believed it did.
MANIFEST_TEXT="# Generated by build_combined_installer.sh — do not edit.
product: $NAME
version: $VERSION
"
for ((i=0; i<${#P_KIND[@]}; i++)); do
  MANIFEST_TEXT="${MANIFEST_TEXT}path: $(plugin_dir "${P_KIND[$i]}")/$(basename "${P_PATH[$i]}")
"
done
for ((i=0; i<${#A_PATH[@]}; i++)); do
  MANIFEST_TEXT="${MANIFEST_TEXT}path: /Applications/$(basename "${A_PATH[$i]}")
"
done
for ((i=0; i<${#C_DEST[@]}; i++)); do
  # Content installs a directory's CONTENTS into a destination, so the
  # destination itself is not ours to delete — only what we put in it.
  for entry in "${C_SRC[$i]}"/*; do
    [[ -e "$entry" ]] || continue
    MANIFEST_TEXT="${MANIFEST_TEXT}path: ${C_DEST[$i]}/$(basename "$entry")
"
  done
done

# Receipt identifiers, derived from the same id rules the loops use below. The
# duplication is checked rather than trusted: after every component is built,
# each receipt named here must appear in REFS, and the build fails if one does
# not. Otherwise a change to an id rule would silently leave the uninstaller
# unable to forget a receipt it was supposed to own.
slug_of() { echo "$1" | tr ' A-Z' '-a-z' | tr -cd 'a-z0-9-'; }
MANIFEST_RECEIPTS=""
_seen_names=""
for ((i=0; i<${#P_KIND[@]}; i++)); do
  _pn="$(basename "${P_PATH[$i]}")"; _pn="${_pn%.*}"
  _idx=-1; _j=0
  for _n in $_seen_names; do [[ "$_n" == "${_pn// /_}" ]] && _idx="$_j"; _j=$((_j+1)); done
  if [[ "$_idx" -lt 0 ]]; then _idx="$_j"; _seen_names="$_seen_names ${_pn// /_}"; fi
  MANIFEST_RECEIPTS="${MANIFEST_RECEIPTS}receipt: com.pulp.$NAME.plugin-${_idx}-${P_KIND[$i]}.pkg
"
done
for ((i=0; i<${#A_TITLE[@]}; i++)); do
  MANIFEST_RECEIPTS="${MANIFEST_RECEIPTS}receipt: com.pulp.$NAME.$(slug_of "${A_TITLE[$i]}").pkg
"
done
for ((i=0; i<${#C_TITLE[@]}; i++)); do
  MANIFEST_RECEIPTS="${MANIFEST_RECEIPTS}receipt: com.pulp.$NAME.content-$(slug_of "${C_TITLE[$i]}").pkg
"
done
MANIFEST_TEXT="${MANIFEST_TEXT}${MANIFEST_RECEIPTS}"

for ((i=0; i<${#PS_KIND[@]}; i++)); do
  case "${PS_KIND[$i]}" in
    au|vst3|clap|aax) ;;
    *) echo "invalid plugin script format: ${PS_KIND[$i]}" >&2; exit 2;;
  esac
  [[ -n "${PS_TITLE[$i]}" ]] || {
    echo "plugin script title must not be empty" >&2; exit 2; }
  [[ -d "${PS_DIR[$i]}" ]] || {
    echo "missing plugin scripts dir: ${PS_DIR[$i]}" >&2; exit 2; }
  for hook in preinstall postinstall; do
    if [[ -f "${PS_DIR[$i]}/$hook" && ! -x "${PS_DIR[$i]}/$hook" ]]; then
      echo "plugin scripts/$hook is not executable — it would ship and never run" >&2
      exit 2
    fi
  done
done

# Ship a copy of an au/vst3/clap bundle whose main executable has its local
# symbols stripped, so the build output keeps them for debugging and nm-based
# checks. A dSYM of the unstripped executable is written to $OUT/symbols/<kind>
# first; it keeps every stripped symbol under the UUID the shipped copy carries,
# so crash reports from the installed plug-in still symbolicate. Stripping
# precedes signing: deep_sign then seals the copy. An aax is already
# PACE-wrapped and is never modified.
stage_stripped_plugin() {  # $1=kind  $2=bundle; prints the path to package
  local b="$2" exe dest
  exe="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' \
    "$b/Contents/Info.plist" 2>/dev/null || true)"
  [[ -n "$exe" ]] || { exe="$(basename "$b")"; exe="${exe%.*}"; }
  if [[ "$KEEP_SYMBOLS" == 1 || ! -f "$b/Contents/MacOS/$exe" ]] ||
     ! file -b "$b/Contents/MacOS/$exe" 2>/dev/null | grep -q "Mach-O"; then
    printf '%s\n' "$b"; return 0
  fi
  dest="$STAGE/plugins/$1/$(basename "$b")"
  mkdir -p "$(dirname "$dest")"
  # Resource forks and Finder metadata become AppleDouble `._*` members when
  # pkgbuild serializes a bundle. Code signatures are embedded in the bundle,
  # so dropping source metadata here keeps the staged payload portable without
  # changing the signed code.
  ditto --norsrc "$b" "$dest" || { echo "error: could not stage $b" >&2; return 2; }
  local dsym="$OUT/symbols/$1/$(basename "$b").dSYM"
  rm -rf "$dsym"; mkdir -p "$(dirname "$dsym")"
  dsymutil "$b/Contents/MacOS/$exe" -o "$dsym" >/dev/null 2>&1 && [[ -d "$dsym" ]] ||
    { echo "error: dsymutil failed on $b; refusing to ship it stripped without a dSYM" >&2; return 2; }
  strip -x "$dest/Contents/MacOS/$exe" 2>/dev/null ||
    { echo "error: strip -x failed on $dest" >&2; return 2; }
  echo "  stripped local symbols: $(basename "$b") (shipped copy)" >&2
  printf '%s\n' "$dest"
}

echo "== plugins =="
for ((i=0; i<${#P_KIND[@]}; i++)); do
  k="${P_KIND[$i]}"; p="${P_PATH[$i]}"; [[ -d "$p" ]] || { echo "missing: $p" >&2; exit 2; }
  case "$k" in
    au|vst3|clap)
      p="$(stage_stripped_plugin "$k" "$p")" || exit 2
      python3 "$HERE/combined_installer_payload.py" verify-vellum-provider \
        "$ROOT/pulp.lock" "$HOST_ARCHITECTURES" -- "$p"
      deep_sign "$p"
      python3 "$HERE/combined_installer_payload.py" verify-vellum-provider \
        "$ROOT/pulp.lock" "$HOST_ARCHITECTURES" -- "$p";;
    aax)
      verify_presigned_aax "$p"
      # Apple signatures are embedded in the bundle. Remove Finder/provenance
      # metadata before pkgbuild serializes the payload, including for AAX
      # bundles that were signed outside this script.
      clear_bundle_xattrs "$p"
      python3 "$HERE/combined_installer_payload.py" verify-vellum-provider \
        "$ROOT/pulp.lock" "$HOST_ARCHITECTURES" -- "$p"
      ;;
    *) echo "bad plugin kind: $k" >&2; exit 2;;
  esac
  # Capture the identity only after signing/verification.  pkgbuild below
  # copies this exact bundle; the product-level gate later proves the archive
  # still contains this executable byte-for-byte.
  install_dir="$(plugin_dir "$k")"
  pname="$(basename "$p")"; pname="${pname%.*}"        # e.g. VaDrum
  plugin_idx=-1
  for ((j=0; j<${#PLUGIN_NAMES[@]}; j++)); do
    [[ "${PLUGIN_NAMES[$j]}" == "$pname" ]] && { plugin_idx="$j"; break; }
  done
  if [[ "$plugin_idx" -lt 0 ]]; then
    plugin_idx="${#PLUGIN_NAMES[@]}"
    PLUGIN_NAMES+=("$pname")
  fi
  cid="plugin-${plugin_idx}-${k}"                       # unique per plugin+format
  f="${pname}.${k}.pkg"
  record_bundle_payload_identity "$p" "$install_dir" "$f" "$cid"
  plugin_root="$STAGE/root-plugin-${plugin_idx}-${k}"
  plugin_dest="$plugin_root$install_dir/$(basename "$p")"
  mkdir -p "$(dirname "$plugin_dest")"
  ditto --norsrc "$p" "$plugin_dest"
  clear_bundle_xattrs "$plugin_root"
  SCRIPT_ARGS=()
  for ((s=0; s<${#PS_KIND[@]}; s++)); do
    [[ "${PS_KIND[$s]}" == "$k" && "${PS_TITLE[$s]}" == "$pname" ]] || continue
    SCRIPT_ARGS=(--scripts "${PS_DIR[$s]}")
    PS_MATCHED[$s]=1
    echo "  scripts: ${PS_DIR[$s]}"
    break
  done
  pkgbuild --root "$plugin_root" "${APPLEDOUBLE_FILTER_ARGS[@]}" \
    --identifier "com.pulp.$NAME.$cid.pkg" --version "$VERSION" \
    "${SCRIPT_ARGS[@]+${SCRIPT_ARGS[@]}}" \
    --install-location / "$STAGE/comp/$f" >/dev/null
  P_COMPONENT_ROOT+=("$plugin_root")
  P_COMPONENT_PACKAGE+=("$f")
  P_COMPONENT_ID+=("com.pulp.$NAME.$cid.pkg")
  SIGNED_PAYLOAD_ROOTS+=("$plugin_root")
  case "$k" in au) d="Logic, GarageBand";; vst3) d="Most DAWs";; clap) d="REAPER, Bitwig";;
               aax) d="Pro Tools";; esac
  add_ref "$cid" "$(echo "$k" | tr a-z A-Z)" "$d" "$f"
  PLUGIN_ENTRIES="${PLUGIN_ENTRIES}${plugin_idx}	${pname}	${cid}
"
done
for ((i=0; i<${#PS_KIND[@]}; i++)); do
  [[ "${PS_MATCHED[$i]}" == 1 ]] || {
    echo "plugin scripts selector matched no plugin: ${PS_KIND[$i]} ${PS_TITLE[$i]}" >&2
    exit 2
  }
done

echo "== apps → /Applications =="
for ((i=0; i<${#A_TITLE[@]}; i++)); do
  t="${A_TITLE[$i]}"; p="${A_PATH[$i]}"; ent="${A_ENT[$i]}"; [[ -d "$p" ]] || { echo "missing: $p" >&2; exit 2; }
  # Ship the uninstaller inside the nominated app, BEFORE signing — a bundle
  # modified after it is signed has a broken signature, and Gatekeeper will say
  # so on first launch.
  app_base="$(basename "$p")"; app_base="${app_base%.app}"
  if [[ -n "$UNINSTALL_IN" && "$app_base" == "$UNINSTALL_IN" ]]; then
    res="$p/Contents/Resources"; mkdir -p "$res"
    printf '%s' "$MANIFEST_TEXT" > "$res/uninstall-manifest.txt"
    cp "$ROOT/tools/scripts/pulp_uninstall.sh" "$res/uninstall.sh"
    chmod +x "$res/uninstall.sh"
    echo "  uninstaller → $app_base.app/Contents/Resources/uninstall.sh"
    UNINSTALL_PLACED=1
  fi
  python3 "$HERE/combined_installer_payload.py" verify-vellum-provider \
    "$ROOT/pulp.lock" "$HOST_ARCHITECTURES" -- "$p"
  deep_sign "$p" "$ent"
  python3 "$HERE/combined_installer_payload.py" verify-vellum-provider \
    "$ROOT/pulp.lock" "$HOST_ARCHITECTURES" -- "$p"
  id="$(echo "$t" | tr ' A-Z' '-a-z' | tr -cd 'a-z0-9-')"
  r="$STAGE/root-$id"; mkdir -p "$r/Applications"
  # Keep the signed app while excluding resource forks and Finder metadata
  # that pkgbuild would otherwise serialize as AppleDouble `._*` payload files.
  app_dest="$r/Applications/$(basename "$p")"
  ditto --norsrc "$p" "$app_dest"
  if command -v xattr >/dev/null 2>&1; then xattr -rc "$app_dest"; fi
  # pkgbuild otherwise marks app bundles relocatable. On a development machine
  # where Launch Services already knows another copy of the same bundle ID,
  # Installer then overwrites that build-tree copy instead of installing the
  # selected app in /Applications. Pin every staged app to its package path.
  component_plist="$STAGE/$id-components.plist"
  pkgbuild --analyze --root "$r" "$component_plist" >/dev/null
  component_index=0
  while /usr/libexec/PlistBuddy -c "Print :${component_index}" \
      "$component_plist" >/dev/null 2>&1; do
    # macOS 27 pkgbuild --analyze no longer writes BundleIsRelocatable, so a
    # Set on the missing entry fails; Add the key when it is absent.
    /usr/libexec/PlistBuddy -c \
      "Set :${component_index}:BundleIsRelocatable false" "$component_plist" \
      2>/dev/null ||
    /usr/libexec/PlistBuddy -c \
      "Add :${component_index}:BundleIsRelocatable bool false" "$component_plist"
    component_index=$((component_index + 1))
  done
  [[ "$component_index" -gt 0 ]] || {
    echo "error: pkgbuild found no app bundles under $r" >&2
    exit 2
  }
  f="$(basename "$p").pkg"
  record_bundle_payload_identity "$p" /Applications "$f" "$id"
  # Components that need to write outside their payload root (for example,
  # user-specific Rack modules) may carry pkgbuild scripts. Match by title so
  # callers can attach scripts to either --app or --app-for entries without
  # changing the component graph.
  SCRIPT_ARGS=()
  for ((s=0; s<${#S_TITLE[@]}; s++)); do
    [[ "${S_TITLE[$s]}" == "$t" ]] || continue
    [[ -d "${S_DIR[$s]}" ]] || { echo "missing scripts dir: ${S_DIR[$s]}" >&2; exit 2; }
    for hook in preinstall postinstall; do
      if [[ -f "${S_DIR[$s]}/$hook" && ! -x "${S_DIR[$s]}/$hook" ]]; then
        echo "scripts/$hook is not executable — it would ship and never run" >&2
        exit 2
      fi
    done
    SCRIPT_ARGS=(--scripts "${S_DIR[$s]}")
    echo "  scripts: ${S_DIR[$s]}"
    break
  done
  pkgbuild --root "$r" "${APPLEDOUBLE_FILTER_ARGS[@]}" --component-plist "$component_plist" \
    --identifier "com.pulp.$NAME.$id.pkg" --version "$VERSION" \
    "${SCRIPT_ARGS[@]+"${SCRIPT_ARGS[@]}"}" \
    --install-location / "$STAGE/comp/$f" >/dev/null
  P_COMPONENT_ROOT+=("$r")
  P_COMPONENT_PACKAGE+=("$f")
  P_COMPONENT_ID+=("com.pulp.$NAME.$id.pkg")
  SIGNED_PAYLOAD_ROOTS+=("$r")
  add_ref "$id" "$t" "$t" "$f"
  if [[ -n "${A_GROUP[$i]}" ]]; then
    # Nested under its product's group, and REQUIRED. The standalone carries
    # the uninstaller, so a user who deselects it installs plugins they cannot
    # later remove. `enabled="false" selected="true"` shows the row and refuses
    # the checkbox, which is honest about it rather than hiding the row.
    APP_GROUP_LINES="${APP_GROUP_LINES}${A_GROUP[$i]}	${id}
"
    REQUIRED_APP_IDS="$REQUIRED_APP_IDS $id"
  else
    APP_TOP_LINES="$APP_TOP_LINES<line choice=\"$id\"/>"  # ungrouped: top level
  fi
done

# The manifest's receipt ids were derived independently of the loops that built
# the components. Verify rather than trust: a drifted id rule would leave the
# uninstaller silently unable to forget a receipt, and macOS would keep
# believing the product is installed.
if [[ -n "$UNINSTALL_IN" ]]; then
  [[ "$UNINSTALL_PLACED" == 1 ]] || {
    echo "--uninstaller-in '$UNINSTALL_IN' matched no --app/--app-for bundle" >&2
    exit 2; }
  while IFS= read -r rline; do
    [[ -n "$rline" ]] || continue
    rid="${rline#receipt: }"
    case "$REFS" in
      *"$rid"*) ;;
      *) echo "uninstall manifest names a receipt no component declares: $rid" >&2
         exit 2;;
    esac
  done <<< "$MANIFEST_RECEIPTS"
  echo "  uninstall manifest: $(grep -c '^path: ' <<< "$MANIFEST_TEXT") paths, $(grep -c '^receipt: ' <<< "$MANIFEST_TEXT") receipts (all verified)"
fi

# Mark every nested app choice non-deselectable. Done after add_ref so it
# rewrites the choice the loop already emitted rather than racing it.
for rid in $REQUIRED_APP_IDS; do
  DEFS="${DEFS//<choice id=\"$rid\" title=/<choice id=\"$rid\" enabled=\"false\" selected=\"true\" title=}"
done

# Outline: one expandable group per product when there is more than one; a flat
# list of formats when there is only one (nothing to disambiguate).
#
# Built AFTER the app loop so a product's standalone can be nested inside its
# own group. A user thinks in products — "Kelvin, and which formats of it" —
# not in a flat list where the same plugin appears once as a format group and
# again as an app under a different name.
NPLUG="${#PLUGIN_NAMES[@]}"
if [[ "$NPLUG" -le 1 ]]; then
  CHOICES="$CHOICES$(printf '%s' "$PLUGIN_ENTRIES" | awk -F'\t' 'NF{printf "<line choice=\"%s\"/>",$3}')"
  CHOICES="$CHOICES$(printf '%s' "$APP_GROUP_LINES" | awk -F'\t' 'NF{printf "<line choice=\"%s\"/>",$2}')"
else
  for ((j=0; j<NPLUG; j++)); do
    pn="${PLUGIN_NAMES[$j]}"
    # A display title overrides the bundle name, so the group can read
    # "Kelvin (instrument)" rather than "PulpDesignSynth".
    ptitle="$pn"
    for ((k=0; k<${#PT_NAME[@]}; k++)); do
      [[ "${PT_NAME[$k]}" == "$pn" ]] && ptitle="${PT_TITLE[$k]}"
    done
    gid="plugin-$j"
    DEFS="$DEFS<choice id=\"$gid\" title=\"$(xml_escape "$ptitle")\" description=\"\" selected=\"true\"></choice>"
    inner="$(printf '%s' "$PLUGIN_ENTRIES" | awk -F'\t' -v p="$j" 'NF && $1==p{printf "<line choice=\"%s\"/>",$3}')"
    inner="$inner$(printf '%s' "$APP_GROUP_LINES" | awk -F'\t' -v n="$pn" 'NF && $1==n{printf "<line choice=\"%s\"/>",$2}')"
    CHOICES="$CHOICES<line choice=\"$gid\">$inner</line>"
  done
fi
CHOICES="$CHOICES$APP_TOP_LINES"

echo "== content =="
for ((i=0; i<${#C_TITLE[@]}; i++)); do
  t="${C_TITLE[$i]}"; desc="${C_DESC[$i]}"; dest="${C_DEST[$i]}"; src="${C_SRC[$i]}"
  [[ -d "$src" ]] || { echo "missing: $src" >&2; exit 2; }
  validate_install_destination "$dest"
  id="content-$(echo "$t" | tr ' A-Z' '-a-z' | tr -cd 'a-z0-9-')"
  r="$STAGE/root-$id"; mkdir -p "$r" "$r$dest"
  ditto --norsrc "$src/." "$r$dest/"
  if command -v xattr >/dev/null 2>&1; then xattr -rc "$r$dest"; fi
  python3 "$HERE/combined_installer_payload.py" verify-vellum-provider \
    "$ROOT/pulp.lock" "$HOST_ARCHITECTURES" -- "$r"
  f="$id.pkg"
  pkgbuild --root "$r" "${APPLEDOUBLE_FILTER_ARGS[@]}" \
    --identifier "com.pulp.$NAME.$id.pkg" --version "$VERSION" \
    --install-location / "$STAGE/comp/$f" >/dev/null
  P_COMPONENT_ROOT+=("$r")
  P_COMPONENT_PACKAGE+=("$f")
  P_COMPONENT_ID+=("com.pulp.$NAME.$id.pkg")
  SIGNED_PAYLOAD_ROOTS+=("$r")
  add_ref "$id" "$t" "$desc" "$f"
  CHOICES="$CHOICES<line choice=\"$id\"/>"   # content sits at the top level
done

cat > "$STAGE/distribution.xml" <<XML
<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
  <title>$NAME $VERSION</title><organization>com.pulp</organization>
  <!-- pkgbuild component pre/postinstall hooks run independently of this
       distribution-script flag. This distribution has no JavaScript layer. -->
  <options customize="always" require-scripts="false" hostArchitectures="$HOST_ARCHITECTURES"/>
  $PANES
  <choices-outline>$CHOICES</choices-outline>
  $DEFS
  $REFS
</installer-gui-script>
XML
PKG="$OUT/$NAME-$VERSION.pkg"
# Keep caller-visible artifacts untouched until the complete archive has
# passed extraction and signing. A failed retry must not publish a new manifest
# beside an older package, and the manifest path must not alias the package.
if [[ -n "$SIGNED_PAYLOAD_MANIFEST" ]]; then
  manifest_parent="$(dirname "$SIGNED_PAYLOAD_MANIFEST")"
  [[ -d "$manifest_parent" ]] || {
    echo "error: signed payload manifest parent must already exist: $manifest_parent" >&2
    exit 2
  }
  manifest_path="$(cd "$manifest_parent" && pwd -P)/$(basename "$SIGNED_PAYLOAD_MANIFEST")"
  pkg_path="$(cd "$(dirname "$PKG")" && pwd -P)/$(basename "$PKG")"
  [[ "$manifest_path" != "$pkg_path" ]] || {
    echo "error: signed payload manifest must not alias the installer package" >&2
    exit 2
  }
  SIGNED_PAYLOAD_MANIFEST_TMP="$STAGE/signed-payload-manifest.json"
else
  SIGNED_PAYLOAD_MANIFEST_TMP=""
fi
# Build the optional signed staging manifest before productbuild. It records
# the exact private roots after all bundle signing and before product archive
# assembly, so consumers can compare extracted bytes without trusting their
# original build tree as both source and proof.
if [[ -n "$SIGNED_PAYLOAD_MANIFEST" ]]; then
  python3 "$HERE/combined_installer_payload.py" write-manifest \
    "$SIGNED_PAYLOAD_MANIFEST_TMP" "${SIGNED_PAYLOAD_ROOTS[@]}" \
    "${APPLEDOUBLE_FILTER_ARGS[@]}"
fi

# Build the product archive UNSIGNED, then sign it with productsign.
#
# `productbuild --sign` asks Security for the Developer ID Installer private key
# directly, and the dedicated signing keychain authorizes that key for
# codesign/security/productsign only. productbuild is therefore denied, and in a
# headless session the suppressed authorization dialog comes back as
# `CSSMERR_CSP_USER_CANCELED` (-128) -- "Error signing data." with no mention of
# the keychain, after every bundle has already been signed. Splitting the step
# routes the private-key use through productsign, which is authorized, and
# yields a byte-equivalent signed archive.
_unsigned_pkg="$STAGE/$NAME-$VERSION-unsigned.pkg"
_signed_pkg="$STAGE/$NAME-$VERSION-signed.pkg"
productbuild --distribution "$STAGE/distribution.xml" --package-path "$STAGE/comp" \
  ${RESOURCE_ARGS:+--resources "$STAGE/resources"} \
  "$_unsigned_pkg" >/dev/null
# Never sign an archive whose component payload has not been checked against
# the signed source bundles.  This is the anti-stale-build gate: productsign,
# notarization, and stapling are intentionally unreachable on mismatch.
verify_product_payload_identities "$_unsigned_pkg"
# Bind productsign to the exact keychain that the unattended doctor authorized.
# A bare productsign can ignore the user search-list ordering in an SSH or GUI
# session and fall through to a locked login keychain, producing
# CSSMERR_CSP_NO_USER_INTERACTION even though the doctor probe passed.
[[ -n "${PULP_SIGN_KEYCHAIN:-}" ]] || {
  echo "[installer] ERROR: PULP_SIGN_KEYCHAIN is required for productsign" >&2
  exit 1
}
productsign --sign "$INST_ID" --keychain "$PULP_SIGN_KEYCHAIN" \
  "$_unsigned_pkg" "$_signed_pkg" >/dev/null
rm -f "$_unsigned_pkg"
if [[ "$NOTARIZE" == 1 ]]; then
  _notarized=0
  if [[ -x "$CLI" ]]; then
    # In-tree / top-level builds: the C++ CLI is built and drives notarize+staple.
    #
    # Tried, not required. The CLI resolves a Pulp PROJECT from the working
    # directory, and this recipe runs from the consumer's tree -- so a checkout
    # that happens to have built pulp-cpp took this branch, failed with "not in
    # a Pulp project directory", and under `set -e` aborted with the .pkg
    # already written and NOT notarized. That package sits in the output
    # directory looking finished; Gatekeeper rejects it as an unnotarized
    # Developer ID, which surfaces to a user as a broken installer rather than
    # a build that stopped. Falling through to notarytool is strictly better:
    # it needs no project, only the key.
    if pulp_run_with_heartbeat "notarization ($CLI)" "$NOTARIZE_HEARTBEAT_SECS" \
         "$CLI" ship notarize --path "$_signed_pkg"; then
      _notarized=1
    else
      echo "  note: '$CLI ship notarize' declined here (it resolves a project" >&2
      echo "        from the working directory); using notarytool directly." >&2
    fi
  fi
  if [[ "$_notarized" != 1 ]]; then
    # Submodule / standalone consumers never build pulp-cpp (it is gated to
    # top-level Pulp builds), so fall back to notarytool directly using the
    # file-based App Store Connect key. Secrets live in ~/.config/pulp/secrets.
    if [[ -f ~/.config/pulp/secrets/notary.env ]]; then
      source ~/.config/pulp/secrets/notary.env
    fi
    : "${PULP_NOTARY_KEY_PATH:=$HOME/.config/pulp/secrets/AuthKey_${PULP_NOTARY_KEY_ID:-}.p8}"
    if [[ -z "${PULP_NOTARY_KEY_ID:-}" || -z "${PULP_NOTARY_ISSUER_ID:-}" || ! -f "$PULP_NOTARY_KEY_PATH" ]]; then
      echo "error: cannot notarize — no notary key is configured." >&2
      echo "  Build the Pulp CLI (top-level build) or set PULP_NOTARY_KEY_ID / PULP_NOTARY_ISSUER_ID" >&2
      echo "  and place the .p8 in ~/.config/pulp/secrets/ (see 'pulp ship doctor'). Or pass --no-notarize." >&2
      exit 1
    fi
    pulp_run_with_heartbeat "notarization" "$NOTARIZE_HEARTBEAT_SECS" \
    xcrun notarytool submit "$_signed_pkg" \
      --key "$PULP_NOTARY_KEY_PATH" --key-id "$PULP_NOTARY_KEY_ID" \
      --issuer "$PULP_NOTARY_ISSUER_ID" --wait
    xcrun stapler staple "$_signed_pkg"
  fi
  xcrun stapler validate "$_signed_pkg"
fi
publish_backup="$STAGE/publish-backup"; mkdir -p "$publish_backup"
had_old_pkg=0; had_old_manifest=0
if [[ -e "$PKG" ]]; then
  [[ ! -d "$PKG" ]] || { echo "error: package output is a directory: $PKG" >&2; exit 2; }
  mv -f "$PKG" "$publish_backup/package"; had_old_pkg=1
fi
if [[ -n "$SIGNED_PAYLOAD_MANIFEST" && -e "$SIGNED_PAYLOAD_MANIFEST" ]]; then
  [[ ! -d "$SIGNED_PAYLOAD_MANIFEST" ]] || {
    echo "error: manifest output is a directory: $SIGNED_PAYLOAD_MANIFEST" >&2; exit 2; }
  mv -f "$SIGNED_PAYLOAD_MANIFEST" "$publish_backup/manifest"; had_old_manifest=1
fi
publish_failed=0
mv -f "$_signed_pkg" "$PKG" || publish_failed=1
if [[ "$publish_failed" == 0 && -n "$SIGNED_PAYLOAD_MANIFEST" ]]; then
  mv -f "$SIGNED_PAYLOAD_MANIFEST_TMP" "$SIGNED_PAYLOAD_MANIFEST" || publish_failed=1
fi
if [[ "$publish_failed" != 0 ]]; then
  rm -f "$PKG" "$SIGNED_PAYLOAD_MANIFEST"
  [[ "$had_old_pkg" == 1 ]] && mv -f "$publish_backup/package" "$PKG"
  [[ "$had_old_manifest" == 1 ]] && mv -f "$publish_backup/manifest" "$SIGNED_PAYLOAD_MANIFEST"
  echo "error: publishing package and manifest failed; previous outputs restored" >&2
  exit 2
fi
echo "OK → $PKG"
# staging tree removed by the EXIT trap
