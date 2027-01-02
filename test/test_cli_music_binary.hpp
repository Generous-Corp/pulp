#pragma once

#include "test_cli_shellout_helpers.hpp"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace pulp_test_cli_music {

// Use the CLI from this CMake configure, regardless of a shellout override.
inline std::filesystem::path music_cli_binary() {
#if defined(PULP_CLI_BINARY)
    const auto configured = std::filesystem::path(PULP_CLI_BINARY);
    // The negative proof may force absence, but cannot select another binary.
    const char* absent = std::getenv("PULP_TEST_MUSIC_CLI_ABSENT");
    if (absent && std::string_view(absent) == "1")
        return configured.string() + ".intentionally-absent";
    return configured;
#else
    return {};
#endif
}

inline pulp::platform::ProcessResult run_music_at(const std::filesystem::path& binary,
                                                  const std::vector<std::string>& args) {
    if (binary.empty() || !std::filesystem::is_regular_file(binary)) {
        pulp::platform::ProcessResult result;
        result.exit_code = -1;
        result.stderr_output = "configured music CLI missing at " + binary.string();
        return result;
    }
    return pulp::platform::exec(binary.string(), args, 30000);
}

inline pulp::platform::ProcessResult run_music(const std::vector<std::string>& args) {
    return run_music_at(music_cli_binary(), args);
}

} // namespace pulp_test_cli_music
