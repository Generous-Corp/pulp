#pragma once

#include <pulp/audio/audio_file_layout.hpp>
#include <pulp/audio/format_registry.hpp>
#include <pulp/audio/wav_decoder.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pulp_cli_audio {

// Keep file-derived text printable ASCII before handing it to CHOC's JSON
// writer. In particular, C0 controls and invalid UTF-8 bytes must not leak.
inline std::string safe_text(std::string_view input) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (const unsigned char byte : input) {
        if (byte >= 0x20 && byte < 0x7f && byte != '"' && byte != '\\') {
            result.push_back(static_cast<char>(byte));
        } else {
            result += "<0x";
            result.push_back(hex[byte >> 4]);
            result.push_back(hex[byte & 0x0f]);
            result.push_back('>');
        }
    }
    return result;
}

inline std::string display_name(const std::string& file) {
    const auto name = std::filesystem::path(file).filename().string();
    return safe_text(name.empty() ? file : name);
}

inline std::optional<std::vector<std::uint8_t>> read_wav_bytes(const std::string& path,
                                                               std::string& reason) {
    const auto limits = pulp::audio::as_wav_decode_limits(pulp::audio::DecodeLimits{});
    constexpr std::uint64_t kContainerOverhead = 16ull * 1024u * 1024u;
    const auto max_bytes = 2u * limits.max_output_bytes + kContainerOverhead;
    std::vector<std::uint8_t> encoded;
    try {
#if defined(_WIN32)
        const auto wide_path = std::filesystem::path(path);
        const HANDLE handle = CreateFileW(
            wide_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            reason = "input must be an existing regular WAV file";
            return {};
        }
        struct CloseHandleOnExit {
            HANDLE value;
            ~CloseHandleOnExit() {
                CloseHandle(value);
            }
        } close{handle};
        BY_HANDLE_FILE_INFORMATION info{};
        LARGE_INTEGER size{};
        if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
            !GetFileSizeEx(handle, &size) || size.QuadPart <= 0 ||
            static_cast<std::uint64_t>(size.QuadPart) > max_bytes) {
            reason = "input must be a bounded regular WAV file";
            return {};
        }
        encoded.resize(static_cast<std::size_t>(size.QuadPart));
        std::size_t offset = 0;
        while (offset < encoded.size()) {
            DWORD got = 0;
            const auto count =
                static_cast<DWORD>(std::min<std::size_t>(encoded.size() - offset, 1u << 20));
            if (!ReadFile(handle, encoded.data() + offset, count, &got, nullptr) || got == 0) {
                reason = "could not read the complete WAV file";
                return {};
            }
            offset += got;
        }
        std::uint8_t extra = 0;
        DWORD got = 0;
        if (!ReadFile(handle, &extra, 1, &got, nullptr) || got != 0) {
            reason = "WAV file changed while reading";
            return {};
        }
#else
        const int descriptor = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (descriptor < 0) {
            reason = "input must be an existing regular WAV file";
            return {};
        }
        struct CloseFdOnExit {
            int value;
            ~CloseFdOnExit() {
                ::close(value);
            }
        } close{descriptor};
        struct stat info{};
        if (::fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
            static_cast<std::uint64_t>(info.st_size) > max_bytes) {
            reason = "input must be a bounded regular WAV file";
            return {};
        }
        encoded.resize(static_cast<std::size_t>(info.st_size));
        std::size_t offset = 0;
        while (offset < encoded.size()) {
            const auto got = ::read(descriptor, encoded.data() + offset, encoded.size() - offset);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0) {
                reason = "could not read the complete WAV file";
                return {};
            }
            offset += static_cast<std::size_t>(got);
        }
        std::uint8_t extra = 0;
        if (::read(descriptor, &extra, 1) != 0) {
            reason = "WAV file changed while reading";
            return {};
        }
#endif
        return encoded;
    } catch (const std::bad_alloc&) {
        reason = "not enough memory for the WAV file";
    } catch (const std::length_error&) {
        reason = "WAV file exceeds the supported size";
    } catch (const std::filesystem::filesystem_error&) {
        reason = "input must be an existing regular WAV file";
    }
    return {};
}

inline std::optional<pulp::audio::AudioFileData> read_wav(const std::string& path,
                                                          std::string& reason) {
    auto snapshot = read_wav_bytes(path, reason);
    if (!snapshot)
        return {};
    const auto limits = pulp::audio::as_wav_decode_limits(pulp::audio::DecodeLimits{});
    const auto& encoded = *snapshot;
    try {
        const auto layout = pulp::audio::walk_wave_layout(
            pulp::audio::WaveByteCursor::over(encoded.data(), encoded.size()));
        const auto inspected = pulp::audio::inspect_audio_file_layout(
            std::span<const std::uint8_t>(encoded.data(), encoded.size()));
        const bool incomplete =
            std::any_of(inspected.regions.begin(), inspected.regions.end(), [](const auto& region) {
                return region.actual_size < region.declared_size ||
                       region.note == "shorter than a chunk header";
            });
        if (encoded.size() < 8 || layout.riff_size > encoded.size() - 8 ||
            layout.has_warning(pulp::audio::LayoutWarningKind::chunk_past_eof) ||
            inspected.regions_truncated || incomplete) {
            reason = "could not decode complete declared WAV envelope";
            return {};
        }
        auto strict = limits;
        strict.refuse_truncated = true;
        auto data = pulp::audio::decode_wav(encoded, strict);
        if (!data || data->empty() || data->sample_rate == 0) {
            reason = "could not decode a non-empty WAV file";
            return {};
        }
        for (const auto& channel : data->channels)
            if (std::any_of(channel.begin(), channel.end(),
                            [](float sample) { return !std::isfinite(sample); })) {
                reason = "WAV contains a non-finite sample";
                return {};
            }
        return data;
    } catch (const std::bad_alloc&) {
        reason = "not enough memory for the WAV file";
    } catch (const std::length_error&) {
        reason = "WAV file exceeds the supported size";
    } catch (const std::filesystem::filesystem_error&) {
        reason = "input must be an existing regular WAV file";
    }
    return {};
}

} // namespace pulp_cli_audio
