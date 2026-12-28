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
# Not on Emscripten's own search path.
find_package(VellumWebView CONFIG REQUIRED
    PATHS "${VellumWebView_ROOT}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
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
