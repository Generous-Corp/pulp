#include "harness/rt_allocation_probe.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <limits>
#include <pulp/midi/clock_chaser.hpp>

using namespace pulp::midi;
using Catch::Approx;

TEST_CASE("MidiClockChaser locks tempo and follows transport phase", "[midi][clock]") {
    MidiClockChaser chaser({.pulses_per_quarter_note = 24,
                            .tempo_window_pulses = 24,
                            .minimum_bpm = 40.0,
                            .maximum_bpm = 300.0});

    REQUIRE(chaser.process_status(0xFA, 0.0) == MidiClockProcessResult::Start);
    for (int pulse = 0; pulse < 25; ++pulse)
        REQUIRE(chaser.process_status(0xF8, 0.01 * static_cast<double>(pulse)) ==
                MidiClockProcessResult::Clock);

    const auto snapshot = chaser.snapshot();
    REQUIRE(snapshot.transport == MidiClockTransportState::Running);
    REQUIRE(snapshot.pulse_count == 25);
    REQUIRE(snapshot.quarter_note_position == Approx(25.0 / 24.0));
    REQUIRE(snapshot.has_tempo);
    REQUIRE(snapshot.bpm == Approx(250.0));
}

TEST_CASE("MidiClockChaser rejects invalid clock timestamps without moving its anchor",
          "[midi][clock]") {
    MidiClockChaser chaser({.pulses_per_quarter_note = 24,
                            .tempo_window_pulses = 2,
                            .minimum_bpm = 20.0,
                            .maximum_bpm = 400.0});
    REQUIRE(chaser.process_status(0xFA, 0.0) == MidiClockProcessResult::Start);
    REQUIRE(chaser.process_status(0xF8, 1.0) == MidiClockProcessResult::Clock);
    REQUIRE(chaser.process_status(0xF8, 0.5) == MidiClockProcessResult::InvalidTimestamp);
    REQUIRE(chaser.process_status(0xF8, std::numeric_limits<double>::quiet_NaN()) ==
            MidiClockProcessResult::InvalidTimestamp);
    REQUIRE(chaser.process_status(0xF8, 1.1) == MidiClockProcessResult::Clock);
    REQUIRE(chaser.snapshot().invalid_timestamp_count == 2);
    REQUIRE(chaser.snapshot().pulse_count == 1);
}

TEST_CASE("MidiClockChaser continue preserves phase and stop freezes it", "[midi][clock]") {
    MidiClockChaser chaser;
    REQUIRE(chaser.process_status(0xFA, 0.0) == MidiClockProcessResult::Start);
    chaser.process_status(0xF8, 0.01);
    chaser.process_status(0xF8, 0.02);
    REQUIRE(chaser.process_status(0xFC, 0.03) == MidiClockProcessResult::Stop);
    REQUIRE(chaser.snapshot().pulse_count == 2);
    REQUIRE(chaser.process_status(0xF8, 0.04) == MidiClockProcessResult::Clock);
    REQUIRE(chaser.snapshot().pulse_count == 2);
    REQUIRE(chaser.process_status(0xFB, 0.05) == MidiClockProcessResult::Continue);
    chaser.process_status(0xF8, 0.06);
    REQUIRE(chaser.snapshot().pulse_count == 3);
}

TEST_CASE("MidiClockChaser rejects invalid configuration and non-realtime events",
          "[midi][clock]") {
    MidiClockChaser chaser;
    const auto original = chaser.config();
    REQUIRE_FALSE(chaser.configure({.pulses_per_quarter_note = 0,
                                    .tempo_window_pulses = 24,
                                    .minimum_bpm = 20.0,
                                    .maximum_bpm = 400.0}));
    REQUIRE(chaser.config().pulses_per_quarter_note == original.pulses_per_quarter_note);
    REQUIRE(chaser.process(MidiEvent::cc(0, 1, 2)) == MidiClockProcessResult::Ignored);
    REQUIRE(chaser.process_status(0x7F, 0.0) == MidiClockProcessResult::Ignored);
}

TEST_CASE("MidiClockChaser follows song position and UMP system realtime", "[midi][clock]") {
    MidiClockChaser chaser;
    REQUIRE(chaser.process_status(0xFA, 1.0) == MidiClockProcessResult::Start);
    REQUIRE(chaser.process_song_position(8, 1, 1.1) == MidiClockProcessResult::SongPosition);
    REQUIRE(chaser.snapshot().pulse_count == ((1u << 7u) + 8u) * 24u / 4u);
    REQUIRE(chaser.snapshot().lock == MidiClockLockState::Discontinuous);

    const auto clock = UmpPacket{.words = {(0x1u << 28u) | (0xF8u << 16u)}, .word_count = 1};
    REQUIRE(chaser.process(clock, 1.2) == MidiClockProcessResult::Clock);
    REQUIRE(chaser.snapshot().pulse_count == ((1u << 7u) + 8u) * 24u / 4u + 1u);

    const auto song_position = UmpPacket{
        .words = {(0x1u << 28u) | (0xF2u << 16u) | (0x08u << 8u) | 0x01u}, .word_count = 1};
    REQUIRE(chaser.process(song_position, 1.3) == MidiClockProcessResult::SongPosition);
    const auto jr_clock = make_jr_clock(0, 32);
    REQUIRE(chaser.process(jr_clock, 1.4) == MidiClockProcessResult::Ignored);

    const auto malformed_song_position = UmpPacket{
        .words = {(0x1u << 28u) | (0xF2u << 16u) | (0x88u << 8u) | 0x01u}, .word_count = 1};
    REQUIRE(chaser.process(malformed_song_position, 1.5) ==
            MidiClockProcessResult::InvalidTimestamp);
}

TEST_CASE("MidiClockChaser clears rejected tempo and advances silent timeouts", "[midi][clock]") {
    MidiClockChaser chaser({.pulses_per_quarter_note = 24,
                            .tempo_window_pulses = 2,
                            .minimum_bpm = 100.0,
                            .maximum_bpm = 300.0,
                            .timeout_seconds = 0.5});
    REQUIRE(chaser.process_status(0xFA, 0.0) == MidiClockProcessResult::Start);
    chaser.process_status(0xF8, 0.01);
    chaser.process_status(0xF8, 0.02);
    chaser.process_status(0xF8, 0.03);
    REQUIRE(chaser.snapshot().has_tempo);

    chaser.process_status(0xF8, 0.50);
    chaser.process_status(0xF8, 1.00);
    REQUIRE_FALSE(chaser.snapshot().has_tempo);
    REQUIRE(chaser.snapshot().bpm == 0.0);
    REQUIRE(chaser.snapshot().lock == MidiClockLockState::Unlocked);

    REQUIRE(chaser.advance_time(2.0) == MidiClockProcessResult::TimedOut);
    REQUIRE(chaser.snapshot().lock == MidiClockLockState::TimedOut);
    REQUIRE_FALSE(chaser.snapshot().has_tempo);
}

TEST_CASE("MidiClockChaser exposes timeout and discontinuity without stale tempo",
          "[midi][clock]") {
    MidiClockChaser chaser({.pulses_per_quarter_note = 24,
                            .tempo_window_pulses = 2,
                            .minimum_bpm = 20.0,
                            .maximum_bpm = 400.0,
                            .timeout_seconds = 0.5});
    REQUIRE(chaser.process_status(0xFA, 0.0) == MidiClockProcessResult::Start);
    chaser.process_status(0xF8, 0.01);
    chaser.process_status(0xF8, 0.02);
    chaser.process_status(0xF8, 0.03);
    REQUIRE(chaser.snapshot().has_tempo);
    REQUIRE(chaser.process_status(0xF8, 1.0) == MidiClockProcessResult::Clock);
    REQUIRE(chaser.snapshot().lock == MidiClockLockState::TimedOut);
    REQUIRE_FALSE(chaser.snapshot().has_tempo);
    REQUIRE(chaser.snapshot().pulse_count == 1);

    REQUIRE(chaser.process_status(0xF8, 0.5) == MidiClockProcessResult::InvalidTimestamp);
    REQUIRE(chaser.snapshot().lock == MidiClockLockState::Discontinuous);
    REQUIRE_FALSE(chaser.snapshot().has_tempo);
    REQUIRE(chaser.snapshot().pulse_count == 0);
}

TEST_CASE("MidiClockChaser realtime processing is allocation-free", "[midi][clock][rt-safety]") {
    MidiClockChaser chaser;
    pulp::test::RtAllocationProbe probe;
    REQUIRE(chaser.process_status(0xFA, 0.0) == MidiClockProcessResult::Start);
    for (int pulse = 1; pulse <= 32; ++pulse)
        REQUIRE(chaser.process_status(0xF8, pulse * 0.01) == MidiClockProcessResult::Clock);
    REQUIRE(probe.allocation_count() == 0);
}
