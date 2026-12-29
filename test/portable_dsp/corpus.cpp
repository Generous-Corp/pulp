#include <pulp/audio/analysis/audio_signal_generators.hpp>
#include <pulp/signal/biquad.hpp>
#include <pulp/signal/fir_filter.hpp>
#include <pulp/simd/simd.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <numbers>
#include <span>
#include <vector>

namespace {
using Samples = std::vector<float>;
using pulp::signal::Biquad;
using pulp::signal::FirFilter;
namespace stimulus = pulp::test::audio;
constexpr int kFrames = 2053;
constexpr std::array<int, 8> kBlocks{1, 7, 63, 64, 65, 511, 512, 513};
constexpr std::array<float, 9> kTaps{0.25f,      -0.125f, 0.0625f, 0.03125f, -0.015625f,
                                     0.0078125f, 0.125f,  0.0625f, -0.03125f};

struct Results {
    int failures = 0;
    int cases = 0;

    void record(const char* name, const char* signal, int rate, double error, double limit) {
        const bool pass = std::isfinite(error) && error <= limit;
        ++cases;
        failures += !pass;
        std::printf("%s,%s,%s,%s,%d,%s,%s,%.17g,%.17g,\n", PULP_CORPUS_SYSTEM, PULP_CORPUS_ARCH,
                    pulp::simd::active_backend_name, name, rate, signal, pass ? "PASS" : "FAIL",
                    error, limit);
    }
};

// A non-finite comparison must fail even when both sides contain NaN.
double error(std::span<const float> actual, std::span<const float> expected) {
    if (actual.size() != expected.size() || actual.empty())
        return std::numeric_limits<double>::infinity();
    double worst = 0;
    for (std::size_t i = 0; i < actual.size(); ++i) {
        if (!std::isfinite(actual[i]) || !std::isfinite(expected[i]))
            return std::numeric_limits<double>::infinity();
        worst = std::max(worst, std::abs(double(actual[i]) - expected[i]));
    }
    return worst;
}

Samples copy(const pulp::audio::Buffer<float>& buffer) {
    const auto channel = buffer.channel(0);
    return {channel.begin(), channel.end()};
}

template <typename Process> void partition(std::size_t total, Process process) {
    std::size_t offset = 0;
    for (std::size_t i = 0; offset < total; ++i) {
        const auto count = std::min<std::size_t>(kBlocks[i % kBlocks.size()], total - offset);
        process(offset, static_cast<int>(count));
        offset += count;
    }
}

// Direct convolution, as in test_fir_filter.cpp, independent of the history layout.
double convolution_error(const Samples& actual, const Samples& input) {
    double worst = 0;
    for (std::size_t n = 0; n < input.size(); ++n) {
        double expected = 0;
        for (std::size_t k = 0; k < kTaps.size() && k <= n; ++k)
            expected += double(kTaps[k]) * input[n - k];
        if (!std::isfinite(actual[n]))
            return std::numeric_limits<double>::infinity();
        worst = std::max(worst, std::abs(actual[n] - expected));
    }
    return worst;
}

void fir_cases(Results& result, const Samples& input, const char* signal, int rate, bool fault) {
    FirFilter filter;
    Samples taps(kTaps.begin(), kTaps.end());
    if (fault)
        taps[0] += 0.125f;
    filter.set_coefficients(taps);
    auto whole = input;
    filter.process(whole.data(), static_cast<int>(whole.size()));
    result.record("fir-convolution", signal, rate, convolution_error(whole, input), 2e-7);

    filter.reset();
    auto per_sample = input;
    for (auto& sample : per_sample)
        sample = filter.process(sample);
    result.record("fir-sample-convolution", signal, rate, convolution_error(per_sample, input),
                  2e-7);

    filter.reset();
    auto split = input;
    partition(split.size(), [&](std::size_t offset, int count) {
        filter.process(split.data() + offset, 0);
        filter.process(split.data() + offset, count);
    });
    result.record("fir-partition", signal, rate, error(split, whole), 2e-7);
    result.record("fir-partition-convolution", signal, rate, convolution_error(split, input), 2e-7);

    // Reset replay uses the same call schedule, so equality is exact.
    filter.reset();
    auto replay = input;
    partition(replay.size(), [&](std::size_t offset, int count) {
        filter.process(replay.data() + offset, count);
    });
    result.record("fir-reset", signal, rate, error(replay, split), 0);
}

void mixing_cases(Results& result, const Samples& input, const char* signal, int rate) {
    auto actual = copy(stimulus::make_white_noise(1, kFrames, 92, 0.25f));
    const auto before = actual;
    auto expected = actual;
    for (std::size_t i = 0; i < input.size(); ++i)
        expected[i] = static_cast<float>(double(before[i]) - double(input[i]) * 0.375);
    pulp::simd::add_scaled(input.data(), -0.375f, actual.data(), 0);
    result.record("mix-empty", signal, rate, error(actual, before), 0);
    partition(actual.size(), [&](std::size_t offset, int count) {
        pulp::simd::add_scaled(input.data() + offset, -0.375f, actual.data() + offset,
                               static_cast<std::size_t>(count));
    });
    result.record("mix-scalar-reference", signal, rate, error(actual, expected), 6e-8);
    actual = input;
    expected = input;
    for (auto& value : expected)
        value *= 0.5f;
    pulp::simd::add_scaled(actual.data(), -0.5f, actual.data(), actual.size());
    result.record("mix-alias", signal, rate, error(actual, expected), 0);
}

void biquad_cases(Results& result, const Samples& input, const char* signal, int rate) {
    Biquad filter;
    filter.set_coefficients(Biquad::Type::lowpass, 1000.0f, 0.7071f, float(rate));
    auto whole = input;
    filter.process(whole.data(), static_cast<int>(whole.size()));
    filter.reset();
    auto split = input;
    partition(split.size(), [&](std::size_t offset, int count) {
        filter.process(split.data() + offset, 0);
        filter.process(split.data() + offset, count);
    });
    // Snap timing can differ in an impulse tail below 1e-15. Continuously
    // excited noise exercises exact partition equality, as in test_biquad.cpp.
    const double tolerance = std::strcmp(signal, "noise") == 0 ? 0 : 1e-12;
    result.record("biquad-partition", signal, rate, error(split, whole), tolerance);
    filter.reset();
    auto replay = input;
    filter.process(replay.data(), static_cast<int>(replay.size()));
    result.record("biquad-reset", signal, rate, error(replay, whole), 0);
    if (std::strcmp(signal, "silence") == 0)
        result.record("biquad-silence", signal, rate, error(whole, input), 0);
}

void gain_cases(Results& result, int rate) {
    constexpr int frames = 16384;
    for (int bin : {64, 512, 2048}) {
        const double hz = double(rate) * bin / frames;
        const std::array<stimulus::SinePartial, 1> partials{{{hz, 0.5}}};
        auto samples = copy(stimulus::make_multi_sine(1, frames * 2, partials, rate));
        Biquad filter;
        filter.set_coefficients(Biquad::Type::lowpass, 1000.0f, 0.7071f, float(rate));
        const auto c = filter.coefficients();
        const double omega = 2 * std::numbers::pi * hz / rate;
        const auto z = std::polar(1.0, -omega);
        const double expected = std::abs((double(c.b0) + double(c.b1) * z + double(c.b2) * z * z) /
                                         (1.0 + double(c.a1) * z + double(c.a2) * z * z));
        filter.process(samples.data(), static_cast<int>(samples.size()));
        double energy = 0;
        for (int i = frames; i < frames * 2; ++i)
            energy += double(samples[i]) * samples[i];
        const double measured = std::sqrt(2 * energy / frames) / 0.5;
        const char* name = bin == 64    ? "biquad-gain-low"
                           : bin == 512 ? "biquad-gain-mid"
                                        : "biquad-gain-high";
        result.record(name, "sine", rate, std::abs(measured - expected), 2e-6);
    }
}

void reset_after_nonfinite(Results& result, int rate) {
    const auto impulse = copy(stimulus::make_impulse(1, kFrames));
    for (float invalid :
         {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        FirFilter fir;
        fir.set_coefficients(Samples(kTaps.begin(), kTaps.end()));
        Biquad biquad;
        biquad.set_coefficients(Biquad::Type::lowpass, 1000.0f, 0.7071f, float(rate));
        auto fresh = biquad;
        (void)fir.process(invalid);
        (void)biquad.process(invalid);
        fir.reset();
        biquad.reset();
        auto a = impulse, b = impulse, expected = impulse;
        fir.process(a.data(), static_cast<int>(a.size()));
        biquad.process(b.data(), static_cast<int>(b.size()));
        fresh.process(expected.data(), static_cast<int>(expected.size()));
        const char* signal = std::isnan(invalid) ? "nan-then-reset" : "infinity-then-reset";
        result.record("fir-recovery", signal, rate, convolution_error(a, impulse), 0);
        result.record("biquad-recovery", signal, rate, error(b, expected), 0);
    }
}
} // namespace

int main(int argc, char** argv) {
    const bool fault = argc == 2 && std::strcmp(argv[1], "--inject-coefficient-error") == 0;
    if (argc != 1 && !fault) {
        std::fputs("usage: pulp-dsp-corpus [--inject-coefficient-error]\n", stderr);
        return 2;
    }
    std::puts("system,architecture,kernel_backend,test,sample_rate,stimulus,status,max_error,limit,"
              "skip_reason");
    Results result;
    try {
        for (int rate : {44100, 48000, 96000, 192000}) {
            const std::array<stimulus::SinePartial, 1> partials{{{997.0, 0.5}}};
            const std::array<Samples, 4> signals{
                copy(stimulus::make_impulse(1, kFrames)),
                copy(stimulus::make_multi_sine(1, kFrames, partials, rate)),
                copy(stimulus::make_silence(1, kFrames)),
                copy(stimulus::make_white_noise(1, kFrames, 0x2468ace, 0.5f))};
            constexpr std::array<const char*, 4> names{"impulse", "sine", "silence", "noise"};
            for (std::size_t i = 0; i < signals.size(); ++i) {
                fir_cases(result, signals[i], names[i], rate, fault);
                mixing_cases(result, signals[i], names[i], rate);
                biquad_cases(result, signals[i], names[i], rate);
            }
            gain_cases(result, rate);
            reset_after_nonfinite(result, rate);
        }
        const Samples finite{0}, nan{std::numeric_limits<float>::quiet_NaN()};
        result.record("oracle-rejects-nan", "nan", 0, std::isinf(error(nan, finite)) ? 0 : 1, 0);
        result.record("oracle-rejects-empty", "empty", 0, std::isinf(error({}, {})) ? 0 : 1, 0);
    } catch (const std::exception&) {
        std::fputs("corpus could not complete\n", stderr);
        return 2;
    }
    std::fprintf(stderr, "cases=%d failures=%d skips=0\n", result.cases, result.failures);
    return result.failures == 0 && result.cases > 0 ? 0 : 1;
}
