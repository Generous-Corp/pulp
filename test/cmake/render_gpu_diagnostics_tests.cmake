# GPU-diagnostics sink and Skia log-bridge registrations.
# Included by test/cmake/render_gpu_tests.cmake; keep related registrations here.

# Creates no GPU device, so it deliberately stays outside the pulp_gpu
# RESOURCE_LOCK that serializes the device-owning suites.
add_executable(pulp-test-gpu-diagnostics test_gpu_diagnostics.cpp)
target_link_libraries(pulp-test-gpu-diagnostics PRIVATE
    pulp::gpu-compute Catch2::Catch2WithMain)
if(PULP_UI_FROM_VELLUM_IN_TREE AND PULP_HAS_GPU_RUNTIME)
    # Skia is the provider library's there (core/render/CMakeLists.txt), which
    # keeps SkLogHandler internal and installs its own log bridge: the Skia
    # handler cases compile out.
    target_compile_definitions(pulp-test-gpu-diagnostics PRIVATE PULP_TEST_SKIA_IN_PROVIDER=1)
elseif(PULP_HAS_SKIA)
    # The forwarding case calls SkLogHandler::onLog directly, so it needs the
    # Skia headers even though pulp::gpu-compute carries Skia privately.
    target_compile_definitions(pulp-test-gpu-diagnostics PRIVATE PULP_HAS_SKIA=1)
    target_include_directories(pulp-test-gpu-diagnostics PRIVATE ${SKIA_INCLUDE_DIRS})
endif()
catch_discover_tests(pulp-test-gpu-diagnostics)
