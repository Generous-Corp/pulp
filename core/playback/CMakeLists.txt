get_filename_component(_PULP_PLAYBACK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
include(PulpPlaybackSources.cmake)
pulp_resolve_playback_sources("${_PULP_PLAYBACK_ROOT}" _PULP_PLAYBACK_SOURCES)

add_library(pulp-playback ${_PULP_PLAYBACK_SOURCES})
add_library(pulp::playback ALIAS pulp-playback)

target_compile_features(pulp-playback PUBLIC cxx_std_20)

target_include_directories(pulp-playback
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_link_libraries(pulp-playback
    PUBLIC
        pulp::runtime
        pulp::timebase
        pulp::timeline
        pulp::audio
        pulp::midi
)

# Headless conformance companion for platforms that cannot run Catch2. The
# interchange-owned runner validates the portable corpus; this playback-owned
# executable adds journal replay and rendered audio/MIDI golden proof without
# widening interchange's dependency floor.
if(NOT IOS)
    add_executable(pulp-android-fixture-runner tools/android_fixture_runner_main.cpp)
    target_compile_features(pulp-android-fixture-runner PRIVATE cxx_std_20)
    target_link_libraries(pulp-android-fixture-runner PRIVATE pulp::playback)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "WASI" OR
   CMAKE_SYSTEM_NAME STREQUAL "Emscripten" OR EMSCRIPTEN)
    target_compile_definitions(pulp-playback PRIVATE
        PULP_COMPILE_EXECUTOR_DISABLE_THREADS=1)
endif()

# The adapter target is deliberately separate from pulp-playback: the portable
# Pulp-owned interface remains installable, while the developer-supplied Link
# target never enters Pulp's install/export closure.
if(PULP_HAS_ABLETON_LINK)
    add_library(pulp_ableton_link_adapter STATIC adapters/ableton_link.cpp)
    add_library(pulp::ableton-link ALIAS pulp_ableton_link_adapter)
    target_compile_features(pulp_ableton_link_adapter PUBLIC cxx_std_20)
    target_include_directories(pulp_ableton_link_adapter
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/adapters/include>
    )
    target_link_libraries(pulp_ableton_link_adapter
        PUBLIC pulp::playback
        PRIVATE Ableton::Link)
    target_compile_definitions(pulp_ableton_link_adapter PUBLIC PULP_HAS_ABLETON_LINK=1)
    set_target_properties(pulp_ableton_link_adapter PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

# Compile the complete portable playback lane exactly as threadless WebAssembly
# consumers do. This object target is the native compile-only mirror of the
# curated WAM/WebCLAP closure.
if(PULP_BUILD_TESTS AND NOT MSVC)
    add_library(timeline-program-threadless-no-exceptions-check OBJECT
        ${_PULP_PLAYBACK_SOURCES}
        ${CMAKE_CURRENT_SOURCE_DIR}/../audio/src/finite_time_stretch.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../audio/src/realtime_time_stretch.cpp
    )
    target_compile_features(timeline-program-threadless-no-exceptions-check PRIVATE cxx_std_20)
    target_include_directories(timeline-program-threadless-no-exceptions-check PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(timeline-program-threadless-no-exceptions-check PRIVATE
        pulp::runtime pulp::timebase pulp::timeline pulp::audio pulp::midi)
    target_compile_definitions(timeline-program-threadless-no-exceptions-check PRIVATE
        PULP_COMPILE_EXECUTOR_DISABLE_THREADS=1)
    target_compile_options(timeline-program-threadless-no-exceptions-check PRIVATE
        -fno-exceptions -fno-rtti)
endif()
