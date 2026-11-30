# Refuses, at configure time, a target that compiles with one
# PULP_FORMAT_LEGACY_VIEW value while linking a format target whose interface
# carries the other. Both reach the compile line (-D...=0 -D...=1) and the
# last one wins, so the target silently builds in a mode its archive was not
# built in. A target that names the macro twice with different values of its
# own is refused the same way.
#
#   pulp_legacy_view_check_definitions(<core target> <directory>)
#
# <core target> is the target that may carry the macro on its interface
# (pulp-format-core). Every buildsystem target of <directory> is checked, and
# a target links that interface when it directly names a pulp format target
# (pulp-format*, pulp::format*).
#
# What it does not see:
#   - Transitive links. A target that reaches format-core only through another
#     library, or through a generator expression in LINK_LIBRARIES, is not
#     checked.
#   - Other directories. format_legacy_view_tests.cmake runs it over its own
#     directory (test/), so plug-ins, examples and core/ targets are not
#     checked.
#   - Definitions outside COMPILE_DEFINITIONS. A value passed through
#     COMPILE_OPTIONS (-D...), a source file's COMPILE_DEFINITIONS, a
#     directory-level definition or a generator expression is not read.
function(pulp_legacy_view_check_definitions core_target directory)
    set(_core_value "")
    if(TARGET ${core_target})
        get_target_property(_core_defs ${core_target} INTERFACE_COMPILE_DEFINITIONS)
        if(_core_defs)
            foreach(_def IN LISTS _core_defs)
                if(_def MATCHES "^PULP_FORMAT_LEGACY_VIEW=([01])$")
                    set(_core_value "${CMAKE_MATCH_1}")
                endif()
            endforeach()
        endif()
    endif()
    get_property(_targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    set(_problems "")
    foreach(_target IN LISTS _targets)
        get_target_property(_type ${_target} TYPE)
        if(_type STREQUAL "INTERFACE_LIBRARY" OR _type STREQUAL "UTILITY")
            continue()
        endif()
        get_target_property(_defs ${_target} COMPILE_DEFINITIONS)
        if(NOT _defs)
            continue()
        endif()
        set(_values "")
        foreach(_def IN LISTS _defs)
            if(_def MATCHES "^PULP_FORMAT_LEGACY_VIEW=([01])$")
                list(APPEND _values "${CMAKE_MATCH_1}")
            endif()
        endforeach()
        if("${_values}" STREQUAL "")
            continue()
        endif()
        list(REMOVE_DUPLICATES _values)
        list(LENGTH _values _count)
        if(_count GREATER 1)
            list(APPEND _problems "${_target} defines PULP_FORMAT_LEGACY_VIEW as both 0 and 1")
            continue()
        endif()
        if("${_core_value}" STREQUAL "" OR "${_values}" STREQUAL "${_core_value}")
            continue()
        endif()
        get_target_property(_links ${_target} LINK_LIBRARIES)
        if(NOT _links)
            continue()
        endif()
        foreach(_link IN LISTS _links)
            if(_link MATCHES "^(pulp-|pulp::)format")
                list(APPEND _problems
                    "${_target} compiles with PULP_FORMAT_LEGACY_VIEW=${_values} but links ${_link}, "
                    "whose interface sets PULP_FORMAT_LEGACY_VIEW=${_core_value}")
                break()
            endif()
        endforeach()
    endforeach()
    if(_problems)
        list(JOIN _problems "\n  " _text)
        message(FATAL_ERROR "conflicting PULP_FORMAT_LEGACY_VIEW definitions:\n  ${_text}")
    endif()
endfunction()
