#include <pulp/format/aax_model.hpp>

#include <pulp/state/store.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <sstream>

namespace pulp::format::aax {

namespace {

struct StemMapping {
    int channels;
    StemKind stem;
    const char* signature;
};

constexpr StemMapping kStemMappings[] = {
    {0, StemKind::none, "none"},
    {1, StemKind::mono, "mono"},
    {2, StemKind::stereo, "stereo"},
    {3, StemKind::lcr, "lcr"},
    {4, StemKind::quad, "quad"},
    {5, StemKind::surround_5_0, "5.0"},
    {6, StemKind::surround_5_1, "5.1"},
    {7, StemKind::surround_6_1, "6.1"},
    {8, StemKind::surround_7_1, "7.1"},
};

std::string truncate_copy(std::string value, std::size_t max_size) {
    if (value.size() <= max_size) {
        return value;
    }
    value.resize(max_size);
    return value;
}

std::string component_label(const PluginDescriptor& descriptor,
                            StemKind input_stem,
                            StemKind output_stem,
                            int sidechain_channels)
{
    std::ostringstream out;
    out << descriptor.name;
    out << " " << stem_signature(input_stem) << " -> " << stem_signature(output_stem);
    if (sidechain_channels > 0) {
        out << " + SC";
    }
    return out.str();
}

bool invalid_code(uint32_t code) {
    return code == 0;
}

} // namespace

uint32_t fourcc(std::string_view text) {
    if (text.size() != 4) {
        return 0;
    }

    return (static_cast<uint32_t>(static_cast<unsigned char>(text[0])) << 24)
         | (static_cast<uint32_t>(static_cast<unsigned char>(text[1])) << 16)
         | (static_cast<uint32_t>(static_cast<unsigned char>(text[2])) << 8)
         | static_cast<uint32_t>(static_cast<unsigned char>(text[3]));
}

std::string fourcc_string(uint32_t value) {
    std::string text(4, '\0');
    text[0] = static_cast<char>((value >> 24) & 0xff);
    text[1] = static_cast<char>((value >> 16) & 0xff);
    text[2] = static_cast<char>((value >> 8) & 0xff);
    text[3] = static_cast<char>(value & 0xff);
    return text;
}

std::string parameter_id_string(state::ParamID id) {
    std::array<char, 16> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "p%08X", id);
    return std::string(buffer.data());
}

uint32_t derive_native_plugin_id(uint32_t base_id, std::size_t variant_index) {
    if (variant_index == 0) {
        return base_id;
    }

    static constexpr std::string_view kSuffixes =
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

    auto text = fourcc_string(base_id);
    if (variant_index < kSuffixes.size()) {
        const char suffix = kSuffixes[variant_index];
        // Index zero keeps the original ID and never uses the generated '0'.
        text[3] = text[3] == suffix ? kSuffixes.front() : suffix;
        return fourcc(text);
    }

    return base_id ^ static_cast<uint32_t>(variant_index * 0x45d9f3bu);
}

int stem_channel_count(StemKind stem) {
    for (const auto& mapping : kStemMappings) {
        if (mapping.stem == stem) {
            return mapping.channels;
        }
    }
    return 0;
}

const char* stem_signature(StemKind stem) {
    for (const auto& mapping : kStemMappings) {
        if (mapping.stem == stem) {
            return mapping.signature;
        }
    }
    return "unknown";
}

StemKind stem_kind_for_channels(int channels) {
    for (const auto& mapping : kStemMappings) {
        if (mapping.channels == channels) {
            return mapping.stem;
        }
    }
    return StemKind::none;
}

DefinitionResult build_plugin_definition(ProcessorFactory factory, const PluginCodes& codes) {
    DefinitionResult result;

    if (!factory) {
        result.error = "AAX factory function is null";
        return result;
    }

    if (invalid_code(codes.manufacturer_id) || invalid_code(codes.product_id) || invalid_code(codes.native_id_base)) {
        result.error = "AAX plugin identifiers must be non-zero";
        return result;
    }

    // The store outlives the processor (declared first, destroyed last), so a
    // processor destructor that still touches state() never sees a dangling
    // store.
    pulp::state::StateStore store;
    auto processor = factory();
    if (!processor) {
        result.error = "AAX factory did not return a processor instance";
        return result;
    }

    // Wire a parameter store before asking the processor anything. Every other
    // format adapter binds a store and defines parameters before it reads
    // descriptor() or latency_samples(); a processor whose latency depends on a
    // parameter default reads state() here, and an unbound store would crash
    // the plug-in while Pro Tools (or the AAX validator) is still registering
    // it. Latency is therefore reported for the default parameter values.
    processor->set_runtime_context(make_runtime_context(WrapperFormat::aax, Embedding::plugin));
    processor->set_state_store(&store);
    processor->define_parameters(store);

    PluginDefinition definition;
    definition.codes = codes;
    definition.descriptor = processor->descriptor();
    definition.supports_midi_input = definition.descriptor.accepts_midi;
    definition.supports_midi_output = definition.descriptor.produces_midi;
    definition.uses_transport = true;
    definition.latency_samples = processor->latency_samples();

    if (definition.descriptor.output_buses.size() > 1) {
        result.error = "AAX currently supports exactly one output bus per Pulp plugin";
        return result;
    }

    if (definition.descriptor.output_buses.empty()) {
        result.error = "AAX requires at least one declared output bus";
        return result;
    }

    const auto& main_output_bus = definition.descriptor.output_buses.front();
    if (main_output_bus.optional) {
        result.error = "AAX does not support an optional main output bus";
        return result;
    }

    int main_input_channels = 0;
    int sidechain_channels = 0;

    if (definition.descriptor.input_buses.size() > 2) {
        result.error = "AAX currently supports one main input bus and one optional mono sidechain";
        return result;
    }

    if (!definition.descriptor.input_buses.empty()) {
        const auto& main_input_bus = definition.descriptor.input_buses.front();
        // An effect's main input is its signal path, so it cannot be optional.
        // An instrument that declares an optional input is a generator with an
        // input stem (a vocoder-style synth); AAX carries that as a regular
        // audio input on the SWGenerators component, so it is accepted.
        if (main_input_bus.optional &&
            definition.descriptor.category != PluginCategory::Instrument) {
            result.error = "AAX does not support an optional main input bus";
            return result;
        }
        main_input_channels = main_input_bus.default_channels;
    }

    if (definition.descriptor.input_buses.size() == 2) {
        const auto& sidechain_bus = definition.descriptor.input_buses[1];
        if (!sidechain_bus.optional) {
            result.error = "AAX secondary input bus must be optional to be treated as sidechain";
            return result;
        }
        if (sidechain_bus.default_channels != 1) {
            result.error = "AAX sidechain support is limited to a mono optional bus";
            return result;
        }
        sidechain_channels = sidechain_bus.default_channels;
        definition.supports_sidechain = true;
    }

    auto input_stem = stem_kind_for_channels(main_input_channels);
    auto output_stem = stem_kind_for_channels(main_output_bus.default_channels);

    if (main_input_channels > 0 && input_stem == StemKind::none) {
        result.error = "AAX does not support the requested main input channel count";
        return result;
    }

    if (main_output_bus.default_channels > 0 && output_stem == StemKind::none) {
        result.error = "AAX does not support the requested main output channel count";
        return result;
    }

    if (definition.descriptor.category == PluginCategory::Effect
        && main_input_channels == 0
        && main_output_bus.default_channels > 0)
    {
        result.error = "AAX effects require an audio input bus";
        return result;
    }

    if (definition.descriptor.category == PluginCategory::Instrument
        && !definition.descriptor.accepts_midi)
    {
        result.error = "AAX instruments must declare MIDI input support";
        return result;
    }

    if (definition.descriptor.category == PluginCategory::MidiEffect
        && !definition.descriptor.accepts_midi)
    {
        result.error = "AAX MIDI effects must declare MIDI input support";
        return result;
    }

    for (const auto& param : store.all_params()) {
        ParameterBinding binding;
        binding.info = param;
        binding.id = param.id;
        binding.aax_id = parameter_id_string(param.id);
        binding.name = truncate_copy(param.name.empty() ? binding.aax_id : param.name, 31);
        binding.unit = param.unit;
        binding.range = param.range;
        binding.to_string = param.to_string;
        binding.from_string = param.from_string;
        binding.discrete = state::is_discrete_param(param);

        if (binding.discrete) {
            binding.step_count = state::param_value_count(param);
        }

        definition.parameters.push_back(std::move(binding));
    }

    std::vector<BusLayoutConfiguration> layouts =
        definition.descriptor.supported_bus_layouts;
    if (layouts.empty()) {
        layouts.push_back({
            .inputs = definition.descriptor.input_buses.empty()
                ? std::vector<int>{}
                : (definition.descriptor.input_buses.size() == 1
                    ? std::vector<int>{main_input_channels}
                    : std::vector<int>{main_input_channels, sidechain_channels}),
            .outputs = {main_output_bus.default_channels},
            .name = "",
        });
    }

    for (std::size_t index = 0; index < layouts.size(); ++index) {
        const auto& layout = layouts[index];
        if (layout.inputs.size() != definition.descriptor.input_buses.size() ||
            layout.outputs.size() != definition.descriptor.output_buses.size()) {
            result.error = "AAX bus layout count does not match the declared bus topology";
            return result;
        }
        const int layout_main_in = layout.inputs.empty() ? 0 : layout.inputs.front();
        const int layout_sidechain = layout.inputs.size() > 1 ? layout.inputs[1] : 0;
        const int layout_main_out = layout.outputs.front();
        const auto layout_input_stem = stem_kind_for_channels(layout_main_in);
        const auto layout_output_stem = stem_kind_for_channels(layout_main_out);
        if ((layout_main_in > 0 && layout_input_stem == StemKind::none) ||
            layout_output_stem == StemKind::none) {
            result.error = "AAX does not support a declared bus-layout channel count";
            return result;
        }
        if (layout_sidechain != sidechain_channels) {
            result.error = "AAX declared layouts must preserve the mono sidechain width";
            return result;
        }

        ComponentLayout component;
        component.input_stem = layout_input_stem;
        component.output_stem = layout_output_stem;
        component.main_input_channels = layout_main_in;
        component.main_output_channels = layout_main_out;
        component.sidechain_channels = layout_sidechain;
        component.native_plugin_id = derive_native_plugin_id(
            codes.native_id_base, static_cast<uint32_t>(index));
        component.short_name = truncate_copy(
            layout.name.empty() ? definition.descriptor.name
                                : definition.descriptor.name + " " + layout.name,
            31);
        component.description = component_label(
            definition.descriptor, layout_input_stem, layout_output_stem,
            layout_sidechain);
        definition.components.push_back(std::move(component));
    }
    definition.packet_float_count = definition.parameters.size() + 2u;

    result.ok = true;
    result.definition = std::move(definition);
    return result;
}

std::size_t render_mode_packet_slot(const PluginDefinition& definition) noexcept {
    return definition.parameters.size() + 1u;
}

float render_mode_packet_value(bool offline) noexcept {
    return offline ? 1.0f : 0.0f;
}

ProcessMode process_mode_from_packet(const PluginDefinition& definition,
                                     const float* packet) noexcept {
    const auto slot = render_mode_packet_slot(definition);
    if (!packet || slot >= definition.packet_float_count) return ProcessMode::Realtime;
    return packet[slot] >= 0.5f ? ProcessMode::Offline : ProcessMode::Realtime;
}

} // namespace pulp::format::aax
