# pulp_gpu_boundary_provider_cases() compiles the boundary suite's provider
# cases and registers their ownership ctest under exactly the same condition:
# a Vellum-UI tree whose GPU audio builds the Dawn shared-I/O provider. Each
# combination runs the helper with add_test() and set_tests_properties()
# recording what they would register.
#   -DPULP_SOURCE_DIR  the source tree
if(NOT PULP_SOURCE_DIR)
    message(FATAL_ERROR "PULP_SOURCE_DIR is required")
endif()

function(add_test)
    set_property(GLOBAL APPEND PROPERTY _registered_tests "${ARGN}")
endfunction()
function(set_tests_properties)
endfunction()

include("${PULP_SOURCE_DIR}/test/cmake/gpu_boundary_provider_cases.cmake")

# vellum-ui|shared-io|expected
foreach(_case "ON|ON|provider" "ON|OFF|none" "OFF|ON|none" "OFF|OFF|none")
    string(REPLACE "|" ";" _f "${_case}")
    list(GET _f 0 PULP_UI_FROM_VELLUM_IN_TREE)
    list(GET _f 1 PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    list(GET _f 2 _want)
    set_property(GLOBAL PROPERTY _registered_tests "")
    set(_defs PULP_CLAP_GUI=1)
    pulp_gpu_boundary_provider_cases(suite _defs)
    get_property(_registered GLOBAL PROPERTY _registered_tests)
    set(_compiled FALSE)
    if("PULP_TEST_DAWN_FROM_PROVIDER=1" IN_LIST _defs)
        set(_compiled TRUE)
    endif()
    set(_ownership FALSE)
    if(_registered MATCHES "NAME;suite-provider-ownership;COMMAND;suite;\\[\\.provider-ownership\\]")
        set(_ownership TRUE)
    endif()
    if(NOT "PULP_CLAP_GUI=1" IN_LIST _defs)
        message(FATAL_ERROR "${_case}: the caller's definitions were dropped: ${_defs}")
    endif()
    if(_want STREQUAL "provider")
        if(NOT _compiled OR NOT _ownership)
            message(FATAL_ERROR "${_case}: compiled=${_compiled} ownership-ctest=${_ownership}; both expected")
        endif()
    elseif(_compiled OR _ownership OR NOT _registered STREQUAL "")
        message(FATAL_ERROR "${_case}: compiled=${_compiled} registered=[${_registered}]; nothing expected")
    endif()
    message(STATUS "boundary provider cases: vellum-ui=${PULP_UI_FROM_VELLUM_IN_TREE} shared-io=${PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO} ${_want}")
endforeach()
