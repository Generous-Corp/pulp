#pragma once

// Generic CLAP entry point generator
// Plugin developers include this and call PULP_CLAP_PLUGIN() with their factory function.
// All CLAP boilerplate (factory, extensions, entry point) is generated automatically.
//
// Usage (in one .cpp file per plugin):
//   #include "my_processor.hpp"
//   #include <pulp/format/clap_entry.hpp>
//   PULP_CLAP_PLUGIN(my_namespace::create_my_processor)

#include <pulp/format/processor.hpp>
#include <pulp/format/detail/editor_environment.hpp>
#include <pulp/format/detail/locale_independent_float.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/format/parameter_text.hpp>
#include <pulp/format/param_group_projection.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/format/clap_adapter.hpp>
// A WebCLAP module has no native window to embed an editor in, and its
// curated source list (PulpWclap.cmake) carries no editor-host contract.
#if !(defined(PULP_WCLAP) && PULP_WCLAP)
#define PULP_CLAP_CONTRACT_GUI 1
#include <pulp/format/clap_contract_gui.hpp>
#if defined(PULP_EDITOR_AUTOMATION_EXTENSION)
#include <pulp/format/clap_editor_automation.hpp>
#endif
#endif
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/system.hpp>
#include <clap/clap.h>
#include <clap/ext/audio-ports-config.h>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <chrono>
#include <string>
#include <string_view>

#if defined(PULP_CLAP_GUI) && PULP_CLAP_GUI
// The GUI extension of the create_view() editor path, for a processor with no
// editor factory. pulp-format compiles the definitions with the view layer at
// the end of clap_adapter.cpp, so this header names no view, canvas or render
// type. A processor with an editor factory gets the contract GUI instead.
namespace pulp::format::clap_adapter {
/// The GUI extension for a processor's create_view() editor.
const clap_plugin_gui_t* legacy_gui_extension();
/// The timer-support extension that drives that editor's frames from the
/// host's UI-thread timer. Linux only: elsewhere this returns null.
const clap_plugin_timer_support_t* legacy_timer_extension();
} // namespace pulp::format::clap_adapter
#endif

// Internal implementation — do not call directly
namespace pulp::format::clap_generic {

// Per-plugin record. One CLAP binary can host many plugins (a bundle); the
// single-plugin macro registers exactly one. Only the factory is stored at
// static init — the descriptor (which requires CALLING the factory to build a
// Processor) is filled lazily in init_record(), invoked from entry_init(), the
// host's module-load callback. Constructing a Processor during C++ static
// initialization is unsafe (std::string/global order), so this deferral is
// load-bearing, not cosmetic.
struct ClapPluginRecord {
    ProcessorFactory factory = nullptr;
    // Optional: returns the plug-in's descriptor without building a Processor.
    // When set, entry_init() answers descriptor queries from it and no
    // Processor is constructed until create_plugin()/init.
    PluginDescriptor (*static_descriptor)() = nullptr;
    PluginDescriptor desc{};
    clap_plugin_descriptor_t clap_desc{};
    const char* features[4] = {};
    bool initialized = false;
    // Bundle records publish themselves to the shared keyed registry (for
    // cross-format enumeration + per-plugin editor-asset lookup). The
    // legacy single-plugin PULP_CLAP_PLUGIN path leaves the keyed table
    // empty — matching AU/VST3, where only the bundle macros register keyed
    // entries — so single-plugin binaries keep their documented contract.
    bool publish_keyed = false;
};

// Fixed-capacity storage — no heap, static-init safe. A combined bundle
// registers one record per plugin; 64 is far above any real CLAP suite.
inline constexpr uint32_t kMaxClapPlugins = 64;
inline ClapPluginRecord g_clap_records[kMaxClapPlugins];
inline uint32_t g_clap_record_count = 0;

// Deduplicated view over the initialized records — the addressable plugin set
// the CLAP factory advertises. Built by init_all_records(); a record whose id
// collides with an earlier one (developer error in a bundle) is excluded so the
// host never sees an advertised-but-unreachable plugin (create_plugin resolves
// an id to the FIRST matching record, so only that one is addressable).
inline ClapPluginRecord* g_clap_index[kMaxClapPlugins] = {};
inline uint32_t g_clap_index_count = 0;

// Static-init-safe: stores the factory only, never calls it. `publish_keyed`
// records also register into the shared keyed registry at init time.
inline void register_clap_record(ProcessorFactory factory, bool publish_keyed,
                                 PluginDescriptor (*static_descriptor)() = nullptr) {
    if (g_clap_record_count >= kMaxClapPlugins) return;
    auto& rec = g_clap_records[g_clap_record_count++];
    rec.factory = factory;
    rec.static_descriptor = static_descriptor;
    rec.publish_keyed = publish_keyed;
}

// Deferred descriptor build (NOT at static init). Idempotent.
inline void init_record(ClapPluginRecord& rec) {
    if (rec.initialized || !rec.factory) return;
    if (rec.static_descriptor) {
        // Scan path: no Processor is built just to describe the plug-in.
        rec.desc = rec.static_descriptor();
    } else {
        auto proc = rec.factory();
        if (!proc)
            return;
        // A throwaway processor built only to read its descriptor during a
        // scan. It is never hosted, so it gets an offline-tool context without
        // host detection.
        RuntimeContext probe;
#if defined(PULP_WCLAP) && PULP_WCLAP
        probe.format = WrapperFormat::webclap;
#else
        probe.format = WrapperFormat::clap;
#endif
        probe.embedding = Embedding::offline_tool;
        proc->set_runtime_context(std::move(probe));
        rec.desc = proc->descriptor();
    }

    switch (rec.desc.category) {
        case PluginCategory::Effect:
            rec.features[0] = CLAP_PLUGIN_FEATURE_AUDIO_EFFECT;
            break;
        case PluginCategory::Instrument:
            rec.features[0] = CLAP_PLUGIN_FEATURE_INSTRUMENT;
            break;
        case PluginCategory::MidiEffect:
            rec.features[0] = CLAP_PLUGIN_FEATURE_NOTE_EFFECT;
            break;
    }
    rec.features[1] = nullptr;

    // c_str() views into rec.desc, which lives in the stable g_clap_records
    // array for the process lifetime — so these pointers stay valid.
    rec.clap_desc = {
        .clap_version = CLAP_VERSION,
        .id = rec.desc.bundle_id.c_str(),
        .name = rec.desc.name.c_str(),
        .vendor = rec.desc.manufacturer.c_str(),
        .url = "",
        .manual_url = "",
        .support_url = "",
        .version = rec.desc.version.c_str(),
        .description = "",
        .features = rec.features,
    };

    rec.initialized = true;
}

inline void init_all_records() {
    g_clap_index_count = 0;
    for (uint32_t i = 0; i < g_clap_record_count; ++i) {
        auto& rec = g_clap_records[i];
        init_record(rec);
        if (!rec.initialized) continue;  // factory returned null

        // Exclude a duplicate id: the host must not be handed an advertised
        // descriptor it cannot instantiate (create_plugin resolves to the
        // first record with that id). First writer wins; later dupes drop.
        bool dupe = false;
        for (uint32_t j = 0; j < g_clap_index_count; ++j) {
            if (std::strcmp(g_clap_index[j]->clap_desc.id, rec.clap_desc.id) == 0) {
                dupe = true;
                break;
            }
        }
        if (dupe) continue;
        g_clap_index[g_clap_index_count++] = &rec;

        // Publish to the shared keyed registry only AFTER dedup, so a duplicate
        // id never lands an unreachable second entry in registered_plugins().
        // Bundle records only — the legacy single-plugin path leaves it empty
        // (see publish_keyed). Guard on find_plugin so publication is idempotent:
        // a matched re-init won't double-publish, and in a combined AU+VST3+CLAP
        // bundle the one logical plugin (shared bundle_id across formats) keeps a
        // single keyed entry for editor-asset lookup. AU codes are 0 for CLAP.
        if (rec.publish_keyed && find_plugin(rec.clap_desc.id) == nullptr) {
            register_plugin(PluginRegistration{
                .id = rec.clap_desc.id,
                .factory = rec.factory,
            });
        }
    }
}

// Test-only: clear all records back to empty. Registration is meant to happen
// once at static init and never be torn down; this exists so a test can swap the
// binary's plugin set deterministically. NOT for production use.
inline void reset_clap_records_for_testing() {
    for (uint32_t i = 0; i < g_clap_record_count; ++i) {
        g_clap_records[i] = ClapPluginRecord{};
    }
    g_clap_record_count = 0;
    for (uint32_t i = 0; i < g_clap_index_count; ++i) g_clap_index[i] = nullptr;
    g_clap_index_count = 0;
}

// Find a record by CLAP id (bundle_id). Null if unknown or not yet initialized.
inline ClapPluginRecord* find_clap_record(const char* id) {
    if (!id) return nullptr;
    for (uint32_t i = 0; i < g_clap_record_count; ++i) {
        if (g_clap_records[i].initialized &&
            strcmp(g_clap_records[i].clap_desc.id, id) == 0) {
            return &g_clap_records[i];
        }
    }
    return nullptr;
}

// ── Audio ports extension (multi-bus) ──────────────────────────────────
inline uint32_t audio_ports_count(const clap_plugin_t* plugin, bool is_input) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    auto desc = self->processor ? self->processor->descriptor()
                                : self->descriptor_snapshot;
    return static_cast<uint32_t>(is_input ? desc.input_buses.size() : desc.output_buses.size());
}

inline bool audio_ports_get(const clap_plugin_t* plugin, uint32_t index, bool is_input,
                            clap_audio_port_info_t* info) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    auto desc = self->processor ? self->processor->descriptor()
                                : self->descriptor_snapshot;
    auto& buses = is_input ? desc.input_buses : desc.output_buses;

    if (index >= buses.size()) return false;
    auto& bus = buses[index];

    int channel_count = bus.default_channels;
    if (!desc.supported_bus_layouts.empty()) {
        const auto selected = std::min<std::size_t>(
            self->selected_bus_layout, desc.supported_bus_layouts.size() - 1);
        const auto& layout = desc.supported_bus_layouts[selected];
        const auto& widths = is_input ? layout.inputs : layout.outputs;
        if (index < widths.size()) channel_count = widths[index];
    }

    info->id = static_cast<clap_id>((is_input ? 0 : 100) + index);
    runtime::copy_c_string(info->name, bus.name);
    info->channel_count = static_cast<uint32_t>(std::max(0, channel_count));
    // Every Pulp port accepts 64-bit buffers: clap_process() converts f64 at
    // the adapter boundary for f32-internal processors and dispatches
    // process_f64() natively when the descriptor opts in — the same posture as
    // the VST3 adapter's unconditional canProcessSampleSize(kSample64). A host
    // only offers data64 to ports carrying SUPPORTS_64BITS, so without this
    // flag the whole f64 path is unreachable from spec-compliant hosts.
    // PREFERS_64BITS is advertised only when the processor is natively
    // double-precision (supports_f64_audio) — for boundary-converted plugins a
    // 64-bit stream buys nothing, so the host shouldn't be nudged toward it.
    // REQUIRES_COMMON_SAMPLE_SIZE is deliberately NOT set: clap_process()
    // handles mixed 32/64 buses by demoting the block to the f32 path.
    info->flags = (index == 0) ? CLAP_AUDIO_PORT_IS_MAIN : 0;
    info->flags |= CLAP_AUDIO_PORT_SUPPORTS_64BITS;
    if (desc.effective_capabilities().supports_f64_audio) {
        info->flags |= CLAP_AUDIO_PORT_PREFERS_64BITS;
    }
    info->port_type = channel_count == 1 ? CLAP_PORT_MONO
                    : channel_count == 2 ? CLAP_PORT_STEREO : nullptr;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

inline const clap_plugin_audio_ports_t audio_ports_ext = {
    .count = audio_ports_count, .get = audio_ports_get,
};

inline uint32_t audio_ports_config_count(const clap_plugin_t* plugin) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!self || !self->processor) return 0;
    return static_cast<uint32_t>(
        self->processor->descriptor().supported_bus_layouts.size());
}

inline bool audio_ports_config_get(const clap_plugin_t* plugin, uint32_t index,
                                   clap_audio_ports_config_t* config) {
    if (!config) return false;
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!self || !self->processor) return false;
    const auto desc = self->processor->descriptor();
    if (index >= desc.supported_bus_layouts.size()) return false;
    const auto& layout = desc.supported_bus_layouts[index];
    std::memset(config, 0, sizeof(*config));
    config->id = index;
    runtime::copy_c_string(config->name,
        layout.name.empty() ? std::string("Layout ") + std::to_string(index + 1)
                            : layout.name);
    config->input_port_count = static_cast<uint32_t>(layout.inputs.size());
    config->output_port_count = static_cast<uint32_t>(layout.outputs.size());
    config->has_main_input = !layout.inputs.empty() && layout.inputs.front() > 0;
    config->main_input_channel_count = config->has_main_input
        ? static_cast<uint32_t>(layout.inputs.front()) : 0;
    config->main_input_port_type = layout.inputs.empty() ? nullptr
        : layout.inputs.front() == 1 ? CLAP_PORT_MONO
        : layout.inputs.front() == 2 ? CLAP_PORT_STEREO : nullptr;
    config->has_main_output = !layout.outputs.empty() && layout.outputs.front() > 0;
    config->main_output_channel_count = config->has_main_output
        ? static_cast<uint32_t>(layout.outputs.front()) : 0;
    config->main_output_port_type = layout.outputs.empty() ? nullptr
        : layout.outputs.front() == 1 ? CLAP_PORT_MONO
        : layout.outputs.front() == 2 ? CLAP_PORT_STEREO : nullptr;
    return true;
}

inline bool audio_ports_config_select(const clap_plugin_t* plugin, clap_id config_id) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!self || !self->processor) return false;
    const auto desc = self->processor->descriptor();
    if (config_id >= desc.supported_bus_layouts.size()) return false;
    const auto& layout = desc.supported_bus_layouts[config_id];
    if (!self->processor->is_bus_layout_supported(
            {layout.inputs, layout.outputs})) return false;
    self->selected_bus_layout = config_id;
    return true;
}

inline const clap_plugin_audio_ports_config_t audio_ports_config_ext = {
    .count = audio_ports_config_count,
    .get = audio_ports_config_get,
    .select = audio_ports_config_select,
};

// ── State extension ────────────────────────────────────────────────────
inline bool state_save(const clap_plugin_t* plugin, const clap_ostream_t* stream) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!self || !self->processor) return false;
    const auto data = self->state_keeper.save(
        self->store, *self->processor, plugin_state_io::StoreLayout::processor_owned_when_declared);
    if (data.empty())
        return false; // too large to write; the host keeps what it has
    // CLAP's stream->write() is spec'd to return a short-write count on
    // success — callers MUST loop. Hosts (and clap-validator's
    // `state-reproducibility-flush` with a 23-byte write cap) exercise
    // this path. A single write() returning less than data.size() is
    // NOT an error; only negative or zero returns are.
    std::size_t written = 0;
    while (written < data.size()) {
        const auto n = stream->write(stream,
                                     data.data() + written,
                                     data.size() - written);
        if (n <= 0) return false;
        written += static_cast<std::size_t>(n);
    }
    return true;
}

inline bool state_load(const clap_plugin_t* plugin, const clap_istream_t* stream) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!self || !self->processor) return false;
    std::vector<uint8_t> data;
    uint8_t buf[4096];
    bool whole = true;
    while (true) {
        auto read = stream->read(stream, buf, sizeof(buf));
        if (read < 0)
            whole = false;
        if (read <= 0) break;
        data.insert(data.end(), buf, buf + read);
    }
    // Hosts may call state.load while the plug-in is active and rendering.
    // Acquiring the gate proves no audio callback is inside clap_process(),
    // which is the condition Processor::deserialize_plugin_state() is
    // documented to run under. Released before on_non_realtime_tick() so a
    // processor that reconciles derived state there cannot stall the audio
    // thread for the length of that work.
    bool ok = false;
    plugin_state_io::StateKeeper::Loading loading(self->state_keeper, self->store,
                                                  *self->processor);
    // Bytes cut short by a read error are not the host's state to apply or give back.
    if (!whole)
        loading.do_not_keep();
    if (!whole)
        return false;
    {
        auto restore_lock = self->state_restore_gate.lock_for_restore();
        ok = self->state_keeper.load(data, self->store, *self->processor, loading);
    }
    // state.load is a main-thread call. A restored state can name a different
    // derived source than the live one (SuperConvolver: a different impulse
    // response), and a worker-less processor — every wasm build — has no thread
    // to notice. Reconcile here or the audio thread renders the OLD state for
    // the rest of the session. Default no-op for processors that don't opt in.
    self->processor->on_non_realtime_tick();
    // CLAP hosts cache parameter values. A successful state restore changes
    // those values without emitting automation, so invalidate that cache.
    if (ok)
        self->rescan_parameters_on_main_thread(CLAP_PARAM_RESCAN_VALUES);
    // A host may begin rendering as soon as this call returns.
    if (ok && self->host)
        clap_adapter::request_latency_restart(*self);
    return ok;
}

inline const clap_plugin_state_t state_ext = { .save = state_save, .load = state_load };

// ── Params extension ───────────────────────────────────────────────────
inline uint32_t params_count(const clap_plugin_t* plugin) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    return static_cast<uint32_t>(self->store.param_count());
}

inline uint32_t params_flags(const state::ParamInfo& parameter) {
    uint32_t flags = 0;
    // Automation is opt-out: an ordinary parameter keeps the AUTOMATABLE flag
    // it has always carried, and only a parameter declared non-automatable (or
    // read-only, which cannot be host-written) withholds it.
    if (state::is_automatable_param(parameter))
        flags |= CLAP_PARAM_IS_AUTOMATABLE;
    if (state::is_hidden_param(parameter))
        flags |= CLAP_PARAM_IS_HIDDEN;
    if (state::is_read_only_param(parameter))
        flags |= CLAP_PARAM_IS_READONLY;
    const bool is_bypass = state::is_bypass_param(parameter);
    if (state::is_discrete_param(parameter) || is_bypass)
        flags |= CLAP_PARAM_IS_STEPPED;
    if (is_bypass) flags |= CLAP_PARAM_IS_BYPASS;
    // A host only sends CLAP_EVENT_PARAM_MOD to a parameter it was told is
    // modulatable, so the adapter's PARAM_MOD decode and
    // StateStore::get_modulated() are unreachable without this flag.
    if (state::is_modulatable_param(parameter))
        flags |= CLAP_PARAM_IS_MODULATABLE;
    return flags;
}

inline bool params_get_info(const clap_plugin_t* plugin, uint32_t index, clap_param_info_t* info) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    auto params = self->store.all_params();
    if (index >= params.size()) return false;
    auto& p = params[index];
    memset(info, 0, sizeof(*info));
    info->id = p.id;
    runtime::copy_c_string(info->name, self->store.parameter_display_name(p.id));
    const ParamGroupProjection groups(self->store.all_groups());
    if (const auto* group = groups.find(p.group_id))
        runtime::copy_c_string(info->module, group->path);
    info->min_value = p.range.min;
    info->max_value = p.range.max;
    info->default_value = p.range.default_value;
    info->flags = params_flags(p);
    return true;
}

inline bool params_get_value(const clap_plugin_t* plugin, clap_id param_id, double* value) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    *value = self->store.get_value(static_cast<state::ParamID>(param_id));
    return true;
}

inline bool params_value_to_text(const clap_plugin_t* plugin, clap_id param_id,
                                  double value, char* display, uint32_t size) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    auto* info = self->store.info(static_cast<state::ParamID>(param_id));
    if (!info) return false;
    const auto out = format_parameter_text(*info, static_cast<float>(value));
    if (out.empty()) return false;
    snprintf(display, size, "%s", out.c_str());
    return true;
}

inline bool params_text_to_value(const clap_plugin_t* plugin, clap_id param_id,
                                 const char* text, double* value) {
    if (!text) return false;

    if (!plugin) return false;
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    const auto* info = self->store.info(static_cast<state::ParamID>(param_id));
    if (!info) return false;
    const auto parsed = parse_parameter_text(*info, text);
    if (!parsed) return false;
    *value = *parsed;
    return true;
}

inline void params_flush(const clap_plugin_t* plugin, const clap_input_events_t* in,
                          const clap_output_events_t* out) {
    clap_adapter::clap_params_flush(plugin, in, out);
}

inline const clap_plugin_params_t params_ext = {
    .count = params_count, .get_info = params_get_info,
    .get_value = params_get_value, .value_to_text = params_value_to_text,
    .text_to_value = params_text_to_value, .flush = params_flush,
};

// ── Note ports extension (for instruments) ─────────────────────────────
inline uint32_t note_ports_count(const clap_plugin_t* plugin, bool is_input) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    const auto& desc = self->processor ? self->processor->descriptor()
                                       : self->descriptor_snapshot;
    if (is_input && desc.accepts_midi) return 1;
    if (!is_input && desc.produces_midi) return 1;
    return 0;
}

inline bool note_ports_get(const clap_plugin_t* plugin, uint32_t index, bool is_input,
                            clap_note_port_info_t* info) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    const auto& desc = self->processor ? self->processor->descriptor()
                                       : self->descriptor_snapshot;
    if (index != 0) return false;
    if (is_input && !desc.accepts_midi) return false;
    if (!is_input && !desc.produces_midi) return false;

    info->id = is_input ? 0 : 1;
    runtime::copy_c_string(info->name, is_input ? "Note In" : "Note Out");
    info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
    if (is_input) {
        // Input-only: these advertise what the adapter can *decode*. The
        // outbound path emits CLAP_EVENT_MIDI exclusively, so claiming them
        // on the output port would promise packets Pulp never sends.
        const auto caps = desc.effective_capabilities();
        if (caps.supports_mpe)
            info->supported_dialects |= CLAP_NOTE_DIALECT_MIDI_MPE;
        if (caps.supports_ump)
            info->supported_dialects |= CLAP_NOTE_DIALECT_MIDI2;
    }
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    return true;
}

inline const clap_plugin_note_ports_t note_ports_ext = {
    .count = note_ports_count, .get = note_ports_get,
};

// ── Voice info extension (for voice-based instruments) ─────────────────
inline uint32_t declared_voice_count(const clap_plugin_t* plugin) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    const auto& desc = self->processor ? self->processor->descriptor() : self->descriptor_snapshot;
    return desc.voice_count;
}

inline bool voice_info_get(const clap_plugin_t* plugin, clap_voice_info_t* info) {
    const uint32_t count = declared_voice_count(plugin);
    if (count == 0)
        return false;
    info->voice_count = count;
    info->voice_capacity = count;
    // Not CLAP_VOICE_INFO_SUPPORTS_OVERLAPPING_NOTES: that bit promises the
    // plugin separates overlapping notes by note_id, and the adapter lowers
    // CLAP note events to MIDI 1.0 keyed on channel + key, discarding note_id.
    info->flags = 0;
    return true;
}

inline const clap_plugin_voice_info_t voice_info_ext = {.get = voice_info_get};

// ── Latency extension ───────────────────────────────────────────────────
inline uint32_t latency_get(const clap_plugin_t* plugin) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (self->activated_latency)
        return static_cast<uint32_t>(*self->activated_latency);
    // Some hosts query before activation even though CLAP specifies a later
    // window. Keep the pre-activation estimate until the first snapshot.
    return self->processor ? static_cast<uint32_t>(reported_latency_samples(
                                 self->processor->latency_samples(), self->host_quirks))
                           : 0;
}

inline const clap_plugin_latency_t latency_ext = { .get = latency_get };

// ── Tail extension ──────────────────────────────────────────────────────
inline uint32_t tail_get(const clap_plugin_t* plugin) {
    auto* self = static_cast<clap_adapter::PulpClapPlugin*>(plugin->plugin_data);
    if (!self->processor) return 0;
    auto tail = self->processor->descriptor().tail_samples;
    if (tail < 0) return UINT32_MAX; // infinite tail
    return static_cast<uint32_t>(tail);
}

inline const clap_plugin_tail_t tail_ext = { .get = tail_get };

// ── Extension dispatch ─────────────────────────────────────────────────
inline const void* get_static_extension(const clap_plugin_t* plugin, const char* id) {
    if (!id) return nullptr;
    if (strcmp(id, CLAP_EXT_GUI) == 0) {
        // A processor with an editor factory opens its editor through the
        // editor-host contract; create_view() stays the path without one.
#if defined(PULP_CLAP_CONTRACT_GUI)
        if (const auto* contract = clap_adapter::contract_gui_extension(plugin))
            return contract;
#endif
#if defined(PULP_CLAP_GUI) && PULP_CLAP_GUI
        if (pulp::format::detail::editor_launch_blocked_by_environment()) return nullptr;
        return clap_adapter::legacy_gui_extension();
#else
        return nullptr;
#endif
    }
#if defined(PULP_CLAP_CONTRACT_GUI) && defined(PULP_EDITOR_AUTOMATION_EXTENSION)
    // Test-automation seam, compiled in only when the plug-in opts in.
    if (strcmp(id, PULP_CLAP_EXT_EDITOR_AUTOMATION) == 0)
        return clap_adapter::editor_automation_extension();
    if (strcmp(id, PULP_CLAP_EXT_EDITOR_AUTOMATION_2) == 0)
        return clap_adapter::editor_automation_extension_2();
#endif
#if defined(PULP_CLAP_CONTRACT_GUI)
    if (strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0)
        if (const auto* contract = clap_adapter::contract_timer_extension(plugin))
            return contract;
#endif
#if defined(PULP_CLAP_CONTRACT_GUI)
    if (strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT) == 0)
        if (const auto* contract = clap_adapter::contract_posix_fd_extension(plugin))
            return contract;
#endif
#if defined(PULP_CLAP_GUI) && PULP_CLAP_GUI && defined(__linux__)
    if (strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0)
        return clap_adapter::legacy_timer_extension();
#endif
    if (strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) return &audio_ports_ext;
    if (strcmp(id, CLAP_EXT_AUDIO_PORTS_CONFIG) == 0)
        return audio_ports_config_count(plugin) > 0 ? &audio_ports_config_ext : nullptr;
    if (strcmp(id, CLAP_EXT_NOTE_PORTS) == 0) return &note_ports_ext;
    if (strcmp(id, CLAP_EXT_VOICE_INFO) == 0)
        return declared_voice_count(plugin) > 0 ? &voice_info_ext : nullptr;
    if (strcmp(id, CLAP_EXT_PARAMS) == 0) return &params_ext;
    if (strcmp(id, CLAP_EXT_STATE) == 0) return &state_ext;
    if (strcmp(id, CLAP_EXT_LATENCY) == 0) return &latency_ext;
    if (strcmp(id, CLAP_EXT_TAIL) == 0) return &tail_ext;
    return nullptr;
}

inline const void* get_extension(const clap_plugin_t* plugin, const char* id) {
    if (const void* ext = get_static_extension(plugin, id)) {
        return ext;
    }
    return clap_adapter::clap_get_extension(plugin, id);
}

// ── Plugin creation ────────────────────────────────────────────────────
inline const clap_plugin_t* create_plugin(const clap_plugin_factory_t*,
                                           const clap_host_t* host,
                                           const char* plugin_id) {
    // Resolve which of the binary's plugins the host asked for. In a
    // single-plugin binary there is exactly one record; in a bundle, match by id.
    ClapPluginRecord* rec = find_clap_record(plugin_id);
    if (!rec) return nullptr;

    auto* instance = new clap_adapter::PulpClapPlugin();
    instance->factory = rec->factory;
    // Cache this plugin's descriptor so pre-init extension queries (audio/note
    // ports) resolve per-plugin metadata without a shared global.
    instance->descriptor_snapshot = rec->desc;
    instance->descriptor_is_static = rec->static_descriptor != nullptr;
    // Keep the host pointer so clap_on_main_thread() can republish
    // latency / tail changes the processor flagged.
    instance->host = host;
    instance->plugin = {
        .desc = &rec->clap_desc,
        .plugin_data = instance,
        .init = clap_adapter::clap_init,
        .destroy = clap_adapter::clap_destroy,
        .activate = clap_adapter::clap_activate,
        .deactivate = clap_adapter::clap_deactivate,
        .start_processing = clap_adapter::clap_start_processing,
        .stop_processing = clap_adapter::clap_stop_processing,
        .reset = clap_adapter::clap_reset,
        .process = clap_adapter::clap_process,
        .get_extension = get_extension,
        .on_main_thread = clap_adapter::clap_on_main_thread,
    };
    return &instance->plugin;
}

// Enumerate over the deduplicated index (built in init_all_records) so the host
// only ever sees addressable, uniquely-identified plugins — never a failed-init
// hole or an advertised-but-unreachable duplicate id.
inline uint32_t get_plugin_count(const clap_plugin_factory_t*) {
    return g_clap_index_count;
}
inline const clap_plugin_descriptor_t* get_plugin_descriptor(const clap_plugin_factory_t*, uint32_t i) {
    if (i >= g_clap_index_count) return nullptr;
    return &g_clap_index[i]->clap_desc;
}

inline const clap_plugin_factory_t plugin_factory = {
    .get_plugin_count = get_plugin_count,
    .get_plugin_descriptor = get_plugin_descriptor,
    .create_plugin = create_plugin,
};

inline bool entry_init(const char*) {
    // Build every registered plugin's descriptor here — the host's module-load
    // callback, safely after C++ static initialization — never at static init.
    init_all_records();
    return true;
}
// CLAP's init/deinit are nestable and matched, and { return true; } / {} pairs
// are explicitly sanctioned by the entry contract. Our records are an immutable,
// bounded (kMaxClapPlugins) module-lifetime cache: init_record() is idempotent,
// so a re-init after a matched deinit reuses identical descriptors, and the
// storage does not grow per cycle. Final DSO unload reclaims it. This mirrors the
// AU/VST3 registrars, which run at static init and never unregister. Nothing to
// release here — and doing so would be actively wrong, since a record's clap_desc
// backs any clap_plugin_t the host has not yet destroyed.
inline void entry_deinit() {}
inline const void* entry_get_factory(const char* factory_id) {
    if (strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID) == 0) return &plugin_factory;
    return nullptr;
}

} // namespace pulp::format::clap_generic

// ── Public macros ──────────────────────────────────────────────────────

// The one CLAP module entry symbol. Exactly ONE per binary — the single-plugin
// macro emits it for you; a bundle emits it once via PULP_CLAP_BUNDLE_ENTRY().
#define PULP_CLAP_BUNDLE_ENTRY() \
    extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = { \
        .clap_version = CLAP_VERSION, \
        .init = pulp::format::clap_generic::entry_init, \
        .deinit = pulp::format::clap_generic::entry_deinit, \
        .get_factory = pulp::format::clap_generic::entry_get_factory, \
    };

// Register one plugin in a multi-plugin CLAP bundle. Repeat once per plugin,
// each with a distinct `Ident` token (used only to name the registrar). The
// factory is stored at static init; its descriptor is built later in
// entry_init() (never at static init). Pair N of these with ONE
// PULP_CLAP_BUNDLE_ENTRY(). Bundles do NOT set the legacy global factory slot —
// each plugin is resolved by id at create_plugin().
#define PULP_CLAP_BUNDLE_PLUGIN(Ident, factory_fn) \
    namespace { \
        struct Ident##_ClapRegistrar { \
            Ident##_ClapRegistrar() { \
                pulp::format::clap_generic::register_clap_record(factory_fn, \
                                                                 /*publish_keyed=*/true); \
            } \
        } Ident##_clap_registrar_; \
    }

// Same as PULP_CLAP_BUNDLE_PLUGIN, with `descriptor_fn` (a `PluginDescriptor()`
// callable) answering descriptor queries so a host scan builds no Processor.
// descriptor_fn must return exactly what the Processor's descriptor() returns.
#define PULP_CLAP_BUNDLE_PLUGIN_WITH_DESCRIPTOR(Ident, factory_fn, descriptor_fn)                  \
    namespace {                                                                                    \
    struct Ident##_ClapRegistrar {                                                                 \
        Ident##_ClapRegistrar() {                                                                  \
            pulp::format::clap_generic::register_clap_record(factory_fn, /*publish_keyed=*/true,   \
                                                             descriptor_fn);                       \
        }                                                                                          \
    } Ident##_clap_registrar_;                                                                     \
    }

// Single-plugin form of the above: the module's load and the host's descriptor
// reads construct no Processor; construction waits for create_plugin().
#define PULP_CLAP_PLUGIN_WITH_DESCRIPTOR(factory_fn, descriptor_fn)                                \
    namespace {                                                                                    \
    struct PulpClapInit {                                                                          \
        PulpClapInit() {                                                                           \
            pulp::format::clap_generic::register_clap_record(factory_fn, /*publish_keyed=*/false,  \
                                                             descriptor_fn);                       \
            pulp::format::register_plugin(factory_fn);                                             \
        }                                                                                          \
    } _pulp_clap_init;                                                                             \
    }                                                                                              \
    PULP_CLAP_BUNDLE_ENTRY()

// Place in ONE .cpp file per single-plugin CLAP bundle. Registers the one
// plugin, keeps the legacy global factory slot (single-plugin back-compat), and
// emits the module entry. Unchanged usage; descriptor build now happens in
// entry_init() rather than at static init, so no Processor is constructed during
// C++ static initialization.
#define PULP_CLAP_PLUGIN(factory_fn) \
    namespace { \
        struct PulpClapInit { \
            PulpClapInit() { \
                pulp::format::clap_generic::register_clap_record(factory_fn, \
                                                                 /*publish_keyed=*/false); \
                pulp::format::register_plugin(factory_fn); \
            } \
        } _pulp_clap_init; \
    } \
    PULP_CLAP_BUNDLE_ENTRY()
