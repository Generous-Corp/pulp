# An app and a CLAP plug-in whose own library, which throws, is linked after
# Pulp's Skia and Dawn archives. test/cmake/test_windows_std_exceptions.cmake
# builds and runs them.
cmake_minimum_required(VERSION 3.24)
project(PulpWindowsStdExceptions LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(Pulp CONFIG REQUIRED)

get_target_property(_links skia::skia INTERFACE_LINK_LIBRARIES)
set(_object "$<TARGET_NAME_IF_EXISTS:pulp-windows-std-exceptions-link>")
if(NOT _object IN_LIST _links OR NOT TARGET pulp-windows-std-exceptions-link)
    message(FATAL_ERROR "skia::skia does not carry pulp-windows-std-exceptions")
endif()
option(UNPROTECTED "Leave out Pulp's object: the control" OFF)
if(UNPROTECTED)
    list(REMOVE_ITEM _links "${_object}")
endif()

# Without inlining, a throw calls whichever constructor the linker kept.
add_library(thrower STATIC throw.cpp)
target_compile_options(thrower PRIVATE /Ob0)
# CMake would put the library before Pulp's. A dependency of skia::skia follows
# its archives.
set_target_properties(skia::skia PROPERTIES INTERFACE_LINK_LIBRARIES "${_links};thrower")

add_executable(app app.cpp check.cpp)
target_link_libraries(app PRIVATE Pulp::render)
target_link_options(app PRIVATE "LINKER:/MAP:${CMAKE_BINARY_DIR}/app.map")

set(PULP_PLUGIN_ENTRY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")
pulp_add_plugin(Probe SOURCES check.cpp FORMATS CLAP
    PLUGIN_NAME "PulpSDKSmokeProbe" BUNDLE_ID "com.pulp.sdksmoke" MANUFACTURER "Pulp"
    VERSION "0.1.0" CATEGORY Effect PLUGIN_CODE "SdkS" MANUFACTURER_CODE "Pulp")
target_link_options(Probe_CLAP PRIVATE "LINKER:/MAP:${CMAKE_BINARY_DIR}/plugin.map")
add_executable(load load.cpp)
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/plugin-$<CONFIG>.txt" CONTENT "$<TARGET_FILE:Probe_CLAP>")
