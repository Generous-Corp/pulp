#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace pulp::midi::detail {

inline constexpr std::uint8_t kSysexStart = 0xf0;
inline constexpr std::uint8_t kSysexEnd = 0xf7;

constexpr bool is_midi_status_byte(std::uint8_t byte) noexcept {
    return (byte & 0x80) != 0;
}

enum class SysexFrameStatus { kComplete, kExpectedStart, kUnexpectedStatus, kUnterminated, kLimit };

struct SysexFrameScan {
    SysexFrameStatus status;
    std::size_t position; // Consumed byte count on completion, otherwise the error offset.
};

inline SysexFrameScan scan_strict_sysex_frame(std::span<const std::uint8_t> bytes,
                                              std::size_t max_bytes) noexcept {
    if (bytes.empty() || bytes.front() != kSysexStart)
        return {SysexFrameStatus::kExpectedStart, 0};
    if (max_bytes == 0)
        return {SysexFrameStatus::kLimit, 0};
    for (std::size_t offset = 1; offset < bytes.size(); ++offset) {
        if (offset >= max_bytes)
            return {SysexFrameStatus::kLimit, offset};
        const auto byte = bytes[offset];
        if (byte == kSysexEnd)
            return {SysexFrameStatus::kComplete, offset + 1};
        if (is_midi_status_byte(byte))
            return {SysexFrameStatus::kUnexpectedStatus, offset};
    }
    return {SysexFrameStatus::kUnterminated, bytes.size()};
}

} // namespace pulp::midi::detail
