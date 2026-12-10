#include "harness/scoped_rt_process_probe.hpp"
#include "timebase_test_helpers.hpp"

#include <pulp/playback/capture_engine.hpp>
#include <pulp/playback/tempo_sync.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

using namespace pulp;
using namespace pulp::playback;
using namespace pulp::timebase;

namespace pulp::playback {

struct CaptureEngineTestAccess {
    using MidiAppendCache = CaptureEngine::MidiAppendCache;

    static std::size_t append_midi(CaptureEngine& engine, std::size_t track,
                                   const midi::MidiBuffer& input, std::uint32_t offset,
                                   std::uint32_t frames, std::uint64_t base,
                                   MidiAppendCache& cache) {
        auto& runtime = engine.track_runtime_[track];
        auto* slot = runtime.active_slot < 0
                         ? engine.begin_take(track, {})
                         : &engine.slots_[static_cast<std::size_t>(runtime.active_slot)];
        REQUIRE(slot != nullptr);
        slot->frame_count = base + frames;
        std::vector<std::uint16_t> indices(input.size());
        for (std::size_t index = 0; index < indices.size(); ++index)
            indices[index] = static_cast<std::uint16_t>(index);
        return engine.append_midi(*slot, input, offset, frames, cache, indices);
    }

    static CaptureProcessResult process(CaptureEngine& engine,
                                         const audio::BufferView<const float>& input,
                                         audio::BufferView<float>& output,
                                         const midi::MidiBuffer& midi,
                                         const TransportSnapshot& transport,
                                         std::size_t& visits, std::size_t& comparisons) {
        CaptureEngine::MidiBlock block{midi};
        const auto result = engine.process_block(input, output, block, transport);
        visits = block.visits;
        comparisons = block.comparisons;
        return result;
    }

    static void finish(CaptureEngine& engine) {
        engine.finalize_active_takes();
    }

    template <typename Refill>
    static void drain_with_refill(CaptureEngine& engine, Refill&& refill) {
        engine.drain_commands([&](const CaptureCommand& command) {
            engine.apply_command(command);
            refill(command);
        });
    }
};

} // namespace pulp::playback

namespace {

CompiledTempoMap constant_map() {
    const std::array points{TempoPoint{{0}, 120.0}};
    return require_compiled_tempo_map(points, RationalRate{48'000, 1});
}

CaptureEngineConfig capture_config(std::uint32_t block_size = 32, std::uint32_t slots = 4) {
    CaptureEngineConfig config;
    config.sample_rate = {48'000, 1};
    config.maximum_block_size = block_size;
    config.maximum_take_frames = 128;
    config.take_slots_per_track = slots;
    config.midi_events_per_take = 16;
    config.tracks.push_back({
        .track_id = {10},
        .take_lane_id = {20},
        .input_channel = 0,
        .output_channel = 0,
        .channel_count = 1,
        .armed = true,
        .monitor = true,
        .capture_midi = true,
    });
    return config;
}

void prepare_transport(MasterTransport& transport, const CompiledTempoMap& map,
                       std::uint32_t block_size, LoopRegion loop = {}) {
    MasterTransportConfig config;
    config.max_buffer_size = block_size;
    config.loop = loop;
    config.initially_playing = true;
    REQUIRE(transport.prepare(map, config) == TransportError::None);
}

TransportSnapshot next_block(MasterTransport& transport, std::uint32_t frames) {
    TransportSnapshot snapshot;
    REQUIRE(transport.begin_block(frames, snapshot) == TransportError::None);
    return snapshot;
}

TransportSnapshot host_capture_block(const CompiledTempoMap& map, std::uint32_t first_frame,
                                     std::uint32_t frames, double ticks_per_frame,
                                     std::uint64_t block_index = 0) {
    TransportSnapshot snapshot;
    snapshot.tempo_map = &map;
    snapshot.sample_rate = map.sample_rate();
    snapshot.block_index = block_index;
    snapshot.frame_count = frames;
    snapshot.range_count = 1;
    snapshot.is_playing = true;
    auto& range = snapshot.ranges[0];
    range.frame_count = frames;
    range.host_beat_mapping = true;
    range.has_precise_host_ticks = true;
    range.host_tick_start = first_frame * ticks_per_frame;
    range.host_tick_end = (first_frame + frames) * ticks_per_frame;
    range.timeline_tick_start = {static_cast<std::int64_t>(std::llround(range.host_tick_start))};
    range.timeline_tick_end = {static_cast<std::int64_t>(std::llround(range.host_tick_end))};
    range.timeline_sample_start = map.ticks_to_samples(range.timeline_tick_start);
    return snapshot;
}

class RoundedHostClock final : public TempoSyncSource {
  public:
    TempoSyncError error = TempoSyncError::None;
    bool playing = true;
    std::optional<TempoSyncBlockState> state_override;
    MasterTransport* reenter_transport = nullptr;
    TempoSyncHostTime reenter_token;
    TransportError reenter_result = TransportError::None;

    TempoSyncHostTime time(std::int64_t micros) const noexcept {
        return make_host_time(micros);
    }

    TempoSyncError capture_audio_block(const TempoSyncBlockRequest& request,
                                       TempoSyncBlockState& state) noexcept override {
        if (auto* transport = std::exchange(reenter_transport, nullptr)) {
            TransportSnapshot nested;
            reenter_result = transport->begin_block(request.frame_count, reenter_token, nested);
        }
        if (error != TempoSyncError::None)
            return error;
        if (state_override) {
            state = *state_override;
            return TempoSyncError::None;
        }
        std::int64_t end_micros = 0;
        if (!tempo_sync_block_end_host_time_micros(request, end_micros))
            return TempoSyncError::InvalidRequest;
        constexpr double beats_per_microsecond = 2.0 / 1'000'000.0;
        const auto start_beat = request.output_host_time_micros * beats_per_microsecond;
        if (request.command.request_beat)
            beat_offset_ = request.command.beat - start_beat;
        state = {.tempo_bpm = 120.0,
                 .beat_start = beat_offset_ + start_beat,
                 .beat_end = beat_offset_ + end_micros * beats_per_microsecond,
                 .is_playing = playing};
        return TempoSyncError::None;
    }

  private:
    double beat_offset_ = 0.0;
};

void fill_absolute(audio::Buffer<float>& buffer, std::int64_t start) {
    for (std::size_t frame = 0; frame < buffer.num_samples(); ++frame)
        buffer.channel(0)[frame] = static_cast<float>(start + static_cast<std::int64_t>(frame));
}

audio::BufferView<const float> read_view(const audio::Buffer<float>& buffer) {
    return buffer.view();
}

std::vector<CaptureEvent> drain(CaptureEngine& engine) {
    std::vector<CaptureEvent> result;
    CaptureEvent event;
    while (engine.pop_event(event))
        result.push_back(event);
    return result;
}

std::vector<float> render_metronome_snapshot(const CompiledTempoMap& map,
                                             TransportSnapshot transport, CaptureSession session) {
    auto config = capture_config(transport.frame_count);
    config.maximum_take_frames = transport.frame_count;
    config.tracks[0].monitor = false;
    CaptureEngine engine;
    REQUIRE(engine.prepare(std::move(config)));

    session.metronome_enabled = true;
    session.metronome_level = 0.5f;
    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.sequence = 10;
    start.session = session;
    REQUIRE(engine.enqueue_command(start));

    transport.tempo_map = &map;
    transport.sample_rate = map.sample_rate();
    transport.is_playing = true;
    audio::Buffer<float> input(1, transport.frame_count);
    audio::Buffer<float> output(1, transport.frame_count);
    midi::MidiBuffer midi;
    auto output_view = output.view();
    REQUIRE(engine.process(read_view(input), output_view, midi, transport) ==
            CaptureProcessResult::Ok);
    const auto channel = output.channel(0);
    return {channel.begin(), channel.end()};
}

} // namespace

TEST_CASE("capture reports click overload while retaining recorded audio") {
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 32);
    CaptureEngine engine;
    REQUIRE(engine.prepare(capture_config()));
    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.sequence = 17;
    start.session.metronome_enabled = true;
    start.session.metronome_interval = {1};
    REQUIRE(engine.enqueue_command(start));
    audio::Buffer<float> input(1, 32), monitor(1, 32);
    fill_absolute(input, 1);
    midi::MidiBuffer midi;
    auto output = monitor.view();
    REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, 32)) ==
            CaptureProcessResult::Ok);
    CHECK(std::equal(input.channel(0).begin(), input.channel(0).end(), monitor.channel(0).begin()));
    const auto events = drain(engine);
    REQUIRE(events.size() == 2);
    CHECK(events[0].type == CaptureEventType::Started);
    CHECK(events[1].type == CaptureEventType::MetronomeOverloaded);
    CHECK(events[1].sequence == start.sequence);
    CaptureCommand stop;
    stop.type = CaptureCommandType::Stop;
    REQUIRE(engine.enqueue_command(stop));
    REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, 32)) ==
            CaptureProcessResult::Ok);
    const auto finished = drain(engine);
    const auto take = std::find_if(finished.begin(), finished.end(), [](const CaptureEvent& event) {
        return event.type == CaptureEventType::TakeCompleted;
    });
    REQUIRE(take != finished.end());
    CHECK(take->frame_count == 32);
}

TEST_CASE("capture coalesces prolonged click pressure without draining completion events",
          "[capture-pressure]") {
    constexpr std::uint32_t block_frames = 64;
    constexpr std::uint32_t blocks = 4 * CaptureEngine::kEventQueueCapacity;
    constexpr std::uint32_t total_frames = blocks * block_frames;
    for (const auto rate : {44'100u, 48'000u, 96'000u}) {
        for (const bool punch_out : {false, true}) {
            CAPTURE(rate, punch_out);
            const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                        RationalRate{rate, 1});
            MasterTransport transport;
            prepare_transport(transport, map, block_frames);
            auto config = capture_config(block_frames, 1);
            config.sample_rate = map.sample_rate();
            config.maximum_take_frames = total_frames;
            CaptureEngine engine;
            REQUIRE(engine.prepare(config));
            audio::Buffer<float> input(1, block_frames), monitor(1, block_frames);
            midi::MidiBuffer midi;
            std::uint32_t absolute_frame = 0;
            for (std::uint64_t sequence : {1, 2}) {
                const auto first_frame = absolute_frame;
                const auto kept_frames = total_frames - (punch_out ? 7u : 0u);
                CaptureCommand start;
                start.sequence = sequence;
                start.session.count_in_start = {first_frame};
                start.session.punch_in = {first_frame};
                start.session.has_punch_out = punch_out;
                start.session.punch_out = {first_frame + kept_frames};
                start.session.metronome_enabled = true;
                start.session.metronome_interval = {1};
                REQUIRE(engine.enqueue_command(start));
                for (std::uint32_t block = 0; block < blocks; ++block) {
                    fill_absolute(input, absolute_frame + 1);
                    monitor.clear();
                    auto output = monitor.view();
                    const auto snapshot = next_block(transport, block_frames);
                    CaptureProcessResult result;
                    std::size_t allocations = 0;
                    {
                        test::ScopedRtProcessProbe probe;
                        result = engine.process(read_view(input), output, midi, snapshot);
                        allocations = probe.allocation_count();
                    }
                    REQUIRE(result == CaptureProcessResult::Ok);
                    REQUIRE(allocations == 0);
                    REQUIRE(std::equal(input.channel(0).begin(), input.channel(0).end(),
                                       monitor.channel(0).begin()));
                    absolute_frame += block_frames;
                }
                CaptureCommand stop;
                stop.type = CaptureCommandType::Stop;
                stop.sequence = sequence;
                REQUIRE(engine.enqueue_command(stop));
                auto output = monitor.view();
                REQUIRE(engine.process(read_view(input), output, midi,
                                       next_block(transport, block_frames)) ==
                        CaptureProcessResult::Ok);
                absolute_frame += block_frames;

                // No event has been consumed since Start, including at punch-out.
                const auto events = drain(engine);
                REQUIRE(events.size() == 4);
                CHECK(events[0].type == CaptureEventType::Started);
                CHECK(events[1].type == CaptureEventType::MetronomeOverloaded);
                REQUIRE(events[2].type == CaptureEventType::TakeCompleted);
                CHECK(events[3].type == CaptureEventType::Stopped);
                for (const auto& event : events)
                    CHECK(event.sequence == sequence);
                REQUIRE(events[2].frame_count == kept_frames);
                CHECK(events[2].placement_start == SamplePosition{first_frame});
                CHECK(engine.stats().completed_takes == sequence);
                CHECK(engine.stats().dropped_events == 0);
                CHECK(engine.stats().capacity_failures == 0);
                audio::Buffer<float> captured(1, kept_frames);
                REQUIRE(engine.copy_audio(events[2].take, captured.view()));
                for (std::uint32_t frame = 0; frame < kept_frames; ++frame)
                    REQUIRE(captured.channel(0)[frame] ==
                            static_cast<float>(first_frame + frame + 1));

                CaptureCommand release;
                release.type = CaptureCommandType::ReleaseTake;
                release.take = events[2].take;
                REQUIRE(engine.enqueue_command(release));
            }
        }
    }
}

TEST_CASE("capture retains loop audio and MIDI when the event queue fills",
          "[capture-completion-reserve]") {
    constexpr std::uint32_t frames = 64;
    constexpr std::uint32_t tracks = 5;
    constexpr std::int32_t note_frame = 13;
    const auto passes = GENERATE(51u, 52u);
    CAPTURE(passes);
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, frames, {true, {}, map.samples_to_ticks({frames})});
    auto config = capture_config(frames, passes);
    config.maximum_take_frames = frames;
    config.midi_events_per_take = 1;
    config.tracks.resize(tracks, config.tracks.front());
    for (std::uint32_t track = 0; track < tracks; ++track) {
        auto& route = config.tracks[track];
        route.track_id = {10 + track};
        route.take_lane_id = {20 + track};
        route.input_channel = track;
        route.monitor = false;
    }
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    CaptureCommand start;
    start.sequence = 7;
    start.session.has_punch_out = true;
    start.session.punch_out = {frames};
    start.session.loop_enabled = true;
    start.session.loop_end = {frames};
    start.session.metronome_enabled = true;
    start.session.metronome_interval = {1};
    REQUIRE(engine.enqueue_command(start));

    audio::Buffer<float> input(tracks, frames), monitor(1, frames);
    midi::MidiBuffer midi;
    auto output = monitor.view();
    for (std::uint32_t pass = 0; pass < passes; ++pass) {
        for (std::uint32_t track = 0; track < tracks; ++track) {
            auto channel = input.channel(track);
            for (std::uint32_t frame = 0; frame < frames; ++frame)
                channel[frame] = static_cast<float>((pass * tracks + track) * frames + frame);
        }
        midi.clear();
        auto note = midi::MidiEvent::note_on(0, static_cast<std::uint8_t>(60 + pass), 100);
        note.sample_offset = note_frame;
        midi.add(note);
        const auto snapshot = next_block(transport, frames);
        REQUIRE(snapshot.ranges[0].loop_pass_index == pass);
        CaptureProcessResult result;
        std::size_t allocations = 0;
        {
            test::ScopedRtProcessProbe probe;
            result = engine.process(read_view(input), output, midi, snapshot);
            allocations = probe.allocation_count();
        }
        REQUIRE(result == CaptureProcessResult::Ok);
        REQUIRE(allocations == 0);
    }

    const auto events = drain(engine);
    CHECK(engine.stats().completed_takes == passes * tracks);
    CHECK(engine.stats().dropped_events == 0);
    CHECK(engine.stats().capacity_failures == 0);
    REQUIRE(events.size() == 2 + passes * tracks);
    REQUIRE(events[0].type == CaptureEventType::Started);
    REQUIRE(events[1].type == CaptureEventType::MetronomeOverloaded);
    CHECK(events[1].sequence == start.sequence);
    audio::Buffer<float> captured(1, frames);
    for (std::uint32_t index = 0; index < passes * tracks; ++index) {
        const auto& take = events[index + 2];
        REQUIRE(take.type == CaptureEventType::TakeCompleted);
        CHECK(take.sequence == start.sequence);
        CHECK(take.track_id == timeline::ItemId{10 + index % tracks});
        CHECK(take.take_lane_id == timeline::ItemId{20 + index % tracks});
        CHECK(take.placement_start == SamplePosition{0});
        REQUIRE(take.frame_count == frames);
        REQUIRE(take.midi_event_count == 1);
        REQUIRE(engine.copy_audio(take.take, captured.view()));
        for (std::uint32_t frame = 0; frame < frames; ++frame)
            REQUIRE(captured.channel(0)[frame] == static_cast<float>(index * frames + frame));
        std::array<CapturedMidiEvent, 1> notes;
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(take.take, notes, copied));
        REQUIRE(copied == 1);
        CHECK(notes[0].take_frame == note_frame);
        CHECK(notes[0].event.is_note_on());
        CHECK(notes[0].event.data()[1] == 60 + index / tracks);
    }
}

TEST_CASE("capture host punch aligns click cutoff audio and MIDI with document boundaries",
          "[capture-host-punch]") {
    const auto rate = GENERATE(44'100u, 48'000u, 96'000u);
    const auto map =
        require_compiled_tempo_map(std::array{TempoPoint{{0}, 60.0}}, RationalRate{rate, 1});
    constexpr std::uint32_t end_frame = 15'000;
    constexpr std::uint32_t frames = 40'000;
    for (const std::uint32_t first_frame : {0u, 3'000u}) {
        CAPTURE(first_frame);
        auto config = capture_config(frames);
        config.sample_rate = map.sample_rate();
        config.maximum_take_frames = frames;
        config.tracks[0].monitor = false;
        CaptureEngine engine;
        REQUIRE(engine.prepare(config));
        CaptureCommand start;
        start.session.count_in_start = {2 * first_frame};
        start.session.punch_in = {2 * first_frame};
        start.session.has_punch_out = true;
        start.session.punch_out = {30'000};
        start.session.metronome_enabled = true;
        start.session.metronome_interval = {kTicksPerQuarter * 6'000 / rate};
        start.session.metronome_level = 0.5f;
        REQUIRE(engine.enqueue_command(start));
        audio::Buffer<float> input(1, frames), monitor(1, frames);
        fill_absolute(input, 1);
        midi::MidiBuffer midi;
        for (const auto offset :
             {static_cast<std::int32_t>(first_frame) - 1, static_cast<std::int32_t>(first_frame),
              static_cast<std::int32_t>(end_frame) - 1, static_cast<std::int32_t>(end_frame)}) {
            auto note = midi::MidiEvent::note_on(0, 60, 100);
            note.sample_offset = offset;
            midi.add(note);
        }
        auto output = monitor.view();
        const auto snapshot = host_capture_block(map, 0, frames, 2.0 * kTicksPerQuarter / rate);
        CaptureProcessResult result;
        std::size_t allocations = 0;
        {
            test::ScopedRtProcessProbe probe;
            result = engine.process(read_view(input), output, midi, snapshot);
            allocations = probe.allocation_count();
        }
        REQUIRE(result == CaptureProcessResult::Ok);
        REQUIRE(allocations == 0);
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            const bool click = frame >= first_frame && frame < end_frame && frame % 3'000 == 0;
            REQUIRE(monitor.channel(0)[frame] == (click ? 0.5f : 0.0f));
        }
        const auto events = drain(engine);
        REQUIRE(events.size() == 2);
        REQUIRE(events[1].type == CaptureEventType::TakeCompleted);
        CHECK(events[1].placement_start == start.session.punch_in);
        REQUIRE(events[1].frame_count == end_frame - first_frame);
        audio::Buffer<float> captured(1, end_frame - first_frame);
        REQUIRE(engine.copy_audio(events[1].take, captured.view()));
        for (std::uint32_t frame = 0; frame < end_frame - first_frame; ++frame)
            REQUIRE(captured.channel(0)[frame] == static_cast<float>(first_frame + frame + 1));
        std::array<CapturedMidiEvent, 2> notes;
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(events[1].take, notes, copied));
        REQUIRE(copied == 2);
        CHECK(notes[0].take_frame == 0);
        CHECK(notes[1].take_frame == end_frame - first_frame - 1);
    }
}

TEST_CASE("capture host punch remains one take across irregular blocks", "[capture-host-punch]") {
    const auto map =
        require_compiled_tempo_map(std::array{TempoPoint{{0}, 60.0}}, RationalRate{44'100, 1});
    auto config = capture_config(257);
    config.sample_rate = map.sample_rate();
    config.maximum_take_frames = 20'000;
    config.tracks[0].monitor = false;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    CaptureCommand start;
    start.session.punch_in = {6'000};
    start.session.has_punch_out = true;
    start.session.punch_out = {30'000};
    REQUIRE(engine.enqueue_command(start));
    constexpr std::array<std::uint32_t, 4> sizes{1, 17, 64, 257};
    midi::MidiBuffer midi;
    std::uint32_t first_frame = 0;
    for (std::size_t index = 0; first_frame < 16'000; ++index) {
        const auto frames = sizes[index % sizes.size()];
        audio::Buffer<float> input(1, frames), monitor(1, frames);
        fill_absolute(input, first_frame);
        auto output = monitor.view();
        REQUIRE(engine.process(read_view(input), output, midi,
                               host_capture_block(map, first_frame, frames, 32.0, index)) ==
                CaptureProcessResult::Ok);
        first_frame += frames;
    }
    const auto events = drain(engine);
    REQUIRE(events.size() == 2);
    REQUIRE(events[1].type == CaptureEventType::TakeCompleted);
    CHECK(events[1].placement_start == SamplePosition{6'000});
    REQUIRE(events[1].frame_count == 12'000);
    audio::Buffer<float> captured(1, 12'000);
    REQUIRE(engine.copy_audio(events[1].take, captured.view()));
    for (std::uint32_t frame = 0; frame < 12'000; ++frame)
        REQUIRE(captured.channel(0)[frame] == static_cast<float>(frame + 3'000));
}

TEST_CASE("capture follows transport continuity across rounded host timestamps",
          "[capture-host-continuity]") {
    constexpr std::uint32_t frames = 64;
    constexpr std::int32_t note_frame = 7;
    const bool seek = GENERATE(false, true);
    const bool jitter = GENERATE(false, true);
    CAPTURE(seek, jitter);
    const auto map = constant_map();
    RoundedHostClock host;
    MasterTransport transport;
    MasterTransportConfig transport_config;
    transport_config.max_buffer_size = frames;
    transport_config.tempo_sync_source = &host;
    REQUIRE(transport.prepare(map, transport_config) == TransportError::None);

    auto config = capture_config(frames);
    config.maximum_take_frames = 3 * frames;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command(CaptureCommand{}));
    audio::Buffer<float> input(1, frames), monitor(1, frames);
    midi::MidiBuffer midi;
    auto output = monitor.view();
    const auto process_at = [&](std::int64_t micros, std::uint32_t block) {
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(frames, host.time(micros), snapshot) == TransportError::None);
        REQUIRE(snapshot.range_count == 1);
        fill_absolute(input, block * frames);
        midi.clear();
        auto note = midi::MidiEvent::note_on(0, static_cast<std::uint8_t>(60 + block), 100);
        note.sample_offset = note_frame;
        midi.add(note);
        REQUIRE(engine.process(read_view(input), output, midi, snapshot) ==
                CaptureProcessResult::Ok);
        return snapshot;
    };

    const auto first = process_at(0, 0);
    const auto second = process_at(1'333, 1);
    const auto third = process_at(jitter ? 2'668 : 2'667, 2);
    if (jitter)
        REQUIRE(second.ranges[0].host_tick_end < third.ranges[0].host_tick_start);
    else
        REQUIRE(second.ranges[0].host_tick_end == third.ranges[0].host_tick_start);
    REQUIRE_FALSE(third.ranges[0].discontinuity);
    REQUIRE(third.playback_epoch == first.playback_epoch);
    if (seek) {
        REQUIRE(transport.seek({4 * kTicksPerQuarter}) == TransportError::None);
        const auto after_seek = process_at(4'000, 3);
        REQUIRE(after_seek.ranges[0].discontinuity);
        REQUIRE(after_seek.playback_epoch == third.playback_epoch + 1);
    }
    REQUIRE(engine.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    process_at(seek ? 5'333 : 4'000, seek ? 4 : 3);

    const auto events = drain(engine);
    REQUIRE(events.size() == (seek ? 4 : 3));
    REQUIRE(events.front().type == CaptureEventType::Started);
    if (seek) {
        REQUIRE(events[1].type == CaptureEventType::TakeCancelled);
        REQUIRE(events[1].frame_count == 3 * frames);
    }
    REQUIRE(events.back().type == CaptureEventType::Stopped);
    const auto& take = events[events.size() - 2];
    const auto kept_blocks = seek ? 1u : 3u;
    const auto first_block = seek ? 3u : 0u;
    REQUIRE(take.type == CaptureEventType::TakeCompleted);
    REQUIRE(take.frame_count == kept_blocks * frames);
    audio::Buffer<float> captured(1, kept_blocks * frames);
    REQUIRE(engine.copy_audio(take.take, captured.view()));
    for (std::uint32_t frame = 0; frame < kept_blocks * frames; ++frame)
        REQUIRE(captured.channel(0)[frame] == static_cast<float>(first_block * frames + frame));
    std::array<CapturedMidiEvent, 3> notes;
    std::size_t copied = 0;
    REQUIRE(engine.copy_midi(take.take, notes, copied));
    REQUIRE(copied == kept_blocks);
    for (std::size_t block = 0; block < copied; ++block) {
        CHECK(notes[block].take_frame == block * frames + note_frame);
        CHECK(notes[block].event.data()[1] == 60 + first_block + block);
    }
}

TEST_CASE("capture separates loop takes across a rounded host callback boundary",
          "[capture-host-continuity]") {
    constexpr std::uint32_t frames = 64;
    constexpr std::int32_t note_frame = 7;
    constexpr std::array<std::int64_t, 6> host_times{0, 1'333, 2'667, 4'000, 5'333, 6'667};
    const auto map = constant_map();
    RoundedHostClock host;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = frames,
                                    .loop = {true, {}, {9'408}},
                                    .tempo_sync_source = &host}) == TransportError::None);

    auto config = capture_config(frames, 2);
    config.maximum_take_frames = 2 * host_times.size() * frames;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    CaptureCommand start;
    start.session.loop_enabled = true;
    start.session.loop_end = {5 * frames};
    REQUIRE(engine.enqueue_command(start));
    audio::Buffer<float> input(1, frames), monitor(1, frames);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    for (std::uint32_t block = 0; block < host_times.size(); ++block) {
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(frames, host.time(host_times[block]), snapshot) ==
                TransportError::None);
        fill_absolute(input, block * frames);
        midi.clear();
        auto note = midi::MidiEvent::note_on(0, static_cast<std::uint8_t>(60 + block), 100);
        note.sample_offset = note_frame;
        midi.add(note);
        REQUIRE(engine.process(read_view(input), output, midi, snapshot) ==
                CaptureProcessResult::Ok);
    }
    REQUIRE(engine.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    TransportSnapshot stopped;
    REQUIRE(transport.begin_block(frames, host.time(8'000), stopped) == TransportError::None);
    REQUIRE(engine.process(read_view(input), output, midi, stopped) == CaptureProcessResult::Ok);

    const auto events = drain(engine);
    REQUIRE(events.size() == 4);
    REQUIRE(events.front().type == CaptureEventType::Started);
    REQUIRE(events.back().type == CaptureEventType::Stopped);
    for (std::uint32_t take_index = 0; take_index < 2; ++take_index) {
        const auto& take = events[take_index + 1];
        REQUIRE(take.type == CaptureEventType::TakeCompleted);
        const auto first_block = take_index * 5;
        const auto kept_blocks = take_index == 0 ? 5u : 1u;
        REQUIRE(take.frame_count == kept_blocks * frames);
        audio::Buffer<float> audio(1, take.frame_count);
        REQUIRE(engine.copy_audio(take.take, audio.view()));
        for (std::size_t frame = 0; frame < take.frame_count; ++frame)
            REQUIRE(audio.channel(0)[frame] == static_cast<float>(first_block * frames + frame));
        std::array<CapturedMidiEvent, 5> notes;
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(take.take, notes, copied));
        REQUIRE(copied == kept_blocks);
        for (std::size_t block = 0; block < copied; ++block) {
            CHECK(notes[block].take_frame == block * frames + note_frame);
            CHECK(notes[block].event.data()[1] == 60 + first_block + block);
        }
    }
}

TEST_CASE("capture cancels a take after rejecting an intervening host block",
          "[capture-missing-block]") {
    constexpr std::uint32_t frames = 64;
    constexpr std::int32_t note_frame = 7;
    constexpr std::array<std::int64_t, 4> host_times{0, 1'333, 2'667, 4'000};
    const bool reject_middle = GENERATE(false, true);
    CAPTURE(reject_middle);
    const auto map = constant_map();
    RoundedHostClock host;
    MasterTransport transport;
    MasterTransportConfig transport_config;
    transport_config.max_buffer_size = frames;
    transport_config.tempo_sync_source = &host;
    REQUIRE(transport.prepare(map, transport_config) == TransportError::None);

    auto config = capture_config(frames);
    config.maximum_take_frames = 3 * frames;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command(CaptureCommand{}));
    audio::Buffer<float> input(1, frames), monitor(1, frames);
    const audio::Buffer<float> short_input(1, frames - 1);
    midi::MidiBuffer midi;
    auto output = monitor.view();
    std::array<TransportSnapshot, 3> snapshots;
    for (std::uint32_t block = 0; block < snapshots.size(); ++block) {
        auto& snapshot = snapshots[block];
        REQUIRE(transport.begin_block(frames, host.time(host_times[block]), snapshot) ==
                TransportError::None);
        REQUIRE(snapshot.block_index == block);
        REQUIRE(snapshot.range_count == 1);
        REQUIRE(snapshot.ranges[0].host_beat_mapping);
        fill_absolute(input, block * frames);
        midi.clear();
        auto note = midi::MidiEvent::note_on(0, static_cast<std::uint8_t>(60 + block), 100);
        note.sample_offset = note_frame;
        midi.add(note);
        const bool reject = reject_middle && block == 1;
        test::ScopedRtProcessProbe probe;
        REQUIRE(engine.process(read_view(reject ? short_input : input), output, midi, snapshot) ==
                (reject ? CaptureProcessResult::InvalidBuffers : CaptureProcessResult::Ok));
        CHECK(probe.allocation_count() == 0);
    }
    REQUIRE_FALSE(snapshots[2].ranges[0].discontinuity);
    REQUIRE(snapshots[2].playback_epoch == snapshots[0].playback_epoch);
    REQUIRE(snapshots[2].ranges[0].loop_pass_index == snapshots[0].ranges[0].loop_pass_index);

    REQUIRE(engine.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    TransportSnapshot stopped;
    REQUIRE(transport.begin_block(frames, host.time(host_times.back()), stopped) ==
            TransportError::None);
    REQUIRE(engine.process(read_view(input), output, midi, stopped) == CaptureProcessResult::Ok);

    const auto events = drain(engine);
    REQUIRE(events.size() == (reject_middle ? 4 : 3));
    REQUIRE(events.front().type == CaptureEventType::Started);
    if (reject_middle) {
        REQUIRE(events[1].type == CaptureEventType::TakeCancelled);
        REQUIRE(events[1].frame_count == frames);
    }
    REQUIRE(events.back().type == CaptureEventType::Stopped);
    const auto& take = events[events.size() - 2];
    const auto kept_blocks = reject_middle ? 1u : 3u;
    const auto first_block = reject_middle ? 2u : 0u;
    REQUIRE(take.type == CaptureEventType::TakeCompleted);
    REQUIRE(take.placement_start == snapshots[first_block].ranges[0].timeline_sample_start);
    REQUIRE(take.frame_count == kept_blocks * frames);
    audio::Buffer<float> captured(1, kept_blocks * frames);
    REQUIRE(engine.copy_audio(take.take, captured.view()));
    for (std::uint32_t frame = 0; frame < kept_blocks * frames; ++frame)
        REQUIRE(captured.channel(0)[frame] == static_cast<float>(first_block * frames + frame));
    std::array<CapturedMidiEvent, 3> notes;
    std::size_t copied = 0;
    REQUIRE(engine.copy_midi(take.take, notes, copied));
    REQUIRE(copied == kept_blocks);
    for (std::size_t block = 0; block < copied; ++block) {
        CHECK(notes[block].take_frame == block * frames + note_frame);
        CHECK(notes[block].event.data()[1] == 60 + first_block + block);
    }
}

TEST_CASE("capture resolves callback gaps before applying Stop", "[capture-stop-continuity]") {
    constexpr std::uint32_t frames = 64;
    constexpr std::uint64_t sequence = 7;
    const bool reject_middle = GENERATE(false, true);
    CAPTURE(reject_middle);
    const auto map = constant_map();
    RoundedHostClock host;
    MasterTransport transport;
    MasterTransportConfig transport_config;
    transport_config.max_buffer_size = frames;
    transport_config.tempo_sync_source = &host;
    REQUIRE(transport.prepare(map, transport_config) == TransportError::None);

    CaptureEngine engine;
    REQUIRE(engine.prepare(capture_config(frames)));
    REQUIRE(engine.enqueue_command(CaptureCommand{.sequence = sequence}));
    audio::Buffer<float> input(1, frames), monitor(1, frames);
    const audio::Buffer<float> short_input(1, frames - 1);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    auto process = [&](std::uint32_t block, std::int64_t micros, bool reject) {
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(frames, host.time(micros), snapshot) == TransportError::None);
        REQUIRE(snapshot.block_index == block);
        REQUIRE(snapshot.range_count == 1);
        REQUIRE(snapshot.ranges[0].host_beat_mapping);
        if (block != 0)
            REQUIRE_FALSE(snapshot.ranges[0].discontinuity);
        fill_absolute(input, block * frames);
        auto note = midi::MidiEvent::note_on(0, static_cast<std::uint8_t>(60 + block), 100);
        note.sample_offset = 7;
        midi.clear();
        midi.add(note);
        REQUIRE(engine.process(read_view(reject ? short_input : input), output, midi, snapshot) ==
                (reject ? CaptureProcessResult::InvalidBuffers : CaptureProcessResult::Ok));
    };

    process(0, 0, false);
    process(1, 1'333, reject_middle);
    REQUIRE(engine.enqueue_command(
        CaptureCommand{.type = CaptureCommandType::Stop, .sequence = sequence}));
    process(2, 2'667, false);
    REQUIRE_FALSE(engine.recording());

    const auto events = drain(engine);
    REQUIRE(events.size() == 3);
    CHECK(events[0].type == CaptureEventType::Started);
    CHECK(events[2].type == CaptureEventType::Stopped);
    for (const auto& event : events)
        CHECK(event.sequence == sequence);
    const auto& take = events[1];
    if (reject_middle) {
        CHECK(take.type == CaptureEventType::TakeCancelled);
        CHECK(take.frame_count == frames);
        CHECK(engine.stats().completed_takes == 0);
    } else {
        REQUIRE(take.type == CaptureEventType::TakeCompleted);
        REQUIRE(take.frame_count == 2 * frames);
        audio::Buffer<float> captured(1, 2 * frames);
        REQUIRE(engine.copy_audio(take.take, captured.view()));
        for (std::uint32_t frame = 0; frame < 2 * frames; ++frame)
            CHECK(captured.channel(0)[frame] == static_cast<float>(frame));
        std::array<CapturedMidiEvent, 2> notes;
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(take.take, notes, copied));
        REQUIRE(copied == 2);
        CHECK(notes[0].take_frame == 7);
        CHECK(notes[0].event.data()[1] == 60);
        CHECK(notes[1].take_frame == frames + 7);
        CHECK(notes[1].event.data()[1] == 61);
        CHECK(engine.stats().completed_takes == 1);
    }
}

TEST_CASE("capture resolves tempo source refusals before applying queued Stop",
          "[capture-tempo-refusal]") {
    using Catch::Generators::table;
    const auto [scenario, source_error,
                expected_error] = GENERATE(table<const char*, TempoSyncError, TransportError>({
        {"continuous", TempoSyncError::None, TransportError::None},
        {"disabled", TempoSyncError::Disabled, TransportError::TempoSyncUnavailable},
        {"request refused", TempoSyncError::InvalidRequest, TransportError::InvalidTempoSyncState},
        {"state refused", TempoSyncError::InvalidState, TransportError::InvalidTempoSyncState},
        {"backend failure", TempoSyncError::BackendFailure, TransportError::TempoSyncUnavailable},
        {"invalid mapping", TempoSyncError::None, TransportError::InvalidTempoSyncState},
        {"out-of-domain beat", TempoSyncError::None, TransportError::InvalidTempoSyncState},
        {"timestamp overflow", TempoSyncError::None, TransportError::InvalidTempoSyncState},
        {"invalid frame count", TempoSyncError::None, TransportError::InvalidFrameCount},
    }));
    CAPTURE(scenario);
    constexpr std::uint64_t sequence = 7;
    const auto map = constant_map();
    RoundedHostClock host;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &host}) ==
            TransportError::None);

    CaptureEngine engine;
    REQUIRE(engine.prepare(capture_config(1)));
    REQUIRE(engine.enqueue_command(CaptureCommand{.sequence = sequence}));
    audio::Buffer<float> input(1, 1), monitor(1, 1);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    TransportSnapshot snapshot;
    const auto process = [&](int frame) {
        input.channel(0)[0] = static_cast<float>(frame + 1);
        midi.clear();
        midi.add(midi::MidiEvent::note_on(0, static_cast<std::uint8_t>(60 + frame), 100));
        REQUIRE(engine.process(read_view(input), output, midi, snapshot) ==
                CaptureProcessResult::Ok);
    };

    REQUIRE(transport.begin_block(1, host.time(0), snapshot) == TransportError::None);
    REQUIRE(snapshot.block_index == 0);
    process(0);
    REQUIRE(engine.recording());
    const auto first_playhead = transport.playhead();

    host.error = source_error;
    const std::string_view refusal{scenario};
    if (refusal == "invalid mapping")
        host.state_override = TempoSyncBlockState{.tempo_bpm = 120.0, .is_playing = true};
    if (refusal == "out-of-domain beat")
        host.state_override = TempoSyncBlockState{
            .tempo_bpm = 120.0, .beat_start = 1.0e20, .beat_end = 1.1e20, .is_playing = true};
    const auto host_time =
        refusal == "timestamp overflow" ? std::numeric_limits<std::int64_t>::max() : 21;
    const auto frames = refusal == "invalid frame count" ? 2u : 1u;
    REQUIRE(transport.begin_block(frames, host.time(host_time), snapshot) == expected_error);
    const bool interrupted = expected_error != TransportError::None;
    if (interrupted)
        CHECK(transport.playhead() == first_playhead);
    else
        process(1);

    REQUIRE(engine.enqueue_command(
        CaptureCommand{.type = CaptureCommandType::Stop, .sequence = sequence}));
    host.error = TempoSyncError::None;
    host.state_override.reset();
    REQUIRE(transport.begin_block(1, host.time(42), snapshot) == TransportError::None);
    CHECK(snapshot.block_index == 2);
    CHECK(snapshot.is_playing);
    CHECK(snapshot.playback_epoch == first_playhead.playback_epoch);
    CHECK_FALSE(snapshot.reset_requested);
    CHECK_FALSE(snapshot.ranges[0].discontinuity);
    process(2);
    CHECK_FALSE(engine.recording());

    const auto events = drain(engine);
    REQUIRE(events.size() == 3);
    CHECK(events[0].type == CaptureEventType::Started);
    CHECK(events[2].type == CaptureEventType::Stopped);
    for (const auto& event : events)
        CHECK(event.sequence == sequence);
    const auto& take = events[1];
    if (interrupted) {
        CHECK(take.type == CaptureEventType::TakeCancelled);
        CHECK(take.frame_count == 1);
        CHECK(engine.stats().completed_takes == 0);
        audio::Buffer<float> cancelled(1, 1);
        CHECK_FALSE(engine.copy_audio(take.take, cancelled.view()));
    } else {
        REQUIRE(take.type == CaptureEventType::TakeCompleted);
        REQUIRE(take.frame_count == 2);
        audio::Buffer<float> captured(1, 2);
        REQUIRE(engine.copy_audio(take.take, captured.view()));
        CHECK(captured.channel(0)[0] == 1.0f);
        CHECK(captured.channel(0)[1] == 2.0f);
        std::array<CapturedMidiEvent, 2> notes;
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(take.take, notes, copied));
        REQUIRE(copied == 2);
        CHECK(notes[0].take_frame == 0);
        CHECK(notes[0].event.data()[1] == 60);
        CHECK(notes[1].take_frame == 1);
        CHECK(notes[1].event.data()[1] == 61);
        CHECK(engine.stats().completed_takes == 1);
    }
}

TEST_CASE("capture resolves rejected host tokens before applying queued Stop",
          "[capture-host-token-refusal]") {
    enum class Token { Missing, Default, Foreign };
    const auto token = GENERATE(Token::Missing, Token::Default, Token::Foreign);
    const bool retry = GENERATE(false, true);
    const auto sample_rate = GENERATE(48'000u, 768'000u);
    const auto priming_frames = GENERATE(1u, 2u, 3u);
    const auto host_micros = [sample_rate](std::uint32_t frame) {
        return static_cast<std::int64_t>(frame * 1'000'000ull / sample_rate);
    };
    CAPTURE(static_cast<int>(token), retry, sample_rate, priming_frames);

    const auto map = require_compiled_tempo_map(std::array{TempoPoint{{0}, 120.0}},
                                                RationalRate{sample_rate, 1});
    RoundedHostClock host, foreign_host;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &host}) ==
            TransportError::None);
    CaptureEngine engine;
    auto config = capture_config(1);
    config.sample_rate = map.sample_rate();
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command(CaptureCommand{}));
    audio::Buffer<float> input(1, 1), monitor(1, 1);
    auto output = monitor.view();
    TransportSnapshot snapshot;
    const auto sample_at = [](std::uint32_t frame) {
        return 0.125f * static_cast<float>(frame + 1);
    };
    const auto process = [&](std::uint32_t frame) {
        input.channel(0)[0] = sample_at(frame);
        midi::MidiBuffer midi;
        midi.add(midi::MidiEvent::note_on(0, static_cast<std::uint8_t>(60 + frame), 100));
        REQUIRE(engine.process(read_view(input), output, midi, snapshot) ==
                CaptureProcessResult::Ok);
    };

    // These timestamps certify continuity across each successful retry.
    for (std::uint32_t frame = 0; frame < priming_frames; ++frame) {
        REQUIRE(transport.begin_block(1, host.time(host_micros(frame)), snapshot) ==
                TransportError::None);
        REQUIRE(snapshot.block_index == frame);
        process(frame);
    }
    REQUIRE(engine.recording());
    const auto previous_playhead = transport.playhead();

    const auto refuse = [&] {
        if (token == Token::Missing)
            return transport.begin_block(1, snapshot);
        const auto bad_time = token == Token::Foreign
                                  ? foreign_host.time(host_micros(priming_frames + 1))
                                  : TempoSyncHostTime{};
        return transport.begin_block(1, bad_time, snapshot);
    };
    REQUIRE(refuse() == TransportError::TempoSyncHostTimeRequired);
    REQUIRE(refuse() == TransportError::TempoSyncHostTimeRequired);
    CHECK(transport.playhead() == previous_playhead);
    CHECK(snapshot.block_index == priming_frames - 1);
    const bool complete = retry;
    if (retry) {
        REQUIRE(transport.begin_block(1, host.time(host_micros(priming_frames)), snapshot) ==
                TransportError::None);
        CHECK(snapshot.block_index == priming_frames);
        process(priming_frames);
    }

    REQUIRE(engine.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    REQUIRE(transport.begin_block(1, host.time(host_micros(priming_frames + 1)), snapshot) ==
            TransportError::None);
    CHECK(snapshot.block_index == priming_frames + 1);
    CHECK(snapshot.is_playing);
    CHECK(snapshot.playback_epoch == previous_playhead.playback_epoch);
    CHECK_FALSE(snapshot.reset_requested);
    CHECK_FALSE(snapshot.ranges[0].discontinuity);
    process(priming_frames + 1);

    const auto events = drain(engine);
    REQUIRE(events.size() == 3);
    CHECK(events[0].type == CaptureEventType::Started);
    CHECK(events.back().type == CaptureEventType::Stopped);
    CHECK_FALSE(engine.recording());
    const auto& take = events[1];
    const auto take_frames = complete ? priming_frames + 1 : priming_frames;
    CHECK(take.type ==
          (complete ? CaptureEventType::TakeCompleted : CaptureEventType::TakeCancelled));
    CHECK(take.frame_count == take_frames);
    CHECK(engine.stats().completed_takes == (retry ? 1u : 0u));
    audio::Buffer<float> captured(1, take_frames);
    std::array<CapturedMidiEvent, 4> notes;
    std::size_t copied = 0;
    CHECK(engine.copy_audio(take.take, captured.view()) == complete);
    CHECK(engine.copy_midi(take.take, notes, copied) == complete);
    if (complete) {
        REQUIRE(copied == take_frames);
        for (std::uint32_t frame = 0; frame < take_frames; ++frame) {
            CHECK(captured.channel(0)[frame] == sample_at(frame));
            CHECK(notes[frame].take_frame == frame);
            CHECK(notes[frame].event.data()[1] == 60 + frame);
        }
    }
}

TEST_CASE("host token refusals stay local to an eligible callback",
          "[capture-host-token-isolation]") {
    const auto map = constant_map();
    RoundedHostClock host, other_host;
    MasterTransport transport, other_transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &host}) ==
            TransportError::None);
    REQUIRE(
        other_transport.prepare(map, {.max_buffer_size = 1, .tempo_sync_source = &other_host}) ==
        TransportError::None);

    TransportSnapshot snapshot, other_snapshot;
    REQUIRE(transport.begin_block(1, host.time(0), snapshot) == TransportError::None);
    REQUIRE(other_transport.begin_block(1, other_host.time(0), other_snapshot) ==
            TransportError::None);
    const auto other_playhead = other_transport.playhead();
    const auto other_token = other_host.time(21);
    SECTION("another source still owns its token") {
        const auto later_other_token = other_host.time(42);
        REQUIRE(transport.begin_block(1, later_other_token, snapshot) ==
                TransportError::TempoSyncHostTimeRequired);
        REQUIRE(other_transport.begin_block(1, other_token, other_snapshot) ==
                TransportError::None);
        CHECK(other_snapshot.block_index == 1);
        REQUIRE(transport.begin_block(1, host.time(42), snapshot) == TransportError::None);
        CHECK(snapshot.block_index == 2);
    }
    SECTION("an invalid frame count cannot interrupt capture") {
        REQUIRE(transport.begin_block(0, other_token, snapshot) ==
                TransportError::TempoSyncHostTimeRequired);
        REQUIRE(transport.begin_block(2, TempoSyncHostTime{}, snapshot) ==
                TransportError::TempoSyncHostTimeRequired);
        REQUIRE(transport.begin_block(1, host.time(21), snapshot) == TransportError::None);
        CHECK(snapshot.block_index == 1);
        CHECK(other_transport.playhead() == other_playhead);
    }
    SECTION("a refusal inside a valid callback cannot count as a skipped callback") {
        host.reenter_transport = &transport;
        host.reenter_token = other_token;
        REQUIRE(transport.begin_block(1, host.time(21), snapshot) == TransportError::None);
        CHECK(host.reenter_result == TransportError::TempoSyncHostTimeRequired);
        CHECK(snapshot.block_index == 1);
        REQUIRE(transport.begin_block(1, host.time(42), snapshot) == TransportError::None);
        CHECK(snapshot.block_index == 2);
        CHECK(other_transport.playhead() == other_playhead);
    }
    SECTION("the token of the in-flight callback cannot reenter it") {
        host.reenter_transport = &transport;
        host.reenter_token = host.time(21);
        REQUIRE(transport.begin_block(1, host.reenter_token, snapshot) == TransportError::None);
        CHECK(host.reenter_result == TransportError::InvalidTempoSyncState);
        CHECK(snapshot.block_index == 1);
    }
}

TEST_CASE("capture preserves host loop takes and cancels a seeked take", "[capture-host-punch]") {
    const auto map =
        require_compiled_tempo_map(std::array{TempoPoint{{0}, 60.0}}, RationalRate{44'100, 1});
    auto config = capture_config(257, 2);
    config.sample_rate = map.sample_rate();
    config.maximum_take_frames = 512;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    CaptureCommand start;
    start.session.loop_enabled = true;
    start.session.loop_end = {512};
    REQUIRE(engine.enqueue_command(start));
    audio::Buffer<float> input(1, 257), monitor(1, 257);
    midi::MidiBuffer midi;
    auto output = monitor.view();
    fill_absolute(input, 0);
    REQUIRE(engine.process(read_view(input), output, midi, host_capture_block(map, 0, 239, 32.0)) ==
            CaptureProcessResult::Ok);
    auto wrapped = host_capture_block(map, 239, 17, 32.0, 1);
    wrapped.frame_count = 257;
    wrapped.range_count = 2;
    wrapped.ranges[1] = host_capture_block(map, 0, 240, 32.0).ranges[0];
    wrapped.ranges[1].sample_offset = 17;
    wrapped.ranges[1].discontinuity = true;
    wrapped.ranges[1].loop_pass_index = 1;
    fill_absolute(input, 239);
    REQUIRE(engine.process(read_view(input), output, midi, wrapped) == CaptureProcessResult::Ok);

    auto seeked = host_capture_block(map, 32, 17, 32.0, 2);
    seeked.playback_epoch = 1;
    seeked.ranges[0].playback_epoch = 1;
    seeked.ranges[0].discontinuity = true;
    fill_absolute(input, 1'000);
    REQUIRE(engine.process(read_view(input), output, midi, seeked) == CaptureProcessResult::Ok);
    CaptureCommand stop;
    stop.type = CaptureCommandType::Stop;
    REQUIRE(engine.enqueue_command(stop));
    REQUIRE(engine.process(read_view(input), output, midi,
                           host_capture_block(map, 49, 17, 32.0, 3)) == CaptureProcessResult::Ok);

    const auto events = drain(engine);
    REQUIRE(events.size() == 5);
    CHECK(events[0].type == CaptureEventType::Started);
    REQUIRE(events[1].type == CaptureEventType::TakeCompleted);
    REQUIRE(events[1].frame_count == 256);
    CHECK(events[2].type == CaptureEventType::TakeCancelled);
    CHECK(events[2].frame_count == 240);
    REQUIRE(events[3].type == CaptureEventType::TakeCompleted);
    REQUIRE(events[3].frame_count == 17);
    CHECK(events[3].placement_start == SamplePosition{64});
    CHECK(events[4].type == CaptureEventType::Stopped);
    CHECK(engine.stats().completed_takes == 2);
    CHECK(engine.stats().capacity_failures == 0);
    audio::Buffer<float> captured(1, 256);
    REQUIRE(engine.copy_audio(events[1].take, captured.view()));
    for (std::uint32_t frame = 0; frame < 256; ++frame)
        REQUIRE(captured.channel(0)[frame] == static_cast<float>(frame));
    REQUIRE(engine.copy_audio(events[3].take, captured.view()));
    for (std::uint32_t frame = 0; frame < 17; ++frame)
        REQUIRE(captured.channel(0)[frame] == static_cast<float>(1'000 + frame));
}

TEST_CASE("capture refuses imprecise host timing without losing an active take",
          "[capture-host-punch]") {
    const auto map = constant_map();
    CaptureEngine engine;
    REQUIRE(engine.prepare(capture_config()));
    REQUIRE(engine.enqueue_command(CaptureCommand{}));
    audio::Buffer<float> input(1, 32), monitor(1, 32);
    midi::MidiBuffer midi;
    auto output = monitor.view();
    REQUIRE(engine.process(read_view(input), output, midi, host_capture_block(map, 0, 32, 29.4)) ==
            CaptureProcessResult::Ok);
    const auto retry = host_capture_block(map, 32, 32, 29.4, 1);
    auto imprecise = retry;
    imprecise.ranges[0].has_precise_host_ticks = false;
    REQUIRE(engine.process(read_view(input), output, midi, imprecise) ==
            CaptureProcessResult::InvalidTransport);
    REQUIRE(engine.process(read_view(input), output, midi, retry) == CaptureProcessResult::Ok);
    CaptureCommand stop;
    stop.type = CaptureCommandType::Stop;
    REQUIRE(engine.enqueue_command(stop));
    REQUIRE(engine.process(read_view(input), output, midi,
                           host_capture_block(map, 64, 32, 29.4, 2)) == CaptureProcessResult::Ok);
    const auto events = drain(engine);
    REQUIRE(events.size() == 3);
    CHECK(events[0].type == CaptureEventType::Started);
    CHECK(events[1].type == CaptureEventType::TakeCompleted);
    CHECK(events[1].frame_count == 64);
    CHECK(events[2].type == CaptureEventType::Stopped);
}

TEST_CASE("capture engine applies punch boundaries sample-exactly without RT allocation") {
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 32);
    CaptureEngine engine;
    REQUIRE(engine.prepare(capture_config()));

    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.sequence = 7;
    start.session.punch_in = {10};
    start.session.has_punch_out = true;
    start.session.punch_out = {50};
    REQUIRE(engine.enqueue_command(start));

    audio::Buffer<float> input(1, 32);
    audio::Buffer<float> output(1, 32);
    midi::MidiBuffer midi;
    midi.reserve(4);
    midi.set_realtime_capacity_limit(true);

    fill_absolute(input, 0);
    midi.add([] {
        auto event = midi::MidiEvent::note_on(0, 60, 100);
        event.sample_offset = 12;
        return event;
    }());
    auto first = next_block(transport, 32);
    std::size_t allocations = 0;
    {
        test::ScopedRtProcessProbe probe;
        auto output_view = output.view();
        REQUIRE(engine.process(read_view(input), output_view, midi, first) ==
                CaptureProcessResult::Ok);
        allocations = probe.allocation_count();
    }
    REQUIRE(allocations == 0);
    REQUIRE(
        std::equal(output.channel(0).begin(), output.channel(0).end(), input.channel(0).begin()));
    REQUIRE(engine.input_peak(0) == 31.0f);

    fill_absolute(input, 32);
    output.clear();
    midi.clear();
    midi.add([] {
        auto event = midi::MidiEvent::note_off(0, 60);
        event.sample_offset = 5;
        return event;
    }());
    auto second = next_block(transport, 32);
    {
        test::ScopedRtProcessProbe probe;
        auto output_view = output.view();
        REQUIRE(engine.process(read_view(input), output_view, midi, second) ==
                CaptureProcessResult::Ok);
        allocations = probe.allocation_count();
    }
    REQUIRE(allocations == 0);

    const auto events = drain(engine);
    REQUIRE(events.size() == 2);
    REQUIRE(events[0].type == CaptureEventType::Started);
    REQUIRE(events[1].type == CaptureEventType::TakeCompleted);
    REQUIRE(events[1].placement_start == SamplePosition{10});
    REQUIRE(events[1].frame_count == 40);
    REQUIRE(events[1].midi_event_count == 2);

    audio::Buffer<float> captured(1, 40);
    REQUIRE(engine.copy_audio(events[1].take, captured.view()));
    for (std::size_t frame = 0; frame < 40; ++frame)
        REQUIRE(captured.channel(0)[frame] == static_cast<float>(frame + 10));

    std::array<CapturedMidiEvent, 2> captured_midi;
    std::size_t midi_count = 0;
    REQUIRE(engine.copy_midi(events[1].take, captured_midi, midi_count));
    REQUIRE(midi_count == 2);
    REQUIRE(captured_midi[0].take_frame == 2);
    REQUIRE(captured_midi[0].event.is_note_on());
    REQUIRE(captured_midi[1].take_frame == 27);
    REQUIRE(captured_midi[1].event.is_note_off());
}

TEST_CASE("capture engine accumulates one immutable take per loop pass") {
    const auto map = constant_map();
    const auto loop_end = map.samples_to_ticks({16});
    MasterTransport transport;
    prepare_transport(transport, map, 16, {true, {}, loop_end});
    CaptureEngine engine;
    REQUIRE(engine.prepare(capture_config(16, 3)));

    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.sequence = 8;
    start.session.punch_in = {0};
    start.session.has_punch_out = true;
    start.session.punch_out = {16};
    start.session.loop_enabled = true;
    start.session.loop_start = {0};
    start.session.loop_end = {16};
    REQUIRE(engine.enqueue_command(start));

    audio::Buffer<float> input(1, 16);
    audio::Buffer<float> output(1, 16);
    midi::MidiBuffer midi;
    std::fill(input.channel(0).begin(), input.channel(0).end(), 1.0f);
    auto first = next_block(transport, 16);
    auto output_view = output.view();
    REQUIRE(engine.process(read_view(input), output_view, midi, first) == CaptureProcessResult::Ok);

    std::fill(input.channel(0).begin(), input.channel(0).end(), 2.0f);
    output.clear();
    auto second = next_block(transport, 16);
    output_view = output.view();
    REQUIRE(engine.process(read_view(input), output_view, midi, second) ==
            CaptureProcessResult::Ok);

    const auto events = drain(engine);
    REQUIRE(events.size() == 3);
    REQUIRE(events[0].type == CaptureEventType::Started);
    REQUIRE(events[1].type == CaptureEventType::TakeCompleted);
    REQUIRE(events[2].type == CaptureEventType::TakeCompleted);
    REQUIRE(events[1].take != events[2].take);
    REQUIRE(events[1].frame_count == 16);
    REQUIRE(events[2].frame_count == 16);

    audio::Buffer<float> captured(1, 16);
    REQUIRE(engine.copy_audio(events[1].take, captured.view()));
    REQUIRE(std::all_of(captured.channel(0).begin(), captured.channel(0).end(),
                        [](float sample) { return sample == 1.0f; }));
    REQUIRE(engine.copy_audio(events[2].take, captured.view()));
    REQUIRE(std::all_of(captured.channel(0).begin(), captured.channel(0).end(),
                        [](float sample) { return sample == 2.0f; }));
}

TEST_CASE("capture engine drains delayed audio and MIDI after a short recording") {
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 8);
    auto config = capture_config(8);
    config.placement_delay_frames = 10;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Start}));
    audio::Buffer<float> input(1, 8);
    audio::Buffer<float> output(1, 8);
    auto output_view = output.view();
    midi::MidiBuffer midi;
    const auto process = [&](std::uint32_t frames) {
        const auto snapshot = next_block(transport, frames);
        std::size_t allocations = 0;
        {
            test::ScopedRtProcessProbe probe;
            REQUIRE(engine.process(read_view(input), output_view, midi, snapshot) ==
                    CaptureProcessResult::Ok);
            allocations = probe.allocation_count();
        }
        REQUIRE(allocations == 0);
    };

    fill_absolute(input, -10);
    process(4);
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop}));
    REQUIRE(transport.set_playing(false) == TransportError::None);
    fill_absolute(input, -6);
    process(4);
    REQUIRE(engine.recording());
    fill_absolute(input, -2);
    auto note = midi::MidiEvent::note_on(0, 60, 100);
    note.sample_offset = 3;
    midi.add(note);
    process(6);
    REQUIRE_FALSE(engine.recording());

    const auto events = drain(engine);
    REQUIRE(events.size() == 3);
    REQUIRE(events[1].type == CaptureEventType::TakeCompleted);
    REQUIRE(events[1].placement_start == SamplePosition{0});
    REQUIRE(events[1].frame_count == 4);
    REQUIRE(events[2].type == CaptureEventType::Stopped);
    audio::Buffer<float> captured(1, 4);
    REQUIRE(engine.copy_audio(events[1].take, captured.view()));
    for (std::size_t frame = 0; frame < 4; ++frame)
        REQUIRE(captured.channel(0)[frame] == static_cast<float>(frame));
    std::array<CapturedMidiEvent, 1> captured_midi;
    std::size_t copied = 0;
    REQUIRE(engine.copy_midi(events[1].take, captured_midi, copied));
    REQUIRE(copied == 1);
    REQUIRE(captured_midi[0].event.is_note_on());
    REQUIRE(captured_midi[0].take_frame == 1);
}

TEST_CASE("capture engine finalizes a fractional host-loop pass at its explicit wrap") {
    const auto map = constant_map();
    CaptureEngine engine;
    auto config = capture_config(101, 2);
    config.maximum_take_frames = 202;
    REQUIRE(engine.prepare(std::move(config)));

    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.sequence = 9;
    start.session.loop_enabled = true;
    start.session.loop_start = {0};
    start.session.loop_end = {100};
    REQUIRE(engine.enqueue_command(start));

    audio::Buffer<float> input(1, 101);
    audio::Buffer<float> output(1, 101);
    midi::MidiBuffer midi;
    TransportSnapshot before_wrap;
    before_wrap.tempo_map = &map;
    before_wrap.sample_rate = map.sample_rate();
    before_wrap.frame_count = 101;
    before_wrap.is_playing = true;
    before_wrap.range_count = 1;
    before_wrap.ranges[0].frame_count = 101;
    before_wrap.ranges[0].timeline_sample_start = {0};
    before_wrap.ranges[0].timeline_tick_end = {2'940};
    before_wrap.ranges[0].host_beat_mapping = true;
    before_wrap.ranges[0].has_precise_host_ticks = true;
    before_wrap.ranges[0].host_tick_end = 2'940.0;
    before_wrap.ranges[0].host_ticks_per_frame = 2'940.0 / 101;
    auto output_view = output.view();
    REQUIRE(engine.process(read_view(input), output_view, midi, before_wrap) ==
            CaptureProcessResult::Ok);

    TransportSnapshot after_wrap = before_wrap;
    after_wrap.block_index = 1;
    after_wrap.ranges[0].frame_count = 1;
    after_wrap.frame_count = 1;
    after_wrap.ranges[0].timeline_sample_start = {0};
    after_wrap.ranges[0].timeline_tick_end = {29};
    after_wrap.ranges[0].host_tick_end = after_wrap.ranges[0].host_ticks_per_frame;
    after_wrap.ranges[0].discontinuity = true;
    after_wrap.ranges[0].loop_pass_index = 1;
    output_view = output.view();
    REQUIRE(engine.process(read_view(input), output_view, midi, after_wrap) ==
            CaptureProcessResult::Ok);

    const auto events = drain(engine);
    REQUIRE(events.size() == 2);
    REQUIRE(events[0].type == CaptureEventType::Started);
    REQUIRE(events[1].type == CaptureEventType::TakeCompleted);
    REQUIRE(events[1].frame_count == 101);
}

TEST_CASE("capture metronome renders during count-in before punch capture") {
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 16);
    auto config = capture_config(16);
    config.tracks[0].monitor = false;
    CaptureEngine engine;
    REQUIRE(engine.prepare(std::move(config)));

    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.sequence = 9;
    start.session.count_in_start = {0};
    start.session.punch_in = {16};
    start.session.metronome_enabled = true;
    start.session.metronome_level = 0.5f;
    REQUIRE(engine.enqueue_command(start));

    audio::Buffer<float> input(1, 16);
    audio::Buffer<float> output(1, 16);
    midi::MidiBuffer midi;
    auto block = next_block(transport, 16);
    auto output_view = output.view();
    REQUIRE(engine.process(read_view(input), output_view, midi, block) == CaptureProcessResult::Ok);
    REQUIRE(output.channel(0)[0] == 0.5f);
    REQUIRE(std::all_of(output.channel(0).begin() + 1, output.channel(0).end(),
                        [](float sample) { return sample == 0.0f; }));
    REQUIRE(drain(engine).size() == 1);
}

TEST_CASE("capture metronome projects ticks through host beat mapping") {
    const auto map = constant_map();
    auto config = capture_config(4'800);
    config.maximum_take_frames = 4'800;
    config.tracks[0].monitor = false;
    CaptureEngine engine;
    REQUIRE(engine.prepare(std::move(config)));

    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.sequence = 10;
    start.session.metronome_enabled = true;
    start.session.metronome_interval = {kTicksPerQuarter / 24};
    start.session.metronome_level = 0.5f;
    REQUIRE(engine.enqueue_command(start));

    TransportSnapshot transport;
    transport.tempo_map = &map;
    transport.sample_rate = map.sample_rate();
    transport.frame_count = 4'800;
    transport.range_count = 1;
    transport.is_playing = true;
    transport.ranges[0].frame_count = 4'800;
    transport.ranges[0].timeline_tick_start = {0};
    transport.ranges[0].timeline_tick_end = {kTicksPerQuarter / 10};
    transport.ranges[0].host_beat_mapping = true;
    transport.ranges[0].host_tick_start = 0.0;
    transport.ranges[0].host_tick_end = static_cast<double>(kTicksPerQuarter) / 10.0;
    transport.ranges[0].has_precise_host_ticks = true;

    audio::Buffer<float> input(1, 4'800);
    audio::Buffer<float> output(1, 4'800);
    midi::MidiBuffer midi;
    auto output_view = output.view();
    REQUIRE(engine.process(read_view(input), output_view, midi, transport) ==
            CaptureProcessResult::Ok);
    REQUIRE(output.channel(0)[0] == 0.5f);
    REQUIRE(output.channel(0)[2'000] == 0.5f);
    REQUIRE(output.channel(0)[4'000] == 0.5f);
    REQUIRE(output.channel(0)[1'000] == 0.0f);
    REQUIRE(output.channel(0)[3'000] == 0.0f);
}

TEST_CASE("capture metronome excludes a rounded click before the precise host start") {
    const auto map = constant_map();
    TransportSnapshot transport;
    transport.frame_count = 100;
    transport.range_count = 1;
    auto& range = transport.ranges[0];
    range.frame_count = 100;
    range.timeline_tick_start = {0};
    range.timeline_tick_end = {10};
    range.host_beat_mapping = true;
    range.host_tick_start = 0.25;
    range.host_tick_end = 9.75;
    range.has_precise_host_ticks = true;

    CaptureSession session;
    session.metronome_interval = {10};
    const auto output = render_metronome_snapshot(map, transport, session);
    REQUIRE(std::all_of(output.begin(), output.end(), [](float sample) { return sample == 0.0f; }));
}

TEST_CASE("capture metronome includes a click before the precise host end") {
    const auto map = constant_map();
    TransportSnapshot transport;
    transport.frame_count = 100;
    transport.range_count = 1;
    auto& range = transport.ranges[0];
    range.frame_count = 100;
    range.timeline_tick_start = {0};
    range.timeline_tick_end = {10};
    range.host_beat_mapping = true;
    range.host_tick_start = 0.25;
    range.host_tick_end = 10.25;
    range.has_precise_host_ticks = true;

    CaptureSession session;
    session.metronome_interval = {10};
    const auto output = render_metronome_snapshot(map, transport, session);
    REQUIRE(std::count(output.begin(), output.end(), 0.5f) == 1);
    REQUIRE(output[97] == 0.5f);
}

TEST_CASE("capture metronome uses precise host endpoints across a loop boundary") {
    const auto map = constant_map();
    TransportSnapshot transport;
    transport.frame_count = 200;
    transport.range_count = 2;
    auto& before_wrap = transport.ranges[0];
    before_wrap.frame_count = 100;
    before_wrap.timeline_tick_start = {10};
    before_wrap.timeline_tick_end = {20};
    before_wrap.host_beat_mapping = true;
    before_wrap.host_tick_start = 10.25;
    before_wrap.host_tick_end = 19.75;
    before_wrap.has_precise_host_ticks = true;
    auto& after_wrap = transport.ranges[1];
    after_wrap.sample_offset = 100;
    after_wrap.frame_count = 100;
    after_wrap.timeline_sample_start = {0};
    after_wrap.timeline_tick_start = {0};
    after_wrap.timeline_tick_end = {10};
    after_wrap.discontinuity = true;
    after_wrap.host_beat_mapping = true;
    after_wrap.host_tick_start = 0.25;
    after_wrap.host_tick_end = 10.25;
    after_wrap.has_precise_host_ticks = true;

    CaptureSession session;
    session.loop_enabled = true;
    session.loop_start = {0};
    session.loop_end = {100};
    session.metronome_interval = {10};
    const auto output = render_metronome_snapshot(map, transport, session);
    REQUIRE(std::count(output.begin(), output.end(), 0.5f) == 1);
    REQUIRE(output[100] == 0.0f);
    REQUIRE(output[197] == 0.5f);
}

TEST_CASE("capture defers command queue refills to the next block", "[capture-command-budget]") {
    const auto queued = GENERATE(std::size_t{1}, CaptureEngine::kCommandQueueCapacity);
    CAPTURE(queued);
    CaptureEngine engine;
    REQUIRE(engine.prepare(capture_config()));
    auto enqueue_stop = [&](std::uint64_t sequence) {
        REQUIRE(engine.enqueue_command(
            CaptureCommand{.type = CaptureCommandType::Stop, .sequence = sequence}));
    };
    for (std::size_t index = 0; index < queued; ++index)
        enqueue_stop(index + 1);

    // Interleave a producer refill after the first pop without scheduling races.
    CaptureEngineTestAccess::drain_with_refill(engine, [&](const CaptureCommand& command) {
        if (command.sequence == 1)
            enqueue_stop(queued + 1);
    });
    const auto first = drain(engine);
    REQUIRE(first.size() == queued);
    for (std::size_t index = 0; index < queued; ++index) {
        CHECK(first[index].type == CaptureEventType::CommandRejected);
        CHECK(first[index].sequence == index + 1);
    }

    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 32);
    audio::Buffer<float> input(1, 32), monitor(1, 32);
    auto output = monitor.view();
    const midi::MidiBuffer midi;
    REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, 32)) ==
            CaptureProcessResult::Ok);
    const auto second = drain(engine);
    REQUIRE(second.size() == 1);
    CHECK(second[0].type == CaptureEventType::CommandRejected);
    CHECK(second[0].sequence == queued + 1);
    CHECK(engine.stats().dropped_commands == 0);
}

TEST_CASE("capture validates MIDI block size before consuming commands",
          "[capture-midi-work-limit]") {
    constexpr std::uint32_t frames = 32;
    constexpr auto limit = CaptureEngine::kMaximumMidiEventsPerBlock;
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, frames);
    CaptureEngine engine;
    REQUIRE(engine.prepare(capture_config()));
    REQUIRE(engine.enqueue_command(CaptureCommand{}));
    audio::Buffer<float> input(1, frames), monitor(1, frames);
    auto output = monitor.view();
    const auto first = next_block(transport, frames);
    midi::MidiBuffer midi;
    midi.reserve(limit + 1);
    auto valid = midi::MidiEvent::note_on(0, 60, 100);
    valid.sample_offset = 7;
    auto past_end = valid;
    past_end.sample_offset = frames;
    auto fill = [&](std::size_t count) {
        midi.clear();
        for (std::size_t index = 1; index < count; ++index)
            midi.add(past_end);
        midi.add(valid);
    };

    fill(limit + 1);
    REQUIRE(engine.process(read_view(input), output, midi, first) ==
            CaptureProcessResult::InvalidBuffers);
    CHECK_FALSE(engine.recording());
    CHECK(drain(engine).empty());
    fill(limit);
    REQUIRE(engine.process(read_view(input), output, midi, first) == CaptureProcessResult::Ok);
    REQUIRE(engine.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, frames)) ==
            CaptureProcessResult::Ok);

    const auto events = drain(engine);
    REQUIRE(events.size() == 3);
    CHECK(events[0].type == CaptureEventType::Started);
    REQUIRE(events[1].type == CaptureEventType::TakeCompleted);
    CHECK(events[1].midi_event_count == 1);
    CHECK(events[2].type == CaptureEventType::Stopped);
    std::array<CapturedMidiEvent, 1> notes;
    std::size_t copied = 0;
    REQUIRE(engine.copy_midi(events[1].take, notes, copied));
    REQUIRE(copied == 1);
    CHECK(notes[0].take_frame == 7);
    CHECK(notes[0].event.data()[1] == 60);
}

TEST_CASE("capture reports only the first in-window MIDI overflow", "[capture-midi-overflow]") {
    constexpr std::uint32_t frames = 32;
    auto config = capture_config();
    config.midi_events_per_take = 1;
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, frames);
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command(CaptureCommand{}));
    audio::Buffer<float> input(1, frames), monitor(1, frames);
    auto output = monitor.view();
    auto kept = midi::MidiEvent::note_on(0, 60, 100);
    kept.sample_offset = 7;
    auto outside = kept;
    outside.sample_offset = frames;
    auto lost = midi::MidiEvent::note_on(0, 61, 100);
    lost.sample_offset = 11;
    midi::MidiBuffer midi;
    midi.add(kept);
    midi.add(outside);
    REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, frames)) ==
            CaptureProcessResult::Ok);
    const auto started = drain(engine);
    REQUIRE(started.size() == 1);
    CHECK(started[0].type == CaptureEventType::Started);

    midi.clear();
    midi.add(outside);
    midi.add(lost);
    midi.add(lost);
    REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, frames)) ==
            CaptureProcessResult::Ok);
    const auto overflow = drain(engine);
    REQUIRE(overflow.size() == 1);
    CHECK(overflow[0].type == CaptureEventType::MidiCapacityExceeded);
    CHECK(overflow[0].track_id == config.tracks[0].track_id);
    REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, frames)) ==
            CaptureProcessResult::Ok);
    CHECK(drain(engine).empty());
    CHECK(engine.stats().capacity_failures == 1);

    REQUIRE(engine.enqueue_command(CaptureCommand{.type = CaptureCommandType::Stop}));
    REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, frames)) ==
            CaptureProcessResult::Ok);
    const auto finished = drain(engine);
    REQUIRE(finished.size() == 2);
    REQUIRE(finished[0].type == CaptureEventType::TakeCompleted);
    CHECK(finished[0].frame_count == 3 * frames);
    CHECK(finished[0].midi_event_count == 1);
    CHECK(finished[1].type == CaptureEventType::Stopped);
    std::array<CapturedMidiEvent, 1> notes;
    std::size_t copied = 0;
    REQUIRE(engine.copy_midi(finished[0].take, notes, copied));
    REQUIRE(copied == 1);
    CHECK(notes[0].take_frame == 7);
    CHECK(notes[0].event.data()[1] == 60);
}

TEST_CASE("capture scans each shared MIDI window once across all tracks", "[capture-midi-cost]") {
    constexpr auto tracks = CaptureEngine::kMaximumTracks;
    constexpr auto count = CaptureEngine::kMaximumMidiEventsPerBlock;
    auto config = capture_config();
    config.midi_events_per_take = count;
    config.tracks.resize(tracks, config.tracks.front());
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    midi::MidiBuffer midi;
    midi.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        auto event = midi::MidiEvent::note_on(0, 60, 100);
        event.sample_offset = static_cast<int>(i % 32);
        midi.add(event);
    }
    std::size_t visits = 0;
    for (const auto offset : {0u, 16u}) {
        CaptureEngineTestAccess::MidiAppendCache cache;
        for (std::size_t track = 0; track < tracks; ++track)
            visits += CaptureEngineTestAccess::append_midi(engine, track, midi, offset, 16, offset,
                                                           cache);
    }
    CHECK(visits == 2 * count);
    CaptureEngineTestAccess::finish(engine);
    const auto completed = drain(engine);
    REQUIRE(completed.size() == tracks);
    for (const auto& event : completed)
        CHECK(event.midi_event_count == count);
}

TEST_CASE("capture MIDI reuse preserves unsorted loop delivery at full capacity",
          "[capture-midi-cost][capture-midi-delivery]") {
    constexpr std::uint32_t frames = 32;
    constexpr auto count = CaptureEngine::kMaximumMidiEventsPerBlock;
    const bool reverse = GENERATE(false, true);
    const auto map = constant_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = frames,
                                    .loop = {true, {0}, map.samples_to_ticks({frames})},
                                    .initial_position = map.samples_to_ticks({frames / 2}),
                                    .initially_playing = true}) == TransportError::None);
    auto config = capture_config(frames, 2);
    config.maximum_take_frames = frames;
    config.midi_events_per_take = count;
    config.tracks.resize(CaptureEngine::kMaximumTracks, config.tracks.front());
    for (std::size_t track = 0; track < config.tracks.size(); ++track)
        config.tracks[track].track_id = {track + 1};
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command({.session = {.loop_enabled = true, .loop_end = {frames}}}));
    midi::MidiBuffer midi;
    midi.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto index = reverse ? count - i - 1 : i;
        auto event = midi::MidiEvent::note_on(index % 16, index % 128, 100);
        event.sample_offset = static_cast<int>(index % frames);
        event.timestamp = static_cast<double>(index) + 0.125;
        midi.add(event);
    }
    audio::Buffer<float> input(1, frames), monitor(1, frames);
    auto output = monitor.view();
    std::vector<CapturedMidiEvent> notes(count);
    for (std::uint32_t block = 0; block < 3; ++block) {
        const auto snapshot = next_block(transport, frames);
        REQUIRE(snapshot.range_count == 2);
        CaptureProcessResult status;
        std::size_t allocations = 0;
        {
            test::ScopedRtProcessProbe probe;
            status = engine.process(read_view(input), output, midi, snapshot);
            allocations = probe.allocation_count();
        }
        REQUIRE(status == CaptureProcessResult::Ok);
        REQUIRE(allocations == 0);
        const auto events = drain(engine);
        REQUIRE(events.size() == config.tracks.size() + (block == 0 ? 1 : 0));
        for (std::size_t track = 0; track < config.tracks.size(); ++track) {
            const auto& event = events[track + (block == 0 ? 1 : 0)];
            REQUIRE(event.type == CaptureEventType::TakeCompleted);
            REQUIRE(event.track_id == config.tracks[track].track_id);
            CHECK(event.frame_count == (block == 0 ? frames / 2 : frames));
            std::size_t copied = 0;
            REQUIRE(engine.copy_midi(event.take, notes, copied));
            REQUIRE(copied == (block == 0 ? count / 2 : count));
            std::size_t next = 0;
            // A later take begins in the preceding block's second half.
            for (const auto half : {1, 0}) {
                if (block == 0 && half == 1)
                    continue;
                for (const auto& source : midi) {
                    if (source.sample_offset / 16 != half)
                        continue;
                    const auto& captured = notes[next++];
                    CHECK(captured.event.message == source.message);
                    CHECK(captured.event.timestamp == source.timestamp);
                    CHECK(captured.event.sample_offset == 0);
                    CHECK(captured.take_frame ==
                          static_cast<std::uint64_t>(source.sample_offset % 16 +
                                                     (block != 0 && half == 0 ? 16 : 0)));
                }
            }
            REQUIRE(next == copied);
            REQUIRE(engine.enqueue_command(
                {.type = CaptureCommandType::ReleaseTake, .take = event.take}));
        }
    }
    CHECK(engine.stats().capacity_failures == 0);
    CHECK(engine.stats().dropped_events == 0);
    CHECK(engine.stats().dropped_commands == 0);
}

TEST_CASE("capture indexes unsorted MIDI once across a delayed loop drain",
          "[capture-midi-process-cost]") {
    const auto stress = GENERATE(false, true);
    const std::size_t passes = stress ? 64 : 2;
    const std::size_t tracks = stress ? CaptureEngine::kMaximumTracks : 1;
    const std::size_t count = stress ? CaptureEngine::kMaximumMidiEventsPerBlock : 8;
    constexpr std::uint32_t pass_frames = 8;
    const auto frames = static_cast<std::uint32_t>(passes * pass_frames);
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, pass_frames,
                      {true, {0}, map.samples_to_ticks({pass_frames})});
    auto config = capture_config(frames, static_cast<std::uint32_t>(passes));
    config.maximum_take_frames = pass_frames;
    config.placement_delay_frames = frames;
    config.midi_events_per_take = 1;
    config.tracks.resize(tracks, config.tracks.front());
    for (std::size_t track = 0; track < tracks; ++track)
        config.tracks[track].track_id = {track + 1};
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command({.session = {.loop_enabled = true,
                                               .loop_end = {pass_frames}}}));
    audio::Buffer<float> input(1, frames), monitor(1, frames);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    for (std::size_t pass = 0; pass < passes; ++pass)
        REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, pass_frames)) ==
                CaptureProcessResult::Ok);
    REQUIRE(drain(engine).size() == 1);
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop}));
    midi.reserve(count);
    const auto add_note = [&](std::uint32_t offset) {
        auto note = midi::MidiEvent::note_on(0, 60, 100);
        note.sample_offset = static_cast<std::int32_t>(offset);
        note.timestamp = static_cast<double>(midi.size());
        midi.add(note);
    };
    const auto prefix = count - 2 * passes;
    for (std::size_t index = 0; index < prefix; ++index)
        add_note(frames - 1);
    for (std::size_t pass = passes; pass-- != 0;) {
        add_note(static_cast<std::uint32_t>(pass * pass_frames + 7));
        add_note(static_cast<std::uint32_t>(pass * pass_frames + 1));
    }
    TransportSnapshot stopped;
    stopped.tempo_map = &map;
    stopped.sample_rate = map.sample_rate();
    stopped.block_index = passes;
    stopped.frame_count = frames;
    stopped.range_count = 1;
    stopped.ranges[0].frame_count = frames;
    fill_absolute(input, 100);
    CaptureProcessResult result;
    std::size_t visits = 0, comparisons = 0, allocations = 0;
    {
        test::ScopedRtProcessProbe probe;
        result = CaptureEngineTestAccess::process(engine, read_view(input), output, midi, stopped,
                                                  visits, comparisons);
        allocations = probe.allocation_count();
    }
    CAPTURE(stress, visits, comparisons);
    REQUIRE(result == CaptureProcessResult::Ok);
    CHECK(allocations == 0);
    // One input index pass, then two candidates per overflowing track/take.
    CHECK(visits == count + 2 * tracks * passes);
    // Includes both sorts and window selection; allow implementation-specific
    // sort constants while excluding a full rescan for every track and pass.
    CHECK(comparisons < 64 * count);
    CHECK_FALSE(engine.recording());
    CHECK(engine.stats().completed_takes == tracks * passes);
    CHECK(engine.stats().capacity_failures == tracks * passes);
    const auto events = drain(engine);
    std::size_t completed = 0;
    for (const auto& event : events) {
        if (event.type != CaptureEventType::TakeCompleted)
            continue;
        const auto pass = completed / tracks;
        ++completed;
        REQUIRE(event.frame_count == pass_frames);
        REQUIRE(event.midi_event_count == 1);
        std::array<CapturedMidiEvent, 1> notes;
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(event.take, notes, copied));
        REQUIRE(copied == 1);
        CHECK(notes[0].take_frame == 7);
        CHECK(notes[0].event.sample_offset == 0);
        CHECK(notes[0].event.timestamp ==
              (pass == passes - 1 ? 0.0 : static_cast<double>(prefix + 2 * (passes - pass - 1))));
        audio::Buffer<float> captured(1, pass_frames);
        REQUIRE(engine.copy_audio(event.take, captured.view()));
        for (std::size_t frame = 0; frame < pass_frames; ++frame)
            CHECK(captured.channel(0)[frame] == 100.0f + pass * pass_frames + frame);
    }
    CHECK(completed == tracks * passes);
}

TEST_CASE("capture MIDI reuse respects differing take windows and overflow",
          "[capture-midi-cost][capture-midi-overflow]") {
    auto config = capture_config();
    config.midi_events_per_take = 3;
    config.tracks.resize(6, config.tracks.front());
    for (std::size_t track = 0; track < config.tracks.size(); ++track)
        config.tracks[track].track_id = {track + 1};
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    midi::MidiBuffer prefix;
    prefix.add(midi::MidiEvent::note_off(0, 61));
    prefix.add(midi::MidiEvent::note_off(0, 62));
    CaptureEngineTestAccess::MidiAppendCache prefix_cache;
    REQUIRE(CaptureEngineTestAccess::append_midi(engine, 5, prefix, 0, 8, 0, prefix_cache) == 2);
    midi::MidiBuffer midi;
    for (const auto offset : {17, -1, 4, 32, 4, 0}) {
        auto event = midi::MidiEvent::note_on(0, 60, 100);
        event.sample_offset = offset;
        midi.add(event);
    }
    CaptureEngineTestAccess::MidiAppendCache cache;
    // A truncated donor must not hide the fourth in-window event from later tracks.
    CHECK(CaptureEngineTestAccess::append_midi(engine, 0, midi, 0, 32, 0, cache) == 6);
    CHECK(CaptureEngineTestAccess::append_midi(engine, 1, midi, 0, 32, 0, cache) == 6);
    // Shorter audio capacity changes the MIDI window. Its three events fit exactly.
    CHECK(CaptureEngineTestAccess::append_midi(engine, 2, midi, 0, 16, 0, cache) == 6);
    // A different take base requires new take_frame values even for the same input window.
    CHECK(CaptureEngineTestAccess::append_midi(engine, 3, midi, 0, 16, 8, cache) == 6);
    CHECK(CaptureEngineTestAccess::append_midi(engine, 4, midi, 0, 16, 8, cache) == 0);
    auto overflow = drain(engine);
    REQUIRE(overflow.size() == 2);
    CHECK(overflow[0].track_id == config.tracks[0].track_id);
    CHECK(overflow[1].track_id == config.tracks[1].track_id);
    // Reuse against an already full destination reports once and preserves its prefix.
    CHECK(CaptureEngineTestAccess::append_midi(engine, 2, midi, 0, 16, 8, cache) == 0);
    CHECK(CaptureEngineTestAccess::append_midi(engine, 2, midi, 0, 16, 8, cache) == 0);
    CHECK(CaptureEngineTestAccess::append_midi(engine, 5, midi, 0, 16, 8, cache) == 0);
    overflow = drain(engine);
    REQUIRE(overflow.size() == 2);
    CHECK(overflow[0].type == CaptureEventType::MidiCapacityExceeded);
    CHECK(overflow[0].track_id == config.tracks[2].track_id);
    CHECK(overflow[1].type == CaptureEventType::MidiCapacityExceeded);
    CHECK(overflow[1].track_id == config.tracks[5].track_id);
    CaptureEngineTestAccess::finish(engine);
    const auto completed = drain(engine);
    REQUIRE(completed.size() == 6);
    for (std::size_t track = 0; track < completed.size(); ++track) {
        std::array<CapturedMidiEvent, 3> notes;
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(completed[track].take, notes, copied));
        REQUIRE(copied == 3);
        const std::array<std::uint64_t, 3> expected =
            track < 2    ? std::array<std::uint64_t, 3>{17, 4, 4}
            : track == 2 ? std::array<std::uint64_t, 3>{4, 4, 0}
            : track == 5 ? std::array<std::uint64_t, 3>{0, 0, 12}
                         : std::array<std::uint64_t, 3>{12, 12, 8};
        for (std::size_t index = 0; index < notes.size(); ++index)
            CHECK(notes[index].take_frame == expected[index]);
    }
    CHECK(engine.stats().capacity_failures == 4);
}

TEST_CASE("capture engine rejects aggregate preallocation beyond its explicit budget") {
    CaptureEngine engine;
    REQUIRE(engine.prepare(capture_config()));

    auto undersized_budget = capture_config();
    undersized_budget.maximum_preallocated_bytes = 1;
    REQUIRE_FALSE(engine.prepare(std::move(undersized_budget)));

    auto omitted_container_storage = capture_config(1, 1);
    omitted_container_storage.maximum_take_frames = 1;
    omitted_container_storage.midi_events_per_take = 0;
    omitted_container_storage.maximum_preallocated_bytes = 150;
    REQUIRE_FALSE(engine.prepare(std::move(omitted_container_storage)));

    audio::Buffer<float> input(1, 1);
    audio::Buffer<float> output(1, 1);
    auto output_view = output.view();
    midi::MidiBuffer midi;
    REQUIRE(engine.process(read_view(input), output_view, midi, {}) ==
            CaptureProcessResult::NotPrepared);

    auto aggregate_overflow = capture_config(32, CaptureEngine::kMaximumTakeSlotsPerTrack);
    aggregate_overflow.maximum_take_frames = std::numeric_limits<std::uint64_t>::max();
    aggregate_overflow.maximum_preallocated_bytes = std::numeric_limits<std::uint64_t>::max();
    REQUIRE_FALSE(engine.prepare(std::move(aggregate_overflow)));

    auto midi_overflow = capture_config(32, CaptureEngine::kMaximumTakeSlotsPerTrack);
    midi_overflow.midi_events_per_take = std::numeric_limits<std::uint32_t>::max();
    REQUIRE_FALSE(engine.prepare(std::move(midi_overflow)));

    auto excessive_tracks = capture_config();
    excessive_tracks.tracks.resize(CaptureEngine::kMaximumTracks + 1,
                                   excessive_tracks.tracks.front());
    REQUIRE_FALSE(engine.prepare(excessive_tracks));
}

TEST_CASE("capture preallocation budget includes the completion FIFO", "[capture-fifo-budget]") {
    CaptureEngine engine;
    auto config = capture_config(1, 1);
    config.maximum_take_frames = 1;
    config.midi_events_per_take = 0;
    REQUIRE(engine.prepare(config));

    config.maximum_preallocated_bytes = 64u * 1024u;
    REQUIRE_FALSE(engine.prepare(config));
}

TEST_CASE("capture engine rejects overflowing channel ranges before indexing") {
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 1);
    midi::MidiBuffer midi;

    SECTION("input range") {
        auto config = capture_config(1);
        config.tracks[0].input_channel = std::numeric_limits<std::uint32_t>::max();
        config.tracks[0].armed = false;
        config.tracks[0].monitor = false;
        CaptureEngine engine;
        REQUIRE(engine.prepare(config));

        const audio::BufferView<const float> no_input(nullptr, 0, 1);
        audio::Buffer<float> output(1, 1);
        auto output_view = output.view();
        REQUIRE(engine.process(no_input, output_view, midi, next_block(transport, 1)) ==
                CaptureProcessResult::InvalidBuffers);
    }

    SECTION("output range") {
        auto config = capture_config(1);
        config.tracks[0].output_channel = std::numeric_limits<std::uint32_t>::max();
        config.tracks[0].armed = false;
        config.tracks[0].monitor = false;
        CaptureEngine engine;
        REQUIRE(engine.prepare(config));

        audio::Buffer<float> input(1, 1);
        audio::BufferView<float> no_output(nullptr, 0, 1);
        REQUIRE(engine.process(read_view(input), no_output, midi, next_block(transport, 1)) ==
                CaptureProcessResult::InvalidBuffers);
    }
}

TEST_CASE("capture engine accepts equivalent rational sample rates") {
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 1);
    auto config = capture_config(1);
    config.sample_rate = {96'000, 2};
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));

    audio::Buffer<float> input(1, 1);
    audio::Buffer<float> output(1, 1);
    auto output_view = output.view();
    midi::MidiBuffer midi;
    auto snapshot = next_block(transport, 1);
    REQUIRE(engine.process(read_view(input), output_view, midi, snapshot) ==
            CaptureProcessResult::Ok);

    snapshot.sample_rate = {96'000, 2};
    REQUIRE(engine.process(read_view(input), output_view, midi, snapshot) ==
            CaptureProcessResult::Ok);

    snapshot.sample_rate = {44'100, 1};
    REQUIRE(engine.process(read_view(input), output_view, midi, snapshot) ==
            CaptureProcessResult::InvalidTransport);
}

TEST_CASE("capture metronome matches the fixed-grid impulse reference across a ramp loop wrap") {
    constexpr auto kQuarter = kTicksPerQuarter;
    constexpr auto kInterval = kQuarter / 4;
    constexpr std::uint32_t kFrames = 55'000;
    const std::array points{
        TempoPoint{{0}, 120.0, TempoCurve::LinearInTicks},
        TempoPoint{{4 * kQuarter}, 60.0},
    };
    const auto map = require_compiled_tempo_map(points, RationalRate{48'000, 1});
    MasterTransport transport;
    prepare_transport(transport, map, kFrames,
                      {.enabled = true, .start = {kQuarter}, .end = {4 * kQuarter}});
    REQUIRE(transport.seek({7 * kQuarter / 2}) == TransportError::None);
    const auto block = next_block(transport, kFrames);
    REQUIRE(block.range_count == 2);

    // Enumerate the entire fixture's tick grid before mapping it to samples,
    // with the same half-open tick bounds as the original capture renderer.
    std::vector<float> expected(kFrames);
    for (const auto& range : block.ranges) {
        for (TickPosition tick{kQuarter}; tick < TickPosition{4 * kQuarter};
             tick.value += kInterval) {
            if (tick < range.timeline_tick_start || tick >= range.timeline_tick_end)
                continue;
            const auto offset =
                map.ticks_to_samples(tick).value - range.timeline_sample_start.value;
            if (offset >= 0 && offset < range.frame_count)
                expected[range.sample_offset + static_cast<std::size_t>(offset)] += 0.5f;
        }
    }
    REQUIRE(expected[0] == 0.5f);
    REQUIRE(expected[block.ranges[1].sample_offset] == 0.5f);
    CHECK(render_metronome_snapshot(map, block, {.metronome_interval = {kInterval}}) == expected);
}

namespace {

void verify_host_loop_capture(const std::array<std::uint32_t, 4>& partition, std::uint32_t delay,
                              bool punch_out, bool interior_note = false) {
    constexpr std::uint32_t pass_frames = 8;
    constexpr std::uint32_t performance_frames = 2 * pass_frames;
    constexpr std::uint32_t block_frames = 7;
    constexpr std::uint64_t sequence = 37;
    constexpr double ticks_per_frame = 32.0;
    const auto map =
        require_compiled_tempo_map(std::array{TempoPoint{{0}, 60.0}}, RationalRate{44'100, 1});
    const auto punch_first = punch_out ? 2u : 0u;
    const auto punch_end = punch_out ? 6u : pass_frames;
    const auto take_frames = punch_end - punch_first;
    const SamplePosition placement{2 * punch_first};
    CAPTURE(partition, delay, punch_out, interior_note);

    auto config = capture_config(block_frames);
    config.sample_rate = map.sample_rate();
    config.placement_delay_frames = delay;
    config.tracks[0].monitor = false;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    CaptureCommand start{.type = CaptureCommandType::Start, .sequence = sequence};
    start.session.punch_in = placement;
    start.session.has_punch_out = punch_out;
    start.session.punch_out = {12};
    start.session.loop_enabled = true;
    start.session.loop_end = {16};
    REQUIRE(engine.enqueue_command(start));

    audio::Buffer<float> input(1, block_frames), monitor(1, block_frames);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    midi.reserve(10);
    const auto note_frames = punch_out ? std::array{1u, 2u, 4u, 5u, 6u, 9u, 10u, 12u, 13u, 14u}
                                       : std::array{0u, 7u, 8u, 15u, 16u, 17u, 18u, 19u, 20u, 21u};
    std::array<std::vector<std::uint32_t>, 2> expected_note_order;
    std::vector<CaptureEvent> events;
    std::uint32_t first_arrival = 0;
    std::uint64_t block_index = 0;
    const auto process = [&](TransportSnapshot snapshot) {
        const auto end_arrival = first_arrival + snapshot.frame_count;
        fill_absolute(input, 100 + static_cast<std::int64_t>(first_arrival) - delay);
        midi.clear();
        // Reverse MIDI within each live range. In the fence partition the first
        // two eligible arrivals share a range and must retain their input order.
        for (std::size_t index = 0; index < snapshot.range_count; ++index) {
            const auto& range = snapshot.ranges[index];
            const auto slice_start = first_arrival + range.sample_offset;
            const auto slice_end = slice_start + range.frame_count;
            for (auto it = note_frames.rbegin(); it != note_frames.rend(); ++it) {
                const auto performance_frame = *it;
                if (punch_out && !interior_note &&
                    (performance_frame == 4 || performance_frame == 12))
                    continue;
                const auto arrival = performance_frame + delay;
                if (arrival < slice_start || arrival >= slice_end)
                    continue;
                auto note = midi::MidiEvent::note_on(
                    0, static_cast<std::uint8_t>(60 + performance_frame), 100);
                note.sample_offset = static_cast<std::int32_t>(arrival - first_arrival);
                midi.add(note);
                const auto pass = performance_frame / pass_frames;
                const auto local = performance_frame % pass_frames;
                if (pass < expected_note_order.size() && local >= punch_first && local < punch_end)
                    expected_note_order[pass].push_back(performance_frame);
            }
        }

        REQUIRE(valid_transport_ranges(snapshot));
        CaptureProcessResult result;
        std::size_t allocations = 0;
        {
            test::ScopedRtProcessProbe probe;
            result = engine.process(read_view(input), output, midi, snapshot);
            allocations = probe.allocation_count();
        }
        REQUIRE(result == CaptureProcessResult::Ok);
        CHECK(allocations == 0);
        first_arrival = end_arrival;
        const auto batch = drain(engine);
        events.insert(events.end(), batch.begin(), batch.end());
    };

    for (const auto frames : partition) {
        if (frames == 0)
            continue;
        const auto local_start = first_arrival % pass_frames;
        const auto first_range_frames = std::min(frames, pass_frames - local_start);
        auto snapshot = host_capture_block(map, local_start, first_range_frames, ticks_per_frame,
                                           block_index++);
        snapshot.loop = {true, {0}, {256}};
        snapshot.frame_count = frames;
        snapshot.ranges[0].loop_pass_index = first_arrival / pass_frames;
        snapshot.ranges[0].discontinuity = first_arrival == pass_frames;
        if (first_range_frames != frames) {
            snapshot.range_count = 2;
            auto& wrap = snapshot.ranges[1];
            wrap =
                host_capture_block(map, 0, frames - first_range_frames, ticks_per_frame).ranges[0];
            wrap.sample_offset = first_range_frames;
            wrap.loop_pass_index = 1;
            wrap.discontinuity = true;
        }
        process(snapshot);

        // Punch-out fires after the last eligible arrival. Without punch-out the old
        // take seals when the first arrival belonging to the new pass is consumed.
        const auto first_completion = (punch_out ? punch_end : pass_frames + 1) + delay;
        std::size_t completed = first_arrival >= first_completion ? 1 : 0;
        if (punch_out && first_arrival >= pass_frames + punch_end + delay)
            ++completed;
        REQUIRE(events.size() == completed + 1);
        CHECK(events.front().type == CaptureEventType::Started);
        for (std::size_t i = 1; i < events.size(); ++i)
            CHECK(events[i].type == CaptureEventType::TakeCompleted);
    }
    REQUIRE(first_arrival == performance_frames);
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop, .sequence = sequence}));
    auto stopped = host_capture_block(map, 0, delay + 1, ticks_per_frame, block_index);
    stopped.is_playing = false;
    stopped.ranges[0].host_tick_end = stopped.ranges[0].host_tick_start;
    stopped.ranges[0].timeline_tick_end = stopped.ranges[0].timeline_tick_start;
    process(stopped);

    REQUIRE(events.size() == 4);
    CHECK(events[0].type == CaptureEventType::Started);
    CHECK(events[3].type == CaptureEventType::Stopped);
    for (const auto& event : events)
        CHECK(event.sequence == sequence);
    CHECK_FALSE(engine.recording());
    CHECK(engine.stats().completed_takes == 2);
    CHECK(engine.stats().capacity_failures == 0);
    CHECK(events[1].take != events[2].take);
    audio::Buffer<float> captured(1, take_frames);
    for (std::uint32_t pass = 0; pass < 2; ++pass) {
        const auto& take = events[pass + 1];
        const auto performance_start = pass * pass_frames + punch_first;
        CAPTURE(pass);
        REQUIRE(take.type == CaptureEventType::TakeCompleted);
        CHECK(take.loop_recording);
        CHECK(take.placement_start == placement);
        REQUIRE(take.frame_count == take_frames);
        REQUIRE(engine.copy_audio(take.take, captured.view()));
        for (std::uint32_t frame = 0; frame < take_frames; ++frame)
            CHECK(captured.channel(0)[frame] ==
                  static_cast<float>(100 + performance_start + frame));
        std::array<CapturedMidiEvent, 3> notes;
        const auto expected_notes = punch_out && interior_note ? 3u : 2u;
        std::size_t copied = 0;
        REQUIRE(take.midi_event_count == expected_notes);
        REQUIRE(engine.copy_midi(take.take, notes, copied));
        REQUIRE(copied == expected_notes);
        REQUIRE(expected_note_order[pass].size() == expected_notes);
        for (std::size_t index = 0; index < copied; ++index) {
            const auto performance_frame = expected_note_order[pass][index];
            CHECK(notes[index].take_frame == performance_frame - performance_start);
            CHECK(notes[index].event.data()[1] == 60 + performance_frame);
        }
    }
}

} // namespace

TEST_CASE("capture projects delayed host punches across non-unit loop passes",
          "[capture-host-punch][capture-delay]") {
    const auto delay = GENERATE(0u, 3u);
    verify_host_loop_capture({7, 5, 4, 0}, delay, true);
    verify_host_loop_capture({5, 3, 5, 3}, delay, true);
    // With delay, the callback ending at 9 includes the last eligible arrival
    // and leaves the wrap at arrival 11 for a later callback.
    verify_host_loop_capture({5, 4, 2, 5}, delay, true);
    verify_host_loop_capture({5, 4, 2, 5}, delay, true, true);
}

TEST_CASE("capture seals unpunched host loop passes at the delayed wrap",
          "[capture-host-punch][capture-delay]") {
    verify_host_loop_capture({7, 5, 4, 0}, 3, false);
    verify_host_loop_capture({5, 3, 5, 3}, 3, false);
    // Observe the old take on both sides of arrival 11.
    verify_host_loop_capture({7, 4, 1, 4}, 3, false);
}

TEST_CASE("capture preserves delayed input when transport stops before capture",
          "[capture-stop-continuity][capture-delay]") {
    enum class StopOrder { WhilePlaying, OnFirstStopped, AfterFirstStopped, AfterTailDrained };
    const auto order = GENERATE(StopOrder::WhilePlaying, StopOrder::OnFirstStopped,
                                StopOrder::AfterFirstStopped, StopOrder::AfterTailDrained);
    const auto host_clock = GENERATE(false, true);
    CAPTURE(order, host_clock);

    constexpr std::uint32_t delay = 3;
    constexpr std::uint32_t live_frames = 5;
    constexpr std::uint64_t sequence = 11;
    const auto map = constant_map();
    RoundedHostClock host;
    MasterTransport transport;
    MasterTransportConfig transport_config;
    transport_config.max_buffer_size = live_frames;
    transport_config.initially_playing = true;
    if (host_clock)
        transport_config.tempo_sync_source = &host;
    REQUIRE(transport.prepare(map, transport_config) == TransportError::None);
    auto config = capture_config(live_frames);
    config.placement_delay_frames = delay;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));

    audio::Buffer<float> input(1, live_frames), monitor(1, live_frames);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    std::uint32_t arrival = 0;
    std::uint64_t block_index = 0;
    const auto process = [&](std::uint32_t frames, bool playing, std::uint32_t audio_base,
                             std::uint8_t note_base) {
        TransportSnapshot snapshot;
        if (host_clock) {
            host.playing = playing;
            const auto micros = std::llround(arrival * 1'000'000.0 / 48'000.0);
            REQUIRE(transport.begin_block(frames, host.time(micros), snapshot) ==
                    TransportError::None);
        } else {
            REQUIRE(transport.set_playing(playing) == TransportError::None);
            snapshot = next_block(transport, frames);
        }
        REQUIRE(snapshot.block_index == block_index++);
        REQUIRE(snapshot.is_playing == playing);
        REQUIRE(snapshot.range_count == 1);
        REQUIRE(snapshot.ranges[0].host_beat_mapping == host_clock);
        fill_absolute(input, audio_base + arrival);
        midi.clear();
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            auto note = midi::MidiEvent::note_on(
                0, static_cast<std::uint8_t>(note_base + arrival + frame), 100);
            note.sample_offset = static_cast<std::int32_t>(frame);
            midi.add(note);
        }
        REQUIRE(engine.process(read_view(input), output, midi, snapshot) == CaptureProcessResult::Ok);
        arrival += frames;
        return snapshot.ranges[0].timeline_sample_start;
    };
    const auto check_completion = [&](std::uint64_t take_sequence, SamplePosition placement,
                                      std::uint32_t frames, float first_sample, int first_note) {
        const auto events = drain(engine);
        REQUIRE(events.size() == 2);
        REQUIRE(events[0].type == CaptureEventType::TakeCompleted);
        CHECK(events[0].sequence == take_sequence);
        CHECK(events[1].type == CaptureEventType::Stopped);
        CHECK(events[1].sequence == take_sequence);
        CHECK(events[0].placement_start == placement);
        REQUIRE(events[0].frame_count == frames);
        CHECK(events[0].midi_event_count == frames);
        audio::Buffer<float> pcm(1, frames);
        REQUIRE(engine.copy_audio(events[0].take, pcm.view()));
        std::array<CapturedMidiEvent, live_frames> notes;
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(events[0].take, notes, copied));
        REQUIRE(copied == frames);
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            CHECK(pcm.channel(0)[frame] == first_sample + static_cast<float>(frame));
            CHECK(notes[frame].take_frame == frame);
            CHECK(notes[frame].event.is_note_on());
            CHECK(static_cast<int>(notes[frame].event.data()[1]) ==
                  first_note + static_cast<int>(frame));
        }
        CHECK_FALSE(engine.recording());
    };

    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Start, .sequence = sequence}));
    REQUIRE(process(live_frames, true, 100, 40) == SamplePosition{0});
    const auto started = drain(engine);
    REQUIRE(started.size() == 1);
    CHECK(started[0].type == CaptureEventType::Started);
    CHECK(started[0].sequence == sequence);

    const auto stop = [&](std::uint64_t take_sequence) {
        REQUIRE(
            engine.enqueue_command({.type = CaptureCommandType::Stop, .sequence = take_sequence}));
    };
    const bool playing_tail = order == StopOrder::WhilePlaying;
    const bool stop_before_callback = playing_tail || order == StopOrder::OnFirstStopped;
    if (stop_before_callback)
        stop(sequence);
    process(1, playing_tail, 100, 40);
    if (order == StopOrder::AfterTailDrained)
        process(delay, false, 100, 40);
    REQUIRE(engine.recording());
    REQUIRE(drain(engine).empty());
    if (!stop_before_callback)
        stop(sequence);
    process(order == StopOrder::AfterTailDrained ? 1 : delay, playing_tail, 100, 40);
    check_completion(sequence, {0}, live_frames, 103.0f, 43);
    CHECK(engine.stats().completed_takes == 1);

    constexpr std::uint32_t fresh_frames = 2;
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Start, .sequence = sequence + 1}));
    const auto first_fresh_arrival = arrival;
    const auto fresh_placement = process(fresh_frames, true, 500, 70);
    const auto fresh_started = drain(engine);
    REQUIRE(fresh_started.size() == 1);
    CHECK(fresh_started[0].type == CaptureEventType::Started);
    CHECK(fresh_started[0].sequence == sequence + 1);
    if (stop_before_callback)
        stop(sequence + 1);
    process(1, false, 500, 70);
    REQUIRE(engine.recording());
    REQUIRE(drain(engine).empty());
    if (!stop_before_callback)
        stop(sequence + 1);
    process(delay - 1, false, 500, 70);
    check_completion(sequence + 1, fresh_placement, fresh_frames,
                     static_cast<float>(500 + first_fresh_arrival + delay),
                     static_cast<int>(70 + first_fresh_arrival + delay));
    CHECK(engine.stats().completed_takes == 2);
}

TEST_CASE("capture cancels a delayed take when a stopped host skips a callback",
          "[capture-stop-continuity][capture-delay][capture-host-omitted]") {
    const auto omitted_callback = GENERATE(false, true);
    const auto resumes_playing = GENERATE(false, true);
    CAPTURE(omitted_callback, resumes_playing);
    constexpr std::uint32_t live_frames = 5;
    constexpr std::uint32_t delay = 3;
    constexpr std::uint64_t sequence = 11;
    const auto map = constant_map();
    RoundedHostClock host;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = live_frames,
                                    .initially_playing = true,
                                    .tempo_sync_source = &host}) == TransportError::None);
    auto config = capture_config(live_frames);
    config.placement_delay_frames = delay;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    audio::Buffer<float> input(1, live_frames), monitor(1, live_frames);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    midi.reserve(live_frames);
    const auto process = [&](std::uint32_t arrival, std::uint32_t frames, bool playing) {
        host.playing = playing;
        const auto micros = std::llround(arrival * 1'000'000.0 / 48'000.0);
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(frames, host.time(micros), snapshot) == TransportError::None);
        REQUIRE(snapshot.is_playing == playing);
        fill_absolute(input, 100 + arrival);
        midi.clear();
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            auto note = midi::MidiEvent::note_on(0, 40 + arrival + frame, 100);
            note.sample_offset = static_cast<std::int32_t>(frame);
            midi.add(note);
        }
        REQUIRE(engine.process(read_view(input), output, midi, snapshot) == CaptureProcessResult::Ok);
    };
    REQUIRE(engine.enqueue_command({.sequence = sequence}));
    process(0, live_frames, true);
    const auto started = drain(engine);
    REQUIRE(started.size() == 1);
    CHECK(started[0].type == CaptureEventType::Started);
    process(live_frames, 1, false);
    REQUIRE(engine.recording());
    REQUIRE(drain(engine).empty());
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop, .sequence = sequence}));
    // The missing hardware callback never reaches begin_block or capture.
    process(live_frames + (omitted_callback ? 2u : 1u), delay - 1, resumes_playing);
    const auto events = drain(engine);
    REQUIRE(events.size() == 2);
    CHECK(events[0].sequence == sequence);
    CHECK(events[1].type == CaptureEventType::Stopped);
    CHECK(events[1].sequence == sequence);
    CHECK_FALSE(engine.recording());
    const auto& take = events[0];
    if (omitted_callback) {
        REQUIRE(take.type == CaptureEventType::TakeCancelled);
        CHECK(take.frame_count == live_frames - delay + 1);
        CHECK(engine.stats().completed_takes == 0);
        return;
    }
    REQUIRE(take.type == CaptureEventType::TakeCompleted);
    CHECK(take.placement_start == SamplePosition{0});
    REQUIRE(take.frame_count == live_frames);
    CHECK(take.midi_event_count == live_frames);
    CHECK(engine.stats().completed_takes == 1);
    audio::Buffer<float> captured(1, live_frames);
    REQUIRE(engine.copy_audio(take.take, captured.view()));
    std::array<CapturedMidiEvent, live_frames> notes;
    std::size_t copied = 0;
    REQUIRE(engine.copy_midi(take.take, notes, copied));
    REQUIRE(copied == live_frames);
    for (std::uint32_t frame = 0; frame < live_frames; ++frame) {
        CHECK(captured.channel(0)[frame] == static_cast<float>(100 + delay + frame));
        CHECK(notes[frame].take_frame == frame);
        CHECK(notes[frame].event.is_note_on());
        CHECK(notes[frame].event.data()[1] == 40 + delay + frame);
    }
}

TEST_CASE("capture cancels delayed Stop across a callback gap",
          "[capture-stop-continuity][capture-delay]") {
    enum class MiddleBlock { Contiguous, Omitted, Rejected };
    const auto middle =
        GENERATE(MiddleBlock::Contiguous, MiddleBlock::Omitted, MiddleBlock::Rejected);
    const auto tail_already_pending = GENERATE(false, true);
    const auto host_clock = GENERATE(false, true);
    CAPTURE(middle, tail_already_pending, host_clock);

    constexpr std::uint32_t delay = 3;
    constexpr std::uint32_t live_frames = 5;
    constexpr std::uint64_t old_sequence = 11;
    constexpr std::uint64_t fresh_sequence = 12;
    const auto map = constant_map();
    RoundedHostClock host;
    MasterTransport transport;
    MasterTransportConfig transport_config;
    transport_config.max_buffer_size = live_frames;
    transport_config.initially_playing = true;
    if (host_clock)
        transport_config.tempo_sync_source = &host;
    REQUIRE(transport.prepare(map, transport_config) == TransportError::None);
    auto config = capture_config(live_frames);
    config.placement_delay_frames = delay;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Start, .sequence = old_sequence}));

    audio::Buffer<float> input(1, live_frames), monitor(1, live_frames);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    std::uint32_t arrival = 0;
    std::uint32_t host_frame = 0;
    std::uint64_t block_index = 0;
    const auto next_snapshot = [&](std::uint32_t frames) {
        TransportSnapshot snapshot;
        if (host_clock) {
            const auto micros = std::llround(host_frame * 1'000'000.0 / 48'000.0);
            REQUIRE(transport.begin_block(frames, host.time(micros), snapshot) ==
                    TransportError::None);
            REQUIRE(snapshot.ranges[0].host_beat_mapping);
            REQUIRE(snapshot.ranges[0].has_precise_host_ticks);
            REQUIRE(snapshot.is_playing);
            host_frame += frames;
        } else {
            snapshot = next_block(transport, frames);
        }
        REQUIRE(snapshot.block_index == block_index++);
        return snapshot;
    };
    const auto process = [&](TransportSnapshot snapshot, std::uint32_t audio_base,
                             std::uint32_t note_base,
                             MiddleBlock disposition = MiddleBlock::Contiguous) {
        fill_absolute(input, audio_base + arrival);
        midi.clear();
        for (std::uint32_t frame = 0; frame < snapshot.frame_count; ++frame) {
            auto note = midi::MidiEvent::note_on(
                0, static_cast<std::uint8_t>(note_base + arrival + frame), 100);
            note.sample_offset = static_cast<std::int32_t>(frame);
            midi.add(note);
        }
        arrival += snapshot.frame_count;
        if (disposition == MiddleBlock::Omitted)
            return;
        if (disposition == MiddleBlock::Rejected)
            snapshot.sample_rate = {44'100, 1};
        const auto expected = disposition == MiddleBlock::Rejected
                                  ? CaptureProcessResult::InvalidTransport
                                  : CaptureProcessResult::Ok;
        REQUIRE(engine.process(read_view(input), output, midi, snapshot) == expected);
    };

    process(next_snapshot(live_frames), 100, 40);
    const auto started = drain(engine);
    REQUIRE(started.size() == 1);
    CHECK(started[0].type == CaptureEventType::Started);
    CHECK(started[0].sequence == old_sequence);
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop, .sequence = old_sequence}));
    if (!host_clock)
        REQUIRE(transport.set_playing(false) == TransportError::None);
    if (tail_already_pending) {
        process(next_snapshot(1), 100, 40);
        REQUIRE(engine.recording());
        REQUIRE(drain(engine).empty());
    }

    process(next_snapshot(1), 100, 40, middle);
    REQUIRE(engine.recording());
    REQUIRE(drain(engine).empty());
    process(next_snapshot(delay), 100, 40);
    REQUIRE_FALSE(engine.recording());

    const auto events = drain(engine);
    REQUIRE(events.size() == 2);
    CHECK(events[0].sequence == old_sequence);
    CHECK(events[1].type == CaptureEventType::Stopped);
    CHECK(events[1].sequence == old_sequence);
    const auto& take = events[0];
    const auto check_take = [&](const CaptureEvent& completion, std::uint32_t frames,
                                SamplePosition placement, float first_sample,
                                std::uint8_t first_note) {
        REQUIRE(completion.type == CaptureEventType::TakeCompleted);
        REQUIRE(completion.frame_count == frames);
        CHECK(completion.placement_start == placement);
        audio::Buffer<float> captured(1, frames);
        REQUIRE(engine.copy_audio(completion.take, captured.view()));
        std::array<CapturedMidiEvent, live_frames> notes;
        std::size_t copied = 0;
        CHECK(completion.midi_event_count == frames);
        REQUIRE(engine.copy_midi(completion.take, notes, copied));
        REQUIRE(copied == frames);
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            CHECK(captured.channel(0)[frame] == first_sample + static_cast<float>(frame));
            CHECK(notes[frame].take_frame == frame);
            CHECK(notes[frame].event.is_note_on());
            CHECK(notes[frame].event.data()[1] == first_note + frame);
        }
    };
    if (middle == MiddleBlock::Contiguous) {
        check_take(take, live_frames, {0}, 103.0f, 43);
        CHECK(engine.stats().completed_takes == 1);
        return;
    }

    REQUIRE(take.type == CaptureEventType::TakeCancelled);
    CHECK(take.frame_count == live_frames - delay + (tail_already_pending ? 1u : 0u));
    CHECK(engine.stats().completed_takes == 0);

    constexpr std::uint32_t fresh_frames = 4;
    REQUIRE(
        engine.enqueue_command({.type = CaptureCommandType::Start, .sequence = fresh_sequence}));
    if (!host_clock)
        REQUIRE(transport.set_playing(true) == TransportError::None);
    const auto fresh = next_snapshot(fresh_frames);
    arrival = 0;
    process(fresh, 500, 70);
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop, .sequence = fresh_sequence}));
    if (!host_clock)
        REQUIRE(transport.set_playing(false) == TransportError::None);
    process(next_snapshot(delay), 500, 70);
    const auto fresh_events = drain(engine);
    REQUIRE(fresh_events.size() == 3);
    CHECK(fresh_events[0].type == CaptureEventType::Started);
    CHECK(fresh_events[2].type == CaptureEventType::Stopped);
    for (const auto& event : fresh_events)
        CHECK(event.sequence == fresh_sequence);
    check_take(fresh_events[1], fresh_frames, fresh.ranges[0].timeline_sample_start, 503.0f, 73);
    CHECK(engine.stats().completed_takes == 1);
}

TEST_CASE("capture suppresses scheduled clicks while a playing Stop tail drains",
          "[capture-delay]") {
    constexpr std::uint32_t delay = 3;
    constexpr std::uint32_t live_frames = 4;
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, live_frames);
    auto config = capture_config(live_frames);
    config.placement_delay_frames = delay;
    config.tracks[0].monitor_mode = TrackMonitorMode::Off;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    CaptureCommand start{.type = CaptureCommandType::Start, .sequence = 17};
    start.session.metronome_enabled = true;
    start.session.metronome_interval = {map.samples_to_ticks({5}).value};
    start.session.metronome_level = 0.5f;
    REQUIRE(engine.enqueue_command(start));

    audio::Buffer<float> input(1, live_frames), monitor(1, live_frames);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    fill_absolute(input, 10);
    const auto live = next_block(transport, live_frames);
    REQUIRE(engine.process(read_view(input), output, midi, live) == CaptureProcessResult::Ok);
    CHECK(monitor.channel(0)[0] == 0.5f);
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop, .sequence = start.sequence}));

    const auto tail = next_block(transport, delay);
    REQUIRE(tail.is_playing);
    REQUIRE(tail.ranges[0].timeline_sample_start == SamplePosition{live_frames});
    const auto clicks = render_metronome_snapshot(map, tail, start.session);
    REQUIRE(clicks.size() == delay);
    REQUIRE(clicks[1] == 0.5f);

    monitor.clear();
    fill_absolute(input, 10 + live_frames);
    REQUIRE(engine.process(read_view(input), output, midi, tail) == CaptureProcessResult::Ok);
    CHECK(std::all_of(monitor.channel(0).begin(), monitor.channel(0).end(),
                      [](float sample) { return sample == 0.0f; }));
    CHECK_FALSE(engine.recording());
    const auto events = drain(engine);
    REQUIRE(events.size() == 3);
    CHECK(events[0].type == CaptureEventType::Started);
    REQUIRE(events[1].type == CaptureEventType::TakeCompleted);
    REQUIRE(events[1].frame_count == live_frames);
    CHECK(events[2].type == CaptureEventType::Stopped);
    audio::Buffer<float> captured(1, live_frames);
    REQUIRE(engine.copy_audio(events[1].take, captured.view()));
    for (std::uint32_t frame = 0; frame < live_frames; ++frame)
        CHECK(captured.channel(0)[frame] == 13.0f + static_cast<float>(frame));
}

TEST_CASE("capture preallocation counts the FIFO and delay history in one budget",
          "[capture-fifo-budget][capture-delay]") {
    constexpr std::uint64_t delay = 257;
    auto config = capture_config(1, 1);
    config.maximum_take_frames = 1;
    config.midi_events_per_take = 0;
    CaptureEngine engine;
    const auto least_accepted_budget = [&](std::uint64_t placement_delay) {
        config.placement_delay_frames = placement_delay;
        std::uint64_t low = 0;
        std::uint64_t high = 1024u * 1024u;
        config.maximum_preallocated_bytes = high;
        REQUIRE(engine.prepare(config));
        while (high - low > 1) {
            config.maximum_preallocated_bytes = low + (high - low) / 2;
            if (engine.prepare(config))
                high = config.maximum_preallocated_bytes;
            else
                low = config.maximum_preallocated_bytes;
        }
        return high;
    };
    const auto no_delay_budget = least_accepted_budget(0);
    const auto fixed_delay_budget = least_accepted_budget(delay);
    CAPTURE(no_delay_budget, fixed_delay_budget);
    constexpr auto fifo_slots =
        CaptureEngine::kEventQueueCapacity +
        CaptureEngine::kMaximumTracks * CaptureEngine::kMaximumTakeSlotsPerTrack + 1;
    CHECK(no_delay_budget >= fifo_slots * sizeof(CaptureEvent));
    REQUIRE(fixed_delay_budget >= no_delay_budget + delay * sizeof(SamplePosition));

    config.maximum_preallocated_bytes = fixed_delay_budget;
    REQUIRE(engine.prepare(config));
    config.maximum_preallocated_bytes = fixed_delay_budget - 1;
    REQUIRE_FALSE(engine.prepare(config));

    config.placement_delay_frames = std::numeric_limits<std::uint64_t>::max();
    bool huge_accepted = false;
    std::size_t allocations = 0;
    {
        test::ScopedRtProcessProbe probe;
        huge_accepted = engine.prepare(config);
        allocations = probe.allocation_count();
    }
    CHECK_FALSE(huge_accepted);
    CHECK(allocations == 0);
    config.placement_delay_frames = delay;
    config.maximum_preallocated_bytes = fixed_delay_budget;
    REQUIRE(engine.prepare(config));
}

TEST_CASE("capture delays arm boundaries while monitoring observes commands immediately",
          "[capture-arm-delay]") {
    const auto same_callback_rearm = GENERATE(false, true);
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 5);
    auto config = capture_config(5);
    config.placement_delay_frames = 3;
    config.tracks[0].monitor_mode = TrackMonitorMode::Auto;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command({.sequence = 41}));
    audio::Buffer<float> input(1, 5), monitor(1, 5);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    std::uint32_t arrival = 0;
    const auto process = [&](std::uint32_t frames) {
        fill_absolute(input, 100 + arrival);
        monitor.clear();
        midi.clear();
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            auto note = midi::MidiEvent::note_on(0, 40 + arrival + frame, 100);
            note.sample_offset = static_cast<std::int32_t>(frame);
            midi.add(note);
        }
        REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, frames)) ==
                CaptureProcessResult::Ok);
        arrival += frames;
    };
    process(5);
    REQUIRE(drain(engine).size() == 1);
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::SetTrackArm,
                                    .track_id = {10}, .armed = false}));
    if (same_callback_rearm)
        REQUIRE(engine.enqueue_command({.type = CaptureCommandType::SetTrackArm,
                                        .track_id = {10}, .armed = true}));
    process(1);
    CHECK(monitor.channel(0)[0] == 105.0f * (same_callback_rearm ? 1.0f : 31.0f / 32.0f));
    REQUIRE(drain(engine).empty());
    if (!same_callback_rearm)
        REQUIRE(engine.enqueue_command({.type = CaptureCommandType::SetTrackArm,
                                        .track_id = {10}, .armed = true}));
    process(2);
    const auto first = drain(engine);
    REQUIRE(first.size() == 1);
    CHECK(first[0].type == CaptureEventType::TakeCompleted);
    CHECK(first[0].placement_start == SamplePosition{0});
    CHECK(first[0].frame_count == 5);
    process(3);
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop, .sequence = 41}));
    process(3);
    const auto second = drain(engine);
    REQUIRE(second.size() == 2);
    CHECK(second[0].type == CaptureEventType::TakeCompleted);
    CHECK(second[0].placement_start == SamplePosition{same_callback_rearm ? 5 : 6});
    CHECK(second[0].frame_count == (same_callback_rearm ? 6 : 5));
    CHECK(second[1].type == CaptureEventType::Stopped);
    for (const auto& take : {first[0], second[0]}) {
        audio::Buffer<float> captured(1, take.frame_count);
        REQUIRE(engine.copy_audio(take.take, captured.view()));
        std::vector<CapturedMidiEvent> notes(take.frame_count);
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(take.take, notes, copied));
        REQUIRE(copied == take.frame_count);
        for (std::size_t frame = 0; frame < take.frame_count; ++frame) {
            const auto source = take.placement_start.value + 3 + frame;
            CHECK(captured.channel(0)[frame] == 100.0f + source);
            CHECK(notes[frame].event.data()[1] == 40 + source);
            CHECK(notes[frame].take_frame == frame);
        }
    }
}

TEST_CASE("capture disarm waits for the remaining stopped input",
          "[capture-arm-delay]") {
    const auto stop_pending = GENERATE(false, true);
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 5);
    auto config = capture_config(5);
    config.placement_delay_frames = 3;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command({.sequence = 61}));
    audio::Buffer<float> input(1, 5), monitor(1, 5);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    std::uint32_t arrival = 0;
    const auto process = [&](std::uint32_t frames) {
        fill_absolute(input, 100 + arrival);
        midi.clear();
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            auto note = midi::MidiEvent::note_on(0, 40 + arrival + frame, 100);
            note.sample_offset = static_cast<std::int32_t>(frame);
            midi.add(note);
        }
        REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, frames)) ==
                CaptureProcessResult::Ok);
        arrival += frames;
    };
    process(5);
    REQUIRE(drain(engine).size() == 1);
    REQUIRE(transport.set_playing(false) == TransportError::None);
    if (stop_pending)
        REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop, .sequence = 61}));
    process(1);
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::SetTrackArm,
                                    .track_id = {10}, .armed = false}));
    process(1);
    REQUIRE(drain(engine).empty());
    process(1);
    const auto events = drain(engine);
    REQUIRE(events.size() == (stop_pending ? 2 : 1));
    REQUIRE(events[0].type == CaptureEventType::TakeCompleted);
    REQUIRE(events[0].frame_count == 5);
    CHECK(engine.recording() == !stop_pending);
    if (stop_pending)
        CHECK(events[1].type == CaptureEventType::Stopped);
    audio::Buffer<float> captured(1, 5);
    REQUIRE(engine.copy_audio(events[0].take, captured.view()));
    std::array<CapturedMidiEvent, 5> notes;
    std::size_t copied = 0;
    REQUIRE(engine.copy_midi(events[0].take, notes, copied));
    REQUIRE(copied == 5);
    for (std::size_t frame = 0; frame < 5; ++frame) {
        CHECK(captured.channel(0)[frame] == 103.0f + frame);
        CHECK(notes[frame].event.data()[1] == 43 + frame);
        CHECK(notes[frame].take_frame == frame);
    }
}

TEST_CASE("capture validates a wrap before Stop or Disarm can publish",
          "[capture-command-wrap]") {
    const auto loop_end = GENERATE(99, 100, 200);
    const auto delay = GENERATE(0u, 3u);
    const auto command = GENERATE(CaptureCommandType::Stop, CaptureCommandType::SetTrackArm);
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, 50, {true, {0}, {2'940}});
    auto config = capture_config(50);
    config.maximum_take_frames = 250;
    config.placement_delay_frames = delay;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    REQUIRE(engine.enqueue_command({.sequence = 51,
                                    .session = {.loop_enabled = true, .loop_end = {loop_end}}}));
    audio::Buffer<float> input(1, 50), monitor(1, 50);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    for (int index = 0; index < 3; ++index) {
        if (index == 2)
            REQUIRE(engine.enqueue_command({.type = command, .sequence = 51,
                                            .track_id = {10}, .armed = false}));
        fill_absolute(input, 100 + index * 50);
        midi.clear();
        midi.add(midi::MidiEvent::note_on(0, 60 + index, 100));
        REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, 50)) ==
                CaptureProcessResult::Ok);
    }
    const auto events = drain(engine);
    REQUIRE(events.size() == (command == CaptureCommandType::Stop ? 3 : 2));
    CHECK(events[0].type == CaptureEventType::Started);
    CHECK(events[1].type == (loop_end == 100 ? CaptureEventType::TakeCompleted
                                           : CaptureEventType::TakeCancelled));
    CHECK(events[1].frame_count == (loop_end == 100 ? 100 : 100 - delay));
    if (command == CaptureCommandType::Stop)
        CHECK(events[2].type == CaptureEventType::Stopped);
    if (loop_end == 100) {
        audio::Buffer<float> captured(1, 100);
        REQUIRE(engine.copy_audio(events[1].take, captured.view()));
        for (std::size_t frame = 0; frame < 100; ++frame)
            CHECK(captured.channel(0)[frame] == 100.0f + delay + frame);
    } else {
        CHECK(engine.stats().completed_takes == 0);
    }
}

TEST_CASE("capture disarm publishes a take at the ordinary event threshold",
          "[capture-completion-reserve]") {
    constexpr std::uint32_t frames = 4;
    constexpr std::uint32_t loop_frames = 128;
    constexpr std::uint64_t sequence = 33;
    const auto map = constant_map();
    MasterTransport transport;
    prepare_transport(transport, map, frames, {true, {}, map.samples_to_ticks({loop_frames})});
    auto config = capture_config(frames, 1);
    config.tracks[0].monitor = false;
    config.tracks.push_back(config.tracks.front());
    config.tracks[1].track_id = {11};
    config.tracks[1].take_lane_id = {21};
    config.tracks[1].input_channel = 1;
    CaptureEngine engine;
    REQUIRE(engine.prepare(config));
    CaptureCommand start{.type = CaptureCommandType::Start, .sequence = sequence};
    start.session.loop_enabled = true;
    start.session.loop_end = {loop_frames};
    REQUIRE(engine.enqueue_command(start));

    audio::Buffer<float> input(2, frames), monitor(1, frames);
    auto output = monitor.view();
    midi::MidiBuffer midi;
    std::uint32_t block = 0;
    const auto process = [&] {
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            input.channel(0)[frame] = static_cast<float>(100 + block * frames + frame);
            input.channel(1)[frame] = static_cast<float>(200 + block * frames + frame);
        }
        auto note = midi::MidiEvent::note_on(0, static_cast<std::uint8_t>(60 + block), 100);
        note.sample_offset = 1;
        midi.clear();
        midi.add(note);
        REQUIRE(engine.process(read_view(input), output, midi, next_block(transport, frames)) ==
                CaptureProcessResult::Ok);
        ++block;
    };
    process();

    // The accepted Start and these rejected commands exactly fill the ordinary queue.
    std::size_t queued_events = 1;
    while (queued_events < CaptureEngine::kEventQueueCapacity) {
        const auto batch = std::min(CaptureEngine::kCommandQueueCapacity,
                                    CaptureEngine::kEventQueueCapacity - queued_events);
        for (std::size_t index = 0; index < batch; ++index)
            REQUIRE(engine.enqueue_command(
                {.type = CaptureCommandType::Start, .sequence = 1000 + queued_events + index}));
        process();
        queued_events += batch;
    }
    const auto first_blocks = block;
    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::SetTrackArm,
                                    .track_id = config.tracks[0].track_id,
                                    .armed = false}));
    process();

    const auto events = drain(engine);
    REQUIRE(events.size() == CaptureEngine::kEventQueueCapacity + 1);
    CHECK(events.front().type == CaptureEventType::Started);
    CHECK(events.front().sequence == sequence);
    for (std::size_t index = 1; index < CaptureEngine::kEventQueueCapacity; ++index) {
        CHECK(events[index].type == CaptureEventType::CommandRejected);
        CHECK(events[index].sequence == 1000 + index);
    }
    const auto& first_take = events.back();
    REQUIRE(first_take.type == CaptureEventType::TakeCompleted);
    CHECK(engine.recording());

    REQUIRE(engine.enqueue_command({.type = CaptureCommandType::Stop, .sequence = sequence}));
    process();
    const auto stopped = drain(engine);
    REQUIRE(stopped.size() == 2);
    REQUIRE(stopped[0].type == CaptureEventType::TakeCompleted);
    CHECK(stopped[1].type == CaptureEventType::Stopped);
    CHECK(stopped[1].sequence == sequence);
    CHECK(first_take.take != stopped[0].take);

    const auto check_take = [&](const CaptureEvent& take, std::size_t track, std::uint32_t blocks,
                                float first_sample) {
        CHECK(take.sequence == sequence);
        CHECK(take.loop_recording);
        CHECK(take.track_id == config.tracks[track].track_id);
        CHECK(take.take_lane_id == config.tracks[track].take_lane_id);
        CHECK(take.placement_start == SamplePosition{0});
        CHECK(take.channel_count == 1);
        REQUIRE(take.frame_count == blocks * frames);
        REQUIRE(take.midi_event_count == blocks);
        // Read both published handles after Stop has mutated the remaining active track.
        audio::Buffer<float> captured(1, blocks * frames);
        REQUIRE(engine.copy_audio(take.take, captured.view()));
        for (std::uint32_t frame = 0; frame < blocks * frames; ++frame)
            CHECK(captured.channel(0)[frame] == first_sample + static_cast<float>(frame));
        std::vector<CapturedMidiEvent> notes(blocks);
        std::size_t copied = 0;
        REQUIRE(engine.copy_midi(take.take, notes, copied));
        REQUIRE(copied == blocks);
        for (std::uint32_t index = 0; index < copied; ++index) {
            CHECK(notes[index].take_frame == index * frames + 1);
            CHECK(notes[index].event.is_note_on());
            CHECK(notes[index].event.data()[1] == 60 + index);
        }
    };
    check_take(first_take, 0, first_blocks, 100.0f);
    check_take(stopped[0], 1, first_blocks + 1, 200.0f);
    CHECK(engine.stats().completed_takes == 2);
    CHECK(engine.stats().dropped_events == 0);
    CHECK(engine.stats().capacity_failures == 0);
}
