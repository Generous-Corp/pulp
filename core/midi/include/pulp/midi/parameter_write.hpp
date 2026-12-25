#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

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
    // Only this class can name this, so only encode() makes a sequence. MSVC
    // 14.52 refuses a private constructor when it evaluates encode() at compile
    // time.
    struct EncodeOnly {
        constexpr explicit EncodeOnly() noexcept {}
    };

  public:
    using Message = std::array<std::uint8_t, 3>;

    constexpr explicit MidiParameterWrite(EncodeOnly) noexcept {}

    /// Emits selection MSB, selection LSB, Data Entry MSB, and Data Entry
    /// LSB for a 14-bit value. The sequence leaves the parameter selected.
    /// Address 0x3fff is reserved in both families, matching Pulp's RpnParser.
    /// Invalid requests fail before emitting any messages.
    [[nodiscard]] static constexpr MidiParameterWrite
    encode(MidiParameterWriteRequest request) noexcept {
        constexpr int kMax14 = 0x3fff;
        constexpr int kMax7 = 0x7f;
        const bool registered = request.kind == MidiParameterKind::kRegistered;
        const bool wide = request.width == MidiParameterValueWidth::k14Bit;
        if ((!registered && request.kind != MidiParameterKind::kNonRegistered) ||
            (!wide && request.width != MidiParameterValueWidth::k7Bit) || request.channel < 0 ||
            request.channel > 15 || request.parameter < 0 || request.parameter >= kMax14 ||
            request.value < 0 || request.value > (wide ? kMax14 : kMax7))
            return MidiParameterWrite(EncodeOnly{});

        const auto status = static_cast<std::uint8_t>(0xb0 | request.channel);
        const auto cc = [status](std::uint8_t controller, int value) constexpr -> Message {
            return {status, controller, static_cast<std::uint8_t>(value)};
        };

        MidiParameterWrite result(EncodeOnly{});
        result.size_ = 3;
        result.messages_[0] = cc(registered ? 101 : 99, request.parameter >> 7);
        result.messages_[1] = cc(registered ? 100 : 98, request.parameter & kMax7);
        result.messages_[2] = cc(6, wide ? request.value >> 7 : request.value);
        if (wide) {
            result.messages_[3] = cc(38, request.value & kMax7);
            result.size_ = 4;
        }
        return result;
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return size_ != 0;
    }
    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] constexpr Message operator[](std::size_t index) const noexcept {
        return messages_[index];
    }

    [[nodiscard]] constexpr const Message* begin() const& noexcept {
        return messages_.data();
    }
    [[nodiscard]] constexpr const Message* end() const& noexcept {
        return begin() + size_;
    }
    const Message* begin() const&& = delete;
    const Message* end() const&& = delete;

  private:
    std::array<Message, 4> messages_{};
    std::size_t size_ = 0;
};

} // namespace pulp::midi
