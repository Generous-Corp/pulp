#include <pulp/playback/audio_renderer.hpp>

#include "audio_renderer_internal.hpp"

#include <pulp/audio/format_registry.hpp>
#include <pulp/audio/sample_rate_conversion.hpp>
#include <pulp/playback/offline_stretch_artifact.hpp>
#include <pulp/runtime/crypto.hpp>
#include <pulp/runtime/exceptions.hpp>
#include <pulp/runtime/temporary_file.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <tuple>

namespace pulp::playback {

bool AudioClipConversionArtifact::matches(const std::shared_ptr<const audio::AudioFileData>& source,
                                          std::uint64_t source_start, std::uint64_t source_frames,
                                          double source_frames_per_timeline_frame,
                                          bool requires_host) const noexcept {
    return source_ == source && source_start_ == source_start && source_frames_ == source_frames &&
           source_frames_per_timeline_frame_ == source_frames_per_timeline_frame &&
           (!sample_rate_converter_ || sample_rate_converter_->ready()) &&
           static_cast<bool>(host_rate_converter_) == requires_host &&
           (!host_rate_converter_ ||
            host_rate_converter_->matches_source_slice(source, source_start, source_frames));
}

bool AudioClipRendererProgram::uses_sample_rate_conversion() const noexcept {
    return conversion_artifact && conversion_artifact->sample_rate_converter();
}

bool AudioClipRendererProgram::uses_host_rate_conversion() const noexcept {
    return conversion_artifact && conversion_artifact->host_rate_converter();
}

bool AudioClipRendererProgram::shares_sample_rate_conversion_with(
    const AudioClipRendererProgram& other) const noexcept {
    if (!conversion_artifact || !other.conversion_artifact)
        return false;
    const auto& converter = conversion_artifact->sample_rate_converter();
    return converter && converter == other.conversion_artifact->sample_rate_converter();
}

bool AudioClipRendererProgram::shares_host_rate_conversion_with(
    const AudioClipRendererProgram& other) const noexcept {
    if (!conversion_artifact || !other.conversion_artifact)
        return false;
    const auto& converter = conversion_artifact->host_rate_converter();
    return converter && converter == other.conversion_artifact->host_rate_converter();
}

namespace {

template <typename T>
runtime::Result<T, AudioRendererError> fail(AudioRendererErrorCode code, timeline::ItemId item = {},
                                            timeline::ItemId related = {}, std::uint64_t actual = 0,
                                            std::uint64_t limit = 0) {
    return runtime::Err(AudioRendererError{code, item, related, actual, limit});
}

bool valid_audio(const audio::AudioFileData& value, const AudioRendererLimits& limits) noexcept {
    if (value.sample_rate == 0 || value.channels.empty() ||
        value.channels.size() > limits.max_channels || value.num_frames() == 0 ||
        value.num_frames() > limits.max_asset_frames)
        return false;
    const auto frames = value.channels.front().size();
    return std::all_of(value.channels.begin(), value.channels.end(),
                       [frames](const auto& channel) { return channel.size() == frames; });
}

std::optional<timeline::ContentHash>
decoded_audio_content_hash(const audio::AudioFileData& value) noexcept {
#if defined(__cpp_exceptions)
    try {
#endif
        std::vector<std::uint8_t> identity;
        identity.reserve(24u + value.channels.size() * 40u);
        const auto append_u64 = [&identity](std::uint64_t number) {
            for (unsigned shift = 0; shift < 64; shift += 8)
                identity.push_back(static_cast<std::uint8_t>(number >> shift));
        };
        append_u64(value.sample_rate);
        append_u64(value.channels.size());
        append_u64(value.num_frames());
        for (const auto& channel : value.channels) {
            append_u64(channel.size());
            const auto digest = runtime::sha256(
                reinterpret_cast<const std::uint8_t*>(channel.data()),
                channel.size() * sizeof(float));
            identity.insert(identity.end(), digest.begin(), digest.end());
        }
        return timeline::ContentHash::from_hex(
            runtime::sha256_hex(identity.data(), identity.size()));
#if defined(__cpp_exceptions)
    } catch (const std::bad_alloc&) {
        return std::nullopt;
    } catch (const std::length_error&) {
        return std::nullopt;
    }
#endif
}

struct ResolvedAudioMedia {
    const DecodedAudioAsset* decoded = nullptr;
    std::uint64_t source_start = 0;
    timebase::RationalRate source_rate;
};

runtime::Result<ResolvedAudioMedia, AudioRendererError>
resolve_audio_media(timeline::ItemId item, const timeline::MediaRef& media,
                    const timeline::Project& project, const DecodedAudioAssetPool& assets,
                    const AudioRendererLimits& limits,
                    AudioRendererErrorCode range_error = AudioRendererErrorCode::InvalidClipRange) {
    const auto* metadata = project.find_asset(media.asset_id);
    const auto* decoded = assets.find(media.asset_id);
    if (!metadata || !decoded)
        return fail<ResolvedAudioMedia>(AudioRendererErrorCode::MissingDecodedAsset, item,
                                        media.asset_id);
    if (!valid_audio(*decoded->audio, limits))
        return fail<ResolvedAudioMedia>(AudioRendererErrorCode::InvalidAsset, item, media.asset_id);
    if (metadata->frame_count != decoded->audio->num_frames() ||
        metadata->sample_rate.denominator != 1 ||
        metadata->sample_rate.numerator != decoded->audio->sample_rate)
        return fail<ResolvedAudioMedia>(AudioRendererErrorCode::AssetMetadataMismatch, item,
                                        media.asset_id);
    const auto source_start = static_cast<std::uint64_t>(media.source_start.value);
    if (source_start > decoded->audio->num_frames() ||
        media.frame_count > decoded->audio->num_frames() - source_start)
        return fail<ResolvedAudioMedia>(range_error, item, media.asset_id);
    return runtime::Ok(
        ResolvedAudioMedia{decoded, source_start, metadata->sample_rate.normalized()});
}

std::uint64_t positive_distance(std::int64_t start, std::int64_t end) noexcept {
    if (end <= start)
        return 0;
    return static_cast<std::uint64_t>(end) - static_cast<std::uint64_t>(start);
}

bool add_fits(std::int64_t start, std::uint64_t count) noexcept {
    return count <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) &&
           start <= std::numeric_limits<std::int64_t>::max() - static_cast<std::int64_t>(count);
}

std::optional<AudioRendererError>
validate_clip_program(const AudioClipRendererProgram& clip,
                      const AudioRendererLimits& limits) noexcept {
    const auto error = [&clip](AudioRendererErrorCode code, std::uint64_t actual = 0,
                               std::uint64_t limit = 0) {
        return AudioRendererError{code, clip.id, clip.asset_id, actual, limit};
    };
    if (!clip.id.valid() || !clip.asset_id.valid())
        return error(AudioRendererErrorCode::InvalidIdentity);
    if (!clip.audio || clip.audio->sample_rate == 0 || clip.audio->channels.empty() ||
        clip.audio->num_frames() == 0)
        return error(AudioRendererErrorCode::InvalidAsset);
    if (clip.audio->channels.size() > limits.max_channels)
        return error(AudioRendererErrorCode::CapacityExceeded, clip.audio->channels.size(),
                     limits.max_channels);
    if (clip.audio->num_frames() > limits.max_asset_frames)
        return error(AudioRendererErrorCode::CapacityExceeded, clip.audio->num_frames(),
                     limits.max_asset_frames);
    const auto source_frames = clip.audio->num_frames();
    if (!std::all_of(
            clip.audio->channels.begin(), clip.audio->channels.end(),
            [source_frames](const auto& channel) { return channel.size() == source_frames; }))
        return error(AudioRendererErrorCode::InvalidAsset);
    if (clip.timeline_frame_count == 0 || clip.renderable_timeline_frames == 0 ||
        !add_fits(clip.timeline_start, clip.timeline_frame_count) || clip.source_frame_count == 0 ||
        clip.source_start > source_frames ||
        clip.source_frame_count > source_frames - clip.source_start ||
        !std::isfinite(clip.source_frame_offset) || clip.source_frame_offset < 0.0 ||
        clip.source_frame_offset >= static_cast<double>(clip.source_frame_count) ||
        !std::isfinite(clip.source_frames_per_timeline_frame) ||
        clip.source_frames_per_timeline_frame <= 0.0)
        return error(AudioRendererErrorCode::InvalidClipRange);
    switch (clip.source_time_mapping) {
    case AudioClipRendererProgram::SourceTimeMapping::NativeRate:
        if (clip.offline_stretch_artifact || clip.offline_stretch_provenance ||
            clip.source_frame_phase_end != 0.0)
            return error(AudioRendererErrorCode::InvalidAsset);
        break;
    case AudioClipRendererProgram::SourceTimeMapping::MusicalPhaseResample:
        if (clip.time_domain != AudioClipRendererProgram::TimeDomain::Musical ||
            clip.renderable_timeline_frames != clip.timeline_frame_count ||
            clip.offline_stretch_artifact || clip.offline_stretch_provenance ||
            (clip.source_frame_phase_end != 0.0 &&
             (!std::isfinite(clip.source_frame_phase_end) ||
              clip.source_frame_phase_end <= clip.source_frame_offset ||
              clip.source_frame_phase_end > static_cast<double>(clip.source_frame_count))))
            return error(AudioRendererErrorCode::InvalidClipRange);
        break;
    case AudioClipRendererProgram::SourceTimeMapping::OfflineStretchArtifact:
        if (clip.time_domain != AudioClipRendererProgram::TimeDomain::Musical ||
            !clip.offline_stretch_artifact || clip.audio != clip.offline_stretch_artifact->audio ||
            !clip.offline_stretch_provenance ||
            clip.offline_stretch_provenance->clip_id != clip.id ||
            clip.source_frame_count != clip.timeline_frame_count ||
            clip.renderable_timeline_frames != clip.timeline_frame_count ||
            clip.source_frame_offset != 0.0 || clip.source_frame_phase_end != 0.0 ||
            clip.source_frames_per_timeline_frame != 1.0 ||
            clip.offline_stretch_artifact->key.target_frame_count != clip.audio->num_frames() ||
            clip.offline_stretch_artifact->key.channel_count != clip.audio->num_channels() ||
            // The artifact is keyed to the authored range; this clip may be a
            // window onto part of it, so the two agree by containment. Covering
            // the whole authored range then has to mean reading the whole
            // artifact: a program claiming the full tick range while pointing at
            // a sub-span of frames would play frames that describe other ticks.
            //
            // The converse is deliberately not asserted, because it is not true.
            // Ticks resolve far finer than frames, so a window may correctly
            // read the whole artifact while covering less than the whole
            // authored range: a trim of a few ticks is a trim of no frames at
            // all, and there is no sub-frame edge for the window to move to.
            // The slack that leaves is bounded to exactly that much. The
            // source_frame_count check above ties the window's length to the
            // clip's own timeline length, so a tick window short enough to carry
            // audible material is short in frames too and fails there instead.
            clip.offline_stretch_artifact->key.musical_tick_start.value >
                clip.musical_tick_start.value ||
            clip.offline_stretch_artifact->key.musical_tick_end.value <
                clip.musical_tick_end.value ||
            (clip.offline_stretch_artifact->key.musical_tick_start == clip.musical_tick_start &&
             clip.offline_stretch_artifact->key.musical_tick_end == clip.musical_tick_end &&
             (clip.source_start != 0 || clip.source_frame_count != clip.audio->num_frames())) ||
            clip.offline_stretch_artifact->key.timeline_sample_rate.denominator != 1 ||
            clip.offline_stretch_artifact->key.algorithm !=
                OfflineStretchAlgorithmConfig{limits.offline_stretch_algorithm_version,
                                              limits.offline_stretch_max_time_ratio} ||
            clip.audio->sample_rate !=
                clip.offline_stretch_artifact->key.timeline_sample_rate.numerator ||
            clip.uses_sample_rate_conversion())
            return error(AudioRendererErrorCode::InvalidAsset);
        break;
    default:
        return error(AudioRendererErrorCode::InvalidClipRange);
    }
    if (!std::isfinite(clip.gain_linear) || clip.gain_linear < 0.0f ||
        clip.fade_in_frames > clip.timeline_frame_count ||
        clip.fade_out_frames > clip.timeline_frame_count ||
        (clip.fade_shape != timeline::ClipFadeShape::Linear &&
         clip.fade_shape != timeline::ClipFadeShape::EqualPower))
        return error(AudioRendererErrorCode::InvalidFade);
    if (!clip.conversion_artifact ||
        !clip.conversion_artifact->matches(clip.audio, clip.source_start, clip.source_frame_count,
                                           clip.source_frames_per_timeline_frame,
                                           clip.time_domain ==
                                               AudioClipRendererProgram::TimeDomain::Musical))
        return error(AudioRendererErrorCode::InvalidAsset);
    switch (clip.time_domain) {
    case AudioClipRendererProgram::TimeDomain::Musical:
        if (clip.musical_tick_end.value <= clip.musical_tick_start.value)
            return error(AudioRendererErrorCode::InvalidClipRange);
        break;
    case AudioClipRendererProgram::TimeDomain::Absolute:
        if (clip.musical_tick_start.value != 0 || clip.musical_tick_end.value != 0)
            return error(AudioRendererErrorCode::InvalidClipRange);
        break;
    default:
        return error(AudioRendererErrorCode::InvalidClipRange);
    }
    return std::nullopt;
}

std::optional<std::int64_t> scale_position(std::int64_t value, timebase::RationalRate from,
                                           timebase::RationalRate to) noexcept {
    const auto scaled =
        static_cast<long double>(value) * to.as_long_double() / from.as_long_double();
    if (!std::isfinite(scaled) ||
        scaled < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
        scaled > static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
        return std::nullopt;
    return static_cast<std::int64_t>(std::floor(scaled));
}

struct WideUnsigned {
    std::uint64_t high = 0;
    std::uint64_t low = 0;
};

WideUnsigned multiply_wide(std::uint64_t lhs, std::uint64_t rhs) noexcept {
    constexpr std::uint64_t mask = std::numeric_limits<std::uint32_t>::max();
    const auto lhs_low = lhs & mask;
    const auto lhs_high = lhs >> 32u;
    const auto rhs_low = rhs & mask;
    const auto rhs_high = rhs >> 32u;
    const auto low_product = lhs_low * rhs_low;
    const auto middle = lhs_high * rhs_low + (low_product >> 32u);
    const auto middle_low = (middle & mask) + lhs_low * rhs_high;
    return {lhs_high * rhs_high + (middle >> 32u) + (middle_low >> 32u),
            (middle_low << 32u) | (low_product & mask)};
}

bool wide_less(WideUnsigned lhs, WideUnsigned rhs) noexcept {
    return lhs.high < rhs.high || (lhs.high == rhs.high && lhs.low < rhs.low);
}

WideUnsigned subtract_wide(WideUnsigned lhs, WideUnsigned rhs) noexcept {
    return {lhs.high - rhs.high - (lhs.low < rhs.low), lhs.low - rhs.low};
}

struct WideDivision {
    WideUnsigned quotient;
    WideUnsigned remainder;
};

WideDivision divide_wide(WideUnsigned numerator, WideUnsigned denominator) noexcept {
    WideDivision result;
    if ((denominator.high & (std::uint64_t{1} << 63u)) != 0) {
        if (!wide_less(numerator, denominator)) {
            result.quotient.low = 1;
            result.remainder = subtract_wide(numerator, denominator);
        } else {
            result.remainder = numerator;
        }
        return result;
    }
    for (int bit = 127; bit >= 0; --bit) {
        const auto input_bit =
            bit >= 64 ? (numerator.high >> (bit - 64)) & 1u : (numerator.low >> bit) & 1u;
        result.remainder = {result.remainder.high << 1u | result.remainder.low >> 63u,
                            result.remainder.low << 1u | input_bit};
        if (!wide_less(result.remainder, denominator)) {
            result.remainder = subtract_wide(result.remainder, denominator);
            if (bit >= 64)
                result.quotient.high |= std::uint64_t{1} << (bit - 64);
            else
                result.quotient.low |= std::uint64_t{1} << bit;
        }
    }
    return result;
}

// Media metadata guarantees an integer source rate. Use a portable 128-bit
// quotient here so large legal timeline positions never pass through floating
// point before the checked floor operation.
std::optional<std::int64_t> scale_media_position(std::int64_t value, timebase::RationalRate from,
                                                 timebase::RationalRate to) noexcept {
    from = from.normalized();
    to = to.normalized();
    if (!from.valid() || !to.valid() || from.denominator != 1)
        return std::nullopt;
    const bool negative = value < 0;
    const auto magnitude = negative ? std::uint64_t{0} - static_cast<std::uint64_t>(value)
                                    : static_cast<std::uint64_t>(value);
    const auto numerator = multiply_wide(magnitude, to.numerator);
    const auto denominator = multiply_wide(from.numerator, to.denominator);
    if (denominator.high == 0 && denominator.low == 0)
        return std::nullopt;
    auto divided = divide_wide(numerator, denominator);
    const bool has_remainder = divided.remainder.high != 0 || divided.remainder.low != 0;
    if (negative && has_remainder) {
        ++divided.quotient.low;
        if (divided.quotient.low == 0)
            ++divided.quotient.high;
    }
    const auto limit = negative
                           ? std::uint64_t{1} << 63u
                           : static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (divided.quotient.high != 0 || divided.quotient.low > limit)
        return std::nullopt;
    if (!negative)
        return static_cast<std::int64_t>(divided.quotient.low);
    if (divided.quotient.low == (std::uint64_t{1} << 63u))
        return std::numeric_limits<std::int64_t>::min();
    return -static_cast<std::int64_t>(divided.quotient.low);
}

std::optional<std::uint64_t> scale_duration_ceil(std::uint64_t value, timebase::RationalRate from,
                                                 timebase::RationalRate to) noexcept {
    const auto scaled =
        static_cast<long double>(value) * to.as_long_double() / from.as_long_double();
    if (!std::isfinite(scaled) || scaled <= 0.0L ||
        scaled > static_cast<long double>(std::numeric_limits<std::uint64_t>::max()))
        return std::nullopt;
    return static_cast<std::uint64_t>(std::ceil(scaled));
}

std::optional<std::uint64_t> scale_duration_ceil_from_offset(std::uint64_t value, double offset,
                                                             timebase::RationalRate from,
                                                             timebase::RationalRate to) noexcept {
    const auto remaining = static_cast<long double>(value) - static_cast<long double>(offset);
    const auto scaled = remaining * to.as_long_double() / from.as_long_double();
    if (!std::isfinite(scaled) || scaled <= 0.0L ||
        scaled > static_cast<long double>(std::numeric_limits<std::uint64_t>::max()))
        return std::nullopt;
    return static_cast<std::uint64_t>(std::ceil(scaled));
}

} // namespace

runtime::Result<std::shared_ptr<const DecodedAudioAssetPool>, AudioRendererError>
DecodedAudioAssetPool::create(std::vector<DecodedAudioAsset> assets, AudioRendererLimits limits) {
    if (limits.max_channels == 0 || limits.max_asset_frames == 0)
        return fail<std::shared_ptr<const DecodedAudioAssetPool>>(
            AudioRendererErrorCode::CapacityExceeded);
    std::sort(assets.begin(), assets.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.id < rhs.id; });
    for (std::size_t index = 0; index < assets.size(); ++index) {
        auto& asset = assets[index];
        if (!asset.id.valid())
            return fail<std::shared_ptr<const DecodedAudioAssetPool>>(
                AudioRendererErrorCode::InvalidIdentity, asset.id);
        if (index != 0 && assets[index - 1].id == asset.id)
            return fail<std::shared_ptr<const DecodedAudioAssetPool>>(
                AudioRendererErrorCode::DuplicateAsset, asset.id);
        if (!asset.audio || !valid_audio(*asset.audio, limits))
            return fail<std::shared_ptr<const DecodedAudioAssetPool>>(
                AudioRendererErrorCode::InvalidAsset, asset.id);
        const auto decoded_hash = decoded_audio_content_hash(*asset.audio);
        if (!decoded_hash)
            return fail<std::shared_ptr<const DecodedAudioAssetPool>>(
                AudioRendererErrorCode::CapacityExceeded, asset.id);
        asset.decoded_content_hash = *decoded_hash;
    }
    return runtime::Ok(
        std::shared_ptr<const DecodedAudioAssetPool>(new DecodedAudioAssetPool(std::move(assets))));
}

runtime::Result<DecodedAudioAsset, AudioRendererError>
DecodedAudioAssetPool::decode_wav(timeline::ItemId id, std::span<const std::uint8_t> bytes,
                                  audio::WavDecodeLimits decode_limits) {
    if (!id.valid())
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidIdentity, id);
    // An asset renders against a timeline that assumes its declared length,
    // so a WAV whose header declares more frames than it holds is refused
    // here even though the decoder could recover the frames present.
    decode_limits.refuse_truncated = true;
    auto decoded = audio::decode_wav(bytes, decode_limits);
    if (!decoded)
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
    const auto content_hash =
        timeline::ContentHash::from_hex(runtime::sha256_hex(bytes.data(), bytes.size()));
    if (!content_hash)
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
    return runtime::Ok(DecodedAudioAsset{
        id, std::make_shared<const audio::AudioFileData>(std::move(*decoded)), *content_hash, {}});
}

runtime::Result<DecodedAudioAsset, AudioRendererError>
DecodedAudioAssetPool::decode_file(timeline::ItemId id, const std::string& path,
                                   audio::WavDecodeLimits decode_limits) {
    if (!id.valid())
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidIdentity, id);
    if (path.find('\0') != std::string::npos)
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);

    constexpr std::uint64_t kMaxEncodedBytes = 512ull * 1024 * 1024;
    PULP_TRY {
        const auto file = std::filesystem::u8path(path);
        std::error_code error;
        if (!std::filesystem::is_regular_file(file, error))
            return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
        std::ifstream input(file, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        if (size <= 0 || static_cast<std::uint64_t>(size) > kMaxEncodedBytes)
            return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        input.seekg(0);
        if (!input.read(reinterpret_cast<char*>(bytes.data()),
                        static_cast<std::streamsize>(bytes.size())) ||
            input.peek() != std::ifstream::traits_type::eof())
            return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
        return decode_media(id, bytes, file.extension().string(), decode_limits);
    }
    PULP_CATCH_ALL {
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
    }
    return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
}

runtime::Result<DecodedAudioAsset, AudioRendererError>
DecodedAudioAssetPool::decode_media(timeline::ItemId id, std::span<const std::uint8_t> bytes,
                                    std::string_view extension,
                                    audio::WavDecodeLimits decode_limits) {
    if (!id.valid())
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidIdentity, id);
    // Zero is a refusal in the playback API and means unlimited to the registry.
    if (decode_limits.max_frames == 0 || decode_limits.max_channels == 0 ||
        decode_limits.max_output_bytes == 0 || bytes.empty())
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);

    auto ext = std::string(extension);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char byte) { return static_cast<char>(std::tolower(byte)); });
    if (ext == ".wav" || ext == ".wave")
        return decode_wav(id, bytes, decode_limits);

    // Registry dispatch is by extension. The built-in readers for these
    // extensions register first and enforce the ceilings during decode.
    constexpr std::array<std::string_view, 7> supported{".flac", ".aif", ".aiff", ".aifc",
                                                        ".mp3",  ".ogg", ".oga"};
    if (std::find(supported.begin(), supported.end(), ext) == supported.end() ||
        bytes.size() > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max()))
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);

    PULP_TRY {
        // The registry readers take paths. Stage the exact bytes we hash so
        // replacing the original path cannot change what they decode.
        const runtime::TemporaryFile snapshot(ext);
        if (snapshot.path().empty())
            return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
        std::ofstream output(snapshot.path(), std::ios::binary);
        output.write(reinterpret_cast<const char*>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()));
        output.close();
        if (!output)
            return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);

        const auto& registry = audio::FormatRegistry::instance();
        auto decoded = registry.read(snapshot.path_string(),
                                     {
                                         .max_frames = decode_limits.max_frames,
                                         .max_channels = decode_limits.max_channels,
                                         .max_output_bytes = decode_limits.max_output_bytes,
                                         .refuse_truncated = true,
                                     });
        if (!decoded)
            return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
        const auto content_hash =
            timeline::ContentHash::from_hex(runtime::sha256_hex(bytes.data(), bytes.size()));
        if (!content_hash)
            return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
        return runtime::Ok(
            DecodedAudioAsset{id,
                              std::make_shared<const audio::AudioFileData>(std::move(*decoded)),
                              *content_hash,
                              {}});
    }
    PULP_CATCH_ALL {
        return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
    }
    return fail<DecodedAudioAsset>(AudioRendererErrorCode::InvalidAsset, id);
}

const DecodedAudioAsset* DecodedAudioAssetPool::find(timeline::ItemId id) const noexcept {
    const auto found = std::lower_bound(
        assets_.begin(), assets_.end(), id,
        [](const DecodedAudioAsset& asset, timeline::ItemId wanted) { return asset.id < wanted; });
    return found != assets_.end() && found->id == id ? &*found : nullptr;
}

std::optional<detail::OfflineStretchArtifactWindow>
detail::offline_stretch_artifact_window(const timeline::Clip& clip,
                                        const timebase::CompiledTempoMap& tempo_map,
                                        std::int64_t authored_window_start,
                                        timebase::TickDuration authored_duration) noexcept {
    if (authored_window_start < 0 || clip.end() <= clip.start())
        return std::nullopt;
    const auto duration =
        authored_duration.value > 0 ? authored_duration.value : clip.duration().value;
    if (duration <= 0 || clip.start().value < std::numeric_limits<std::int64_t>::min() +
                                                  authored_window_start)
        return std::nullopt;
    const timebase::TickPosition authored_start{clip.start().value - authored_window_start};
    if (authored_start.value > std::numeric_limits<std::int64_t>::max() - duration)
        return std::nullopt;
    const timebase::TickPosition authored_end{authored_start.value + duration};
    // The retained window has to lie inside the range the artifact is keyed to.
    // Anything else is a lowering that lost track of which clip this is a
    // window onto, and reading the artifact under it would be reading frames
    // that describe other ticks.
    if (clip.end().value > authored_end.value)
        return std::nullopt;
    const auto base = tempo_map.ticks_to_samples(authored_start).value;
    const auto window_start = tempo_map.ticks_to_samples(clip.start()).value;
    const auto window_end = tempo_map.ticks_to_samples(clip.end()).value;
    const auto authored_end_sample = tempo_map.ticks_to_samples(authored_end).value;
    if (window_start < base || window_end < window_start || authored_end_sample < window_end)
        return std::nullopt;
    detail::OfflineStretchArtifactWindow window;
    window.authored_start = authored_start;
    window.authored_end = authored_end;
    // A leaf nothing trimmed starts at the artifact's own first frame, which is
    // a distance of zero and so not a span the distance helper will measure.
    if (!detail::offline_stretch_frame_distance(base, authored_end_sample, window.artifact_frames) ||
        !detail::offline_stretch_frame_distance(window_start, window_end, window.frame_count) ||
        (window_start != base &&
         !detail::offline_stretch_frame_distance(base, window_start, window.frame_start)))
        return std::nullopt;
    if (window.frame_count == 0 || window.frame_start > window.artifact_frames - window.frame_count)
        return std::nullopt;
    return window;
}

std::int64_t AudioClipRendererProgram::timeline_end() const noexcept {
    return timeline_start + static_cast<std::int64_t>(timeline_frame_count);
}

// Both entry points below treat "not a MediaRef" as "not audio". That is the
// only reading of a clip that has no samples of its own, and it is why the
// program compiler classifies content before it gets here — but the assumption
// lives in this file too, so it is asserted here.
static_assert(timeline::kClipContentAlternativeCount == 6,
              "ClipContent gained an alternative: this renderer resolves audio through "
              "MediaRef alone and treats every other alternative as silent. If the new "
              "content can produce audio, give it a resolve path here before widening the "
              "variant; if it cannot, say so at the compiler's content classifier.");

runtime::Result<AudioClipRendererProgram, AudioRendererError>
detail::compile_audio_clip_program_cached(
    const timeline::Clip& clip, const timeline::Project& project,
    const timebase::CompiledTempoMap& tempo_map, const DecodedAudioAssetPool& assets,
    const AudioRendererLimits& limits, AudioSampleRateConverterCache& cache,
    double source_frame_offset, const std::vector<LoweredPlacementFade>& placement_fades,
    double source_frame_phase_end) {
    return detail::compile_audio_clip_program_cached(clip, project, tempo_map, assets, limits,
                                                     cache, source_frame_offset, nullptr,
                                                     placement_fades, source_frame_phase_end);
}

runtime::Result<AudioClipRendererProgram, AudioRendererError>
detail::compile_audio_clip_program_cached(
    const timeline::Clip& clip, const timeline::Project& project,
    const timebase::CompiledTempoMap& tempo_map, const DecodedAudioAssetPool& assets,
    const AudioRendererLimits& limits, AudioSampleRateConverterCache& cache,
    double source_frame_offset, std::shared_ptr<const OfflineStretchArtifact> stretch_artifact,
    const std::vector<LoweredPlacementFade>& placement_fades, double source_frame_phase_end,
    std::int64_t authored_window_start, timebase::TickDuration authored_duration) {
    const auto* media = std::get_if<timeline::MediaRef>(&clip.content());
    if (!media)
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidClipRange, clip.id());
    if (!std::isfinite(source_frame_offset) || source_frame_offset < 0.0 ||
        source_frame_offset >= static_cast<double>(media->frame_count))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidClipRange, clip.id());
    // Zero is the whole reference; anything else must be a real span ending
    // inside the media, or the phase map would read past the source it names.
    if (source_frame_phase_end != 0.0 &&
        (!std::isfinite(source_frame_phase_end) || source_frame_phase_end <= source_frame_offset ||
         source_frame_phase_end > static_cast<double>(media->frame_count)))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidClipRange, clip.id());
    auto resolved = resolve_audio_media(clip.id(), *media, project, assets, limits);
    if (!resolved)
        return runtime::Err(resolved.error());
    if (resolved->decoded->audio->sample_rate > timebase::kMaximumCompiledSampleRate ||
        tempo_map.sample_rate().as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::UnsupportedSampleRate,
                                              clip.id(), media->asset_id);

    std::int64_t timeline_start = 0;
    std::uint64_t timeline_frames = 0;
    std::uint64_t fade_in_frames = 0;
    std::uint64_t fade_out_frames = 0;
    const auto source_rate = resolved->source_rate;
    const auto timeline_rate = tempo_map.sample_rate().normalized();
    const auto native_renderable_frames =
        source_frame_offset == 0.0
            ? scale_duration_ceil(media->frame_count, source_rate, timeline_rate)
            : scale_duration_ceil_from_offset(media->frame_count, source_frame_offset, source_rate,
                                              timeline_rate);
    if (!native_renderable_frames ||
        *native_renderable_frames >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::UnsupportedSampleRate,
                                              clip.id(), media->asset_id);
    const auto playback = clip.playback_properties();
    if (clip.time_anchor() == timeline::ClipTimeAnchor::Musical) {
        const auto start = tempo_map.ticks_to_samples(clip.start()).value;
        const auto end = tempo_map.ticks_to_samples(clip.end()).value;
        timeline_start = start;
        timeline_frames = positive_distance(start, end);
        const auto fade_in_tick =
            clip.start() +
            timebase::TickDuration{static_cast<std::int64_t>(playback.fade_in_duration)};
        const auto fade_out_tick =
            clip.end() -
            timebase::TickDuration{static_cast<std::int64_t>(playback.fade_out_duration)};
        fade_in_frames = positive_distance(start, tempo_map.ticks_to_samples(fade_in_tick).value);
        fade_out_frames = positive_distance(tempo_map.ticks_to_samples(fade_out_tick).value, end);
    } else {
        if (clip.absolute_sample_rate().as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate))
            return fail<AudioClipRendererProgram>(AudioRendererErrorCode::UnsupportedSampleRate,
                                                  clip.id(), media->asset_id);
        const auto projected_start =
            scale_position(clip.absolute_start().value, clip.absolute_sample_rate(), timeline_rate);
        const auto projected_end =
            scale_position(clip.absolute_end().value, clip.absolute_sample_rate(), timeline_rate);
        const auto fade_in_position =
            clip.absolute_start().value + static_cast<std::int64_t>(playback.fade_in_duration);
        const auto fade_out_position =
            clip.absolute_end().value - static_cast<std::int64_t>(playback.fade_out_duration);
        const auto projected_fade_in_end =
            scale_position(fade_in_position, clip.absolute_sample_rate(), timeline_rate);
        const auto projected_fade_out_start =
            scale_position(fade_out_position, clip.absolute_sample_rate(), timeline_rate);
        if (!projected_start || !projected_end || !projected_fade_in_end ||
            !projected_fade_out_start || *projected_end <= *projected_start ||
            *projected_fade_in_end < *projected_start || *projected_fade_out_start > *projected_end)
            return fail<AudioClipRendererProgram>(AudioRendererErrorCode::UnsupportedSampleRate,
                                                  clip.id(), media->asset_id);
        timeline_start = *projected_start;
        timeline_frames = positive_distance(*projected_start, *projected_end);
        fade_in_frames = positive_distance(*projected_start, *projected_fade_in_end);
        fade_out_frames = positive_distance(*projected_fade_out_start, *projected_end);
    }
    if (timeline_frames == 0 || !add_fits(timeline_start, timeline_frames))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidClipRange, clip.id(),
                                              media->asset_id);
    if (!std::isfinite(playback.gain_linear) || playback.gain_linear < 0.0f ||
        fade_in_frames > timeline_frames || fade_out_frames > timeline_frames)
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidFade, clip.id());
    std::shared_ptr<const ClipPlacementFadeProgram> placement_fade;
    if (!placement_fades.empty()) {
        // Ramps arrive only from flattening, which refuses to descend into
        // anything that is not musically anchored, so an absolute clip carrying
        // one means the two sides disagree. Saying so beats converting a tick
        // through a tempo map the clip does not live on.
        if (clip.time_anchor() != timeline::ClipTimeAnchor::Musical)
            return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidFade, clip.id());
        ClipPlacementFadeProgram program;
        program.segments.reserve(placement_fades.size());
        for (const auto& span : placement_fades) {
            // Converted through the same tempo map the clip's own fade edges
            // went through, so a leaf and the ramp over it cannot disagree
            // about where a tick lands, then rebased to the clip's own start
            // because that is the origin the envelope measures from.
            const auto origin = static_cast<double>(timeline_start);
            const auto silent =
                static_cast<double>(tempo_map.ticks_to_samples(span.silent_tick).value) - origin;
            const auto open =
                static_cast<double>(tempo_map.ticks_to_samples(span.open_tick).value) - origin;
            // Coincident ends describe no ramp at all, and the division that
            // reads progress from them yields no number to multiply by.
            if (!std::isfinite(silent) || !std::isfinite(open) || silent == open)
                return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidFade,
                                                      clip.id());
            // A tail ramp reads silent one frame before the tick it ends on.
            // The authored fade-out evaluator measures what remains from a
            // clip's LAST frame rather than from one past it, so anchoring a
            // placement ramp anywhere else would make a fade covering one whole
            // leaf disagree with the identical fade authored on that leaf. Both
            // ends shift together and every leaf under the ramp shifts with
            // them, so the gain stays a function of absolute position.
            const auto tail_anchor = open < silent ? 1.0 : 0.0;
            program.segments.push_back({silent - tail_anchor, open - tail_anchor, span.shape});
        }
        placement_fade = std::make_shared<const ClipPlacementFadeProgram>(std::move(program));
    }
    if (clip.time_conform() == timeline::TimeConform::Stretch) {
        if (!stretch_artifact)
            return fail<AudioClipRendererProgram>(AudioRendererErrorCode::OfflineStretchRequired,
                                                  clip.id(), media->asset_id);
        // The artifact stays keyed to the clip this leaf is a window onto, so a
        // nesting that trimmed the leaf reads a frame span of the same render
        // rather than a render of the trimmed range. Untrimmed, the window is
        // the whole artifact and every field below reads as it always did.
        const auto window = detail::offline_stretch_artifact_window(
            clip, tempo_map, authored_window_start, authored_duration);
        if (!window)
            return fail<AudioClipRendererProgram>(AudioRendererErrorCode::OfflineStretchFailed,
                                                  clip.id(), media->asset_id);
        const auto* metadata = project.find_asset(media->asset_id);
        const auto& key = stretch_artifact->key;
        const auto scaled_input = static_cast<long double>(media->frame_count) *
                                  timeline_rate.as_long_double() /
                                  resolved->source_rate.as_long_double();
        const auto expected_input_frames =
            std::isfinite(scaled_input) && scaled_input > 0.0L &&
                    scaled_input <=
                        static_cast<long double>(std::numeric_limits<std::uint64_t>::max())
                ? static_cast<std::uint64_t>(std::ceil(scaled_input))
                : 0;
        const auto tempo_points = project.tempo_map().points();
        if (!metadata || expected_input_frames == 0 || !stretch_artifact->audio ||
            key.source_content_hash != metadata->content_hash ||
            key.decoded_content_hash != resolved->decoded->decoded_content_hash ||
            key.source_start != resolved->source_start ||
            key.source_frame_count != media->frame_count ||
            key.source_sample_rate != resolved->source_rate ||
            key.timeline_input_frame_count != expected_input_frames ||
            key.channel_count != resolved->decoded->audio->num_channels() ||
            key.algorithm != OfflineStretchAlgorithmConfig{limits.offline_stretch_algorithm_version,
                                                           limits.offline_stretch_max_time_ratio} ||
            key.tempo_points.size() != tempo_points.size() ||
            !std::equal(key.tempo_points.begin(), key.tempo_points.end(), tempo_points.begin()) ||
            key.musical_tick_start != window->authored_start ||
            key.musical_tick_end != window->authored_end ||
            key.timeline_sample_rate != timeline_rate ||
            key.target_frame_count != window->artifact_frames ||
            window->frame_count != timeline_frames ||
            stretch_artifact->audio->sample_rate != timeline_rate.numerator ||
            stretch_artifact->audio->num_frames() != window->artifact_frames)
            return fail<AudioClipRendererProgram>(AudioRendererErrorCode::OfflineStretchFailed,
                                                  clip.id(), media->asset_id);
        auto host_rate_converter =
            cache.get_host(stretch_artifact->audio, window->frame_start, timeline_frames,
                           clip.id(), media->asset_id, limits);
        if (!host_rate_converter)
            return runtime::Err(host_rate_converter.error());
        return runtime::Ok(AudioClipRendererProgram{
            clip.id(),
            media->asset_id,
            stretch_artifact->audio,
            timeline_start,
            timeline_frames,
            window->frame_start,
            timeline_frames,
            0.0,
            timeline_frames,
            1.0,
            std::make_shared<AudioClipConversionArtifact>(stretch_artifact->audio,
                                                          window->frame_start, timeline_frames, 1.0,
                                                          nullptr,
                                                          std::move(host_rate_converter).value()),
            playback.gain_linear,
            fade_in_frames,
            fade_out_frames,
            playback.fade_shape,
            AudioClipRendererProgram::SourceKind::ArrangementClip,
            0,
            AudioClipRendererProgram::TimeDomain::Musical,
            clip.start(),
            clip.end(),
            AudioClipRendererProgram::SourceTimeMapping::OfflineStretchArtifact,
            std::move(stretch_artifact),
            nullptr,
            std::move(placement_fade)});
    }
    auto converter = cache.get(source_rate, timeline_rate, clip.id(), media->asset_id, limits);
    if (!converter)
        return runtime::Err(converter.error());
    const auto source_time_mapping =
        clip.time_conform() == timeline::TimeConform::Resample
            ? AudioClipRendererProgram::SourceTimeMapping::MusicalPhaseResample
            : AudioClipRendererProgram::SourceTimeMapping::NativeRate;
    if (source_time_mapping == AudioClipRendererProgram::SourceTimeMapping::MusicalPhaseResample) {
        const auto tick_span = static_cast<long double>(clip.end().value) -
                               static_cast<long double>(clip.start().value);
        const auto source_span = (source_frame_phase_end != 0.0
                                      ? static_cast<long double>(source_frame_phase_end)
                                      : static_cast<long double>(media->frame_count)) -
                                 static_cast<long double>(source_frame_offset);
        const auto maximum_tempo = tempo_map.maximum_tempo_between(clip.start(), clip.end());
        const auto maximum_ticks_per_sample = static_cast<long double>(maximum_tempo) *
                                              static_cast<long double>(timebase::kTicksPerQuarter) /
                                              (timeline_rate.as_long_double() * 60.0L);
        const auto maximum_source_step = source_span / tick_span * maximum_ticks_per_sample;
        if (!std::isfinite(maximum_source_step) ||
            maximum_source_step >
                static_cast<long double>(
                    audio::PreparedVariableRateConversion::kMaximumSourceFramesPerOutputFrame))
            return fail<AudioClipRendererProgram>(AudioRendererErrorCode::UnsupportedSampleRate,
                                                  clip.id(), media->asset_id);
    }
    const auto renderable_frames =
        source_time_mapping == AudioClipRendererProgram::SourceTimeMapping::MusicalPhaseResample
            ? timeline_frames
            : *native_renderable_frames;
    std::shared_ptr<const audio::PreparedVariableRateConversion> host_rate_converter;
    if (clip.time_anchor() == timeline::ClipTimeAnchor::Musical) {
        auto prepared = cache.get_host(resolved->decoded->audio, resolved->source_start,
                                       media->frame_count, clip.id(), media->asset_id, limits);
        if (!prepared)
            return runtime::Err(prepared.error());
        host_rate_converter = std::move(prepared).value();
    }
    return runtime::Ok(AudioClipRendererProgram{
        clip.id(),
        media->asset_id,
        resolved->decoded->audio,
        timeline_start,
        timeline_frames,
        resolved->source_start,
        media->frame_count,
        source_frame_offset,
        renderable_frames,
        static_cast<double>(source_rate.as_long_double() / timeline_rate.as_long_double()),
        std::make_shared<AudioClipConversionArtifact>(
            resolved->decoded->audio, resolved->source_start, media->frame_count,
            static_cast<double>(source_rate.as_long_double() / timeline_rate.as_long_double()),
            std::move(converter).value(), std::move(host_rate_converter)),
        playback.gain_linear,
        fade_in_frames,
        fade_out_frames,
        playback.fade_shape,
        AudioClipRendererProgram::SourceKind::ArrangementClip,
        0,
        clip.time_anchor() == timeline::ClipTimeAnchor::Musical
            ? AudioClipRendererProgram::TimeDomain::Musical
            : AudioClipRendererProgram::TimeDomain::Absolute,
        clip.time_anchor() == timeline::ClipTimeAnchor::Musical ? clip.start()
                                                                : timebase::TickPosition{},
        clip.time_anchor() == timeline::ClipTimeAnchor::Musical ? clip.end()
                                                                : timebase::TickPosition{},
        source_time_mapping,
        nullptr,
        nullptr,
        std::move(placement_fade),
        source_time_mapping == AudioClipRendererProgram::SourceTimeMapping::MusicalPhaseResample
            ? source_frame_phase_end
            : 0.0});
}

runtime::Result<bool, AudioRendererError> detail::prepare_audio_clip_sample_rate_converters(
    const timeline::Clip& clip, const timeline::Project& project,
    const timebase::CompiledTempoMap& tempo_map, const DecodedAudioAssetPool& assets,
    const AudioRendererLimits& limits, AudioSampleRateConverterCache& cache) {
    const auto* media = std::get_if<timeline::MediaRef>(&clip.content());
    if (!media)
        return runtime::Ok(true);
    auto resolved = resolve_audio_media(clip.id(), *media, project, assets, limits);
    if (!resolved)
        return runtime::Err(resolved.error());
    if (clip.time_conform() == timeline::TimeConform::Stretch)
        return runtime::Ok(true);
    if (resolved->decoded->audio->sample_rate > timebase::kMaximumCompiledSampleRate ||
        tempo_map.sample_rate().as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate))
        return runtime::Err(AudioRendererError{AudioRendererErrorCode::UnsupportedSampleRate,
                                               clip.id(), media->asset_id});
    auto fixed = cache.prepare(resolved->source_rate, tempo_map.sample_rate(), clip.id(),
                               media->asset_id, limits);
    if (!fixed || !*fixed)
        return fixed;
    if (clip.time_anchor() != timeline::ClipTimeAnchor::Musical)
        return runtime::Ok(true);
    return cache.prepare_host(resolved->decoded->audio, resolved->source_start, media->frame_count,
                              clip.id(), media->asset_id, limits);
}

runtime::Result<bool, AudioRendererError> detail::prepare_take_comp_segment_sample_rate_converter(
    const timeline::TakeLane& lane, std::size_t segment_index, const timeline::Project& project,
    const timebase::CompiledTempoMap& tempo_map, const DecodedAudioAssetPool& assets,
    const AudioRendererLimits& limits, AudioSampleRateConverterCache& cache) {
    const auto segments = lane.comp_segments();
    if (segment_index >= segments.size())
        return fail<bool>(AudioRendererErrorCode::InvalidTakeComp, lane.id());
    const auto* take = lane.find_take(segments[segment_index].take_id);
    if (!take)
        return runtime::Err(AudioRendererError{AudioRendererErrorCode::InvalidTakeComp, lane.id(),
                                               segments[segment_index].take_id});
    auto resolved = resolve_audio_media(take->id(), take->media(), project, assets, limits,
                                        AudioRendererErrorCode::InvalidTakeComp);
    if (!resolved)
        return runtime::Err(resolved.error());
    const auto source_rate = take->sample_rate().normalized();
    const auto timeline_rate = tempo_map.sample_rate().normalized();
    if (source_rate != resolved->source_rate ||
        source_rate.as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate) ||
        timeline_rate.as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate))
        return runtime::Err(AudioRendererError{AudioRendererErrorCode::UnsupportedSampleRate,
                                               take->id(), take->media().asset_id});
    return cache.prepare(source_rate, timeline_rate, take->id(), take->media().asset_id, limits);
}

runtime::Result<bool, AudioRendererError> detail::prepare_track_freeze_sample_rate_converter(
    const timeline::Track& track, const timeline::Project& project,
    const timebase::CompiledTempoMap& tempo_map, const DecodedAudioAssetPool& assets,
    const AudioRendererLimits& limits, AudioSampleRateConverterCache& cache) {
    if (!track.freeze())
        return fail<bool>(AudioRendererErrorCode::InvalidClipRange, track.id());
    auto resolved = resolve_audio_media(track.id(), track.freeze()->media, project, assets, limits);
    if (!resolved)
        return runtime::Err(resolved.error());
    const auto source_rate = track.freeze()->sample_rate.normalized();
    const auto timeline_rate = tempo_map.sample_rate().normalized();
    if (source_rate != resolved->source_rate ||
        source_rate.as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate) ||
        timeline_rate.as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate))
        return runtime::Err(AudioRendererError{AudioRendererErrorCode::UnsupportedSampleRate,
                                               track.id(), track.freeze()->media.asset_id});
    return cache.prepare(source_rate, timeline_rate, track.id(), track.freeze()->media.asset_id,
                         limits);
}

runtime::Result<AudioClipRendererProgram, AudioRendererError> compile_take_comp_segment_program(
    const timeline::TakeLane& lane, std::size_t segment_index, const timeline::Project& project,
    const timebase::CompiledTempoMap& tempo_map, const DecodedAudioAssetPool& assets,
    const AudioRendererLimits& limits) {
    detail::AudioSampleRateConverterCache cache;
    return detail::compile_take_comp_segment_program_cached(lane, segment_index, project, tempo_map,
                                                            assets, limits, cache);
}

runtime::Result<AudioClipRendererProgram, AudioRendererError>
compile_audio_clip_program(const timeline::Clip& clip, const timeline::Project& project,
                           const timebase::CompiledTempoMap& tempo_map,
                           const DecodedAudioAssetPool& assets, const AudioRendererLimits& limits) {
    detail::AudioSampleRateConverterCache cache;
    return detail::compile_audio_clip_program_cached(clip, project, tempo_map, assets, limits,
                                                     cache);
}

runtime::Result<AudioClipRendererProgram, AudioRendererError>
detail::compile_take_comp_segment_program_cached(
    const timeline::TakeLane& lane, std::size_t segment_index, const timeline::Project& project,
    const timebase::CompiledTempoMap& tempo_map, const DecodedAudioAssetPool& assets,
    const AudioRendererLimits& limits, AudioSampleRateConverterCache& cache) {
    const auto segments = lane.comp_segments();
    if (segment_index >= segments.size() ||
        segment_index >= std::numeric_limits<std::uint32_t>::max())
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidTakeComp, lane.id());
    const auto& segment = segments[segment_index];
    const auto* take = lane.find_take(segment.take_id);
    if (!take)
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidTakeComp, lane.id(),
                                              segment.take_id);
    auto resolved = resolve_audio_media(take->id(), take->media(), project, assets, limits,
                                        AudioRendererErrorCode::InvalidTakeComp);
    if (!resolved)
        return runtime::Err(resolved.error());
    const auto source_rate = take->sample_rate().normalized();
    const auto timeline_rate = tempo_map.sample_rate().normalized();
    if (source_rate != resolved->source_rate ||
        source_rate.as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate) ||
        timeline_rate.as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::UnsupportedSampleRate,
                                              take->id(), take->media().asset_id);
    auto converter =
        cache.get(source_rate, timeline_rate, take->id(), take->media().asset_id, limits);
    if (!converter)
        return runtime::Err(converter.error());
    const auto offset =
        static_cast<std::uint64_t>(segment.range.start.value - take->placement_start().value);
    if (offset > take->media().frame_count ||
        segment.range.sample_count > take->media().frame_count - offset)
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidTakeComp, lane.id(),
                                              take->id());
    const auto end =
        segment.range.start.value + static_cast<std::int64_t>(segment.range.sample_count);
    const auto projected_start =
        scale_media_position(segment.range.start.value, source_rate, timeline_rate);
    const auto projected_end = scale_media_position(end, source_rate, timeline_rate);
    if (!projected_start || !projected_end || *projected_end <= *projected_start)
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::UnsupportedSampleRate,
                                              take->id(), take->media().asset_id);
    const auto timeline_frames = positive_distance(*projected_start, *projected_end);
    if (!add_fits(*projected_start, timeline_frames))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidTakeComp, lane.id(),
                                              take->id());
    return runtime::Ok(AudioClipRendererProgram{
        take->id(),
        take->media().asset_id,
        resolved->decoded->audio,
        *projected_start,
        timeline_frames,
        resolved->source_start + offset,
        segment.range.sample_count,
        0.0,
        timeline_frames,
        static_cast<double>(source_rate.as_long_double() / timeline_rate.as_long_double()),
        std::make_shared<AudioClipConversionArtifact>(
            resolved->decoded->audio, resolved->source_start + offset, segment.range.sample_count,
            static_cast<double>(source_rate.as_long_double() / timeline_rate.as_long_double()),
            std::move(converter).value(), nullptr),
        1.0f,
        0,
        0,
        timeline::ClipFadeShape::Linear,
        AudioClipRendererProgram::SourceKind::TakeCompSegment,
        static_cast<std::uint32_t>(segment_index + 1),
        AudioClipRendererProgram::TimeDomain::Absolute,
        {},
        {},
        AudioClipRendererProgram::SourceTimeMapping::NativeRate,
        nullptr,
        nullptr,
    });
}

runtime::Result<AudioClipRendererProgram, AudioRendererError>
detail::compile_track_freeze_program_cached(const timeline::Track& track,
                                            const timeline::Project& project,
                                            const timebase::CompiledTempoMap& tempo_map,
                                            const DecodedAudioAssetPool& assets,
                                            const AudioRendererLimits& limits,
                                            AudioSampleRateConverterCache& cache) {
    if (!track.freeze())
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidClipRange, track.id());
    const auto& freeze = *track.freeze();
    auto resolved = resolve_audio_media(track.id(), freeze.media, project, assets, limits);
    if (!resolved)
        return runtime::Err(resolved.error());
    const auto source_rate = freeze.sample_rate.normalized();
    const auto timeline_rate = tempo_map.sample_rate().normalized();
    if (source_rate != resolved->source_rate ||
        source_rate.as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate) ||
        timeline_rate.as_long_double() >
            static_cast<long double>(timebase::kMaximumCompiledSampleRate))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::UnsupportedSampleRate,
                                              track.id(), freeze.media.asset_id);
    auto converter =
        cache.get(source_rate, timeline_rate, track.id(), freeze.media.asset_id, limits);
    if (!converter)
        return runtime::Err(converter.error());
    if (freeze.media.frame_count >
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidClipRange, track.id(),
                                              freeze.media.asset_id);
    const auto signed_frames = static_cast<std::int64_t>(freeze.media.frame_count);
    if (freeze.placement_start.value > std::numeric_limits<std::int64_t>::max() - signed_frames)
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidClipRange, track.id(),
                                              freeze.media.asset_id);
    const auto end = freeze.placement_start.value + signed_frames;
    const auto projected_start =
        scale_media_position(freeze.placement_start.value, source_rate, timeline_rate);
    const auto projected_end = scale_media_position(end, source_rate, timeline_rate);
    if (!projected_start || !projected_end || *projected_end <= *projected_start)
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::UnsupportedSampleRate,
                                              track.id(), freeze.media.asset_id);
    const auto timeline_frames = positive_distance(*projected_start, *projected_end);
    if (!add_fits(*projected_start, timeline_frames))
        return fail<AudioClipRendererProgram>(AudioRendererErrorCode::InvalidClipRange, track.id(),
                                              freeze.media.asset_id);
    return runtime::Ok(AudioClipRendererProgram{
        track.id(),
        freeze.media.asset_id,
        resolved->decoded->audio,
        *projected_start,
        timeline_frames,
        resolved->source_start,
        freeze.media.frame_count,
        0.0,
        timeline_frames,
        static_cast<double>(source_rate.as_long_double() / timeline_rate.as_long_double()),
        std::make_shared<AudioClipConversionArtifact>(
            resolved->decoded->audio, resolved->source_start, freeze.media.frame_count,
            static_cast<double>(source_rate.as_long_double() / timeline_rate.as_long_double()),
            std::move(converter).value(), nullptr),
        1.0f,
        0,
        0,
        timeline::ClipFadeShape::Linear,
        AudioClipRendererProgram::SourceKind::FrozenTrack,
        0,
        AudioClipRendererProgram::TimeDomain::Absolute,
        {},
        {},
        AudioClipRendererProgram::SourceTimeMapping::NativeRate,
        nullptr,
        nullptr,
    });
}

runtime::Result<AudioClipRendererProgram, AudioRendererError>
compile_track_freeze_program(const timeline::Track& track, const timeline::Project& project,
                             const timebase::CompiledTempoMap& tempo_map,
                             const DecodedAudioAssetPool& assets,
                             const AudioRendererLimits& limits) {
    detail::AudioSampleRateConverterCache cache;
    return detail::compile_track_freeze_program_cached(track, project, tempo_map, assets, limits,
                                                       cache);
}

runtime::Result<std::shared_ptr<const AudioTrackRendererProgram>, AudioRendererError>
link_audio_track_program(timeline::ItemId track_id, std::vector<AudioClipRendererProgram> clips,
                         const AudioRendererLimits& limits) {
    if (!track_id.valid())
        return fail<std::shared_ptr<const AudioTrackRendererProgram>>(
            AudioRendererErrorCode::InvalidIdentity, track_id);
    if (clips.size() > limits.max_clips)
        return fail<std::shared_ptr<const AudioTrackRendererProgram>>(
            AudioRendererErrorCode::CapacityExceeded, track_id, {}, clips.size(), limits.max_clips);
    using Key = std::tuple<AudioClipRendererProgram::SourceKind, std::uint64_t>;
    std::vector<Key> ids;
    ids.reserve(clips.size());
    for (const auto& clip : clips) {
        if (const auto invalid = validate_clip_program(clip, limits))
            return runtime::Err(*invalid);
        std::uint64_t source_identity = 0;
        switch (clip.source_kind) {
        case AudioClipRendererProgram::SourceKind::ArrangementClip:
            if (clip.source_ordinal != 0)
                return fail<std::shared_ptr<const AudioTrackRendererProgram>>(
                    AudioRendererErrorCode::InvalidIdentity, clip.id);
            source_identity = clip.id.value;
            break;
        case AudioClipRendererProgram::SourceKind::TakeCompSegment:
            if (clip.source_ordinal == 0)
                return fail<std::shared_ptr<const AudioTrackRendererProgram>>(
                    AudioRendererErrorCode::InvalidIdentity, clip.id);
            source_identity = clip.source_ordinal;
            break;
        case AudioClipRendererProgram::SourceKind::FrozenTrack:
            if (clip.source_ordinal != 0 || clip.id != track_id)
                return fail<std::shared_ptr<const AudioTrackRendererProgram>>(
                    AudioRendererErrorCode::InvalidIdentity, clip.id);
            source_identity = clip.id.value;
            break;
        default:
            return fail<std::shared_ptr<const AudioTrackRendererProgram>>(
                AudioRendererErrorCode::InvalidIdentity, clip.id);
        }
        ids.emplace_back(clip.source_kind, source_identity);
    }
    std::sort(ids.begin(), ids.end());
    const auto duplicate = std::adjacent_find(ids.begin(), ids.end());
    if (duplicate != ids.end())
        return fail<std::shared_ptr<const AudioTrackRendererProgram>>(
            AudioRendererErrorCode::InvalidIdentity,
            std::get<0>(*duplicate) == AudioClipRendererProgram::SourceKind::ArrangementClip
                ? timeline::ItemId{std::get<1>(*duplicate)}
                : track_id);
    std::sort(clips.begin(), clips.end(), [](const auto& lhs, const auto& rhs) {
        return std::tuple(lhs.timeline_start, lhs.source_kind, lhs.id.value, lhs.source_ordinal) <
               std::tuple(rhs.timeline_start, rhs.source_kind, rhs.id.value, rhs.source_ordinal);
    });
    return runtime::Ok(std::shared_ptr<const AudioTrackRendererProgram>(
        new AudioTrackRendererProgram(track_id, std::move(clips))));
}

} // namespace pulp::playback
