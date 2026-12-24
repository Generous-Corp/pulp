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
