# test_control_composition_export.cmake: the Standalone control composition
# reaches an installed SDK.
#
# pulp_add_plugin accepts a Standalone's CONTROL_CAPABILITIES by the composition
# the canonical Standalone control runtime holds (full or minimal), read from
# PULP_CONTROL_STANDALONE_COMPOSITION on Pulp::inspect-standalone-runtime. In the
# build tree that is the target's own property; an installed consumer reads it
# from the exported target, so the export file `cmake --install` copies must
# carry it with the build tree's value. A missing property would make an
# installed consumer fall back to the GPU rule and accept the full capability
# list against a minimal archive.
#
# Inputs: PULP_BUILD_DIR (a configured Pulp build), EXPECTED (the build-tree
# value of the property), VELLUM_UI (the tree's PULP_UI_FROM_VELLUM_IN_TREE).
#
# A tree with Pulp's own UI holds the full composition (or minimal with the GPU
# off). A tree whose UI comes from Vellum has no editor view for the full one,
# so it holds the contract composition (or minimal) instead
# (inspect/CMakeLists.txt), and never the full one.

cmake_minimum_required(VERSION 3.25)

foreach(_required PULP_BUILD_DIR EXPECTED)
    if(NOT ${_required})
        message(FATAL_ERROR "test_control_composition_export: ${_required} is required")
    endif()
endforeach()
if(VELLUM_UI)
    if(NOT EXPECTED MATCHES "^(contract|minimal)$")
        message(FATAL_ERROR "the build tree's composition is '${EXPECTED}'; a tree whose UI "
            "comes from Vellum holds contract or minimal, never full")
    endif()
elseif(NOT EXPECTED MATCHES "^(full|minimal)$")
    message(FATAL_ERROR "the build tree's composition is '${EXPECTED}', not full or minimal")
endif()

file(GLOB _exports "${PULP_BUILD_DIR}/CMakeFiles/Export/*/PulpTargets.cmake")
list(LENGTH _exports _count)
if(NOT _count EQUAL 1)
    message(FATAL_ERROR "expected one generated PulpTargets.cmake under ${PULP_BUILD_DIR}/CMakeFiles/Export, found [${_exports}]")
endif()
file(READ "${_exports}" _text)

# The block that defines the imported runtime's properties, up to its closing
# parenthesis.
string(REGEX MATCH
    "set_target_properties\\(Pulp::inspect-standalone-runtime PROPERTIES\n[^)]*\\)"
    _block "${_text}")
if(NOT _block)
    message(FATAL_ERROR "${_exports} defines no properties for Pulp::inspect-standalone-runtime")
endif()
# Control: the same block carries the runtime's link interface, so a match above
# is the runtime's own block and not an empty one.
if(NOT _block MATCHES "INTERFACE_LINK_LIBRARIES \"[^\"]*Pulp::inspect-runtime")
    message(FATAL_ERROR "the matched block is not the runtime's:\n${_block}")
endif()
if(NOT _block MATCHES "\n  PULP_CONTROL_STANDALONE_COMPOSITION \"([a-z]*)\"")
    message(FATAL_ERROR "the exported Pulp::inspect-standalone-runtime has no PULP_CONTROL_STANDALONE_COMPOSITION:\n${_block}")
endif()
if(NOT CMAKE_MATCH_1 STREQUAL EXPECTED)
    message(FATAL_ERROR "the exported composition is '${CMAKE_MATCH_1}', the build tree's is '${EXPECTED}'")
endif()
message(STATUS "control composition export: Pulp::inspect-standalone-runtime exports '${EXPECTED}'")
