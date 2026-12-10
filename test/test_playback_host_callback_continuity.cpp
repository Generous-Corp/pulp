#include "playback_audio_renderer_test_support.hpp"

#include <pulp/playback/capture_engine.hpp>

#include <catch2/generators/catch_generators.hpp>

namespace {

constexpr std::uint32_t kSampleRate = 768'000;

class RoundedCallbackClock final : public TempoSyncSource {
  public:
    TempoSyncError error = TempoSyncError::None;
    TempoSyncCommand last_command{};
    std::uint32_t calls = 0;

    TempoSyncHostTime time(std::int64_t micros) const noexcept {
        return make_host_time(micros);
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
        state = {.tempo_bpm = 120.0,
                 .beat_start = request.output_host_time_micros * 2.0e-6,
                 .beat_end = end * 2.0e-6,
                 .is_playing = true};
        return TempoSyncError::None;
    }
};

enum class Refusal { Missing, Default, Foreign, Backend };

void refuse(MasterTransport& transport, RoundedCallbackClock& source, Refusal refusal,
            std::int64_t micros, TransportSnapshot& snapshot) {
    RoundedCallbackClock foreign;
    TransportError error = TransportError::None;
    switch (refusal) {
    case Refusal::Missing:
        error = transport.begin_block(1, snapshot);
        break;
    case Refusal::Default:
        error = transport.begin_block(1, TempoSyncHostTime{}, snapshot);
        break;
    case Refusal::Foreign:
        // Its numerical value is unrelated to the configured source's clock.
        error = transport.begin_block(1, foreign.time(9'000'000), snapshot);
        break;
    case Refusal::Backend:
        source.error = TempoSyncError::BackendFailure;
        error = transport.begin_block(1, source.time(micros), snapshot);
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

CaptureEngineConfig recording_config() {
    CaptureEngineConfig config;
    config.sample_rate = {kSampleRate, 1};
    config.maximum_block_size = 1;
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
