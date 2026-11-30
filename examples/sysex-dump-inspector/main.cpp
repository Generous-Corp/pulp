#include <pulp/midi/device.hpp>
#include <pulp/midi/sysex_dump.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#else
#if defined(__APPLE__)
#include <sys/acl.h>
#include <sys/mount.h>
#elif defined(__linux__)
#include <linux/magic.h>
#include <sys/vfs.h>
#endif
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

using InputFile = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

InputFile open_dump(const fs::path& path) {
    InputFile input(nullptr, &std::fclose);
    // A preliminary check avoids opening a known device. The handle check
    // below covers a path that changes between the check and the open.
    std::error_code error;
    if (!fs::is_regular_file(path, error))
        return input;
#ifdef _WIN32
    input.reset(::_wfopen(path.c_str(), L"rb"));
    struct _stat64 status{};
    if (input && (::_fstat64(::_fileno(input.get()), &status) != 0 ||
                  (status.st_mode & _S_IFMT) != _S_IFREG))
        input.reset();
#else
    // A FIFO must not block while the opened descriptor is checked.
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0) {
        struct stat status{};
        if (::fstat(fd, &status) == 0 && S_ISREG(status.st_mode))
            input.reset(::fdopen(fd, "rb"));
        if (!input)
            ::close(fd);
    }
#endif
    return input;
}

std::optional<SysexDumpView> load_dump(const char* path, std::string_view source,
                                       std::vector<std::uint8_t>& bytes) {
    const auto input_error = [source](const char* reason) {
        if (!source.empty())
            std::cerr << source << ": ";
        std::cerr << reason << '\n';
    };

    const auto input = open_dump(path);
    if (!input) {
        input_error("input must be a readable regular file");
        return std::nullopt;
    }

    std::array<std::uint8_t, 8192> chunk{};
    while (const auto count = std::fread(chunk.data(), 1, chunk.size(), input.get())) {
        if (count > kLimits.max_file_bytes - bytes.size()) {
            invalid(source, kLimits.max_file_bytes, "file exceeds byte limit");
            return std::nullopt;
        }
        bytes.insert(bytes.end(), chunk.data(), chunk.data() + count);
    }
    if (std::ferror(input.get()) != 0) {
        invalid(source, bytes.size(), "could not read input");
        return std::nullopt;
    }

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

class FileDescriptor {
  public:
    explicit FileDescriptor(int fd) : fd_(fd) {}
    ~FileDescriptor() {
        if (fd_ >= 0)
            ::close(fd_);
    }

    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;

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

const char* extraction_filesystem_error(int parent_fd) {
#if defined(__APPLE__) || defined(__linux__)
    struct statfs filesystem{};
    if (::fstatfs(parent_fd, &filesystem) != 0)
        return "could not check the extraction destination filesystem";
#endif
#if defined(__APPLE__)
    if ((filesystem.f_flags & MNT_IGNORE_OWNERSHIP) != 0)
        return "extraction requires a destination filesystem that enforces ownership";
    const std::string_view type(filesystem.f_fstypename);
    // Darwin can report HFS's stored _unknown owner as the caller even with ownership enabled.
    if (type == "hfs")
        return "extraction requires a destination outside HFS volumes";
    if (type == "apfs" && (filesystem.f_flags & MNT_LOCAL) != 0)
        return nullptr;
#elif defined(__linux__)
    // Limit anonymous staging to local filesystems with POSIX ACL and mode semantics.
    switch (static_cast<unsigned long>(filesystem.f_type)) {
    case EXT4_SUPER_MAGIC:
    case XFS_SUPER_MAGIC:
    case BTRFS_SUPER_MAGIC:
    case TMPFS_MAGIC:
        return nullptr;
    }
#else
    (void)parent_fd;
#endif
    return "extraction requires a supported local destination filesystem";
}

const char* publication_error(int error) {
    if (error == EOPNOTSUPP || error == ENOTSUP || error == EXDEV || error == ENOSYS ||
        error == EPERM)
        return "output filesystem or permissions prevent atomic hard-link publication";
    return "could not publish the extracted frame without replacing the destination";
}

#if defined(__linux__)
int write_anonymous_frame(int parent_fd, const char* name, std::span<const std::uint8_t> bytes) {
    const FileDescriptor output(::openat(parent_fd, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600));
    if (output.get() < 0) {
        std::cerr
            << "could not create an anonymous extraction file on the destination filesystem\n";
        return 1;
    }

    while (!bytes.empty()) {
        const auto written = ::write(output.get(), bytes.data(), bytes.size());
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0) {
            std::cerr << "could not write the extracted frame\n";
            return 1;
        }
        bytes = bytes.subspan(static_cast<std::size_t>(written));
    }
    // Surface deferred write failures while the file still has no name.
    while (::fdatasync(output.get()) != 0) {
        if (errno != EINTR) {
            std::cerr << "could not write the extracted frame\n";
            return 1;
        }
    }

    // Procfs lets an unprivileged process publish the anonymous inode by descriptor.
    const FileDescriptor proc(
        ::open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct statfs proc_filesystem{};
    struct stat output_status{}, proc_status{};
    const auto output_fd = std::to_string(output.get());
    if (proc.get() < 0 || ::fstatfs(proc.get(), &proc_filesystem) != 0 ||
        proc_filesystem.f_type != PROC_SUPER_MAGIC || ::fstat(output.get(), &output_status) != 0 ||
        output_status.st_nlink != 0 ||
        ::fstatat(proc.get(), output_fd.c_str(), &proc_status, 0) != 0 ||
        output_status.st_dev != proc_status.st_dev || output_status.st_ino != proc_status.st_ino) {
        std::cerr << "could not verify the extraction file through /proc/self/fd\n";
        return 1;
    }
    if (::linkat(proc.get(), output_fd.c_str(), parent_fd, name, AT_SYMLINK_FOLLOW) != 0) {
        std::cerr << publication_error(errno) << '\n';
        return 1;
    }
    return 0;
}
#endif

int write_frame(const fs::path& destination, std::span<const std::uint8_t> bytes) {
    const auto parent = destination.has_parent_path() ? destination.parent_path() : fs::path(".");
    const auto name = destination.filename();
    if (name.empty() || name == "." || name == "..") {
        std::cerr << "output must name a new file\n";
        return 1;
    }
    const FileDescriptor directory(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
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
    if (const auto* error = extraction_filesystem_error(parent_fd)) {
        std::cerr << error << '\n';
        return 1;
    }
    if (status.st_uid != ::geteuid() || (status.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        std::cerr << "extraction requires a destination directory owned and writable only by you\n";
        return 1;
    }

#if defined(__APPLE__)
    if (!safe_acl) {
        std::cerr << "extraction cannot safely stage files under the destination directory ACL\n";
        return 1;
    }
#endif

#if defined(__linux__)
    return write_anonymous_frame(parent_fd, name.c_str(), bytes);
#else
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
    } else {
        failure = publication_error(errno);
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
#endif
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

#ifndef _WIN32

// ALSA delivers wire frames, including BLE delivery through its port registry.
#if defined(PULP_SYSEX_TEST_FRAMED_INPUT) ||                                                       \
    (defined(__linux__) && !defined(PULP_SYSEX_TEST_PAYLOAD_INPUT))
constexpr std::size_t kFramingBytes = 0;
#else
constexpr std::size_t kFramingBytes = 2;
#endif

using CaptureClock = std::chrono::steady_clock;

struct CaptureState {
    enum class Status { kWaiting, kCopying, kReady, kOverflow, kClosed };

    static_assert(std::atomic<Status>::is_always_lock_free);

    void receive(std::span<const std::uint8_t> bytes) {
        auto expected = Status::kWaiting;
        // The claim only grants exclusive access to the slot.
        if (!status.compare_exchange_strong(expected, Status::kCopying, std::memory_order_relaxed))
            return;
        delivered_at = CaptureClock::now();

        auto result = Status::kOverflow;
        if (bytes.size() <= frame.size() - kFramingBytes) {
            std::ranges::copy(bytes, frame.begin() + kFramingBytes / 2);
            size = bytes.size() + kFramingBytes;
            result = Status::kReady;
        }

        expected = Status::kCopying;
        // Publish the copied bytes unless the control thread has sealed the slot.
        status.compare_exchange_strong(expected, result, std::memory_order_release,
                                       std::memory_order_relaxed);
    }

    std::atomic<Status> status{Status::kWaiting};
    std::array<std::uint8_t, kLimits.max_frame_bytes> frame{};
    CaptureClock::time_point delivered_at;
    std::size_t size = 0;
};

int capture(const char* port_id, const char* destination, std::chrono::milliseconds timeout) {
    const std::string_view requested_id(port_id != nullptr ? port_id : "");
    if (requested_id.empty() || requested_id == "0") {
        std::cerr << "input port selector is ambiguous or unavailable: " << requested_id << '\n';
        return 1;
    }
    auto system = pulp::midi::create_midi_system();
    if (!system) {
        std::cerr << "no MIDI system on this platform\n";
        return 1;
    }
    const auto ports = system->enumerate_inputs();
    const auto total_matches = std::count_if(
        ports.begin(), ports.end(), [&](const auto& port) { return port.id == requested_id; });
    if (total_matches != 1) {
        std::cerr << "input port selector is ambiguous: " << requested_id << '\n';
        return 1;
    }
    const auto online_matches = std::count_if(ports.begin(), ports.end(), [&](const auto& port) {
        return port.id == requested_id && port.online;
    });
    if (online_matches == 0) {
        std::cerr << "input port is not an online source: " << port_id << '\n';
        return 1;
    }

    auto input = system->create_input();
    if (!input) {
        std::cerr << "MIDI input is unavailable\n";
        return 1;
    }
    // Backends may retain a callback after close(), so the slot owns its lifetime.
    const auto state = std::make_shared<CaptureState>();
    input->set_sysex_callback(
        [state](const std::vector<std::uint8_t>& bytes, double) { state->receive(bytes); });
    if (!input->open(port_id, {})) {
        // A failed open can still leave a backend-held callback.
        state->status.exchange(CaptureState::Status::kClosed, std::memory_order_relaxed);
        input->close();
        std::cerr << "could not open input port\n";
        return 1;
    }
    const auto deadline = CaptureClock::now() + timeout;

    using Status = CaptureState::Status;
    bool disconnected = false;
    while (true) {
        // The loop only observes readiness. The exchange below acquires the bytes.
        const auto status = state->status.load(std::memory_order_relaxed);
        if (status == Status::kReady || status == Status::kOverflow)
            break;
        if (!input->is_open()) {
            disconnected = true;
            break;
        }
        const auto now = CaptureClock::now();
        if (now >= deadline)
            break;
        std::this_thread::sleep_until(std::min(deadline, now + std::chrono::milliseconds(10)));
    }

    // Taking a ready slot synchronizes with its producer. A still-running copy
    // cannot publish after this exchange, and its bytes will never be read.
    const auto result = state->status.exchange(Status::kClosed, std::memory_order_acquire);
    input->close();
    if ((result != Status::kReady && result != Status::kOverflow) ||
        state->delivered_at >= deadline) {
        std::cerr << (disconnected ? "input port disconnected before one complete SysEx message\n"
                                   : "timed out waiting for one complete SysEx message\n");
        return 1;
    }
    if (result == Status::kOverflow) {
        std::cerr << "received SysEx message exceeds the frame limit\n";
        return 1;
    }

    if constexpr (kFramingBytes != 0) {
        state->frame[0] = 0xF0;
        state->frame[state->size - 1] = 0xF7;
    }
    const auto frame = std::span(state->frame).first(state->size);
    const auto parsed = SysexDumpView::parse(frame, kLimits);
    if (!parsed || parsed.value().frame_count() != 1) {
        std::cerr << "received malformed SysEx frame\n";
        return 1;
    }
    return write_frame(destination, frame);
}

#endif

} // namespace

int main(int argc, char** argv) {
    try {
        const auto command = argc > 1 ? std::string_view(argv[1]) : std::string_view{};
#ifndef _WIN32
        if (command == "--extract" || command == "--capture") {
            // Diagnostics and failed writes must return through normal cleanup.
            if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR)
                return 1;
#if defined(SIGXFSZ)
            if (std::signal(SIGXFSZ, SIG_IGN) == SIG_ERR) {
                std::cerr << "could not set up write error handling\n";
                return 1;
            }
#endif
        }
#endif
        if (argc == 2 && command != "--compare" && command != "--extract" && command != "--capture")
            return inspect(argv[1]);
        if (argc == 4 && command == "--compare")
            return compare(argv[2], argv[3]);
        if (argc == 5 && command == "--extract") {
            const std::string_view argument(argv[3]);
            std::size_t ordinal = 0;
            const auto end = argument.data() + argument.size();
            const auto result = std::from_chars(argument.data(), end, ordinal);
            if (result.ec == std::errc{} && result.ptr == end && ordinal != 0)
                return extract(argv[2], ordinal, argv[4]);
            std::cerr << "frame must be a positive decimal number\n";
            return 2;
        }
        if ((argc == 4 || argc == 5) && command == "--capture") {
            [[maybe_unused]] std::chrono::milliseconds timeout(30000);
            if (argc == 5) {
                const std::string_view argument(argv[4]);
                long long value = 0;
                const auto end = argument.data() + argument.size();
                const auto result = std::from_chars(argument.data(), end, value);
                if (result.ec != std::errc{} || result.ptr != end || value <= 0 ||
                    value > 3600000) {
                    std::cerr << "capture timeout must be 1..3600000 milliseconds\n";
                    return 2;
                }
                timeout = std::chrono::milliseconds(value);
            }
#ifdef _WIN32
            std::cerr
                << "SysEx capture requires POSIX file publication and is unavailable on Windows\n";
            return 1;
#else
            return capture(argv[2], argv[3], timeout);
#endif
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cerr << "usage: pulp-sysex-inspect <dump.syx>\n"
                 "       pulp-sysex-inspect --compare <left.syx> <right.syx>\n"
                 "       pulp-sysex-inspect --extract <dump.syx> <frame> <output.syx>\n"
                 "       pulp-sysex-inspect --capture <input-id> <output.syx> [timeout-ms]\n";
    return 2;
}
