#include <pulp/gpu_audio/gpu_audio_availability.hpp>

#include "detail/gpu_compute_acquisition.hpp"

#include <pulp/runtime/log.hpp>

#include <atomic>
#include <cassert>
#include <cstdlib>
#include <mutex>
#include <string_view>

namespace pulp::gpu_audio {
namespace {

constexpr auto kEnvName = "PULP_GPU_AUDIO_FORCE";

GpuAudioUnavailableReason reason_for(GpuAudioForce force) noexcept {
    switch (force) {
    case GpuAudioForce::Unavailable:
        return GpuAudioUnavailableReason::ForcedUnavailable;
    case GpuAudioForce::Software:
        return GpuAudioUnavailableReason::ForcedSoftware;
    case GpuAudioForce::None:
        break;
    }
    return GpuAudioUnavailableReason::None;
}

// The environment is read once; an unrecognized value forces nothing and
// says so, rather than silently disabling the GPU.
GpuAudioForce env_force() noexcept {
    static const GpuAudioForce force = [] {
        const char* value = std::getenv(kEnvName);
        if (value == nullptr || *value == '\0')
            return GpuAudioForce::None;
        const std::string_view text(value);
        if (text == "unavailable")
            return GpuAudioForce::Unavailable;
        if (text == "software")
            return GpuAudioForce::Software;
        try {
            runtime::log_warn("{}={} is not one of unavailable|software; ignoring it", kEnvName,
                              text);
        } catch (...) {
        }
        return GpuAudioForce::None;
    }();
    return force;
}

std::atomic<GpuAudioForce> g_scoped_force{GpuAudioForce::None};
std::atomic<bool> g_scope_live{false};
std::atomic<bool> g_software_device_allowed{false};

} // namespace

namespace detail {

// The guard ScopedGpuAudioForce asserts on. False when a scope is already
// live; the caller must then change nothing.
bool try_enter_force_scope(GpuAudioForce force) noexcept {
    bool expected = false;
    if (!g_scope_live.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return false;
    g_scoped_force.store(force, std::memory_order_release);
    return true;
}

void allow_software_device_for_test(bool allowed) noexcept {
    g_software_device_allowed.store(allowed, std::memory_order_release);
}

bool software_device_allowed_for_test() noexcept {
    return g_software_device_allowed.load(std::memory_order_acquire);
}

void leave_force_scope() noexcept {
    g_scoped_force.store(GpuAudioForce::None, std::memory_order_release);
    g_scope_live.store(false, std::memory_order_release);
}

} // namespace detail

GpuAudioUnavailableReason forced_unavailable_reason() noexcept {
    const auto env = env_force();
    if (env != GpuAudioForce::None)
        return reason_for(env);
    return reason_for(g_scoped_force.load(std::memory_order_acquire));
}

ScopedGpuAudioForce::ScopedGpuAudioForce(GpuAudioForce force) noexcept {
    if (env_force() != GpuAudioForce::None) {
        try {
            runtime::log_warn("ScopedGpuAudioForce ignored: {} is set and takes precedence",
                              kEnvName);
        } catch (...) {
        }
        return;
    }
    if (!detail::try_enter_force_scope(force)) {
        try {
            runtime::log_error("ScopedGpuAudioForce nested: one force scope per process at a time");
        } catch (...) {
        }
        assert(false && "ScopedGpuAudioForce nested");
        return;
    }
    engaged_ = true;
}

ScopedGpuAudioForce::~ScopedGpuAudioForce() {
    if (engaged_)
        detail::leave_force_scope();
}

namespace {

struct AdapterFactsCache {
    std::mutex mutex;
    bool valid = false;
    GpuAdapterFacts facts;
    std::uint64_t probes = 0;
};

AdapterFactsCache& facts_cache() {
    static AdapterFactsCache cache;
    return cache;
}

std::atomic<bool> g_facts_stale{false};

GpuAdapterFacts cached_facts(bool refresh) {
    auto& cache = facts_cache();
    std::lock_guard lock(cache.mutex);
    if (g_facts_stale.exchange(false, std::memory_order_acq_rel) || refresh)
        cache.valid = false;
    if (!cache.valid) {
        cache.facts = detail::probe_adapter_facts();
        ++cache.probes;
        cache.valid = true;
    }
    return cache.facts;
}

} // namespace

GpuAdapterFacts adapter_facts() {
    return cached_facts(false);
}

GpuAdapterFacts refresh_adapter_facts() {
    return cached_facts(true);
}

namespace detail {

void note_device_lost() noexcept {
    g_facts_stale.store(true, std::memory_order_release);
}

std::uint64_t adapter_probe_count() noexcept {
    auto& cache = facts_cache();
    std::lock_guard lock(cache.mutex);
    return cache.probes;
}

GpuAudioUnavailableReason classify_failed_acquisition() {
    return classify_acquisition_failure(adapter_facts());
}

GpuAudioUnavailableReason classify_acquisition_failure(const GpuAdapterFacts& facts) noexcept {
    if (facts.queried && !facts.adapter_found)
        return GpuAudioUnavailableReason::NoAdapter;
    if (facts.queried && facts.is_fallback_adapter)
        return GpuAudioUnavailableReason::SoftwareAdapterOnly;
    return GpuAudioUnavailableReason::DeviceInitFailed;
}

#if !defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
// Only the build that links Dawn into GPU audio directly can ask for an
// adapter without a device; everywhere else the facts say they were not
// queried rather than guessing.
GpuAdapterFacts probe_adapter_facts() {
    return {};
}
#endif

} // namespace detail

} // namespace pulp::gpu_audio
