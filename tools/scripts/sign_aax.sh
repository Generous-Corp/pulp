#!/bin/bash
# Sign an AAX bundle for Pro Tools without enabling product copy protection.
set -euo pipefail

usage() {
  echo "usage: sign_aax.sh IN.aaxplugin OUT.aaxplugin --company NAME [--signid ID] [--service NAME]" >&2
  exit 2
}

[[ $# -ge 2 ]] || usage
INPUT=$1
OUTPUT=$2
shift 2
SIGN_ID=""
COMPANY=""
SERVICE="pulp-aax-pace-customer-number"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --signid) [[ $# -ge 2 ]] || usage; SIGN_ID=$2; shift 2 ;;
    --company) [[ $# -ge 2 ]] || usage; COMPANY=$2; shift 2 ;;
    --service) [[ $# -ge 2 ]] || usage; SERVICE=$2; shift 2 ;;
    *) usage ;;
  esac
done

[[ -d "$INPUT" ]] || { echo "error: input AAX bundle does not exist" >&2; exit 1; }
[[ "$INPUT" != "$OUTPUT" ]] || { echo "error: input and output must differ" >&2; exit 1; }
[[ ! -e "$OUTPUT" && ! -L "$OUTPUT" ]] || { echo "error: output AAX bundle already exists" >&2; exit 1; }
[[ -n "$COMPANY" ]] || { echo "error: --company is required" >&2; exit 2; }

if [[ -z "$SIGN_ID" ]]; then
  identities="$(security find-identity -v -p codesigning 2>/dev/null | grep 'Developer ID Application:' || true)"
  count="$(printf '%s\n' "$identities" | sed '/^$/d' | wc -l | tr -d ' ')"
  if [[ "$count" != 1 ]]; then
    echo "error: --signid is required unless exactly one Developer ID Application identity exists" >&2
    exit 1
  fi
  SIGN_ID="$(printf '%s\n' "$identities" | sed -E 's/^.*"(Developer ID Application:.*)"$/\1/')"
fi

customer_number=""
if ! customer_number="$(security find-generic-password -s "$SERVICE" -w 2>/dev/null)" || [[ -z "$customer_number" ]]; then
  if [[ -t 0 || -t 1 || -t 2 ]]; then
    echo "Store the PACE customer number once with: security add-generic-password -s '$SERVICE' -a \"$USER\" -w" >&2
  else
    echo "error: PACE customer number is missing from the keychain item '$SERVICE'" >&2
  fi
  exit 1
fi

parent="$(dirname "$OUTPUT")"
mkdir -p "$parent"
work_root="$(mktemp -d "$parent/.aax-sign.XXXXXX")"
cleanup() { rm -R "$work_root" 2>/dev/null || true; }
trap cleanup EXIT
mkdir "$work_root/input"
work="$work_root/input/$(basename "$INPUT")"
# Keep this helper self-contained for downstream release jobs. Check the
# private copy before signing. Signatures can change bytes and add files,
# but must not make existing directories or resources inaccessible.
check_bundle_copy() {
  python3 -I -B - "$INPUT" "$1" "$2" <<'PY'
import hashlib
import os
from pathlib import Path
import stat
import sys

source, destination = map(Path, sys.argv[1:3])
before_signing = sys.argv[3] == "unsigned"


def entries(root, path):
    mode = path.lstat().st_mode
    content = None
    if stat.S_ISDIR(mode):
        for child in path.iterdir():
            yield from entries(root, child)
    elif stat.S_ISLNK(mode):
        # macOS applies umask to new links, but traversal depends on the target.
        mode = stat.S_IFMT(mode)
        content = os.readlink(path)
    elif stat.S_ISREG(mode):
        if before_signing:
            digest = hashlib.sha256()
            with path.open("rb") as f:
                for chunk in iter(lambda: f.read(1024 * 1024), b""):
                    digest.update(chunk)
            content = digest.digest()
    else:
        raise SystemExit("error: unexpected file type in AAX bundle")
    yield path.relative_to(root), (mode, content)


for root in (source, destination):
    if not stat.S_ISDIR(root.lstat().st_mode):
        raise SystemExit("error: expected an AAX bundle directory")
original = dict(entries(source, source))
copied = dict(entries(destination, destination))
if before_signing and original.keys() != copied.keys():
    raise SystemExit("error: AAX working copy has a different file list")
for name, expected in original.items():
    if copied.get(name) != expected:
        raise SystemExit(f"error: AAX copy mismatch at {name}")
PY
}

cp -Rp "$INPUT" "$work"
check_bundle_copy "$work" unsigned
# mktemp made a private parent. Allow the signers to create readable
# signatures and preserve ordinary directory traversal on the output.
umask 022

sign_code() {
  codesign --force --options runtime --timestamp --sign "$SIGN_ID" "$1" >/dev/null
}

# Both traversals must succeed before signing any of their results. Process
# substitution would hide find's status from errexit.
nested="$work_root/nested"
find "$work/Contents" -type f \( -name '*.dylib' -o -perm -111 \) -print0 > "$nested"
find "$work/Contents" -type d -name '*.framework' -print0 >> "$nested"
while IFS= read -r -d '' file; do sign_code "$file" </dev/null; done < "$nested"
sign_code "$work"

wraptool="${PULP_AAX_WRAPTOOL:-/Applications/PACEAntiPiracy/Eden/Fusion/Versions/6/bin/wraptool}"
[[ -x "$wraptool" ]] || { echo "error: wraptool is unavailable" >&2; exit 1; }
signed="$work_root/signed.aaxplugin"
if ! sign_output="$("$wraptool" sign -V -i "$work" -o "$signed" -C "$customer_number" \
    -N "$COMPANY" -I "$SIGN_ID" --dsigharden 2>&1)"; then
  echo "error: PACE signing failed" >&2
  printf '%s\n' "${sign_output//"$customer_number"/<customer number>}" | tail -20 >&2
  exit 1
fi
work="$signed"
# Parse the vendor's stream directly. Bash command substitution would
# silently discard embedded NULs. Never print account or signer metadata.
verify_sign_only() {
  python3 -I -B - 3<&0 <<'PY'
import os
import re
import unicodedata

verdict = "The binary was signed, but not wrapped."
messages = {
    'Performing a "verify" operation...',
    'Checking the "PACE Tools" license to run this tool...',
    "  License Verified.",
    "The digital signature was verified:",
    "Verify operation completed.",
    verdict,
}
fields = {
    "Signature version", "Signer name", "Signer GUID", "Signer PublisherId",
    "Product name", "Product GUID", "Product AuthId", "Platform",
    "Signing system name", "Signing system release", "Signing system version",
    "Signing tool", "Date signed GMT", "Date Signed local",
}
seen = set()
with os.fdopen(3, "rb") as output:
    for data in output:
        try:
            line = data.removesuffix(b"\n").decode("utf-8")
        except UnicodeDecodeError:
            raise SystemExit(1)
        if not line:
            continue
        if line in messages:
            key = line
        elif line.isprintable() and re.fullmatch(r"Using the default wraptool account for this operation: \S+", line):
            key = "account"
        elif line.isprintable() and re.fullmatch(r'  using the installed wrapper binaries located here: "/[^"]+"', line):
            key = "location"
        else:
            key, sep, value = line.partition(":")
            # A localized date can have a nonbreaking space before AM/PM.
            if (not sep or not key.startswith("  ") or key[2:] not in fields
                    or any(not c.isprintable() and unicodedata.category(c) != "Zs" for c in value)):
                raise SystemExit(1)
        if key in seen:
            raise SystemExit(1)
        seen.add(key)
if verdict not in seen:
    raise SystemExit(1)
PY
}

if ! "$wraptool" verify -i "$work" 2>&1 | verify_sign_only; then
  echo "error: wraptool verify did not confirm a signed, unwrapped AAX" >&2
  exit 1
fi
codesign --verify --deep --strict "$work" >/dev/null
check_bundle_copy "$work" signed
# Staging under the output parent keeps this a single filesystem operation.
# If another signer won, never replace its bundle or move ours inside it.
python3 -I -B - "$work" "$OUTPUT" <<'PY'
import ctypes
import os
import sys

libc = ctypes.CDLL(None, use_errno=True)
source, destination = map(os.fsencode, sys.argv[1:3])
if sys.platform == "darwin":
    rename = libc.renamex_np
    rename.argtypes = (ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint)
    RENAME_EXCL = 0x00000004
    result = rename(source, destination, RENAME_EXCL)
elif sys.platform.startswith("linux") and hasattr(libc, "renameat2"):
    # The cross-platform source tests run the complete script with fake signers.
    rename = libc.renameat2
    rename.argtypes = (ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint)
    AT_FDCWD, RENAME_NOREPLACE = -100, 1
    result = rename(AT_FDCWD, source, AT_FDCWD, destination, RENAME_NOREPLACE)
else:
    raise SystemExit("error: exclusive AAX publication is unavailable")
if result != 0:
    raise SystemExit(f"error: cannot publish AAX bundle: {os.strerror(ctypes.get_errno())}")
PY
