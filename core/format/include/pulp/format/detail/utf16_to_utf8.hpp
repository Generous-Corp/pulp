#pragma once

#include <cstddef>
#include <string>

namespace pulp::format::detail {

/// Convert a NUL-terminated UTF-16 buffer of at most @p capacity units (a VST3
/// `String128`, for example) to UTF-8. A surrogate that is not half of a valid
/// pair becomes U+FFFD rather than an invalid UTF-8 sequence.
template <typename Unit> std::string utf16_to_utf8(const Unit* units, std::size_t capacity) {
    std::string out;
    for (std::size_t i = 0; i < capacity && units[i] != 0; ++i) {
        char32_t cp = static_cast<char16_t>(units[i]);
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            const char32_t low = i + 1 < capacity ? static_cast<char16_t>(units[i + 1]) : 0;
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                ++i;
            } else {
                cp = 0xFFFD;
            }
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    return out;
}

} // namespace pulp::format::detail
