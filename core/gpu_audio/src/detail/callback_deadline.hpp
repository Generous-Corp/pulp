#pragma once

#include <pulp/gpu_audio/gpu_audio_transport.hpp>

#include <algorithm>
#include <cstdint>

namespace pulp::gpu_audio::detail {

// The earliest time a callback can take the result of the block submitted now,
// which is `lead_blocks` blocks later. Blocks left in this callback run at once,
// so a result due among them has no time at all; the rest wait for whole
// callbacks, each at least the stated gap after the one before it.
// Zero when the timing is absent or cannot be true.
inline std::uint64_t delivery_deadline_ns(const GpuAudioCallbackTiming& timing,
                                          std::uint32_t lead_blocks, std::uint64_t now) noexcept {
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
    return start + callbacks * gap;
}

// The least time any block has under these promises: the first block of a full
// callback, submitted as the callback starts. Zero when nothing was promised.
inline std::uint64_t least_delivery_time_ns(std::uint64_t min_callback_gap_ns,
                                            std::uint32_t max_blocks_per_callback,
                                            std::uint32_t lead_blocks) noexcept {
    if (max_blocks_per_callback == 0)
        return 0;
    constexpr std::uint64_t kStart = 1;
    const auto deadline = delivery_deadline_ns({.callback_start_ns = kStart,
                                                .min_callback_gap_ns = min_callback_gap_ns,
                                                .blocks_after = max_blocks_per_callback - 1,
                                                .max_blocks_per_callback = max_blocks_per_callback},
                                               lead_blocks, kStart);
    // A promise that leaves no time is too tight, not missing.
    return deadline == 0 ? 0 : std::max<std::uint64_t>(deadline - kStart, 1);
}

} // namespace pulp::gpu_audio::detail
