#include "detail/callback_deadline.hpp"
#include "detail/gpu_compute_acquisition.hpp"
#include "detail/gpu_neural_model.hpp"
#include "detail/gpu_neural_realtime_test_access.hpp"
#include "detail/neural_input_sanitizer.hpp"
#include "detail/neural_processor.hpp"
#include "detail/neural_shadow_worker.hpp"
#include "detail/realtime_gpu_audio_path.hpp"
#include "detail/realtime_gpu_health_mirror.hpp"
#include "detail/shared_io_execution_contract.hpp"
#include "detail/shared_io_stamped_bridge.hpp"
#include "detail/shared_io_watchdog.hpp"

#include <pulp/gpu_audio/gpu_audio_transport.hpp>
#include <pulp/gpu_audio/gpu_neural_realtime_node.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace pulp::gpu_audio {
namespace {
using Bridge = detail::SharedIoStampedBridge;
using Terminal = detail::StreamingBackendTerminalDisposition;

std::uint64_t now_ns() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

} // namespace

struct GpuNeuralRealtimeNode::Impl {
    struct Pending {
        detail::StreamingBlockStamp stamp{};
        std::uint64_t deadline_ns = 0; // see StreamingBlock
        std::vector<float> input, output;
        Terminal disposition = Terminal::Cancelled;
        bool occupied = false;
        bool done = false;
        // The worker's completion count when this block was admitted.
        std::uint64_t completions_at_admit = 0;

        void reset() noexcept {
            stamp = {};
            deadline_ns = 0;
            disposition = Terminal::Cancelled;
            occupied = false;
            done = false;
            completions_at_admit = 0;
        }
    };

    Config config;
    GpuNeuralModelHandle model;
    bool model_owner = false;

    // Built-in CPU shadow: one published processor per channel, a ring of
    // `lead_blocks` staged results, and the block due this callback.
    std::vector<std::unique_ptr<detail::NeuralProcessor>> processors;
    std::vector<float> shadow_ring, shadow_due, shadow_input;
    std::uint32_t shadow_cursor = 0;
    std::uint64_t shadow_sequence = 0;
    bool shadow_published = false;
    bool test_skip_publish = false;

    // GPU delivery, present only while a backend is prepared. A fence
    // quiesces the backend but keeps the bridge, so the callback stays on the
    // fenced shared path; `backend_quiesced` records that the kernel is gone.
    bool backend_active = false;
    // Even a partial prepare can retain leases until release succeeds.
    bool backend_release_pending = false;
    bool production_backend = false; // cached at prepare; read by host threads
    // Why a GPU family runs on the CPU after prepare(); None otherwise.
    GpuAudioUnavailableReason unavailable_reason = GpuAudioUnavailableReason::None;
    // config.prewarm_blocks, or more when the active backend needs it.
    std::uint32_t warm_up_blocks = 0;
    bool backend_forced_off = false; // GPU audio was switched off at prepare()
    // Reported by the active backend's provider; cached at prepare.
    detail::SharedIoProviderIdentity provider_identity;
    std::atomic<bool> backend_quiesced{false};
    // Prewarm leases outlive any failed prewarm until the backend releases.
    std::vector<float> prewarm_input, prewarm_output;
    std::unique_ptr<Bridge> bridge;
    detail::SharedIoTelemetry telemetry;
    std::vector<float> callback_input, callback_output;
    GpuAudioCallbackTiming callback_timing; // callback only; for the next process()
    // Callback only: how many GPU results were there when the host callback
    // began. All its blocks use this one count, so a slow callback cannot turn a
    // late result into one that was on time. A timed block names its callback by
    // the start; a block without timing counts as a callback of its own.
    std::uint64_t results_at_start = 0;
    std::uint64_t results_start_ns = 0;
    bool results_counted = false;
    std::vector<Pending> pending_ring;
    Bridge::Callback callback;
    std::size_t pending_head = 0, pending_count = 0;
    std::uint64_t next_input = 0, sequence = 0, epoch = 0;

    // CPU-only delivery: no bridge and no epoch.
    std::uint64_t cpu_next_sequence = 0;
    std::atomic<std::uint64_t> cpu_blocks{0};
    std::atomic<detail::SharedIoRecoveryReason> cpu_recovery{detail::SharedIoRecoveryReason::None};
    // GPU loss and hang detection, as in GpuWaveNetRealtimeNode. The device
    // flag is written by the worker and read by host status reads. The
    // callback publishes the sequence after the last callback that finished
    // consuming its output; the watchdog counts silence in those blocks.
    std::atomic<bool> device_lost{false};
    std::atomic<std::uint64_t> callback_next{0};
    std::uint64_t watchdog_limit = 0, completion_mark = 0; // worker only
    // Worker only: completions collected since prepare(), and whether a
    // latched InputSaturated has been classified.
    std::uint64_t completions = 0;
    bool saturation_classified = false;
    // Ingress ring capacity in effect (see size_provider_watchdog()).
    std::uint32_t ring_capacity = 0;
    detail::SteadyHost steady_host;
    // Written by the worker once: the input ring saturated while the oldest
    // in-flight block had seen no completion since its admission, so the node
    // reports ProviderUnresponsive at that block.
    std::atomic<bool> saturated_unresponsive{false};
    std::atomic<std::uint64_t> unresponsive_sequence{std::numeric_limits<std::uint64_t>::max()};
    std::atomic<std::uint64_t> cpu_recovery_sequence{std::numeric_limits<std::uint64_t>::max()};

    bool prepared = false;
    PrepareError last_error = PrepareError::None;
    // Non-finite input samples replaced with zero, counted once per callback.
    std::atomic<std::uint64_t> sanitized_samples{0};
    // CPU-only path: invalid or out-of-sequence callbacks observed.
    std::atomic<std::uint64_t> contract_violations{0};

    // Shadow placement. `shadow_mode` is the policy in effect; prepare() and
    // release() set it, and an offline render moves Worker or None inline
    // until the first realtime callback after it restores `realtime_mode`.
    // Atomic because shadow_status() may read them from a host or UI thread
    // during either switch.
    std::atomic<ShadowPolicy> shadow_mode{ShadowPolicy::None};
    ShadowPolicy realtime_mode = ShadowPolicy::None;
    std::atomic<float> inline_cost_pct{-1.0f};
    float injected_cost_pct = -1.0f; // test seam; negative measures
    bool manual_shadow = false;      // test seam; no thread, pumped explicitly
    GpuNeuralModelHandle shadow_model;
    bool shadow_model_owner = false;
    std::uint64_t shadow_epoch = 0;
    std::uint64_t first_sequence = 0;
    std::vector<float> shadow_take; // Worker result copied out by the callback
    bool shadow_hit = false;
    std::atomic<std::uint64_t> shadow_delivered{0}, shadow_double_miss{0};
    // Callback-written per delivered GPU-path block, read by status_snapshot().
    detail::RecentGpuDelivery recent;
    // Declared last so its thread is joined before the processors it steps die.
    detail::NeuralShadowWorker worker;

    explicit Impl(Config source)
        : config(std::move(source)), model(config.model), shadow_model(config.shadow_model) {
        if (shadow_model == model)
            shadow_model.reset();
        if (config.max_inflight == 0)
            config.max_inflight = model != nullptr && model->backend && backend_admits(2) &&
                                          config.capacity >= config.lead_blocks + 2
                                      ? 2
                                      : 1;
    }

    // The shadow_* projection shared by status_snapshot() and the health hook
    // the transport mirrors. Counters are atomics; mode and cost change only
    // in prepare(), release() and the offline fence.
    void fill_shadow(detail::RealtimeGpuHealth& out) const noexcept {
        switch (shadow_mode.load(std::memory_order_relaxed)) {
        case ShadowPolicy::Worker:
            out.shadow_mode = GpuAudioShadowMode::Worker;
            break;
        case ShadowPolicy::None:
            out.shadow_mode = GpuAudioShadowMode::None;
            return; // None carries no shadow counts
        default:
            out.shadow_mode = GpuAudioShadowMode::Inline;
            break;
        }
        out.shadow_inline_cost_pct =
            std::max(0.0f, inline_cost_pct.load()) * static_cast<float>(config.channels);
        out.shadow_delivered_blocks = shadow_delivered.load(std::memory_order_relaxed);
        out.shadow_late_blocks = worker.late();
        out.shadow_double_miss_blocks = shadow_double_miss.load(std::memory_order_relaxed);
        out.shadow_model_differs = shadow_model != nullptr;
    }

    // Worker and None both keep the model primed on the shadow thread; only
    // Worker substitutes its results for realtime GPU misses.
    bool worker_fed() const noexcept {
        const auto mode = shadow_mode.load(std::memory_order_relaxed);
        return mode == ShadowPolicy::Worker || mode == ShadowPolicy::None;
    }

    const GpuNeuralModel& shadow_source() const noexcept {
        return shadow_model ? *shadow_model : *model;
    }

    std::uint32_t block_size() const noexcept {
        return model ? model->block_size : 0;
    }

    PrepareError config_error() const noexcept {
        const auto& c = config;
        if (model == nullptr || c.family == NeuralFamily::Unknown)
            return PrepareError::InvalidConfig;
        if (c.family != model->family)
            return PrepareError::FamilyMismatch;
        if (c.channels == 0 || c.channels > 64 || c.channels != model->channels())
            return PrepareError::ChannelMismatch;
        if (model->block_size == 0 || c.lead_blocks == 0 || c.capacity <= c.lead_blocks ||
            c.max_inflight == 0 || c.max_inflight > c.capacity - c.lead_blocks ||
            c.completion_service_wait_ns > 1'000'000 || c.miss_policy != MissPolicy::CpuFallback ||
            epoch == UINT64_MAX || sequence >= Bridge::kSequenceLimit ||
            c.prewarm_blocks >= Bridge::kSequenceLimit - sequence)
            return PrepareError::InvalidConfig;
        if (!backend_admits(c.max_inflight))
            return PrepareError::BackendInflightExceeded;
        // A2 can hand over to its CPU model at any block, so that must play.
        if (c.shadow_policy == ShadowPolicy::None && (!model->backend || a2_backend() != nullptr))
            return PrepareError::ShadowRequired;
        if (c.shadow_queue_blocks < c.lead_blocks + 2 || c.shadow_queue_blocks > 4096)
            return PrepareError::InvalidConfig;
        // A separate CPU shadow may be a cheaper model of a different
        // family, with its own state layout and history. Only the external
        // sample and channel contract must match the playback stream.
        if (shadow_model && (shadow_model->channels() != c.channels ||
                             shadow_model->block_size != model->block_size ||
                             shadow_model->sample_rate != model->sample_rate))
            return PrepareError::ShadowModelMismatch;
        return PrepareError::None;
    }

    // A node must never admit more blocks than the backend can hold: a
    // backpressure rejection would otherwise fence the GPU as a failure.
    bool backend_admits(std::uint32_t inflight) const noexcept {
        if (!model->backend)
            return true;
        return inflight <= model->backend->max_inflight();
    }

    detail::StreamingPrepareContext
    context_for(const detail::StreamingModelSpec& spec, bool worker_backend,
                const GpuNeuralModel* source = nullptr) const noexcept {
        if (source == nullptr)
            source = model.get();
        return {.spec = &spec,
                .artifact_id = source->artifact_id,
                .artifact_hash = source->artifact_sha256,
                .fallback = detail::StreamingFallbackStrategy::ContinuouslyPrimedCpuShadow,
                .max_frames = model->block_size,
                .lead_blocks = config.lead_blocks,
                .worker_backend_requested = worker_backend};
    }

    bool shadow_ready() const noexcept {
        if (!shadow_published || processors.size() != config.channels)
            return false;
        for (const auto& processor : processors)
            if (!processor->snapshot().prepared)
                return false;
        return true;
    }

    // RT-safe: the processors are published and their models allocation-free.
    void run_shadow(const float* const* inputs, std::uint32_t input_channels, float* const* outputs,
                    std::uint32_t n, std::uint64_t at) noexcept {
        for (std::uint32_t ch = 0; ch < config.channels; ++ch) {
            const float* x = shadow_input.data();
            if (ch < input_channels) {
                // Same policy as the GPU submission; process() counts it.
                const float* source = inputs[ch];
                if (detail::count_nonfinite(source, n) == 0)
                    x = source;
                else
                    (void)detail::sanitize_nonfinite(source, shadow_input.data(), n);
            } else {
                std::fill_n(shadow_input.data(), n, 0.0f);
            }
            const float* in_ptr[1] = {x};
            float* out_ptr[1] = {outputs[ch]};
            audio::BufferView<const float> in(in_ptr, 1, n);
            audio::BufferView<float> out(out_ptr, 1, n);
            processors[ch]->process_cpu(in, out, n, {.epoch = shadow_epoch, .sequence = at});
        }
    }

    // Host thread: time one block of channel 0's shadow, then restart its
    // state so the measurement leaves no trace in the stream.
    bool measure_inline_cost() {
        if (injected_cost_pct >= 0.0f) {
            inline_cost_pct = injected_cost_pct;
            return true;
        }
        const auto n = block_size();
        std::vector<float> x(n, 0.0f), y(n, 0.0f);
        const float* in_ptr[1] = {x.data()};
        float* out_ptr[1] = {y.data()};
        audio::BufferView<const float> in(in_ptr, 1, n);
        audio::BufferView<float> out(out_ptr, 1, n);
        processors[0]->process_cpu(in, out, n, {}); // warm caches
        std::array<std::uint64_t, 3> elapsed{};
        for (auto& sample : elapsed) {
            const auto start = now_ns();
            processors[0]->process_cpu(in, out, n, {});
            sample = now_ns() - start;
        }
        std::sort(elapsed.begin(), elapsed.end());
        const double period_ns = 1e9 * static_cast<double>(n) / model->sample_rate;
        inline_cost_pct = static_cast<float>(100.0 * static_cast<double>(elapsed[1]) / period_ns);
        return processors[0]->reset(detail::StreamingResetReason::TransportRestart);
    }

    // Shadow side of the Worker: one planar block through every channel.
    static void shadow_step(void* self, const float* input, float* output,
                            detail::StreamingBlockStamp stamp) noexcept {
        auto& s = *static_cast<Impl*>(self);
        const auto n = s.block_size();
        const float* inputs[64];
        float* outputs[64];
        for (std::uint32_t ch = 0; ch < s.config.channels; ++ch) {
            inputs[ch] = input + static_cast<std::size_t>(ch) * n;
            outputs[ch] = output + static_cast<std::size_t>(ch) * n;
        }
        s.run_shadow(inputs, s.config.channels, outputs, n, stamp.sequence);
    }
    // Shadow side, after an input gap. The shadow thread owns the processors
    // exclusively in Worker mode, so restarting their state there is safe.
    static void shadow_reset(void* self) noexcept {
        for (auto& processor : static_cast<Impl*>(self)->processors)
            (void)processor->reset(detail::StreamingResetReason::TransportRestart);
    }

    // Entering an offline render: park the shadow thread, finish its queued
    // work on this thread, then let the Worker's unconsumed results seed the
    // inline delay ring so the next callbacks continue the same timeline.
    void switch_worker_to_inline() noexcept {
        realtime_mode = shadow_mode.load(std::memory_order_relaxed);
        worker.pause();
        (void)worker.pump();
        const auto n = block_size();
        const auto channels = config.channels;
        const auto lead = config.lead_blocks;
        const auto block_samples = static_cast<std::size_t>(channels) * n;
        // The next callback is shadow_sequence; slot (cursor + k) must hold the
        // result for shadow_sequence - lead + k.
        for (std::uint32_t k = 0; k < lead; ++k) {
            float* slot = shadow_ring.data() + ((shadow_cursor + k) % lead) * block_samples;
            std::fill_n(slot, block_samples, 0.0f);
            if (shadow_sequence + k < first_sequence + lead)
                continue;
            const auto target = shadow_sequence + k - lead;
            detail::StreamingBlockStamp stamp;
            while (const float* result = worker.front(stamp)) {
                if (stamp.epoch == shadow_epoch && stamp.sequence < target) {
                    worker.pop_front();
                    continue;
                }
                if (stamp.epoch == shadow_epoch && stamp.sequence == target) {
                    std::copy_n(result, block_samples, slot);
                    worker.pop_front();
                }
                break;
            }
        }
        // Results for slots that already passed are no longer needed.
        detail::StreamingBlockStamp stale;
        while (worker.front(stale) != nullptr)
            worker.pop_front();
        shadow_mode = ShadowPolicy::Inline;
    }

    // The first realtime callback after an offline render: the reverse of
    // switch_worker_to_inline(). The inline ring's pending results move to
    // the Worker's egress, and the parked thread resumes after the last
    // block the inline model ran. Copies only, on the audio thread.
    void switch_inline_to_worker() noexcept {
        const auto n = block_size();
        const auto lead = config.lead_blocks;
        const auto block_samples = static_cast<std::size_t>(config.channels) * n;
        // Slot (cursor + k) holds the result for shadow_sequence - lead + k.
        for (std::uint32_t k = 0; k < lead; ++k) {
            if (shadow_sequence + k < first_sequence + lead)
                continue;
            const float* slot = shadow_ring.data() + ((shadow_cursor + k) % lead) * block_samples;
            (void)worker.publish_output(
                {.epoch = shadow_epoch, .sequence = shadow_sequence - lead + k}, slot);
        }
        shadow_hit = false;
        worker.resume(shadow_sequence);
        shadow_mode = realtime_mode;
    }

    void fail(detail::SharedIoRecoveryReason reason,
              std::uint64_t at = std::numeric_limits<std::uint64_t>::max()) noexcept {
        if (bridge) {
            bridge->request_recovery(reason, at);
            return;
        }
        auto expected = detail::SharedIoRecoveryReason::None;
        if (cpu_recovery.compare_exchange_strong(expected, reason, std::memory_order_acq_rel))
            cpu_recovery_sequence.store(at, std::memory_order_release);
    }

    const detail::A2StreamingBackend* a2_backend() const noexcept {
        return model ? dynamic_cast<const detail::A2StreamingBackend*>(model->backend.get())
                     : nullptr;
    }

    bool prewarm_backend(detail::StreamingBackend& backend) {
        const auto count = static_cast<std::size_t>(config.channels) * block_size();
        prewarm_input.assign(count, 0.0f);
        prewarm_output.assign(count, 0.0f);
        for (std::uint32_t block = 0; block < warm_up_blocks; ++block) {
            const detail::StreamingBlock request{
                .stamp = {.epoch = epoch, .sequence = sequence + block},
                .input = prewarm_input,
                .output = prewarm_output,
                .input_channels = config.channels,
                .output_channels = config.channels,
                .frames = block_size(),
                .input_channel_stride = block_size(),
                .output_channel_stride = block_size(),
                .deadline_ns = std::numeric_limits<std::uint64_t>::max()};
            if (backend.enqueue(request) != detail::StreamingAdmission::Accepted)
                return false;
            const auto deadline = now_ns() + 2'000'000'000ull;
            detail::StreamingTerminal terminal;
            bool received = false;
            while (now_ns() < deadline) {
                (void)backend.service_until(now_ns());
                if (backend.receive(terminal)) {
                    received = terminal.stamp == request.stamp &&
                               terminal.disposition == Terminal::Completed;
                    break;
                }
                std::this_thread::yield();
            }
            if (!received)
                return false;
        }
        return true;
    }

    bool initialize_bridge() {
        const auto& c = config;
        bridge = std::make_unique<Bridge>();
        const auto sizing = detail::size_provider_watchdog(
            c.capacity, c.lead_blocks, c.watchdog_blocks, block_size(), model->sample_rate);
        ring_capacity = sizing.ring_blocks;
        if (!bridge->prepare({.capacity = ring_capacity,
                              .channels = c.channels,
                              .block_size = block_size(),
                              .lead_blocks = c.lead_blocks},
                             epoch, sequence))
            return false;
        const auto count = bridge->samples_per_block();
        callback_input.assign(count, 0.0f);
        callback_output.assign(count, 0.0f);
        pending_ring.assign(c.max_inflight, {});
        for (auto& pending : pending_ring) {
            pending.input.assign(count, 0.0f);
            pending.output.assign(count, 0.0f);
        }
        pending_head = pending_count = 0;
        results_at_start = results_start_ns = 0;
        results_counted = false;
        steady_host = model->backend->steady_host(c.lead_blocks);
        next_input = sequence;
        callback_next.store(sequence, std::memory_order_relaxed);
        watchdog_limit = sizing.window_blocks;
        completion_mark = sequence;
        completions = 0;
        saturation_classified = false;
        saturated_unresponsive.store(false, std::memory_order_relaxed);
        unresponsive_sequence.store(std::numeric_limits<std::uint64_t>::max(),
                                    std::memory_order_relaxed);
        device_lost.store(false, std::memory_order_relaxed);
        telemetry.reset();
        bridge->set_trace(nullptr, &telemetry);
        model->backend->set_delivery_gate({this, &Impl::close_delivery});
        return true;
    }

    Pending* find_pending(detail::StreamingBlockStamp stamp) noexcept {
        for (std::size_t offset = 0; offset < pending_count; ++offset) {
            auto& candidate = pending_ring[(pending_head + offset) % pending_ring.size()];
            if (candidate.occupied && !candidate.done && candidate.stamp == stamp)
                return &candidate;
        }
        return nullptr;
    }

    // The block the provider has not delivered: the oldest in flight, or the
    // next to be admitted when nothing is in flight.
    std::uint64_t first_undelivered() const noexcept {
        return pending_count != 0 ? pending_ring[pending_head].stamp.sequence : next_input;
    }
    // The backend's StreamingDeliveryGate, on the worker or while it is idle. A
    // recovery reason is set only once delivery has stopped, and the first stays.
    static void close_delivery(void* self) noexcept {
        auto& s = *static_cast<Impl*>(self);
        if (s.bridge->recovery_reason() == detail::SharedIoRecoveryReason::None)
            s.fail(s.model->backend->device_lost()
                       ? detail::SharedIoRecoveryReason::ProviderLost
                       : detail::SharedIoRecoveryReason::ProviderFailure,
                   s.first_undelivered());
        // Only now may a reader see that the provider has stopped.
        s.model->backend->provider_revocation().revoke();
    }
    // Callback only.
    void count_results() noexcept {
        if (!std::exchange(results_counted, true))
            results_at_start = bridge->outputs_published();
    }
    // Callback or worker. A result counts as on time only if it was there when
    // the host callback began. The worker's clock can show earlier that it was not.
    bool late_block(std::uint64_t at) noexcept {
        if (model->backend->refuse_late_block()) {
            fail(detail::SharedIoRecoveryReason::ProviderFailure, at);
            close_delivery(this);
            return true;
        }
        return false;
    }
    void latch_loss(std::uint64_t at) noexcept {
        // Delivery closes before any reader can see the loss.
        fail(detail::SharedIoRecoveryReason::ProviderLost, at);
        if (model->backend)
            model->backend->revoke_provider_identity();
        device_lost.store(true, std::memory_order_release);
    }
    // Device loss is the root cause of the failures and silence it produces,
    // so once observed it replaces those latched symptoms. Independent causes
    // (a sequence gap, an invalid callback) stay first. A ring saturated
    // behind a hung provider is reported as the hang.
    detail::SharedIoRecoveryReason recovery() const noexcept {
        using Recovery = detail::SharedIoRecoveryReason;
        const auto latched = bridge ? detail::saturated_projection(
                                          bridge->recovery_reason(),
                                          saturated_unresponsive.load(std::memory_order_acquire))
                                    : cpu_recovery.load(std::memory_order_acquire);
        if (device_lost.load(std::memory_order_acquire) &&
            (latched == Recovery::ProviderFailure || latched == Recovery::ProviderUnresponsive))
            return Recovery::ProviderLost;
        return latched;
    }

    std::uint32_t collect(std::uint64_t deadline, bool* progressed = nullptr) noexcept {
        auto& backend = *model->backend;
        if (backend.service_until(deadline) != 0 && progressed != nullptr)
            *progressed = true;
        // Loss outranks the failed completions it causes, so it is latched
        // before any of this pass's terminals can latch ProviderFailure.
        if (backend.device_lost() && !device_lost.load(std::memory_order_relaxed))
            latch_loss(first_undelivered());
        const auto failure = device_lost.load(std::memory_order_relaxed)
                                 ? detail::SharedIoRecoveryReason::ProviderLost
                                 : detail::SharedIoRecoveryReason::ProviderFailure;
        detail::StreamingTerminal terminal;
        while (backend.receive(terminal)) {
            ++completions;
            auto* pending = find_pending(terminal.stamp);
            if (pending == nullptr) {
                fail(failure, terminal.stamp.sequence);
                continue;
            }
            pending->done = true;
            pending->disposition = terminal.disposition;
            if (terminal.disposition == Terminal::ProviderFailed)
                fail(failure, terminal.stamp.sequence);
            else if (terminal.disposition == Terminal::DeviceLost)
                latch_loss(terminal.stamp.sequence);
        }
        std::uint32_t produced = 0;
        while (pending_count != 0) {
            auto& pending = pending_ring[pending_head];
            if (!pending.done)
                break;
            // Late is a stream-position fact: the callback that would consume
            // this block has finished, so publishing it would only fill the
            // egress ring with a result nobody can take.
            const auto next = callback_next.load(std::memory_order_acquire);
            const auto due = pending.stamp.sequence + config.lead_blocks;
            const bool consumer_passed = next > due;
            // The worker can be held between the backend's look at the clock and
            // here, and again while it publishes, so look on both sides. A block
            // known to be late is not published.
#if PULP_GPU_AUDIO_SESSIONS
            bool rejected = false;
#endif
            const auto check_time = [&] {
                if (now_ns() > pending.deadline_ns) {
#if PULP_GPU_AUDIO_SESSIONS
                    rejected = late_block(pending.stamp.sequence);
#else
                    late_block(pending.stamp.sequence);
#endif
                }
            };
            if (pending.disposition == Terminal::Completed)
                check_time();
            if (pending.disposition == Terminal::Completed && !consumer_passed &&
                bridge->delivery_epoch() == pending.stamp.epoch) {
                const auto publication = bridge->publish_output(
                    {.epoch = pending.stamp.epoch, .sequence = pending.stamp.sequence},
                    pending.output);
                if (publication == Bridge::Publication::Published)
                    ++produced;
                else if (bridge->delivery_epoch() == pending.stamp.epoch)
                    fail(detail::SharedIoRecoveryReason::InputSaturated, pending.stamp.sequence);
                check_time();
            }
#if PULP_GPU_AUDIO_SESSIONS
            if (auto* arrivals = detail::SessionArrivals::active;
                pending.disposition == Terminal::Completed && arrivals) {
                if (consumer_passed || rejected)
                    arrivals->reject_neural();
                else
                    arrivals->count(due, next);
            }
#endif
            pending.reset();
            pending_head = (pending_head + 1) % pending_ring.size();
            --pending_count;
        }
        return produced;
    }

    // A provider is unresponsive when it completes nothing for
    // `watchdog_limit` callback blocks while work is in flight. Silence counts
    // from the later of the last completion and the oldest in-flight
    // admission, so an idle stretch never counts against it, and a provider
    // that keeps completing, however late, is slow rather than unresponsive.
    void watch_provider(bool progressed) noexcept {
        classify_saturation();
        const auto position = callback_next.load(std::memory_order_acquire);
        if (progressed) {
            completion_mark = position;
            return;
        }
        if (pending_count == 0 || bridge->delivery_epoch() == 0)
            return;
        // The oldest in-flight block was admitted after its own callback.
        const auto since = std::max(completion_mark, first_undelivered() + 1);
        // A preempted callback can leave the position behind; never wrap.
        const auto silent = position > since ? position - since : 0;
        if (silent >= watchdog_limit)
            fail(detail::SharedIoRecoveryReason::ProviderUnresponsive, first_undelivered());
    }
    // The input ring fills when the worker stops admitting. If it filled during
    // the silence of an in-flight block that has seen no completion since its
    // admission, the provider, not the worker, stopped the stream: report the
    // hang. Runs after this pump's completions are collected.
    void classify_saturation() noexcept {
        if (saturation_classified ||
            bridge->recovery_reason() != detail::SharedIoRecoveryReason::InputSaturated)
            return;
        saturation_classified = true;
        if (pending_count == 0 || completions != pending_ring[pending_head].completions_at_admit)
            return;
        // The ring must have filled during this block's silence. A provider
        // that completes every block, only slower than the callback, fills it
        // from a backlog while each block's own silence stays short: that is
        // saturation, not a hang.
        const auto position = callback_next.load(std::memory_order_acquire);
        const auto since = std::max(completion_mark, first_undelivered() + 1);
        const auto silent = position > since ? position - since : 0;
        if (silent + config.lead_blocks + 1 < ring_capacity)
            return;
        unresponsive_sequence.store(first_undelivered(), std::memory_order_release);
        saturated_unresponsive.store(true, std::memory_order_release);
    }
    std::uint64_t latched_sequence() const noexcept {
        if (bridge->recovery_reason() == detail::SharedIoRecoveryReason::InputSaturated &&
            saturated_unresponsive.load(std::memory_order_acquire))
            return unresponsive_sequence.load(std::memory_order_acquire);
        return bridge->recovery_sequence();
    }
};

GpuNeuralRealtimeNode::GpuNeuralRealtimeNode(Config config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

GpuNeuralRealtimeNode::~GpuNeuralRealtimeNode() {
    // A failed release leaves the backend holding this node's work, so the
    // model stays bound and no other node can adopt that state.
    if (!release()) {
        if (impl_->bridge)
            impl_->model->backend->set_delivery_gate({});
        return;
    }
    if (impl_->model_owner)
        impl_->model->bound.store(false, std::memory_order_release);
    if (impl_->shadow_model_owner)
        impl_->shadow_model->bound.store(false, std::memory_order_release);
}

GpuAudioNodeDescriptor GpuNeuralRealtimeNode::descriptor() const {
    const auto& c = impl_->config;
    return {.name = "Neural realtime",
            .input_channels = c.channels,
            .output_channels = c.channels,
            .block_size = impl_->block_size(),
            .sample_rate = impl_->model ? impl_->model->sample_rate : 0,
            .latency_blocks = c.lead_blocks,
            // CpuFallback for every policy: the transport must keep feeding the
            // model and call back on a miss even when None answers silence.
            .miss_policy = MissPolicy::CpuFallback,
            .supports_cpu_fallback = true};
}

bool GpuNeuralRealtimeNode::prepare() {
    auto& s = *impl_;
    const auto fail = [&s, this](PrepareError error) {
        (void)release();
        s.last_error = error;
        return false;
    };
    if (!release()) {
        s.last_error = PrepareError::ReleaseFailed;
        return false;
    }
    s.last_error = s.config_error();
    if (s.last_error != PrepareError::None)
        return false;
    if (!s.model_owner) {
        bool expected = false;
        if (!s.model->bound.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            s.last_error = PrepareError::ModelBound;
            return false;
        }
        s.model_owner = true;
    }
    if (s.shadow_model && !s.shadow_model_owner) {
        bool expected = false;
        if (!s.shadow_model->bound.compare_exchange_strong(expected, true,
                                                           std::memory_order_acq_rel)) {
            s.last_error = PrepareError::ModelBound;
            return false;
        }
        s.shadow_model_owner = true;
    }
    try {
        const auto n = s.block_size();
        const auto channels = s.config.channels;
        s.shadow_ring.assign(static_cast<std::size_t>(s.config.lead_blocks) * channels * n, 0.0f);
        s.shadow_due.assign(static_cast<std::size_t>(channels) * n, 0.0f);
        s.shadow_input.assign(n, 0.0f);
        s.shadow_cursor = 0;
        s.shadow_published = true;
        s.inline_cost_pct = -1.0f;
        ++s.shadow_epoch;
        const auto& source = s.shadow_source();
        for (std::uint32_t ch = 0; ch < channels; ++ch) {
            auto& model = *source.channel_models[ch];
            auto processor = std::make_unique<detail::NeuralProcessor>(model);
            if (!processor->prepare(
                    s.context_for(model.spec(), s.model->backend != nullptr, &source),
                    detail::NeuralProviderPreference::CpuOnly)) {
                (void)processor->release();
                return fail(PrepareError::ShadowPrepareFailed);
            }
            if (s.test_skip_publish || !processor->publish())
                s.shadow_published = false;
            s.processors.push_back(std::move(processor));
        }
        // The shadow is the miss policy, so a node without a published shadow
        // must not reach the transport.
        if (!cpu_fallback_prepared())
            return fail(PrepareError::ShadowUnpublished);

        s.unavailable_reason = GpuAudioUnavailableReason::None;
        const auto forced = detail::acquisition_blocked();
        s.warm_up_blocks = s.config.prewarm_blocks;
        s.backend_forced_off = forced != GpuAudioUnavailableReason::None;
        // A forced process treats an injected GPU backend as absent, so the
        // CPU model serves the stream exactly as without a GPU.
        if (s.model->backend && forced != GpuAudioUnavailableReason::None) {
            s.unavailable_reason = forced;
        } else if (s.model->backend) {
            auto& backend = *s.model->backend;
            ++s.epoch;
            const auto context = s.context_for(s.model->backend_spec, true);
            s.backend_release_pending = true;
            if (const auto* a2 = s.a2_backend())
                s.warm_up_blocks = std::max(s.warm_up_blocks, a2->warm_up_blocks());
            if (backend.prepare(context) &&
                backend.begin_epoch(s.epoch, detail::StreamingResetReason::TransportRestart) &&
                s.prewarm_backend(backend)) {
                backend.restore_provider_identity();
                s.backend_active = true;
                s.production_backend = s.model->production_backend();
                s.provider_identity = backend.provider_identity();
                s.backend_quiesced.store(false, std::memory_order_release);
            } else if (!backend.release()) {
                // Leave the next drain to release() or reprepare. The common
                // failure path would immediately attempt a second drain.
                s.shadow_published = false;
                s.last_error = PrepareError::ReleaseFailed;
                return false;
            } else {
                s.backend_release_pending = false;
                s.warm_up_blocks = s.config.prewarm_blocks;
                const auto* a2 = s.a2_backend();
                s.unavailable_reason = a2 != nullptr && a2->not_calibrated()
                                           ? GpuAudioUnavailableReason::NotCalibrated
                                           : detail::classify_failed_acquisition();
            }
        }
        // A GPU family whose provider could not be prepared runs on the CPU,
        // and says why. Latched once the CPU path is reset below.
        const bool gpu_unavailable = s.model->backend && !s.backend_active;
        if (!s.measure_inline_cost())
            return fail(PrepareError::ShadowPrepareFailed);
        // Without a GPU backend the CPU model is the output, so it runs
        // inline whatever was requested. Auto weighs the whole callback: one
        // channel's cost times the channel count.
        const auto requested = s.config.shadow_policy;
        const float total_cost = s.inline_cost_pct.load() * static_cast<float>(channels);
        if (!s.backend_active || requested == ShadowPolicy::Inline)
            s.shadow_mode = ShadowPolicy::Inline;
        else if (requested == ShadowPolicy::Worker || requested == ShadowPolicy::None)
            s.shadow_mode = requested;
        else
            s.shadow_mode =
                total_cost <= kAutoInlineMaxCostPct ? ShadowPolicy::Inline : ShadowPolicy::Worker;
        s.realtime_mode = s.shadow_mode;

        // Silent prewarm runs through the shadow too, so its causal history
        // starts at the same stream position as the GPU history.
        if (s.warm_up_blocks != 0) {
            std::vector<float> zero(n, 0.0f), discard(n, 0.0f);
            std::vector<const float*> inputs(channels, zero.data());
            std::vector<float*> outputs(channels, discard.data());
            for (std::uint32_t block = 0; block < s.warm_up_blocks; ++block)
                s.run_shadow(inputs.data(), channels, outputs.data(), n, s.sequence + block);
        }
        s.sequence += s.warm_up_blocks;
        s.shadow_sequence = s.sequence;
        s.first_sequence = s.sequence;
        s.shadow_hit = false;
        s.shadow_delivered.store(0, std::memory_order_relaxed);
        s.recent.reset();
        s.shadow_double_miss.store(0, std::memory_order_relaxed);
        if (s.worker_fed()) {
            s.shadow_take.assign(static_cast<std::size_t>(channels) * n, 0.0f);
            const auto period_ns =
                static_cast<std::uint64_t>(1e9 * static_cast<double>(n) / s.model->sample_rate);
            if (!s.worker.start({.capacity = s.config.shadow_queue_blocks,
                                 .samples_per_block = static_cast<std::size_t>(channels) * n,
                                 .poll_ns = std::max<std::uint64_t>(period_ns / 4, 20'000),
                                 .audio_workgroup = s.config.shadow_audio_workgroup,
                                 .spawn_thread = !s.manual_shadow},
                                &s, &Impl::shadow_step, &Impl::shadow_reset))
                return fail(PrepareError::ShadowPrepareFailed);
        }

        if (s.backend_active) {
            if (!s.initialize_bridge())
                return fail(PrepareError::BridgeFailed);
        } else {
            s.cpu_next_sequence = s.sequence;
            s.cpu_blocks.store(0, std::memory_order_relaxed);
            s.cpu_recovery.store(detail::SharedIoRecoveryReason::None, std::memory_order_release);
            s.cpu_recovery_sequence.store(std::numeric_limits<std::uint64_t>::max(),
                                          std::memory_order_release);
            if (gpu_unavailable)
                s.fail(detail::SharedIoRecoveryReason::ProviderFailure, s.sequence);
        }
        s.sanitized_samples.store(0, std::memory_order_relaxed);
        s.contract_violations.store(0, std::memory_order_relaxed);
        s.prepared = true;
        return true;
    } catch (...) {
    }
    return fail(PrepareError::InvalidConfig);
}

bool GpuNeuralRealtimeNode::release() noexcept {
    auto& s = *impl_;
    if (s.prepared) {
        // Keep the absolute stream position across reprepare.
        s.sequence = s.bridge ? s.bridge->next_sequence() : s.cpu_next_sequence;
    }
    s.prepared = false;
    // The shadow thread steps the processors; join it before releasing them.
    s.worker.stop();
    s.shadow_mode = s.realtime_mode = ShadowPolicy::None;
    if (s.bridge)
        s.bridge->request_recovery(detail::SharedIoRecoveryReason::OfflineFence);
    if (s.backend_release_pending) {
        s.model->backend->revoke_provider_identity();
        s.backend_quiesced.store(true, std::memory_order_release);
        s.production_backend = false;
        s.provider_identity = {};
        if (!s.model->backend->release())
            return false;
        s.backend_release_pending = false;
        s.backend_active = false;
    }
    while (!s.processors.empty()) {
        if (!s.processors.back()->release())
            return false;
        s.processors.pop_back();
    }
    s.shadow_published = false;
    if (s.bridge)
        s.model->backend->set_delivery_gate({});
    s.bridge.reset();
    s.pending_ring.clear();
    s.pending_head = s.pending_count = 0;
    return true;
}

bool GpuNeuralRealtimeNode::cpu_fallback_prepared() const noexcept {
    return impl_->shadow_ready();
}

void GpuNeuralRealtimeNode::prime_fallback(const audio::BufferView<const float>& input,
                                           std::uint32_t n) noexcept {
    auto& s = *impl_;
    if (!s.prepared || n != s.block_size())
        return;
    // The transport primes first, so a block without timing begins here.
    if (s.bridge)
        s.count_results();
    const auto channels = s.config.channels;
    if (s.worker_fed()) {
        // Copy only: the shadow thread runs the model.
        s.shadow_hit = false;
        const float* inputs[64];
        const auto count =
            std::min<std::uint32_t>(static_cast<std::uint32_t>(input.num_channels()), channels);
        for (std::uint32_t ch = 0; ch < count; ++ch)
            inputs[ch] = input.channel_ptr(ch);
        (void)s.worker.push_input({.epoch = s.shadow_epoch, .sequence = s.shadow_sequence}, inputs,
                                  count, n);
        ++s.shadow_sequence;
        return;
    }
    if (s.shadow_mode != ShadowPolicy::Inline)
        return;
    float* slot_base =
        s.shadow_ring.data() + static_cast<std::size_t>(s.shadow_cursor) * channels * n;
    const float* inputs[64];
    float* outputs[64];
    const auto input_channels =
        std::min<std::uint32_t>(static_cast<std::uint32_t>(input.num_channels()), channels);
    for (std::uint32_t ch = 0; ch < channels; ++ch) {
        float* slot = slot_base + static_cast<std::size_t>(ch) * n;
        // The slot holds model(input(t - lead)): this callback's substitute.
        std::copy_n(slot, n, s.shadow_due.data() + static_cast<std::size_t>(ch) * n);
        inputs[ch] = ch < input_channels ? input.channel_ptr(ch) : nullptr;
        outputs[ch] = slot;
    }
    s.run_shadow(inputs, input_channels, outputs, n, s.shadow_sequence);
    ++s.shadow_sequence;
    s.shadow_cursor = (s.shadow_cursor + 1) % s.config.lead_blocks;
}

void GpuNeuralRealtimeNode::process_cpu_fallback(const audio::BufferView<const float>&,
                                                 audio::BufferView<float>& output,
                                                 std::uint32_t n) noexcept {
    auto& s = *impl_;
    for (std::size_t ch = 0; ch < output.num_channels(); ++ch)
        std::fill_n(output.channel_ptr(ch), std::min<std::size_t>(n, output.num_samples()), 0.0f);
    if (!s.prepared || n != s.block_size() || output.num_samples() < n ||
        s.shadow_mode == ShadowPolicy::None)
        return;
    const float* source = s.shadow_due.data();
    if (s.shadow_mode == ShadowPolicy::Worker) {
        if (!s.shadow_hit) {
            // Both the GPU and the shadow missed this slot: stay silent.
            s.shadow_double_miss.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        s.shadow_hit = false;
        source = s.shadow_take.data();
    }
    s.shadow_delivered.fetch_add(1, std::memory_order_relaxed);
    const auto channels = std::min<std::uint32_t>(
        s.config.channels, static_cast<std::uint32_t>(output.num_channels()));
    for (std::uint32_t ch = 0; ch < channels; ++ch)
        std::copy_n(source + static_cast<std::size_t>(ch) * n, n, output.channel_ptr(ch));
}

void GpuNeuralRealtimeNode::process_block(const audio::BufferView<const float>&,
                                          audio::BufferView<float>&, std::uint32_t) {
    throw std::logic_error("GpuNeuralRealtimeNode requires the stamped transport");
}

std::uint64_t GpuNeuralRealtimeNode::shadow_double_miss_blocks() const noexcept {
    return impl_->shadow_double_miss.load(std::memory_order_relaxed);
}

NeuralFamily GpuNeuralRealtimeNode::family() const noexcept {
    return impl_->config.family;
}

bool GpuNeuralRealtimeNode::gpu_kernel_available() const noexcept {
    const auto& s = *impl_;
    return s.prepared && s.backend_active && s.model->backend &&
           !s.backend_quiesced.load(std::memory_order_acquire) &&
           !s.device_lost.load(std::memory_order_acquire) &&
           !s.model->backend->provider_identity_revoked();
}

std::uint64_t GpuNeuralRealtimeNode::epoch() const noexcept {
    return impl_->bridge ? impl_->bridge->delivery_epoch() : 0;
}

bool GpuNeuralRealtimeNode::fenced() const noexcept {
    if (!impl_->prepared)
        return true;
    // CPU-only execution has no GPU delivery to fence.
    return impl_->bridge && impl_->bridge->delivery_epoch() == 0;
}

std::uint64_t GpuNeuralRealtimeNode::callback_contract_violations() const noexcept {
    return impl_->contract_violations.load(std::memory_order_relaxed);
}

std::uint64_t GpuNeuralRealtimeNode::sanitized_input_samples() const noexcept {
    return impl_->sanitized_samples.load(std::memory_order_relaxed);
}

GpuNeuralRealtimeNode::PrepareError GpuNeuralRealtimeNode::last_prepare_error() const noexcept {
    return impl_->last_error;
}

GpuAudioProvider GpuNeuralRealtimeNode::transport_provider() const noexcept {
    return provider_identity_for_transport().provider;
}

detail::SharedIoProviderIdentity
GpuNeuralRealtimeNode::provider_identity_for_transport() const noexcept {
    // An authenticated backend reports its own provider; a prepared node with
    // no active backend runs on the CPU, which needs no authentication.
    if (authenticated_provider() && impl_->provider_identity.authenticated)
        return impl_->provider_identity;
    if (impl_->prepared && !impl_->backend_active) {
        detail::SharedIoProviderIdentity cpu;
        cpu.provider = GpuAudioProvider::Cpu;
        return cpu;
    }
    return {};
}

bool GpuNeuralRealtimeNode::bind_realtime_path(detail::RealtimeGpuNodeBinding& binding) noexcept {
    binding.requires_realtime_path = true;
    if (impl_->prepared && impl_->backend_active && impl_->model->backend)
        binding.provider_revocation = &impl_->model->backend->provider_revocation();
    binding.identity_context = this;
    binding.identity = [](const void* self) noexcept {
        return static_cast<const GpuNeuralRealtimeNode*>(self)->provider_identity_for_transport();
    };
    if (ready())
        binding.path = {.context = this,
                        .process = &GpuNeuralRealtimeNode::process,
                        .service = &GpuNeuralRealtimeNode::service,
                        .fence = &GpuNeuralRealtimeNode::fence,
                        .delivered = &GpuNeuralRealtimeNode::delivered,
                        .next_sequence = &GpuNeuralRealtimeNode::next_sequence,
                        .health = &GpuNeuralRealtimeNode::health,
                        .offline_render = &GpuNeuralRealtimeNode::offline_render,
                        .callback_timing = &GpuNeuralRealtimeNode::callback_timing,
                        .worker_priority_missing = &GpuNeuralRealtimeNode::worker_priority_missing};
    return true;
}

GpuAudioRecoveryReason GpuNeuralRealtimeNode::recovery_reason() const noexcept {
    return detail::public_recovery_reason(impl_->recovery());
}

std::uint64_t GpuNeuralRealtimeNode::recovery_sequence() const noexcept {
    if (impl_->bridge)
        return impl_->latched_sequence();
    return impl_->cpu_recovery_sequence.load(std::memory_order_acquire);
}

GpuAudioUnavailableReason GpuNeuralRealtimeNode::gpu_unavailable_reason() const noexcept {
    const auto& s = *impl_;
    if (!s.prepared)
        return GpuAudioUnavailableReason::NotPrepared;
    if (!s.backend_active)
        return s.unavailable_reason;
    // The loss explains the refusals it caused. A refusal counts once delivery has closed.
    if (s.device_lost.load(std::memory_order_acquire))
        return GpuAudioUnavailableReason::DeviceLost;
    const auto* a2 = s.a2_backend();
    const bool refused = a2 != nullptr && a2->not_calibrated() && !gpu_kernel_available();
    return refused ? GpuAudioUnavailableReason::NotCalibrated : GpuAudioUnavailableReason::None;
}

GpuA2Status GpuNeuralRealtimeNode::a2_status() const noexcept {
    using Recovery = detail::SharedIoRecoveryReason;
    const auto& s = *impl_;
    const auto* a2 = s.a2_backend();
    const auto because = [&](GpuA2Refusal refusal) {
        return GpuA2Status{.requested = a2 != nullptr, .refusal = refusal};
    };
    if (a2 == nullptr || !s.prepared)
        return because(GpuA2Refusal::NotPrepared);
    if (!s.backend_active && s.backend_forced_off)
        return because(GpuA2Refusal::ProviderDisabled);
    // The recovery reason alone decides, because it is set only once delivery
    // has stopped. The backend's refusal then names the cause.
    switch (s.backend_active ? s.recovery() : Recovery::ProviderFailure) {
    case Recovery::None:
        return {.requested = true,
                .gpu_active = true,
                .refusal = GpuA2Refusal::None,
                .calibrated = a2->calibrated()};
    case Recovery::ProviderLost:
        // A lost GPU also misses blocks, so the loss is the cause to show.
        return because(GpuA2Refusal::ProviderUnavailable);
    case Recovery::ProviderFailure:
    case Recovery::ProviderUnresponsive:
        break;
    default:
        return because(GpuA2Refusal::DeliveryStopped);
    }
    const auto refusal = a2->refusal();
    return because(refusal != GpuA2Refusal::None ? refusal : GpuA2Refusal::ProviderUnavailable);
}

GpuAudioCapabilityReport GpuNeuralRealtimeNode::capability_report() const noexcept {
    GpuAudioCapabilityReport report;
    const auto& s = *impl_;
    if (!s.prepared)
        return report;
    report.path =
        s.backend_active ? GpuAudioExecutionPath::SharedMemory : GpuAudioExecutionPath::Cpu;
    report.gpu_kernel_available = gpu_kernel_available();
    const bool authenticated = report.gpu_kernel_available && s.production_backend;
    report.provider = !s.backend_active ? GpuAudioProvider::Cpu
                      : authenticated   ? GpuAudioProvider::Dawn
                                        : GpuAudioProvider::Unknown;
    report.eligibility = GpuAudioEligibility::Eligible;
    // Under None a realtime miss is silent; the primed model serves offline
    // renders only, so it is not a fallback a host can rely on in realtime.
    const bool silent_miss = s.shadow_mode.load(std::memory_order_relaxed) == ShadowPolicy::None;
    report.fallback_policy = silent_miss ? MissPolicy::Silence : MissPolicy::CpuFallback;
    report.prepared_lead_blocks = s.config.lead_blocks;
    report.prepared = true;
    report.fallback_available = !silent_miss && cpu_fallback_prepared();
    report.diagnostics_available = true;
    report.prepared_latency_blocks = s.config.lead_blocks;
    report.recovery_policy = GpuAudioRecoveryPolicy::Manual;
    report.unavailable_reason =
        report.gpu_kernel_available ? GpuAudioUnavailableReason::None : gpu_unavailable_reason();
    return report;
}

GpuAudioStatus GpuNeuralRealtimeNode::status_snapshot() const noexcept {
    GpuAudioStatus status;
    const auto& s = *impl_;
    if (!s.prepared) {
        status.provider_state = GpuAudioProviderState::Uninitialized;
        return status;
    }
    const auto n = s.block_size();
    const bool silent_miss = s.shadow_mode.load(std::memory_order_relaxed) == ShadowPolicy::None;
    status.fallback_policy = silent_miss ? MissPolicy::Silence : MissPolicy::CpuFallback;
    status.sample_rate = s.model->sample_rate;
    status.block_size = n;
    status.latency_samples = s.config.lead_blocks * n;
    status.prepared_lead_blocks = s.config.lead_blocks;
    status.fallback_available = !silent_miss && cpu_fallback_prepared();
    status.diagnostics_available = true;
    detail::RealtimeGpuHealth health;
    (void)GpuNeuralRealtimeNode::health(this, health);
    status.recovery_reason = detail::reported_recovery_reason(health);
    status.recovery_sequence = health.recovery_sequence;
    status.epoch = health.epoch;
    status.delivery_epoch_active = health.delivery_epoch_active;
    status.gpu_kernel_available = health.gpu_kernel_available;
    status.shadow_mode = health.shadow_mode;
    status.shadow_inline_cost_pct = health.shadow_inline_cost_pct;
    status.shadow_delivered_blocks = health.shadow_delivered_blocks;
    status.shadow_late_blocks = health.shadow_late_blocks;
    status.shadow_double_miss_blocks = health.shadow_double_miss_blocks;
    status.shadow_model_differs = health.shadow_model_differs;
    // A model with a GPU kernel asked for the GPU; the others asked for CPU.
    status.requested_engine = s.model->backend ? GpuAudioEngine::Gpu : GpuAudioEngine::Cpu;
    if (!s.backend_active) {
        // CPU-only execution is a prepared CPU provider. It is Ready when
        // that is what was requested and Degraded when a GPU was requested
        // but its provider could not be prepared.
        status.selected_engine = GpuAudioEngine::Cpu;
        status.provider = GpuAudioProvider::Cpu;
        status.provider_state =
            s.model->backend || status.recovery_reason != GpuAudioRecoveryReason::None
                ? GpuAudioProviderState::Degraded
                : GpuAudioProviderState::Ready;
        status.fallback_blocks = s.cpu_blocks.load(std::memory_order_relaxed);
        return status;
    }
    const auto telemetry = s.telemetry.snapshot();
    status.produced_blocks = telemetry.delivered_blocks;
    status.missed_blocks = telemetry.deadline_misses;
    // Substitutions actually taken from the shadow; a double miss is silent.
    status.fallback_blocks = s.shadow_delivered.load(std::memory_order_relaxed);
    status.resynced_blocks = telemetry.resync_drops;
    status.input_dropped_frames = telemetry.input_drops;
    status.last_block_us = static_cast<double>(telemetry.submit_to_completion_ns) / 1000.0;
    // Same projection the transport applies to this node's health: a lost or
    // unresponsive provider is Unavailable, any other latched cause Degraded.
    status.provider_state = detail::provider_state_for_health(health);
    const bool authenticated = health.gpu_kernel_available && s.production_backend;
    status.provider = authenticated ? GpuAudioProvider::Dawn : GpuAudioProvider::Unknown;
    if (status.provider_state == GpuAudioProviderState::Ready && !authenticated)
        status.provider_state = GpuAudioProviderState::Degraded;
    // Project from the prepared engine so revoking identity still reports
    // the CPU shadow when it takes over delivery.
    status.provider_state = detail::lower_for_lagging(status.provider_state, s.recent.lagging());
    const auto prepared_engine =
        s.production_backend ? GpuAudioEngine::Gpu : GpuAudioEngine::Unknown;
    status.selected_engine = detail::delivering_engine(
        status.provider_state, prepared_engine, status.fallback_policy, status.fallback_available);
    return status;
}

bool GpuNeuralRealtimeNode::ready() const noexcept {
    return impl_->prepared;
}

bool GpuNeuralRealtimeNode::authenticated_provider() const noexcept {
    // Observe the offline fence and worker's loss latch without touching the
    // backend or mutating the cached identity from either thread.
    return gpu_kernel_available() && impl_->production_backend;
}

std::uint64_t GpuNeuralRealtimeNode::next_sequence(void* self) noexcept {
    auto& s = *static_cast<GpuNeuralRealtimeNode*>(self)->impl_;
    return s.bridge ? s.bridge->next_sequence() : s.cpu_next_sequence;
}

void GpuNeuralRealtimeNode::callback_timing(void* self,
                                            const GpuAudioCallbackTiming& timing) noexcept {
    auto& s = *static_cast<GpuNeuralRealtimeNode*>(self)->impl_;
    s.callback_timing = timing;
    if (!s.bridge)
        return;
    const auto start = timing.callback_start_ns;
    s.results_counted = start != 0 && start == s.results_start_ns;
    s.results_start_ns = start;
    s.count_results();
}

std::uint8_t GpuNeuralRealtimeNode::process(void* self, const audio::BufferView<const float>& input,
                                            audio::BufferView<float>& output, std::uint32_t n,
                                            std::uint64_t sequence, bool valid,
                                            std::uint64_t start) noexcept {
    auto& s = *static_cast<GpuNeuralRealtimeNode*>(self)->impl_;
    // One timing serves one block, so a later call without any has none.
    const auto timing = std::exchange(s.callback_timing, {});
    if (!s.prepared)
        return detail::kRealtimeGpuMissed;
    const bool shape_ok = valid && n == s.block_size() &&
                          input.num_channels() == s.config.channels &&
                          output.num_channels() == s.config.channels && input.num_samples() >= n &&
                          output.num_samples() >= n;
    if (!s.backend_active) {
        // CPU-only: no GPU epoch exists, so every block is the shadow's. The
        // transport selects it through the CpuFallback miss policy.
        if (shape_ok) {
            std::uint64_t replaced = 0;
            for (std::uint32_t ch = 0; ch < s.config.channels; ++ch)
                replaced += detail::count_nonfinite(input.channel_ptr(ch), n);
            if (replaced != 0)
                s.sanitized_samples.fetch_add(replaced, std::memory_order_relaxed);
        }
        // Nothing is fenced on this path and the CPU model keeps delivering,
        // so a contract violation is counted rather than latched as a
        // recovery that would leave the node Degraded for good.
        if (!shape_ok || sequence != s.cpu_next_sequence)
            s.contract_violations.fetch_add(1, std::memory_order_relaxed);
        if (sequence >= s.cpu_next_sequence && sequence < Bridge::kSequenceLimit)
            s.cpu_next_sequence = sequence + 1;
        return detail::kRealtimeGpuMissed;
    }
    if (!shape_ok) {
        s.fail(detail::SharedIoRecoveryReason::InvalidCallback, sequence);
        std::fill(s.callback_input.begin(), s.callback_input.end(), 0.0f);
    } else {
        // The GPU gets exactly what the shadow gets: non-finite samples as 0.
        std::uint64_t replaced = 0;
        for (std::uint32_t ch = 0; ch < s.config.channels; ++ch)
            replaced += detail::sanitize_nonfinite(input.channel_ptr(ch),
                                                   s.callback_input.data() + ch * n, n);
        if (replaced != 0)
            s.sanitized_samples.fetch_add(replaced, std::memory_order_relaxed);
    }
    s.count_results();
    s.results_counted = false; // the next block counts again unless its timing says otherwise
    if (sequence == s.bridge->next_sequence() && !s.bridge->output_visible(s.results_at_start))
        s.late_block(sequence - s.config.lead_blocks);
    s.callback = s.bridge->begin_callback(
        s.callback_input, sequence, start,
        detail::delivery_deadline_ns(timing, s.config.lead_blocks, start, s.steady_host));
    const auto delivery = s.bridge->consume_output(s.callback, s.callback_output, nullptr, true);
    // Consumption is over: the watchdog may count this block.
    s.callback_next.store(sequence + 1, std::memory_order_release);
    // The Worker shadow's result for the slot this callback emits, if any.
    const bool worker = s.worker_fed() && sequence >= s.first_sequence + s.config.lead_blocks;
    const bool substitute = s.shadow_mode.load(std::memory_order_relaxed) == ShadowPolicy::Worker;
    const detail::StreamingBlockStamp expected{
        .epoch = s.shadow_epoch, .sequence = worker ? sequence - s.config.lead_blocks : 0};
    if (delivery == Bridge::Delivery::Ready) {
        if (worker)
            s.worker.discard_through(expected);
        for (std::uint32_t ch = 0; ch < s.config.channels; ++ch)
            std::copy_n(s.callback_output.data() + ch * n, n, output.channel_ptr(ch));
        return detail::kRealtimeGpuReady;
    }
    if (delivery == Bridge::Delivery::Priming)
        return detail::kRealtimeGpuPriming;
    // GPU miss: the shadow egress is consulted next; process_cpu_fallback()
    // copies the result or, on a double miss, stays silent.
    // None keeps the egress drained but never substitutes in realtime.
    if (worker && substitute)
        s.shadow_hit = s.worker.take_output(expected, s.shadow_take.data());
    else if (worker)
        s.worker.discard_through(expected);
    return detail::kRealtimeGpuMissed;
}

std::uint32_t GpuNeuralRealtimeNode::service(void* self, std::uint64_t) noexcept {
    auto& s = *static_cast<GpuNeuralRealtimeNode*>(self)->impl_;
    if (!s.prepared || !s.backend_active)
        return detail::kRealtimeGpuServiceInactive;
    const auto n = s.block_size();
    const auto pump_now = now_ns();
    const auto wait_ns = s.config.completion_service_wait_ns;
    const auto deadline = wait_ns != 0 && pump_now <= UINT64_MAX - wait_ns ? pump_now + wait_ns : 0;
    // Collect before watching, so this pump's completions count as progress.
    bool progressed = false;
    auto produced = s.collect(deadline, &progressed);
    s.watch_provider(progressed);
    if (!s.bridge->begin_worker_admission())
        return produced;
    bool admitted = false;
    while (s.pending_count < s.pending_ring.size()) {
        auto input = s.bridge->acquire_input();
        if (!input)
            break;
        const auto stamp = input->stamp();
        const auto deadline_ns = input->deadline_ns();
        if (stamp.epoch != s.bridge->delivery_epoch() || stamp.sequence != s.next_input) {
            // The callback closes delivery before it sets the reason. The worker
            // must not put its own there in between.
            if (s.bridge->delivery_epoch() != 0)
                s.fail(detail::SharedIoRecoveryReason::SequenceGap, stamp.sequence);
            (void)s.bridge->release_input(*input);
            break;
        }
        auto& pending = s.pending_ring[(s.pending_head + s.pending_count) % s.pending_ring.size()];
        pending.reset();
        pending.occupied = true;
        pending.completions_at_admit = s.completions;
        pending.stamp = {.epoch = stamp.epoch, .sequence = stamp.sequence};
        pending.deadline_ns = deadline_ns;
        // The backend contract retains both spans until the terminal, so the
        // block owns copies rather than the bridge's ingress lease.
        std::copy(input->samples().begin(), input->samples().end(), pending.input.begin());
        (void)s.bridge->release_input(*input);
        const detail::StreamingBlock block{.stamp = pending.stamp,
                                           .input = pending.input,
                                           .output = pending.output,
                                           .input_channels = s.config.channels,
                                           .output_channels = s.config.channels,
                                           .frames = n,
                                           .input_channel_stride = n,
                                           .output_channel_stride = n,
                                           .deadline_ns = deadline_ns};
        if (s.model->backend->enqueue(block) != detail::StreamingAdmission::Accepted) {
            // A rejected block carries no backend terminal; retire it here.
            pending.done = true;
            pending.disposition = Terminal::ProviderFailed;
            if (s.model->backend->device_lost())
                s.latch_loss(stamp.sequence);
            else
                s.fail(detail::SharedIoRecoveryReason::ProviderFailure, stamp.sequence);
        } else {
            admitted = true;
        }
        ++s.next_input;
        ++s.pending_count;
        s.telemetry.observe_in_flight(s.pending_count);
    }
    s.bridge->end_worker_admission();
    // A completion seen only in this tail pass is progress too: the next
    // pump's watchdog check must count silence from it.
    progressed = false;
    produced += s.collect(deadline != 0 && admitted ? deadline : 0, &progressed);
    if (progressed)
        s.watch_provider(true);
    return produced;
}

void GpuNeuralRealtimeNode::offline_render(void* self, bool offline) noexcept {
    auto& s = *static_cast<GpuNeuralRealtimeNode*>(self)->impl_;
    if (!s.prepared)
        return;
    // An offline render is synchronous; the asynchronous shadow cannot keep
    // up with it, so it continues inline from the same timeline. Realtime
    // gets back the placement it was prepared with.
    if (offline && s.worker_fed())
        s.switch_worker_to_inline();
    else if (!offline && s.shadow_mode.load(std::memory_order_relaxed) == ShadowPolicy::Inline &&
             s.realtime_mode != ShadowPolicy::Inline)
        s.switch_inline_to_worker();
}

void GpuNeuralRealtimeNode::worker_priority_missing(void* self) noexcept {
    auto& s = *static_cast<GpuNeuralRealtimeNode*>(self)->impl_;
    if (s.bridge && s.backend_active && s.model->backend->refuse_worker_priority())
        Impl::close_delivery(&s);
}

bool GpuNeuralRealtimeNode::fence(void* self) noexcept {
    auto& s = *static_cast<GpuNeuralRealtimeNode*>(self)->impl_;
    if (!s.bridge || !s.backend_active)
        return true;
    // The callback is idle during the offline fence, so its position is stable.
    s.fail(detail::SharedIoRecoveryReason::OfflineFence, s.bridge->next_sequence());
    s.model->backend->revoke_provider_identity();
    s.backend_quiesced.store(true, std::memory_order_release);
    if (!s.model->backend->quiesce())
        return false;
    for (auto& pending : s.pending_ring)
        pending.reset();
    s.pending_head = s.pending_count = 0;
    return true;
}

bool GpuNeuralRealtimeNode::health(const void* self, detail::RealtimeGpuHealth& out) noexcept {
    const auto& node = *static_cast<const GpuNeuralRealtimeNode*>(self);
    out = {};
    out.recovery_reason = node.recovery_reason();
    out.recovery_sequence = node.recovery_sequence();
    out.epoch = node.epoch();
    out.device_lost = node.impl_->device_lost.load(std::memory_order_acquire);
    out.gpu_kernel_available = node.gpu_kernel_available();
    const bool retired = node.impl_->backend_active && !out.gpu_kernel_available;
    out.fenced = retired || !node.impl_->prepared || (node.impl_->bridge && out.epoch == 0);
    out.delivery_epoch_active = !retired && out.epoch != 0;
    if (node.impl_->prepared) {
        out.unavailable_reason = node.gpu_unavailable_reason();
        node.impl_->fill_shadow(out);
        // Under ShadowPolicy::None a realtime miss is silent although the
        // descriptor declares CpuFallback; report what is in effect.
        const bool silent_miss =
            node.impl_->shadow_mode.load(std::memory_order_relaxed) == ShadowPolicy::None;
        out.reports_fallback = true;
        out.fallback_policy = silent_miss ? MissPolicy::Silence : MissPolicy::CpuFallback;
        out.fallback_available = !silent_miss && node.cpu_fallback_prepared();
    }
    return true;
}

void GpuNeuralRealtimeNode::delivered(void* self, std::uint64_t sequence, std::uint8_t disposition,
                                      std::uint64_t end, std::uint64_t visible) noexcept {
    auto& s = *static_cast<GpuNeuralRealtimeNode*>(self)->impl_;
    const auto actual = static_cast<detail::SharedIoDeliveryDisposition>(disposition);
    if (!s.bridge) {
        if (actual == detail::SharedIoDeliveryDisposition::CpuFallbackDelivered)
            s.cpu_blocks.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    s.recent.record(actual);
    if (s.callback.stamp.sequence == sequence)
        (void)s.bridge->complete_callback_delivery(s.callback, actual, end, visible);
}

GpuNeuralRealtimeNode::ShadowStatus GpuNeuralRealtimeNode::shadow_status() const noexcept {
    const auto& s = *impl_;
    ShadowStatus status;
    status.requested = s.config.shadow_policy;
    const float per_channel = s.inline_cost_pct.load();
    status.inline_cost_per_channel_pct = per_channel;
    status.inline_cost_total_pct =
        per_channel < 0.0f ? per_channel : per_channel * static_cast<float>(s.config.channels);
    const auto counters = s.worker.counters();
    status.shadow_input_dropped = counters.input_dropped;
    status.shadow_resyncs = counters.resyncs;
    status.workgroup_joined = counters.workgroup_joined;
    return status;
}

void detail::NeuralRealtimeTestAccess::inject_shadow_cost(GpuNeuralRealtimeNode& node,
                                                          float pct) noexcept {
    node.impl_->injected_cost_pct = pct;
}

void detail::NeuralRealtimeTestAccess::manual_shadow(GpuNeuralRealtimeNode& node,
                                                     bool manual) noexcept {
    node.impl_->manual_shadow = manual;
}

std::size_t detail::NeuralRealtimeTestAccess::pump_shadow(GpuNeuralRealtimeNode& node,
                                                          std::size_t max_blocks) noexcept {
    return node.impl_->worker.pump(max_blocks);
}

std::uint64_t
detail::NeuralRealtimeTestAccess::shadow_processed(const GpuNeuralRealtimeNode& node) noexcept {
    return node.impl_->worker.counters().processed;
}

std::uint64_t
detail::NeuralRealtimeTestAccess::in_flight_high_water(const GpuNeuralRealtimeNode& node) noexcept {
    return node.impl_->telemetry.snapshot().in_flight_high_water;
}

bool detail::NeuralRealtimeTestAccess::gpu_lagging(const GpuNeuralRealtimeNode& node) noexcept {
    return node.impl_->recent.lagging();
}

void detail::NeuralRealtimeTestAccess::assume_authenticated(GpuNeuralRealtimeNode& node) noexcept {
    node.impl_->production_backend = true;
}

void detail::NeuralRealtimeTestAccess::skip_shadow_publish(GpuNeuralRealtimeNode& node,
                                                           bool skip) noexcept {
    node.impl_->test_skip_publish = skip;
}

void detail::NeuralRealtimeTestAccess::request_recovery(GpuNeuralRealtimeNode& node,
                                                        SharedIoRecoveryReason reason) noexcept {
    auto& s = *node.impl_;
    s.fail(reason, s.bridge ? s.bridge->next_sequence() : s.cpu_next_sequence);
}

detail::RealtimeGpuNodePath
detail::NeuralRealtimeTestAccess::path(GpuNeuralRealtimeNode& node) noexcept {
    return realtime_gpu_node_path(&node);
}

} // namespace pulp::gpu_audio
