#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

namespace pulp::tools {

inline std::filesystem::path managed_home() {
    // An empty value counts as unset, as in the Rust launcher.
    if (auto env = std::getenv("PULP_HOME"); env && *env)
        return env;
#ifdef _WIN32
    if (auto appdata = std::getenv("LOCALAPPDATA"); appdata && *appdata)
        return std::filesystem::path(appdata) / "Pulp";
#else
    if (auto home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".pulp";
#endif
    return std::filesystem::temp_directory_path() / "pulp";
}

inline std::filesystem::path python_wrapper(const std::string& id) {
    auto dir = managed_home() / "tools" / "python-envs" / id;
#ifdef _WIN32
    return dir / "run.bat";
#else
    return dir / "run.sh";
#endif
}

} // namespace pulp::tools
