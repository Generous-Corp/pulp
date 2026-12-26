#pragma once

#include "shared_io_a2_spec.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pulp::gpu_audio::detail {

// Scalar execution oracle for the private A2 provider proof.  The state is
// owned by one instance, so callers must create one reference per stream.
class A2CpuReference final {
  public:
    explicit A2CpuReference(const A2ProgramSpec& spec);

    bool valid() const noexcept {
        return valid_;
    }
    bool process(std::span<const float> input, std::span<float> output) noexcept;
    void reset() noexcept;

  private:
    struct LayerState {
        std::uint32_t columns = 0;
        std::uint32_t mask = 0;
        std::uint32_t position = 0;
        std::vector<float> values;
    };

    A2Kind kind_{};
    std::uint32_t block_size_ = 0;
    std::array<std::uint32_t, kA2LayerCount> kernels_{}, dilations_{}, offsets_{};
    std::uint32_t head_offset_ = 0, scale_offset_ = 0;
    std::vector<float> weights_;
    std::vector<LayerState> layers_;
    std::vector<float> head_history_;
    std::uint32_t head_mask_ = 0;
    std::uint32_t position_ = 0;
    bool valid_ = false;
};

} // namespace pulp::gpu_audio::detail
