#pragma once

#include "shared_io_a2_spec.hpp"
#include "shared_io_arena.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace pulp::gpu_audio::detail {

class DawnSharedIoProvider;

// Private preparation boundary for the authenticated Dawn A2 adapter. Dawn
// objects remain owned by the provider. This object carries an immutable copy
// of the model descriptor and delegates all resource creation and submission
// to that provider.
class DawnSharedIoA2Program final : public SharedIoPreparedProgram {
  public:
    static std::unique_ptr<DawnSharedIoA2Program> create(DawnSharedIoProvider& provider,
                                                         const A2ProgramSpec& spec);

    ~DawnSharedIoA2Program() override = default;
    DawnSharedIoA2Program(const DawnSharedIoA2Program&) = delete;
    DawnSharedIoA2Program& operator=(const DawnSharedIoA2Program&) = delete;

    bool prepare(SharedIoArenaProvider& provider,
                 std::span<const SlotBufferHandle> slots) noexcept override;
    bool submit(SharedIoArenaProvider& provider, const SlotResources& resources, SlotToken token,
                std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept override;
    bool reprime_when_quiescent() noexcept override;
    bool release() noexcept override;
    // Quiescent reset of the persistent causal history and stream position.
    bool reset_history(std::uint32_t next_position = 0) noexcept;

    bool prepared() const noexcept {
        return prepared_;
    }
    std::size_t history_bytes() const noexcept {
        return history_bytes_;
    }
    std::size_t weight_count() const noexcept {
        return weights_.size();
    }

  private:
    DawnSharedIoA2Program(DawnSharedIoProvider* provider, const A2ProgramSpec& spec);

    // Null once the provider that made this program is gone.
    DawnSharedIoProvider* live_provider() const noexcept {
        return alive_ && *alive_ ? provider_ : nullptr;
    }

    DawnSharedIoProvider* provider_ = nullptr;
    std::shared_ptr<const bool> alive_;
    A2Kind kind_ = A2Kind::kLite;
    std::uint32_t sample_rate_ = 0;
    std::uint32_t block_size_ = 0;
    std::vector<float> weights_;
    std::vector<std::uint32_t> kernels_;
    std::vector<std::uint32_t> dilations_;
    std::vector<std::uint32_t> layer_offsets_;
    std::uint32_t head_offset_ = 0;
    std::uint32_t scale_offset_ = 0;
    // Host-side sizing evidence only. Actual history is provider-owned.
    std::size_t history_bytes_ = 0;
    std::uint64_t preparation_generation_ = 0;
    bool prepared_ = false;
};

} // namespace pulp::gpu_audio::detail
