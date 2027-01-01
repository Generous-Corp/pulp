// mcp_tools_internal.hpp — Shared implementation details for MCP tool handlers.

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace pulp_mcp {

struct ProbeJsonTemp {
    std::filesystem::path directory;
    std::filesystem::path json_path;
};

// Removes a probe's private temp directory on every exit from the tool that
// made it, including an argument refusal found after the directory exists.
class ProbeJsonTempGuard {
  public:
    explicit ProbeJsonTempGuard(std::filesystem::path directory)
        : directory_(std::move(directory)) {}
    ~ProbeJsonTempGuard() {
        std::error_code ec;
        if (!directory_.empty())
            std::filesystem::remove_all(directory_, ec);
    }
    ProbeJsonTempGuard(const ProbeJsonTempGuard&) = delete;
    ProbeJsonTempGuard& operator=(const ProbeJsonTempGuard&) = delete;

  private:
    std::filesystem::path directory_;
};

std::filesystem::path source_build_cli_path(const std::filesystem::path& root);
bool executable_file(const std::filesystem::path& path);
std::filesystem::path current_process_executable_path(
    const std::filesystem::path& argv0 = {});
std::filesystem::path sibling_pulp_cpp_path(const std::filesystem::path& executable_path);
std::filesystem::path sibling_pulp_path(const std::filesystem::path& executable_path);
ProbeJsonTemp make_private_probe_json_temp(std::string& error);
std::string read_text_file(const std::filesystem::path& path);
bool normalize_structured_json(const std::string& text, std::string& normalized,
                               std::string& error);
std::string import_design_defaults_line();

/// True when this server was built where Pulp's UI comes from Vellum in tree,
/// so Pulp's own screenshot tool and view capture are not built.
bool ui_from_vellum();
/// Tests only: answer ui_from_vellum() as `value`, or as built with nullopt.
void configure_ui_from_vellum_for_testing(std::optional<bool> value);

} // namespace pulp_mcp
