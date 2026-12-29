#include <pulp/audio/wave_layout.hpp>

#include "support/wav_fixture_builders.hpp"

#include <catch2/catch_test_macros.hpp>

#include <limits>

using pulp::audio::LayoutWarningKind;
using pulp::audio::WaveByteCursor;
using pulp::audio::WaveRefusal;
using pulp::audio::walk_wave_layout;
using pulp_test::wav::Bytes;
using pulp_test::wav::make_format;
using pulp_test::wav::make_rf64;
using pulp_test::wav::make_wav;

TEST_CASE("wave layout walks PCM and RF64 headers without decoding payloads",
          "[audio][wave-layout]") {
    const auto pcm = make_wav(make_format(1u, 2u, 48'000u, 16u), Bytes(8u, 0u));
    const auto layout = walk_wave_layout(WaveByteCursor::over(pcm));
    REQUIRE(layout.refusal == WaveRefusal::none);
    CHECK(layout.envelope == pulp::audio::WaveEnvelope::riff);
    CHECK(layout.has_fmt);
    CHECK(layout.has_data);
    CHECK(layout.data_declared == 8u);
    CHECK(layout.data_present == 8u);
    CHECK_FALSE(layout.has_warning(LayoutWarningKind::truncated_data));

    const auto rf64 = make_rf64(make_format(1u, 1u, 96'000u, 16u), Bytes(4u, 0u));
    const auto large = walk_wave_layout(WaveByteCursor::over(rf64));
    REQUIRE(large.refusal == WaveRefusal::none);
    CHECK(large.envelope == pulp::audio::WaveEnvelope::rf64);
    CHECK(large.has_ds64);
    CHECK(large.ds64_data_size == 4u);
    CHECK(large.data_declared == 4u);
}

TEST_CASE("wave layout reports truncation and refuses malformed input",
          "[audio][wave-layout]") {
    auto truncated = make_wav(make_format(1u, 1u, 44'100u, 16u), Bytes(2u, 0u));
    truncated[40] = 0x08u;
    truncated[41] = 0x00u;
    const auto layout = walk_wave_layout(WaveByteCursor::over(truncated));
    REQUIRE(layout.refusal == WaveRefusal::none);
    CHECK(layout.data_declared == 8u);
    CHECK(layout.data_present == 2u);
    CHECK(layout.has_warning(LayoutWarningKind::truncated_data));

    const Bytes empty{};
    const auto refused = walk_wave_layout(WaveByteCursor::over(empty));
    CHECK(refused.refusal == WaveRefusal::not_wave);

    Bytes short_header{'R', 'I', 'F', 'F', 0u, 0u, 0u, 0u, 'W', 'A', 'V', 'E'};
    const auto short_layout = walk_wave_layout(WaveByteCursor::over(short_header));
    CHECK(short_layout.refusal == WaveRefusal::no_fmt);
}

TEST_CASE("wave byte cursor bounds reads and handles extreme sizes",
          "[audio][wave-layout]") {
    const Bytes bytes{1u, 2u, 3u};
    auto cursor = WaveByteCursor::over(bytes);
    std::uint8_t out[4]{};
    CHECK(cursor.read(1u, out, sizeof(out)) == 2u);
    CHECK(out[0] == 2u);
    CHECK(out[1] == 3u);
    CHECK(cursor.read(99u, out, sizeof(out)) == 0u);
    CHECK(cursor.read(0u, out, 0u) == 0u);
    const auto huge = WaveByteCursor::over(nullptr, std::numeric_limits<std::uint64_t>::max());
    CHECK(huge.read(std::numeric_limits<std::uint64_t>::max(), out, 1u) == 0u);
}
