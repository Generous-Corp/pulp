#include <pulp/playback/tempo_sync.hpp>
#include <pulp/playback/transport.hpp>

#include "timebase_test_helpers.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <cstdint>
#include <limits>

using namespace pulp::playback;
using namespace pulp::timebase;

namespace {

constexpr double kTempo = 120.0;
constexpr RationalRate kSampleRate{48'000, 1};
constexpr double kTicksPerFrame = kTicksPerQuarter * kTempo / (60.0 * kSampleRate.numerator);

class RoundedTempoSyncSource final : public TempoSyncSource {
  public:
    TempoSyncHostTime time(std::int64_t micros) const noexcept {
        return make_host_time(micros);
    }

    TempoSyncError capture_audio_block(const TempoSyncBlockRequest& request,
                                       TempoSyncBlockState& state) noexcept override {
        ++capture_count;
        last_command = request.command;

        std::int64_t end = 0;
        if (!tempo_sync_block_end_host_time_micros(request, end))
            return TempoSyncError::InvalidRequest;
        const auto start = request.output_host_time_micros;
        const auto beat = beat_at_anchor + beats_elapsed(start - anchor_micros);
        if (last_command.request_tempo) {
            anchor_micros = start;
            beat_at_anchor = beat;
            tempo = last_command.tempo_bpm;
        }
        if (last_command.request_playing)
            playing = last_command.playing;

        state.tempo_bpm = tempo;
        state.beat_start = static_cast<double>(beat);
        state.beat_end = static_cast<double>(beat + beats_elapsed(end - start));
        state.is_playing = playing;
        state.is_playing_at_host_time_micros = start;
        return TempoSyncError::None;
    }

    long double beats_elapsed(std::int64_t micros) const noexcept {
        return micros * static_cast<long double>(tempo) / 60'000'000.0L;
    }

    long double beat_at_anchor = 0.0L;
    std::int64_t anchor_micros = 0;
    double tempo = kTempo;
    bool playing = true;
    std::uint32_t capture_count = 0;
    TempoSyncCommand last_command{};
};

struct CallbackFixture {
    explicit CallbackFixture(LoopRegion loop = {}, std::uint32_t max_frames = 48) {
        MasterTransportConfig config;
        config.max_buffer_size = max_frames;
        config.tempo_sync_source = &source;
        config.loop = loop;
        REQUIRE(transport.prepare(map, config) == TransportError::None);
    }

    TransportSnapshot begin(std::uint32_t frames, std::int64_t micros) {
        TransportSnapshot snapshot;
        REQUIRE(transport.begin_block(frames, source.time(micros), snapshot) ==
                TransportError::None);
        REQUIRE(valid_transport_ranges(snapshot));
        return snapshot;
    }

    CompiledTempoMap map =
        require_compiled_tempo_map(std::array{TempoPoint{{0}, kTempo}}, kSampleRate);
    RoundedTempoSyncSource source;
    MasterTransport transport;
};

} // namespace

TEST_CASE("rounded host callbacks keep a frame-exact sample clock", "[playback][host-clock]") {
    CallbackFixture fixture;
    auto previous = fixture.begin(1, 0);

    const std::array<std::int64_t, 4> boundaries{21, 42, 63, 83};
    std::uint32_t elapsed_frames = 0;
    for (const auto micros : boundaries) {
        CAPTURE(micros);
        const auto next = fixture.begin(1, micros);
        ++elapsed_frames;
        CHECK(next.block_index == previous.block_index + 1);
        CHECK(next.playback_epoch == previous.playback_epoch);
        CHECK(next.ranges[0].host_sample_tick_start ==
              Catch::Approx(elapsed_frames * kTicksPerFrame));
        CHECK(next.ranges[0].host_tick_start == previous.ranges[0].host_tick_end);
        CHECK(next.ranges[0].host_ticks_per_frame == Catch::Approx(kTicksPerFrame));
        previous = next;
    }
}

TEST_CASE("a confirmed host gap skips a block and reanchors", "[playback][host-clock]") {
    CallbackFixture fixture;
    const auto first = fixture.begin(48, 0);
    const auto after_gap = fixture.begin(1, 1'021);

    CHECK(after_gap.block_index == first.block_index + 2);
    CHECK(after_gap.playback_epoch == first.playback_epoch);
    CHECK_FALSE(after_gap.reset_requested);
    const auto& range = after_gap.ranges[0];
    const auto expected_start = 1'021.0 * kTempo * kTicksPerQuarter / 60'000'000.0;
    CHECK(range.host_sample_tick_start == Catch::Approx(expected_start));
    CHECK(range.host_ticks_per_frame == Catch::Approx(kTicksPerFrame));

    const auto next = fixture.begin(1, 1'042);
    CHECK(next.block_index == after_gap.block_index + 1);
    CHECK(next.ranges[0].host_sample_tick_start == Catch::Approx(expected_start + kTicksPerFrame));
}

TEST_CASE("token refusal preserves retries with proven continuity", "[playback][host-clock]") {
    CallbackFixture fixture;
    auto snapshot = fixture.begin(48, 0);
    const auto first_index = snapshot.block_index;
    const auto playhead = fixture.transport.playhead();
    RoundedTempoSyncSource foreign_source;

    CHECK(fixture.transport.begin_block(48, snapshot) == TransportError::TempoSyncHostTimeRequired);
    CHECK(fixture.transport.begin_block(48, foreign_source.time(1'000), snapshot) ==
          TransportError::TempoSyncHostTimeRequired);
    CHECK(fixture.source.capture_count == 1);
    CHECK(snapshot.block_index == first_index);
    CHECK(fixture.transport.playhead() == playhead);

    const auto retry_time = GENERATE(999, 1'001, 1'002);
    CAPTURE(retry_time);
    const auto retry = fixture.begin(48, retry_time);
    CHECK(fixture.source.capture_count == 2);
    CHECK(retry.block_index == first_index + (retry_time == 1'002 ? 2 : 1));
    CHECK(retry.playback_epoch == playhead.playback_epoch);
}

TEST_CASE("a stopped capture tail detects skipped host callbacks", "[playback][host-clock]") {
    const auto elapsed = GENERATE(0, 980, 981, 1'000, 1'019, 1'020);
    const auto start = GENERATE(std::int64_t{0}, std::numeric_limits<std::int64_t>::max() - 4'000);
    CAPTURE(elapsed, start);

    CallbackFixture fixture;
    fixture.source.anchor_micros = start;
    const auto playing = fixture.begin(48, start);
    REQUIRE(fixture.transport.set_playing(false) == TransportError::None);
    const auto stopped = fixture.begin(48, start + 1'000);
    REQUIRE_FALSE(stopped.is_playing);
    CHECK(stopped.block_index == playing.block_index + 1);

    const auto tail = fixture.begin(48, start + 1'000 + elapsed);
    const bool missing_input = elapsed <= 980 || elapsed >= 1'020;
    CHECK(tail.block_index == stopped.block_index + (missing_input ? 2 : 1));
    CHECK(tail.playback_epoch == stopped.playback_epoch);
    CHECK_FALSE(tail.is_playing);
    CHECK(tail.ranges[0].host_ticks_per_frame == 0.0);
    CHECK(tail.ranges[0].monotonic_end == stopped.ranges[0].monotonic_end);
}

TEST_CASE("fractional loop cuts clip events without stretching the sample clock",
          "[playback][host-clock]") {
    CallbackFixture fixture({true, {0}, {1'000}}, 4);
    fixture.source.beat_at_anchor = (1'000.0L - 2.5L * kTicksPerFrame) / kTicksPerQuarter;
    const auto block = fixture.begin(4, 0);
    REQUIRE(block.range_count == 2);
    const auto& before = block.ranges[0];
    const auto& after = block.ranges[1];

    CHECK(before.frame_count == 3);
    CHECK(after.sample_offset == 3);
    CHECK(after.frame_count == 1);
    CHECK(before.host_tick_end == 1'000.0);
    CHECK(after.host_tick_start == 0.0);
    CHECK(after.host_tick_end == Catch::Approx(1.5 * kTicksPerFrame));
    CHECK(before.host_ticks_per_frame == Catch::Approx(kTicksPerFrame));
    CHECK(after.host_ticks_per_frame == Catch::Approx(kTicksPerFrame));
    CHECK(after.host_sample_tick_start == Catch::Approx(0.5 * kTicksPerFrame));
    CHECK(static_cast<double>(host_mapped_document_sample_at_output_offset(
              after, fixture.map, 0)) == Catch::Approx(0.5));
    CHECK(static_cast<double>(host_mapped_document_sample_at_output_offset(
              after, fixture.map, 1)) == Catch::Approx(1.5));
    CHECK(after.playback_epoch == before.playback_epoch);
    CHECK(after.loop_pass_index == before.loop_pass_index + 1);
    CHECK(after.discontinuity);

    std::uint32_t offset = 99;
    CHECK_FALSE(host_mapped_output_offset_for_tick(before, {1'000}, offset));
    REQUIRE(host_mapped_output_offset_for_tick(after, {0}, offset));
    CHECK(offset == 0);
}

TEST_CASE("a refused host projection preserves the last accepted block", "[playback][host-clock]") {
    CallbackFixture fixture({true, {0}, {2'000}});
    auto snapshot = fixture.begin(48, 0);
    const auto first = snapshot;
    const auto playhead = fixture.transport.playhead();

    REQUIRE(fixture.transport.set_tempo_sync_tempo(240.0) == TransportError::None);
    REQUIRE(fixture.transport.begin_block(48, fixture.source.time(1'000), snapshot) ==
            TransportError::LoopTooShortForMaximumBlock);
    CHECK(fixture.source.last_command.request_tempo);
    CHECK(snapshot.block_index == first.block_index);
    CHECK(snapshot.frame_count == first.frame_count);
    CHECK(snapshot.ranges[0].host_tick_end == first.ranges[0].host_tick_end);
    CHECK(fixture.transport.playhead() == playhead);

    const auto retry = fixture.begin(16, 1'000);
    CHECK_FALSE(fixture.source.last_command.request_tempo);
    CHECK(retry.block_index == first.block_index + 2);
    CHECK(retry.playback_epoch == first.playback_epoch);
    CHECK(retry.ranges[0].host_sample_tick_start == first.ranges[0].host_tick_end);
    CHECK(retry.ranges[0].host_ticks_per_frame == Catch::Approx(2 * kTicksPerFrame));
    CHECK(retry.ranges[0].monotonic_start == first.ranges[0].monotonic_end);
}
