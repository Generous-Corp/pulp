#include "dawn_shared_io_a2_program.hpp"

#include "a2_wgsl.hpp"
#include "dawn_shared_io_provider.hpp"

#include <limits>
#include <new>
#include <optional>
#include <utility>

namespace pulp::gpu_audio::detail {

namespace {
std::optional<std::size_t> history_size(const A2ProgramSpec& spec) noexcept {
    try {
        const auto plan = make_a2_shader_plan(spec);
        if (!plan || static_cast<std::uint64_t>(plan->state_samples) >
                         std::numeric_limits<std::size_t>::max() / sizeof(float))
            return std::nullopt;
        return static_cast<std::size_t>(plan->state_samples) * sizeof(float);
    } catch (...) {
        return std::nullopt;
    }
}
} // namespace

DawnSharedIoA2Program::DawnSharedIoA2Program(DawnSharedIoProvider* provider,
                                             const A2ProgramSpec& spec)
    : provider_(provider), alive_(provider->alive()), kind_(spec.kind),
      sample_rate_(spec.sample_rate), block_size_(spec.block_size),
      weights_(spec.weights.begin(), spec.weights.end()),
      kernels_(spec.kernels.begin(), spec.kernels.end()),
      dilations_(spec.dilations.begin(), spec.dilations.end()),
      layer_offsets_(spec.offsets.layers.begin(), spec.offsets.layers.end()),
      head_offset_(spec.offsets.head), scale_offset_(spec.offsets.scale) {
    if (const auto bytes = history_size(spec))
        history_bytes_ = *bytes;
}

std::unique_ptr<DawnSharedIoA2Program> DawnSharedIoA2Program::create(DawnSharedIoProvider& provider,
                                                                     const A2ProgramSpec& spec) {
    if (!validate_a2_spec(spec).accepted() || !history_size(spec))
        return nullptr;
    try {
        return std::unique_ptr<DawnSharedIoA2Program>(new DawnSharedIoA2Program(&provider, spec));
    } catch (...) {
        return nullptr;
    }
}

bool DawnSharedIoA2Program::prepare(SharedIoArenaProvider& provider,
                                    std::span<const SlotBufferHandle> slots) noexcept {
    if (prepared_ || live_provider() != &provider || slots.empty())
        return false;
    for (const auto& slot : slots)
        if (!provider.validate_slot_buffers(slot))
            return false;
    const A2ProgramSpec spec{
        .kind = kind_,
        .sample_rate = sample_rate_,
        .block_size = block_size_,
        .kernels = kernels_,
        .dilations = dilations_,
        .weights = weights_,
        .offsets = {.layers = layer_offsets_, .head = head_offset_, .scale = scale_offset_}};
    prepared_ = provider_->prepare_a2_program(spec, slots);
    if (prepared_)
        preparation_generation_ = provider_->a2_program_generation();
    return prepared_;
}

bool DawnSharedIoA2Program::submit(SharedIoArenaProvider& provider, const SlotResources& resources,
                                   SlotToken token,
                                   std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept {
    return prepared_ && live_provider() == &provider &&
           provider_->submit_a2_program(resources, token, std::move(terminal_inbox),
                                        preparation_generation_);
}

bool DawnSharedIoA2Program::reset_history(std::uint32_t next_position) noexcept {
    return prepared_ && live_provider() != nullptr &&
           provider_->reset_a2_history(next_position, preparation_generation_);
}

bool DawnSharedIoA2Program::reprime_when_quiescent() noexcept {
    return reset_history();
}

bool DawnSharedIoA2Program::release() noexcept {
    if (prepared_ && live_provider() != nullptr &&
        !provider_->release_a2_program(preparation_generation_)) {
        if (provider_->a2_program_generation() != preparation_generation_) {
            prepared_ = false;
            provider_ = nullptr;
            preparation_generation_ = 0;
            weights_.clear();
            kernels_.clear();
            dilations_.clear();
            layer_offsets_.clear();
        }
        return false;
    }
    prepared_ = false;
    provider_ = nullptr;
    preparation_generation_ = 0;
    weights_.clear();
    kernels_.clear();
    dilations_.clear();
    layer_offsets_.clear();
    return true;
}

} // namespace pulp::gpu_audio::detail
