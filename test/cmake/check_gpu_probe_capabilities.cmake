# The GPU probe model's callable flags follow the recipe implementations that
# are built: GPU off publishes every recipe as unavailable; the in-tree Vellum
# UI mode with the GPU on builds the compute and STFT recipes but not the
# renderer ones (renderer3d, Three.js); a default GPU build publishes what its
# options allow.
#   cmake -DMODULE=<PulpGpuProbeCapabilities.cmake> -P check_gpu_probe_capabilities.cmake
# With -DDEFINITIONS=<the model target's definitions, comma-separated> and the
# build's settings it checks the configured target instead.
cmake_minimum_required(VERSION 3.24)
if(NOT MODULE)
    message(FATAL_ERROR "MODULE is required")
endif()
include("${MODULE}")

# Configured mode: the probe model target's actual INTERFACE_COMPILE_DEFINITIONS
# (passed in as DEFINITIONS) must carry exactly the flags the predicate gives for
# this build's own settings, so the target's wiring is checked, not only the
# function.
if(DEFINED DEFINITIONS)
    pulp_gpu_probe_capabilities(_native _gpu _renderer3d _threejs)
    set(_expected
        "PULP_GPU_PROBE_GPU_CALLABLE=${_gpu}"
        "PULP_GPU_PROBE_RENDERER3D_CALLABLE=${_renderer3d}"
        "PULP_GPU_PROBE_THREEJS_CALLABLE=${_threejs}")
    string(REPLACE "," ";" _defs "${DEFINITIONS}")
    set(_actual "")
    foreach(_def IN LISTS _defs)
        if(_def MATCHES "^PULP_GPU_PROBE_[A-Z0-9_]+_CALLABLE=")
            list(APPEND _actual "${_def}")
        endif()
    endforeach()
    list(SORT _expected)
    list(SORT _actual)
    if(NOT "${_actual}" STREQUAL "${_expected}")
        message(FATAL_ERROR "gpu-probe-capabilities: pulp-tool-gpu-probe-model defines "
            "'${_actual}', the predicate gives '${_expected}' for this build")
    endif()
    message(STATUS "gpu-probe-capabilities: the probe model target carries ${_expected}")
    return()
endif()
# <name>|GPU|in-tree mode|scene3d|js|threejs|engine|expected native gpu renderer3d threejs
set(_cases
    "default-gpu-on|ON|OFF|ON|ON|ON|v8|1 1 1 1"
    "default-gpu-on-quickjs|ON|OFF|ON|ON|ON|quickjs|1 1 1 0"
    "default-gpu-on-no-scene3d|ON|OFF|OFF|ON|ON|v8|1 1 0 1"
    "gpu-off|OFF|OFF|ON|ON|ON|v8|0 0 0 0"
    "vellum-mode-gpu-on|ON|ON|ON|ON|ON|v8|0 1 0 0"
    "vellum-mode-gpu-off|OFF|ON|ON|ON|ON|v8|0 0 0 0")
foreach(_case IN LISTS _cases)
    string(REPLACE "|" ";" _f "${_case}")
    list(GET _f 0 _name)
    list(GET _f 1 PULP_ENABLE_GPU)
    list(GET _f 2 PULP_UI_FROM_VELLUM_IN_TREE)
    list(GET _f 3 PULP_ENABLE_SCENE3D)
    list(GET _f 4 PULP_ENABLE_JS)
    list(GET _f 5 PULP_HAS_THREEJS)
    list(GET _f 6 PULP_JS_ENGINE)
    list(GET _f 7 _expected)
    pulp_gpu_probe_capabilities(_native _gpu _renderer3d _threejs)
    set(_got "${_native} ${_gpu} ${_renderer3d} ${_threejs}")
    if(NOT _got STREQUAL _expected)
        message(FATAL_ERROR "gpu-probe-capabilities: ${_name}: native gpu renderer3d threejs "
            "= ${_got}, expected ${_expected}")
    endif()
endforeach()
message(STATUS "gpu-probe-capabilities: ok")
