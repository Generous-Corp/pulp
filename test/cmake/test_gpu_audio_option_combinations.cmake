# pulp_gpu_audio_check_option_combinations() refuses the exact-provider proof in
# a Vellum-UI tree without the Dawn shared-I/O provider, and only there. Each
# case runs the check in its own cmake -P, since a refusal ends the process.
#   -DPULP_SOURCE_DIR  the source tree
#   -DFIXTURE_DIR      a scratch directory
foreach(_input PULP_SOURCE_DIR FIXTURE_DIR)
    if(NOT ${_input})
        message(FATAL_ERROR "${_input} is required")
    endif()
endforeach()
file(MAKE_DIRECTORY "${FIXTURE_DIR}")
# proof|vellum-ui|shared-io|expected
set(_cases
    "ON|ON|OFF|refused"
    "ON|ON|ON|accepted"
    "ON|OFF|OFF|accepted"
    "OFF|ON|OFF|accepted")
foreach(_case IN LISTS _cases)
    string(REPLACE "|" ";" _f "${_case}")
    list(GET _f 0 _proof)
    list(GET _f 1 _mode)
    list(GET _f 2 _shared)
    list(GET _f 3 _want)
    set(_script "${FIXTURE_DIR}/case-${_proof}-${_mode}-${_shared}.cmake")
    file(WRITE "${_script}"
        "set(PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF ${_proof})\n"
        "set(PULP_UI_FROM_VELLUM_IN_TREE ${_mode})\n"
        "set(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO ${_shared})\n"
        "include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpGpuAudioProviderIdentity.cmake\")\n"
        "pulp_gpu_audio_check_option_combinations()\n"
        "message(STATUS \"combination accepted\")\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -P "${_script}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_want STREQUAL "refused")
        if(_rc EQUAL 0 OR NOT _err MATCHES "PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF needs the Dawn shared-I/O provider")
            message(FATAL_ERROR "proof=${_proof} vellum-ui=${_mode} shared-io=${_shared}: not refused:\n${_out}${_err}")
        endif()
    elseif(NOT _rc EQUAL 0 OR NOT _out MATCHES "combination accepted")
        message(FATAL_ERROR "proof=${_proof} vellum-ui=${_mode} shared-io=${_shared}: refused:\n${_out}${_err}")
    endif()
    message(STATUS "gpu-audio options: proof=${_proof} vellum-ui=${_mode} shared-io=${_shared} ${_want}")
endforeach()
