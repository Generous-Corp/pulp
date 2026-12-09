#include "support/timeline_graph_binding_test_support.hpp"

#include <pulp/host/timeline_monitor_session.hpp>
#include <pulp/host/timeline_offline_graph.hpp>
#include <pulp/host/timeline_offline_renderer.hpp>

namespace {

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

TEST_CASE("timeline session count-in opens at the authored tick under host tempo",
          "[host][timeline][monitor][metronome]") {
    class HostClock final : public TempoSyncSource {
      public:
        TempoSyncHostTime time() const noexcept {
            return make_host_time(0);
        }
        TempoSyncError capture_audio_block(const TempoSyncBlockRequest& request,
                                           TempoSyncBlockState& state) noexcept override {
            if (request.command.request_beat)
                beat = request.command.beat;
            if (request.command.request_playing)
                playing = request.command.playing;
            state.tempo_bpm = 120.0;
            state.beat_start = beat;
            state.beat_end = beat + request.frame_count / 24'000.0;
            state.is_playing = playing;
            beat = state.beat_end;
            return TempoSyncError::None;
        }
        double beat = 0.0;
        bool playing = false;
    } host;
    const std::array points{TempoPoint{{0}, 127.0}};
    const auto tempo = std::make_shared<const CompiledTempoMap>(
        take(CompiledTempoMap::compile(points, {48'000, 1})));
    REQUIRE(tempo->ticks_to_samples({kTicksPerQuarter}) == SamplePosition{22'677});
    MonitorSessionFixture fixture{257, tempo, 30'000, &host};
    auto& session = *fixture.session;
    session.state().set_value(MonitorClickControls::kCountInBars, 1.0f);
    REQUIRE(session.start({kTicksPerQuarter}));
    auto tap = fixture.program.view();
    auto monitor = fixture.monitor.view();
    REQUIRE(session.process(tap, fixture.input.const_view(), &monitor, host.time()));
    CHECK(fixture.monitor.storage[0][0] == 0.5f);

    host.beat = 23'808.0 / 24'000.0;
    REQUIRE(session.process(tap, fixture.input.const_view(), &monitor, host.time()));
    for (const auto& channel : fixture.program.storage) {
        CHECK(std::all_of(channel.begin(), channel.begin() + 192,
                          [](float sample) { return sample == 0.0f; }));
        CHECK(channel[192] != 0.0f);
    }
    CHECK(fixture.monitor.storage == fixture.program.storage);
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
