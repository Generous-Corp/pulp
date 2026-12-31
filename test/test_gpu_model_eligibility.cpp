#include <pulp/gpu_audio/gpu_model_eligibility.hpp>

#include <catch2/catch_test_macros.hpp>

using namespace pulp::gpu_audio;

TEST_CASE("GPU model eligibility defaults to a safe CPU fallback", "[gpu_audio][eligibility]") {
    const GpuModelEligibility eligibility{};
    CHECK_FALSE(eligibility.accepted());
    CHECK(eligibility.reason == GpuModelEligibilityReason::NoModel);
    CHECK_FALSE(eligibility.cpu_fallback_available);
    CHECK(gpu_model_eligibility_reason_name(eligibility.reason) == "no_model");
}

TEST_CASE("GPU model eligibility exposes accepted and unsupported states",
          "[gpu_audio][eligibility]") {
    const GpuModelEligibility accepted{true, GpuModelEligibilityReason::None, 384, true};
    CHECK(accepted.accepted());
    CHECK(gpu_model_eligibility_reason_name(accepted.reason) == "none");

    const GpuModelEligibility unsupported{false, GpuModelEligibilityReason::UnsupportedSampleRate,
                                          0, true};
    CHECK_FALSE(unsupported.accepted());
    CHECK(gpu_model_eligibility_reason_name(unsupported.reason) == "sample_rate_unsupported");
}

TEST_CASE("WaveNet descriptors map to stable capability reasons", "[gpu_audio][eligibility]") {
    const GpuWaveNetLayerDescriptor layer{1, 1, 1, 1, 1, 1, false, false, true, {}};
    const GpuWaveNetDescriptor descriptor{32, 48'000, 1, 1.0f, {&layer, 1}, 8};

    CHECK(evaluate_gpu_wavenet_eligibility(descriptor, 384, true).accepted());
    CHECK(evaluate_gpu_wavenet_eligibility(descriptor, 384, true).latency_samples == 384);
    CHECK(evaluate_gpu_wavenet_eligibility(descriptor, 384, true).cpu_fallback_available);

    const auto unsupported_rate =
        evaluate_gpu_wavenet_eligibility({32, 44'100, 1, 1.0f, {&layer, 1}, 8});
    CHECK(unsupported_rate.reason == GpuModelEligibilityReason::UnsupportedSampleRate);
    CHECK_FALSE(unsupported_rate.cpu_fallback_available);

    const auto unsupported_stream =
        evaluate_gpu_wavenet_eligibility({32, 48'000, 2, 1.0f, {&layer, 1}, 8});
    CHECK(unsupported_stream.reason == GpuModelEligibilityReason::UnsupportedRouting);

    const auto no_model = evaluate_gpu_wavenet_eligibility({});
    CHECK(no_model.reason == GpuModelEligibilityReason::NoModel);
    CHECK_FALSE(no_model.cpu_fallback_available);

    const auto no_model_with_fallback = evaluate_gpu_wavenet_eligibility({}, 384, true);
    CHECK_FALSE(no_model_with_fallback.accepted());
    CHECK(no_model_with_fallback.reason == GpuModelEligibilityReason::NoModel);
    CHECK(no_model_with_fallback.latency_samples == 0);
    CHECK(no_model_with_fallback.cpu_fallback_available);

    const auto zero_block =
        evaluate_gpu_wavenet_eligibility({0, 48'000, 1, 1.0f, {&layer, 1}, 8}, 0, true);
    CHECK(zero_block.reason == GpuModelEligibilityReason::UnsupportedBlockSize);
    CHECK(zero_block.cpu_fallback_available);

    const auto malformed =
        evaluate_gpu_wavenet_eligibility({32, 48'000, 1, 1.0f, {&layer, 1}, 7}, 0, true);
    CHECK(malformed.reason == GpuModelEligibilityReason::UnsupportedShape);
}
