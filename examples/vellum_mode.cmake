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
# each skipped one. Reads `manifest`.
function(pulp_examples_vellum_mode_selection manifest out_known out_skip)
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

# Adds the example in `dir` (an examples/ directory name, plus any further
# add_subdirectory arguments), or, in a Vellum-UI tree, records it as left out
# when the manifest does not class it audio-only. An example the manifest does
# not know stops configure there, so a new example cannot slip past the
# selection. A macro, so the example is added in the calling directory's scope
# exactly as add_subdirectory() would add it.
macro(pulp_example_subdirectory dir)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        if(NOT "${dir}" IN_LIST _PULP_EXAMPLES_KNOWN)
            message(FATAL_ERROR
                "examples/${dir} is not classified in docs/status/examples-manifest.json, "
                "so a tree with the UI from Vellum cannot tell whether to build it")
        endif()
        if("${dir}" IN_LIST _PULP_EXAMPLES_SKIP)
            list(APPEND _PULP_EXAMPLES_LEFT_OUT "${dir} (${PULP_EXAMPLE_CLASS_${dir}})")
        else()
            add_subdirectory(${dir} ${ARGN})
        endif()
    else()
        add_subdirectory(${dir} ${ARGN})
    endif()
endmacro()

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

if(PULP_UI_FROM_VELLUM_IN_TREE)
    pulp_examples_vellum_mode_selection(
        "${PROJECT_SOURCE_DIR}/docs/status/examples-manifest.json"
        _PULP_EXAMPLES_KNOWN _PULP_EXAMPLES_SKIP)
endif()
set(_PULP_EXAMPLES_LEFT_OUT "")
