#include "playback_audio_renderer_test_support.hpp"

#include <pulp/playback/track_automation_program.hpp>
#include <pulp/timeline/track_audibility.hpp>

namespace {

// Half a quarter at 120 BPM and 48 kHz. Named so the sample offsets below read
// as positions on the authored curve rather than as magic numbers.
constexpr std::int64_t kQuarterSamples = 24'000;

AutomationLane mixer_lane(std::uint64_t lane_id, TrackMixerParameter parameter, float first,
                          float second) {
    auto curve = take(AutomationCurve::create(
        {AutomationPoint{{lane_id + 1}, {0}, first, AutomationInterpolation::Continuous, 0.0f},
         AutomationPoint{{lane_id + 2},
                         {kTicksPerQuarter},
                         second,
                         AutomationInterpolation::Continuous,
                         0.0f}}));
    return take(AutomationLane::create({lane_id}, TrackMixerTarget{parameter}, std::move(curve)));
}

// One track holding a constant full-scale source, so any deviation the renderer
// produces is the mixer's doing and nothing else's.
struct MixerFixture {
    static constexpr std::uint64_t kAssetFrames = 64'000;

    explicit MixerFixture(TrackMixer mixer, std::vector<AutomationLane> lanes = {},
                          std::size_t channels = 1) {
        auto source = std::make_shared<audio::AudioFileData>();
        source->sample_rate = 48'000;
        source->channels.assign(channels, std::vector<float>(kAssetFrames, 1.0f));
        auto clip = absolute_media_clip(100, 0, kAssetFrames, 3, 0, kAssetFrames);
        auto track = take(Track::create(TrackInput{.id = {10},
                                                   .name = "mixed",
                                                   .clips = {clip},
                                                   .automation_lanes = std::move(lanes),
                                                   .mixer = mixer}));
        auto project = project_with_tracks({track}, {{3, "tone", kAssetFrames, {48'000, 1}}});
        compiled = std::make_unique<CompiledFixture>(
            std::move(project), map_120(), pool({{3, std::move(source)}}));
    }

    float render_first(std::int64_t sample_start, std::size_t channel = 0,
                       std::size_t channels = 1) {
        auto program = compiled->store.read();
        Output output(channels, 8);
        REQUIRE(ArrangementAudioRenderer::process(*program, snapshot(*program, 8, sample_start),
                                                  output.view()) == AudioRenderStatus::Rendered);
        return output.storage[channel][0];
    }

    std::unique_ptr<CompiledFixture> compiled;
};

} // namespace

TEST_CASE("a static track gain scales the rendered output", "[playback][mixer]") {
    MixerFixture unity(TrackMixer{});
    MixerFixture halved(TrackMixer{0.5f, 0.0f});
    REQUIRE_THAT(unity.render_first(0), WithinAbs(1.0f, 1e-7f));
    REQUIRE_THAT(halved.render_first(0), WithinAbs(0.5f, 1e-7f));

    // A silenced track must reach exact zero, not merely a small number: a fader
    // pulled all the way down is a mute, and "almost silent" is a defect.
    MixerFixture silenced(TrackMixer{0.0f, 0.0f});
    REQUIRE(silenced.render_first(0) == 0.0f);
}

TEST_CASE("track pan attenuates one side and leaves centre at unity", "[playback][mixer]") {
    MixerFixture centred(TrackMixer{}, {}, 2);
    REQUIRE_THAT(centred.render_first(0, 0, 2), WithinAbs(1.0f, 1e-7f));
    REQUIRE_THAT(centred.render_first(0, 1, 2), WithinAbs(1.0f, 1e-7f));

    MixerFixture hard_left(TrackMixer{1.0f, -1.0f}, {}, 2);
    REQUIRE_THAT(hard_left.render_first(0, 0, 2), WithinAbs(1.0f, 1e-7f));
    REQUIRE(hard_left.render_first(0, 1, 2) == 0.0f);

    MixerFixture hard_right(TrackMixer{1.0f, 1.0f}, {}, 2);
    REQUIRE(hard_right.render_first(0, 0, 2) == 0.0f);
    REQUIRE_THAT(hard_right.render_first(0, 1, 2), WithinAbs(1.0f, 1e-7f));

    // Half right leaves the right side untouched and pulls the left down by the
    // same fraction, so a pan can never make a track louder than its fader.
    MixerFixture half_right(TrackMixer{1.0f, 0.5f}, {}, 2);
    REQUIRE_THAT(half_right.render_first(0, 0, 2), WithinAbs(0.5f, 1e-7f));
    REQUIRE_THAT(half_right.render_first(0, 1, 2), WithinAbs(1.0f, 1e-7f));
}

TEST_CASE("automation targeting track gain reaches the audio output", "[playback][mixer]") {
    // The point of this case is that the assertion is on rendered samples, not on
    // the document: a lane that exists but never moves a sample would pass every
    // model-level check and still be worthless.
    MixerFixture automated(TrackMixer{1.0f, 0.0f},
                           {mixer_lane(40, TrackMixerParameter::Gain, 0.25f, 0.75f)});
    REQUIRE_THAT(automated.render_first(0), WithinAbs(0.25f, 1e-4f));
    REQUIRE_THAT(automated.render_first(kQuarterSamples / 2), WithinAbs(0.5f, 1e-3f));
    REQUIRE_THAT(automated.render_first(kQuarterSamples), WithinAbs(0.75f, 1e-4f));
    // Past the last authored point the curve holds its final value rather than
    // falling back to the static gain.
    REQUIRE_THAT(automated.render_first(kQuarterSamples * 2), WithinAbs(0.75f, 1e-4f));

    // The lane supersedes the authored constant outright; if the two multiplied,
    // this would render at half the value the curve asks for.
    MixerFixture over_constant(TrackMixer{0.5f, 0.0f},
                               {mixer_lane(40, TrackMixerParameter::Gain, 0.25f, 0.75f)});
    REQUIRE_THAT(over_constant.render_first(0), WithinAbs(0.25f, 1e-4f));
}

TEST_CASE("a gain curve moves within one rendered block", "[playback][mixer]") {
    // Evaluating the curve once per block instead of per sample would leave every
    // sample in the block equal, which is exactly what this rejects.
    MixerFixture automated(TrackMixer{},
                           {mixer_lane(40, TrackMixerParameter::Gain, 0.0f, 1.0f)});
    auto program = automated.compiled->store.read();
    Output output(1, 512);
    REQUIRE(ArrangementAudioRenderer::process(*program, snapshot(*program, 512, 0),
                                              output.view()) == AudioRenderStatus::Rendered);
    REQUIRE(output.storage[0][0] < output.storage[0][255]);
    REQUIRE(output.storage[0][255] < output.storage[0][511]);
    REQUIRE_THAT(output.storage[0][511],
                 WithinAbs(511.0f / static_cast<float>(kQuarterSamples), 1e-4f));
}

TEST_CASE("host-mapped mixer automation preserves fractional document ticks",
          "[playback][mixer][host-tempo]") {
    constexpr std::uint64_t kFrames = 32'000;
    auto source = std::make_shared<audio::AudioFileData>();
    source->sample_rate = 48'000;
    source->channels = {std::vector<float>(kFrames, 1.0f)};
    auto clip = musical_media_clip(100, 0, kTicksPerQuarter, 3, kFrames);
    auto track = take(Track::create(TrackInput{
        .id = {10},
        .name = "fractional mixer",
        .clips = {clip},
        .automation_lanes =
            {
                mixer_lane(40, TrackMixerParameter::Gain, 0.0f, 1.0f),
            },
    }));
    auto project = project_with_tracks({track}, {{3, "tone", kFrames, {48'000, 1}}});
    CompiledFixture compiled(std::move(project), map_120(), pool({{3, std::move(source)}}));
    auto program = compiled.store.read();

    auto mapped = snapshot(*program, 4);
    auto& range = mapped.ranges[0];
    range.timeline_tick_start = {0};
    range.timeline_tick_end = {1};
    range.host_tick_start = 0.025;
    range.host_tick_end = 0.105;
    range.has_precise_host_ticks = true;
    range.host_beat_mapping = true;
    Output output(1, 4);
    REQUIRE(ArrangementAudioRenderer::process(*program, mapped, output.view()) ==
            AudioRenderStatus::Rendered);

    for (std::size_t frame = 0; frame < 4; ++frame) {
        const auto tick = 0.025 + 0.08 * static_cast<double>(frame) / 4.0;
        REQUIRE_THAT(output.storage[0][frame],
                     WithinAbs(static_cast<float>(tick / kTicksPerQuarter), 1.0e-7f));
    }
    REQUIRE(output.storage[0][0] < output.storage[0][1]);
    REQUIRE(output.storage[0][1] < output.storage[0][2]);
    REQUIRE(output.storage[0][2] < output.storage[0][3]);
}

TEST_CASE("automation targeting track pan reaches the audio output", "[playback][mixer]") {
    MixerFixture automated(TrackMixer{}, {mixer_lane(40, TrackMixerParameter::Pan, -1.0f, 1.0f)},
                           2);
    REQUIRE_THAT(automated.render_first(0, 0, 2), WithinAbs(1.0f, 1e-4f));
    REQUIRE_THAT(automated.render_first(0, 1, 2), WithinAbs(0.0f, 1e-4f));
    REQUIRE_THAT(automated.render_first(kQuarterSamples, 0, 2), WithinAbs(0.0f, 1e-4f));
    REQUIRE_THAT(automated.render_first(kQuarterSamples, 1, 2), WithinAbs(1.0f, 1e-4f));
}

TEST_CASE("mixer lanes never reach device parameter delivery", "[playback][mixer]") {
    // A mixer lane addresses no device, so the compiled device grouping must not
    // grow one for it; otherwise delivery would try to find a plugin to send it
    // to and refuse the whole track.
    MixerFixture automated(TrackMixer{}, {mixer_lane(40, TrackMixerParameter::Gain, 0.0f, 1.0f)});
    auto program = automated.compiled->store.read();
    const auto& track = *program->tracks()[0];
    REQUIRE(track.automation_program() != nullptr);
    REQUIRE(track.automation_program()->programs().size() == 1);
    REQUIRE(track.automation_program()->programs()[0]->device_target() == nullptr);
    REQUIRE(track.ordered_device_placement_ids().empty());
    REQUIRE(track.mixer().gain_automation != nullptr);
    REQUIRE(track.mixer().pan_automation == nullptr);
}

TEST_CASE("rendering an automated mixer allocates nothing", "[playback][mixer][rt-safety]") {
    MixerFixture automated(TrackMixer{0.5f, 0.25f},
                           {mixer_lane(40, TrackMixerParameter::Gain, 0.25f, 0.75f),
                            mixer_lane(50, TrackMixerParameter::Pan, -1.0f, 1.0f)},
                           2);
    auto program = automated.compiled->store.read();
    Output output(2, 256);
    const auto state = snapshot(*program, 256, 0);
    {
        test::RtAllocationProbe probe;
        REQUIRE(ArrangementAudioRenderer::process(*program, state, output.view()) ==
                AudioRenderStatus::Rendered);
        REQUIRE(probe.allocation_count() == 0);
    }
}

TEST_CASE("post-device mixer automation stays parked while transport is stopped",
          "[playback][mixer][transport]") {
    MixerFixture automated(TrackMixer{},
                           {mixer_lane(40, TrackMixerParameter::Gain, 0.0f, 1.0f)});
    PlaybackProgramBlockLatch latch;
    const auto block = latch.begin_block(automated.compiled->store);
    REQUIRE(block);
    TrackMixerTrackRenderer renderer({10});
    audio::Buffer<float> input(1, 8);
    std::fill(input.view().channel(0).begin(), input.view().channel(0).end(), 1.0f);
    const auto& const_input = input;
    Output output(1, 8);
    auto stopped = snapshot(*block.program(), 8, kQuarterSamples / 2);
    stopped.is_playing = false;

    REQUIRE(renderer.process(block, stopped, output.view(), const_input.view()) ==
            AudioRenderStatus::Rendered);
    REQUIRE_THAT(output.storage[0].front(), WithinAbs(0.5f, 1.0e-3f));
    REQUIRE(std::all_of(output.storage[0].begin(), output.storage[0].end(),
                        [&](float sample) { return sample == output.storage[0].front(); }));
}

TEST_CASE("an out-of-range gain curve is bounded at the render", "[playback][mixer]") {
    // An automation curve is authored point by point and is not range checked at
    // insert time, so the render is the only place that can hold a lane to the
    // same range the document accepts for a static fader.
    MixerFixture excessive(
        TrackMixer{}, {mixer_lane(40, TrackMixerParameter::Gain, 1'000.0f, 1'000.0f)});
    REQUIRE_THAT(excessive.render_first(0), WithinAbs(64.0f, 1e-4f));

    MixerFixture negative(TrackMixer{}, {mixer_lane(40, TrackMixerParameter::Gain, -5.0f, -5.0f)});
    REQUIRE(negative.render_first(0) == 0.0f);

    // A pan curve past hard left must not invert the opposite side into a
    // negative multiplier, which would flip that channel's polarity.
    MixerFixture over_panned(TrackMixer{},
                             {mixer_lane(40, TrackMixerParameter::Pan, -4.0f, -4.0f)}, 2);
    REQUIRE_THAT(over_panned.render_first(0, 0, 2), WithinAbs(1.0f, 1e-4f));
    REQUIRE(over_panned.render_first(0, 1, 2) == 0.0f);
}

TEST_CASE("Solo in place matches an isolated render and honors explicit mute",
          "[playback][mixer]") {
    constexpr std::uint64_t frames = 128;
    const auto make_track = [](std::uint64_t track, std::uint64_t clip, TrackMixer mixer) {
        return take(Track::create(TrackInput{
            .id = {track},
            .name = "tone",
            .clips = {absolute_media_clip(clip, 0, frames, 3, 0, frames)},
            .mixer = mixer,
        }));
    };
    auto source = std::make_shared<audio::AudioFileData>();
    source->sample_rate = 48'000;
    source->channels = {std::vector<float>(frames, 0.25f)};
    const auto assets = pool({{3, source}});
    const auto tempo = map_120();
    const auto project = [](std::vector<Track> tracks) {
        return project_with_tracks(std::move(tracks), {{3, "tone", frames, {48'000, 1}}});
    };
    const auto a = make_track(10, 100, {});
    const auto b = make_track(11, 101, {});
    CompiledFixture mixed(project({a, b}), tempo, assets);
    CompiledFixture isolated(project({a}), tempo, assets);
    const auto render = [](const PlaybackProgramStore& store) {
        auto program = store.read();
        Output output(1, 32);
        REQUIRE(ArrangementAudioRenderer::process(*program, snapshot(*program, 32),
                                                  output.view()) == AudioRenderStatus::Rendered);
        return output.storage[0];
    };
    const auto reference = render(isolated.store);
    REQUIRE(reference.front() == 0.25f);
    REQUIRE(render(mixed.store).front() == 0.5f);

    ProgramCompileRequest request;
    request.project = project({make_track(10, 100, {.soloed = true}), b});
    request.sequence_id = {2};
    request.tempo_map = tempo;
    request.sample_rate = tempo->sample_rate();
    request.document_revision = 2;
    request.dirty.tracks = {{10}};
    request.audio_assets = assets;
    REQUIRE(mixed.compiler->submit(std::move(request)));
    REQUIRE(render(mixed.store) == reference);

    const std::vector<Track> tracks{
        make_track(10, 100, {.soloed = true}),
        make_track(11, 101, {.solo_safe = true}),
        make_track(12, 102, {.muted = true, .soloed = true, .solo_safe = true}),
        make_track(13, 103, {}),
    };
    REQUIRE(pulp::timeline::resolve_audibility(tracks) ==
            std::vector<bool>{true, true, false, false});

    MixerFixture inverted(TrackMixer{.phase_inverted = true});
    REQUIRE(inverted.render_first(0) == -1.0f);
}

TEST_CASE("The post-device mixer ramps through mute and phase changes across callbacks",
          "[playback][mixer]") {
    auto source = std::make_shared<audio::AudioFileData>();
    source->sample_rate = 48'000;
    source->channels = {std::vector<float>(128, 1.0f)};
    const auto assets = pool({{3, source}});
    const auto tempo = map_120();
    const auto project = [](TrackMixer mixer) {
        auto track = take(Track::create(TrackInput{.id = {10}, .name = "tone", .mixer = mixer}));
        return project_with_tracks({track}, {{3, "tone", 128, {48'000, 1}}});
    };
    CompiledFixture compiled(project({}), tempo, assets);
    PlaybackProgramBlockLatch latch;
    TrackMixerTrackRenderer renderer({10});
    audio::Buffer<float> input(2, 32);
    for (std::size_t channel = 0; channel < 2; ++channel)
        std::ranges::fill(input.view().channel(channel), 1.0f);
    const auto& const_input = input;
    const auto render = [&] {
        const auto block = latch.begin_block(compiled.store);
        REQUIRE(block);
        Output output(2, 32);
        REQUIRE(renderer.process(block, snapshot(*block.program(), 32), output.view(),
                                 const_input.view()) == AudioRenderStatus::Rendered);
        REQUIRE(output.storage[0] == output.storage[1]);
        return output.storage[0];
    };
    const auto set = [&](TrackMixer mixer, std::uint64_t revision) {
        ProgramCompileRequest request;
        request.project = project(mixer);
        request.sequence_id = {2};
        request.tempo_map = tempo;
        request.sample_rate = tempo->sample_rate();
        request.document_revision = revision;
        request.dirty.tracks = {{10}};
        request.audio_assets = assets;
        REQUIRE(compiled.compiler->submit(std::move(request)));
    };

    REQUIRE(render() == std::vector<float>(32, 1.0f));
    set({.muted = true}, 2);
    const auto first = render();
    REQUIRE(first.front() == 63.0f / 64.0f);
    REQUIRE(first.back() == 0.5f);
    REQUIRE(render().back() == 0.0f);
    REQUIRE(render() == std::vector<float>(32, 0.0f));

    set({.phase_inverted = true}, 3);
    REQUIRE(render().back() == -0.5f);
    REQUIRE(render().back() == -1.0f);
    REQUIRE(render() == std::vector<float>(32, -1.0f));
}

TEST_CASE("The track mixer ramp preserves its duration across sample rates", "[playback][mixer]") {
    constexpr timebase::RationalRate rate{96'000, 1};
    TrackMixerRamp ramp;
    Output output(1, 128);
    std::ranges::fill(output.storage[0], 1.0f);
    ramp.apply(1.0f, output.view(), rate);
    ramp.apply(0.0f, output.view(), rate);
    REQUIRE(output.storage[0].front() == 127.0f / 128.0f);
    REQUIRE(output.storage[0][63] == 0.5f);
    REQUIRE(output.storage[0].back() == 0.0f);
}

TEST_CASE("Mute automation replaces authored mute at the toggle midpoint",
          "[playback][mixer][automation]") {
    MixerFixture automated({.muted = true},
                           {mixer_lane(40, TrackMixerParameter::Mute, 0.0f, 1.0f)});
    REQUIRE(automated.render_first(0) == 1.0f);
    REQUIRE(automated.render_first(kQuarterSamples / 2 - 1) == 1.0f);
    REQUIRE(automated.render_first(kQuarterSamples / 2) == 0.0f);
    REQUIRE(automated.render_first(kQuarterSamples) == 0.0f);

    auto program = automated.compiled->store.read();
    REQUIRE(program->find_track({10})->mixer().mute_automation != nullptr);
    PlaybackProgramBlockLatch latch;
    TrackMixerTrackRenderer renderer({10});
    audio::Buffer<float> input(2, 32);
    for (std::size_t channel = 0; channel < 2; ++channel)
        std::ranges::fill(input.view().channel(channel), 1.0f);
    const auto& const_input = input;
    const auto render = [&](std::int64_t start) {
        const auto block = latch.begin_block(automated.compiled->store);
        Output output(2, 32);
        REQUIRE(renderer.process(block, snapshot(*block.program(), 32, start), output.view(),
                                 const_input.view()) == AudioRenderStatus::Rendered);
        REQUIRE(output.storage[0] == output.storage[1]);
        return output.storage[0];
    };
    REQUIRE(render(0) == std::vector<float>(32, 1.0f));
    const auto first = render(kQuarterSamples / 2);
    REQUIRE(first.front() == 63.0f / 64.0f);
    REQUIRE(first.back() == 0.5f);
    REQUIRE(render(kQuarterSamples / 2 + 32).back() == 0.0f);
    REQUIRE(render(kQuarterSamples / 2 + 64) == std::vector<float>(32, 0.0f));
    REQUIRE(render(0).back() == 0.5f);
    REQUIRE(render(32).back() == 1.0f);
}

TEST_CASE("An empty mute lane preserves authored mute and automation cannot escape solo",
          "[playback][mixer][automation]") {
    auto empty = take(AutomationLane::create({40}, TrackMixerTarget{TrackMixerParameter::Mute},
                                             take(AutomationCurve::create({}))));
    MixerFixture muted({.muted = true}, {empty});
    const auto muted_program = muted.compiled->store.read();
    REQUIRE_FALSE(muted_program->find_track({10})->mixer().audible);
    REQUIRE(muted_program->find_track({10})->mixer().mute_automation == nullptr);
    Output output(1, 8);
    REQUIRE(ArrangementAudioRenderer::process(*muted_program, snapshot(*muted_program, 8),
                                              output.view()) == AudioRenderStatus::Silent);
    REQUIRE(output.storage[0] == std::vector<float>(8, 0.0f));

    const auto solo = take(Track::create(TrackInput{.id = {10}, .mixer = {.soloed = true}}));
    const auto automated = take(Track::create(
        TrackInput{.id = {11},
                   .automation_lanes = {mixer_lane(50, TrackMixerParameter::Mute, 0.0f, 0.0f)},
                   .mixer = {.muted = true}}));
    CompiledFixture compiled(project_with_tracks({solo, automated}, {}), map_120(), pool({}));
    const auto program = compiled.store.read();
    REQUIRE(program->find_track({10})->mixer().audible);
    REQUIRE_FALSE(program->find_track({11})->mixer().audible);
    REQUIRE(program->find_track({11})->mixer().mute_automation != nullptr);
}
