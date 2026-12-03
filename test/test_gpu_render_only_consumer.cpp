// A consumer that reaches the GPU through Pulp::render alone, with no
// Pulp::gpu-device, Pulp::gpu-compute or GPU audio in its link, as a GPU test
// in a downstream product does. On Vellum's provider library Dawn's proc table
// is left to the host, so it gets a device only because Pulp::render carries
// the device layer that registers the provider's bootstrap.

#include "support/gpu_device_expectation.hpp"

#include <pulp/render/gpu_compute.hpp>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("A GpuCompute reached through Pulp::render alone gets a device on Vellum's provider "
          "library",
          "[render][gpu][compute][vellum-provider]") {
    auto compute = pulp::render::GpuCompute::create();
    REQUIRE(compute != nullptr);
    if (!compute->initialize_standalone())
        pulp::test::gpu_unavailable("GpuCompute::initialize_standalone() found no device");
    CHECK_FALSE(compute->device_lost());
}
