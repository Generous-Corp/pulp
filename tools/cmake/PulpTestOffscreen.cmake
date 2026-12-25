# Read by ctest before it runs any test (TEST_INCLUDE_FILES in the root
# CMakeLists.txt). Every registered test runs with PULP_TEST_OFFSCREEN=1 unless
# the caller already set it, so window hosts present into a transparent,
# non-activating window instead of on the user's screen. A caller opts in to
# visible windows with PULP_TEST_SHOW_WINDOWS=1 (see
# pulp/platform/test_visibility.hpp).
#
# Vellum's windows read the same two settings under Vellum's names, so each one
# follows Pulp's unless the caller set it too.
if(NOT DEFINED ENV{PULP_TEST_OFFSCREEN})
    set(ENV{PULP_TEST_OFFSCREEN} 1)
endif()
foreach(_setting IN ITEMS OFFSCREEN SHOW_WINDOWS)
    if(DEFINED ENV{PULP_TEST_${_setting}} AND NOT DEFINED ENV{VELLUM_TEST_${_setting}})
        set(ENV{VELLUM_TEST_${_setting}} "$ENV{PULP_TEST_${_setting}}")
    endif()
endforeach()
