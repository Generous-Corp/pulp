#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <semaphore>
#include <thread>
#include <vector>

#include <pulp/audio/buffer.hpp>
#include <pulp/audio/planar_audio_ring_buffer.hpp>
#include <pulp/audio/workgroup.hpp>
#include <pulp/gpu_audio/gpu_audio_capability.hpp>
#include <pulp/gpu_audio/gpu_audio_node.hpp>
#include <pulp/gpu_audio/gpu_audio_status.hpp>

#if PULP_GPU_AUDIO_SESSIONS
#include <pulp/gpu_audio/gpu_a2.hpp>
#include <pulp/gpu_audio/gpu_audio_program.hpp>
#include <array>
#include <string_view>
#endif

namespace pulp::gpu_audio {

namespace detail {
struct RealtimeGpuHealth;
struct GpuAudioTransportDiagnostics;
struct SharedIoCompletionNotifier;
class WorkerWake;
} // namespace detail

/// Where one process() call sits in its host callback. A caller that runs
/// several fixed-size blocks per host callback passes the same start and gap
/// for each of them: they share the callback's time and do not get a gap each.
/// The start also says which blocks belong together: a GPU result counts as on
/// time for any of them only if it was there at the first one, so give every
/// callback its own start. Times are std::chrono::steady_clock nanoseconds.
struct GpuAudioCallbackTiming {
    std::uint64_t callback_start_ns = 0;
    /// Shortest time between the starts of any two neighbouring callbacks that
    /// run blocks, from this callback through the one that takes this block's
    /// result, `lead_blocks` blocks later. The time to the next callback alone
    /// is not enough: a host may run a later one sooner. Leave it zero when no
    /// such bound is known; the block then has no deadline.
    std::uint64_t min_callback_gap_ns = 0;
    /// Blocks this same callback still runs after this one.
    std::uint32_t blocks_after = 0;
    /// Most blocks any one of those callbacks runs. A later callback that ran more would
    /// need the result sooner than computed.
    std::uint32_t max_blocks_per_callback = 1;
};

/// Fixed-latency real-time transport between the audio thread and a non-RT
/// worker that runs a GpuAudioNode.
///
/// The audio thread calls process(): it writes the input block into a lock-free
/// ring and reads a block that was produced `latency_blocks` ago from a second
/// ring — it never waits on, allocates for, or synchronizes with the GPU. A
/// separate non-RT context calls pump() to drain the input ring, run the node,
/// and fill the output ring. Config::run_worker_thread can drive pump() from an
/// internal non-RT worker; exposing pump() directly keeps the scheduling logic
/// deterministically testable and supports an externally owned service worker.
///
/// Latency is established by priming the output ring with `latency_blocks` of
/// silence at prepare(); the host is told `latency_samples()` for PDC.
class GpuAudioTransport {
  public:
    // The node's descriptor is the single source of truth for channels, block
    // size, and latency. Config only carries transport knobs.
    struct Config {
        uint32_t ring_blocks = 4; // ring capacity, in blocks (>= latency+2)
        // Spawn an internal non-RT worker thread that drives pump(). By default
        // the worker polls the input ring, so the RT path stays fully decoupled
        // and lock-free. When false, the caller drives pump() (deterministic
        // tests / custom worker integration).
        bool run_worker_thread = false;
        // Opt-in: the RT process() posts a semaphore after each input write,
        // and a provider that installs a completion notifier posts it when a
        // completion may be ready. The worker waits on it, with the poll
        // interval as a fallback timeout only, instead of sleeping a full
        // quantum. Posting never allocates or blocks, but while the worker is
        // parked it is a kernel call (a Mach semaphore signal on macOS, the
        // platform's semaphore wake elsewhere) on the audio thread every
        // block, so it is off by default and the default RT path makes no
        // syscall. No shipped provider
        // installs a completion notifier yet, so today the worker still finds
        // completions by polling. Only meaningful when run_worker_thread is true.
        bool wake_on_write = false;
        // Optional macOS Audio Workgroup for the owned submission worker. The
        // handle is borrowed by the transport and must remain valid until
        // release(). This is an experiment switch: Dawn encode/submit still
        // runs on the worker and is not claimed to be realtime-safe.
        void* audio_workgroup = nullptr;
        bool join_audio_workgroup = false;
        /// AutoReacquire lets the worker replace a fenced node's provider while
        /// the callback stays on its prepared fallback: it releases the old
        /// provider within `reacquire_release_budget_ns`, prepares a new one,
        /// and opens a new delivery epoch on the same stream. An offline fence
        /// is never re-acquired. Only nodes with a realtime GPU path that can
        /// re-acquire honour it; capability_report().recovery_policy reports
        /// the policy in effect for the prepared node.
        GpuAudioRecoveryPolicy recovery_policy = GpuAudioRecoveryPolicy::Manual;
        /// Budget for releasing the old provider. One that cannot drain in
        /// time has its device destroyed and stays owned (quarantined) until a
        /// later release completes it.
        std::uint64_t reacquire_release_budget_ns = 250'000'000;
        /// Attempts per outage. If GPU audio has not resumed after the last
        /// attempt, the transport stays on the CPU fallback until the host
        /// prepares it again.
        std::uint32_t reacquire_max_attempts = 3;
        /// The first attempt is immediate. Every attempt, successful or not,
        /// arms a wait before the next: this value after the first, five times
        /// the previous wait after each later one. With the defaults only the
        /// 100 ms and 500 ms waits occur; the count resets once GPU audio
        /// resumes.
        std::uint64_t reacquire_backoff_ns = 100'000'000;
    };

    struct Stats {
        std::uint64_t produced_blocks = 0;      // blocks the worker completed
        std::uint64_t miss_blocks = 0;          // RT reads with no ready output
        std::uint64_t input_dropped_frames = 0; // RT writes lost to a full input ring
        // Wet blocks the worker dropped to realign the stream after a miss. Each
        // miss already emitted a substitute (dry/fallback) block for that timeline
        // slot, so its late-arriving wet counterpart is redundant; dropping it
        // keeps effective latency pinned at latency_blocks instead of creeping one
        // block per miss (which would comb-filter dry against wet).
        std::uint64_t resynced_blocks = 0;
        // Worker-observed wall time. The staged path measures one process_block
        // call, including any blocking readback. The shared path measures one
        // service call that reports progress; it may cover several completions.
        // Neither interval is GPU execution time, CPU consumption, or an audio
        // deadline measurement. last is the latest recorded interval; avg is an
        // EWMA. Both remain zero until the worker first reports progress.
        double last_block_us = 0.0;
        double avg_block_us = 0.0;
        bool worker_workgroup_joined = false;
        std::uint64_t worker_workgroup_join_failures = 0;
        // Appended: the owned worker runs at QOS_CLASS_USER_INTERACTIVE
        // (macOS; false when it joined a host workgroup instead, or off Apple).
        bool worker_interactive_qos = false;
    };

    /// Selected output for prepared process() calls, not worker completions or
    /// GPU admissions. Each call contributes to exactly one counter, including
    /// a rejected view's single invalid position. Offline and unprepared calls
    /// are excluded. These counters do not identify individual stream blocks.
    struct DeliverySnapshot {
        std::uint64_t gpu_blocks = 0; // callback-side GPU path selected ready output
        // A generic node may implement process_gpu() using CPU work or internal
        // fallback. A ring delivery alone cannot establish GPU execution.
        std::uint64_t worker_output_blocks = 0;
        std::uint64_t cpu_fallback_blocks = 0;
        std::uint64_t silence_blocks = 0;
        std::uint64_t passthrough_blocks = 0;
        std::uint64_t priming_blocks = 0;
        std::uint64_t invalid_blocks = 0;
    };

    GpuAudioTransport();
    ~GpuAudioTransport();

    GpuAudioTransport(const GpuAudioTransport&) = delete;
    GpuAudioTransport& operator=(const GpuAudioTransport&) = delete;

    /// Non-RT. `node` must outlive the transport and already be prepared. The
    /// node's descriptor supplies channels/block-size/latency; `config` only
    /// carries transport knobs. Returns false if the descriptor is invalid
    /// (zero channels/block, input!=output channels), ring_blocks is too small
    /// for the latency, or the miss policy is CpuFallback without both
    /// `supports_cpu_fallback` and a true `cpu_fallback_prepared()` witness.
    /// The witness must describe the allocation-free, latency-aligned fallback
    /// built by the node's host-thread preparation. Callback and external pump
    /// callers must be stopped before preparation; an already-prepared shared
    /// node retains its sequence and fallback history across transport
    /// preparation.
    bool prepare(GpuAudioNode* node, const Config& config);
    void release() noexcept;

    bool is_prepared() const noexcept {
        return prepared_;
    }
    uint32_t latency_samples() const noexcept {
        return latency_blocks_ * block_size_;
    }

    /// Real-time-safe. Writes `n` input frames to the worker and reads the
    /// `latency_blocks`-delayed output. `n` must equal block_size. On a miss
    /// (worker not ready) the node's MissPolicy fills `output`. No allocation,
    /// locking, or blocking. Calls to process() and process_offline() share one
    /// callback timeline and must never overlap. A rejected view emits silence
    /// and advances one zero-input position through the prepared fallback and
    /// delay state, preserving the due position of subsequent valid audio.
    void process(const audio::BufferView<const float>& input, audio::BufferView<float>& output,
                 uint32_t n) noexcept;

    /// As above, and tells a node that schedules by time when this block's
    /// result is due. Without it, or with inconsistent values, the node knows
    /// no deadline; it never guesses one. Audio is the same either way for a
    /// node that does not use deadlines.
    void process(const audio::BufferView<const float>& input, audio::BufferView<float>& output,
                 uint32_t n, const GpuAudioCallbackTiming& timing) noexcept;

    /// Offline / faster-than-real-time render path. NOT real-time-safe — it
    /// drives the node SYNCHRONOUSLY on the calling thread (blocking GPU readback
    /// is fine here: an offline bounce has no real-time deadline) so the actual
    /// node output is captured instead of the async misses that an offline render
    /// would otherwise hit (the host calls process faster than the wall-clock-paced
    /// worker can keep up). Preserves the SAME fixed latency as process() (the
    /// primed output ring), so a host that compensates for `latency_samples()`
    /// stays sample-aligned between realtime playback and an offline bounce. While
    /// this is in use the background worker yields (a shared mutex serializes node
    /// access); switch back to process() to resume async realtime operation. `n`
    /// must equal block_size. The experimental shared provider is fenced into
    /// continuously primed CPU fallback here; a new host preparation is required
    /// before it may admit GPU work again. The callback must already be stopped
    /// before crossing this non-RT boundary.
    void process_offline(const audio::BufferView<const float>& input,
                         audio::BufferView<float>& output, uint32_t n) noexcept;

    /// Non-RT worker step: drain ready input blocks, run the node, fill output.
    /// Processes at most `max_blocks` blocks (0 == as many as are ready).
    void pump(uint32_t max_blocks = 0) noexcept;

    Stats stats() const noexcept;

    /// Allocation-free host/UI snapshot with stable, versioned field
    /// semantics.  This is a projection of the transport and capability
    /// snapshots; it does not claim that a GPU result met an audio deadline.
    ///
    /// Node health is folded in: a fenced or provider-lost node reports
    /// `Degraded` or `Unavailable` with its first latched recovery reason,
    /// sequence, epoch and terminal counts. The serialized worker samples the
    /// node after every pump (a realtime node after its service step, a staged
    /// node through its own status_snapshot()), and prepare() and the offline
    /// fence sample it too. This call reads only the transport's coherent
    /// copies of that sample and of the prepared configuration, never the
    /// node, so it stays safe from any host or UI thread even while the node is
    /// re-prepared or destroyed. It may trail the node by at most one pump.
    GpuAudioStatus status_snapshot() const noexcept;

#if PULP_GPU_AUDIO_SESSIONS
    std::uint64_t session_neural_rejections() const noexcept;
    std::array<std::uint64_t, 4> session_arrivals() const noexcept;
#endif

    /// Allocation-free independent atomic loads: approximate while process()
    /// runs, exact once its caller has stopped. No coherent multi-field instant
    /// is promised. Successful prepare() resets counters; release() and a false
    /// prepare() result preserve them, although failed preparation leaves the
    /// transport unprepared. Preparation/destruction must not race readers.
    DeliverySnapshot delivery_snapshot() const noexcept;

    /// Host/UI-only snapshot of the prepared integration path. This is
    /// allocation-free and does not touch the callback timeline. Provider
    /// identity is Unknown when a generic staged node cannot establish it.
    /// Like status_snapshot(), it reads a copy taken at prepare() and never
    /// the node.
    GpuAudioCapabilityReport capability_report() const noexcept;

    /// The longest the owned worker waits between service steps when nothing
    /// wakes it: its fallback timer. Pure, so a host or test can reason about
    /// the worker's cadence without running it. With `completion_notifier` the
    /// provider wakes the worker itself and the fallback only covers a missed
    /// post, so it is one block; otherwise it is a quarter block. Truncated to
    /// whole microseconds, at least 1 us, and capped at 2000 us, so a long
    /// block never stretches the fallback past that.
    static std::chrono::microseconds worker_fallback_interval(double sample_rate,
                                                              std::uint32_t block_size,
                                                              bool completion_notifier) noexcept;

  private:
    // Undo the worker-pipelining opt-in prepare() bound, if any. Host thread,
    // no worker running.
    void release_pipeline_hosting() noexcept;
    using TrialDeliveryFn = void (*)(void*, std::uint64_t, std::uint8_t, std::uint64_t,
                                     std::uint64_t, std::uint64_t) noexcept;
    friend bool configure_gpu_audio_transport_trial_observer(GpuAudioTransport&, void*,
                                                             TrialDeliveryFn) noexcept;

    GpuAudioNode* node_ = nullptr;
    // Derived from the node descriptor + config at prepare(); authoritative for
    // the RT path so it never calls the (allocating) descriptor().
    uint32_t channels_ = 0;
    uint32_t block_size_ = 0;
    uint32_t sample_rate_ = 0;
    uint32_t latency_blocks_ = 0;
    uint32_t ring_blocks_ = 0;
    // Fails closed until prepare() copies the node's declared policy in.
    MissPolicy miss_policy_ = MissPolicy::Silence;
    bool prepared_ = false;

    void reset_staged_transport_state() noexcept;
    // Callback timeline only. Records whether `sequence`'s input block was
    // dropped and returns whether the block due now (`latency_blocks` earlier)
    // was.
    bool record_dropped_slot(std::uint64_t sequence, bool dropped) noexcept;
    void process_shared(const audio::BufferView<const float>&, audio::BufferView<float>&,
                        std::uint32_t, std::uint64_t, bool input_valid,
                        std::uint64_t callback_start_ns, bool count_delivery) noexcept;
    void process_realtime_position(const audio::BufferView<const float>&, audio::BufferView<float>&,
                                   std::uint32_t, std::uint64_t, bool input_valid,
                                   std::uint64_t callback_start_ns) noexcept;
    void process_offline_position(const audio::BufferView<const float>&, audio::BufferView<float>&,
                                  std::uint32_t, std::uint64_t, bool input_valid) noexcept;
    void process_invalid_position(audio::BufferView<float>&, std::uint64_t, bool offline) noexcept;
    void publish_trial_delivery(std::uint64_t sequence, std::uint8_t disposition,
                                std::uint64_t callback_start_ns, std::uint64_t callback_end_ns,
                                std::uint64_t result_visible_ns) noexcept;
    void record_delivery(std::uint8_t disposition, bool worker_output) noexcept;

    audio::PlanarAudioRingBuffer input_ring_;
    audio::PlanarAudioRingBuffer output_ring_;

    audio::Buffer<float> worker_in_;
    audio::Buffer<float> worker_out_;
    // Callback-owned scratch for rejected views. Zero input advances every
    // stateful delay/history position without reading the malformed input.
    audio::Buffer<float> rejected_input_;
    audio::Buffer<float> rejected_output_;
    std::vector<const float*> rejected_input_ptrs_;
    std::vector<float*> rejected_output_ptrs_;
    // Stable channel-pointer arrays for the worker views (BufferView holds the
    // array by reference, so it must outlive the views).
    std::vector<float*> in_fptrs_;
    std::vector<const float*> in_cptrs_;
    std::vector<float*> out_fptrs_;

    std::atomic<std::uint64_t> produced_blocks_{0};
    std::atomic<std::uint64_t> miss_blocks_{0};
    std::atomic<std::uint64_t> input_dropped_blocks_{0}; // whole-block input drops
    std::atomic<std::uint64_t> resynced_blocks_{0};      // late wet blocks dropped to realign
    std::atomic<std::uint64_t> delivery_gpu_{0}, delivery_worker_{0}, delivery_fallback_{0},
        delivery_silence_{0}, delivery_passthrough_{0}, delivery_priming_{0}, delivery_invalid_{0};
    // Resync debt: output slots a miss already substituted for, whose late wet
    // counterparts must still be dropped to realign the stream. Incremented on a
    // miss, decremented as those blocks are drained. Touched ONLY by process() on
    // the audio thread, so it needs no atomicity — counting misses explicitly
    // (rather than inferring "excess ring depth") keeps the drain immune to a
    // worker that races a fresh block in before the RT read of the same call.
    std::uint64_t blocks_owed_ = 0;
    // One flag per callback slot over a window of latency_blocks + 1, sized at
    // prepare(): set when that slot's input block was dropped on a full input
    // ring. Its wet block will never exist, so the callback `latency_blocks`
    // later substitutes without reading the ring and without adding resync
    // debt; reading there would return the next slot's block early and shift
    // the stream ahead of the declared latency. Written and read only on the
    // callback timeline.
    std::vector<std::uint8_t> dropped_slots_;
    // Per-block worker timing, published as integer nanoseconds for lock-free
    // reads by the UI thread (double isn't reliably lock-free).
    std::atomic<std::uint64_t> last_block_ns_{0};
    std::atomic<std::uint64_t> avg_block_ns_{0};

    // Optional internal worker. The worker polls the input ring; the RT path
    // never touches these.
    void worker_loop() noexcept;
    std::thread worker_;
    std::atomic<bool> worker_running_{false};
    std::chrono::microseconds poll_interval_{200};
    void* audio_workgroup_ = nullptr;
    bool join_audio_workgroup_ = false;
    std::atomic<bool> worker_workgroup_joined_{false};
    std::atomic<std::uint64_t> worker_workgroup_join_failures_{0};
    std::atomic<bool> worker_interactive_qos_{false};

    // Wake-on-write (Config::wake_on_write, opt-in). The RT process() posts
    // `wake_` after each input write, and an installed completion notifier
    // posts it from the provider's callback thread; the worker waits on it
    // (bounded by poll_interval_) instead of always sleeping the full quantum.
    // A post never allocates or blocks, but signals the kernel while the
    // worker is parked. When off, worker_loop() sleeps the poll interval.
    bool wake_on_write_ = false;
    std::unique_ptr<detail::WorkerWake> wake_; // allocated at construction
    // Provider completion events, routed to `wake_` while the owned worker
    // runs. Installed at prepare(), cleared in release() after the join.
    bool (*realtime_gpu_set_notifier_)(void*,
                                       detail::SharedIoCompletionNotifier) noexcept = nullptr;
    bool completion_notifier_installed_ = false;
    static void notify_worker(void* self) noexcept;

    // Private callback-side GPU path captured at prepare() from the concrete
    // node. These are plain function pointers so the RT process path does not
    // allocate, lock, or touch a public base-class extension.
    void* realtime_gpu_context_ = nullptr;
    std::uint8_t (*realtime_gpu_process_)(void*, const audio::BufferView<const float>&,
                                          audio::BufferView<float>&, std::uint32_t, std::uint64_t,
                                          bool, std::uint64_t) noexcept = nullptr;
    std::uint32_t (*realtime_gpu_service_)(void*, std::uint64_t) noexcept = nullptr;
    bool (*realtime_gpu_fence_)(void*) noexcept = nullptr;
    void (*realtime_gpu_delivered_)(void*, std::uint64_t, std::uint8_t, std::uint64_t,
                                    std::uint64_t) noexcept = nullptr;
    // Serialized non-RT health read for the same context. The worker
    // republishes every node health sample, and prepare()/release() publish
    // the prepared configuration, into `diagnostics_`; status_snapshot() and
    // capability_report() read only those copies. Allocated at construction.
    bool (*realtime_gpu_health_)(const void*, detail::RealtimeGpuHealth&) noexcept = nullptr;
    bool sample_staged_health_ = false;
    std::unique_ptr<detail::GpuAudioTransportDiagnostics> diagnostics_;
    void refresh_node_health() noexcept;
    void publish_prepared_configuration() noexcept;

    // Worker-only re-acquire steward (Config::recovery).
    void steward_reacquire() noexcept;
    bool (*realtime_gpu_reprepare_)(void*, std::uint64_t) noexcept = nullptr;
    GpuAudioRecoveryPolicy recovery_policy_ = GpuAudioRecoveryPolicy::Manual;
    std::uint64_t reacquire_budget_ns_ = 0;
    std::uint32_t reacquire_max_attempts_ = 0;
    std::uint64_t reacquire_backoff_ns_ = 0;
    std::uint32_t reacquire_round_ = 0;   // failed attempts in this outage
    std::uint64_t outage_started_ns_ = 0; // worker's first sight of the fence
    std::uint64_t next_reacquire_ns_ = 0;
    // A success armed resume_pending_from_ns_; once the callback clears it the
    // re-acquired epoch has delivered GPU audio, even if a new fault latched
    // before the worker saw the healthy state.
    bool resume_armed_ = false;
    std::atomic<std::uint64_t> reacquire_attempts_{0};
    std::atomic<std::uint64_t> reacquire_successes_{0};
    std::atomic<std::uint64_t> last_reacquire_to_gpu_ns_{0};
    // Outage start of a successful re-acquire whose first GPU block the
    // callback has not delivered yet; the callback measures and clears it.
    std::atomic<std::uint64_t> resume_pending_from_ns_{0};
    std::uint64_t callback_sequence_ = 0; // one monotonic RT/offline callback timeline
    bool realtime_gpu_fenced_for_offline_ = false;
    // Optional node hook bracketing each offline run; `realtime_gpu_offline_`
    // is set by its first block and cleared by the next realtime callback.
    void (*realtime_gpu_offline_render_)(void*, bool) noexcept = nullptr;
    bool realtime_gpu_offline_ = false;
    // Optional node hook taking the timing of the process() call that follows.
    void (*realtime_gpu_callback_timing_)(void*, const GpuAudioCallbackTiming&) noexcept = nullptr;
    // Optional node hook, called by the worker thread before its first pump if
    // it got neither the audio workgroup nor the interactive priority.
    void (*realtime_gpu_worker_priority_missing_)(void*) noexcept = nullptr;

    // Synchronous (offline) drive. When `synchronous_` is set, the background
    // worker yields and process_offline() pumps the node inline under
    // `pump_mutex_`; the realtime process() clears the flag so the worker
    // resumes. `pump_mutex_` only ever contends between the offline path and the
    // worker (both off the audio thread) — process() never takes it, so the
    // realtime path stays lock-free.
    std::atomic<bool> synchronous_{false};
    std::mutex pump_mutex_;

    // Host-only P4 trial observer. The observer is installed before the
    // callback starts and must itself be realtime-safe. The default runtime
    // path leaves it null, so this adds no hot-path work for normal users.
    void* trial_observer_context_ = nullptr;
    TrialDeliveryFn trial_observer_ = nullptr;

    // True only while the hosted node pipelines its worker
    // (worker_pipeline_blocks > 0 after the opt-in at prepare()). release()
    // opts such a node back out; any other node is never touched there, so a
    // host may destroy it before release().
    bool pipeline_hosted_ = false;
};

#if PULP_GPU_AUDIO_SESSIONS
/// Supply public display labels only. No file, account or project metadata.
struct GpuAudioSessionInfo {
    std::string_view plugin, version, format, host, host_version;
    std::uint32_t channels = 0;
    GpuAudioProgramKind model = GpuAudioProgramKind::Unknown;
    std::array<std::uint8_t, 32> model_sha256{};
    GpuAudioEngine requested = GpuAudioEngine::Gpu;
    GpuA2Status prepared_a2{};
};

/// Control thread only. Declare after the transport. Stop before preparing
/// or releasing it. Destruction joins the writer. No audio samples are saved.
class GpuAudioSession {
  public:
    GpuAudioSession() noexcept;
    ~GpuAudioSession();
    /// Copies labels before returning. True means the worker started.
    bool start(const GpuAudioTransport&, const GpuAudioSessionInfo&) noexcept;
    void stop() noexcept;

  private:
    struct Writer;
    std::unique_ptr<Writer> writer_;
};

#endif
} // namespace pulp::gpu_audio
