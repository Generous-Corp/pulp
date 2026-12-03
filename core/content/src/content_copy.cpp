#include "content_copy.hpp"

#include <pulp/runtime/safe_relative_path.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <system_error>
#include <utility>

#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace pulp::state {

namespace {

constexpr const char* kSymlinkRefusal = "Symlinks are not allowed in content packs";

std::string hard_link_refusal(const fs::path& rel) {
    return "`" + rel.generic_string() +
           "` has more than one hard link; content packs may not contain hard links";
}

std::string metadata_failure(const fs::path& rel, const std::error_code& ec) {
    return "Failed to read metadata for `" + rel.generic_string() + "`: " + ec.message();
}

[[maybe_unused]] std::string metadata_failure(const fs::path& rel, int err) {
    return metadata_failure(rel, std::error_code(err, std::generic_category()));
}

// The path's components, without the empty or "." elements a trailing slash
// or a "./" prefix leaves behind.
std::vector<fs::path> components(const fs::path& rel) {
    std::vector<fs::path> parts;
    for (const auto& part : rel) {
        if (!part.empty() && part != ".")
            parts.push_back(part);
    }
    return parts;
}

void add_unique(std::vector<fs::path>& files, const fs::path& rel) {
    if (std::find(files.begin(), files.end(), rel) == files.end())
        files.push_back(rel);
}

#ifndef _WIN32

bool create_parent_and_open(const fs::path& dest, std::ofstream& out, const fs::path& rel,
                            std::string& error) {
    std::error_code ec;
    fs::create_directories(dest.parent_path(), ec);
    if (ec) {
        error = "Failed to create " + dest.parent_path().string();
        return false;
    }
    out.open(dest, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "Failed to copy `" + rel.generic_string() + "`: cannot write destination";
        return false;
    }
    return true;
}

class Fd {
  public:
    Fd() = default;
    explicit Fd(int fd) : fd_(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }
    ~Fd() {
        reset();
    }
    int get() const {
        return fd_;
    }
    bool valid() const {
        return fd_ >= 0;
    }
    void reset() {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = -1;
    }

  private:
    int fd_ = -1;
};

int open_dir_at(int parent, const char* name) {
    return ::openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

// Opens a regular file beneath `parent` without following a link and checks
// the opened file itself: a regular file with exactly one link. The returned
// descriptor is the one the bytes are read from.
bool open_checked_file(int parent, const char* name, const fs::path& rel, Fd& out,
                       std::string& error) {
    // O_NONBLOCK keeps a FIFO swapped in under the name from blocking the open.
    Fd fd(::openat(parent, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!fd.valid()) {
        error = errno == ELOOP ? std::string(kSymlinkRefusal) : metadata_failure(rel, errno);
        return false;
    }
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0) {
        error = metadata_failure(rel, errno);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        error = "`" + rel.generic_string() + "` is not a regular file";
        return false;
    }
    if (st.st_nlink > 1) {
        error = hard_link_refusal(rel);
        return false;
    }
    out = std::move(fd);
    return true;
}

// Walks `rel`'s parent directories from the pack root without following a
// link, then opens and checks the file itself.
bool open_beneath(int root, const fs::path& rel, Fd& out, std::string& error) {
    Fd dir;
    int current = root;
    const auto parts = components(rel);
    if (parts.empty()) {
        error = "Unsafe source path while installing content";
        return false;
    }
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        Fd next(open_dir_at(current, parts[i].c_str()));
        if (!next.valid()) {
            error = errno == ELOOP || errno == ENOTDIR ? std::string(kSymlinkRefusal)
                                                       : metadata_failure(rel, errno);
            return false;
        }
        dir = std::move(next);
        current = dir.get();
    }
    return open_checked_file(current, parts.back().c_str(), rel, out, error);
}

bool scan_directory(int dir_fd, const fs::path& rel_dir, std::vector<fs::path>& files,
                    std::string& error) {
    // fdopendir takes ownership of the descriptor it is given.
    const int owned = ::dup(dir_fd);
    if (owned < 0) {
        error = metadata_failure(rel_dir, errno);
        return false;
    }
    DIR* dir = ::fdopendir(owned);
    if (dir == nullptr) {
        error = metadata_failure(rel_dir, errno);
        ::close(owned);
        return false;
    }
    bool ok = true;
    errno = 0;
    while (ok) {
        const dirent* entry = ::readdir(dir);
        if (entry == nullptr) {
            if (errno != 0) {
                error =
                    "Failed to scan content pack export: " + std::generic_category().message(errno);
                ok = false;
            }
            break;
        }
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        const fs::path rel = rel_dir / name;
        if (!pulp::runtime::is_safe_relative_path(rel)) {
            error = "Unsafe file name in content pack: `" + rel.generic_string() + "`";
            ok = false;
            break;
        }
        struct stat st{};
        if (::fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
            error = metadata_failure(rel, errno);
            ok = false;
        } else if (S_ISLNK(st.st_mode)) {
            error = kSymlinkRefusal;
            ok = false;
        } else if (S_ISDIR(st.st_mode)) {
            Fd child(open_dir_at(dir_fd, name.c_str()));
            if (!child.valid()) {
                error = errno == ELOOP || errno == ENOTDIR ? std::string(kSymlinkRefusal)
                                                           : metadata_failure(rel, errno);
                ok = false;
            } else {
                ok = scan_directory(child.get(), rel, files, error);
            }
        } else if (S_ISREG(st.st_mode)) {
            Fd file;
            ok = open_checked_file(dir_fd, name.c_str(), rel, file, error);
            if (ok)
                add_unique(files, rel);
        }
        // Anything else (a FIFO, socket or device) is not content and is skipped.
        errno = 0;
    }
    ::closedir(dir);
    return ok;
}

bool scan_declared(int root, const fs::path& rel_root, std::vector<fs::path>& files,
                   std::string& error) {
    Fd parent_dir;
    int parent = root;
    const auto parts = components(rel_root);
    if (parts.empty())
        return true;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        Fd next(open_dir_at(parent, parts[i].c_str()));
        if (!next.valid()) {
            if (errno == ENOENT)
                return true;
            error = errno == ELOOP || errno == ENOTDIR ? std::string(kSymlinkRefusal)
                                                       : metadata_failure(rel_root, errno);
            return false;
        }
        parent_dir = std::move(next);
        parent = parent_dir.get();
    }
    const auto& leaf = parts.back();
    struct stat st{};
    if (::fstatat(parent, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT)
            return true;
        error = metadata_failure(rel_root, errno);
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        error = kSymlinkRefusal;
        return false;
    }
    if (S_ISREG(st.st_mode)) {
        Fd file;
        if (!open_checked_file(parent, leaf.c_str(), rel_root, file, error))
            return false;
        add_unique(files, rel_root);
        return true;
    }
    if (!S_ISDIR(st.st_mode))
        return true;
    Fd dir(open_dir_at(parent, leaf.c_str()));
    if (!dir.valid()) {
        error = errno == ELOOP || errno == ENOTDIR ? std::string(kSymlinkRefusal)
                                                   : metadata_failure(rel_root, errno);
        return false;
    }
    return scan_directory(dir.get(), rel_root, files, error);
}

bool copy_from_fd(int fd, const fs::path& dest, const fs::path& rel, std::string& error) {
    std::ofstream out;
    if (!create_parent_and_open(dest, out, rel, error))
        return false;
    char buffer[64 * 1024];
    for (;;) {
        const auto n = ::read(fd, buffer, sizeof buffer);
        if (n == 0)
            break;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            error = "Failed to copy `" + rel.generic_string() +
                    "`: " + std::generic_category().message(errno);
            return false;
        }
        out.write(buffer, n);
        if (!out) {
            error = "Failed to copy `" + rel.generic_string() + "`: write failed";
            return false;
        }
    }
    out.close();
    if (!out) {
        error = "Failed to copy `" + rel.generic_string() + "`: write failed";
        return false;
    }
    return true;
}

#else // _WIN32

bool check_path_file(const fs::path& source, const fs::path& rel, std::string& error) {
    std::error_code ec;
    const auto status = fs::symlink_status(source, ec);
    if (ec) {
        error = metadata_failure(rel, ec);
        return false;
    }
    if (fs::is_symlink(status)) {
        error = kSymlinkRefusal;
        return false;
    }
    const auto links = fs::hard_link_count(source, ec);
    if (ec) {
        error = metadata_failure(rel, ec);
        return false;
    }
    if (links > 1) {
        error = hard_link_refusal(rel);
        return false;
    }
    return true;
}

#endif

std::function<void()>& after_scan_for_testing() {
    static std::function<void()> hook;
    return hook;
}

} // namespace

void set_content_copy_after_scan_for_testing(std::function<void()> hook) {
    after_scan_for_testing() = std::move(hook);
}

bool copy_content_pack_files(const fs::path& source_root, const fs::path& dest_root,
                             const std::vector<std::string>& declared_paths, std::string& error,
                             const ContentCopyOptions& options) {
    std::vector<fs::path> files;
    for (const auto& declared : declared_paths) {
        if (!pulp::runtime::is_safe_relative_path(fs::path(declared))) {
            error = "Unsafe export path while installing content";
            return false;
        }
    }

#ifndef _WIN32
    Fd root(::open(source_root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!root.valid()) {
        error = "Failed to open content pack " + source_root.string() + ": " +
                std::generic_category().message(errno);
        return false;
    }
    {
        Fd manifest;
        if (!open_checked_file(root.get(), "pulp.package.json", fs::path("pulp.package.json"),
                               manifest, error))
            return false;
        add_unique(files, fs::path("pulp.package.json"));
    }
    for (const auto& declared : declared_paths) {
        if (!scan_declared(root.get(), fs::path(declared), files, error))
            return false;
    }
#else
    std::error_code ec;
    if (!check_path_file(source_root / "pulp.package.json", fs::path("pulp.package.json"), error))
        return false;
    add_unique(files, fs::path("pulp.package.json"));
    for (const auto& declared : declared_paths) {
        const fs::path rel_root(declared);
        const auto source = source_root / rel_root;
        if (fs::is_symlink(fs::symlink_status(source, ec))) {
            error = kSymlinkRefusal;
            return false;
        }
        if (fs::is_regular_file(source, ec)) {
            if (!check_path_file(source, rel_root, error))
                return false;
            add_unique(files, rel_root);
            continue;
        }
        if (!fs::is_directory(source, ec))
            continue;
        for (fs::recursive_directory_iterator it(source, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto rel = it->path().lexically_relative(source_root);
            if (!pulp::runtime::is_safe_relative_path(rel)) {
                error = "Unsafe file name in content pack: `" + rel.generic_string() + "`";
                return false;
            }
            if (fs::is_symlink(it->symlink_status(ec))) {
                error = kSymlinkRefusal;
                return false;
            }
            if (!it->is_regular_file(ec))
                continue;
            if (!check_path_file(it->path(), rel, error))
                return false;
            add_unique(files, rel);
        }
        if (ec) {
            error = "Failed to scan content pack export: " + ec.message();
            return false;
        }
    }
#endif

    if (options.after_scan)
        options.after_scan();
    else if (after_scan_for_testing())
        after_scan_for_testing()();

    std::error_code create_ec;
    fs::create_directories(dest_root, create_ec);
    if (create_ec) {
        error = "Failed to create install root: " + create_ec.message();
        return false;
    }
    for (const auto& rel : files) {
        const auto dest = dest_root / rel;
#ifndef _WIN32
        // The scan above refuses early; this check on the descriptor the bytes
        // come from is the one that holds if the pack changed since.
        Fd source;
        if (!open_beneath(root.get(), rel, source, error))
            return false;
        if (!copy_from_fd(source.get(), dest, rel, error))
            return false;
#else
        const auto source = source_root / rel;
        if (!check_path_file(source, rel, error))
            return false;
        std::error_code copy_ec;
        fs::create_directories(dest.parent_path(), copy_ec);
        if (!copy_ec)
            fs::copy_file(source, dest, fs::copy_options::overwrite_existing, copy_ec);
        if (copy_ec) {
            error = "Failed to copy `" + rel.generic_string() + "`: " + copy_ec.message();
            return false;
        }
#endif
    }
    return true;
}

ContentStage::~ContentStage() {
    std::error_code ec;
    if (!published_ && !stage_.empty())
        fs::remove_all(stage_, ec);
    // Innermost first; fs::remove leaves a directory that is not empty.
    for (auto it = created_.rbegin(); it != created_.rend(); ++it)
        fs::remove(*it, ec);
}

bool ContentStage::create(const fs::path& data_root, std::string& error) {
    const auto parent = data_root / ".pulp-content-staging";
    std::vector<fs::path> missing;
    std::error_code ec;
    for (auto p = parent; !p.empty() && !fs::exists(fs::symlink_status(p, ec));
         p = p.parent_path()) {
        missing.push_back(p);
        if (p == p.parent_path())
            break;
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        if (fs::create_directory(*it, ec))
            created_.push_back(*it);
        if (ec) {
            error = "Failed to create " + it->string() + ": " + ec.message();
            return false;
        }
    }
    const auto status = fs::symlink_status(parent, ec);
    if (ec || !fs::is_directory(status)) {
        error = "Refusing content staging directory " + parent.string() +
                ": it is not a plain directory";
        return false;
    }
#ifndef _WIN32
    std::string pattern = (parent / "stage-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
        error = "Failed to create a content stage in " + parent.string() + ": " +
                std::generic_category().message(errno);
        return false;
    }
    stage_ = pattern;
    return true;
#else
    // LCOV_EXCL_START
    for (int attempt = 0; attempt < 100; ++attempt) {
        const auto candidate =
            parent / ("stage-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                      "-" + std::to_string(attempt));
        if (fs::create_directory(candidate, ec)) {
            stage_ = candidate;
            return true;
        }
        if (ec)
            break;
    }
    error = "Failed to create a content stage in " + parent.string() + ": " + ec.message();
    return false;
    // LCOV_EXCL_STOP
#endif
}

bool ContentStage::publish(const fs::path& dest, std::string& error) {
    std::error_code ec;
    if (fs::exists(fs::symlink_status(dest, ec))) {
        error = "Refusing to publish content over existing " + dest.string();
        return false;
    }
    fs::create_directories(dest.parent_path(), ec);
    if (!ec)
        fs::rename(stage_, dest, ec);
    if (ec) {
        error = "Failed to move the staged content into " + dest.string() + ": " + ec.message();
        return false;
    }
    published_ = true;
    // mkdtemp made the stage owner-only; give it the mode a new directory gets.
    fs::permissions(dest,
                    fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                        fs::perms::others_read | fs::perms::others_exec,
                    fs::perm_options::replace, ec);
    return true;
}

} // namespace pulp::state
