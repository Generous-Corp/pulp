# test_create_templates_default.cmake: the `pulp create` templates whose
# generated program runs StandaloneApp (app, bare) or opens a Vellum view
# editor (effect and instrument with --ui vellum), built and run in the
# parent build's UI mode.
#
# Each variant is scaffolded by the real CLI (PULP_CLI, a build of pulp-cpp)
# as an in-tree example, into a scratch root: each top-level entry of the
# source tree is a link to it, except examples, a scratch directory, and the
# planning submodule, an empty directory (Git refuses a submodule path that is
# a link). Nothing is written into the source tree. That root, with the
# generated projects as its only examples, is configured once, and then:
#   - app and bare: the program builds and runs headless (PULP_HEADLESS with a
#     PULP_SCREENSHOT, which creates no audio device and shows no window),
#     exits 0, and its capture shows drawn content;
#   - effect and instrument with --ui vellum (when VELLUM_DIR names a Vellum
#     SDK): the CLAP module loads in a host process and opens its editor with
#     no parent window, and the editor's first frame, captured through the
#     opt-in pulp.editor-automation/1 extension, shows drawn content. The
#     probe runs with the environment flags that suppress a plug-in editor
#     cleared, CI among them, so the check means the same on a CI runner.
# "Drawn content" is at least 16 colours with no colour covering more than a
# per-variant share of the frame (98%, or 99.9% for bare, whose parameterless
# processor's editor is only a heading; png_colors.py), so a blank editor
# fails.
#
# The scratch root is configured in the parent build's UI mode: with
# UI_FROM_VELLUM=ON (the parent's PULP_UI_FROM_VELLUM_IN_TREE) it builds the
# way a Vellum-mode SDK does, Pulp's UI served by Vellum, so the gate checks
# what `pulp create` gives a developer after the flip. The scratch cache must
# record the same mode, or the test fails rather than quietly testing the
# other one.
#
# Inputs: PULP_SOURCE_DIR, FIXTURE_DIR, PULP_CLI (in the configured build tree
# it came from, which the scratch root names as its build for the CLI's
# environment check), optional PULP_BUILD_DIR (that build tree, to build
# pulp-cli in when PULP_CLI is missing), optional VELLUM_DIR, optional
# UI_FROM_VELLUM (ON or OFF, default OFF; ON needs VELLUM_DIR).

cmake_minimum_required(VERSION 3.25)

foreach(_required PULP_SOURCE_DIR FIXTURE_DIR PULP_CLI)
    if(NOT ${_required})
        message(FATAL_ERROR "test_create_templates_default: ${_required} is required")
    endif()
endforeach()
if(NOT APPLE)
    message(STATUS "SKIP: the headless standalone capture and the CLAP editor probe are macOS only")
    return()
endif()
if(NOT EXISTS "${PULP_CLI}" AND PULP_BUILD_DIR)
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${PULP_BUILD_DIR}" --target pulp-cli
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "test_create_templates_default: pulp-cli did not build:\n${_out}${_err}")
    endif()
endif()
if(NOT EXISTS "${PULP_CLI}")
    message(FATAL_ERROR "test_create_templates_default: PULP_CLI '${PULP_CLI}' does not exist")
endif()
find_program(_python NAMES python3 python)
if(NOT _python)
    message(FATAL_ERROR "test_create_templates_default: python3 is required to read the captures")
endif()

function(_fail what)
    message(FATAL_ERROR "create-templates: ${what}")
endfunction()

# <class name>|<kind>|<largest share one colour may cover>|<pulp create
# arguments, comma separated>. `pulp create` derives the AU code from a name's
# first four letters and the AAX product code from its first three, so each
# name starts differently. The bare processor declares no parameter, so its
# default editor draws only its heading and may be nearly one colour.
set(_variants
    "AppProbe|app|0.98|--type,app"
    "BareProbe|app|0.999|--type,bare")
if(NOT DEFINED UI_FROM_VELLUM OR UI_FROM_VELLUM STREQUAL "")
    set(UI_FROM_VELLUM OFF)
endif()
if(UI_FROM_VELLUM AND NOT (VELLUM_DIR AND EXISTS "${VELLUM_DIR}/VellumConfig.cmake"))
    _fail("UI_FROM_VELLUM is ON but VELLUM_DIR '${VELLUM_DIR}' names no Vellum SDK")
endif()
set(_vellum_args "")
if(VELLUM_DIR AND EXISTS "${VELLUM_DIR}/VellumConfig.cmake")
    list(APPEND _variants
        "VeffectProbe|editor|0.98|--type,effect,--ui,vellum"
        "VsynthProbe|editor|0.98|--type,instrument,--ui,vellum")
    set(_vellum_args -DPULP_ENABLE_PULP_VELLUM=ON -DVellum_DIR=${VELLUM_DIR})
    if(UI_FROM_VELLUM)
        list(APPEND _vellum_args -DPULP_ENABLE_PULP_VELLUM_AUDIO=ON
            -DPULP_ENABLE_PULP_VELLUM_SCRIPTED=ON -DPULP_ENABLE_PULP_VELLUM_GRAPH=ON
            -DPULP_ENABLE_PULP_VELLUM_COMPONENTS=ON -DPULP_UI_FROM_VELLUM_IN_TREE=ON)
    endif()
else()
    message(STATUS "create-templates: no VELLUM_DIR, so the --ui vellum editors are not checked")
endif()

# ── Scaffold ────────────────────────────────────────────────────────────────
set(_root "${FIXTURE_DIR}/root")
file(REMOVE_RECURSE "${_root}" "${FIXTURE_DIR}/build" "${FIXTURE_DIR}/out")
file(MAKE_DIRECTORY "${_root}/examples" "${_root}/planning" "${FIXTURE_DIR}/out")
file(GLOB _entries RELATIVE "${PULP_SOURCE_DIR}" "${PULP_SOURCE_DIR}/*" "${PULP_SOURCE_DIR}/.*")
foreach(_entry IN LISTS _entries)
    if(_entry MATCHES "^(\\.|\\.\\.|examples|planning|build.*)$")
        continue()
    endif()
    file(CREATE_LINK "${PULP_SOURCE_DIR}/${_entry}" "${_root}/${_entry}" SYMBOLIC)
endforeach()
get_filename_component(_cli_build "${PULP_CLI}/../../.." ABSOLUTE)
if(NOT EXISTS "${_cli_build}/CMakeCache.txt")
    _fail("PULP_CLI is not inside a configured build tree (${_cli_build})")
endif()
file(CREATE_LINK "${_cli_build}" "${_root}/build" SYMBOLIC)

set(_text
    "# The generated in-tree projects build their unit test with Catch2, which\n"
    "# a tree configured with tests off does not fetch.\n"
    "if(NOT TARGET Catch2::Catch2WithMain)\n"
    "    include(FetchContent)\n"
    "    pulp_register_fetchcontent_source(Catch2 DIR catch2 REF v3.16.1)\n"
    "    FetchContent_Declare(Catch2 GIT_REPOSITORY https://github.com/catchorg/Catch2.git GIT_TAG v3.16.1)\n"
    "    FetchContent_MakeAvailable(Catch2)\n"
    "    list(APPEND CMAKE_MODULE_PATH \${catch2_SOURCE_DIR}/extras)\n"
    "    include(\"\${PULP_ROOT_DIR}/tools/cmake/PulpCatch.cmake\")\n"
    "endif()\n"
    "add_executable(pulp-create-template-clap-probe\n"
    "    \"\${PULP_ROOT_DIR}/test/fixtures/create_templates_in_tree/clap_editor_probe.cpp\")\n"
    "target_include_directories(pulp-create-template-clap-probe PRIVATE \"\${PULP_ROOT_DIR}/core/format/include\")\n"
    "target_link_libraries(pulp-create-template-clap-probe PRIVATE clap \${CMAKE_DL_LIBS})\n"
    "set(_pulp_tpl_lines \"probe=$<TARGET_FILE:pulp-create-template-clap-probe>\")\n")
set(_targets pulp-create-template-clap-probe)
foreach(_variant IN LISTS _variants)
    string(REPLACE "|" ";" _fields "${_variant}")
    list(GET _fields 0 _name)
    list(GET _fields 1 _kind)
    list(GET _fields 3 _args)
    string(REPLACE "," ";" _args "${_args}")
    string(TOLOWER "${_name}" _dir)
    execute_process(COMMAND "${PULP_CLI}" create "${_name}" --in-tree --ci --no-build
            --manufacturer Pulp --output "${_root}/examples/${_dir}" ${_args}
        WORKING_DIRECTORY "${_root}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0 OR NOT EXISTS "${_root}/examples/${_dir}/CMakeLists.txt")
        _fail("pulp create ${_name} ${_args} failed (${_rc}):\n${_out}${_err}")
    endif()
    if(_kind STREQUAL "app")
        set(_target "${_name}")
    else()
        set(_target "${_name}_CLAP")
    endif()
    list(APPEND _targets "${_target}")
    list(APPEND _text
        "add_subdirectory(${_dir})\n"
        "list(APPEND _pulp_tpl_lines \"target=${_name}|$<TARGET_FILE:${_target}>\")\n")
endforeach()
list(APPEND _text
    "list(JOIN _pulp_tpl_lines \"\\n\" _pulp_tpl_content)\n"
    "file(GENERATE OUTPUT \"${FIXTURE_DIR}/targets.txt\" CONTENT \"\${_pulp_tpl_content}\\n\")\n")
string(JOIN "" _text ${_text})
file(WRITE "${_root}/examples/CMakeLists.txt" "${_text}")

# ── Configure and build ─────────────────────────────────────────────────────
set(_generator)
find_program(_ninja ninja)
if(_ninja)
    set(_generator -G Ninja)
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_root}" -B "${FIXTURE_DIR}/build"
        ${_generator} -DCMAKE_BUILD_TYPE=Release
        -DPULP_BUILD_TESTS=OFF -DPULP_BUILD_EXAMPLES=ON -DPULP_ENABLE_GPU=ON
        -DPULP_EDITOR_AUTOMATION_EXTENSION=ON ${_vellum_args}
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
file(WRITE "${FIXTURE_DIR}/out/configure.log" "${_out}${_err}")
if(NOT _rc EQUAL 0)
    _fail("the generated projects did not configure:\n${_out}${_err}")
endif()
# The scratch tree must be in the mode this gate was registered for.
file(STRINGS "${FIXTURE_DIR}/build/CMakeCache.txt" _mode_line
    REGEX "^PULP_UI_FROM_VELLUM_IN_TREE:BOOL=")
string(REGEX REPLACE "^[^=]*=" "" _scratch_mode "${_mode_line}")
if(NOT _scratch_mode)
    set(_scratch_mode OFF)
endif()
if((UI_FROM_VELLUM AND NOT _scratch_mode) OR (NOT UI_FROM_VELLUM AND _scratch_mode))
    _fail("the scratch tree configured PULP_UI_FROM_VELLUM_IN_TREE=${_scratch_mode}, but the parent build's mode is ${UI_FROM_VELLUM}")
endif()
message(STATUS "create-templates: scratch tree UI mode PULP_UI_FROM_VELLUM_IN_TREE=${_scratch_mode}")
execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
        "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/build" --target ${_targets}
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
file(WRITE "${FIXTURE_DIR}/out/build.log" "${_out}${_err}")
if(NOT _rc EQUAL 0)
    string(REGEX MATCHALL "FAILED: [^\n]+" _failed "${_out}${_err}")
    string(REPLACE ";" "\n" _failed "${_failed}")
    _fail("the generated projects did not build:\n${_failed}\n(see ${FIXTURE_DIR}/out/build.log)")
endif()

# ── Run each one ────────────────────────────────────────────────────────────
file(STRINGS "${FIXTURE_DIR}/targets.txt" _lines)
set(_probe "")
foreach(_line IN LISTS _lines)
    if(_line MATCHES "^probe=(.*)$")
        set(_probe "${CMAKE_MATCH_1}")
    endif()
endforeach()

function(_drawn png name max_share)
    execute_process(COMMAND "${_python}" -I
            "${PULP_SOURCE_DIR}/test/fixtures/create_templates_in_tree/png_colors.py" "${png}"
            --max-share "${max_share}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _colors ERROR_VARIABLE _err)
    string(STRIP "${_colors}" _colors)
    if(NOT _rc EQUAL 0)
        _fail("${name}: ${png} shows nothing drawn (colours, largest share: ${_colors}) ${_err}")
    endif()
    string(REGEX REPLACE " .*" "" _distinct "${_colors}")
    set(_distinct "${_distinct}" PARENT_SCOPE)
endfunction()

foreach(_variant IN LISTS _variants)
    string(REPLACE "|" ";" _fields "${_variant}")
    list(GET _fields 0 _name)
    list(GET _fields 1 _kind)
    list(GET _fields 2 _max_share)
    set(_file "")
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "^target=${_name}\\|(.*)$")
            set(_file "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    if(NOT EXISTS "${_file}")
        _fail("${_name}: ${_file} was not built")
    endif()
    set(_png "${FIXTURE_DIR}/out/${_name}.png")
    if(_kind STREQUAL "app")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env PULP_HEADLESS=1 "PULP_SCREENSHOT=${_png}"
                "${_file}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err TIMEOUT 120)
        if(NOT _rc EQUAL 0 OR NOT EXISTS "${_png}")
            _fail("${_name}: the headless run exited ${_rc} or wrote no capture:\n${_out}${_err}")
        endif()
        _drawn("${_png}" "${_name}" "${_max_share}")
        message(STATUS "create-templates: ${_name}: builds, runs headless, capture has ${_distinct} colours")
    else()
        # A plug-in whose editor opens through create_view() offers no
        # clap.gui while CI, PULP_HEADLESS, PULP_TEST_MODE or
        # PULP_DISABLE_PLUGIN_EDITOR is set (editor_environment.hpp), so a
        # runner's CI=true would hide the editor this checks. The probe gives
        # it no parent window, so clearing them shows nothing on screen.
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=CI --unset=PULP_HEADLESS
                --unset=PULP_TEST_MODE --unset=PULP_DISABLE_PLUGIN_EDITOR
                "${_probe}" "${_file}" --editor "${_png}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err TIMEOUT 120)
        if(NOT _rc EQUAL 0)
            _fail("${_name}: the CLAP host probe failed:\n${_out}${_err}")
        endif()
        _drawn("${_png}" "${_name}" "${_max_share}")
        message(STATUS "create-templates: ${_name}: CLAP loads, editor opens, capture has ${_distinct} colours")
    endif()
endforeach()
message(STATUS "create-templates (PULP_UI_FROM_VELLUM_IN_TREE=${UI_FROM_VELLUM}): ok")
