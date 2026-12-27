# What ctest gives each test for window visibility. First the environment this
# script itself runs in, then tools/cmake/PulpTestOffscreen.cmake from each
# state a caller can leave.
#   cmake -DINCLUDE_FILE=<PulpTestOffscreen.cmake> -P check_test_offscreen_environment.cmake
cmake_minimum_required(VERSION 3.24)

set(_names PULP_TEST_OFFSCREEN PULP_TEST_SHOW_WINDOWS VELLUM_TEST_OFFSCREEN VELLUM_TEST_SHOW_WINDOWS)

foreach(_name IN ITEMS PULP_TEST_OFFSCREEN VELLUM_TEST_OFFSCREEN)
    if(NOT DEFINED ENV{${_name}})
        message(SEND_ERROR "ctest ran this test without ${_name}")
    endif()
endforeach()

# check(<case> CALLER <name=value>... EXPECT <name=value>...); a name missing
# from EXPECT must be unset.
function(check case)
    cmake_parse_arguments(_arg "" "" "CALLER;EXPECT" ${ARGN})
    foreach(_name IN LISTS _names)
        unset(ENV{${_name}})
    endforeach()
    foreach(_pair IN LISTS _arg_CALLER)
        string(REGEX MATCH "^(.+)=(.+)$" _matched "${_pair}")
        set(ENV{${CMAKE_MATCH_1}} "${CMAKE_MATCH_2}")
    endforeach()
    include("${INCLUDE_FILE}")
    set(_actual "")
    foreach(_name IN LISTS _names)
        if(DEFINED ENV{${_name}})
            list(APPEND _actual "${_name}=$ENV{${_name}}")
        endif()
    endforeach()
    if(NOT "${_actual}" STREQUAL "${_arg_EXPECT}")
        message(SEND_ERROR "${case}: expected '${_arg_EXPECT}', got '${_actual}'")
    endif()
endfunction()

check("nothing set"
    EXPECT PULP_TEST_OFFSCREEN=1 VELLUM_TEST_OFFSCREEN=1)
check("the caller wants visible windows"
    CALLER PULP_TEST_SHOW_WINDOWS=1
    EXPECT PULP_TEST_OFFSCREEN=1 PULP_TEST_SHOW_WINDOWS=1
           VELLUM_TEST_OFFSCREEN=1 VELLUM_TEST_SHOW_WINDOWS=1)
check("the caller turned the default off"
    CALLER PULP_TEST_OFFSCREEN=0
    EXPECT PULP_TEST_OFFSCREEN=0 VELLUM_TEST_OFFSCREEN=0)
check("the caller's own value for Vellum stays"
    CALLER VELLUM_TEST_OFFSCREEN=0
    EXPECT PULP_TEST_OFFSCREEN=1 VELLUM_TEST_OFFSCREEN=0)
