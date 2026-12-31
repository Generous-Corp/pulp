#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "harness/rt_allocation_probe.hpp"
#include "support/denormal_tail.hpp"

#include <pulp/signal/filter_design.hpp>
#include <pulp/signal/iir_design.hpp>
#include <pulp/signal/sos_cascade.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

using namespace pulp::signal;
using Catch::Matchers::WithinAbs;

namespace {

template <typename T> struct Df1State {
    long double x1{}, x2{}, y1{}, y2{};
};

template <typename T>
std::vector<long double> oracle_impulse(std::span<const BiquadCoefficientsT<T>> sos,
                                        std::size_t count) {
    std::vector<Df1State<T>> states(sos.size());
    std::vector<long double> result(count);
    for (std::size_t n = 0; n < count; ++n) {
        long double value = n == 0 ? 1.0L : 0.0L;
        for (std::size_t i = 0; i < sos.size(); ++i) {
            const auto& c = sos[i];
            auto& s = states[i];
            const long double output =
                static_cast<long double>(c.b0) * value + static_cast<long double>(c.b1) * s.x1 +
                static_cast<long double>(c.b2) * s.x2 - static_cast<long double>(c.a1) * s.y1 -
                static_cast<long double>(c.a2) * s.y2;
            s.x2 = s.x1;
            s.x1 = value;
            s.y2 = s.y1;
            s.y1 = output;
            value = output;
        }
        result[n] = value;
    }
    return result;
}

template <typename T>
long double oracle_magnitude(std::span<const BiquadCoefficientsT<T>> sos, long double frequency,
                             long double sample_rate) {
    const long double pi = std::acos(-1.0L);
    const auto z1 = std::polar(1.0L, -2.0L * pi * frequency / sample_rate);
    const auto z2 = z1 * z1;
    std::complex<long double> response{1.0L, 0.0L};
    for (const auto& c : sos) {
        response *=
            (static_cast<long double>(c.b0) + static_cast<long double>(c.b1) * z1 +
             static_cast<long double>(c.b2) * z2) /
            (1.0L + static_cast<long double>(c.a1) * z1 + static_cast<long double>(c.a2) * z2);
    }
    return std::abs(response);
}

template <typename Sample, typename Coeff>
void require_impulse_matches(std::span<const BiquadCoefficientsT<Coeff>> sos,
                             long double tolerance) {
    SosCascadeT<Sample, 8> cascade;
    REQUIRE(cascade.prepare(8));
    REQUIRE(cascade.set_coefficients(sos) == SosCascadeInstallStatus::installed);
    const auto expected = oracle_impulse(sos, 512);
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const Sample input = i == 0 ? Sample{1} : Sample{0};
        REQUIRE(std::abs(static_cast<long double>(cascade.process(input)) - expected[i]) <=
                tolerance);
    }
}

template <typename Sample, typename Coeff>
void require_frequency_matches(std::span<const BiquadCoefficientsT<Coeff>> sos,
                               long double tolerance) {
    constexpr long double sample_rate = 48000.0L;
    // Integer-bin frequencies over the measured window remove projection
    // leakage from this executor-vs-polynomial comparison.
    for (long double frequency : {187.5L, 750.0L, 2250.0L, 6000.0L, 15000.0L}) {
        SosCascadeT<Sample, 8> cascade;
        REQUIRE(cascade.prepare(8));
        REQUIRE(cascade.set_coefficients(sos) == SosCascadeInstallStatus::installed);
        const long double omega = 2.0L * std::acos(-1.0L) * frequency / sample_rate;
        long double sin_sum = 0.0L;
        long double cos_sum = 0.0L;
        constexpr int warmup = 8192;
        constexpr int measured = 8192;
        for (int n = 0; n < warmup + measured; ++n) {
            const long double phase = omega * static_cast<long double>(n);
            const auto output = cascade.process(static_cast<Sample>(std::sin(phase)));
            if (n >= warmup) {
                sin_sum += static_cast<long double>(output) * std::sin(phase);
                cos_sum += static_cast<long double>(output) * std::cos(phase);
            }
        }
        const long double measured_gain = 2.0L * std::hypot(sin_sum, cos_sum) / measured;
        REQUIRE(std::abs(measured_gain - oracle_magnitude(sos, frequency, sample_rate)) <=
                tolerance);
    }
}

template <typename Sample> void require_design_families() {
    auto butterworth = FilterDesign::butterworth_lowpass(8, 2200.0f, 48000.0f);
    auto chebyshev = IirDesign::chebyshev1_lowpass(8, 2200.0f, 0.75f, 48000.0f);
    auto elliptic = IirDesign::elliptic_lowpass(8, 2200.0f, 0.5f, 60.0f, 48000.0f);
    const long double impulse_tolerance = std::is_same_v<Sample, float> ? 4e-6L : 2e-13L;
    const long double frequency_tolerance = std::is_same_v<Sample, float> ? 2e-3L : 1.5e-3L;
    require_impulse_matches<Sample>(std::span<const BiquadCoefficients>{butterworth},
                                    impulse_tolerance);
    require_impulse_matches<Sample>(std::span<const BiquadCoefficients>{chebyshev},
                                    impulse_tolerance);
    require_impulse_matches<Sample>(std::span<const BiquadCoefficients>{elliptic},
                                    impulse_tolerance);
    require_frequency_matches<Sample>(std::span<const BiquadCoefficients>{butterworth},
                                      frequency_tolerance);
    require_frequency_matches<Sample>(std::span<const BiquadCoefficients>{chebyshev},
                                      frequency_tolerance);
    require_frequency_matches<Sample>(std::span<const BiquadCoefficients>{elliptic},
                                      frequency_tolerance);
}

template <typename Sample> void require_strict_stability_boundary() {
    const BiquadCoefficientsT<Sample> near_boundary{
        Sample{1}, Sample{0}, Sample{0}, Sample{1.5},
        std::nextafter(Sample{0.5}, Sample{1})};
    const BiquadCoefficientsT<Sample> on_boundary{
        Sample{1}, Sample{0}, Sample{0}, Sample{1.5}, Sample{0.5}};
    REQUIRE(biquad_is_stable(near_boundary));
    REQUIRE_FALSE(biquad_is_stable(on_boundary));
    auto negative_near_boundary = near_boundary;
    negative_near_boundary.a1 = -negative_near_boundary.a1;
    auto negative_on_boundary = on_boundary;
    negative_on_boundary.a1 = -negative_on_boundary.a1;
    REQUIRE(biquad_is_stable(negative_near_boundary));
    REQUIRE_FALSE(biquad_is_stable(negative_on_boundary));

    const Sample inside_unit = std::nextafter(Sample{1}, Sample{0});
    REQUIRE(biquad_is_stable(BiquadCoefficientsT<Sample>{
        Sample{1}, Sample{0}, Sample{0}, Sample{0}, inside_unit}));
    REQUIRE_FALSE(biquad_is_stable(BiquadCoefficientsT<Sample>{
        Sample{1}, Sample{0}, Sample{0}, Sample{0}, Sample{1}}));
    REQUIRE(biquad_is_stable(BiquadCoefficientsT<Sample>{
        Sample{1}, Sample{0}, Sample{0}, Sample{0}, -inside_unit}));
    REQUIRE_FALSE(biquad_is_stable(BiquadCoefficientsT<Sample>{
        Sample{1}, Sample{0}, Sample{0}, Sample{0}, Sample{-1}}));

    SosCascadeT<Sample, 1> cascade;
    REQUIRE(cascade.prepare(1));
    const std::array stable{near_boundary};
    REQUIRE(cascade.set_coefficients(std::span{stable}) ==
            SosCascadeInstallStatus::installed);
    const std::array unstable{on_boundary};
    REQUIRE(cascade.set_coefficients(std::span{unstable}) ==
            SosCascadeInstallStatus::unstable);
}

} // namespace

TEST_CASE("SOS cascade matches independent DF1 and complex-response oracles",
          "[signal][sos-cascade][oracle]") {
    SECTION("float") {
        require_design_families<float>();
    }
    SECTION("double") {
        require_design_families<double>();
    }
}

TEST_CASE("SOS cascade installation is whole-cascade transactional",
          "[signal][sos-cascade][contract]") {
    SosCascadeT<float, 4> cascade, unchanged;
    REQUIRE(cascade.prepare(2));
    REQUIRE(unchanged.prepare(2));
    const auto valid = FilterDesign::butterworth_lowpass(4, 2000.0f, 48000.0f);
    REQUIRE(cascade.set_coefficients(std::span{valid}) == SosCascadeInstallStatus::installed);
    REQUIRE(unchanged.set_coefficients(std::span{valid}) == SosCascadeInstallStatus::installed);
    const auto before = cascade.coefficients(0);
    static_cast<void>(cascade.process(1.0f));
    static_cast<void>(unchanged.process(1.0f));

    REQUIRE_FALSE(cascade.prepare(0));
    REQUIRE(cascade.process(0.0f) == unchanged.process(0.0f));
    REQUIRE_FALSE(cascade.prepare(5));
    REQUIRE(cascade.process(0.0f) == unchanged.process(0.0f));

    auto bad = valid;
    bad[1].a2 = 1.0f;
    REQUIRE(cascade.set_coefficients(std::span{bad}) == SosCascadeInstallStatus::unstable);
    REQUIRE(cascade.coefficients(0).b0 == before.b0);
    REQUIRE(cascade.process(0.0f) == unchanged.process(0.0f));

    bad = valid;
    bad[1].b0 = std::numeric_limits<float>::infinity();
    REQUIRE(cascade.set_coefficients(std::span{bad}) == SosCascadeInstallStatus::non_finite);
    REQUIRE(cascade.coefficients(0).b0 == before.b0);
    REQUIRE(cascade.process(0.0f) == unchanged.process(0.0f));

    std::array<BiquadCoefficients, 3> too_many{};
    REQUIRE(cascade.set_coefficients(std::span{too_many}) ==
            SosCascadeInstallStatus::over_capacity);
    REQUIRE(cascade.size() == 2);
    REQUIRE(cascade.process(0.0f) == unchanged.process(0.0f));

    std::array<BiquadCoefficientsT<double>, 2> overflow{};
    overflow[1].b0 = std::numeric_limits<double>::max();
    REQUIRE(cascade.set_coefficients(std::span{overflow}) == SosCascadeInstallStatus::non_finite);
    REQUIRE(cascade.process(0.0f) == unchanged.process(0.0f));

    for (int i = 0; i < 64; ++i)
        REQUIRE(cascade.process(0.0f) == unchanged.process(0.0f));
}

TEST_CASE("SOS cascade sanitizes non-finite intermediate lanes without hiding final faults",
          "[signal][sos-cascade][faults]") {
    const std::array<BiquadCoefficients, 5> intermediate_fault{{
        {2.0f, 1.0f, 0.0f, 0.0f, 0.0f},
        {1.0f, 1.0f, 0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
    }};
    const float huge = std::numeric_limits<float>::max();

    SosCascadeT<float, 2> scalar;
    REQUIRE(scalar.prepare(2));
    REQUIRE(scalar.set_coefficients(std::span(intermediate_fault).first<2>()) ==
            SosCascadeInstallStatus::installed);
    REQUIRE(scalar.process(huge) == 0.0f);
    REQUIRE(std::isfinite(scalar.process(1.0f)));

    SosCascadeT<float, 8> left;
    SosCascadeT<float, 8> right;
    REQUIRE(left.prepare(5));
    REQUIRE(right.prepare(5));
    REQUIRE(left.set_coefficients(std::span(intermediate_fault)) ==
            SosCascadeInstallStatus::installed);
    const std::array<BiquadCoefficients, 5> identity{{
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
    }};
    REQUIRE(right.set_coefficients(std::span(identity)) == SosCascadeInstallStatus::installed);
    std::array<float, 64> left_buffer{};
    std::array<float, 64> right_buffer{};
    left_buffer.fill(0.125f);
    right_buffer.fill(0.25f);
    left_buffer[0] = huge;
    SosCascadeT<float, 8>::process_stereo(left, right, left_buffer.data(), right_buffer.data(),
                                          left_buffer.size());
    REQUIRE(left_buffer[0] == 0.0f);
    REQUIRE(std::all_of(left_buffer.begin() + 1, left_buffer.end(),
                        [](float sample) { return std::isfinite(sample); }));
    REQUIRE(right_buffer[0] == 0.25f);
    REQUIRE(std::all_of(right_buffer.begin(), right_buffer.end(),
                        [](float sample) { return sample == 0.25f; }));

    SosCascadeT<float, 2> finite_wide;
    REQUIRE(finite_wide.prepare(2));
    const std::array<BiquadCoefficients, 2> compensating{{
        {4.0f, 0.0f, 0.0f, -0.5f, 0.0f},
        {0.25f, 0.0f, 0.0f, 0.0f, 0.0f},
    }};
    REQUIRE(finite_wide.set_coefficients(std::span(compensating)) ==
            SosCascadeInstallStatus::installed);
    std::array<float, 1> finite_buffer{huge};
    finite_wide.process(finite_buffer.data(), finite_buffer.size());
    REQUIRE(finite_buffer[0] == huge);
    REQUIRE(std::isfinite(finite_wide.process(0.125f)));

    // Exercise both directions of the block/scalar boundary after the wide
    // pass has seen a finite double intermediate outside float range.
    std::array<float, 64> mixed_buffer{};
    mixed_buffer.fill(0.125f);
    mixed_buffer[0] = huge;
    finite_wide.process(mixed_buffer.data(), mixed_buffer.size());
    REQUIRE(std::all_of(mixed_buffer.begin(), mixed_buffer.end(),
                        [](float sample) { return std::isfinite(sample); }));
    REQUIRE(std::isfinite(finite_wide.process(0.125f)));

    // A normal signal follows the same double DF1 recurrence as the wide
    // block path; keep a bitwise reference to catch accidental arithmetic
    // changes while repairing overflow handling.
    const std::array<BiquadCoefficients, 2> normal_coefficients{{
        {0.25f, 0.5f, 0.25f, -0.3f, 0.12f},
        {0.5f, 0.0f, -0.5f, -0.2f, 0.08f},
    }};
    SosCascade normal;
    REQUIRE(normal.prepare(2));
    REQUIRE(normal.set_coefficients(std::span(normal_coefficients)) ==
            SosCascadeInstallStatus::installed);
    std::array<float, 32> normal_buffer{};
    for (std::size_t i = 0; i < normal_buffer.size(); ++i)
        normal_buffer[i] = 0.2f * std::sin(static_cast<float>(i) * 0.17f);
    auto expected_normal = normal_buffer;
    std::array<double, 2> x1{}, x2{}, y1{}, y2{};
    for (float& sample : expected_normal) {
        double value = sample;
        for (std::size_t k = 0; k < normal_coefficients.size(); ++k) {
            const auto& c = normal_coefficients[k];
            const double feed = (c.b0 * value + c.b1 * x1[k]) + (c.b2 * x2[k] - c.a2 * y2[k]);
            const double y = -c.a1 * y1[k] + feed;
            x2[k] = x1[k];
            x1[k] = value;
            y2[k] = y1[k];
            y1[k] = y;
            value = y;
        }
        sample = static_cast<float>(value);
    }
    normal.process(normal_buffer.data(), normal_buffer.size());
    REQUIRE(std::memcmp(normal_buffer.data(), expected_normal.data(),
                        normal_buffer.size() * sizeof(float)) == 0);

    SosCascadeT<float, 1> final_fault;
    REQUIRE(final_fault.prepare(1));
    const std::array<BiquadCoefficients, 1> gain{{{2.0f, 0.0f, 0.0f, 0.0f, 0.0f}}};
    REQUIRE(final_fault.set_coefficients(std::span(gain)) == SosCascadeInstallStatus::installed);
    REQUIRE_FALSE(std::isfinite(final_fault.process(huge)));
}

TEST_CASE("Wide SOS history survives block boundaries and clears overflowing scalar state",
          "[signal][sos-cascade][state-overflow]") {
    using Cascade = SosCascadeT<float, 2>;
    const float huge = std::numeric_limits<float>::max();
    for (float sign : {-1.0f, 1.0f}) {
        for (bool second_delay : {false, true}) {
            CAPTURE(sign, second_delay);
            const std::array<BiquadCoefficients, 2> coefficients{{
                {2.0f, 0.0f, 0.0f, 0.0f, 0.0f},
                {0.5f, second_delay ? 0.0f : 1.0f, second_delay ? 1.0f : 0.0f, 0.0f, 0.0f},
            }};
            Cascade mono, left, right;
            for (auto* cascade : {&mono, &left, &right}) {
                REQUIRE(cascade->prepare(2));
                REQUIRE(cascade->set_coefficients(std::span(coefficients)) ==
                        SosCascadeInstallStatus::installed);
            }
            std::array<float, 64> l{}, r{};
            l.back() = sign * huge;
            r.back() = 0.125f;
            Cascade::process_stereo(left, right, l.data(), r.data(), l.size());
            float impulse = sign * huge;
            mono.process(&impulse, 1);
            CHECK(impulse == sign * huge);
            CHECK(l.back() == impulse);
            CHECK(r.back() == 0.125f);

            for (auto cascade : {mono, left}) {
                CHECK(cascade.process(0.125f) == 0.125f);
                CHECK(cascade.process(0.0f) == (second_delay ? 0.0f : 0.25f));
                CHECK(cascade.process(0.0f) == (second_delay ? 0.25f : 0.0f));
            }
            CHECK(right.process(0.0f) == (second_delay ? 0.0f : 0.25f));
            CHECK(right.process(0.0f) == (second_delay ? 0.25f : 0.0f));

            mono.process(nullptr, 0);
            std::array<float, 2> continuation{second_delay ? 0.0f : -sign * huge, -sign * huge};
            mono.process(continuation.data(), second_delay ? 2 : 1);
            CHECK(continuation[second_delay ? 1 : 0] == sign * huge);

            auto retuned = coefficients;
            retuned[1].b0 = 0.25f;
            REQUIRE(
                left.set_coefficients(std::span(retuned), SosCascadeTransition::preserve_state) ==
                SosCascadeInstallStatus::installed);
            CHECK(left.process(0.125f) == 0.0625f);
            left.reset();
            CHECK(left.process(0.0f) == 0.0f);
            CHECK(left.process(0.0f) == 0.0f);
        }
    }
}

TEST_CASE("SOS cascade stability validation preserves strict numeric boundaries",
          "[signal][sos-cascade][stability]") {
    SECTION("float") {
        require_strict_stability_boundary<float>();
    }
    SECTION("double") {
        require_strict_stability_boundary<double>();
    }
}

TEST_CASE("SOS cascade installs coefficient precision independently of sample precision",
          "[signal][sos-cascade][precision]") {
    const auto float_design = IirDesign::chebyshev1_lowpass(6, 2400.0f, 0.5f, 48000.0f);
    std::vector<BiquadCoefficientsT<double>> double_design;
    for (const auto& c : float_design)
        double_design.push_back({c.b0, c.b1, c.b2, c.a1, c.a2});

    SosCascadeT<float, 4> float_executor;
    SosCascadeT<double, 4> double_executor;
    REQUIRE(float_executor.prepare(4));
    REQUIRE(double_executor.prepare(4));
    REQUIRE(float_executor.set_coefficients(std::span{double_design}) ==
            SosCascadeInstallStatus::installed);
    REQUIRE(double_executor.set_coefficients(std::span{float_design}) ==
            SosCascadeInstallStatus::installed);
    for (int i = 0; i < 512; ++i) {
        const float input = i == 0 ? 1.0f : 0.0f;
        REQUIRE_THAT(float_executor.process(input),
                     WithinAbs(static_cast<float>(double_executor.process(input)), 4e-6f));
    }
}

TEST_CASE("SOS cascade prepared capacity and bypass are explicit",
          "[signal][sos-cascade][capacity]") {
    SosCascadeT<double, 4> cascade;
    std::array<BiquadCoefficients, 1> identity{};
    REQUIRE(cascade.set_coefficients(std::span{identity}) == SosCascadeInstallStatus::not_prepared);
    REQUIRE_FALSE(cascade.prepare(0));
    REQUIRE_FALSE(cascade.prepare(5));
    REQUIRE(cascade.prepare(3));
    REQUIRE(cascade.capacity() == 3);
    REQUIRE(cascade.set_coefficients(std::span<const BiquadCoefficients>{}) ==
            SosCascadeInstallStatus::installed);
    REQUIRE(cascade.process(0.375) == 0.375);
}

TEST_CASE("SOS cascade replacement policy controls recursive tails",
          "[signal][sos-cascade][transition]") {
    const auto first = FilterDesign::butterworth_lowpass(4, 1200.0f, 48000.0f);
    const auto second = FilterDesign::butterworth_lowpass(4, 5000.0f, 48000.0f);
    SosCascadeT<float, 4> preserve, reset, fresh;
    for (auto* cascade : {&preserve, &reset, &fresh})
        REQUIRE(cascade->prepare(4));
    REQUIRE(preserve.set_coefficients(std::span{first}) == SosCascadeInstallStatus::installed);
    REQUIRE(reset.set_coefficients(std::span{first}) == SosCascadeInstallStatus::installed);
    for (int i = 0; i < 32; ++i) {
        static_cast<void>(preserve.process(i == 0 ? 1.0f : 0.0f));
        static_cast<void>(reset.process(i == 0 ? 1.0f : 0.0f));
    }
    REQUIRE(preserve.set_coefficients(std::span{second}, SosCascadeTransition::preserve_state) ==
            SosCascadeInstallStatus::installed);
    REQUIRE(reset.set_coefficients(std::span{second}, SosCascadeTransition::reset_state) ==
            SosCascadeInstallStatus::installed);
    REQUIRE(fresh.set_coefficients(std::span{second}) == SosCascadeInstallStatus::installed);
    REQUIRE(std::abs(preserve.process(0.0f)) > 1e-7f);
    REQUIRE(reset.process(0.0f) == fresh.process(0.0f));
    reset.reset();
    fresh.reset();
    REQUIRE(reset.process(0.25f) == fresh.process(0.25f));

    SosCascadeT<float, 4> resized;
    Biquad first_reference, second_reference;
    REQUIRE(resized.prepare(4));
    REQUIRE(resized.set_coefficients(std::span{first}) == SosCascadeInstallStatus::installed);
    first_reference.set_coefficients(first[0]);
    second_reference.set_coefficients(first[1]);
    for (int i = 0; i < 16; ++i) {
        const float input = i == 0 ? 1.0f : 0.0f;
        static_cast<void>(resized.process(input));
        static_cast<void>(second_reference.process(first_reference.process(input)));
    }
    REQUIRE(
        resized.set_coefficients(std::span{first}.first(1), SosCascadeTransition::preserve_state) ==
        SosCascadeInstallStatus::installed);
    REQUIRE_THAT(resized.process(0.0f), WithinAbs(first_reference.process(0.0f), 1e-7f));
    REQUIRE(resized.set_coefficients(std::span{first}, SosCascadeTransition::preserve_state) ==
            SosCascadeInstallStatus::installed);
    second_reference.reset();
    REQUIRE_THAT(resized.process(0.0f),
                 WithinAbs(second_reference.process(first_reference.process(0.0f)), 1e-7f));
}

TEST_CASE("SOS cascade preserves caller ordering and bounded headroom",
          "[signal][sos-cascade][ordering]") {
    auto sections = IirDesign::elliptic_lowpass(8, 3000.0f, 0.5f, 70.0f, 48000.0f);
    auto reversed = sections;
    std::reverse(reversed.begin(), reversed.end());
    SosCascadeT<double, 8> forward, reverse;
    REQUIRE(forward.prepare(8));
    REQUIRE(reverse.prepare(8));
    REQUIRE(forward.set_coefficients(std::span{sections}) == SosCascadeInstallStatus::installed);
    REQUIRE(reverse.set_coefficients(std::span{reversed}) == SosCascadeInstallStatus::installed);
    REQUIRE(forward.coefficients(0).b0 == static_cast<double>(sections[0].b0));
    double peak_forward = 0.0, peak_reverse = 0.0;
    for (int n = 0; n < 8192; ++n) {
        const double input = 16.0 * std::sin(0.071 * n);
        const double a = forward.process(input), b = reverse.process(input);
        REQUIRE(std::isfinite(a));
        REQUIRE(std::isfinite(b));
        peak_forward = std::max(peak_forward, std::abs(a));
        peak_reverse = std::max(peak_reverse, std::abs(b));
        REQUIRE_THAT(a, WithinAbs(b, 2e-8));
    }
    REQUIRE(peak_forward < 32.0);
    REQUIRE(peak_reverse < 32.0);
}

TEST_CASE("SOS cascade process install and reset allocate no memory", "[signal][sos-cascade][rt]") {
    SosCascadeT<float, 8> cascade;
    auto sections = IirDesign::chebyshev2_lowpass(8, 5000.0f, 60.0f, 48000.0f);
    bool prepared = false;
    SosCascadeInstallStatus installed = SosCascadeInstallStatus::not_prepared;
    std::size_t allocation_count = 0;
    {
        pulp::test::RtAllocationProbe probe;
        prepared = cascade.prepare(8);
        installed = cascade.set_coefficients(std::span{sections});
        for (int i = 0; i < 4096; ++i)
            static_cast<void>(cascade.process(i == 0 ? 1.0f : 0.0f));
        cascade.reset();
        allocation_count = probe.allocation_count();
    }
    REQUIRE(prepared);
    REQUIRE(installed == SosCascadeInstallStatus::installed);
    REQUIRE(allocation_count == 0);
}

TEST_CASE("SOS cascade recursive tails converge to exact zero", "[signal][sos-cascade][denormal]") {
    SosCascadeT<float, 4> cascade;
    auto sections = FilterDesign::butterworth_lowpass(4, 1000.0f, 48000.0f);
    REQUIRE(cascade.prepare(4));
    REQUIRE(cascade.set_coefficients(std::span{sections}) == SosCascadeInstallStatus::installed);
    static_cast<void>(cascade.process(1.0f));
    float output = 1.0f;
    bool saw_subnormal = false;
    for (int i = 0; i < 20000; ++i) {
        output = cascade.process(0.0f);
        saw_subnormal = saw_subnormal || std::fpclassify(output) == FP_SUBNORMAL;
    }
#if !defined(__aarch64__) && !defined(_M_ARM64)
    REQUIRE_FALSE(saw_subnormal);
#endif
    // A downstream section can emit the upstream section's last pre-snap
    // normal value; the complete tail remains below four sections' snap floor.
    REQUIRE(std::abs(output) <= 4e-15f);
}

TEST_CASE("SOS cascade Release throughput stays bounded", "[signal][sos-cascade][benchmark]") {
    SosCascadeT<float, 16> cascade;
    auto sections = FilterDesign::butterworth_lowpass(32, 3000.0f, 48000.0f);
    REQUIRE(cascade.prepare(16));
    REQUIRE(sections.size() == cascade.capacity());
    REQUIRE(cascade.set_coefficients(std::span{sections}) == SosCascadeInstallStatus::installed);
    volatile float sink = 0.0f;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 1'000'000; ++i)
        sink = cascade.process(0.125f + sink * 0.0f);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    REQUIRE(std::isfinite(sink));
#ifdef NDEBUG
    REQUIRE(elapsed < std::chrono::seconds(2));
#else
    static_cast<void>(elapsed);
#endif
}

namespace {

std::vector<float> cascade_busy_signal(std::size_t n) {
    std::vector<float> s(n);
    std::uint32_t lcg = 0x5eed123u;
    for (std::size_t i = 0; i < n; ++i) {
        lcg = lcg * 1664525u + 1013904223u;
        const float noise = static_cast<float>(lcg >> 8) / 16777216.0f - 0.5f;
        const float t = static_cast<float>(i) / 48000.0f;
        s[i] = 0.5f * std::sin(6.2831853f * 220.0f * t) +
               0.3f * std::sin(6.2831853f * 3150.0f * t) + 0.2f * noise;
    }
    return s;
}

std::vector<BiquadCoefficients> peaking_bands(std::size_t count) {
    std::vector<BiquadCoefficients> bands;
    for (std::size_t k = 0; k < count; ++k) {
        Biquad design;
        design.set_coefficients(Biquad::Type::peaking,
                                100.0f * std::pow(2.0f, static_cast<float>(k % 8)) *
                                    (1.0f + 0.1f * static_cast<float>(k / 8)),
                                2.0f, 48000.0f, k % 2 ? -6.0f : 6.0f);
        bands.push_back(design.coefficients());
    }
    return bands;
}

} // namespace

TEST_CASE("SosCascade block path is bit-identical to chained Biquad sample paths",
          "[signal][sos][determinism]") {
    static constexpr int kPattern[] = {1, 63, 64, 65, 7, 128, 333, 1024, 2, 512, 31};
    const auto input = cascade_busy_signal(8192);
    // Passes longer than BiquadT::kWideStateMaxSections that contain a band
    // near the unit circle (the 100 Hz, Q 2 band) run the sample path's
    // order; shorter passes are covered by the accuracy test below.
    for (std::size_t count :
         {std::size_t{5}, std::size_t{8}, std::size_t{9}, std::size_t{13}, std::size_t{16}}) {
        INFO("sections " << count);
        const auto bands = peaking_bands(count);
        std::vector<Biquad> chain(count);
        for (std::size_t k = 0; k < count; ++k)
            chain[k].set_coefficients(bands[k]);
        SosCascadeT<float, 16> cascade;
        REQUIRE(cascade.prepare(16));
        REQUIRE(cascade.set_coefficients(std::span<const BiquadCoefficients>(bands)) ==
                SosCascadeInstallStatus::installed);

        auto expected = input;
        for (float& x : expected)
            for (auto& section : chain)
                x = section.process(x);
        auto actual = input;
        std::size_t pos = 0;
        for (std::size_t k = 0; pos < actual.size(); ++k) {
            const std::size_t block = std::min<std::size_t>(
                static_cast<std::size_t>(kPattern[k % std::size(kPattern)]), actual.size() - pos);
            cascade.process(actual.data() + pos, block);
            pos += block;
        }
        REQUIRE(std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(float)) == 0);
        // The block path wrote its state back: one more sample through each
        // path still agrees.
        float probe_chain = 0.25f;
        for (auto& section : chain)
            probe_chain = section.process(probe_chain);
        CHECK(cascade.process(0.25f) == probe_chain);
    }
}

TEST_CASE("SosCascade block path keeps preserved state across a coefficient install",
          "[signal][sos][determinism]") {
    const auto input = cascade_busy_signal(2048);
    const auto first = peaking_bands(5);
    auto second = peaking_bands(6);
    SosCascadeT<float, 16> by_block;
    SosCascadeT<float, 16> by_sample;
    REQUIRE(by_block.prepare(16));
    REQUIRE(by_sample.prepare(16));
    by_block.set_coefficients(std::span<const BiquadCoefficients>(first));
    by_sample.set_coefficients(std::span<const BiquadCoefficients>(first));
    auto a = input;
    auto b = input;
    by_block.process(a.data(), 1000);
    for (std::size_t i = 0; i < 1000; ++i)
        b[i] = by_sample.process(b[i]);
    by_block.set_coefficients(std::span<const BiquadCoefficients>(second),
                              SosCascadeTransition::preserve_state);
    by_sample.set_coefficients(std::span<const BiquadCoefficients>(second),
                               SosCascadeTransition::preserve_state);
    by_block.process(a.data() + 1000, a.size() - 1000);
    for (std::size_t i = 1000; i < b.size(); ++i)
        b[i] = by_sample.process(b[i]);
    CHECK(std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
}

TEST_CASE("SosCascade block path flushes a decaying tail without subnormal residency",
          "[signal][sos][denormal]") {
    using namespace pulp::test::denormal_tail;
    if (flush_to_zero_active())
        SKIP("this thread flushes subnormals to zero; the tail counts would be vacuous");
    constexpr std::size_t kTotal = std::size_t{1} << 18;
    Biquad design;
    design.set_coefficients(Biquad::Type::lowpass, 20.0f, 0.7071f, 48000.0f);
    const std::array<BiquadCoefficients, 3> sections{design.coefficients(), design.coefficients(),
                                                     design.coefficients()};
    for (std::size_t block : {std::size_t{64}, std::size_t{4096}, kTotal}) {
        INFO("block " << block);
        SosCascadeT<float, 4> cascade;
        REQUIRE(cascade.prepare(4));
        cascade.set_coefficients(std::span<const BiquadCoefficients>(sections));
        const auto tail =
            impulse_tail([&](float* x, int n) { cascade.process(x, static_cast<std::size_t>(n)); },
                         kTotal, block);
        REQUIRE(tail.subnormal_outputs == 0);
        REQUIRE(tail.nonzero_end > 0);
        REQUIRE(tail.nonzero_end < kTotal / 2);
    }
}

TEST_CASE("SosCascade stereo path matches two block calls bit for bit",
          "[signal][sos][determinism]") {
    static constexpr int kPattern[] = {1, 63, 64, 65, 7, 128, 333, 1024, 2, 512, 31};
    const auto left_in = cascade_busy_signal(8192);
    auto right_in = cascade_busy_signal(8192);
    for (float& x : right_in)
        x *= -0.6f;
    for (auto [left_count, right_count] :
         {std::pair<std::size_t, std::size_t>{8, 8}, {11, 11}, {3, 3}, {8, 5}}) {
        INFO("sections " << left_count << "/" << right_count);
        auto left_bands = peaking_bands(left_count);
        auto right_bands = peaking_bands(right_count);
        for (auto& c : right_bands)
            c.b0 *= 0.9f; // different coefficients per channel
        SosCascadeT<float, 16> lm, rm, lp, rp;
        for (auto* c : {&lm, &rm, &lp, &rp})
            REQUIRE(c->prepare(16));
        lm.set_coefficients(std::span<const BiquadCoefficients>(left_bands));
        lp.set_coefficients(std::span<const BiquadCoefficients>(left_bands));
        rm.set_coefficients(std::span<const BiquadCoefficients>(right_bands));
        rp.set_coefficients(std::span<const BiquadCoefficients>(right_bands));
        auto le = left_in, re = right_in, la = left_in, ra = right_in;
        std::size_t pos = 0;
        for (std::size_t k = 0; pos < le.size(); ++k) {
            const std::size_t block = std::min<std::size_t>(
                static_cast<std::size_t>(kPattern[k % std::size(kPattern)]), le.size() - pos);
            lm.process(le.data() + pos, block);
            rm.process(re.data() + pos, block);
            SosCascadeT<float, 16>::process_stereo(lp, rp, la.data() + pos, ra.data() + pos, block);
            pos += block;
        }
        CHECK(std::memcmp(la.data(), le.data(), la.size() * sizeof(float)) == 0);
        CHECK(std::memcmp(ra.data(), re.data(), ra.size() * sizeof(float)) == 0);
    }
}

TEST_CASE("SosCascade block and stereo paths track coefficient sweeps",
          "[signal][sos][modulation]") {
    // Retune with preserve_state every 32 and every 256 samples. The stereo
    // path must match the mono block path bit for bit, and the block path's
    // RMS error against the exact cascade on the same schedule must stay
    // within 3 dB of the chained per-sample sections'.
    const auto input = cascade_busy_signal(8192);
    for (const std::size_t step : {std::size_t{32}, std::size_t{256}}) {
        INFO("retune every " << step);
        SosCascadeT<float, 16> by_block, left, right;
        for (auto* c : {&by_block, &left, &right})
            REQUIRE(c->prepare(16));
        std::vector<Biquad> chain(5);
        auto a = input, l = input, r = input, expected = input;
        std::vector<double> s1(5, 0.0), s2(5, 0.0);
        double err_sample = 0.0, err_block = 0.0;
        for (std::size_t pos = 0; pos < input.size(); pos += step) {
            const float scale =
                0.5f + 0.5f * std::sin(6.2831853f * static_cast<float>(pos) / 8192.0f);
            std::vector<BiquadCoefficients> bands;
            for (int k = 0; k < 5; ++k) {
                Biquad d;
                d.set_coefficients(Biquad::Type::peaking,
                                   (0.6f + scale) * 120.0f * std::pow(2.0f, static_cast<float>(k)),
                                   1.5f, 48000.0f, k % 2 ? -5.0f : 5.0f);
                bands.push_back(d.coefficients());
                chain[static_cast<std::size_t>(k)].set_coefficients(bands.back());
            }
            for (auto* c : {&by_block, &left, &right})
                c->set_coefficients(std::span<const BiquadCoefficients>(bands),
                                    SosCascadeTransition::preserve_state);
            for (std::size_t i = pos; i < pos + step; ++i)
                for (auto& section : chain)
                    expected[i] = section.process(expected[i]);
            by_block.process(a.data() + pos, step);
            SosCascadeT<float, 16>::process_stereo(left, right, l.data() + pos, r.data() + pos,
                                                   step);
            // The exact (float64) cascade on the same schedule.
            for (std::size_t i = pos; i < pos + step; ++i) {
                double v = input[i];
                for (std::size_t k = 0; k < 5; ++k) {
                    const auto& c = bands[k];
                    const double y = static_cast<double>(c.b0) * v + s1[k];
                    s1[k] = static_cast<double>(c.b1) * v - static_cast<double>(c.a1) * y + s2[k];
                    s2[k] = static_cast<double>(c.b2) * v - static_cast<double>(c.a2) * y;
                    v = y;
                }
                err_sample += (expected[i] - v) * (expected[i] - v);
                err_block += (a[i] - v) * (a[i] - v);
            }
        }
        CHECK(10.0 * std::log10(err_block + 1e-300) <=
              10.0 * std::log10(err_sample + 1e-300) + 3.0);
        CHECK(std::memcmp(l.data(), a.data(), l.size() * sizeof(float)) == 0);
        CHECK(std::memcmp(r.data(), a.data(), r.size() * sizeof(float)) == 0);
    }
}

TEST_CASE("SosCascade short passes stay within the sample path's accuracy",
          "[signal][sos][precision]") {
    // One to BiquadT::kWideStateMaxSections sections run DF1 with double
    // state; their output must be within the chained sample paths' error
    // against a float64 cascade (+3 dB RMS), and the stereo path bit-identical.
    const auto input = cascade_busy_signal(16384);
    for (std::size_t count = 1; count <= Biquad::kWideStateMaxSections; ++count) {
        INFO("sections " << count);
        const auto bands = peaking_bands(count);
        std::vector<Biquad> chain(count);
        for (std::size_t k = 0; k < count; ++k)
            chain[k].set_coefficients(bands[k]);
        SosCascadeT<float, 16> cascade, left, right;
        for (auto* c : {&cascade, &left, &right}) {
            REQUIRE(c->prepare(16));
            REQUIRE(c->set_coefficients(std::span<const BiquadCoefficients>(bands)) ==
                    SosCascadeInstallStatus::installed);
        }
        auto expected = input, actual = input, l = input, r = input;
        for (float& x : expected)
            for (auto& section : chain)
                x = section.process(x);
        for (std::size_t pos = 0; pos < input.size(); pos += 256) {
            cascade.process(actual.data() + pos, 256);
            SosCascadeT<float, 16>::process_stereo(left, right, l.data() + pos, r.data() + pos,
                                                   256);
        }
        std::vector<double> s1(count, 0.0), s2(count, 0.0);
        double err_sample = 0.0, err_block = 0.0;
        for (std::size_t i = 0; i < input.size(); ++i) {
            double v = input[i];
            for (std::size_t k = 0; k < count; ++k) {
                const double y = static_cast<double>(bands[k].b0) * v + s1[k];
                s1[k] = static_cast<double>(bands[k].b1) * v -
                        static_cast<double>(bands[k].a1) * y + s2[k];
                s2[k] = static_cast<double>(bands[k].b2) * v - static_cast<double>(bands[k].a2) * y;
                v = y;
            }
            err_sample += (expected[i] - v) * (expected[i] - v);
            err_block += (actual[i] - v) * (actual[i] - v);
        }
        CHECK(10.0 * std::log10(err_block + 1e-300) <=
              10.0 * std::log10(err_sample + 1e-300) + 3.0);
        CHECK(std::memcmp(l.data(), actual.data(), l.size() * sizeof(float)) == 0);
        CHECK(std::memcmp(r.data(), actual.data(), r.size() * sizeof(float)) == 0);
    }
}

TEST_CASE("SOS cascades keep finite history", "[signal][sos][finite-history]") {
    for (float sr : {44100.f, 48000.f, 96000.f, 192000.f}) {
        SosCascade initial;
        REQUIRE(initial.prepare(2));
        Biquad design;
        design.set_coefficients(Biquad::Type::lowpass, 1000.f, 0.707f, sr);
        const std::array coefficients{design.coefficients(), design.coefficients()};
        REQUIRE(initial.set_coefficients(std::span(coefficients)) ==
                SosCascadeInstallStatus::installed);
        for (float bad :
             {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
              -std::numeric_limits<float>::infinity()}) {
            auto actual = initial, expected = initial;
            std::array<float, 256> a{}, b{};
            a.fill(0.125f);
            b = a;
            a[65] = bad;
            b[65] = 0;
            actual.process(a.data(), a.size());
            expected.process(b.data(), b.size());
            CHECK(a == b);
        }
    }
}
