#include "timebase_test_helpers.hpp"

#include <pulp/host/recording_track_parameters.hpp>
#include <pulp/playback/recording_coordinator.hpp>
#include <pulp/project_package/project_package.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace pulp;
using namespace pulp::audio;
using namespace pulp::playback;
using namespace pulp::project_package;
using namespace pulp::timebase;
using namespace pulp::timeline;

namespace {

CompiledTempoMap tempo_map() {
    const std::array points{TempoPoint{{0}, 120.0}};
    return require_compiled_tempo_map(points, RationalRate{48'000, 1});
}

LatencySnapshot latency_snapshot() {
    AudioIoTiming timing;
    timing.input_latency_frames = 3;
    timing.output_latency_frames = 4;
    timing.input_safety_offset_frames = 1;
    timing.output_safety_offset_frames = 1;
    timing.io_buffer_frames = 2;
    timing.sample_rate_hz = 48'000.0;
    timing.timestamp_domain = AudioTimestampDomain::device_sample_frames;
    timing.timestamp_source = AudioTimingSource::user_calibration;
    timing.confidence = AudioTimingConfidence::calibrated;
    timing.route_instance_token = 19;
    timing.calibration_generation = 7;
    const auto snapshot = make_latency_snapshot(timing, 5, 48'000.0);
    REQUIRE(snapshot);
    return *snapshot;
}

RecordingCoordinatorConfig coordinator_config() {
    RecordingCoordinatorConfig config;
    config.sample_rate = {48'000, 1};
    config.maximum_block_size = 8;
    config.maximum_take_frames = 64;
    config.take_slots_per_track = 2;
    config.midi_events_per_take = 8;
    config.latency = latency_snapshot();
    config.current_audio_timing = config.latency.audio_io;
    config.tracks.push_back({
        .track_id = {10},
        .take_lane_id = {101},
        .source = {.id = "loopback:device-19", .input_channel = 1, .output_channel = 0,
                   .channel_count = 1},
        .armed = true,
        .monitoring = RecordingMonitorMode::Auto,
    });
    return config;
}

Project recording_project() {
    auto track = Track::create(TrackInput{.id = {10}, .name = "record"});
    REQUIRE(track);
    auto sequence = Sequence::create({3}, "sequence", TickDuration{8 * kTicksPerQuarter},
                                     {std::move(track).value()});
    REQUIRE(sequence);
    auto project = Project::create({.id = {1},
                                    .name = "recording",
                                    .next_item_id = 100,
                                    .root_sequence_id = {3},
                                    .sequences = {std::move(sequence).value()}});
    REQUIRE(project);
    return std::move(project).value();
}

class RejectingStager final : public RecordingMediaStager {
  public:
    bool stage_media(const ContentHash&, std::span<const std::uint8_t>) noexcept override {
        called = true;
        return false;
    }
    bool called = false;
};

class PackageMediaStager final : public RecordingMediaStager {
  public:
    explicit PackageMediaStager(PackageWriter& writer) : writer_(writer) {}

    bool stage_media(const ContentHash& hash,
                     std::span<const std::uint8_t> bytes) noexcept override {
        return static_cast<bool>(writer_.stage_blob(BlobStore::Media, hash, bytes));
    }

  private:
    PackageWriter& writer_;
};

class TemporaryPackage {
  public:
    TemporaryPackage() {
        static std::atomic<std::uint64_t> serial{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("pulp-recording-coordinator-" + std::to_string(stamp) + "-" +
                std::to_string(serial.fetch_add(1, std::memory_order_relaxed)));
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    ~TemporaryPackage() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    std::filesystem::path path;
};

RecordingTakeCommitRequest commit_request() {
    return {
        .sequence_id = {3},
        .track_id = {10},
        .take_lane_id = {101},
        .asset_id = {100},
        .take_id = {102},
        .asset_name = "calibrated-loopback.wav",
        .create_take_lane = true,
        .take_lane_name = "loopback take",
    };
}

float wave_sample(std::span<const std::uint8_t> bytes, std::size_t frame) {
    REQUIRE(bytes.size() >= 44 + (frame + 1) * sizeof(float));
    const auto offset = 44 + frame * sizeof(float);
    const auto bits = static_cast<std::uint32_t>(bytes[offset]) |
                      (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
                      (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
                      (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
    return std::bit_cast<float>(bits);
}

CaptureEvent capture_for_publication(RecordingCoordinator& coordinator) {
    const auto map = tempo_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 8, .initially_playing = true}) ==
            TransportError::None);
    CaptureCommand start;
    start.sequence = 23;
    start.session.punch_in = {10};
    start.session.has_punch_out = true;
    start.session.punch_out = {26};
    REQUIRE(coordinator.enqueue_command(start));
    audio::Buffer<float> input(2, 8);
    audio::Buffer<float> monitor(1, 8);
    midi::MidiBuffer midi;
    for (std::int64_t block_start = 0; block_start < 32; block_start += 8) {
        for (std::size_t frame = 0; frame < 8; ++frame)
            input.channel(1)[frame] = static_cast<float>(1000 + block_start + frame);
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(8, snapshot) == TransportError::None);
        monitor.clear();
        auto output = monitor.view();
        REQUIRE(coordinator.process(static_cast<const audio::Buffer<float>&>(input).view(), output,
                                    midi, snapshot) == CaptureProcessResult::Ok);
    }
    std::optional<CaptureEvent> completed;
    CaptureEvent event;
    while (coordinator.pop_event(event)) {
        if (event.type == CaptureEventType::TakeCompleted)
            completed = event;
    }
    REQUIRE(completed);
    REQUIRE(completed->frame_count == 16);
    return *completed;
}

/// Stages real media, then submits a document edit before recording publication.
class InterleavingPackageStager final : public RecordingMediaStager {
  public:
    InterleavingPackageStager(PackageWriter& package, DocumentSession& session, WriterToken& writer)
        : package_(package), session_(session), writer_(writer) {}

    bool stage_media(const ContentHash& hash,
                     std::span<const std::uint8_t> bytes) noexcept override {
        ++calls;
        staged = static_cast<bool>(package_.stage_blob(BlobStore::Media, hash, bytes));
        if (!staged)
            return false;
        this->hash = hash;
        Transaction transaction;
        transaction.id = writer_.allocate_transaction_id();
        transaction.expected_revision = session_.revision();
        transaction.commands.push_back(
            {writer_.allocate_command_id(), SetTrackName{{3}, {10}, "record", "renamed"}});
        interleaved = static_cast<bool>(session_.submit(writer_, std::move(transaction)));
        after = session_.current();
        return true;
    }

    std::size_t calls = 0;
    bool staged = false;
    bool interleaved = false;
    ContentHash hash;
    DocumentView after;

  private:
    PackageWriter& package_;
    DocumentSession& session_;
    WriterToken& writer_;
};

} // namespace

TEST_CASE("recording coordinator refuses stale revisions before staging and permits refresh",
          "[recording-revision]") {
    const auto config = coordinator_config();
    RecordingCoordinator coordinator;
    REQUIRE(coordinator.prepare(config));
    const auto completed = capture_for_publication(coordinator);
    auto session = std::move(DocumentSession::create(recording_project())).value();
    auto writer = std::move(session->register_writer()).value();
    const auto before = session->current();
    RejectingStager never_stage;
    const auto refused =
        coordinator.commit_take(completed, commit_request(), config.current_audio_timing,
                                never_stage, *session, writer, {before.revision.value + 1});
    REQUIRE_FALSE(refused);
    CHECK(refused.error() == RecordingCoordinatorError::StaleRevision);
    CHECK_FALSE(never_stage.called);
    CHECK(session->current().snapshot == before.snapshot);
    CHECK(session->revision() == before.revision);
    CHECK_FALSE(session->can_undo());

    TemporaryPackage package;
    auto registry = make_builtin_timeline_registry();
    REQUIRE(registry);
    auto package_writer = PackageWriter::create(package.path, std::move(registry).value());
    REQUIRE(package_writer);
    PackageMediaStager stager(*package_writer);
    const auto committed =
        coordinator.commit_take(completed, commit_request(), config.current_audio_timing, stager,
                                *session, writer, before.revision);
    REQUIRE(committed);
    CHECK(committed->commit.revision.value == before.revision.value + 1);
    auto media = read_blob(package.path, {BlobStore::Media, committed->asset.content_hash}, 4096);
    REQUIRE(media);
    for (std::size_t frame = 0; frame < 16; ++frame)
        CHECK(wave_sample(*media, frame) == static_cast<float>(1016 + frame));
}

TEST_CASE("recording coordinator keeps a take after a document edit during media staging",
          "[recording-revision-race]") {
    const bool same_writer = GENERATE(false, true);
    CAPTURE(same_writer);
    const auto config = coordinator_config();
    RecordingCoordinator coordinator;
    REQUIRE(coordinator.prepare(config));
    const auto completed = capture_for_publication(coordinator);
    auto session = std::move(DocumentSession::create(recording_project())).value();
    auto writer = std::move(session->register_writer()).value();
    auto other_writer = std::move(session->register_writer()).value();
    TemporaryPackage package;
    auto registry = make_builtin_timeline_registry();
    REQUIRE(registry);
    auto package_writer = PackageWriter::create(package.path, std::move(registry).value());
    REQUIRE(package_writer);
    auto& editing_writer = same_writer ? writer : other_writer;
    InterleavingPackageStager racing_stager(*package_writer, *session, editing_writer);
    const auto observed = session->revision();
    const auto refused =
        coordinator.commit_take(completed, commit_request(), config.current_audio_timing,
                                racing_stager, *session, writer, observed);
    REQUIRE_FALSE(refused);
    CHECK(refused.error() == RecordingCoordinatorError::StaleRevision);
    REQUIRE(racing_stager.staged);
    REQUIRE(racing_stager.interleaved);
    CHECK(racing_stager.calls == 1);
    CHECK(session->current().snapshot == racing_stager.after.snapshot);
    CHECK(session->revision().value == observed.value + 1);
    CHECK(session->snapshot()->assets().empty());
    CHECK(session->snapshot()->find_sequence({3})->find_track({10})->take_lanes().empty());
    const auto staged_journal = session->journal();
    REQUIRE(staged_journal.entries().size() == 1);
    const auto& edit = staged_journal.entries().front().transaction;
    CHECK(edit.id == TransactionId{editing_writer.id(), 1});
    REQUIRE(edit.commands.size() == 1);
    CHECK(edit.commands.front().id == CommandId{editing_writer.id(), 1});
    auto staged_media = read_blob(package.path, {BlobStore::Media, racing_stager.hash}, 4096);
    REQUIRE(staged_media);

    RejectingStager never_stage;
    const auto stale_retry =
        coordinator.commit_take(completed, commit_request(), config.current_audio_timing,
                                never_stage, *session, writer, observed);
    REQUIRE_FALSE(stale_retry);
    CHECK(stale_retry.error() == RecordingCoordinatorError::StaleRevision);
    CHECK_FALSE(never_stage.called);

    PackageMediaStager stager(*package_writer);
    const auto committed =
        coordinator.commit_take(completed, commit_request(), config.current_audio_timing, stager,
                                *session, writer, session->revision());
    REQUIRE(committed);
    CHECK(session->revision().value == observed.value + 2);
    CHECK(committed->take.id() == ItemId{102});
    CHECK(committed->take.placement_start() == completed.placement_start);
    const auto committed_journal = session->journal();
    REQUIRE(committed_journal.entries().size() == 2);
    const auto& publication = committed_journal.entries().back().transaction;
    CHECK(publication.id.writer == writer.id());
    CHECK(publication.id.sequence > (same_writer ? edit.id.sequence : 0));
    REQUIRE_FALSE(publication.commands.empty());
    CHECK(publication.commands.front().id.writer == writer.id());
    CHECK(publication.commands.front().id.sequence >
          (same_writer ? edit.commands.front().id.sequence : 0));
    auto media = read_blob(package.path, {BlobStore::Media, committed->asset.content_hash}, 4096);
    REQUIRE(media);
    CHECK(*media == *staged_media);
    for (std::size_t frame = 0; frame < 16; ++frame)
        CHECK(wave_sample(*media, frame) == static_cast<float>(1016 + frame));
    REQUIRE(session->undo(writer));
    CHECK(session->snapshot()->assets().empty());
    CHECK(session->snapshot()->find_sequence({3})->find_track({10})->name() == "renamed");
}

TEST_CASE("recording coordinator commits a punched loopback take at calibrated placement") {
    auto config = coordinator_config();
    RecordingCoordinator coordinator;
    REQUIRE(coordinator.prepare(config));
    REQUIRE(coordinator.monitoring_path(0) == RecordingMonitorPath::Software);

    const auto map = tempo_map();
    MasterTransport transport;
    MasterTransportConfig transport_config;
    transport_config.max_buffer_size = 8;
    transport_config.initially_playing = true;
    REQUIRE(transport.prepare(map, transport_config) == TransportError::None);

    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.sequence = 9;
    start.session.punch_in = {10};
    start.session.has_punch_out = true;
    start.session.punch_out = {26};
    REQUIRE(coordinator.enqueue_command(start));

    audio::Buffer<float> input(2, 8);
    audio::Buffer<float> monitor(1, 8);
    midi::MidiBuffer midi;
    for (std::int64_t block_start = 0; block_start < 32; block_start += 8) {
        for (std::size_t frame = 0; frame < 8; ++frame) {
            input.channel(0)[frame] = -1.0f;
            input.channel(1)[frame] = static_cast<float>(1000 + block_start + frame);
        }
        monitor.clear();
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(8, snapshot) == TransportError::None);
        auto monitor_view = monitor.view();
        REQUIRE(coordinator.process(static_cast<const audio::Buffer<float>&>(input).view(),
                                    monitor_view, midi, snapshot) == CaptureProcessResult::Ok);
        REQUIRE(monitor.channel(0)[0] == input.channel(1)[0]);
    }

    CaptureEvent event;
    CaptureEvent completed;
    bool found = false;
    while (coordinator.pop_event(event)) {
        if (event.type == CaptureEventType::TakeCompleted) {
            completed = event;
            found = true;
        }
    }
    REQUIRE(found);
    REQUIRE(completed.placement_start == SamplePosition{10});
    REQUIRE(completed.frame_count == 16);
    REQUIRE(completed.channel_count == 1);

    const auto initial = recording_project();
    auto session_result = DocumentSession::create(initial);
    REQUIRE(session_result);
    auto session = std::move(session_result).value();
    auto writer_result = session->register_writer();
    REQUIRE(writer_result);
    auto writer = std::move(writer_result).value();

    auto stale_timing = config.current_audio_timing;
    ++stale_timing.route_instance_token;
    RejectingStager stale_stager;
    auto stale_commit = coordinator.commit_take(completed, commit_request(), stale_timing,
                                                stale_stager, *session, writer);
    REQUIRE_FALSE(stale_commit);
    REQUIRE(stale_commit.error() == RecordingCoordinatorError::StaleLatency);
    REQUIRE_FALSE(stale_stager.called);

    auto forged = completed;
    forged.frame_count += 1;
    RejectingStager forged_stager;
    auto forged_commit = coordinator.commit_take(forged, commit_request(),
                                                 config.current_audio_timing, forged_stager,
                                                 *session, writer);
    REQUIRE_FALSE(forged_commit);
    REQUIRE(forged_commit.error() == RecordingCoordinatorError::InvalidTake);
    REQUIRE_FALSE(forged_stager.called);

    auto foreign_session = std::move(DocumentSession::create(initial)).value();
    auto foreign_writer = std::move(foreign_session->register_writer()).value();
    RejectingStager unauthorized;
    const auto unauthorized_commit =
        coordinator.commit_take(completed, commit_request(), config.current_audio_timing,
                                unauthorized, *session, foreign_writer);
    REQUIRE_FALSE(unauthorized_commit);
    REQUIRE(unauthorized_commit.error() == RecordingCoordinatorError::DocumentCommitFailed);
    REQUIRE_FALSE(unauthorized.called);

    RejectingStager rejected;
    auto rejected_commit =
        coordinator.commit_take(completed, commit_request(), config.current_audio_timing, rejected,
                                *session, writer);
    REQUIRE_FALSE(rejected_commit);
    REQUIRE(rejected_commit.error() == RecordingCoordinatorError::MediaStageFailed);
    REQUIRE(rejected.called);
    REQUIRE(session->revision() == DocumentRevision{});
    REQUIRE(session->snapshot()->find_asset({100}) == nullptr);

    TemporaryPackage package;
    auto registry = make_builtin_timeline_registry();
    REQUIRE(registry);
    auto package_writer = PackageWriter::create(package.path, std::move(registry).value());
    REQUIRE(package_writer);
    PackageMediaStager stager(*package_writer);
    auto committed =
        coordinator.commit_take(completed, commit_request(), config.current_audio_timing, stager,
                                *session, writer);
    REQUIRE(committed);
    REQUIRE(committed->source.id == "loopback:device-19");
    REQUIRE(committed->source.input_channel == 1);
    REQUIRE(committed->source.channel_count == 1);
    REQUIRE(committed->monitoring == RecordingMonitorPath::Software);
    REQUIRE(committed->take.placement_start() == SamplePosition{10});
    REQUIRE(committed->take.media().frame_count == 16);

    const BlobReference reference{BlobStore::Media, committed->asset.content_hash};
    auto media = read_blob(package.path, reference, 4096);
    REQUIRE(media);
    REQUIRE(wave_sample(*media, 0) == 1016.0f);
    REQUIRE(wave_sample(*media, 15) == 1031.0f);

    auto replayed = session->journal().replay(initial, {});
    REQUIRE(replayed);
    REQUIRE(replayed->find_asset({100}) != nullptr);
    const auto* lane = replayed->find_sequence({3})->find_track({10})->find_take_lane({101});
    REQUIRE(lane != nullptr);
    REQUIRE(lane->find_take({102}) != nullptr);
    REQUIRE(lane->find_take({102})->placement_start() == SamplePosition{10});

    REQUIRE(session->undo(writer));
    REQUIRE(session->snapshot()->find_asset({100}) == nullptr);
    REQUIRE(session->snapshot()->find_sequence({3})->find_track({10})->find_take_lane({101}) ==
            nullptr);
    auto retained_media = read_blob(package.path, reference, 4096);
    REQUIRE(retained_media);
    REQUIRE(*retained_media == *media);

    RejectingStager duplicate_stager;
    auto duplicate = coordinator.commit_take(completed, commit_request(),
                                             config.current_audio_timing, duplicate_stager,
                                             *session, writer);
    REQUIRE_FALSE(duplicate);
    REQUIRE(duplicate.error() == RecordingCoordinatorError::InvalidTake);
    REQUIRE_FALSE(duplicate_stager.called);
}

TEST_CASE("recording coordinator preserves a punch near timeline zero") {
    auto config = coordinator_config();
    config.tracks[0].monitoring = RecordingMonitorMode::Off;
    RecordingCoordinator coordinator;
    REQUIRE(coordinator.prepare(config));

    const auto map = tempo_map();
    MasterTransport transport;
    MasterTransportConfig transport_config;
    transport_config.max_buffer_size = 8;
    transport_config.initially_playing = true;
    REQUIRE(transport.prepare(map, transport_config) == TransportError::None);

    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.session.punch_in = {2};
    start.session.has_punch_out = true;
    start.session.punch_out = {10};
    REQUIRE(coordinator.enqueue_command(start));

    audio::Buffer<float> input(2, 8);
    midi::MidiBuffer midi;
    for (std::int64_t block_start = 0; block_start < 16; block_start += 8) {
        for (std::size_t frame = 0; frame < 8; ++frame)
            input.channel(1)[frame] = static_cast<float>(2000 + block_start + frame);
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(8, snapshot) == TransportError::None);
        if (block_start == 0) {
            audio::Buffer<float> short_monitor(1, 1);
            auto short_view = short_monitor.view();
            REQUIRE(coordinator.process(
                        static_cast<const audio::Buffer<float>&>(input).view(), short_view, midi,
                        snapshot) == CaptureProcessResult::InvalidBuffers);
        }
        audio::BufferView<float> no_monitor;
        REQUIRE(coordinator.process(static_cast<const audio::Buffer<float>&>(input).view(),
                                    no_monitor, midi, snapshot) == CaptureProcessResult::Ok);
    }

    CaptureEvent event;
    CaptureEvent completed;
    while (coordinator.pop_event(event)) {
        if (event.type == CaptureEventType::TakeCompleted)
            completed = event;
    }
    REQUIRE(completed.type == CaptureEventType::TakeCompleted);
    REQUIRE(completed.placement_start == SamplePosition{2});
    REQUIRE(completed.frame_count == 8);

    const auto initial = recording_project();
    auto session = std::move(DocumentSession::create(initial)).value();
    auto writer = std::move(session->register_writer()).value();
    TemporaryPackage package;
    auto registry = make_builtin_timeline_registry();
    REQUIRE(registry);
    auto package_writer = PackageWriter::create(package.path, std::move(registry).value());
    REQUIRE(package_writer);
    PackageMediaStager stager(*package_writer);
    auto committed = coordinator.commit_take(completed, commit_request(),
                                             config.current_audio_timing, stager, *session, writer);
    REQUIRE(committed);
    REQUIRE(committed->take.placement_start() == SamplePosition{2});
    REQUIRE(committed->take.media().frame_count == 8);
    auto media = read_blob(package.path,
                           {BlobStore::Media, committed->asset.content_hash}, 4096);
    REQUIRE(media);
    REQUIRE(wave_sample(*media, 0) == 2008.0f);
    REQUIRE(wave_sample(*media, 7) == 2015.0f);
}

TEST_CASE("recording coordinator selects Off Direct Software and Auto monitoring") {
    auto config = coordinator_config();
    config.tracks.clear();
    const auto add = [&](std::uint64_t id, RecordingMonitorMode mode, bool direct) {
        config.tracks.push_back({
            .track_id = {id},
            .take_lane_id = {100 + id},
            .source = {.id = "source-" + std::to_string(id),
                       .input_channel = 0,
                       .output_channel = 0,
                       .channel_count = 1},
            .monitoring = mode,
            .direct_monitoring_available = direct,
        });
    };
    add(1, RecordingMonitorMode::Off, false);
    add(2, RecordingMonitorMode::Direct, true);
    add(3, RecordingMonitorMode::Software, false);
    add(4, RecordingMonitorMode::Auto, true);
    add(5, RecordingMonitorMode::Auto, false);

    RecordingCoordinator coordinator;
    REQUIRE(coordinator.prepare(config));
    REQUIRE(coordinator.monitoring_path(0) == RecordingMonitorPath::Off);
    REQUIRE(coordinator.monitoring_path(1) == RecordingMonitorPath::Direct);
    REQUIRE(coordinator.monitoring_path(2) == RecordingMonitorPath::Software);
    REQUIRE(coordinator.monitoring_path(3) == RecordingMonitorPath::Direct);
    REQUIRE(coordinator.monitoring_path(4) == RecordingMonitorPath::Software);
}

TEST_CASE("recording coordinator publishes three loop passes into separate lanes",
          "[recording-loop-lanes]") {
    auto config = coordinator_config();
    config.take_slots_per_track = 3;
    REQUIRE(config.latency.input_placement_offset_frames == 6);
    constexpr std::uint32_t injected_delay = 6;
    constexpr std::int64_t loop_start = 16;
    constexpr std::int64_t loop_end = 32;
    config.tracks[0].monitor_mode = TrackMonitorMode::Off;
    RecordingCoordinator coordinator;
    REQUIRE(coordinator.prepare(config));

    const auto map = tempo_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 8,
                                    .loop = {true, map.samples_to_ticks({loop_start}),
                                             map.samples_to_ticks({loop_end})},
                                    .initial_position = map.samples_to_ticks({loop_start}),
                                    .initially_playing = true}) == TransportError::None);
    CaptureCommand start;
    start.type = CaptureCommandType::Start;
    start.sequence = 13;
    start.session.loop_enabled = true;
    start.session.loop_start = {loop_start};
    start.session.loop_end = {loop_end};
    start.session.punch_in = {loop_start};
    REQUIRE(coordinator.enqueue_command(start));

    audio::Buffer<float> input(2, 8);
    audio::BufferView<float> no_monitor;
    midi::MidiBuffer midi;
    std::uint32_t absolute_frame = 0;
    const auto process = [&](std::uint32_t frames) {
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            input.channel(1)[frame] =
                static_cast<float>(static_cast<std::int64_t>(absolute_frame++) - injected_delay);
        }
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(frames, snapshot) == TransportError::None);
        REQUIRE(coordinator.process(static_cast<const audio::Buffer<float>&>(input).view(),
                                    no_monitor, midi, snapshot) == CaptureProcessResult::Ok);
    };
    // Use callback sizes that put both a transport wrap and a delayed wrap
    // inside a callback. Stop at the end of the third performance pass.
    for (const auto frames : {7u, 7u, 7u, 7u, 7u, 7u, 6u})
        process(frames);
    REQUIRE(absolute_frame == 48);
    REQUIRE(coordinator.enqueue_command({.type = CaptureCommandType::Stop, .sequence = 13}));
    REQUIRE(transport.set_playing(false) == TransportError::None);
    process(4);
    process(4);

    auto session = std::move(DocumentSession::create(recording_project())).value();
    auto writer = std::move(session->register_writer()).value();
    TemporaryPackage package;
    auto registry = make_builtin_timeline_registry();
    REQUIRE(registry);
    auto package_writer = PackageWriter::create(package.path, std::move(registry).value());
    REQUIRE(package_writer);
    PackageMediaStager stager(*package_writer);

    CaptureEvent event;
    std::uint32_t pass = 0;
    while (coordinator.pop_event(event)) {
        if (event.type != CaptureEventType::TakeCompleted)
            continue;
        REQUIRE(pass < 3);
        REQUIRE(event.placement_start == SamplePosition{loop_start});
        REQUIRE(event.frame_count == 16);
        auto request = commit_request();
        request.asset_id = {100 + 3 * pass};
        request.take_id = {102 + 3 * pass};
        request.take_lane_id = {101 + 3 * pass};
        auto append = request;
        append.take_lane_id = {101};
        append.create_take_lane = false;
        auto refused = coordinator.commit_take(event, append, config.current_audio_timing, stager,
                                               *session, writer);
        REQUIRE_FALSE(refused);
        REQUIRE(refused.error() == RecordingCoordinatorError::InvalidTake);
        if (pass != 0) {
            auto reused = request;
            reused.take_lane_id = {101};
            const auto revision = session->revision();
            RejectingStager never_stage;
            const auto duplicate_lane = coordinator.commit_take(
                event, reused, config.current_audio_timing, never_stage, *session, writer);
            REQUIRE_FALSE(duplicate_lane);
            REQUIRE(duplicate_lane.error() == RecordingCoordinatorError::DocumentCommitFailed);
            REQUIRE_FALSE(never_stage.called);
            REQUIRE(session->revision() == revision);
            REQUIRE(session->snapshot()->find_asset(request.asset_id) == nullptr);
        }
        auto committed = coordinator.commit_take(event, request, config.current_audio_timing,
                                                 stager, *session, writer, session->revision());
        REQUIRE(committed);
        REQUIRE(committed->commit.revision.value == pass + 1);
        auto media =
            read_blob(package.path, {BlobStore::Media, committed->asset.content_hash}, 4096);
        REQUIRE(media);
        for (std::uint32_t frame = 0; frame < 16; ++frame)
            REQUIRE(wave_sample(*media, frame) == static_cast<float>(16 * pass + frame));
        ++pass;
    }
    REQUIRE(pass == 3);
    const auto project = session->snapshot();
    const auto* track = project->find_sequence({3})->find_track({10});
    REQUIRE(track->take_lanes().size() == 3);
    for (std::uint64_t index = 0; index < 3; ++index) {
        const auto* lane = track->find_take_lane({101 + 3 * index});
        REQUIRE(lane != nullptr);
        REQUIRE(lane->takes().size() == 1);
        const auto& take = lane->takes().front();
        REQUIRE(take.id() == ItemId{102 + 3 * index});
        REQUIRE(take.placement_start() == SamplePosition{loop_start});
        REQUIRE(take.media().frame_count == 16);
    }
    REQUIRE(session->undo(writer));
    const auto after_undo = session->snapshot();
    REQUIRE(after_undo->find_sequence({3})->find_track({10})->take_lanes().size() == 2);
    REQUIRE(after_undo->find_asset({106}) == nullptr);
}

TEST_CASE("recording coordinator aligns a delayed impulse using device round trip",
          "[recording-round-trip]") {
    auto config = coordinator_config();
    config.tracks[0].monitor_mode = TrackMonitorMode::Off;
    constexpr std::int64_t impulse_position = 48;
    // Input: 3 + 1 + 2 frames. Output: 4 + 1 + 2 frames. The fixture's
    // additional five frames of graph latency are outside this loopback.
    constexpr std::int64_t injected_delay = 13;
    auto expected_error = std::int64_t{0};
    SECTION("round-trip placement has zero sample error") {
        config.placement_reference = RecordingPlacementReference::RoundTrip;
    }
    SECTION("input-only placement leaves the injected output delay") {
        expected_error = 7;
    }
    RecordingCoordinator coordinator;
    REQUIRE(coordinator.prepare(config));

    const auto map = tempo_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 8, .initially_playing = true}) ==
            TransportError::None);
    CaptureCommand start;
    start.session.punch_in = {48};
    start.session.has_punch_out = true;
    start.session.punch_out = {56};
    REQUIRE(coordinator.enqueue_command(start));
    audio::Buffer<float> input(2, 8);
    audio::BufferView<float> no_monitor;
    midi::MidiBuffer midi;
    for (std::int64_t block_start = 0; block_start < 72; block_start += 8) {
        for (std::int64_t frame = 0; frame < 8; ++frame) {
            const auto emitted_at = block_start + frame - injected_delay;
            auto& sample = input.channel(1)[static_cast<std::size_t>(frame)];
            sample = 0.0f;
            if (emitted_at == impulse_position)
                sample = 1.0f;
            if (emitted_at == impulse_position - 1 || emitted_at == 56)
                sample = 0.5f;
        }
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(8, snapshot) == TransportError::None);
        REQUIRE(coordinator.process(static_cast<const audio::Buffer<float>&>(input).view(),
                                    no_monitor, midi, snapshot) == CaptureProcessResult::Ok);
    }

    CaptureEvent event;
    REQUIRE(coordinator.pop_event(event));
    REQUIRE(event.type == CaptureEventType::Started);
    REQUIRE(coordinator.pop_event(event));
    REQUIRE(event.type == CaptureEventType::TakeCompleted);
    auto session = std::move(DocumentSession::create(recording_project())).value();
    auto writer = std::move(session->register_writer()).value();
    TemporaryPackage package;
    auto registry = make_builtin_timeline_registry();
    REQUIRE(registry);
    auto package_writer = PackageWriter::create(package.path, std::move(registry).value());
    REQUIRE(package_writer);
    PackageMediaStager stager(*package_writer);
    const auto committed = coordinator.commit_take(
        event, commit_request(), config.current_audio_timing, stager, *session, writer);
    REQUIRE(committed);
    const auto media =
        read_blob(package.path, {BlobStore::Media, committed->asset.content_hash}, 4096);
    REQUIRE(media);
    REQUIRE(committed->take.media().frame_count == 8);
    REQUIRE(committed->take.placement_start() == SamplePosition{impulse_position});
    for (std::int64_t frame = 0; frame < 8; ++frame) {
        auto expected = 0.0f;
        if (frame == expected_error)
            expected = 1.0f;
        if (frame == expected_error - 1)
            expected = 0.5f;
        REQUIRE(wave_sample(*media, static_cast<std::size_t>(frame)) == expected);
    }
}

TEST_CASE("track monitor modes gate software input by arm and transport state",
          "[recording-monitor-policy]") {
    for (const bool playing : {false, true}) {
        for (const bool recording : {false, true}) {
            REQUIRE_FALSE(monitor_track_input(TrackMonitorMode::Off, true, playing, recording));
            REQUIRE(monitor_track_input(TrackMonitorMode::Input, false, playing, recording));
            REQUIRE_FALSE(monitor_track_input(TrackMonitorMode::Auto, false, playing, recording));
        }
    }
    REQUIRE(monitor_track_input(TrackMonitorMode::Auto, true, false, false));
    REQUIRE_FALSE(monitor_track_input(TrackMonitorMode::Auto, true, true, false));
    REQUIRE(monitor_track_input(TrackMonitorMode::Auto, true, true, true));

    auto config = coordinator_config();
    config.latency.input_placement_offset_frames = 0;
    config.tracks[0].monitor_mode = TrackMonitorMode::Auto;
    config.tracks[0].armed = false;
    RecordingCoordinator coordinator;
    REQUIRE(coordinator.prepare(config));
    state::StateStore state;
    auto controls =
        host::RecordingTrackParameters::bind(state, 1, 2, {10}, false, TrackMonitorMode::Auto);
    REQUIRE(controls);
    REQUIRE_FALSE(
        host::RecordingTrackParameters::bind(state, 1, 3, {11}, true, TrackMonitorMode::Auto));
    REQUIRE_FALSE(state.param_reader(3).valid());
    REQUIRE(controls->sync(coordinator));

    const auto map = tempo_map();
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = 8, .initially_playing = true}) ==
            TransportError::None);
    audio::Buffer<float> input(2, 8);
    std::fill(input.channel(1).begin(), input.channel(1).end(), 0.5f);
    audio::Buffer<float> output(1, 8);
    midi::MidiBuffer midi;
    const auto process = [&] {
        output.clear();
        auto output_view = output.view();
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(8, snapshot) == TransportError::None);
        REQUIRE(coordinator.process(static_cast<const audio::Buffer<float>&>(input).view(),
                                    output_view, midi, snapshot) == CaptureProcessResult::Ok);
    };
    REQUIRE(coordinator.enqueue_command({.type = CaptureCommandType::Start}));
    process();
    REQUIRE(output.channel(0).back() == 0.0f);

    state.set_value_rt(1, 1.0f);
    REQUIRE(controls->sync(coordinator));
    process();
    REQUIRE(output.channel(0).front() == 0.5f / 32.0f);
    REQUIRE(output.channel(0).back() == 0.5f * 8.0f / 32.0f);
    process();
    REQUIRE(output.channel(0).front() == 0.5f * 9.0f / 32.0f);

    state.set_value_rt(1, 0.0f);
    REQUIRE(controls->sync(coordinator));
    process();
    REQUIRE(output.channel(0).front() == 0.5f * 15.0f / 32.0f);
    REQUIRE(output.channel(0).back() == 0.5f * 8.0f / 32.0f);
    process();
    REQUIRE(output.channel(0).back() == 0.0f);

    CaptureEvent event;
    REQUIRE(coordinator.pop_event(event));
    REQUIRE(event.type == CaptureEventType::Started);
    REQUIRE(coordinator.pop_event(event));
    REQUIRE(event.type == CaptureEventType::TakeCompleted);
    REQUIRE(event.frame_count == 16);
    REQUIRE(event.placement_start == SamplePosition{8});

    state.set_value_rt(2, 1.0f);
    REQUIRE(controls->sync(coordinator));
    for (int block = 0; block < 4; ++block)
        process();
    REQUIRE(output.channel(0).back() == 0.5f);

    state.set_value_rt(2, 0.0f);
    REQUIRE(controls->sync(coordinator));
    for (int block = 0; block < 4; ++block)
        process();
    REQUIRE(output.channel(0).back() == 0.0f);
}

TEST_CASE("recording coordinator defaults to input-only timing and validates software monitoring") {
    auto config = coordinator_config();
    config.tracks[0].monitor_mode = TrackMonitorMode::Off;
    config.current_audio_timing.output_latency_frames.reset();
    const auto input_latency = make_latency_snapshot(config.current_audio_timing, 5, 48'000.0);
    REQUIRE(input_latency);
    REQUIRE_FALSE(input_latency->monitoring_latency_frames);
    config.latency = *input_latency;
    RecordingCoordinator coordinator;
    REQUIRE(config.placement_reference == RecordingPlacementReference::InputOnly);
    REQUIRE(coordinator.prepare(config));
    REQUIRE(coordinator.monitoring_path(0) == RecordingMonitorPath::Off);

    config.tracks[0].monitor_mode = TrackMonitorMode::Auto;
    REQUIRE_FALSE(coordinator.prepare(config));
    config.tracks[0].monitor_mode = TrackMonitorMode::Input;
    REQUIRE_FALSE(coordinator.prepare(config));

    config.tracks[0].monitor_mode = TrackMonitorMode::Off;
    config.placement_reference = RecordingPlacementReference::RoundTrip;
    REQUIRE_FALSE(coordinator.prepare(config));
}
