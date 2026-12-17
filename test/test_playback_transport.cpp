#include <pulp/format/playback_context_projection.hpp>
#include <pulp/playback/capture_engine.hpp>
#include <pulp/playback/metronome.hpp>
#include <pulp/playback/transport.hpp>

#include "harness/scoped_rt_process_probe.hpp"
#include "timebase_test_helpers.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <span>
#include <thread>
#include <utility>

using namespace pulp;
using namespace pulp::playback;
using namespace pulp::timebase;

namespace {

CompiledTempoMap constant_map() {
    const std::array points{TempoPoint{{0}, 120.0}};
    return require_compiled_tempo_map(points, RationalRate{48'000, 1});
}

MasterTransportConfig config(std::uint32_t maximum = 1024) {
    MasterTransportConfig result;
    result.max_buffer_size = maximum;
    return result;
}

TransportSnapshot block(MasterTransport& transport, std::uint32_t frames) {
    TransportSnapshot snapshot;
    REQUIRE(transport.begin_block(frames, snapshot) == TransportError::None);
    return snapshot;
}

/// Tick anchor for a sample offset. Every scrub fixture places anchors on exact
/// quarter-note boundaries so the tick round-trip is lossless and the expected
/// sample positions stay exact integers.
TickPosition tick_at(const CompiledTempoMap& map, std::int64_t sample) {
    const auto tick = map.samples_to_ticks({sample});
    REQUIRE(map.ticks_to_samples(tick) == SamplePosition{sample});
    return tick;
}

} // namespace

static_assert(std::is_trivially_copyable_v<TransportRange>);
static_assert(std::is_trivially_copyable_v<TransportSnapshot>);

TEST_CASE("master transport starts without inventing a reset or jump") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);

    const auto snapshot = block(transport, 64);
    REQUIRE(snapshot.is_playing);
    REQUIRE_FALSE(snapshot.transport_changed);
    REQUIRE(snapshot.transport_started);
    REQUIRE_FALSE(snapshot.reset_requested);
    REQUIRE_FALSE(snapshot.time_sig_changed);
    REQUIRE(snapshot.range_count == 1);
    REQUIRE_FALSE(snapshot.ranges[0].discontinuity);
    REQUIRE(snapshot.ranges[0].frame_count == 64);
    REQUIRE_FALSE(snapshot.ranges[0].tempo_changed);
    REQUIRE(snapshot.ranges[0].timeline_sample_start == SamplePosition{0});
}

TEST_CASE("stop holds both musical clocks and restart is start-only") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto rolling = block(transport, 64);
    (void)rolling;

    REQUIRE(transport.set_playing(false) == TransportError::None);
    const auto stopped = block(transport, 257);
    REQUIRE_FALSE(stopped.is_playing);
    REQUIRE(stopped.transport_changed);
    REQUIRE(stopped.range_count == 1);
    REQUIRE(stopped.ranges[0].frame_count == 257);
    REQUIRE(stopped.ranges[0].timeline_tick_start == stopped.ranges[0].timeline_tick_end);
    REQUIRE(stopped.ranges[0].monotonic_start == stopped.ranges[0].monotonic_end);

    REQUIRE(transport.set_playing(true) == TransportError::None);
    const auto restarted = block(transport, 1);
    REQUIRE(restarted.transport_started);
    REQUIRE_FALSE(restarted.reset_requested);
    REQUIRE_FALSE(restarted.ranges[0].discontinuity);
    REQUIRE(restarted.ranges[0].timeline_sample_start ==
            stopped.ranges[0].timeline_sample_start);
}

TEST_CASE("seek reanchors timeline while monotonic time remains continuous") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto before_seek = block(transport, 64);

    const TickPosition target{kTicksPerQuarter};
    REQUIRE(transport.seek(target) == TransportError::None);
    const auto snapshot = block(transport, 64);
    REQUIRE(snapshot.reset_requested);
    REQUIRE(snapshot.ranges[0].discontinuity);
    REQUIRE(snapshot.ranges[0].timeline_sample_start == map.ticks_to_samples(target));
    REQUIRE(snapshot.ranges[0].timeline_tick_start == target);
    REQUIRE(snapshot.ranges[0].monotonic_start ==
            before_seek.ranges[0].monotonic_end);

    const auto before_backward_seek = snapshot.ranges[0].monotonic_end;
    REQUIRE(transport.seek({-kTicksPerQuarter}) == TransportError::None);
    const auto backward = block(transport, 64);
    REQUIRE(backward.ranges[0].timeline_tick_start ==
            TickPosition{-kTicksPerQuarter});
    REQUIRE(backward.ranges[0].monotonic_start == before_backward_seek);
    REQUIRE(backward.ranges[0].monotonic_end >= backward.ranges[0].monotonic_start);
}

TEST_CASE("stopped seek holds monotonic time and wrap after seek preserves it") {
    const auto map = constant_map();
    auto setup = config();
    setup.loop = {true, {0}, {kTicksPerQuarter}};
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto rolling = block(transport, 64);

    REQUIRE(transport.set_playing(false) == TransportError::None);
    (void)block(transport, 64);
    REQUIRE(transport.seek({kTicksPerQuarter / 2}) == TransportError::None);
    const auto stopped_seek = block(transport, 64);
    REQUIRE(stopped_seek.ranges[0].monotonic_start ==
            rolling.ranges[0].monotonic_end);
    REQUIRE(stopped_seek.ranges[0].monotonic_end ==
            stopped_seek.ranges[0].monotonic_start);

    REQUIRE(transport.seek(map.samples_to_ticks({23'500})) == TransportError::None);
    REQUIRE(transport.set_playing(true) == TransportError::None);
    const auto wrapped = block(transport, 1024);
    REQUIRE(wrapped.range_count == 2);
    REQUIRE(wrapped.ranges[0].monotonic_start ==
            stopped_seek.ranges[0].monotonic_end);
    REQUIRE(wrapped.ranges[1].monotonic_start == wrapped.ranges[0].monotonic_end);
    REQUIRE(wrapped.ranges[1].monotonic_end >= wrapped.ranges[1].monotonic_start);
}

TEST_CASE("variable blocks equal one continuous block at constant tempo") {
    const auto map = constant_map();
    auto setup = config(2048);
    setup.initially_playing = true;
    MasterTransport partitioned;
    MasterTransport continuous;
    REQUIRE(partitioned.prepare(map, setup) == TransportError::None);
    REQUIRE(continuous.prepare(map, setup) == TransportError::None);

    TransportSnapshot last;
    for (const auto frames : std::array<std::uint32_t, 4>{1, 64, 257, 1024})
        last = block(partitioned, frames);
    const auto one = block(continuous, 1346);
    REQUIRE(last.ranges[0].timeline_tick_end == one.ranges[0].timeline_tick_end);
    REQUIRE(last.ranges[0].monotonic_end == one.ranges[0].monotonic_end);
}

TEST_CASE("variable blocks equal one continuous block across a tempo ramp") {
    const std::array points{
        TempoPoint{{0}, 60.0, TempoCurve::LinearInTicks},
        TempoPoint{{2 * kTicksPerQuarter}, 180.0},
    };
    const auto map = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    auto setup = config(2048);
    setup.initially_playing = true;
    MasterTransport partitioned;
    MasterTransport continuous;
    REQUIRE(partitioned.prepare(map, setup) == TransportError::None);
    REQUIRE(continuous.prepare(map, setup) == TransportError::None);

    TransportSnapshot last;
    for (const auto frames : std::array<std::uint32_t, 4>{1, 64, 257, 1024})
        last = block(partitioned, frames);
    const auto one = block(continuous, 1346);
    REQUIRE(last.ranges[0].timeline_tick_end == one.ranges[0].timeline_tick_end);
    REQUIRE(last.ranges[0].monotonic_end == one.ranges[0].monotonic_end);
}

TEST_CASE("host-mapped document samples follow the compiled tempo map per output frame") {
    TransportRange range;
    range.frame_count = 4;
    range.timeline_tick_start = {0};
    range.timeline_tick_end = {2 * kTicksPerQuarter};
    range.host_beat_mapping = true;

    SECTION("linear tempo ramp") {
        const std::array points{
            TempoPoint{{0}, 60.0, TempoCurve::LinearInTicks},
            TempoPoint{{2 * kTicksPerQuarter}, 180.0},
        };
        const auto map = require_compiled_tempo_map(points, RationalRate{48'000, 1});
        const auto midpoint =
            host_mapped_document_sample_at_output_offset(range, map, 2);
        REQUIRE(midpoint ==
                Catch::Approx(static_cast<double>(
                    map.ticks_to_samples({kTicksPerQuarter}).value)));

        const auto affine_midpoint =
            (static_cast<long double>(map.ticks_to_samples({0}).value) +
             static_cast<long double>(
                 map.ticks_to_samples({2 * kTicksPerQuarter}).value)) /
            2.0L;
        REQUIRE(std::abs(midpoint - affine_midpoint) > 1.0L);
    }

    SECTION("hard tempo-point crossing") {
        const std::array points{
            TempoPoint{{0}, 60.0},
            TempoPoint{{kTicksPerQuarter}, 180.0},
        };
        const auto map = require_compiled_tempo_map(points, RationalRate{48'000, 1});
        const auto midpoint =
            host_mapped_document_sample_at_output_offset(range, map, 2);
        REQUIRE(midpoint ==
                Catch::Approx(static_cast<double>(
                    map.ticks_to_samples({kTicksPerQuarter}).value)));

        const auto affine_midpoint =
            (static_cast<long double>(map.ticks_to_samples({0}).value) +
             static_cast<long double>(
                 map.ticks_to_samples({2 * kTicksPerQuarter}).value)) /
            2.0L;
        REQUIRE(std::abs(midpoint - affine_midpoint) > 1.0L);
    }

    SECTION("fractional tick preserves sub-sample position") {
        const auto map = constant_map();
        range.timeline_tick_end = {3};
        range.frame_count = 2;
        const auto mapped =
            host_mapped_document_sample_at_output_offset(range, map, 1);
        const auto expected = 1.5 * 48'000.0 / (2.0 * kTicksPerQuarter);
        REQUIRE(mapped == Catch::Approx(expected));
    }
}

TEST_CASE("precise host ranges floor fractional onsets at large tick positions") {
    constexpr std::int64_t start = std::int64_t{1} << 52;
    const TransportRange range{
        .frame_count = 64,
        .timeline_tick_start = {start},
        .timeline_tick_end = {start + 256},
        .host_beat_mapping = true,
        .host_tick_start = static_cast<double>(start),
        .host_tick_end = static_cast<double>(start + 256),
        .has_precise_host_ticks = true,
    };
    const auto map = constant_map();
    std::uint32_t offset = 0;
    REQUIRE(host_mapped_output_offset_for_tick(range, {start + 126}, offset));
    CHECK(offset == 31);
    CHECK(click_tick_output_offset(range, map, {start + 126}) == 31);

    REQUIRE(host_mapped_output_offset_for_tick(range, {start + 128}, offset));
    CHECK(offset == 32);
    CHECK(click_tick_output_offset(range, map, {start + 128}) == 32);
    CHECK_FALSE(host_mapped_output_offset_for_tick(range, {start + 256}, offset));
    CHECK(click_tick_output_offset(range, map, {start + 256}) == 64);
}

TEST_CASE("capture omits an interrupted callback when the tempo backend recovers",
          "[playback][transport][capture-backend-failure]") {
    class HostClock final : public TempoSyncSource {
      public:
        TempoSyncHostTime time(std::int64_t micros) const noexcept {
            return make_host_time(micros);
        }

        TempoSyncError capture_audio_block(const TempoSyncBlockRequest& request,
                                           TempoSyncBlockState& state) noexcept override {
            if (fail && request.output_host_time_micros == 21)
                return TempoSyncError::BackendFailure;
            std::int64_t end = 0;
            if (!tempo_sync_block_end_host_time_micros(request, end))
                return TempoSyncError::InvalidRequest;
            state = {.tempo_bpm = 120.0,
                     .beat_start = request.output_host_time_micros / 500'000.0,
                     .beat_end = end / 500'000.0,
                     .is_playing = true};
            return TempoSyncError::None;
        }

        bool fail = false;
    } source;
    const auto map = constant_map();
    source.fail = GENERATE(false, true);
    CAPTURE(source.fail);
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    CaptureEngine capture_engine;
    REQUIRE(capture_engine.prepare({.sample_rate = {48'000, 1},
                                    .maximum_block_size = 1,
                                    .maximum_take_frames = 4,
                                    .take_slots_per_track = 2,
                                    .midi_events_per_take = 4,
                                    .tracks = {{{10}, {20}, 0, 0, 1, true, false, true}}}));
    REQUIRE(capture_engine.enqueue_command({}));
    audio::Buffer<float> input(1, 1), monitor(1, 1);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    TransportSnapshot snapshot;
    constexpr std::array times{std::pair{0, 0}, std::pair{1, 21}, std::pair{2, 42}};
    for (const auto& [frame, micros] : times) {
        const auto result = transport.begin_block(1, source.time(micros), snapshot);
        if (source.fail && frame == 1) {
            REQUIRE(result == TransportError::TempoSyncUnavailable);
            continue;
        }
        REQUIRE(result == TransportError::None);
        CHECK(snapshot.block_index == static_cast<std::uint64_t>(frame));
        CHECK_FALSE(snapshot.reset_requested);
        input.channel(0)[0] = static_cast<float>(frame + 1);
        midi.clear();
        midi.add(midi::MidiEvent::note_on(0, static_cast<std::uint8_t>(60 + frame), 100));
        REQUIRE(capture_engine.process(std::as_const(input).view(), output, midi, snapshot) ==
                CaptureProcessResult::Ok);
    }
    REQUIRE(capture_engine.enqueue_command({.type = CaptureCommandType::Stop}));
    REQUIRE(transport.begin_block(1, source.time(63), snapshot) == TransportError::None);
    REQUIRE(capture_engine.process(std::as_const(input).view(), output, {}, snapshot) ==
            CaptureProcessResult::Ok);

    CaptureEvent event;
    REQUIRE(capture_engine.pop_event(event));
    REQUIRE(event.type == CaptureEventType::Started);
    if (source.fail) {
        REQUIRE(capture_engine.pop_event(event));
        REQUIRE(event.type == CaptureEventType::TakeCancelled);
        CHECK(event.frame_count == 1);
    }
    REQUIRE(capture_engine.pop_event(event));
    REQUIRE(event.type == CaptureEventType::TakeCompleted);
    REQUIRE(event.frame_count == (source.fail ? 1 : 3));
    const auto first = source.fail ? 2u : 0u;
    audio::Buffer<float> recorded(1, event.frame_count);
    REQUIRE(capture_engine.copy_audio(event.take, recorded.view()));
    std::array<CapturedMidiEvent, 3> notes;
    std::size_t copied = 0;
    REQUIRE(capture_engine.copy_midi(event.take, notes, copied));
    REQUIRE(copied == event.frame_count);
    for (std::size_t frame = 0; frame < copied; ++frame) {
        CHECK(recorded.channel(0)[frame] == static_cast<float>(first + frame + 1));
        CHECK(notes[frame].take_frame == frame);
        CHECK(notes[frame].event.data()[1] == 60 + first + frame);
    }
    REQUIRE(capture_engine.pop_event(event));
    CHECK(event.type == CaptureEventType::Stopped);
    CHECK_FALSE(capture_engine.pop_event(event));
}

TEST_CASE("tempo query and transport cross a ramp analytically") {
    const std::array points{
        TempoPoint{{0}, 60.0, TempoCurve::LinearInTicks},
        TempoPoint{{kTicksPerQuarter}, 180.0},
    };
    const auto map = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    REQUIRE(map.tempo_at_tick({0}) == Catch::Approx(60.0));
    REQUIRE(map.tempo_at_tick({kTicksPerQuarter / 2}) == Catch::Approx(120.0));
    REQUIRE(map.tempo_at_tick({kTicksPerQuarter}) == Catch::Approx(180.0));

    auto setup = config(64'000);
    setup.initially_playing = true;
    setup.initial_position = {kTicksPerQuarter / 2 - 1};
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto snapshot = block(transport, 32'000);
    REQUIRE(snapshot.ranges[0].timeline_tick_start.value < kTicksPerQuarter / 2);
    REQUIRE(snapshot.ranges[0].timeline_tick_end.value > kTicksPerQuarter / 2);
    REQUIRE(snapshot.tempo_bpm == Catch::Approx(
        map.tempo_at_tick(snapshot.ranges[0].timeline_tick_start)));
    REQUIRE(snapshot.tempo_bpm == snapshot.ranges[0].tempo_bpm);
}

TEST_CASE("one loop wrap yields exactly two contiguous block ranges") {
    const auto map = constant_map();
    const LoopRegion loop{true, {0}, {kTicksPerQuarter}};
    auto setup = config();
    setup.initially_playing = true;
    setup.loop = loop;
    setup.initial_position = map.samples_to_ticks({23'500});
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);

    const auto snapshot = block(transport, 1024);
    REQUIRE(snapshot.range_count == 2);
    REQUIRE(snapshot.ranges[0].sample_offset == 0);
    REQUIRE(snapshot.ranges[0].frame_count == 500);
    REQUIRE(snapshot.ranges[1].sample_offset == 500);
    REQUIRE(snapshot.ranges[1].frame_count == 524);
    REQUIRE(snapshot.ranges[0].frame_count + snapshot.ranges[1].frame_count == 1024);
    REQUIRE_FALSE(snapshot.ranges[0].discontinuity);
    REQUIRE(snapshot.ranges[1].discontinuity);
    REQUIRE(snapshot.ranges[1].timeline_sample_start == map.ticks_to_samples(loop.start));
    REQUIRE(snapshot.ranges[1].monotonic_start == snapshot.ranges[0].monotonic_end);
}

TEST_CASE("loop split ranges carry their own start tempo") {
    const std::array points{
        TempoPoint{{0}, 60.0},
        TempoPoint{{kTicksPerQuarter}, 180.0},
    };
    const auto map = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    const LoopRegion loop{true, {0}, {2 * kTicksPerQuarter}};
    auto setup = config();
    setup.initially_playing = true;
    setup.loop = loop;
    setup.initial_position = map.samples_to_ticks(
        {map.ticks_to_samples(loop.end).value - 500});
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);

    const auto snapshot = block(transport, 1024);
    REQUIRE(snapshot.range_count == 2);
    REQUIRE(snapshot.ranges[0].tempo_bpm == Catch::Approx(180.0));
    REQUIRE(snapshot.ranges[1].tempo_bpm == Catch::Approx(60.0));
    REQUIRE(snapshot.ranges[1].tempo_changed);
    REQUIRE(snapshot.tempo_bpm == snapshot.ranges[0].tempo_bpm);
    const auto second =
        format::project_process_context(snapshot, snapshot.ranges[1]);
    REQUIRE(second.tempo_bpm == Catch::Approx(60.0));
}

TEST_CASE("negative preroll advances and extreme positions stay total") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    setup.initial_position = {-kTicksPerQuarter};
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto preroll = block(transport, 64);
    REQUIRE(preroll.ranges[0].timeline_sample_start.value < 0);
    REQUIRE(preroll.ranges[0].timeline_tick_end > preroll.ranges[0].timeline_tick_start);

    REQUIRE(transport.seek({std::numeric_limits<std::int64_t>::max()}) ==
            TransportError::None);
    const auto maximum = block(transport, 1024);
    REQUIRE(maximum.ranges[0].timeline_sample_start.value ==
            map.ticks_to_samples({std::numeric_limits<std::int64_t>::max()}).value);
    REQUIRE(maximum.ranges[0].timeline_tick_start.value ==
            std::numeric_limits<std::int64_t>::max());
    REQUIRE(maximum.ranges[0].timeline_tick_end.value ==
            std::numeric_limits<std::int64_t>::max());
}

TEST_CASE("invalid meter loops and frame counts fail without advancing") {
    const auto map = constant_map();
    MasterTransport transport;
    auto bad_meter = config();
    bad_meter.meter = {4, 3};
    REQUIRE(transport.prepare(map, bad_meter) == TransportError::InvalidMeter);

    auto impossible_block = config(std::numeric_limits<std::uint32_t>::max());
    REQUIRE(transport.prepare(map, impossible_block) == TransportError::InvalidFrameCount);

    auto bad_loop = config();
    bad_loop.loop = {true, {0}, {0}};
    REQUIRE(transport.prepare(map, bad_loop) == TransportError::InvalidLoop);

    auto subsample_loop = config();
    subsample_loop.loop = {true, {0}, {1}};
    REQUIRE(transport.prepare(map, subsample_loop) == TransportError::InvalidLoop);

    auto short_loop = config();
    short_loop.loop = {true, {0}, map.samples_to_ticks({1000})};
    REQUIRE(transport.prepare(map, short_loop) ==
            TransportError::LoopTooShortForMaximumBlock);

    auto setup = config();
    setup.initially_playing = true;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    TransportSnapshot untouched;
    REQUIRE(transport.begin_block(0, untouched) == TransportError::InvalidFrameCount);
    REQUIRE(transport.begin_block(1025, untouched) == TransportError::InvalidFrameCount);
    const auto first = block(transport, 1);
    REQUIRE(first.block_index == 0);
    REQUIRE(first.ranges[0].timeline_sample_start == SamplePosition{0});
    REQUIRE(transport.set_loop({true, {0}, map.samples_to_ticks({100})}) ==
            TransportError::LoopTooShortForMaximumBlock);
    REQUIRE(transport.set_meter({7, 3}) == TransportError::InvalidMeter);
}

TEST_CASE("control SeqLock remains coherent under concurrent publication") {
    const auto map = constant_map();
    auto setup = config(64);
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    std::atomic<bool> done{false};
    std::atomic<bool> writer_failed{false};
    std::thread writer([&] {
        for (int i = 0; i < 10'000; ++i) {
            if (transport.set_meter((i & 1) ? MeterSignature{3, 8}
                                             : MeterSignature{7, 16}) !=
                TransportError::None) {
                writer_failed.store(true, std::memory_order_relaxed);
                break;
            }
        }
        done.store(true, std::memory_order_release);
    });

    bool reader_failed = false;
    while (!done.load(std::memory_order_acquire)) {
        const auto snapshot = block(transport, 1);
        const bool initial = snapshot.meter == MeterSignature{4, 4};
        const bool first = snapshot.meter == MeterSignature{3, 8};
        const bool second = snapshot.meter == MeterSignature{7, 16};
        if (!(initial || first || second)) {
            reader_failed = true;
            break;
        }
    }
    writer.join();
    REQUIRE_FALSE(reader_failed);
    REQUIRE_FALSE(writer_failed.load(std::memory_order_relaxed));
}

TEST_CASE("begin_block is declared and probed as lock and allocation free") {
    STATIC_REQUIRE(MasterTransport::begin_block_rt_safety_class ==
                   audio::RtSafetyClass::AudioCallbackSafeAfterPrepare);
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    TransportSnapshot snapshot;
    TransportError error = TransportError::NotPrepared;
    std::size_t allocation_count = 0;
    {
        test::ScopedRtProcessProbe probe;
        error = transport.begin_block(1024, snapshot);
        allocation_count = probe.allocation_count();
    }
    REQUIRE(error == TransportError::None);
    REQUIRE(allocation_count == 0);
}

TEST_CASE("change metadata matches first block and playhead diff semantics") {
    const std::array points{
        TempoPoint{{0}, 60.0},
        TempoPoint{{kTicksPerQuarter}, 180.0},
    };
    const auto map = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);

    const auto first = block(transport, 64);
    REQUIRE(first.transport_started);
    REQUIRE_FALSE(first.transport_changed);
    REQUIRE_FALSE(first.time_sig_changed);
    REQUIRE_FALSE(first.ranges[0].tempo_changed);

    REQUIRE(transport.set_meter({7, 8}) == TransportError::None);
    const auto meter = block(transport, 64);
    REQUIRE(meter.time_sig_changed);
    REQUIRE_FALSE(meter.transport_changed);
    const auto meter_context =
        format::project_process_context(meter, meter.ranges[0]);
    REQUIRE(meter_context.time_sig_changed);

    REQUIRE(transport.set_loop({true, {0}, {2 * kTicksPerQuarter}}) ==
            TransportError::None);
    const auto loop = block(transport, 64);
    REQUIRE(loop.transport_changed);
    REQUIRE_FALSE(loop.transport_started);
    REQUIRE_FALSE(loop.time_sig_changed);
    const auto loop_context =
        format::project_process_context(loop, loop.ranges[0]);
    REQUIRE(loop_context.transport_changed);

    REQUIRE(transport.set_loop({true, {kTicksPerQuarter},
                                      {3 * kTicksPerQuarter}}) ==
            TransportError::None);
    const auto moved_loop = block(transport, 64);
    REQUIRE_FALSE(moved_loop.transport_changed);

    REQUIRE(transport.set_loop({false, {}, {}}) == TransportError::None);
    const auto disabled_loop = block(transport, 64);
    REQUIRE(disabled_loop.transport_changed);

    REQUIRE(transport.set_playing(false) == TransportError::None);
    const auto stopped = block(transport, 64);
    REQUIRE(stopped.transport_changed);
    REQUIRE_FALSE(stopped.transport_started);

    REQUIRE(transport.seek({kTicksPerQuarter}) == TransportError::None);
    const auto new_tempo = block(transport, 64);
    REQUIRE(new_tempo.ranges[0].tempo_changed);
    const auto tempo_context =
        format::project_process_context(new_tempo, new_tempo.ranges[0]);
    REQUIRE(tempo_context.tempo_changed);
}

TEST_CASE("format projection preserves absolute bars across meter changes") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);

    REQUIRE(transport.seek({4 * kTicksPerQuarter}) == TransportError::None);
    (void)block(transport, 1);
    REQUIRE(transport.set_meter({3, 4}) == TransportError::None);
    const auto changed = block(transport, 1);
    REQUIRE(format::project_process_context(changed, changed.ranges[0]).bar == 1);

    REQUIRE(transport.seek({6 * kTicksPerQuarter}) == TransportError::None);
    const auto later = block(transport, 1);
    const auto context = format::project_process_context(later, later.ranges[0]);
    REQUIRE(context.time_sig_numerator == 3);
    REQUIRE(context.bar == 1);

    auto prestart_setup = config();
    prestart_setup.initial_position = {6 * kTicksPerQuarter};
    MasterTransport prestart;
    REQUIRE(prestart.prepare(map, prestart_setup) == TransportError::None);
    REQUIRE(prestart.set_meter({3, 4}) == TransportError::None);
    const auto first = block(prestart, 1);
    REQUIRE(format::project_process_context(first, first.ranges[0]).bar == 2);
}

TEST_CASE("format projection maps common fields and keeps transitions range-local") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    setup.meter = {3, 4};
    setup.loop = {true, {0}, {kTicksPerQuarter}};
    setup.initial_position = map.samples_to_ticks({23'500});
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto snapshot = block(transport, 1024);

    format::PlaybackContextProjectionOptions options;
    options.process_mode = format::ProcessMode::Offline;
    options.render_speed_hint = format::RenderSpeedHint::FasterThanRealtime;
    options.is_bypassed = true;
    options.is_tail_drain = true;
    options.host_time_ns = 42;
    options.frame_rate = format::FrameRate::fps_24;

    const auto first = format::project_process_context(snapshot, snapshot.ranges[0], options);
    REQUIRE(first.sample_rate == Catch::Approx(48'000.0));
    REQUIRE(first.num_samples == 500);
    REQUIRE(first.position_samples == 23'500);
    REQUIRE(first.position_beats == Catch::Approx(
        static_cast<double>(snapshot.ranges[0].timeline_tick_start.value) /
        static_cast<double>(kTicksPerQuarter)));
    REQUIRE(first.tempo_bpm == Catch::Approx(snapshot.ranges[0].tempo_bpm));
    REQUIRE(first.time_sig_numerator == 3);
    REQUIRE(first.time_sig_denominator == 4);
    REQUIRE(first.is_looping);
    REQUIRE(first.loop_start_beats == Catch::Approx(0.0));
    REQUIRE(first.loop_end_beats == Catch::Approx(1.0));
    REQUIRE(first.transport_started);
    REQUIRE_FALSE(first.transport_changed);
    REQUIRE_FALSE(first.tempo_changed);
    REQUIRE_FALSE(first.time_sig_changed);
    REQUIRE_FALSE(first.reset_requested);
    REQUIRE_FALSE(first.transport_jump);
    REQUIRE(first.is_offline());
    REQUIRE(first.render_speed_hint == format::RenderSpeedHint::FasterThanRealtime);
    REQUIRE_FALSE(first.is_recording);
    REQUIRE(first.is_bypassed);
    REQUIRE(first.is_tail_drain);
    REQUIRE(first.host_time_ns == 42);
    REQUIRE(first.frame_rate == format::FrameRate::fps_24);
    REQUIRE(first.has_transport(format::TransportField::HostTime));
    REQUIRE(first.has_transport(format::TransportField::FrameRate));

    const auto second = format::project_process_context(snapshot, snapshot.ranges[1]);
    REQUIRE(second.transport_jump);
    REQUIRE(second.tempo_changed == snapshot.ranges[1].tempo_changed);
    REQUIRE_FALSE(second.transport_changed);
    REQUIRE_FALSE(second.transport_started);
    REQUIRE_FALSE(second.time_sig_changed);
    REQUIRE(second.host_time_ns == 0);
    REQUIRE(second.frame_rate == format::FrameRate::unknown);
    REQUIRE_FALSE(second.has_transport(format::TransportField::HostTime));
    REQUIRE_FALSE(second.has_transport(format::TransportField::FrameRate));
}

TEST_CASE("seek projection is a jump and a start never implies reset") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto started = block(transport, 1);
    const auto started_context =
        format::project_process_context(started, started.ranges[0]);
    REQUIRE(started_context.transport_started);
    REQUIRE_FALSE(started_context.reset_requested);
    REQUIRE_FALSE(started_context.transport_jump);

    REQUIRE(transport.seek({kTicksPerQuarter}) == TransportError::None);
    const auto seeked = block(transport, 1);
    const auto seek_context =
        format::project_process_context(seeked, seeked.ranges[0]);
    REQUIRE(seek_context.transport_jump);
    REQUIRE(seek_context.reset_requested);
}

TEST_CASE("projection preserves unavailable-field sentinels when looping is disabled") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);

    const auto snapshot = block(transport, 64);
    const auto context =
        format::project_process_context(snapshot, snapshot.ranges[0]);
    REQUIRE_FALSE(context.is_looping);
    REQUIRE(context.loop_start_beats == 0.0);
    REQUIRE(context.loop_end_beats == 0.0);
    REQUIRE(context.host_time_ns == 0);
    REQUIRE(context.frame_rate == format::FrameRate::unknown);

    auto oversized_range = snapshot.ranges[0];
    oversized_range.frame_count = std::numeric_limits<std::uint32_t>::max();
    const auto clamped = format::project_process_context(snapshot, oversized_range);
    REQUIRE(clamped.num_samples == std::numeric_limits<int>::max());
}

TEST_CASE("projection clamps extreme bar indices before integer conversion") {
    TransportSnapshot snapshot;
    snapshot.sample_rate = {48'000, 1};
    snapshot.meter = {1, 1 << 30};
    snapshot.range_count = 1;

    snapshot.ranges[0].bar_start =
        {std::numeric_limits<std::int64_t>::max()};
    const auto positive =
        format::project_process_context(snapshot, snapshot.ranges[0]);
    REQUIRE(positive.bar == std::numeric_limits<std::int64_t>::max());

    snapshot.ranges[0].bar_start =
        {std::numeric_limits<std::int64_t>::min()};
    const auto negative =
        format::project_process_context(snapshot, snapshot.ranges[0]);
    REQUIRE(negative.bar == std::numeric_limits<std::int64_t>::min());
}

TEST_CASE("scrub renders repeated windows that restart on the dragged anchor") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(256)) == TransportError::None);
    const auto anchor = tick_at(map, 48'000);
    const auto anchor_sample = map.ticks_to_samples(anchor);

    REQUIRE(transport.begin_scrub(1'024, anchor) == TransportError::None);

    // The window is four blocks long, so the first four blocks walk forward from
    // the anchor and the fifth starts the next window back at the anchor.
    for (int window = 0; window < 3; ++window) {
        for (std::int64_t step = 0; step < 4; ++step) {
            const auto snapshot = block(transport, 256);
            REQUIRE(valid_transport_ranges(snapshot));
            REQUIRE(snapshot.scrubbing);
            REQUIRE(snapshot.is_playing); // audio advances even though play is off
            REQUIRE(snapshot.range_count == 1);
            REQUIRE(snapshot.ranges[0].timeline_sample_start ==
                    SamplePosition{anchor_sample.value + step * 256});
            REQUIRE(snapshot.ranges[0].discontinuity == (step == 0));
            // Only entering scrub is a hard reposition; the window restarts in
            // between must not ask consumers to reset state every grain.
            REQUIRE(snapshot.reset_requested == (window == 0 && step == 0));
        }
    }
}

TEST_CASE("a scrub window restart splits a block exactly like a loop wrap") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(300)) == TransportError::None);
    const auto anchor = tick_at(map, 24'000);
    const auto anchor_sample = map.ticks_to_samples(anchor);
    REQUIRE(transport.begin_scrub(1'024, anchor) == TransportError::None);

    for (int step = 0; step < 3; ++step)
        REQUIRE(block(transport, 300).range_count == 1);

    const auto split = block(transport, 300);
    REQUIRE(valid_transport_ranges(split));
    REQUIRE(split.range_count == 2);
    REQUIRE(split.ranges[0].frame_count == 124); // 1024 - 3 * 300
    REQUIRE(split.ranges[0].timeline_sample_start ==
            SamplePosition{anchor_sample.value + 900});
    REQUIRE_FALSE(split.ranges[0].discontinuity);
    REQUIRE(split.ranges[1].frame_count == 176);
    REQUIRE(split.ranges[1].sample_offset == 124);
    REQUIRE(split.ranges[1].discontinuity);
    REQUIRE(split.ranges[1].timeline_sample_start == anchor_sample);
}

TEST_CASE("a scrub window shorter than a block still yields at most two ranges") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(512)) == TransportError::None);
    // begin_scrub rejects a sub-block window, so the only way to reach the
    // clamp is a maximum-length block against the smallest legal window.
    REQUIRE(transport.begin_scrub(256, tick_at(map, 0)) ==
            TransportError::ScrubWindowTooShortForMaximumBlock);
    REQUIRE(transport.begin_scrub(512, tick_at(map, 24'000)) == TransportError::None);
    for (int step = 0; step < 4; ++step) {
        const auto snapshot = block(transport, 512);
        REQUIRE(valid_transport_ranges(snapshot));
        REQUIRE(snapshot.range_count == 1);
    }
}

TEST_CASE("the scrub anchor is latched to window boundaries") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(256)) == TransportError::None);
    const auto first = tick_at(map, 24'000);
    const auto second = tick_at(map, 96'000);
    const auto first_sample = map.ticks_to_samples(first);
    const auto second_sample = map.ticks_to_samples(second);
    REQUIRE(transport.begin_scrub(1'024, first) == TransportError::None);
    REQUIRE(block(transport, 256).ranges[0].timeline_sample_start == first_sample);

    // A drag posts positions far faster than a window elapses. The window in
    // flight keeps playing so the grain rate stays the window length instead of
    // the UI event rate; the new anchor only takes effect at the next boundary.
    REQUIRE(transport.scrub_to(second) == TransportError::None);
    for (std::int64_t step = 1; step < 4; ++step) {
        const auto held = block(transport, 256);
        REQUIRE(held.ranges[0].timeline_sample_start ==
                SamplePosition{first_sample.value + step * 256});
        REQUIRE_FALSE(held.ranges[0].discontinuity);
    }

    const auto restarted = block(transport, 256);
    REQUIRE(restarted.ranges[0].discontinuity);
    REQUIRE(restarted.ranges[0].timeline_sample_start == second_sample);
}

TEST_CASE("starting a fresh drag abandons the window in flight") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(256)) == TransportError::None);
    const auto first = tick_at(map, 24'000);
    const auto second = tick_at(map, 96'000);
    REQUIRE(transport.begin_scrub(1'024, first) == TransportError::None);
    REQUIRE(block(transport, 256).ranges[0].timeline_sample_start ==
            map.ticks_to_samples(first));

    // A new drag may carry a different window length, so honouring it only once
    // the previous window drained would be surprising. Unlike scrub_to(), it
    // takes effect on the next block.
    REQUIRE(transport.begin_scrub(512, second) == TransportError::None);
    const auto fresh = block(transport, 256);
    REQUIRE(fresh.ranges[0].discontinuity);
    REQUIRE(fresh.ranges[0].timeline_sample_start == map.ticks_to_samples(second));

    // ...and the new window length is the one now in force.
    REQUIRE_FALSE(block(transport, 256).ranges[0].discontinuity);
    REQUIRE(block(transport, 256).ranges[0].discontinuity);
}

TEST_CASE("scrub keeps the monotonic beat moving forward across window restarts") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(256)) == TransportError::None);
    REQUIRE(transport.begin_scrub(1'024, tick_at(map, 96'000)) == TransportError::None);

    MonotonicBeat previous{};
    bool have_previous = false;
    std::uint32_t restarts = 0;
    for (int step = 0; step < 40; ++step) {
        // Drag backwards down the timeline: every restart rewinds the playhead,
        // which is exactly the case where a naive implementation would let the
        // monotonic clock rewind with it.
        REQUIRE(transport.scrub_to(tick_at(map, 96'000 - step * 2'400)) ==
                TransportError::None);
        const auto snapshot = block(transport, 256);
        for (std::uint8_t index = 0; index < snapshot.range_count; ++index) {
            const auto& range = snapshot.ranges[index];
            if (range.discontinuity)
                ++restarts;
            if (have_previous)
                REQUIRE_FALSE(range.monotonic_start < previous);
            REQUIRE_FALSE(range.monotonic_end < range.monotonic_start);
            previous = range.monotonic_end;
            have_previous = true;
        }
    }
    REQUIRE(restarts > 1); // the run genuinely rewound the playhead repeatedly
    REQUIRE(previous > MonotonicBeat{});
}

TEST_CASE("scrub suspends loop wrapping and release restores it") {
    const auto map = constant_map();
    auto setup = config(256);
    setup.initially_playing = true;
    setup.loop = {true, tick_at(map, 0), tick_at(map, 48'000)};
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    REQUIRE(block(transport, 256).ranges[0].timeline_sample_start == SamplePosition{0});

    // Dragging past the loop end must stay reachable: a drag is a direct
    // statement of position, so the transport may not pull the window back.
    const auto outside = tick_at(map, 96'000);
    const auto outside_sample = map.ticks_to_samples(outside);
    REQUIRE(transport.begin_scrub(1'024, outside) == TransportError::None);
    for (std::int64_t step = 0; step < 8; ++step) {
        const auto snapshot = block(transport, 256);
        REQUIRE(valid_transport_ranges(snapshot));
        REQUIRE(snapshot.loop.enabled); // still reported so a UI keeps drawing it
        REQUIRE(snapshot.range_count == 1);
        REQUIRE(snapshot.ranges[0].timeline_sample_start ==
                SamplePosition{outside_sample.value + (step % 4) * 256});
    }

    // Releasing the drag parks on the anchor and hands the playhead back to the
    // looping transport, which wraps it on the very next block.
    REQUIRE(transport.end_scrub() == TransportError::None);
    const auto released = block(transport, 256);
    REQUIRE_FALSE(released.scrubbing);
    REQUIRE(released.reset_requested);
    REQUIRE(released.ranges[0].discontinuity);
    REQUIRE(released.ranges[0].timeline_sample_start == SamplePosition{0});
}

TEST_CASE("leaving scrub parks the playhead on the released anchor") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(256)) == TransportError::None);
    REQUIRE(transport.begin_scrub(1'024, tick_at(map, 24'000)) == TransportError::None);
    (void)block(transport, 256);
    (void)block(transport, 256);

    const auto released_at = tick_at(map, 72'000);
    REQUIRE(transport.scrub_to(released_at) == TransportError::None);
    REQUIRE(transport.end_scrub() == TransportError::None);

    const auto parked = block(transport, 256);
    REQUIRE_FALSE(parked.scrubbing);
    REQUIRE_FALSE(parked.is_playing); // the musical transport was never rolling
    REQUIRE(parked.reset_requested);
    REQUIRE(parked.ranges[0].discontinuity);
    REQUIRE(parked.ranges[0].timeline_sample_start == map.ticks_to_samples(released_at));
    // A stopped transport holds the parked position instead of drifting.
    const auto held = block(transport, 256);
    REQUIRE(held.ranges[0].timeline_sample_start == map.ticks_to_samples(released_at));
    REQUIRE_FALSE(held.ranges[0].discontinuity);
}

TEST_CASE("a seek during scrub outranks the window in flight") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(256)) == TransportError::None);
    REQUIRE(transport.begin_scrub(1'024, tick_at(map, 24'000)) == TransportError::None);
    (void)block(transport, 256);

    const auto target = tick_at(map, 120'000);
    const auto target_sample = map.ticks_to_samples(target);
    REQUIRE(transport.seek(target) == TransportError::None);
    const auto seeked = block(transport, 256);
    REQUIRE(seeked.reset_requested);
    REQUIRE(seeked.ranges[0].discontinuity);
    REQUIRE(seeked.ranges[0].timeline_sample_start == target_sample);

    // The seek also re-anchored the drag, so the next window starts there too.
    for (int step = 0; step < 3; ++step)
        (void)block(transport, 256);
    const auto restarted = block(transport, 256);
    REQUIRE(restarted.ranges[0].discontinuity);
    REQUIRE(restarted.ranges[0].timeline_sample_start == target_sample);
}

TEST_CASE("scrub control calls validate window and mode before publishing") {
    MasterTransport unprepared;
    REQUIRE(unprepared.begin_scrub(1'024, {}) == TransportError::NotPrepared);
    REQUIRE(unprepared.scrub_to({}) == TransportError::NotPrepared);
    REQUIRE(unprepared.end_scrub() == TransportError::NotPrepared);

    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(1'024)) == TransportError::None);
    REQUIRE(transport.scrub_to({}) == TransportError::NotScrubbing);
    REQUIRE(transport.begin_scrub(0, {}) == TransportError::InvalidScrubWindow);
    REQUIRE(transport.begin_scrub(1'023, {}) ==
            TransportError::ScrubWindowTooShortForMaximumBlock);
    // A rejected request must not have entered scrub mode.
    REQUIRE(transport.scrub_to({}) == TransportError::NotScrubbing);
    REQUIRE_FALSE(block(transport, 1'024).scrubbing);

    REQUIRE(transport.begin_scrub(1'024, {}) == TransportError::None);
    REQUIRE(transport.scrub_to({}) == TransportError::None);
    REQUIRE(block(transport, 1'024).scrubbing);
    REQUIRE(transport.end_scrub() == TransportError::None);
    REQUIRE(transport.scrub_to({}) == TransportError::NotScrubbing);
}

TEST_CASE("scrub blocks stay allocation free including the restarting block") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config(300)) == TransportError::None);
    REQUIRE(transport.begin_scrub(1'024, tick_at(map, 24'000)) == TransportError::None);
    for (int step = 0; step < 3; ++step)
        REQUIRE(block(transport, 300).range_count == 1);

    TransportSnapshot snapshot;
    auto error = TransportError::NotPrepared;
    std::size_t allocation_count = 1;
    {
        test::ScopedRtProcessProbe probe;
        error = transport.begin_block(300, snapshot);
        allocation_count = probe.allocation_count();
    }
    REQUIRE(error == TransportError::None);
    REQUIRE(snapshot.range_count == 2); // the probed block really did restart
    REQUIRE(allocation_count == 0);
}

TEST_CASE("transport publishes a playhead a non-audio reader can consume") {
    // A step map whose tempo at the starting position is neither the map's
    // first tempo nor TransportPlayhead's default, so a reading that reported
    // either would be visible rather than coincidentally right.
    const std::array points{
        TempoPoint{{0}, 60.0},
        TempoPoint{{kTicksPerQuarter}, 180.0},
    };
    const auto map = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    auto setup = config();
    setup.initially_playing = true;
    setup.initial_position = {2 * kTicksPerQuarter};
    setup.loop = {true, {0}, {4 * kTicksPerQuarter}};
    MasterTransport transport;
    REQUIRE(transport.playhead() == TransportPlayhead{});

    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto prepared = transport.playhead();
    // prepare() states where the transport starts instead of leaving a reading
    // from a program that is gone — or a cleared one — readable until the first
    // block lands.
    REQUIRE(prepared.sequence != 0);
    REQUIRE(prepared.position == setup.initial_position);
    REQUIRE(prepared.loop == setup.loop);
    REQUIRE(prepared.tempo_bpm == 180.0);
    REQUIRE(prepared.is_playing);
    REQUIRE_FALSE(prepared.scrubbing);

    const auto first = block(transport, 512);
    const auto after_first = transport.playhead();
    REQUIRE(after_first.sequence == prepared.sequence + 1);
    REQUIRE(after_first.playback_epoch == first.playback_epoch);
    REQUIRE(after_first.loop == first.loop);
    REQUIRE(after_first.tempo_bpm == first.tempo_bpm);
    REQUIRE(after_first.is_playing);
    REQUIRE_FALSE(after_first.scrubbing);

    // The reading names the block's first frame, which has not left the device
    // yet. Publishing the end would put every reading a buffer into the future.
    REQUIRE(after_first.position == setup.initial_position);
    REQUIRE(after_first.position == first.ranges[0].timeline_tick_start);
    REQUIRE(first.ranges[0].timeline_tick_end != first.ranges[0].timeline_tick_start);
    REQUIRE(after_first.position != first.ranges[0].timeline_tick_end);

    const auto second = block(transport, 512);
    REQUIRE(transport.playhead().position == second.ranges[0].timeline_tick_start);
    REQUIRE(transport.playhead().sequence == after_first.sequence + 1);
}

TEST_CASE("a stopped transport publishes the position a seek parked it on") {
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, config()) == TransportError::None);
    const TickPosition target{3 * kTicksPerQuarter};
    REQUIRE(transport.seek(target) == TransportError::None);

    // A seek reaches the audio thread through desired_, so it becomes readable
    // on the block that applies it — not on the control call that posted it.
    REQUIRE(transport.playhead().position == TickPosition{});
    block(transport, 256);
    const auto parked = transport.playhead();
    REQUIRE(parked.position == target);
    REQUIRE_FALSE(parked.is_playing);
    REQUIRE_FALSE(parked.scrubbing);

    REQUIRE(transport.begin_scrub(1'024, target) == TransportError::None);
    block(transport, 256);
    const auto scrubbing = transport.playhead();
    REQUIRE(scrubbing.scrubbing);
    // is_playing is true while scrubbing: a reader asking only whether the
    // playhead moves needs no scrub branch.
    REQUIRE(scrubbing.is_playing);
}

TEST_CASE("the published playhead is the newest reading, never a backlog") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto prepared = transport.playhead();

    constexpr int kBlocks = 64;
    TransportSnapshot last;
    for (int i = 0; i < kBlocks; ++i)
        last = block(transport, 256);

    const auto reading = transport.playhead();
    REQUIRE(reading.sequence == prepared.sequence + kBlocks);
    REQUIRE(reading.position == last.ranges[0].timeline_tick_start);
    // A reader that skipped every intermediate block still lands on the latest
    // position rather than replaying the first one it missed.
    REQUIRE(reading.position != TickPosition{});
}

TEST_CASE("publishing the playhead is lock and allocation free") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    const auto before = transport.playhead().sequence;

    TransportSnapshot snapshot;
    auto error = TransportError::NotPrepared;
    std::size_t allocation_count = 1;
    {
        test::ScopedRtProcessProbe probe;
        error = transport.begin_block(512, snapshot);
        allocation_count = probe.allocation_count();
    }
    REQUIRE(error == TransportError::None);
    REQUIRE(allocation_count == 0);
    // The probed block really did publish, so the probe covered the publish and
    // not merely the block around it.
    REQUIRE(transport.playhead().sequence == before + 1);
}

TEST_CASE("concurrent playhead readings are never internally inconsistent") {
    // A step tempo map makes tempo a function of position, so a reading whose
    // fields were assembled from two different publishes is detectable: no
    // legal reading pairs a position before the step with the tempo after it.
    const std::array points{
        TempoPoint{{0}, 60.0},
        TempoPoint{{kTicksPerQuarter}, 180.0},
    };
    const auto map = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    auto setup = config(64);
    setup.initially_playing = true;
    setup.loop = {true, {0}, {2 * kTicksPerQuarter}};
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);

    const auto consistent = [&setup](const TransportPlayhead& reading) {
        if (reading.position < TickPosition{} ||
            !(reading.position < TickPosition{2 * kTicksPerQuarter}))
            return false;
        const double expected = reading.position < TickPosition{kTicksPerQuarter} ? 60.0 : 180.0;
        if (reading.tempo_bpm != expected)
            return false;
        if (reading.loop != setup.loop)
            return false;
        return reading.is_playing && !reading.scrubbing;
    };

    // Prove the invariant holds of a reading built by a single thread before
    // trusting it to detect a torn one.
    for (int i = 0; i < 64; ++i) {
        block(transport, 64);
        REQUIRE(consistent(transport.playhead()));
    }

    std::atomic<bool> done{false};
    std::atomic<bool> writer_failed{false};
    std::thread writer([&] {
        TransportSnapshot snapshot;
        for (int i = 0; i < 200'000; ++i) {
            if (transport.begin_block(64, snapshot) != TransportError::None) {
                writer_failed.store(true, std::memory_order_relaxed);
                break;
            }
        }
        done.store(true, std::memory_order_release);
    });

    bool torn = false;
    bool went_backwards = false;
    bool advanced = false;
    std::uint64_t previous = transport.playhead().sequence;
    while (!done.load(std::memory_order_acquire)) {
        const auto reading = transport.playhead();
        if (!consistent(reading)) {
            torn = true;
            break;
        }
        if (reading.sequence < previous) {
            went_backwards = true;
            break;
        }
        if (reading.sequence > previous)
            advanced = true;
        previous = reading.sequence;
    }
    writer.join();
    REQUIRE_FALSE(torn);
    REQUIRE_FALSE(went_backwards);
    REQUIRE_FALSE(writer_failed.load(std::memory_order_relaxed));
    // Without this the run above would pass on a reader that never observed a
    // single publish.
    REQUIRE(advanced);
}

TEST_CASE("a retired playhead never lets a new reading impersonate an old one") {
    const auto map = constant_map();
    auto setup = config();
    setup.initially_playing = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    // Two blocks: the first one STARTS at tick zero, and a reading names the
    // start, so only the second moves the published position off the origin.
    block(transport, 256);
    block(transport, 256);
    const auto live = transport.playhead();
    REQUIRE(live.position != TickPosition{});

    transport.reset();
    const auto retired = transport.playhead();
    // The previous lifecycle's position stops being readable at reset() rather
    // than surviving until some later block replaces it.
    REQUIRE(retired.position == TickPosition{});
    REQUIRE_FALSE(retired.is_playing);
    REQUIRE(retired.sequence > live.sequence);

    // The counter is the only field reset() leaves alone. A restarted counter
    // would make the next reading look like one a reader already acted on.
    REQUIRE(transport.prepare(map, setup) == TransportError::None);
    REQUIRE(transport.playhead().sequence > retired.sequence);
    block(transport, 256);
    REQUIRE(transport.playhead().sequence > retired.sequence + 1);
    REQUIRE(transport.playhead().playback_epoch != live.playback_epoch);
}
