// SPDX-License-Identifier: MIT
#pragma once

#include <pulp/signal/denormal.hpp>
#include <pulp/signal/interpolator.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace pulp::signal::physical {

/// A one-way delay line read with 4-point Lagrange interpolation. The whole
/// sample part is an integer ring-buffer read; the sub-sample remainder goes
/// through the stateless Lagrange helper so a continuously-moving pitch retunes
/// with no interpolator transient. Owns nothing DelayLineT could give it -- it
/// exists to pair the ring buffer with Lagrange rather than DelayLineT's linear
/// tap, which is the tuning-critical difference for a waveguide.
///
/// RT contract: prepare() allocates; push()/read() are allocation- and
/// lock-free and data-independent.
class WaveguideDelay {
  public:
    void prepare(int max_delay_samples) {
        // Power-of-two length + mask for branch-free wrap, with headroom for the
        // 4-tap Lagrange stencil (reads one sample past the delay).
        int need = std::max(max_delay_samples + 4, 8);
        int size = 1;
        while (size < need)
            size <<= 1;
        buffer_.assign(static_cast<std::size_t>(size), 0.0);
        mask_ = size - 1;
        write_ = 0;
    }

    void push(double sample) noexcept {
        buffer_[static_cast<std::size_t>(write_)] = sample;
        write_ = (write_ + 1) & mask_;
    }

    /// Read `delay` samples in the past (>= 1). The whole part indexes the ring;
    /// the fraction feeds Lagrange over the four straddling taps.
    double read(double delay) const noexcept {
        // Position of the requested (possibly fractional) sample, measured back
        // from the most-recently written slot -- same convention as DelayLineT.
        double base = static_cast<double>(write_) - delay - 1.0;
        double fl = std::floor(base);
        double frac = base - fl;
        int i0 = static_cast<int>(fl);
        double ym1 = tap(i0 - 1);
        double y0 = tap(i0);
        double y1 = tap(i0 + 1);
        double y2 = tap(i0 + 2);
        return signal::Interpolator::lagrange(frac, ym1, y0, y1, y2);
    }

    void reset() noexcept {
        std::fill(buffer_.begin(), buffer_.end(), 0.0);
        write_ = 0;
    }

    void snap_denormals() noexcept {
        for (auto& s : buffer_)
            s = signal::snap_to_zero(s);
    }

  private:
    double tap(int idx) const noexcept {
        return buffer_[static_cast<std::size_t>(idx & mask_)];
    }

    std::vector<double> buffer_;
    int mask_ = 0;
    int write_ = 0;
};

/// A one-pole lowpass reflection filter for the bridge termination. Models the
/// frequency-dependent loss at the bridge: y = (1-d)*x + d*y_prev. Damping `d`
/// (Tone) rolls off the highs; a separate loss gain `g` (Decay) sets how much
/// energy survives each round trip (and hence how hard the bow must work to
/// sustain, and how fast it dies when the bow lifts).
class BridgeFilter {
  public:
    void set_damping(double d) noexcept {
        d_ = std::clamp(d, 0.0, 0.999);
    }
    void set_loss(double g) noexcept {
        g_ = std::clamp(g, 0.0, 0.9999);
    }

    /// Reflect an incoming wave: lowpass then apply the loss gain. The sign
    /// inversion of a velocity-wave reflection at a termination is applied by
    /// the caller so both terminations share one sign convention.
    double process(double x) noexcept {
        y_ = (1.0 - d_) * x + d_ * y_;
        return g_ * y_;
    }

    void reset() noexcept {
        y_ = 0.0;
    }
    void snap_denormals() noexcept {
        y_ = signal::snap_to_zero(y_);
    }

    double damping() const noexcept {
        return d_;
    }
    double loss() const noexcept {
        return g_;
    }

  private:
    double d_ = 0.4;
    double g_ = 0.97;
    double y_ = 0.0;
};

} // namespace pulp::signal::physical
