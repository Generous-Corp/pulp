# check_installed_host_header_closure.cmake: the installed host's public headers
# stay out of the data plane.
#
# control_installed_host.hpp and control_host_observability_bundle.hpp hold a
# ControlTelemetryTap only by shared_ptr and declare it rather than include it,
# so a file that includes them does not compile the data-plane headers
# (value_channel_telemetry.hpp and, through it, triple_buffer.hpp). This walks
# the #include closure of each over Pulp's own include roots and fails when it
# reaches pulp/dataplane/ or pulp/runtime/triple_buffer.hpp. The control is
# control_telemetry_tap.hpp, which must reach them, so a walk that resolves
# nothing cannot pass.
#
# Inputs: PULP_SOURCE_DIR.

cmake_minimum_required(VERSION 3.25)
if(NOT PULP_SOURCE_DIR)
    message(FATAL_ERROR "check_installed_host_header_closure: PULP_SOURCE_DIR is required")
endif()

file(GLOB _roots LIST_DIRECTORIES true "${PULP_SOURCE_DIR}/core/*/include")
list(APPEND _roots "${PULP_SOURCE_DIR}/inspect/include")

function(_closure header out)
    set(_queue "${header}")
    set(_seen "")
    while(_queue)
        list(POP_FRONT _queue _name)
        if(_name IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen "${_name}")
        set(_path "")
        foreach(_root IN LISTS _roots)
            if(EXISTS "${_root}/${_name}")
                set(_path "${_root}/${_name}")
                break()
            endif()
        endforeach()
        if(NOT _path)
            continue()
        endif()
        file(STRINGS "${_path}" _lines REGEX "^[ \t]*#[ \t]*include[ \t]*[<\"]pulp/")
        foreach(_line IN LISTS _lines)
            if(_line MATCHES "[<\"](pulp/[^>\"]+)[>\"]")
                list(APPEND _queue "${CMAKE_MATCH_1}")
            endif()
        endforeach()
    endwhile()
    set(${out} "${_seen}" PARENT_SCOPE)
endfunction()

function(_data_plane closure out)
    set(_hits "")
    foreach(_name IN LISTS closure)
        if(_name MATCHES "^pulp/dataplane/" OR _name STREQUAL "pulp/runtime/triple_buffer.hpp")
            list(APPEND _hits "${_name}")
        endif()
    endforeach()
    set(${out} "${_hits}" PARENT_SCOPE)
endfunction()

_closure(pulp/inspect/control_telemetry_tap.hpp _control)
_data_plane("${_control}" _control_hits)
if(NOT "pulp/runtime/triple_buffer.hpp" IN_LIST _control_hits)
    message(FATAL_ERROR "control: control_telemetry_tap.hpp no longer reaches triple_buffer.hpp, "
        "so this walk cannot show the installed host headers avoid it")
endif()

set(_failures "")
foreach(_header IN ITEMS pulp/inspect/control_installed_host.hpp
        pulp/inspect/control_host_observability_bundle.hpp)
    _closure(${_header} _seen)
    list(LENGTH _seen _count)
    if(_count LESS 10)
        message(FATAL_ERROR "${_header}: the include walk found only ${_count} headers")
    endif()
    _data_plane("${_seen}" _hits)
    if(_hits)
        string(APPEND _failures "\n  ${_header} reaches ${_hits}")
    endif()
endforeach()
if(_failures)
    message(FATAL_ERROR "installed host headers pull in the data plane:${_failures}")
endif()
message(STATUS "installed host headers stay out of the data plane")
