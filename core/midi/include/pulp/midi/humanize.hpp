#pragma once

#include <pulp/midi/utility_contract.hpp>
#include <pulp/timebase/coordinate_random.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace pulp::midi {

/// Seeded timing and velocity jitter over note attacks.
///
/// Timing jitter is a forward-only delay in
/// `[minimum_timing_samples, timing_samples]`. A kernel on
/// the audio thread cannot emit an event earlier than it arrived, so a
/// symmetric jitter would only be expressible by delaying the whole stream;
/// a forward delay keeps the kernel causal and keeps latency equal to the
/// declared bound rather than hiding it.
///
/// Both jitter draws come from `timebase::coordinate_random` over the event's
/// absolute sample position, so the same authored note receives the same jitter
/// no matter how the caller partitions its blocks.
struct HumanizeSpec {
    std::int64_t timing_samples = 0;
    std::uint8_t velocity_amount = 0;
    std::uint64_t seed = 0;
    std::int64_t minimum_timing_samples = 0;
    constexpr auto operator<=>(const HumanizeSpec&) const = default;
};

/// Symmetric jitter constrained to the supplied block. This mode depends on
/// block boundaries and preserves the signed SplitMix64 sequence used by
/// legacy patches. Use Humanize for forward timing across blocks.
struct WithinBlockHumanizeSpec {
    double timing_samples = 0;
    float velocity_amount = 0;
    std::uint64_t seed = 0;
};

/// Append transformed MIDI 1 short messages, retaining insertion order.
/// The caller sorts if it needs chronological order and routes sidecars
/// separately. Use distinct buffers, and reserve and limit output on a
/// real-time thread. Reset attack_sequence when starting a new stream.
inline MidiUtilityProcessReport humanize_within_block(const MidiBuffer& input, MidiBuffer& output,
                                                      WithinBlockHumanizeSpec spec,
                                                      std::int32_t block_samples,
                                                      std::uint64_t& attack_sequence) {
    if (&input == &output || block_samples <= 0 || !std::isfinite(spec.timing_samples) ||
        spec.timing_samples < 0 || spec.timing_samples > std::numeric_limits<std::int32_t>::max() ||
        !std::isfinite(spec.velocity_amount) || spec.velocity_amount < 0 ||
        spec.velocity_amount > 127)
        return {0, input.size(), 0, false};

    constexpr std::size_t kMaxTimedEvents = 1024;
    const auto is_attack = [](const MidiEvent& event) {
        return event.is_note_on() && event.velocity() != 0;
    };
    const auto is_release = [](const MidiEvent& event) {
        return event.is_note_off() || (event.is_note_on() && event.velocity() == 0);
    };
    const auto signed_draw = [](std::uint64_t hash) {
        return static_cast<float>(hash >> 40) * (1.0f / 8388608.0f) - 1.0f;
    };

    // A reverse pass bounds the work at full capacity. Larger offline inputs
    // keep their timing and still receive the same attack velocity draws.
    std::array<std::int32_t, kMaxTimedEvents> release_after_attack;
    const bool move_timing = input.size() <= release_after_attack.size();
    if (move_timing) {
        std::array<std::int32_t, 16 * 128> next_release;
        next_release.fill(-1);
        for (auto index = input.size(); index-- > 0;) {
            const auto& event = input[index];
            if (!is_release(event) && !is_attack(event))
                continue;
            const auto key = utility_detail::key_index(event.channel(), event.note());
            if (is_release(event))
                next_release[key] = event.sample_offset;
            else
                release_after_attack[index] = next_release[key];
        }
    }

    MidiUtilityProcessReport report;
    std::int32_t preceding_release = -1;
    for (std::size_t index = 0; index < input.size(); ++index) {
        auto event = input[index];
        if (is_attack(event)) {
            const auto timing_draw = timebase::detail::mix_coordinate(
                spec.seed ^ (static_cast<std::uint64_t>(event.note()) << 8) ^ attack_sequence++);
            const auto velocity_draw = timebase::detail::mix_coordinate(timing_draw);
            auto position = static_cast<std::int64_t>(event.sample_offset);
            if (move_timing)
                position += std::llround(signed_draw(timing_draw) * spec.timing_samples);
            position = std::clamp<std::int64_t>(position, 0, block_samples - 1);
            position = std::max<std::int64_t>(position, preceding_release);
            if (move_timing && release_after_attack[index] >= 0) {
                const auto release = release_after_attack[index];
                const auto bound =
                    release > event.sample_offset ? release - 1 : event.sample_offset;
                position = std::min<std::int64_t>(position, bound);
            }
            const auto velocity =
                event.velocity() + std::lround(signed_draw(velocity_draw) * spec.velocity_amount);
            event = MidiEvent::note_on(event.channel(), event.note(),
                                       static_cast<std::uint8_t>(std::clamp(velocity, 1L, 127L)));
            event.sample_offset = static_cast<std::int32_t>(position);
        } else if (is_release(event)) {
            preceding_release = event.sample_offset;
        }
        if (output.add(event)) {
            ++report.emitted;
        } else {
            ++report.dropped;
            report.complete = false;
        }
    }
    return report;
}

/// `MaximumPendingAttacks` bounds how many attacks can sit in the jitter window
/// at once. It is deliberately a polyphony bound rather than the whole 16x128
/// key space: the key space would make the kernel a 64 KiB object and would put
/// a 2048-slot scan on the audio thread for every event, to buy headroom no
/// keyboard can reach.
template <std::size_t MaximumPendingAttacks = 128> class Humanize {
  public:
    /// Random streams are separated so changing one amount cannot shift the
    /// other's draw for the same note.
    static constexpr std::uint64_t kTimingStream = 1;
    static constexpr std::uint64_t kVelocityStream = 2;

    static constexpr MidiUtilityContract contract() noexcept {
        return {1, MaximumPendingAttacks, MidiUtilityOverflowPolicy::FailOpenBalanced,
                MidiUtilitySameSampleOrder::InputStable,
                MidiUtilityTransportRequirement::FlushOnDiscontinuity};
    }

    static constexpr bool valid_spec(HumanizeSpec spec) noexcept {
        return spec.minimum_timing_samples >= 0 &&
               spec.minimum_timing_samples <= spec.timing_samples && spec.velocity_amount <= 127;
    }

    /// True when the spec cannot change any event, which is the kernel's
    /// declared bypass identity.
    static constexpr bool is_identity(HumanizeSpec spec) noexcept {
        return valid_spec(spec) && spec.timing_samples == 0 && spec.velocity_amount == 0;
    }

    explicit constexpr Humanize(HumanizeSpec spec = {}) noexcept
        : spec_(spec), valid_(valid_spec(spec)) {}

    constexpr bool valid() const noexcept {
        return valid_;
    }

    constexpr HumanizeSpec spec() const noexcept {
        return spec_;
    }

    /// The absolute sample position at which `absolute` is emitted, derived
    /// only from the spec and the event's own coordinate. Exposed so a test or
    /// a UI can predict the schedule without pushing events through the
    /// kernel.
    static std::int64_t jittered_position(HumanizeSpec spec, std::uint8_t channel,
                                          std::uint8_t note, std::int64_t absolute) noexcept {
        if (spec.timing_samples <= 0)
            return absolute;
        const auto width =
            static_cast<std::uint64_t>(spec.timing_samples - spec.minimum_timing_samples) + 1;
        const auto draw = draw_value(spec.seed, channel, note, absolute, kTimingStream, width);
        return utility_detail::saturating_sample_add(absolute, spec.minimum_timing_samples +
                                                                   static_cast<std::int64_t>(draw));
    }

    /// The velocity `velocity` becomes, derived only from the spec and the
    /// event's own coordinate. Never returns 0, because 0 would silently turn
    /// an attack into a release.
    static std::uint8_t jittered_velocity(HumanizeSpec spec, std::uint8_t channel,
                                          std::uint8_t note, std::int64_t absolute,
                                          std::uint8_t velocity) noexcept {
        if (spec.velocity_amount == 0)
            return velocity;
        const auto span = static_cast<std::uint64_t>(spec.velocity_amount) * 2 + 1;
        const auto draw = draw_value(spec.seed, channel, note, absolute, kVelocityStream, span);
        const auto offset =
            static_cast<std::int32_t>(draw) - static_cast<std::int32_t>(spec.velocity_amount);
        return static_cast<std::uint8_t>(std::clamp(static_cast<std::int32_t>(velocity) + offset, 1, 127));
    }

    MidiUtilityProcessReport process(const MidiBuffer& input, MidiBuffer& output,
                                     timebase::SamplePosition block_start,
                                     std::int32_t block_samples) noexcept {
        if (utility_detail::blocks_alias(input, output))
            return {0, input.size(), 0, false};
        utility_detail::clear_output(output);
        MidiUtilityProcessReport report;
        if (!utility_detail::ready(output) || !valid_ || block_samples < 0) {
            report.dropped = input.size();
            report.complete = false;
            return report;
        }
        const std::int64_t block_end =
            utility_detail::saturating_sample_add(block_start.value, block_samples);
        for (const auto& event : input) {
            const auto absolute =
                utility_detail::saturating_sample_add(block_start.value, event.sample_offset);
            emit_due_before(absolute, block_start, output, report);
            const bool is_attack = event.is_note_on() && event.velocity() != 0;
            const bool is_release =
                event.is_note_off() || (event.is_note_on() && event.velocity() == 0);
            if (is_attack) {
                schedule_attack(event, absolute, block_start, output, report);
            } else if (is_release) {
                // An authored release can arrive before its own jittered attack
                // has fired. Pulling the attack back to just before the release
                // keeps the note audible and keeps the pair balanced instead of
                // emitting an orphaned note-off.
                const int key = utility_detail::key_index(event.channel(), event.note());
                clamp_pending_against_release(key, absolute, block_start, output, report);
                utility_detail::emit(output, event, report);
            } else {
                utility_detail::emit(output, event, report);
            }
        }
        emit_due_before(block_end, block_start, output, report);
        utility_detail::copy_sidecars(input, output, report);
        output.sort();
        return report;
    }

    /// Emit every attack still waiting in the jitter window. The caller passes
    /// the block the flush belongs to so the released attacks keep sample
    /// offsets inside it.
    MidiUtilityProcessReport flush(MidiBuffer& output, timebase::SamplePosition block_start) noexcept {
        utility_detail::clear_output(output);
        MidiUtilityProcessReport report;
        if (!utility_detail::ready(output)) {
            report.complete = false;
            return report;
        }
        for (auto& slot : pending_) {
            if (!slot.active)
                continue;
            if (!emit_pending(slot, slot.scheduled, block_start, output, report)) {
                ++report.deferred;
                report.complete = false;
                return report;
            }
        }
        report.complete = empty();
        if (report.complete && pending_spec_) {
            spec_ = *pending_spec_;
            valid_ = true;
            pending_spec_.reset();
        }
        return report;
    }

    MidiUtilityProcessReport reset(MidiBuffer& output,
                                   timebase::SamplePosition block_start) noexcept {
        return flush(output, block_start);
    }

    MidiUtilityProcessReport replace_spec(HumanizeSpec spec, MidiBuffer& output,
                                          timebase::SamplePosition block_start) noexcept {
        if (!valid_spec(spec)) {
            utility_detail::clear_output(output);
            return {0, 0, 0, false};
        }
        auto report = flush(output, block_start);
        if (report.complete) {
            spec_ = spec;
            valid_ = true;
            pending_spec_.reset();
        } else {
            pending_spec_ = spec;
        }
        return report;
    }

    /// Change the spec used to schedule future attacks without disturbing
    /// attacks already materialized in the pending queue. Their final velocity
    /// and scheduled position are stored in each slot, so changing the source
    /// spec cannot reinterpret or drop them.
    bool update_spec_for_future_attacks(HumanizeSpec spec) noexcept {
        if (!valid_spec(spec))
            return false;
        spec_ = spec;
        valid_ = true;
        pending_spec_.reset();
        return true;
    }

    bool empty() const noexcept {
        for (const auto& slot : pending_)
            if (slot.active)
                return false;
        return true;
    }

  private:
    struct Pending {
        MidiEvent event{};
        std::int64_t scheduled = 0;
        int key = 0;
        bool active = false;
    };

    Pending* find_pending(int key) noexcept {
        for (auto& slot : pending_)
            if (slot.active && slot.key == key)
                return &slot;
        return nullptr;
    }

    Pending* free_pending() noexcept {
        for (auto& slot : pending_)
            if (!slot.active)
                return &slot;
        return nullptr;
    }

    static std::uint64_t draw_value(std::uint64_t seed, std::uint8_t channel, std::uint8_t note,
                                    std::int64_t absolute, std::uint64_t stream,
                                    std::uint64_t span) noexcept {
        const timebase::RandomCoordinate coordinate{
            timebase::TickPosition{absolute},
            static_cast<std::uint64_t>(utility_detail::key_index(channel, note)), 0, stream};
        const auto value = timebase::coordinate_random(seed, coordinate);
        return span == 0 ? 0 : timebase::detail::multiply_high(value, span);
    }

    void schedule_attack(const MidiEvent& event, std::int64_t absolute,
                         timebase::SamplePosition block_start, MidiBuffer& output,
                         MidiUtilityProcessReport& report) noexcept {
        const auto key = utility_detail::key_index(event.channel(), event.note());
        // One key holds at most one attack in flight; a re-attack forces the
        // earlier one out first so the pair order is never inverted.
        if (auto* existing = find_pending(key); existing != nullptr)
            emit_pending(*existing, absolute, block_start, output, report);
        auto* slot = free_pending();
        if (slot == nullptr) {
            // FailOpenBalanced: with no slot to hold the jitter, the attack is
            // forwarded unchanged rather than dropped, so the player's note
            // always sounds and its release always matches something.
            utility_detail::emit(output, event, report);
            ++report.deferred;
            return;
        }
        const auto velocity =
            jittered_velocity(spec_, event.channel(), event.note(), absolute, event.velocity());
        auto shaped = MidiEvent::note_on(event.channel(), event.note(), velocity);
        shaped.timestamp = event.timestamp;
        *slot = {shaped, jittered_position(spec_, event.channel(), event.note(), absolute), key,
                 true};
    }

    void clamp_pending_against_release(int key, std::int64_t release_absolute,
                                       timebase::SamplePosition block_start, MidiBuffer& output,
                                       MidiUtilityProcessReport& report) noexcept {
        auto* slot = find_pending(key);
        if (slot == nullptr || slot->scheduled < release_absolute)
            return;
        const auto latest = release_absolute > 0 ? release_absolute - 1 : release_absolute;
        emit_pending(*slot, std::min(slot->scheduled, latest), block_start, output, report);
    }

    void emit_due_before(std::int64_t boundary, timebase::SamplePosition block_start,
                         MidiBuffer& output, MidiUtilityProcessReport& report) noexcept {
        for (auto& slot : pending_)
            if (slot.active && slot.scheduled < boundary)
                emit_pending(slot, slot.scheduled, block_start, output, report);
    }

    bool emit_pending(Pending& slot, std::int64_t at_absolute,
                      timebase::SamplePosition block_start, MidiBuffer& output,
                      MidiUtilityProcessReport& report) noexcept {
        if (!slot.active)
            return true;
        const auto offset = at_absolute - block_start.value;
        const auto clamped = static_cast<std::int32_t>(
            std::clamp<std::int64_t>(offset, 0, std::numeric_limits<std::int32_t>::max()));
        if (!utility_detail::emit(output, utility_detail::at(slot.event, clamped), report))
            return false;
        slot = {};
        return true;
    }

    HumanizeSpec spec_{};
    bool valid_ = true;
    std::optional<HumanizeSpec> pending_spec_{};
    std::array<Pending, MaximumPendingAttacks> pending_{};
};

} // namespace pulp::midi
