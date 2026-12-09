#include "support/timeline_graph_binding_test_support.hpp"

#include <pulp/host/timeline_monitor_session.hpp>
#include <pulp/host/timeline_offline_graph.hpp>
#include <pulp/host/timeline_offline_renderer.hpp>
#include <pulp/playback/note_renderer.hpp>

#include <catch2/generators/catch_generators.hpp>

#include <cmath>

namespace {

class HostClock final : public TempoSyncSource {
  public:
    TempoSyncHostTime time(std::int64_t frame) noexcept {
        first_frame = frame;
        return make_host_time(1'000'000 + std::llround(frame * 1'000'000.0 / 48'000.0));
    }
    TempoSyncError capture_audio_block(const TempoSyncBlockRequest& request,
                                       TempoSyncBlockState& state) noexcept override {
        if (fail)
            return TempoSyncError::BackendFailure;
        if (request.command.request_beat) {
            anchor_beat = request.command.beat;
            anchor_frame = first_frame;
            anchor_micros = request.output_host_time_micros;
        }
        if (request.command.request_playing)
            playing = request.command.playing;
        state.tempo_bpm = 120.0;
        state.is_playing = playing;
        if (rounded_clock) {
            std::int64_t end_micros = 0;
            if (!tempo_sync_block_end_host_time_micros(request, end_micros))
                return TempoSyncError::InvalidRequest;
            state.beat_start =
                anchor_beat + (request.output_host_time_micros - anchor_micros) / 500'000.0;
            state.beat_end = anchor_beat + (end_micros - anchor_micros) / 500'000.0;
        } else {
            const auto elapsed_frames = first_frame - anchor_frame;
            state.beat_start = anchor_beat + elapsed_frames / 24'000.0;
            state.beat_end = anchor_beat + (elapsed_frames + request.frame_count) / 24'000.0;
        }
        return TempoSyncError::None;
    }
    bool rounded_clock = false;
    bool fail = false;

  private:
    std::int64_t first_frame = 0;
    std::int64_t anchor_frame = 0;
    std::int64_t anchor_micros = 0;
    double anchor_beat = 0.0;
    bool playing = false;
};

struct MonitorSessionFixture {
    std::shared_ptr<const CompiledTempoMap> tempo;
    ProgramHarness programs;
    SignalGraph graph;
    TimelineGraphPlaybackBinding binding{graph, programs.store};
    std::vector<TimelineTrackGraphRoute> routes;
    std::unique_ptr<TimelineMonitorSession> session;
    Buffer input;
    Buffer program;
    Buffer monitor;

    explicit MonitorSessionFixture(std::uint32_t frames = 256,
                                   std::shared_ptr<const CompiledTempoMap> clock = tempo_map(),
                                   std::uint64_t audio_frames = 2048,
                                   TempoSyncSource* source = nullptr)
        : tempo(std::move(clock)), input(2, frames), program(2, frames), monitor(2, frames) {
        programs.publish(audio_project(1.0f, audio_frames), tempo,
                         asset_pool(std::vector<float>(audio_frames, 0.25f)), 1);
        const auto published = programs.store.read();
        auto topology = build_device_free_timeline_graph(graph, *published, 2);
        REQUIRE(topology);
        routes = std::move(topology.routes);
        REQUIRE(binding.prepare(*published, routes, {}, 48'000, static_cast<int>(frames)));
        session = std::make_unique<TimelineMonitorSession>(binding, *published);
        const auto meter = CompiledMeterMap::compile(MeterMap{});
        REQUIRE(meter);
        REQUIRE(session->valid());
        REQUIRE(session->prepare(meter.value(), 2,
                                 {.max_buffer_size = frames, .tempo_sync_source = source}));
    }

    void process() {
        auto tap = program.view();
        auto live = monitor.view();
        REQUIRE(session->process(tap, input.const_view(), &live));
    }
};

} // namespace

TEST_CASE("authored MIDI at a host endpoint keeps its frame across callback partitions",
          "[host][timeline][monitor][host-midi-partition]") {
    const auto clock = tempo_map();
    auto before = note(*clock, 101, 94, 110);
    before.start = {2'764};
    before.pitch = 59;
    auto boundary = note(*clock, 102, 95, 110);
    boundary.start = {2'793};
    boundary.pitch = 60;
    auto after = note(*clock, 103, 97, 110);
    after.start = {2'852};
    after.pitch = 61;
    auto content = take(MidiContent::create({before, boundary, after}));
    const auto duration = clock->samples_to_ticks({128}) - TickPosition{0};
    auto clip = take(Clip::create({100}, {0}, duration, std::move(content)));
    auto track = take(Track::create({10}, "notes", {std::move(clip)}));
    auto sequence =
        take(Sequence::create({2}, "root", duration, std::vector<Track>{std::move(track)}));
    ProgramHarness programs;
    programs.publish(std::make_shared<const Project>(take(Project::create(
                         ProjectInput{{1}, "notes", 1'000, {2}, {}, {std::move(sequence)}}))),
                     clock, {}, 1);
    const auto* program_track = programs.store.read()->find_track({10});
    REQUIRE(program_track);
    REQUIRE(program_track->arrangement_note_events().size() == 6);

    const auto render = [&](auto blocks) {
        HostClock source;
        source.rounded_clock = true;
        MasterTransport transport;
        REQUIRE(transport.prepare(*clock, {.max_buffer_size = 96, .tempo_sync_source = &source}) ==
                TransportError::None);
        REQUIRE(transport.seek({0}) == TransportError::None);
        REQUIRE(transport.set_playing(true) == TransportError::None);
        ArrangementNoteRenderer renderer({10});
        REQUIRE(renderer.prepare(16));
        PlaybackProgramBlockLatch latch;
        std::vector<std::pair<std::int64_t, int>> onsets;
        std::int64_t first = 0;
        for (const auto frames : blocks) {
            TransportSnapshot snapshot;
            REQUIRE(transport.begin_block(frames, source.time(first), snapshot) ==
                    TransportError::None);
            REQUIRE(snapshot.is_playing);
            auto program = latch.begin_block(programs.store);
            REQUIRE(renderer.process(program, snapshot).code == NoteRenderCode::Ok);
            for (const auto& event : renderer.events()) {
                REQUIRE((event.data()[0] & 0xf0) == 0x90);
                onsets.emplace_back(first + event.sample_offset, event.data()[1]);
            }
            first += frames;
        }
        return onsets;
    };
    const std::vector<std::pair<std::int64_t, int>> expected{{94, 59}, {95, 60}};
    const auto whole = render(std::array{96u});
    REQUIRE(whole == expected);
    CHECK(render(std::array{95u, 1u}) == whole);
    CHECK(render(std::array{94u, 2u}) == whole);
}

TEST_CASE("timeline monitor renders the first valid callback after a tempo backend failure",
          "[host][timeline][monitor][host-backend-failure]") {
    HostClock source;
    source.rounded_clock = true;
    MonitorSessionFixture fixture{1, tempo_map(), 128, &source};
    auto& session = *fixture.session;
    REQUIRE(session.start({0}));
    auto tap = fixture.program.view();
    auto live = fixture.monitor.view();
    const auto process = [&](std::int64_t frame) {
        return session.process(tap, fixture.input.const_view(), &live, source.time(frame));
    };
    REQUIRE(process(0));
    const auto first = fixture.program.storage;
    REQUIRE(first[0][0] != 0.0f);
    const auto before = session.transport().playhead();

    source.fail = true;
    CHECK(process(1).transport_error == TransportError::TempoSyncUnavailable);
    CHECK(session.transport().playhead() == before);
    CHECK(fixture.program.storage[0][0] == 0.0f);
    CHECK(fixture.monitor.storage == fixture.program.storage);

    source.fail = false;
    const auto recovered = process(2);
    REQUIRE(recovered);
    CHECK(session.transport().playhead().playback_epoch == before.playback_epoch);
    CHECK(session.transport().playhead().position == TickPosition{59});
    CHECK(fixture.program.storage == first);
    CHECK(fixture.monitor.storage == first);
}

TEST_CASE("timeline session count-in opens at the authored tick under host tempo",
          "[host][timeline][monitor][metronome]") {
    const std::array points{TempoPoint{{0}, 127.0}};
    const auto tempo = std::make_shared<const CompiledTempoMap>(
        take(CompiledTempoMap::compile(points, {48'000, 1})));
    REQUIRE(tempo->ticks_to_samples({kTicksPerQuarter}) == SamplePosition{22'677});

    const auto seek_frame = GENERATE(0, 5);
    const auto performance_frame = seek_frame + 24'000;
    for (const auto rounded : {false, true}) {
        for (const auto prefix : {1, 32, 64}) {
            DYNAMIC_SECTION("seek frame " << seek_frame << ", rounded clock " << rounded
                                          << ", first block " << prefix) {
                HostClock host;
                host.rounded_clock = rounded;
                MonitorSessionFixture fixture{64, tempo, 30'000, &host};
                auto& session = *fixture.session;
                session.state().set_value(MonitorClickControls::kCountInBars, 1.0f);
                REQUIRE(session.start({kTicksPerQuarter}));
                const auto process = [&](int first, int frames) {
                    auto tap = fixture.program.view().slice(0, frames);
                    auto monitor = fixture.monitor.view().slice(0, frames);
                    REQUIRE(session.process(tap, fixture.input.const_view().slice(0, frames),
                                            &monitor, host.time(first)));
                };
                process(seek_frame - 64, 64);
                CHECK(fixture.monitor.storage[0][0] == 0.5f);
                REQUIRE(session.transport().seek({0}) == TransportError::None);

                for (int first = seek_frame; first <= performance_frame;) {
                    const auto frames = first == seek_frame ? prefix : 64;
                    process(first, frames);
                    if (first + frames >= performance_frame) {
                        CAPTURE(first, frames);
                        const auto muted = performance_frame - first;
                        for (const auto& channel : fixture.program.storage) {
                            CHECK(std::all_of(channel.begin(), channel.begin() + muted,
                                              [](float sample) { return sample == 0.0f; }));
                            if (muted < frames)
                                CHECK(channel[muted] != 0.0f);
                        }
                        CHECK(fixture.monitor.storage == fixture.program.storage);
                    }
                    first += frames;
                }
            }
        }
    }
}

TEST_CASE("timeline session refuses unavailable count-in channels without muting playback",
          "[host][timeline][monitor][metronome]") {
    MonitorSessionFixture fixture;
    auto& session = *fixture.session;
    REQUIRE(session.start({0}));
    fixture.process();
    REQUIRE(fixture.program.storage[0][0] != 0.0f);

    session.state().set_value(MonitorClickControls::kCountInBars, 1.0f);
    session.state().set_value(MonitorClickControls::kOutputChannel, 63.0f);
    REQUIRE(session.state().get_value(MonitorClickControls::kOutputChannel) == 63.0f);
    const auto before = session.transport().playhead();
    CHECK_FALSE(session.start({kTicksPerQuarter}));
    CHECK(session.transport().playhead() == before);
    fixture.process();
    CHECK(fixture.program.storage[0][0] != 0.0f);
    CHECK(fixture.monitor.storage == fixture.program.storage);

    session.state().set_value(MonitorClickControls::kOutputChannel, 1.0f);
    REQUIRE(session.start({0}));
    fixture.process();
    CHECK(fixture.monitor.storage[1][0] == 0.5f);
    CHECK(fixture.monitor.storage[0] == fixture.program.storage[0]);
}

TEST_CASE("timeline session rechecks the channel before consuming a count-in start",
          "[host][timeline][monitor][metronome]") {
    MonitorSessionFixture fixture;
    auto& session = *fixture.session;
    REQUIRE(session.start({0}));
    fixture.process();
    session.state().set_value(MonitorClickControls::kCountInBars, 1.0f);
    REQUIRE(session.start({0}));
    session.state().set_value(MonitorClickControls::kOutputChannel, 63.0f);
    auto tap = fixture.program.view();
    auto monitor = fixture.monitor.view();
    const auto result = session.process(tap, fixture.input.const_view(), &monitor);
    CHECK(result.program);
    CHECK(result.transport_error == TransportError::None);
    CHECK(result.click == ClickRenderStatus::kInvalidRoute);
    CHECK(session.transport().playhead().position.value >= 0);
    CHECK(fixture.program.storage[0][0] != 0.0f);
    CHECK(fixture.monitor.storage == fixture.program.storage);
}

TEST_CASE("timeline session releases an active count-in mute when its channel disappears",
          "[host][timeline][monitor][metronome]") {
    MonitorSessionFixture fixture;
    auto& session = *fixture.session;
    session.state().set_value(MonitorClickControls::kCountInBars, 1.0f);
    REQUIRE(session.start({kTicksPerQuarter}));
    // Positive document time before the performance tick has audible content,
    // so this distinguishes a count-in mute from an empty pre-roll clip.
    fixture.process();
    REQUIRE(session.transport().seek({0}) == TransportError::None);
    fixture.process();
    CHECK(fixture.program.storage[0][0] == 0.0f);
    session.state().set_value(MonitorClickControls::kOutputChannel, 63.0f);
    auto tap = fixture.program.view();
    auto monitor = fixture.monitor.view();
    const auto result = session.process(tap, fixture.input.const_view(), &monitor);
    CHECK(result.program);
    CHECK(result.click == ClickRenderStatus::kInvalidRoute);
    CHECK(fixture.program.storage[0][0] != 0.0f);
    CHECK(fixture.monitor.storage == fixture.program.storage);
}

TEST_CASE("timeline session preserves program-only output with an unavailable click channel",
          "[host][timeline][monitor][metronome]") {
    MonitorSessionFixture fixture;
    auto& session = *fixture.session;
    REQUIRE(session.start({0}));
    fixture.process();
    session.state().set_value(MonitorClickControls::kEnabled, 1.0f);
    for (const auto channel : {2.0f, 63.0f}) {
        session.state().set_value(MonitorClickControls::kOutputChannel, channel);
        CHECK_FALSE(session.start({0}));
        auto tap = fixture.program.view();
        auto monitor = fixture.monitor.view();
        const auto result = session.process(tap, fixture.input.const_view(), &monitor);
        CHECK(result.program);
        CHECK(result.click == ClickRenderStatus::kInvalidRoute);
        CHECK(fixture.program.storage[0][0] != 0.0f);
        CHECK(fixture.monitor.storage == fixture.program.storage);
        REQUIRE(session.process(tap, fixture.input.const_view()));
        CHECK(fixture.program.storage[0][0] != 0.0f);
    }
}

TEST_CASE("timeline session excludes monitor click from recording and bounce",
          "[host][timeline][monitor][metronome]") {
    MonitorSessionFixture fixture;
    auto& session = *fixture.session;
    session.state().set_value(MonitorClickControls::kEnabled, 1.0f);
    session.state().set_value(MonitorClickControls::kOutputChannel, 1.0f);
    REQUIRE(session.start({0}));
    fixture.process();
    const auto recording = fixture.program.storage;
    REQUIRE(recording[0][0] != 0.0f);
    CHECK(fixture.monitor.storage[0] == recording[0]);
    CHECK(fixture.monitor.storage[1][0] == recording[1][0] + 0.5f);
    CHECK(fixture.monitor.storage[1] != recording[1]);

    // The same engine exposes its program tap while click remains enabled.
    REQUIRE(session.transport().seek({0}) == TransportError::None);
    auto bounced = fixture.program.view();
    REQUIRE(session.process(bounced, fixture.input.const_view()));
    CHECK(fixture.program.storage == recording);

    session.state().set_value(MonitorClickControls::kEnabled, 0.0f);
    REQUIRE(session.start({0}));
    fixture.process();
    CHECK(fixture.program.storage == recording);
    CHECK(fixture.monitor.storage == recording);

    const auto published = fixture.programs.store.read();
    SignalGraph bounce_graph;
    TimelineGraphPlaybackBinding bounce_binding{bounce_graph, fixture.programs.store};
    const auto topology = build_device_free_timeline_graph(bounce_graph, *published, 2);
    REQUIRE(topology);
    const auto offline =
        render_timeline_offline(bounce_graph, bounce_binding, *published, topology.routes,
                                {.sample_rate = 48'000,
                                 .block_frames = 256,
                                 .output_channels = 2,
                                 .max_output_frames = 256},
                                {.end_tick = fixture.tempo->samples_to_ticks({256})});
    CAPTURE(static_cast<int>(offline.code), static_cast<int>(offline.admission.code),
            static_cast<int>(offline.process.code), static_cast<int>(offline.transport_error));
    REQUIRE(offline);
    CHECK(offline.audio.channels == recording);
}

TEST_CASE("timeline session latches count-in and opens program at performance start",
          "[host][timeline][monitor][metronome]") {
    MonitorSessionFixture fixture;
    auto& session = *fixture.session;
    session.state().set_value(MonitorClickControls::kCountInBars, 1.0f);
    REQUIRE(session.start({0}));
    session.state().set_value(MonitorClickControls::kCountInBars, 0.0f);
    fixture.process();
    CHECK(fixture.monitor.storage[0][0] == 0.5f);
    for (const auto& channel : fixture.program.storage)
        REQUIRE(
            std::all_of(channel.begin(), channel.end(), [](float value) { return value == 0; }));
    for (unsigned block = 1; block < 375; ++block)
        fixture.process();
    fixture.process();
    CHECK(fixture.program.storage[0][0] != 0.0f);
    CHECK(fixture.monitor.storage == fixture.program.storage);

    REQUIRE(session.transport().seek({-4 * kTicksPerQuarter}) == TransportError::None);
    fixture.process();
    CHECK(fixture.monitor.storage == fixture.program.storage);

    REQUIRE(session.stop());
    fixture.process();
    CHECK(fixture.monitor.storage == fixture.program.storage);
}

TEST_CASE("timeline session refuses aliased taps and full command queues",
          "[host][timeline][monitor][metronome]") {
    MonitorSessionFixture fixture;
    auto& session = *fixture.session;
    auto tap = fixture.program.view();
    CHECK_FALSE(session.process(tap, fixture.input.const_view(), &tap));
    for (unsigned command = 0; command < 16; ++command)
        REQUIRE(session.start({0}));
    CHECK_FALSE(session.start({0}));
    fixture.process();
    CHECK(session.start({0}));
}

TEST_CASE("timeline session opens a count-in program tap inside a callback",
          "[host][timeline][monitor][metronome]") {
    constexpr std::uint32_t kFrames = 257;
    constexpr std::uint32_t kPreRoll = 96'000;
    MonitorSessionFixture fixture{kFrames};
    auto& session = *fixture.session;
    session.state().set_value(MonitorClickControls::kCountInBars, 1.0f);
    REQUIRE(session.start({0}));
    for (unsigned block = 0; block <= kPreRoll / kFrames; ++block)
        fixture.process();
    const auto boundary = kPreRoll % kFrames;
    REQUIRE(boundary != 0);
    for (const auto& channel : fixture.program.storage) {
        CHECK(std::all_of(channel.begin(), channel.begin() + boundary,
                          [](float sample) { return sample == 0.0f; }));
        CHECK(channel[boundary] != 0.0f);
    }
    CHECK(fixture.monitor.storage == fixture.program.storage);
}

TEST_CASE("timeline session refuses invalid input and looping count-in before playback",
          "[host][timeline][monitor][metronome]") {
    MonitorSessionFixture fixture;
    auto& session = *fixture.session;
    session.state().set_value(MonitorClickControls::kCountInBars, 1.0f);
    REQUIRE(session.transport().set_loop(
                {.enabled = true, .start = {0}, .end = {4 * kTicksPerQuarter}}) ==
            TransportError::None);
    CHECK_FALSE(session.start({0}));
    auto program = fixture.program.view();
    auto monitor = fixture.monitor.view();
    const audio::BufferView<const float> invalid_input(nullptr, 2, 256);
    const auto before = session.transport().playhead();
    CHECK_FALSE(session.process(program, invalid_input, &monitor));
    CHECK(session.transport().playhead() == before);
}
