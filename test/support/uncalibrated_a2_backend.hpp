#pragma once

#include "detail/a2_streaming_backend.hpp"
#include "detail/gpu_neural_model.hpp"

#include <pulp/gpu_audio/gpu_audio_transport.hpp>
#include <pulp/gpu_audio/gpu_neural_model.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace pulp::test {

// Runs A2 on the GPU although nothing proves that this machine is fast enough.
// Product code has no way to do this.
class UncalibratedA2Backend final : public gpu_audio::detail::A2StreamingBackend {
  public:
    using A2StreamingBackend::A2StreamingBackend;

  protected:
    bool admitted() const noexcept override {
        return true;
    }
};

inline gpu_audio::GpuNeuralModelResult
make_uncalibrated_a2_model(const gpu_audio::GpuNeuralModelRequest& request) {
    auto result = gpu_audio::make_gpu_neural_model(request);
    const auto& m = request.manifest;
    if (result)
        result.model->backend = std::make_unique<UncalibratedA2Backend>(
            UncalibratedA2Backend::Config{.session = *request.a2_gpu,
                                          .max_inflight = request.gpu_max_inflight,
                                          .model_id = std::string(m.model_id),
                                          .architecture = std::string(m.architecture),
                                          .model_version = std::string(m.model_version),
                                          .artifact_sha256 = std::string(m.artifact_sha256)});
    return result;
}

// A callback whose results are not due for a long time, for tests that do not
// run at the real rate.
inline gpu_audio::GpuAudioCallbackTiming unhurried_callback() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return {.callback_start_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(now).count()),
            .min_callback_gap_ns = 10'000'000'000};
}

} // namespace pulp::test
