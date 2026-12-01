#pragma once

#include <pulp/midi/buffer.hpp>

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace pulp::midi {

enum class HeldPitchRangePolicy : std::uint8_t { Drop, Clamp };

/// Bounded MIDI 1.0 transposition. A shift change affects future attacks.
/// Releases match their attacks in FIFO order per channel and input note.
template <std::size_t MaximumHeldNotes = 256> class HeldPitchTranspose {
  public:
    static_assert(MaximumHeldNotes > 0);

    struct Config {
        HeldPitchRangePolicy range_policy = HeldPitchRangePolicy::Drop;
        /// Apply the current shift to poly pressure when the target is in range.
        bool transpose_poly_pressure = false;
    };

    explicit HeldPitchTranspose(Config config = {}) noexcept : config_(config) {}

    /// Append events from a separate input buffer. Sidecars stay with the
    /// caller. An unmatched release follows the current shift and range policy
    /// unless its input key was retired by queue_releases().
    /// Pending releases and channel terminations retry at offset zero before
    /// new output. False means
    /// aliasing, an output refusal, or exhausted ownership storage. A policy
    /// drop is intentional and its matching release is suppressed.
    /// Reserve and limit output capacity before calling on the audio thread.
    bool process(const MidiBuffer& input, MidiBuffer& output, int shift) {
        return process_mapped(
            input, output, [this, shift](const MidiEvent& event) -> std::optional<std::uint8_t> {
                const auto pitch = shifted_pitch(event.note(), shift);
                return pitch == kSuppressedPitch ? std::nullopt : std::optional{pitch};
            });
    }

    /// Map future attacks with a caller-owned pitch rule, preserving ownership
    /// of held notes. The rule returns a MIDI pitch or nullopt to suppress an
    /// attack. It also maps unmatched releases and opt-in poly pressure.
    /// Use a bounded, allocation-free rule on the audio thread.
    template <typename MapPitch>
    bool process_mapped(const MidiBuffer& input, MidiBuffer& output, const MapPitch& map_pitch) {
        if (&input == &output)
            return false;
        bool complete = drain_pending(output);
        for (const auto& event : input) {
            const bool accepted = event.is_note_on()    ? attack(event, output, map_pitch)
                                  : event.is_note_off() ? release(event, output, map_pitch)
                                                        : emit_other(event, output, map_pitch);
            complete &= accepted;
        }
        return complete;
    }

    /// End all tracked notes at a host reset boundary. Note-offs join the
    /// pending output and the next process() delivers them before new events.
    /// Releases for a retired input key are consumed until its next attack.
    void queue_releases() noexcept {
        for (std::size_t i = 0; i < held_count_; ++i) {
            const auto& note = held_[i];
            retired_[note.key] = true;
            if (note.pitch != kSuppressedPitch)
                pending_[pending_count_++] =
                    MidiEvent::note_off(static_cast<std::uint8_t>(note.key / 128), note.pitch);
        }
        held_count_ = 0;
        for (std::size_t key = 0; key < suppressed_.size(); ++key) {
            if (suppressed_[key] != 0)
                retired_[key] = true;
        }
        suppressed_.fill(0);
    }

    /// Visit mapped attacks whose Note Off has not reached the output yet.
    /// Hosts may use this at a reset boundary when they own downstream flush.
    template <typename Visit> void visit_sounding_pitches(const Visit& visit) const {
        for (std::size_t i = 0; i < held_count_; ++i) {
            const auto& note = held_[i];
            if (note.pitch != kSuppressedPitch)
                visit(static_cast<std::uint8_t>(note.key / 128), note.pitch);
        }
        for (std::size_t i = 0; i < pending_count_; ++i)
            visit(pending_[i].channel(), pending_[i].note());
    }

    /// Clear ownership after the caller silences the downstream notes or
    /// tears down that output. Call from the same owner as process().
    void reset() noexcept {
        held_count_ = 0;
        pending_count_ = 0;
        termination_count_ = 0;
        suppressed_.fill(0);
        retired_.reset();
    }

  private:
    static constexpr std::uint8_t kSuppressedPitch = 128;
    static constexpr auto kSaturated = std::numeric_limits<std::uint16_t>::max();
    static constexpr std::size_t kKeyCount = 16 * 128;

    struct Held {
        std::uint16_t key;
        std::uint8_t pitch;
    };

    static std::uint16_t input_key(const MidiEvent& event) noexcept {
        return static_cast<std::uint16_t>(event.channel() * 128 + (event.note() & 0x7f));
    }

    std::uint8_t shifted_pitch(std::uint8_t note, int shift) const noexcept {
        const auto shifted = static_cast<std::int64_t>(note) + shift;
        if (config_.range_policy == HeldPitchRangePolicy::Clamp)
            return static_cast<std::uint8_t>(std::clamp<std::int64_t>(shifted, 0, 127));
        return shifted >= 0 && shifted <= 127 ? static_cast<std::uint8_t>(shifted)
                                              : kSuppressedPitch;
    }

    static MidiEvent with_pitch(MidiEvent event, std::uint8_t pitch) noexcept {
        event.message = choc::midi::ShortMessage(event.data()[0], pitch, event.data()[2]);
        return event;
    }

    template <typename MapPitch>
    static std::uint8_t mapped_pitch(const MidiEvent& event, const MapPitch& map_pitch) {
        const auto pitch = map_pitch(event);
        return pitch && *pitch < 128 ? *pitch : kSuppressedPitch;
    }

    template <typename MapPitch>
    bool attack(const MidiEvent& event, MidiBuffer& output, const MapPitch& map_pitch) {
        const auto key = input_key(event);
        retired_[key] = false;
        auto& overflow = suppressed_[key];
        // Once a key has untracked attacks, newer instances must join them.
        if (overflow != 0 || pending_count_ != 0 || termination_count_ != 0 ||
            held_count_ + pending_count_ == MaximumHeldNotes) {
            if (overflow < kSaturated)
                ++overflow;
            return false;
        }
        const auto pitch = mapped_pitch(event, map_pitch);
        const bool accepted = pitch == kSuppressedPitch || output.add(with_pitch(event, pitch));
        held_[held_count_++] = {key, accepted ? pitch : kSuppressedPitch};
        return accepted;
    }

    template <typename MapPitch>
    bool release(const MidiEvent& event, MidiBuffer& output, const MapPitch& map_pitch) {
        const auto key = input_key(event);
        const auto end = held_.begin() + held_count_;
        const auto matched =
            std::find_if(held_.begin(), end, [key](const Held& slot) { return slot.key == key; });
        if (matched == end) {
            if (retired_[key])
                return true;
            auto& overflow = suppressed_[key];
            if (overflow == 0) {
                const auto pitch = mapped_pitch(event, map_pitch);
                return pitch == kSuppressedPitch || output.add(with_pitch(event, pitch));
            }
            // Exact depth is lost on saturation. Suppress until explicit reset.
            if (overflow != kSaturated)
                --overflow;
            return true;
        }

        bool accepted = true;
        if (matched->pitch != kSuppressedPitch) {
            auto out = with_pitch(event, matched->pitch);
            accepted = pending_count_ == 0 && termination_count_ == 0 && output.add(out);
            if (!accepted) {
                // Moving this held slot into pending storage preserves the
                // combined capacity bound.
                out.sample_offset = 0;
                pending_[pending_count_++] = out;
            }
        }
        std::move(matched + 1, end, matched);
        --held_count_;
        return accepted;
    }

    template <typename MapPitch>
    bool emit_other(const MidiEvent& event, MidiBuffer& output, const MapPitch& map_pitch) {
        if (config_.transpose_poly_pressure && event.is_poly_pressure()) {
            const auto pitch = mapped_pitch(event, map_pitch);
            if (pitch != kSuppressedPitch)
                return output.add(with_pitch(event, pitch));
        }
        if (!event.is_cc() || (event.data()[1] != 120 && event.data()[1] != 123))
            return output.add(event);
        const bool accepted = output.add(event);
        if (!accepted)
            defer_termination(event);
        reset_channel(event.channel());
        return accepted;
    }

    void defer_termination(MidiEvent event) noexcept {
        event.sample_offset = 0;
        const auto end = terminations_.begin() + termination_count_;
        const auto found =
            std::find_if(terminations_.begin(), end, [&event](const MidiEvent& pending) {
                return pending.channel() == event.channel();
            });
        if (found == end) {
            terminations_[termination_count_++] = event;
        } else if (event.data()[1] == 120) {
            // Keep one controller per channel and preserve the stronger command.
            *found = event;
        }
    }

    void reset_channel(std::uint8_t channel) noexcept {
        const auto held_end =
            std::remove_if(held_.begin(), held_.begin() + held_count_,
                           [channel](const Held& note) { return note.key / 128 == channel; });
        held_count_ = static_cast<std::size_t>(held_end - held_.begin());
        const auto pending_end =
            std::remove_if(pending_.begin(), pending_.begin() + pending_count_,
                           [channel](const MidiEvent& note) { return note.channel() == channel; });
        pending_count_ = static_cast<std::size_t>(pending_end - pending_.begin());
        std::fill_n(suppressed_.begin() + channel * 128, 128, 0);
    }

    bool drain_pending(MidiBuffer& output) {
        const auto termination_end = terminations_.begin() + termination_count_;
        auto first_unsent_termination = terminations_.begin();
        while (first_unsent_termination != termination_end && output.add(*first_unsent_termination))
            ++first_unsent_termination;
        if (first_unsent_termination != terminations_.begin())
            termination_count_ = static_cast<std::size_t>(
                std::move(first_unsent_termination, termination_end, terminations_.begin()) -
                terminations_.begin());
        if (termination_count_ != 0)
            return false;

        const auto end = pending_.begin() + pending_count_;
        auto first_unsent = pending_.begin();
        while (first_unsent != end && output.add(*first_unsent))
            ++first_unsent;
        if (first_unsent != pending_.begin())
            pending_count_ = static_cast<std::size_t>(
                std::move(first_unsent, end, pending_.begin()) - pending_.begin());
        return pending_count_ == 0;
    }

    Config config_;
    std::array<Held, MaximumHeldNotes> held_{};
    std::array<MidiEvent, MaximumHeldNotes> pending_{};
    std::array<MidiEvent, 16> terminations_{};
    std::array<std::uint16_t, kKeyCount> suppressed_{};
    std::bitset<kKeyCount> retired_;
    std::size_t held_count_ = 0;
    std::size_t pending_count_ = 0;
    std::size_t termination_count_ = 0;
};

} // namespace pulp::midi
