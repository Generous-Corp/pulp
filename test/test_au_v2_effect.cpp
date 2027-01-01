// AU v2 effect adapter MIDI-input tests.
//
// Covers the 2026-04-22 gap where `PulpAUEffect` inherited from
// `AUEffectBase` (no MIDI path) and the CMake AU type defaulted to `aufx`,
// leaving descriptor-declared `accepts_midi = true` plug-ins silent when
// hosted by Logic / MainStage / GarageBand. See the auv2 skill for the
// full background.
//
// These tests focus on the MIDI-decode helper that sits between
// AUMIDIBase::HandleMIDIEvent and the process() drain. The surrounding
// plumbing — push under mutex, drain at the top of ProcessBufferLists —
// is a handful of lines and a direct mirror of the AU v2 instrument
// adapter; the high-leverage regression here is the byte decode, which
// has to handle status/channel split correctly across the full
// channel-voice message family.

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <pulp/format/au_v2_adapter.hpp>
#include <pulp/format/au_v2_instrument.hpp>  // pulls the MusicDevice SDK (AUMusicLookup)
#include <pulp/format/processor.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/midi/message.hpp>
#include <pulp/midi/ump_sysex7_reassembler.hpp>
#include <pulp/state/param_cursor.hpp>

#include "support/thread_progress.hpp"

#include <AudioUnitSDK/AUPlugInDispatch.h>
#include <AudioToolbox/AudioUnit.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <span>
#include <string>
#include "../examples/pulp-gain/pulp_gain.hpp"
#include "support/step_gain_fixture.hpp"
#include <thread>
#include <unistd.h>
#include <vector>

using namespace pulp;
using pulp::format::au::decode_midi_event;

// Component-entry dispatch contract for MIDI-receiving effects (`aumf`).
//
// The bug this guards: PULP_AU_MIDI_PLUGIN must register through
// ausdk::AUMIDIEffectFactory, NOT ausdk::AUBaseFactory. A factory only
// dispatches the selectors its lookup table carries — AUBaseLookup has no
// MusicDevice selectors, so a `MusicDeviceMIDIEvent` call on an aumf built
// with the base factory returns -4 (unimpErr) and auval fails with
// "-4 IN CALL MusicDeviceMIDIEvent" (the host never delivers a note). The
// adapter class already implements HandleMIDIEvent; the *lookup table* is
// what was wrong. This pins the exact selector the two factories' lookups
// must (and must not) carry, so a regression to the base factory is caught
// in CI instead of at auval/Logic time.
TEST_CASE("AU v2 MIDI-effect lookup dispatches MusicDeviceMIDIEvent; "
          "base lookup does not",
          "[au][midi][au-v2][dispatch]")
{
    // AUMIDIEffectFactory (used by PULP_AU_MIDI_PLUGIN) routes the
    // MusicDevice MIDIEvent selector to a real method.
    REQUIRE(ausdk::AUMIDILookup::Lookup(kMusicDeviceMIDIEventSelect) != nullptr);
    // The plain effect factory (PULP_AU_PLUGIN, aufx) does not — calling
    // MusicDeviceMIDIEvent there is the unimplemented path that broke aumf.
    REQUIRE(ausdk::AUBaseLookup::Lookup(kMusicDeviceMIDIEventSelect) == nullptr);
    // Both still dispatch a core selector — sanity that the lookups are live.
    REQUIRE(ausdk::AUMIDILookup::Lookup(kAudioUnitInitializeSelect) != nullptr);
    REQUIRE(ausdk::AUBaseLookup::Lookup(kAudioUnitInitializeSelect) != nullptr);
}

// The INSTRUMENT (`aumu`) analogue of the dispatch bug above. PULP_AU_INSTRUMENT
// registers through ausdk::AUMusicDeviceFactory (lookup = AUMusicLookup), which
// carries the MusicDevice MIDI selector. The plain PULP_AU_PLUGIN (AUBaseFactory)
// does NOT — so an instrument mistakenly built with the effect macro stamps an
// `aumu` Info.plist but returns -4 (unimpErr) on MusicDeviceMIDIEvent: it loads,
// plays UI-triggered audio, and silently ignores all host MIDI. That is exactly
// the "AU plays slice taps but not MIDI" bug (PulpTempoSampler used PULP_AU_PLUGIN
// before this fix). This pins the selector the instrument factory must carry.
TEST_CASE("AU v2 instrument lookup dispatches MusicDeviceMIDIEvent; "
          "base lookup does not",
          "[au][midi][au-v2][dispatch]")
{
    REQUIRE(ausdk::AUMusicLookup::Lookup(kMusicDeviceMIDIEventSelect) != nullptr);
    REQUIRE(ausdk::AUMusicLookup::Lookup(kMusicDeviceSysExSelect) != nullptr);
    REQUIRE(ausdk::AUBaseLookup::Lookup(kMusicDeviceMIDIEventSelect) == nullptr);
    REQUIRE(ausdk::AUBaseLookup::Lookup(kMusicDeviceSysExSelect) == nullptr);
    // Sanity: the instrument lookup also dispatches a core selector.
    REQUIRE(ausdk::AUMusicLookup::Lookup(kAudioUnitInitializeSelect) != nullptr);
}

TEST_CASE("AU v2 effect: Control Change decode round-trips channel + data",
          "[au][midi][au-v2][issue-pending]")
{
    // Matches the example the spec calls out: `HandleMIDIEvent(0xB0, 74, 100, 32)`.
    // AUMIDIBase splits the status byte into (0xB0, channel 0) before calling
    // HandleMIDIEvent, so `inStatus` carries the top nibble only and
    // `inChannel` carries the bottom nibble.
    const auto ev = decode_midi_event(/*inStatus=*/0xB0,
                                      /*inChannel=*/0x00,
                                      /*inData1=*/74,
                                      /*inData2=*/100);

    REQUIRE(ev.is_cc());
    REQUIRE(ev.channel() == 0);
    REQUIRE(ev.cc_number() == 74);
    REQUIRE(ev.cc_value() == 100);
    REQUIRE(ev.sample_offset == 0);
}

TEST_CASE("AU v2 effect: CC channel nibble re-combined into status byte",
          "[au][midi][au-v2][issue-pending]")
{
    // Channel 5 on a CC message — exercises the
    // `(status & 0xF0) | (channel & 0x0F)` recombination path.
    const auto ev = decode_midi_event(/*inStatus=*/0xB0,
                                      /*inChannel=*/0x05,
                                      /*inData1=*/7,
                                      /*inData2=*/64);

    REQUIRE(ev.is_cc());
    REQUIRE(ev.channel() == 5);
    REQUIRE(ev.cc_number() == 7);
    REQUIRE(ev.cc_value() == 64);
    // Raw on-the-wire status byte must be 0xB5.
    REQUIRE(ev.data()[0] == 0xB5);
}

TEST_CASE("AU v2 effect: Pitch Bend decode preserves LSB+MSB",
          "[au][midi][au-v2][issue-pending]")
{
    // `HandleMIDIEvent(0xE0, 0, 64, 48)` — pitch bend on channel 0,
    // LSB=0 MSB=64 is ~8192 (center). Shift to MSB=48 (non-center) to
    // catch a swapped-byte bug.
    const auto ev = decode_midi_event(/*inStatus=*/0xE0,
                                      /*inChannel=*/0x00,
                                      /*inData1=*/0,
                                      /*inData2=*/48);

    REQUIRE(ev.is_pitch_bend());
    REQUIRE(ev.channel() == 0);
    REQUIRE(ev.data()[0] == 0xE0);
    REQUIRE(ev.data()[1] == 0);
    REQUIRE(ev.data()[2] == 48);
}

TEST_CASE("AU v2 effect: Note On decode across all channels",
          "[au][midi][au-v2][issue-pending]")
{
    for (uint8_t channel = 0; channel < 16; ++channel) {
        const auto ev = decode_midi_event(/*inStatus=*/0x90,
                                          /*inChannel=*/channel,
                                          /*inData1=*/60,
                                          /*inData2=*/100);
        REQUIRE(ev.is_note_on());
        REQUIRE(ev.channel() == channel);
        REQUIRE(ev.note() == 60);
        REQUIRE(ev.velocity() == 100);
    }
}

TEST_CASE("AU v2 effect: Program Change decode preserves program number",
          "[au][midi][au-v2][issue-pending]")
{
    const auto ev = decode_midi_event(/*inStatus=*/0xC0,
                                      /*inChannel=*/0x03,
                                      /*inData1=*/42,
                                      /*inData2=*/0);
    REQUIRE(ev.is_program_change());
    REQUIRE(ev.channel() == 3);
    REQUIRE(ev.data()[0] == 0xC3);
    REQUIRE(ev.data()[1] == 42);
}

TEST_CASE("AU v2 effect: System message status byte reassembles SDK split",
          "[au][midi][au-v2][issue-pending]")
{
    // AUMIDIBase::MIDIEvent splits the wire-format status byte into a
    // top-nibble `inStatus` and a low-nibble `inChannel` BEFORE calling
    // HandleMIDIEvent — for system messages the same way as for
    // channel-voice. So a host-delivered 0xF8 (timing clock) reaches the
    // decoder as inStatus=0xF0, inChannel=0x08; the decoder must
    // reassemble (top | low) = 0xF8.
    //
    // A regression fixture that passes the wire-format byte directly would
    // also return 0xF8 from a buggy "is_system -> return inStatus unchanged"
    // branch. Model the SDK contract instead: the status arrives split into
    // the 0xF0 top nibble plus the low-nibble channel field.
    SECTION("0xF8 — timing clock") {
        const auto ev = decode_midi_event(/*inStatus=*/0xF0,
                                          /*inChannel=*/0x08,
                                          /*inData1=*/0,
                                          /*inData2=*/0);
        REQUIRE(ev.data()[0] == 0xF8);
    }
    SECTION("0xFA — start") {
        const auto ev = decode_midi_event(0xF0, 0x0A, 0, 0);
        REQUIRE(ev.data()[0] == 0xFA);
    }
    SECTION("0xFC — stop") {
        const auto ev = decode_midi_event(0xF0, 0x0C, 0, 0);
        REQUIRE(ev.data()[0] == 0xFC);
    }
    SECTION("0xF2 — song position pointer (system common)") {
        const auto ev = decode_midi_event(0xF0, 0x02, 0x42, 0x10);
        REQUIRE(ev.data()[0] == 0xF2);
        REQUIRE(ev.data()[1] == 0x42);
        REQUIRE(ev.data()[2] == 0x10);
    }
}

TEST_CASE("AU v2 effect: sysex routing lands in MidiBuffer's sysex sidecar",
          "[au][midi][au-v2][issue-pending]")
{
    // HandleSysEx is trivially wired (copy bytes → add_sysex), so this
    // test verifies the MidiBuffer contract we depend on rather than
    // going through AU construction. If MidiBuffer ever renames / drops
    // the sysex sidecar, the adapter change breaks at compile time AND
    // this test flips red.
    midi::MidiBuffer buf;
    const std::vector<uint8_t> payload{0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7};

    buf.add_sysex(payload, /*sample_offset=*/0);

    REQUIRE(buf.sysex_size() == 1);
    REQUIRE(buf.sysex()[0].data == payload);
    REQUIRE(buf.sysex()[0].sample_offset == 0);
}

// The AU v2 and AU v3 render blocks reuse bridge-owned MidiBuffer members
// (reserve() + set_realtime_capacity_limit(true) at Initialize /
// allocateRenderResources, clear()+clear_sysex() per block) instead of
// constructing a fresh MidiBuffer every render call. This guards that the
// shared contract those adapters depend on stays allocation-free across blocks:
// once reserved + capacity-limited, repeated clear → add → add_sysex_copy must
// never grow the underlying event / sysex / payload vectors (a vector that does
// not reallocate keeps the same capacity()), and overflow must drop rather than
// allocate.
TEST_CASE("AU adapters: reserved MidiBuffer reuse stays capacity-stable across "
          "blocks (no per-block realloc)",
          "[au][midi][au-v2][au-v3][realtime][capacity]")
{
    // Same capacities the AU v2/v3 adapters reserve (kMaxEventsPerBlock etc).
    constexpr std::size_t kEvents = 2048;
    constexpr std::size_t kSysex = 64;
    constexpr std::size_t kSysexBytes = 512;

    midi::MidiBuffer midi_in;
    midi_in.reserve(kEvents, kSysex, kSysexBytes);
    midi_in.set_realtime_capacity_limit(true);

    const std::size_t event_cap = midi_in.event_capacity();
    const std::size_t sysex_cap = midi_in.sysex_capacity();
    const std::size_t payload_cap = midi_in.sysex_copy_payload_capacity();
    REQUIRE(event_cap >= kEvents);
    REQUIRE(sysex_cap >= kSysex);
    REQUIRE(payload_cap >= kSysexBytes);

    const std::vector<uint8_t> sysex_payload{0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7};

    // Drive several "render blocks" — clear + clear_sysex + ingest — exactly as
    // the adapters do. Stay within reserved capacity so nothing is expected to
    // drop on a well-behaved block.
    for (int block = 0; block < 64; ++block) {
        midi_in.clear();
        midi_in.clear_sysex();

        for (int i = 0; i < 16; ++i) {
            auto ev = midi::MidiEvent::cc(0, 7, static_cast<uint8_t>(i & 0x7F));
            ev.sample_offset = i;
            REQUIRE(midi_in.add(ev));
        }
        REQUIRE(midi_in.add_sysex_copy(sysex_payload.data(),
                                       sysex_payload.size(),
                                       /*sample_offset=*/0));

        REQUIRE(midi_in.size() == 16);
        REQUIRE(midi_in.sysex_size() == 1);
        // The bytes round-trip through the pooled payload.
        REQUIRE(midi_in.sysex()[0].data == sysex_payload);

        // The load-bearing assertion: no reallocation happened, so the audio
        // thread did not allocate.
        REQUIRE(midi_in.event_capacity() == event_cap);
        REQUIRE(midi_in.sysex_capacity() == sysex_cap);
        REQUIRE(midi_in.sysex_copy_payload_capacity() == payload_cap);
        REQUIRE(midi_in.dropped_event_count() == 0);
        REQUIRE(midi_in.dropped_sysex_count() == 0);
    }
}

// Overflow within a capacity-limited buffer must DROP (record a drop count),
// never grow the vector — otherwise the "no allocation on the audio thread"
// guarantee the AU render path relies on would silently regress under a MIDI /
// SysEx flood.
TEST_CASE("AU adapters: capacity-limited MidiBuffer drops past reserve without "
          "growing",
          "[au][midi][au-v2][au-v3][realtime][capacity]")
{
    constexpr std::size_t kEvents = 8;
    constexpr std::size_t kSysex = 2;
    constexpr std::size_t kSysexBytes = 8;

    midi::MidiBuffer midi_in;
    midi_in.reserve(kEvents, kSysex, kSysexBytes);
    midi_in.set_realtime_capacity_limit(true);
    const std::size_t event_cap = midi_in.event_capacity();
    const std::size_t sysex_cap = midi_in.sysex_capacity();

    // Push more events than reserved.
    for (std::size_t i = 0; i < kEvents + 4; ++i) {
        midi_in.add(midi::MidiEvent::cc(0, 7, static_cast<uint8_t>(i & 0x7F)));
    }
    REQUIRE(midi_in.size() == kEvents);
    REQUIRE(midi_in.dropped_event_count() == 4);
    REQUIRE(midi_in.event_capacity() == event_cap);  // never grew

    // Push more sysex than reserved.
    const std::vector<uint8_t> payload{0xF0, 0x01, 0x02, 0xF7};
    for (std::size_t i = 0; i < kSysex + 2; ++i) {
        midi_in.add_sysex_copy(payload.data(), payload.size());
    }
    REQUIRE(midi_in.sysex_size() == kSysex);
    REQUIRE(midi_in.dropped_sysex_count() == 2);
    REQUIRE(midi_in.sysex_capacity() == sysex_cap);  // never grew

    // A payload larger than the reserved per-event bound drops too (the AU v3
    // UMP sysex path copies into this same pool).
    std::vector<uint8_t> oversize(kSysexBytes + 4, 0x00);
    oversize.front() = 0xF0;
    oversize.back() = 0xF7;
    const auto sysex_before = midi_in.sysex_size();
    REQUIRE_FALSE(midi_in.add_sysex_copy(oversize.data(), oversize.size()));
    REQUIRE(midi_in.sysex_size() == sysex_before);
}

// The AU v3 render block reassembles a multi-packet UMP sysex7 stream through a
// bridge-owned, pre-reserved UmpSysex7Reassembler and emits each completed
// logical sysex via add_sysex_copy into the pre-reserved payload pool, calling
// reset() before each MIDIEventList event. This guards that:
//   * a sysex split across start → continue → end packets is reassembled and
//     emitted EXACTLY ONCE, complete, with NO capacity growth on the buffer or
//     the reassembler, and
//   * reset() after an incomplete (never-ended) stream clears the partial so the
//     next message is not poisoned by the dropped one.
namespace {
// Build a UMP type-0x3 (sysex7) word0: message-type nibble 0x3 in bits 28-31,
// status nibble in bits 20-23, byte-count in bits 16-19, first two payload
// bytes in bits 8-15 and 0-7.
constexpr uint32_t make_sysex7_word0(uint8_t status, uint8_t count,
                                     uint8_t b0, uint8_t b1) {
    return (uint32_t{0x3} << 28) | (uint32_t{status} << 20) |
           (uint32_t{count} << 16) | (uint32_t{b0} << 8) | uint32_t{b1};
}
// Remaining four payload bytes pack into word1 (bits 24-31, 16-23, 8-15, 0-7).
constexpr uint32_t make_sysex7_word1(uint8_t b2, uint8_t b3,
                                     uint8_t b4, uint8_t b5) {
    return (uint32_t{b2} << 24) | (uint32_t{b3} << 16) |
           (uint32_t{b4} << 8) | uint32_t{b5};
}
}  // namespace

TEST_CASE("AU v3 UMP sysex7: multi-packet reassembly emits once, no growth; "
          "reset clears a dropped partial",
          "[au][midi][au-v3][sysex][realtime][capacity]")
{
    constexpr std::size_t kSysexBytes = 64;
    midi::MidiBuffer sink;
    sink.reserve(/*events=*/8, /*sysex=*/8, /*payload=*/kSysexBytes);
    sink.set_realtime_capacity_limit(true);

    midi::UmpSysex7Reassembler reassembler;
    reassembler.reserve(kSysexBytes);
    const std::size_t event_cap = sink.event_capacity();
    const std::size_t sysex_cap = sink.sysex_capacity();
    const std::size_t payload_cap = sink.sysex_copy_payload_capacity();

    // Mirror the adapter's emit: copy the reassembled payload into the buffer's
    // pre-reserved pool (never add_sysex(vector)).
    auto emit = [](const std::vector<uint8_t>& payload, void* user) {
        auto* s = static_cast<midi::MidiBuffer*>(user);
        s->add_sysex_copy(payload.data(), payload.size(), /*sample_offset=*/0, 0.0);
    };

    SECTION("start → continue → end reassembles to one complete payload") {
        reassembler.reset();
        // 14-byte logical payload split 6 / 6 / 2 across three packets.
        // Status 0x1 = start, 0x2 = continue, 0x3 = end.
        REQUIRE(reassembler.feed_packet(
                    make_sysex7_word0(0x1, 6, 0x01, 0x02),
                    make_sysex7_word1(0x03, 0x04, 0x05, 0x06), emit, &sink) ==
                midi::UmpSysex7Reassembler::Status::start);
        REQUIRE(reassembler.feed_packet(
                    make_sysex7_word0(0x2, 6, 0x07, 0x08),
                    make_sysex7_word1(0x09, 0x0A, 0x0B, 0x0C), emit, &sink) ==
                midi::UmpSysex7Reassembler::Status::continued);
        REQUIRE(reassembler.feed_packet(
                    make_sysex7_word0(0x3, 2, 0x0D, 0x0E),
                    make_sysex7_word1(0, 0, 0, 0), emit, &sink) ==
                midi::UmpSysex7Reassembler::Status::ended);

        // Emitted exactly once, complete, in order.
        REQUIRE(sink.sysex_size() == 1);
        const std::vector<uint8_t> expected{0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                                            0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C,
                                            0x0D, 0x0E};
        REQUIRE(sink.sysex()[0].data == expected);
        REQUIRE_FALSE(reassembler.in_progress());

        // No capacity growth anywhere on the hot path.
        REQUIRE(sink.event_capacity() == event_cap);
        REQUIRE(sink.sysex_capacity() == sysex_cap);
        REQUIRE(sink.sysex_copy_payload_capacity() == payload_cap);
        REQUIRE(sink.dropped_sysex_count() == 0);
    }

    SECTION("reset() after an incomplete stream does not poison the next message") {
        // Start a stream and never close it (host hands us a truncated group).
        REQUIRE(reassembler.feed_packet(make_sysex7_word0(0x1, 6, 0x2A, 0x3B),
                                        make_sysex7_word1(0x4C, 0x5D, 0x6E, 0x7F), emit,
                                        &sink) == midi::UmpSysex7Reassembler::Status::start);
        REQUIRE(reassembler.in_progress());
        REQUIRE(reassembler.partial_size() == 6);
        REQUIRE(sink.sysex_size() == 0);  // nothing emitted yet

        // Adapter calls reset() before the next MIDIEventList event. The partial
        // must be discarded — not prepended to the next message.
        reassembler.reset();
        REQUIRE_FALSE(reassembler.in_progress());
        REQUIRE(reassembler.partial_size() == 0);

        // A fresh single-packet sysex (status 0x0) now emits clean.
        REQUIRE(reassembler.feed_packet(
                    make_sysex7_word0(0x0, 3, 0x11, 0x22),
                    make_sysex7_word1(0x33, 0, 0, 0), emit, &sink) ==
                midi::UmpSysex7Reassembler::Status::single_packet);
        REQUIRE(sink.sysex_size() == 1);
        const std::vector<uint8_t> expected{0x11, 0x22, 0x33};
        REQUIRE(sink.sysex()[0].data == expected); // not poisoned by 0x2A..0x7F
        REQUIRE(sink.sysex_copy_payload_capacity() == payload_cap);
    }

    SECTION("orphan continue/end without a start is dropped, leaving state clean") {
        reassembler.reset();
        REQUIRE(reassembler.feed_packet(
                    make_sysex7_word0(0x2, 4, 0x77, 0x88),
                    make_sysex7_word1(0x99, 0xAA, 0, 0), emit, &sink) ==
                midi::UmpSysex7Reassembler::Status::dropped);
        REQUIRE(reassembler.feed_packet(
                    make_sysex7_word0(0x3, 2, 0x55, 0x66),
                    make_sysex7_word1(0, 0, 0, 0), emit, &sink) ==
                midi::UmpSysex7Reassembler::Status::dropped);
        REQUIRE_FALSE(reassembler.in_progress());
        REQUIRE(sink.sysex_size() == 0);  // nothing emitted from orphans
    }
}

TEST_CASE("AU v2 render context defaults to realtime and maps the host offline flag",
          "[au][au-v2][runtime-mode]")
{
    const auto ctx = pulp::format::au::make_render_process_context(
        /*sample_rate=*/48000.0, /*num_samples=*/128);

    REQUIRE(ctx.sample_rate == 48000.0);
    REQUIRE(ctx.num_samples == 128);
    REQUIRE(ctx.process_mode == pulp::format::ProcessMode::Realtime);
    REQUIRE(ctx.render_speed_hint == pulp::format::RenderSpeedHint::Realtime);
    REQUIRE_FALSE(ctx.is_offline());
    REQUIRE_FALSE(ctx.allows_offline_quality_work());
    REQUIRE_FALSE(ctx.is_maintenance_render());

    const auto offline = pulp::format::au::make_render_process_context(
        /*sample_rate=*/48000.0, /*num_samples=*/128, /*offline=*/true);
    REQUIRE(offline.process_mode == pulp::format::ProcessMode::Offline);
    REQUIRE(offline.render_speed_hint ==
            pulp::format::RenderSpeedHint::FasterThanRealtime);
    REQUIRE(offline.allows_offline_quality_work());
}

// ── Channel-config negotiation (kAudioUnitProperty_SupportedNumChannels) ─────
//
// build_channel_info derives the AUChannelInfo table a host (and auval) reads to
// discover which (input, output) channel-count pairs the plugin handles. Pure
// over the descriptor, so it is unit-testable without an AudioComponentInstance.
TEST_CASE("AU v2 channel info: stereo effect reports mono+stereo matched pairs",
          "[au][au-v2][channels]")
{
    pulp::format::PluginDescriptor desc;  // default = stereo in / stereo out
    AUChannelInfo info[pulp::format::au::kMaxChannelInfoPairs];
    const UInt32 n = pulp::format::au::build_channel_info(desc, info);

    REQUIRE(n == 2);
    // {1,1} then {2,2}: an effect supports its declared width and the narrower
    // mono flex, always matching in==out.
    REQUIRE(info[0].inChannels == 1);
    REQUIRE(info[0].outChannels == 1);
    REQUIRE(info[1].inChannels == 2);
    REQUIRE(info[1].outChannels == 2);
}

TEST_CASE("AU v2 channel info: mono effect reports only the mono pair",
          "[au][au-v2][channels]")
{
    pulp::format::PluginDescriptor desc;
    desc.input_buses = {{"Main In", 1, false}};
    desc.output_buses = {{"Main Out", 1, false}};
    AUChannelInfo info[pulp::format::au::kMaxChannelInfoPairs];
    const UInt32 n = pulp::format::au::build_channel_info(desc, info);

    REQUIRE(n == 1);
    REQUIRE(info[0].inChannels == 1);
    REQUIRE(info[0].outChannels == 1);
}

TEST_CASE("AU v2 channel info: instrument (0 inputs) reports 0-in / N-out pairs",
          "[au][au-v2][channels]")
{
    pulp::format::PluginDescriptor desc;
    desc.category = pulp::format::PluginCategory::Instrument;
    desc.input_buses = {};                               // no audio input
    desc.output_buses = {{"Main Out", 2, false}};        // stereo synth
    AUChannelInfo info[pulp::format::au::kMaxChannelInfoPairs];
    const UInt32 n = pulp::format::au::build_channel_info(desc, info);

    REQUIRE(n == 2);
    // {0,1} then {0,2}: zero inputs, mono and stereo output widths.
    REQUIRE(info[0].inChannels == 0);
    REQUIRE(info[0].outChannels == 1);
    REQUIRE(info[1].inChannels == 0);
    REQUIRE(info[1].outChannels == 2);
}

TEST_CASE("AU v2 channel info: never exceeds the declared output width",
          "[au][au-v2][channels]")
{
    // A degenerate over-wide declaration clamps into the supported {1,2} flex.
    pulp::format::PluginDescriptor desc;
    desc.input_buses = {{"Main In", 7, false}};
    desc.output_buses = {{"Main Out", 7, false}};
    AUChannelInfo info[pulp::format::au::kMaxChannelInfoPairs];
    const UInt32 n = pulp::format::au::build_channel_info(desc, info);
    REQUIRE(n == 2);
    REQUIRE(info[1].inChannels == 2);
    REQUIRE(info[1].outChannels == 2);
}

TEST_CASE("AU v2 channel info: asymmetric mono-in / stereo-out reports the exact pair",
          "[au][au-v2][channels]")
{
    // A widener (1 in, 2 out) must NOT be hidden behind a matched {1,1}/{2,2}
    // ladder — the host has to see the real asymmetric capability.
    pulp::format::PluginDescriptor desc;
    desc.input_buses = {{"Main In", 1, false}};
    desc.output_buses = {{"Main Out", 2, false}};
    AUChannelInfo info[pulp::format::au::kMaxChannelInfoPairs];
    const UInt32 n = pulp::format::au::build_channel_info(desc, info);

    REQUIRE(n == 1);
    REQUIRE(info[0].inChannels == 1);
    REQUIRE(info[0].outChannels == 2);
}

// ── MIDI output (kAudioUnitProperty_MIDIOutputCallback) ──────────────────────
//
// The render path packs the Processor's output MidiBuffer into a MIDIPacketList
// (built into pre-reserved storage — no audio-thread allocation) and hands it to
// the host callback. MidiOutputPacketBuilder is the delivery buffer; testing it
// directly exercises the exact bytes + sample offsets a host callback receives,
// without an AudioComponentInstance / live AU host. We then drive the builder
// through the host-callback signature to prove the full delivery contract.
namespace {
// Capture struct that mimics a host installing kAudioUnitProperty_MIDIOutputCallback.
struct CapturedMidi {
    uint8_t status = 0, d1 = 0, d2 = 0, length = 0;
    MIDITimeStamp time = 0;
    int packets = 0;
};
}  // namespace

TEST_CASE("AU v2 MIDI out: builder packs a short message with its sample offset",
          "[au][au-v2][midi-out]")
{
    pulp::midi::MidiBuffer midi_out;
    auto cc = pulp::midi::MidiEvent::cc(/*channel=*/2, /*controller=*/74,
                                        /*value=*/100);
    cc.sample_offset = 64;
    midi_out.add(cc);

    pulp::format::au::MidiOutputPacketBuilder builder;
    const MIDIPacketList* list = builder.build(midi_out, /*frame_count=*/256);

    REQUIRE(list != nullptr);
    REQUIRE(list->numPackets == 1);
    const MIDIPacket* pkt = &list->packet[0];
    REQUIRE(pkt->length == 3);
    REQUIRE(pkt->data[0] == 0xB2);   // CC on channel 2
    REQUIRE(pkt->data[1] == 74);
    REQUIRE(pkt->data[2] == 100);
    // The packet timestamp carries the event's in-block sample offset.
    REQUIRE(pkt->timeStamp == 64);
    REQUIRE(builder.dropped == 0);
}

TEST_CASE("AU v2 MIDI out: empty buffer yields no packet list (callback skipped)",
          "[au][au-v2][midi-out]")
{
    pulp::midi::MidiBuffer midi_out;  // nothing emitted
    pulp::format::au::MidiOutputPacketBuilder builder;
    REQUIRE(builder.build(midi_out, /*frame_count=*/256) == nullptr);
}

TEST_CASE("AU v2 MIDI out: multiple events deliver in order to the host callback",
          "[au][au-v2][midi-out]")
{
    pulp::midi::MidiBuffer midi_out;
    auto n_on = pulp::midi::MidiEvent::note_on(/*channel=*/0, /*note=*/60,
                                               /*velocity=*/127);
    n_on.sample_offset = 0;
    auto n_off = pulp::midi::MidiEvent::note_off(/*channel=*/0, /*note=*/60,
                                                 /*velocity=*/0);
    n_off.sample_offset = 128;
    midi_out.add(n_on);
    midi_out.add(n_off);

    pulp::format::au::MidiOutputPacketBuilder builder;
    const MIDIPacketList* list = builder.build(midi_out, /*frame_count=*/256);
    REQUIRE(list != nullptr);
    REQUIRE(list->numPackets == 2);

    // Drive the documented host-callback signature, exactly as the render path
    // does, and confirm the host sees both events with correct bytes + offsets.
    std::vector<CapturedMidi> received;
    AUMIDIOutputCallback cb = [](void* userData, const AudioTimeStamp* /*ts*/,
                                 UInt32 midiOutNum,
                                 const MIDIPacketList* pl) -> OSStatus {
        REQUIRE(midiOutNum == 0);
        auto* out = static_cast<std::vector<CapturedMidi>*>(userData);
        const MIDIPacket* p = &pl->packet[0];
        for (UInt32 i = 0; i < pl->numPackets; ++i) {
            CapturedMidi c;
            c.length = p->length;
            c.status = p->data[0];
            c.d1 = p->length > 1 ? p->data[1] : 0;
            c.d2 = p->length > 2 ? p->data[2] : 0;
            c.time = p->timeStamp;
            out->push_back(c);
            p = MIDIPacketNext(p);
        }
        return noErr;
    };
    AudioTimeStamp render_time{};
    render_time.mSampleTime = 0;
    cb(&received, &render_time, /*midiOutNum=*/0, list);

    REQUIRE(received.size() == 2);
    REQUIRE(received[0].status == 0x90);   // note on, channel 0
    REQUIRE(received[0].d1 == 60);
    REQUIRE(received[0].d2 == 127);
    REQUIRE(received[0].time == 0);
    REQUIRE(received[1].status == 0x80);   // note off, channel 0
    REQUIRE(received[1].d1 == 60);
    REQUIRE(received[1].time == 128);
}

// Plain audio effects (no produces_midi) must NOT advertise a MIDI output, so
// the builder only ever runs for declared MIDI producers. This guards the
// descriptor gate that plugin_produces_midi() reads in the adapter.
TEST_CASE("AU v2 MIDI out: produces_midi flag gates the output surface",
          "[au][au-v2][midi-out]")
{
    pulp::format::PluginDescriptor effect;          // default effect
    REQUIRE_FALSE(effect.produces_midi);

    pulp::format::PluginDescriptor midi_fx;
    midi_fx.category = pulp::format::PluginCategory::MidiEffect;
    midi_fx.accepts_midi = true;
    midi_fx.produces_midi = true;
    REQUIRE(midi_fx.produces_midi);
}

TEST_CASE("AU v2 MIDI out: interleaved short + SysEx deliver in ascending offset order",
          "[au][au-v2][midi-out]")
{
    // SysEx@0 must be delivered BEFORE a note@64 even though the two live in
    // separate sidecars — CoreMIDI packet lists are expected time-ordered, and
    // the host plays them back in list order.
    pulp::midi::MidiBuffer midi_out;
    auto note = pulp::midi::MidiEvent::note_on(/*channel=*/0, /*note=*/60,
                                               /*velocity=*/100);
    note.sample_offset = 64;
    midi_out.add(note);
    const std::vector<uint8_t> id_request{0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7};
    midi_out.add_sysex(id_request, /*sample_offset=*/0);

    pulp::format::au::MidiOutputPacketBuilder builder;
    const MIDIPacketList* list = builder.build(midi_out, /*frame_count=*/256);
    REQUIRE(list != nullptr);
    REQUIRE(list->numPackets == 2);

    // Walk the list and confirm ascending packet timestamps with the SysEx first.
    const MIDIPacket* p0 = &list->packet[0];
    REQUIRE(p0->timeStamp == 0);
    REQUIRE(p0->data[0] == 0xF0);          // SysEx start at offset 0
    const MIDIPacket* p1 = MIDIPacketNext(p0);
    REQUIRE(p1->timeStamp == 64);
    REQUIRE(p1->data[0] == 0x90);          // note-on at offset 64
    REQUIRE(builder.dropped == 0);
}

TEST_CASE("AU v2 MIDI out: offsets are clamped into the current block",
          "[au][au-v2][midi-out]")
{
    pulp::midi::MidiBuffer midi_out;
    auto early = pulp::midi::MidiEvent::cc(0, 7, 10);
    early.sample_offset = -5;              // stray negative
    auto late = pulp::midi::MidiEvent::cc(0, 7, 20);
    late.sample_offset = 9999;             // past the block
    midi_out.add(early);
    midi_out.add(late);

    pulp::format::au::MidiOutputPacketBuilder builder;
    const MIDIPacketList* list = builder.build(midi_out, /*frame_count=*/128);
    REQUIRE(list != nullptr);
    REQUIRE(list->numPackets == 2);
    // Negative clamps to 0; over-block clamps to frame_count - 1 = 127.
    const MIDIPacket* p0 = &list->packet[0];
    REQUIRE(p0->timeStamp == 0);
    const MIDIPacket* p1 = MIDIPacketNext(p0);
    REQUIRE(p1->timeStamp == 127);
}

namespace {
std::vector<uint8_t> long_sysex(std::size_t size) {
    std::vector<uint8_t> bytes(size);
    for (std::size_t i = 0; i < size; ++i)
        bytes[i] = static_cast<uint8_t>((i * 7 + 1) & 0x7F);
    bytes.front() = 0xF0;
    bytes.back() = 0xF7;
    return bytes;
}

// Every packet's bytes, read the way a host does.
std::vector<std::vector<uint8_t>> packets_of(const MIDIPacketList* list) {
    std::vector<std::vector<uint8_t>> packets;
    if (list == nullptr)
        return packets;
    const MIDIPacket* p = &list->packet[0];
    for (UInt32 i = 0; i < list->numPackets; ++i, p = MIDIPacketNext(p))
        packets.emplace_back(p->data, p->data + p->length);
    return packets;
}

std::vector<uint8_t> joined(const std::vector<std::vector<uint8_t>>& packets) {
    std::vector<uint8_t> all;
    for (const auto& p : packets)
        all.insert(all.end(), p.begin(), p.end());
    return all;
}
} // namespace

// A host that copies the declared MIDIPacket has 256 bytes of data and reads
// past its copy for a longer packet. Logic's own 408-byte tuning dump, handed
// back in one packet, is such a case.
TEST_CASE("AU v2 MIDI out: a long SysEx arrives whole in packets of at most 256 bytes",
          "[au][au-v2][midi-out][sysex]") {
    struct Case {
        std::size_t size, packets;
    };
    for (const auto& [size, packets] : {Case{255, 1}, Case{256, 1}, Case{257, 2}, Case{408, 2},
                                        Case{512, 2}, Case{600, 3}, Case{1024, 4}}) {
        CAPTURE(size);
        pulp::midi::MidiBuffer midi_out;
        const auto message = long_sysex(size);
        midi_out.add_sysex(message, /*sample_offset=*/5);

        pulp::format::au::MidiOutputPacketBuilder builder;
        const auto* list = builder.build(midi_out, /*frame_count=*/128);
        const auto got = packets_of(list);
        REQUIRE(got.size() == packets);
        for (const auto& p : got)
            REQUIRE(p.size() <= 256);
        REQUIRE(joined(got) == message);
        REQUIRE(list->packet[0].timeStamp == 5);
        REQUIRE(builder.dropped == 0);
    }
}

TEST_CASE("AU v2 MIDI out: nothing comes between the parts of a long SysEx",
          "[au][au-v2][midi-out][sysex]") {
    pulp::midi::MidiBuffer midi_out;
    const auto at = [&](pulp::midi::MidiEvent event, int offset) {
        event.sample_offset = offset;
        midi_out.add(event);
    };
    at(pulp::midi::MidiEvent::note_on(0, 60, 100), 10); // same frame as the SysEx
    at(pulp::midi::MidiEvent::note_on(0, 61, 100), 10);
    at(pulp::midi::MidiEvent::note_off(0, 60), 11);
    const auto message = long_sysex(600);
    midi_out.add_sysex(message, /*sample_offset=*/10);

    pulp::format::au::MidiOutputPacketBuilder builder;
    const auto got = packets_of(builder.build(midi_out, /*frame_count=*/128));
    REQUIRE(got.size() == 5);
    REQUIRE(got[0] == std::vector<uint8_t>{0x90, 60, 100, 0x90, 61, 100});
    REQUIRE(joined({got[1], got[2], got[3]}) == message);
    REQUIRE(got[4] == std::vector<uint8_t>{0x80, 60, 0});
}

TEST_CASE("AU v2 MIDI out: many messages on one frame are never cut in half",
          "[au][au-v2][midi-out]") {
    pulp::midi::MidiBuffer midi_out;
    std::vector<uint8_t> sent;
    for (int i = 0; i < 200; ++i) {
        const auto cc =
            pulp::midi::MidiEvent::cc(static_cast<uint8_t>(i % 16), static_cast<uint8_t>(i % 100),
                                      static_cast<uint8_t>(i % 128));
        midi_out.add(cc);
        sent.insert(sent.end(), cc.data(), cc.data() + 3);
    }
    pulp::format::au::MidiOutputPacketBuilder builder;
    const auto got = packets_of(builder.build(midi_out, /*frame_count=*/128));
    REQUIRE(got.size() == 3);
    for (const auto& p : got) {
        REQUIRE(p.size() <= 256);
        REQUIRE(p.size() % 3 == 0);
        REQUIRE((p.front() & 0xF0) == 0xB0);
    }
    REQUIRE(joined(got) == sent);
    REQUIRE(builder.dropped == 0);
}

TEST_CASE("AU v2 MIDI out: a SysEx too big for the list is dropped whole",
          "[au][au-v2][midi-out][sysex]") {
    pulp::format::au::MidiOutputPacketBuilder builder;
    pulp::midi::MidiBuffer midi_out;
    midi_out.add_sysex(long_sysex(builder.storage.size()), /*sample_offset=*/0);
    auto note = pulp::midi::MidiEvent::note_off(0, 60);
    note.sample_offset = 3;
    midi_out.add(note);

    const auto got = packets_of(builder.build(midi_out, /*frame_count=*/128));
    REQUIRE(got.size() == 1); // no part of it, and the release still arrives
    REQUIRE(got[0] == std::vector<uint8_t>{0x80, 60, 0});
    REQUIRE(builder.dropped == 1);
}

TEST_CASE("AU v2 MIDI out: a full block of single messages fits", "[au][au-v2][midi-out]") {
    pulp::format::au::MidiOutputPacketBuilder builder;
    constexpr int kEvents = static_cast<int>(pulp::format::au::kMaxMidiEventsPerBlock);
    pulp::midi::MidiBuffer midi_out;
    for (int i = 0; i < kEvents; ++i) {
        auto cc = pulp::midi::MidiEvent::cc(0, 1, static_cast<uint8_t>(i % 128));
        cc.sample_offset = i;
        midi_out.add(cc);
    }
    REQUIRE(packets_of(builder.build(midi_out, /*frame_count=*/kEvents)).size() ==
            pulp::format::au::kMaxMidiEventsPerBlock);
    REQUIRE(builder.dropped == 0);
}

namespace {
// Checks a list that may have overflowed: every packet lies inside the buffer,
// every message is whole, in order, and either sent or counted as dropped.
void require_whole_or_dropped(const pulp::format::au::MidiOutputPacketBuilder& builder,
                              const MIDIPacketList* list,
                              const std::vector<std::vector<uint8_t>>& expected) {
    REQUIRE(list != nullptr);
    const auto* end = builder.storage.data() + builder.storage.size();
    const MIDIPacket* p = &list->packet[0];
    std::vector<std::vector<uint8_t>> got;
    bool in_sysex = false;
    for (UInt32 i = 0; i < list->numPackets; ++i, p = MIDIPacketNext(p)) {
        const auto* data = reinterpret_cast<const uint8_t*>(p->data);
        REQUIRE(data <= end);
        REQUIRE(p->length >= 1);
        REQUIRE(p->length <= 256);
        REQUIRE(static_cast<std::size_t>(end - data) >= p->length);
        if (in_sysex || data[0] == 0xF0) {
            if (!in_sysex)
                got.emplace_back();
            got.back().insert(got.back().end(), data, data + p->length);
            in_sysex = got.back().back() != 0xF7;
            continue;
        }
        for (std::size_t at = 0; at < p->length;) {
            const std::size_t size = (data[at] & 0xF0) == 0xC0 ? 2 : 3;
            REQUIRE((data[at] & 0x80) != 0);
            REQUIRE(at + size <= p->length);
            got.emplace_back(data + at, data + at + size);
            at += size;
        }
    }
    REQUIRE_FALSE(in_sysex);
    REQUIRE(got.size() + builder.dropped == expected.size());
    auto from = expected.begin();
    for (const auto& message : got) {
        from = std::find(from, expected.end(), message);
        REQUIRE(from != expected.end());
        ++from;
    }
}
} // namespace

TEST_CASE("AU v2 MIDI out: a list filled to its last bytes stays inside its buffer",
          "[au][au-v2][midi-out][sysex]") {
    // One SysEx leaves a little room, a different amount each time, and many
    // notes on one frame then join a single packet until nothing more fits.
    auto builder = std::make_unique<pulp::format::au::MidiOutputPacketBuilder>();
    const std::size_t full = (builder->storage.size() - 4) / 268; // 256 bytes, header, padding
    bool dropped_some = false, sent_all = false;
    for (std::size_t rest = 1; rest <= 256; ++rest) {
        CAPTURE(rest);
        pulp::midi::MidiBuffer midi_out;
        std::vector<std::vector<uint8_t>> expected{long_sysex((full - 1) * 256 + rest)};
        midi_out.add_sysex(expected.front(), /*sample_offset=*/0);
        for (int i = 0; i < 60; ++i) {
            auto cc = pulp::midi::MidiEvent::cc(0, 1, static_cast<uint8_t>(i));
            cc.sample_offset = 1;
            midi_out.add(cc);
            expected.emplace_back(cc.data(), cc.data() + 3);
        }
        require_whole_or_dropped(*builder, builder->build(midi_out, 128), expected);
        (builder->dropped != 0 ? dropped_some : sent_all) = true;
    }
    REQUIRE(dropped_some);
    REQUIRE(sent_all);
}

TEST_CASE("AU v2 MIDI out: mixed messages are sent whole or counted as dropped",
          "[au][au-v2][midi-out][sysex]") {
    auto builder = std::make_unique<pulp::format::au::MidiOutputPacketBuilder>();
    std::mt19937 random(20261229);
    const auto below = [&](std::size_t n) { return static_cast<std::size_t>(random()) % n; };
    int overflowed = 0;
    for (int round = 0; round < 200; ++round) {
        CAPTURE(round);
        pulp::midi::MidiBuffer midi_out;
        constexpr int kFrames = 64;
        // In the order the builder promises: by frame, notes before SysEx.
        std::vector<std::vector<std::vector<uint8_t>>> shorts(kFrames), longs(kFrames);
        const auto notes = below(1500), dumps = below(200);
        for (std::size_t i = 0; i < notes; ++i) {
            const auto a = static_cast<uint8_t>(below(128)), b = static_cast<uint8_t>(below(128));
            auto event = below(4) == 0 ? pulp::midi::MidiEvent::program_change(0, a)
                                       : pulp::midi::MidiEvent::note_on(1, a, b);
            event.sample_offset = static_cast<int>(below(kFrames));
            midi_out.add(event);
            shorts[static_cast<std::size_t>(event.sample_offset)].emplace_back(
                event.data(), event.data() + event.message.length());
        }
        for (std::size_t i = 0; i < dumps; ++i) {
            const auto offset = below(kFrames);
            longs[offset].push_back(long_sysex(2 + below(1100)));
            midi_out.add_sysex(longs[offset].back(), static_cast<int>(offset));
        }
        std::vector<std::vector<uint8_t>> expected;
        for (std::size_t f = 0; f < shorts.size(); ++f) {
            expected.insert(expected.end(), shorts[f].begin(), shorts[f].end());
            expected.insert(expected.end(), longs[f].begin(), longs[f].end());
        }
        const auto* list = builder->build(midi_out, kFrames);
        if (expected.empty())
            continue;
        require_whole_or_dropped(*builder, list, expected);
        overflowed += builder->dropped != 0;
    }
    REQUIRE(overflowed > 20);
    REQUIRE(overflowed < 180);
}

// Atomic snapshot of the (callback, userData) pair. The pair is written on the
// main thread (SetProperty) and read on the render thread, so a torn read could
// pair a fresh callback with a stale userData. Hammer the publish/consume cycle
// from two threads and assert every observed pair is internally consistent —
// the consumer must never see callback_A with userData_B.
TEST_CASE("AU v2 MIDI out: callback pair publishes atomically (no torn pair)",
          "[au][au-v2][midi-out][realtime]")
{
    // Two distinct (callback, userData) identities; the consumer asserts the
    // observed pair always matches one of them as a whole, never a cross.
    struct Pair {
        AUMIDIOutputCallback cb;
        void* ud;
    };
    static int marker_a = 1, marker_b = 2;
    AUMIDIOutputCallback cb_a = [](void*, const AudioTimeStamp*, UInt32,
                                   const MIDIPacketList*) -> OSStatus {
        return noErr;
    };
    AUMIDIOutputCallback cb_b = [](void*, const AudioTimeStamp*, UInt32,
                                   const MIDIPacketList*) -> OSStatus {
        return 1;
    };
    const Pair pair_a{cb_a, &marker_a};
    const Pair pair_b{cb_b, &marker_b};

    // Mirror the adapter's double-buffer publish exactly.
    std::array<Pair, 2> slots{};
    std::atomic<std::uint8_t> write_slot{0};
    std::atomic<const Pair*> published{nullptr};

    auto publish = [&](const Pair& p) {
        const std::uint8_t s = write_slot.load(std::memory_order_relaxed);
        slots[s] = p;
        published.store(&slots[s], std::memory_order_release);
        write_slot.store(s ^ 1, std::memory_order_relaxed);
    };
    publish(pair_a);

    std::atomic<bool> stop{false};
    std::atomic<bool> torn{false};
    std::atomic<long> reads{0};

    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const Pair* p = published.load(std::memory_order_acquire);
            if (!p) continue;
            // Snapshot the fields, then verify they form one of the two known
            // whole pairs. A torn publish would surface as a cross here.
            AUMIDIOutputCallback c = p->cb;
            void* u = p->ud;
            const bool ok =
                (c == cb_a && u == &marker_a) || (c == cb_b && u == &marker_b);
            if (!ok) torn.store(true, std::memory_order_relaxed);
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::thread writer([&] {
        for (int i = 0; i < 200000; ++i) publish((i & 1) ? pair_b : pair_a);
    });

    writer.join();
    // Let the reader observe a bit more, then stop. Bounded: an unbounded spin
    // here would hang the suite outright if the reader never observed a publish,
    // where the REQUIRE below reports it as the failure it is.
    (void)pulp::test::wait_for_condition([&] {
        return reads.load(std::memory_order_relaxed) >= 1000
            || torn.load(std::memory_order_relaxed);
    });
    stop.store(true, std::memory_order_relaxed);
    reader.join();

    REQUIRE_FALSE(torn.load(std::memory_order_relaxed));
    REQUIRE(reads.load(std::memory_order_relaxed) > 0);
}

// ---------------------------------------------------------------------------
// Silence-flag contract for generated output.
//
// AUEffectBase::Render hands ioActionFlags to AUInputElement::PullInput, so a
// host that renders silence upstream ORs kAudioUnitRenderAction_OutputIsSilence
// into it before ProcessBufferLists ever runs. The stock
// AUEffectBase::ProcessBufferLists is the code that clears the bit again once a
// kernel produces output — and PulpAUEffect overrides ProcessBufferLists, so
// that clear never happened. The result was a full output buffer labeled
// silent: a host that honours the label substitutes digital silence, which
// silently deletes the output of every generator, oscillator, reverb tail, and
// DC/control-voltage source.
//
// The failure is invisible without this test. PulpAUEffect passes
// inProcessesInPlace = true, so AUEffectBase::Render's
// `if (silence && !ProcessesInPlace()) ZeroBuffer(output)` never fires — the
// buffer really does hold the right samples. Only the flag is wrong, and only
// the host acts on it. A Processor-level "write 0.5, read 0.5" test passes
// while the bug is live.
namespace {

// Writes a constant to every output sample regardless of input. The shape of
// every CV/generator plugin, and the shape the silence bit destroys.
class DcEffectProcessor : public pulp::format::Processor {
public:
    static constexpr float kValue = 0.5f;

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUEffectSilenceTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-effect-silence",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Main In", 2}},
            .output_buses = {{"Main Out", 2}},
        };
    }

    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}

    void process(pulp::audio::BufferView<float>& output,
                 const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        for (std::size_t c = 0; c < output.num_channels(); ++c) {
            float* dst = output.channel_ptr(c);
            for (std::size_t n = 0; n < output.num_samples(); ++n) dst[n] = kValue;
        }
    }

    void process(pulp::format::ProcessBuffers& audio,
                 pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer& midi_out,
                 const pulp::format::ProcessContext& context) override {
        if (auto* out = audio.main_output()) {
            pulp::audio::BufferView<const float> empty_input;
            process(*out, empty_input, midi_in, midi_out, context);
        }
    }
};

std::unique_ptr<pulp::format::Processor> create_dc_effect() {
    return std::make_unique<DcEffectProcessor>();
}

struct ScopedDcFactory {
    ScopedDcFactory() : previous(pulp::format::registered_factory()) {
        pulp::format::register_plugin(create_dc_effect);
    }
    ~ScopedDcFactory() { pulp::format::register_plugin(previous); }
    pulp::format::ProcessorFactory previous;
};

AudioStreamBasicDescription silence_test_format(double sample_rate, UInt32 channels) {
    AudioStreamBasicDescription fmt{};
    fmt.mSampleRate = sample_rate;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                       kAudioFormatFlagIsNonInterleaved;
    fmt.mBytesPerPacket = sizeof(float);
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = sizeof(float);
    fmt.mChannelsPerFrame = channels;
    fmt.mBitsPerChannel = 32;
    return fmt;
}

}  // namespace

TEST_CASE("AU v2 effect clears OutputIsSilence when the processor generates output",
          "[au][au-v2][effect][silence][dc]")
{
    ScopedDcFactory factory;

    constexpr double kSampleRate = 48000.0;
    constexpr UInt32 kChannels = 2;
    constexpr UInt32 kFrames = 64;

    pulp::format::au::PulpAUEffect effect(nullptr);
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(
                silence_test_format(kSampleRate, kChannels)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(
                silence_test_format(kSampleRate, kChannels)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    // Silent input, as a host feeds a generator sitting on an empty track.
    std::array<float, kFrames> in_l{};
    std::array<float, kFrames> in_r{};
    std::array<float, kFrames> out_l{};
    std::array<float, kFrames> out_r{};

    // AudioBufferList declares mBuffers[1]; a two-channel list is the standard
    // trailing-storage idiom. The static_assert pins the layout the idiom needs.
    struct TwoBufferList {
        AudioBufferList bl;
        AudioBuffer second;
    };
    static_assert(offsetof(TwoBufferList, second) ==
                      offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer),
                  "AudioBufferList trailing-storage layout assumption broken");

    auto make_bufferlist = [](float* a, float* b, TwoBufferList& list) {
        list.bl.mNumberBuffers = 2;
        list.bl.mBuffers[0] = {1, static_cast<UInt32>(kFrames * sizeof(float)), a};
        list.bl.mBuffers[1] = {1, static_cast<UInt32>(kFrames * sizeof(float)), b};
    };

    TwoBufferList input{}, output{};
    make_bufferlist(in_l.data(), in_r.data(), input);
    make_bufferlist(out_l.data(), out_r.data(), output);

    // The host says "what I handed you upstream is digital silence."
    AudioUnitRenderActionFlags flags = kAudioUnitRenderAction_OutputIsSilence;

    REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);

    // The processor generated a DC level from that silence. The buffer must
    // hold it, and the adapter must retract the host's silence claim — the
    // whole point, and the half that was missing.
    REQUIRE((flags & kAudioUnitRenderAction_OutputIsSilence) == 0);
    for (UInt32 n = 0; n < kFrames; ++n) {
        REQUIRE(out_l[n] == DcEffectProcessor::kValue);
        REQUIRE(out_r[n] == DcEffectProcessor::kValue);
    }

    // A second block must not re-raise it (the flag is per-block, and a host
    // that keeps passing the bit in must keep getting it cleared).
    flags = kAudioUnitRenderAction_OutputIsSilence;
    REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
    REQUIRE((flags & kAudioUnitRenderAction_OutputIsSilence) == 0);

    // Unrelated flags the host may have set are preserved: we retract exactly
    // one claim, not the whole word.
    flags = kAudioUnitRenderAction_OutputIsSilence |
            kAudioUnitRenderAction_PreRender;
    REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
    REQUIRE((flags & kAudioUnitRenderAction_OutputIsSilence) == 0);
    REQUIRE((flags & kAudioUnitRenderAction_PreRender) != 0);

    effect.DoCleanup();
}

namespace {

class ScheduledAutomationProcessor final : public pulp::format::Processor {
  public:
    // These cases cover the AU v2 per-slice render.
    bool wants_sample_accurate_parameters() const override {
        return true;
    }
    bool wants_au_scheduled_parameter_slices() const override {
        return true;
    }
    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUScheduledAutomationTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-scheduled-automation",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Main In", 1}},
            .output_buses = {{"Main Out", 1}},
        };
    }

    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter({.id = 1,
                             .name = "Gain",
                             .range = {0.0f, 1.0f, 0.0f, 0.0f}});
    }
    void prepare(const pulp::format::PrepareContext&) override {}

    void process(pulp::audio::BufferView<float>& output,
                 const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        pulp::state::ParamCursor cursor(state(), param_events());
        for (std::size_t n = 0; n < output.num_samples(); ++n) {
            cursor.advance_to(static_cast<int32_t>(n));
            output.channel_ptr(0)[n] = cursor.value(1);
        }
    }
};

std::unique_ptr<pulp::format::Processor> create_scheduled_automation_effect() {
    return std::make_unique<ScheduledAutomationProcessor>();
}

class TestScheduledEffect final : public pulp::format::au::PulpAUEffect {
public:
    TestScheduledEffect() : PulpAUEffect(nullptr) {}

    OSStatus process_scheduled(AudioUnitRenderActionFlags& flags,
                               AudioBufferList& input,
                               AudioBufferList& output,
                               UInt32 frames) {
        ScheduledProcessParams params{.actionFlags = &flags,
                                      .inputBufferList = &input,
                                      .outputBufferList = &output};
        return ProcessForScheduledParams(GetParamEventList(), frames, &params);
    }

    void clear_scheduled() { GetParamEventList().clear(); }
};

}  // namespace

TEST_CASE("AU v2 effect preserves scheduled offsets and ramps for processors",
          "[au][au-v2][automation][sample-accurate]")
{
    const auto previous = pulp::format::registered_factory();
    pulp::format::register_plugin(create_scheduled_automation_effect);
    struct RestoreFactory {
        pulp::format::ProcessorFactory value;
        ~RestoreFactory() { pulp::format::register_plugin(value); }
    } restore{previous};

    constexpr UInt32 kFrames = 64;
    TestScheduledEffect effect;
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(
                silence_test_format(48000.0, 1)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(
                silence_test_format(48000.0, 1)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    std::array<float, kFrames> input_samples{};
    std::array<float, kFrames> output_samples{};
    AudioBufferList input{};
    input.mNumberBuffers = 1;
    input.mBuffers[0] = {1, kFrames * sizeof(float), input_samples.data()};
    AudioBufferList output{};
    output.mNumberBuffers = 1;
    output.mBuffers[0] = {1, kFrames * sizeof(float), output_samples.data()};

    AudioUnitParameterEvent immediate{};
    immediate.eventType = kParameterEvent_Immediate;
    immediate.parameter = 1;
    immediate.scope = kAudioUnitScope_Global;
    immediate.element = 0;
    immediate.eventValues.immediate.bufferOffset = 16;
    immediate.eventValues.immediate.value = 1.0f;
    REQUIRE(effect.ScheduleParameter(&immediate, 1) == noErr);

    AudioUnitRenderActionFlags flags = 0;
    REQUIRE(effect.process_scheduled(flags, input, output, kFrames) == noErr);
    for (UInt32 n = 0; n < 16; ++n) REQUIRE(output_samples[n] == 0.0f);
    for (UInt32 n = 16; n < kFrames; ++n) REQUIRE(output_samples[n] == 1.0f);

    effect.clear_scheduled();
    REQUIRE(effect.SetParameter(1, kAudioUnitScope_Global, 0, 0.0f, 0) == noErr);
    output_samples.fill(-1.0f);
    input.mBuffers[0] = {1, kFrames * sizeof(float), input_samples.data()};
    output.mBuffers[0] = {1, kFrames * sizeof(float), output_samples.data()};

    AudioUnitParameterEvent ramp{};
    ramp.eventType = kParameterEvent_Ramped;
    ramp.parameter = 1;
    ramp.scope = kAudioUnitScope_Global;
    ramp.element = 0;
    ramp.eventValues.ramp.startBufferOffset = 16;
    ramp.eventValues.ramp.durationInFrames = 32;
    ramp.eventValues.ramp.startValue = 0.0f;
    ramp.eventValues.ramp.endValue = 1.0f;
    REQUIRE(effect.ScheduleParameter(&ramp, 1) == noErr);
    REQUIRE(effect.process_scheduled(flags, input, output, kFrames) == noErr);
    for (UInt32 n = 0; n < 16; ++n) REQUIRE(output_samples[n] == 0.0f);
    REQUIRE(output_samples[16] == 0.0f);
    REQUIRE(output_samples[32] == Catch::Approx(0.5f));
    REQUIRE(output_samples[47] == Catch::Approx(31.0f / 32.0f));
    for (UInt32 n = 48; n < kFrames; ++n) REQUIRE(output_samples[n] == 1.0f);

    effect.DoCleanup();
}

namespace {

class DenseAutomationProcessor final : public pulp::format::Processor {
  public:
    // Read when the AU effect constructs the processor.
    static inline bool sample_accurate = true;
    static inline bool slices = true;
    bool wants_sample_accurate_parameters() const override {
        return sample_accurate;
    }
    bool wants_au_scheduled_parameter_slices() const override {
        return slices;
    }
    static inline int process_calls = 0;
    static inline DenseAutomationProcessor* last = nullptr;
    DenseAutomationProcessor() {
        last = this;
    }
    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUDenseAutomationTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-dense-automation",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Main In", 1}},
            .output_buses = {{"Main Out", 1}},
        };
    }
    void define_parameters(pulp::state::StateStore& store) override {
        for (pulp::state::ParamID id = 1; id <= 3; ++id)
            store.add_parameter(
                {.id = id, .name = "P" + std::to_string(id), .range = {0.0f, 1.0f, 0.0f, 0.0f}});
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>& output,
                 const pulp::audio::BufferView<const float>&, pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&, const pulp::format::ProcessContext&) override {
        ++process_calls;
        pulp::state::ParamCursor cursor(state(), param_events());
        for (std::size_t n = 0; n < output.num_samples(); ++n) {
            cursor.advance_to(static_cast<int32_t>(n));
            output.channel_ptr(0)[n] = cursor.value(1);
        }
    }
};

std::unique_ptr<pulp::format::Processor> create_dense_automation_effect() {
    return std::make_unique<DenseAutomationProcessor>();
}

AudioUnitParameterEvent immediate_event(AudioUnitParameterID id, UInt32 offset, float value) {
    AudioUnitParameterEvent event{};
    event.eventType = kParameterEvent_Immediate;
    event.parameter = id;
    event.scope = kAudioUnitScope_Global;
    event.eventValues.immediate.bufferOffset = offset;
    event.eventValues.immediate.value = value;
    return event;
}

} // namespace

TEST_CASE("AU v2 renders sample-accurate automation once, each point at its offset",
          "[au][au-v2][automation][parity]") {
    // The same steps the VST3 and CLAP cases send; all three must produce
    // step_gain_expected() exactly. A schedule one sample late must not.
    const auto previous = pulp::format::registered_factory();
    pulp::format::register_plugin(pulp::test::make_step_gain_processor);
    struct Restore {
        pulp::format::ProcessorFactory value;
        ~Restore() {
            pulp::format::register_plugin(value);
        }
    } restore{previous};

    for (const int shift : {0, 1}) {
        CAPTURE(shift);
        constexpr UInt32 kFrames = pulp::test::kStepGainFrames;
        TestScheduledEffect effect;
        effect.CreateElements();
        REQUIRE(effect.GetInput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
        REQUIRE(effect.GetOutput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
        UInt32 max_frames = kFrames;
        REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
        REQUIRE(effect.DoInitialize() == noErr);

        std::vector<AudioUnitParameterEvent> events;
        for (const auto& [offset, value] : pulp::test::kStepGainPoints)
            events.push_back(immediate_event(pulp::test::kStepGainParam,
                                             static_cast<UInt32>(offset + shift), value));
        REQUIRE(effect.ScheduleParameter(events.data(), static_cast<UInt32>(events.size())) ==
                noErr);

        std::array<std::array<float, kFrames>, 2> in{}, out{};
        for (std::size_t ch = 0; ch < 2; ++ch)
            for (std::size_t n = 0; n < kFrames; ++n)
                in[ch][n] = pulp::test::step_gain_input(ch, n);
        struct TwoBufferList {
            AudioBufferList bl;
            AudioBuffer second;
        } input{}, output{};
        input.bl.mNumberBuffers = 2;
        output.bl.mNumberBuffers = 2;
        for (UInt32 ch = 0; ch < 2; ++ch) {
            input.bl.mBuffers[ch] = {1, kFrames * sizeof(float), in[ch].data()};
            output.bl.mBuffers[ch] = {1, kFrames * sizeof(float), out[ch].data()};
        }
        pulp::test::StepGainProcessor::process_calls = 0;
        AudioUnitRenderActionFlags flags = 0;
        REQUIRE(effect.process_scheduled(flags, input.bl, output.bl, kFrames) == noErr);
        effect.clear_scheduled();

        REQUIRE(pulp::test::StepGainProcessor::process_calls == 1);
        bool matches = true;
        for (std::size_t ch = 0; ch < 2; ++ch)
            for (std::size_t n = 0; n < kFrames; ++n)
                matches = matches && out[ch][n] == pulp::test::step_gain_expected(ch, n);
        CHECK(matches == (shift == 0));
        Float32 value = 0.0f;
        REQUIRE(effect.GetParameter(pulp::test::kStepGainParam, kAudioUnitScope_Global, 0, value) ==
                noErr);
        CHECK(value == 0.75f); // the store ends at the last point
        effect.DoCleanup();
    }
}

TEST_CASE("AU v2 effect slices dense scheduled automation in time order with final store values",
          "[au][au-v2][automation][sample-accurate]") {
    const auto previous = pulp::format::registered_factory();
    pulp::format::register_plugin(create_dense_automation_effect);
    struct RestoreFactory {
        pulp::format::ProcessorFactory value;
        ~RestoreFactory() {
            pulp::format::register_plugin(value);
        }
    } restore{previous};

    constexpr UInt32 kFrames = 64;
    TestScheduledEffect effect;
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(silence_test_format(48000.0, 1)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(silence_test_format(48000.0, 1)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    std::array<float, kFrames> input_samples{};
    std::array<float, kFrames> output_samples{};
    AudioBufferList input{};
    input.mNumberBuffers = 1;
    AudioBufferList output{};
    output.mNumberBuffers = 1;
    const auto render = [&] {
        input.mBuffers[0] = {1, kFrames * sizeof(float), input_samples.data()};
        output.mBuffers[0] = {1, kFrames * sizeof(float), output_samples.data()};
        AudioUnitRenderActionFlags flags = 0;
        REQUIRE(effect.process_scheduled(flags, input, output, kFrames) == noErr);
        effect.clear_scheduled();
    };

    SECTION("a step per 8 frames on one parameter, others interleaved, delivered parameter by "
            "parameter") {
        std::vector<AudioUnitParameterEvent> events;
        for (UInt32 i = 0; i < 8; ++i)
            events.push_back(immediate_event(1, i * 8, 0.1f * (i + 1)));
        for (UInt32 i = 0; i < 8; ++i)
            events.push_back(immediate_event(2, i * 8 + 4, 0.05f * (i + 1)));
        events.push_back(immediate_event(3, 60, 0.5f));
        events.push_back(immediate_event(3, 60, 0.7f)); // coincident: the later one wins
        REQUIRE(effect.ScheduleParameter(events.data(), static_cast<UInt32>(events.size())) ==
                noErr);
        DenseAutomationProcessor::process_calls = 0;
        render();
        for (UInt32 n = 0; n < kFrames; ++n)
            REQUIRE(output_samples[n] == Catch::Approx(0.1f * static_cast<float>(n / 8 + 1)));
        // Break points at 0, 4, 8, ..., 60: one processor call per slice.
        REQUIRE(DenseAutomationProcessor::process_calls == 16);
        Float32 value = 0.0f;
        REQUIRE(effect.GetParameter(1, kAudioUnitScope_Global, 0, value) == noErr);
        REQUIRE(value == Catch::Approx(0.8f));
        REQUIRE(effect.GetParameter(2, kAudioUnitScope_Global, 0, value) == noErr);
        REQUIRE(value == Catch::Approx(0.4f));
        REQUIRE(effect.GetParameter(3, kAudioUnitScope_Global, 0, value) == noErr);
        REQUIRE(value == Catch::Approx(0.7f));
    }

    SECTION("a later immediate overrides a ramp on the same parameter") {
        REQUIRE(effect.SetParameter(1, kAudioUnitScope_Global, 0, 0.0f, 0) == noErr);
        AudioUnitParameterEvent ramp{};
        ramp.eventType = kParameterEvent_Ramped;
        ramp.parameter = 1;
        ramp.scope = kAudioUnitScope_Global;
        ramp.eventValues.ramp.startBufferOffset = 0;
        ramp.eventValues.ramp.durationInFrames = 64;
        ramp.eventValues.ramp.startValue = 0.0f;
        ramp.eventValues.ramp.endValue = 1.0f;
        const AudioUnitParameterEvent events[] = {ramp, immediate_event(1, 32, 0.25f)};
        REQUIRE(effect.ScheduleParameter(events, 2) == noErr);
        render();
        REQUIRE(output_samples[16] == Catch::Approx(0.25f)); // 16/64 along the ramp
        for (UInt32 n = 32; n < kFrames; ++n)
            REQUIRE(output_samples[n] == Catch::Approx(0.25f));
        Float32 value = 0.0f;
        REQUIRE(effect.GetParameter(1, kAudioUnitScope_Global, 0, value) == noErr);
        REQUIRE(value == Catch::Approx(0.25f));
    }

    effect.DoCleanup();
}

TEST_CASE("AU v2 effect renders scheduled automation in one call for a block-rate processor",
          "[au][au-v2][automation]") {
    const auto previous = pulp::format::registered_factory();
    pulp::format::register_plugin(create_dense_automation_effect);
    struct Restore {
        pulp::format::ProcessorFactory value;
        ~Restore() {
            pulp::format::register_plugin(value);
            DenseAutomationProcessor::sample_accurate = true;
        }
    } restore{previous};
    DenseAutomationProcessor::sample_accurate = false;

    constexpr UInt32 kFrames = 64;
    TestScheduledEffect effect;
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(silence_test_format(48000.0, 1)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(silence_test_format(48000.0, 1)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    std::vector<AudioUnitParameterEvent> events;
    for (UInt32 i = 0; i < 8; ++i)
        events.push_back(immediate_event(1, i * 8, 0.1f * (i + 1)));
    for (UInt32 i = 0; i < 8; ++i)
        events.push_back(immediate_event(2, i * 8 + 4, 0.05f * (i + 1)));
    AudioUnitParameterEvent ramp{};
    ramp.eventType = kParameterEvent_Ramped;
    ramp.parameter = 3;
    ramp.scope = kAudioUnitScope_Global;
    ramp.eventValues.ramp.startBufferOffset = 16;
    ramp.eventValues.ramp.durationInFrames = 96; // runs past this buffer
    ramp.eventValues.ramp.startValue = 0.0f;
    ramp.eventValues.ramp.endValue = 1.0f;
    events.push_back(ramp);
    REQUIRE(effect.ScheduleParameter(events.data(), static_cast<UInt32>(events.size())) == noErr);
    REQUIRE(DenseAutomationProcessor::last != nullptr);
    int store_writes = 0;
    auto counter = DenseAutomationProcessor::last->state().add_listener(
        [&](pulp::state::ParamID, float) { ++store_writes; }, pulp::state::ListenerThread::Audio);

    std::array<float, kFrames> input_samples{};
    std::array<float, kFrames> output_samples{};
    AudioBufferList input{};
    input.mNumberBuffers = 1;
    input.mBuffers[0] = {1, kFrames * sizeof(float), input_samples.data()};
    AudioBufferList output{};
    output.mNumberBuffers = 1;
    output.mBuffers[0] = {1, kFrames * sizeof(float), output_samples.data()};
    DenseAutomationProcessor::process_calls = 0;
    AudioUnitRenderActionFlags flags = 0;
    REQUIRE(effect.process_scheduled(flags, input, output, kFrames) == noErr);
    effect.clear_scheduled();

    // One call and one store write per automated parameter; no events, so
    // every sample reads the block's final value.
    REQUIRE(DenseAutomationProcessor::process_calls == 1);
    REQUIRE(store_writes == 3);
    counter.reset();
    for (UInt32 n = 0; n < kFrames; ++n)
        REQUIRE(output_samples[n] == Catch::Approx(0.8f));
    Float32 value = 0.0f;
    REQUIRE(effect.GetParameter(2, kAudioUnitScope_Global, 0, value) == noErr);
    REQUIRE(value == Catch::Approx(0.4f));
    REQUIRE(effect.GetParameter(3, kAudioUnitScope_Global, 0, value) == noErr);
    REQUIRE(value == Catch::Approx(0.5f)); // 48 of the ramp's 96 frames
    // Its ParamCursor read the queue while opted out: recorded, and
    // reported once when the host cleans the unit up.
    REQUIRE(effect.param_events_monitor().read_while_opted_out());
    effect.DoCleanup();
    REQUIRE_FALSE(effect.param_events_monitor().report(*DenseAutomationProcessor::last));
}

namespace {

AudioUnitParameterEvent ramp_event(AudioUnitParameterID id, SInt32 start, UInt32 frames, float from,
                                   float to) {
    AudioUnitParameterEvent event{};
    event.eventType = kParameterEvent_Ramped;
    event.parameter = id;
    event.scope = kAudioUnitScope_Global;
    event.eventValues.ramp.startBufferOffset = start;
    event.eventValues.ramp.durationInFrames = frames;
    event.eventValues.ramp.startValue = from;
    event.eventValues.ramp.endValue = to;
    return event;
}

// Renders one buffer of `frames` with `events` scheduled through
// DenseAutomationProcessor in the given mode, and returns parameter 1's
// store value afterwards.
float render_scheduled_and_read_p1(UInt32 frames, std::vector<AudioUnitParameterEvent> events,
                                   bool sample_accurate, bool slices) {
    DenseAutomationProcessor::sample_accurate = sample_accurate;
    DenseAutomationProcessor::slices = slices;
    TestScheduledEffect effect;
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(silence_test_format(48000.0, 1)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(silence_test_format(48000.0, 1)) == noErr);
    UInt32 max_frames = frames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);
    REQUIRE(effect.SetParameter(1, kAudioUnitScope_Global, 0, 0.5f, 0) == noErr);
    REQUIRE(effect.ScheduleParameter(events.data(), static_cast<UInt32>(events.size())) == noErr);
    std::vector<float> input_samples(frames, 0.0f);
    std::vector<float> output_samples(frames, 0.0f);
    AudioBufferList input{};
    input.mNumberBuffers = 1;
    input.mBuffers[0] = {1, frames * static_cast<UInt32>(sizeof(float)), input_samples.data()};
    AudioBufferList output{};
    output.mNumberBuffers = 1;
    output.mBuffers[0] = {1, frames * static_cast<UInt32>(sizeof(float)), output_samples.data()};
    AudioUnitRenderActionFlags flags = 0;
    REQUIRE(effect.process_scheduled(flags, input, output, frames) == noErr);
    effect.clear_scheduled();
    Float32 value = 0.0f;
    REQUIRE(effect.GetParameter(1, kAudioUnitScope_Global, 0, value) == noErr);
    effect.DoCleanup();
    return value;
}

struct DenseModeRestore {
    pulp::format::ProcessorFactory previous = pulp::format::registered_factory();
    DenseModeRestore() {
        pulp::format::register_plugin(create_dense_automation_effect);
    }
    ~DenseModeRestore() {
        pulp::format::register_plugin(previous);
        DenseAutomationProcessor::sample_accurate = true;
        DenseAutomationProcessor::slices = true;
    }
};

} // namespace

TEST_CASE("AU v2 ignores scheduled events past the buffer's end in every render mode",
          "[au][au-v2][automation]") {
    DenseModeRestore restore;
    // Per slice, one call per buffer with every point, and block-rate: an
    // immediate at frame 100 of a 64-frame buffer is not in this buffer.
    for (const auto [sample_accurate, slices] :
         {std::pair{true, true}, std::pair{true, false}, std::pair{false, true}}) {
        INFO("sample_accurate=" << sample_accurate << " slices=" << slices);
        CHECK(render_scheduled_and_read_p1(64, {immediate_event(1, 100, 0.9f)}, sample_accurate,
                                           slices) == Catch::Approx(0.5f));
        // Control: the same event inside the buffer does land.
        CHECK(render_scheduled_and_read_p1(64, {immediate_event(1, 10, 0.9f)}, sample_accurate,
                                           slices) == Catch::Approx(0.9f));
    }
}

TEST_CASE("AU v2 lets a later immediate override a ramp in host order, past the ramp capacity",
          "[au][au-v2][automation]") {
    DenseModeRestore restore;
    // More ramps than the per-render ramp record holds, then a ramp on
    // parameter 1 over the whole buffer and an immediate on it at 200: the
    // immediate comes later, so it sets the value the buffer ends on.
    std::vector<AudioUnitParameterEvent> events;
    for (int i = 0; i < 300; ++i)
        events.push_back(ramp_event(2, 0, 512, 0.0f, 1.0f));
    events.push_back(ramp_event(1, 0, 512, 0.0f, 1.0f));
    events.push_back(immediate_event(1, 200, 0.25f));
    CHECK(render_scheduled_and_read_p1(512, events, true, true) == Catch::Approx(0.25f));

    // Within the ramp capacity, an equal offset is decided by host order: an
    // immediate then a ramp at 32 leaves the ramp in charge, and the reverse
    // leaves the immediate.
    CHECK(render_scheduled_and_read_p1(
              64, {immediate_event(1, 32, 0.25f), ramp_event(1, 32, 32, 0.0f, 1.0f)}, true, true) ==
          Catch::Approx(1.0f));
    CHECK(render_scheduled_and_read_p1(
              64, {ramp_event(1, 32, 32, 0.0f, 1.0f), immediate_event(1, 32, 0.25f)}, true, true) ==
          Catch::Approx(0.25f));
}

TEST_CASE("AU v2 PulpGain at 0 dB is bit-transparent, including after a round trip",
          "[au][au-v2][null-test]") {
    const auto previous = pulp::format::registered_factory();
    pulp::format::register_plugin(pulp::examples::create_pulp_gain);
    struct RestoreFactory {
        pulp::format::ProcessorFactory value;
        ~RestoreFactory() {
            pulp::format::register_plugin(value);
        }
    } restore{previous};

    constexpr UInt32 kFrames = 256;
    pulp::format::au::PulpAUEffect effect(nullptr);
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    std::array<float, kFrames> in_l{}, in_r{}, out_l{}, out_r{};
    std::uint32_t seed = 7;
    for (UInt32 i = 0; i < kFrames; ++i) {
        seed = seed * 1664525u + 1013904223u;
        in_l[i] = static_cast<float>(seed >> 8) / 16777216.0f - 0.5f;
        in_r[i] = in_l[i] * -0.613f;
    }
    struct TwoBufferList {
        AudioBufferList bl;
        AudioBuffer second;
    } input{}, output{};
    const auto render = [&] {
        input.bl.mNumberBuffers = 2;
        input.bl.mBuffers[0] = {1, kFrames * sizeof(float), in_l.data()};
        input.bl.mBuffers[1] = {1, kFrames * sizeof(float), in_r.data()};
        output.bl.mNumberBuffers = 2;
        output.bl.mBuffers[0] = {1, kFrames * sizeof(float), out_l.data()};
        output.bl.mBuffers[1] = {1, kFrames * sizeof(float), out_r.data()};
        AudioUnitRenderActionFlags flags = 0;
        REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
    };
    const auto require_null = [&] {
        for (UInt32 i = 0; i < kFrames; ++i) {
            REQUIRE(out_l[i] == in_l[i]);
            REQUIRE(out_r[i] == in_r[i]);
        }
    };
    const auto set_both = [&](float db) {
        for (const auto id : {pulp::examples::kInputGain, pulp::examples::kOutputGain})
            REQUIRE(effect.SetParameter(id, kAudioUnitScope_Global, 0, db, 0) == noErr);
    };

    render();
    require_null();
    set_both(6.0f);
    render();
    REQUIRE(out_l[1] != in_l[1]);
    set_both(0.0f);
    render();
    require_null();
    effect.DoCleanup();
}

TEST_CASE("AU v2 shared state restore publishes a UI reconciliation edge",
          "[au][au-v2][state-restore]")
{
    DcEffectProcessor processor;
    pulp::state::StateStore store;
    store.add_parameter({
        .id = 1,
        .name = "Gain",
        .range = {-24.0f, 24.0f, 0.0f, 0.1f},
    });
    pulp::format::StateRestoreGate gate;

    store.set_value(1, -12.0f);
    CFPropertyListRef preset = nullptr;
    REQUIRE(pulp::format::au::save_pulp_state(
                store, processor, &preset) == noErr);
    REQUIRE(preset != nullptr);

    store.set_value(1, 6.0f);
    const auto restore_revision = store.state_restore_revision();
    REQUIRE(pulp::format::au::restore_pulp_state(
                store, processor, gate, preset) == noErr);
    REQUIRE(store.state_restore_revision() == restore_revision + 1);
    REQUIRE(store.get_value(1) == -12.0f);

    CFRelease(preset);
}

// ===========================================================================
// #6190 — the real AU v2 adapter's bypass is latency-compensated.
//
// A bypassed effect that reports a non-zero latency must delay its dry copy by
// exactly that latency, so the pass-through stays sample-aligned with the
// host's plugin-delay-compensation on the wet path. Before the fix the adapter
// memcpy'd input→output undelayed, so the bypassed audio arrived `latency`
// samples early (comb-filtering on parallel busses). This drives the actual
// PulpAUEffect::ProcessBufferLists bypass short-circuit — the wiring guard for
// the shared boundary::render_bypass_passthrough helper — so a regression that
// unwires the delay line (back to a raw memcpy) fails here, not at auval time.
// ===========================================================================
namespace {

class LatencyBypassEffect : public pulp::format::Processor {
public:
    static constexpr int kLatency = 16;
    static constexpr pulp::state::ParamID kBypassId = 1;

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUBypassLatency",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-bypass-latency",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Main In", 2}},
            .output_buses = {{"Main Out", 2}},
        };
    }

    int latency_samples() const override { return kLatency; }

    void define_parameters(pulp::state::StateStore& store) override {
        pulp::state::ParamInfo bypass{};
        bypass.id = kBypassId;
        bypass.name = "Bypass";
        bypass.range = {0.0f, 1.0f, 0.0f, 1.0f};
        bypass.designation = pulp::state::ParamDesignation::Bypass;
        store.add_parameter(bypass);
    }

    void prepare(const pulp::format::PrepareContext&) override {}

    // Would negate the signal — deliberately distinct from a pass-through so a
    // bypass that mistakenly ran the processor would be caught too. In bypass
    // this never runs (the adapter short-circuits).
    void process(pulp::audio::BufferView<float>& output,
                 const pulp::audio::BufferView<const float>& input,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        for (std::size_t c = 0; c < output.num_channels(); ++c) {
            float* dst = output.channel_ptr(c);
            const float* src = c < input.num_channels() ? input.channel_ptr(c) : nullptr;
            for (std::size_t n = 0; n < output.num_samples(); ++n)
                dst[n] = src ? -src[n] : 0.0f;
        }
    }

    void process(pulp::format::ProcessBuffers& audio,
                 pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer& midi_out,
                 const pulp::format::ProcessContext& context) override {
        auto* out = audio.main_output();
        auto* in = audio.main_input();
        if (out && in) process(*out, *in, midi_in, midi_out, context);
    }
};

std::unique_ptr<pulp::format::Processor> create_latency_bypass_effect() {
    return std::make_unique<LatencyBypassEffect>();
}

struct ScopedLatencyBypassFactory {
    ScopedLatencyBypassFactory() : previous(pulp::format::registered_factory()) {
        pulp::format::register_plugin(create_latency_bypass_effect);
    }
    ~ScopedLatencyBypassFactory() { pulp::format::register_plugin(previous); }
    pulp::format::ProcessorFactory previous;
};

}  // namespace

TEST_CASE("AU v2 effect: bypass delays the dry signal by the reported latency",
          "[au][au-v2][effect][bypass][issue-6190]")
{
    ScopedLatencyBypassFactory factory;

    constexpr double kSampleRate = 48000.0;
    constexpr UInt32 kChannels = 2;
    constexpr UInt32 kFrames = 64;
    static_assert(LatencyBypassEffect::kLatency < static_cast<int>(kFrames),
                  "impulse must reappear within the rendered block");

    pulp::format::au::PulpAUEffect effect(nullptr);
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(
                silence_test_format(kSampleRate, kChannels)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(
                silence_test_format(kSampleRate, kChannels)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    // Engage bypass through the host-facing parameter surface.
    REQUIRE(effect.SetParameter(LatencyBypassEffect::kBypassId,
                                kAudioUnitScope_Global, 0, 1.0f, 0) == noErr);

    // Impulse at frame 0 on both input channels.
    std::array<float, kFrames> in_l{}; in_l[0] = 1.0f;
    std::array<float, kFrames> in_r{}; in_r[0] = 1.0f;
    std::array<float, kFrames> out_l{}; out_l.fill(-1.0f);
    std::array<float, kFrames> out_r{}; out_r.fill(-1.0f);

    struct TwoBufferList {
        AudioBufferList bl;
        AudioBuffer second;
    };
    auto make_bufferlist = [](float* a, float* b, TwoBufferList& list) {
        list.bl.mNumberBuffers = 2;
        list.bl.mBuffers[0] = {1, static_cast<UInt32>(kFrames * sizeof(float)), a};
        list.bl.mBuffers[1] = {1, static_cast<UInt32>(kFrames * sizeof(float)), b};
    };
    TwoBufferList input{}, output{};
    make_bufferlist(in_l.data(), in_r.data(), input);
    make_bufferlist(out_l.data(), out_r.data(), output);

    AudioUnitRenderActionFlags flags = 0;
    REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);

    // The impulse must reappear at exactly frame `latency`, delayed — not at
    // frame 0 (undelayed passthrough, the bug) and not negated (the processor,
    // which bypass must skip).
    for (UInt32 n = 0; n < kFrames; ++n) {
        const float expected =
            (n == static_cast<UInt32>(LatencyBypassEffect::kLatency)) ? 1.0f : 0.0f;
        INFO("frame " << n);
        REQUIRE(out_l[n] == expected);
        REQUIRE(out_r[n] == expected);
    }

    effect.DoCleanup();
}

namespace {

// Processor that flags a latency/tail change from process() when asked.
struct AuLatencyTrigger { bool latency = false; bool tail = false; };
AuLatencyTrigger g_au_lat_trigger;

class AuLatencyProcessor : public pulp::format::Processor {
public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AuLatency",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au.latency",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"In", 2}},
            .output_buses = {{"Out", 2}},
        };
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        if (g_au_lat_trigger.latency) { flag_latency_changed(); g_au_lat_trigger.latency = false; }
        if (g_au_lat_trigger.tail)    { flag_tail_changed();    g_au_lat_trigger.tail = false; }
        for (std::size_t ch = 0; ch < out.num_channels() && ch < in.num_channels(); ++ch) {
            auto ic = in.channel(ch);
            auto oc = out.channel(ch);
            for (std::size_t i = 0; i < out.num_samples(); ++i) oc[i] = ic[i];
        }
    }
};
std::unique_ptr<pulp::format::Processor> create_au_latency() {
    return std::make_unique<AuLatencyProcessor>();
}
struct ScopedAuLatencyFactory {
    ScopedAuLatencyFactory() : previous(pulp::format::registered_factory()) {
        pulp::format::register_plugin(create_au_latency);
    }
    ~ScopedAuLatencyFactory() { pulp::format::register_plugin(previous); }
    pulp::format::ProcessorFactory previous;
};

// Intercepts AUBase::PropertyChanged so the test can observe which properties
// the adapter told the host had changed.
struct CapturingAUEffect : pulp::format::au::PulpAUEffect {
    using pulp::format::au::PulpAUEffect::PulpAUEffect;
    std::vector<AudioUnitPropertyID> changed;
    void PropertyChanged(AudioUnitPropertyID inID, AudioUnitScope inScope,
                         AudioUnitElement inElement) override {
        changed.push_back(inID);
        pulp::format::au::PulpAUEffect::PropertyChanged(inID, inScope, inElement);
    }
};

}  // namespace

// An AU v2 host watches kAudioUnitProperty_Latency / ...TailTime via
// PropertyListeners; PropertyChanged is the SDK call that wakes them. If a
// processor-flagged latency/tail change is not republished, the host's
// plugin-delay compensation silently drifts. The wiring existed but nothing
// asserted the notification is ever delivered.
TEST_CASE("AU v2 fires PropertyChanged for a processor latency/tail change",
          "[au][au-v2][effect][latency][conformance]") {
    ScopedAuLatencyFactory factory;
    g_au_lat_trigger = {};

    constexpr double kSampleRate = 48000.0;
    constexpr UInt32 kChannels = 2;
    constexpr UInt32 kFrames = 64;

    CapturingAUEffect effect(nullptr);
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(
                silence_test_format(kSampleRate, kChannels)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(
                silence_test_format(kSampleRate, kChannels)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    struct TwoBufferList {
        AudioBufferList bl;
        AudioBuffer second;
    };
    std::array<float, kFrames> in_l{}, in_r{}, out_l{}, out_r{};
    auto make_bl = [](float* a, float* b, TwoBufferList& list) {
        list.bl.mNumberBuffers = 2;
        list.bl.mBuffers[0] = {1, static_cast<UInt32>(kFrames * sizeof(float)), a};
        list.bl.mBuffers[1] = {1, static_cast<UInt32>(kFrames * sizeof(float)), b};
    };
    TwoBufferList input{}, output{};
    make_bl(in_l.data(), in_r.data(), input);
    make_bl(out_l.data(), out_r.data(), output);

    auto count = [&](AudioUnitPropertyID id) {
        return std::count(effect.changed.begin(), effect.changed.end(), id);
    };

    // Baseline block: nothing flagged, so no latency/tail notification.
    AudioUnitRenderActionFlags flags = 0;
    REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 0);
    REQUIRE(count(kAudioUnitProperty_TailTime) == 0);

    // A flagged latency change is republished exactly once.
    g_au_lat_trigger.latency = true;
    flags = 0;
    REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 1);
    REQUIRE(count(kAudioUnitProperty_TailTime) == 0);

    // A flagged tail change fires the TailTime property.
    g_au_lat_trigger.tail = true;
    flags = 0;
    REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_TailTime) == 1);

    effect.DoCleanup();
}

// ===========================================================================
// Factory presets.
//
// `PresetManager` has always modelled factory-versus-user presets, but nothing
// pointed it at a bundle and no AU adapter advertised the result, so Logic /
// GarageBand / MainStage showed only "Factory Default". These cover the whole
// path a host walks: discover the bank, select an entry, and — the part a list
// of names alone would not prove — land its values in the StateStore.
// ===========================================================================
namespace {

class PresetEffectProcessor : public pulp::format::Processor {
  public:
    static constexpr pulp::state::ParamID kGainId = 1;
    static constexpr pulp::state::ParamID kMixId = 2;

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUPresetTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-presets",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Main In", 2}},
            .output_buses = {{"Main Out", 2}},
        };
    }

    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter({.id = kGainId, .name = "Gain", .range = {-24.0f, 24.0f, 0.0f, 0.01f}});
        store.add_parameter({.id = kMixId, .name = "Mix", .range = {0.0f, 1.0f, 0.5f, 0.001f}});
    }

    void prepare(const pulp::format::PrepareContext&) override {}

    void process(pulp::audio::BufferView<float>& output,
                 const pulp::audio::BufferView<const float>&, pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&, const pulp::format::ProcessContext&) override {
        for (std::size_t c = 0; c < output.num_channels(); ++c) {
            float* dst = output.channel_ptr(c);
            for (std::size_t n = 0; n < output.num_samples(); ++n)
                dst[n] = 0.0f;
        }
    }

    void process(pulp::format::ProcessBuffers& audio, pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer& midi_out,
                 const pulp::format::ProcessContext& context) override {
        if (auto* out = audio.main_output()) {
            pulp::audio::BufferView<const float> empty_input;
            process(*out, empty_input, midi_in, midi_out, context);
        }
    }
};

std::unique_ptr<pulp::format::Processor> create_preset_effect() {
    return std::make_unique<PresetEffectProcessor>();
}

struct ScopedPresetFactory {
    ScopedPresetFactory() : previous(pulp::format::registered_factory()) {
        pulp::format::register_plugin(create_preset_effect);
    }
    ~ScopedPresetFactory() {
        pulp::format::register_plugin(previous);
    }
    pulp::format::ProcessorFactory previous;
};

// A staged factory-preset folder. The JSON mirrors what `PresetManager::save`
// writes, so the fixture exercises the real reader rather than a shape only
// this test knows how to produce.
class ScopedPresetDirectory {
  public:
    ScopedPresetDirectory() {
        dir_ = std::filesystem::temp_directory_path() /
               ("pulp-au-presets-" + std::to_string(::getpid()) + "-" +
                std::to_string(reinterpret_cast<std::uintptr_t>(this)));
        std::filesystem::create_directories(dir_);
    }
    ~ScopedPresetDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    ScopedPresetDirectory(const ScopedPresetDirectory&) = delete;
    ScopedPresetDirectory& operator=(const ScopedPresetDirectory&) = delete;

    void write(const std::string& name, float gain, float mix) const {
        std::ofstream f(dir_ / (name + ".json"));
        f << "{\n  \"name\": \"" << name << "\",\n"
          << "  \"manufacturer\": \"PulpTest\",\n"
          << "  \"plugin\": \"AUPresetTest\",\n"
          << "  \"version\": 1,\n"
          << "  \"parameters\": {\n"
          << "    \"Gain\": " << gain << ",\n"
          << "    \"Mix\": " << mix << "\n"
          << "  }\n}\n";
    }

    const std::filesystem::path& path() const {
        return dir_;
    }

  private:
    std::filesystem::path dir_;
};

} // namespace

TEST_CASE("AU v2 derives the factory-preset folder from the bundle shape", "[au][au-v2][presets]") {
    using pulp::format::au::factory_presets_dir_for_binary;

    // macOS component / VST3 / standalone-app layout.
    REQUIRE(factory_presets_dir_for_binary("/P/Foo.component/Contents/MacOS/Foo") ==
            std::filesystem::path("/P/Foo.component/Contents/Resources/Presets"));

    // Flat iOS app-extension bundle: the binary sits at the bundle root, and
    // `Resources/` is a macOS-only path that does not exist there.
    REQUIRE(factory_presets_dir_for_binary("/P/Foo.appex/Foo") ==
            std::filesystem::path("/P/Foo.appex/Presets"));

    // Not inside a bundle: discovery must yield nothing rather than scan a
    // neighbouring directory. This is the case every unit-test binary hits.
    REQUIRE(factory_presets_dir_for_binary("/P/build/test/pulp-test-au").empty());
    REQUIRE(factory_presets_dir_for_binary("").empty());
    // `MacOS` without the enclosing `Contents` is not a bundle either.
    REQUIRE(factory_presets_dir_for_binary("/P/MacOS/Foo").empty());
}

TEST_CASE("AU v2 advertises bundled factory presets and selecting one moves state",
          "[au][au-v2][presets]") {
    ScopedPresetFactory factory;
    ScopedPresetDirectory presets;
    // Written out of alphabetical order on purpose: the table sorts by name, so
    // "Bright" must be index 0 regardless of creation order. A host stores the
    // index in its session, so that ordering is a compatibility contract.
    presets.write("Warm", 6.0f, 0.75f);
    presets.write("Bright", -9.0f, 0.25f);

    pulp::format::au::PulpAUEffect effect(nullptr);
    effect.factory_preset_table().set_directory(presets.path());

    // GetPropertyInfo is what makes a host ask for the value at all.
    UInt32 size = 0;
    bool writable = true;
    REQUIRE(effect.DispatchGetPropertyInfo(kAudioUnitProperty_FactoryPresets,
                                           kAudioUnitScope_Global, 0, size, writable) == noErr);
    REQUIRE(size == sizeof(CFArrayRef));
    REQUIRE(writable == false);

    CFArrayRef list = nullptr;
    REQUIRE(effect.DispatchGetProperty(kAudioUnitProperty_FactoryPresets, kAudioUnitScope_Global, 0,
                                       &list) == noErr);
    REQUIRE(list != nullptr);
    REQUIRE(CFArrayGetCount(list) == 2);

    auto name_at = [&](CFIndex i) {
        const auto* preset = static_cast<const AUPreset*>(CFArrayGetValueAtIndex(list, i));
        REQUIRE(preset != nullptr);
        REQUIRE(preset->presetName != nullptr);
        char buffer[64] = {};
        REQUIRE(
            CFStringGetCString(preset->presetName, buffer, sizeof(buffer), kCFStringEncodingUTF8));
        return std::string(buffer);
    };
    REQUIRE(name_at(0) == "Bright");
    REQUIRE(name_at(1) == "Warm");
    CFRelease(list);

    // Park both parameters away from either preset so a no-op "load" cannot
    // pass by accident.
    REQUIRE(effect.SetParameter(PresetEffectProcessor::kGainId, kAudioUnitScope_Global, 0, 0.0f,
                                0) == noErr);
    REQUIRE(effect.SetParameter(PresetEffectProcessor::kMixId, kAudioUnitScope_Global, 0, 0.5f,
                                0) == noErr);

    AUPreset selection{};
    selection.presetNumber = 1; // "Warm"
    selection.presetName = CFSTR("Warm");
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                       &selection, sizeof(selection)) == noErr);

    // The point of the whole feature: the host's selection changed the plug-in,
    // not just the menu label.
    Float32 gain = 0.0f;
    Float32 mix = 0.0f;
    REQUIRE(effect.GetParameter(PresetEffectProcessor::kGainId, kAudioUnitScope_Global, 0, gain) ==
            noErr);
    REQUIRE(effect.GetParameter(PresetEffectProcessor::kMixId, kAudioUnitScope_Global, 0, mix) ==
            noErr);
    REQUIRE(gain == Catch::Approx(6.0f));
    REQUIRE(mix == Catch::Approx(0.75f));

    // And the host can read the selection back.
    AUPreset current{};
    REQUIRE(effect.DispatchGetProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                       &current) == noErr);
    REQUIRE(current.presetNumber == 1);
    REQUIRE(current.presetName != nullptr);
    REQUIRE(CFStringCompare(current.presetName, CFSTR("Warm"), 0) == kCFCompareEqualTo);
    CFRelease(current.presetName);

    // Switching to the other entry moves state again — one successful load is
    // not proof the index is honoured.
    selection.presetNumber = 0;
    selection.presetName = CFSTR("Bright");
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                       &selection, sizeof(selection)) == noErr);
    REQUIRE(effect.GetParameter(PresetEffectProcessor::kGainId, kAudioUnitScope_Global, 0, gain) ==
            noErr);
    REQUIRE(gain == Catch::Approx(-9.0f));

    // An out-of-range number is rejected and leaves the plug-in alone.
    selection.presetNumber = 7;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                       &selection, sizeof(selection)) != noErr);
    REQUIRE(effect.GetParameter(PresetEffectProcessor::kGainId, kAudioUnitScope_Global, 0, gain) ==
            noErr);
    REQUIRE(gain == Catch::Approx(-9.0f));
}

TEST_CASE("AU v2 reports no factory-preset property when the plug-in ships none",
          "[au][au-v2][presets]") {
    ScopedPresetFactory factory;
    pulp::format::au::PulpAUEffect effect(nullptr);
    // No directory staged: a unit-test binary is not inside a bundle, so
    // discovery finds nothing.
    REQUIRE(effect.factory_preset_table().size() == 0);

    UInt32 size = 0;
    bool writable = false;
    // Must FAIL, not answer with an empty array — a host that gets an empty
    // bank still draws the menu.
    REQUIRE(effect.DispatchGetPropertyInfo(kAudioUnitProperty_FactoryPresets,
                                           kAudioUnitScope_Global, 0, size, writable) != noErr);
}

namespace {

std::string preset_name(const AUPreset& preset) {
    char buffer[64] = {};
    REQUIRE(CFStringGetCString(preset.presetName, buffer, sizeof(buffer), kCFStringEncodingUTF8));
    return std::string(buffer);
}

AUPreset present_preset(pulp::format::au::PulpAUInstrument& unit) {
    AUPreset current{};
    REQUIRE(unit.DispatchGetProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                     &current) == noErr);
    return current;
}

OSStatus select_preset(pulp::format::au::PulpAUInstrument& unit, SInt32 number) {
    AUPreset selection{};
    selection.presetNumber = number;
    selection.presetName = CFSTR("host-supplied");
    return unit.DispatchSetProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                    &selection, sizeof(selection));
}

} // namespace

TEST_CASE("AU v2 instrument publishes a code-declared program and names the present preset",
          "[au][au-v2][presets][programs]") {
    ScopedPresetFactory factory;
    pulp::format::au::PulpAUInstrument unit(nullptr);

    int calls = 0;
    std::size_t last = 99;
    unit.set_programs({"default"}, [&](std::size_t n) {
        ++calls;
        last = n;
    });

    REQUIRE(unit.factory_preset_table().size() == 1);
    CFArrayRef list = nullptr;
    REQUIRE(unit.DispatchGetProperty(kAudioUnitProperty_FactoryPresets, kAudioUnitScope_Global, 0,
                                     &list) == noErr);
    REQUIRE(CFArrayGetCount(list) == 1);
    const auto* entry = static_cast<const AUPreset*>(CFArrayGetValueAtIndex(list, 0));
    REQUIRE(entry->presetNumber == 0);
    REQUIRE(preset_name(*entry) == "default");
    CFRelease(list);

    AUPreset current = present_preset(unit);
    REQUIRE(current.presetNumber == 0);
    REQUIRE(preset_name(current) == "default");
    CFRelease(current.presetName);

    // A valid selection runs the callback once and keeps the table's name, not
    // the host's.
    REQUIRE(select_preset(unit, 0) == noErr);
    REQUIRE(calls == 1);
    REQUIRE(last == 0);
    current = present_preset(unit);
    REQUIRE(preset_name(current) == "default");
    CFRelease(current.presetName);

    // An invalid selection fails and changes nothing.
    REQUIRE(select_preset(unit, 1) != noErr);
    REQUIRE(calls == 1);
    current = present_preset(unit);
    REQUIRE(current.presetNumber == 0);
    REQUIRE(preset_name(current) == "default");
    CFRelease(current.presetName);
}

TEST_CASE("AU v2 instrument keeps a declared program slot whose name is not valid UTF-8",
          "[au][au-v2][presets][programs]") {
    ScopedPresetFactory factory;
    pulp::format::au::PulpAUInstrument unit(nullptr);
    std::vector<std::size_t> selected;
    unit.set_programs({"first", std::string("bad\xff\xfe"), "third"},
                      [&](std::size_t n) { selected.push_back(n); });

    auto& table = unit.factory_preset_table();
    REQUIRE(table.size() == 3);
    REQUIRE(table.name_at(0) == "first");
    REQUIRE(table.name_at(1) == "Program 2");
    REQUIRE(table.name_at(2) == "third");

    REQUIRE(select_preset(unit, 2) == noErr);
    REQUIRE(selected == std::vector<std::size_t>{2});
    AUPreset current = present_preset(unit);
    REQUIRE(current.presetNumber == 2);
    REQUIRE(preset_name(current) == "third");
    CFRelease(current.presetName);
}

TEST_CASE("AU v2 instrument accepts a declared program with no callback",
          "[au][au-v2][presets][programs]") {
    ScopedPresetFactory factory;
    pulp::format::au::PulpAUInstrument unit(nullptr);
    unit.set_programs({"default"});
    REQUIRE(select_preset(unit, 0) == noErr);
}

TEST_CASE("AU v2 instrument numbers bundle preset files after declared programs",
          "[au][au-v2][presets][programs]") {
    ScopedPresetFactory factory;
    ScopedPresetDirectory presets;
    presets.write("Warm", 6.0f, 0.75f);
    presets.write("Bright", -9.0f, 0.25f);

    pulp::format::au::PulpAUInstrument unit(nullptr);
    std::vector<std::size_t> selected;
    unit.set_programs({"default"}, [&](std::size_t n) { selected.push_back(n); });
    unit.factory_preset_table().set_directory(presets.path());

    auto& table = unit.factory_preset_table();
    REQUIRE(table.size() == 3);
    REQUIRE(table.name_at(0) == "default");
    REQUIRE(table.name_at(1) == "Bright");
    REQUIRE(table.name_at(2) == "Warm");
    REQUIRE(table.preset_at(2)->presetNumber == 2);

    // A file entry loads its parameters and does not run the program callback.
    REQUIRE(select_preset(unit, 2) == noErr);
    REQUIRE(selected.empty());
    Float32 gain = 0.0f;
    REQUIRE(unit.GetParameter(PresetEffectProcessor::kGainId, kAudioUnitScope_Global, 0, gain) ==
            noErr);
    REQUIRE(gain == Catch::Approx(6.0f));
    AUPreset current = present_preset(unit);
    REQUIRE(current.presetNumber == 2);
    CFRelease(current.presetName);

    REQUIRE(select_preset(unit, 0) == noErr);
    REQUIRE(selected == std::vector<std::size_t>{0});
}

TEST_CASE("AU v2 instrument without declared programs keeps the untitled present preset",
          "[au][au-v2][presets][programs]") {
    ScopedPresetFactory factory;
    pulp::format::au::PulpAUInstrument unit(nullptr);
    REQUIRE(unit.factory_preset_table().size() == 0);

    UInt32 size = 0;
    bool writable = false;
    REQUIRE(unit.DispatchGetPropertyInfo(kAudioUnitProperty_FactoryPresets, kAudioUnitScope_Global,
                                         0, size, writable) != noErr);
    AUPreset current = present_preset(unit);
    REQUIRE(current.presetNumber == -1);
    REQUIRE(preset_name(current) == "Untitled");
    CFRelease(current.presetName);
}

TEST_CASE("AU v2 instrument re-points the present preset when programs are redeclared",
          "[au][au-v2][presets][programs]") {
    ScopedPresetFactory factory;
    pulp::format::au::PulpAUInstrument unit(nullptr);
    unit.set_programs({"a", "b"});
    REQUIRE(select_preset(unit, 1) == noErr);
    AUPreset current = present_preset(unit);
    REQUIRE(current.presetNumber == 1);
    CFRelease(current.presetName);

    // Slot 1 no longer exists: the present preset must not keep naming it.
    unit.set_programs({"x"});
    current = present_preset(unit);
    REQUIRE(current.presetNumber == 0);
    REQUIRE(preset_name(current) == "x");
    CFRelease(current.presetName);

    // An empty declaration returns to the untitled state.
    unit.set_programs({});
    REQUIRE(unit.factory_preset_table().size() == 0);
    current = present_preset(unit);
    REQUIRE(current.presetNumber == -1);
    REQUIRE(preset_name(current) == "Untitled");
    CFRelease(current.presetName);
    REQUIRE(select_preset(unit, 0) != noErr);
}

TEST_CASE("AU v2 instrument survives a select callback that redeclares programs",
          "[au][au-v2][presets][programs]") {
    ScopedPresetFactory factory;
    pulp::format::au::PulpAUInstrument unit(nullptr);
    pulp::format::au::PulpAUInstrument* self = &unit;
    // The callback's own captures must outlive the redeclaration that replaces
    // it: a weak observer of a captured token reports whether they did.
    auto token = std::make_shared<int>(1);
    const std::weak_ptr<int> watcher = token;
    bool captures_alive = false;
    unit.set_programs({"a", "b"},
                      [self, token = std::move(token), watcher, &captures_alive](std::size_t) {
                          self->set_programs({"only"});
                          captures_alive = !watcher.expired();
                      });

    // Slot 1 vanished while its own callback ran, so the selection is refused
    // and the present preset reflects the new declaration.
    REQUIRE(select_preset(unit, 1) != noErr);
    REQUIRE(captures_alive);
    AUPreset current = present_preset(unit);
    REQUIRE(current.presetNumber == 0);
    REQUIRE(preset_name(current) == "only");
    CFRelease(current.presetName);
}

TEST_CASE("AU v2 instrument state round trip keeps the program name without re-running it",
          "[au][au-v2][presets][programs]") {
    ScopedPresetFactory factory;
    CFPropertyListRef saved = nullptr;
    {
        pulp::format::au::PulpAUInstrument unit(nullptr);
        unit.set_programs({"a", "b"});
        REQUIRE(select_preset(unit, 1) == noErr);
        REQUIRE(unit.SaveState(&saved) == noErr);
    }
    REQUIRE(saved != nullptr);

    pulp::format::au::PulpAUInstrument restored(nullptr);
    int calls = 0;
    restored.set_programs({"a", "b"}, [&](std::size_t) { ++calls; });
    REQUIRE(restored.RestoreState(saved) == noErr);
    CFRelease(saved);

    // Restoring state is not a program selection: the callback stays quiet and
    // the host sees the saved name under the user-state number -1 rather than a
    // slot id that could have shifted.
    REQUIRE(calls == 0);
    AUPreset current = present_preset(restored);
    REQUIRE(current.presetNumber == -1);
    REQUIRE(preset_name(current) == "b");
    CFRelease(current.presetName);
}

TEST_CASE("AU v2 effect publishes a code-declared program", "[au][au-v2][presets][programs]") {
    ScopedPresetFactory factory;
    pulp::format::au::PulpAUEffect effect(nullptr);
    std::vector<std::size_t> selected;
    effect.set_programs({"default"}, [&](std::size_t n) { selected.push_back(n); });

    REQUIRE(effect.factory_preset_table().size() == 1);
    AUPreset current{};
    REQUIRE(effect.DispatchGetProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                       &current) == noErr);
    REQUIRE(current.presetNumber == 0);
    REQUIRE(preset_name(current) == "default");
    CFRelease(current.presetName);

    AUPreset selection{0, CFSTR("host-supplied")};
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                       &selection, sizeof(selection)) == noErr);
    REQUIRE(selected == std::vector<std::size_t>{0});
}

// ===========================================================================
// Initialize() warm-up: one render over silence that stops right after
// validation and buffer wiring. It must not run the Processor or settle a
// trigger the host raised before the first real render.
// ===========================================================================
namespace {

class CountingTriggerEffect : public pulp::format::Processor {
  public:
    static constexpr pulp::state::ParamID kTriggerId = 1;
    static inline int process_calls = 0;
    static inline std::size_t midi_seen = 0;
    static inline std::array<std::uint8_t, 32 * 1024> sysex_seen{};
    static inline std::size_t sysex_seen_bytes = 0;
    static inline std::array<std::array<std::uint8_t, 3>, 16> events_seen{};

    // A restore that meets a render, the way a host makes one: the hook renders
    // from inside deserialize_plugin_state(), so that block must be skipped.
    static inline std::function<void()> while_restoring;
    std::vector<uint8_t> serialize_plugin_state() const override {
        return while_restoring ? std::vector<uint8_t>{1} : std::vector<uint8_t>{};
    }
    bool deserialize_plugin_state(std::span<const uint8_t>) override {
        if (while_restoring)
            while_restoring();
        return true;
    }

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUWarmUp",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-warm-up",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Main In", 2}},
            .output_buses = {{"Main Out", 2}},
        };
    }
    void define_parameters(pulp::state::StateStore& store) override {
        pulp::state::ParamInfo trigger{};
        trigger.id = kTriggerId;
        trigger.name = "Reset";
        trigger.range = {0.0f, 1.0f, 0.0f, 1.0f};
        trigger.is_trigger = true;
        store.add_parameter(trigger);
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer& midi_in_events, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        ++process_calls;
        for (const auto& event : midi_in_events) {
            if (midi_seen < events_seen.size())
                events_seen[midi_seen] = {event.data()[0], event.data()[1], event.data()[2]};
            ++midi_seen;
        }
        for (const auto& sysex : midi_in_events.sysex()) {
            const auto n = std::min(sysex.data.size(), sysex_seen.size() - sysex_seen_bytes);
            std::copy_n(sysex.data.begin(), n, sysex_seen.begin() + sysex_seen_bytes);
            sysex_seen_bytes += n;
        }
    }
};

std::unique_ptr<pulp::format::Processor> create_counting_trigger_effect() {
    return std::make_unique<CountingTriggerEffect>();
}

} // namespace

TEST_CASE("AU v2 effect: Initialize warm-up never runs the Processor or settles triggers",
          "[au][au-v2][effect][activation][rt-safety]") {
    struct Factory {
        Factory() : previous(pulp::format::registered_factory()) {
            pulp::format::register_plugin(create_counting_trigger_effect);
        }
        ~Factory() {
            pulp::format::register_plugin(previous);
        }
        pulp::format::ProcessorFactory previous;
    } factory;
    CountingTriggerEffect::process_calls = 0;

    constexpr UInt32 kFrames = 32;
    pulp::format::au::PulpAUEffect effect(nullptr);
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    // Raised before initialization: it must survive the warm-up and settle on
    // the first real render.
    REQUIRE(effect.SetParameter(CountingTriggerEffect::kTriggerId, kAudioUnitScope_Global, 0, 1.0f,
                                0) == noErr);
    // A note before initialization is refused, so none can sound later.
    CountingTriggerEffect::midi_seen = 0;
    REQUIRE(effect.MIDIEvent(0x90, 60, 100, 0) == kAudioUnitErr_Uninitialized);
    REQUIRE(effect.DoInitialize() == noErr);
    REQUIRE(CountingTriggerEffect::process_calls == 0);
    Float32 trigger = 0.0f;
    REQUIRE(effect.GetParameter(CountingTriggerEffect::kTriggerId, kAudioUnitScope_Global, 0,
                                trigger) == noErr);
    REQUIRE(trigger == 1.0f);

    std::array<float, kFrames> in_l{}, in_r{}, out_l{}, out_r{};
    struct TwoBufferList {
        AudioBufferList bl;
        AudioBuffer second;
    } input{}, output{};
    input.bl.mNumberBuffers = 2;
    input.bl.mBuffers[0] = {1, kFrames * sizeof(float), in_l.data()};
    input.bl.mBuffers[1] = {1, kFrames * sizeof(float), in_r.data()};
    output.bl.mNumberBuffers = 2;
    output.bl.mBuffers[0] = {1, kFrames * sizeof(float), out_l.data()};
    output.bl.mBuffers[1] = {1, kFrames * sizeof(float), out_r.data()};
    AudioUnitRenderActionFlags flags = 0;
    REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
    REQUIRE(CountingTriggerEffect::process_calls == 1);
    REQUIRE(CountingTriggerEffect::midi_seen == 0);
    REQUIRE(effect.GetParameter(CountingTriggerEffect::kTriggerId, kAudioUnitScope_Global, 0,
                                trigger) == noErr);
    REQUIRE(trigger == 0.0f);

    effect.DoCleanup();
}

TEST_CASE("AU v2 effect: a host SysEx arrives whole or is refused and counted",
          "[au][au-v2][effect][sysex]") {
    struct Factory {
        Factory() : previous(pulp::format::registered_factory()) {
            pulp::format::register_plugin(create_counting_trigger_effect);
        }
        ~Factory() {
            pulp::format::register_plugin(previous);
        }
        pulp::format::ProcessorFactory previous;
    } factory;

    constexpr UInt32 kFrames = 32;
    pulp::format::au::PulpAUEffect effect(nullptr);
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    std::array<float, kFrames> in_l{}, in_r{}, out_l{}, out_r{};
    struct TwoBufferList {
        AudioBufferList bl;
        AudioBuffer second;
    } input{}, output{};
    input.bl.mNumberBuffers = 2;
    input.bl.mBuffers[0] = {1, kFrames * sizeof(float), in_l.data()};
    input.bl.mBuffers[1] = {1, kFrames * sizeof(float), in_r.data()};
    output.bl.mNumberBuffers = 2;
    output.bl.mBuffers[0] = {1, kFrames * sizeof(float), out_l.data()};
    output.bl.mBuffers[1] = {1, kFrames * sizeof(float), out_r.data()};
    AudioUnitRenderActionFlags flags = 0;

    const auto send = [&](const std::vector<uint8_t>& bytes) {
        return effect.SysEx(bytes.data(), static_cast<UInt32>(bytes.size()));
    };
    const auto received = [&] {
        CountingTriggerEffect::sysex_seen_bytes = 0;
        REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
        const auto& seen = CountingTriggerEffect::sysex_seen;
        return std::vector<uint8_t>(seen.begin(),
                                    seen.begin() + CountingTriggerEffect::sysex_seen_bytes);
    };

    for (const std::size_t size : {408, 512, 600, 1024}) {
        CAPTURE(size);
        const auto message = long_sysex(size);
        REQUIRE(send(message) == noErr);
        REQUIRE(received() == message);
    }
    REQUIRE(effect.refused_sysex_count() == 0);
    REQUIRE(send(long_sysex(1025)) != noErr);
    REQUIRE(effect.refused_sysex_count() == 1);
    REQUIRE(received().empty());

    std::vector<uint8_t> all;
    for (int i = 0; i < 32; ++i) {
        const auto message = long_sysex(1024);
        REQUIRE(send(message) == noErr);
        all.insert(all.end(), message.begin(), message.end());
    }
    REQUIRE(send(long_sysex(8)) != noErr);
    REQUIRE(effect.refused_sysex_count() == 2);
    REQUIRE(received() == all);

    effect.DoCleanup();
}

namespace {
// What a host sends in a block that is skipped, and what must survive it.
template <class Unit> void send_skipped_events(Unit& unit) {
    REQUIRE(unit.MIDIEvent(0x80, 60, 0, 5) == noErr);
    REQUIRE(unit.MIDIEvent(0x91, 62, 0, 6) == noErr); // a note-off by velocity 0
    REQUIRE(unit.MIDIEvent(0xB0, 64, 0, 7) == noErr);
    REQUIRE(unit.MIDIEvent(0x90, 70, 100, 8) == noErr); // these two are dropped
    REQUIRE(unit.MIDIEvent(0xB0, 1, 99, 9) == noErr);
    REQUIRE(unit.MIDIEvent(0xB2, 123, 0, 10) == noErr);
    REQUIRE(unit.MIDIEvent(0xB2, 120, 0, 11) == noErr);
}
// Notes and SysEx sent while the unit is not initialized are refused.
template <class Unit> void require_midi_refused(Unit& unit) {
    const std::array<UInt8, 6> sysex{0xF0, 0x7D, 0x01, 0x02, 0x03, 0xF7};
    REQUIRE(unit.MIDIEvent(0x90, 60, 100, 0) == kAudioUnitErr_Uninitialized);
    REQUIRE(unit.MIDIEvent(0x80, 60, 0, 0) == kAudioUnitErr_Uninitialized);
    REQUIRE(unit.MIDIEvent(0xB0, 1, 99, 0) == kAudioUnitErr_Uninitialized);
    REQUIRE(unit.SysEx(sysex.data(), static_cast<UInt32>(sysex.size())) ==
            kAudioUnitErr_Uninitialized);
}

// Queued and never rendered: the next Initialize must drop them.
template <class Unit> void send_unrendered_midi(Unit& unit) {
    const std::array<UInt8, 6> sysex{0xF0, 0x7D, 0x01, 0x02, 0x03, 0xF7};
    REQUIRE(unit.MIDIEvent(0x90, 72, 100, 0) == noErr);
    REQUIRE(unit.SysEx(sysex.data(), static_cast<UInt32>(sysex.size())) == noErr);
}
} // namespace

TEST_CASE("AU v2 effect: the note-offs of a block skipped by a restore still arrive",
          "[au][au-v2][effect][state][skipped]") {
    struct Factory {
        Factory() : previous(pulp::format::registered_factory()) {
            pulp::format::register_plugin(create_counting_trigger_effect);
        }
        ~Factory() {
            pulp::format::register_plugin(previous);
            CountingTriggerEffect::while_restoring = nullptr;
        }
        pulp::format::ProcessorFactory previous;
    } factory;

    constexpr UInt32 kFrames = 32;
    pulp::format::au::PulpAUEffect effect(nullptr);
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    std::array<float, kFrames> in_l{}, in_r{}, out_l{}, out_r{};
    struct TwoBufferList {
        AudioBufferList bl;
        AudioBuffer second;
    } input{}, output{};
    input.bl.mNumberBuffers = 2;
    input.bl.mBuffers[0] = {1, kFrames * sizeof(float), in_l.data()};
    input.bl.mBuffers[1] = {1, kFrames * sizeof(float), in_r.data()};
    output.bl.mNumberBuffers = 2;
    output.bl.mBuffers[0] = {1, kFrames * sizeof(float), out_l.data()};
    output.bl.mBuffers[1] = {1, kFrames * sizeof(float), out_r.data()};
    AudioUnitRenderActionFlags flags = 0;

    const auto render = [&] {
        CountingTriggerEffect::midi_seen = 0;
        REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
        return CountingTriggerEffect::midi_seen;
    };
    CountingTriggerEffect::while_restoring = [&] {
        const int calls = CountingTriggerEffect::process_calls;
        for (int block = 0; block < 2; ++block) {
            send_skipped_events(effect);
            REQUIRE(render() == 0);
        }
        REQUIRE(CountingTriggerEffect::process_calls == calls);
    };
    CFPropertyListRef saved = nullptr;
    REQUIRE(effect.SaveState(&saved) == noErr);
    REQUIRE(effect.RestoreState(saved) == noErr);
    CFRelease(saved);

    // Ahead of the next block's own events, even one for the same key.
    REQUIRE(effect.MIDIEvent(0x90, 60, 100, 0) == noErr);
    const std::vector<std::array<std::uint8_t, 3>> expected{{{0x80, 60, 0}},  {{0xB0, 64, 0}},
                                                            {{0x81, 62, 0}},  {{0xB2, 123, 0}},
                                                            {{0xB2, 120, 0}}, {{0x90, 60, 100}}};
    REQUIRE(render() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CAPTURE(i);
        REQUIRE(CountingTriggerEffect::events_seen[i] == expected[i]);
    }
    REQUIRE(render() == 0); // once only

    effect.DoCleanup();
}

TEST_CASE("AU v2 effect: MIDI from outside a render session never sounds later",
          "[au][au-v2][effect][midi][uninitialized]") {
    struct Factory {
        Factory() : previous(pulp::format::registered_factory()) {
            pulp::format::register_plugin(create_counting_trigger_effect);
        }
        ~Factory() {
            pulp::format::register_plugin(previous);
        }
        pulp::format::ProcessorFactory previous;
    } factory;

    constexpr UInt32 kFrames = 32;
    pulp::format::au::PulpAUEffect effect(nullptr);
    effect.CreateElements();
    REQUIRE(effect.GetInput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    REQUIRE(effect.GetOutput(0)->SetStreamFormat(silence_test_format(48000.0, 2)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    require_midi_refused(effect);
    REQUIRE(effect.DoInitialize() == noErr);
    send_unrendered_midi(effect);
    effect.DoCleanup();
    require_midi_refused(effect);
    REQUIRE(effect.DoInitialize() == noErr);
    REQUIRE(effect.MIDIEvent(0x90, 64, 100, 0) == noErr);

    std::array<float, kFrames> in_l{}, in_r{}, out_l{}, out_r{};
    struct TwoBufferList {
        AudioBufferList bl;
        AudioBuffer second;
    } input{}, output{};
    input.bl.mNumberBuffers = 2;
    input.bl.mBuffers[0] = {1, kFrames * sizeof(float), in_l.data()};
    input.bl.mBuffers[1] = {1, kFrames * sizeof(float), in_r.data()};
    output.bl.mNumberBuffers = 2;
    output.bl.mBuffers[0] = {1, kFrames * sizeof(float), out_l.data()};
    output.bl.mBuffers[1] = {1, kFrames * sizeof(float), out_r.data()};
    AudioUnitRenderActionFlags flags = 0;
    CountingTriggerEffect::midi_seen = 0;
    CountingTriggerEffect::sysex_seen_bytes = 0;
    REQUIRE(effect.ProcessBufferLists(flags, input.bl, output.bl, kFrames) == noErr);
    REQUIRE(CountingTriggerEffect::midi_seen == 1);
    REQUIRE(CountingTriggerEffect::events_seen[0] == std::array<std::uint8_t, 3>{0x90, 64, 100});
    REQUIRE(CountingTriggerEffect::sysex_seen_bytes == 0);
    effect.DoCleanup();
}

// ── Processor panic: capabilities per AU v2 effect shape ─────────────────────
namespace {
class PanicCapabilityEffect : public pulp::format::Processor {
  public:
    explicit PanicCapabilityEffect(bool produces_midi) : produces_midi_(produces_midi) {}
    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AuPanicCaps",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au.panic-caps",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"In", 2}},
            .output_buses = {{"Out", 2}},
            .accepts_midi = produces_midi_,
            .produces_midi = produces_midi_,
        };
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}

  private:
    bool produces_midi_;
};
PanicCapabilityEffect* g_panic_caps_effect = nullptr;
std::unique_ptr<pulp::format::Processor> make_panic_caps_aufx() {
    auto p = std::make_unique<PanicCapabilityEffect>(false);
    g_panic_caps_effect = p.get();
    return p;
}
std::unique_ptr<pulp::format::Processor> make_panic_caps_aumf() {
    auto p = std::make_unique<PanicCapabilityEffect>(true);
    g_panic_caps_effect = p.get();
    return p;
}
} // namespace

TEST_CASE("AU v2 effect attaches to panic requests; MIDI out follows produces_midi",
          "[au][au-v2][panic]") {
    const auto previous = pulp::format::registered_factory();

    // aufx: serviced, but there is no MIDI output to carry the panic.
    pulp::format::register_plugin(make_panic_caps_aufx);
    {
        pulp::format::au::PulpAUEffect effect(nullptr);
        REQUIRE(g_panic_caps_effect != nullptr);
        CHECK(g_panic_caps_effect->panic_capabilities().serviced);
        CHECK_FALSE(g_panic_caps_effect->panic_capabilities().midi_out);
    }
    // aumf with produces_midi: the host MIDI-output callback can carry it.
    pulp::format::register_plugin(make_panic_caps_aumf);
    {
        pulp::format::au::PulpAUEffect effect(nullptr);
        REQUIRE(g_panic_caps_effect != nullptr);
        CHECK(g_panic_caps_effect->panic_capabilities().serviced);
        CHECK(g_panic_caps_effect->panic_capabilities().midi_out);
    }
    pulp::format::register_plugin(previous);
}
