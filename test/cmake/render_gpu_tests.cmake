# GPU, renderer, probe, and render-loop test registrations.
# Included by test/CMakeLists.txt; keep this file as shared setup plus focused render/GPU includes only.

if(PULP_ENABLE_GPU)
    # Dawn/Metal device creation and blocking readbacks are process-global GPU
    # resources on CI. A named RESOURCE_LOCK serializes every test registered
    # through the GPU manifests so they never contend under parallel ctest — the
    # contention that makes GPU-audio correctness tests (e.g. SpectralStack)
    # intermittently read a stale frame after a 2s readback timeout. It does NOT
    # change any numeric tolerance; it only removes the cross-process GPU race.
    set(PULP_GPU_TEST_DISCOVERY_ARGS PROPERTIES RESOURCE_LOCK pulp_gpu)
    if(WIN32 AND TARGET webgpu)
        list(APPEND PULP_GPU_TEST_DISCOVERY_ARGS
            DISCOVERY_MODE PRE_TEST
            DL_PATHS "$<TARGET_FILE_DIR:webgpu>"
        )
    endif()

    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/render_gpu_surface_tests.cmake")

    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/render_gpu_diagnostics_tests.cmake")

    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/render_gpu_device_closure_tests.cmake")

    # The 3D renderer is part of pulp-render, which the in-tree Vellum UI mode
    # leaves to Vellum; the mode reports both manifests as retired.
    pulp_tests_retired_in_vellum_mode(_pulp_retired
        pulp-test-renderer3d renderer3d-probe-tests)
    if(PULP_ENABLE_SCENE3D AND NOT _pulp_retired)
        include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/renderer3d_core_tests.cmake")
        include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/renderer3d_probe_tests.cmake")
    endif()

    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/render_gpu_compute_pool_tests.cmake")

    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/render_gpu_proc_installer_tests.cmake")

    # Kernel-source seam: read a named pipeline's WGSL, mutate it, and assert the
    # mutation shows up in the convolution output. This is the native mirror of the
    # browser GPU-audio proof — it is what makes "the WGSL is causally upstream of
    # the audio samples" a checked claim in normal CI, where there is no browser.
    # Public API only (no Dawn headers); the cases SKIP when no device is available.
    # It creates its GpuCompute directly, so on Vellum's provider library it
    # bootstraps Dawn itself, as a host would.
    set(_pulp_kernel_override_bootstrap "")
    set(_pulp_kernel_override_defs "")
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        set(_pulp_kernel_override_bootstrap harness/provider_dawn_bootstrap.cpp)
        set(_pulp_kernel_override_defs COMPILE_DEFINITIONS PULP_TEST_DAWN_FROM_PROVIDER=1)
    endif()
    pulp_add_test_suite(pulp-test-gpu-compute-kernel-override
        SOURCES test_gpu_compute_kernel_override.cpp ${_pulp_kernel_override_bootstrap}
        LIBRARIES pulp::gpu-compute pulp-test-gpu-expectation
        ${_pulp_kernel_override_defs}
        DISCOVERY_ARGS ${PULP_GPU_TEST_DISCOVERY_ARGS})
endif()

# The renderer compiles nothing above the render layer, on any platform. Static
# (the Android app shell only reaches a target in an Android configure), so it
# is registered outside the GPU gate.
if(Python3_Interpreter_FOUND)
    add_test(NAME android-surface-runtime-contract
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_android_surface_runtime_contract.py)
    set_tests_properties(android-surface-runtime-contract
        PROPERTIES LABELS "android;render;lifecycle" TIMEOUT 30)

    add_test(NAME render-upward-edge-check
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/render_upward_edge_check.py
                --repo ${CMAKE_SOURCE_DIR})
    add_test(NAME render-upward-edge-check-rules
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_render_upward_edge_check.py)
    set_tests_properties(render-upward-edge-check render-upward-edge-check-rules
        PROPERTIES LABELS "render;link-closure" TIMEOUT 60)
endif()
