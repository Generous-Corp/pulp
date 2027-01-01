// SPDX-License-Identifier: MIT
#include "tool_registry.hpp"
#include "../tool_install_paths.hpp"
#include "json_parser.hpp"
#include "json_writer.hpp"
#include "powershell_download.hpp"
#include "tar_program.hpp"
#include <pulp/platform/child_process.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <vector>

#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace pulp::cli::tools {

static bool executable_audio_delegate(const fs::path& path) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec))
        return false;
#ifdef _WIN32
    return true;
#else
    return ::access(path.c_str(), X_OK) == 0;
#endif
}

// ── Colors ──

static std::string green(const std::string& s) { return "\033[32m" + s + "\033[0m"; }
static std::string red(const std::string& s) { return "\033[31m" + s + "\033[0m"; }
static std::string yellow(const std::string& s) { return "\033[33m" + s + "\033[0m"; }
static std::string dim(const std::string& s) { return "\033[2m" + s + "\033[0m"; }

static void print_ok(const std::string& msg) { std::cout << green("✓") << " " << msg << "\n"; }
static void print_fail(const std::string& msg) { std::cerr << red("✗") << " " << msg << "\n"; }

// ── File Helpers ──

static std::string read_file(const fs::path& path) {
    std::ifstream f(path);
    if (!f) return {};
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

static bool write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream f(path);
    if (!f) return false;
    f << content;
    return f.good();
}

// ── Pulp Home ──

// Install-tree root for managed tools/importers. Deliberately NOT the same
// contract as the SDK-side pulp_home() in cli_sdk.cpp:
//   - On Windows it roots under %LOCALAPPDATA%\Pulp (per-machine cache
//     location) rather than %USERPROFILE%\.pulp, matching where cached
//     binary artifacts belong.
//   - It silently falls back to a temp dir when HOME/LOCALAPPDATA are unset,
//     so tool discovery never hard-errors on a stripped environment; the
//     SDK path treats a missing HOME as an error instead. The two are kept
//     separate on purpose — do not converge them.
fs::path tools_install_home() {
    return pulp::tools::managed_home();
}

fs::path tools_dir() { return tools_install_home() / "tools"; }

// ── Platform Detection ──

std::string current_platform_key() {
#if defined(__APPLE__)
#if defined(__aarch64__)
    return "macOS-arm64";
#else
    return "macOS-x64";
#endif
#elif defined(_WIN32)
#if defined(_M_ARM64)
    return "Windows-arm64";
#else
    return "Windows-x64";
#endif
#elif defined(__linux__)
#if defined(__aarch64__)
    return "Linux-arm64";
#else
    return "Linux-x64";
#endif
#else
    return "unknown";
#endif
}

// ── Registry Loading ──

using pulp::cli::pkg::JsonParser;
using pulp::cli::pkg::JsonValue;

ToolRegistryLoadResult load_tool_registry(const fs::path& path) {
    ToolRegistryLoadResult result;
    auto content = read_file(path);
    if (content.empty()) {
        result.error = "Cannot read tool registry: " + path.string();
        return result;
    }

    JsonParser parser{content};
    auto root = parser.parse();
    if (root.type != JsonValue::Object) {
        result.error = "Tool registry is not a valid JSON object";
        return result;
    }

    if (auto v = root.get("schema_version"))
        result.registry.schema_version = v->as_int();

    if (auto tools = root.get("tools"); tools && tools->type == JsonValue::Object) {
        for (auto& [id, val] : tools->obj()) {
            ToolDescriptor tool;
            tool.id = id;
            if (auto v = val.get("display_name")) tool.display_name = v->as_string();
            if (auto v = val.get("category")) tool.category = v->as_string();
            if (auto v = val.get("description")) tool.description = v->as_string();
            if (auto v = val.get("license")) tool.license = v->as_string();
            if (auto v = val.get("install_method")) tool.install_method = v->as_string();
            if (auto v = val.get("pip_package")) tool.pip_package = v->as_string();
            if (auto v = val.get("source_dir")) tool.source_dir = v->as_string();
            if (auto v = val.get("module")) tool.module = v->as_string();
            if (auto v = val.get("npm_package_root")) tool.npm_package_root = v->as_string();
            if (auto v = val.get("npm_default_script")) tool.npm_default_script = v->as_string();
            if (auto v = val.get("pinned_version")) tool.pinned_version = v->as_string();
            if (auto v = val.get("requires_tools")) tool.requires_tools = v->as_string_array();
            if (auto v = val.get("managed_by_pulp")) tool.managed_by_pulp = v->as_bool();
            if (auto v = val.get("explicit_install_only")) tool.explicit_install_only = v->as_bool();
            if (auto v = val.get("bundleable")) tool.bundleable = v->as_bool();
            if (auto v = val.get("install_scope")) tool.install_scope = v->as_string();
            if (auto v = val.get("distribution_lane")) tool.distribution_lane = v->as_string();
            if (auto v = val.get("package_format")) tool.package_format = v->as_string();
            if (auto v = val.get("artifact_status")) tool.artifact_status = v->as_string();
            if (auto v = val.get("artifact_policy")) tool.artifact_policy = v->as_string();
            if (auto v = val.get("artifact_pack_command")) tool.artifact_pack_command = v->as_string();
            if (auto v = val.get("artifact_pack_npm_script")) tool.artifact_pack_npm_script = v->as_string();
            if (auto v = val.get("artifact_verify_command")) tool.artifact_verify_command = v->as_string();
            if (auto v = val.get("artifact_manifest_schema")) tool.artifact_manifest_schema = v->as_string();

            // Optional project-importer fields (DATA-only; present on
            // framework-importer add-on tools).
            if (auto v = val.get("frameworks")) tool.frameworks = v->as_string_array();
            if (auto v = val.get("spi_min")) tool.spi_min = v->as_int();
            if (auto v = val.get("spi_max")) tool.spi_max = v->as_int();
            if (auto v = val.get("sdk_min")) tool.sdk_min = v->as_string();
            if (auto v = val.get("sdk_max")) tool.sdk_max = v->as_string();
            if (auto v = val.get("capabilities")) tool.capabilities = v->as_string_array();
            if (auto v = val.get("health_check")) tool.health_check = v->as_string();
            if (auto v = val.get("skill_source")) tool.skill_source = v->as_string();
            if (auto v = val.get("skill_name")) tool.skill_name = v->as_string();

            // Checksummed per-platform importer artifacts (#19).
            if (auto ia = val.get("importer_artifacts");
                ia && ia->type == JsonValue::Object) {
                for (auto& [platform, src] : ia->obj()) {
                    ImporterArtifact a;
                    if (auto v = src.get("url_template")) a.url_template = v->as_string();
                    if (auto v = src.get("archive_format")) a.archive_format = v->as_string();
                    if (auto v = src.get("sha256")) a.sha256 = v->as_string();
                    tool.importer_artifacts[platform] = a;
                }
            }

            // IMPORTER_TERMS DATA (vendor-supplied; surfaced by the accept gate).
            if (auto v = val.get("terms_text")) tool.terms_text = v->as_string();
            if (auto v = val.get("terms_version")) tool.terms_version = v->as_string();
            if (auto v = val.get("vendor_id")) tool.vendor_id = v->as_string();

            if (auto bs = val.get("binary_sources"); bs && bs->type == JsonValue::Object) {
                for (auto& [platform, src] : bs->obj()) {
                    BinarySource s;
                    if (auto v = src.get("url_template")) s.url_template = v->as_string();
                    if (auto v = src.get("archive_format")) s.archive_format = v->as_string();
                    if (auto v = src.get("binary_name")) s.binary_name = v->as_string();
                    if (auto v = src.get("sha256"))
                        s.sha256 = v->as_string();
                    tool.binary_sources[platform] = s;
                }
            }

            result.registry.tools[id] = tool;
        }
    }

    return result;
}

// ── URL Template Expansion ──

static std::string expand_url(const std::string& tmpl, const std::string& version) {
    std::string url = tmpl;
    auto pos = url.find("${version}");
    if (pos != std::string::npos)
        url.replace(pos, 10, version);
    return url;
}

static bool tool_available_on_platform(const ToolDescriptor& tool, const std::string& platform) {
    return tool.binary_sources.count(platform) > 0
        || tool.install_method == "python_pip"
        || tool.install_method == "npm_package";
}

static void print_tool_info_json(const ToolDescriptor& tool,
                                 const ToolLocateResult& loc,
                                 const std::string& platform) {
    std::cout << "{"
              << "\"id\":\"" << json_escape(tool.id) << "\","
              << "\"display_name\":\"" << json_escape(tool.display_name) << "\","
              << "\"category\":\"" << json_escape(tool.category) << "\","
              << "\"description\":\"" << json_escape(tool.description) << "\","
              << "\"install_method\":\"" << json_escape(tool.install_method) << "\","
              << "\"install_scope\":\"" << json_escape(tool.install_scope) << "\","
              << "\"distribution_lane\":\"" << json_escape(tool.distribution_lane) << "\","
              << "\"package_format\":\"" << json_escape(tool.package_format) << "\","
              << "\"artifact_status\":\"" << json_escape(tool.artifact_status) << "\","
              << "\"artifact_policy\":\"" << json_escape(tool.artifact_policy) << "\","
              << "\"artifact_pack_command\":\"" << json_escape(tool.artifact_pack_command) << "\","
              << "\"artifact_pack_npm_script\":\"" << json_escape(tool.artifact_pack_npm_script) << "\","
              << "\"artifact_verify_command\":\"" << json_escape(tool.artifact_verify_command) << "\","
              << "\"artifact_manifest_schema\":\"" << json_escape(tool.artifact_manifest_schema) << "\","
              << "\"pinned_version\":\"" << json_escape(tool.pinned_version) << "\","
              << "\"bundleable\":" << (tool.bundleable ? "true" : "false") << ","
              << "\"managed_by_pulp\":" << (tool.managed_by_pulp ? "true" : "false") << ","
              << "\"platform\":\"" << json_escape(platform) << "\","
              << "\"available_on_platform\":"
              << (tool_available_on_platform(tool, platform) ? "true" : "false") << ","
              << "\"installed\":" << (loc.found ? "true" : "false") << ","
              << "\"location_source\":\"" << json_escape(loc.source) << "\","
              << "\"path\":\"" << json_escape(loc.path.string()) << "\""
              << "}\n";
}

static void print_tool_info_text(const ToolDescriptor& tool,
                                 const ToolLocateResult& loc,
                                 const std::string& platform) {
    std::cout << tool.display_name << " " << dim("(" + tool.id + ")") << "\n\n";
    if (!tool.description.empty())
        std::cout << tool.description << "\n\n";
    std::cout << "Install method: " << tool.install_method << "\n";
    if (!tool.install_scope.empty())
        std::cout << "Install scope: " << tool.install_scope << "\n";
    if (!tool.distribution_lane.empty())
        std::cout << "Distribution lane: " << tool.distribution_lane << "\n";
    if (!tool.package_format.empty())
        std::cout << "Package format: " << tool.package_format << "\n";
    if (!tool.artifact_status.empty())
        std::cout << "Artifact status: " << tool.artifact_status << "\n";
    if (!tool.artifact_policy.empty())
        std::cout << "Artifact policy: " << tool.artifact_policy << "\n";
    if (!tool.artifact_pack_command.empty())
        std::cout << "Artifact pack command: " << tool.artifact_pack_command << "\n";
    if (!tool.artifact_pack_npm_script.empty())
        std::cout << "Artifact pack npm script: " << tool.artifact_pack_npm_script << "\n";
    if (!tool.artifact_verify_command.empty())
        std::cout << "Artifact verify command: " << tool.artifact_verify_command << "\n";
    if (!tool.artifact_manifest_schema.empty())
        std::cout << "Artifact manifest schema: " << tool.artifact_manifest_schema << "\n";
    if (!tool.pinned_version.empty())
        std::cout << "Pinned version: " << tool.pinned_version << "\n";
    std::cout << "Platform: " << platform << "\n";
    std::cout << "Available: " << (tool_available_on_platform(tool, platform) ? "yes" : "no") << "\n";
    if (loc.found)
        std::cout << "Installed: yes (" << loc.source << ", " << loc.path.string() << ")\n";
    else
        std::cout << "Installed: no\n";
}

static fs::path repo_root_from_registry(const fs::path& registry_path) {
    auto packages = registry_path.parent_path();
    auto tools = packages.parent_path();
    return tools.parent_path();
}

static fs::path unique_temp_dir(const std::string& prefix) {
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return fs::temp_directory_path() / (prefix + "-" + std::to_string(stamp));
}

static fs::path absolute_from(const fs::path& base, const std::string& path) {
    fs::path p(path);
    if (p.is_absolute()) return p;
    return base / p;
}

static const JsonValue* object_field(const JsonValue& value, const std::string& key) {
    auto* field = value.get(key);
    return field && field->type == JsonValue::Object ? field : nullptr;
}

static std::string string_field(const JsonValue& value, const std::string& key) {
    auto* field = value.get(key);
    return field && field->type == JsonValue::String ? field->str_val : std::string{};
}

static fs::path npm_tool_dir(const ToolDescriptor& tool) {
    return tools_dir() / "npm-packages" / tool.id;
}

static bool copy_directory_tree(const fs::path& source, const fs::path& dest, std::string& error) {
    std::error_code ec;
    fs::remove_all(dest, ec);
    if (ec) {
        error = "failed to remove existing package root " + dest.string() + ": " + ec.message();
        return false;
    }
    fs::create_directories(dest.parent_path(), ec);
    if (ec) {
        error = "failed to create package parent " + dest.parent_path().string() + ": " + ec.message();
        return false;
    }
    fs::copy(source,
             dest,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing,
             ec);
    if (ec) {
        error = "failed to copy artifact package into managed install root: " + ec.message();
        return false;
    }
    return true;
}

static fs::path npm_tool_wrapper_path(const ToolDescriptor& tool) {
#ifdef _WIN32
    return npm_tool_dir(tool) / "run.bat";
#else
    return npm_tool_dir(tool) / "run.sh";
#endif
}

// ── Archive Extraction ──

// The first entry of an extracted tree that is not a plain file or directory:
// a symlink, a regular file with more than one hard link, or anything else (a
// FIFO, a device, a socket). A link can make a later read of a path inside the
// tree reach a file outside it, and a FIFO hangs that read, so an untrusted
// archive may carry none of them. Empty when there is none; "unreadable: ..."
// when the tree cannot be walked (refused too, so an unreadable entry cannot
// hide one).
std::string archive_link_entry(const fs::path& root) {
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::none, ec);
    if (ec)
        return "unreadable: " + ec.message();
    // A failed increment turns the iterator into end(), which would end the
    // loop as if the walk had finished, so the error is read right after it.
    while (it != fs::recursive_directory_iterator()) {
        const auto status = it->symlink_status(ec);
        if (ec)
            return "unreadable: " + ec.message();
        // lexically: fs::relative would follow the link being reported.
        const auto rel = it->path().lexically_relative(root).generic_string();
        if (fs::is_symlink(status))
            return rel + " is a symbolic link";
        if (fs::is_regular_file(status)) {
            const auto links = fs::hard_link_count(it->path(), ec);
            if (ec)
                return "unreadable: " + ec.message();
            if (links > 1)
                return rel + " is a hard link (" + std::to_string(links) + " names)";
        } else if (!fs::is_directory(status)) {
            return rel + " is not a regular file or directory";
        }
        it.increment(ec);
        if (ec)
            return "unreadable: " + ec.message();
    }
    return {};
}

namespace {

std::vector<std::string> output_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty())
            lines.push_back(line);
    }
    return lines;
}

// Why a member name could land outside the output directory, or empty.
std::string unsafe_member_name(const std::string& name) {
    if (!name.empty() && (name.front() == '/' || name.front() == '\\'))
        return name + " is an absolute path";
    if (name.size() > 1 && name[1] == ':')
        return name + " is an absolute path";
    std::string part;
    for (std::size_t i = 0; i <= name.size(); ++i) {
        if (i == name.size() || name[i] == '/' || name[i] == '\\') {
            if (part == "..")
                return name + " climbs out of the archive";
            part.clear();
        } else {
            part += name[i];
        }
    }
    return {};
}

std::string strip_dot_slash(std::string name) {
    while (name.size() >= 2 && name[0] == '.' && name[1] == '/')
        name.erase(0, 2);
    return name;
}

// What a long-listing type character says about a member, or empty for a
// regular file or directory. tar and zipinfo both print the mode string
// first, with `l` for a symlink and `h` (tar only) for a hard link.
std::string member_type_refusal(const std::string& name, char type) {
    if (type == '-' || type == 'd')
        return {};
    if (type == 'l')
        return name + " is a symbolic link";
    if (type == 'h')
        return name + " is a hard link";
    return name + " is not a regular file or directory";
}

// An archive path the extractor cannot read as an option.
std::string archive_argument(const fs::path& archive) {
    return archive.is_relative() ? (fs::path(".") / archive).string() : archive.string();
}

pulp::platform::ProcessResult list_members(const std::string& command,
                                           const std::vector<std::string>& args) {
    return pulp::platform::exec(command, args, 120000);
}

} // namespace

// Lists every member of <archive> and refuses, before anything is written, a
// link, a member that is neither a regular file nor a directory, and a name
// that is absolute or climbs out with `..`. Extracting such an archive could
// write through a link to a path outside the output directory before any walk
// of the result could object. Empty when every member is plain.
static std::string archive_member_refusal(const fs::path& archive, const std::string& format) {
    const auto cannot_list = [&] { return "cannot list the members of " + archive.string(); };
    std::vector<std::string> names;
    std::vector<char> types;
#ifndef _WIN32
    if (format == "zip") {
        // zipinfo: `-1` prints names only; the default long form prints the
        // mode string, version, host, size, type, method, date, time, name.
        const auto arg = archive_argument(archive);
        auto short_list = list_members("unzip", {"-Z1", arg});
        auto long_list = list_members("unzip", {"-Z", arg});
        if (short_list.exit_code != 0 || long_list.exit_code != 0)
            return cannot_list();
        names = output_lines(short_list.stdout_output);
        std::size_t matched = 0;
        for (const auto& line : output_lines(long_list.stdout_output)) {
            std::istringstream fields(line);
            std::string mode, version, host, size, kind, method, date, time;
            if (!(fields >> mode >> version >> host >> size >> kind >> method >> date >> time))
                continue;
            if (version.find('.') == std::string::npos ||
                !std::all_of(size.begin(), size.end(),
                             [](unsigned char c) { return std::isdigit(c) != 0; }))
                continue; // the header or totals line
            std::string name;
            std::getline(fields, name);
            if (!name.empty() && name.front() == ' ')
                name.erase(0, 1);
            if (matched >= names.size() || names[matched] != name)
                return cannot_list();
            // `?` is a Unix entry with no file-type bits, as Python's
            // zipfile writes by default; unzip makes it a regular file, and
            // the walk after extraction checks what it made.
            const char type = mode.empty() ? '!' : mode.front();
            types.push_back(type == '?' ? '-' : type);
            ++matched;
        }
        if (matched != names.size())
            return cannot_list();
    } else
#endif
    {
        // tar (bsdtar or GNU) escapes control characters in a name, so each
        // member is exactly one line in both listings.
        const std::string z = format == "tar.gz" ? "z" : format == "tar.xz" ? "J" : "";
        const auto arg = pulp::cli::process_path_argument(archive);
        auto short_list = list_members(tar_executable(), {"-t" + z + "f", arg});
        auto long_list = list_members(tar_executable(), {"-tv" + z + "f", arg});
        if (short_list.exit_code != 0 || long_list.exit_code != 0)
            return cannot_list();
        names = output_lines(short_list.stdout_output);
        for (const auto& line : output_lines(long_list.stdout_output))
            types.push_back(line.front());
        if (types.size() != names.size())
            return cannot_list();
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto name = strip_dot_slash(names[i]);
        if (auto why = unsafe_member_name(name); !why.empty())
            return why;
        if (auto why = member_type_refusal(name.empty() ? names[i] : name, types[i]); !why.empty())
            return why;
    }
    return {};
}

static bool run_extractor(const fs::path& archive, const fs::path& dest,
                          const std::string& format) {
#ifdef _WIN32
    // LCOV_EXCL_START
    // PR diff coverage is macOS-only; Windows archive extraction is covered by
    // the Windows x64 build/test gate and cannot be exercised in this lane.
    if (format == "zip" || format == "tar.gz" || format == "tar.xz") {
        auto r = pulp::platform::exec(tar_executable(),
                                      {"xf", pulp::cli::process_path_argument(archive), "-C",
                                       pulp::cli::process_path_argument(dest)},
                                      120000);
        return r.exit_code == 0;
    }
    return false;
    // LCOV_EXCL_STOP
#else
    // Arguments go to the extractor directly, never through a shell, so a
    // path holding a quote cannot change the command.
    if (format == "zip")
        return pulp::platform::exec(
                   "unzip", {"-o", "-q", archive_argument(archive), "-d", dest.string()}, 120000)
                   .exit_code == 0;
    if (format == "tar.gz")
        return pulp::platform::exec("tar", {"xzf", archive.string(), "-C", dest.string()}, 120000)
                   .exit_code == 0;
    if (format == "tar.xz")
        return pulp::platform::exec("tar", {"xJf", archive.string(), "-C", dest.string()}, 120000)
                   .exit_code == 0;
    return false;
#endif
}

namespace {

// Gives the owner write and search permission on every directory under
// <root>, so an archive's read-only directory can be removed.
void make_directories_owner_writable(const fs::path& root) {
    std::error_code ec;
    const auto owner = fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec;
    if (fs::is_directory(fs::symlink_status(root, ec)))
        fs::permissions(root, owner, fs::perm_options::add, ec);
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    while (!ec && it != fs::recursive_directory_iterator()) {
        std::error_code entry_ec;
        if (fs::is_directory(it->symlink_status(entry_ec)))
            fs::permissions(it->path(), owner, fs::perm_options::add, entry_ec);
        it.increment(ec);
    }
}

// A new, empty, owner-only directory in <parent>, created exclusively so no
// other process can have placed anything in it.
fs::path create_staging_in(const fs::path& parent, const std::string& stem, std::error_code& ec) {
#ifndef _WIN32
    std::string pattern = (parent / (stem + "XXXXXX")).string();
    if (::mkdtemp(pattern.data()) == nullptr) {
        ec = std::error_code(errno, std::generic_category());
        return {};
    }
    return pattern;
#else
    // LCOV_EXCL_START
    static std::atomic<unsigned> sequence{0};
    for (int attempt = 0; attempt < 100; ++attempt) {
        auto candidate =
            parent /
            (stem + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
             "-" + std::to_string(sequence.fetch_add(1)));
        if (fs::create_directory(candidate, ec))
            return candidate;
        if (ec)
            return {};
    }
    ec = std::make_error_code(std::errc::file_exists);
    return {};
    // LCOV_EXCL_STOP
#endif
}

// Removes the staging directory when the extraction ends, however it ends.
struct StagingGuard {
    fs::path path;
    ~StagingGuard() {
        if (path.empty())
            return;
        std::error_code ignored;
        make_directories_owner_writable(path);
        fs::remove_all(path, ignored);
    }
};

// Copies <from> to a new file <to> that must not exist. The staging directory
// is private, so the copy is the one file every later step reads.
bool snapshot_file(const fs::path& from, const fs::path& to, std::error_code& ec) {
#ifndef _WIN32
    const int in = ::open(from.c_str(), O_RDONLY);
    if (in < 0) {
        ec = std::error_code(errno, std::generic_category());
        return false;
    }
    const int out = ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (out < 0) {
        ec = std::error_code(errno, std::generic_category());
        ::close(in);
        return false;
    }
    std::vector<char> chunk(1 << 16);
    bool ok = true;
    for (;;) {
        const auto got = ::read(in, chunk.data(), chunk.size());
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            ec = std::error_code(errno, std::generic_category());
            ok = false;
            break;
        }
        if (got == 0)
            break;
        for (ssize_t done = 0; done < got;) {
            const auto wrote = ::write(out, chunk.data() + done, static_cast<size_t>(got - done));
            if (wrote < 0 && errno == EINTR)
                continue;
            if (wrote < 0) {
                ec = std::error_code(errno, std::generic_category());
                ok = false;
                break;
            }
            done += wrote;
        }
        if (!ok)
            break;
    }
    ::close(in);
    if (::close(out) != 0 && ok) {
        ec = std::error_code(errno, std::generic_category());
        ok = false;
    }
    return ok;
#else
    // LCOV_EXCL_START
    return fs::copy_file(from, to, fs::copy_options::none, ec);
    // LCOV_EXCL_STOP
#endif
}

#ifndef _WIN32
// An owned directory or file descriptor.
struct FdGuard {
    int fd = -1;
    explicit FdGuard(int f = -1) : fd(f) {}
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
    ~FdGuard() {
        if (fd >= 0)
            ::close(fd);
    }
};

std::string errno_text(int err) {
    return std::generic_category().message(err);
}

std::function<void(const fs::path&)>& merge_hook() {
    static std::function<void(const fs::path&)> hook;
    return hook;
}

// Moves `name` from one held directory to another only when the target does
// not exist, atomically. Where there is no atomic no-replace rename this
// fails closed (ENOTSUP): a check followed by a rename could replace an entry
// created in between.
int rename_beneath_exclusive(int from_dir, const char* from_name, int into_dir,
                             const char* to_name) {
#if defined(__APPLE__)
    return ::renameatx_np(from_dir, from_name, into_dir, to_name, RENAME_EXCL);
#elif defined(__linux__) && defined(SYS_renameat2)
    // 1 is RENAME_NOREPLACE; through syscall(2) so an older C library still
    // reaches it.
    const long rc = ::syscall(SYS_renameat2, from_dir, from_name, into_dir, to_name, 1u);
    if (rc != 0 && (errno == EINVAL || errno == ENOSYS))
        errno = ENOTSUP;
    return rc == 0 ? 0 : -1;
#else
    (void)from_dir;
    (void)from_name;
    (void)into_dir;
    (void)to_name;
    errno = ENOTSUP;
    return -1;
#endif
}

// Moves the entries of the held directory `from` into the held directory
// `into`, the way tar writes into an existing tree: a directory present on
// both sides is merged and keeps its mode, a file or link is replaced (the
// link itself, never what it names), and nothing in `into` that the archive
// does not name is touched. Every step is relative to a descriptor opened
// without following a link, so renaming or replacing anything under the
// destination while this runs cannot redirect a write outside the tree that
// was opened. `shown` names `into` in messages. Returns an error text.
std::string merge_beneath(int from, int into, const fs::path& shown) {
    if (merge_hook())
        merge_hook()(shown);
    std::vector<std::string> names;
    {
        const int listing = ::dup(from);
        DIR* dir = listing < 0 ? nullptr : ::fdopendir(listing);
        if (dir == nullptr) {
            if (listing >= 0)
                ::close(listing);
            return "cannot list the extracted tree: " + errno_text(errno);
        }
        errno = 0;
        while (const dirent* entry = ::readdir(dir)) {
            const std::string name = entry->d_name;
            if (name != "." && name != "..")
                names.push_back(name);
        }
        const int err = errno;
        ::closedir(dir);
        if (err != 0)
            return "cannot list the extracted tree: " + errno_text(err);
    }
    for (const auto& name : names) {
        const auto target = shown / name;
        struct stat source{};
        if (::fstatat(from, name.c_str(), &source, AT_SYMLINK_NOFOLLOW) != 0)
            return "cannot read " + name + ": " + errno_text(errno);
        struct stat existing{};
        const bool target_exists =
            ::fstatat(into, name.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0;
        if (!target_exists && errno != ENOENT)
            return "cannot inspect " + target.string() + ": " + errno_text(errno);
        const bool source_dir = S_ISDIR(source.st_mode);
        const bool target_dir = target_exists && S_ISDIR(existing.st_mode);
        if (source_dir && target_dir) {
            FdGuard child_from(
                ::openat(from, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            FdGuard child_into(
                ::openat(into, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (child_from.fd < 0 || child_into.fd < 0)
                return "cannot open " + target.string() +
                       " without following a link: " + errno_text(errno);
            if (auto why = merge_beneath(child_from.fd, child_into.fd, target); !why.empty())
                return why;
            continue;
        }
        if (target_dir)
            return target.string() + " is a directory and the archive has a file of that name";
        if (target_exists && ::unlinkat(into, name.c_str(), 0) != 0 && errno != ENOENT)
            return "cannot replace " + target.string() + ": " + errno_text(errno);
        // Moving a directory to another parent needs write permission on it;
        // its own mode is put back afterwards through a descriptor that
        // follows the directory, not its name.
        FdGuard moved_dir;
        if (source_dir) {
            moved_dir.fd =
                ::openat(from, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (moved_dir.fd < 0 || ::fchmod(moved_dir.fd, source.st_mode | S_IWUSR) != 0)
                return "cannot prepare " + name + " for the move: " + errno_text(errno);
        }
        if (rename_beneath_exclusive(from, name.c_str(), into, name.c_str()) != 0)
            return "cannot move " + name + " into " + shown.string() + ": " + errno_text(errno);
        if (source_dir && ::fchmod(moved_dir.fd, source.st_mode & 07777) != 0)
            return "cannot restore the mode of " + target.string() + ": " + errno_text(errno);
    }
    return {};
}
#endif

// Merges the extracted tree into the existing directory <into>; see
// merge_beneath. Windows merges by path, best-effort against a concurrent
// writer (the PARKED/windows follow-up).
std::string merge_into(const fs::path& from, const fs::path& into) {
#ifndef _WIN32
    FdGuard from_fd(::open(from.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (from_fd.fd < 0)
        return "cannot open " + from.string() + ": " + errno_text(errno);
    FdGuard into_fd(::open(into.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (into_fd.fd < 0)
        return "cannot open " + into.string() + " without following a link: " + errno_text(errno);
    return merge_beneath(from_fd.fd, into_fd.fd, into);
#else
    // LCOV_EXCL_START

    std::error_code ec;
    std::vector<fs::path> entries;
    for (fs::directory_iterator it(from, ec); !ec && it != fs::directory_iterator();
         it.increment(ec))
        entries.push_back(it->path());
    if (ec)
        return "cannot list " + from.string() + ": " + ec.message();
    for (const auto& entry : entries) {
        const auto target = into / entry.filename();
        const auto source_status = fs::symlink_status(entry, ec);
        if (ec)
            return "cannot read " + entry.string() + ": " + ec.message();
        const auto target_status = fs::symlink_status(target, ec);
        const bool target_exists = !ec && fs::exists(target_status);
        ec.clear();
        const bool source_dir = fs::is_directory(source_status);
        const bool target_dir = target_exists && fs::is_directory(target_status);
        if (source_dir && target_dir) {
            if (auto why = merge_into(entry, target); !why.empty())
                return why;
            continue;
        }
        if (target_dir)
            return target.string() + " is a directory and the archive has a file of that name";
        if (target_exists) {
            fs::remove(target, ec); // a file or a link: the link itself, never what it names
            if (ec)
                return "cannot replace " + target.string() + ": " + ec.message();
        }
        // Moving a directory to another parent needs write permission on it;
        // its own mode is put back after the move.
        std::optional<fs::perms> mode;
        if (source_dir) {
            mode = source_status.permissions();
            fs::permissions(entry, fs::perms::owner_write, fs::perm_options::add, ec);
            ec.clear();
        }
        fs::rename(entry, target, ec);
        if (ec)
            return "cannot move " + entry.filename().string() + " into " + into.string() + ": " +
                   ec.message();
        if (mode) {
            fs::permissions(target, *mode, fs::perm_options::replace, ec);
            if (ec)
                return "cannot restore the mode of " + target.string() + ": " + ec.message();
        }
    }
    return {};
    // LCOV_EXCL_STOP
#endif
}

} // namespace

void set_extract_merge_hook_for_testing(std::function<void(const fs::path&)> hook) {
#ifndef _WIN32
    merge_hook() = std::move(hook);
#else
    (void)hook;
#endif
}

namespace {
std::function<void()>& read_beneath_hook() {
    static std::function<void()> hook;
    return hook;
}
} // namespace

void set_read_beneath_hook_for_testing(std::function<void()> hook) {
    read_beneath_hook() = std::move(hook);
}

bool read_regular_file_beneath(const fs::path& root, const fs::path& rel, std::string& out,
                               std::string& error) {
    auto refuse = [&](const std::string& why) {
        error = rel.generic_string() + " " + why;
        return false;
    };
    std::vector<std::string> parts;
    for (const auto& part : rel) {
        const auto text = part.string();
        if (text.empty() || text == ".")
            continue;
        if (text == ".." || part.has_root_name() || part.has_root_directory())
            return refuse("is not a relative path inside the package");
        parts.push_back(text);
    }
    if (parts.empty())
        return refuse("names no file");
#ifndef _WIN32
    FdGuard dir(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (dir.fd < 0)
        return refuse("cannot be read: the package root cannot be opened: " + errno_text(errno));
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        FdGuard next(
            ::openat(dir.fd, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (next.fd < 0)
            return refuse("is not inside the package without a link: " + errno_text(errno));
        std::swap(dir.fd, next.fd);
    }
    // O_NONBLOCK: a FIFO under the name must not block the open.
    FdGuard file(
        ::openat(dir.fd, parts.back().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (file.fd < 0)
        return refuse(errno == ELOOP ? "is a symbolic link"
                                     : "cannot be opened: " + errno_text(errno));
    struct stat st{};
    if (::fstat(file.fd, &st) != 0)
        return refuse("cannot be read: " + errno_text(errno));
    if (!S_ISREG(st.st_mode))
        return refuse("is not a regular file");
    if (st.st_nlink != 1)
        return refuse("is a hard link");
    if (read_beneath_hook())
        read_beneath_hook()();
    std::string bytes;
    char buffer[1 << 14];
    for (;;) {
        const auto got = ::read(file.fd, buffer, sizeof buffer);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
            return refuse("cannot be read: " + errno_text(errno));
        if (got == 0)
            break;
        bytes.append(buffer, static_cast<std::size_t>(got));
    }
    out = std::move(bytes);
    return true;
#else
    // LCOV_EXCL_START
    // Windows checks by path, best-effort against a concurrent writer (the
    // PARKED/windows follow-up).
    const auto path = root / rel;
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec || !fs::is_regular_file(status))
        return refuse("is not a regular file");
    if (fs::hard_link_count(path, ec) != 1 || ec)
        return refuse("is a hard link");
    if (read_beneath_hook())
        read_beneath_hook()();
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return refuse("cannot be opened");
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
    // LCOV_EXCL_STOP
#endif
}

bool extract_archive(const fs::path& archive, const fs::path& dest_in, const std::string& format,
                     std::string* error, const std::string& expected_sha256) {
    auto fail = [&](std::string why) {
        if (error)
            *error = std::move(why);
        return false;
    };
    if (format != "zip" && format != "tar.gz" && format != "tar.xz")
        return fail("unsupported archive format '" + format + "'");
    fs::path dest = dest_in;
    if (!dest.has_filename())
        dest = dest.parent_path();
    if (dest.empty())
        return fail("no destination given");
    // The destination is a real directory or absent: a link to a directory
    // would send the move below into whatever it names.
    std::error_code ec;
    const auto dest_status = fs::symlink_status(dest, ec);
    const bool dest_absent = ec == std::errc::no_such_file_or_directory || !fs::exists(dest_status);
    if (ec && !dest_absent)
        return fail("cannot inspect " + dest.string() + ": " + ec.message());
    if (!dest_absent && !fs::is_directory(dest_status))
        return fail("refusing to extract into " + dest.string() +
                    ": it is not a real directory (a link or a file)");
    // A bare relative name has an empty parent; the staging directory goes
    // beside the destination, so that parent is the current directory.
    fs::path parent = dest.parent_path();
    if (parent.empty())
        parent = ".";
    ec.clear();
    fs::create_directories(parent, ec);
    if (ec)
        return fail("cannot create " + parent.string() + ": " + ec.message());
    // Everything below happens in a private staging directory that is removed
    // however this returns: a snapshot of the archive (so the checksum, the
    // member list and the extraction read the same bytes), and the extracted
    // tree, which reaches <dest> only after it passes.
    StagingGuard guard;
    const auto staging =
        create_staging_in(parent, "." + dest.filename().string() + ".extract-", ec);
    if (ec || staging.empty())
        return fail("cannot create a staging directory beside " + dest.string() + ": " +
                    ec.message());
    guard.path = staging;
    const auto snapshot = staging / "archive";
    if (!snapshot_file(archive, snapshot, ec))
        return fail("cannot read " + archive.string() + ": " + ec.message());
    if (!expected_sha256.empty()) {
        auto lower = [](std::string text) {
            for (auto& c : text)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return text;
        };
        if (lower(sha256_file_hex(snapshot)) != lower(expected_sha256))
            return fail(archive.filename().string() +
                        " changed after its checksum was verified; nothing was extracted");
    }
    // First layer: read the member list and refuse before anything is written.
    if (const auto why = archive_member_refusal(snapshot, format); !why.empty())
        return fail("refusing " + archive.filename().string() + ": " + why +
                    "; a downloaded archive may contain only regular files and directories");
    // Second layer: extract and walk the result, so an extractor that
    // disagrees with its own listing still cannot hand over a link.
    const auto tree = staging / "tree";
    fs::create_directory(tree, ec);
    if (ec)
        return fail("cannot create " + tree.string() + ": " + ec.message());
    if (!run_extractor(snapshot, tree, format))
        return fail("the " + format + " extractor failed on " + archive.string());
    if (const auto link = archive_link_entry(tree); !link.empty())
        return fail("refusing " + archive.filename().string() + ": " + link +
                    "; a downloaded archive may contain only regular files and directories");
    // An absent <dest> takes the tree whole, by one rename in the same
    // parent. An existing one is written into the way tar would: its own
    // mode and every file the archive does not name stay as they are.
    if (dest_absent) {
#ifndef _WIN32
        // Exclusive: a destination created since it was found absent is
        // never replaced.
        FdGuard staging_fd(
            ::open(staging.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        FdGuard parent_fd(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        const auto leaf = dest.filename().string();
        if (staging_fd.fd < 0 || parent_fd.fd < 0 ||
            rename_beneath_exclusive(staging_fd.fd, "tree", parent_fd.fd, leaf.c_str()) != 0)
            return fail("cannot move the extracted tree to " + dest.string() + ": " +
                        errno_text(errno));
#else
        fs::rename(tree, dest, ec);
        if (ec)
            return fail("cannot move the extracted tree to " + dest.string() + ": " + ec.message());
#endif
        return true;
    }
    if (auto why = merge_into(tree, dest); !why.empty())
        return fail("cannot move the extracted tree into " + dest.string() + ": " + why);
    return true;
}

static bool verify_video_proof_artifact_manifest(const ToolDescriptor& tool,
                                                 const fs::path& registry_path,
                                                 const fs::path& manifest_path,
                                                 std::string& error) {
    if (tool.artifact_verify_command.empty()) {
        error = "tool '" + tool.id + "' does not expose an artifact verifier";
        return false;
    }
    auto script = repo_root_from_registry(registry_path) /
                  "tools" / "local-ci" / "pack_video_proof_tool.py";
    if (!fs::exists(script)) {
        error = "artifact verifier script not found at " + script.string();
        return false;
    }
    auto verify = pulp::platform::exec(
        "python3", {script.string(), "--verify", manifest_path.string(), "--json"}, 300000);
    if (verify.exit_code != 0) {
        error = "artifact verification failed: " + verify.stderr_output + verify.stdout_output;
        return false;
    }
    return true;
}

static bool resolve_verified_artifact_package_root(const ToolDescriptor& tool,
                                                   const fs::path& registry_path,
                                                   const fs::path& manifest_path,
                                                   fs::path& package_root,
                                                   fs::path& artifact_path,
                                                   std::string& error) {
    auto resolved_manifest = fs::absolute(manifest_path);
    if (!fs::exists(resolved_manifest)) {
        error = "artifact manifest not found: " + resolved_manifest.string();
        return false;
    }
    if (!verify_video_proof_artifact_manifest(tool, registry_path, resolved_manifest, error))
        return false;

    JsonParser parser{read_file(resolved_manifest)};
    auto root = parser.parse();
    if (root.type != JsonValue::Object) {
        error = "artifact manifest is not a JSON object: " + resolved_manifest.string();
        return false;
    }
    if (string_field(root, "schema") != "pulp.video-proof-tool-package.v1") {
        error = "unsupported artifact manifest schema: " + string_field(root, "schema");
        return false;
    }
    if (string_field(root, "tool_id") != tool.id) {
        error = "artifact manifest tool_id does not match " + tool.id;
        return false;
    }
    if (string_field(root, "distribution_lane") != "tool_addon" ||
        string_field(root, "package_format") != "not_pulp_add") {
        error = "artifact manifest is not a tool add-on package";
        return false;
    }
    auto* artifact = object_field(root, "artifact");
    if (!artifact) {
        error = "artifact manifest is missing artifact object";
        return false;
    }
    artifact_path = absolute_from(resolved_manifest.parent_path(), string_field(*artifact, "path"));
    if (!fs::exists(artifact_path)) {
        error = "artifact zip not found: " + artifact_path.string();
        return false;
    }

    auto staging = unique_temp_dir("pulp-video-proof-tool-artifact");
    std::error_code ec;
    fs::remove_all(staging, ec);
    std::string extract_error;
    if (!extract_archive(artifact_path, staging, "zip", &extract_error)) {
        error = "failed to extract artifact zip: " + extract_error;
        return false;
    }
    package_root = staging / "tools" / "local-ci";
    if (!fs::exists(package_root / "package.json")) {
        error = "artifact zip did not contain tools/local-ci/package.json";
        return false;
    }
    return true;
}

// ── Tool Location ──

ToolLocateResult locate_tool(const ToolDescriptor& tool) {
    ToolLocateResult result;

    // Check pulp-managed location first
    auto managed_dir = tools_dir() / tool.id;
    if (fs::exists(managed_dir)) {
        // Find the binary in the managed directory tree
        auto platform = current_platform_key();
        auto it = tool.binary_sources.find(platform);
        std::string binary_name = tool.id;
        if (it != tool.binary_sources.end())
            binary_name = it->second.binary_name;

        // Search recursively for the binary
        for (auto& entry : fs::recursive_directory_iterator(managed_dir)) {
            if (entry.path().filename() == binary_name) {
                if (tool.id == "audio-quality-lab" && !executable_audio_delegate(entry.path()))
                    continue;
                result.found = true;
                result.path = entry.path();
                result.source = "pulp-managed";
                return result;
            }
        }
    }

    // Check for python_pip tools
    if (tool.install_method == "python_pip") {
        auto wrapper = pulp::tools::python_wrapper(tool.id);
        if (fs::exists(wrapper) &&
            (tool.id != "audio-quality-lab" || executable_audio_delegate(wrapper))) {
            result.found = true;
            result.path = wrapper;
            result.source = "pulp-managed";
            return result;
        }
    }

    // Check for repo-local npm package tools
    if (tool.install_method == "npm_package") {
        auto wrapper = npm_tool_wrapper_path(tool);
        if (fs::exists(wrapper)) {
            result.found = true;
            result.path = wrapper;
            result.source = "pulp-managed";
            return result;
        }
    }

    // Fall back to system PATH
    auto sys_path = pulp::platform::find_on_path(tool.id);
    if (sys_path) {
        result.found = true;
        result.path = *sys_path;
        result.source = "system-path";
        return result;
    }

    result.source = "not-found";
    return result;
}

// ── Binary Tool Install ──

std::string tool_version_env_var(const std::string& tool_id) {
    std::string name = "PULP_TOOL_";
    for (char c : tool_id) {
        const auto u = static_cast<unsigned char>(c);
        name += std::isalnum(u) ? static_cast<char>(std::toupper(u)) : '_';
    }
    return name + "_VERSION";
}

ActiveToolVersion resolve_active_tool_version(const ToolDescriptor& tool) {
    if (const char* env = std::getenv(tool_version_env_var(tool.id).c_str()); env && *env)
        return {env, "env override"};
    // Best effort, like the Rust resolver: a missing or malformed override
    // file never wedges an install, it just falls through to the pin.
    auto content = read_file(tools_install_home() / "tool-overrides.json");
    if (!content.empty()) {
        JsonParser parser{content};
        auto root = parser.parse();
        if (root.type == JsonValue::Object) {
            if (auto overrides = root.get("overrides");
                overrides && overrides->type == JsonValue::Object) {
                if (auto v = overrides->get(tool.id);
                    v && v->type == JsonValue::String && !v->as_string().empty())
                    return {v->as_string(), "user override"};
            }
        }
    }
    if (!tool.pinned_version.empty())
        return {tool.pinned_version, "registry pin"};
    return {{}, "unset"};
}

// A version names a directory and a download URL, so it may only carry the
// characters real release versions use.
static bool safe_version_string(const std::string& v) {
    if (v.empty() || v == "." || v.find("..") != std::string::npos)
        return false;
    return std::all_of(v.begin(), v.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '.' || c == '-' || c == '_' || c == '+';
    });
}

static std::string lowercase(std::string s) {
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

ToolInstallResult install_binary_tool(const ToolDescriptor& tool, bool force) {
    ToolInstallResult result;

    const auto active = resolve_active_tool_version(tool);
    const std::string& version = active.version;
    if (!safe_version_string(version)) {
        result.error = tool.display_name + ": version '" + version + "' (" + active.source +
                       ") is not a valid release version; use letters, digits, '.', '-', "
                       "'_' or '+'. Fix: `pulp tool update " +
                       tool.id +
                       "` returns to the "
                       "registry pin.";
        return result;
    }

    if (!force) {
        auto existing = locate_tool(tool);
        if (existing.found && existing.source == "pulp-managed") {
            // Check if installed version matches the active version
            auto manifest = existing.path.parent_path() / "manifest.json";
            bool version_ok = true;
            if (fs::exists(manifest)) {
                // Compare the recorded version field exactly: the manifest
                // also holds a sha256 and a path, so a substring search would
                // let a short version such as "7" match unrelated text.
                JsonParser parser{read_file(manifest)};
                auto root = parser.parse();
                const JsonValue* recorded =
                    root.type == JsonValue::Object ? root.get("version") : nullptr;
                version_ok = recorded && recorded->type == JsonValue::String &&
                             recorded->as_string() == version;
            }
            if (version_ok) {
                result.ok = true;
                result.binary_path = existing.path;
                result.installed_version = version;
                return result;
            }
            // Version mismatch — reinstall
        }
    }

    auto platform = current_platform_key();
    auto it = tool.binary_sources.find(platform);
    if (it == tool.binary_sources.end()) {
        result.error = tool.display_name + " is not available for " + platform;
        return result;
    }

    auto& source = it->second;

    // Bare, un-archived binaries (a source with no `archive_format`, e.g.
    // Perfetto's `trace_processor_shell`) are installed by the SHA-256-verified
    // fetcher behind `pulp tool install <id>` / `pulp trace fetch`, which the
    // Rust front-end routes to directly. This generic path does not match that
    // fetcher's platform-nested cache layout, and `extract_archive` below would
    // fail trying to untar a raw binary. Defer
    // rather than install a divergent, unverified copy — so an `--all` sweep
    // that reaches here (e.g. via `pulp-cpp` directly) skips it cleanly instead
    // of erroring.
    if (source.archive_format.empty()) {
        std::cout << "  " << tool.display_name
                  << " is installed by the verified fetcher; run `pulp tool install "
                  << tool.id << "`. Skipping generic download.\n";
        result.ok = true;
        result.installed_version = tool.pinned_version;
        return result;
    }

    // The registry digest covers exactly the pinned version. Any other version
    // is a user override: it installs, honestly marked unverified-version.
    const bool pinned = version == tool.pinned_version;
    if (pinned && source.sha256.empty()) {
        result.error = tool.display_name + " " + version + " for " + platform +
                       " has no recorded sha256 in the tool registry, so Pulp cannot "
                       "verify its download and refuses to install it. Fix: add the "
                       "release asset's sha256 to tools/packages/tool-registry.json, or "
                       "choose a version yourself with `pulp tool install " +
                       tool.id + " --version <v>` (installed as unverified-version).";
        return result;
    }

    // A source whose URL has no ${version} serves one fixed build: the pin.
    // Fetching it for another version would install the pinned bytes under the
    // requested version's name, so the override cannot be honored here.
    if (!pinned && source.url_template.find("${version}") == std::string::npos) {
        // Name the fix for where the override actually lives: `pulp tool
        // update` clears only tool-overrides.json, never the env var.
        const std::string drop =
            active.source == "env override"
                ? "unset " + tool_version_env_var(tool.id)
                : "run `pulp tool update " + tool.id + "` to drop the saved override";
        result.error =
            tool.id + " " + version + " (" + active.source + ") cannot be installed on " +
            platform + ": this platform's source serves one fixed build, " + tool.id + " " +
            tool.pinned_version + ", and has no per-version download, so installing it as " +
            version + " would mislabel it. Fix: " + drop + " to use " + tool.pinned_version +
            ", or install " + tool.id + " " + version +
            " yourself and put it on PATH (Pulp uses a PATH copy only when no "
            "managed copy is installed; `pulp tool uninstall " +
            tool.id + "` removes it).";
        return result;
    }

    auto url = expand_url(source.url_template, version);
    auto download_dir = tools_dir() / ".downloads";
    fs::create_directories(download_dir);

    // Determine download filename
    std::string ext = source.archive_format == "zip" ? ".zip" :
                      source.archive_format == "tar.gz" ? ".tar.gz" : ".tar.xz";
    auto archive_path = download_dir / (tool.id + "-" + version + ext);

    // Download
    std::cout << "  Downloading " << tool.display_name << " " << version << "...\n";
#ifdef _WIN32
    auto dl = pulp::platform::exec(
        "powershell", pulp::cli::powershell_download_arguments(url, archive_path), 300000);
#else
    auto dl = pulp::platform::exec("curl", {"-sSfL", "-o", archive_path.string(), url}, 300000);
#endif

    if (dl.exit_code != 0) {
        result.error = "Download failed: " + url;
        return result;
    }

    // Verify before anything is extracted or installed.
    const std::string observed = lowercase(sha256_file_hex(archive_path));
    if (observed.empty()) {
        std::error_code ec;
        fs::remove(archive_path, ec);
        result.error = "Cannot read the downloaded " + tool.display_name +
                       " archive to compute its sha256: " + archive_path.string();
        return result;
    }
    if (pinned) {
        const std::string expected = lowercase(source.sha256);
        if (observed != expected) {
            std::error_code ec;
            fs::remove(archive_path, ec);
            result.error = "SHA-256 mismatch for " + tool.id + " " + version + " (" + platform +
                           "): expected " + expected + ", found " + observed + " from " + url +
                           ". The download was deleted and nothing was installed. Fix: retry "
                           "(a truncated download or an intercepting proxy causes this); if it "
                           "persists the upstream asset changed, so report it, or install a "
                           "version you choose with `pulp tool install " +
                           tool.id + " --version <v>` (installed as unverified-version).";
            return result;
        }
        result.verification = "sha256-verified";
    } else {
        result.verification = "unverified-version";
        std::cout << "  " << yellow("note:") << " " << tool.id << " " << version << " ("
                  << active.source << ") has no sha256 Pulp reviewed; installing it as "
                  << "unverified-version and recording the observed sha256 " << observed << ".\n";
    }
    result.sha256 = observed;

    // Extract
    auto extract_dir = download_dir / (tool.id + "-extract");
    fs::remove_all(extract_dir);
    std::string extract_error;
    if (!extract_archive(archive_path, extract_dir, source.archive_format, &extract_error,
                         observed)) {
        result.error = "Failed to extract " + archive_path.string() + ": " + extract_error;
        return result;
    }

    // Find the binary in extracted contents
    fs::path binary_path;
    for (auto& entry : fs::recursive_directory_iterator(extract_dir)) {
        if (entry.path().filename() == source.binary_name) {
            binary_path = entry.path();
            break;
        }
    }

    if (binary_path.empty()) {
        result.error = "Binary '" + source.binary_name + "' not found in archive";
        return result;
    }

    // Install to managed directory
    auto install_dir = tools_dir() / tool.id / version;
    fs::create_directories(install_dir);
    auto dest_path = install_dir / source.binary_name;
    fs::copy_file(binary_path, dest_path, fs::copy_options::overwrite_existing);

#ifndef _WIN32
    // Make executable
    fs::permissions(dest_path, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add);
    // Remove quarantine on macOS
    pulp::platform::exec("xattr", {"-d", "com.apple.quarantine", dest_path.string()}, 5000);
#endif

    // Write manifest
    std::ostringstream manifest;
    manifest << "{\n"
             << "  \"tool_id\": \"" << json_escape(tool.id) << "\",\n"
             << "  \"version\": \"" << json_escape(version) << "\",\n"
             << "  \"version_source\": \"" << json_escape(active.source) << "\",\n"
             << "  \"platform\": \"" << json_escape(platform) << "\",\n"
             << "  \"binary_path\": \"" << json_escape(dest_path.string()) << "\",\n"
             << "  \"verification\": \"" << result.verification << "\",\n"
             << "  \"sha256\": \"" << observed << "\"\n"
             << "}\n";
    write_file(install_dir / "manifest.json", manifest.str());

    // Cleanup
    fs::remove_all(extract_dir);
    fs::remove(archive_path);

    result.ok = true;
    result.binary_path = dest_path;
    result.installed_version = version;
    return result;
}

// ── Python Tool Install ──

std::string python_pip_install_spec(const ToolDescriptor& tool,
                                    const fs::path& repo_root) {
    // An IN-TREE tool sets `source_dir` (a repo-relative package directory with
    // a pyproject.toml); we pip-install that directory so the tool's own code +
    // its declared deps land in the venv. A classic PyPI tool installs
    // `<pip_package>==<version>` instead.
    if (!tool.source_dir.empty()) {
        return (repo_root / tool.source_dir).string();
    }
    return tool.pip_package + "==" + tool.pinned_version;
}

std::string python_run_module(const ToolDescriptor& tool) {
    // The run wrapper invokes `python -m <module>`. `module` lets an in-tree
    // package expose a CLI submodule (e.g. quality_lab.cli) that differs from
    // its distribution name; it defaults to pip_package for classic PyPI tools.
    return tool.module.empty() ? tool.pip_package : tool.module;
}

ToolInstallResult install_python_tool(const ToolDescriptor& tool,
                                       const ToolRegistry& registry,
                                       const fs::path& registry_path,
                                       bool force) {
    ToolInstallResult result;

    // An in-tree tool installs from `<repo_root>/<source_dir>`. Resolve the repo
    // root from the registry that defined this tool (not a fresh cwd walk), and
    // fail fast — before touching uv or creating a venv — with a clear message
    // if the source tree isn't present (e.g. a user who installed only the
    // `pulp` binary with no Pulp checkout).
    const fs::path repo_root = repo_root_from_registry(registry_path);
    if (!tool.source_dir.empty()) {
        const fs::path src = repo_root / tool.source_dir;
        if (!fs::exists(src / "pyproject.toml")) {
            result.error = tool.display_name + " installs from its in-tree source ("
                + tool.source_dir + "), which was not found at " + src.string()
                + ". This tool requires a Pulp source checkout.";
            return result;
        }
    }

    // Ensure UV is installed first
    auto uv_it = registry.tools.find("uv");
    if (uv_it == registry.tools.end()) {
        result.error = "UV not found in tool registry";
        return result;
    }

    auto uv_loc = locate_tool(uv_it->second);
    if (!uv_loc.found) {
        std::cout << "  Installing UV (required for Python tools)...\n";
        auto uv_result = install_binary_tool(uv_it->second);
        if (!uv_result.ok) {
            result.error = "Failed to install UV: " + uv_result.error;
            return result;
        }
        uv_loc.path = uv_result.binary_path;
    }

    auto venv_dir = tools_dir() / "python-envs" / tool.id;
    auto venv_path = venv_dir / ".venv";
    const auto rollback_path = venv_dir / ".venv.rollback";
    const auto install_complete_path = venv_path / ".pulp-install-complete";
#ifdef _WIN32
    const auto wrapper_path = venv_dir / "run.bat";
    const auto wrapper_rollback_path = venv_dir / "run.bat.rollback";
#else
    const auto wrapper_path = venv_dir / "run.sh";
    const auto wrapper_rollback_path = venv_dir / "run.sh.rollback";
#endif

    // Recover conservatively if a previous replacement was interrupted. A
    // completed replacement carries its marker; otherwise the saved
    // environment remains the last known usable copy.
    if (fs::exists(rollback_path)) {
        std::error_code recovery_error;
        if (fs::exists(install_complete_path)) {
            fs::remove_all(rollback_path, recovery_error);
            if (!recovery_error)
                fs::remove(wrapper_rollback_path, recovery_error);
        } else {
            fs::remove_all(venv_path, recovery_error);
            if (!recovery_error)
                fs::rename(rollback_path, venv_path, recovery_error);
            if (!recovery_error && fs::exists(wrapper_rollback_path)) {
                fs::remove(wrapper_path, recovery_error);
                if (!recovery_error)
                    fs::rename(wrapper_rollback_path, wrapper_path,
                               recovery_error);
            }
        }
        if (recovery_error) {
            result.error = "Failed to recover interrupted Python environment at "
                + venv_path.string() + ": " + recovery_error.message();
            return result;
        }
    }
    if (!fs::exists(rollback_path) &&
        fs::exists(install_complete_path) &&
        fs::exists(wrapper_rollback_path)) {
        std::error_code cleanup_error;
        fs::remove(wrapper_rollback_path, cleanup_error);
        if (cleanup_error) {
            result.error = "Failed to finish Python wrapper recovery at "
                + wrapper_path.string() + ": " + cleanup_error.message();
            return result;
        }
    }

    if (!force && fs::exists(venv_path)) {
        result.binary_path = wrapper_path;
        const auto manifest_path = venv_dir / "manifest.json";
        const std::string version_field =
            "\"version\": \"" + tool.pinned_version + "\"";
        const std::string compact_version_field =
            "\"version\":\"" + tool.pinned_version + "\"";
        const std::string manifest_content = fs::exists(manifest_path)
            ? read_file(manifest_path) : std::string{};
        const std::string completion_content = fs::exists(install_complete_path)
            ? read_file(install_complete_path) : std::string{};
        const bool environment_ok =
            completion_content == "version=" + tool.pinned_version + "\n";
        const bool version_ok = fs::exists(manifest_path) &&
            (manifest_content.find(version_field) != std::string::npos ||
             manifest_content.find(compact_version_field) != std::string::npos);
        if (fs::exists(result.binary_path) && version_ok && environment_ok) {
            result.ok = true;
            result.installed_version = tool.pinned_version;
            return result;
        }
        // A venv without the current manifest is stale. Reinstall it instead
        // of reporting the registry pin as if it described the installed code.
    }

    // `uv venv` may reuse an existing environment, and a normal `uv pip
    // install` is allowed to leave already-installed package bytes in place.
    // Save the managed environment before replacing it so stale bytes cannot
    // survive, while a transient installer failure can still roll back.
    bool has_rollback = false;
    if (fs::exists(venv_path)) {
        std::error_code save_error;
        fs::rename(venv_path, rollback_path, save_error);
        if (save_error) {
            result.error = "Failed to preserve Python environment before replacement at "
                + venv_path.string() + ": " + save_error.message();
            return result;
        }
        has_rollback = true;
    }
    bool has_wrapper_rollback = false;
    if (fs::exists(wrapper_path)) {
        std::error_code save_error;
        fs::rename(wrapper_path, wrapper_rollback_path, save_error);
        if (save_error) {
            std::error_code restore_error;
            if (has_rollback)
                fs::rename(rollback_path, venv_path, restore_error);
            result.error = "Failed to preserve Python wrapper before replacement at "
                + wrapper_path.string() + ": " + save_error.message();
            return result;
        }
        has_wrapper_rollback = true;
    }

    const auto restore_previous_environment = [&]() -> std::string {
        std::error_code restore_error;
        fs::remove_all(venv_path, restore_error);
        if (restore_error)
            return restore_error.message();
        if (has_rollback) {
            fs::rename(rollback_path, venv_path, restore_error);
            if (restore_error)
                return restore_error.message();
        }
        fs::remove(wrapper_path, restore_error);
        if (restore_error)
            return restore_error.message();
        if (has_wrapper_rollback) {
            fs::rename(wrapper_rollback_path, wrapper_path, restore_error);
            if (restore_error)
                return restore_error.message();
        }
        return {};
    };

    // Create venv
    fs::create_directories(venv_dir);
    std::cout << "  Creating Python environment for " << tool.display_name << "...\n";
    auto venv_result = pulp::platform::exec(
        uv_loc.path.string(), {"venv", venv_path.string(), "--python", "3.12"}, 120000);

    if (venv_result.exit_code != 0) {
        const auto restore_error = restore_previous_environment();
        result.error = "Failed to create venv: " + venv_result.stderr_output;
        if (!restore_error.empty())
            result.error += "; rollback also failed: " + restore_error;
        return result;
    }

    const std::string pip_spec = python_pip_install_spec(tool, repo_root);
    std::cout << "  Installing " << pip_spec << "...\n";

#ifdef _WIN32
    auto python_path = (venv_path / "Scripts" / "python.exe").string();
#else
    auto python_path = (venv_path / "bin" / "python").string();
#endif

    auto pip_result = pulp::platform::exec(
        uv_loc.path.string(),
        {"pip", "install", "--python", python_path, pip_spec}, 300000);

    if (pip_result.exit_code != 0) {
        const auto restore_error = restore_previous_environment();
        result.error = "Failed to install " + pip_spec + ": " + pip_result.stderr_output;
        if (!restore_error.empty())
            result.error += "; rollback also failed: " + restore_error;
        return result;
    }

    const std::string run_module = python_run_module(tool);

    // Create wrapper script
#ifdef _WIN32
    std::string wrapper = "@echo off\n\"" + python_path + "\" -m "
                        + run_module + " %*\n";
#else
    std::string wrapper = "#!/bin/sh\nexec '" + python_path + "' -m "
                        + run_module + " \"$@\"\n";
#endif

    write_file(wrapper_path, wrapper);
#ifndef _WIN32
    fs::permissions(wrapper_path, fs::perms::owner_exec | fs::perms::group_exec,
                    fs::perm_options::add);
#endif

    // Write manifest
    std::ostringstream manifest;
    manifest << "{\n"
             << "  \"tool_id\": \"" << tool.id << "\",\n"
             << "  \"version\": \"" << tool.pinned_version << "\",\n"
             << "  \"method\": \"python_pip\",\n"
             << "  \"source\": \"" << (tool.source_dir.empty()
                                          ? json_escape(tool.pip_package)
                                          : json_escape(tool.source_dir)) << "\",\n"
             << "  \"module\": \"" << json_escape(run_module) << "\",\n"
             << "  \"venv_path\": \"" << venv_path.string() << "\"\n"
             << "}\n";
    // The in-environment marker binds the installed bytes to the registry pin.
    // Until it exists, the next invocation restores rollback_path. The outer
    // manifest is written last: it is the public certificate and must never
    // describe an environment whose replacement transaction is incomplete.
    write_file(install_complete_path, "version=" + tool.pinned_version + "\n");
    if (has_rollback) {
        std::error_code remove_error;
        fs::remove_all(rollback_path, remove_error);
        if (remove_error) {
            result.error = "Installed new Python environment but could not remove rollback at "
                + rollback_path.string() + ": " + remove_error.message();
            return result;
        }
    }
    if (has_wrapper_rollback) {
        std::error_code remove_error;
        fs::remove(wrapper_rollback_path, remove_error);
        if (remove_error) {
            result.error = "Installed new Python wrapper but could not remove rollback at "
                + wrapper_rollback_path.string() + ": " + remove_error.message();
            return result;
        }
    }
    write_file(venv_dir / "manifest.json", manifest.str());

    result.ok = true;
    result.binary_path = wrapper_path;
    result.installed_version = tool.pinned_version;
    return result;
}

// ── Repo-Local npm Tool Install ──

static ToolInstallResult install_npm_tool_from_package_root(const ToolDescriptor& tool,
                                                            fs::path package_root,
                                                            bool force,
                                                            const fs::path& artifact_manifest,
                                                            const fs::path& artifact_path) {
    ToolInstallResult result;

    auto wrapper_path = npm_tool_wrapper_path(tool);
    if (!force && fs::exists(wrapper_path)) {
        result.ok = true;
        result.binary_path = wrapper_path;
        result.installed_version = tool.pinned_version;
        return result;
    }

    auto npm = pulp::platform::find_on_path("npm");
    if (!npm) {
        result.error = "npm not found on PATH";
        return result;
    }

    auto install_dir = npm_tool_dir(tool);
    if (!artifact_manifest.empty()) {
        std::string copy_error;
        auto managed_package_root = install_dir / "package";
        if (!copy_directory_tree(package_root, managed_package_root, copy_error)) {
            result.error = copy_error;
            return result;
        }
        package_root = managed_package_root;
    }

    std::error_code ec;
    package_root = fs::weakly_canonical(package_root, ec);
    if (ec) package_root = fs::absolute(package_root);

    if (!fs::exists(package_root / "package.json")) {
        result.error = "package.json not found at " + package_root.string();
        return result;
    }

    std::cout << "  Installing npm dependencies for " << tool.display_name << "...\n";
    auto install = pulp::platform::exec(
        npm->string(), {"--prefix", package_root.string(), "install"}, 300000);
    if (install.exit_code != 0) {
        result.error = "npm install failed: " + install.stderr_output;
        return result;
    }

    fs::create_directories(install_dir);
#ifdef _WIN32
    std::string wrapper = "@echo off\r\n"
        "set PULP_VIDEO_PROOF_PACKAGE_ROOT=" + package_root.string() + "\r\n"
        "if \"%1\"==\"\" (\r\n"
        "  npm --prefix \"" + package_root.string() + "\" run "
            + (tool.npm_default_script.empty() ? "smoke-video-proof" : tool.npm_default_script)
            + "\r\n"
        ") else (\r\n"
        "  npm --prefix \"" + package_root.string() + "\" run %*\r\n"
        ")\r\n";
#else
    std::string wrapper = "#!/bin/sh\n"
        "set -e\n"
        "PACKAGE_ROOT='" + package_root.string() + "'\n"
        "export PULP_VIDEO_PROOF_PACKAGE_ROOT=\"$PACKAGE_ROOT\"\n"
        "if [ \"$#\" -eq 0 ]; then\n"
        "  exec npm --prefix \"$PACKAGE_ROOT\" run "
            + (tool.npm_default_script.empty() ? "smoke-video-proof" : tool.npm_default_script)
            + "\n"
        "fi\n"
        "exec npm --prefix \"$PACKAGE_ROOT\" run \"$@\"\n";
#endif
    if (!write_file(wrapper_path, wrapper)) {
        result.error = "failed to write wrapper: " + wrapper_path.string();
        return result;
    }
#ifndef _WIN32
    fs::permissions(wrapper_path, fs::perms::owner_exec | fs::perms::group_exec,
                    fs::perm_options::add);
#endif

    std::ostringstream manifest;
    manifest << "{\n"
             << "  \"tool_id\": \"" << tool.id << "\",\n"
             << "  \"version\": \"" << tool.pinned_version << "\",\n"
             << "  \"method\": \"" << (artifact_manifest.empty() ? "npm_package" : "npm_package_artifact") << "\",\n"
             << "  \"package_root\": \"" << package_root.string() << "\",\n"
             << "  \"wrapper_path\": \"" << wrapper_path.string() << "\"";
    if (!artifact_manifest.empty())
        manifest << ",\n  \"artifact_manifest\": \"" << json_escape(fs::absolute(artifact_manifest).string()) << "\"";
    if (!artifact_path.empty())
        manifest << ",\n  \"artifact_path\": \"" << json_escape(fs::absolute(artifact_path).string()) << "\"";
    if (!tool.artifact_pack_command.empty())
        manifest << ",\n  \"artifact_pack_command\": \"" << json_escape(tool.artifact_pack_command) << "\"";
    if (!tool.artifact_pack_npm_script.empty())
        manifest << ",\n  \"artifact_pack_npm_script\": \"" << json_escape(tool.artifact_pack_npm_script) << "\"";
    if (!tool.artifact_verify_command.empty())
        manifest << ",\n  \"artifact_verify_command\": \"" << json_escape(tool.artifact_verify_command) << "\"";
    if (!tool.artifact_manifest_schema.empty())
        manifest << ",\n  \"artifact_manifest_schema\": \"" << json_escape(tool.artifact_manifest_schema) << "\"";
    manifest << "\n"
             << "}\n";
    write_file(install_dir / "manifest.json", manifest.str());

    result.ok = true;
    result.binary_path = wrapper_path;
    result.installed_version = tool.pinned_version;
    return result;
}

ToolInstallResult install_npm_tool(const ToolDescriptor& tool,
                                   const fs::path& registry_path,
                                   bool force,
                                   const fs::path& artifact_manifest) {
    if (!artifact_manifest.empty()) {
        fs::path package_root;
        fs::path artifact_path;
        std::string error;
        if (!resolve_verified_artifact_package_root(
                tool, registry_path, artifact_manifest, package_root, artifact_path, error)) {
            ToolInstallResult result;
            result.error = error;
            return result;
        }
        return install_npm_tool_from_package_root(
            tool, package_root, force, artifact_manifest, artifact_path);
    }

    if (tool.npm_package_root.empty()) {
        ToolInstallResult result;
        result.error = "npm_package_root is required for npm_package tools";
        return result;
    }

    auto package_root = fs::path(tool.npm_package_root);
    if (package_root.is_relative())
        package_root = repo_root_from_registry(registry_path) / package_root;
    return install_npm_tool_from_package_root(tool, package_root, force, {}, {});
}

// ── Uninstall ──

bool uninstall_tool(const std::string& tool_id) {
    auto dir = tools_dir() / tool_id;
    if (fs::exists(dir)) {
        fs::remove_all(dir);
        return true;
    }
    auto venv_dir = tools_dir() / "python-envs" / tool_id;
    if (fs::exists(venv_dir)) {
        fs::remove_all(venv_dir);
        return true;
    }
    auto npm_dir = tools_dir() / "npm-packages" / tool_id;
    if (fs::exists(npm_dir)) {
        fs::remove_all(npm_dir);
        return true;
    }
    return false;
}

// ── CLI Command: pulp tool ──

fs::path find_tool_registry_path() {
    auto cwd = fs::current_path();
    while (true) {
        auto p = cwd / "tools" / "packages" / "tool-registry.json";
        if (fs::exists(p)) return p;
        if (cwd.has_parent_path() && cwd.parent_path() != cwd)
            cwd = cwd.parent_path();
        else break;
    }
    return {};
}

std::optional<int> try_add_importer_alias(const std::string& id,
                                          const std::string& from_override,
                                          bool force) {
    auto reg_path = find_tool_registry_path();
    if (reg_path.empty()) return std::nullopt;
    auto [reg, err] = load_tool_registry(reg_path);
    if (!err.empty()) return std::nullopt;
    auto it = reg.tools.find(id);
    if (it == reg.tools.end() || it->second.category != "importer")
        return std::nullopt;
    return handle_importer_install(reg, id, from_override, force);
}

int cmd_tool(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cout << "Usage: pulp tool <command> [options]\n\n"
                  << "Commands:\n"
                  << "  list                    Show available and installed tools\n"
                  << "  info <tool> [--json]    Show install/package metadata for one tool\n"
                  << "  install <tool>          Download and install a tool\n"
                  << "  install <tool> --artifact-manifest <path>\n"
                  << "                          Install an npm tool from a verified local artifact\n"
                  << "  install <importer>      Install a framework importer (checksummed,\n"
                  << "                          SDK/SPI-window-checked; --from <path> for local)\n"
                  << "  install --all           Install all tools for current platform\n"
                  << "  uninstall <tool>        Remove a pulp-managed tool or importer\n"
                  << "  path <tool>             Print path to a tool's binary\n"
                  << "  run <tool> [args]       Run a tool with arguments\n"
                  << "  doctor                  Check tool health\n";
        return 0;
    }

    auto reg_path = find_tool_registry_path();
    if (reg_path.empty()) {
        print_fail("Tool registry not found at tools/packages/tool-registry.json");
        return 1;
    }

    auto [reg, err] = load_tool_registry(reg_path);
    if (!err.empty()) {
        print_fail(err);
        return 1;
    }

    auto subcmd = args[0];

    if (subcmd == "list") {
        auto platform = current_platform_key();
        std::cout << "Available tools " << dim("(" + platform + ")") << ":\n\n";
        for (auto& [id, tool] : reg.tools) {
            auto loc = locate_tool(tool);
            std::string status;
            if (loc.found && loc.source == "pulp-managed")
                status = green("installed");
            else if (loc.found)
                status = yellow("system (" + loc.path.string() + ")");
            else if (tool_available_on_platform(tool, platform))
                status = dim("available");
            else
                status = red("not available for " + platform);

            std::cout << "  " << id;
            int pad = std::max(1, 20 - static_cast<int>(id.size()));
            std::cout << std::string(pad, ' ') << status;
            std::cout << "  " << dim(tool.description) << "\n";
        }
        return 0;
    }

    if (subcmd == "info") {
        if (args.size() < 2) {
            print_fail("Usage: pulp tool info <tool-id> [--json]");
            return 1;
        }
        std::string tool_id;
        bool json = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") {
                json = true;
            } else if (tool_id.empty()) {
                tool_id = args[i];
            } else {
                print_fail("Usage: pulp tool info <tool-id> [--json]");
                return 1;
            }
        }
        if (tool_id.empty()) {
            print_fail("Usage: pulp tool info <tool-id> [--json]");
            return 1;
        }
        auto it = reg.tools.find(tool_id);
        if (it == reg.tools.end()) {
            print_fail("Tool '" + tool_id + "' not found");
            return 1;
        }
        auto platform = current_platform_key();
        auto loc = locate_tool(it->second);
        if (json)
            print_tool_info_json(it->second, loc, platform);
        else
            print_tool_info_text(it->second, loc, platform);
        return 0;
    }

    if (subcmd == "install") {
        if (args.size() < 2) {
            print_fail("Usage: pulp tool install <tool-id> [--force] [--artifact-manifest <path>]");
            return 1;
        }

        bool force = false;
        bool all = false;
        std::string tool_id;
        std::string from_override;
        fs::path artifact_manifest;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--force") force = true;
            else if (args[i] == "--all") all = true;
            else if (args[i] == "--from") {
                if (i + 1 >= args.size()) {
                    print_fail("--from requires a path or file:// URL");
                    return 1;
                }
                from_override = args[++i];
            }
            else if (args[i] == "--artifact-manifest") {
                if (i + 1 >= args.size()) {
                    print_fail("--artifact-manifest requires a manifest path");
                    return 1;
                }
                artifact_manifest = args[++i];
            }
            else tool_id = args[i];
        }
        if (all && !artifact_manifest.empty()) {
            print_fail("--artifact-manifest is only valid with one npm_package tool");
            return 1;
        }

        // Importer add-ons (#19) install via the checksummed, version-window
        // path. handle_importer_install returns nullopt for non-importers so we
        // fall through to the generic binary/python install below.
        if (!all && !tool_id.empty()) {
            if (auto rc = handle_importer_install(reg, tool_id, from_override, force))
                return *rc;
        }
        if (!from_override.empty()) {
            print_fail("--from is only valid for importer add-ons");
            return 1;
        }

        auto install_one = [&](const std::string& id) -> int {
            auto it = reg.tools.find(id);
            if (it == reg.tools.end()) {
                print_fail("Tool '" + id + "' not found in registry");
                return 1;
            }

            auto& tool = it->second;
            if (!artifact_manifest.empty() && tool.install_method != "npm_package") {
                print_fail("--artifact-manifest is only valid with npm_package tools");
                return 1;
            }

            // Install dependencies first
            for (auto& dep : tool.requires_tools) {
                auto dep_it = reg.tools.find(dep);
                if (dep_it == reg.tools.end()) continue;
                auto dep_loc = locate_tool(dep_it->second);
                if (!dep_loc.found) {
                    std::cout << "  Installing dependency: " << dep << "\n";
                    ToolInstallResult dep_result;
                    if (dep_it->second.install_method == "binary_download")
                        dep_result = install_binary_tool(dep_it->second);
                    else if (dep_it->second.install_method == "python_pip")
                        dep_result = install_python_tool(dep_it->second, reg, reg_path);
                    if (!dep_result.ok) {
                        print_fail("Failed to install dependency " + dep + ": " + dep_result.error);
                        return 1;
                    }
                }
            }

            ToolInstallResult result;
            if (tool.install_method == "binary_download")
                result = install_binary_tool(tool, force);
            else if (tool.install_method == "python_pip")
                result = install_python_tool(tool, reg, reg_path, force);
            else if (tool.install_method == "npm_package")
                result = install_npm_tool(tool, reg_path, force, artifact_manifest);
            else {
                print_fail("Unknown install method: " + tool.install_method);
                return 1;
            }

            if (result.ok) {
                print_ok("Installed " + tool.display_name + " " + result.installed_version);
                std::cout << "  " << dim(result.binary_path.string()) << "\n";
                return 0;
            } else {
                print_fail(result.error);
                return 1;
            }
        };

        if (all) {
            int rc = 0;
            for (auto& [id, tool] : reg.tools) {
                if (!tool.explicit_install_only) rc |= install_one(id);
            }
            return rc;
        }
        return install_one(tool_id);
    }

    if (subcmd == "uninstall") {
        if (args.size() < 2) {
            print_fail("Usage: pulp tool uninstall <tool-id>");
            return 1;
        }
        // Importer add-ons remove their skill + install record + tree.
        if (auto rc = handle_importer_uninstall(reg, args[1]))
            return *rc;
        if (uninstall_tool(args[1])) {
            print_ok("Uninstalled " + args[1]);
            return 0;
        }
        print_fail(args[1] + " is not installed (pulp-managed)");
        return 1;
    }

    if (subcmd == "path") {
        if (args.size() < 2) {
            print_fail("Usage: pulp tool path <tool-id>");
            return 1;
        }
        auto it = reg.tools.find(args[1]);
        if (it == reg.tools.end()) {
            print_fail("Tool '" + args[1] + "' not found");
            return 1;
        }
        auto loc = locate_tool(it->second);
        if (loc.found) {
            std::cout << loc.path.string() << "\n";
            return 0;
        }
        print_fail(args[1] + " not installed");
        return 1;
    }

    if (subcmd == "run") {
        if (args.size() < 2) {
            print_fail("Usage: pulp tool run <tool-id> [args...]");
            return 1;
        }
        auto it = reg.tools.find(args[1]);
        if (it == reg.tools.end()) {
            print_fail("Tool '" + args[1] + "' not found");
            return 1;
        }
        auto loc = locate_tool(it->second);
        if (!loc.found) {
            print_fail(args[1] + " not installed. Run: pulp tool install " + args[1]);
            return 1;
        }

        // Build command with remaining args
        std::vector<std::string> tool_args(args.begin() + 2, args.end());
        auto result = pulp::platform::ChildProcess::run(
            loc.path.string(), tool_args, {});
        std::cout << result.stdout_output;
        if (!result.stderr_output.empty())
            std::cerr << result.stderr_output;
        return result.exit_code;
    }

    if (subcmd == "doctor") {
        auto platform = current_platform_key();
        if (args.size() > 1) {
            bool run_check = false;
            std::string tool_id;
            for (size_t i = 1; i < args.size(); ++i) {
                if (args[i] == "--run") {
                    run_check = true;
                } else if (tool_id.empty()) {
                    tool_id = args[i];
                } else {
                    print_fail("Usage: pulp tool doctor [tool-id] [--run]");
                    return 1;
                }
            }
            if (tool_id.empty()) {
                print_fail("Usage: pulp tool doctor [tool-id] [--run]");
                return 1;
            }

            auto it = reg.tools.find(tool_id);
            if (it == reg.tools.end()) {
                print_fail("Tool '" + tool_id + "' not found");
                return 1;
            }

            auto& tool = it->second;
            std::cout << "Tool Health " << dim("(" + platform + ")") << ":\n\n";
            if (!tool_available_on_platform(tool, platform)) {
                std::cout << "  " << red("✗") << " " << tool.display_name
                          << " — not available for " << platform << "\n";
                return 1;
            }

            auto loc = locate_tool(tool);
            if (!loc.found) {
                std::cout << "  " << red("✗") << " " << tool.display_name
                          << " — not installed " << dim("(pulp tool install " + tool_id + ")") << "\n";
                return 1;
            }

            print_ok(tool.display_name + " — " + loc.source + " (" + loc.path.string() + ")");
            if (!run_check) {
                if (tool.install_method == "npm_package")
                    std::cout << "  " << dim("Run `pulp tool doctor " + tool_id
                              + " --run` to execute its smoke check.") << "\n";
                return 0;
            }

            auto result = pulp::platform::ChildProcess::run(loc.path.string(), {}, {});
            std::cout << result.stdout_output;
            if (!result.stderr_output.empty())
                std::cerr << result.stderr_output;
            if (result.exit_code == 0) {
                print_ok(tool.display_name + " smoke check passed");
                return 0;
            }

            print_fail(tool.display_name + " smoke check failed with exit code "
                       + std::to_string(result.exit_code));
            return result.exit_code;
        }

        std::cout << "Tool Health " << dim("(" + platform + ")") << ":\n\n";
        int issues = 0;
        for (auto& [id, tool] : reg.tools) {
            auto loc = locate_tool(tool);
            if (loc.found) {
                print_ok(tool.display_name + " — " + loc.source + " (" + loc.path.string() + ")");
            } else {
                bool available = tool_available_on_platform(tool, platform);
                if (available) {
                    std::cout << "  " << yellow("–") << " " << tool.display_name
                              << " — not installed " << dim("(pulp tool install " + id + ")") << "\n";
                } else {
                    std::cout << "  " << red("✗") << " " << tool.display_name
                              << " — not available for " << platform << "\n";
                    ++issues;
                }
            }
        }
        return issues > 0 ? 1 : 0;
    }

    print_fail("Unknown tool subcommand: " + subcmd);
    return 1;
}

}  // namespace pulp::cli::tools
