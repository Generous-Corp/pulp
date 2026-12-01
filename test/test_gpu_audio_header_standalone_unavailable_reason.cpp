// The public header comes first so this translation unit proves it compiles on
// its own, with nothing included ahead of it.
#include <pulp/gpu_audio/gpu_audio_unavailable_reason.hpp>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("gpu_audio_unavailable_reason.hpp compiles as the first include",
          "[gpu_audio][headers]") {
    using Reason = pulp::gpu_audio::GpuAudioUnavailableReason;
    STATIC_REQUIRE(static_cast<int>(Reason::None) == 0);
    STATIC_REQUIRE(static_cast<int>(Reason::NotPrepared) == 8);
}
