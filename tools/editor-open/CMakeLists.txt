# pulp-editor-open-oop-probe — what a host window shows while an AU editor
# opens out of process (AUHostingService, as Logic hosts AU v2). macOS only.
if(APPLE AND NOT IOS)
    add_executable(pulp-editor-open-oop-probe editor_open_oop_probe.mm)
    set_source_files_properties(editor_open_oop_probe.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_features(pulp-editor-open-oop-probe PRIVATE cxx_std_20)
    target_link_libraries(pulp-editor-open-oop-probe PRIVATE pulp-probe-guard
        "-framework AppKit" "-framework AudioToolbox" "-framework CoreAudioKit"
        "-framework CoreGraphics" "-framework ImageIO" "-framework QuartzCore")
endif()

# pulp-host-lane-probe — load built plug-in bundles into one host process and
# record load, audio with the editor closed/open, and the editor's open /
# resize / close / reopen read-back. Data for a paired host-lane comparison.
if(APPLE AND NOT IOS AND TARGET pulp::host)
    add_executable(pulp-host-lane-probe host_lane_probe.mm)
    set_source_files_properties(host_lane_probe.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_features(pulp-host-lane-probe PRIVATE cxx_std_20)
    target_link_libraries(pulp-host-lane-probe PRIVATE pulp::host pulp-probe-guard
        "-framework AppKit" "-framework AudioToolbox" "-framework CoreGraphics" "-framework ImageIO")
    # The probe must not load a GPU runtime of its own: a host that already
    # holds a dylib with a plug-in's install name makes dyld bind the plug-in
    # to the host's copy, which is the very behavior the probe observes.
    target_link_options(pulp-host-lane-probe PRIVATE "-Wl,-dead_strip_dylibs")
endif()

# pulp-editor-ab-probe: one plug-in bundle (CLAP, VST3 or AU v2) hosted through its own format
# API, editor off-screen, a script of input events; writes the observations editor_ab.py
# compares between two builds. Links no Pulp runtime so it observes the plug-in as a DAW would.
if(APPLE AND NOT IOS AND TARGET clap)
    add_executable(pulp-editor-ab-probe editor_ab_probe.mm)
    set_source_files_properties(editor_ab_probe.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_features(pulp-editor-ab-probe PRIVATE cxx_std_20)
    # VST3 hosting needs the developer-fetched SDK; without it the probe hosts CLAP and AU only.
    if(TARGET vst3-sdk)
        target_link_libraries(pulp-editor-ab-probe PRIVATE vst3-sdk)
        target_compile_definitions(pulp-editor-ab-probe PRIVATE EDITOR_AB_WITH_VST3=1)
    endif()
    target_link_libraries(pulp-editor-ab-probe PRIVATE pulp-probe-guard clap
        "-framework AppKit" "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreAudioKit"
        "-framework Metal" "-framework QuartzCore")
    # Same reason as the host-lane probe: hold no GPU runtime a plug-in could bind to.
    target_link_options(pulp-editor-ab-probe PRIVATE "-Wl,-dead_strip_dylibs")
endif()

# pulp-editor-ab-fixture: a CLAP effect whose editor misbehaves on request (EDITOR_AB_FIXTURE_MODE),
# so the probe's observations can be checked against known answers. Loaded by path, never installed.
if(APPLE AND NOT IOS AND TARGET clap)
    add_library(pulp-editor-ab-fixture MODULE fixture/editor_ab_fixture.mm)
    set_source_files_properties(fixture/editor_ab_fixture.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_features(pulp-editor-ab-fixture PRIVATE cxx_std_20)
    target_link_libraries(pulp-editor-ab-fixture PRIVATE clap
        "-framework AppKit" "-framework Metal" "-framework QuartzCore")
    set_target_properties(pulp-editor-ab-fixture PROPERTIES
        BUNDLE TRUE BUNDLE_EXTENSION clap OUTPUT_NAME EditorAbFixture
        MACOSX_BUNDLE_BUNDLE_NAME EditorAbFixture
        MACOSX_BUNDLE_GUI_IDENTIFIER org.pulp.editor-ab-fixture)
endif()

if(WIN32 AND TARGET clap)
    add_executable(pulp-editor-ab-probe editor_ab_probe_win.cpp)
    target_compile_features(pulp-editor-ab-probe PRIVATE cxx_std_20)
    target_compile_definitions(pulp-editor-ab-probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(pulp-editor-ab-probe PRIVATE clap user32 psapi)
    if(MINGW)
        target_link_options(pulp-editor-ab-probe PRIVATE -municode)
    endif()

    if(PULP_BUILD_TESTS)
        add_library(pulp-editor-ab-fixture MODULE fixture/editor_ab_fixture_win.cpp)
        target_compile_features(pulp-editor-ab-fixture PRIVATE cxx_std_20)
        target_compile_definitions(pulp-editor-ab-fixture PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(pulp-editor-ab-fixture PRIVATE clap user32 gdi32)
        set_target_properties(pulp-editor-ab-fixture PROPERTIES
            PREFIX "" SUFFIX ".clap" OUTPUT_NAME EditorAbFixture)

    endif()
endif()

option(PULP_BUILD_EDITOR_AB_NONMAC "Build the Windows/Linux CLAP editor smoke probe" OFF)
if(PULP_BUILD_EDITOR_AB_NONMAC)
    if(NOT TARGET clap OR NOT (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
        message(FATAL_ERROR "PULP_BUILD_EDITOR_AB_NONMAC requires CLAP on Windows or Linux")
    endif()
    add_executable(pulp-editor-ab-nonmac-probe nonmac/probe.cpp)
    target_compile_features(pulp-editor-ab-nonmac-probe PRIVATE cxx_std_20)
    target_link_libraries(pulp-editor-ab-nonmac-probe PRIVATE pulp-probe-guard clap)
    if(MINGW)
        target_link_options(pulp-editor-ab-nonmac-probe PRIVATE -municode)
    endif()
    if(WIN32)
        target_link_libraries(pulp-editor-ab-nonmac-probe PRIVATE user32 gdi32 psapi)
    else()
        find_package(X11 REQUIRED)
        target_link_libraries(pulp-editor-ab-nonmac-probe PRIVATE X11::X11 ${CMAKE_DL_LIBS})
    endif()
endif()
