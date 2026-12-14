#pragma once

/// @file clock_chaser.hpp
/// Allocation-free follower for MIDI real-time clock and transport messages.

#include <pulp/midi/message.hpp>
#include <pulp/midi/ump.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace pulp::midi {

/// The transport state reported by a MIDI clock chaser.
enum class MidiClockTransportState : std::uint8_t {
    Stopped,
    Running,
};

/// The result of consuming one MIDI real-time status byte.
enum class MidiClockProcessResult : std::uint8_t {
    Ignored,
    Clock,
    SongPosition,
    Start,
    Continue,
    Stop,
    Reset,
    TimedOut,
    InvalidTimestamp,
};

/// Lock quality for the most recent MIDI clock observations.
enum class MidiClockLockState : std::uint8_t {
    Unlocked,
    Locked,
    TimedOut,
    Discontinuous,
};

/// Bounded configuration for `MidiClockChaser`.
struct MidiClockChaserConfig {
    std::uint32_t pulses_per_quarter_note = 24;
    std::uint32_t tempo_window_pulses = 24;
    double minimum_bpm = 20.0;
    double maximum_bpm = 400.0;
    double timeout_seconds = 1.0;
};

/// Read-only state exposed by a MIDI clock chaser.
struct MidiClockChaserSnapshot {
    MidiClockTransportState transport = MidiClockTransportState::Stopped;
    std::uint64_t pulse_count = 0;
    double quarter_note_position = 0.0;
    bool has_tempo = false;
    double bpm = 0.0;
    MidiClockLockState lock = MidiClockLockState::Unlocked;
    std::uint64_t invalid_timestamp_count = 0;
    std::uint64_t rejected_tempo_count = 0;
};

/// Follows MIDI real-time clock without owning a transport or allocating.
///
/// The caller owns one instance on one control or event-processing thread.
/// `process`, `reset`, `configure`, and `snapshot` must not run concurrently.
/// Publish a copied snapshot through the host's existing control/telemetry
/// handoff when another thread needs to observe it.
///
/// The chaser accepts the real-time statuses `F8` (clock), `FA` (start),
/// `FB` (continue), `FC` (stop), `FF` (system reset), and timestamped Song
/// Position Pointer messages (`F2`). It also accepts UMP System packets that
/// carry those real-time statuses. Clock pulses are counted only while
/// running, while timing observations remain available for tempo lock before
/// a start message. Tempo is estimated over a bounded pulse window and is
/// published only when it falls inside the configured range. Non-monotonic or
/// non-finite timestamps never move the timing anchor and are reported as
/// `InvalidTimestamp`. A gap beyond `timeout_seconds` drops the old tempo and
/// phase and reports `TimedOut` until a fresh window locks.
class MidiClockChaser {
  public:
    explicit MidiClockChaser(MidiClockChaserConfig config = {}) noexcept {
        configure(config);
    }

    /// Replace the configuration and clear accumulated transport state.
    /// Returns false when the configuration is outside its documented bounds.
    bool configure(const MidiClockChaserConfig& config) noexcept {
        if (config.pulses_per_quarter_note == 0 || config.pulses_per_quarter_note % 4 != 0 ||
            config.tempo_window_pulses == 0 || config.tempo_window_pulses > 960 ||
            !std::isfinite(config.minimum_bpm) || !std::isfinite(config.maximum_bpm) ||
            config.minimum_bpm <= 0.0 || config.maximum_bpm < config.minimum_bpm ||
            !std::isfinite(config.timeout_seconds) || config.timeout_seconds <= 0.0)
            return false;
        config_ = config;
        reset();
        return true;
    }

    const MidiClockChaserConfig& config() const noexcept {
        return config_;
    }

    /// Consume a one-byte MIDI real-time status from a timestamped event.
    MidiClockProcessResult process(const MidiEvent& event) noexcept {
        if (event.size() == 3 && event.data()[0] == 0xF2)
            return process_song_position(event.data()[1], event.data()[2], event.timestamp);
        if (event.size() != 1)
            return MidiClockProcessResult::Ignored;
        return process_status(event.data()[0], event.timestamp);
    }

    /// Consume a one-packet UMP System real-time message.
    /// UMP Utility JR Clock packets are timing references rather than MIDI
    /// transport pulses and are intentionally ignored by this adapter.
    MidiClockProcessResult process(const UmpPacket& packet, double timestamp_seconds) noexcept {
        if (packet.word_count != 1 || packet.message_type() != UmpMessageType::System)
            return MidiClockProcessResult::Ignored;
        if (packet.status() == 0xF2)
            return process_song_position(static_cast<std::uint8_t>((packet.words[0] >> 8) & 0xFF),
                                         static_cast<std::uint8_t>(packet.words[0] & 0xFF),
                                         timestamp_seconds);
        return process_status(packet.status(), timestamp_seconds);
    }

    /// Consume MIDI Song Position Pointer data bytes (little 7-bit first).
    MidiClockProcessResult process_song_position(std::uint8_t lsb, std::uint8_t msb,
                                                 double timestamp_seconds) noexcept {
        if ((lsb & 0x80) != 0 || (msb & 0x80) != 0) {
            ++invalid_timestamp_count_;
            mark_discontinuity();
            return MidiClockProcessResult::InvalidTimestamp;
        }
        if (!accept_input_timestamp(timestamp_seconds)) {
            mark_discontinuity();
            return MidiClockProcessResult::InvalidTimestamp;
        }
        const auto midi_beats =
            static_cast<std::uint32_t>(lsb & 0x7F) | (static_cast<std::uint32_t>(msb & 0x7F) << 7);
        pulse_count_ = (static_cast<std::uint64_t>(midi_beats) *
                        static_cast<std::uint64_t>(config_.pulses_per_quarter_note)) /
                       4;
        clear_timing_anchor();
        clear_tempo();
        lock_ = MidiClockLockState::Discontinuous;
        return MidiClockProcessResult::SongPosition;
    }

    /// Advance the observation clock when no MIDI message has arrived.
    /// This lets a host report a timeout during a silent interval.
    MidiClockProcessResult advance_time(double timestamp_seconds) noexcept {
        if (!accept_input_timestamp(timestamp_seconds)) {
            mark_discontinuity();
            return MidiClockProcessResult::InvalidTimestamp;
        }
        if (!has_last_clock_timestamp_ ||
            timestamp_seconds - last_clock_timestamp_ <= config_.timeout_seconds)
            return MidiClockProcessResult::Ignored;
        lock_ = MidiClockLockState::TimedOut;
        clear_tempo();
        pulse_count_ = 0;
        clear_timing_anchor();
        return MidiClockProcessResult::TimedOut;
    }

    /// Consume a one-byte MIDI real-time status at an absolute timestamp.
    MidiClockProcessResult process_status(std::uint8_t status, double timestamp_seconds) noexcept {
        switch (status) {
        case 0xF8:
            return consume_clock(timestamp_seconds);
        case 0xFA:
            if (!accept_input_timestamp(timestamp_seconds)) {
                mark_discontinuity();
                return MidiClockProcessResult::InvalidTimestamp;
            }
            start();
            return MidiClockProcessResult::Start;
        case 0xFB:
            if (!accept_input_timestamp(timestamp_seconds)) {
                mark_discontinuity();
                return MidiClockProcessResult::InvalidTimestamp;
            }
            transport_ = MidiClockTransportState::Running;
            clear_timing_anchor();
            clear_tempo();
            lock_ = MidiClockLockState::Unlocked;
            return MidiClockProcessResult::Continue;
        case 0xFC:
            if (!accept_input_timestamp(timestamp_seconds)) {
                mark_discontinuity();
                return MidiClockProcessResult::InvalidTimestamp;
            }
            transport_ = MidiClockTransportState::Stopped;
            clear_timing_anchor();
            clear_tempo();
            lock_ = MidiClockLockState::Unlocked;
            return MidiClockProcessResult::Stop;
        case 0xFF:
            if (!accept_input_timestamp(timestamp_seconds)) {
                mark_discontinuity();
                return MidiClockProcessResult::InvalidTimestamp;
            }
            reset();
            return MidiClockProcessResult::Reset;
        default:
            return MidiClockProcessResult::Ignored;
        }
    }

    MidiClockChaserSnapshot snapshot() const noexcept {
        return {
            .transport = transport_,
            .pulse_count = pulse_count_,
            .quarter_note_position = static_cast<double>(pulse_count_) /
                                     static_cast<double>(config_.pulses_per_quarter_note),
            .has_tempo = has_tempo_,
            .bpm = bpm_,
            .lock = lock_,
            .invalid_timestamp_count = invalid_timestamp_count_,
            .rejected_tempo_count = rejected_tempo_count_,
        };
    }

    void reset() noexcept {
        transport_ = MidiClockTransportState::Stopped;
        pulse_count_ = 0;
        has_tempo_ = false;
        bpm_ = 0.0;
        lock_ = MidiClockLockState::Unlocked;
        invalid_timestamp_count_ = 0;
        rejected_tempo_count_ = 0;
        has_input_timestamp_ = false;
        last_input_timestamp_ = 0.0;
        clear_timing_anchor();
    }

  private:
    MidiClockProcessResult consume_clock(double timestamp_seconds) noexcept {
        if (!accept_input_timestamp(timestamp_seconds)) {
            mark_discontinuity();
            return MidiClockProcessResult::InvalidTimestamp;
        }
        if (has_last_clock_timestamp_ && timestamp_seconds <= last_clock_timestamp_) {
            ++invalid_timestamp_count_;
            lock_ = MidiClockLockState::Discontinuous;
            clear_tempo();
            pulse_count_ = 0;
            clear_timing_anchor();
            return MidiClockProcessResult::InvalidTimestamp;
        }
        if (has_last_clock_timestamp_ &&
            timestamp_seconds - last_clock_timestamp_ > config_.timeout_seconds) {
            lock_ = MidiClockLockState::TimedOut;
            clear_tempo();
            pulse_count_ = 0;
            clear_timing_anchor();
        }
        {
            if (!has_window_start_) {
                window_start_timestamp_ = timestamp_seconds;
                has_window_start_ = true;
                window_pulses_ = 0;
            } else {
                ++window_pulses_;
                if (window_pulses_ >= config_.tempo_window_pulses) {
                    const auto elapsed = timestamp_seconds - window_start_timestamp_;
                    const auto estimate =
                        60.0 * static_cast<double>(window_pulses_) /
                        (elapsed * static_cast<double>(config_.pulses_per_quarter_note));
                    if (estimate >= config_.minimum_bpm && estimate <= config_.maximum_bpm) {
                        bpm_ = estimate;
                        has_tempo_ = true;
                        lock_ = MidiClockLockState::Locked;
                    } else {
                        ++rejected_tempo_count_;
                        clear_tempo();
                        lock_ = MidiClockLockState::Unlocked;
                    }
                    window_start_timestamp_ = timestamp_seconds;
                    window_pulses_ = 0;
                }
            }
            last_clock_timestamp_ = timestamp_seconds;
            has_last_clock_timestamp_ = true;
        }

        if (transport_ == MidiClockTransportState::Running)
            ++pulse_count_;
        return MidiClockProcessResult::Clock;
    }

    void start() noexcept {
        transport_ = MidiClockTransportState::Running;
        pulse_count_ = 0;
        has_tempo_ = false;
        bpm_ = 0.0;
        lock_ = MidiClockLockState::Unlocked;
        clear_timing_anchor();
    }

    void clear_timing_anchor() noexcept {
        has_last_clock_timestamp_ = false;
        last_clock_timestamp_ = 0.0;
        has_window_start_ = false;
        window_start_timestamp_ = 0.0;
        window_pulses_ = 0;
    }

    bool accept_input_timestamp(double timestamp_seconds) noexcept {
        if (!std::isfinite(timestamp_seconds) ||
            (has_input_timestamp_ && timestamp_seconds < last_input_timestamp_)) {
            ++invalid_timestamp_count_;
            return false;
        }
        last_input_timestamp_ = timestamp_seconds;
        has_input_timestamp_ = true;
        return true;
    }

    void clear_tempo() noexcept {
        has_tempo_ = false;
        bpm_ = 0.0;
    }

    void mark_discontinuity() noexcept {
        lock_ = MidiClockLockState::Discontinuous;
        clear_tempo();
        pulse_count_ = 0;
        clear_timing_anchor();
    }

    MidiClockChaserConfig config_{};
    MidiClockTransportState transport_ = MidiClockTransportState::Stopped;
    std::uint64_t pulse_count_ = 0;
    std::uint32_t window_pulses_ = 0;
    double last_input_timestamp_ = 0.0;
    double last_clock_timestamp_ = 0.0;
    double window_start_timestamp_ = 0.0;
    double bpm_ = 0.0;
    bool has_input_timestamp_ = false;
    bool has_last_clock_timestamp_ = false;
    bool has_window_start_ = false;
    bool has_tempo_ = false;
    MidiClockLockState lock_ = MidiClockLockState::Unlocked;
    std::uint64_t invalid_timestamp_count_ = 0;
    std::uint64_t rejected_tempo_count_ = 0;
};

} // namespace pulp::midi
