# FindSkia.cmake
# Finds pre-built Skia libraries from skia-builder
#
# Usage:
#   set(SKIA_DIR "/path/to/skia-builder/build")
#   find_package(Skia)
#
# Provides:
#   SKIA_FOUND         - True if Skia was found
#   SKIA_INCLUDE_DIRS  - Include directories
#   SKIA_LIBRARIES     - Libraries to link
#   SKIA_ICUDTL_FILE   - Path to icudtl.dat when the slice ships one
#   PULP_SKIA_PROVIDES_DAWN - Cache: the slice's Dawn archive exists, so it is
#                             the WebGPU implementation (PulpSkiaDawnProvider)
#   skia::skia         - Imported target
#
# Backends by platform:
#   native (mac/win/linux/android/ios) - Skia Graphite on Dawn (SK_GRAPHITE + SK_DAWN)
#   Emscripten/wasm                    - Skia Ganesh on WebGL2 (SK_GANESH + SK_GL)
# The wasm slice published by skia-builder contains NO Dawn/wgpu symbols and
# exactly one Graphite object, so SK_GRAPHITE/SK_DAWN must not be defined there.

include("${CMAKE_CURRENT_LIST_DIR}/PulpMacosArchiveFloor.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/PulpSkiaDawnProvider.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/PulpSkiaIcuData.cmake")

# Start from "Skia supplies no Dawn" so every early return below leaves the
# recorded provider decision false rather than stale from a previous configure.
pulp_record_skia_dawn_provider(SKIA_FOUND FALSE)

if(NOT SKIA_DIR)
    # Default: look in external/skia-build or SKIA_DIR env var
    if(DEFINED ENV{SKIA_DIR})
        set(SKIA_DIR $ENV{SKIA_DIR})
    elseif(EXISTS "${PULP_ROOT_DIR}/external/skia-build")
        set(SKIA_DIR "${PULP_ROOT_DIR}/external/skia-build")
    endif()
endif()

# Convert to absolute path
if(SKIA_DIR AND NOT IS_ABSOLUTE "${SKIA_DIR}")
    set(SKIA_DIR "${PULP_ROOT_DIR}/${SKIA_DIR}")
endif()

if(NOT SKIA_DIR)
    message(STATUS "Skia: SKIA_DIR not set — Skia rendering disabled")
    set(SKIA_FOUND FALSE)
    return()
endif()

# Determine platform library directory.
#
# iOS layout (skia-builder chrome/m150+): a single `build/ios-gpu/lib/Release/`
# directory contains three arch subdirs — `device-arm64/`, `simulator-arm64/`,
# and `simulator-x86_64/`. Unlike the mac slice, these CANNOT be flattened
# together (they'd collide on identical library names with different arch
# slices). FindSkia.cmake selects the right arch via `_skia_ios_arch`:
#   - iphoneos SDK            → device-arm64
#   - iphonesimulator SDK on arm64 host → simulator-arm64
#   - iphonesimulator SDK on x86_64 host → simulator-x86_64
# iOS Skia uses the active SDK and requested architecture to choose the
# matching per-arch archive directory.
if(APPLE)
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        set(_skia_platform "ios")
        # Pick the right per-arch subdir under build/ios-gpu/lib/Release/.
        # CMAKE_OSX_SYSROOT names the active SDK; CMAKE_OSX_ARCHITECTURES
        # names the slice. Both are set by ios.toolchain.cmake.
        #
        # Multi-arch handling:
        # ios.toolchain.cmake defaults CMAKE_OSX_ARCHITECTURES to
        # "arm64;x86_64" for the simulator (with ONLY_ACTIVE_ARCH=NO),
        # meaning a universal simulator build expects BOTH slices to
        # link. The Skia prebuilts ship two distinct archives —
        # `simulator-arm64/libskia.a` (arm64-only) and
        # `simulator-x86_64/libskia.a` (x86_64-only) — so picking one
        # would silently produce arch-mismatch link errors for the
        # other. When BOTH archs are requested, fail loudly with the
        # remediation: set CMAKE_OSX_ARCHITECTURES to a single arch
        # (or wire a `lipo` step upstream of FindSkia that produces a
        # universal `simulator/libskia.a`). The fail is intentional —
        # a silent partial-arch link is much worse than a config-time
        # error pointing at the exact fix.
        set(_skia_ios_arch "")
        if(CMAKE_OSX_SYSROOT MATCHES "iphonesimulator|Simulator")
            set(_archs "${CMAKE_OSX_ARCHITECTURES}")
            set(_has_arm64 FALSE)
            set(_has_x86_64 FALSE)
            if(_archs MATCHES "arm64")
                set(_has_arm64 TRUE)
            endif()
            if(_archs MATCHES "x86_64")
                set(_has_x86_64 TRUE)
            endif()
            if(_has_arm64 AND _has_x86_64)
                message(FATAL_ERROR
                    "Skia (iOS Simulator): universal arm64;x86_64 builds "
                    "are not supported by the per-arch Skia layout. "
                    "The skia-builder zip ships `simulator-arm64/libskia.a` "
                    "and `simulator-x86_64/libskia.a` as separate single-"
                    "arch archives; linking one against a universal target "
                    "produces arch-mismatch errors. Fix one of:\n"
                    "  - Build a single arch: -DCMAKE_OSX_ARCHITECTURES=arm64 "
                    "(or x86_64), with -DCMAKE_XCODE_ATTRIBUTE_ONLY_ACTIVE_ARCH=YES.\n"
                    "  - Pre-fatten Skia with lipo: combine the two arch "
                    "directories into a universal `simulator/libskia.a` and "
                    "set SKIA_DIR at it directly."
                )
            elseif(_has_arm64)
                set(_skia_ios_arch "simulator-arm64")
            elseif(_has_x86_64)
                set(_skia_ios_arch "simulator-x86_64")
            else()
                # CMAKE_OSX_ARCHITECTURES empty — fall back to host arch.
                if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
                    set(_skia_ios_arch "simulator-arm64")
                else()
                    set(_skia_ios_arch "simulator-x86_64")
                endif()
            endif()
        else()
            # Device build: arm64 only.
            set(_skia_ios_arch "device-arm64")
        endif()
    else()
        set(_skia_platform "mac")
    endif()
elseif(WIN32)
    set(_skia_platform "win")
elseif(ANDROID)
    # arm64-v8a uses android-gpu. For x86_64, keep the older
    # android-x86_64-gpu lookup alongside android-gpu-x86_64 below.
    if(CMAKE_ANDROID_ARCH_ABI STREQUAL "x86_64")
        set(_skia_platform "android-x86_64")
    else()
        set(_skia_platform "android")
    endif()
elseif(EMSCRIPTEN)
    # Emscripten also sets UNIX=1, so this arm MUST precede the UNIX arm or
    # the probe below looks for build/linux-gpu/ and Skia is reported missing.
    # The wasm zip ships libs flat under build/wasm-gpu/lib/Release/ (no arch
    # subdir).
    set(_skia_platform "wasm")
elseif(UNIX)
    set(_skia_platform "linux")
else()
    message(WARNING "Skia: unsupported platform")
    set(SKIA_FOUND FALSE)
    return()
endif()

# Support both flat layout (mac/lib/) and skia-builder layout
# (build/<plat>-gpu/lib/Release/). The iOS slice keeps a per-arch subdir
# under Release/ (device-arm64 / simulator-arm64 / simulator-x86_64) so
# the device and simulator zips can be unpacked into the same tree
# without colliding; FindSkia descends into that arch dir when set.
if(EMSCRIPTEN AND PULP_WEBUI_SKIA_SIMD)
    set(_skia_lib_dir "${SKIA_DIR}/build/wasm-gpu-simd/lib/Release")
    set(_skia_include_dir "${SKIA_DIR}/build/include")
    if(NOT EXISTS "${_skia_lib_dir}/libskia.a")
        message(FATAL_ERROR "Skia: set SKIA_DIR to the unpacked wasm-gpu-simd archive.")
    endif()
elseif(EXISTS "${SKIA_DIR}/build/${_skia_platform}-gpu/lib/Release")
    set(_skia_lib_dir "${SKIA_DIR}/build/${_skia_platform}-gpu/lib/Release")
    set(_skia_include_dir "${SKIA_DIR}/build/include")
    if(_skia_ios_arch AND EXISTS "${_skia_lib_dir}/${_skia_ios_arch}")
        set(_skia_lib_dir "${_skia_lib_dir}/${_skia_ios_arch}")
    endif()
elseif(ANDROID AND CMAKE_ANDROID_ARCH_ABI STREQUAL "x86_64"
        AND EXISTS "${SKIA_DIR}/build/android-gpu-x86_64/lib/Release")
    set(_skia_lib_dir "${SKIA_DIR}/build/android-gpu-x86_64/lib/Release")
    set(_skia_include_dir "${SKIA_DIR}/build/include")
elseif(EXISTS "${SKIA_DIR}/${_skia_platform}-gpu/lib/Release")
    set(_skia_lib_dir "${SKIA_DIR}/${_skia_platform}-gpu/lib/Release")
    set(_skia_include_dir "${SKIA_DIR}/include")
    if(_skia_ios_arch AND EXISTS "${_skia_lib_dir}/${_skia_ios_arch}")
        set(_skia_lib_dir "${_skia_lib_dir}/${_skia_ios_arch}")
    endif()
elseif(ANDROID AND CMAKE_ANDROID_ARCH_ABI STREQUAL "x86_64"
        AND EXISTS "${SKIA_DIR}/android-gpu-x86_64/lib/Release")
    set(_skia_lib_dir "${SKIA_DIR}/android-gpu-x86_64/lib/Release")
    set(_skia_include_dir "${SKIA_DIR}/include")
elseif(EXISTS "${SKIA_DIR}/${_skia_platform}/lib")
    set(_skia_lib_dir "${SKIA_DIR}/${_skia_platform}/lib")
    set(_skia_include_dir "${SKIA_DIR}/include")
else()
    set(_skia_lib_dir "${SKIA_DIR}/lib")
    set(_skia_include_dir "${SKIA_DIR}/include")
endif()

# Check for core library
if(WIN32)
    set(_skia_lib_name "skia.lib")
    set(_dawn_lib_name "dawn_combined.lib")
else()
    set(_skia_lib_name "libskia.a")
    set(_dawn_lib_name "libdawn_combined.a")
endif()

# find_library doesn't work reliably in cross-compilation (Android NDK restricts
# search to sysroot). Use direct path check instead.
set(SKIA_LIBRARY "${_skia_lib_dir}/${_skia_lib_name}")
set(DAWN_LIBRARY "${_skia_lib_dir}/${_dawn_lib_name}")

# The Windows ARM64 skia-builder slice keeps its static archives under an
# `arm64/` directory below the shared Release directory. Some x64 bundles
# likewise use `x64/`; older bundles remain flat.
# Select the slice from the target architecture before probing the archives so
# an ARM64 configure cannot silently fall back to a missing flat path and then
# build a CPU-only consumer. The target comes from pulp_windows_target_arch(),
# never CMAKE_SYSTEM_PROCESSOR alone: in a Visual Studio `-A` configure that is
# the host, so an x64 build on an ARM64 host would take the ARM64 slice.
if(WIN32)
    include("${CMAKE_CURRENT_LIST_DIR}/PulpWindowsTargetArch.cmake")
    pulp_windows_target_arch(_pulp_skia_target_arch)
else()
    set(_pulp_skia_target_arch "")
endif()
if(_pulp_skia_target_arch MATCHES "^arm64(ec|x)-win$")
    # ARM64EC/ARM64X are distinct COFF machine modes.  They must consume a
    # matching producer slice; falling back to pure ARM64 or flat x64 creates
    # a configure-success/link-failure mismatch.
    string(REGEX REPLACE "-win$" "" _pulp_skia_arch_dir "${_pulp_skia_target_arch}")
    if(EXISTS "${_skia_lib_dir}/${_pulp_skia_arch_dir}/${_skia_lib_name}")
        set(_skia_lib_dir "${_skia_lib_dir}/${_pulp_skia_arch_dir}")
        set(SKIA_LIBRARY "${_skia_lib_dir}/${_skia_lib_name}")
        set(DAWN_LIBRARY "${_skia_lib_dir}/${_dawn_lib_name}")
        message(STATUS "Skia: selecting Windows ${_pulp_skia_arch_dir} archive slice")
    else()
        set(SKIA_LIBRARY "SKIA_LIBRARY-NOTFOUND")
        set(DAWN_LIBRARY "DAWN_LIBRARY-NOTFOUND")
        message(STATUS "Skia: no Windows archive slice for ${_pulp_skia_target_arch}")
    endif()
    unset(_pulp_skia_arch_dir)
elseif(_pulp_skia_target_arch STREQUAL "arm64-win")
    if(EXISTS "${_skia_lib_dir}/arm64/${_skia_lib_name}")
        set(_skia_lib_dir "${_skia_lib_dir}/arm64")
        set(SKIA_LIBRARY "${_skia_lib_dir}/${_skia_lib_name}")
        set(DAWN_LIBRARY "${_skia_lib_dir}/${_dawn_lib_name}")
        message(STATUS "Skia: selecting Windows ARM64 archive slice")
    else()
        set(SKIA_LIBRARY "SKIA_LIBRARY-NOTFOUND")
        set(DAWN_LIBRARY "DAWN_LIBRARY-NOTFOUND")
        message(STATUS "Skia: Windows ARM64 archive slice is missing")
    endif()
elseif(_pulp_skia_target_arch STREQUAL "x86_64-win"
        AND EXISTS "${_skia_lib_dir}/x64/${_skia_lib_name}")
    set(_skia_lib_dir "${_skia_lib_dir}/x64")
    set(SKIA_LIBRARY "${_skia_lib_dir}/${_skia_lib_name}")
    set(DAWN_LIBRARY "${_skia_lib_dir}/${_dawn_lib_name}")
    message(STATUS "Skia: selecting Windows x64 archive slice")
endif()

if(NOT EXISTS "${SKIA_LIBRARY}")
    set(SKIA_LIBRARY "SKIA_LIBRARY-NOTFOUND")
endif()
# The wasm slice is Ganesh/WebGL2 and ships no Dawn archive. A missing Dawn
# library there is expected, not a failure — nothing consumes DAWN_LIBRARY on
# that backend.
if(EMSCRIPTEN)
    set(DAWN_LIBRARY "DAWN_LIBRARY-NOTFOUND")
elseif(NOT EXISTS "${DAWN_LIBRARY}")
    set(DAWN_LIBRARY "DAWN_LIBRARY-NOTFOUND")
endif()

# Fail loud at CONFIGURE time if the resolved macOS Skia archive does not
# contain every requested target architecture. This mirrors the iOS
# fail-loud block above. skia-builder ships THREE mac slices (arm64 /
# x86_64 / universal) that all flatten libskia.a to the same on-disk path,
# so a SKIA_DIR pointed at the wrong slice — or a stale per-slice cache —
# would otherwise surface only as a wall of ld64 "building for macOS-x86_64
# but linking arm64" warnings followed by hundreds of undefined symbols.
# One actionable config error is far better than that spew.
if(APPLE AND NOT (CMAKE_SYSTEM_NAME STREQUAL "iOS") AND EXISTS "${SKIA_LIBRARY}")
    set(_skia_req_archs "${CMAKE_OSX_ARCHITECTURES}")
    if(_skia_req_archs STREQUAL "")
        if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
            set(_skia_req_archs "arm64")
        else()
            set(_skia_req_archs "x86_64")
        endif()
    endif()
    find_program(_skia_lipo NAMES lipo)
    if(_skia_lipo)
        execute_process(
            COMMAND "${_skia_lipo}" -archs "${SKIA_LIBRARY}"
            OUTPUT_VARIABLE _skia_have_archs
            OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE _skia_lipo_rc
            ERROR_QUIET)
        if(_skia_lipo_rc EQUAL 0)
            set(_skia_missing_archs "")
            foreach(_skia_want IN LISTS _skia_req_archs)
                string(STRIP "${_skia_want}" _skia_want)
                if(_skia_want STREQUAL "")
                    continue()
                endif()
                # lipo prints space-separated archs (e.g. "x86_64 arm64").
                # Pad both sides so a whole-token match cannot false-hit.
                string(FIND " ${_skia_have_archs} " " ${_skia_want} " _skia_hit)
                if(_skia_hit EQUAL -1)
                    list(APPEND _skia_missing_archs "${_skia_want}")
                endif()
            endforeach()
            if(_skia_missing_archs)
                message(FATAL_ERROR
                    "Skia (macOS): the resolved archive\n"
                    "    ${SKIA_LIBRARY}\n"
                    "  has architectures '${_skia_have_archs}' but this build "
                    "targets '${_skia_req_archs}' (missing: ${_skia_missing_archs}).\n"
                    "  skia-builder publishes three mac slices — arm64, x86_64, "
                    "and universal. Fix one of:\n"
                    "    - Let Pulp auto-provision the matching slice: unset "
                    "SKIA_DIR and keep PULP_SKIA_AUTOFETCH=ON (the default).\n"
                    "    - Point SKIA_DIR at a slice whose libskia.a contains "
                    "'${_skia_req_archs}' (the universal slice satisfies any "
                    "single-arch or universal mac target)."
                )
            endif()
        endif()
    endif()
    unset(_skia_req_archs)
    unset(_skia_have_archs)
    unset(_skia_missing_archs)
endif()

# A matching architecture is not enough: every object in the selected static
# archives must also support the deployment target the consumer claims.  ld64
# merely warns when a prebuilt carries a newer LC_BUILD_VERSION, so reject that
# configuration before it can produce a deceptively successful bundle.
if(APPLE AND NOT (CMAKE_SYSTEM_NAME STREQUAL "iOS")
        AND EXISTS "${SKIA_LIBRARY}" AND EXISTS "${DAWN_LIBRARY}")
    pulp_assert_macos_archive_floor(
        TARGET "${CMAKE_OSX_DEPLOYMENT_TARGET}"
        ARCHIVES "${SKIA_LIBRARY}" "${DAWN_LIBRARY}")
endif()

# ARM64EC/ARM64X must validate the actual COFF members in both GPU archives.
# A provider manifest or directory name alone cannot catch a stale pure-ARM64
# archive, which otherwise reaches the consumer as missing EC STL thunks.
if(WIN32 AND _pulp_skia_target_arch MATCHES "^arm64(ec|x)-win$"
        AND EXISTS "${SKIA_LIBRARY}" AND EXISTS "${DAWN_LIBRARY}")
    include("${CMAKE_CURRENT_LIST_DIR}/PulpWindowsArm64EcProvider.cmake")
    string(REGEX REPLACE "-win$" "" _pulp_provider_target
        "${_pulp_skia_target_arch}")
    set(PULP_WINDOWS_ARM64EC_PROVIDER_TARGET "${_pulp_provider_target}")
    set(PULP_WINDOWS_ARM64EC_PROVIDER_ARCHIVES
        "${SKIA_LIBRARY}" "${DAWN_LIBRARY}")
    pulp_windows_validate_arm64ec_provider()
    unset(_pulp_provider_target)
endif()

if(EXISTS "${SKIA_LIBRARY}" AND EXISTS "${_skia_include_dir}")
    set(SKIA_FOUND TRUE)
    # Include dirs: Skia headers, modules, and Dawn headers
    # Skia code uses both `#include "include/core/Sk*.h"` (root-relative)
    # and `#include "core/Sk*.h"` (include-relative). Add both.
    set(SKIA_INCLUDE_DIRS "${_skia_include_dir}")
    # If _skia_include_dir IS the include/ dir, also add its parent for root-relative includes
    if("${_skia_include_dir}" MATCHES "/include$")
        get_filename_component(_skia_root_dir "${_skia_include_dir}" DIRECTORY)
        list(APPEND SKIA_INCLUDE_DIRS "${_skia_root_dir}")
    endif()
    # SkParagraph, skshaper, skunicode, svg, skottie module headers.
    # skunicode added in m149+ (still in m150) — Pulp's text shaper now calls
    # `SkUnicodes::ICU::Make()` (see core/canvas/src/skia_unicode.hpp);
    # the include lives at
    # `modules/skunicode/include/SkUnicode_icu.h` in source layouts.
    foreach(_mod skparagraph skshaper skunicode svg skottie)
        if(EXISTS "${SKIA_DIR}/modules/${_mod}/include")
            list(APPEND SKIA_INCLUDE_DIRS "${SKIA_DIR}/modules/${_mod}/include")
        endif()
    endforeach()
    # Skia headers reference src/ and modules/ from the source tree.
    # If skia-src exists (built from source), add it and Dawn as include paths.
    if(EXISTS "${SKIA_DIR}/../skia-src/src/core")
        get_filename_component(_skia_src_abs "${SKIA_DIR}/../skia-src" ABSOLUTE)
        list(APPEND SKIA_INCLUDE_DIRS "${_skia_src_abs}")
        # Dawn headers (source + generated)
        if(EXISTS "${_skia_src_abs}/third_party/externals/dawn/include")
            list(APPEND SKIA_INCLUDE_DIRS "${_skia_src_abs}/third_party/externals/dawn/include")
        endif()
        # Generated Dawn headers (webgpu.h, dawn_proc_table.h)
        file(GLOB _dawn_gen_dirs "${_skia_src_abs}/out/*/gen/third_party/dawn/include")
        foreach(_d ${_dawn_gen_dirs})
            list(APPEND SKIA_INCLUDE_DIRS "${_d}")
        endforeach()
    endif()
    # Dawn headers from skia-builder
    if(EXISTS "${_skia_include_dir}/third_party/externals/dawn/include")
        list(APPEND SKIA_INCLUDE_DIRS "${_skia_include_dir}/third_party/externals/dawn/include")
    endif()
    # Generated Dawn headers
    if(EXISTS "${_skia_include_dir}/dawn")
        list(APPEND SKIA_INCLUDE_DIRS "${_skia_include_dir}")
    endif()
    # icudtl.dat — SkUnicode's ICU data file. Ships under build/share/ in the
    # skia-builder zips. Emscripten targets must --preload-file it (there is no
    # host filesystem in the browser), so export the path for consumers.
    set(SKIA_ICUDTL_FILE "")
    foreach(_icu_candidate
            "${SKIA_DIR}/build/share/icudtl.dat"
            "${SKIA_DIR}/share/icudtl.dat")
        if(EXISTS "${_icu_candidate}")
            set(SKIA_ICUDTL_FILE "${_icu_candidate}")
            break()
        endif()
    endforeach()

    # Collect ALL static libraries in the lib dir
    file(GLOB _skia_all_libs "${_skia_lib_dir}/*.a" "${_skia_lib_dir}/*.lib")

    # Skia's Android GN output also contains optional Chromium allocator-shim
    # archives. They require linker --wrap hooks for host allocation symbols
    # and are not part of Pulp's Android provider ABI; omit them from the
    # staged Android link while retaining the Skia/Dawn archives themselves.
    # `libraw_ptr.a` is the corresponding standalone Chromium raw_ptr archive;
    # it references PartitionAlloc internals that are not shipped in this
    # provider, so linking it would turn Skia's optional raw_ptr references
    # into a large set of Android undefined symbols.
    if(ANDROID)
        set(_skia_kept_libs "")
        foreach(_lib IN LISTS _skia_all_libs)
            get_filename_component(_lib_name "${_lib}" NAME)
            if(_lib_name MATCHES "^liballocator_(base|core|shim)\\.a$"
                    OR _lib_name STREQUAL "libraw_ptr.a"
                    OR (_lib_name MATCHES "^libdawn_proc.*\\.a$"
                        AND NOT _lib_name STREQUAL "libdawn_proc_compat.a"))
                continue()
            endif()
            list(APPEND _skia_kept_libs "${_lib}")
        endforeach()
        set(_skia_all_libs ${_skia_kept_libs})
    endif()

    # The wasm slice's libskottie.a has ~360 UNDEFINED skjson::* symbols and the
    # zip packages no libjsonreader.a / libskresources.a to satisfy them, so
    # linking skottie (and its libsksg.a dependency) is a hard link failure.
    # Lottie/skottie is therefore unavailable on wasm until skia-builder
    # packages those archives; tools/scripts/verify_wasm_skia_slice.py asserts
    # the undefined symbols still exist so this exclusion is removed the day
    # upstream fixes it.
    if(EMSCRIPTEN)
        set(_skia_kept_libs "")
        foreach(_lib IN LISTS _skia_all_libs)
            get_filename_component(_lib_name "${_lib}" NAME)
            if(_lib_name STREQUAL "libskottie.a" OR _lib_name STREQUAL "libsksg.a")
                continue()
            endif()
            list(APPEND _skia_kept_libs "${_lib}")
        endforeach()
        set(_skia_all_libs ${_skia_kept_libs})
        message(STATUS
            "Skia (wasm): excluding libskottie.a/libsksg.a — the published slice "
            "leaves skjson::* undefined and ships no jsonreader/skresources "
            "archive, so Lottie is unavailable on this backend")
    endif()

    # libskunicode_icu.a embeds the full ICU data package (~10.9 MB), the
    # largest single contributor to a Pulp binary. Link a copy whose data
    # object keeps only the items the linked ICU code can read (break
    # iteration, normalization, properties, locale resolution); see
    # scripts/icu_data_subset.py for the policy. PULP_ICU_DATA_SUBSET=OFF
    # links the archive unchanged. Any structural surprise falls back to the
    # unchanged archive with a warning.
    option(PULP_ICU_DATA_SUBSET
        "Link Skia's ICU archive with the ICU data trimmed to what Pulp's text stack reads" ON)
    if(APPLE AND PULP_ICU_DATA_SUBSET)
        _pulp_skia_subset_icu_data(_skia_all_libs)
    endif()

    set(SKIA_LIBRARIES ${_skia_all_libs})

    # Skia m151+ Linux prebuilts can reference Chromium BackupRefPtr /
    # PartitionAlloc support symbols without shipping a matching
    # partition_alloc archive. If the archive has those unresolved symbols and
    # no Skia-side library defines them, link a tiny Pulp-owned compatibility
    # archive after the Skia archive group. It is Linux-only and only created
    # when the inspected archive needs it.
    set(_pulp_skia_support_libraries "")
    set(_pulp_skia_needs_raw_ptr_compat FALSE)
    if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        # The m151+ Windows archive has the same standalone-packaging gap as
        # Linux. MSVC's linker reports the three missing support symbols at
        # final consumer link time, so include the no-PartitionAlloc shim.
        set(_pulp_skia_needs_raw_ptr_compat TRUE)
    elseif((CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID) AND
            CMAKE_NM AND EXISTS "${SKIA_LIBRARY}")
        execute_process(
            COMMAND "${CMAKE_NM}" -uC "${SKIA_LIBRARY}"
            RESULT_VARIABLE _pulp_skia_nm_undefined_rc
            OUTPUT_VARIABLE _pulp_skia_undefined_symbols
            ERROR_QUIET)
        if(_pulp_skia_nm_undefined_rc EQUAL 0 AND
                (_pulp_skia_undefined_symbols MATCHES "RawPtrBackupRefImpl<false>::AcquireInternal" OR
                 _pulp_skia_undefined_symbols MATCHES "PartitionAddressSpace::setup_"))
            execute_process(
                COMMAND "${CMAKE_NM}" -gC --defined-only ${_skia_all_libs}
                RESULT_VARIABLE _pulp_skia_nm_defined_rc
                OUTPUT_VARIABLE _pulp_skia_defined_symbols
                ERROR_QUIET)
            if(_pulp_skia_nm_defined_rc EQUAL 0 AND
                    NOT _pulp_skia_defined_symbols MATCHES "RawPtrBackupRefImpl<false>::AcquireInternal" AND
                    NOT _pulp_skia_defined_symbols MATCHES "PartitionAddressSpace::setup_")
                set(_pulp_skia_needs_raw_ptr_compat TRUE)
            endif()
        endif()
    endif()

    if(_pulp_skia_needs_raw_ptr_compat)
        set(_pulp_skia_raw_ptr_compat_source "")
        set(_pulp_skia_raw_ptr_compat_candidates "")
        if(DEFINED PULP_ROOT_DIR)
            list(APPEND _pulp_skia_raw_ptr_compat_candidates
                "${PULP_ROOT_DIR}/core/canvas/src/skia_chromium_raw_ptr_compat.cpp")
        endif()
        if(DEFINED PULP_SDK_DIR)
            list(APPEND _pulp_skia_raw_ptr_compat_candidates
                "${PULP_SDK_DIR}/src/pulp/canvas/skia_chromium_raw_ptr_compat.cpp")
        endif()
        foreach(_candidate IN LISTS _pulp_skia_raw_ptr_compat_candidates)
            if(EXISTS "${_candidate}")
                set(_pulp_skia_raw_ptr_compat_source "${_candidate}")
                break()
            endif()
        endforeach()

        if(_pulp_skia_raw_ptr_compat_source)
            if(NOT TARGET pulp-skia-chromium-raw-ptr-compat)
                add_library(pulp-skia-chromium-raw-ptr-compat STATIC
                    "${_pulp_skia_raw_ptr_compat_source}")
                target_compile_features(pulp-skia-chromium-raw-ptr-compat PUBLIC cxx_std_20)
                set_target_properties(pulp-skia-chromium-raw-ptr-compat PROPERTIES
                    POSITION_INDEPENDENT_CODE ON)
            endif()
            list(APPEND _pulp_skia_support_libraries pulp-skia-chromium-raw-ptr-compat)
        else()
            message(WARNING
                "Skia archive references Chromium raw_ptr support symbols, "
                "but Pulp's compatibility source was not found. Installed SDKs "
                "should ship src/pulp/canvas/skia_chromium_raw_ptr_compat.cpp.")
        endif()
    endif()

    # Skia chrome/m144+ split SkUnicode into libskunicode_core.a (definitions)
    # and libskunicode_icu.a (uses core symbols). Still split in m150. file(GLOB) returns
    # alphabetical order, so core comes first. With GNU ld's single-pass
    # static-archive resolution, the back-references from icu → core go
    # unresolved and the link fails with hundreds of
    #   undefined reference to `SkUnicode::convertUtf8ToUtf16(...)`
    # entries. Apple's ld handles back-references natively and MSVC's link
    # treats all libraries as one group, so this only bites Linux + Android.
    # Wrap the archive list in --start-group/--end-group on those platforms
    # to force the linker to keep re-scanning until all symbols are
    # resolved.
    if(SKIA_LIBRARIES AND (UNIX AND NOT APPLE))
        set(SKIA_LIBRARIES
            "-Wl,--start-group" ${SKIA_LIBRARIES} "-Wl,--end-group")
    endif()
    if(_pulp_skia_support_libraries)
        list(APPEND SKIA_LIBRARIES ${_pulp_skia_support_libraries})
    endif()

    # Backend macros. Graphite+Dawn on native; Ganesh+GL on wasm, where the
    # published slice defines zero wgpu/Dawn symbols and SK_GRAPHITE would drag
    # include/gpu/graphite/** and Dawn BackendTextures into core/canvas.
    if(EMSCRIPTEN)
        # SK_TRIVIAL_ABI is NOT optional on this slice. The wasm archive is
        # built with gn `is_trivial_abi = true`, so sk_sp inside libskia.a is
        # [[clang::trivial_abi]] (returned in a register) while a consumer
        # compiled without the macro returns it via sret. wasm-ld does not
        # reject the mismatch — it links a TRAPPING STUB, and the first
        # cross-boundary sk_sp call dies with a bare "RuntimeError:
        # unreachable" (GrGLInterfaces::MakeWebGL, on the very first frame).
        # The native slices do not set is_trivial_abi, which is why this only
        # bites the browser backend. It lives on the INTERFACE so EVERY wasm
        # target that links this slice gets it, not just the one demo.
        set(_skia_backend_defs "SK_GANESH;SK_GL;SK_TRIVIAL_ABI=[[clang::trivial_abi]]")
    else()
        set(_skia_backend_defs "SK_GRAPHITE;SK_DAWN")
    endif()
    # Every skia-builder archive Pulp consumes comes from its Release
    # directory. Skia derives SK_DEBUG from the consumer's missing NDEBUG,
    # and that changes inline SkRefCnt disposal behavior. A Debug Pulp TU
    # compiled without SK_RELEASE can therefore derive from SkRefCnt while
    # the Release archive performs the final unref: the archive leaves the
    # count at zero, then the consumer's debug-only base destructor traps
    # because it expects the debug disposer to have restored it to one.
    # Keep all consumers ABI-compatible with the prebuilt archive even when
    # Pulp itself is a Debug build.
    list(APPEND _skia_backend_defs SK_RELEASE)

    # Create imported interface target that links everything
    if(NOT TARGET skia::skia)
        add_library(skia::skia INTERFACE IMPORTED)
        set_target_properties(skia::skia PROPERTIES
            INTERFACE_INCLUDE_DIRECTORIES "${SKIA_INCLUDE_DIRS}"
            INTERFACE_COMPILE_DEFINITIONS "${_skia_backend_defs}"
            INTERFACE_LINK_LIBRARIES "${SKIA_LIBRARIES}"
        )

        # Platform frameworks
        if(WIN32)
            # Dawn's D3D12 backend references WKPDID_D3DDebugObjectName
            # (dxguid), and its SharedFence calls CompareObjectHandles, which
            # kernel32.lib does not import. The Windows SDK ships no
            # kernelbase.lib to link; the OneCore umbrella import library
            # carries it (Windows 10+, inside Pulp's floor).
            set_property(TARGET skia::skia APPEND PROPERTY
                INTERFACE_LINK_LIBRARIES dxguid onecore)
            # The archives are built without exceptions, where MSVC's standard
            # exception classes have another layout under the same names. Code
            # linked after the archives would throw with their copies. This
            # object holds the regular ones, and the linker reads objects before
            # any library. The source is the same file as Vellum's
            # gpu-runtime/src/windows_std_exceptions.cpp. Change both together, and
            # remove both when Generous-Corp/vellum issue 1568 is done.
            if(MSVC)
                if(NOT TARGET pulp-windows-std-exceptions)
                    add_library(pulp-windows-std-exceptions OBJECT
                        "${CMAKE_CURRENT_LIST_DIR}/windows_std_exceptions.cpp")
                    target_compile_features(pulp-windows-std-exceptions PRIVATE cxx_std_20)
                    target_compile_options(pulp-windows-std-exceptions PRIVATE /EHsc /Ob0)
                endif()
                set_property(TARGET skia::skia APPEND PROPERTY
                    INTERFACE_LINK_LIBRARIES "$<TARGET_OBJECTS:pulp-windows-std-exceptions>")
            endif()
        elseif(APPLE)
            # Dawn's Metal archive contains Objective-C++ objects even when
            # final targets only link from C++ sources. Explicitly linking
            # `objc` lets osxcross/ld64.lld resolve the Objective-C runtime
            # selectors emitted by those archives during Linux-hosted darwin
            # cross builds. The native macOS toolchain auto-links libobjc
            # via clang's driver, so adding it here is a no-op for native
            # builds and a fix for the cross lane.
            # iOS / macOS framework split:
            #   * macOS exposes IOKit; iOS does not (UIKit replaces it),
            #     and linking `-framework IOKit` against the iPhoneOS /
            #     iPhoneSimulator SDK fails with "framework not found".
            #   * The remaining frameworks (Metal, MetalKit, CoreFoundation,
            #     CoreGraphics, CoreText, Foundation, IOSurface, QuartzCore)
            #     are available on both platforms — split is IOKit only.
            if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
                set_property(TARGET skia::skia APPEND PROPERTY
                    INTERFACE_LINK_LIBRARIES
                        "-framework Metal;-framework MetalKit;-framework CoreFoundation;-framework CoreGraphics;-framework CoreText;-framework Foundation;-framework IOSurface;-framework QuartzCore;objc"
                )
            else()
                set_property(TARGET skia::skia APPEND PROPERTY
                    INTERFACE_LINK_LIBRARIES
                        "-framework Metal;-framework MetalKit;-framework CoreFoundation;-framework CoreGraphics;-framework CoreText;-framework Foundation;-framework IOKit;-framework IOSurface;-framework QuartzCore;objc"
                )
            endif()
        elseif(ANDROID)
            set_property(TARGET skia::skia APPEND PROPERTY
                INTERFACE_LINK_LIBRARIES
                    "vulkan;android;log;EGL;GLESv2"
            )
        endif()
    endif()

    message(STATUS "Skia: found at ${SKIA_DIR} (${_skia_platform})")
else()
    set(SKIA_FOUND FALSE)
    message(STATUS "Skia: not found at ${SKIA_DIR} — GPU rendering disabled")
endif()

# The one provider decision every GPU consumer reads (PULP_SKIA_PROVIDES_DAWN).
pulp_record_skia_dawn_provider(SKIA_FOUND "${SKIA_FOUND}" DAWN_ARCHIVE "${DAWN_LIBRARY}")
