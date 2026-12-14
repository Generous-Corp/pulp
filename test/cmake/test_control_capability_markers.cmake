# test_control_capability_markers.cmake: a control capability's artifact marker
# is spelled the way the broker derives it.
#
# The broker accepts a host only when its binary carries, for each declared
# capability, PULP_INSPECT_CAPABILITY_<adapter id, upper-cased, every
# non-alphanumeric as _>_V1 (artifact_marker in inspect/src/control_manifest.cpp).
# The build-time shipping scan (tools/cmake/check_control_shipping_artifact.cmake)
# and every marker array under inspect/src spell those markers by hand. A copy
# that drifts passes the build-time scan and is refused by the broker at
# host-prepare-installed, so the host never launches.
#
# Checks, against capability_definitions.inc:
#   - each scan contract is paired with the marker the broker derives for it;
#   - each capability marker literal in a source or header anywhere under
#     inspect/ (MARKER_SCAN_ROOT) is one the broker can derive. The control is that the scan pairs and the literals are found at
#     all (a parse that finds none fails rather than passing empty).
#
# Inputs: PULP_SOURCE_DIR; optional MARKER_SCAN_ROOT (default inspect/).

cmake_minimum_required(VERSION 3.25)

if(NOT PULP_SOURCE_DIR)
    message(FATAL_ERROR "test_control_capability_markers: PULP_SOURCE_DIR is required")
endif()

function(_broker_marker adapter_id out)
    string(TOUPPER "${adapter_id}" _upper)
    string(REGEX REPLACE "[^A-Z0-9]" "_" _upper "${_upper}")
    set(${out} "PULP_INSPECT_CAPABILITY_${_upper}_V1" PARENT_SCOPE)
endfunction()

file(STRINGS "${PULP_SOURCE_DIR}/inspect/include/pulp/inspect/capability_definitions.inc"
    _definitions REGEX "^PULP_INSPECT_CAPABILITY\\(")
set(_derived "")
foreach(_line IN LISTS _definitions)
    if(NOT _line MATCHES "^PULP_INSPECT_CAPABILITY\\([A-Za-z0-9]+, \"([^\"]+)\", \"([^\"]+)\"")
        message(FATAL_ERROR "unparsed capability definition: ${_line}")
    endif()
    set(_adapter "${CMAKE_MATCH_1}")
    set(_contract "${CMAKE_MATCH_2}")
    _broker_marker("${_adapter}" _marker)
    string(MAKE_C_IDENTIFIER "${_contract}" _key)
    set(_marker_for_${_key} "${_marker}")
    list(APPEND _derived "${_marker}")
endforeach()
list(LENGTH _derived _derived_count)
if(_derived_count LESS 20)
    message(FATAL_ERROR "found only ${_derived_count} capability definitions; the parse is broken")
endif()

file(READ "${PULP_SOURCE_DIR}/tools/cmake/check_control_shipping_artifact.cmake" _scan)
if(NOT _scan MATCHES "set\\(_capability_contracts([^)]*)\\)[ \t\r\n]*set\\(_capability_markers([^)]*)\\)")
    message(FATAL_ERROR "the shipping scan's capability lists were not found")
endif()
set(_contracts "${CMAKE_MATCH_1}")
set(_markers "${CMAKE_MATCH_2}")
string(REGEX REPLACE "[ \t\r\n]+" ";" _contracts "${_contracts}")
string(REGEX REPLACE "[ \t\r\n]+" ";" _markers "${_markers}")
list(REMOVE_ITEM _contracts "")
list(REMOVE_ITEM _markers "")
list(LENGTH _contracts _contract_count)
list(LENGTH _markers _marker_count)
if(_contract_count LESS 20 OR NOT _contract_count EQUAL _marker_count)
    message(FATAL_ERROR
        "the shipping scan pairs ${_contract_count} contracts with ${_marker_count} markers")
endif()
set(_failures "")
math(EXPR _last "${_contract_count} - 1")
foreach(_index RANGE ${_last})
    list(GET _contracts ${_index} _contract)
    list(GET _markers ${_index} _marker)
    string(MAKE_C_IDENTIFIER "${_contract}" _key)
    if(NOT DEFINED _marker_for_${_key})
        string(APPEND _failures "\n  scan: ${_contract} is not a defined capability")
    elseif(NOT "PULP_INSPECT_CAPABILITY_${_marker}_V1" STREQUAL "${_marker_for_${_key}}")
        string(APPEND _failures
            "\n  scan: ${_contract} is paired with PULP_INSPECT_CAPABILITY_${_marker}_V1; "
            "the broker looks for ${_marker_for_${_key}}")
    endif()
endforeach()

# Markers can live in any source or header under inspect/, at any depth.
if(NOT MARKER_SCAN_ROOT)
    set(MARKER_SCAN_ROOT "${PULP_SOURCE_DIR}/inspect")
endif()
# The patterns are built from bare suffixes: a literal source glob here would
# read to dead_test_guard.py as a reference to every test source.
set(_patterns "")
foreach(_suffix IN ITEMS cpp mm hpp h inc)
    list(APPEND _patterns "${MARKER_SCAN_ROOT}/*.${_suffix}")
endforeach()
file(GLOB_RECURSE _sources ${_patterns})
set(_literal_count 0)
foreach(_source IN LISTS _sources)
    file(STRINGS "${_source}" _lines REGEX "\"PULP_INSPECT_CAPABILITY_[A-Z0-9_]+_V1")
    foreach(_line IN LISTS _lines)
        string(REGEX MATCHALL "PULP_INSPECT_CAPABILITY_[A-Z0-9_]+_V1" _found "${_line}")
        foreach(_literal IN LISTS _found)
            math(EXPR _literal_count "${_literal_count} + 1")
            if(NOT _literal IN_LIST _derived)
                file(RELATIVE_PATH _relative "${MARKER_SCAN_ROOT}" "${_source}")
                string(APPEND _failures
                    "\n  ${_relative}: ${_literal} is no marker the broker derives")
            endif()
        endforeach()
    endforeach()
endforeach()
if(_literal_count LESS 20)
    message(FATAL_ERROR "found only ${_literal_count} capability marker literals under ${MARKER_SCAN_ROOT}")
endif()

if(_failures)
    message(FATAL_ERROR "control capability markers the broker would refuse:${_failures}")
endif()
message(STATUS "control capability markers: ${_contract_count} scan pairs and "
    "${_literal_count} source literals match the broker's derivation")
