#include <pulp/gpu_audio/gpu_audio_session.hpp>
#include <pulp/gpu_audio/gpu_audio_transport.hpp>

#include "detail/a2_running_facts.hpp"
#include "detail/worker_wake.hpp"
#include <cerrno>
#include <functional>
#include <pulp/platform/special_dir.hpp>
#include <pulp/runtime/build_info.hpp>
#include <pulp/runtime/crypto.hpp>
#include <pulp/runtime/json_text.hpp>
#include <pulp/runtime/log_sink.hpp>
#include <pulp/runtime/system.hpp>

#include <algorithm>
#include <string>
#include <tuple>

#if defined(__APPLE__) || defined(__linux__)
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pulp::gpu_audio {
#if defined(__APPLE__) || defined(__linux__)
#if PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS
void session_write_probe(bool joining);
#endif
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using runtime::json_quoted;

struct File {
    int fd = -1;
    ~File() {
        if (fd >= 0)
            close(fd);
    }
    bool directory(const std::filesystem::path& path) {
        if (mkdir(path.c_str(), 0700) && errno != EEXIST)
            return false;
        fd = open(path.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat s{};
        return fd >= 0 && !fstat(fd, &s) && s.st_uid == geteuid() && (s.st_mode & 0777) == 0700;
    }
};

struct Log {
    File lock;
    std::optional<runtime::FileLogSink> output;

    bool reserve(const std::string& plugin) {
        const auto base = platform::special_dir(platform::SpecialDir::logs);
        if (!base.is_absolute())
            return false;
        std::filesystem::create_directories(base);
        const auto root = base / "PulpGPU";
        File parent, folder;
        if (!parent.directory(root) || !folder.directory(root / plugin))
            return false;

        // Each slot keeps its lock inode across rotations and process exits.
        std::array<std::pair<time_t, std::string>, 8> slots;
        int i = 0;
        for (auto& [age, path] : slots) {
            path = std::to_string(i++) + ".jsonl";
            struct stat s{};
            age = fstatat(folder.fd, path.c_str(), &s, AT_SYMLINK_NOFOLLOW) ? 0 : s.st_mtime;
        }
        std::sort(slots.begin(), slots.end());
        for (const auto& slot : slots) {
            const auto& name = slot.second;
            File candidate{openat(folder.fd, (name + ".lock").c_str(),
                                  O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600)};
            struct stat s{};
            if (candidate.fd >= 0 && !fstat(candidate.fd, &s) && S_ISREG(s.st_mode) &&
                s.st_uid == geteuid() && s.st_nlink == 1 &&
                !flock(candidate.fd, LOCK_EX | LOCK_NB)) {
                std::swap(lock.fd, candidate.fd);
                output = runtime::FileLogSink::open({.directory = root / plugin,
                                                     .file_name = name,
                                                     .max_file_bytes = 256 * 1024,
                                                     .max_files = 2});
                return output.has_value();
            }
        }
        return false;
    }
};

bool label(std::string_view s) {
    if (s.empty() || s.size() > 64 || s.front() == '.' ||
        s.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._-+()") != s.npos)
        return false;
    return s.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") !=
               s.npos &&
           !s.starts_with("sk-") && !s.starts_with("ghp_") && !s.starts_with("Bearer ");
}

const char* engine(GpuAudioEngine e) {
    return e == GpuAudioEngine::Gpu ? "gpu" : e == GpuAudioEngine::Cpu ? "cpu" : "unknown";
}

const char* kind(GpuAudioProgramKind m) {
    static constexpr const char* names[] = {"unknown", "convolution", "spectral", "neural",
                                            "neural_a2"};
    const auto i = static_cast<size_t>(m);
    return m == GpuAudioProgramKind::Custom ? "custom" : names[i < std::size(names) ? i : 0];
}

std::string identity(const GpuAudioSessionInfo& i) {
    runtime::CheckedTextStream out;
    out << R"({"adapter":"unavailable","backend":"unavailable","driver":"unavailable",)"
        << R"("device_loss":"unavailable","gpu_errors":"unavailable",)"
        << "\"schema\":1,\"plugin\":" << json_quoted(i.plugin)
        << ",\"version\":" << json_quoted(i.version) << ",\"format\":" << json_quoted(i.format)
        << ",\"host\":" << json_quoted(i.host)
        << ",\"host_version\":" << json_quoted(i.host_version) << ",\"channels\":" << i.channels
        << ",\"model\":" << json_quoted(kind(i.model)) << ",\"model_sha256\":"
        << json_quoted(runtime::hex_encode(i.model_sha256.data(), i.model_sha256.size()))
        << ",\"requested\":" << json_quoted(engine(i.requested)) << ",\"prepared_a2_refusal\":"
        << (i.prepared_a2.requested ? json_quoted(gpu_a2_refusal_name(i.prepared_a2.refusal))
                                    : "null");
    return out.str();
}

template <class E, size_t N> std::string reason(E code, const std::array<const char*, N>& names) {
    const auto i = static_cast<size_t>(code);
    return json_quoted(i < N ? names[i] : "unknown");
}

constexpr auto recovery = std::array{"none",
                                     "sequence_gap",
                                     "input_saturated",
                                     "provider_failure",
                                     "provider_lost",
                                     "offline_fence",
                                     "invalid_callback",
                                     "provider_unresponsive",
                                     "provider_reacquired",
                                     "sustained_deadline_misses"};
constexpr auto refused = std::array{"none",
                                    "no_adapter",
                                    "software_adapter_only",
                                    "disabled_by_env",
                                    "forced_unavailable",
                                    "forced_software",
                                    "device_init_failed",
                                    "device_lost",
                                    "not_prepared",
                                    "no_device_layer",
                                    "not_calibrated"};

struct Sample {
    GpuAudioStatus s;
    GpuAudioUnavailableReason unavailable;
    uint64_t gpu;
    uint64_t late;
    std::array<uint64_t, 4> arrivals;
    auto state() const {
        return std::tie(s.selected_engine, s.provider_state, s.provider, s.recovery_reason, s.epoch,
                        unavailable, s.sample_rate, s.block_size, s.latency_samples);
    }
    auto counters() const {
        return std::tie(arrivals, gpu, s.produced_blocks, s.fallback_blocks, s.missed_blocks, late,
                        s.shadow_late_blocks, s.resynced_blocks, s.reacquire_attempts);
    }
};

struct History {
    Sample saved{}, last{};
    Clock::time_point written{};
    bool first = true;
    double worst_us = 0;
    uint64_t worst_delivery = 0, worst_reacquire = 0;

    std::string record(Sample now, bool stopping) {
        const auto& s = now.s;
        worst_us = std::max(worst_us, s.last_block_us);
        worst_delivery = std::max(worst_delivery, s.last_delivery_ns);
        worst_reacquire = std::max(worst_reacquire, s.last_reacquire_to_gpu_ns);
        const bool fault = now.arrivals[0] != last.arrivals[0] ||
                           s.fallback_blocks != last.s.fallback_blocks ||
                           s.missed_blocks != last.s.missed_blocks || now.late != last.late ||
                           s.resynced_blocks != last.s.resynced_blocks ||
                           s.shadow_late_blocks != last.s.shadow_late_blocks;
        const auto tick = Clock::now();
        const bool change = first || saved.state() != now.state() || (fault && !in_fault) ||
                            (now.late && !saved.late) || (now.arrivals[0] && !saved.arrivals[0]);
        last = now;
        in_fault = fault;
        if (!change && (saved.counters() == now.counters() || (!stopping && tick - written < 10s)))
            return {};
        const auto cause = now.arrivals[0] > saved.arrivals[0]                 ? "late_arrival"
                           : now.late > saved.late                             ? "late_rejected"
                           : s.resynced_blocks > saved.s.resynced_blocks       ? "late_resync"
                           : s.shadow_late_blocks > saved.s.shadow_late_blocks ? "shadow_late"
                           : s.missed_blocks > saved.s.missed_blocks           ? "gpu_miss"
                           : s.fallback_blocks > saved.s.fallback_blocks       ? "fallback"
                                                                               : "none";
        const auto& a = now.arrivals;
        const auto utc = std::chrono::system_clock::now().time_since_epoch();
        runtime::CheckedTextStream out;
        out << ",\"utc_ms\":" << std::chrono::duration_cast<std::chrono::milliseconds>(utc).count()
            << ",\"event\":"
            << json_quoted(first    ? "start"
                           : change ? "change"
                                    : "progress")
            << ",\"observation\":" << json_quoted(cause)
            << ",\"running\":" << json_quoted(engine(s.selected_engine))
            << ",\"provider\":" << int(s.provider) << ",\"state\":" << int(s.provider_state)
            << ",\"epoch\":" << s.epoch << ",\"sample_rate\":" << s.sample_rate
            << ",\"block_size\":" << s.block_size << ",\"latency_samples\":" << s.latency_samples
            << ",\"lead_blocks\":" << s.prepared_lead_blocks
            << ",\"lead_samples\":" << uint64_t(s.prepared_lead_blocks) * s.block_size
            << ",\"arrival_late\":" << a[0] << ",\"arrival_due_next\":" << a[1]
            << ",\"arrival_one_spare\":" << a[2] << ",\"arrival_two_plus\":" << a[3]
            << ",\"gpu_blocks\":" << now.gpu << ",\"cpu_fallback_blocks\":" << s.fallback_blocks
            << ",\"missed_blocks\":" << s.missed_blocks << ",\"late_rejected\":" << now.late
            << ",\"shadow_late\":" << s.shadow_late_blocks << ",\"resynced\":" << s.resynced_blocks
            << ",\"worst_sampled_worker_us\":" << worst_us
            << ",\"worst_sampled_delivery_ns\":" << worst_delivery
            << ",\"worst_sampled_reacquire_ns\":" << worst_reacquire
            << ",\"recovery\":" << reason(s.recovery_reason, recovery)
            << ",\"unavailable\":" << reason(now.unavailable, refused) << "}";
        first = false;
        saved = now;
        written = tick;
        return out.str();
    }
    bool in_fault = false;
};
} // namespace

struct GpuAudioSession::Writer {
    detail::WorkerWake wake;
    std::thread thread;

    void run(const GpuAudioTransport& transport, const std::string& plugin,
             std::string prefix) noexcept {
        try {
            Log log;
            if (!log.reserve(plugin))
                return;
            const auto id = runtime::secure_random_bytes(16);
            if (!id)
                return;
            const auto& system = runtime::get_system_info();
            prefix += ",\"session\":" + json_quoted(runtime::hex_encode(*id)) +
                      ",\"os\":" + json_quoted(system.os_name + " " + system.os_version) +
                      ",\"mac_model\":" + json_quoted(detail::a2_machine().hardware_model) +
                      ",\"sdk\":" + json_quoted(runtime::kSdkVersion);
            History history;
            bool final = false;
            for (;;) {
                const auto s = transport.status_snapshot();
                const Sample sample{s, transport.capability_report().unavailable_reason,
                                    transport.delivery_snapshot().gpu_blocks,
                                    s.terminal_counts[static_cast<size_t>(
                                        GpuAudioTerminalDisposition::LateRejected)],
                                    transport.session_arrivals()};
                const auto row = history.record(sample, final);
#if PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS
                if (!row.empty())
                    session_write_probe(false);
#endif
                if (!row.empty() && !log.output->write_line(prefix + row))
                    return;
                if (final)
                    return;
                final = wake.wait_for(100ms);
            }
        } catch (...) {
            // Diagnostics must never unwind into a host thread.
        }
    }

    ~Writer() {
        if (thread.joinable()) {
            wake.post();
#if PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS
            session_write_probe(true);
#endif
            thread.join();
        }
    }
};

bool GpuAudioSession::start(const GpuAudioTransport& transport,
                            const GpuAudioSessionInfo& info) noexcept {
    stop();
    if (kind(info.model) == std::string_view("unknown") ||
        engine(info.requested) == std::string_view("unknown") ||
        info.model_sha256 == std::array<std::uint8_t, 32>{} || !label(info.plugin) ||
        !label(info.version) || !label(info.format) || !label(info.host) ||
        !label(info.host_version) || !info.channels)
        return false;
    try {
        auto writer = std::make_unique<Writer>();
        writer->thread = std::thread(&Writer::run, writer.get(), std::cref(transport),
                                     std::string(info.plugin), identity(info));
        writer_ = std::move(writer);
        return true;
    } catch (...) {
        return false;
    }
}
#else
struct GpuAudioSession::Writer {};
bool GpuAudioSession::start(const GpuAudioTransport&, const GpuAudioSessionInfo&) noexcept {
    return false;
}
#endif

GpuAudioSession::GpuAudioSession() noexcept = default;
GpuAudioSession::~GpuAudioSession() = default;
void GpuAudioSession::stop() noexcept {
    writer_.reset();
}

} // namespace pulp::gpu_audio
