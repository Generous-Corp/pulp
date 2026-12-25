// tar_program.hpp: which `tar` the CLI runs to unpack a release archive.
//
// Header-only and stdlib-only, so a test can pin the choice without a Windows
// host.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

namespace pulp::cli {

// The tar Windows ships, or plain "tar" when `system_root` has none. Git Bash
// puts GNU tar first on PATH, and GNU tar reads `C:\x.tar.gz` as a file on a
// remote host named C ("Cannot connect to C: resolve failed"). A path with a
// space also falls back: the result goes unquoted into a command line, because
// cmd.exe strips the outer quotes of a command that starts with one.
inline std::string windows_tar_program(const std::string& system_root) {
    if (system_root.empty() || system_root.find(' ') != std::string::npos)
        return "tar";
    const auto candidate = std::filesystem::path(system_root) / "System32" / "tar.exe";
    std::error_code ec;
    return std::filesystem::is_regular_file(candidate, ec) ? candidate.string() : "tar";
}

inline std::string tar_program() {
#ifdef _WIN32
    const char* root = std::getenv("SystemRoot");
    return windows_tar_program(root ? root : "");
#else
    return "tar";
#endif
}

} // namespace pulp::cli
