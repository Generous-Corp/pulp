#pragma once

#include <pulp/platform/special_dir.hpp>
#include <pulp/runtime/json_text.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <map>
#include <ostream>
#include <string>
#include <vector>

#if defined(__APPLE__) || defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pulp::cli {

inline std::string gpu_session_key(std::string_view label) {
    std::string key(label);
    for (auto& c : key)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return key;
}

// Schema 1 has no escaped labels. Check every field, including JSON-only fields.
inline bool valid_gpu_session(const choc::value::ValueView& v, std::string_view directory) {
    constexpr const char* labels[] = {
        "adapter",     "backend", "driver",   "device_loss",  "gpu_errors", "plugin",
        "version",     "format",  "host",     "host_version", "model",      "model_sha256",
        "requested",   "session", "os",       "mac_model",    "sdk",        "event",
        "observation", "running", "recovery", "unavailable"};
    constexpr const char* counts[] = {"schema",
                                      "channels",
                                      "utc_ms",
                                      "provider",
                                      "state",
                                      "epoch",
                                      "sample_rate",
                                      "block_size",
                                      "latency_samples",
                                      "lead_blocks",
                                      "lead_samples",
                                      "arrival_late",
                                      "arrival_due_next",
                                      "arrival_one_spare",
                                      "arrival_two_plus",
                                      "gpu_blocks",
                                      "cpu_fallback_blocks",
                                      "missed_blocks",
                                      "late_rejected",
                                      "shadow_late",
                                      "resynced",
                                      "worst_sampled_delivery_ns",
                                      "worst_sampled_reacquire_ns"};
    if (!v.isObject() || v.size() != std::size(labels) + std::size(counts) + 2 ||
        !v.hasObjectMember("prepared_a2_refusal"))
        return false;
    for (auto key : labels) {
        if (!v[key].isString())
            return false;
        const std::string_view value = v[key].getString();
        if (key == std::string_view("os") || key == std::string_view("mac_model") ||
            key == std::string_view("sdk"))
            continue;
        if (value.empty() || value.size() > 64 ||
            value.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._-+()") !=
                value.npos)
            return false;
    }
    for (auto key : counts)
        if (!v[key].isInt() || v[key].getInt64() < 0)
            return false;
    const auto refusal = v["prepared_a2_refusal"];
    const auto us = v["worst_sampled_worker_us"];
    return (refusal.isVoid() || refusal.isString()) && (us.isInt() || us.isFloat()) &&
           std::isfinite(us.get<double>()) && us.get<double>() >= 0 &&
           v["schema"].getInt64() == 1 &&
           gpu_session_key(v["plugin"].getString()) == gpu_session_key(directory);
}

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
                        line.find_first_of("[{]}", 1) != line.size() - 1 ||
                        !std::all_of(line.begin(), line.end(), [](unsigned char c) {
                            return c >= 32 && c <= 126 && c != '\\';
                        }))
                        continue;
                    try {
                        const auto v = choc::json::parse(line);
                        if (!valid_gpu_session(v, plugin))
                            continue;
                        const auto time = v["utc_ms"].getInt64();
                        runtime::CheckedTextStream summary;
                        for (auto key :
                             {"session", "version", "format", "host", "model", "requested",
                              "running", "event", "observation", "recovery", "unavailable"}) {
                            summary << ' ' << key << '=' << v[key].getString();
                        }
                        for (auto key :
                             {"gpu_blocks", "cpu_fallback_blocks", "missed_blocks", "late_rejected",
                              "lead_blocks", "lead_samples", "arrival_late", "arrival_due_next",
                              "arrival_one_spare", "arrival_two_plus"}) {
                            summary << ' ' << key << '=' << v[key].getInt64();
                        }
                        if (v["prepared_a2_refusal"].isString())
                            summary << " prepared_a2="
                                    << runtime::json_quoted(v["prepared_a2_refusal"].getString());
                        rows.emplace_hint(rows.lower_bound(time), time,
                                          json ? runtime::json_text(v)
                                               : std::to_string(time) + " " +
                                                     runtime::json_quoted(v["plugin"].getString()) +
                                                     summary.str());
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
