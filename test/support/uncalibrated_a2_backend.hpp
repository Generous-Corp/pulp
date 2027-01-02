#pragma once

#include "detail/a2_streaming_backend.hpp"
#include "detail/gpu_neural_model.hpp"

#include <pulp/gpu_audio/gpu_audio_transport.hpp>
#include <pulp/gpu_audio/gpu_neural_model.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace pulp::test {

struct A2BackendOverrides {
    // Runs A2 on the GPU although nothing proves that this machine is fast
    // enough, and without warm-up. Product code has no way to do this.
    bool uncalibrated = false;
    // Edits the facts read from this machine before they are compared.
    std::function<void(gpu_audio::detail::A2CalibrationTarget&)> facts{};
    std::uint64_t (*clock)() noexcept = nullptr;
    // The device reads as lost once this is true.
    const bool* lost = nullptr;
    gpu_audio::detail::DawnSharedIoProvider::StorageKind storage =
        gpu_audio::detail::DawnSharedIoProvider::StorageKind::ImportedHostPointer;
};

class TestA2Backend : public gpu_audio::detail::A2StreamingBackend {
  public:
    TestA2Backend(Config config, A2BackendOverrides overrides)
        : A2StreamingBackend(std::move(config)), overrides_(std::move(overrides)) {}
    std::uint32_t warm_up_blocks() const noexcept override {
        return overrides_.uncalibrated ? 0 : A2StreamingBackend::warm_up_blocks();
    }
    bool device_lost() const noexcept override {
        return A2StreamingBackend::device_lost() || (overrides_.lost && *overrides_.lost);
    }

  protected:
    using Identity = gpu_audio::detail::GpuA2SessionAccess::Identity;
    std::uint64_t clock_ns() const noexcept override {
        return overrides_.clock != nullptr ? overrides_.clock() : A2StreamingBackend::clock_ns();
    }
    gpu_audio::detail::A2CalibrationTarget running_target(const Identity* gpu) const override {
        auto running = A2StreamingBackend::running_target(gpu);
        if (overrides_.facts)
            overrides_.facts(running);
        return running;
    }
    gpu_audio::GpuA2Refusal calibration_refusal(std::uint32_t lead_blocks,
                                                const Identity* gpu) override {
        return overrides_.uncalibrated ? gpu_audio::GpuA2Refusal::None
                                       : A2StreamingBackend::calibration_refusal(lead_blocks, gpu);
    }

  private:
    A2BackendOverrides overrides_;
};

class UncalibratedA2Backend final : public TestA2Backend {
  public:
    explicit UncalibratedA2Backend(Config config)
        : TestA2Backend(std::move(config), {.uncalibrated = true}) {}
};

inline gpu_audio::GpuNeuralModelResult
make_test_a2_model(const gpu_audio::GpuNeuralModelRequest& request, A2BackendOverrides overrides) {
    auto result = gpu_audio::make_gpu_neural_model(request);
    const auto& m = request.manifest;
    const auto storage = overrides.storage;
    if (result)
        result.model->backend = std::make_unique<TestA2Backend>(
            TestA2Backend::Config{.session = *request.a2_gpu,
                                  .max_inflight = request.gpu_max_inflight,
                                  .calibration = request.a2_calibration,
                                  .host = request.a2_host,
                                  .allow_uncalibrated = request.a2_allow_uncalibrated,
                                  .storage = storage,
                                  .model_id = std::string(m.model_id),
                                  .architecture = std::string(m.architecture),
                                  .model_version = std::string(m.model_version),
                                  .artifact_sha256 = std::string(m.artifact_sha256)},
            std::move(overrides));
    return result;
}

inline gpu_audio::GpuNeuralModelResult
make_uncalibrated_a2_model(const gpu_audio::GpuNeuralModelRequest& request) {
    return make_test_a2_model(request, {.uncalibrated = true});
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
