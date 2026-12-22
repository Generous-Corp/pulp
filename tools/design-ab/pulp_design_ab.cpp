// Forward the legacy design A/B command to the installed Vellum runner.

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <sys/wait.h>
#endif

#ifndef PULP_VELLUM_PINNED_VERSION
#error "PULP_VELLUM_PINNED_VERSION must name pulp.lock's pinned Vellum version"
#endif

namespace fs = std::filesystem;

namespace {

bool executable_file(const fs::path& path) {
    std::error_code ec;
    return !path.empty() && fs::is_regular_file(path, ec) &&
           (fs::status(path, ec).permissions() & fs::perms::owner_exec) != fs::perms::none;
}

fs::path path_runner() {
    const char* path_env = std::getenv("PATH");
    if (!path_env)
        return {};
    std::string paths(path_env);
    size_t start = 0;
    while (start <= paths.size()) {
        const size_t end = paths.find(':', start);
        const auto directory = paths.substr(start, end == std::string::npos ? end : end - start);
        const fs::path candidate =
            fs::path(directory.empty() ? "." : directory) / "vellum-design-ab";
        if (executable_file(candidate))
            return candidate;
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return {};
}

fs::path bundled_runner(const char* argv0) {
    std::error_code ec;
    const auto executable = fs::canonical(argv0, ec);
    if (ec || executable.empty())
        return {};
    const auto sdk = executable.parent_path().parent_path() / "share" / "pulp" / "vellum-sdk" /
                     PULP_VELLUM_PINNED_VERSION / "sdk";
    const auto root = fs::canonical(sdk, ec);
    if (ec || root != sdk || !fs::is_directory(root, ec))
        return {};
    const auto runner = fs::canonical(root / "bin" / "vellum-design-ab", ec);
    if (ec || runner.parent_path() != root / "bin" || !executable_file(runner))
        return {};
    return runner;
}

std::string shell_quote(const std::string& value) {
    std::string quoted("'");
    for (const char ch : value) {
        if (ch == '\'')
            quoted += "'\\''";
        else
            quoted += ch;
    }
    quoted += '\'';
    return quoted;
}

int run_runner(const fs::path& runner, int argc, char** argv) {
#ifdef _WIN32
    const std::string runner_string = runner.string();
    std::vector<const char*> arguments;
    arguments.reserve(static_cast<size_t>(argc) + 1);
    arguments.push_back(runner_string.c_str());
    for (int i = 1; i < argc; ++i)
        arguments.push_back(argv[i]);
    arguments.push_back(nullptr);
    return _spawnv(_P_WAIT, runner_string.c_str(), arguments.data());
#else
    std::string command = shell_quote(runner.string());
    for (int i = 1; i < argc; ++i)
        command += " " + shell_quote(argv[i]);
    return std::system(command.c_str());
#endif
}

} // namespace

int main(int argc, char** argv) {
    fs::path runner;
    if (const char* explicit_runner = std::getenv("PULP_DESIGN_AB");
        explicit_runner && *explicit_runner) {
        if (executable_file(explicit_runner))
            runner = explicit_runner;
    } else {
        runner = path_runner();
        if (runner.empty())
            runner = bundled_runner(argv[0]);
    }
    if (runner.empty()) {
        std::cerr << "pulp-design-ab: the installed Vellum design A/B runner was not found.\n"
                  << "  Install Vellum " << PULP_VELLUM_PINNED_VERSION
                  << " or set PULP_DESIGN_AB to its vellum-design-ab executable.\n";
        return 2;
    }
    const int status = run_runner(runner, argc, argv);
#ifdef _WIN32
    return status;
#else
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return 1;
#endif
}
