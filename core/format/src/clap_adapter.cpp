// CLAP Adapter implementation
// Implements the CLAP C API wrapping a Pulp Processor

#include "normalized_midi7.hpp"
#include "clap_remote_controls.hpp"
#include "clap_note_name.hpp"

#include <pulp/runtime/trace.hpp>
#include <pulp/format/detail/host_sample_position.hpp>
#include <pulp/format/clap_adapter.hpp>
#include <pulp/format/descriptor_agreement.hpp>
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/adapter_boundary.hpp>
#include <pulp/format/max_block_contract.hpp>
#include <pulp/format/process_timing.hpp>
#include <pulp/format/mpe_expression.hpp>
#include <pulp/format/quirk_apply.hpp>
#include <pulp/format/ara.hpp>
#include <pulp/format/detail/midi_out_offset.hpp>
#include <pulp/format/detail/playhead_diff.hpp>
#include <pulp/midi/ump_conversion.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>
#include <clap/ext/preset-load.h>
#include <algorithm>
#include <array>
#include <span>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <pulp/runtime/plugin_instance_hooks.hpp>

namespace pulp::format::clap_adapter {

namespace {

thread_local bool g_clap_process_running = false;
thread_local bool g_clap_host_writing_param = false;

class ScopedClapProcess final {
public:
    ScopedClapProcess() noexcept : previous_(g_clap_process_running) {
        g_clap_process_running = true;
    }
    ~ScopedClapProcess() { g_clap_process_running = previous_; }
private:
    bool previous_;
};

class ScopedClapHostParamWrite final {
public:
    ScopedClapHostParamWrite() noexcept : previous_(g_clap_host_writing_param) {
        g_clap_host_writing_param = true;
    }
    ~ScopedClapHostParamWrite() { g_clap_host_writing_param = previous_; }
private:
    bool previous_;
};

void request_param_flush(PulpClapPlugin* self) {
    if (self->host && self->host_params && self->host_params->request_flush) {
        self->host_params->request_flush(self->host);
    }
}

void queue_outbound_param_event(PulpClapPlugin* self, OutboundParamEvent event) {
    (void)self->outbound_param_events.try_push(event);
    // request_flush() is explicitly thread-safe and non-audio-thread in CLAP.
    // The callbacks below run inline on the editor/main thread. When processing
    // is active, process() will usually win the race and drain the event first;
    // the scheduled flush is harmless and hosts are expected to coalesce it.
    request_param_flush(self);
}

void mark_queued_value_emitted(PulpClapPlugin* self, state::ParamID id) {
    const auto params = self->store.all_params();
    if (self->output_param_has_event.size() != params.size()) return;
    const auto index = boundary::find_param_index(params, id);
    if (index != boundary::kParamIndexNotFound) {
        self->output_param_has_event[index] = 1;
    }
}

bool drain_outbound_param_events(PulpClapPlugin* self,
                                 const clap_output_events_t* out) {
    if (!out || !out->try_push) return false;

    OutboundParamEvent queued{};
    while (self->pending_outbound_param_event ||
           self->outbound_param_events.try_pop(queued)) {
        if (self->pending_outbound_param_event) {
            queued = *self->pending_outbound_param_event;
        }
        bool pushed = false;
        if (queued.kind == OutboundParamEventKind::Value) {
            clap_event_param_value_t ev{};
            ev.header.size = sizeof(ev);
            ev.header.type = CLAP_EVENT_PARAM_VALUE;
            ev.header.time = 0;
            ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            ev.param_id = queued.param_id;
            ev.cookie = nullptr;
            ev.note_id = -1;
            ev.port_index = -1;
            ev.channel = -1;
            ev.key = -1;
            ev.value = static_cast<double>(queued.value);
            pushed = out->try_push(out, &ev.header);
            if (pushed) mark_queued_value_emitted(self, queued.param_id);
        } else {
            clap_event_param_gesture_t ev{};
            ev.header.size = sizeof(ev);
            ev.header.type = queued.kind == OutboundParamEventKind::GestureBegin
                ? CLAP_EVENT_PARAM_GESTURE_BEGIN
                : CLAP_EVENT_PARAM_GESTURE_END;
            ev.header.time = 0;
            ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            ev.param_id = queued.param_id;
            pushed = out->try_push(out, &ev.header);
        }
        if (!pushed) {
            self->pending_outbound_param_event = queued;
            return false;
        }
        self->pending_outbound_param_event.reset();
    }
    return true;
}

constexpr std::size_t kRealtimeMidiEventCapacity = state::ParameterEventQueue::kCapacity;
constexpr std::size_t kRealtimeMidiSysexCapacity = 128;
constexpr std::size_t kRealtimeMidiSysexPayloadCapacity = 4096;

void resize_f64_boundary_scratch(
    std::array<std::vector<float>, kMaxChannels>& scratch,
    std::size_t frames) {
    for (auto& channel : scratch) channel.assign(frames, 0.0f);
}

// f64 marshalling lives in the shared adapter-boundary core (SF-1); alias the
// unqualified names this TU already used so the call sites stay untouched.
using pulp::format::boundary::copy_f32_to_f64;
using pulp::format::boundary::copy_f64_to_f32;
using pulp::format::boundary::zero_f64;

// Decode CLAP's host transport into the format-neutral boundary struct. The
// shared adapter-boundary core then writes the ProcessContext transport fields,
// derives the bar when the host supplies none, and diffs the change flags. The
// CLAP-specific work is the flag / fixed-point decode here.
//
// A null @p tr yields an empty validity mask, which leaves every ProcessContext
// transport field at its compatibility default.
// @p sample_rate converts CLAP's seconds timeline to a sample position.
boundary::HostTransport decode_clap_transport(const clap_event_transport_t* tr,
                                              double sample_rate) {
    boundary::HostTransport transport;
    if (!tr) return transport;

    const uint32_t flags = tr->flags;

    transport.is_playing = (flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
    transport.is_recording = (flags & CLAP_TRANSPORT_IS_RECORDING) != 0;
    transport.is_looping = (flags & CLAP_TRANSPORT_IS_LOOP_ACTIVE) != 0;
    transport.validity.set(TransportField::Playing);
    transport.validity.set(TransportField::Recording);
    transport.validity.set(TransportField::Looping);
    if (flags & CLAP_TRANSPORT_HAS_TEMPO) {
        transport.validity.set(TransportField::Tempo);
        transport.tempo_bpm = tr->tempo;
    }
    if (flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) {
        transport.validity.set(TransportField::BeatPosition);
        transport.position_beats =
            static_cast<double>(tr->song_pos_beats) / CLAP_BEATTIME_FACTOR;
    }
    if (flags & CLAP_TRANSPORT_HAS_SECONDS_TIMELINE) {
        static_assert(pulp::format::kClapSectimeFactor == CLAP_SECTIME_FACTOR);
        if (const auto position =
                pulp::format::clap_sectime_to_samples(tr->song_pos_seconds, sample_rate)) {
            transport.validity.set(TransportField::SamplePosition);
            transport.position_samples = *position;
        }
    }
    if (flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE) {
        transport.validity.set(TransportField::TimeSignature);
        transport.time_sig_numerator = static_cast<int>(tr->tsig_num);
        transport.time_sig_denominator = static_cast<int>(tr->tsig_denom);
    }

    // CLAP has no flag for `bar_start`, and a host without a meter leaves it
    // zero, so it needs both timelines. The shared mapper also refuses a value
    // the playhead does not lie in.
    if ((flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) &&
        (flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE)) {
        transport.validity.set(TransportField::BarStart);
        transport.bar_start_beats = static_cast<double>(tr->bar_start) / CLAP_BEATTIME_FACTOR;
    }

    // Cycle / loop range. CLAP gates this on CLAP_TRANSPORT_IS_LOOP_ACTIVE;
    // loop_start_beats / loop_end_beats are CLAP fixed-point `clap_beattime` so
    // they convert through the same factor as song_pos_beats. Mark the range
    // available only while the loop is active.
    if (transport.is_looping) {
        transport.validity.set(TransportField::LoopRange);
        transport.loop_start_beats =
            static_cast<double>(tr->loop_start_beats) / CLAP_BEATTIME_FACTOR;
        transport.loop_end_beats =
            static_cast<double>(tr->loop_end_beats) / CLAP_BEATTIME_FACTOR;
    }

    // Bar index. CLAP exposes `bar_number` directly (bar at song pos 0 has bar
    // 0) whenever it supplies a beats timeline, so prefer that over deriving
    // from beats; otherwise the mapper derives it.
    if (flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) {
        transport.validity.set(TransportField::Bar);
        transport.host_bar = static_cast<int64_t>(tr->bar_number);
    }

    // Host clock / SMPTE frame rate stay at the documented "host did not
    // provide" sentinels (host_time_ns = 0, frame_rate = unknown): CLAP 1.2.2's
    // `clap_event_transport` carries neither field.
    return transport;
}
}

static PulpClapPlugin* get_self(const clap_plugin_t* plugin) {
    return static_cast<PulpClapPlugin*>(plugin->plugin_data);
}

static void clear_midi_event_buffers(PulpClapPlugin& self) {
    self.midi_in.clear();
    self.midi_in.clear_sysex();
    self.midi_out.clear();
    self.midi_out.clear_sysex();
}

// Read a CLAP event by value from the (possibly-misaligned) header
// pointer handed out by `clap_input_events.get()`. Hosts may pack
// variable-size events back-to-back without padding to the strictest
// member alignment, so `reinterpret_cast<const Foo*>(hdr)` can yield a
// pointer that violates alignof(Foo) — access to any 8-byte member
// (e.g. `double velocity` in `clap_event_note_t`) is then UB. UBSan
// caught this in the CLAP MIDI event tests. memcpy into a stack local
// guarantees proper alignment.
template <typename T>
static T load_event(const clap_event_header_t* hdr) {
    // Guard against a short/malformed host event: copying sizeof(T) bytes when
    // hdr->size < sizeof(T) reads past the event (OOB / UB on the audio
    // thread). Copy only the bytes the host actually provided; the rest stay
    // zero-initialized. memcpy-into-a-stack-local also fixes alignment.
    T out{};
    std::memcpy(&out, hdr, std::min(static_cast<std::size_t>(hdr->size), sizeof(T)));
    return out;
}

// The two fields of a CLAP_EVENT_PARAM_VALUE the store needs. A full-size,
// aligned event (what hosts send) is the struct the host built, so the fields
// are read in place; copying the whole event cost an out-of-line memcpy per
// event, a third of a dense block. A short or misaligned event is copied.
struct ParamValueFields {
    clap_id param_id = 0;
    double value = 0.0;
};
static ParamValueFields load_param_value(const clap_event_header_t* hdr) {
    if (hdr->size >= sizeof(clap_event_param_value_t) &&
        reinterpret_cast<std::uintptr_t>(hdr) % alignof(clap_event_param_value_t) == 0) {
        const auto* ev = reinterpret_cast<const clap_event_param_value_t*>(hdr);
        return {ev->param_id, ev->value};
    }
    const auto ev = load_event<clap_event_param_value_t>(hdr);
    return {ev.param_id, ev.value};
}

bool clap_init(const clap_plugin_t* plugin) {
    PULP_TRACE_SCOPE_NAMED("lifecycle", "clap_init");
    auto* self = get_self(plugin);
    self->main_thread_id = std::this_thread::get_id();
    self->owner_alive.reset();
    // Libraries that set up per-plug-in process state (the GPU device layer's
    // Dawn bootstrap) do it now, before the Processor exists. The hooks see the
    // attempt: a factory that returns no processor below has still announced.
    runtime::notify_plugin_instance_created(self->descriptor_snapshot.bundle_id);
    self->processor = self->factory();
    if (!self->processor) return false;
    // Before any call into the processor: define_parameters() below may read it.
    self->processor->set_runtime_context(make_runtime_context(
#if defined(PULP_WCLAP) && PULP_WCLAP
        WrapperFormat::webclap,
#else
        WrapperFormat::clap,
#endif
        Embedding::plugin, self->host && self->host->name ? self->host->name : "",
        self->host && self->host->version ? self->host->version : ""));
    if (self->descriptor_is_static)
        check_descriptor_agreement(self->descriptor_snapshot, self->processor->descriptor());
    self->panic_state = self->processor->panic_state();
    self->panic_state->attach(self->processor->descriptor().produces_midi);
    self->sample_accurate_params = self->processor->wants_sample_accurate_parameters();
    self->param_events_monitor.arm(!self->sample_accurate_params, &self->param_events);
    // Register before giving the store to the plug-in: a listener may rewrite
    // a value recursively, and capture must observe the outer write BEFORE
    // the nested write so that the final processor value wins.
    self->processor_param_listener = self->store.add_listener(
        [self](state::ParamID id, float value) {
            if (!g_clap_process_running || g_clap_host_writing_param)
                return;
            const auto index = boundary::find_param_index(self->store.all_params(), id);
            if (index < self->processor_param_values.size())
                self->processor_param_values[index] = value;
        },
        state::ListenerThread::Audio);
    self->processor->set_state_store(&self->store);
    self->processor->define_parameters(self->store);
    // The host discovers initial labels in its first parameter enumeration.
    self->reported_display_revision.store(self->store.parameter_display_revision(),
                                          std::memory_order_relaxed);
    self->editor_factory = self->processor->editor_factory();
    request_editor_prewarm(*self->processor);

    if (self->host && self->host->get_extension) {
        self->host_params = static_cast<const clap_host_params_t*>(
            self->host->get_extension(self->host, CLAP_EXT_PARAMS));
    }

    // StateStore callbacks run inline on the writer. Host-originated writes and
    // Processor writes during process() already have their own adapter paths,
    // so suppress those and queue only editor/main-thread changes. This yields
    // the exact BEGIN -> VALUE(s) -> END stream required for host touch/latch
    // automation and remains available while transport is stopped.
    self->store.set_gesture_callbacks(
        [self](state::ParamID id) {
            if (g_clap_host_writing_param || g_clap_process_running ||
                std::this_thread::get_id() != self->main_thread_id) return;
            if (self->host_write_echo_guard.one_shot_begin_is_echo(id))
                return;
            queue_outbound_param_event(
                self, {OutboundParamEventKind::GestureBegin, id, 0.0f});
        },
        [self](state::ParamID id) {
            if (g_clap_host_writing_param || g_clap_process_running ||
                std::this_thread::get_id() != self->main_thread_id) return;
            if (self->host_write_echo_guard.is_one_shot_echo(id))
                return;
            queue_outbound_param_event(
                self, {OutboundParamEventKind::GestureEnd, id, 0.0f});
        });
    self->outbound_param_listener = self->store.add_listener(
        [self](state::ParamID id, float value) {
            // A write the host made off the main thread (process() applying
            // automation, or params.flush on the audio thread) is remembered
            // so the plug-in mirroring it back on the main thread is not
            // reported as an edit.
            const bool on_main = std::this_thread::get_id() == self->main_thread_id;
            if (g_clap_host_writing_param && (g_clap_process_running || !on_main)) {
                self->host_write_echo_guard.note_host_write(id);
                return;
            }
            if (g_clap_process_running)
                return;
            if (g_clap_host_writing_param || !on_main)
                return;
            if (self->host_write_echo_guard.is_echo(self->store, id))
                return;
            queue_outbound_param_event(
                self, {OutboundParamEventKind::Value, id, value});
        },
        state::ListenerThread::Audio);

    // Resolve host accommodations once via the runtime policy
    // (PULP_HOST_QUIRKS env / set_host_quirk_policy API).
    {
        const auto& host_info = self->processor->runtime_context().host;
        self->host_quirks = resolved_quirks(host_info.type, host_info.version);
    }

    // Inject an automatable Bypass param when the plugin declared none, then
    // detect it (the same boolean-range heuristic VST3/AU use) so
    // clap_process() can honor it with a pass-through short-circuit. No-op
    // when the quirk is off.
    maybe_synthesize_bypass(self->store, self->host_quirks);
    for (const auto& p : self->store.all_params()) {
        // Declared designation wins; falls back to the legacy name/range
        // heuristic for params that declare none (see is_bypass_param).
        if (state::is_bypass_param(p)) {
            self->bypass_param_id = p.id;
            break;
        }
    }

    // Opt this plugin instance into the process-wide MainThreadDispatcher
    // backend. On macOS this installs (or refcount-bumps) a Cocoa backend
    // posting to `dispatch_get_main_queue`, so any
    // `MainThreadDispatcher::call_async` posted while a Pulp CLAP plugin is
    // loaded inside the DAW reaches the host's main thread. On non-mac
    // platforms this is a no-op (returns 0) and the dispatcher stays in "no
    // backend" state until a platform-specific path lands.
    self->main_thread_token = pulp::events::register_plugin_backend();

    // Create PresetManager from plugin descriptor
    auto desc = self->processor->descriptor();
    self->preset_manager = std::make_unique<state::PresetManager>(
        self->store, desc.manufacturer, desc.name);
#if PULP_CLAP_PRESET_LIBRARY
    if (desc.supports_program_change) {
        self->preset_library = std::make_unique<state::PresetLibrary>(
            *self->preset_manager,
            state::PresetLibrary::default_overlay_path(desc.manufacturer, desc.name));
        self->preset_library->enable_program_map();
        self->program_router.set_settings({true, 0, BankSelectMode::msb_lsb});
    }
#endif

    const auto caps = desc.effective_capabilities();

    // Wire MPE sidecar when the plugin opts in. configure() binds the tracker's
    // callbacks; the buffer is reserved + capacity-limited in activate().
    self->mpe.configure(caps.supports_mpe);
    if (self->mpe.enabled) {
        runtime::log_info("CLAP: MPE sidecar enabled for '{}'", desc.name);
    }

    // Wire UMP sidecar when the plugin opts in.
    self->ump_enabled = caps.supports_ump;
    if (self->ump_enabled) {
        runtime::log_info("CLAP: UMP sidecar enabled for '{}'", desc.name);
    }

    // Last, so a flag raised while the processor was being built or wired up is
    // not reported to the host as an edit. request_callback is thread-safe in
    // CLAP; mark_dirty then happens in clap_on_main_thread.
    self->state_keeper.start();
    self->state_dirty.start(*self->processor, [self] {
        if (self->host && self->host->request_callback)
            self->host->request_callback(self->host);
    });

    runtime::log_debug("CLAP: initialized '{}'", desc.name);
    return true;
}

void clap_destroy(const clap_plugin_t* plugin) {
    auto* self = get_self(plugin);
    self->state_dirty.stop();
    if (self->processor)
        self->param_events_monitor.report(*self->processor);
    self->owner_alive.retire();
    self->store.set_gesture_callbacks({}, {});
    self->outbound_param_listener.reset();
    // Symmetric teardown of the MainThreadDispatcher backend installed in
    // clap_init().
    if (self->main_thread_token != 0) {
        pulp::events::unregister_plugin_backend(self->main_thread_token);
        self->main_thread_token = 0;
    }
    delete self;
}

// The host may query the new latency from this callback during activation.
static void publish_latency_changed(PulpClapPlugin* self) {
    if (!self->host || !self->host->get_extension) return;
    auto* ext = static_cast<const clap_host_latency_t*>(
        self->host->get_extension(self->host, CLAP_EXT_LATENCY));
    if (ext && ext->changed) ext->changed(self->host);
}

static uint32_t clap_warm_event_count(const clap_input_events_t*) {
    return 0;
}
static const clap_event_header_t* clap_warm_event_get(const clap_input_events_t*, uint32_t) {
    return nullptr;
}

// Runs the adapter's per-block path once on silence at activation so the
// host's first real block is not charged for cold code and buffers. The run
// stops before the Processor and before anything host-visible, and the
// transport diff is restored so the first real block still reports a start.
static void clap_warm_render_path(const clap_plugin_t* plugin, PulpClapPlugin* self) {
    const int frames = std::min(self->max_buffer_size, 64);
    if (frames <= 0)
        return;
    std::vector<std::vector<float>> storage;
    std::vector<std::vector<float*>> pointers;
    storage.reserve(kMaxChannels * (kMaxInputBuses + kMaxOutputBuses));
    pointers.reserve(kMaxInputBuses + kMaxOutputBuses);
    auto make = [&](uint32_t count, const auto& widths, std::vector<clap_audio_buffer_t>& out) {
        out.assign(count, clap_audio_buffer_t{});
        for (uint32_t b = 0; b < count; ++b) {
            const int channels = std::clamp(widths[b], 0, kMaxChannels);
            auto& ptrs = pointers.emplace_back();
            for (int ch = 0; ch < channels; ++ch)
                ptrs.push_back(storage.emplace_back(static_cast<std::size_t>(frames), 0.0f).data());
            out[b].channel_count = static_cast<uint32_t>(channels);
            out[b].data32 = channels > 0 ? ptrs.data() : nullptr;
        }
    };
    std::vector<clap_audio_buffer_t> inputs, outputs;
    make(std::min<uint32_t>(self->declared_input_bus_count, kMaxInputBuses),
         self->declared_input_channels, inputs);
    make(std::min<uint32_t>(self->declared_output_bus_count, kMaxOutputBuses),
         self->declared_output_channels, outputs);
    clap_input_events_t no_events{nullptr, clap_warm_event_count, clap_warm_event_get};
    clap_process_t process{};
    process.steady_time = -1;
    process.frames_count = static_cast<uint32_t>(frames);
    process.audio_inputs = inputs.empty() ? nullptr : inputs.data();
    process.audio_inputs_count = static_cast<uint32_t>(inputs.size());
    process.audio_outputs = outputs.empty() ? nullptr : outputs.data();
    process.audio_outputs_count = static_cast<uint32_t>(outputs.size());
    process.in_events = &no_events;
    const auto playhead = self->playhead_prev;
    self->warming_render_path = true;
    (void)clap_process(plugin, &process);
    self->warming_render_path = false;
    self->playhead_prev = playhead;
}

bool clap_activate(const clap_plugin_t* plugin, double sr, uint32_t, uint32_t max_frames) {
    PULP_TRACE_SCOPE_NAMED("lifecycle", "clap_activate");
    auto* self = get_self(plugin);
    self->sample_rate = sr;
    self->max_buffer_size = static_cast<int>(max_frames);
    clear_midi_event_buffers(*self);
    auto desc = self->processor->descriptor();
    // The SysEx copy pool is 128 separate 4 KiB payloads per direction, the
    // largest allocation activation makes. A direction with no note port can
    // receive or emit no SysEx, so it gets no pool; a stray copy there drops
    // like any other overflow.
    self->midi_in.reserve(kRealtimeMidiEventCapacity, kRealtimeMidiSysexCapacity,
                          desc.accepts_midi ? kRealtimeMidiSysexPayloadCapacity : 0);
    self->midi_out.reserve(kRealtimeMidiEventCapacity, kRealtimeMidiSysexCapacity,
                           desc.produces_midi ? kRealtimeMidiSysexPayloadCapacity : 0);
    self->midi_in.set_realtime_capacity_limit(true);
    self->midi_out.set_realtime_capacity_limit(true);
    self->mpe.reserve(kRealtimeMidiEventCapacity);
    // A fresh activation must never inherit tracker identities or deferred
    // releases from an earlier activation cycle.
    self->mpe.reset();
    self->ump_buffer.reserve(kRealtimeMidiEventCapacity);
    self->ump_buffer.set_realtime_capacity_limit(true);
    self->param_snapshot.reserve(self->store.all_params().size());
    self->processor_param_values.reserve(self->store.all_params().size());
    self->latest_param_value.assign(self->store.all_params().size(), 0.0f);
    self->latest_param_pending.assign(self->store.all_params().size(), 0);
    self->latest_param_touched.clear();
    self->latest_param_touched.reserve(self->store.all_params().size());
    self->latest_param_writes.clear();
    self->latest_param_writes.reserve(self->store.all_params().size());
    // Sized here, not on the audio thread: process() calls assign()/resize() to
    // all_params().size() at block start, which would grow-and-allocate on the
    // first block without this reserve (param_snapshot mirrors it above).
    self->output_param_has_event.reserve(self->store.all_params().size());

    PrepareContext ctx;
    ctx.sample_rate = sr;
    ctx.max_buffer_size = static_cast<int>(max_frames);
    ctx.input_channels = desc.default_input_channels();
    ctx.output_channels = desc.default_output_channels();
    if (!desc.supported_bus_layouts.empty()) {
        const auto selected = std::min<std::size_t>(
            self->selected_bus_layout, desc.supported_bus_layouts.size() - 1);
        const auto& layout = desc.supported_bus_layouts[selected];
        ctx.input_channels = layout.inputs.empty() ? 0 : layout.inputs.front();
        ctx.output_channels = layout.outputs.empty() ? 0 : layout.outputs.front();
    }

    // Cache the exact layout selected by the host. clap_process() must not call
    // descriptor() (it allocates), but it still has to reject a malformed
    // process block whose bus topology differs from what CLAP advertised.
    // Counts remain exact even when larger than the fixed routing capacity so
    // an unsupported descriptor cannot accidentally validate by truncation.
    const auto* selected_layout = desc.supported_bus_layouts.empty()
        ? nullptr
        : &desc.supported_bus_layouts[std::min<std::size_t>(
              self->selected_bus_layout, desc.supported_bus_layouts.size() - 1)];
    self->declared_input_bus_count = static_cast<uint32_t>(
        selected_layout ? selected_layout->inputs.size() : desc.input_buses.size());
    self->declared_output_bus_count = static_cast<uint32_t>(
        selected_layout ? selected_layout->outputs.size() : desc.output_buses.size());
    self->declared_input_channels.fill(0);
    self->declared_output_channels.fill(0);
    for (std::size_t i = 0;
         i < self->declared_input_channels.size() &&
         i < self->declared_input_bus_count;
         ++i) {
        self->declared_input_channels[i] = selected_layout
            ? selected_layout->inputs[i]
            : desc.input_buses[i].default_channels;
    }
    for (std::size_t i = 0;
         i < self->declared_output_channels.size() &&
         i < self->declared_output_bus_count;
         ++i) {
        self->declared_output_channels[i] = selected_layout
            ? selected_layout->outputs[i]
            : desc.output_buses[i].default_channels;
    }
    self->processor->prepare(ctx);
    self->processor->prepare_f64_fallback_scratch(ctx);
    self->native_f64_enabled = desc.effective_capabilities().supports_f64_audio;

    const auto scratch_frames = static_cast<std::size_t>(max_frames);
    self->silent_input.assign(scratch_frames, 0.0f);
    self->silent_input_ptrs.fill(self->silent_input.data());
    self->missing_inputs_seen.store(false, std::memory_order_relaxed);
    self->missing_inputs_log_pending.store(false, std::memory_order_relaxed);
    resize_f64_boundary_scratch(self->f64_input_scratch, scratch_frames);
    resize_f64_boundary_scratch(self->f64_output_scratch, scratch_frames);
    resize_f64_boundary_scratch(self->f64_sidechain_scratch, scratch_frames);
    for (auto& bus : self->f64_aux_output_scratch) {
        resize_f64_boundary_scratch(bus, scratch_frames);
    }

    // Cache the descriptor-declared channel count of each secondary (aux)
    // output bus so clap_process() can report a bus's declared layout without
    // calling descriptor() — which allocates — on the audio thread. Index i
    // corresponds to host output bus i+1 (the main bus at index 0 is handled
    // separately). Buses beyond the preallocated row count are not routed.
    for (int i = 0; i < kMaxOutputBuses - 1; ++i) {
        const std::size_t bus_index = static_cast<std::size_t>(i) + 1;
        self->declared_aux_channels[i] =
            bus_index < desc.output_buses.size()
                ? desc.output_buses[bus_index].default_channels
                : 0;
    }

    // This activation incorporates changes raised before or during prepare.
    // Drain the flag before sampling the value so a later change stays pending.
    (void)self->processor->consume_latency_changed_flag();
    const int latency =
        reported_latency_samples(self->processor->latency_samples(), self->host_quirks);
    self->bypass.prepare(latency);
    const bool latency_changed = self->activated_latency && *self->activated_latency != latency;
    self->activated_latency = latency;
    self->latency_restart_pending = false;

    // Reset the playhead snapshot — the next process() call is the
    // first block of a fresh activation cycle and must NOT diff against
    // stale transport data from the previous activation. Without this,
    // the first block after a deactivate / reactivate (or reset) would
    // spuriously raise tempo_changed / time_sig_changed /
    // transport_changed against the prior session's last block.
    self->playhead_prev = {};
    self->reset_requested = false;
    self->sidecar_reconcile_requested = false;
    self->timing_discontinuity_pending = true;
    self->timing_block_skipped = false;

    if (latency_changed)
        publish_latency_changed(self);

    self->is_active = true;
    clap_warm_render_path(plugin, self);
    return true;
}

void clap_deactivate(const clap_plugin_t* plugin) {
    auto* self = get_self(plugin);
    if (self->processor)
        self->param_events_monitor.report(*self->processor);
    // Cleared before anything else: a latency change raised from here on is
    // seen by an INACTIVE plugin, which needs no restart. Note that
    // `latency_restart_pending` deliberately survives deactivation — the
    // deactivate/reactivate cycle it is waiting for is the one it asked for.
    self->is_active = false;
    // Processor owns its downstream DSP/voice state; release it before the
    // adapter drops the corresponding tracker identities.
    self->processor->release();
    self->mpe.reset();
    clear_midi_event_buffers(*self);
    self->playhead_prev = {};
    self->reset_requested = false;
    self->sidecar_reconcile_requested = false;
}

bool clap_start_processing(const clap_plugin_t*) { return true; }
void clap_stop_processing(const clap_plugin_t*) {}
void clap_reset(const clap_plugin_t* plugin) {
    auto* self = get_self(plugin);
    // The processor observes the matching reset on its next ProcessContext;
    // the adapter-owned tracker can be cleared immediately while audio is
    // stopped. This keeps both owners on the same reset boundary without
    // coupling the generic sidecar to a particular voice allocator.
    self->mpe.reset();
    clear_midi_event_buffers(*self);
    self->playhead_prev = {};
    self->reset_requested = true;
    self->sidecar_reconcile_requested = false;
    self->timing_discontinuity_pending = true;
}

bool clap_param_modulation_lane(const PulpClapPlugin& self,
                                const clap_event_param_mod_t& event,
                                state::ModulationLane& lane) {
    const auto param_id = static_cast<state::ParamID>(event.param_id);
    const auto* info = self.store.info(param_id);
    if (!info) {
        return false;
    }

    lane = state::ModulationLane{
        .source =
            {
                .id = kClapHostModulationSourceId,
                .scope = state::ModulationScope::Global,
                .rate = state::ModulationRate::Control,
                .units = "CLAP PARAM_MOD",
            },
        .target =
            {
                .param_id = param_id,
                .scope = state::ModulationScope::Global,
                .param_rate = info->rate,
                .modulatable = state::is_modulatable_param(*info),
                .writable = true,
                .units = info->unit,
            },
        .mix = state::ModulationMixMode::Add,
        .depth = static_cast<float>(event.amount),
    };
    return state::validate_modulation_lane(lane).accepted;
}

static bool clap_phase_validate_layout(PulpClapPlugin* self,
                                       const clap_process_t* process,
                                       uint32_t original_num_samples) {
    const auto bus_has_storage = [](const clap_audio_buffer_t& bus) {
        if (bus.channel_count == 0) return true;
        if (bus.data64) {
            for (uint32_t ch = 0; ch < bus.channel_count; ++ch)
                if (!bus.data64[ch]) return false;
            return true;
        }
        if (bus.data32) {
            for (uint32_t ch = 0; ch < bus.channel_count; ++ch)
                if (!bus.data32[ch]) return false;
            return true;
        }
        return false;
    };
    const auto zero_host_outputs = [&] {
        if (!process->audio_outputs) return;
        for (uint32_t b = 0; b < process->audio_outputs_count; ++b) {
            auto& bus = process->audio_outputs[b];
            for (uint32_t ch = 0; ch < bus.channel_count; ++ch) {
                if (bus.data64 && bus.data64[ch]) {
                    zero_f64(bus.data64[ch], original_num_samples);
                } else if (bus.data32 && bus.data32[ch]) {
                    std::memset(bus.data32[ch], 0,
                                sizeof(float) * original_num_samples);
                }
            }
            bus.constant_mask = 0;
        }
    };

    bool malformed_layout =
        process->audio_inputs_count != self->declared_input_bus_count ||
        process->audio_outputs_count != self->declared_output_bus_count ||
        (process->audio_inputs_count > 0 && !process->audio_inputs) ||
        (process->audio_outputs_count > 0 && !process->audio_outputs) ||
        self->declared_input_bus_count > self->declared_input_channels.size() ||
        self->declared_output_bus_count > self->declared_output_channels.size();
    if (!malformed_layout) {
        for (uint32_t b = 0; b < process->audio_inputs_count; ++b) {
            const auto& bus = process->audio_inputs[b];
            if (bus.channel_count != static_cast<uint32_t>(
                    self->declared_input_channels[b]) ||
                !bus_has_storage(bus)) {
                malformed_layout = true;
                break;
            }
        }
    }
    if (!malformed_layout) {
        for (uint32_t b = 0; b < process->audio_outputs_count; ++b) {
            const auto& bus = process->audio_outputs[b];
            if (bus.channel_count != static_cast<uint32_t>(
                    self->declared_output_channels[b]) ||
                !bus_has_storage(bus)) {
                malformed_layout = true;
                break;
            }
        }
    }
    if (!malformed_layout) return true;

    zero_host_outputs();
    self->processor->set_sidechain(nullptr);
    return false;
}

static void clap_phase_decode_param_events(PulpClapPlugin* self,
                                           const clap_process_t* process) {
    ScopedClapHostParamWrite host_write;
    // Reset per-buffer modulation offsets before applying new events
    self->store.reset_all_mod();
    self->param_events.clear();
    self->modulation_events.clear();

    // A block-rate processor's parameters are written once each, after the
    // events are read, with the block's last value: CLAP delivers events in
    // time order, so the last one read is the latest.
    const auto params = self->store.all_params();
    // latest_param_pending: 0 = not touched this block, 1 = a value is
    // waiting, 2 = touched and already written (a gesture flushed it). A
    // parameter enters latest_param_touched once per block, so the list never
    // outgrows the capacity clap_activate() reserved.
    const auto write_latest = [self, params](std::uint32_t index) {
        self->latest_param_pending[index] = 2;
        self->store.set_value_rt(params[index].id, self->latest_param_value[index]);
    };
    const auto flush_latest = [&](state::ParamID id) {
        if (const auto* info = self->store.info(id)) {
            const auto index = static_cast<std::uint32_t>(info - params.data());
            if (index < self->latest_param_pending.size() && self->latest_param_pending[index] == 1)
                write_latest(index);
        }
    };

    // Handle parameter, modulation, and gesture events from host
    auto* in_events = process->in_events;
    if (in_events) {
        uint32_t event_count = in_events->size(in_events);
        for (uint32_t i = 0; i < event_count; ++i) {
            auto* hdr = in_events->get(in_events, i);
            // CLAP event-space gate: non-zero namespace IDs belong to
            // third-party extensions we don't implement. Per spec, those
            // must be ignored — including their types, which may alias
            // core type IDs. clap-validator `param-set-wrong-namespace`.
            if (hdr->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
            if (hdr->type == CLAP_EVENT_PARAM_VALUE) {
                const auto ev = load_param_value(hdr);
                // Shared dual-write (SF-1): enqueue for the sample-accurate DSP
                // cursor AND publish to Main/Audio listeners via the RT-safe
                // set_value_rt path (atomic store + non-allocating SPSC push).
                // The editor calls store.pump_listeners() from its UI tick to
                // deliver the queued notifications; Audio listeners fire inline.
                // A processor that does not read sample-accurate automation
                // gets the value in the store only, so the block's last event
                // wins and nothing is queued.
                if (self->sample_accurate_params) {
                    boundary::apply_param_value(
                        self->param_events, self->store, static_cast<state::ParamID>(ev.param_id),
                        static_cast<int32_t>(hdr->time), static_cast<float>(ev.value));
                } else {
                    const auto id = static_cast<state::ParamID>(ev.param_id);
                    const auto* info = self->store.info(id);
                    const auto index =
                        info ? static_cast<std::size_t>(info - params.data()) : params.size();
                    if (index < self->latest_param_pending.size()) {
                        if (self->latest_param_pending[index] == 0)
                            self->latest_param_touched.push_back(static_cast<std::uint32_t>(index));
                        self->latest_param_pending[index] = 1;
                        self->latest_param_value[index] = static_cast<float>(ev.value);
                    } else {
                        self->store.set_value_rt(id, static_cast<float>(ev.value));
                    }
                }
            } else if (hdr->type == CLAP_EVENT_PARAM_MOD) {
                const auto ev = load_event<clap_event_param_mod_t>(hdr);
                state::ModulationLane lane;
                if (clap_param_modulation_lane(*self, ev, lane)) {
                    // Preserve CLAP's event timestamp for processors that
                    // consume a sample-accurate modulation lane. Keep the
                    // legacy StateStore snapshot in sync for block-rate
                    // processors and existing API consumers.
                    self->modulation_events.push(state::ModulationEvent{
                        static_cast<state::ParamID>(ev.param_id),
                        static_cast<int32_t>(hdr->time),
                        static_cast<float>(ev.amount)});
                    self->store.set_mod_offset(
                        static_cast<state::ParamID>(ev.param_id),
                        static_cast<float>(ev.amount));
                }
            } else if (hdr->type == CLAP_EVENT_PARAM_GESTURE_BEGIN) {
                const auto ev = load_event<clap_event_param_gesture_t>(hdr);
                flush_latest(static_cast<state::ParamID>(ev.param_id));
                self->store.begin_gesture(static_cast<state::ParamID>(ev.param_id));
            } else if (hdr->type == CLAP_EVENT_PARAM_GESTURE_END) {
                const auto ev = load_event<clap_event_param_gesture_t>(hdr);
                // A gesture closes on the value the host last sent for it.
                flush_latest(static_cast<state::ParamID>(ev.param_id));
                self->store.end_gesture(static_cast<state::ParamID>(ev.param_id));
            }
        }
    }
    // The pending values go to the store as one batch; latest_param_writes
    // holds one slot per parameter, like latest_param_touched.
    self->latest_param_writes.clear();
    for (const auto index : self->latest_param_touched) {
        if (self->latest_param_pending[index] == 1)
            self->latest_param_writes.push_back(
                {params[index].id, self->latest_param_value[index]});
        self->latest_param_pending[index] = 0;
    }
    self->latest_param_touched.clear();
    self->store.set_values_rt(self->latest_param_writes);
    self->param_events.sort();
    self->modulation_events.sort();
}

static bool is_midi_ownership_event(const midi::MidiEvent& event) {
    if (event.is_note_on() || event.is_note_off())
        return true;
    if (!event.is_cc())
        return false;
    const auto cc = event.cc_number();
    return cc == 64 || cc == 66 || cc == 69 || cc == 120 || cc == 121 ||
           cc == 123;
}

static bool is_midi_mpe_state_event(const midi::MidiEvent& event) {
    if (event.is_pitch_bend())
        return true;
    if (event.size() != 0 && (event.data()[0] & 0xF0) == 0xD0)
        return true;
    return event.is_cc() && event.cc_number() == 74;
}

static bool is_ump_ownership_event(const midi::UmpPacket& packet) {
    const auto type = packet.message_type();
    if (type != midi::UmpMessageType::Midi1ChannelVoice &&
        type != midi::UmpMessageType::Midi2ChannelVoice)
        return false;
    const auto status = static_cast<uint8_t>((packet.words[0] >> 16) & 0xF0);
    if (status == 0x80 || status == 0x90)
        return true;
    if (status != 0xB0)
        return false;
    const auto cc = static_cast<uint8_t>((packet.words[0] >> 8) & 0x7F);
    return cc == 64 || cc == 66 || cc == 69 || cc == 120 || cc == 121 ||
           cc == 123;
}

static bool is_ump_expression_state_event(const midi::UmpPacket& packet) {
    const auto type = packet.message_type();
    if (type != midi::UmpMessageType::Midi1ChannelVoice &&
        type != midi::UmpMessageType::Midi2ChannelVoice)
        return false;
    const auto status = static_cast<uint8_t>((packet.words[0] >> 16) & 0xF0);
    if (status == 0xD0 || status == 0xE0)
        return true;
    if (status == 0x60 || status == 0x10 || status == 0xF0)
        return type == midi::UmpMessageType::Midi2ChannelVoice;
    if (status != 0xB0 && status != 0x00)
        return false;
    const auto controller = static_cast<uint8_t>(packet.words[0] & 0x7F);
    return status == 0xB0
               ? static_cast<uint8_t>((packet.words[0] >> 8) & 0x7F) == 74
               : type == midi::UmpMessageType::Midi2ChannelVoice && controller == 74;
}

static bool clap_phase_decode_midi_events(PulpClapPlugin* self, const clap_process_t* process,
                                          pulp::format::EventTimeAdmission& admission,
                                          bool& sidecar_event_seen, bool& state_event_dropped) {
    // Build MIDI from CLAP note events. Reuse per-instance scratch buffers so
    // capacity survives warmup and the steady-state process path stays RT-safe.
    auto& midi_in = self->midi_in;
    clear_midi_event_buffers(*self);
    auto* in_events = process->in_events;
    const uint32_t event_count = in_events ? in_events->size(in_events) : 0;
    // Track whether any native CLAP_EVENT_MIDI2 packet was delivered so we
    // can skip the MIDI 1.0 → UMP synthesis path when the host is speaking
    // UMP natively. The host still sends CLAP_EVENT_NOTE_* in parallel for
    // note events; those populate midi_in for the MPE tracker and plugins
    // that only consume MIDI 1.0.
    bool host_delivered_ump = false;
    sidecar_event_seen = false;
    state_event_dropped = false;
    // Clear the UMP sidecar up-front: we append to it directly when the
    // host sends CLAP_EVENT_MIDI2 during the event loop below.
    if (self->ump_enabled) {
        self->ump_buffer.clear();
    }
    // One-time debug log when a plugin that didn't opt into MPE drops a
    // note-expression event.
    bool note_expression_drop_logged = false;
    if (in_events) {
        for (uint32_t i = 0; i < event_count; ++i) {
            auto* hdr = in_events->get(in_events, i);
            // Same CLAP event-space gate as the param/gesture loop above.
            if (hdr->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
            // Every event this loop delivers carries a block offset. A time
            // outside the rendered frames is refused and counted, never
            // clamped; CLAP times are unsigned, so they are widened rather
            // than cast to int32.
            const bool timed_event =
                hdr->type == CLAP_EVENT_NOTE_ON || hdr->type == CLAP_EVENT_NOTE_OFF ||
                hdr->type == CLAP_EVENT_NOTE_CHOKE || hdr->type == CLAP_EVENT_MIDI ||
                hdr->type == CLAP_EVENT_MIDI_SYSEX ||
                (hdr->type == CLAP_EVENT_NOTE_EXPRESSION && self->mpe.enabled)
#if defined(CLAP_VERSION_GE) && CLAP_VERSION_GE(1, 1, 0)
                || (hdr->type == CLAP_EVENT_MIDI2 && self->ump_enabled)
#endif
                ;
            std::int32_t event_offset = 0;
            if (timed_event) {
                const auto admitted = admission.admit(static_cast<std::int64_t>(hdr->time));
                if (!admitted)
                    continue;
                event_offset = *admitted;
            }
            if (hdr->type == CLAP_EVENT_NOTE_ON) {
                sidecar_event_seen = true;
                const auto ev = load_event<clap_event_note_t>(hdr);
                auto me = midi::MidiEvent::note_on(
                    static_cast<uint8_t>(ev.channel), static_cast<uint8_t>(ev.key),
                    format::detail::normalized_to_midi7(ev.velocity, 1));
                me.sample_offset = event_offset;
                state_event_dropped |= !midi_in.add(me);
            } else if (hdr->type == CLAP_EVENT_NOTE_OFF) {
                sidecar_event_seen = true;
                const auto ev = load_event<clap_event_note_t>(hdr);
                auto me = midi::MidiEvent::note_off(
                    static_cast<uint8_t>(ev.channel), static_cast<uint8_t>(ev.key),
                    format::detail::normalized_to_midi7(ev.velocity));
                me.sample_offset = event_offset;
                state_event_dropped |= !midi_in.add(me);
            } else if (hdr->type == CLAP_EVENT_NOTE_CHOKE) {
                sidecar_event_seen = true;
                // NOTE_CHOKE has no MIDI 1.0 equivalent (the host is
                // telling the plugin "force-release this voice, no
                // matching note-off is coming"). The closest analogue is
                // a zero-velocity note-off on the same (channel, key).
                // See clap/events.h around CLAP_EVENT_NOTE_CHOKE — the
                // velocity field is spec-ignored.
                const auto ev = load_event<clap_event_note_t>(hdr);
                auto me = midi::MidiEvent::note_off(
                    static_cast<uint8_t>(ev.channel),
                    static_cast<uint8_t>(ev.key),
                    0);
                me.sample_offset = event_offset;
                state_event_dropped |= !midi_in.add(me);
            } else if (hdr->type == CLAP_EVENT_NOTE_EXPRESSION) {
                // CLAP per-note expression. Pulp already has an MPE
                // sidecar (`MpeBuffer`); map the expression to the
                // closest MIDI 1.0 message and let the MPE tracker turn
                // it into per-note state below. Only do this when the
                // plugin opted into MPE — otherwise there is no sensible
                // channel-wide interpretation (e.g. a per-note pressure
                // would collapse onto whichever voice happens to share
                // the channel). Plugins that consume UMP can access
                // per-note expressions natively via the UMP sidecar;
                // future work can extend that path.
                const auto ev = load_event<clap_event_note_expression_t>(hdr);
                if (!self->mpe.enabled) {
                    if (!note_expression_drop_logged) {
                        runtime::log_debug(
                            "CLAP: dropping CLAP_EVENT_NOTE_EXPRESSION; "
                            "plugin did not opt in to MPE");
                        note_expression_drop_logged = true;
                    }
                } else {
                    const auto channel = static_cast<uint8_t>(
                        ev.channel < 0 ? 0 : ev.channel & 0x0F);
                    // NOTE: ev.key selects the target note for per-note
                    // routing. The MIDI 1.0 synthesis path below emits
                    // channel-wide messages (channel AT, pitch bend,
                    // CCs); the MpeVoiceTracker narrows them back to the
                    // matching member-channel voice by convention. A
                    // future pass can route via the UMP sidecar for true
                    // per-note fidelity.
                    const auto t = event_offset;
                    midi::MidiEvent me{};
                    bool emitted = false;
                    switch (ev.expression_id) {
                        case CLAP_NOTE_EXPRESSION_PRESSURE: {
                            // 0..1 → channel aftertouch (7-bit).
                            me = mpe::channel_pressure(channel, ev.value);
                            me.sample_offset = t;
                            emitted = true;
                            break;
                        }
                        case CLAP_NOTE_EXPRESSION_TUNING: {
                            // CLAP tuning is already a signed semitone
                            // offset; the shared mapping normalizes it to
                            // the default MPE member-bend range so the
                            // MpeVoiceTracker expands it back correctly.
                            me = mpe::pitch_bend_from_semitones(channel, ev.value);
                            me.sample_offset = t;
                            emitted = true;
                            break;
                        }
                        case CLAP_NOTE_EXPRESSION_BRIGHTNESS: {
                            // Brightness / timbre → CC 74.
                            me = mpe::timbre_cc(channel, ev.value);
                            me.sample_offset = t;
                            emitted = true;
                            break;
                        }
                        case CLAP_NOTE_EXPRESSION_VOLUME: {
                            // Volume (log domain in CLAP spec) → CC 7.
                            const double v = std::clamp(ev.value, 0.0, 4.0);
                            const auto v7 = static_cast<uint8_t>(
                                (v / 4.0) * 127.0 + 0.5);
                            me = midi::MidiEvent::cc(channel, 7, v7);
                            me.sample_offset = t;
                            emitted = true;
                            break;
                        }
                        case CLAP_NOTE_EXPRESSION_PAN: {
                            // 0..1 → CC 10.
                            const double v = std::clamp(ev.value, 0.0, 1.0);
                            const auto v7 = static_cast<uint8_t>(v * 127.0 + 0.5);
                            me = midi::MidiEvent::cc(channel, 10, v7);
                            me.sample_offset = t;
                            emitted = true;
                            break;
                        }
                        case CLAP_NOTE_EXPRESSION_VIBRATO:
                        case CLAP_NOTE_EXPRESSION_EXPRESSION:
                        default:
                            // Vibrato / expression and any future/unknown
                            // IDs have no universally sensible MIDI 1.0
                            // mapping; UMP-aware plugins should consume
                            // these via the native UMP sidecar.
                            break;
                    }
                    if (emitted) {
                        const bool expression_state =
                            is_midi_mpe_state_event(me);
                        sidecar_event_seen |= expression_state;
                        if (!midi_in.add(me) && expression_state)
                            state_event_dropped = true;
                    }
                }
            } else if (hdr->type == CLAP_EVENT_MIDI) {
                // Raw MIDI 1.0 event — the host's fallback channel for
                // CC, pitch bend, channel aftertouch, poly aftertouch,
                // and program change. `port_index` is informational for
                // multi-port plugins; single-port plugins accept all.
                const auto ev = load_event<clap_event_midi_t>(hdr);
                midi::MidiEvent me{choc::midi::ShortMessage(ev.data[0], ev.data[1], ev.data[2]),
                                   event_offset, 0.0};
                const bool ownership_event = is_midi_ownership_event(me);
                const bool state_event = ownership_event ||
                    ((self->mpe.enabled || self->ump_enabled) &&
                     is_midi_mpe_state_event(me));
                sidecar_event_seen |= state_event;
                if (!midi_in.add(me) && state_event)
                    state_event_dropped = true;
            } else if (hdr->type == CLAP_EVENT_MIDI_SYSEX) {
                // CLAP gives us a host-owned payload pointer. midi_in owns a
                // preallocated payload pool so the copy below does not allocate
                // on the process path.
                const auto ev = load_event<clap_event_midi_sysex_t>(hdr);
                if (ev.buffer && ev.size > 0) {
                    midi_in.add_sysex_copy(ev.buffer, ev.size, event_offset, 0.0);
                }
#if defined(CLAP_VERSION_GE) && CLAP_VERSION_GE(1, 1, 0)
            } else if (hdr->type == CLAP_EVENT_MIDI2) {
                // Native MIDI 2.0 UMP packet — append directly to the
                // UMP sidecar when the plugin opted in. We flag
                // host_delivered_ump so the MIDI 1.0 → UMP synthesis
                // path below does not double-append the same voice
                // events. CLAP_EVENT_MIDI2 is an enum value (not a
                // #define), so we gate on CLAP_VERSION_GE(1,1,0), which
                // is the release that introduced it.
                if (self->ump_enabled) {
                    const auto ev = load_event<clap_event_midi2_t>(hdr);
                    midi::UmpPacket p{};
                    p.words[0] = ev.data[0];
                    p.words[1] = ev.data[1];
                    p.words[2] = ev.data[2];
                    p.words[3] = ev.data[3];
                    p.word_count = midi::UmpPacket::size_for_type(p.message_type());
                    const bool ownership_event = is_ump_ownership_event(p);
                    sidecar_event_seen |= ownership_event ||
                                            is_ump_expression_state_event(p);
                    const bool state_event = ownership_event ||
                        is_ump_expression_state_event(p);
                    if (!self->ump_buffer.add(p, event_offset) && state_event)
                        state_event_dropped = true;
                    host_delivered_ump = true;
                }
#endif
            }
        }
    }
    return host_delivered_ump;
}

static pulp::format::ProcessContext clap_phase_build_context(
    PulpClapPlugin* self, const clap_process_t* process, uint32_t num_samples) {
    // Process context
    pulp::format::ProcessContext ctx;
    ctx.sample_rate = self->sample_rate;
    ctx.num_samples = static_cast<int>(num_samples);
    const bool offline = self->render_offline.load(std::memory_order_acquire);
    ctx.process_mode = offline ? pulp::format::ProcessMode::Offline
                               : pulp::format::ProcessMode::Realtime;
    ctx.render_speed_hint = offline
        ? pulp::format::RenderSpeedHint::FasterThanRealtime
        : pulp::format::RenderSpeedHint::Realtime;
    ctx.reset_requested = self->reset_requested;
    const auto transport =
        decode_clap_transport(process->transport, ctx.sample_rate);

    // Apply the neutral transport and diff against the previous block. Stateful;
    // updates `self->playhead_prev` in place.
    boundary::apply_host_transport(ctx, transport, self->playhead_prev);

    // Neutral timing facts. The transport sample is the one decoded above from
    // `song_pos_seconds`; the steady clock is `steady_time` as the host sent it
    // (CLAP uses -1 for "none"). Pure: the pending flags are consumed only once
    // the Processor has observed the block.
    const bool has_steady = process->steady_time >= 0;
    std::optional<std::int64_t> transport_sample;
    if (transport.validity.has(pulp::format::TransportField::SamplePosition))
        transport_sample = transport.position_samples;
    ctx.timing = pulp::format::clap_process_timing(
        process->steady_time, transport_sample, transport.is_playing,
        self->timing_discontinuity_pending || (self->timing_block_skipped && !has_steady));
    return ctx;
}

static void clap_phase_snapshot_params(
    PulpClapPlugin* self, std::span<const state::ParamInfo> all_params) {
    // Snapshot parameter values to detect plugin-side changes.
    // INVARIANT: every scratch vector sized to all_params().size() here runs on
    // the audio thread, so each must be reserve()d to that size in
    // clap_activate() or the first block grow-and-allocates. Adding a new
    // per-param scratch below requires a matching reserve there; the
    // `ClapSlot::process is allocation-free` rt-safety test guards this.
    self->pre_process_generation = self->store.state_generation();
    boundary::refresh_param_snapshot(self->store, all_params, self->param_snapshot,
                                     self->snapshot_state, self->pre_process_generation);
    self->processor_param_values.assign(self->param_snapshot.begin(), self->param_snapshot.end());
    self->output_param_has_event.assign(all_params.size(), 0);
}

static bool clap_phase_prepare_sidecars(PulpClapPlugin* self,
                                        bool host_delivered_ump) {
    auto& midi_in = self->midi_in;
    // Bank Select + Program Change: only latches a request here; the preset is
    // loaded on the main thread from clap_on_main_thread().
#if PULP_CLAP_PRESET_LIBRARY
    if (self->preset_library)
        self->program_router.process(midi_in);
#endif
    // MPE sidecar: run inbound MIDI through the voice tracker and attach
    // the resulting expression buffer to the processor for the duration
    // of this process() call. Events stay sample-ordered because midi_in
    // is already in host delivery order.
    const bool mpe_complete = self->mpe.run(*self->processor, midi_in);

    // UMP sidecar. The host can deliver three event streams in the same
    // block:
    //   * CLAP_EVENT_NOTE_ON / _OFF — collected into midi_in.
    //   * CLAP_EVENT_MIDI (raw MIDI 1.0 channel-voice + CC/PB/AT) —
    //     also collected into midi_in.
    //   * CLAP_EVENT_MIDI2 — appended directly to self->ump_buffer
    //     during the event loop above (sets host_delivered_ump=true).
    //
    // CLAP does not require hosts to consolidate notes-vs-CCs into a
    // single transport. A real host may emit notes via CLAP_EVENT_NOTE_*
    // and CCs via CLAP_EVENT_MIDI2, expecting both halves to reach a
    // supports_ump processor. The earlier "skip midi1_to_ump when any
    // MIDI2 was delivered" branch silently dropped the note half of
    // those mixed streams from the UMP buffer.
    //
    // Convert midi_in → UMP unconditionally so a supports_ump processor
    // sees the union. The CLAP spec guarantees the host won't redundantly
    // encode the same logical event in two transports, so duplicates
    // don't arise from a spec-conformant host. host_delivered_ump is
    // retained as a hint for future MIDI2-aware filtering (e.g. only
    // synthesize event types not present in the native stream) but no
    // longer gates the synthesis itself.
    bool state_event_dropped = false;
    if (self->ump_enabled) {
        for (const auto& event : midi_in) {
            if (!self->ump_buffer.add(
                    {midi::midi1_event_to_ump2(event), event.sample_offset}) &&
                (is_midi_ownership_event(event) ||
                 is_midi_mpe_state_event(event)))
                state_event_dropped = true;
        }
        (void)host_delivered_ump;
        self->processor->set_ump_input(&self->ump_buffer);
    } else {
        self->processor->set_ump_input(nullptr);
    }
    self->processor->set_param_events(&self->param_events);
    self->processor->set_modulation_events(&self->modulation_events);
    self->output_param_events.clear();
    self->processor->set_output_param_events(&self->output_param_events);
    return state_event_dropped || !mpe_complete;
}

static void clap_phase_bypass_passthrough(
    PulpClapPlugin* self, const clap_process_t* process,
    int in_channels, int out_channels, bool main_output_f64,
    uint32_t original_num_samples) {
        // Bypass is pure host-buffer passthrough (no processor scratch), so it
        // safely handles the full original block rather than the clamped count.
        // The dry-delay line is sized independently of the block size (to the
        // reported latency in clap_activate()), so it too processes the full
        // original_num_samples — bypass stays a true 1:1 host passthrough with
        // no clamp tail to zero.
        const bool delayed = self->bypass.is_latency_compensated() &&
            out_channels <= static_cast<int>(self->bypass.channel_capacity());
        for (int ch = 0; ch < out_channels; ++ch) {
            const bool has_input_channel =
                process->audio_inputs_count > 0 &&
                ch < in_channels &&
                ch < static_cast<int>(process->audio_inputs[0].channel_count);
            const double* in64 =
                has_input_channel && process->audio_inputs[0].data64
                    ? process->audio_inputs[0].data64[ch]
                    : nullptr;
            const float* in32 =
                has_input_channel && process->audio_inputs[0].data32
                    ? process->audio_inputs[0].data32[ch]
                    : nullptr;

            if (main_output_f64) {
                auto* out64 = process->audio_outputs_count > 0 &&
                                      process->audio_outputs[0].data64
                                  ? process->audio_outputs[0].data64[ch]
                                  : nullptr;
                if (out64 == nullptr) continue;
                if (in64 != nullptr) {
                    if (delayed) {
                        for (uint32_t n = 0; n < original_num_samples; ++n) {
                            out64[n] = static_cast<double>(self->bypass.process_sample(
                                static_cast<float>(in64[n]),
                                static_cast<std::size_t>(ch)));
                        }
                    } else {
                        std::memcpy(out64, in64,
                                    sizeof(double) * original_num_samples);
                    }
                } else if (in32 != nullptr) {
                    if (delayed) {
                        for (uint32_t n = 0; n < original_num_samples; ++n) {
                            out64[n] = static_cast<double>(self->bypass.process_sample(
                                in32[n], static_cast<std::size_t>(ch)));
                        }
                    } else {
                        copy_f32_to_f64(in32, out64, original_num_samples);
                    }
                } else {
                    zero_f64(out64, original_num_samples);
                }
                continue;
            }

            auto* out32 = process->audio_outputs_count > 0 &&
                                  process->audio_outputs[0].data32
                              ? process->audio_outputs[0].data32[ch]
                              : nullptr;
            if (out32 == nullptr) continue;
            if (in32 != nullptr || in64 != nullptr) {
                if (delayed) {
                    // The plugin path is host-compensated by its reported
                    // latency, so the bypassed dry signal must be delayed by
                    // the same amount to stay sample-aligned with the host's
                    // plugin-delay-compensation. The delay line is fed only
                    // while bypassed: a one-time transient in the first
                    // latency samples after engaging bypass is accepted
                    // (bypass toggling is a user action, not sample-critical)
                    // in exchange for a zero-cost non-bypassed path. Steady
                    // state emits input[n - latency].
                    for (uint32_t n = 0; n < original_num_samples; ++n) {
                        const float sample = in32 ? in32[n] : static_cast<float>(in64[n]);
                        out32[n] = self->bypass.process_sample(
                            sample, static_cast<std::size_t>(ch));
                    }
                } else if (in32 != nullptr) {
                    std::memcpy(out32, in32,
                                sizeof(float) * original_num_samples);
                } else {
                    copy_f64_to_f32(in64, out32, original_num_samples);
                }
            } else {
                std::memset(out32, 0, sizeof(float) * original_num_samples);
            }
        }
        self->processor->set_sidechain(nullptr);
}

static void clap_phase_run_processor(
    PulpClapPlugin* self, const clap_process_t* process,
    ProcessBuffers& process_buffers, ProcessBuffers64& process_buffers64,
    const pulp::format::ProcessContext& ctx, bool native_f64,
    int out_channels, bool main_output_f64, uint32_t routed_output_buses,
    const std::array<bool, kMaxOutputBuses - 1>& aux_output_f64,
    const std::array<ProcessBusBufferView<float>, kMaxOutputBuses>& output_buses,
    uint32_t num_samples) {
    auto& midi_in = self->midi_in;
    auto& midi_out = self->midi_out;
        pulp::runtime::ScopedNoAlloc no_alloc_guard;
        if (self->panic_state)
            service_panic(*self->processor, *self->panic_state, midi_out);
        if (native_f64) {
            self->processor->process_f64(process_buffers64, midi_in, midi_out, ctx);
        } else {
            self->processor->process(process_buffers, midi_in, midi_out, ctx);
        }
        // Tracking must use the same sample-ordered stream that is emitted
        // below. A processor may append events in a different order.
        midi_out.sort();
        if (self->panic_state)
            self->panic_state->observe_midi_out(midi_out);
        if (!native_f64 && main_output_f64 && process->audio_outputs_count > 0 &&
            process->audio_outputs[0].data64) {
            auto& bus = process->audio_outputs[0];
            for (int ch = 0; ch < out_channels; ++ch) {
                copy_f32_to_f64(self->output_ptrs[ch], bus.data64[ch], num_samples);
            }
        }
        for (uint32_t b = 1; b < routed_output_buses; ++b) {
            if (native_f64 || !aux_output_f64[b - 1]) continue;
            auto& bus = process->audio_outputs[b];
            if (!bus.data64) continue;
            // Bounded by the routed view, not the host channel count: only
            // these channels have scratch wired (and zeroed) this block. Host
            // channels outside the view — including a whole bus demoted by a
            // null mid-bus channel pointer — keep the direct data64 pre-zero
            // from block start, and a demoted bus's stale scratch pointers are
            // never dereferenced.
            const auto aux_channels =
                static_cast<int>(output_buses[b].buffer.num_channels());
            for (int ch = 0; ch < aux_channels; ++ch) {
                copy_f32_to_f64(self->aux_output_ptrs[b - 1][ch],
                                bus.data64[ch],
                                num_samples);
            }
        }
}

static void clap_phase_clear_constant_mask(const clap_process_t* process) {
    // constant_mask is the plugin's promise about the block it just wrote: a set
    // bit says "every frame of this channel holds the value in sample 0". CLAP
    // permits in-place buffers, so an output buffer can arrive carrying the mask
    // an upstream plugin (or the host) set on the input it aliases. Nothing above
    // writes the mask, so leaving it alone would let a stale bit make a host read
    // one sample of a channel that in fact varies — silent, and worst on CV-rate
    // outputs, where the whole signal is the variation. Clearing it is always
    // sound: 0 means "no channel is known constant", which is the truth for every
    // block a Processor writes, and it costs one store per bus. Every output bus
    // is fully written above — bus 0 by the Processor (or the bypass copy), the
    // rest pre-zeroed — so no bus is exempt.
    for (uint32_t b = 0; b < process->audio_outputs_count; ++b) {
        process->audio_outputs[b].constant_mask = 0;
    }
}

static constexpr std::array<uint8_t, 6> kOutboundReleaseControllers{
    64, 66, 69, 120, 121, 123};

static int outbound_release_controller_index(const midi::MidiEvent& event) {
    if (!event.is_cc())
        return -1;
    const auto controller = event.cc_number();
    if ((controller == 64 || controller == 66 || controller == 69) &&
        event.cc_value() >= 64)
        return -1;
    for (std::size_t i = 0; i < kOutboundReleaseControllers.size(); ++i)
        if (controller == kOutboundReleaseControllers[i])
            return static_cast<int>(i);
    return -1;
}

static bool is_outbound_release(const midi::MidiEvent& event) {
    return event.is_note_off() || (event.is_note_on() && event.velocity() == 0) ||
           outbound_release_controller_index(event) >= 0;
}

static void clear_outbound_channel_debt(PulpClapPlugin* self, uint8_t channel) {
    const std::size_t note_base = static_cast<std::size_t>(channel) * 128;
    std::fill_n(self->outbound_note_release_debt.begin() + note_base, 128, uint8_t{0});
    const std::size_t control_base =
        static_cast<std::size_t>(channel) * kOutboundReleaseControllers.size();
    std::fill_n(self->outbound_control_release_debt.begin() + control_base,
                kOutboundReleaseControllers.size(), uint8_t{0});
}

static void record_outbound_release_debt(PulpClapPlugin* self,
                                         const midi::MidiEvent& event) {
    if (!is_outbound_release(event))
        return;
    const auto channel = event.channel();
    if (self->outbound_panic_debt[channel])
        return;
    uint8_t* counter = nullptr;
    if (event.is_note_off() || (event.is_note_on() && event.velocity() == 0)) {
        counter = &self->outbound_note_release_debt[
            static_cast<std::size_t>(channel) * 128 + event.note()];
    } else {
        const auto index = outbound_release_controller_index(event);
        counter = &self->outbound_control_release_debt[
            static_cast<std::size_t>(channel) * kOutboundReleaseControllers.size() +
            static_cast<std::size_t>(index)];
    }
    self->outbound_release_debt_pending = true;
    if (*counter != std::numeric_limits<uint8_t>::max()) {
        ++*counter;
        return;
    }
    clear_outbound_channel_debt(self, channel);
    self->outbound_panic_debt[channel] = true;
}

static bool push_outbound_short(const clap_output_events_t* out_events,
                                const midi::MidiEvent& event, uint32_t time) {
    clap_event_midi_t output{};
    output.header.size = sizeof(output);
    output.header.type = CLAP_EVENT_MIDI;
    output.header.time = time;
    output.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    output.header.flags = 0;
    output.port_index = 0;
    output.data[0] = event.data()[0];
    output.data[1] = event.size() > 1 ? event.data()[1] : uint8_t{0};
    output.data[2] = event.size() > 2 ? event.data()[2] : uint8_t{0};
    return out_events->try_push(out_events, &output.header);
}

struct OutboundReleaseDrainResult {
    bool host_accepting = true;
    bool debt_remaining = false;
};

static OutboundReleaseDrainResult drain_outbound_release_debt(
    PulpClapPlugin* self, const clap_output_events_t* out_events) {
    // A hostile or recovering host can leave every fixed counter saturated.
    // Bound callback work even in that state. The persistent cursor gives
    // every debt slot a turn; debt remaining after the budget is exhausted
    // suppresses fresh MIDI attacks until a later block completes the drain.
    if (!self->outbound_release_debt_pending)
        return {.host_accepting = true, .debt_remaining = false};
    constexpr std::size_t kMaxReleaseRetriesPerBlock = 64;
    constexpr std::size_t kSlotsPerChannel =
        1 + 128 + kOutboundReleaseControllers.size();
    constexpr std::size_t kReleaseDebtSlotCount = 16 * kSlotsPerChannel;
    std::size_t emitted = 0;
    std::size_t visited = 0;
    while (visited < kReleaseDebtSlotCount &&
           emitted < kMaxReleaseRetriesPerBlock) {
        const std::size_t slot = self->outbound_release_drain_cursor;
        self->outbound_release_drain_cursor =
            (self->outbound_release_drain_cursor + 1) % kReleaseDebtSlotCount;
        ++visited;
        const auto channel = static_cast<uint8_t>(slot / kSlotsPerChannel);
        const std::size_t local = slot % kSlotsPerChannel;
        midi::MidiEvent release;
        uint8_t* count = nullptr;
        bool* panic = nullptr;
        if (local == 0) {
            panic = &self->outbound_panic_debt[channel];
            if (!*panic)
                continue;
            release = midi::MidiEvent::cc(channel, 120, 0);
        } else if (local <= 128) {
            count = &self->outbound_note_release_debt[
                static_cast<std::size_t>(channel) * 128 + local - 1];
            if (*count == 0)
                continue;
            release = midi::MidiEvent::note_off(
                channel, static_cast<uint8_t>(local - 1));
        } else {
            const std::size_t control = local - 129;
            count = &self->outbound_control_release_debt[
                static_cast<std::size_t>(channel) *
                    kOutboundReleaseControllers.size() + control];
            if (*count == 0)
                continue;
            release = midi::MidiEvent::cc(
                channel, kOutboundReleaseControllers[control], 0);
        }
        if (!push_outbound_short(out_events, release, 0)) {
            self->outbound_release_drain_cursor = slot;
            return {.host_accepting = false, .debt_remaining = true};
        }
        ++emitted;
        if (panic) {
            *panic = false;
            clear_outbound_channel_debt(self, channel);
        } else {
            --*count;
        }
    }

    const bool debt_remaining =
        std::any_of(self->outbound_panic_debt.begin(),
                    self->outbound_panic_debt.end(),
                    [](bool pending) { return pending; }) ||
        std::any_of(self->outbound_note_release_debt.begin(),
                    self->outbound_note_release_debt.end(),
                    [](uint8_t count) { return count != 0; }) ||
        std::any_of(self->outbound_control_release_debt.begin(),
                    self->outbound_control_release_debt.end(),
                    [](uint8_t count) { return count != 0; });
    self->outbound_release_debt_pending = debt_remaining;
    return {.host_accepting = true, .debt_remaining = debt_remaining};
}

static void clap_phase_emit_output(
    PulpClapPlugin* self, const clap_process_t* process,
    std::span<const state::ParamInfo> all_params) {
    auto& midi_out = self->midi_out;
    // Emit output parameter events for any values the plugin changed,
    // so the host can record automation
    auto* out_events = process->out_events;
    if (!out_events || !out_events->try_push) {
        // There is no host sink this block. Attacks and ordinary output may be
        // dropped, but ownership releases must survive until a valid sink is
        // available so a previous accepted attack cannot become a stuck note.
        midi_out.sort();
        for (const auto& event : midi_out)
            record_outbound_release_debt(self, event);
        return;
    }
    {
        const auto release_drain =
            drain_outbound_release_debt(self, out_events);
        bool host_accepting = release_drain.host_accepting;
        bool midi_output_allowed = !release_drain.debt_remaining;
        // Sort the sample-accurate explicit output events (offset ascending) and
        // mark the skip-set so the offset-0 snapshot fallback below does not
        // double-report a param that already emitted explicit events. Both the
        // queue and the skip-set were sized at block start — no allocation here.
        self->output_param_events.sort();
        const int32_t out_frames = static_cast<int32_t>(process->frames_count);
        const int32_t out_last_frame = out_frames > 0 ? out_frames - 1 : 0;
        for (auto it = self->output_param_events.begin();
             it != self->output_param_events.end(); ++it) {
            const std::size_t idx =
                boundary::find_param_index(all_params, it->param_id);
            if (idx != boundary::kParamIndexNotFound) {
                self->output_param_has_event[idx] = 1;
            }
        }
        // UI events are all at offset 0 and already ordered by the editor's
        // synchronous StateStore calls. Emit them before the snapshot fallback
        // and sample-offset merge; queued VALUE events mark the skip-set so the
        // same change is not reported twice when it raced this process block.
        if (host_accepting)
            host_accepting = drain_outbound_param_events(self, out_events);
        // (1) Snapshot-diff fallback, at time 0, for params WITHOUT explicit
        // events. These are all at offset 0 (the earliest time), so emitting
        // them before the offset-ordered merge below preserves CLAP's global
        // ascending-time contract. Skipped entirely while no store write landed
        // across process(): every value still equals its snapshot.
        const bool store_moved = self->store.state_generation() != self->pre_process_generation;
        if (store_moved) {
            self->snapshot_state.valid = false;
            boundary::count_param_compares(all_params.size());
        }
        for (std::size_t i = 0; store_moved && i < all_params.size(); ++i) {
            if (self->output_param_has_event[i]) continue;
            // The fallback reports processor writes and adapter-owned resets.
            // UI writes use the queue above if they pass echo suppression.
            const float current = self->processor_param_values[i];
            if (boundary::changed_since_snapshot(current,
                                                 self->param_snapshot[i])) {
                clap_event_param_value_t ev{};
                ev.header.size = sizeof(ev);
                ev.header.type = CLAP_EVENT_PARAM_VALUE;
                ev.header.time = 0;
                ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
                ev.header.flags = 0;
                ev.param_id = all_params[i].id;
                ev.cookie = nullptr;
                ev.note_id = -1;
                ev.port_index = -1;
                ev.channel = -1;
                ev.key = -1;
                ev.value = static_cast<double>(current);
                if (host_accepting && !out_events->try_push(out_events, &ev.header))
                    host_accepting = false;
            }
        }

        // Bridge processor-emitted MIDI (midi_out) back to the host.
        // Before this code, plugins that produced CC, pitch bend, channel
        // aftertouch, program change, etc. had those events silently
        // dropped by the CLAP adapter.
        //
        // CLAP's out_events contract requires events to be pushed in
        // ascending sample-offset order across ALL event types in the
        // block. The earlier two-pass shape (all shorts, then all sysex)
        // sorted shorts internally but emitted the entire sysex tail
        // afterward, which violated the contract whenever a sysex
        // scheduled at offset N preceded a short scheduled at offset N+1. Hosts
        // that strictly enforce the ordering reject out-of-order events;
        // lenient hosts get wrong timing.
        //
        // Merge the two streams in (sample_offset, kind) order and
        // push as we go. midi_out's short and sysex vectors are each
        // already sorted (sort() runs below for shorts; sysex entries
        // are appended in source-sample order by the processor); we
        // walk them with a three-cursor merge that ALSO interleaves the
        // sample-accurate output parameter events (self->output_param_events,
        // already sorted above), so params, shorts, and sysex all emit in one
        // globally ascending sample-offset stream.
        midi_out.sort();
        const auto& shorts = midi_out;
        const auto& sysexes = midi_out.sysex();
        std::size_t pi = 0;        // output-param cursor
        std::size_t si = 0;        // short cursor
        std::size_t xi = 0;        // sysex cursor
        const std::size_t p_end = self->output_param_events.size();
        const std::size_t s_end = shorts.size();
        const std::size_t x_end = sysexes.size();
        // Shared cross-format outbound-offset contract: offset N in -> N out;
        // a negative offset clamps to the block start (see
        // detail/midi_out_offset.hpp + test_midi_out_offset_parity.cpp). Kept as
        // int32 here so the ascending-offset merge comparisons below stay signed.
        auto sample_at = [](int32_t off) -> int32_t {
            return static_cast<int32_t>(detail::clap_output_offset(off));
        };
        auto param_at = [&](std::size_t i) -> int32_t {
            int32_t off = self->output_param_events.begin()[i].sample_offset;
            if (off < 0) return 0;
            if (off > out_last_frame) return out_last_frame;  // clamp into block
            return off;
        };

        auto emit_param = [&](const state::ParameterEvent& pe, int32_t off) {
            if (!host_accepting)
                return;
            clap_event_param_value_t ev{};
            ev.header.size = sizeof(ev);
            ev.header.type = CLAP_EVENT_PARAM_VALUE;
            ev.header.time = static_cast<uint32_t>(off);
            ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            ev.header.flags = 0;
            ev.param_id = pe.param_id;
            ev.cookie = nullptr;
            ev.note_id = -1;
            ev.port_index = -1;
            ev.channel = -1;
            ev.key = -1;
            ev.value = static_cast<double>(pe.value);  // CLAP param values are plain domain
            if (!out_events->try_push(out_events, &ev.header))
                host_accepting = false;
        };

        auto emit_short = [&](const midi::MidiEvent& me) {
            if (!host_accepting || !midi_output_allowed) {
                record_outbound_release_debt(self, me);
                return;
            }
            if (!push_outbound_short(
                    out_events, me,
                    static_cast<uint32_t>(sample_at(me.sample_offset)))) {
                record_outbound_release_debt(self, me);
                host_accepting = false;
                midi_output_allowed = false;
            }
        };

        auto emit_sysex = [&](const auto& se) {
            if (se.data.empty() || !host_accepting) return;
            clap_event_midi_sysex_t ev{};
            ev.header.size = sizeof(ev);
            ev.header.type = CLAP_EVENT_MIDI_SYSEX;
            ev.header.time = static_cast<uint32_t>(sample_at(se.sample_offset));
            ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            ev.header.flags = 0;
            ev.port_index = 0;
            ev.buffer = se.data.data();
            ev.size = static_cast<uint32_t>(se.data.size());
            if (!out_events->try_push(out_events, &ev.header))
                host_accepting = false;
        };

        while (pi < p_end || si < s_end || xi < x_end) {
            // Peek the next offset of each stream (INT32_MAX = exhausted), then
            // emit the earliest. Params win ties (params <= shorts <= sysex),
            // which is a valid non-decreasing order for equal offsets.
            const int32_t po = pi < p_end ? param_at(pi) : INT32_MAX;
            const int32_t so =
                si < s_end ? sample_at(shorts.begin()[si].sample_offset) : INT32_MAX;
            const int32_t xo =
                xi < x_end ? sample_at(sysexes[xi].sample_offset) : INT32_MAX;
            if (pi < p_end && po <= so && po <= xo) {
                emit_param(self->output_param_events.begin()[pi], po);
                ++pi;
            } else if (si < s_end && so <= xo) {
                emit_short(shorts.begin()[si]);
                ++si;
            } else {
                emit_sysex(sysexes[xi]);
                ++xi;
            }
        }
    }
}

static void clap_phase_request_callback(PulpClapPlugin* self) {
    // If the processor flagged a latency / tail change during this block, ask
    // the host to schedule a main-thread callback. The actual
    // `clap_host_latency->changed()` / `clap_host_tail->changed()` push runs
    // from clap_on_main_thread() so we never call host APIs from process().
    // Peek (don't consume) so the on_main_thread handler still sees the same
    // edge.
    // Same mechanism carries a processor's request for a NON-REALTIME tick.
    // CLAP hands parameter changes to the plugin as events inside process(), so
    // a processor with no worker thread of its own (every wasm build: a WebCLAP
    // module has no `std::thread`) can only get off the audio thread by asking
    // the host for a main-thread callback. `non_realtime_tick_pending()` is
    // RT-safe by contract and defaults to false, so plugins that don't need it
    // pay one non-virtual-dispatch-free false per block.
    if (self->host && self->host->request_callback && self->processor &&
        (self->request_display_callback() || self->processor->latency_change_pending() ||
         self->processor->tail_change_pending() || self->processor->note_names_change_pending() ||
         self->processor->non_realtime_tick_pending() || self->processor->state_dirty_pending() ||
         self->program_router.has_pending())) {
        self->host->request_callback(self->host);
    }
}

clap_process_status clap_process(const clap_plugin_t* plugin, const clap_process_t* process) {
    auto* self = get_self(plugin);
    ScopedClapProcess process_scope;
    if (!self->processor || !process) return CLAP_PROCESS_ERROR;

    auto num_samples = process->frames_count;
    if (num_samples == 0) return CLAP_PROCESS_CONTINUE;

    // Flush denormals to zero for the whole audio-callback body so quiet tails
    // in recursive filter/reverb/feedback state can't stall the host's audio
    // thread, then restore its prior FP mode on scope exit. See
    // docs/guides/dsp-threading.md "Numeric mode".
    pulp::signal::ScopedFlushDenormals flush_denormals;

    // Max-block contract guard (defensive; well-behaved hosts never exceed the
    // advertised max). The Processor and all its scratch buffers were sized in
    // clap_activate() to self->max_buffer_size. A render larger than that would
    // overrun them and corrupt DSP state. Per the shared max-block contract
    // (max_block_contract.hpp) — matching VST3/AU-v3/AAX — clamp the processed
    // region to the prepared max and zero the un-processable tail
    // [max, original) on every main output channel below so it reads back as
    // clean silence rather than garbage.
    const auto original_num_samples = num_samples;
    num_samples = static_cast<uint32_t>(clamp_block_to_prepared_max(
        static_cast<int>(num_samples), self->max_buffer_size));

    // A host that supplies fewer input ports than declared gets the missing
    // ones as silence of the declared width, so the Processor still runs. A
    // count above the declared one, a null array, or a bad channel count in a
    // supplied port is still malformed and is rejected below.
    if (process->audio_inputs_count < self->declared_input_bus_count &&
        self->declared_input_bus_count <= self->padded_inputs.size() &&
        (process->audio_inputs_count == 0 || process->audio_inputs) &&
        self->silent_input.size() >= num_samples) {
        bool paddable = true;
        for (uint32_t b = process->audio_inputs_count; b < self->declared_input_bus_count; ++b) {
            const int width = self->declared_input_channels[b];
            if (width < 0 || width > kMaxChannels) {
                paddable = false;
                break;
            }
        }
        if (paddable) {
            for (uint32_t b = 0; b < process->audio_inputs_count; ++b)
                self->padded_inputs[b] = process->audio_inputs[b];
            for (uint32_t b = process->audio_inputs_count; b < self->declared_input_bus_count;
                 ++b) {
                clap_audio_buffer_t silent{};
                silent.channel_count = static_cast<uint32_t>(self->declared_input_channels[b]);
                silent.data32 = silent.channel_count > 0 ? self->silent_input_ptrs.data() : nullptr;
                silent.constant_mask = ~uint64_t{0};
                self->padded_inputs[b] = silent;
            }
            self->padded_process = *process;
            self->padded_process.audio_inputs = self->padded_inputs.data();
            self->padded_process.audio_inputs_count = self->declared_input_bus_count;
            process = &self->padded_process;
            if (!self->warming_render_path &&
                !self->missing_inputs_seen.exchange(true, std::memory_order_relaxed)) {
                self->missing_inputs_log_pending.store(true, std::memory_order_release);
                if (self->host && self->host->request_callback)
                    self->host->request_callback(self->host);
            }
        }
    }

    // Reject a host block that differs from the topology selected during
    // activation before publishing any host storage to the Processor.
    if (!clap_phase_validate_layout(self, process, original_num_samples)) {
        if (!self->warming_render_path)
            self->timing_block_skipped = true;
        return CLAP_PROCESS_CONTINUE;
    }

    clap_phase_decode_param_events(self, process);

    // Build audio buffer views (no allocation — uses pre-allocated arrays).
    // Bus 0 routes to the main input/output; bus 1 (when present) routes to
    // Processor::set_sidechain(). Additional input buses beyond index 1 are
    // currently ignored — the Processor API exposes a single sidechain slot.
    int in_channels = 0, out_channels = 0;
    int sc_channels = 0;
    bool main_input_f64 = false;
    bool main_output_f64 = false;
    bool sidechain_f64 = false;
    std::array<bool, kMaxOutputBuses - 1> aux_output_f64{};

    if (process->audio_inputs_count > 0) {
        auto& bus = process->audio_inputs[0];
        main_input_f64 = bus.data64 != nullptr;
        in_channels = (std::min)(static_cast<int>(bus.channel_count), kMaxChannels);
        for (int ch = 0; ch < in_channels; ++ch) {
            if (main_input_f64) {
                // Wire the f32 view at the scratch buffer now; the actual
                // f64→f32 demotion is deferred until after the native-f64
                // decision below so the native dispatch path never pays for a
                // conversion it immediately discards.
                const double* src = bus.data64[ch];
                self->input64_ptrs[ch] = src;
                auto* dst = self->f64_input_scratch[static_cast<std::size_t>(ch)].data();
                self->input_ptrs[ch] = src ? dst : nullptr;
            } else {
                self->input64_ptrs[ch] = nullptr;
                self->input_ptrs[ch] = bus.data32 ? bus.data32[ch] : nullptr;
            }
        }
    }
    if (process->audio_inputs_count > 1) {
        auto& sc_bus = process->audio_inputs[1];
        // Guard against a host that reports a sidechain bus but hands us a null
        // data pointer (bus deactivated). Mirrors the defensive guard the VST3
        // adapter already has.
        sidechain_f64 = sc_bus.data64 != nullptr;
        if ((sidechain_f64 && sc_bus.data64) || (!sidechain_f64 && sc_bus.data32)) {
            sc_channels = (std::min)(static_cast<int>(sc_bus.channel_count), kMaxChannels);
            for (int ch = 0; ch < sc_channels; ++ch) {
                if (sidechain_f64) {
                    // Demotion deferred (see the main-input loop above).
                    const double* src = sc_bus.data64[ch];
                    self->sidechain64_ptrs[ch] = src;
                    auto* dst = self->f64_sidechain_scratch[static_cast<std::size_t>(ch)].data();
                    self->sidechain_ptrs[ch] = src ? dst : nullptr;
                } else {
                    self->sidechain64_ptrs[ch] = nullptr;
                    self->sidechain_ptrs[ch] = sc_bus.data32[ch];
                }
                if (!self->sidechain_ptrs[ch]) {
                    // Any null per-channel pointer demotes the whole bus
                    // to "not supplied" so Processor::set_sidechain sees
                    // nullptr rather than a half-valid BufferView.
                    sc_channels = 0;
                    break;
                }
            }
        }
    }

    if (process->audio_outputs_count > 0) {
        auto& bus = process->audio_outputs[0];
        main_output_f64 = bus.data64 != nullptr;
        out_channels = (std::min)(static_cast<int>(bus.channel_count), kMaxChannels);
        for (int ch = 0; ch < out_channels; ++ch) {
            if (main_output_f64) {
                // Scratch pre-zeroing is deferred with the input demotion: it
                // only matters on the boundary path, where the f32 process()
                // may leave channels it never writes.
                self->output64_ptrs[ch] =
                    bus.data64 && bus.data64[ch] ? bus.data64[ch] : nullptr;
                auto& scratch = self->f64_output_scratch[static_cast<std::size_t>(ch)];
                self->output_ptrs[ch] = bus.data64 && bus.data64[ch]
                    ? scratch.data()
                    : nullptr;
            } else {
                self->output64_ptrs[ch] = nullptr;
                self->output_ptrs[ch] = bus.data32 ? bus.data32[ch] : nullptr;
            }
        }
        // When the render was clamped above, the processor only writes the
        // first num_samples frames; zero the un-processable tail on every main
        // output channel so the host reads silence past the prepared max.
        if (original_num_samples > num_samples) {
            for (int ch = 0; ch < out_channels; ++ch) {
                if (main_output_f64) {
                    if (bus.data64 && bus.data64[ch]) {
                        zero_f64(bus.data64[ch] + num_samples,
                                 original_num_samples - num_samples);
                    }
                } else if (self->output_ptrs[ch]) {
                    std::memset(self->output_ptrs[ch] + num_samples, 0,
                                sizeof(float) * (original_num_samples - num_samples));
                }
            }
        }
    }
    // Secondary (aux) output buses route to the Processor's richer
    // process(ProcessBuffers&) surface for multi-out instruments (drum
    // machines, multitimbral, stem renderers). Each routed aux bus is
    // pre-zeroed here first so that:
    //   * a single-output Processor (the default process(ProcessBuffers&),
    //     which only writes the main output) leaves aux buses silent rather
    //     than handing the host uninitialised memory, and
    //   * a multi-out Processor that writes only some aux channels still emits
    //     silence on the channels it skipped.
    // Host output buses beyond kMaxOutputBuses are zero-filled but not routed,
    // preserving the prior safe behavior for unusually wide bus layouts.
    const uint32_t routed_output_buses =
        (std::min)(process->audio_outputs_count,
                   static_cast<uint32_t>(kMaxOutputBuses));
    for (uint32_t b = 1; b < process->audio_outputs_count; ++b) {
        auto& bus = process->audio_outputs[b];
        // An inactive/deactivated bus can report channel_count > 0 while
        // data32/data64 == nullptr. Guard the bus pointer before indexing it so the
        // pre-zero loop never dereferences null on the audio thread.
        const bool bus_f64 = bus.data64 != nullptr;
        if ((b - 1) < aux_output_f64.size()) {
            aux_output_f64[b - 1] = bus_f64;
        }
        if ((bus_f64 && !bus.data64) || (!bus_f64 && !bus.data32)) continue;
        for (uint32_t ch = 0; ch < bus.channel_count; ++ch) {
            if (bus_f64) {
                if (bus.data64[ch]) {
                    zero_f64(bus.data64[ch], original_num_samples);
                }
            } else if (bus.data32[ch]) {
                std::memset(bus.data32[ch], 0, sizeof(float) * original_num_samples);
            }
        }
    }

    audio::BufferView<const float> input_view(
        self->input_ptrs, in_channels, num_samples);
    audio::BufferView<float> output_view(
        self->output_ptrs, out_channels, num_samples);
    audio::BufferView<const float> sidechain_view(
        self->sidechain_ptrs, sc_channels, num_samples);
    std::array<ProcessBusBufferView<const float>, 2> input_buses{{
        {
            .info = {"Main In", 0, BusDirection::Input, BusRole::Main,
                     in_channels, false, process->audio_inputs_count > 0},
            .buffer = input_view,
        },
        {
            .info = {"Sidechain", 1, BusDirection::Input, BusRole::Sidechain,
                     sc_channels, true, sc_channels > 0},
            .buffer = sidechain_view,
        },
    }};
    // Build one ProcessBusBufferView per routed output bus. Index 0 is the
    // main output (already wired into output_view above); each subsequent entry
    // wires the host's aux output channel pointers into per-bus storage.
    // A processor that declares no output bus (a MIDI effect) still gets an
    // active main output with no channels: the default ProcessBuffers process()
    // returns when main_output() is null, so without it the processor would
    // never run. Same shape as the AU v2 MIDI processor.
    const bool no_declared_output = self->declared_output_bus_count == 0;
    const bool main_output_active = process->audio_outputs_count > 0 || no_declared_output;
    const uint32_t processor_output_buses = no_declared_output ? 1u : routed_output_buses;
    auto& output_buses = self->rt_output_buses;
    output_buses[0] = {
        .info = {"Main Out", 0, BusDirection::Output, BusRole::Main, out_channels, false,
                 main_output_active},
        .buffer = output_view,
    };
    for (uint32_t b = 1; b < routed_output_buses; ++b) {
        auto& bus = process->audio_outputs[b];
        int aux_channels =
            (std::min)(static_cast<int>(bus.channel_count), kMaxChannels);
        // Row b-1 backs host output bus b (the main bus at index 0 uses
        // output_ptrs, not this storage).
        float** ptrs = self->aux_output_ptrs[b - 1];
        const bool bus_f64 = aux_output_f64[b - 1];
        bool active = bus_f64 ? bus.data64 != nullptr : bus.data32 != nullptr;
        if (active) {
            for (int ch = 0; ch < aux_channels; ++ch) {
                if (bus_f64) {
                    // Scratch pre-zeroing deferred (see the main output bus).
                    self->aux_output64_ptrs[b - 1][ch] =
                        bus.data64 && bus.data64[ch] ? bus.data64[ch] : nullptr;
                    auto& scratch =
                        self->f64_aux_output_scratch[b - 1][static_cast<std::size_t>(ch)];
                    ptrs[ch] = bus.data64[ch] ? scratch.data() : nullptr;
                } else {
                    self->aux_output64_ptrs[b - 1][ch] = nullptr;
                    ptrs[ch] = bus.data32[ch];
                }
                if (!ptrs[ch]) {
                    // A null per-channel pointer demotes the whole bus to
                    // inactive so the Processor sees an empty bus rather than a
                    // half-valid BufferView.
                    active = false;
                    break;
                }
            }
        }
        if (!active) aux_channels = 0;
        // declared_channels reports the descriptor's declared layout (cached in
        // clap_activate); buffer.num_channels() carries the actual routed count.
        // Keeping these distinct lets matches_declared_layout() detect a
        // host-vs-declared channel-count mismatch instead of being tautological.
        output_buses[b] = {
            .info = {"Aux Out", b, BusDirection::Output, BusRole::Aux,
                     self->declared_aux_channels[b - 1], true, active},
            .buffer = audio::BufferView<float>(ptrs, aux_channels, num_samples),
        };
    }
    ProcessBuffers process_buffers{
        .inputs = ProcessBusBufferSet<const float>(input_buses),
        .outputs =
            ProcessBusBufferSet<float>(std::span(output_buses.data(), processor_output_buses)),
    };
    bool has_host_f64 = main_input_f64 || main_output_f64 || sidechain_f64;
    bool all_active_routed_buses_are_f64 = true;
    if (process->audio_inputs_count > 0 && in_channels > 0 && !main_input_f64) {
        all_active_routed_buses_are_f64 = false;
    }
    if (process->audio_outputs_count > 0 && out_channels > 0 && !main_output_f64) {
        all_active_routed_buses_are_f64 = false;
    }
    if (sc_channels > 0 && !sidechain_f64) {
        all_active_routed_buses_are_f64 = false;
    }

    audio::BufferView<const double> input64_view(
        self->input64_ptrs, in_channels, num_samples);
    audio::BufferView<double> output64_view(
        self->output64_ptrs, out_channels, num_samples);
    audio::BufferView<const double> sidechain64_view(
        self->sidechain64_ptrs, sc_channels, num_samples);
    std::array<ProcessBusBufferView<const double>, 2> input64_buses{{
        {
            .info = {"Main In", 0, BusDirection::Input, BusRole::Main,
                     in_channels, false, process->audio_inputs_count > 0},
            .buffer = input64_view,
        },
        {
            .info = {"Sidechain", 1, BusDirection::Input, BusRole::Sidechain,
                     sc_channels, true, sc_channels > 0},
            .buffer = sidechain64_view,
        },
    }};
    auto& output64_buses = self->rt_output64_buses;
    output64_buses[0] = {
        .info = {"Main Out", 0, BusDirection::Output, BusRole::Main, out_channels, false,
                 main_output_active},
        .buffer = output64_view,
    };
    for (uint32_t b = 1; b < routed_output_buses; ++b) {
        auto& bus = process->audio_outputs[b];
        int aux_channels =
            (std::min)(static_cast<int>(bus.channel_count), kMaxChannels);
        double** ptrs = self->aux_output64_ptrs[b - 1];
        bool active = aux_output_f64[b - 1] && bus.data64 != nullptr;
        if (active) {
            has_host_f64 = true;
            for (int ch = 0; ch < aux_channels; ++ch) {
                ptrs[ch] = bus.data64[ch];
                if (!ptrs[ch]) {
                    active = false;
                    break;
                }
            }
        }
        if (output_buses[b].active() && !aux_output_f64[b - 1]) {
            all_active_routed_buses_are_f64 = false;
        }
        if (!active) aux_channels = 0;
        output64_buses[b] = {
            .info = {"Aux Out", b, BusDirection::Output, BusRole::Aux,
                     self->declared_aux_channels[b - 1], true, active},
            .buffer = audio::BufferView<double>(ptrs, aux_channels, num_samples),
        };
    }
    ProcessBuffers64 process_buffers64{
        .inputs = ProcessBusBufferSet<const double>(input64_buses),
        .outputs =
            ProcessBusBufferSet<double>(std::span(output64_buses.data(), processor_output_buses)),
    };
    const bool native_f64 =
        self->native_f64_enabled && has_host_f64 && all_active_routed_buses_are_f64;

    // Boundary marshaling, deferred from the wiring loops above so it only
    // runs when the block will actually be processed through the f32 surface:
    // demote f64 host inputs into the f32 scratch the views already point at,
    // and pre-zero the f32 output scratch (only the frames this block renders;
    // the writeback below copies exactly num_samples) so output channels the
    // processor never writes emit silence. The native-f64 dispatch reads the
    // host's double buffers directly and skips all of this.
    if (has_host_f64 && !native_f64) {
        if (main_input_f64) {
            for (int ch = 0; ch < in_channels; ++ch) {
                copy_f64_to_f32(
                    self->input64_ptrs[ch],
                    self->f64_input_scratch[static_cast<std::size_t>(ch)].data(),
                    num_samples);
            }
        }
        if (sidechain_f64) {
            for (int ch = 0; ch < sc_channels; ++ch) {
                copy_f64_to_f32(
                    self->sidechain64_ptrs[ch],
                    self->f64_sidechain_scratch[static_cast<std::size_t>(ch)].data(),
                    num_samples);
            }
        }
        if (main_output_f64) {
            for (int ch = 0; ch < out_channels; ++ch) {
                if (self->output64_ptrs[ch]) {
                    std::fill_n(
                        self->f64_output_scratch[static_cast<std::size_t>(ch)].begin(),
                        num_samples, 0.0f);
                }
            }
        }
        for (uint32_t b = 1; b < routed_output_buses; ++b) {
            // Only the routed view's channels need zeroed scratch: the
            // boundary writeback below is bounded to the same view, and every
            // host aux channel outside it already holds the direct pre-zero
            // applied to bus.data64 above.
            if (!aux_output_f64[b - 1] || !output_buses[b].active()) continue;
            const auto aux_channels = output_buses[b].buffer.num_channels();
            for (std::size_t ch = 0; ch < aux_channels; ++ch) {
                std::fill_n(
                    self->f64_aux_output_scratch[b - 1][ch].begin(),
                    num_samples, 0.0f);
            }
        }
    }

    bool sidecar_event_seen = false;
    bool state_event_dropped = false;
    pulp::format::EventTimeAdmission event_admission{static_cast<std::int64_t>(num_samples)};
    const bool host_delivered_ump = clap_phase_decode_midi_events(
        self, process, event_admission, sidecar_event_seen, state_event_dropped);
    if (state_event_dropped) {
        // A partial stateful stream is unsafe even on a normal render: a
        // retained attack followed by a dropped release can stick forever,
        // while dropped expression can leave downstream state stale.
        // Discard the partial block and reset both owners in this render.
        clear_midi_event_buffers(*self);
        self->ump_buffer.clear();
        self->sidecar_reconcile_requested = true;
        self->reset_requested = true;
    }

    auto ctx = clap_phase_build_context(self, process, num_samples);
    ctx.timing.refused_events = event_admission.refused;

    auto all_params = self->store.all_params();
    clap_phase_snapshot_params(self, all_params);
    if (self->warming_render_path)
        return CLAP_PROCESS_CONTINUE;

    // Prove no state.load is installing underneath this block. state.load is a
    // main-thread call that hosts may make while the plug-in is active, and
    // Processor::deserialize_plugin_state() is documented as running with the
    // audio thread stopped. Taken before the sidecar phase because that already
    // reaches into the Processor. On contention this block passes its input
    // through — the same degradation as bypass, which is likewise "the
    // Processor did not run this block".
    const bool bypassed = self->bypass_param_id != 0 &&
                          self->store.get_value(self->bypass_param_id) >= 0.5f;
    auto render_lock = self->state_restore_gate.lock_for_render();
    // Do not advance adapter-owned note identity when the processor will not
    // observe this block. In particular, a reset request retained across
    // bypass must keep tracker and allocator at the same boundary.
    if (render_lock && !bypassed) {
        self->state_keeper.rendering();
        if (self->sidecar_reconcile_requested) {
            self->mpe.reset();
            self->sidecar_reconcile_requested = false;
        }
        if (clap_phase_prepare_sidecars(self, host_delivered_ump)) {
            // Native UMP plus synthesized MIDI 1.0 can overflow only after
            // decode. Discard the partial stream and present a coordinated
            // empty/reset block instead of losing a release.
            self->mpe.reset();
            clear_midi_event_buffers(*self);
            self->ump_buffer.clear();
            (void)clap_phase_prepare_sidecars(self, false);
            self->reset_requested = true;
            ctx.reset_requested = true;
        }
    } else if (sidecar_event_seen) {
        // The decoded MIDI block cannot be replayed after bypass/contention.
        // Reset both sidecar domains on the next real render so neither a
        // dropped release nor an expression/configuration mutation leaves the
        // tracker and processor-owned voice state permanently divergent.
        self->sidecar_reconcile_requested = true;
        self->reset_requested = true;
    }

    // Process! Wrap the plugin call in a ScopedNoAlloc so any debug
    // hooks (operator new override, sanitizer integration) can flag
    // a plugin that allocates on the audio thread. The guard is a
    // thread-local counter — zero cost in NDEBUG, ~1 ns in debug.
    // When the Bypass param (declared or synthesized) is engaged, the adapter
    // does the pass-through itself: copy main input -> main output
    // (null-guarded), zero any output channel without a matching input, and
    // skip the Processor entirely. Mirrors the VST3 processBlockBypassed
    // behavior.
    if (bypassed || !render_lock) {
        clap_phase_bypass_passthrough(self, process, in_channels, out_channels,
                                      main_output_f64, original_num_samples);
        self->timing_block_skipped = true;
        // The processor cannot end what it left sounding while it is bypassed.
        // Not on a block merely held up by a state restore.
        if (bypassed && self->panic_state)
            self->panic_state->release_held(self->midi_out);
    } else {
        clap_phase_run_processor(self, process, process_buffers, process_buffers64,
                                 ctx, native_f64, out_channels, main_output_f64,
                                 routed_output_buses, aux_output_f64, output_buses,
                                 num_samples);
        // Consume a reset only after Processor::process() actually observed it.
        // A bypassed or state-restore-contended block skips the processor and
        // must preserve the request for the next real render.
        self->reset_requested = false;
        self->timing_discontinuity_pending = false;
        // A host block longer than the prepared maximum rendered only its
        // prefix: the tail is a skip the next block must acknowledge.
        self->timing_block_skipped = num_samples < original_num_samples;
    }
    if (event_admission.refused != 0) {
        // A refused event may have been a release (a note-off at or past the
        // end, or in the unrendered tail), and the count cannot say which
        // voice it was for. Reset both owners on the next rendered block, as
        // for a dropped stateful event, so no voice stays held beyond it.
        self->sidecar_reconcile_requested = true;
        self->reset_requested = true;
    }

    clap_phase_clear_constant_mask(process);

    // Return trigger / momentary params (panic, reset, tap) to their default
    // now that the Processor has observed this block. Done before the
    // output-event scan below so the host records the auto-reset as automation.
    self->store.reset_triggers_rt(self->processor_param_values);

    clap_phase_emit_output(self, process, all_params);

    clap_phase_request_callback(self);

    return CLAP_PROCESS_CONTINUE;
}

void clap_params_flush(const clap_plugin_t* plugin,
                       const clap_input_events_t* in,
                       const clap_output_events_t* out) {
    auto* self = get_self(plugin);
    ScopedClapHostParamWrite host_write;

    if (in && in->size && in->get) {
        const uint32_t count = in->size(in);
        for (uint32_t i = 0; i < count; ++i) {
            const auto* hdr = in->get(in, i);
            if (!hdr || hdr->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
            if (hdr->type == CLAP_EVENT_PARAM_VALUE) {
                const auto ev = load_param_value(hdr);
                self->store.set_value(static_cast<state::ParamID>(ev.param_id),
                                      static_cast<float>(ev.value));
            } else if (hdr->type == CLAP_EVENT_PARAM_GESTURE_BEGIN) {
                const auto ev = load_event<clap_event_param_gesture_t>(hdr);
                self->store.begin_gesture(static_cast<state::ParamID>(ev.param_id));
            } else if (hdr->type == CLAP_EVENT_PARAM_GESTURE_END) {
                const auto ev = load_event<clap_event_param_gesture_t>(hdr);
                self->store.end_gesture(static_cast<state::ParamID>(ev.param_id));
            }
        }
    }

    (void)drain_outbound_param_events(self, out);
}

// ── Preset load extension ─────────────────────────────────────────────────

static bool preset_from_location(const clap_plugin_t* plugin, uint32_t location_kind,
                                 const char* location, const char* load_key) {
    auto* self = get_self(plugin);
    if (!self->preset_manager)
        return false;
    if (location_kind != 1 && !location)
        return false;

    // CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN = 1: the plug-in's own presets,
    // named by the library key (a null location means the plug-in itself).
    if (location_kind == 1) {
#if PULP_CLAP_PRESET_LIBRARY
        if (!self->preset_library || !load_key)
            return false;
        const auto preset = self->preset_library->find(load_key);
        return preset && self->preset_manager->load(preset->path);
#else
        (void)load_key;
        return false;
#endif
    }

    // CLAP_PRESET_DISCOVERY_LOCATION_FILE = 0
    if (location_kind != 0) return false;

    return self->preset_manager->load(std::filesystem::path(location));
}

static const clap_plugin_preset_load_t s_preset_load = {
    .from_location = preset_from_location
};

// `clap.render`: the host announces realtime vs offline rendering. Pulp
// processors never require hard realtime, so a host may always render offline.
static bool render_has_hard_realtime_requirement(const clap_plugin_t*) {
    return false;
}

static bool render_set(const clap_plugin_t* plugin, clap_plugin_render_mode mode) {
    auto* self = get_self(plugin);
    if (!self) return false;
    if (mode != CLAP_RENDER_REALTIME && mode != CLAP_RENDER_OFFLINE) return false;
    self->render_offline.store(mode == CLAP_RENDER_OFFLINE,
                               std::memory_order_release);
    return true;
}

static const clap_plugin_render_t s_render = {
    .has_hard_realtime_requirement = render_has_hard_realtime_requirement,
    .set = render_set,
};

const void* clap_get_extension(const clap_plugin_t* plugin, const char* id) {
    if (!plugin) return nullptr;
    if (!id) return nullptr;
    auto* self = get_self(plugin);
    if (!self) return nullptr;

    if (std::strcmp(id, CLAP_EXT_RENDER) == 0) return &s_render;

    // Only expose preset-load if the plugin has a PresetManager
    if (self->preset_manager) {
        if (std::strcmp(id, CLAP_EXT_PRESET_LOAD) == 0) return &s_preset_load;
        if (std::strcmp(id, CLAP_EXT_PRESET_LOAD_COMPAT) == 0) return &s_preset_load;
    }

    // Always offered. A processor that names no notes reports a count of zero,
    // and one that loads a kit later publishes names and calls changed() — a
    // host only queries get_extension() at init, so refusing it here when the
    // list happens to be empty would lock that plugin out for the session.
    if (std::strcmp(id, CLAP_EXT_NOTE_NAME) == 0) {
        return note_name_extension();
    }

    if (self->store.param_count() > 0) {
        if (std::strcmp(id, CLAP_EXT_REMOTE_CONTROLS) == 0) {
            return remote_controls_extension();
        }
        if (std::strcmp(id, CLAP_EXT_REMOTE_CONTROLS_COMPAT) == 0) {
            return remote_controls_extension();
        }
    }

    // ARA companion factory. Only ask for it in builds that actually link the
    // ARA implementation; WebCLAP/WASI intentionally excludes that native TU.
#ifdef PULP_HAS_ARA
    if (std::strcmp(id, kClapAraFactoryExtension) == 0) {
        // Guard: hosts may query extensions before clap_init populated
        // self->processor. The factory is process-global so we can still
        // return it; the per-plug-in controller lazy-creates only once
        // we have a live Processor instance.
        if (!self->ara_controller && self->processor) {
            self->ara_controller = self->processor->create_ara_document_controller();
        }
        return ara_companion_factory_for(self->ara_controller.get());
    }
#else
    if (std::strcmp(id, kClapAraFactoryExtension) == 0) return nullptr;
#endif

    return nullptr;
}

void request_latency_restart(PulpClapPlugin& self) {
    // Inactive changes settle at activation. Drain active changes even with
    // a restart pending so processing stops asking for main-thread callbacks.
    // The host may deactivate and reactivate from inside request_restart().
    if (self.is_active && self.processor->consume_latency_changed_flag() &&
        !self.latency_restart_pending &&
        reported_latency_samples(self.processor->latency_samples(), self.host_quirks) !=
            self.activated_latency.value_or(0)) {
        self.latency_restart_pending = true;
        if (self.host->request_restart)
            self.host->request_restart(self.host);
    }
}

void clap_on_main_thread(const clap_plugin_t* plugin) {
    // Drain RT-safe pending flags the processor may have set during process()
    // and republish to the host on the main thread. CLAP hosts call
    // request_callback() in response to the process_status flag we set when a
    // flag becomes pending, and this entrypoint runs on the main thread.
    auto* self = get_self(plugin);
    if (!self || !self->processor)
        return;

    if (self->missing_inputs_log_pending.exchange(false, std::memory_order_acq_rel)) {
        runtime::log_warn("CLAP: host supplied fewer audio input ports than the {} declared; "
                          "missing ports are processed as silence",
                          self->declared_input_bus_count);
    }
    if (!self->host)
        return;

    // A Program Change latched on the audio thread: resolve and load it here.
#if PULP_CLAP_PRESET_LIBRARY
    if (self->preset_library) {
        if (const auto request = self->program_router.take_request()) {
            if (const auto preset = self->preset_library->preset_at(request->position))
                self->preset_manager->load(preset->path);
        }
    }
#endif

    const bool tail_changed =
        self->processor->consume_tail_changed_flag();

    request_latency_restart(*self);
    if (tail_changed) {
        auto* ext = static_cast<const clap_host_tail_t*>(
            self->host->get_extension(self->host, CLAP_EXT_TAIL));
        if (ext && ext->changed) ext->changed(self->host);
    }
    if (self->processor->consume_note_names_changed_flag()) {
        auto* ext = static_cast<const clap_host_note_name_t*>(
            self->host->get_extension(self->host, CLAP_EXT_NOTE_NAME));
        if (ext && ext->changed) ext->changed(self->host);
    }

    if (self->state_dirty.take()) {
        self->state_keeper.change_reported(true);
        const auto* ext = static_cast<const clap_host_state_t*>(
            self->host->get_extension(self->host, CLAP_EXT_STATE));
        if (ext && ext->mark_dirty)
            ext->mark_dirty(self->host);
    }

    // This IS the control thread. Give a worker-less processor its non-RT pass
    // (SuperConvolver rebuilds the impulse response its `Size` parameter asked
    // for). Default no-op, so nothing changes for processors that don't opt in.
    self->processor->on_non_realtime_tick();
    self->rescan_parameters_on_main_thread();
}

} // namespace pulp::format::clap_adapter

// ── The create_view() GUI extension (PULP_CLAP_GUI) ──────────────────────
//
// Compiled only into pulp-format, which builds this file with PULP_CLAP_GUI
// and the view layer; pulp-format-clap-core builds it without, so the view-free
// adapter carries none of this. The editor's state lives in a LegacyClapGui
// that PulpClapPlugin holds type-erased, so the instance has one layout
// whatever the entry defines and clap_adapter.hpp names no view type.
#if defined(PULP_CLAP_GUI) && PULP_CLAP_GUI

#include "clap_legacy_gui_state.hpp"
#include <pulp/format/detail/editor_environment.hpp>
#include <pulp/format/editor_idle_pump.hpp>
#include <pulp/format/editor_ui.hpp>
#include <pulp/format/gpu_host_select.hpp>
#include <pulp/runtime/log.hpp>

#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>

namespace pulp::format::clap_adapter {

namespace {
void delete_legacy_gui(LegacyClapGui* gui) {
    delete gui;
}
} // namespace

LegacyClapGui& legacy_gui(PulpClapPlugin& plugin) {
    if (!plugin.legacy_gui)
        plugin.legacy_gui = {new LegacyClapGui(), &delete_legacy_gui};
    return *plugin.legacy_gui;
}

} // namespace pulp::format::clap_adapter

namespace pulp::format::clap_generic {

using clap_adapter::legacy_gui;

namespace {

double gui_scale(const clap_adapter::LegacyClapGui& gui) noexcept {
#if defined(__linux__)
    return gui.scale_factor > 0.0 && std::isfinite(gui.scale_factor) ? gui.scale_factor : 1.0;
#else
    (void)gui;
    return 1.0;
#endif
}

uint32_t scale_size(uint32_t value, double scale) noexcept {
    if (value == 0)
        return 0;
    const auto scaled = std::llround(static_cast<double>(value) * scale);
    if (scaled <= 0)
        return 1;
    const auto max = static_cast<long long>(std::numeric_limits<uint32_t>::max());
    return static_cast<uint32_t>(scaled > max ? max : scaled);
}

uint32_t unscale_size(uint32_t value, double scale) noexcept {
    if (value == 0)
        return 0;
    const auto unscaled = std::llround(static_cast<double>(value) / scale);
    if (unscaled <= 0)
        return 1;
    const auto max = static_cast<long long>(std::numeric_limits<uint32_t>::max());
    return static_cast<uint32_t>(unscaled > max ? max : unscaled);
}

uint32_t host_width(const clap_adapter::LegacyClapGui& gui, uint32_t width) noexcept {
    return scale_size(width, gui_scale(gui));
}

uint32_t host_height(const clap_adapter::LegacyClapGui& gui, uint32_t height) noexcept {
    return scale_size(height, gui_scale(gui));
}

uint32_t view_width(const clap_adapter::LegacyClapGui& gui, uint32_t width) noexcept {
    return unscale_size(width, gui_scale(gui));
}

uint32_t view_height(const clap_adapter::LegacyClapGui& gui, uint32_t height) noexcept {
    return unscale_size(height, gui_scale(gui));
}

} // namespace

bool gui_is_api_supported(const clap_plugin_t*, const char* api, bool is_floating) {
    if (pulp::format::detail::editor_launch_blocked_by_environment())
        return false;
    if (is_floating)
        return false;
#ifdef __APPLE__
    return strcmp(api, CLAP_WINDOW_API_COCOA) == 0;
#elif defined(_WIN32)
    return strcmp(api, CLAP_WINDOW_API_WIN32) == 0;
#elif defined(__linux__)
    return strcmp(api, CLAP_WINDOW_API_X11) == 0;
#else
    (void)api;
    return false;
#endif
}

bool gui_get_preferred_api(const clap_plugin_t*, const char** api, bool* is_floating) {
    if (pulp::format::detail::editor_launch_blocked_by_environment())
        return false;
    *is_floating = false;
#ifdef __APPLE__
    *api = CLAP_WINDOW_API_COCOA;
#elif defined(_WIN32)
    *api = CLAP_WINDOW_API_WIN32;
#elif defined(__linux__)
    *api = CLAP_WINDOW_API_X11;
#else
    return false;
#endif
    return true;
}

static bool request_host_resize(clap_adapter::PulpClapPlugin& plugin, uint32_t width,
                                uint32_t height) {
    const clap_host_gui_t* gui = nullptr;
    if (plugin.host && plugin.host->get_extension) {
        gui = static_cast<const clap_host_gui_t*>(
            plugin.host->get_extension(plugin.host, CLAP_EXT_GUI));
    }
    const auto& state = legacy_gui(plugin);
    return gui && gui->request_resize &&
           gui->request_resize(plugin.host, host_width(state, width), host_height(state, height));
}

void install_editor_resize_handler(clap_adapter::PulpClapPlugin& plugin) {
    if (!plugin.processor)
        return;
    plugin.processor->set_editor_resize_handler(
        &plugin, [&plugin](uint32_t width, uint32_t height) -> bool {
            if (!legacy_gui(plugin).bridge)
                return false;
            const bool accepted = detail::negotiate_preferred_size(
                *legacy_gui(plugin).bridge, width, height,
                [&plugin](uint32_t requested_width, uint32_t requested_height) {
                    return request_host_resize(plugin, requested_width, requested_height);
                });
            if (!accepted)
                return false;

            if (legacy_gui(plugin).editor_host) {
                commit_editor_requested_viewport(*legacy_gui(plugin).editor_host,
                                                 legacy_gui(plugin).bridge->size_hints(), width,
                                                 height);
            }
            return true;
        });
}

// Native embedded CLAP editors are driven by the host's timer-support
// extension. The callback is delivered on the host UI thread; use that thread
// as the scheduling boundary and pass a monotonic timestamp into the Linux
// PluginViewHost's HostFramePump. Hosts that do not expose timer-support keep
// the honest static/input-triggered behavior and emit an unavailable receipt.
static void stop_native_gui_timer(clap_adapter::PulpClapPlugin& plugin) {
    if (legacy_gui(plugin).editor_timer_id != CLAP_INVALID_ID &&
        legacy_gui(plugin).editor_host_timer && plugin.host &&
        legacy_gui(plugin).editor_host_timer->unregister_timer) {
        legacy_gui(plugin).editor_host_timer->unregister_timer(plugin.host,
                                                               legacy_gui(plugin).editor_timer_id);
    }
    legacy_gui(plugin).editor_timer_id = CLAP_INVALID_ID;
    legacy_gui(plugin).editor_host_timer = nullptr;
}

#if defined(__linux__)
static bool start_native_gui_timer(clap_adapter::PulpClapPlugin& plugin) {
    if (legacy_gui(plugin).editor_timer_id != CLAP_INVALID_ID)
        return true;
    if (!plugin.host || !plugin.host->get_extension)
        return false;
    auto* timer = static_cast<const clap_host_timer_support_t*>(
        plugin.host->get_extension(plugin.host, CLAP_EXT_TIMER_SUPPORT));
    if (!timer || !timer->register_timer || !timer->unregister_timer) {
        runtime::log_warn("CLAP editor: host timer-support unavailable; "
                          "continuous animation disabled");
        return false;
    }
    clap_id id = CLAP_INVALID_ID;
    if (!timer->register_timer(plugin.host, 16, &id) || id == CLAP_INVALID_ID) {
        runtime::log_warn("CLAP editor: host refused the 16 ms frame timer; "
                          "continuous animation disabled");
        return false;
    }
    legacy_gui(plugin).editor_host_timer = timer;
    legacy_gui(plugin).editor_timer_id = id;
    return true;
}
#endif

void native_gui_on_timer(const clap_plugin_t* plugin, clap_id timer_id) {
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!p || !legacy_gui(*p).editor_host || !legacy_gui(*p).editor_parent_attached ||
        !legacy_gui(*p).editor_visible || legacy_gui(*p).editor_timer_id != timer_id)
        return;
    const double now =
        std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    legacy_gui(*p).editor_host->advance_frame(now);
}

#if defined(__linux__)
static constexpr clap_plugin_timer_support_t native_timer_ext = {
    .on_timer = native_gui_on_timer,
};
#endif

bool gui_create(const clap_plugin_t* plugin, const char*, bool) {
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (pulp::format::detail::editor_launch_blocked_by_environment()) {
        runtime::log_info("CLAP editor: disabled in headless/CI/test environment");
        return false;
    }
    if (!p->processor || !p->processor->has_editor())
        return false;

    p->state_keeper.window_probing(p->store, *p->processor);
    std::string editor_error;
    legacy_gui(*p).bridge = std::make_unique<ViewBridge>(
        *p->processor, p->store, p->owner_alive.capture(), ViewBridge::Options::hosted_editor());
    if (!legacy_gui(*p).bridge->open(&editor_error)) {
        runtime::log_error("CLAP editor: bridge->open failed ({})", editor_error);
        legacy_gui(*p).bridge.reset();
        p->state_keeper.window_probe_cancel();
        return false;
    }

    const auto& hints = legacy_gui(*p).bridge->size_hints();
    const auto gpu = decide_gpu_host(*legacy_gui(*p).bridge);
    const auto opts = editor_host_options(*legacy_gui(*p).bridge, gpu,
                                          {hints.preferred_width, hints.preferred_height});

    legacy_gui(*p).editor_host = view::PluginViewHost::create(*legacy_gui(*p).bridge->view(), opts);
    if (legacy_gui(*p).editor_host) {
        p->state_keeper.window_opened();
#if defined(__linux__)
        if (legacy_gui(*p).scale_stated)
            legacy_gui(*p).editor_host->set_scale_factor(
                static_cast<float>(legacy_gui(*p).scale_factor));
        else
            legacy_gui(*p).scale_factor = legacy_gui(*p).editor_host->scale_factor();
#endif
        // Run editor automation, restore/reload, and scripted work per vsync.
        legacy_gui(*p).editor_host->set_idle_callback(
            make_editor_idle_pump(*legacy_gui(*p).bridge));
        // Route navigator.gpu / canvas.getContext('webgpu') through the host's
        // live GpuSurface instead of the JS mock path, and keep following it.
        // The Windows host does not have a surface until gui_set_parent()
        // reparents its HWND, so the one-shot read this replaces was null on
        // every Windows CLAP editor. The subscription also carries the detach
        // edge, and owns the CPU-fallback diagnostic.
        legacy_gui(*p).gpu_surface_binding = bind_gpu_surface(
            *legacy_gui(*p).editor_host, legacy_gui(*p).bridge->scripted_ui(), gpu, "CLAP");
        // Resize contract (ViewSize), mirroring the VST3 adapter:
        //   - not resizable (min==0): pin the viewport at preferred so an
        //     off-size pane letterbox-scales the content (today's behavior).
        //   - resizable + aspect_ratio>0: pin viewport + lock aspect; the
        //     adjust_size / get_resize_hints path enforces the aspect on drag.
        //   - resizable + aspect_ratio==0: honor "free drag within [min,max]":
        //     NO viewport, NO aspect lock; the root reflows via Yoga at the host
        //     size and adjust_size only clamps min/max.
        // `resizable` follows gui_can_resize's convention (min>0 on both axes).
        configure_native_viewport(*legacy_gui(*p).editor_host, hints);
        // Editor-INITIATED resize: let the editor ask the DAW to resize the
        // plugin window (e.g. a chrome-hiding mode wanting a smaller shape).
        // Publish the new hints optimistically because a host may synchronously
        // query them from inside request_resize. A refusal rolls them back and
        // leaves the live viewport untouched, so the old host window cannot
        // render against the rejected mode's aspect. Captures the plugin struct
        // `p`; gui_destroy clears the handler before tearing the editor down.
        install_editor_resize_handler(*p);
        runtime::log_info("CLAP editor: created ({}x{}, mode={}, gpu={})", hints.preferred_width,
                          hints.preferred_height, gpu.mode,
                          legacy_gui(*p).editor_host->is_gpu_backed());
    } else {
        runtime::log_error("CLAP editor: failed to create host");
        legacy_gui(*p).bridge->close();
        legacy_gui(*p).bridge.reset();
        p->state_keeper.window_probe_cancel();
    }
    return legacy_gui(*p).editor_host != nullptr;
}

void gui_destroy(const clap_plugin_t* plugin) {
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    // Drop the editor→host resize handler BEFORE the bridge / editor host it
    // captures, so a late call can never dereference freed editor state.
    if (p->processor)
        p->processor->set_editor_resize_handler(p, nullptr);
    // Unsubscribe BEFORE the host publishes its teardown and before the bridge
    // that owns the scripted session goes away: no callback after teardown.
    stop_native_gui_timer(*p);
    legacy_gui(*p).editor_parent_attached = false;
    legacy_gui(*p).gpu_surface_binding.reset();
    legacy_gui(*p).fill.reset();
    legacy_gui(*p).editor_host.reset();
    if (legacy_gui(*p).bridge) {
        legacy_gui(*p).bridge->close();
        legacy_gui(*p).bridge.reset();
    }
    legacy_gui(*p).editor_visible = false;
}

bool gui_set_scale(const clap_plugin_t* plugin, double scale) {
#if defined(__linux__)
    if (!plugin || !(scale > 0.0) || !std::isfinite(scale))
        return false;
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!p || !p->processor)
        return false;
    auto& state = legacy_gui(*p);
    state.scale_factor = scale;
    state.scale_stated = true;
    if (state.editor_host) {
        state.editor_host->set_scale_factor(static_cast<float>(scale));
        const auto size = state.editor_host->get_size();
        if (size.width > 0 && size.height > 0)
            (void)request_host_resize(*p, size.width, size.height);
    }
    return true;
#else
    (void)plugin;
    (void)scale;
    return false; // Apple and Windows retain their existing logical-pixel contract.
#endif
}

bool gui_get_size(const clap_plugin_t* plugin, uint32_t* width, uint32_t* height) {
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!p || !p->processor || !width || !height)
        return false;
    auto& state = legacy_gui(*p);
    if (legacy_gui(*p).bridge) {
        const auto& h = legacy_gui(*p).bridge->size_hints();
        *width = host_width(state, h.preferred_width);
        *height = host_height(state, h.preferred_height);
    } else {
        auto [w, ht] = p->processor->editor_size();
        *width = host_width(state, w);
        *height = host_height(state, ht);
    }
    return true;
}

// Editor resize negotiation: the plugin advertises proportional resize
// locked to the editor's design aspect. The host's design viewport
// (set in gui_create) scales content to fit the host window without
// re-layout, so any (w, h) the DAW lands on still looks correct.
// Resize capability is declared by non-zero min_width/min_height in
// view_size(), the same bounds gui_get_resize_hints exposes. Plugins
// that use the base-class default (min_width=0, min_height=0) are not
// resizable; plugins that declare bounds (e.g. GpuEditorSmoke {320,240})
// are. This check works before gui_create (no bridge needed).
bool gui_can_resize(const clap_plugin_t* plugin) {
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!p->processor)
        return false;
    const auto vs = p->processor->view_size();
    return vs.min_width > 0 && vs.min_height > 0;
}

bool gui_get_resize_hints(const clap_plugin_t* plugin, clap_gui_resize_hints_t* hints) {
    if (!hints)
        return false;
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!legacy_gui(*p).bridge)
        return false;
    const auto& size_hints = legacy_gui(*p).bridge->size_hints();
    if (size_hints.preferred_width == 0 || size_hints.preferred_height == 0) {
        return false;
    }
    hints->can_resize_horizontally = true;
    hints->can_resize_vertically = true;
    // preserve_aspect_ratio tracks the resize contract: a resizable editor with
    // aspect_ratio==0 drags freely (no lock); otherwise the aspect is held.
    const bool resizable = size_hints.min_width > 0 && size_hints.min_height > 0;
    const bool free_resize = resizable && size_hints.aspect_ratio <= 0.0;
    hints->preserve_aspect_ratio = !free_resize;
    hints->aspect_ratio_width = host_width(legacy_gui(*p), size_hints.preferred_width);
    hints->aspect_ratio_height = host_height(legacy_gui(*p), size_hints.preferred_height);
    return true;
}

bool gui_adjust_size(const clap_plugin_t* plugin, uint32_t* width, uint32_t* height) {
    if (!width || !height || *width == 0 || *height == 0)
        return false;
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!legacy_gui(*p).bridge)
        return false;
    const auto& size_hints = legacy_gui(*p).bridge->size_hints();
    if (size_hints.preferred_width == 0 || size_hints.preferred_height == 0) {
        return false;
    }
    auto& state = legacy_gui(*p);
    *width = view_width(state, *width);
    *height = view_height(state, *height);
    // Free-resize contract: resizable (min>0) with aspect_ratio==0 means "any
    // ratio; drag freely within [min,max]". Clamp each axis independently, with NO
    // aspect snap, matching gui_get_resize_hints.preserve_aspect_ratio=false.
    const bool resizable = size_hints.min_width > 0 && size_hints.min_height > 0;
    const bool free_resize = resizable && size_hints.aspect_ratio <= 0.0;
    if (free_resize) {
        if (size_hints.min_width > 0 && *width < size_hints.min_width)
            *width = size_hints.min_width;
        if (size_hints.min_height > 0 && *height < size_hints.min_height)
            *height = size_hints.min_height;
        if (size_hints.max_width > 0 && *width > size_hints.max_width)
            *width = size_hints.max_width;
        if (size_hints.max_height > 0 && *height > size_hints.max_height)
            *height = size_hints.max_height;
        *width = host_width(state, *width);
        *height = host_height(state, *height);
        return true;
    }
    // Snap to the design aspect ratio, pick the largest box with the
    // design aspect that fits within the requested rectangle. Same shape
    // the standalone host's drag-to-resize lands on.
    const double design_aspect = static_cast<double>(size_hints.preferred_width) /
                                 static_cast<double>(size_hints.preferred_height);
    const double req_aspect = static_cast<double>(*width) / static_cast<double>(*height);
    if (req_aspect > design_aspect) {
        // Requested rect is too wide → shrink width to height * aspect.
        *width = static_cast<uint32_t>(static_cast<double>(*height) * design_aspect + 0.5);
    } else if (req_aspect < design_aspect) {
        // Requested rect is too tall → shrink height to width / aspect.
        *height = static_cast<uint32_t>(static_cast<double>(*width) / design_aspect + 0.5);
    }
    // Respect plugin min/max constraints when defined. A naive clamp
    // after the aspect snap would re-introduce off-aspect rects (e.g.
    // design 2:1, request (500,1000) snaps to (500,250); if min_height
    // is 400, a naive clamp gives (500,400), no longer 2:1). After
    // any clamp, re-snap by EXPANDING the other dimension to restore
    // the design aspect. The advertised preserve_aspect_ratio=true
    // contract MUST hold.
    auto resnap = [&]() {
        // Use whichever dimension expanded by the clamp; expand the
        // other to match the design aspect.
        const double aspect_now = static_cast<double>(*width) / static_cast<double>(*height);
        if (aspect_now > design_aspect) {
            *height = static_cast<uint32_t>(static_cast<double>(*width) / design_aspect + 0.5);
        } else if (aspect_now < design_aspect) {
            *width = static_cast<uint32_t>(static_cast<double>(*height) * design_aspect + 0.5);
        }
    };
    if (size_hints.min_width > 0 && *width < size_hints.min_width) {
        *width = size_hints.min_width;
        resnap();
    }
    if (size_hints.min_height > 0 && *height < size_hints.min_height) {
        *height = size_hints.min_height;
        resnap();
    }
    if (size_hints.max_width > 0 && *width > size_hints.max_width) {
        *width = size_hints.max_width;
        resnap();
    }
    if (size_hints.max_height > 0 && *height > size_hints.max_height) {
        *height = size_hints.max_height;
        resnap();
    }
    *width = host_width(state, *width);
    *height = host_height(state, *height);
    return true;
}

bool gui_set_size(const clap_plugin_t* plugin, uint32_t width, uint32_t height) {
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!p)
        return false;
    auto& state = legacy_gui(*p);
    width = view_width(state, width);
    height = view_height(state, height);
    if (legacy_gui(*p).bridge)
        legacy_gui(*p).bridge->resize(width, height);
    if (legacy_gui(*p).editor_host) {
        legacy_gui(*p).editor_host->set_size(width, height);
        if (legacy_gui(*p).fill)
            legacy_gui(*p).fill->set_host_size(width, height, width, height);
        return true;
    }
    return false;
}

bool gui_set_parent(const clap_plugin_t* plugin, const clap_window_t* window) {
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!legacy_gui(*p).editor_host)
        return false;

    // A reparent is a lifecycle boundary. Stop any queued timer before
    // attaching the new native parent; the callback checks attachment again,
    // but unregistering here avoids keeping a hidden editor alive between
    // parent transactions.
    stop_native_gui_timer(*p);
    legacy_gui(*p).editor_parent_attached = false;

    bool attached = false;
#ifdef __APPLE__
    if (strcmp(window->api, CLAP_WINDOW_API_COCOA) == 0) {
        attached = legacy_gui(*p).editor_host->try_attach_to_parent(window->cocoa);
    }
#elif defined(_WIN32)
    if (strcmp(window->api, CLAP_WINDOW_API_WIN32) == 0) {
        attached = legacy_gui(*p).editor_host->try_attach_to_parent(window->win32);
    }
#elif defined(__linux__)
    if (strcmp(window->api, CLAP_WINDOW_API_X11) == 0) {
        attached =
            legacy_gui(*p).editor_host->try_attach_to_parent(reinterpret_cast<void*>(window->x11));
    }
#endif
    if (attached && legacy_gui(*p).bridge) {
        legacy_gui(*p).editor_parent_attached = true;
        // CLAP states sizes through set_size.
        legacy_gui(*p).fill =
            platform::fill_superview_on_resize(legacy_gui(*p).editor_host->native_handle());
        legacy_gui(*p).bridge->notify_attached();
        // Content-first: the first frame the host composites is the mounted
        // document (ViewBridge::prepare_first_frame()).
        legacy_gui(*p).bridge->prepare_first_frame(*legacy_gui(*p).editor_host);
#if defined(__linux__)
        // CLAP normally calls show() after set_parent(), but tolerate hosts
        // that make the calls in the opposite order without leaving a visible
        // editor permanently unscheduled.
        if (legacy_gui(*p).editor_visible)
            start_native_gui_timer(*p);
#endif
    }
    return attached;
}

bool gui_set_transient(const clap_plugin_t*, const clap_window_t*) {
    return false; // No floating window support
}

void gui_suggest_title(const clap_plugin_t*, const char*) {
    // No-op for embedded windows
}

bool gui_show(const clap_plugin_t* plugin) {
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (legacy_gui(*p).editor_host) {
        legacy_gui(*p).editor_visible = true;
#if defined(__linux__)
        start_native_gui_timer(*p);
#endif
        legacy_gui(*p).editor_host->repaint();
        return true;
    }
    return false;
}

bool gui_hide(const clap_plugin_t* plugin) {
    auto* p = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    legacy_gui(*p).editor_visible = false;
#if defined(__linux__)
    stop_native_gui_timer(*p);
#endif
    // A hidden editor keeps its host and surfaces for gui_show, but nothing it
    // is not drawing should keep holding GPU memory meanwhile.
    if (legacy_gui(*p).editor_host)
        legacy_gui(*p).editor_host->release_gpu_caches();
    return true;
}

static constexpr clap_plugin_gui_t gui_ext = {
    .is_api_supported = gui_is_api_supported,
    .get_preferred_api = gui_get_preferred_api,
    .create = gui_create,
    .destroy = gui_destroy,
    .set_scale = gui_set_scale,
    .get_size = gui_get_size,
    .can_resize = gui_can_resize,
    .get_resize_hints = gui_get_resize_hints,
    .adjust_size = gui_adjust_size,
    .set_size = gui_set_size,
    .set_parent = gui_set_parent,
    .set_transient = gui_set_transient,
    .suggest_title = gui_suggest_title,
    .show = gui_show,
    .hide = gui_hide,
};

} // namespace pulp::format::clap_generic

namespace pulp::format::clap_adapter {

const clap_plugin_gui_t* legacy_gui_extension() {
    return &clap_generic::gui_ext;
}

const clap_plugin_timer_support_t* legacy_timer_extension() {
#if defined(__linux__)
    return &clap_generic::native_timer_ext;
#else
    return nullptr;
#endif
}

} // namespace pulp::format::clap_adapter

#endif // PULP_CLAP_GUI
