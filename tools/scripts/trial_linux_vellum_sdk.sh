#!/usr/bin/env bash
# Run from a clean Pulp checkout with the release Linux toolchain installed.
set -euo pipefail

if [ "$#" -ne 2 ]; then
    echo "usage: $0 linux-x64|linux-arm64 NEW_WORK_DIR" >&2
    exit 2
fi
platform=$1
case "$platform:$(uname -s):$(uname -m)" in
    linux-x64:Linux:x86_64|linux-arm64:Linux:aarch64) ;;
    *) echo "The trial needs a native Linux host for $platform" >&2; exit 2 ;;
esac
for tool in cmake git python3 readelf tar; do
    command -v "$tool" >/dev/null || { echo "Missing tool: $tool" >&2; exit 1; }
done
if [ -n "$(git status --porcelain)" ]; then
    echo "The trial needs a clean checkout" >&2
    exit 1
fi
mkdir "$2"
work="$(cd "$2" && pwd -P)"
export PULP_RELEASE_VELLUM_LOCK="${PULP_RELEASE_VELLUM_LOCK:-$PWD/pulp.lock}"
python3 tools/scripts/prepare_node_runtime.py --platform "$platform" --output "$work/node"
export PULP_NODE_RUNTIME_EXECUTABLE="$work/node"
python3 tools/scripts/fetch_skia_for_release.py "$platform"

recipe=tools/scripts/release_vellum_sdk.sh
bash "$recipe" configure "$platform" "$work" "$work/build-sdk" \
    -DPULP_ENABLE_INSPECTOR=ON
tools/ci/governed-build.sh cmake --build "$work/build-sdk" --config Release
cmake --install "$work/build-sdk" --prefix "$work/pulp-sdk" --config Release
bash "$recipe" stage "$platform" "$work" "$work/pulp-sdk"
archive="$work/pulp-sdk-$platform.tar.gz"
python3 tools/scripts/archive_sdk.py --source "$work/pulp-sdk" --output "$archive" \
    --epoch "$(git show -s --format=%ct HEAD)"
mkdir "$work/relocated"
tar -xzf "$archive" -C "$work/relocated"
bash "$recipe" smoke "$platform" "$work" "$work/relocated/pulp-sdk"
