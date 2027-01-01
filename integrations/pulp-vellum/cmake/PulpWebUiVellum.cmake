# PulpWebUiVellum.cmake: pulp_add_web_ui() on a Vellum SDK.
#
# PulpWebUi.cmake includes this when PULP_WEB_UI_FROM_VELLUM is ON. The View tree,
# canvas, renderer and browser window host come from the SDK's web view package;
# VellumWebView_ROOT names its web/view folder. Only the parameter store, which
# stays Pulp's in every Vellum UI mode, is compiled from this repository.
#
# An editor is spelled for both: PULP_WEB_UI_VELLUM_SPELLING is defined here, and
# selects <vellum/...> in examples/super-convolver/ui_spelling.hpp.

if(PULP_WEBUI_SKIA_SIMD)
    message(FATAL_ERROR "PulpWebUi: a Vellum SDK carries no SIMD Skia. Turn PULP_WEBUI_SKIA_SIMD off.")
endif()
# Verify the package before CMake reads any of its files. The lock also
# participates in regeneration so a changed pin selects a new directory.
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
set(PULP_VELLUM_LOCK_FILE "${_PULP_WEBUI_ROOT}/pulp.lock" CACHE FILEPATH "Pulp Vellum lock file")
set(_web_resolver "${_PULP_WEBUI_ROOT}/tools/scripts/vellum_web_sdk.py")
set(_web_command "${Python3_EXECUTABLE}" -I "${_web_resolver}"
    --lock "${PULP_VELLUM_LOCK_FILE}" --build "${CMAKE_BINARY_DIR}")
if(PULP_VELLUM_SDK_ARCHIVE)
    get_filename_component(_web_archive "${PULP_VELLUM_SDK_ARCHIVE}" ABSOLUTE)
    list(APPEND _web_command --archive "${_web_archive}")
endif()
if(VellumWebView_ROOT)
    get_filename_component(_web_root "${VellumWebView_ROOT}" ABSOLUTE)
    list(APPEND _web_command --root "${_web_root}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${PULP_VELLUM_LOCK_FILE}" "${_web_resolver}")
execute_process(COMMAND ${_web_command}
    RESULT_VARIABLE _web_result OUTPUT_VARIABLE _web_view ERROR_VARIABLE _web_reason
    OUTPUT_STRIP_TRAILING_WHITESPACE TIMEOUT 600)
if(NOT _web_result STREQUAL "0")
    message(FATAL_ERROR "PulpWebUi: cannot verify the Vellum web SDK (${_web_result}): ${_web_reason}")
endif()
# A previous find_package may have cached a different package in this build.
set(VellumWebView_DIR "${_web_view}/lib/cmake/VellumWebView")
find_package(VellumWebView CONFIG REQUIRED
    PATHS "${_web_view}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
add_custom_target(pulp-check-web-sdk COMMAND ${_web_command}
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" VERBATIM)
if(NOT EXISTS "${PULP_WEBUI_CHOC_INCLUDE}/choc/text/choc_JSON.h")
    message(FATAL_ERROR "PulpWebUi: pass -DPULP_WEBUI_CHOC_INCLUDE=<dir containing choc/>.")
endif()

# Same arguments as the function PulpWebUi.cmake defines without Vellum.
function(pulp_add_web_ui NAME)
    cmake_parse_arguments(ARG "" "ENTRY" "INCLUDES;ASSETS" ${ARGN})
    if(NOT ARG_ENTRY)
        message(FATAL_ERROR "pulp_add_web_ui(${NAME}): ENTRY <file.cpp> is required.")
    endif()
    # The helper adds malloc and free, and the leading underscore.
    string(REGEX MATCHALL "_pulp_[a-z0-9_]+" _exports "${_PULP_WEBUI_EXPORTED_FUNCTIONS}")
    list(TRANSFORM _exports REPLACE "^_" "")
    if(_exports)
        list(PREPEND _exports EXPORTED_FUNCTIONS)
    endif()
    if(ARG_ASSETS)
        list(PREPEND ARG_ASSETS ASSETS)
    endif()
    vellum_add_web_editor(${NAME}
        SOURCES
            ${ARG_ENTRY}
            ${_PULP_WEBUI_ROOT}/core/state/src/store.cpp
            ${_PULP_WEBUI_ROOT}/core/state/src/state_migration.cpp
            ${_PULP_WEBUI_ROOT}/core/events/src/main_thread_dispatcher.cpp
            ${_PULP_WEBUI_ROOT}/core/events/src/event_loop.cpp
            ${_PULP_WEBUI_ROOT}/core/runtime/src/runtime.cpp
            ${_PULP_WEBUI_ROOT}/core/runtime/src/identity.cpp
            ${_PULP_WEBUI_ROOT}/core/runtime/src/high_resolution_timer.cpp
        ${_exports} ${ARG_ASSETS})
    add_dependencies(${NAME} pulp-check-web-sdk)
    target_include_directories(${NAME} PRIVATE
        ${_PULP_WEBUI_ROOT}/core/platform/include
        ${_PULP_WEBUI_ROOT}/core/runtime/include
        ${_PULP_WEBUI_ROOT}/core/events/include
        ${_PULP_WEBUI_ROOT}/core/state/include
        ${_PULP_WEBUI_ROOT}/core/audio/include
        ${PULP_WEBUI_CHOC_INCLUDE}
        ${ARG_INCLUDES})
    target_compile_features(${NAME} PRIVATE cxx_std_20)
    target_compile_definitions(${NAME} PRIVATE PULP_WEB_UI_VELLUM_SPELLING=1)
    target_compile_options(${NAME} PRIVATE -O2)
    target_link_options(${NAME} PRIVATE -O2)
endfunction()
