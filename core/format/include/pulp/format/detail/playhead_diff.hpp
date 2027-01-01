#pragma once

// Shared helpers for per-block host transport state.
//
// Each format adapter (VST3, AU v2, AU v3, CLAP, AAX) populates the
// transport fields on `ProcessContext` from its host's playhead API. The
// Derived bar and change metadata are format-neutral. Adapters can supply
// explicit field validity as they migrate; callers that still leave the mask
// empty retain the value-based behavior used before validity was exposed.
//
// Pure functions, header-only, no platform dependencies. Tests live in
// `test/test_playhead_diff.cpp`.

#include <pulp/format/processor.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace pulp::format::detail {

/// Per-adapter snapshot of the transport fields that contribute to the
/// `tempo_changed` / `time_sig_changed` / `transport_changed` flags.
/// Adapters keep one instance as a member and pass it to
/// `compute_playhead_changes` once per block.
///
/// Default-constructed = "no previous block" — `apply_first_block()`
/// resets the snapshot in-place so the very first block does not raise
/// spurious change flags. Subsequent blocks diff against the captured
/// state.
struct PlayheadSnapshot {
    bool has_previous = false;
    TransportValidity transport_validity{};
    double tempo_bpm = 0.0;
    int time_sig_numerator = 0;
    int time_sig_denominator = 0;
    bool is_playing = false;
    bool is_recording = false;
    bool is_looping = false;
    double loop_start_beats = 0.0;
    double loop_end_beats = 0.0;
    int64_t position_samples = 0;
    double position_beats = 0.0;
    double sample_rate = 0.0;
    int num_samples = 0;
};

enum class TransportDiffMode : std::uint8_t {
    LegacyValues,
    FieldValidity,
};

/// Conservatively recognize the one backward timeline move that can preserve
/// continuous audio history: arrival at the position predicted by a stable host
/// loop range. The broader `transport_jump` flag remains untouched.
inline bool classify_ordinary_loop_wrap(
    const ProcessContext& ctx,
    const PlayheadSnapshot& previous,
    TransportDiffMode mode) noexcept {
    if (!ctx.transport_jump || !ctx.is_playing || !previous.is_playing ||
        !ctx.is_looping || !previous.is_looping || previous.num_samples <= 0 ||
        !std::isfinite(previous.sample_rate) || previous.sample_rate <= 0.0 ||
        !std::isfinite(previous.tempo_bpm) || previous.tempo_bpm <= 0.0 ||
        !std::isfinite(ctx.tempo_bpm) || ctx.tempo_bpm <= 0.0 ||
        !std::isfinite(previous.position_beats) ||
        !std::isfinite(ctx.position_beats) ||
        !std::isfinite(previous.loop_start_beats) ||
        !std::isfinite(previous.loop_end_beats) ||
        !std::isfinite(ctx.loop_start_beats) ||
        !std::isfinite(ctx.loop_end_beats)) {
        return false;
    }

    if (mode == TransportDiffMode::FieldValidity) {
        constexpr auto has_all = [](TransportValidity validity) noexcept {
            return validity.has(TransportField::Playing) &&
                   validity.has(TransportField::Looping) &&
                   validity.has(TransportField::LoopRange) &&
                   validity.has(TransportField::BeatPosition) &&
                   validity.has(TransportField::Tempo);
        };
        if (!has_all(ctx.transport_validity) ||
            !has_all(previous.transport_validity)) {
            return false;
        }
    }

    const double loop_length = ctx.loop_end_beats - ctx.loop_start_beats;
    if (!(loop_length > 0.0)) return false;

    const double samples_to_beats =
        (static_cast<double>(previous.num_samples) / previous.sample_rate) *
        (previous.tempo_bpm / 60.0);
    const double tolerance = std::max(
        1.0e-9,
        (2.0 / previous.sample_rate) * (previous.tempo_bpm / 60.0));

    // A changing cycle range is a transport edit, not an ordinary wrap.
    if (std::abs(previous.loop_start_beats - ctx.loop_start_beats) > tolerance ||
        std::abs(previous.loop_end_beats - ctx.loop_end_beats) > tolerance) {
        return false;
    }

    const auto inside_loop = [&](double beat) noexcept {
        return beat >= ctx.loop_start_beats - tolerance &&
               beat < ctx.loop_end_beats + tolerance;
    };
    if (!inside_loop(previous.position_beats) ||
        !inside_loop(ctx.position_beats)) {
        return false;
    }

    const double expected_unwrapped = previous.position_beats + samples_to_beats;
    if (expected_unwrapped < ctx.loop_end_beats - tolerance) return false;

    double relative = std::fmod(expected_unwrapped - ctx.loop_start_beats,
                                loop_length);
    if (relative < 0.0) relative += loop_length;
    const double expected_wrapped = ctx.loop_start_beats + relative;
    return std::abs(ctx.position_beats - expected_wrapped) <= tolerance;
}

/// Publish a host-reported bar start in quarter notes. A non-finite value is
/// not a position, so the field stays unavailable. When the position and meter
/// are known, the playhead must also lie in the bar the value starts: a host
/// that reports success with an unfilled or previous-bar downbeat is refused.
/// Call after writing the position and time signature.
inline void set_host_bar_start(ProcessContext& ctx, double quarter_notes) noexcept {
    if (!std::isfinite(quarter_notes))
        return;
    if (ctx.has_transport(TransportField::BeatPosition) &&
        ctx.has_transport(TransportField::TimeSignature) && ctx.time_sig_numerator > 0 &&
        ctx.time_sig_denominator > 0) {
        // Absorbs hosts that derive the bar line from float values.
        constexpr double kTolerance = 1.0e-5;
        const double into_bar = ctx.position_beats - quarter_notes;
        const double bar_length = 4.0 * ctx.time_sig_numerator / ctx.time_sig_denominator;
        if (!(into_bar > -kTolerance && into_bar < bar_length))
            return;
    }
    ctx.bar_start_beats = quarter_notes;
    ctx.transport_validity.set(TransportField::BarStart);
}

/// Decides, block by block, whether a host's bar start can be believed.
///
/// Some hosts report a wrong one. REAPER's Audio Unit host adds the meter's
/// numerator, taken as quarter notes, for every bar since the start of the
/// song, so after a bar of 7/8 or 2/2 its value is off, in later 4/4 bars too.
/// One block cannot tell: a wrong value may still lie inside the bar. Playing
/// on can, because a right value moves exactly when the playhead crosses it.
///
/// A value is used at once and dropped when it contradicts itself. From then on
/// the bar start is unknown until the transport next starts. A wrong value can
/// therefore show for up to about a bar. No host is named here, and a correct
/// host is never dropped.
///
/// Render thread only. Plain fields, no allocation, no lock.
class HostBarStartCheck {
  public:
    /// What the host said about a render's first frame. Beats are quarter notes.
    struct Block {
        double beat = 0.0;
        double reported = 0.0;
        int numerator = 4;
        int denominator = 4;
        bool playing = false;
    };

    /// The bar start to publish, or nothing. A render split into slices asks
    /// again with the same facts and gets the same answer.
    std::optional<double> check(const Block& block) noexcept {
        if (playing_ && block.playing && block.beat == beat_ && block.reported == reported_ &&
            block.numerator == numerator_ && block.denominator == denominator_)
            return answer_;
        return answer_ = judge(block);
    }

    /// How far the last checked render moves the playhead, in quarter notes.
    /// Without it the next block is not compared with that one.
    void advances(double beats) noexcept {
        linked_ = playing_ && std::isfinite(beats);
        expected_ = beat_ + beats;
    }

  private:
    std::optional<double> judge(const Block& block) noexcept {
        if (!std::isfinite(block.reported) || !std::isfinite(block.beat) || block.numerator <= 0 ||
            block.denominator <= 0) {
            // Silence is not a contradiction, but the chain of blocks ends.
            playing_ = playing_ && block.playing;
            linked_ = false;
            return std::nullopt;
        }
        const double bar = 4.0 * block.numerator / block.denominator;
        const double line = bar_line(block, bar);
        const double into_bar = block.beat - line;

        if (!block.playing) {
            playing_ = linked_ = false;
            return !dropped_ && into_bar > -kExact && into_bar < bar ? std::optional(line)
                                                                     : std::nullopt;
        }
        if (!playing_)
            dropped_ = false; // a start
        const bool followed = linked_ && std::abs(block.beat - expected_) < kFollows;
        const bool same_meter = block.numerator == numerator_ && block.denominator == denominator_;
        // Ahead of the playhead, or a whole bar and more behind it. At the
        // next line a host may move on a block late, even as the meter changes.
        if (into_bar < -kNear || (into_bar > bar + kNear && (!followed || same_meter)))
            dropped_ = true;
        if (followed) {
            const bool moved = block.reported != reported_;
            // A new bar cannot have started before the previous block.
            if (moved && line < beat_ - kNear)
                dropped_ = true;
            // The line cannot move while the host's value stands still.
            if (!moved && same_meter && std::abs(line - line_) > kNear && into_bar > kNear)
                dropped_ = true;
        }
        playing_ = true;
        linked_ = false; // until the block's length is known
        beat_ = block.beat;
        reported_ = block.reported;
        line_ = line;
        numerator_ = block.numerator;
        denominator_ = block.denominator;
        if (dropped_ || !(into_bar > -kExact && into_bar < bar))
            return std::nullopt;
        return line;
    }

    static constexpr double kExact = 1.0e-5;   ///< hosts that compute the line in float
    static constexpr double kNear = 1.0e-4;    ///< the same place
    static constexpr double kFollows = 1.0e-3; ///< the next block, not a jump

    /// In meters that count eighths or shorter, a value that counts quarters
    /// runs ahead of the playhead by whole bars at first. Moved back by whole
    /// bars it is the right line, as long as every bar had this meter.
    static double bar_line(const Block& block, double bar) noexcept {
        const double ahead = block.reported - block.beat;
        if (block.denominator <= 4 || !(ahead > kExact))
            return block.reported;
        return block.reported - std::ceil((ahead - kExact) / bar) * bar;
    }

    std::optional<double> answer_;
    bool playing_ = false;
    bool dropped_ = false;
    bool linked_ = false;
    double beat_ = 0.0;
    double expected_ = 0.0;
    double reported_ = 0.0;
    double line_ = 0.0;
    int numerator_ = 0;
    int denominator_ = 0;
};

/// Derive `ctx.bar` from `ctx.position_beats` + the active time
/// signature, when the host does not supply a precomputed bar.
///
/// `bar = floor(position_beats * (time_sig_denominator / 4) /
/// time_sig_numerator)` — matches the formula documented on
/// `ProcessContext::bar`.
///
/// Returns whether a representable bar was derived. Adapters that already
/// have a host-provided bar index (CLAP `bar_number`) should write `ctx.bar`
/// directly and skip this helper. Skips work safely when the time signature is degenerate
/// (numerator <= 0 or denominator <= 0), or the beat position is non-finite
/// or beyond the int64 bar range, by leaving `ctx.bar` at 0.
inline bool derive_bar_from_beats(ProcessContext& ctx) noexcept {
    if (ctx.time_sig_numerator <= 0 || ctx.time_sig_denominator <= 0) {
        ctx.bar = 0;
        return false;
    }
    const double beats_per_bar = static_cast<double>(ctx.time_sig_numerator) *
                                 (4.0 / static_cast<double>(ctx.time_sig_denominator));
    if (beats_per_bar <= 0.0) {
        ctx.bar = 0;
        return false;
    }
    const double bar_d = std::floor(ctx.position_beats / beats_per_bar);
    // A non-finite or out-of-range position has no representable bar; the
    // conversion would be undefined, so the bar stays 0.
    constexpr double kBarLimit = 9223372036854775808.0; // 2^63
    if (!std::isfinite(bar_d) || bar_d >= kBarLimit || bar_d < -kBarLimit) {
        ctx.bar = 0;
        return false;
    }
    ctx.bar = static_cast<int64_t>(bar_d);
    return true;
}

/// Compute the three change-flags by diffing `ctx` against the
/// adapter's previous-block `snapshot`, then update the snapshot in
/// place so the next block's diff is against the values just written.
///
/// First call after a default-constructed snapshot raises no change flags. A
/// validity acquisition or loss counts as a change to that field, while a
/// transport jump requires a position source valid in both snapshots.
///
/// `LegacyValues` preserves change tracking for adapters that have not migrated
/// to field validity. Migrated adapters select `FieldValidity` on every block.
inline void compute_playhead_changes(ProcessContext& ctx,
                                     PlayheadSnapshot& snapshot,
                                     TransportDiffMode mode =
                                         TransportDiffMode::LegacyValues) noexcept {
    const bool explicit_validity = mode == TransportDiffMode::FieldValidity;

    if (!snapshot.has_previous) {
        ctx.tempo_changed = false;
        ctx.time_sig_changed = false;
        ctx.transport_changed = false;
        ctx.transport_jump = false;
        ctx.ordinary_loop_wrap = false;
        // A processor instantiated while the transport is already rolling has
        // no previous block to diff against, but this block still begins a run
        // from its point of view. Reporting no start here would leave a clock
        // or tempo-synced generator with no origin until the user happened to
        // stop and restart the transport.
        ctx.transport_started = explicit_validity
            ? ctx.has_transport(TransportField::Playing) && ctx.is_playing
            : ctx.is_playing;
    } else if (explicit_validity) {
        const auto field_changed = [&](TransportField field,
                                       bool value_changed) noexcept {
            const bool current_valid = ctx.has_transport(field);
            const bool previous_valid = snapshot.transport_validity.has(field);
            return current_valid != previous_valid ||
                   (current_valid && value_changed);
        };

        const bool current_playing_valid =
            ctx.has_transport(TransportField::Playing);
        const bool previous_playing_valid =
            snapshot.transport_validity.has(TransportField::Playing);
        ctx.transport_started = current_playing_valid && ctx.is_playing &&
            (!previous_playing_valid || !snapshot.is_playing);
        ctx.tempo_changed = field_changed(
            TransportField::Tempo, ctx.tempo_bpm != snapshot.tempo_bpm);
        ctx.time_sig_changed = field_changed(
            TransportField::TimeSignature,
            ctx.time_sig_numerator != snapshot.time_sig_numerator ||
                ctx.time_sig_denominator != snapshot.time_sig_denominator);
        ctx.transport_changed =
            field_changed(TransportField::Playing,
                          ctx.is_playing != snapshot.is_playing) ||
            field_changed(TransportField::Recording,
                          ctx.is_recording != snapshot.is_recording) ||
            field_changed(TransportField::Looping,
                          ctx.is_looping != snapshot.is_looping);

        ctx.transport_jump = false;
        const bool samples_valid =
            ctx.has_transport(TransportField::SamplePosition) &&
            snapshot.transport_validity.has(TransportField::SamplePosition);
        const bool playing_valid = current_playing_valid && previous_playing_valid;
        if (samples_valid) {
            const int64_t held = snapshot.position_samples;
            const int64_t advanced =
                snapshot.position_samples + static_cast<int64_t>(snapshot.num_samples);
            if (playing_valid && ctx.is_playing && snapshot.is_playing) {
                ctx.transport_jump = ctx.position_samples != advanced;
            } else {
                // Without authoritative play state, both a parked and a rolling
                // playhead are continuous possibilities.
                ctx.transport_jump = ctx.position_samples != held &&
                                     ctx.position_samples != advanced;
            }
        } else {
            const bool beats_valid =
                ctx.has_transport(TransportField::BeatPosition) &&
                snapshot.transport_validity.has(TransportField::BeatPosition);
            const bool tempo_valid =
                snapshot.transport_validity.has(TransportField::Tempo) &&
                snapshot.tempo_bpm > 0.0 && std::isfinite(snapshot.tempo_bpm);
            const bool can_predict = beats_valid && tempo_valid &&
                snapshot.sample_rate > 0.0 && snapshot.num_samples > 0;
            if (can_predict) {
                const double expected_delta =
                    (static_cast<double>(snapshot.num_samples) /
                     snapshot.sample_rate) * (snapshot.tempo_bpm / 60.0);
                const double expected = snapshot.position_beats + expected_delta;
                const bool continuous =
                    std::abs(ctx.position_beats - expected) <= 1.0e-9;
                const bool held =
                    std::abs(ctx.position_beats - snapshot.position_beats) <= 1.0e-9;
                if (playing_valid && ctx.is_playing && snapshot.is_playing) {
                    ctx.transport_jump = !continuous;
                } else {
                    ctx.transport_jump = !(continuous || held);
                }
            } else if (beats_valid && playing_valid &&
                       !ctx.is_playing && !snapshot.is_playing) {
                ctx.transport_jump =
                    ctx.position_beats != snapshot.position_beats;
            }
        }
    } else {
        // false -> true on is_playing. Note this is independent of
        // transport_jump: pressing play at a parked position leaves the
        // position unchanged, so a jump is not reported and must not be.
        ctx.transport_started = ctx.is_playing && !snapshot.is_playing;
        ctx.tempo_changed = (ctx.tempo_bpm != snapshot.tempo_bpm);
        ctx.time_sig_changed =
            (ctx.time_sig_numerator != snapshot.time_sig_numerator) ||
            (ctx.time_sig_denominator != snapshot.time_sig_denominator);
        ctx.transport_changed =
            (ctx.is_playing != snapshot.is_playing) ||
            (ctx.is_recording != snapshot.is_recording) ||
            (ctx.is_looping != snapshot.is_looping);
        const bool has_sample_position =
            ctx.position_samples != 0 || snapshot.position_samples != 0;
        if (has_sample_position) {
            const int64_t held = snapshot.position_samples;
            const int64_t advanced =
                snapshot.position_samples + static_cast<int64_t>(snapshot.num_samples);
            if (ctx.is_playing && snapshot.is_playing) {
                ctx.transport_jump = ctx.position_samples != advanced;
            } else if (ctx.transport_changed && (ctx.is_playing || snapshot.is_playing)) {
                ctx.transport_jump = ctx.position_samples != held &&
                                     ctx.position_samples != advanced;
            } else {
                ctx.transport_jump = ctx.position_samples != held;
            }
        } else {
            const bool has_beat_position =
                ctx.position_beats != 0.0 || snapshot.position_beats != 0.0;
            if (has_beat_position && (ctx.is_playing || snapshot.is_playing) &&
                snapshot.sample_rate > 0.0 && snapshot.num_samples > 0 &&
                snapshot.tempo_bpm > 0.0) {
                const double expected_delta =
                    (static_cast<double>(snapshot.num_samples) / snapshot.sample_rate) *
                    (snapshot.tempo_bpm / 60.0);
                const double expected = snapshot.position_beats + expected_delta;
                const bool continuous =
                    std::abs(ctx.position_beats - expected) <= 1.0e-9;
                const bool held =
                    std::abs(ctx.position_beats - snapshot.position_beats) <= 1.0e-9;
                ctx.transport_jump = (ctx.is_playing && snapshot.is_playing)
                    ? !continuous
                    : !(continuous || held);
            } else if (has_beat_position) {
                ctx.transport_jump = ctx.position_beats != snapshot.position_beats;
            } else {
                ctx.transport_jump = false;
            }
        }
    }

    if (snapshot.has_previous) {
        ctx.ordinary_loop_wrap =
            classify_ordinary_loop_wrap(ctx, snapshot, mode);
    }

    snapshot.has_previous = true;
    snapshot.transport_validity = ctx.transport_validity;
    snapshot.tempo_bpm = ctx.tempo_bpm;
    snapshot.time_sig_numerator = ctx.time_sig_numerator;
    snapshot.time_sig_denominator = ctx.time_sig_denominator;
    snapshot.is_playing = ctx.is_playing;
    snapshot.is_recording = ctx.is_recording;
    snapshot.is_looping = ctx.is_looping;
    snapshot.loop_start_beats = ctx.loop_start_beats;
    snapshot.loop_end_beats = ctx.loop_end_beats;
    snapshot.position_samples = ctx.position_samples;
    snapshot.position_beats = ctx.position_beats;
    snapshot.sample_rate = ctx.sample_rate;
    snapshot.num_samples = ctx.num_samples;
}

} // namespace pulp::format::detail
