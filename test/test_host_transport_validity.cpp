#include <limits>
#include <catch2/catch_test_macros.hpp>

#include <pulp/format/adapter_boundary.hpp>
#include <pulp/format/detail/playhead_diff.hpp>

using namespace pulp::format;

namespace {

ProcessContext base_context() {
    ProcessContext ctx;
    ctx.sample_rate = 48000.0;
    ctx.num_samples = 64;
    ctx.process_mode = ProcessMode::Realtime;
    return ctx;
}

} // namespace

TEST_CASE("host transport mapper preserves partial valid zero values",
          "[format][boundary][transport][validity]") {
    boundary::HostTransport transport;
    transport.validity.set(TransportField::BeatPosition);
    transport.validity.set(TransportField::SamplePosition);
    transport.validity.set(TransportField::LoopRange);
    transport.validity.set(TransportField::Bar);
    transport.validity.set(TransportField::HostTime);

    ProcessContext ctx = base_context();
    detail::PlayheadSnapshot snapshot;
    boundary::apply_host_transport(ctx, transport, snapshot);

    CHECK(ctx.position_beats == 0.0);
    CHECK(ctx.position_samples == 0);
    CHECK(ctx.loop_start_beats == 0.0);
    CHECK(ctx.loop_end_beats == 0.0);
    CHECK(ctx.bar == 0);
    CHECK(ctx.host_time_ns == 0);
    CHECK(ctx.has_transport(TransportField::BeatPosition));
    CHECK(ctx.has_transport(TransportField::SamplePosition));
    CHECK(ctx.has_transport(TransportField::LoopRange));
    CHECK(ctx.has_transport(TransportField::Bar));
    CHECK(ctx.has_transport(TransportField::HostTime));
    CHECK_FALSE(ctx.has_transport(TransportField::Playing));
    CHECK_FALSE(ctx.has_transport(TransportField::Tempo));
    CHECK_FALSE(ctx.has_transport(TransportField::TimeSignature));
    CHECK_FALSE(ctx.has_transport(TransportField::FrameRate));
}

TEST_CASE("host transport mapper derives bar only from valid prerequisites",
          "[format][boundary][transport][validity]") {
    boundary::HostTransport transport;
    transport.position_beats = 8.0;
    transport.time_sig_numerator = 4;
    transport.time_sig_denominator = 4;

    SECTION("both prerequisites are valid") {
        transport.validity.set(TransportField::BeatPosition);
        transport.validity.set(TransportField::TimeSignature);
        ProcessContext ctx = base_context();
        detail::PlayheadSnapshot snapshot;
        boundary::apply_host_transport(ctx, transport, snapshot);
        CHECK(ctx.bar == 2);
        CHECK(ctx.has_transport(TransportField::Bar));
    }

    SECTION("beat position is unavailable") {
        transport.validity.set(TransportField::TimeSignature);
        ProcessContext ctx = base_context();
        detail::PlayheadSnapshot snapshot;
        boundary::apply_host_transport(ctx, transport, snapshot);
        CHECK_FALSE(ctx.has_transport(TransportField::Bar));
    }

    SECTION("time signature is unavailable") {
        transport.validity.set(TransportField::BeatPosition);
        ProcessContext ctx = base_context();
        detail::PlayheadSnapshot snapshot;
        boundary::apply_host_transport(ctx, transport, snapshot);
        CHECK_FALSE(ctx.has_transport(TransportField::Bar));
    }
}

TEST_CASE("empty host transport leaves compatibility defaults unavailable",
          "[format][boundary][transport][validity]") {
    ProcessContext ctx = base_context();
    detail::PlayheadSnapshot snapshot;
    boundary::apply_host_transport(ctx, {}, snapshot);

    CHECK(ctx.tempo_bpm == 120.0);
    CHECK(ctx.position_beats == 0.0);
    CHECK(ctx.position_samples == 0);
    CHECK(ctx.time_sig_numerator == 4);
    CHECK(ctx.time_sig_denominator == 4);
    CHECK(ctx.transport_validity.empty());
}

TEST_CASE("host transport mapper tracks validity acquisition and loss",
          "[format][boundary][transport][validity]") {
    detail::PlayheadSnapshot snapshot;

    ProcessContext absent = base_context();
    boundary::apply_host_transport(absent, {}, snapshot);
    CHECK_FALSE(absent.tempo_changed);

    boundary::HostTransport available_transport;
    available_transport.validity.set(TransportField::Tempo);
    available_transport.tempo_bpm = absent.tempo_bpm;
    ProcessContext acquired = base_context();
    boundary::apply_host_transport(acquired, available_transport, snapshot);
    CHECK(acquired.tempo_changed);

    ProcessContext lost = base_context();
    boundary::apply_host_transport(lost, {}, snapshot);
    CHECK(lost.tempo_changed);
    CHECK_FALSE(lost.transport_jump);
}

TEST_CASE("host transport mapper publishes only a supplied, finite bar start",
          "[format][boundary][transport][validity]") {
    // One 4/4 bar, then 3/4: the bar holding beat 5 starts at 4, where a
    // constant-3/4 count from beat 0 would say 3.
    boundary::HostTransport transport;
    transport.position_beats = 5.0;
    transport.time_sig_numerator = 3;
    transport.time_sig_denominator = 4;
    transport.validity.set(TransportField::BeatPosition);
    transport.validity.set(TransportField::TimeSignature);

    const auto apply = [](const boundary::HostTransport& source) {
        ProcessContext ctx;
        pulp::format::detail::PlayheadSnapshot snapshot;
        boundary::apply_host_transport(ctx, source, snapshot);
        return ctx;
    };

    const auto absent = apply(transport);
    CHECK_FALSE(absent.has_transport(TransportField::BarStart));
    CHECK(absent.bar_start_beats == 0.0);

    transport.validity.set(TransportField::BarStart);
    transport.bar_start_beats = 4.0;
    const auto supplied = apply(transport);
    CHECK(supplied.has_transport(TransportField::BarStart));
    CHECK(supplied.bar_start_beats == 4.0);
    CHECK(supplied.bar == absent.bar);

    for (const double bad :
         {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
          -std::numeric_limits<double>::infinity()}) {
        CAPTURE(bad);
        transport.bar_start_beats = bad;
        const auto refused = apply(transport);
        CHECK_FALSE(refused.has_transport(TransportField::BarStart));
        CHECK(refused.bar_start_beats == 0.0);
    }
}

TEST_CASE("bar start appearing, moving or disappearing raises no transport flag",
          "[format][boundary][transport][validity]") {
    pulp::format::detail::PlayheadSnapshot snapshot;
    boundary::HostTransport transport;
    transport.is_playing = true;
    transport.validity.set(TransportField::Playing);
    transport.validity.set(TransportField::SamplePosition);

    std::int64_t sample = 0;
    const auto block = [&](bool supplied, double bar_start) {
        ProcessContext ctx;
        ctx.sample_rate = 48000.0;
        ctx.num_samples = 64;
        transport.position_samples = sample;
        sample += 64;
        transport.validity.set(TransportField::BarStart, supplied);
        transport.bar_start_beats = bar_start;
        boundary::apply_host_transport(ctx, transport, snapshot);
        return ctx;
    };

    (void)block(false, 0.0);
    for (const auto& ctx : {block(true, 4.0), block(true, 7.0), block(false, 0.0)}) {
        CHECK_FALSE(ctx.transport_jump);
        CHECK_FALSE(ctx.transport_changed);
        CHECK_FALSE(ctx.time_sig_changed);
        CHECK_FALSE(ctx.tempo_changed);
        CHECK_FALSE(ctx.transport_started);
        CHECK_FALSE(ctx.should_reset_dsp_state());
    }
}

TEST_CASE("host bar start accepts the final instants before a bar boundary",
          "[format][boundary][transport][validity]") {
    ProcessContext ctx = base_context();
    ctx.position_beats = 3.999995;
    ctx.time_sig_numerator = 4;
    ctx.time_sig_denominator = 4;
    ctx.transport_validity.set(TransportField::BeatPosition);
    ctx.transport_validity.set(TransportField::TimeSignature);

    detail::set_host_bar_start(ctx, 0.0);

    CHECK(ctx.has_transport(TransportField::BarStart));
    CHECK(ctx.bar_start_beats == 0.0);
}
