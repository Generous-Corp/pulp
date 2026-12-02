// The decision behind pulp::test::gpu_unavailable(): when a GPU test may skip
// for lack of a GPU, and the line it prints, for every case including a
// virtual machine's paravirtual device, on any host.

#include "support/gpu_device_expectation.hpp"

#include <catch2/catch_test_macros.hpp>

using pulp::test::decide_gpu_expectation;
using pulp::test::GpuDeviceFacts;
using pulp::test::GpuExpectationEnv;

TEST_CASE("A real GPU device is expected", "[gpu][test-oracle]") {
    const auto d = decide_gpu_expectation({.has_device = true, .name = "Apple M5 Max"}, {});
    CHECK(d.expected);
    CHECK(d.summary == "GPU expected=true (Apple M5 Max)");
}

TEST_CASE("No OS GPU device is not expected", "[gpu][test-oracle]") {
    const auto d = decide_gpu_expectation({}, {});
    CHECK_FALSE(d.expected);
    CHECK(d.summary == "GPU expected=false (the OS reports no GPU device)");
}

TEST_CASE("A paravirtual device is not expected unless the lane requires an adapter",
          "[gpu][test-oracle]") {
    const GpuDeviceFacts vm{.has_device = true, .name = "Apple Paravirtual device",
                            .paravirtual = true};
    const auto unmeasured = decide_gpu_expectation(vm, {});
    CHECK_FALSE(unmeasured.expected);
    CHECK(unmeasured.summary.rfind("GPU expected=false (paravirtual, unmeasured)", 0) == 0);

    const auto required = decide_gpu_expectation(vm, {.require_adapter = true});
    CHECK(required.expected);
    CHECK(required.summary == "GPU expected=true (Apple Paravirtual device)");
}

TEST_CASE("A requested software adapter or forced GPU-audio state is not expected",
          "[gpu][test-oracle]") {
    const GpuDeviceFacts real{.has_device = true, .name = "Apple M5 Max"};
    const auto software = decide_gpu_expectation(real, {.software_adapter = true});
    CHECK_FALSE(software.expected);
    CHECK(software.summary.find("PULP_GPU_SOFTWARE_ADAPTER") != std::string::npos);
    const auto forced = decide_gpu_expectation(real, {.gpu_audio_forced = true});
    CHECK_FALSE(forced.expected);
    CHECK(forced.summary.find("PULP_GPU_AUDIO_FORCE") != std::string::npos);
    // An explicit no-GPU run wins over a lane that requires an adapter.
    CHECK_FALSE(decide_gpu_expectation(real, {.require_adapter = true,
                                              .software_adapter = true})
                    .expected);
}
