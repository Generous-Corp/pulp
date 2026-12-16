#include "timeline_nesting_test_support.hpp"
#include <pulp/playback/program_wire.hpp>
#include <pulp/playback/realtime_stretch_renderer.hpp>
#include "../core/playback/src/sequence_content_lowerer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <span>
#include <utility>

TEST_CASE("Nested notes compile like a hand-flattened track and fan out dirty children") {
    const auto nested = nested_note_project(false, 2);
    auto nested_program = compile(shared(nested));
    const auto nested_events = nested_program->find_track({3})->arrangement_note_events();
    REQUIRE(nested_events.size() == 2);
    REQUIRE(nested_events[0].tick == TickPosition{600});
    REQUIRE(nested_events[1].tick == TickPosition{840});

    auto direct_clip = take(Clip::create({4}, {480}, {960}, note_content(13)));
    auto direct_root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {direct_clip})}));
    ProjectInput direct_input{{1}, "direct", 100, {2}, {}, {direct_root}};
    auto direct_program = compile(shared(take(Project::create(std::move(direct_input)))));
    const auto direct_events = direct_program->find_track({3})->arrangement_note_events();
    REQUIRE(direct_events.size() == nested_events.size());
    for (std::size_t index = 0; index < direct_events.size(); ++index) {
        REQUIRE(direct_events[index].sample == nested_events[index].sample);
        REQUIRE(direct_events[index].tick == nested_events[index].tick);
        REQUIRE(direct_events[index].kind == nested_events[index].kind);
        REQUIRE(direct_events[index].pitch == nested_events[index].pitch);
    }

    DirtySet dirty({DirtyItem{{13}, {11}, {10}, DirtyFlags::Notes}});
    const auto index = CompileInvalidationIndex::build(nested, {2}, CompileContextRegistry{});
    auto lowered = resolve_dirty_tracks(nested, {2}, dirty, index);
    REQUIRE_FALSE(lowered.all);
    REQUIRE(lowered.tracks == std::vector<ItemId>{{3}, {5}});

    const DirtySet child_metadata({DirtyItem{{30}, {}, {10}, DirtyFlags::Marker},
                                   DirtyItem{{10}, {}, {10}, DirtyFlags::Context}},
                                  {{{10}, CompileContextKind::ChordScale}});
    const auto metadata_lowered = resolve_dirty_tracks(nested, {2}, child_metadata, index);
    REQUIRE_FALSE(metadata_lowered.all);
    REQUIRE(metadata_lowered.tracks.empty());

    const DirtySet child_groove_edit({DirtyItem{{10}, {}, {10}, DirtyFlags::Context}},
                                     {{{10}, CompileContextKind::Groove}});
    const auto groove_lowered = resolve_dirty_tracks(nested, {2}, child_groove_edit, index);
    REQUIRE_FALSE(groove_lowered.all);
    REQUIRE(groove_lowered.tracks == std::vector<ItemId>{{3}, {5}});

    const DirtySet root_metadata({DirtyItem{{31}, {}, {2}, DirtyFlags::Marker}});
    const auto root_metadata_lowered = resolve_dirty_tracks(nested, {2}, root_metadata, index);
    REQUIRE_FALSE(root_metadata_lowered.all);
    REQUIRE(root_metadata_lowered.tracks.empty());

    const auto notes_and_metadata =
        static_cast<DirtyFlags>(static_cast<std::uint16_t>(DirtyFlags::Notes) |
                                static_cast<std::uint16_t>(DirtyFlags::Marker));
    const DirtySet combined({DirtyItem{{13}, {11}, {10}, notes_and_metadata}});
    REQUIRE(resolve_dirty_tracks(nested, {2}, combined, index).tracks ==
            std::vector<ItemId>{{3}, {5}});
}

TEST_CASE("Nested compile refuses unsupported child state and expansion overflow") {
    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = shared(nested_note_project(true));
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(request));
    REQUIRE(compiler.status().has_error);
    REQUIRE(compiler.status().last_error.code ==
            CompileErrorCode::NestedDeviceChainUnsupported);
    REQUIRE_FALSE(store.has_value());

    PlaybackProgramStore budget_store;
    InlineExecutor budget_executor;
    PlaybackProgramCompiler budget_compiler(budget_store, budget_executor,
                                            std::chrono::microseconds(0));
    request.project = shared(nested_note_project());
    request.document_revision = 2;
    request.max_expanded_note_events = 1;
    REQUIRE(budget_compiler.submit(request));
    REQUIRE(budget_compiler.status().has_error);
    REQUIRE(budget_compiler.status().last_error.code == CompileErrorCode::ExpansionBudgetExceeded);
    REQUIRE_FALSE(budget_store.has_value());

    auto first = take(Clip::create({12}, {0}, {100}, EmptyContent{}));
    auto second = take(Clip::create({13}, {100}, {100}, EmptyContent{}));
    auto child =
        take(Sequence::create({10}, "child", TickDuration{200}, {track(11, {first, second})}));
    auto root =
        take(Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 0, 200)})}));
    auto clip_limited =
        take(Project::create(ProjectInput{{1}, "clip limited", 100, {2}, {}, {root, child}}));
    PlaybackProgramStore clip_store;
    InlineExecutor clip_executor;
    PlaybackProgramCompiler clip_compiler(clip_store, clip_executor, std::chrono::microseconds(0));
    request.project = shared(std::move(clip_limited));
    request.document_revision = 3;
    request.max_expanded_note_events = 100;
    request.max_expanded_clips = 2;
    REQUIRE(clip_compiler.submit(request));
    REQUIRE(clip_compiler.status().has_error);
    REQUIRE(clip_compiler.status().last_error.code == CompileErrorCode::ExpansionBudgetExceeded);
    REQUIRE_FALSE(clip_store.has_value());

    auto empty_leaf = take(Sequence::create({20}, "leaf", TickDuration{100}, {}));
    auto branch = take(
        Sequence::create({10}, "branch", TickDuration{300},
                         {track(11, {nested_clip(12, 20, 0, 100), nested_clip(13, 20, 100, 100),
                                     nested_clip(14, 20, 200, 100)})}));
    auto reference_root =
        take(Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 0, 300)})}));
    auto reference_limited = take(Project::create(ProjectInput{
        {1}, "reference limited", 100, {2}, {}, {reference_root, branch, empty_leaf}}));
    PlaybackProgramStore reference_store;
    InlineExecutor reference_executor;
    PlaybackProgramCompiler reference_compiler(reference_store, reference_executor,
                                               std::chrono::microseconds(0));
    request.project = shared(std::move(reference_limited));
    request.document_revision = 4;
    request.max_expanded_clips = 3;
    REQUIRE(reference_compiler.submit(request));
    REQUIRE(reference_compiler.status().has_error);
    REQUIRE(reference_compiler.status().last_error.code ==
            CompileErrorCode::ExpansionBudgetExceeded);

    auto skipped_a = take(Clip::create({12}, {100}, {10}, EmptyContent{}));
    auto skipped_b = take(Clip::create({13}, {120}, {10}, EmptyContent{}));
    auto skipped_c = take(Clip::create({14}, {140}, {10}, EmptyContent{}));
    auto sparse_child = take(Sequence::create({10}, "sparse child", TickDuration{200},
                                              {track(11, {skipped_a, skipped_b, skipped_c})}));
    auto sparse_root =
        take(Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 0, 10)})}));
    auto scan_limited = take(Project::create(
        ProjectInput{{1}, "scan limited", 100, {2}, {}, {sparse_root, sparse_child}}));
    PlaybackProgramStore scan_store;
    InlineExecutor scan_executor;
    PlaybackProgramCompiler scan_compiler(scan_store, scan_executor, std::chrono::microseconds(0));
    request.project = shared(std::move(scan_limited));
    request.document_revision = 5;
    request.max_expanded_clips = 3;
    REQUIRE(scan_compiler.submit(request));
    REQUIRE(scan_compiler.status().has_error);
    REQUIRE(scan_compiler.status().last_error.code == CompileErrorCode::ExpansionBudgetExceeded);
    REQUIRE(scan_compiler.status().last_error.item == ItemId{14});
    REQUIRE_FALSE(scan_store.has_value());

    auto skipped_notes = take(MidiContent::create(
        {NoteEvent{{20}, {20}, {10}, 40'000, 64, 0}, NoteEvent{{21}, {40}, {10}, 40'000, 64, 0}}));
    auto note_scan_clip = take(Clip::create({12}, {0}, {100}, std::move(skipped_notes)));
    auto note_scan_child = take(Sequence::create({10}, "note scan child", TickDuration{100},
                                                 {track(11, {note_scan_clip})}));
    auto note_scan_root =
        take(Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 0, 10)})}));
    auto note_scan_limited = take(Project::create(
        ProjectInput{{1}, "note scan limited", 100, {2}, {}, {note_scan_root, note_scan_child}}));
    PlaybackProgramStore note_scan_store;
    InlineExecutor note_scan_executor;
    PlaybackProgramCompiler note_scan_compiler(note_scan_store, note_scan_executor,
                                               std::chrono::microseconds(0));
    request.project = shared(std::move(note_scan_limited));
    request.document_revision = 6;
    request.max_expanded_note_events = 2;
    request.audio_limits = {};
    REQUIRE(note_scan_compiler.submit(request));
    REQUIRE(note_scan_compiler.status().has_error);
    REQUIRE(note_scan_compiler.status().last_error.code ==
            CompileErrorCode::ExpansionBudgetExceeded);
    REQUIRE(note_scan_compiler.status().last_error.item == ItemId{12});
    REQUIRE_FALSE(note_scan_store.has_value());

    auto invalid_notes = take(MidiContent::create({NoteEvent{{20}, {90}, {20}, 40'000, 64, 0}}));
    auto invalid_note_clip = take(Clip::create({12}, {0}, {100}, invalid_notes));
    auto invalid_child =
        take(Sequence::create({10}, "child", TickDuration{100}, {track(11, {invalid_note_clip})}));
    auto invalid_root =
        take(Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 0, 100)})}));
    auto invalid_note_project = take(Project::create(
        ProjectInput{{1}, "invalid nested note", 100, {2}, {}, {invalid_root, invalid_child}}));
    PlaybackProgramStore invalid_note_store;
    InlineExecutor invalid_note_executor;
    PlaybackProgramCompiler invalid_note_compiler(invalid_note_store, invalid_note_executor,
                                                  std::chrono::microseconds(0));
    request.project = shared(std::move(invalid_note_project));
    request.document_revision = 7;
    request.audio_limits = {};
    REQUIRE(invalid_note_compiler.submit(request));
    REQUIRE(invalid_note_compiler.status().has_error);
    REQUIRE(invalid_note_compiler.status().last_error.code == CompileErrorCode::InvalidStructure);
}

TEST_CASE("Audio clip limits do not cap non-audio sequence expansion") {
    auto first = take(Clip::create({4}, {0}, {100}, EmptyContent{}));
    auto second = take(Clip::create({5}, {100}, {100}, note_content(6, 0, 50)));
    auto root = take(Sequence::create({2}, "root", TickDuration{200}, {track(3, {first, second})}));
    auto project =
        shared(take(Project::create(ProjectInput{{1}, "non-audio limits", 100, {2}, {}, {root}})));

    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = std::move(project);
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    request.audio_limits.max_clips = 1;
    request.max_expanded_clips = 2;

    REQUIRE(compiler.submit(std::move(request)));
    REQUIRE_FALSE(compiler.status().has_error);
    REQUIRE(store.has_value());
}

TEST_CASE("Incremental nested compilation charges reused expansion") {
    auto project = shared(nested_note_project(false, 2));
    auto tempo = map_120();
    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest first;
    first.project = project;
    first.sequence_id = {2};
    first.tempo_map = tempo;
    first.sample_rate = first.tempo_map->sample_rate();
    first.document_revision = 1;
    first.dirty.all = true;
    first.max_expanded_note_events = 4;
    REQUIRE(compiler.submit(first));
    REQUIRE_FALSE(compiler.status().has_error);
    REQUIRE(store.has_value());

    auto incremental = first;
    incremental.document_revision = 2;
    incremental.dirty.all = false;
    incremental.dirty.tracks = {{3}};
    incremental.max_expanded_note_events = 2;
    REQUIRE(compiler.submit(std::move(incremental)));
    REQUIRE(compiler.status().has_error);
    REQUIRE(compiler.status().last_error.code == CompileErrorCode::ExpansionBudgetExceeded);
    REQUIRE(store.read()->document_revision() == 1);
}

TEST_CASE("Incremental nested compilation preserves generated identities") {
    auto project = shared(nested_note_project(false, 2));
    auto tempo = map_120();
    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = project;
    request.sequence_id = {2};
    request.tempo_map = tempo;
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(request));
    REQUIRE_FALSE(compiler.status().has_error);

    const auto first = store.read();
    const auto* first_track = first->find_track({3});
    const auto* second_track = first->find_track({5});
    REQUIRE(first_track);
    REQUIRE(second_track);
    REQUIRE(first_track->generated_id_count() == 1);
    REQUIRE(second_track->generated_id_count() == 1);
    REQUIRE(first_track->generated_id_start() == 100);
    REQUIRE(second_track->generated_id_start() == 101);
    REQUIRE(first_track->ordered_clip_ids().back() == ItemId{100});
    REQUIRE(second_track->ordered_clip_ids().back() == ItemId{101});

    request.document_revision = 2;
    request.dirty.all = false;
    request.dirty.tracks = {{5}};
    REQUIRE(compiler.submit(request));
    REQUIRE_FALSE(compiler.status().has_error);
    const auto second = store.read();
    REQUIRE(second->find_track({3}) == first_track);
    REQUIRE(second->find_track({5}) != second_track);
    REQUIRE(second->find_track({3})->ordered_clip_ids().back() == ItemId{100});
    REQUIRE(second->find_track({5})->ordered_clip_ids().back() == ItemId{101});

    request.document_revision = 3;
    request.dirty.tracks = {{3}};
    REQUIRE(compiler.submit(request));
    REQUIRE_FALSE(compiler.status().has_error);
    const auto third = store.read();
    REQUIRE(third->find_track({3}) != second->find_track({3}));
    REQUIRE(third->find_track({5}) == second->find_track({5}));
    REQUIRE(third->find_track({3})->ordered_clip_ids().back() == ItemId{100});
    REQUIRE(third->find_track({5})->ordered_clip_ids().back() == ItemId{101});

    auto shortened = reduce_transaction(
        *project,
        transaction(1, 1, {SetClipSequenceRef{{2}, {3}, {4}, {{10}, {0}}, {{10}, {960}}}}));
    REQUIRE(shortened);
    request.project = shared(std::move(shortened->project));
    request.document_revision = 4;
    REQUIRE(compiler.submit(request));
    REQUIRE_FALSE(compiler.status().has_error);
    const auto fourth = store.read();
    REQUIRE(fourth->generated_id_base() == 100);
    REQUIRE(fourth->find_track({3}) != third->find_track({3}));
    REQUIRE(fourth->find_track({3})->generated_id_count() == 0);
    REQUIRE(fourth->find_track({3})->generated_id_start() == 100);
    REQUIRE(fourth->find_track({5})->generated_id_start() == 100);
    REQUIRE(fourth->find_track({5}) != third->find_track({5}));
    REQUIRE(fourth->find_track({5})->ordered_clip_ids().back() == ItemId{100});
}

TEST_CASE("Nested audio trimming rejects projected-start underflow") {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    auto child_clip = take(Clip::create({12}, {-500}, {1'000}, MediaRef{{50}, {0}, 24'000}));
    auto child = take(Sequence::create({10}, "child", std::nullopt, {track(11, {child_clip})}));
    auto root = take(Sequence::create(
        {2}, "root", std::nullopt,
        {track(3, {nested_clip(4, 10, std::numeric_limits<std::int64_t>::min() + 100, 100, 0)})}));
    auto project =
        shared(take(Project::create(ProjectInput{{1},
                                                 "target underflow",
                                                 100,
                                                 {2},
                                                 {{50, "audio", 24'000, {48'000, 1}, hash}},
                                                 {root, child}})));

    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = std::move(project);
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(std::move(request)));
    REQUIRE(compiler.status().has_error);
    REQUIRE(compiler.status().last_error.code == CompileErrorCode::InvalidStructure);
    REQUIRE(compiler.status().last_error.item == ItemId{12});
}

TEST_CASE("Nested audio trimming handles saturated sample distance") {
    constexpr std::int64_t child_start = -4'000'000'000'000'000'000;
    constexpr std::int64_t child_duration = 4'000'000'000'000'001'000;
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    auto child_clip =
        take(Clip::create({12}, {child_start}, {child_duration}, MediaRef{{50}, {0}, 24'000}));
    auto child = take(Sequence::create({10}, "child", std::nullopt, {track(11, {child_clip})}));
    auto root = take(
        Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 0, 1'000, 0)})}));
    auto project =
        shared(take(Project::create(ProjectInput{{1},
                                                 "sample saturation",
                                                 100,
                                                 {2},
                                                 {{50, "audio", 24'000, {48'000, 1}, hash}},
                                                 {root, child}})));
    const std::array points{TempoPoint{{0}, 1.0}};
    auto tempo = shared_compiled_tempo_map(points, RationalRate{48'000, 1});

    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = std::move(project);
    request.sequence_id = {2};
    request.tempo_map = std::move(tempo);
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(std::move(request)));
    REQUIRE_FALSE(compiler.status().has_error);
    REQUIRE(store.has_value());
    REQUIRE(store.read()->find_track({3})->generated_id_count() == 1);
}

TEST_CASE("Nested note clipping consumes compile slice work units") {
    std::vector<NoteEvent> notes;
    for (std::uint64_t index = 0; index < 128; ++index)
        notes.push_back(
            {{1'000 + index}, {static_cast<std::int64_t>(index * 100)}, {50}, 40'000, 64, 0});
    auto content = take(MidiContent::create(std::move(notes)));
    auto child_clip = take(Clip::create({12}, {0}, {12'800}, content));
    auto child =
        take(Sequence::create({10}, "child", TickDuration{12'800}, {track(11, {child_clip})}));
    auto root = take(
        Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 0, 12'800)})}));
    auto project =
        take(Project::create(ProjectInput{{1}, "slice bounded", 2'000, {2}, {}, {root, child}}));
    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = shared(std::move(project));
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(std::move(request)));
    INFO("compile error " << static_cast<int>(compiler.status().last_error.code) << " item "
                          << compiler.status().last_error.item.value);
    REQUIRE_FALSE(compiler.status().has_error);
    REQUIRE(store.has_value());
    // max_work_units is one in InlineExecutor. The clipping pass and the
    // ordinary note compiler must therefore consume separate slices.
    REQUIRE(executor.slice_count > 256);
}

TEST_CASE("Nested audio renders sample-identically to explicit flattening") {
    std::vector<float> ramp(24'000);
    for (std::size_t frame = 0; frame < ramp.size(); ++frame)
        ramp[frame] = static_cast<float>(frame + 1) / static_cast<float>(ramp.size());
    const auto data = audio_data({ramp});
    const auto assets = pool({{{50}, data}});
    CompiledFixture nested(shared(nested_audio_project(data)), map_120(), assets);

    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    auto direct_media = musical_media_clip(4, kTicksPerQuarter, kTicksPerQuarter, 50, ramp.size());
    auto direct_project = project_with_tracks({track(3, {direct_media})},
                                              {{50, "ramp", ramp.size(), {48'000, 1}, hash}});
    CompiledFixture flattened(direct_project, map_120(), assets);
    auto nested_program = nested.store.read();
    auto flattened_program = flattened.store.read();
    Output nested_output(1, 256);
    Output flattened_output(1, 256);
    AudioRenderStatus nested_status = AudioRenderStatus::InvalidProgram;
    std::size_t allocations = 1;
    {
        test::ScopedRtProcessProbe probe;
        nested_status = ArrangementAudioRenderer::process(
            *nested_program, snapshot(*nested_program, 256, 24'100), nested_output.view());
        allocations = probe.allocation_count();
    }
    REQUIRE(nested_status == AudioRenderStatus::Rendered);
    REQUIRE(allocations == 0);
    REQUIRE(ArrangementAudioRenderer::process(
                *flattened_program, snapshot(*flattened_program, 256, 24'100),
                flattened_output.view()) == AudioRenderStatus::Rendered);
    REQUIRE(nested_output.storage == flattened_output.storage);
    REQUIRE(nested_output.storage[0][0] != 0.0f);

    Output shifted(1, 256);
    REQUIRE(ArrangementAudioRenderer::process(*flattened_program,
                                              snapshot(*flattened_program, 256, 24'101),
                                              shifted.view()) == AudioRenderStatus::Rendered);
    REQUIRE(shifted.storage != nested_output.storage);
}

TEST_CASE("Nested audio trimming preserves fractional sample-rate conversion offset") {
    std::vector<float> source(4'410);
    for (std::size_t frame = 0; frame < source.size(); ++frame)
        source[frame] = static_cast<float>(std::sin(static_cast<double>(frame) * 0.071) * 0.75);
    const auto data = audio_data({source}, 44'100);
    const auto assets = pool({{{50}, data}});
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));

    auto child_media = musical_media_clip(12, 0, 30'000, 50, source.size());
    auto child =
        take(Sequence::create({10}, "child", TickDuration{30'000}, {track(11, {child_media})}));
    auto root =
        take(Sequence::create({2}, "root", std::nullopt,
                              {track(3, {nested_clip(4, 10, kTicksPerQuarter, 15'000, 735)})}));
    auto nested_project =
        shared(take(Project::create(ProjectInput{{1},
                                                 "fractional nested audio",
                                                 100,
                                                 {2},
                                                 {{50, "source", source.size(), {44'100, 1}, hash}},
                                                 {root, child}})));
    CompiledFixture nested(nested_project, map_120(), assets);

    auto direct_media = musical_media_clip(4, 0, 30'000, 50, source.size());
    auto direct_project = project_with_tracks({track(3, {direct_media})},
                                              {{50, "source", source.size(), {44'100, 1}, hash}});
    CompiledFixture direct(direct_project, map_120(), assets);

    auto nested_program = nested.store.read();
    auto direct_program = direct.store.read();
    const auto nested_audio = nested_program->find_track({3})->audio_program()->clips();
    REQUIRE(nested_audio.size() == 1);
    INFO("nested audio id " << nested_audio.front().id.value << " source offset "
                            << nested_audio.front().source_frame_offset);
    REQUIRE(std::abs(nested_audio.front().source_frame_offset - 22.96875) < 1.0e-12);

    Output nested_output(1, 256);
    Output direct_output(1, 256);
    REQUIRE(ArrangementAudioRenderer::process(*nested_program,
                                              snapshot(*nested_program, 256, 24'000),
                                              nested_output.view()) == AudioRenderStatus::Rendered);
    REQUIRE(ArrangementAudioRenderer::process(*direct_program, snapshot(*direct_program, 256, 25),
                                              direct_output.view()) == AudioRenderStatus::Rendered);
    REQUIRE(nested_output.storage == direct_output.storage);
}

TEST_CASE("Nested trimming shortens an audio leaf's own fade to the new edge") {
    // A fade belongs to the clip's edge, so a trim that moves the edge shortens
    // the fade rather than dropping the listener part-way down an unchanged
    // ramp. Each geometry below is proved the way the rest of this file proves
    // nesting: compose it, hand-author the flattened clip that already carries
    // the shortened fade, and require the two render sample-identically.
    std::vector<float> ramp(24'000);
    for (std::size_t frame = 0; frame < ramp.size(); ++frame)
        ramp[frame] = static_cast<float>(frame + 1) / static_cast<float>(ramp.size());
    const auto data = audio_data({ramp});
    const auto assets = pool({{{50}, data}});
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    constexpr auto kQuarter = kTicksPerQuarter;
    const auto source_frames = static_cast<std::int64_t>(ramp.size());

    struct Geometry {
        const char* label;
        std::uint64_t child_fade_in;
        std::uint64_t child_fade_out;
        std::int64_t placement_duration;
        std::int64_t placement_source_start;
        std::uint64_t flattened_fade_in;
        std::uint64_t flattened_fade_out;
        // A fade the trim did not shorten. Rendering it must disagree with the
        // nested result, which is what makes the equality below a claim about
        // the fade rather than one that passes on any two matching buffers.
        std::uint64_t unshortened_fade_in;
        std::uint64_t unshortened_fade_out;
        // The shape rides along untouched, so a shortened fade must still be
        // evaluated with the curve its author picked rather than reset to the
        // default on the way through the flattening.
        ClipFadeShape shape;
        std::int64_t render_sample;
    };
    const std::array geometries{
        Geometry{"left trim cuts into the fade in", static_cast<std::uint64_t>(kQuarter / 2), 0,
                 3 * kQuarter / 4, kQuarter / 4, static_cast<std::uint64_t>(kQuarter / 4), 0,
                 static_cast<std::uint64_t>(kQuarter / 2), 0, ClipFadeShape::EqualPower, 3'000},
        Geometry{"right trim leaves less clip than fade in",
                 static_cast<std::uint64_t>(kQuarter / 2), 0, kQuarter / 4, 0,
                 static_cast<std::uint64_t>(kQuarter / 4), 0, 0, 0, ClipFadeShape::Linear, 3'000},
        Geometry{"right trim cuts into the fade out", 0, static_cast<std::uint64_t>(kQuarter / 2),
                 3 * kQuarter / 4, 0, 0, static_cast<std::uint64_t>(kQuarter / 4), 0,
                 static_cast<std::uint64_t>(kQuarter / 2), ClipFadeShape::EqualPower, 15'000},
        Geometry{"left trim leaves less clip than fade out", 0,
                 static_cast<std::uint64_t>(kQuarter / 2), kQuarter / 4, 3 * kQuarter / 4, 0,
                 static_cast<std::uint64_t>(kQuarter / 4), 0, 0, ClipFadeShape::Linear, 3'000},
    };

    for (const auto& geometry : geometries) {
        INFO(geometry.label);
        auto child_media = musical_media_clip(12, 0, kQuarter, 50, ramp.size(),
                                              {.gain_linear = 1.0f,
                                               .fade_in_duration = geometry.child_fade_in,
                                               .fade_out_duration = geometry.child_fade_out,
                                               .fade_shape = geometry.shape});
        auto child = take(Sequence::create({10}, "child", TickDuration{kQuarter},
                                           {track(11, {child_media})}));
        auto root = take(Sequence::create({2}, "root", std::nullopt,
                                          {track(3, {nested_clip(4, 10, 0,
                                                                 geometry.placement_duration,
                                                                 geometry.placement_source_start)})}));
        ProjectInput nested_input;
        nested_input.id = {1};
        nested_input.name = "trimmed leaf fade";
        nested_input.next_item_id = 100;
        nested_input.root_sequence_id = {2};
        nested_input.assets = {{50, "ramp", ramp.size(), {48'000, 1}, hash}};
        nested_input.sequences = {root, child};
        CompiledFixture nested(shared(take(Project::create(std::move(nested_input)))), map_120(),
                               assets);

        // The lowerer leaves the media reference alone and carries the trim in
        // a separate source-frame offset, so the flattened twin advances the
        // reference instead. Both end up reading the same absolute frames.
        const auto trim_frames = geometry.placement_source_start * source_frames / kQuarter;
        const auto flattened_source_count = static_cast<std::uint64_t>(source_frames - trim_frames);
        const auto build_flat = [&](std::uint64_t fade_in, std::uint64_t fade_out) {
            auto media = musical_media_clip(
                4, 0, geometry.placement_duration, 50, flattened_source_count,
                {.gain_linear = 1.0f,
                 .fade_in_duration = fade_in,
                 .fade_out_duration = fade_out,
                 .fade_shape = geometry.shape},
                TimeConform::None, static_cast<std::uint64_t>(trim_frames));
            return project_with_tracks({track(3, {media})},
                                       {{50, "ramp", ramp.size(), {48'000, 1}, hash}});
        };
        CompiledFixture flattened(
            build_flat(geometry.flattened_fade_in, geometry.flattened_fade_out), map_120(), assets);

        auto nested_program = nested.store.read();
        auto flattened_program = flattened.store.read();
        REQUIRE(nested_program);
        REQUIRE(flattened_program);
        const auto nested_audio = nested_program->find_track({3})->audio_program()->clips();
        REQUIRE(nested_audio.size() == 1);

        Output nested_output(1, 256);
        Output flattened_output(1, 256);
        REQUIRE(ArrangementAudioRenderer::process(
                    *nested_program, snapshot(*nested_program, 256, geometry.render_sample),
                    nested_output.view()) == AudioRenderStatus::Rendered);
        REQUIRE(ArrangementAudioRenderer::process(
                    *flattened_program, snapshot(*flattened_program, 256, geometry.render_sample),
                    flattened_output.view()) == AudioRenderStatus::Rendered);
        REQUIRE(nested_output.storage == flattened_output.storage);
        // Positive control: both sides carry audio, so the equality above is a
        // statement about the fade and not about two silent buffers.
        REQUIRE(nested_output.storage[0][0] != 0.0f);

        if (geometry.unshortened_fade_in != 0 || geometry.unshortened_fade_out != 0) {
            CompiledFixture unshortened(
                build_flat(geometry.unshortened_fade_in, geometry.unshortened_fade_out), map_120(),
                assets);
            auto unshortened_program = unshortened.store.read();
            REQUIRE(unshortened_program);
            Output unshortened_output(1, 256);
            REQUIRE(ArrangementAudioRenderer::process(
                        *unshortened_program,
                        snapshot(*unshortened_program, 256, geometry.render_sample),
                        unshortened_output.view()) == AudioRenderStatus::Rendered);
            REQUIRE(unshortened_output.storage != nested_output.storage);
        }
    }
}

namespace {

// A quarter note of 12'000 source frames at 48 kHz is a genuine conform: the
// placement is 24'000 timeline frames long, so source and timeline advance at
// different rates and a mapping that confuses them is visible rather than
// coincidentally right.
constexpr std::uint64_t kConformSourceFrames = 12'000;

std::vector<float> conform_ramp() {
    std::vector<float> source(kConformSourceFrames);
    for (std::size_t frame = 0; frame < source.size(); ++frame)
        source[frame] = static_cast<float>(frame) / static_cast<float>(kConformSourceFrames);
    return source;
}

// `placement_source_start` doubles as the root tick so the retained window
// covers the same root ticks it would have covered untrimmed. Anything else
// would compare two different pieces of the child.
std::shared_ptr<const Project> resampled_nesting(std::int64_t placement_source_start,
                                                 std::int64_t placement_duration) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    auto child_media = musical_media_clip(12, 0, kTicksPerQuarter, 50, kConformSourceFrames, {},
                                          TimeConform::Resample);
    auto child = take(Sequence::create({10}, "child", TickDuration{kTicksPerQuarter},
                                       {track(11, {child_media})}));
    auto root = take(Sequence::create(
        {2}, "root", std::nullopt,
        {track(3, {nested_clip(4, 10, placement_source_start, placement_duration,
                               placement_source_start)})}));
    return shared(take(Project::create(ProjectInput{
        {1}, "resampled nesting", 100, {2},
        {{50, "ramp", kConformSourceFrames, {48'000, 1}, hash}}, {root, child}})));
}

} // namespace

TEST_CASE("Trimmed nested resampling media reads the conformed sub-span") {
    const auto ramp = conform_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});

    struct Geometry {
        const char* label;
        std::int64_t source_start;
        std::int64_t duration;
        double expected_offset;
        double expected_phase_end;
        std::int64_t render_sample;
    };
    const std::array geometries{
        Geometry{"left and right trim", kTicksPerQuarter / 4, kTicksPerQuarter / 2, 3'000.0,
                 9'000.0, 8'000},
        Geometry{"right trim only", 0, 3 * kTicksPerQuarter / 4, 0.0, 9'000.0, 8'000},
        Geometry{"left trim only", kTicksPerQuarter / 4, 3 * kTicksPerQuarter / 4, 3'000.0,
                 12'000.0, 8'000},
    };

    for (const auto& geometry : geometries) {
        INFO(geometry.label);
        auto project = resampled_nesting(geometry.source_start, geometry.duration);

        // The retained window's own fractions of the authored tick span name
        // the source frames it reads. These are read off the geometry, not off
        // the lowerer.
        const auto tempo = map_120();
        SequenceContentLowerer lowerer(*project, *tempo, 100, 100);
        std::vector<LoweredClip> lowered;
        REQUIRE_FALSE(
            lowerer.begin_track(*project->find_sequence({2})->find_track({3}), lowered).error);
        for (;;) {
            const auto step = lowerer.step();
            REQUIRE_FALSE(step.error);
            if (step.complete)
                break;
        }
        const auto leaf = std::find_if(lowered.begin(), lowered.end(), [](const LoweredClip& item) {
            return std::holds_alternative<MediaRef>(item.clip.content());
        });
        REQUIRE(leaf != lowered.end());
        REQUIRE(leaf->clip.time_conform() == TimeConform::Resample);
        REQUIRE(leaf->source_frame_offset == geometry.expected_offset);
        REQUIRE(leaf->source_frame_phase_end == geometry.expected_phase_end);

        // The retained window renders exactly what the untrimmed nesting
        // renders over the same root ticks — the conform function restricted to
        // a sub-span is the same function.
        CompiledFixture trimmed(project, map_120(), assets);
        CompiledFixture whole(resampled_nesting(0, kTicksPerQuarter), map_120(), assets);
        auto trimmed_program = trimmed.store.read();
        auto whole_program = whole.store.read();
        REQUIRE(trimmed_program);
        REQUIRE(whole_program);

        Output trimmed_output(1, 256);
        Output whole_output(1, 256);
        REQUIRE(ArrangementAudioRenderer::process(
                    *trimmed_program, snapshot(*trimmed_program, 256, geometry.render_sample),
                    trimmed_output.view()) == AudioRenderStatus::Rendered);
        REQUIRE(ArrangementAudioRenderer::process(
                    *whole_program, snapshot(*whole_program, 256, geometry.render_sample),
                    whole_output.view()) == AudioRenderStatus::Rendered);
        REQUIRE(trimmed_output.storage == whole_output.storage);
        // An independent reading of the same claim, derived from the geometry
        // rather than from either render: at 120 BPM and 48 kHz the placement
        // is 24'000 frames long, so sample 8'000 sits a third of the way
        // through it and a conform that maps the whole source across the whole
        // placement is reading source frame 4'000 of 12'000. The ramp carries
        // frame/12'000, so the sample reads about a third. An elapsed-samples
        // mapping would be reading past frame 7'000 here, which this band
        // excludes; the band is wide because a variable-rate converter filters
        // the ramp rather than sampling it.
        REQUIRE(trimmed_output.storage[0][0] > 0.30f);
        REQUIRE(trimmed_output.storage[0][0] < 0.37f);
        // Positive control: the equality above is about two buffers that carry
        // audio, and the ramp is strictly increasing so the window it came from
        // is identifiable rather than merely non-silent.
        REQUIRE(trimmed_output.storage[0][0] != 0.0f);
        REQUIRE(trimmed_output.storage[0][255] > trimmed_output.storage[0][0]);

        // Negative control: the same comparison at a different point in the
        // ramp fails, so equality is a statement about the mapping and not
        // about a buffer that matches everything.
        Output displaced_output(1, 256);
        REQUIRE(ArrangementAudioRenderer::process(
                    *whole_program, snapshot(*whole_program, 256, geometry.render_sample + 1'024),
                    displaced_output.view()) == AudioRenderStatus::Rendered);
        REQUIRE(displaced_output.storage != whole_output.storage);
    }
}

TEST_CASE("Trimmed nested resampling media rejects elapsed-sample source offsets") {
    // The retained window of the first geometry above starts a quarter of the
    // way into a placement that is 24'000 timeline frames long, so an elapsed
    // -samples mapping would offset by 6'000 source frames where the conform
    // asks for 3'000. Stating both numbers keeps the case a claim about the
    // conform rather than a restatement of whatever the lowerer computed.
    const auto ramp = conform_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});
    auto project = resampled_nesting(kTicksPerQuarter / 4, kTicksPerQuarter / 2);
    const auto tempo = map_120();
    SequenceContentLowerer lowerer(*project, *tempo, 100, 100);
    std::vector<LoweredClip> lowered;
    REQUIRE_FALSE(
        lowerer.begin_track(*project->find_sequence({2})->find_track({3}), lowered).error);
    for (;;) {
        const auto step = lowerer.step();
        REQUIRE_FALSE(step.error);
        if (step.complete)
            break;
    }
    const auto leaf = std::find_if(lowered.begin(), lowered.end(), [](const LoweredClip& item) {
        return std::holds_alternative<MediaRef>(item.clip.content());
    });
    REQUIRE(leaf != lowered.end());
    REQUIRE(leaf->source_frame_offset == 3'000.0);
    REQUIRE(leaf->source_frame_offset != 6'000.0);
    // A conformed window also ends early. Reading to the end of the reference
    // is the other half of the elapsed-samples answer, and it is equally wrong.
    REQUIRE(leaf->source_frame_phase_end == 9'000.0);
    REQUIRE(leaf->source_frame_phase_end != static_cast<double>(kConformSourceFrames));
}

namespace {

// 12'000 source frames under a quarter note is a genuine stretch: at 120 BPM
// and 48 kHz the placement is 24'000 timeline frames long, so the artifact is
// twice the source and a window that confused artifact frames with source
// frames would land in the wrong half of it.
constexpr std::uint64_t kStretchSourceFrames = 12'000;

// A tone under a strictly rising envelope. The tone gives the stretch something
// to resolve; the envelope is what makes a position in the render identifiable,
// because a plain periodic source repeats every few hundred frames and a window
// reading the wrong period of it looks exactly like one reading the right one.
std::vector<float> stretch_ramp() {
    std::vector<float> source(kStretchSourceFrames);
    for (std::size_t frame = 0; frame < source.size(); ++frame) {
        const auto phase = static_cast<float>(frame) / static_cast<float>(kStretchSourceFrames);
        source[frame] = (0.1f + 0.9f * phase) * std::sin(static_cast<float>(frame) * 0.031f);
    }
    return source;
}

std::shared_ptr<const DecodedAudioAssetPool> stretch_assets() {
    // The stretch path checks the decoded asset against the project's declared
    // content hash, so the pool cannot be left with the default one.
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    return pool({DecodedAudioAsset{{50}, audio_data({stretch_ramp()}), hash, {}}});
}

// `placement_source_start` doubles as the root tick, so a retained window
// covers the same root ticks and reads the same child ticks it would have
// untrimmed. `shift` instead places the child earlier than the offset it reads,
// which puts the authored origin before the root's own.
std::shared_ptr<const Project> stretched_nesting(std::int64_t placement_source_start,
                                                 std::int64_t placement_duration,
                                                 std::int64_t placement_start = -1) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    auto child_media = musical_media_clip(12, 0, kTicksPerQuarter, 50, kStretchSourceFrames, {},
                                          TimeConform::Stretch);
    auto child = take(Sequence::create({10}, "child", TickDuration{kTicksPerQuarter},
                                       {track(11, {child_media})}));
    auto root = take(Sequence::create(
        {2}, "root", std::nullopt,
        {track(3, {nested_clip(4, 10,
                               placement_start < 0 ? placement_source_start : placement_start,
                               placement_duration, placement_source_start)})}));
    return shared(take(Project::create(
        ProjectInput{{1},
                     "stretched nesting",
                     100,
                     {2},
                     {{50, "ramp", kStretchSourceFrames, {48'000, 1}, hash}},
                     {root, child}})));
}

const AudioClipRendererProgram& only_audio_clip(const PlaybackProgram& program) {
    const auto* found = program.find_track({3});
    REQUIRE(found);
    REQUIRE(found->audio_program());
    REQUIRE(found->audio_program()->clips().size() == 1);
    return found->audio_program()->clips().front();
}

LoweredClip lower_only_media_leaf(const Project& project) {
    const auto tempo = map_120();
    SequenceContentLowerer lowerer(project, *tempo, 100, 100);
    std::vector<LoweredClip> lowered;
    REQUIRE_FALSE(lowerer.begin_track(*project.find_sequence({2})->find_track({3}), lowered).error);
    for (;;) {
        const auto step = lowerer.step();
        REQUIRE_FALSE(step.error);
        if (step.complete)
            break;
    }
    const auto leaf = std::find_if(lowered.begin(), lowered.end(), [](const LoweredClip& item) {
        return std::holds_alternative<MediaRef>(item.clip.content());
    });
    REQUIRE(leaf != lowered.end());
    return *leaf;
}

} // namespace

TEST_CASE("Trimmed nested stretched media reads a window of the authored artifact") {
    const auto assets = stretch_assets();

    struct Geometry {
        const char* label;
        std::int64_t source_start;
        std::int64_t duration;
        std::uint64_t expected_artifact_frame_start;
        std::uint64_t expected_window_frames;
    };
    const std::array geometries{
        Geometry{"left and right trim", kTicksPerQuarter / 4, kTicksPerQuarter / 2, 6'000, 12'000},
        Geometry{"right trim only", 0, 3 * kTicksPerQuarter / 4, 0, 18'000},
        Geometry{"left trim only", kTicksPerQuarter / 4, 3 * kTicksPerQuarter / 4, 6'000, 18'000},
        // The three rows above all trim on a frame boundary: a quarter of a
        // quarter note is exactly 6'000 frames here. Ticks resolve far finer
        // than that. One tick is about 1/29.4 of a frame at 120 BPM and 48 kHz,
        // so trimming seven of them moves no frame edge, and the window that
        // correctly results reads the whole artifact while the clip covers less
        // than the whole authored range. Both edges are spelled because each is
        // a separate comparison between the artifact's key and the clip.
        Geometry{"sub-frame left trim", 7, kTicksPerQuarter - 7, 0, 24'000},
        Geometry{"sub-frame right trim", 0, kTicksPerQuarter - 7, 0, 24'000},
    };

    for (const auto& geometry : geometries) {
        INFO(geometry.label);
        auto project = stretched_nesting(geometry.source_start, geometry.duration);

        // The leaf keeps its whole media reference and asks for no source
        // range. Everything about the window is expressed in the authored tick
        // range instead, which is what the artifact is keyed to.
        const auto leaf = lower_only_media_leaf(*project);
        REQUIRE(leaf.clip.time_conform() == TimeConform::Stretch);
        REQUIRE(leaf.authored_window_start == geometry.source_start);
        REQUIRE(leaf.authored_duration.value == kTicksPerQuarter);
        REQUIRE(leaf.source_frame_offset == 0.0);
        REQUIRE(leaf.source_frame_phase_end == 0.0);
        const auto* reference = std::get_if<MediaRef>(&leaf.clip.content());
        REQUIRE(reference);
        REQUIRE(reference->source_start.value == 0);
        REQUIRE(reference->frame_count == kStretchSourceFrames);

        CompiledFixture trimmed(project, map_120(), assets);
        CompiledFixture whole(stretched_nesting(0, kTicksPerQuarter), map_120(), assets);
        auto trimmed_program = trimmed.store.read();
        auto whole_program = whole.store.read();
        REQUIRE(trimmed_program);
        REQUIRE(whole_program);

        const auto& compiled = only_audio_clip(*trimmed_program);
        REQUIRE(compiled.source_time_mapping ==
                AudioClipRendererProgram::SourceTimeMapping::OfflineStretchArtifact);
        REQUIRE(compiled.offline_stretch_artifact);
        // The artifact still spans the authored quarter note and still holds
        // all 24'000 of its frames. A re-keyed artifact would hold only the
        // retained window's worth and would have stretched the whole source
        // into it.
        REQUIRE(compiled.offline_stretch_artifact->key.musical_tick_start == TickPosition{0});
        REQUIRE(compiled.offline_stretch_artifact->key.musical_tick_end ==
                TickPosition{kTicksPerQuarter});
        REQUIRE(compiled.offline_stretch_artifact->key.target_frame_count == 24'000);
        REQUIRE(compiled.audio->num_frames() == 24'000);
        REQUIRE(compiled.source_start == geometry.expected_artifact_frame_start);
        REQUIRE(compiled.source_frame_count == geometry.expected_window_frames);
        REQUIRE(compiled.timeline_frame_count == geometry.expected_window_frames);
        // The clip also has to satisfy the linker, which is where the SDK
        // states the relationship between the frames a window reads and the
        // ticks it covers. A window trimmed by less than a frame is the shape
        // that relationship is easiest to state as an equivalence it does not
        // have, and stating it that way rejects a clip that is correct.
        REQUIRE(link_audio_track_program({3}, {compiled}, {}));
        // The untrimmed nesting reaches the same artifact, so the two renders
        // below differ only in which frames of it each leaf reads.
        REQUIRE(only_audio_clip(*whole_program).offline_stretch_artifact->key ==
                compiled.offline_stretch_artifact->key);

        // Root sample 8'000 is inside every geometry's retained window and
        // inside the untrimmed placement, so both programs have audio there.
        constexpr std::int64_t kRenderSample = 8'000;
        Output trimmed_output(1, 256);
        Output whole_output(1, 256);
        REQUIRE(ArrangementAudioRenderer::process(
                    *trimmed_program, snapshot(*trimmed_program, 256, kRenderSample),
                    trimmed_output.view()) == AudioRenderStatus::Rendered);
        REQUIRE(ArrangementAudioRenderer::process(
                    *whole_program, snapshot(*whole_program, 256, kRenderSample),
                    whole_output.view()) == AudioRenderStatus::Rendered);
        // Bit-identity, not a tolerance: the retained window renders exactly
        // what the untrimmed nesting renders over the same root ticks.
        REQUIRE(trimmed_output.storage == whole_output.storage);

        // Positive control: the equality above is about buffers that carry
        // audio. A window reading the wrong frames of a silent artifact would
        // satisfy it too, so the render has to be non-silent and non-constant.
        REQUIRE(std::any_of(trimmed_output.storage[0].begin(), trimmed_output.storage[0].end(),
                            [](float sample) { return sample != 0.0f; }));
        REQUIRE(std::adjacent_find(trimmed_output.storage[0].begin(),
                                   trimmed_output.storage[0].end(),
                                   std::not_equal_to<>()) != trimmed_output.storage[0].end());

        // Negative control: the same comparison against a different point in
        // the same artifact fails, so the equality is a statement about which
        // frames the window selected and not about a buffer that matches
        // everything.
        Output displaced_output(1, 256);
        REQUIRE(ArrangementAudioRenderer::process(
                    *whole_program, snapshot(*whole_program, 256, kRenderSample + 1'024),
                    displaced_output.view()) == AudioRenderStatus::Rendered);
        REQUIRE(displaced_output.storage != whole_output.storage);
    }
}

TEST_CASE("Nested stretched media placed before its authored origin still windows the artifact") {
    // The root places the child at tick zero but reads it from a quarter of the
    // way in, so the authored quarter note begins before the root's own origin.
    // No document clip can say that, which is why the authored range travels
    // beside the leaf rather than being recovered from the placement.
    const auto assets = stretch_assets();
    auto project = stretched_nesting(kTicksPerQuarter / 4, 3 * kTicksPerQuarter / 4, 0);
    const auto leaf = lower_only_media_leaf(*project);
    REQUIRE(leaf.authored_window_start == kTicksPerQuarter / 4);
    REQUIRE(leaf.clip.start() == TickPosition{0});

    CompiledFixture compiled_fixture(project, map_120(), assets);
    auto program = compiled_fixture.store.read();
    REQUIRE(program);
    const auto& compiled = only_audio_clip(*program);
    REQUIRE(compiled.offline_stretch_artifact);
    REQUIRE(compiled.offline_stretch_artifact->key.musical_tick_start.value ==
            -kTicksPerQuarter / 4);
    REQUIRE(compiled.offline_stretch_artifact->key.musical_tick_end.value ==
            3 * kTicksPerQuarter / 4);
    REQUIRE(compiled.audio->num_frames() == 24'000);
    REQUIRE(compiled.source_start == 6'000);
    REQUIRE(compiled.source_frame_count == 18'000);

    Output output(1, 256);
    REQUIRE(ArrangementAudioRenderer::process(*program, snapshot(*program, 256, 2'000),
                                              output.view()) == AudioRenderStatus::Rendered);
    REQUIRE(std::any_of(output.storage[0].begin(), output.storage[0].end(),
                        [](float sample) { return sample != 0.0f; }));
}

TEST_CASE("Complete nested media preserves authored time conform intent") {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    for (const auto conform : {TimeConform::Resample, TimeConform::Stretch}) {
        auto child_media =
            musical_media_clip(12, 0, kTicksPerQuarter, 50, 24'000, {}, conform);
        auto child = take(Sequence::create({10}, "child", TickDuration{kTicksPerQuarter},
                                           {track(11, {child_media})}));
        auto root = take(Sequence::create(
            {2}, "root", std::nullopt,
            {track(3, {nested_clip(4, 10, 0, kTicksPerQuarter, 0)})}));
        auto project = take(Project::create(
            ProjectInput{{1}, "complete nested conform", 100, {2},
                         {{50, "source", 24'000, {48'000, 1}, hash}}, {root, child}}));
        const auto tempo = map_120();
        SequenceContentLowerer lowerer(project, *tempo, 100, 100);
        std::vector<LoweredClip> lowered;
        const auto begun = lowerer.begin_track(*project.find_sequence({2})->find_track({3}), lowered);
        REQUIRE_FALSE(begun.error);
        for (;;) {
            const auto step = lowerer.step();
            REQUIRE_FALSE(step.error);
            if (step.complete)
                break;
        }
        REQUIRE(lowered.size() == 2);
        REQUIRE(lowered[0].clip.id() == ItemId{4});
        REQUIRE(lowered[0].clip.time_conform() == TimeConform::None);
        REQUIRE(lowered[1].clip.time_conform() == conform);
    }
}

namespace {

// A child sequence whose single note clip carries modifiers and an authored
// seed, referenced once from the root. `child_note_start`/`child_note_duration`
// let a case place the note so that clipping keeps it, trims it, or removes it
// entirely.
Project modified_nested_project(std::vector<NoteModifier> modifiers, std::uint64_t seed,
                                std::int64_t child_note_start = 120,
                                std::int64_t child_note_duration = 240,
                                std::int64_t reference_source_start = 0,
                                std::int64_t reference_duration = 960) {
    auto notes = take(MidiContent::create(
        {NoteEvent{{13}, {child_note_start}, {child_note_duration}, 40'000, 64, 0},
         NoteEvent{{15}, {600}, {120}, 40'000, 67, 0}},
        std::move(modifiers), seed));
    auto child_clip = take(Clip::create({12}, {0}, {960}, std::move(notes)));
    auto child = take(Sequence::create({10}, "child", TickDuration{960}, {track(11, {child_clip})}));
    auto root = take(Sequence::create(
        {2}, "root", std::nullopt,
        {track(3, {nested_clip(4, 10, 480, reference_duration, reference_source_start)})}));
    ProjectInput input;
    input.id = {1};
    input.name = "modified-nested";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

NoteModifier certain_ratchet(std::uint64_t note_id, std::uint16_t ratchets) {
    NoteModifier modifier;
    modifier.note_id = {note_id};
    modifier.ratchet_count = ratchets;
    return modifier;
}

GrooveTemplate one_step_groove(std::int64_t timing_offset, std::int32_t velocity_scale,
                               std::int32_t timing_strength = kGrooveUnitScale) {
    GrooveTemplateInput input;
    input.step = TickDuration{100};
    input.steps = {GrooveStep{TickDuration{timing_offset}, velocity_scale}};
    input.timing_strength = timing_strength;
    return take(GrooveTemplate::create(std::move(input)));
}

// How the child sequence's groove is authored. `no_table` states no feel at all;
// `zero_strength` carries a real one-entry table whose offsets are scaled to
// nothing. Both displace no material, so both must lower to precisely the window
// the cut describes. They are kept distinct because they are different shapes of
// the same answer — no feel by absence, no feel by scale — and lowering must not
// depend on which shape arrives.
enum class ChaseGroove { authored, no_table, zero_strength };

Project nested_groove_project(bool trim_child = false) {
    auto child_clip = take(Clip::create({12}, {0}, {960}, note_content(13)));
    SequenceInput child_input;
    child_input.id = {10};
    child_input.name = "child";
    child_input.musical_duration = TickDuration{960};
    child_input.tracks = {track(11, {child_clip})};
    child_input.groove = one_step_groove(20, 500);
    auto child = take(Sequence::create(std::move(child_input)));

    auto direct_clip = take(Clip::create({20}, {0}, {960}, note_content(21)));
    const auto reference_duration = trim_child ? 480 : 960;
    SequenceInput root_input;
    root_input.id = {2};
    root_input.name = "root";
    root_input.tracks = {
        track(3, {nested_clip(4, 10, 480, reference_duration)}),
        track(5, {direct_clip}),
    };
    root_input.groove = one_step_groove(80, 2000);
    auto root = take(Sequence::create(std::move(root_input)));

    ProjectInput input;
    input.id = {1};
    input.name = "nested groove";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

// A child holding a note that straddles a cut, a note entirely left of it, and
// one well clear of it. Note 17 (452..466) is the sharpest of the three: it lies
// wholly outside the window the cut describes, so it can reach the output only
// through a widened selection, and can sound only if something then displaces it
// back inside. The cut
// falls at `source_start`, and the placement moves with the cut, so child tick T
// lands on root tick 1000 + T no matter where the cut is. That is what makes the
// variants directly comparable: any difference in the compiled events is a
// difference the trim caused, which is exactly what must not happen.
Project trimmed_groove_chase_project(std::int64_t source_start,
                                     ChaseGroove groove = ChaseGroove::authored) {
    auto notes = take(MidiContent::create({
        NoteEvent{{17}, {452}, {14}, 40'000, 64, 0},
        NoteEvent{{13}, {465}, {100}, 40'000, 64, 0},
        NoteEvent{{15}, {600}, {100}, 40'000, 64, 0},
    }));
    auto child_clip = take(Clip::create({12}, {0}, {960}, std::move(notes)));
    SequenceInput child_input;
    child_input.id = {10};
    child_input.name = "child";
    child_input.musical_duration = TickDuration{960};
    child_input.tracks = {track(11, {child_clip})};
    if (groove == ChaseGroove::authored)
        child_input.groove = one_step_groove(20, kGrooveUnitScale);
    else if (groove == ChaseGroove::zero_strength)
        child_input.groove = one_step_groove(20, kGrooveUnitScale, 0);
    auto child = take(Sequence::create(std::move(child_input)));

    SequenceInput root_input;
    root_input.id = {2};
    root_input.name = "root";
    root_input.tracks = {
        track(3, {nested_clip(4, 10, 1000 + source_start, 960 - source_start, source_start)}),
    };
    auto root = take(Sequence::create(std::move(root_input)));

    ProjectInput input;
    input.id = {1};
    input.name = "trimmed groove chase";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

std::vector<TickPosition> chase_ticks(const Project& project) {
    const auto program = compile(shared(project));
    std::vector<TickPosition> ticks;
    for (const auto& event : program->find_track({3})->arrangement_note_events())
        ticks.push_back(event.tick);
    return ticks;
}

CompileError compile_error_for(const Project& project);

} // namespace

TEST_CASE("Nested MIDI reads exactly its owning sequence groove") {
    const auto program = compile(shared(nested_groove_project()));
    const auto nested_events = program->find_track({3})->arrangement_note_events();
    REQUIRE(nested_events.size() == 2);
    REQUIRE(nested_events[0].tick == TickPosition{620});
    REQUIRE(nested_events[0].velocity == 20'000);
    REQUIRE(nested_events[1].tick == TickPosition{860});

    const auto root_events = program->find_track({5})->arrangement_note_events();
    REQUIRE(root_events.size() == 2);
    REQUIRE(root_events[0].tick == TickPosition{200});
    REQUIRE(root_events[0].velocity == 0xffff);
    REQUIRE(root_events[1].tick == TickPosition{440});
}

TEST_CASE("A nested child that is record-armed or holds an unselected take lowers unchanged") {
    // Neither state reaches lowered output at either level: begin_track reads
    // freeze and the ACTIVE lane, and never record-arm or the lane list. Both
    // used to refuse, so a document that already compiled correctly was
    // rejected for carrying intent that changes nothing.
    const auto plain = compile(shared(nested_child_state_project({})));
    const auto plain_events = plain->find_track({3})->arrangement_note_events();
    REQUIRE(plain_events.size() == 2);

    const auto armed = compile(shared(nested_child_state_project({.record_armed = true})));
    const auto dormant = compile(shared(nested_child_state_project({.dormant_take_lane = true})));
    const auto both = compile(
        shared(nested_child_state_project({.record_armed = true, .dormant_take_lane = true})));

    // NoteProgramEvent compares by every field, so this is identity of sample,
    // tick, clip, note, velocity, pitch, channel and kind — not just position.
    const auto identical = [&](std::span<const NoteProgramEvent> events) {
        return std::equal(events.begin(), events.end(), plain_events.begin(), plain_events.end());
    };
    REQUIRE(identical(armed->find_track({3})->arrangement_note_events()));
    REQUIRE(identical(dormant->find_track({3})->arrangement_note_events()));
    REQUIRE(identical(both->find_track({3})->arrangement_note_events()));
}

TEST_CASE("A nested frozen child refuses with the code that names the freeze") {
    // The negative control for the case above. Freeze substitutes a rendered
    // artifact for the arrangement, and the nested walk reads the arrangement,
    // so compiling would play exactly the material the author froze.
    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = shared(nested_child_state_project({.frozen = true}));
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(std::move(request)));
    REQUIRE(compiler.status().has_error);
    REQUIRE(compiler.status().last_error.code == CompileErrorCode::NestedFrozenTrackUnsupported);
    REQUIRE(compiler.status().last_error.item == ItemId{11});
    REQUIRE_FALSE(store.has_value());
}

TEST_CASE("A nested child with a SELECTED take lane refuses where a dormant one does not") {
    // The same lane and the same take as the dormant case above; only the
    // selection differs. That is what separates this refusal from a blanket
    // one over take lanes, and it is why the fixture authors a real take
    // rather than an empty lane.
    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = shared(
        nested_child_state_project({.dormant_take_lane = true, .active_take_lane = true}));
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(std::move(request)));
    REQUIRE(compiler.status().has_error);
    REQUIRE(compiler.status().last_error.code == CompileErrorCode::NestedActiveTakeUnsupported);
    REQUIRE(compiler.status().last_error.item == ItemId{11});
    REQUIRE_FALSE(store.has_value());
}

TEST_CASE("A trimmed nested MIDI leaf with authored groove lowers like the untrimmed one") {
    // The trim keeps every note this groove touches, so trimming must change
    // nothing at all about how they sound. This case used to be refused
    // outright; it now compiles, and it compiles to the same events.
    const auto trimmed = compile(shared(nested_groove_project(true)));
    const auto trimmed_events = trimmed->find_track({3})->arrangement_note_events();
    const auto untrimmed = compile(shared(nested_groove_project(false)));
    const auto untrimmed_events = untrimmed->find_track({3})->arrangement_note_events();

    REQUIRE(trimmed_events.size() == 2);
    REQUIRE(trimmed_events[0].tick == untrimmed_events[0].tick);
    REQUIRE(trimmed_events[0].tick == TickPosition{620});
    REQUIRE(trimmed_events[0].velocity == untrimmed_events[0].velocity);
    REQUIRE(trimmed_events[0].velocity == 20'000);
    REQUIRE(trimmed_events[1].tick == untrimmed_events[1].tick);
    REQUIRE(trimmed_events[1].tick == TickPosition{860});
}

TEST_CASE("A groove chases a note back across a nested trim edge") {
    // Note 13 is authored at child tick 465, five ticks left of the cut at 470,
    // and the owner's groove pushes it +20. Reading the groove at the note's own
    // authored tick puts it at 485 — inside the retained window — so it sounds,
    // at its full authored length. Selecting first and grooving afterwards would
    // have shortened it to 95 ticks and started it five ticks late.
    //
    // Note 17 is the sharper reading. It runs 452..466, entirely left of the
    // cut, so the window the cut describes excludes it outright. It reaches the
    // output only because selection ran over the widened window, and it sounds
    // only because the groove then carried it to 472. Its presence is therefore
    // a direct reading of the pad rather than of the clamp that follows.
    const auto ticks = chase_ticks(trimmed_groove_chase_project(470));
    REQUIRE(ticks.size() == 6);
    CHECK(ticks[0] == TickPosition{1472});
    CHECK(ticks[1] == TickPosition{1485});
    CHECK(ticks[2] == TickPosition{1486});
    CHECK(ticks[3] == TickPosition{1585});
    CHECK(ticks[4] == TickPosition{1620});
    CHECK(ticks[5] == TickPosition{1720});
}

TEST_CASE("Nested groove timing does not depend on where the trim edge falls") {
    // Three different cuts, all retaining both notes, all placed so that a given
    // child tick lands on a fixed root tick. The groove is read at the note's
    // authored position rather than at its distance from the cut, so all three
    // must agree exactly. Cut 470 is the discriminating one: it is the only cut
    // that falls to the right of note 13, and the only one for which note 17 is
    // present because the window was widened rather than because the cut
    // retained it anyway. A selection that ignored the pad would drop note 17 at
    // 470 alone, and the three would stop agreeing.
    const auto at_400 = chase_ticks(trimmed_groove_chase_project(400));
    const auto at_440 = chase_ticks(trimmed_groove_chase_project(440));
    const auto at_470 = chase_ticks(trimmed_groove_chase_project(470));

    REQUIRE(at_400.size() == 6);
    CHECK(at_400 == at_440);
    CHECK(at_400 == at_470);
    CHECK(at_400[0] == TickPosition{1472});
}

TEST_CASE("A trimmed nested leaf under a feel-free groove is untouched by chasing") {
    // A groove that states no feel displaces nothing, so there is nothing to
    // chase and the leaf must lower to precisely the window the cut describes:
    // note 13 truncated at the cut, starting there and running to its authored
    // end, and note 17 absent entirely because the window was never widened.
    // This is the path every existing nesting takes, and it must not move.
    const auto ticks = chase_ticks(trimmed_groove_chase_project(470, ChaseGroove::no_table));
    REQUIRE(ticks.size() == 4);
    CHECK(ticks[0] == TickPosition{1470});
    CHECK(ticks[1] == TickPosition{1565});
    CHECK(ticks[2] == TickPosition{1600});
    CHECK(ticks[3] == TickPosition{1700});
}

TEST_CASE("A zero-strength groove table chases nothing across a nested trim edge") {
    // A groove that is not feel-free by shape: it carries a real one-entry table,
    // and only its timing strength reduces the displacement to nothing. It must
    // lower to precisely the window the cut describes and agree with the
    // no-table groove exactly.
    //
    // What this asserts is that agreement, and not coverage of the strength-zero
    // short-circuit in groove_timing_reach. That short-circuit cannot be
    // observed from compiled output at all: a note the pad admits lies entirely
    // left of the retained start, and with nothing to displace it the sounding
    // clamp reduces it to zero length and drops it. Measured rather than
    // assumed — with the short-circuit removed, note 17 sits squarely in the
    // pad region and every assertion below still holds, while the same note is
    // plainly visible under the authored groove above. It is a cost guard, not
    // a behavioural one, and no black-box fixture can make it fail.
    const auto ticks =
        chase_ticks(trimmed_groove_chase_project(470, ChaseGroove::zero_strength));
    const auto without_table =
        chase_ticks(trimmed_groove_chase_project(470, ChaseGroove::no_table));
    REQUIRE(ticks.size() == 4);
    CHECK(ticks == without_table);
    CHECK(ticks[0] == TickPosition{1470});
    CHECK(ticks[1] == TickPosition{1565});
    CHECK(ticks[2] == TickPosition{1600});
    CHECK(ticks[3] == TickPosition{1700});
}

TEST_CASE("A nested note clip keeps its modifiers and authored seed") {
    // Ratchet is authored rather than drawn, so it is observable in the compiled
    // event stream without depending on a probability draw: a note that ratchets
    // three times emits three on/off pairs instead of one.
    const auto project =
        modified_nested_project({certain_ratchet(13, 3)}, 0xC0FFEEULL);
    auto program = compile(shared(project));
    const auto events = program->find_track({3})->arrangement_note_events();

    // Note 13 ratcheted x3 plus note 15 unmodified = 4 note-ons.
    std::size_t note_ons = 0;
    for (const auto& event : events)
        if (event.kind == NoteProgramEventKind::On)
            ++note_ons;
    REQUIRE(note_ons == 4);
}

TEST_CASE("A nested note clip drops modifiers whose notes were trimmed away") {
    // The reference starts one tick after note 13 ends, so note 13 is entirely
    // outside the audible window and is removed by clipping. Its modifier must
    // be dropped with it: MidiContent::create refuses a modifier that names an
    // absent note, so passing the companion array through unfiltered would turn
    // this nested sequence into a compile error rather than a valid lowering.
    const auto project = modified_nested_project(
        {certain_ratchet(13, 3)}, 0xC0FFEEULL, 0, 240, /*reference_source_start=*/480);
    auto program = compile(shared(project));
    const auto track = program->find_track({3});
    REQUIRE(track != nullptr);

    // Note 15 survives at source tick 600; note 13 and its modifier are gone.
    std::size_t note_ons = 0;
    for (const auto& event : track->arrangement_note_events())
        if (event.kind == NoteProgramEventKind::On)
            ++note_ons;
    REQUIRE(note_ons == 1);
}

TEST_CASE("A nested note clip carries its modifiers through a partial clip") {
    // Note 13 spans the reference boundary, so clipping shortens it but keeps
    // its identity — and therefore its modifier, because a clipped note retains
    // its id.
    const auto project = modified_nested_project({certain_ratchet(13, 2)}, 7,
                                                 /*child_note_start=*/400,
                                                 /*child_note_duration=*/400,
                                                 /*reference_source_start=*/500);
    auto program = compile(shared(project));
    std::size_t note_ons = 0;
    for (const auto& event : program->find_track({3})->arrangement_note_events())
        if (event.kind == NoteProgramEventKind::On)
            ++note_ons;
    // Note 13 survives partially and still ratchets twice; note 15 survives once.
    REQUIRE(note_ons == 3);
}

namespace {

// A nested project whose CHILD track carries the supplied mixer state. A default
// TrackMixer is transparent, so the same builder produces both the refusal case
// and its positive control.
Project nested_project_with_child_mixer(TrackMixer child_mixer) {
    auto child_clip = take(Clip::create({12}, {0}, {960}, note_content(13)));
    TrackInput child_input;
    child_input.id = {11};
    child_input.name = "child";
    child_input.clips = {child_clip};
    child_input.mixer = child_mixer;
    auto child_track = take(Track::create(std::move(child_input)));
    auto child = take(Sequence::create({10}, "child", TickDuration{960}, {child_track}));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10)})}));
    ProjectInput input;
    input.id = {1};
    input.name = "nested-mixer";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

CompileError compile_error_for(const Project& project) {
    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = shared(project);
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(std::move(request)));
    const auto status = compiler.status();
    REQUIRE(status.has_error);
    return status.last_error;
}

} // namespace

TEST_CASE("A nested child fader over content that cannot carry it is refused") {
    // The child's clips here are notes. A composed gain lands on the flattened
    // leaf's clip gain, and no renderer scales a note event by the gain of the
    // clip that carried it, so folding the fader in would discard it with
    // nothing to read the loss from. Refuse, and name the leaf that has no sink
    // rather than the track that supplied the fader.
    const auto gained = nested_project_with_child_mixer(TrackMixer{0.5f, 0.0f});
    const auto gain_error = compile_error_for(gained);
    REQUIRE(gain_error.code == CompileErrorCode::NestedGainSinkUnsupported);
    REQUIRE(gain_error.item == ItemId{12});

    // Pan is refused on stronger grounds than gain, and keeps its own code: a
    // clip has no stereo placement at all, so there is no value to compose
    // into for any content kind. The refusal names the track that owns it.
    const auto panned = nested_project_with_child_mixer(TrackMixer{1.0f, -0.5f});
    const auto pan_error = compile_error_for(panned);
    REQUIRE(pan_error.code == CompileErrorCode::NestedMixerPanUnsupported);
    REQUIRE(pan_error.item == ItemId{11});

    // Pan is checked before gain, so a track carrying both is reported as the
    // one that can never compose rather than the one that merely lacks a sink
    // here.
    const auto both = nested_project_with_child_mixer(TrackMixer{0.5f, -0.5f});
    REQUIRE(compile_error_for(both).code == CompileErrorCode::NestedMixerPanUnsupported);
}

TEST_CASE("A nested child track with a transparent mixer still lowers") {
    // The positive control for the refusal above: without it, a guard that
    // rejected every nested track would pass the refusal test just as well.
    const auto project = nested_project_with_child_mixer(TrackMixer{});
    auto program = compile(shared(project));
    const auto events = program->find_track({3})->arrangement_note_events();
    REQUIRE_FALSE(events.empty());
}

namespace {

// The three gain stages a nested media placement stacks in series, settable
// independently so one builder produces the composed case, the identity
// control, and each refusal.
struct NestedGainStages {
    ClipPlaybackProperties placement{};
    TrackMixer child_mixer{};
    ClipPlaybackProperties leaf{};
};

std::vector<float> unit_ramp() {
    std::vector<float> ramp(24'000);
    for (std::size_t frame = 0; frame < ramp.size(); ++frame)
        ramp[frame] = static_cast<float>(frame + 1) / static_cast<float>(ramp.size());
    return ramp;
}

// One media leaf inside one nested sequence, under a placement on track 3.
Project nested_gain_project(NestedGainStages stages, std::size_t frame_count) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    auto child_media = musical_media_clip(12, 0, kTicksPerQuarter, 50, frame_count, stages.leaf);
    TrackInput child_input;
    child_input.id = {11};
    child_input.name = "child";
    child_input.clips = {child_media};
    child_input.mixer = stages.child_mixer;
    auto child = take(Sequence::create({10}, "child", TickDuration{kTicksPerQuarter},
                                       {take(Track::create(std::move(child_input)))}));
    auto placement = take(Clip::create({4}, {kTicksPerQuarter}, {kTicksPerQuarter},
                                       SequenceRef{{10}, {0}}, stages.placement));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {placement})}));
    ProjectInput input;
    input.id = {1};
    input.name = "nested gain";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = {{50, "ramp", frame_count, {48'000, 1}, hash}};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

// The same media leaf reached through TWO placements, so composition has to
// happen once per level rather than once overall.
Project doubly_nested_gain_project(NestedGainStages stages, std::size_t frame_count) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    auto leaf_media = musical_media_clip(12, 0, kTicksPerQuarter, 50, frame_count, stages.leaf);
    TrackInput leaf_input;
    leaf_input.id = {11};
    leaf_input.name = "leaf";
    leaf_input.clips = {leaf_media};
    leaf_input.mixer = stages.child_mixer;
    auto leaf = take(Sequence::create({10}, "leaf", TickDuration{kTicksPerQuarter},
                                      {take(Track::create(std::move(leaf_input)))}));

    auto inner_placement =
        take(Clip::create({22}, {0}, {kTicksPerQuarter}, SequenceRef{{10}, {0}}, stages.placement));
    TrackInput middle_input;
    middle_input.id = {21};
    middle_input.name = "middle";
    middle_input.clips = {inner_placement};
    middle_input.mixer = stages.child_mixer;
    auto middle = take(Sequence::create({20}, "middle", TickDuration{kTicksPerQuarter},
                                        {take(Track::create(std::move(middle_input)))}));

    auto outer_placement = take(Clip::create({4}, {kTicksPerQuarter}, {kTicksPerQuarter},
                                             SequenceRef{{20}, {0}}, stages.placement));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {outer_placement})}));
    ProjectInput input;
    input.id = {1};
    input.name = "doubly nested gain";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = {{50, "ramp", frame_count, {48'000, 1}, hash}};
    input.sequences = {root, middle, leaf};
    return take(Project::create(std::move(input)));
}

CompileError compile_error_with_assets(const Project& project,
                                       const std::shared_ptr<const DecodedAudioAssetPool>& assets) {
    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = shared(project);
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    request.audio_assets = assets;
    REQUIRE(compiler.submit(std::move(request)));
    const auto status = compiler.status();
    REQUIRE(status.has_error);
    REQUIRE_FALSE(store.has_value());
    return status.last_error;
}

} // namespace

TEST_CASE("Nested gain stages compose by multiplying into the flattened leaf") {
    const auto ramp = unit_ramp();
    const auto data = audio_data({ramp});
    const auto assets = pool({{{50}, data}});
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));

    // Powers of two so the product is exact in float and an equality assertion
    // is measuring composition rather than rounding.
    const NestedGainStages halved{
        {.gain_linear = 0.5f}, TrackMixer{0.5f, 0.0f}, {.gain_linear = 0.5f}};
    CompiledFixture composed(shared(nested_gain_project(halved, ramp.size())), map_120(), assets);
    auto composed_program = composed.store.read();
    const auto* composed_audio = composed_program->find_track({3})->audio_program();
    REQUIRE(composed_audio != nullptr);
    REQUIRE(composed_audio->clips().size() == 1);
    REQUIRE(composed_audio->clips()[0].gain_linear == 0.5f * 0.5f * 0.5f);

    // The contract is not just "some smaller number": nesting must be
    // transparent, so the composed placement has to render exactly like the
    // one clip somebody would have authored by hand at the product gain.
    auto direct_media = musical_media_clip(4, kTicksPerQuarter, kTicksPerQuarter, 50, ramp.size(),
                                           {.gain_linear = 0.125f});
    CompiledFixture flattened(project_with_tracks({track(3, {direct_media})},
                                                  {{50, "ramp", ramp.size(), {48'000, 1}, hash}}),
                              map_120(), assets);
    auto flattened_program = flattened.store.read();
    Output composed_output(1, 256);
    Output flattened_output(1, 256);
    REQUIRE(ArrangementAudioRenderer::process(
                *composed_program, snapshot(*composed_program, 256, 24'100),
                composed_output.view()) == AudioRenderStatus::Rendered);
    REQUIRE(ArrangementAudioRenderer::process(
                *flattened_program, snapshot(*flattened_program, 256, 24'100),
                flattened_output.view()) == AudioRenderStatus::Rendered);
    REQUIRE(composed_output.storage == flattened_output.storage);
    // Without this the comparison above would pass on two silent buffers.
    REQUIRE(composed_output.storage[0][0] != 0.0f);

    // The identity control. A transparent nesting must leave the leaf's own
    // authored gain exactly as authored — not a product that happens to be
    // close — or every equality above is measuring an accident.
    const NestedGainStages transparent{{}, TrackMixer{}, {.gain_linear = 0.3f}};
    CompiledFixture identity(shared(nested_gain_project(transparent, ramp.size())), map_120(),
                             assets);
    auto identity_program = identity.store.read();
    REQUIRE(identity_program->find_track({3})->audio_program()->clips()[0].gain_linear == 0.3f);
}

TEST_CASE("Nested gain composes once per level of nesting") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});
    // Two placements and two child faders, each at 0.5, over a unity leaf.
    const NestedGainStages halved{{.gain_linear = 0.5f}, TrackMixer{0.5f, 0.0f}, {}};
    CompiledFixture deep(shared(doubly_nested_gain_project(halved, ramp.size())), map_120(),
                         assets);
    auto program = deep.store.read();
    const auto* audio = program->find_track({3})->audio_program();
    REQUIRE(audio != nullptr);
    REQUIRE(audio->clips().size() == 1);
    // Outer placement, middle track fader, inner placement, leaf track fader.
    REQUIRE(audio->clips()[0].gain_linear == 0.0625f);
}

TEST_CASE("Nested mixer state with no composition rule keeps its own refusal") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});

    // Pan over a media leaf: the sink that accepts gain has no
    // stereo placement to accept a balance.
    const NestedGainStages panned{{}, TrackMixer{1.0f, -0.5f}, {}};
    const auto pan_error =
        compile_error_with_assets(nested_gain_project(panned, ramp.size()), assets);
    REQUIRE(pan_error.code == CompileErrorCode::NestedMixerPanUnsupported);
    REQUIRE(pan_error.item == ItemId{11});

    // The positive control: an identical fixture with that stage neutral
    // compiles, so the refusal above is naming the state it claims to and not
    // simply rejecting every media placement.
    CompiledFixture allowed(shared(nested_gain_project({{}, TrackMixer{}, {}}, ramp.size())),
                            map_120(), assets);
    auto program = allowed.store.read();
    REQUIRE(program->find_track({3})->audio_program()->clips().size() == 1);
}

namespace {

ClipPlaybackProperties fade_properties(std::int64_t fade_in, std::int64_t fade_out,
                                       ClipFadeShape shape = ClipFadeShape::Linear) {
    return {.gain_linear = 1.0f,
            .fade_in_duration = static_cast<std::uint64_t>(fade_in),
            .fade_out_duration = static_cast<std::uint64_t>(fade_out),
            .fade_shape = shape};
}

// One media leaf under one placement on track 3. `split_leaf` cuts the child's
// media in two adjacent halves that read the same source frames the single leaf
// reads, so a case can put a ramp edge inside the second half and still compare
// against the undivided answer.
Project placement_fade_project(ClipPlaybackProperties placement_playback,
                               ClipPlaybackProperties leaf_playback, std::size_t frame_count,
                               bool split_leaf = false) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    std::vector<Clip> child_clips;
    if (split_leaf) {
        const auto half = frame_count / 2;
        child_clips.push_back(musical_media_clip(12, 0, kTicksPerQuarter / 2, 50, half,
                                                 leaf_playback, TimeConform::None, 0));
        child_clips.push_back(musical_media_clip(13, kTicksPerQuarter / 2, kTicksPerQuarter / 2, 50,
                                                 half, leaf_playback, TimeConform::None, half));
    } else {
        child_clips.push_back(
            musical_media_clip(12, 0, kTicksPerQuarter, 50, frame_count, leaf_playback));
    }
    auto child = take(Sequence::create({10}, "child", TickDuration{kTicksPerQuarter},
                                       {track(11, std::move(child_clips))}));
    auto placement = take(Clip::create({4}, {kTicksPerQuarter}, {kTicksPerQuarter},
                                       SequenceRef{{10}, {0}}, placement_playback));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {placement})}));
    ProjectInput input;
    input.id = {1};
    input.name = "placement fade";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = {{50, "ramp", frame_count, {48'000, 1}, hash}};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

// The same media sitting directly on the root track at the same ticks, carrying
// the fade the placement above carried. A ramp covering exactly one whole leaf
// has to read like that fade authored on the leaf itself.
std::shared_ptr<const Project> hand_flattened_fade_project(ClipPlaybackProperties playback,
                                                           std::size_t frame_count) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    auto media =
        musical_media_clip(4, kTicksPerQuarter, kTicksPerQuarter, 50, frame_count, playback);
    return project_with_tracks({track(3, {media})}, {{50, "ramp", frame_count, {48'000, 1}, hash}});
}

// One media leaf reached through two placements, each carrying its own ramp, so
// composition has to happen once per level rather than once overall.
// `outer_duration` shorter than a quarter trims the inner placement, which is
// how an inner ramp comes to be longer than the window that survives.
Project doubly_nested_fade_project(ClipPlaybackProperties outer, ClipPlaybackProperties inner,
                                   std::size_t frame_count,
                                   std::int64_t outer_duration = kTicksPerQuarter) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    auto leaf_media = musical_media_clip(12, 0, kTicksPerQuarter, 50, frame_count);
    auto leaf = take(
        Sequence::create({10}, "leaf", TickDuration{kTicksPerQuarter}, {track(11, {leaf_media})}));
    auto inner_placement =
        take(Clip::create({22}, {0}, {kTicksPerQuarter}, SequenceRef{{10}, {0}}, inner));
    auto middle = take(Sequence::create({20}, "middle", TickDuration{kTicksPerQuarter},
                                        {track(21, {inner_placement})}));
    auto outer_placement = take(
        Clip::create({4}, {kTicksPerQuarter}, {outer_duration}, SequenceRef{{20}, {0}}, outer));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {outer_placement})}));
    ProjectInput input;
    input.id = {1};
    input.name = "doubly nested fade";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = {{50, "ramp", frame_count, {48'000, 1}, hash}};
    input.sequences = {root, middle, leaf};
    return take(Project::create(std::move(input)));
}

// A child sequence holding one MIDI clip under a placement that carries a head
// ramp. `note_clip_start` decides whether the ramp reaches the clip at all.
Project faded_note_placement_project(std::int64_t fade_in, std::int64_t note_clip_start) {
    auto child_clip = take(Clip::create(
        {12}, {note_clip_start}, {kTicksPerQuarter - note_clip_start}, note_content(13, 0, 240)));
    auto child = take(
        Sequence::create({10}, "child", TickDuration{kTicksPerQuarter}, {track(11, {child_clip})}));
    auto placement = take(Clip::create({4}, {kTicksPerQuarter}, {kTicksPerQuarter},
                                       SequenceRef{{10}, {0}}, fade_properties(fade_in, 0)));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {placement})}));
    ProjectInput input;
    input.id = {1};
    input.name = "faded note placement";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

// The whole placement window, so no case can pass by rendering a stretch of it
// that happens to sit outside every ramp.
constexpr std::uint32_t kPlacementFrames = 24'000;
constexpr std::int64_t kPlacementStart = 24'000;

std::vector<float> render_placement(const Project& project,
                                    const std::shared_ptr<const DecodedAudioAssetPool>& assets) {
    CompiledFixture compiled(shared(project), map_120(), assets);
    auto program = compiled.store.read();
    REQUIRE(program);
    Output output(1, kPlacementFrames);
    REQUIRE(ArrangementAudioRenderer::process(*program,
                                              snapshot(*program, kPlacementFrames, kPlacementStart),
                                              output.view()) == AudioRenderStatus::Rendered);
    return output.storage[0];
}

std::vector<float> render_placement(const std::shared_ptr<const Project>& project,
                                    const std::shared_ptr<const DecodedAudioAssetPool>& assets) {
    return render_placement(*project, assets);
}

double worst_difference(const std::vector<float>& left, const std::vector<float>& right) {
    REQUIRE(left.size() == right.size());
    double worst = 0.0;
    for (std::size_t frame = 0; frame < left.size(); ++frame)
        worst = std::max(
            worst, std::abs(static_cast<double>(left[frame]) - static_cast<double>(right[frame])));
    return worst;
}

double peak(const std::vector<float>& samples) {
    double worst = 0.0;
    for (const auto sample : samples)
        worst = std::max(worst, std::abs(static_cast<double>(sample)));
    return worst;
}

// A placement ramp reads progress through a double and an authored fade reads
// it through a float, so two renders that agree can still land a unit apart in
// the last place. This margin is far above that and roughly 120 dB below the
// difference any of the controls below has to show.
constexpr double kSameRender = 1.0e-6;
constexpr double kDifferentRender = 1.0e-3;

} // namespace

TEST_CASE("A placement fade composes over the leaves it was flattened into") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});
    constexpr auto kHalf = kTicksPerQuarter / 2;

    struct Geometry {
        const char* label;
        std::int64_t fade_in;
        std::int64_t fade_out;
        ClipFadeShape shape;
    };
    const std::array geometries{
        Geometry{"head ramp, shaped", kHalf, 0, ClipFadeShape::EqualPower},
        Geometry{"head ramp, linear", kHalf, 0, ClipFadeShape::Linear},
        Geometry{"tail ramp, shaped", 0, kHalf, ClipFadeShape::EqualPower},
        Geometry{"tail ramp, linear", 0, kHalf, ClipFadeShape::Linear},
        Geometry{"both ends, shaped", kHalf, kHalf, ClipFadeShape::EqualPower},
    };

    const auto dry =
        render_placement(hand_flattened_fade_project(fade_properties(0, 0), ramp.size()), assets);
    REQUIRE(peak(dry) > 0.1);

    for (const auto& geometry : geometries) {
        INFO(geometry.label);
        const auto authored = fade_properties(geometry.fade_in, geometry.fade_out, geometry.shape);
        const auto nested =
            render_placement(placement_fade_project(authored, {}, ramp.size()), assets);
        const auto flattened =
            render_placement(hand_flattened_fade_project(authored, ramp.size()), assets);

        // The ramp the placement carried and the same ramp authored on the leaf
        // are the same ramp, so they have to read the same.
        REQUIRE(worst_difference(nested, flattened) <= kSameRender);
        // Without this the equality above would pass on two buffers the fade
        // had never touched.
        REQUIRE(worst_difference(nested, dry) > kDifferentRender);
        REQUIRE(peak(nested) > 0.1);

        if (geometry.shape == ClipFadeShape::EqualPower) {
            // The discriminating control. Carrying the ramp as a pair of
            // endpoint gains and interpolating between them lands on precisely
            // the linear answer, agreeing at both edges and bending the wrong
            // way in between, so the shaped result must differ from it.
            const auto endpoint_lerp = render_placement(
                hand_flattened_fade_project(
                    fade_properties(geometry.fade_in, geometry.fade_out, ClipFadeShape::Linear),
                    ramp.size()),
                assets);
            REQUIRE(worst_difference(nested, endpoint_lerp) > kDifferentRender);
        }
    }
}

TEST_CASE("A placement fade multiplies with the leaf's own fade") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});
    constexpr auto kHalf = kTicksPerQuarter / 2;
    constexpr auto kQuartered = kTicksPerQuarter / 4;

    // Shapes deliberately differ, and both ends of both fades are authored, so
    // one leaf sits under four ramps at once and no single shape can stand in
    // for their product.
    const auto placement = fade_properties(kHalf, kHalf, ClipFadeShape::EqualPower);
    const auto leaf = fade_properties(kQuartered, kQuartered, ClipFadeShape::Linear);

    const auto neither = render_placement(placement_fade_project({}, {}, ramp.size()), assets);
    const auto placement_only =
        render_placement(placement_fade_project(placement, {}, ramp.size()), assets);
    const auto leaf_only = render_placement(placement_fade_project({}, leaf, ramp.size()), assets);
    const auto both =
        render_placement(placement_fade_project(placement, leaf, ramp.size()), assets);

    // Each ramp scales the signal, so applying both scales it by the product:
    // both x neither has to equal placement_only x leaf_only sample for sample.
    std::vector<float> product_of_renders(neither.size());
    std::vector<float> render_of_product(neither.size());
    for (std::size_t frame = 0; frame < neither.size(); ++frame) {
        product_of_renders[frame] = placement_only[frame] * leaf_only[frame];
        render_of_product[frame] = both[frame] * neither[frame];
    }
    REQUIRE(worst_difference(product_of_renders, render_of_product) <= kSameRender);

    // The controls that make that identity say something. A placement ramp that
    // replaced the leaf's fade would read like the placement alone; one that
    // was dropped would read like the leaf alone.
    REQUIRE(worst_difference(both, placement_only) > kDifferentRender);
    REQUIRE(worst_difference(both, leaf_only) > kDifferentRender);
    REQUIRE(peak(both) > 0.1);
}

TEST_CASE("A placement fade reads the same across a boundary the flattening cut") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});
    // Three quarters of the window at each end, so the head ramp opens inside
    // the second leaf, the tail ramp opens inside the first, and each leaf
    // straddles an edge nothing clipped it at.
    const auto placement = fade_properties(3 * kTicksPerQuarter / 4, 3 * kTicksPerQuarter / 4,
                                           ClipFadeShape::EqualPower);

    CompiledFixture split(shared(placement_fade_project(placement, {}, ramp.size(), true)),
                          map_120(), assets);
    auto split_program = split.store.read();
    REQUIRE(split_program->find_track({3})->audio_program()->clips().size() == 2);
    CompiledFixture whole(shared(placement_fade_project(placement, {}, ramp.size(), false)),
                          map_120(), assets);
    REQUIRE(whole.store.read()->find_track({3})->audio_program()->clips().size() == 1);

    const auto cut =
        render_placement(placement_fade_project(placement, {}, ramp.size(), true), assets);
    const auto uncut =
        render_placement(placement_fade_project(placement, {}, ramp.size(), false), assets);
    // Where the flattening happened to cut the child is not audible: the gain
    // is a function of the position, so the two leaves read the same number at
    // the frame they share.
    REQUIRE(worst_difference(cut, uncut) <= kSameRender);
    // Without this the equality would hold on two renders no ramp reached.
    const auto dry = render_placement(placement_fade_project({}, {}, ramp.size(), true), assets);
    REQUIRE(worst_difference(cut, dry) > kDifferentRender);
    REQUIRE(peak(cut) > 0.1);
}

TEST_CASE("Placement fades compose once per level of nesting") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});
    const auto outer = fade_properties(kTicksPerQuarter / 2, 0, ClipFadeShape::EqualPower);
    const auto inner = fade_properties(kTicksPerQuarter / 4, 0, ClipFadeShape::Linear);

    const auto neither = render_placement(doubly_nested_fade_project({}, {}, ramp.size()), assets);
    const auto outer_only =
        render_placement(doubly_nested_fade_project(outer, {}, ramp.size()), assets);
    const auto inner_only =
        render_placement(doubly_nested_fade_project({}, inner, ramp.size()), assets);
    const auto both =
        render_placement(doubly_nested_fade_project(outer, inner, ramp.size()), assets);

    std::vector<float> product_of_renders(neither.size());
    std::vector<float> render_of_product(neither.size());
    for (std::size_t frame = 0; frame < neither.size(); ++frame) {
        product_of_renders[frame] = outer_only[frame] * inner_only[frame];
        render_of_product[frame] = both[frame] * neither[frame];
    }
    REQUIRE(worst_difference(product_of_renders, render_of_product) <= kSameRender);
    REQUIRE(worst_difference(both, outer_only) > kDifferentRender);
    REQUIRE(worst_difference(both, inner_only) > kDifferentRender);
    REQUIRE(peak(both) > 0.1);
}

TEST_CASE("A trimmed inner placement keeps the ramp its untrimmed extent authored") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});
    // The outer placement keeps a quarter of the window the inner ramp covers
    // half of, so the ramp is longer than the clip that survives the trim and
    // has to travel beside the leaf rather than on it.
    const auto inner = fade_properties(kTicksPerQuarter / 2, 0, ClipFadeShape::EqualPower);
    constexpr auto kKept = kTicksPerQuarter / 4;

    CompiledFixture trimmed(shared(doubly_nested_fade_project({}, inner, ramp.size(), kKept)),
                            map_120(), assets);
    auto program = trimmed.store.read();
    REQUIRE(program->find_track({3})->audio_program()->clips().size() == 1);

    Output faded(1, 6'000);
    REQUIRE(ArrangementAudioRenderer::process(*program, snapshot(*program, 6'000, kPlacementStart),
                                              faded.view()) == AudioRenderStatus::Rendered);
    CompiledFixture plain(shared(doubly_nested_fade_project({}, {}, ramp.size(), kKept)), map_120(),
                          assets);
    auto plain_program = plain.store.read();
    Output dry(1, 6'000);
    REQUIRE(ArrangementAudioRenderer::process(*plain_program,
                                              snapshot(*plain_program, 6'000, kPlacementStart),
                                              dry.view()) == AudioRenderStatus::Rendered);

    // The retained window opens at the ramp's silent end, so it starts from
    // nothing and reaches halfway up the ramp rather than jumping in part-way.
    REQUIRE(std::abs(static_cast<double>(faded.storage[0][0])) < 1.0e-7);
    REQUIRE(std::abs(static_cast<double>(dry.storage[0][0])) > 1.0e-7);
    REQUIRE(worst_difference(faded.storage[0], dry.storage[0]) > kDifferentRender);
    REQUIRE(peak(dry.storage[0]) > 0.01);
}

TEST_CASE("A placement fade refuses only the leaves its ramp reaches") {
    // A note clip is not a sink for a clip gain, so a ramp landing on one has
    // nowhere to go and says so rather than playing at full level.
    const auto reached = compile_error_for(faded_note_placement_project(kTicksPerQuarter / 2, 0));
    REQUIRE(reached.code == CompileErrorCode::NestedPlacementFadeUnsupported);
    REQUIRE(reached.item == ItemId{12});

    // The same placement over a clip that begins after the ramp is fully open
    // reads unity for its whole length, so there is nothing to refuse.
    auto program =
        compile(shared(faded_note_placement_project(kTicksPerQuarter / 4, kTicksPerQuarter / 2)));
    REQUIRE_FALSE(program->find_track({3})->arrangement_note_events().empty());
}

namespace {

// One controller stream a clip can carry beside its notes. The address is a
// plain channel-voice controller, and the identities stay clear of the note
// identity the builders below use.
MidiExpressionLane controller_lane() {
    return MidiExpressionLane{
        {20}, MidiLaneAddress{0, 0, 11, 0, 74}, {{{21}, {0}, 0}, {{22}, {240}, 0xffffffff}}};
}

// A flat track holding one MIDI clip, with or without a controller lane, so the
// refusal and its control differ in exactly the lane.
Project flat_note_project(std::vector<MidiExpressionLane> lanes) {
    auto content = take(MidiContent::create({NoteEvent{{13}, {120}, {240}, 40'000, 64, 0}}, {}, 0,
                                            std::move(lanes)));
    auto clip = take(Clip::create({12}, {0}, {960}, std::move(content)));
    auto root = take(Sequence::create({2}, "root", TickDuration{960}, {track(3, {clip})}));
    ProjectInput input;
    input.id = {1};
    input.name = "flat notes";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.sequences = {root};
    return take(Project::create(std::move(input)));
}

// A lane-bearing child clip the placement trims: the reference admits the first
// half of the child, so the retained window ends before the child does.
Project trimmed_nested_lane_project(MidiExpressionLane lane = controller_lane()) {
    auto content = take(MidiContent::create({NoteEvent{{13}, {120}, {240}, 40'000, 64, 0}}, {}, 0,
                                            {std::move(lane)}));
    auto child_clip = take(Clip::create({12}, {0}, {960}, std::move(content)));
    auto child =
        take(Sequence::create({10}, "child", TickDuration{960}, {track(11, {child_clip})}));
    auto root = take(
        Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 480, 480)})}));
    ProjectInput input;
    input.id = {1};
    input.name = "trimmed nested lane";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

// The mirror of the fixture above: source_start 480 admits the child's SECOND
// half, so the retained window starts inside the child and anything authored
// before it has to be chased rather than dropped.
Project left_trimmed_nested_lane_project(MidiExpressionLane lane = controller_lane()) {
    auto content = take(MidiContent::create({NoteEvent{{13}, {600}, {240}, 40'000, 64, 0}}, {}, 0,
                                            {std::move(lane)}));
    auto child_clip = take(Clip::create({12}, {0}, {960}, std::move(content)));
    auto child =
        take(Sequence::create({10}, "child", TickDuration{960}, {track(11, {child_clip})}));
    auto root = take(Sequence::create({2}, "root", std::nullopt,
                                      {track(3, {nested_clip(4, 10, 480, 480, 480)})}));
    ProjectInput input;
    input.id = {1};
    input.name = "left trimmed nested lane";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

// Compiles and returns the compiler status, so a test can assert the typed
// refusal a lane shape earns without rebuilding the harness each time.
CompilerStatus compile_status(std::shared_ptr<const Project> project) {
    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = std::move(project);
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(std::move(request)));
    return compiler.status();
}

} // namespace

TEST_CASE("A clip carrying expression lanes compiles with its controllers intact") {
    // This clip was refused while the note program had nowhere to put a
    // controller value. It now compiles, and the assertion that matters is that
    // both authored points survive with their address, value and provenance:
    // publishing a lane-less program was the loss the old refusal existed to
    // prevent, so "it compiled" alone would not prove the gap closed.
    const auto program = compile(shared(flat_note_project({controller_lane()})));
    const auto events = program->find_track({3})->arrangement_controller_events();
    REQUIRE(events.size() == 2);
    REQUIRE(events[0].tick == TickPosition{0});
    REQUIRE(events[0].value == 0);
    REQUIRE(events[1].tick == TickPosition{240});
    REQUIRE(events[1].value == 0xffffffff);
    for (const auto& event : events) {
        REQUIRE(event.address == MidiLaneAddress{0, 0, 11, 0, 74});
        REQUIRE(event.lane_id == ItemId{20});
        REQUIRE(event.clip_id == ItemId{12});
        REQUIRE(event.origin == ControllerProgramEventOrigin::Authored);
    }
    REQUIRE(events[0].point_id == ItemId{21});
    REQUIRE(events[1].point_id == ItemId{22});
    // The notes did not regress on the way through.
    REQUIRE(program->find_track({3})->arrangement_note_events().size() == 2);
}

TEST_CASE("A clip with no expression lanes still compiles") {
    // The positive control for the lane path above: a compiler that emitted
    // controllers for every MIDI clip would pass that test just as well.
    const auto program = compile(shared(flat_note_project({})));
    REQUIRE(program->find_track({3})->arrangement_note_events().size() == 2);
    REQUIRE(program->find_track({3})->arrangement_controller_events().empty());
}

TEST_CASE("A trimmed nested lane chases the value sounding at its window start") {
    // The causal test for the chase rule. The placement retains the second half
    // of the child, and BOTH authored points sit before that window, so a
    // lowerer that simply dropped out-of-window points would render this lane
    // silent while the document plainly authors a value for it. The rule the
    // lane's own storage documents says the sounding value is the last point at
    // or before the boundary, so exactly one derived point must appear at the
    // window start carrying the later of the two values.
    //
    // Remove the chase step in the lowerer and this assertion fails by finding
    // no events at all, which is the loss it exists to catch.
    const auto program = compile(shared(left_trimmed_nested_lane_project()));
    const auto events = program->find_track({3})->arrangement_controller_events();
    REQUIRE(events.size() == 1);
    REQUIRE(events[0].value == 0xffffffff);
    REQUIRE(events[0].origin == ControllerProgramEventOrigin::Chased);
    // Provenance survives the derivation: the derived point keeps the identity
    // of the authored entry it read, so the value stays traceable.
    REQUIRE(events[0].point_id == ItemId{22});
    REQUIRE(events[0].lane_id == ItemId{20});
    REQUIRE(events[0].address == MidiLaneAddress{0, 0, 11, 0, 74});
}

TEST_CASE("A lane authoring nothing before its window start contributes no value") {
    // Absent, not zero. Zero is a controller value a user can author and mean,
    // so a lane with nothing to say on entry must stay silent rather than
    // fabricate a default.
    auto lane = controller_lane();
    lane.points = {{{21}, {900}, 0x1234}}; // after the retained window start
    const auto program = compile(shared(left_trimmed_nested_lane_project(lane)));
    const auto events = program->find_track({3})->arrangement_controller_events();
    for (const auto& event : events)
        REQUIRE(event.origin != ControllerProgramEventOrigin::Chased);
}

TEST_CASE("An authored value at the window start outranks the chased one") {
    // Two entries at one position have no ordering rule, so the authored point
    // wins outright and nothing is derived beside it.
    auto lane = controller_lane();
    lane.points = {{{21}, {0}, 0x11}, {{22}, {240}, 0x22}, {{23}, {480}, 0x33}};
    const auto program = compile(shared(left_trimmed_nested_lane_project(lane)));
    const auto events = program->find_track({3})->arrangement_controller_events();
    REQUIRE_FALSE(events.empty());
    REQUIRE(events[0].value == 0x33);
    REQUIRE(events[0].origin == ControllerProgramEventOrigin::Authored);
    REQUIRE(events[0].point_id == ItemId{23});
}

TEST_CASE("A right-trimmed lane drops the points its window never reaches") {
    // The placement admits the child's first half, so a point past that edge is
    // never reached. Emitting it would play a controller value the trim
    // deliberately excluded, which is the mirror of the chase loss.
    auto lane = controller_lane();
    lane.points = {{{21}, {0}, 0x11}, {{22}, {240}, 0x22}, {{23}, {700}, 0x33}};
    const auto program = compile(shared(trimmed_nested_lane_project(lane)));
    const auto events = program->find_track({3})->arrangement_controller_events();
    REQUIRE(events.size() == 2);
    REQUIRE(events[0].value == 0x11);
    REQUIRE(events[1].value == 0x22);
}

TEST_CASE("Lane address well-formedness is enforced where it is owned") {
    // The compiler never sees a malformed or duplicated address because the
    // content that carries it cannot be built. Asserting it here rather than at
    // compile keeps one owner for the invariant instead of two that can drift.
    auto wide = controller_lane();
    wide.address.group = 200; // wider than the wire gives it
    REQUIRE_FALSE(MidiContent::create({NoteEvent{{13}, {120}, {240}, 40'000, 64, 0}}, {}, 0,
                                      {wide}));
    auto second = controller_lane();
    second.id = {30};
    second.points = {{{31}, {0}, 7}};
    REQUIRE_FALSE(MidiContent::create({NoteEvent{{13}, {120}, {240}, 40'000, 64, 0}}, {}, 0,
                                      {controller_lane(), second}));
}

TEST_CASE("Trimming a nested clip shortens its fades and keeps their shape") {
    auto child_clip = take(Clip::create({12}, {0}, {960}, note_content(13),
                                        {.gain_linear = 1.0f,
                                         .fade_in_duration = 480,
                                         .fade_out_duration = 240,
                                         .fade_shape = ClipFadeShape::EqualPower}));
    auto child = take(Sequence::create({10}, "child", TickDuration{960}, {track(11, {child_clip})}));
    // Plays [120, 840) of a 960-tick child, so the flattened clip is trimmed by
    // 120 ticks on each side.
    auto root =
        take(Sequence::create({2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 0, 720, 120)})}));
    auto project =
        take(Project::create(ProjectInput{{1}, "trimmed fade", 100, {2}, {}, {root, child}}));
    const auto tempo = map_120();
    SequenceContentLowerer lowerer(project, *tempo, 100, 100);
    std::vector<LoweredClip> lowered;
    const auto begun = lowerer.begin_track(*project.find_sequence({2})->find_track({3}), lowered);
    REQUIRE_FALSE(begun.error);
    for (;;) {
        const auto step = lowerer.step();
        REQUIRE_FALSE(step.error);
        if (step.complete)
            break;
    }
    // The reference placement itself, then the flattened child it expands to.
    REQUIRE(lowered.size() == 2);
    REQUIRE(lowered[0].clip.id() == ItemId{4});
    const auto playback = lowered[1].clip.playback_properties();
    REQUIRE(playback.fade_in_duration == 360);
    REQUIRE(playback.fade_out_duration == 120);
    // The shape is not a duration and a trim must not reinterpret it: a clip
    // trimmed to nothing but a fade still fades the way it was authored to.
    REQUIRE(playback.fade_shape == ClipFadeShape::EqualPower);
}


// The refusal codes are the diagnostic. A device chain and an automation lane
// are unrelated constructs that need unrelated things to become playable, so a
// document carrying one must not be told the same thing as a document carrying
// the other. Asserting the two codes differ is the assertion that survives:
// a later collapse back to one umbrella code fails here even if both
// individual expectations were updated to match it.
TEST_CASE("Nested child processing names the construct that blocks flattening") {
    const auto refusal = [](NestedChildProcessing processing) {
        PlaybackProgramStore store;
        InlineExecutor executor;
        PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
        ProgramCompileRequest request;
        request.project = shared(nested_child_processing_project(processing));
        request.sequence_id = {2};
        request.tempo_map = map_120();
        request.sample_rate = request.tempo_map->sample_rate();
        request.document_revision = 1;
        request.dirty.all = true;
        REQUIRE(compiler.submit(std::move(request)));
        REQUIRE(compiler.status().has_error);
        REQUIRE_FALSE(store.has_value());
        return compiler.status().last_error;
    };

    const auto device = refusal({.device_chain = true, .gain_automation = false});
    REQUIRE(device.code == CompileErrorCode::NestedDeviceChainUnsupported);
    // The child track, not the clip: the chain is the track's, and an author
    // fixing this moves or removes processing on that track.
    REQUIRE(device.item == ItemId{11});

    const auto automation = refusal({.device_chain = false, .gain_automation = true});
    REQUIRE(automation.code == CompileErrorCode::NestedAutomationGainEventLeafUnsupported);
    // The leaf, not the child track: which leaf the curve reached is what chose
    // this code over the media one, so that is the item an author looks at.
    REQUIRE(automation.item == ItemId{12});

    REQUIRE(device.code != automation.code);

    // A document carrying both is still refused, and reports one of the two
    // rather than a third code standing for the pair.
    const auto both = refusal({.device_chain = true, .gain_automation = true});
    REQUIRE((both.code == CompileErrorCode::NestedDeviceChainUnsupported ||
             both.code == CompileErrorCode::NestedAutomationGainEventLeafUnsupported));

    // Neither construct present compiles, so the refusals above are caused by
    // the construct under test and not by the shape of the fixture. The child's
    // single note arrives as its on/off pair at the position the nesting gives
    // it: the reference starts at tick 480 and the note sits 120 ticks into the
    // child clip, for 240 ticks.
    auto clean = compile(shared(nested_child_processing_project({})));
    const auto events = clean->find_track({3})->arrangement_note_events();
    REQUIRE(events.size() == 2);
    REQUIRE(events[0].tick == TickPosition{600});
    REQUIRE(events[1].tick == TickPosition{840});
}

TEST_CASE("Automated child pan and child gain are refused by separate codes") {
    const auto refusal = [](NestedChildProcessing processing) {
        auto store = PlaybackProgramStore{};
        InlineExecutor executor;
        PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
        ProgramCompileRequest request;
        request.project = shared(nested_child_processing_project(processing));
        request.sequence_id = {2};
        request.tempo_map = map_120();
        request.sample_rate = request.tempo_map->sample_rate();
        request.document_revision = 1;
        request.dirty.all = true;
        request.max_expanded_note_events = 1'000'000;
        REQUIRE(compiler.submit(std::move(request)));
        REQUIRE(compiler.status().has_error);
        return compiler.status().last_error;
    };

    // Pan is decided on entry to the child track, before any leaf is read: no
    // leaf carries a stereo placement at any level, so no leaf kind could
    // change the answer. The child track is the item because the lane is its.
    const auto pan = refusal({.pan_automation = true});
    REQUIRE(pan.code == CompileErrorCode::NestedAutomationPanUnsupported);
    REQUIRE(pan.item == ItemId{11});

    // The same authored gain curve splits by the leaf it reaches. A note leaf
    // compiles to events no renderer scales by clip gain, so it would need a
    // renderer change before an envelope meant anything; an empty leaf already
    // consumes clip gain, and needs only that the scalar field become a curve.
    const auto event_leaf = refusal({.gain_automation = true});
    const auto gain_consuming = refusal({.gain_automation = true, .gain_consuming_leaf = true});
    REQUIRE(event_leaf.code == CompileErrorCode::NestedAutomationGainEventLeafUnsupported);
    REQUIRE(gain_consuming.code == CompileErrorCode::NestedAutomationGainMediaUnsupported);
    REQUIRE(event_leaf.code != gain_consuming.code);
    REQUIRE(pan.code != event_leaf.code);
    REQUIRE(pan.code != gain_consuming.code);

    // Pan outranks gain when a track carries both, and it is reported without
    // descending: a document with both lanes still names one construct.
    const auto both = refusal({.gain_automation = true, .pan_automation = true});
    REQUIRE(both.code == CompileErrorCode::NestedAutomationPanUnsupported);
}

TEST_CASE("A child track with no automation lane lowers both leaf kinds") {
    // The control for the refusals above. Each leaf kind compiles when no curve
    // is authored over it, so the codes are caused by the lane and not by the
    // leaf the fixture happens to carry.
    auto notes = compile(shared(nested_child_processing_project({})));
    const auto events = notes->find_track({3})->arrangement_note_events();
    REQUIRE(events.size() == 2);

    auto empty = compile(shared(nested_child_processing_project({.gain_consuming_leaf = true})));
    REQUIRE(empty->find_track({3})->arrangement_note_events().empty());
}

// A leaf whose position is defined in samples cannot be placed on the musical
// timeline the nesting reaches it through. Distinct from the anchor guard on
// the SequenceRef placement itself, which Clip::create_absolute makes
// unreachable; this one a document can genuinely author.
TEST_CASE("Nested absolute leaf is refused by its own code") {
    const auto hash = *ContentHash::from_hex(std::string(64, 'c'));
    constexpr std::uint64_t kFrames = 24'000;
    auto absolute_leaf = take(Clip::create_absolute({12}, {0}, kFrames, {48'000, 1},
                                                    MediaRef{{50}, {0}, kFrames}));
    REQUIRE(absolute_leaf.time_anchor() == ClipTimeAnchor::Absolute);
    auto child = take(Sequence::create({10}, "child", TickDuration{kTicksPerQuarter},
                                       {track(11, {absolute_leaf})}));
    auto root = take(Sequence::create(
        {2}, "root", std::nullopt, {track(3, {nested_clip(4, 10, 0, kTicksPerQuarter)})}));
    auto project = take(Project::create(
        ProjectInput{{1}, "nested absolute leaf", 100, {2},
                     {{50, "source", kFrames, {48'000, 1}, hash}}, {root, child}}));

    PlaybackProgramStore store;
    InlineExecutor executor;
    PlaybackProgramCompiler compiler(store, executor, std::chrono::microseconds(0));
    ProgramCompileRequest request;
    request.project = shared(std::move(project));
    request.sequence_id = {2};
    request.tempo_map = map_120();
    request.sample_rate = request.tempo_map->sample_rate();
    request.document_revision = 1;
    request.dirty.all = true;
    REQUIRE(compiler.submit(std::move(request)));
    REQUIRE(compiler.status().has_error);
    REQUIRE(compiler.status().last_error.code ==
            CompileErrorCode::NestedAbsoluteChildUnsupported);
    REQUIRE(compiler.status().last_error.item == ItemId{12});
    REQUIRE_FALSE(store.has_value());
}

TEST_CASE("Host-mapped nested stretched media reads the artifact window live") {
    // The live lane reads the artifact directly rather than through the offline
    // program's sampler, so it has its own chance to start at frame zero. The
    // envelope on the source is what makes that visible: the window this leaf
    // reads is half a quarter note into a rising envelope, and the artifact's
    // own first frames are effectively silent.
    const auto assets = stretch_assets();
    auto project = stretched_nesting(kTicksPerQuarter / 4, kTicksPerQuarter / 2);
    CompiledFixture fixture(project, map_120(), assets);
    auto program = fixture.store.read();
    REQUIRE(program);
    const auto& compiled = only_audio_clip(*program);
    REQUIRE(compiled.source_start == 6'000);
    const auto& artifact = compiled.offline_stretch_artifact->audio->channels[0];

    constexpr std::uint32_t kBlock = 128;
    auto host_mapped = [&](std::int64_t sample_start) {
        auto state = snapshot(*program, kBlock, sample_start);
        auto& range = state.ranges[0];
        range.timeline_tick_start = program->tempo_map().samples_to_ticks({sample_start});
        range.timeline_tick_end = program->tempo_map().samples_to_ticks(
            {sample_start + static_cast<std::int64_t>(kBlock)});
        range.host_beat_mapping = true;
        range.has_precise_host_ticks = true;
        range.host_tick_start = static_cast<double>(range.timeline_tick_start.value);
        range.host_tick_end = static_cast<double>(range.timeline_tick_end.value);
        return state;
    };

    ArrangementAudioTrackRenderer live_renderer({3});
    PlaybackProgramBlock block(program.get());
    RealtimeStretchProgramRuntime runtime;
    REQUIRE(runtime.prepare(*program, 48'000.0, kBlock, 1, program->audio_limits()));
    // The producer's output lags its input by the declared latency. Blocks are
    // whole, so the first one carrying steady-state audio is the one after the
    // block that straddles that boundary.
    const auto latency_blocks = runtime.latency_samples() / kBlock;
    const auto settled_block = latency_blocks + 4;

    float rendered_peak = 0.0f;
    for (std::uint64_t index = 0; index <= settled_block; ++index) {
        Output out(1, kBlock);
        out.view().clear();
        const auto start =
            compiled.timeline_start + static_cast<std::int64_t>(index * kBlock);
        const auto status =
            live_renderer.process(block, host_mapped(start), out.view(), {}, &runtime);
        if (index != settled_block) {
            // The producer fills behind the consumer for one latency, so the
            // pre-roll legitimately reports a gap. Nothing else is legitimate.
            REQUIRE((status == AudioRenderStatus::Rendered ||
                     status == AudioRenderStatus::RealtimeStretchGap));
            continue;
        }
        REQUIRE(status == AudioRenderStatus::Rendered);
        for (const auto sample : out.storage[0])
            rendered_peak = std::max(rendered_peak, std::abs(sample));
    }

    // The artifact frames this block's audio came from, and the frames it would
    // have come from reading the artifact from its own start instead.
    const auto elapsed = static_cast<std::size_t>((settled_block - latency_blocks) * kBlock);
    auto peak_over = [&](std::size_t first) {
        float peak = 0.0f;
        for (std::size_t frame = 0; frame < kBlock; ++frame)
            peak = std::max(peak, std::abs(artifact[first + frame]));
        return peak;
    };
    const auto window_peak = peak_over(compiled.source_start + elapsed);
    const auto origin_peak = peak_over(elapsed);

    // Negative control first, because the comparison below is only meaningful
    // if the two candidate read positions are distinguishable at all. This is
    // the same measurement with the defect present: it is what the peak would
    // read if the lane started at the artifact's own first frame. The reading
    // collapses by more than an order of magnitude — measured about fifty
    // times — which is what makes the band below able to reject it.
    REQUIRE(origin_peak < window_peak / 10.0f);
    REQUIRE(window_peak > 0.3f);
    // The live render tracks the window it names. The band is 10%, against a
    // measured agreement near 2% and a frame-zero read that the control above
    // shows would miss by more than 99% — so the gate sits an order of
    // magnitude clear of the defect it is aimed at and five times clear of the
    // producer's own settling.
    REQUIRE(rendered_peak > window_peak * 0.9f);
    REQUIRE(rendered_peak < window_peak * 1.1f);
}

namespace {

// Where the sealed artifact sits in absolute samples. It matches the window
// every render below reads, so a freeze that fails to reach the output shows up
// as silence rather than as a buffer nobody looked at.
constexpr std::int64_t kFreezePlacementSamples = 24'000;

// One knob per transformation the lowerer's transparency predicate answers for.
// Each is authored alone, so a case differs from the permitting base by exactly
// the transformation it names — which is what makes "remove it and the same
// document compiles" evidence about that transformation rather than about the
// fixture.
struct FreezeNesting {
    // Off only for the control that proves the child's arrangement is real:
    // an unfrozen twin must produce the note events the freeze suppresses.
    bool frozen = true;
    std::int64_t placement_start = 0;
    std::int64_t placement_duration = kTicksPerQuarter;
    std::int64_t source_start = 0;
    ClipPlaybackProperties placement{};
    TimeConform placement_conform = TimeConform::None;
    TrackMixer mixer{};
    bool device_chain = false;
    // Authors a gain lane. The gain refusal is deferred to the leaf, so this
    // knob cannot name its own construct under a freeze -- see pan_automation.
    bool automation_lane = false;
    // Authors a pan lane. Pan needs no leaf to decide it, so it is refused on
    // entry and does name its construct.
    bool pan_automation = false;
    bool modulator = false;
    bool macro = false;
    bool modulation_route = false;
    bool tuning = false;
    bool groove = false;
    bool dynamics = false;
    bool chord_scale = false;
    // The artifact's own rate. The document requires it to equal the asset's,
    // so the two move together and the only reachable mismatch is against the
    // timeline — which is exactly the one that breaks bit identity.
    timebase::RationalRate freeze_rate{48'000, 1};
};

// A child track that is frozen AND still holds the arrangement the freeze
// replaced, nested under one placement. The arrangement is deliberately real:
// if the walk ever descends into it instead of honouring the freeze, the note
// clip is the material that would wrongly sound.
Project nested_freeze_project(FreezeNesting nesting, std::size_t frame_count) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    TrackInput child_input;
    child_input.id = {11};
    child_input.name = "frozen";
    child_input.clips.push_back(
        take(Clip::create({12}, {0}, {kTicksPerQuarter}, note_content(13))));
    if (nesting.frozen)
        child_input.freeze = TrackFreeze{MediaRef{{50}, {0}, frame_count},
                                         {kFreezePlacementSamples}, nesting.freeze_rate, hash};
    child_input.mixer = nesting.mixer;
    if (nesting.device_chain)
        child_input.device_chain.push_back(DevicePlacement{{14}});
    if (nesting.automation_lane) {
        auto curve = take(AutomationCurve::create(
            {AutomationPoint{{16}, {0}, 1.0f, AutomationInterpolation::Continuous, 0.0f},
             AutomationPoint{{17}, {kTicksPerQuarter}, 0.5f, AutomationInterpolation::Continuous,
                             0.0f}}));
        child_input.automation_lanes.push_back(take(AutomationLane::create(
            {15}, TrackMixerTarget{TrackMixerParameter::Gain}, std::move(curve))));
    }
    if (nesting.pan_automation) {
        auto curve = take(AutomationCurve::create(
            {AutomationPoint{{18}, {0}, 1.0f, AutomationInterpolation::Continuous, 0.0f},
             AutomationPoint{{19}, {kTicksPerQuarter}, 0.5f, AutomationInterpolation::Continuous,
                             0.0f}}));
        child_input.automation_lanes.push_back(take(AutomationLane::create(
            {20}, TrackMixerTarget{TrackMixerParameter::Pan}, std::move(curve))));
    }
    if (nesting.modulator || nesting.modulation_route)
        child_input.modulators.push_back(Modulator{{30}, ModulatorKind::Lfo, "lfo"});
    if (nesting.macro)
        child_input.macros.push_back(MacroControl{{31}, "macro", 0.5f});
    if (nesting.modulation_route)
        child_input.modulation_routes.push_back(
            ModulationRoute{{32},
                            ModulationSourceRef{{30}, ModulationSourceKind::Modulator},
                            TrackMixerTarget{TrackMixerParameter::Gain},
                            0.5f,
                            true});
    if (nesting.tuning)
        child_input.tuning = TuningReference{};

    SequenceInput child_input_sequence;
    child_input_sequence.id = {10};
    child_input_sequence.name = "child";
    child_input_sequence.musical_duration = TickDuration{kTicksPerQuarter};
    child_input_sequence.tracks = {take(Track::create(std::move(child_input)))};
    if (nesting.groove)
        child_input_sequence.groove = one_step_groove(20, kGrooveUnitScale);
    if (nesting.dynamics)
        child_input_sequence.dynamics_lane = take(DynamicsLane::create({DynamicsEvent{{0}, 0.5f}}));
    if (nesting.chord_scale)
        child_input_sequence.chord_scale_lane = take(ChordScaleLane::create(
            {ChordScaleEvent{{0}, ChordQuality::Minor7, 9, ScaleMode::Dorian, 9}}));
    auto child = take(Sequence::create(std::move(child_input_sequence)));

    auto placement = take(Clip::create({4}, {nesting.placement_start},
                                       {nesting.placement_duration},
                                       SequenceRef{{10}, {nesting.source_start}},
                                       nesting.placement, nesting.placement_conform));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {placement})}));
    ProjectInput input;
    input.id = {1};
    input.name = "nested freeze";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = {{50, "ramp", frame_count, nesting.freeze_rate, hash}};
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

// The same frozen track sitting directly on the root, at the same root ticks
// and the same absolute samples. This is what a transparent nesting has to
// sound exactly like — and it reaches the renderer by the entirely different
// begin_track/step_track_freeze path, which is why bit identity is a claim
// worth making rather than a tautology.
Project unnested_freeze_project(std::size_t frame_count) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    TrackInput root_track;
    root_track.id = {3};
    root_track.name = "frozen";
    root_track.clips.push_back(
        take(Clip::create({12}, {0}, {kTicksPerQuarter}, note_content(13))));
    root_track.freeze = TrackFreeze{
        MediaRef{{50}, {0}, frame_count}, {kFreezePlacementSamples}, {48'000, 1}, hash};
    auto root = take(Sequence::create({2}, "root", std::nullopt,
                                      {take(Track::create(std::move(root_track)))}));
    ProjectInput input;
    input.id = {1};
    input.name = "unnested freeze";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = {{50, "ramp", frame_count, {48'000, 1}, hash}};
    input.sequences = {root};
    return take(Project::create(std::move(input)));
}

std::vector<float> render_freeze(const Project& project,
                                 const std::shared_ptr<const DecodedAudioAssetPool>& assets) {
    CompiledFixture compiled(shared(project), map_120(), assets);
    auto program = compiled.store.read();
    REQUIRE(program);
    Output output(1, kPlacementFrames);
    REQUIRE(ArrangementAudioRenderer::process(
                *program, snapshot(*program, kPlacementFrames, kFreezePlacementSamples),
                output.view()) == AudioRenderStatus::Rendered);
    return output.storage[0];
}

} // namespace

TEST_CASE("A transparently nested freeze renders exactly like the same freeze unnested") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});

    const auto nested = render_freeze(nested_freeze_project({}, ramp.size()), assets);
    const auto unnested = render_freeze(unnested_freeze_project(ramp.size()), assets);

    // Bit identity, not tolerance: a sealed artifact that survives nesting has
    // no room for a "close enough", and there is no detection floor to state
    // because the comparison is of exact float bit patterns.
    REQUIRE(nested == unnested);
    // Without this the equality above would pass on two silent buffers, which
    // is exactly what a freeze that never reached the output would produce.
    REQUIRE(nested.front() != 0.0f);
    REQUIRE(nested.back() != 0.0f);
}

TEST_CASE("A transparently nested freeze substitutes the arrangement it replaced") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});
    CompiledFixture compiled(shared(nested_freeze_project({}, ramp.size())), map_120(), assets);
    auto program = compiled.store.read();
    REQUIRE(program);

    // One audio clip, from the freeze. The child's note clip is the material
    // the author replaced, so a walk that descended into the arrangement would
    // show up here as note events rather than as none.
    const auto* audio = program->find_track({3})->audio_program();
    REQUIRE(audio != nullptr);
    REQUIRE(audio->clips().size() == 1);
    REQUIRE(program->find_track({3})->arrangement_note_events().empty());

    // The control. Emptiness above means the freeze substituted the
    // arrangement only if the arrangement would otherwise have sounded, so the
    // same document without the freeze has to produce the note events this one
    // does not. Without this, a child whose clip compiled to nothing at all
    // would read as a successful substitution.
    CompiledFixture unfrozen(shared(nested_freeze_project({.frozen = false}, ramp.size())),
                             map_120(), assets);
    auto unfrozen_program = unfrozen.store.read();
    REQUIRE(unfrozen_program);
    REQUIRE_FALSE(unfrozen_program->find_track({3})->arrangement_note_events().empty());
    REQUIRE(unfrozen_program->find_track({3})->audio_program() == nullptr);
}

TEST_CASE("Each transformation a nesting can impose refuses the freeze it would re-time") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});

    // The base permits. Every case below is this document plus exactly one
    // transformation, so a refusal is attributable to that transformation and
    // not to the fixture being unable to compile at all.
    {
        CompiledFixture permitted(shared(nested_freeze_project({}, ramp.size())), map_120(),
                                  assets);
        REQUIRE(permitted.store.read());
    }

    const auto refuses = [&](const char* named, FreezeNesting nesting) {
        INFO(named);
        const auto error = compile_error_with_assets(nested_freeze_project(nesting, ramp.size()),
                                                     assets);
        REQUIRE(error.code == CompileErrorCode::NestedFrozenTrackUnsupported);
        REQUIRE(error.item == ItemId{11});
    };

    // Placement geometry. Each moves or cuts child ticks; the artifact carries
    // no tick position and cannot follow either.
    refuses(".placement_start = 480", {.placement_start = 480});
    refuses(".placement_start = 240, .source_start = 240", {.placement_start = 240, .source_start = 240});
    refuses(".placement_duration = kTicksPerQuarter / 2", {.placement_duration = kTicksPerQuarter / 2});
    refuses(".placement = {.gain_linear = 0.5f}", {.placement = {.gain_linear = 0.5f}});
    refuses(".placement = fade_properties(240, 0)", {.placement = fade_properties(240, 0)});

    // Child-track state. The fader and pan change level; the three modulation
    // entries are read by neither this walk nor begin_track, so without the
    // predicate a modulated fader under a sealed artifact would be permitted
    // with nothing reporting the loss.
    refuses(".mixer = TrackMixer{0.5f, 0.0f}", {.mixer = TrackMixer{0.5f, 0.0f}});
    refuses(".mixer = TrackMixer{1.0f, 0.5f}", {.mixer = TrackMixer{1.0f, 0.5f}});
    refuses(".modulator = true", {.modulator = true});
    refuses(".macro = true", {.macro = true});
    refuses(".tuning = true", {.tuning = true});
    // A route needs a source object to be a valid document, so this case
    // carries the modulator above as well and is evidence about the pair
    // rather than about the route alone. It is asserted anyway: a document
    // that routes modulation into the child's fader must not compile as a
    // transparent nesting, whichever of the two is the entry that catches it.
    refuses(".modulator = true, .modulation_route = true", {.modulator = true, .modulation_route = true});

    // Owning-sequence lanes.
    refuses(".groove = true", {.groove = true});
    refuses(".dynamics = true", {.dynamics = true});
    refuses(".chord_scale = true", {.chord_scale = true});

    // The reason bit identity holds at all: the unnested freeze path takes the
    // artifact's projected timeline span as its renderable length, the lowered
    // leaf's generic path takes the source length scaled and rounded up, and
    // those agree only when no rate conversion happens.
    // It needs its own decoded
    // pool because the document ties the artifact's rate to its asset's.
    const timebase::RationalRate off_rate{44'100, 1};
    const auto off_rate_assets = pool({{{50}, audio_data({ramp}, 44'100)}});
    const auto rate_error = compile_error_with_assets(
        nested_freeze_project({.freeze_rate = off_rate}, ramp.size()), off_rate_assets);
    REQUIRE(rate_error.code == CompileErrorCode::NestedFrozenTrackUnsupported);
    REQUIRE(rate_error.item == ItemId{11});
}

TEST_CASE("A placement can never carry a conform so the predicate entry is a backstop") {
    // The predicate answers for PlacementConform because nothing else in the
    // walk reads a placement's conform. It is unreachable through a valid
    // document, and this is the proof rather than an assumption: the model
    // rejects the clip outright, so no refusal test can exercise the entry and
    // none should pretend to.
    REQUIRE_FALSE(Clip::create({4}, {0}, {kTicksPerQuarter}, SequenceRef{{10}, {0}}, {},
                               TimeConform::Stretch));
    // The control. The same clip without the conform is a document the model
    // accepts, so the rejection above is about the conform and not the clip.
    REQUIRE(Clip::create({4}, {0}, {kTicksPerQuarter}, SequenceRef{{10}, {0}}));
}

TEST_CASE("A nested freeze under a device chain or automation lane keeps naming that construct") {
    // The predicate answers for each of these, and where a construct has a code
    // that is decidable on entry that code is raised first. Asserting the codes
    // here is what keeps a later reordering from silently degrading a specific
    // diagnostic into the generic freeze refusal -- and, for the one refusal
    // that is decided at the leaf instead, from claiming a specificity the walk
    // cannot actually deliver under a freeze.
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});
    REQUIRE(compile_error_with_assets(nested_freeze_project({.device_chain = true}, ramp.size()),
                                      assets)
                .code == CompileErrorCode::NestedDeviceChainUnsupported);
    // Pan is decided on entry to the child track, so it still names its own
    // construct ahead of the freeze.
    REQUIRE(compile_error_with_assets(nested_freeze_project({.pan_automation = true}, ramp.size()),
                                      assets)
                .code == CompileErrorCode::NestedAutomationPanUnsupported);
    // An automated *gain* is the one automation that cannot name itself here,
    // and that is a property of the refusal rather than a lost diagnostic: the
    // gain codes are chosen by the leaf's kind, so naming one means reaching a
    // leaf, and a freeze refuses before any leaf is reached. The freeze code is
    // therefore the honest answer, and pinning it keeps a later change from
    // quietly reordering the two.
    REQUIRE(compile_error_with_assets(nested_freeze_project({.automation_lane = true}, ramp.size()),
                                      assets)
                .code == CompileErrorCode::NestedFrozenTrackUnsupported);
}

namespace {

// The same frozen track two levels down, so the walk passes through an
// intermediate track on the way to it. `intermediate_modulator` is authored on
// that middle track and on nothing else.
Project doubly_nested_freeze_project(bool intermediate_modulator, std::size_t frame_count) {
    const auto hash = *ContentHash::from_hex(std::string(64, 'a'));
    TrackInput leaf_input;
    leaf_input.id = {11};
    leaf_input.name = "frozen";
    leaf_input.clips.push_back(take(Clip::create({12}, {0}, {kTicksPerQuarter}, note_content(13))));
    leaf_input.freeze = TrackFreeze{
        MediaRef{{50}, {0}, frame_count}, {kFreezePlacementSamples}, {48'000, 1}, hash};
    auto child = take(Sequence::create({10}, "child", TickDuration{kTicksPerQuarter},
                                       {take(Track::create(std::move(leaf_input)))}));

    TrackInput middle_input;
    middle_input.id = {21};
    middle_input.name = "middle";
    middle_input.clips.push_back(
        take(Clip::create({22}, {0}, {kTicksPerQuarter}, SequenceRef{{10}, {0}})));
    if (intermediate_modulator)
        middle_input.modulators.push_back(Modulator{{30}, ModulatorKind::Lfo, "lfo"});
    auto middle = take(Sequence::create({20}, "middle", TickDuration{kTicksPerQuarter},
                                        {take(Track::create(std::move(middle_input)))}));

    auto placement =
        take(Clip::create({4}, {0}, {kTicksPerQuarter}, SequenceRef{{20}, {0}}));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {placement})}));
    ProjectInput input;
    input.id = {1};
    input.name = "doubly nested freeze";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = {{50, "ramp", frame_count, {48'000, 1}, hash}};
    input.sequences = {root, middle, child};
    return take(Project::create(std::move(input)));
}

} // namespace

TEST_CASE("A transformation on an intermediate track refuses the freeze beneath it") {
    const auto ramp = unit_ramp();
    const auto assets = pool({{{50}, audio_data({ramp})}});

    // Two levels of transparent nesting still render as the unnested freeze,
    // so depth by itself is not a transformation.
    REQUIRE(render_freeze(doubly_nested_freeze_project(false, ramp.size()), assets) ==
            render_freeze(unnested_freeze_project(ramp.size()), assets));

    // The modulator sits on the middle track, which the walk passes through
    // rather than lands on. A predicate that only asked about the track holding
    // the freeze would permit this — and a modulated fader two levels up
    // changes the artifact's level exactly as much as one directly above it.
    const auto error = compile_error_with_assets(
        doubly_nested_freeze_project(true, ramp.size()), assets);
    REQUIRE(error.code == CompileErrorCode::NestedFrozenTrackUnsupported);
    REQUIRE(error.item == ItemId{11});
}

namespace {

// Where the comp's sealed windows sit in absolute samples. It matches the
// window every render below reads, so a segment that fails to reach the output
// shows up as silence rather than as a buffer nobody looked at.
constexpr std::int64_t kTakeCompPlacementSamples = 24'000;
// A third of that window, so the three-segment comp tiles it exactly and every
// rendered frame belongs to a segment somebody named.
constexpr std::size_t kTakeCompSegmentFrames = 8'000;

// A source no ramp can be mistaken for: every frame is negative. A render that
// resolves a segment to the wrong take says so by its sign, rather than by a
// magnitude somebody has to compare against a reference nobody wrote down.
std::vector<float> falling_ramp() {
    std::vector<float> ramp(24'000);
    for (std::size_t frame = 0; frame < ramp.size(); ++frame)
        ramp[frame] = -static_cast<float>(frame + 1) / static_cast<float>(ramp.size());
    return ramp;
}

// One knob per transformation the lowerer's transparency predicate answers for,
// authored exactly as the freeze cases above are. Each case below is the
// permitting base plus one knob, so a refusal is evidence about that
// transformation rather than about a fixture that cannot compile at all.
struct TakeCompNesting {
    // Off only for the control that proves the child's arrangement is real: an
    // uncomped twin must produce the note events the comp suppresses.
    bool comped = true;
    std::int64_t placement_start = 0;
    std::int64_t placement_duration = kTicksPerQuarter;
    std::int64_t source_start = 0;
    ClipPlaybackProperties placement{};
    TimeConform placement_conform = TimeConform::None;
    TrackMixer mixer{};
    bool device_chain = false;
    // Authors a gain lane. The gain codes are chosen by the leaf's kind, so
    // naming one means reaching a leaf, and a sealed comp refuses before any
    // leaf is reached -- see pan_automation for the one that does name itself.
    bool automation_lane = false;
    // Authors a pan lane. Pan needs no leaf to decide it, so it is refused on
    // entry and does name its construct.
    bool pan_automation = false;
    bool modulator = false;
    bool macro = false;
    bool modulation_route = false;
    bool tuning = false;
    bool groove = false;
    bool dynamics = false;
    bool chord_scale = false;
    // The takes' own rate. canonical_comp refuses a comp whose segment rate is
    // not its take's, so segment and take move together and the only reachable
    // mismatch is against the timeline — which is the one that breaks bit
    // identity.
    timebase::RationalRate take_rate{48'000, 1};
};

// The comp both documents carry: three adjacent windows tiling the render,
// drawn from two takes, with take 41 appearing twice at two different offsets
// into itself. A single-segment comp would be indistinguishable from a freeze;
// this one cannot lower correctly unless every segment resolves its own take
// and its own offset into that take's media.
std::vector<TakeCompSegment> take_comp_segments(timebase::RationalRate rate) {
    const auto window = [&](std::size_t index) {
        return AbsoluteTimeRange{{kTakeCompPlacementSamples +
                                  static_cast<std::int64_t>(index * kTakeCompSegmentFrames)},
                                 kTakeCompSegmentFrames, rate};
    };
    return {TakeCompSegment{{41}, window(0)}, TakeCompSegment{{42}, window(1)},
            TakeCompSegment{{41}, window(2)}};
}

std::vector<Take> take_comp_takes(timebase::RationalRate rate, std::uint64_t frame_count) {
    return {take(Take::create({41}, MediaRef{{50}, {0}, frame_count},
                              {kTakeCompPlacementSamples}, rate)),
            take(Take::create({42}, MediaRef{{51}, {0}, frame_count},
                              {kTakeCompPlacementSamples}, rate))};
}

TakeLane take_comp_lane(timebase::RationalRate rate, std::uint64_t frame_count) {
    return take(TakeLane::create({40}, "comp", take_comp_takes(rate, frame_count),
                                 take_comp_segments(rate)));
}

std::vector<MediaAsset> take_comp_assets(timebase::RationalRate rate, std::uint64_t frame_count) {
    const auto rising_hash = *ContentHash::from_hex(std::string(64, 'a'));
    const auto falling_hash = *ContentHash::from_hex(std::string(64, 'c'));
    return {MediaAsset{.id = {50},
                       .name = "rising",
                       .frame_count = frame_count,
                       .sample_rate = rate,
                       .content_hash = rising_hash},
            MediaAsset{.id = {51},
                       .name = "falling",
                       .frame_count = frame_count,
                       .sample_rate = rate,
                       .content_hash = falling_hash}};
}

// A child track carrying a selected comp AND still holding the arrangement the
// comp replaced, nested under one placement. The arrangement is deliberately
// real: if the walk ever descends into it instead of honouring the selection,
// the note clip is the material that would wrongly sound.
Project nested_take_comp_project(TakeCompNesting nesting, std::uint64_t frame_count) {
    TrackInput child_input;
    child_input.id = {11};
    child_input.name = "comped";
    child_input.clips.push_back(take(Clip::create({12}, {0}, {kTicksPerQuarter}, note_content(13))));
    if (nesting.comped) {
        child_input.take_lanes.push_back(take_comp_lane(nesting.take_rate, frame_count));
        child_input.active_take_lane_id = {40};
    }
    child_input.mixer = nesting.mixer;
    if (nesting.device_chain)
        child_input.device_chain.push_back(DevicePlacement{{14}});
    if (nesting.automation_lane) {
        auto curve = take(AutomationCurve::create(
            {AutomationPoint{{16}, {0}, 1.0f, AutomationInterpolation::Continuous, 0.0f},
             AutomationPoint{{17}, {kTicksPerQuarter}, 0.5f, AutomationInterpolation::Continuous,
                             0.0f}}));
        child_input.automation_lanes.push_back(take(AutomationLane::create(
            {15}, TrackMixerTarget{TrackMixerParameter::Gain}, std::move(curve))));
    }
    if (nesting.pan_automation) {
        auto curve = take(AutomationCurve::create(
            {AutomationPoint{{18}, {0}, 1.0f, AutomationInterpolation::Continuous, 0.0f},
             AutomationPoint{{19}, {kTicksPerQuarter}, 0.5f, AutomationInterpolation::Continuous,
                             0.0f}}));
        child_input.automation_lanes.push_back(take(AutomationLane::create(
            {20}, TrackMixerTarget{TrackMixerParameter::Pan}, std::move(curve))));
    }
    if (nesting.modulator || nesting.modulation_route)
        child_input.modulators.push_back(Modulator{{30}, ModulatorKind::Lfo, "lfo"});
    if (nesting.macro)
        child_input.macros.push_back(MacroControl{{31}, "macro", 0.5f});
    if (nesting.modulation_route)
        child_input.modulation_routes.push_back(
            ModulationRoute{{32},
                            ModulationSourceRef{{30}, ModulationSourceKind::Modulator},
                            TrackMixerTarget{TrackMixerParameter::Gain},
                            0.5f,
                            true});
    if (nesting.tuning)
        child_input.tuning = TuningReference{};

    SequenceInput child_sequence;
    child_sequence.id = {10};
    child_sequence.name = "child";
    child_sequence.musical_duration = TickDuration{kTicksPerQuarter};
    child_sequence.tracks = {take(Track::create(std::move(child_input)))};
    if (nesting.groove)
        child_sequence.groove = one_step_groove(20, kGrooveUnitScale);
    if (nesting.dynamics)
        child_sequence.dynamics_lane = take(DynamicsLane::create({DynamicsEvent{{0}, 0.5f}}));
    if (nesting.chord_scale)
        child_sequence.chord_scale_lane = take(ChordScaleLane::create(
            {ChordScaleEvent{{0}, ChordQuality::Minor7, 9, ScaleMode::Dorian, 9}}));
    auto child = take(Sequence::create(std::move(child_sequence)));

    auto placement = take(Clip::create({4}, {nesting.placement_start},
                                       {nesting.placement_duration},
                                       SequenceRef{{10}, {nesting.source_start}},
                                       nesting.placement, nesting.placement_conform));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {placement})}));
    ProjectInput input;
    input.id = {1};
    input.name = "nested take comp";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = take_comp_assets(nesting.take_rate, frame_count);
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

// The same comped track sitting directly on the root, at the same root ticks
// and the same absolute samples. This is what a transparent nesting has to
// sound exactly like — and it reaches the renderer by the entirely different
// begin_track/step_take_comp path, one renderer program per segment, which is
// why bit identity is a claim worth making rather than a tautology.
Project unnested_take_comp_project(std::uint64_t frame_count) {
    const timebase::RationalRate rate{48'000, 1};
    TrackInput root_track;
    root_track.id = {3};
    root_track.name = "comped";
    root_track.clips.push_back(take(Clip::create({12}, {0}, {kTicksPerQuarter}, note_content(13))));
    root_track.take_lanes.push_back(take_comp_lane(rate, frame_count));
    root_track.active_take_lane_id = {40};
    auto root = take(Sequence::create({2}, "root", std::nullopt,
                                      {take(Track::create(std::move(root_track)))}));
    ProjectInput input;
    input.id = {1};
    input.name = "unnested take comp";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = take_comp_assets(rate, frame_count);
    input.sequences = {root};
    return take(Project::create(std::move(input)));
}

std::vector<float> render_take_comp(const Project& project,
                                    const std::shared_ptr<const DecodedAudioAssetPool>& assets) {
    CompiledFixture compiled(shared(project), map_120(), assets);
    auto program = compiled.store.read();
    REQUIRE(program);
    Output output(1, kPlacementFrames);
    REQUIRE(ArrangementAudioRenderer::process(
                *program, snapshot(*program, kPlacementFrames, kTakeCompPlacementSamples),
                output.view()) == AudioRenderStatus::Rendered);
    return output.storage[0];
}

std::shared_ptr<const DecodedAudioAssetPool>
take_comp_pool(const std::vector<float>& rising, const std::vector<float>& falling,
               std::uint32_t rate = 48'000) {
    return pool({{{50}, audio_data({rising}, rate)}, {{51}, audio_data({falling}, rate)}});
}

} // namespace

TEST_CASE("A transparently nested active take renders exactly like the same comp unnested") {
    const auto rising = unit_ramp();
    const auto falling = falling_ramp();
    const auto assets = take_comp_pool(rising, falling);

    const auto nested = render_take_comp(nested_take_comp_project({}, rising.size()), assets);
    const auto unnested = render_take_comp(unnested_take_comp_project(rising.size()), assets);

    // Bit identity, not tolerance: a sealed artifact that survives nesting has
    // no room for a "close enough", and there is no detection floor to state
    // because the comparison is of exact float bit patterns.
    REQUIRE(nested == unnested);

    // Without the next two the equality would pass on two silent buffers,
    // which is exactly what a comp that never reached the output produces.
    REQUIRE(nested.front() != 0.0f);
    REQUIRE(nested.back() != 0.0f);
    // And without these two it would pass on two buffers that are neither
    // silent nor plural: a lowering that resolved every segment to the first
    // take renders a perfectly respectable non-silent ramp, and only the
    // second take can put a negative sample in this buffer.
    REQUIRE(*std::min_element(nested.begin(), nested.end()) < 0.0f);
    REQUIRE(*std::max_element(nested.begin(), nested.end()) > 0.0f);

    // Each segment landed in its own window, from its own take, at its own
    // offset into that take. Sign pins the take — 41 rises through positive
    // values, 42 falls through negative ones. Magnitude pins the offset:
    // segment 2 reads take 41 two thirds of the way in, where segment 0 reads
    // the same take from its very start, so an offset this walk computed as
    // zero for both would read near zero twice.
    REQUIRE(nested[0] > 0.0f);
    REQUIRE(nested[0] < 0.05f);
    REQUIRE(nested[kTakeCompSegmentFrames] < -0.3f);
    REQUIRE(nested[2 * kTakeCompSegmentFrames] > 0.5f);
}

TEST_CASE("A transparently nested active take substitutes the arrangement it replaced") {
    const auto rising = unit_ramp();
    const auto falling = falling_ramp();
    const auto assets = take_comp_pool(rising, falling);
    CompiledFixture compiled(shared(nested_take_comp_project({}, rising.size())), map_120(),
                             assets);
    auto program = compiled.store.read();
    REQUIRE(program);

    // One audio clip per comp segment, and no note events. The child's note
    // clip is the material the author replaced, so a walk that descended into
    // the arrangement would show up here as note events rather than as none —
    // and a payload that emitted the comp as a single leaf, the way the freeze
    // does, would show up as a count of one.
    const auto* audio = program->find_track({3})->audio_program();
    REQUIRE(audio != nullptr);
    REQUIRE(audio->clips().size() == 3);
    REQUIRE(program->find_track({3})->arrangement_note_events().empty());

    // The control. Emptiness above means the comp substituted the arrangement
    // only if the arrangement would otherwise have sounded, so the same
    // document without the comp has to produce the note events this one does
    // not. Without it, a child whose clip compiled to nothing at all would read
    // as a successful substitution.
    CompiledFixture uncomped(shared(nested_take_comp_project({.comped = false}, rising.size())),
                             map_120(), assets);
    auto uncomped_program = uncomped.store.read();
    REQUIRE(uncomped_program);
    REQUIRE_FALSE(uncomped_program->find_track({3})->arrangement_note_events().empty());
    REQUIRE(uncomped_program->find_track({3})->audio_program() == nullptr);
}

TEST_CASE("Each transformation a nesting can impose refuses the active take it would re-time") {
    const auto rising = unit_ramp();
    const auto falling = falling_ramp();
    const auto assets = take_comp_pool(rising, falling);

    // The base permits. Every case below is this document plus exactly one
    // transformation, so a refusal is attributable to that transformation and
    // not to the fixture being unable to compile at all.
    {
        CompiledFixture permitted(shared(nested_take_comp_project({}, rising.size())), map_120(),
                                  assets);
        REQUIRE(permitted.store.read());
    }

    const auto refuses = [&](const char* named, TakeCompNesting nesting) {
        INFO(named);
        const auto error = compile_error_with_assets(nested_take_comp_project(nesting,
                                                                              rising.size()),
                                                     assets);
        REQUIRE(error.code == CompileErrorCode::NestedActiveTakeUnsupported);
        REQUIRE(error.item == ItemId{11});
    };

    // Placement geometry. Each moves or cuts child ticks; the comp's windows
    // carry no tick position and cannot follow either.
    refuses(".placement_start = 480", {.placement_start = 480});
    refuses(".placement_start = 240, .source_start = 240", {.placement_start = 240, .source_start = 240});
    refuses(".placement_duration = kTicksPerQuarter / 2", {.placement_duration = kTicksPerQuarter / 2});
    refuses(".placement = {.gain_linear = 0.5f}", {.placement = {.gain_linear = 0.5f}});
    refuses(".placement = fade_properties(240, 0)", {.placement = fade_properties(240, 0)});

    // Child-track state. The fader and pan change level; the three modulation
    // entries are read by neither this walk nor begin_track, so without the
    // predicate a modulated fader over a sealed comp would be permitted with
    // nothing reporting the loss.
    refuses(".mixer = TrackMixer{0.5f, 0.0f}", {.mixer = TrackMixer{0.5f, 0.0f}});
    refuses(".mixer = TrackMixer{1.0f, 0.5f}", {.mixer = TrackMixer{1.0f, 0.5f}});
    refuses(".modulator = true", {.modulator = true});
    refuses(".macro = true", {.macro = true});
    refuses(".tuning = true", {.tuning = true});
    // A route needs a source object to be a valid document, so this case
    // carries the modulator above as well and is evidence about the pair rather
    // than about the route alone. It is asserted anyway: a document that routes
    // modulation into the child's fader must not compile as a transparent
    // nesting, whichever of the two entries catches it.
    refuses(".modulator = true, .modulation_route = true", {.modulator = true, .modulation_route = true});

    // Owning-sequence lanes.
    refuses(".groove = true", {.groove = true});
    refuses(".dynamics = true", {.dynamics = true});
    refuses(".chord_scale = true", {.chord_scale = true});

    // The reason bit identity holds at all: compile_take_comp_segment_program
    // takes each window's projected timeline span as its renderable length, the
    // lowered leaf's generic path takes the source length scaled and rounded
    // up, and those agree only when no rate conversion happens. It needs its
    // own decoded pool because the document ties every take's rate to its
    // asset's.
    const timebase::RationalRate off_rate{44'100, 1};
    const auto off_rate_assets = take_comp_pool(rising, falling, 44'100);
    const auto rate_error = compile_error_with_assets(
        nested_take_comp_project({.take_rate = off_rate}, rising.size()), off_rate_assets);
    REQUIRE(rate_error.code == CompileErrorCode::NestedActiveTakeUnsupported);
    REQUIRE(rate_error.item == ItemId{11});
}

TEST_CASE("A nested active take under a device chain or automation lane keeps naming that construct") {
    // The predicate answers for each of these, and where a construct has a code
    // that is decidable on entry that code is raised first. Asserting the codes
    // here is what keeps a later reordering from silently degrading a specific
    // diagnostic into the generic active-take refusal -- and, for the one
    // refusal that is decided at the leaf instead, from claiming a specificity
    // the walk cannot actually deliver under a comp.
    const auto rising = unit_ramp();
    const auto falling = falling_ramp();
    const auto assets = take_comp_pool(rising, falling);
    REQUIRE(compile_error_with_assets(nested_take_comp_project({.device_chain = true},
                                                               rising.size()),
                                      assets)
                .code == CompileErrorCode::NestedDeviceChainUnsupported);
    // Pan is decided on entry to the child track, so it still names its own
    // construct ahead of the comp.
    REQUIRE(compile_error_with_assets(nested_take_comp_project({.pan_automation = true},
                                                               rising.size()),
                                      assets)
                .code == CompileErrorCode::NestedAutomationPanUnsupported);
    // An automated *gain* is the one automation that cannot name itself here.
    // The two gain codes are chosen by the leaf's kind, so naming one means
    // reaching a leaf, and a sealed comp refuses before any leaf is reached.
    // The active-take code is therefore the honest answer, and pinning it keeps
    // a later change from quietly reordering the two.
    REQUIRE(compile_error_with_assets(nested_take_comp_project({.automation_lane = true},
                                                               rising.size()),
                                      assets)
                .code == CompileErrorCode::NestedActiveTakeUnsupported);
}

namespace {

// The same comped track two levels down, so the walk passes through an
// intermediate track on the way to it. `intermediate_macro` is authored on that
// middle track and on nothing else.
Project doubly_nested_take_comp_project(bool intermediate_macro, std::uint64_t frame_count) {
    const timebase::RationalRate rate{48'000, 1};
    TrackInput leaf_input;
    leaf_input.id = {11};
    leaf_input.name = "comped";
    leaf_input.clips.push_back(take(Clip::create({12}, {0}, {kTicksPerQuarter}, note_content(13))));
    leaf_input.take_lanes.push_back(take_comp_lane(rate, frame_count));
    leaf_input.active_take_lane_id = {40};
    auto child = take(Sequence::create({10}, "child", TickDuration{kTicksPerQuarter},
                                       {take(Track::create(std::move(leaf_input)))}));

    TrackInput middle_input;
    middle_input.id = {21};
    middle_input.name = "middle";
    middle_input.clips.push_back(
        take(Clip::create({22}, {0}, {kTicksPerQuarter}, SequenceRef{{10}, {0}})));
    if (intermediate_macro)
        middle_input.macros.push_back(MacroControl{{31}, "macro", 0.5f});
    auto middle = take(Sequence::create({20}, "middle", TickDuration{kTicksPerQuarter},
                                        {take(Track::create(std::move(middle_input)))}));

    auto placement = take(Clip::create({4}, {0}, {kTicksPerQuarter}, SequenceRef{{20}, {0}}));
    auto root = take(Sequence::create({2}, "root", std::nullopt, {track(3, {placement})}));
    ProjectInput input;
    input.id = {1};
    input.name = "doubly nested take comp";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = take_comp_assets(rate, frame_count);
    input.sequences = {root, middle, child};
    return take(Project::create(std::move(input)));
}

} // namespace

TEST_CASE("A transparently nested active take survives a second level of nesting") {
    const auto rising = unit_ramp();
    const auto falling = falling_ramp();
    const auto assets = take_comp_pool(rising, falling);

    // Two levels of transparent nesting still render as the unnested comp, so
    // depth by itself is not a transformation. The same non-silence and
    // two-take controls as at depth 1, because an equality between two silent
    // or two single-take buffers would be just as vacuous here.
    const auto nested = render_take_comp(doubly_nested_take_comp_project(false, rising.size()),
                                         assets);
    REQUIRE(nested == render_take_comp(unnested_take_comp_project(rising.size()), assets));
    REQUIRE(nested.front() != 0.0f);
    REQUIRE(nested.back() != 0.0f);
    REQUIRE(*std::min_element(nested.begin(), nested.end()) < 0.0f);
    REQUIRE(*std::max_element(nested.begin(), nested.end()) > 0.0f);

    // The macro sits on the middle track, which the walk passes through rather
    // than lands on. A predicate that only asked about the track holding the
    // comp would permit this — and a macro two levels up reaches the artifact
    // exactly as much as one directly above it.
    const auto error = compile_error_with_assets(
        doubly_nested_take_comp_project(true, rising.size()), assets);
    REQUIRE(error.code == CompileErrorCode::NestedActiveTakeUnsupported);
    REQUIRE(error.item == ItemId{11});
}

namespace {

// The same comped child placed twice. `second_track` decides whether the second
// placement sits on its own root track or beside the first, and `second_start`
// where it begins. The two knobs are what separate the three reachable shapes
// of "one comped child, two placements" from each other.
Project twice_placed_take_comp_project(bool second_track, std::int64_t second_start,
                                       std::uint64_t frame_count) {
    const timebase::RationalRate rate{48'000, 1};
    TrackInput child_input;
    child_input.id = {11};
    child_input.name = "comped";
    child_input.clips.push_back(take(Clip::create({12}, {0}, {kTicksPerQuarter}, note_content(13))));
    child_input.take_lanes.push_back(take_comp_lane(rate, frame_count));
    child_input.active_take_lane_id = {40};
    auto child = take(Sequence::create({10}, "child", TickDuration{kTicksPerQuarter},
                                       {take(Track::create(std::move(child_input)))}));

    auto first = take(Clip::create({4}, {0}, {kTicksPerQuarter}, SequenceRef{{10}, {0}}));
    auto second =
        take(Clip::create({6}, {second_start}, {kTicksPerQuarter}, SequenceRef{{10}, {0}}));
    std::vector<Track> root_tracks;
    if (second_track) {
        root_tracks.push_back(track(3, {first}));
        root_tracks.push_back(track(5, {second}));
    } else {
        root_tracks.push_back(track(3, {first, second}));
    }
    auto root = take(Sequence::create({2}, "root", std::nullopt, std::move(root_tracks)));
    ProjectInput input;
    input.id = {1};
    input.name = "twice placed take comp";
    input.next_item_id = 100;
    input.root_sequence_id = {2};
    input.assets = take_comp_assets(rate, frame_count);
    input.sequences = {root, child};
    return take(Project::create(std::move(input)));
}

} // namespace

TEST_CASE("One comped child placed twice never reaches the collision its ordinals would cause") {
    const auto rising = unit_ramp();
    const auto falling = falling_ramp();
    const auto assets = take_comp_pool(rising, falling);

    // link_audio_track_program identifies a TakeCompSegment program by a bare
    // ordinal — segment index plus one — so two copies of one comp on one track
    // would collide and be rejected as a duplicate identity. That tripwire
    // belongs to the unnested path and is untouched. What the three cases below
    // establish is that this lane cannot deliver it a colliding pair, by
    // reaching none of the shapes that would.

    // Two placements on one track cannot BOTH be transparent. Transparency
    // pins a placement to its child's own origin, so a second transparent
    // placement would have to start where the first does — and the model
    // rejects the overlap rather than producing the pair.
    auto overlapping = Clip::create({6}, {0}, {kTicksPerQuarter}, SequenceRef{{10}, {0}});
    REQUIRE(overlapping);
    auto first = take(Clip::create({4}, {0}, {kTicksPerQuarter}, SequenceRef{{10}, {0}}));
    REQUIRE_FALSE(Track::create({3}, "root", {first, std::move(overlapping).value()}));
    // The control: the same two clips are a track the model accepts as soon as
    // they do not overlap, so the rejection above is about the overlap and not
    // about the clips or the track.
    REQUIRE(Track::create(
        {3}, "root",
        {first, take(Clip::create({6}, {kTicksPerQuarter}, {kTicksPerQuarter},
                                  SequenceRef{{10}, {0}}))}));

    // So a second placement on the same track has to be displaced, and a
    // displaced placement is a transformation the predicate already refuses —
    // one level before any ordinal is ever assigned.
    const auto error = compile_error_with_assets(
        twice_placed_take_comp_project(false, kTicksPerQuarter, rising.size()), assets);
    REQUIRE(error.code == CompileErrorCode::NestedActiveTakeUnsupported);
    REQUIRE(error.item == ItemId{11});

    // Two transparent placements on two different tracks do compile, and must:
    // a placement is how a document asks for a copy, and the flattener answers
    // the same way here as it does for ordinary child content. No ordinal is
    // involved — a lowered comp becomes absolute leaves carrying generated
    // document identities, so the two tracks' leaves are distinct by
    // construction and each track sounds its own copy of the comp.
    CompiledFixture twice(shared(twice_placed_take_comp_project(true, 0, rising.size())),
                          map_120(), assets);
    auto program = twice.store.read();
    REQUIRE(program);
    const auto* left = program->find_track({3})->audio_program();
    const auto* right = program->find_track({5})->audio_program();
    REQUIRE(left != nullptr);
    REQUIRE(right != nullptr);
    REQUIRE(left->clips().size() == 3);
    REQUIRE(right->clips().size() == 3);
    // Distinct identities, which is the whole reason the ordinal collision is
    // out of reach: had the walk reused one identity per segment the way the
    // unnested path reuses an ordinal, these would match.
    for (std::size_t index = 0; index < left->clips().size(); ++index)
        REQUIRE(left->clips()[index].id != right->clips()[index].id);
}

TEST_CASE("Flattening refuses a child track mixer that needs independent audibility") {
    const auto muted = nested_project_with_child_mixer(TrackMixer{.muted = true});
    const auto error = compile_error_for(muted);
    REQUIRE(error.code == CompileErrorCode::NestedMixerAudibilityUnsupported);
    REQUIRE(error.item == ItemId{11});
}
