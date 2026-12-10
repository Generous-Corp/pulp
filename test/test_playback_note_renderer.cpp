#include <pulp/midi/block_ops.hpp>
#include <pulp/playback/note_renderer.hpp>
#include <pulp/playback/program_compiler.hpp>

#include "harness/scoped_rt_process_probe.hpp"
#include "timebase_test_helpers.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <tuple>
#include <vector>

using namespace pulp;
using namespace pulp::playback;
using namespace pulp::timebase;
using namespace pulp::timeline;

namespace {

template <typename T, typename E> T take(runtime::Result<T, E> result) {
    if (!result)
        std::abort();
    return std::move(result).value();
}

std::shared_ptr<const CompiledTempoMap> tempo_map() {
    const std::array points{TempoPoint{{0}, 120.0}};
    return shared_compiled_tempo_map(points, RationalRate{48'000, 1});
}

TickPosition tick_at_sample(const CompiledTempoMap& map, std::int64_t sample) {
    return map.samples_to_ticks({sample});
}

std::shared_ptr<const Project> note_project(const CompiledTempoMap& map,
                                            std::vector<NoteEvent> notes,
                                            std::int64_t clip_end_sample = 1'000) {
    auto content = take(MidiContent::create(std::move(notes)));
    const auto clip_duration = tick_at_sample(map, clip_end_sample) - TickPosition{0};
    auto clip = take(Clip::create({20}, {0}, clip_duration, std::move(content)));
    auto track = take(Track::create({10}, "notes", {std::move(clip)}));
    auto sequence = take(Sequence::create({2}, "root", clip_duration, {std::move(track)}));
    return std::make_shared<const Project>(take(
        Project::create(ProjectInput{{1}, "project", 10'000, {2}, {}, {std::move(sequence)}})));
}

NoteEvent note(const CompiledTempoMap& map, std::uint64_t id, std::int64_t start_sample,
               std::int64_t end_sample, std::uint8_t pitch, std::uint8_t channel = 0,
               std::uint16_t velocity = 0xffff) {
    const auto origin = tick_at_sample(map, 0);
    const TickPosition start{(tick_at_sample(map, start_sample) - origin).value};
    const TickPosition end{(tick_at_sample(map, end_sample) - origin).value};
    return {{id}, start, end - start, velocity, pitch, channel};
}

struct ProgramHarness {
    PlaybackProgramStore store;
    DeferredCompileExecutor executor;
    PlaybackProgramCompiler compiler{store, executor, std::chrono::microseconds(0)};

    void publish(std::shared_ptr<const Project> project,
                 std::shared_ptr<const CompiledTempoMap> map, std::uint64_t revision,
                 DirtyTrackSet dirty = {.all = true}) {
        ProgramCompileRequest request;
        request.project = std::move(project);
        request.sequence_id = {2};
        request.tempo_map = std::move(map);
        request.sample_rate = request.tempo_map->sample_rate();
        request.document_revision = revision;
        request.dirty = std::move(dirty);
        REQUIRE(compiler.submit(std::move(request)));
        while (compiler.status().busy)
            executor.run_for(std::chrono::seconds(1), 64);
        INFO("compile error code " << static_cast<int>(compiler.status().last_error.code)
                                   << " item " << compiler.status().last_error.item.value);
        REQUIRE_FALSE(compiler.status().has_error);
    }
};

class TinyBudgetExecutor final : public CompileExecutor {
  public:
    bool submit(std::unique_ptr<CompileTask> incoming,
                std::chrono::steady_clock::time_point) override {
        if (!incoming || task)
            return false;
        task = std::move(incoming);
        return true;
    }

    void run_one_work_unit() {
        if (!task)
            return;
        if (task->run_slice({std::chrono::steady_clock::now() + std::chrono::seconds(1), 1}) ==
            CompileTaskStatus::Complete)
            task.reset();
        ++slice_count;
    }

    std::unique_ptr<CompileTask> task;
    std::size_t slice_count = 0;
};

void prepare_playing_transport(MasterTransport& transport, const CompiledTempoMap& map,
                               std::uint32_t maximum = 1024, LoopRegion loop = {},
                               TickPosition initial = {}) {
    MasterTransportConfig config;
    config.max_buffer_size = maximum;
    config.initially_playing = true;
    config.loop = loop;
    config.initial_position = initial;
    REQUIRE(transport.prepare(map, config) == TransportError::None);
}

TransportSnapshot next_block(MasterTransport& transport, std::uint32_t frames) {
    TransportSnapshot snapshot;
    REQUIRE(transport.begin_block(frames, snapshot) == TransportError::None);
    return snapshot;
}

/// A document of overlapping sustained notes plus short and retriggering notes,
/// so a randomly placed playhead almost always sits inside at least one active
/// note. Every note stays inside its clip (the compiler rejects out-of-clip
/// ranges) and maps to distinct start/end ticks.
constexpr std::int64_t kStressClipEnd = 4'000;

std::shared_ptr<const Project> stress_note_project(const CompiledTempoMap& map) {
    return note_project(map,
                        {
                            note(map, 30, 0, 3'800, 60, 0),     // spans nearly the whole doc
                            note(map, 31, 100, 3'700, 62, 0),   // long, offset onset
                            note(map, 32, 200, 3'900, 64, 1),   // long, other channel
                            note(map, 33, 50, 2'000, 60, 2),    // same pitch, other channel key
                            note(map, 34, 400, 900, 67, 0),     // short
                            note(map, 35, 1'000, 1'200, 69, 0), // short
                            note(map, 36, 500, 1'500, 72, 0),   // retrigger pair on one key
                            note(map, 37, 1'400, 2'500, 72, 0), // folds onto 72 while active
                        },
                        kStressClipEnd);
}

/// Folded per-key sounding extents, built from the exact compiled schedule the
/// renderer plays while sharing none of its flush code. A key may sound only
/// while the playhead sits inside one of its extents, which makes this an
/// independent stuck-note oracle: a discontinuity that fails to release a note
/// strands the playhead outside every extent for a still-sounding key.
struct NoteCoverage {
    std::array<std::vector<std::pair<std::int64_t, std::int64_t>>, 16 * 128> extents;

    bool covers(std::size_t key, std::int64_t sample) const {
        for (const auto& extent : extents[key])
            if (sample >= extent.first && sample < extent.second)
                return true;
        return false;
    }
};

NoteCoverage note_coverage(const PlaybackProgramStore& store, ItemId track_id) {
    NoteCoverage coverage;
    const auto program = store.read();
    REQUIRE(program);
    const auto events = program->find_track(track_id)->arrangement_note_events();
    std::array<int, 16 * 128> depth{};
    std::array<std::int64_t, 16 * 128> open{};
    for (const auto& event : events) {
        const std::size_t key = static_cast<std::size_t>(event.channel) * 128u + event.pitch;
        if (event.kind == NoteProgramEventKind::On) {
            if (depth[key]++ == 0)
                open[key] = event.sample.value;
        } else if (depth[key] > 0 && --depth[key] == 0) {
            coverage.extents[key].push_back({open[key], event.sample.value});
        }
    }
    return coverage;
}

struct EventBytes {
    std::int64_t sample = 0;
    std::array<std::uint8_t, 3> bytes{};
    auto operator<=>(const EventBytes&) const = default;
};

std::vector<EventBytes> render_partition(ProgramHarness& programs, const CompiledTempoMap& map,
                                         std::span<const std::uint32_t> blocks) {
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(64));
    PlaybackProgramBlockLatch latch;
    MasterTransport transport;
    prepare_playing_transport(transport, map, 2048);
    std::vector<EventBytes> result;
    std::int64_t base = 0;
    for (const auto frames : blocks) {
        const auto snapshot = next_block(transport, frames);
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, snapshot).code == NoteRenderCode::Ok);
        for (const auto& event : renderer.events())
            result.push_back(
                {base + event.sample_offset, {event.data()[0], event.data()[1], event.data()[2]}});
        base += frames;
    }
    return result;
}

} // namespace

TEST_CASE("note program compilation is deterministic and note offs win exact-tick ties") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map,
                                  {
                                      note(*map, 31, 30, 50, 62, 2, 0x8000),
                                      note(*map, 30, 10, 30, 60, 1),
                                  }),
                     map, 1);

    const auto program = programs.store.read();
    const auto events = program->find_track({10})->arrangement_note_events();
    REQUIRE(events.size() == 4);
    REQUIRE(events[0].sample == SamplePosition{10});
    REQUIRE(events[0].kind == NoteProgramEventKind::On);
    REQUIRE(events[0].clip_id == ItemId{20});
    REQUIRE(events[0].note_id == ItemId{30});
    REQUIRE(events[1].sample == SamplePosition{30});
    REQUIRE(events[1].kind == NoteProgramEventKind::Off);
    REQUIRE(events[1].note_id == ItemId{30});
    REQUIRE(events[2].sample == SamplePosition{30});
    REQUIRE(events[2].kind == NoteProgramEventKind::On);
    REQUIRE(events[2].note_id == ItemId{31});
}

TEST_CASE("host-mapped same-sample notes follow tick order before event kind") {
    const auto map = tempo_map();
    NoteEvent ending{{30}, {0}, {101}, 0xffff, 60, 0};
    NoteEvent starting{{31}, {100}, {100}, 0xffff, 61, 0};
    ProgramHarness programs;
    programs.publish(note_project(*map, {ending, starting}), map, 1);

    PlaybackProgramBlockLatch latch;
    auto program = latch.begin_block(programs.store);
    const auto compiled = program.program()->find_track({10})->arrangement_note_events();
    REQUIRE(compiled.size() == 4);
    REQUIRE(compiled[1].sample == compiled[2].sample);
    REQUIRE(compiled[1].tick == TickPosition{100});
    REQUIRE(compiled[1].kind == NoteProgramEventKind::On);
    REQUIRE(compiled[2].tick == TickPosition{101});
    REQUIRE(compiled[2].kind == NoteProgramEventKind::Off);

    TransportSnapshot transport;
    transport.tempo_map = map.get();
    transport.sample_rate = map->sample_rate();
    transport.frame_count = 4;
    transport.range_count = 1;
    transport.is_playing = true;
    transport.ranges[0].frame_count = 4;
    transport.ranges[0].timeline_tick_start = {0};
    transport.ranges[0].timeline_tick_end = {102};
    transport.ranges[0].host_tick_start = 0.0;
    transport.ranges[0].host_tick_end = 102.0;
    transport.ranges[0].has_precise_host_ticks = true;
    transport.ranges[0].host_beat_mapping = true;

    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(8));
    REQUIRE(renderer.process(program, transport).code == NoteRenderCode::Ok);
    REQUIRE(renderer.events().size() == 3);
    REQUIRE(renderer.events()[0].is_note_on());
    REQUIRE(renderer.events()[0].data()[1] == 60);
    REQUIRE(renderer.events()[0].sample_offset == 0);
    REQUIRE(renderer.events()[1].is_note_on());
    REQUIRE(renderer.events()[1].data()[1] == 61);
    REQUIRE(renderer.events()[1].sample_offset == 3);
    REQUIRE(renderer.events()[2].is_note_off());
    REQUIRE(renderer.events()[2].data()[1] == 60);
    REQUIRE(renderer.events()[2].sample_offset == 3);
}

TEST_CASE("note renderer preserves native MIDI2 velocity beyond the MIDI1 mirror") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map,
                                  {
                                      note(*map, 30, 10, 20, 60, 0, 0x8000),
                                      note(*map, 31, 30, 40, 62, 0, 0x8001),
                                  }),
                     map, 1);
    MasterTransport transport;
    prepare_playing_transport(transport, *map, 64);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(8));
    PlaybackProgramBlockLatch latch;
    auto program = latch.begin_block(programs.store);

    REQUIRE(renderer.process(program, next_block(transport, 64)).code == NoteRenderCode::Ok);
    const auto& midi1 = renderer.events();
    REQUIRE(midi1.size() == 4);
    REQUIRE(midi1[0].velocity() == midi1[2].velocity());
    REQUIRE(midi1.ump() != nullptr);
    const auto& midi2 = *midi1.ump();
    REQUIRE(midi2.size() == midi1.size());
    REQUIRE(midi2[0].packet.message_type() == midi::UmpMessageType::Midi2ChannelVoice);
    REQUIRE((midi2[0].packet.status() & 0xf0u) == 0x90u);
    REQUIRE(midi2[0].packet.velocity_16() == 0x8000);
    REQUIRE((midi2[2].packet.status() & 0xf0u) == 0x90u);
    REQUIRE(midi2[2].packet.velocity_16() == 0x8001);
    REQUIRE(midi2[0].packet.velocity_16() != midi2[2].packet.velocity_16());
    REQUIRE(midi2[1].sample_offset == midi1[1].sample_offset);
    REQUIRE((midi2[1].packet.status() & 0xf0u) == 0x80u);

    midi::MidiBuffer routed;
    midi::UmpBuffer routed_ump;
    routed.reserve(8);
    routed.set_realtime_capacity_limit(true);
    routed_ump.reserve(8);
    routed_ump.set_realtime_capacity_limit(true);
    routed.attach_ump(&routed_ump);
    REQUIRE(midi::copy_midi_block(midi1, routed));
    REQUIRE(routed.size() == midi1.size());
    REQUIRE(routed_ump.size() == midi2.size());
    REQUIRE(routed_ump[0].packet.velocity_16() == 0x8000);
    REQUIRE(routed_ump[2].packet.velocity_16() == 0x8001);
}

TEST_CASE("precise host tick end retains an included rounded-boundary note") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map, {note(*map, 30, 500, 750, 60)}), map, 1);

    PlaybackProgramBlockLatch latch;
    auto program = latch.begin_block(programs.store);
    const auto source_events = program.program()->find_track({10})->arrangement_note_events();
    REQUIRE(source_events.size() == 2);
    const auto event_tick = source_events[0].tick;

    TransportSnapshot transport;
    transport.tempo_map = map.get();
    transport.sample_rate = map->sample_rate();
    transport.frame_count = 1'024;
    transport.is_playing = true;
    transport.range_count = 1;
    transport.ranges[0].frame_count = transport.frame_count;
    transport.ranges[0].timeline_tick_start = {event_tick.value - 20};
    transport.ranges[0].timeline_tick_end = event_tick;
    transport.ranges[0].host_beat_mapping = true;
    transport.ranges[0].host_tick_start = static_cast<double>(event_tick.value - 20);
    transport.ranges[0].host_tick_end = static_cast<double>(event_tick.value) + 0.48;
    transport.ranges[0].has_precise_host_ticks = true;

    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(8));
    std::uint32_t mapped_offset = 0;
    REQUIRE(host_mapped_output_offset_for_tick(transport.ranges[0], source_events[0].tick,
                                               mapped_offset));
    REQUIRE(mapped_offset == 1'000);
    REQUIRE(renderer.process(program, transport).code == NoteRenderCode::Ok);
    REQUIRE(renderer.events().size() == 1);
    REQUIRE(renderer.events()[0].is_note_on());
    REQUIRE(renderer.events()[0].sample_offset == 1'000);
}

TEST_CASE("many note merge sort advances one charged work unit per slice") {
    const auto map = tempo_map();
    std::vector<NoteEvent> notes;
    constexpr std::size_t note_count = 257;
    notes.reserve(note_count);
    for (std::size_t index = 0; index < note_count; ++index) {
        const auto start = static_cast<std::int64_t>(index * 2);
        // Descending durations make the compiler's generated off stream
        // maximally different from the MidiContent start ordering.
        const auto end = static_cast<std::int64_t>(2'000 - index);
        notes.push_back(
            note(*map, 1'000 + index, start, end, static_cast<std::uint8_t>(index % 128)));
    }

    PlaybackProgramStore store;
    TinyBudgetExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = note_project(*map, std::move(notes), 2'100);
    request.sequence_id = {2};
    request.tempo_map = map;
    request.sample_rate = map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(std::move(request)));
    while (compiler.status().busy && executor.slice_count < 100'000) {
        executor.run_one_work_unit();
    }

    REQUIRE_FALSE(compiler.status().busy);
    REQUIRE(executor.slice_count > note_count * 4);
    const auto program = store.read();
    REQUIRE(program);
    const auto events = program->find_track({10})->arrangement_note_events();
    REQUIRE(events.size() == note_count * 2);
    REQUIRE(std::is_sorted(events.begin(), events.end(), note_program_event_less));
    for (std::size_t index = 1; index < events.size(); ++index) {
        if (events[index - 1].sample == events[index].sample)
            REQUIRE_FALSE(note_program_event_less(events[index], events[index - 1]));
    }
}

TEST_CASE("note renderer golden stream is invariant under variable block partitioning") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map,
                                  {
                                      note(*map, 30, 10, 30, 60, 0),
                                      note(*map, 31, 30, 50, 62, 1, 0x8000),
                                      note(*map, 32, 80, 100, 64, 2, 1),
                                  }),
                     map, 1);

    constexpr std::array one{std::uint32_t{128}};
    constexpr std::array varied{std::uint32_t{1}, std::uint32_t{64}, std::uint32_t{17},
                                std::uint32_t{46}};
    const auto golden = render_partition(programs, *map, one);
    const auto partitioned = render_partition(programs, *map, varied);
    REQUIRE(partitioned == golden);
    REQUIRE(golden.size() == 6);
    REQUIRE(golden[0] == EventBytes{10, {0x90, 60, 127}});
    // When an end and a start share one exact tick, the physical release still
    // precedes the onset after tick-aware ordering is applied.
    REQUIRE(golden[1] == EventBytes{30, {0x80, 60, 0}});
    REQUIRE(golden[2] == EventBytes{30, {0x91, 62, 64}});
    REQUIRE(golden[5] == EventBytes{100, {0x82, 64, 0}});
}

TEST_CASE("one loop wrap flushes old notes before emitting the second range") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map,
                                  {
                                      note(*map, 30, 0, 5, 62),
                                      note(*map, 31, 95, 115, 60),
                                  }),
                     map, 1);

    const LoopRegion loop{true, {0}, tick_at_sample(*map, 100)};
    MasterTransport transport;
    prepare_playing_transport(transport, *map, 20, loop, tick_at_sample(*map, 90));
    const auto snapshot = next_block(transport, 20);
    REQUIRE(snapshot.range_count == 2);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(16));
    PlaybackProgramBlockLatch latch;
    auto program = latch.begin_block(programs.store);
    REQUIRE(renderer.process(program, snapshot).code == NoteRenderCode::Ok);
    REQUIRE(renderer.events().size() == 4);
    REQUIRE(renderer.events()[0].sample_offset == 5);
    REQUIRE(renderer.events()[0].is_note_on());
    REQUIRE(renderer.events()[0].note() == 60);
    REQUIRE(renderer.events()[1].sample_offset == 10);
    REQUIRE(renderer.events()[1].is_note_off());
    REQUIRE(renderer.events()[1].note() == 60);
    REQUIRE(renderer.events()[2].sample_offset == 10);
    REQUIRE(renderer.events()[2].is_note_on());
    REQUIRE(renderer.events()[2].note() == 62);
    REQUIRE(renderer.events()[3].sample_offset == 15);
    REQUIRE(renderer.events()[3].is_note_off());
}

TEST_CASE("seek stop and program adoption release notes without Phase 1 chase") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map, {note(*map, 30, 10, 100, 60)}), map, 1);
    MasterTransport transport;
    prepare_playing_transport(transport, *map, 128);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(16));
    PlaybackProgramBlockLatch latch;

    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 20)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().size() == 1);
        REQUIRE(renderer.events()[0].is_note_on());
    }
    REQUIRE(transport.seek(tick_at_sample(*map, 50)) == TransportError::None);
    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 20)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().size() == 1);
        REQUIRE(renderer.events()[0].is_note_off());
        REQUIRE_FALSE(renderer.has_active_notes());
    }
    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 40)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().empty()); // note-off at 100 has no chased note-on.
    }

    REQUIRE(transport.seek({0}) == TransportError::None);
    {
        auto program = latch.begin_block(programs.store);
        (void)renderer.process(program, next_block(transport, 20));
        REQUIRE(renderer.has_active_notes());
    }
    programs.publish(note_project(*map, {}), map, 2, {false, {{10}}});
    {
        auto program = latch.begin_block(programs.store);
        const auto result = renderer.process(program, next_block(transport, 20));
        REQUIRE(result.adoption == ShellAdoptionResult::Adopted);
        REQUIRE(renderer.events().size() == 1);
        REQUIRE(renderer.events()[0].is_note_off());
        REQUIRE_FALSE(renderer.has_active_notes());
    }

    REQUIRE(transport.seek({0}) == TransportError::None);
    programs.publish(note_project(*map, {note(*map, 40, 10, 100, 60)}), map, 3, {false, {{10}}});
    {
        auto program = latch.begin_block(programs.store);
        (void)renderer.process(program, next_block(transport, 20));
        REQUIRE(renderer.has_active_notes());
    }
    REQUIRE(transport.set_playing(false) == TransportError::None);
    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 64)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().size() == 1);
        REQUIRE(renderer.events()[0].is_note_off());
        REQUIRE_FALSE(renderer.has_active_notes());
    }
}

TEST_CASE("renderer overflow retains a deterministic prefix then flushes delivered state") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map,
                                  {
                                      note(*map, 30, 10, 100, 60),
                                      note(*map, 31, 10, 100, 61),
                                  }),
                     map, 1);
    MasterTransport transport;
    prepare_playing_transport(transport, *map, 128);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(1));
    PlaybackProgramBlockLatch latch;
    {
        auto program = latch.begin_block(programs.store);
        const auto result = renderer.process(program, next_block(transport, 20));
        REQUIRE(result.code == NoteRenderCode::OutputOverflow);
        REQUIRE(result.emitted_events == 1);
        REQUIRE(result.dropped_events == 1);
        REQUIRE(renderer.events()[0].note() == 60);
        REQUIRE(renderer.events().ump() != nullptr);
        REQUIRE(renderer.events().ump()->size() == renderer.events().size());
        REQUIRE((*renderer.events().ump())[0].packet.note_number() == 60);
    }
    {
        auto program = latch.begin_block(programs.store);
        const auto result = renderer.process(program, next_block(transport, 20));
        REQUIRE(result.code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().size() == 1);
        REQUIRE(renderer.events()[0].is_note_off());
        REQUIRE(renderer.events()[0].note() == 60);
        REQUIRE(renderer.events().ump()->size() == renderer.events().size());
        REQUIRE(((*renderer.events().ump())[0].packet.status() & 0xf0u) == 0x80u);
        REQUIRE_FALSE(renderer.has_active_notes());
    }
}

TEST_CASE("overlapping MIDI keys release only at the final off and preserve retrigger ties") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map,
                                  {
                                      note(*map, 30, 10, 50, 60),
                                      note(*map, 31, 30, 70, 60),
                                      note(*map, 32, 70, 90, 60),
                                  }),
                     map, 1);
    MasterTransport transport;
    prepare_playing_transport(transport, *map, 128);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(16));
    PlaybackProgramBlockLatch latch;

    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 40)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().size() == 1); // second logical onset is folded.
        REQUIRE(renderer.events()[0].is_note_on());
        REQUIRE(renderer.events()[0].sample_offset == 10);
    }
    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 20)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().empty()); // first logical off leaves one overlap active.
        REQUIRE(renderer.has_active_notes());
    }
    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 20)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().size() == 2);
        REQUIRE(renderer.events()[0].sample_offset == 10);
        REQUIRE(renderer.events()[0].is_note_off());
        REQUIRE(renderer.events()[1].sample_offset == 10);
        REQUIRE(renderer.events()[1].is_note_on());
        REQUIRE(renderer.has_active_notes());
    }
    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 20)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().size() == 1);
        REQUIRE(renderer.events()[0].sample_offset == 10);
        REQUIRE(renderer.events()[0].is_note_off());
        REQUIRE_FALSE(renderer.has_active_notes());
    }
}

TEST_CASE("overlap adoption emits one physical flush and clears every logical count") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map,
                                  {
                                      note(*map, 30, 10, 100, 60),
                                      note(*map, 31, 20, 110, 60),
                                  }),
                     map, 1);
    MasterTransport transport;
    prepare_playing_transport(transport, *map, 128);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(16));
    PlaybackProgramBlockLatch latch;
    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 40)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().size() == 1);
        REQUIRE(renderer.has_active_notes());
    }
    programs.publish(note_project(*map, {}), map, 2, {false, {{10}}});
    {
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, next_block(transport, 20)).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().size() == 1);
        REQUIRE(renderer.events()[0].is_note_off());
        REQUIRE_FALSE(renderer.has_active_notes());
    }
}

TEST_CASE("logical overlap saturation fails closed in the same block") {
    const auto map = tempo_map();
    std::vector<NoteEvent> notes;
    notes.reserve(ArrangementNoteRenderer::maximum_logical_overlap + 1u);
    for (std::uint16_t index = 0; index <= ArrangementNoteRenderer::maximum_logical_overlap;
         ++index) {
        notes.push_back(note(*map, 1000u + index, 10, 100, 60));
    }
    ProgramHarness programs;
    programs.publish(note_project(*map, std::move(notes)), map, 1);
    MasterTransport transport;
    prepare_playing_transport(transport, *map, 128);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(4));
    PlaybackProgramBlockLatch latch;

    auto program = latch.begin_block(programs.store);
    const auto result = renderer.process(program, next_block(transport, 20));
    REQUIRE(result.code == NoteRenderCode::ActiveStateOverflow);
    REQUIRE(renderer.events().size() == 2);
    REQUIRE(renderer.events()[0].is_note_on());
    REQUIRE(renderer.events()[0].sample_offset == 10);
    REQUIRE(renderer.events()[1].is_note_off());
    REQUIRE(renderer.events()[1].sample_offset == 10);
    REQUIRE_FALSE(renderer.has_active_notes());
}

TEST_CASE("renderer rejects malformed transport ranges and tempo-map identity mismatch") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map, {note(*map, 30, 10, 100, 60)}), map, 1);
    PlaybackProgramBlockLatch latch;
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(16));

    MasterTransport valid_transport;
    prepare_playing_transport(valid_transport, *map, 128);
    auto valid = next_block(valid_transport, 64);
    auto program = latch.begin_block(programs.store);
    REQUIRE(renderer.process(program, valid).code == NoteRenderCode::Ok);

    auto malformed = valid;
    malformed.block_index += 1;
    malformed.range_count = 2;
    malformed.ranges[1] = {};
    const auto malformed_result = renderer.process(program, malformed);
    REQUIRE(malformed_result.code == NoteRenderCode::InvalidTransport);
    REQUIRE(renderer.events().size() == 1); // active note failed closed at offset zero.
    REQUIRE(renderer.events()[0].is_note_off());

    const auto other_map = tempo_map();
    MasterTransport mismatched_transport;
    prepare_playing_transport(mismatched_transport, *other_map, 128);
    const auto mismatch = renderer.process(program, next_block(mismatched_transport, 64));
    REQUIRE(mismatch.code == NoteRenderCode::TempoMapMismatch);
    REQUIRE(mismatch.adoption == ShellAdoptionResult::Rejected);
    REQUIRE(renderer.events().empty());

    auto largest_representable = valid;
    largest_representable.block_index += 3;
    largest_representable.frame_count =
        static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    largest_representable.ranges[0].frame_count = largest_representable.frame_count;
    largest_representable.range_count = 1;
    largest_representable.is_playing = false;
    REQUIRE(renderer.process(program, largest_representable).code == NoteRenderCode::Ok);

    auto negative_offset_risk = largest_representable;
    negative_offset_risk.block_index += 1;
    ++negative_offset_risk.frame_count;
    negative_offset_risk.ranges[0].frame_count = negative_offset_risk.frame_count;
    REQUIRE(renderer.process(program, negative_offset_risk).code ==
            NoteRenderCode::InvalidTransport);
    REQUIRE(renderer.events().empty());
    REQUIRE(renderer.events().ump()->empty());
}

TEST_CASE("note range offsets are exact at signed sample-position extremes") {
    using timebase::SamplePosition;
    std::uint32_t offset = 999;
    constexpr auto low = std::numeric_limits<std::int64_t>::min();
    constexpr auto high = std::numeric_limits<std::int64_t>::max();

    REQUIRE(playback::detail::note_event_offset_in_range(SamplePosition{low + 63},
                                                         SamplePosition{low}, 64, offset));
    REQUIRE(offset == 63);
    REQUIRE_FALSE(playback::detail::note_event_offset_in_range(SamplePosition{low + 64},
                                                               SamplePosition{low}, 64, offset));
    REQUIRE(playback::detail::note_event_offset_in_range(SamplePosition{high},
                                                         SamplePosition{high - 63}, 64, offset));
    REQUIRE(offset == 63);
    REQUIRE_FALSE(playback::detail::note_event_offset_in_range(SamplePosition{low},
                                                               SamplePosition{high}, 64, offset));
    REQUIRE_FALSE(playback::detail::note_event_offset_in_range(SamplePosition{high},
                                                               SamplePosition{low}, 64, offset));
}

TEST_CASE("renderer process is allocation and lock free after prepare") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map, {note(*map, 30, 10, 30, 60)}), map, 1);
    MasterTransport transport;
    prepare_playing_transport(transport, *map, 128);
    const auto snapshot = next_block(transport, 64);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(16));
    PlaybackProgramBlockLatch latch;
    auto program = latch.begin_block(programs.store);

    std::size_t allocations = 1;
    {
        test::ScopedRtProcessProbe probe;
        REQUIRE(renderer.process(program, snapshot).code == NoteRenderCode::Ok);
        allocations = probe.allocation_count();
    }
    REQUIRE(allocations == 0);
}

TEST_CASE("no stuck notes under randomized seek and loop stress", "[playback][rt-safety][stress]") {
    const auto map = tempo_map();

    ProgramHarness programs;
    programs.publish(stress_note_project(*map), map, 1);

    constexpr std::uint32_t max_block = 256;
    constexpr int ops_per_seed = 600;

    // A physical stream with no stuck notes is a clean per-key toggle: a note-on
    // is only ever emitted for an idle key, a note-off only for a sounding key,
    // so net stays in {0,1} and every on is eventually matched by an off. A
    // leaked (stuck) note shows up as either an out-of-order toggle mid-run or a
    // key left at net==1 after the terminal flush.
    std::array<int, 16 * 128> net{};

    // Independent stuck-note oracle. The toggle invariant alone is vacuous for
    // the seek/loop-flush contract: the renderer folds logical overlaps, so its
    // physical stream stays a clean per-key toggle whether or not a
    // discontinuity releases stranded notes — and a terminal stop-flush always
    // rebalances the counts. Coverage is the missing dimension.
    const auto coverage = note_coverage(programs.store, {10});
    const auto covered = [&](std::size_t key, std::int64_t sample) {
        return coverage.covers(key, sample);
    };

    // Aggregate non-vacuity witnesses across every seed. They prove the fuzz
    // actually drove the risky paths (live notes across a seek, and loop wraps),
    // not just a stream that was empty or already released.
    std::uint64_t total_on_all = 0;
    std::uint64_t total_off_all = 0;
    std::uint64_t saw_active_blocks = 0;
    std::uint64_t seeks_over_active_notes = 0;
    std::uint64_t loop_wrap_blocks = 0;
    std::uint64_t loop_wrap_over_active = 0;

    // Fixed seeds only — CI must be bit-for-bit reproducible. A red here on any
    // seed is a real stuck-note defect, not a flake.
    constexpr std::array<std::uint32_t, 8> seeds{1u,        42u,        1337u, 2024u,
                                                 0xC0FFEEu, 0xBADF00Du, 7u,    99991u};

    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(4'096)); // ample: this document never overflows a block

    for (const auto seed : seeds) {
        renderer.reset();
        net.fill(0);
        MasterTransport transport;
        prepare_playing_transport(transport, *map, max_block);
        PlaybackProgramBlockLatch latch;

        std::uint64_t seed_on = 0;
        std::uint64_t seed_off = 0;
        std::mt19937 rng{seed};

        // Consume one processed block: drive the toggle invariant over every
        // emitted physical event and fold in the per-key balance.
        const auto consume_block = [&](std::uint32_t frames) {
            const auto snapshot = next_block(transport, frames);
            if (snapshot.range_count == 2) {
                ++loop_wrap_blocks;
                if (renderer.has_active_notes())
                    ++loop_wrap_over_active;
            }
            auto program = latch.begin_block(programs.store);
            const auto result = renderer.process(program, snapshot);
            REQUIRE(result.code == NoteRenderCode::Ok);
            for (const auto& event : renderer.events()) {
                const std::size_t key =
                    static_cast<std::size_t>(event.channel()) * 128u + event.note();
                if (event.is_note_on()) {
                    REQUIRE(net[key] == 0); // never two ons without an off between
                    net[key] = 1;
                    ++seed_on;
                } else if (event.is_note_off()) {
                    REQUIRE(net[key] == 1); // never an off without a live note
                    net[key] = 0;
                    ++seed_off;
                }
            }
            if (renderer.has_active_notes())
                ++saw_active_blocks;

            // Coverage oracle: every key still sounding at the end of a playing
            // block must have a note covering the playhead's last played sample.
            // A dropped seek/loop-wrap flush strands a note here — the playhead
            // has moved past that note's extent yet the key is still ON. Only the
            // stuck direction is checked: a note whose onset precedes the new
            // range is deliberately not chased, so covered-but-silent is legal.
            if (snapshot.is_playing) {
                const auto& last = snapshot.ranges[snapshot.range_count - 1];
                const std::int64_t playhead_last = last.timeline_sample_start.value +
                                                   static_cast<std::int64_t>(last.frame_count) - 1;
                for (std::size_t key = 0; key < net.size(); ++key)
                    if (net[key] == 1)
                        REQUIRE(covered(key, playhead_last));
            }
        };

        for (int op = 0; op < ops_per_seed; ++op) {
            switch (rng() % 4u) {
            case 0: { // seek to a random position across (and past) the document
                if (renderer.has_active_notes())
                    ++seeks_over_active_notes;
                const std::int64_t target = static_cast<std::int64_t>(rng() % 4'400u);
                REQUIRE(transport.seek(tick_at_sample(*map, target)) == TransportError::None);
                break;
            }
            case 1: { // randomly (un)set a loop region; skip regions the
                      // transport legitimately rejects (too short / inverted).
                LoopRegion loop;
                loop.enabled = (rng() % 2u) == 0u;
                if (loop.enabled) {
                    const std::int64_t start = static_cast<std::int64_t>(rng() % 2'500u);
                    const std::int64_t length =
                        static_cast<std::int64_t>(max_block + rng() % (max_block * 4u));
                    loop.start = tick_at_sample(*map, start);
                    loop.end = tick_at_sample(*map, start + length);
                }
                (void)transport.set_loop(loop); // rejected loops simply do not apply
                break;
            }
            case 2: // toggle transport play state to exercise the stop-flush path
                (void)transport.set_playing((rng() % 2u) == 0u);
                break;
            default:
                break; // no control change this op — just advance blocks
            }

            const int blocks = 1 + static_cast<int>(rng() % 3u);
            for (int b = 0; b < blocks; ++b)
                consume_block(1u + rng() % max_block);
        }

        // Terminal flush: stopping releases every sounding note in one block.
        REQUIRE(transport.set_playing(false) == TransportError::None);
        consume_block(max_block);

        // Per-seed correctness invariant: nothing left sounding, balanced stream.
        REQUIRE_FALSE(renderer.has_active_notes());
        REQUIRE(std::all_of(net.begin(), net.end(), [](int v) { return v == 0; }));
        REQUIRE(seed_on == seed_off);
        REQUIRE(seed_on > 0);

        total_on_all += seed_on;
        total_off_all += seed_off;
    }

    // Non-vacuity: the run genuinely emitted a balanced stream, held notes
    // active, seeked out of sounding notes, and wrapped a loop while notes
    // were live. If any of these were zero the test would be asserting nothing
    // interesting and must be strengthened.
    REQUIRE(total_on_all == total_off_all);
    REQUIRE(total_on_all > 0);
    REQUIRE(saw_active_blocks > 0);
    REQUIRE(seeks_over_active_notes > 0);
    REQUIRE(loop_wrap_blocks > 0);
    REQUIRE(loop_wrap_over_active > 0);
}

TEST_CASE("compiler rejects note ranges outside their clip and sub-sample notes") {
    const auto map = tempo_map();
    ProgramHarness programs;
    auto outside = note(*map, 30, 900, 1'100, 60);
    auto project = note_project(*map, {outside}, 1'000);
    ProgramCompileRequest request;
    request.project = project;
    request.sequence_id = {2};
    request.tempo_map = map;
    request.sample_rate = map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(programs.compiler.submit(std::move(request)));
    while (programs.compiler.status().busy)
        programs.executor.run_for(std::chrono::seconds(1), 64);
    REQUIRE(programs.compiler.status().has_error);
    REQUIRE(programs.compiler.status().last_error.code == CompileErrorCode::InvalidStructure);
    REQUIRE(programs.compiler.status().last_error.item == ItemId{30});

    ProgramHarness sub_sample_programs;
    NoteEvent sub_sample{{31}, {1}, {1}, 0xffff, 60, 0};
    auto sub_sample_project = note_project(*map, {sub_sample}, 1'000);
    ProgramCompileRequest sub_request;
    sub_request.project = sub_sample_project;
    sub_request.sequence_id = {2};
    sub_request.tempo_map = map;
    sub_request.sample_rate = map->sample_rate();
    sub_request.document_revision = 1;
    sub_request.dirty.all = true;
    REQUIRE(sub_sample_programs.compiler.submit(std::move(sub_request)));
    while (sub_sample_programs.compiler.status().busy)
        sub_sample_programs.executor.run_for(std::chrono::seconds(1), 64);
    REQUIRE(sub_sample_programs.compiler.status().has_error);
    REQUIRE(sub_sample_programs.compiler.status().last_error.item == ItemId{31});
}

namespace {

struct PhysicalNote {
    std::int32_t sample_offset = 0;
    bool note_on = false;
};

void prepare_scrub_transport(MasterTransport& transport, const CompiledTempoMap& map,
                             std::uint32_t maximum) {
    MasterTransportConfig config;
    config.max_buffer_size = maximum;
    config.initially_playing = false;
    REQUIRE(transport.prepare(map, config) == TransportError::None);
}

} // namespace

TEST_CASE("a scrub window restart releases the notes it strands") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map, {note(*map, 40, 1'100, 3'800, 62, 0)}, 4'000), map, 1);

    constexpr std::uint32_t max_block = 256;
    constexpr std::uint32_t window = 512;
    MasterTransport transport;
    prepare_scrub_transport(transport, *map, max_block);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(64));
    PlaybackProgramBlockLatch latch;
    REQUIRE(transport.begin_scrub(window, tick_at_sample(*map, 1'000)) == TransportError::None);

    const auto consume = [&](std::uint32_t frames) {
        const auto snapshot = next_block(transport, frames);
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, snapshot).code == NoteRenderCode::Ok);
        std::vector<PhysicalNote> events;
        for (const auto& event : renderer.events())
            events.push_back({event.sample_offset, event.is_note_on()});
        return events;
    };

    // The first window sounds the note: its onset falls inside the window.
    const auto opening = consume(max_block);
    REQUIRE(opening.size() == 1);
    REQUIRE(opening[0].sample_offset == 100);
    REQUIRE(opening[0].note_on);
    REQUIRE(renderer.has_active_notes());

    REQUIRE(consume(max_block).empty()); // rest of the window: nothing new
    REQUIRE(renderer.has_active_notes());

    // Restarting the window rewinds the playhead behind the sounding note. The
    // restart must release it at the window boundary before re-attacking it.
    const auto restarted = consume(max_block);
    REQUIRE(restarted.size() == 2);
    REQUIRE(restarted[0].sample_offset == 0);
    REQUIRE_FALSE(restarted[0].note_on);
    REQUIRE(restarted[1].sample_offset == 100);
    REQUIRE(restarted[1].note_on);

    // Releasing the drag stops the playhead and leaves nothing sounding.
    REQUIRE(transport.end_scrub() == TransportError::None);
    const auto released = consume(max_block);
    REQUIRE(released.size() == 1);
    REQUIRE_FALSE(released[0].note_on);
    REQUIRE_FALSE(renderer.has_active_notes());
}

TEST_CASE("a scrub window does not chase a note that started before it") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map, {note(*map, 40, 0, 3'800, 62, 0)}, 4'000), map, 1);

    MasterTransport transport;
    prepare_scrub_transport(transport, *map, 256);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(64));
    PlaybackProgramBlockLatch latch;
    REQUIRE(transport.begin_scrub(512, tick_at_sample(*map, 1'000)) == TransportError::None);

    // Scrub inherits the transport's seek semantics rather than inventing a
    // chase: a window that opens mid-note is silent for that note.
    for (int step = 0; step < 6; ++step) {
        const auto snapshot = next_block(transport, 256);
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, snapshot).code == NoteRenderCode::Ok);
        REQUIRE(renderer.events().empty());
        REQUIRE_FALSE(renderer.has_active_notes());
    }
}

TEST_CASE("no stuck notes under randomized scrub stress", "[playback][rt-safety][stress]") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(stress_note_project(*map), map, 1);

    constexpr std::uint32_t max_block = 256;
    constexpr int ops_per_seed = 600;

    std::array<int, 16 * 128> net{};
    const auto coverage = note_coverage(programs.store, {10});

    // Non-vacuity witnesses aggregated across seeds: they prove the fuzz drove
    // the scrub-specific risky paths (windows restarting under sounding notes,
    // and restarts that split a block) rather than an idle or silent stream.
    std::uint64_t total_on_all = 0;
    std::uint64_t total_off_all = 0;
    std::uint64_t scrub_blocks = 0;
    std::uint64_t scrub_restarts = 0;
    std::uint64_t restarts_over_active_notes = 0;
    std::uint64_t split_scrub_blocks = 0;

    // Fixed seeds only — CI must be bit-for-bit reproducible. A red here on any
    // seed is a real stuck-note defect, not a flake.
    constexpr std::array<std::uint32_t, 8> seeds{3u,     11u,      1'234u,   2'718u,
                                                 0xFEEDu, 0xD1CEDu, 314'159u, 65'537u};

    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(4'096));

    for (const auto seed : seeds) {
        renderer.reset();
        net.fill(0);
        MasterTransport transport;
        prepare_scrub_transport(transport, *map, max_block);
        PlaybackProgramBlockLatch latch;

        std::uint64_t seed_on = 0;
        std::uint64_t seed_off = 0;
        std::mt19937 rng{seed};

        const auto consume_block = [&](std::uint32_t frames) {
            const auto snapshot = next_block(transport, frames);
            const bool had_active = renderer.has_active_notes();
            if (snapshot.scrubbing) {
                ++scrub_blocks;
                if (snapshot.range_count == 2)
                    ++split_scrub_blocks;
                for (std::uint8_t index = 0; index < snapshot.range_count; ++index) {
                    if (!snapshot.ranges[index].discontinuity)
                        continue;
                    ++scrub_restarts;
                    if (had_active)
                        ++restarts_over_active_notes;
                }
            }
            auto program = latch.begin_block(programs.store);
            const auto result = renderer.process(program, snapshot);
            REQUIRE(result.code == NoteRenderCode::Ok);
            for (const auto& event : renderer.events()) {
                const std::size_t key =
                    static_cast<std::size_t>(event.channel()) * 128u + event.note();
                if (event.is_note_on()) {
                    REQUIRE(net[key] == 0); // never two ons without an off between
                    net[key] = 1;
                    ++seed_on;
                } else if (event.is_note_off()) {
                    REQUIRE(net[key] == 1); // never an off without a live note
                    net[key] = 0;
                    ++seed_off;
                }
            }

            // Coverage oracle: a key still sounding once the block ends must
            // have a note covering the playhead's last played sample. A window
            // restart that fails to release its stranded notes rewinds the
            // playhead out from under a sounding key and trips this. Only the
            // stuck direction is checked — a window that opens mid-note is
            // deliberately silent, so covered-but-silent is legal.
            if (snapshot.is_playing) {
                const auto& last = snapshot.ranges[snapshot.range_count - 1];
                const std::int64_t playhead_last = last.timeline_sample_start.value +
                                                   static_cast<std::int64_t>(last.frame_count) - 1;
                for (std::size_t key = 0; key < net.size(); ++key)
                    if (net[key] == 1)
                        REQUIRE(coverage.covers(key, playhead_last));
            }
        };

        const auto random_tick = [&] {
            return tick_at_sample(*map, static_cast<std::int64_t>(rng() % 4'400u));
        };

        for (int op = 0; op < ops_per_seed; ++op) {
            switch (rng() % 6u) {
            case 0: { // start (or restart) a drag with a fresh window length
                const auto window = max_block + rng() % (max_block * 4u);
                REQUIRE(transport.begin_scrub(window, random_tick()) == TransportError::None);
                break;
            }
            case 1: // move the drag; a no-op when no drag is in progress
                (void)transport.scrub_to(random_tick());
                break;
            case 2: // release the drag
                REQUIRE(transport.end_scrub() == TransportError::None);
                break;
            case 3: // an explicit reposition that outranks the window in flight
                REQUIRE(transport.seek(random_tick()) == TransportError::None);
                break;
            case 4: // scrubbing over a rolling transport and over a stopped one
                (void)transport.set_playing((rng() % 2u) == 0u);
                break;
            default: { // loop wrapping is suspended during a drag, live after it
                LoopRegion loop;
                loop.enabled = (rng() % 2u) == 0u;
                if (loop.enabled) {
                    const std::int64_t start = static_cast<std::int64_t>(rng() % 2'500u);
                    const std::int64_t length =
                        static_cast<std::int64_t>(max_block + rng() % (max_block * 4u));
                    loop.start = tick_at_sample(*map, start);
                    loop.end = tick_at_sample(*map, start + length);
                }
                (void)transport.set_loop(loop); // rejected loops simply do not apply
                break;
            }
            }

            const int blocks = 1 + static_cast<int>(rng() % 3u);
            for (int b = 0; b < blocks; ++b)
                consume_block(1u + rng() % max_block);
        }

        // Terminal release: ending the drag and stopping releases every
        // sounding note in one block.
        REQUIRE(transport.end_scrub() == TransportError::None);
        REQUIRE(transport.set_playing(false) == TransportError::None);
        consume_block(max_block);

        REQUIRE_FALSE(renderer.has_active_notes());
        REQUIRE(std::all_of(net.begin(), net.end(), [](int v) { return v == 0; }));
        REQUIRE(seed_on == seed_off);
        REQUIRE(seed_on > 0);

        total_on_all += seed_on;
        total_off_all += seed_off;
    }

    REQUIRE(total_on_all == total_off_all);
    REQUIRE(total_on_all > 0);
    REQUIRE(scrub_blocks > 0);
    REQUIRE(scrub_restarts > 0);
    REQUIRE(restarts_over_active_notes > 0);
    REQUIRE(split_scrub_blocks > 0);
}

TEST_CASE("scrub note rendering is allocation free after prepare") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map, {note(*map, 40, 1'100, 3'800, 62, 0)}, 4'000), map, 1);

    MasterTransport transport;
    prepare_scrub_transport(transport, *map, 300);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(64));
    PlaybackProgramBlockLatch latch;
    REQUIRE(transport.begin_scrub(1'024, tick_at_sample(*map, 1'000)) == TransportError::None);
    for (int step = 0; step < 3; ++step) {
        const auto warm = next_block(transport, 300);
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, warm).code == NoteRenderCode::Ok);
    }
    REQUIRE(renderer.has_active_notes());

    // The probed block both restarts the window mid-block and flushes a
    // sounding note, which is the allocation-prone combination.
    const auto snapshot = next_block(transport, 300);
    REQUIRE(snapshot.range_count == 2);
    auto program = latch.begin_block(programs.store);
    std::size_t allocations = 1;
    NoteRenderCode code = NoteRenderCode::NotPrepared;
    {
        test::ScopedRtProcessProbe probe;
        code = renderer.process(program, snapshot).code;
        allocations = probe.allocation_count();
    }
    REQUIRE(code == NoteRenderCode::Ok);
    REQUIRE(allocations == 0);
}

namespace {

// One bar of 4/4 at 120 BPM against a 48 kHz document clock, which is the
// tempo_map() every case in this file renders against. Each quantity below is
// arithmetic on that tempo, that sample rate and kTicksPerQuarter, so the
// expected sample positions asserted further down are derived from the document
// rather than read back out of the code under test.
//
//   quarter = 705'600 ticks = 0.5 s = 24'000 samples
//   => one tick = 5/147 sample, exact for every tick that is a multiple of 147
constexpr std::int64_t kFeelQuarterTicks = kTicksPerQuarter;        // 705'600
constexpr std::int64_t kFeelEighthTicks = kFeelQuarterTicks / 2;    // 352'800
constexpr std::int64_t kFeelSixteenthTicks = kFeelQuarterTicks / 4; // 176'400
constexpr std::int64_t kFeelBarTicks = kFeelQuarterTicks * 4;       // 2'822'400

// The two authored displacements, as ticks and as the samples they must become.
//    -7'350 ticks = -7'350 * 5 / 147 = -250 samples, about 5.2 ms ahead of the grid
//   +11'025 ticks = 11'025 * 5 / 147 = +375 samples, about 7.8 ms behind it
// Both are smaller than the sixteenth-note table step they are authored in, so
// neither is a table written wrong.
constexpr std::int64_t kSnareEarlyTicks = -7'350;
constexpr std::int64_t kBassLateTicks = 11'025;

// A lane feel authored as a repeating sixteenth-note groove table whose single
// entry displaces every note in that lane by `timing_offset_ticks`, at full
// timing strength. Velocity is left at the identity scale, so the case measures
// placement alone and not accent.
GrooveTemplate lane_groove(std::string name, std::int64_t timing_offset_ticks) {
    GrooveTemplateInput input;
    input.name = std::move(name);
    input.step = TickDuration{kFeelSixteenthTicks};
    input.steps = {GrooveStep{TickDuration{timing_offset_ticks}, kGrooveUnitScale}};
    input.timing_strength = kGrooveUnitScale;
    return take(GrooveTemplate::create(std::move(input)));
}

// One lane of the kit: a sequence owning its own feel and one bar-long clip of
// notes. A groove is sequence-owned context and a Track carries none of its
// own, so a lane that plays with its own feel is a lane that owns its own
// sequence, referenced from the arrangement.
Sequence feel_lane(std::uint64_t sequence_id, std::string name,
                   std::optional<GrooveTemplate> groove, const std::vector<std::int64_t>& onsets,
                   std::int64_t note_duration_ticks, std::uint8_t pitch) {
    std::vector<NoteEvent> notes;
    std::uint64_t note_id = sequence_id + 1;
    for (const auto onset : onsets)
        notes.push_back(NoteEvent{{note_id++}, {onset}, {note_duration_ticks}, 40'000, pitch, 0});
    auto clip = take(Clip::create({sequence_id + 50}, {0}, {kFeelBarTicks},
                                  take(MidiContent::create(std::move(notes)))));
    SequenceInput input;
    input.id = {sequence_id};
    input.name = std::move(name);
    input.musical_duration = TickDuration{kFeelBarTicks};
    input.tracks = {take(Track::create({sequence_id + 60}, "lane", {std::move(clip)}))};
    input.groove = std::move(groove);
    return take(Sequence::create(std::move(input)));
}

// Whether the three lanes carry their authored feels or all state no feel. The
// second is the control: the same notes, the same arrangement, the same render,
// with only the authored grooves removed.
enum class KitFeel { authored, none };

// A kit a musician would actually ask for: hats straight on the grid, the
// backbeat leaning early, the bass leaning late, all three playing the same bar
// together. Each lane is one arrangement track holding one reference to that
// lane's own sequence, which is where its feel lives.
std::shared_ptr<const Project> kit_feel_project(KitFeel feel) {
    const auto authored = [&](std::string name,
                              std::int64_t offset) -> std::optional<GrooveTemplate> {
        if (feel == KitFeel::none)
            return std::nullopt;
        return lane_groove(std::move(name), offset);
    };

    // Eighth notes across the bar, authored straight and played straight.
    std::vector<std::int64_t> hat_onsets;
    for (std::int64_t onset = 0; onset < kFeelBarTicks; onset += kFeelEighthTicks)
        hat_onsets.push_back(onset);
    auto hats =
        feel_lane(100, "hats", authored("straight", 0), hat_onsets, kFeelSixteenthTicks, 42);
    // Backbeats on two and four.
    auto snare = feel_lane(200, "snare", authored("early", kSnareEarlyTicks),
                           {kFeelQuarterTicks, kFeelQuarterTicks * 3}, kFeelSixteenthTicks, 38);
    // Root on one and three.
    auto bass = feel_lane(300, "bass", authored("late", kBassLateTicks), {0, kFeelQuarterTicks * 2},
                          kFeelEighthTicks, 36);

    std::vector<Track> arrangement;
    arrangement.push_back(take(Track::create(
        {10}, "hats", {take(Clip::create({11}, {0}, {kFeelBarTicks}, SequenceRef{{100}, {0}}))})));
    arrangement.push_back(take(Track::create(
        {20}, "snare", {take(Clip::create({21}, {0}, {kFeelBarTicks}, SequenceRef{{200}, {0}}))})));
    arrangement.push_back(take(Track::create(
        {30}, "bass", {take(Clip::create({31}, {0}, {kFeelBarTicks}, SequenceRef{{300}, {0}}))})));
    auto root =
        take(Sequence::create({2}, "kit", TickDuration{kFeelBarTicks}, std::move(arrangement)));

    return std::make_shared<const Project>(take(Project::create(
        ProjectInput{{1},
                     "per-lane feel",
                     10'000,
                     {2},
                     {},
                     {std::move(root), std::move(hats), std::move(snare), std::move(bass)}})));
}

// Note-on sample positions for one arrangement track, taken from the real
// scheduler over a fixed block partition rather than from the compiled program,
// so the reading covers the render as well as the compile.
std::vector<std::int64_t> rendered_note_on_samples(ProgramHarness& programs,
                                                   const CompiledTempoMap& map, ItemId track_id,
                                                   std::int64_t through_sample) {
    constexpr std::uint32_t kBlockFrames = 1'024;
    ArrangementNoteRenderer renderer(track_id);
    REQUIRE(renderer.prepare(64));
    PlaybackProgramBlockLatch latch;
    MasterTransport transport;
    prepare_playing_transport(transport, map, kBlockFrames);
    std::vector<std::int64_t> samples;
    for (std::int64_t base = 0; base < through_sample; base += kBlockFrames) {
        const auto snapshot = next_block(transport, kBlockFrames);
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, snapshot).code == NoteRenderCode::Ok);
        for (const auto& event : renderer.events()) {
            const auto status = static_cast<std::uint8_t>(event.data()[0] & 0xf0u);
            if (status == 0x90u && event.data()[2] != 0)
                samples.push_back(base + event.sample_offset);
        }
    }
    return samples;
}

std::vector<std::int64_t> compiled_note_on_samples(const PlaybackProgramStore& store,
                                                   ItemId track_id) {
    const auto program = store.read();
    REQUIRE(program);
    std::vector<std::int64_t> samples;
    for (const auto& event : program->find_track(track_id)->arrangement_note_events())
        if (event.kind == NoteProgramEventKind::On)
            samples.push_back(event.sample.value);
    return samples;
}

} // namespace

TEST_CASE("each lane's authored groove lands that lane on its own exact samples",
          "[playback][rhythm]") {
    const auto map = tempo_map();

    // Hand-derived from 120 BPM at 48 kHz: a quarter is 24'000 samples, so an
    // eighth is 12'000 and a straight bar of eighth-note hats is that ladder.
    const std::vector<std::int64_t> expected_hats{0,      12'000, 24'000, 36'000,
                                                  48'000, 60'000, 72'000, 84'000};
    // Backbeats sit on 24'000 and 72'000 straight; the early feel is -250.
    const std::vector<std::int64_t> expected_snare{23'750, 71'750};
    // Beats one and three sit on 0 and 48'000 straight; the late feel is +375.
    const std::vector<std::int64_t> expected_bass{375, 48'375};

    ProgramHarness programs;
    programs.publish(kit_feel_project(KitFeel::authored), map, 1);

    // The compile stage places all three lanes in one pass over one arrangement.
    REQUIRE(compiled_note_on_samples(programs.store, {10}) == expected_hats);
    REQUIRE(compiled_note_on_samples(programs.store, {20}) == expected_snare);
    REQUIRE(compiled_note_on_samples(programs.store, {30}) == expected_bass);

    // The render stage delivers them at the same samples, block-relative offsets
    // folded back onto the document clock.
    constexpr std::int64_t kThroughSample = 102'400;
    REQUIRE(rendered_note_on_samples(programs, *map, {10}, kThroughSample) == expected_hats);
    REQUIRE(rendered_note_on_samples(programs, *map, {20}, kThroughSample) == expected_snare);
    REQUIRE(rendered_note_on_samples(programs, *map, {30}, kThroughSample) == expected_bass);

    // Control: the same notes with no authored feel must land on the grid, and
    // must differ from the grooved render. Without this a compile that silently
    // displaced nothing would satisfy every assertion above only if the
    // expectations were also wrong, and the hats -- straight in both -- would
    // hide it.
    ProgramHarness straight;
    straight.publish(kit_feel_project(KitFeel::none), map, 1);
    const auto straight_hats = rendered_note_on_samples(straight, *map, {10}, kThroughSample);
    const auto straight_snare = rendered_note_on_samples(straight, *map, {20}, kThroughSample);
    const auto straight_bass = rendered_note_on_samples(straight, *map, {30}, kThroughSample);
    REQUIRE(straight_snare == std::vector<std::int64_t>{24'000, 72'000});
    REQUIRE(straight_bass == std::vector<std::int64_t>{0, 48'000});
    REQUIRE(straight_snare != expected_snare);
    REQUIRE(straight_bass != expected_bass);
    // The straight lane is untouched either way, so the displacement each lane
    // received is that lane's own and not the arrangement's.
    REQUIRE(straight_hats == expected_hats);
}

namespace {

class SampleClock final : public TempoSyncSource {
  public:
    double initial_beat = 0.0;
    std::int64_t frame = 0;

    TempoSyncHostTime time() const noexcept {
        return make_host_time(std::llround(frame * 1'000'000.0 / 48'000));
    }

    TempoSyncError capture_audio_block(const TempoSyncBlockRequest& request,
                                       TempoSyncBlockState& state) noexcept override {
        state.beat_start = initial_beat + frame / 24'000.0;
        frame += request.frame_count;
        state.beat_end = initial_beat + frame / 24'000.0;
        state.tempo_bpm = 120.0;
        state.is_playing = true;
        return TempoSyncError::None;
    }
};

struct HostNoteOutput {
    std::vector<EventBytes> events;
    std::vector<std::uint64_t> passes;
    std::vector<std::int64_t> wraps;
    auto operator<=>(const HostNoteOutput&) const = default;
};

HostNoteOutput render_host_notes(ProgramHarness& programs, const CompiledTempoMap& map,
                                 std::span<const std::uint32_t> partitions, double initial_beat,
                                 std::int64_t first_frame, LoopRegion loop = {}) {
    SampleClock source;
    source.initial_beat = initial_beat;
    source.frame = first_frame;
    MasterTransport transport;
    REQUIRE(transport.prepare(
                map, {.max_buffer_size = 128, .loop = loop, .tempo_sync_source = &source}) ==
            TransportError::None);
    ArrangementNoteRenderer renderer({10});
    REQUIRE(renderer.prepare(64));
    PlaybackProgramBlockLatch latch;
    HostNoteOutput result;
    auto frame = first_frame;
    for (const auto size : partitions) {
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(size, source.time(), snapshot) == TransportError::None);
        CAPTURE(frame, size);
        for (std::uint8_t i = 0; i < snapshot.range_count; ++i) {
            const auto& range = snapshot.ranges[i];
            result.passes.insert(result.passes.end(), range.frame_count, range.loop_pass_index);
            if (range.discontinuity)
                result.wraps.push_back(frame + range.sample_offset);
        }
        auto program = latch.begin_block(programs.store);
        REQUIRE(renderer.process(program, snapshot).code == NoteRenderCode::Ok);
        for (const auto& event : renderer.events())
            result.events.push_back(
                {frame + event.sample_offset, {event.data()[0], event.data()[1], event.data()[2]}});
        frame += size;
    }
    return result;
}

} // namespace

TEST_CASE("fractional host loop MIDI retains phase across callback partitions",
          "[playback][host-note-partitions]") {
    const auto map = tempo_map();
    ProgramHarness programs;
    programs.publish(note_project(*map,
                                  {
                                      {{30}, {0}, {147}, 0xffff, 60, 0},
                                      {{31}, {1}, {147}, 0xffff, 61, 0},
                                      {{32}, {28}, {147}, 0xffff, 62, 0},
                                      {{33}, {30}, {147}, 0xffff, 63, 0},
                                      {{34}, {59}, {147}, 0xffff, 64, 0},
                                      {{35}, {9'408}, {147}, 0xffff, 65, 0},
                                  }),
                     map, 1);
    const std::array<std::vector<std::uint32_t>, 5> partitions{
        {{64}, {10, 54}, {11, 53}, {10, 1, 53}, {11, 1, 52}}};
    const auto golden =
        render_host_notes(programs, *map, partitions[0], 0.0, 310, {true, {0}, {9'409}});
    REQUIRE(golden.passes.size() == 64);
    for (std::size_t i = 0; i < golden.passes.size(); ++i)
        CHECK(golden.passes[i] == (i < 11 ? 0 : 1));
    CHECK(golden.wraps == std::vector<std::int64_t>{321});
    // The wrap owns the first whole sample after the crossing. Onsets before
    // that sample share it; subsequent onsets keep the original clock slope.
    const std::vector<EventBytes> expected{
        {320, {0x90, 65, 127}}, {321, {0x80, 65, 0}},   {321, {0x90, 60, 127}},
        {321, {0x90, 61, 127}}, {321, {0x90, 62, 127}}, {321, {0x90, 63, 127}},
        {322, {0x90, 64, 127}}, {325, {0x80, 60, 0}},   {325, {0x80, 61, 0}},
        {325, {0x80, 62, 0}},   {326, {0x80, 63, 0}},   {327, {0x80, 64, 0}},
    };
    CHECK(golden.events == expected);
    for (const auto& partition : partitions) {
        CAPTURE(partition);
        CHECK(render_host_notes(programs, *map, partition, 0.0, 310, {true, {0}, {9'409}}) ==
              golden);
    }

    const auto repeated = render_host_notes(programs, *map, std::vector<std::uint32_t>(12, 64), 0.0,
                                            310, {true, {0}, {9'409}});
    CHECK(repeated.wraps == std::vector<std::int64_t>{321, 641, 961});
    CHECK(render_host_notes(programs, *map, std::vector<std::uint32_t>(768, 1), 0.0, 310,
                            {true, {0}, {9'409}}) == repeated);
}

TEST_CASE("authored host MIDI endpoints stay half open at high beats",
          "[playback][host-note-endpoints]") {
    const auto map = tempo_map();
    for (const auto beat : {0.0, 256.0}) {
        const auto origin = static_cast<std::int64_t>(beat * kTicksPerQuarter);
        ProgramHarness programs;
        programs.publish(note_project(*map,
                                      {
                                          {{30}, {origin + 293}, {147}, 0xffff, 60, 0},
                                          {{31}, {origin + 294}, {147}, 0xffff, 61, 0},
                                          {{32}, {origin + 295}, {147}, 0xffff, 62, 0},
                                      },
                                      static_cast<std::int64_t>(beat * 24'000) + 100),
                         map, 1);
        for (const auto phase : {0.0, 0.5 / 24'000.0}) {
            CAPTURE(beat, phase);
            const std::array<std::vector<std::uint32_t>, 4> partitions{
                {{15}, {10, 5}, {9, 1, 5}, {10, 1, 4}}};
            const auto golden = render_host_notes(programs, *map, partitions[0], beat + phase, 0);
            REQUIRE(golden.events.size() >= 3);
            CHECK(golden.events[0].sample == 9);
            CHECK(golden.events[1].sample == (phase == 0.0 ? 10 : 9));
            CHECK(golden.events[2].sample == (phase == 0.0 ? 10 : 9));
            for (const auto& partition : partitions) {
                CAPTURE(partition);
                CHECK(render_host_notes(programs, *map, partition, beat + phase, 0) == golden);
            }
        }
    }
}
