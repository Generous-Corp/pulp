# Read by ctest before it runs any test (TEST_INCLUDE_FILES in the root
# CMakeLists.txt). `git commit` can start `git maintenance run --auto` in the
# background. Its repack then writes into .git while a test removes the
# temporary repository it committed to, and the test fails in cleanup. Every
# test inherits this setting; entries the caller already passed stay.
set(_count 0)
if("$ENV{GIT_CONFIG_COUNT}" MATCHES "^[0-9]+$")
    set(_count "$ENV{GIT_CONFIG_COUNT}")
endif()
foreach(_setting IN ITEMS "maintenance.auto=false" "gc.auto=0")
    string(REGEX MATCH "^(.+)=(.+)$" _matched "${_setting}")
    set(ENV{GIT_CONFIG_KEY_${_count}} "${CMAKE_MATCH_1}")
    set(ENV{GIT_CONFIG_VALUE_${_count}} "${CMAKE_MATCH_2}")
    math(EXPR _count "${_count} + 1")
endforeach()
set(ENV{GIT_CONFIG_COUNT} "${_count}")
