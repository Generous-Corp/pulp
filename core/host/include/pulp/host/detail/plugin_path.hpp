// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace pulp::host::detail {

// Descriptors and worker messages carry UTF-8. Windows filesystem calls
// use UTF-16 regardless of the active ANSI code page.
inline std::filesystem::path plugin_path_from_utf8(std::string_view path) {
#ifdef _WIN32
    try {
        return std::filesystem::path(std::u8string(path.begin(), path.end()));
    } catch (const std::filesystem::filesystem_error&) {
        return {};
    }
#else
    return std::filesystem::path(path);
#endif
}

inline std::string plugin_path_to_utf8(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto utf8 = path.u8string();
    return std::string(utf8.begin(), utf8.end());
#else
    return path.native();
#endif
}

} // namespace pulp::host::detail
