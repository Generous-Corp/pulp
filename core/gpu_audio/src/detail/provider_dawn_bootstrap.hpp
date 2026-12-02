#pragma once

#include <string>

#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER) && defined(PULP_GPU_RUNTIME)
#include <gpu_runtime/dawn_native_bootstrap.hpp>

#include <mutex>
#endif

namespace pulp::gpu_audio::detail {

/// Makes sure the process's Dawn is bootstrapped before GPU audio creates any
/// Dawn object.
///
/// In a Vellum-UI tree Dawn is Vellum's provider library, which leaves its proc
/// table to the host: nothing GPU runs until someone registers gpu-runtime's
/// native bootstrap. A plug-in's format adapter or the Vellum editor host
/// registers it with the plug-in's bundle; with no editor open, in an offline
/// render, a test or a standalone app, nobody may have. So GPU audio registers
/// it here, without a bundle, the first time it needs a device. The registry
/// accepts the same revision again, and a later bundle registration of it is
/// accepted and records the bundle, so the order does not matter. A plain
/// registration does not carry the plug-in's identity, so a process whose
/// first registration is this one has no cross-bundle version guard until a
/// bundle registers.
///
/// Elsewhere Pulp's own device layer installs Dawn, and this does nothing.
/// Returns false with `error` set when the bootstrap was refused. Host thread.
inline bool ensure_provider_dawn_bootstrap(std::string* error = nullptr) {
#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER) && defined(PULP_GPU_RUNTIME)
    static std::mutex mutex;
    static bool registered = false;
    std::lock_guard lock(mutex);
    if (registered)
        return true;
    std::string reason;
    registered = gpu_runtime::register_native_dawn_bootstrap({}, &reason);
    if (!registered && error != nullptr)
        *error = reason.empty() ? "dawn_bootstrap_failed" : reason;
    return registered;
#else
    (void)error;
    return true;
#endif
}

} // namespace pulp::gpu_audio::detail
