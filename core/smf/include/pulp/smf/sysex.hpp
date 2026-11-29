#pragma once

#include <pulp/runtime/result.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace pulp::smf {

struct SysexExtractionLimits {
    /// Maximum bytes in one assembled frame, including F0 and F7.
    std::size_t max_frame_bytes = 1024u * 1024u;
    /// Maximum assembled frame bytes across the file, including delimiters.
    std::size_t max_total_bytes = 16u * 1024u * 1024u;
    std::size_t max_frames = 65'536;
};

struct SysexFrame {
    std::uint16_t track_index;       ///< Zero-based MTrk index.
    std::int64_t start_tick;         ///< Absolute SMF tick of the F0 event in this track.
    std::int64_t end_tick;           ///< Absolute SMF tick of the terminating packet.
    std::vector<std::uint8_t> bytes; ///< Complete on-wire frame, including F0 and F7.
};

struct SysexExtraction {
    std::uint16_t ticks_per_quarter;
    /// Track chunk order, then event order within each track.
    std::vector<SysexFrame> frames;
};

enum class SysexExtractionErrorCode : std::uint8_t {
    kTruncated,
    kMalformedFile,
    kUnsupportedFile,
    kLimitExceeded,
};

struct SysexExtractionError {
    SysexExtractionErrorCode code;
    std::string message;
};

/// Extract complete SysEx frames from metrical format 0 or 1 SMF bytes.
/// An F0 event can continue in F7 packets on the same track. The final
/// payload must end with F7. Nonterminal bytes must be 7-bit data. Meta events
/// may separate packets, but a new F0, a channel event or track end before
/// completion rejects the file. Standalone F7 escape events are skipped.
/// The decoder's standard file, track, event, tick and payload limits also
/// apply. Extraction returns owned frames only after the whole file passes.
[[nodiscard]] runtime::Result<SysexExtraction, SysexExtractionError>
extract_sysex(std::span<const std::uint8_t> file_bytes, const SysexExtractionLimits& limits = {});

} // namespace pulp::smf
