// SPDX-License-Identifier: MIT
#include <pulp/platform/child_process.hpp>

#ifdef _WIN32

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <future>
#include <mutex>
#include <thread>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <pulp/platform/win/text_convert.hpp>

#include "duplex_channel_win.hpp"

namespace pulp::platform {

namespace {

struct WinPipe {
    HANDLE read_end = INVALID_HANDLE_VALUE;
    HANDLE write_end = INVALID_HANDLE_VALUE;

    bool create() {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        // A default 4 KiB pipe can fill between polling intervals. On Windows,
        // timer granularity then makes even a short output burst take seconds.
        if (!CreatePipe(&read_end, &write_end, &sa, 64u * 1024u))
            return false;
        SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
        return true;
    }
    bool create_input() {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        if (!CreatePipe(&read_end, &write_end, &sa, 0))
            return false;
        if (!SetHandleInformation(write_end, HANDLE_FLAG_INHERIT, 0)) {
            close_all();
            return false;
        }
        return true;
    }
    void close_write() {
        if (write_end != INVALID_HANDLE_VALUE) {
            CloseHandle(write_end);
            write_end = INVALID_HANDLE_VALUE;
        }
    }
    void close_read() {
        if (read_end != INVALID_HANDLE_VALUE) {
            CloseHandle(read_end);
            read_end = INVALID_HANDLE_VALUE;
        }
    }
    void close_all() {
        close_read();
        close_write();
    }
};

struct DrainResult {
    bool callback_ok = true;
    bool output_limit_exceeded = false;

    operator bool() const noexcept { return callback_ok; }
};

DrainResult drain_pipe(HANDLE fd, std::string& full_output, std::string& line_buf,
                       size_t max_bytes,
                       std::function<void(std::string_view)>* line_cb) {
    if (fd == INVALID_HANDLE_VALUE) return {};
    DrainResult result;
    std::size_t drained_bytes = 0;
    constexpr std::size_t maximum_bytes_per_drain = 64 * 1024;
    while (true) {
        DWORD avail = 0;
        if (!PeekNamedPipe(fd, nullptr, 0, nullptr, &avail, nullptr) || avail == 0)
            break;

        char chunk[4096];
        DWORD to_read = static_cast<DWORD>(std::min<size_t>(avail, sizeof(chunk)));
        DWORD bytes_read = 0;
        if (!ReadFile(fd, chunk, to_read, &bytes_read, nullptr) || bytes_read == 0)
            break;

        drained_bytes += bytes_read;
        if (max_bytes > 0 &&
            static_cast<size_t>(bytes_read) > max_bytes - std::min(full_output.size(), max_bytes))
            result.output_limit_exceeded = true;

        if (full_output.size() < max_bytes)
            full_output.append(chunk, std::min<size_t>(bytes_read, max_bytes - full_output.size()));
        if (line_cb && *line_cb && line_buf.size() < max_bytes)
            line_buf.append(chunk, std::min<size_t>(bytes_read, max_bytes - line_buf.size()));
        if (result.output_limit_exceeded && drained_bytes >= maximum_bytes_per_drain)
            break;
    }

    if (line_cb && *line_cb && !line_buf.empty()) {
        size_t pos = 0;
        while (pos < line_buf.size()) {
            auto nl = line_buf.find('\n', pos);
            if (nl == std::string::npos) break;
            auto line = std::string_view(line_buf).substr(pos, nl - pos);
            // Strip trailing \r
            if (!line.empty() && line.back() == '\r')
                line = line.substr(0, line.size() - 1);
            try {
                (*line_cb)(line);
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

std::string quote_windows_arg(const std::string& arg) {
    if (arg.empty()) return "\"\"";

    const bool needs_quotes =
        arg.find_first_of(" \t\n\v\"") != std::string::npos;
    if (!needs_quotes) return arg;

    std::string quoted;
    quoted.reserve(arg.size() + 2);
    quoted.push_back('"');

    size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            ++backslashes;
        } else if (c == '"') {
            quoted.append(backslashes * 2 + 1, '\\');
            quoted.push_back('"');
            backslashes = 0;
        } else {
            quoted.append(backslashes, '\\');
            backslashes = 0;
            quoted.push_back(c);
        }
    }

    quoted.append(backslashes * 2, '\\');
    quoted.push_back('"');
    return quoted;
}

bool is_valid_handle(HANDLE handle) {
    return handle != nullptr && handle != INVALID_HANDLE_VALUE;
}

HANDLE open_null_device(DWORD access, SECURITY_ATTRIBUTES& sa) {
    return CreateFileA("NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void wipe_bytes(std::vector<std::uint8_t>& bytes) noexcept {
    if (!bytes.empty())
        SecureZeroMemory(bytes.data(), bytes.size());
}

struct SensitiveInputBytes {
    std::vector<std::uint8_t> value;
    ~SensitiveInputBytes() { wipe_bytes(value); }
};

}  // namespace

struct ChildProcess::Impl {
    mutable std::recursive_mutex mutex;
    HANDLE process = INVALID_HANDLE_VALUE;
    DWORD process_id = 0;
    WinPipe stdout_pipe;
    WinPipe stderr_pipe;
    WinPipe standard_input;
    ProcessOptions options;
    std::string stdout_full;
    std::string stderr_full;
    std::string stdout_lines_buf;
    std::string stderr_lines_buf;
    bool started = false;
    bool finished = false;
    ProcessResult result;
    // Retained custody: the job object owns the child and every descendant
    // (breakaway is not permitted), and the open process handle reserves the
    // child's identity until cleanup has observed an empty job.
    bool retained = false;
    bool retained_reaped = false;
    bool retained_kill_sent = false;
    HANDLE job = nullptr;
    std::chrono::steady_clock::time_point retained_kill_time{};
    RetainedProcessObservation retained_observation;
    std::shared_ptr<Impl> abandoned_reservation;

    ~Impl() {
        if (is_valid_job())
            CloseHandle(job);
    }
    bool is_valid_job() const noexcept {
        return job != nullptr && job != INVALID_HANDLE_VALUE;
    }
    RetainedProcessObservation observe_retained_locked();
    RetainedProcessCleanup cleanup_retained(std::chrono::steady_clock::time_point deadline);
    void preserve_abandoned_reservation(const std::shared_ptr<Impl>& owner) {
        if (retained && started && !finished && owner.use_count() == 1) {
            // Never destroyed: closing the job would kill descendants without a
            // cleanup receipt, so the record stays diagnosable until host exit,
            // when the kill-on-close job reclaims anything still running.
            abandoned_reservation = owner;
            std::fprintf(stderr,
                         "ChildProcess: unresolved custody retained until host exit "
                         "(pid=%lu job); cleanup did not complete\n",
                         static_cast<unsigned long>(process_id));
        }
    }
};

namespace {

// Live members of the job, excluding processes that have already terminated.
// A failed query never establishes descendant disappearance.
bool job_is_empty(HANDLE job) noexcept {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &accounting,
                                   sizeof(accounting), nullptr))
        return false;
    return accounting.ActiveProcesses == 0;
}

// Handles to the members of a job that is being terminated. The job stops
// counting a process a moment before the process itself is gone, so an empty
// job alone does not show that its members are.
class TerminatedJobMembers {
  public:
    TerminatedJobMembers() = default;
    TerminatedJobMembers(const TerminatedJobMembers&) = delete;
    TerminatedJobMembers& operator=(const TerminatedJobMembers&) = delete;
    ~TerminatedJobMembers() {
        for (const auto& [id, handle] : members_)
            CloseHandle(handle);
    }

    void add_current(HANDLE job) {
        std::vector<std::byte> storage;
        for (std::size_t capacity = 64; capacity <= 65536; capacity *= 4) {
            storage.assign(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + capacity * sizeof(ULONG_PTR),
                           std::byte{});
            if (QueryInformationJobObject(job, JobObjectBasicProcessIdList, storage.data(),
                                          static_cast<DWORD>(storage.size()), nullptr))
                break;
            if (GetLastError() != ERROR_MORE_DATA)
                return;
        }
        const auto* list = reinterpret_cast<const JOBOBJECT_BASIC_PROCESS_ID_LIST*>(storage.data());
        for (DWORD index = 0; index < list->NumberOfProcessIdsInList; ++index) {
            const auto id = static_cast<DWORD>(list->ProcessIdList[index]);
            if (std::any_of(members_.begin(), members_.end(),
                            [&](const auto& member) { return member.first == id; }))
                continue;
            const HANDLE handle =
                OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
            BOOL in_job = FALSE;
            if (handle == nullptr)
                continue;
            // The identifier can already belong to another process.
            if (IsProcessInJob(handle, job, &in_job) && in_job)
                members_.emplace_back(id, handle);
            else
                CloseHandle(handle);
        }
    }

    bool gone() const noexcept {
        return std::all_of(members_.begin(), members_.end(), [](const auto& member) {
            return WaitForSingleObject(member.second, 0) == WAIT_OBJECT_0;
        });
    }

  private:
    std::vector<std::pair<DWORD, HANDLE>> members_;
};

HANDLE create_retained_job() noexcept {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr)
        return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    // No breakaway flag: a descendant cannot leave the job, so terminating the
    // job reaches grandchildren whose parent has already exited.
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        CloseHandle(job);
        return nullptr;
    }
    return job;
}

} // namespace

RetainedProcessObservation ChildProcess::Impl::observe_retained_locked() {
    if (!retained || !started)
        return {};
    auto& observation = retained_observation;
    observation.process_id = static_cast<int>(process_id);
    // Windows has no process group; the job object is the group authority.
    observation.process_group_id = -1;
    if (retained_reaped) {
        observation.state = RetainedProcessState::Reaped;
        observation.identity_retained = false;
        return observation;
    }
    const auto waited = WaitForSingleObject(process, 0);
    if (waited == WAIT_OBJECT_0) {
        DWORD code = 0;
        observation.state = RetainedProcessState::Exited;
        observation.exit_code = GetExitCodeProcess(process, &code) ? static_cast<int>(code) : -1;
        observation.termination_signal = 0;
    } else if (waited == WAIT_TIMEOUT) {
        observation.state = RetainedProcessState::Running;
    } else {
        observation.state = RetainedProcessState::CustodyLost;
    }
    observation.identity_retained = observation.state != RetainedProcessState::CustodyLost;
    return observation;
}

RetainedProcessCleanup
ChildProcess::Impl::cleanup_retained(std::chrono::steady_clock::time_point requested_deadline) {
    RetainedProcessCleanup result;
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
        // Windows has no graceful group signal; termination is the job kill.
        result.term_sent = false;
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
    TerminatedJobMembers members;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto observation = observe_retained_locked();
        if (observation.state == RetainedProcessState::CustodyLost) {
            result.status = RetainedCleanupStatus::CustodyLost;
            return finish_result();
        }
        if (observation.state == RetainedProcessState::Exited && job_is_empty(job) &&
            members.gone()) {
            // Nothing can join a job whose last member has exited. Release the
            // identity only after that observation.
            this->result.exit_code = observation.exit_code;
            CloseHandle(process);
            process = INVALID_HANDLE_VALUE;
            CloseHandle(job);
            job = nullptr;
            retained_reaped = true;
            finished = true;
            stdout_pipe.close_all();
            stderr_pipe.close_all();
            standard_input.close_all();
            result.status = RetainedCleanupStatus::Complete;
            result.descendants_gone = true;
            return finish_result();
        }
        if (std::chrono::steady_clock::now() >= deadline)
            break;
        if (std::chrono::steady_clock::now() - retained_kill_time >=
            std::chrono::milliseconds(10)) {
            // Retry while custody is held: a member may be mid-creation.
            retained_kill_time = std::chrono::steady_clock::now();
            members.add_current(job);
            const bool sent = TerminateJobObject(job, 1) != FALSE;
            retained_kill_sent = retained_kill_sent || sent;
        }
        std::this_thread::sleep_until(
            std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(1)));
    }
    return finish_result();
}

ChildProcessInputChannel::~ChildProcessInputChannel() {
    if (handle_ >= 0)
        CloseHandle(reinterpret_cast<HANDLE>(handle_));
}

ChildProcessInputChannel::ChildProcessInputChannel(ChildProcessInputChannel&& other) noexcept
    : handle_(std::exchange(other.handle_, -1)) {}

ChildProcessInputChannel&
ChildProcessInputChannel::operator=(ChildProcessInputChannel&& other) noexcept {
    if (this != &other) {
        if (handle_ >= 0)
            CloseHandle(reinterpret_cast<HANDLE>(handle_));
        handle_ = std::exchange(other.handle_, -1);
    }
    return *this;
}

std::optional<CurrentProcessGroup> CurrentProcessGroup::capture() {
    return std::nullopt;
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
    if (impl_ && impl_->retained) {
        if (impl_.use_count() == 1)
            (void)impl_->cleanup_retained(std::chrono::steady_clock::now() +
                                          std::chrono::seconds(2));
        impl_->preserve_abandoned_reservation(impl_);
        return;
    }
    if (impl_ && impl_->started && !impl_->finished) {
        if (is_running())
            cancel();
        wait();
    }
}
ChildProcess::ChildProcess(ChildProcess&&) noexcept = default;
ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept {
    if (this != &other) {
        if (impl_ && impl_->retained) {
            if (impl_.use_count() == 1)
                (void)impl_->cleanup_retained(std::chrono::steady_clock::now() +
                                              std::chrono::seconds(2));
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
RetainedProcessObservation ChildProcess::retained_process_observation() const {
    if (!impl_)
        return {};
    std::lock_guard lock(impl_->mutex);
    return impl_->observe_retained_locked();
}
RetainedProcessObservation RetainedProcessCustody::retained_process_observation() const {
    if (!impl_)
        return {};
    std::lock_guard lock(impl_->mutex);
    return impl_->observe_retained_locked();
}
RetainedProcessCleanup
ChildProcess::cleanup_retained_process_group(std::chrono::steady_clock::time_point deadline) {
    return impl_ ? impl_->cleanup_retained(deadline) : RetainedProcessCleanup{};
}
RetainedProcessCleanup RetainedProcessCustody::cleanup_retained_process_group(
    std::chrono::steady_clock::time_point deadline) {
    return impl_ ? impl_->cleanup_retained(deadline) : RetainedProcessCleanup{};
}
JoinedChildObservation ChildProcess::joined_child_observation() const {
    return {.state = JoinedChildState::Unsupported};
}
JoinedChildCleanup ChildProcess::cleanup_joined_child(std::chrono::steady_clock::time_point) {
    return {.status = JoinedChildCleanupStatus::Unsupported,
            .observation = {.state = JoinedChildState::Unsupported}};
}
JoinedChildCustody::~JoinedChildCustody() = default;
JoinedChildCustody::JoinedChildCustody(JoinedChildCustody&&) noexcept = default;
JoinedChildCustody& JoinedChildCustody::operator=(JoinedChildCustody&&) noexcept = default;
JoinedChildObservation JoinedChildCustody::joined_child_observation() const {
    return {.state = JoinedChildState::Unsupported};
}
JoinedChildCleanup JoinedChildCustody::cleanup_joined_child(std::chrono::steady_clock::time_point) {
    return {.status = JoinedChildCleanupStatus::Unsupported,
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
bool ChildProcess::start_joined_to_current_group(const CurrentProcessGroup&, JoinedChildCustody&,
                                                 const std::string&,
                                                 const std::vector<std::string>&,
                                                 const ProcessOptions&) {
    return false;
}
bool ChildProcess::start_joined_to_current_group_with_standard_input_channel(
    const CurrentProcessGroup&, JoinedChildCustody&, const std::string&,
    const std::vector<std::string>&, const StandardInputChannelSession&, const ProcessOptions&) {
    return false;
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
    const std::string&, const std::vector<std::string>&,
    const StandardInputChannelSession&, const ProcessOptions&) {
    return false;
}

bool ChildProcess::start_impl(const std::string& command, const std::vector<std::string>& args,
                              const ProcessOptions& options,
                              const std::span<const std::uint8_t>* standard_input,
                              const StandardInputByteProvider* standard_input_provider,
                              const StandardInputChannelSession* standard_input_session,
                              RetainedProcessCustody* custody,
                              const CurrentProcessGroup* joined_group,
                              JoinedChildCustody* joined_custody) {
    if (joined_group || joined_custody)
        return false;
    // The duplex channel is retained-only on Windows. Output capture is refused
    // with it because nothing drains a retained child's pipes during the session.
    if (standard_input_session &&
        (!custody || !*standard_input_session || options.standard_input_timeout_ms <= 0 ||
         options.capture_stdout || options.capture_stderr))
        return false;
    if (custody && (custody->impl_ || standard_input || standard_input_provider))
        return false;
    std::unique_lock<std::recursive_mutex> lock(impl_->mutex);
    if (impl_->retained)
        return false;
    const bool has_standard_input = standard_input || standard_input_provider;
    if (impl_->started && !impl_->finished) {
        if (is_running())
            cancel();
        else
            wait();
    }

    impl_->process = INVALID_HANDLE_VALUE;
    impl_->process_id = 0;
    impl_->options = options;
    impl_->stdout_full.clear();
    impl_->stderr_full.clear();
    impl_->stdout_lines_buf.clear();
    impl_->stderr_lines_buf.clear();
    impl_->started = false;
    impl_->finished = false;
    impl_->result = {};
    if (custody) {
        // Reserve before any spawn attempt, as POSIX does: custody is single-use,
        // so a launch that fails (for example a missing executable) still consumes
        // it, and cleanup reports Complete with no child to reap.
        impl_->retained = true;
        impl_->retained_reaped = false;
        impl_->retained_kill_sent = false;
        impl_->retained_kill_time = {};
        impl_->retained_observation = {};
        custody->impl_ = impl_;
    }

    DuplexChannel duplex;
    if ((standard_input_session && !duplex.create()) ||
        (has_standard_input &&
         (options.standard_input_timeout_ms <= 0 || !impl_->standard_input.create_input())) ||
        (options.capture_stdout && !impl_->stdout_pipe.create()) ||
        (options.capture_stderr && !impl_->stderr_pipe.create())) {
        impl_->standard_input.close_all();
        impl_->stdout_pipe.close_all();
        impl_->stderr_pipe.close_all();
        return false;
    }

    // Build command line with platform-appropriate quoting.
    // Special case: cmd.exe /c passes everything after /c to the shell,
    // so metacharacters and embedded quotes must be preserved.
    bool is_cmd_c = (command == "cmd" || command == "cmd.exe") && !args.empty() &&
                    (args[0] == "/c" || args[0] == "/C");

    std::string cmdline = quote_windows_arg(command);
    for (size_t i = 0; i < args.size(); ++i) {
        auto& a = args[i];
        if (is_cmd_c && i == args.size() - 1) {
            // Last arg to cmd /c is the shell command — pass through raw
            cmdline += " " + a;
        } else {
            cmdline += " " + quote_windows_arg(a);
        }
    }

    STARTUPINFOEXW startup{};
    auto& si = startup.StartupInfo;
    si.cb = sizeof(STARTUPINFOW);
    si.dwFlags = STARTF_USESTDHANDLES;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE owned_stdin = INVALID_HANDLE_VALUE;
    HANDLE null_stdout = INVALID_HANDLE_VALUE;
    HANDLE null_stderr = INVALID_HANDLE_VALUE;

    if (standard_input_session) {
        si.hStdInput = duplex.child;
    } else if (has_standard_input) {
        si.hStdInput = impl_->standard_input.read_end;
    } else {
        // The handle list below admits only inheritable handles, and the
        // parent's own standard input need not be one, so the child receives
        // an inheritable duplicate that is closed after the launch.
        const HANDLE parent_stdin = GetStdHandle(STD_INPUT_HANDLE);
        if (is_valid_handle(parent_stdin) &&
            !DuplicateHandle(GetCurrentProcess(), parent_stdin, GetCurrentProcess(), &owned_stdin,
                             0, TRUE, DUPLICATE_SAME_ACCESS))
            owned_stdin = INVALID_HANDLE_VALUE;
        si.hStdInput = owned_stdin;
    }
    if (!is_valid_handle(si.hStdInput)) {
        owned_stdin = open_null_device(GENERIC_READ, sa);
        si.hStdInput = owned_stdin;
    }

    if (options.capture_stdout) {
        si.hStdOutput = impl_->stdout_pipe.write_end;
    } else {
        null_stdout = open_null_device(GENERIC_WRITE, sa);
        si.hStdOutput = null_stdout;
    }
    if (options.capture_stderr) {
        si.hStdError = impl_->stderr_pipe.write_end;
    } else {
        null_stderr = open_null_device(GENERIC_WRITE, sa);
        si.hStdError = null_stderr;
    }

    if (!is_valid_handle(si.hStdInput) || !is_valid_handle(si.hStdOutput) ||
        !is_valid_handle(si.hStdError)) {
        impl_->standard_input.close_all();
        impl_->stdout_pipe.close_all();
        impl_->stderr_pipe.close_all();
        if (is_valid_handle(owned_stdin))
            CloseHandle(owned_stdin);
        if (is_valid_handle(null_stdout))
            CloseHandle(null_stdout);
        if (is_valid_handle(null_stderr))
            CloseHandle(null_stderr);
        impl_->result.exit_code = -1;
        return false;
    }

    // Every launch names exactly the handles its child receives. Inheritance
    // stays enabled for those three, but any other inheritable handle live in
    // this process at the same moment (another launch's pipe ends, or the
    // private duplex endpoint of a concurrent retained launch) stays here.
    SIZE_T attributes_size = 0;
    std::vector<std::byte> attributes;
    std::vector<HANDLE> inherited;
    DWORD creation_flags = CREATE_NO_WINDOW;
    bool attributes_initialized = false;
    {
        si.cb = sizeof(startup);
        inherited = {si.hStdInput, si.hStdOutput, si.hStdError};
        std::sort(inherited.begin(), inherited.end());
        inherited.erase(std::unique(inherited.begin(), inherited.end()), inherited.end());
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attributes_size);
        attributes.resize(attributes_size);
        startup.lpAttributeList = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
        attributes_initialized = InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0,
                                                                   &attributes_size) != FALSE;
        if (!attributes_initialized ||
            !UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                       PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                       inherited.size() * sizeof(HANDLE), nullptr, nullptr)) {
            if (attributes_initialized)
                DeleteProcThreadAttributeList(startup.lpAttributeList);
            impl_->standard_input.close_all();
            impl_->stdout_pipe.close_all();
            impl_->stderr_pipe.close_all();
            if (is_valid_handle(owned_stdin))
                CloseHandle(owned_stdin);
            if (is_valid_handle(null_stdout))
                CloseHandle(null_stdout);
            if (is_valid_handle(null_stderr))
                CloseHandle(null_stderr);
            impl_->result.exit_code = -1;
            return false;
        }
        creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
    }

    HANDLE retained_job = nullptr;
    if (custody) {
        retained_job = create_retained_job();
        // Born suspended so no instruction runs, and no descendant exists,
        // before the child is a job member.
        creation_flags |= CREATE_SUSPENDED;
    }

    // The client end becomes inheritable only now, so the window in which an
    // unrelated CreateProcess in this process could inherit it spans this
    // launch call and nothing before it.
    const bool duplex_ready = !standard_input_session || duplex.make_child_inheritable();

    // The command line and working directory are UTF-8; the wide entry point
    // keeps non-ASCII paths and arguments intact regardless of the ANSI code
    // page. CreateProcessW may write into the command-line buffer, so it gets
    // its own mutable, NUL-terminated copy.
    std::wstring wide_cmdline = pulp::platform::win_text::to_wide(cmdline);
    wide_cmdline.push_back(L'\0');
    const std::wstring wide_cwd = pulp::platform::win_text::to_wide(options.working_directory);

    PROCESS_INFORMATION pi{};
    BOOL ok = ((custody && retained_job == nullptr) || !duplex_ready)
                  ? FALSE
                  : CreateProcessW(nullptr, wide_cmdline.data(), nullptr, nullptr,
                                   TRUE, // inherit handles
                                   creation_flags, nullptr,
                                   wide_cwd.empty() ? nullptr : wide_cwd.c_str(), &si, &pi);

    if (attributes_initialized)
        DeleteProcThreadAttributeList(startup.lpAttributeList);

    impl_->standard_input.close_read();
    duplex.close_child();
    impl_->stdout_pipe.close_write();
    impl_->stderr_pipe.close_write();
    if (is_valid_handle(owned_stdin))
        CloseHandle(owned_stdin);
    if (is_valid_handle(null_stdout))
        CloseHandle(null_stdout);
    if (is_valid_handle(null_stderr))
        CloseHandle(null_stderr);

    if (ok && custody && !AssignProcessToJobObject(retained_job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        ok = FALSE;
    }

    if (!ok) {
        if (retained_job != nullptr)
            CloseHandle(retained_job);
        impl_->standard_input.close_all();
        impl_->stdout_pipe.close_all();
        impl_->stderr_pipe.close_all();
        impl_->result.exit_code = -1;
        return false;
    }

    impl_->process = pi.hProcess;
    impl_->process_id = pi.dwProcessId;
    impl_->started = true;
    if (custody) {
        impl_->job = retained_job;
        impl_->retained_observation = {
            .state = RetainedProcessState::Running,
            .process_id = static_cast<int>(pi.dwProcessId),
            .process_group_id = -1,
            .identity_retained = true,
        };
        bool accepted = true;
        if (options.suspended_process_validator) {
            try {
                accepted = options.suspended_process_validator(static_cast<int>(pi.dwProcessId));
            } catch (...) {
                accepted = false;
            }
        }
        if (!accepted || ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
            CloseHandle(pi.hThread);
            lock.unlock();
            (void)impl_->cleanup_retained(std::chrono::steady_clock::now() +
                                          std::chrono::seconds(2));
            return false;
        }
        CloseHandle(pi.hThread);
        if (!standard_input_session)
            return true;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(options.standard_input_timeout_ms);
        ChildProcessInputChannel channel(reinterpret_cast<std::intptr_t>(duplex.release_parent()));
        lock.unlock();
        bool completed = false;
        try {
            completed = (*standard_input_session)(static_cast<int>(pi.dwProcessId),
                                                  std::move(channel), deadline);
        } catch (...) {
            completed = false;
        }
        if (!completed || std::chrono::steady_clock::now() >= deadline) {
            // The receipt stays with the reservation, as after a rejected validator.
            (void)impl_->cleanup_retained(std::chrono::steady_clock::now() +
                                          std::chrono::seconds(2));
            return false;
        }
        return true;
    }
    CloseHandle(pi.hThread);
    const auto spawned_process_id = impl_->process_id;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(options.standard_input_timeout_ms);
    SensitiveInputBytes provided_input;
    std::span<const std::uint8_t> input_bytes;
    if (standard_input_provider) {
        bool provided = false;
        lock.unlock();
        try {
            auto candidate = (*standard_input_provider)(static_cast<int>(spawned_process_id));
            if (candidate) {
                provided_input.value.swap(*candidate);
                provided = true;
            }
        } catch (...) {
            provided = false;
        }
        lock.lock();

        if (impl_->process_id != spawned_process_id || !impl_->started || impl_->finished)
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
        const auto input_handle = impl_->standard_input.write_end;
        const auto stop = std::make_shared<std::atomic_bool>(false);
        std::thread writer([input_handle, input_bytes, completion, stop] {
            constexpr std::size_t kLargestWrite = 64u * 1024u;
            std::size_t written = 0;
            bool delivered = true;
            while (written < input_bytes.size()) {
                if (stop->load()) {
                    delivered = false;
                    break;
                }
                DWORD count = 0;
                const auto remaining = input_bytes.size() - written;
                const auto chunk = static_cast<DWORD>(std::min(remaining, kLargestWrite));
                if (!WriteFile(input_handle, input_bytes.data() + written, chunk,
                               &count, nullptr) ||
                    count == 0) {
                    delivered = false;
                    break;
                }
                written += count;
            }
            completion->set_value(delivered);
        });
        auto ready = std::future_status::timeout;
        bool output_drain_failed = false;
        while ((ready = completed.wait_for(std::chrono::milliseconds(1))) !=
                   std::future_status::ready &&
               std::chrono::steady_clock::now() < deadline) {
            const auto stdout_drain =
                drain_pipe(impl_->stdout_pipe.read_end, impl_->stdout_full,
                           impl_->stdout_lines_buf, options.max_output_bytes,
                           &impl_->options.on_stdout_line);
            impl_->result.output_limit_exceeded |= stdout_drain.output_limit_exceeded;
            const bool stdout_ok = stdout_drain;
            if (!stdout_ok) {
                impl_->options.on_stdout_line = {};
                impl_->options.on_stderr_line = {};
            }
            const auto stderr_drain =
                drain_pipe(impl_->stderr_pipe.read_end, impl_->stderr_full,
                           impl_->stderr_lines_buf, options.max_output_bytes,
                           &impl_->options.on_stderr_line);
            impl_->result.output_limit_exceeded |= stderr_drain.output_limit_exceeded;
            const bool stderr_ok = stderr_drain;
            if (!stdout_ok || !stderr_ok) {
                output_drain_failed = true;
                impl_->result.was_cancelled = true;
                impl_->options.on_stdout_line = {};
                impl_->options.on_stderr_line = {};
                TerminateProcess(impl_->process, 1);
                WaitForSingleObject(impl_->process, 1000);
                CancelSynchronousIo(writer.native_handle());
                break;
            }
        }
        if (ready != std::future_status::ready) {
            // A cancellation reaches only a write that is already waiting, so
            // repeat it until the writer has seen `stop` or its write failed.
            stop->store(true);
            do {
                CancelSynchronousIo(writer.native_handle());
            } while (completed.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready);
        }
        writer.join();
        const bool delivered = ready == std::future_status::ready && completed.get();
        impl_->standard_input.close_write();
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
    if (impl_->retained)
        return impl_->observe_retained_locked().state == RetainedProcessState::Running;
    if (!impl_->started || impl_->finished) return false;
    return WaitForSingleObject(impl_->process, 0) == WAIT_TIMEOUT;
}

int ChildProcess::process_id() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    return impl_->process_id != 0 ? static_cast<int>(impl_->process_id) : -1;
}

void ChildProcess::cancel() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (impl_->retained) {
        impl_->result.was_cancelled = impl_->started && !impl_->finished;
        (void)impl_->cleanup_retained(std::chrono::steady_clock::now() + std::chrono::seconds(2));
        return;
    }
    if (!impl_->started || impl_->finished) return;
    if (!is_running()) {
        impl_->standard_input.close_all();
        (void)wait();
        return;
    }
    TerminateProcess(impl_->process, 1);
    impl_->standard_input.close_all();
    WaitForSingleObject(impl_->process, 1000);
    DWORD code = 1;
    GetExitCodeProcess(impl_->process, &code);
    impl_->stdout_pipe.close_read();
    impl_->stderr_pipe.close_read();
    impl_->standard_input.close_all();
    CloseHandle(impl_->process);
    impl_->process = INVALID_HANDLE_VALUE;
    impl_->finished = true;
    impl_->result.was_cancelled = true;
    impl_->result.exit_code = static_cast<int>(code);
    impl_->result.stdout_output = std::move(impl_->stdout_full);
    impl_->result.stderr_output = std::move(impl_->stderr_full);
}

ProcessResult ChildProcess::wait() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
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
        const auto stdout_drain =
            drain_pipe(impl_->stdout_pipe.read_end, impl_->stdout_full,
                       impl_->stdout_lines_buf, max_bytes, &impl_->options.on_stdout_line);
        impl_->result.output_limit_exceeded |= stdout_drain.output_limit_exceeded;
        const bool stdout_ok = stdout_drain;
        if (!stdout_ok) {
            impl_->options.on_stdout_line = {};
            impl_->options.on_stderr_line = {};
        }
        const auto stderr_drain =
            drain_pipe(impl_->stderr_pipe.read_end, impl_->stderr_full,
                       impl_->stderr_lines_buf, max_bytes,
                       &impl_->options.on_stderr_line);
        impl_->result.output_limit_exceeded |= stderr_drain.output_limit_exceeded;
        const bool stderr_ok = stderr_drain;
        if (!stdout_ok || !stderr_ok) {
            impl_->result.was_cancelled = true;
            impl_->options.on_stdout_line = {};
            impl_->options.on_stderr_line = {};
            cancel();
            return impl_->result;
        }

        if (WaitForSingleObject(impl_->process, 0) != WAIT_TIMEOUT) {
            // Final drain
            const auto final_stdout_drain =
                drain_pipe(impl_->stdout_pipe.read_end, impl_->stdout_full,
                           impl_->stdout_lines_buf, max_bytes,
                           &impl_->options.on_stdout_line);
            impl_->result.output_limit_exceeded |= final_stdout_drain.output_limit_exceeded;
            const bool final_stdout_ok = final_stdout_drain;
            if (!final_stdout_ok) {
                impl_->options.on_stdout_line = {};
                impl_->options.on_stderr_line = {};
            }
            const auto final_stderr_drain =
                drain_pipe(impl_->stderr_pipe.read_end, impl_->stderr_full,
                           impl_->stderr_lines_buf, max_bytes,
                           &impl_->options.on_stderr_line);
            impl_->result.output_limit_exceeded |= final_stderr_drain.output_limit_exceeded;
            const bool final_stderr_ok = final_stderr_drain;
            if (!final_stdout_ok || !final_stderr_ok) {
                impl_->result.was_cancelled = true;
                impl_->options.on_stdout_line = {};
                impl_->options.on_stderr_line = {};
            }

            DWORD code = 0;
            GetExitCodeProcess(impl_->process, &code);
            CloseHandle(impl_->process);
            impl_->process = INVALID_HANDLE_VALUE;
            impl_->finished = true;
            impl_->result.exit_code = static_cast<int>(code);
            break;
        }

        if (impl_->options.timeout_ms > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start_time).count();
            if (elapsed >= impl_->options.timeout_ms) {
                TerminateProcess(impl_->process, 1);
                WaitForSingleObject(impl_->process, 1000);
                CloseHandle(impl_->process);
                impl_->process = INVALID_HANDLE_VALUE;
                impl_->finished = true;
                impl_->result.timed_out = true;
                impl_->result.exit_code = -1;
                break;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    impl_->stdout_pipe.close_read();
    impl_->stderr_pipe.close_read();
    impl_->standard_input.close_all();

    impl_->result.stdout_output = std::move(impl_->stdout_full);
    impl_->result.stderr_output = std::move(impl_->stderr_full);

    return impl_->result;
}

std::string ChildProcess::read_available_output() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    if (!impl_->started) return {};
    std::string full;
    std::string lines;
    drain_pipe(impl_->stdout_pipe.read_end, full, lines,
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

ProcessResult exec(const std::string& command,
                   const std::vector<std::string>& args,
                   int timeout_ms) {
    ProcessOptions opts;
    opts.timeout_ms = timeout_ms;
    return ChildProcess::run(command, args, opts);
}

std::optional<std::filesystem::path> find_on_path(const std::string& binary_name) {
    auto result = exec("where", {binary_name}, 5000);
    if (result.exit_code != 0) return std::nullopt;
    auto path = result.stdout_output;
    while (!path.empty() && (path.back() == '\n' || path.back() == '\r' || path.back() == ' '))
        path.pop_back();
    // where returns multiple lines; take the first
    auto nl = path.find('\n');
    if (nl != std::string::npos) path = path.substr(0, nl);
    while (!path.empty() && path.back() == '\r') path.pop_back();
    if (path.empty()) return std::nullopt;
    if (std::filesystem::exists(path)) return path;
    return std::nullopt;
}

}  // namespace pulp::platform

#endif  // _WIN32
