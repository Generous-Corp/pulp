#include "timebase_test_helpers.hpp"

#include <pulp/audio/buffer.hpp>
#include <pulp/playback/metronome.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

using namespace pulp;
using namespace pulp::playback;
using namespace pulp::timebase;

namespace {

TransportSnapshot next_block(MasterTransport& transport, std::uint32_t frames) {
    TransportSnapshot block;
    REQUIRE(transport.begin_block(frames, block) == TransportError::None);
    return block;
}

} // namespace

TEST_CASE("playback click lands on exact samples across a tempo ramp and meter change",
          "[playback][metronome]") {
    constexpr auto kQuarter = kTicksPerQuarter;
    const std::array tempo_points{
        TempoPoint{{0}, 120.0, TempoCurve::LinearInTicks},
        TempoPoint{{4 * kQuarter}, 60.0},
    };
    const auto tempo = require_compiled_tempo_map(tempo_points, RationalRate{48'000, 1});
    const std::array meter_points{
        MeterPoint{{0}, {4, 4}},
        MeterPoint{{4 * kQuarter}, {3, 8}},
    };
    const auto meter = CompiledMeterMap::compile(meter_points);
    REQUIRE(meter);

    // 192000 * log(120 / (120 - 15 * quarter)) during the linear ramp.
    // After the 133084 anchor at 60 BPM each eighth takes 24000 samples.
    const std::array expected{
        ScheduledClick{{0}, 0, true},
        ScheduledClick{{kQuarter}, 25'638, false},
        ScheduledClick{{2 * kQuarter}, 55'235, false},
        ScheduledClick{{3 * kQuarter}, 90'241, false},
        ScheduledClick{{4 * kQuarter}, 133'084, true},
        ScheduledClick{{9 * kQuarter / 2}, 157'084, false},
        ScheduledClick{{5 * kQuarter}, 181'084, false},
        ScheduledClick{{11 * kQuarter / 2}, 205'084, true},
    };
    MasterTransport transport;
    constexpr std::uint32_t kBlockSize = 257;
    REQUIRE(transport.prepare(tempo, {.max_buffer_size = kBlockSize, .initially_playing = true}) ==
            TransportError::None);

    std::size_t next_event = 0;
    std::uint32_t block_start = 0;
    audio::Buffer<float> monitor(2, kBlockSize);
    const ClickSchedule schedule{.meter_map = &meter.value()};
    // Force block boundaries at an internal ramp beat and the meter change.
    for (const auto end : {25'638u, 133'084u, 210'000u}) {
        while (block_start < end) {
            const auto frames = std::min(kBlockSize, end - block_start);
            const auto block = next_block(transport, frames);
            std::array<ScheduledClick, 2> actual{};
            std::size_t count = 0;
            for_each_scheduled_click(block, schedule, [&](ScheduledClick click) noexcept {
                if (count < actual.size())
                    actual[count] = click;
                ++count;
            });

            auto view = monitor.view().slice(0, frames);
            view.clear();
            std::fill(view.channel(0).begin(), view.channel(0).end(), 0.125f);
            std::fill(view.channel(1).begin(), view.channel(1).end(), 0.125f);
            render_monitor_click(view, block, schedule, {.output_channel = 1});
            std::size_t event_in_block = 0;
            for (std::uint32_t frame = 0; frame < frames; ++frame) {
                const auto sample = block_start + frame;
                float level = 0.125f;
                if (next_event < expected.size() && expected[next_event].sample_offset == sample) {
                    const auto click = expected[next_event++];
                    REQUIRE(event_in_block < count);
                    REQUIRE(event_in_block < actual.size());
                    const auto scheduled = actual[event_in_block++];
                    CHECK(scheduled.tick == click.tick);
                    CHECK(scheduled.sample_offset == frame);
                    CHECK(scheduled.accented == click.accented);
                    level += click.accented ? 0.5f : 0.25f;
                }
                REQUIRE(view.channel(0)[frame] == 0.125f);
                REQUIRE(view.channel(1)[frame] == level);
            }
            REQUIRE(count == event_in_block);
            block_start += frames;
        }
    }
    REQUIRE(next_event == expected.size());
}

TEST_CASE("playback count-in renders only its half-open window without capture",
          "[playback][metronome]") {
    constexpr auto kQuarter = kTicksPerQuarter;
    constexpr std::uint32_t kFrames = 72'001;
    const std::array tempo_points{TempoPoint{{0}, 120.0}};
    const auto tempo = require_compiled_tempo_map(tempo_points, RationalRate{48'000, 1});
    const auto meter = CompiledMeterMap::compile(MeterMap{});
    REQUIRE(meter);
    MasterTransport transport;
    REQUIRE(transport.prepare(tempo, {.max_buffer_size = kFrames,
                                      .initial_position = {-3 * kQuarter},
                                      .initially_playing = true}) == TransportError::None);

    audio::Buffer<float> monitor(1, kFrames);
    auto view = monitor.view();
    const ClickSchedule schedule{
        .meter_map = &meter.value(),
        .start = SamplePosition{-48'000},
        .end = SamplePosition{0},
    };
    const auto playing = next_block(transport, kFrames);
    render_monitor_click(view, playing, schedule, {.output_channel = 1});
    REQUIRE(std::all_of(view.channel(0).begin(), view.channel(0).end(),
                        [](float sample) { return sample == 0.0f; }));
    render_monitor_click(view, playing, schedule, {});
    const auto samples = view.channel(0);
    REQUIRE(samples[24'000] == 0.25f);
    REQUIRE(samples[48'000] == 0.25f);
    REQUIRE(std::count_if(samples.begin(), samples.end(),
                          [](float sample) { return sample != 0.0f; }) == 2);

    REQUIRE(transport.seek({-2 * kQuarter}) == TransportError::None);
    REQUIRE(transport.set_playing(false) == TransportError::None);
    view.clear();
    render_monitor_click(view, next_block(transport, 1), schedule, {});
    REQUIRE(view.channel(0)[0] == 0.0f);
}
