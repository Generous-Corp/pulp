#[[
A project that declares no PERMISSIONS gets exactly the files it got before the
keyword existed. The expected bytes live in fixtures/plugin-permissions-defaults.
Pass -DUPDATE_EXPECTED=ON to rewrite them after an intended template change.
]]

include("${CMAKE_CURRENT_LIST_DIR}/plugin_permissions_harness.cmake")

set(_expected_root "${CMAKE_CURRENT_LIST_DIR}/fixtures/plugin-permissions-defaults")
set(_failures "")

foreach(_platform macos ios)
    _perm_configure("${_platform}" "${_platform}" "" _run)
    if(NOT _run_RESULT EQUAL 0)
        message(FATAL_ERROR "${_platform}: fixture failed to configure:\n${_run_LOG}")
    endif()
    if(_platform STREQUAL "macos")
        set(_files ${_PERM_MACOS_FILES})
        # The standalone app keeps CMake's own Info.plist and gets no
        # entitlements file.
        if(NOT _run_LOG MATCHES "STANDALONE-PLIST=standalone_plist-NOTFOUND")
            list(APPEND _failures "standalone: a custom Info.plist was set")
        endif()
        file(GLOB_RECURSE _standalone_ent "${_run_BUILD}/*Standalone*.entitlements")
        if(_standalone_ent)
            list(APPEND _failures "standalone: unexpected ${_standalone_ent}")
        endif()
    else()
        set(_files ${_PERM_IOS_FILES})
    endif()

    foreach(_file IN LISTS _files)
        string(REPLACE "/" "__" _flat "${_file}")
        set(_expected "${_expected_root}/${_platform}/${_flat}")
        set(_actual "${_run_BUILD}/${_file}")
        if(NOT EXISTS "${_actual}")
            list(APPEND _failures "${_platform}: ${_file} was not generated")
        elseif(UPDATE_EXPECTED)
            configure_file("${_actual}" "${_expected}" COPYONLY)
        else()
            execute_process(
                COMMAND "${CMAKE_COMMAND}" -E compare_files "${_actual}" "${_expected}"
                RESULT_VARIABLE _differs)
            if(_differs)
                list(APPEND _failures "${_platform}: ${_file} changed with no PERMISSIONS")
            endif()
        endif()
    endforeach()
endforeach()

if(_failures)
    string(REPLACE ";" "\n  " _report "${_failures}")
    message(FATAL_ERROR "Default plug-in output changed:\n  ${_report}")
endif()
message(STATUS "Plug-in output without PERMISSIONS is unchanged")
