#pragma once

/// @file adapter_boundary.hpp
/// The shared adapter-boundary core.
///
/// Every per-format plugin adapter (CLAP, VST3, AU v2/v3, AAX, LV2, WAM/WCLAP,
/// standalone) sits between a host ABI and one `Processor`. The *host-ABI glue*
/// is genuinely format-specific — the event structs, the pointer layouts, the
/// transport flag bits all differ. But the boundary *logic* those adapters
/// wrap around the glue is identical, and it was copy-pasted at different
/// fidelity per adapter with nothing that noticed when a copy drifted. This
/// header is where that logic is consolidated as adapters migrate onto it. The
/// adoption is deliberately per-component and still partial:
///
///   1. **f64 (double) marshalling** — the `float`⇄`double` block copies a
///      double-precision host hands the adapter. Consumed by `clap_adapter.cpp`
///      and `vst3_adapter.cpp`; the AU adapter still marshals f64 through its
///      own path.
///   2. **transport → `ProcessContext`** — `HostTransport` is the neutral,
///      already-decoded transport an adapter fills from its host playhead; a
///      single mapper writes the `ProcessContext` transport fields, derives the
///      bar when the host did not supply one, and diffs the change-flags. The
///      per-format decode (CLAP fixed-point beattime, VST3 `barPositionMusic`,
///      AU seconds, LV2 `time:Position` atom properties, …) stays in the
///      adapter. Consumed by `clap_adapter.cpp` and `lv2_entry.hpp`; VST3 and
///      AU drive `detail::playhead_diff` directly.
///   3. **latency-compensated bypass** — `LatencyCompensatedBypass` is the
///      per-channel dry delay line that keeps a bypassed signal sample-aligned
///      with the host's plugin-delay-compensation. CLAP and VST3 feed it inline
///      (they also marshal f64 host buffers); AU v2, AU v3, and AAX route their
///      float bypass pass-through through the shared `render_bypass_passthrough`
///      helper. LV2 has no adapter-level bypass short-circuit (its `run()`
///      always calls `process()`), so there is no dry copy to compensate.
///   4. **parameter dual-write** — `apply_param_value` enqueues an incoming
///      host param event for the sample-accurate DSP cursor *and* publishes it
///      to the RT-safe listener path, the pair every adapter must keep in sync.
///      Consumed by `clap_adapter.cpp` and `vst3_adapter.cpp`; AU applies host
///      params through its own store writes.
///   5. **output-parameter publication** — the bookkeeping around reporting
///      plugin-side parameter changes back to the host for automation
///      recording: resolving a param id to its scratch-vector index, snapshotting
///      values before `process()`, and the bitwise post-`process()` diff. The
///      host-ABI emit stays in the adapter. Consumed by `clap_adapter.cpp` and
///      `vst3_adapter.cpp`.
///   6. **MPE per-note-expression sidecar** — `MpeSidecar` owns the
///      `MpeVoiceTracker` + `MpeBuffer` + inbound-offset cursor + descriptor
///      opt-in flag, and the enable / bind / per-block clear-run-attach dance an
///      adapter wraps around its MIDI decode. The per-format expression *decode*
///      (VST3 `kNoteExpressionValueEvent`, CLAP `clap_event_note_expression_t`)
///      stays in the adapter — it synthesizes channel-wide MIDI via
///      `mpe_expression.hpp` into the shared `MidiBuffer` this consumes.
///      Consumed by `clap_adapter.cpp` and `vst3_adapter.cpp`.
///
/// **Real-time contract.** Everything here runs on the audio/render thread and
/// is allocation-, lock-, and syscall-free after `prepare()`: the only place
/// that touches the heap is `LatencyCompensatedBypass::prepare()`, which the
/// adapter calls at activate/setup time off the audio thread. The functions are
/// pure and header-only so the parity-matrix test (`test_adapter_boundary_
/// parity.cpp`) can drive one processor through every format's boundary profile
/// and assert identical observable behavior without standing up a host SDK.

#include <pulp/format/processor.hpp>
#include <pulp/format/detail/playhead_diff.hpp>
#include <pulp/signal/delay_line.hpp>
#include <pulp/signal/rt_work_counter.hpp> // defines PULP_RT_WORK_COUNTERS (0 when unset)
#include <pulp/state/parameter_event_queue.hpp>
#include <pulp/state/store.hpp>

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace pulp::format::boundary {

/// Channel ceiling — the single source of truth for the per-bus channel count
/// every adapter caps at. `clap_adapter::kMaxChannels` and `au::kMaxChannels`
/// are `static_cast<int>` aliases of this value; the LV2 adapter keeps an
/// independent `kMaxChannels = 8` literal (its header deliberately does not pull
/// in this one) cross-referenced back here. Change the ceiling here.
inline constexpr std::size_t kBoundaryMaxChannels = 8;

// ---------------------------------------------------------------------------
// 1. f64 (double) marshalling
//
// Raw-pointer block copies for the double-precision host boundary. A host that
// runs the graph in `double` hands the adapter `double*` buffers; the shared
// `Processor` renders in `float`, so the adapter converts in and out. These are
// the exact loops that were duplicated in three TUs. `count` is the per-block
// frame count; all three are branch-light and vectorise.
// ---------------------------------------------------------------------------

/// Widen `count` floats `src → dst` as doubles. No-op on a null pointer.
inline void copy_f32_to_f64(const float* src, double* dst,
                            std::uint32_t count) noexcept {
    if (!src || !dst) return;
    for (std::uint32_t i = 0; i < count; ++i)
        dst[i] = static_cast<double>(src[i]);
}

/// Narrow `count` doubles `src → dst` as floats. No-op on a null pointer.
inline void copy_f64_to_f32(const double* src, float* dst,
                            std::uint32_t count) noexcept {
    if (!src || !dst) return;
    for (std::uint32_t i = 0; i < count; ++i)
        dst[i] = static_cast<float>(src[i]);
}

/// Zero `count` doubles. No-op on a null pointer.
inline void zero_f64(double* dst, std::uint32_t count) noexcept {
    if (!dst) return;
    for (std::uint32_t i = 0; i < count; ++i) dst[i] = 0.0;
}

// ---------------------------------------------------------------------------
// 2. transport → ProcessContext
// ---------------------------------------------------------------------------

/// Format-neutral transport snapshot, already decoded from a host playhead into
/// canonical units (quarter-note beats, samples, real BPM). `validity` says
/// which values the host actually supplied this block; an unavailable field
/// leaves the corresponding `ProcessContext` value at its compatibility
/// default. An empty mask represents a host that supplied no transport.
struct HostTransport {
    TransportValidity validity{};

    bool is_playing = false;
    bool is_recording = false;
    bool is_looping = false;

    double tempo_bpm = 120.0;

    double position_beats = 0.0;  ///< quarter notes

    std::int64_t position_samples = 0;

    int time_sig_numerator = 4;
    int time_sig_denominator = 4;

    double loop_start_beats = 0.0;  ///< meaningful only when is_looping
    double loop_end_beats = 0.0;

    /// A host that publishes a precomputed bar sets `TransportField::Bar`;
    /// otherwise the mapper derives it from valid beats and time signature.
    std::int64_t host_bar = 0;

    /// Host-reported start of the current bar, in quarter notes. Set
    /// `TransportField::BarStart` only when the host supplied it.
    double bar_start_beats = 0.0;

    std::int64_t host_time_ns = 0;
    FrameRate frame_rate = FrameRate::unknown;
};

/// Write @p transport into @p ctx's transport fields, derive the bar when the
/// host did not supply one, then diff @p ctx against @p snapshot to populate
/// `tempo_changed` / `time_sig_changed` / `transport_changed` /
/// `transport_started` / `transport_jump` and advance the snapshot in place.
///
/// Pure aside from the in-place snapshot update; no allocation. The snapshot is
/// the adapter's per-instance previous-block state (a `PlayheadSnapshot`
/// member), so a first block after construction raises no spurious change
/// flags. `ctx.sample_rate` / `ctx.num_samples` must already be set — the diff
/// uses them to tell a continuous beat advance from a seek.
inline void apply_host_transport(ProcessContext& ctx, const HostTransport& transport,
                                 detail::PlayheadSnapshot& snapshot) noexcept {
    ctx.transport_validity = transport.validity;
    if (transport.validity.has(TransportField::Playing))
        ctx.is_playing = transport.is_playing;
    if (transport.validity.has(TransportField::Recording))
        ctx.is_recording = transport.is_recording;
    if (transport.validity.has(TransportField::Looping))
        ctx.is_looping = transport.is_looping;
    if (transport.validity.has(TransportField::Tempo))
        ctx.tempo_bpm = transport.tempo_bpm;
    if (transport.validity.has(TransportField::BeatPosition))
        ctx.position_beats = transport.position_beats;
    if (transport.validity.has(TransportField::SamplePosition))
        ctx.position_samples = transport.position_samples;
    if (transport.validity.has(TransportField::TimeSignature)) {
        ctx.time_sig_numerator = transport.time_sig_numerator;
        ctx.time_sig_denominator = transport.time_sig_denominator;
    }
    if (transport.validity.has(TransportField::LoopRange)) {
        ctx.loop_start_beats = transport.loop_start_beats;
        ctx.loop_end_beats = transport.loop_end_beats;
    }
    if (transport.validity.has(TransportField::HostTime))
        ctx.host_time_ns = transport.host_time_ns;
    if (transport.validity.has(TransportField::FrameRate))
        ctx.frame_rate = transport.frame_rate;
    ctx.transport_validity.set(TransportField::BarStart, false);
    if (transport.validity.has(TransportField::BarStart))
        detail::set_host_bar_start(ctx, transport.bar_start_beats);
    if (transport.validity.has(TransportField::Bar)) {
        ctx.bar = transport.host_bar;
    } else if (transport.validity.has(TransportField::BeatPosition) &&
               transport.validity.has(TransportField::TimeSignature) &&
               std::isfinite(ctx.position_beats) &&
               ctx.time_sig_numerator > 0 && ctx.time_sig_denominator > 0) {
        ctx.transport_validity.set(TransportField::Bar, detail::derive_bar_from_beats(ctx));
    }
    detail::compute_playhead_changes(
        ctx, snapshot, detail::TransportDiffMode::FieldValidity);
}

// ---------------------------------------------------------------------------
// 3. latency-compensated bypass
// ---------------------------------------------------------------------------

/// Per-channel dry-signal delay used by an adapter's bypass path.
///
/// A latent processor is compensated by the host: the host delays every *other*
/// track by the plugin's reported latency so the plugin path stays aligned.
/// When the plugin is bypassed the adapter emits the dry input directly, but
/// that input is now @e early relative to the host's compensation by exactly
/// the reported latency — so a correct bypass delays the dry signal by the same
/// amount. CLAP and VST3 both drive this class; AU/AAX/LV2 still memcpy the
/// input straight through and are a `latency` samples early while bypassed.
///
/// `prepare()` (off the audio thread) sizes the lines. `process_channel()` is
/// RT-safe. A reported latency of `<= 0` means no compensation, and
/// `process_channel()` degrades to a plain copy so callers use one code path.
template <std::size_t MaxChannels = kBoundaryMaxChannels>
class LatencyCompensatedBypassT {
public:
    /// Size the per-channel delay to @p latency_samples (the processor's
    /// *reported* latency, i.e. already run through `reported_latency_samples()`
    /// so the host-quirk clamp applies). Allocates; call off the audio thread at
    /// activate/setup. A value `<= 0` disables compensation and frees nothing
    /// the hot path touches.
    void prepare(int latency_samples) {
        delay_samples_ = latency_samples > 0 ? latency_samples : 0;
        if (delay_samples_ > 0) {
            for (auto& line : lines_) line.prepare(delay_samples_);
        }
    }

    /// Clear the delay history without resizing (e.g. on a transport reset).
    void reset() {
        for (auto& line : lines_) line.reset();
    }

    /// True when a non-zero reported latency is being compensated.
    bool is_latency_compensated() const noexcept { return delay_samples_ > 0; }

    /// The compensation delay in samples (0 when uncompensated).
    int delay_samples() const noexcept { return delay_samples_; }

    /// Number of per-channel delay lines this instance owns.
    static constexpr std::size_t channel_capacity() noexcept { return MaxChannels; }

    /// Push one dry sample through channel @p ch's delay and return the
    /// compensated output (`in[n - delay]` in steady state). Returns @p in
    /// unchanged when uncompensated or @p ch is out of range, so a caller that
    /// already gated on `is_latency_compensated()` gets a 1:1 replacement for a
    /// raw `DelayLine::process`. RT-safe. Callers that mix compensated and
    /// uncompensated channels in one block (more channels than
    /// `channel_capacity()`) must gate on `is_latency_compensated()` themselves
    /// so every channel takes the same path.
    float process_sample(float in, std::size_t ch) {
        if (delay_samples_ <= 0 || ch >= lines_.size()) return in;
        return lines_[ch].process(in, static_cast<float>(delay_samples_));
    }

    /// Emit `in[n - delay]` into @p out for channel @p ch (steady state), or a
    /// straight copy of @p in when uncompensated. A null @p in writes silence
    /// (a bypassed effect fed no dry signal on that channel). RT-safe: no
    /// allocation, no lock. @p out must be valid for @p count samples.
    void process_channel(float* out, const float* in, std::uint32_t count,
                         std::size_t ch) {
        if (!out) return;
        if (delay_samples_ <= 0 || ch >= lines_.size()) {
            // Uncompensated: straight dry passthrough (or silence with no input).
            if (in) {
                if (out != in) std::memcpy(out, in, sizeof(float) * count);
            } else {
                std::memset(out, 0, sizeof(float) * count);
            }
            return;
        }
        auto& line = lines_[ch];
        const float delay = static_cast<float>(delay_samples_);
        if (in) {
            for (std::uint32_t i = 0; i < count; ++i)
                out[i] = line.process(in[i], delay);
        } else {
            for (std::uint32_t i = 0; i < count; ++i)
                out[i] = line.process(0.0f, delay);
        }
    }

private:
    std::array<signal::DelayLine, MaxChannels> lines_{};
    int delay_samples_ = 0;
};

using LatencyCompensatedBypass = LatencyCompensatedBypassT<kBoundaryMaxChannels>;

/// Render one bypassed block: copy main input → output per channel, latency-
/// compensated through @p bypass so the dry signal stays sample-aligned with
/// the host's plugin-delay-compensation, and zero any output channel without a
/// matching input. This is the single implementation of the float-buffer
/// bypass pass-through the AU v2/v3 and AAX adapters share; VST3 and CLAP keep
/// their own inline loops because they additionally marshal f64 host buffers
/// (see the per-format usage of `LatencyCompensatedBypass` above).
///
/// **All-or-nothing across the block.** Compensation is applied only when the
/// boundary owns a dry-delay line for *every* output channel — a channel count
/// above `bypass.channel_capacity()` falls back to a zero-delay copy for the
/// whole block, degrading uniformly rather than mixing delayed and undelayed
/// channels (matches the VST3/CLAP `delayed` gate). A zero reported latency
/// collapses to a straight passthrough at no cost.
///
/// @p out_ptrs / @p in_ptrs are the per-channel float pointers (either may hold
/// null entries — a null output channel is skipped, a null/absent input channel
/// yields silence). @p count is the block frame count. RT-safe: no allocation,
/// no lock (the delay lines were sized in `bypass.prepare()` off the audio
/// thread).
template <std::size_t MaxChannels>
inline void render_bypass_passthrough(
    LatencyCompensatedBypassT<MaxChannels>& bypass,
    float* const* out_ptrs, int out_channels,
    const float* const* in_ptrs, int in_channels,
    std::uint32_t count) {
    const bool delayed = bypass.is_latency_compensated() &&
        out_channels <= static_cast<int>(bypass.channel_capacity());
    for (int ch = 0; ch < out_channels; ++ch) {
        float* dst = out_ptrs ? out_ptrs[ch] : nullptr;
        if (dst == nullptr) continue;
        const float* src =
            (in_ptrs && ch < in_channels) ? in_ptrs[ch] : nullptr;
        if (delayed) {
            // process_channel emits `src[n - latency]`, or delayed silence when
            // src is null — every channel takes the same delayed path.
            bypass.process_channel(dst, src, count,
                                   static_cast<std::size_t>(ch));
        } else if (src != nullptr) {
            std::memcpy(dst, src, sizeof(float) * count);
        } else {
            std::memset(dst, 0, sizeof(float) * count);
        }
    }
}

// ---------------------------------------------------------------------------
// 4. parameter dual-write
// ---------------------------------------------------------------------------

/// Apply one incoming host parameter-value event, the way every adapter must.
///
/// A host param change has to reach two consumers with different contracts:
///   - the **sample-accurate DSP cursor** (`for_each_subblock` /
///     `ParamCursor`), which reads a sorted `ParameterEventQueue` and applies
///     the value at its exact `sample_offset` within the block; and
///   - the **listener path** (editor / analysis), fed by the RT-safe
///     `set_value_rt` (atomic store + non-allocating SPSC push) rather than the
///     heap-allocating `set_value`.
///
/// Doing only the first leaves listeners stale; doing only the second collapses
/// sample-accurate automation to block-rate. Adapters that read parameters once
/// per block (AU v2, LV2 control ports) pass `sample_offset = 0`.
///
/// @return false if the DSP queue was full and the event was dropped (the
///         listener write still happened); true otherwise. RT-safe.
inline bool apply_param_value(state::ParameterEventQueue& queue,
                              state::StateStore& store,
                              state::ParamID id,
                              std::int32_t sample_offset,
                              float value) {
    const bool queued = queue.push(state::ParameterEvent{id, sample_offset, value});
    store.set_value_rt(id, value);
    return queued;
}

// ---------------------------------------------------------------------------
// 5. output-parameter publication
//
// The mirror of (4): values the *plugin* changed during process() have to reach
// the host so it can record automation. The host-ABI emit differs per format
// (VST3 `IParamValueQueue::addPoint`, CLAP `out_events->try_push`), but the
// bookkeeping around it does not: snapshot every parameter before process(),
// diff after, and skip any parameter that already reported sample-accurate
// explicit events. These are the pieces of that bookkeeping which carry no
// format currency. Consumed by `clap_adapter.cpp` and `vst3_adapter.cpp`.
// ---------------------------------------------------------------------------

/// Work the per-block parameter bookkeeping below does, counted so a test can
/// hold it to a bound without timing it: values read by the pre-process
/// snapshot, values compared by the post-process diff, and parameters stepped
/// over by `find_param_index`. A block with no store write must count nothing,
/// and one with a write about one pass over the parameters; an accidental
/// per-block full scan or nested scan shows up here at any parameter count.
///
/// Counting compiles in only when `PULP_RT_WORK_COUNTERS` is non-zero (the
/// root CMake option, on when tests are built), as for `signal::rt` work
/// counts. Each pass adds once, with a relaxed atomic: no allocation, no lock.
/// The totals are process-wide, so a test reads them around a single-threaded
/// render.
// The same switch as `signal::rt` work counts; a build that does not define it
// (tests off, an installed SDK consumer) counts nothing.
#ifndef PULP_RT_WORK_COUNTERS
#define PULP_RT_WORK_COUNTERS 0
#endif

struct ParamSyncCounts {
    std::uint64_t reads = 0;
    std::uint64_t compares = 0;
    std::uint64_t scans = 0;
    friend constexpr ParamSyncCounts operator-(ParamSyncCounts a, ParamSyncCounts b) noexcept {
        return {a.reads - b.reads, a.compares - b.compares, a.scans - b.scans};
    }
};

namespace detail {
#if PULP_RT_WORK_COUNTERS
inline std::atomic<std::uint64_t> g_param_reads{0};
inline std::atomic<std::uint64_t> g_param_compares{0};
inline std::atomic<std::uint64_t> g_param_scans{0};
#endif
inline void count_param_work([[maybe_unused]] std::uint64_t reads,
                             [[maybe_unused]] std::uint64_t compares,
                             [[maybe_unused]] std::uint64_t scans) noexcept {
#if PULP_RT_WORK_COUNTERS
    if (reads)
        g_param_reads.fetch_add(reads, std::memory_order_relaxed);
    if (compares)
        g_param_compares.fetch_add(compares, std::memory_order_relaxed);
    if (scans)
        g_param_scans.fetch_add(scans, std::memory_order_relaxed);
#endif
}
} // namespace detail

/// True when this build counts parameter-sync work. With counting compiled
/// out every delta is zero, which a gate must not read as "no work".
inline constexpr bool kParamSyncCountersEnabled = PULP_RT_WORK_COUNTERS != 0;

/// Current process-wide totals; subtract two readings for a delta.
inline ParamSyncCounts param_sync_counts() noexcept {
#if PULP_RT_WORK_COUNTERS
    return {detail::g_param_reads.load(std::memory_order_relaxed),
            detail::g_param_compares.load(std::memory_order_relaxed),
            detail::g_param_scans.load(std::memory_order_relaxed)};
#else
    return {};
#endif
}

/// Record a post-process diff over `n` parameters.
inline void count_param_compares(std::size_t n) noexcept {
    detail::count_param_work(0, n, 0);
}

/// Index returned by `find_param_index` when the id is not registered.
inline constexpr std::size_t kParamIndexNotFound = static_cast<std::size_t>(-1);

/// Position of @p id within @p all_params, or `kParamIndexNotFound`.
///
/// The position — not the id — is the key for every per-block scratch vector an
/// adapter sizes off `all_params()` (the value snapshot, the skip-set, the
/// per-parameter host queue cache), so a publication path holding an id has to
/// resolve it back to an index.
///
/// `StateStore::add_parameter` refuses a repeated id, so an id appears at most
/// once in `all_params` and the first match is the only match. The loop still
/// returns on the first hit, so a hand-built list with a repeated id resolves to
/// its first entry. RT-safe.
inline std::size_t find_param_index(std::span<const state::ParamInfo> all_params,
                                    state::ParamID id) noexcept {
    for (std::size_t i = 0; i < all_params.size(); ++i) {
        if (all_params[i].id == id) {
            detail::count_param_work(0, 0, i + 1);
            return i;
        }
    }
    detail::count_param_work(0, 0, all_params.size());
    return kParamIndexNotFound;
}

/// Capture every parameter's current value into @p snapshot, positionally
/// aligned with @p all_params, so a post-process() diff can spot the values the
/// processor changed.
///
/// @p snapshot is resized to match; the adapter must have reserved it to
/// `all_params.size()` off the audio thread (at activate/setup) or the first
/// block grow-and-allocates. RT-safe given that reservation.
inline void snapshot_param_values(const state::StateStore& store,
                                  std::span<const state::ParamInfo> all_params,
                                  std::vector<float>& snapshot) {
    snapshot.resize(all_params.size());
    for (std::size_t i = 0; i < all_params.size(); ++i) {
        snapshot[i] = store.get_value(all_params[i].id);
    }
    detail::count_param_work(all_params.size(), 0, 0);
}

/// Generation-gated pre-process snapshot: which generation it was taken at
/// and whether it can be trusted.
struct ParamSnapshotState {
    std::uint64_t generation = 0;
    bool valid = false;
};

/// Brings @p snapshot up to date for a block whose store generation is
/// @p generation, re-reading every value only when a write landed since the
/// last trusted snapshot. A writer advances the generation before it stores
/// its value, so a snapshot is trusted only when no writer was in flight
/// when it started and none had landed when it ended; a check at the end
/// alone would accept a value read just before an in-flight writer stored
/// its new one, and that parameter would later be reported to the host as a
/// plugin-side change it never made. @p after_read runs between the read and
/// the final check (tests use it to finish a writer there).
template <typename AfterRead = void (*)()>
inline void refresh_param_snapshot(
    const state::StateStore& store, std::span<const state::ParamInfo> all_params,
    std::vector<float>& snapshot, ParamSnapshotState& state, std::uint64_t generation,
    AfterRead&& after_read = [] {}) {
    if (state.valid && state.generation == generation && snapshot.size() == all_params.size())
        return;
    const bool quiet_before = store.state_snapshot_is_current(generation);
    snapshot_param_values(store, all_params, snapshot);
    after_read();
    state.generation = generation;
    state.valid = quiet_before && store.state_snapshot_is_current(generation);
}

/// True when @p current differs from @p snapshotted, compared *bitwise*.
///
/// Deliberately not `current != snapshotted`. The question this answers is "did
/// the stored bits move", not "are these numerically equal", and the two differ
/// at the edges every parameter store hits eventually: a NaN parameter would
/// compare unequal to itself under `!=` and be republished on every single block
/// forever, while `+0.0`/`-0.0` compare equal under `!=` and would silently drop
/// a real store write. RT-safe.
inline bool changed_since_snapshot(float current, float snapshotted) noexcept {
    return std::memcmp(&current, &snapshotted, sizeof(float)) != 0;
}

// ---------------------------------------------------------------------------
// 6. MPE per-note-expression sidecar
//
// A format that carries per-note expression feeds a Processor that opted into
// MPE (PluginDescriptor::supports_mpe) through Pulp's MPE model: inbound MIDI
// runs an MpeVoiceTracker whose callbacks append per-note deltas to an
// MpeBuffer, and that buffer is handed to the Processor for exactly the duration
// of one process() call. CLAP and VST3 each open-coded the identical enable /
// bind / per-block clear-run-attach dance around their own event decode;
// MpeSidecar is the single owner of it. The per-format expression *decode*
// (VST3 kNoteExpressionValueEvent, CLAP clap_event_note_expression_t) stays in
// the adapter — it synthesizes channel-wide MIDI via mpe_expression.hpp into the
// shared MidiBuffer this consumes.
// ---------------------------------------------------------------------------

/// Owns the MPE tracker + expression buffer + inbound-offset cursor an adapter
/// wraps around its MIDI decode, plus the descriptor opt-in flag. An adapter
/// holds one as a direct member; each method runs on the thread named in its doc.
///
/// **Non-movable by contract.** `configure()` binds the tracker's callbacks to
/// references into `buffer` and `current_sample_offset`; moving or copying the
/// struct after that would leave those callbacks pointing at the old storage.
/// Adapters embed it in an object that is itself never moved after construction,
/// so copy/move are deleted to make the invariant a compile error rather than a
/// silent dangling capture.
struct MpeSidecar {
    midi::MpeVoiceTracker tracker;
    midi::MpeBuffer buffer;
    /// Sample offset stamped onto every expression event the tracker emits for
    /// the MIDI event currently being processed; updated per event in `run()`.
    std::int32_t current_sample_offset = 0;
    /// Mirrors `PluginDescriptor::effective_capabilities().supports_mpe`.
    bool enabled = false;
    /// Set by the bound expression callbacks when fixed storage is exhausted.
    bool expression_event_dropped = false;

    MpeSidecar() = default;
    MpeSidecar(const MpeSidecar&) = delete;
    MpeSidecar& operator=(const MpeSidecar&) = delete;
    MpeSidecar(MpeSidecar&&) = delete;
    MpeSidecar& operator=(MpeSidecar&&) = delete;

    /// Enable the sidecar per the descriptor opt-in and, when enabled, bind the
    /// tracker's callbacks to `buffer` / `current_sample_offset`. Host-thread
    /// setup (init / after `define_parameters()`); never the audio thread. Call
    /// once per plugin instance.
    void configure(bool supports_mpe) {
        enabled = supports_mpe;
        if (enabled) {
            midi::bind_tracker_to_buffer(
                tracker, buffer, current_sample_offset, &expression_event_dropped);
        }
    }

    /// Reserve the expression buffer to @p event_capacity and pin it to
    /// realtime-capacity mode so `run()` never allocates — one inbound MIDI
    /// event can fan out to several expression events (note-on + bend + pressure
    /// + timbre). Off the audio thread (activate / setup).
    void reserve(std::size_t event_capacity) {
        buffer.reserve(event_capacity);
        buffer.set_realtime_capacity_limit(true);
    }

    /// Drop adapter-owned per-note state so a re-activation / processor reset
    /// cannot route a stale noteId. This deliberately cannot reset downstream
    /// voices: the generic sidecar has no knowledge of the processor's allocator.
    /// Deactivation adapters therefore call `Processor::release()` first, and a
    /// live reset is paired with `ProcessContext::reset_requested` so the
    /// processor clears its own DSP/voice state. Fixed-storage and audio-thread
    /// safe; performs no allocation and invokes no callbacks.
    void reset() noexcept {
        tracker.reset();
        buffer.clear();
        current_sample_offset = 0;
        expression_event_dropped = false;
    }

    /// Per-block: when enabled, clear the buffer, run @p midi_in through the
    /// tracker (stamping each emitted expression event with its source event's
    /// `sample_offset`), and attach the buffer to @p processor for this
    /// `process()` call; when disabled, detach any previously-attached buffer.
    ///
    /// @p midi_in must already be in the order the adapter wants the tracker to
    /// see (VST3 sorts its buffer first; CLAP and AU use host delivery order).
    /// Returns false after reconciling when the source stream or expression
    /// output could not be represented completely. Source incompleteness is
    /// rejected even when MPE is disabled. RT-safe provided `reserve()` ran off
    /// the audio thread.
    template <typename MidiRange>
    [[nodiscard]] bool run(Processor& processor, const MidiRange& midi_in) {
        if constexpr (requires { midi_in.dropped_event_count(); }) {
            if (midi_in.dropped_event_count() != 0) {
                // Source-stream completeness is required even when the
                // processor did not opt into MPE: a retained attack followed
                // by a dropped release can stick an ordinary MIDI voice too.
                reset();
                processor.set_mpe_input(enabled ? &buffer : nullptr);
                return false;
            }
        }
        if (enabled) {
            buffer.clear();
            expression_event_dropped = false;
            // Releases that could not fit at the end of the previous block
            // must lead this block before any new starts. The tracker blocks
            // note-ons while this fixed queue is nonempty, so no voice can be
            // orphaned and the queue remains bounded by tracker polyphony.
            current_sample_offset = 0;
            tracker.flush_pending_note_offs();
            for (const auto& ev : midi_in) {
                current_sample_offset = ev.sample_offset;
                tracker.process(ev);
            }
            if (expression_event_dropped) {
                // Expression callbacks observe tracker state after mutation. If
                // any fixed-capacity append fails, discard the partial stream
                // and tracker state together; the adapter requests a processor
                // reset so neither side retains a newer voice snapshot.
                reset();
                processor.set_mpe_input(&buffer);
                return false;
            }
            processor.set_mpe_input(&buffer);
        } else {
            processor.set_mpe_input(nullptr);
        }
        return true;
    }
};

}  // namespace pulp::format::boundary
