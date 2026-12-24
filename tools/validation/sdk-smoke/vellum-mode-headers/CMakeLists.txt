cmake_minimum_required(VERSION 3.24)
project(PulpVellumModeHeaders LANGUAGES CXX)

# Compiles every header an SDK installed from the in-tree Vellum mode keeps
# although it has an include that does not resolve there
# (PULP_VELLUM_IN_TREE_SDK_ORPHAN_HEADERS, passed comma-separated as
# KEPT_HEADERS), each in its
# own translation unit, against the exported targets that ship them. A kept
# header must compile for a consumer; its unresolved include must sit in a
# branch this SDK never takes.
find_package(Pulp CONFIG REQUIRED)
if(NOT KEPT_HEADERS)
    message(FATAL_ERROR "KEPT_HEADERS is required")
endif()
string(REPLACE "," ";" _kept_headers "${KEPT_HEADERS}")
# The mode ships this view-free dispatch header and its declaration-only
# support. Compile it independently as a consumer of the installed SDK.
list(APPEND _kept_headers "pulp/view/editor_bridge.hpp")
set(_sources "")
foreach(_header IN LISTS _kept_headers)
    string(MAKE_C_IDENTIFIER "${_header}" _id)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/${_id}.cpp" "#include <${_header}>\n")
    list(APPEND _sources "${CMAKE_CURRENT_BINARY_DIR}/${_id}.cpp")
endforeach()
add_library(pulp_vellum_mode_headers OBJECT ${_sources})
target_compile_features(pulp_vellum_mode_headers PRIVATE cxx_std_20)
foreach(_target IN ITEMS Pulp::editor-bridge Pulp::inspect Pulp::inspect-runtime-eval)
    if(TARGET ${_target})
        target_link_libraries(pulp_vellum_mode_headers PRIVATE ${_target})
    endif()
endforeach()
