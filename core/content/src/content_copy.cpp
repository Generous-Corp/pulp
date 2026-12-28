#include "content_copy.hpp"

#include <pulp/runtime/crypto.hpp>
#include <pulp/runtime/safe_relative_path.hpp>

#include <miniz.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>
#include <utility>

#ifndef _WIN32
#include <dirent.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winternl.h>
#endif

#include "content_windows_path.hpp"

namespace fs = std::filesystem;

namespace pulp::state {

namespace {

// What names an open file or directory: a descriptor, or a HANDLE's value.
#ifndef _WIN32
using NativeFd = int;
#else
using NativeFd = std::intptr_t;
#endif

constexpr const char* kSymlinkRefusal = "Symlinks are not allowed in content packs";

std::string hard_link_refusal(const fs::path& rel) {
    return "`" + rel.generic_string() +
           "` has more than one hard link; content packs may not contain hard links";
}

[[maybe_unused]] std::string special_file_refusal(const fs::path& rel) {
    return "`" + rel.generic_string() +
           "` is a FIFO, socket or device; content packs may hold only regular files and "
           "directories";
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
    void release() {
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
                    std::vector<fs::path>& dirs, std::string& error) {
    add_unique(dirs, rel_dir);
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
                ok = scan_directory(child.get(), rel, files, dirs, error);
            }
        } else if (S_ISREG(st.st_mode)) {
            Fd file;
            ok = open_checked_file(dir_fd, name.c_str(), rel, file, error);
            if (ok)
                add_unique(files, rel);
        } else {
            // A FIFO, socket or device is not content, and the pack is refused.
            error = special_file_refusal(rel);
            ok = false;
        }
        errno = 0;
    }
    ::closedir(dir);
    return ok;
}

bool scan_declared(int root, const fs::path& rel_root, std::vector<fs::path>& files,
                   std::vector<fs::path>& dirs, std::string& error) {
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
    if (!S_ISDIR(st.st_mode)) {
        error = special_file_refusal(rel_root);
        return false;
    }
    Fd dir(open_dir_at(parent, leaf.c_str()));
    if (!dir.valid()) {
        error = errno == ELOOP || errno == ENOTDIR ? std::string(kSymlinkRefusal)
                                                   : metadata_failure(rel_root, errno);
        return false;
    }
    return scan_directory(dir.get(), rel_root, files, dirs, error);
}

// Copies the bytes of `fd` into a new file at `dest` and gives it the source's
// permission bits, minus setuid, setgid and sticky: a private source stays
// private. `dest` is created exclusively and never through a link.
bool copy_from_fd(int fd, const fs::path& dest, const fs::path& rel, std::string& error) {
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        error = metadata_failure(rel, errno);
        return false;
    }
    std::error_code ec;
    fs::create_directories(dest.parent_path(), ec);
    if (ec) {
        error = "Failed to create " + dest.parent_path().string() + ": " + ec.message();
        return false;
    }
    Fd out(::open(dest.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!out.valid()) {
        error = "Failed to copy `" + rel.generic_string() +
                "`: cannot create destination: " + std::generic_category().message(errno);
        return false;
    }
    auto write_failed = [&](int err) {
        error = "Failed to copy `" + rel.generic_string() +
                "`: " + std::generic_category().message(err);
        return false;
    };
    char buffer[64 * 1024];
    for (;;) {
        const auto n = ::read(fd, buffer, sizeof buffer);
        if (n == 0)
            break;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return write_failed(errno);
        }
        for (ssize_t done = 0; done < n;) {
            const auto w = ::write(out.get(), buffer + done, static_cast<size_t>(n - done));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                return write_failed(errno);
            }
            done += w;
        }
    }
    if (::fchmod(out.get(), st.st_mode & 0777) != 0)
        return write_failed(errno);
    if (::close(out.get()) != 0) {
        const int err = errno;
        out.release();
        return write_failed(err);
    }
    out.release();
    return true;
}

#else // _WIN32

// An owned Win32 handle. ContentSource keeps the pack's handle as an intptr_t
// so its header needs no windows.h; INVALID_HANDLE_VALUE is -1 there too.
class Fd {
  public:
    Fd() = default;
    explicit Fd(HANDLE handle) : handle_(handle) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    ~Fd() {
        reset();
    }
    NativeFd get() const {
        return reinterpret_cast<NativeFd>(handle_);
    }
    bool valid() const {
        return handle_ != INVALID_HANDLE_VALUE;
    }
    void reset() {
        if (valid())
            ::CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }
    HANDLE release() {
        return std::exchange(handle_, INVALID_HANDLE_VALUE);
    }

  private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

HANDLE as_handle(NativeFd fd) {
    return reinterpret_cast<HANDLE>(fd);
}

std::error_code windows_error(DWORD code) {
    return {static_cast<int>(code), std::system_category()};
}

using NtCreateFileFunction = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
                                              PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG,
                                              ULONG, PVOID, ULONG);
using RtlNtStatusToDosErrorFunction = ULONG(NTAPI*)(NTSTATUS);

template <typename Function> Function ntdll_function(const char* name) {
    return reinterpret_cast<Function>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), name));
}

// Opens the single component `name` beneath the open directory `parent`,
// whatever it is. OBJ_DONT_REPARSE makes a symlink or a junction fail the open
// instead of being followed; a cloud or deduplicated file still opens as the
// file it stands for. The share mode lets others rename, write or delete the
// entry meanwhile, as POSIX does.
bool open_entry_at(NativeFd parent, const std::wstring& name, ACCESS_MASK access, Fd& out,
                   std::error_code& ec) {
    constexpr ULONG kObjDontReparse = 0x00001000;
    constexpr NTSTATUS kReparsePointEncountered = static_cast<NTSTATUS>(0xC000050BL);
    static const auto nt_create_file = ntdll_function<NtCreateFileFunction>("NtCreateFile");
    static const auto to_dos_error =
        ntdll_function<RtlNtStatusToDosErrorFunction>("RtlNtStatusToDosError");
    if (nt_create_file == nullptr || to_dos_error == nullptr) {
        ec = windows_error(ERROR_PROC_NOT_FOUND);
        return false;
    }
    if (name.empty() || name.size() > 0x7fff / sizeof(wchar_t)) {
        ec = windows_error(ERROR_INVALID_NAME);
        return false;
    }
    UNICODE_STRING text{};
    text.Buffer = const_cast<PWSTR>(name.c_str());
    text.Length = static_cast<USHORT>(name.size() * sizeof(wchar_t));
    text.MaximumLength = text.Length;
    OBJECT_ATTRIBUTES attributes{};
    attributes.Length = sizeof attributes;
    attributes.RootDirectory = as_handle(parent);
    attributes.ObjectName = &text;
    attributes.Attributes = OBJ_CASE_INSENSITIVE | kObjDontReparse;
    IO_STATUS_BLOCK status_block{};
    HANDLE handle = INVALID_HANDLE_VALUE;
    const auto status = nt_create_file(&handle, access, &attributes, &status_block, nullptr, 0,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
    if (status < 0) {
        ec = status == kReparsePointEncountered
                 ? std::make_error_code(std::errc::too_many_symbolic_link_levels)
                 : windows_error(to_dos_error(status));
        return false;
    }
    ec.clear();
    out = Fd(handle);
    return true;
}

bool is_missing(const std::error_code& ec) {
    return ec == std::errc::no_such_file_or_directory;
}

std::string open_failure(const fs::path& rel, const std::error_code& ec) {
    return ec == std::errc::too_many_symbolic_link_levels ? std::string(kSymlinkRefusal)
                                                          : metadata_failure(rel, ec);
}

bool read_info(NativeFd fd, BY_HANDLE_FILE_INFORMATION& info, std::error_code& ec) {
    if (::GetFileInformationByHandle(as_handle(fd), &info) != 0)
        return true;
    ec = windows_error(::GetLastError());
    return false;
}

bool is_directory(const BY_HANDLE_FILE_INFORMATION& info) {
    return (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// Opens a regular file beneath `parent` without following a link and checks
// the opened file itself: a regular file with exactly one link. The returned
// handle is the one the bytes are read from.
bool open_checked_file(NativeFd parent, const fs::path& name, const fs::path& rel, Fd& out,
                       std::string& error) {
    Fd file;
    std::error_code ec;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!open_entry_at(parent, name.native(), FILE_GENERIC_READ, file, ec) ||
        !read_info(file.get(), info, ec)) {
        error = open_failure(rel, ec);
        return false;
    }
    if (is_directory(info) || ::GetFileType(as_handle(file.get())) != FILE_TYPE_DISK) {
        error = "`" + rel.generic_string() + "` is not a regular file";
        return false;
    }
    if (info.nNumberOfLinks > 1) {
        error = hard_link_refusal(rel);
        return false;
    }
    out = std::move(file);
    return true;
}

// Opens the parent directory of `parts` from the pack root without following a
// link. `dir` keeps the handle alive when `parent` is not the root itself.
bool open_parent(NativeFd root, const std::vector<fs::path>& parts, Fd& dir, NativeFd& parent,
                 std::error_code& ec) {
    parent = root;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        Fd next;
        BY_HANDLE_FILE_INFORMATION info{};
        if (!open_entry_at(parent, parts[i].native(), detail::kContentDirectoryTraverse, next,
                           ec) ||
            !read_info(next.get(), info, ec))
            return false;
        if (!is_directory(info)) {
            ec = std::make_error_code(std::errc::not_a_directory);
            return false;
        }
        dir = std::move(next);
        parent = dir.get();
    }
    return true;
}

bool open_beneath(NativeFd root, const fs::path& rel, Fd& out, std::string& error) {
    const auto parts = components(rel);
    if (parts.empty()) {
        error = "Unsafe source path while installing content";
        return false;
    }
    Fd dir;
    NativeFd parent = root;
    std::error_code ec;
    if (!open_parent(root, parts, dir, parent, ec)) {
        error = open_failure(rel, ec);
        return false;
    }
    return open_checked_file(parent, parts.back(), rel, out, error);
}

// Lists the open directory `dir_fd` through its own handle.
bool list_directory(NativeFd dir_fd, std::vector<std::wstring>& names, std::error_code& ec) {
    std::vector<std::uint64_t> buffer(64 * 1024 / sizeof(std::uint64_t));
    const auto size = static_cast<DWORD>(buffer.size() * sizeof(std::uint64_t));
    for (auto query = FileIdBothDirectoryRestartInfo;; query = FileIdBothDirectoryInfo) {
        if (::GetFileInformationByHandleEx(as_handle(dir_fd), query, buffer.data(), size) == 0) {
            const auto code = ::GetLastError();
            if (code == ERROR_NO_MORE_FILES)
                return true;
            ec = windows_error(code);
            return false;
        }
        for (const char* at = reinterpret_cast<const char*>(buffer.data());;) {
            const auto* entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(at);
            std::wstring name(entry->FileName, entry->FileNameLength / sizeof(wchar_t));
            if (name != L"." && name != L"..")
                names.push_back(std::move(name));
            if (entry->NextEntryOffset == 0)
                break;
            at += entry->NextEntryOffset;
        }
    }
}

bool scan_directory(NativeFd dir_fd, const fs::path& rel_dir, std::vector<fs::path>& files,
                    std::vector<fs::path>& dirs, std::string& error) {
    add_unique(dirs, rel_dir);
    std::vector<std::wstring> names;
    std::error_code ec;
    if (!list_directory(dir_fd, names, ec)) {
        error = "Failed to scan content pack export: " + ec.message();
        return false;
    }
    for (const auto& name : names) {
        const fs::path rel = rel_dir / name;
        if (!pulp::runtime::is_safe_relative_path(rel)) {
            error = "Unsafe file name in content pack: `" + rel.generic_string() + "`";
            return false;
        }
        Fd entry;
        BY_HANDLE_FILE_INFORMATION info{};
        if (!open_entry_at(dir_fd, name, FILE_GENERIC_READ, entry, ec) ||
            !read_info(entry.get(), info, ec)) {
            error = open_failure(rel, ec);
            return false;
        }
        if (is_directory(info)) {
            if (!scan_directory(entry.get(), rel, files, dirs, error))
                return false;
            continue;
        }
        if (info.nNumberOfLinks > 1) {
            error = hard_link_refusal(rel);
            return false;
        }
        add_unique(files, rel);
    }
    return true;
}

bool scan_declared(NativeFd root, const fs::path& rel_root, std::vector<fs::path>& files,
                   std::vector<fs::path>& dirs, std::string& error) {
    const auto parts = components(rel_root);
    if (parts.empty())
        return true;
    Fd dir;
    Fd leaf;
    NativeFd parent = root;
    std::error_code ec;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!open_parent(root, parts, dir, parent, ec) ||
        !open_entry_at(parent, parts.back().native(), FILE_GENERIC_READ, leaf, ec) ||
        !read_info(leaf.get(), info, ec)) {
        if (is_missing(ec))
            return true;
        error = open_failure(rel_root, ec);
        return false;
    }
    if (is_directory(info))
        return scan_directory(leaf.get(), rel_root, files, dirs, error);
    leaf.reset();
    if (!open_checked_file(parent, parts.back(), rel_root, leaf, error))
        return false;
    add_unique(files, rel_root);
    return true;
}

// Copies the bytes of `fd` into a new file at `dest`, created exclusively, and
// keeps the source's read-only attribute.
bool copy_from_fd(NativeFd fd, const fs::path& dest, const fs::path& rel, std::string& error) {
    std::error_code ec;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!read_info(fd, info, ec)) {
        error = metadata_failure(rel, ec);
        return false;
    }
    fs::create_directories(dest.parent_path(), ec);
    if (ec) {
        error = "Failed to create " + dest.parent_path().string() + ": " + ec.message();
        return false;
    }
    const DWORD attributes = (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0
                                 ? FILE_ATTRIBUTE_READONLY
                                 : FILE_ATTRIBUTE_NORMAL;
    Fd out(::CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, attributes, nullptr));
    if (!out.valid()) {
        error = "Failed to copy `" + rel.generic_string() +
                "`: cannot create destination: " + windows_error(::GetLastError()).message();
        return false;
    }
    auto copy_failed = [&] {
        error = "Failed to copy `" + rel.generic_string() +
                "`: " + windows_error(::GetLastError()).message();
        return false;
    };
    char buffer[64 * 1024];
    for (;;) {
        DWORD n = 0;
        if (::ReadFile(as_handle(fd), buffer, sizeof buffer, &n, nullptr) == 0)
            return copy_failed();
        if (n == 0)
            break;
        // A synchronous disk write is complete or fails.
        DWORD written = 0;
        if (::WriteFile(as_handle(out.get()), buffer, n, &written, nullptr) == 0)
            return copy_failed();
    }
    if (::CloseHandle(out.release()) == 0)
        return copy_failed();
    return true;
}

// Opens the resolved input one component at a time from its drive or share root.
bool open_input(const fs::path& canonical, Fd& out, std::error_code& ec) {
    const auto [anchor, relative] = detail::split_windows_content_path(canonical.native());
    if (anchor.empty()) {
        ec = windows_error(ERROR_INVALID_NAME);
        return false;
    }
    const auto parts = components(fs::path(relative));
    const std::wstring root(anchor);
    Fd current(::CreateFileW(root.c_str(), detail::content_input_access(parts.empty()),
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!current.valid()) {
        ec = windows_error(::GetLastError());
        return false;
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        Fd next;
        if (!open_entry_at(current.get(), parts[i].native(),
                           detail::content_input_access(i + 1 == parts.size()), next, ec)) {
            return false;
        }
        current = std::move(next);
    }
    out = std::move(current);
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

namespace {
std::function<void()>& input_checked_hook() {
    static std::function<void()> hook;
    return hook;
}
} // namespace

void set_content_input_checked_hook_for_testing(std::function<void()> hook) {
    input_checked_hook() = std::move(hook);
}

void run_content_input_checked_for_testing() {
    if (input_checked_hook())
        input_checked_hook()();
}

namespace {
std::function<void()>& preview_read_hook() {
    static std::function<void()> hook;
    return hook;
}
} // namespace

void set_content_preview_read_hook_for_testing(std::function<void()> hook) {
    preview_read_hook() = std::move(hook);
}

void run_content_preview_read_for_testing() {
    if (preview_read_hook())
        preview_read_hook()();
}

void run_content_copy_after_scan_for_testing() {
    if (after_scan_for_testing())
        after_scan_for_testing()();
}

namespace {

// Validates every declared export path before anything is opened.
bool declared_paths_safe(const std::vector<std::string>& declared_paths, std::string& error) {
    for (const auto& declared : declared_paths) {
        if (!pulp::runtime::is_safe_relative_path(fs::path(declared))) {
            error = "Unsafe export path while installing content";
            return false;
        }
    }
    return true;
}

void run_after_scan(const ContentCopyOptions& options) {
    if (options.after_scan)
        options.after_scan();
    else if (after_scan_for_testing())
        after_scan_for_testing()();
}

bool create_copy_dirs(const fs::path& dest_root, const std::vector<fs::path>& dirs,
                      std::string& error) {
    std::error_code create_ec;
    fs::create_directories(dest_root, create_ec);
    if (create_ec) {
        error = "Failed to create install root: " + create_ec.message();
        return false;
    }
    // Every scanned directory, so a declared export that is an empty
    // directory is installed too.
    for (const auto& rel : dirs) {
        fs::create_directories(dest_root / rel, create_ec);
        if (create_ec) {
            error = "Failed to create `" + rel.generic_string() + "`: " + create_ec.message();
            return false;
        }
    }
    return true;
}

// Copies `pulp.package.json` (unless `manifest_copied`) and every declared
// export beneath the already-open pack root `root`. Nothing is opened by path:
// a root replaced after it was opened changes nothing that is read here.
bool copy_pack_beneath(NativeFd root, const fs::path& dest_root,
                       const std::vector<std::string>& declared_paths, bool manifest_copied,
                       std::string& error, const ContentCopyOptions& options) {
    std::vector<fs::path> files;
    std::vector<fs::path> dirs;
    if (!declared_paths_safe(declared_paths, error))
        return false;
    if (!manifest_copied) {
        Fd manifest;
        if (!open_checked_file(root, "pulp.package.json", fs::path("pulp.package.json"), manifest,
                               error))
            return false;
        add_unique(files, fs::path("pulp.package.json"));
    }
    for (const auto& declared : declared_paths) {
        if (!scan_declared(root, fs::path(declared), files, dirs, error))
            return false;
    }
    run_after_scan(options);
    if (!create_copy_dirs(dest_root, dirs, error))
        return false;
    for (const auto& rel : files) {
        // The scan above refuses early; this check on the descriptor the bytes
        // come from is the one that holds if the pack changed since.
        Fd source;
        if (!open_beneath(root, rel, source, error))
            return false;
        if (!copy_from_fd(source.get(), dest_root / rel, rel, error))
            return false;
    }
    return true;
}

} // namespace

bool copy_content_pack_files(const fs::path& source_root, const fs::path& dest_root,
                             const std::vector<std::string>& declared_paths, std::string& error,
                             const ContentCopyOptions& options) {
    ContentSource source;
    if (!source.open(source_root, error))
        return false;
    if (source.kind() != ContentSource::Kind::directory) {
        error = "Failed to open content pack " + source_root.string() + ": not a directory";
        return false;
    }
    return source.copy_declared_to(dest_root, declared_paths, error, options);
}

bool ContentSource::copy_declared_to(const fs::path& dest_root,
                                     const std::vector<std::string>& declared_paths,
                                     std::string& error, const ContentCopyOptions& options) const {
    if (kind_ != Kind::directory) {
        error = input_.string() + " is not a content-pack directory";
        return false;
    }
    return copy_pack_beneath(fd_, dest_root, declared_paths, false, error, options);
}

ContentSource::~ContentSource() {
#ifndef _WIN32
    if (fd_ >= 0)
        ::close(fd_);
#else
    if (fd_ != -1)
        ::CloseHandle(as_handle(fd_));
#endif
}

bool ContentSource::open(const fs::path& input, std::string& error) {
    input_ = input;
#ifdef _WIN32
    if (fd_ != -1)
        ::CloseHandle(as_handle(fd_));
    fd_ = -1;
#endif
    std::error_code ec;
    auto canonical = fs::canonical(input, ec);
    if (ec) {
        if (ec == std::errc::no_such_file_or_directory) {
            kind_ = Kind::missing;
            return true;
        }
        error = "cannot inspect " + input.string() + ": " + ec.message();
        return false;
    }
#ifndef _WIN32
    // Resolve the caller's path once, then open it without following a link
    // and classify what was opened: a pack reached through the user's own
    // symlink still works, and nothing later consults the pathname again.
    // O_NONBLOCK keeps a FIFO from blocking the open.
    fd_ = ::open(canonical.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
        if (errno == ENOENT) {
            kind_ = Kind::missing;
            return true;
        }
        error = "Failed to open content pack " + input.string() + ": " +
                std::generic_category().message(errno);
        return false;
    }
    struct stat st{};
    if (::fstat(fd_, &st) != 0) {
        error = "Failed to open content pack " + input.string() + ": " +
                std::generic_category().message(errno);
        return false;
    }
    if (S_ISDIR(st.st_mode))
        kind_ = Kind::directory;
    else if (S_ISREG(st.st_mode) && is_archive_name(input))
        kind_ = Kind::archive;
    else
        kind_ = Kind::other;
#else
    // The same, through a handle: the kind and every later read come from the
    // directory or file opened here. The open handle does not keep others from
    // renaming it.
    Fd opened;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!open_input(canonical, opened, ec) || !read_info(opened.get(), info, ec)) {
        if (is_missing(ec)) {
            kind_ = Kind::missing;
            return true;
        }
        error = "Failed to open content pack " + input.string() + ": " + ec.message();
        return false;
    }
    if (is_directory(info))
        kind_ = Kind::directory;
    else if (::GetFileType(as_handle(opened.get())) == FILE_TYPE_DISK && is_archive_name(input))
        kind_ = Kind::archive;
    else
        kind_ = Kind::other;
    fd_ = reinterpret_cast<NativeFd>(opened.release());
#endif
    return true;
}

bool ContentSource::snapshot_to(const fs::path& dest, std::string& error) const {
    if (kind_ != Kind::archive) {
        error = input_.string() + " is not a content archive";
        return false;
    }
    return copy_from_fd(fd_, dest, input_.filename(), error);
}

bool ContentSource::copy_pack_to(const fs::path& dest_root, const DeclaredExports& declared_exports,
                                 std::string& error, const ContentCopyOptions& options) const {
    if (kind_ != Kind::directory) {
        error = input_.string() + " is not a content-pack directory";
        return false;
    }
    std::error_code ec;
    fs::create_directories(dest_root, ec);
    if (ec) {
        error = "Failed to create install root: " + ec.message();
        return false;
    }
    const auto staged_manifest = dest_root / "pulp.package.json";
    {
        Fd manifest;
        if (!open_checked_file(fd_, "pulp.package.json", fs::path("pulp.package.json"), manifest,
                               error) ||
            !copy_from_fd(manifest.get(), staged_manifest, fs::path("pulp.package.json"), error))
            return false;
    }
    std::vector<std::string> declared;
    if (!declared_exports(staged_manifest, declared, error))
        return false;
    return copy_pack_beneath(fd_, dest_root, declared, true, error, options);
}

bool ContentSource::copy_paths_to(const fs::path& dest_root, const std::vector<std::string>& rels,
                                  std::string& error) const {
    if (kind_ != Kind::directory) {
        error = input_.string() + " is not a content-pack directory";
        return false;
    }
    return copy_pack_beneath(fd_, dest_root, rels, true, error, {});
}

bool extract_archive_entry_exclusive(void* zip_handle, unsigned index, const fs::path& dest,
                                     std::string& error) {
    auto* zip = static_cast<mz_zip_archive*>(zip_handle);
    std::error_code ec;
    fs::create_directories(dest.parent_path(), ec);
    if (ec) {
        error = "Failed to create " + dest.parent_path().string() + ": " + ec.message();
        return false;
    }
#ifndef _WIN32
    Fd out(::open(dest.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666));
    if (!out.valid()) {
        error = errno == EEXIST ? "more than one archive entry extracts to `" +
                                      dest.filename().string() + "` on this volume"
                                : "cannot create " + dest.string() + ": " +
                                      std::generic_category().message(errno);
        return false;
    }
    struct Sink {
        int fd;
        int err = 0;
    } sink{out.get()};
    const auto write_cb = [](void* opaque, mz_uint64, const void* buffer, size_t n) -> size_t {
        auto* s = static_cast<Sink*>(opaque);
        const auto* bytes = static_cast<const char*>(buffer);
        for (size_t done = 0; done < n;) {
            const auto w = ::write(s->fd, bytes + done, n - done);
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                s->err = errno;
                return done;
            }
            done += static_cast<size_t>(w);
        }
        return n;
    };
    const bool extracted = mz_zip_reader_extract_to_callback(zip, index, write_cb, &sink, 0);
    const int close_rc = ::close(out.get());
    out.release();
    if (!extracted || sink.err != 0 || close_rc != 0) {
        error = "Failed to extract `" + dest.filename().string() + "`" +
                (sink.err ? ": " + std::generic_category().message(sink.err) : std::string());
        return false;
    }
    return true;
#else
    // LCOV_EXCL_START
    if (fs::exists(fs::symlink_status(dest, ec))) {
        error = "more than one archive entry extracts to `" + dest.filename().string() +
                "` on this volume";
        return false;
    }
    if (!mz_zip_reader_extract_to_file(zip, index, dest.string().c_str(), 0)) {
        error = "Failed to extract `" + dest.filename().string() + "`";
        return false;
    }
    return true;
    // LCOV_EXCL_STOP
#endif
}

bool verify_archive_entry_digests(void* zip_handle,
                                  const std::vector<std::pair<std::string, std::string>>& digests,
                                  std::vector<std::string>& issues) {
    auto* zip = static_cast<mz_zip_archive*>(zip_handle);
    bool ok = true;
    std::vector<bool> matched(digests.size(), false);
    const auto count = mz_zip_reader_get_num_files(zip);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(zip, i, &stat) || stat.m_is_directory)
            continue;
        const std::string name = fs::path(stat.m_filename).generic_string();
        if (name == "files.sha256.json")
            continue;
        const auto it = std::find_if(digests.begin(), digests.end(),
                                     [&](const auto& digest) { return digest.first == name; });
        if (it == digests.end()) {
            issues.push_back("sha256: unlisted archived file `" + name + "`");
            ok = false;
            continue;
        }
        matched[static_cast<std::size_t>(it - digests.begin())] = true;
        size_t size = 0;
        void* data = mz_zip_reader_extract_to_heap(zip, i, &size, 0);
        if (!data) {
            issues.push_back("sha256: missing archived file `" + name + "`");
            ok = false;
            continue;
        }
        const auto hash = pulp::runtime::sha256_hex(static_cast<const unsigned char*>(data), size);
        mz_free(data);
        if (it->second != "sha256-" + hash) {
            issues.push_back("sha256: digest mismatch for `" + name + "`");
            ok = false;
        }
    }
    for (std::size_t i = 0; i < digests.size(); ++i) {
        if (!matched[i]) {
            issues.push_back("sha256: missing archived file `" + digests[i].first + "`");
            ok = false;
        }
    }
    return ok;
}

bool snapshot_file(const fs::path& source, const fs::path& dest, std::string& error) {
#ifndef _WIN32
    Fd in(::open(source.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    if (!in.valid()) {
        error = "Failed to open " + source.string() + ": " + std::generic_category().message(errno);
        return false;
    }
    struct stat st{};
    if (::fstat(in.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
        error = source.string() + " is not a regular file";
        return false;
    }
    return copy_from_fd(in.get(), dest, source.filename(), error);
#else
    // LCOV_EXCL_START
    std::error_code ec;
    fs::copy_file(source, dest, fs::copy_options::none, ec);
    if (ec)
        error = "Failed to copy " + source.string() + ": " + ec.message();
    return !ec;
    // LCOV_EXCL_STOP
#endif
}

namespace {

// Records each missing directory from `dir` upward and creates them
// outermost first, so a failure can remove exactly what this call made.
bool create_tracked(const fs::path& dir, std::vector<fs::path>& created, std::string& error) {
    std::vector<fs::path> missing;
    std::error_code ec;
    for (auto p = dir; !p.empty() && !fs::exists(fs::symlink_status(p, ec)); p = p.parent_path()) {
        missing.push_back(p);
        if (p == p.parent_path())
            break;
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        if (fs::create_directory(*it, ec))
            created.push_back(*it);
        if (ec) {
            error = "Failed to create " + it->string() + ": " + ec.message();
            return false;
        }
    }
    return true;
}

#ifndef _WIN32
int& exclusive_rename_fault_for_testing() {
    static int fault = 0;
    return fault;
}

// The platform's atomic no-replace rename, exactly as it reports its result.
// A test can make it report `fault` as a real unsupported kernel or
// filesystem would, so the handling below is the code under test.
int exclusive_rename_primitive(const fs::path& from, const fs::path& to) {
    if (exclusive_rename_fault_for_testing() != 0) {
        errno = exclusive_rename_fault_for_testing();
        return -1;
    }
#if defined(__APPLE__)
    return ::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL);
#elif defined(__linux__) && defined(SYS_renameat2)
    // renameat2 through syscall(2), so an older C library without the wrapper
    // still reaches it. 1 is RENAME_NOREPLACE.
    return ::syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), 1u) == 0 ? 0 : -1;
#else
    (void)from;
    (void)to;
    errno = ENOSYS;
    return -1;
#endif
}

// Moves `from` to `to` only when `to` does not exist, atomically. A plain
// rename(2) of a directory onto an existing empty directory silently replaces
// it, and a check followed by a rename can be raced, so where the kernel or
// filesystem reports no atomic no-replace rename (ENOSYS, EINVAL, ENOTSUP)
// this fails closed with ENOTSUP and never falls back.
int rename_exclusive(const fs::path& from, const fs::path& to) {
    if (exclusive_rename_primitive(from, to) == 0)
        return 0;
    if (errno == ENOSYS || errno == EINVAL || errno == ENOTSUP)
        errno = ENOTSUP;
    return -1;
}
#endif

} // namespace

namespace {
bool& index_write_fault() {
    static bool fault = false;
    return fault;
}
} // namespace

void set_content_index_write_fault_for_testing(bool fault) {
    index_write_fault() = fault;
}

bool content_index_write_fault_for_testing() {
    return index_write_fault();
}

void set_content_exclusive_rename_fault_for_testing(int fault) {
#ifndef _WIN32
    exclusive_rename_fault_for_testing() = fault;
#else
    (void)fault;
#endif
}

ContentStage::~ContentStage() {
    std::error_code ec;
    if (!stage_.empty())
        fs::remove_all(stage_, ec);
    // Deepest first; fs::remove leaves a directory that is not empty, so a
    // directory a published pack still lives in is kept, and one the pack was
    // removed from again (a failed index write) goes.
    auto created = created_;
    std::stable_sort(created.begin(), created.end(), [](const fs::path& a, const fs::path& b) {
        return std::distance(a.begin(), a.end()) > std::distance(b.begin(), b.end());
    });
    for (const auto& dir : created)
        fs::remove(dir, ec);
}

bool ContentStage::create(const fs::path& plugin_root, std::string& error) {
    const auto parent = plugin_root / kContentStagingDirName;
    if (!create_tracked(plugin_root, created_, error))
        return false;
#ifndef _WIN32
    // The staging directory is private to its owner: created 0700 here, and
    // when it already exists it must be a real directory owned by this user
    // with no group or other write bit, or another principal could rename or
    // replace a stage inside it. Its ancestors are not checked.
    if (::mkdir(parent.c_str(), 0700) == 0) {
        created_.push_back(parent);
    } else if (errno != EEXIST) {
        error =
            "Failed to create " + parent.string() + ": " + std::generic_category().message(errno);
        return false;
    }
    struct stat st{};
    if (::lstat(parent.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() ||
        (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        error = "Refusing content staging directory " + parent.string() +
                ": it must be a directory owned by this user with no group or other write "
                "permission";
        return false;
    }
    std::string pattern = (parent / "stage-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
        error = "Failed to create a content stage in " + parent.string() + ": " +
                std::generic_category().message(errno);
        return false;
    }
    stage_ = pattern;
#else
    // LCOV_EXCL_START
    // Windows: no owner-only ACL is applied (tracked by the PARKED/windows
    // follow-up); the stage is created exclusively under a fresh name.
    std::error_code ec;
    if (fs::create_directory(parent, ec))
        created_.push_back(parent);
    if (ec) {
        error = "Failed to create " + parent.string() + ": " + ec.message();
        return false;
    }
    for (int attempt = 0; attempt < 100 && stage_.empty(); ++attempt) {
        const auto candidate =
            parent / ("stage-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                      "-" + std::to_string(attempt));
        if (fs::create_directory(candidate, ec))
            stage_ = candidate;
        else if (ec)
            break;
    }
    if (stage_.empty()) {
        error = "Failed to create a content stage in " + parent.string() + ": " + ec.message();
        return false;
    }
    // LCOV_EXCL_STOP
#endif
    // The pack directory is made like any new directory, so the published
    // pack gets the mode the user's umask gives, not mkdtemp's 0700.
    std::error_code pack_ec;
    fs::create_directory(pack_dir(), pack_ec);
    if (pack_ec) {
        error = "Failed to create " + pack_dir().string() + ": " + pack_ec.message();
        return false;
    }
    return true;
}

fs::path ContentStage::pack_dir() const {
    return stage_ / "pack";
}

fs::path ContentStage::snapshot_path(const fs::path& source) const {
    return stage_ / ("source" + source.extension().string());
}

bool ContentStage::publish(const fs::path& dest, std::string& error) {
    std::vector<fs::path> made;
    if (!create_tracked(dest.parent_path(), made, error))
        return false;
    // The stage owns the directories it made for `dest` until it is
    // destroyed: if the caller removes `dest` again (an index write failed),
    // they are removed too, and the data root is left as it was.
    created_.insert(created_.end(), made.begin(), made.end());
    auto fail = [&](std::string why) {
        std::error_code ec;
        for (auto it = made.rbegin(); it != made.rend(); ++it)
            fs::remove(*it, ec);
        error = std::move(why);
        return false;
    };
#ifndef _WIN32
    struct stat stage_st{}, dest_st{};
    if (::stat(stage_.c_str(), &stage_st) != 0 || ::stat(dest.parent_path().c_str(), &dest_st) != 0)
        return fail("Failed to read " + dest.parent_path().string() + ": " +
                    std::generic_category().message(errno));
    if (stage_st.st_dev != dest_st.st_dev)
        return fail("Refusing to publish content across volumes: the stage and " +
                    dest.parent_path().string() + " are on different devices");
    if (rename_exclusive(pack_dir(), dest) != 0) {
        if (errno == ENOTSUP)
            return fail("This filesystem can't publish content atomically (it has no "
                        "no-replace rename), so nothing was installed at " +
                        dest.string());
        return fail("Failed to move the staged content into " + dest.string() + ": " +
                    std::generic_category().message(errno));
    }
#else
    // LCOV_EXCL_START
    std::error_code ec;
    if (fs::exists(fs::symlink_status(dest, ec)))
        return fail("Refusing to publish content over existing " + dest.string());
    fs::rename(pack_dir(), dest, ec);
    if (ec)
        return fail("Failed to move the staged content into " + dest.string() + ": " +
                    ec.message());
    // LCOV_EXCL_STOP
#endif
    return true;
}

} // namespace pulp::state
