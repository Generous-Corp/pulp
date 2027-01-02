// Audio Unit v2 MIDI-processor adapter for Pulp.
// Component type `aumi` (kAudioUnitType_MIDIProcessor): MIDI in, MIDI out, no
// audio processing. Built on the AudioUnitSDK's MusicDeviceBase — see the class
// comment in au_v2_midi_processor.hpp for why that base, that entry factory,
// and that element shape.

#include <AudioToolbox/AudioToolbox.h> // kAudioUnitProperty_CocoaUI, AudioUnitCocoaViewInfo
#include <AudioUnitSDK/AUOutputElement.h>
#include <AudioUnitSDK/AUPlugInDispatch.h>
#include <optional>

#include <pulp/format/au_v2_midi_processor.hpp>
#include "cf_track_info.hpp"
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <pulp/runtime/plugin_instance_hooks.hpp>

namespace pulp::format::au {

namespace {

// The `aumi` audio output element exists only so the host has something to
// render — rendering is what drives the MIDI processing. It carries no signal.
constexpr UInt32 kSilentOutputElements = 1;

}  // namespace

PulpAUMidiProcessor::PulpAUMidiProcessor(AudioComponentInstance ci)
    : PulpAUMidiProcessor(ci, registered_factory())
{
}

PulpAUMidiProcessor::PulpAUMidiProcessor(AudioComponentInstance ci,
                                         ProcessorFactory factory)
    : MusicDeviceBase(ci, /*numInputs=*/0,
                      /*numOutputs=*/kSilentOutputElements, /*numGroups=*/0)
{
    if (!factory) return;
    processor_ = factory();
    render_context_.bind(processor_.get());
    if (!processor_) return;
    // Before any call into the processor.
    processor_->set_runtime_context(make_runtime_context(WrapperFormat::au_v2, Embedding::plugin));
    // Per-plug-in process setup (the GPU device layer's Dawn bootstrap) first.
    runtime::notify_plugin_instance_created(processor_->descriptor().bundle_id);

    processor_->set_state_store(&store_);
    processor_->define_parameters(store_);
    request_editor_prewarm(*processor_);
    // Cache the immutable descriptor once: descriptor() returns by value and
    // allocates its std::string members, so the render path must never call it.
    descriptor_ = processor_->descriptor();
    panic_state_ = processor_->panic_state();
    panic_state_->attach(descriptor_.produces_midi);
    // Discover the plug-in's bundled factory presets. Empty for a
    // plug-in that ships none, and for any build not loaded from a
    // bundle (a unit-test binary, a standalone host).
    factory_presets_.bind(store_, descriptor_.manufacturer, descriptor_.name);

    const auto& host_info = processor_->runtime_context().host;
    host_quirks_ = resolved_quirks(host_info.type, host_info.version);

    // Honour a plugin-DECLARED bypass control. Nothing is synthesized here (see
    // the bypass_param_id_ member comment).
    for (const auto& p : store_.all_params()) {
        if (state::is_bypass_param(p)) {
            bypass_param_id_ = p.id;
            break;
        }
    }

    for (const auto& param : store_.all_params()) {
        Globals()->SetParameter(static_cast<AudioUnitParameterID>(param.id),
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

void PulpAUMidiProcessor::publish_parameter_display_changes()
{
    parameter_display_names_.poll_main_thread();
}

OSStatus PulpAUMidiProcessor::GetParameterList(AudioUnitScope inScope,
                                               AudioUnitParameterID* outParameterList,
                                               UInt32& outNumParameters)
{
    return fill_parameter_list(store_, inScope, outParameterList,
                                       outNumParameters);
}

OSStatus PulpAUMidiProcessor::GetParameterInfo(AudioUnitScope inScope,
                                               AudioUnitParameterID inParameterID,
                                               AudioUnitParameterInfo& outParameterInfo)
{
    return fill_parameter_info(store_, inScope, inParameterID,
                               outParameterInfo,
                               /*advertise_value_strings=*/true);
}

OSStatus PulpAUMidiProcessor::GetParameterValueStrings(AudioUnitScope inScope,
                                                       AudioUnitParameterID inParameterID,
                                                       CFArrayRef* outStrings)
{
    return fill_parameter_value_strings(store_, inScope, inParameterID,
                                                outStrings);
}

OSStatus PulpAUMidiProcessor::GetParameter(AudioUnitParameterID inID,
                                           AudioUnitScope inScope,
                                           AudioUnitElement inElement,
                                           Float32& outValue)
{
    if (inScope == kAudioUnitScope_Global &&
        store_.info(static_cast<state::ParamID>(inID)) != nullptr) {
        outValue = store_.get_value(static_cast<state::ParamID>(inID));
        return noErr;
    }
    return MusicDeviceBase::GetParameter(inID, inScope, inElement, outValue);
}

OSStatus PulpAUMidiProcessor::SetParameter(AudioUnitParameterID inID,
                                           AudioUnitScope inScope,
                                           AudioUnitElement inElement,
                                           Float32 inValue,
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

OSStatus PulpAUMidiProcessor::GetPropertyInfo(AudioUnitPropertyID inID,
                                              AudioUnitScope inScope,
                                              AudioUnitElement inElement,
                                              UInt32& outDataSize,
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
    // MIDI output is definitional for an `aumi` — always advertised, never
    // gated on descriptor().produces_midi. The AudioUnitSDK implements neither
    // property, so both are handled here.
    if (inID == kAudioUnitProperty_MIDIOutputCallbackInfo) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(CFArrayRef);
        outWritable = false;  // read: host queries the output name list
        return noErr;
    }
    if (inID == kAudioUnitProperty_MIDIOutputCallback) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AUMIDIOutputCallbackStruct);
        outWritable = true;  // write: host installs the delivery callback
        return noErr;
    }
    // Per-value string conversion. The host passes the target ParamID inside
    // the in/out struct (not via inElement), so support is advertised at global
    // scope and the specific parameter is validated in GetProperty.
    if (inID == kAudioUnitProperty_ParameterStringFromValue) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AudioUnitParameterStringFromValue);
        outWritable = false;
        return noErr;
    }
    if (inID == kAudioUnitProperty_ParameterValueFromString) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AudioUnitParameterValueFromString);
        outWritable = false;
        return noErr;
    }
    return MusicDeviceBase::GetPropertyInfo(inID, inScope, inElement,
                                            outDataSize, outWritable);
}

OSStatus PulpAUMidiProcessor::GetProperty(AudioUnitPropertyID inID,
                                          AudioUnitScope inScope,
                                          AudioUnitElement inElement,
                                          void* outData)
{
    if (inID == kAudioUnitProperty_OfflineRender)
        return offline_render_.get(inScope, outData);
    if (inID == kAudioUnitProperty_ParameterClumpName)
        return fill_parameter_clump_name(store_, inScope, outData);
    if (inID == kAudioUnitProperty_RenderContextObserver)
        return render_context_.get(inScope, inElement, outData);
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
        return g_cocoa_view_info_filler(outData) ? noErr
                                                 : kAudioUnitErr_InvalidProperty;
    }
    if (inID == kAudioUnitProperty_MIDIOutputCallbackInfo) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (!outData) return kAudioUnitErr_InvalidProperty;
        *static_cast<CFArrayRef*>(outData) =
            make_midi_output_names(descriptor_.name.c_str());
        return noErr;
    }
    if (inID == kAudioUnitProperty_MIDIOutputCallback) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        return midi_output_callback_.reflect(outData);
    }
    if (inID == kAudioUnitProperty_ParameterStringFromValue) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        return parameter_string_from_value(store_, outData);
    }
    if (inID == kAudioUnitProperty_ParameterValueFromString) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        return parameter_value_from_string(store_, outData);
    }
    return MusicDeviceBase::GetProperty(inID, inScope, inElement, outData);
}

void PulpAUMidiProcessor::PropertyChanged(AudioUnitPropertyID inID, AudioUnitScope inScope,
                                          AudioUnitElement inElement) {
    if (inID == kAudioUnitProperty_ContextName && processor_)
        processor_->set_host_track_info(detail::track_info_from_context_name(GetContextName()));
    ausdk::MusicDeviceBase::PropertyChanged(inID, inScope, inElement);
}

OSStatus PulpAUMidiProcessor::SetProperty(AudioUnitPropertyID inID,
                                          AudioUnitScope inScope,
                                          AudioUnitElement inElement,
                                          const void* inData, UInt32 inDataSize)
{
    if (inID == kAudioUnitProperty_AUHostIdentifier)
        return detail::set_au_host_identifier(processor_.get(), inScope, inData, inDataSize);
    if (inID == kAudioUnitProperty_OfflineRender)
        return offline_render_.set(inScope, inData, inDataSize);
    if (inID == kAudioUnitProperty_MIDIOutputCallback) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        return midi_output_callback_.publish(inData, inDataSize);
    }
    return MusicDeviceBase::SetProperty(inID, inScope, inElement, inData,
                                        inDataSize);
}

OSStatus PulpAUMidiProcessor::Initialize()
{
    auto result = MusicDeviceBase::Initialize();
    if (result != noErr) return result;
    // A host offline-render write older than this session no longer applies.
    offline_render_.begin_session();

    if (processor_) {
        PrepareContext ctx;
        ctx.sample_rate = GetOutput(0)->GetStreamFormat().mSampleRate;
        ctx.max_buffer_size = GetMaxFramesPerSlice();
        // A MIDI processor has no audio buses; the Processor is prepared with
        // zero channels so any audio scratch it allocates is sized honestly.
        ctx.input_channels = 0;
        ctx.output_channels = 0;
        processor_->prepare(ctx);
    }

    // Pre-size the per-block MIDI buffers so the render drain and the
    // Processor's own appends never allocate. Capacity-limited: appends past
    // the reserved bound drop instead of growing the underlying vectors.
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

    runtime::log_info("AU v2 MIDI processor: initialized at {} Hz",
                      GetOutput(0)->GetStreamFormat().mSampleRate);
    return noErr;
}

OSStatus PulpAUMidiProcessor::Reset(AudioUnitScope inScope, AudioUnitElement inElement) {
    const auto result = MusicDeviceBase::Reset(inScope, inElement);
    block_timing_.mark_discontinuity();
    return result;
}

void PulpAUMidiProcessor::PreDestructor() {
    state_dirty_.stop();
    MusicDeviceBase::PreDestructor();
}

void PulpAUMidiProcessor::Cleanup()
{
    // Leave the host's borrowed workgroup before the processor releases the
    // threads that joined it.
    render_context_.clear_after_render_resources();
    if (processor_) processor_->release();
    MusicDeviceBase::Cleanup();
}

bool PulpAUMidiProcessor::StreamFormatWritable(AudioUnitScope scope,
                                               AudioUnitElement element)
{
    (void)element;
    return scope == kAudioUnitScope_Output;
}

bool PulpAUMidiProcessor::CanScheduleParameters() const noexcept
{
    return true;
}

OSStatus PulpAUMidiProcessor::HandleMIDIEvent(UInt8 inStatus, UInt8 inChannel,
                                              UInt8 inData1, UInt8 inData2,
                                              UInt32 inStartFrame)
{
    if (!IsInitialized())
        return kAudioUnitErr_Uninitialized;
    auto ev = decode_midi_event(static_cast<uint8_t>(inStatus),
                                static_cast<uint8_t>(inChannel),
                                static_cast<uint8_t>(inData1),
                                static_cast<uint8_t>(inData2));
    ev.sample_offset = static_cast<int32_t>(inStartFrame);
    midi_in_queue_.try_push(ev);  // lock-free; dropped if full (flood backstop)
    return noErr;
}

OSStatus PulpAUMidiProcessor::HandleSysEx(const UInt8* inData, UInt32 inLength)
{
    if (!IsInitialized())
        return kAudioUnitErr_Uninitialized;
    if (!inData || inLength == 0) return noErr;
    // Lock-free, bounded copy. AU v2 SysEx carries no per-event sample offset
    // at this SDK layer; it is delivered at block start. A SysEx that does not
    // fit is refused whole, never cut short, and counted.
    SysexChunk chunk;
    if (inLength <= chunk.bytes.size()) {
        chunk.length = static_cast<uint16_t>(inLength);
        std::memcpy(chunk.bytes.data(), inData, chunk.length);
        if (sysex_in_queue_.try_push(chunk))
            return noErr;
    }
    refused_sysex_.fetch_add(1, std::memory_order_relaxed);
    return kAudio_ParamError;
}

bool PulpAUMidiProcessor::bypass_engaged() const noexcept
{
    return bypass_param_id_ != 0 && store_.get_value(bypass_param_id_) >= 0.5f;
}

OSStatus PulpAUMidiProcessor::Render(AudioUnitRenderActionFlags& ioActionFlags,
                                     const AudioTimeStamp& inTimeStamp,
                                     UInt32 inNumberFrames)
{
    // The observer completes a workgroup transition before it returns; this
    // idempotent guard makes every render verify the current publication
    // before any early exit, as the AUv3 render block does.
    render_context_.prepare_for_render();

    // Every return below that does not reach Processor::process(), and the
    // bypassed and contended paths, mark this render skipped.
    ScopedSkipMark skip_mark(block_timing_);

    // The Processor and its scratch were sized in prepare() to
    // GetMaxFramesPerSlice(). Rejecting an oversized render is the canonical AU
    // response; well-behaved hosts never exceed the advertised maximum.
    if (inNumberFrames > GetMaxFramesPerSlice())
        return kAudioUnitErr_TooManyFramesToProcess;

    // The output element carries no musical signal. Zero it so the host never
    // reads uninitialised memory, and label the block silent so a host that
    // honours the flag can skip it — an `aumi` genuinely produces silence.
    AudioBufferList& out_bl = GetOutput(0)->PrepareBuffer(inNumberFrames);
    for (UInt32 c = 0; c < out_bl.mNumberBuffers; ++c) {
        if (auto* data = static_cast<float*>(out_bl.mBuffers[c].mData))
            std::memset(data, 0, sizeof(float) * inNumberFrames);
    }
    ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;

    if (!processor_) return noErr;

    // Flush denormals for the whole audio-callback body, restoring the host's
    // prior FP mode on scope exit. See docs/guides/dsp-threading.md.
    pulp::signal::ScopedFlushDenormals flush_denormals;

    midi_in_.clear();
    midi_in_.clear_sysex();
    midi_out_.clear();
    midi_out_.clear_sysex();

    // Drain the lock-free queues HandleMIDIEvent / HandleSysEx filled.
    // Wait-free on the audio thread. add_sysex_copy (not add_sysex(vector))
    // copies into the buffer's pre-reserved realtime payload pool rather than
    // allocating a fresh heap vector per message.
    skipped_releases_.hand_over(midi_in_);
    while (auto ev = midi_in_queue_.try_pop())
        midi_in_.add(*ev);
    while (auto sx = sysex_in_queue_.try_pop())
        midi_in_.add_sysex_copy(sx->bytes.data(), sx->length,
                                /*sample_offset=*/0);
    midi_in_.sort();

    if (bypass_engaged()) {
        // A bypassed MIDI processor is a WIRE: the inbound stream is copied to
        // the output untouched and process() is skipped. Discarding the stream
        // (the audio-effect bypass shape, where the plugin's own output is what
        // gets suppressed) would silence every instrument downstream of the
        // bypassed slot.
        for (const auto& ev : midi_in_) midi_out_.add(ev);
        for (const auto& sx : midi_in_.sysex()) {
            midi_out_.add_sysex_copy(sx.data.data(), sx.data.size(),
                                     sx.sample_offset, sx.timestamp);
        }
    } else {
        ProcessContext ctx = make_render_process_context(
            GetOutput(0)->GetStreamFormat().mSampleRate,
            static_cast<int>(inNumberFrames), offline_render_.offline());
        apply_host_callbacks_to_process_context(ctx, *this, playhead_prev_, bar_start_check_);
        block_timing_.publish(ctx, &inTimeStamp, 0);

        param_events_.clear();
        processor_->set_param_events(&param_events_);

        // An `aumi` exposes NO audio buses to the Processor: both views are
        // empty and zero-channel. The main OUTPUT bus is still marked ACTIVE,
        // which is load-bearing — `Processor::process(ProcessBuffers&)`'s
        // default projection returns early when `main_output()` is null, so an
        // inactive output bus would mean the plugin's `process()` never runs at
        // all and the MIDI effect would silently do nothing.
        std::array<ProcessBusBufferView<const float>, 1> input_buses{{
            {
                .info = {
                    .name = "Audio In",
                    .index = 0,
                    .direction = BusDirection::Input,
                    .role = BusRole::Main,
                    .declared_channels = 0,
                    .optional = true,
                    .active = false,
                },
                .buffer = audio::BufferView<const float>{},
            },
        }};
        std::array<ProcessBusBufferView<float>, 1> output_buses{{
            {
                .info = {
                    .name = "Audio Out",
                    .index = 0,
                    .direction = BusDirection::Output,
                    .role = BusRole::Main,
                    .declared_channels = 0,
                    .optional = true,
                    .active = true,
                },
                .buffer = audio::BufferView<float>{},
            },
        }};
        ProcessBuffers process_buffers{
            ProcessBusBufferSet<const float>{std::span(input_buses)},
            ProcessBusBufferSet<float>{std::span(output_buses)},
        };
        // Prove no class-info restore is installing underneath this block.
        // Hosts set class info on the main thread while the unit is rendering,
        // and Processor::deserialize_plugin_state() is documented as running
        // with the audio thread stopped. A contended block emits no MIDI and
        // renders nothing; a MIDI processor's audio bus carries no channels.
        auto render_lock = state_restore_gate_.lock_for_render();
        if (render_lock) {
            state_keeper_.rendering();
            pulp::runtime::ScopedNoAlloc no_alloc_guard;
            if (panic_state_)
                service_panic(*processor_, *panic_state_, midi_out_);
            processor_->process(process_buffers, midi_in_, midi_out_, ctx);
            if (panic_state_)
                panic_state_->observe_midi_out(midi_out_);
            skip_mark.observed();
        } else {
            skipped_releases_.keep(midi_in_);
            midi_out_.clear();
            midi_out_.clear_sysex();
        }
    }

    // Return trigger / momentary params (panic, reset, tap) to their default
    // now that the Processor has observed this block. Done on BOTH paths so a
    // panic raised while bypassed settles with this block instead of firing on
    // the next active one. GetParameter reads the store directly, so the host
    // sees the control settle automatically.
    store_.reset_triggers_rt();

    // Deliver the block's outbound MIDI to the host. Outside any ScopedNoAlloc
    // scope because the callback is host code we don't control; the packet list
    // itself is built into pre-reserved storage. The (callback, userData) pair
    // is read with a single acquire-load, so a concurrent SetProperty on the
    // main thread can never hand us a torn pair. Packet timestamps are sample
    // offsets within the block, clamped to it; the host callback receives the
    // current render time as its base.
    const auto* midi_cb = midi_output_callback_.load();
    if (midi_cb != nullptr && midi_cb->callback != nullptr &&
        (midi_out_.size() > 0 || midi_out_.sysex_size() > 0)) {
        const MIDIPacketList* list =
            midi_out_packet_builder_.build(midi_out_, inNumberFrames);
        if (list != nullptr) {
            midi_cb->callback(midi_cb->user_data, &CurrentRenderTime(),
                              /*midiOutNum=*/0, list);
        }
    }

    if (processor_->consume_latency_changed_flag())
        PropertyChanged(kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0);
    // A MIDI processor has no audio tail (SupportsTail() stays false), so a
    // flagged tail change has nothing to republish — consume it anyway so the
    // flag does not stay latched forever.
    (void)processor_->consume_tail_changed_flag();

    return noErr;
}

// ── Factory presets ──────────────────────────────────────────────────────

OSStatus PulpAUMidiProcessor::GetPresets(CFArrayRef* outData) const {
    return factory_presets_.copy_presets(outData);
}

void PulpAUMidiProcessor::set_programs(std::vector<std::string> names,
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

OSStatus PulpAUMidiProcessor::NewFactoryPresetSet(const AUPreset& inNewFactoryPreset) {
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

OSStatus PulpAUMidiProcessor::SaveState(CFPropertyListRef* outData)
{
    auto result = MusicDeviceBase::SaveState(outData);
    if (result != noErr) return result;
    if (!processor_) return kAudioUnitErr_Uninitialized;
    return save_pulp_state(store_, *processor_, state_keeper_, outData);
}

OSStatus PulpAUMidiProcessor::RestoreState(CFPropertyListRef plist)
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
    // store_ is the source of truth (GetParameter reads it) — no Globals mirror
    // to update.
    return restore_pulp_state(store_, *processor_, state_restore_gate_, state_keeper_, *loading,
                              plist);
}

Float64 PulpAUMidiProcessor::GetLatency()
{
    if (!processor_) return 0.0;
    // A MIDI processor that delays events (a quantizer, a humanizer with
    // lookahead) reports it here so the host can compensate. Clamped
    // non-negative unless host-quirk policy filters that out.
    const int latency =
        reported_latency_samples(processor_->latency_samples(), host_quirks_);
    double sr = 0.0;
    try {
        sr = GetOutput(0)->GetStreamFormat().mSampleRate;
    } catch (...) {
        sr = 0.0;
    }
    return sr > 0.0 ? static_cast<Float64>(latency) / sr : 0.0;
}

} // namespace pulp::format::au
