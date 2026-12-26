// SPDX-License-Identifier: MIT
// Hermetic CLAP factory; filename selects deliberate ABI/identity faults.
#include <clap/clap.h>
#include <algorithm>
#include <cstring>
#include <string>

namespace {
std::string mode;
const char* features[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_ANALYZER, nullptr};
const char* instrument_features[] = {CLAP_PLUGIN_FEATURE_INSTRUMENT, nullptr};
const clap_plugin_descriptor_t first{CLAP_VERSION_INIT,
                                     "org.pulp.identity.first",
                                     "Same name",
                                     "Pulp",
                                     "",
                                     "",
                                     "",
                                     "1.0",
                                     "Identity fixture",
                                     features};
const clap_plugin_descriptor_t second{
    CLAP_VERSION_INIT,  "org.pulp.identity.second", "Same name", "Pulp", "", "", "", "1.0",
    "Identity fixture", instrument_features};
clap_plugin_descriptor_t faulty;
bool CLAP_ABI init_entry(const char* path) {
    mode = path;
    return true;
}
void CLAP_ABI deinit_entry() {}
uint32_t CLAP_ABI count(const clap_plugin_factory_t*) {
    return mode.find("capped") != std::string::npos ? 1025 : 2;
}
const clap_plugin_descriptor_t* CLAP_ABI descriptor(const clap_plugin_factory_t*, uint32_t index) {
    if (index == 0)
        return &first;
    if (mode.find("hole") != std::string::npos)
        return nullptr;
    if (mode.find("duplicate") != std::string::npos)
        return &first;
    faulty = second;
    if (mode.find("null") != std::string::npos)
        faulty.id = nullptr;
    if (mode.find("empty") != std::string::npos)
        faulty.id = "";
    if (mode.find("invalid") != std::string::npos)
        faulty.id = "org.pulp.\xc0\xaf";
    return &faulty;
}
bool CLAP_ABI init_plugin(const clap_plugin_t*) {
    return mode.find("initfail") == std::string::npos;
}
void CLAP_ABI destroy(const clap_plugin_t* plugin) {
    delete plugin;
}
uint32_t CLAP_ABI audio_count(const clap_plugin_t* plugin, bool input) {
    if (input) {
        if (mode.find("emptybus") != std::string::npos)
            return 1;
        return plugin->desc == &second ? 0 : 2;
    }
    return 1;
}
bool CLAP_ABI audio_get(const clap_plugin_t* plugin, uint32_t index, bool input,
                        clap_audio_port_info_t* port) {
    if (!port || index >= audio_count(plugin, input))
        return false;
    *port = {};
    port->id = index;
    port->flags = index == 0 ? CLAP_AUDIO_PORT_IS_MAIN : 0;
    port->channel_count =
        mode.find("badports") != std::string::npos ? UINT32_MAX : (plugin->desc == &second ? 2 : 1);
    if (input && mode.find("emptybus") != std::string::npos)
        port->channel_count = 0;
    return true;
}
uint32_t CLAP_ABI note_count(const clap_plugin_t* plugin, bool input) {
    return plugin->desc == &second && (input || mode.find("midi2") != std::string::npos) ? 1 : 0;
}
bool CLAP_ABI note_get(const clap_plugin_t* plugin, uint32_t index, bool input,
                       clap_note_port_info_t* port) {
    if (!port || index >= note_count(plugin, input) || mode.find("badports") != std::string::npos)
        return false;
    *port = {};
    port->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
    port->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;
    if (mode.find("midi2") != std::string::npos)
        port->supported_dialects = port->preferred_dialect = CLAP_NOTE_DIALECT_MIDI2;
    return true;
}
const void* CLAP_ABI extension(const clap_plugin_t*, const char* id) {
    if (mode.find("noports") != std::string::npos)
        return nullptr;
    static const clap_plugin_audio_ports_t audio{audio_count, audio_get};
    static const clap_plugin_note_ports_t notes{note_count, note_get};
    if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0)
        return &audio;
    if (std::strcmp(id, CLAP_EXT_NOTE_PORTS) == 0)
        return &notes;
    return nullptr;
}
bool CLAP_ABI activate(const clap_plugin_t*, double, uint32_t, uint32_t) {
    return true;
}
void CLAP_ABI deactivate(const clap_plugin_t*) {}
bool CLAP_ABI start_processing(const clap_plugin_t*) {
    return true;
}
void CLAP_ABI stop_processing(const clap_plugin_t*) {}

clap_process_status CLAP_ABI process(const clap_plugin_t*, const clap_process_t* block) {
    if (block->audio_inputs_count != 0 || block->audio_outputs_count != 1 ||
        block->audio_outputs[0].channel_count != 2 || !block->audio_outputs[0].data32)
        return CLAP_PROCESS_ERROR;
    auto** channels = block->audio_outputs[0].data32;
    for (unsigned c = 0; c < 2; ++c)
        std::fill_n(channels[c], block->frames_count, 0.0f);
    const auto* events = block->in_events;
    for (uint32_t i = 0; i < events->size(events); ++i) {
        const auto* event = events->get(events, i);
        if (event->space_id != CLAP_CORE_EVENT_SPACE_ID || event->type != CLAP_EVENT_MIDI ||
            event->time >= block->frames_count)
            continue;
        const auto* midi = reinterpret_cast<const clap_event_midi_t*>(event);
        if ((midi->data[0] & 0xf0) == 0x90 && midi->data[2] != 0)
            channels[0][event->time] = channels[1][event->time] = 0.5f;
    }
    return CLAP_PROCESS_CONTINUE;
}

const clap_plugin_t* CLAP_ABI create(const clap_plugin_factory_t*, const clap_host_t*,
                                     const char* id) {
    if (mode.find("createfail") != std::string::npos)
        return nullptr;
    auto* plugin = new clap_plugin_t{};
    plugin->desc = std::strcmp(id, second.id) == 0 ? &second : &first;
    if (mode.find("mismatch") != std::string::npos)
        plugin->desc = &first;
    plugin->init = init_plugin;
    plugin->destroy = destroy;
    plugin->get_extension = extension;
    plugin->activate = activate;
    plugin->deactivate = deactivate;
    plugin->start_processing = start_processing;
    plugin->stop_processing = stop_processing;
    plugin->process = process;
    return plugin;
}
const clap_plugin_factory_t factory{count, descriptor, create};
const void* CLAP_ABI get_factory(const char* id) {
    return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr;
}
} // namespace
extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{CLAP_VERSION_INIT, init_entry,
                                                            deinit_entry, get_factory};
