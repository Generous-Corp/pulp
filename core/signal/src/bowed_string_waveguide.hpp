// SPDX-License-Identifier: MIT
#pragma once

// BowedString -- a McIntyre-Schumacher-Woodhouse (MSW, 1983) digital-waveguide
// bowed string. The string is split at the bow into a bridge-side segment and a
// nut/finger-side segment, each a delay line carrying a transverse *velocity*
// wave. They meet at the bow through a single-valued friction scattering
// junction; the bridge termination is a lossy reflection (the loop's only
// deliberate energy sink) and the nut is near-rigid.
//
// The bow IS the excitation. Raising the bow velocity from rest self-starts the
// travelling Helmholtz corner (stick-slip); the fixed loop losses cap its
// amplitude, so the result is a bounded limit cycle -- a sustaining, in-tune
// string, not a decaying pluck. There is no separate excitation generator and
// no per-sample iterative solve.
//
// Why this is real-time-safe and cannot run away:
//   * The friction junction is single-valued (a reflection coefficient in
//     [0,1]); it can never amplify the differential velocity, so the bow is
//     passive-bounded by construction.
//   * Every other loop element has magnitude <= 1 (fractional delay: passive;
//     nut: near-unity; bridge: strictly < 1). The loop is therefore net-lossy
//     whenever the bow is not injecting -- lift the bow and it decays to
//     silence -- and bounded while it is.
//   * Belt-and-suspenders, mirroring examples/va-drum: a hard clamp on the wave
//     pushed back into the delays (a physical velocity ceiling), denormal
//     snapping at block boundaries, and a NaN/Inf guard that resets the voice.
//
// Fractional delay is mandatory: a tuned string needs a loop delay of fs/f0
// samples and the fractional remainder is worth cents of pitch error (a
// quarter-tone in the top octave if truncated). DelayLineT interpolates only
// linearly -- its pitch-dependent magnitude droop would move the loss budget
// with the note -- so the delays here read with the tested stateless 4-point
// Lagrange helper (pulp::signal::Interpolator::lagrange). Stateless matters:
// vibrato / glissando / pitch-bend retune sample-to-sample with no transient,
// where a stateful allpass whose coefficient moves every sample would chirp.
//
// Friction curve: rho(dv) = clamp((|slope*dv| + c)^(-p), 0, 1), the hyperbolic
// stick->slip characteristic published as the friction *equation* (Smith, PASP
// "The Bowed String"; Serafin's thesis; a fit of the MSW/Schelleng
// characteristic). Bow force widens the stick region by lowering the slope.
// Derived from that equation and the MSW junction algebra only.

#include <pulp/signal/denormal.hpp>
#include <pulp/signal/interpolator.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <pulp/signal/physical/detail/bowed_string_waveguide_components.hpp>

namespace pulp::signal::physical {

/// One bowed string. Monophonic by construction: it is a single resonant loop
/// that is either being bowed or ringing down. prepare() sizes the delays for
/// the lowest supported pitch; set_frequency() splits the loop delay across the
/// two segments at the bow position; process() advances one sample.
class BowedString {
  public:
    /// Lowest fundamental the delays are sized for. Below this the loop delay
    /// would exceed the buffer; set_frequency() clamps up to it.
    static constexpr double kMinFrequency = 20.0;

    void prepare(double sample_rate);

    void reset() noexcept;

    // ── Controls ────────────────────────────────────────────────────────────

    /// Set the fundamental. Total loop delay = fs/f0, less the loop's filter
    /// phase delay, split between the two segments by the bow position. The
    /// remainder rides the Lagrange fraction, which is why this stays in tune.
    void set_frequency(double f0) noexcept;
    double frequency() const noexcept {
        return freq_hz_;
    }

    /// Bow position beta = distance from the bridge / string length, in (0,1).
    /// Small beta = near the bridge (brighter, sul ponticello); beta = 1/n
    /// places the bow on the node of harmonic n and suppresses it.
    void set_bow_position(double beta) noexcept {
        beta_ = std::clamp(beta, 0.02, 0.5);
        update_delays();
    }
    double bow_position() const noexcept {
        return beta_;
    }

    /// Bow force in [0,1]. More force widens the stick region (a lower friction
    /// slope): 0 = a thin, whistling, easily-slipping contact; 1 = a broad,
    /// raucous, near-locked grip. The measured playable band sits between.
    void set_bow_force(double force) noexcept;
    double bow_force() const noexcept {
        return force_;
    }

    /// Steady bow speed the note ramps toward while bowing (sets amplitude and,
    /// with force, onset speed). Normalized string-velocity units.
    void set_bow_velocity(double v) noexcept {
        bow_speed_ = std::max(0.0, v);
    }
    // Keep the MIDI velocity and section offsets intact during live edits.
    void set_bow_response(double speed_scale, double grip, double attack_ms) noexcept;

    // Each player changes bow speed at slightly different times. Interpolate
    // between targets in sample time, independent of the host buffer size.
    void begin_stroke_motion(std::uint32_t seed, double depth = 0.0, double delay_seconds = 0.0,
                             double bridge_pickup_mix = 0.0,
                             double bow_motion_range = 0.085) noexcept;

    void set_low_body_mode(double frequency, double amount,
                           double direct_reduction = 0.68) noexcept;

    void set_stiffness(double amount) noexcept;

    void set_contact(double width_mm, double change_percent) noexcept;

    void set_pickup_tilt(double tilt) noexcept {
        pickup_tilt_ = tilt;
        pickup_radiation_gain_ = 1.0 / std::sqrt(1.0 + 0.45 * std::max(0.0, tilt));
    }

    double bow_velocity() const noexcept {
        return bow_speed_;
    }

    /// Decay knob in [0,1] -> ring-down time (unbowed T60). The per-round-trip
    /// bridge loss is then derived from the note's own loop period, so the loss
    /// is frequency-compensated: a low (long) string takes more loss per trip
    /// than a high one and both ring for the same wall-clock time. Without this
    /// the fixed per-trip loss lets a low string over-accumulate energy and
    /// tip into a period-doubled (raucous) regime, while high strings die
    /// instantly -- the T60 mapping keeps the playable band open across the
    /// compass. Higher knob = longer ring and less bow force needed to sustain.
    void set_decay(double knob) noexcept;
    double ring_time() const noexcept {
        return t60_;
    }
    /// Tone knob -> bridge damping. Higher = darker (more HF loss at the bridge).
    /// Retunes the loop because the one-pole's group delay moves with damping.
    void set_tone(double d) noexcept {
        bridge_filter_.set_damping(d);
        update_delays();
    }

    // ── Bowing ──────────────────────────────────────────────────────────────

    /// Start (or continue) bowing: ramp the bow up to bow_speed(). A bow is
    /// sustained, not a one-shot -- this does not reset the loop, so re-bowing a
    /// ringing string adds to whatever is in flight.
    void set_tremolo(bool enabled) noexcept {
        tremolo_ = enabled;
        tremolo_phase_ = 0.25;
    }

    void bow_on(double projection_rise_seconds = 0.0, double contact_gain = 0.0,
                double stroke_seconds = 0.165, double onset_delay = 0.025,
                double onset_speed = 0.0) noexcept;

    /// Lift the bow: ramp the bow velocity to zero. The bridge loss then decays
    /// the Helmholtz motion to silence -- the natural release.
    void bow_off() noexcept;

    void pluck(double velocity) noexcept;

    bool is_bowing() const noexcept {
        return bowing_;
    }

    /// True once the loop energy has fallen to near silence AND the bow is off,
    /// so a voice pool can reclaim it.
    bool is_silent() const noexcept {
        return !bowing_ && pluck_tail_ == 0 && engage_ < 1e-4 && quiet_hold_ == 0;
    }

    /// Advance one sample; returns the string velocity at the bow (the pickup).
    double process() noexcept;

    /// Denormal housekeeping at block boundaries (call once per block, never
    /// per sample).
    void snap_denormals() noexcept;

  private:
    // The published BowTable friction characteristic (a fit of the MSW/Schelleng
    // stick-slip curve). Single-valued, so no per-sample solve and no hysteresis
    // that could latch the loop.
    double bow_reflection(double dv) const noexcept;

    double hair_noise() noexcept;

    static double clamp_state(double x) noexcept;

    void update_loss() noexcept;

    void update_delays() noexcept;

    // Friction shape constants: the published BowTable knee (0.75) and exponent
    // (4). Measured across the compass, this is the richest and most even
    // setting -- more harmonics and a faster, flatter sustain than a softer knee.
    static constexpr double kFrictionKnee = 0.75;
    static constexpr double kSlopeMin = 1.0; // most force: widest stick
    static constexpr double kSlopeMax = 5.0; // least force: narrowest stick
    static constexpr double kStateCeiling = 8.0;
    // Fixed part of the loop-delay correction (Lagrange stencils + read
    // convention), measured so f0 lands in tune; the Tone-dependent bridge group
    // delay is added on top in update_delays().
    static constexpr double kDelayComp = 1.8;
    static constexpr double kBowRampSeconds = 0.02;
    static constexpr double kLn1000 = 6.907755278982137; // ln(1000) == 60 dB
    static constexpr double kMinT60 = 0.15;              // Decay knob = 0
    static constexpr double kMaxT60 = 6.0;               // Decay knob = 1

    WaveguideDelay bridge_delay_;
    WaveguideDelay nut_delay_;
    BridgeFilter bridge_filter_;

    double sample_rate_ = 48000.0;
    double freq_hz_ = 220.0;
    double beta_ = 0.13;
    double bridge_len_ = 60.0;
    double nut_len_ = 100.0;

    double force_ = 0.5;
    double slope_ = 3.0;
    double speed_scale_ = 1.0;
    double grip_scale_ = 1.0;
    double attack_ramp_ = 1.0 / (kBowRampSeconds * 48000.0);
    double bow_speed_ = 0.12;
    double v_bow_ = 0.0;
    double v_bow_target_ = 0.0;
    double engage_ = 0.0;
    double engage_target_ = 0.0;
    double bow_ramp_ = 1.0 / (kBowRampSeconds * 48000.0);
    double g_nut_ = 0.995;
    double nut_damping_ = 0.15;
    double nut_lp_ = 0.0;
    double t60_ = 1.5;
    bool tremolo_ = false;
    double tremolo_phase_ = 0.25;
    std::uint32_t motion_seed_ = 0;
    int motion_left_ = 0;
    double motion_depth_ = 0;
    double bridge_pickup_mix_ = 0;
    double bow_motion_range_ = 0.085;
    double motion_ = 0, motion_step_ = 0;
    std::uint32_t hair_seed_ = 0x6d2b79f5u;
    double dispersion_ = 0, dispersion_memory_ = 0;
    double contact_low_ = 0.0;
    double bow_contact_low_ = 0.0;
    double contact_coefficient_ = 0.0;
    double stroke_phase_ = 1.0, stroke_step_ = 0.0, stroke_gain_ = 0.0, stroke_level_ = 0.0;
    double onset_speed_ = 0.0;
    double projection_phase_ = 1.0, projection_step_ = 0.0;
    double pickup_tilt_ = 0.0;
    double pickup_radiation_gain_ = 1.0;
    double contact_tilt_ = 0.0;
    double change_tilt_ = 0.0;
    double body_mode_amount_ = 0, body_mode_g_ = 0, body_mode_direct_reduction_ = 0.68;
    double body_band_state_ = 0, body_low_state_ = 0;
    int quiet_hold_ = 0;
    bool bowing_ = false;
    double pluck_velocity_ = 0.0;
    int pluck_length_ = 0;
    int pluck_samples_ = 0;
    int pluck_tail_ = 0;

    void refresh_ramp() noexcept {
        bow_ramp_ = 1.0 / std::max(kBowRampSeconds * sample_rate_, 1.0);
    }
};

} // namespace pulp::signal::physical

#include "bowed_string_waveguide_impl.hpp"
