// upgrade_install.hpp -- helpers for installing release-archive payloads.
//
// A standalone native pulp can install a release containing a Rust launcher,
// its native engine and MCP server. Keep the previous files until the full
// set, including the new launcher, has been published.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace pulp::cli::upgrade_install {

namespace fs = std::filesystem;

enum class WindowsMcpEnvAction {
    configure_fresh,
    update_managed,
    preserve_user_override,
};

inline WindowsMcpEnvAction decide_windows_mcp_env_action(
    std::wstring_view current_value, std::wstring_view managed_value) {
    if (current_value.empty()) {
        return WindowsMcpEnvAction::configure_fresh;
    }
    if (!managed_value.empty() && current_value == managed_value) {
        return WindowsMcpEnvAction::update_managed;
    }
    return WindowsMcpEnvAction::preserve_user_override;
}

// ── PATH ensure (pulp #<path-on-update>) ────────────────────────────────────
//
// The curl install.sh adds the install dir to the user's shell profile, but
// `pulp upgrade` and source/SDK-prefix installs historically did not. A user
// who first got `pulp` via `cmake --install --prefix ~/pulp-sdk` (so it lives
// at ~/pulp-sdk/bin/pulp) could `pulp upgrade` successfully yet still hit
// "command not found" in a fresh shell. This makes the update path self-heal
// PATH the same way install.sh does. Pure on its inputs (env passed in) so it
// is unit-testable without mutating the process environment. Honors the same
// PULP_NO_MODIFY_PATH opt-out as install.sh.

struct PathEnsureOutcome {
    enum class Status {
        already_on_path,    // dir already in $PATH — nothing to do
        already_in_profile, // dir absent from $PATH but the profile already exports it
        added,              // appended an export line to the profile
        skipped_opt_out,    // PULP_NO_MODIFY_PATH=1
        no_home,            // $HOME unavailable — cannot locate a profile
        profile_unwritable, // could not open the profile for append
        malformed_profile,  // managed marker block is missing, duplicated, or reversed
        empty_dir,          // install dir was empty
    };
    Status status = Status::already_on_path;
    fs::path profile;     // the profile considered/edited
    std::string line;     // the export line written (or that would be written)
};

inline std::string quote_sh_profile_value(const std::string& value) {
    std::string quoted{"'"};
    for (const char c : value) {
        if (c == '\'') quoted += "'\\''";
        else quoted += c;
    }
    quoted += '\'';
    return quoted;
}

inline std::string quote_fish_profile_value(const std::string& value) {
    std::string quoted{"'"};
    for (const char c : value) {
        if (c == '\\' || c == '\'') quoted += '\\';
        quoted += c;
    }
    quoted += '\'';
    return quoted;
}

inline bool has_active_mcp_assignment(const std::string& content) {
    std::istringstream lines(content);
    std::string line;
    constexpr std::string_view variable = "PULP_MCP_BINARY";
    while (std::getline(lines, line)) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#') continue;
        auto statement = line.substr(first);
        if (statement.rfind("export", 0) == 0 &&
            statement.size() > 6 &&
            (statement[6] == ' ' || statement[6] == '\t')) {
            const auto after_export = statement.find_first_not_of(" \t", 6);
            statement = after_export == std::string::npos
                ? std::string{}
                : statement.substr(after_export);
        }
        if (statement.rfind(variable, 0) == 0) {
            const auto equals = statement.find_first_not_of(
                " \t", variable.size());
            if (equals != std::string::npos && statement[equals] == '=') {
                return true;
            }
        }
        if (statement.rfind("set", 0) == 0 &&
            statement.size() > 3 &&
            (statement[3] == ' ' || statement[3] == '\t')) {
            std::istringstream tokens(statement);
            std::string token;
            tokens >> token;  // set
            bool erases_or_queries = false;
            while (tokens >> token) {
                if (token == "-e" || token == "--erase" ||
                    token == "-q" || token == "--query") {
                    erases_or_queries = true;
                } else if (token.size() > 1 && token[0] == '-' &&
                           token[1] != '-' &&
                           (token.find('e', 1) != std::string::npos ||
                            token.find('q', 1) != std::string::npos)) {
                    erases_or_queries = true;
                } else if (!token.empty() && token[0] != '-') {
                    if (token == variable && !erases_or_queries) return true;
                    break;
                }
            }
        }
    }
    return false;
}

inline bool has_active_path_assignment(const std::string& content,
                                       const std::string& dir) {
    std::istringstream lines(content);
    std::string line;
    while (std::getline(lines, line)) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#') continue;
        auto statement = line.substr(first);
        if (statement.rfind("export", 0) == 0 &&
            statement.size() > 6 &&
            (statement[6] == ' ' || statement[6] == '\t')) {
            const auto after_export = statement.find_first_not_of(" \t", 6);
            statement = after_export == std::string::npos
                ? std::string{}
                : statement.substr(after_export);
        }
        if (statement.rfind("PATH", 0) == 0) {
            const auto equals = statement.find_first_not_of(" \t", 4);
            if (equals != std::string::npos && statement[equals] == '=' &&
                statement.find(dir, equals + 1) != std::string::npos) {
                return true;
            }
        }
        if (statement.rfind("set", 0) == 0 &&
            statement.size() > 3 &&
            (statement[3] == ' ' || statement[3] == '\t')) {
            std::istringstream tokens(statement);
            std::string token;
            tokens >> token;  // set
            while (tokens >> token) {
                if (!token.empty() && token[0] == '-') continue;
                if (token == "PATH" &&
                    statement.find(dir) != std::string::npos) {
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

inline PathEnsureOutcome ensure_dir_on_path(const fs::path& install_dir,
                                            const std::string& path_env,
                                            const std::string& shell_name,
                                            const fs::path& home,
                                            bool opt_out) {
    PathEnsureOutcome out;
    if (opt_out) { out.status = PathEnsureOutcome::Status::skipped_opt_out; return out; }

    const std::string dir = install_dir.string();
    if (dir.empty()) { out.status = PathEnsureOutcome::Status::empty_dir; return out; }

    // Exact path-segment match against $PATH.
    const std::string padded = ":" + path_env + ":";
    if (padded.find(":" + dir + ":") != std::string::npos) {
        out.status = PathEnsureOutcome::Status::already_on_path;
        return out;
    }

    if (home.empty()) { out.status = PathEnsureOutcome::Status::no_home; return out; }

    // Pick the shell profile + export syntax the same way install.sh does.
    if (shell_name == "fish") {
        out.profile = home / ".config" / "fish" / "config.fish";
        out.line = "set -gx PATH " + quote_fish_profile_value(dir) + " $PATH";
    } else if (shell_name == "bash") {
        out.profile = fs::exists(home / ".bash_profile") ? home / ".bash_profile"
                                                          : home / ".bashrc";
        out.line = "export PATH=" + quote_sh_profile_value(dir) + ":$PATH";
    } else if (shell_name == "zsh") {
        out.profile = home / ".zshrc";
        out.line = "export PATH=" + quote_sh_profile_value(dir) + ":$PATH";
    } else {
        out.profile = home / ".profile";
        out.line = "export PATH=" + quote_sh_profile_value(dir) + ":$PATH";
    }

    // Idempotent: don't double-add if the profile already mentions the dir.
    {
        std::ifstream in(out.profile);
        if (in) {
            std::string content((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
            if (has_active_path_assignment(content, dir)) {
                out.status = PathEnsureOutcome::Status::already_in_profile;
                return out;
            }
        }
    }

    std::error_code ec;
    fs::create_directories(out.profile.parent_path(), ec);  // fish config dir may not exist
    std::ofstream app(out.profile, std::ios::app);
    if (!app) { out.status = PathEnsureOutcome::Status::profile_unwritable; return out; }
    app << "\n# Pulp CLI\n" << out.line << "\n";
    out.status = PathEnsureOutcome::Status::added;
    return out;
}

inline PathEnsureOutcome ensure_mcp_binary_env_in_profile(
    const fs::path& profile, const std::string& line) {
    PathEnsureOutcome out;
    out.profile = profile;
    out.line = line;
    constexpr std::string_view managed_start =
        "# >>> Pulp MCP (managed by installer) >>>";
    constexpr std::string_view managed_end =
        "# <<< Pulp MCP (managed by installer) <<<";
    {
        std::ifstream in(out.profile);
        if (in) {
            std::string content((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
            // Windows cannot replace a file that is still open.
            in.close();
            std::istringstream marker_lines(content);
            std::string marker_line;
            std::size_t line_number = 0;
            std::size_t start_count = 0;
            std::size_t end_count = 0;
            std::size_t start_line = 0;
            std::size_t end_line = 0;
            while (std::getline(marker_lines, marker_line)) {
                ++line_number;
                if (marker_line == managed_start) {
                    ++start_count;
                    start_line = line_number;
                } else if (marker_line == managed_end) {
                    ++end_count;
                    end_line = line_number;
                }
            }
            if (start_count != 0 || end_count != 0) {
                if (start_count != 1 || end_count != 1 ||
                    start_line >= end_line) {
                    // Never truncate a user profile around a partial/corrupt
                    // managed block. Preserve it for explicit manual repair.
                    out.status = PathEnsureOutcome::Status::malformed_profile;
                    return out;
                }
                std::istringstream lines(content);
                std::ostringstream updated;
                std::string line;
                bool in_managed = false;
                while (std::getline(lines, line)) {
                    if (line == managed_start) {
                        updated << managed_start << "\n"
                                << out.line << "\n";
                        in_managed = true;
                        continue;
                    }
                    if (in_managed && line == managed_end) {
                        updated << managed_end << "\n";
                        in_managed = false;
                        continue;
                    }
                    if (!in_managed) updated << line << "\n";
                }
                // Dotfile managers commonly make ~/.zshrc et al. symlinks.
                // Replace the resolved target atomically so an upgrade never
                // destroys the user's link itself.
                auto replacement_target = out.profile;
                std::error_code symlink_ec;
                if (fs::is_symlink(fs::symlink_status(out.profile, symlink_ec)) &&
                    !symlink_ec) {
                    auto resolved = fs::canonical(out.profile, symlink_ec);
                    if (symlink_ec) {
                        out.status = PathEnsureOutcome::Status::profile_unwritable;
                        return out;
                    }
                    replacement_target = std::move(resolved);
                }
                auto replacement = replacement_target;
                replacement += ".pulp-mcp.tmp";
                std::ofstream rewrite(replacement, std::ios::trunc);
                if (!rewrite) {
                    out.status = PathEnsureOutcome::Status::profile_unwritable;
                    return out;
                }
                rewrite << updated.str();
                rewrite.close();
                if (!rewrite) {
                    std::error_code cleanup_ec;
                    fs::remove(replacement, cleanup_ec);
                    out.status = PathEnsureOutcome::Status::profile_unwritable;
                    return out;
                }
                std::error_code permission_ec;
                const auto original_permissions =
                    fs::status(replacement_target, permission_ec).permissions();
                if (!permission_ec) {
                    fs::permissions(replacement, original_permissions,
                                    fs::perm_options::replace, permission_ec);
                }
                std::error_code replace_ec;
                fs::rename(replacement, replacement_target, replace_ec);
                if (replace_ec) {
                    std::error_code cleanup_ec;
                    fs::remove(replacement, cleanup_ec);
                    out.status = PathEnsureOutcome::Status::profile_unwritable;
                    return out;
                }
                out.status = PathEnsureOutcome::Status::added;
                return out;
            }
            if (has_active_mcp_assignment(content)) {
                out.status = PathEnsureOutcome::Status::already_in_profile;
                return out;
            }
        }
    }

    std::error_code ec;
    fs::create_directories(out.profile.parent_path(), ec);
    std::ofstream app(out.profile, std::ios::app);
    if (!app) { out.status = PathEnsureOutcome::Status::profile_unwritable; return out; }
    app << "\n" << managed_start << "\n"
        << out.line << "\n"
        << managed_end << "\n";
    out.status = PathEnsureOutcome::Status::added;
    return out;
}

inline PathEnsureOutcome ensure_mcp_binary_env(const fs::path& mcp_binary,
                                               const std::string& shell_name,
                                               const fs::path& home,
                                               bool opt_out) {
    PathEnsureOutcome out;
    if (opt_out) { out.status = PathEnsureOutcome::Status::skipped_opt_out; return out; }
    if (mcp_binary.empty()) {
        out.status = PathEnsureOutcome::Status::empty_dir;
        return out;
    }
    if (home.empty()) { out.status = PathEnsureOutcome::Status::no_home; return out; }

    const auto binary_value = shell_name == "fish"
        ? quote_fish_profile_value(mcp_binary.string())
        : quote_sh_profile_value(mcp_binary.string());
    const auto line = shell_name == "fish"
        ? "set -gx PULP_MCP_BINARY " + binary_value
        : shell_name == "bash"
            ? "if [ -z \"${PULP_MCP_BINARY+x}\" ]; then export "
              "PULP_MCP_BINARY=" + binary_value + "; fi"
            : "export PULP_MCP_BINARY=" + binary_value;

    std::vector<fs::path> profiles;
    if (shell_name == "fish") {
        profiles.push_back(home / ".config" / "fish" / "config.fish");
    } else if (shell_name == "bash") {
        // Interactive non-login Bash reads .bashrc; login Bash reads
        // .bash_profile when present and otherwise falls back to .profile.
        // Manage both without adding source-chain hooks that could
        // unexpectedly execute the user's whole .bashrc.
        profiles.push_back(home / ".bashrc");
        if (fs::exists(home / ".bash_profile")) {
            profiles.push_back(home / ".bash_profile");
        } else {
            profiles.push_back(home / ".profile");
        }
    } else if (shell_name == "zsh") {
        profiles.push_back(home / ".zshrc");
    } else {
        profiles.push_back(home / ".profile");
    }

    PathEnsureOutcome first_outcome;
    bool have_outcome = false;
    bool added = false;
    for (const auto& profile : profiles) {
        auto profile_outcome =
            ensure_mcp_binary_env_in_profile(profile, line);
        if (!have_outcome ||
            (profile_outcome.status == PathEnsureOutcome::Status::added &&
             !added)) {
            first_outcome = profile_outcome;
            have_outcome = true;
        }
        if (profile_outcome.status ==
            PathEnsureOutcome::Status::profile_unwritable) {
            return profile_outcome;
        }
        if (profile_outcome.status ==
            PathEnsureOutcome::Status::malformed_profile) {
            return profile_outcome;
        }
        added = added ||
            profile_outcome.status == PathEnsureOutcome::Status::added;
    }
    return first_outcome;
}

inline std::string primary_binary_name() {
#ifdef _WIN32
    return "pulp.exe";
#else
    return "pulp";
#endif
}

inline std::string cpp_binary_name() {
#ifdef _WIN32
    return "pulp-cpp.exe";
#else
    return "pulp-cpp";
#endif
}

inline std::string mcp_binary_name() {
#ifdef _WIN32
    return "pulp-mcp.exe";
#else
    return "pulp-mcp";
#endif
}

inline std::string import_design_binary_name() {
#ifdef _WIN32
    return "pulp-import-design.exe";
#else
    return "pulp-import-design";
#endif
}

inline std::string browser_capture_runtime_name() {
    return "browser_capture";
}

inline std::string browser_capture_runtime_install_name() {
    return "browser_capture-v1";
}

// Sized from the list, not by hand: a literal count and a literal list drift
// apart silently, and the failure lands at capture time as a module that
// cannot resolve rather than at install time as a short manifest.
inline constexpr std::string_view browser_capture_runtime_files[]{
    "browser_process.mjs",
    "capture.mjs",
    // The capture imports this to read the UA canvas colour Chromium paints.
    "document_canvas.mjs",
    // The capture imports this to carry the url() @font-face files a page loads.
    "font_faces.mjs",
    // The capture imports this to decide whether a form control kept the
    // platform theme or took the author's styling.
    "form_control_theme.mjs",
    "health.mjs",
    "interaction_executor.mjs",
    "interaction_plan.mjs",
    "interaction_plan_protocol.json",
    "lifecycle.mjs",
    "materialized_layout_bindings.mjs",
    "materialized_coordinate_space.mjs",
    "materialized_paint_bindings.mjs",
    "materialized_pseudo_bindings.mjs",
    "materialized_text_bindings.mjs",
    "network_dependencies.mjs",
    // The capture imports this for the per-node platform-font answer; an
    // upgraded install missing it fails module resolution at capture time,
    // not at install time, so the break surfaces as a broken import rather
    // than a broken upgrade.
    "platform_fonts.mjs",
    "renderers.mjs",
    "security.mjs",
    "semantics.mjs",
    "settle.mjs",
    "tokens.mjs",
    "vendor_payload.mjs",
};

inline bool has_any_exec_bit(const fs::path& path) {
#ifdef _WIN32
    (void)path;
    return false;
#else
    std::error_code ec;
    const auto perms = fs::status(path, ec).permissions();
    if (ec) return false;
    return (perms & (fs::perms::owner_exec | fs::perms::group_exec |
                     fs::perms::others_exec)) != fs::perms::none;
#endif
}

inline bool should_add_exec_permissions(const fs::path& source) {
    const auto name = source.filename().string();
    return name == primary_binary_name() || name == cpp_binary_name() ||
           name == import_design_binary_name() ||
           has_any_exec_bit(source);
}

inline void add_exec_permissions(const fs::path& path) {
#ifndef _WIN32
    fs::permissions(path,
                    fs::perms::owner_exec | fs::perms::group_exec |
                        fs::perms::others_exec,
                    fs::perm_options::add);
#else
    (void)path;
#endif
}

inline bool same_path(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    if (fs::equivalent(a, b, ec)) return true;
    return a.lexically_normal() == b.lexically_normal();
}

inline bool path_entry_exists(const fs::path& path) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(path, ec));
}

inline void remove_path_best_effort(const fs::path& path) {
    std::error_code ec;
    fs::remove_all(path, ec);
}

inline bool has_complete_capture_runtime(const fs::path& runtime) {
    for (const auto filename : browser_capture_runtime_files) {
        std::error_code ec;
        if (!fs::is_regular_file(runtime / filename, ec) || ec)
            return false;
    }
    return true;
}

enum class ImportDesignInstallPhase {
    runtime_available,
    helper_published,
};

namespace detail {

inline fs::path create_unique_import_design_transaction(
    const fs::path& install_dir) {
    static std::atomic<std::uint64_t> sequence{0};
    for (std::uint64_t attempt = 0; attempt < 64; ++attempt) {
        const auto tick = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const auto nonce = std::to_string(tick) + "-" +
            std::to_string(sequence.fetch_add(1));
        const auto candidate = install_dir /
            (".pulp-import-design-install-" + nonce);
        std::error_code ec;
        if (fs::create_directory(candidate, ec)) return candidate;
        if (ec && ec != std::errc::file_exists) {
            throw fs::filesystem_error(
                "could not create import-design transaction directory",
                candidate, ec);
        }
    }
    throw std::runtime_error(
        "could not allocate a unique import-design transaction directory");
}

template <typename PhaseObserver>
inline void install_import_design_protocol_runtime_impl(
    const fs::path& install_dir,
    const fs::path& import_source,
    const fs::path& runtime_source,
    PhaseObserver&& observe_phase) {
    const auto import_name = import_design_binary_name();
    const auto import_destination = install_dir / import_name;
    const auto runtime_destination =
        install_dir / browser_capture_runtime_install_name();
    const auto transaction =
        create_unique_import_design_transaction(install_dir);
    const auto import_staged = transaction / import_name;
    const auto runtime_staged =
        transaction / browser_capture_runtime_install_name();
    const auto runtime_previous = transaction / "previous-runtime";
    bool preserve_transaction_for_recovery = false;

    try {
        fs::copy_file(import_source, import_staged,
                      fs::copy_options::overwrite_existing);
        add_exec_permissions(import_staged);
        fs::copy(runtime_source, runtime_staged,
                 fs::copy_options::recursive |
                     fs::copy_options::overwrite_existing);
        if (!has_complete_capture_runtime(runtime_staged)) {
            throw std::runtime_error(
                "staged browser capture runtime is incomplete");
        }

        bool moved_previous_runtime = false;
        if (path_entry_exists(runtime_destination)) {
            try {
                fs::rename(runtime_destination, runtime_previous);
                moved_previous_runtime = true;
            } catch (...) {
                // A concurrent updater may have moved the directory after
                // our existence check. Other failures must remain visible.
                if (path_entry_exists(runtime_destination)) {
                    throw;
                }
            }
        }
        try {
            fs::rename(runtime_staged, runtime_destination);
        } catch (...) {
            // A concurrent updater may already have published another
            // complete implementation of the same protocol.
            if (!has_complete_capture_runtime(runtime_destination)) {
                if (moved_previous_runtime) {
                    std::error_code rollback_ec;
                    fs::rename(
                        runtime_previous, runtime_destination, rollback_ec);
                    preserve_transaction_for_recovery = bool(rollback_ec);
                }
                throw;
            }
        }

        observe_phase(ImportDesignInstallPhase::runtime_available);

#ifdef _WIN32
        const auto import_backup = transaction / (import_name + ".previous");
        const bool had_import = path_entry_exists(import_destination);
        if (had_import) fs::rename(import_destination, import_backup);
        try {
            fs::rename(import_staged, import_destination);
        } catch (...) {
            if (had_import) {
                std::error_code rollback_ec;
                fs::rename(import_backup, import_destination, rollback_ec);
                preserve_transaction_for_recovery =
                    preserve_transaction_for_recovery || bool(rollback_ec);
            }
            throw;
        }
#else
        fs::rename(import_staged, import_destination);
#endif
        observe_phase(ImportDesignInstallPhase::helper_published);
    } catch (...) {
        if (!preserve_transaction_for_recovery) {
            remove_path_best_effort(transaction);
        }
        throw;
    }

    remove_path_best_effort(transaction);
}

}  // namespace detail

inline void install_import_design_protocol_runtime(
    const fs::path& install_dir,
    const fs::path& import_source,
    const fs::path& runtime_source) {
    detail::install_import_design_protocol_runtime_impl(
        install_dir, import_source, runtime_source,
        [](ImportDesignInstallPhase) {});
}

// `install_sibling_payloads` publishes more than one path.  Keep the
// callback-only phase separate from the import-runtime phases above so tests
// can inject a failure after one payload has been published and prove that
// the complete sibling set is rolled back together.
enum class SiblingInstallPhase {
    payload_published,
    primary_published,
};

enum class PrimaryInstall { skip, replace_last };

inline bool is_import_design_managed_payload(const fs::path& filename) {
    return filename == import_design_binary_name() ||
           filename == browser_capture_runtime_name() ||
           filename == browser_capture_runtime_install_name();
}

template <typename PhaseObserver>
inline std::vector<fs::path>
install_sibling_payloads_impl(const fs::path& extracted_root, const fs::path& install_dir,
                              const fs::path& primary_binary, const fs::path& downloaded_archive,
                              PhaseObserver&& observe_phase,
                              PrimaryInstall primary = PrimaryInstall::skip) {
    // Stage every sibling below one transaction root.  The old implementation
    // published the import helper/runtime first and copied generic siblings
    // afterwards, so a later copy failure left a mixed release in place.
    const auto transaction = detail::create_unique_import_design_transaction(install_dir);
    const auto staged_root = transaction / "payloads";
    fs::create_directory(staged_root);

    struct PublishedPayload {
        fs::path destination;
        fs::path backup;
        bool had_backup = false;
    };
    std::vector<PublishedPayload> published;
    std::vector<fs::path> installed;
    bool rollback_failed = false;
    fs::path import_source;
    fs::path runtime_source;
    try {
        for (const auto& entry : fs::directory_iterator(extracted_root)) {
            const auto src = entry.path();
            if (src.filename() == import_design_binary_name()) {
                import_source = src;
            } else if (src.filename() == browser_capture_runtime_name()) {
                runtime_source = src;
            }
        }

        if (import_source.empty() != runtime_source.empty()) {
            throw std::runtime_error("release archive must contain both " +
                                     import_design_binary_name() + " and " +
                                     browser_capture_runtime_name());
        }
        if (!import_source.empty()) {
            if (!fs::is_regular_file(import_source) || !fs::is_directory(runtime_source) ||
                !has_complete_capture_runtime(runtime_source)) {
                throw std::runtime_error(
                    "release archive contains an invalid import-design runtime pair");
            }
            const auto contract =
                extracted_root / "jsx-runtime" / "materialized_binding_contract.mjs";
            if (!fs::is_regular_file(contract)) {
                throw std::runtime_error(
                    "release archive is missing the materialized binding contract");
            }

            // Use the existing runtime transaction inside the outer staging
            // root.  It validates and materializes the versioned runtime and
            // helper without touching the user's install directory.
            install_import_design_protocol_runtime(staged_root, import_source, runtime_source);
        }

        for (const auto& entry : fs::directory_iterator(extracted_root)) {
            const auto src = entry.path();
            if (same_path(src, primary_binary) || same_path(src, downloaded_archive)) {
                continue;
            }
            if (is_import_design_managed_payload(src.filename())) {
                continue;
            }

            const auto staged = staged_root / src.filename();
            remove_path_best_effort(staged);
            if (entry.is_directory()) {
                fs::copy(src, staged,
                         fs::copy_options::recursive | fs::copy_options::overwrite_existing);
                continue;
            }
            if (!entry.is_regular_file())
                continue;
            fs::copy_file(src, staged, fs::copy_options::overwrite_existing);
            if (should_add_exec_permissions(src)) {
                add_exec_permissions(staged);
            }
        }

        // An explicit legacy upgrade stages the primary on the destination
        // volume too. Only publish it after all siblings and keep its previous
        // copy in the same private transaction until the entire set commits.
        const auto staged_primary = transaction / primary_binary_name();
        if (primary == PrimaryInstall::replace_last) {
            fs::copy_file(primary_binary, staged_primary);
            add_exec_permissions(staged_primary);
            for (const auto& entry : fs::directory_iterator(staged_root)) {
                const auto path = install_dir / entry.path().filename();
                const auto status = fs::symlink_status(path);
                if (path.filename() == ".pulp-upgrade.lock" ||
                    path.filename() == primary_binary_name() ||
                    (fs::exists(status) && status.type() != entry.symlink_status().type()))
                    throw std::runtime_error("conflicting upgrade destination: " + path.string());
            }
        }
        const auto backup_root = transaction / "backups";
        fs::create_directory(backup_root);
        std::size_t backup_index = 0;
        const auto publish = [&](const fs::path& staged, SiblingInstallPhase phase) {
            const auto destination = install_dir / staged.filename();
            const auto backup =
                backup_root / (std::to_string(backup_index++) + "-" + staged.filename().string());
            const bool had_backup = path_entry_exists(destination);
            if (had_backup)
                fs::rename(destination, backup);
            try {
                fs::rename(staged, destination);
            } catch (...) {
                if (had_backup) {
                    std::error_code restore_ec;
                    fs::rename(backup, destination, restore_ec);
                    rollback_failed = bool(restore_ec);
                }
                throw;
            }
            published.push_back({destination, backup, had_backup});
            observe_phase(phase);
        };
        for (const auto& entry : fs::directory_iterator(staged_root))
            publish(entry.path(), SiblingInstallPhase::payload_published);
        if (primary == PrimaryInstall::replace_last)
            publish(staged_primary, SiblingInstallPhase::primary_published);

        for (const auto& payload : published) {
            installed.push_back(payload.destination);
        }
        remove_path_best_effort(transaction);
        return installed;
    } catch (...) {
        // Reverse publication order.  A failed observer is intentionally
        // treated exactly like an I/O failure so callers never observe a
        // partially upgraded sibling set.
        for (auto it = published.rbegin(); it != published.rend(); ++it) {
            remove_path_best_effort(it->destination);
            if (it->had_backup) {
                std::error_code restore_ec;
                fs::rename(it->backup, it->destination, restore_ec);
                rollback_failed = rollback_failed || bool(restore_ec);
            }
        }
        if (!rollback_failed)
            remove_path_best_effort(transaction);
        throw;
    }
}

inline std::vector<fs::path> install_sibling_payloads(const fs::path& extracted_root,
                                                      const fs::path& install_dir,
                                                      const fs::path& primary_binary,
                                                      const fs::path& downloaded_archive) {
    return install_sibling_payloads_impl(extracted_root, install_dir, primary_binary,
                                         downloaded_archive, [](SiblingInstallPhase) {});
}

inline bool installed_cpp_delegate(const std::vector<fs::path>& installed) {
    const auto cpp_name = cpp_binary_name();
    for (const auto& path : installed) {
        if (path.filename() == cpp_name) return true;
    }
    return false;
}

inline fs::path installed_mcp_server(const std::vector<fs::path>& installed) {
    const auto mcp_name = mcp_binary_name();
    for (const auto& path : installed) {
        if (path.filename() == mcp_name) return path;
    }
    return {};
}

}  // namespace pulp::cli::upgrade_install
