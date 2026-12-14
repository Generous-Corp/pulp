#include <pulp/midi/held_pitch_transpose.hpp>

#include "harness/rt_allocation_probe.hpp"

#include <catch2/catch_test_macros.hpp>

#include <limits>

using namespace pulp::midi;

namespace {
MidiEvent event(std::uint8_t status, std::uint8_t note, std::uint8_t value = 100,
                std::int32_t offset = 0) {
    return {choc::midi::ShortMessage(status, note, value), offset, 3.5};
}
} // namespace

TEST_CASE("held transpose retains attack pitch across parameter changes", "[midi][transpose]") {
    HeldPitchTranspose<> transpose;
    MidiBuffer input, output;
    input.add(event(0x90, 60));
    REQUIRE(transpose.process(input, output, 7));
    input.clear();
    output.clear();
    input.add(event(0x80, 60, 17, 9));
    REQUIRE(transpose.process(input, output, 12));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 67);
    CHECK(output[0].velocity() == 17);
    CHECK(output[0].sample_offset == 9);
    CHECK(output[0].timestamp == 3.5);
}

TEST_CASE("held transpose releases same-key retriggers FIFO", "[midi][transpose]") {
    HeldPitchTranspose<> transpose;
    MidiBuffer input, output;
    input.add(event(0x90, 60));
    REQUIRE(transpose.process(input, output, 1));
    input.clear();
    output.clear();
    input.add(event(0x90, 60));
    REQUIRE(transpose.process(input, output, 2));
    input.clear();
    output.clear();
    input.add(event(0x80, 60));
    REQUIRE(transpose.process(input, output, 9));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 61);
    input.clear();
    output.clear();
    input.add(event(0x90, 60, 0));
    REQUIRE(transpose.process(input, output, 9));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 62);
    CHECK(output[0].data()[0] == 0x90);
    CHECK(output[0].is_note_off());
}

TEST_CASE("held transpose retains dropped attack ownership", "[midi][transpose]") {
    HeldPitchTranspose<> transpose;
    MidiBuffer input, output;
    input.add(event(0x90, 120));
    REQUIRE(transpose.process(input, output, 20));
    CHECK(output.empty());
    input.clear();
    input.add(event(0x80, 120));
    REQUIRE(transpose.process(input, output, 0));
    CHECK(output.empty());
}

TEST_CASE("held transpose retries a release when output is full", "[midi][transpose]") {
    HeldPitchTranspose<> transpose;
    MidiBuffer input, output;
    output.reserve(1);
    output.set_realtime_capacity_limit(true);
    input.add(event(0x90, 60));
    REQUIRE(transpose.process(input, output, 7));
    output.clear();
    output.add(event(0xb0, 1, 2));
    input.clear();
    input.add(event(0x80, 60, 7));
    CHECK_FALSE(transpose.process(input, output, 7));
    CHECK(output.size() == 1);
    output.clear();
    input.clear();
    REQUIRE(transpose.process(input, output, 7));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 67);
    CHECK(output[0].sample_offset == 0);
    output.clear();
    REQUIRE(transpose.process(input, output, 7));
    CHECK(output.empty());
}

TEST_CASE("held transpose can transpose poly pressure without changing ownership",
          "[midi][transpose]") {
    HeldPitchTranspose<>::Config config{.range_policy = HeldPitchRangePolicy::Clamp,
                                        .transpose_poly_pressure = true};
    HeldPitchTranspose<> transpose(config);
    MidiBuffer input, output;
    input.add(event(0xa0, 60, 40));
    REQUIRE(transpose.process(input, output, 2));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 62);
}

TEST_CASE("held transpose keeps older ownership ahead of overflow debt", "[midi][transpose]") {
    HeldPitchTranspose<1> transpose;
    MidiBuffer input, output;
    input.add(event(0x90, 60));
    input.add(event(0x90, 60));
    CHECK_FALSE(transpose.process(input, output, 1));
    input.clear();
    output.clear();
    input.add(event(0x80, 60));
    REQUIRE(transpose.process(input, output, 99));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 61);
    input.clear();
    output.clear();
    input.add(event(0x80, 60));
    REQUIRE(transpose.process(input, output, 99));
    CHECK(output.empty());
}

TEST_CASE("held transpose keeps out-of-range poly pressure unchanged under Drop",
          "[midi][transpose]") {
    HeldPitchTranspose<> transpose(
        {.range_policy = HeldPitchRangePolicy::Drop, .transpose_poly_pressure = true});
    MidiBuffer input, output;
    input.add(event(0xa0, 127, 40));
    REQUIRE(transpose.process(input, output, std::numeric_limits<int>::max()));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 127);
}

TEST_CASE("held transpose consumes a release for an attack refused by the output",
          "[midi][transpose]") {
    HeldPitchTranspose<> transpose;
    MidiBuffer input, output;
    output.set_realtime_capacity_limit();
    input.add(event(0x90, 60));
    CHECK_FALSE(transpose.process(input, output, 7));
    CHECK(output.empty());

    output.reserve(1);
    input.clear();
    input.add(event(0x90, 60, 0));
    REQUIRE(transpose.process(input, output, 12));
    CHECK(output.empty());
}

TEST_CASE("held transpose applies the current shift to an unmatched release and refuses aliasing",
          "[midi][transpose]") {
    HeldPitchTranspose<> transpose;
    MidiBuffer input, output;
    input.add(event(0x81, 60, 23, 7));
    CHECK_FALSE(transpose.process(input, input, 12));
    REQUIRE(input.size() == 1);
    REQUIRE(transpose.process(input, output, 12));
    REQUIRE(output.size() == 1);
    CHECK(output[0].data()[0] == 0x81);
    CHECK(output[0].note() == 72);
    CHECK(output[0].velocity() == 23);
    CHECK(output[0].sample_offset == 7);
}

TEST_CASE("held transpose keeps saturated overflow debt until reset", "[midi][transpose]") {
    HeldPitchTranspose<1> transpose;
    MidiBuffer input, output;
    input.add(event(0x90, 60));
    REQUIRE(transpose.process(input, output, 1));
    input.clear();
    output.clear();
    for (std::size_t i = 0; i <= std::numeric_limits<std::uint16_t>::max(); ++i)
        input.add(event(0x90, 60));
    CHECK_FALSE(transpose.process(input, output, 2));
    CHECK(output.empty());
    input.clear();
    output.clear();
    input.add(event(0x80, 60));
    REQUIRE(transpose.process(input, output, 2));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 61);
    input.clear();
    output.clear();
    for (std::size_t i = 0; i <= std::numeric_limits<std::uint16_t>::max(); ++i)
        input.add(event(0x80, 60));
    REQUIRE(transpose.process(input, output, 2));
    CHECK(output.empty());
    input.clear();
    input.add(event(0x90, 60));
    CHECK_FALSE(transpose.process(input, output, 2));
    CHECK(output.empty());
    transpose.reset();
    REQUIRE(transpose.process(input, output, 2));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 62);
}

TEST_CASE("held transpose drains owed releases in order after backpressure", "[midi][transpose]") {
    HeldPitchTranspose<2> transpose;
    MidiBuffer input, output;
    output.reserve(2);
    output.set_realtime_capacity_limit();
    input.add(event(0x90, 60));
    REQUIRE(transpose.process(input, output, 7));
    input.clear();
    input.add(event(0x91, 60));
    REQUIRE(transpose.process(input, output, 12));

    MidiBuffer blocked;
    blocked.reserve(1);
    blocked.set_realtime_capacity_limit();
    blocked.add(event(0xb0, 123, 0));
    input.clear();
    input.add(event(0x81, 60, 17, 7));
    input.add(event(0x90, 65));
    input.add(event(0x80, 60, 27, 9));
    CHECK_FALSE(transpose.process(input, blocked, 12));
    REQUIRE(blocked.size() == 1);
    CHECK(blocked[0].data()[0] == 0xb0);

    input.clear();
    input.add(event(0x80, 65));
    blocked.clear();
    CHECK_FALSE(transpose.process(input, blocked, 12));
    REQUIRE(blocked.size() == 1);
    CHECK(blocked[0].channel() == 1);
    CHECK(blocked[0].note() == 72);
    CHECK(blocked[0].velocity() == 17);
    CHECK(blocked[0].sample_offset == 0);
    CHECK(blocked[0].timestamp == 3.5);

    input.clear();
    blocked.clear();
    REQUIRE(transpose.process(input, blocked, 12));
    REQUIRE(blocked.size() == 1);
    CHECK(blocked[0].channel() == 0);
    CHECK(blocked[0].note() == 67);
    CHECK(blocked[0].velocity() == 27);
    CHECK(blocked[0].sample_offset == 0);
    blocked.clear();
    REQUIRE(transpose.process(input, blocked, 12));
    CHECK(blocked.empty());
}

TEST_CASE("held transpose appends to prepared output without allocating", "[midi][transpose]") {
    REQUIRE(pulp::test::RtAllocationProbe::self_check());
    HeldPitchTranspose<> transpose;
    MidiBuffer input, output;
    output.reserve(3);
    output.set_realtime_capacity_limit();
    output.add(event(0xb0, 123, 0));
    input.add(event(0x90, 60));
    input.add(event(0x80, 60, 17, 3));

    bool complete = false;
    bool allocated = false;
    {
        pulp::test::RtAllocationProbe probe;
        complete = transpose.process(input, output, 7);
        allocated = probe.saw_allocation();
    }
    REQUIRE(complete);
    CHECK_FALSE(allocated);
    REQUIRE(output.size() == 3);
    CHECK(output[0].data()[0] == 0xb0);
    CHECK(output[1].note() == 67);
    CHECK(output[2].note() == 67);
}

TEST_CASE("forwarded channel termination retires only that channel's mappings",
          "[midi][transpose]") {
    for (const std::uint8_t controller : {120, 123}) {
        HeldPitchTranspose<> transpose;
        MidiBuffer input, output;
        input.add(event(0x90, 60));
        input.add(event(0x91, 60));
        REQUIRE(transpose.process(input, output, 7));

        input.clear();
        output.clear();
        input.add(event(0xb0, controller, 0));
        input.add(event(0x90, 60));
        input.add(event(0x80, 60));
        input.add(event(0x81, 60));
        REQUIRE(transpose.process(input, output, 12));
        REQUIRE(output.size() == 4);
        CHECK(output[0].data()[1] == controller);
        CHECK(output[1].note() == 72);
        CHECK(output[2].note() == 72);
        CHECK(output[3].note() == 67);
    }
}

TEST_CASE("reset queues held notes behind a previously refused release", "[midi][transpose]") {
    HeldPitchTranspose<2> transpose;
    MidiBuffer input, output;
    input.add(event(0x90, 60));
    input.add(event(0x91, 61));
    REQUIRE(transpose.process(input, output, 7));

    MidiBuffer limited;
    limited.reserve(1);
    limited.set_realtime_capacity_limit();
    limited.add(event(0xb0, 1, 123));
    input.clear();
    input.add(event(0x80, 60, 9, 17));
    CHECK_FALSE(transpose.process(input, limited, 12));

    transpose.queue_releases();
    input.clear();
    limited.clear();
    CHECK_FALSE(transpose.process(input, limited, 12));
    REQUIRE(limited.size() == 1);
    CHECK(limited[0].note() == 67);
    CHECK(limited[0].velocity() == 9);
    CHECK(limited[0].sample_offset == 0);
    limited.clear();
    REQUIRE(transpose.process(input, limited, 12));
    REQUIRE(limited.size() == 1);
    CHECK(limited[0].is_note_off());
    CHECK(limited[0].channel() == 1);
    CHECK(limited[0].note() == 68);
    CHECK(limited[0].sample_offset == 0);
}

TEST_CASE("refused channel termination retries before new attacks", "[midi][transpose]") {
    HeldPitchTranspose<> transpose;
    MidiBuffer input, output;
    input.add(event(0x90, 60));
    REQUIRE(transpose.process(input, output, 7));
    REQUIRE(output[0].note() == 67);

    MidiBuffer full;
    full.set_realtime_capacity_limit();
    input.clear();
    input.add(event(0xb0, 123, 0, 5));
    CHECK_FALSE(transpose.process(input, full, 12));
    input.clear();
    input.add(event(0xb0, 120, 0, 9));
    input.add(event(0xb0, 123, 0, 10));
    input.add(event(0x90, 60));
    CHECK_FALSE(transpose.process(input, full, 12));
    CHECK(full.empty());

    input.clear();
    output.clear();
    REQUIRE(transpose.process(input, output, 12));
    REQUIRE(output.size() == 1);
    CHECK(output[0].data()[0] == 0xb0);
    CHECK(output[0].data()[1] == 120);
    CHECK(output[0].sample_offset == 0);

    output.clear();
    input.add(event(0x80, 60));
    REQUIRE(transpose.process(input, output, 12));
    CHECK(output.empty());
    input.clear();
    input.add(event(0x90, 60));
    input.add(event(0x80, 60));
    REQUIRE(transpose.process(input, output, 12));
    REQUIRE(output.size() == 2);
    CHECK(output[0].note() == 72);
    CHECK(output[1].note() == 72);
}

TEST_CASE("a refused All Notes Off survives until a later block", "[midi][transpose]") {
    HeldPitchTranspose<> transpose;
    MidiBuffer input, output;
    input.add(event(0x92, 60));
    REQUIRE(transpose.process(input, output, 7));
    output.clear();
    output.set_realtime_capacity_limit();
    output.add(event(0xb2, 1, 2));
    input.clear();
    input.add(event(0xb2, 123, 0, 14));
    CHECK_FALSE(transpose.process(input, output, 12));

    input.clear();
    output.clear();
    REQUIRE(transpose.process(input, output, 12));
    REQUIRE(output.size() == 1);
    CHECK(output[0].data()[0] == 0xb2);
    CHECK(output[0].data()[1] == 123);
    CHECK(output[0].sample_offset == 0);
}

TEST_CASE("host reset retires only prior owned keys until their next attack", "[midi][transpose]") {
    HeldPitchTranspose<1> transpose;
    MidiBuffer input, output;
    input.add(event(0x90, 60));
    input.add(event(0x90, 61));
    CHECK_FALSE(transpose.process(input, output, 7));

    transpose.queue_releases();
    input.clear();
    output.clear();
    REQUIRE(transpose.process(input, output, 12));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 67);

    input.add(event(0x80, 60));
    input.add(event(0x90, 61, 0));
    input.add(event(0x80, 62));
    output.clear();
    REQUIRE(transpose.process(input, output, 12));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 74);

    input.clear();
    output.clear();
    input.add(event(0x90, 60));
    REQUIRE(transpose.process(input, output, 2));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 62);

    input.clear();
    output.clear();
    input.add(event(0x80, 60));
    REQUIRE(transpose.process(input, output, 12));
    REQUIRE(output.size() == 1);
    CHECK(output[0].note() == 62);
}
