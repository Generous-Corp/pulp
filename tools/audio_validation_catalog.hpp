#pragma once

#include "tool_install_paths.hpp"
#include <choc/text/choc_JSON.h>
#include <sstream>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace pulp::tools::validation {

// The rows and texts are data. The Rust launcher reads the same file.
inline constexpr char kCatalog[] =
#include "audio_validation_catalog.inc"
    ;

inline choc::value::Value catalog_data() {
    return choc::json::parse(kCatalog);
}

inline bool executable(const std::filesystem::path& path) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        return false;
#ifdef _WIN32
    return true;
#else
    return ::access(path.c_str(), X_OK) == 0;
#endif
}

// The platform PATH helper shells out to which on POSIX.
inline bool quality_lab_installed() {
    constexpr auto id = "audio-quality-lab";
    if (executable(python_wrapper(id)))
        return true;
    std::error_code ec;
    const auto managed = managed_home() / "tools" / id;
    for (std::filesystem::recursive_directory_iterator it(managed, ec), end; !ec && it != end;
         it.increment(ec))
        if (it->path().filename() == id && executable(it->path()))
            return true;
    const auto* path = std::getenv("PATH");
    if (!path)
        return false;
    std::istringstream paths(path);
    std::string dir;
#ifdef _WIN32
    while (std::getline(paths, dir, ';')) {
        if (!dir.empty() && executable(std::filesystem::path(dir) / "audio-quality-lab.exe"))
            return true;
    }
#else
    while (std::getline(paths, dir, ':')) {
        if (!dir.empty() && executable(std::filesystem::path(dir) / id))
            return true;
    }
#endif
    return false;
}

inline std::string catalog(bool cli, bool json) {
    const auto data = catalog_data();
    const auto text_of = [](const choc::value::ValueView& v) { return std::string(v.getString()); };
    auto report = choc::value::createObject("");
    report.addMember("schema", "pulp.audio.validate-discovery.v1");
    report.addMember("exit_code", 0);
    report.addMember("available", cli);
    // This listing starts no measurement engine. Its release remains unchecked.
    report.addMember("release_checked", false);
    auto rows = choc::value::createEmptyArray();
    std::ostringstream text;
    for (const auto op : data["operations"]) {
        const auto mcp = text_of(op["mcp"]);
        const auto next =
            cli ? "pulp audio validate " + text_of(op["arguments"]) : text_of(data["remedy"]);
        auto row = choc::value::createObject("");
        row.addMember("id", op["id"]);
        row.addMember("mcp", !mcp.empty());
        if (!mcp.empty())
            row.addMember("mcp_operation", mcp);
        row.addMember("input", op["input"]);
        row.addMember("available", cli);
        row.addMember("status", cli ? "available" : "unavailable");
        if (!cli)
            row.addMember("reason", data["missing"]);
        row.addMember("next_step", next);
        rows.addArrayElement(row);
        text << op["id"].getString() << (mcp.empty() ? " (CLI only" : " (MCP ") << mcp << ")  "
             << op["input"].getString() << "\n  " << next << '\n';
    }
    report.addMember("operations", rows);
    const auto lab = data["delegate"];
    const bool installed = quality_lab_installed();
    const auto action = text_of(lab[installed ? "installed" : "missing"]);
    auto delegate = choc::value::createObject("");
    delegate.addMember("id", lab["id"]);
    delegate.addMember("installed", installed);
    delegate.addMember("mcp_tool", lab["mcp_tool"]);
    delegate.addMember("requires_project_for_mcp", lab["requires_project_for_mcp"]);
    delegate.addMember("next_step", action);
    if (!installed)
        delegate.addMember("reason", lab["reason"]);
    report.addMember("delegate", delegate);
    text << "audio-quality-lab (MCP pulp_audio_compare in a source project, "
         << (installed ? "installed" : "not installed") << ")\n  " << action << '\n'
         << data["release_note"].getString() << '\n';
    return json ? choc::json::toString(report, false) : text.str();
}

} // namespace pulp::tools::validation
