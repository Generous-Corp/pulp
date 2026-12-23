#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace pulp::audio {

/// A normalized performance gesture that can be authored by a UI, host
/// automation, Forge lane, or an offline renderer. Values are deliberately
/// unitless so an instrument can map them to its own physical ranges.
struct PerformanceGesture {
    float pressure = 0.0f;
    float position = 0.5f;
    float speed = 0.0f;

    static constexpr float clamp_value(float value, float non_finite_fallback) noexcept {
        // `std::clamp` leaves NaN unchanged because all comparisons with NaN
        // are false. Reject it before clamping so the normalized contract is
        // deterministic for hostile host or lane input.
        return value == value ? std::clamp(value, 0.0f, 1.0f) : non_finite_fallback;
    }

    constexpr void clamp() noexcept {
        pressure = clamp_value(pressure, 0.0f);
        position = clamp_value(position, 0.5f);
        speed = clamp_value(speed, 0.0f);
    }

    friend constexpr bool operator==(const PerformanceGesture&,
                                     const PerformanceGesture&) = default;
};

/// Deterministic, coordinate-based variation for voices and ensemble members.
/// It has no mutable state, so realtime and offline rendering agree exactly.
class VoiceVariation final {
  public:
    constexpr explicit VoiceVariation(std::uint64_t seed = 0) noexcept : seed_(seed) {}

    constexpr float value(std::uint64_t voice, std::uint64_t coordinate) const noexcept {
        auto x = seed_ ^ (voice + 0x9e3779b97f4a7c15ULL) ^ (coordinate * 0xbf58476d1ce4e5b9ULL);
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return static_cast<float>((x >> 40) & 0xFFFFFFu) / static_cast<float>(0xFFFFFFu);
    }

  private:
    std::uint64_t seed_;
};

/// Stable identity for an A/B render or an offline receipt.
struct PerformanceRenderProvenance {
    std::string_view source_id{};
    std::string_view configuration_id{};
    std::uint64_t seed = 0;
    bool offline = false;

    constexpr bool valid() const noexcept {
        return !source_id.empty() && !configuration_id.empty();
    }
};

} // namespace pulp::audio
