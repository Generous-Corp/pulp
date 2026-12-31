# test_create_standalone_templates_sdk_consumer.cmake: `pulp create --type app`
# and `--type bare` give a standalone project that configures and builds
# against the installed SDK, whichever UI that SDK serves.
#
# Each project is scaffolded by the real CLI (PULP_CLI, a build of pulp-cpp) as
# a standalone product project, outside the source tree, and configured with
# only the staged SDK prefix on CMAKE_PREFIX_PATH. On macOS each program then
# runs headless (PULP_HEADLESS with a PULP_SCREENSHOT, no window, no audio
# device), must exit 0 and must write a capture with drawn content: in an SDK
# that serves its UI from Vellum that is the default Vellum editor
# pulp_link_standalone_host() installs, so a program with no editor fails.
#
# Inputs: PULP_BUILD_DIR, PULP_SOURCE_DIR, PULP_CLI, optional
# PULP_PARENT_BUILD_TYPE.

cmake_minimum_required(VERSION 3.24)

foreach(_required PULP_BUILD_DIR PULP_SOURCE_DIR PULP_CLI)
    if(NOT ${_required})
        message(FATAL_ERROR "test_create_standalone_templates_sdk_consumer: ${_required} is required")
    endif()
endforeach()
if(NOT EXISTS "${PULP_CLI}")
    message(FATAL_ERROR "test_create_standalone_templates_sdk_consumer: PULP_CLI '${PULP_CLI}' does not exist")
endif()

# A failure keeps its diagnostics in the build tree (the message and the
# scratch projects' logs) and then removes the private scratch directory, so
# nothing is left in the shared temporary root.
function(_fail what)
    if(_projects AND IS_DIRECTORY "${_projects}")
        if(_root)
            file(WRITE "${_root}/failure.log" "${what}\n")
            file(GLOB_RECURSE _logs "${_projects}/*.log")
            foreach(_log IN LISTS _logs)
                file(RELATIVE_PATH _rel "${_projects}" "${_log}")
                string(REPLACE "/" "_" _rel "${_rel}")
                file(COPY_FILE "${_log}" "${_root}/scratch-${_rel}")
            endforeach()
        endif()
        file(REMOVE_RECURSE "${_projects}")
    endif()
    message(FATAL_ERROR "create standalone templates (installed SDK): ${what}")
endfunction()

set(_config Release)
if(PULP_PARENT_BUILD_TYPE)
    set(_config "${PULP_PARENT_BUILD_TYPE}")
endif()

set(_root "${PULP_BUILD_DIR}/create-standalone-templates-sdk-consumer")
set(_prefix "${_root}/prefix")
file(REMOVE_RECURSE "${_root}")
file(MAKE_DIRECTORY "${_root}")
# `pulp create` keeps a standalone product project out of the Pulp checkout it
# finds, and a build directory is often inside it, so the projects go to a new
# private directory in the system temporary root (mode 0700, created under a
# random name, checked to be this user's), and are built and run only there.
include("${CMAKE_CURRENT_LIST_DIR}/pulp_scratch_temp_dir.cmake")
set(_projects "")
pulp_scratch_temp_dir(_projects "${PULP_SOURCE_DIR}")
message(STATUS "create standalone templates: scratch projects in ${_projects}")
if(PULP_TEST_FAIL_AFTER_SCRATCH)
    file(WRITE "${_projects}/marker.log" "a scratch file\n")
    _fail("forced failure after creating the scratch directory (PULP_TEST_FAIL_AFTER_SCRATCH)")
endif()

execute_process(COMMAND "${CMAKE_COMMAND}" --install "${PULP_BUILD_DIR}"
        --prefix "${_prefix}" --config "${_config}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    _fail("SDK staging failed (${_rc})\n${_out}\n${_err}")
endif()

set(_ui "pulp")
file(STRINGS "${_prefix}/lib/cmake/Pulp/PulpConfig.cmake" _mode_line
    REGEX "^set\\(PULP_SDK_UI_FROM_VELLUM \"ON\"\\)")
if(_mode_line)
    set(_ui "vellum")
endif()
message(STATUS "create standalone templates: the staged SDK's UI is ${_ui}")

find_program(_python NAMES python3 python)
set(_generator)
find_program(_ninja ninja)
if(_ninja)
    set(_generator -G Ninja)
endif()

foreach(_variant "AppConsumer|app" "BareConsumer|bare")
    string(REPLACE "|" ";" _fields "${_variant}")
    list(GET _fields 0 _name)
    list(GET _fields 1 _type)
    set(_dir "${_projects}/${_name}")
    execute_process(COMMAND "${PULP_CLI}" create "${_name}" --type "${_type}" --ci --no-build
            --manufacturer Pulp --output "${_dir}"
        WORKING_DIRECTORY "${_projects}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0 OR NOT EXISTS "${_dir}/CMakeLists.txt")
        _fail("pulp create ${_name} --type ${_type} failed (${_rc}):\n${_out}${_err}")
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_dir}" -B "${_dir}/build" ${_generator}
            "-DCMAKE_BUILD_TYPE=${_config}" "-DCMAKE_PREFIX_PATH=${_prefix}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        _fail("${_name} (--type ${_type}) did not configure against the ${_ui} SDK:\n${_out}${_err}")
    endif()
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${_dir}/build" --config "${_config}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        string(REGEX MATCHALL "FAILED: [^\n]+|error: [^\n]+" _failed "${_out}${_err}")
        string(REPLACE ";" "\n" _failed "${_failed}")
        _fail("${_name} (--type ${_type}) did not build against the ${_ui} SDK:\n${_failed}")
    endif()
    if(NOT APPLE)
        message(STATUS "create standalone templates: ${_name}: configures and builds (${_ui} SDK)")
        continue()
    endif()
    # A pulp_add_app bundle (app) or a plain executable (bare).
    set(_program "${_dir}/build/${_name}.app/Contents/MacOS/${_name}")
    if(NOT EXISTS "${_program}")
        set(_program "${_dir}/build/${_name}")
    endif()
    if(NOT EXISTS "${_program}")
        _fail("${_name}: no program built at ${_dir}/build")
    endif()
    set(_png "${_root}/${_name}.png")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env PULP_HEADLESS=1 "PULP_SCREENSHOT=${_png}"
            "${_program}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err TIMEOUT 120)
    if(NOT _rc EQUAL 0 OR NOT EXISTS "${_png}")
        _fail("${_name}: the headless run against the ${_ui} SDK exited ${_rc} or wrote no capture:\n${_out}${_err}")
    endif()
    # The bare processor declares no parameter, so its editor is only a heading.
    set(_max_share 0.98)
    if(_type STREQUAL "bare")
        set(_max_share 0.999)
    endif()
    execute_process(COMMAND "${_python}" -I
            "${PULP_SOURCE_DIR}/test/fixtures/create_templates_in_tree/png_colors.py" "${_png}"
            --max-share "${_max_share}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _colors ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        _fail("${_name}: ${_png} shows nothing drawn (${_colors}) ${_err}")
    endif()
    string(STRIP "${_colors}" _colors)
    message(STATUS "create standalone templates: ${_name}: builds and runs headless (${_ui} SDK), capture ${_colors}")
endforeach()
file(REMOVE_RECURSE "${_projects}")
message(STATUS "create standalone templates (${_ui} SDK): ok")

# The staged SDK is the bulk of the fixture and a Debug one is large. Drop it
# once the proof has passed; a failed run stops above and keeps it.
file(REMOVE_RECURSE "${_prefix}")
