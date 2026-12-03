#pragma once

#include <string>

#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER) && defined(PULP_GPU_RUNTIME)
#include <gpu_runtime/gpu_proc_installer.hpp>
#endif

namespace pulp::gpu_audio::detail {

/// Makes Dawn's proc table usable before GPU audio creates a Dawn object
/// outside GpuSurface and GpuCompute (the shared-I/O provider's own instance).
///
/// In a Vellum-UI tree Dawn is Vellum's provider library, which leaves its proc
/// table to its host. Pulp's device layer registers the provider's native
/// bootstrap as it loads, and ensure_dawn_procs() resolves the process's policy:
/// a host installer registered with pulp::render::set_dawn_proc_installer() if
/// there is one, otherwise that bootstrap. GPU audio goes through the same
/// policy as GpuSurface and GpuCompute, so a host's installer decides for it
/// too.
///
/// Elsewhere Pulp's own device layer installs Dawn, and this does nothing.
/// Returns false with `error` set when the policy refused. Host thread.
inline bool ensure_provider_dawn_bootstrap(std::string* error = nullptr) {
#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER) && defined(PULP_GPU_RUNTIME)
    std::string reason;
    if (gpu_runtime::ensure_dawn_procs(&reason))
        return true;
    if (error != nullptr)
        *error = reason.empty() ? "dawn_bootstrap_failed" : reason;
    return false;
#else
    (void)error;
    return true;
#endif
}

} // namespace pulp::gpu_audio::detail
