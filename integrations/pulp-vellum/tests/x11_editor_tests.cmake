# One scripted editor per plug-in format in a real X11 window, from
# open to close. No X server is a failure, not a skip.
# Reduced builds can omit this combined test. The dedicated workflow
# builds its target by name and fails if a dependency is missing.
if(NOT TARGET vst3-sdk OR NOT TARGET pulp::format-clap-core)
    return()
endif()
find_program(PULP_XVFB_RUN xvfb-run)
find_library(PULP_X11_XTEST_LIBRARY Xtst)
find_path(PULP_X11_XTEST_INCLUDE_DIR X11/extensions/XTest.h)
if(NOT PULP_XVFB_RUN OR NOT PULP_X11_XTEST_LIBRARY OR NOT PULP_X11_XTEST_INCLUDE_DIR)
    return()
endif()
# The VST3 adapter also names Pulp's own view; this mode answers with none.
add_executable(pulp-test-editor-formats-x11
    "${PULP_ROOT_DIR}/test/test_editor_formats_x11.cpp"
    "${PULP_ROOT_DIR}/core/format/src/vst3_no_editor.cpp")
target_include_directories(pulp-test-editor-formats-x11 PRIVATE
    "${PULP_ROOT_DIR}/test" "${PULP_X11_XTEST_INCLUDE_DIR}")
target_link_libraries(pulp-test-editor-formats-x11 PRIVATE
    pulp::format-clap-core clap pulp-vellum-scripted Catch2::Catch2WithMain
    "${PULP_X11_XTEST_LIBRARY}" X11)
set_property(TARGET pulp-test-editor-formats-x11 PROPERTY CROSSCOMPILING_EMULATOR
    "${PULP_XVFB_RUN};-a;${CMAKE_COMMAND};-E;env;PULP_X11_TEST_ALLOW_INPUT=1")
include("${PULP_ROOT_DIR}/tools/cmake/PulpTestTimeout.cmake")
pulp_scaled_test_timeout(_pulp_formats_x11_timeout 180)
include(Catch)
# xvfb-run -a races when several start at once, hence the lock.
catch_discover_tests(pulp-test-editor-formats-x11
    PROPERTIES TIMEOUT "${_pulp_formats_x11_timeout}" RESOURCE_LOCK pulp_xvfb)
