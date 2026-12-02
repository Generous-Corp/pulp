#include "provider_dawn_bootstrap.hpp"

#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER) && defined(PULP_GPU_RUNTIME)
#include <gpu_runtime/dawn_native_bootstrap.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/plugin_instance_hooks.hpp>

#include <mutex>
#include <string_view>
#endif

namespace pulp::gpu_audio::detail {

#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER) && defined(PULP_GPU_RUNTIME)

namespace {

std::mutex& bootstrap_mutex() {
    static std::mutex mutex;
    return mutex;
}

bool& bootstrap_registered() {
    static bool registered = false;
    return registered;
}

// Registers the bootstrap for the plug-in whose instance a format adapter is
// creating. A refusal is logged and GPU audio then reports why it has no
// device; the instance itself carries on.
void register_plugin_dawn_bootstrap(std::string_view bundle_id) noexcept {
    std::string error;
    bool ok = false;
    try {
        ok = gpu_runtime::register_native_dawn_bootstrap(bundle_id, &error);
    } catch (...) {
        error = "the bootstrap threw";
    }
    if (ok) {
        std::lock_guard lock(bootstrap_mutex());
        bootstrap_registered() = true;
        return;
    }
    runtime::log_warn("GPU audio: Dawn bootstrap for '{}' refused: {}", std::string(bundle_id),
                      error.empty() ? std::string("dawn_bootstrap_failed") : error);
}

const bool plugin_hook_installed = runtime::add_plugin_instance_hook(&register_plugin_dawn_bootstrap);

} // namespace

bool ensure_provider_dawn_bootstrap(std::string* error) {
    (void)plugin_hook_installed;
    std::lock_guard lock(bootstrap_mutex());
    if (bootstrap_registered())
        return true;
    std::string reason;
    bootstrap_registered() = gpu_runtime::register_native_dawn_bootstrap({}, &reason);
    if (!bootstrap_registered() && error != nullptr)
        *error = reason.empty() ? "dawn_bootstrap_failed" : reason;
    return bootstrap_registered();
}

#else

bool ensure_provider_dawn_bootstrap(std::string* error) {
    (void)error;
    return true;
}

#endif

} // namespace pulp::gpu_audio::detail
