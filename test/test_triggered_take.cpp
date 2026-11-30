#include <pulp/audio/triggered_take.hpp>

#include "harness/rt_allocation_probe.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>

using namespace pulp::audio;

TEST_CASE("Armed take includes pre-roll and requires uninterrupted quiet", "[audio][capture]") {
    constexpr TriggeredTakeConfig config{
        .pre_roll_frames = 4, .quiet_frames = 3, .max_recorded_frames = 9};
    TriggeredTake take;
    REQUIRE(take.arm(config, 2));
    CHECK_FALSE(take.arm(config));
    CHECK(take.state() == TriggeredTakeState::kArmed);

    constexpr std::array<TriggeredTakeFrame, 8> input{{
        {.quiet = true},
        {.onset = true, .quiet = true},
        {.quiet = true},
        {.quiet = true},
        {},
        {.quiet = true},
        {.quiet = true},
        {.quiet = true},
    }};
    std::optional<TriggeredTakeResult> result;
    std::size_t completions = 0;
    std::size_t last = 0;
    bool allocated = false;
    {
        pulp::test::RtAllocationProbe probe;
        for (std::size_t frame = 0; frame < input.size(); ++frame) {
            if (const auto completed = take.process_frame(input[frame])) {
                result = completed;
                ++completions;
                last = frame;
            }
        }
        allocated = probe.saw_allocation();
    }
    REQUIRE(result);
    CHECK_FALSE(allocated);
    CHECK(completions == 1);
    CHECK(last == 7);
    CHECK(result->end == TriggeredTakeEnd::kQuiet);
    CHECK(result->pre_roll_frames == 3);
    CHECK(result->recorded_frames == 7);
    CHECK(result->frame_count() == 10);
    CHECK(take.state() == TriggeredTakeState::kIdle);
    CHECK_FALSE(take.process_frame({.onset = true}));
}

TEST_CASE("Armed take enforces its capacity and resets on cancel", "[audio][capture]") {
    const TriggeredTakeConfig config{
        .pre_roll_frames = 9, .quiet_frames = 2, .max_recorded_frames = 3};
    TriggeredTake take;
    CHECK_FALSE(take.arm({}));
    CHECK_FALSE(take.arm({.quiet_frames = 1}));
    CHECK_FALSE(take.arm({.max_recorded_frames = 1}));
    CHECK_FALSE(take.arm({.pre_roll_frames = std::numeric_limits<std::uint64_t>::max(),
                          .quiet_frames = 1,
                          .max_recorded_frames = 1}));

    REQUIRE(take.arm(config, 20));
    CHECK_FALSE(take.process_frame({.onset = true}));
    CHECK(take.state() == TriggeredTakeState::kRecording);
    CHECK_FALSE(take.process_frame({.quiet = true}));
    take.cancel();
    CHECK(take.state() == TriggeredTakeState::kIdle);
    REQUIRE(take.arm(config));
    CHECK_FALSE(take.process_frame({.onset = true}));
    CHECK_FALSE(take.process_frame({}));
    const auto limited = take.process_frame({.quiet = true});
    REQUIRE(limited);
    CHECK(limited->end == TriggeredTakeEnd::kFrameLimit);
    CHECK(limited->recorded_frames == 3);
    CHECK(limited->pre_roll_frames == 0);

    REQUIRE(take.arm(config, 20));
    CHECK_FALSE(take.process_frame({.onset = true}));
    CHECK_FALSE(take.process_frame({.quiet = true}));
    const auto tied = take.process_frame({.quiet = true});
    REQUIRE(tied);
    CHECK(tied->end == TriggeredTakeEnd::kQuiet);
    CHECK(tied->frame_count() == 12);
}
