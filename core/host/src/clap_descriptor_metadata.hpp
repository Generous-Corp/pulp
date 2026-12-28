// SPDX-License-Identifier: MIT
#pragma once

#include <clap/clap.h>
#include <pulp/host/scanner.hpp>
#include <string_view>

namespace pulp::host::detail {

// A bundle can select a different descriptor on fallback. Both the scanner and
// the loaded slot need the tags from that descriptor, never the old cache row.
inline void apply_clap_descriptor(PluginInfo& info, const clap_plugin_descriptor_t& desc) {
    info.description = desc.description ? desc.description : "";
    info.features.clear();
    info.category.clear();
    info.is_instrument = false;
    info.is_effect = true;
    bool analyzer = false;
    bool effect = false;
    if (desc.features) {
        for (const char* const* f = desc.features; *f; ++f) {
            const std::string_view tag(*f);
            info.features.emplace_back(tag);
            if (tag == CLAP_PLUGIN_FEATURE_INSTRUMENT) {
                info.category = "Instrument";
                info.is_instrument = true;
                info.is_effect = false;
            } else if (tag == CLAP_PLUGIN_FEATURE_NOTE_EFFECT) {
                info.category = "MidiEffect";
                info.is_effect = true;
                info.is_instrument = false;
                info.supports_midi_in = true;
                info.supports_midi_out = true;
            } else if (tag == CLAP_PLUGIN_FEATURE_ANALYZER) {
                analyzer = true;
            } else if (tag == CLAP_PLUGIN_FEATURE_AUDIO_EFFECT) {
                effect = true;
            }
        }
    }
    // The narrower analyzer tag wins over audio-effect in either order.
    if (info.category.empty()) {
        if (analyzer)
            info.category = "Analyzer";
        else if (effect)
            info.category = "Fx";
    }
}

} // namespace pulp::host::detail
