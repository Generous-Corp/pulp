// Strict MP3 reads over streams that change header fields part way through:
// a variable-bitrate stream is complete, a cut one is refused, and a trailing
// ID3v1 tag does not make a stream incomplete.

#include "support/unique_temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <pulp/audio/audio_file.hpp>
#include <pulp/audio/format_registry.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <ios>
#include <vector>

namespace {

// MPEG-1 Layer III mono frames of zeroed payload; the strict scan reads only
// headers, and a zero payload decodes as silence. `byte2` carries the bitrate
// and sample-rate indices. A stream that changes bitrate and sample rate part
// way through is valid, and dr_mp3's frame-to-frame header comparison treats
// the sample-rate change as a mismatch.
std::vector<uint8_t> mp3_zero_frame(uint8_t byte2, std::size_t bytes) {
    std::vector<uint8_t> frame(bytes, 0);
    frame[0] = 0xFF;
    frame[1] = 0xFB;
    frame[2] = byte2;
    frame[3] = 0xC0;
    return frame;
}

std::vector<uint8_t> vbr_stream() {
    std::vector<uint8_t> out;
    for (int i = 0; i < 6; ++i) {
        const bool low = i >= 3;
        const auto frame = low ? mp3_zero_frame(0x54, 192) : mp3_zero_frame(0x90, 417);
        out.insert(out.end(), frame.begin(), frame.end());
    }
    return out;
}

bool strict_read_succeeds(const std::vector<uint8_t>& bytes) {
    pulp::test::ScopedTempDir dir("pulp-mp3-vbr");
    const auto path = dir.path / "stream.mp3";
    {
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
    }
    pulp::audio::DecodeLimits limits;
    limits.refuse_truncated = true;
    return pulp::audio::FormatRegistry::instance().read(path.string(), limits).has_value();
}

} // namespace

TEST_CASE("a strict MP3 read accepts a complete VBR stream whose bitrate changes",
          "[audio][mp3][vbr]") {
    CHECK(strict_read_succeeds(vbr_stream()));
}

TEST_CASE("a strict MP3 read refuses a VBR stream cut mid-frame after a bitrate change",
          "[audio][mp3][vbr]") {
    auto bytes = vbr_stream();
    bytes.resize(bytes.size() - 100); // last 64 kbps / 48 kHz frame loses its tail
    CHECK_FALSE(strict_read_succeeds(bytes));
}

TEST_CASE("a strict MP3 read still accepts a stream followed by an ID3v1 tag",
          "[audio][mp3][vbr]") {
    auto bytes = vbr_stream();
    std::vector<uint8_t> tag(128, 0);
    std::memcpy(tag.data(), "TAG", 3);
    bytes.insert(bytes.end(), tag.begin(), tag.end());
    CHECK(strict_read_succeeds(bytes));
}
