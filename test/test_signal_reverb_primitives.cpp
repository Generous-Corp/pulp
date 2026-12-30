#include <pulp/signal/chorus.hpp>
#include <pulp/signal/phaser.hpp>
#include <pulp/signal/reverb.hpp>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>

namespace {

constexpr std::array kSampleRates{44100, 48000, 96000, 192000};

// Fifty milliseconds covers the longest reverb line (about 38.4 ms)
// and both modulated chorus taps at the default settings.
int delay_window(int sample_rate) {
    return sample_rate / 20;
}

template <typename Sample>
struct Primitives {
    explicit Primitives(int sample_rate) {
        chorus.prepare(static_cast<Sample>(sample_rate));
        reverb.prepare(static_cast<Sample>(sample_rate));
        phaser.set_sample_rate(static_cast<Sample>(sample_rate));
    }

    std::array<Sample, 5> process(Sample input) {
        const auto chorus_out = chorus.process(input);
        const auto reverb_out = reverb.process(input);
        return {chorus_out.left, chorus_out.right, reverb_out.left, reverb_out.right,
                phaser.process(input)};
    }

    void reset() {
        chorus.reset();
        reverb.reset();
        phaser.reset();
    }

    pulp::signal::ChorusT<Sample> chorus;
    pulp::signal::ReverbT<Sample> reverb;
    pulp::signal::PhaserT<Sample> phaser;
};

template <typename Sample>
void require_same_output(const std::array<Sample, 5>& actual,
                         const std::array<Sample, 5>& expected) {
    constexpr std::array kChannels{"chorus left", "chorus right", "reverb left",
                                   "reverb right", "phaser"};
    for (std::size_t channel = 0; channel < actual.size(); ++channel) {
        INFO(kChannels[channel]);
        REQUIRE(std::isfinite(actual[channel]));
        REQUIRE(actual[channel] == expected[channel]);
    }
}

} // namespace

TEMPLATE_TEST_CASE("reverb primitives recover from non-finite audio",
                   "[signal][reverb][sanitization]", float, double) {
    using Sample = TestType;
    for (const int sample_rate : kSampleRates) {
        CAPTURE(sample_rate);
        const int window = delay_window(sample_rate);
        for (const Sample invalid : {std::numeric_limits<Sample>::quiet_NaN(),
                                     std::numeric_limits<Sample>::infinity(),
                                     -std::numeric_limits<Sample>::infinity()}) {
            CAPTURE(invalid);
            Primitives<Sample> candidate(sample_rate);
            Primitives<Sample> reference(sample_rate);
            for (int sample = 0; sample < window; ++sample) {
                candidate.process(Sample{0.25});
                reference.process(Sample{0.25});
            }
            for (int sample = 0; sample < window; ++sample) {
                CAPTURE(sample);
                const Sample input = sample == 0 ? Sample{0} : Sample{-0.125};
                require_same_output(candidate.process(sample == 0 ? invalid : input),
                                    reference.process(input));
            }

            Primitives<Sample> empty(sample_rate);
            require_same_output(empty.process(invalid), std::array<Sample, 5>{});
        }
    }
}

TEMPLATE_TEST_CASE("reverb recovers when a non-finite sample returns from a delay line",
                   "[signal][reverb][sanitization]", float, double) {
    using Sample = TestType;
    for (const int sample_rate : kSampleRates) {
        CAPTURE(sample_rate);
        pulp::signal::ReverbT<Sample> candidate;
        pulp::signal::ReverbT<Sample> reference;
        candidate.prepare(static_cast<Sample>(sample_rate));
        reference.prepare(static_cast<Sample>(sample_rate));
        candidate.set_mix(Sample{1});
        reference.set_mix(Sample{1});

        // An invalid decay writes a NaN to each line even with finite input.
        // Restore decay before the first tap so only the stored samples differ.
        candidate.set_decay(std::numeric_limits<Sample>::quiet_NaN());
        const auto empty = candidate.process(Sample{0});
        REQUIRE(empty.left == Sample{0});
        REQUIRE(empty.right == Sample{0});
        reference.process(Sample{0});
        candidate.set_decay(Sample{2});

        bool heard_left = false;
        bool heard_right = false;
        for (int sample = 0; sample < 2 * delay_window(sample_rate); ++sample) {
            CAPTURE(sample);
            const Sample input = sample == 0 ? Sample{0.25} : Sample{0};
            const auto actual = candidate.process(input);
            const auto expected = reference.process(input);
            REQUIRE(std::isfinite(actual.left));
            REQUIRE(std::isfinite(actual.right));
            REQUIRE(actual.left == expected.left);
            REQUIRE(actual.right == expected.right);
            heard_left |= actual.left != Sample{0};
            heard_right |= actual.right != Sample{0};
        }
        REQUIRE(heard_left);
        REQUIRE(heard_right);
    }
}

TEMPLATE_TEST_CASE("reverb primitives repeat after reset", "[signal][reverb][reset]", float, double) {
    using Sample = TestType;
    for (const int sample_rate : kSampleRates) {
        Primitives<Sample> candidate(sample_rate);
        Primitives<Sample> fresh(sample_rate);
        const int window = delay_window(sample_rate);
        candidate.reset();
        require_same_output(candidate.process(Sample{0}), std::array<Sample, 5>{});
        for (int sample = 0; sample < window; ++sample)
            candidate.process(Sample{0.25});
        candidate.reset();

        for (int sample = 0; sample < 2 * window; ++sample) {
            CAPTURE(sample_rate, sample);
            const Sample input = sample == 0 ? Sample{-0.125} : Sample{0};
            require_same_output(candidate.process(input), fresh.process(input));
        }
    }
}
