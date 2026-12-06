# The shared GPU device layer (gpu-runtime): VellumGpuRuntime::{DeviceApi,
# Bootstrap, Device, SkiaLogBridge}.
#
# gpu-runtime is a self-contained subproject of the Vellum repository with no
# Pulp or Vellum dependency: the Dawn device, the image's one Dawn proc-table
# coordinator, and the Skia/Dawn renderer lock. Pulp's device targets forward
# to it on macOS, so GPU audio and rendering in one plug-in share one device
# layer and one proc table.
#
# Two ways in, the first that applies wins:
#   PULP_GPU_RUNTIME_PREFIX   an extracted vellum-gpu-runtime archive, found by
#                             exact version. PULP_GPU_RUNTIME_ARCHIVE must name
#                             that archive: its sha256 must equal pulp.lock's
#                             vellum.gpu_runtime_digest and the prefix must hold
#                             exactly its files, else configure stops;
#   source mode (default)     the pinned Vellum commit below, built from its
#                             gpu-runtime/ directory against Pulp's own Skia.
#                             Source is pinned by commit (pulp.lock vellum.sha),
#                             not by archive, so the archive digests do not apply.
#
# Either way the package checks Dawn against its renderer lock, which must name
# the Skia asset Pulp resolved (tools/deps/audit.py --strict asserts the same).
#
# Sets PULP_HAS_GPU_RUNTIME when the targets exist.

include("${CMAKE_CURRENT_LIST_DIR}/PulpVellumLock.cmake")

set(PULP_GPU_RUNTIME_PREFIX "" CACHE PATH
    "An extracted vellum-gpu-runtime archive; empty builds the pinned source")
set(PULP_GPU_RUNTIME_ARCHIVE "" CACHE FILEPATH
    "The gpu-runtime archive PULP_GPU_RUNTIME_PREFIX was extracted from")

# OFF builds Pulp's own device sources on macOS too, the layer every other
# platform still uses; it keeps that mode compilable where it can gate.
option(PULP_USE_GPU_RUNTIME "On macOS, forward the GPU device layer to gpu-runtime" ON)

include("${CMAKE_CURRENT_LIST_DIR}/PulpGpuRuntimeRecord.cmake")

set(PULP_HAS_GPU_RUNTIME FALSE)
if(NOT PULP_USE_GPU_RUNTIME OR NOT (APPLE AND NOT PULP_IOS) OR NOT PULP_SKIA_PROVIDES_DAWN
   OR NOT SKIA_DIR)
    return()
endif()

if(PULP_GPU_RUNTIME_PREFIX)
    pulp_check_gpu_runtime_record("${PULP_GPU_RUNTIME_PREFIX}" "${PULP_GPU_RUNTIME_COMMIT}")
    pulp_check_gpu_runtime_archive("${PULP_GPU_RUNTIME_PREFIX}"
        "${PULP_GPU_RUNTIME_ARCHIVE}" "${PULP_VELLUM_gpu_runtime_digest}")
    set(GPU_RUNTIME_SKIA_DIR "${SKIA_DIR}")
    get_directory_property(_pulp_gpu_runtime_imported_before IMPORTED_TARGETS)
    pulp_find_gpu_runtime_package(${PULP_GPU_RUNTIME_VERSION} "${PULP_GPU_RUNTIME_PREFIX}"
        _pulp_gpu_runtime_error)
    if(_pulp_gpu_runtime_error)
        message(FATAL_ERROR "Pulp: ${_pulp_gpu_runtime_error}")
    endif()
    # The package's imported targets are local to this directory, and core/platform
    # and the other subsystems are added before it, so they could not resolve the
    # device layer their link interfaces name. Source mode defines real targets,
    # which are global already.
    pulp_promote_imported_targets_global("${_pulp_gpu_runtime_imported_before}")
    unset(_pulp_gpu_runtime_imported_before)
    unset(_pulp_gpu_runtime_error)
else()
    include(FetchContent)
    # Without a registered source every nested configure (ctest drivers share
    # HOME) clones the repository again; setup.sh --deps-only primes the entry
    # this resolves to. The path stays the repository root: SOURCE_SUBDIR
    # still selects gpu-runtime/ for an overridden source.
    pulp_register_fetchcontent_source(vellum_gpu_runtime REF ${PULP_GPU_RUNTIME_COMMIT})
    if(PULP_FETCHCONTENT_SOURCE_IS_SHARED_VELLUM_GPU_RUNTIME
       AND FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME)
        pulp_check_shared_gpu_runtime_source(
            "${FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME}" "${PULP_GPU_RUNTIME_COMMIT}")
    endif()
    FetchContent_Declare(
        vellum_gpu_runtime
        GIT_REPOSITORY https://github.com/Generous-Corp/vellum.git
        GIT_TAG ${PULP_GPU_RUNTIME_COMMIT}
        SOURCE_SUBDIR gpu-runtime
    )
    set(GPU_RUNTIME_SKIA_DIR "${SKIA_DIR}" CACHE PATH "" FORCE)
    set(GPU_RUNTIME_REQUIRE_DEVICE ON CACHE BOOL "" FORCE)
    set(GPU_RUNTIME_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    # The package installs beside Pulp's SDK; the SDK already ships the Skia
    # provider tree its Dawn comes from, so the Dawn library is not copied.
    set(GPU_RUNTIME_INSTALL ON CACHE BOOL "" FORCE)
    set(GPU_RUNTIME_INSTALL_DAWN OFF CACHE BOOL "" FORCE)
    set(GPU_RUNTIME_BENCHMARK ${PULP_BENCHMARK} CACHE BOOL "" FORCE)
    set(GPU_RUNTIME_HOST_OWNS_DAWN_PROCS ${PULP_DAWN_PROCS_HOST_OWNED} CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(vellum_gpu_runtime)
    get_directory_property(_pulp_gpu_runtime_version
        DIRECTORY "${vellum_gpu_runtime_SOURCE_DIR}/gpu-runtime" DEFINITION PROJECT_VERSION)
    if(NOT _pulp_gpu_runtime_version STREQUAL PULP_GPU_RUNTIME_VERSION)
        message(FATAL_ERROR
            "Pulp: gpu-runtime at ${PULP_GPU_RUNTIME_COMMIT} is version "
            "${_pulp_gpu_runtime_version}, not the pinned ${PULP_GPU_RUNTIME_VERSION}")
    endif()
endif()

foreach(_pulp_gpu_runtime_target DeviceApi Bootstrap Device SkiaLogBridge)
    if(NOT TARGET VellumGpuRuntime::${_pulp_gpu_runtime_target})
        message(FATAL_ERROR
            "Pulp: gpu-runtime did not provide VellumGpuRuntime::${_pulp_gpu_runtime_target}")
    endif()
endforeach()
# The benchmark hooks change gpu-runtime's GpuCompute vtable, and an image links
# one device library, so the flavour is global and must match PULP_BENCHMARK
# (itself a global definition). Its DeviceApi target records the flavour it
# was built with; a prefix package built the other way is refused here rather
# than at the first benchmark consumer.
get_target_property(_pulp_gpu_runtime_api_defs VellumGpuRuntime::DeviceApi
    INTERFACE_COMPILE_DEFINITIONS)
if(NOT _pulp_gpu_runtime_api_defs)
    set(_pulp_gpu_runtime_api_defs "")
endif()
pulp_check_gpu_runtime_benchmark_flavour("${_pulp_gpu_runtime_api_defs}" "${PULP_BENCHMARK}")
unset(_pulp_gpu_runtime_api_defs)
set(PULP_HAS_GPU_RUNTIME TRUE)
# Every consumer must agree on what pulp::render::GpuSurface names
# (pulp/platform/gpu_fwd.hpp), so the switch travels with pulp::platform.
# The headers the switch selects (<gpu_runtime/...>) travel with it: DeviceApi
# is header-only, so this adds include directories and no second copy of any
# gpu-runtime archive. gpu-runtime-mode-consistency checks that every target
# carrying the define also links DeviceApi. The property is appended directly:
# target_link_libraries() from outside pulp-platform's own directory records
# a directory-scope marker beside the entry, which every reader of the link
# interface would then see.
target_compile_definitions(pulp-platform INTERFACE PULP_GPU_RUNTIME=1)
set_property(TARGET pulp-platform APPEND PROPERTY
    INTERFACE_LINK_LIBRARIES VellumGpuRuntime::DeviceApi)
