#pragma once

#include <pulp/runtime/alive_token.hpp>

// Pieces of the AU v2 adapter surface that no single adapter owns.
//
// Pulp has three AU v2 adapters — the effect (`AUMIDIEffectBase`), the
// instrument (`MusicDeviceBase`), and the MIDI processor (`MusicDeviceBase`
// with no audio buses) — and the AudioUnitSDK forces each to derive a
// different base. Everything here is expressed against `AUBase`, `StateStore`,
// `Processor`, or plain bytes rather than a specific adapter base, so all
// three route through one implementation instead of three copies that drift.
//
// Apple-only: the whole header is gated on __APPLE__ so it stays an empty
// no-op on the Linux header-hygiene check.
#if defined(__APPLE__)

#include <AudioUnitSDK/AUBase.h>

#include <cmath>
#include <cstddef>
#include <AudioToolbox/AudioUnitProperties.h>
#include <AudioToolbox/AudioUnitUtilities.h>

#include <AudioUnit/AudioUnit.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/MIDIServices.h>
#include <mach/mach_time.h>
#include <pulp/format/au_factory_presets.hpp>
#include <pulp/format/detail/host_sample_position.hpp>
#include <pulp/format/host_type.hpp>

#include <pulp/format/detail/midi_out_offset.hpp>
#include <pulp/format/detail/playhead_diff.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/format/process_timing.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/state_restore_gate.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/midi/message.hpp>
#include <pulp/state/listener_token.hpp>
#include <pulp/state/store.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <vector>

namespace pulp::format {
class AudioWorkgroupClient;
class ContractEditorSession;
class ContractSessionRegistry;
} // namespace pulp::format

namespace pulp::format::au {

/// Upper bound on `AUChannelInfo` pairs an adapter advertises through
/// `SupportedNumChannels`. Descriptor widths are validated into {1, 2}, so a
/// table is a handful of pairs; the constant is a small fixed size so callers
/// back it with instance storage and never allocate.
inline constexpr std::size_t kMaxChannelInfoPairs = 16;

/// Custom AU property ID the Cocoa view factory queries to obtain the
/// host-side Processor + StateStore pointers. Fixes the former
/// "dual-Processor" bug where the Cocoa view created a second Processor
/// instance that silently desynchronized from the host's audio-thread
/// Processor. Property is Global scope, read-only.
static constexpr AudioUnitPropertyID kPulpEditorContextProperty = 0x50754564; // 'PuEd'

struct PulpEditorContext {
    pulp::format::Processor* processor = nullptr;
    pulp::state::StateStore* store = nullptr;
    pulp::runtime::AliveToken::Handle owner_alive;
    /// Contract editors register here (contract_editor_session.hpp) so the AU
    /// instance invalidates them before its processor goes.
    pulp::format::ContractSessionRegistry* contract_sessions = nullptr;
    /// Told by the view factory when an editor really opened.
    pulp::format::plugin_state_io::StateKeeper* state_keeper = nullptr;
};

/// Cross-TU Cocoa-view hook. The AU adapter classes are compiled into the
/// shared `pulp-format` library WITHOUT `PULP_AU_GUI`, while the Cocoa view
/// factory + its `AudioUnitCocoaViewInfo` filler live in
/// `au_v2_cocoa_view.mm`, added per-plugin to the `*_AU` target WITH
/// `PULP_AU_GUI`. A compile-time `#ifdef` in the adapters would therefore
/// always be off. Instead, the GUI module registers its filler here at
/// static-init, and the adapters read it (ungated) from
/// `GetProperty(kAudioUnitProperty_CocoaUI)`.
///
/// Null when no GUI module is linked (CLAP / Standalone / headless tests) —
/// the adapters then report no Cocoa view and the host uses its generic view.
/// Without this hook the host is NEVER told the plugin has a custom editor.
using CocoaViewInfoFiller = bool (*)(void*);
extern CocoaViewInfoFiller g_cocoa_view_info_filler;

/// Fills an `AudioUnitCocoaViewInfo` with the Pulp Cocoa view factory's bundle
/// URL + class name. Defined in `au_v2_cocoa_view.mm` (PULP_AU_GUI); installed
/// into `g_cocoa_view_info_filler` at static-init. Returns false if the factory
/// class isn't available. `outData` must point to an `AudioUnitCocoaViewInfo`.
bool fill_cocoa_view_info(void* outData);

/// The session behind an AU v2 contract view (the NSView the contract view
/// factory returned), or null for any other view or once it is invalidated, so
/// an in-process host (automation, tests) can reach the editor and its
/// EditorAutomation. Defined in `au_v2_contract_view.mm`. Main thread.
ContractEditorSession* contract_view_session(void* ns_view);

/// Decode a short MIDI status byte and two data bytes into a
/// ``midi::MidiEvent``. Exposed at namespace scope so the AU-MIDI routing
/// can be unit tested without constructing a real ``AudioComponentInstance``.
///
/// Channel voice messages arrive at ``AUMIDIBase::HandleMIDIEvent`` already
/// split into ``inStatus`` (top nibble, e.g. ``0x80``, ``0xB0``) and
/// ``inChannel`` (bottom nibble, 0–15). This helper re-combines them into
/// a single status byte so the resulting ``choc::midi::ShortMessage`` has a
/// consistent on-the-wire layout regardless of whether the caller already
/// split the channel out.
///
/// @param inStatus  Status byte (top nibble, bottom nibble optional).
/// @param inChannel MIDI channel (0–15). Ignored for system messages.
/// @param inData1   Data byte 1 (note number, CC number, etc.).
/// @param inData2   Data byte 2 (velocity, CC value, etc.).
/// @returns MidiEvent with ``sample_offset == 0`` — callers should set
///          the sample offset themselves before enqueuing.
midi::MidiEvent decode_midi_event(uint8_t inStatus,
                                  uint8_t inChannel,
                                  uint8_t inData1,
                                  uint8_t inData2) noexcept;

/// Build the AU v2 render-path ProcessContext fields that are independent of
/// host callbacks. `offline` is the host's `kAudioUnitProperty_OfflineRender`
/// value (see `OfflineRenderProperty`): a host doing a faster-than-realtime
/// bounce sets it before rendering, and the block is then reported as
/// `ProcessMode::Offline` + `RenderSpeedHint::FasterThanRealtime`, the same
/// mapping the AU v3, VST3, and CLAP adapters use.
inline ProcessContext make_render_process_context(double sample_rate,
                                                  int num_samples,
                                                  bool offline = false) noexcept {
    ProcessContext ctx;
    ctx.sample_rate = sample_rate;
    ctx.num_samples = num_samples;
    ctx.process_mode = offline ? ProcessMode::Offline : ProcessMode::Realtime;
    ctx.render_speed_hint = offline ? RenderSpeedHint::FasterThanRealtime
                                    : RenderSpeedHint::Realtime;
    return ctx;
}

/// Host offline-render intent for an AU v2 instance.
///
/// `kAudioUnitProperty_OfflineRender` is a global-scope, read/write `UInt32`
/// that a host (Logic's offline bounce, REAPER's render) sets non-zero before a
/// faster-than-realtime render and back to zero afterwards. `AUBase` does not
/// implement it, so without this an AU v2 plug-in rejects the write and every
/// block reports realtime. The value is written on the host's property thread
/// and read on the render thread, so it is held in an atomic.
///
/// The flag is scoped to one render session. Not every host writes it back
/// after a bounce, and a processor that waits for worker results on offline
/// blocks would then wait on every later realtime block. So each adapter calls
/// `begin_session()` from `Initialize()`: a host write made since the previous
/// `Initialize()` survives it (a host may set the flag and then re-initialize
/// for the bounce, or set it before the first `Initialize()`), and an older
/// write belongs to a previous session and is cleared. `Reset()` does not
/// clear it, because hosts reset at transport start, which can follow the
/// write that set up the bounce.
class OfflineRenderProperty {
public:
    OSStatus property_info(AudioUnitScope scope, UInt32& out_size,
                           bool& out_writable) const noexcept {
        if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        out_size = sizeof(UInt32);
        out_writable = true;
        return noErr;
    }

    OSStatus get(AudioUnitScope scope, void* out_data) const noexcept {
        if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (!out_data) return kAudioUnitErr_InvalidPropertyValue;
        *static_cast<UInt32*>(out_data) = offline() ? 1u : 0u;
        return noErr;
    }

    OSStatus set(AudioUnitScope scope, const void* in_data,
                 UInt32 in_size) noexcept {
        if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (!in_data || in_size < sizeof(UInt32))
            return kAudioUnitErr_InvalidPropertyValue;
        offline_.store(*static_cast<const UInt32*>(in_data) != 0,
                       std::memory_order_release);
        written_since_session_start_.store(true, std::memory_order_release);
        return noErr;
    }

    /// Start a render session (call from `Initialize()`). Keeps a value the
    /// host wrote since the previous session started; otherwise returns the
    /// flag to realtime, so a bounce the host never cleared cannot leak into
    /// the next session.
    void begin_session() noexcept {
        if (!written_since_session_start_.exchange(false,
                                                    std::memory_order_acq_rel))
            offline_.store(false, std::memory_order_release);
    }

    /// Render-thread read of the latest host value.
    bool offline() const noexcept {
        return offline_.load(std::memory_order_acquire);
    }

private:
    std::atomic<bool> offline_{false};
    std::atomic<bool> written_since_session_start_{false};
};

/// Populate AU v2 render-context transport metadata from host callbacks and
/// derive per-block playhead change flags. The AU v2 SDK only exposes these
/// callbacks through AUBase during render, but keeping the mapping here lets
/// every adapter share one contract and lets tests install HostCallbackInfo
/// without constructing a full AudioComponentInstance.
///
/// `slice_offset` is the first frame of this Processor call within the host
/// render. The host callbacks describe the render's first frame, so a playing
/// transport is moved forward by the offset (samples, and beats when the tempo
/// is known) before the playhead diff runs; a stopped transport stays where the
/// host left it. An effect that splits a render into scheduled-parameter
/// slices therefore reports each slice as following the one before it.
///
/// `bar_start` is the caller's and lives as long as `previous`. It drops a
/// downbeat that contradicts itself while the song plays (REAPER's, after a
/// bar not counted in quarter notes), so `bar_start_beats` can be wrong for up
/// to about a bar and is then unavailable until the next start.
inline void apply_host_callbacks_to_process_context(ProcessContext& ctx, const ausdk::AUBase& unit,
                                                    detail::PlayheadSnapshot& previous,
                                                    detail::HostBarStartCheck& bar_start,
                                                    UInt32 slice_offset = 0) noexcept {
    Float64 beat = 0.0;
    Float64 tempo = 0.0;
    if (unit.CallHostBeatAndTempo(&beat, &tempo) == noErr) {
        // A non-finite beat or tempo from the host is not a position or a
        // rate: it is left unknown rather than carried into slice advance and
        // bar derivation.
        if (std::isfinite(beat)) {
            ctx.position_beats = beat;
            ctx.transport_validity.set(TransportField::BeatPosition);
        }
        if (std::isfinite(tempo) && tempo > 0.0) {
            ctx.tempo_bpm = tempo;
            ctx.transport_validity.set(TransportField::Tempo);
        }
    }

    UInt32 delta_samples = 0;
    Float32 ts_num = 0.0f;
    UInt32 ts_denom = 0;
    // NaN, not zero: a host that reports success without writing the downbeat
    // must not look like a bar starting at the origin.
    Float64 current_measure_downbeat = std::numeric_limits<Float64>::quiet_NaN();
    if (unit.CallHostMusicalTimeLocation(&delta_samples, &ts_num, &ts_denom,
                                         &current_measure_downbeat) == noErr) {
        if (ts_num > 0.0f && ts_denom > 0) {
            ctx.time_sig_numerator = static_cast<int>(ts_num);
            ctx.time_sig_denominator = static_cast<int>(ts_denom);
            ctx.transport_validity.set(TransportField::TimeSignature);
        }
    }

    Boolean is_playing = false;
    Boolean transport_state_changed = false;
    Float64 current_sample_in_timeline = 0.0;
    Boolean is_cycling = false;
    Float64 cycle_start = 0.0;
    Float64 cycle_end = 0.0;
    if (unit.CallHostTransportState(&is_playing, &transport_state_changed,
                                    &current_sample_in_timeline, &is_cycling,
                                    &cycle_start, &cycle_end) == noErr) {
        ctx.is_playing = (is_playing != 0);
        ctx.is_looping = (is_cycling != 0);
        ctx.transport_validity.set(TransportField::Playing);
        ctx.transport_validity.set(TransportField::Looping);
        if (const auto position = detail::host_sample_position(current_sample_in_timeline)) {
            ctx.position_samples = *position;
            ctx.transport_validity.set(TransportField::SamplePosition);
        }
        if (ctx.is_looping) {
            ctx.loop_start_beats = cycle_start;
            ctx.loop_end_beats = cycle_end;
            ctx.transport_validity.set(TransportField::LoopRange);
        }
    }

    // Still the render's first frame, which is what the downbeat describes.
    if (ctx.has_transport(TransportField::BeatPosition) &&
        ctx.has_transport(TransportField::TimeSignature) &&
        ctx.has_transport(TransportField::Playing)) {
        if (const auto line =
                bar_start.check({ctx.position_beats, current_measure_downbeat,
                                 ctx.time_sig_numerator, ctx.time_sig_denominator, ctx.is_playing}))
            detail::set_host_bar_start(ctx, *line);
        if (ctx.has_transport(TransportField::Tempo) && ctx.sample_rate > 0.0)
            bar_start.advances((static_cast<double>(slice_offset) + ctx.num_samples) *
                               ctx.tempo_bpm / (60.0 * ctx.sample_rate));
    } else {
        detail::set_host_bar_start(ctx, current_measure_downbeat);
    }

    if (slice_offset > 0 && ctx.has_transport(TransportField::Playing) && ctx.is_playing) {
        const auto step = static_cast<std::int64_t>(slice_offset);
        if (ctx.has_transport(TransportField::SamplePosition)) {
            if (ctx.position_samples <= std::numeric_limits<std::int64_t>::max() - step)
                ctx.position_samples += step;
            else
                ctx.transport_validity.set(TransportField::SamplePosition, false);
        }
        bool beat_advanced = false;
        if (ctx.has_transport(TransportField::BeatPosition) &&
            ctx.has_transport(TransportField::Tempo) && ctx.sample_rate > 0.0) {
            // A finite beat and tempo can still overflow the advance to
            // infinity; the beat is then unknown rather than a non-finite
            // value handed to playhead consumers.
            const double advanced = ctx.position_beats + static_cast<double>(slice_offset) *
                                                             ctx.tempo_bpm /
                                                             (60.0 * ctx.sample_rate);
            if (std::isfinite(advanced)) {
                ctx.position_beats = advanced;
                beat_advanced = true;
            } else {
                ctx.transport_validity.set(TransportField::BeatPosition, false);
            }
        }
        // The host's downbeat describes the render's first frame. Keep it only
        // when the slice is provably still inside that bar and has not wrapped
        // the cycle.
        if (ctx.has_transport(TransportField::BarStart)) {
            const bool same_bar =
                beat_advanced && ctx.has_transport(TransportField::TimeSignature) &&
                ctx.position_beats - ctx.bar_start_beats <
                    4.0 * ctx.time_sig_numerator / ctx.time_sig_denominator - 1.0e-9 &&
                !(ctx.is_looping && ctx.position_beats >= ctx.loop_end_beats);
            if (!same_bar) {
                ctx.bar_start_beats = 0.0;
                ctx.transport_validity.set(TransportField::BarStart, false);
            }
        }
    }

    static mach_timebase_info_data_t timebase = {0, 0};
    if (timebase.denom == 0) mach_timebase_info(&timebase);
    if (timebase.denom != 0) {
        const uint64_t now = mach_absolute_time();
        ctx.host_time_ns = static_cast<int64_t>(
            (now * timebase.numer) / timebase.denom);
        ctx.transport_validity.set(TransportField::HostTime);
    }

    if (ctx.has_transport(TransportField::BeatPosition) &&
        ctx.has_transport(TransportField::TimeSignature)) {
        ctx.transport_validity.set(TransportField::Bar, detail::derive_bar_from_beats(ctx));
    }
    detail::compute_playhead_changes(
        ctx, previous, detail::TransportDiffMode::FieldValidity);
}

/// Neutral timing facts (`ProcessContext::timing`) for one AU v2 Processor
/// call, shared by the effect, instrument and MIDI-processor adapters.
///
/// The steady counter is the render `AudioTimeStamp::mSampleTime` plus the
/// call's offset into the render, so the scheduled-parameter slices of one
/// effect render occupy consecutive samples. The transport is the
/// `CallHostTransportState` position that
/// `apply_host_callbacks_to_process_context()` already placed on the context
/// (advanced by the same offset while playing). AU reports no playback rate.
///
/// Discontinuity: `Initialize()` and `Reset()` call `mark_discontinuity()`
/// from the host's control thread, which bumps a generation; the render thread
/// reports a discontinuity until a Processor call observes the current
/// generation. A render or slice that exits without calling the Processor
/// calls `mark_skipped()`; the next observed call is then discontinuous only
/// when it has no steady counter to measure the skip. Atomics and plain
/// render-thread fields only, so every member is safe on the audio thread.
class BlockTimingPublisher {
  public:
    /// Control thread: the next observed call does not follow the last one.
    void mark_discontinuity() noexcept {
        generation_.fetch_add(1, std::memory_order_acq_rel);
    }

    /// Render thread: a render or slice exited without calling the Processor.
    void mark_skipped() noexcept {
        skipped_ = true;
    }

    /// Render thread: write `ctx.timing` for a call that starts `slice_offset`
    /// frames into the render whose time stamp is `render_time` (nullptr when
    /// the call has no render time stamp). Call after
    /// `apply_host_callbacks_to_process_context()`.
    void publish(ProcessContext& ctx, const AudioTimeStamp* render_time,
                 UInt32 slice_offset) noexcept {
        const std::uint32_t flags = render_time ? render_time->mFlags : 0u;
        const double sample_time =
            render_time ? render_time->mSampleTime + static_cast<double>(slice_offset) : 0.0;
        ctx.timing = au_process_timing(flags, sample_time, false, false, 0.0, false, false);
        if (ctx.has_transport(TransportField::SamplePosition)) {
            ctx.timing.has_transport_sample = true;
            ctx.timing.transport_sample = ctx.position_samples;
            ctx.timing.transport_moving =
                ctx.has_transport(TransportField::Playing) && ctx.is_playing;
        }
        pending_generation_ = generation_.load(std::memory_order_acquire);
        ctx.timing.discontinuity = pending_generation_ != observed_generation_ ||
                                   (skipped_ && !ctx.timing.has_steady_sample);
    }

    /// Render thread: the Processor observed the facts the last `publish()`
    /// wrote.
    void mark_observed() noexcept {
        observed_generation_ = pending_generation_;
        skipped_ = false;
        ++observed_calls_;
    }

    /// Render thread: Processor calls observed so far, so a render can tell
    /// whether any of its slices reached the Processor.
    std::uint64_t observed_calls() const noexcept {
        return observed_calls_;
    }

  private:
    // Starts one ahead of `observed_generation_`: the first call after
    // construction is discontinuous.
    std::atomic<std::uint64_t> generation_{1};
    std::uint64_t pending_generation_ = 0;
    std::uint64_t observed_generation_ = 0;
    std::uint64_t observed_calls_ = 0;
    bool skipped_ = false;
};

/// Marks the enclosing render or slice skipped on scope exit unless
/// `observed()` ran, so every early return is covered without a mark at each
/// exit. `armed = false` (an internal warm-up call) marks nothing.
class ScopedSkipMark {
  public:
    explicit ScopedSkipMark(BlockTimingPublisher& timing, bool armed = true) noexcept
        : timing_(timing), armed_(armed) {}
    ScopedSkipMark(const ScopedSkipMark&) = delete;
    ScopedSkipMark& operator=(const ScopedSkipMark&) = delete;
    ~ScopedSkipMark() {
        if (armed_)
            timing_.mark_skipped();
    }
    /// The Processor observed this call's facts.
    void observed() noexcept {
        if (armed_)
            timing_.mark_observed();
        armed_ = false;
    }

  private:
    BlockTimingPublisher& timing_;
    bool armed_;
};

inline Float64 tail_samples_to_seconds(int tail_samples,
                                       double sample_rate) noexcept {
    if (tail_samples < 0) return std::numeric_limits<Float64>::infinity();
    if (tail_samples == 0 || sample_rate <= 0.0) return 0.0;
    return static_cast<Float64>(tail_samples) / sample_rate;
}

/// RT-safe builder for the `MIDIPacketList` an AU v2 plugin hands the host via
/// `kAudioUnitProperty_MIDIOutputCallback`. Backed by a fixed-size byte buffer
/// so building the list never allocates on the audio thread — the same
/// pre-reserved-storage discipline the MIDI input queues use.
///
/// Short channel-voice / system messages (1–3 bytes) and the Processor's output
/// SysEx are merged into a single ascending-`sample_offset` order before being
/// written into the list. CoreMIDI packet lists are expected time-ordered, so the merge
/// guarantees a SysEx at offset 0 is delivered before a note at offset 64 even
/// though they live in separate sidecars. Each packet carries the Processor's
/// per-event `sample_offset`, clamped to the current block, as its timestamp —
/// the offset semantics `kAudioUnitProperty_MIDIOutputCallback` documents.
///
/// No packet is longer than `kMaxPacketBytes`. CoreMIDI allows longer ones, but
/// a consumer that copies the declared struct holds only 256 bytes of data and
/// reads whatever lies behind its copy. A longer SysEx continues in the packets
/// directly after its first, as CoreMIDI allows for SysEx only; short messages
/// at one offset share packets and are never parted.
//
// The per-block MIDI event budget shared by every AU v2 adapter's
// `kMaxEventsPerBlock` and the output packet builder's `kMaxOutputEvents`.
// This lives in one place on purpose: if the input bound and the output bound
// ever drift apart, host-bound MIDI is silently truncated on a dense
// arp/generator block. Reference this constant, never re-spell the literal.
inline constexpr std::size_t kMaxMidiEventsPerBlock = 2048;

/// Longest host SysEx every AU v2 adapter takes in. A longer one is refused
/// whole: cut short, it would reach the Processor as a different message
/// without its closing F7.
inline constexpr std::size_t kMaxSysexInputBytes = 1024;

/// The messages that end sound, from blocks the Processor did not see.
///
/// A block that meets a state restore has already taken the host's MIDI out of
/// the inbound queue. A note-off lost there leaves its note sounding for good.
/// This keeps one mark per key and channel, plus one per channel for pedal up,
/// all notes off and all sound off, and hands them to the next block that runs
/// ahead of that block's own events. Everything else in a skipped block is
/// dropped: a note that starts late is worse than one that does not start.
/// Render thread only; allocates nothing.
class SkippedReleases {
  public:
    static constexpr std::size_t kChannels = 16;
    static constexpr std::size_t kMaxEvents = kChannels * (128 + 3);

    void keep(const midi::MidiBuffer& skipped) noexcept {
        for (const auto& event : skipped) {
            if (event.size() < 3)
                continue;
            const auto* bytes = event.data();
            auto& channel = channels_[bytes[0] & 0x0F];
            const auto kind = bytes[0] & 0xF0;
            if (kind == 0x80 || (kind == 0x90 && bytes[2] == 0)) {
                channel.keys.set(bytes[1] & 0x7F);
            } else if (kind == 0xB0) {
                if (bytes[1] == 64 && bytes[2] < 64)
                    channel.pedal_up = true;
                else if (bytes[1] == 120)
                    channel.sound_off = true;
                else if (bytes[1] >= 123)
                    channel.notes_off = true; // 124-127 imply it
                else
                    continue;
            } else {
                continue;
            }
            any_ = true;
        }
    }

    /// Call on the empty inbound buffer, before the block's own events go in:
    /// MidiBuffer::sort() keeps the order of events on one frame.
    void hand_over(midi::MidiBuffer& next) noexcept {
        if (!any_)
            return;
        for (std::size_t c = 0; c < kChannels; ++c) {
            const auto channel = static_cast<std::uint8_t>(c);
            const auto& held = channels_[c];
            if (held.keys.any())
                for (std::size_t key = 0; key < held.keys.size(); ++key)
                    if (held.keys.test(key))
                        next.add(
                            midi::MidiEvent::note_off(channel, static_cast<std::uint8_t>(key)));
            if (held.pedal_up)
                next.add(midi::MidiEvent::cc(channel, 64, 0));
            if (held.notes_off)
                next.add(midi::MidiEvent::cc(channel, 123, 0));
            if (held.sound_off)
                next.add(midi::MidiEvent::cc(channel, 120, 0));
        }
        clear();
    }

    void clear() noexcept {
        channels_ = {};
        any_ = false;
    }

  private:
    struct Channel {
        std::bitset<128> keys;
        bool pedal_up = false;
        bool notes_off = false;
        bool sound_off = false;
    };
    std::array<Channel, kChannels> channels_{};
    bool any_ = false;
};

struct MidiOutputPacketBuilder {
    // Bound the per-block output by the same event budget the MIDI input path
    // reserves, so a dense arp/generator block is delivered in full rather than
    // silently truncated. A short message in a packet of its own takes 16 bytes
    // at most, so half the buffer holds the whole budget, which normally leaves
    // the other half for SysEx. A message that no longer fits is dropped whole
    // (counted in `dropped`).
    static constexpr std::size_t kMaxOutputEvents = kMaxMidiEventsPerBlock;
    static constexpr std::size_t kBufferBytes = kMaxOutputEvents * 32;
    static constexpr std::size_t kMaxPacketBytes = sizeof(MIDIPacket::data);
    alignas(MIDIPacketList) std::array<std::uint8_t, kBufferBytes> storage{};

    // Number of events dropped on the most recent build() because the packet
    // buffer or the merge index filled. 0 in steady state; a diagnostic the
    // adapter / tests can read to detect a too-dense block.
    std::size_t dropped = 0;

    /// Build a `MIDIPacketList` from `midi_out` into the internal buffer.
    /// `frame_count` is the current block size; per-event offsets are clamped to
    /// `[0, frame_count - 1]` so a stray out-of-block offset (mirroring the
    /// AU v3 input-side defensive clamp) never lands a packet past the block.
    /// Returns the packet list (pointing into `storage`) when at least one packet
    /// was written, or nullptr when there is nothing to send. The returned
    /// pointer is valid until the next `build` call or destruction.
    /// Allocation-free.
    const MIDIPacketList* build(const midi::MidiBuffer& midi_out,
                                std::uint32_t frame_count) noexcept {
        dropped = 0;

        // Build a merge index over both sources (short events + sysex) so we can
        // emit in ascending sample_offset order. Each source is referenced by a
        // tagged index; the index array is fixed-capacity (no allocation).
        struct Ref {
            std::int32_t offset;
            std::uint32_t order;  // stable tiebreak: preserves per-source order
            std::uint32_t index;  // index within its source
            bool is_sysex;
        };
        std::array<Ref, kMaxOutputEvents> refs;
        std::size_t n_refs = 0;
        std::uint32_t order = 0;

        const auto clamp_offset = [&](std::int32_t off) -> std::int32_t {
            // Shared cross-format offset contract (see detail/midi_out_offset.hpp
            // and test_midi_out_offset_parity.cpp): an in-block offset N is
            // preserved; a stray out-of-block offset is clamped into the block.
            return detail::au_output_offset(off, frame_count);
        };

        std::uint32_t ev_index = 0;
        for (const auto& e : midi_out) {
            const std::uint32_t len = e.message.length();
            if (len != 0 && len <= 3) {  // short messages only
                if (n_refs < refs.size()) {
                    refs[n_refs++] = Ref{clamp_offset(e.sample_offset),
                                         order++, ev_index, false};
                } else {
                    ++dropped;
                }
            }
            ++ev_index;
        }
        const auto& sysex = midi_out.sysex();
        for (std::uint32_t i = 0; i < sysex.size(); ++i) {
            if (sysex[i].data.empty()) continue;
            if (n_refs < refs.size()) {
                refs[n_refs++] = Ref{clamp_offset(sysex[i].sample_offset),
                                     order++, i, true};
            } else {
                ++dropped;
            }
        }

        // Stable sort by offset (insertion sort — small n, no allocation, and
        // stable so same-offset events keep per-source emission order).
        for (std::size_t i = 1; i < n_refs; ++i) {
            Ref key = refs[i];
            std::size_t j = i;
            while (j > 0 && (refs[j - 1].offset > key.offset ||
                             (refs[j - 1].offset == key.offset &&
                              refs[j - 1].order > key.order))) {
                refs[j] = refs[j - 1];
                --j;
            }
            refs[j] = key;
        }

        // Written by hand rather than with MIDIPacketListAdd, which joins
        // same-time messages into one packet without a length limit.
        auto* list = reinterpret_cast<MIDIPacketList*>(storage.data());
        list->numPackets = 0;
        MIDIPacket* next = &list->packet[0];
        MIDIPacket* open = nullptr; // the last packet, while short messages may join it
        const auto room = [&](const std::uint8_t* from) {
            return static_cast<std::size_t>(storage.data() + storage.size() - from);
        };
        // A packet's size in the list, with the padding MIDIPacketNext may skip.
        const auto packet_bytes = [](std::size_t length) {
            return (offsetof(MIDIPacket, data) + length + 3) & ~std::size_t{3};
        };
        const auto append = [&](MIDITimeStamp ts, const std::uint8_t* bytes, std::size_t length) {
            next->timeStamp = ts;
            next->length = static_cast<UInt16>(length);
            std::memcpy(next->data, bytes, length);
            ++list->numPackets;
            open = next;
            next = MIDIPacketNext(next);
        };

        for (std::size_t i = 0; i < n_refs; ++i) {
            const Ref& r = refs[i];
            const auto ts = static_cast<MIDITimeStamp>(r.offset);
            if (r.is_sysex) {
                const auto& payload = sysex[r.index].data;
                const std::size_t size = payload.size();
                const std::size_t rest = size % kMaxPacketBytes;
                const std::size_t needed = size / kMaxPacketBytes * packet_bytes(kMaxPacketBytes) +
                                           (rest != 0 ? packet_bytes(rest) : 0);
                // Whole or not at all: half a SysEx is a different message.
                if (needed > room(reinterpret_cast<const std::uint8_t*>(next))) {
                    ++dropped;
                    continue;
                }
                for (std::size_t at = 0; at < size; at += kMaxPacketBytes)
                    append(ts, payload.data() + at, std::min(kMaxPacketBytes, size - at));
                open = nullptr; // a SysEx packet carries nothing else
                continue;
            }
            // Random-access the short event by its buffer index.
            const midi::MidiEvent& e = midi_out[r.index];
            const std::size_t length = e.message.length();
            if (open != nullptr && open->timeStamp == ts &&
                open->length + length <= kMaxPacketBytes) {
                if (length + 3 > room(open->data + open->length)) {
                    ++dropped;
                    continue;
                }
                std::memcpy(open->data + open->length, e.data(), length);
                open->length = static_cast<UInt16>(open->length + length);
                next = MIDIPacketNext(open);
            } else if (packet_bytes(length) <= room(reinterpret_cast<const std::uint8_t*>(next))) {
                append(ts, e.data(), length);
            } else {
                ++dropped;
            }
        }

        return list->numPackets != 0 ? list : nullptr;
    }
};

// ── Parameter surface ────────────────────────────────────────────────────
//
// The StateStore IS the host's parameter store (see the auv2 skill's
// "Parameters are single-source-of-truth" section) — these helpers only read
// and write it, never a parallel AUElement copy.

/// `GetParameterList`: report every global-scope parameter ID. A non-global
/// scope reports zero parameters rather than an error, matching AUBase.
OSStatus fill_parameter_list(const state::StateStore& store,
                             AudioUnitScope scope,
                             AudioUnitParameterID* out_list,
                             UInt32& out_count);

/// `GetParameterInfo`: name, range, and unit.
///
/// `advertise_value_strings` controls `kAudioUnitParameterFlag_ValuesHaveStrings`
/// for parameters that declare a `to_string` or explicit value labels. Setting
/// the flag is what makes a host ASK for display text — through
/// `GetParameterValueStrings` for discrete parameters and
/// `kAudioUnitProperty_ParameterStringFromValue` / `...ValueFromString` for
/// continuous ones. An adapter that does not serve those must pass false, or
/// the host asks a question nothing answers.
OSStatus fill_parameter_info(const state::StateStore& store,
                             AudioUnitScope scope,
                             AudioUnitParameterID param_id,
                             AudioUnitParameterInfo& out_info,
                             bool advertise_value_strings);

OSStatus fill_parameter_clump_property_info(const state::StateStore& store,
                                            AudioUnitScope scope,
                                            UInt32& out_size,
                                            bool& out_writable);

/// `kAudioUnitProperty_SupportsMPE` (the v2 bridge of AUv3's `supportsMPE`).
/// An MPE-aware host reads it to decide whether to route an MPE zone's
/// per-member-channel stream to this unit at all, so a plug-in with MPE
/// handling wired but this property unanswered is simply never offered MPE
/// input. Report `kAudioUnitErr_InvalidProperty` when the plug-in did not opt
/// in, which is what a host reads as "no" and matches leaving the property
/// unimplemented.
OSStatus fill_supports_mpe_property_info(bool supports_mpe, AudioUnitScope scope, UInt32& out_size,
                                         bool& out_writable);

OSStatus fill_supports_mpe(bool supports_mpe, AudioUnitScope scope, void* out_data);

/// `kAudioUnitProperty_RenderContextObserver`, the v2 form of AUv3's
/// `renderContextObserver`. A processor that runs auxiliary realtime threads
/// implements `AudioWorkgroupClient`; the OS then calls the returned block on
/// the render thread, before each render whose workgroup changed, with the
/// host's `AudioUnitRenderContext`. The block forwards the context's
/// workgroup to the client and completes the client's join barrier before
/// returning, exactly as the AUv3 adapter does. The host-owned workgroup is
/// borrowed, never retained: Apple documents no reference-count operation as
/// realtime safe, and the context protocol bounds its lifetime.
///
/// Advertised only for a processor that implements `AudioWorkgroupClient`;
/// any other processor reports `kAudioUnitErr_InvalidProperty`, which a host
/// reads as "no auxiliary realtime threads". The block is created once and
/// owned here; `GetProperty` hands out that pointer without transferring
/// ownership.
class RenderContextObserverProperty {
  public:
    RenderContextObserverProperty() = default;
    ~RenderContextObserverProperty();
    RenderContextObserverProperty(const RenderContextObserverProperty&) = delete;
    RenderContextObserverProperty& operator=(const RenderContextObserverProperty&) = delete;

    /// Bind the processor (call once it exists, before the host can query).
    /// A processor that is not an `AudioWorkgroupClient` leaves the property
    /// unadvertised.
    void bind(Processor* processor);

    OSStatus property_info(AudioUnitScope scope, AudioUnitElement element, UInt32& out_size,
                           bool& out_writable) const;
    OSStatus get(AudioUnitScope scope, AudioUnitElement element, void* out_data) const;

    /// Render entry guard: idempotent, realtime safe. Every render verifies
    /// the current publication before doing anything else.
    void prepare_for_render() const noexcept;

    /// Off the render thread, when render resources go away (`Cleanup`):
    /// publish removal and wait until every worker has left the borrowed
    /// workgroup.
    void clear_after_render_resources() const noexcept;

    AudioWorkgroupClient* client() const noexcept {
        return client_;
    }

  private:
    AudioWorkgroupClient* client_ = nullptr;
    void* block_ = nullptr; // AURenderContextObserver, Block_copy-owned
};

OSStatus fill_parameter_clump_name(const state::StateStore& store,
                                   AudioUnitScope scope,
                                   void* out_data);

/// `GetParameterValueStrings`: the enumerated display strings for a DISCRETE
/// parameter. Continuous parameters reach the host through
/// `kAudioUnitProperty_ParameterStringFromValue` instead and report
/// `kAudioUnitErr_InvalidPropertyValue` here. A null `out_strings` is the
/// `GetPropertyInfo` availability query and returns `noErr` for a discrete
/// parameter without allocating.
OSStatus fill_parameter_value_strings(const state::StateStore& store,
                                      AudioUnitScope scope,
                                      AudioUnitParameterID param_id,
                                      CFArrayRef* out_strings);

/// `kAudioUnitProperty_ParameterStringFromValue`. The host owns and releases
/// `outString`, so it is created with a +1 retain; `inValue == nullptr` means
/// "use the parameter's current value".
OSStatus parameter_string_from_value(const state::StateStore& store,
                                     void* out_data);

/// `kAudioUnitProperty_ParameterValueFromString` — text entry, string → value.
OSStatus parameter_value_from_string(const state::StateStore& store,
                                     void* out_data);

// ── Host ↔ store parameter bridge ────────────────────────────────────────

/// True while this thread is inside a host-originated `SetParameter`. The
/// store's UI-push listener fires inline on the writing thread, so it consults
/// this to skip echoing the host's own write back at it.
bool host_is_writing_param() noexcept;

/// RAII marker for the host-write window. Scoped to the calling thread.
class ScopedHostParamWrite {
public:
    ScopedHostParamWrite() noexcept;
    ~ScopedHostParamWrite() noexcept;
    ScopedHostParamWrite(const ScopedHostParamWrite&) = delete;
    ScopedHostParamWrite& operator=(const ScopedHostParamWrite&) = delete;
};

/// Wire the editor → host parameter path: gesture begin/end brackets (so a
/// drag records one clean automation pass) and a value-change notification so
/// the host re-reads through `GetParameter`. All three are plain
/// `AUEventListenerNotify` calls on the editing thread — never
/// `AudioUnitSetParameter` on ourselves, and never from the render thread.
///
/// `unit` is captured by value, so the callbacks never dereference the adapter
/// after it is gone. The returned listener token must be held for the
/// adapter's lifetime.
void wire_host_parameter_bridge(state::StateStore& store,
                                AudioUnit unit,
                                state::ListenerToken& out_listener);

/// Same listener wiring with an injectable host notification sink. An empty
/// sink uses AUEventListenerNotify, as does the three-argument production API.
using HostParameterNotify = std::function<void(AudioUnit, AudioUnitEventType, state::ParamID)>;
void wire_host_parameter_bridge(state::StateStore& store, AudioUnit unit,
                                state::ListenerToken& out_listener, HostParameterNotify notify);

// ── Host-facing parameter-name publishing ────────────────────────────────

/// Coalesces StateStore presentation-name changes and republishes only the
/// affected stable parameter IDs from the host's main thread.
///
/// The publisher owns a paced main-thread poll rather than observing names
/// from an audio callback. Polling and host notification may allocate, lock,
/// and re-enter the host; none of that work is reachable from Render() or
/// ProcessBufferLists().
class ParameterDisplayNamePublisher {
public:
    using Notify = std::function<void(state::ParamID)>;

    ParameterDisplayNamePublisher();
    ~ParameterDisplayNamePublisher();

    ParameterDisplayNamePublisher(const ParameterDisplayNamePublisher&) = delete;
    ParameterDisplayNamePublisher& operator=(const ParameterDisplayNamePublisher&) = delete;

    /// Snapshot the current stable parameter list and begin the paced
    /// main-thread poll. Repeated calls replace the prior publication target.
    void start(state::StateStore& store, Notify notify);

    /// Stop future polls and retire queued callbacks without touching the host.
    void stop() noexcept;

    /// Drain once on the caller's control/main thread. The paced poll and
    /// control-thread adapter entrypoints share this operation.
    void poll_main_thread();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ── State (preset) serialization ─────────────────────────────────────────

/// Compact encoding of Pulp's own state, carried in the AU class-info
/// dictionary under the key `pulp-state-v2`. Class infos saved before this
/// format carry the PLST envelope under `pulp-state` instead; restore reads both.
/// A new key (rather than new bytes under the old one) means an older build
/// that meets a compact class info ignores it instead of failing the restore.
///
/// Layout, little-endian:
///
///     "PLCS"            magic
///     u8                format version (1)
///     u8                flags: bit 0 = payload omitted (length must be 0);
///                       any other bit is rejected
///     u32               StateStore state_version the values were saved under
///     varint n          number of parameter entries
///     n x (varint id, f32 value)
///                       only parameters whose value differs from the declared
///                       default, compared bit for bit
///     varint len        processor payload length
///     len bytes         Processor payload (serialize_plugin_state())
///     u32               CRC-32 of every preceding byte
///
/// Varints are LEB128, at most 10 bytes. Parameters the blob does not list are
/// restored to their declared default when `state_version` matches the store's,
/// so a restore sets exactly the values the legacy format carried.
namespace compact_state {

inline constexpr std::uint8_t kFormatVersion = 1;

enum class DecodeStatus : std::uint8_t {
    ok,
    truncated,
    bad_magic,
    unsupported_format_version,
    unsupported_flags,
    unsupported_state_version,
    crc_mismatch,
    malformed,
};

[[nodiscard]] const char* decode_status_name(DecodeStatus status) noexcept;

/// What a compact blob expands to: a StateStore::serialize()-shaped parameter
/// blob and a view of the processor payload inside the input bytes.
struct Decoded {
    bool payload_omitted = false;
    std::vector<std::uint8_t> store_blob;
    std::span<const std::uint8_t> plugin_payload;
};

/// CRC-32 (IEEE 802.3, the same checksum StateStore and the PLST envelope use),
/// computed eight bytes at a time.
[[nodiscard]] std::uint32_t crc32(std::span<const std::uint8_t> bytes) noexcept;

/// Encode @p store's current values and @p plugin_payload. With
/// @p omit_payload the payload is left out and flagged as omitted (see
/// Processor::class_info_owns_plugin_state()). Returns an empty vector when the
/// payload is larger than the format can describe (4 GiB).
[[nodiscard]] std::vector<std::uint8_t> encode(const state::StateStore& store,
                                               std::span<const std::uint8_t> plugin_payload,
                                               bool omit_payload = false);

/// Parse untrusted @p bytes against @p store's schema. Every length is checked
/// against the bytes that remain before it is used, and nothing is written to
/// the store; @p out.plugin_payload aliases @p bytes.
[[nodiscard]] DecodeStatus decode(std::span<const std::uint8_t> bytes,
                                  const state::StateStore& store, Decoded& out);

} // namespace compact_state

/// True when saved parameter data fits its declared counts: any number of
/// `scope, element, count` headers, each followed by `count` eight-byte
/// `id, value` pairs (all big-endian), with nothing left over. Empty data holds
/// none.
/// The AU v3 base class lays `data` out differently; refusing it here is
/// intended.
[[nodiscard]] bool saved_parameter_data_fits(const std::uint8_t* bytes, std::size_t size) noexcept;

/// Every Pulp `RestoreState` calls this first.
/// Returns `noErr` to go on, which includes a dictionary with no parameter data.
/// Otherwise nothing has been restored, @p keeper holds the Pulp state bytes of
/// a new instance so that the next save writes them back, and the caller returns
/// the error.
[[nodiscard]] OSStatus check_saved_parameter_data(CFPropertyListRef plist, state::StateStore& store,
                                                  Processor* processor, StateRestoreGate& gate,
                                                  plugin_state_io::StateKeeper& keeper);

/// Restore order: `AUBase::RestoreState` runs first, then this function applies
/// the compact blob. When the processor opted into
/// `class_info_owns_plugin_state()` the blob holds parameters only and the owning
/// AU class restores its own key; a subclass that does so after calling the
/// Pulp `RestoreState` sees the parameters already applied, which is the order
/// the tests pin.
///
/// Attach Pulp's serialized state to the AU class-info dictionary the base
/// class produced. Takes ownership semantics identical to `AUBase::SaveState`:
/// `*out_data` is replaced with a dictionary carrying the compact state blob
/// under `pulp-state-v2`.
OSStatus save_pulp_state(state::StateStore& store,
                         Processor& processor,
                         CFPropertyListRef* out_data);

/// save_pulp_state() with @p keeper's rules (see plugin_state_io::StateKeeper).
/// A refused state goes back under the key it came from. A processor that opted
/// into `class_info_owns_plugin_state()` keeps its bytes under a key the keeper
/// cannot see, so for it this is the plain save.
OSStatus save_pulp_state(state::StateStore& store, Processor& processor,
                         plugin_state_io::StateKeeper& keeper, CFPropertyListRef* out_data);

/// Read Pulp's state blob back out of an AU class-info dictionary: the compact
/// blob when present, else the legacy `pulp-state` envelope written by earlier
/// versions. A dictionary with neither key restores nothing and succeeds (an AU
/// preset saved by a different plugin version is not an error); a blob that is
/// present but malformed fails with `kAudioUnitErr_InvalidPropertyValue` and
/// leaves the store and the processor as they were.
///
/// @p gate is held across the restore so it cannot run while the audio thread
/// is inside `Processor::process()`. Hosts set class info on the main thread
/// while the unit is initialized and rendering, and
/// `Processor::deserialize_plugin_state()` is documented as running with the
/// audio thread stopped.
OSStatus restore_pulp_state(state::StateStore& store,
                            Processor& processor,
                            StateRestoreGate& gate,
                            CFPropertyListRef plist);

/// restore_pulp_state() with @p keeper's rules. @p loading was begun before
/// `AUBase::RestoreState` ran, which already writes to the instance.
OSStatus restore_pulp_state(state::StateStore& store, Processor& processor, StateRestoreGate& gate,
                            plugin_state_io::StateKeeper& keeper,
                            const plugin_state_io::StateKeeper::Loading& loading,
                            CFPropertyListRef plist);

// ── MIDI output callback publishing ──────────────────────────────────────

/// Publishes the host's `kAudioUnitProperty_MIDIOutputCallback` pair from the
/// main thread to the render thread.
///
/// The `(callback, userData)` pair is written by `SetProperty` on the main
/// thread and read by the render thread every block. A plain two-pointer
/// struct is a data race that can pair a fresh callback with a stale
/// `userData`, so the pair is double-buffered: the writer fills the inactive
/// slot then release-stores a pointer to it and flips the write cursor; the
/// reader does a single acquire-load and therefore never observes a torn pair.
/// "AU serializes property writes against render" is NOT relied on.
class MidiOutputCallbackPublisher {
public:
    struct Pair {
        AUMIDIOutputCallback callback = nullptr;
        void* user_data = nullptr;
    };

    /// Publish the pair carried by a `kAudioUnitProperty_MIDIOutputCallback`
    /// SetProperty payload. Returns `kAudioUnitErr_InvalidPropertyValue` for a
    /// null or undersized payload.
    OSStatus publish(const void* in_data, UInt32 in_data_size) noexcept;

    /// Reflect the currently published pair into a
    /// `AUMIDIOutputCallbackStruct` for `GetProperty`.
    OSStatus reflect(void* out_data) const noexcept;

    /// Acquire-load the published pair, or nullptr when the host has installed
    /// none. Render-thread entry point.
    const Pair* load() const noexcept {
        return active_.load(std::memory_order_acquire);
    }

private:
    std::array<Pair, 2> slots_{};
    std::atomic<std::uint8_t> write_slot_{0};
    std::atomic<const Pair*> active_{nullptr};
};

/// Build the one-element `CFArrayRef` a host reads from
/// `kAudioUnitProperty_MIDIOutputCallbackInfo` — the names of the plugin's
/// MIDI output streams. The host owns and releases the array, so it is created
/// with a +1 retain.
CFArrayRef make_midi_output_names(const char* stream_name);

} // namespace pulp::format::au

#endif // defined(__APPLE__)
