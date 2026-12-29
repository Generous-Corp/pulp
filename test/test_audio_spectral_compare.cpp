#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <pulp/audio/analysis/audio_spectrum.hpp>
#include <pulp/audio/buffer.hpp>

#include <cmath>
#include <limits>
#include <numbers>
#include <stdexcept>

namespace audio = pulp::test::audio;

namespace {

constexpr double kSampleRate = 48000.0;

pulp::audio::Buffer<float> make_buffer(std::size_t frames) {
    return pulp::audio::Buffer<float>(1, frames);
}

void fill_tone(pulp::audio::Buffer<float>& buffer, std::size_t bin, double phase = 0.0,
               float amplitude = 0.5f) {
    const auto frames = buffer.num_samples();
    for (std::size_t i = 0; i < frames; ++i)
        buffer.channel(0)[i] =
            amplitude *
            static_cast<float>(
                std::sin(2.0 * std::numbers::pi * static_cast<double>(bin) * i / frames + phase));
}

audio::SpectralComparisonResult compare(const pulp::audio::Buffer<float>& a,
                                        const pulp::audio::Buffer<float>& b,
                                        double tolerance = -120.0) {
    return audio::compare_magnitude_spectra(a.view(), b.view(), kSampleRate, kSampleRate,
                                            tolerance);
}

} // namespace

TEST_CASE("spectral comparison passes impulses shifted across record edges",
          "[audio][spectral][comparison]") {
    auto reference = make_buffer(1001);
    auto candidate = make_buffer(1001);
    reference.channel(0)[0] = 0.75f;
    for (auto position : {500, 1000}) {
        candidate.channel(0)[position] = 0.75f;
        const auto result = compare(reference, candidate, -190.0);
        REQUIRE(result.available);
        CHECK(result.passed);
        CHECK(result.fft_length == 1024);
        CHECK(result.worst_difference_dbfs < -190.0);
        CHECK(result.reason.empty());
        CHECK(result.channels[0].reason.empty());
        candidate.channel(0)[position] = 0.0f;
    }
}

TEST_CASE("spectral comparison ignores coherent phase and polarity changes",
          "[audio][spectral][comparison]") {
    auto reference = make_buffer(1024);
    auto phase_shifted = make_buffer(1024);
    auto inverted = make_buffer(1024);
    fill_tone(reference, 7);
    fill_tone(phase_shifted, 7, 0.73);
    fill_tone(inverted, 7, 0.0, -0.5f);

    const auto phase_result = compare(reference, phase_shifted);
    const auto polarity_result = compare(reference, inverted);
    REQUIRE(phase_result.passed);
    REQUIRE(polarity_result.passed);
}

TEST_CASE("spectral comparison fails harmonic and gain faults without normalization",
          "[audio][spectral][comparison]") {
    auto reference = make_buffer(1024);
    auto harmonic = make_buffer(1024);
    auto gain = make_buffer(1024);
    fill_tone(reference, 7);
    fill_tone(gain, 7, 0.0, 0.55f);
    for (std::size_t i = 0; i < harmonic.num_samples(); ++i) {
        const double t = static_cast<double>(i) / harmonic.num_samples();
        harmonic.channel(0)[i] =
            static_cast<float>(0.5 * std::sin(2.0 * std::numbers::pi * 7.0 * t) +
                               0.125 * std::sin(2.0 * std::numbers::pi * 14.0 * t));
    }

    const auto harmonic_result = compare(reference, harmonic, -60.0);
    const auto gain_result = compare(reference, gain, -60.0);
    REQUIRE_FALSE(harmonic_result.passed);
    REQUIRE_FALSE(gain_result.passed);
    CHECK(harmonic_result.worst_difference_dbfs ==
          Catch::Approx(20.0 * std::log10(0.125 / std::sqrt(2.0))).margin(1e-5));
    CHECK(gain_result.worst_difference_dbfs ==
          Catch::Approx(20.0 * std::log10(0.05 / std::sqrt(2.0))).margin(1e-5));
}

TEST_CASE("spectral comparison retains opposite channel faults", "[audio][spectral][comparison]") {
    pulp::audio::Buffer<float> reference(2, 1024), candidate(2, 1024);
    for (auto ch : {0, 1}) {
        reference.channel(ch)[13] = 0.5f;
        candidate.channel(ch)[13] = ch == 0 ? 0.625f : 0.375f;
    }
    const auto result = compare(reference, candidate, -60);
    REQUIRE(result.channels.size() == 2);
    CHECK_FALSE(result.passed);
    for (const auto& channel : result.channels)
        CHECK(channel.magnitude_difference_dbfs ==
              Catch::Approx(20 * std::log10(0.125 / 32)).margin(1e-9));
    candidate.channel(0)[13] = 0.5f;
    CHECK(compare(reference, candidate).worst_channel == 1);
    candidate.channel(0)[13] = 0.75f;
    CHECK(compare(reference, candidate).worst_channel == 0);
}

TEST_CASE("spectral comparison refuses mismatched shapes, rates, silence and non-finite input",
          "[audio][spectral][comparison]") {
    auto reference = make_buffer(1001);
    auto candidate = make_buffer(1001);
    fill_tone(reference, 7);
    fill_tone(candidate, 7);

    const auto& a = reference;
    const auto& b = candidate;
    CHECK_THROWS_AS(audio::compare_magnitude_spectra(a.view(), b.view(), 48000, 44100),
                    std::invalid_argument);
    CHECK_THROWS_AS(audio::compare_magnitude_spectra(a.view(), b.view(), 0, 0),
                    std::invalid_argument);
    CHECK_THROWS_AS(compare(a, make_buffer(1000)), std::invalid_argument);
    CHECK_THROWS_AS(compare(a, pulp::audio::Buffer<float>(2, 1001)), std::invalid_argument);
    CHECK_THROWS_AS(compare(make_buffer(0), make_buffer(0)), std::invalid_argument);
    const auto too_long = make_buffer((1u << 22) + 1);
    CHECK_THROWS_AS(compare(too_long, too_long), std::invalid_argument);
    auto silent = make_buffer(1001);
    const auto silent_result = compare(silent, silent);
    CHECK_FALSE(silent_result.available);
    CHECK_FALSE(silent_result.passed);
    CHECK_FALSE(silent_result.reason.empty());

    candidate.channel(0)[10] = std::numeric_limits<float>::quiet_NaN();
    CHECK_THROWS_AS(compare(reference, candidate), std::invalid_argument);
    candidate.channel(0)[10] = std::numeric_limits<float>::infinity();
    CHECK_THROWS_AS(compare(candidate, reference), std::invalid_argument);
    for (double bad : {-200.0, -201.0, 1.0, std::numeric_limits<double>::quiet_NaN()})
        CHECK_THROWS_AS(compare(reference, reference, bad), std::invalid_argument);
    CHECK(compare(reference, reference, std::nextafter(-200.0, 0.0)).passed);
}

TEST_CASE("spectral comparison normalizes non-power-of-two RMS and has an exact threshold",
          "[audio][spectral][comparison]") {
    constexpr std::size_t frames = 1000;
    const double known_rms = 0.125 / std::sqrt(frames);
    auto reference = make_buffer(frames);
    auto candidate = make_buffer(frames);
    candidate.channel(0)[123] = 0.125f;

    const double expected_dbfs = 20.0 * std::log10(known_rms);
    const auto measured = compare(reference, candidate, -120.0);
    REQUIRE(measured.available);
    REQUIRE(measured.fft_length == 1024);
    REQUIRE(measured.worst_difference_dbfs == Catch::Approx(expected_dbfs).margin(1e-9));

    // The comparator uses a strict less-than gate. Reusing the deterministic
    // measured value proves exact equality at the tolerance is a failure, and
    // the adjacent representable values prove both sides of the limit.
    const auto exact = compare(reference, candidate, measured.worst_difference_dbfs);
    const auto below = compare(
        reference, candidate,
        std::nextafter(measured.worst_difference_dbfs, -std::numeric_limits<double>::infinity()));
    const auto above = compare(
        reference, candidate,
        std::nextafter(measured.worst_difference_dbfs, std::numeric_limits<double>::infinity()));
    REQUIRE_FALSE(exact.passed);
    REQUIRE_FALSE(below.passed);
    REQUIRE(above.passed);
    CHECK_FALSE(compare(candidate, reference, -60.0).passed);
}

TEST_CASE("spectral comparison handles DC, Nyquist and one-sample Parseval edges",
          "[audio][spectral][comparison]") {
    constexpr double amplitude = 0.125;
    const double expected_dbfs = 20.0 * std::log10(amplitude);

    auto silent_dc = make_buffer(1000);
    auto dc = make_buffer(1000);
    for (auto& sample : dc.channel(0))
        sample = static_cast<float>(amplitude);
    const auto dc_result = compare(silent_dc, dc, -120.0);
    REQUIRE(dc_result.available);
    REQUIRE(dc_result.worst_difference_dbfs == Catch::Approx(expected_dbfs).margin(1e-9));

    auto silent_nyquist = make_buffer(1024);
    auto nyquist = make_buffer(1024);
    for (std::size_t i = 0; i < nyquist.num_samples(); ++i)
        nyquist.channel(0)[i] = (i & 1u) == 0u ? amplitude : -amplitude;
    const auto nyquist_result = compare(silent_nyquist, nyquist, -120.0);
    REQUIRE(nyquist_result.available);
    REQUIRE(nyquist_result.worst_difference_dbfs == Catch::Approx(expected_dbfs).margin(1e-9));

    auto silent_one = make_buffer(1);
    auto one = make_buffer(1);
    one.channel(0)[0] = static_cast<float>(amplitude);
    const auto one_result = compare(silent_one, one, -120.0);
    REQUIRE(one_result.available);
    REQUIRE(one_result.fft_length == 1);
    REQUIRE(one_result.worst_difference_dbfs == Catch::Approx(expected_dbfs).margin(1e-9));
}
