#pragma once

#include <string>
#include <string_view>

namespace pulp::cli {

// Quote the directory of a Windows executable for PowerShell. An empty result
// means that printing a command could target a different installation.
inline std::string windows_repair_directory(std::wstring_view path) {
    const auto slash = path.find_last_of(L"\\/");
    if (slash == path.npos || slash + 1 == path.size())
        return {};
    const bool drive =
        slash >= 2 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/') &&
        ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z'));
    if (!drive && !(path.starts_with(L"\\\\") && path.find(L'\\', 2) < slash))
        return {};
    for (const auto c : path)
        if (c < L' ' || c > L'~')
            return {};

    // Keep the separator for a drive root, including an extended-length path.
    std::string quoted = "'";
    for (const auto c : path.substr(0, slash + (path[slash - 1] == L':'))) {
        if (c == L'\'')
            quoted += '\'';
        quoted += static_cast<char>(c);
    }
    return quoted + "'";
}

} // namespace pulp::cli
