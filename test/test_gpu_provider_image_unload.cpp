// Several Pulp plug-ins built against one SDK share one copy of Vellum's
// provider library in a host process, and with it one Dawn bootstrap registry
// and one proc-installer slot. A host can unload a plug-in image before it ever
// creates a device (a scan, a reload). Nothing that image registered may point
// into it afterwards: the next plug-in must still get a device, and must not
// call into the unloaded image's code.
//
// This executable links the provider library but not Pulp's device layer, so
// it plays a host that keeps the provider loaded while plug-in images come and
// go. A crash here is the failure this test exists to catch.
//
// macOS never unloads an image that holds thread-local variables or
// Objective-C metadata. The stand-in plug-in images carry neither (the device
// layer keeps none of its own), so the first one really leaves the process;
// the test checks that it did before loading the second.

#include "support/gpu_device_expectation.hpp"

#include <catch2/catch_test_macros.hpp>

#include <dlfcn.h>

namespace {

using ComputeReady = int (*)();

const char* image_a = PULP_TEST_PROVIDER_IMAGE_A;
const char* image_b = PULP_TEST_PROVIDER_IMAGE_B;

} // namespace

TEST_CASE("A Pulp plug-in image unloaded before any device exists leaves nothing behind on "
          "Vellum's provider library",
          "[render][gpu][vellum-provider]") {
    void* first = dlopen(image_a, RTLD_NOW | RTLD_LOCAL);
    INFO((first == nullptr ? dlerror() : ""));
    REQUIRE(first != nullptr);
    REQUIRE(dlclose(first) == 0);
    // The first image really left the process, so anything that still pointed
    // into it would now point at unmapped memory.
    REQUIRE(dlopen(image_a, RTLD_NOW | RTLD_NOLOAD) == nullptr);

    void* second = dlopen(image_b, RTLD_NOW | RTLD_LOCAL);
    INFO((second == nullptr ? dlerror() : ""));
    REQUIRE(second != nullptr);
    const auto ready =
        reinterpret_cast<ComputeReady>(dlsym(second, "pulp_test_image_compute_ready"));
    REQUIRE(ready != nullptr);
    const int result = ready();
    dlclose(second);
    if (result != 1)
        pulp::test::gpu_unavailable("the second plug-in image's GpuCompute found no device");
}
