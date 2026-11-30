# Fails when a GPU-audio source creates a render::GpuCompute device anywhere but
# the acquisition helper. Every device GPU audio uses must come through
# detail::acquire_compute(), because that is where the force seam
# (PULP_GPU_AUDIO_FORCE / ScopedGpuAudioForce) is applied; a direct
# GpuCompute::create() would silently bypass it and leave the CPU fallback
# untested under the force.
#
#   cmake -DSOURCE_DIR=<repo>/core/gpu_audio/src -P check_gpu_audio_acquisition_seam.cmake

if(NOT IS_DIRECTORY "${SOURCE_DIR}")
    message(FATAL_ERROR "GPU-audio source directory not found: ${SOURCE_DIR}")
endif()

set(_helper "${SOURCE_DIR}/detail/gpu_compute_acquisition.cpp")
# The patterns are built from a suffix list: a literal source glob here would
# read to dead_test_guard.py as a reference to every test source in the tree.
set(_patterns "")
foreach(_suffix cpp mm hpp h)
    list(APPEND _patterns "${SOURCE_DIR}/*.${_suffix}")
endforeach()
file(GLOB_RECURSE _sources ${_patterns})

# Control: the helper itself must call GpuCompute::create(), and the scan must
# see it. If it does not, the glob or the pattern is broken and the absence
# check below would pass vacuously.
list(FIND _sources "${_helper}" _helper_index)
if(_helper_index EQUAL -1)
    message(FATAL_ERROR "the scan did not find ${_helper}; cannot trust an empty result")
endif()
file(READ "${_helper}" _helper_text)
string(FIND "${_helper_text}" "GpuCompute::create(" _helper_hit)
if(_helper_hit EQUAL -1)
    message(FATAL_ERROR
        "${_helper} no longer calls GpuCompute::create(); the check cannot tell a clean "
        "tree from a broken pattern")
endif()

list(LENGTH _sources _count)
set(_violations "")
foreach(_source IN LISTS _sources)
    if(_source STREQUAL _helper)
        continue()
    endif()
    file(STRINGS "${_source}" _hits REGEX "GpuCompute::create\\(")
    foreach(_line IN LISTS _hits)
        string(STRIP "${_line}" _line)
        # Comments may name the call they forbid.
        if(_line MATCHES "^//" OR _line MATCHES "^\\*" OR _line MATCHES "^/\\*")
            continue()
        endif()
        file(RELATIVE_PATH _rel "${SOURCE_DIR}" "${_source}")
        list(APPEND _violations "${_rel}: ${_line}")
    endforeach()
endforeach()

if(_violations)
    list(JOIN _violations "\n  " _report)
    message(FATAL_ERROR
        "GpuCompute::create() outside detail/gpu_compute_acquisition.cpp; route it through "
        "detail::acquire_compute():\n  ${_report}")
endif()
message(STATUS "gpu-audio acquisition seam: ${_count} sources scanned, helper is the only creator")
