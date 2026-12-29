#!/bin/bash
# Usage: test_shared_io_claim_x86_64.sh SOURCE_DIR PROGRAM_SOURCE COMPILER [COMPILER_ARG...]
# Builds the shared convolution executor for x86_64 at -O2 and -O3 and runs it.
# Exits 77 (skipped) where this Mac cannot run x86_64 programs.
set -euo pipefail

source_dir=$1
program=$2
shift 2

if ! /usr/bin/arch -x86_64 /usr/bin/true 2>/dev/null; then
    echo "SKIP: this Mac cannot run x86_64 programs"
    exit 77
fi

# A compiler found by path, such as the one in the Xcode toolchain, does not
# find the macOS SDK by itself.
export SDKROOT="${SDKROOT:-$(xcrun --sdk macosx --show-sdk-path)}"

work=$(mktemp -d "${TMPDIR:-/tmp}/pulp-shared-io-claim.XXXXXX")
trap 'rm -f "$work"/claim-O2 "$work"/claim-O3; rmdir "$work"' EXIT

failed=0
for level in O2 O3; do
    "$@" -std=c++20 -arch x86_64 -"$level" -DNDEBUG \
        -I"$source_dir/core/gpu_audio/src" \
        "$program" \
        "$source_dir/core/gpu_audio/src/detail/shared_io_convolution_executor.cpp" \
        -o "$work/claim-$level"
    if "$work/claim-$level"; then
        echo "-$level: ok"
    else
        echo "-$level: FAILED"
        failed=1
    fi
done
exit "$failed"
