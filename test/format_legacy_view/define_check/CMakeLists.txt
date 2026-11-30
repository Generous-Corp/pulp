# Drives pulp_legacy_view_check_definitions() with a stand-in format-core whose
# interface carries CORE_MODE and a consumer that defines each value in
# CONSUMER_MODE (comma-separated). Configure only: nothing here is built.
cmake_minimum_required(VERSION 3.24)
project(legacy_view_define_check C)
include("${CMAKE_CURRENT_LIST_DIR}/../legacy_view_define_check.cmake")
add_library(fixture-format-core INTERFACE)
if(NOT CORE_MODE STREQUAL "")
    target_compile_definitions(fixture-format-core INTERFACE PULP_FORMAT_LEGACY_VIEW=${CORE_MODE})
endif()
add_library(pulp::format-core ALIAS fixture-format-core)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/consumer.c" "int consumer;\n")
add_library(consumer OBJECT EXCLUDE_FROM_ALL "${CMAKE_CURRENT_BINARY_DIR}/consumer.c")
target_link_libraries(consumer PRIVATE pulp::format-core)
string(REPLACE "," ";" _consumer_modes "${CONSUMER_MODE}")
foreach(_mode IN LISTS _consumer_modes)
    target_compile_definitions(consumer PRIVATE PULP_FORMAT_LEGACY_VIEW=${_mode})
endforeach()
pulp_legacy_view_check_definitions(fixture-format-core "${CMAKE_CURRENT_SOURCE_DIR}")
