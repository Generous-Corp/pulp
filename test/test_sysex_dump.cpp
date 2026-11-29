#include <pulp/midi/device.hpp>
#include <pulp/midi/sysex_dump.hpp>

#include "harness/rt_allocation_probe.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

using namespace pulp::midi;

template <typename Source>
concept CanParseDump =
    requires(Source&& source) { SysexDumpView::parse(std::forward<Source>(source)); };

static_assert(CanParseDump<const std::vector<std::uint8_t>&>);
static_assert(CanParseDump<std::span<const std::uint8_t, 3>>);
static_assert(!CanParseDump<std::vector<std::uint8_t>>);
static_assert(!CanParseDump<std::array<std::uint8_t, 3>>);

TEST_CASE("SysEx dump validation and traversal do not allocate", "[midi][sysex]") {
    constexpr std::array<std::uint8_t, 5> bytes{0xf0, 0x41, 0xf7, 0xf0, 0xf7};
    std::size_t visited_bytes = 0;
    bool accepted = false;
    bool allocated = false;
    {
        pulp::test::RtAllocationProbe probe;
        const auto dump = SysexDumpView::parse(bytes);
        accepted = dump.has_value();
        if (dump) {
            dump.value().for_each_frame(
                [&](SysexDumpFrame frame) { visited_bytes += frame.bytes.size(); });
        }
        allocated = probe.saw_allocation();
    }
    REQUIRE(accepted);
    CHECK(visited_bytes == bytes.size());
    CHECK_FALSE(allocated);
}

TEST_CASE("A validated SysEx dump exposes original framed bytes and offsets", "[midi][sysex]") {
    constexpr std::array<std::uint8_t, 9> bytes{0xf0, 0x41, 0x05, 0xf7, 0xf0,
                                                0xf7, 0xf0, 0x7e, 0xf7};
    const auto dump = SysexDumpView::parse(bytes);
    REQUIRE(dump);
    REQUIRE(dump.value().frame_count() == 3);

    constexpr std::array<std::size_t, 3> offsets{0, 4, 6};
    constexpr std::array<std::size_t, 3> lengths{4, 2, 3};
    std::vector<std::uint8_t> extracted;
    for (int pass = 0; pass < 2; ++pass) {
        std::size_t index = 0;
        dump.value().for_each_frame([&](SysexDumpFrame frame) {
            REQUIRE(index < offsets.size());
            CHECK(frame.offset == offsets[index]);
            CHECK(frame.bytes.size() == lengths[index]);
            CHECK(frame.bytes.data() == bytes.data() + offsets[index]);
            if (pass == 0 && index == 2)
                extracted.assign(frame.bytes.begin(), frame.bytes.end());
            ++index;
        });
        CHECK(index == offsets.size());
    }
    CHECK(extracted == std::vector<std::uint8_t>{0xf0, 0x7e, 0xf7});
    const auto selected = SysexDumpView::parse(extracted);
    REQUIRE(selected);
    CHECK(selected.value().frame_count() == 1);
}

TEST_CASE("SysEx dump errors report absolute byte positions", "[midi][sysex]") {
    constexpr std::array<std::uint8_t, 7> bytes{0xf0, 0x41, 0xf7, 0xf0, 0x7f, 0x01, 0xf7};
    const auto check = [](std::span<const std::uint8_t> input, SysexDumpLimits limits,
                          SysexDumpError code, std::size_t offset) {
        const auto dump = SysexDumpView::parse(input, limits);
        REQUIRE_FALSE(dump);
        CHECK(dump.error().code == code);
        CHECK(dump.error().offset == offset);
    };

    check({}, {}, SysexDumpError::kEmpty, 0);
    check(std::span{bytes}.first(6), {}, SysexDumpError::kUnterminatedFrame, 6);
    check(bytes, {.max_file_bytes = 6}, SysexDumpError::kFileLimit, 6);
    check(bytes, {.max_frame_bytes = 3}, SysexDumpError::kFrameLimit, 6);
    check(bytes, {.max_frame_bytes = 0}, SysexDumpError::kFrameLimit, 0);
    check(bytes, {.max_frames = 1}, SysexDumpError::kFrameCountLimit, 3);
    check(bytes, {.max_frames = 0}, SysexDumpError::kFrameCountLimit, 0);
    check(std::array<std::uint8_t, 3>{0xf0, 0xf7, 0x7f}, {}, SysexDumpError::kExpectedStart, 2);
    check(std::array<std::uint8_t, 4>{0xf0, 0xf7, 0xf0, 0xf8}, {},
          SysexDumpError::kUnexpectedStatus, 3);
    CHECK(
        SysexDumpView::parse(bytes, {.max_file_bytes = 7, .max_frame_bytes = 4, .max_frames = 2}));
}

TEST_CASE("The device validator still accepts exactly one strict SysEx frame", "[midi][sysex]") {
    constexpr std::array<std::uint8_t, 2> empty_payload{0xf0, 0xf7};
    constexpr std::array<std::uint8_t, 4> complete{0xf0, 0x41, 0x7f, 0xf7};
    constexpr std::array<std::uint8_t, 4> multiple{0xf0, 0xf7, 0xf0, 0xf7};
    constexpr std::array<std::uint8_t, 4> realtime{0xf0, 0x41, 0xf8, 0xf7};

    CHECK(is_valid_sysex_message(empty_payload));
    CHECK(is_valid_sysex_message(complete));
    CHECK_FALSE(is_valid_sysex_message(multiple));
    CHECK_FALSE(is_valid_sysex_message(realtime));
    CHECK_FALSE(is_valid_sysex_message(std::span{complete}.first(3)));
    CHECK_FALSE(is_valid_sysex_message(std::span{complete}.subspan(1)));
    CHECK(SysexDumpView::parse(multiple));

    std::vector<std::uint8_t> largest(kMaxSysexSendBytes, 0);
    largest.front() = 0xf0;
    largest.back() = 0xf7;
    CHECK(is_valid_sysex_message(largest));
    largest.insert(largest.end() - 1, 0);
    CHECK_FALSE(is_valid_sysex_message(largest));
}
