#include "cmd_bench_hash.hpp"

#include <algorithm>
#include <pulp/runtime/crypto.hpp>
#include <set>
#include <system_error>
#include <vector>

namespace pulp::cli {
namespace fs = std::filesystem;
namespace {
constexpr std::uintmax_t kMaxFileBytes = 8ULL * 1024 * 1024 * 1024;

bool inside(const fs::path& root, const fs::path& resolved) {
    const auto rel = resolved.lexically_relative(root);
    return !rel.empty() && *rel.begin() != "..";
}

// Hashes `dir` (a real directory or a symlink to one) into `out`. `active`
// holds the canonical directories on the current descent so a link back to an
// ancestor is refused instead of recursing forever.
bool hash_directory(const fs::path& dir, const fs::path& root, const std::string& prefix,
                    std::set<fs::path>& active, std::string& out) {
    std::error_code ec;
    const auto real = fs::canonical(dir, ec);
    if (ec || !inside(root, real))
        return false;
    if (!active.insert(real).second)
        return false;
    std::vector<fs::path> members;
    for (fs::directory_iterator it(real, ec), end; !ec && it != end; it.increment(ec))
        members.push_back(it->path());
    if (ec)
        return false;
    std::sort(members.begin(), members.end());
    for (const auto& member : members) {
        const auto resolved = fs::canonical(member, ec);
        if (ec || !inside(root, resolved))
            return false;
        const auto name = prefix + member.filename().generic_string();
        out += std::to_string(name.size()) + ":" + name;
        if (fs::is_symlink(member, ec))
            out += "link:" + fs::read_symlink(member, ec).generic_string() + "\n";
        if (ec)
            return false;
        if (fs::is_directory(resolved, ec)) {
            out += "dir\n";
            if (!hash_directory(member, root, name + "/", active, out))
                return false;
        } else if (fs::is_regular_file(resolved, ec)) {
            const auto hash = pulp::runtime::sha256_file_hex(resolved, kMaxFileBytes);
            if (!hash)
                return false;
            out += "file:" + *hash + "\n";
        } else
            return false;
        if (ec)
            return false;
    }
    active.erase(real);
    return true;
}
} // namespace

std::optional<std::string> bench_hash_path(const fs::path& path) {
    std::error_code ec;
    // Bundle-internal symlinks are allowed only when they resolve inside the
    // bundle; hash the resolved bytes and link spelling, never an outside tree.
    const auto root = fs::canonical(path, ec);
    if (ec)
        return {};
    if (fs::is_regular_file(root, ec))
        return pulp::runtime::sha256_file_hex(root, kMaxFileBytes);
    if (!fs::is_directory(root, ec) || ec)
        return {};
    std::string digest_input;
    std::set<fs::path> active;
    if (!hash_directory(root, root, "", active, digest_input))
        return {};
    return pulp::runtime::sha256_hex(digest_input);
}
} // namespace pulp::cli
