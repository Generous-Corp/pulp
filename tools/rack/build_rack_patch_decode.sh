#!/usr/bin/env bash
# Build the self-contained, read-only zstd/tar decoder used by rack_open.py.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$HERE/rack_patch_decode}"
VENDOR="$HERE/vendor/zstd-1.5.7"
ARCH="${PULP_RACK_PATCH_DECODE_ARCH:-}"

if [ -n "$ARCH" ]; then
  if [ "$(uname -s)" != "Darwin" ]; then
    echo "Requested decoder architecture is supported only on macOS" >&2
    exit 2
  fi
  case "$ARCH" in
    arm64|x86_64) ;;
    *) echo "Unsupported decoder architecture: $ARCH" >&2; exit 2 ;;
  esac
fi

if [ ! -f "$VENDOR/zstddeclib.c" ] || [ ! -f "$VENDOR/LICENSE" ]; then
  echo "Pinned zstd decoder sources are incomplete at $VENDOR" >&2
  exit 1
fi

mkdir -p "$(dirname "$OUT")"
# Apple's linker derives the ad-hoc signing identifier and UUID from
# the output name. Keep that name stable while staging beside the final file.
BUILD="$(mktemp -d "$(dirname "$OUT")/.rack_patch_decode.XXXXXX")"
STAGED="$BUILD/rack_patch_decode"
trap 'rm -f "$BUILD/zstddeclib.o" "$STAGED"; rmdir "$BUILD"' EXIT

if [ -n "$ARCH" ]; then
  "${CC:-/usr/bin/cc}" -arch "$ARCH" -std=c99 -O2 -DNDEBUG \
    -c "$VENDOR/zstddeclib.c" -o "$BUILD/zstddeclib.o"
  "${CXX:-/usr/bin/c++}" -arch "$ARCH" -std=c++17 -O2 -DNDEBUG \
    -Wall -Wextra -Wpedantic -Werror \
    "$HERE/rack_patch_decode.cpp" "$BUILD/zstddeclib.o" -o "$STAGED"
else
  "${CC:-/usr/bin/cc}" -std=c99 -O2 -DNDEBUG \
    -c "$VENDOR/zstddeclib.c" -o "$BUILD/zstddeclib.o"
  "${CXX:-/usr/bin/c++}" -std=c++17 -O2 -DNDEBUG \
    -Wall -Wextra -Wpedantic -Werror \
    "$HERE/rack_patch_decode.cpp" "$BUILD/zstddeclib.o" -o "$STAGED"
fi
chmod 0755 "$STAGED"
# Never let mv treat the requested file (including a symlink) as a folder.
if [ -d "$OUT" ]; then
  echo "Decoder output is a directory: $OUT" >&2
  exit 1
fi
mv -f "$STAGED" "$OUT"
