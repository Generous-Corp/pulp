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
// A format adapter announces each plug-in instance's bundle through the
// runtime's plug-in instance hooks before the instance does any work, and this
// unit registers the same bootstrap again with that bundle. The registry records
// the bundle, so a later plug-in built against a different Dawn names the one
// that owns the proc table when it is refused. That call is provider code too,
// and the hook it runs from lives in this image's own runtime table, so nothing
// in the provider points into a plug-in.
//
// Nothing in the device layer references this unit, so pulp-gpu-device's link
// interface names its anchor and every consumer loads it.

#include <gpu_runtime/dawn_native_bootstrap.hpp>
#include <pulp/runtime/plugin_instance_hooks.hpp>

#include <cstdio>
#include <string>
#include <string_view>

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

// A refusal goes to stderr, as above.
void register_plugin_bundle(std::string_view bundle_id) noexcept {
    // An empty view may carry a null data(); %.*s gets a real pointer either way.
    const char* const bundle_text = bundle_id.empty() ? "" : bundle_id.data();
    const auto bundle_length = static_cast<int>(bundle_id.size());
    try {
        std::string error;
        if (gpu_runtime::register_native_dawn_bootstrap(bundle_id, &error))
            return;
        std::fprintf(stderr, "GPU device layer: Dawn bootstrap for '%.*s' was refused: %s\n",
                     bundle_length, bundle_text, error.c_str());
    } catch (...) {
        // Nothing that can allocate here: the bootstrap may have thrown because
        // an allocation failed.
        std::fprintf(stderr, "GPU device layer: Dawn bootstrap for '%.*s' threw\n", bundle_length,
                     bundle_text);
    }
}

const bool instance_hook_installed =
    pulp::runtime::add_plugin_instance_hook(&register_plugin_bundle);

} // namespace

extern "C" const void* pulp_gpu_provider_dawn_bootstrap_anchor() {
    return instance_hook_installed ? &bootstrap_registered : nullptr;
}
