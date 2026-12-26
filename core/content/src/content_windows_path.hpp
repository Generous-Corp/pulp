#pragma once

#include <string_view>

#ifdef _WIN32
#include <windows.h>
#endif

namespace pulp::state::detail {

struct WindowsContentPath {
    std::wstring_view anchor;
    std::wstring_view relative;
};

constexpr WindowsContentPath split_windows_content_path(std::wstring_view path) {
    const bool extended = path.starts_with(L"\\\\?\\");
    const std::size_t drive = extended ? 4 : 0;
    if (path.size() >= drive + 3 && path[drive + 1] == L':' && path[drive + 2] == L'\\' &&
        ((path[drive] >= L'A' && path[drive] <= L'Z') ||
         (path[drive] >= L'a' && path[drive] <= L'z'))) {
        return {path.substr(0, drive + 3), path.substr(drive + 3)};
    }

    if (!path.starts_with(L"\\\\") || path.starts_with(L"\\\\.\\"))
        return {};
    std::size_t server = 2;
    if (extended) {
        if (path.size() < 8 || (path[4] != L'U' && path[4] != L'u') ||
            (path[5] != L'N' && path[5] != L'n') || (path[6] != L'C' && path[6] != L'c') ||
            path[7] != L'\\') {
            return {};
        }
        server = 8;
    }

    // A network directory handle starts at the share root.
    const auto server_end = path.find(L'\\', server);
    if (server_end == std::wstring_view::npos || server_end == server)
        return {};
    const auto share = server_end + 1;
    const auto share_end = path.find(L'\\', share);
    if (share == path.size() || share_end == share)
        return {};
    if (share_end == std::wstring_view::npos)
        return {path, {}};
    return {path.substr(0, share_end), path.substr(share_end + 1)};
}

#ifdef _WIN32
// NT synchronous handles require SYNCHRONIZE even for a directory walk.
inline constexpr ACCESS_MASK kContentDirectoryTraverse =
    FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;

constexpr ACCESS_MASK content_input_access(bool is_input) {
    return is_input ? FILE_GENERIC_READ : kContentDirectoryTraverse;
}
#endif

} // namespace pulp::state::detail
