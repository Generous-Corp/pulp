#pragma once

#include <pulp/format/detail/main_thread_timer.hpp>
#include <pulp/runtime/alive_token.hpp>

// The AU v2 MIDI-processor adapter wraps Apple's AudioUnitSDK (Apple-only,
// developer-supplied). The whole header is gated on __APPLE__ so it stays
// self-contained — an empty no-op — on the Linux header-hygiene check and any
// non-Apple TU.
#if defined(__APPLE__)

#include <AudioUnitSDK/MusicDeviceBase.h>

#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/au_v2_common.hpp>
#include <pulp/format/host_quirks.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/runtime/spsc_queue.hpp>
#include <pulp/state/parameter_event_queue.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

namespace pulp::format::au {

/// AU v2 adapter for a Pulp `Processor` whose descriptor declares
/// `PluginCategory::MidiEffect` — an AU MIDI processor, component type `aumi`
/// (`kAudioUnitType_MIDIProcessor`). MIDI in, MIDI out, no audio processing.
///
/// **Base class.** `MusicDeviceBase` (`AUBase` + `AUMIDIBase`), the same base
/// the instrument adapter uses. `AUMIDIEffectBase` is not an option: it derives
/// `AUEffectBase`, which hardwires one audio input element and one audio output
/// element and pulls the input every render — a MIDI processor has no audio
/// input to pull. `MusicDeviceBase` also supplies the `MIDIEvent` / `SysEx`
/// forwarding into `AUMIDIBase` and the MIDI-mapping property delegation, which
/// a hand-rolled `AUBase` + `AUMIDIBase` pairing would have to restate.
///
/// **Entry factory.** Register through `ausdk::AUMIDIEffectFactory`
/// (`AUMIDILookup` = base selectors + `MusicDeviceMIDIEvent` + `MusicDeviceSysEx`)
/// via `PULP_AU_MIDI_EFFECT`. The class implementing `HandleMIDIEvent` is not
/// enough — a factory only dispatches the selectors its lookup table carries, so
/// the plain `AUBaseFactory` makes every host MIDI delivery return -4 (unimpErr).
/// `AUMusicDeviceFactory` would additionally carry StartNote / StopNote, which a
/// MIDI processor is not: `AUMIDILookup` is the exact selector set.
///
/// **Element shape.** Zero audio input elements and ONE audio output element.
/// The output element carries no musical signal — the render path zeroes it and
/// flags the block silent — but it has to exist: an AU v2 host advances a plugin
/// by rendering it, and rendering is what drains the inbound MIDI queue, runs
/// `process()`, and delivers the Processor's outbound MIDI through
/// `kAudioUnitProperty_MIDIOutputCallback`. With no output element there is no
/// bus for the host to pull and the plugin would never run.
///
/// **MIDI output is definitional here.** Unlike the effect adapter — which gates
/// its MIDI-output property surface on `descriptor().produces_midi` so a plain
/// audio effect never advertises a MIDI output — an `aumi` always advertises it.
/// A MIDI processor that could not emit MIDI would have no reason to exist, and
/// gating on the flag turns a forgotten `produces_midi = true` into silently
/// discarded output with no diagnostic.
class PulpAUMidiProcessor : public ausdk::MusicDeviceBase {
public:
    explicit PulpAUMidiProcessor(AudioComponentInstance ci);
    // Multi-plugin-bundle ctor: the component is bound to its own factory
    // lexically (no global registry lookup). The single-arg ctor delegates here
    // with the legacy `registered_factory()` for single-plugin bundles.
    PulpAUMidiProcessor(AudioComponentInstance ci, ProcessorFactory factory);

    OSStatus GetParameterList(AudioUnitScope inScope,
                              AudioUnitParameterID* outParameterList,
                              UInt32& outNumParameters) override;
    OSStatus GetParameterInfo(AudioUnitScope inScope,
                              AudioUnitParameterID inParameterID,
                              AudioUnitParameterInfo& outParameterInfo) override;
    OSStatus GetParameterValueStrings(AudioUnitScope inScope,
                                      AudioUnitParameterID inParameterID,
                                      CFArrayRef* outStrings) override;

    // Single source of truth: the host reads/writes the plugin's StateStore
    // directly — no separate Globals copy to reconcile per block. See the auv2
    // skill's "Parameters are single-source-of-truth" section.
    OSStatus GetParameter(AudioUnitParameterID inID, AudioUnitScope inScope,
                          AudioUnitElement inElement, Float32& outValue) override;
    OSStatus SetParameter(AudioUnitParameterID inID, AudioUnitScope inScope,
                          AudioUnitElement inElement, Float32 inValue,
                          UInt32 inBufferOffsetInFrames) override;

    OSStatus GetPropertyInfo(AudioUnitPropertyID inID, AudioUnitScope inScope,
                             AudioUnitElement inElement, UInt32& outDataSize,
                             bool& outWritable) override;
    OSStatus GetProperty(AudioUnitPropertyID inID, AudioUnitScope inScope,
                         AudioUnitElement inElement, void* outData) override;
    /// AUBase stores kAudioUnitProperty_ContextName itself and only announces
    /// it here.
    void PropertyChanged(AudioUnitPropertyID inID, AudioUnitScope inScope,
                         AudioUnitElement inElement) override;

    OSStatus SetProperty(AudioUnitPropertyID inID, AudioUnitScope inScope,
                         AudioUnitElement inElement, const void* inData,
                         UInt32 inDataSize) override;

    OSStatus Initialize() override;
    void Cleanup() override;
    /// The last call before a host disposes of the unit, on whichever thread
    /// it uses: the unsaved-state check on the main thread ends here, before
    /// Cleanup() and the destructors take the unit apart under it.
    void PreDestructor() override;

    /// A host reset breaks the timeline the Processor last saw, so the next
    /// observed block reports `ProcessContext::timing.discontinuity`.
    OSStatus Reset(AudioUnitScope inScope, AudioUnitElement inElement) override;

    bool StreamFormatWritable(AudioUnitScope scope,
                              AudioUnitElement element) override;
    bool CanScheduleParameters() const noexcept override;

    OSStatus Render(AudioUnitRenderActionFlags& ioActionFlags,
                    const AudioTimeStamp& inTimeStamp,
                    UInt32 inNumberFrames) override;

    /// `kAudioUnitProperty_FactoryPresets` — the presets bundled with the
    /// plug-in, discovered from its `Resources/Presets` folder. Reports
    /// `kAudioUnitErr_InvalidProperty` when the plug-in ships none, so a host
    /// hides the menu rather than showing an empty one.
    OSStatus GetPresets(CFArrayRef* outData) const override;

    /// `kAudioUnitProperty_PresentPreset` carrying a non-negative preset
    /// number. Loads that factory preset into the StateStore, so a host's
    /// selection changes what the plug-in sounds like instead of only
    /// relabelling the menu.
    OSStatus NewFactoryPresetSet(const AUPreset& inNewFactoryPreset) override;

    /// Publish programs declared in code as factory presets (see
    /// `FactoryPresetTable::set_programs`) and make the first one the present
    /// preset, so a host shows `names[0]` instead of "Untitled". Selecting
    /// program `n` runs @p on_select with `n` and makes `{n, names[n]}` the
    /// present preset; an out-of-range number is refused. Call straight after
    /// construction, before the host scans.
    void set_programs(std::vector<std::string> names,
                      FactoryPresetTable::ProgramSelect on_select = {});

    /// The factory-preset table this instance serves. Exposed so a plug-in
    /// whose presets live outside the default bundle folder can re-point
    /// discovery before the host scans.
    FactoryPresetTable& factory_preset_table() noexcept {
        return factory_presets_;
    }

    OSStatus SaveState(CFPropertyListRef* outData) override;
    OSStatus RestoreState(CFPropertyListRef plist) override;
    /// Host SysEx messages refused so far, because they were longer than
    /// `kMaxSysexInputBytes` or too many were waiting. Any thread.
    std::uint32_t refused_sysex_count() const noexcept {
        return refused_sysex_.load(std::memory_order_relaxed);
    }

    /// One check of Processor::flag_state_dirty(), as the paced poll makes it.
    void publish_state_dirty() {
        state_dirty_.poll();
    }

    Float64 GetLatency() override;

protected:
    /// Drain host-facing name changes on the caller's control/main thread.
    void publish_parameter_display_changes();

    /// Every short MIDI message the host delivers (status already split into
    /// `inStatus` / `inChannel` by `AUMIDIBase::MIDIEvent`). Overriding here
    /// rather than the per-message `HandleNoteOn` / `HandleControlChange` hooks
    /// is deliberate: a MIDI processor sees the whole stream, and
    /// `MusicDeviceBase::HandleNoteOn` would otherwise route notes into
    /// `StartNote`, which an `aumi` does not implement.
    OSStatus HandleMIDIEvent(UInt8 inStatus, UInt8 inChannel,
                             UInt8 inData1, UInt8 inData2,
                             UInt32 inStartFrame) override;

    /// System-exclusive payload (F0 … F7). `AUMIDIBase::HandleSysEx` carries no
    /// per-event sample offset at this SDK layer, so the payload is enqueued at
    /// `sample_offset == 0` — the leading edge of the next rendered block.
    OSStatus HandleSysEx(const UInt8* inData, UInt32 inLength) override;

private:
    /// True when a declared Bypass parameter is engaged. A bypassed MIDI
    /// processor is a WIRE: inbound MIDI is copied to the output untouched, and
    /// `process()` is skipped. Dropping the stream instead would silence every
    /// instrument downstream of the bypassed slot.
    bool bypass_engaged() const noexcept;

    // The store is declared before the Processor so it is destroyed after it.
    // `Processor::state()` dereferences a pointer to this store, and a Processor
    // may read it from its destructor or from a worker thread that destructor is
    // about to join. Reversing these two lines hands that thread a freed store.
    state::StateStore store_;
    std::unique_ptr<Processor> processor_;
    // Panic requests (Processor::request_panic), serviced before each block.
    std::shared_ptr<PanicState> panic_state_;
    // Factory presets, bound to store_ in the constructor. Declared after
    // store_ so reverse member destruction retires the PresetManager while the
    // store it holds a reference to is still alive.
    FactoryPresetTable factory_presets_;
    // kAudioUnitProperty_RenderContextObserver; bound once the processor
    // exists, advertised only for an AudioWorkgroupClient processor.
    RenderContextObserverProperty render_context_;
    // Keeps a host class-info restore off the processor while Render() is
    // inside it. Declared after processor_ so it outlives every render that
    // consults it.
    StateRestoreGate state_restore_gate_;
    // Declared after processor_ so reverse member destruction retires retained
    // editor handles before either referenced object is released.
    runtime::AliveToken owner_alive_;
    // Contract editors the host still holds. Declared after processor_ so its
    // destruction invalidates them while the processor and store_ exist.
    ContractSessionRegistry contract_sessions_;

    // Immutable plugin metadata, cached once in the constructor so the render
    // path never copies the descriptor (which allocates std::string members) on
    // the audio thread.
    PluginDescriptor descriptor_{};

    // Host accommodations, resolved once in the constructor via the runtime
    // policy. Gates the non-negative latency clamp.
    HostQuirks host_quirks_{};

    // Cached ParamID of a plugin-declared Bypass parameter, 0 when there is
    // none. This adapter does NOT synthesize one: an `aumi` has no
    // kAudioUnitProperty_BypassEffect (that lives on AUEffectBase), so a
    // synthesized control would appear as an ordinary parameter with no host
    // bypass semantics behind it.
    state::ParamID bypass_param_id_ = 0;

    // Main-thread listener that pushes editor parameter edits to the host, kept
    // alive for the adapter's lifetime so host param notifications never run on
    // the render thread.
    state::ListenerToken ui_push_listener_;
    ParameterDisplayNamePublisher parameter_display_names_;
    detail::StateDirtyWatch state_dirty_;
    // Keeps saved work from being replaced by less than it was.
    plugin_state_io::StateKeeper state_keeper_;

    // Parameter-event sidecar, set on the Processor each block so the
    // param-events contract is uniform across formats. AU v2 has no scheduled /
    // ramped parameter event source, so this queue stays empty and host
    // parameter changes reach the Processor through `store_`.
    state::ParameterEventQueue param_events_;

    // Per-block MIDI I/O. Members (not per-render locals) with reserved,
    // realtime-capacity-limited storage so the drain and the Processor's
    // appends never grow a vector on the audio thread. Capacities match the
    // effect adapter so behavior is uniform across formats.
    static constexpr std::size_t kMaxEventsPerBlock = kMaxMidiEventsPerBlock;
    static constexpr std::size_t kMaxSysexPerBlock = 64;
    static constexpr std::size_t kMaxSysexPayloadBytes = kMaxSysexInputBytes;
    midi::MidiBuffer midi_in_;
    midi::MidiBuffer midi_out_;

    // Lock-free MIDI input. Single producer (the host's MIDI delivery thread,
    // via HandleMIDIEvent / HandleSysEx), single consumer (Render). No mutex on
    // the audio thread; under flood, excess events are dropped rather than
    // blocking the render.
    runtime::SpscQueue<midi::MidiEvent, 1024> midi_in_queue_;
    SkippedReleases skipped_releases_; // render thread, and Initialize()
    struct SysexChunk {
        std::array<uint8_t, kMaxSysexPayloadBytes> bytes{};
        uint16_t length = 0;
    };
    runtime::SpscQueue<SysexChunk, 32> sysex_in_queue_;
    std::atomic<std::uint32_t> refused_sysex_{0};

    // MIDI output: the host installs a callback via
    // kAudioUnitProperty_MIDIOutputCallback (main thread) that the render path
    // reads every block. The publisher owns that cross-thread handoff.
    MidiOutputCallbackPublisher midi_output_callback_;
    // Pre-reserved packet-list storage so the render-path build never allocates.
    MidiOutputPacketBuilder midi_out_packet_builder_;

    // Previous-block transport snapshot used to derive playhead change flags.
    // Default-constructed so the first Render() after Initialize() reports no
    // changes.
    detail::PlayheadSnapshot playhead_prev_{};
    detail::HostBarStartCheck bar_start_check_{}; // render thread
    // Neutral timing facts for each Render(): the render's mSampleTime, the
    // host transport, and a discontinuity after Initialize(), Reset() or a
    // skipped block without a sample counter.
    BlockTimingPublisher block_timing_;

    // Host offline-render intent (kAudioUnitProperty_OfflineRender), written by
    // the host before a faster-than-realtime bounce and read each render block.
    OfflineRenderProperty offline_render_;
};

} // namespace pulp::format::au

#endif // defined(__APPLE__)
