// The public header comes first so this translation unit proves it compiles on
// its own, with nothing included ahead of it.
#include <pulp/gpu_audio/gpu_audio_types.hpp>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("gpu_audio_types.hpp compiles as the first include", "[gpu_audio][headers]") {
    using namespace pulp::gpu_audio;
    STATIC_REQUIRE(static_cast<int>(GpuAudioProvider::Unknown) == 0);
    STATIC_REQUIRE(static_cast<int>(GpuAudioProvider::Dawn) == 1);
    STATIC_REQUIRE(static_cast<int>(MissPolicy::Silence) == 0);
    STATIC_REQUIRE(static_cast<int>(MissPolicy::CpuFallback) == 2);
}
