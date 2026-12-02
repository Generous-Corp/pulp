# Which examples a tree with the UI from Vellum in tree builds.
#
# PULP_UI_FROM_VELLUM_IN_TREE leaves Pulp's view, render and canvas
# directories out, so an example that links or includes those layers cannot
# build there. docs/status/examples-manifest.json classes every examples/
# directory; only the audio-only ones are added in that tree, and the others
# wait for their port (moves-to-vellum), stay out on their platform
# (quarantined), or are gone (deleted).

# Sets `out_known` to every example the manifest classes and `out_skip` to the
# ones a Vellum-UI tree leaves out, and defines PULP_EXAMPLE_CLASS_<name> for
# each skipped one. Reads `manifest`, and registers it as a configure input of
# the calling directory, so an edit to it re-runs configure on the next build
# and the selection never goes stale.
function(pulp_examples_vellum_mode_selection manifest out_known out_skip)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${manifest}")
    file(READ "${manifest}" _doc)
    string(JSON _examples ERROR_VARIABLE _error GET "${_doc}" examples)
    if(_error)
        message(FATAL_ERROR "${manifest}: no 'examples' object (${_error})")
    endif()
    string(JSON _count LENGTH "${_examples}")
    set(_known "")
    set(_skip "")
    if(_count GREATER 0)
        math(EXPR _last "${_count} - 1")
        foreach(_index RANGE ${_last})
            string(JSON _name MEMBER "${_examples}" ${_index})
            string(JSON _class GET "${_examples}" "${_name}" class)
            list(APPEND _known "${_name}")
            if(NOT _class STREQUAL "audio-only")
                list(APPEND _skip "${_name}")
                set(PULP_EXAMPLE_CLASS_${_name} "${_class}" PARENT_SCOPE)
            endif()
        endforeach()
    endif()
    set(${out_known} "${_known}" PARENT_SCOPE)
    set(${out_skip} "${_skip}" PARENT_SCOPE)
endfunction()

# Whether git tracks any file under examples/`dir` in PROJECT_SOURCE_DIR.
# Sets `out` to TRUE, FALSE, or UNKNOWN when git cannot answer.
function(_pulp_example_tracked dir out)
    find_package(Git QUIET)
    set(_answer UNKNOWN)
    if(GIT_EXECUTABLE)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${PROJECT_SOURCE_DIR}"
                ls-files -- "examples/${dir}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _files ERROR_QUIET)
        if(_rc EQUAL 0)
            if(_files)
                set(_answer TRUE)
            else()
                set(_answer FALSE)
            endif()
        endif()
    endif()
    set(${out} "${_answer}" PARENT_SCOPE)
endfunction()

# Adds the example in `dir` (an examples/ directory name, plus any further
# add_subdirectory arguments), or, in a Vellum-UI tree, records it as left out
# when the manifest does not class it audio-only. A tracked example the
# manifest does not know stops configure there, so a new example cannot slip
# past the selection; an untracked one (a gitignored local-only example) has
# no manifest entry by design and is left out with a status line. A macro, so
# the example is added in the calling directory's scope exactly as
# add_subdirectory() would add it.
macro(pulp_example_subdirectory dir)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        set(_pulp_example_unclassified_local FALSE)
        if(NOT "${dir}" IN_LIST _PULP_EXAMPLES_KNOWN)
            _pulp_example_tracked("${dir}" _pulp_example_is_tracked)
            if(NOT _pulp_example_is_tracked STREQUAL "FALSE")
                message(FATAL_ERROR
                    "examples/${dir} is not classified in docs/status/examples-manifest.json, "
                    "so a tree with the UI from Vellum cannot tell whether to build it")
            endif()
            message(STATUS
                "PULP_UI_FROM_VELLUM_IN_TREE: examples/${dir} is untracked and not "
                "classified in docs/status/examples-manifest.json; left out")
            set(_pulp_example_unclassified_local TRUE)
        endif()
        if(_pulp_example_unclassified_local)
            # Left out above.
        elseif("${dir}" IN_LIST _PULP_EXAMPLES_SKIP)
            list(APPEND _PULP_EXAMPLES_LEFT_OUT "${dir} (${PULP_EXAMPLE_CLASS_${dir}})")
        else()
            set_property(DIRECTORY APPEND PROPERTY PULP_EXAMPLES_SELECTED
                "${CMAKE_CURRENT_SOURCE_DIR}/${dir}")
            add_subdirectory(${dir} ${ARGN})
        endif()
    else()
        set_property(DIRECTORY APPEND PROPERTY PULP_EXAMPLES_SELECTED
            "${CMAKE_CURRENT_SOURCE_DIR}/${dir}")
        add_subdirectory(${dir} ${ARGN})
    endif()
endmacro()

# Run when the including directory finishes (deferred below, so an
# add_subdirectory() anywhere in the file, even after everything else, is
# seen): every examples/ subdirectory CMake actually added there (the
# directory's own SUBDIRECTORIES property, whatever spelling the call used)
# must have come through pulp_example_subdirectory(), so no example bypasses
# the selection.
function(pulp_examples_check_selection)
    get_property(_added DIRECTORY PROPERTY SUBDIRECTORIES)
    get_property(_selected DIRECTORY PROPERTY PULP_EXAMPLES_SELECTED)
    set(_bypassed "")
    foreach(_dir IN LISTS _added)
        # Only examples/ directories are examples; an integration's demo added
        # from its own tree is not one the manifest classes.
        cmake_path(IS_PREFIX CMAKE_CURRENT_SOURCE_DIR "${_dir}" NORMALIZE _under)
        if(_under AND NOT _dir IN_LIST _selected)
            file(RELATIVE_PATH _rel "${CMAKE_CURRENT_SOURCE_DIR}" "${_dir}")
            list(APPEND _bypassed "${_rel}")
        endif()
    endforeach()
    if(_bypassed)
        list(JOIN _bypassed ", " _text)
        message(FATAL_ERROR
            "examples/CMakeLists.txt adds ${_text} with add_subdirectory(); add "
            "examples through pulp_example_subdirectory() so the Vellum-UI "
            "selection sees them")
    endif()
endfunction()

# Called after the last pulp_example_subdirectory(): one warning that names
# every example the Vellum-UI tree left out, with its class.
function(pulp_examples_report_vellum_mode)
    if(PULP_UI_FROM_VELLUM_IN_TREE AND _PULP_EXAMPLES_LEFT_OUT)
        list(LENGTH _PULP_EXAMPLES_LEFT_OUT _count)
        list(JOIN _PULP_EXAMPLES_LEFT_OUT ", " _text)
        message(WARNING
            "PULP_UI_FROM_VELLUM_IN_TREE: ${_count} examples are left out because "
            "docs/status/examples-manifest.json does not class them audio-only "
            "(they link Pulp's view, render or canvas layers, which this tree does "
            "not build): ${_text}")
    endif()
endfunction()

# Scheduled once per including directory; a cmake -P script has no directory
# to finish, so nothing is deferred there.
get_property(_pulp_examples_check_deferred DIRECTORY PROPERTY PULP_EXAMPLES_CHECK_DEFERRED)
if(NOT CMAKE_SCRIPT_MODE_FILE AND NOT _pulp_examples_check_deferred)
    set_property(DIRECTORY PROPERTY PULP_EXAMPLES_CHECK_DEFERRED TRUE)
    cmake_language(DEFER CALL pulp_examples_check_selection)
endif()
unset(_pulp_examples_check_deferred)

if(PULP_UI_FROM_VELLUM_IN_TREE)
    pulp_examples_vellum_mode_selection(
        "${PROJECT_SOURCE_DIR}/docs/status/examples-manifest.json"
        _PULP_EXAMPLES_KNOWN _PULP_EXAMPLES_SKIP)
endif()
set(_PULP_EXAMPLES_LEFT_OUT "")
