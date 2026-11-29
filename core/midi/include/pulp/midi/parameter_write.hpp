#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace pulp::midi {

enum class MidiParameterKind { kRegistered, kNonRegistered };
enum class MidiParameterValueWidth { k7Bit, k14Bit };

struct MidiParameterWriteRequest {
    MidiParameterKind kind = MidiParameterKind::kRegistered;
    int channel = 0;   ///< Zero-based, 0..15.
    int parameter = 0; ///< 14-bit parameter number.
    int value = 0;     ///< Exact unscaled value in the selected width.
    MidiParameterValueWidth width = MidiParameterValueWidth::k7Bit;
};

/// An ordered MIDI 1.0 parameter selection and data-entry sequence.
class MidiParameterWrite {
  public:
    using Message = std::array<std::uint8_t, 3>;

    /// Emits selection MSB, selection LSB, Data Entry MSB, and Data Entry
    /// LSB for a 14-bit value. The sequence leaves the parameter selected.
    /// Registered parameter 0x3fff is the null selection and cannot be written.
    /// Invalid requests fail before emitting any messages.
    [[nodiscard]] static constexpr std::optional<MidiParameterWrite>
    encode(MidiParameterWriteRequest request) noexcept {
        constexpr int kMax14 = 0x3fff;
        constexpr int kMax7 = 0x7f;
        const bool registered = request.kind == MidiParameterKind::kRegistered;
        const bool wide = request.width == MidiParameterValueWidth::k14Bit;
        if ((!registered && request.kind != MidiParameterKind::kNonRegistered) ||
            (!wide && request.width != MidiParameterValueWidth::k7Bit) || request.channel < 0 ||
            request.channel > 15 || request.parameter < 0 || request.parameter > kMax14 ||
            (registered && request.parameter == kMax14) || request.value < 0 ||
            request.value > (wide ? kMax14 : kMax7))
            return std::nullopt;

        const auto status = static_cast<std::uint8_t>(0xb0 | request.channel);
        const auto cc = [status](std::uint8_t controller, int value) constexpr -> Message {
            return {status, controller, static_cast<std::uint8_t>(value)};
        };

        MidiParameterWrite result;
        result.messages_[0] = cc(registered ? 101 : 99, request.parameter >> 7);
        result.messages_[1] = cc(registered ? 100 : 98, request.parameter & kMax7);
        result.messages_[2] = cc(6, wide ? request.value >> 7 : request.value);
        if (wide) {
            result.messages_[3] = cc(38, request.value & kMax7);
            result.size_ = 4;
        }
        return result;
    }

    [[nodiscard]] constexpr std::span<const Message> messages() const& noexcept {
        return {messages_.data(), size_};
    }
    std::span<const Message> messages() const&& = delete;

  private:
    constexpr MidiParameterWrite() noexcept = default;
    std::array<Message, 4> messages_{};
    std::size_t size_ = 3;
};

} // namespace pulp::midi
