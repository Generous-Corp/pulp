#include "playback_audio_renderer_test_support.hpp"

#include <pulp/playback/capture_engine.hpp>

#include <catch2/generators/catch_generators.hpp>

#include <limits>

namespace {

constexpr std::uint32_t kSampleRate = timebase::kMaximumCompiledSampleRate;

class RoundedCallbackClock final : public TempoSyncSource {
  public:
    TempoSyncError error = TempoSyncError::None;
    TempoSyncCommand last_command{};
    std::uint32_t calls = 0;
    std::int64_t origin_micros = 0;
    bool playing = true;

    TempoSyncHostTime time(std::int64_t micros) const noexcept {
        return make_host_time(origin_micros + micros);
    }

    TempoSyncError capture_audio_block(const TempoSyncBlockRequest& request,
                                       TempoSyncBlockState& state) noexcept override {
        ++calls;
        last_command = request.command;
        if (error != TempoSyncError::None)
            return error;
        std::int64_t end = 0;
        if (!tempo_sync_block_end_host_time_micros(request, end))
            return TempoSyncError::InvalidRequest;
        const auto elapsed = [this](std::int64_t time) {
            return static_cast<std::uint64_t>(time) - static_cast<std::uint64_t>(origin_micros);
        };
        state = {.tempo_bpm = 120.0,
                 .beat_start = elapsed(request.output_host_time_micros) * 2.0e-6,
                 .beat_end = elapsed(end) * 2.0e-6,
                 .is_playing_at_host_time_micros = origin_micros,
                 .is_playing = playing};
        return TempoSyncError::None;
    }
};

class LateRejectingLoopClock final : public TempoSyncSource {
  public:
    bool recover_at_prior_beat = false;
    std::uint32_t tempo_requests = 0;
    std::uint32_t seek_requests = 0;

    TempoSyncHostTime time(std::int64_t micros) const noexcept {
        return make_host_time(micros);
    }

    TempoSyncError capture_audio_block(const TempoSyncBlockRequest& request,
                                       TempoSyncBlockState& state) noexcept override {
        constexpr std::array starts{0.0, 2.0e-6, 10.0e-6};
        constexpr std::array ends{2.0e-6, 10.0e-6, 12.0e-6};
        const auto step = static_cast<std::size_t>(request.output_host_time_micros);
        if (step >= starts.size())
            return TempoSyncError::InvalidRequest;
        tempo_requests += request.command.request_tempo;
        seek_requests += request.command.request_beat;
        const auto close_recovery = step == 2 && recover_at_prior_beat;
        state = {.tempo_bpm = step == 1 ? 480.0 : 120.0,
                 .beat_start = close_recovery ? 2.0e-6 : starts[step],
                 .beat_end = close_recovery ? 4.0e-6 : ends[step],
                 .is_playing_at_host_time_micros = 0,
                 .is_playing = true};
        return TempoSyncError::None;
    }
};

class PrecisePrefixClock final : public TempoSyncSource {
  public:
    std::uint32_t calls = 0;
    std::int64_t playing_since = 0;

    TempoSyncHostTime time(std::int64_t micros) const noexcept {
        return make_host_time(micros);
    }

    TempoSyncError capture_audio_block(const TempoSyncBlockRequest&,
                                       TempoSyncBlockState& state) noexcept override {
        const auto start = 3.0 + 4.0 * calls++;
        state = {.tempo_bpm = 120.0,
                 .beat_start = start / timebase::kTicksPerQuarter,
                 .beat_end = (start + 4.0) / timebase::kTicksPerQuarter,
                 .is_playing_at_host_time_micros = playing_since,
                 .is_playing = true};
        return TempoSyncError::None;
    }
};

enum class Refusal { None, Missing, Default, Foreign, Backend };

void refuse(MasterTransport& transport, RoundedCallbackClock& source, Refusal refusal,
            std::int64_t micros, TransportSnapshot& snapshot, std::uint32_t frames = 1) {
    RoundedCallbackClock foreign;
    TransportError error = TransportError::None;
    switch (refusal) {
    case Refusal::None:
        return;
    case Refusal::Missing:
        error = transport.begin_block(frames, snapshot);
        break;
    case Refusal::Default:
        error = transport.begin_block(frames, TempoSyncHostTime{}, snapshot);
        break;
    case Refusal::Foreign:
        // Its numerical value is unrelated to the configured source's clock.
        error = transport.begin_block(frames, foreign.time(9'000'000), snapshot);
        break;
    case Refusal::Backend:
        source.error = TempoSyncError::BackendFailure;
        error = transport.begin_block(frames, source.time(micros), snapshot);
        source.error = TempoSyncError::None;
        break;
    }
    REQUIRE(error == (refusal == Refusal::Backend ? TransportError::TempoSyncUnavailable
                                                  : TransportError::TempoSyncHostTimeRequired));
}

std::vector<CaptureEvent> events(CaptureEngine& engine) {
    std::vector<CaptureEvent> result;
    CaptureEvent event;
    while (engine.pop_event(event))
        result.push_back(event);
    return result;
}

CaptureEngineConfig recording_config(std::uint32_t rate = kSampleRate, std::uint32_t frames = 1) {
    CaptureEngineConfig config;
    config.sample_rate = {rate, 1};
    config.maximum_block_size = frames;
    config.maximum_take_frames = 16;
    config.take_slots_per_track = 4;
    config.midi_events_per_take = 16;
    config.tracks = {{.track_id = {10},
                      .take_lane_id = {20},
                      .channel_count = 1,
                      .armed = true,
                      .capture_midi = true}};
    return config;
}

} // namespace

TEST_CASE("capture certainty requires increasing accepted host boundaries",
          "[playback][host-callback-boundary]") {
    const auto refusal =
        GENERATE(Refusal::None, Refusal::Missing, Refusal::Default, Refusal::Foreign);
    const auto origin = GENERATE(std::int64_t{0}, std::numeric_limits<std::int64_t>::min() + 16,
                                 std::numeric_limits<std::int64_t>::max() - 32);
    const auto second_micros = GENERATE(4, 5);
    const auto next_micros = GENERATE(3, 4, 5);
    CAPTURE(static_cast<int>(refusal), origin, second_micros, next_micros);
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{kSampleRate, 1});
    RoundedCallbackClock source;
    source.origin_micros = origin;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    CaptureEngine capture;
    REQUIRE(capture.prepare(recording_config()));
    REQUIRE(capture.enqueue_command(CaptureCommand{}));
    float input = 0.25f;
    const float* channel = &input;
    audio::Buffer<float> monitor(1, 1);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    midi.add(midi::MidiEvent::note_on(0, 60, 100));
    TransportSnapshot block;
    const auto process = [&](std::int64_t micros) {
        TransportError transport_result;
        CaptureProcessResult capture_result;
        std::size_t allocations;
        {
            test::ScopedRtProcessProbe probe;
            transport_result = transport.begin_block(1, source.time(micros), block);
            capture_result = capture.process({&channel, 1, 1}, output, midi, block);
            allocations = probe.allocation_count();
        }
        REQUIRE(transport_result == TransportError::None);
        REQUIRE(capture_result == CaptureProcessResult::Ok);
        REQUIRE(allocations == 0);
    };
    process(3);
    const auto first_tick = block.ranges[0].host_sample_tick_start;
    constexpr auto ticks_per_frame = 2.0 * timebase::kTicksPerQuarter / kSampleRate;
    input = 0.5f;
    process(second_micros);
    const bool ambiguous_second = second_micros == 5;
    CHECK(block.block_index == (ambiguous_second ? 2u : 1u));
    CHECK_THAT(block.ranges[0].host_sample_tick_start,
               WithinAbs(first_tick + ticks_per_frame, 1.0e-9));
    const auto previous = transport.playhead();
    refuse(transport, source, refusal, next_micros, block);
    CHECK(transport.playhead() == previous);
    REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    process(next_micros);
    // 3,4,5 is a quantized continuous clock. 3,5,5 fits the cumulative
    // tolerance but cannot represent three distinct one-frame boundaries.
    const bool complete = second_micros == 4 && next_micros == 5;
    CHECK(block.block_index == (complete ? 2u : 3u + ambiguous_second));
    if (next_micros >= second_micros - 1) {
        CHECK(block.playback_epoch == previous.playback_epoch);
        CHECK_FALSE(block.reset_requested);
    }
    auto observed = events(capture);
    REQUIRE(observed.size() == (ambiguous_second ? 4u : 3u));
    CHECK(observed.front().type == CaptureEventType::Started);
    CHECK(observed.back().type == CaptureEventType::Stopped);
    CHECK(observed[1].type ==
          (complete ? CaptureEventType::TakeCompleted : CaptureEventType::TakeCancelled));
    CHECK(observed[1].frame_count == (ambiguous_second ? 1u : 2u));
    if (ambiguous_second) {
        CHECK(observed[2].type == CaptureEventType::TakeCancelled);
        CHECK(observed[2].frame_count == 1);
    }
    audio::Buffer<float> saved(1, 2);
    CHECK(capture.copy_audio(observed[1].take, saved.view()) == complete);
    std::array<CapturedMidiEvent, 2> notes;
    std::size_t copied = 0;
    CHECK(capture.copy_midi(observed[1].take, notes, copied) == complete);
    if (complete) {
        CHECK_THAT(block.ranges[0].host_sample_tick_start,
                   WithinAbs(first_tick + 2 * ticks_per_frame, 1.0e-9));
        CHECK(saved.channel(0)[0] == 0.25f);
        CHECK(saved.channel(0)[1] == 0.5f);
        REQUIRE(copied == 2);
        CHECK(notes[0].take_frame == 0);
        CHECK(notes[1].take_frame == 1);
    }
    REQUIRE(capture.enqueue_command(CaptureCommand{}));
    input = 0.75f;
    process(16);
    REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    process(17);
    observed = events(capture);
    REQUIRE(observed.size() == 3);
    CHECK(observed[1].type == CaptureEventType::TakeCompleted);
}

TEST_CASE("small callback retries retain capture across supported high rates",
          "[playback][host-callback-rate-bound]") {
    const auto rate = GENERATE(48'000u, 192'000u, 384'000u, kSampleRate);
    const auto frames = GENERATE(1u, 2u, 3u);
    const auto refusal = GENERATE(Refusal::Missing, Refusal::Default, Refusal::Foreign);
    CAPTURE(rate, frames, static_cast<int>(refusal));
    const auto map =
        require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}}, RationalRate{rate, 1});
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = frames, .tempo_sync_source = &source}) ==
            TransportError::None);
    CaptureEngine capture;
    REQUIRE(capture.prepare(recording_config(rate, frames)));
    REQUIRE(capture.enqueue_command(CaptureCommand{}));
    const std::array<float, 3> input{0.25f, 0.5f, 0.75f};
    const float* channel = input.data();
    audio::Buffer<float> monitor(1, frames);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    TransportSnapshot block;
    for (std::uint32_t index = 0; index != 3; ++index) {
        const auto micros = static_cast<std::int64_t>(index * frames * 1'000'000ull / rate);
        if (index == 2) {
            refuse(transport, source, refusal, micros, block, frames);
            REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
        }
        REQUIRE(transport.begin_block(frames, source.time(micros), block) == TransportError::None);
        CHECK(block.block_index == index);
        REQUIRE(capture.process({&channel, 1, frames}, output, midi, block) ==
                CaptureProcessResult::Ok);
    }
    const auto observed = events(capture);
    REQUIRE(observed.size() == 3);
    CHECK(observed[1].type == CaptureEventType::TakeCompleted);
    CHECK(observed[1].frame_count == frames * 2);
}

TEST_CASE("host callback durations respect the signed clock upper bound",
          "[playback][host-callback-clock-bound]") {
    const auto frames = GENERATE(1u, 2u, 3u);
    const auto rate = GENERATE(48'000u, 192'000u, 384'000u, kSampleRate);
    const auto duration = static_cast<std::int64_t>(std::round(frames * 1'000'000.0L / rate));
    TempoSyncBlockRequest request;
    request.frame_count = frames;
    request.sample_rate = rate;
    request.output_host_time_micros = std::numeric_limits<std::int64_t>::max() - duration;
    std::int64_t end = 0;
    REQUIRE(tempo_sync_block_end_host_time_micros(request, end));
    CHECK(end == std::numeric_limits<std::int64_t>::max());
    ++request.output_host_time_micros;
    CHECK_FALSE(tempo_sync_block_end_host_time_micros(request, end));
    request.output_host_time_micros = std::numeric_limits<std::int64_t>::min();
    REQUIRE(tempo_sync_block_end_host_time_micros(request, end));
    CHECK(end == std::numeric_limits<std::int64_t>::min() + duration);
}

TEST_CASE("rounded callback ambiguity cancels capture before Stop and permits recovery",
          "[playback][host-callback-capture]") {
    const auto refusal =
        GENERATE(Refusal::Missing, Refusal::Default, Refusal::Foreign, Refusal::Backend);
    const auto next_micros = GENERATE(3, 4, 5);
    CAPTURE(static_cast<int>(refusal), next_micros);
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{kSampleRate, 1});
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    CaptureEngine capture;
    REQUIRE(capture.prepare(recording_config()));
    REQUIRE(capture.enqueue_command(CaptureCommand{}));
    audio::Buffer<float> input(1, 1), monitor(1, 1);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    midi.add(midi::MidiEvent::note_on(0, 60, 100));
    input.channel(0)[0] = 0.25f;
    TransportSnapshot block;
    const auto process = [&] {
        const float* channel = input.channel(0).data();
        CaptureProcessResult result;
        std::size_t allocations;
        {
            test::ScopedRtProcessProbe probe;
            result = capture.process({&channel, 1, 1}, output, midi, block);
            allocations = probe.allocation_count();
        }
        REQUIRE(result == CaptureProcessResult::Ok);
        REQUIRE(allocations == 0);
    };
    REQUIRE(transport.begin_block(1, source.time(3), block) == TransportError::None);
    process();
    const auto previous = transport.playhead();
    refuse(transport, source, refusal, 4, block);
    CHECK(transport.playhead() == previous);
    REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    REQUIRE(transport.begin_block(1, source.time(next_micros), block) == TransportError::None);
    // A repeated timestamp cannot prove a new callback. 3 -> 4 us proves a
    // retry. 3 -> 5 us can mean either a retry or a gap;
    // accepting transport is still valid, certifying the take is not.
    const bool complete = next_micros == 4 && refusal != Refusal::Backend;
    CHECK(block.block_index == (complete ? 1u : 2u));
    CHECK(block.playback_epoch == previous.playback_epoch);
    CHECK_FALSE(block.reset_requested);
    process();
    auto observed = events(capture);
    REQUIRE(observed.size() == 3);
    CHECK(observed.front().type == CaptureEventType::Started);
    CHECK(observed.back().type == CaptureEventType::Stopped);
    CHECK(observed[1].type ==
          (complete ? CaptureEventType::TakeCompleted : CaptureEventType::TakeCancelled));
    CHECK(observed[1].frame_count == 1);
    audio::Buffer<float> saved(1, 1);
    CHECK(capture.copy_audio(observed[1].take, saved.view()) == complete);
    std::array<CapturedMidiEvent, 1> notes;
    std::size_t copied = 0;
    CHECK(capture.copy_midi(observed[1].take, notes, copied) == complete);
    if (complete) {
        CHECK(saved.channel(0)[0] == 0.25f);
        REQUIRE(copied == 1);
        CHECK(notes[0].take_frame == 0);
    }

    REQUIRE(capture.enqueue_command(CaptureCommand{}));
    REQUIRE(transport.begin_block(1, source.time(16), block) == TransportError::None);
    input.channel(0)[0] = 0.75f;
    process();
    REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    REQUIRE(transport.begin_block(1, source.time(17), block) == TransportError::None);
    process();
    observed = events(capture);
    REQUIRE(observed.size() == 3);
    REQUIRE(observed[1].type == CaptureEventType::TakeCompleted);
    REQUIRE(capture.copy_audio(observed[1].take, saved.view()));
    CHECK(saved.channel(0)[0] == 0.75f);
}

TEST_CASE("host token retries retain queued transport controls exactly once",
          "[playback][host-callback-retry]") {
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{kSampleRate, 1});
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    TransportSnapshot block;
    REQUIRE(transport.begin_block(1, source.time(3), block) == TransportError::None);
    REQUIRE(transport.seek({120}) == TransportError::None);
    REQUIRE(transport.set_playing(false) == TransportError::None);
    REQUIRE(transport.set_tempo_sync_tempo(90.0) == TransportError::None);
    refuse(transport, source, Refusal::Missing, 4, block);
    refuse(transport, source, Refusal::Foreign, 4, block);
    REQUIRE(source.calls == 1);
    REQUIRE(transport.begin_block(1, source.time(5), block) == TransportError::None);
    CHECK(source.last_command.request_beat);
    CHECK(source.last_command.request_playing);
    CHECK_FALSE(source.last_command.playing);
    CHECK(source.last_command.request_tempo);
    CHECK(source.last_command.tempo_bpm == 90.0);
    REQUIRE(transport.begin_block(1, source.time(7), block) == TransportError::None);
    CHECK_FALSE(source.last_command.request_beat);
    CHECK_FALSE(source.last_command.request_playing);
    CHECK_FALSE(source.last_command.request_tempo);
}

TEST_CASE("capture rejects a repeated accepted block identity before Stop",
          "[playback][host-callback-identity]") {
    const bool repeat = GENERATE(false, true);
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{kSampleRate, 1});
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    CaptureEngine capture;
    REQUIRE(capture.prepare(recording_config()));
    REQUIRE(capture.enqueue_command(CaptureCommand{}));
    const float input = 0.5f;
    const float* channel = &input;
    audio::Buffer<float> monitor(1, 1);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    TransportSnapshot block;
    REQUIRE(transport.begin_block(1, source.time(3), block) == TransportError::None);
    REQUIRE(capture.process({&channel, 1, 1}, output, midi, block) == CaptureProcessResult::Ok);
    REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    if (!repeat)
        REQUIRE(transport.begin_block(1, source.time(4), block) == TransportError::None);
    REQUIRE(capture.process({&channel, 1, 1}, output, midi, block) == CaptureProcessResult::Ok);
    const auto observed = events(capture);
    REQUIRE(observed.size() == 3);
    CHECK(observed[1].type ==
          (repeat ? CaptureEventType::TakeCancelled : CaptureEventType::TakeCompleted));
}

TEST_CASE("continuous rounded callbacks preserve capture and deferred loop playback",
          "[playback][host-callback-omission]") {
    constexpr std::uint32_t frames = 16;
    const auto refusal = GENERATE(Refusal::None, Refusal::Foreign);
    const auto map =
        shared_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}}, RationalRate{kSampleRate, 1});
    RoundedCallbackClock source;
    MasterTransport transport;
    TransportSnapshot block;

    SECTION("capture remains continuous") {
        REQUIRE(transport.prepare(*map, {.max_buffer_size = frames,
                                         .tempo_sync_source = &source}) == TransportError::None);
        auto config = recording_config(kSampleRate, frames);
        config.maximum_take_frames = 64;
        CaptureEngine capture;
        REQUIRE(capture.prepare(config));
        REQUIRE(capture.enqueue_command(CaptureCommand{}));
        const std::array<float, frames> input{};
        const float* channel = input.data();
        audio::Buffer<float> monitor(1, frames);
        auto output = monitor.view();
        midi::MidiBuffer midi;
        for (int time : {0, 21}) {
            REQUIRE(transport.begin_block(frames, source.time(time), block) ==
                    TransportError::None);
            REQUIRE(capture.process({&channel, 1, frames}, output, midi, block) ==
                    CaptureProcessResult::Ok);
        }
        REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
        refuse(transport, source, refusal, 42, block, frames);
        REQUIRE(transport.begin_block(frames, source.time(42), block) == TransportError::None);
        CHECK(block.block_index == 2);
        REQUIRE(capture.process({&channel, 1, frames}, output, midi, block) ==
                CaptureProcessResult::Ok);
        const auto observed = events(capture);
        REQUIRE(observed.size() == 3);
        CHECK(observed[1].type == CaptureEventType::TakeCompleted);
        CHECK(observed[1].frame_count == 2 * frames);
    }

    SECTION("loop prefix and absolute phase remain continuous") {
        std::vector<float> ramp(64);
        for (std::size_t i = 0; i < ramp.size(); ++i)
            ramp[i] = 0.25f + static_cast<float>(i) / 256.0f;
        auto clip = take(Clip::create_absolute({100}, {0}, ramp.size(), {kSampleRate, 1},
                                               MediaRef{{3}, {0}, ramp.size()}));
        auto track = take(Track::create({10}, "absolute ramp", {clip}));
        CompiledFixture compiled(
            project_with_tracks({track}, {{3, "ramp", ramp.size(), {kSampleRate, 1}}}), map,
            pool({{3, audio_data({ramp}, kSampleRate)}}));
        const auto program = compiled.store.read();
        REQUIRE(transport.prepare(*map, {.max_buffer_size = frames,
                                         .loop = {true, {0}, {58}},
                                         .tempo_sync_source = &source}) == TransportError::None);
        for (int time : {0, 21})
            REQUIRE(transport.begin_block(frames, source.time(time), block) ==
                    TransportError::None);
        refuse(transport, source, refusal, 42, block, frames);
        REQUIRE(transport.begin_block(frames, source.time(42), block) == TransportError::None);
        CHECK(block.block_index == 2);
        REQUIRE(block.range_count == 1);
        std::uint32_t offset = 0;
        CHECK(host_mapped_output_offset_for_tick(block.ranges[0], {0}, offset));
        CHECK(offset == 0);
        Output output(1, frames);
        REQUIRE(ArrangementAudioRenderer::process(*program, block, output.view()) ==
                AudioRenderStatus::Rendered);
        CHECK_THAT(output.storage[0][0], WithinAbs(ramp[0], 1.0e-6));
    }
}

TEST_CASE("long rounded callback boundaries cannot hide a possible omitted frame",
          "[playback][host-callback-omission]") {
    constexpr std::uint32_t frames = 536'870'911;
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{5'726'623'025'777'778, 8'589'934'592});
    RoundedCallbackClock source;
    source.origin_micros = -1;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = frames, .tempo_sync_source = &source}) ==
            TransportError::None);
    TransportSnapshot block;
    REQUIRE(transport.begin_block(1, source.time(0), block) == TransportError::None);
    REQUIRE(transport.begin_block(frames, source.time(2), block) == TransportError::None);
    REQUIRE(block.block_index == 1);
    REQUIRE(transport.begin_block(1, source.time(805'306'374), block) == TransportError::None);
    CHECK(block.block_index == 3);
}

TEST_CASE("accepted host intervals span both signed clock extremes with wide rational rates",
          "[playback][host-callback-exact]") {
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{maximum, maximum - 1});
    PrecisePrefixClock source;
    source.playing_since = std::numeric_limits<std::int64_t>::min();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    TransportSnapshot block;
    REQUIRE(transport.begin_block(1, source.time(source.playing_since), block) ==
            TransportError::None);
    REQUIRE(block.block_index == 0);
    TransportError error;
    std::size_t allocations = 0;
    {
        test::ScopedRtProcessProbe probe;
        error = transport.begin_block(
            1, source.time(std::numeric_limits<std::int64_t>::max() - 1'000'000), block);
        allocations = probe.allocation_count();
    }
    REQUIRE(error == TransportError::None);
    CHECK(allocations == 0);
    CHECK(block.block_index == 2);
}

TEST_CASE("initially stopped host callbacks establish accepted boundary history",
          "[playback][host-callback-stopped]") {
    const auto refused = GENERATE(false, true);
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{kSampleRate, 1});
    RoundedCallbackClock source;
    source.playing = false;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    TransportSnapshot block;
    if (refused)
        refuse(transport, source, Refusal::Foreign, 3, block);
    REQUIRE(transport.begin_block(1, source.time(3), block) == TransportError::None);
    CHECK(block.block_index == 0);
    REQUIRE(transport.begin_block(1, source.time(4), block) == TransportError::None);
    CHECK(block.block_index == 1);
    REQUIRE(transport.begin_block(1, source.time(4), block) == TransportError::None);
    CHECK(block.block_index == 3);
    transport.reset();
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    REQUIRE(transport.begin_block(1, source.time(4), block) == TransportError::None);
    CHECK(block.block_index == 0);
}

TEST_CASE("fractional rate cumulative boundaries classify a possible omitted frame exactly",
          "[playback][host-callback-exact]") {
    constexpr std::uint32_t frames = 536'870'911;
    const auto omitted = GENERATE(false, true);
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{5'726'623'025'777'778, 8'589'934'592});
    RoundedCallbackClock source;
    source.origin_micros = -1;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = frames, .tempo_sync_source = &source}) ==
            TransportError::None);
    TransportSnapshot block;
    REQUIRE(transport.begin_block(frames, source.time(0), block) == TransportError::None);
    // The omitted-frame duration is 2.06e-10 us inside the rounding window.
    REQUIRE(transport.begin_block(1, source.time(omitted ? 805'306'372 : 805'306'371), block) ==
            TransportError::None);
    CHECK(block.block_index == (omitted ? 2u : 1u));
}

TEST_CASE("fractional rate adjacent proof preserves continuous rounded callbacks",
          "[playback][host-callback-exact]") {
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{5'771'362'303'999'999, 8'589'934'592});
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 128, .tempo_sync_source = &source}) ==
            TransportError::None);
    TransportSnapshot block;
    for (std::uint64_t index = 0; index < 3; ++index) {
        REQUIRE(transport.begin_block(128, source.time(191 * index), block) ==
                TransportError::None);
        // Rate = 671875 - 2^-33 Hz, phase 0.49 us: no callback is missing.
        CHECK(block.block_index == index);
        CHECK_THAT(block.ranges[0].host_sample_tick_start,
                   WithinAbs(index * 128.0 * 2.0 * timebase::kTicksPerQuarter /
                                 map.sample_rate().as_long_double(),
                             1.0e-9));
    }
}

TEST_CASE("stopped host callbacks retain capture continuity before Stop",
          "[playback][host-callback-stopped]") {
    const auto omitted = GENERATE(false, true);
    const auto resumed = GENERATE(false, true);
    CAPTURE(omitted, resumed);
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}}, {48'000, 1});
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 5, .tempo_sync_source = &source}) ==
            TransportError::None);
    auto config = recording_config(48'000, 5);
    CaptureEngine capture;
    REQUIRE(capture.prepare(config));
    REQUIRE(capture.enqueue_command(CaptureCommand{}));
    std::array<float, 5> input{};
    const float* channel = input.data();
    audio::Buffer<float> monitor(1, 5);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    TransportSnapshot block;
    const auto process = [&](std::uint32_t frames, std::int64_t micros, int arrival) {
        for (std::uint32_t frame = 0; frame < frames; ++frame)
            input[frame] = static_cast<float>(100 + arrival + frame);
        midi.clear();
        midi.add(midi::MidiEvent::note_on(0, 60 + arrival, 100));
        REQUIRE(transport.begin_block(frames, source.time(micros), block) == TransportError::None);
        REQUIRE(capture.process({&channel, 1, frames}, output, midi, block) ==
                CaptureProcessResult::Ok);
    };
    process(5, 0, 0);
    source.playing = false;
    process(1, 104, 5);
    CHECK(block.block_index == 1);
    REQUIRE(capture.recording());
    REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    source.playing = resumed;
    // Omit the callback before begin_block: capture sees every accepted snapshot.
    process(2, omitted ? 146 : 125, omitted ? 7 : 6);
    CHECK(block.block_index == (omitted ? 3u : 2u));
    const auto observed = events(capture);
    REQUIRE(observed.size() == 3);
    CHECK(observed[1].type ==
          (omitted ? CaptureEventType::TakeCancelled : CaptureEventType::TakeCompleted));
    CHECK(observed[2].type == CaptureEventType::Stopped);
    CHECK(capture.copy_audio(observed[1].take, output) == !omitted);
    std::array<CapturedMidiEvent, 16> notes;
    std::size_t copied = 0;
    CHECK(capture.copy_midi(observed[1].take, notes, copied) == !omitted);
}

TEST_CASE("definitively early host callbacks cancel overlapping capture input",
          "[playback][host-callback-early]") {
    const auto overlap = GENERATE(false, true);
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}}, {48'000, 1});
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 4, .tempo_sync_source = &source}) ==
            TransportError::None);
    CaptureEngine capture;
    REQUIRE(capture.prepare(recording_config(48'000, 4)));
    REQUIRE(capture.enqueue_command(CaptureCommand{}));
    std::array<float, 4> input{};
    const float* channel = input.data();
    audio::Buffer<float> monitor(1, 4);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    TransportSnapshot block;
    const auto process = [&](std::int64_t micros, int arrival) {
        for (std::size_t frame = 0; frame < input.size(); ++frame)
            input[frame] = static_cast<float>(100 + arrival + frame);
        midi.clear();
        auto note = midi::MidiEvent::note_on(0, 60, 100);
        note.sample_offset = arrival == 0 ? 3 : 0;
        midi.add(note);
        REQUIRE(transport.begin_block(4, source.time(micros), block) == TransportError::None);
        REQUIRE(capture.process({&channel, 1, 4}, output, midi, block) == CaptureProcessResult::Ok);
    };
    process(0, 0);
    const auto epoch = block.playback_epoch;
    process(overlap ? 63 : 83, overlap ? 3 : 4);
    CHECK(block.block_index == (overlap ? 2u : 1u));
    CHECK(block.playback_epoch == epoch);
    CHECK_FALSE(block.reset_requested);
    REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    process(overlap ? 146 : 167, overlap ? 7 : 8);
    const auto observed = events(capture);
    REQUIRE(observed.size() == (overlap ? 4u : 3u));
    CHECK(observed[1].type ==
          (overlap ? CaptureEventType::TakeCancelled : CaptureEventType::TakeCompleted));
    CHECK(observed.back().type == CaptureEventType::Stopped);
    audio::Buffer<float> saved(1, 8);
    CHECK(capture.copy_audio(observed[1].take, saved.view()) == !overlap);
    std::array<CapturedMidiEvent, 16> notes;
    std::size_t copied = 0;
    CHECK(capture.copy_midi(observed[1].take, notes, copied) == !overlap);
    if (!overlap) {
        for (std::size_t frame = 0; frame < 8; ++frame)
            CHECK(saved.channel(0)[frame] == static_cast<float>(100 + frame));
        REQUIRE(copied == 2);
        CHECK(notes[0].take_frame == 3);
        CHECK(notes[1].take_frame == 4);
    }
}

TEST_CASE("an omitted host callback prevents sealing a capture",
          "[playback][host-callback-omission]") {
    const auto rate = GENERATE(48'000u, kSampleRate);
    const auto map =
        require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}}, RationalRate{rate, 1});
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    CaptureEngine capture;
    REQUIRE(capture.prepare(recording_config(rate)));
    REQUIRE(capture.enqueue_command(CaptureCommand{}));
    const float input = 0.25f;
    const float* channel = &input;
    audio::Buffer<float> monitor(1, 1);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    midi.add(midi::MidiEvent::note_on(0, 60, 100));
    TransportSnapshot block;
    REQUIRE(transport.begin_block(1, source.time(rate == kSampleRate ? 3 : 0), block) ==
            TransportError::None);
    const auto epoch = block.playback_epoch;
    REQUIRE(capture.process({&channel, 1, 1}, output, midi, block) == CaptureProcessResult::Ok);

    REQUIRE(capture.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    REQUIRE(transport.begin_block(1, source.time(rate == kSampleRate ? 5 : 42), block) ==
            TransportError::None);
    CHECK(block.block_index == 2);
    CHECK(block.playback_epoch == epoch);
    CHECK_FALSE(block.reset_requested);
    REQUIRE(capture.process({&channel, 1, 1}, output, midi, block) == CaptureProcessResult::Ok);
    const auto observed = events(capture);
    REQUIRE(observed.size() == 3);
    CHECK(observed[1].type == CaptureEventType::TakeCancelled);
    CHECK_FALSE(capture.copy_audio(observed[1].take, output));
}

TEST_CASE("a possible host callback gap drops a deferred loop prefix",
          "[playback][host-callback-omission]") {
    const auto refusal = GENERATE(Refusal::None, Refusal::Backend);
    const auto rate = GENERATE(48'000u, kSampleRate);
    const auto map =
        require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}}, RationalRate{rate, 1});
    const auto wrap = rate == kSampleRate ? 5 : 120;
    const auto first_time = rate == kSampleRate ? 3 : 78;
    const auto lost_time = rate == kSampleRate ? 4 : 99;
    const auto next_time = rate == kSampleRate ? 5 : 120;
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1,
                                    .loop = {true, {0}, {wrap}},
                                    .tempo_sync_source = &source}) == TransportError::None);
    TransportSnapshot block;
    REQUIRE(transport.begin_block(1, source.time(first_time), block) == TransportError::None);
    REQUIRE(block.range_count == 1);
    REQUIRE(block.ranges[0].timeline_tick_end == timebase::TickPosition{wrap});
    const auto epoch = block.playback_epoch;
    const auto monotonic_end = block.ranges[0].monotonic_end;
    refuse(transport, source, refusal, lost_time, block);
    REQUIRE(transport.begin_block(1, source.time(next_time), block) == TransportError::None);
    REQUIRE(block.range_count == 1);
    CHECK(block.block_index == 2);
    CHECK(block.playback_epoch == epoch);
    const auto& range = block.ranges[0];
    CHECK(range.discontinuity);
    CHECK(range.loop_pass_index == 1);
    CHECK(range.monotonic_start == monotonic_end);
    CHECK_THAT(range.host_tick_start, WithinAbs(range.host_sample_tick_start, 1.0e-9));
    CHECK_THAT(range.host_tick_end - range.host_tick_start,
               WithinAbs(2.0 * timebase::kTicksPerQuarter / rate, 1.0));
    std::uint32_t offset = 0;
    CHECK_FALSE(host_mapped_output_offset_for_tick(range, {0}, offset));
    CHECK(host_mapped_output_offset_for_tick(range, {rate == kSampleRate ? 2 : 60}, offset));
}

TEST_CASE("stale and early host clocks discard only the uncertain deferred prefix",
          "[playback][host-callback-prefix]") {
    const auto next_micros = GENERATE(2, 3, 4, 5);
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{kSampleRate, 1});
    PrecisePrefixClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 2,
                                    .loop = {true, {0}, {6}},
                                    .tempo_sync_source = &source}) == TransportError::None);
    TransportSnapshot block;
    REQUIRE(transport.begin_block(2, source.time(3), block) == TransportError::None);
    REQUIRE(block.range_count == 1);
    CHECK(block.ranges[0].host_tick_end == 6.0);
    const auto epoch = block.playback_epoch;
    const auto monotonic_end = block.ranges[0].monotonic_end;
    REQUIRE(transport.begin_block(2, source.time(next_micros), block) == TransportError::None);
    const bool continuous = next_micros == 5;
    CHECK(block.block_index == (continuous ? 1u : 2u));
    CHECK(block.playback_epoch == epoch);
    CHECK_FALSE(block.reset_requested);
    REQUIRE(block.range_count == 1);
    const auto& range = block.ranges[0];
    CHECK(range.discontinuity);
    CHECK(range.loop_pass_index == 1);
    CHECK(range.monotonic_start == monotonic_end);
    CHECK_THAT(range.host_sample_tick_start, WithinAbs(1.0, 1.0e-12));
    CHECK_THAT(range.host_tick_end, WithinAbs(5.0, 1.0e-12));
    CHECK_THAT(range.host_tick_start, WithinAbs(continuous ? 0.0 : 1.0, 1.0e-12));
    std::uint32_t offset = 99;
    CHECK(host_mapped_output_offset_for_tick(range, {0}, offset) == continuous);
    CHECK(host_mapped_output_offset_for_tick(range, {1}, offset));
    CHECK(offset == 0);
}

TEST_CASE("confirmed callback gaps reanchor rendered musical sample phase",
          "[playback][host-callback-sample-phase]") {
    const auto refusal =
        GENERATE(Refusal::Missing, Refusal::Default, Refusal::Foreign, Refusal::Backend);
    CAPTURE(static_cast<int>(refusal));
    constexpr std::size_t source_frames = 1'024;
    std::vector<float> ramp(source_frames);
    for (std::size_t frame = 0; frame < ramp.size(); ++frame)
        ramp[frame] = 0.2f + static_cast<float>(frame) / 2'048.0f;
    // 120 BPM / 768 kHz = 147/80 ticks per frame. The clip starts exactly
    // 320 source frames before tick zero, away from converter edge padding.
    auto clip = musical_media_clip(100, -588, 1'881, 3, source_frames);
    auto track = take(Track::create({10}, "phase ramp", {clip}));
    const auto map =
        shared_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}}, RationalRate{kSampleRate, 1});
    CompiledFixture compiled(
        project_with_tracks({track}, {{3, "ramp", source_frames, {kSampleRate, 1}}}), map,
        pool({{3, audio_data({ramp}, kSampleRate)}}));
    const auto program = compiled.store.read();
    RoundedCallbackClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(*map, {.max_buffer_size = 1, .tempo_sync_source = &source}) ==
            TransportError::None);
    TransportSnapshot block;
    const auto render = [&](const TransportSnapshot& snapshot) {
        Output output(1, 1);
        AudioRenderStatus status;
        std::size_t allocations;
        {
            test::ScopedRtProcessProbe probe;
            status = ArrangementAudioRenderer::process(*program, snapshot, output.view());
            allocations = probe.allocation_count();
        }
        REQUIRE(status == AudioRenderStatus::Rendered);
        REQUIRE(allocations == 0);
        return output.storage[0][0];
    };
    const auto expected = [](double frame) { return 0.2 + (320.0 + frame) / 2'048.0; };
    constexpr std::array times{3, 4, 5, 7, 8, 9, 10};
    for (std::size_t frame = 0; frame < times.size(); ++frame) {
        REQUIRE(transport.begin_block(1, source.time(times[frame]), block) == TransportError::None);
        CHECK(block.block_index == frame);
        // Ordinary rounded contiguous callbacks retain the initial sample anchor.
        CHECK_THAT(render(block), WithinAbs(expected(2.304 + frame), 2.0e-6));
    }
    refuse(transport, source, refusal, 12, block);
    REQUIRE(transport.begin_block(1, source.time(13), block) == TransportError::None);
    REQUIRE(block.block_index == 8);
    // Clock observation 13 us means frame 9.984, independently of transport's
    // previous accumulated frame count. The omitted phase would be frame 9.304.
    CHECK_THAT(render(block), WithinAbs(expected(9.984), 2.0e-6));
    auto omitted = block;
    omitted.ranges[0].host_sample_tick_start = 9.304 * 147.0 / 80.0;
    const auto wrong_sample = render(omitted);
    CHECK_THAT(wrong_sample, WithinAbs(expected(9.304), 2.0e-6));
    CHECK(std::abs(wrong_sample - expected(9.984)) > 1.0e-4);
    for (int frame = 1; frame <= 2; ++frame) {
        REQUIRE(transport.begin_block(1, source.time(frame == 1 ? 14 : 16), block) ==
                TransportError::None);
        CHECK_THAT(render(block), WithinAbs(expected(9.984 + frame), 2.0e-6));
    }
}

TEST_CASE("rejected host projections leave the last accepted clock endpoint",
          "[playback][host-callback-boundary]") {
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{kSampleRate, 1});
    LateRejectingLoopClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1,
                                    .loop = {.enabled = true, .start = {0}, .end = {4}},
                                    .tempo_sync_source = &source}) == TransportError::None);
    TransportSnapshot block;
    REQUIRE(transport.begin_block(1, source.time(0), block) == TransportError::None);
    const auto accepted = transport.playhead();
    REQUIRE(transport.begin_block(1, source.time(1), block) ==
            TransportError::LoopTooShortForMaximumBlock);
    CHECK(transport.playhead() == accepted);

    REQUIRE(transport.begin_block(1, source.time(2), block) == TransportError::None);
    REQUIRE(block.range_count == 1);
    CHECK(block.block_index == 2);
    CHECK(block.playback_epoch != accepted.playback_epoch);
    CHECK(block.reset_requested);
    CHECK(block.ranges[0].discontinuity);
    // 10e-6 beats equals 7.056 ticks, or 3.056 in this four-tick loop.
    CHECK_THAT(block.ranges[0].host_sample_tick_start, WithinAbs(3.056, 1.0e-8));
}

TEST_CASE("late host projection rejection does not resend acknowledged commands",
          "[playback][host-callback-command-ack]") {
    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{kSampleRate, 1});
    LateRejectingLoopClock source;
    source.recover_at_prior_beat = true;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1,
                                    .loop = {true, {0}, {4}},
                                    .tempo_sync_source = &source}) == TransportError::None);
    TransportSnapshot block;
    REQUIRE(transport.begin_block(1, source.time(0), block) == TransportError::None);
    const auto previous = transport.playhead();
    REQUIRE(transport.seek({1}) == TransportError::None);
    REQUIRE(transport.set_tempo_sync_tempo(120.0) == TransportError::None);
    REQUIRE(transport.begin_block(1, source.time(1), block) ==
            TransportError::LoopTooShortForMaximumBlock);
    CHECK(source.tempo_requests == 1);
    CHECK(source.seek_requests == 1);
    CHECK(transport.playhead() == previous);

    REQUIRE(transport.begin_block(1, source.time(2), block) == TransportError::None);
    CHECK(source.tempo_requests == 1);
    CHECK(source.seek_requests == 1);
    CHECK(block.reset_requested);
    CHECK(block.playback_epoch == previous.playback_epoch + 1);
    CHECK(block.block_index == 2);
}

TEST_CASE("capture only seals a wrap at its configured loop bounds",
          "[playback][capture-loop-boundary]") {
    const auto loop_end = GENERATE(99, 100, 200);
    const auto map =
        require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}}, RationalRate{48'000, 1});
    constexpr std::uint32_t frames = 50;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = frames,
                                    .loop = {true, {0}, {2'940}},
                                    .initially_playing = true}) == TransportError::None);
    auto config = recording_config(48'000, frames);
    config.maximum_take_frames = 250;
    CaptureEngine capture;
    REQUIRE(capture.prepare(config));
    REQUIRE(capture.enqueue_command({.session = {.loop_enabled = true, .loop_end = {loop_end}}}));
    audio::Buffer<float> input(1, frames), monitor(1, frames);
    const float* channel = input.channel(0).data();
    auto output = monitor.view();
    midi::MidiBuffer midi;
    TransportSnapshot block;
    for (int index = 0; index < 3; ++index) {
        REQUIRE(transport.begin_block(frames, block) == TransportError::None);
        REQUIRE(capture.process({&channel, 1, frames}, output, midi, block) ==
                CaptureProcessResult::Ok);
    }
    const auto observed = events(capture);
    REQUIRE(observed.size() == 2);
    CHECK(observed[1].type ==
          (loop_end == 100 ? CaptureEventType::TakeCompleted : CaptureEventType::TakeCancelled));
    CHECK(observed[1].frame_count == 100);
}
