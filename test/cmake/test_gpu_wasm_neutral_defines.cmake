# Verify every provider-neutral macro used by the browser GPU DSP sources is
# supplied by the WebAssembly module helper.
set(_wasm_helper "${PULP_SOURCE_DIR}/tools/cmake/PulpGpuWasm.cmake")
if(NOT EXISTS "${_wasm_helper}")
    message(FATAL_ERROR "PulpGpuWasm.cmake is missing: ${_wasm_helper}")
endif()
file(READ "${_wasm_helper}" _wasm_helper_contents)
foreach(_required_define
        "GPU_SOFTWARE_ADAPTER_ENV=\"PULP_GPU_SOFTWARE_ADAPTER\""
        "GPU_LOG_BRIDGE_ENV=\"PULP_GPU_LOG_BRIDGE\"")
    string(FIND "${_wasm_helper_contents}" "${_required_define}" _define_offset)
    if(_define_offset EQUAL -1)
        message(FATAL_ERROR
            "PulpGpuWasm.cmake does not define ${_required_define}")
    endif()
endforeach()
