// Audio Unit v3 adapter for Pulp
// Implements AUAudioUnit wrapping a Pulp Processor
// Built from Apple AudioToolbox documentation
//
// ─────────────────────────────────────────────────────────────────────────
// Per-method audit checklist
// ─────────────────────────────────────────────────────────────────────────
//
// Each `PulpAudioUnit` override below is audited against three axes:
//   • returns — what the AU v3 host reads from the call site
//   • thread — which thread Apple's framework may invoke it from
//   • allocates — whether the body is allowed to heap-allocate (NO for
//     anything reachable from the audio-render path; YES otherwise)
//
// Pinned by `test_au_plugin_state.mm — "AU v3 per-method audit invariants"`.
// When you add a new override below, add a row here AND a regression
// assertion in that test so the no-op stays a no-op.
//
//  ┌──────────────────────────────────────────┬───────────┬──────────────┬──────────────┐
//  │ method                                   │ returns   │ thread       │ allocates    │
//  ├──────────────────────────────────────────┼───────────┼──────────────┼──────────────┤
//  │ initWithComponentDescription:options:    │ self/nil  │ main (init)  │ YES (init)   │
//  │ outputBusses / inputBusses               │ NSArray   │ main + audio │ NO (cached)  │
//  │ shouldChangeToFormat:forBus:             │ BOOL      │ main         │ YES (probe)  │
//  │ MIDIOutputNames                          │ NSArray   │ main         │ YES (build)  │
//  │ latency                                  │ seconds   │ KVO/main     │ NO           │
//  │ tailTime                                 │ seconds   │ KVO/main     │ NO           │
//  │ supportsUserPresets                      │ BOOL      │ main         │ NO (const)   │
//  │ factoryPresets                           │ NSArray   │ main         │ YES (build)  │
//  │ currentPreset                            │ AUAudio…  │ main         │ NO (ivar)    │
//  │ setCurrentPreset:                        │ void      │ main         │ YES (load)   │
//  │ canProcessInPlace                        │ BOOL=NO   │ main + audio │ NO (const)   │
//  │ parameterTree                            │ AUParam…  │ main         │ YES (first call) │
//  │ shouldBypassEffect                       │ BOOL      │ main + audio │ NO (atomic)  │
//  │ setShouldBypassEffect:                   │ void      │ main + audio │ NO (RT-safe) │
//  │ allocateRenderResourcesAndReturnError:   │ BOOL      │ main         │ YES (init)   │
//  │ deallocateRenderResources                │ void      │ main         │ YES (release)│
//  │ renderContextObserver                    │ block     │ AUDIO        │ NO (body)    │
//  │ internalRenderBlock                      │ block     │ main         │ YES (block)  │
//  │   └─ render block body                   │ OSStatus  │ AUDIO        │ NO           │
//  │ fullState                                │ NSDict    │ main         │ YES (serdes) │
//  │ setFullState:                            │ void      │ main         │ YES (serdes) │
//  │ audioUnitARAFactory                      │ void*     │ KVO/main     │ NO (cached)  │
//  └──────────────────────────────────────────┴───────────┴──────────────┴──────────────┘
//
// NOTE: supportedViewConfigurations: / selectViewConfiguration: are
// intentionally NOT overridden (removed). See the "view configuration
// negotiation: intentionally NOT implemented" comment near @end and the
// regression test "AU v3 does not opt into host view configurations". Logic
// locks the editor window to the selected config's aspect; not opting in lets
// it free-resize to the design aspect (the AUv3-Logic sizing fix).
//
// Pulp-private accessors used by tests (NOT AUAudioUnit overrides):
//   • pulpProcessor / pulpStore — main-thread, read-only.
//   • pulpBypassParameterId   — main-thread, read-only.
//   • pulpLastParameterEvent* — main-thread, read-only snapshots of the
//     last block's param-event queue (sample-offset, ramp duration, etc).

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AUAudioUnitImplementation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudioKit/CoreAudioKit.h>
#import <TargetConditionals.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#import <mach/mach_time.h>
#include <memory>
#include <mutex>
#include <optional>
#include <pulp/events/plugin_main_thread.hpp>
#include <pulp/format/adapter_boundary.hpp>
#include "cf_track_info.hpp"
#include <pulp/format/ara.hpp>
#include <pulp/format/au_factory_presets.hpp>
#include <pulp/format/audio_workgroup_client.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/detail/audio_buffer_list_validation.hpp>
#include <pulp/format/detail/host_sample_position.hpp>
#include <pulp/format/detail/main_thread_timer.hpp>
#include <pulp/format/detail/playhead_diff.hpp>
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/host_quirks.hpp>
#include <pulp/format/parameter_text.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/quirk_apply.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/format/state_restore_gate.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/midi/ump.hpp>
#include <pulp/midi/ump_buffer.hpp>
#include <pulp/midi/ump_conversion.hpp>
#include <pulp/midi/ump_sysex7_reassembler.hpp>
#include <pulp/runtime/alive_token.hpp>
#include <pulp/runtime/assert.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/plugin_instance_hooks.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>
#include <pulp/runtime/trace_session.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>
#include <pulp/state/parameter_event_queue.hpp>
#include <vector>

namespace pulp::format::au {

// Per-bus channel ceiling. Single source of truth is
// boundary::kBoundaryMaxChannels (adapter_boundary.hpp) — kept as an `int` here
// because AU's channel counts, loop indices, and clamps are all signed. Same
// value (8) across every adapter; change it once at the boundary.
static constexpr int kMaxChannels =
    static_cast<int>(boundary::kBoundaryMaxChannels);

struct AuV3ChannelPair {
    int inputs = 0;
    int outputs = 0;
};

static std::vector<AuV3ChannelPair> au_v3_channel_pairs(const pulp::format::Processor& processor) {
    const auto desc = processor.descriptor();
    std::vector<AuV3ChannelPair> pairs;
    if (!desc.supported_bus_layouts.empty()) {
        pairs.reserve(desc.supported_bus_layouts.size());
        for (const auto& layout : desc.supported_bus_layouts) {
            pairs.push_back({layout.inputs.empty() ? 0 : layout.inputs.front(),
                             layout.outputs.empty() ? 0 : layout.outputs.front()});
        }
        return pairs;
    }
    const auto main_channels = [](const auto& buses) {
        if (buses.empty())
            return std::vector<int>{0};
        std::vector<int> channels = {1, 2, 0};
        for (int channel = 3; channel <= kMaxChannels; ++channel)
            channels.push_back(channel);
        return channels;
    };
    const auto auxiliary_channels = [](int default_channels) {
        std::vector<int> channels = {default_channels, 1, 2, 0};
        for (int channel = 3; channel <= kMaxChannels; ++channel)
            channels.push_back(channel);
        std::sort(channels.begin(), channels.end());
        channels.erase(std::unique(channels.begin(), channels.end()), channels.end());
        return channels;
    };
    const auto inputs = main_channels(desc.input_buses);
    const auto outputs = main_channels(desc.output_buses);
    pairs.reserve(inputs.size() * outputs.size());
    for (const int input : inputs) {
        for (const int output : outputs) {
            Processor::BusesLayout layout;
            for (const auto& bus : desc.input_buses)
                layout.inputs.push_back(bus.default_channels);
            for (const auto& bus : desc.output_buses)
                layout.outputs.push_back(bus.default_channels);
            if (!layout.inputs.empty())
                layout.inputs.front() = input;
            if (!layout.outputs.empty())
                layout.outputs.front() = output;

            const auto accepts_with_auxiliaries = [&](auto&& self, std::size_t input_index,
                                                      std::size_t output_index) -> bool {
                if (input_index < layout.inputs.size()) {
                    if (input_index == 0)
                        return self(self, input_index + 1, output_index);
                    for (const int channels :
                         auxiliary_channels(desc.input_buses[input_index].default_channels)) {
                        layout.inputs[input_index] = channels;
                        if (self(self, input_index + 1, output_index))
                            return true;
                    }
                    return false;
                }
                if (output_index < layout.outputs.size()) {
                    if (output_index == 0)
                        return self(self, input_index, output_index + 1);
                    for (const int channels :
                         auxiliary_channels(desc.output_buses[output_index].default_channels)) {
                        layout.outputs[output_index] = channels;
                        if (self(self, input_index, output_index + 1))
                            return true;
                    }
                    return false;
                }
                return processor.is_bus_layout_supported(layout);
            };
            if (accepts_with_auxiliaries(accepts_with_auxiliaries, 0, 0))
                pairs.push_back({input, output});
        }
    }
    return pairs;
}

static bool au_v3_channel_pair_supported(const pulp::format::Processor& processor, int inputs,
                                         int outputs) {
    const auto pairs = au_v3_channel_pairs(processor);
    return std::any_of(pairs.begin(), pairs.end(), [&](const auto& pair) {
        return pair.inputs == inputs && pair.outputs == outputs;
    });
}

// The bypass parameter has to be tracked on two surfaces: AUAudioUnit's
// `shouldBypassEffect` AUValue and the plugin-provided `Bypass` parameter
// when present. We scan the descriptor's parameter list at init for a
// parameter named "Bypass" (boolean, 0..1, step==1) and route both surfaces
// to it. Hosts that observe one but not the other (Logic vs MainStage) then
// see a consistent value. When no such parameter exists, we still track the
// bypass flag in a bridge-local atomic so the host's `setShouldBypassEffect:`
// request is honoured at the audio thread.
struct AUBridge {
    // The store is declared before the Processor so it is destroyed after it.
    // `Processor::state()` dereferences a pointer to this store, and a Processor
    // may read it from its destructor or from a worker thread that destructor is
    // about to join. Reversing these two lines hands that thread a freed store.
    state::StateStore store;
    std::unique_ptr<Processor> processor;
    // Panic requests (Processor::request_panic), serviced before each block.
    std::shared_ptr<pulp::format::PanicState> panic_state;
    // Keeps a host setFullState: off the processor while the render block is
    // inside process(). Declared after processor so it outlives every render
    // that consults it.
    StateRestoreGate state_restore_gate;
    // Keeps saved work from being replaced by less than it was.
    plugin_state_io::StateKeeper state_keeper;
    // Factory presets, bound after define_parameters(). Declared after `store`
    // so reverse member destruction retires the PresetManager while the store
    // it holds a reference to is still alive.
    FactoryPresetTable factory_presets;
    AudioWorkgroupClient* audio_workgroup_client = nullptr;
    double sample_rate = 48000.0;
    AUAudioFrameCount max_frames = 512;
    int input_channels = 0;
    int output_channels = 0;
    // Sidechain bus channel count. 0 when the descriptor has no second input
    // bus; the render block then skips the sidechain pull and calls
    // Processor::set_sidechain(nullptr).
    int sidechain_channels = 0;
    // Index of the sidechain bus in `inputBusses`. Bus arrays are built in
    // declaration order, so without a main input bus the sidechain sits at 0.
    NSInteger sidechain_bus_index = 1;

    // Buses beyond the main input, the sidechain and the main output.
    //
    // Each direction exposes at most `kMaxBuses` audio buses; any declared
    // beyond that are not exposed to the host. Entries are built once at init
    // and never resized, so the render block reads them without locking.
    static constexpr int kMaxBuses = 8;
    struct ExtraBus {
        std::string name;
        int declared_index = 0; ///< index into PluginDescriptor::input_buses / output_buses
        NSInteger au_bus = 0;   ///< index into inputBusses / outputBusses
        int channels = 0;       ///< channels the bus carries once render resources exist
    };
    /// Declared input buses 2 and up that have channels (host-pulled).
    std::array<ExtraBus, kMaxBuses> extra_inputs{};
    int extra_input_count = 0;
    /// Declared output buses 1 and up that have channels (host-rendered).
    std::array<ExtraBus, kMaxBuses> aux_outputs{};
    int aux_output_count = 0;
    /// Number of ProcessBuffers entries per direction: one per declared bus, so
    /// ProcessBusBufferInfo::index equals the descriptor index. Inputs always
    /// carry at least the main and sidechain entries.
    int input_entry_count = 2;
    int output_entry_count = 1;
    /// Declared bus index behind each host bus, indexed by host bus number.
    /// Used to translate a host format change into a layout proposal.
    std::array<int, kMaxBuses> input_au_declared{};
    int input_au_count = 0;
    std::array<int, kMaxBuses> output_au_declared{};
    int output_au_count = 0;
    /// True when the descriptor declares MIDI output (hosts are told through
    /// `MIDIOutputNames`, and only then install `MIDIOutputEventBlock`).
    bool produces_midi = false;
    // Backing storage for the extra input pulls and the aux output renders.
    // Each bus owns a block of `kMaxChannels * max_frames` floats, sized in
    // allocateRenderResources so the render block never allocates.
    std::vector<float> extra_input_storage;
    std::vector<float> aux_output_storage;
    struct ExtraBufferStorage {
        UInt32 mNumberBuffers;
        AudioBuffer mBuffers[kMaxChannels];
    };
    std::array<ExtraBufferStorage, kMaxBuses> extra_input_abl{};
    std::array<std::array<const float*, kMaxChannels>, kMaxBuses> extra_input_ptrs{};
    std::array<std::array<float*, kMaxChannels>, kMaxBuses> aux_output_ptrs{};
    // Multi-output rendering. A host asks for each output bus in a separate
    // render call, but one Processor::process() call produces all of them. The
    // first request for a time stamp renders every bus into this storage and
    // the others are copied out of it.
    ExtraBufferStorage multi_main_abl{};
    bool multi_cache_valid = false;
    Float64 multi_cache_sample_time = 0.0;
    AUAudioFrameCount multi_cache_frames = 0;
    // -reset bumps `reset_generation` on the host's control thread; a cached
    // render is reused only while it was produced in the current generation,
    // so a reset is never answered with audio rendered before it.
    std::atomic<std::uint64_t> reset_generation{0};
    std::uint64_t multi_cache_generation = 0;
    // Dual-tracked bypass.
    //   * `bypass_param_id != 0` means the plugin declared a "Bypass"
    //     parameter; the AUAudioUnit's `shouldBypassEffect` reads/writes
    //     it through StateStore.
    //   * Otherwise, `bypass_flag` is the only authority. The render
    //     block consults whichever path is live and short-circuits the
    //     processor with a pass-through (or silence for instruments).
    state::ParamID bypass_param_id = 0;
    std::atomic<bool> bypass_flag{false};

    // Offline-render state. A host doing a faster-than-real-time bounce sets
    // AUAudioUnit.renderingOffline = YES before rendering; we capture it here so
    // the render block can pass ProcessMode::Offline to the processor (e.g. so a
    // GPU engine drives its work synchronously instead of dropping it). Written
    // from the host's setRenderingOffline:, read on the render thread.
    std::atomic<bool> rendering_offline{false};

    // Dry-delay line for the bypass pass-through. Sized to the processor's
    // reported latency in allocateRenderResources; keeps the bypassed dry
    // signal aligned with the host's plugin-delay-compensation instead of
    // arriving `latency` samples early (a 0 latency leaves it a zero-copy
    // passthrough).
    boundary::LatencyCompensatedBypassT<kMaxChannels> bypass;

    // Pre-allocated — no heap allocation on audio thread
    float* output_ptrs[kMaxChannels] = {};
    const float* input_ptrs[kMaxChannels] = {};
    const float* sidechain_ptrs[kMaxChannels] = {};
    // AU hosts may pass null mData pointers and expect the render block to
    // provide storage. Keep fallback buffers sized at allocation time so the
    // real-time path does not depend on host-provided output memory.
    std::vector<float> output_storage;
    std::vector<float> input_storage;

    // Pre-allocated input buffer list for pulling input (stereo max for now)
    struct InputBufferStorage {
        UInt32 mNumberBuffers;
        AudioBuffer mBuffers[kMaxChannels];
    } input_abl = {};
    // Separate storage for the sidechain pull so it doesn't alias the
    // main input block.
    struct SidechainBufferStorage {
        UInt32 mNumberBuffers;
        AudioBuffer mBuffers[kMaxChannels];
    } sidechain_abl = {};
    // Backing buffer for the sidechain pull — AURenderPullInputBlock writes
    // into this on each process call. Keeps the audio thread allocation-free
    // (sized to max_frames * kMaxChannels during render-resource allocation).
    std::vector<float> sidechain_storage;
    state::ParameterEventQueue param_events;

    // Per-block MIDI I/O. Hoisted to the bridge (not constructed per render
    // call) and given reserved, realtime-capacity-limited storage in
    // allocateRenderResources so add()/add_sysex_copy() never grow a vector on
    // the audio thread. Reset with clear()+clear_sysex() each block (clear()
    // empties only the event list; clear_sysex() recycles the pooled sysex
    // payloads). Matches the VST3/CLAP adapters. Capacities below are shared
    // with VST3 (vst3_adapter.cpp) so behavior matches across formats.
    static constexpr std::size_t kMaxEventsPerBlock = 2048;
    static constexpr std::size_t kMaxSysexPerBlock = 64;
    static constexpr std::size_t kMaxSysexPayloadBytes = 512;
    midi::MidiBuffer midi_in;
    midi::MidiBuffer midi_out;
    // Reusable reassembler for UMP sysex7 reassembly. Hoisted + reserved so
    // feed_packet() doesn't grow its accumulator/scratch vectors on the audio
    // thread. A single instance is fine: the render block feeds packets in
    // arrival order and the reassembler tracks one in-progress stream.
    midi::UmpSysex7Reassembler sysex_reassembler;

    // Native MIDI 2.0 input. Populated only when the Processor declares
    // `supports_ump`: the unit then reports kMIDIProtocol_2_0 from
    // -AudioUnitMIDIProtocol, so the host translates its stream to MIDI 2.0
    // and delivers it as AURenderEventMIDIEventList. UMP channel-voice packets
    // are appended here at full resolution (16-bit velocity, 32-bit CC) and
    // handed to the Processor via set_ump_input() for the duration of
    // process(). Reserved + capacity-limited in allocateRenderResources so the
    // render block never grows the vector. Mirrors the CLAP adapter's
    // ump_buffer/ump_enabled pair.
    midi::UmpBuffer ump_buffer;
    bool ump_enabled = false;

    // MPE sidecar — mirrors the VST3/CLAP wiring. When the Processor opts into
    // MPE (effective_capabilities().supports_mpe), the render block runs midi_in
    // through the tracker and hands the resulting per-note expression buffer to
    // the Processor via set_mpe_input() for the duration of process(). Configured
    // in initWithComponentDescription, reserved + capacity-limited in
    // allocateRenderResources, reset in deallocateRenderResources. See
    // boundary::MpeSidecar.
    boundary::MpeSidecar mpe;

    // Previous-block transport snapshot used to derive the change flags on
    // `ProcessContext`. Default-constructed (no previous block) so the first
    // render-block invocation reports no changes.
    detail::PlayheadSnapshot playhead_prev;

    // Raised by allocateRenderResources and -reset: the next block the
    // Processor observes does not follow the last one it saw, so its
    // `ProcessContext::timing.discontinuity` is set. Written on the host's
    // control thread, consumed on the render thread.
    std::atomic<bool> timing_discontinuity_pending{true};
    // Render thread only: a block skipped the Processor (bypass, refusal or
    // state-restore contention). Without a valid mSampleTime the next observed
    // block cannot measure the skip, so it is marked discontinuous.
    bool timing_block_skipped = false;
    // Render thread only: a block refused a host event, which may have been a
    // release the count cannot identify, so the next block the Processor
    // observes carries `ProcessContext::reset_requested` and a fresh MPE
    // tracker. Cleared once a Processor call has observed that reset.
    bool refused_event_reset_pending = false;

    // Host accommodations, resolved once at init via the runtime policy.
    HostQuirks host_quirks{};
};

static int32_t block_relative_sample_offset(AUEventSampleTime event_sample_time,
                                            const AudioTimeStamp* timestamp,
                                            AUAudioFrameCount frame_count) {
    std::optional<double> block_sample_time;
    if (timestamp && (timestamp->mFlags & kAudioTimeStampSampleTimeValid) != 0)
        block_sample_time = timestamp->mSampleTime;
    return pulp::format::detail::au_event_block_offset(
        static_cast<int64_t>(event_sample_time), static_cast<int64_t>(AUEventSampleTimeImmediate),
        block_sample_time, frame_count);
}

// Set while a host parameter write (implementorValueObserver) or our own
// -setValue: push is in flight, so the inline StateStore listener that pushes UI
// edits to the host doesn't echo the host's own value straight back (and so our
// push doesn't loop back through implementorValueObserver → store → listener).
// thread_local because the inline (Audio) listener runs synchronously on
// whichever thread set the store, so set + check always pair on one thread.
static thread_local bool g_au_v3_host_writing = false;

// RAII guard for g_au_v3_host_writing. SAVES and RESTORES the previous value
// (rather than unconditionally clearing it) so an early return, an ObjC
// exception, or a nested guarded write can't leave the flag stuck. The flag is
// thread_local and the StateStore listener it guards is registered
// ListenerThread::Audio — i.e. it runs SYNCHRONOUSLY on the same thread that
// wrote the store (see the listener-registration comment near
// add_listener(..., ListenerThread::Audio) below). So a save/restore pair
// always brackets exactly the synchronous notify it is meant to suppress.
struct ScopedAuV3HostWriting {
    bool previous_;
    ScopedAuV3HostWriting() noexcept : previous_(g_au_v3_host_writing) {
        g_au_v3_host_writing = true;
    }
    ~ScopedAuV3HostWriting() noexcept { g_au_v3_host_writing = previous_; }
    ScopedAuV3HostWriting(const ScopedAuV3HostWriting&) = delete;
    ScopedAuV3HostWriting& operator=(const ScopedAuV3HostWriting&) = delete;
};

} // namespace pulp::format::au

// ── AUAudioUnit subclass ───────────────────────────────────────────────────

// This file is built without ARC, so weak references go through the runtime.
extern "C" {
id objc_initWeak(id* location, id object);
id objc_loadWeakRetained(id* location);
void objc_destroyWeak(id* location);
}

namespace {
struct PulpWeakUnit {
    explicit PulpWeakUnit(id unit) {
        objc_initWeak(&slot, unit);
    }
    ~PulpWeakUnit() {
        objc_destroyWeak(&slot);
    }
    PulpWeakUnit(const PulpWeakUnit&) = delete;
    PulpWeakUnit& operator=(const PulpWeakUnit&) = delete;
    id slot = nil;
};
} // namespace

@interface PulpAudioUnit : AUAudioUnit {
    pulp::format::au::AUBridge _bridge;
    // Captured by AUv3 view controllers. They may outlive this AUAudioUnit
    // when a host tears down the audio instance before its retained editor.
    pulp::runtime::AliveToken _ownerAlive;
    // The contract editors (UI package) this instance's view controllers hold.
    // Declared after _bridge so it is destroyed before the processor and store
    // its editors reach; -dealloc also closes them first, explicitly.
    pulp::format::ContractSessionRegistry _contractSessions;
    // Reports Processor::flag_state_dirty(). -dealloc stops it first.
    pulp::format::detail::StateDirtyWatch _stateDirty;
    // Counts -setContextName: calls, so a queued older name is not published.
    std::atomic<std::uint64_t> _contextNameSerial;
    std::recursive_mutex _contextNameMutex;
    AUAudioUnitBus *_inputBus;
    AUAudioUnitBus *_outputBus;
    AUAudioUnitBusArray *_inputBusArray;
    AUAudioUnitBusArray *_outputBusArray;
    // MainThreadDispatcher backend token. Held for the lifetime of this plugin
    // instance so DAW-hosted code can post work to the main thread via
    // pulp::events::MainThreadDispatcher::call_async().
    pulp::events::MainThreadDispatcher::Token _mainThreadToken;

    // Parameter automation (UI → host recording). The AUParameterTree is built
    // once and RETAINED — the host observes these exact AUParameter objects, so
    // a per-call rebuild would push UI edits into throwaway objects the host
    // isn't watching. _automationToken is the originator passed to
    // -setValue:originator:… so our own implementorValueObserver isn't the
    // recipient; _automationListener pushes StateStore edits back to the host.
    AUParameterTree *_parameterTree;
    AUParameterObserverToken _automationToken;
    pulp::state::ListenerToken _automationListener;

    // Last preset the host selected. Retained because `currentPreset` is a
    // `retain` property whose accessors are both overridden here, so nothing
    // is synthesized to hold it. Covers factory AND user presets — a host
    // reads it back to show which entry is ticked.
    AUAudioUnitPreset* _currentPreset;

    // ObjC ivars destroy in REVERSE declaration order, so declaring this LAST
    // makes it destroy FIRST — wrong for tracing, which must outlive every span
    // this instance can emit. -dealloc therefore resets it explicitly at the
    // very end instead of relying on ivar order. Tracing used to be wired into
    // VST3 ONLY, so a Perfetto capture of an AUv3 session recorded nothing while
    // the API claimed to be process-global. No-op unless PULP_TRACING=ON.
    pulp::runtime::ScopedTracingAttachment _tracing;
}

/// Raw pointer to the host-owned Processor + StateStore. Used by the
/// AUv3 view controller to construct a `ViewBridge` against the same
/// Processor that runs the audio callback (avoiding the dual-Processor
/// bug that the AU v2 path used to hit).
- (pulp::format::Processor *)pulpProcessor;
- (pulp::state::StateStore *)pulpStore;
- (pulp::format::plugin_state_io::StateKeeper*)pulpStateKeeper;
- (pulp::runtime::AliveToken::Handle)pulpOwnerAlive;

/// ARA companion factory, surfaced under the KVO-standard property
/// name Apple's ARA-aware AU hosts observe ("audioUnitARAFactory" —
/// see pulp::format::kAuAraFactoryPropertyKey). Returns an opaque
/// ARA::ARAFactory* when Pulp was built with PULP_HAS_ARA and the
/// plug-in's Processor overrode create_ara_document_controller();
/// otherwise NULL.
@property (nonatomic, readonly, nullable) void *audioUnitARAFactory;

/// Diagnostic accessor for the bypass-param wiring decision the adapter made
/// at init. Returns 0 when no plugin-declared bypass parameter matched (the
/// synthesized-AUValue path is in use); otherwise the StateStore parameter ID
/// that proxies the bypass surface.
- (uint32_t)pulpBypassParameterId;

/// The factory-preset table this unit serves, so a plug-in whose presets live
/// outside the default bundle folder can re-point discovery before the host
/// scans. Main-thread only.
- (pulp::format::au::FactoryPresetTable*)pulpFactoryPresetTable;

- (NSUInteger)pulpLastParameterEventCount;
- (NSUInteger)pulpLastParameterEventCapacity;
- (BOOL)pulpLastParameterEventsOverflowed;
- (uint32_t)pulpLastParameterEventDropCount;
- (uint32_t)pulpLastParameterEventParamIDAtIndex:(NSUInteger)index;
- (int32_t)pulpLastParameterEventSampleOffsetAtIndex:(NSUInteger)index;
- (int32_t)pulpLastParameterEventRampDurationAtIndex:(NSUInteger)index;
- (float)pulpLastParameterEventValueAtIndex:(NSUInteger)index;

@end

@implementation PulpAudioUnit

// The only track fact AU v3 has. Apple names no thread for the setter, so a
// call off the main thread is moved there.
- (void)setContextName:(NSString*)contextName {
    const std::uint64_t serial = ++_contextNameSerial;
    {
        std::lock_guard<std::recursive_mutex> lock(_contextNameMutex);
        if (_contextNameSerial != serial)
            return;
        [super setContextName:contextName];
    }
    // Manual retain/release: the block retains both while it is queued.
    NSString* name = [[contextName copy] autorelease];
    void (^publish)(void) = ^{
      if (self->_bridge.processor && self->_contextNameSerial == serial) {
          self->_bridge.processor->set_host_track_info(
              pulp::format::detail::track_info_from_context_name((CFStringRef)name));
      }
    };
    if (NSThread.isMainThread)
        publish();
    else
        dispatch_async(dispatch_get_main_queue(), publish);
}

- (instancetype)initWithComponentDescription:(AudioComponentDescription)componentDescription
                                     options:(AudioComponentInstantiationOptions)options
                                       error:(NSError **)outError
{
    self = [super initWithComponentDescription:componentDescription
                                       options:options
                                         error:outError];
    if (!self) return nil;

    // Opt this plugin instance into the process-wide MainThreadDispatcher
    // backend. On macOS this installs (or refcount-bumps) a Cocoa backend
    // posting to `dispatch_get_main_queue`, so KVO publishes (e.g. the
    // `latency` / `tailTime` dispatch_async below) and view-side code reaches
    // the host's main thread without needing its own per-callsite
    // dispatch_async.
    _mainThreadToken = pulp::events::register_plugin_backend();

    // Get processor factory from global registry
    auto factory = pulp::format::registered_factory();
    if (!factory) {
        if (outError) {
            *outError = [NSError errorWithDomain:@"com.pulp" code:-1
                userInfo:@{NSLocalizedDescriptionKey: @"No processor factory registered"}];
        }
        return nil;
    }

    _bridge.processor = factory();
    if (!_bridge.processor) {
        if (outError) {
            *outError = [NSError errorWithDomain:@"com.pulp" code:-2
                userInfo:@{NSLocalizedDescriptionKey: @"Processor factory returned null"}];
        }
        return nil;
    }
    // Before any call into the processor. The AU v3 wrapper identity is
    // resolved for this instance, not from the process-wide host cache.
    _bridge.processor->set_runtime_context(pulp::format::make_runtime_context(
        pulp::format::WrapperFormat::au_v3, pulp::format::Embedding::plugin));
    // Per-plug-in process setup (the GPU device layer's Dawn bootstrap) first.
    pulp::runtime::notify_plugin_instance_created(_bridge.processor->descriptor().bundle_id);
    // MIDI output reaches the host through MIDIOutputEventBlock when it
    // installs one; the descriptor flag is the adapter's claim.
    _bridge.panic_state = _bridge.processor->panic_state();
    _bridge.panic_state->attach(_bridge.processor->descriptor().produces_midi);
    _bridge.produces_midi = _bridge.processor->descriptor().produces_midi;
    _bridge.processor->set_state_store(&_bridge.store);
    _bridge.processor->define_parameters(_bridge.store);
    pulp::format::request_editor_prewarm(*_bridge.processor);
    {
        // Discover the plug-in's bundled factory presets. Empty for a plug-in
        // that ships none, and for any build not loaded from a bundle (a unit
        // test binary, a standalone host).
        const auto desc = _bridge.processor->descriptor();
        _bridge.factory_presets.bind(_bridge.store, desc.manufacturer, desc.name);
    }
    _bridge.audio_workgroup_client =
        dynamic_cast<pulp::format::AudioWorkgroupClient*>(_bridge.processor.get());

    // Resolve host accommodations once via the runtime policy
    // (PULP_HOST_QUIRKS env / set_host_quirk_policy API).
    // Qualified: this @implementation method body is at file scope, not
    // inside namespace pulp::format::au, so unqualified lookup misses it.
    {
        const auto& host_info = _bridge.processor->runtime_context().host;
        _bridge.host_quirks =
            pulp::format::resolved_quirks(host_info.type, host_info.version);
    }

    // Inject an automatable "Bypass" param when the plugin declared none,
    // BEFORE the detection pass below, which then mirrors it onto the AU
    // bypass surface. No-op when the quirk is filtered out. Qualified
    // (Obj-C method file scope).
    pulp::format::maybe_synthesize_bypass(_bridge.store, _bridge.host_quirks);

    // Auto-detect the plugin's Bypass parameter so the host's
    // `shouldBypassEffect` AUValue and the plugin's automatable parameter stay
    // in lockstep. Uses the shared `is_bypass_param` contract: a declared
    // `Bypass` designation wins, otherwise the legacy name/range heuristic
    // (name == "Bypass", boolean range 0..1 with step >= 1) applies. When
    // found, the AUv3 surface mirrors it.
    for (const auto& p : _bridge.store.all_params()) {
        if (pulp::state::is_bypass_param(p)) {
            _bridge.bypass_param_id = p.id;
            break;
        }
    }

    auto desc = _bridge.processor->descriptor();
    _bridge.input_channels = desc.default_input_channels();
    _bridge.output_channels = desc.default_output_channels();
    _bridge.sidechain_channels =
        (desc.input_buses.size() > 1 && desc.input_buses[1].default_channels > 0)
            ? desc.input_buses[1].default_channels
            : 0;
    if (_bridge.sidechain_channels > 0) {
        _bridge.sidechain_storage.assign(
            _bridge.sidechain_channels * 512 /*max_frames hint*/, 0.0f);
    }

    // Wire the MPE sidecar when the plug-in opts in. configure() binds the
    // tracker's callbacks once here on the host thread (never the render
    // thread); the buffer is reserved + capacity-limited in
    // allocateRenderResources. Mirrors the VST3/CLAP adapters.
    _bridge.mpe.configure(desc.effective_capabilities().supports_mpe);
    if (_bridge.mpe.enabled) {
        pulp::runtime::log_info("AU: MPE sidecar enabled for '{}'", desc.name);
    }

    // Latch the UMP opt-in once, on the host thread. -AudioUnitMIDIProtocol
    // reads it to tell the host which MIDI protocol to translate into, and the
    // render block reads it to decide whether to publish the native UMP stream.
    // Both must agree for every block of this unit's life, so it is captured
    // here rather than re-derived per render.
    _bridge.ump_enabled = desc.effective_capabilities().supports_ump;
    if (_bridge.ump_enabled) {
        pulp::runtime::log_info("AU: MIDI 2.0 (UMP) input enabled for '{}'", desc.name);
    }

    // Create buses
    AVAudioFormat *format = [[AVAudioFormat alloc]
        initStandardFormatWithSampleRate:48000.0
        channels:static_cast<AVAudioChannelCount>(std::max(desc.default_output_channels(), 1))];

    NSMutableArray *outBusses = [NSMutableArray new];
    NSMutableArray *inBusses = [NSMutableArray new];

    namespace au_fmt = pulp::format::au;
    const auto make_bus = [&](int channels, const std::string& name) -> AUAudioUnitBus* {
        AVAudioFormat* busFormat = [[AVAudioFormat alloc]
            initStandardFormatWithSampleRate:48000.0
                                    channels:static_cast<AVAudioChannelCount>(channels)];
        AUAudioUnitBus* bus = [[AUAudioUnitBus alloc] initWithFormat:busFormat error:outError];
        if (bus && !name.empty())
            bus.name = [NSString stringWithUTF8String:name.c_str()];
#if !__has_feature(objc_arc)
        [busFormat release]; // the bus holds its own reference
#endif
        return bus; // +1: the caller hands it to a bus array, then releases
    };
    const auto release_bus = [](AUAudioUnitBus* bus) {
#if !__has_feature(objc_arc)
        [bus release]; // the bus array holds its own reference
#else
        (void)bus;
#endif
    };

    _outputBus = [[AUAudioUnitBus alloc] initWithFormat:format error:outError];
    if (!_outputBus) return nil;
    [outBusses addObject:_outputBus];
    _bridge.output_au_declared[0] = 0;
    _bridge.output_au_count = 1;

    if (desc.default_input_channels() > 0) {
        AVAudioFormat *inFormat = [[AVAudioFormat alloc]
            initStandardFormatWithSampleRate:48000.0
            channels:static_cast<AVAudioChannelCount>(desc.default_input_channels())];
        _inputBus = [[AUAudioUnitBus alloc] initWithFormat:inFormat error:outError];
        if (!_inputBus) return nil;
        [inBusses addObject:_inputBus];
        _bridge.input_au_declared[static_cast<std::size_t>(_bridge.input_au_count++)] = 0;
    }

    // Sidechain input. When the descriptor declares a second input_bus, expose
    // it as a second AUAudioUnitBus so hosts can connect a sidechain source
    // that the render block will route through Processor::set_sidechain().
    if (desc.input_buses.size() > 1 && desc.input_buses[1].default_channels > 0) {
        AVAudioFormat *scFormat = [[AVAudioFormat alloc]
            initStandardFormatWithSampleRate:48000.0
            channels:static_cast<AVAudioChannelCount>(desc.input_buses[1].default_channels)];
        AUAudioUnitBus *sidechainBus =
            [[AUAudioUnitBus alloc] initWithFormat:scFormat error:outError];
        if (!sidechainBus) return nil;
        _bridge.sidechain_bus_index = static_cast<NSInteger>([inBusses count]);
        [inBusses addObject:sidechainBus];
        _bridge.input_au_declared[static_cast<std::size_t>(_bridge.input_au_count++)] = 1;
    }

    // Every further declared input bus is a host-connectable input, pulled each
    // block and handed to the processor as an auxiliary bus. Entries follow
    // the declaration order, so a bus's host number is its position among the
    // buses that carry channels.
    const int declared_inputs = static_cast<int>(
        std::min<std::size_t>(desc.input_buses.size(), au_fmt::AUBridge::kMaxBuses));
    _bridge.input_entry_count = std::max(2, declared_inputs);
    for (int i = 2; i < declared_inputs; ++i) {
        const auto& declared = desc.input_buses[static_cast<std::size_t>(i)];
        if (declared.default_channels <= 0 || _bridge.input_au_count >= au_fmt::AUBridge::kMaxBuses)
            continue;
        AUAudioUnitBus* bus = make_bus(declared.default_channels, declared.name);
        if (!bus)
            return nil;
        auto& extra = _bridge.extra_inputs[static_cast<std::size_t>(_bridge.extra_input_count++)];
        extra.name = declared.name;
        extra.declared_index = i;
        extra.au_bus = static_cast<NSInteger>([inBusses count]);
        extra.channels = declared.default_channels;
        _bridge.input_au_declared[static_cast<std::size_t>(_bridge.input_au_count++)] = i;
        [inBusses addObject:bus];
        release_bus(bus);
    }

    // Every further declared output bus is rendered for the host as an
    // auxiliary output.
    const int declared_outputs = static_cast<int>(
        std::min<std::size_t>(desc.output_buses.size(), au_fmt::AUBridge::kMaxBuses));
    _bridge.output_entry_count = std::max(1, declared_outputs);
    for (int i = 1; i < declared_outputs; ++i) {
        const auto& declared = desc.output_buses[static_cast<std::size_t>(i)];
        if (declared.default_channels <= 0 ||
            _bridge.output_au_count >= au_fmt::AUBridge::kMaxBuses)
            continue;
        AUAudioUnitBus* bus = make_bus(declared.default_channels, declared.name);
        if (!bus)
            return nil;
        auto& aux = _bridge.aux_outputs[static_cast<std::size_t>(_bridge.aux_output_count++)];
        aux.name = declared.name;
        aux.declared_index = i;
        aux.au_bus = static_cast<NSInteger>([outBusses count]);
        aux.channels = declared.default_channels;
        _bridge.output_au_declared[static_cast<std::size_t>(_bridge.output_au_count++)] = i;
        [outBusses addObject:bus];
        release_bus(bus);
    }

    _outputBusArray = [[AUAudioUnitBusArray alloc]
        initWithAudioUnit:self busType:AUAudioUnitBusTypeOutput busses:outBusses];
    _inputBusArray = [[AUAudioUnitBusArray alloc]
        initWithAudioUnit:self busType:AUAudioUnitBusTypeInput busses:inBusses];

    self.maximumFramesToRender = 512;

    pulp::runtime::log_info("AU: initialized '{}' (in:{} out:{})",
        desc.name, desc.default_input_channels(), desc.default_output_channels());
    // Weak, so a tick that races the last release finds nil instead of handing
    // observers a unit that is already deallocating.
    auto weakUnit = std::make_shared<PulpWeakUnit>(self);
    _bridge.state_keeper.start();
    _stateDirty.start(*_bridge.processor, [weakUnit] {
        // Released even when an observer throws.
        struct Retained {
            PulpAudioUnit* unit;
            ~Retained() {
                [unit release];
            }
        } const strong{objc_loadWeakRetained(&weakUnit->slot)};
        [strong.unit pulpReportStateDirty];
    });
    return self;
}

// ── Bus access ─────────────────────────────────────────────────────────────

- (AUAudioUnitBusArray *)outputBusses { return _outputBusArray; }
- (AUAudioUnitBusArray *)inputBusses { return _inputBusArray; }

// MIDI outputs. A host installs `MIDIOutputEventBlock` only for a unit that
// reports at least one output here, so a plug-in that produces MIDI but answers
// with an empty list never has its output delivered. One output, matching the
// single cable the render block writes to.
- (NSArray<NSString*>*)MIDIOutputNames {
    if (_bridge.produces_midi)
        return @[ @"MIDI Out" ];
    return @[];
}

// Bus format negotiation. The render block reads float, non-interleaved
// buffers, so anything else is refused. A channel count is accepted when the
// processor supports some bus layout in which this bus carries that many
// channels: its declared layout list when it has one, otherwise mono or stereo
// on a bus declared mono or stereo, and the declared width for any other bus.
// Testing "some layout" rather than "the layout with every other bus as it is
// now" lets a processor that needs matching input and output widths move both
// buses one after the other.
- (BOOL)shouldChangeToFormat:(AVAudioFormat*)format forBus:(AUAudioUnitBus*)bus {
    if (!_bridge.processor || format == nil || bus == nil)
        return NO;
    if (format.commonFormat != AVAudioPCMFormatFloat32 || format.interleaved)
        return NO;
    if (!(format.sampleRate > 0.0))
        return NO;
    const NSUInteger channels = format.channelCount;
    if (channels < 1 || channels > static_cast<NSUInteger>(pulp::format::au::kMaxChannels))
        return NO;

    const auto desc = _bridge.processor->descriptor();
    const bool is_input = bus.busType == AUAudioUnitBusTypeInput;
    const NSUInteger host_index = bus.index;
    const auto& au_declared = is_input ? _bridge.input_au_declared : _bridge.output_au_declared;
    const int au_count = is_input ? _bridge.input_au_count : _bridge.output_au_count;
    if (host_index >= static_cast<NSUInteger>(au_count))
        return NO;
    const int declared_index = au_declared[host_index];

    // Channel counts as they stand now, one entry per declared bus. A declared
    // bus the adapter does not expose (past the per-direction limit, or with no
    // channels) keeps its declared width.
    pulp::format::Processor::BusesLayout current;
    for (const auto& declared : desc.input_buses)
        current.inputs.push_back(declared.default_channels);
    for (const auto& declared : desc.output_buses)
        current.outputs.push_back(declared.default_channels);
    const auto fill_current = [](std::vector<int>& counts, AUAudioUnitBusArray* array,
                                 const std::array<int, pulp::format::au::AUBridge::kMaxBuses>& map,
                                 int map_count) {
        for (int k = 0; k < map_count; ++k) {
            const auto declared = static_cast<std::size_t>(map[static_cast<std::size_t>(k)]);
            if (declared < counts.size())
                counts[declared] =
                    static_cast<int>(array[static_cast<NSUInteger>(k)].format.channelCount);
        }
    };
    fill_current(current.inputs, _inputBusArray, _bridge.input_au_declared, _bridge.input_au_count);
    fill_current(current.outputs, _outputBusArray, _bridge.output_au_declared,
                 _bridge.output_au_count);

    auto& changed_side = is_input ? current.inputs : current.outputs;
    const auto changed_index = static_cast<std::size_t>(declared_index);
    if (changed_index >= changed_side.size())
        return NO;

    const int proposed = static_cast<int>(channels);
    const auto supported = [&](pulp::format::Processor::BusesLayout layout) {
        if (!_bridge.processor->is_bus_layout_supported(layout))
            return false;
        const int inputs = layout.inputs.empty() ? 0 : layout.inputs.front();
        const int outputs = layout.outputs.empty() ? 0 : layout.outputs.front();
        return pulp::format::au::au_v3_channel_pair_supported(*_bridge.processor, inputs, outputs);
    };

    // The bus alone moves.
    auto layout = current;
    (is_input ? layout.inputs : layout.outputs)[changed_index] = proposed;
    if (supported(layout))
        return YES;

    // The main input and main output move together.
    if (declared_index == 0 && !layout.inputs.empty() && !layout.outputs.empty()) {
        layout.inputs[0] = proposed;
        layout.outputs[0] = proposed;
        if (supported(layout))
            return YES;
    }

    // One of the layouts the descriptor lists.
    for (const auto& declared_layout : desc.supported_bus_layouts) {
        const auto& side = is_input ? declared_layout.inputs : declared_layout.outputs;
        if (changed_index < side.size() && side[changed_index] == proposed &&
            supported({declared_layout.inputs, declared_layout.outputs}))
            return YES;
    }
    return NO;
}

- (NSArray<NSNumber *> *)channelCapabilities {
    if (!_bridge.processor) return nil;
    NSMutableArray<NSNumber *> *result = [NSMutableArray array];
    for (const auto& pair : pulp::format::au::au_v3_channel_pairs(*_bridge.processor)) {
        [result addObject:@(pair.inputs)];
        [result addObject:@(pair.outputs)];
    }
    return result;
}

// ── Required property overrides ────────────────────────────────────────────

- (NSTimeInterval)latency {
    if (!_bridge.processor) return 0.0;
    // Route the non-negative latency clamp through the host-quirks policy so
    // PULP_HOST_QUIRKS=off reports raw latency too.
    int samples = pulp::format::reported_latency_samples(
        _bridge.processor->latency_samples(), _bridge.host_quirks);
    return _bridge.sample_rate > 0 ? static_cast<double>(samples) / _bridge.sample_rate : 0.0;
}

- (NSTimeInterval)tailTime {
    if (!_bridge.processor) return 0.0;
    auto tail = _bridge.processor->descriptor().tail_samples;
    if (tail < 0) return std::numeric_limits<double>::infinity();
    return tail > 0 ? static_cast<double>(tail) / _bridge.sample_rate : 0.0;
}

// AUAudioUnit manages host user presets through its own store.
- (BOOL)supportsUserPresets {
#if TARGET_OS_OSX
    // On macOS 27, the remote AU extension context can terminate on
    // presetStateFor:reply:. Avoid advertising that host preset path.
    if (@available(macOS 27.0, *))
        return NO;
#endif
    return YES;
}
- (BOOL)canProcessInPlace {
    return NO;
}

// MPE capability advertisement. Logic (and any MPE-aware host) reads this to
// decide whether to route an MPE zone's per-member-channel stream at all, so a
// plug-in with the MPE sidecar wired but this property unanswered is never
// offered MPE input. Bridged to the v2 kAudioUnitProperty_SupportsMPE.
// `mpe.enabled` is the same descriptor opt-in the render block gates on, so
// what the host is told and what the adapter does cannot drift.
- (BOOL)supportsMPE {
    return _bridge.mpe.enabled ? YES : NO;
}

// MIDI protocol negotiation. An AU that does not override this "will default to
// receiving legacy MIDI" (AUAudioUnit.h), which folds 16-bit velocity and
// 32-bit controller values down to 7 bits before the Processor ever sees them.
// Declaring kMIDIProtocol_2_0 makes the host translate its stream to MIDI 2.0
// and deliver it as AURenderEventMIDIEventList, which the render block decodes
// into the UMP sidecar at full resolution.
//
// Gated on the descriptor opt-in: a plug-in that does not declare supports_ump
// defers to super, so its delivery stays byte-for-byte what it is today.
- (MIDIProtocolID)AudioUnitMIDIProtocol API_AVAILABLE(macos(12.0), ios(15.0), tvos(15.0)) {
    if (_bridge.ump_enabled)
        return kMIDIProtocol_2_0;
    return [super AudioUnitMIDIProtocol];
}

// ── Presets ────────────────────────────────────────────────────────────────

- (NSArray<AUAudioUnitPreset*>*)factoryPresets {
    const auto& table = _bridge.factory_presets;
    const NSUInteger count = static_cast<NSUInteger>(table.size());
    // nil, not an empty array: a host reads an empty array as "this plug-in has
    // a factory bank that happens to be empty" and shows the menu anyway.
    if (count == 0)
        return nil;

    NSMutableArray<AUAudioUnitPreset*>* presets = [NSMutableArray arrayWithCapacity:count];
    for (NSUInteger i = 0; i < count; ++i) {
        AUAudioUnitPreset* preset = [[AUAudioUnitPreset alloc] init];
        preset.number = static_cast<NSInteger>(i);
        preset.name = [NSString stringWithUTF8String:table.name_at(i).c_str()];
        [presets addObject:preset];
#if !__has_feature(objc_arc)
        [preset release];
#endif
    }
    return presets;
}

- (AUAudioUnitPreset*)currentPreset {
    return _currentPreset;
}

- (void)setCurrentPreset:(AUAudioUnitPreset*)currentPreset {
    if (currentPreset == nil) {
#if !__has_feature(objc_arc)
        [_currentPreset release];
#endif
        _currentPreset = nil;
        return;
    }

    // Apple's contract: a non-negative number is a factory preset the plug-in
    // owns; a negative one is a user preset the base class stored for us.
    if (currentPreset.number >= 0) {
        const auto index = static_cast<std::size_t>(currentPreset.number);
        if (_bridge.factory_presets.preset_at(index) == nullptr)
            return;
        [self willChangeValueForKey:@"allParameterValues"];
        const bool loaded = _bridge.factory_presets.load(index);
        [self didChangeValueForKey:@"allParameterValues"];
        if (!loaded)
            return;
    } else {
        if (![self supportsUserPresets])
            return;
        NSError* error = nil;
        NSDictionary<NSString*, id>* state = [self presetStateFor:currentPreset error:&error];
        if (state == nil) {
            // A nil `name` is legal on AUAudioUnitPreset, and -UTF8String on
            // nil yields a null char* that std::format would read.
            const char* label = currentPreset.name != nil ? currentPreset.name.UTF8String : "";
            pulp::runtime::log_warn("AU: user preset '{}' could not be read",
                                    label != nullptr ? label : "");
            return;
        }
        // setFullState: takes the state-restore gate, so this cannot run while
        // the render block is inside process().
        [self willChangeValueForKey:@"allParameterValues"];
        [self setFullState:state];
        [self didChangeValueForKey:@"allParameterValues"];
    }

    if (_currentPreset != currentPreset) {
#if !__has_feature(objc_arc)
        [_currentPreset release];
        _currentPreset = [currentPreset retain];
#else
        _currentPreset = currentPreset;
#endif
    }
}

- (AURenderContextObserver)renderContextObserver {
    auto* bridge = &_bridge;
    AURenderContextObserver observer = ^(const AudioUnitRenderContext *context) {
        // The OS calls this on the realtime render thread immediately before a
        // render whose workgroup changed. Copy only the host-owned workgroup
        // value; the AudioUnitRenderContext struct itself is callback-scoped.
        // GraphRuntimeWorkerPool publishes pointer + generation coherently and
        // auxiliary workers perform their own leave/join before another batch.
        // os_retain/os_release are deliberately absent: Apple marks this block
        // CA_REALTIME_API but does not document reference-count operations as
        // RT-safe. Lifetime instead follows the render-context observer
        // protocol described in AudioUnitProperties.h.
        if (bridge->audio_workgroup_client) {
            bridge->audio_workgroup_client->set_audio_workgroup_from_render_context(
                context ? reinterpret_cast<void*>(context->workgroup) : nullptr);
            // Apple's render-context contract requires auxiliary realtime
            // threads to leave the preceding workgroup and join the new one as
            // part of this observer call. The full-participant barrier is
            // allocation-free, lock-free, and relax-only on the render thread;
            // it returns only after every worker has completed leave(old) and
            // acknowledged its join result.
            (void)bridge->audio_workgroup_client->prepare_audio_workgroup_for_render();
        }
    };
#if __has_feature(objc_arc)
    return [observer copy];
#else
    return [[observer copy] autorelease];
#endif
}

- (AUParameterTree *)parameterTree {
    // Built once and retained: the host observes THESE AUParameter objects, so a
    // per-call rebuild would push UI edits into throwaway objects the host isn't
    // watching (breaking automation recording).
    if (_parameterTree) return _parameterTree;

    auto params = _bridge.store.all_params();
    NSMutableArray<AUParameter *> *auParams = [NSMutableArray new];

    for (const auto& p : params) {
        AUParameterAddress address = static_cast<AUParameterAddress>(p.id);
        NSString *identifier = [NSString stringWithFormat:@"param_%u", p.id];
        NSString *name = [NSString stringWithUTF8String:p.name.c_str()];

        // Map units
        AudioUnitParameterUnit unit = kAudioUnitParameterUnit_Generic;
        if (p.unit == "dB") unit = kAudioUnitParameterUnit_Decibels;
        else if (p.unit == "Hz") unit = kAudioUnitParameterUnit_Hertz;
        else if (p.unit == "%") unit = kAudioUnitParameterUnit_Percent;
        else if (pulp::state::is_boolean_param(p))
            unit = kAudioUnitParameterUnit_Boolean;

        NSMutableArray<NSString *> *valueStrings = nil;
        if (!p.value_labels.empty()) {
            valueStrings = [NSMutableArray arrayWithCapacity:p.value_labels.size()];
            for (const auto& label : p.value_labels) {
                [valueStrings addObject:[NSString stringWithUTF8String:label.c_str()]];
            }
        }

        // Same three-attribute projection as the v2 adapter (see
        // au_v2_common.cpp for why each AU flag is the matching one): a
        // read-only parameter withholds IsWritable and gains MeterReadOnly, a
        // hidden one takes the ExpertMode display hint, and a non-automatable
        // one takes NonRealTime.
        AudioUnitParameterOptions auFlags = kAudioUnitParameterFlag_IsReadable;
        if (pulp::state::is_read_only_param(p))
            auFlags |= kAudioUnitParameterFlag_MeterReadOnly;
        else
            auFlags |= kAudioUnitParameterFlag_IsWritable;
        if (pulp::state::is_hidden_param(p))
            auFlags |= kAudioUnitParameterFlag_ExpertMode;
        if (pulp::state::is_meta_param(p))
            auFlags |= kAudioUnitParameterFlag_IsGlobalMeta;
        if (!pulp::state::is_automatable_param(p))
            auFlags |= kAudioUnitParameterFlag_NonRealTime;

        AUParameter* auParam = [AUParameterTree createParameterWithIdentifier:identifier
                                                                         name:name
                                                                      address:address
                                                                          min:p.range.min
                                                                          max:p.range.max
                                                                         unit:unit
                                                                     unitName:nil
                                                                        flags:auFlags
                                                                 valueStrings:valueStrings
                                                          dependentParameters:nil];
        auParam.value = p.range.default_value;
        [auParams addObject:auParam];
    }

    AUParameterTree *tree = [AUParameterTree createTreeWithChildren:auParams];

    // Wire parameter changes from host to StateStore
    __unsafe_unretained PulpAudioUnit* weakSelf = self;
    tree.implementorValueObserver = ^(AUParameter *param, AUValue value) {
        PulpAudioUnit* strongSelf = weakSelf;
        if (!strongSelf) return;
        // AUv3 may call implementorValueObserver from any thread,
        // including the render thread. Use the RT-safe path so a Main
        // listener attached to this store doesn't trigger an EventLoop
        // dispatch lambda allocation on a possibly-audio thread.
        //
        // Guard the inline UI→host listener (below): this is the host's (or our
        // own -setValue:) write, so it must NOT be echoed back to the host. The
        // RAII guard save/restores the thread_local flag so a nested write or an
        // early return can't leave it stuck (the listener it suppresses runs
        // synchronously on this thread — ListenerThread::Audio, below).
        pulp::format::au::ScopedAuV3HostWriting host_writing;
        strongSelf->_bridge.store.set_value_rt(
            static_cast<pulp::state::ParamID>(param.address), value);
    };

    tree.implementorValueProvider = ^AUValue(AUParameter *param) {
        PulpAudioUnit* strongSelf = weakSelf;
        if (!strongSelf) return 0.0f;
        return strongSelf->_bridge.store.get_value(
            static_cast<pulp::state::ParamID>(param.address));
    };

    tree.implementorStringFromValueCallback = ^NSString *(AUParameter *param, const AUValue *value) {
        AUValue v = value ? *value : param.value;
        PulpAudioUnit* strongSelf = weakSelf;
        if (strongSelf) {
            auto* info = strongSelf->_bridge.store.info(
                static_cast<pulp::state::ParamID>(param.address));
            if (info) {
                auto str = pulp::format::format_parameter_text(*info, v);
                return [NSString stringWithUTF8String:str.c_str()];
            }
        }
        return [NSString stringWithFormat:@"%.2f", v];
    };

    tree.implementorValueFromStringCallback = ^AUValue(AUParameter *param, NSString *text) {
        PulpAudioUnit* strongSelf = weakSelf;
        if (!strongSelf || !text) return param.value;
        const auto* info = strongSelf->_bridge.store.info(
            static_cast<pulp::state::ParamID>(param.address));
        if (!info) return param.value;
        const char* utf8 = [text UTF8String];
        if (!utf8) return param.value;
        const auto parsed = pulp::format::parse_parameter_text(*info, utf8);
        return parsed ? *parsed : param.value;
    };

    // Retain: this file is MRC, and `tree` is autoreleased — without a retain it
    // would dangle once the surrounding autorelease pool drains.
    _parameterTree = [tree retain];

    // Originator token: passed to -setValue:originator:… so the host's recording
    // observer is notified while excluding the originator (a no-op observer we own).
    _automationToken = [tree tokenByAddingParameterObserver:^(AUParameterAddress, AUValue) {}];

    // ── UI → host: record automation when the editor moves a parameter ───────
    // When a StateStore edit happens that did NOT come from the host, push it to
    // the matching AUParameter so the host (Logic) records it. Registered as an
    // Audio (inline) listener so it runs synchronously on whichever thread set
    // the store: a UI edit fires it on the main thread (where -setValue: is
    // valid), and a host write fires it with g_au_v3_host_writing set so it is
    // suppressed. Every render-thread store write is bracketed by the RAII guard
    // (both implementorValueObserver and the render block's
    // AURenderEventParameter handler), so this listener early-returns there and
    // -setValue: is never called from audio.
    _automationListener = _bridge.store.add_listener(
        [weakSelf](pulp::state::ParamID id, float value) {
            if (pulp::format::au::g_au_v3_host_writing) return;
            PulpAudioUnit* s = weakSelf;
            if (!s || !s->_parameterTree) return;
            AUParameter* p =
                [s->_parameterTree parameterWithAddress:static_cast<AUParameterAddress>(id)];
            if (!p) return;
            // Suppress re-entry through implementorValueObserver while -setValue:
            // pushes back to the host. RAII so an ObjC exception out of
            // -setValue: restores the flag rather than leaving it stuck.
            pulp::format::au::ScopedAuV3HostWriting host_writing;
            [p setValue:value
              originator:s->_automationToken
               atHostTime:0
                eventType:AUParameterAutomationEventTypeValue];
        },
        pulp::state::ListenerThread::Audio);

    // ── Gesture begin/end → host Touch/Release (clean automation-pass bounds) ─
    // The native widget binding (parameter_binding.hpp) fires begin_gesture on
    // drag start and end_gesture on drag end; relay those as Touch / Release so
    // Logic's Touch/Latch modes bracket the pass correctly. Inlined per lambda
    // (no shared ObjC block) — MRC would not Block_copy a stack block captured by
    // a C++ closure that outlives this scope.
    auto sendGesture = [](PulpAudioUnit* s, pulp::state::ParamID id,
                          AUParameterAutomationEventType type) {
        if (!s || !s->_parameterTree) return;
        AUParameter* p =
            [s->_parameterTree parameterWithAddress:static_cast<AUParameterAddress>(id)];
        if (!p) return;
        pulp::format::au::g_au_v3_host_writing = true;
        [p setValue:p.value originator:s->_automationToken atHostTime:0 eventType:type];
        pulp::format::au::g_au_v3_host_writing = false;
    };
    _bridge.store.set_gesture_callbacks(
        [weakSelf, sendGesture](pulp::state::ParamID id) {
            sendGesture(weakSelf, id, AUParameterAutomationEventTypeTouch);
        },
        [weakSelf, sendGesture](pulp::state::ParamID id) {
            sendGesture(weakSelf, id, AUParameterAutomationEventTypeRelease);
        });

    return _parameterTree;
}

// Dual-tracked bypass.
//
// Hosts read these to render the bypass button in their channel-strip UI
// (Logic) or treat them as the source of truth for the bypass automation
// lane (MainStage). Without dual tracking, one surface goes stale.
//
// Strategy: when the plugin exposes a parameter named "Bypass" (boolean,
// 0..1, step==1) we treat that StateStore parameter as authoritative
// — write to it via the RT-safe path so a host setShouldBypassEffect:
// call propagates to the plugin's parameter lane (and any UI bindings
// observing it) without allocating on the audio thread. When the plugin
// has no Bypass param, we keep the request in a bridge-local atomic so
// the AUAudioUnit contract still works (the render block then handles
// pass-through itself; see internalRenderBlock).
- (BOOL)shouldBypassEffect {
    if (_bridge.bypass_param_id != 0) {
        return _bridge.store.get_value(_bridge.bypass_param_id) >= 0.5f
            ? YES : NO;
    }
    return _bridge.bypass_flag.load(std::memory_order_acquire) ? YES : NO;
}

- (void)setShouldBypassEffect:(BOOL)bypass {
    if (_bridge.bypass_param_id != 0) {
        // RT-safe — the AU v3 host may call this from a high-priority
        // thread that touches the render path; never allocate.
        _bridge.store.set_value_rt(_bridge.bypass_param_id,
                                   bypass ? 1.0f : 0.0f);
    }
    _bridge.bypass_flag.store(bypass ? true : false,
                              std::memory_order_release);
}

// AUAudioUnit.renderingOffline — the host sets this true before a
// faster-than-real-time (offline) render such as a bounce, false otherwise.
// Capture it into a bridge-local atomic the render block reads so the processor
// gets ProcessMode::Offline; call super so the base class state stays correct.
- (void)setRenderingOffline:(BOOL)flag {
    [super setRenderingOffline:flag];
    _bridge.rendering_offline.store(flag ? true : false, std::memory_order_release);
}

// ── Render resources ───────────────────────────────────────────────────────

- (BOOL)allocateRenderResourcesAndReturnError:(NSError **)outError {
    if (![super allocateRenderResourcesAndReturnError:outError]) return NO;
    _bridge.timing_discontinuity_pending.store(true, std::memory_order_release);

    _bridge.sample_rate = _outputBus.format.sampleRate;
    _bridge.max_frames = self.maximumFramesToRender;

    // Adopt the channel counts the host settled on. They equal the declared
    // widths unless the host negotiated another layout through
    // -shouldChangeToFormat:forBus:.
    {
        const auto clamp_channels = [](AUAudioUnitBus* bus) {
            return std::min(static_cast<int>(bus.format.channelCount),
                            pulp::format::au::kMaxChannels);
        };
        _bridge.output_channels = clamp_channels(_outputBus);
        if (_inputBus)
            _bridge.input_channels = clamp_channels(_inputBus);
        if (_bridge.sidechain_channels > 0)
            _bridge.sidechain_channels = clamp_channels(
                _inputBusArray[static_cast<NSUInteger>(_bridge.sidechain_bus_index)]);
        for (int i = 0; i < _bridge.extra_input_count; ++i) {
            auto& extra = _bridge.extra_inputs[static_cast<std::size_t>(i)];
            extra.channels = clamp_channels(_inputBusArray[static_cast<NSUInteger>(extra.au_bus)]);
        }
        for (int i = 0; i < _bridge.aux_output_count; ++i) {
            auto& aux = _bridge.aux_outputs[static_cast<std::size_t>(i)];
            aux.channels = clamp_channels(_outputBusArray[static_cast<NSUInteger>(aux.au_bus)]);
        }
    }
    if (!pulp::format::au::au_v3_channel_pair_supported(*_bridge.processor, _bridge.input_channels,
                                                        _bridge.output_channels)) {
        if (outError) {
            *outError =
                [NSError errorWithDomain:@"com.pulp.auv3"
                                    code:-3
                                userInfo:@{
                                    NSLocalizedDescriptionKey :
                                        @"The settled input/output channel pair is not advertised"
                                }];
        }
        [super deallocateRenderResources];
        return NO;
    }
    _bridge.multi_cache_valid = false;
    const auto storage_samples =
        static_cast<std::size_t>(pulp::format::au::kMaxChannels) *
        static_cast<std::size_t>(_bridge.max_frames);
    _bridge.output_storage.assign(storage_samples, 0.0f);
    _bridge.input_storage.assign(storage_samples, 0.0f);
    _bridge.sidechain_storage.assign(storage_samples, 0.0f);
    _bridge.extra_input_storage.assign(
        storage_samples * static_cast<std::size_t>(_bridge.extra_input_count), 0.0f);
    _bridge.aux_output_storage.assign(
        storage_samples * static_cast<std::size_t>(_bridge.aux_output_count), 0.0f);

    // Pre-size the per-block MIDI buffers + UMP reassembler so the render block
    // appends without heap allocation. Capacity-limited: add()/add_sysex_copy()
    // drop past the reserved bound instead of growing (matches VST3/CLAP).
    _bridge.midi_in.reserve(pulp::format::au::AUBridge::kMaxEventsPerBlock,
                            pulp::format::au::AUBridge::kMaxSysexPerBlock,
                            pulp::format::au::AUBridge::kMaxSysexPayloadBytes);
    _bridge.midi_out.reserve(pulp::format::au::AUBridge::kMaxEventsPerBlock,
                             pulp::format::au::AUBridge::kMaxSysexPerBlock,
                             pulp::format::au::AUBridge::kMaxSysexPayloadBytes);
    _bridge.midi_in.set_realtime_capacity_limit(true);
    _bridge.midi_out.set_realtime_capacity_limit(true);
    _bridge.sysex_reassembler.reserve(
        pulp::format::au::AUBridge::kMaxSysexPayloadBytes);

    // Same pre-reserve + capacity-limit discipline for the native UMP stream:
    // past the bound add() drops and counts instead of growing on the audio
    // thread. Reserved unconditionally so a host that toggles the opt-in
    // between allocations never finds an unsized buffer.
    _bridge.ump_buffer.reserve(pulp::format::au::AUBridge::kMaxEventsPerBlock);
    _bridge.ump_buffer.set_realtime_capacity_limit(true);
    _bridge.ump_buffer.clear();

    // Reserve the MPE expression buffer so the render block never allocates: one
    // inbound MIDI event can fan out to several expression events (note-on +
    // bend + pressure + timbre). Reset the tracker so a fresh render-resource
    // allocation starts with no stale per-note state. Matches VST3's
    // setupProcessing.
    _bridge.mpe.reserve(pulp::format::au::AUBridge::kMaxEventsPerBlock);
    _bridge.mpe.reset();

    if (_bridge.processor) {
        pulp::format::PrepareContext ctx;
        ctx.sample_rate = _bridge.sample_rate;
        ctx.max_buffer_size = static_cast<int>(_bridge.max_frames);
        ctx.output_channels = _bridge.output_channels;
        ctx.input_channels = _bridge.input_channels;
        _bridge.processor->prepare(ctx);

        // Size the bypass dry-delay line to the reported latency so a bypassed
        // block emits `input[n - latency]`, matching the host's PDC on the wet
        // path. Off the render thread; a 0 latency leaves it a zero-copy
        // passthrough. Same policy the CLAP/VST3/AU v2 adapters apply.
        _bridge.bypass.prepare(pulp::format::reported_latency_samples(
            _bridge.processor->latency_samples(), _bridge.host_quirks));
    }

    pulp::runtime::log_info("AU: render resources at {} Hz, {} frames",
        _bridge.sample_rate, _bridge.max_frames);
    return YES;
}

// A host reset breaks the timeline the Processor last saw.
- (void)reset {
    [super reset];
    _bridge.timing_discontinuity_pending.store(true, std::memory_order_release);
    // Invalidate the multi-output render cache from the render thread's side:
    // the next request renders afresh even at a repeated time stamp.
    _bridge.reset_generation.fetch_add(1, std::memory_order_acq_rel);
}

- (void)deallocateRenderResources {
    pulp::format::clear_audio_workgroup_after_render_resources(
        _bridge.audio_workgroup_client);
    if (_bridge.processor) _bridge.processor->release();
    // Drop per-note expression state so a re-allocation does not route a stale
    // noteId to a voice that no longer exists (mirrors VST3's setActive(false)).
    _bridge.mpe.reset();
    _bridge.ump_buffer.clear();
    _bridge.multi_cache_valid = false;
    [super deallocateRenderResources];
}

// Symmetric teardown of the MainThreadDispatcher backend installed in init.
- (void)dealloc {
    _stateDirty.stop();

    // Contract editors still open in a retained view close in order (gestures
    // released, detached, destroyed) while the processor and store exist.
    _contractSessions.close_all();

    // Retained AUv3 editors must stop touching _bridge.processor/_bridge.store
    // before either C++ object begins destruction.
    _ownerAlive.retire();

    // Tear down parameter-automation wiring while the C++ StateStore (_bridge) is
    // still alive: drop the gesture callbacks + store listener that capture self,
    // remove our host observer token, and release the retained (MRC) tree.
    _bridge.store.set_gesture_callbacks({}, {});
    _automationListener.reset();
    if (_parameterTree && _automationToken) {
        [_parameterTree removeParameterObserver:_automationToken];
        _automationToken = nullptr;
    }
    [_parameterTree release];
    _parameterTree = nil;

    [_currentPreset release];
    _currentPreset = nil;

    if (_mainThreadToken != 0) {
        pulp::events::unregister_plugin_backend(_mainThreadToken);
        _mainThreadToken = 0;
    }

    // LAST: the final detach flushes the .pftrace and joins the auto-flush
    // timer, so it must come after every span this instance can still emit.
    // Explicit rather than left to ivar destruction — ObjC destroys C++ ivars
    // in reverse declaration order after -dealloc, which would run this FIRST.
    _tracing.reset();

    [super dealloc];
}

// ── Render block ───────────────────────────────────────────────────────────

- (AUInternalRenderBlock)internalRenderBlock {
    auto* bridge = &_bridge;

    // Capture the host's musical-context and transport-state blocks at
    // render-block construction time, per Apple's render-block contract.
    // AUAudioUnit::musicalContextBlock and transportStateBlock are KVO-able
    // read/write properties the host installs, often only after
    // `allocateRenderResources`. They are safe to invoke from the render
    // thread; the block we hand back to the host captures them via `__block`
    // so the call sites below stay self-contained.
    AUHostMusicalContextBlock musicalContextBlock = self.musicalContextBlock;
    AUHostTransportStateBlock transportStateBlock = self.transportStateBlock;

    AUInternalRenderBlock renderBlock = ^AUAudioUnitStatus(
        AudioUnitRenderActionFlags *actionFlags,
        const AudioTimeStamp *timestamp,
        AUAudioFrameCount frameCount,
        NSInteger outputBusNumber,
        AudioBufferList *outputData,
        const AURenderEvent *realtimeEventListHead,
        AURenderPullInputBlock __unsafe_unretained pullInputBlock)
    {
        // The observer completes a changed borrowed-handle transition before it
        // returns. Keep this idempotent entry guard so every render path also
        // verifies the current publication before *any* early exit.
        if (bridge->audio_workgroup_client) {
            (void)bridge->audio_workgroup_client->prepare_audio_workgroup_for_render();
        }

        // Every exit before Processor::process() marks the block skipped, so a
        // following block without a valid mSampleTime is reported as
        // discontinuous rather than as the next contiguous one.
        if (!bridge->processor) {
            bridge->timing_block_skipped = true;
            if (outputData) {
                for (UInt32 i = 0; i < outputData->mNumberBuffers; ++i) {
                    if (outputData->mBuffers[i].mData) {
                        memset(outputData->mBuffers[i].mData, 0, outputData->mBuffers[i].mDataByteSize);
                    }
                }
            }
            return noErr;
        }
        if (!outputData) {
            bridge->timing_block_skipped = true;
            return noErr;
        }
        // Max-block contract for AU v3 is REJECT, not clamp. Unlike the
        // push-based adapters (CLAP/VST3 clamp+zero-fill; AAX grows its offline
        // scratch), AU renders through a pull graph: pullInputBlock feeds
        // upstream at `frameCount`, so clamping would advance this node by fewer
        // frames than the host and its siblings, desyncing the pull chain.
        // `maximumFramesToRender` is a hard host contract (queried up front and
        // never exceeded; auval never overruns it), and kAudioUnitErr_TooMany-
        // FramesToProcess is the spec-defined response. Returning it here also
        // upholds the frameCount <= max_frames invariant the scratch asserts
        // below rely on.
        if (frameCount > bridge->max_frames) {
            bridge->timing_block_skipped = true;
            return kAudioUnitErr_TooManyFramesToProcess;
        }

        // Flush denormals to zero for the whole render-block body so quiet
        // tails in recursive filter/reverb/feedback state can't stall the
        // host's audio thread, then restore its prior FP mode on scope exit.
        // See docs/guides/dsp-threading.md "Numeric mode".
        pulp::signal::ScopedFlushDenormals flush_denormals;

        const UInt32 expectedOutChans =
            bridge->output_channels > 0 &&
                    bridge->output_channels <= pulp::format::au::kMaxChannels
                ? static_cast<UInt32>(bridge->output_channels)
                : 0;
        const auto failClosed = [&] {
            bridge->timing_block_skipped = true;
            pulp::format::detail::zero_audio_buffer_list(outputData);
            if (actionFlags)
                *actionFlags |= kAudioUnitRenderAction_OutputIsSilence;
            bridge->processor->set_sidechain(nullptr);
            bridge->store.reset_triggers_rt();
            return noErr;
        };
        // AUv3 may provide null output mData and ask the Audio Unit to supply
        // storage, so validate topology here and storage after substitution.
        // An unknown output bus or wrong/fewer/more channel buffers is not that
        // valid contract: silence the block and never publish it to DSP.
        if (outputBusNumber != 0 || expectedOutChans == 0 ||
            !pulp::format::detail::audio_buffer_list_shape_matches(
                outputData, expectedOutChans)) {
            return failClosed();
        }

        bridge->param_events.clear();

        const UInt32 outChans = expectedOutChans;

        // Hard invariant, not a live allocation: output_storage was sized to
        // kMaxChannels * max_frames in allocateRenderResources, outChans is
        // clamped to kMaxChannels, and frameCount is clamped to max_frames
        // above — so the scratch always fits. Assert it (debug/sanitizer
        // builds) instead of an on-the-audio-thread assign().
        [[maybe_unused]] const std::size_t neededOutputStorage =
            static_cast<std::size_t>(outChans) * frameCount;
        PULP_DBG_ASSERT(bridge->output_storage.size() >= neededOutputStorage,
            "AU render: output_storage undersized; allocateRenderResources must "
            "pre-size to kMaxChannels * max_frames");

        // Output buffer view (uses preallocated scratch when the host passes
        // null mData during validation/probing).
        for (UInt32 i = 0; i < outChans; ++i) {
            auto& buffer = outputData->mBuffers[i];
            if (!buffer.mData || buffer.mDataByteSize < frameCount * sizeof(float)) {
                buffer.mNumberChannels = 1;
                buffer.mDataByteSize = frameCount * sizeof(float);
                buffer.mData = bridge->output_storage.data() +
                    static_cast<std::size_t>(i) * frameCount;
            }
            bridge->output_ptrs[i] = static_cast<float*>(buffer.mData);
        }
        pulp::audio::BufferView<float> output_view(bridge->output_ptrs, outChans, frameCount);

        // Input: pull from upstream if we have input channels
        pulp::audio::BufferView<const float> input_view;
        if (pullInputBlock && bridge->input_channels > 0) {
            auto& abl = bridge->input_abl;
            const UInt32 inChans = std::min(
                static_cast<UInt32>(bridge->input_channels),
                static_cast<UInt32>(pulp::format::au::kMaxChannels));
            abl.mNumberBuffers = inChans;
            [[maybe_unused]] const std::size_t input_samples =
                static_cast<std::size_t>(inChans) * frameCount;
            // Hard invariant (see output_storage above): input_storage is
            // pre-sized to kMaxChannels * max_frames, so it always fits — never
            // an assign() on the audio thread.
            PULP_DBG_ASSERT(bridge->input_storage.size() >= input_samples,
                "AU render: input_storage undersized; allocateRenderResources "
                "must pre-size to kMaxChannels * max_frames");
            // A pull source is allowed to return a silent block by leaving
            // mData null. Clear the adapter-owned fallback first so a stateful
            // Processor still receives explicit zero input and can emit its
            // recursive tail; no host allocation is required.
            std::fill_n(bridge->input_storage.begin(), input_samples, 0.0f);
            for (UInt32 i = 0; i < inChans; ++i) {
                abl.mBuffers[i].mNumberChannels = 1;
                abl.mBuffers[i].mDataByteSize = frameCount * sizeof(float);
                abl.mBuffers[i].mData =
                    bridge->input_storage.data() +
                    static_cast<std::size_t>(i) * frameCount;
            }

            AudioUnitRenderActionFlags pullFlags = 0;
            auto status = pullInputBlock(&pullFlags, timestamp, frameCount, 0,
                reinterpret_cast<AudioBufferList*>(&abl));
            if (status == noErr) {
                auto* inputAbl = reinterpret_cast<AudioBufferList*>(&abl);
                // Declaring zero buffers is a pull source publishing an
                // explicitly silent block: a signal, not storage to validate.
                // The pre-zeroed adapter scratch stands in for it so a
                // stateful Processor still sees an explicit zero input.
                const bool silent_pull = inputAbl->mNumberBuffers == 0;
                // Anything else is a declared active main input, and both its
                // shape and its backing storage must be real. A buffer the
                // source declared but left null or undersized is a malformed
                // render, not an invitation to substitute adapter scratch and
                // run DSP over it.
                if (!silent_pull &&
                    (!pulp::format::detail::audio_buffer_list_shape_matches(inputAbl, inChans) ||
                     !pulp::format::detail::audio_buffer_list_has_storage(inputAbl, frameCount,
                                                                          sizeof(float)))) {
                    return failClosed();
                }
                for (UInt32 i = 0; i < inChans; ++i) {
                    bridge->input_ptrs[i] = silent_pull
                                                ? bridge->input_storage.data() +
                                                      static_cast<std::size_t>(i) * frameCount
                                                : static_cast<const float*>(abl.mBuffers[i].mData);
                }
                input_view = pulp::audio::BufferView<const float>(
                    bridge->input_ptrs, inChans, frameCount);
            } else {
                // A host may report a silent upstream block as a failed pull
                // while the source has no storage left. Treat that block as
                // zero input so stateful effects can emit their tail; output
                // storage is still validated above and remains fail-closed.
                for (UInt32 i = 0; i < inChans; ++i)
                    bridge->input_ptrs[i] =
                        bridge->input_storage.data() + static_cast<std::size_t>(i) * frameCount;
                input_view =
                    pulp::audio::BufferView<const float>(bridge->input_ptrs, inChans, frameCount);
            }
        }

        // Sidechain: pull bus 1 into its own ABL so it doesn't alias the main
        // input block. Processor::set_sidechain() takes a BufferView that
        // remains valid for the duration of process().
        pulp::audio::BufferView<const float> sidechain_view;
        int scChans = bridge->sidechain_channels;
        if (pullInputBlock && scChans > 0) {
            UInt32 scBufs = std::min(static_cast<UInt32>(scChans),
                                     static_cast<UInt32>(pulp::format::au::kMaxChannels));
            // Hard invariant (see output_storage above): sidechain_storage is
            // pre-sized to kMaxChannels * max_frames, so it always fits — never
            // an assign() on the audio thread.
            [[maybe_unused]] std::size_t needed =
                static_cast<std::size_t>(scBufs) * frameCount;
            PULP_DBG_ASSERT(bridge->sidechain_storage.size() >= needed,
                "AU render: sidechain_storage undersized; allocateRenderResources "
                "must pre-size to kMaxChannels * max_frames");
            auto& scAbl = bridge->sidechain_abl;
            scAbl.mNumberBuffers = scBufs;
            for (UInt32 i = 0; i < scBufs; ++i) {
                scAbl.mBuffers[i].mNumberChannels = 1;
                scAbl.mBuffers[i].mDataByteSize = frameCount * sizeof(float);
                scAbl.mBuffers[i].mData =
                    bridge->sidechain_storage.data() + i * frameCount;
            }
            AudioUnitRenderActionFlags pullFlags = 0;
            // The sidechain's bus index follows the bus-array order from
            // initWithComponentDescription: 1 behind a main input, 0 without.
            auto scStatus =
                pullInputBlock(&pullFlags, timestamp, frameCount, bridge->sidechain_bus_index,
                               reinterpret_cast<AudioBufferList*>(&scAbl));
            if (scStatus == noErr) {
                auto* sidechainAbl = reinterpret_cast<AudioBufferList*>(&scAbl);
                if (!pulp::format::detail::audio_buffer_list_shape_matches(
                        sidechainAbl, scBufs) ||
                    !pulp::format::detail::audio_buffer_list_has_storage(
                        sidechainAbl, frameCount, sizeof(float))) {
                    return failClosed();
                }
                for (UInt32 i = 0; i < scBufs; ++i) {
                    bridge->sidechain_ptrs[i] =
                        static_cast<const float*>(scAbl.mBuffers[i].mData);
                }
                sidechain_view = pulp::audio::BufferView<const float>(
                    bridge->sidechain_ptrs, scBufs, frameCount);
                bridge->processor->set_sidechain(&sidechain_view);
            } else {
                bridge->processor->set_sidechain(nullptr);
            }
        } else {
            bridge->processor->set_sidechain(nullptr);
        }

        // Additional input buses: pulled like the sidechain, each into its own
        // storage, and handed to the processor as auxiliary input buses. A
        // bus the host leaves unconnected, or whose pull fails, reads as
        // silence so a stateful processor still sees explicit zero input.
        for (int e = 0; e < bridge->extra_input_count; ++e) {
            auto& extra = bridge->extra_inputs[static_cast<std::size_t>(e)];
            const UInt32 chans = std::min(static_cast<UInt32>(extra.channels),
                                          static_cast<UInt32>(pulp::format::au::kMaxChannels));
            const std::size_t base = static_cast<std::size_t>(e) *
                                     static_cast<std::size_t>(pulp::format::au::kMaxChannels) *
                                     bridge->max_frames;
            PULP_DBG_ASSERT(bridge->extra_input_storage.size() >= base + chans * frameCount,
                            "AU render: extra_input_storage undersized; allocateRenderResources "
                            "must pre-size every extra input bus");
            float* storage = bridge->extra_input_storage.data() + base;
            std::fill_n(storage, static_cast<std::size_t>(chans) * frameCount, 0.0f);
            auto& abl = bridge->extra_input_abl[static_cast<std::size_t>(e)];
            abl.mNumberBuffers = chans;
            for (UInt32 i = 0; i < chans; ++i) {
                abl.mBuffers[i].mNumberChannels = 1;
                abl.mBuffers[i].mDataByteSize = frameCount * sizeof(float);
                abl.mBuffers[i].mData = storage + static_cast<std::size_t>(i) * frameCount;
            }
            bool pulled = false;
            if (pullInputBlock) {
                AudioUnitRenderActionFlags pullFlags = 0;
                const auto status = pullInputBlock(&pullFlags, timestamp, frameCount, extra.au_bus,
                                                   reinterpret_cast<AudioBufferList*>(&abl));
                pulled = status == noErr;
            }
            auto* list = reinterpret_cast<AudioBufferList*>(&abl);
            // A host may swap in its own buffers on a successful pull, or
            // declare none to publish silence. Anything else must be complete.
            const bool silent_pull = pulled && list->mNumberBuffers == 0;
            const bool usable =
                pulled && !silent_pull &&
                pulp::format::detail::audio_buffer_list_shape_matches(list, chans) &&
                pulp::format::detail::audio_buffer_list_has_storage(list, frameCount,
                                                                    sizeof(float));
            for (UInt32 i = 0; i < chans; ++i) {
                bridge->extra_input_ptrs[static_cast<std::size_t>(e)][i] =
                    usable ? static_cast<const float*>(list->mBuffers[i].mData)
                           : storage + static_cast<std::size_t>(i) * frameCount;
            }
        }

        // MIDI events. Short messages arrive as AURenderEventMIDI; sysex (and
        // long MIDI 2.0 UMP groups from AU v3.1+) arrive as
        // AURenderEventMIDIEventList. Long packets are routed into
        // MidiBuffer's variable-length sysex sidecar.
        // Reuse the bridge-owned, pre-reserved MIDI buffers (no per-block
        // construction / allocation). clear() empties the event list;
        // clear_sysex() recycles the pooled sysex payloads so the sidecar does
        // not leak last block's sysex into this one.
        pulp::midi::MidiBuffer& midi_in = bridge->midi_in;
        pulp::midi::MidiBuffer& midi_out = bridge->midi_out;
        // MIDI event times are placed like every other AU render event and
        // admitted against this render's frames: one outside the block, or
        // one that cannot be placed, is refused and counted on
        // ProcessContext::timing, never clamped. An event list counts once.
        pulp::format::EventTimeAdmission event_admission{static_cast<std::int64_t>(frameCount)};
        std::optional<double> event_block_sample_time;
        if (timestamp && (timestamp->mFlags & kAudioTimeStampSampleTimeValid) != 0)
            event_block_sample_time = timestamp->mSampleTime;
        const auto admit_event_time = [&](AUEventSampleTime event_sample_time) {
            return pulp::format::admit_au_event_time(
                event_admission, static_cast<std::int64_t>(event_sample_time),
                static_cast<std::int64_t>(AUEventSampleTimeImmediate), event_block_sample_time);
        };
        // No-alloc tripwire over the adapter-owned MIDI input translation: the
        // buffer reset, the render-event parse loop (short MIDI, UMP sysex7
        // reassembly into the pre-reserved payload pool), the guarded param
        // store-writes, and the event sort. All of this is pre-reserved /
        // capacity-limited, so it must not allocate. (The host transport
        // callbacks that follow — musicalContextBlock / transportStateBlock —
        // are Apple framework calls outside our control and are deliberately
        // outside this scope; process() gets its own scope below.)
        {
            pulp::runtime::ScopedNoAlloc midi_in_no_alloc;
            midi_in.clear();
            midi_in.clear_sysex();
            midi_out.clear();
            midi_out.clear_sysex();
            bridge->ump_buffer.clear();
            const AURenderEvent* event = realtimeEventListHead;
            while (event) {
                if (event->head.eventType == AURenderEventParameter ||
                    event->head.eventType == AURenderEventParameterRamp) {
                    const AUParameterEvent& p = event->parameter;
                    const auto param_id =
                        static_cast<pulp::state::ParamID>(p.parameterAddress);
                    const auto sample_offset =
                        pulp::format::au::block_relative_sample_offset(
                            p.eventSampleTime, timestamp, frameCount);
                    bridge->param_events.push({
                        param_id,
                        sample_offset,
                        static_cast<float>(p.value),
                        event->head.eventType == AURenderEventParameterRamp
                            ? static_cast<int32_t>(p.rampDurationSampleFrames)
                            : 0,
                    });
                    // This is the host playing back automation, so it must NOT echo
                    // back to the host: guard the inline UI→host automation listener
                    // exactly like implementorValueObserver does. `set_value_rt` →
                    // notify_rt fires _automationListener SYNCHRONOUSLY on this
                    // render thread (it is registered ListenerThread::Audio); the
                    // guard flag is thread_local, so bracketing this write
                    // short-circuits that same-thread listener (its
                    // `if (g_au_v3_host_writing) return;` guard) — no -setValue:
                    // (lock-taking / allocating Foundation ObjC) on the audio thread,
                    // and no value echoed straight back into the pass the host is
                    // already recording. RAII so the flag is restored even if a
                    // nested write or early-out intervenes.
                    {
                        pulp::format::au::ScopedAuV3HostWriting host_writing;
                        bridge->store.set_value_rt(param_id,
                                                   static_cast<float>(p.value));
                    }
                } else if (event->head.eventType == AURenderEventMIDI) {
                    const AUMIDIEvent& m = event->MIDI;
                    // A well-formed short MIDI message has a status byte
                    // (MSB set) and total length 1..3. Skip anything else.
                    const auto offset = (m.length >= 1 && m.length <= 3 && (m.data[0] & 0x80))
                                            ? admit_event_time(event->head.eventSampleTime)
                                            : std::nullopt;
                    if (offset) {
                        pulp::midi::MidiEvent me;
                        me.message = choc::midi::ShortMessage(
                            m.data[0],
                            m.length > 1 ? m.data[1] : uint8_t(0),
                            m.length > 2 ? m.data[2] : uint8_t(0));
                        me.sample_offset = *offset;
                        midi_in.add(me);
                        // A host is free to keep using this transport even
                        // after the unit reports kMIDIProtocol_2_0 — the
                        // protocol governs MIDIEventList delivery, not whether
                        // short MIDI stops. Promote to UMP here so an opted-in
                        // Processor sees one union stream and never has to ask
                        // which transport a note arrived on. Mirrors the CLAP
                        // adapter, which converts its MIDI 1.0 events for the
                        // same reason.
                        if (bridge->ump_enabled) {
                            bridge->ump_buffer.add(pulp::midi::midi1_event_to_ump2(me),
                                                   me.sample_offset);
                        }
                    }
                } else if (event->head.eventType == AURenderEventMIDIEventList) {
                    // AUMIDIEventList delivers UMP-encoded events. The
                    // UMP message-type nibble (bits 28-31 of word 0) identifies
                    // the message class; nibble 0x3 is sysex7 and reassembly is
                    // delegated to the shared UmpSysex7Reassembler in core/midi.
                    //
                    // The reassembler emits each completed logical sysex
                    // exactly once; we tag the resulting payload with the
                    // surrounding MIDIEventList's event sample time.
                    const auto& elist = event->MIDIEventsList;
                    const MIDIEventList* packets = &elist.eventList;
                    const auto list_offset = admit_event_time(event->head.eventSampleTime);
                    if (packets && list_offset) {
                        struct EmitCtx {
                            pulp::midi::MidiBuffer* sink;
                            int32_t sample_offset;
                        };
                        EmitCtx ctx{
                            &midi_in,
                            *list_offset,
                        };
                        // add_sysex_copy (not add_sysex(vector)) so the payload is
                        // copied into the buffer's pre-reserved realtime payload
                        // pool — add_sysex(std::vector) takes the vector by value and
                        // would allocate a fresh heap vector per sysex on the audio
                        // thread.
                        auto emit = [](const std::vector<uint8_t>& payload,
                                       void* user) {
                            auto* c = static_cast<EmitCtx*>(user);
                            c->sink->add_sysex_copy(payload.data(), payload.size(),
                                                    c->sample_offset, 0.0);
                        };

                        // Reuse the bridge's pre-reserved reassembler rather than
                        // constructing one per event (its accumulator/scratch are
                        // already sized). reset() clears any partial stream left by
                        // a previous event/block so an orphaned continue/end can't
                        // bleed across logical sysex boundaries.
                        auto& reassembler = bridge->sysex_reassembler;
                        reassembler.reset();
                        const MIDIEventPacket* pkt = &packets->packet[0];

                        for (UInt32 i = 0; i < packets->numPackets; ++i) {
                            // Walk this packet's UMP words with the shared
                            // spec-complete cursor: it advances each message by
                            // its true word length (type 0x3 is 2 words), so a
                            // multi-word message's trailing words never
                            // masquerade as a fresh header, and a truncated
                            // packet stops the walk before an over-read. Only
                            // type-0x3 (Data/SysEx7) feeds the reassembler.
                            pulp::midi::walk_ump_packet(
                                pkt->words, static_cast<uint32_t>(pkt->wordCount),
                                [&](uint8_t mt, const uint32_t* mw, uint32_t mwc) {
                                    if (mt == 0x3) {
                                        reassembler.feed_packet(mw[0], mw[1],
                                                                emit, &ctx);
                                        return;
                                    }
                                    // System (0x1), MIDI 1.0 channel voice
                                    // (0x2) and MIDI 2.0 channel voice (0x4).
                                    // Every other type (utility/JR timestamps,
                                    // 128-bit data) has no Processor-visible
                                    // representation yet and is skipped by its
                                    // true word length, not re-read.
                                    if (mt != 0x1 && mt != 0x2 && mt != 0x4)
                                        return;
                                    pulp::midi::UmpPacket packet;
                                    packet.word_count = static_cast<int>(mwc);
                                    for (uint32_t k = 0; k < mwc && k < packet.words.size(); ++k)
                                        packet.words[k] = mw[k];
                                    // Native UMP for a Processor that asked for
                                    // it: 16-bit velocity and 32-bit controller
                                    // values survive intact.
                                    if (bridge->ump_enabled)
                                        bridge->ump_buffer.add(packet, ctx.sample_offset);
                                    // MIDI 1.0 projection regardless, so the
                                    // MidiBuffer the Processor already reads —
                                    // and the MPE sidecar that runs off it —
                                    // see the same notes. Packets with no MIDI
                                    // 1.0 equivalent (per-note bend / per-note
                                    // CC) return false and reach an opted-in
                                    // Processor through the UMP buffer only.
                                    pulp::midi::MidiEvent me;
                                    if (pulp::midi::ump_to_midi1_event(packet, me)) {
                                        me.sample_offset = ctx.sample_offset;
                                        midi_in.add(me);
                                    }
                                });
                            pkt = reinterpret_cast<const MIDIEventPacket*>(
                                reinterpret_cast<const uint8_t*>(pkt) +
                                sizeof(MIDIEventPacket) +
                                (pkt->wordCount > 0 ? (pkt->wordCount - 1) * sizeof(UInt32) : 0));
                        }
                    }
                }
                event = event->head.next;
            }
            bridge->param_events.sort();
        } // end MIDI-input no-alloc scope

        // Forward what is in midi_out to the host via the AUv3
        // MIDIOutputEventBlock. The block is installed by the host on an
        // ARC-managed retained property; we capture it via `self` at
        // block-creation time so the retain cycle stays safe.
        const auto forward_midi_out = [&] {
            if (midi_out.size() > 0) {
                AUMIDIOutputEventBlock outBlock = self.MIDIOutputEventBlock;
                if (outBlock) {
                    for (const auto& e : midi_out) {
                        const auto blockSampleTime =
                            (timestamp && (timestamp->mFlags & kAudioTimeStampSampleTimeValid) != 0)
                                ? timestamp->mSampleTime
                                : static_cast<AUEventSampleTime>(AUEventSampleTimeImmediate);
                        const AUEventSampleTime sampleTime = static_cast<AUEventSampleTime>(
                            pulp::format::detail::au_event_sample_time(
                                blockSampleTime, e.sample_offset,
                                static_cast<int64_t>(AUEventSampleTimeImmediate)));
                        uint8_t bytes[3] = {0, 0, 0};
                        const uint32_t n = e.message.length();
                        if (n >= 1)
                            bytes[0] = e.data()[0];
                        if (n >= 2)
                            bytes[1] = e.data()[1];
                        if (n >= 3)
                            bytes[2] = e.data()[2];
                        // cable = 0 (single-port AUv3), length = short-msg size.
                        outBlock(sampleTime, 0, static_cast<NSInteger>(n), bytes);
                    }
                }
            }
        };

        // Bypass short-circuit. Consult the plugin's Bypass parameter when it
        // has one; otherwise the bridge-local atomic the host wrote via
        // setShouldBypassEffect:. When bypassed we skip `processor_->process()`
        // entirely and emit pass-through:
        //   * effects (input_channels > 0): copy input → output per
        //     channel, padding extra outputs with silence;
        //   * instruments / generators: zero-fill (no input to copy).
        // Bypass emits only releases for MIDI the processor left held.
        const bool bypassed = (bridge->bypass_param_id != 0)
            ? (bridge->store.get_value(bridge->bypass_param_id) >= 0.5f)
            : bridge->bypass_flag.load(std::memory_order_acquire);
        if (bypassed) {
            // Copy input → output latency-compensated through the shared dry-
            // delay line so the bypassed dry signal stays aligned with the
            // host's PDC on the wet path (channels beyond the boundary ceiling
            // fall back to an undelayed copy uniformly); zero any output channel
            // with no matching input.
            pulp::format::boundary::render_bypass_passthrough(
                bridge->bypass, bridge->output_ptrs,
                static_cast<int>(outChans), bridge->input_ptrs,
                bridge->input_channels,
                static_cast<std::uint32_t>(frameCount));
            // Trigger reset is a single-exit invariant: settle Reset/trigger
            // params even on the bypass short-circuit so a panic/reset raised
            // while bypassed clears this block. The parameter tree's
            // implementorValueProvider reads the store live, so the host
            // reflects the settled value on its next poll.
            bridge->store.reset_triggers_rt();
            // The processor cannot end what it left sounding while it is bypassed.
            if (bridge->panic_state) {
                bridge->panic_state->release_held(midi_out);
                forward_midi_out();
            }
            bridge->timing_block_skipped = true;
            bridge->refused_event_reset_pending =
                bridge->refused_event_reset_pending || event_admission.refused != 0;
            return noErr;
        }

        // Process
        pulp::format::ProcessContext ctx;
        ctx.sample_rate = bridge->sample_rate;
        ctx.num_samples = static_cast<int>(frameCount);
        // The host sets AUAudioUnit.renderingOffline for a faster-than-real-time
        // bounce; surface it so the processor can drive offline-only paths (e.g.
        // a GPU engine running synchronously) instead of dropping work to misses.
        const bool offline = bridge->rendering_offline.load(std::memory_order_acquire);
        ctx.process_mode = offline ? pulp::format::ProcessMode::Offline
                                   : pulp::format::ProcessMode::Realtime;
        ctx.render_speed_hint = offline ? pulp::format::RenderSpeedHint::FasterThanRealtime
                                        : pulp::format::RenderSpeedHint::Realtime;

        // Populate transport fields from the host blocks the AUv3 host
        // installed via the KVO-able properties on AUAudioUnit. The blocks may
        // legitimately be nil (hosts that don't expose transport state,
        // AUv2-bridged hosts, render tests). In that case the fields stay at
        // their documented defaults.
        if (musicalContextBlock) {
            double tempo_bpm = 0.0;
            double time_sig_numerator = 0.0;
            NSInteger time_sig_denominator = 0;
            double current_beat_position = 0.0;
            NSInteger sample_offset_to_next_beat = 0;
            // NaN, not zero: a host that returns YES without writing the
            // downbeat must not look like a bar starting at the origin.
            double current_measure_downbeat_position = std::numeric_limits<double>::quiet_NaN();
            const BOOL ok = musicalContextBlock(
                &tempo_bpm,
                &time_sig_numerator,
                &time_sig_denominator,
                &current_beat_position,
                &sample_offset_to_next_beat,
                &current_measure_downbeat_position);
            if (ok) {
                if (tempo_bpm > 0.0) {
                    ctx.tempo_bpm = tempo_bpm;
                    ctx.transport_validity.set(pulp::format::TransportField::Tempo);
                }
                if (time_sig_numerator > 0.0 && time_sig_denominator > 0) {
                    ctx.time_sig_numerator = static_cast<int>(time_sig_numerator);
                    ctx.time_sig_denominator = static_cast<int>(time_sig_denominator);
                    ctx.transport_validity.set(
                        pulp::format::TransportField::TimeSignature);
                }
                ctx.position_beats = current_beat_position;
                ctx.transport_validity.set(
                    pulp::format::TransportField::BeatPosition);
                pulp::format::detail::set_host_bar_start(ctx, current_measure_downbeat_position);
            }
        }
        bool timing_has_transport = false;
        bool timing_transport_moving = false;
        double timing_transport_position = 0.0;
        if (transportStateBlock) {
            AUHostTransportStateFlags transport_flags = 0;
            double current_sample_position = 0.0;
            double cycle_start_beat_position = 0.0;
            double cycle_end_beat_position = 0.0;
            const BOOL ok = transportStateBlock(
                &transport_flags,
                &current_sample_position,
                &cycle_start_beat_position,
                &cycle_end_beat_position);
            if (ok) {
                timing_has_transport = true;
                timing_transport_moving = (transport_flags & AUHostTransportStateMoving) != 0;
                timing_transport_position = current_sample_position;
                ctx.is_playing =
                    (transport_flags & AUHostTransportStateMoving) != 0;
                ctx.is_recording =
                    (transport_flags & AUHostTransportStateRecording) != 0;
                ctx.is_looping =
                    (transport_flags & AUHostTransportStateCycling) != 0;
                ctx.transport_validity.set(pulp::format::TransportField::Playing);
                ctx.transport_validity.set(pulp::format::TransportField::Recording);
                ctx.transport_validity.set(pulp::format::TransportField::Looping);
                if (const auto position =
                        pulp::format::detail::host_sample_position(current_sample_position)) {
                    ctx.position_samples = *position;
                    ctx.transport_validity.set(pulp::format::TransportField::SamplePosition);
                }
                if (ctx.is_looping) {
                    ctx.loop_start_beats = cycle_start_beat_position;
                    ctx.loop_end_beats = cycle_end_beat_position;
                    ctx.transport_validity.set(
                        pulp::format::TransportField::LoopRange);
                }
            }
        }
        if (timestamp && (timestamp->mFlags & kAudioTimeStampHostTimeValid) != 0) {
            static mach_timebase_info_data_t timebase = {0, 0};
            if (timebase.denom == 0) mach_timebase_info(&timebase);
            if (timebase.denom != 0) {
                ctx.host_time_ns = static_cast<int64_t>(
                    (timestamp->mHostTime * timebase.numer) / timebase.denom);
                ctx.transport_validity.set(pulp::format::TransportField::HostTime);
            }
        }
        // AUv3 has no host-supplied frame-rate; `ctx.frame_rate` stays
        // `FrameRate::unknown` per the documented sentinel.
        if (ctx.has_transport(pulp::format::TransportField::BeatPosition) &&
            ctx.has_transport(pulp::format::TransportField::TimeSignature)) {
            ctx.transport_validity.set(pulp::format::TransportField::Bar,
                                       pulp::format::detail::derive_bar_from_beats(ctx));
        }
        pulp::format::detail::compute_playhead_changes(
            ctx, bridge->playhead_prev,
            pulp::format::detail::TransportDiffMode::FieldValidity);

        // Neutral timing facts: mSampleTime is the render counter (it keeps
        // running across seeks), the transport callback's position is the
        // transport. AU reports no playback rate. A skipped block is a
        // discontinuity only when there is no counter to measure it.
        ctx.timing = pulp::format::au_process_timing(
            timestamp ? timestamp->mFlags : 0u, timestamp ? timestamp->mSampleTime : 0.0,
            timing_has_transport, timing_transport_moving, timing_transport_position, false, false);
        ctx.timing.discontinuity =
            bridge->timing_discontinuity_pending.load(std::memory_order_acquire) ||
            (bridge->timing_block_skipped && !ctx.timing.has_steady_sample);
        ctx.timing.refused_events = event_admission.refused;
        // A reset owed by an earlier block's refused event reaches the
        // Processor in this block; this block's own refusals are owed to the
        // next one. The flag survives a block the Processor does not observe.
        const bool refusal_reset = bridge->refused_event_reset_pending;
        bridge->refused_event_reset_pending = refusal_reset || event_admission.refused != 0;

        // One entry per declared bus, so ProcessBusBufferInfo::index equals the
        // descriptor index. Entries for a bus without channels stay empty and
        // inactive.
        std::array<pulp::format::ProcessBusBufferView<const float>,
                   pulp::format::au::AUBridge::kMaxBuses>
            input_buses{};
        input_buses[0] = {
            .info =
                {
                    .name = "Audio In",
                    .index = 0,
                    .direction = pulp::format::BusDirection::Input,
                    .role = pulp::format::BusRole::Main,
                    .declared_channels = bridge->input_channels,
                    .optional = bridge->input_channels == 0,
                    .active = input_view.num_channels() > 0,
                },
            .buffer = input_view,
        };
        input_buses[1] = {
            .info =
                {
                    .name = "Sidechain",
                    .index = 1,
                    .direction = pulp::format::BusDirection::Input,
                    .role = pulp::format::BusRole::Sidechain,
                    .declared_channels = bridge->sidechain_channels,
                    .optional = true,
                    .active = sidechain_view.num_channels() > 0,
                },
            .buffer = sidechain_view,
        };
        for (int i = 2; i < bridge->input_entry_count; ++i) {
            input_buses[static_cast<std::size_t>(i)] = {
                .info =
                    {
                        .name = "Aux In",
                        .index = static_cast<std::size_t>(i),
                        .direction = pulp::format::BusDirection::Input,
                        .role = pulp::format::BusRole::Aux,
                        .declared_channels = 0,
                        .optional = true,
                        .active = false,
                    },
                .buffer = pulp::audio::BufferView<const float>{},
            };
        }
        for (int e = 0; e < bridge->extra_input_count; ++e) {
            const auto& extra = bridge->extra_inputs[static_cast<std::size_t>(e)];
            const auto chans =
                static_cast<std::size_t>(std::min(extra.channels, pulp::format::au::kMaxChannels));
            input_buses[static_cast<std::size_t>(extra.declared_index)] = {
                .info =
                    {
                        .name = extra.name,
                        .index = static_cast<std::size_t>(extra.declared_index),
                        .direction = pulp::format::BusDirection::Input,
                        .role = pulp::format::BusRole::Aux,
                        .declared_channels = extra.channels,
                        .optional = true,
                        .active = chans > 0,
                    },
                .buffer = pulp::audio::BufferView<const float>(
                    bridge->extra_input_ptrs[static_cast<std::size_t>(e)].data(), chans,
                    frameCount),
            };
        }

        std::array<pulp::format::ProcessBusBufferView<float>, pulp::format::au::AUBridge::kMaxBuses>
            output_buses{};
        output_buses[0] = {
            .info =
                {
                    .name = "Audio Out",
                    .index = 0,
                    .direction = pulp::format::BusDirection::Output,
                    .role = pulp::format::BusRole::Main,
                    .declared_channels = bridge->output_channels,
                    .optional = false,
                    .active = output_view.num_channels() > 0,
                },
            .buffer = output_view,
        };
        for (int i = 1; i < bridge->output_entry_count; ++i) {
            output_buses[static_cast<std::size_t>(i)] = {
                .info =
                    {
                        .name = "Aux Out",
                        .index = static_cast<std::size_t>(i),
                        .direction = pulp::format::BusDirection::Output,
                        .role = pulp::format::BusRole::Aux,
                        .declared_channels = 0,
                        .optional = true,
                        .active = false,
                    },
                .buffer = pulp::audio::BufferView<float>{},
            };
        }
        for (int a = 0; a < bridge->aux_output_count; ++a) {
            const auto& aux = bridge->aux_outputs[static_cast<std::size_t>(a)];
            const auto chans =
                static_cast<std::size_t>(std::min(aux.channels, pulp::format::au::kMaxChannels));
            // The multi-output wrapper below zeroed this storage before the
            // block, so a bypassed or failed block leaves the bus silent.
            float* storage = bridge->aux_output_storage.data() +
                             static_cast<std::size_t>(a) *
                                 static_cast<std::size_t>(pulp::format::au::kMaxChannels) *
                                 bridge->max_frames;
            for (std::size_t ch = 0; ch < chans; ++ch)
                bridge->aux_output_ptrs[static_cast<std::size_t>(a)][ch] =
                    storage + ch * frameCount;
            output_buses[static_cast<std::size_t>(aux.declared_index)] = {
                .info =
                    {
                        .name = aux.name,
                        .index = static_cast<std::size_t>(aux.declared_index),
                        .direction = pulp::format::BusDirection::Output,
                        .role = pulp::format::BusRole::Aux,
                        .declared_channels = aux.channels,
                        .optional = true,
                        .active = chans > 0,
                    },
                .buffer = pulp::audio::BufferView<float>(
                    bridge->aux_output_ptrs[static_cast<std::size_t>(a)].data(), chans, frameCount),
            };
        }
        pulp::format::ProcessBuffers process_buffers{
            pulp::format::ProcessBusBufferSet<const float>{
                std::span(input_buses.data(), static_cast<std::size_t>(bridge->input_entry_count))},
            pulp::format::ProcessBusBufferSet<float>{std::span(
                output_buses.data(), static_cast<std::size_t>(bridge->output_entry_count))},
        };

        // Prove no setFullState: restore is installing underneath this block.
        // Hosts set full state on the main thread while the unit is rendering,
        // and Processor::deserialize_plugin_state() is documented as running
        // with the audio thread stopped. Taken before the sidecar phase because
        // that already reaches into the Processor. On contention pass the input
        // through, matching the other adapters; an instrument has no input, so
        // there this is silence.
        auto renderLock = bridge->state_restore_gate.lock_for_render();
        if (!renderLock) {
            pulp::format::passthrough_block(output_view, input_view);
            bridge->processor->set_sidechain(nullptr);
            bridge->store.reset_triggers_rt();
            bridge->timing_block_skipped = true;
            return noErr;
        }
        bridge->state_keeper.rendering();

        // MPE sidecar: run inbound MIDI through the voice tracker and attach the
        // resulting per-note expression buffer to the processor for the duration
        // of this process() call. Events are taken in host delivery order (like
        // CLAP; the AU render path does not sort midi_in). No-op (detaches the
        // buffer) when the plug-in did not opt into MPE. Allocation-free: the
        // buffer was reserved + capacity-limited in allocateRenderResources.
        if (refusal_reset) {
            bridge->mpe.reset();
            ctx.reset_requested = true;
        }
        if (!bridge->mpe.run(*bridge->processor, midi_in)) {
            midi_in.clear();
            midi_in.clear_sysex();
            // Drop the native stream with the MIDI 1.0 one. Leaving it would
            // hand the Processor notes through ump_input() that were
            // deliberately suppressed on the buffer beside it.
            bridge->ump_buffer.clear();
            ctx.reset_requested = true;
        }

        // Publish the native MIDI 2.0 stream for the duration of process().
        // Detached (null) when the Processor did not opt in, so ump_input()
        // reads exactly as it does without this adapter path. Set every block
        // rather than once at allocation: the pointer must not outlive a
        // teardown that clears the buffer.
        bridge->processor->set_ump_input(bridge->ump_enabled ? &bridge->ump_buffer : nullptr);

        bridge->processor->set_param_events(&bridge->param_events);
        {
            // Adapter-owned DSP region: MIDI buffers are pre-reserved +
            // capacity-limited, param events are bounded, and the Processor
            // honours the no-alloc contract — so this must not allocate. The
            // tripwire (test builds / sanitizers) traps any stray allocation.
            // Matches VST3/CLAP/AU v2. The MIDI-output emit below stays OUTSIDE
            // the scope because it calls the host's MIDIOutputEventBlock (a
            // framework block outside our control).
            pulp::runtime::ScopedNoAlloc no_alloc_guard;
            if (bridge->panic_state)
                pulp::format::service_panic(*bridge->processor, *bridge->panic_state, midi_out);
            bridge->processor->process(process_buffers, midi_in, midi_out, ctx);
            if (bridge->panic_state)
                bridge->panic_state->observe_midi_out(midi_out);
        }
        // The Processor observed this block's timing facts.
        bridge->timing_discontinuity_pending.store(false, std::memory_order_release);
        bridge->timing_block_skipped = false;
        bridge->refused_event_reset_pending = event_admission.refused != 0;

        // Return trigger / momentary params (panic, reset, tap) to their
        // default now that the Processor has observed this block, so the
        // host's parameter tree reads the control settled back on its own.
        bridge->store.reset_triggers_rt();

        // Drain RT-safe pending flags the processor may have set during
        // process() and publish them via KVO. AUAudioUnit exposes `latency`
        // and `tailTime` as KVO-able read-only properties; an AU v3 host
        // observes them and re-queries. dispatch_async (vs the synchronous KVO
        // call) keeps the audio thread out of Foundation's KVO machinery.
        const bool publish_latency =
            bridge->processor->consume_latency_changed_flag();
        const bool publish_tail =
            bridge->processor->consume_tail_changed_flag();
        if (publish_latency || publish_tail) {
            // File is built without ARC (see AudioUnitSDK lane). We
            // cannot take a __weak ref; instead retain self for the
            // duration of the dispatch and release inside the block.
            // The block runs on the main queue so KVO observers see
            // willChange/didChange there, not on the audio thread.
            PulpAudioUnit *retainedSelf = self;
            [retainedSelf retain];
            dispatch_async(dispatch_get_main_queue(), ^{
                if (publish_latency) {
                    [retainedSelf willChangeValueForKey:@"latency"];
                    [retainedSelf didChangeValueForKey:@"latency"];
                }
                if (publish_tail) {
                    [retainedSelf willChangeValueForKey:@"tailTime"];
                    [retainedSelf didChangeValueForKey:@"tailTime"];
                }
                [retainedSelf release];
            });
        }

        forward_midi_out();

        return noErr;
    };

    // One output bus: the block above is the whole render.
    if (bridge->aux_output_count == 0) {
#if __has_feature(objc_arc)
        return [renderBlock copy];
#else
        return [[renderBlock copy] autorelease];
#endif
    }

    // Several output buses. The host asks for each in a separate call, and one
    // Processor::process() call produces them all, so the first request for a
    // time stamp renders every bus into adapter storage and the later requests
    // for that time stamp are copied out of it.
#if __has_feature(objc_arc)
    AUInternalRenderBlock singleBusBlock = [renderBlock copy];
#else
    AUInternalRenderBlock singleBusBlock = [[renderBlock copy] autorelease];
#endif
    AUInternalRenderBlock multiBusBlock = ^AUAudioUnitStatus(
        AudioUnitRenderActionFlags* actionFlags, const AudioTimeStamp* timestamp,
        AUAudioFrameCount frameCount, NSInteger outputBusNumber, AudioBufferList* outputData,
        const AURenderEvent* realtimeEventListHead,
        AURenderPullInputBlock __unsafe_unretained pullInputBlock) {
      if (!outputData)
          return noErr;
      const auto silence = [&] {
          pulp::format::detail::zero_audio_buffer_list(outputData);
          if (actionFlags)
              *actionFlags |= kAudioUnitRenderAction_OutputIsSilence;
          return noErr;
      };
      if (outputBusNumber < 0 || outputBusNumber > bridge->aux_output_count)
          return silence();

      const bool timed = timestamp && (timestamp->mFlags & kAudioTimeStampSampleTimeValid) != 0;
      const std::uint64_t generation = bridge->reset_generation.load(std::memory_order_acquire);
      const bool rendered = timed && bridge->multi_cache_valid &&
                            bridge->multi_cache_generation == generation &&
                            bridge->multi_cache_sample_time == timestamp->mSampleTime &&
                            bridge->multi_cache_frames == frameCount;

      const UInt32 mainChans =
          bridge->output_channels > 0 && bridge->output_channels <= pulp::format::au::kMaxChannels
              ? static_cast<UInt32>(bridge->output_channels)
              : 0;
      if (!rendered) {
          bridge->multi_cache_valid = false;
          if (frameCount > bridge->max_frames) {
              bridge->timing_block_skipped = true;
              return kAudioUnitErr_TooManyFramesToProcess;
          }
          if (mainChans == 0) {
              bridge->timing_block_skipped = true;
              return silence();
          }

          // Aux buses start silent so a bypassed or failed block leaves them so.
          std::fill(bridge->aux_output_storage.begin(), bridge->aux_output_storage.end(), 0.0f);

          auto& mainAbl = bridge->multi_main_abl;
          mainAbl.mNumberBuffers = mainChans;
          for (UInt32 i = 0; i < mainChans; ++i) {
              mainAbl.mBuffers[i].mNumberChannels = 1;
              mainAbl.mBuffers[i].mDataByteSize = frameCount * sizeof(float);
              mainAbl.mBuffers[i].mData =
                  bridge->output_storage.data() + static_cast<std::size_t>(i) * frameCount;
          }
          const auto status = singleBusBlock(actionFlags, timestamp, frameCount, 0,
                                             reinterpret_cast<AudioBufferList*>(&mainAbl),
                                             realtimeEventListHead, pullInputBlock);
          if (status != noErr)
              return status;
          bridge->multi_cache_valid = timed;
          if (timed) {
              bridge->multi_cache_sample_time = timestamp->mSampleTime;
              bridge->multi_cache_frames = frameCount;
              bridge->multi_cache_generation = generation;
          }
      }

      // Copy the requested bus to the host. A host that supplied no storage
      // reads the adapter's buffer directly.
      const float* source[pulp::format::au::kMaxChannels] = {};
      UInt32 chans = 0;
      if (outputBusNumber == 0) {
          chans = mainChans;
          for (UInt32 i = 0; i < chans; ++i)
              source[i] = bridge->output_storage.data() + static_cast<std::size_t>(i) * frameCount;
      } else {
          const auto a = static_cast<std::size_t>(outputBusNumber - 1);
          chans = static_cast<UInt32>(
              std::min(bridge->aux_outputs[a].channels, pulp::format::au::kMaxChannels));
          const float* base =
              bridge->aux_output_storage.data() +
              a * static_cast<std::size_t>(pulp::format::au::kMaxChannels) * bridge->max_frames;
          for (UInt32 i = 0; i < chans; ++i)
              source[i] = base + static_cast<std::size_t>(i) * frameCount;
      }
      if (chans == 0 || !pulp::format::detail::audio_buffer_list_shape_matches(outputData, chans))
          return silence();
      for (UInt32 i = 0; i < chans; ++i) {
          auto& buffer = outputData->mBuffers[i];
          if (!buffer.mData || buffer.mDataByteSize < frameCount * sizeof(float)) {
              buffer.mDataByteSize = frameCount * sizeof(float);
              buffer.mData = const_cast<float*>(source[i]);
          } else if (buffer.mData != source[i]) {
              std::memcpy(buffer.mData, source[i], frameCount * sizeof(float));
          }
      }
      return noErr;
    };
#if __has_feature(objc_arc)
    return [multiBusBlock copy];
#else
    return [[multiBusBlock copy] autorelease];
#endif
}

// ── State persistence ──────────────────────────────────────────────────────

- (NSDictionary<NSString *, id> *)fullState {
    if (!_bridge.processor) return [super fullState];
    auto data = _bridge.state_keeper.save(_bridge.store, *_bridge.processor);
    // AU v3 has no error to return here. No state at all is the only answer a
    // host cannot take for a complete one.
    if (data.empty())
        return nil;
    NSData *nsData = [NSData dataWithBytes:data.data() length:data.size()];
    NSMutableDictionary *state = [[super fullState] mutableCopy] ?: [NSMutableDictionary new];
    state[@"pulpState"] = nsData;
    return state;
}

// Apple documents no "state changed" notice. These are the observable keys for
// the saved state, with currentPreset for hosts that only follow that.
- (void)pulpReportStateDirty {
    // As in AU v2, a preset notice must not interrupt an automation gesture.
    if (!_stateDirty.take(_bridge.store.open_gesture_count() != 0))
        return;
    _bridge.state_keeper.change_reported(true);
    [self willChangeValueForKey:@"fullState"];
    [self willChangeValueForKey:@"fullStateForDocument"];
    [self willChangeValueForKey:@"currentPreset"];
    [self didChangeValueForKey:@"currentPreset"];
    [self didChangeValueForKey:@"fullStateForDocument"];
    [self didChangeValueForKey:@"fullState"];
}

- (void)pulpPublishStateDirty {
    _stateDirty.poll();
}

- (void)setFullState:(NSDictionary<NSString *, id> *)fullState {
    // A host can pass any object here, and any value under our key.
    if (fullState != nil && ![fullState isKindOfClass:[NSDictionary class]]) {
        pulp::runtime::log_warn("AU: full state is not a dictionary");
        return;
    }
    // Asked first: the base class may already write parameters.
    std::optional<pulp::format::plugin_state_io::StateKeeper::Loading> loading;
    if (_bridge.processor)
        loading.emplace(_bridge.state_keeper, _bridge.store, *_bridge.processor);
    const auto before = _bridge.store.serialize();
    [super setFullState:fullState];
    id saved = fullState[@"pulpState"];
    if (saved && _bridge.processor) {
        // Anything but data is a state we cannot read, and refused as one.
        NSData* nsData = [saved isKindOfClass:[NSData class]] ? saved : nil;
        auto* bytes = static_cast<const uint8_t*>(nsData.bytes);
        // Hosts set full state on the main thread while the unit is rendering,
        // and Processor::deserialize_plugin_state() is documented as running
        // with the audio thread stopped. Acquiring the gate proves no render
        // block is inside process().
        auto restore_lock = _bridge.state_restore_gate.lock_for_restore();
        // The base class writes the parameter values it saved. Take them back, so
        // that refusing the state leaves work in progress as it was. A new
        // instance keeps them: they may be all that can be read of its state.
        if (!loading->was_untouched() && _bridge.store.serialize() != before)
            _bridge.store.deserialize(before);
        if (!_bridge.state_keeper.load({bytes, nsData.length}, _bridge.store, *_bridge.processor,
                                       *loading)) {
            pulp::runtime::log_warn("AU: failed to restore plugin state");
        }
    }
}

- (pulp::format::Processor *)pulpProcessor {
    return _bridge.processor.get();
}

- (pulp::state::StateStore *)pulpStore {
    return &_bridge.store;
}

- (pulp::format::plugin_state_io::StateKeeper*)pulpStateKeeper {
    return &_bridge.state_keeper;
}

- (pulp::runtime::AliveToken::Handle)pulpOwnerAlive {
    return _ownerAlive.capture();
}

- (pulp::format::ContractSessionRegistry*)pulpContractSessions {
    return &_contractSessions;
}

- (uint32_t)pulpBypassParameterId {
    return static_cast<uint32_t>(_bridge.bypass_param_id);
}

- (pulp::format::au::FactoryPresetTable*)pulpFactoryPresetTable {
    return &_bridge.factory_presets;
}

- (NSUInteger)pulpLastParameterEventCount {
    return static_cast<NSUInteger>(_bridge.param_events.size());
}

- (NSUInteger)pulpLastParameterEventCapacity {
    return static_cast<NSUInteger>(_bridge.param_events.capacity());
}

- (BOOL)pulpLastParameterEventsOverflowed {
    return _bridge.param_events.overflowed() ? YES : NO;
}

- (uint32_t)pulpLastParameterEventDropCount {
    return _bridge.param_events.dropped_event_count();
}

- (uint32_t)pulpLastParameterEventParamIDAtIndex:(NSUInteger)index {
    const auto& events = _bridge.param_events.events();
    if (index >= events.size()) return 0;
    return events[index].param_id;
}

- (int32_t)pulpLastParameterEventSampleOffsetAtIndex:(NSUInteger)index {
    const auto& events = _bridge.param_events.events();
    if (index >= events.size()) return 0;
    return events[index].sample_offset;
}

- (int32_t)pulpLastParameterEventRampDurationAtIndex:(NSUInteger)index {
    const auto& events = _bridge.param_events.events();
    if (index >= events.size()) return 0;
    return events[index].ramp_duration_sample_frames;
}

- (float)pulpLastParameterEventValueAtIndex:(NSUInteger)index {
    const auto& events = _bridge.param_events.events();
    if (index >= events.size()) return 0.0f;
    return events[index].value;
}

// ARA-aware AU hosts (Logic Pro 11+, etc.) read this property via KVO during
// scan. Returns an opaque ARA::ARAFactory* when the plug-in participates in
// ARA; nullptr otherwise.
- (void *)audioUnitARAFactory {
    return const_cast<void *>(
        pulp::format::ara_companion_factory_for(nullptr));
}

// ── AU v3 view configuration negotiation: intentionally NOT implemented ─────
//
// We deliberately do NOT override `supportedViewConfigurations:` /
// `selectViewConfiguration:` for Pulp's fixed-design GPU editors.
//
// Why: Logic Pro drives AU v3 editor sizing through the view-configuration
// path and offers ONLY oversized ~4:3 configs (measured: 1024x768 / 1366x1024).
// When an AU opts in by returning any supported config, Logic LOCKS the editor
// window to that config's aspect ratio at every size (confirmed: a 900x520 /
// ~16:9.4 design forced into Logic's 4:3 window letterboxes with top/bottom
// bars that cannot be resized away). Apple's CoreAudioKit header states an
// empty index set means "use the largest available view configuration", so
// returning empty makes Logic pick its *largest* 4:3 config — strictly worse,
// not better.
//
// By NOT implementing these selectors at all, Logic falls back to the plain
// view at the controller's `preferredContentSize` and lets the window
// free-resize to the design's own aspect — matching the tight, proportional
// fit Pulp already gets in REAPER, CLAP, VST3, and standalone. (REAPER/CLAP/
// VST3 never used these selectors, so this is a no-op for them.)
//
// If a future non-fixed (truly fluid / multi-config) editor needs host view
// configurations, reintroduce these selectors gated on that editor kind — but
// keep them OFF for design-viewport / `set_fixed_aspect_ratio` editors.

@end
