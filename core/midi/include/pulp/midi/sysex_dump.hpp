#pragma once

#include <pulp/midi/detail/sysex_bytes.hpp>
#include <pulp/runtime/result.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace pulp::midi {

namespace detail {

template <typename T> inline constexpr bool is_span = false;
template <typename T, std::size_t Extent>
inline constexpr bool is_span<std::span<T, Extent>> = true;

} // namespace detail

struct SysexDumpLimits {
    std::size_t max_file_bytes = 16 * 1024 * 1024;
    std::size_t max_frame_bytes = 1024 * 1024;
    std::size_t max_frames = 65536;
};

enum class SysexDumpError {
    kEmpty,
    kExpectedStart,
    kUnexpectedStatus,
    kUnterminatedFrame,
    kFileLimit,
    kFrameLimit,
    kFrameCountLimit,
};

struct SysexDumpFailure {
    SysexDumpError code;
    std::size_t offset; ///< Zero-based input byte offset, or input size for EOF.
};

struct SysexDumpFrame {
    std::size_t offset;
    std::span<const std::uint8_t> bytes; ///< Includes F0 and F7.
};

/// Validated strict binary SysEx dump. The caller keeps the source bytes
/// alive and unchanged for the lifetime of the view and all returned spans.
class SysexDumpView {
  public:
    /// Accepts consecutive F0..F7 frames with 7-bit payload bytes. Transport
    /// realtime bytes are invalid in a dump. This checks framing only.
    /// The file limit is checked first. Each frame consumes at least two
    /// bytes, and a frame limit includes both delimiters.
    [[nodiscard]] static runtime::Result<SysexDumpView, SysexDumpFailure>
    parse(std::span<const std::uint8_t> bytes, SysexDumpLimits limits = {}) {
        using runtime::Err;
        using runtime::Ok;

        if (bytes.size() > limits.max_file_bytes)
            return Err(SysexDumpFailure{SysexDumpError::kFileLimit, limits.max_file_bytes});
        if (bytes.empty())
            return Err(SysexDumpFailure{SysexDumpError::kEmpty, 0});

        std::size_t count = 0;
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            if (bytes[offset] != detail::kSysexStart)
                return Err(SysexDumpFailure{SysexDumpError::kExpectedStart, offset});
            if (count == limits.max_frames)
                return Err(SysexDumpFailure{SysexDumpError::kFrameCountLimit, offset});

            const auto scan =
                detail::scan_strict_sysex_frame(bytes.subspan(offset), limits.max_frame_bytes);
            switch (scan.status) {
            case detail::SysexFrameStatus::kComplete:
                offset += scan.position;
                ++count;
                break;
            case detail::SysexFrameStatus::kExpectedStart:
                return Err(SysexDumpFailure{SysexDumpError::kExpectedStart, offset});
            case detail::SysexFrameStatus::kUnexpectedStatus:
                return Err(
                    SysexDumpFailure{SysexDumpError::kUnexpectedStatus, offset + scan.position});
            case detail::SysexFrameStatus::kUnterminated:
                return Err(
                    SysexDumpFailure{SysexDumpError::kUnterminatedFrame, offset + scan.position});
            case detail::SysexFrameStatus::kLimit:
                return Err(SysexDumpFailure{SysexDumpError::kFrameLimit, offset + scan.position});
            }
        }
        return Ok(SysexDumpView(bytes, count));
    }

    // A temporary owning container would expire before the returned view.
    template <typename Range>
        requires(!std::is_lvalue_reference_v<Range> &&
                 !detail::is_span<std::remove_cvref_t<Range>> &&
                 std::is_convertible_v<Range, std::span<const std::uint8_t>>)
    static runtime::Result<SysexDumpView, SysexDumpFailure> parse(Range&&,
                                                                  SysexDumpLimits = {}) = delete;

    [[nodiscard]] std::size_t frame_count() const noexcept {
        return frame_count_;
    }

    /// Visits frames in file order without copying. Work is linear in the
    /// source bytes. The visitor owns any work or storage it performs.
    template <typename Visitor> void for_each_frame(Visitor&& visit) const {
        std::size_t start = 0;
        for (std::size_t offset = 0; offset < bytes_.size(); ++offset) {
            if (bytes_[offset] != detail::kSysexEnd)
                continue;
            visit(SysexDumpFrame{start, bytes_.subspan(start, offset - start + 1)});
            start = offset + 1;
        }
    }

  private:
    SysexDumpView(std::span<const std::uint8_t> bytes, std::size_t frame_count) noexcept
        : bytes_(bytes), frame_count_(frame_count) {}

    std::span<const std::uint8_t> bytes_;
    std::size_t frame_count_;
};

} // namespace pulp::midi
