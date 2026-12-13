#pragma once
#include <filesystem>
#include <optional>
#include <string>

namespace pulp::cli {
// Content identity of a file or bundle directory. Symlinks inside a bundle
// are followed (files and directories) only when they resolve inside the
// bundle root; the digest covers the link spelling and the resolved bytes.
// Returns nullopt for unreadable input, an escaping link, or a link cycle.
std::optional<std::string> bench_hash_path(const std::filesystem::path& path);
} // namespace pulp::cli
