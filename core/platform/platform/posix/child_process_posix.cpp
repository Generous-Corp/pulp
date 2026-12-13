// SPDX-License-Identifier: MIT
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <pulp/platform/child_process.hpp>

#ifndef _WIN32

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#ifndef __ANDROID__
#include <spawn.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#include <sys/sysctl.h>
#endif
#endif
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__GLIBC__)
#include <features.h>
#if __GLIBC_PREREQ(2, 34)
#define PULP_HAS_POSIX_SPAWN_CLOSEFROM 1
#endif
#endif

extern char** environ;

namespace pulp::platform {

namespace {

bool move_descriptor_out_of_standard_range(int& descriptor) {
    if (descriptor < 0 || descriptor > STDERR_FILENO)
        return descriptor >= 0;
    const auto replacement = ::fcntl(descriptor, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (replacement < 0)
        return false;
    ::close(descriptor);
    descriptor = replacement;
    return true;
}

struct Pipe {
    int fd[2] = {-1, -1};
    bool create() {
        if (pipe(fd) != 0) return false;
        if (!move_descriptor_out_of_standard_range(fd[0]) ||
            !move_descriptor_out_of_standard_range(fd[1])) {
            close_all();
            return false;
        }
        fcntl(fd[0], F_SETFL, O_NONBLOCK);
        return true;
    }
    void close_write() { if (fd[1] >= 0) { close(fd[1]); fd[1] = -1; } }
    void close_read()  { if (fd[0] >= 0) { close(fd[0]); fd[0] = -1; } }
    void close_all()   { close_read(); close_write(); }
    int read_end() const { return fd[0]; }
    int write_end() const { return fd[1]; }
};

struct InputChannel {
    int parent = -1;
    int child = -1;

    bool create() {
        int pair[2] = {-1, -1};
#if defined(SOCK_CLOEXEC)
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
            return false;
#else
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
            return false;
        for (const auto descriptor : pair) {
            const auto flags = ::fcntl(descriptor, F_GETFD);
            if (flags < 0 || ::fcntl(descriptor, F_SETFD, flags | FD_CLOEXEC) != 0) {
                ::close(pair[0]);
                ::close(pair[1]);
                return false;
            }
        }
#endif
        parent = pair[0];
        child = pair[1];
        if (!move_descriptor_out_of_standard_range(parent) ||
            !move_descriptor_out_of_standard_range(child)) {
            close_all();
            return false;
        }
        const auto status_flags = ::fcntl(parent, F_GETFL);
        if (status_flags < 0 || ::fcntl(parent, F_SETFL, status_flags | O_NONBLOCK) != 0) {
            close_all();
            return false;
        }
        return true;
    }

    void close_parent() {
        if (parent >= 0) {
            ::close(parent);
            parent = -1;
        }
    }
    void close_child() {
        if (child >= 0) {
            ::close(child);
            child = -1;
        }
    }
    int release_parent() {
        const auto result = parent;
        parent = -1;
        return result;
    }
    void close_all() {
        close_parent();
        close_child();
    }
};

bool write_all(int descriptor, std::span<const std::uint8_t> bytes,
               std::chrono::steady_clock::time_point deadline) {
    std::size_t written = 0;
    while (written < bytes.size()) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining <= std::chrono::milliseconds::zero())
            return false;
        pollfd ready{.fd = descriptor, .events = POLLOUT, .revents = 0};
        const auto wait_ms = static_cast<int>(
            std::min<std::int64_t>(remaining.count(), std::numeric_limits<int>::max()));
        const auto polled = ::poll(&ready, 1, wait_ms);
        if (polled < 0 && errno == EINTR)
            continue;
        if (polled <= 0 || (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            return false;
        const auto count = ::send(descriptor, bytes.data() + written, bytes.size() - written,
                                  MSG_NOSIGNAL | MSG_DONTWAIT);
        if (count > 0) {
            written += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        return false;
    }
    return true;
}

void wipe_bytes(std::vector<std::uint8_t>& bytes) noexcept {
    volatile std::uint8_t* cursor = bytes.data();
    for (std::size_t index = 0; index < bytes.size(); ++index)
        cursor[index] = 0;
}

struct SensitiveInputBytes {
    std::vector<std::uint8_t> value;
    ~SensitiveInputBytes() { wipe_bytes(value); }
};

// Read available bytes from a non-blocking fd.
// Appends to full_output (for ProcessResult), and to line_buf (for
// line-by-line callback splitting). The two buffers are independent.
struct DrainResult {
    size_t bytes = 0;
    bool eof = false;
    bool callback_ok = true;
    bool output_limit_exceeded = false;

    operator bool() const noexcept { return callback_ok; }
};

DrainResult drain_pipe(int fd, std::string& full_output, std::string& line_buf,
                       size_t max_bytes,
                       std::function<void(std::string_view)>* line_cb) {
    if (fd < 0) return {};
    char chunk[4096];
    DrainResult result;
    constexpr size_t maximum_bytes_per_drain = 64 * 1024;
    while (true) {
        auto n = read(fd, chunk, sizeof(chunk));
        if (n == 0) {
            result.eof = true;
            break;
        }
        if (n < 0) break;
        auto bytes = static_cast<size_t>(n);
        result.bytes += bytes;
        if (max_bytes > 0 && bytes > max_bytes - std::min(full_output.size(), max_bytes))
            result.output_limit_exceeded = true;
        // Always accumulate into full_output (capped)
        if (full_output.size() < max_bytes)
            full_output.append(chunk, std::min(bytes, max_bytes - full_output.size()));
        // If line callback, also accumulate into line_buf for splitting (capped)
        if (line_cb && *line_cb && line_buf.size() < max_bytes)
            line_buf.append(chunk, std::min(bytes, max_bytes - line_buf.size()));
        // A continuously writing child must not keep us inside this drain loop
        // past the caller's timeout. The next wait iteration resumes draining.
        if (result.output_limit_exceeded && result.bytes >= maximum_bytes_per_drain)
            break;
    }
    // Fire callbacks for complete lines
    if (line_cb && *line_cb && !line_buf.empty()) {
        size_t pos = 0;
        while (pos < line_buf.size()) {
            auto nl = line_buf.find('\n', pos);
            if (nl == std::string::npos) break;
            try {
                (*line_cb)(std::string_view(line_buf).substr(pos, nl - pos));
            } catch (...) {
                *line_cb = {};
                line_buf.clear();
                result.callback_ok = false;
                return result;
            }
            pos = nl + 1;
        }
        if (pos > 0) line_buf.erase(0, pos);
    }
    return result;
}

}  // namespace

struct ChildProcess::Impl {
    mutable std::recursive_mutex mutex;
    pid_t pid = -1;
    // POSIX children are launched in a private process group.  Keeping the
    // group id beside the direct child id lets cancellation and timeout paths
    // clean up descendants without signalling the caller's own group.
    pid_t process_group = -1;
    Pipe stdout_pipe;
    Pipe stderr_pipe;
    InputChannel standard_input;
    ProcessOptions options;
    std::string stdout_full;       // complete captured output for ProcessResult
    std::string stderr_full;
    std::string stdout_lines_buf;  // partial line accumulator for callbacks
    std::string stderr_lines_buf;
    bool started = false;
    bool finished = false;
    mutable int cached_exit_status = -1; // cached by is_running() for wait()
    mutable bool exit_cached = false;
    ProcessResult result;
    bool retained = false;
    bool joined = false;
    pid_t joined_group = -1;
    bool custody_lost = false;
    bool retained_reaped = false;
    bool joined_reaped = false;
    bool retained_term_attempted = false;
    bool retained_term_sent = false;
    bool retained_kill_sent = false;
    std::chrono::steady_clock::time_point retained_term_time;
    std::chrono::steady_clock::time_point retained_kill_time;
    RetainedProcessObservation retained_observation;
    JoinedChildObservation joined_observation;
    bool joined_term_attempted = false;
    bool joined_term_sent = false;
    bool joined_kill_sent = false;
    std::chrono::steady_clock::time_point joined_term_time;
    std::chrono::steady_clock::time_point joined_kill_time;
    std::shared_ptr<Impl> abandoned_reservation;

    RetainedProcessObservation observe_retained_locked();
    RetainedProcessCleanup cleanup_retained(std::chrono::steady_clock::time_point deadline);
    JoinedChildObservation observe_joined_locked();
    JoinedChildCleanup cleanup_joined(std::chrono::steady_clock::time_point deadline);
    void preserve_abandoned_reservation(const std::shared_ptr<Impl>& owner) {
        if ((retained || joined) && started && !finished && owner.use_count() == 1) {
            abandoned_reservation = owner;
            std::fprintf(stderr,
                         "ChildProcess: unresolved custody retained until host exit "
                         "(pid=%d pgid=%d joined=%d); cleanup did not complete\n",
                         pid, process_group, joined ? 1 : 0);
        }
    }
};

namespace {
bool retained_custody_supported() noexcept {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    return true;
#else
    return false;
#endif
}

bool joined_child_supported() noexcept {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    return true;
#else
    return false;
#endif
}

// The retained leader is excluded: its zombie deliberately reserves the PGID.
// A failed or truncated observation never establishes descendant disappearance.
bool retained_group_has_no_descendants(pid_t group, pid_t leader) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    int query[] = {CTL_KERN, KERN_PROC, KERN_PROC_PGRP, group};
    std::size_t bytes = 0;
    if (::sysctl(query, 4, nullptr, &bytes, nullptr, 0) != 0 || bytes > 4096 * sizeof(kinfo_proc))
        return false;
    try {
        std::vector<kinfo_proc> processes(bytes / sizeof(kinfo_proc) + 1);
        bytes = processes.size() * sizeof(kinfo_proc);
        if (::sysctl(query, 4, processes.data(), &bytes, nullptr, 0) != 0 ||
            bytes % sizeof(kinfo_proc) != 0)
            return false;
        for (std::size_t index = 0; index < bytes / sizeof(kinfo_proc); ++index)
            if (processes[index].kp_proc.p_pid != leader)
                return false;
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
#else
    (void)group;
    (void)leader;
    return false;
#endif
}
} // namespace

RetainedProcessObservation ChildProcess::Impl::observe_retained_locked() {
    if (!retained_custody_supported())
        return {.state = RetainedProcessState::Unsupported};
    if (!retained || !started)
        return {};
    auto& observation = retained_observation;
    observation.process_id = pid;
    observation.process_group_id = process_group;
    if (retained_reaped) {
        observation.state = RetainedProcessState::Reaped;
        observation.identity_retained = false;
        return observation;
    }
    if (!custody_lost) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
        siginfo_t info{};
        if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
            if (errno == EINTR)
                return observation;
            custody_lost = true;
        } else if (info.si_pid == pid &&
                   (info.si_code == CLD_EXITED || info.si_code == CLD_KILLED ||
                    info.si_code == CLD_DUMPED)) {
            observation.state = RetainedProcessState::Exited;
            observation.exit_code = info.si_code == CLD_EXITED ? info.si_status : -1;
            observation.termination_signal = info.si_code == CLD_EXITED ? 0 : info.si_status;
        } else if (observation.state == RetainedProcessState::Exited) {
            // An unreaped exited child cannot run again. Another reaper and
            // PID reuse must not turn this receipt into a new signal target.
            custody_lost = true;
        } else {
            // Darwin can report CLD_STOPPED for a spawn-suspended child even
            // with WEXITED. Only terminal si_code values establish exit.
            observation.state = RetainedProcessState::Running;
        }
#endif
    }
    observation.identity_retained = !custody_lost;
    if (custody_lost)
        observation.state = RetainedProcessState::CustodyLost;
    return observation;
}

JoinedChildObservation ChildProcess::Impl::observe_joined_locked() {
    if (!joined_child_supported())
        return {.state = JoinedChildState::Unsupported};
    if (!joined || !started)
        return {};
    auto& observation = joined_observation;
    observation.process_id = pid;
    observation.process_group_id = joined_group;
    if (joined_reaped) {
        observation.state = JoinedChildState::Reaped;
        return observation;
    }
    if (!custody_lost) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
        siginfo_t info{};
        if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
            if (errno == EINTR)
                return observation;
            custody_lost = true;
        } else if (info.si_pid == pid &&
                   (info.si_code == CLD_EXITED || info.si_code == CLD_KILLED ||
                    info.si_code == CLD_DUMPED)) {
            observation.state = JoinedChildState::Exited;
            observation.exit_code = info.si_code == CLD_EXITED ? info.si_status : -1;
            observation.termination_signal = info.si_code == CLD_EXITED ? 0 : info.si_status;
        } else if (observation.state == JoinedChildState::Exited) {
            // An observed zombie that disappears without our waitpid is a
            // custody loss. Never signal a reused direct-child PID.
            custody_lost = true;
        } else {
            observation.state = JoinedChildState::Running;
        }
#endif
    }
    if (custody_lost)
        observation.state = JoinedChildState::CustodyLost;
    return observation;
}

JoinedChildCleanup
ChildProcess::Impl::cleanup_joined(std::chrono::steady_clock::time_point requested_deadline) {
    JoinedChildCleanup result;
    if (!joined_child_supported()) {
        result.status = JoinedChildCleanupStatus::Unsupported;
        result.observation.state = JoinedChildState::Unsupported;
        return result;
    }
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        result.status = JoinedChildCleanupStatus::Busy;
        return result;
    }
    if (!joined)
        return result;
    const auto deadline =
        std::min(requested_deadline, std::chrono::steady_clock::now() + std::chrono::seconds(2));
    result.status = JoinedChildCleanupStatus::Incomplete;
    const auto finish_result = [&] {
        result.observation = observe_joined_locked();
        if (result.observation.state == JoinedChildState::CustodyLost)
            result.status = JoinedChildCleanupStatus::CustodyLost;
        result.term_sent = joined_term_sent;
        result.kill_sent = joined_kill_sent;
        result.child_reaped = joined_reaped;
        return result;
    };
    if (!started || finished) {
        result.status = JoinedChildCleanupStatus::Complete;
        finished = true;
        return finish_result();
    }

    while (std::chrono::steady_clock::now() < deadline) {
        const auto observation = observe_joined_locked();
        if (observation.state == JoinedChildState::CustodyLost) {
            result.status = JoinedChildCleanupStatus::CustodyLost;
            return finish_result();
        }
        if (observation.state == JoinedChildState::Exited) {
            int status = 0;
            const auto reaped = ::waitpid(pid, &status, WNOHANG);
            if (reaped == pid) {
                joined_reaped = true;
                finished = true;
                cached_exit_status = status;
                exit_cached = true;
                this->result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                stdout_pipe.close_all();
                stderr_pipe.close_all();
                standard_input.close_all();
                result.status = JoinedChildCleanupStatus::Complete;
                return finish_result();
            }
            if (reaped < 0 && errno == ECHILD) {
                custody_lost = true;
                result.status = JoinedChildCleanupStatus::CustodyLost;
                return finish_result();
            }
        } else if (observation.state == JoinedChildState::Running) {
            if (!joined_term_attempted) {
                joined_term_time = std::chrono::steady_clock::now();
                joined_term_attempted = true;
                joined_term_sent = ::kill(pid, SIGTERM) == 0;
            } else if (std::chrono::steady_clock::now() - joined_term_time >=
                           std::chrono::milliseconds(100) &&
                       std::chrono::steady_clock::now() - joined_kill_time >=
                           std::chrono::milliseconds(10)) {
                joined_kill_time = std::chrono::steady_clock::now();
                const bool sent = ::kill(pid, SIGKILL) == 0;
                joined_kill_sent = joined_kill_sent || sent;
            }
        }
        std::this_thread::sleep_until(
            std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(1)));
    }
    return finish_result();
}

RetainedProcessCleanup
ChildProcess::Impl::cleanup_retained(std::chrono::steady_clock::time_point requested_deadline) {
    RetainedProcessCleanup result;
    if (!retained_custody_supported()) {
        result.status = RetainedCleanupStatus::Unsupported;
        result.observation.state = RetainedProcessState::Unsupported;
        return result;
    }
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        result.status = RetainedCleanupStatus::Busy;
        return result;
    }
    if (!retained)
        return result;
    const auto deadline =
        std::min(requested_deadline, std::chrono::steady_clock::now() + std::chrono::seconds(2));
    result.status = RetainedCleanupStatus::Incomplete;
    const auto finish_result = [&] {
        result.observation = observe_retained_locked();
        if (result.observation.state == RetainedProcessState::CustodyLost)
            result.status = RetainedCleanupStatus::CustodyLost;
        result.term_sent = retained_term_sent;
        result.kill_sent = retained_kill_sent;
        result.child_reaped = retained_reaped;
        return result;
    };
    if (!started || finished) {
        result.status = RetainedCleanupStatus::Complete;
        result.descendants_gone = true;
        finished = true;
        return finish_result();
    }
    while (std::chrono::steady_clock::now() < deadline) {
        const auto observation = observe_retained_locked();
        if (observation.state == RetainedProcessState::CustodyLost) {
            result.status = RetainedCleanupStatus::CustodyLost;
            return finish_result();
        }
        if (observation.state == RetainedProcessState::Exited &&
            retained_group_has_no_descendants(process_group, pid) &&
            std::chrono::steady_clock::now() < deadline) {
            // No process can now fork into the group. Reap only after the last
            // group signal, while our unreaped child still reserves its identity.
            int status = 0;
            const auto reaped = ::waitpid(pid, &status, WNOHANG);
            if (reaped == pid) {
                retained_reaped = true;
                finished = true;
                cached_exit_status = status;
                exit_cached = true;
                this->result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                stdout_pipe.close_all();
                stderr_pipe.close_all();
                standard_input.close_all();
                result.status = RetainedCleanupStatus::Complete;
                result.descendants_gone = true;
                return finish_result();
            }
            if (reaped < 0 && errno == ECHILD) {
                custody_lost = true;
                result.status = RetainedCleanupStatus::CustodyLost;
                return finish_result();
            }
        }
        if (std::chrono::steady_clock::now() >= deadline)
            break;
        if (!retained_term_attempted) {
            retained_term_time = std::chrono::steady_clock::now();
            retained_term_attempted = true;
            retained_term_sent = ::kill(-process_group, SIGTERM) == 0;
        } else if (std::chrono::steady_clock::now() - retained_term_time >=
                       std::chrono::milliseconds(100) &&
                   std::chrono::steady_clock::now() - retained_kill_time >=
                       std::chrono::milliseconds(10)) {
            // Retry while custody is still held: descendants may fork during
            // delivery, and a failed signal must not disable later attempts.
            retained_kill_time = std::chrono::steady_clock::now();
            const bool sent = ::kill(-process_group, SIGKILL) == 0;
            retained_kill_sent = retained_kill_sent || sent;
        }
        std::this_thread::sleep_until(
            std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(1)));
    }
    return finish_result();
}

bool process_group_exists(pid_t process_group) noexcept {
    if (process_group <= 0)
        return false;
    if (::kill(-process_group, 0) == 0)
        return true;
    // Treat EPERM as present.  A group owned by another uid is still a live
    // group and cleanup must not silently report success in that case.
    return errno == EPERM;
}

void signal_process_group(pid_t process_group, pid_t pid, bool direct_child_live,
                          int signal) noexcept {
    if (process_group > 0) {
        (void)::kill(-process_group, signal);
    }
    // A cached/reaped child PID may already have been reused.  Never signal
    // it as a fallback once waitpid has established that it exited.
    if (direct_child_live && pid > 0)
        (void)::kill(pid, signal);
}

struct TerminationResult {
    bool child_reaped = false;
    int status = -1;
};

TerminationResult terminate_process_group(pid_t process_group, pid_t pid, bool child_already_reaped,
                                          int cached_status) noexcept {
    TerminationResult result{child_already_reaped, cached_status};
    signal_process_group(process_group, pid, !child_already_reaped, SIGTERM);

    // Give the whole group a short grace period.  The direct child is the only
    // member this process can reap; the group probe covers descendants that
    // would otherwise outlive it.
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (!result.child_reaped && pid > 0) {
            int status = 0;
            const auto waited = ::waitpid(pid, &status, WNOHANG);
            if (waited == pid) {
                result.child_reaped = true;
                result.status = status;
            } else if (waited < 0 && errno == ECHILD) {
                result.child_reaped = true;
                result.status = -1;
            }
        }
        if (result.child_reaped && !process_group_exists(process_group))
            return result;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // A descendant may ignore SIGTERM after the direct worker exits.  Do not
    // return while that worker-owned group is still live.
    signal_process_group(process_group, pid, !result.child_reaped, SIGKILL);
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (!result.child_reaped && pid > 0) {
            int status = 0;
            const auto waited = ::waitpid(pid, &status, WNOHANG);
            if (waited == pid) {
                result.child_reaped = true;
                result.status = status;
            } else if (waited < 0 && errno == ECHILD) {
                result.child_reaped = true;
                result.status = -1;
            }
        }
        if (result.child_reaped && !process_group_exists(process_group))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!result.child_reaped && pid > 0) {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        result.child_reaped = true;
        result.status = status;
    }
    return result;
}

ChildProcessInputChannel::~ChildProcessInputChannel() {
    if (handle_ >= 0)
        ::close(static_cast<int>(handle_));
}

ChildProcessInputChannel::ChildProcessInputChannel(ChildProcessInputChannel&& other) noexcept
    : handle_(std::exchange(other.handle_, -1)) {}

ChildProcessInputChannel&
ChildProcessInputChannel::operator=(ChildProcessInputChannel&& other) noexcept {
    if (this != &other) {
        if (handle_ >= 0)
            ::close(static_cast<int>(handle_));
        handle_ = std::exchange(other.handle_, -1);
    }
    return *this;
}

std::optional<CurrentProcessGroup> CurrentProcessGroup::capture() {
    if (!joined_child_supported())
        return std::nullopt;
    const auto process_id = static_cast<pid_t>(::getpid());
    const auto process_group = ::getpgrp();
    if (process_id <= 0 || process_group != process_id)
        return std::nullopt;
    return CurrentProcessGroup(static_cast<int>(process_id), static_cast<int>(process_group));
}

CurrentProcessGroup::CurrentProcessGroup(CurrentProcessGroup&& other) noexcept
    : creator_pid_(std::exchange(other.creator_pid_, -1)),
      process_group_id_(std::exchange(other.process_group_id_, -1)) {}

CurrentProcessGroup& CurrentProcessGroup::operator=(CurrentProcessGroup&& other) noexcept {
    if (this != &other) {
        creator_pid_ = std::exchange(other.creator_pid_, -1);
        process_group_id_ = std::exchange(other.process_group_id_, -1);
    }
    return *this;
}

ChildProcess::ChildProcess() : impl_(std::make_shared<Impl>()) {}
ChildProcess::~ChildProcess() {
    if (impl_ && (impl_->retained || impl_->joined)) {
        if (impl_.use_count() == 1) {
            if (impl_->joined) {
                (void)impl_->cleanup_joined(std::chrono::steady_clock::now() +
                                            std::chrono::seconds(2));
            } else {
                (void)impl_->cleanup_retained(std::chrono::steady_clock::now() +
                                              std::chrono::seconds(2));
            }
        }
        impl_->preserve_abandoned_reservation(impl_);
        return;
    }
    if (impl_ && impl_->started && !impl_->finished) {
        // A worker can have exited while a descendant keeps its private
        // process group alive.  Treat that group as owned work and cancel it
        // before waiting, rather than allowing the descendant to escape via
        // the destructor path.
        if (is_running() || process_group_exists(impl_->process_group))
            cancel();
        wait();
    }
}
ChildProcess::ChildProcess(ChildProcess&&) noexcept = default;
ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept {
    if (this != &other) {
        if (impl_ && (impl_->retained || impl_->joined)) {
            if (impl_.use_count() == 1) {
                if (impl_->joined) {
                    (void)impl_->cleanup_joined(std::chrono::steady_clock::now() +
                                                std::chrono::seconds(2));
                } else {
                    (void)impl_->cleanup_retained(std::chrono::steady_clock::now() +
                                                  std::chrono::seconds(2));
                }
            }
            impl_->preserve_abandoned_reservation(impl_);
        }
        impl_ = std::move(other.impl_);
    }
    return *this;
}

RetainedProcessCustody::~RetainedProcessCustody() {
    if (impl_) {
        if (impl_.use_count() == 1)
            (void)impl_->cleanup_retained(std::chrono::steady_clock::now() +
                                          std::chrono::seconds(2));
        impl_->preserve_abandoned_reservation(impl_);
    }
}
RetainedProcessCustody::RetainedProcessCustody(RetainedProcessCustody&&) noexcept = default;
RetainedProcessCustody& RetainedProcessCustody::operator=(RetainedProcessCustody&& other) noexcept {
    if (this != &other) {
        if (impl_) {
            if (impl_.use_count() == 1)
                (void)impl_->cleanup_retained(std::chrono::steady_clock::now() +
                                              std::chrono::seconds(2));
            impl_->preserve_abandoned_reservation(impl_);
        }
        impl_ = std::move(other.impl_);
    }
    return *this;
}

JoinedChildCustody::~JoinedChildCustody() {
    if (impl_) {
        if (impl_.use_count() == 1)
            (void)impl_->cleanup_joined(std::chrono::steady_clock::now() + std::chrono::seconds(2));
        impl_->preserve_abandoned_reservation(impl_);
    }
}
JoinedChildCustody::JoinedChildCustody(JoinedChildCustody&&) noexcept = default;
JoinedChildCustody& JoinedChildCustody::operator=(JoinedChildCustody&& other) noexcept {
    if (this != &other) {
        if (impl_) {
            if (impl_.use_count() == 1)
                (void)impl_->cleanup_joined(std::chrono::steady_clock::now() +
                                            std::chrono::seconds(2));
            impl_->preserve_abandoned_reservation(impl_);
        }
        impl_ = std::move(other.impl_);
    }
    return *this;
}

RetainedProcessObservation ChildProcess::retained_process_observation() const {
    if (!impl_)
        return retained_custody_supported()
                   ? RetainedProcessObservation{}
                   : RetainedProcessObservation{.state = RetainedProcessState::Unsupported};
    std::lock_guard lock(impl_->mutex);
    return impl_->observe_retained_locked();
}
RetainedProcessCleanup
ChildProcess::cleanup_retained_process_group(std::chrono::steady_clock::time_point deadline) {
    return impl_ ? impl_->cleanup_retained(deadline) : RetainedProcessCleanup{};
}
RetainedProcessObservation RetainedProcessCustody::retained_process_observation() const {
    if (!impl_)
        return retained_custody_supported()
                   ? RetainedProcessObservation{}
                   : RetainedProcessObservation{.state = RetainedProcessState::Unsupported};
    std::lock_guard lock(impl_->mutex);
    return impl_->observe_retained_locked();
}
RetainedProcessCleanup RetainedProcessCustody::cleanup_retained_process_group(
    std::chrono::steady_clock::time_point deadline) {
    if (impl_)
        return impl_->cleanup_retained(deadline);
    return retained_custody_supported()
               ? RetainedProcessCleanup{}
               : RetainedProcessCleanup{
                     .status = RetainedCleanupStatus::Unsupported,
                     .observation = {.state = RetainedProcessState::Unsupported}};
}

JoinedChildObservation ChildProcess::joined_child_observation() const {
    if (!impl_)
        return joined_child_supported()
                   ? JoinedChildObservation{}
                   : JoinedChildObservation{.state = JoinedChildState::Unsupported};
    std::lock_guard lock(impl_->mutex);
    return impl_->observe_joined_locked();
}

JoinedChildCleanup
ChildProcess::cleanup_joined_child(std::chrono::steady_clock::time_point deadline) {
    return impl_ ? impl_->cleanup_joined(deadline) : JoinedChildCleanup{};
}

JoinedChildObservation JoinedChildCustody::joined_child_observation() const {
    if (!impl_)
        return joined_child_supported()
                   ? JoinedChildObservation{}
                   : JoinedChildObservation{.state = JoinedChildState::Unsupported};
    std::lock_guard lock(impl_->mutex);
    return impl_->observe_joined_locked();
}

JoinedChildCleanup
JoinedChildCustody::cleanup_joined_child(std::chrono::steady_clock::time_point deadline) {
    if (impl_)
        return impl_->cleanup_joined(deadline);
    return joined_child_supported()
               ? JoinedChildCleanup{}
               : JoinedChildCleanup{.status = JoinedChildCleanupStatus::Unsupported,
                                    .observation = {.state = JoinedChildState::Unsupported}};
}

bool ChildProcess::start_retained(RetainedProcessCustody& custody, const std::string& command,
                                  const std::vector<std::string>& args,
                                  const ProcessOptions& options) {
    return start_impl(command, args, options, nullptr, nullptr, nullptr, &custody);
}
bool ChildProcess::start_retained_with_standard_input_channel(
    RetainedProcessCustody& custody, const std::string& command,
    const std::vector<std::string>& args, const StandardInputChannelSession& session,
    const ProcessOptions& options) {
    return start_impl(command, args, options, nullptr, nullptr, &session, &custody);
}

bool ChildProcess::start_joined_to_current_group(const CurrentProcessGroup& group,
                                                 JoinedChildCustody& custody,
                                                 const std::string& command,
                                                 const std::vector<std::string>& args,
                                                 const ProcessOptions& options) {
    return start_impl(command, args, options, nullptr, nullptr, nullptr, nullptr, &group, &custody);
}

bool ChildProcess::start_joined_to_current_group_with_standard_input_channel(
    const CurrentProcessGroup& group, JoinedChildCustody& custody, const std::string& command,
    const std::vector<std::string>& args, const StandardInputChannelSession& session,
    const ProcessOptions& options) {
    return start_impl(command, args, options, nullptr, nullptr, &session, nullptr, &group,
                      &custody);
}

bool ChildProcess::start(const std::string& command, const std::vector<std::string>& args,
                         const ProcessOptions& options) {
    return start_impl(command, args, options, nullptr, nullptr, nullptr);
}

bool ChildProcess::start_with_standard_input(const std::string& command,
                                             const std::vector<std::string>& args,
                                             std::span<const std::uint8_t> bytes,
                                             const ProcessOptions& options) {
    return start_impl(command, args, options, &bytes, nullptr, nullptr);
}

bool ChildProcess::start_with_standard_input(const std::string& command,
                                             const std::vector<std::string>& args,
                                             const StandardInputByteProvider& provider,
                                             const ProcessOptions& options) {
    return start_impl(command, args, options, nullptr, &provider, nullptr);
}

bool ChildProcess::start_with_standard_input_channel(
    const std::string& command, const std::vector<std::string>& args,
    const StandardInputChannelSession& session, const ProcessOptions& options) {
    return start_impl(command, args, options, nullptr, nullptr, &session);
}

bool ChildProcess::start_impl(const std::string& command, const std::vector<std::string>& args,
                              const ProcessOptions& options,
                              const std::span<const std::uint8_t>* standard_input,
                              const StandardInputByteProvider* standard_input_provider,
                              const StandardInputChannelSession* standard_input_session,
                              RetainedProcessCustody* custody,
                              const CurrentProcessGroup* joined_group,
                              JoinedChildCustody* joined_custody) {
    const bool joined_launch = joined_group != nullptr || joined_custody != nullptr;
    if (joined_launch && (!joined_group || !joined_custody || custody ||
                          !joined_child_supported() || joined_custody->impl_))
        return false;
    if (custody) {
        if (!retained_custody_supported() || custody->impl_)
            return false;
        struct sigaction disposition{};
        if (::sigaction(SIGCHLD, nullptr, &disposition) != 0 || disposition.sa_handler == SIG_IGN ||
            (disposition.sa_flags & SA_NOCLDWAIT) != 0)
            return false;
    }
    if (joined_launch) {
        struct sigaction disposition{};
        if (::sigaction(SIGCHLD, nullptr, &disposition) != 0 || disposition.sa_handler == SIG_IGN ||
            (disposition.sa_flags & SA_NOCLDWAIT) != 0)
            return false;
    }
    std::unique_lock<std::recursive_mutex> lock(impl_->mutex);
    if (impl_->retained || impl_->joined)
        return false;
    if (joined_launch) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
        const auto process_id = static_cast<pid_t>(::getpid());
        const auto process_group = ::getpgrp();
        if (joined_group->creator_pid_ != process_id ||
            joined_group->process_group_id_ != process_group || process_group != process_id)
            return false;
#else
        return false;
#endif
    }
    const bool has_standard_input = standard_input || standard_input_provider ||
                                    standard_input_session;
    if (impl_->started && !impl_->finished) {
        if ((impl_->joined && is_running()) ||
            (!impl_->joined && (is_running() || process_group_exists(impl_->process_group))))
            cancel();
        else
            wait();
    }

    impl_->pid = -1;
    impl_->process_group = -1;
    impl_->options = options;
    impl_->stdout_full.clear();
    impl_->stderr_full.clear();
    impl_->stdout_lines_buf.clear();
    impl_->stderr_lines_buf.clear();
    impl_->started = false;
    impl_->finished = false;
    impl_->exit_cached = false;
    impl_->cached_exit_status = -1;
    impl_->result = {};
    impl_->retained = custody != nullptr;
    impl_->joined = joined_launch;
    impl_->joined_group = joined_launch ? static_cast<pid_t>(joined_group->process_group_id_) : -1;
    impl_->joined_observation = {};
    impl_->joined_reaped = false;
    impl_->joined_term_attempted = false;
    impl_->joined_term_sent = false;
    impl_->joined_kill_sent = false;
    if (custody)
        custody->impl_ = impl_;
    if (joined_custody)
        joined_custody->impl_ = impl_;

#ifdef __ANDROID__
    // Android's fork/exec path cannot provide the suspended-before-first-code
    // contract. Reject the option before creating a child rather than silently
    // executing an unvalidated process.
    if (options.suspended_process_validator || joined_launch) {
        impl_->result.exit_code = -1;
        return false;
    }
#endif

    if ((has_standard_input && (options.standard_input_timeout_ms <= 0 ||
                                !impl_->standard_input.create())) ||
        (options.capture_stdout && !impl_->stdout_pipe.create()) ||
        (options.capture_stderr && !impl_->stderr_pipe.create())) {
        impl_->standard_input.close_all();
        impl_->stdout_pipe.close_all();
        impl_->stderr_pipe.close_all();
        impl_->result.exit_code = -1;
        return false;
    }

    // Build argv
    std::vector<const char*> argv;
    argv.push_back(command.c_str());
    for (auto& a : args)
        argv.push_back(a.c_str());
    argv.push_back(nullptr);

    int rc;

#ifdef __ANDROID__
    // Android Bionic doesn't reliably support posix_spawn. Use fork/exec.
    impl_->pid = fork();
    if (impl_->pid == 0) {
        // Child process
        // Group before exec so descendants inherit the containment boundary.
        // A failed grouping must not fall back to an uncontained launch.
        if (::setpgid(0, 0) != 0)
            _exit(126);
        if (has_standard_input && dup2(impl_->standard_input.child, STDIN_FILENO) < 0)
            _exit(126);
        if (options.capture_stdout) {
            dup2(impl_->stdout_pipe.write_end(), STDOUT_FILENO);
        } else {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                close(devnull);
            }
        }
        if (options.capture_stderr) {
            dup2(impl_->stderr_pipe.write_end(), STDERR_FILENO);
        } else {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
        }
        // Resolve the pinned directory before closing inherited descriptors.
        // The descriptor itself is intentionally part of the close sweep; the
        // process retains the directory reference after a successful fchdir.
        if (options.working_directory_descriptor >= 0) {
            if (fchdir(options.working_directory_descriptor) != 0)
                _exit(126);
        } else if (!options.working_directory.empty() &&
                   chdir(options.working_directory.c_str()) != 0) {
            _exit(126);
        }
        impl_->stdout_pipe.close_all();
        impl_->stderr_pipe.close_all();
        impl_->standard_input.close_all();
        if (has_standard_input) {
            const auto descriptor_limit = ::sysconf(_SC_OPEN_MAX);
            const auto upper = descriptor_limit > 0 ? descriptor_limit : 1024;
            for (int descriptor = 3; descriptor < upper; ++descriptor)
                ::close(descriptor);
        }
        execvp(command.c_str(), const_cast<char* const*>(argv.data()));
        _exit(127); // exec failed
    }
    rc = (impl_->pid > 0) ? 0 : errno;
#else
    // Set up file actions: redirect stdout/stderr to pipes
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        impl_->standard_input.close_all();
        impl_->stdout_pipe.close_all();
        impl_->stderr_pipe.close_all();
        impl_->result.exit_code = -1;
        return false;
    }
    int setup_error = 0;
    const auto add_action = [&](int result) {
        if (setup_error == 0 && result != 0)
            setup_error = result;
    };
    posix_spawnattr_t attributes;
    posix_spawnattr_t* attributes_pointer = nullptr;
    {
#if defined(__APPLE__)
        const auto attribute_error = posix_spawnattr_init(&attributes);
        if (attribute_error == 0) {
            attributes_pointer = &attributes;
            short flags = POSIX_SPAWN_SETPGROUP;
            if (has_standard_input || joined_launch)
                flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
            if (options.suspended_process_validator || joined_launch)
                flags |= POSIX_SPAWN_START_SUSPENDED;
            add_action(posix_spawnattr_setflags(&attributes, flags));
            add_action(posix_spawnattr_setpgroup(
                &attributes, joined_launch ? joined_group->process_group_id_ : 0));
        } else {
            setup_error = attribute_error;
        }
#else
        if (options.suspended_process_validator)
            setup_error = ENOTSUP;
        else {
            const auto attribute_error = posix_spawnattr_init(&attributes);
            if (attribute_error == 0) {
                attributes_pointer = &attributes;
                const short flags = POSIX_SPAWN_SETPGROUP;
                add_action(posix_spawnattr_setflags(&attributes, flags));
                add_action(posix_spawnattr_setpgroup(&attributes, 0));
            } else {
                setup_error = attribute_error;
            }
        }
#endif
    }
    if (has_standard_input) {
        add_action(posix_spawn_file_actions_adddup2(&actions, impl_->standard_input.child,
                                                    STDIN_FILENO));
        add_action(posix_spawn_file_actions_addclose(&actions, impl_->standard_input.parent));
        add_action(posix_spawn_file_actions_addclose(&actions, impl_->standard_input.child));
    } else if (joined_launch) {
        // CLOEXEC_DEFAULT closes unrelated inherited descriptors. Keep the
        // worker's stdin deterministic rather than inheriting an anchor's
        // liveness endpoint or descriptor alias.
        add_action(
            posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0));
    }
    if (options.capture_stdout) {
        add_action(posix_spawn_file_actions_adddup2(&actions, impl_->stdout_pipe.write_end(),
                                                    STDOUT_FILENO));
        add_action(posix_spawn_file_actions_addclose(&actions, impl_->stdout_pipe.read_end()));
        add_action(posix_spawn_file_actions_addclose(&actions, impl_->stdout_pipe.write_end()));
    } else {
        add_action(posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY,
                                                    0));
    }
    if (options.capture_stderr) {
        add_action(posix_spawn_file_actions_adddup2(&actions, impl_->stderr_pipe.write_end(),
                                                    STDERR_FILENO));
        add_action(posix_spawn_file_actions_addclose(&actions, impl_->stderr_pipe.read_end()));
        add_action(posix_spawn_file_actions_addclose(&actions, impl_->stderr_pipe.write_end()));
    } else {
        add_action(posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY,
                                                    0));
    }

    // Working directory
    // posix_spawn_file_actions_addchdir_np is available on macOS 10.15+
    // and glibc 2.29+, but NOT on iOS/tvOS/watchOS simulators.
#if (defined(__APPLE__) && !(TARGET_OS_IPHONE || TARGET_OS_TV || TARGET_OS_WATCH)) ||              \
    (defined(__GLIBC__) && __GLIBC__ >= 2 && __GLIBC_MINOR__ >= 29)
    if (options.working_directory_descriptor >= 0) {
        add_action(posix_spawn_file_actions_addfchdir_np(
            &actions, options.working_directory_descriptor));
    } else if (!options.working_directory.empty()) {
        add_action(posix_spawn_file_actions_addchdir_np(&actions,
                                                        options.working_directory.c_str()));
    }
#else
    // working_directory is silently ignored on iOS/older glibc
#endif

    if (has_standard_input) {
#if defined(PULP_HAS_POSIX_SPAWN_CLOSEFROM)
        add_action(posix_spawn_file_actions_addclosefrom_np(&actions, 3));
#elif !defined(__APPLE__)
        posix_spawn_file_actions_destroy(&actions);
        impl_->standard_input.close_all();
        impl_->stdout_pipe.close_all();
        impl_->stderr_pipe.close_all();
        impl_->result.exit_code = -1;
        return false;
#endif
    }

    if (setup_error != 0) {
        posix_spawn_file_actions_destroy(&actions);
        if (attributes_pointer)
            posix_spawnattr_destroy(attributes_pointer);
        impl_->standard_input.close_all();
        impl_->stdout_pipe.close_all();
        impl_->stderr_pipe.close_all();
        impl_->result.exit_code = -1;
        return false;
    }

    rc = posix_spawnp(&impl_->pid, command.c_str(), &actions, attributes_pointer,
                      const_cast<char* const*>(argv.data()), environ);

    posix_spawn_file_actions_destroy(&actions);
    if (attributes_pointer)
        posix_spawnattr_destroy(attributes_pointer);
#endif

    impl_->standard_input.close_child();
    // Close write ends in parent
    impl_->stdout_pipe.close_write();
    impl_->stderr_pipe.close_write();

    if (rc != 0) {
        impl_->stdout_pipe.close_all();
        impl_->stderr_pipe.close_all();
        impl_->standard_input.close_all();
        impl_->pid = -1;
        impl_->result.exit_code = -1;
        return false;
    }

    impl_->process_group = joined_launch ? impl_->joined_group : impl_->pid;
    if (impl_->retained) {
        impl_->started = true;
        impl_->retained_observation = {
            .state = RetainedProcessState::Running,
            .process_id = impl_->pid,
            .process_group_id = impl_->process_group,
            .identity_retained = true,
        };
    }
    if (joined_launch) {
        impl_->started = true;
        impl_->joined_observation = {
            .state = JoinedChildState::Running,
            .process_id = impl_->pid,
            .process_group_id = impl_->joined_group,
        };
    }

    if (options.suspended_process_validator || joined_launch) {
#if defined(__APPLE__)
        bool accepted = true;
        if (joined_launch) {
            // Validate membership while the process is still suspended. The
            // caller's vendor-loading permission is only reached after this
            // exact child has joined the captured anchor group.
            accepted = ::getpgid(impl_->pid) == impl_->joined_group;
        }
        if (accepted && options.suspended_process_validator) {
            try {
                accepted = options.suspended_process_validator(impl_->pid);
            } catch (...) {
                accepted = false;
            }
        }
        if (!accepted || ::kill(impl_->pid, SIGCONT) != 0) {
            if (impl_->retained) {
                (void)impl_->cleanup_retained(std::chrono::steady_clock::now() +
                                              std::chrono::seconds(2));
                return false;
            }
            if (impl_->joined) {
                (void)impl_->cleanup_joined(std::chrono::steady_clock::now() +
                                            std::chrono::seconds(2));
                return false;
            }
            signal_process_group(impl_->process_group, impl_->pid, true, SIGKILL);
            int status = 0;
            while (::waitpid(impl_->pid, &status, 0) < 0 && errno == EINTR) {}
            impl_->stdout_pipe.close_all();
            impl_->stderr_pipe.close_all();
            impl_->standard_input.close_all();
            impl_->pid = -1;
            impl_->result.exit_code = -1;
            return false;
        }
#endif
    }

    impl_->started = true;
    const auto spawned_pid = impl_->pid;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(options.standard_input_timeout_ms);
    SensitiveInputBytes provided_input;
    std::span<const std::uint8_t> input_bytes;
    if (standard_input_session) {
        auto channel = ChildProcessInputChannel(impl_->standard_input.release_parent());
        std::atomic<bool> session_finished{false};
        std::atomic<bool> output_drain_failed{false};
        std::thread output_drainer([this, spawned_pid, &session_finished, &output_drain_failed] {
            // Whether the session had finished is read BEFORE the drain, so
            // one complete drain always follows the session's end. Output the
            // child wrote ahead of its reply is therefore delivered to the
            // callback (and a throwing callback fails the session) even when
            // the session finishes before this thread first runs.
            for (bool last_pass = false; !last_pass;) {
                last_pass = session_finished.load(std::memory_order_acquire);
                try {
                    std::lock_guard<std::recursive_mutex> drain_lock(impl_->mutex);
                    if (impl_->pid != spawned_pid || !impl_->started || impl_->finished)
                        break;
                    const auto stdout_drain =
                        drain_pipe(impl_->stdout_pipe.read_end(), impl_->stdout_full,
                                   impl_->stdout_lines_buf, impl_->options.max_output_bytes,
                                   &impl_->options.on_stdout_line);
                    impl_->result.output_limit_exceeded |= stdout_drain.output_limit_exceeded;
                    const bool stdout_ok = stdout_drain;
                    if (!stdout_ok) {
                        impl_->options.on_stdout_line = {};
                        impl_->options.on_stderr_line = {};
                    }
                    const auto stderr_drain =
                        drain_pipe(impl_->stderr_pipe.read_end(), impl_->stderr_full,
                                   impl_->stderr_lines_buf, impl_->options.max_output_bytes,
                                   &impl_->options.on_stderr_line);
                    impl_->result.output_limit_exceeded |= stderr_drain.output_limit_exceeded;
                    const bool stderr_ok = stderr_drain;
                    if (!stdout_ok || !stderr_ok) {
                        output_drain_failed.store(true, std::memory_order_release);
                        impl_->result.was_cancelled = true;
                        impl_->options.on_stdout_line = {};
                        impl_->options.on_stderr_line = {};
                        cancel();
                        break;
                    }
                } catch (...) {
                    output_drain_failed.store(true, std::memory_order_release);
                    break;
                }
                if (!last_pass)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        bool completed = false;
        lock.unlock();
        try {
            completed = (*standard_input_session)(static_cast<int>(spawned_pid),
                                                  std::move(channel), deadline);
        } catch (...) {
            completed = false;
        }
        session_finished.store(true, std::memory_order_release);
        output_drainer.join();
        const bool callback_failed = output_drain_failed.load(std::memory_order_acquire);
        if (callback_failed)
            completed = false;
        lock.lock();
        if (impl_->pid != spawned_pid || !impl_->started || impl_->finished)
            return false;
        if (callback_failed) {
            impl_->result.was_cancelled = true;
            impl_->options.on_stdout_line = {};
            impl_->options.on_stderr_line = {};
        }
        if (!completed || std::chrono::steady_clock::now() >= deadline) {
            cancel();
            (void)wait();
            return false;
        }
        return true;
    } else if (standard_input_provider) {
        bool provided = false;
        lock.unlock();
        try {
            auto candidate = (*standard_input_provider)(static_cast<int>(spawned_pid));
            if (candidate) {
                provided_input.value.swap(*candidate);
                provided = true;
            }
        } catch (...) {
            provided = false;
        }
        lock.lock();

        if (impl_->pid != spawned_pid || !impl_->started || impl_->finished)
            return false;
        if (!provided || provided_input.value.size() > options.max_standard_input_provider_bytes ||
            std::chrono::steady_clock::now() >= deadline) {
            cancel();
            (void)wait();
            return false;
        }
        input_bytes = provided_input.value;
    } else if (standard_input) {
        input_bytes = *standard_input;
    }

    if (has_standard_input) {
        auto completion = std::make_shared<std::promise<bool>>();
        auto completed = completion->get_future();
        const auto input_handle = impl_->standard_input.parent;
        std::thread writer([input_handle, input_bytes, deadline, completion] {
            completion->set_value(write_all(input_handle, input_bytes, deadline));
        });
        bool output_drain_failed = false;
        while (completed.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
            const auto stdout_drain =
                drain_pipe(impl_->stdout_pipe.read_end(), impl_->stdout_full,
                           impl_->stdout_lines_buf, options.max_output_bytes,
                           &impl_->options.on_stdout_line);
            impl_->result.output_limit_exceeded |= stdout_drain.output_limit_exceeded;
            const bool stdout_ok = stdout_drain;
            if (!stdout_ok) {
                impl_->options.on_stdout_line = {};
                impl_->options.on_stderr_line = {};
            }
            const auto stderr_drain =
                drain_pipe(impl_->stderr_pipe.read_end(), impl_->stderr_full,
                           impl_->stderr_lines_buf, options.max_output_bytes,
                           &impl_->options.on_stderr_line);
            impl_->result.output_limit_exceeded |= stderr_drain.output_limit_exceeded;
            const bool stderr_ok = stderr_drain;
            if (!stdout_ok || !stderr_ok) {
                output_drain_failed = true;
                impl_->result.was_cancelled = true;
                impl_->options.on_stdout_line = {};
                impl_->options.on_stderr_line = {};
                ::shutdown(input_handle, SHUT_RDWR);
                break;
            }
        }
        writer.join();
        const bool delivered = completed.get();
        ::shutdown(impl_->standard_input.parent, SHUT_WR);
        impl_->standard_input.close_parent();
        if (output_drain_failed || !delivered) {
            cancel();
            (void)wait();
            return false;
        }
    }
    return true;
}

bool ChildProcess::is_running() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (impl_->joined)
        return impl_->observe_joined_locked().state == JoinedChildState::Running;
    if (impl_->retained)
        return impl_->observe_retained_locked().state == RetainedProcessState::Running;
    if (!impl_->started || impl_->finished) return false;
    if (impl_->exit_cached) return false;
    // Use waitpid WNOHANG to detect exit including zombies.
    // Cache the exit status but do NOT set finished — wait() still needs
    // to drain pipes and build the full ProcessResult.
    int status = 0;
    auto rc = waitpid(impl_->pid, &status, WNOHANG);
    if (rc > 0) {
        impl_->cached_exit_status = status;
        impl_->exit_cached = true;
        return false;
    }
    if (rc < 0 && errno == ECHILD) {
        impl_->cached_exit_status = -1;
        impl_->exit_cached = true;
        return false;
    }
    return rc == 0;
}

int ChildProcess::process_id() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    return impl_->pid > 0 ? static_cast<int>(impl_->pid) : -1;
}

void ChildProcess::cancel() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (impl_->joined) {
        impl_->result.was_cancelled = impl_->started && !impl_->finished;
        (void)impl_->cleanup_joined(std::chrono::steady_clock::now() + std::chrono::seconds(2));
        return;
    }
    if (impl_->retained) {
        impl_->result.was_cancelled = impl_->started && !impl_->finished;
        (void)impl_->cleanup_retained(std::chrono::steady_clock::now() + std::chrono::seconds(2));
        return;
    }
    if (!impl_->started || impl_->finished) return;
    // Reap or cache an already-exited child before signalling. While a live
    // child remains ours, an exit becomes a zombie and its PID cannot be
    // reused between this check and kill().
    const bool child_running = is_running();
    if (!child_running && !process_group_exists(impl_->process_group)) {
        impl_->standard_input.close_all();
        (void)wait();
        return;
    }
    const auto terminated = terminate_process_group(impl_->process_group, impl_->pid,
                                                    impl_->exit_cached, impl_->cached_exit_status);
    impl_->standard_input.close_all();
    impl_->stdout_pipe.close_read();
    impl_->stderr_pipe.close_read();
    impl_->standard_input.close_all();
    impl_->finished = true;
    impl_->result.was_cancelled = true;
    impl_->result.exit_code =
        terminated.child_reaped && terminated.status >= 0 && WIFEXITED(terminated.status)
            ? WEXITSTATUS(terminated.status)
            : -1;
    impl_->result.stdout_output = std::move(impl_->stdout_full);
    impl_->result.stderr_output = std::move(impl_->stderr_full);
}

ProcessResult ChildProcess::wait() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (impl_->joined) {
        const auto observation = impl_->observe_joined_locked();
        auto result = impl_->result;
        result.exit_code = observation.exit_code;
        result.stdout_output = impl_->stdout_full;
        result.stderr_output = impl_->stderr_full;
        return result;
    }
    if (impl_->retained) {
        const auto observation = impl_->observe_retained_locked();
        auto result = impl_->result;
        result.exit_code = observation.exit_code;
        result.stdout_output = impl_->stdout_full;
        result.stderr_output = impl_->stderr_full;
        return result;
    }
    if (!impl_->started) return impl_->result;
    if (impl_->finished) return impl_->result;

    auto start_time = std::chrono::steady_clock::now();
    auto max_bytes = impl_->options.max_output_bytes;

    while (true) {
        // Drain pipes — full output goes to stdout_full/stderr_full,
        // line splitting goes to lines_buf (independent buffers)
        const auto stdout_drain =
            drain_pipe(impl_->stdout_pipe.read_end(), impl_->stdout_full,
                       impl_->stdout_lines_buf, max_bytes, &impl_->options.on_stdout_line);
        impl_->result.output_limit_exceeded |= stdout_drain.output_limit_exceeded;
        if (!stdout_drain) {
            impl_->options.on_stdout_line = {};
            impl_->options.on_stderr_line = {};
        }
        const auto stderr_drain =
            drain_pipe(impl_->stderr_pipe.read_end(), impl_->stderr_full,
                       impl_->stderr_lines_buf, max_bytes,
                       &impl_->options.on_stderr_line);
        impl_->result.output_limit_exceeded |= stderr_drain.output_limit_exceeded;
        if (!stdout_drain || !stderr_drain) {
            impl_->result.was_cancelled = true;
            impl_->options.on_stdout_line = {};
            impl_->options.on_stderr_line = {};
            cancel();
            return impl_->result;
        }
        if (stdout_drain.eof)
            impl_->stdout_pipe.close_read();
        if (stderr_drain.eof)
            impl_->stderr_pipe.close_read();

        // Check if process exited (use cached result from is_running() if available)
        int status = 0;
        bool exited = false;
        if (impl_->exit_cached) {
            if (impl_->cached_exit_status < 0) {
                impl_->finished = true;
                impl_->result.exit_code = -1;
                break;
            }
            status = impl_->cached_exit_status;
            exited = true;
        } else {
            auto rc = waitpid(impl_->pid, &status, WNOHANG);
            exited = (rc > 0);
            if (rc < 0 && errno == ECHILD) {
                impl_->finished = true;
                impl_->result.exit_code = -1;
                break;
            }
        }
        if (exited) {
            // Process exited — drain remaining output
            const bool final_stdout_ok =
                [&] {
                    const auto drained = drain_pipe(
                        impl_->stdout_pipe.read_end(), impl_->stdout_full,
                        impl_->stdout_lines_buf, max_bytes, &impl_->options.on_stdout_line);
                    impl_->result.output_limit_exceeded |= drained.output_limit_exceeded;
                    return static_cast<bool>(drained);
                }();
            if (!final_stdout_ok) {
                impl_->options.on_stdout_line = {};
                impl_->options.on_stderr_line = {};
            }
            const bool final_stderr_ok =
                [&] {
                    const auto drained = drain_pipe(
                        impl_->stderr_pipe.read_end(), impl_->stderr_full,
                        impl_->stderr_lines_buf, max_bytes, &impl_->options.on_stderr_line);
                    impl_->result.output_limit_exceeded |= drained.output_limit_exceeded;
                    return static_cast<bool>(drained);
                }();
            if (!final_stdout_ok || !final_stderr_ok) {
                impl_->result.was_cancelled = true;
                impl_->options.on_stdout_line = {};
                impl_->options.on_stderr_line = {};
            }

            impl_->finished = true;
            impl_->result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            break;
        }

        // Check timeout
        if (impl_->options.timeout_ms > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start_time).count();
            if (elapsed >= impl_->options.timeout_ms) {
                (void)terminate_process_group(impl_->process_group, impl_->pid, false, -1);
                impl_->finished = true;
                impl_->result.timed_out = true;
                impl_->result.exit_code = -1;
                break;
            }
        }

        if (stdout_drain.bytes == 0 && stderr_drain.bytes == 0) {
            std::array<pollfd, 2> ready{{
                {.fd = impl_->stdout_pipe.read_end(), .events = POLLIN, .revents = 0},
                {.fd = impl_->stderr_pipe.read_end(), .events = POLLIN, .revents = 0},
            }};
            (void)::poll(ready.data(), ready.size(), 1);
            const auto stream_finished = [](const pollfd& descriptor) {
                return (descriptor.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0 &&
                       (descriptor.revents & POLLIN) == 0;
            };
            if (stream_finished(ready[0]))
                impl_->stdout_pipe.close_read();
            if (stream_finished(ready[1]))
                impl_->stderr_pipe.close_read();
        }
    }

    impl_->stdout_pipe.close_read();
    impl_->stderr_pipe.close_read();
    impl_->standard_input.close_all();

    // Full captured output goes to result
    impl_->result.stdout_output = std::move(impl_->stdout_full);
    impl_->result.stderr_output = std::move(impl_->stderr_full);

    return impl_->result;
}

std::string ChildProcess::read_available_output() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (!impl_->started) return {};
    std::string full, lines;
    drain_pipe(impl_->stdout_pipe.read_end(), full, lines,
               impl_->options.max_output_bytes, nullptr);
    return full;
}

ProcessResult ChildProcess::run(const std::string& command,
                                const std::vector<std::string>& args,
                                const ProcessOptions& options) {
    ChildProcess cp;
    if (!cp.start(command, args, options))
        return {-1, {}, {}, false, false};
    return cp.wait();
}

// ── Convenience functions ──

ProcessResult exec(const std::string& command,
                   const std::vector<std::string>& args,
                   int timeout_ms) {
    ProcessOptions opts;
    opts.timeout_ms = timeout_ms;
    return ChildProcess::run(command, args, opts);
}

std::optional<std::filesystem::path> find_on_path(const std::string& binary_name) {
    auto result = exec("/usr/bin/which", {binary_name}, 5000);
    if (result.exit_code != 0) return std::nullopt;
    auto path = result.stdout_output;
    // Trim whitespace
    while (!path.empty() && (path.back() == '\n' || path.back() == '\r' || path.back() == ' '))
        path.pop_back();
    if (path.empty()) return std::nullopt;
    if (std::filesystem::exists(path)) return path;
    return std::nullopt;
}

}  // namespace pulp::platform

#endif  // !_WIN32
