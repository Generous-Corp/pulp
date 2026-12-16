#pragma once

/// @file midi_learn.hpp
/// Pure functions behind MIDI Learn: working out WHAT a user moved from a short
/// burst of messages, and how a controller that does not match the parameter's
/// current value should take over ("pickup").
///
/// Both are stateless or hold a tiny POD, allocate nothing, and never touch a
/// `StateStore`, so a learn UI, a test, or the audio thread can call them.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <pulp/state/midi_decode.hpp>
#include <pulp/state/midi_source.hpp>
#include <span>

namespace pulp::state {

// ── Learn classification ──

/// What a learn burst resolved to.
struct LearnResult {
    bool valid = false;  ///< False when the burst held nothing learnable.
    MidiSource source{}; ///< The controller to bind (channel is the one observed).
    RelativeMode mode = RelativeMode::absolute;
    float confidence = 0.0f; ///< 0..1; below ~0.6 a UI should offer a mode override.
};

namespace detail {

constexpr bool in_range(uint8_t v, uint8_t lo, uint8_t hi) {
    return v >= lo && v <= hi;
}

/// Relative-encoder detection for one 7-bit CC's values. Relative encoders
/// send small tick counts, so their values cluster at the edges of a
/// convention's window; an absolute control passes through the middle.
inline LearnResult classify_cc7_values(std::span<const uint8_t> v, LearnResult base) {
    constexpr uint8_t kReach = 16; // largest tick count a slow-to-brisk turn produces
    constexpr std::size_t kMinEvents = 3;
    base.mode = RelativeMode::absolute;
    base.confidence = v.size() >= 2 ? 0.6f : 0.5f;
    if (v.size() < kMinEvents)
        return base;

    bool twos = true, signed_bit = true, offset = true;
    bool low = false, high = false, up65 = false, down48 = false;
    for (uint8_t x : v) {
        const bool lo = in_range(x, 1, kReach);
        const bool hi = in_range(x, 128 - kReach, 127);
        const bool u65 = in_range(x, 65, 64 + kReach);
        const bool d48 = in_range(x, 64 - kReach, 63);
        twos = twos && (lo || hi);
        signed_bit = signed_bit && (lo || u65);
        offset = offset && (d48 || u65);
        low = low || lo;
        high = high || hi;
        up65 = up65 || u65;
        down48 = down48 || d48;
    }

    // Both directions seen under one convention: strong evidence.
    if (twos && low && high) {
        base.mode = RelativeMode::twos_complement;
        base.confidence = 0.95f;
        return base;
    }
    if (signed_bit && low && up65) {
        base.mode = RelativeMode::signed_bit;
        base.confidence = 0.95f;
        return base;
    }
    if (offset && down48 && up65) {
        base.mode = RelativeMode::binary_offset;
        base.confidence = 0.95f;
        return base;
    }

    // One direction only: an absolute pot sweeping slowly through the same
    // values would look identical, but it ramps through distinct values while
    // an encoder repeats the same tick. Require mostly-repeated values.
    std::size_t repeats = 0;
    for (std::size_t i = 1; i < v.size(); ++i)
        repeats += (v[i] == v[i - 1]);
    if (repeats * 2 < v.size() - 1)
        return base;

    if (twos && (low != high)) {
        base.mode = RelativeMode::twos_complement;
        base.confidence = high ? 0.75f : 0.7f;
    } else if (offset && (down48 != up65)) {
        base.mode = RelativeMode::binary_offset;
        base.confidence = down48 ? 0.7f : 0.55f;
    }
    return base;
}

} // namespace detail

namespace detail {

/// Visit the messages of a burst that stand alone as controllers, in order,
/// with their index. A message the NRPN/RPN protocol consumes is skipped: the
/// parameter-selection CCs (98..101) always, and CC 6, 38, 96 and 97 while a
/// complete selection is held on their channel. Any other CC, including 6, 38
/// and 96/97 with nothing selected, is a plain 7-bit controller.
template <typename Fn> void for_each_standalone(std::span<const RawMidi> burst, Fn&& fn) {
    NrpnDecoder nrpn;
    DecodedMidi sink;
    for (std::size_t i = 0; i < burst.size(); ++i) {
        const RawMidi& m = burst[i];
        if (m.type() == 0xB0) {
            const uint8_t n = m.data1 & 0x7F;
            const bool selector = n >= kCcNrpnLsb && n <= kCcRpnMsb;
            const bool held = nrpn.selected(m.channel());
            (void)nrpn.feed(m, sink);
            if (selector || (held && is_data_entry_cc(n)))
                continue;
        }
        fn(i, m);
    }
}

/// A learnable controller found in a burst, with where it began.
struct LearnCandidate {
    bool found = false;
    std::size_t start = 0; ///< Index of the first message that belongs to it.
    MidiSource source{};
};

/// Every multi-message controller in a burst that completed, each with where
/// it began. The scan makes one pass so that both kinds share the protocol's
/// notion of which messages belong to an NRPN/RPN transaction:
///  - an NRPN/RPN data entry or increment starts at the first selector of its
///    *current* selection. A selection that is replaced (a different selector
///    value, or the other family) starts over; an abandoned partial one does
///    not lend its position to the next, and repeating the same selector
///    bytes keeps the position;
///  - a 14-bit pair starts at its first half and is judged by where it began,
///    not by which pair completed first. A CC the protocol consumes (CC 6, 38,
///    96, 97 under a held selection) is never half of a pair.
struct MultiCandidates {
    static constexpr std::size_t kMax = 16;
    std::array<LearnCandidate, kMax> nrpn{};
    std::size_t nrpn_count = 0;
    std::array<LearnCandidate, kMax> cc14{};
    std::size_t cc14_count = 0;
};

inline MultiCandidates scan_multi(std::span<const RawMidi> burst) {
    struct Selection {
        bool any = false;
        bool is_nrpn = true;
        bool has_msb = false;
        bool has_lsb = false;
        uint8_t msb = 0;
        uint8_t lsb = 0;
        std::size_t start = 0;
    };
    MultiCandidates out;
    NrpnDecoder nrpn;
    Cc14Decoder cc14;
    DecodedMidi d;
    std::array<Selection, 16> selection{};
    std::array<std::array<std::ptrdiff_t, 32>, 16> first;
    for (auto& row : first)
        row.fill(-1);

    for (std::size_t i = 0; i < burst.size(); ++i) {
        const RawMidi& m = burst[i];
        const uint8_t ch = m.channel();
        const uint8_t n = m.data1 & 0x7F;
        const bool cc = m.type() == 0xB0;
        const bool selector = cc && n >= kCcNrpnLsb && n <= kCcRpnMsb;
        const bool consumed = cc && (selector || (nrpn.selected(ch) && is_data_entry_cc(n)));

        if (selector) {
            Selection& sel = selection[ch];
            const bool is_nrpn = n == kCcNrpnMsb || n == kCcNrpnLsb;
            const bool is_msb = n == kCcNrpnMsb || n == kCcRpnMsb;
            const uint8_t v = m.data2 & 0x7F;
            const bool replaces =
                sel.any && sel.is_nrpn == is_nrpn &&
                (is_msb ? sel.has_msb && sel.msb != v : sel.has_lsb && sel.lsb != v);
            if (!sel.any || sel.is_nrpn != is_nrpn || replaces) {
                sel = {};
                sel.any = true;
                sel.is_nrpn = is_nrpn;
                sel.start = i;
            }
            (is_msb ? sel.has_msb : sel.has_lsb) = true;
            (is_msb ? sel.msb : sel.lsb) = v;
        }

        if (nrpn.feed(m, d)) {
            const LearnCandidate found{true, selection[ch].start, d.source};
            // A sweep repeats one controller many times; keep each distinct one once.
            const bool known = std::any_of(
                out.nrpn.begin(), out.nrpn.begin() + out.nrpn_count, [&](const LearnCandidate& c) {
                    return c.start == found.start && c.source == found.source;
                });
            if (!known && out.nrpn_count < out.nrpn.size())
                out.nrpn[out.nrpn_count++] = found;
        }

        if (cc && !consumed && n < 64) {
            auto& at = first[ch][n % 32];
            if (at < 0)
                at = static_cast<std::ptrdiff_t>(i);
            if (cc14.feed(m, d) && d.max_raw == 16383) {
                const LearnCandidate found{
                    true, static_cast<std::size_t>(first[ch][d.source.number]), d.source};
                const bool known =
                    std::any_of(out.cc14.begin(), out.cc14.begin() + out.cc14_count,
                                [&](const LearnCandidate& c) {
                                    return c.start == found.start && c.source == found.source;
                                });
                if (!known && out.cc14_count < out.cc14.size())
                    out.cc14[out.cc14_count++] = found;
            }
        }
    }
    return out;
}

} // namespace detail

/// Decide which controller a burst of messages came from and, for a 7-bit CC,
/// whether it is a relative encoder. Recognises NRPN/RPN (selection + data or
/// increment/decrement), 14-bit CC pairs, 7-bit CC, pitch bend, channel
/// pressure, poly pressure, and program change. Ignores notes and anything
/// else. The controller whose first message comes earliest in the burst wins;
/// a multi-message controller (NRPN, 14-bit pair) counts from its first
/// message, and when it starts with the same message as a 7-bit CC it wins
/// over that CC. A CC the NRPN/RPN protocol is not consuming (CC 6, 38, 96,
/// 97 with nothing selected) is an ordinary 7-bit controller; the selector
/// CCs 98..101 alone, an incomplete selection, learn nothing.
///
/// Detection floor: relative detection needs at least 3 events from the same
/// controller. With fewer, or when the values pass through the middle of the
/// range, the result is `absolute`. A single repeated tick is indistinguishable
/// from an absolute control parked at that value; the confidence reports that.
inline LearnResult classify_learn_sequence(std::span<const RawMidi> burst) {
    LearnResult out;

    detail::LearnCandidate simple;
    detail::for_each_standalone(burst, [&](std::size_t i, const RawMidi& m) {
        DecodedMidi s;
        if (!simple.found && decode_simple(m, s, /*include_data_entry_ccs=*/true))
            simple = {true, i, s.source};
    });

    // Earliest start wins; at the same start the multi-message controller
    // (which contains the simple one) beats the 7-bit reading.
    detail::LearnCandidate best;
    const detail::MultiCandidates multi = detail::scan_multi(burst);
    for (std::size_t k = 0; k < multi.nrpn_count; ++k)
        if (!best.found || multi.nrpn[k].start < best.start)
            best = multi.nrpn[k];
    for (std::size_t k = 0; k < multi.cc14_count; ++k)
        if (!best.found || multi.cc14[k].start < best.start)
            best = multi.cc14[k];
    if (simple.found && (!best.found || simple.start < best.start))
        best = simple;
    if (!best.found)
        return out;

    out.valid = true;
    out.source = best.source;
    out.confidence = 0.9f;

    if (out.source.kind == MidiSourceKind::cc7) {
        uint8_t values[64];
        std::size_t n = 0;
        detail::for_each_standalone(burst, [&](std::size_t, const RawMidi& m) {
            DecodedMidi s;
            if (decode_simple(m, s, true) && s.source == out.source && n < 64)
                values[n++] = static_cast<uint8_t>(s.raw);
        });
        out = detail::classify_cc7_values(std::span<const uint8_t>(values, n), out);
    }
    return out;
}

// ── Takeover ──

/// How a controller whose position differs from the parameter takes over.
enum class TakeoverMode : uint8_t {
    jump,   ///< Apply immediately; the parameter leaps to the controller.
    pickup, ///< Ignore the controller until it reaches or crosses the parameter.
    scale,  ///< Move relative to the controller, converging so both meet at the end of travel.
};

/// Per-mapping takeover memory. Reset whenever something other than this
/// controller moves the parameter (automation, preset load, UI drag).
struct TakeoverState {
    bool engaged = false;
    bool has_last = false;
    float last_input = 0.0f;
};

inline void takeover_reset(TakeoverState& s) {
    s = {};
}

struct TakeoverResult {
    bool apply = false;
    float value = 0.0f; ///< Normalized value to write when `apply`.
};

/// One controller move: `input` and `current` are normalized [0, 1].
/// `epsilon` is the distance regarded as "reached".
inline TakeoverResult takeover_step(TakeoverMode mode, TakeoverState& s, float input, float current,
                                    float epsilon = 0.02f) {
    input = std::clamp(input, 0.0f, 1.0f);
    current = std::clamp(current, 0.0f, 1.0f);
    if (mode == TakeoverMode::jump) {
        s.engaged = true;
        s.has_last = true;
        s.last_input = input;
        return {true, input};
    }

    const bool had_last = s.has_last;
    const float last = s.last_input;
    s.has_last = true;
    s.last_input = input;

    if (s.engaged)
        return {true, input};
    if (std::fabs(input - current) <= epsilon) {
        s.engaged = true;
        return {true, input};
    }
    if (!had_last)
        return {false, 0.0f};

    if (mode == TakeoverMode::pickup) {
        // Crossed the parameter between the last and this position.
        if ((last - current) * (input - current) <= 0.0f) {
            s.engaged = true;
            return {true, input};
        }
        return {false, 0.0f};
    }

    // scale: move by the controller's delta, stretched so the controller's
    // remaining travel (toward the end it is moving to) maps onto the
    // parameter's remaining travel.
    const float delta = input - last;
    float ratio = 1.0f;
    if (delta > 0.0f) {
        const float room_in = 1.0f - last;
        if (room_in > 1e-6f)
            ratio = (1.0f - current) / room_in;
    } else if (delta < 0.0f) {
        if (last > 1e-6f)
            ratio = current / last;
    }
    const float out = std::clamp(current + delta * ratio, 0.0f, 1.0f);
    if (std::fabs(input - out) <= epsilon)
        s.engaged = true;
    return {true, out};
}

} // namespace pulp::state
