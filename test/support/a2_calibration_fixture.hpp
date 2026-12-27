#pragma once

// The models and inputs of an A2 calibration run. Both are generated from
// integers, so they carry no licence and are the same bits on every machine.
// Their hashes go into the run's report.

#include "detail/shared_io_a2_spec.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace pulp::test::a2 {

// A Lite or Full model with every weight in use. It is not a trained model: it
// costs the GPU the same, because the shader has no path that depends on a
// weight's value.
class ModelFixture {
  public:
    explicit ModelFixture(gpu_audio::detail::A2Kind kind);

    // Points into this object, which must outlive it.
    gpu_audio::detail::A2ProgramSpec spec(std::uint32_t block_size) const;
    std::span<const float> weights() const {
        return weights_;
    }
    std::string sha256() const;

  private:
    gpu_audio::detail::A2Kind kind_;
    std::array<std::uint32_t, gpu_audio::detail::kA2LayerCount> kernels_{};
    std::array<std::uint32_t, gpu_audio::detail::kA2LayerCount> dilations_{};
    std::array<std::uint32_t, gpu_audio::detail::kA2LayerCount> layers_{};
    std::uint32_t head_ = 0;
    std::uint32_t scale_ = 0;
    std::vector<float> weights_;
};

// White noise in [-0.5, 0.5). Different for every stream, so output that
// belongs to another stream is wrong.
class StreamInput {
  public:
    explicit StreamInput(std::uint64_t stream);
    void fill(std::span<float> samples);

  private:
    std::uint64_t state_;
};

// Over the first `quanta` blocks of one stream.
std::string input_sha256(std::uint64_t stream, std::uint64_t quanta);

} // namespace pulp::test::a2
