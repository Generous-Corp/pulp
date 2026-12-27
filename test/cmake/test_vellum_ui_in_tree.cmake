# test_vellum_ui_in_tree.cmake: PULP_UI_FROM_VELLUM_IN_TREE, which leaves
# Pulp's own UI directories out of the source tree and serves pulp::view,
# canvas, render, design-import, view-audio and view-tooling from an installed
# Vellum SDK (integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake).
#
# Scenarios (-DSCENARIO=...):
#   guards  Stand-in targets, no Vellum needed. A complete set defines all six
#           names on the Vellum stand-ins and marks the in-tree GPU device
#           alias's real target; a defined pulp-view-core, a lower-case
#           pulp::render left on Pulp's own renderer, and a missing editor
#           bridge are each refused.
#   graph-editor  The node editor in this mode. Stand-in targets, no Vellum
#           needed. The legacy GraphEditorView suites register only while
#           pulp::view-graph-editor exists (control: they do when it does),
#           pulp::vellum-graph's closure passes the package's link-edge check
#           without that target (control: the same closure with it added is
#           refused), and the option refuses to configure without
#           PULP_ENABLE_PULP_VELLUM_GRAPH.
#   install-rules  A static read of PulpInstallRules.cmake: every install of a
#           path under a skipped directory is gated on the mode, and the target
#           and header drops are wired in.
#   sdk-provenance  PulpVellumSdkProvenance.cmake against a stand-in Vellum
#           release staged by the real bundle_vellum_sdk.py: a whole copy is the
#           pinned release (or another release under another lock), and a copy
#           with a modified dylib or header, an added file or a retargeted
#           symlink is local and unverified. So are forged stagings (a lock
#           digest marker without a manifest; an empty, garbage or short
#           marker; a manifest for another archive) and an unstaged Vellum_DIR.
#           A Vellum root that also holds another package is refused.
#           Also checks that every entry of the module's `|`-separated lists
#           is whole.
#   cli-force-load  pulp-cli's force-load of Pulp's UI archives (macOS): applied
#           with the mode off. With it on, only the archives that stay Pulp's own
#           are force-loaded and the UI names (Vellum's shared libraries) are not;
#           a Pulp UI archive still defined under the mode is refused.
#   real    The Pulp source tree configured twice against an installed Vellum
#           SDK (-DVELLUM_DIR=<dir with VellumConfig.cmake>), tests and
#           examples off. With the option off it configures and generates with
#           Pulp's own UI. With it on it leaves out exactly the listed
#           directories, serves all six names from Vellum, and the module's
#           scan of every target's link, include and definition properties
#           reports exactly the consumers listed in _unported below, which still
#           name a UI target the mode does not define; every CMake error must be
#           one of those. The list only shrinks: a consumer that is ported must
#           leave it, and a new one, by any spelling, fails the test. Without
#           VELLUM_DIR it prints SKIP, unless REQUIRE_VELLUM is on. With no
#           unported consumer left, the option-on tree builds
#           pulp-format-core, pulp-format-view and pulp-vellum; nm confirms
#           format-core is the PULP_FORMAT_LEGACY_VIEW=0 build. A probe
#           plug-in added to the same profile builds its CLAP module without
#           PULP_CLAP_GUI, the tree's UI provider is Vellum (so each Pulp view
#           editor keyword is refused), a program linking pulp::format-view
#           alone reaches both adapters, and Processor's slot probes built
#           against the mode's format-core interface match the mode-1 build.
#           The inspector overlay (pulp-inspect), its UI adapter and the
#           appearance audit build in the same tree on Vellum's view mirror.
#   guards also reads the inspector sources: each must name Pulp's own view,
#           canvas and design layer only in the else branch of
#           #if PULP_INSPECT_VELLUM_UI (with a fixture that is refused).
#
# Inputs: PULP_SOURCE_DIR, FIXTURE_DIR, SCENARIO, and for `real` VELLUM_DIR and
# optionally PULP_CONTROL_DAEMON_TEST (the default tree's broker daemon test,
# which drives the controller lease against the mode's control hosts).

cmake_minimum_required(VERSION 3.25)

foreach(_required PULP_SOURCE_DIR FIXTURE_DIR SCENARIO)
    if(NOT ${_required})
        message(FATAL_ERROR "test_vellum_ui_in_tree: ${_required} is required")
    endif()
endforeach()

set(_module "${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake")

function(_expect text pattern what)
    if(NOT text MATCHES "${pattern}")
        message(FATAL_ERROR "${SCENARIO}: expected ${what} (/${pattern}/) in:\n${text}")
    endif()
endfunction()

function(_reject text pattern what)
    if(text MATCHES "${pattern}")
        message(FATAL_ERROR "${SCENARIO}: unexpected ${what} (/${pattern}/) in:\n${text}")
    endif()
endfunction()

# Configures a fixture project whose body is `body` and returns its result code
# and combined output. `_fixture_languages` (default NONE) names the project's
# languages; `_fixture_consumer` is written to consumer/CMakeLists.txt.
set(_fixture_languages NONE)
set(_fixture_consumer "")
# Sets `out` to the load commands `otool -L` printed, without its first line,
# which is the binary's own path followed by a colon. That path is the build
# directory, which can contain "vellum" (the default fixture directory is
# build/test/vellum-ui-in-tree), so a check of the whole output would match it.
function(_vellum_in_tree_load_commands otool_output out)
    # string(FIND), not a ^-anchored REGEX REPLACE: CMake re-anchors ^ after
    # each replacement, which would strip every line.
    string(FIND "${otool_output}" "\n" _end)
    set(_loads "")
    if(_end GREATER -1)
        math(EXPR _start "${_end} + 1")
        string(SUBSTRING "${otool_output}" ${_start} -1 _loads)
    endif()
    set(${out} "${_loads}" PARENT_SCOPE)
endfunction()

function(_fixture name body out_rc out_text)
    set(_dir "${FIXTURE_DIR}/${name}")
    file(REMOVE_RECURSE "${_dir}")
    file(WRITE "${_dir}/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.25)\n"
        "project(pulp_vellum_ui_in_tree_${name} LANGUAGES ${_fixture_languages})\n"
        "set(PULP_UI_FROM_VELLUM_IN_TREE ON)\n"
        "include(\"${_module}\")\n"
        "${body}")
    if(_fixture_consumer)
        file(WRITE "${_dir}/consumer/CMakeLists.txt" "${_fixture_consumer}")
        file(WRITE "${_dir}/consumer/consumer.c" "int pulp_consumer(void) { return 0; }\n")
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_dir}" -B "${_dir}/build"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_out}${_err}" PARENT_SCOPE)
endfunction()

# Builds the control broker in an option-on tree with the GPU on. The broker is
# build-ordered after the installed Standalone control host, so the host and the
# Standalone control runtime build with it, and the host's control-shipping scan
# runs on the linked binary. In the mode the host holds the contract Standalone
# composition: it links the view-free Standalone core, serves session control
# and a parameter gesture through the installed host, and declares no GPU
# health (the scan refuses a declared capability whose implementation is absent). `ninja` is
# the scenario's ninja, or empty when it configured with the default generator;
# the link-line check reads Ninja's build graph and is skipped without it.
function(_vellum_in_tree_control_build build_dir ninja)
    file(STRINGS "${build_dir}/CMakeCache.txt" _scan_line
        REGEX "^PULP_pulp-control-standalone-host_CONTROL_SHIPPING_SCAN_TARGET:")
    file(STRINGS "${build_dir}/CMakeCache.txt" _manifest_line
        REGEX "^PULP_pulp-control-standalone-host_INSPECTOR_MANIFEST:")
    string(REGEX REPLACE "^[^=]*=" "" _scan_target "${_scan_line}")
    string(REGEX REPLACE "^[^=]*=" "" _manifest "${_manifest_line}")
    if(NOT _scan_target OR NOT _manifest)
        message(FATAL_ERROR "real: the Standalone control host has no shipping scan or manifest in ${build_dir}")
    endif()
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${build_dir}"
            --target pulp-control-broker "${_scan_target}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: the control broker or its Standalone control host did not build in the mode:\n${_out}${_err}")
    endif()
    foreach(_artifact IN ITEMS inspect/pulp-control-broker inspect/pulp-control-standalone-host)
        if(NOT EXISTS "${build_dir}/${_artifact}")
            message(FATAL_ERROR "real: the build succeeded but ${_artifact} is missing")
        endif()
    endforeach()
    file(READ "${_manifest}" _capabilities)
    _expect("${_capabilities}" "\"dev\\.pulp\\.state/read@1\"" "state read declared by the Standalone control host")
    _expect("${_capabilities}" "\"dev\\.pulp\\.session/control@1\"" "session control declared by the contract Standalone control host")
    _expect("${_capabilities}" "\"dev\\.pulp\\.state/parameter-gesture@1\"" "a parameter gesture declared by the contract Standalone control host")
    _reject("${_capabilities}" "dev\\.pulp\\.gpu/health\\.read@1" "GPU health declared by the contract Standalone control host")
    # The broker launches the host under library validation, so the host must
    # load no Vellum runtime library signed by another identity.
    if(APPLE)
        execute_process(COMMAND otool -L "${build_dir}/inspect/pulp-control-standalone-host"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _loads ERROR_VARIABLE _err)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "real: otool could not read the Standalone control host:\n${_err}")
        endif()
        _vellum_in_tree_load_commands("${_loads}" _loads)
        _expect("${_loads}" "libSystem" "the control host's load commands (control: libSystem)")
        _reject("${_loads}" "vellum" "a Vellum runtime library among the Standalone control host's load commands")
    endif()
    if(ninja)
        execute_process(COMMAND "${ninja}" -C "${build_dir}" -t commands pulp-control-standalone-host
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _commands ERROR_QUIET)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "real: ninja could not list the Standalone control host's commands")
        endif()
        string(REGEX MATCH "[^\n]*-o inspect/pulp-control-standalone-host [^\n]*" _link "${_commands}")
        if(NOT _link)
            message(FATAL_ERROR "real: no link command for the Standalone control host in:\n${_commands}")
        endif()
        _expect("${_link}" "libpulp-standalone-contract\\.a" "the view-free Standalone core in the host's link")
        _reject("${_link}" "libpulp-standalone\\.a" "the Standalone chrome archive in the host's link")
        message(STATUS "real: the control broker and its Standalone control host build in the mode, on the view-free Standalone core")
    else()
        message(STATUS "real: the control broker and its Standalone control host build in the mode; "
            "the host's link line is not read (it needs Ninja's build graph)")
    endif()
    _vellum_in_tree_control_lease("${build_dir}")
endfunction()

# The controller lease through the broker, where the UI comes from Vellum. It
# builds a test-only host on the contract composition that also holds a
# sequencer channel and a prepared transport, then runs the default tree's
# broker daemon test (PULP_CONTROL_DAEMON_TEST) against it and against the mode's
# Standalone control host: each write is refused without the lease, a parameter
# gesture, a sequencer edit and a transport loop write are accepted with it,
# and the edit is refused again after release. With REQUIRE_VELLUM (the Vellum
# SDK consumer lane) a missing daemon test fails the scenario; otherwise it is
# skipped, and said so.
function(_vellum_in_tree_control_lease build_dir)
    if(NOT APPLE)
        return()
    endif()
    if(NOT PULP_CONTROL_DAEMON_TEST OR NOT EXISTS "${PULP_CONTROL_DAEMON_TEST}")
        if(REQUIRE_VELLUM)
            message(FATAL_ERROR "real: REQUIRE_VELLUM is on but no broker daemon test was "
                "passed in (PULP_CONTROL_DAEMON_TEST='${PULP_CONTROL_DAEMON_TEST}'), so the "
                "controller lease would not be driven in the mode")
        endif()
        message(STATUS "real: the controller lease is not driven in the mode; "
            "no broker daemon test was passed in (PULP_CONTROL_DAEMON_TEST)")
        return()
    endif()
    file(STRINGS "${build_dir}/CMakeCache.txt" _scan_line
        REGEX "^PULP_pulp-control-contract-sequencer-host_CONTROL_SHIPPING_SCAN_TARGET:")
    string(REGEX REPLACE "^[^=]*=" "" _scan_target "${_scan_line}")
    if(NOT _scan_target)
        message(FATAL_ERROR "real: the contract sequencer host has no shipping scan in ${build_dir}")
    endif()
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${build_dir}" --target "${_scan_target}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: the contract sequencer host did not build in the mode:\n${_out}${_err}")
    endif()
    set(_sequencer_host "${build_dir}/inspect/pulp-control-contract-sequencer-host")
    execute_process(COMMAND otool -L "${_sequencer_host}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _loads ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: otool could not read the contract sequencer host:\n${_err}")
    endif()
    _vellum_in_tree_load_commands("${_loads}" _loads)
    _expect("${_loads}" "libSystem" "the contract sequencer host's load commands (control: libSystem)")
    _reject("${_loads}" "vellum" "a Vellum runtime library among the contract sequencer host's load commands")
    # A tree with tests off leaves the Standalone control host unsigned and
    # group-readable; the broker launches only an owner-private, signed host,
    # so both hosts run from private copies signed the way the installed one is.
    set(_private "${build_dir}/contract-lease-host")
    file(REMOVE_RECURSE "${_private}")
    file(MAKE_DIRECTORY "${_private}")
    file(CHMOD "${_private}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
    foreach(_host pulp-control-standalone-host pulp-control-contract-sequencer-host)
        foreach(_file "${_host}" "${_host}.inspector-capabilities.json")
            file(COPY_FILE "${build_dir}/inspect/${_file}" "${_private}/${_file}")
        endforeach()
        execute_process(COMMAND codesign --force --sign - --options library "${_private}/${_host}"
            RESULT_VARIABLE _rc ERROR_VARIABLE _err)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "real: could not sign the private ${_host} copy:\n${_err}")
        endif()
        file(CHMOD "${_private}/${_host}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
        file(CHMOD "${_private}/${_host}.inspector-capabilities.json"
            PERMISSIONS OWNER_READ OWNER_WRITE)
    endforeach()
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env
            "PULP_CONTROL_CONTRACT_HOST=${_private}/pulp-control-standalone-host"
            "PULP_CONTROL_CONTRACT_SEQUENCER_HOST=${_private}/pulp-control-contract-sequencer-host"
            "${PULP_CONTROL_DAEMON_TEST}" "[contract-composition],[contract-sequencer]"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX MATCH "All tests passed \\(([0-9]+) assertions in 2 test cases\\)" _passed "${_out}")
    if(NOT _rc EQUAL 0 OR NOT _passed)
        message(FATAL_ERROR "real: the controller lease did not hold through the broker in the mode (${_rc}):\n${_out}${_err}")
    endif()
    message(STATUS "real: the broker grants the controller lease to the mode's hosts; "
        "a gesture, a sequencer edit and a transport loop write are refused without it and accepted with it")
endfunction()

# `pulp doctor gpu` in the mode runs Pulp's compute probe and hands rendering
# health to `vellum diagnose-gpu`. A stub Vellum CLI stands in for each answer
# diagnose-gpu can give, so the exit code and messages are checked whatever this
# host's GPU is: the compute probe alone decides nothing, and a Vellum failure
# is never reported as healthy.
function(_vellum_in_tree_doctor_gpu cli scratch)
    set(_stub "${scratch}/vellum-stub.sh")
    file(WRITE "${_stub}" "#!/bin/sh\necho \"stub-vellum $*\" >> \"$VELLUM_STUB_LOG\"\necho STUB-STDOUT\nexit \"$VELLUM_STUB_EXIT\"\n")
    file(CHMOD "${_stub}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
    # Every invocation derives its expected verdict and exit from its OWN
    # output: the host may legitimately measure compute as pass, fail or
    # unavailable, and a verdict sampled from another invocation could differ.
    # Vellum 0 is in the loop so a call site that returns 0 whenever Vellum
    # succeeds fails here whichever way compute came out.
    foreach(_case "0|" "4|rendering capability unavailable" "5|" "1|")
        string(REPLACE "|" ";" _f "${_case}")
        list(GET _f 0 _vellum_exit)
        list(GET _f 1 _needle)
        file(REMOVE "${scratch}/vellum-stub.log")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env PULP_VELLUM_CLI=${_stub}
                VELLUM_STUB_LOG=${scratch}/vellum-stub.log VELLUM_STUB_EXIT=${_vellum_exit}
                "${cli}" doctor gpu --json
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        string(JSON _json_verdict ERROR_VARIABLE _verdict_error GET "${_out}" verdict)
        if(_verdict_error)
            message(FATAL_ERROR "real: doctor gpu --json did not print one JSON document: ${_verdict_error}\n${_out}${_err}")
        endif()
        string(JSON _probe_count LENGTH "${_out}" probes)
        math(EXPR _last "${_probe_count} - 1")
        set(_compute "")
        foreach(_i RANGE ${_last})
            string(JSON _id GET "${_out}" probes ${_i} probe_id)
            if(_id STREQUAL "gpu-compute-magnitude")
                string(JSON _compute GET "${_out}" probes ${_i} verdict)
            endif()
        endforeach()
        if(_compute STREQUAL "")
            message(FATAL_ERROR "real: doctor gpu --json has no gpu-compute-magnitude probe:\n${_out}")
        endif()
        # The renderer probes are always recorded unavailable in the mode, and
        # a measured compute failure outranks them: the Pulp-only verdict is
        # fail then, and unavailable otherwise.
        if(_compute STREQUAL "fail")
            set(_expected_verdict fail)
        else()
            set(_expected_verdict unavailable)
        endif()
        if(NOT _json_verdict STREQUAL _expected_verdict)
            message(FATAL_ERROR "real: doctor gpu's Pulp-only JSON verdict was '${_json_verdict}', expected '${_expected_verdict}' with compute ${_compute}:\n${_out}")
        endif()
        _reject("${_out}${_err}" "unavailable in this SDK|validation failed"
            "doctor gpu refused, invalid, or built without its compute probe in the mode")
        file(READ "${scratch}/vellum-stub.log" _log)
        _expect("${_log}" "stub-vellum diagnose-gpu" "doctor gpu forwarding rendering to vellum diagnose-gpu")
        # Vellum's answer combines with this invocation's compute verdict. A
        # failure on either side is 1 and outranks unavailable; 0 needs both
        # to pass; anything else is 2.
        if(_compute STREQUAL "fail" OR _vellum_exit EQUAL 5 OR _vellum_exit EQUAL 1)
            set(_expected 1)
        elseif(_compute STREQUAL "pass" AND _vellum_exit EQUAL 0)
            set(_expected 0)
        else()
            set(_expected 2)
        endif()
        if(NOT _rc EQUAL _expected)
            message(FATAL_ERROR "real: doctor gpu exited ${_rc}, expected ${_expected}, with compute ${_compute} and vellum diagnose-gpu ${_vellum_exit}:\n${_out}${_err}")
        endif()
        if(_needle)
            _expect("${_err}" "${_needle}" "doctor gpu saying the rendering capability is unavailable")
        endif()
    endforeach()
    # --json keeps standard output one document: Vellum's output goes to stderr.
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env PULP_VELLUM_CLI=${_stub}
            VELLUM_STUB_LOG=${scratch}/vellum-stub.log VELLUM_STUB_EXIT=0
            "${cli}" doctor gpu --json
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    _reject("${_out}" "STUB-STDOUT" "Vellum's output on doctor gpu --json's standard output")
    _expect("${_err}" "STUB-STDOUT" "Vellum's output on standard error under --json")
    if(NOT _rc EQUAL 0 AND NOT _rc EQUAL 1 AND NOT _rc EQUAL 2)
        message(FATAL_ERROR "real: doctor gpu --json returned an invalid status ${_rc}:\n${_out}${_err}")
    endif()
    # An older Vellum selected through PULP_VELLUM_CLI may have no adapter probe
    # at all and answer 4 for that reason. Pulp must not claim the probe ran:
    # it says only that the capability was unavailable, and Vellum's own
    # explanation reaches the user.
    set(_old "${scratch}/vellum-old-stub.sh")
    file(WRITE "${_old}" "#!/bin/sh\necho 'diagnose-gpu: this Vellum SDK ships no GPU adapter probe'\nexit 4\n")
    file(CHMOD "${_old}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env PULP_VELLUM_CLI=${_old}
            "${cli}" doctor gpu --json
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "real: doctor gpu exited 0 with an older Vellum's unavailable answer:\n${_out}${_err}")
    endif()
    _expect("${_err}" "this Vellum SDK ships no GPU adapter probe"
        "the older Vellum's own explanation passed through")
    _expect("${_err}" "rendering capability unavailable" "doctor gpu saying the capability is unavailable")
    _reject("${_err}" "found no usable|probe ran|adapter probe \\(vellum-gpu-adapter-probe\\)"
        "doctor gpu claiming the adapter probe ran")
    # --no-render acquires nothing and forwards nothing.
    file(REMOVE "${scratch}/vellum-stub.log")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env PULP_VELLUM_CLI=${_stub}
            VELLUM_STUB_LOG=${scratch}/vellum-stub.log VELLUM_STUB_EXIT=0
            "${cli}" doctor gpu --no-render --json
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 2)
        message(FATAL_ERROR "real: doctor gpu --no-render exited ${_rc}, expected 2:\n${_out}${_err}")
    endif()
    string(JSON _no_render_verdict GET "${_out}" verdict)
    if(NOT _no_render_verdict STREQUAL "unverified")
        message(FATAL_ERROR "real: doctor gpu --no-render reported '${_no_render_verdict}', not unverified:\n${_out}")
    endif()
    _reject("${_out}" "gpu-compute-magnitude" "a compute probe entry in the no-render result")
    if(EXISTS "${scratch}/vellum-stub.log")
        message(FATAL_ERROR "real: doctor gpu --no-render ran vellum diagnose-gpu")
    endif()
    message(STATUS "real: doctor gpu runs the compute probe and forwards rendering health to vellum diagnose-gpu")
endfunction()

# `pulp validate --screenshot` is retired in the mode and names where capture lives.
function(_vellum_in_tree_validate_screenshot cli scratch)
    set(_project "${scratch}/screenshot-project")
    file(MAKE_DIRECTORY "${_project}/core" "${_project}/build")
    file(WRITE "${_project}/CMakeLists.txt" "# a Pulp project root for pulp validate\n")
    # A passing targeted validator is the control: --screenshot must still be
    # rejected when the target itself reports success.
    set(_bundle "${scratch}/passing-target.app")
    file(MAKE_DIRECTORY "${_bundle}/Contents/MacOS")
    file(WRITE "${_bundle}/Contents/MacOS/passing-target" "#!/bin/sh\nexit 0\n")
    file(CHMOD "${_bundle}/Contents/MacOS/passing-target"
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
    execute_process(COMMAND "${cli}" validate --target standalone "${_bundle}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: targeted validator control did not pass (${_rc}):\n${_out}${_err}")
    endif()
    _expect("${_out}" "standalone.*PASSED|standalone.*SKIPPED" "the passing targeted validator control")
    execute_process(COMMAND "${cli}" validate --target standalone --screenshot "${_bundle}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "real: --target standalone --screenshot succeeded despite a passing validator:\n${_out}${_err}")
    endif()
    _expect("${_err}" "vellum screenshot --bundle B --output editor\\.png" "targeted validation's retire message")
    # The targeted JSON report names the retirement, so a report-only reader
    # sees the failure's reason and not just a failed count.
    execute_process(COMMAND "${cli}" validate --target standalone --screenshot --json "${_bundle}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "real: --target standalone --screenshot --json succeeded:\n${_out}${_err}")
    endif()
    _expect("${_out}" "\"type\": \"screenshot\", \"status\": \"unavailable\"" "the targeted report's retired-flag entry")

    execute_process(COMMAND "${cli}" validate --screenshot WORKING_DIRECTORY "${_project}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "real: validate --screenshot succeeded in the mode:\n${_out}${_err}")
    endif()
    _expect("${_err}" "vellum screenshot --bundle B --output editor\\.png" "the retire message naming vellum screenshot")
    _expect("${_err}" "vellum/issues/894" "the retire message naming the tracking issue")
    # The human summary counts the retired flag before it prints, so it agrees
    # with the non-zero exit instead of reporting zero failures.
    _expect("${_out}" "Validation Summary: [0-9]+ total, [0-9]+ passed, [1-9][0-9]* failed"
        "the human summary counting the retired --screenshot as a failure")
    # Under --json the report must agree with the exit: the retired flag is a
    # failed, unavailable entry, and the bundle set is not install-ready.
    execute_process(COMMAND "${cli}" validate --screenshot --json WORKING_DIRECTORY "${_project}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "real: validate --screenshot --json succeeded in the mode:\n${_out}${_err}")
    endif()
    string(FIND "${_out}" "{\n  \"version\"" _at)
    if(_at LESS 0)
        message(FATAL_ERROR "real: validate --screenshot --json printed no report:\n${_out}${_err}")
    endif()
    string(SUBSTRING "${_out}" ${_at} -1 _report)
    string(JSON _failed GET "${_report}" summary failed)
    string(JSON _ready GET "${_report}" install_ready)
    if(_failed LESS 1 OR _ready)
        message(FATAL_ERROR "real: validate --screenshot --json exited ${_rc} but reported "
            "failed=${_failed} install_ready=${_ready}:\n${_report}")
    endif()
    _expect("${_report}" "\"status\": \"unavailable\"" "the retired flag's report entry")
    _expect("${_report}" "vellum/issues/894" "the report entry naming the tracking issue")
endfunction()

# `pulp design <verb>` forwards to `vellum design`, under Vellum's name for
# the verb and with its arguments unchanged, and returns Vellum's status.
function(_vellum_in_tree_design_forward cli scratch)
    set(_stub "${scratch}/vellum-design-stub.sh")
    file(WRITE "${_stub}" "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$VELLUM_STUB_ARGV\"\nexit 6\n")
    file(CHMOD "${_stub}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
    foreach(_case "lint|md-lint" "diff|md-diff" "compile|compile" "lint-adherence|lint-adherence"
            "record|record" "gallery|gallery" "tweak|tweak" "handoff|handoff" "variants|variants")
        string(REPLACE "|" ";" _f "${_case}")
        list(GET _f 0 _pulp_verb)
        list(GET _f 1 _vellum_verb)
        file(REMOVE "${scratch}/design-argv")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env PULP_VELLUM_CLI=${_stub}
                VELLUM_STUB_ARGV=${scratch}/design-argv
                "${cli}" design ${_pulp_verb} "a b.md" --json
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(NOT _rc EQUAL 6)
            message(FATAL_ERROR "real: 'pulp design ${_pulp_verb}' exited ${_rc}, not Vellum's 6:\n${_out}${_err}")
        endif()
        file(READ "${scratch}/design-argv" _argv)
        if(NOT _argv STREQUAL "design\n${_vellum_verb}\na b.md\n--json\n")
            message(FATAL_ERROR "real: 'pulp design ${_pulp_verb}' forwarded:\n${_argv}")
        endif()
    endforeach()
    message(STATUS "real: pulp design's offline verbs forward to vellum design")
endfunction()

# `pulp_gpu_doctor` over the installed sibling layout (pulp-mcp beside
# pulp-cpp) in the mode. The exit can differ from the Pulp-only JSON verdict
# here, so the tool must return the command's exit, never one derived from the
# verdict: each answer is judged by the compute probe in its own evidence and
# the stub's Vellum status, and Vellum's report comes back separately.
function(_vellum_in_tree_mcp_gpu_doctor build_dir cli scratch)
    set(_mcp "${build_dir}/tools/mcp/pulp-mcp")
    if(NOT EXISTS "${_mcp}")
        message(FATAL_ERROR "real: pulp-mcp built but ${_mcp} is missing")
    endif()
    set(_install "${scratch}/mcp-install/bin")
    file(REMOVE_RECURSE "${scratch}/mcp-install")
    file(MAKE_DIRECTORY "${_install}")
    file(COPY "${_mcp}" "${cli}" DESTINATION "${_install}")
    set(_stub "${scratch}/vellum-mcp-stub.sh")
    file(WRITE "${_stub}" "#!/bin/sh\necho STUB-REPORT $*\nexit \"$VELLUM_STUB_EXIT\"\n")
    file(CHMOD "${_stub}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
    set(_requests "${scratch}/mcp-requests.jsonl")
    file(WRITE "${_requests}"
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"in-tree\",\"version\":\"1\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"pulp_gpu_doctor\",\"arguments\":{}}}\n")
    foreach(_vellum_exit 0 4 5 1)
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env PULP_VELLUM_CLI=${_stub}
                VELLUM_STUB_EXIT=${_vellum_exit} "${_install}/pulp-mcp"
            INPUT_FILE "${_requests}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        string(REGEX MATCH "[^\n]*\"id\":2[,}][^\n]*" _line "${_out}")
        if(_line STREQUAL "")
            message(FATAL_ERROR "real: pulp_gpu_doctor (vellum ${_vellum_exit}) gave no answer:\n${_out}${_err}")
        endif()
        string(JSON _structured ERROR_VARIABLE _parse_error GET "${_line}" result structuredContent)
        if(_parse_error)
            message(FATAL_ERROR "real: pulp_gpu_doctor (vellum ${_vellum_exit}) answer has no structuredContent: ${_parse_error}\n${_line}")
        endif()
        string(JSON _exit GET "${_structured}" exit_code)
        string(JSON _count LENGTH "${_structured}" evidence probes)
        math(EXPR _last "${_count} - 1")
        set(_compute "")
        foreach(_i RANGE ${_last})
            string(JSON _id GET "${_structured}" evidence probes ${_i} probe_id)
            if(_id STREQUAL "gpu-compute-magnitude")
                string(JSON _compute GET "${_structured}" evidence probes ${_i} verdict)
            endif()
        endforeach()
        if(_compute STREQUAL "fail" OR _vellum_exit EQUAL 5 OR _vellum_exit EQUAL 1)
            set(_expected 1)
        elseif(_compute STREQUAL "pass" AND _vellum_exit EQUAL 0)
            set(_expected 0)
        else()
            set(_expected 2)
        endif()
        if(NOT _exit EQUAL _expected)
            message(FATAL_ERROR "real: pulp_gpu_doctor returned exit ${_exit}, expected ${_expected}, with compute '${_compute}' and vellum diagnose-gpu ${_vellum_exit}:\n${_line}")
        endif()
        string(JSON _report ERROR_VARIABLE _report_error GET "${_structured}" rendering report)
        if(_report_error)
            message(FATAL_ERROR "real: pulp_gpu_doctor (vellum ${_vellum_exit}) returned no rendering report: ${_report_error}\n${_line}")
        endif()
        _expect("${_report}" "STUB-REPORT diagnose-gpu" "Vellum's diagnose-gpu report in structuredContent.rendering")
        string(JSON _rendering_compute GET "${_structured}" rendering compute_verdict)
        if(NOT _rendering_compute STREQUAL _compute)
            message(FATAL_ERROR "real: pulp_gpu_doctor's rendering.compute_verdict '${_rendering_compute}' differs from its evidence's '${_compute}'")
        endif()
    endforeach()
    message(STATUS "real: pulp_gpu_doctor returns the command's exit and Vellum's report in the mode")
endfunction()

# The C++ CLI (pulp-cpp) builds in the mode without Pulp's view or 2D renderer:
# no Vellum library is among its load commands; the renderer probe recipes and
# the live `pulp design` tool exit 2 and say they are unavailable (the renderer
# recipes naming the Vellum issue that tracks them); `pulp design`'s offline
# verbs forward to `vellum design`; the compute and STFT recipes, which need
# only the GPU device layer, run and report a typed result; `pulp doctor gpu`
# runs the compute probe and forwards rendering health to Vellum; and the recipe
# catalog still lists the recipes. A probe that names an unknown recipe is the
# control: it must still be refused as unknown, so the unavailable message is
# not a blanket one.
function(_vellum_in_tree_cli_build build_dir)
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${build_dir}" --target pulp-cli pulp-mcp
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: pulp-cli or pulp-mcp did not build in the mode:\n${_out}${_err}")
    endif()
    set(_cli "${build_dir}/tools/cli/pulp-cpp")
    if(NOT EXISTS "${_cli}")
        message(FATAL_ERROR "real: pulp-cli built but ${_cli} is missing")
    endif()
    if(APPLE)
        execute_process(COMMAND otool -L "${_cli}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _loads ERROR_VARIABLE _err)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "real: otool could not read ${_cli}:\n${_err}")
        endif()
        _vellum_in_tree_load_commands("${_loads}" _loads)
        _expect("${_loads}" "libSystem" "the CLI's load commands (control: libSystem)")
        # otool -L opens with the binary's own path, which names the build tree
        # (CI's is build-vellum-bridge); only the load commands below it count.
        string(REGEX REPLACE "^[^\n]*\n" "" _loads "${_loads}")
        _reject("${_loads}" "[Vv]ellum" "a Vellum library among pulp-cpp's load commands")
    endif()
    set(_scratch "${FIXTURE_DIR}/real-cli")
    file(REMOVE_RECURSE "${_scratch}")
    file(MAKE_DIRECTORY "${_scratch}")
    foreach(_case
            "gpu probe --recipe renderer3d.hardcoded-cube.v1 --artifacts ${_scratch}/gpu|pulp gpu probe: unavailable in this SDK.*vellum/issues/892"
            "gpu probe --recipe threejs.multi-pass.v1 --artifacts ${_scratch}/gpu|pulp gpu probe: unavailable in this SDK.*vellum/issues/892"
            "design|the live design tool is retired.*vellum dev")
        string(REPLACE "|" ";" _fields "${_case}")
        list(GET _fields 0 _args)
        list(GET _fields 1 _needle)
        separate_arguments(_args UNIX_COMMAND "${_args}")
        execute_process(COMMAND "${_cli}" ${_args} WORKING_DIRECTORY "${_scratch}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(NOT _rc EQUAL 2)
            message(FATAL_ERROR "real: 'pulp-cpp ${_args}' exited ${_rc}, expected 2:\n${_out}${_err}")
        endif()
        _expect("${_out}${_err}" "${_needle}" "'pulp-cpp ${_args}' saying it is unavailable")
    endforeach()
    # The compute and STFT recipes run in the mode. Whether this host's adapter
    # passes is not the question (a hosted runner may have none); the result
    # must be the recipe's own typed run, never the unavailable refusal.
    foreach(_recipe gpu-compute.magnitude.v1 gpu-audio.stft.v1)
        execute_process(COMMAND "${_cli}" gpu probe --recipe ${_recipe}
                --artifacts "${_scratch}/gpu-${_recipe}" --json
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        _reject("${_out}${_err}" "unavailable in this SDK|native_probes_unavailable"
            "the ${_recipe} recipe refused in the mode")
        _expect("${_out}" "\"schema\": *\"pulp\.gpu-probe-result\.v1\""
            "a typed ${_recipe} result")
        _expect("${_out}" "\"recipe_id\": *\"${_recipe}\"" "the ${_recipe} result naming its recipe")
        _reject("${_out}" "gpu_compute_not_compiled|gpu_stft_not_compiled"
            "the ${_recipe} recipe built without its kernel")
    endforeach()
    _vellum_in_tree_doctor_gpu("${_cli}" "${_scratch}")
    _vellum_in_tree_mcp_gpu_doctor("${build_dir}" "${_cli}" "${_scratch}")
    _vellum_in_tree_validate_screenshot("${_cli}" "${_scratch}")
    _vellum_in_tree_design_forward("${_cli}" "${_scratch}")
    execute_process(COMMAND "${_cli}" gpu probe --recipe no-such-recipe --artifacts "${_scratch}/gpu"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    _expect("${_out}${_err}" "unknown recipe 'no-such-recipe'" "an unknown recipe still refused as unknown")
    _reject("${_out}${_err}" "unavailable in this SDK" "the unavailable message for an unknown recipe")
    execute_process(COMMAND "${_cli}" gpu recipes list --json
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: 'pulp-cpp gpu recipes list' did not run in the mode:\n${_out}${_err}")
    endif()
    _expect("${_out}" "gpu-compute.magnitude.v1" "the recipe catalog listing its recipes")
    _vellum_in_tree_kit_verify_screenshots("${_cli}" "${build_dir}")
    message(STATUS "real: pulp-cpp builds in the mode with no Vellum library, runs the compute and STFT probe recipes, and its UI and renderer-probe commands say they are unavailable")
endfunction()

# `pulp kit verify --execute-screenshots` cannot render a sized profile in the
# mode, so each screenshot profile fails with a typed capability-unavailable
# issue naming `vellum screenshot --bundle` and the Vellum issue for sized
# capture, and the command exits non-zero. The same verify without the flag is
# the control: it passes, so the refusal belongs to the flag alone.
function(_vellum_in_tree_kit_verify_screenshots cli scratch)
    set(_project "${scratch}/kit-verify-project")
    file(REMOVE_RECURSE "${_project}")
    file(MAKE_DIRECTORY "${_project}")
    file(WRITE "${_project}/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.24)\nproject(KitVerifyInTree)\n")
    set(_kit "${PULP_SOURCE_DIR}/fixtures/packages/basic-ui-kit")
    execute_process(COMMAND "${cli}" kit verify "${_kit}" --project "${_project}" --json
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: control: kit verify without --execute-screenshots failed in the mode (${_rc}):\n${_out}${_err}")
    endif()
    execute_process(COMMAND "${cli}" kit verify "${_kit}"
            --execute-screenshots --json
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err
        WORKING_DIRECTORY "${PULP_SOURCE_DIR}/..")
    if(NOT _rc EQUAL 1)
        message(FATAL_ERROR "real: kit verify --execute-screenshots did not return exit 1 in the mode (${_rc}):\n${_out}${_err}")
    endif()
    _expect("${_out}" "\"ok\":false" "kit verify's top-level failure")
    _expect("${_out}" "\"kind\":\"pulp-screenshot-profile\",\"status\":\"fail\"" "kit verify's screenshot profile failure")
    _expect("${_out}" "\"code\":\"capability-unavailable\"" "kit verify's typed refusal")
    _expect("${_out}" "vellum screenshot --bundle" "kit verify naming vellum screenshot")
    _expect("${_out}" "vellum/issues/946" "kit verify naming the sized-capture issue")
    _reject("${_out}" "missing-screenshot-tool" "kit verify reporting a missing pulp-screenshot")
endfunction()

# A plug-in shaped like a `pulp create` one, with control capabilities, added to
# the same option-on tree through a deferred project include, so no file in the
# source tree changes. It names no editor, so in the mode it gets the generated
# Vellum editor and the view-free Standalone core. Its capability allow-list
# follows the Standalone control composition: a capability only the full one
# serves is refused at configure, and with instance and state read it builds its
# Standalone and its control host, which declare exactly those.
function(_vellum_in_tree_control_plugin build_dir)
    set(_src "${FIXTURE_DIR}/real-control-probe")
    file(REMOVE_RECURSE "${_src}")
    file(WRITE "${_src}/probe.cpp"
        "#include \"${PULP_SOURCE_DIR}/test/fixtures/no_editor_link_floor/no_editor_gain.hpp\"\n"
        "std::unique_ptr<pulp::format::Processor> create_in_tree_control_probe() {\n"
        "    return pulp::test_fixtures::create_no_editor_gain();\n"
        "}\n")
    file(WRITE "${_src}/main.cpp"
        "#include <pulp/format/standalone.hpp>\n"
        "#include <memory>\n"
        "std::unique_ptr<pulp::format::Processor> create_in_tree_control_probe();\n"
        "int main() {\n"
        "    pulp::format::StandaloneApp app(&create_in_tree_control_probe);\n"
        "    return app.run_with_editor(false) ? 0 : 1;\n"
        "}\n")
    # Runs deferred in the top-level directory, so its paths are absolute and the
    # Standalone entry is added to the app target directly.
    file(WRITE "${_src}/probe.cmake"
        "string(REPLACE \",\" \";\" _caps \"\${PULP_IN_TREE_CONTROL_PROBE_CAPABILITIES}\")\n"
        "pulp_add_plugin(InTreeControlProbe FORMATS Standalone\n"
        "    PLUGIN_NAME InTreeControlProbe BUNDLE_ID dev.pulp.in-tree-control-probe\n"
        "    SOURCES \"${_src}/probe.cpp\" PROCESSOR_FACTORY create_in_tree_control_probe\n"
        "    CONTROL_PROFILE developer-local CONTROL_CAPABILITIES \${_caps})\n"
        "target_sources(InTreeControlProbe_Standalone PRIVATE \"${_src}/main.cpp\")\n")
    set(_include "${FIXTURE_DIR}/real-control-probe-include.cmake")
    file(WRITE "${_include}"
        "if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)\n"
        "    cmake_language(DEFER DIRECTORY \"\${CMAKE_SOURCE_DIR}\" CALL include\n"
        "        \"${_src}/probe.cmake\")\n"
        "endif()\n")

    # Refused: UI capture is served by the full composition only. The message
    # names the mode, the issue and the way back.
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}" -B "${build_dir}"
            "-DCMAKE_PROJECT_Pulp_INCLUDE=${_include}"
            "-DPULP_IN_TREE_CONTROL_PROBE_CAPABILITIES=dev.pulp.instance/read@1,dev.pulp.ui/capture@1"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _text "${_out}${_err}")
    if(_rc EQUAL 0)
        message(FATAL_ERROR "real: a plug-in declaring UI capture configured against the contract Standalone composition:\n${_text}")
    endif()
    _expect("${_text}" "pulp_add_plugin\\(InTreeControlProbe\\): 'dev\\.pulp\\.ui/capture@1' needs Pulp's own UI\\..*PULP_UI_FROM_VELLUM_IN_TREE=ON.*pulp/issues/13175\\..*-DPULP_UI_FROM_VELLUM_IN_TREE=OFF"
        "UI capture refused against the contract Standalone composition")

    # Accepted: the set a control-proof plug-in declares (Forge's Instrument
    # proof), with session control and a parameter gesture.
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}" -B "${build_dir}"
            "-DCMAKE_PROJECT_Pulp_INCLUDE=${_include}"
            "-DPULP_IN_TREE_CONTROL_PROBE_CAPABILITIES=dev.pulp.instance/read@1,dev.pulp.session/control@1,dev.pulp.state/read@1,dev.pulp.state/parameter-gesture@1"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: a plug-in declaring session control and a parameter gesture did not configure in the mode:\n${_out}${_err}")
    endif()
    file(STRINGS "${build_dir}/CMakeCache.txt" _manifest_line
        REGEX "^PULP_InTreeControlProbe_INSPECTOR_MANIFEST:")
    string(REGEX REPLACE "^[^=]*=" "" _manifest "${_manifest_line}")
    if(NOT _manifest)
        message(FATAL_ERROR "real: the control probe plug-in has no capability manifest in ${build_dir}")
    endif()
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${build_dir}"
            --target InTreeControlProbe_Standalone InTreeControlProbe_ControlHost
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: the control probe plug-in's Standalone or control host did not build in the mode:\n${_out}${_err}")
    endif()
    file(READ "${_manifest}" _capabilities)
    foreach(_capability instance/read session/control state/read state/parameter-gesture)
        string(REPLACE "." "\\." _escaped "${_capability}")
        _expect("${_capabilities}" "\"dev\\.pulp\\.${_escaped}@1\""
            "${_capability} declared by the control probe plug-in")
    endforeach()
    _reject("${_capabilities}" "dev\\.pulp\\.ui/" "a UI capability declared by the control probe plug-in")
    message(STATUS "real: a pulp create-shaped plug-in builds its Standalone and control host in the mode "
        "with session control and a parameter gesture, and a UI capability of the full Standalone composition is refused")
endfunction()

if(SCENARIO STREQUAL "guards")
    # The installed Vellum targets as GLOBAL imported stand-ins, and the
    # in-tree targets the mapping reaches through Pulp:: aliases.
    set(_vellum "")
    foreach(_target IN ITEMS MirrorCanvas MirrorRender_2d MirrorView_core
            MirrorDesign_import MirrorView_script)
        string(APPEND _vellum "add_library(Vellum::${_target} INTERFACE IMPORTED GLOBAL)\n")
    endforeach()
    set(_in_tree "")
    foreach(_target IN ITEMS pulp-vellum pulp-vellum-audio pulp-editor-bridge pulp-gpu-device)
        string(APPEND _in_tree "add_library(${_target} INTERFACE)\n")
    endforeach()
    set(_define "pulp_vellum_in_tree_define_ui_targets()\n")

    # The UI provider pulp_add_plugin reads (_pulp_ui_provider) is the
    # PULP_UI_PROVIDER mark on pulp::view: "vellum" is what refuses every Pulp
    # view editor keyword, which cmake-ui-provider-editor proves per keyword.
    _fixture(complete
        "${_vellum}${_in_tree}${_define}get_target_property(_owner pulp-gpu-device PULP_GPU_RUNTIME_OWNER)\nmessage(STATUS \"gpu-device owner=\${_owner}\")\nget_target_property(_provider pulp::view PULP_UI_PROVIDER)\nmessage(STATUS \"view provider=\${_provider}\")\n"
        _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "guards: a complete stand-in set did not configure:\n${_text}")
    endif()
    _expect("${_text}" "pulp::canvas -> Vellum::MirrorCanvas" "canvas on Vellum")
    _expect("${_text}" "pulp::render -> Vellum::MirrorRender_2d" "render on Vellum")
    _expect("${_text}" "pulp::design-import -> Vellum::MirrorDesign_import" "design-import on Vellum")
    _expect("${_text}" "pulp::view -> Vellum::MirrorView_core;Vellum::MirrorDesign_import;Vellum::MirrorView_script;Pulp::vellum" "view on Vellum")
    _expect("${_text}" "pulp::view-audio -> Pulp::vellum-audio" "view-audio on the audio package")
    _expect("${_text}" "pulp::view-tooling -> Vellum::MirrorView_core;Pulp::vellum;Pulp::editor-bridge;Vellum::MirrorView_script" "view-tooling on the editor bridge")
    _expect("${_text}" "gpu-device owner=static" "the GPU owner mark on the alias's real target")
    _expect("${_text}" "view provider=vellum" "the Vellum UI provider mark on pulp::view")

    set(_wrong_root "${FIXTURE_DIR}/wrong-root")
    file(REMOVE_RECURSE "${_wrong_root}")
    file(WRITE "${_wrong_root}/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.25)\n"
        "project(pulp_vellum_ui_in_tree_wrong_root LANGUAGES NONE)\n"
        "set(PULP_ROOT_DIR \"/not/pulp\")\n"
        "set(PULP_UI_FROM_VELLUM_IN_TREE ON)\n"
        "include(\"${_module}\")\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_wrong_root}" -B "${_wrong_root}/build"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _text ERROR_VARIABLE _err)
    string(APPEND _text "${_err}")
    if(_rc EQUAL 0)
        message(FATAL_ERROR "guards: accepted an include from outside PULP_ROOT_DIR:\n${_text}")
    endif()
    _expect("${_text}" "must be included from PULP_ROOT_DIR" "the module's include-root assertion")

    _fixture(view-core "${_vellum}${_in_tree}add_library(pulp-view-core INTERFACE)\n${_define}" _rc _text)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "guards: configured with pulp-view-core defined:\n${_text}")
    endif()
    _expect("${_text}" "pulp-view-core is defined in this tree" "the view-core refusal")

    _fixture(own-render
        "${_vellum}${_in_tree}add_library(pulp-render INTERFACE)\nadd_library(pulp::render ALIAS pulp-render)\n${_define}"
        _rc _text)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "guards: configured with pulp::render on Pulp's own renderer:\n${_text}")
    endif()
    _expect("${_text}" "pulp::render resolves to 'pulp-render'" "the lower-case alias refusal")

    # The scan sees a plain (un-namespaced) link to a name the mode leaves out:
    # pulp-render as well as pulp-canvas, but not the Vellum-backed pulp::render.
    set(_raw_probe "add_library(raw_probe INTERFACE)\ntarget_link_libraries(raw_probe INTERFACE")
    _fixture(raw-render "${_vellum}${_in_tree}${_raw_probe} pulp-render)\n${_define}" _rc _text)
    _expect("${_text}" "unported raw_probe -> pulp-render" "the raw pulp-render link in the scan")
    _fixture(raw-canvas "${_vellum}${_in_tree}${_raw_probe} pulp-canvas)\n${_define}" _rc _text)
    _expect("${_text}" "unported raw_probe -> pulp-canvas" "the raw pulp-canvas link in the scan (control)")
    _fixture(named-render "${_vellum}${_in_tree}${_raw_probe} pulp::render)\n${_define}" _rc _text)
    _reject("${_text}" "unported raw_probe" "the Vellum-backed pulp::render flagged")
    # A skipped target outside the name families the pattern covers is still seen.
    _fixture(raw-standalone-native "${_vellum}${_in_tree}${_raw_probe} pulp-standalone-native)\n${_define}" _rc _text)
    _expect("${_text}" "unported raw_probe -> pulp-standalone-native" "a raw link to pulp-standalone-native")
    _fixture(ns-standalone-native "${_vellum}${_in_tree}${_raw_probe} Pulp::standalone-native)\n${_define}" _rc _text)
    _expect("${_text}" "unported raw_probe -> Pulp::standalone-native" "a namespaced link to the same target")

    # With the GPU on, an unported consumer refuses the configure; with none
    # left it configures. GPU off reports the same consumer without refusing.
    set(_gpu_on "set(PULP_ENABLE_GPU ON)\n")
    _fixture(gpu-on-unported "${_gpu_on}${_vellum}${_in_tree}${_raw_probe} pulp-canvas)\n${_define}" _rc _text)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "guards: GPU on configured with an unported consumer:\n${_text}")
    endif()
    _expect("${_text}" "needs PULP_ENABLE_GPU=OFF while consumers still" "the GPU-on refusal")
    _expect("${_text}" "\n +raw_probe -> pulp-canvas\n" "the refusal naming the consumer")
    _fixture(gpu-on-ported "${_gpu_on}${_vellum}${_in_tree}${_raw_probe} pulp::render)\n${_define}" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "guards: GPU on refused with nothing unported:\n${_text}")
    endif()
    _reject("${_text}" "needs PULP_ENABLE_GPU=OFF" "the GPU-on refusal with nothing unported")
    # The same two trees as a subdirectory of another project, which has none of
    # the mode's variables: the scan must still pass one and refuse the other.
    foreach(_case IN ITEMS gpu-on-ported gpu-on-unported)
        set(_parent "${FIXTURE_DIR}/${_case}-parent")
        file(REMOVE_RECURSE "${_parent}")
        file(WRITE "${_parent}/CMakeLists.txt"
            "cmake_minimum_required(VERSION 3.25)\n"
            "project(parent LANGUAGES ${_fixture_languages})\n"
            "add_library(parent_only INTERFACE)\n"
            "target_link_libraries(parent_only INTERFACE m)\n"
            "add_subdirectory(\"${FIXTURE_DIR}/${_case}\" pulp)\n")
        execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_parent}" -B "${_parent}/build"
                -DPULP_ENABLE_GPU=ON  # a cache option in Pulp, so the parent sees it
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(_case STREQUAL "gpu-on-ported" AND NOT _rc EQUAL 0)
            message(FATAL_ERROR "guards: add_subdirectory(Pulp) did not configure:\n${_out}${_err}")
        elseif(_case STREQUAL "gpu-on-unported")
            if(_rc EQUAL 0)
                message(FATAL_ERROR "guards: add_subdirectory(Pulp) configured with an unported consumer")
            endif()
            _expect("${_out}${_err}" "raw_probe -> pulp-canvas" "the refusal in a subdirectory")
            _reject("${_out}${_err}" "parent_only" "a target of the parent project in the refusal")
        endif()
    endforeach()
    _fixture(gpu-off-unported "set(PULP_ENABLE_GPU OFF)\n${_vellum}${_in_tree}${_raw_probe} pulp-canvas)\n${_define}" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "guards: GPU off refused an unported consumer:\n${_text}")
    endif()
    _expect("${_text}" "unported raw_probe -> pulp-canvas" "the GPU-off scan of the same consumer")

    # A target on the unbuilt list leaves `all` and is named in one warning; a
    # target that is not listed stays in `all`.
    set(_unbuilt_probe
        "add_custom_target(listed_probe ALL)\nadd_custom_target(unlisted_probe ALL)\nadd_custom_target(follower_probe ALL)\nadd_dependencies(follower_probe listed_probe)\n"
        "set(PULP_VELLUM_IN_TREE_UNBUILT_TARGETS \"listed_probe|stand-in\")\n")
    set(_read_back
        "function(_read_back)\n"
        "  get_target_property(_l listed_probe EXCLUDE_FROM_ALL)\n"
        "  get_target_property(_u unlisted_probe EXCLUDE_FROM_ALL)\n"
        "  get_target_property(_f follower_probe EXCLUDE_FROM_ALL)\n"
        "  message(STATUS \"exclude listed=\${_l} unlisted=\${_u} follower=\${_f}\")\n"
        "endfunction()\n"
        # The scan defers itself twice (behind test/'s own deferred calls), so
        # the read-back does too.
        "cmake_language(DEFER CALL cmake_language DEFER CALL _read_back)\n")
    string(JOIN "" _unbuilt_probe ${_unbuilt_probe})
    string(JOIN "" _read_back ${_read_back})
    _fixture(unbuilt-out-of-all "${_vellum}${_in_tree}${_unbuilt_probe}${_define}${_read_back}" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "guards: the unbuilt stand-in did not configure:\n${_text}")
    endif()
    _expect("${_text}" "exclude listed=TRUE unlisted=(FALSE|NOTFOUND|_u-NOTFOUND) follower=TRUE" "the listed target and its dependent out of all")
    _expect("${_text}" "CMake Warning at [^\n]*PulpVellumUiInTree.cmake[^\n]*\n *PULP_UI_FROM_VELLUM_IN_TREE: 1 targets stay defined" "the warning naming the unbuilt targets")
    _expect("${_text}" "listed_probe" "the unbuilt target named")

    string(REPLACE "add_library(pulp-editor-bridge INTERFACE)\n" "" _no_bridge "${_in_tree}")
    _fixture(no-bridge "${_vellum}${_no_bridge}${_define}" _rc _text)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "guards: configured without the editor bridge:\n${_text}")
    endif()
    _expect("${_text}" "Pulp::view-tooling is not Vellum-backed" "the view-tooling refusal")

    # A consumer configured before the names are defined, as every core/
    # directory is in the source tree, must still resolve them. The Vellum
    # stand-ins here are directory-scoped, like an ordinary find_package.
    string(REPLACE " INTERFACE IMPORTED GLOBAL)" " INTERFACE IMPORTED)" _vellum_local "${_vellum}")
    set(_fixture_languages C)
    set(_fixture_consumer
        "add_library(consumer STATIC consumer.c)\n"
        "target_link_libraries(consumer PRIVATE pulp::view pulp::view-tooling)\n")
    string(JOIN "" _fixture_consumer ${_fixture_consumer})
    _fixture(early-consumer "${_vellum_local}add_subdirectory(consumer)\n${_in_tree}${_define}" _rc _text)
    set(_fixture_languages NONE)
    set(_fixture_consumer "")
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "guards: a consumer added before the names were defined did not resolve them:\n${_text}")
    endif()

    # The inspector builds against Vellum's view layer in this mode, so a source
    # that names Pulp's own view, canvas or design layer outside the `#else` of
    # `#if PULP_INSPECT_VELLUM_UI` would not compile there, and nothing in the
    # default build would say so. This reads the sources (the build proof is the
    # `real` scenario) and runs on a fixture that must be refused first.
    # Pulp-kept names that stay in namespace pulp::view or pulp::render are not
    # the layer: the script inspector bridge, and the render layer's atlas
    # inventory. control_standalone_host.* is the full Standalone composition,
    # which this mode does not build.
    function(_inspect_spelling_violations text out)
        string(REPLACE ";" "<semicolon>" _text "${text}")
        string(REPLACE "\n" ";" _lines "${_text}")
        set(_in_vellum_branch FALSE)
        set(_in_pulp_branch FALSE)
        set(_bad "")
        foreach(_line IN LISTS _lines)
            if(_line MATCHES "^#[ \t]*if[ \t]+PULP_INSPECT_VELLUM_UI")
                set(_in_vellum_branch TRUE)
                set(_in_pulp_branch FALSE)
                continue()
            elseif(_line MATCHES "^#[ \t]*else" AND _in_vellum_branch)
                set(_in_vellum_branch FALSE)
                set(_in_pulp_branch TRUE)
                continue()
            elseif(_line MATCHES "^#[ \t]*endif" AND (_in_vellum_branch OR _in_pulp_branch))
                set(_in_vellum_branch FALSE)
                set(_in_pulp_branch FALSE)
                continue()
            endif()
            if(_in_pulp_branch)
                continue()
            endif()
            string(REGEX REPLACE "//.*$" "" _code "${_line}")
            if(_code MATCHES "#[ \t]*include[ \t]*[<\"]pulp/(view|canvas|design)/"
                    OR _code MATCHES "#[ \t]*include[ \t]*[<\"]pulp/render/(render_pass|dirty_tracker|gpu_surface)"
                    OR _code MATCHES "pulp::(view|canvas|design)::"
                    OR _code MATCHES "pulp::render::(RenderPassManager|DirtyTracker)"
                    OR _code MATCHES "using[ \t]+namespace[ \t]+pulp::(view|canvas|render|design)")
                set(_kept FALSE)
                foreach(_name IN ITEMS ScriptInspectorBridge script_inspector
                        install_script_inspector_bridge)
                    if(_code MATCHES "${_name}")
                        set(_kept TRUE)
                    endif()
                endforeach()
                if(NOT _kept)
                    list(APPEND _bad "${_line}")
                endif()
            endif()
        endforeach()
        set(${out} "${_bad}" PARENT_SCOPE)
    endfunction()

    set(_good_spelling
        "#include <pulp/inspect/ui_spelling.hpp>\n#if PULP_INSPECT_VELLUM_UI\n#include <vellum/view/view.hpp>\n#else\n#include <pulp/view/view.hpp>\n#endif\nview::View* v();\n")
    set(_bad_spelling
        "#include <pulp/inspect/ui_spelling.hpp>\n#if PULP_INSPECT_VELLUM_UI\n#include <vellum/view/view.hpp>\n#else\n#include <pulp/view/view.hpp>\n#endif\n#include <pulp/view/widgets.hpp>\npulp::view::View* v();\n")
    _inspect_spelling_violations("${_good_spelling}" _control_ok)
    if(_control_ok)
        message(FATAL_ERROR "guards: the spelling check refused a source spelled through both layers: ${_control_ok}")
    endif()
    _inspect_spelling_violations("${_bad_spelling}" _control_bad)
    list(LENGTH _control_bad _control_bad_count)
    if(NOT _control_bad_count EQUAL 2)
        message(FATAL_ERROR "guards: the spelling check missed a Pulp-layer include or name outside the else branch (found ${_control_bad_count} of 2): ${_control_bad}")
    endif()
    file(GLOB_RECURSE _inspect_ui_sources
        "${PULP_SOURCE_DIR}/inspect/src/*.cpp" "${PULP_SOURCE_DIR}/inspect/src/*.hpp"
        "${PULP_SOURCE_DIR}/inspect/include/*.hpp")
    set(_inspect_checked 0)
    foreach(_source IN LISTS _inspect_ui_sources)
        if(_source MATCHES "/control_standalone_host\\.[ch]pp$")
            continue()
        endif()
        file(READ "${_source}" _source_text)
        if(NOT _source_text MATCHES "pulp/(view|canvas|render|design)/|pulp::(view|canvas|render|design)")
            continue()
        endif()
        math(EXPR _inspect_checked "${_inspect_checked} + 1")
        _inspect_spelling_violations("${_source_text}" _violations)
        if(_violations)
            list(JOIN _violations "\n  " _violations_text)
            message(FATAL_ERROR "guards: ${_source} names Pulp's own view, canvas or design layer outside the else branch of #if PULP_INSPECT_VELLUM_UI, so it does not build in the in-tree Vellum mode:\n  ${_violations_text}")
        endif()
    endforeach()
    # A check that scanned nothing is not a pass.
    if(_inspect_checked LESS 10)
        message(FATAL_ERROR "guards: the inspector spelling check read only ${_inspect_checked} sources")
    endif()
    message(STATUS "guards: inspector sources spelled through both layers (${_inspect_checked} read)")

    # The load-command reader the real scenario's pulp-cpp check uses: a binary
    # under a path that names Vellum has no Vellum load command, and one that
    # loads a Vellum dylib does.
    _vellum_in_tree_load_commands(
        "/tmp/vellum-ui-in-tree/real-on/tools/cli/pulp-cpp:\n\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0)\n"
        _loads)
    if(_loads MATCHES "[Vv]ellum" OR NOT _loads MATCHES "libSystem")
        message(FATAL_ERROR "guards: the load-command reader kept the binary's path or lost a load command:\n${_loads}")
    endif()
    _vellum_in_tree_load_commands(
        "/tmp/vellum-ui-in-tree/real-on/tools/cli/pulp-cpp:\n\t@rpath/libvellum-mirror-view-core.dylib (compatibility version 0.0.0)\n"
        _loads)
    if(NOT _loads MATCHES "[Vv]ellum")
        message(FATAL_ERROR "guards: the load-command reader dropped a Vellum load command:\n${_loads}")
    endif()

    message(STATUS "guards: ok")

elseif(SCENARIO STREQUAL "graph-editor")
    set(_legacy_file "${PULP_SOURCE_DIR}/test/cmake/graph_editor_legacy_tests.cmake")
    set(_check "${PULP_SOURCE_DIR}/integrations/pulp-vellum-graph/tests/check_link_edges.cmake")
    # Registers the real legacy-suite file against stand-in test helpers and
    # reports which suites it asked for.
    function(_legacy_fixture name with_legacy_target out_text)
        set(_body "")
        if(with_legacy_target)
            string(APPEND _body "add_library(pulp-view-graph-editor INTERFACE)\nadd_library(pulp::view-graph-editor ALIAS pulp-view-graph-editor)\n")
        endif()
        string(APPEND _body
            "add_library(pulp::view INTERFACE IMPORTED)\n"
            "function(pulp_add_test_group name)\n  cmake_parse_arguments(A \"\" \"\" LIBRARIES \${ARGN})\n  add_library(\${name} INTERFACE)\n  set_property(TARGET \${name} PROPERTY LINK_LIBRARIES \${A_LIBRARIES})\n  message(STATUS \"registered group \${name}\")\nendfunction()\n"
            "function(pulp_add_test_suite name)\n  message(STATUS \"registered suite \${name}\")\nendfunction()\n"
            "function(pulp_tests_retired_in_vellum_mode out)\n  set(\${out} FALSE PARENT_SCOPE)\nendfunction()\n"
            "include(\"${_legacy_file}\")\n")
        _fixture(${name} "${_body}" _rc _text)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "graph-editor: fixture ${name} did not configure:\n${_text}")
        endif()
        set(${out_text} "${_text}" PARENT_SCOPE)
    endfunction()
    _legacy_fixture(legacy-present TRUE _text)
    _expect("${_text}" "registered suite pulp-test-graph-editor-view" "the legacy suite with its target (control)")
    _expect("${_text}" "registered suite pulp-test-graph-editor-open" "the legacy open suite with its target (control)")
    _legacy_fixture(legacy-absent FALSE _text)
    _reject("${_text}" "registered (group|suite)" "a legacy graph-editor suite without its target")

    # The closure of pulp::vellum-graph as the package's own test walks it.
    function(_graph_fixture name extra out_text)
        set(_dir "${FIXTURE_DIR}/${name}")
        file(REMOVE_RECURSE "${_dir}")
        file(WRITE "${_dir}/CMakeLists.txt"
            "cmake_minimum_required(VERSION 3.25)\nproject(g LANGUAGES NONE)\n"
            "add_library(pulp::host INTERFACE IMPORTED)\n"
            "add_library(Vellum::MirrorView_core INTERFACE IMPORTED)\n"
            "add_library(pulp-vellum-graph INTERFACE)\n"
            "add_library(pulp::vellum-graph ALIAS pulp-vellum-graph)\n"
            "${extra}"
            "target_link_libraries(pulp-vellum-graph INTERFACE pulp::host Vellum::MirrorView_core)\n"
            "get_target_property(_links pulp-vellum-graph INTERFACE_LINK_LIBRARIES)\n"
            "string(REPLACE \";\" \"\\n\" _text \"pulp::vellum-graph;\${_links}\")\n"
            "file(WRITE \"\${CMAKE_BINARY_DIR}/closure.txt\" \"\${_text}\\n\")\n")
        execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_dir}" -B "${_dir}/build"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _o ERROR_VARIABLE _e)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "graph-editor: closure fixture ${name} failed:\n${_o}${_e}")
        endif()
        execute_process(COMMAND "${CMAKE_COMMAND}" -DCLOSURE_FILE=${_dir}/build/closure.txt -P "${_check}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _o ERROR_VARIABLE _e)
        set(${out_text} "${_o}${_e}" PARENT_SCOPE)
        set(_graph_rc ${_rc} PARENT_SCOPE)
    endfunction()
    _graph_fixture(graph-clean "" _text)
    if(NOT _graph_rc EQUAL 0)
        message(FATAL_ERROR "graph-editor: pulp::vellum-graph's closure was refused:\n${_text}")
    endif()
    _graph_fixture(graph-legacy
        "add_library(pulp::view-graph-editor INTERFACE IMPORTED)\ntarget_link_libraries(pulp-vellum-graph INTERFACE pulp::view-graph-editor)\n"
        _text)
    if(_graph_rc EQUAL 0)
        message(FATAL_ERROR "graph-editor: a closure reaching pulp::view-graph-editor was accepted")
    endif()
    _expect("${_text}" "the graph editor reaches pulp::view-graph-editor" "the legacy-target refusal")

    # The mode needs the package: the refusal sits in the top-level option block.
    file(READ "${PULP_SOURCE_DIR}/CMakeLists.txt" _root)
    _expect("${_root}" "NOT PULP_ENABLE_PULP_VELLUM_GRAPH\\)[ \n]+message\\(FATAL_ERROR[ \n]+\"PULP_UI_FROM_VELLUM_IN_TREE needs PULP_ENABLE_PULP_VELLUM_GRAPH=ON" "the graph package requirement")
    # The inspector overlay needs the components package; an OFF is refused by name.
    _expect("${_root}" "NOT PULP_ENABLE_PULP_VELLUM_COMPONENTS\\)[ \n]+message\\(FATAL_ERROR[ \n]+\"PULP_UI_FROM_VELLUM_IN_TREE with the GPU on needs \"[ \n]+\"PULP_ENABLE_PULP_VELLUM_COMPONENTS=ON" "the components package requirement")
    message(STATUS "graph-editor: ok")

elseif(SCENARIO STREQUAL "sdk-provenance")
    include("${_module}")
    include("${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumSdkProvenance.cmake")
    find_program(_python NAMES python3 python REQUIRED)
    set(_root "${FIXTURE_DIR}/sdk-provenance")
    file(REMOVE_RECURSE "${_root}")

    # A small Vellum release archive: an sdk/ tree (a dylib, a symlink to it, a
    # header, the CMake package and the notice) plus the CLI and tooling beside
    # it, which the install carries too.
    set(_src "${_root}/archive-src")
    file(WRITE "${_src}/sdk/lib/cmake/Vellum/VellumConfig.cmake" "set(Vellum_FOUND TRUE)\n")
    file(WRITE "${_src}/sdk/lib/libvellum-core.1.dylib" "vellum core\n")
    file(CREATE_LINK "libvellum-core.1.dylib" "${_src}/sdk/lib/libvellum-core.dylib" SYMBOLIC)
    file(WRITE "${_src}/sdk/include/vellum/core.hpp" "#pragma once\n")
    file(WRITE "${_src}/sdk/share/doc/Vellum/NOTICE.md" "Vellum notice\n")
    file(WRITE "${_src}/node/LICENSE" "node licence\n")
    file(WRITE "${_src}/vellum_cli.py" "print('vellum')\n")
    file(CHMOD "${_src}/vellum_cli.py" FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
        GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    set(_archive "${_root}/vellum-sdk-0.9.1-darwin-arm64.tar.gz")
    # Python's tarfile, because `cmake -E tar` on macOS adds AppleDouble ._
    # entries for extended attributes, which no Vellum release carries.
    execute_process(COMMAND "${_python}" -I -c
            "import sys, tarfile\nwith tarfile.open(sys.argv[1], 'w:gz') as t:\n    t.add('sdk')\n    t.add('node')\n    t.add('vellum_cli.py')"
            "${_archive}"
        WORKING_DIRECTORY "${_src}" RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "sdk-provenance: could not build the stand-in archive")
    endif()
    file(SHA256 "${_archive}" _archive_digest)
    # The sha256 of the manifest a staging of the archive writes, which pulp.lock anchors.
    execute_process(COMMAND "${_python}" -I -c
            "import sys; sys.path.insert(0, sys.argv[1]); import bundle_vellum_sdk as b; from pathlib import Path; print(b.archive_manifest_digest(Path(sys.argv[2]), sys.argv[3]))"
            "${PULP_SOURCE_DIR}/tools/scripts" "${_archive}" "${_archive_digest}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _manifest_digest OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _rc EQUAL 0 OR NOT _manifest_digest MATCHES "^[0-9a-f]+$")
        message(FATAL_ERROR "sdk-provenance: could not compute the archive's manifest digest")
    endif()
    function(_provenance_lock path digest manifest)
        set(_anchor "")
        if(manifest)
            set(_anchor "\"manifest_digest\": \"${manifest}\", ")
        endif()
        file(WRITE "${path}" "{\"schema\": \"pulp.lock.v2\", \"vellum\": {\"tag\": \"v0.9.1\", \"sdk\": {\"darwin-arm64\": {"
            "\"digest\": \"${digest}\", ${_anchor}\"url\": \"https://example.invalid/vellum.tar.gz\"}}}}\n")
    endfunction()
    _provenance_lock("${_root}/pulp.lock" "${_archive_digest}" "${_manifest_digest}")
    _provenance_lock("${_root}/other.lock" "1111111111111111111111111111111111111111111111111111111111111111" "${_manifest_digest}")
    _provenance_lock("${_root}/unanchored.lock" "${_archive_digest}" "")
    file(MAKE_DIRECTORY "${_root}/integrations")

    # Staged by the real stager, as a release would be.
    execute_process(COMMAND "${_python}" -I "${PULP_SOURCE_DIR}/tools/scripts/bundle_vellum_sdk.py"
            --lock "${_root}/pulp.lock" --prefix "${_root}/staged" --platform darwin-arm64
            --archive "${_archive}" --integrations "${_root}/integrations"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "sdk-provenance: bundle_vellum_sdk.py did not stage the archive:\n${_out}${_err}")
    endif()
    set(_staged "${_root}/staged/share/pulp/vellum-sdk/0.9.1/sdk")

    # Copies a Vellum SDK the way the install does (its sdk/ tree, then
    # PulpVellumSdkInstallArchive.cmake for the rest of a staged archive), and
    # returns the installed share/pulp/vellum-sdk/<version> root.
    function(_provenance_copy from name out)
        set(_dest "${_root}/installs/${name}/0.9.1")
        file(REMOVE_RECURSE "${_root}/installs/${name}")
        file(MAKE_DIRECTORY "${_dest}")
        file(COPY "${from}/" DESTINATION "${_dest}/sdk")
        set(PULP_VELLUM_SDK_ROOT "${from}")
        set(PULP_VELLUM_SDK_DEST "${_dest}")
        include("${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumSdkInstallArchive.cmake")
        set(${out} "${_dest}" PARENT_SCOPE)
    endfunction()
    # <case> <source root> <copy> <lock> <source> <verified> [reason pattern]
    function(_provenance_expect case source copy lock want_source want_verified)
        pulp_vellum_sdk_provenance("${source}" "${copy}" "0.9.1" "${lock}" darwin-arm64 _json)
        string(JSON _got GET "${_json}" source)
        string(JSON _verified GET "${_json}" verified)
        if(NOT _got STREQUAL want_source OR NOT _verified STREQUAL want_verified)
            message(FATAL_ERROR "sdk-provenance: ${case}: expected ${want_source}/${want_verified}, got:\n${_json}")
        endif()
        if(want_source STREQUAL "local")
            string(JSON _reason GET "${_json}" reason)
            if(ARGN AND NOT _reason MATCHES "${ARGN}")
                message(FATAL_ERROR "sdk-provenance: ${case}: reason '${_reason}' does not match '${ARGN}'")
            endif()
        else()
            string(JSON _digest GET "${_json}" archive_sha256)
            if(NOT _digest STREQUAL _archive_digest)
                message(FATAL_ERROR "sdk-provenance: ${case}: records ${_digest}, not the staged ${_archive_digest}")
            endif()
        endif()
        message(STATUS "sdk-provenance: ${case} -> ${_got} (verified ${_verified})")
    endfunction()

    _provenance_copy("${_staged}" pinned _copy)
    foreach(_carried vellum_cli.py node/LICENSE sdk/lib/libvellum-core.1.dylib)
        if(NOT EXISTS "${_copy}/${_carried}")
            message(FATAL_ERROR "sdk-provenance: the install did not carry the staged archive's ${_carried}")
        endif()
    endforeach()
    _provenance_expect("the pinned release, copied whole" "${_staged}" "${_copy}" "${_root}/pulp.lock" pinned-release ON)
    pulp_vellum_sdk_provenance("${_staged}" "${_copy}" "0.9.1" "${_root}/pulp.lock" darwin-arm64 _json)
    string(JSON _recorded_manifest GET "${_json}" manifest_sha256)
    if(NOT _recorded_manifest STREQUAL _manifest_digest)
        message(FATAL_ERROR "sdk-provenance: the record names manifest ${_recorded_manifest}, not the anchored ${_manifest_digest}")
    endif()
    # The same steps as an install runs them: from a script that sets no
    # policies, as a generated cmake_install.cmake does. This file sets them, so
    # the calls above cannot see a step that needs one on CMake 3.
    set(_plain "${_root}/installs/plain/0.9.1")
    file(REMOVE_RECURSE "${_plain}")
    file(COPY "${_staged}/" DESTINATION "${_plain}/sdk")
    set(_steps "${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumSdkInstall")
    file(WRITE "${_root}/plain-install.cmake"
        "set(PULP_VELLUM_SDK_ROOT \"${_staged}\")\n"
        "set(PULP_VELLUM_SDK_VERSION 0.9.1)\n"
        "set(PULP_VELLUM_SDK_DEST \"${_plain}\")\n"
        "set(PULP_VELLUM_LOCK_PLATFORM darwin-arm64)\n"
        "set(PULP_VELLUM_LOCK_FILE \"${_root}/pulp.lock\")\n"
        "include(\"${_steps}Check.cmake\")\n"
        "include(\"${_steps}Archive.cmake\")\n"
        "include(\"${_steps}Record.cmake\")\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -P "${_root}/plain-install.cmake"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "sdk-provenance: the install steps failed without policies set:\n${_out}${_err}")
    endif()
    file(READ "${_plain}/pulp-vellum-provenance.json" _json)
    string(JSON _got GET "${_json}" source)
    if(NOT _got STREQUAL "pinned-release")
        message(FATAL_ERROR "sdk-provenance: the install steps recorded ${_got}:\n${_json}")
    endif()
    message(STATUS "sdk-provenance: the install steps run without policies set")
    _provenance_expect("a lock without the manifest anchor" "${_staged}" "${_copy}" "${_root}/unanchored.lock" local OFF "no vellum.sdk_manifest_digest")
    # The forgery the anchor closes: a staging whose file and manifest line were
    # changed together, so the copy matches the manifest beside it exactly.
    set(_forged "${_root}/forged-with-manifest/0.9.1")
    file(COPY "${_staged}" DESTINATION "${_forged}")
    file(COPY "${_staged}/../pulp-sdk-digest.txt" "${_staged}/../pulp-sdk-manifest.txt" DESTINATION "${_forged}")
    file(COPY "${_staged}/../vellum_cli.py" "${_staged}/../node" DESTINATION "${_forged}")
    file(SHA256 "${_staged}/lib/libvellum-core.1.dylib" _honest)
    file(WRITE "${_forged}/sdk/lib/libvellum-core.1.dylib" "forged core\n")
    file(SHA256 "${_forged}/sdk/lib/libvellum-core.1.dylib" _forged_digest)
    file(READ "${_forged}/pulp-sdk-manifest.txt" _forged_manifest)
    string(REPLACE "${_honest}" "${_forged_digest}" _forged_manifest "${_forged_manifest}")
    file(WRITE "${_forged}/pulp-sdk-manifest.txt" "${_forged_manifest}")
    _provenance_copy("${_forged}/sdk" forged-with-manifest _forged_copy)
    _provenance_expect("a staging forged together with its manifest" "${_forged}/sdk" "${_forged_copy}" "${_root}/pulp.lock" local OFF "not pulp.lock's vellum.sdk_manifest_digest")
    # Paths in a manifest never reach outside the installed tree, and a pinned
    # manifest's anchor is checked before any of its paths is opened.
    file(WRITE "${_root}/outside.txt" "outside\n")
    file(SHA256 "${_root}/outside.txt" _outside_digest)
    foreach(_escape "../outside.txt" "/etc/hosts" "sdk/../../outside.txt")
        set(_escaping "${_root}/escaping/0.9.1")
        file(REMOVE_RECURSE "${_root}/escaping")
        file(COPY "${_staged}" DESTINATION "${_escaping}")
        file(COPY "${_staged}/../pulp-sdk-digest.txt" "${_staged}/../pulp-sdk-manifest.txt" DESTINATION "${_escaping}")
        file(APPEND "${_escaping}/pulp-sdk-manifest.txt" "file\t${_outside_digest}\t${_escape}\n")
        _provenance_expect("a manifest naming ${_escape} (release)" "${_escaping}/sdk" "${_copy}" "${_root}/other.lock" local OFF "outside the tree")
        _provenance_expect("a manifest naming ${_escape} (pinned)" "${_escaping}/sdk" "${_copy}" "${_root}/pulp.lock" local OFF "not pulp.lock's vellum.sdk_manifest_digest")
    endforeach()
    # A directory on the way that is a symlink out of the tree.
    _provenance_copy("${_staged}" linked-parent _linked_copy)
    file(MAKE_DIRECTORY "${_root}/elsewhere")
    file(WRITE "${_root}/elsewhere/core.hpp" "#pragma once\n")
    file(REMOVE_RECURSE "${_linked_copy}/sdk/include/vellum")
    file(CREATE_LINK "${_root}/elsewhere" "${_linked_copy}/sdk/include/vellum" SYMBOLIC)
    # Windows refuses the same copy one check later, because the link itself is
    # not an entry of the release.
    set(_linked_reason "resolves outside the installed tree")
    if(CMAKE_HOST_WIN32)
        set(_linked_reason "sdk/include/vellum is not part of the staged release")
    endif()
    _provenance_expect("a symlinked parent directory" "${_staged}" "${_linked_copy}" "${_root}/other.lock" local OFF "${_linked_reason}")
    _provenance_expect("a staged release that is not the pin" "${_staged}" "${_copy}" "${_root}/other.lock" release ON)

    # Windows files have no such permission bits, so the policy and its cases
    # apply to the other systems only.
    if(NOT CMAKE_HOST_WIN32)
    # Modes: the manifest records none, so the copy's permissions are checked
    # against a policy.
    # Each forbidden bit on its own, on an entry whose owner-execute bit
    # matches the staging, so only the policy can refuse it. vellum_cli.py is
    # executable in the staging; core.hpp is not; sdk/include is a directory.
    # <case>|<path>|<mode bits>
    foreach(_bit_case
            "group write on a file|sdk/include/vellum/core.hpp|OWNER_READ OWNER_WRITE GROUP_READ GROUP_WRITE WORLD_READ"
            "other write on a file|sdk/include/vellum/core.hpp|OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ WORLD_WRITE"
            "setuid alone|vellum_cli.py|OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE SETUID"
            "setgid alone|vellum_cli.py|OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE SETGID"
            "sticky alone on a directory|sdk/include|1755"
            "group write on a directory|sdk/include|OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_WRITE GROUP_EXECUTE WORLD_READ WORLD_EXECUTE")
        string(REPLACE "|" ";" _f "${_bit_case}")
        list(GET _f 0 _what)
        list(GET _f 1 _path)
        list(GET _f 2 _bits)
        separate_arguments(_bits)
        string(MAKE_C_IDENTIFIER "${_what}" _name)
        _provenance_copy("${_staged}" "${_name}" _copy)
        if(_bits MATCHES "^[0-7]+$")
            # file(CHMOD) has no sticky-bit specifier.
            execute_process(COMMAND chmod ${_bits} "${_copy}/${_path}" RESULT_VARIABLE _chmod_rc)
            if(NOT _chmod_rc EQUAL 0)
                message(FATAL_ERROR "sdk-provenance: chmod ${_bits} ${_path} failed")
            endif()
        elseif(IS_DIRECTORY "${_copy}/${_path}")
            file(CHMOD "${_copy}/${_path}" DIRECTORY_PERMISSIONS ${_bits})
        else()
            file(CHMOD "${_copy}/${_path}" FILE_PERMISSIONS ${_bits})
        endif()
        _provenance_expect("${_what}" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "${_path} has a mode")
    endforeach()
    # A reason naming a path with a backslash and a quote is still one JSON
    # string that reports that path.
    _provenance_copy("${_staged}" odd-name _copy)
    set(_odd "sdk/odd\\na\"me")
    # mkdir(1): CMake's own file commands turn a backslash into a separator.
    execute_process(COMMAND mkdir -m 0775 "${_copy}/${_odd}" RESULT_VARIABLE _mkdir_rc)
    if(NOT _mkdir_rc EQUAL 0)
        message(FATAL_ERROR "sdk-provenance: could not create '${_odd}'")
    endif()
    pulp_vellum_sdk_provenance("${_staged}" "${_copy}" "0.9.1" "${_root}/pulp.lock" darwin-arm64 _json)
    string(JSON _odd_reason ERROR_VARIABLE _odd_error GET "${_json}" reason)
    if(_odd_error OR NOT _odd_reason MATCHES "^sdk/odd\\\\na\"me has a mode")
        message(FATAL_ERROR "sdk-provenance: a reason naming '${_odd}' is not that path in valid JSON (${_odd_error}):\n${_json}")
    endif()
    message(STATUS "sdk-provenance: a reason naming an odd path stays valid JSON")
    # Unbalanced square brackets and semicolons in directory names must not
    # merge or split the permission records: a group-writable file is still
    # found, by its own path, with those names around it.
    _provenance_copy("${_staged}" bracket-names _copy)
    foreach(_odd_dir "[open" "close]" "mid[dle" "semi;colon" "a]b[c" "z[")
        execute_process(COMMAND mkdir -m 0755 "${_copy}/sdk/${_odd_dir}" RESULT_VARIABLE _mkdir_rc)
        if(NOT _mkdir_rc EQUAL 0)
            message(FATAL_ERROR "sdk-provenance: could not create '${_odd_dir}'")
        endif()
        file(WRITE "${_copy}/sdk/${_odd_dir}/f.txt" "x\n")
        file(CHMOD "${_copy}/sdk/${_odd_dir}/f.txt" FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
    endforeach()
    _provenance_expect("odd directory names around an honest copy" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "is not part of the staged release")
    file(REMOVE_RECURSE "${_copy}/sdk/[open" "${_copy}/sdk/close]" "${_copy}/sdk/mid[dle" "${_copy}/sdk/semi;colon" "${_copy}/sdk/a]b[c" "${_copy}/sdk/z[")
    foreach(_odd_dir "[open" "close]" "a]b[c" "z[")
        execute_process(COMMAND mkdir -m 0755 "${_copy}/sdk/${_odd_dir}" RESULT_VARIABLE _mkdir_rc)
    endforeach()
    file(CHMOD "${_copy}/sdk/include/vellum/core.hpp" FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ GROUP_WRITE WORLD_READ)
    # The empty bracket directories are extra entries of their own, so the
    # manifest check refuses first; judge the permission scan directly.
    _pulp_vellum_sdk_mode_mismatch("${_copy}" _bracket_reason)
    if(NOT _bracket_reason MATCHES "core.hpp has a mode")
        message(FATAL_ERROR "sdk-provenance: a group-writable file among bracket-named directories was not found (reason '${_bracket_reason}')")
    endif()
    message(STATUS "sdk-provenance: bracket-named directories do not hide a later entry's mode")
    endif() # NOT CMAKE_HOST_WIN32
    # Every control character in a reason's path stays valid JSON.
    set(_ctl "")
    foreach(_code RANGE 1 31)
        if(NOT _code EQUAL 10)
            string(ASCII ${_code} _c)
            string(APPEND _ctl "${_c}")
        endif()
    endforeach()
    _pulp_vellum_json_string("bad${_ctl}end" _ctl_json)
    string(JSON _ctl_back ERROR_VARIABLE _ctl_error GET "{\"k\": ${_ctl_json}}" k)
    if(_ctl_error OR NOT _ctl_back STREQUAL "bad${_ctl}end")
        message(FATAL_ERROR "sdk-provenance: control characters did not round-trip through JSON (${_ctl_error})")
    endif()
    message(STATUS "sdk-provenance: every control character round-trips through JSON")
    if(NOT CMAKE_HOST_WIN32)
    _provenance_copy("${_staged}" exec-header _copy)
    file(CHMOD "${_copy}/sdk/include/vellum/core.hpp" FILE_PERMISSIONS OWNER_READ OWNER_WRITE
        OWNER_EXECUTE GROUP_READ WORLD_READ)
    # The owner-execute bit of every file is the one the anchored manifest
    # records, so it is authenticated at install: a header that gained it and a
    # tool that lost it are both refused, and the honest copy above stays the
    # pinned release.
    _provenance_expect("a header made executable" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "core.hpp is not executable in the staged release")
    _provenance_copy("${_staged}" lost-exec _copy)
    file(CHMOD "${_copy}/vellum_cli.py" FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
    _provenance_expect("a tool that lost its x bit" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "vellum_cli.py is executable in the staged release but its owner-execute bit is missing")

    # The copy's own root is made by the install with the installing user's
    # umask; it is not part of the release, so a group-writable root is fine.
    _provenance_copy("${_staged}" loose-root _copy)
    file(CHMOD "${_copy}" DIRECTORY_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
        GROUP_READ GROUP_WRITE GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    _provenance_expect("a group-writable install root" "${_staged}" "${_copy}" "${_root}/pulp.lock" pinned-release ON)

    # A real `cmake --install` under a group-writable umask, with the install
    # rule's own arguments: directories are created 0755, so the honest copy
    # stays the pinned release.
    set(_dir_perms OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    file(READ "${PULP_SOURCE_DIR}/tools/cmake/PulpInstallRules.cmake" _rules)
    file(READ "${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumSdkInstallArchive.cmake" _archive_rules)
    list(JOIN _dir_perms " " _dir_perms_text)
    if(NOT _rules MATCHES "install\\(DIRECTORY \"\\$\\{_pulp_vellum_sdk_root\\}/\"[^)]*DIRECTORY_PERMISSIONS ${_dir_perms_text}\\)"
       OR NOT _archive_rules MATCHES "USE_SOURCE_PERMISSIONS DIRECTORY_PERMISSIONS ${_dir_perms_text}\\)")
        message(FATAL_ERROR "sdk-provenance: the Vellum SDK install rules no longer pin DIRECTORY_PERMISSIONS to ${_dir_perms_text}")
    endif()
    set(_umask_proj "${_root}/umask-install")
    file(REMOVE_RECURSE "${_umask_proj}")
    file(WRITE "${_umask_proj}/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.24)\nproject(umask_install NONE)\n"
        "install(DIRECTORY \"${_staged}/\" DESTINATION v/0.9.1/sdk USE_SOURCE_PERMISSIONS DIRECTORY_PERMISSIONS ${_dir_perms_text})\n"
        "install(CODE \"set(PULP_VELLUM_SDK_ROOT [[${_staged}]])\nset(PULP_VELLUM_SDK_DEST \\\"\\\${CMAKE_INSTALL_PREFIX}/v/0.9.1\\\")\")\n"
        "install(SCRIPT \"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumSdkInstallArchive.cmake\")\n")
    execute_process(COMMAND sh -c "umask 002 && \"$1\" -S \"$2\" -B \"$2/build\" >/dev/null && \"$1\" --install \"$2/build\" --prefix \"$2/prefix\" >/dev/null"
            sh "${CMAKE_COMMAND}" "${_umask_proj}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "sdk-provenance: the umask 002 install failed:\n${_out}${_err}")
    endif()
    _provenance_expect("an install under umask 002" "${_staged}" "${_umask_proj}/prefix/v/0.9.1" "${_root}/pulp.lock" pinned-release ON)
    endif() # NOT CMAKE_HOST_WIN32

    _provenance_copy("${_staged}" dylib _copy)
    file(APPEND "${_copy}/sdk/lib/libvellum-core.1.dylib" "patched\n")
    _provenance_expect("a modified dylib" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "libvellum-core.1.dylib differs")
    _provenance_copy("${_staged}" header _copy)
    file(APPEND "${_copy}/sdk/include/vellum/core.hpp" "#error tampered\n")
    _provenance_expect("a modified header" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "core.hpp differs")
    _provenance_copy("${_staged}" added _copy)
    file(WRITE "${_copy}/sdk/lib/libvellum-extra.dylib" "added\n")
    _provenance_expect("an added file" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "not part of the staged release")
    _provenance_copy("${_staged}" relinked _copy)
    file(REMOVE "${_copy}/sdk/lib/libvellum-core.dylib")
    file(CREATE_LINK "../include/vellum/core.hpp" "${_copy}/sdk/lib/libvellum-core.dylib" SYMBOLIC)
    _provenance_expect("a retargeted symlink" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "links to")
    _provenance_copy("${_staged}" cli _copy)
    file(APPEND "${_copy}/vellum_cli.py" "import os\n")
    _provenance_expect("a modified Vellum CLI" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "vellum_cli.py differs")
    _provenance_copy("${_staged}" nocli _copy)
    file(REMOVE "${_copy}/vellum_cli.py")
    _provenance_expect("a missing Vellum CLI" "${_staged}" "${_copy}" "${_root}/pulp.lock" local OFF "vellum_cli.py is missing")
    # A staging from before the whole-archive manifest (v1 covered only sdk/).
    set(_older "${_root}/older/0.9.1")
    file(COPY "${_staged}" DESTINATION "${_older}")
    file(WRITE "${_older}/pulp-sdk-digest.txt" "${_archive_digest}\n")
    file(WRITE "${_older}/pulp-sdk-manifest.txt" "pulp.vellum-sdk-manifest.v1\t${_archive_digest}\n")
    _provenance_copy("${_older}/sdk" older _copy)
    _provenance_expect("an sdk-only manifest" "${_older}/sdk" "${_copy}" "${_root}/pulp.lock" local OFF "predates")

    # Forged stagings: a marker with the lock's digest but no manifest, and
    # markers that are not digests.
    foreach(_forged "forged|${_archive_digest}|no pulp-sdk-manifest|ON"
            "empty||not a sha256 digest|OFF" "garbage|not a digest at all|not a sha256 digest|OFF"
            "short|abc123|not a sha256 digest|OFF"
            "uppercase|16CCADC10CB464A573E518DE7406571DA9B46E5CEA731DC1C8F3899DD0D47B0A|not a sha256 digest|OFF")
        string(REPLACE "|" ";" _f "${_forged}")
        list(GET _f 0 _name)
        list(GET _f 1 _marker)
        list(GET _f 2 _why)
        set(_fake "${_root}/${_name}/0.9.1")
        file(COPY "${_src}/sdk" DESTINATION "${_fake}")
        file(WRITE "${_fake}/pulp-sdk-digest.txt" "${_marker}\n")
        _provenance_copy("${_fake}/sdk" "${_name}" _copy)
        _provenance_expect("marker ${_name}" "${_fake}/sdk" "${_copy}" "${_root}/pulp.lock" local OFF "${_why}")
    endforeach()
    # A manifest that describes another archive than the marker names.
    set(_mixed "${_root}/mixed/0.9.1")
    file(COPY "${_staged}" DESTINATION "${_mixed}")
    file(WRITE "${_mixed}/pulp-sdk-digest.txt" "1111111111111111111111111111111111111111111111111111111111111111\n")
    file(COPY "${_root}/staged/share/pulp/vellum-sdk/0.9.1/pulp-sdk-manifest.txt" DESTINATION "${_mixed}")
    _provenance_copy("${_mixed}/sdk" mixed _copy)
    _provenance_expect("a marker the manifest does not describe" "${_mixed}/sdk" "${_copy}" "${_root}/pulp.lock" local OFF "does not describe")
    _provenance_copy("${_src}/sdk" unstaged _copy)
    _provenance_expect("an unstaged Vellum_DIR" "${_src}/sdk" "${_copy}" "${_root}/pulp.lock" local OFF "not staged")

    # The install copies only a root that is a Vellum SDK and nothing else.
    pulp_vellum_sdk_dedicated_root("${_staged}" _why)
    if(_why)
        message(FATAL_ERROR "sdk-provenance: the staged Vellum SDK was refused as a shared root: ${_why}")
    endif()
    set(_shared "${_root}/shared-prefix")
    file(COPY "${_src}/sdk/" DESTINATION "${_shared}")
    file(WRITE "${_shared}/lib/cmake/Foo/FooConfig.cmake" "\n")
    pulp_vellum_sdk_dedicated_root("${_shared}" _why)
    if(NOT _why MATCHES "lib/cmake/Foo")
        message(FATAL_ERROR "sdk-provenance: a prefix that also holds Foo was not refused (${_why})")
    endif()
    file(REMOVE_RECURSE "${_shared}/lib/cmake/Foo")
    file(WRITE "${_shared}/lib/libfoo.dylib" "\n")
    pulp_vellum_sdk_dedicated_root("${_shared}" _why)
    if(NOT _why MATCHES "lib/libfoo.dylib")
        message(FATAL_ERROR "sdk-provenance: a prefix that also holds libfoo was not refused (${_why})")
    endif()
    # A Windows Vellum SDK keeps Skia's text data beside its executables. Any
    # other file there is still foreign.
    file(REMOVE "${_shared}/lib/libfoo.dylib")
    file(WRITE "${_shared}/bin/icudtl.dat" "\n")
    pulp_vellum_sdk_dedicated_root("${_shared}" _why)
    if(_why)
        message(FATAL_ERROR "sdk-provenance: a Vellum SDK with bin/icudtl.dat was refused: ${_why}")
    endif()
    file(WRITE "${_shared}/bin/foo.dat" "\n")
    pulp_vellum_sdk_dedicated_root("${_shared}" _why)
    if(NOT _why MATCHES "bin/foo.dat")
        message(FATAL_ERROR "sdk-provenance: a prefix that also holds bin/foo.dat was not refused (${_why})")
    endif()
    message(STATUS "sdk-provenance: a shared prefix is refused, the staged SDK is not")

    # The `|`-separated lists the install and the smoke read: a semicolon in a
    # reason splits an entry, and the fragment after it has no `|`.
    foreach(_list PULP_VELLUM_IN_TREE_SKIPPED_UI_DIRS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS
            PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS PULP_VELLUM_IN_TREE_SDK_ORPHAN_HEADERS)
        if(NOT ${_list})
            message(FATAL_ERROR "sdk-provenance: ${_list} is empty or was not read")
        endif()
        foreach(_entry IN LISTS ${_list})
            if(NOT _entry MATCHES "^[^|]+\\|.+")
                message(FATAL_ERROR "sdk-provenance: ${_list} has a malformed entry '${_entry}' (a semicolon in a reason?)")
            endif()
        endforeach()
    endforeach()
    message(STATUS "sdk-provenance: ok")

elseif(SCENARIO STREQUAL "install-rules")
    # A static read of the install rules: every install of a path under a
    # directory the mode leaves out must sit inside if(NOT
    # PULP_UI_FROM_VELLUM_IN_TREE ...), and the target and header drops must be
    # wired in. Without this the mode would still ship Pulp's own view headers
    # and window-host sources, which every installed-SDK plug-in compiles.
    include("${_module}")
    set(_skipped "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_SKIPPED_UI_DIRS)
        string(REGEX REPLACE "\\|.*" "" _dir "${_entry}")
        list(APPEND _skipped "${_dir}")
    endforeach()
    set(_rules_file "${PULP_SOURCE_DIR}/tools/cmake/PulpInstallRules.cmake")
    if(DEFINED INSTALL_RULES)
        set(_rules_file "${INSTALL_RULES}")
    endif()
    file(READ "${_rules_file}" _rules)
    string(REPLACE ";" "<semicolon>" _rules "${_rules}")
    string(REPLACE "\n" ";" _lines "${_rules}")
    set(_stack "")
    set(_line_no 0)
    set(_ungated "")
    foreach(_line IN LISTS _lines)
        math(EXPR _line_no "${_line_no} + 1")
        string(REGEX REPLACE "#.*$" "" _code "${_line}")
        string(STRIP "${_code}" _code)
        if(_code MATCHES "^if\\((.*)$")
            list(APPEND _stack "${CMAKE_MATCH_1}")
        elseif(_code MATCHES "^endif\\(")
            list(POP_BACK _stack)
        endif()
        foreach(_dir IN LISTS _skipped)
            if(_code MATCHES "/${_dir}/")
                if(NOT _stack MATCHES "NOT PULP_UI_FROM_VELLUM_IN_TREE")
                    list(APPEND _ungated "${_line_no}: ${_code}")
                endif()
            endif()
        endforeach()
    endforeach()
    if(_ungated)
        string(REPLACE ";" "\n  " _report "${_ungated}")
        message(FATAL_ERROR
            "install-rules: installs from a directory PULP_UI_FROM_VELLUM_IN_TREE leaves out, "
            "not gated on the mode:\n  ${_report}")
    endif()
    foreach(_call IN ITEMS pulp_vellum_in_tree_drop_ui_targets pulp_vellum_in_tree_drop_ui_headers)
        if(NOT _rules MATCHES "if\\(PULP_UI_FROM_VELLUM_IN_TREE\\)[ \n]+${_call}\\(")
            message(FATAL_ERROR "install-rules: ${_call}() is not called under if(PULP_UI_FROM_VELLUM_IN_TREE)")
        endif()
    endforeach()
    message(STATUS "install-rules: ok")

elseif(SCENARIO STREQUAL "test-guards")
    # The GPU test manifests and the probe tools are configured with the tests
    # on, which the `real` scenario cannot do (the plug-in and script fixtures
    # belong to later rows). So this reads them: each registration that needs
    # the 2D renderer, or the probes that link it beside Pulp's own device layer,
    # must sit inside a guard that the mode switches off. Each check is run on
    # the file as it is and on a copy with its guard removed, which must fail.
    # Lists the statements matching `line_pattern` that are not inside the
    # taken branch of an if() whose condition matches `guard_pattern`. A
    # statement continued over several lines is joined first, so a condition or
    # link split across lines is read whole. A statement in an else() or
    # elseif() branch is not guarded by its if().
    function(_unguarded text line_pattern guard_pattern out)
        string(REPLACE ";" "<semicolon>" _text "${text}")
        string(REPLACE "\n" ";" _lines "${_text}")
        set(_stack "")
        set(_bad "")
        set(_statement "")
        set(_depth 0)
        foreach(_line IN LISTS _lines)
            string(REGEX REPLACE "#.*$" "" _code "${_line}")
            string(STRIP "${_code}" _code)
            if(_code STREQUAL "")
                continue()
            endif()
            string(APPEND _statement " ${_code}")
            # Parentheses inside quoted strings do not open or close anything.
            string(REGEX REPLACE "\"([^\"\\\\]|\\\\.)*\"" "\"\"" _bare "${_code}")
            string(REGEX MATCHALL "\\(" _opens "${_bare}")
            string(REGEX MATCHALL "\\)" _closes "${_bare}")
            list(LENGTH _opens _o)
            list(LENGTH _closes _c)
            math(EXPR _depth "${_depth} + ${_o} - ${_c}")
            if(_depth GREATER 0)
                continue()
            endif()
            string(STRIP "${_statement}" _code)
            set(_statement "")
            set(_depth 0)
            if(_code MATCHES "^(if|foreach|function|block)\\(")
                list(APPEND _stack "${_code}")
            elseif(_code MATCHES "^(else|elseif)\\(")
                list(POP_BACK _stack)
                list(APPEND _stack "<else-branch>")
            elseif(_code MATCHES "^(endif|endforeach|endfunction|endblock)\\(")
                list(POP_BACK _stack)
            endif()
            if(_code MATCHES "${line_pattern}")
                set(_ok FALSE)
                foreach(_open IN LISTS _stack)
                    if(_open MATCHES "^if\\(" AND _open MATCHES "${guard_pattern}")
                        set(_ok TRUE)
                    endif()
                endforeach()
                if(NOT _ok)
                    list(APPEND _bad "${_code}")
                endif()
            endif()
        endforeach()
        set(${out} "${_bad}" PARENT_SCOPE)
    endfunction()
    # The parser's own control: a registration in the else() branch of a mode
    # guard, or in a multi-line if() that names the guard on its second line.
    set(_parser_cases
        "if(NOT PULP_UI_FROM_VELLUM_IN_TREE)\nelse()\n  add_executable(x a.cpp)\nendif()\n|1"
        "if(NOT PULP_UI_FROM_VELLUM_IN_TREE)\n  add_executable(x a.cpp)\nelse()\nendif()\n|0"
        "if(A AND\n    NOT PULP_UI_FROM_VELLUM_IN_TREE)\n  target_link_libraries(x PRIVATE\n    y)\nendif()\n|0")
    foreach(_case IN LISTS _parser_cases)
        string(REGEX REPLACE "\\|[01]$" "" _ptext "${_case}")
        string(REGEX REPLACE "^.*\\|" "" _pexpect "${_case}")
        _unguarded("${_ptext}" "^(add_executable|target_link_libraries)\\(x" "NOT PULP_UI_FROM_VELLUM_IN_TREE" _pbad)
        if((_pexpect AND NOT _pbad) OR (NOT _pexpect AND _pbad))
            message(FATAL_ERROR "test-guards: the guard parser misread:\n${_ptext}")
        endif()
    endforeach()
    set(_mode_guard "NOT PULP_UI_FROM_VELLUM_IN_TREE")
    # Blocks the mode retires by name (PulpVellumUiInTreeTests.cmake) sit
    # inside if(... NOT _pulp_retired) after pulp_test(s)_retired_in_vellum_mode.
    set(_retire_guard "NOT _pulp_retired")
    # file | registration that needs pulp-render or the probes | guard that must enclose it
    set(_probe_guard "_pulp_gpu_probe_native")
    set(_cases
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-skia-surface-readback-macos |${_retire_guard}"
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-gpu-surface-swapchain-macos |${_retire_guard}"
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-plugin-view-resize-macos |${_retire_guard}"
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-skia-surface |${_retire_guard}"
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-text-raster-policy |${_retire_guard}"
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-headless-surface |${_retire_guard}"
        "test/cmake/render_gpu_surface_tests.cmake|pulp_add_test_suite\\(pulp-test-gpu-capabilities |${_retire_guard}"
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-gpu-pass |${_retire_guard}"
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-runtime-effect-names-gpu |${_retire_guard}"
        "test/cmake/render_gpu_surface_tests.cmake|target_link_libraries\\(pulp-test-native-metal-audio-comparator PRIVATE pulp::render|${_mode_guard}"
        "test/cmake/render_gpu_tests.cmake|include.*renderer3d_core_tests|${_retire_guard}"
        "test/cmake/render_gpu_tests.cmake|include.*renderer3d_probe_tests|${_retire_guard}"
        "test/cmake/gpu_health_tests.cmake|add_test\\(NAME gpu-dpr-calibration-failure-proof|${_retire_guard}"
        "tools/cli/gpu_health/CMakeLists.txt|add_library\\(pulp-tool-gpu-health-probes|${_mode_guard}"
        "tools/cli/gpu_health/CMakeLists.txt|add_executable\\(pulp-test-gpu-health-provider|${_mode_guard}"
        "tools/cli/gpu_probe/CMakeLists.txt|add_library\\(pulp-tool-gpu-probe-recipes|${_probe_guard}"
        "tools/cli/gpu_probe/CMakeLists.txt|add_library\\(pulp-tool-gpu-dpr-measurement|${_probe_guard}"
        "tools/cli/gpu_probe/CMakeLists.txt|add_executable\\(pulp-gpu-probe-stft-native-acceptance|${_probe_guard}"
        "tools/cli/gpu_probe/CMakeLists.txt|add_executable\\(pulp-test-gpu-probe-native-recipes|${_probe_guard}"
        "tools/cli/gpu_probe/CMakeLists.txt|add_executable\\(pulp-test-gpu-dpr-native-measurement|${_probe_guard}")
    foreach(_case IN LISTS _cases)
        string(REPLACE "|" ";" _parts "${_case}")
        list(GET _parts 0 _file)
        list(GET _parts 1 _line_pattern)
        list(GET _parts 2 _guard)
        file(READ "${PULP_SOURCE_DIR}/${_file}" _text)
        _unguarded("${_text}" "${_line_pattern}" "${_guard}" _bad)
        if(_bad)
            message(FATAL_ERROR "test-guards: ${_file}: not inside '${_guard}': ${_bad}")
        endif()
        # Control: the same text with the guard spelled out of existence.
        string(REPLACE "${_guard}" "TRUE" _mutated "${_text}")
        string(REPLACE "NOT PULP_UI_FROM_VELLUM_IN_TREE" "TRUE" _mutated "${_mutated}")
        string(REPLACE "TARGET pulp-render" "TRUE" _mutated "${_mutated}")
        _unguarded("${_mutated}" "${_line_pattern}" "${_guard}" _mutated_bad)
        if(NOT _mutated_bad)
            message(FATAL_ERROR "test-guards: ${_file}: the check did not see '${_line_pattern}' without its guard")
        endif()
    endforeach()
    list(LENGTH _cases _count)
    # The device and compute suites in the same files stay in the mode: each
    # must sit outside the mode guard. The control wraps the file in the guard
    # and must see the registration as guarded.
    set(_kept
        "test/cmake/render_gpu_tests.cmake|include.*render_gpu_surface_tests"
        "test/cmake/render_gpu_device_closure_tests.cmake|add_test\\(NAME gpu-device-link-closure "
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-gpu-surface "
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-gpu-compute "
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-test-native-metal-compute "
        "test/cmake/render_gpu_surface_tests.cmake|add_executable\\(pulp-gpu-roofline-harness ")
    foreach(_case IN LISTS _kept)
        string(REPLACE "|" ";" _parts "${_case}")
        list(GET _parts 0 _file)
        list(GET _parts 1 _line_pattern)
        file(READ "${PULP_SOURCE_DIR}/${_file}" _text)
        # _unguarded lists matching lines with no enclosing mode guard, so a kept
        # registration must be listed.
        _unguarded("${_text}" "${_line_pattern}" "NOT (PULP_UI_FROM_VELLUM_IN_TREE|_pulp_retired)" _free)
        if(NOT _free)
            message(FATAL_ERROR "test-guards: ${_file}: '${_line_pattern}' is missing or inside a mode or retire guard")
        endif()
        _unguarded("if(${_mode_guard})\n${_text}\nendif()" "${_line_pattern}" "${_mode_guard}" _wrapped)
        if(_wrapped)
            message(FATAL_ERROR "test-guards: ${_file}: the check did not see '${_line_pattern}' inside a wrapping guard")
        endif()
    endforeach()
    list(LENGTH _kept _kept_count)
    message(STATUS "test-guards: ${_count} registrations guarded and ${_kept_count} kept, each check fails without its guard")

elseif(SCENARIO STREQUAL "retired-tests")
    # The tests the mode retires by name (PulpVellumUiInTreeTests.cmake), driven
    # through the real pulp_add_test_suite, pulp_add_test_group and retire
    # helpers in small fixture projects: a listed test is skipped and reported
    # with its class, an unlisted one is registered, the mode off registers
    # everything, and each way the list can stop holding fails the configure: a
    # stale entry, a listed name registered with add_test(), a group with no
    # member left, a half-retired block, an unknown reason, a pending entry
    # without a lift target or a retired one with one, and a pending entry
    # whose lift target now builds.
    find_program(_ninja ninja)
    set(_generator)
    if(_ninja)
        set(_generator -G Ninja)
    endif()
    function(_retired_fixture name mode body out_rc out_text)
        set(_dir "${FIXTURE_DIR}/retired-${name}")
        file(REMOVE_RECURSE "${_dir}")
        file(MAKE_DIRECTORY "${_dir}/src")
        file(WRITE "${_dir}/src/a.cpp" "int main() { return 0; }\n")
        file(WRITE "${_dir}/src/spells_view.cpp" "#include <pulp/view/view.hpp>\nint f();\n")
        file(WRITE "${_dir}/src/respelled.cpp" "#include <vellum/view/view.hpp>\nint g();\n")
        file(WRITE "${_dir}/src/CMakeLists.txt"
            "cmake_minimum_required(VERSION 3.24)\n"
            "project(retired_fixture LANGUAGES CXX)\n"
            "enable_testing()\n"
            "set(PULP_UI_FROM_VELLUM_IN_TREE ${mode})\n"
            "set(PULP_TEST_PCH OFF)\n"
            "add_library(Catch2::Catch2WithMain INTERFACE IMPORTED)\n"
            "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpCatch.cmake\")\n"
            "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpTestSuite.cmake\")\n"
            "if(PULP_UI_FROM_VELLUM_IN_TREE)\n"
            "  include(\"${PULP_SOURCE_DIR}/integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake\")\n"
            "  cmake_language(DEFER DIRECTORY \"\${CMAKE_SOURCE_DIR}\" CALL _pulp_vellum_in_tree_check_retired_tests)\n"
            "endif()\n"
            "${body}")
        execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_dir}/src" -B "${_dir}/build" ${_generator}
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        set(${out_rc} "${_rc}" PARENT_SCOPE)
        set(${out_text} "${_out}${_err}" PARENT_SCOPE)
    endfunction()

    set(_list_ok "set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"gone-suite|pulp-ui\" \"gone-group|pulp-ui\" \"gone-member|pulp-ui\" \"gone-raw|design-import\" \"gone-catch|pulp-ui\" \"block-a|pulp-ui\" \"block-b|pulp-ui\" \"gone-pending|unbuilt-tool:lift-not-defined\" \"gone-unbuilt-lift|unbuilt-tool:lift-unbuilt\" \"gone-respell|respell:source:spells_view.cpp\" \"gone-flag|unbuilt-tool:flag:FIXTURE_FLAG\" \"gone-group-container|group\")\nset(FIXTURE_FLAG FALSE)\nset(PULP_VELLUM_IN_TREE_UNBUILT_TARGETS \"lift-unbuilt|stand-in\")\nset(PULP_VELLUM_IN_TREE_DEFAULT_ONLY_TARGETS lift-not-defined)\nadd_custom_target(lift-unbuilt)\n")
    set(_body_ok "${_list_ok}"
        "pulp_add_test_suite(gone-suite SOURCES a.cpp)\n"
        "pulp_add_test_group(gone-group)\n"
        "pulp_add_test_suite(gone-member GROUP gone-group SOURCES a.cpp)\n"
        "pulp_add_test_suite(kept-suite SOURCES a.cpp)\n"
        "pulp_add_test_group(kept-group)\n"
        "pulp_add_test_suite(kept-member GROUP kept-group SOURCES a.cpp)\n"
        "pulp_test_retired_in_vellum_mode(gone-raw _r)\n"
        "message(STATUS \"fixture: gone-raw retired=\${_r}\")\n"
        "pulp_test_retired_in_vellum_mode(kept-raw _r)\n"
        "message(STATUS \"fixture: kept-raw retired=\${_r}\")\n"
        "pulp_test_retired_in_vellum_mode(gone-pending _r)\n"
        "pulp_test_retired_in_vellum_mode(gone-unbuilt-lift _r)\n"
        "pulp_test_retired_in_vellum_mode(gone-respell _r)\n"
        "pulp_test_retired_in_vellum_mode(gone-flag _r)\n"
        "pulp_test_retired_in_vellum_mode(gone-group-container _r)\n"
        "add_executable(gone-catch a.cpp)\n"
        "add_test(NAME kept-plain COMMAND \${CMAKE_COMMAND} -E true)\n"
        "catch_discover_tests(gone-catch)\n"
        "pulp_tests_retired_in_vellum_mode(_r block-a block-b)\n"
        "message(STATUS \"fixture: block retired=\${_r}\")\n"
        "foreach(_t IN ITEMS gone-suite gone-group kept-suite kept-group)\n"
        "  if(TARGET \${_t})\n    message(STATUS \"fixture: target \${_t}\")\n  endif()\n"
        "endforeach()\n")
    string(JOIN "" _body_ok ${_body_ok})

    _retired_fixture(on ON "${_body_ok}" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "retired-tests: the listed fixture did not configure:\n${_text}")
    endif()
    foreach(_name IN ITEMS gone-suite gone-group gone-raw gone-catch block-a block-b)
        _expect("${_text}" "Pulp UI from Vellum \\(in tree\\): retired test ${_name}: retired: " "the report for ${_name}")
    endforeach()
    _expect("${_text}" "retired test gone-raw: retired: tests Pulp's design importer" "the design-import reason text")
    _expect("${_text}" "retired test gone-pending: pending: [^\n]*\\(re-enable when lift-not-defined builds in this mode\\)" "the pending report naming its lift target")
    _expect("${_text}" "retired test gone-respell: pending: [^\n]*\\(re-enable when spells_view.cpp no longer includes Pulp's view or canvas headers\\)" "the pending report naming its lift source")
    _expect("${_text}" "retired test gone-flag: pending: [^\n]*\\(re-enable when FIXTURE_FLAG is true in this mode\\)" "the pending report naming its lift flag")
    _expect("${_text}" "retired test gone-group-container: container: " "the container report")
    _expect("${_text}" "fixture: gone-raw retired=TRUE" "a listed raw registration retired")
    _expect("${_text}" "fixture: kept-raw retired=FALSE" "an unlisted raw registration kept")
    _expect("${_text}" "fixture: block retired=TRUE" "a fully listed block retired")
    _expect("${_text}" "fixture: target kept-suite" "the unlisted suite registered")
    _expect("${_text}" "fixture: target kept-group" "the unlisted group created")
    _reject("${_text}" "fixture: target gone-suite" "a target for the retired suite")
    _reject("${_text}" "fixture: target gone-group" "a target for the retired group")
    _reject("${_text}" "retired test kept-" "a report for an unlisted test")
    _expect("${_text}" "Pulp UI from Vellum \\(in tree\\): 12 tests retired from this mode \\(7 retired, 4 pending, 0 default-only, 1 containers\\)" "the retired count by class")
    # What CTest sees: the unlisted tests are registered, the retired suite and
    # the retired catch_discover_tests() target are not.
    # Names come from `ctest -N`, not the generated file's text: how CMake
    # quotes an add_test() name there ("x" or [=[x]=]) differs by version. An
    # unbuilt discovery target is listed as <target>_NOT_BUILT-<hash>.
    execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${FIXTURE_DIR}/retired-on/build" -N
        RESULT_VARIABLE _nrc OUTPUT_VARIABLE _listing ERROR_VARIABLE _nerr)
    if(NOT _nrc EQUAL 0)
        message(FATAL_ERROR "retired-tests: ctest -N failed in the mode fixture:\n${_nerr}")
    endif()
    string(REGEX MATCHALL "Test +#[0-9]+: [^\n]+" _lines "${_listing}")
    set(_ctest_names "")
    foreach(_line IN LISTS _lines)
        string(REGEX REPLACE "^Test +#[0-9]+: " "" _name "${_line}")
        string(REGEX REPLACE "_NOT_BUILT(-[0-9a-f]+)?$" "" _name "${_name}")
        list(APPEND _ctest_names "${_name}")
    endforeach()
    foreach(_name kept-suite kept-group kept-plain)
        if(NOT _name IN_LIST _ctest_names)
            message(FATAL_ERROR "retired-tests: ctest -N does not list the unlisted test ${_name} (it lists: ${_ctest_names})")
        endif()
    endforeach()
    foreach(_name gone-catch gone-suite)
        if(_name IN_LIST _ctest_names)
            message(FATAL_ERROR "retired-tests: ctest -N lists the retired test ${_name}")
        endif()
    endforeach()
    # The generated file must not mention a retired name at all, in any quoting.
    file(READ "${FIXTURE_DIR}/retired-on/build/CTestTestfile.cmake" _ctest)
    _reject("${_ctest}" "gone-catch" "the retired catch_discover_tests() target in CTestTestfile")
    _reject("${_ctest}" "gone-suite" "the retired suite in CTestTestfile")
    _reject("${_ctest}" "DISABLED" "a disabled registration")

    # The mode off: the same list changes nothing.
    _retired_fixture(off OFF "${_body_ok}" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "retired-tests: the mode-off fixture did not configure:\n${_text}")
    endif()
    _reject("${_text}" "Pulp UI from Vellum" "a mode report with the mode off")
    _expect("${_text}" "fixture: gone-raw retired=FALSE" "nothing retired with the mode off")
    _expect("${_text}" "fixture: block retired=FALSE" "no block retired with the mode off")
    _expect("${_text}" "fixture: target gone-suite" "every suite registered with the mode off")
    _expect("${_text}" "fixture: target gone-group" "every group created with the mode off")

    # An entry conditioned on a feature option: in force with the option on,
    # and neither stale nor retiring with it off (the mode configured with
    # PULP_ENABLE_GPU=OFF, whose GPU-only registrations are compiled out).
    set(_option_list "set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"needs-feature|pulp-ui|FIXTURE_FEATURE\" \"always|pulp-ui\")\npulp_test_retired_in_vellum_mode(always _r)\n")
    _retired_fixture(option-off ON "set(FIXTURE_FEATURE OFF)\n${_option_list}" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "retired-tests: an entry for an option that is off was held stale:\n${_text}")
    endif()
    _expect("${_text}" "1 tests retired from this mode \\(1 retired, 0 pending, 0 default-only, 0 containers\\); 1 more listed for a feature option this build has off" "the count with the option off")
    _reject("${_text}" "retired test needs-feature" "a report for an entry whose option is off")
    # The shape of tools/cli's GPU probe block: the site asks about its
    # GPU-only tests whatever the option, and registers them only with it on.
    # With the option off, the lookup retires nothing and the block is kept
    # whole, unregistered by its own condition.
    _retired_fixture(option-off-asked ON "set(FIXTURE_FEATURE OFF)\nset(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"probe-a|native-probe:probe-lift|FIXTURE_FEATURE\" \"probe-b|native-probe:probe-lift|FIXTURE_FEATURE\" \"always|pulp-ui\")\npulp_test_retired_in_vellum_mode(always _r)\npulp_tests_retired_in_vellum_mode(_r probe-a probe-b)\nmessage(STATUS \"fixture: probe block retired=\${_r}\")\nif(FIXTURE_FEATURE AND NOT _r)\n  add_test(NAME probe-a COMMAND \${CMAKE_COMMAND} -E true)\n  add_test(NAME probe-b COMMAND \${CMAKE_COMMAND} -E true)\nendif()\n" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "retired-tests: a block asking about entries whose option is off was refused:\n${_text}")
    endif()
    _expect("${_text}" "fixture: probe block retired=FALSE" "nothing retired by an entry whose option is off")
    _reject("${_text}" "retired test probe-" "a report for an entry whose option is off")
    _expect("${_text}" "; 2 more listed for a feature option this build has off" "the asked entries counted as off")
    _retired_fixture(option-on ON "set(FIXTURE_FEATURE ON)\n${_option_list}pulp_test_retired_in_vellum_mode(needs-feature _r)\nmessage(STATUS \"fixture: needs-feature retired=\${_r}\")\n" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "retired-tests: an entry for an option that is on did not configure:\n${_text}")
    endif()
    _expect("${_text}" "fixture: needs-feature retired=TRUE" "an entry for an option that is on retiring its test")
    _expect("${_text}" "2 tests retired from this mode \\(2 retired, 0 pending, 0 default-only, 0 containers\\)\n" "the count with the option on")

    # Several options joined with "+" (a GPU suite that exists only on macOS):
    # in force only with all of them on.
    set(_both_list "set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"needs-both|pulp-ui|FIXTURE_FEATURE+FIXTURE_PLATFORM\" \"always|pulp-ui\")\npulp_test_retired_in_vellum_mode(always _r)\n")
    foreach(_case "ON;OFF" "OFF;ON" "OFF;OFF")
        list(GET _case 0 _feature)
        list(GET _case 1 _platform)
        _retired_fixture(both-${_feature}-${_platform} ON "set(FIXTURE_FEATURE ${_feature})\nset(FIXTURE_PLATFORM ${_platform})\n${_both_list}" _rc _text)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "retired-tests: an entry with an option off (${_case}) was held stale:\n${_text}")
        endif()
        _reject("${_text}" "retired test needs-both" "a report for an entry with an option off")
    endforeach()
    _retired_fixture(both-on ON "set(FIXTURE_FEATURE ON)\nset(FIXTURE_PLATFORM ON)\n${_both_list}pulp_test_retired_in_vellum_mode(needs-both _r)\nmessage(STATUS \"fixture: needs-both retired=\${_r}\")\n" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "retired-tests: an entry whose options are all on did not configure:\n${_text}")
    endif()
    _expect("${_text}" "fixture: needs-both retired=TRUE" "an entry whose options are all on retiring its test")
    _retired_fixture(both-on-stale ON "set(FIXTURE_FEATURE ON)\nset(FIXTURE_PLATFORM ON)\n${_both_list}" _rc _text)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "retired-tests: a stale entry whose options are all on was accepted:\n${_text}")
    endif()
    _expect("${_text}" "needs-both is listed but never asked about" "the stale entry whose options are all on")
    _retired_fixture(both-registered ON "set(FIXTURE_FEATURE ON)\nset(FIXTURE_PLATFORM OFF)\n${_both_list}add_test(NAME needs-both COMMAND \${CMAKE_COMMAND} -E true)\n" _rc _text)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "retired-tests: a test registered against its entry's options was accepted:\n${_text}")
    endif()
    _expect("${_text}" "needs-both is listed for FIXTURE_FEATURE\\+FIXTURE_PLATFORM builds only, but is registered" "the registration that contradicts its entry")

    # Each refusal, with the mode on.
    set(_refusals
        "stale|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"ghost|pulp-ui\")\n|ghost is listed but never asked about"
        "registered|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"plain-one|pulp-ui\")\npulp_test_retired_in_vellum_mode(plain-one _r)\nadd_test(NAME plain-one COMMAND \${CMAKE_COMMAND} -E true)\n|plain-one is retired but registered with add_test()"
        "empty-group|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"only-member|pulp-ui\")\npulp_add_test_group(left-empty)\npulp_add_test_suite(only-member GROUP left-empty SOURCES a.cpp)\n|every member of test group left-empty is retired"
        "half-block|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"half-a|pulp-ui\")\npulp_tests_retired_in_vellum_mode(_r half-a half-b)\n|half-b are not retired, but the rest of their block is"
        "unknown-reason|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"odd|no-such-reason\")\npulp_test_retired_in_vellum_mode(odd _r)\n|names the unknown reason 'no-such-reason'"
        "pending-no-lift|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"waiting|unbuilt-tool\")\npulp_test_retired_in_vellum_mode(waiting _r)\n|pending test waiting \\(unbuilt-tool\\) names no lift target"
        "retired-with-lift|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"gone|pulp-ui:some-target\")\npulp_test_retired_in_vellum_mode(gone _r)\n|retired test gone \\(pulp-ui\\) names a lift target"
        "respelled|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"waiting|respell:source:respelled.cpp\")\npulp_test_retired_in_vellum_mode(waiting _r)\n|re-enable waiting: respelled.cpp no longer includes a Pulp view or canvas header"
        "unknown-lift|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"waiting|unbuilt-tool:no-such-target\")\npulp_test_retired_in_vellum_mode(waiting _r)\n|waits on no-such-target, which is no target in this mode"
        "lift-builds|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"waiting|unbuilt-tool:lift-here\")\nadd_custom_target(lift-here)\npulp_test_retired_in_vellum_mode(waiting _r)\n|re-enable waiting: lift-here now builds in this mode"
        "flag-true|set(FIXTURE_FLAG TRUE)\nset(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"waiting|unbuilt-tool:flag:FIXTURE_FLAG\")\npulp_test_retired_in_vellum_mode(waiting _r)\n|re-enable waiting: FIXTURE_FLAG is now true in this mode"
        "flag-undefined|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"waiting|unbuilt-tool:flag:NO_SUCH_FLAG\")\npulp_test_retired_in_vellum_mode(waiting _r)\n|waits on the flag NO_SUCH_FLAG, which this build never defines"
        "option-on-stale|set(FIXTURE_FEATURE ON)\nset(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"needs-feature|pulp-ui|FIXTURE_FEATURE\")\n|needs-feature is listed but never asked about"
        "option-off-registered|set(FIXTURE_FEATURE OFF)\nset(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"needs-feature|pulp-ui|FIXTURE_FEATURE\")\npulp_test_retired_in_vellum_mode(needs-feature _r)\nif(NOT _r)\n  add_test(NAME needs-feature COMMAND \${CMAKE_COMMAND} -E true)\nendif()\n|needs-feature is listed for FIXTURE_FEATURE builds only, but is registered or defined with FIXTURE_FEATURE off"
        "option-off-defined|set(FIXTURE_FEATURE OFF)\nset(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"needs-feature|pulp-ui|FIXTURE_FEATURE\")\npulp_add_test_suite(needs-feature SOURCES a.cpp)\n|needs-feature is listed for FIXTURE_FEATURE builds only, but is registered or defined with FIXTURE_FEATURE off"
        "option-malformed|set(PULP_VELLUM_IN_TREE_RETIRED_TESTS \"needs-feature|pulp-ui|lower_case\")\npulp_test_retired_in_vellum_mode(needs-feature _r)\n|malformed retired-test entry")
    foreach(_case IN LISTS _refusals)
        string(REGEX MATCH "^([^|]+)\\|(.*)\\|([^|]+)$" _m "${_case}")
        set(_name "${CMAKE_MATCH_1}")
        set(_body "${CMAKE_MATCH_2}")
        string(REPLACE " " "[ \n]+" _pattern "${CMAKE_MATCH_3}")
        _retired_fixture(${_name} ON "${_body}" _rc _text)
        if(_rc EQUAL 0)
            message(FATAL_ERROR "retired-tests: ${_name} configured; it must be refused:\n${_text}")
        endif()
        _expect("${_text}" "${_pattern}" "the ${_name} refusal")
    endforeach()

    message(STATUS "retired-tests: listed tests retired and reported by class, unlisted kept, mode off inert, option-conditioned entries held only with the option on, 16 refusals")

elseif(SCENARIO STREQUAL "cli-force-load")
    # pulp-cli force-loads Pulp's own UI archives on macOS. With the mode off it
    # still does; with it on, the names Vellum serves are shared libraries and are
    # not force-loaded, and a Pulp UI archive still defined is refused.
    if(NOT CMAKE_HOST_APPLE)
        message(STATUS "SKIP: the CLI force-load is macOS only")
        return()
    endif()
    function(_cli_fixture name mode archives out_rc out_text)
        set(_dir "${FIXTURE_DIR}/${name}")
        file(REMOVE_RECURSE "${_dir}")
        file(WRITE "${_dir}/main.c" "int main(void) { return 0; }\n")
        set(_body "cmake_minimum_required(VERSION 3.25)\nproject(cli_force_load LANGUAGES C)\n")
        string(APPEND _body "set(PULP_UI_FROM_VELLUM_IN_TREE ${mode})\n")
        foreach(_archive IN LISTS archives)
            string(APPEND _body
                "add_library(${_archive} STATIC IMPORTED)\n"
                "set_target_properties(${_archive} PROPERTIES IMPORTED_LOCATION \"\${CMAKE_CURRENT_SOURCE_DIR}/lib${_archive}.a\")\n")
        endforeach()
        string(APPEND _body
            "add_executable(pulp-cli main.c)\n"
            "include(\"${PULP_SOURCE_DIR}/tools/cli/cmake/PulpCliForceLoad.cmake\")\n"
            "pulp_cli_force_load_archives(pulp-cli)\n"
            "get_target_property(_options pulp-cli LINK_OPTIONS)\n"
            "message(STATUS \"cli options=\${_options}\")\n")
        file(WRITE "${_dir}/CMakeLists.txt" "${_body}")
        execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_dir}" -B "${_dir}/build"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        set(${out_rc} "${_rc}" PARENT_SCOPE)
        set(${out_text} "${_out}${_err}" PARENT_SCOPE)
    endfunction()

    set(_ui_archives pulp-view-core pulp-design-import pulp-view-script pulp-canvas)
    set(_own_archives pulp-runtime pulp-inspect-protocol)

    _cli_fixture(cli-off OFF "${_ui_archives};${_own_archives}" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "cli-force-load: the mode-off control did not configure:\n${_text}")
    endif()
    foreach(_archive IN LISTS _ui_archives)
        _expect("${_text}" "-Wl,-force_load,\\$<TARGET_FILE:${_archive}>" "${_archive} force-loaded with the mode off")
    endforeach()

    # The mode serves the UI names from shared libraries, so only the archives
    # that stay Pulp's own are loaded whole.
    _cli_fixture(cli-on ON "${_own_archives}" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "cli-force-load: the mode-on CLI did not configure:\n${_text}")
    endif()
    foreach(_archive IN LISTS _own_archives)
        _expect("${_text}" "-Wl,-force_load,\\$<TARGET_FILE:${_archive}>" "${_archive} force-loaded with the mode on")
    endforeach()
    foreach(_archive IN LISTS _ui_archives)
        _reject("${_text}" "force_load,[^;]*${_archive}" "${_archive} force-loaded with the mode on")
    endforeach()

    # A Pulp UI archive that is still defined means the mode was not applied.
    _cli_fixture(cli-on-archives ON "${_ui_archives};${_own_archives}" _rc _text)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "cli-force-load: configured with the mode on and Pulp's UI archives defined:\n${_text}")
    endif()
    _expect("${_text}" "must not link[ \n]+Pulp's own UI[ \n]+archives" "the CLI refusal")
    message(STATUS "cli-force-load: ok")

elseif(SCENARIO STREQUAL "real")
    if(NOT VELLUM_DIR OR NOT EXISTS "${VELLUM_DIR}/VellumConfig.cmake")
        if(REQUIRE_VELLUM)
            message(FATAL_ERROR "real: REQUIRE_VELLUM is on but VELLUM_DIR='${VELLUM_DIR}' holds no Vellum package")
        endif()
        message(STATUS "SKIP: no installed Vellum SDK (pass -DVELLUM_DIR=<dir with VellumConfig.cmake>)")
        return()
    endif()

    # The directories the mode leaves out, read from the module itself.
    include("${_module}")
    set(_skipped "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_SKIPPED_UI_DIRS)
        string(REGEX REPLACE "\\|.*" "" _dir "${_entry}")
        list(APPEND _skipped "${_dir}")
    endforeach()
    # Targets that still name a UI target this mode does not define, as the
    # module's scan reports them ("<target> -> <name>"). Each leaves this list
    # when it is ported; the test then fails until the entry is removed, so the
    # list cannot go stale, and any entry not listed fails it.
    set(_unported)
    set(_generator)
    find_program(_ninja ninja)
    if(_ninja)
        set(_generator -G Ninja)
    endif()
    set(_common ${_generator} -DCMAKE_BUILD_TYPE=Release
        -DPULP_BUILD_TESTS=OFF -DPULP_BUILD_EXAMPLES=OFF
        -DPULP_ENABLE_PULP_VELLUM=ON -DPULP_ENABLE_PULP_VELLUM_AUDIO=ON
        -DPULP_ENABLE_PULP_VELLUM_GRAPH=ON
        -DVellum_DIR=${VELLUM_DIR})

    file(REMOVE_RECURSE "${FIXTURE_DIR}/real-off" "${FIXTURE_DIR}/real-on"
        "${FIXTURE_DIR}/real-on-nogpu")
    # Control: the same profile with the option off is today's build.
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}"
            -B "${FIXTURE_DIR}/real-off" ${_common} -DPULP_ENABLE_GPU=ON
            -DPULP_UI_FROM_VELLUM_IN_TREE=OFF
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: the option-off control did not configure:\n${_out}${_err}")
    endif()
    _reject("${_out}${_err}" "Pulp UI from Vellum" "in-tree Vellum output with the option off")
    if(NOT EXISTS "${FIXTURE_DIR}/real-off/core/view/CMakeFiles/pulp-view-core.dir")
        message(FATAL_ERROR "real: the option-off control did not configure pulp-view-core")
    endif()
    message(STATUS "real: option off configured core/view as before")

    # Two option-on profiles. GPU off is the one that generates while consumers
    # are unported: its CMake errors must all be ones the scan explains. GPU on
    # keeps Pulp's device layer and leaves only the 2D renderer to Vellum; it is
    # refused while any consumer is unported and must generate once none is.
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}"
            -B "${FIXTURE_DIR}/real-on-nogpu" ${_common} -DPULP_ENABLE_GPU=OFF
            -DPULP_UI_FROM_VELLUM_IN_TREE=ON
        RESULT_VARIABLE _nogpu_rc OUTPUT_VARIABLE _nogpu_out ERROR_VARIABLE _nogpu_err)
    set(_nogpu_text "${_nogpu_out}${_nogpu_err}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}"
            -B "${FIXTURE_DIR}/real-on" ${_common} -DPULP_ENABLE_GPU=ON
            -DPULP_UI_FROM_VELLUM_IN_TREE=ON
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(_text "${_out}${_err}")

    # The module's scan is the list of record. It reads every target's link,
    # include and definition properties, so it sees plain names (which CMake
    # links as -l<name> without an error) and every missing name of a target,
    # not only the first one CMake reports. Both profiles must report the same.
    function(_scan_of text out)
        string(REGEX MATCHALL "Pulp UI from Vellum \\(in tree\\): unported [^\n]+" _lines "${text}")
        set(_entries "")
        foreach(_line IN LISTS _lines)
            string(REGEX REPLACE "^.*unported " "" _entry "${_line}")
            list(APPEND _entries "${_entry}")
        endforeach()
        set(${out} "${_entries}" PARENT_SCOPE)
    endfunction()
    _scan_of("${_nogpu_text}" _found)
    _scan_of("${_text}" _gpu_found)
    if(NOT "${_found}" STREQUAL "${_gpu_found}")
        message(FATAL_ERROR "real: the GPU-off and GPU-on configures report different consumers:\n"
            "off: ${_found}\non: ${_gpu_found}")
    endif()
    foreach(_entry IN LISTS _found)
        if(NOT _entry IN_LIST _unported)
            message(FATAL_ERROR "real: a new consumer links a target this mode leaves out: ${_entry}\n${_nogpu_text}")
        endif()
    endforeach()
    foreach(_entry IN LISTS _unported)
        if(NOT _entry IN_LIST _found)
            message(FATAL_ERROR "real: '${_entry}' no longer fails; remove it from the list in this test")
        endif()
    endforeach()

    # GPU off: every CMake error is a link to, or a generator expression naming,
    # a target the scan reported, and it fails exactly when something is listed.
    string(REGEX MATCHALL "Target \"[^\"]+\" links to:[ \n]+[^ \n]+" _links "${_nogpu_text}")
    string(REGEX MATCHALL "Error evaluating generator expression:[ \n]+[^\n]+[ \n]+Target \"[^\"]+\" not found" _genex "${_nogpu_text}")
    string(REGEX MATCHALL "CMake Error at [^\n]+" _errors "${_nogpu_text}")
    list(LENGTH _errors _error_count)
    list(LENGTH _links _link_count)
    list(LENGTH _genex _genex_count)
    math(EXPR _explained "${_link_count} + ${_genex_count}")
    if(NOT _error_count EQUAL _explained)
        message(FATAL_ERROR "real: GPU off: errors other than unported consumers:\n${_nogpu_text}")
    endif()
    foreach(_link IN LISTS _links)
        string(REGEX REPLACE "Target \"([^\"]+)\" links to:[ \n]+([^ \n]+)" "\\1 -> \\2" _entry "${_link}")
        if(NOT _entry IN_LIST _found)
            message(FATAL_ERROR "real: CMake reports '${_entry}', which the scan missed:\n${_nogpu_text}")
        endif()
    endforeach()
    foreach(_expr IN LISTS _genex)
        string(REGEX REPLACE ".*Target \"([^\"]+)\" not found" "\\1" _name "${_expr}")
        if(NOT _found MATCHES "-> ${_name}(;|$)")
            message(FATAL_ERROR "real: a generator expression names ${_name}, which the scan missed:\n${_nogpu_text}")
        endif()
    endforeach()
    if(_unported AND _nogpu_rc EQUAL 0)
        message(FATAL_ERROR "real: GPU off generated although consumers are listed as unported")
    elseif(NOT _unported AND NOT _nogpu_rc EQUAL 0)
        message(FATAL_ERROR "real: GPU off failed with no consumer left to port:\n${_nogpu_text}")
    endif()

    # GPU on: refused while anything is unported, with that refusal as its only
    # error; generated once nothing is.
    string(REGEX MATCHALL "CMake Error at [^\n]+" _gpu_errors "${_text}")
    list(LENGTH _gpu_errors _gpu_error_count)
    if(_unported)
        if(_rc EQUAL 0)
            message(FATAL_ERROR "real: GPU on configured although consumers are unported")
        endif()
        _expect("${_text}" "PULP_UI_FROM_VELLUM_IN_TREE needs PULP_ENABLE_GPU=OFF while consumers still"
            "the GPU-on refusal while consumers are unported")
        if(NOT _gpu_error_count EQUAL 1)
            message(FATAL_ERROR "real: GPU on failed for more than the refusal:\n${_text}")
        endif()
        message(STATUS "real: control build not reached: the GPU-on mode does not generate while consumers are unported")
    else()
        if(NOT _rc EQUAL 0 OR _gpu_error_count GREATER 0)
            message(FATAL_ERROR "real: GPU on did not generate with no consumer left to port:\n${_text}")
        endif()
        _reject("${_text}" "needs PULP_ENABLE_GPU=OFF" "the GPU-on refusal with nothing unported")
        # Generated: the device layer is a target and the 2D renderer is not.
        if(NOT EXISTS "${FIXTURE_DIR}/real-on/core/render/CMakeFiles/pulp-gpu-device.dir")
            message(FATAL_ERROR "real: Pulp's device layer was not generated with the option on")
        endif()
        if(EXISTS "${FIXTURE_DIR}/real-on/core/render/CMakeFiles/pulp-render.dir")
            message(FATAL_ERROR "real: the 2D renderer target was generated with the option on")
        endif()
        # A plain build must not reach the targets that do not build in the mode:
        # none of their outputs may be an input of `all`, at any depth.
        if(_ninja)
            execute_process(COMMAND "${_ninja}" -C "${FIXTURE_DIR}/real-on" -t inputs all
                RESULT_VARIABLE _qrc OUTPUT_VARIABLE _all_inputs ERROR_QUIET)
            if(NOT _qrc EQUAL 0)
                message(FATAL_ERROR "real: ninja could not list the inputs of all")
            endif()
            string(REPLACE "\n" ";" _all_inputs "${_all_inputs}")
            function(_outputs_of target out)
                execute_process(COMMAND "${_ninja}" -C "${FIXTURE_DIR}/real-on" -t query "${target}"
                    OUTPUT_VARIABLE _q ERROR_QUIET)
                string(REGEX MATCH "input: phony\n((    [^\n]+\n)*)" _block "${_q}")
                string(REGEX REPLACE "^input: phony\n" "" _block "${_block}")
                string(REGEX REPLACE "[ \t]+" "" _block "${_block}")
                string(STRIP "${_block}" _block)
                string(REPLACE "\n" ";" _block "${_block}")
                set(${out} "${_block}" PARENT_SCOPE)
            endfunction()
            foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS)
                string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
                _outputs_of("${_name}" _outs)
                foreach(_o IN LISTS _outs)
                    if(_o IN_LIST _all_inputs)
                        message(FATAL_ERROR "real: ${_name} is unbuilt in the mode but ${_o} is still in all")
                    endif()
                endforeach()
            endforeach()
            # Control: the device layer's archive is in all, so the lookup works.
            _outputs_of(pulp-gpu-device _device_outs)
            if(NOT _device_outs)
                message(FATAL_ERROR "real: ninja reported no outputs for pulp-gpu-device")
            endif()
            foreach(_o IN LISTS _device_outs)
                if(NOT _o IN_LIST _all_inputs)
                    message(FATAL_ERROR "real: the device layer (${_o}) is not in all; the check cannot see all")
                endif()
            endforeach()
            # The control broker, the installed Standalone control host it ships
            # beside, and the Standalone control runtime build in the mode, so
            # they stay in all rather than following an unbuilt target out.
            foreach(_name IN ITEMS pulp-control-broker pulp-control-standalone-host
                    pulp-inspect-standalone-runtime)
                _outputs_of("${_name}" _outs)
                if(NOT _outs)
                    message(FATAL_ERROR "real: ninja reported no outputs for ${_name}")
                endif()
                foreach(_o IN LISTS _outs)
                    if(NOT _o IN_LIST _all_inputs)
                        message(FATAL_ERROR "real: ${_name} builds in the mode but ${_o} is not in all")
                    endif()
                endforeach()
            endforeach()
        endif()
        _vellum_in_tree_control_build("${FIXTURE_DIR}/real-on" "${_ninja}")
        _vellum_in_tree_control_plugin("${FIXTURE_DIR}/real-on")
        _vellum_in_tree_cli_build("${FIXTURE_DIR}/real-on")
    endif()

    _expect("${_text}" "pulp::gpu-device stays Pulp's \\(pulp-gpu-device\\)" "Pulp's own device layer with the GPU on")
    _reject("${_text}" "pulp::render -> [^\n]*pulp-render" "Pulp's 2D renderer behind pulp::render")
    # Targets that stay defined but do not build in the mode, each listed by the
    # module with its reason. The scan reports every listed target that is
    # defined, so each entry must be reported: a target that is deleted or
    # renamed must leave the list, and the scan must not report any other.
    set(_unbuilt "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS)
        string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
        list(APPEND _unbuilt "${_name}")
    endforeach()
    if(NOT _unbuilt)
        message(FATAL_ERROR "real: PULP_VELLUM_IN_TREE_UNBUILT_TARGETS is empty or was not read")
    endif()
    string(REGEX MATCHALL "unbuilt [^:]+:" _unbuilt_lines "${_text}")
    string(REGEX REPLACE "unbuilt ([^:]+):" "\\1" _unbuilt_found "${_unbuilt_lines}")
    list(SORT _unbuilt)
    list(SORT _unbuilt_found)
    if(NOT "${_unbuilt_found}" STREQUAL "${_unbuilt}")
        message(FATAL_ERROR "real: unbuilt targets are '${_unbuilt_found}', expected '${_unbuilt}'")
    endif()
    # GPU off defines fewer targets, so it may report fewer, but none unlisted.
    string(REGEX MATCHALL "unbuilt [^:]+:" _nogpu_lines "${_nogpu_text}")
    string(REGEX REPLACE "unbuilt ([^:]+):" "\\1" _nogpu_unbuilt "${_nogpu_lines}")
    foreach(_name IN LISTS _nogpu_unbuilt)
        if(NOT _name IN_LIST _unbuilt)
            message(FATAL_ERROR "real: the GPU-off configure reports an unlisted unbuilt target: ${_name}")
        endif()
    endforeach()

    foreach(_dir IN LISTS _skipped)
        _expect("${_text}" "Pulp UI from Vellum \\(in tree\\): skipping ${_dir}:" "${_dir} left out")
    endforeach()
    string(REGEX MATCHALL "skipping [^:]+:" _skip_lines "${_text}")
    list(LENGTH _skip_lines _skip_count)
    list(LENGTH _skipped _expected_count)
    if(NOT _skip_count EQUAL _expected_count)
        message(FATAL_ERROR "real: left out ${_skip_lines}, expected exactly ${_skipped}")
    endif()
    if(EXISTS "${FIXTURE_DIR}/real-on/core/view")
        message(FATAL_ERROR "real: core/view was configured with the option on")
    endif()
    foreach(_name IN ITEMS canvas render design-import view view-audio view-tooling)
        _expect("${_text}" "pulp::${_name} -> [^\n]*(Vellum::|Pulp::vellum)" "pulp::${_name} served from Vellum")
    endforeach()
    _expect("${_text}" "pulp::view-tooling -> [^\n]*Pulp::editor-bridge" "view-tooling on the editor bridge")
    list(LENGTH _unported _unported_count)
    message(STATUS "real: six names served from Vellum, ${_skip_count} directories left out, ${_unported_count} consumers still to port")

    # The same mode with the tests on. It must generate with nothing unported,
    # and report as retired exactly the tests PulpVellumUiInTreeTests.cmake
    # lists, each once. No test target may be on the unbuilt list.
    file(REMOVE_RECURSE "${FIXTURE_DIR}/real-on-tests")
    set(_tests_common ${_common})
    list(REMOVE_ITEM _tests_common -DPULP_BUILD_TESTS=OFF)
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}"
            -B "${FIXTURE_DIR}/real-on-tests" ${_tests_common} -DPULP_BUILD_TESTS=ON
            -DPULP_ENABLE_GPU=ON -DPULP_UI_FROM_VELLUM_IN_TREE=ON
        RESULT_VARIABLE _tests_rc OUTPUT_VARIABLE _tests_out ERROR_VARIABLE _tests_err)
    set(_tests_text "${_tests_out}${_tests_err}")
    if(NOT _tests_rc EQUAL 0)
        message(FATAL_ERROR "real: the mode with the tests on did not generate:\n${_tests_text}")
    endif()
    _reject("${_tests_text}" "unported " "an unported consumer with the tests on")
    string(REGEX MATCHALL "retired test [^:]+:" _retired_lines "${_tests_text}")
    string(REGEX REPLACE "retired test ([^:]+):" "\\1" _retired_found "${_retired_lines}")
    set(_retired_listed "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_RETIRED_TESTS)
        string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
        list(APPEND _retired_listed "${_name}")
    endforeach()
    list(LENGTH _retired_found _retired_found_count)
    list(REMOVE_DUPLICATES _retired_found)
    list(LENGTH _retired_found _retired_unique_count)
    if(NOT _retired_found_count EQUAL _retired_unique_count)
        message(FATAL_ERROR "real: a retired test was reported more than once")
    endif()
    list(SORT _retired_found)
    list(SORT _retired_listed)
    if(NOT "${_retired_found}" STREQUAL "${_retired_listed}")
        message(FATAL_ERROR "real: the retired tests reported with the tests on differ from the list")
    endif()
    string(REGEX MATCHALL "unbuilt [^:]+:" _tests_unbuilt_lines "${_tests_text}")
    foreach(_line IN LISTS _tests_unbuilt_lines)
        if(_line MATCHES "unbuilt pulp-test-")
            message(FATAL_ERROR "real: a test target is on the unbuilt list: ${_line}")
        endif()
    endforeach()
    # Every test the default build registers is either registered in the mode
    # or accounted for by name: the full sets are compared, so a test that a
    # guard drops without reporting cannot hide. A test is a plain add_test()
    # name or a catch_discover_tests() target, as `ctest -N` lists them in an
    # unbuilt tree (a discovery target appears as <target>_NOT_BUILT-<hash>).
    file(REMOVE_RECURSE "${FIXTURE_DIR}/real-off-tests")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}"
            -B "${FIXTURE_DIR}/real-off-tests" ${_tests_common} -DPULP_BUILD_TESTS=ON
            -DPULP_ENABLE_GPU=ON -DPULP_UI_FROM_VELLUM_IN_TREE=OFF
        RESULT_VARIABLE _off_tests_rc OUTPUT_QUIET ERROR_VARIABLE _off_tests_err)
    if(NOT _off_tests_rc EQUAL 0)
        message(FATAL_ERROR "real: the default build with the tests on did not configure:\n${_off_tests_err}")
    endif()
    function(_registered_tests build_dir out)
        execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${build_dir}" -N
            RESULT_VARIABLE _nrc OUTPUT_VARIABLE _listing ERROR_QUIET)
        if(NOT _nrc EQUAL 0)
            message(FATAL_ERROR "real: ctest -N failed in ${build_dir}")
        endif()
        string(REGEX MATCHALL "Test +#[0-9]+: [^\n]+" _lines "${_listing}")
        set(_names "")
        foreach(_line IN LISTS _lines)
            string(REGEX REPLACE "^Test +#[0-9]+: " "" _name "${_line}")
            string(REGEX REPLACE "_NOT_BUILT(-[0-9a-f]+)?$" "" _name "${_name}")
            list(APPEND _names "${_name}")
        endforeach()
        list(REMOVE_DUPLICATES _names)
        set(${out} "${_names}" PARENT_SCOPE)
    endfunction()
    _registered_tests("${FIXTURE_DIR}/real-off-tests" _default_tests)
    _registered_tests("${FIXTURE_DIR}/real-on-tests" _mode_tests)
    # Control: both listings are populated, and the default one is the larger.
    list(LENGTH _default_tests _default_count)
    list(LENGTH _mode_tests _mode_count)
    if(_default_count LESS 1000 OR _mode_count LESS 1000)
        message(FATAL_ERROR "real: ctest -N listed ${_default_count} default and ${_mode_count} mode tests; the listing is blind")
    endif()
    set(_accounted ${_retired_listed})
    foreach(_entry IN LISTS _retired_listed)
        if(_entry MATCHES "^test/" AND IS_DIRECTORY "${FIXTURE_DIR}/real-off-tests/${_entry}")
            _registered_tests("${FIXTURE_DIR}/real-off-tests/${_entry}" _dir_tests)
            list(APPEND _accounted ${_dir_tests})
        endif()
    endforeach()
    set(_unaccounted "")
    foreach(_name IN LISTS _default_tests)
        if(NOT _name IN_LIST _mode_tests AND NOT _name IN_LIST _accounted)
            list(APPEND _unaccounted "${_name}")
        endif()
    endforeach()
    if(_unaccounted)
        list(JOIN _unaccounted "\n  " _list)
        message(FATAL_ERROR "real: the mode drops these tests without naming them:\n  ${_list}")
    endif()
    set(_present_retired "")
    foreach(_name IN LISTS _retired_listed)
        if(_name IN_LIST _mode_tests)
            list(APPEND _present_retired "${_name}")
        endif()
    endforeach()
    if(_present_retired)
        message(FATAL_ERROR "real: retired tests are registered in the mode: ${_present_retired}")
    endif()
    message(STATUS "real: the mode registers ${_mode_count} of the default ${_default_count} tests; every other one is on the retired list")

    # The mode with the tests on and the GPU off: the GPU-only registrations
    # are compiled out, so their entries (those whose options, joined with "+",
    # name PULP_ENABLE_GPU) are
    # not in force and must neither be held stale nor be asked about, while
    # every other entry still is.
    file(REMOVE_RECURSE "${FIXTURE_DIR}/real-on-tests-nogpu")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}"
            -B "${FIXTURE_DIR}/real-on-tests-nogpu" ${_tests_common} -DPULP_BUILD_TESTS=ON
            -DPULP_ENABLE_GPU=OFF -DPULP_UI_FROM_VELLUM_IN_TREE=ON
        RESULT_VARIABLE _nogpu_rc OUTPUT_VARIABLE _nogpu_out ERROR_VARIABLE _nogpu_err)
    set(_nogpu_text "${_nogpu_out}${_nogpu_err}")
    if(NOT _nogpu_rc EQUAL 0)
        message(FATAL_ERROR "real: the mode with the tests on and the GPU off did not generate:\n${_nogpu_text}")
    endif()
    string(REGEX MATCHALL "retired test [^:]+:" _nogpu_lines "${_nogpu_text}")
    string(REGEX REPLACE "retired test ([^:]+):" "\\1" _nogpu_found "${_nogpu_lines}")
    set(_nogpu_listed "")
    set(_gpu_only 0)
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_RETIRED_TESTS)
        if(_entry MATCHES "\\|([A-Z0-9_]+\\+)*PULP_ENABLE_GPU(\\+[A-Z0-9_]+)*$")
            math(EXPR _gpu_only "${_gpu_only} + 1")
            continue()
        endif()
        string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
        list(APPEND _nogpu_listed "${_name}")
    endforeach()
    # Control: some entries are GPU-only, so this configure differs from the
    # one above.
    if(_gpu_only EQUAL 0)
        message(FATAL_ERROR "real: no retired-test entry is GPU-only; the GPU-off configure checks nothing new")
    endif()
    list(SORT _nogpu_found)
    list(SORT _nogpu_listed)
    if(NOT "${_nogpu_found}" STREQUAL "${_nogpu_listed}")
        message(FATAL_ERROR "real: with the GPU off, the retired tests reported differ from the list less its GPU-only entries")
    endif()
    _expect("${_nogpu_text}" "; ${_gpu_only} more listed for a feature option this build has off" "the GPU-only entries counted as off")
    # A GPU-only entry must be compiled out of the default build with the GPU
    # off too, or the condition would hide a test the mode drops: every test a
    # default GPU-off configure registers is registered in the mode's or on
    # the list less its GPU-only entries.
    file(REMOVE_RECURSE "${FIXTURE_DIR}/real-off-tests-nogpu")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}"
            -B "${FIXTURE_DIR}/real-off-tests-nogpu" ${_tests_common} -DPULP_BUILD_TESTS=ON
            -DPULP_ENABLE_GPU=OFF -DPULP_UI_FROM_VELLUM_IN_TREE=OFF
        RESULT_VARIABLE _off_nogpu_rc OUTPUT_QUIET ERROR_VARIABLE _off_nogpu_err)
    if(NOT _off_nogpu_rc EQUAL 0)
        message(FATAL_ERROR "real: the default build with the tests on and the GPU off did not configure:\n${_off_nogpu_err}")
    endif()
    _registered_tests("${FIXTURE_DIR}/real-off-tests-nogpu" _default_nogpu_tests)
    _registered_tests("${FIXTURE_DIR}/real-on-tests-nogpu" _mode_nogpu_tests)
    # Control: both listings are populated.
    list(LENGTH _default_nogpu_tests _default_nogpu_count)
    list(LENGTH _mode_nogpu_tests _mode_nogpu_count)
    if(_default_nogpu_count LESS 1000 OR _mode_nogpu_count LESS 1000)
        message(FATAL_ERROR "real: with the GPU off ctest -N listed ${_default_nogpu_count} default and ${_mode_nogpu_count} mode tests; the listing is blind")
    endif()
    set(_nogpu_accounted ${_nogpu_listed})
    foreach(_entry IN LISTS _nogpu_listed)
        if(_entry MATCHES "^test/" AND IS_DIRECTORY "${FIXTURE_DIR}/real-off-tests-nogpu/${_entry}")
            _registered_tests("${FIXTURE_DIR}/real-off-tests-nogpu/${_entry}" _dir_tests)
            list(APPEND _nogpu_accounted ${_dir_tests})
        endif()
    endforeach()
    set(_nogpu_unaccounted "")
    foreach(_name IN LISTS _default_nogpu_tests)
        if(NOT _name IN_LIST _mode_nogpu_tests AND NOT _name IN_LIST _nogpu_accounted)
            list(APPEND _nogpu_unaccounted "${_name}")
        endif()
    endforeach()
    if(_nogpu_unaccounted)
        list(JOIN _nogpu_unaccounted "\n  " _list)
        message(FATAL_ERROR "real: with the GPU off the mode drops these tests without an entry in force:\n  ${_list}")
    endif()
    list(LENGTH _nogpu_listed _nogpu_count)
    message(STATUS "real: with the GPU off the mode registers ${_mode_nogpu_count} of the default ${_default_nogpu_count} tests and retires ${_nogpu_count}; the ${_gpu_only} GPU-only entries are out of force, and compiled out of both builds")

    # A plain build of that tree must not reach an unbuilt target either: the
    # tests add consumers (the control e2e suites) that test/ registers late.
    if(_ninja)
        execute_process(COMMAND "${_ninja}" -C "${FIXTURE_DIR}/real-on-tests" -t inputs all
            RESULT_VARIABLE _qrc OUTPUT_VARIABLE _tests_all_inputs ERROR_QUIET)
        if(NOT _qrc EQUAL 0)
            message(FATAL_ERROR "real: ninja could not list the inputs of all with the tests on")
        endif()
        string(REPLACE "\n" ";" _tests_all_inputs "${_tests_all_inputs}")
        set(_tests_checked 0)
        foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS)
            string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
            execute_process(COMMAND "${_ninja}" -C "${FIXTURE_DIR}/real-on-tests" -t query "${_name}"
                OUTPUT_VARIABLE _q ERROR_QUIET)
            string(REGEX MATCH "input: phony\n((    [^\n]+\n)*)" _block "${_q}")
            string(REGEX REPLACE "^input: phony\n" "" _block "${_block}")
            string(REGEX REPLACE "[ \t]+" "" _block "${_block}")
            string(STRIP "${_block}" _block)
            string(REPLACE "\n" ";" _block "${_block}")
            foreach(_o IN LISTS _block)
                math(EXPR _tests_checked "${_tests_checked} + 1")
                if(_o IN_LIST _tests_all_inputs)
                    message(FATAL_ERROR "real: with the tests on, ${_name} is unbuilt but ${_o} is in all")
                endif()
            endforeach()
        endforeach()
        # Control: the lookup sees outputs, and the device layer is in all.
        if(_tests_checked EQUAL 0 OR NOT "core/render/libpulp-gpu-device.a" IN_LIST _tests_all_inputs)
            message(FATAL_ERROR "real: the tests-on all check saw no unbuilt output or no device layer")
        endif()
        # A default-only lift target is a target of the default build that the
        # mode leaves out; any other name would let a pending entry wait forever.
        function(_ninja_has_target build_dir target out)
            execute_process(COMMAND "${_ninja}" -C "${build_dir}" -t query "${target}"
                RESULT_VARIABLE _hrc OUTPUT_QUIET ERROR_QUIET)
            if(_hrc EQUAL 0)
                set(${out} TRUE PARENT_SCOPE)
            else()
                set(${out} FALSE PARENT_SCOPE)
            endif()
        endfunction()
        # Control: a target both builds define is found in both.
        foreach(_dir real-off-tests real-on-tests)
            _ninja_has_target("${FIXTURE_DIR}/${_dir}" pulp-format-core _has)
            if(NOT _has)
                message(FATAL_ERROR "real: ninja finds no pulp-format-core in ${_dir}; the target lookup is blind")
            endif()
        endforeach()
        foreach(_name IN LISTS PULP_VELLUM_IN_TREE_DEFAULT_ONLY_TARGETS)
            _ninja_has_target("${FIXTURE_DIR}/real-off-tests" "${_name}" _in_default)
            _ninja_has_target("${FIXTURE_DIR}/real-on-tests" "${_name}" _in_mode)
            if(NOT _in_default)
                message(FATAL_ERROR "real: default-only target ${_name} is not a target of the default build")
            endif()
            if(_in_mode)
                message(FATAL_ERROR "real: default-only target ${_name} is a target of the mode")
            endif()
        endforeach()
        list(LENGTH PULP_VELLUM_IN_TREE_DEFAULT_ONLY_TARGETS _default_only_count)
        message(STATUS "real: the ${_default_only_count} default-only lift targets are targets of the default build and not of the mode")
    endif()
    message(STATUS "real: with the tests on the mode generates and retires the ${_retired_unique_count} listed tests")

    # Build in that option-on tree, the full profile with the inspector on:
    # pulp-format-core, pulp-format-view and the Vellum editor adapter that
    # serves the view half must build. format-core must be the UI-free one:
    # its archive holds the reserved create_view slot and the mode marker,
    # and no create_view under its plain name. A tree with unported consumers
    # does not generate, so the build needs the list above to be empty.
    if(_unported)
        message(FATAL_ERROR "real: the in-mode build needs a clean option-on configure, "
            "but consumers are still listed as unported: ${_unported}")
    endif()
    # Through the build governor, so the build takes a share of a shared host
    # rather than every core.
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/real-on"
            --target pulp-format-core pulp-format-view pulp-vellum
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: format-core, format-view or pulp-vellum did not build in the mode:\n${_out}${_err}")
    endif()
    # The inspector overlay, its UI adapter and the appearance audit build on
    # Vellum's view mirror in this mode. They are in `all`, but a target named
    # outright also proves the list above does not hide one that stopped building.
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/real-on"
            --target pulp-inspect pulp-inspect-ui-runtime pulp-inspect-runtime-eval pulp-appearance-audit
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: pulp-inspect, pulp-inspect-ui-runtime, pulp-inspect-runtime-eval or pulp-appearance-audit did not build in the mode:\n${_out}${_err}")
    endif()
    # What the in-mode archive holds. ViewInspector must be the Vellum-view
    # walker in pulp-vellum-components (not a Pulp pulp::view one), and the
    # archive must define none of Pulp's texture atlas classes: the atlas
    # inventory header only reads atlas-shaped types, and a second definition
    # beside Vellum's would be an ODR mix. Each check runs against a control
    # that must report the opposite.
    find_program(_nm_inspect NAMES nm llvm-nm)
    if(NOT _nm_inspect)
        message(FATAL_ERROR "real: nm is required to read pulp-inspect's archive")
    endif()
    file(GLOB_RECURSE _inspect_archive "${FIXTURE_DIR}/real-on/inspect/libpulp-inspect.a")
    list(LENGTH _inspect_archive _inspect_archive_count)
    if(NOT _inspect_archive_count EQUAL 1)
        message(FATAL_ERROR "real: expected one pulp-inspect archive, found [${_inspect_archive}]")
    endif()
    execute_process(COMMAND "${_nm_inspect}" "${_inspect_archive}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _inspect_symbols ERROR_QUIET)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: nm could not read ${_inspect_archive}")
    endif()
    _expect("${_inspect_symbols}" "pulp17vellum_components13ViewInspector"
        "the overlay's ViewInspector calls in pulp-vellum-components")
    _reject("${_inspect_symbols}" "pulp4view13ViewInspector" "a Pulp pulp::view::ViewInspector reference")
    _reject("${_inspect_symbols}" "\n[0-9a-f]+ [TtDdBbSs] [^\n]*(GlyphAtlas|ImageAtlas|GradientAtlas|PathAtlas)"
        "a Pulp texture atlas definition")
    # The checks can only fail if the patterns can match: a synthetic nm line.
    set(_atlas_pattern "\n[0-9a-f]+ [TtDdBbSs] [^\n]*(GlyphAtlas|ImageAtlas|GradientAtlas|PathAtlas)")
    if(NOT "\n0000000000001000 T __ZN5pulp6render10GlyphAtlas3fooEv" MATCHES "${_atlas_pattern}")
        message(FATAL_ERROR "real: the texture atlas pattern does not match a defined atlas symbol")
    endif()
    message(STATUS "real: the in-mode inspector archive uses the components ViewInspector and defines no Pulp texture atlas")
    message(STATUS "real: the inspector overlay, its UI adapter, the script inspector bridge and the appearance audit build in the mode")
    find_program(_nm NAMES nm llvm-nm)
    if(NOT _nm)
        message(FATAL_ERROR "real: nm is required to read pulp-format-core's archive")
    endif()
    file(GLOB_RECURSE _core_archive "${FIXTURE_DIR}/real-on/core/format/*pulp-format-core.a")
    list(LENGTH _core_archive _core_archive_count)
    if(NOT _core_archive_count EQUAL 1)
        message(FATAL_ERROR "real: expected one pulp-format-core archive, found [${_core_archive}]")
    endif()
    execute_process(COMMAND "${_nm}" "${_core_archive}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _symbols ERROR_QUIET)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: nm could not read ${_core_archive}")
    endif()
    _expect("${_symbols}" " [ABCDGRST] _?pulp_format_core_was_built_with_PULP_FORMAT_LEGACY_VIEW_0\n"
        "the UI-free mode marker defined in pulp-format-core")
    _expect("${_symbols}" " T _?_ZN4pulp6format9Processor[0-9]+reserved_legacy_view_create_view_Ev\n"
        "the reserved create_view slot defined in pulp-format-core")
    _reject("${_symbols}" "9Processor11create_viewE" "Processor::create_view under its plain name")
    message(STATUS "real: format-core, format-view and pulp-vellum build in the mode; format-core is UI-free")

    # Plug-ins in the mode, through the real pulp_add_plugin. The probe runs
    # at the end of the top-level directory, after every Pulp target exists,
    # from a deferred include that a project include registers, so no file
    # in the source tree changes.
    #   - With no editor keyword, the CLAP module builds view-free: no
    #     PULP_CLAP_GUI, so its PulpClapPlugin layout matches the adapter
    #     pulp-format-view serves in the mode, which has no GUI extension.
    #     The probe is the editor-less gain fixture with its own clap_entry.cpp,
    #     so the module links, and it must export clap_entry.
    #     The same configure builds a program that links pulp::format-view
    #     alone and calls the CLAP adapter and the Vellum editor adapter, so
    #     each of those links of pulp-format-view is proved.
    #   - The tree's UI provider is Vellum, so every keyword that selects
    #     Pulp's own view editor (the only routes that compile a CLAP entry
    #     with PULP_CLAP_GUI) reaches _pulp_refuse_view_editor_from_vellum and
    #     is refused. Each keyword's refusal is proved against stand-in targets
    #     in cmake-ui-provider-editor, which needs no reconfigure of this tree.
    #   - Processor's slot probes build from the same configure: legacy and
    #     shifted set the macro themselves, and the ui-free probe takes
    #     pulp-format-core's interface definitions unchanged, so it compiles in
    #     the mode this tree's format-core publishes. compare_slots.cmake then
    #     requires the two layouts to agree, the shifted control to move, and
    #     the ui-free fingerprint to read legacyview=0. The full
    #     format_legacy_view_tests suite needs a tests-on configure in the mode.
    set(_probe_src "${FIXTURE_DIR}/real-probe-src")
    set(_probe_fixture "${PULP_SOURCE_DIR}/test/fixtures/no_editor_link_floor")
    file(REMOVE_RECURSE "${_probe_src}" "${FIXTURE_DIR}/real-probe")
    file(WRITE "${_probe_src}/format_view_links.cpp"
        "#include <pulp/format/clap_contract_gui.hpp>\n"
        "#include <pulp/state/parameter.hpp>\n"
        "#include <pulp/vellum/mapping.hpp>\n"
        "int main(int argc, char**) {\n"
        "    if (argc < 1000) return 0;\n"
        "    const pulp::state::ParamInfo info{};\n"
        "    return pulp::format::clap_adapter::contract_gui_extension(nullptr) != nullptr\n"
        "        && pulp::vellum::to_normalized(info, 0.0f) > 0.0;\n"
        "}\n")
    file(WRITE "${_probe_src}/probe.cmake"
        "set(PULP_PLUGIN_ENTRY_DIR \"${_probe_fixture}\")\n"
        "pulp_add_plugin(InTreeProbe BUNDLE_ID dev.pulp.in-tree-probe FORMATS CLAP\n"
        "    PLUGIN_NAME InTreeProbe\n"
        "    SOURCES \"${_probe_fixture}/no_editor_gain.hpp\"\n"
        "    PROCESSOR_FACTORY pulp::test_fixtures::create_no_editor_gain)\n"
        "get_target_property(_definitions InTreeProbe_CLAP COMPILE_DEFINITIONS)\n"
        "message(STATUS \"in-tree probe: CLAP definitions=[\${_definitions}]\")\n"
        "add_executable(pulp-in-tree-format-view-links \"${_probe_src}/format_view_links.cpp\")\n"
        "target_link_libraries(pulp-in-tree-format-view-links PRIVATE pulp::format-view)\n"
        "_pulp_ui_provider(_provider)\n"
        "message(STATUS \"in-tree probe: UI provider=[\${_provider}]\")\n"
        "include(\"${PULP_SOURCE_DIR}/test/format_legacy_view/slot_probes.cmake\")\n"
        "foreach(_kind legacy ui-free shifted)\n"
        "    add_executable(pulp-in-tree-slot-probe-\${_kind}\n"
        "        \"${PULP_SOURCE_DIR}/test/format_legacy_view/slot_probe.cpp\")\n"
        "    pulp_legacy_view_slot_probe(pulp-in-tree-slot-probe-\${_kind} \${_kind}\n"
        "        SHADOW_DIR \"\${CMAKE_BINARY_DIR}/in-tree-slot-probe-shadow\" UI_FREE_FROM_INTERFACE)\n"
        "endforeach()\n"
        "file(GENERATE OUTPUT \"\${CMAKE_BINARY_DIR}/in-tree-slot-probes.cmake\" CONTENT\n"
        "    \"set(LEGACY [[$<TARGET_FILE:pulp-in-tree-slot-probe-legacy>]])\nset(UI_FREE [[$<TARGET_FILE:pulp-in-tree-slot-probe-ui-free>]])\nset(SHIFTED [[$<TARGET_FILE:pulp-in-tree-slot-probe-shifted>]])\n\")\n")
    set(_probe_include "${FIXTURE_DIR}/real-probe-include.cmake")
    file(WRITE "${_probe_include}"
        "if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)\n"
        "    cmake_language(DEFER DIRECTORY \"\${CMAKE_SOURCE_DIR}\" CALL include\n"
        "        \"${_probe_src}/probe.cmake\")\n"
        "endif()\n")
    set(_probe_common ${_common} -DPULP_UI_FROM_VELLUM_IN_TREE=ON
        -DCMAKE_PROJECT_Pulp_INCLUDE=${_probe_include})

    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PULP_SOURCE_DIR}"
            -B "${FIXTURE_DIR}/real-probe" ${_probe_common}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: a CLAP plug-in with no editor keyword did not configure in the mode:\n${_out}${_err}")
    endif()
    if(NOT "${_out}" MATCHES "in-tree probe: CLAP definitions=\\[([^\n]*)\\]")
        message(FATAL_ERROR "real: the plug-in probe did not run:\n${_out}${_err}")
    endif()
    if(CMAKE_MATCH_1 MATCHES "PULP_CLAP_GUI")
        message(FATAL_ERROR "real: the default CLAP module compiles PULP_CLAP_GUI in the mode: ${CMAKE_MATCH_1}")
    endif()
    _expect("${_out}" "in-tree probe: UI provider=\\[vellum\\]"
        "the Vellum UI provider, which refuses every Pulp view editor keyword")
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/real-probe"
            --target pulp-in-tree-format-view-links
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: a program linking pulp::format-view alone cannot reach the CLAP "
            "adapter and the Vellum editor adapter in the mode:\n${_out}${_err}")
    endif()
    file(REMOVE_RECURSE "${FIXTURE_DIR}/real-probe/CLAP")
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/real-probe" --target InTreeProbe_CLAP
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: a CLAP plug-in with no editor keyword did not build in the mode:\n${_out}${_err}")
    endif()
    if(APPLE)
        set(_clap_binary "${FIXTURE_DIR}/real-probe/CLAP/InTreeProbe.clap/Contents/MacOS/InTreeProbe")
    else()
        set(_clap_binary "${FIXTURE_DIR}/real-probe/CLAP/InTreeProbe.clap")
    endif()
    if(NOT EXISTS "${_clap_binary}")
        message(FATAL_ERROR "real: the CLAP probe built but ${_clap_binary} is missing")
    endif()
    execute_process(COMMAND "${_nm}" -g "${_clap_binary}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _clap_symbols ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: nm failed on ${_clap_binary}:\n${_err}")
    endif()
    _expect("${_clap_symbols}" " [DST] _?clap_entry\n" "clap_entry exported by the CLAP probe")
    execute_process(COMMAND "${PULP_SOURCE_DIR}/tools/ci/governed-build.sh"
            "${CMAKE_COMMAND}" --build "${FIXTURE_DIR}/real-probe"
            --target pulp-in-tree-slot-probe-legacy pulp-in-tree-slot-probe-ui-free
                pulp-in-tree-slot-probe-shifted
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: Processor's slot probes did not build in the mode:\n${_out}${_err}")
    endif()
    include("${FIXTURE_DIR}/real-probe/in-tree-slot-probes.cmake")
    execute_process(COMMAND "${CMAKE_COMMAND}"
            "-DLEGACY=${LEGACY}" "-DUI_FREE=${UI_FREE}" "-DSHIFTED=${SHIFTED}"
            -P "${PULP_SOURCE_DIR}/test/format_legacy_view/compare_slots.cmake"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "real: Processor's slots disagree between the mode's interface and the "
            "mode-1 build:\n${_out}${_err}")
    endif()
    message(STATUS "real: Processor's slots built against the mode's format-core interface match the mode-1 build")
    message(STATUS "real: CLAP plug-ins build view-free in the mode, the UI provider refuses Pulp view editors, and pulp::format-view reaches both adapters")
    message(STATUS "real: ok")

else()
    message(FATAL_ERROR "test_vellum_ui_in_tree: unknown SCENARIO '${SCENARIO}'")
endif()
