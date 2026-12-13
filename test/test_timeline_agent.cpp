#include "support/fixture_root.hpp"

#include <pulp/audio/audio_file.hpp>
#include <pulp/audio/format_registry.hpp>
#include <pulp/runtime/crypto.hpp>
#include <pulp/timeline/command.hpp>
#include <pulp/timeline/model.hpp>
#include <pulp/timeline/schema_registry.hpp>
#include <pulp/timeline/serialize.hpp>
#include <pulp/tools/timeline/agent.hpp>
#include <pulp/tools/timeline/writer_profile.hpp>

#include "support/unique_temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#if defined(__linux__)
#include "linux_posix_acl_test_helpers.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

using Catch::Matchers::WithinAbs;
using namespace pulp;
using namespace pulp::timeline;

namespace {

template <typename T, typename E> T take(runtime::Result<T, E> result) {
    REQUIRE(result);
    return std::move(result).value();
}

// The clock source is injectable so equal readings exercise the same allocation path as
// ordinary callers. The shared allocator supplies uniqueness independently of the reading.
class TempDirectory {
  public:
    TempDirectory() : TempDirectory(std::chrono::steady_clock::now) {}

    template <typename Now>
    explicit TempDirectory(Now now)
        : path_(pulp::test::make_unique_temp_dir(
              "pulp-timeline-agent-" + std::to_string(now().time_since_epoch().count()))) {}

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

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

ContentHash file_hash(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    REQUIRE(stream);
    const std::string bytes{std::istreambuf_iterator<char>(stream),
                            std::istreambuf_iterator<char>()};
    auto hash = ContentHash::from_hex(runtime::sha256_hex(bytes));
    REQUIRE(hash);
    return *hash;
}

void write_text_file(const std::filesystem::path& path, std::string_view text) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    REQUIRE(stream);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    REQUIRE(stream.good());
}

void write_wav_file_native(const std::filesystem::path& path, const audio::AudioFileData& audio) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    REQUIRE(stream);
    REQUIRE(audio::write_wav_stream(stream, audio, audio::WavBitDepth::Float32));
    stream.close();
    REQUIRE(stream.good());
}

void require_no_render_temporaries(const std::filesystem::path& directory,
                                   const std::filesystem::path& destination) {
    const auto prefix = destination.filename().string() + ".tmp.";
    for (const auto& entry : std::filesystem::directory_iterator(directory))
        REQUIRE_FALSE(entry.path().filename().string().starts_with(prefix));
}

std::string project_json(const std::filesystem::path& source, std::uint64_t frame_count = 32,
                         ContentHash content_hash = {}, bool include_duration = true,
                         std::vector<AssetLocator> locators = {},
                         timebase::RationalRate source_rate = {48'000, 1}) {
    auto clip = take(Clip::create_absolute({4}, {0}, frame_count, source_rate,
                                           MediaRef{{5}, {0}, frame_count}, {.gain_linear = 1.0f}));
    auto track = take(Track::create({3}, "audio", {clip}));
    auto sequence = take(Sequence::create(
        {2}, "root", std::nullopt,
        include_duration ? std::optional<AbsoluteTimelineDuration>{AbsoluteTimelineDuration{
                               frame_count, source_rate}}
                         : std::nullopt,
        {track}));
    if (locators.empty())
        locators.push_back(
            {AssetLocatorKind::ExternalUri, tools::timeline::filesystem_path_to_utf8(source)});
    MediaAsset asset{{5},
                     "source.wav",
                     frame_count,
                     source_rate,
                     content_hash.valid() ? content_hash : file_hash(source),
                     AssetStoragePolicy::External,
                     std::move(locators),
                     {},
                     {}};
    auto project = take(Project::create(ProjectInput{{1}, "agent", 6, {2}, {asset}, {sequence}}));
    auto registry = take(make_builtin_timeline_registry());
    return take(serialize_project(project, registry)).json;
}

// A project JSON carrying a locator hint the MODEL refuses to construct.
//
// Project::create rejects a rooted or parent-traversing package-relative hint
// outright, so such a document cannot be built through the model API at all --
// which is the point of that guard. A hostile project still has to be testable
// though, and in reality it arrives as bytes on disk rather than through our
// own constructors. So build a valid document around a benign placeholder and
// substitute the hostile hint into the serialized text.
std::string project_json_with_raw_hint(const std::filesystem::path& source,
                                       std::string_view hostile_hint) {
    constexpr std::string_view kPlaceholder = "pulp-test-placeholder-hint";
    std::string json = project_json(source, 32, file_hash(source), true,
                                    {{AssetLocatorKind::PackageRelative, std::string(kPlaceholder)}});
    // JSON-escape backslashes; the hostile hints deliberately include them.
    std::string escaped;
    for (char c : hostile_hint) {
        if (c == '\\' || c == '"')
            escaped.push_back('\\');
        escaped.push_back(c);
    }
    const auto at = json.find(kPlaceholder);
    REQUIRE(at != std::string::npos);
    json.replace(at, kPlaceholder.size(), escaped);
    return json;
}

std::string empty_project_json(std::uint64_t frame_count = 32) {
    auto sequence = take(Sequence::create({2}, "root", std::nullopt,
                                          AbsoluteTimelineDuration{frame_count, {48'000, 1}}, {}));
    auto project = take(Project::create(ProjectInput{{1}, "empty", 3, {2}, {}, {sequence}}));
    auto registry = take(make_builtin_timeline_registry());
    return take(serialize_project(project, registry)).json;
}

std::string project_to_json(const Project& project) {
    auto registry = take(make_builtin_timeline_registry());
    return take(serialize_project(project, registry)).json;
}

std::string gain_command(std::uint32_t replacement_bits) {
    return R"([{"data":{"clip_id":"4","expected":{"fade_in_duration":"0","fade_out_duration":"0","gain_linear_bits":"1065353216"},"replacement":{"fade_in_duration":"0","fade_out_duration":"0","gain_linear_bits":")" +
           std::to_string(replacement_bits) +
           R"("},"sequence_id":"2","track_id":"3"},"type_name":"pulp.timeline.command.set_clip_playback_properties","version":1}])";
}

std::string dynamics_command(std::string_view expected, std::string_view replacement) {
    return std::string(R"([{"data":{"expected":)") + std::string(expected) +
           R"(,"replacement":)" + std::string(replacement) +
           R"(,"sequence_id":"2"},"type_name":"pulp.timeline.command.set_dynamics_lane","version":1}])";
}

std::string midi_clip_project_json() {
    auto content = take(MidiContent::create({{{6}, {0}, {96}, 0xffff, 60, 0}}));
    auto clip = take(Clip::create({4}, {0}, {960}, std::move(content)));
    auto track = take(Track::create({3}, "track", {clip}));
    auto sequence = take(Sequence::create({2}, "root", timebase::TickDuration{960}, {track}));
    auto project = take(Project::create(ProjectInput{{1}, "midi", 20, {2}, {}, {sequence}}));
    return project_to_json(project);
}

std::string region_project_json() {
    auto clip = take(Clip::create({4}, {0}, {960}, EmptyContent{}));
    auto track = take(Track::create({3}, "track", {clip}));
    auto sequence = take(Sequence::create(
        {2}, "root", timebase::TickDuration{960}, {}, {track}, {},
        {SequenceRegion{{15}, "section", timebase::TickPosition{0}, timebase::TickDuration{480},
                        {}, SectionRole::Verse}}));
    auto project = take(Project::create(ProjectInput{{1}, "sections", 20, {2}, {}, {sequence}}));
    return project_to_json(project);
}

std::string modulation_project_json() {
    auto clip = take(Clip::create({4}, {0}, {960}, EmptyContent{}));
    TrackInput input;
    input.id = {3};
    input.name = "track";
    input.clips = {clip};
    input.macros = {MacroControl{{16}, "brightness", 0.5f}};
    auto track = take(Track::create(std::move(input)));
    auto sequence = take(Sequence::create({2}, "root", timebase::TickDuration{960}, {}, {track}));
    auto project = take(Project::create(ProjectInput{{1}, "modulation", 20, {2}, {}, {sequence}}));
    return project_to_json(project);
}

// A source and the route that already reads it, so a rewiring command has
// something to gate on rather than something to create first.
std::string modulation_route_project_json() {
    auto clip = take(Clip::create({4}, {0}, {960}, EmptyContent{}));
    TrackInput input;
    input.id = {3};
    input.name = "track";
    input.clips = {clip};
    input.macros = {MacroControl{{16}, "brightness", 0.5f}};
    input.modulators = {Modulator{{17}, ModulatorKind::Lfo, "wobble"}};
    input.modulation_routes = {ModulationRoute{{18},
                                               {{17}, ModulationSourceKind::Modulator},
                                               TrackMixerTarget{TrackMixerParameter::Gain},
                                               0.5f,
                                               true}};
    auto track = take(Track::create(std::move(input)));
    auto sequence = take(Sequence::create({2}, "root", timebase::TickDuration{960}, {}, {track}));
    auto project = take(Project::create(ProjectInput{{1}, "routes", 20, {2}, {}, {sequence}}));
    return project_to_json(project);
}

std::string project_from_result(const std::string& json) {
    auto parsed = take(parse_json(json));
    const auto* project = parsed->root().find("project");
    REQUIRE(project != nullptr);
    return std::string(parsed->raw(*project));
}

std::size_t count_occurrences(std::string_view text, std::string_view needle) {
    std::size_t count = 0;
    for (std::size_t offset = 0; (offset = text.find(needle, offset)) != std::string_view::npos;
         offset += needle.size())
        ++count;
    return count;
}

} // namespace

TEST_CASE("timeline agent temp directories made in the same clock tick are not shared",
          "[timeline-agent][temp-dir]") {
    int clock_calls = 0;
    const auto frozen_now = [&] {
        ++clock_calls;
        return std::chrono::steady_clock::time_point{std::chrono::steady_clock::duration{42}};
    };
    const TempDirectory first(frozen_now);
    const TempDirectory second(frozen_now);
    REQUIRE(clock_calls == 2);
    CHECK(first.path() != second.path());
    CHECK(std::filesystem::is_directory(first.path()));
    CHECK(std::filesystem::is_directory(second.path()));
}

TEST_CASE("timeline agent temp directories are never shared between concurrent callers",
          "[timeline-agent][temp-dir]") {
    // Keep every directory alive until all workers finish. A frozen clock makes collisions
    // independent of scheduling, so workers need no start barrier.
    constexpr int kThreads = 8;
    constexpr int kPerThread = 50;
    std::vector<std::vector<std::unique_ptr<TempDirectory>>> held(kThreads);
    std::vector<int> failures(kThreads);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    // Joins whatever was started if a later construction throws, so unwinding
    // never destroys a joinable thread.
    struct JoinAll {
        std::vector<std::thread>& threads;
        ~JoinAll() {
            for (auto& thread : threads)
                if (thread.joinable())
                    thread.join();
        }
    } join_all{workers};
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < kPerThread; ++i) {
                try {
                    held[t].push_back(std::make_unique<TempDirectory>([] {
                        return std::chrono::steady_clock::time_point{
                            std::chrono::steady_clock::duration{42}};
                    }));
                } catch (const std::exception&) {
                    ++failures[t];
                }
            }
        });
    }
    for (auto& worker : workers)
        worker.join();

    std::set<std::filesystem::path> distinct;
    for (const auto& dirs : held)
        for (const auto& dir : dirs)
            distinct.insert(dir->path());
    for (const auto failure_count : failures)
        CHECK(failure_count == 0);
    CHECK(distinct.size() == static_cast<std::size_t>(kThreads * kPerThread));
}

TEST_CASE("timeline agent applies typed commands and renders the resulting project") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    const auto original_project = project_json(source_path);

    const auto opened = tools::timeline::project_open(original_project);
    REQUIRE(opened);
    REQUIRE(project_from_result(opened.json) == original_project);
    REQUIRE(tools::timeline::validate(original_project));

    const auto explained = tools::timeline::explain(original_project);
    REQUIRE(explained);
    REQUIRE(explained.json.find(R"("audio_regions":1)") != std::string::npos);
    REQUIRE(explained.json.find(R"("clip_ids":["4"])") != std::string::npos);
    REQUIRE(explained.json.find(R"("pdc_offset_samples":null)") != std::string::npos);
    // Replay honesty is reported per track and aggregated for the render, so a
    // caller can see which parts of it are bit-reproducible.
    REQUIRE(explained.json.find(R"("production_mode":"synchronous")") != std::string::npos);
    REQUIRE(explained.json.find(R"("reproducibility":"deterministic","track_id")") !=
            std::string::npos);
    REQUIRE(explained.json.find(R"("reproducibility":"deterministic","sequence_id")") !=
            std::string::npos);

    const auto changed = tools::timeline::command_apply(
        original_project, gain_command(1'056'964'608), tools::timeline::editor_writer_profile());
    REQUIRE(changed);
    REQUIRE(changed.json.find(R"("revision":"1")") != std::string::npos);
    const auto changed_project = project_from_result(changed.json);

    const auto original_path = temp.path() / "original.wav";
    const auto changed_path = temp.path() / "changed.wav";
    REQUIRE(tools::timeline::render(original_project, original_path.string()));
    REQUIRE(tools::timeline::render(changed_project, changed_path.string()));

    const auto original_audio = audio::read_audio_file(original_path.string());
    const auto changed_audio = audio::read_audio_file(changed_path.string());
    REQUIRE(original_audio);
    REQUIRE(changed_audio);
    REQUIRE(original_audio->num_frames() == 32);
    REQUIRE(changed_audio->num_frames() == 32);
    REQUIRE_THAT(original_audio->channels[0][0], WithinAbs(0.75f, 1e-7f));
    REQUIRE_THAT(changed_audio->channels[0][0], WithinAbs(0.375f, 1e-7f));
}

TEST_CASE("timeline agent authors a dynamics lane and hands back a document that still carries it") {
    const auto json = empty_project_json();
    // The apply and the serialization that returns its result are one call, so a
    // lane the encoder dropped would read as a successful edit that silently did
    // nothing. Asserting the returned document is what distinguishes the two.
    const auto quiet = R"([{"intensity_bits":"1050253722","interpolation":"continuous","position":"0"}])";
    const auto loud =
        R"([{"intensity_bits":"1050253722","interpolation":"continuous","position":"0"},{"intensity_bits":"1062836634","interpolation":"hold","position":"1920"}])";

    const auto authored = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(json), dynamics_command("[]", quiet),
        tools::timeline::editor_writer_profile());
    REQUIRE(authored);
    const auto authored_project = project_from_result(authored.json);
    // 0.3f has no exact decimal form, so a writer that round-tripped the
    // intensity through text rather than its bit pattern would come back with a
    // different number here.
    REQUIRE(authored_project.find(R"("dynamics_lane":[{"intensity_bits":"1050253722")") !=
            std::string::npos);
    // The returned document is a document, not just a response: it reopens and
    // validates, which is what makes the edit reachable by the next call.
    REQUIRE(tools::timeline::validate(authored_project));
    REQUIRE(project_from_result(tools::timeline::project_open(authored_project).json) ==
            authored_project);

    // A second edit expects what the first one wrote, so the exact-value gate is
    // exercised across two separate calls rather than inside one.
    const auto extended = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(authored_project),
        dynamics_command(quiet, loud), tools::timeline::editor_writer_profile());
    REQUIRE(extended);
    REQUIRE(project_from_result(extended.json).find(R"("interpolation":"hold","position":"1920")") !=
            std::string::npos);

    // The same edit replayed against the document it already changed is refused
    // rather than applied twice, because its expectation no longer holds.
    const auto stale = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(authored_project),
        dynamics_command("[]", quiet), tools::timeline::editor_writer_profile());
    REQUIRE_FALSE(stale);
}

TEST_CASE("timeline agent authors an expression lane and hands back a document that carries it") {
    const auto json = midi_clip_project_json();
    // command_apply serializes the project it produced, so a lane the encoder
    // dropped would read as a successful edit that changed nothing. The
    // assertion is on the returned document rather than on the exit code.
    const auto insert =
        R"([{"data":{"clip_id":"4","lane":{"bank":0,"channel":0,"group":0,"id":"20","index":74,)"
        R"("points":[{"id":"21","position_ticks":"0","value":0}],"status":11},)"
        R"("sequence_id":"2","track_id":"3"},)"
        R"("type_name":"pulp.timeline.command.insert_midi_expression_lane","version":1}])";
    const auto authored = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(json), insert,
        tools::timeline::editor_writer_profile());
    REQUIRE(authored);
    const auto authored_project = project_from_result(authored.json);
    REQUIRE(authored_project.find(R"("id":"20","index":74)") != std::string::npos);
    // The returned document is a document, not just a response: it reopens and
    // validates, which is what makes the edit reachable by the next call.
    REQUIRE(tools::timeline::validate(authored_project));
    REQUIRE(project_from_result(tools::timeline::project_open(authored_project).json) ==
            authored_project);

    // A point edit whose expectation is exactly what the insert wrote, so the
    // gate is exercised across two separate calls rather than inside one.
    const auto edit =
        R"([{"data":{"clip_id":"4","expected":[{"id":"21","position_ticks":"0","value":0}],)"
        R"("lane_id":"20","replacement":[{"id":"21","position_ticks":"0","value":8192}],)"
        R"("sequence_id":"2","track_id":"3"},)"
        R"("type_name":"pulp.timeline.command.set_midi_expression_lane_points","version":1}])";
    const auto edited = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(authored_project), edit,
        tools::timeline::editor_writer_profile());
    REQUIRE(edited);
    REQUIRE(project_from_result(edited.json).find(R"("value":8192)") != std::string::npos);

    // Replaying the insert against the document it already changed is refused
    // by the identity rules rather than applied a second time.
    const auto replayed = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(authored_project), insert,
        tools::timeline::editor_writer_profile());
    REQUIRE_FALSE(replayed);
}

TEST_CASE("timeline agent authors a modulation source and moves a macro it already holds") {
    // command_apply serializes the project it produced, so a collection the
    // encoder does not carry would read as a successful edit that changed
    // nothing. Every assertion below is on the returned document.
    const auto authored = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(modulation_project_json()),
        R"([{"data":{"modulator":{"data":{"id":"20","kind":"envelope","name":"attack"},)"
        R"("type_name":"pulp.timeline.modulator","version":1},"sequence_id":"2",)"
        R"("track_id":"3"},"type_name":"pulp.timeline.command.insert_modulator",)"
        R"("version":1}])",
        tools::timeline::editor_writer_profile());
    REQUIRE(authored);
    const auto authored_project = project_from_result(authored.json);
    REQUIRE(authored_project.find(R"("kind":"envelope")") != std::string::npos);
    // The returned document is a document, not just a response: it reopens and
    // validates, which is what makes the edit reachable by the next call.
    REQUIRE(tools::timeline::validate(authored_project));
    REQUIRE(project_from_result(tools::timeline::project_open(authored_project).json) ==
            authored_project);

    // 1056964608 and 1048576000 are the IEEE-754 bit patterns of 0.5 and 0.25,
    // the spelling the macro document schema uses for the field this gates.
    const std::string move = R"([{"data":{"expected_bits":"1056964608","macro_id":"16",)"
                             R"("replacement_bits":"1048576000","sequence_id":"2","track_id":"3"},)"
                             R"("type_name":"pulp.timeline.command.set_macro_value","version":1}])";
    const auto moved = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(authored_project), move,
        tools::timeline::editor_writer_profile());
    REQUIRE(moved);
    const auto moved_project = project_from_result(moved.json);
    REQUIRE(moved_project.find(R"("value_bits":"1048576000")") != std::string::npos);
    REQUIRE(tools::timeline::validate(moved_project));

    // Replaying the move against the document it already changed is refused by
    // its own gate rather than applied a second time.
    const auto replayed =
        tools::timeline::command_apply(tools::timeline::ProjectSource::inline_json(moved_project),
                                       move, tools::timeline::editor_writer_profile());
    REQUIRE_FALSE(replayed);
}

TEST_CASE("timeline agent authors a route and rewires one it already holds") {
    // command_apply serializes the project it produced, so a collection the
    // encoder does not carry would read as a successful edit that changed
    // nothing. Every assertion below is on the returned document. 1036831949 is
    // the IEEE-754 bit pattern of 0.1, the depth a decimal wire spelling would
    // round away.
    const auto authored = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(modulation_route_project_json()),
        R"([{"data":{"route":{"data":{"depth_bits":"1036831949","enabled":false,"id":"20",)"
        R"("source_id":"16","source_kind":"macro","target":{"data":{"parameter":"pan"},)"
        R"("type_name":"pulp.timeline.automation_target.track_mixer","version":1}},)"
        R"("type_name":"pulp.timeline.modulation_route","version":1},"sequence_id":"2",)"
        R"("track_id":"3"},"type_name":"pulp.timeline.command.insert_modulation_route",)"
        R"("version":1}])",
        tools::timeline::editor_writer_profile());
    REQUIRE(authored);
    const auto authored_project = project_from_result(authored.json);
    REQUIRE(authored_project.find(R"("depth_bits":"1036831949")") != std::string::npos);
    // The bypass survives the round trip, so a route authored silent comes back
    // silent rather than live.
    REQUIRE(authored_project.find(R"("enabled":false)") != std::string::npos);
    // The returned document is a document, not just a response: it reopens and
    // validates, which is what makes the edit reachable by the next call.
    REQUIRE(tools::timeline::validate(authored_project));
    REQUIRE(project_from_result(tools::timeline::project_open(authored_project).json) ==
            authored_project);

    // 1056964608 and 3212836864 are the bit patterns of 0.5 and -1.0.
    const std::string rewire =
        R"([{"data":{"expected":{"data":{"depth_bits":"1056964608","enabled":true,"id":"18",)"
        R"("source_id":"17","source_kind":"modulator","target":{"data":{"parameter":"gain"},)"
        R"("type_name":"pulp.timeline.automation_target.track_mixer","version":1}},)"
        R"("type_name":"pulp.timeline.modulation_route","version":1},"replacement":{"data":)"
        R"({"depth_bits":"3212836864","enabled":true,"id":"18","source_id":"16",)"
        R"("source_kind":"macro","target":{"data":{"parameter":"gain"},)"
        R"("type_name":"pulp.timeline.automation_target.track_mixer","version":1}},)"
        R"("type_name":"pulp.timeline.modulation_route","version":1},"route_id":"18",)"
        R"("sequence_id":"2","track_id":"3"},)"
        R"("type_name":"pulp.timeline.command.set_modulation_route","version":1}])";
    const auto rewired = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(authored_project), rewire,
        tools::timeline::editor_writer_profile());
    REQUIRE(rewired);
    const auto rewired_project = project_from_result(rewired.json);
    REQUIRE(rewired_project.find(R"("depth_bits":"3212836864")") != std::string::npos);
    REQUIRE(tools::timeline::validate(rewired_project));

    // Replaying the rewire against the document it already changed is refused
    // by its own gate rather than applied a second time.
    const auto replayed =
        tools::timeline::command_apply(tools::timeline::ProjectSource::inline_json(rewired_project),
                                       rewire, tools::timeline::editor_writer_profile());
    REQUIRE_FALSE(replayed);
}

TEST_CASE("timeline agent retunes a document and corrects a section role in place") {
    // command_apply serializes the project it produced, so a member the encoder
    // does not carry would read as a successful edit that changed nothing. Both
    // assertions below are on the returned document, not on the exit code.
    const auto retuned = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(region_project_json()),
        R"([{"data":{"replacement":{"keyboard_map_content":null,)"
        R"("reference_pitch_millihertz":432000,"scale_content":null,)"
        R"("system":"equal_temperament"}},)"
        R"("type_name":"pulp.timeline.command.set_project_tuning","version":1}])",
        tools::timeline::editor_writer_profile());
    REQUIRE(retuned);
    const auto retuned_project = project_from_result(retuned.json);
    REQUIRE(retuned_project.find(R"("reference_pitch_millihertz":432000)") != std::string::npos);
    // The returned document is a document, not just a response: it reopens and
    // validates, which is what makes the edit reachable by the next call.
    REQUIRE(tools::timeline::validate(retuned_project));
    REQUIRE(project_from_result(tools::timeline::project_open(retuned_project).json) ==
            retuned_project);

    const auto region_envelope = [](std::string_view role) {
        return std::string(R"({"data":{"duration":"480","id":"15","name":"section",)"
                           R"("position":"0","role":)") +
               std::string(role) + R"(},"type_name":"pulp.timeline.region","version":1})";
    };
    const auto corrected = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(retuned_project),
        R"([{"data":{"expected":)" + region_envelope(R"("verse")") + R"(,"replacement":)" +
            region_envelope(R"("chorus")") +
            R"(,"sequence_id":"2"},"type_name":"pulp.timeline.command.set_region","version":1}])",
        tools::timeline::editor_writer_profile());
    REQUIRE(corrected);
    const auto corrected_project = project_from_result(corrected.json);
    REQUIRE(corrected_project.find(R"("role":"chorus")") != std::string::npos);
    REQUIRE(tools::timeline::validate(corrected_project));

    // Replaying the correction against the document it already changed is
    // refused by its own gate rather than applied a second time.
    const auto replayed = tools::timeline::command_apply(
        tools::timeline::ProjectSource::inline_json(corrected_project),
        R"([{"data":{"expected":)" + region_envelope(R"("verse")") + R"(,"replacement":)" +
            region_envelope(R"("chorus")") +
            R"(,"sequence_id":"2"},"type_name":"pulp.timeline.command.set_region","version":1}])",
        tools::timeline::editor_writer_profile());
    REQUIRE_FALSE(replayed);
}

TEST_CASE("timeline agent accepts explicit inline and file project sources") {
    const auto json = empty_project_json();
    const auto inline_source = tools::timeline::ProjectSource::inline_json(json);
    REQUIRE(tools::timeline::validate(inline_source));

    TempDirectory temp;
    const auto project_path = temp.path() / "project.json";
    write_text_file(project_path, json);
    const auto file_source = tools::timeline::ProjectSource::file(project_path);
    REQUIRE(file_source.kind() == tools::timeline::ProjectSourceKind::File);
    REQUIRE(file_source.file_path() == project_path);
    REQUIRE(tools::timeline::validate(file_source));

    const auto unicode_project_path = temp.path() / tools::timeline::filesystem_path_from_utf8(
                                                        "proyecto-\xE9\x9F\xB3-\xCE\xA9.json");
    write_text_file(unicode_project_path, json);
    REQUIRE(tools::timeline::validate(tools::timeline::ProjectSource::auto_detect(
        tools::timeline::filesystem_path_to_utf8(unicode_project_path))));

#ifdef _WIN32
    const std::filesystem::path native_path{L"C:\\timeline-\u03a9\\project.json"};
#else
    const std::filesystem::path native_path{"/tmp/timeline-\xCE\xA9/project.json"};
#endif
    REQUIRE(tools::timeline::ProjectSource::file(native_path).file_path() == native_path);
    REQUIRE(tools::timeline::filesystem_path_from_utf8(
                tools::timeline::filesystem_path_to_utf8(native_path)) == native_path);

    const auto wrong_kind =
        tools::timeline::ProjectSource::file(std::filesystem::path{"{\"not\":\"a path\"}"});
    const auto rejected = tools::timeline::validate(wrong_kind);
    REQUIRE_FALSE(rejected);
    REQUIRE(rejected.json.find(R"("stage":"open")") != std::string::npos);
}

#ifndef _WIN32
TEST_CASE("timeline agent rejects native paths that cannot be represented in JSON") {
    const std::filesystem::path invalid_native_path{std::string("timeline-\xFF.json")};
    REQUIRE_THROWS_AS(tools::timeline::filesystem_path_to_utf8(invalid_native_path),
                      std::invalid_argument);

    const auto rejected =
        tools::timeline::validate(tools::timeline::ProjectSource::file(invalid_native_path));
    REQUIRE_FALSE(rejected);
    REQUIRE(parse_json(rejected.json));
    REQUIRE(rejected.json.find(R"("path":)") == std::string::npos);
}
#endif

TEST_CASE("timeline agent preserves native non-ASCII render and UTF-8 asset paths") {
    TempDirectory temp;
    const auto unicode_directory =
        temp.path() / tools::timeline::filesystem_path_from_utf8("m\xC3\xBAsica-\xCE\xA9");
    REQUIRE(std::filesystem::create_directories(unicode_directory));
    const auto source_path =
        unicode_directory / tools::timeline::filesystem_path_from_utf8("fuente-\xE9\x9F\xB3.wav");
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.5f)};
    write_wav_file_native(source_path, source);

    const auto output_path = unicode_directory / tools::timeline::filesystem_path_from_utf8(
                                                     "salida-\xE6\xB8\xB2\xE6\x9F\x93.wav");
    const auto rendered = tools::timeline::render(project_json(source_path), output_path);
    REQUIRE(rendered);
    REQUIRE(std::filesystem::is_regular_file(output_path));
    REQUIRE(rendered.json.find(pulp::timeline::quote_json_string(
                tools::timeline::filesystem_path_to_utf8(output_path))) != std::string::npos);
}

TEST_CASE("timeline agent render constructs every output channel") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f), std::vector<float>(32, -0.25f)};
    const auto source_path = temp.path() / "stereo.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));

    const auto output_path = temp.path() / "rendered.wav";
    REQUIRE(tools::timeline::render(project_json(source_path), output_path.string()));
#ifndef _WIN32
    REQUIRE(std::filesystem::status(output_path).permissions() ==
            (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
#endif
    const auto rendered = audio::read_audio_file(output_path.string());
    REQUIRE(rendered);
    REQUIRE(rendered->channels.size() == 2);
    REQUIRE(rendered->num_frames() == 32);
    REQUIRE_THAT(rendered->channels[0][0], WithinAbs(0.75f, 1e-7f));
    REQUIRE_THAT(rendered->channels[1][0], WithinAbs(-0.25f, 1e-7f));
}

TEST_CASE("timeline agent atomically publishes rendered WAV files") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    const auto project = project_json(source_path);

    const auto output_path = temp.path() / "output.wav";
    write_text_file(output_path, "existing destination");
#ifndef _WIN32
    const auto preserved_permissions = std::filesystem::perms::none;
    std::error_code permission_error;
    std::filesystem::permissions(output_path, preserved_permissions,
                                 std::filesystem::perm_options::replace, permission_error);
    REQUIRE_FALSE(permission_error);
#endif

    REQUIRE(tools::timeline::render(project, output_path.string()));
#ifndef _WIN32
    REQUIRE((std::filesystem::status(output_path).permissions() & std::filesystem::perms::all) ==
            preserved_permissions);
    std::filesystem::permissions(
        output_path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace, permission_error);
    REQUIRE_FALSE(permission_error);
#endif
    const auto rendered = audio::read_audio_file(output_path.string());
    REQUIRE(rendered);
    REQUIRE_THAT(rendered->channels[0][0], WithinAbs(0.75f, 1e-7f));
    require_no_render_temporaries(temp.path(), output_path);

    const auto blocked_path = temp.path() / "blocked.wav";
    REQUIRE(std::filesystem::create_directory(blocked_path));
    write_text_file(blocked_path / "sentinel", "preserve me");
    const auto failed = tools::timeline::render(project, blocked_path.string());
    REQUIRE_FALSE(failed);
    REQUIRE(std::filesystem::is_directory(blocked_path));
    REQUIRE(std::filesystem::is_regular_file(blocked_path / "sentinel"));
    require_no_render_temporaries(temp.path(), blocked_path);
}

#if defined(__linux__)
TEST_CASE("timeline agent atomic render preserves a Linux POSIX ACL") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));

    const auto output_path = temp.path() / "output.wav";
    write_text_file(output_path, "existing destination");
    const auto acl_result = linux_acl_test::install(output_path);
    if (acl_result == linux_acl_test::InstallResult::Unsupported)
        SKIP("temporary filesystem does not support POSIX ACLs");
    REQUIRE(acl_result == linux_acl_test::InstallResult::Installed);
    const auto expected_acl = linux_acl_test::read(output_path);
    REQUIRE(expected_acl);

    REQUIRE(tools::timeline::render(project_json(source_path), output_path.string()));
    REQUIRE(linux_acl_test::read(output_path) == expected_acl);
    require_no_render_temporaries(temp.path(), output_path);
}
#endif

TEST_CASE("timeline agent schema and errors are typed and fail closed") {
    const auto schema = tools::timeline::schema();
    REQUIRE(schema);
    REQUIRE(count_occurrences(schema.json, R"("x-pulp-domain":"Command")") ==
            std::variant_size_v<Command>);

    const auto unknown = tools::timeline::command_apply(
        empty_project_json(),
        R"([{"data":{},"type_name":"pulp.timeline.command.unknown","version":1}])",
        tools::timeline::editor_writer_profile());
    REQUIRE_FALSE(unknown);
    REQUIRE(unknown.exit_code == 2);
    REQUIRE(unknown.json.find(R"("stage":"apply")") != std::string::npos);

    const auto invalid_rate = tools::timeline::explain(R"({})", 0);
    REQUIRE_FALSE(invalid_rate);
    REQUIRE(invalid_rate.exit_code == 2);
    REQUIRE(invalid_rate.json.find(R"("stage":"explain")") != std::string::npos);
    REQUIRE(tools::timeline::explain(empty_project_json(), 768'000));
    const auto excessive_rate = tools::timeline::explain(empty_project_json(), 768'001);
    REQUIRE_FALSE(excessive_rate);
    REQUIRE(excessive_rate.exit_code == 2);
    REQUIRE(excessive_rate.json.find("768000") != std::string::npos);

    TempDirectory temp;
    const auto oversized = tools::timeline::render(empty_project_json(200'000'000),
                                                   (temp.path() / "large.wav").string());
    REQUIRE_FALSE(oversized);
    REQUIRE(oversized.json.find("in-memory render budget") != std::string::npos);
}

TEST_CASE("timeline agent refuses media whose bytes do not match its durable identity") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    const auto project = project_json(source_path);

    source.channels[0][0] = 0.25f;
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    const auto result = tools::timeline::render(project, (temp.path() / "output.wav").string());
    REQUIRE_FALSE(result);
    REQUIRE(result.json.find(R"("stage":"render")") != std::string::npos);
}

TEST_CASE("timeline agent does not load offline media from non-root sequences") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));

    auto clip = take(Clip::create_absolute({4}, {0}, 32, {48'000, 1}, MediaRef{{5}, {0}, 32},
                                           {.gain_linear = 1.0f}));
    auto track = take(Track::create({3}, "audio", {std::move(clip)}));
    auto sequence = take(Sequence::create(
        {2}, "root", std::nullopt, AbsoluteTimelineDuration{32, {48'000, 1}}, {std::move(track)}));
    MediaAsset reachable{{5},
                         "source.wav",
                         32,
                         {48'000, 1},
                         file_hash(source_path),
                         AssetStoragePolicy::External,
                         {{AssetLocatorKind::ExternalUri, source_path.string()}},
                         {},
                         {}};
    auto offline_hash = ContentHash::from_hex(runtime::sha256_hex("unreachable-offline-media"));
    REQUIRE(offline_hash);
    MediaAsset unreachable{
        {6}, "offline.wav", 64, {48'000, 1}, *offline_hash, AssetStoragePolicy::External, {}, {},
        {}};
    auto offline_clip = take(Clip::create_absolute({9}, {0}, 64, {48'000, 1},
                                                   MediaRef{{6}, {0}, 64}, {.gain_linear = 1.0f}));
    auto offline_track = take(Track::create({10}, "offline", {std::move(offline_clip)}));
    auto offline_sequence = take(Sequence::create({8}, "not selected", std::nullopt,
                                                  AbsoluteTimelineDuration{64, {48'000, 1}},
                                                  {std::move(offline_track)}));
    auto project =
        take(Project::create(ProjectInput{{1},
                                          "offline",
                                          11,
                                          {2},
                                          {std::move(reachable), std::move(unreachable)},
                                          {std::move(sequence), std::move(offline_sequence)}}));

    const auto json = project_to_json(project);
    REQUIRE(tools::timeline::explain(json));
    const auto output_path = temp.path() / "output.wav";
    REQUIRE(tools::timeline::render(json, output_path.string()));
    const auto rendered = audio::read_audio_file(output_path.string());
    REQUIRE(rendered);
    REQUIRE_THAT(rendered->channels[0][0], WithinAbs(0.75f, 1e-7f));
}

TEST_CASE("timeline agent rejects path-derived hashes as media identity") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    auto provisional = ContentHash::from_hex(runtime::sha256_hex(source_path.string()));
    REQUIRE(provisional);

    const auto result = tools::timeline::render(project_json(source_path, 32, *provisional),
                                                (temp.path() / "output.wav").string());
    REQUIRE_FALSE(result);
    REQUIRE(result.json.find(R"("stage":"render")") != std::string::npos);
}

TEST_CASE("timeline agent tries later media locators after a stale existing hint") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    source.channels[0][0] = 0.25f;
    const auto stale_path = temp.path() / "stale.wav";
    REQUIRE(audio::write_wav_file(stale_path.string(), source, audio::WavBitDepth::Float32));

    std::vector<AssetLocator> locators{
        {AssetLocatorKind::ExternalUri, stale_path.string()},
        {AssetLocatorKind::ExternalUri, source_path.string()},
    };
    const auto output_path = temp.path() / "output.wav";
    REQUIRE(tools::timeline::render(
        project_json(source_path, 32, file_hash(source_path), true, std::move(locators)),
        output_path.string()));
    const auto rendered = audio::read_audio_file(output_path.string());
    REQUIRE(rendered);
    REQUIRE_THAT(rendered->channels[0][0], WithinAbs(0.75f, 1e-7f));
}

TEST_CASE("timeline agent decodes local file URI media locators") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source file.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));

    auto file_uri = "file://" + source_path.generic_string();
    for (auto space = file_uri.find(' '); space != std::string::npos;
         space = file_uri.find(' ', space + 3))
        file_uri.replace(space, 1, "%20");
    std::vector<AssetLocator> locators{
        {AssetLocatorKind::ExternalUri, "https://example.invalid/source.wav"},
        {AssetLocatorKind::ExternalUri, std::move(file_uri)},
    };
    const auto output_path = temp.path() / "output.wav";
    REQUIRE(tools::timeline::render(
        project_json(source_path, 32, file_hash(source_path), true, std::move(locators)),
        output_path.string()));
    const auto rendered = audio::read_audio_file(output_path.string());
    REQUIRE(rendered);
    REQUIRE_THAT(rendered->channels[0][0], WithinAbs(0.75f, 1e-7f));
}

TEST_CASE("timeline agent renders package-relative media beneath the project directory") {
    TempDirectory temp;
    const auto package = temp.path() / "package";
    const auto media = package / "media";
    REQUIRE(std::filesystem::create_directories(media));
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = media / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    const auto project_path = package / "project.json";
    write_text_file(project_path,
                    project_json(source_path, 32, file_hash(source_path), true,
                                 {{AssetLocatorKind::PackageRelative, "media/source.wav"}}));

    const auto output_path = temp.path() / "output.wav";
    REQUIRE(tools::timeline::render(project_path.string(), output_path.string()));
    const auto rendered = audio::read_audio_file(output_path.string());
    REQUIRE(rendered);
    REQUIRE_THAT(rendered->channels[0][0], WithinAbs(0.75f, 1e-7f));

    const auto missing_project_path = package / "missing-project.json";
    write_text_file(missing_project_path,
                    project_json(source_path, 32, file_hash(source_path), true,
                                 {{AssetLocatorKind::PackageRelative, "media/missing.wav"}}));
    const auto missing = tools::timeline::render(missing_project_path.string(),
                                                 (temp.path() / "missing.wav").string());
    REQUIRE_FALSE(missing);
    REQUIRE(missing.json.find(R"("stage":"render")") != std::string::npos);
}

TEST_CASE("timeline agent rejects rooted package-relative media hints") {
    TempDirectory temp;
    const auto package = temp.path() / "package";
    REQUIRE(std::filesystem::create_directory(package));
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = package / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));

    std::vector<std::string> rooted_hints{source_path.string(), R"(\source.wav)", "C:source.wav"};
#ifndef _WIN32
    REQUIRE(std::filesystem::copy_file(source_path, package / R"(\source.wav)"));
    REQUIRE(std::filesystem::copy_file(source_path, package / "C:source.wav"));
#endif
    for (std::size_t index = 0; index < rooted_hints.size(); ++index) {
        const auto project_path = package / ("rooted-" + std::to_string(index) + ".json");
        write_text_file(project_path,
                        project_json_with_raw_hint(source_path, rooted_hints[index]));
        const auto result = tools::timeline::render(
            project_path.string(),
            (temp.path() / ("output-" + std::to_string(index) + ".wav")).string());
        INFO(rooted_hints[index]);
        REQUIRE_FALSE(result);
        // Refused at "open", not "render": a rooted package-relative hint is
        // rejected while the document is being read, so it never reaches the
        // renderer at all. That is stronger than the previous render-time
        // refusal, and it is what the model-level guard buys.
        REQUIRE(result.json.find(R"("stage":"open")") != std::string::npos);
    }
}

TEST_CASE("timeline agent rejects parent traversal in either package path syntax") {
    TempDirectory temp;
    const auto package = temp.path() / "package";
    REQUIRE(std::filesystem::create_directory(package));
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto outside_path = temp.path() / "outside.wav";
    REQUIRE(audio::write_wav_file(outside_path.string(), source, audio::WavBitDepth::Float32));
#ifndef _WIN32
    REQUIRE(std::filesystem::copy_file(outside_path, package / R"(..\outside.wav)"));
#endif

    const std::vector<std::string> traversal_hints{"../outside.wav", R"(..\outside.wav)"};
    for (std::size_t index = 0; index < traversal_hints.size(); ++index) {
        const auto project_path = package / ("traversal-" + std::to_string(index) + ".json");
        write_text_file(project_path,
                        project_json_with_raw_hint(outside_path, traversal_hints[index]));
        const auto result = tools::timeline::render(
            project_path.string(),
            (temp.path() / ("output-" + std::to_string(index) + ".wav")).string());
        INFO(traversal_hints[index]);
        REQUIRE_FALSE(result);
        // Same as the rooted case: a parent-traversing hint is refused while the
        // document is read, so it never reaches the renderer.
        REQUIRE(result.json.find(R"("stage":"open")") != std::string::npos);
    }
}

TEST_CASE("timeline agent rejects package-relative media symlinks that escape the package") {
    TempDirectory temp;
    const auto package = temp.path() / "package";
    REQUIRE(std::filesystem::create_directory(package));
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto outside_path = temp.path() / "outside.wav";
    REQUIRE(audio::write_wav_file(outside_path.string(), source, audio::WavBitDepth::Float32));
    std::error_code symlink_error;
    std::filesystem::create_symlink(outside_path, package / "linked.wav", symlink_error);
    if (symlink_error)
        SKIP("file symlinks are unavailable in this environment");

    const auto project_path = package / "project.json";
    write_text_file(project_path,
                    project_json(outside_path, 32, file_hash(outside_path), true,
                                 {{AssetLocatorKind::PackageRelative, "linked.wav"}}));
    const auto result =
        tools::timeline::render(project_path.string(), (temp.path() / "output.wav").string());
    REQUIRE_FALSE(result);
    REQUIRE(result.json.find(R"("stage":"render")") != std::string::npos);
}

TEST_CASE("timeline agent enforces durable hashes for confined package-relative media") {
    TempDirectory temp;
    const auto package = temp.path() / "package";
    REQUIRE(std::filesystem::create_directory(package));
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = package / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    const auto expected_hash = file_hash(source_path);
    const auto project_path = package / "project.json";
    write_text_file(project_path,
                    project_json(source_path, 32, expected_hash, true,
                                 {{AssetLocatorKind::PackageRelative, "source.wav"}}));

    source.channels[0][0] = 0.25f;
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    const auto result =
        tools::timeline::render(project_path.string(), (temp.path() / "output.wav").string());
    REQUIRE_FALSE(result);
    REQUIRE(result.json.find(R"("stage":"render")") != std::string::npos);
}

TEST_CASE("timeline agent derives duration-less render length from active content") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    const auto output_path = temp.path() / "output.wav";
    const auto result =
        tools::timeline::render(project_json(source_path, 32, {}, false), output_path.string());
    REQUIRE(result);
    REQUIRE(result.json.find(R"("frames":"32")") != std::string::npos);
    REQUIRE(audio::read_audio_file(output_path.string()));
}

TEST_CASE("timeline agent derives duration-less render length from musical clips") {
    auto notes =
        take(MidiContent::create({{{5}, {0}, {timebase::kTicksPerQuarter}, 0x8000, 60, 0}}));
    auto clip = take(Clip::create({4}, {0}, {2 * timebase::kTicksPerQuarter}, std::move(notes)));
    auto track = take(Track::create({3}, "notes", {std::move(clip)}));
    auto sequence =
        take(Sequence::create({2}, "root", std::nullopt, std::nullopt, {std::move(track)}));
    auto project =
        take(Project::create(ProjectInput{{1}, "musical", 6, {2}, {}, {std::move(sequence)}}));

    TempDirectory temp;
    const auto output_path = temp.path() / "output.wav";
    const auto result =
        tools::timeline::render(project_to_json(project), output_path.string(), 48'000);
    REQUIRE(result);
    REQUIRE(result.json.find(R"("frames":"48000")") != std::string::npos);
    const auto rendered = audio::read_audio_file(output_path.string());
    REQUIRE(rendered);
    REQUIRE(rendered->num_frames() == 48'000);
}

TEST_CASE("timeline agent derives duration-less render length from a selected freeze") {
    TempDirectory temp;
    audio::AudioFileData source;
    source.sample_rate = 48'000;
    source.channels = {std::vector<float>(32, 0.75f)};
    const auto source_path = temp.path() / "source.wav";
    REQUIRE(audio::write_wav_file(source_path.string(), source, audio::WavBitDepth::Float32));
    const auto hash = file_hash(source_path);

    auto hidden_arrangement = take(Clip::create_absolute(
        {4}, {48'000}, 32, {48'000, 1}, MediaRef{{5}, {0}, 32}, {.gain_linear = 1.0f}));
    TrackFreeze freeze{MediaRef{{5}, {0}, 32}, {0}, {48'000, 1}, hash};
    auto track = take(Track::create(TrackInput{
        .id = {3},
        .name = "frozen",
        .clips = {std::move(hidden_arrangement)},
        .freeze = freeze,
    }));
    auto sequence =
        take(Sequence::create({2}, "root", std::nullopt, std::nullopt, {std::move(track)}));
    MediaAsset asset{{5},
                     "source.wav",
                     32,
                     {48'000, 1},
                     hash,
                     AssetStoragePolicy::External,
                     {{AssetLocatorKind::ExternalUri, source_path.string()}},
                     {},
                     {}};
    auto project = take(Project::create(
        ProjectInput{{1}, "freeze", 6, {2}, {std::move(asset)}, {std::move(sequence)}}));

    const auto output_path = temp.path() / "output.wav";
    const auto result =
        tools::timeline::render(project_to_json(project), output_path.string(), 48'000);
    REQUIRE(result);
    REQUIRE(result.json.find(R"("frames":"32")") != std::string::npos);
    const auto rendered = audio::read_audio_file(output_path.string());
    REQUIRE(rendered);
    REQUIRE(rendered->num_frames() == 32);
}

TEST_CASE("Timeline render resolves hash-verified media by locator extension",
          "[timeline][agent]") {
    TempDirectory temp;
    for (const auto* filename : {"flac-fixed-blocksize-mono.flac", "aiff-pcm16-mono.aiff",
                                 "mp3-cbr-mono.mp3", "ogg-vorbis-mono.ogg"}) {
        CAPTURE(filename);
        const auto source =
            pulp_test::fixture_root() / "test/fixtures/fuzz/audio-decoder" / filename;
        const auto reference = audio::FormatRegistry::instance().read(source.string());
        REQUIRE(reference);
        const auto untyped = temp.path() / "untyped";
        const auto typed = temp.path() / filename;
        REQUIRE(std::filesystem::copy_file(source, untyped,
                                           std::filesystem::copy_options::overwrite_existing));
        REQUIRE(std::filesystem::copy_file(source, typed));
        const tools::timeline::ProjectSource project =
            tools::timeline::ProjectSource::inline_json(project_json(
                typed, reference->num_frames(), {}, true,
                {{AssetLocatorKind::ExternalUri, tools::timeline::filesystem_path_to_utf8(untyped)},
                 {AssetLocatorKind::ExternalUri, tools::timeline::filesystem_path_to_utf8(typed)}},
                {reference->sample_rate, 1}));
        const auto output = temp.path() / "render.wav";
        const auto rendered =
            tools::timeline::render(project, output.string(), reference->sample_rate);
        REQUIRE(rendered);
        const auto decoded_output = audio::read_audio_file(output.string());
        REQUIRE(decoded_output);
        REQUIRE(decoded_output->num_frames() == reference->num_frames());
        CHECK(std::any_of(decoded_output->channels[0].begin(), decoded_output->channels[0].end(),
                          [](float sample) { return sample != 0.0f; }));
        REQUIRE(std::filesystem::remove(output));
    }
}
