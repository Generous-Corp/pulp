#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>
#include <pulp/signal/fast_math.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>

using namespace pulp::signal;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

namespace {

#if defined(_MSC_VER)
#define PULP_TEST_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define PULP_TEST_NOINLINE __attribute__((noinline))
#else
#define PULP_TEST_NOINLINE
#endif

PULP_TEST_NOINLINE float runtime_sin_cycles(float phase, FastTrigProfile profile) {
    return FastMath::sin_cycles(phase, profile);
}

#undef PULP_TEST_NOINLINE

std::uint32_t positive_float_ulp_distance(float lhs, float rhs) {
    const auto lhs_bits = std::bit_cast<std::uint32_t>(lhs);
    const auto rhs_bits = std::bit_cast<std::uint32_t>(rhs);
    return lhs_bits > rhs_bits ? lhs_bits - rhs_bits : rhs_bits - lhs_bits;
}

// Exact approximation removed by the landed exp2 correctness fix. Keeping it
// test-local proves the dense oracle rejects the former production behavior.
float prior_pulp_cubic_exp2(float x) noexcept {
    const float integral = std::floor(x);
    const float fractional = x - integral;
    const float polynomial =
        1.0f + fractional * (0.6931472f + fractional * (0.2402265f + fractional * 0.0558015f));
    return polynomial * std::ldexp(1.0f, static_cast<int>(integral));
}

} // namespace

TEST_CASE("FastMath tanh approximation", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::tanh(0.0f), WithinAbs(0.0, 0.001));
    REQUIRE_THAT(FastMath::tanh(1.0f), WithinAbs(std::tanh(1.0f), 0.001));
    REQUIRE_THAT(FastMath::tanh(-1.0f), WithinAbs(std::tanh(-1.0f), 0.001));
    REQUIRE_THAT(FastMath::tanh(3.0f), WithinAbs(std::tanh(3.0f), 0.01));
    REQUIRE_THAT(FastMath::tanh(-4.0f), WithinAbs(std::tanh(-4.0f), 0.001));
    REQUIRE_THAT(FastMath::tanh(4.0f), WithinAbs(std::tanh(4.0f), 0.001));
    REQUIRE_THAT(FastMath::tanh(-5.0f), WithinAbs(-1.0, 0.001));
    REQUIRE_THAT(FastMath::tanh(5.0f), WithinAbs(1.0, 0.001));
}

TEST_CASE("FastMath tanh stays within its minimax bound at sample points", "[signal][fast_math]") {
    constexpr float values[] = {-5.0f, -4.0f, -3.0f, -1.0f, -0.25f, 0.0f,
                                0.25f, 1.0f,  3.0f,  4.0f,  5.0f};
    for (float value : values)
        REQUIRE_THAT(FastMath::tanh(value),
                     WithinAbs(std::tanh(static_cast<double>(value)), 5.7e-5));
}

TEST_CASE("FastMath tanh holds its bound over every float from 2^-12 to its clamp",
          "[signal][fast_math]") {
    // Exhaustive over the fitted range (about 1.1e8 floats; tanh() is odd
    // exactly, so the negative half is the same). The two tails are bounded
    // analytically below rather than enumerated.
    constexpr double kBound = 5.7e-5;
    const std::uint32_t first = std::bit_cast<std::uint32_t>(0x1p-12f);
    const std::uint32_t last = std::bit_cast<std::uint32_t>(FastMath::kTanhClamp);
    double worst = 0.0;
    for (std::uint32_t bits = first; bits <= last; ++bits) {
        const float x = std::bit_cast<float>(bits);
        worst = std::max(worst, std::abs(static_cast<double>(FastMath::tanh(x)) -
                                         std::tanh(static_cast<double>(x))));
    }
    INFO("worst error on [2^-12, kTanhClamp]: " << worst);
    REQUIRE(worst < kBound);
    // Below 2^-12: tanh(x) = x(1 - x^2/3 + ...) and tanh() = x * a0 * (1 + O(x^2)),
    // so the error is |x| times |1 - a0| (2.4e-4) plus O(x^2) terms: under
    // 2^-12 * 2.5e-4 = 6.1e-8. Spot checks down to the subnormals:
    for (float x : {0x1p-12f, 0x1p-13f, 1e-6f, 1e-20f, 1e-38f, 1e-44f})
        REQUIRE(std::abs(static_cast<double>(FastMath::tanh(x)) -
                         std::tanh(static_cast<double>(x))) < 6.2e-8);
    // Beyond the clamp: tanh() is the constant edge = tanh(kTanhClamp) while
    // std::tanh rises from tanh(kTanhClamp) toward 1, so the error there is
    // at most max(|edge - tanh(kTanhClamp)|, 1 - edge).
    const double edge = FastMath::tanh(FastMath::kTanhClamp);
    REQUIRE(std::abs(edge - std::tanh(static_cast<double>(FastMath::kTanhClamp))) < kBound);
    REQUIRE(1.0 - edge < kBound);
}

TEST_CASE("FastMath tanh clamps its argument where its rational reaches one",
          "[signal][fast_math]") {
    // Beyond the clamp the result is the rational at the clamp point, the same
    // for every larger magnitude: strictly inside +/-1 and within 1e-6 of it
    // (the 2^-21 numerator scale plus rounding, which differs with and
    // without fused multiply-add).
    const float edge = FastMath::tanh(FastMath::kTanhClamp);
    REQUIRE(edge < 1.0f);
    REQUIRE(edge > 1.0f - 1.0e-6f);
    for (float x : {5.5f, 7.0f, 100.0f, 1e30f, std::numeric_limits<float>::infinity()}) {
        REQUIRE(FastMath::tanh(x) == edge);
        REQUIRE(FastMath::tanh(-x) == -edge);
    }
    REQUIRE(std::isnan(FastMath::tanh(std::numeric_limits<float>::quiet_NaN())));
    // Continuous at the clamp: no step, unlike saturating the output at 4.
    const float below = FastMath::tanh(std::nextafter(FastMath::kTanhClamp, 0.0f));
    REQUIRE(edge - below < 1.0e-6f);
    REQUIRE(FastMath::tanh(4.0001f) - FastMath::tanh(3.9999f) < 1.0e-5f);
}

namespace {

/// Worst absolute error against double `std::tanh`, plus the largest output,
/// over every `stride`-th non-negative float up to `limit`.
template <typename F>
std::pair<double, float> tanh_error_scan(F&& approx, std::uint32_t stride, float limit) {
    double worst = 0.0;
    float largest = 0.0f;
    for (std::uint32_t bits = 0;; bits += stride) {
        const float x = std::bit_cast<float>(bits);
        if (!(x <= limit))
            break;
        const float y = approx(x);
        worst =
            std::max(worst, std::abs(static_cast<double>(y) - std::tanh(static_cast<double>(x))));
        largest = std::max(largest, y);
    }
    return {worst, largest};
}

} // namespace

TEST_CASE("FastMath tanh_minimax holds its worst-case bound across the float range",
          "[signal][fast_math]") {
    // A stride co-prime with the mantissa walks every binade densely. The same
    // scan over tanh() must see that function's 5.7e-5 equiripple worst case,
    // which shows the instrument resolves errors at that level.
    const auto pade = tanh_error_scan([](float x) { return FastMath::tanh(x); }, 101u, 30.0f);
    const auto minimax =
        tanh_error_scan([](float x) { return FastMath::tanh_minimax(x); }, 101u, 30.0f);
    const auto recursive =
        tanh_error_scan([](float x) { return FastMath::tanh_minimax_recursive(x); }, 101u, 30.0f);
    REQUIRE(pade.first > 5.5e-5);
    REQUIRE(pade.first < 5.8e-5);
    REQUIRE(pade.second < 1.0f);
    REQUIRE(minimax.first < 3.8e-6);
    REQUIRE(recursive.first < 3.8e-6);
    REQUIRE(pade.first / minimax.first > 10.0);
    REQUIRE(minimax.second == 1.0f);
    REQUIRE(recursive.second == 1.0f);

    // Every float around the worst case (|x| near 4.745), where the stride
    // above lands only every hundredth value.
    double local = 0.0;
    for (float x = 4.6f; x < 4.9f; x = std::nextafter(x, 5.0f)) {
        const float y = FastMath::tanh_minimax(x);
        local =
            std::max(local, std::abs(static_cast<double>(y) - std::tanh(static_cast<double>(x))));
        REQUIRE(FastMath::tanh_minimax(-x) == -y);
    }
    INFO("worst error near |x| = 4.745: " << local);
    REQUIRE(local < 3.8e-6);
}

TEST_CASE("FastMath tanh_minimax is odd, unit-slope, and seamless at its clamp",
          "[signal][fast_math]") {
    for (float x : {1e-30f, 1e-6f, 0.1f, 0.5f, 1.0f, 2.5f, 6.99f, 7.0f, 7.01f, 1e6f}) {
        REQUIRE(FastMath::tanh_minimax(-x) == -FastMath::tanh_minimax(x));
        REQUIRE(std::abs(FastMath::tanh_minimax(x)) <= 1.0f);
    }
    REQUIRE(FastMath::tanh_minimax(0.0f) == 0.0f);
    // Unit small-signal gain is a constraint of the fit, not a fitted outcome.
    REQUIRE_THAT(FastMath::tanh_minimax(1e-4f) / 1e-4f, WithinAbs(1.0, 1e-6));
    // f(7) = 1 and f'(7) = 0 (before the 2^-21 numerator scale): approaching
    // the clamp from inside, the value is already within the tail error of 1
    // and has stopped rising.
    REQUIRE_THAT(FastMath::tanh_minimax(6.999f), WithinAbs(1.0, 2e-6));
    REQUIRE(FastMath::tanh_minimax(7.5f) == 1.0f);
    REQUIRE(FastMath::tanh_minimax(-7.5f) == -1.0f);
    REQUIRE(FastMath::tanh_minimax(std::numeric_limits<float>::max()) == 1.0f);
    REQUIRE(std::isnan(FastMath::tanh_minimax(std::numeric_limits<float>::quiet_NaN())));
    REQUIRE(FastMath::tanh_minimax(4.0001f) - FastMath::tanh_minimax(3.9999f) < 1.0e-6f);
}

TEST_CASE("FastMath tanh_minimax_recursive is the minimax fit in Estrin form",
          "[signal][fast_math]") {
    // The same coefficients as tanh_minimax_rational(), evaluated as two
    // independent halves per cubic. Horner order rounds differently at some of
    // these inputs, so this pins the evaluation form the ladder relies on.
    constexpr float kScale = 1.0f - 0x1p-21f;
    const auto estrin = [](float x) {
        const float t = x * x;
        const float t2 = t * t;
        const float num =
            x * ((kScale + t * (1.2183626499918065e-01f * kScale)) +
                 t2 * (2.1714800492144003e-03f * kScale + t * (3.4510574788349538e-06f * kScale)));
        const float den = (1.0f + t * 4.5515217250939749e-01f) +
                          t2 * (2.0577605545641264e-02f + t * 1.3105688057792639e-04f);
        return num / den;
    };
    int differs_from_horner = 0;
    for (int i = 0; i <= 1400; ++i) {
        const float x = -7.0f + 0.01f * static_cast<float>(i);
        REQUIRE(FastMath::tanh_minimax_recursive(x) == estrin(x));
        REQUIRE(std::abs(FastMath::tanh_minimax_recursive(x) - FastMath::tanh_minimax(x)) <
                1.0e-6f);
        if (FastMath::tanh_minimax_recursive(x) != FastMath::tanh_minimax(x))
            ++differs_from_horner;
    }
    // The pin above is meaningful only if the two forms round apart somewhere.
    REQUIRE(differs_from_horner > 0);
    REQUIRE(FastMath::tanh_minimax_recursive(7.5f) == 1.0f);
    REQUIRE(FastMath::tanh_minimax_recursive(-7.5f) == -1.0f);
    REQUIRE(std::isnan(FastMath::tanh_minimax_recursive(std::numeric_limits<float>::quiet_NaN())));
    for (float x : {1e-30f, 0.5f, 2.5f, 6.99f})
        REQUIRE(FastMath::tanh_minimax_recursive(-x) == -FastMath::tanh_minimax_recursive(x));
    // The ladder's realtime_efficient saturator is this function.
    for (float x : {-3.0f, -0.25f, 0.0f, 0.7f, 6.5f})
        REQUIRE(ladder_tanh_profiled<LadderSaturation::realtime_efficient>(x) ==
                FastMath::tanh_minimax_recursive(x));
}

TEST_CASE("FastMath tanh_minimax block form agrees with the scalar form", "[signal][fast_math]") {
    // Lengths straddle the 16-sample vector step so both the vector body and
    // the scalar tail run; the in-place call exercises output == input.
    for (std::size_t count :
         {std::size_t{1}, std::size_t{15}, std::size_t{16}, std::size_t{37}, std::size_t{1000}}) {
        std::vector<float> input(count);
        for (std::size_t i = 0; i < count; ++i)
            input[i] = 12.0f * std::sin(0.7f * static_cast<float>(i) + 0.3f);
        std::vector<float> output(count, 0.0f);
        FastMath::tanh_minimax(input.data(), output.data(), count);
        std::vector<float> in_place = input;
        FastMath::tanh_minimax(in_place.data(), in_place.data(), count);
        for (std::size_t i = 0; i < count; ++i) {
            const float x = input[i];
            INFO("count " << count << " x " << x);
            REQUIRE(in_place[i] == output[i]);
            REQUIRE(std::abs(output[i]) <= 1.0f);
            REQUIRE(std::abs(static_cast<double>(output[i]) - std::tanh(static_cast<double>(x))) <
                    3.8e-6);
            // Inside the clamp the two forms evaluate the same rational.
            if (std::abs(x) <= 7.0f)
                REQUIRE(output[i] == FastMath::tanh_minimax(x));
            else
                REQUIRE(std::abs(output[i] - FastMath::tanh_minimax(x)) < 5e-7f);
        }
    }
    // Every float in [0, 8] by stride, through the vector body.
    std::vector<float> xs;
    for (std::uint32_t bits = 0;; bits += 4099u) {
        const float x = std::bit_cast<float>(bits);
        if (!(x <= 8.0f))
            break;
        xs.push_back(x);
        xs.push_back(-x);
    }
    std::vector<float> ys(xs.size());
    FastMath::tanh_minimax(xs.data(), ys.data(), xs.size());
    double worst = 0.0;
    for (std::size_t i = 0; i < xs.size(); ++i)
        worst = std::max(
            worst, std::abs(static_cast<double>(ys[i]) - std::tanh(static_cast<double>(xs[i]))));
    REQUIRE(worst < 3.8e-6);
}

TEST_CASE("FastMath sin approximation", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::sin(0.0f), WithinAbs(0.0, 0.01));
    REQUIRE_THAT(FastMath::sin(1.5707963f), WithinAbs(1.0, 0.01)); // pi/2
    REQUIRE_THAT(FastMath::sin(3.1415926f), WithinAbs(0.0, 0.02)); // pi
    REQUIRE_THAT(FastMath::sin(-1.5707963f), WithinAbs(-1.0, 0.01));
}

TEST_CASE("FastMath trigonometry wraps large phases", "[signal][fast_math][issue-645]") {
    constexpr float pi = 3.14159265f;
    constexpr float two_pi = 6.28318530f;

    REQUIRE_THAT(FastMath::sin(two_pi + pi * 0.5f), WithinAbs(1.0f, 0.01f));
    REQUIRE_THAT(FastMath::sin(-two_pi - pi * 0.5f), WithinAbs(-1.0f, 0.01f));
    REQUIRE_THAT(FastMath::cos(-two_pi), WithinAbs(1.0f, 0.01f));
}

TEST_CASE("FastMath bounded-cycle trig profiles meet their float error budgets",
          "[signal][fast_math][trig-profile]") {
    constexpr std::size_t sample_count = 1u << 17;
    double efficient_max_error = 0.0;
    double precise_max_error = 0.0;
    for (std::size_t i = 0; i < sample_count; ++i) {
        const float phase = static_cast<float>(i) / static_cast<float>(sample_count);
        const double expected =
            std::sin(2.0 * std::acos(-1.0) * static_cast<double>(phase));
        efficient_max_error = std::max(
            efficient_max_error,
            std::abs(static_cast<double>(FastMath::sin_cycles<
                         FastTrigProfile::realtime_efficient>(phase)) -
                     expected));
        precise_max_error = std::max(
            precise_max_error,
            std::abs(static_cast<double>(FastMath::sin_cycles<
                         FastTrigProfile::realtime_precise>(phase)) -
                     expected));
    }

    REQUIRE(efficient_max_error <= 1.2e-4);
    REQUIRE(precise_max_error <= 2.5e-7);
}

TEST_CASE("FastMath bounded-cycle runtime dispatch preserves semantic profiles",
          "[signal][fast_math][trig-profile]") {
    constexpr float phases[] = {0.0f, 0.125f, 0.25f, 0.5f, 0.75f, 0.875f};
    for (const float phase : phases) {
        REQUIRE(runtime_sin_cycles(phase, FastTrigProfile::reference) ==
                FastMath::sin_cycles<FastTrigProfile::reference>(phase));
        REQUIRE(runtime_sin_cycles(phase, FastTrigProfile::realtime_efficient) ==
                FastMath::sin_cycles<FastTrigProfile::realtime_efficient>(phase));
        REQUIRE(runtime_sin_cycles(phase, FastTrigProfile::realtime_precise) ==
                FastMath::sin_cycles<FastTrigProfile::realtime_precise>(phase));
    }
    const auto invalid = static_cast<FastTrigProfile>(std::numeric_limits<std::uint8_t>::max());
    REQUIRE(runtime_sin_cycles(0.375f, invalid) ==
            FastMath::sin_cycles<FastTrigProfile::reference>(0.375f));
}

#if defined(__APPLE__) && defined(__clang__)
TEST_CASE("FastMath Apple four-wide precise sine meets the scalar error budget",
          "[signal][fast_math][trig-profile][simd]") {
    constexpr std::size_t sample_count = 1u << 17;
    double maximum = 0.0;
    double scalar_parity_maximum = 0.0;
    for (std::size_t i = 0; i < sample_count; i += 4) {
        const simd_float4 phase = simd_make_float4(
            static_cast<float>(i) / static_cast<float>(sample_count),
            static_cast<float>(i + 1) / static_cast<float>(sample_count),
            static_cast<float>(i + 2) / static_cast<float>(sample_count),
            static_cast<float>(i + 3) / static_cast<float>(sample_count));
        const simd_float4 actual = FastMath::sin_cycles_precise(phase);
        for (std::size_t lane = 0; lane < 4; ++lane) {
            const double expected = std::sin(
                2.0 * std::acos(-1.0) * static_cast<double>(phase[lane]));
            maximum = std::max(
                maximum,
                std::abs(static_cast<double>(actual[lane]) - expected));
            const double scalar = FastMath::sin_cycles<
                FastTrigProfile::realtime_precise>(phase[lane]);
            scalar_parity_maximum = std::max(
                scalar_parity_maximum,
                std::abs(static_cast<double>(actual[lane]) - scalar));
        }
    }
    REQUIRE(maximum <= 2.5e-7);
    REQUIRE(scalar_parity_maximum <= 2.5e-7);
}
#endif

TEST_CASE("FastMath cos approximation", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::cos(0.0f), WithinAbs(1.0, 0.01));
    REQUIRE_THAT(FastMath::cos(1.5707963f), WithinAbs(0.0, 0.02));  // pi/2
    REQUIRE_THAT(FastMath::cos(3.1415926f), WithinAbs(-1.0, 0.02)); // pi
}

TEST_CASE("FastMath exp2 common values", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::exp2(0.0f), WithinAbs(1.0, 0.01));
    REQUIRE_THAT(FastMath::exp2(1.0f), WithinAbs(2.0, 0.01));
    REQUIRE_THAT(FastMath::exp2(3.0f), WithinAbs(8.0, 0.05));
    REQUIRE_THAT(FastMath::exp2(-1.0f), WithinAbs(0.5, 0.01));
    REQUIRE_THAT(FastMath::exp2(-1.5f), WithinAbs(std::exp2(-1.5f), 0.01));
    REQUIRE_THAT(FastMath::exp2(0.5f), WithinAbs(std::sqrt(2.0f), 0.01));
}

TEST_CASE("FastMath exp2 preserves ordering across integer boundaries", "[signal][fast_math]") {
    const float below = FastMath::exp2(1.999f);
    const float exact = FastMath::exp2(2.0f);
    const float above = FastMath::exp2(2.001f);

    REQUIRE(below < exact);
    REQUIRE(exact < above);
    REQUIRE_THAT(exact, WithinAbs(4.0f, 0.01f));
}

TEST_CASE("FastMath exp2 covers fractional octaves across zero", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::exp2(-0.5f), WithinAbs(std::exp2(-0.5f), 0.01f));
    REQUIRE_THAT(FastMath::exp2(1.25f), WithinRel(std::exp2(1.25f), 0.01f));
    REQUIRE_THAT(FastMath::exp2(7.75f), WithinRel(std::exp2(7.75f), 0.01f));
}

TEST_CASE("FastMath exp2 defines exceptional and range-edge results", "[signal][fast_math]") {
    constexpr auto infinity = std::numeric_limits<float>::infinity();
    constexpr auto quiet_nan = std::numeric_limits<float>::quiet_NaN();

    REQUIRE(std::isnan(FastMath::exp2(quiet_nan)));
    REQUIRE(FastMath::exp2(infinity) == infinity);
    REQUIRE(FastMath::exp2(-infinity) == 0.0f);
    REQUIRE_FALSE(std::signbit(FastMath::exp2(-infinity)));
    REQUIRE(FastMath::exp2(128.0f) == infinity);
    REQUIRE(FastMath::exp2(-150.0f) == 0.0f);
    REQUIRE(FastMath::exp2(-149.0f) == std::numeric_limits<float>::denorm_min());
}

TEST_CASE("FastMath exp2 follows the audio callback floating-point mode",
          "[signal][fast_math]") {
    volatile float exponent = -149.0f;
    float standard = 0.0f;
    float actual = 0.0f;
    {
        ScopedFlushDenormals flush_denormals;
        standard = std::exp2(exponent);
        actual = FastMath::exp2(exponent);
    }

    INFO("callback-mode std::exp2(-149)=" << standard
                                          << " FastMath::exp2(-149)=" << actual);
    REQUIRE(actual == standard);
    REQUIRE(actual >= 0.0f);
    REQUIRE_FALSE(std::signbit(actual));
}

TEST_CASE("FastMath exp2 returns every integer power exactly under gradual underflow",
          "[signal][fast_math]") {
    for (int exponent = -149; exponent <= 127; ++exponent)
        REQUIRE(FastMath::exp2(static_cast<float>(exponent)) == std::ldexp(1.0f, exponent));
}

TEST_CASE("FastMath exp2 is continuous and monotonic at integer boundaries",
          "[signal][fast_math]") {
    constexpr auto negative_infinity = -std::numeric_limits<float>::infinity();
    constexpr auto positive_infinity = std::numeric_limits<float>::infinity();

    for (int exponent = -149; exponent <= 127; ++exponent) {
        const float boundary = static_cast<float>(exponent);
        const float below = FastMath::exp2(std::nextafter(boundary, negative_infinity));
        const float exact = FastMath::exp2(boundary);
        const float above = FastMath::exp2(std::nextafter(boundary, positive_infinity));
        REQUIRE(below <= exact);
        REQUIRE(exact <= above);
    }
}

TEST_CASE("FastMath exp2 agrees with a dense double-precision oracle", "[signal][fast_math]") {
    constexpr std::size_t sample_count = 1'000'001;
    constexpr double first = -150.0;
    constexpr double last = 128.0;
    std::uint32_t maximum_ulp_error = 0;
    std::uint32_t prior_maximum_ulp_error = 0;

    for (std::size_t index = 0; index < sample_count; ++index) {
        const float exponent =
            static_cast<float>(first + (last - first) * static_cast<double>(index) /
                                           static_cast<double>(sample_count - 1));
        const double exact = std::exp2(static_cast<double>(exponent));
        const float oracle = static_cast<float>(exact);
        const float actual = FastMath::exp2(exponent);
        maximum_ulp_error =
            std::max(maximum_ulp_error, positive_float_ulp_distance(actual, oracle));
        if (std::isfinite(oracle)) {
            prior_maximum_ulp_error =
                std::max(prior_maximum_ulp_error,
                         positive_float_ulp_distance(prior_pulp_cubic_exp2(exponent), oracle));
        }
    }

    INFO("max ULP error = " << maximum_ulp_error);
    INFO("planted prior approximation max ULP error = " << prior_maximum_ulp_error);
    REQUIRE(maximum_ulp_error <= 1);
    REQUIRE(prior_maximum_ulp_error > 1);
}

TEST_CASE("FastMath exp2 round trips through the standard logarithm where finite and normal",
          "[signal][fast_math]") {
    constexpr std::size_t sample_count = 100'001;
    constexpr float first = -126.0f;
    constexpr float last = 127.0f;
    float maximum_absolute_error = 0.0f;

    for (std::size_t index = 0; index < sample_count; ++index) {
        const float exponent = first + (last - first) * static_cast<float>(index) /
                                           static_cast<float>(sample_count - 1);
        const float roundtrip = std::log2(FastMath::exp2(exponent));
        maximum_absolute_error = std::max(maximum_absolute_error, std::abs(roundtrip - exponent));
    }

    INFO("max exp2/log2 roundtrip absolute error = " << maximum_absolute_error);
    REQUIRE(maximum_absolute_error < 2.0e-5f);
}

TEST_CASE("FastMath exp2 has bounded relative and cents error in the DSP domain",
          "[signal][fast_math]") {
    constexpr std::size_t sample_count = 1'000'001;
    constexpr double first = -126.0;
    constexpr double last = 127.0;
    double maximum_relative_error = 0.0;
    double maximum_cents_error = 0.0;

    for (std::size_t index = 0; index < sample_count; ++index) {
        const float exponent =
            static_cast<float>(first + (last - first) * static_cast<double>(index) /
                                           static_cast<double>(sample_count - 1));
        const double exact = std::exp2(static_cast<double>(exponent));
        const double actual = static_cast<double>(FastMath::exp2(exponent));
        const double ratio = actual / exact;
        maximum_relative_error = std::max(maximum_relative_error, std::abs(ratio - 1.0));
        maximum_cents_error = std::max(maximum_cents_error, std::abs(1200.0 * std::log2(ratio)));
    }

    INFO("max relative error = " << maximum_relative_error);
    INFO("max cents error = " << maximum_cents_error);
    REQUIRE(maximum_relative_error < 1.0e-7);
    REQUIRE(maximum_cents_error < 0.0002);
}

TEST_CASE("FastMath exp2 preserves pitch and audio-rate FM products", "[signal][fast_math]") {
    constexpr double reference_hz = 440.0;
    constexpr double sample_rate = 192'000.0;
    double maximum_pitch_cents_error = 0.0;
    double maximum_fm_phase_error = 0.0;
    bool all_fm_increments_are_positive_and_finite = true;

    for (int cent = -12'000; cent <= 12'000; ++cent) {
        const float octaves = static_cast<float>(cent) / 1200.0f;
        const double expected_hz = reference_hz * std::exp2(static_cast<double>(octaves));
        const double actual_hz = reference_hz * static_cast<double>(FastMath::exp2(octaves));
        maximum_pitch_cents_error = std::max(maximum_pitch_cents_error,
                                             std::abs(1200.0 * std::log2(actual_hz / expected_hz)));
    }

    for (int step = -32'768; step <= 32'768; ++step) {
        const float modulation_octaves = static_cast<float>(step) / 4096.0f;
        const double expected_increment =
            reference_hz * std::exp2(static_cast<double>(modulation_octaves)) / sample_rate;
        const double actual_increment =
            reference_hz * static_cast<double>(FastMath::exp2(modulation_octaves)) / sample_rate;
        maximum_fm_phase_error =
            std::max(maximum_fm_phase_error, std::abs(actual_increment - expected_increment));
        all_fm_increments_are_positive_and_finite &=
            std::isfinite(actual_increment) && actual_increment > 0.0;
    }

    INFO("max pitch error = " << maximum_pitch_cents_error << " cents");
    INFO("max FM phase-increment error = " << maximum_fm_phase_error);
    REQUIRE(all_fm_increments_are_positive_and_finite);
    REQUIRE(maximum_pitch_cents_error < 0.001);
    REQUIRE(maximum_fm_phase_error < 1.0e-6);
}

TEST_CASE("FastMath log2 approximation", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::log2(1.0f), WithinAbs(0.0, 0.01));
    REQUIRE_THAT(FastMath::log2(2.0f), WithinAbs(1.0, 0.01));
    REQUIRE_THAT(FastMath::log2(8.0f), WithinAbs(3.0, 0.02));
    REQUIRE_THAT(FastMath::log2(0.5f), WithinAbs(-1.0, 0.02));
}

TEST_CASE("FastMath log2 handles normalized power-of-two range", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::log2(0.25f), WithinAbs(-2.0f, 0.02f));
    REQUIRE_THAT(FastMath::log2(16.0f), WithinAbs(4.0f, 0.02f));
    REQUIRE_THAT(FastMath::log2(1024.0f), WithinAbs(10.0f, 0.02f));
}

TEST_CASE("FastMath log2 tracks mantissa-heavy values", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::log2(1.5f), WithinAbs(std::log2(1.5f), 0.02f));
    REQUIRE_THAT(FastMath::log2(3.25f), WithinAbs(std::log2(3.25f), 0.04f));
    REQUIRE_THAT(FastMath::log2(96.0f), WithinAbs(std::log2(96.0f), 0.03f));
}

TEST_CASE("FastMath pow approximation", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::pow(2.0f, 3.0f), WithinAbs(8.0, 0.1));
    REQUIRE_THAT(FastMath::pow(10.0f, 2.0f), WithinAbs(100.0, 1.0));
    REQUIRE_THAT(FastMath::pow(0.5f, 2.0f), WithinAbs(0.25, 0.01));
}

TEST_CASE("FastMath pow and reciprocal guard edge inputs", "[signal][fast_math][issue-645]") {
    REQUIRE_THAT(FastMath::pow(0.0f, 2.0f), WithinAbs(0.0f, 0.001f));
    REQUIRE_THAT(FastMath::pow(-2.0f, 3.0f), WithinAbs(0.0f, 0.001f));
    REQUIRE_THAT(FastMath::pow(4.0f, 0.5f), WithinAbs(2.0f, 0.05f));

    REQUIRE_THAT(FastMath::rcp(4.0f), WithinAbs(0.25f, 0.001f));
    REQUIRE_THAT(FastMath::rcp(-2.0f), WithinAbs(-0.5f, 0.001f));
}

TEST_CASE("FastMath pow handles fractional and identity exponents", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::pow(9.0f, 0.5f), WithinAbs(3.0f, 0.08f));
    REQUIRE_THAT(FastMath::pow(7.0f, 0.0f), WithinAbs(1.0f, 0.02f));
    REQUIRE_THAT(FastMath::pow(1.0f, 32.0f), WithinAbs(1.0f, 0.02f));
}

TEST_CASE("FastMath db_to_gain", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::db_to_gain(0.0f), WithinAbs(1.0, 0.01));
    REQUIRE_THAT(FastMath::db_to_gain(6.0f), WithinAbs(std::pow(10.0f, 6.0f / 20.0f), 0.05));
    REQUIRE_THAT(FastMath::db_to_gain(-6.0f), WithinAbs(std::pow(10.0f, -6.0f / 20.0f), 0.02));
    REQUIRE_THAT(FastMath::db_to_gain(-60.0f), WithinAbs(0.001, 0.001));
}

TEST_CASE("FastMath gain_to_db", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::gain_to_db(1.0f), WithinAbs(0.0, 0.1));
    REQUIRE_THAT(FastMath::gain_to_db(2.0f), WithinAbs(6.02, 0.1));
    REQUIRE_THAT(FastMath::gain_to_db(0.5f), WithinAbs(-6.02, 0.1));
    REQUIRE(FastMath::gain_to_db(0.0f) < -100.0f);
}

TEST_CASE("FastMath gain conversion handles negative silence floor",
          "[signal][fast_math][issue-645]") {
    REQUIRE_THAT(FastMath::gain_to_db(-1.0f), WithinAbs(-200.0f, 0.001f));
    REQUIRE(FastMath::db_to_gain(-120.0f) > 0.0f);
    REQUIRE(FastMath::db_to_gain(-120.0f) < 0.00001f);
}

TEST_CASE("FastMath rsqrt approximation", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::rsqrt(1.0f), WithinAbs(1.0, 0.02));
    REQUIRE_THAT(FastMath::rsqrt(4.0f), WithinAbs(0.5, 0.02));
    REQUIRE_THAT(FastMath::rsqrt(0.25f), WithinAbs(2.0, 0.05));
}

TEST_CASE("FastMath soft_clip", "[signal][fast_math]") {
    REQUIRE_THAT(FastMath::soft_clip(0.0f), WithinAbs(0.0, 0.001));
    REQUIRE_THAT(FastMath::soft_clip(0.5f), WithinAbs(0.481, 0.01));
    REQUIRE_THAT(FastMath::soft_clip(1.5f), WithinAbs(1.0, 0.001));
    REQUIRE_THAT(FastMath::soft_clip(-1.5f), WithinAbs(-1.0, 0.001));
    REQUIRE_THAT(FastMath::soft_clip(2.0f), WithinAbs(1.0, 0.001));
    REQUIRE_THAT(FastMath::soft_clip(-2.0f), WithinAbs(-1.0, 0.001));
    // Symmetry
    REQUIRE_THAT(FastMath::soft_clip(0.3f), WithinAbs(-FastMath::soft_clip(-0.3f), 0.001));
}

TEST_CASE("FastMath clamp_unit", "[signal][fast_math]") {
    REQUIRE(FastMath::clamp_unit(1.0f) == 1.0f);
    REQUIRE(FastMath::clamp_unit(-1.0f) == -1.0f);
    REQUIRE(FastMath::clamp_unit(0.5f) == 0.5f);
    REQUIRE(FastMath::clamp_unit(2.0f) == 1.0f);
    REQUIRE(FastMath::clamp_unit(-2.0f) == -1.0f);
}

TEST_CASE("FastMath tanh is odd within unclamped range", "[signal][fast_math]") {
    for (float value : {0.125f, 0.75f, 2.5f, 3.75f}) {
        REQUIRE_THAT(FastMath::tanh(value), WithinAbs(-FastMath::tanh(-value), 1e-6f));
    }
}

TEST_CASE("FastMath exp2 and log2 round trip powers", "[signal][fast_math]") {
    for (float exponent : {-3.0f, -1.0f, 0.0f, 2.0f, 5.0f}) {
        const float value = FastMath::exp2(exponent);
        REQUIRE_THAT(FastMath::log2(value), WithinAbs(exponent, 0.02f));
    }
}

TEST_CASE("FastMath gain conversion round trips common levels", "[signal][fast_math]") {
    for (float db : {-24.0f, -12.0f, 0.0f, 12.0f}) {
        REQUIRE_THAT(FastMath::gain_to_db(FastMath::db_to_gain(db)), WithinAbs(db, 1.2f));
    }
}

TEST_CASE("FastMath soft clip is monotonic across control points", "[signal][fast_math]") {
    float previous = FastMath::soft_clip(-2.0f);
    for (float value : {-1.5f, -1.0f, -0.25f, 0.0f, 0.25f, 1.0f, 1.5f, 2.0f}) {
        const float clipped = FastMath::soft_clip(value);
        REQUIRE(clipped >= previous);
        previous = clipped;
    }
}

TEST_CASE("FastMath exp2 is monotonic across fractional octaves", "[signal][fast_math]") {
    float previous = FastMath::exp2(-2.0f);
    for (float exponent : {-1.5f, -0.25f, 0.0f, 0.5f, 1.25f, 2.0f}) {
        float next = FastMath::exp2(exponent);
        REQUIRE(next > previous);
        previous = next;
    }
}

TEST_CASE("FastMath log2 orders common gain ratios", "[signal][fast_math]") {
    REQUIRE(FastMath::log2(0.25f) < FastMath::log2(0.5f));
    REQUIRE(FastMath::log2(0.5f) < FastMath::log2(1.0f));
    REQUIRE(FastMath::log2(1.0f) < FastMath::log2(2.0f));
    REQUIRE(FastMath::log2(2.0f) < FastMath::log2(4.0f));
}

namespace {

// FastMath::tanh's contract written with early returns: the argument clamped
// to +/-kTanhClamp, then the [5/4] rational with its numerator scaled by
// 1 - 2^-21.
float tanh_reference(float x) {
    if (std::isnan(x))
        return x;
    if (x < -FastMath::kTanhClamp)
        x = -FastMath::kTanhClamp;
    if (x > FastMath::kTanhClamp)
        x = FastMath::kTanhClamp;
    constexpr float kScale = 1.0f - 0x1p-21f;
    const float t = x * x;
    return x *
           (0.9997622141279201f * kScale +
            t * (0.10092608875679396f * kScale + t * (0.0006321601824242231f * kScale))) /
           (1.0f + t * (0.4335808440239807f + t * 0.01240458813388444f));
}

double ulp_of(double value) {
    const float f = static_cast<float>(std::abs(value));
    return static_cast<double>(std::nextafter(f, std::numeric_limits<float>::infinity()) - f);
}

} // namespace

TEST_CASE("FastMath::tanh is bit-identical to its clamped rational contract",
          "[signal][fast-math][tanh]") {
    std::size_t mismatches = 0;
    for (float x = -12.0f; x <= 12.0f; x += 1.0e-4f) {
        const float a = FastMath::tanh(x);
        const float b = tanh_reference(x);
        mismatches += std::bit_cast<std::uint32_t>(a) != std::bit_cast<std::uint32_t>(b);
    }
    CHECK(mismatches == 0);
    const float edge = tanh_reference(FastMath::kTanhClamp);
    CHECK(FastMath::tanh(4.0f) == tanh_reference(4.0f));
    CHECK(FastMath::tanh(-4.0f) == tanh_reference(-4.0f));
    CHECK(FastMath::tanh(1.0e30f) == edge);
    CHECK(FastMath::tanh(-1.0e30f) == -edge);
    CHECK(FastMath::tanh(std::numeric_limits<float>::infinity()) == edge);
    CHECK(FastMath::tanh(-std::numeric_limits<float>::infinity()) == -edge);
    CHECK(std::isnan(FastMath::tanh(std::numeric_limits<float>::quiet_NaN())));
}

TEST_CASE("FastMath::log10_accurate stays within a few ulps of libm",
          "[signal][fast-math][decibel]") {
    double worst_ulps = 0.0;
    for (float x = 1.0e-10f; x < 1.0e6f; x *= 1.0001f) {
        const double reference = std::log10(static_cast<double>(x));
        const double err =
            std::abs(static_cast<double>(pulp::signal::FastMath::log10_accurate(x)) - reference);
        // Near log10(x) = 0 the result ulp shrinks without bound; hold those
        // inputs to an absolute error instead.
        if (std::abs(reference) < 1.0e-3)
            CHECK(err < 1.0e-9);
        else
            worst_ulps = std::max(worst_ulps, err / ulp_of(reference));
    }
    CHECK(worst_ulps <= 4.0);
    CHECK(pulp::signal::FastMath::log10_accurate(1.0f) == 0.0f);
    CHECK(pulp::signal::FastMath::log10_accurate(1000.0f) == 3.0f);
    CHECK(pulp::signal::FastMath::log10_accurate(1.0e-10f) ==
          static_cast<float>(std::log10(static_cast<double>(1.0e-10f))));
}

TEST_CASE("FastMath::exp10_accurate stays within a few parts in 1e7 of libm and saturates like pow",
          "[signal][fast-math][decibel]") {
    double worst = 0.0;
    for (float x = -37.0f; x < 38.0f; x += 1.0e-4f) {
        const double reference = std::pow(10.0, static_cast<double>(x));
        worst = std::max(
            worst,
            std::abs(static_cast<double>(pulp::signal::FastMath::exp10_accurate(x)) - reference) /
                reference);
    }
    CHECK(worst < 2.0e-7);
    CHECK(pulp::signal::FastMath::exp10_accurate(0.0f) == 1.0f);
    CHECK(std::isinf(pulp::signal::FastMath::exp10_accurate(39.0f)));
    CHECK(std::isinf(pulp::signal::FastMath::exp10_accurate(1.0e30f)));
    CHECK(pulp::signal::FastMath::exp10_accurate(-46.0f) == 0.0f);
    CHECK(pulp::signal::FastMath::exp10_accurate(-1.0e30f) == 0.0f);
    CHECK_FALSE(std::signbit(pulp::signal::FastMath::exp10_accurate(-1.0e30f)));
    // Gradual underflow keeps the subnormal range, as std::pow does.
    const float sub = pulp::signal::FastMath::exp10_accurate(-40.0f);
    CHECK(sub > 0.0f);
    CHECK(std::abs(static_cast<double>(sub) - 1.0e-40) / 1.0e-40 < 1.0e-3);
}

TEST_CASE("Bit-operation selects match the conditionals they replace",
          "[signal][fast-math][select]") {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(pulp::signal::detail::select_bits(true, 1.5f, -2.0f) == 1.5f);
    CHECK(pulp::signal::detail::select_bits(false, 1.5f, -2.0f) == -2.0f);
    CHECK(std::isnan(pulp::signal::detail::select_bits(true, nan, 0.0f)));
    CHECK(std::signbit(pulp::signal::detail::select_bits(false, 0.0f, -0.0f)));
    CHECK(pulp::signal::detail::select_bits(true, 2.0, 3.0) == 2.0);
    std::size_t mismatches = 0;
    for (std::uint32_t bits = 0; bits < 0x7f800000u; bits += 4099) {
        for (const float sign : {1.0f, -1.0f}) {
            const float x = sign * std::bit_cast<float>(bits);
            mismatches +=
                std::bit_cast<std::uint32_t>(pulp::signal::detail::tanh_accurate_bits(x)) !=
                std::bit_cast<std::uint32_t>(FastMath::tanh_accurate(x));
            mismatches +=
                std::bit_cast<std::uint32_t>(pulp::signal::detail::snap_to_zero_bits(x)) !=
                std::bit_cast<std::uint32_t>(pulp::signal::snap_to_zero(x));
        }
    }
    CHECK(mismatches == 0);
    CHECK(std::isnan(pulp::signal::detail::tanh_accurate_bits(nan)));
    CHECK(std::isnan(pulp::signal::detail::snap_to_zero_bits(nan)));
}

TEST_CASE("FastMath log2 stays accurate across mantissas and exponents",
          "[signal][fast_math][log2-contract]") {
    double worst = 0.0;
    for (int exponent = -126; exponent <= 127; ++exponent) {
        for (int i = 0; i < 257; ++i) {
            const float x = std::ldexp(1.0f + static_cast<float>(i) / 257.0f, exponent);
            const double expected = std::log2(static_cast<double>(x));
            worst = std::max(worst, std::abs(static_cast<double>(FastMath::log2(x)) - expected));
        }
    }
    INFO("maximum absolute log2 error = " << worst);
    REQUIRE(worst < 1.6e-5);
}

TEST_CASE("FastMath log2 is ordered across power-of-two boundaries",
          "[signal][fast_math][log2-contract]") {
    for (int exponent = -125; exponent <= 127; ++exponent) {
        const float x = std::ldexp(1.0f, exponent);
        const float below = std::nextafter(x, 0.0f);
        const float above = std::nextafter(x, std::numeric_limits<float>::infinity());
        REQUIRE(FastMath::log2(below) <= FastMath::log2(x));
        REQUIRE(FastMath::log2(x) <= FastMath::log2(above));
        REQUIRE(FastMath::log2(x) == static_cast<float>(exponent));
    }
}

TEST_CASE("FastMath log2 preserves standard range-edge results",
          "[signal][fast_math][log2-contract]") {
    const float inf = std::numeric_limits<float>::infinity();
    REQUIRE(FastMath::log2(0.0f) == -inf);
    REQUIRE(FastMath::log2(-0.0f) == -inf);
    REQUIRE(FastMath::log2(inf) == inf);
    REQUIRE(std::isnan(FastMath::log2(-1.0f)));
    REQUIRE(std::isnan(FastMath::log2(-inf)));
    REQUIRE(std::isnan(FastMath::log2(std::numeric_limits<float>::quiet_NaN())));
    if (!denormals_are_flushed()) {
        for (int exponent = -149; exponent < -126; ++exponent)
            REQUIRE(FastMath::log2(std::ldexp(1.0f, exponent)) == static_cast<float>(exponent));
    }
}

TEST_CASE("FastMath logarithmic gain and power conversions match numeric references",
          "[signal][fast_math][log2-contract]") {
    double worst_db = 0.0;
    for (int i = -12000; i <= 2400; ++i) {
        const float db = static_cast<float>(i) / 100.0f;
        const float gain = static_cast<float>(std::pow(10.0, static_cast<double>(db) / 20.0));
        worst_db =
            std::max(worst_db, std::abs(static_cast<double>(FastMath::gain_to_db(gain)) - db));
    }
    INFO("maximum decibel error = " << worst_db);
    REQUIRE(worst_db < 2.0e-5);
    for (const float base : {0.49f, 0.99f, 1.9f, 3.9f, 7.9f}) {
        for (const float exponent : {-2.0f, 0.5f, 1.0f, 2.0f})
            REQUIRE_THAT(FastMath::pow(base, exponent),
                         WithinRel(std::pow(static_cast<double>(base), exponent), 1e-6));
    }
}
