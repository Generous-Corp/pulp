include(${CMAKE_SOURCE_DIR}/tools/cmake/PulpVellumRuntime.cmake)
add_library(pulp-tool-audio)
add_library(pulp::tool-audio ALIAS pulp-tool-audio)

target_include_directories(pulp-tool-audio
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_sources(pulp-tool-audio PRIVATE
    src/excerpt_service.cpp
    src/model_registry.cpp
    src/service.cpp
)

target_link_libraries(pulp-tool-audio
    PUBLIC
        pulp::audio
        pulp::runtime
)

target_include_directories(pulp-tool-audio PRIVATE
    $<BUILD_INTERFACE:${choc_SOURCE_DIR}>
)

# Reusable offline audio-file analysis lib (file metrics, assertions, spectrum
# analyzers + JSON artifacts). Promoted out of test/support so the shipped CLI
# can link it without any test/ dependency.
add_subdirectory(analysis)

# Offline probe that drives a locally installed AU instrument through the host
# stack and captures its output to a WAV. Measurement tooling: the plugins it
# targets are third-party and machine-local, so it is a manual dev tool and is
# not registered as a test.
if(APPLE AND TARGET pulp-host)
    add_executable(pulp-au-instrument-probe host-probe/au_instrument_probe.cpp)
    target_link_libraries(pulp-au-instrument-probe
        PRIVATE
            pulp-probe-guard
            pulp::host
            pulp::audio
            pulp::midi
            pulp::runtime
    )
    pulp_set_vellum_runtime_rpath(pulp-au-instrument-probe "bin")

    install(TARGETS pulp-au-instrument-probe RUNTIME DESTINATION bin)

    # Offline A/B probe for delay EFFECTS: renders one deterministic source
    # through either an installed AU effect or Pulp's own CharacterDelay and
    # captures each to a WAV, so the audio quality lab can compare sample-
    # aligned renders. Same category as the instrument probe above — the AUs it
    # can address are third-party and machine-local, so it stays a manual dev
    # tool and is not registered as a test.
    add_executable(pulp-au-effect-ab host-probe/au_effect_ab.cpp)
    target_link_libraries(pulp-au-effect-ab
        PRIVATE
            pulp-probe-guard
            pulp::host
            pulp::audio
            pulp::midi
            pulp::signal
            pulp::runtime
            "-framework AudioToolbox"
            "-framework CoreFoundation"
    )
    pulp_set_vellum_runtime_rpath(pulp-au-effect-ab "bin")

    install(TARGETS pulp-au-effect-ab RUNTIME DESTINATION bin)
endif()

# Headless CLAP host-conformance checker: scan cost, automation echo, input
# ports and state round trip against any .clap module. Needs only the CLAP
# headers and dlopen, so it links no Pulp code.
if(TARGET clap AND NOT WIN32 AND NOT IOS AND NOT ANDROID AND NOT EMSCRIPTEN)
    add_executable(pulp-clap-conformance clap-conformance/clap_conformance.cpp)
    target_link_libraries(pulp-clap-conformance PRIVATE clap ${CMAKE_DL_LIBS})
    if(APPLE)
        target_link_libraries(pulp-clap-conformance PRIVATE "-framework CoreFoundation")
    endif()
    install(TARGETS pulp-clap-conformance RUNTIME DESTINATION bin)
endif()
