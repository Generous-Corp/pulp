// The GPU device layer's Dawn proc-table policy in a Vellum-UI tree.
//
// There the device layer is Vellum's provider library, which leaves Dawn's
// process-global proc table to its host: GpuSurface and GpuCompute run
// gpu_runtime::ensure_dawn_procs() before creating any Dawn object, and it
// fails until the host registers a bootstrap or an installer. Pulp is that
// host, so this unit fills gpu-runtime's one installer slot at load with
// Pulp's own installer registry, the same state machine a Pulp-built device
// uses:
//
// - An embedding host registers its installer through
//   pulp::render::set_dawn_proc_installer() before any Dawn object exists, and
//   only that installer runs; a verify-only host that reports the table missing
//   blocks every GpuSurface and GpuCompute, and a registration after the first
//   Dawn object is refused.
// - With no host installer, the first GpuSurface or GpuCompute that needs a
//   device registers gpu-runtime's native bootstrap, so an app, an offline
//   render, a standalone tool or a plug-in with no editor open gets a device.
//   The bootstrap registry accepts the same revision again, and a later bundle
//   registration of it is accepted and records the bundle, so an editor or
//   format adapter that registers afterwards still succeeds.
//
// Nothing is installed until a device is wanted. Nothing in the device layer
// references this unit, so pulp-gpu-device's link interface names its anchor
// and every consumer loads it.

#include <pulp/render/gpu_proc_installer.hpp>

#include "gpu_proc_installer_registry.hpp"

#include <gpu_runtime/dawn_native_bootstrap.hpp>
#include <pulp/runtime/log.hpp>

#include <string>

namespace pulp::render {

namespace {

bool install_native_dawn_bootstrap(void*, std::string* error) {
    return gpu_runtime::register_native_dawn_bootstrap({}, error);
}

detail::DawnProcInstallerRegistry& registry() {
    static detail::DawnProcInstallerRegistry instance(
        DawnProcInstaller{&install_native_dawn_bootstrap, nullptr});
    return instance;
}

// gpu-runtime's installer: resolves Pulp's policy. gpu-runtime calls it with
// its own lock held and latches only success, so a verify-only host's failure
// is retried on the next Dawn object creation.
bool run_pulp_installer_policy(void*, std::string* error) {
    return registry().ensure(error);
}

const bool installer_registered = [] {
    std::string error;
    if (gpu_runtime::set_dawn_proc_installer(
            gpu_runtime::DawnProcInstaller{&run_pulp_installer_policy, nullptr}, &error))
        return true;
    runtime::log_error("Pulp's Dawn proc installer policy was not registered: {}", error);
    return false;
}();

} // namespace

bool set_dawn_proc_installer(const DawnProcInstaller& installer, std::string* error) {
    std::string reason;
    if (registry().set(installer, &reason))
        return true;
    runtime::log_error("set_dawn_proc_installer: {}", reason);
    if (error != nullptr)
        *error = std::move(reason);
    return false;
}

} // namespace pulp::render

extern "C" const void* pulp_gpu_provider_dawn_bootstrap_anchor() {
    return &pulp::render::installer_registered;
}
