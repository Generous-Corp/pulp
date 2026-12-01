file(READ "${CMAKE_SOURCE_DIR}/docs/status/gpu-recipes.yaml"
    PULP_GPU_RECIPE_CATALOG_JSON)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/docs/status/gpu-recipes.yaml")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(
    "${CMAKE_SOURCE_DIR}/tools/cli/gpu_recipe_catalog_data.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/gpu_probe_recipe_catalog_data.h"
    @ONLY)

add_library(pulp-tool-gpu-probe-model STATIC
    src/probe_result.cpp
    src/probe_result_json.cpp)
add_library(pulp::tool-gpu-probe-model ALIAS pulp-tool-gpu-probe-model)
target_compile_features(pulp-tool-gpu-probe-model PUBLIC cxx_std_20)
target_include_directories(pulp-tool-gpu-probe-model
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE
        $<BUILD_INTERFACE:${choc_SOURCE_DIR}>
        # Header-only use of pulp/runtime/safe_relative_path.hpp; the model
        # library stays free of a pulp::runtime link.
        "${CMAKE_SOURCE_DIR}/core/runtime/include"
        "${CMAKE_CURRENT_BINARY_DIR}/generated")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/PulpGpuProbeCapabilities.cmake")
pulp_gpu_probe_capabilities(_pulp_gpu_probe_native _pulp_gpu_probe_gpu_callable
    _pulp_gpu_probe_renderer3d_callable _pulp_gpu_probe_threejs_callable)
target_compile_definitions(pulp-tool-gpu-probe-model PUBLIC
    PULP_GPU_PROBE_GPU_CALLABLE=${_pulp_gpu_probe_gpu_callable}
    PULP_GPU_PROBE_RENDERER3D_CALLABLE=${_pulp_gpu_probe_renderer3d_callable}
    PULP_GPU_PROBE_THREEJS_CALLABLE=${_pulp_gpu_probe_threejs_callable})

# The compute and STFT recipes need only the GPU device layer and GPU audio,
# so they build wherever the GPU is on, the in-tree Vellum UI mode included.
if(_pulp_gpu_probe_gpu_callable)
    add_library(pulp-tool-gpu-compute-recipes STATIC
        src/compute_recipes.cpp)
    add_library(pulp::tool-gpu-compute-recipes ALIAS pulp-tool-gpu-compute-recipes)
    target_compile_features(pulp-tool-gpu-compute-recipes PUBLIC cxx_std_20)
    target_compile_definitions(pulp-tool-gpu-compute-recipes PRIVATE
        PULP_GPU_PROBE_NATIVE_TEST_FAULTS=$<BOOL:${PULP_BUILD_TESTS}>)
    target_link_libraries(pulp-tool-gpu-compute-recipes
        PUBLIC pulp::tool-gpu-probe-model
        PRIVATE pulp::gpu-audio pulp::gpu-device pulp::signal pulp::runtime)
endif()

# The renderer recipes, built under the same predicate the callable flags above
# come from (see PulpGpuProbeCapabilities.cmake).
if(_pulp_gpu_probe_native)
    if(UNIX AND NOT EMSCRIPTEN)
        add_library(pulp-tool-gpu-dpr-measurement STATIC
            src/dpr_measurement.cpp
            src/dpr_measurement_session.cpp)
        target_compile_features(pulp-tool-gpu-dpr-measurement PUBLIC cxx_std_20)
        target_include_directories(pulp-tool-gpu-dpr-measurement
            PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            PRIVATE $<BUILD_INTERFACE:${choc_SOURCE_DIR}>)
        target_link_libraries(pulp-tool-gpu-dpr-measurement
            PUBLIC pulp::render pulp::runtime pulp::state pulp::view)
        if(PULP_HAS_THREEJS)
            file(SHA256 "${threejs_SOURCE_DIR}/build/three.webgpu.js"
                PULP_DPR_THREEJS_WEBGPU_SHA256)
            file(SHA256 "${threejs_SOURCE_DIR}/build/three.core.js"
                PULP_DPR_THREEJS_CORE_SHA256)
            target_compile_definitions(pulp-tool-gpu-dpr-measurement PRIVATE
                PULP_DPR_HAS_THREEJS=1
                PULP_DPR_THREEJS_SOURCE_DIR="${threejs_SOURCE_DIR}"
                PULP_DPR_THREEJS_WEBGPU_SHA256="${PULP_DPR_THREEJS_WEBGPU_SHA256}"
                PULP_DPR_THREEJS_CORE_SHA256="${PULP_DPR_THREEJS_CORE_SHA256}")
        else()
            target_compile_definitions(pulp-tool-gpu-dpr-measurement PRIVATE
                PULP_DPR_HAS_THREEJS=0)
        endif()

        add_executable(pulp-gpu-dpr-native-measurement EXCLUDE_FROM_ALL
            src/dpr_measurement_main.cpp)
        target_link_libraries(pulp-gpu-dpr-native-measurement PRIVATE
            pulp-tool-gpu-dpr-measurement)
    endif()

    file(SHA256 "${CMAKE_SOURCE_DIR}/core/render/src/renderer3d.cpp"
        PULP_RENDERER3D_TRANSLATION_UNIT_SHA256)
    file(READ "${CMAKE_SOURCE_DIR}/test/fixtures/scene3d/renderer3d-goldens.json"
        PULP_RENDERER3D_GOLDENS_JSON)
    string(JSON PULP_RENDERER3D_METAL_FINGERPRINT GET
        "${PULP_RENDERER3D_GOLDENS_JSON}" entries 0 fingerprint)
    configure_file(src/renderer3d_oracle.hpp.in
        ${CMAKE_CURRENT_BINARY_DIR}/generated/renderer3d_oracle.hpp @ONLY)

    add_library(pulp-tool-gpu-probe-recipes STATIC
        src/native_recipes.cpp)
    add_library(pulp::tool-gpu-probe-recipes ALIAS pulp-tool-gpu-probe-recipes)
    target_compile_features(pulp-tool-gpu-probe-recipes PUBLIC cxx_std_20)
    target_compile_definitions(pulp-tool-gpu-probe-recipes PRIVATE
        PULP_GPU_PROBE_NATIVE_TEST_FAULTS=$<BOOL:${PULP_BUILD_TESTS}>)
    target_include_directories(pulp-tool-gpu-probe-recipes
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
    target_link_libraries(pulp-tool-gpu-probe-recipes
        PUBLIC pulp::tool-gpu-compute-recipes
        PRIVATE pulp::render pulp::runtime)
    if(PULP_HAS_THREEJS)
        file(SHA256 "${threejs_SOURCE_DIR}/build/three.webgpu.js"
            PULP_GPU_PROBE_THREEJS_WEBGPU_SHA256)
        file(SHA256 "${threejs_SOURCE_DIR}/build/three.core.js"
            PULP_GPU_PROBE_THREEJS_CORE_SHA256)
        target_compile_definitions(pulp-tool-gpu-probe-recipes PRIVATE
            PULP_GPU_PROBE_HAS_THREEJS=1
            PULP_GPU_PROBE_THREEJS_SOURCE_DIR="${threejs_SOURCE_DIR}"
            PULP_GPU_PROBE_THREEJS_WEBGPU_SHA256="${PULP_GPU_PROBE_THREEJS_WEBGPU_SHA256}"
            PULP_GPU_PROBE_THREEJS_CORE_SHA256="${PULP_GPU_PROBE_THREEJS_CORE_SHA256}")
        target_link_libraries(pulp-tool-gpu-probe-recipes PRIVATE pulp::view pulp::state)
    else()
        target_compile_definitions(pulp-tool-gpu-probe-recipes PRIVATE
            PULP_GPU_PROBE_HAS_THREEJS=0)
    endif()
    if(PULP_ENABLE_SCENE3D)
        target_link_libraries(pulp-tool-gpu-probe-recipes PRIVATE pulp::scene)
    endif()

    if(PULP_ENABLE_SCENE3D)
        add_executable(pulp-gpu-probe-native-acceptance EXCLUDE_FROM_ALL
            src/native_acceptance.cpp)
        target_link_libraries(pulp-gpu-probe-native-acceptance PRIVATE
            pulp::tool-gpu-probe-recipes)
    endif()

    add_executable(pulp-gpu-probe-stft-native-acceptance EXCLUDE_FROM_ALL
        src/stft_native_acceptance.cpp)
    target_link_libraries(pulp-gpu-probe-stft-native-acceptance PRIVATE
        pulp::tool-gpu-probe-recipes)
endif()

# Verdict rules of the Vellum-backed adapter probe. No GPU or Vellum types, so
# it builds everywhere; the probe executable itself is in integrations/pulp-vellum.
add_library(pulp-tool-gpu-adapter-probe STATIC src/adapter_probe.cpp)
add_library(pulp::tool-gpu-adapter-probe ALIAS pulp-tool-gpu-adapter-probe)
target_compile_features(pulp-tool-gpu-adapter-probe PUBLIC cxx_std_20)
target_include_directories(pulp-tool-gpu-adapter-probe
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

if(PULP_BUILD_TESTS)
    add_executable(pulp-test-gpu-adapter-probe
        ${CMAKE_SOURCE_DIR}/test/test_gpu_adapter_probe.cpp)
    target_link_libraries(pulp-test-gpu-adapter-probe PRIVATE
        pulp::tool-gpu-adapter-probe Catch2::Catch2WithMain)
    add_test(NAME gpu-adapter-probe COMMAND pulp-test-gpu-adapter-probe)

    add_executable(pulp-test-gpu-probe-result
        ${CMAKE_SOURCE_DIR}/test/test_gpu_probe_result.cpp)
    target_link_libraries(pulp-test-gpu-probe-result PRIVATE
        pulp::tool-gpu-probe-model Catch2::Catch2WithMain)
    add_test(NAME gpu-probe-result COMMAND pulp-test-gpu-probe-result)
    add_test(NAME gpu-probe-capabilities
        COMMAND ${CMAKE_COMMAND}
            -DMODULE=${CMAKE_CURRENT_SOURCE_DIR}/cmake/PulpGpuProbeCapabilities.cmake
            -P ${CMAKE_SOURCE_DIR}/test/cmake/check_gpu_probe_capabilities.cmake)
    set_tests_properties(gpu-probe-capabilities PROPERTIES
        LABELS "gpu;gpu-probe" TIMEOUT 30)
    add_test(NAME gpu-probe-capabilities-configured
        COMMAND ${CMAKE_COMMAND}
            -DMODULE=${CMAKE_CURRENT_SOURCE_DIR}/cmake/PulpGpuProbeCapabilities.cmake
            "-DDEFINITIONS=$<JOIN:$<TARGET_PROPERTY:pulp-tool-gpu-probe-model,INTERFACE_COMPILE_DEFINITIONS>,$<COMMA>>"
            -DPULP_ENABLE_GPU=${PULP_ENABLE_GPU}
            -DPULP_UI_FROM_VELLUM_IN_TREE=${PULP_UI_FROM_VELLUM_IN_TREE}
            -DPULP_ENABLE_SCENE3D=${PULP_ENABLE_SCENE3D}
            -DPULP_ENABLE_JS=${PULP_ENABLE_JS}
            -DPULP_HAS_THREEJS=${PULP_HAS_THREEJS}
            -DPULP_JS_ENGINE=${PULP_JS_ENGINE}
            -P ${CMAKE_SOURCE_DIR}/test/cmake/check_gpu_probe_capabilities.cmake)
    set_tests_properties(gpu-probe-capabilities-configured PROPERTIES
        LABELS "gpu;gpu-probe" TIMEOUT 30)

    # The native probes are not defined in the in-tree Vellum UI mode
    # (_pulp_gpu_probe_native is off there); the mode reports their tests as
    # pending on pulp-tool-gpu-probe-recipes.
    pulp_tests_retired_in_vellum_mode(_pulp_native_probe_tests_retired
        gpu-dpr-native-measurement pulp-test-gpu-probe-native-recipes)

    if(_pulp_gpu_probe_native AND UNIX AND NOT EMSCRIPTEN)
        add_executable(pulp-test-gpu-dpr-native-measurement
            ${CMAKE_SOURCE_DIR}/test/test_gpu_dpr_native_measurement.cpp)
        target_link_libraries(pulp-test-gpu-dpr-native-measurement PRIVATE
            pulp-tool-gpu-dpr-measurement Catch2::Catch2WithMain)
        add_test(NAME gpu-dpr-native-measurement
            COMMAND pulp-test-gpu-dpr-native-measurement)
        pulp_test_spawns(pulp-test-gpu-dpr-native-measurement NONE REASON "forks and runs a temp shell script, nothing the tree builds")
    endif()

    if(_pulp_gpu_probe_native)
        add_executable(pulp-test-gpu-probe-native-recipes
            ${CMAKE_SOURCE_DIR}/test/test_gpu_probe_native_recipes.cpp)
        target_link_libraries(pulp-test-gpu-probe-native-recipes PRIVATE
            pulp::tool-gpu-probe-recipes Catch2::Catch2WithMain)
        add_test(NAME pulp-test-gpu-probe-native-recipes
            COMMAND pulp-test-gpu-probe-native-recipes)
        set_tests_properties(pulp-test-gpu-probe-native-recipes PROPERTIES
            LABELS "gpu;gpu-probe"
            RESOURCE_LOCK pulp_gpu)

    endif()
endif()
