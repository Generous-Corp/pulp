#include "a2_calibration_fixture.hpp"

#include <pulp/runtime/crypto.hpp>

#include <bit>
#include <cstddef>

namespace pulp::test::a2 {
namespace {

using gpu_audio::detail::A2Kind;
using gpu_audio::detail::kA2LayerCount;

constexpr std::uint32_t kHeadTaps = 16;
constexpr std::size_t kBlockFrames = 128;

class Bits {
  public:
    explicit Bits(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() {
        state_ ^= state_ << 13;
        state_ ^= state_ >> 7;
        state_ ^= state_ << 17;
        return state_;
    }
    // An odd 24-bit integer over 2^23: exact in a float, inside (-1, 1), never
    // zero.
    float signed_unit() {
        const auto bits = static_cast<std::int32_t>(next() >> 40) | 1;
        return static_cast<float>(bits - (1 << 23)) / static_cast<float>(1 << 23);
    }

  private:
    std::uint64_t state_;
};

// The largest power of two whose square times `inputs` is at most one. It keeps
// a sum over that many inputs near their size, and a product with it is exact.
float fan_in_scale(std::uint32_t inputs) {
    float scale = 1.0f;
    while (scale * scale * static_cast<float>(inputs) > 1.0f)
        scale *= 0.5f;
    return scale;
}

// Little-endian IEEE 754 bytes, whatever the host.
void append_bytes(std::vector<std::uint8_t>& bytes, std::span<const float> values) {
    for (const auto value : values) {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        for (int shift = 0; shift < 32; shift += 8)
            bytes.push_back(static_cast<std::uint8_t>(bits >> shift));
    }
}

} // namespace

ModelFixture::ModelFixture(A2Kind kind) : kind_(kind) {
    constexpr std::array<std::uint32_t, kA2LayerCount> kDilations{
        1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239,
    };
    kernels_.fill(6);
    kernels_[14] = kernels_[15] = 15;
    dilations_ = kDilations;

    const auto channels = gpu_audio::detail::a2_channels(kind);
    Bits bits(kind == A2Kind::kLite ? 0x4132'4c69'7465'0001ull : 0x4132'4675'6c6c'0001ull);
    const auto add = [&](std::uint32_t count, float scale) {
        for (std::uint32_t i = 0; i < count; ++i)
            weights_.push_back(bits.signed_unit() * scale);
    };
    add(channels, 1.0f); // input projection
    for (std::size_t layer = 0; layer < kA2LayerCount; ++layer) {
        layers_[layer] = static_cast<std::uint32_t>(weights_.size());
        const auto inputs = channels * kernels_[layer];
        add(channels * inputs, fan_in_scale(inputs));
        add(channels, 0.0625f); // bias
        add(channels, 0.5f);    // direct input
        // Halved: 23 of these add up along the residual path.
        add(channels * channels, 0.5f * fan_in_scale(channels));
        add(channels, 0.0625f); // bias
    }
    head_ = static_cast<std::uint32_t>(weights_.size());
    add(kHeadTaps * channels, fan_in_scale(kHeadTaps * channels));
    add(1, 0.0625f); // bias
    scale_ = static_cast<std::uint32_t>(weights_.size());
    weights_.push_back(1.0f);
}

gpu_audio::detail::A2ProgramSpec ModelFixture::spec(std::uint32_t block_size) const {
    return {.kind = kind_,
            .sample_rate = 48'000,
            .block_size = block_size,
            .kernels = kernels_,
            .dilations = dilations_,
            .weights = weights_,
            .offsets = {.layers = layers_, .head = head_, .scale = scale_}};
}

std::string ModelFixture::sha256() const {
    std::vector<std::uint8_t> bytes;
    append_bytes(bytes, weights_);
    return runtime::sha256_hex(bytes.data(), bytes.size());
}

StreamInput::StreamInput(std::uint64_t stream) : state_(0x9e3779b97f4a7c15ull * (stream + 1)) {}

void StreamInput::fill(std::span<float> samples) {
    Bits bits(state_);
    for (auto& sample : samples) {
        state_ = bits.next();
        sample = static_cast<float>(static_cast<std::int32_t>(state_ >> 40) - (1 << 23)) /
                 static_cast<float>(1 << 24);
    }
}

std::string input_sha256(std::uint64_t stream, std::uint64_t quanta) {
    StreamInput input(stream);
    std::array<float, kBlockFrames> block{};
    std::vector<std::uint8_t> bytes;
    for (std::uint64_t quantum = 0; quantum < quanta; ++quantum) {
        input.fill(block);
        append_bytes(bytes, block);
    }
    return runtime::sha256_hex(bytes.data(), bytes.size());
}

} // namespace pulp::test::a2
