#include "support/fixture_root.hpp"

#include <catch2/catch_test_macros.hpp>
#include <pulp/audio/format_registry.hpp>
#include <pulp/playback/audio_renderer.hpp>
#include <pulp/runtime/crypto.hpp>

#include <filesystem>
#include <initializer_list>
#include <utility>

namespace {

using pulp::audio::FormatRegistry;
using pulp::audio::WavDecodeLimits;
using pulp::playback::AudioRendererErrorCode;
using pulp::playback::DecodedAudioAssetPool;
using pulp::timeline::ItemId;

std::filesystem::path fixture(const char* filename) {
    return pulp_test::fixture_root() / "test/fixtures/fuzz/audio-decoder" / filename;
}

} // namespace

TEST_CASE("asset pool decodes supported media files within WAV-equivalent ceilings",
          "[playback][asset-decode]") {
    for (const auto* filename : {"wav-pcm16-mono-canonical44.wav", "flac-fixed-blocksize-mono.flac",
                                 "aiff-pcm16-mono.aiff", "mp3-cbr-mono.mp3",
                                 "ogg-vorbis-mono.ogg"}) {
        CAPTURE(filename);
        const auto path = fixture(filename).string();
        const auto reference = FormatRegistry::instance().read(path);
        REQUIRE(reference);
        REQUIRE(reference->num_frames() > 1);
        REQUIRE(reference->sample_rate > 0);
        REQUIRE(reference->num_channels() == 1);
        const WavDecodeLimits exact{
            .max_frames = reference->num_frames(),
            .max_channels = 1,
            .max_output_bytes = reference->num_frames() * sizeof(float),
        };
        auto decoded = DecodedAudioAssetPool::decode_file({3}, path, exact);
        REQUIRE(decoded);
        const auto encoded_hash = pulp::runtime::sha256_file_hex(path, 1024 * 1024);
        REQUIRE(encoded_hash);
        REQUIRE(decoded.value().content_hash.valid());
        CHECK(decoded.value().content_hash.to_hex() == *encoded_hash);
        auto pool = DecodedAudioAssetPool::create({std::move(decoded).value()});
        REQUIRE(pool);
        const auto* asset = pool.value()->find({3});
        REQUIRE(asset);
        CHECK(asset->decoded_content_hash.valid());
        CHECK(asset->audio->sample_rate == reference->sample_rate);
        CHECK(asset->audio->channels == reference->channels);

        auto limits = exact;
        --limits.max_frames;
        const auto too_many_frames = DecodedAudioAssetPool::decode_file({3}, path, limits);
        REQUIRE_FALSE(too_many_frames);
        CHECK(too_many_frames.error().code == AudioRendererErrorCode::InvalidAsset);
        limits = exact;
        --limits.max_output_bytes;
        const auto too_many_bytes = DecodedAudioAssetPool::decode_file({3}, path, limits);
        REQUIRE_FALSE(too_many_bytes);
        CHECK(too_many_bytes.error().code == AudioRendererErrorCode::InvalidAsset);
    }
}

TEST_CASE("asset pool refuses excessive channel count and zero decode ceilings",
          "[playback][asset-decode]") {
    const auto path = fixture("aifc-sowt-pcm16-stereo.aifc").string();
    const auto control = DecodedAudioAssetPool::decode_file({3}, path);
    REQUIRE(control);
    REQUIRE(control.value().audio->num_channels() == 2);

    for (const auto limits : {WavDecodeLimits{.max_channels = 1},
                              WavDecodeLimits{.max_frames = 0},
                              WavDecodeLimits{.max_channels = 0},
                              WavDecodeLimits{.max_output_bytes = 0}}) {
        CAPTURE(limits.max_frames, limits.max_channels, limits.max_output_bytes);
        const auto refused = DecodedAudioAssetPool::decode_file({3}, path, limits);
        REQUIRE_FALSE(refused);
        CHECK(refused.error().code == AudioRendererErrorCode::InvalidAsset);
        CHECK(refused.error().item == ItemId{3});
    }
}

TEST_CASE("asset pool file decode refuses truncated media and invalid requests",
          "[playback][asset-decode]") {
    const auto path = fixture("wav-data-past-eof.wav").string();
    const auto info = FormatRegistry::instance().read_info(path);
    REQUIRE(info);
    REQUIRE(info->truncated);
    REQUIRE(FormatRegistry::instance().read(path));

    for (const auto* filename : {"wav-data-past-eof.wav", "flac-truncated-midframe.flac",
                                 "mp3-truncated-frame.mp3", "ogg-truncated-page.ogg",
                                 "aiff-ssnd-past-eof.aiff"}) {
        CAPTURE(filename);
        const auto truncated = DecodedAudioAssetPool::decode_file({3}, fixture(filename).string());
        REQUIRE_FALSE(truncated);
        CHECK(truncated.error().code == AudioRendererErrorCode::InvalidAsset);
        CHECK(truncated.error().item == ItemId{3});
    }

    const auto invalid_id = DecodedAudioAssetPool::decode_file({}, path);
    REQUIRE_FALSE(invalid_id);
    CHECK(invalid_id.error().code == AudioRendererErrorCode::InvalidIdentity);

    for (const auto* filename : {"missing.wav", "README.md"}) {
        CAPTURE(filename);
        const auto refused = DecodedAudioAssetPool::decode_file({3}, fixture(filename).string());
        REQUIRE_FALSE(refused);
        CHECK(refused.error().code == AudioRendererErrorCode::InvalidAsset);
    }
}
