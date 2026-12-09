#include "timebase_test_helpers.hpp"

#include <pulp/audio/buffer.hpp>
#include <pulp/host/monitor_click_controls.hpp>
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

    REQUIRE(transport.set_meter({7, 8}) == TransportError::None);
    std::size_t next_event = 0;
    std::uint32_t block_start = 0;
    const ClickSchedule schedule{.meter_map = &meter.value()};
    // Force block boundaries at an internal ramp beat and the meter change.
    for (const auto end : {25'638u, 133'084u, 210'000u}) {
        while (block_start < end) {
            const auto frames = std::min(kBlockSize, end - block_start);
            const auto block = next_block(transport, frames);
            REQUIRE((block.meter == MeterSignature{7, 8}));
            std::array<ScheduledClick, 2> actual{};
            std::size_t count = 0;
            for_each_scheduled_click(block, schedule, [&](ScheduledClick click) noexcept {
                if (count < actual.size())
                    actual[count] = click;
                ++count;
            });

            std::size_t event_in_block = 0;
            while (next_event < expected.size() &&
                   expected[next_event].sample_offset < block_start + frames) {
                const auto click = expected[next_event++];
                REQUIRE(click.sample_offset >= block_start);
                REQUIRE(event_in_block < count);
                REQUIRE(event_in_block < actual.size());
                const auto scheduled = actual[event_in_block++];
                CHECK(scheduled.tick == click.tick);
                CHECK(scheduled.sample_offset == click.sample_offset - block_start);
                CHECK(scheduled.accented == click.accented);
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
    const std::array tempo_points{
        TempoPoint{{0}, 120.0, TempoCurve::LinearInTicks},
        TempoPoint{{4 * kQuarter}, 60.0},
    };
    const auto tempo = require_compiled_tempo_map(tempo_points, RationalRate{48'000, 1});
    const std::array meter_points{MeterPoint{{0}, {4, 4}}, MeterPoint{{4 * kQuarter}, {3, 8}}};
    const auto meter = CompiledMeterMap::compile(meter_points);
    REQUIRE(meter);

    CHECK_FALSE(count_in_window(meter.value(), tempo, {0}, 0));
    const auto pre_roll = count_in_window(meter.value(), tempo, {0}, 1);
    REQUIRE(pre_roll);
    CHECK(pre_roll->start == SamplePosition{-96'000});
    CHECK(pre_roll->start_tick == TickPosition{-4 * kQuarter});
    CHECK(pre_roll->end == SamplePosition{0});
    const auto across_change = count_in_window(meter.value(), tempo, {11 * kQuarter / 2}, 2);
    REQUIRE(across_change);
    CHECK(across_change->start == SamplePosition{0});
    CHECK(across_change->end == SamplePosition{205'084});

    // End five samples after an onset, so its tail would otherwise leak.
    const auto clipped = count_in_window(meter.value(), tempo, {kQuarter + 120}, 1);
    REQUIRE(clipped);
    CHECK(clipped->start == SamplePosition{-96'000});
    CHECK(clipped->end == SamplePosition{25'643});
    const auto first_sample = -120'000;
    const auto stop = static_cast<std::uint32_t>(clipped->end.value - first_sample);
    const auto frames = stop + 20;
    MasterTransport transport;
    REQUIRE(transport.prepare(tempo, {.max_buffer_size = frames,
                                      .initial_position = {-5 * kQuarter},
                                      .initially_playing = true}) == TransportError::None);

    audio::Buffer<float> monitor(1, frames);
    auto view = monitor.view();
    const ClickSchedule schedule{
        .meter_map = &meter.value(), .start = clipped->start, .end = clipped->end};
    const auto playing = next_block(transport, frames);
    MonitorClickRenderer renderer;
    renderer.render(view, playing, schedule, {.output_channel = 1});
    const auto samples = view.channel(0);
    REQUIRE(std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0; }));
    renderer.render(view, playing, schedule, {});
    REQUIRE(std::all_of(samples.begin(), samples.begin() + 24'000,
                        [](float sample) { return sample == 0; }));
    CHECK(samples[24'000] == 0.5f);
    CHECK(samples[stop - 1] != 0.0f);
    REQUIRE(std::all_of(samples.begin() + stop, samples.end(),
                        [](float sample) { return sample == 0; }));

    REQUIRE(transport.seek({-4 * kQuarter}) == TransportError::None);
    REQUIRE(transport.set_playing(false) == TransportError::None);
    view.clear();
    renderer.render(view, next_block(transport, 1), schedule, {});
    REQUIRE(view.channel(0)[0] == 0.0f);
}

TEST_CASE("playback click tone decays identically across callback boundaries",
          "[playback][metronome]") {
    const std::array points{TempoPoint{{0}, 120.0}};
    const auto tempo = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    const auto meter = CompiledMeterMap::compile(MeterMap{});
    REQUIRE(meter);
    constexpr std::uint32_t kFrames = 1'020;
    constexpr std::uint32_t kSplit = 3;
    MasterTransport transport;
    REQUIRE(transport.prepare(tempo, {.max_buffer_size = kFrames, .initially_playing = true}) ==
            TransportError::None);
    const ClickSchedule schedule{.meter_map = &meter.value()};
    audio::Buffer<float> whole(2, kFrames);
    audio::Buffer<float> split(2, kFrames);
    auto whole_view = whole.view();
    constexpr ClickMonitorRoute kRoute{.output_channel = 1};
    MonitorClickRenderer renderer;
    renderer.render(whole_view, next_block(transport, kFrames), schedule, kRoute);
    REQUIRE(transport.seek({0}) == TransportError::None);
    renderer.reset();
    auto first = split.view().slice(0, kSplit);
    auto rest = split.view().slice(kSplit, kFrames - kSplit);
    renderer.render(first, next_block(transport, kSplit), schedule, kRoute);
    renderer.render(rest, next_block(transport, kFrames - kSplit), schedule, kRoute);

    REQUIRE(std::equal(whole.channel(1).begin(), whole.channel(1).end(), split.channel(1).begin()));
    CHECK(split.channel(1)[0] == 0.5f);
    CHECK(split.channel(1)[1] > 0.0f);
    CHECK(split.channel(1)[10] < 0.0f);
    CHECK(split.channel(1)[20] > split.channel(1)[940]);
    REQUIRE(std::all_of(split.channel(1).begin() + 960, split.channel(1).end(),
                        [](float sample) { return sample == 0; }));
    REQUIRE(std::all_of(split.channel(0).begin(), split.channel(0).end(),
                        [](float sample) { return sample == 0; }));
}

TEST_CASE("playback click keeps coincident beats at an exact sample boundary",
          "[playback][metronome]") {
    const std::array points{TempoPoint{{0}, 100.0}};
    const auto tempo = require_compiled_tempo_map(points, RationalRate{1, 1});
    const auto meter = CompiledMeterMap::compile(MeterMap{});
    REQUIRE(meter);
    MasterTransport transport;
    REQUIRE(transport.prepare(tempo, {.max_buffer_size = 1, .initially_playing = true}) ==
            TransportError::None);
    (void)next_block(transport, 1);
    const auto block = next_block(transport, 1);
    REQUIRE(block.ranges[0].timeline_sample_start == SamplePosition{1});
    std::array<ScheduledClick, 2> clicks{};
    std::size_t count = 0;
    for_each_scheduled_click(block, {.meter_map = &meter.value()},
                             [&](ScheduledClick click) noexcept {
                                 if (count < clicks.size())
                                     clicks[count] = click;
                                 ++count;
                             });
    REQUIRE(count == clicks.size());
    CHECK(clicks[0].tick == TickPosition{kTicksPerQuarter});
    CHECK(clicks[1].tick == TickPosition{2 * kTicksPerQuarter});
    CHECK(clicks[0].sample_offset == 0);
    CHECK(clicks[1].sample_offset == 0);
}

TEST_CASE("monitor click controls register automatable route and count-in values",
          "[playback][metronome]") {
    using Controls = host::MonitorClickControls;
    state::StateStore store;
    const auto controls = Controls::register_in(store);
    REQUIRE(controls);
    for (const auto id : {Controls::kEnabled, Controls::kBeatLevel, Controls::kAccentLevel,
                          Controls::kOutputChannel, Controls::kCountInBars}) {
        const auto* info = store.info(id);
        REQUIRE(info);
        CHECK(state::is_automatable_param(*info));
    }
    CHECK_FALSE(controls->read().enabled);
    store.set_value(Controls::kEnabled, 1.0f);
    store.set_value(Controls::kBeatLevel, 0.125f);
    store.set_value(Controls::kAccentLevel, 0.75f);
    store.set_value(Controls::kOutputChannel, 2.2f);
    store.set_value(Controls::kCountInBars, 3.0f);
    const auto settings = controls->read();
    CHECK(settings.enabled);
    CHECK(settings.route.beat_level == 0.125f);
    CHECK(settings.route.accent_level == 0.75f);
    CHECK(settings.route.output_channel == 2);
    CHECK(settings.count_in_bars == 3);

    state::StateStore conflicting;
    REQUIRE(conflicting.add_parameter({.id = Controls::kCountInBars, .name = "Existing"}));
    CHECK_FALSE(Controls::register_in(conflicting));
    CHECK(conflicting.info(Controls::kEnabled) == nullptr);
}
