# Install step, after the Vellum SDK's sdk/ tree is copied (PulpInstallRules.cmake).
# When that SDK was staged by bundle_vellum_sdk.py, the staging holds the whole
# release archive: the Vellum CLI (vellum_cli.py) and the tooling it runs (node,
# ui, design-ir, web, templates) beside sdk/. Copy those too, so the installed
# SDK carries the same Vellum a release does and `pulp ui` and the other Vellum
# forwards reach a Vellum CLI. Only the top-level entries the staging's manifest
# records are copied; PulpVellumSdkInstallRecord.cmake then checks every copied
# file against that manifest. A Vellum that was not staged (a local Vellum_DIR)
# carries only sdk/.
#   PULP_VELLUM_SDK_ROOT, PULP_VELLUM_SDK_DEST
# A generated cmake_install.cmake sets no policies, and CMake 3 then has no
# IN_LIST and drops empty list elements.
cmake_policy(VERSION 3.24)
get_filename_component(_pulp_vellum_staging "${PULP_VELLUM_SDK_ROOT}/.." ABSOLUTE)
set(_pulp_vellum_manifest "${_pulp_vellum_staging}/pulp-sdk-manifest.txt")
if(NOT EXISTS "${_pulp_vellum_staging}/pulp-sdk-digest.txt" OR NOT EXISTS "${_pulp_vellum_manifest}")
    return()
endif()
file(STRINGS "${_pulp_vellum_manifest}" _pulp_vellum_lines)
list(POP_FRONT _pulp_vellum_lines _pulp_vellum_head)
if(NOT _pulp_vellum_head MATCHES "^pulp\\.vellum-sdk-manifest\\.v3\t")
    return()
endif()
set(_pulp_vellum_top "")
foreach(_line IN LISTS _pulp_vellum_lines)
    string(REGEX REPLACE "^[^\t]*\t[^\t]*\t" "" _rel "${_line}")
    string(REGEX REPLACE "/.*" "" _first "${_rel}")
    if(NOT _first STREQUAL "sdk" AND NOT _first STREQUAL "" AND NOT _first IN_LIST _pulp_vellum_top)
        list(APPEND _pulp_vellum_top "${_first}")
    endif()
endforeach()
foreach(_entry IN LISTS _pulp_vellum_top)
    if(_entry MATCHES "^\\.\\.?$")
        message(FATAL_ERROR "PULP_SDK_UI_FROM_VELLUM: the manifest at ${_pulp_vellum_manifest} names '${_entry}'")
    endif()
    # An entry the staging no longer has is reported by the provenance check
    # that follows, as missing from the copy.
    if(EXISTS "${_pulp_vellum_staging}/${_entry}" OR IS_SYMLINK "${_pulp_vellum_staging}/${_entry}")
        file(INSTALL "${_pulp_vellum_staging}/${_entry}" DESTINATION "${PULP_VELLUM_SDK_DEST}"
            USE_SOURCE_PERMISSIONS DIRECTORY_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    endif()
endforeach()
