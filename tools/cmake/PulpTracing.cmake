# PulpTracing.cmake — Perfetto tracing (DEV ONLY, OFF by default).
#
# Off-by-default developer tooling. When PULP_TRACING=OFF — the default and the
# ONLY supported shipping configuration — this module defines an INTERFACE target
# (pulp::tracing) that pulls in ZERO Perfetto headers, symbols, or link inputs,
# and the macros in <pulp/runtime/trace.hpp> compile to nothing. When ON, it
# fetches the version-pinned Perfetto amalgamation (Apache-2.0), compiles it as a
# PIC static lib, links it into the interface target, and sets
# PULP_TRACING_ENABLED=1 so the trace macros light up.
#
# NEVER ship a binary built with PULP_TRACING=ON. Two guards enforce this:
#   - test/test_tracing.cpp — Catch2 "off by default" assertion (a default build
#     is OFF, so it passes in normal CI and fails loudly if ON leaks in).
#   - tools/cmake/AssertNoTracingSymbols.cmake — best-effort nm scan over the
#     `tracing-off` gate of tools/cmake/release_artifact_forbidden.json (the one
#     list every release-artifact scan reads); the authoritative guarantee is
#     this module adding no Perfetto link input when OFF.
#
# D1 (planning/2026-07-08-perfetto-tracing-plan.md §0c) proved Perfetto's
# TRACE_EVENT is NOT real-time-safe (it locks a mutex on chunk rollover), so this
# subsystem instruments UI / render / process-level and OFFLINE-audio only —
# never the live audio thread's process() path.

include_guard(GLOBAL)

option(PULP_TRACING "Perfetto tracing (dev only; OFF by default; never ship enabled)" OFF)

add_library(pulp-tracing INTERFACE)
add_library(pulp::tracing ALIAS pulp-tracing)

if(NOT PULP_TRACING)
    # OFF: no Perfetto anything. <pulp/runtime/trace.hpp> is a header-only no-op.
    return()
endif()

message(STATUS
    "Pulp: PULP_TRACING=ON — DEV ONLY Perfetto tracing is compiled in. "
    "Do NOT ship this binary (see PulpTracing.cmake).")

# The Perfetto amalgamation ships as a GitHub release ARTIFACT
# (perfetto-cpp-sdk-src.zip); it is no longer in the git tree at sdk/. Pin by
# URL + SHA-256 (URL_HASH), the same trust posture Pulp uses for Skia
# (tools/deps/manifest.json). Verified against v57.2.
#
# BOTH pins are cache variables, so a developer can move to a newer (or older)
# Perfetto release without editing this file — pass a matched pair:
#   cmake -S . -B build -DPULP_TRACING=ON \
#         -DPULP_PERFETTO_VERSION=v58.0 \
#         -DPULP_PERFETTO_SHA256=<sha256 of that release's perfetto-cpp-sdk-src.zip>
# The SHA must be a CACHE var too (not a bare set()), otherwise -D on the version
# alone would keep the old hash and FetchContent would fail the integrity check.
# To build against an already-unpacked local checkout instead of downloading,
# use CMake's native escape hatch (no Pulp-specific flag needed):
#   -DFETCHCONTENT_SOURCE_DIR_PERFETTO=/path/to/perfetto-sdk
set(PULP_PERFETTO_VERSION "v57.2" CACHE STRING "Pinned Perfetto SDK release tag")
set(PULP_PERFETTO_SHA256
    "c6fa3d89aee30f7da39402c9cd178c9f2e344544fda5c2109fd8457e319c3a2f"
    CACHE STRING "SHA-256 of the pinned Perfetto perfetto-cpp-sdk-src.zip")

include(GNUInstallDirs)  # CMAKE_INSTALL_INCLUDEDIR for the install interface
include(FetchContent)
FetchContent_Declare(perfetto
    URL "https://github.com/google/perfetto/releases/download/${PULP_PERFETTO_VERSION}/perfetto-cpp-sdk-src.zip"
    URL_HASH "SHA256=${PULP_PERFETTO_SHA256}"
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    INACTIVITY_TIMEOUT 60
)
# The archive is just perfetto.h + perfetto.cc (no CMakeLists), so MakeAvailable
# only populates — it does not add_subdirectory.
FetchContent_MakeAvailable(perfetto)

# EXCLUDE_FROM_ALL: built when something links it. A build whose runtime comes
# from another library (pulp_tracing_set_runtime_provider below) links none.
add_library(pulp-perfetto STATIC EXCLUDE_FROM_ALL "${perfetto_SOURCE_DIR}/perfetto.cc")
# BUILD_INTERFACE/INSTALL_INTERFACE rather than a bare path: with PULP_TRACING=ON
# these targets are part of the installed PulpTargets export (see
# PulpInstallRules.cmake), so a consumer building against the SDK resolves
# perfetto.h from the install tree, not from this machine's FetchContent dir.
target_include_directories(pulp-perfetto PUBLIC
    "$<BUILD_INTERFACE:${perfetto_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
# Remember where the amalgamated header lives so the install rules can ship it.
set(PULP_PERFETTO_SOURCE_DIR "${perfetto_SOURCE_DIR}" CACHE INTERNAL
    "Perfetto SDK source dir (perfetto.h/.cc) for install rules")
set_target_properties(pulp-perfetto PROPERTIES POSITION_INDEPENDENT_CODE ON)
# Silence the amalgamation's own warnings so it never trips a -Werror tree; the
# MSVC flags are the hard-won set from melatonin_perfetto (large TU + conformance).
target_compile_options(pulp-perfetto PRIVATE
    $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-w>
    $<$<CXX_COMPILER_ID:MSVC>:/bigobj;/Zc:__cplusplus;/Zc:preprocessor;/permissive->)

target_link_libraries(pulp-tracing INTERFACE pulp-perfetto)
# The header on the interface too, not only through pulp-perfetto: a build whose
# runtime another library provides links no pulp-perfetto but still compiles
# the trace macros (pulp_tracing_set_runtime_provider below).
target_include_directories(pulp-tracing INTERFACE
    "$<BUILD_INTERFACE:${perfetto_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
# Consumers include the Perfetto amalgamation through trace.hpp. Keep MSVC's
# conforming preprocessor enabled for those consumers as well as the library
# itself; otherwise leaked compatibility macros can rewrite generated enums.
target_compile_options(pulp-tracing INTERFACE
    $<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>)
target_compile_definitions(pulp-tracing INTERFACE PULP_TRACING_ENABLED=1)

# pulp_tracing_set_runtime_provider(<target>)
#
# Hands the Perfetto runtime to another library. A plug-in image holds one
# Perfetto runtime; when an integration links a library that already carries
# and exports one, Pulp must trace into it rather than add its own. <target>
# provides the track-event storage for the categories in
# <pulp/runtime/trace.hpp> (the same names in the same order, from the same
# Perfetto release as PULP_PERFETTO_VERSION; the caller checks both) and
# defines pulp::runtime::Tracing. After this call pulp::tracing links <target>
# instead of pulp-perfetto, and core/runtime/src/trace.cpp compiles with
# PULP_TRACING_EXTERNAL_RUNTIME=1, defining no runtime and no session of its
# own. Development builds only, like every PULP_TRACING=ON build.
function(pulp_tracing_set_runtime_provider provider)
    if(NOT PULP_TRACING)
        message(FATAL_ERROR "pulp_tracing_set_runtime_provider: PULP_TRACING is OFF")
    endif()
    if(NOT TARGET "${provider}")
        message(FATAL_ERROR "pulp_tracing_set_runtime_provider: no target ${provider}")
    endif()
    get_target_property(_current pulp-tracing PULP_TRACING_RUNTIME_PROVIDER)
    if(_current AND NOT _current STREQUAL provider)
        message(FATAL_ERROR
            "pulp_tracing_set_runtime_provider: the tracing runtime is already "
            "provided by ${_current}; a process image holds one")
    endif()
    get_target_property(_links pulp-tracing INTERFACE_LINK_LIBRARIES)
    list(REMOVE_ITEM _links pulp-perfetto)
    list(APPEND _links "${provider}")
    set_target_properties(pulp-tracing PROPERTIES
        INTERFACE_LINK_LIBRARIES "${_links}"
        PULP_TRACING_RUNTIME_PROVIDER "${provider}")
    target_compile_definitions(pulp-tracing INTERFACE PULP_TRACING_EXTERNAL_RUNTIME=1)
endfunction()
