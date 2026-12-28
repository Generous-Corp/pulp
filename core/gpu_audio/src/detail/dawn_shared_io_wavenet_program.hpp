#pragma once

#include "shared_io_wavenet_spec.hpp"
#include "shared_io_arena.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace pulp::gpu_audio::detail {

class DawnSharedIoProvider;

// Private preparation boundary for the authenticated Dawn WaveNet adapter.
// Dawn objects remain provider-owned; this object only carries the immutable
// shape and delegates preparation/submission to that provider.
class DawnSharedIoWavenetProgram final : public SharedIoPreparedProgram {
  public:
    static std::unique_ptr<DawnSharedIoWavenetProgram> create(DawnSharedIoProvider& provider,
                                                              const WavenetProgramSpec& spec);
    static std::unique_ptr<DawnSharedIoWavenetProgram> create(const WavenetProgramSpec& spec);

    ~DawnSharedIoWavenetProgram() override = default;
    DawnSharedIoWavenetProgram(const DawnSharedIoWavenetProgram&) = delete;
    DawnSharedIoWavenetProgram& operator=(const DawnSharedIoWavenetProgram&) = delete;

    bool prepare(SharedIoArenaProvider& provider,
                 std::span<const SlotBufferHandle> slots) noexcept override;
    bool submit(SharedIoArenaProvider& provider, const SlotResources& resources, SlotToken token,
                std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept override;
    bool reprime_when_quiescent() noexcept override;
    bool recycle_when_quiescent() noexcept override;
    bool release() noexcept override;
    // Zeroes this program's causal history on the provider and sets the next
    // block's stream position; see DawnSharedIoProvider::reset_wavenet_history.
    bool reset_history(std::uint32_t next_position = 0) noexcept;
    // Diagnostic: reads the device stream position back (blocking, host only).
    bool read_stream_position(std::uint32_t& position) noexcept;

    bool prepared() const noexcept {
        return prepared_;
    }
    std::size_t history_bytes() const noexcept {
        return history_.size();
    }
    std::size_t weight_count() const noexcept {
        return weights_.size();
    }

  private:
    DawnSharedIoWavenetProgram(DawnSharedIoProvider* provider, const WavenetProgramSpec& spec);

    // Null once the provider that made this program is gone.
    DawnSharedIoProvider* live_provider() const noexcept {
        return alive_ && *alive_ ? provider_ : nullptr;
    }

    DawnSharedIoProvider* provider_ = nullptr;
    std::shared_ptr<const bool> alive_;
    std::uint32_t block_size_ = 0;
    std::uint32_t stream_instances_ = 0;
    std::vector<float> weights_;
    std::vector<std::byte> history_;
    std::vector<WavenetLayerSpec> arrays_;
    std::vector<std::vector<std::uint32_t>> dilations_;
    float head_scale_ = 1.0f;
    bool nam_manifest_ = false;
    bool prepared_ = false;
};

} // namespace pulp::gpu_audio::detail
