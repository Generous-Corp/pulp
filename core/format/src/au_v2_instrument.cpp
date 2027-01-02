// Audio Unit v2 instrument adapter for Pulp
// Uses Apple's AudioUnitSDK MusicDeviceBase for AU instruments (aumu type)
// Handles MIDI note events and renders audio output; an instrument that
// declares input buses also receives a main input and a side chain.

#include <AudioToolbox/AudioToolbox.h> // kAudioUnitProperty_CocoaUI, AudioUnitCocoaViewInfo
#include <AudioUnitSDK/AUOutputElement.h>
#include <AudioUnitSDK/AUPlugInDispatch.h>
#include <mach/mach_time.h>
#include <optional>

#include <pulp/format/au_v2_instrument.hpp>
#include "cf_track_info.hpp"
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/au_v2_adapter.hpp>  // kPulpEditorContextProperty, PulpEditorContext, fill_cocoa_view_info
#include <pulp/format/detail/playhead_diff.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>

#include <array>
#include <cstring>
#include <span>
#include <pulp/runtime/plugin_instance_hooks.hpp>

namespace pulp::format::au {

namespace {
// Number of AU output elements to hand the MusicDeviceBase base constructor.
// The base ctor stores the count and CreateElements() materialises exactly that
// many output elements, so the count MUST be known before the base runs — hence
// the processor is created first and its descriptor read here. Falls back to a
// single output bus if no processor exists.
UInt32 output_element_count(const Processor* processor) {
    if (!processor)
        return 1;
    const auto desc = processor->descriptor();
    const std::size_t declared = desc.output_buses.size();
    const std::size_t count = instrument_output_element_count(desc);
    if (declared > count) {
        // instrument_output_element_count clamps to BusBufferSet::kMaxBuses
        // because Render() only fills that many output views. Advertising the
        // extra elements would leave permanently silent buses in the host, so
        // surface the truncation instead of dropping the buses silently.
        runtime::log_warn(
            "AU v2 instrument: descriptor declares {} output buses but the AU "
            "render path supports at most {}; clamping to {} output element(s). "
            "Output buses beyond the cap are dropped and would never receive "
            "audio.",
            declared, count, count);
    }
    return static_cast<UInt32>(count);
}

// Number of AU input elements to hand the base constructor, read from the same
// processor as the output count: 0 for the classic synth, 1 for a main input, 2
// for main input plus side chain. MusicDeviceBase never pulls an input element
// on its own, so Render() pulls every element advertised here.
UInt32 input_element_count(const Processor* processor) {
    if (!processor)
        return 0;
    return instrument_input_element_count(processor->descriptor());
}

// Creates the processor and publishes its runtime context before anything
// else calls into it: the base-class initializer reads descriptor() for the
// element counts.
std::unique_ptr<Processor> create_au_v2_processor(ProcessorFactory factory) {
    auto processor = factory ? factory() : nullptr;
    if (processor) {
        processor->set_runtime_context(
            make_runtime_context(WrapperFormat::au_v2, Embedding::plugin));
        // Per-plug-in process setup (the GPU device layer's Dawn bootstrap) first.
        runtime::notify_plugin_instance_created(processor->descriptor().bundle_id);
    }
    return processor;
}
}  // namespace

PulpAUInstrument::PulpAUInstrument(AudioComponentInstance ci)
    : PulpAUInstrument(ci, registered_factory())
{
}

PulpAUInstrument::PulpAUInstrument(AudioComponentInstance ci, ProcessorFactory factory)
    : PulpAUInstrument(ci, create_au_v2_processor(factory), static_cast<bool>(factory)) {}

PulpAUInstrument::PulpAUInstrument(AudioComponentInstance ci, std::unique_ptr<Processor> processor,
                                   bool has_factory)
    : MusicDeviceBase(ci, /*numInputs=*/input_element_count(processor.get()),
                      /*numOutputs=*/output_element_count(processor.get()),
                      /*numGroups=*/0) {
    if (has_factory) {
        processor_ = std::move(processor);
        render_context_.bind(processor_.get());
        if (processor_) {
            processor_->set_state_store(&store_);
            processor_->define_parameters(store_);
            request_editor_prewarm(*processor_);
            // Cache the immutable descriptor once so the render path can view its
            // bus-name strings without copying it per block (which would allocate
            // on the audio thread).
            descriptor_ = processor_->descriptor();
            has_input_element_ = instrument_input_element_count(descriptor_) > 0;
            has_sidechain_element_ =
                has_input_element_ && effect_has_sidechain_element(descriptor_);
            // MIDI output reaches the host's MIDIOutputCallback exactly when the
            // descriptor declares produces_midi (see plugin_produces_midi()), so
            // that is the claim a panic can make about reaching downstream
            // devices.
            panic_state_ = processor_->panic_state();
            panic_state_->attach(descriptor_.produces_midi);
            // Discover the plug-in's bundled factory presets. Empty for a
            // plug-in that ships none, and for any build not loaded from a
            // bundle (a unit-test binary, a standalone host).
            factory_presets_.bind(store_, descriptor_.manufacturer, descriptor_.name);

            // Materialise the output elements now (guarded/idempotent — DoInitialize
            // calls CreateElements() again later as a no-op) so each declared bus's
            // channel count is set from the descriptor before the host queries
            // stream formats. The default AU IO element is stereo; only a bus that
            // declares a different width needs adjusting, and for non-interleaved
            // float only mChannelsPerFrame changes.
            CreateElements();
            const UInt32 n_elements = Outputs().GetNumberOfElements();
            for (UInt32 e = 0;
                 e < n_elements && e < descriptor_.output_buses.size(); ++e) {
                const int ch = descriptor_.output_buses[e].default_channels;
                if (ch <= 0) continue;
                AudioStreamBasicDescription asbd = GetOutput(e)->GetStreamFormat();
                if (asbd.mChannelsPerFrame != static_cast<UInt32>(ch)) {
                    asbd.mChannelsPerFrame = static_cast<UInt32>(ch);
                    GetOutput(e)->SetStreamFormat(asbd);
                }
            }
            // Input elements take their declared widths the same way. Element
            // 1 is the side chain and carries the name hosts key their
            // side-chain UI on (Logic's Side Chain pop-up).
            const UInt32 n_inputs = Inputs().GetNumberOfElements();
            for (UInt32 e = 0; e < n_inputs && e < descriptor_.input_buses.size(); ++e) {
                const int ch = descriptor_.input_buses[e].default_channels;
                if (ch <= 0)
                    continue;
                const auto cap = static_cast<int>(boundary::kBoundaryMaxChannels);
                auto& element = Input(e);
                AudioStreamBasicDescription asbd = element.GetStreamFormat();
                asbd.mChannelsPerFrame = static_cast<UInt32>(ch > cap ? cap : ch);
                element.SetStreamFormat(asbd);
                if (e == kSidechainInputElement) {
                    if (CFStringRef name = CFStringCreateWithCString(
                            kCFAllocatorDefault, kSidechainElementName, kCFStringEncodingUTF8)) {
                        element.SetName(name); // SetName retains
                        CFRelease(name);
                    }
                }
            }

            // Resolve host accommodations once so GetLatency() can apply
            // the same policy-gated clamp as the effect adapter.
            const auto& host_info = processor_->runtime_context().host;
            host_quirks_ = resolved_quirks(host_info.type, host_info.version);

            for (const auto& param : store_.all_params()) {
                Globals()->SetParameter(
                    static_cast<AudioUnitParameterID>(param.id),
                    param.range.default_value);
            }

            // Editor -> host parameter path: gesture brackets + value-change
            // notification, wired once through the shared AU v2 bridge.
            wire_host_parameter_bridge(store_, GetComponentInstance(),
                                               ui_push_listener_);
            state_keeper_.start();
            state_dirty_.start(*processor_, [this] {
                // A PresentPreset notice during a gesture can end the host's
                // automation write, so take() waits a while for it to close.
                if (!state_dirty_.take(store_.open_gesture_count() != 0))
                    return;
                state_keeper_.change_reported(true);
                // Apple documents no "state changed" notice. ClassInfo is the saved
                // state; some hosts act only on PresentPreset.
                PropertyChanged(kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0);
                PropertyChanged(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0);
            });
            parameter_display_names_.start(
                store_, [this](state::ParamID id) {
                    PropertyChanged(
                        kAudioUnitProperty_ParameterInfo,
                        kAudioUnitScope_Global,
                        static_cast<AudioUnitElement>(id));
                });
        }
    }
}

OSStatus PulpAUInstrument::GetParameter(AudioUnitParameterID inID,
                                        AudioUnitScope inScope,
                                        AudioUnitElement inElement, Float32& outValue)
{
    if (inScope == kAudioUnitScope_Global &&
        store_.info(static_cast<state::ParamID>(inID)) != nullptr) {
        outValue = store_.get_value(static_cast<state::ParamID>(inID));
        return noErr;
    }
    return MusicDeviceBase::GetParameter(inID, inScope, inElement, outValue);
}

OSStatus PulpAUInstrument::SetParameter(AudioUnitParameterID inID,
                                        AudioUnitScope inScope,
                                        AudioUnitElement inElement, Float32 inValue,
                                        UInt32 inBufferOffsetInFrames)
{
    if (inScope == kAudioUnitScope_Global &&
        store_.info(static_cast<state::ParamID>(inID)) != nullptr) {
        ScopedHostParamWrite host_write;
        store_.set_value_rt(static_cast<state::ParamID>(inID), inValue);
        return noErr;
    }
    return MusicDeviceBase::SetParameter(inID, inScope, inElement, inValue,
                                         inBufferOffsetInFrames);
}

OSStatus PulpAUInstrument::GetParameterList(AudioUnitScope inScope,
                                            AudioUnitParameterID* outParameterList,
                                            UInt32& outNumParameters)
{
    return fill_parameter_list(store_, inScope, outParameterList,
                                       outNumParameters);
}

OSStatus PulpAUInstrument::GetParameterInfo(AudioUnitScope inScope,
                                            AudioUnitParameterID inParameterID,
                                            AudioUnitParameterInfo& outParameterInfo)
{
    return fill_parameter_info(store_, inScope, inParameterID, outParameterInfo,
                               /*advertise_value_strings=*/true);
}

OSStatus PulpAUInstrument::GetParameterValueStrings(AudioUnitScope inScope,
                                                    AudioUnitParameterID inParameterID,
                                                    CFArrayRef* outStrings) {
    return fill_parameter_value_strings(store_, inScope, inParameterID, outStrings);
}

OSStatus PulpAUInstrument::GetPropertyInfo(AudioUnitPropertyID inID, AudioUnitScope inScope,
                                           AudioUnitElement inElement, UInt32& outDataSize,
                                           bool& outWritable)
{
    if (inID == kAudioUnitProperty_AUHostIdentifier)
        return detail::au_host_identifier_info(inScope, outDataSize, outWritable);
    if (inID == kAudioUnitProperty_OfflineRender)
        return offline_render_.property_info(inScope, outDataSize, outWritable);
    if (inID == kAudioUnitProperty_ParameterClumpName)
        return fill_parameter_clump_property_info(store_, inScope, outDataSize,
                                                  outWritable);
    if (inID == kAudioUnitProperty_RenderContextObserver)
        return render_context_.property_info(inScope, inElement, outDataSize, outWritable);
    if (inID == kAudioUnitProperty_MIDIOutputCallbackInfo && plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(CFArrayRef);
        outWritable = false; // read: the host queries the output name list
        return noErr;
    }
    if (inID == kAudioUnitProperty_MIDIOutputCallback && plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AUMIDIOutputCallbackStruct);
        outWritable = true; // write: the host installs the delivery callback
        return noErr;
    }
    if (inID == kAudioUnitProperty_SupportsMPE)
        return fill_supports_mpe_property_info(descriptor_.effective_capabilities().supports_mpe,
                                               inScope, outDataSize, outWritable);
    if (inID == kPulpEditorContextProperty) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (inElement != 0) return kAudioUnitErr_InvalidElement;
        outDataSize = sizeof(PulpEditorContext);
        outWritable = false;
        return noErr;
    }
    if (inID == kAudioUnitProperty_CocoaUI && g_cocoa_view_info_filler) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AudioUnitCocoaViewInfo);
        outWritable = false;
        return noErr;
    }
    // The target ParamID travels inside the in/out struct, so support is
    // advertised at global scope and the parameter is validated in GetProperty.
    if (inID == kAudioUnitProperty_ParameterStringFromValue) {
        if (inScope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AudioUnitParameterStringFromValue);
        outWritable = false;
        return noErr;
    }
    if (inID == kAudioUnitProperty_ParameterValueFromString) {
        if (inScope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AudioUnitParameterValueFromString);
        outWritable = false;
        return noErr;
    }
    return MusicDeviceBase::GetPropertyInfo(inID, inScope, inElement, outDataSize, outWritable);
}

OSStatus PulpAUInstrument::GetProperty(AudioUnitPropertyID inID, AudioUnitScope inScope,
                                       AudioUnitElement inElement, void* outData)
{
    if (inID == kAudioUnitProperty_OfflineRender)
        return offline_render_.get(inScope, outData);
    if (inID == kAudioUnitProperty_ParameterClumpName)
        return fill_parameter_clump_name(store_, inScope, outData);
    if (inID == kAudioUnitProperty_RenderContextObserver)
        return render_context_.get(inScope, inElement, outData);
    if (inID == kAudioUnitProperty_MIDIOutputCallbackInfo && plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        if (!outData)
            return kAudioUnitErr_InvalidProperty;
        // One MIDI output stream named after the plugin.
        *static_cast<CFArrayRef*>(outData) = make_midi_output_names(descriptor_.name.c_str());
        return noErr;
    }
    if (inID == kAudioUnitProperty_MIDIOutputCallback && plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        return midi_output_callback_.reflect(outData);
    }
    if (inID == kAudioUnitProperty_SupportsMPE)
        return fill_supports_mpe(descriptor_.effective_capabilities().supports_mpe, inScope,
                                 outData);
    if (inID == kPulpEditorContextProperty) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (inElement != 0) return kAudioUnitErr_InvalidElement;
        if (!outData) return kAudioUnitErr_InvalidProperty;
        auto* ctx = static_cast<PulpEditorContext*>(outData);
        ctx->processor = processor_.get();
        ctx->store = &store_;
        ctx->owner_alive = owner_alive_.capture();
        ctx->contract_sessions = &contract_sessions_;
        ctx->state_keeper = &state_keeper_;
        return noErr;
    }
    if (inID == kAudioUnitProperty_CocoaUI && g_cocoa_view_info_filler) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (!outData) return kAudioUnitErr_InvalidProperty;
        return g_cocoa_view_info_filler(outData) ? noErr : kAudioUnitErr_InvalidProperty;
    }
    if (inID == kAudioUnitProperty_ParameterStringFromValue) {
        if (inScope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        if (!outData)
            return kAudioUnitErr_InvalidProperty;
        return parameter_string_from_value(store_, outData);
    }
    if (inID == kAudioUnitProperty_ParameterValueFromString) {
        if (inScope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        if (!outData)
            return kAudioUnitErr_InvalidProperty;
        return parameter_value_from_string(store_, outData);
    }
    return MusicDeviceBase::GetProperty(inID, inScope, inElement, outData);
}

bool PulpAUInstrument::plugin_produces_midi() const noexcept {
    return processor_ && descriptor_.produces_midi;
}

void PulpAUInstrument::PropertyChanged(AudioUnitPropertyID inID, AudioUnitScope inScope,
                                       AudioUnitElement inElement) {
    if (inID == kAudioUnitProperty_ContextName && processor_)
        processor_->set_host_track_info(detail::track_info_from_context_name(GetContextName()));
    ausdk::MusicDeviceBase::PropertyChanged(inID, inScope, inElement);
}

OSStatus PulpAUInstrument::SetProperty(AudioUnitPropertyID inID, AudioUnitScope inScope,
                                       AudioUnitElement inElement, const void* inData,
                                       UInt32 inDataSize)
{
    if (inID == kAudioUnitProperty_AUHostIdentifier)
        return detail::set_au_host_identifier(processor_.get(), inScope, inData, inDataSize);
    if (inID == kAudioUnitProperty_OfflineRender)
        return offline_render_.set(inScope, inData, inDataSize);
    // The host installs (or clears) the MIDI-output callback on the main
    // thread; the render thread reads the published pair each block.
    if (inID == kAudioUnitProperty_MIDIOutputCallback && plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        return midi_output_callback_.publish(inData, inDataSize);
    }
    return MusicDeviceBase::SetProperty(inID, inScope, inElement, inData, inDataSize);
}

OSStatus PulpAUInstrument::Initialize()
{
    // An instrument with input elements publishes its (input, output) pairs
    // through SupportedNumChannels; MusicDeviceBase, unlike AUEffectBase,
    // never checks the negotiated formats against that table, so a host could
    // initialize the unit at a pair it advertised it does not support (auval
    // sets 3 in / 1 out and expects a refusal). Apply the same rule the
    // effect base applies, before the base allocates anything.
    if (has_input_element_ && Inputs().GetNumberOfElements() > 0) {
        const auto in_ch = static_cast<SInt16>(Input(0).GetStreamFormat().mChannelsPerFrame);
        const auto out_ch = static_cast<SInt16>(GetOutput(0)->GetStreamFormat().mChannelsPerFrame);
        const AUChannelInfo* table = nullptr;
        const UInt32 pairs = SupportedNumChannels(&table);
        bool supported = pairs == 0 || table == nullptr;
        for (UInt32 i = 0; i < pairs && !supported && table != nullptr; ++i) {
            const SInt16 want_in = table[i].inChannels;
            const SInt16 want_out = table[i].outChannels;
            if (want_in < 0 && want_out < 0) {
                supported = (want_in == -1 && want_out == -2) ||
                            (want_in == -2 && want_out == -1) ||
                            (want_in == -1 && want_out == -1 && in_ch == out_ch);
            } else {
                supported =
                    (want_in == -1 || want_in == in_ch) && (want_out == -1 || want_out == out_ch);
            }
        }
        if (!supported) {
            runtime::log_error("AU v2 instrument: {} input / {} output channels is not an "
                               "advertised configuration",
                               in_ch, out_ch);
            return kAudioUnitErr_FormatNotSupported;
        }
    }

    auto result = MusicDeviceBase::Initialize();
    if (result != noErr) return result;
    // A host offline-render write older than this session no longer applies.
    offline_render_.begin_session();

    // Input audio is delivered sample-for-sample against the output, so every
    // connected input element must run at the output rate. ChangeStreamFormat
    // keeps unconnected elements in step for a host that only configures the
    // output bus; an inactive element that still differs here (the host set
    // the output format directly) is re-seeded, since nothing reads it, while
    // an element fed by a connection or a render callback at another rate is
    // the host's explicit choice and is refused.
    if (has_input_element_) {
        const auto output_rate = GetOutput(0)->GetStreamFormat().mSampleRate;
        const UInt32 n_inputs = Inputs().GetNumberOfElements();
        for (UInt32 e = 0; e < n_inputs; ++e) {
            auto& element = Input(e);
            auto format = element.GetStreamFormat();
            if (format.mSampleRate == output_rate)
                continue;
            if (element.IsActive()) {
                runtime::log_error("AU v2 instrument: input element {} sample rate {} Hz "
                                   "does not match the output rate {} Hz",
                                   e, format.mSampleRate, output_rate);
                return kAudioUnitErr_FormatNotSupported;
            }
            format.mSampleRate = output_rate;
            element.SetStreamFormat(format);
        }
    }

    if (processor_) {
        PrepareContext ctx;
        ctx.sample_rate = GetOutput(0)->GetStreamFormat().mSampleRate;
        ctx.max_buffer_size = GetMaxFramesPerSlice();
        // The prepare width is the negotiated main input element, which a
        // host may leave at 0 for an optional input it never connects.
        ctx.input_channels = (has_input_element_ && Inputs().GetNumberOfElements() > 0)
                                 ? static_cast<int>(Input(0).GetStreamFormat().mChannelsPerFrame)
                                 : 0;
        ctx.output_channels = static_cast<int>(
            GetOutput(0)->GetStreamFormat().mChannelsPerFrame);
        processor_->prepare(ctx);
        // No Globals->store pull: store_ is the single source of truth (already
        // holds defaults or RestoreState's values). Pulling Globals here would
        // clobber a restored preset with construction defaults.
    }

    // Pre-reserve each output bus's channel-pointer vector to its declared width
    // so the per-block resize in Render() never grows a vector on the audio
    // thread. Only the elements the host actually created are reserved.
    const UInt32 n_out = Outputs().GetNumberOfElements();
    for (UInt32 e = 0; e < n_out && e < output_bus_ptrs_.size(); ++e) {
        const UInt32 ch = GetOutput(e)->GetStreamFormat().mChannelsPerFrame;
        output_bus_ptrs_[e].reserve(ch == 0 ? 2 : ch);
    }

    // MIDI and SysEx payload storage belongs to the adapter, not the audio
    // callback. Reserve the full bounded block shape before Render() starts and
    // make overflow lossy rather than permitting an RT allocation.
    // Room for a full block and for every release a skipped block left behind.
    midi_in_.reserve(kMaxEventsPerBlock + SkippedReleases::kMaxEvents, kMaxSysexPerBlock,
                     kMaxSysexPayloadBytes);
    skipped_releases_.clear();
    // MIDI queued in an earlier render session must not sound in this one.
    while (midi_in_queue_.try_pop()) {
    }
    while (sysex_in_queue_.try_pop()) {
    }
    midi_out_.reserve(kMaxEventsPerBlock, kMaxSysexPerBlock, kMaxSysexPayloadBytes);
    midi_in_.set_realtime_capacity_limit(true);
    midi_out_.set_realtime_capacity_limit(true);

    block_timing_.mark_discontinuity();

    runtime::log_info("AU v2 instrument: initialized at {} Hz, {} input element(s), "
                      "{} output bus(es)",
                      GetOutput(0)->GetStreamFormat().mSampleRate, Inputs().GetNumberOfElements(),
                      Outputs().GetNumberOfElements());
    return noErr;
}

UInt32 PulpAUInstrument::SupportedNumChannels(const AUChannelInfo** outInfo) {
    if (!processor_)
        return 0;
    const UInt32 count = build_channel_info(descriptor_, channel_info_.data());
    if (outInfo)
        *outInfo = channel_info_.data();
    return count;
}

bool PulpAUInstrument::ValidFormat(AudioUnitScope inScope, AudioUnitElement inElement,
                                   const AudioStreamBasicDescription& inNewFormat) {
    if (!MusicDeviceBase::ValidFormat(inScope, inElement, inNewFormat))
        return false;
    if (inScope == kAudioUnitScope_Input && inElement == kSidechainInputElement) {
        return inNewFormat.mChannelsPerFrame >= 1 &&
               inNewFormat.mChannelsPerFrame <= boundary::kBoundaryMaxChannels;
    }
    return true;
}

OSStatus PulpAUInstrument::ChangeStreamFormat(AudioUnitScope inScope, AudioUnitElement inElement,
                                              const AudioStreamBasicDescription& inPrevFormat,
                                              const AudioStreamBasicDescription& inNewFormat) {
    const auto result =
        MusicDeviceBase::ChangeStreamFormat(inScope, inElement, inPrevFormat, inNewFormat);
    if (result != noErr)
        return result;

    // A rate change on the main output carries over to every unconnected
    // input element (a connected one takes its format from the connection), so
    // an optional input a host never touches still runs at the output rate.
    const bool main_output = inScope == kAudioUnitScope_Output && inElement == 0;
    if (main_output && has_input_element_ && inPrevFormat.mSampleRate != inNewFormat.mSampleRate) {
        const UInt32 n_inputs = Inputs().GetNumberOfElements();
        for (UInt32 e = 0; e < n_inputs; ++e) {
            auto& element = Input(e);
            if (element.HasConnection())
                continue;
            auto format = element.GetStreamFormat();
            if (format.mSampleRate == inNewFormat.mSampleRate)
                continue;
            format.mSampleRate = inNewFormat.mSampleRate;
            element.SetStreamFormat(format);
            PropertyChanged(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, e);
        }
    }
    return noErr;
}

OSStatus PulpAUInstrument::Reset(AudioUnitScope inScope, AudioUnitElement inElement) {
    const auto result = MusicDeviceBase::Reset(inScope, inElement);
    block_timing_.mark_discontinuity();
    return result;
}

void PulpAUInstrument::PreDestructor() {
    state_dirty_.stop();
    MusicDeviceBase::PreDestructor();
}

void PulpAUInstrument::Cleanup()
{
    // Leave the host's borrowed workgroup before the processor releases the
    // threads that joined it.
    render_context_.clear_after_render_resources();
    if (processor_) processor_->release();
    MusicDeviceBase::Cleanup();
}

bool PulpAUInstrument::StreamFormatWritable(AudioUnitScope scope, AudioUnitElement element)
{
    (void)element;
    // Formats are negotiated before Initialize, as AUEffectBase has it: a
    // write accepted while the unit is initialized would never be validated
    // (Initialize is a no-op on an initialized unit), which is how auval's
    // unsupported-pair probes slipped through with the input elements.
    return (scope == kAudioUnitScope_Output || scope == kAudioUnitScope_Input) && !IsInitialized();
}

bool PulpAUInstrument::CanScheduleParameters() const noexcept
{
    return true;
}

OSStatus PulpAUInstrument::HandleNoteOn(UInt8 inChannel, UInt8 inNoteNumber,
                                        UInt8 inVelocity, UInt32 inStartFrame)
{
    if (!IsInitialized())
        return kAudioUnitErr_Uninitialized;
    auto me = midi::MidiEvent::note_on(inChannel, inNoteNumber, inVelocity);
    me.sample_offset = static_cast<int32_t>(inStartFrame);
    midi_in_queue_.try_push(me); // lock-free; dropped if full (flood backstop)
    return noErr;
}

OSStatus PulpAUInstrument::HandleNoteOff(UInt8 inChannel, UInt8 inNoteNumber,
                                         UInt8 inVelocity, UInt32 inStartFrame)
{
    if (!IsInitialized())
        return kAudioUnitErr_Uninitialized;
    auto me = midi::MidiEvent::note_off(inChannel, inNoteNumber, inVelocity);
    me.sample_offset = static_cast<int32_t>(inStartFrame);
    midi_in_queue_.try_push(me);
    return noErr;
}

OSStatus PulpAUInstrument::HandleNonNoteEvent(UInt8 inStatus, UInt8 inChannel, UInt8 inData1,
                                              UInt8 inData2, UInt32 inStartFrame) {
    if (!IsInitialized())
        return kAudioUnitErr_Uninitialized;
    auto me = decode_midi_event(static_cast<uint8_t>(inStatus), static_cast<uint8_t>(inChannel),
                                static_cast<uint8_t>(inData1), static_cast<uint8_t>(inData2));
    me.sample_offset = static_cast<int32_t>(inStartFrame);
    midi_in_queue_.try_push(me); // lock-free; dropped if full (flood backstop)
    return noErr;
}

OSStatus PulpAUInstrument::HandleSysEx(const UInt8* inData, UInt32 inLength) {
    if (!IsInitialized())
        return kAudioUnitErr_Uninitialized;
    if (!inData || inLength == 0)
        return noErr;
    SysexChunk chunk;
    // The callback is bounded by the preallocated RT mailbox. Refuse an
    // oversized message instead of silently truncating a program/performance
    // dump into a different SysEx message. Nodal program/performance dumps
    // have 139-byte program and about 715-byte performance shapes.
    if (inLength <= chunk.bytes.size()) {
        chunk.length = static_cast<uint16_t>(inLength);
        std::memcpy(chunk.bytes.data(), inData, chunk.length);
        if (sysex_in_queue_.try_push(chunk))
            return noErr;
    }
    refused_sysex_.fetch_add(1, std::memory_order_relaxed);
    return kAudio_ParamError;
}

OSStatus PulpAUInstrument::Render(AudioUnitRenderActionFlags& ioActionFlags,
                                  const AudioTimeStamp& inTimeStamp,
                                  UInt32 inNumberFrames)
{
    (void)ioActionFlags;

    // The observer completes a workgroup transition before it returns; this
    // idempotent guard makes every render verify the current publication
    // before any early exit, as the AUv3 render block does.
    render_context_.prepare_for_render();

    // Every return below that does not reach Processor::process() marks this
    // render skipped.
    ScopedSkipMark skip_mark(block_timing_);
    if (!processor_) return noErr;

    // Flush denormals to zero for the whole audio-callback body so quiet tails
    // in recursive filter/reverb/feedback state can't stall the host's audio
    // thread, then restore its prior FP mode on scope exit. See
    // docs/guides/dsp-threading.md "Numeric mode".
    pulp::signal::ScopedFlushDenormals flush_denormals;

    // No Globals->store pull: GetParameter/SetParameter are store-backed, so
    // host automation already landed in the store and process() reads it below.

    // Pull the connected input elements. MusicDeviceBase pulls nothing, so an
    // instrument with audio input reads its elements here, each with a
    // private flags word (an upstream silence flag must not mark this render
    // silent) into the element's own preallocated buffer list. A failed pull
    // or an unconnected element reads as "not connected" for this block.
    UInt32 input_channels = 0;
    UInt32 sidechain_channels = 0;
    if (has_input_element_) {
        const UInt32 n_inputs = Inputs().GetNumberOfElements();
        if (n_inputs > 0 && HasInput(0)) {
            AudioUnitRenderActionFlags input_flags = 0;
            auto& main_in = Input(0);
            if (main_in.PullInput(input_flags, inTimeStamp, 0, inNumberFrames) == noErr) {
                input_channels = resolve_sidechain_channels(
                    &main_in.GetBufferList(), main_in.GetStreamFormat().mChannelsPerFrame, 0,
                    inNumberFrames, input_ptrs_.data(), input_ptrs_.size());
            }
        }
        if (has_sidechain_element_ && n_inputs > kSidechainInputElement &&
            HasInput(kSidechainInputElement)) {
            AudioUnitRenderActionFlags sidechain_flags = 0;
            auto& sidechain = Input(kSidechainInputElement);
            if (sidechain.PullInput(sidechain_flags, inTimeStamp, kSidechainInputElement,
                                    inNumberFrames) == noErr) {
                sidechain_channels = resolve_sidechain_channels(
                    &sidechain.GetBufferList(), sidechain.GetStreamFormat().mChannelsPerFrame, 0,
                    inNumberFrames, sidechain_ptrs_.data(), sidechain_ptrs_.size());
            }
        }
    }
    audio::BufferView<const float> input_view(input_ptrs_.data(), input_channels, inNumberFrames);
    audio::BufferView<const float> sidechain_view(sidechain_ptrs_.data(), sidechain_channels,
                                                  inNumberFrames);

    midi_in_.clear();
    midi_in_.clear_sysex();
    midi_out_.clear();
    midi_out_.clear_sysex();
    skipped_releases_.hand_over(midi_in_);
    while (auto ev = midi_in_queue_.try_pop())  // lock-free drain
        midi_in_.add(*ev);
    while (auto sx = sysex_in_queue_.try_pop()) // lock-free drain
        midi_in_.add_sysex_copy(sx->bytes.data(), sx->length,
                                /*sample_offset=*/0);
    midi_in_.sort();

    ProcessContext ctx = make_render_process_context(
        GetOutput(0)->GetStreamFormat().mSampleRate,
        static_cast<int>(inNumberFrames), offline_render_.offline());

    apply_host_callbacks_to_process_context(ctx, *this, playhead_prev_, bar_start_check_);
    block_timing_.publish(ctx, &inTimeStamp, 0);

    // Input bus views from the cached descriptor: the main input (index 0)
    // and, when declared, the side chain (index 1). A bus is active only when
    // its element was pulled this block, so a classic synth (no input buses)
    // or a host that left an element unconnected projects a null main input /
    // null sidechain_input() while the bus->index mapping stays stable.
    std::array<ProcessBusBufferInfo, 2> in_infos{};
    const std::size_t n_in = build_input_bus_infos(descriptor_, in_infos.data(), in_infos.size());
    in_infos[0].declared_channels = static_cast<int>(input_channels);
    in_infos[0].active = input_channels > 0;
    std::array<ProcessBusBufferView<const float>, 2> input_buses{};
    input_buses[0] = {.info = in_infos[0], .buffer = input_view};
    if (n_in > 1) {
        in_infos[1].declared_channels = static_cast<int>(sidechain_channels);
        in_infos[1].active = sidechain_channels > 0;
        input_buses[1] = {.info = in_infos[1], .buffer = sidechain_view};
    }

    // Build one output bus view per AU output element. The AU host renders each
    // output element with its own DoRenderBus/PrepareBuffer, but a single Render()
    // is expected to fill ALL of them (NeedsToRender gates the re-render for the
    // remaining buses pulled at the same timestamp — see AUBase::RenderBus). So we
    // prepare and fill every output element here. Bus name/index/role metadata
    // comes from the cached descriptor via build_output_bus_infos, so a multi-out
    // processor that overrides process(ProcessBuffers&) sees stable bus identity.
    //
    // Each bus is pre-zeroed BEFORE process(): a processor that only implements the
    // simple main-in/main-out process() writes just the main bus, so aux buses must
    // read silence rather than uninitialised memory. A host that leaves an aux bus
    // disconnected still gets a prepared (silent) element here without disturbing
    // the bus->buffer index mapping.
    std::array<ProcessBusBufferInfo, kMaxOutputBuses> infos{};
    const std::size_t n_declared =
        build_output_bus_infos(descriptor_, infos.data(), kMaxOutputBuses);

    std::array<ProcessBusBufferView<float>, kMaxOutputBuses> output_buses{};
    std::size_t routed = 0;
    const UInt32 n_elements = Outputs().GetNumberOfElements();
    for (UInt32 e = 0; e < n_elements && routed < kMaxOutputBuses; ++e) {
        AudioBufferList& bl = GetOutput(e)->PrepareBuffer(inNumberFrames);
        const UInt32 ch = bl.mNumberBuffers;
        auto& ptrs = output_bus_ptrs_[e];
        ptrs.resize(ch);
        for (UInt32 c = 0; c < ch; ++c) {
            ptrs[c] = static_cast<float*>(bl.mBuffers[c].mData);
            if (ptrs[c] != nullptr)
                std::memset(ptrs[c], 0, sizeof(float) * inNumberFrames);
        }
        ProcessBusBufferInfo info =
            (e < n_declared)
                ? infos[e]
                : ProcessBusBufferInfo{"Aux Out", e, BusDirection::Output,
                                       BusRole::Aux, static_cast<int>(ch), true,
                                       ch > 0};
        info.active = ch > 0;
        output_buses[routed] = {
            .info = info,
            .buffer = audio::BufferView<float>(ptrs.data(), ch, inNumberFrames),
        };
        ++routed;
    }

    ProcessBuffers process_buffers{
        ProcessBusBufferSet<const float>{std::span(input_buses.data(), n_in)},
        ProcessBusBufferSet<float>{std::span(output_buses.data(), routed)},
    };

    // Audio-thread render: the Processor's process() must neither allocate nor
    // take a blocking lock. Bracket it in ScopedNoAlloc so the RT interposition
    // guard (test/native_components/rt_intercept_test_support.cpp) traps any
    // regression in test builds. Mirrors the AU-v2 effect adapter.
    // Prove no class-info restore is installing underneath this block. Hosts
    // set class info on the main thread while the unit is rendering, and
    // Processor::deserialize_plugin_state() is documented as running with the
    // audio thread stopped. An instrument has no input to pass through, so a
    // contended block renders silence.
    auto render_lock = state_restore_gate_.lock_for_render();
    if (!render_lock) {
        skipped_releases_.keep(midi_in_);
        for (std::size_t b = 0; b < routed; ++b)
            silence_block(output_buses[b].buffer);
        return noErr;
    }

    state_keeper_.rendering();
    {
        pulp::runtime::ScopedNoAlloc no_alloc_guard;
        if (panic_state_)
            service_panic(*processor_, *panic_state_, midi_out_);
        processor_->process(process_buffers, midi_in_, midi_out_, ctx);
        if (panic_state_)
            panic_state_->observe_midi_out(midi_out_);
    }
    skip_mark.observed();

    // Deliver the block's MIDI to the host's installed MIDI-output callback,
    // outside the no-allocation scope because the callback is host code. The
    // packet list is built into pre-reserved storage; offsets are sample
    // offsets within this block, and the host receives the current render
    // time as their base. No callback installed: nothing to do.
    const auto* midi_cb = midi_output_callback_.load();
    if (midi_cb != nullptr && midi_cb->callback != nullptr &&
        (midi_out_.size() > 0 || midi_out_.sysex_size() > 0)) {
        if (const MIDIPacketList* list = midi_out_packet_builder_.build(midi_out_, inNumberFrames))
            midi_cb->callback(midi_cb->user_data, &CurrentRenderTime(), /*midiOutNum=*/0, list);
    }

    // Push latency / tail changes the processor flagged during process(), as
    // the effect and MIDI-processor adapters do. AU v2 hosts watch
    // kAudioUnitProperty_Latency / ...TailTime through property listeners;
    // without this an instrument whose latency moves leaves the host's delay
    // compensation on the old value.
    if (processor_->consume_latency_changed_flag())
        PropertyChanged(kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0);
    if (processor_->consume_tail_changed_flag())
        PropertyChanged(kAudioUnitProperty_TailTime, kAudioUnitScope_Global, 0);

    return noErr;
}

void PulpAUInstrument::publish_parameter_display_changes()
{
    parameter_display_names_.poll_main_thread();
}

// ── Factory presets ──────────────────────────────────────────────────────

OSStatus PulpAUInstrument::GetPresets(CFArrayRef* outData) const {
    return factory_presets_.copy_presets(outData);
}

void PulpAUInstrument::set_programs(std::vector<std::string> names,
                                    FactoryPresetTable::ProgramSelect on_select) {
    factory_presets_.set_programs(std::move(names), std::move(on_select));
    // Rebuilding renumbers the table, so the record a host may already hold as
    // the present preset can name a slot that no longer exists. Re-point it:
    // at the first declared program, or back to the untitled state when none
    // are declared.
    const AUPreset* first = factory_presets_.preset_at(0);
    if (first != nullptr && factory_presets_.program_count() > 0) {
        SetAFactoryPresetAsCurrent(*first);
    } else {
        AUPreset untitled{-1, CFSTR("Untitled")};
        NewCustomPresetSet(untitled);
    }
}

OSStatus PulpAUInstrument::NewFactoryPresetSet(const AUPreset& inNewFactoryPreset) {
    if (inNewFactoryPreset.presetNumber < 0)
        return kAudioUnitErr_InvalidPropertyValue;

    const auto index = static_cast<std::size_t>(inNewFactoryPreset.presetNumber);
    const AUPreset* canonical = factory_presets_.preset_at(index);
    if (canonical == nullptr)
        return kAudioUnitErr_InvalidPropertyValue;

    // Load first: the base class only records the selection, so without this
    // the host relabels its menu and the plug-in keeps its old parameters.
    // The store's host bridge notifies the host of every value that moved.
    if (!factory_presets_.load(index))
        return kAudioUnitErr_InvalidPropertyValue;

    // A select callback may have redeclared programs, which frees the records
    // `canonical` pointed at. Look the entry up again before using it.
    canonical = factory_presets_.preset_at(index);
    if (canonical == nullptr)
        return kAudioUnitErr_InvalidPropertyValue;

    // Make OUR record current rather than the host's copy. The host may pass a
    // name that never came from this table, and SetAFactoryPresetAsCurrent
    // retains whatever string it is handed.
    SetAFactoryPresetAsCurrent(*canonical);
    return noErr;
}

OSStatus PulpAUInstrument::SaveState(CFPropertyListRef* outData)
{
    auto result = MusicDeviceBase::SaveState(outData);
    if (result != noErr) return result;
    if (!processor_) return kAudioUnitErr_Uninitialized;
    return save_pulp_state(store_, *processor_, state_keeper_, outData);
}

OSStatus PulpAUInstrument::RestoreState(CFPropertyListRef plist)
{
    // Saved parameter data must fit its declared counts.
    if (const auto fits = check_saved_parameter_data(plist, store_, processor_.get(),
                                                     state_restore_gate_, state_keeper_);
        fits != noErr)
        return fits;

    // Asked first: the base class already writes to the instance.
    std::optional<plugin_state_io::StateKeeper::Loading> loading;
    if (processor_)
        loading.emplace(state_keeper_, store_, *processor_);
    auto result = MusicDeviceBase::RestoreState(plist);
    if (result != noErr) return result;
    if (!processor_) return kAudioUnitErr_Uninitialized;
    // store_ is the source of truth (GetParameter reads it) — no Globals
    // mirror to update.
    return restore_pulp_state(store_, *processor_, state_restore_gate_, state_keeper_, *loading,
                              plist);
}

bool PulpAUInstrument::SupportsTail()
{
    return true;
}

Float64 PulpAUInstrument::GetTailTime()
{
    if (!processor_) return 0.0;
    const auto tail = processor_->descriptor().tail_samples;
    if (tail <= 0) return tail_samples_to_seconds(tail, 0.0);

    double sr = 0.0;
    try {
        sr = GetOutput(0)->GetStreamFormat().mSampleRate;
    } catch (...) {
        sr = 0.0;
    }
    return tail_samples_to_seconds(tail, sr);
}

Float64 PulpAUInstrument::GetLatency()
{
    if (!processor_) return 0.0;
    // Report the processor's latency for host PDC, clamped non-negative
    // unless the host quirk is filtered out. Instruments with lookahead
    // should get the same delay compensation as effects.
    // MusicDeviceBase has no GetSampleRate(); read it from the output
    // stream format like the render path, guarded for pre-config queries.
    int latency = reported_latency_samples(processor_->latency_samples(), host_quirks_);
    double sr = 0.0;
    try {
        sr = GetOutput(0)->GetStreamFormat().mSampleRate;
    } catch (...) {
        sr = 0.0;
    }
    return sr > 0.0 ? static_cast<Float64>(latency) / sr : 0.0;
}

} // namespace pulp::format::au
