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
[[ ! -e "$OUTPUT" ]] || { echo "error: output AAX bundle already exists" >&2; exit 1; }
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
work="$work_root/$(basename "$INPUT")"
cleanup() { rm -R "$work_root" 2>/dev/null || true; }
trap cleanup EXIT
cp -R "$INPUT" "$work"

sign_code() {
  codesign --force --options runtime --timestamp --sign "$SIGN_ID" "$1" >/dev/null
}

# Sign nested Mach-O files before frameworks and the outer bundle.
while IFS= read -r -d '' file; do sign_code "$file"; done < <(
  find "$work/Contents" -type f \( -name '*.dylib' -o -perm -111 \) -print0
)
while IFS= read -r -d '' framework; do sign_code "$framework"; done < <(
  find "$work/Contents" -type d -name '*.framework' -print0
)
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
if ! verify_output="$("$wraptool" verify -i "$work" 2>&1)"; then
  echo "error: wraptool verify refused the signed AAX" >&2
  exit 1
fi
if ! grep -Fq 'signed, but not wrapped' <<<"$verify_output"; then
  echo "error: wraptool verify did not report a signed, unwrapped AAX" >&2
  exit 1
fi
codesign --verify --deep --strict "$work" >/dev/null
mv "$work" "$OUTPUT"
