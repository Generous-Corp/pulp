file(MAKE_DIRECTORY "${WORK_DIR}")

function(render name plugin expected_exit)
    set(wav "${WORK_DIR}/${name}.wav")
    file(REMOVE "${wav}")
    execute_process(
        COMMAND "${CLI}" audio render --plugin "${plugin}" --id org.pulp.identity.second
            --duration-frames 128 --block 64 --timeout-ms 5000 --out "${wav}" --json ${ARGN}
        RESULT_VARIABLE status OUTPUT_VARIABLE json ERROR_VARIABLE error)
    if(NOT status STREQUAL "${expected_exit}")
        message(FATAL_ERROR "${name}: expected exit ${expected_exit}, got ${status}\n${error}\n${json}")
    endif()
    if(expected_exit EQUAL 0)
        string(JSON frames GET "${json}" frames)
        string(JSON channels GET "${json}" num_channels)
        string(JSON left_peak GET "${json}" channels 0 peak)
        string(JSON right_peak GET "${json}" channels 1 peak)
        if(NOT frames EQUAL 128 OR NOT channels EQUAL 2 OR
           NOT left_peak EQUAL 0.5 OR NOT right_peak EQUAL 0.5)
            message(FATAL_ERROR "${name}: expected a stereo MIDI response\n${json}")
        endif()
    elseif(EXISTS "${wav}" OR NOT error MATCHES "prepare\\(\\) failed")
        message(FATAL_ERROR "${name}: expected a layout refusal before writing a WAV\n${error}")
    endif()
endfunction()

set(note --midi note:60,90,73,100)
render(inferred "${FIXTURE}" 0 ${note})
render(explicit "${FIXTURE}" 0 ${note} --in-channels 0)
file(SHA256 "${WORK_DIR}/inferred.wav" inferred_hash)
file(SHA256 "${WORK_DIR}/explicit.wav" explicit_hash)
if(NOT inferred_hash STREQUAL explicit_hash)
    message(FATAL_ERROR "Inferred and explicit zero input rendered different WAVs")
endif()

render(stereo "${FIXTURE}" 2 ${note} --in-channels 2)
render(stimulus "${FIXTURE}" 2 ${note} --input-signal sine:440)
render(wav-input "${FIXTURE}" 2 ${note} --input "${WORK_DIR}/explicit.wav")

set(empty_bus "${WORK_DIR}/emptybus.clap")
configure_file("${FIXTURE}" "${empty_bus}" COPYONLY)
render(empty-bus "${empty_bus}" 2 ${note})
