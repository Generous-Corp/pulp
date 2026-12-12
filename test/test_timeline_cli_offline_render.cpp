#include "../tools/timeline/src/timeline_agent_internal.hpp"

#ifdef PULP_CLI_BINARY
#include "test_cli_shellout_helpers.hpp"
#endif

#include <pulp/audio/audio_file.hpp>
#include <pulp/host/signal_graph_runtime.hpp>
#include <pulp/host/timeline_graph_binding.hpp>
#include <pulp/host/timeline_offline_graph.hpp>
#include <pulp/host/timeline_offline_renderer.hpp>
#include <pulp/runtime/crypto.hpp>
#include <pulp/timeline/model.hpp>
#include <pulp/timeline/schema_json.hpp>
#include <pulp/timeline/schema_registry.hpp>
#include <pulp/timeline/serialize.hpp>
#include <pulp/tools/timeline/agent.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <string>
#include <system_error>
#include <vector>

using namespace pulp;
using namespace pulp::timeline;

namespace {

template <typename T, typename E> T take(runtime::Result<T, E> result) {
    REQUIRE(result);
    return std::move(result).value();
}

class TempDirectory {
  public:
    TempDirectory() {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("pulp-timeline-cli-render-" + std::to_string(nonce));
        REQUIRE(std::filesystem::create_directories(path_));
    }

    ~TempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::filesystem::path& path() const noexcept {
        return path_;
    }

  private:
    std::filesystem::path path_;
};

constexpr std::uint32_t kSampleRate = 48'000;
constexpr std::uint64_t kFrameCount = 640;

ContentHash file_hash(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    REQUIRE(stream);
    const std::string bytes{std::istreambuf_iterator<char>(stream),
                            std::istreambuf_iterator<char>()};
    auto hash = ContentHash::from_hex(runtime::sha256_hex(bytes));
    REQUIRE(hash);
    return *hash;
}

std::filesystem::path write_source_wav(const std::filesystem::path& directory) {
    audio::AudioFileData source;
    source.sample_rate = kSampleRate;
    source.channels.assign(2, std::vector<float>(static_cast<std::size_t>(kFrameCount), 0.0f));
    // A moving signal, so a render that drops or shifts a block differs from one
    // that does not. Constant channels would compare equal under either.
    for (std::size_t frame = 0; frame < source.channels[0].size(); ++frame) {
        source.channels[0][frame] = static_cast<float>(frame % 97) / 97.0f - 0.5f;
        source.channels[1][frame] = 0.25f - static_cast<float>(frame % 53) / 53.0f;
    }
    const auto path = directory / "source.wav";
    REQUIRE(audio::write_wav_file(path.string(), source, audio::WavBitDepth::Float32));
    return path;
}

std::string project_json(const std::filesystem::path& source) {
    auto clip = take(Clip::create_absolute({4}, {0}, kFrameCount, {kSampleRate, 1},
                                           MediaRef{{5}, {0}, kFrameCount}, {.gain_linear = 1.0f}));
    auto track = take(Track::create({3}, "audio", {clip}));
    auto sequence =
        take(Sequence::create({2}, "root", std::nullopt,
                              AbsoluteTimelineDuration{kFrameCount, {kSampleRate, 1}}, {track}));
    MediaAsset asset{{5},
                     "source.wav",
                     kFrameCount,
                     {kSampleRate, 1},
                     file_hash(source),
                     AssetStoragePolicy::External,
                     {{AssetLocatorKind::ExternalUri,
                       tools::timeline::filesystem_path_to_utf8(source)}},
                     {},
                     {}};
    auto project = take(Project::create(ProjectInput{{1}, "agent", 6, {2}, {asset}, {sequence}}));
    auto registry = take(make_builtin_timeline_registry());
    return take(serialize_project(project, registry)).json;
}

/// The smallest tick whose sample mapping covers `frames`, found by bisection
/// over the tempo map's monotonic tick-to-sample curve. Derived here from the
/// tempo map alone so the expectation does not restate the renderer's own
/// arithmetic.
timebase::TickPosition covering_tick(const timebase::CompiledTempoMap& tempo_map,
                                     std::uint64_t frames) {
    std::int64_t low = 0;
    std::int64_t high = 1;
    const auto target = static_cast<std::int64_t>(frames);
    while (tempo_map.ticks_to_samples({high}).value < target)
        high *= 2;
    while (low < high) {
        const auto middle = low + (high - low) / 2;
        if (tempo_map.ticks_to_samples({middle}).value < target)
            low = middle + 1;
        else
            high = middle;
    }
    return timebase::TickPosition{low};
}

} // namespace

TEST_CASE("timeline render verb produces the offline renderer's audio bit for bit",
          "[timeline][render]") {
    TempDirectory temp;
    const auto source_path = write_source_wav(temp.path());
    const auto json = project_json(source_path);
    const auto output_path = temp.path() / "rendered.wav";

    REQUIRE(tools::timeline::render(json, output_path.string()));
    const auto through_cli = audio::read_audio_file(output_path.string());
    REQUIRE(through_cli);

    auto registry = take(make_builtin_timeline_registry());
    auto loaded = take(
        tools::timeline::detail::load_project(tools::timeline::ProjectSource::inline_json(json), registry));
    auto compiled = take(tools::timeline::detail::compile_project(loaded, kSampleRate));
    auto program = compiled->store.read();
    REQUIRE(program);

    host::SignalGraph graph;
    host::TimelineGraphPlaybackBinding binding(graph, compiled->store);
    const auto topology = host::build_device_free_timeline_graph(graph, *program, 2);
    REQUIRE(topology);
    REQUIRE_FALSE(topology.routes.empty());

    host::TimelineOfflineRenderConfig config;
    config.sample_rate = static_cast<double>(kSampleRate);
    config.block_frames = 512;
    config.output_channels = 2;
    config.max_output_frames = tools::timeline::detail::kMaxRenderPcmBytes / (2 * sizeof(float));
    config.maximum_note_events_per_track_per_block =
        host::TimelineGraphBindingConfig{}.maximum_note_events_per_track_per_block;

    host::TimelineOfflineRenderOptions options;
    options.end_tick = covering_tick(*compiled->tempo_map, kFrameCount);
    options.tail_frames = 0;

    const auto through_library =
        host::render_timeline_offline(graph, binding, *program, topology.routes, config, options);
    REQUIRE(through_library);

    REQUIRE(through_cli->channels.size() == through_library.audio.channels.size());
    for (std::size_t channel = 0; channel < through_library.audio.channels.size(); ++channel) {
        const auto& expected = through_library.audio.channels[channel];
        const auto& actual = through_cli->channels[channel];
        REQUIRE(actual.size() == expected.size());
        for (std::size_t frame = 0; frame < expected.size(); ++frame)
            REQUIRE(actual[frame] == expected[frame]);
    }
}

TEST_CASE("every offline render outcome carries its own render failure message",
          "[timeline][render]") {
    constexpr host::TimelineOfflineRenderCode codes[] = {
        host::TimelineOfflineRenderCode::Ok,
        host::TimelineOfflineRenderCode::InvalidRange,
        host::TimelineOfflineRenderCode::InvalidLimits,
        host::TimelineOfflineRenderCode::SampleRateMismatch,
        host::TimelineOfflineRenderCode::InvalidProgram,
        host::TimelineOfflineRenderCode::BindingRejected,
        host::TimelineOfflineRenderCode::TransportRejected,
        host::TimelineOfflineRenderCode::ProcessFailed,
        host::TimelineOfflineRenderCode::UnsupportedOfflineDevice,
        host::TimelineOfflineRenderCode::TopologyRejected,
        host::TimelineOfflineRenderCode::OutputTooLong,
        host::TimelineOfflineRenderCode::WorkTooLong,
    };

    std::set<std::string> messages;
    for (const auto code : codes) {
        host::TimelineOfflineRenderResult result;
        result.code = code;
        const auto message = tools::timeline::detail::offline_render_message(result);
        REQUIRE_FALSE(message.empty());
        REQUIRE(messages.insert(message).second);
    }
    REQUIRE(messages.size() == std::size(codes));
}

TEST_CASE("offline render failure messages keep the rejecting subsystem's own code",
          "[timeline][render]") {
    host::TimelineOfflineRenderResult admission;
    admission.code = host::TimelineOfflineRenderCode::BindingRejected;
    admission.admission.code = host::TimelineGraphAdmissionCode::SampleRateMismatch;
    REQUIRE(tools::timeline::detail::offline_render_message(admission).find(std::to_string(
                static_cast<unsigned>(host::TimelineGraphAdmissionCode::SampleRateMismatch))) !=
            std::string::npos);

    host::TimelineOfflineRenderResult transport;
    transport.code = host::TimelineOfflineRenderCode::TransportRejected;
    transport.transport_error = playback::TransportError::NotPrepared;
    REQUIRE(tools::timeline::detail::offline_render_message(transport).find(std::to_string(
                static_cast<unsigned>(playback::TransportError::NotPrepared))) !=
            std::string::npos);
}

TEST_CASE("an unflagged render keeps the length it produced before the tail existed",
          "[timeline][render][tail]") {
    TempDirectory temp;
    const auto source_path = write_source_wav(temp.path());
    const auto json = project_json(source_path);
    const auto implicit_path = temp.path() / "implicit.wav";
    const auto explicit_zero_path = temp.path() / "explicit-zero.wav";

    REQUIRE(tools::timeline::render(json, implicit_path.string()));
    REQUIRE(tools::timeline::render(json, explicit_zero_path.string(), kSampleRate, 0));

    const auto implicit_audio = audio::read_audio_file(implicit_path.string());
    const auto explicit_audio = audio::read_audio_file(explicit_zero_path.string());
    REQUIRE(implicit_audio);
    REQUIRE(explicit_audio);
    REQUIRE(implicit_audio->channels.size() == explicit_audio->channels.size());
    for (std::size_t channel = 0; channel < implicit_audio->channels.size(); ++channel) {
        REQUIRE(implicit_audio->channels[channel] == explicit_audio->channels[channel]);
        REQUIRE(implicit_audio->channels[channel].size() == kFrameCount);
    }
}

TEST_CASE("the render verb's tail lengthens the bounce by exactly the frames it asks for",
          "[timeline][render][tail]") {
    TempDirectory temp;
    const auto source_path = write_source_wav(temp.path());
    const auto json = project_json(source_path);
    const auto untailed_path = temp.path() / "untailed.wav";
    const auto tailed_path = temp.path() / "tailed.wav";
    constexpr std::uint32_t kTailFrames = 1'024;

    REQUIRE(tools::timeline::render(json, untailed_path.string(), kSampleRate, 0));
    const auto tailed_result =
        tools::timeline::render(json, tailed_path.string(), kSampleRate, kTailFrames);
    REQUIRE(tailed_result);

    const auto untailed = audio::read_audio_file(untailed_path.string());
    const auto tailed = audio::read_audio_file(tailed_path.string());
    REQUIRE(untailed);
    REQUIRE(tailed);
    REQUIRE(untailed->channels.size() == tailed->channels.size());
    for (std::size_t channel = 0; channel < tailed->channels.size(); ++channel) {
        const auto& without = untailed->channels[channel];
        const auto& with = tailed->channels[channel];
        REQUIRE(with.size() == without.size() + kTailFrames);
        // The tail is appended to the region, not a re-render of it: every frame
        // the untailed bounce produced survives unchanged at the same index.
        for (std::size_t frame = 0; frame < without.size(); ++frame)
            REQUIRE(with[frame] == without[frame]);
    }

    // The requested tail is reported, so a caller can tell how much of the file
    // is pad without recomputing the region length itself.
    REQUIRE(tailed_result.json.find(R"("tail_frames":1024)") != std::string::npos);
}

TEST_CASE("the render verb's tail is the offline renderer's own tail, bit for bit",
          "[timeline][render][tail]") {
    TempDirectory temp;
    const auto source_path = write_source_wav(temp.path());
    const auto json = project_json(source_path);
    const auto output_path = temp.path() / "rendered.wav";
    constexpr std::uint32_t kTailFrames = 777;

    REQUIRE(tools::timeline::render(json, output_path.string(), kSampleRate, kTailFrames));
    const auto through_cli = audio::read_audio_file(output_path.string());
    REQUIRE(through_cli);

    auto registry = take(make_builtin_timeline_registry());
    auto loaded = take(tools::timeline::detail::load_project(
        tools::timeline::ProjectSource::inline_json(json), registry));
    auto compiled = take(tools::timeline::detail::compile_project(loaded, kSampleRate));
    auto program = compiled->store.read();
    REQUIRE(program);

    host::SignalGraph graph;
    host::TimelineGraphPlaybackBinding binding(graph, compiled->store);
    const auto topology = host::build_device_free_timeline_graph(graph, *program, 2);
    REQUIRE(topology);
    REQUIRE_FALSE(topology.routes.empty());

    host::TimelineOfflineRenderConfig config;
    config.sample_rate = static_cast<double>(kSampleRate);
    config.block_frames = 512;
    config.output_channels = 2;
    config.max_output_frames = tools::timeline::detail::kMaxRenderPcmBytes / (2 * sizeof(float));
    config.maximum_note_events_per_track_per_block =
        host::TimelineGraphBindingConfig{}.maximum_note_events_per_track_per_block;

    host::TimelineOfflineRenderOptions options;
    options.end_tick = covering_tick(*compiled->tempo_map, kFrameCount);
    options.tail_frames = kTailFrames;

    const auto through_library =
        host::render_timeline_offline(graph, binding, *program, topology.routes, config, options);
    REQUIRE(through_library);
    REQUIRE(through_library.tail_frames == kTailFrames);

    REQUIRE(through_cli->channels.size() == through_library.audio.channels.size());
    for (std::size_t channel = 0; channel < through_library.audio.channels.size(); ++channel) {
        const auto& expected = through_library.audio.channels[channel];
        const auto& actual = through_cli->channels[channel];
        REQUIRE(actual.size() == expected.size());
        for (std::size_t frame = 0; frame < expected.size(); ++frame)
            REQUIRE(actual[frame] == expected[frame]);
    }
}

TEST_CASE("a tail that overruns the in-memory render budget is refused, not truncated",
          "[timeline][render][tail]") {
    TempDirectory temp;
    const auto source_path = write_source_wav(temp.path());
    const auto json = project_json(source_path);
    const auto output_path = temp.path() / "oversized-tail.wav";

    const auto result = tools::timeline::render(json, output_path.string(), kSampleRate,
                                                std::numeric_limits<std::uint32_t>::max());
    REQUIRE_FALSE(result);
    // Its own message: a tail that does not fit is a different failure from a
    // sequence that does not fit, and collapsing them hides which one to shorten.
    REQUIRE(result.json.find("sequence plus tail exceeds the in-memory render budget") !=
            std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(output_path));
}

namespace {

std::string bounce_project_json(const std::filesystem::path& source, DeviceKind instrument_kind,
                                std::size_t track_count = 3) {
    auto clip = take(Clip::create_absolute({4}, {0}, kFrameCount, {kSampleRate, 1},
                                           MediaRef{{5}, {0}, kFrameCount}, {}));
    auto audio_track = take(Track::create({3}, "audio", {std::move(clip)}));

    auto notes = take(MidiContent::create({NoteEvent{{8}, {0}, {13'230}, 0xffff, 60, 0}}));
    auto midi = take(Clip::create({7}, {0}, {18'816}, std::move(notes)));
    auto instrument_track = take(Track::create(TrackInput{
        .id = {6},
        .name = "instrument",
        .clips = {std::move(midi)},
        .device_chain = {{
            {9},
            {.position = DeviceChainPosition::PreFader,
             .slot_kind = DeviceSlotKind::EventToAudio,
             .device_kind = instrument_kind,
             .binding_key = std::string(host::kBasicInstrumentBindingKey)},
            std::nullopt,
        }},
    }));
    auto silent_track = take(Track::create({10}, "silence", {}));
    std::vector<Track> tracks{std::move(instrument_track), std::move(silent_track),
                              std::move(audio_track)};
    std::uint64_t next_id = 11;
    while (tracks.size() < track_count)
        tracks.push_back(take(Track::create({next_id++}, "silence", {})));
    auto sequence = take(Sequence::create({2}, "root", std::nullopt,
                                          AbsoluteTimelineDuration{kFrameCount, {kSampleRate, 1}},
                                          std::move(tracks)));

    MediaAsset asset{
        {5},
        "source.wav",
        kFrameCount,
        {kSampleRate, 1},
        file_hash(source),
        AssetStoragePolicy::External,
        {{AssetLocatorKind::ExternalUri, tools::timeline::filesystem_path_to_utf8(source)}},
        {},
        {}};
    auto project =
        take(Project::create(ProjectInput{{1}, "bounce", next_id, {2}, {asset}, {sequence}}));
    auto registry = take(make_builtin_timeline_registry());
    return take(serialize_project(project, registry)).json;
}

audio::AudioFileData read_bounce_wav(const std::filesystem::path& path) {
    auto wav = audio::read_audio_file(tools::timeline::filesystem_path_to_utf8(path));
    REQUIRE(wav);
    return std::move(*wav);
}

#ifdef PULP_CLI_BINARY
void write_bounce_project(const std::filesystem::path& project, const std::filesystem::path& source,
                          DeviceKind instrument_kind = DeviceKind::BuiltIn) {
    std::ofstream stream(project);
    stream << bounce_project_json(source, instrument_kind);
    stream.close();
    REQUIRE(stream);
}
#endif

} // namespace

TEST_CASE("bounce stems align to the independently rendered master and preserve the exact tail",
          "[timeline][render][stems]") {
    TempDirectory temp;
    const auto json = bounce_project_json(write_source_wav(temp.path()), DeviceKind::BuiltIn);
    const auto project = tools::timeline::ProjectSource::inline_json(json);
    const auto full = temp.path() / "full.wav";
    const auto directory = temp.path() / "stems";

    REQUIRE(tools::timeline::render(project, full));
    const tools::timeline::BounceOptions options{
        .tail_frames = 73, .start_tick = 2'940, .end_tick = 17'640, .stems = true};
    REQUIRE(tools::timeline::render(project, directory, options));

    // At the default 120 BPM and 48 kHz, the chosen ticks map to samples 100 and 600.
    constexpr std::size_t start = 100;
    constexpr std::size_t region = 500;
    constexpr std::size_t length = region + 73;
    const auto reference = read_bounce_wav(full);
    const auto master = read_bounce_wav(directory / "master.wav");
    const auto media = read_bounce_wav(directory / "track-3.wav");
    const auto instrument = read_bounce_wav(directory / "track-6.wav");
    const auto silence = read_bounce_wav(directory / "track-10.wav");

    REQUIRE(std::distance(std::filesystem::directory_iterator(directory),
                          std::filesystem::directory_iterator()) == 4);
    for (const auto* wav : {&master, &media, &instrument, &silence}) {
        REQUIRE(wav->sample_rate == kSampleRate);
        REQUIRE(wav->channels.size() == 2);
        for (const auto& channel : wav->channels)
            REQUIRE(channel.size() == length);
    }
    REQUIRE(reference.channels.size() == 2);
    REQUIRE(reference.channels.front().size() >= start + region);
    REQUIRE(std::any_of(instrument.channels[0].begin(), instrument.channels[0].begin() + region,
                        [](float sample) { return std::abs(sample) > 0.001f; }));

    constexpr double kNullFloor = 1e-6; // -120 dBFS peak
    double residual = 0;
    double region_residual = 0;
    for (std::size_t channel = 0; channel < 2; ++channel) {
        for (std::size_t frame = 0; frame < length; ++frame) {
            const auto mixed = static_cast<double>(media.channels[channel][frame]) +
                               instrument.channels[channel][frame] +
                               silence.channels[channel][frame];
            REQUIRE(std::isfinite(mixed));
            REQUIRE(std::isfinite(master.channels[channel][frame]));
            residual = std::max(residual, std::abs(master.channels[channel][frame] - mixed));
            if (frame < region) {
                const auto expected =
                    static_cast<double>(reference.channels[channel][start + frame]);
                region_residual = std::max(region_residual, std::abs(expected - mixed));
            }
        }
    }
    REQUIRE(residual <= kNullFloor);
    REQUIRE(region_residual <= kNullFloor);

    const auto existing = tools::timeline::render(project, directory, options);
    REQUIRE_FALSE(existing);
    REQUIRE(read_bounce_wav(directory / "master.wav").channels == master.channels);
}

TEST_CASE("a tiny late bounce is refused without publishing output", "[timeline][render]") {
    TempDirectory temp;
    const auto json = bounce_project_json(write_source_wav(temp.path()), DeviceKind::BuiltIn);
    const auto project = tools::timeline::ProjectSource::inline_json(json);
    const auto directory = temp.path() / "late-stems";

    const tools::timeline::BounceOptions options{
        .tail_frames = 73, .start_tick = 4'000'000'000, .end_tick = 4'000'002'940, .stems = true};
    const auto result = tools::timeline::render(project, directory, options);
    REQUIRE_FALSE(result);
    REQUIRE(result.json.find("render_work_too_long") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(directory));
}

TEST_CASE("bounce stems publish all forty stereo tracks", "[timeline][render][stems]") {
    TempDirectory temp;
    const auto json = bounce_project_json(write_source_wav(temp.path()), DeviceKind::BuiltIn, 40);
    const auto project = tools::timeline::ProjectSource::inline_json(json);
    const auto directory = temp.path() / "stems";
    const auto result = tools::timeline::render(project, directory, {.stems = true});
    INFO(result.json);
    REQUIRE(result);

    REQUIRE(std::distance(std::filesystem::directory_iterator(directory),
                          std::filesystem::directory_iterator()) == 41);
    const auto master = read_bounce_wav(directory / "master.wav");
    REQUIRE(master.channels.size() == 2);
    REQUIRE(master.num_frames() == kFrameCount);
    for (std::uint64_t id : {3u, 6u, 10u})
        REQUIRE(
            read_bounce_wav(directory / ("track-" + std::to_string(id) + ".wav")).num_frames() ==
            master.num_frames());
    for (std::uint64_t id = 11; id <= 47; ++id) {
        const auto stem = read_bounce_wav(directory / ("track-" + std::to_string(id) + ".wav"));
        REQUIRE(stem.channels.size() == master.channels.size());
        REQUIRE(stem.num_frames() == master.num_frames());
    }
}

#ifdef PULP_TIMELINE_TEST_MCP
TEST_CASE("the typed JavaScript bounce matches the C++ service and built CLI",
          "[timeline][render][stems]") {
    using tools::timeline::filesystem_path_to_utf8;
    TempDirectory temp;
    const auto source = write_source_wav(temp.path());
    const auto project = temp.path() / "project.json";
    write_bounce_project(project, source);
    const auto cpp_directory = temp.path() / "cpp-stems";
    const auto cli_directory = temp.path() / "cli-stems";
    const auto js_directory = temp.path() / "js-stems";

    const auto direct = tools::timeline::render(
        tools::timeline::ProjectSource::file(project), cpp_directory,
        {.tail_frames = 73, .start_tick = 2'940, .end_tick = 17'640, .stems = true});
    INFO(direct.json);
    REQUIRE(direct);

    const auto cli =
        pulp_test_cli::run_pulp({"seq", "render", filesystem_path_to_utf8(project), "--stems",
                                 filesystem_path_to_utf8(cli_directory), "--start-tick", "2940",
                                 "--end-tick", "17640", "--tail", "73"});
    INFO(cli.stderr_output);
    REQUIRE_FALSE(cli.timed_out);
    REQUIRE(cli.exit_code == 0);
    REQUIRE(cli.stderr_output.empty());

    const auto js = pulp::platform::exec(
        PULP_TIMELINE_TEST_PYTHON,
        {PULP_SOURCE_DIR "/core/timeline/tools/test_schema_js_emit.py", "--render-parity",
         PULP_TIMELINE_TEST_NODE, PULP_TIMELINE_TEST_MCP, filesystem_path_to_utf8(project),
         filesystem_path_to_utf8(cpp_directory), filesystem_path_to_utf8(cli_directory),
         filesystem_path_to_utf8(js_directory), direct.json, cli.stdout_output},
        120'000);
    INFO(js.stdout_output);
    INFO(js.stderr_output);
    REQUIRE_FALSE(js.timed_out);
    REQUIRE(js.exit_code == 0);
}
#endif

#ifdef PULP_CLI_BINARY
TEST_CASE("pulp seq render publishes a stem set and rejects external devices on stderr",
          "[cli][render][stems]") {
    using pulp_test_cli::run_pulp;
    TempDirectory temp;
    const auto source = write_source_wav(temp.path());
    const auto project = temp.path() / "project.json";
    const auto directory = temp.path() / "stems";
    write_bounce_project(project, source);

    const auto result = run_pulp({"seq", "render", project.string(), "--stems", directory.string(),
                                  "--start-tick", "2940", "--end-tick", "17640", "--tail", "73"});
    INFO(result.stderr_output);
    REQUIRE_FALSE(result.timed_out);
    REQUIRE(result.exit_code == 0);
    REQUIRE(result.stderr_output.empty());
    REQUIRE(read_bounce_wav(directory / "master.wav").num_frames() == 573);
    REQUIRE(read_bounce_wav(directory / "track-6.wav").num_frames() == 573);

    write_bounce_project(project, source, DeviceKind::External);
    const auto refused_dir = temp.path() / "external";
    const auto refused =
        run_pulp({"seq", "render", project.string(), "--stems", refused_dir.string()});
    INFO(refused.stderr_output);
    REQUIRE_FALSE(refused.timed_out);
    REQUIRE(refused.exit_code == 1);
    REQUIRE(refused.stderr_output.find("unsupported_offline_device") != std::string::npos);
    REQUIRE(refused.stderr_output.find("unsupported device at item 9") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(refused_dir));
}

TEST_CASE("pulp seq render refuses a late bounce without creating the stems directory",
          "[cli][render][stems]") {
    using tools::timeline::filesystem_path_to_utf8;
    TempDirectory temp;
    const auto project = temp.path() / "project.json";
    const auto directory = temp.path() / "late";
    write_bounce_project(project, write_source_wav(temp.path()));

    const auto result =
        pulp_test_cli::run_pulp({"seq", "render", filesystem_path_to_utf8(project), "--stems",
                                 filesystem_path_to_utf8(directory), "--start-tick", "4000000000",
                                 "--end-tick", "4000002940", "--tail", "73"});
    INFO(result.stderr_output);
    REQUIRE_FALSE(result.timed_out);
    REQUIRE(result.exit_code == 1);
    CHECK(result.stdout_output.empty());
    const auto receipt = parse_json(result.stderr_output);
    REQUIRE(receipt);
    const auto* error = receipt.value()->root().find("error");
    REQUIRE(error);
    const auto* stage = error->find("stage");
    REQUIRE(stage);
    CHECK(stage->kind == JsonValue::Kind::String);
    CHECK(stage->scalar == "render_work_too_long");
    CHECK_FALSE(std::filesystem::exists(directory));
}
#endif
