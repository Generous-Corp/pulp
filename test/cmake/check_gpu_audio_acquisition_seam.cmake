# Fails when GPU-audio code obtains a GPU device anywhere but the places that
# apply the force seam (PULP_GPU_AUDIO_FORCE / ScopedGpuAudioForce). A device
# created elsewhere would silently bypass the force and leave the CPU fallback
# untested under it.
#
#   - GpuCompute::create( and initialize_standalone( belong only to
#     detail/gpu_compute_acquisition.cpp (detail::acquire_compute()).
#   - initialize_from_device( and initialize_from_surface( belong nowhere in
#     GPU audio: a lent device comes in already initialized, through
#     acquire_compute(leased).
#   - Raw Dawn device creation (RequestDevice( / CreateDevice() belongs only to
#     detail/dawn_shared_io_provider.cpp, which must call acquisition_blocked(.
#
#   cmake -DSOURCE_DIR=<repo>/core/gpu_audio/src
#         -DINCLUDE_DIR=<repo>/core/gpu_audio/include
#         -P check_gpu_audio_acquisition_seam.cmake

foreach(_dir SOURCE_DIR INCLUDE_DIR)
    if(NOT IS_DIRECTORY "${${_dir}}")
        message(FATAL_ERROR "GPU-audio ${_dir} not found: ${${_dir}}")
    endif()
endforeach()

set(_helper "${SOURCE_DIR}/detail/gpu_compute_acquisition.cpp")
set(_dawn "${SOURCE_DIR}/detail/dawn_shared_io_provider.cpp")

# The patterns are built from a suffix list: a literal source glob here would
# read to dead_test_guard.py as a reference to every test source in the tree.
set(_patterns "")
foreach(_root "${SOURCE_DIR}" "${INCLUDE_DIR}")
    foreach(_suffix cpp mm hpp h)
        list(APPEND _patterns "${_root}/*.${_suffix}")
    endforeach()
endforeach()
file(GLOB_RECURSE _sources ${_patterns})

# Controls: each allowed creator must be in the scan and must still contain
# the call it is allowed to make. If not, the glob or a pattern is broken and
# every absence check below would pass vacuously.
function(_require_contains file needle)
    list(FIND _sources "${file}" _index)
    if(_index EQUAL -1)
        message(FATAL_ERROR "the scan did not find ${file}; cannot trust an empty result")
    endif()
    file(READ "${file}" _text)
    string(FIND "${_text}" "${needle}" _hit)
    if(_hit EQUAL -1)
        message(FATAL_ERROR
            "${file} no longer contains `${needle}`; the check cannot tell a clean tree "
            "from a broken pattern")
    endif()
endfunction()
set(_sources "${_sources}")
_require_contains("${_helper}" "GpuCompute::create(")
_require_contains("${_helper}" "initialize_standalone(")
_require_contains("${_dawn}" "RequestDevice(")
# The Dawn provider must apply the force before creating its device.
_require_contains("${_dawn}" "acquisition_blocked(")

# <regex>|<the one file allowed to match, or NONE>
set(_rules
    "GpuCompute::create\\(|${_helper}"
    "initialize_standalone\\(|${_helper}"
    "initialize_from_device\\(|NONE"
    "initialize_from_surface\\(|NONE"
    "RequestDevice\\(|${_dawn}"
    "CreateDevice\\(|${_dawn}")

list(LENGTH _sources _count)
set(_violations "")
foreach(_source IN LISTS _sources)
    foreach(_rule IN LISTS _rules)
        string(FIND "${_rule}" "|" _bar REVERSE)
        string(SUBSTRING "${_rule}" 0 ${_bar} _regex)
        math(EXPR _after "${_bar} + 1")
        string(SUBSTRING "${_rule}" ${_after} -1 _allowed)
        if(_source STREQUAL _allowed)
            continue()
        endif()
        file(STRINGS "${_source}" _hits REGEX "${_regex}")
        foreach(_line IN LISTS _hits)
            string(STRIP "${_line}" _line)
            # Comments may name the call they forbid.
            if(_line MATCHES "^//" OR _line MATCHES "^\\*" OR _line MATCHES "^/\\*")
                continue()
            endif()
            list(APPEND _violations "${_source}: ${_line}")
        endforeach()
    endforeach()
endforeach()

if(_violations)
    list(JOIN _violations "\n  " _report)
    message(FATAL_ERROR
        "GPU-audio device acquisition outside its seam; route an owned or lent "
        "GpuCompute through detail::acquire_compute(), and a Dawn device through a "
        "path that checks detail::acquisition_blocked():\n  ${_report}")
endif()
message(STATUS "gpu-audio acquisition seam: ${_count} files scanned, every device creator is allowed")
