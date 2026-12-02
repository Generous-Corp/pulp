// The GPU device layer's Dawn bootstrap in a Vellum-UI tree.
//
// There the device layer is Vellum's provider library, which leaves Dawn's
// process-global proc table to the host: GpuSurface and GpuCompute run
// gpu_runtime::ensure_dawn_procs() before creating any Dawn object, and it
// fails until someone registers a bootstrap. The Vellum editor host registers
// one with its plug-in's bundle, but an app, an offline render, a standalone
// tool or a plug-in with no editor open has nobody to do it. So, as the device
// layer's host, this unit registers a proc installer at load that registers
// gpu-runtime's native bootstrap the first time any GpuSurface or GpuCompute
// needs it. Every public entry point (GpuCompute::initialize_standalone and
// initialize_from_surface, GpuSurface::initialize) goes through
// ensure_dawn_procs(), so they all get it. The registry accepts the same
// revision again, and a later bundle registration of it is accepted and
// records the bundle, so an editor or format adapter that registers afterwards
// still succeeds. Nothing is installed until a device is wanted.
//
// Nothing in the device layer references this unit, so pulp-gpu-device's link
// interface names its anchor and every consumer loads it.

#include <gpu_runtime/dawn_native_bootstrap.hpp>
#include <gpu_runtime/gpu_proc_installer.hpp>

#include <string>

namespace {

bool install_native_dawn_bootstrap(void*, std::string* error) {
    return gpu_runtime::register_native_dawn_bootstrap({}, error);
}

const bool installer_registered = [] {
    std::string error;
    return gpu_runtime::set_dawn_proc_installer({&install_native_dawn_bootstrap, nullptr}, &error);
}();

} // namespace

extern "C" const void* pulp_gpu_provider_dawn_bootstrap_anchor() {
    return &installer_registered;
}
