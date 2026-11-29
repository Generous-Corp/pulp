#include <pulp/midi/sysex_dump.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <csignal>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#if defined(__APPLE__)
#include <sys/acl.h>
#include <sys/mount.h>
#elif defined(__linux__)
#include <linux/magic.h>
#include <sys/vfs.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using pulp::midi::SysexDumpFrame;
using pulp::midi::SysexDumpView;

constexpr pulp::midi::SysexDumpLimits kLimits;

struct Frame {
    std::size_t offset;
    std::size_t bytes;
    std::uint32_t id;
    unsigned id_digits;
};

Frame describe_frame(std::size_t offset, std::span<const std::uint8_t> data) {
    Frame frame{offset, data.size(), 0, 0};
    if (data.size() < 3)
        return frame;
    if (data[1] != 0) {
        frame.id = data[1];
        frame.id_digits = 2;
    } else if (data.size() >= 5) {
        frame.id = (std::uint32_t{data[2]} << 8) | data[3];
        frame.id_digits = 6;
    }
    return frame;
}

void invalid(std::string_view source, std::size_t offset, const char* reason) {
    if (!source.empty())
        std::cerr << source << ": ";
    std::cerr << "offset " << offset << ": " << reason << '\n';
}

const char* describe_error(pulp::midi::SysexDumpError code) {
    using enum pulp::midi::SysexDumpError;
    switch (code) {
    case kEmpty:
        return "file contains no SysEx frames";
    case kExpectedStart:
        return "expected SysEx start (F0)";
    case kUnexpectedStatus:
        return "expected a 7-bit payload byte or SysEx end (F7)";
    case kUnterminatedFrame:
        return "unexpected end of file inside SysEx frame";
    case kFileLimit:
        return "file exceeds byte limit";
    case kFrameLimit:
        return "SysEx frame exceeds byte limit";
    case kFrameCountLimit:
        return "too many SysEx frames";
    }
    return "invalid SysEx dump";
}

std::optional<SysexDumpView> load_dump(const char* path, std::string_view source,
                                       std::vector<std::uint8_t>& bytes) {
    const auto input_error = [source](const char* reason) {
        if (!source.empty())
            std::cerr << source << ": ";
        std::cerr << reason << '\n';
    };

    std::array<char, 8192> chunk{};
#ifndef _WIN32
    // Reject FIFOs and devices before opening them, since an open can wake a writer or change
    // modem lines. Then open without blocking and validate the handle that will be read, which
    // catches a replacement between the two steps.
    std::error_code type_error;
    if (!fs::is_regular_file(path, type_error)) {
        input_error("input must be a readable regular file");
        return std::nullopt;
    }
    const int input = ::open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (input < 0) {
        input_error("could not open input");
        return std::nullopt;
    }
    struct InputGuard {
        int fd;
        ~InputGuard() {
            ::close(fd);
        }
    } guard{input};
    struct stat input_status{};
    if (::fstat(input, &input_status) != 0 || !S_ISREG(input_status.st_mode)) {
        input_error("input must be a readable regular file");
        return std::nullopt;
    }
    for (;;) {
        const auto count = ::read(input, chunk.data(), chunk.size());
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            invalid(source, bytes.size(), "could not read input");
            return std::nullopt;
        }
        if (count == 0)
            break;
        if (static_cast<std::size_t>(count) > kLimits.max_file_bytes - bytes.size()) {
            invalid(source, kLimits.max_file_bytes, "file exceeds byte limit");
            return std::nullopt;
        }
        bytes.insert(bytes.end(), chunk.data(), chunk.data() + count);
    }
#else
    std::error_code error;
    if (!fs::is_regular_file(path, error)) {
        input_error("input must be a readable regular file");
        return std::nullopt;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        input_error("could not open input");
        return std::nullopt;
    }
    while (input.read(chunk.data(), chunk.size()) || input.gcount() != 0) {
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count > kLimits.max_file_bytes - bytes.size()) {
            invalid(source, kLimits.max_file_bytes, "file exceeds byte limit");
            return std::nullopt;
        }
        bytes.insert(bytes.end(), chunk.data(), chunk.data() + count);
    }
    if (input.bad() || !input.eof()) {
        invalid(source, bytes.size(), "could not read input");
        return std::nullopt;
    }
#endif

    const auto dump = SysexDumpView::parse(bytes, kLimits);
    if (!dump) {
        invalid(source, dump.error().offset, describe_error(dump.error().code));
        return std::nullopt;
    }
    return dump.value();
}

bool finish_report() {
    if (std::cout.flush())
        return true;
    std::cerr << "could not write the report\n";
    return false;
}

int inspect(const char* path) {
    std::vector<std::uint8_t> bytes;
    const auto dump = load_dump(path, {}, bytes);
    if (!dump)
        return 1;

    constexpr char kHex[] = "0123456789ABCDEF";
    std::cout << "frame\toffset\tframe_bytes\tpayload_bytes\tsysex_id\n";
    std::size_t ordinal = 0;
    dump->for_each_frame([&](SysexDumpFrame bytes_frame) {
        const auto frame = describe_frame(bytes_frame.offset, bytes_frame.bytes);
        std::cout << ++ordinal << '\t' << frame.offset << '\t' << frame.bytes << '\t'
                  << frame.bytes - 2 << '\t';
        if (frame.id_digits == 0)
            std::cout << '-';
        for (unsigned digit = frame.id_digits; digit > 0; --digit)
            std::cout << kHex[(frame.id >> (4 * (digit - 1))) & 0xf];
        std::cout << '\n';
    });
    return finish_report() ? 0 : 1;
}

int compare(const char* left_path, const char* right_path) {
    std::vector<std::uint8_t> left_bytes;
    std::vector<std::uint8_t> right_bytes;
    const auto left = load_dump(left_path, "left", left_bytes);
    if (!left)
        return 1;
    const auto right = load_dump(right_path, "right", right_bytes);
    if (!right)
        return 1;

    std::vector<SysexDumpFrame> right_frames;
    right_frames.reserve(right->frame_count());
    right->for_each_frame([&](SysexDumpFrame frame) { right_frames.push_back(frame); });

    std::cout << "frame\tstatus\tleft_offset\tright_offset\tfirst_differing_byte\n";
    std::size_t index = 0;
    bool different = false;
    left->for_each_frame([&](SysexDumpFrame frame) {
        if (index >= right_frames.size()) {
            std::cout << index + 1 << "\tleft-only\t" << frame.offset << "\t-\t-\n";
            different = true;
        } else {
            const auto other = right_frames[index];
            const auto [left_byte, right_byte] = std::mismatch(
                frame.bytes.begin(), frame.bytes.end(), other.bytes.begin(), other.bytes.end());
            if (left_byte != frame.bytes.end() || right_byte != other.bytes.end()) {
                std::cout << index + 1 << "\tchanged\t" << frame.offset << '\t' << other.offset
                          << '\t' << left_byte - frame.bytes.begin() << '\n';
                different = true;
            }
        }
        ++index;
    });
    for (; index < right_frames.size(); ++index) {
        std::cout << index + 1 << "\tright-only\t-\t" << right_frames[index].offset << "\t-\n";
        different = true;
    }
    if (!finish_report())
        return 1;
    return different ? 3 : 0;
}

#ifndef _WIN32

class DirectoryHandle {
  public:
    explicit DirectoryHandle(const fs::path& path)
        : fd_(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {}
    ~DirectoryHandle() {
        if (fd_ >= 0)
            ::close(fd_);
    }

    DirectoryHandle(const DirectoryHandle&) = delete;
    DirectoryHandle& operator=(const DirectoryHandle&) = delete;

    int get() const {
        return fd_;
    }

  private:
    int fd_;
};

#if defined(__APPLE__)
bool is_safe_extraction_acl(acl_t acl) {
    bool safe = true;
    acl_entry_t entry = nullptr;
    int result = ::acl_get_entry(acl, ACL_FIRST_ENTRY, &entry);
    for (; result == 0 && safe; result = ::acl_get_entry(acl, ACL_NEXT_ENTRY, &entry)) {
        acl_tag_t tag = ACL_UNDEFINED_TAG;
        if (::acl_get_tag_type(entry, &tag) != 0 ||
            (tag != ACL_EXTENDED_ALLOW && tag != ACL_EXTENDED_DENY)) {
            safe = false;
            break;
        }
        if (tag == ACL_EXTENDED_DENY)
            continue;

        acl_flagset_t flags = nullptr;
        acl_permset_mask_t mask = 0;
        if (::acl_get_flagset_np(entry, &flags) != 0 ||
            ::acl_get_permset_mask_np(entry, &mask) != 0) {
            safe = false;
            break;
        }
        const int only_inherit = ::acl_get_flag_np(flags, ACL_ENTRY_ONLY_INHERIT);
        const int file_inherit = ::acl_get_flag_np(flags, ACL_ENTRY_FILE_INHERIT);
        constexpr acl_permset_mask_t parent_write = ACL_ADD_FILE | ACL_ADD_SUBDIRECTORY |
                                                    ACL_DELETE_CHILD | ACL_DELETE |
                                                    ACL_WRITE_SECURITY | ACL_CHANGE_OWNER;
        // A file-inheritable allow can grant access to the 0600 staging file at birth.
        safe = only_inherit >= 0 && file_inherit >= 0 &&
               (only_inherit != 0 || (mask & parent_write) == 0) &&
               (file_inherit == 0 || mask == 0);
    }
    if (result < 0 && errno != EINVAL)
        safe = false;
    return safe;
}

bool read_extraction_status(int parent_fd, struct stat& status, bool& safe_acl) {
    const filesec_t security = ::filesec_init();
    if (security == nullptr)
        return false;

    // Take ownership, mode and ACL from the same descriptor observation.
    const bool read = ::fstatx_np(parent_fd, &status, security) == 0;
    if (read) {
        acl_t acl = nullptr;
        if (::filesec_get_property(security, FILESEC_ACL, &acl) == 0) {
            safe_acl = acl != nullptr && is_safe_extraction_acl(acl);
            if (acl != nullptr)
                ::acl_free(acl);
        } else {
            // Darwin leaves FILESEC_ACL unset when the object has no ACL.
            safe_acl = errno == ENOENT;
        }
    }
    ::filesec_free(security);
    return read;
}
#endif

int write_frame(const fs::path& destination, std::span<const std::uint8_t> bytes) {
    const auto parent = destination.has_parent_path() ? destination.parent_path() : fs::path(".");
    const auto name = destination.filename();
    if (name.empty() || name == "." || name == "..") {
        std::cerr << "output must name a new file\n";
        return 1;
    }
    const DirectoryHandle directory(parent);
    const int parent_fd = directory.get();
    struct stat status{};
#if defined(__APPLE__)
    bool safe_acl = false;
    if (parent_fd < 0 || !read_extraction_status(parent_fd, status, safe_acl)) {
#else
    if (parent_fd < 0 || ::fstat(parent_fd, &status) != 0) {
#endif
        std::cerr << "could not open the extraction destination directory\n";
        return 1;
    }
    if (status.st_uid != ::geteuid() || (status.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        std::cerr << "extraction requires a destination directory owned and writable only by you\n";
        return 1;
    }

#if defined(__APPLE__)
    struct statfs filesystem{};
    if (::fstatfs(parent_fd, &filesystem) != 0) {
        std::cerr << "could not check ownership on the extraction destination filesystem\n";
        return 1;
    }
    if ((filesystem.f_flags & MNT_IGNORE_OWNERSHIP) != 0) {
        std::cerr << "extraction requires a destination filesystem that enforces ownership\n";
        return 1;
    }
    // Darwin can report HFS's stored _unknown owner as the caller even with ownership enabled.
    if (std::string_view(filesystem.f_fstypename) == "hfs") {
        std::cerr << "extraction requires a destination outside HFS volumes\n";
        return 1;
    }
    // Network and FUSE volumes can report owner-only metadata they do not enforce locally.
    if (std::string_view(filesystem.f_fstypename) != "apfs") {
        std::cerr << "extraction requires a destination on a local APFS volume\n";
        return 1;
    }
    if (!safe_acl) {
        std::cerr << "extraction cannot safely stage files under the destination directory ACL\n";
        return 1;
    }
#elif defined(__linux__)
    // Mode bits only prove who can change entries on a filesystem that enforces them locally.
    // Network and FUSE mounts can report owner-only modes while allowing other users in.
    struct statfs filesystem{};
    if (::fstatfs(parent_fd, &filesystem) != 0) {
        std::cerr << "could not check the extraction destination filesystem\n";
        return 1;
    }
    const auto type = static_cast<unsigned long>(filesystem.f_type);
    if (type != EXT4_SUPER_MAGIC && type != XFS_SUPER_MAGIC && type != BTRFS_SUPER_MAGIC &&
        type != TMPFS_MAGIC) {
        std::cerr << "extraction requires a destination on a local ext4, xfs, btrfs or tmpfs "
                     "filesystem whose permissions can be verified\n";
        return 1;
    }
#else
{
    std::cerr << "extraction requires a destination whose permissions can be verified, "
                 "which this platform cannot do\n";
    return 1;
}
#endif

    std::random_device random;
    const auto staged = ".pulp-sysex-" + std::to_string(random()) + "-" + std::to_string(random());
    const int fd = ::openat(parent_fd, staged.c_str(),
                            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        std::cerr << "could not create a private extraction staging file\n";
        return 1;
    }

    bool written = false;
    if (auto* output = ::fdopen(fd, "wb")) {
        const auto size = std::fwrite(bytes.data(), 1, bytes.size(), output);
        written = std::fclose(output) == 0 && size == bytes.size();
    } else {
        ::close(fd);
    }

    bool published = false;
    const char* failure = nullptr;
    if (!written) {
        failure = "could not write the extracted frame";
    } else if (::linkat(parent_fd, staged.c_str(), parent_fd, name.c_str(), 0) == 0) {
        published = true;
    } else if (errno == EOPNOTSUPP || errno == ENOTSUP || errno == EXDEV || errno == ENOSYS ||
               errno == EPERM) {
        failure = "output filesystem or permissions prevent atomic hard-link publication";
    } else {
        failure = "could not publish the extracted frame without replacing the destination";
    }

    const bool removed_staging = ::unlinkat(parent_fd, staged.c_str(), 0) == 0;
    if (failure != nullptr)
        std::cerr << failure << '\n';
    if (!removed_staging) {
        std::cerr << (published ? "output was published" : "output was not published")
                  << ". Could not remove staging file " << staged << '\n';
        return published ? 4 : 1;
    }
    return published ? 0 : 1;
}

#else

int write_frame(const fs::path&, std::span<const std::uint8_t>) {
    std::cerr << "frame extraction requires a POSIX filesystem and is unavailable on Windows\n";
    return 1;
}

#endif

int extract(const char* input_path, std::size_t ordinal, const char* destination) {
    std::vector<std::uint8_t> bytes;
    const auto dump = load_dump(input_path, {}, bytes);
    if (!dump)
        return 1;
    if (ordinal > dump->frame_count()) {
        std::cerr << "frame " << ordinal << " is outside the dump (" << dump->frame_count()
                  << " frames)\n";
        return 1;
    }

    std::size_t index = 0;
    std::span<const std::uint8_t> selected;
    dump->for_each_frame([&](SysexDumpFrame frame) {
        if (++index == ordinal)
            selected = frame.bytes;
    });
    return write_frame(destination, selected);
}

} // namespace

int main(int argc, char** argv) {
    try {
        const auto command = argc > 1 ? std::string_view(argv[1]) : std::string_view{};
#ifndef _WIN32
        // A closed diagnostics pipe must not change the extraction result or usage status.
        if (command == "--extract" && std::signal(SIGPIPE, SIG_IGN) == SIG_ERR)
            return 1;
#endif
        if (argc == 2 && command != "--compare" && command != "--extract")
            return inspect(argv[1]);
        if (argc == 4 && command == "--compare")
            return compare(argv[2], argv[3]);
        if (argc == 5 && command == "--extract") {
#if !defined(_WIN32) && defined(SIGXFSZ)
            // A failed write still needs to remove the staging file.
            if (std::signal(SIGXFSZ, SIG_IGN) == SIG_ERR) {
                std::cerr << "could not set up extraction write error handling\n";
                return 1;
            }
#endif
            const std::string_view argument(argv[3]);
            std::size_t ordinal = 0;
            const auto end = argument.data() + argument.size();
            const auto result = std::from_chars(argument.data(), end, ordinal);
            if (result.ec == std::errc{} && result.ptr == end && ordinal != 0)
                return extract(argv[2], ordinal, argv[4]);
            std::cerr << "frame must be a positive decimal number\n";
            return 2;
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cerr << "usage: pulp-sysex-inspect <dump.syx>\n"
                 "       pulp-sysex-inspect --compare <left.syx> <right.syx>\n"
                 "       pulp-sysex-inspect --extract <dump.syx> <frame> <output.syx>\n";
    return 2;
}
