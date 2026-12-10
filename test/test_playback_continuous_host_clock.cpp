#include "playback_audio_renderer_test_support.hpp"

#include <pulp/format/playback_context_projection.hpp>
#include <pulp/playback/automation_cursor.hpp>
#include <pulp/playback/realtime_stretch_renderer.hpp>

namespace {

constexpr std::int64_t kLoopTicks = 9'409;
constexpr double kTicksPerFrame = 29.4;

class ContinuousSampleClock final : public TempoSyncSource {
  public:
    std::int64_t frame = 310;

    TempoSyncHostTime time() const noexcept {
        return make_host_time(std::llround(frame * 1'000'000.0 / 48'000));
    }

    TempoSyncError capture_audio_block(const TempoSyncBlockRequest& request,
                                       TempoSyncBlockState& state) noexcept override {
        state.beat_start = frame / 24'000.0;
        frame += request.frame_count;
        state.beat_end = frame / 24'000.0;
        state.tempo_bpm = 120.0;
        state.is_playing = true;
        return TempoSyncError::None;
    }
};

const std::array<std::vector<std::uint32_t>, 8> kPartitions{{{64},
                                                             {10, 54},
                                                             {11, 53},
                                                             {10, 1, 53},
                                                             {11, 1, 52},
                                                             {10, 1, 1, 1, 51},
                                                             {3, 7, 1, 2, 5, 13, 1, 32},
                                                             std::vector<std::uint32_t>(64, 1)}};

double expected_tick(std::size_t output_frame) {
    // Independent oracle: one sample is 29.4 ticks at 120 BPM / 48 kHz.
    return std::fmod((310.0 + static_cast<double>(output_frame)) * kTicksPerFrame,
                     static_cast<double>(kLoopTicks));
}

template <typename Render>
void visit_blocks(const CompiledTempoMap& map, std::span<const std::uint32_t> partitions,
                  Render&& render, std::uint32_t maximum = 128) {
    ContinuousSampleClock source;
    MasterTransport transport;
    REQUIRE(transport.prepare(map, {.max_buffer_size = maximum,
                                    .loop = {true, {0}, {kLoopTicks}},
                                    .tempo_sync_source = &source}) == TransportError::None);
    for (const auto size : partitions) {
        TransportSnapshot block;
        REQUIRE(transport.begin_block(size, source.time(), block) == TransportError::None);
        render(block);
    }
}

AutomationLane gain_lane(std::int64_t start_tick = 0, float curvature = 0.0f) {
    auto curve = take(AutomationCurve::create(
        {AutomationPoint{{41}, {start_tick}, 0.2f, AutomationInterpolation::Continuous, curvature},
         AutomationPoint{{42}, {kLoopTicks}, 0.8f}}));
    return take(AutomationLane::create({40}, TrackMixerTarget{TrackMixerParameter::Gain},
                                       std::move(curve)));
}

float expected_gain(std::size_t frame) {
    return static_cast<float>(0.2 + 0.6 * expected_tick(frame) / kLoopTicks);
}

void check_samples(std::span<const float> samples, std::span<const float> expected) {
    REQUIRE(samples.size() == expected.size());
    for (std::size_t frame = 0; frame < samples.size(); ++frame) {
        CAPTURE(frame);
        REQUIRE_THAT(samples[frame], WithinAbs(expected[frame], 2.0e-6f));
    }
}

} // namespace

TEST_CASE("fractional host loops render musical samples independently of callback partitions",
          "[playback][continuous-host-audio]") {
    for (const auto conform : {TimeConform::None, TimeConform::Resample}) {
        CAPTURE(conform);
        constexpr std::size_t source_frames = 1'024;
        constexpr std::int64_t duration_ticks = 30'106;
        // Keep the source read away from the reconstruction kernel's media edge.
        constexpr std::int64_t start_tick = -2'940;
        std::vector<float> source(source_frames);
        for (std::size_t frame = 0; frame < source.size(); ++frame)
            source[frame] = 0.2f + static_cast<float>(frame) / 2'048.0f;
        auto clip =
            musical_media_clip(100, start_tick, duration_ticks, 3, source_frames, {}, conform);
        auto track = take(Track::create({10}, "musical ramp", {clip}));
        CompiledFixture compiled(
            project_with_tracks({track}, {{3, "ramp", source_frames, {48'000, 1}}}), map_120(),
            pool({{3, audio_data({source})}}));
        const auto program = compiled.store.read();
        std::vector<float> expected(64);
        for (std::size_t frame = 0; frame < expected.size(); ++frame) {
            const auto source_frame =
                conform == TimeConform::Resample
                    ? (expected_tick(frame) - start_tick) * source_frames / duration_ticks
                    : (expected_tick(frame) - start_tick) / kTicksPerFrame;
            expected[frame] = static_cast<float>(0.2 + source_frame / 2'048.0);
        }
        REQUIRE_THAT(expected_tick(12), WithinAbs(57.8, 1.0e-9));
        for (const auto& partition : kPartitions) {
            CAPTURE(partition);
            std::vector<float> samples;
            visit_blocks(program->tempo_map(), partition, [&](const TransportSnapshot& block) {
                Output output(1, block.frame_count);
                AudioRenderStatus status;
                std::size_t allocations;
                {
                    test::ScopedRtProcessProbe probe;
                    status = ArrangementAudioRenderer::process(*program, block, output.view());
                    allocations = probe.allocation_count();
                }
                REQUIRE(status == AudioRenderStatus::Rendered);
                REQUIRE(allocations == 0);
                samples.insert(samples.end(), output.storage[0].begin(), output.storage[0].end());
            });
            check_samples(samples, expected);
        }
    }
}

TEST_CASE("affine host audio preflight checks the rendered source step",
          "[playback][continuous-host-audio-preflight]") {
    constexpr auto maximum_step = static_cast<std::uint64_t>(
        audio::PreparedVariableRateConversion::kMaximumSourceFramesPerOutputFrame);
    constexpr auto source_frames = maximum_step + 2u;
    auto clip = musical_media_clip(100, 0, static_cast<std::int64_t>(source_frames), 3,
                                   source_frames, {}, TimeConform::Resample);
    auto track = take(Track::create({10}, "affine converter limit", {clip}));
    CompiledFixture compiled(
        project_with_tracks({track}, {{3, "constant", source_frames, {48'000, 1}}}), map_120(),
        pool({{3, audio_data({std::vector<float>(source_frames, 0.25f)})}}));
    const auto program = compiled.store.read();
    auto block = snapshot(*program, 1);
    auto& range = block.ranges[0];
    range.host_beat_mapping = true;
    range.has_precise_host_ticks = true;
    range.host_sample_tick_start = 0.5;
    range.host_ticks_per_frame = static_cast<double>(maximum_step);
    range.host_tick_end = static_cast<double>(maximum_step) + 0.5;
    Output accepted(1, 1);
    REQUIRE(ArrangementAudioRenderer::process(*program, block, accepted.view()) ==
            AudioRenderStatus::Rendered);
    REQUIRE_THAT(accepted.storage[0][0], WithinAbs(0.25f, 1.0e-6f));

    range.host_sample_tick_start = 0.0;
    range.host_ticks_per_frame = static_cast<double>(maximum_step) + 0.5;
    range.host_tick_end = static_cast<double>(maximum_step);
    Output refused(1, 1);
    REQUIRE(ArrangementAudioRenderer::process(*program, block, refused.view()) ==
            AudioRenderStatus::InvalidTransport);
    REQUIRE(refused.storage[0][0] == 99.0f);
}

TEST_CASE("fractional host loop mixer gain follows the continuous sample position",
          "[playback][continuous-host-mixer]") {
    constexpr std::size_t source_frames = 1'024;
    auto clip = absolute_media_clip(100, 0, source_frames, 3, 0, source_frames);
    auto track = take(Track::create(TrackInput{.id = {10},
                                               .name = "automated constant",
                                               .clips = {clip},
                                               .automation_lanes = {gain_lane()}}));
    CompiledFixture compiled(
        project_with_tracks({track}, {{3, "constant", source_frames, {48'000, 1}}}), map_120(),
        pool({{3, audio_data({std::vector<float>(source_frames, 1.0f)})}}));
    const auto program = compiled.store.read();
    for (const bool mixer_only : {false, true}) {
        for (const auto& partition : kPartitions) {
            CAPTURE(mixer_only, partition);
            TrackMixerTrackRenderer mixer({10});
            PlaybackProgramBlock program_block(program.get());
            std::vector<float> samples;
            visit_blocks(program->tempo_map(), partition, [&](const TransportSnapshot& block) {
                Output output(1, block.frame_count);
                if (mixer_only) {
                    std::vector<float> input(block.frame_count, 1.0f);
                    const float* input_ptr = input.data();
                    REQUIRE(mixer.process(program_block, block, output.view(),
                                          {&input_ptr, 1, block.frame_count}) ==
                            AudioRenderStatus::Rendered);
                } else {
                    REQUIRE(ArrangementAudioRenderer::process(*program, block, output.view()) ==
                            AudioRenderStatus::Rendered);
                }
                samples.insert(samples.end(), output.storage[0].begin(), output.storage[0].end());
            });
            std::vector<float> expected(samples.size());
            for (std::size_t frame = 0; frame < expected.size(); ++frame)
                expected[frame] = expected_gain(frame);
            check_samples(samples, expected);
        }
    }
}

TEST_CASE("fractional host loop mute follows the sample clock on both mixer paths",
          "[playback][continuous-host-mixer]") {
    constexpr std::size_t source_frames = 1'024;
    auto curve = take(AutomationCurve::create(
        {AutomationPoint{{41}, {0}, 0.0f, AutomationInterpolation::Hold},
         AutomationPoint{{42}, {9'395}, 1.0f, AutomationInterpolation::Hold}}));
    auto mute = take(AutomationLane::create({40}, TrackMixerTarget{TrackMixerParameter::Mute},
                                            std::move(curve)));
    auto track = take(Track::create(TrackInput{
        .id = {10},
        .name = "automated constant",
        .clips = {absolute_media_clip(100, 0, source_frames, 3, 0, source_frames)},
        .automation_lanes = {std::move(mute)},
    }));
    CompiledFixture compiled(
        project_with_tracks({track}, {{3, "constant", source_frames, {48'000, 1}}}), map_120(),
        pool({{3, audio_data({std::vector<float>(source_frames, 1.0f)})}}));
    const auto program = compiled.store.read();
    REQUIRE(program);
    PlaybackProgramBlock program_block(program.get());
    for (const auto& partition : kPartitions) {
        CAPTURE(partition);
        ArrangementAudioTrackRenderer arrangement({10});
        TrackMixerTrackRenderer post_device({10});
        std::vector<float> arrangement_samples;
        std::vector<float> device_samples;
        visit_blocks(program->tempo_map(), partition, [&](const TransportSnapshot& block) {
            Output arranged(1, block.frame_count);
            Output mixed(1, block.frame_count);
            std::vector<float> input(block.frame_count, 1.0f);
            const float* input_ptr = input.data();
            REQUIRE(arrangement.process(program_block, block, arranged.view()) ==
                    AudioRenderStatus::Rendered);
            REQUIRE(post_device.process(program_block, block, mixed.view(),
                                        {&input_ptr, 1, block.frame_count}) ==
                    AudioRenderStatus::Rendered);
            arrangement_samples.insert(arrangement_samples.end(), arranged.storage[0].begin(),
                                       arranged.storage[0].end());
            device_samples.insert(device_samples.end(), mixed.storage[0].begin(),
                                  mixed.storage[0].end());
        });
        // Frame 10 reaches tick 9408. Frame 11 has wrapped and starts the
        // return ramp from the first attenuated sample.
        constexpr float first_attenuated = 63.0f / 64.0f;
        std::array<float, 64> expected;
        std::fill_n(expected.begin(), 10, 1.0f);
        for (std::size_t frame = 10; frame < expected.size(); ++frame)
            expected[frame] = first_attenuated + static_cast<float>(frame - 10) / 4096.0f;
        check_samples(arrangement_samples, expected);
        check_samples(device_samples, expected);
    }
}

TEST_CASE("fractional host loop automation values retain phase across callback partitions",
          "[playback][continuous-host-automation]") {
    const auto map = map_120();
    for (const auto start_tick : {0, 100}) {
        for (const auto curvature : {0.0f, -0.75f, 0.75f}) {
            for (const auto maximum : {64u, 128u, 256u}) {
                CAPTURE(start_tick);
                CAPTURE(curvature, maximum);
                const auto program =
                    take(AutomationProgram::compile(gain_lane(start_tick, curvature), map, 1));
                for (const auto& partition : kPartitions) {
                    CAPTURE(partition);
                    AutomationCursor cursor;
                    std::vector<float> samples;
                    visit_blocks(
                        *map, partition,
                        [&](const TransportSnapshot& block) {
                            std::array<AutomationBlockEvent, 128> events{};
                            AutomationCursorResult result;
                            std::size_t allocations;
                            {
                                test::ScopedRtProcessProbe probe;
                                result = cursor.process(*program, block, events);
                                allocations = probe.allocation_count();
                            }
                            REQUIRE(result.code == AutomationCursorCode::Ok);
                            REQUIRE(result.emitted_events > 0);
                            REQUIRE(events[0].sample_offset == 0);
                            REQUIRE(allocations == 0);
                            for (std::uint8_t index = 0; index < block.range_count; ++index) {
                                const auto end = events.begin() + result.emitted_events;
                                const auto seed =
                                    std::find_if(events.begin(), end, [&](const auto& e) {
                                        return e.sample_offset == block.ranges[index].sample_offset;
                                    });
                                REQUIRE(seed != end);
                                REQUIRE(seed->transition == AutomationTransition::Seed);
                            }
                            std::uint32_t event = 0;
                            for (std::uint32_t frame = 0; frame < block.frame_count; ++frame) {
                                while (event + 1u < result.emitted_events &&
                                       events[event + 1u].sample_offset <= frame)
                                    ++event;
                                samples.push_back(events[event].value);
                            }
                        },
                        maximum);
                    std::vector<float> expected(samples.size());
                    for (std::size_t frame = 0; frame < expected.size(); ++frame) {
                        const auto phase = std::max(0.0, expected_tick(frame) - start_tick) /
                                           (kLoopTicks - start_tick);
                        const auto shaped = phase + curvature * phase * (phase - 1.0);
                        expected[frame] = static_cast<float>(0.2 + 0.6 * shaped);
                    }
                    check_samples(samples, expected);
                }
            }
        }
    }
}

TEST_CASE("fractional host loop ProcessContext starts at the rendered sample beat",
          "[playback][continuous-host-context]") {
    const auto map = map_120();
    for (const auto& partition : kPartitions) {
        CAPTURE(partition);
        std::size_t position = 0;
        visit_blocks(*map, partition, [&](const TransportSnapshot& block) {
            for (std::uint8_t index = 0; index < block.range_count; ++index) {
                const auto& range = block.ranges[index];
                const auto context = format::project_process_context(block, range);
                for (std::uint32_t frame = 0; frame < range.frame_count; ++frame) {
                    const auto tick =
                        (context.position_beats + frame / 24'000.0) * kTicksPerQuarter;
                    REQUIRE_THAT(
                        tick,
                        WithinAbs(expected_tick(position + range.sample_offset + frame), 1.0e-8));
                }
            }
            position += block.frame_count;
        });
    }
}

TEST_CASE("fractional host loop Stretch keeps its ratio and delayed mixer sample clock",
          "[playback][continuous-host-stretch]") {
    constexpr std::size_t source_frames = 24'000;
    auto clip =
        musical_media_clip(100, 0, kTicksPerQuarter, 3, source_frames, {}, TimeConform::Stretch);
    auto track = take(Track::create(TrackInput{.id = {10},
                                               .name = "stretch and delayed gain",
                                               .clips = {clip},
                                               .automation_lanes = {gain_lane()}}));
    auto project = project_with_tracks({track}, {{3, "silence", source_frames, {48'000, 1}}});
    AudioRendererLimits limits;
    // True rate is unity. Interpolating the clipped event window falsely puts
    // the first range outside this narrow, valid prepared ratio interval.
    limits.realtime_stretch_max_time_ratio = 1.01f;
    CompiledFixture compiled(project, map_120(),
                             pool({{3,
                                    audio_data({std::vector<float>(source_frames, 0.0f)}),
                                    project->assets().front().content_hash,
                                    {}}}),
                             limits);
    const auto program = compiled.store.read();
    const auto* compiled_track = program->find_track({10});
    REQUIRE(compiled_track);

    SECTION("out-of-range sample ratios refuse without consuming runtime state") {
        for (const auto block_size : {64u, 1u}) {
            CAPTURE(block_size);
            RealtimeStretchProgramRuntime runtime;
            REQUIRE(runtime.prepare(*program, 48'000.0, 128, 1, limits));
            for (const auto ratio : {0.98, 1.02, 1.0}) {
                CAPTURE(ratio);
                auto block = snapshot(*program, block_size);
                auto& range = block.ranges[0];
                range.host_beat_mapping = true;
                range.has_precise_host_ticks = true;
                range.host_ticks_per_frame = kTicksPerFrame / ratio;
                range.host_tick_end = block_size * range.host_ticks_per_frame;
                REQUIRE(valid_transport_ranges(block));
                Output output(1, block_size);
                RealtimeStretchRenderCode preflight;
                RealtimeStretchRenderCode status;
                std::size_t allocations;
                {
                    test::ScopedRtProcessProbe probe;
                    preflight =
                        runtime.preflight_track(*program, *compiled_track, block, output.view());
                    status = runtime.process_track(*program, *compiled_track,
                                                   compiled_track->mixer(), block, output.view());
                    allocations = probe.allocation_count();
                }
                REQUIRE(allocations == 0);
                const auto expected = ratio == 1.0 ? RealtimeStretchRenderCode::GapIdentityChanged
                                                   : RealtimeStretchRenderCode::ImpossibleRatio;
                REQUIRE(preflight == expected);
                REQUIRE(status == expected);
                for (const auto sample : output.storage[0])
                    REQUIRE(sample == 0.0f);
            }
        }
    }

    SECTION("partial input survives a continuous callback start rounded past its end") {
        for (const auto start_error : {0.0, 2.0e-10}) {
            CAPTURE(start_error);
            RealtimeStretchProgramRuntime runtime;
            REQUIRE(runtime.prepare(*program, 48'000.0, 128, 1, limits));
            for (std::uint32_t frame = 0; frame < 3; ++frame) {
                CAPTURE(frame);
                auto block = snapshot(*program, 1);
                auto& range = block.ranges[0];
                range.host_beat_mapping = true;
                range.has_precise_host_ticks = true;
                // Leave a partial input, then cross its end by much less than
                // the transport continuity tolerance on the next callback.
                const auto start = frame == 0 ? 0.0 : frame - 1.0e-10 + start_error;
                const auto step = frame == 0 ? 1.0 - 1.0e-10 : 1.0;
                range.host_tick_start = range.host_sample_tick_start = start * kTicksPerFrame;
                range.host_ticks_per_frame = step * kTicksPerFrame;
                range.host_tick_end = range.host_tick_start + range.host_ticks_per_frame;
                REQUIRE(valid_transport_ranges(block));
                Output output(1, 1);
                RealtimeStretchRenderCode preflight;
                RealtimeStretchRenderCode status;
                std::size_t allocations;
                {
                    test::ScopedRtProcessProbe probe;
                    preflight =
                        runtime.preflight_track(*program, *compiled_track, block, output.view());
                    status = runtime.process_track(*program, *compiled_track,
                                                   compiled_track->mixer(), block, output.view());
                    allocations = probe.allocation_count();
                }
                const auto expected = frame == 0 ? RealtimeStretchRenderCode::GapIdentityChanged
                                                 : RealtimeStretchRenderCode::Rendered;
                REQUIRE(allocations == 0);
                REQUIRE(preflight == expected);
                REQUIRE(status == expected);
            }
        }
    }

    for (const auto block_size : {64u, 1u}) {
        DYNAMIC_SECTION("fractional loop with " << block_size << " frames per callback") {
            CAPTURE(block_size);
            RealtimeStretchProgramRuntime runtime;
            REQUIRE(runtime.prepare(*program, 48'000.0, 128, 1, limits));
            REQUIRE(runtime.track_uses_realtime_stretch(compiled_track->id()));
            const auto latency = runtime.latency_samples();
            REQUIRE(latency > 0);
            const auto frames = ((latency + 768u + 63u) / 64u) * 64u;
            const std::vector<std::uint32_t> partitions(frames / block_size, block_size);
            std::vector<float> samples;
            visit_blocks(program->tempo_map(), partitions, [&](const TransportSnapshot& block) {
                Output output(1, block.frame_count);
                std::fill(output.storage[0].begin(), output.storage[0].end(), 0.5f);
                RealtimeStretchRenderCode preflight;
                RealtimeStretchRenderCode status;
                std::size_t allocations;
                {
                    test::ScopedRtProcessProbe probe;
                    preflight =
                        runtime.preflight_track(*program, *compiled_track, block, output.view());
                    status = runtime.process_track(*program, *compiled_track,
                                                   compiled_track->mixer(), block, output.view());
                    allocations = probe.allocation_count();
                }
                CAPTURE(block.block_index, preflight, status, latency);
                REQUIRE(allocations == 0);
                REQUIRE((preflight == RealtimeStretchRenderCode::Rendered ||
                         preflight == RealtimeStretchRenderCode::GapIdentityChanged));
                REQUIRE((status == RealtimeStretchRenderCode::Rendered ||
                         status == RealtimeStretchRenderCode::GapIdentityChanged));
                samples.insert(samples.end(), output.storage[0].begin(), output.storage[0].end());
            });
            for (std::size_t frame = 0; frame < samples.size(); ++frame) {
                CAPTURE(frame, latency);
                const auto expected =
                    frame < latency ? 0.0f : 0.5f * expected_gain(frame - latency);
                REQUIRE_THAT(samples[frame], WithinAbs(expected, 2.0e-6f));
            }
        }
    }
}
