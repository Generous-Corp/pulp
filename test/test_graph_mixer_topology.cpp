#include "support/audio_test_signals.hpp"
#include "support/interaction_residual.hpp"
#include "support/mixer_topology.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <span>

namespace {

using namespace pulp::test::mixer;
using pulp::test::audio::best_fit_gain_null;
using pulp::test::audio::make_sine_vec;

constexpr int kImpulse = 15;
constexpr int kArrival = kImpulse + kMasterLatency;

Signal impulse(int frame, float amplitude) {
    Signal signal{};
    signal[frame] = amplitude;
    return signal;
}

Inputs solo_impulse(int track) {
    Inputs input{};
    input[track] = impulse(kImpulse, 1.0f);
    return input;
}

Signal sidechain_interaction(MissingCompensation missing) {
    auto both = solo_impulse(0);
    const auto key = solo_impulse(2);
    both[2] = key[2];
    const Options options{.stem = Stem::kDry, .missing = missing};
    auto interaction = render(both, options);
    const auto main_only = render(solo_impulse(0), options);
    const auto key_only = render(key, options);
    for (int i = 0; i < kFrames; ++i)
        interaction[i] -= main_only[i] + key_only[i];
    return interaction;
}

Inputs tones() {
    Inputs inputs{};
    for (int track = 0; track < kTracks; ++track) {
        const auto tone = make_sine_vec(kFrames, 1500.0f * (track + 1), kSampleRate);
        std::copy(tone.begin(), tone.end(), inputs[track].begin());
    }
    return inputs;
}

bool matches_delayed_tone(const Signal& output, const Signal& tone, float expected_gain) {
    const auto model = std::span(tone).first(kFrames - kMasterLatency);
    const auto measured = std::span(output).subspan(kMasterLatency);
    const auto fit = best_fit_gain_null(measured, model);
    return std::abs(fit.gain - expected_gain) < 1e-6 && fit.residual_ratio < 1e-6;
}

} // namespace

TEST_CASE("Mixer buses and return deliver every path to the master on the same sample",
          "[host][graph][mixer][mixer-arrival]") {
    for (const bool parallel : {false, true}) {
        for (const auto stem : {Stem::kDry, Stem::kReturn}) {
            const int tracks = stem == Stem::kDry ? kTracks : 2;
            for (int track = 0; track < tracks; ++track) {
                CAPTURE(parallel, static_cast<int>(stem), track);
                const auto input = solo_impulse(track);
                const float gain = track == 0 || (track == 1 && stem == Stem::kDry) ? 0.25f : 1.0f;
                const auto expected = impulse(kArrival, gain);
                CHECK(render(input, {.parallel = parallel, .stem = stem}) == expected);
                if (stem == Stem::kDry) {
                    const auto broken = render(input, {.parallel = parallel,
                                                       .stem = stem,
                                                       .missing = MissingCompensation::kReturn});
                    CHECK(broken == impulse(kImpulse + 13, gain));
                }
            }
        }
    }
}

TEST_CASE("Mixer return aligns both sends and follows only the post-fader tap",
          "[host][graph][mixer][mixer-sends]") {
    const auto stimulus = tones();
    for (const float fader : {0.25f, 0.75f}) {
        for (int track = 0; track < 2; ++track) {
            CAPTURE(fader, track);
            Inputs input{};
            input[track] = stimulus[track];
            const float expected_gain = track == 0 ? fader : 1.0f;
            const auto wet = render(input, {.stem = Stem::kReturn, .fader = fader});
            CHECK(matches_delayed_tone(wet, input[track], expected_gain));
        }
    }

    Inputs input{};
    input[0] = stimulus[0];
    const auto mistimed_send =
        render(input, {.stem = Stem::kReturn, .missing = MissingCompensation::kSend});
    CHECK_FALSE(matches_delayed_tone(mistimed_send, input[0], 0.25f));

    // Dropping the return's declaration advances the dry reference while the
    // physical wet delay stays put. The two paths can no longer sum in phase.
    const auto mixed = render(input);
    CHECK(matches_delayed_tone(mixed, input[0], 0.5f));
    const auto broken = render(input, {.missing = MissingCompensation::kReturn});
    CHECK_FALSE(matches_delayed_tone(broken, input[0], 0.5f));
}

TEST_CASE("Mixer sidechain key reaches the insert on its target sample", "[host][graph][mixer]") {
    // Subtracting the two solo renders isolates the keyed insert's product.
    // The dry sum alone could look aligned even if the key missed the target.
    CHECK(sidechain_interaction(MissingCompensation::kNone) == impulse(kArrival, 0.25f));
    const Signal silence{};
    CHECK(sidechain_interaction(MissingCompensation::kKey) == silence);
}

TEST_CASE("Mixer serial and parallel routing render identical samples", "[host][graph][mixer]") {
    const auto input = tones();
    const auto serial = render(input);
    const auto parallel = render(input, {.parallel = true});
    CHECK(serial == parallel);
    const auto broken = render(input, {.parallel = true, .missing = MissingCompensation::kReturn});
    CHECK(serial != broken);
}
