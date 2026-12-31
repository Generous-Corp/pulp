#[[
pulp_link_objects_behind links an object library behind an IMPORTED target in a
way that a check_cxx_source_compiles against that target survives. The control
puts $<TARGET_OBJECTS:...> on the imported target itself, which does not.

  cmake -DWORK_DIR=<scratch> [-DGENERATOR=<generator>] [-DPLATFORM=<platform>]
        -P test_link_objects_behind_imported.cmake
]]
cmake_minimum_required(VERSION 3.24)

if(NOT WORK_DIR)
    message(FATAL_ERROR "-DWORK_DIR= is required")
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
set(_source "${WORK_DIR}/source")
file(WRITE "${_source}/object.cpp" "int from_object() { return 7; }\n")
file(WRITE "${_source}/main.cpp" "int from_object();\nint main() { return from_object() == 7 ? 0 : 1; }\n")
file(WRITE "${_source}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(LinkObjectsBehindImported CXX)
include("${HELPER}")
add_library(objects OBJECT object.cpp)
add_library(archives::archives INTERFACE IMPORTED)
if(CONTROL)
    set_property(TARGET archives::archives APPEND PROPERTY
        INTERFACE_LINK_LIBRARIES "$<TARGET_OBJECTS:objects>")
else()
    pulp_link_objects_behind(archives::archives objects)
endif()
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_LIBRARIES archives::archives)
check_cxx_source_compiles("int main() { return 0; }" PROBE_COMPILES)
if(NOT PROBE_COMPILES)
    message(FATAL_ERROR "the probe against the imported target did not compile")
endif()
# The program links only if the object reaches it through the imported target.
add_executable(program main.cpp)
target_link_libraries(program PRIVATE archives::archives)
]=])

set(_configure "${CMAKE_COMMAND}" -S "${_source}"
    "-DHELPER=${CMAKE_CURRENT_LIST_DIR}/../../tools/cmake/PulpLinkObjects.cmake")
if(GENERATOR)
    list(APPEND _configure -G "${GENERATOR}")
endif()
if(PLATFORM)
    list(APPEND _configure -A "${PLATFORM}")
endif()

function(_run result_var output_var)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE _result
        OUTPUT_VARIABLE _output ERROR_VARIABLE _output)
    set(${result_var} "${_result}" PARENT_SCOPE)
    set(${output_var} "${_output}" PARENT_SCOPE)
endfunction()

_run(_result _output ${_configure} -B "${WORK_DIR}/build")
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "configure failed\n${_output}")
endif()
_run(_result _output "${CMAKE_COMMAND}" --build "${WORK_DIR}/build" --config Release)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "the object did not reach the program\n${_output}")
endif()

_run(_result _output ${_configure} -B "${WORK_DIR}/control" -DCONTROL=ON)
if(_result EQUAL 0)
    message(FATAL_ERROR "the control configured: $<TARGET_OBJECTS> on an imported target "
        "no longer breaks a compile check, so this test proves nothing\n${_output}")
endif()
if(NOT _output MATCHES "TARGET_OBJECTS")
    message(FATAL_ERROR "the control failed for another reason\n${_output}")
endif()
message(STATUS "Objects behind an imported target: ok")
