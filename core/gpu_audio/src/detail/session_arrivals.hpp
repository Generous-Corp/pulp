#pragma once
#if PULP_GPU_AUDIO_SESSIONS
#include <array>
#include <atomic>
#include <cstdint>

namespace pulp::gpu_audio::detail {
// Only the worker servicing this transport can attribute a completed result to it.
struct SessionArrivals {
    std::array<std::atomic<std::uint64_t>, 4> bins{};
    std::atomic<std::uint64_t> next_callback{0};
    inline static thread_local SessionArrivals* active = nullptr;
    void count(std::uint64_t due, std::uint64_t next) noexcept {
        ++bins[next > due ? 0 : due == next ? 1 : due - next == 1 ? 2 : 3];
    }
};
} // namespace pulp::gpu_audio::detail
#endif
