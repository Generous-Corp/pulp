#include <pulp/format/aax_entry.hpp>
#include <pulp/format/aax_editor.hpp>
#include <pulp/format/aax_runtime_testing.hpp>
#include <pulp/format/aax_midi_node.hpp>

#include <pulp/audio/buffer.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/runtime/trace_session.hpp>
#include <pulp/state/listener_token.hpp>
#include <pulp/format/aax_midi_packets.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/midi/message.hpp>
#include <pulp/state/store.hpp>
#include <pulp/format/adapter_boundary.hpp>
#include <pulp/format/host_quirks.hpp>
#include <pulp/format/max_block_contract.hpp>
#include <pulp/format/parameter_text.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/format/state_restore_gate.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>
#include <choc/memory/choc_Endianness.h>
#include <pulp/runtime/exceptions.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>

#include <AAX_CEffectParameters.h>
#include <AAX_CParameter.h>
#include <AAX_CString.h>
#include <AAX_Errors.h>
#include <AAX_ICollection.h>
#include <AAX_IComponentDescriptor.h>
#include <AAX_IController.h>
#include <AAX_IEffectDescriptor.h>
#include <AAX_IMIDINode.h>
#include <AAX_IPropertyMap.h>
#include <AAX_ITransport.h>

#include <algorithm>
#include <mutex>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace pulp::format::aax {

namespace {

struct InstanceState;
class EffectParameters;

/// Guards the model <-> algorithm-instance link (`InstanceState::owner_model`,
/// `EffectParameters::algorithm_`). AAX gives no ordering guarantee between
/// the two objects' lifetimes, so whichever dies first unhooks under this.
std::mutex& binding_mutex() {
    static std::mutex mutex;
    return mutex;
}

struct PrivateDataBlock {
    static constexpr std::uint32_t kMagic = 0x50414158; // "PAAX"
    std::uint32_t magic = 0;
    InstanceState* instance = nullptr;
    const EntryConfig* config = nullptr;
};

struct AlgorithmContext {
    float** audio_input = nullptr;
    float** audio_output = nullptr;
    int32_t* buffer_length = nullptr;
    AAX_CSampleRate* sample_rate = nullptr;
    float* parameter_packet = nullptr;
    PrivateDataBlock* private_data = nullptr;
    AAX_IMIDINode* transport_node = nullptr;
    int32_t* sidechain_start_index = nullptr;
    AAX_IMIDINode* midi_input_node = nullptr;
    AAX_IMIDINode* midi_output_node = nullptr;
};

constexpr AAX_CFieldIndex kAudioInputField = AAX_FIELD_INDEX(AlgorithmContext, audio_input);
constexpr AAX_CFieldIndex kAudioOutputField = AAX_FIELD_INDEX(AlgorithmContext, audio_output);
constexpr AAX_CFieldIndex kBufferLengthField = AAX_FIELD_INDEX(AlgorithmContext, buffer_length);
constexpr AAX_CFieldIndex kSampleRateField = AAX_FIELD_INDEX(AlgorithmContext, sample_rate);
constexpr AAX_CFieldIndex kParameterPacketField = AAX_FIELD_INDEX(AlgorithmContext, parameter_packet);
constexpr AAX_CFieldIndex kPrivateDataField = AAX_FIELD_INDEX(AlgorithmContext, private_data);
constexpr AAX_CFieldIndex kTransportField = AAX_FIELD_INDEX(AlgorithmContext, transport_node);
constexpr AAX_CFieldIndex kSidechainIndexField = AAX_FIELD_INDEX(AlgorithmContext, sidechain_start_index);
constexpr AAX_CFieldIndex kMidiInputField = AAX_FIELD_INDEX(AlgorithmContext, midi_input_node);
constexpr AAX_CFieldIndex kMidiOutputField = AAX_FIELD_INDEX(AlgorithmContext, midi_output_node);

static_assert(kAudioInputField == AAX_FIELD_INDEX(AlgorithmContext, audio_input));

// Defensive prepared max-block ceiling. AAX (unlike CLAP/VST3) never hands the
// algorithm a max-block size up front — it only reveals the block size on the
// render thread. We prepare the Processor to at least this many frames on the
// first block so ordinary host buffer sizes (Pro Tools tops out well under
// this) never re-prepare on the audio thread, and a pathological over-ceiling
// block clamps + zero-fills per the shared max-block contract instead.
constexpr int kAaxPreparedMaxBlock = 8192;

// Worst-case per-block MIDI capacities the render-thread MIDI buffers are
// reserved to (mirrors CLAP/VST3/AU). A MIDI-effect / generator / arpeggiator
// with supports_midi_output writes into midi_out from inside process(); the
// buffers are reserved off the render thread and capacity-limited so those
// add()/add_sysex() calls never allocate under the ScopedNoAlloc guard. Kept
// in sync with test_aax_rt_safety.cpp.
constexpr std::size_t kAaxMaxMidiEventsPerBlock = 2048;
constexpr std::size_t kAaxMaxSysexPerBlock = 64;
constexpr std::size_t kAaxMaxSysexPayloadBytes = 512;

// AAX has no host-type/version detection here, so it reports latency through
// the shared quirk helper with the always-on defaults (clamp-negative-to-zero),
// exactly like CLAP/VST3/AU rather than calling SetSignalLatency raw.
inline int aax_reported_latency(int raw) {
    return reported_latency_samples(raw, HostQuirks{});
}

std::string truncate_copy(std::string value, std::size_t max_size) {
    if (value.size() <= max_size) {
        return value;
    }
    value.resize(max_size);
    return value;
}

std::string format_default_value(float value, const std::string& unit) {
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(std::fabs(value) >= 1000.0f ? 1 : 2);
    out << value;
    if (!unit.empty()) {
        out << ' ' << unit;
    }
    return out.str();
}

bool parse_float_value(const std::string& text, float* value) {
    if (!value) {
        return false;
    }

    char* end = nullptr;
    const double parsed = std::strtod(text.c_str(), &end);
    if (end == text.c_str()) {
        return false;
    }

    *value = static_cast<float>(parsed);
    return true;
}

uint32_t pack_semver(const std::string& version) {
    std::array<uint32_t, 3> parts{1, 0, 0};
    std::stringstream in(version);
    std::string part;
    std::size_t index = 0;
    while (std::getline(in, part, '.') && index < parts.size()) {
        try {
            parts[index] = static_cast<uint32_t>(std::max(0, std::stoi(part)));
        } catch (...) {
            parts[index] = 0;
        }
        ++index;
    }
    return (parts[0] << 16) | (parts[1] << 8) | parts[2];
}

AAX_EStemFormat stem_to_aax(StemKind stem) {
    switch (stem) {
        case StemKind::none: return AAX_eStemFormat_None;
        case StemKind::mono: return AAX_eStemFormat_Mono;
        case StemKind::stereo: return AAX_eStemFormat_Stereo;
        case StemKind::lcr: return AAX_eStemFormat_LCR;
        case StemKind::lcrs: return AAX_eStemFormat_LCRS;
        case StemKind::quad: return AAX_eStemFormat_Quad;
        case StemKind::surround_5_0: return AAX_eStemFormat_5_0;
        case StemKind::surround_5_1: return AAX_eStemFormat_5_1;
        case StemKind::surround_6_0: return AAX_eStemFormat_6_0;
        case StemKind::surround_6_1: return AAX_eStemFormat_6_1;
        case StemKind::surround_7_0: return AAX_eStemFormat_7_0_DTS;
        case StemKind::surround_7_1: return AAX_eStemFormat_7_1_DTS;
    }
    return AAX_eStemFormat_None;
}

StemKind stem_from_aax(AAX_EStemFormat stem) {
    switch (stem) {
    case AAX_eStemFormat_Mono:
        return StemKind::mono;
    case AAX_eStemFormat_Stereo:
        return StemKind::stereo;
    case AAX_eStemFormat_LCR:
        return StemKind::lcr;
    case AAX_eStemFormat_LCRS:
        return StemKind::lcrs;
    case AAX_eStemFormat_Quad:
        return StemKind::quad;
    case AAX_eStemFormat_5_0:
        return StemKind::surround_5_0;
    case AAX_eStemFormat_5_1:
        return StemKind::surround_5_1;
    case AAX_eStemFormat_6_0:
        return StemKind::surround_6_0;
    case AAX_eStemFormat_6_1:
        return StemKind::surround_6_1;
    case AAX_eStemFormat_7_0_DTS:
        return StemKind::surround_7_0;
    case AAX_eStemFormat_7_1_DTS:
        return StemKind::surround_7_1;
    default:
        return StemKind::none;
    }
}

// Every declared bus layout is registered as its own AAX component, and the
// host tells an instance which one it chose only through its stem formats.
// The render callback must build its channel pointers from THAT layout: the
// first component's counts are wrong for every other stem, and a mono
// instance read through the stereo counts dereferences a second input the
// host never provided.
std::size_t select_component_layout(const std::vector<ComponentLayout>& components,
                                    StemKind input_stem, StemKind output_stem) {
    for (std::size_t index = 0; index < components.size(); ++index) {
        if (components[index].input_stem == input_stem &&
            components[index].output_stem == output_stem) {
            return index;
        }
    }
    for (std::size_t index = 0; index < components.size(); ++index) {
        if (components[index].output_stem == output_stem) {
            return index;
        }
    }
    return 0;
}

uint32_t category_to_aax(PluginCategory category) {
    switch (category) {
        case PluginCategory::Instrument: return AAX_ePlugInCategory_SWGenerators;
        case PluginCategory::MidiEffect: return AAX_ePlugInCategory_MIDIEffect;
        case PluginCategory::Effect: return AAX_ePlugInCategory_Effect;
    }
    return AAX_ePlugInCategory_Effect;
}

// The bypass audio pass-through (copy main input → output, silence-pad, and
// latency-compensate the dry signal) is the shared
// `boundary::render_bypass_passthrough` helper — see the render loop below.

void copy_midi(const midi::MidiBuffer& in, midi::MidiBuffer& out) {
    // Short MidiEvent entries (note/CC/pitchbend/etc).
    for (const auto& event : in) {
        out.add(event);
    }
    // Sysex entries — MidiBuffer splits short events and sysex into
    // separate sidecar storage, so `for (event : in)` doesn't walk
    // them. Without this the bypass MIDI-thru path silently drops
    // every F0..F7 run while short MIDI passes through, which breaks
    // bulk dumps and MIDI-CI workflows in bypass mode specifically.
    for (const auto& sx : in.sysex()) {
        out.add_sysex_copy(sx.data.data(),
                           sx.data.size(),
                           sx.sample_offset,
                           sx.timestamp);
    }
}

void read_transport(AAX_ITransport* transport, ProcessContext* context) {
    if (!transport || !context) {
        return;
    }

    if (transport->GetCurrentTempo(&context->tempo_bpm) == AAX_SUCCESS) {
        context->transport_validity.set(TransportField::Tempo);
    }
    if (transport->GetCurrentMeter(&context->time_sig_numerator,
                                   &context->time_sig_denominator) == AAX_SUCCESS) {
        context->transport_validity.set(TransportField::TimeSignature);
    }
    if (transport->IsTransportPlaying(&context->is_playing) == AAX_SUCCESS) {
        context->transport_validity.set(TransportField::Playing);
    }
    if (transport->GetCurrentNativeSampleLocation(&context->position_samples) ==
        AAX_SUCCESS) {
        context->transport_validity.set(TransportField::SamplePosition);
    }

    uint32_t ticks_per_quarter = 0;
    const bool has_tick_resolution =
        transport->GetTicksPerQuarter(&ticks_per_quarter) == AAX_SUCCESS &&
        ticks_per_quarter > 0;

    int64_t tick_position = 0;
    if (transport->GetCurrentTickPosition(&tick_position) == AAX_SUCCESS &&
        has_tick_resolution) {
        context->position_beats =
            static_cast<double>(tick_position) /
            static_cast<double>(ticks_per_quarter);
        context->transport_validity.set(TransportField::BeatPosition);
    }

    bool is_looping = false;
    int64_t loop_start_tick = 0;
    int64_t loop_end_tick = 0;
    if (transport->GetCurrentLoopPosition(
            &is_looping, &loop_start_tick, &loop_end_tick) == AAX_SUCCESS) {
        context->is_looping = is_looping;
        context->transport_validity.set(TransportField::Looping);
        if (is_looping && has_tick_resolution) {
            context->loop_start_beats =
                static_cast<double>(loop_start_tick) /
                static_cast<double>(ticks_per_quarter);
            context->loop_end_beats =
                static_cast<double>(loop_end_tick) /
                static_cast<double>(ticks_per_quarter);
            context->transport_validity.set(TransportField::LoopRange);
        }
    }
}

// decode_midi_node() / encode_midi_node() now live in aax_midi_node.cpp
// (declared in pulp/format/aax_midi_node.hpp) so the thin AAX MIDI glue is
// reachable by the SDK-gated unit test test/test_aax_midi_node.cpp. The
// SDK-free reassembly/fragmentation stays in aax_midi_packets.hpp. #239.

// ── Processor-state chunk ──────────────────────────────────────────────────
//
// A second chunk beside the SDK's controls chunk. It carries ONLY the bytes of
// Processor::serialize_plugin_state(), not the shared plugin_state_io
// envelope: the controls chunk already owns the parameters, and a second copy
// of them here would apply them twice, in whichever order the host happens to
// restore the two chunks. Sessions without this chunk load as they always did.
//
// Little-endian: magic, version, manufacturer, product, payload size, payload,
// CRC-32 of everything before it. The plug-in ID is deliberately not recorded:
// it differs per stem layout.
constexpr AAX_CTypeID kPluginStateChunkID = 0x506C7053; // "PlpS"
constexpr std::uint32_t kPluginStateMagic = 0x53584150; // "PAXS"
constexpr std::int32_t kPluginStateVersion = 1;
constexpr std::size_t kPluginStateHeaderBytes = 20;
constexpr std::size_t kPluginStateFooterBytes = 4;
constexpr std::size_t kMaxPluginStatePayload = std::size_t{256} * 1024 * 1024;

std::vector<std::uint8_t> encode_plugin_state_chunk(const PluginCodes& codes,
                                                    std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> out(kPluginStateHeaderBytes + payload.size() +
                                  kPluginStateFooterBytes);
    choc::memory::writeLittleEndian(out.data(), kPluginStateMagic);
    choc::memory::writeLittleEndian(out.data() + 4,
                                    static_cast<std::uint32_t>(kPluginStateVersion));
    choc::memory::writeLittleEndian(out.data() + 8,
                                    static_cast<std::uint32_t>(codes.manufacturer_id));
    choc::memory::writeLittleEndian(out.data() + 12, static_cast<std::uint32_t>(codes.product_id));
    choc::memory::writeLittleEndian(out.data() + 16, static_cast<std::uint32_t>(payload.size()));
    std::copy(payload.begin(), payload.end(), out.begin() + kPluginStateHeaderBytes);
    const auto body = out.size() - kPluginStateFooterBytes;
    choc::memory::writeLittleEndian(out.data() + body, plugin_state_io::crc32({out.data(), body}));
    return out;
}

/// The payload inside a host chunk, or nullopt when the chunk is truncated,
/// oversized, damaged or belongs to another plug-in. `chunk.fSize` is the only
/// bound the host gives for `fData`, so it is checked before any read.
std::optional<std::span<const std::uint8_t>>
decode_plugin_state_chunk(const PluginCodes& codes, const AAX_SPlugInChunk& chunk) {
    constexpr auto kOverhead = kPluginStateHeaderBytes + kPluginStateFooterBytes;
    if (chunk.fChunkID != kPluginStateChunkID || chunk.fVersion != kPluginStateVersion ||
        chunk.fSize < static_cast<std::int32_t>(kOverhead) ||
        static_cast<std::size_t>(chunk.fSize) > kMaxPluginStatePayload + kOverhead) {
        return std::nullopt;
    }
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(chunk.fData),
                                              static_cast<std::size_t>(chunk.fSize));
    const auto word = [&](std::size_t offset) {
        return choc::memory::readLittleEndian<std::uint32_t>(bytes.data() + offset);
    };
    const auto body = bytes.size() - kPluginStateFooterBytes;
    if (word(0) != kPluginStateMagic ||
        word(4) != static_cast<std::uint32_t>(kPluginStateVersion) ||
        word(8) != static_cast<std::uint32_t>(codes.manufacturer_id) ||
        word(12) != static_cast<std::uint32_t>(codes.product_id) ||
        word(16) != bytes.size() - kOverhead ||
        word(body) != plugin_state_io::crc32(bytes.first(body))) {
        return std::nullopt;
    }
    return bytes.subspan(kPluginStateHeaderBytes, bytes.size() - kOverhead);
}

struct FloatTaperDelegate final : AAX_ITaperDelegate<float> {
    explicit FloatTaperDelegate(state::ParamRange in_range) : range(in_range) {}

    AAX_ITaperDelegate<float>* Clone() const override { return new FloatTaperDelegate(*this); }
    float GetMaximumValue() const override { return range.max; }
    float GetMinimumValue() const override { return range.min; }

    // The map itself lives in aax_editor.hpp. ParameterMirror has to model what
    // this delegate does to a value in order to know when a write-back would be
    // a no-op, and a private copy of the math here is how the two drift apart.
    float ConstrainRealValue(float value) const override {
        return taper_constrain_real(range, value);
    }
    float NormalizedToReal(double normalizedValue) const override {
        return taper_normalized_to_real(range, normalizedValue);
    }
    double RealToNormalized(float realValue) const override {
        return taper_real_to_normalized(range, realValue);
    }

    state::ParamRange range;
};

struct FloatDisplayDelegate final : AAX_IDisplayDelegate<float> {
    explicit FloatDisplayDelegate(ParameterBinding in_binding) : binding(std::move(in_binding)) {}

    AAX_IDisplayDelegate<float>* Clone() const override { return new FloatDisplayDelegate(*this); }

    bool ValueToString(float value, AAX_CString* valueString) const override {
        if (!valueString) {
            return false;
        }
        *valueString = format_parameter_text(binding.info, value);
        return true;
    }

    bool ValueToString(float value, int32_t maxNumChars, AAX_CString* valueString) const override {
        if (!ValueToString(value, valueString)) {
            return false;
        }
        auto text = valueString->StdString();
        if (maxNumChars >= 0 && static_cast<int32_t>(text.size()) > maxNumChars) {
            text.resize(static_cast<std::size_t>(maxNumChars));
            *valueString = text;
        }
        return true;
    }

    bool StringToValue(const AAX_CString& valueString, float* value) const override {
        if (!value) {
            return false;
        }
        const auto parsed = parse_parameter_text(binding.info, valueString.StdString());
        if (!parsed) return false;
        *value = *parsed;
        return true;
    }

    ParameterBinding binding;
};

struct BypassDisplayDelegate final : AAX_IDisplayDelegate<float> {
    AAX_IDisplayDelegate<float>* Clone() const override { return new BypassDisplayDelegate(*this); }

    bool ValueToString(float value, AAX_CString* valueString) const override {
        if (!valueString) {
            return false;
        }
        *valueString = value >= 0.5f ? "On" : "Off";
        return true;
    }

    bool ValueToString(float value, int32_t maxNumChars, AAX_CString* valueString) const override {
        if (!ValueToString(value, valueString)) {
            return false;
        }
        if (maxNumChars >= 0 && valueString->Length() > static_cast<uint32_t>(maxNumChars)) {
            valueString->Set(value >= 0.5f ? "On" : "Off");
        }
        return true;
    }

    bool StringToValue(const AAX_CString& valueString, float* value) const override {
        if (!value) {
            return false;
        }
        auto text = valueString.StdString();
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (text == "on" || text == "1" || text == "true") {
            *value = 1.0f;
            return true;
        }
        if (text == "off" || text == "0" || text == "false") {
            *value = 0.0f;
            return true;
        }
        return parse_float_value(text, value);
    }
};

struct InstanceState {
    // Declared FIRST so it is destroyed LAST: the final detach cancels and joins
    // the tracing auto-flush timer and writes the .pftrace, and that must happen
    // after every span this instance can still emit. Tracing used to be wired
    // into VST3 ONLY, so a Perfetto capture of any other format recorded nothing
    // while the API claimed to be process-global. No-op unless PULP_TRACING=ON.
    runtime::ScopedTracingAttachment tracing;

    explicit InstanceState(const EntryConfig& entry)
        : config(entry)
    {
        auto definition_result = build_plugin_definition(config.factory, config.codes);
        if (definition_result.ok) {
            definition = std::move(definition_result.definition);
        }
        processor = config.factory ? config.factory() : nullptr;
        if (processor) {
            processor->set_runtime_context(
                make_runtime_context(WrapperFormat::aax, Embedding::plugin));
            processor->set_state_store(&store);
            processor->define_parameters(store);
            descriptor = processor->descriptor();
            store.reset_all_to_defaults();
        }

        // Pre-size + capacity-limit the render-thread MIDI buffers here, off the
        // render thread (instance construction), exactly like CLAP/VST3/AU. A
        // supports_midi_output plugin appends to midi_out from inside process(),
        // which runs under the ScopedNoAlloc guard below — without this reserve
        // the first add() would push_back on a zero-capacity vector and allocate
        // on the AAX render thread (the very hazard this adapter closes).
        midi_in.reserve(kAaxMaxMidiEventsPerBlock, kAaxMaxSysexPerBlock,
                        kAaxMaxSysexPayloadBytes);
        midi_out.reserve(kAaxMaxMidiEventsPerBlock, kAaxMaxSysexPerBlock,
                         kAaxMaxSysexPayloadBytes);
        midi_in.set_realtime_capacity_limit(true);
        midi_out.set_realtime_capacity_limit(true);
    }

    ~InstanceState() {
        if (processor) {
            processor->release();
        }
    }

    /// The component the host instantiated, resolved from its stem formats at
    /// construction; index 0 until the host has said.
    std::size_t component_index = 0;

    const ComponentLayout& layout() const {
        return definition.components[std::min(component_index, definition.components.size() - 1)];
    }

    /// Adopt the host's stem choice and prepare on the control thread, so the
    /// render callback never pays a first-block prepare on the audio thread.
    void adopt_host_layout(StemKind input_stem, StemKind output_stem, double sample_rate) {
        if (definition.components.empty()) {
            return;
        }
        component_index = select_component_layout(definition.components, input_stem, output_stem);
        const auto& component = layout();
        if (sample_rate > 0.0) {
            ensure_prepared(sample_rate, kAaxPreparedMaxBlock, component.main_input_channels,
                            component.main_output_channels);
        }
    }

    bool ensure_prepared(double sample_rate,
                         int block_size,
                         int input_channels,
                         int output_channels)
    {
        if (!processor) {
            return false;
        }

        // Re-prepare only on a stable-configuration change (sample rate /
        // channel count) OR to GROW the scratch for a block larger than any we
        // have prepared for. The first prepare sizes scratch to a generous
        // ceiling (kAaxPreparedMaxBlock) that covers every real-time host buffer
        // size, so the real-time Insert path — where re-preparing would be an
        // allocation on the audio thread (the bug this fix removes) — never
        // re-prepares after the first block: shorter blocks reuse the scratch.
        //
        // The only path that can exceed the ceiling is offline AudioSuite
        // rendering (this plugin ships AAX_ePlugInRole_InsertOrAudioSuite),
        // which is NOT the real-time audio thread and where a one-time grow is
        // acceptable — and correct, versus silently clamping the tail of a large
        // offline block to silence.
        if (prepared
            && prepared_sample_rate == sample_rate
            && prepared_input_channels == input_channels
            && prepared_output_channels == output_channels
            && block_size <= prepared_max_buffer)
        {
            return true;
        }

        if (prepared) {
            processor->release();
        }

        // Grow-only ceiling: never shrink below a size we've already prepared
        // for, and always cover at least kAaxPreparedMaxBlock so real-time host
        // buffer sizes never re-prepare on the audio thread.
        const int prepared_block = std::max({block_size,
                                             prepared_max_buffer,
                                             kAaxPreparedMaxBlock});

        processor->prepare({
            .sample_rate = sample_rate,
            .max_buffer_size = prepared_block,
            .input_channels = input_channels,
            .output_channels = output_channels,
        });
        prepared = true;
        prepared_sample_rate = sample_rate;
        prepared_max_buffer = prepared_block;
        prepared_input_channels = input_channels;
        prepared_output_channels = output_channels;

        // Size the bypass dry-delay line to the SAME latency the controller
        // reports to the host via SetSignalLatency(aax_reported_latency(...)),
        // so a bypassed block emits `input[n - latency]` and stays aligned with
        // the host's PDC on the wet path. Off the render thread; a 0 latency
        // leaves it a zero-copy passthrough. Same policy as CLAP/VST3/AU.
        bypass.prepare(aax_reported_latency(definition.latency_samples));

        // Pre-reserve the render-thread pointer scratch so the per-block
        // clear()/push_back() below never allocates (they stay within this
        // reserved capacity), keeping the process() region no-alloc.
        input_ptrs.reserve(static_cast<std::size_t>(std::max(0, input_channels)));
        output_ptrs.reserve(static_cast<std::size_t>(std::max(0, output_channels)));
        sidechain_ptrs.reserve(1);
        return true;
    }

    /// Host-driven parameter values, on the render thread. The RT store path
    /// queues the change for `pump_listeners()` instead of running a
    /// main-thread listener inline here: once the editor is bound to this
    /// store its parameter mirror listens on it, and that mirror talks to the
    /// AAX parameter manager, which must never happen under the no-alloc
    /// render guard.
    void sync_from_packet(const PluginDefinition& definition, const float* packet) {
        if (!packet) {
            return;
        }
        for (std::size_t index = 0; index < definition.parameters.size(); ++index) {
            store.set_value_rt(definition.parameters[index].id, packet[index + 1]);
        }
    }

    /// `AAX_eComponentInstanceInitAction_ResetInstance` without destroying the
    /// Processor: the editor may be bound to this object, and a re-prepare
    /// leaves the DSP exactly as clean as the first block did.
    void reset_for_reuse() {
        // Keep the configuration the host already negotiated so the clean
        // start happens HERE, on the host's control thread, instead of in the
        // next render callback: a reset while audio runs must not make the
        // audio thread pay a full Processor::prepare.
        const double sample_rate = prepared_sample_rate;
        const int block = prepared_max_buffer;
        const int inputs = prepared_input_channels;
        const int outputs = prepared_output_channels;
        const bool was_prepared = prepared;
        if (prepared && processor) {
            processor->release();
        }
        prepared = false;
        prepared_sample_rate = 0.0;
        prepared_max_buffer = 0;
        prepared_input_channels = 0;
        prepared_output_channels = 0;
        midi_in.clear();
        midi_out.clear();
        if (was_prepared && sample_rate > 0.0) {
            ensure_prepared(sample_rate, block, inputs, outputs);
        }
    }

    EntryConfig config;
    PluginDefinition definition;
    // The store is declared before the Processor so it is destroyed after it.
    // `Processor::state()` dereferences a pointer to this store, and a Processor
    // may read it from its destructor or from a worker thread that destructor is
    // about to join. Reversing these two lines hands that thread a freed store.
    state::StateStore store;
    std::unique_ptr<Processor> processor;
    /// Keeps the render callback out of the Processor while a state chunk is
    /// restored into it. Pro Tools may set chunks while audio runs, and
    /// deserialize_plugin_state() requires the audio thread to be stopped.
    StateRestoreGate restore_gate;
    /// The data model whose editor is bound to `processor`, or null. Written
    /// and read under `binding_mutex()`.
    EffectParameters* owner_model = nullptr;
    PluginDescriptor descriptor;
    std::vector<const float*> input_ptrs;
    std::vector<float*> output_ptrs;
    std::vector<const float*> sidechain_ptrs;
    // Dry-delay line for the bypass pass-through. Sized to the processor's
    // reported latency in ensure_prepared(); keeps the bypassed dry signal
    // aligned with the host's plugin-delay-compensation instead of arriving
    // `latency` samples early (a 0 latency leaves it a zero-copy passthrough).
    boundary::LatencyCompensatedBypass bypass;
    midi::MidiBuffer midi_in;
    midi::MidiBuffer midi_out;
    bool prepared = false;
    double prepared_sample_rate = 0.0;
    int prepared_max_buffer = 0;
    int prepared_input_channels = 0;
    int prepared_output_channels = 0;
};

// Same reasoning as EditorModel's asserts below, and the same failure if it is
// ever violated. Fail the build rather than the teardown.
static_assert(offsetof(InstanceState, store) < offsetof(InstanceState, processor),
              "InstanceState::store must be declared before ::processor so the "
              "store outlives the Processor that points at it");

void on_algorithm_instance_destroyed(EffectParameters& model, InstanceState& instance);

void destroy_instance(PrivateDataBlock* block) {
    if (!block || block->magic != PrivateDataBlock::kMagic) {
        return;
    }
    if (auto* instance = block->instance) {
        EffectParameters* model = nullptr;
        {
            std::lock_guard<std::mutex> lock(binding_mutex());
            model = instance->owner_model;
        }
        if (model) {
            on_algorithm_instance_destroyed(*model, *instance);
        }
    }
    delete block->instance;
    block->instance = nullptr;
    block->config = nullptr;
    block->magic = 0;
}

bool construct_instance(PrivateDataBlock* block) noexcept {
    if (!block || block->magic != PrivateDataBlock::kMagic || !block->config) {
        return false;
    }
    if (block->instance) {
        return true;
    }
    try {
        block->instance = new InstanceState(*block->config);
    } catch (...) {
        block->instance = nullptr;
        return false;
    }
    return block->instance != nullptr;
}

class EffectParameters final : public AAX_CEffectParameters, public EditorHost {
public:
    explicit EffectParameters(EntryConfig in_config)
        : config_(in_config)
    {
        auto result = build_plugin_definition(config_.factory, config_.codes);
        if (result.ok) {
            definition_ = std::move(result.definition);
        } else {
            init_error_ = result.error;
        }
    }

    ~EffectParameters() override {
        // The algorithm instance may outlive this model. Unhook from its store
        // (gesture callbacks capture `this`; the listener token must not
        // outlive the model) and from the instance itself.
        drop_editor_binding();
        std::lock_guard<std::mutex> lock(binding_mutex());
        if (algorithm_) {
            algorithm_->owner_model = nullptr;
            algorithm_ = nullptr;
        }
    }

    // ── Algorithm binding ──────────────────────────────────────────────────
    //
    // AAX Native runs the algorithm in this process, and this model constructs
    // its instance itself (ResetFieldData below), so the Processor that renders
    // audio is reachable here. Binding the editor to it is what makes every
    // non-parameter state — published meter/analysis frames, modulation phase,
    // transport, a renderer or GPU choice — behave as it does in every other
    // format, where editor and audio share one Processor. A separate model-side
    // Processor remains the fallback for an editor opened before any instance
    // exists.

    void bind_algorithm(InstanceState& instance) {
        std::lock_guard<std::mutex> lock(binding_mutex());
        if (algorithm_ == &instance)
            return;
        if (algorithm_) {
            runtime::log_info("AAX editor: a second algorithm instance registered; "
                              "the editor stays with the first");
            return;
        }
        algorithm_ = &instance;
        instance.owner_model = this;
        if (editor_ && !editor_->bound) {
            runtime::log_info("AAX editor: opened before the audio-owner processor "
                              "existed; the next editor open binds to it");
        }
    }

    /// The instance is about to be deleted: tear the bound editor down first
    /// and forget the instance.
    void on_algorithm_destroyed(InstanceState& instance) {
        {
            std::lock_guard<std::mutex> lock(binding_mutex());
            if (algorithm_ != &instance)
                return;
        }
        if (editor_ && editor_->bound) {
            if (editor_invalidation_) {
                auto handler = editor_invalidation_;
                handler();
            }
            drop_editor_binding();
        }
        std::lock_guard<std::recursive_mutex> state_lock(state_mutex_);
        retain_state_of(instance);
        std::lock_guard<std::mutex> lock(binding_mutex());
        instance.owner_model = nullptr;
        algorithm_ = nullptr;
    }

    void set_editor_invalidation_handler(std::function<void()> handler) override {
        editor_invalidation_ = std::move(handler);
    }

    // ── EditorHost ─────────────────────────────────────────────────────────
    //
    // The editor model is built on first use rather than in EffectInit(): a
    // scan, an offline render, or any GUI-less instantiation never pays for a
    // Processor it will not show.

    Processor* editor_processor() override {
        ensure_editor_model();
        return editor_ ? editor_->processor : nullptr;
    }

    state::StateStore* editor_store() override {
        ensure_editor_model();
        return editor_ ? editor_->store : nullptr;
    }

    std::optional<ViewSize> editor_view_size() override {
        auto* processor = editor_processor();
        if (!processor || !processor->has_editor()) {
            return std::nullopt;
        }
        // A plugin's view_size() is its own code; a throw here must not cross
        // back into the host, and the sizing query has no way to report one.
        PULP_TRY { return processor->view_size(); }
        PULP_CATCH_ALL { return std::nullopt; }
    }

    const PluginDefinition& editor_definition() const override { return definition_; }

    void release_editor_gestures() override {
        if (editor_) editor_->gestures->release_all();
    }

    // The latency a renderer switch changes at run time reaches the host the
    // same way CLAP/VST3/AU deliver it: the processor raises its flag, the
    // model consumes it off the audio thread and republishes. Without this
    // Pro Tools kept compensating for the latency reported at load.
    int pending_latency_report() {
        std::lock_guard<std::mutex> lock(binding_mutex());
        Processor* processor = algorithm_ ? algorithm_->processor.get() : nullptr;
        if (!processor || !processor->consume_latency_changed_flag()) {
            return -1;
        }
        return aax_reported_latency(processor->latency_samples());
    }

    AAX_Result TimerWakeup() override {
        const int latency = pending_latency_report();
        if (latency >= 0) {
            if (auto* controller = Controller()) {
                controller->SetSignalLatency(latency);
            }
            runtime::log_info("AAX host: latency changed, reported {} samples", latency);
        }
        return AAX_CEffectParameters::TimerWakeup();
    }

    AAX_Result EffectInit() override {
        if (!init_error_.empty()) {
            return AAX_ERROR_UNIMPLEMENTED;
        }

        for (const auto& binding : definition_.parameters) {
            FloatTaperDelegate taper(binding.range);
            FloatDisplayDelegate display(binding);
            auto* parameter = new AAX_CParameter<float>(
                binding.aax_id.c_str(),
                AAX_CString(binding.name),
                binding.range.default_value,
                taper,
                display,
                true);
            parameter->SetType(binding.discrete ? AAX_eParameterType_Discrete : AAX_eParameterType_Continuous);
            if (binding.discrete && binding.step_count > 0) {
                parameter->SetNumberOfSteps(binding.step_count);
            }
            mParameterManager.AddParameter(parameter);
        }

        {
            state::ParamRange bypass_range{
                .min = 0.0f,
                .max = 1.0f,
                .default_value = 0.0f,
                .step = 1.0f,
            };
            FloatTaperDelegate taper(bypass_range);
            BypassDisplayDelegate display;
            auto* bypass = new AAX_CParameter<float>(
                cDefaultMasterBypassID,
                AAX_CString("Master Bypass"),
                0.0f,
                taper,
                display,
                true);
            bypass->SetType(AAX_eParameterType_Discrete);
            bypass->SetNumberOfSteps(2);
            mParameterManager.AddParameter(bypass);
            FilterParameterIDOnSave(cDefaultMasterBypassID);
        }

        if (auto* controller = Controller()) {
            controller->SetSignalLatency(aax_reported_latency(definition_.latency_samples));
        }

        return GenerateCoefficients();
    }

    AAX_Result UpdateParameterNormalizedValue(AAX_CParamID parameter_id,
                                              double value,
                                              AAX_EUpdateSource source) override
    {
        // One span per host write, with the source, so a trace shows the
        // cadence Pro Tools delivers automation at against the editor's frames.
        PULP_TRACE_SCOPE_NAMED_ARGS("state", "aax_host_param_update", "source",
                                    static_cast<int64_t>(source));
        const auto result =
            AAX_CEffectParameters::UpdateParameterNormalizedValue(parameter_id, value, source);
        if (result == AAX_SUCCESS) {
            push_to_editor_store(parameter_id, value);
            log_host_value_update(parameter_id, value, source);
        }
        return result;
    }

    /// Host receipt for automation: which parameter the host wrote, with what
    /// value, and from where. AAX_eUpdateSource does not separate a playing
    /// automation lane from a GUI or control-surface edit (both arrive as
    /// Unspecified; Parameter marks a re-entrant write, Chunk a preset load),
    /// so playback is proven by value updates that arrive with no
    /// touch/release around them. Dense after the first writes so a lane
    /// cannot flood the log.
    void log_host_value_update(AAX_CParamID parameter_id, double value, AAX_EUpdateSource source) {
        constexpr uint32_t kDenseWrites = 64;
        constexpr uint32_t kSparseEvery = 64;
        const auto index = static_cast<std::size_t>(source) < host_update_counts_.size()
                               ? static_cast<std::size_t>(source)
                               : host_update_counts_.size() - 1;
        const uint32_t n = ++host_update_counts_[index];
        if (n > kDenseWrites && (n % kSparseEvery) != 0)
            return;
        runtime::log_info("AAX host: value update #{} {}={:.4f} source={}", n,
                          parameter_id ? parameter_id : "?", value, static_cast<int>(source));
    }

    AAX_Result GenerateCoefficients() override {
        PULP_TRACE_SCOPE_NAMED("state", "aax_generate_coefficients");
        auto* controller = Controller();
        if (!controller) {
            return AAX_SUCCESS;
        }

        std::vector<float> packet(definition_.packet_float_count, 0.0f);
        if (auto* bypass = mParameterManager.GetParameterByID(cDefaultMasterBypassID)) {
            float bypass_value = 0.0f;
            bypass->GetValueAsFloat(&bypass_value);
            packet[0] = bypass_value >= 0.5f ? 1.0f : 0.0f;
        }

        for (std::size_t index = 0; index < definition_.parameters.size(); ++index) {
            if (auto* parameter = mParameterManager.GetParameterByID(definition_.parameters[index].aax_id.c_str())) {
                float value = definition_.parameters[index].range.default_value;
                parameter->GetValueAsFloat(&value);
                packet[index + 1] = value;
            }
        }

        // An AudioSuite instance renders offline (file-based, not paced by the
        // audio clock); publish that so the algorithm reports
        // ProcessMode::Offline to the processor. Insert instances stay realtime.
        AAX_CBoolean is_audiosuite = false;
        if (controller->GetIsAudioSuite(&is_audiosuite) != AAX_SUCCESS) {
            is_audiosuite = false;
        }
        packet[render_mode_packet_slot(definition_)] =
            render_mode_packet_value(is_audiosuite != 0);

        controller->SetSignalLatency(aax_reported_latency(definition_.latency_samples));
        return controller->PostPacket(
            kParameterPacketField,
            packet.data(),
            static_cast<uint32_t>(packet.size() * sizeof(float)));
    }

    // The controller knows which stem formats the host instantiated and the
    // session sample rate. Without a controller (a unit test's bare model)
    // the instance keeps component 0 and prepares lazily, as before.
    void adopt_controller_layout(InstanceState& instance) const {
        const AAX_IController* controller = Controller();
        if (!controller) {
            return;
        }
        AAX_EStemFormat input_stem = AAX_eStemFormat_None;
        AAX_EStemFormat output_stem = AAX_eStemFormat_None;
        AAX_CSampleRate sample_rate = 0.0f;
        if (controller->GetInputStemFormat(&input_stem) != AAX_SUCCESS)
            input_stem = AAX_eStemFormat_None;
        if (controller->GetOutputStemFormat(&output_stem) != AAX_SUCCESS)
            output_stem = AAX_eStemFormat_None;
        if (controller->GetSampleRate(&sample_rate) != AAX_SUCCESS)
            sample_rate = 0.0f;
        instance.adopt_host_layout(stem_from_aax(input_stem), stem_from_aax(output_stem),
                                   static_cast<double>(sample_rate));
        runtime::log_info("AAX host: instance layout {} ({} in / {} out) at {} Hz",
                          instance.component_index, instance.layout().main_input_channels,
                          instance.layout().main_output_channels, static_cast<double>(sample_rate));
    }

    AAX_Result ResetFieldData(AAX_CFieldIndex field_index, void* data, uint32_t data_size) const override {
        if (field_index == kPrivateDataField && data && data_size >= sizeof(PrivateDataBlock)) {
            auto* block = static_cast<PrivateDataBlock*>(data);
            // AAX may pass freshly allocated, non-zeroed private storage here;
            // never inspect or delete an uninitialised pointer. Reset the
            // storage first, then construct the processor model off-thread.
            if (block->magic == PrivateDataBlock::kMagic) {
                destroy_instance(block);
            } else {
                block->magic = 0;
                block->instance = nullptr;
                block->config = nullptr;
            }
            block->magic = PrivateDataBlock::kMagic;
            block->config = &config_;
            if (!construct_instance(block)) {
                block->magic = 0;
                block->config = nullptr;
                return AAX_ERROR_NULL_OBJECT;
            }
            auto* self = const_cast<EffectParameters*>(this);
            std::lock_guard<std::recursive_mutex> state_lock(state_mutex_);
            self->bind_algorithm(*block->instance);
            adopt_controller_layout(*block->instance);
            // A chunk may have arrived before this instance existed.
            self->restore_retained_state(*block->instance);
            return AAX_SUCCESS;
        }
        return AAX_CEffectParameters::ResetFieldData(field_index, data, data_size);
    }

    // ── Chunks ─────────────────────────────────────────────────────────────
    //
    // The SDK's controls chunk, plus the processor-state chunk once the plug-in
    // has shown it has state of its own. A processor that never produced any
    // keeps the single chunk it always had.

    AAX_Result GetNumberOfChunks(int32_t* count) const override {
        if (!count) {
            return AAX_ERROR_NULL_ARGUMENT;
        }
        const auto result = AAX_CEffectParameters::GetNumberOfChunks(count);
        if (result == AAX_SUCCESS && has_state_chunk()) {
            ++*count;
        }
        return result;
    }

    AAX_Result GetChunkIDFromIndex(int32_t index, AAX_CTypeID* chunk_id) const override {
        if (!chunk_id) {
            return AAX_ERROR_NULL_ARGUMENT;
        }
        int32_t controls = 0;
        if (AAX_CEffectParameters::GetNumberOfChunks(&controls) == AAX_SUCCESS &&
            index == controls && has_state_chunk()) {
            *chunk_id = kPluginStateChunkID;
            return AAX_SUCCESS;
        }
        return AAX_CEffectParameters::GetChunkIDFromIndex(index, chunk_id);
    }

    AAX_Result GetChunkSize(AAX_CTypeID chunk_id, uint32_t* size) const override {
        if (chunk_id != kPluginStateChunkID) {
            return AAX_CEffectParameters::GetChunkSize(chunk_id, size);
        }
        if (!size) {
            return AAX_ERROR_NULL_ARGUMENT;
        }
        *size = 0;
        std::lock_guard<std::recursive_mutex> lock(state_mutex_);
        saved_chunk_.clear();
        const auto payload = current_plugin_state();
        if (!payload) {
            return AAX_ERROR_INVALID_CHUNK_ID;
        }
        if (payload->size() > kMaxPluginStatePayload) {
            runtime::log_error("AAX state: {} byte processor state exceeds the {} byte limit",
                               payload->size(), kMaxPluginStatePayload);
            return AAX_ERROR_INCORRECT_CHUNK_SIZE;
        }
        // The host allocates from this answer and then calls GetChunk, so the
        // bytes are fixed now: a processor whose state changes in between must
        // not write past the host's buffer.
        saved_chunk_ = encode_plugin_state_chunk(definition_.codes, *payload);
        *size = static_cast<uint32_t>(saved_chunk_.size());
        return AAX_SUCCESS;
    }

    AAX_Result GetChunk(AAX_CTypeID chunk_id, AAX_SPlugInChunk* chunk) const override {
        if (chunk_id != kPluginStateChunkID) {
            return AAX_CEffectParameters::GetChunk(chunk_id, chunk);
        }
        if (!chunk) {
            return AAX_ERROR_NULL_ARGUMENT;
        }
        std::lock_guard<std::recursive_mutex> lock(state_mutex_);
        if (saved_chunk_.empty()) {
            return AAX_ERROR_INCORRECT_CHUNK_SIZE; // no preceding GetChunkSize
        }
        chunk->fVersion = kPluginStateVersion;
        chunk->fSize = static_cast<int32_t>(saved_chunk_.size());
        std::memset(chunk->fName, 0, sizeof(chunk->fName));
        std::memcpy(chunk->fName, "Processor State", sizeof("Processor State"));
        std::memcpy(chunk->fData, saved_chunk_.data(), saved_chunk_.size());
        return AAX_SUCCESS;
    }

    AAX_Result CompareActiveChunk(const AAX_SPlugInChunk* chunk,
                                  AAX_CBoolean* is_equal) const override {
        if (!chunk || !is_equal) {
            return AAX_ERROR_NULL_ARGUMENT;
        }
        if (chunk->fChunkID != kPluginStateChunkID) {
            return AAX_CEffectParameters::CompareActiveChunk(chunk, is_equal);
        }
        // Like the SDK for a chunk it cannot read: never light Compare for it.
        *is_equal = true;
        const auto saved = decode_plugin_state_chunk(definition_.codes, *chunk);
        if (saved) {
            if (const auto current = current_plugin_state()) {
                *is_equal =
                    std::equal(saved->begin(), saved->end(), current->begin(), current->end());
            }
        }
        return AAX_SUCCESS;
    }

    AAX_Result SetChunk(AAX_CTypeID chunk_id, const AAX_SPlugInChunk* chunk) override {
        if (chunk_id == kPluginStateChunkID) {
            return set_plugin_state_chunk(chunk);
        }
        const auto result = AAX_CEffectParameters::SetChunk(chunk_id, chunk);
        if (result == AAX_SUCCESS) {
            return GenerateCoefficients();
        }
        return result;
    }

private:
  /// The editor's Processor and store. Bound to the algorithm instance's
  /// pair when one exists (see bind_algorithm); otherwise a model-side pair
  /// owned here, so an editor opened before any instance still works. The
  /// parameter manager stays the value authority either way; the store is a
  /// mirror kept in sync both ways.
  struct EditorBinding {
      // Declaration order is destruction order reversed, and every line below
      // depends on it.
      //
      // The owned store is declared before the owned Processor so it is
      // destroyed after it. `Processor::state()` dereferences a pointer to
      // that store, and a Processor may read it from its destructor or from a
      // worker thread that destructor is about to join. Reversing these two
      // lines hands that thread a freed store. Every other adapter declares
      // the pair this way.
      //
      // The router sits between them for the same reason one step further
      // out: a parameter write from `~Processor` reaches the store's gesture
      // callbacks, which route through the router.
      //
      // The listener token is last so it is destroyed first, unsubscribing
      // from the store before anything the callback touches goes away.
      std::unique_ptr<state::StateStore> owned_store;
      std::unique_ptr<GestureRouter> gestures;
      std::unique_ptr<ParameterMirror> mirror;
      std::unique_ptr<Processor> owned_processor;
      state::StateStore* store = nullptr; ///< owned_store or the instance's
      Processor* processor = nullptr;     ///< owned_processor or the instance's
      bool bound = false;                 ///< true when on the instance's pair
      state::ListenerToken value_listener;
  };

    // Members are destroyed in reverse declaration order, and declaration order
    // is the only thing holding the lifetimes above together. Fail the build
    // rather than the teardown if someone reorders them.
  static_assert(offsetof(EditorBinding, owned_store) < offsetof(EditorBinding, owned_processor),
                "EditorBinding::owned_store must be declared before ::owned_processor so "
                "the store outlives the Processor that points at it");
  static_assert(offsetof(EditorBinding, gestures) < offsetof(EditorBinding, owned_processor),
                "EditorBinding::gestures must be declared before ::owned_processor: a "
                "parameter write from ~Processor routes through the gesture "
                "callbacks");
  static_assert(offsetof(EditorBinding, value_listener) > offsetof(EditorBinding, owned_processor),
                "EditorBinding::value_listener must be declared last so it is "
                "destroyed first, unsubscribing from the store before the "
                "mirror and Processor the callback touches go away");

  // ── Processor state ────────────────────────────────────────────────────
  //
  // Lock order: state_mutex_, then binding_mutex(). state_mutex_ is per model,
  // is never taken by the render callback, and is held while the instance's
  // Processor is in use, so on_algorithm_destroyed() cannot free it meanwhile.

  InstanceState* bound_instance() const {
      std::lock_guard<std::mutex> lock(binding_mutex());
      return algorithm_;
  }

  /// Make `store` hold what the parameter manager holds.
  void seed_store_from_parameters(state::StateStore& store) const {
      for (const auto& binding : definition_.parameters) {
          if (const auto* parameter = mParameterManager.GetParameterByID(binding.aax_id.c_str())) {
              float value = binding.range.default_value;
              parameter->GetValueAsFloat(&value);
              store.set_value(binding.id, value);
          }
      }
  }

  /// Hand `payload` to a Processor. Parameters stay with the parameter manager:
  /// the restore sees the current values, and any it writes are put back.
  bool apply_plugin_state(state::StateStore& store, Processor& processor,
                          std::span<const std::uint8_t> payload) {
      const bool was_restoring = restoring_state_;
      restoring_state_ = true;
      seed_store_from_parameters(store);
      const bool ok =
          plugin_state_io::deserialize_parts(store.serialize(), payload, store, processor);
      seed_store_from_parameters(store);
      restoring_state_ = was_restoring;
      return ok;
  }

  bool apply_to_instance(InstanceState& instance, std::span<const std::uint8_t> payload) {
      bool ok = false;
      {
          const auto restore_lock = instance.restore_gate.lock_for_restore();
          ok = apply_plugin_state(instance.store, *instance.processor, payload);
      }
      // Outside the gate, as in the CLAP adapter: derived state the processor
      // rebuilds here must not hold the audio thread out.
      instance.processor->on_non_realtime_tick();
      return ok;
  }

  /// Latched, so enumeration stops serializing once the answer is known.
  bool has_state_chunk() const {
      std::lock_guard<std::recursive_mutex> lock(state_mutex_);
      return has_plugin_state_ || current_plugin_state().has_value();
  }

  /// What a save writes: the audio-side Processor's state when it exists,
  /// otherwise the last restored or captured state. nullopt means this
  /// plug-in has never had any, so there is no chunk.
  std::optional<std::vector<std::uint8_t>> current_plugin_state() const {
      std::lock_guard<std::recursive_mutex> lock(state_mutex_);
      const InstanceState* instance = bound_instance();
      if (instance && instance->processor) {
          auto payload = plugin_state_io::plugin_state_payload(*instance->processor);
          if (!still_refusing(*payload)) {
              has_plugin_state_ = has_plugin_state_ || !payload->empty();
              if (!has_plugin_state_) {
                  return std::nullopt;
              }
              return *payload;
          }
      }
      if (retained_state_) {
          return retained_state_;
      }
      if (editor_ && !editor_->bound) {
          auto payload = plugin_state_io::plugin_state_payload(*editor_->processor);
          has_plugin_state_ = has_plugin_state_ || !payload->empty();
          if (has_plugin_state_) {
              return *payload;
          }
      }
      return std::nullopt;
  }

  /// A Processor that refused the session's state is still on what it held
  /// then, and saving that would destroy what the session holds. Once its
  /// state moves on, it is the user's work and is saved instead.
  bool still_refusing(const std::vector<std::uint8_t>& live) const {
      return rejected_baseline_ && *rejected_baseline_ == live;
  }

  AAX_Result set_plugin_state_chunk(const AAX_SPlugInChunk* chunk) {
      if (!chunk) {
          return AAX_ERROR_NULL_ARGUMENT;
      }
      const auto payload = decode_plugin_state_chunk(definition_.codes, *chunk);
      if (!payload) {
          runtime::log_error("AAX state: rejected a malformed or foreign processor-state chunk");
          return AAX_ERROR_MALFORMED_CHUNK;
      }
      std::lock_guard<std::recursive_mutex> lock(state_mutex_);
      InstanceState* instance = bound_instance();
      if (instance && instance->processor && !apply_to_instance(*instance, *payload)) {
          runtime::log_error("AAX state: the processor rejected the saved state");
          return AAX_ERROR_MALFORMED_CHUNK;
      }
      if (editor_ && !editor_->bound &&
          !apply_plugin_state(*editor_->store, *editor_->processor, *payload)) {
          runtime::log_error("AAX state: the editor processor rejected the saved state");
          if (!instance) {
              return AAX_ERROR_MALFORMED_CHUNK;
          }
      }
      retained_state_.emplace(payload->begin(), payload->end());
      rejected_baseline_.reset();
      has_plugin_state_ = true;
      ++mNumPlugInChanges; // the host re-runs CompareActiveChunk on a change
      return AAX_SUCCESS;
  }

  /// A new algorithm instance takes the state the session holds.
  void restore_retained_state(InstanceState& instance) {
      if (!retained_state_ || !instance.processor) {
          return;
      }
      const bool ok = apply_to_instance(instance, *retained_state_);
      if (!ok) {
          runtime::log_error("AAX state: a new processor rejected the saved state; "
                             "it is kept and saved unchanged");
      }
      if (bound_instance() == &instance) {
          rejected_baseline_.reset();
          if (!ok) {
              rejected_baseline_ = *plugin_state_io::plugin_state_payload(*instance.processor);
          }
      }
  }

  /// Capture the audio-side state before its Processor is destroyed.
  void retain_state_of(InstanceState& instance) {
      if (!instance.processor) {
          return;
      }
      auto payload = plugin_state_io::plugin_state_payload(*instance.processor);
      const bool refusing = still_refusing(*payload);
      rejected_baseline_.reset();
      if (refusing) {
          return;
      }
      has_plugin_state_ = has_plugin_state_ || !payload->empty();
      if (has_plugin_state_) {
          retained_state_ = *payload;
      }
  }

  /// Forget the editor pair. A bound store belongs to the instance and keeps
  /// living, so the callbacks that capture `this` are removed from it first.
  void drop_editor_binding() {
      std::lock_guard<std::recursive_mutex> state_lock(state_mutex_);
      if (!editor_)
          return;
      if (editor_->bound && editor_->store) {
          editor_->store->set_gesture_callbacks({}, {});
      }
      editor_.reset();
  }

    void ensure_editor_model() {
        if (editor_ || editor_init_failed_ || !init_error_.empty() || !config_.factory) {
            return;
        }

        std::lock_guard<std::recursive_mutex> state_lock(state_mutex_);
        auto model = std::make_unique<EditorBinding>();
        {
            std::lock_guard<std::mutex> lock(binding_mutex());
            if (algorithm_ && algorithm_->processor) {
                model->store = &algorithm_->store;
                model->processor = algorithm_->processor.get();
                model->bound = true;
            }
        }
        if (!model->bound) {
            auto processor = config_.factory();
            if (!processor) {
                editor_init_failed_ = true;
                runtime::log_error("AAX editor: processor factory returned null");
                return;
            }
            processor->set_runtime_context(
                make_runtime_context(WrapperFormat::aax, Embedding::plugin));
            model->owned_store = std::make_unique<state::StateStore>();
            model->owned_processor = std::move(processor);
            model->owned_processor->set_state_store(model->owned_store.get());
            model->owned_processor->define_parameters(*model->owned_store);
            model->store = model->owned_store.get();
            model->processor = model->owned_processor.get();
        }
        runtime::log_info("AAX editor: {} processor",
                          model->bound ? "bound to the audio-owner" : "model-side fallback");

        // Seed the mirror from the parameter manager so an editor opened after
        // automation or a session recall shows the current values, not defaults.
        seed_store_from_parameters(*model->store);
        // A fallback Processor also takes the session's own state; the bound one
        // already has it.
        if (!model->bound && retained_state_ &&
            !apply_plugin_state(*model->store, *model->processor, *retained_state_)) {
            runtime::log_error("AAX state: the editor processor rejected the saved state");
        }

        // Editor gesture → AAX automation touch/release. Without this pair a
        // custom UI's knob drag records automation the host never scoped, so
        // every edit lands as an isolated point instead of a stroke.
        model->gestures = std::make_unique<GestureRouter>(
            definition_,
            [this](const char* aax_id) {
                const auto result = TouchParameter(aax_id);
                runtime::log_info("AAX host: touch {} -> {}", aax_id, static_cast<int32_t>(result));
            },
            [this](const char* aax_id) {
                const auto result = ReleaseParameter(aax_id);
                runtime::log_info("AAX host: release {} -> {}", aax_id,
                                  static_cast<int32_t>(result));
            });
        model->store->set_gesture_callbacks(
            [this](state::ParamID id) {
                if (editor_)
                    editor_->gestures->begin(id);
            },
            [this](state::ParamID id) {
                if (editor_)
                    editor_->gestures->end(id);
            });

        // Editor edit → AAX parameter. Avid's contract is that a GUI updates
        // values through AAX_IParameter::SetValue*, never by calling
        // UpdateParameterNormalizedValue directly, so the automation locks and
        // the coefficient post are managed for us. ParameterMirror owns the rule
        // that keeps this direction from chasing the one below.
        model->mirror = std::make_unique<ParameterMirror>(
            definition_,
            [this](const char* aax_id, float& out) {
                auto* parameter = mParameterManager.GetParameterByID(aax_id);
                if (!parameter) return false;
                // AAX_IParameter::GetValueAsFloat answers false — without
                // writing through the out-pointer — for a parameter whose value
                // type is not float. Reporting success would hand the mirror an
                // untouched `out` and invite it to "correct" AAX to that.
                return parameter->GetValueAsFloat(&out);
            },
            [this](const char* aax_id, float value) {
                auto* parameter = mParameterManager.GetParameterByID(aax_id);
                if (!parameter) return false;
                // Refuses the same way, rather than converting, for a non-float
                // parameter: report the refusal instead of claiming the write.
                return parameter->SetValueWithFloat(value);
            });
        model->value_listener = model->store->add_listener(
            [this](state::ParamID id, float value) {
                // A state restore's writes are not user edits.
                if (editor_ && !restoring_state_)
                    editor_->mirror->on_store_value_changed(id, value);
            },
            state::ListenerThread::Main);

        editor_ = std::move(model);
    }

    /// AAX parameter manager → editor store. The base class has already stored
    /// the new value by the time this runs, which is what lets ParameterMirror
    /// recognize the resulting store notification as an echo and drop it.
    void push_to_editor_store(AAX_CParamID parameter_id, double normalized) {
        if (!editor_ || !parameter_id) {
            return;
        }
        state::ParamID id = 0;
        if (!param_id_for_aax_id(definition_, parameter_id, id)) {
            return;  // AAX's own master-bypass control has no store parameter
        }
        editor_->store->set_normalized(id, static_cast<float>(normalized));
    }

    EntryConfig config_{};
    PluginDefinition definition_{};
    std::string init_error_;
    std::unique_ptr<EditorBinding> editor_;
    bool editor_init_failed_ = false;
    InstanceState* algorithm_ = nullptr;           ///< under binding_mutex()
    std::array<uint32_t, 8> host_update_counts_{}; ///< per AAX_EUpdateSource
    std::function<void()> editor_invalidation_;    ///< EditorHost hook

    // Processor state, under state_mutex_ (recursive: a restore can re-enter
    // through the Processor's own parameter writes).
    mutable std::recursive_mutex state_mutex_;
    std::optional<std::vector<std::uint8_t>> retained_state_;
    mutable std::vector<std::uint8_t> saved_chunk_; ///< sized by GetChunkSize
    mutable bool has_plugin_state_ = false;         ///< latched: a chunk exists
    /// The bound processor's state when it refused retained_state_.
    std::optional<std::vector<std::uint8_t>> rejected_baseline_;
    bool restoring_state_ = false;

    friend void on_algorithm_instance_destroyed(EffectParameters&, InstanceState&);
};

void on_algorithm_instance_destroyed(EffectParameters& model, InstanceState& instance) {
    model.on_algorithm_destroyed(instance);
}

int32_t AAX_CALLBACK instance_init(const AlgorithmContext* context,
                                   AAX_EComponentInstanceInitAction action)
{
    if (!context || !context->private_data) {
        return 0;
    }

    switch (action) {
        case AAX_eComponentInstanceInitAction_RemovingInstance:
            runtime::log_info("AAX host: instance_init RemovingInstance");
            destroy_instance(context->private_data);
            break;
        case AAX_eComponentInstanceInitAction_AddingNewInstance:
            runtime::log_info("AAX host: instance_init AddingNewInstance");
            // ResetFieldData normally constructs this before the callback;
            // retain that state and repair hosts that skip the reset hook.
            if (!construct_instance(context->private_data)) {
                return -1;
            }
            break;
        case AAX_eComponentInstanceInitAction_ResetInstance:
            runtime::log_info("AAX host: instance_init ResetInstance");
            // AAX reuses the same private block for reset. Re-prepare the DSP
            // object in place rather than recreating it: the editor may be
            // bound to this Processor, and release()+prepare() is the same
            // clean start every other format gives a reset.
            if (auto* instance = context->private_data->instance) {
                instance->reset_for_reuse();
            } else if (!construct_instance(context->private_data)) {
                return -1;
            }
            break;
        default:
            break;
    }

    return 0;
}

void AAX_CALLBACK process_callback(AlgorithmContext* const instances_begin[],
                                   const void* instances_end)
{
    // Flush denormals to zero for the whole render callback so quiet tails in
    // recursive filter/reverb/feedback state can't stall the host's audio
    // thread, then restore its prior FP mode on scope exit. See
    // docs/guides/dsp-threading.md "Numeric mode".
    pulp::signal::ScopedFlushDenormals flush_denormals;

    const AlgorithmContext* const* current = instances_begin;
    const AlgorithmContext* const* end = static_cast<const AlgorithmContext* const*>(instances_end);
    while (current != end) {
        auto* context = *current++;
        if (!context || !context->private_data) {
            continue;
        }

        auto* block = context->private_data;
        if (!block->instance) {
            continue;
        }

        auto& state = *block->instance;
        if (!state.processor || state.definition.components.empty()) {
            continue;
        }
        const auto& definition = state.definition;

        const int sample_count = context->buffer_length ? std::max(0, *context->buffer_length) : 0;
        const double sample_rate = context->sample_rate ? static_cast<double>(*context->sample_rate) : 48000.0;

        const auto& component = state.layout();
        // One atomic, never a wait. While a state restore holds the gate this
        // block passes through like a bypassed one.
        const auto render_lock = state.restore_gate.lock_for_render();
        if (!render_lock) {
            if (component.main_output_channels > 0 && context->audio_output) {
                boundary::render_bypass_passthrough(
                    state.bypass, context->audio_output, component.main_output_channels,
                    context->audio_input, component.main_input_channels,
                    static_cast<std::uint32_t>(sample_count));
            }
            continue;
        }
        state.sync_from_packet(definition, context->parameter_packet);
        state.ensure_prepared(sample_rate,
                              sample_count,
                              component.main_input_channels,
                              component.main_output_channels);

        // Defensive backstop only: ensure_prepared() above grew the scratch to
        // cover this block, so prepared_max_buffer >= sample_count and this
        // clamp is normally a no-op. It fires (clamp + zero-fill the tail below)
        // only if a prepare() could not grow (e.g. allocation failure), keeping
        // the processed region inside the scratch that actually exists rather
        // than overrunning it. Shares the clamp helper with CLAP/VST3.
        const int process_count =
            clamp_block_to_prepared_max(sample_count, state.prepared_max_buffer);

        state.input_ptrs.clear();
        if (component.main_input_channels > 0 && context->audio_input) {
            state.input_ptrs.reserve(static_cast<std::size_t>(component.main_input_channels));
            for (int ch = 0; ch < component.main_input_channels; ++ch) {
                state.input_ptrs.push_back(context->audio_input[ch]);
            }
        }

        state.output_ptrs.clear();
        if (component.main_output_channels > 0 && context->audio_output) {
            state.output_ptrs.reserve(static_cast<std::size_t>(component.main_output_channels));
            for (int ch = 0; ch < component.main_output_channels; ++ch) {
                state.output_ptrs.push_back(context->audio_output[ch]);
            }
        }

        audio::BufferView<const float> audio_in;
        if (!state.input_ptrs.empty()) {
            audio_in = audio::BufferView<const float>(state.input_ptrs.data(),
                                                      state.input_ptrs.size(),
                                                      static_cast<std::size_t>(process_count));
        }

        audio::BufferView<float> audio_out;
        if (!state.output_ptrs.empty()) {
            audio_out = audio::BufferView<float>(state.output_ptrs.data(),
                                                 state.output_ptrs.size(),
                                                 static_cast<std::size_t>(process_count));
        }

        std::optional<audio::BufferView<const float>> sidechain_view;
        state.sidechain_ptrs.clear();
        if (component.sidechain_channels > 0
            && context->sidechain_start_index
            && *context->sidechain_start_index > 0
            && context->audio_input)
        {
            state.sidechain_ptrs.push_back(context->audio_input[*context->sidechain_start_index]);
            sidechain_view.emplace(state.sidechain_ptrs.data(),
                                   state.sidechain_ptrs.size(),
                                   static_cast<std::size_t>(process_count));
            state.processor->set_sidechain(&*sidechain_view);
        } else {
            state.processor->set_sidechain(nullptr);
        }

        state.midi_in.clear();
        state.midi_in.clear_sysex();
        state.midi_out.clear();
        state.midi_out.clear_sysex();
        if (definition.supports_midi_input) {
            decode_midi_node(context->midi_input_node, &state.midi_in);
        }

        const auto process_mode =
            process_mode_from_packet(definition, context->parameter_packet);
        ProcessContext process_context{
            .sample_rate = sample_rate,
            .num_samples = process_count,
            .process_mode = process_mode,
            .render_speed_hint = process_mode == ProcessMode::Offline
                ? RenderSpeedHint::FasterThanRealtime
                : RenderSpeedHint::Realtime,
        };
        if (definition.uses_transport && context->transport_node) {
            read_transport(context->transport_node->GetTransport(), &process_context);
        }

        const bool bypass = context->parameter_packet && context->parameter_packet[0] >= 0.5f;
        if (bypass) {
            if (component.main_output_channels > 0) {
                // Copy main input → main output latency-compensated through the
                // shared dry-delay line so the bypassed dry signal stays aligned
                // with the host's PDC on the wet path (channels beyond the
                // boundary ceiling fall back to an undelayed copy uniformly);
                // an absent input bus (main_input_channels == 0) yields silence.
                boundary::render_bypass_passthrough(
                    state.bypass, context->audio_output,
                    component.main_output_channels, context->audio_input,
                    component.main_input_channels,
                    static_cast<std::uint32_t>(process_count));
            }
            if (definition.supports_midi_output) {
                copy_midi(state.midi_in, state.midi_out);
            }
        } else {
            // Adapter-owned DSP region: MIDI buffers are pre-reserved +
            // capacity-limited, the pointer scratch is pre-reserved, and the
            // Processor honours the no-alloc contract — so this must not
            // allocate. The tripwire (test builds / sanitizers) traps any stray
            // allocation. Matches CLAP/VST3/AU.
            pulp::runtime::ScopedNoAlloc no_alloc_guard;
            state.processor->process(audio_out, audio_in, state.midi_in, state.midi_out, process_context);
        }

        // Zero the un-processable tail on every main output channel when the
        // block was clamped, so the host reads clean silence past the prepared
        // max rather than uninitialised memory.
        if (sample_count > process_count && component.main_output_channels > 0
            && context->audio_output) {
            for (int ch = 0; ch < component.main_output_channels; ++ch) {
                if (context->audio_output[ch]) {
                    std::fill_n(context->audio_output[ch] + process_count,
                                sample_count - process_count, 0.0f);
                }
            }
        }

        if (definition.supports_midi_output) {
            encode_midi_node(context->midi_output_node, state.midi_out);
        }
        state.processor->set_sidechain(nullptr);
    }
}

AAX_Result add_component_ports(AAX_IComponentDescriptor* component,
                               const PluginDefinition& definition,
                               const ComponentLayout& layout)
{
    if (layout.main_input_channels > 0 || layout.sidechain_channels > 0) {
        auto result = component->AddAudioIn(kAudioInputField);
        if (result != AAX_SUCCESS) return result;
    }
    if (layout.main_output_channels > 0) {
        auto result = component->AddAudioOut(kAudioOutputField);
        if (result != AAX_SUCCESS) return result;
    }

    if (auto result = component->AddAudioBufferLength(kBufferLengthField); result != AAX_SUCCESS) return result;
    if (auto result = component->AddSampleRate(kSampleRateField); result != AAX_SUCCESS) return result;
    if (auto result = component->AddDataInPort(
            kParameterPacketField,
            static_cast<uint32_t>(definition.packet_float_count * sizeof(float)),
            AAX_eDataInPortType_Buffered);
        result != AAX_SUCCESS)
    {
        return result;
    }
    if (auto result = component->AddPrivateData(kPrivateDataField, sizeof(PrivateDataBlock)); result != AAX_SUCCESS) {
        return result;
    }

    if (definition.uses_transport) {
        if (auto result = component->AddMIDINode(kTransportField,
                                                 AAX_eMIDINodeType_Transport,
                                                 "Transport",
                                                 0);
            result != AAX_SUCCESS)
        {
            return result;
        }
    }

    if (layout.sidechain_channels > 0) {
        if (auto result = component->AddSideChainIn(kSidechainIndexField); result != AAX_SUCCESS) return result;
    }

    if (definition.supports_midi_input) {
        if (auto result = component->AddMIDINode(kMidiInputField,
                                                 AAX_eMIDINodeType_LocalInput,
                                                 "MIDI In",
                                                 0xffffu);
            result != AAX_SUCCESS)
        {
            return result;
        }
    }

    if (definition.supports_midi_output) {
        if (auto result = component->AddMIDINode(kMidiOutputField,
                                                 AAX_eMIDINodeType_LocalOutput,
                                                 "MIDI Out",
                                                 0xffffu);
            result != AAX_SUCCESS)
        {
            return result;
        }
    }

    return AAX_SUCCESS;
}

AAX_Result add_component_process(AAX_IComponentDescriptor* component,
                                 const PluginDefinition& definition, const ComponentLayout& layout,
                                 bool has_client_gui) {
    auto* properties = component->NewPropertyMap();
    if (!properties) {
        return AAX_ERROR_UNIMPLEMENTED;
    }

    auto add = [&](AAX_EProperty property, AAX_CPropertyValue value) {
        return properties->AddProperty(property, value);
    };

    if (auto result = add(AAX_eProperty_ManufacturerID,
                          static_cast<AAX_CPropertyValue>(definition.codes.manufacturer_id));
        result != AAX_SUCCESS) return result;
    if (auto result = add(AAX_eProperty_ProductID,
                          static_cast<AAX_CPropertyValue>(definition.codes.product_id));
        result != AAX_SUCCESS) return result;
    if (auto result = add(AAX_eProperty_PlugInID_Native,
                          static_cast<AAX_CPropertyValue>(layout.native_plugin_id));
        result != AAX_SUCCESS) return result;
    if (auto result = add(AAX_eProperty_InputStemFormat,
                          static_cast<AAX_CPropertyValue>(stem_to_aax(layout.input_stem)));
        result != AAX_SUCCESS) return result;
    if (auto result = add(AAX_eProperty_OutputStemFormat,
                          static_cast<AAX_CPropertyValue>(stem_to_aax(layout.output_stem)));
        result != AAX_SUCCESS) return result;
    if (auto result = add(AAX_eProperty_LatencyContribution,
                          static_cast<AAX_CPropertyValue>(
                              aax_reported_latency(definition.latency_samples)));
        result != AAX_SUCCESS) return result;
    if (auto result = add(AAX_eProperty_CanBypass, 1); result != AAX_SUCCESS) return result;
    if (auto result = add(AAX_eProperty_Constraint_MultiMonoSupport, 0); result != AAX_SUCCESS) return result;
    // Tell Pro Tools where the AAX process object must live.  In particular,
    // custom-editor components need the data model and process proc on the
    // same host location; omitting this leaves host placement ambiguous and
    // can make editor attach/resize behavior host-version dependent.
    if (auto result = add(AAX_eProperty_Constraint_Location, AAX_eConstraintLocationMask_DataModel);
        result != AAX_SUCCESS)
        return result;
    // AAX's UsesClientGUI flag belongs to the component property map.  Keep
    // it explicit for both lanes so a GUI build cannot be mistaken for a
    // host-generated parameter strip (and vice versa).
    if (auto result = add(AAX_eProperty_UsesClientGUI, has_client_gui ? 0 : 1);
        result != AAX_SUCCESS)
        return result;
    if (definition.supports_sidechain) {
        if (auto result = add(AAX_eProperty_SupportsSideChainInput, 1); result != AAX_SUCCESS) return result;
        if (auto result = add(AAX_eProperty_SideChainStemFormat,
                              static_cast<AAX_CPropertyValue>(AAX_eStemFormat_Mono));
            result != AAX_SUCCESS) return result;
    }

    return component->AddProcessProc_Native<AlgorithmContext>(
        &process_callback,
        properties,
        &instance_init);
}

} // namespace

IACFUnknown* create_effect_parameters(const EntryConfig& config) {
    return static_cast<IACFUnknown*>(new EffectParameters(config));
}

namespace testing {

std::size_t private_data_block_size() {
    return sizeof(PrivateDataBlock);
}

AAX_Result reset_private_data(IACFUnknown* model, void* block, std::size_t size) {
    auto* parameters = static_cast<EffectParameters*>(model);
    if (!parameters)
        return AAX_ERROR_NULL_OBJECT;
    return parameters->ResetFieldData(kPrivateDataField, block, static_cast<uint32_t>(size));
}

int32_t instance_init_for_test(void* block, AAX_EComponentInstanceInitAction action) {
    AlgorithmContext context;
    context.private_data = static_cast<PrivateDataBlock*>(block);
    return instance_init(&context, action);
}

Processor* algorithm_processor(void* block) {
    auto* data = static_cast<PrivateDataBlock*>(block);
    if (!data || data->magic != PrivateDataBlock::kMagic || !data->instance)
        return nullptr;
    return data->instance->processor.get();
}

state::StateStore* algorithm_store(void* block) {
    auto* data = static_cast<PrivateDataBlock*>(block);
    if (!data || data->magic != PrivateDataBlock::kMagic || !data->instance)
        return nullptr;
    return &data->instance->store;
}

std::size_t select_layout_for_test(const std::vector<ComponentLayout>& components,
                                   StemKind input_stem, StemKind output_stem) {
    return select_component_layout(components, input_stem, output_stem);
}

void adopt_layout_for_test(void* block, StemKind input_stem, StemKind output_stem,
                           double sample_rate) {
    auto* data = static_cast<PrivateDataBlock*>(block);
    if (data && data->magic == PrivateDataBlock::kMagic && data->instance) {
        data->instance->adopt_host_layout(input_stem, output_stem, sample_rate);
    }
}

std::size_t instance_component_index(void* block) {
    auto* data = static_cast<PrivateDataBlock*>(block);
    return (data && data->magic == PrivateDataBlock::kMagic && data->instance)
               ? data->instance->component_index
               : 0;
}

bool render_for_test(void* block, float** inputs, float** outputs, int frames, double sample_rate) {
    auto* data = static_cast<PrivateDataBlock*>(block);
    if (!data || data->magic != PrivateDataBlock::kMagic || !data->instance) {
        return false;
    }
    int32_t length = frames;
    AAX_CSampleRate rate = static_cast<AAX_CSampleRate>(sample_rate);
    AlgorithmContext context;
    context.audio_input = inputs;
    context.audio_output = outputs;
    context.buffer_length = &length;
    context.sample_rate = &rate;
    context.private_data = data;
    AlgorithmContext* contexts[1] = {&context};
    process_callback(contexts, contexts + 1);
    return true;
}

int pending_latency_report_for_test(IACFUnknown* model) {
    auto* parameters = static_cast<EffectParameters*>(model);
    return parameters ? parameters->pending_latency_report() : -1;
}

EditorHost* editor_host(IACFUnknown* model) {
    return static_cast<EffectParameters*>(model);
}

AAX_Result effect_init_for_test(IACFUnknown* model) {
    auto* parameters = static_cast<EffectParameters*>(model);
    return parameters ? parameters->EffectInit() : AAX_ERROR_NULL_OBJECT;
}

AAX_IEffectParameters* effect_parameters(IACFUnknown* model) {
    return static_cast<EffectParameters*>(model);
}

} // namespace testing

AAX_Result get_effect_descriptions(AAX_ICollection* out_collection,
                                   const EntryConfig& config,
                                   AAXCreateObjectProc create_proc,
                                   AAXCreateObjectProc create_gui_proc)
{
    if (!out_collection || !create_proc) {
        return AAX_ERROR_UNIMPLEMENTED;
    }

    auto result = build_plugin_definition(config.factory, config.codes);
    if (!result.ok) {
        return AAX_ERROR_UNIMPLEMENTED;
    }
    const auto& definition = result.definition;

    if (auto status = out_collection->SetManufacturerName(definition.descriptor.manufacturer.c_str());
        status != AAX_SUCCESS)
    {
        return status;
    }

    if (auto status = out_collection->AddPackageName(definition.descriptor.name.c_str()); status != AAX_SUCCESS) {
        return status;
    }
    const auto short_package_name = truncate_copy(definition.descriptor.name, 16);
    if (short_package_name != definition.descriptor.name) {
        if (auto status = out_collection->AddPackageName(short_package_name.c_str()); status != AAX_SUCCESS) {
            return status;
        }
    }

    if (auto status = out_collection->SetPackageVersion(pack_semver(definition.descriptor.version));
        status != AAX_SUCCESS)
    {
        return status;
    }

    auto* effect = out_collection->NewDescriptor();
    if (!effect) {
        return AAX_ERROR_UNIMPLEMENTED;
    }

    if (auto status = effect->AddName(definition.descriptor.name.c_str()); status != AAX_SUCCESS) {
        return status;
    }
    const auto short_effect_name = truncate_copy(definition.descriptor.name, 31);
    if (short_effect_name != definition.descriptor.name) {
        if (auto status = effect->AddName(short_effect_name.c_str()); status != AAX_SUCCESS) {
            return status;
        }
    }

    if (auto status = effect->AddCategory(category_to_aax(definition.descriptor.category)); status != AAX_SUCCESS) {
        return status;
    }
    if (auto status = effect->SetRole(AAX_ePlugInRole_InsertOrAudioSuite); status != AAX_SUCCESS) {
        return status;
    }
    if (auto status = effect->AddProcPtr(reinterpret_cast<void*>(create_proc),
                                         kAAX_ProcPtrID_Create_EffectParameters);
        status != AAX_SUCCESS)
    {
        return status;
    }

    // The custom editor. Registering this proc is what makes Pro Tools
    // instantiate a plug-in GUI at all; with only the parameters proc above the
    // host falls back to its auto-generated parameter strip, whatever the
    // plug-in's create_view() would have drawn.
    if (create_gui_proc) {
        if (auto status = effect->AddProcPtr(reinterpret_cast<void*>(create_gui_proc),
                                             kAAX_ProcPtrID_Create_EffectGUI);
            status != AAX_SUCCESS)
        {
            return status;
        }
    }

    if (auto* effect_properties = effect->NewPropertyMap()) {
        if (auto status = effect_properties->AddProperty(AAX_eProperty_SupportsSaveRestore, 1);
            status != AAX_SUCCESS)
        {
            return status;
        }
        if (auto status = effect_properties->AddProperty(AAX_eProperty_UsesTransport,
                                                         definition.uses_transport ? 1 : 0);
            status != AAX_SUCCESS)
        {
            return status;
        }
        // A no-GUI entry deliberately uses Pro Tools' host-generated
        // parameter strip. The property is a request for the host-generated
        // GUI (despite its historical name), so it must be true when the
        // custom EffectGUI proc is absent. A custom-editor entry leaves this
        // effect-level property unset and advertises UsesClientGUI = 0 on its
        // process property map below.
        if (!create_gui_proc) {
            if (auto status = effect_properties->AddProperty(AAX_eProperty_UsesClientGUI, 1);
                status != AAX_SUCCESS) {
                return status;
            }
        }
        if (auto status = effect->SetProperties(effect_properties); status != AAX_SUCCESS) {
            return status;
        }
    }

    for (const auto& component_layout : definition.components) {
        auto* component = effect->NewComponentDescriptor();
        if (!component) {
            return AAX_ERROR_UNIMPLEMENTED;
        }
        if (auto status = add_component_ports(component, definition, component_layout); status != AAX_SUCCESS) {
            return status;
        }
        if (auto status = add_component_process(component, definition, component_layout,
                                                create_gui_proc != nullptr);
            status != AAX_SUCCESS) {
            return status;
        }
        if (auto status = effect->AddComponent(component); status != AAX_SUCCESS) {
            return status;
        }
    }

    return out_collection->AddEffect(definition.descriptor.bundle_id.c_str(), effect);
}

} // namespace pulp::format::aax
