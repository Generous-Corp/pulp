#include <pulp/midi/mpe_config_messages.hpp>
#include <pulp/midi/parameter_write.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <span>

using namespace pulp::midi;

TEST_CASE("MIDI parameter writes preserve exact integer values and order", "[midi][rpn]") {
    constexpr auto coarse = MidiParameterWrite::encode({
        .channel = 15,
        .parameter = 0x0103,
        .value = 127,
    });
    static_assert(!MidiParameterWrite{});
    static_assert(MidiParameterWrite{}.size() == 0);
    static_assert(static_cast<bool>(coarse));
    static_assert(coarse.size() == 3);
    static_assert(coarse[0] == MidiParameterWrite::Message{0xbf, 101, 2});
    static_assert(coarse[1] == MidiParameterWrite::Message{0xbf, 100, 3});
    static_assert(coarse[2] == MidiParameterWrite::Message{0xbf, 6, 127});

    constexpr auto fine = MidiParameterWrite::encode({
        .kind = MidiParameterKind::kNonRegistered,
        .channel = 2,
        .parameter = 0x1234,
        .value = 0x2345,
        .width = MidiParameterValueWidth::k14Bit,
    });
    REQUIRE(fine);
    const auto& messages = fine;
    REQUIRE(messages.size() == 4);
    CHECK(messages[0] == MidiParameterWrite::Message{0xb2, 99, 0x24});
    CHECK(messages[1] == MidiParameterWrite::Message{0xb2, 98, 0x34});
    CHECK(messages[2] == MidiParameterWrite::Message{0xb2, 6, 0x46});
    CHECK(messages[3] == MidiParameterWrite::Message{0xb2, 38, 0x45});

    const auto zero = MidiParameterWrite::encode({
        .value = 0,
        .width = MidiParameterValueWidth::k14Bit,
    });
    const auto maximum = MidiParameterWrite::encode({
        .value = 16383,
        .width = MidiParameterValueWidth::k14Bit,
    });
    REQUIRE(zero);
    REQUIRE(maximum);
    CHECK(zero[2] == MidiParameterWrite::Message{0xb0, 6, 0});
    CHECK(zero[3] == MidiParameterWrite::Message{0xb0, 38, 0});
    CHECK(maximum[2] == MidiParameterWrite::Message{0xb0, 6, 127});
    CHECK(maximum[3] == MidiParameterWrite::Message{0xb0, 38, 127});
}

TEST_CASE("A temporary MIDI parameter sequence can be iterated safely", "[midi][rpn]") {
    std::size_t count = 0;
    for (auto packet : MidiParameterWrite::encode({.value = 12})) {
        CHECK(packet[0] == 0xb0);
        ++count;
    }
    CHECK(count == 3);
    CHECK(MidiParameterWrite::encode({.value = 128}).size() == 0);
}

TEST_CASE("Invalid MIDI parameter writes return no sequence", "[midi][rpn]") {
    CHECK_FALSE(MidiParameterWrite::encode({.channel = -1}));
    CHECK_FALSE(MidiParameterWrite::encode({.channel = 16}));
    CHECK_FALSE(MidiParameterWrite::encode({.parameter = -1}));
    CHECK_FALSE(MidiParameterWrite::encode({.parameter = 16384}));
    CHECK_FALSE(MidiParameterWrite::encode({.parameter = 16383}));
    CHECK_FALSE(MidiParameterWrite::encode({.value = -1}));
    CHECK_FALSE(MidiParameterWrite::encode({.value = 128}));
    CHECK_FALSE(
        MidiParameterWrite::encode({.value = 16384, .width = MidiParameterValueWidth::k14Bit}));
    CHECK_FALSE(MidiParameterWrite::encode({.kind = static_cast<MidiParameterKind>(2)}));
    CHECK_FALSE(MidiParameterWrite::encode({.width = static_cast<MidiParameterValueWidth>(2)}));
    CHECK_FALSE(MidiParameterWrite::encode(
        {.kind = MidiParameterKind::kNonRegistered, .parameter = 16383}));
    CHECK(MidiParameterWrite::encode(
        {.kind = MidiParameterKind::kNonRegistered, .parameter = 16382}));
    CHECK(MidiParameterWrite::encode({.parameter = 16382}));
}

TEST_CASE("MPE builders preserve their original parameter bytes", "[midi][mpe][rpn]") {
    const auto check = [](const auto& events,
                          std::span<const MidiParameterWrite::Message> expected) {
        REQUIRE(events.size() == expected.size());
        std::size_t index = 0;
        for (const auto& event : events) {
            REQUIRE(event.size() == 3);
            CHECK(MidiParameterWrite::Message{event.data()[0], event.data()[1], event.data()[2]} ==
                  expected[index++]);
            CHECK(event.sample_offset == 0);
            CHECK(event.timestamp == 0.0);
        }
    };
    constexpr MidiParameterWrite::Message zone[]{{0xbf, 101, 0}, {0xbf, 100, 6}, {0xbf, 6, 15}};
    constexpr MidiParameterWrite::Message range[]{
        {0xb2, 101, 0}, {0xb2, 100, 0}, {0xb2, 6, 3}, {0xb2, 38, 99}};
    check(mpe_configuration_message(15, 255), zone);
    check(mpe_pitch_bend_range_message(18, 3.999f), range);
}
