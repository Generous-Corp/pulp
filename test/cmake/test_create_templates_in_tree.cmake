# test_create_templates_in_tree.cmake: what `pulp create` gives a developer in a
# Pulp tree configured with PULP_UI_FROM_VELLUM_IN_TREE, which serves Pulp's UI
# from an installed Vellum SDK.
#
# Every template variant is scaffolded by the real CLI (PULP_CLI, a build of
# pulp-cpp; scaffolding does not depend on the mode) as an in-tree example,
# into a scratch root: each top-level entry of the source tree is a link to
# it, except examples, a scratch directory, and the planning submodule, an
# empty directory (Git refuses a submodule path that is a link). Nothing is
# written into the source tree. That root, with the generated projects as its
# only examples, is configured once in the mode with the GPU on (and AAX when
# AAX_SDK_DIR names an AAX SDK, so `pulp create` declares it), and for each
# variant:
#   - it configures and every format target it declares builds, with its
#     generated unit test;
#   - each module exports its entry points (nm): GetPluginFactory and
#     bundleEntry for VST3, clap_entry for CLAP, the AU factory and, for an AU
#     with an editor, its contract Cocoa view factory class, and the AAX
#     plug-in entry points (ACFRegisterPlugin, ACFGetClassFactory);
#   - its CLAP module loads in a host process (dlopen, clap_entry, create,
#     activate);
#   - a variant with an editor opens it through the Vellum route with no
#     parent window and captures its first frame (pulp.editor-automation/1,
#     which this configure turns on); a variant without one offers no editor;
#   - an effect or instrument renders offline through `pulp audio render` with
#     audible output (a sine input, or a note), and renders silence from
#     silence or no note, the control that shows the measurement can fail.
# A variant that builds only a Standalone (agent-toolkit) or an app (app,
# bare) is configured and built.
#
# Inputs: PULP_SOURCE_DIR, FIXTURE_DIR, PULP_CLI (in the configured build tree
# it came from, which the scratch root names as its build for the CLI's
# environment check), VELLUM_DIR (a directory with VellumConfig.cmake),
# optional PULP_BUILD_DIR (that build tree, to build pulp-cli in when PULP_CLI
# is missing), optional REUSE_BUILD, optional AAX_SDK_DIR, optional REQUIRE_VELLUM, optional
# VARIANTS (a subset of the names below). Without VELLUM_DIR it prints SKIP, unless REQUIRE_VELLUM is
# on.

cmake_minimum_required(VERSION 3.25)

foreach(_required PULP_SOURCE_DIR FIXTURE_DIR PULP_CLI)
    if(NOT ${_required})
        message(FATAL_ERROR "test_create_templates_in_tree: ${_required} is required")
    endif()
endforeach()
if(NOT VELLUM_DIR OR NOT EXISTS "${VELLUM_DIR}/VellumConfig.cmake")
    if(REQUIRE_VELLUM)
        message(FATAL_ERROR "REQUIRE_VELLUM is on but VELLUM_DIR='${VELLUM_DIR}' holds no Vellum package")
    endif()
    message(STATUS "SKIP: no installed Vellum SDK (pass -DVELLUM_DIR=<dir with VellumConfig.cmake>)")
    return()
endif()
if(NOT APPLE)
    message(STATUS "SKIP: the in-tree Vellum mode is macOS only")
    return()
endif()
# A lane that builds only the programs its labelled tests run has not built the
# CLI; build it in its own tree first.
if(NOT EXISTS "${PULP_CLI}" AND PULP_BUILD_DIR)
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${PULP_BUILD_DIR}" --target pulp-cli
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "test_create_templates_in_tree: pulp-cli did not build:\n${_out}${_err}")
    endif()
endif()
if(NOT EXISTS "${PULP_CLI}")
    message(FATAL_ERROR "test_create_templates_in_tree: PULP_CLI '${PULP_CLI}' does not exist")
endif()
find_program(_nm NAMES nm llvm-nm)
if(NOT _nm)
    message(FATAL_ERROR "test_create_templates_in_tree: nm is required")
endif()
find_program(_python NAMES python3 python)
if(NOT _python)
    message(FATAL_ERROR "test_create_templates_in_tree: python3 is required to read the editor captures")
endif()

# <class name>|<kind>|<editor>|<pulp create arguments, comma separated>|
#     <controls the editor must show, comma separated>|<drag>
#   kind    effect, instrument, standalone (Standalone only) or app
#   editor  yes when the plug-in opens an editor, no when it has none,
#           unsupported when its UI script calls an API Vellum's scripted
#           editor lacks (the editor must then refuse to open and name the
#           call), blank
#           when it opens one that draws nothing (the instrument's --ui
#           vellum view template is an empty View); a blank editor must stay
#           blank, so the test fails once the template draws and the entry
#           has to become yes
#   controls  each `id:<id>` or `<kind>:<label>` (knob, fader, toggle, label)
#             must be in the editor's element tree (pulp.editor-automation/2)
#   drag      `<control>><parameter>`: a vertical drag from the control's
#             centre, away from the end its value sits nearer, must change
#             that parameter and the control's value
# `pulp create` derives the AU code from a name's first four letters and the
# AAX product code from its first three, so each name starts differently
# (V for --ui vellum, Q for --ui none): two plug-ins sharing an identity are
# refused at configure.
set(_variants
    "GainProbe|effect|yes|--template,gain|id:gain,id:readout,id:bypass|id:gain>Gain"
    "EffectProbe|effect|yes|--type,effect|knob:Mix,toggle:Bypass|knob:Mix>Mix"
    "VeffectProbe|effect|yes|--type,effect,--ui,vellum|knob:Mix|knob:Mix>Mix"
    "QeffectProbe|effect|no|--type,effect,--ui,none||"
    "SynthProbe|instrument|yes|--type,instrument|knob:Gain|knob:Gain>Gain"
    "VsynthProbe|instrument|blank|--type,instrument,--ui,vellum||"
    "QsynthProbe|instrument|no|--type,instrument,--ui,none||"
    "MpeSynthProbe|instrument|yes|--type,instrument,--mpe|knob:Gain|knob:Gain>Gain"
    "XscriptProbe|effect|unsupported|--template,gain||"
    "AgentProbe|standalone|no|--template,agent-toolkit||"
    "AppProbe|app|no|--type,app||"
    "BareProbe|app|no|--type,bare||")
# Variants that cannot build in the mode yet, each with the reason. A held
# variant must still fail to build: once it builds the test fails until it
# leaves this list, so the list cannot go stale.
# Variants refused at configure in the mode: <name>|<refusal regex>|<reason>.
# Each is configured alone in its own scratch root, so the refusal does not
# stop the others, and must be refused with that message; once it configures,
# the test fails until it moves to the build hold above or out of both.
set(_held_configure
    "AgentProbe|'dev\\.pulp\\.session/control@1' is not yet implemented by the canonical Standalone adapter|its CONTROL_CAPABILITIES ask for session control, and with the UI from Vellum in tree the Standalone control host serves instance and state read only")
set(_held
    "AppProbe|the in-tree app template links only pulp::format, which has no StandaloneApp, so its main does not link; the default SDK fails the same way"
    "BareProbe|the in-tree bare template links only pulp::format, which has no StandaloneApp, so its main does not link; the default SDK fails the same way")

# The names held at configure, which the shared configure leaves out.
set(_configure_held_names "")
foreach(_entry IN LISTS _held_configure)
    string(REGEX REPLACE "\\|.*$" "" _held_name "${_entry}")
    list(APPEND _configure_held_names "${_held_name}")
endforeach()

function(_fail what)
    message(FATAL_ERROR "create-templates (in-tree mode): ${what}")
endfunction()

function(_expect text pattern what)
    if(NOT text MATCHES "${pattern}")
        _fail("expected ${what} (/${pattern}/) in:\n${text}")
    endif()
endfunction()

# REUSE_BUILD judges an existing fixture build again without scaffolding,
# configuring or building, for iterating on the checks below.
set(_root "${FIXTURE_DIR}/root")
if(REUSE_BUILD AND EXISTS "${FIXTURE_DIR}/targets.txt")
    set(_selected "")
    foreach(_variant IN LISTS _variants)
        string(REPLACE "|" ";" _fields "${_variant}")
        list(GET _fields 0 _name)
        if(NOT VARIANTS OR _name IN_LIST VARIANTS)
            list(APPEND _selected "${_variant}")
        endif()
    endforeach()
    set(_aax_args "")
    if(AAX_SDK_DIR AND EXISTS "${AAX_SDK_DIR}/Interfaces")
        set(_aax_args ON)
    endif()
    file(STRINGS "${FIXTURE_DIR}/targets.txt" _lines)
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "^probe=(.*)$")
            set(_probe "${CMAKE_MATCH_1}")
        endif()
    endforeach()
else()
# ── Scaffold ────────────────────────────────────────────────────────────────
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

set(_selected "")
foreach(_variant IN LISTS _variants)
    string(REPLACE "|" ";" _fields "${_variant}")
    list(GET _fields 0 _name)
    if(VARIANTS AND NOT _name IN_LIST VARIANTS)
        continue()
    endif()
    list(APPEND _selected "${_variant}")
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
    # An old project's script that calls a Pulp view API Vellum lacks.
    list(GET _fields 2 _editor)
    if(_editor STREQUAL "unsupported")
        file(APPEND "${_root}/examples/${_dir}/ui/main.js" "\ncreateHologram(\"holo\", \"root\");\n")
    endif()
endforeach()
if(NOT _selected)
    _fail("VARIANTS '${VARIANTS}' names no known variant")
endif()

# ── Configure the scratch root in the mode with the generated projects ─────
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
    "target_link_libraries(pulp-create-template-clap-probe PRIVATE clap \${CMAKE_DL_LIBS})\n"
    "set(_pulp_tpl_lines \"probe=$<TARGET_FILE:pulp-create-template-clap-probe>\")\n")
foreach(_variant IN LISTS _selected)
    string(REPLACE "|" ";" _fields "${_variant}")
    list(GET _fields 0 _name)
    if(_name IN_LIST _configure_held_names)
        continue()
    endif()
    string(TOLOWER "${_name}" _dir)
    list(APPEND _text
        "add_subdirectory(${_dir})\n"
        "foreach(_t IN ITEMS ${_name}_VST3 ${_name}_CLAP ${_name}_AU ${_name}_AAX ${_name}_Standalone ${_name} ${_name}-test)\n"
        "    if(TARGET \${_t})\n"
        "        get_target_property(_bundle \${_t} BUNDLE)\n"
        "        get_target_property(_app \${_t} MACOSX_BUNDLE)\n"
        "        set(_dir \"\")\n"
        "        if(_bundle OR _app)\n"
        "            set(_dir \"$<TARGET_BUNDLE_DIR:\${_t}>\")\n"
        "        endif()\n"
        "        list(APPEND _pulp_tpl_lines \"target=\${_t}|$<TARGET_FILE:\${_t}>|\${_dir}\")\n"
        "    endif()\n"
        "endforeach()\n")
endforeach()
# The editor-less link floor in the same configure: its NO_EDITOR modules and
# its control, which in this mode is the generated Vellum editor.
list(APPEND _text
    "enable_testing()\n"
    "add_subdirectory(\"\${PULP_ROOT_DIR}/test/fixtures/no_editor_link_floor\" no-editor-link-floor)\n"
    "foreach(_t IN ITEMS PulpNoEditorLinkFloor_VST3 PulpNoEditorLinkFloor_CLAP PulpNoEditorLinkFloor_AU PulpNoEditorLinkFloorControl_CLAP)\n"
    "    if(TARGET \${_t})\n"
    "        list(APPEND _pulp_tpl_lines \"floor=\${_t}\")\n"
    "    endif()\n"
    "endforeach()\n")
list(APPEND _text
    "list(JOIN _pulp_tpl_lines \"\\n\" _pulp_tpl_content)\n"
    "file(GENERATE OUTPUT \"${FIXTURE_DIR}/targets.txt\" CONTENT \"\${_pulp_tpl_content}\\n\")\n")
string(JOIN "" _text ${_text})
file(WRITE "${_root}/examples/CMakeLists.txt" "${_text}")

set(_aax_args "")
if(AAX_SDK_DIR AND EXISTS "${AAX_SDK_DIR}/Interfaces")
    set(_aax_args -DPULP_ENABLE_AAX=ON "-DPULP_AAX_SDK_DIR=${AAX_SDK_DIR}")
endif()
set(_generator)
find_program(_ninja ninja)
if(_ninja)
    set(_generator -G Ninja)
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_root}" -B "${FIXTURE_DIR}/build"
        ${_generator} -DCMAKE_BUILD_TYPE=Release
        -DPULP_BUILD_TESTS=OFF -DPULP_BUILD_EXAMPLES=ON -DPULP_ENABLE_GPU=ON
        -DPULP_ENABLE_PULP_VELLUM=ON -DPULP_ENABLE_PULP_VELLUM_AUDIO=ON
        -DPULP_ENABLE_PULP_VELLUM_GRAPH=ON
        -DPULP_UI_FROM_VELLUM_IN_TREE=ON -DPULP_EDITOR_AUTOMATION_EXTENSION=ON
        -DVellum_DIR=${VELLUM_DIR} ${_aax_args}
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
file(WRITE "${FIXTURE_DIR}/out/configure.log" "${_out}${_err}")
if(NOT _rc EQUAL 0)
    _fail("the generated projects did not configure in the mode:\n${_out}${_err}")
endif()
foreach(_variant IN LISTS _selected)
    string(REPLACE "|" ";" _fields "${_variant}")
    list(GET _fields 0 _name)
    list(GET _fields 1 _kind)
    if(NOT _kind STREQUAL "app" AND NOT _name IN_LIST _configure_held_names)
        _expect("${_out}" "Pulp plugin: ${_name} \\(formats: " "${_name} configured as a plug-in")
    endif()
endforeach()
message(STATUS "create-templates: ${_selected} configured in the mode")

# Each variant held at configure, alone in its own scratch root: it must still
# be refused, and with its message.
set(_configure_held_report "")
foreach(_entry IN LISTS _held_configure)
    string(REGEX MATCH "^([^|]+)\\|([^|]+)\\|(.*)$" _ignored "${_entry}")
    set(_held_name "${CMAKE_MATCH_1}")
    set(_held_pattern "${CMAKE_MATCH_2}")
    set(_held_why "${CMAKE_MATCH_3}")
    if(NOT _selected MATCHES "(^|;)${_held_name}\\|")
        continue()
    endif()
    string(TOLOWER "${_held_name}" _dir)
    set(_alone "${FIXTURE_DIR}/root-${_dir}")
    file(REMOVE_RECURSE "${_alone}" "${FIXTURE_DIR}/build-${_dir}")
    file(MAKE_DIRECTORY "${_alone}/examples" "${_alone}/planning")
    foreach(_entry_name IN LISTS _entries)
        if(_entry_name MATCHES "^(\\.|\\.\\.|examples|planning|build.*)$")
            continue()
        endif()
        file(CREATE_LINK "${PULP_SOURCE_DIR}/${_entry_name}" "${_alone}/${_entry_name}" SYMBOLIC)
    endforeach()
    file(CREATE_LINK "${_root}/examples/${_dir}" "${_alone}/examples/${_dir}" SYMBOLIC)
    string(REGEX REPLACE "add_executable\\(pulp-create-template-clap-probe.*$" "" _catch "${_text}")
    file(WRITE "${_alone}/examples/CMakeLists.txt" "${_catch}add_subdirectory(${_dir})\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_alone}" -B "${FIXTURE_DIR}/build-${_dir}"
            ${_generator} -DCMAKE_BUILD_TYPE=Release
            -DPULP_BUILD_TESTS=OFF -DPULP_BUILD_EXAMPLES=ON -DPULP_ENABLE_GPU=ON
            -DPULP_ENABLE_PULP_VELLUM=ON -DPULP_ENABLE_PULP_VELLUM_AUDIO=ON
            -DPULP_ENABLE_PULP_VELLUM_GRAPH=ON -DPULP_UI_FROM_VELLUM_IN_TREE=ON
            -DVellum_DIR=${VELLUM_DIR} ${_aax_args}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _held_out ERROR_VARIABLE _held_err)
    file(WRITE "${FIXTURE_DIR}/out/configure-${_dir}.log" "${_held_out}${_held_err}")
    string(REGEX REPLACE "[ \t\r\n]+" " " _held_text "${_held_out}${_held_err}")
    if(_rc EQUAL 0)
        _fail("${_held_name} configures in the mode now; take it off the configure hold")
    endif()
    if(NOT _held_text MATCHES "${_held_pattern}")
        _fail("${_held_name} was refused at configure for another reason "
            "(see ${FIXTURE_DIR}/out/configure-${_dir}.log)")
    endif()
    list(APPEND _configure_held_report
        "${_held_name}: HELD, refused at configure as expected: ${_held_why}")
endforeach()

# ── Build every declared format and the generated unit tests ───────────────
file(STRINGS "${FIXTURE_DIR}/targets.txt" _lines)
set(_targets pulp-create-template-clap-probe)
set(_probe "")
foreach(_line IN LISTS _lines)
    if(_line MATCHES "^probe=(.*)$")
        set(_probe "${CMAKE_MATCH_1}")
    elseif(_line MATCHES "^target=([^|]+)\\|")
        list(APPEND _targets "${CMAKE_MATCH_1}")
    elseif(_line MATCHES "^floor=(.*)$")
        list(APPEND _targets "${CMAKE_MATCH_1}")
    endif()
endforeach()
# Every target is built, past failures, so each variant is judged on its own.
execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
        "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/build" --target ${_targets} -- -k 0
    RESULT_VARIABLE _build_rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
file(WRITE "${FIXTURE_DIR}/out/build.log" "${_out}${_err}")
if(NOT EXISTS "${_probe}")
    _fail("the CLAP host probe did not build (see ${FIXTURE_DIR}/out/build.log)")
endif()
# A plug-in offers no clap.gui while CI, PULP_HEADLESS, PULP_TEST_MODE or
# PULP_DISABLE_PLUGIN_EDITOR is set (editor_environment.hpp), so on a runner,
# where CI=true, every editor check would fail and the editorless check could
# not. The probe runs with them cleared; it gives an editor no parent window,
# so nothing shows on screen.
set(_probe_run "${CMAKE_COMMAND}" -E env --unset=CI --unset=PULP_HEADLESS
    --unset=PULP_TEST_MODE --unset=PULP_DISABLE_PLUGIN_EDITOR "${_probe}")
foreach(_line IN LISTS _lines)
    if(_line MATCHES "^floor=(.*)$")
        set(_floor_target "${CMAKE_MATCH_1}")
        string(REGEX MATCH "${_floor_target}: [^\n]*FAILED|FAILED: [^\n]*${_floor_target}" _floor_failed "${_out}")
        if(_floor_failed)
            _fail("the link floor's ${_floor_target} did not build (see ${FIXTURE_DIR}/out/build.log)")
        endif()
    endif()
endforeach()
message(STATUS "create-templates: build finished (${_build_rc}); judging each variant")
endif()

# ── Per variant: entry points, host load, editor, offline render ──────────
function(_target_line target out_file out_bundle)
    set(${out_file} "" PARENT_SCOPE)
    set(${out_bundle} "" PARENT_SCOPE)
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "^target=${target}\\|([^|]*)\\|(.*)$")
            set(${out_file} "${CMAKE_MATCH_1}" PARENT_SCOPE)
            set(${out_bundle} "${CMAKE_MATCH_2}" PARENT_SCOPE)
        endif()
    endforeach()
endfunction()

function(_exports binary out)
    execute_process(COMMAND "${_nm}" -g "${binary}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _symbols ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        _fail("nm failed on ${binary}:\n${_err}")
    endif()
    set(${out} "${_symbols}" PARENT_SCOPE)
endfunction()

# The peak absolute sample of a render over its channels, from the metrics JSON
# it prints. A NaN or infinite sample fails the variant outright.
function(_render out_peak name label)
    execute_process(COMMAND "${PULP_CLI}" audio render ${ARGN} --json
            --out "${FIXTURE_DIR}/out/${name}-${label}.wav"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _json ERROR_VARIABLE _err)
    file(WRITE "${FIXTURE_DIR}/out/${name}-${label}.json" "${_json}")
    if(NOT _rc EQUAL 0)
        _fail("${name}: pulp audio render (${label}) failed (${_rc}):\n${_err}")
    endif()
    string(JSON _count ERROR_VARIABLE _jerr LENGTH "${_json}" channels)
    if(_jerr OR _count LESS 1)
        _fail("${name}: the render metrics list no channels (${_jerr}):\n${_json}")
    endif()
    set(_peak 0)
    math(EXPR _last "${_count} - 1")
    foreach(_i RANGE ${_last})
        string(JSON _channel_peak GET "${_json}" channels ${_i} peak)
        string(JSON _nan GET "${_json}" channels ${_i} nan_samples)
        string(JSON _inf GET "${_json}" channels ${_i} inf_samples)
        if(NOT _nan EQUAL 0 OR NOT _inf EQUAL 0)
            _fail("${name}: the ${label} render has ${_nan} NaN and ${_inf} infinite samples")
        endif()
        if(_channel_peak GREATER _peak)
            set(_peak "${_channel_peak}")
        endif()
    endforeach()
    set(${out_peak} "${_peak}" PARENT_SCOPE)
endfunction()

# The index of the node `selector` names in the element tree `tree`
# (`id:<id>` or `<kind>:<label>`), or -1.
function(_tree_find tree selector out_index)
    set(${out_index} -1 PARENT_SCOPE)
    string(REGEX MATCH "^([a-z]+):(.*)$" _ignored "${selector}")
    set(_key "${CMAKE_MATCH_1}")
    set(_want "${CMAKE_MATCH_2}")
    string(JSON _count ERROR_VARIABLE _err LENGTH "${tree}" nodes)
    if(_err OR _count EQUAL 0)
        return()
    endif()
    math(EXPR _last "${_count} - 1")
    foreach(_i RANGE ${_last})
        string(JSON _kind GET "${tree}" nodes ${_i} kind)
        string(JSON _id GET "${tree}" nodes ${_i} id)
        string(JSON _label ERROR_VARIABLE _no_label GET "${tree}" nodes ${_i} label)
        if((_key STREQUAL "id" AND _id STREQUAL _want) OR
           (_key STREQUAL _kind AND NOT _no_label AND _label STREQUAL _want))
            set(${out_index} ${_i} PARENT_SCOPE)
            return()
        endif()
    endforeach()
endfunction()

set(_report "")
set(_broken "")
foreach(_variant IN LISTS _selected)
    string(REPLACE "|" ";" _fields "${_variant}")
    list(GET _fields 0 _name)
    list(GET _fields 1 _kind)
    list(GET _fields 2 _editor)
    # Every artifact this variant declares, and the ones its build left out.
    set(_missing "")
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "^target=(${_name}(_[A-Za-z0-9]+|-test)?)\\|([^|]*)\\|")
            if(NOT EXISTS "${CMAKE_MATCH_3}")
                list(APPEND _missing "${CMAKE_MATCH_1}")
            endif()
        endif()
    endforeach()
    if(_name IN_LIST _configure_held_names)
        foreach(_line IN LISTS _configure_held_report)
            if(_line MATCHES "^${_name}: ")
                list(APPEND _report "${_line}")
            endif()
        endforeach()
        continue()
    endif()
    set(_held_reason "")
    foreach(_entry IN LISTS _held)
        if(_entry MATCHES "^${_name}\\|(.*)$")
            set(_held_reason "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    if(_held_reason)
        if(NOT _missing)
            _fail("${_name} builds in the mode now; take it off the held list")
        endif()
        list(APPEND _report "${_name}: HELD, configure ok, build fails as expected (${_missing}): ${_held_reason}")
        continue()
    endif()
    if(_missing)
        list(APPEND _broken "${_name}")
        list(APPEND _report "${_name}: configure ok, BUILD FAILED (${_missing})")
        continue()
    endif()
    set(_row "${_name}: configure ok, build ok")

    if(_kind STREQUAL "app")
        _target_line(${_name} _exe _unused)
        if(NOT EXISTS "${_exe}")
            _fail("${_name}: the app ${_exe} was not built")
        endif()
        list(APPEND _report "${_row}, app built")
        continue()
    endif()
    _target_line(${_name}_Standalone _exe _unused)
    if(NOT EXISTS "${_exe}")
        _fail("${_name}: the Standalone ${_exe} was not built")
    endif()
    if(_kind STREQUAL "standalone")
        list(APPEND _report "${_row}, Standalone built")
        continue()
    endif()

    _target_line(${_name}_VST3 _vst3 _unused)
    _exports("${_vst3}" _symbols)
    _expect("${_symbols}" " T _GetPluginFactory\n" "${_name} VST3 GetPluginFactory")
    _expect("${_symbols}" " T _bundleEntry\n" "${_name} VST3 bundleEntry")
    _target_line(${_name}_AU _au _unused)
    _exports("${_au}" _symbols)
    _expect("${_symbols}" " T _${_name}AUFactory\n" "${_name} AU factory")
    if(NOT _editor STREQUAL "no")
        _expect("${_symbols}" " S _OBJC_CLASS_\\$_PulpAUContractViewFactory_" "${_name} AU contract view factory")
    elseif(_symbols MATCHES "PulpAUContractViewFactory_")
        _fail("${_name}: an AU without an editor exports a contract view factory")
    endif()
    _target_line(${_name}_AAX _aax _unused)
    if(_aax_args)
        if(NOT EXISTS "${_aax}")
            _fail("${_name}: AAX is enabled but ${_name}_AAX was not built")
        endif()
        _exports("${_aax}" _symbols)
        _expect("${_symbols}" " T _ACFRegisterPlugin\n" "${_name} AAX ACFRegisterPlugin")
        _expect("${_symbols}" " T _ACFGetClassFactory\n" "${_name} AAX ACFGetClassFactory")
    endif()
    _target_line(${_name}_CLAP _clap _clap_bundle)
    _exports("${_clap}" _symbols)
    _expect("${_symbols}" " [DST] _clap_entry\n" "${_name} CLAP clap_entry")
    string(APPEND _row ", entry points ok")

    # Host load, and the editor through the Vellum route.
    if(_editor STREQUAL "unsupported")
        execute_process(COMMAND ${_probe_run} "${_clap}" --editor "${FIXTURE_DIR}/out/${_name}-editor.png"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(_rc EQUAL 0)
            _fail("${_name}: an editor whose script calls an unsupported API opened:\n${_out}")
        endif()
        if(NOT _err MATCHES "'createHologram' is not defined" OR
           NOT _err MATCHES "Vellum scripted editor failed to load")
            _fail("${_name}: the editor did not name the unsupported call:\n${_out}${_err}")
        endif()
        string(APPEND _row ", dlopen ok, editor refused, naming 'createHologram'")
    elseif(_editor STREQUAL "yes" OR _editor STREQUAL "blank")
        set(_png "${FIXTURE_DIR}/out/${_name}-editor.png")
        execute_process(COMMAND ${_probe_run} "${_clap}" --editor "${_png}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(NOT _rc EQUAL 0)
            _fail("${_name}: the CLAP host probe failed:\n${_out}${_err}")
        endif()
        _expect("${_out}" "ok: editor [0-9]+x[0-9]+ captured" "${_name} editor captured")
        string(REGEX MATCH "editor [0-9]+x[0-9]+ captured [0-9]+x[0-9]+" _size "${_out}")
        # A blank or single-colour frame is a capture of nothing drawn.
        execute_process(COMMAND "${_python}" -I
                "${PULP_SOURCE_DIR}/test/fixtures/create_templates_in_tree/png_colors.py" "${_png}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _colors ERROR_VARIABLE _err)
        string(STRIP "${_colors}" _colors)
        string(REGEX REPLACE " .*" "" _distinct "${_colors}")
        if(_editor STREQUAL "blank")
            if(_rc EQUAL 0)
                _fail("${_name}: its editor draws now (${_distinct} colours); mark it yes")
            elseif(NOT _rc EQUAL 1)
                _fail("${_name}: the editor frame ${_png} could not be read: ${_err}")
            endif()
            string(APPEND _row ", dlopen ok, ${_size}, BLANK (the template's view draws nothing)")
        elseif(NOT _rc EQUAL 0)
            _fail("${_name}: the editor frame ${_png} shows nothing drawn (colours, largest share: ${_colors}) ${_err}")
        else()
            string(APPEND _row ", dlopen ok, ${_size} (${_distinct} colours)")
        endif()
        list(GET _fields 4 _controls)
        list(GET _fields 5 _drag)
        if(_controls OR _drag)
            # The element tree, and the controls the template must show.
            set(_tree_file "${FIXTURE_DIR}/out/${_name}-tree.json")
            execute_process(COMMAND ${_probe_run} "${_clap}" --editor "${_png}" --tree "${_tree_file}"
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
            if(NOT _rc EQUAL 0)
                _fail("${_name}: the editor gave no element tree:\n${_out}${_err}")
            endif()
            file(READ "${_tree_file}" _tree)
            string(REPLACE "," ";" _controls "${_controls}")
            foreach(_control IN LISTS _controls)
                _tree_find("${_tree}" "${_control}" _index)
                if(_index LESS 0)
                    _fail("${_name}: the editor shows no ${_control} (tree: ${_tree_file})")
                endif()
            endforeach()
            list(LENGTH _controls _control_count)
            string(APPEND _row ", ${_control_count} expected controls present")
        endif()
        if(_drag)
            # Drag the control up from its centre: the bound parameter and the
            # control's value must both move.
            string(REGEX MATCH "^(.*)>(.*)$" _ignored "${_drag}")
            set(_control "${CMAKE_MATCH_1}")
            set(_param "${CMAKE_MATCH_2}")
            _tree_find("${_tree}" "${_control}" _index)
            string(JSON _x GET "${_tree}" nodes ${_index} x)
            string(JSON _y GET "${_tree}" nodes ${_index} y)
            string(JSON _w GET "${_tree}" nodes ${_index} width)
            string(JSON _h GET "${_tree}" nodes ${_index} height)
            string(JSON _value_before GET "${_tree}" nodes ${_index} value)
            # math() is integer-only; whole points are close enough to aim.
            foreach(_coordinate _x _y _w _h)
                string(REGEX REPLACE "\\..*$" "" ${_coordinate} "${${_coordinate}}")
            endforeach()
            math(EXPR _cx "${_x} + ${_w} / 2")
            math(EXPR _cy "${_y} + ${_h} / 2")
            # Away from the end the value sits nearer: up from the lower
            # half, down from the upper (a Mix that opens at 100% cannot
            # move up).
            if(_value_before GREATER 0.5)
                math(EXPR _ty "${_cy} + 60")
            else()
                math(EXPR _ty "${_cy} - 60")
            endif()
            set(_after_file "${FIXTURE_DIR}/out/${_name}-tree-after-drag.json")
            execute_process(COMMAND ${_probe_run} "${_clap}" --editor "${FIXTURE_DIR}/out/${_name}-after-drag.png"
                    --drag ${_cx} ${_cy} ${_cx} ${_ty} --param "${_param}" --tree "${_after_file}"
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
            if(NOT _rc EQUAL 0)
                _fail("${_name}: the drag on ${_control} failed:\n${_out}${_err}")
            endif()
            if(NOT _out MATCHES "param ${_param} before=([^ ]+) after=([^ \n]+)")
                _fail("${_name}: the probe reported no ${_param} values:\n${_out}")
            endif()
            set(_param_before "${CMAKE_MATCH_1}")
            set(_param_after "${CMAKE_MATCH_2}")
            if(_param_before STREQUAL _param_after)
                _fail("${_name}: dragging ${_control} left ${_param} at ${_param_before}")
            endif()
            file(READ "${_after_file}" _tree_after)
            _tree_find("${_tree_after}" "${_control}" _index_after)
            string(JSON _value_after GET "${_tree_after}" nodes ${_index_after} value)
            if(_value_after STREQUAL _value_before)
                _fail("${_name}: ${_control} still shows ${_value_before} after the drag")
            endif()
            string(APPEND _row ", drag ${_control}: ${_param} ${_param_before} -> ${_param_after}")
        endif()
    else()
        execute_process(COMMAND ${_probe_run} "${_clap}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(NOT _rc EQUAL 0)
            _fail("${_name}: the CLAP host probe failed:\n${_out}${_err}")
        endif()
        execute_process(COMMAND ${_probe_run} "${_clap}" --editor "${FIXTURE_DIR}/out/${_name}-none.png"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(_rc EQUAL 0)
            _fail("${_name}: a plug-in built without an editor opened one:\n${_out}")
        endif()
        # Only this reason counts as no editor; a crash also exits non-zero.
        if(NOT _err MATCHES "FAIL: the plug-in offers no clap.gui extension")
            _fail("${_name}: the editor probe failed for another reason than no editor:\n${_out}${_err}")
        endif()
        string(APPEND _row ", dlopen ok, no editor (as declared)")
    endif()

    # Offline render: audible with a signal, silent without one.
    set(_common --plugin "${_clap_bundle}" --format clap --duration-ms 400 --sample-rate 48000)
    if(_kind STREQUAL "instrument")
        # An instrument declares no audio input, and a CLAP's ports are static.
        _render(_loud ${_name} note ${_common} --in-channels 0 --midi note:60,100,0)
        _render(_quiet ${_name} no-note ${_common} --in-channels 0)
    else()
        _render(_loud ${_name} sine ${_common} --input-signal sine:440,-6)
        _render(_quiet ${_name} silence ${_common} --input-signal silence)
    endif()
    if(NOT _loud GREATER 0.01)
        _fail("${_name}: the render with a signal peaked at ${_loud}, expected audible output")
    endif()
    if(_quiet GREATER 0.0001)
        _fail("${_name}: the control render peaked at ${_quiet}, expected silence")
    endif()
    string(APPEND _row ", render peak ${_loud} (control ${_quiet})")
    list(APPEND _report "${_row}")
endforeach()

# ── The editor-less link floor, re-pointed for the mode ────────────────────
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${FIXTURE_DIR}/build/examples"
        -R "^(no-editor-plugin-link-floor-artifacts|plugin-third-party-notices)$" --output-on-failure
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
file(WRITE "${FIXTURE_DIR}/out/link-floor.log" "${_out}${_err}")
if(NOT _rc EQUAL 0 OR NOT _out MATCHES "100% tests passed(, 0 tests failed)? out of 2")
    _fail("the editor-less link floor failed in the mode:\n${_out}${_err}")
endif()
list(APPEND _report "link floor: NO_EDITOR modules clean, Vellum-editor control seen, notices ok")

foreach(_row IN LISTS _report)
    message(STATUS "create-templates: ${_row}")
endforeach()
if(_broken)
    _fail("${_broken} did not build in the mode (see ${FIXTURE_DIR}/out/build.log)")
endif()
message(STATUS "create-templates (in-tree mode): ok")
