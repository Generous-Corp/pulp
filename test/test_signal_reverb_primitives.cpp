#include <pulp/signal/chorus.hpp>
#include <pulp/signal/phaser.hpp>
#include <pulp/signal/reverb.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>

TEST_CASE("reverb primitives recover from non-finite audio", "[signal][reverb][sanitization]") {
    for (const double sample_rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        pulp::signal::Chorus chorus;
        chorus.prepare(static_cast<float>(sample_rate));
        pulp::signal::Reverb reverb;
        reverb.prepare(static_cast<float>(sample_rate));
        pulp::signal::Phaser phaser;
        phaser.set_sample_rate(static_cast<float>(sample_rate));

        for (int sample = 0; sample < 5000; ++sample) {
            const float input = sample == 0
                                    ? std::numeric_limits<float>::quiet_NaN()
                                    : 0.0f;
            const auto chorus_out = chorus.process(input);
            const auto reverb_out = reverb.process(input);
            const float phaser_out = phaser.process(input);
            INFO("sample rate " << sample_rate << ", sample " << sample);
            REQUIRE(std::isfinite(chorus_out.left));
            REQUIRE(std::isfinite(chorus_out.right));
            REQUIRE(std::isfinite(reverb_out.left));
            REQUIRE(std::isfinite(reverb_out.right));
            REQUIRE(std::isfinite(phaser_out));
        }
    }
}

TEST_CASE("reverb primitives repeat after reset", "[signal][reverb][reset]") {
    for (const double sample_rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        pulp::signal::Chorus chorus;
        chorus.prepare(static_cast<float>(sample_rate));
        pulp::signal::Reverb reverb;
        reverb.prepare(static_cast<float>(sample_rate));
        pulp::signal::Phaser phaser;
        phaser.set_sample_rate(static_cast<float>(sample_rate));

        chorus.reset();
        reverb.reset();
        phaser.reset();
        const auto first_chorus = chorus.process(0.25f);
        const auto first_reverb = reverb.process(0.25f);
        const float first_phaser = phaser.process(0.25f);
        chorus.reset();
        reverb.reset();
        phaser.reset();
        const auto second_chorus = chorus.process(0.25f);
        const auto second_reverb = reverb.process(0.25f);
        const float second_phaser = phaser.process(0.25f);
        REQUIRE(first_chorus.left == second_chorus.left);
        REQUIRE(first_chorus.right == second_chorus.right);
        REQUIRE(first_reverb.left == second_reverb.left);
        REQUIRE(first_reverb.right == second_reverb.right);
        REQUIRE(first_phaser == second_phaser);
    }
}
