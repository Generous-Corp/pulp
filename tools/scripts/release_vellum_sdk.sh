#!/usr/bin/env bash
# Run from the Pulp source root. Configure owns the verified archive download.
set -euo pipefail

if [ "$#" -lt 4 ]; then
    echo "usage: $0 configure|stage|smoke PLATFORM WORK_DIR BUILD_DIR|SDK_PREFIX [CMake options]" >&2
    exit 2
fi
action=$1 platform=$2 work=$3 target=$4
shift 4
case "$platform" in
    darwin-arm64|linux-x64|linux-arm64) ;;
    *) echo "Unsupported Vellum release platform: $platform" >&2; exit 2 ;;
esac
mkdir -p "$work"
work="$(cd "$work" && pwd -P)"
lock="${PULP_RELEASE_VELLUM_LOCK:-$PWD/pulp.lock}"
cache="$work/cache"

case "$action" in
    configure)
        case "$platform" in
            linux-*) set -- "$@" -DPULP_ENABLE_PULP_NATIVE=ON ;;
        esac
        # A local Vellum prefix would produce unverified install provenance.
        PULP_VELLUM=pinned PULP_VELLUM_SDK_ROOT="$work/root" PULP_VELLUM_SDK_CACHE="$cache" \
            cmake -S . -B "$target" "$@" \
                -DCMAKE_BUILD_TYPE=Release \
                -DPULP_PROFILE=release \
                -DPULP_ENABLE_SCENE3D=OFF \
                -DPULP_NODE_RUNTIME_EXECUTABLE="${PULP_NODE_RUNTIME_EXECUTABLE:-}" \
                -DPULP_REQUIRE_GPU_FOR_SDK=ON \
                -DPULP_BUILD_WEBVIEW=ON \
                -DPULP_UI= \
                -DPULP_VELLUM=pinned \
                -DPULP_VELLUM_LOCK_FILE="$lock" \
                -DPULP_ENABLE_PULP_VELLUM=ON \
                -DPULP_ENABLE_PULP_VELLUM_AUDIO=ON \
                -DPULP_ENABLE_PULP_VELLUM_SCRIPTED=ON \
                -DPULP_ENABLE_PULP_VELLUM_GRAPH=ON \
                -DPULP_ENABLE_PULP_VELLUM_COMPONENTS=ON \
                -DPULP_UI_FROM_VELLUM_IN_TREE=ON
        ;;
    stage|smoke)
        archive="$(python3 - "$lock" "$platform" "$cache" <<'PY'
import sys
from pathlib import Path, PurePosixPath

sys.path.insert(0, "tools/scripts")
from bundle_vellum_sdk import locked_sdk

_, sdk = locked_sdk(Path(sys.argv[1]), sys.argv[2])
print(Path(sys.argv[3]) / PurePosixPath(sdk["url"]).name)
PY
)"
        if [ "$action" = stage ]; then
            python3 tools/scripts/bundle_vellum_sdk.py --lock "$lock" \
                --platform "$platform" --prefix "$target" --archive "$archive" \
                --integrations integrations
        fi
        python3 tools/scripts/check_vellum_sdk_staging.py "$target" --lock "$lock" \
            --platform "$platform" --expect-ui-from-vellum ON --archive "$archive"
        if [ "$action" = stage ] && [[ "$platform" == linux-* ]]; then
            python3 tools/scripts/check_linux_sdk_elf.py "$target" --platform "$platform"
        fi
        if [ "$action" = smoke ]; then
            prefix="$(cd "$target" && pwd -P)"
            case "$platform" in
                linux-*) link=ON ;;
                *) link=OFF ;;
            esac
            unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT
            cmake -S tools/scripts/vellum-release-consumer -B "$work/consumer-build" \
                -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$prefix" -DPULP_SMOKE_PREFIX="$prefix" \
                -DPULP_SMOKE_LINK="$link"
            if [ "$link" = ON ]; then
                tools/ci/governed-build.sh cmake --build "$work/consumer-build" --config Release
                python3 tools/scripts/check_linux_sdk_elf.py "$prefix" "$prefix/../vellum-consumer" \
                    --platform "$platform"
                "$prefix/../vellum-consumer"
            fi
        fi
        ;;
    *) echo "Unknown Vellum release action: $action" >&2; exit 2 ;;
esac
