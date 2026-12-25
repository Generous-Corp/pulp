#include "a2_cpu_reference.hpp"

#include <algorithm>
#include <cmath>

namespace pulp::gpu_audio::detail {
namespace {
std::uint32_t ring_columns(std::uint32_t reach, std::uint32_t block) noexcept {
    std::uint32_t n = 1;
    while (n < reach + block) n <<= 1;
    return n;
}
}

A2CpuReference::A2CpuReference(const A2ProgramSpec& spec) : spec_(spec), weights_(spec.weights.begin(), spec.weights.end()) {
    if (!validate_a2_spec(spec).accepted()) return;
    const auto channels = a2_channels(spec.kind);
    layers_.reserve(kA2LayerCount);
    for (std::size_t i = 0; i < kA2LayerCount; ++i) {
        const auto columns = ring_columns((spec.kernels[i] - 1u) * spec.dilations[i], spec.block_size);
        layers_.push_back({columns, columns - 1u, 0u, std::vector<float>(static_cast<std::size_t>(columns) * channels)});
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
    if (!valid_ || input.size() != spec_.block_size || output.size() != spec_.block_size) return false;
    const auto c = a2_channels(spec_.kind);
    for (std::uint32_t frame = 0; frame < spec_.block_size; ++frame) {
        std::vector<float> previous(c);
        for (std::uint32_t ch = 0; ch < c; ++ch) previous[ch] = input[frame] * weights_[ch];
        std::vector<float> sum(c, 0.0f);
        std::uint32_t offset = c;
        for (std::size_t layer_index = 0; layer_index < kA2LayerCount; ++layer_index) {
            auto& layer = layers_[layer_index];
            const auto k = spec_.kernels[layer_index];
            const auto d = spec_.dilations[layer_index];
            const auto column = layer.position & layer.mask;
            auto* current = layer.values.data() + static_cast<std::size_t>(column) * c;
            std::vector<float> next(c, 0.0f);
            for (std::uint32_t out = 0; out < c; ++out) {
                float value = weights_[offset + c * c * k + out] + input[frame] * weights_[offset + c * c * k + c + out];
                for (std::uint32_t tap = 0; tap < k; ++tap) {
                    const auto past = (layer.position + layer.columns - tap * d) & layer.mask;
                    const auto* source = layer.values.data() + static_cast<std::size_t>(past) * c;
                    for (std::uint32_t in = 0; in < c; ++in)
                        value += source[in] * weights_[offset + (tap * c + in) * c + out];
                }
                value = 0.01f * value < value ? value : 0.01f * value;
                for (std::uint32_t in = 0; in < c; ++in)
                    value += previous[in] * weights_[offset + c * c * k + c + c + in * c + out];
                next[out] = value + weights_[offset + c * c * k + c + c + c * c + out];
                sum[out] += next[out];
            }
            std::copy(next.begin(), next.end(), current);
            previous = std::move(next);
            layer.position++;
            offset += c * c * k + c * c + 3u * c;
        }
        const auto head_column = position_ & head_mask_;
        std::copy(sum.begin(), sum.end(), head_history_.begin() + static_cast<std::size_t>(head_column) * c);
        float result = weights_[spec_.offsets.head + 16u * c];
        for (std::uint32_t tap = 0; tap < 16; ++tap) {
            const auto past = (position_ + head_mask_ + 1u - tap) & head_mask_;
            const auto* source = head_history_.data() + static_cast<std::size_t>(past) * c;
            for (std::uint32_t in = 0; in < c; ++in) result += source[in] * weights_[spec_.offsets.head + (tap * c + in)];
        }
        output[frame] = result * weights_[spec_.offsets.scale];
        ++position_;
    }
    return true;
}
} // namespace pulp::gpu_audio::detail
