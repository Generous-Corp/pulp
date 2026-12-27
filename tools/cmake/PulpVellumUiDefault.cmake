# Which UI a source build gets when nobody says.
#
# A platform's UI comes from Vellum when it is in both
#   - ui_from_vellum_platforms in tools/scripts/release_product_matrix.json,
#     the platforms Pulp is known to build and ship that way, and
#   - pulp.lock's vellum.sdk map, the platforms with a pinned Vellum SDK.
# A lock entry alone only says an archive exists, so it turns nothing on.
# tools/scripts/release_build_matrix.py reads the same two files for the release
# legs and the required gate; test_vellum_ui_default.py checks the two agree.

include_guard(GLOBAL)

set(_PULP_VELLUM_UI_DEFAULT_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." CACHE INTERNAL "")
set(PULP_VELLUM_UI_MATRIX_FILE "${CMAKE_CURRENT_LIST_DIR}/../scripts/release_product_matrix.json"
    CACHE FILEPATH "Release matrix that lists the platforms whose UI comes from Vellum")
mark_as_advanced(PULP_VELLUM_UI_MATRIX_FILE)

# pulp_vellum_ui_for_platform(<out>)
# ON when the platform being configured gets its UI from Vellum, else OFF.
function(pulp_vellum_ui_for_platform out)
    set(${out} OFF PARENT_SCOPE)
    include("${_PULP_VELLUM_UI_DEFAULT_ROOT}/tools/cmake/PulpVellumLock.cmake")
    file(READ "${PULP_VELLUM_UI_MATRIX_FILE}" _matrix)
    string(JSON _root_type ERROR_VARIABLE _error TYPE "${_matrix}")
    if(_error OR NOT _root_type STREQUAL "OBJECT")
        message(FATAL_ERROR "Invalid release matrix JSON: expected an object")
    endif()
    string(JSON _type ERROR_VARIABLE _error TYPE "${_matrix}" ui_from_vellum_platforms)
    if(_error)
        return()
    endif()
    if(NOT _type STREQUAL "ARRAY")
        message(FATAL_ERROR "ui_from_vellum_platforms must be an array of platform names")
    endif()
    string(JSON _count LENGTH "${_matrix}" ui_from_vellum_platforms)
    if(_count EQUAL 0)
        return()
    endif()
    string(JSON _inventory_count LENGTH "${_matrix}" platforms)
    set(_listed OFF)
    set(_index 0)
    while(_index LESS _count)
        string(JSON _type TYPE "${_matrix}" ui_from_vellum_platforms ${_index})
        if(NOT _type STREQUAL "STRING")
            message(FATAL_ERROR "ui_from_vellum_platforms must contain only platform names")
        endif()
        string(JSON _platform GET "${_matrix}" ui_from_vellum_platforms ${_index})
        set(_candidate_index 0)
        while(_candidate_index LESS _inventory_count)
            string(JSON _candidate GET "${_matrix}" platforms ${_candidate_index})
            if(_platform STREQUAL _candidate)
                break()
            endif()
            math(EXPR _candidate_index "${_candidate_index} + 1")
        endwhile()
        if(_candidate_index EQUAL _inventory_count)
            message(FATAL_ERROR "ui_from_vellum_platforms entry '${_platform}' is not in the platform inventory")
        endif()
        if(_platform STREQUAL PULP_VELLUM_LOCK_PLATFORM)
            set(_listed ON)
        endif()
        math(EXPR _index "${_index} + 1")
    endwhile()
    if(_listed AND NOT PULP_VELLUM_sdk_digest STREQUAL "")
        set(${out} ON PARENT_SCOPE)
    endif()
endfunction()

# pulp_default_vellum_ui()
# Give PULP_UI_FROM_VELLUM_IN_TREE its default, with the integration packages
# the mode needs. Call it before pulp_resolve_vellum(), which reads them all.
#
# A value the developer gave always wins. With the mode ON, a needed package
# they said nothing about is turned on with it; one they turned OFF is left for
# the configure to refuse. With the mode unset, an option the mode cannot be
# combined with means Pulp's own UI. PULP_UI=none is not checked here:
# pulp_resolve_vellum() turns these options off for it and remembers them.
function(pulp_default_vellum_ui)
    set(_needed PULP_ENABLE_PULP_VELLUM PULP_ENABLE_PULP_VELLUM_AUDIO
        PULP_ENABLE_PULP_VELLUM_GRAPH)
    if(NOT DEFINED PULP_UI_FROM_VELLUM_IN_TREE)
        pulp_vellum_ui_for_platform(_mode)
        if(_mode)
            set(_blocker "")
            foreach(_option IN LISTS _needed)
                if(DEFINED ${_option} AND NOT ${_option})
                    set(_blocker "${_option} is OFF")
                endif()
            endforeach()
            if(DEFINED PULP_ENABLE_PULP_VELLUM_COMPONENTS
                    AND NOT PULP_ENABLE_PULP_VELLUM_COMPONENTS
                    AND (NOT DEFINED PULP_ENABLE_GPU OR PULP_ENABLE_GPU))
                set(_blocker "PULP_ENABLE_PULP_VELLUM_COMPONENTS is OFF")
            endif()
            if(PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
                set(_blocker "PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF is ON")
            endif()
            if(_blocker)
                message(STATUS "Pulp: ${_blocker}, so this build uses Pulp's own UI, not Vellum's")
                set(_mode OFF)
            endif()
        endif()
        set(PULP_UI_FROM_VELLUM_IN_TREE ${_mode} CACHE BOOL
            "Serve Pulp's UI target names from an installed Vellum SDK and leave Pulp's own UI directories out")
        set(PULP_UI_FROM_VELLUM_IN_TREE ${_mode})
    endif()
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        foreach(_option IN LISTS _needed)
            if(NOT DEFINED ${_option})
                set(${_option} ON CACHE BOOL "Needed by PULP_UI_FROM_VELLUM_IN_TREE")
            endif()
        endforeach()
    endif()
endfunction()
