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

TransportSnapshot host_mapped_block(const CompiledTempoMap& tempo) {
    constexpr std::uint32_t kFrames = 9'600;
    constexpr auto kStartTick = -kTicksPerQuarter / 10;
    constexpr auto kEndTick = 3 * kTicksPerQuarter / 10;
    return TransportSnapshot{
        .tempo_map = &tempo,
        .sample_rate = tempo.sample_rate(),
        .frame_count = kFrames,
        .is_playing = true,
        .tempo_bpm = 120.0,
        .ranges = {TransportRange{
            .frame_count = kFrames,
            .timeline_sample_start = tempo.ticks_to_samples({kStartTick}),
            .timeline_tick_start = {kStartTick},
            .timeline_tick_end = {kEndTick},
            .host_beat_mapping = true,
            .host_tick_start = static_cast<double>(kStartTick),
            .host_tick_end = static_cast<double>(kEndTick),
            .has_precise_host_ticks = true,
        }},
        .range_count = 1,
    };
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

TEST_CASE("playback host click uses document sample window membership", "[playback][metronome]") {
    const std::array points{TempoPoint{{0}, 60.0}};
    const auto tempo = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    const auto meter = CompiledMeterMap::compile(MeterMap{});
    REQUIRE(meter);
    const auto block = host_mapped_block(tempo);
    REQUIRE(block.ranges[0].timeline_sample_start == SamplePosition{-4'800});

    ScheduledClick onset{};
    std::size_t count = 0;
    const auto visit = [&](ScheduledClick click) noexcept {
        onset = click;
        ++count;
    };
    const ClickSchedule schedule{
        .meter_map = &meter.value(), .start = SamplePosition{0}, .end = SamplePosition{4'800}};
    REQUIRE(for_each_scheduled_click(block, schedule, visit) == ClickRenderStatus::kOk);
    REQUIRE(count == 1);
    CHECK(onset.tick == TickPosition{0});
    CHECK(onset.sample_offset == 2'400);
    CHECK(onset.accented);

    count = 0;
    REQUIRE(for_each_scheduled_click(block, {.meter_map = &meter.value(), .end = SamplePosition{0}},
                                     visit) == ClickRenderStatus::kOk);
    CHECK(count == 0);
}

TEST_CASE("playback host count-in clips the click tail at its projected end",
          "[playback][metronome]") {
    const std::array points{TempoPoint{{0}, 60.0}};
    const auto tempo = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    const auto block = host_mapped_block(tempo);
    const ClickSchedule schedule{
        .fixed_interval = {kTicksPerQuarter / 40},
        .start = SamplePosition{-2'400},
        .end = SamplePosition{0},
    };
    audio::Buffer<float> monitor(1, block.frame_count);
    auto view = monitor.view();
    MonitorClickRenderer renderer;
    REQUIRE(renderer.render(view, block, schedule, {}) == ClickRenderStatus::kOk);
    const auto samples = view.channel(0);
    CHECK(std::all_of(samples.begin(), samples.begin() + 1'200,
                      [](float sample) { return sample == 0.0f; }));
    CHECK(samples[1'200] == 0.25f);
    CHECK(samples[2'399] != 0.0f);
    CHECK(std::all_of(samples.begin() + 2'400, samples.end(),
                      [](float sample) { return sample == 0.0f; }));
}

TEST_CASE("playback host count-in retains authored tick window boundaries",
          "[playback][metronome]") {
    const std::array points{TempoPoint{{0}, 127.0}};
    const auto tempo = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    const auto meter = CompiledMeterMap::compile(MeterMap{});
    REQUIRE(meter);
    const auto window = count_in_window(meter.value(), tempo, {kTicksPerQuarter}, 1);
    REQUIRE(window);
    CHECK(window->end == SamplePosition{22'677});
    CHECK(window->end_tick == TickPosition{kTicksPerQuarter});

    const auto host_block = [&](std::int64_t first, std::uint32_t frames) {
        return TransportSnapshot{
            .tempo_map = &tempo,
            .sample_rate = tempo.sample_rate(),
            .frame_count = frames,
            .is_playing = true,
            .tempo_bpm = 120.0,
            .ranges = {TransportRange{
                .frame_count = frames,
                .timeline_sample_start = tempo.ticks_to_samples(
                    {static_cast<std::int64_t>(first * kTicksPerQuarter / 24'000)}),
                .host_beat_mapping = true,
                .host_tick_start = first / 24'000.0 * kTicksPerQuarter,
                .host_tick_end = (first + frames) / 24'000.0 * kTicksPerQuarter,
                .has_precise_host_ticks = true,
            }},
            .range_count = 1,
        };
    };
    const auto block = host_block(23'808, 257);
    const auto& range = block.ranges[0];
    CHECK(click_window_output_offset(range, tempo, window->end) == 191);
    CHECK(click_tick_output_offset(range, tempo, window->end_tick) == 192);
    CHECK(click_tick_output_offset(range, tempo, {0}) == 0);
    CHECK(click_tick_output_offset(range, tempo, {2 * kTicksPerQuarter}) == 257);

    const auto last_frame = host_block(23'937, 64).ranges[0];
    CHECK(click_tick_output_offset(last_frame, tempo, window->end_tick) == 63);
    std::uint32_t event_offset = 0;
    REQUIRE(host_mapped_output_offset_for_tick(last_frame, window->end_tick, event_offset));
    CHECK(event_offset == 63);
    CHECK_FALSE(host_mapped_output_offset_for_tick(host_block(23'936, 64).ranges[0],
                                                   window->end_tick, event_offset));
    REQUIRE(host_mapped_output_offset_for_tick(host_block(24'000, 64).ranges[0], window->end_tick,
                                               event_offset));
    CHECK(event_offset == 0);

    // Sample bounds map by 127/120. The first is exactly at frame 32, while
    // the negative document position is 1/120 of a frame before frame 63.
    CHECK(click_window_output_offset(host_block(23'971, 64).ranges[0], tempo, {22'680}) == 32);
    CHECK(click_window_output_offset(host_block(-24'048, 64).ranges[0], tempo, {-22'663}) == 62);

    std::size_t count = 0;
    ScheduledClick onset{};
    REQUIRE(for_each_scheduled_click(block,
                                     {.meter_map = &meter.value(), .start_tick = window->end_tick},
                                     [&](ScheduledClick click) noexcept {
                                         ++count;
                                         onset = click;
                                     }) == ClickRenderStatus::kOk);
    CHECK(count == 1);
    CHECK(onset.sample_offset == 192);

    MonitorClickRenderer renderer;
    audio::Buffer<float> audio(1, 408);
    auto prelude = audio.view();
    // Explicit ticks take precedence even over reversed legacy sample bounds.
    const ClickSchedule schedule{.fixed_interval = {kTicksPerQuarter / 40},
                                 .start = window->end,
                                 .end = window->start,
                                 .start_tick = window->start_tick,
                                 .end_tick = window->end_tick};
    REQUIRE(renderer.render(prelude, host_block(23'400, 408), schedule, {}) ==
            ClickRenderStatus::kOk);
    CHECK(prelude.channel(0)[0] == 0.25f);
    auto output = audio.view().slice(0, 257);
    output.clear();
    REQUIRE(renderer.render(output, block, schedule, {}) == ClickRenderStatus::kOk);
    CHECK(output.channel(0)[191] != 0.0f);
    CHECK(std::all_of(output.channel(0).begin() + 192, output.channel(0).end(),
                      [](float sample) { return sample == 0.0f; }));
}

TEST_CASE("playback click refuses unavailable routes and clears the carried voice",
          "[playback][metronome]") {
    for (const auto rate : {44'100u, 48'000u, 96'000u}) {
        const std::array points{TempoPoint{{0}, 120.0}};
        const auto tempo = require_compiled_tempo_map(points, RationalRate{rate, 1});
        for (const auto frames : {1u, 17u, 64u, 257u}) {
            CAPTURE(rate, frames);
            MasterTransport transport;
            REQUIRE(transport.prepare(tempo, {.max_buffer_size = frames,
                                              .initially_playing = true}) == TransportError::None);
            MonitorClickRenderer renderer;
            audio::Buffer<float> audio(2, frames);
            auto output = audio.view();
            const auto first = next_block(transport, frames);
            REQUIRE(renderer.render(output, first, {}, {.output_channel = 1}) ==
                    ClickRenderStatus::kOk);
            CHECK(output.channel(1)[0] == 0.25f);
            for (const auto channel : {2u, 63u}) {
                output.clear();
                output.channel(0)[0] = 0.125f;
                CHECK(renderer.render(output, first, {}, {.output_channel = channel}) ==
                      ClickRenderStatus::kInvalidRoute);
                CHECK(render_click_impulses(output, first, {}, {.output_channel = channel}) ==
                      ClickRenderStatus::kInvalidRoute);
                CHECK(output.channel(0)[0] == 0.125f);
                CHECK(std::all_of(output.channel(1).begin(), output.channel(1).end(),
                                  [](float sample) { return sample == 0.0f; }));
            }
            output.clear();
            REQUIRE(renderer.render(output, next_block(transport, frames), {},
                                    {.output_channel = 1}) == ClickRenderStatus::kOk);
            CHECK(std::all_of(output.channel(1).begin(), output.channel(1).end(),
                              [](float sample) { return sample == 0.0f; }));
        }
    }
}

TEST_CASE("playback authored count-in window is stable across callback partitions",
          "[playback][metronome]") {
    const std::array points{TempoPoint{{0}, 127.0}};
    const auto meter = CompiledMeterMap::compile(MeterMap{});
    REQUIRE(meter);
    for (const auto rate : {44'100u, 48'000u, 96'000u}) {
        const auto tempo = require_compiled_tempo_map(points, RationalRate{rate, 1});
        const auto window =
            count_in_window(meter.value(), tempo, {kTicksPerQuarter + kTicksPerQuarter / 200}, 1);
        REQUIRE(window);
        const auto end = static_cast<std::uint32_t>(window->end.value);
        const auto frames = end + 257;
        const ClickSchedule schedule{.meter_map = &meter.value(),
                                     .start_tick = window->start_tick,
                                     .end_tick = window->end_tick};
        MasterTransport transport;
        REQUIRE(transport.prepare(tempo, {.max_buffer_size = frames, .initially_playing = true}) ==
                TransportError::None);
        MonitorClickRenderer renderer;
        audio::Buffer<float> whole(1, frames);
        auto output = whole.view();
        REQUIRE(renderer.render(output, next_block(transport, frames), schedule, {}) ==
                ClickRenderStatus::kOk);
        REQUIRE(output.channel(0)[end - 1] != 0.0f);
        REQUIRE(std::all_of(output.channel(0).begin() + end, output.channel(0).end(),
                            [](float sample) { return sample == 0.0f; }));
        for (const auto partition : {1u, 17u, 64u, 257u}) {
            CAPTURE(rate, partition);
            REQUIRE(transport.seek({0}) == TransportError::None);
            renderer.reset();
            audio::Buffer<float> split(1, frames);
            for (std::uint32_t offset = 0; offset < frames;) {
                const auto count = std::min(partition, frames - offset);
                auto block = split.view().slice(offset, count);
                REQUIRE(renderer.render(block, next_block(transport, count), schedule, {}) ==
                        ClickRenderStatus::kOk);
                offset += count;
            }
            CHECK(std::equal(whole.channel(0).begin(), whole.channel(0).end(),
                             split.channel(0).begin()));
        }
    }
}

TEST_CASE("playback click refuses coincident beat overload at a tiny sample rate",
          "[playback][metronome]") {
    const std::array points{TempoPoint{{0}, 120.0}};
    const auto tempo = require_compiled_tempo_map(points, RationalRate{1, 1'000'000'000});
    const auto meter = CompiledMeterMap::compile(MeterMap{});
    REQUIRE(meter);
    MasterTransport transport;
    REQUIRE(transport.prepare(tempo, {.max_buffer_size = 1, .initially_playing = true}) ==
            TransportError::None);
    const auto block = next_block(transport, 1);
    const ClickSchedule schedule{.meter_map = &meter.value()};
    std::size_t visits = 0;
    REQUIRE(for_each_scheduled_click(block, schedule, [&](ScheduledClick) noexcept { ++visits; }) ==
            ClickRenderStatus::kOverloaded);
    CHECK(visits == 0);

    audio::Buffer<float> monitor(1, block.frame_count);
    auto view = monitor.view();
    view.channel(0)[0] = 0.125f;
    MonitorClickRenderer renderer;
    CHECK(renderer.render(view, block, schedule, {}) == ClickRenderStatus::kOverloaded);
    CHECK(view.channel(0)[0] == 0.125f);
}

TEST_CASE("playback fixed click grid admits its budget and refuses a denser block atomically",
          "[playback][metronome]") {
    const std::array points{TempoPoint{{0}, 120.0}};
    const auto tempo = require_compiled_tempo_map(points, RationalRate{44'100, 1});
    constexpr auto kAllowedFrames = static_cast<std::uint32_t>(kMaximumScheduledClicksPerBlock);
    constexpr auto kOverloadedFrames = kAllowedFrames + 1;
    // At 120 BPM and 44.1 kHz, 32 ticks span one sample.
    constexpr ClickSchedule kDense{.fixed_interval = {32}};
    const ClickSchedule ordinary;
    MasterTransport transport;
    REQUIRE(transport.prepare(tempo, {.max_buffer_size = kOverloadedFrames,
                                      .initially_playing = true}) == TransportError::None);
    const auto admitted = next_block(transport, kAllowedFrames);
    std::size_t visits = 0;
    REQUIRE(for_each_scheduled_click(admitted, kDense, [&](ScheduledClick) noexcept {
                ++visits;
            }) == ClickRenderStatus::kOk);
    CHECK(visits == kMaximumScheduledClicksPerBlock);

    audio::Buffer<float> monitor(1, kOverloadedFrames);
    auto view = monitor.view();
    auto samples = view.channel(0);
    REQUIRE(transport.seek({0}) == TransportError::None);
    MonitorClickRenderer renderer;
    REQUIRE(renderer.render(view, next_block(transport, 1), ordinary, {}) ==
            ClickRenderStatus::kOk);
    REQUIRE(samples[0] == 0.25f);

    const auto overdense = next_block(transport, kOverloadedFrames);
    std::fill(samples.begin(), samples.end(), 0.125f);
    CHECK(render_click_impulses(view, overdense, kDense, {}) == ClickRenderStatus::kOverloaded);
    CHECK(renderer.render(view, overdense, kDense, {}) == ClickRenderStatus::kOverloaded);
    CHECK(
        std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.125f; }));

    REQUIRE(renderer.render(view, next_block(transport, 1), ordinary, {}) ==
            ClickRenderStatus::kOk);
    CHECK(samples[0] == 0.125f);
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

TEST_CASE("playback count-in ending on a callback boundary clears its tail",
          "[playback][metronome]") {
    const std::array points{TempoPoint{{0}, 120.0}};
    const auto tempo = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    MasterTransport transport;
    REQUIRE(transport.prepare(tempo, {.max_buffer_size = 256, .initially_playing = true}) ==
            TransportError::None);
    MonitorClickRenderer renderer;
    audio::Buffer<float> monitor(1, 256);
    auto output = monitor.view();
    REQUIRE(renderer.render(output, next_block(transport, 256), {.end = SamplePosition{256}}, {}) ==
            ClickRenderStatus::kOk);
    REQUIRE(output.channel(0)[0] != 0.0f);
    output.clear();
    REQUIRE(renderer.render(output, next_block(transport, 256), {}, {}) == ClickRenderStatus::kOk);
    CHECK(std::all_of(output.channel(0).begin(), output.channel(0).end(),
                      [](float sample) { return sample == 0.0f; }));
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
    CHECK_FALSE(settings.has_output_channel(2));
    CHECK(settings.has_output_channel(3));
    store.set_value(Controls::kOutputChannel, 1.0f);
    CHECK(controls->read().has_output_channel(2));
    store.set_value(Controls::kOutputChannel, 63.0f);
    CHECK_FALSE(controls->read().has_output_channel(2));
    CHECK(controls->read().has_output_channel(64));

    state::StateStore conflicting;
    REQUIRE(conflicting.add_parameter({.id = Controls::kCountInBars, .name = "Existing"}));
    CHECK_FALSE(Controls::register_in(conflicting));
    CHECK(conflicting.info(Controls::kEnabled) == nullptr);
}
