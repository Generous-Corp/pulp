#!/usr/bin/env bash
set -euo pipefail

root=${1:?usage: test_ios_compile_gate.sh <source-root> [build-root] [--verify-contract]}
build_root=${2:-$root/build-ios-compile-gate}
mode=${3:-}

targets=(
    pulp-timebase
    pulp-timeline
    pulp-playback
    pulp-sequence
    pulp-smf-interop
    pulp-smf-interchange
    pulp-midi
    pulp-ios-coremidi-shared-client-contract
    pulp-ios-coremidi-harness
)

static_library_targets=(
    pulp-timebase
    pulp-timeline
    pulp-playback
    pulp-sequence
    pulp-smf-interop
    pulp-smf-interchange
    pulp-midi
)

verify_contract() {
    local actual expected
    actual="${targets[*]}"
    expected="pulp-timebase pulp-timeline pulp-playback pulp-sequence pulp-smf-interop pulp-smf-interchange pulp-midi pulp-ios-coremidi-shared-client-contract pulp-ios-coremidi-harness"
    if [[ "$actual" != "$expected" ]]; then
        echo "ERROR: iOS compile target contract drifted" >&2
        echo "expected: $expected" >&2
        echo "actual:   $actual" >&2
        return 1
    fi
}

verify_ios_source_sdk_targets() {
    local build_dir=$1
    local target_help
    target_help=$("$root/tools/ci/governed-build.sh" cmake --build "$build_dir" --target help 2>/dev/null)
    for forbidden in \
        pulp-screenshot \
        pulp-import-design \
        pulp-design-ab \
        pulp-appearance-audit \
        pulp-android-fixture-runner \
        pulp-inspect-graph-runtime; do
        if grep -Fq "$forbidden" <<<"$target_help"; then
            echo "ERROR: iOS source SDK exposes desktop target $forbidden" >&2
            return 1
        fi
    done
}
verify_contract
if [[ "$mode" == "--verify-contract" ]]; then
    echo "OK: iOS compile target contract is complete"
    exit 0
fi
if [[ "$mode" == "--verify-source-sdk" ]]; then
    verify_ios_source_sdk_targets "$build_root"
    echo "OK: iOS source SDK target contract is complete"
    exit 0
fi
if [[ -n "$mode" ]]; then
    echo "ERROR: unknown mode: $mode" >&2
    exit 2
fi

if [[ $(uname -s) != Darwin ]] || ! command -v xcrun >/dev/null 2>&1; then
    echo "SKIP: iOS compile gate requires macOS with Xcode"
    exit 77
fi
for sdk in iphonesimulator iphoneos; do
    if ! xcrun --sdk "$sdk" --show-sdk-path >/dev/null 2>&1; then
        echo "SKIP: $sdk SDK is not installed"
        exit 77
    fi
done

if command -v gtimeout >/dev/null 2>&1; then
    timeout_cmd=(gtimeout)
elif command -v timeout >/dev/null 2>&1; then
    timeout_cmd=(timeout)
elif command -v perl >/dev/null 2>&1; then
    timeout_cmd=(perl -e 'alarm shift; exec @ARGV')
else
    timeout_cmd=()
fi

run_logged() {
    local label=$1
    local seconds=$2
    local log=$3
    shift 3

    echo "iOS compile: $label"
    # Elapsed seconds per leg step, so a gate log attributes its wall time to
    # the step that spent it (the GPU leg runs in the background and its log
    # is only echoed once it has finished, so without this line its cost is
    # invisible in the job log).
    local started=$SECONDS
    local status=0
    if [[ ${#timeout_cmd[@]} -gt 0 ]]; then
        "${timeout_cmd[@]}" "$seconds" "$@" >"$log" 2>&1 || status=$?
    else
        "$@" >"$log" 2>&1 || status=$?
    fi
    local elapsed=$((SECONDS - started))
    if [[ $status -ne 0 ]]; then
        echo "ERROR: $label failed (status $status) after ${elapsed}s" >&2
        tail -n 120 "$log" >&2 || true
        return "$status"
    fi
    echo "iOS compile: $label done (${elapsed}s)"
}

mkdir -p "$build_root"

# The two SDK legs build static libraries and one plain .app, which Ninja
# produces as faithfully as Xcode. Ninja configures in about a minute where the
# Xcode generator takes seven to eight, and it honours the compiler launcher, so
# a CI host's persistent ccache turns a repeat build into cache hits (the Xcode
# generator ignores CMAKE_<LANG>_COMPILER_LAUNCHER). The GPU leg below stays on
# Xcode: its AUv3 .appex and host-app embedding use Xcode product types, and a
# Ninja configure of that tree fails CMake's Swift compiler check for iOS.
if command -v ninja >/dev/null 2>&1; then
    sdk_generator=Ninja
else
    sdk_generator=Xcode
fi

# GPU leg: compile examples/ios-auv3-gpu-smoke with PULP_ENABLE_GPU=ON.
# The SDK legs configure GPU OFF, and the example is added under
# if(IOS) with a documented GPU-ON configure, so without this leg nothing
# in CI compiles its Skia/Dawn code path. The simulator slice is enough for
# a compile gate — no device rendering. The slice is fetched into the build
# tree (never the source checkout); FindSkia.cmake then selects the
# simulator-arm64 subdir from the SDK + arch settings.
#
# The leg runs in the background while the two SDK legs build: its Xcode
# configure is minutes of mostly serial try-compile work, so overlapping it with
# the SDK builds takes it off the critical path. Its output goes to its own
# logs; the gate waits for it and fails on its status before the Simulator
# phase.
gpu_leg() {
    gpu_sdk=iphonesimulator
    gpu_build_dir="$build_root/$gpu_sdk-gpu"
    gpu_skia_dir="$build_root/skia-build-ios-simulator"

    run_logged "iOS simulator Skia GPU slice fetch" 900 "$build_root/fetch-skia-ios-simulator.log" \
        python3 "$root/tools/scripts/fetch_skia_for_release.py" \
        ios-simulator-arm64-x86_64 --dest "$gpu_skia_dir" || return

    gpu_skia_lib="$gpu_skia_dir/build/ios-gpu/lib/Release/simulator-arm64/libskia.a"
    if [[ ! -f "$gpu_skia_lib" ]]; then
        echo "ERROR: iOS simulator Skia slice missing at $gpu_skia_lib" >&2
        return 1
    fi

    run_logged "$gpu_sdk GPU configure" 1200 "$build_root/configure-$gpu_sdk-gpu.log" \
        cmake -S "$root" -B "$gpu_build_dir" -G Xcode \
        -DCMAKE_SYSTEM_NAME=iOS \
        -DCMAKE_OSX_SYSROOT="$gpu_sdk" \
        -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=16.4 \
        -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
        -DCMAKE_BUILD_TYPE=Release \
        -DPULP_BUILD_TESTS=OFF \
        -DPULP_BUILD_EXAMPLES=ON \
        -DPULP_ENABLE_GPU=ON \
        -DPULP_REQUIRE_GPU_FOR_SDK=ON \
        -DSKIA_DIR="$gpu_skia_dir" || return

    if ! grep -q '^PULP_HAS_SKIA:INTERNAL=TRUE' "$gpu_build_dir/CMakeCache.txt"; then
        echo "ERROR: $gpu_sdk GPU configure did not resolve Skia (PULP_HAS_SKIA != TRUE)" >&2
        grep -i 'skia' "$build_root/configure-$gpu_sdk-gpu.log" >&2 || true
        return 1
    fi

    run_logged "$gpu_sdk GPU example build" 1800 "$build_root/build-$gpu_sdk-gpu.log" \
        "$root/tools/ci/governed-build.sh" \
        cmake --build "$gpu_build_dir" --config Release \
        --target PulpGpuSmoke_AUv3 --target PulpGpuSmoke_HostApp_Embed \
        -- -sdk "$gpu_sdk" CODE_SIGNING_ALLOWED=NO || return

    local gpu_appex gpu_host_app
    gpu_appex=$(find "$gpu_build_dir" -type d -name "PulpGpuSmoke.appex" \
        -not -path "*/PlugIns/*" -print -quit)
    if [[ -z "$gpu_appex" ]]; then
        echo "ERROR: $gpu_sdk GPU leg did not produce PulpGpuSmoke.appex" >&2
        return 1
    fi
    echo "OK: iOS GPU smoke example compiled with PULP_ENABLE_GPU=ON (simulator Skia slice)"

    # The build above runs with CODE_SIGNING_ALLOWED=NO, which hides any bundle
    # layout that codesign rejects. Sign copies ad hoc, the way Xcode signs the
    # products, so an extension that could never be installed fails here.
    gpu_host_app=$(find "$gpu_build_dir" -type d -name "PulpGpuSmoke.app" -print -quit)
    if [[ -z "$gpu_host_app" ]]; then
        echo "ERROR: $gpu_sdk GPU leg did not produce PulpGpuSmoke.app" >&2
        return 1
    fi
    run_logged "$gpu_sdk AUv3 ad-hoc signing" 300 "$build_root/sign-$gpu_sdk-gpu.log" \
        bash "$root/tools/scripts/check_apple_bundle_signing.sh" \
        "$gpu_appex" "$gpu_host_app" || return
    echo "OK: iOS AUv3 extension and host app sign ad hoc and verify strictly"
}

# Stop each process before walking its children so it cannot spawn a new one
# between the listing and the kill, then terminate and resume it.
kill_tree() {
    local child
    kill -STOP "$1" 2>/dev/null || return 0
    for child in $(pgrep -P "$1" 2>/dev/null); do
        kill_tree "$child"
    done
    kill -TERM "$1" 2>/dev/null || true
    kill -CONT "$1" 2>/dev/null || true
}

gpu_leg_started=$SECONDS
gpu_leg >"$build_root/gpu-leg.log" 2>&1 &
gpu_leg_pid=$!
# Never leave the background leg (or the cmake/xcodebuild it spawned) running
# past an SDK-leg failure.
trap 'kill_tree "$gpu_leg_pid"' EXIT

for sdk in iphonesimulator iphoneos; do
    build_dir="$build_root/$sdk"
    configure_log="$build_root/configure-$sdk.log"
    build_log="$build_root/build-$sdk.log"
    if [[ $sdk_generator == Xcode ]]; then
        sdk_build_args=(--config Release -- -sdk "$sdk" CODE_SIGNING_ALLOWED=NO)
    else
        sdk_build_args=()
    fi

    run_logged "$sdk Release configure ($sdk_generator)" 1200 "$configure_log" \
        cmake -S "$root" -B "$build_dir" -G "$sdk_generator" \
        -DCMAKE_SYSTEM_NAME=iOS \
        -DCMAKE_OSX_SYSROOT="$sdk" \
        -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=16.3 \
        -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
        -DCMAKE_BUILD_TYPE=Release \
        -DPULP_BUILD_TESTS=OFF \
        -DPULP_BUILD_EXAMPLES=OFF \
        -DPULP_ENABLE_GPU=OFF \
        -DPULP_TEXT_SHAPING=OFF

    verify_ios_source_sdk_targets "$build_dir"

    run_logged "$sdk Release target build" 1800 "$build_log" \
        "$root/tools/ci/governed-build.sh" \
        cmake --build "$build_dir" --target "${targets[@]}" \
        ${sdk_build_args[@]+"${sdk_build_args[@]}"}

    for target in "${static_library_targets[@]}"; do
        if ! find "$build_dir" -type f -name "lib${target}.a" -print -quit \
            | grep -q .; then
            echo "ERROR: $sdk did not produce lib${target}.a" >&2
            exit 1
        fi
    done
    # The shared-client contract is an OBJECT library: Xcode archives it, Ninja
    # leaves the object. Either proves the translation unit compiled for iOS.
    if ! find "$build_dir" -type f \( -name "libpulp-ios-coremidi-shared-client-contract.a" \
            -o -name "test_coremidi_shared_client.cpp.o" \) -print -quit | grep -q .; then
        echo "ERROR: $sdk did not compile the CoreMIDI shared-client contract" >&2
        exit 1
    fi
    if ! find "$build_dir" -type d -name PulpCoreMidiHarness.app -print -quit \
        | grep -q .; then
        echo "ERROR: $sdk did not produce PulpCoreMidiHarness.app" >&2
        exit 1
    fi
done

sdk_legs_done=$SECONDS
echo "iOS compile: SDK legs total ($((sdk_legs_done - gpu_leg_started))s)"
gpu_leg_status=0
wait "$gpu_leg_pid" || gpu_leg_status=$?
trap - EXIT
cat "$build_root/gpu-leg.log"
# The GPU leg is the gate's critical path whenever this wait is non-zero.
echo "iOS compile: GPU leg total ($((SECONDS - gpu_leg_started))s, waited $((SECONDS - sdk_legs_done))s after the SDK legs)"
if [[ $gpu_leg_status -ne 0 ]]; then
    echo "ERROR: iOS GPU leg failed (status $gpu_leg_status)" >&2
    exit "$gpu_leg_status"
fi

simulator_udid=$(xcrun simctl list devices available -j | python3 -c '
import json, re, sys
data = json.load(sys.stdin)
devices = []
for runtime, entries in data["devices"].items():
    match = re.search(r"\.iOS-(\d+)-(\d+)$", runtime)
    if not match or tuple(map(int, match.groups())) < (16, 3):
        continue
    devices.extend(d for d in entries
                   if d.get("isAvailable") and "iPhone" in d.get("name", ""))
booted = next((d for d in devices if d.get("state") == "Booted"), None)
chosen = booted or (devices[0] if devices else None)
if chosen:
    print(chosen["udid"])
')
# A missing Simulator runtime is a SKIP, not a failure.
#
# This script runs in-band with the macOS Build step, and the CI golden image
# deliberately strips simulator runtimes (tools/ci/tart-provision.sh: "Trim
# simulator runtimes (large; CI plugin builds don't need them)"). Exiting
# nonzero here therefore turns the REQUIRED macos gate red on every PR, on a
# runner that was never provisioned to run this phase. The compile gate above --
# which is the part that proves iOS actually builds -- has already passed by
# this point, so the useful signal is preserved.
#
# Set PULP_IOS_REQUIRE_SIMULATOR=1 on a host that does have runtimes (a dev Mac,
# or a future provisioned lane) to make the absence fatal instead.
if [[ -z "$simulator_udid" ]]; then
    if [[ "${PULP_IOS_REQUIRE_SIMULATOR:-0}" == "1" ]]; then
        echo "ERROR: no available iPhone Simulator and PULP_IOS_REQUIRE_SIMULATOR=1" >&2
        exit 1
    fi
    echo "SKIP: no available iPhone Simulator; iOS compile gate passed, Simulator phase skipped"
    echo "      (set PULP_IOS_REQUIRE_SIMULATOR=1 to make this fatal)"
    choc_root=$(sed -n 's/^FETCHCONTENT_SOURCE_DIR_CHOC:PATH=//p' \
        "$build_root/iphonesimulator/CMakeCache.txt" | head -n 1)
    bash "$root/test/cmake/test_ios_source_syntax.sh" \
        "$root" "$build_root/iphonesimulator" "$choc_root"
    exit 0
fi

booted_here=0
if [[ $(xcrun simctl list devices -j | python3 -c '
import json, sys
udid = sys.argv[1]
data = json.load(sys.stdin)
print(next((d.get("state", "") for ds in data["devices"].values()
            for d in ds if d.get("udid") == udid), ""))
' "$simulator_udid") != "Booted" ]]; then
    run_logged "simctl boot" 180 "$build_root/simctl-boot.log" \
        xcrun simctl boot "$simulator_udid"
    booted_here=1
fi
cleanup_simulator() {
    if [[ $booted_here -eq 1 ]]; then
        xcrun simctl shutdown "$simulator_udid" >/dev/null 2>&1 || true
    fi
}
trap cleanup_simulator EXIT
run_logged "simctl bootstatus" 300 "$build_root/simctl-bootstatus.log" \
    xcrun simctl bootstatus "$simulator_udid" -b

harness_app=$(find "$build_root/iphonesimulator" -type d \
    -name PulpCoreMidiHarness.app -print -quit)
bundle_id=dev.pulp.tests.coremidi
xcrun simctl uninstall "$simulator_udid" "$bundle_id" >/dev/null 2>&1 || true
run_logged "simctl install" 180 "$build_root/simctl-install.log" \
    xcrun simctl install "$simulator_udid" "$harness_app"
container=$(xcrun simctl get_app_container "$simulator_udid" "$bundle_id" data)
result_file="$container/Documents/coremidi-result.txt"
rm -f "$result_file"
run_logged "simctl launch" 180 "$build_root/simctl-launch.log" \
    xcrun simctl launch --terminate-running-process "$simulator_udid" "$bundle_id"

# 90s, not 15s. The harness runs ~12 wait_until calls (~4s worst case each)
# plus a multi-second 4-thread send stress against a live destination disposal;
# a 15s budget produced intermittent "produced no result" that reads as a real
# failure.
for _ in {1..900}; do
    [[ -f "$result_file" ]] && break
    sleep 0.1
done
if [[ ! -f "$result_file" ]]; then
    echo "ERROR: CoreMIDI Simulator harness produced no result" >&2
    exit 1
fi
if [[ $(head -n 1 "$result_file") != "PASS" ]]; then
    echo "ERROR: CoreMIDI Simulator harness failed" >&2
    cat "$result_file" >&2
    exit 1
fi
echo "OK: iOS Simulator CoreMIDI discovery and bidirectional UMP I/O passed"

choc_root=$(sed -n 's/^FETCHCONTENT_SOURCE_DIR_CHOC:PATH=//p' \
    "$build_root/iphonesimulator/CMakeCache.txt" | head -n 1)
bash "$root/test/cmake/test_ios_source_syntax.sh" \
    "$root" "$build_root/iphonesimulator" "$choc_root"

echo "OK: iOS timeline/playback/sequence compile gate passed for simulator and device"
