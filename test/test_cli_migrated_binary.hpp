#pragma once

#include "test_cli_shellout_helpers.hpp"

namespace pulp_test_cli {

struct MigratedCliBinding {
    bool ready = false;
    std::string diagnostic;
};

// These two migrated suites must never use a CLI from another build. Keep the
// check local to the new targets; the shared shellout helper has other callers.
inline MigratedCliBinding inspect_migrated_cli(const fs::path& configured,
                                               const char* override_path) {
    if (configured.empty())
        return {false, "configured pulp CLI path is missing"};

    std::error_code ec;
    if (!fs::is_regular_file(configured, ec))
        return {false, "configured pulp CLI is missing or not a regular file: " +
                           configured.string()};

    if (override_path && *override_path && fs::path(override_path) != configured)
        return {false, "PULP_CLI_PATH does not match configured pulp CLI: " +
                           configured.string()};

    return {true, {}};
}

inline MigratedCliBinding migrated_cli_binding() {
#if defined(PULP_CLI_BINARY)
    return inspect_migrated_cli(fs::path(PULP_CLI_BINARY), std::getenv("PULP_CLI_PATH"));
#else
    return {false, "PULP_CLI_BINARY is not configured for this test target"};
#endif
}

inline void require_migrated_cli() {
    const auto binding = migrated_cli_binding();
    INFO(binding.diagnostic);
    REQUIRE(binding.ready);
}

inline ProcessResult run_migrated_cli(const std::vector<std::string>& args,
                                      int timeout_ms = 30000) {
    const auto binding = migrated_cli_binding();
    if (!binding.ready) {
        ProcessResult result;
        result.exit_code = -1;
        result.stderr_output = binding.diagnostic;
        return result;
    }
#if defined(PULP_CLI_BINARY)
    return exec(fs::path(PULP_CLI_BINARY).string(), args, timeout_ms);
#else
    return {};
#endif
}

inline ProcessResult run_migrated_cli_in_directory(const fs::path& directory,
                                                   const std::vector<std::string>& args,
                                                   int timeout_ms = 30000) {
    const auto binding = migrated_cli_binding();
    if (!binding.ready) {
        ProcessResult result;
        result.exit_code = -1;
        result.stderr_output = binding.diagnostic;
        return result;
    }
#if defined(PULP_CLI_BINARY)
    ScopedCurrentPath cwd(directory);
    return exec(fs::absolute(fs::path(PULP_CLI_BINARY)).string(), args, timeout_ms);
#else
    return {};
#endif
}

} // namespace pulp_test_cli
