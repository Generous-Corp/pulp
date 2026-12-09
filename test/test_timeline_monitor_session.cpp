#include "support/timeline_graph_binding_test_support.hpp"

#include <pulp/host/timeline_monitor_session.hpp>
#include <pulp/host/timeline_offline_graph.hpp>
#include <pulp/host/timeline_offline_renderer.hpp>

namespace {

struct MonitorSessionFixture {
    std::shared_ptr<const CompiledTempoMap> tempo = tempo_map();
    ProgramHarness programs;
    SignalGraph graph;
    TimelineGraphPlaybackBinding binding{graph, programs.store};
    std::vector<TimelineTrackGraphRoute> routes;
    std::unique_ptr<TimelineMonitorSession> session;
    Buffer input;
    Buffer program;
    Buffer monitor;

    explicit MonitorSessionFixture(std::uint32_t frames = 256)
        : input(2, frames), program(2, frames), monitor(2, frames) {
        programs.publish(audio_project(1.0f, 2048), tempo,
                         asset_pool(std::vector<float>(2048, 0.25f)), 1);
        const auto published = programs.store.read();
        auto topology = build_device_free_timeline_graph(graph, *published, 2);
        REQUIRE(topology);
        routes = std::move(topology.routes);
        REQUIRE(binding.prepare(*published, routes, {}, 48'000, static_cast<int>(frames)));
        session = std::make_unique<TimelineMonitorSession>(binding, *published);
        const auto meter = CompiledMeterMap::compile(MeterMap{});
        REQUIRE(meter);
        REQUIRE(session->valid());
        REQUIRE(session->prepare(meter.value(), 2, {.max_buffer_size = frames}));
    }

    void process() {
        auto tap = program.view();
        auto live = monitor.view();
        REQUIRE(session->process(tap, input.const_view(), &live));
    }
};

} // namespace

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
