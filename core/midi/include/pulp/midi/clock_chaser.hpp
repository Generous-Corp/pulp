#pragma once

/// @file clock_chaser.hpp
/// Allocation-free follower for MIDI real-time clock and transport messages.

#include <pulp/midi/message.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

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
    Start,
    Continue,
    Stop,
    Reset,
    InvalidTimestamp,
};

/// Bounded configuration for `MidiClockChaser`.
struct MidiClockChaserConfig {
    std::uint32_t pulses_per_quarter_note = 24;
    std::uint32_t tempo_window_pulses = 24;
    double minimum_bpm = 20.0;
    double maximum_bpm = 400.0;
};

/// Read-only state exposed by a MIDI clock chaser.
struct MidiClockChaserSnapshot {
    MidiClockTransportState transport = MidiClockTransportState::Stopped;
    std::uint64_t pulse_count = 0;
    double quarter_note_position = 0.0;
    bool has_tempo = false;
    double bpm = 0.0;
    std::uint64_t invalid_timestamp_count = 0;
    std::uint64_t rejected_tempo_count = 0;
};

/// Follows MIDI real-time clock without owning a transport or allocating.
///
/// The chaser accepts the real-time statuses `F8` (clock), `FA` (start),
/// `FB` (continue), `FC` (stop), and `FF` (system reset).  Clock pulses are
/// counted only while running, while timing observations remain available for
/// tempo lock before a start message.  Tempo is estimated over a bounded
/// pulse window and is published only when it falls inside the configured
/// range.  Non-monotonic or non-finite timestamps never move the timing
/// anchor and are reported as `InvalidTimestamp`.
class MidiClockChaser {
public:
    explicit MidiClockChaser(MidiClockChaserConfig config = {}) noexcept {
        configure(config);
    }

    /// Replace the configuration and clear accumulated transport state.
    /// Returns false when the configuration is outside its documented bounds.
    bool configure(const MidiClockChaserConfig& config) noexcept {
        if (config.pulses_per_quarter_note == 0 || config.tempo_window_pulses == 0 ||
            config.tempo_window_pulses > 960 || !std::isfinite(config.minimum_bpm) ||
            !std::isfinite(config.maximum_bpm) || config.minimum_bpm <= 0.0 ||
            config.maximum_bpm < config.minimum_bpm)
            return false;
        config_ = config;
        reset();
        return true;
    }

    const MidiClockChaserConfig& config() const noexcept { return config_; }

    /// Consume a one-byte MIDI real-time status from a timestamped event.
    MidiClockProcessResult process(const MidiEvent& event) noexcept {
        if (event.size() != 1)
            return MidiClockProcessResult::Ignored;
        return process_status(event.data()[0], event.timestamp);
    }

    /// Consume a one-byte MIDI real-time status at an absolute timestamp.
    MidiClockProcessResult process_status(std::uint8_t status,
                                          double timestamp_seconds) noexcept {
        switch (status) {
            case 0xF8:
                return consume_clock(timestamp_seconds);
            case 0xFA:
                start();
                return MidiClockProcessResult::Start;
            case 0xFB:
                transport_ = MidiClockTransportState::Running;
                clear_timing_anchor();
                return MidiClockProcessResult::Continue;
            case 0xFC:
                transport_ = MidiClockTransportState::Stopped;
                clear_timing_anchor();
                return MidiClockProcessResult::Stop;
            case 0xFF:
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
            .invalid_timestamp_count = invalid_timestamp_count_,
            .rejected_tempo_count = rejected_tempo_count_,
        };
    }

    void reset() noexcept {
        transport_ = MidiClockTransportState::Stopped;
        pulse_count_ = 0;
        has_tempo_ = false;
        bpm_ = 0.0;
        invalid_timestamp_count_ = 0;
        rejected_tempo_count_ = 0;
        clear_timing_anchor();
    }

private:
    MidiClockProcessResult consume_clock(double timestamp_seconds) noexcept {
        const bool valid_timestamp = std::isfinite(timestamp_seconds);
        const bool accepted_timestamp = valid_timestamp &&
                                         (!has_last_timestamp_ || timestamp_seconds > last_timestamp_);
        if (!accepted_timestamp) {
            ++invalid_timestamp_count_;
        } else {
            if (!has_window_start_) {
                window_start_timestamp_ = timestamp_seconds;
                has_window_start_ = true;
                window_pulses_ = 0;
            } else {
                ++window_pulses_;
                if (window_pulses_ >= config_.tempo_window_pulses) {
                    const auto elapsed = timestamp_seconds - window_start_timestamp_;
                    const auto estimate = 60.0 * static_cast<double>(window_pulses_) /
                                           (elapsed * static_cast<double>(config_.pulses_per_quarter_note));
                    if (estimate >= config_.minimum_bpm && estimate <= config_.maximum_bpm) {
                        bpm_ = estimate;
                        has_tempo_ = true;
                    } else {
                        ++rejected_tempo_count_;
                    }
                    window_start_timestamp_ = timestamp_seconds;
                    window_pulses_ = 0;
                }
            }
            last_timestamp_ = timestamp_seconds;
            has_last_timestamp_ = true;
        }

        if (transport_ == MidiClockTransportState::Running)
            ++pulse_count_;
        return accepted_timestamp ? MidiClockProcessResult::Clock
                                  : MidiClockProcessResult::InvalidTimestamp;
    }

    void start() noexcept {
        transport_ = MidiClockTransportState::Running;
        pulse_count_ = 0;
        has_tempo_ = false;
        bpm_ = 0.0;
        clear_timing_anchor();
    }

    void clear_timing_anchor() noexcept {
        has_last_timestamp_ = false;
        has_window_start_ = false;
        last_timestamp_ = 0.0;
        window_start_timestamp_ = 0.0;
        window_pulses_ = 0;
    }

    MidiClockChaserConfig config_{};
    MidiClockTransportState transport_ = MidiClockTransportState::Stopped;
    std::uint64_t pulse_count_ = 0;
    std::uint32_t window_pulses_ = 0;
    double last_timestamp_ = 0.0;
    double window_start_timestamp_ = 0.0;
    double bpm_ = 0.0;
    bool has_last_timestamp_ = false;
    bool has_window_start_ = false;
    bool has_tempo_ = false;
    std::uint64_t invalid_timestamp_count_ = 0;
    std::uint64_t rejected_tempo_count_ = 0;
};

} // namespace pulp::midi
