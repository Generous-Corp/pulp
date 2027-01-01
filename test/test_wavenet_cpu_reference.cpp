#include "../tools/gpu_roofline/wavenet_cpu_reference.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <vector>

TEST_CASE("WaveNet CPU reference multiplies input mixin in double precision", "[wavenet][cpu]") {
    pulp::tools::wavenet::ModelShape model;
    model.arrays = {{1, 1, 1, 1, false, {1}}};
    constexpr float mixin = 0x1.0008p-1f;
    // Only the input mixin feeds tanh. The head and output scale are unity.
    const std::vector<float> weights{0.0f, 0.0f, 0.0f, mixin, 0.0f, 0.0f, 1.0f, 1.0f};
    constexpr float sample = 0x1.0008p0f;
    const auto actual =
        pulp::tools::wavenet::cpu_reference(model, weights, {sample, -sample, 0.0f});
    // (1 + 2^-13)^2 / 2 includes a 2^-27 term that float multiplication loses.
    const double expected = std::tanh(0.5 + 0x1p-13 + 0x1p-27);
    REQUIRE(actual.size() == 3);
    REQUIRE(std::abs(actual[0] - expected) <= 1e-15);
    REQUIRE(std::abs(actual[1] + expected) <= 1e-15);
    REQUIRE(actual[2] == 0.0);
    REQUIRE(pulp::tools::wavenet::cpu_reference(model, weights, {}).empty());
}
