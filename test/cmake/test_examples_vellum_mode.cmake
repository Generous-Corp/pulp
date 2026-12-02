# test_examples_vellum_mode.cmake: the examples a tree with the UI from Vellum
# in tree leaves out (examples/vellum_mode.cmake) are exactly the ones
# docs/status/examples-manifest.json does not class audio-only.
#
#   - The selection's skip list equals the manifest's non-retained set, which
#     this test computes on its own from the manifest.
#   - examples/CMakeLists.txt checks its configured subdirectories against
#     what pulp_example_subdirectory() selected (a direct add_subdirectory()
#     fails configure, shown on a fixture), and every tracked example it adds
#     is classified in the manifest (a gitignored local-only one has none).
#   - In that tree a tracked unclassified example stops configure and names
#     itself, an untracked one (gitignored, local-only) is left out with a
#     status line, a non-retained one is recorded instead of added, and the
#     closing warning names it with its class.
#
# Inputs: PULP_SOURCE_DIR, FIXTURE_DIR; optional GENERATOR and MAKE_PROGRAM, the
# parent build's generator and build tool for the reconfigure fixture.

cmake_minimum_required(VERSION 3.24)
foreach(_required PULP_SOURCE_DIR FIXTURE_DIR)
    if(NOT ${_required})
        message(FATAL_ERROR "test_examples_vellum_mode: ${_required} is required")
    endif()
endforeach()

set(_manifest "${PULP_SOURCE_DIR}/docs/status/examples-manifest.json")
set(_module "${PULP_SOURCE_DIR}/examples/vellum_mode.cmake")
set(_examples_cmake "${PULP_SOURCE_DIR}/examples/CMakeLists.txt")

function(_fail what)
    message(FATAL_ERROR "examples-vellum-mode: ${what}")
endfunction()

# The manifest's non-retained set, read here without the module.
file(READ "${_manifest}" _doc)
string(JSON _examples GET "${_doc}" examples)
string(JSON _count LENGTH "${_examples}")
math(EXPR _last "${_count} - 1")
set(_expected_skip "")
set(_all "")
foreach(_index RANGE ${_last})
    string(JSON _name MEMBER "${_examples}" ${_index})
    string(JSON _class GET "${_examples}" "${_name}" class)
    list(APPEND _all "${_name}")
    if(NOT _class MATCHES "^audio-only$")
        list(APPEND _expected_skip "${_name}")
    endif()
endforeach()
if(NOT _expected_skip)
    _fail("the manifest classes nothing as non-retained; this test would check nothing")
endif()

# The module's selection.
set(PULP_UI_FROM_VELLUM_IN_TREE OFF)
include("${_module}")
pulp_examples_vellum_mode_selection("${_manifest}" _known _skip)
list(SORT _expected_skip)
list(SORT _skip)
if(NOT "${_skip}" STREQUAL "${_expected_skip}")
    _fail("the skip list differs from the manifest's non-retained set:\n"
        "  skip:     ${_skip}\n  expected: ${_expected_skip}")
endif()
list(SORT _all)
list(SORT _known)
if(NOT "${_known}" STREQUAL "${_all}")
    _fail("the selection does not know every classified example")
endif()

# Every example examples/CMakeLists.txt adds goes through the selection:
# including the module defers pulp_examples_check_selection() to the end of
# that directory, where it compares what CMake actually added against what
# pulp_example_subdirectory() selected. Checked here on configured fixtures,
# with a direct add in the middle and one after everything else as the
# failing controls.
file(READ "${_examples_cmake}" _text)
if(NOT _text MATCHES "\ninclude\\(\"\\\${CMAKE_CURRENT_SOURCE_DIR}/vellum_mode.cmake\"\\)")
    _fail("examples/CMakeLists.txt does not include vellum_mode.cmake, so its examples are unchecked")
endif()
foreach(_case selected direct late)
    set(_src "${FIXTURE_DIR}/bypass-${_case}/examples")
    file(REMOVE_RECURSE "${FIXTURE_DIR}/bypass-${_case}")
    file(MAKE_DIRECTORY "${_src}/kept" "${_src}/bypass")
    file(WRITE "${_src}/kept/CMakeLists.txt" "")
    file(WRITE "${_src}/bypass/CMakeLists.txt" "")
    set(_body
        "cmake_minimum_required(VERSION 3.24)\nproject(Bypass NONE)\n"
        "include(\"${_module}\")\n"
        "pulp_example_subdirectory(kept)\n")
    if(_case STREQUAL "direct")
        # Quoted and split over lines, the spellings a text scan missed.
        list(APPEND _body "add_subdirectory(\n    \"bypass\"\n)\n")
    endif()
    list(APPEND _body "message(STATUS \"fixture body done\")\n")
    if(_case STREQUAL "late")
        # After everything else in the file: only a check that runs when the
        # directory finishes can see it.
        list(APPEND _body "add_subdirectory(bypass)\n")
    endif()
    string(JOIN "" _body ${_body})
    file(WRITE "${_src}/CMakeLists.txt" "${_body}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_src}" -B "${FIXTURE_DIR}/bypass-${_case}/build"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _report "${_out}${_err}")
    if(_case STREQUAL "selected" AND NOT _rc EQUAL 0)
        _fail("a fixture whose examples all go through the selection did not configure: ${_report}")
    endif()
    if(NOT _case STREQUAL "selected" AND (_rc EQUAL 0 OR NOT _report MATCHES "adds bypass with add_subdirectory"))
        _fail("a ${_case} add_subdirectory() of an example was not refused: ${_report}")
    endif()
endforeach()
string(REGEX MATCHALL "\n[ \t]*pulp_example_subdirectory\\(([A-Za-z0-9_-]+)" _calls "${_text}")
set(_added "")
foreach(_call IN LISTS _calls)
    string(REGEX REPLACE ".*pulp_example_subdirectory\\(" "" _name "${_call}")
    if(NOT _name IN_LIST _known)
        # A local-only example (gitignored, added only when present) has no
        # manifest entry; every tracked one must have one.
        execute_process(COMMAND git -C "${PULP_SOURCE_DIR}" ls-files "examples/${_name}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _tracked ERROR_QUIET)
        if(NOT _rc EQUAL 0)
            _fail("git ls-files failed, so ${_name} cannot be judged")
        endif()
        if(_tracked)
            _fail("examples/CMakeLists.txt adds ${_name}, which the manifest does not classify")
        endif()
        continue()
    endif()
    list(APPEND _added "${_name}")
endforeach()
list(LENGTH _added _added_count)
if(_added_count LESS 10)
    _fail("found only ${_added_count} pulp_example_subdirectory() calls; the scan is blind")
endif()
set(_added_skipped "")
foreach(_name IN LISTS _added)
    if(_name IN_LIST _skip)
        list(APPEND _added_skipped "${_name}")
    endif()
endforeach()
if(NOT _added_skipped)
    _fail("no example examples/CMakeLists.txt adds is left out in the mode; the skip is untested")
endif()

# In the mode: one left-out example is recorded and reported, and an
# unclassified one stops configure.
list(GET _added_skipped 0 _one)
file(MAKE_DIRECTORY "${FIXTURE_DIR}")
file(WRITE "${FIXTURE_DIR}/left_out.cmake"
    "cmake_minimum_required(VERSION 3.24)\n"
    "set(PULP_UI_FROM_VELLUM_IN_TREE ON)\n"
    "set(PROJECT_SOURCE_DIR \"${PULP_SOURCE_DIR}\")\n"
    "include(\"${_module}\")\n"
    "pulp_example_subdirectory(${_one})\n"
    "pulp_examples_report_vellum_mode()\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -P "${FIXTURE_DIR}/left_out.cmake"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
string(REGEX REPLACE "[ \t\r\n]+" " " _report "${_out}${_err}")
if(NOT _rc EQUAL 0)
    _fail("recording ${_one} as left out failed:\n${_out}${_err}")
endif()
if(NOT _report MATCHES "1 examples are left out .*${_one} \\(")
    _fail("the warning does not name ${_one} with its class:\n${_out}${_err}")
endif()
# An unclassified example in a checkout of its own: tracked, it stops
# configure and names itself; untracked (a gitignored local-only example),
# it is left out with a status line and configure goes on.
find_program(_git git)
if(NOT _git)
    _fail("git is required to tell a tracked example from a local-only one")
endif()
set(_repo "${FIXTURE_DIR}/checkout")
file(REMOVE_RECURSE "${_repo}")
file(MAKE_DIRECTORY "${_repo}/docs/status" "${_repo}/examples/tracked-new"
    "${_repo}/examples/local-only")
file(COPY "${_manifest}" DESTINATION "${_repo}/docs/status")
file(WRITE "${_repo}/examples/tracked-new/CMakeLists.txt" "message(FATAL_ERROR \"added\")\n")
file(WRITE "${_repo}/examples/local-only/CMakeLists.txt" "message(FATAL_ERROR \"added\")\n")
foreach(_git_args IN ITEMS "init;-q" "add;docs;examples/tracked-new")
    execute_process(COMMAND "${_git}" -C "${_repo}" ${_git_args}
        RESULT_VARIABLE _rc ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        _fail("could not prepare the fixture checkout (git ${_git_args}): ${_err}")
    endif()
endforeach()
function(_run_unclassified name)
    file(WRITE "${FIXTURE_DIR}/${name}.cmake"
        "cmake_minimum_required(VERSION 3.24)\n"
        "set(PULP_UI_FROM_VELLUM_IN_TREE ON)\n"
        "set(PROJECT_SOURCE_DIR \"${_repo}\")\n"
        "include(\"${_module}\")\n"
        "pulp_example_subdirectory(${name})\n"
        "message(STATUS \"configure went on past ${name}\")\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -P "${FIXTURE_DIR}/${name}.cmake"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _report "${_out}${_err}")
    set(_rc "${_rc}" PARENT_SCOPE)
    set(_report "${_report}" PARENT_SCOPE)
endfunction()
_run_unclassified(tracked-new)
if(_rc EQUAL 0 OR NOT _report MATCHES "examples/tracked-new is not classified")
    _fail("a tracked unclassified example did not stop configure: ${_report}")
endif()
_run_unclassified(local-only)
if(NOT _rc EQUAL 0 OR NOT _report MATCHES "examples/local-only is untracked and not classified"
        OR NOT _report MATCHES "configure went on past local-only")
    _fail("an untracked unclassified example was not left out with a status line: ${_report}")
endif()

# A manifest-only edit re-runs configure on the next build: the selection
# registers the manifest as a configure input. A fixture project in the
# checkout above counts its configures. It is built with the parent build's
# generator and build tool (GENERATOR, MAKE_PROGRAM), so it runs wherever the
# parent builds; run by hand without them, it uses CMake's default generator.
set(_generator_args "")
if(GENERATOR)
    list(APPEND _generator_args -G "${GENERATOR}")
endif()
if(MAKE_PROGRAM)
    list(APPEND _generator_args "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()
file(WRITE "${_repo}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.24)\nproject(ManifestReconfigure NONE)\n"
    "set(PULP_UI_FROM_VELLUM_IN_TREE ON)\n"
    "include(\"${_module}\")\n"
    "file(APPEND \"\${CMAKE_BINARY_DIR}/configures.txt\" \"x\")\n")
set(_reconf "${FIXTURE_DIR}/reconfigure-build")
file(REMOVE_RECURSE "${_reconf}")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_repo}" -B "${_reconf}" ${_generator_args}
    RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    _fail("the reconfigure fixture did not configure: ${_err}")
endif()
# The baseline build must succeed, so the second build measures only the
# manifest edit.
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_reconf}" RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    _fail("the reconfigure fixture's baseline build failed: ${_out}${_err}")
endif()
file(READ "${_reconf}/configures.txt" _before)
file(APPEND "${_repo}/docs/status/examples-manifest.json" "\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_reconf}" RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
file(READ "${_reconf}/configures.txt" _after)
string(LENGTH "${_before}" _before_count)
string(LENGTH "${_after}" _after_count)
if(NOT _rc EQUAL 0 OR NOT _after_count GREATER _before_count)
    _fail("a manifest-only edit did not re-run configure on the next build "
        "(configures ${_before_count} -> ${_after_count}): ${_out}${_err}")
endif()

list(LENGTH _skip _skip_count)
list(LENGTH _added_skipped _added_skipped_count)
message(STATUS "examples-vellum-mode: ${_skip_count} non-retained examples skipped, "
    "${_added_skipped_count} of the ${_added_count} examples/CMakeLists.txt adds; ok")
