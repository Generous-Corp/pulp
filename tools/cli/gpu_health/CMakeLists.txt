add_library(pulp-tool-gpu-health-model STATIC
    src/health_result_json.cpp
    src/health_read_result_json.cpp)
add_library(pulp::tool-gpu-health-model ALIAS pulp-tool-gpu-health-model)
target_compile_features(pulp-tool-gpu-health-model PUBLIC cxx_std_20)
target_include_directories(pulp-tool-gpu-health-model
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        $<BUILD_INTERFACE:${choc_SOURCE_DIR}>)

# The compute probe and the check itself need only the GPU device layer, so
# they build wherever the GPU is on, the in-tree Vellum UI mode included.
if(PULP_ENABLE_GPU AND NOT ANDROID AND NOT IOS AND PROJECT_IS_TOP_LEVEL)
    add_library(pulp-tool-gpu-health-compute STATIC
        src/health_check.cpp)
    add_library(pulp::tool-gpu-health-compute ALIAS pulp-tool-gpu-health-compute)
    target_compile_features(pulp-tool-gpu-health-compute PUBLIC cxx_std_20)
    target_include_directories(pulp-tool-gpu-health-compute
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
    target_link_libraries(pulp-tool-gpu-health-compute
        PUBLIC
            pulp::tool-gpu-health-model
        PRIVATE
            pulp::gpu-device)
    # pulp::gpu-device keeps PULP_HAS_DAWN private. It defines it exactly when
    # PULP_HAS_SKIA (core/render/CMakeLists.txt, the PULP_HAS_SKIA provider
    # loop), because natively Dawn arrives with the Skia slice; mirror that
    # condition so this library never assumes a backend the device lacks.
    if(PULP_HAS_SKIA)
        target_compile_definitions(pulp-tool-gpu-health-compute PRIVATE PULP_HAS_DAWN=1)
    endif()
endif()

# The renderer probes render through Pulp's 2D renderer, which the in-tree
# Vellum UI mode serves from Vellum, so the mode leaves them out.
if(PULP_ENABLE_GPU AND NOT PULP_UI_FROM_VELLUM_IN_TREE AND NOT ANDROID AND NOT IOS
        AND PROJECT_IS_TOP_LEVEL)
    add_library(pulp-tool-gpu-health-probes STATIC
        src/gpu_health.cpp)
    add_library(pulp::tool-gpu-health-probes ALIAS pulp-tool-gpu-health-probes)
    target_compile_features(pulp-tool-gpu-health-probes PUBLIC cxx_std_20)
    target_include_directories(pulp-tool-gpu-health-probes
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
    target_link_libraries(pulp-tool-gpu-health-probes
        PUBLIC
            pulp::tool-gpu-health-compute
        PRIVATE
            pulp::render)
    if(PULP_ENABLE_SCENE3D)
        target_link_libraries(pulp-tool-gpu-health-probes PRIVATE pulp::scene)

        add_executable(pulp-gpu-health-scene3d-acceptance EXCLUDE_FROM_ALL
            ${CMAKE_SOURCE_DIR}/test/gpu_health_scene3d_acceptance.cpp)
        target_link_libraries(pulp-gpu-health-scene3d-acceptance PRIVATE
            pulp::tool-gpu-health-probes)
    endif()
endif()

if(PULP_BUILD_TESTS AND NOT ANDROID AND NOT IOS AND PROJECT_IS_TOP_LEVEL)
    add_executable(pulp-test-gpu-health-result
        ${CMAKE_SOURCE_DIR}/test/test_gpu_health_result.cpp)
    target_link_libraries(pulp-test-gpu-health-result PRIVATE
        pulp::tool-gpu-health-model Catch2::Catch2WithMain)

    add_executable(pulp-test-gpu-health-read-result
        ${CMAKE_SOURCE_DIR}/test/test_gpu_health_read_result.cpp)
    target_link_libraries(pulp-test-gpu-health-read-result PRIVATE
        pulp::tool-gpu-health-model Catch2::Catch2WithMain)

    if(PULP_ENABLE_GPU AND NOT PULP_UI_FROM_VELLUM_IN_TREE)
        add_executable(pulp-test-gpu-health-provider
            ${CMAKE_SOURCE_DIR}/test/test_gpu_health_provider.cpp)
        target_link_libraries(pulp-test-gpu-health-provider PRIVATE
            pulp::tool-gpu-health-probes Catch2::Catch2WithMain)
        if(PULP_ENABLE_SCENE3D)
            target_compile_definitions(pulp-test-gpu-health-provider PRIVATE
                PULP_GPU_HEALTH_REQUIRE_RENDERER3D=1)
        endif()
    endif()
endif()
