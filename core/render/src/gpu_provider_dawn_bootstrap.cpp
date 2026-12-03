// The GPU device layer's Dawn bootstrap in a Vellum-UI tree.
//
// There the device layer is Vellum's provider library, which leaves Dawn's
// process-global proc table to its host: GpuSurface and GpuCompute run
// gpu_runtime::ensure_dawn_procs() before creating any Dawn object, and it
// fails until a bootstrap or an installer is registered. GpuSurface and
// GpuCompute are the provider's own classes there, so no Pulp code runs on
// their create path; the bootstrap has to be in place before it.
//
// So, as this image loads, it registers the provider's native bootstrap with
// gpu_runtime::register_native_dawn_bootstrap. That is provider code acting on
// provider data: it installs the provider's own Dawn procs and keeps nothing
// that points into this image. The provider library is one image shared by
// every Pulp plug-in built against it, and a plug-in image can be unloaded (a
// DAW scan, a reload), so no Pulp code address is ever stored in the
// provider's process-wide proc-installer slot. Registering sets the proc table
// and creates no Dawn instance or device.
//
// The bootstrap registry accepts the same revision again, and a later bundle
// registration of it is accepted and records the bundle, so every other Pulp
// image, the Vellum editor host or a format adapter registering with its
// plug-in's bundle still succeeds. A host that owns the table registers its
// installer with pulp::render::set_dawn_proc_installer() before the first Dawn
// object, and that installer, not this registration, decides whether any
// GpuSurface or GpuCompute is created.
//
// Nothing in the device layer references this unit, so pulp-gpu-device's link
// interface names its anchor and every consumer loads it.

#include <gpu_runtime/dawn_native_bootstrap.hpp>

#include <cstdio>
#include <string>

namespace {

const bool bootstrap_registered = [] {
    std::string error;
    if (gpu_runtime::register_native_dawn_bootstrap({}, &error))
        return true;
    // Reported on stderr rather than through pulp::runtime's log, whose
    // thread-local state would keep this image from ever being unloaded.
    std::fprintf(stderr, "GPU device layer: Dawn bootstrap was not registered: %s\n",
                 error.c_str());
    return false;
}();

} // namespace

extern "C" const void* pulp_gpu_provider_dawn_bootstrap_anchor() {
    return &bootstrap_registered;
}
