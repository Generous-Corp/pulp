// A stand-in for a Pulp plug-in image on Vellum's provider library: a loadable
// module that links Pulp's GPU device layer, as every Pulp plug-in does, and
// exposes one entry point that creates a standalone GpuCompute the way a
// plug-in's prepare() would. The host test builds it twice, as two images.

#include <pulp/render/gpu_compute.hpp>

extern "C" __attribute__((visibility("default"))) int pulp_test_image_compute_ready() {
    auto compute = pulp::render::GpuCompute::create();
    if (compute == nullptr || !compute->initialize_standalone())
        return 0;
    return compute->device_lost() ? 0 : 1;
}
