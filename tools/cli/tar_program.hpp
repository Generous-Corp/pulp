// tar_program.hpp: which `tar` the CLI runs to unpack a release archive.
//
// Header-only, so a test can pin the choice without a Windows host.
#pragma once

#include "shell_quote.hpp"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace pulp::cli {

// The tar Windows ships, or plain "tar" when `system_root` has none. Git Bash
// puts GNU tar first on PATH, and GNU tar reads `C:\x.tar.gz` as a file on a
// remote host named C ("Cannot connect to C: resolve failed"). This returns a
// raw executable path for direct process APIs; windows_tar_program() provides
// the shell-quoted form.
inline std::string windows_tar_executable(const std::string& system_root) {
    if (system_root.empty())
        return "tar";
    const auto candidate = std::filesystem::path(system_root) / "System32" / "tar.exe";
    std::error_code ec;
    return std::filesystem::is_regular_file(candidate, ec) ? candidate.string() : "tar";
}

inline std::string windows_tar_program(const std::string& system_root) {
    return shell_quote(windows_tar_executable(system_root));
}

// Raw executable path for direct process APIs. Shell command callers should
// use tar_program(), which quotes this value for the active shell.
inline std::string tar_executable() {
#ifdef _WIN32
    const char* root = std::getenv("SystemRoot");
    return windows_tar_executable(root ? root : "");
#else
    return "tar";
#endif
}

inline std::string tar_program() {
    return shell_quote(tar_executable());
}

// The process API takes UTF-8. path.string() would give the Windows ANSI code
// page, which loses characters it cannot hold.
inline std::string process_path_argument(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

// Keep archive extraction arguments separate from the executable. Callers use
// these with pulp::platform::exec so paths cannot be reinterpreted by a shell.
inline std::vector<std::string> tar_extract_arguments(const std::filesystem::path& archive,
                                                      const std::filesystem::path& destination) {
    return {"-xzf", process_path_argument(archive), "-C", process_path_argument(destination)};
}

} // namespace pulp::cli
