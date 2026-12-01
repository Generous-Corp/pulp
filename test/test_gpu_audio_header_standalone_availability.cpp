// The public header comes first so this translation unit proves it compiles on
// its own, with nothing included ahead of it.
#include <pulp/gpu_audio/gpu_audio_availability.hpp>

#include <catch2/catch_test_macros.hpp>

#include <type_traits>

TEST_CASE("gpu_audio_availability.hpp compiles as the first include", "[gpu_audio][headers]") {
    using pulp::gpu_audio::ScopedGpuAudioForce;
    STATIC_REQUIRE_FALSE(std::is_copy_constructible_v<ScopedGpuAudioForce>);
    STATIC_REQUIRE(static_cast<int>(pulp::gpu_audio::GpuAudioForce::None) == 0);
    const pulp::gpu_audio::GpuAdapterFacts facts;
    CHECK_FALSE(facts.queried);
    CHECK_FALSE(facts.adapter_found);
    CHECK(facts.max_storage_buffer_binding_size == 0);
}
