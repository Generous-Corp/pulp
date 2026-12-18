// A stand-in for a Pulp plug-in image on Vellum's provider library: a loadable
// module that links Pulp's GPU device layer, as every Pulp plug-in does. One
// entry point announces an instance of its plug-in, as a format adapter does
// when a host creates one; the other creates a standalone GpuCompute the way a
// plug-in's prepare() would. The host test builds it twice, as two images with
// different bundle identifiers.

#include <pulp/render/gpu_compute.hpp>
#include <pulp/runtime/plugin_instance_hooks.hpp>

extern "C" __attribute__((visibility("default"))) void pulp_test_image_announce_instance() {
    // The bundle identifier lives in this image's own constant data.
    pulp::runtime::notify_plugin_instance_created(PULP_TEST_IMAGE_BUNDLE);
}

extern "C" __attribute__((visibility("default"))) int pulp_test_image_compute_ready() {
    auto compute = pulp::render::GpuCompute::create();
    if (compute == nullptr || !compute->initialize_standalone())
        return 0;
    return compute->device_lost() ? 0 : 1;
}
