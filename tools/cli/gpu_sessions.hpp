#pragma once

#include <pulp/platform/special_dir.hpp>
#include <pulp/runtime/json_text.hpp>

#include <filesystem>
#include <map>
#include <ostream>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(__APPLE__) || defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pulp::cli {

inline int gpu_sessions(const std::vector<std::string>& args, std::ostream& out) try {
    const bool json = args.size() == 2 && args.back() == "--json";
    if (args.size() != 1 && !json) {
        out << "Usage: pulp gpu sessions [--json]\n";
        return args.size() == 2 && args.back() == "--help" ? 0 : 2;
    }
#if defined(__APPLE__) || defined(__linux__)
    namespace fs = std::filesystem;
    struct Handle {
        int fd;
        ~Handle() {
            if (fd >= 0)
                close(fd);
        }
        bool valid(bool dir) const {
            struct stat s{};
            return fd >= 0 && !fstat(fd, &s) && s.st_uid == geteuid() &&
                   (dir ? S_ISDIR(s.st_mode) && (s.st_mode & 0777) == 0700
                        : S_ISREG(s.st_mode) && s.st_nlink == 1 && (s.st_mode & 0777) == 0600 &&
                              s.st_size <= 256 * 1024);
        }
    };
    const auto base = platform::special_dir(platform::SpecialDir::logs);
    if (!base.is_absolute())
        return 2;
    const auto root = base / "PulpGPU";
    constexpr int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    std::multimap<int64_t, std::string, std::greater<>> rows;
    if (fs::exists(root)) {
        Handle parent{open(root.c_str(), flags | O_DIRECTORY)};
        if (!parent.valid(true))
            return 2;
        std::string data(256 * 1024, '\0');
        for (auto& entry : fs::directory_iterator(root)) {
            const auto plugin = entry.path().filename().string();
            Handle folder{openat(parent.fd, plugin.c_str(), flags | O_DIRECTORY)};
            if (!folder.valid(true))
                continue;
            for (int slot = 0; slot < 16; ++slot) {
                const auto file = std::to_string(slot / 2) + (slot % 2 ? ".jsonl.1" : ".jsonl");
                Handle input{openat(folder.fd, file.c_str(), flags)};
                if (!input.valid(false))
                    continue;
                const auto count = read(input.fd, data.data(), data.size());
                if (count <= 0)
                    continue;
                std::string_view chunk(data.data(), count);
                for (;;) {
                    const auto end = chunk.find('\n');
                    if (end == chunk.npos)
                        break;
                    auto line = chunk.substr(0, end);
                    chunk.remove_prefix(end + 1);
                    // The writer emits a flat object. Bound parser depth before parsing.
                    if (line.size() > 8192 || !line.starts_with('{') || !line.ends_with('}') ||
                        line.find_first_of("[{]}", 1) != line.size() - 1)
                        continue;
                    try {
                        const auto v = choc::json::parse(line);
                        if (!v.isObject() || !v["schema"].isInt() || v["schema"].getInt64() != 1 ||
                            !v["plugin"].isString() || v["plugin"].getString() != plugin ||
                            !v["utc_ms"].isInt())
                            continue;
                        const auto time = v["utc_ms"].getInt64();
                        runtime::CheckedTextStream summary;
                        for (auto key :
                             {"session", "version", "format", "host", "model", "requested",
                              "running", "event", "observation", "recovery", "unavailable"}) {
                            if (!v[key].isString())
                                throw std::invalid_argument("missing label");
                            const std::string_view value = v[key].getString();
                            if (value.empty() || value.find_first_of("\r\n\t\033") != value.npos)
                                throw std::invalid_argument("invalid label");
                            summary << ' ' << key << '=' << value;
                        }
                        for (auto key :
                             {"gpu_blocks", "cpu_fallback_blocks", "missed_blocks", "late_rejected",
                              "lead_blocks", "lead_samples", "arrival_late", "arrival_due_next",
                              "arrival_one_spare", "arrival_two_plus"}) {
                            if (!v[key].isInt() || v[key].getInt64() < 0)
                                throw std::invalid_argument("invalid count");
                            summary << ' ' << key << '=' << v[key].getInt64();
                        }
                        if (v["prepared_a2_refusal"].isString())
                            summary << " prepared_a2="
                                    << runtime::json_quoted(v["prepared_a2_refusal"].getString());
                        rows.emplace_hint(rows.lower_bound(time), time,
                                          json ? runtime::json_text(v)
                                               : std::to_string(time) + " " +
                                                     runtime::json_quoted(plugin) + summary.str());
                        if (rows.size() > 500)
                            rows.erase(std::prev(rows.end()));
                    } catch (const std::exception&) {
                        continue;
                    }
                }
            }
        }
    }
    if (json)
        out << '[';
    for (auto it = rows.begin(); it != rows.end(); ++it)
        out << (it == rows.begin() ? "" : json ? ",\n" : "\n") << it->second;
    if (json)
        out << ']';
    else if (rows.empty())
        out << "No GPU audio sessions found.";
    out << '\n';
    return 0;
#else
    return 2;
#endif
} catch (const std::exception&) {
    return 2;
}
} // namespace pulp::cli
