#include "a2_cpu_reference.hpp"

#include <algorithm>
#include <cmath>

namespace pulp::gpu_audio::detail {
namespace {
std::uint32_t ring_columns(std::uint32_t reach, std::uint32_t block) noexcept {
    std::uint32_t n = 1;
    while (n < reach + block)
        n <<= 1;
    return n;
}
} // namespace

A2CpuReference::A2CpuReference(const A2ProgramSpec& spec) {
    if (!validate_a2_spec(spec).accepted())
        return;
    kind_ = spec.kind;
    block_size_ = spec.block_size;
    std::copy(spec.kernels.begin(), spec.kernels.end(), kernels_.begin());
    std::copy(spec.dilations.begin(), spec.dilations.end(), dilations_.begin());
    std::copy(spec.offsets.layers.begin(), spec.offsets.layers.end(), offsets_.begin());
    head_offset_ = spec.offsets.head;
    scale_offset_ = spec.offsets.scale;
    weights_.assign(spec.weights.begin(), spec.weights.end());
    const auto channels = a2_channels(spec.kind);
    layers_.reserve(kA2LayerCount);
    for (std::size_t i = 0; i < kA2LayerCount; ++i) {
        const auto columns =
            ring_columns((spec.kernels[i] - 1u) * spec.dilations[i], spec.block_size);
        layers_.push_back({columns, columns - 1u, 0u,
                           std::vector<float>(static_cast<std::size_t>(columns) * channels)});
    }
    const auto head_columns = ring_columns(15u, spec.block_size);
    head_mask_ = head_columns - 1u;
    head_history_.resize(static_cast<std::size_t>(head_columns) * channels);
    valid_ = true;
}

void A2CpuReference::reset() noexcept {
    position_ = 0;
    for (auto& layer : layers_) {
        layer.position = 0;
        std::fill(layer.values.begin(), layer.values.end(), 0.0f);
    }
    std::fill(head_history_.begin(), head_history_.end(), 0.0f);
}

bool A2CpuReference::process(std::span<const float> input, std::span<float> output) noexcept {
    if (!valid_ || input.size() != block_size_ || output.size() != block_size_)
        return false;
    const auto c = a2_channels(kind_);
    for (std::uint32_t frame = 0; frame < block_size_; ++frame) {
        const float x = input[frame];
        std::array<float, kA2FullChannels> previous{}, sum{};
        for (std::uint32_t ch = 0; ch < c; ++ch)
            previous[ch] = x * weights_[ch];
        for (std::size_t layer_index = 0; layer_index < kA2LayerCount; ++layer_index) {
            auto& layer = layers_[layer_index];
            const auto k = kernels_[layer_index];
            const auto d = dilations_[layer_index];
            const auto offset = offsets_[layer_index];
            const auto column = layer.position & layer.mask;
            auto* current = layer.values.data() + static_cast<std::size_t>(column) * c;
            std::copy_n(previous.data(), c, current);
            std::array<float, kA2FullChannels> activation{}, next{};
            const auto biases = offset + c * c * k;
            for (std::uint32_t out = 0; out < c; ++out) {
                float value = weights_[biases + out];
                // NAM stores [out][in][tap], oldest tap first.
                for (std::uint32_t tap = 0; tap < k; ++tap) {
                    const auto past = (layer.position - (k - 1u - tap) * d) & layer.mask;
                    const auto* source = layer.values.data() + static_cast<std::size_t>(past) * c;
                    for (std::uint32_t in = 0; in < c; ++in)
                        value += source[in] * weights_[offset + (out * c + in) * k + tap];
                }
                value += x * weights_[biases + c + out];
                activation[out] = std::max(value, 0.01f * value);
                sum[out] += activation[out];
            }
            const auto residual = biases + 2u * c;
            for (std::uint32_t out = 0; out < c; ++out) {
                float value = weights_[residual + c * c + out];
                for (std::uint32_t in = 0; in < c; ++in)
                    value += activation[in] * weights_[residual + out * c + in];
                next[out] = previous[out] + value;
            }
            previous = next;
            ++layer.position;
        }
        const auto head_column = position_ & head_mask_;
        std::copy_n(sum.data(), c,
                    head_history_.begin() + static_cast<std::size_t>(head_column) * c);
        float result = weights_[head_offset_ + 16u * c];
        for (std::uint32_t tap = 0; tap < 16; ++tap) {
            const auto past = (position_ - (15u - tap)) & head_mask_;
            const auto* source = head_history_.data() + static_cast<std::size_t>(past) * c;
            for (std::uint32_t in = 0; in < c; ++in)
                result += source[in] * weights_[head_offset_ + in * 16u + tap];
        }
        output[frame] = result * weights_[scale_offset_];
        ++position_;
    }
    return true;
}
} // namespace pulp::gpu_audio::detail
