#include "support/audio_test_signals.hpp"
#include "support/interaction_residual.hpp"
#include "support/mixer_topology.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <span>

namespace {

using namespace pulp::test::mixer;
using pulp::test::audio::best_fit_gain_null;
using pulp::test::audio::make_sine_vec;

constexpr int kFrames = 256;
constexpr int kImpulse = 15;
constexpr int kArrival = kImpulse + kMasterLatency;

Signal impulse(int frame, float amplitude) {
    Signal signal(kFrames);
    signal[frame] = amplitude;
    return signal;
}

Planes silence(const Options& options) {
    return Planes(options.track_buses.size() * options.channels, Signal(kFrames));
}

Planes solo_impulse(int track, const Options& options) {
    auto input = silence(options);
    input[track * options.channels] = impulse(kImpulse, 1.0f);
    return input;
}

int arrival(const Signal& signal) {
    const auto onset =
        std::find_if(signal.begin(), signal.end(), [](float sample) { return sample != 0.0f; });
    REQUIRE(onset != signal.end());
    return static_cast<int>(onset - signal.begin());
}

Signal sidechain_interaction(MissingCompensation missing) {
    const Options options{.stem = Stem::kDry, .missing = missing};
    auto both = solo_impulse(0, options);
    const auto key = solo_impulse(2, options);
    both[2] = key[2];
    auto interaction = render(both, options).front();
    const auto main_only = render(solo_impulse(0, options), options).front();
    const auto key_only = render(key, options).front();
    for (int i = 0; i < kFrames; ++i)
        interaction[i] -= main_only[i] + key_only[i];
    return interaction;
}

Planes tones(const Options& options) {
    auto inputs = silence(options);
    for (std::size_t plane = 0; plane < inputs.size(); ++plane) {
        const auto frequency = 1500.0f * static_cast<float>(plane + 1);
        inputs[plane] = make_sine_vec(kFrames, frequency, options.sample_rate);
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
    constexpr std::array dry_gains{0.25f, 0.25f, 1.0f};
    constexpr std::array return_gains{0.125f, 0.75f};
    for (const bool parallel : {false, true}) {
        Options options{.parallel = parallel, .stem = Stem::kDry};
        for (int track = 0; track < static_cast<int>(dry_gains.size()); ++track) {
            CAPTURE(parallel, track);
            const auto input = solo_impulse(track, options);
            CHECK(render(input, options).front() == impulse(kArrival, dry_gains[track]));
        }
        for (int track = 0; track < static_cast<int>(return_gains.size()); ++track) {
            CAPTURE(parallel, track);
            const auto input = solo_impulse(track, options);
            options.stem = Stem::kReturn;
            CHECK(render(input, options).front() == impulse(kArrival, return_gains[track]));

            // An unreported sample of physical return delay moves only the wet stem.
            options.missing = MissingCompensation::kReturn;
            CHECK(render(input, options).front() == impulse(kArrival + 1, return_gains[track]));
            options.stem = Stem::kDry;
            CHECK(render(input, options).front() == impulse(kArrival, dry_gains[track]));
            options.missing = MissingCompensation::kNone;
        }
    }
}

TEST_CASE("Mixer return aligns both sends and follows only the post-fader tap",
          "[host][graph][mixer][mixer-sends]") {
    for (const float fader : {0.25f, 0.75f}) {
        for (const float send : {0.375f, 0.625f}) {
            const Options options{
                .stem = Stem::kReturn, .fader = fader, .post_send = send, .pre_send = 1.0f - send};
            const auto stimulus = tones(options);
            for (int track = 0; track < 2; ++track) {
                CAPTURE(fader, send, track);
                auto input = silence(options);
                input[track] = stimulus[track];
                const float expected_gain = track == 0 ? send * fader : 1.0f - send;
                const auto wet = render(input, options);
                CHECK(matches_delayed_tone(wet.front(), input[track], expected_gain));
            }
        }
    }

    Options options{.stem = Stem::kReturn};
    const auto post = solo_impulse(0, options);
    const auto pre = solo_impulse(1, options);
    const int post_arrival = arrival(render(post, options).front());
    const int pre_arrival = arrival(render(pre, options).front());
    CHECK(pre_arrival == post_arrival);
    CHECK(post_arrival == kArrival);

    options.missing = MissingCompensation::kSend;
    const int broken_post = arrival(render(post, options).front());
    const int broken_pre = arrival(render(pre, options).front());
    CHECK(broken_pre != broken_post);
    CHECK(broken_pre - broken_post == 2);
}

TEST_CASE("Mixer sidechain key reaches the insert on its target sample", "[host][graph][mixer]") {
    // The product term isolates the key interaction from the dry sum.
    CHECK(sidechain_interaction(MissingCompensation::kNone) == impulse(kArrival, 0.25f));
    CHECK(sidechain_interaction(MissingCompensation::kKey) == Signal(kFrames));
}

TEST_CASE("Mixer serial and parallel routing render identical samples", "[host][graph][mixer]") {
    Options options;
    const auto input = tones(options);
    const auto serial = render(input, options);
    options.parallel = true;
    CHECK(render(input, options) == serial);

    // Three independent master inputs expose a change in reduction order:
    // (large + -large) + 1 preserves the unit sample.
    // Use an extra dry track for the unit sample so the key track stays silent.
    Options ordered{.stem = Stem::kDry, .buses = 3, .track_buses = {0, 1, 2, 2}};
    auto cancellation = silence(ordered);
    cancellation[0] = impulse(kImpulse, 4.0e8f);
    cancellation[1] = impulse(kImpulse, -4.0e8f);
    cancellation[3] = impulse(kImpulse, 1.0f);
    const auto reference = render(cancellation, ordered);
    REQUIRE(reference.front() == impulse(kArrival, 1.0f));
    ordered.parallel = true;
    CHECK(render(cancellation, ordered) == reference);

    // Change the canonical sum order by assigning bus IDs in reverse.
    ordered.reverse_bus_order = true;
    const auto reordered = render(cancellation, ordered);
    CHECK(reordered.front() == Signal(kFrames));
    CHECK(reordered != reference);
}

TEST_CASE("Mixer routes additional stereo tracks through their assigned buses",
          "[host][graph][mixer]") {
    Options options{.stem = Stem::kDry,
                    .channels = 2,
                    .buses = 3,
                    .track_buses = {0, 1, 1, 2},
                    .sample_rate = 44100.0,
                    .block_frames = 32};
    auto input = solo_impulse(3, options);
    input[7] = impulse(kImpulse + 1, 0.5f);
    const Planes expected{impulse(kArrival, 1.0f), impulse(kArrival + 1, 0.5f)};
    CHECK(render(input, options) == expected);
    options.parallel = true;
    CHECK(render(input, options) == expected);
}
