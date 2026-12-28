#pragma once

#include <pulp/gpu_audio/gpu_audio_transport.hpp>

#include <algorithm>
#include <cstdint>

namespace pulp::gpu_audio::detail {

// What a caller has promised that runs each block in the callback that brings its
// last sample. All zero without that promise; then only its timing counts.
struct SteadyHost {
    // Least time from a callback that runs a block to the one that takes its
    // result, wherever the blocks fall in the callbacks.
    std::uint64_t time_ns = 0;
    // Least time between two callbacks that run blocks, and most blocks in one.
    std::uint64_t gap_ns = 0;
    std::uint32_t most_blocks = 0;
};

// `callback_gap_ns` lies between any two neighbouring callbacks of the host, also
// those that run no block.
inline SteadyHost steady_host(std::uint32_t host_rate, std::uint32_t host_block,
                              std::uint32_t model_rate, std::uint32_t model_block,
                              std::uint32_t lead_blocks, std::uint64_t callback_gap_ns) noexcept {
    // One callback brings x = brought / needed blocks. If a part p of a block was
    // there before callback 0, block b runs in the first callback c that has
    // (c + 1) * x + p >= b + 1. For the block that is `lead` later, that is more
    // than lead / x - 1 callbacks further, so at least the whole part of lead / x.
    const auto brought = std::uint64_t{host_block} * model_rate;
    const auto needed = std::uint64_t{host_rate} * model_block;
    if (brought == 0 || needed == 0 || lead_blocks == 0 || needed > UINT64_MAX / lead_blocks)
        return {};
    // Neighbouring callbacks cannot be further apart than the host's period.
    const auto period_ns = std::uint64_t{host_block} * 1'000'000'000 / host_rate;
    const auto gap_ns = std::min(callback_gap_ns, period_ns);
    const auto callbacks = needed * lead_blocks / brought;
    const auto between = std::max<std::uint64_t>(needed / brought, 1);
    const auto most = (brought - 1) / needed + 1;
    if (gap_ns == 0 || most > UINT32_MAX || std::max(callbacks, between) > UINT64_MAX / gap_ns)
        return {};
    return {.time_ns = callbacks * gap_ns,
            .gap_ns = between * gap_ns,
            .most_blocks = static_cast<std::uint32_t>(most)};
}

// The earliest time a callback can take the result of the block submitted now,
// which is `lead_blocks` blocks later. Blocks left in this callback run at once,
// so a result due among them has no time at all; the rest wait for whole
// callbacks, each at least the stated gap after the one before it.
// The stated gap and block count alone can put that too early, because they fit
// some callbacks but not all in a row. A steady host's own time counts too.
// Zero when the timing is absent or cannot be true.
inline std::uint64_t delivery_deadline_ns(const GpuAudioCallbackTiming& timing,
                                          std::uint32_t lead_blocks, std::uint64_t now,
                                          const SteadyHost& host = {}) noexcept {
    const auto start = timing.callback_start_ns;
    const auto gap = timing.min_callback_gap_ns;
    const auto most = timing.max_blocks_per_callback;
    if (start == 0 || start > now || gap == 0 || timing.blocks_after >= most)
        return 0;
    if (lead_blocks <= timing.blocks_after)
        return start;
    const std::uint64_t callbacks = (lead_blocks - timing.blocks_after - 1) / most + 1;
    if (gap > (UINT64_MAX - start) / callbacks)
        return 0;
    auto time = callbacks * gap;
    // Timing with a shorter gap or more blocks does not keep the host's promise.
    if (gap >= host.gap_ns && most <= host.most_blocks)
        time = std::max(time, host.time_ns);
    return time > UINT64_MAX - start ? 0 : start + time;
}

// The least time any block has under these promises: the first block of a full
// callback, submitted as the callback starts. Zero when nothing was promised.
inline std::uint64_t least_delivery_time_ns(std::uint64_t min_callback_gap_ns,
                                            std::uint32_t max_blocks_per_callback,
                                            std::uint32_t lead_blocks,
                                            const SteadyHost& host = {}) noexcept {
    if (max_blocks_per_callback == 0)
        return 0;
    constexpr std::uint64_t kStart = 1;
    const auto deadline = delivery_deadline_ns({.callback_start_ns = kStart,
                                                .min_callback_gap_ns = min_callback_gap_ns,
                                                .blocks_after = max_blocks_per_callback - 1,
                                                .max_blocks_per_callback = max_blocks_per_callback},
                                               lead_blocks, kStart, host);
    // A promise that leaves no time is too tight, not missing.
    return deadline == 0 ? 0 : std::max<std::uint64_t>(deadline - kStart, 1);
}

} // namespace pulp::gpu_audio::detail
