find_package(Threads REQUIRED)
if(PULP_BUILD_TESTS AND TARGET Catch2::Catch2WithMain)
    add_executable(pulp-test-pulp-vellum-audio
        ${PULP_ROOT_DIR}/test/test_pulp_vellum_audio.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/audio_inspector_panel_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/design_materialization_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/eq_curve_view_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/multi_meter_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/register_audio_widgets_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/musical_typing_keyboard_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/musical_typing_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/piano_roll_gesture_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/piano_roll_lowering_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/piano_roll_view_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/spectrogram_view_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/standalone_typing_panel_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/step_grid_view_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/waveform_editor_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/waveform_gpu_primitives_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/waveform_recorder_view_test.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/waveform_view_test.cpp)
    # The timeline fixtures are shared with the core timeline tests.
    target_include_directories(pulp-test-pulp-vellum-audio PRIVATE ${PULP_ROOT_DIR}/test)
    target_compile_definitions(pulp-test-pulp-vellum-audio PRIVATE
        PULP_VELLUM_AUDIO_README="${CMAKE_CURRENT_SOURCE_DIR}/../README.md")
    target_link_libraries(pulp-test-pulp-vellum-audio PRIVATE
        pulp::vellum-audio Vellum::MirrorView_script Catch2::Catch2WithMain Threads::Threads)
    # The keyboard drawn on a plug-in host's CPU path and on its GPU host,
    # compared as PNG captures (ImageIO decodes them). macOS has both paths.
    if(APPLE)
        add_executable(pulp-test-vellum-keyboard-paint-path
            ${CMAKE_CURRENT_SOURCE_DIR}/keyboard_paint_path_test.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/keyboard_png_decode_mac.cpp)
        target_link_libraries(pulp-test-vellum-keyboard-paint-path PRIVATE
            pulp::vellum-audio Vellum::MirrorView_script Catch2::Catch2WithMain Threads::Threads
            "-framework ImageIO" "-framework CoreGraphics" "-framework CoreFoundation")
        catch_discover_tests(pulp-test-vellum-keyboard-paint-path PROPERTIES
            LABELS pulp-vellum-audio TIMEOUT 120)
    endif()
    include(Catch)
    catch_discover_tests(pulp-test-pulp-vellum-audio PROPERTIES LABELS pulp-vellum-audio)
endif()

if(TARGET pulp::vellum-widget-gallery AND TARGET Catch2::Catch2WithMain)
    add_executable(pulp-test-vellum-widget-gallery test_widget_gallery.cpp)
    target_link_libraries(pulp-test-vellum-widget-gallery PRIVATE
        pulp::vellum-widget-gallery Catch2::Catch2WithMain)
    include(Catch)
    catch_discover_tests(pulp-test-vellum-widget-gallery PROPERTIES LABELS pulp-vellum)
endif()
