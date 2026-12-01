# A Pulp SDK installed to a fresh prefix serves its Vellum integration packages
# to a consumer configured from scratch.
#
#   -DPULP_SOURCE_DIR   the source tree (for the consumer project)
#   -DBUILD_DIR         a configured and fully built Pulp build tree with
#                       PULP_ENABLE_PULP_VELLUM and PULP_ENABLE_PULP_VELLUM_AUDIO
#                       on; `cmake --install` needs every target built
#   -DFIXTURE_DIR       scratch directory, removed and recreated
#   -DVELLUM_PREFIX     the Vellum SDK the build was configured against
#
# The scenario installs the build to <FIXTURE_DIR>/prefix, configures
# tools/validation/sdk-smoke/vellum-installed against that prefix alone, builds
# it and runs it. A second consumer is configured with Vellum made unfindable
# and must be refused, so a green first run cannot come from a Vellum that was
# never needed.
#
# When the build tree's UI comes from Vellum (PULP_UI_FROM_VELLUM_IN_TREE), the
# install is a Vellum-mode SDK, and the scenario also requires that:
#   - PulpConfig records PULP_SDK_UI_FROM_VELLUM ON, and the prefix carries the
#     Vellum the archives were built against under share/pulp/vellum-sdk;
#   - the consumer resolves that Vellum from the Pulp prefix alone (no
#     CMAKE_PREFIX_PATH), with Pulp::view and _pulp_ui_provider on Vellum and
#     the minimal Standalone control composition;
#   - lib/ ships libpulp-editor-bridge.a and no archive of a Pulp UI target or
#     of a target the mode does not build;
#   - a CLAP plug-in that names no editor builds (it gets the generated Vellum
#     editor) and exports clap_entry;
#   - with Vellum unfindable, a NO_EDITOR plug-in still configures and one that
#     names no editor is refused with the Vellum version it needs.
foreach(_input PULP_SOURCE_DIR BUILD_DIR FIXTURE_DIR VELLUM_PREFIX)
    if(NOT DEFINED ${_input} OR "${${_input}}" STREQUAL "")
        message(FATAL_ERROR "${_input} is required")
    endif()
endforeach()
if(NOT EXISTS "${BUILD_DIR}/CMakeCache.txt")
    message(FATAL_ERROR "BUILD_DIR '${BUILD_DIR}' is not a configured build tree")
endif()
if(NOT EXISTS "${VELLUM_PREFIX}/lib/cmake/Vellum/VellumConfig.cmake")
    message(FATAL_ERROR "VELLUM_PREFIX '${VELLUM_PREFIX}' holds no Vellum package")
endif()

set(_prefix "${FIXTURE_DIR}/prefix")
file(REMOVE_RECURSE "${FIXTURE_DIR}")
file(MAKE_DIRECTORY "${FIXTURE_DIR}")

execute_process(COMMAND "${CMAKE_COMMAND}" --install "${BUILD_DIR}" --prefix "${_prefix}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "cmake --install failed (a target is probably not built):\n${_out}${_err}")
endif()

set(_config "${_prefix}/lib/cmake/Pulp/PulpConfig.cmake")
if(NOT EXISTS "${_config}")
    message(FATAL_ERROR "the install holds no PulpConfig.cmake")
endif()
file(READ "${_config}" _config_text)
if(NOT _config_text MATCHES "set\\(PULP_SDK_HAS_VELLUM_BRIDGE \"ON\"\\)")
    message(FATAL_ERROR "the installed SDK does not report the Vellum bridge; was the build configured with PULP_ENABLE_PULP_VELLUM?")
endif()
foreach(_header pulp/vellum/about_notices.hpp pulp/vellum_audio/graph_scale.hpp)
    if(NOT EXISTS "${_prefix}/include/${_header}")
        message(FATAL_ERROR "the install does not ship include/${_header}")
    endif()
endforeach()
foreach(_archive libpulp-vellum.a libpulp-vellum-audio.a)
    if(NOT EXISTS "${_prefix}/lib/${_archive}")
        message(FATAL_ERROR "the install does not ship lib/${_archive}")
    endif()
endforeach()

file(STRINGS "${BUILD_DIR}/CMakeCache.txt" _mode_line REGEX "^PULP_UI_FROM_VELLUM_IN_TREE:BOOL=")
set(_vellum_mode FALSE)
if(_mode_line MATCHES "=(ON|TRUE|1)$")
    set(_vellum_mode TRUE)
endif()
if(_vellum_mode)
    if(NOT _config_text MATCHES "set\\(PULP_SDK_UI_FROM_VELLUM \"ON\"\\)")
        message(FATAL_ERROR "the build's UI comes from Vellum but the installed PulpConfig does not record PULP_SDK_UI_FROM_VELLUM ON")
    endif()
    if(NOT _config_text MATCHES "set\\(_pulp_vellum_version \"([^\"]+)\"\\)")
        message(FATAL_ERROR "the installed PulpConfig records no Vellum version")
    endif()
    set(_vellum_version "${CMAKE_MATCH_1}")
    set(_staged "${_prefix}/share/pulp/vellum-sdk/${_vellum_version}/sdk")
    foreach(_file lib/cmake/Vellum/VellumConfig.cmake share/doc/Vellum/NOTICE.md)
        if(NOT EXISTS "${_staged}/${_file}")
            message(FATAL_ERROR "the Vellum-mode SDK does not carry ${_staged}/${_file}")
        endif()
    endforeach()
    # Its provenance: which Vellum it carries and how far that is verified. A
    # local Vellum_DIR is named and marked unverified; a staged release names
    # its digest.
    set(_provenance_file "${_prefix}/share/pulp/vellum-sdk/${_vellum_version}/pulp-vellum-provenance.json")
    if(NOT EXISTS "${_provenance_file}")
        message(FATAL_ERROR "the Vellum-mode SDK records no provenance for the Vellum it carries")
    endif()
    file(READ "${_provenance_file}" _provenance)
    string(JSON _schema GET "${_provenance}" schema)
    string(JSON _prov_version GET "${_provenance}" version)
    string(JSON _source GET "${_provenance}" source)
    string(JSON _verified GET "${_provenance}" verified)
    if(NOT _schema STREQUAL "pulp.vellum-sdk-provenance.v1" OR NOT _prov_version STREQUAL _vellum_version)
        message(FATAL_ERROR "the Vellum provenance does not describe Vellum ${_vellum_version}:\n${_provenance}")
    endif()
    file(STRINGS "${BUILD_DIR}/CMakeCache.txt" _vellum_dir_line REGEX "^Vellum_DIR:")
    string(REGEX REPLACE "^[^=]*=" "" _built_against "${_vellum_dir_line}")
    get_filename_component(_built_root "${_built_against}/../../.." ABSOLUTE)
    if(_source STREQUAL "local")
        string(JSON _local GET "${_provenance}" vellum_sdk)
        string(JSON _why GET "${_provenance}" reason)
        if(NOT _local STREQUAL _built_root OR NOT _verified STREQUAL "OFF" OR _why STREQUAL "")
            message(FATAL_ERROR "a local Vellum's provenance must name ${_built_root}, be unverified and give its reason:\n${_provenance}")
        endif()
    elseif(_source STREQUAL "pinned-release" OR _source STREQUAL "release")
        string(JSON _digest GET "${_provenance}" archive_sha256)
        if(NOT _digest MATCHES "^[0-9a-f]+$" OR NOT _verified STREQUAL "ON")
            message(FATAL_ERROR "a release Vellum's provenance must carry its verified digest:\n${_provenance}")
        endif()
    else()
        message(FATAL_ERROR "unknown Vellum provenance source '${_source}':\n${_provenance}")
    endif()
    message(STATUS "vellum-mode SDK: carries Vellum ${_vellum_version}, provenance ${_source} (verified ${_verified})")
    # The archive set: the view-free editor bridge, and nothing the mode serves
    # from Vellum or does not build. The names come from the mode's own lists.
    if(NOT EXISTS "${_prefix}/lib/libpulp-editor-bridge.a")
        message(FATAL_ERROR "the Vellum-mode SDK does not ship lib/libpulp-editor-bridge.a")
    endif()
    include("${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake")
    set(_absent pulp-render)
    list(APPEND _absent ${PULP_VELLUM_IN_TREE_UI_TARGETS})
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS)
        string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
        list(APPEND _absent "${_name}")
    endforeach()
    file(GLOB _archives RELATIVE "${_prefix}/lib" "${_prefix}/lib/*.a")
    foreach(_name IN LISTS _absent)
        if("lib${_name}.a" IN_LIST _archives)
            message(FATAL_ERROR "the Vellum-mode SDK ships lib/lib${_name}.a, which the mode does not build or serves from Vellum")
        endif()
    endforeach()
    list(LENGTH _archives _archive_count)
    message(STATUS "vellum-mode SDK: ${_archive_count} archives, libpulp-editor-bridge.a and no UI archive; Vellum ${_vellum_version} carried")
    # Every installed header whose Pulp includes do not all resolve inside the
    # prefix must be on the mode's orphan list, and every listed one must still
    # be such a header. A conditional include counts: the list says why each is
    # there. Control: the same scan finds the include of a header that does
    # resolve (format/processor.hpp includes pulp/state/store.hpp).
    file(GLOB_RECURSE _headers RELATIVE "${_prefix}/include"
        "${_prefix}/include/pulp/*.hpp" "${_prefix}/include/pulp/*.h"
        "${_prefix}/include/pulp_tooling/*.hpp")
    set(_orphans "")
    set(_resolved 0)
    foreach(_header IN LISTS _headers)
        file(STRINGS "${_prefix}/include/${_header}" _lines
            REGEX "^[ \t]*#[ \t]*include[ \t]*[<\"](pulp|pulp_tooling)/")
        foreach(_line IN LISTS _lines)
            string(REGEX REPLACE "^[^<\"]*[<\"]([^>\"]+)[>\"].*$" "\\1" _include "${_line}")
            if(EXISTS "${_prefix}/include/${_include}")
                math(EXPR _resolved "${_resolved} + 1")
            elseif(NOT _header IN_LIST _orphans)
                list(APPEND _orphans "${_header}")
            endif()
        endforeach()
    endforeach()
    if(_resolved LESS 100)
        message(FATAL_ERROR "control: the header scan resolved only ${_resolved} Pulp includes; it is not reading the headers")
    endif()
    set(_listed "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_SDK_ORPHAN_HEADERS)
        string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
        list(APPEND _listed "${_name}")
    endforeach()
    set(_new ${_orphans})
    set(_gone ${_listed})
    if(_listed)
        list(REMOVE_ITEM _new ${_listed})
    endif()
    if(_orphans)
        list(REMOVE_ITEM _gone ${_orphans})
    endif()
    if(_new OR _gone)
        message(FATAL_ERROR "the Vellum-mode SDK's headers with unresolved Pulp includes differ "
            "from PULP_VELLUM_IN_TREE_SDK_ORPHAN_HEADERS:\n  not listed: ${_new}\n  listed but "
            "resolved or not installed: ${_gone}")
    endif()
    # The headers the mode removes from the install: each absent, and each
    # still in the source tree, so the list cannot go stale.
    set(_dropped_count 0)
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS)
        string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
        if(EXISTS "${_prefix}/include/${_name}")
            message(FATAL_ERROR "the Vellum-mode SDK installs ${_name}, which the mode drops")
        endif()
        file(GLOB _sources "${PULP_SOURCE_DIR}/core/*/include/${_name}" "${PULP_SOURCE_DIR}/inspect/include/${_name}")
        if(NOT _sources)
            message(FATAL_ERROR "${_name} is listed in PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS but is no longer in the source tree; remove it")
        endif()
        # It must still need dropping: one of its Pulp includes does not resolve
        # in this SDK. A header that has been ported must be installed again.
        list(GET _sources 0 _source)
        file(STRINGS "${_source}" _lines REGEX "^[ \t]*#[ \t]*include[ \t]*[<\"](pulp|pulp_tooling)/")
        set(_needs_drop FALSE)
        foreach(_line IN LISTS _lines)
            string(REGEX REPLACE "^[^<\"]*[<\"]([^>\"]+)[>\"].*$" "\\1" _include "${_line}")
            if(NOT EXISTS "${_prefix}/include/${_include}")
                set(_needs_drop TRUE)
            endif()
        endforeach()
        if(NOT _needs_drop)
            message(FATAL_ERROR "${_name} is dropped from the Vellum-mode SDK, but every Pulp include "
                "it has resolves there; install it again by removing it from PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS")
        endif()
        math(EXPR _dropped_count "${_dropped_count} + 1")
    endforeach()
    # pulp-inspect-runtime-eval's consumers get inspect's rewritten copy of the
    # script inspector bridge, which names Vellum's headers and none of Pulp's
    # view headers.
    if(EXISTS "${_prefix}/lib/libpulp-inspect-runtime-eval.a")
        set(_bridge "${_prefix}/include/pulp/view/script_inspector_bridge.hpp")
        if(NOT EXISTS "${_bridge}")
            message(FATAL_ERROR "the Vellum-mode SDK ships pulp-inspect-runtime-eval but not pulp/view/script_inspector_bridge.hpp")
        endif()
        file(STRINGS "${_bridge}" _bridge_vellum REGEX "#[ \t]*include[ \t]*<vellum/")
        file(STRINGS "${_bridge}" _bridge_pulp_view REGEX "#[ \t]*include[ \t]*<pulp/view/")
        if(NOT _bridge_vellum OR _bridge_pulp_view)
            message(FATAL_ERROR "the installed script_inspector_bridge.hpp is not the Vellum copy:\n"
                "  vellum includes: ${_bridge_vellum}\n  pulp/view includes: ${_bridge_pulp_view}")
        endif()
        message(STATUS "vellum-mode SDK: ships the Vellum copy of pulp/view/script_inspector_bridge.hpp")
    endif()
    list(LENGTH _orphans _orphan_count)
    message(STATUS "vellum-mode SDK: ${_resolved} Pulp includes resolve; ${_dropped_count} unported headers not installed; ${_orphan_count} kept with unresolved includes, all listed")
endif()

set(_isolation
    -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
    -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF)
set(_clean_env "${CMAKE_COMMAND}" -E env --unset=Vellum_DIR --unset=Pulp_DIR
    --unset=CMAKE_PREFIX_PATH)
set(_generator)
find_program(_ninja ninja)
if(_ninja)
    set(_generator -G Ninja)
endif()
set(_consumer "${PULP_SOURCE_DIR}/tools/validation/sdk-smoke/vellum-installed")

# Control: with Vellum unfindable the same consumer must not configure.
execute_process(COMMAND ${_clean_env} "${CMAKE_COMMAND}" ${_generator}
        -S "${_consumer}" -B "${FIXTURE_DIR}/no-vellum" -DCMAKE_BUILD_TYPE=Release
        -DPulp_DIR=${_prefix}/lib/cmake/Pulp ${_isolation}
        -DCMAKE_DISABLE_FIND_PACKAGE_Vellum=ON
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(_rc EQUAL 0)
    message(FATAL_ERROR "control: the consumer configured with Vellum unfindable:\n${_out}${_err}")
endif()
message(STATUS "control: refused without Vellum")

# A Vellum-mode SDK carries its Vellum, so the consumer gets the Pulp prefix
# alone; another SDK is given the Vellum it was built against.
set(_vellum_hint -DCMAKE_PREFIX_PATH=${VELLUM_PREFIX})
if(_vellum_mode)
    set(_vellum_hint)
endif()
execute_process(COMMAND ${_clean_env} "${CMAKE_COMMAND}" ${_generator}
        -S "${_consumer}" -B "${FIXTURE_DIR}/build" -DCMAKE_BUILD_TYPE=Release
        -DPulp_DIR=${_prefix}/lib/cmake/Pulp ${_vellum_hint} ${_isolation}
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "consumer configure failed:\n${_out}${_err}")
endif()
message(STATUS "${_out}")
if(_vellum_mode)
    string(REGEX REPLACE "[ \t\r\n]+" " " _text "${_out}")
    if(NOT _text MATCHES "vellum-mode SDK: ui-provider=vellum view-provider=vellum control-composition=contract Vellum_DIR=([^ ]+)")
        message(FATAL_ERROR "the Vellum-mode consumer did not resolve the UI and control composition from the SDK:\n${_out}")
    endif()
    string(FIND "${CMAKE_MATCH_1}" "${_prefix}/share/pulp/vellum-sdk/" _at)
    if(NOT _at EQUAL 0)
        message(FATAL_ERROR "the Vellum-mode consumer found Vellum at ${CMAKE_MATCH_1}, not in the SDK prefix")
    endif()
endif()

set(_jobs 4)
if(DEFINED ENV{CMAKE_BUILD_PARALLEL_LEVEL})
    set(_jobs "$ENV{CMAKE_BUILD_PARALLEL_LEVEL}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/build" -j ${_jobs}
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "consumer build or run failed:\n${_out}${_err}")
endif()
foreach(_line IN ITEMS
        "Pulp::vellum-audio -> LogFrequencyScale midpoint x=500.0"
        "Pulp::vellum -> make_about_model rows=1")
    if(NOT _out MATCHES "${_line}")
        message(FATAL_ERROR "the consumer did not print '${_line}':\n${_out}")
    endif()
endforeach()
message(STATUS "installed SDK: both Vellum integration packages configured, built and ran from ${_prefix}")

if(_vellum_mode)
    set(_plugin "${PULP_SOURCE_DIR}/tools/validation/sdk-smoke/vellum-mode-plugin")
    set(_fixture "${PULP_SOURCE_DIR}/test/fixtures/no_editor_link_floor")
    # A plug-in that names no editor gets the generated Vellum editor and builds.
    execute_process(COMMAND ${_clean_env} "${CMAKE_COMMAND}" ${_generator}
            -S "${_plugin}" -B "${FIXTURE_DIR}/plugin" -DCMAKE_BUILD_TYPE=Release
            -DPulp_DIR=${_prefix}/lib/cmake/Pulp -DPULP_FIXTURE_DIR=${_fixture} ${_isolation}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "a plug-in that names no editor did not configure against the Vellum-mode SDK:\n${_out}${_err}")
    endif()
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh" "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/plugin"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "a plug-in that names no editor did not build against the Vellum-mode SDK:\n${_out}${_err}")
    endif()
    file(GLOB_RECURSE _clap_binaries "${FIXTURE_DIR}/plugin/CLAP/VellumModeProbe.clap/Contents/MacOS/*")
    if(NOT APPLE)
        file(GLOB _clap_binaries "${FIXTURE_DIR}/plugin/CLAP/VellumModeProbe.clap")
    endif()
    list(FILTER _clap_binaries EXCLUDE REGEX "\\.dylib$")
    list(LENGTH _clap_binaries _clap_count)
    if(NOT _clap_count EQUAL 1)
        message(FATAL_ERROR "expected one CLAP module binary, found [${_clap_binaries}]")
    endif()
    find_program(_nm NAMES nm llvm-nm REQUIRED)
    execute_process(COMMAND "${_nm}" -g "${_clap_binaries}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _symbols ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0 OR NOT _symbols MATCHES " [DST] _?clap_entry\n")
        message(FATAL_ERROR "the CLAP module does not export clap_entry:\n${_err}")
    endif()
    message(STATUS "vellum-mode SDK: a plug-in that names no editor builds its CLAP module")

    # With the carried Vellum unfindable, an editor-less plug-in still configures
    # and one that wants the Vellum editor is told which Vellum is missing.
    execute_process(COMMAND ${_clean_env} "${CMAKE_COMMAND}" ${_generator}
            -S "${_plugin}" -B "${FIXTURE_DIR}/plugin-no-editor" -DCMAKE_BUILD_TYPE=Release
            -DPulp_DIR=${_prefix}/lib/cmake/Pulp -DPULP_FIXTURE_DIR=${_fixture}
            -DPROBE_KEYWORD=NO_EDITOR -DCMAKE_DISABLE_FIND_PACKAGE_Vellum=ON ${_isolation}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "a NO_EDITOR plug-in did not configure against the Vellum-mode SDK without Vellum:\n${_out}${_err}")
    endif()
    execute_process(COMMAND ${_clean_env} "${CMAKE_COMMAND}" ${_generator}
            -S "${_plugin}" -B "${FIXTURE_DIR}/plugin-no-vellum" -DCMAKE_BUILD_TYPE=Release
            -DPulp_DIR=${_prefix}/lib/cmake/Pulp -DPULP_FIXTURE_DIR=${_fixture}
            -DCMAKE_DISABLE_FIND_PACKAGE_Vellum=ON ${_isolation}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _text "${_out}${_err}")
    if(_rc EQUAL 0)
        message(FATAL_ERROR "a plug-in that names no editor configured against the Vellum-mode SDK without Vellum:\n${_text}")
    endif()
    if(NOT _text MATCHES "serves its editors from Vellum ${_vellum_version}, but that Vellum package was not found")
        message(FATAL_ERROR "a plug-in without Vellum was refused, but not for the missing Vellum:\n${_text}")
    endif()
    message(STATUS "vellum-mode SDK: without Vellum, NO_EDITOR configures and the default editor names Vellum ${_vellum_version}")

    # Every kept header compiles for a consumer of the installed SDK.
    set(_kept "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_SDK_ORPHAN_HEADERS)
        string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
        list(APPEND _kept "${_name}")
    endforeach()
    list(JOIN _kept "," _kept_arg)
    execute_process(COMMAND ${_clean_env} "${CMAKE_COMMAND}" ${_generator}
            -S "${PULP_SOURCE_DIR}/tools/validation/sdk-smoke/vellum-mode-headers"
            -B "${FIXTURE_DIR}/kept-headers" -DCMAKE_BUILD_TYPE=Release
            -DPulp_DIR=${_prefix}/lib/cmake/Pulp "-DKEPT_HEADERS=${_kept_arg}" ${_isolation}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "the kept-header consumer did not configure:\n${_out}${_err}")
    endif()
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh" "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/kept-headers"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "a header the Vellum-mode SDK keeps does not compile for a consumer:\n${_out}${_err}")
    endif()
    list(LENGTH _kept _kept_count)
    message(STATUS "vellum-mode SDK: all ${_kept_count} kept headers compile for a consumer")
endif()
message(STATUS "vellum-installed-sdk-smoke: ok")
