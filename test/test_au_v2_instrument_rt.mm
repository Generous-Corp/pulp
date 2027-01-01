// AU v2 instrument (aumu) render-path RT-safety guard.
//
// Task 1.3 (planning/2026-07-08-remaining-open-items-implementation-plan.md
// §1.3): the AU-v2 instrument adapter wraps `Processor::process()` in a
// `pulp::runtime::ScopedNoAlloc` inside `PulpAUInstrument::Render`
// (au_v2_instrument.cpp). This test drives the real MusicDeviceBase render
// entry point for one steady-state block and asserts the audio callback
// neither allocates nor takes a blocking lock.
//
// Mechanism (see test/harness/scoped_rt_process_probe.hpp): built with
// PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1 and linked against the trap TU
// (test/native_components/rt_intercept_test_support.cpp), `ScopedRtProcessProbe`
// enters an always-on RtNoAllocScope whose strong operator-new / pthread-lock
// overrides ABORT the process if an allocation or blocking lock is attempted in
// scope. A regression that made the instrument render path allocate (or removed
// the production guard so a locking Processor::process slipped through) would
// SIGABRT here.
//
// The first render call is warm-up: the SDK output element lazily allocates its
// IO buffer inside PrepareBuffer and `output_ptrs_` resizes once. Those are the
// adapter's one-time setup allocations and live OUTSIDE the probe scope, exactly
// as they would on a host's first audio callback. The measured call is the
// steady-state block, where the render path must be allocation/lock-free.

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <pulp/format/au_v2_instrument.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/registry.hpp>

#import <AudioToolbox/AudioToolbox.h>

#include "harness/scoped_rt_process_probe.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace pulp;

namespace {

class RtInstrumentProcessor;
RtInstrumentProcessor* g_last_rt_processor = nullptr;

// Minimal RT-safe instrument: no audio input, stereo output, one param. Its
// process() writes a constant to every output sample — real per-sample work
// that touches no heap and takes no lock, so a clean render path passes and a
// regression that allocates inside the guarded scope trips the trap.
class RtInstrumentProcessor : public format::Processor {
  public:
    RtInstrumentProcessor() {
        g_last_rt_processor = this;
    }
    ~RtInstrumentProcessor() override {
        if (g_last_rt_processor == this)
            g_last_rt_processor = nullptr;
    }

    struct SeenMidi {
        std::array<std::uint8_t, 3> bytes{};
        std::int32_t offset = 0;
    };
    // Events delivered to the most recent process() call, in delivery order.
    std::array<SeenMidi, 32> seen_midi{};
    std::size_t seen_midi_count = 0;

    // A restore that meets a render, the way a host makes one: the hook renders
    // from inside deserialize_plugin_state(), so that block must be skipped.
    static inline std::function<void()> while_restoring;
    std::vector<std::uint8_t> serialize_plugin_state() const override {
        return while_restoring ? std::vector<std::uint8_t>{1} : std::vector<std::uint8_t>{};
    }
    bool deserialize_plugin_state(std::span<const std::uint8_t>) override {
        if (while_restoring)
            while_restoring();
        return true;
    }

    // Panic requests serviced by the adapter before a block.
    int panic_calls = 0;
    void on_panic(format::PanicMode) override {
        ++panic_calls;
    }

    std::array<UInt8, 1024> observed_sysex{};
    std::size_t observed_sysex_size = 0;

    format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUInstrumentRtTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-instrument-rt",
            .version = "1.0.0",
            .category = format::PluginCategory::Instrument,
            .input_buses = {},
            .output_buses = {{"Audio Out", 2}},
            .accepts_midi = true,
        };
    }

    void define_parameters(state::StateStore& store) override {
        store.add_parameter({
            .id = 1,
            .name = "Level",
            .unit = "",
            .range = {0.0f, 1.0f, 0.5f, 0.01f},
        });
    }

    void prepare(const format::PrepareContext&) override {}

    void process(audio::BufferView<float>& output, const audio::BufferView<const float>&,
                 midi::MidiBuffer& midi_in, midi::MidiBuffer&,
                 const format::ProcessContext&) override {
        // Exercise the two bounded payload sizes observed on the Nodal AU
        // path: 139-byte program and 715-byte performance messages. Capture
        // every delivered payload into fixed storage so the test can prove
        // byte-for-byte delivery, including reuse of the pooled payload after
        // the shorter program message. The packets are shape-only fixtures,
        // not decoded Nodal dumps.
        seen_midi_count = 0;
        for (const auto& ev : midi_in) {
            if (seen_midi_count == seen_midi.size())
                break;
            auto& slot = seen_midi[seen_midi_count++];
            slot.bytes = {ev.data()[0], ev.data()[1], ev.data()[2]};
            slot.offset = ev.sample_offset;
        }
        bool valid_program_dump = false;
        for (const auto& sysex : midi_in.sysex()) {
            observed_sysex_size = sysex.data.size();
            std::copy(sysex.data.begin(), sysex.data.end(), observed_sysex.begin());
            valid_program_dump = (sysex.data.size() == 139 || sysex.data.size() == 715) &&
                                 sysex.data.front() == 0xF0 && sysex.data.back() == 0xF7;
            if (valid_program_dump)
                break;
        }
        const float level = valid_program_dump ? state().get_value(1) : 0.0f;
        for (std::size_t c = 0; c < output.num_channels(); ++c) {
            float* dst = output.channel_ptr(c);
            for (std::size_t n = 0; n < output.num_samples(); ++n) {
                dst[n] = level;
            }
        }
    }

    void process(format::ProcessBuffers& audio,
                 midi::MidiBuffer& midi_in,
                 midi::MidiBuffer& midi_out,
                 const format::ProcessContext& context) override {
        auto* out = audio.main_output();
        audio::BufferView<const float> empty_input;
        if (out) {
            process(*out, empty_input, midi_in, midi_out, context);
        }
    }
};

std::unique_ptr<format::Processor> create_rt_instrument() {
    return std::make_unique<RtInstrumentProcessor>();
}

// Scoped swap of the global processor factory (mirrors test_au_plugin_state.mm).
struct ScopedFactoryRegistration {
    explicit ScopedFactoryRegistration(format::ProcessorFactory factory)
        : previous(format::registered_factory()) {
        format::register_plugin(factory);
    }
    ~ScopedFactoryRegistration() {
        format::register_plugin(previous);
        RtInstrumentProcessor::while_restoring = nullptr;
    }
    format::ProcessorFactory previous;
};

// Canonical non-interleaved 32-bit float stream format.
AudioStreamBasicDescription make_float_format(double sample_rate,
                                              UInt32 channels) {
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

}  // namespace

TEST_CASE("AU v2 instrument Render path is allocation/lock-free",
          "[au][au-v2][instrument][rt-safety]") {
    ScopedFactoryRegistration registration(create_rt_instrument);

    constexpr double kSampleRate = 48000.0;
    constexpr UInt32 kChannels = 2;
    constexpr UInt32 kFrames = 256;

    format::au::PulpAUInstrument instrument(nullptr);

    // A directly-constructed AUBase never gets the SDK dispatch's
    // PostConstructorInternal(), so create the I/O elements ourselves before
    // touching the output bus (host construction does this implicitly).
    instrument.CreateElements();

    // Configure the output element format and the render-block ceiling, then
    // initialize (prepares the Processor at the element's rate/width).
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(
                make_float_format(kSampleRate, kChannels)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    // DoInitialize (not the bare virtual Initialize) runs the adapter's
    // Initialize() AND ReallocateBuffers() + flips the initialized flag, so the
    // output element's IO buffer is allocated at max_frames and Render is
    // permitted — this is the sequence the SDK dispatch runs for a host.
    REQUIRE(instrument.DoInitialize() == noErr);

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    timestamp.mSampleTime = 0;

    // Warm-up: first render lazily allocates the SDK IO buffer + output_ptrs_
    // (adapter one-time setup, outside the RT contract). A second warm-up call
    // proves those allocations are not repeated.
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);

    // Measured steady-state block: the whole Render body — MIDI drain, context
    // build, and the guarded Processor::process — must not allocate or lock.
    OSStatus render_status = noErr;
    std::size_t allocation_count = 0;
    {
        pulp::test::ScopedRtProcessProbe probe;
        render_status = instrument.Render(flags, timestamp, kFrames);
        allocation_count = probe.allocation_count();
    }
    REQUIRE(render_status == noErr);
    REQUIRE(allocation_count == 0);

    instrument.DoCleanup();
}

TEST_CASE("AU v2 instrument delivers MusicDeviceSysEx to the audio processor",
          "[au][au-v2][instrument][sysex]") {
    ScopedFactoryRegistration registration(create_rt_instrument);

    constexpr double kSampleRate = 48000.0;
    constexpr UInt32 kChannels = 2;
    constexpr UInt32 kFrames = 256;
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(make_float_format(kSampleRate, kChannels)) ==
            noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    timestamp.mSampleTime = 0;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);

    REQUIRE(g_last_rt_processor != nullptr);
    std::vector<UInt8> valid_dump(139);
    for (std::size_t i = 1; i + 1 < valid_dump.size(); ++i)
        valid_dump[i] = static_cast<UInt8>((i * 37 + 11) & 0x7F);
    valid_dump.front() = 0xF0;
    valid_dump.back() = 0xF7;
    REQUIRE(instrument.SysEx(valid_dump.data(), static_cast<UInt32>(valid_dump.size())) == noErr);
    OSStatus render_status = noErr;
    std::size_t allocation_count = 0;
    {
        pulp::test::ScopedRtProcessProbe probe;
        render_status = instrument.Render(flags, timestamp, kFrames);
        allocation_count = probe.allocation_count();
    }
    REQUIRE(render_status == noErr);
    REQUIRE(allocation_count == 0);
    const auto& audible = instrument.GetOutput(0)->GetBufferList();
    REQUIRE(audible.mNumberBuffers == kChannels);
    REQUIRE(static_cast<const float*>(audible.mBuffers[0].mData)[0] == Catch::Approx(0.5f));
    REQUIRE(g_last_rt_processor->observed_sysex_size == valid_dump.size());
    REQUIRE(std::equal(valid_dump.begin(), valid_dump.end(),
                       g_last_rt_processor->observed_sysex.begin()));

    // The adapter forwards arbitrary callback bytes. This malformed shape is
    // retained here to prove the test processor rejects it, rather than to
    // claim that the adapter validates or drops it.
    const std::array<UInt8, 3> malformed{{0xF0, 0x01, 0xF7}};
    REQUIRE(instrument.SysEx(malformed.data(), malformed.size()) == noErr);
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    const auto& silent = instrument.GetOutput(0)->GetBufferList();
    REQUIRE(static_cast<const float*>(silent.mBuffers[0].mData)[0] == Catch::Approx(0.0f));
    REQUIRE(g_last_rt_processor->observed_sysex_size == malformed.size());
    REQUIRE(std::equal(malformed.begin(), malformed.end(),
                       g_last_rt_processor->observed_sysex.begin()));

    // The performance-shaped dump is larger than the program dump and must
    // survive the same callback path without truncation.
    std::vector<UInt8> performance_dump(715);
    for (std::size_t i = 1; i + 1 < performance_dump.size(); ++i)
        performance_dump[i] = static_cast<UInt8>((i * 53 + 7) & 0x7F);
    performance_dump.front() = 0xF0;
    performance_dump.back() = 0xF7;
    REQUIRE(instrument.SysEx(performance_dump.data(),
                             static_cast<UInt32>(performance_dump.size())) == noErr);
    {
        pulp::test::ScopedRtProcessProbe probe;
        REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
        REQUIRE(probe.allocation_count() == 0);
    }
    const auto& performance = instrument.GetOutput(0)->GetBufferList();
    REQUIRE(static_cast<const float*>(performance.mBuffers[0].mData)[0] == Catch::Approx(0.5f));
    REQUIRE(g_last_rt_processor->observed_sysex_size == performance_dump.size());
    REQUIRE(std::equal(performance_dump.begin(), performance_dump.end(),
                       g_last_rt_processor->observed_sysex.begin()));

    // The longest message taken in still arrives whole.
    std::vector<UInt8> longest(1024, 0x05);
    longest.front() = 0xF0;
    longest.back() = 0xF7;
    REQUIRE(instrument.SysEx(longest.data(), static_cast<UInt32>(longest.size())) == noErr);
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(g_last_rt_processor->observed_sysex_size == longest.size());
    REQUIRE(
        std::equal(longest.begin(), longest.end(), g_last_rt_processor->observed_sysex.begin()));

    std::vector<UInt8> oversized(1025, 0x03);
    oversized.front() = 0xF0;
    oversized.back() = 0xF7;
    REQUIRE(instrument.refused_sysex_count() == 0);
    REQUIRE(instrument.SysEx(oversized.data(), static_cast<UInt32>(oversized.size())) ==
            kAudio_ParamError);
    REQUIRE(instrument.refused_sysex_count() == 1);

    // A full lock-free mailbox must fail closed as well; success cannot mean
    // that a patch was silently dropped.
    for (int i = 0; i < 32; ++i) {
        REQUIRE(instrument.SysEx(valid_dump.data(), static_cast<UInt32>(valid_dump.size())) ==
                noErr);
    }
    REQUIRE(instrument.SysEx(valid_dump.data(), static_cast<UInt32>(valid_dump.size())) ==
            kAudio_ParamError);
    REQUIRE(instrument.refused_sysex_count() == 2);
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);

    instrument.DoCleanup();
}

TEST_CASE("AU v2 instrument keeps the note-offs of a block skipped by a restore",
          "[au][au-v2][instrument][state][skipped]") {
    ScopedFactoryRegistration registration(create_rt_instrument);
    constexpr UInt32 kFrames = 256;
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(make_float_format(48000.0, 2)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);
    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(g_last_rt_processor != nullptr);

    RtInstrumentProcessor::while_restoring = [&] {
        g_last_rt_processor->seen_midi_count = 99; // untouched by a skipped block
        for (int block = 0; block < 2; ++block) {
            send_skipped_events(instrument);
            OSStatus status = noErr;
            {
                pulp::test::ScopedRtProcessProbe probe;
                status = instrument.Render(flags, timestamp, kFrames);
            }
            REQUIRE(status == noErr);
        }
        REQUIRE(g_last_rt_processor->seen_midi_count == 99);
    };
    CFPropertyListRef saved = nullptr;
    REQUIRE(instrument.SaveState(&saved) == noErr);
    REQUIRE(instrument.RestoreState(saved) == noErr);
    CFRelease(saved);

    // Ahead of the next block's own events, even one for the same key.
    REQUIRE(instrument.MIDIEvent(0x90, 60, 100, 0) == noErr);
    std::size_t allocations = 0;
    OSStatus status = noErr;
    {
        pulp::test::ScopedRtProcessProbe probe;
        status = instrument.Render(flags, timestamp, kFrames);
        allocations = probe.allocation_count();
    }
    REQUIRE(status == noErr);
    REQUIRE(allocations == 0);
    const std::vector<std::array<std::uint8_t, 3>> expected{{{0x80, 60, 0}},  {{0xB0, 64, 0}},
                                                            {{0x81, 62, 0}},  {{0xB2, 123, 0}},
                                                            {{0xB2, 120, 0}}, {{0x90, 60, 100}}};
    REQUIRE(g_last_rt_processor->seen_midi_count == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CAPTURE(i);
        REQUIRE(g_last_rt_processor->seen_midi[i].bytes == expected[i]);
        REQUIRE(g_last_rt_processor->seen_midi[i].offset == 0);
    }
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(g_last_rt_processor->seen_midi_count == 0); // once only

    instrument.DoCleanup();
}

TEST_CASE("AU v2 instrument: MIDI from outside a render session never sounds later",
          "[au][au-v2][instrument][midi][uninitialized]") {
    ScopedFactoryRegistration registration(create_rt_instrument);
    constexpr UInt32 kFrames = 256;
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(make_float_format(48000.0, 2)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    require_midi_refused(instrument);
    REQUIRE(instrument.DoInitialize() == noErr);
    send_unrendered_midi(instrument);
    instrument.DoCleanup();
    require_midi_refused(instrument);
    REQUIRE(instrument.DoInitialize() == noErr);
    REQUIRE(instrument.MIDIEvent(0x90, 64, 100, 0) == noErr);

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(g_last_rt_processor != nullptr);
    REQUIRE(g_last_rt_processor->seen_midi_count == 1);
    REQUIRE(g_last_rt_processor->seen_midi[0].bytes == std::array<std::uint8_t, 3>{0x90, 64, 100});
    REQUIRE(g_last_rt_processor->observed_sysex_size == 0);
    instrument.DoCleanup();
}

TEST_CASE("AU v2 instrument delivers non-note channel-voice MIDI to the processor",
          "[au][au-v2][instrument][midi]") {
    ScopedFactoryRegistration registration(create_rt_instrument);

    constexpr double kSampleRate = 48000.0;
    constexpr UInt32 kChannels = 2;
    constexpr UInt32 kFrames = 256;
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(make_float_format(kSampleRate, kChannels)) ==
            noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    timestamp.mSampleTime = 0;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(g_last_rt_processor != nullptr);

    struct Sent {
        UInt32 status, d1, d2, offset;
    };
    // Ascending offsets so the processor sees delivery order after sorting.
    const std::array<Sent, 9> sent{{
        {0xB0, 1, 100, 4},      // mod wheel, ch 0
        {0xB1, 64, 127, 8},     // sustain, ch 1
        {0xB2, 0, 3, 12},       // bank select MSB, ch 2
        {0xB2, 32, 5, 16},      // bank select LSB, ch 2
        {0xC2, 9, 0, 20},       // program change, ch 2
        {0xE3, 0x10, 0x60, 24}, // pitch bend, ch 3
        {0xD4, 70, 0, 28},      // channel pressure, ch 4
        {0xA5, 60, 80, 32},     // polyphonic pressure, ch 5
        {0x96, 62, 90, 36},     // note on, ch 6 (existing path, unchanged)
    }};
    for (const auto& m : sent)
        REQUIRE(instrument.MIDIEvent(m.status, m.d1, m.d2, m.offset) == noErr);

    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    const auto& seen = *g_last_rt_processor;
    REQUIRE(seen.seen_midi_count == sent.size());
    for (std::size_t i = 0; i < sent.size(); ++i) {
        INFO("event " << i);
        CHECK(seen.seen_midi[i].bytes[0] == sent[i].status);
        CHECK(seen.seen_midi[i].bytes[1] == sent[i].d1);
        CHECK(seen.seen_midi[i].bytes[2] == sent[i].d2);
        CHECK(seen.seen_midi[i].offset == static_cast<std::int32_t>(sent[i].offset));
    }

    // Velocity-0 note-on is still delivered as a note-off.
    REQUIRE(instrument.MIDIEvent(0x90, 60, 0, 2) == noErr);
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(seen.seen_midi_count == 1);
    CHECK(seen.seen_midi[0].bytes[0] == 0x80);
    CHECK(seen.seen_midi[0].bytes[1] == 60);

    instrument.DoCleanup();
}

TEST_CASE("AU v2 instrument services panic requests as a voice reset without MIDI out",
          "[au][au-v2][instrument][panic]") {
    ScopedFactoryRegistration registration(create_rt_instrument);

    constexpr double kSampleRate = 48000.0;
    constexpr UInt32 kChannels = 2;
    constexpr UInt32 kFrames = 256;
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(make_float_format(kSampleRate, kChannels)) ==
            noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);
    REQUIRE(g_last_rt_processor != nullptr);

    // aumu without produces_midi: requests are serviced, but nothing is declared
    // for the host MIDI-output callback to carry.
    const auto caps = g_last_rt_processor->panic_capabilities();
    CHECK(caps.serviced);
    CHECK_FALSE(caps.midi_out);

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    timestamp.mSampleTime = 0;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    CHECK(g_last_rt_processor->panic_calls == 0);

    g_last_rt_processor->request_panic();
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    CHECK(g_last_rt_processor->panic_calls == 1);
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    CHECK(g_last_rt_processor->panic_calls == 1);

    instrument.DoCleanup();
}

// ── Instrument with audio input ───────────────────────────────────────────

namespace {

struct InputObservation {
    int calls = 0;
    std::size_t input_channels = 0;
    bool sidechain_present = false;
    std::size_t sidechain_channels = 0;
};
InputObservation g_input_seen;

// Instrument that also processes audio: main input left channel to output
// left, side-chain last channel to output right, so the test can prove which
// element reached which bus from the rendered samples alone.
class InputInstrumentProcessor : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUInstrumentInputTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-instrument-input",
            .version = "1.0.0",
            .category = format::PluginCategory::Instrument,
            .input_buses = {{"Main In", 2, true}, {"Side Chain", 2, true}},
            .output_buses = {{"Audio Out", 2}},
            .accepts_midi = true,
        };
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>& output, const audio::BufferView<const float>& input,
                 midi::MidiBuffer&, midi::MidiBuffer&, const format::ProcessContext&) override {
        ++g_input_seen.calls;
        g_input_seen.input_channels = input.num_channels();
        const auto* sidechain = sidechain_input();
        g_input_seen.sidechain_present = sidechain != nullptr;
        g_input_seen.sidechain_channels = sidechain ? sidechain->num_channels() : 0;
        for (std::size_t c = 0; c < output.num_channels(); ++c) {
            float* dst = output.channel_ptr(c);
            const float* src = nullptr;
            if (c == 0 && input.num_channels() > 0)
                src = input.channel_ptr(0);
            if (c == 1 && sidechain && sidechain->num_channels() > 0)
                src = sidechain->channel_ptr(sidechain->num_channels() - 1);
            for (std::size_t n = 0; n < output.num_samples(); ++n)
                dst[n] = src ? src[n] : 0.0f;
        }
    }
};

std::unique_ptr<format::Processor> create_input_instrument() {
    return std::make_unique<InputInstrumentProcessor>();
}

struct InputSource {
    float scale = 1.0f;
    int pulls = 0;
    UInt32 last_bus = 0;
};

OSStatus fill_input(void* ref, AudioUnitRenderActionFlags* flags, const AudioTimeStamp*, UInt32 bus,
                    UInt32 frames, AudioBufferList* io) {
    auto* source = static_cast<InputSource*>(ref);
    ++source->pulls;
    source->last_bus = bus;
    // A silent upstream must not mark the instrument's own output silent.
    *flags |= kAudioUnitRenderAction_OutputIsSilence;
    for (UInt32 c = 0; c < io->mNumberBuffers; ++c) {
        auto* dst = static_cast<float*>(io->mBuffers[c].mData);
        for (UInt32 n = 0; n < frames; ++n)
            dst[n] = static_cast<float>(n + 1 + 100 * c) * source->scale;
    }
    return noErr;
}

void install_input_callback(format::au::PulpAUInstrument& instrument, AudioUnitElement element,
                            InputSource* source) {
    AURenderCallbackStruct cb{fill_input, source};
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_SetRenderCallback,
                                           kAudioUnitScope_Input, element, &cb,
                                           sizeof(cb)) == noErr);
}

std::string input_element_name(format::au::PulpAUInstrument& instrument, AudioUnitElement element) {
    CFStringRef name = nullptr;
    if (instrument.DispatchGetProperty(kAudioUnitProperty_ElementName, kAudioUnitScope_Input,
                                       element, &name) != noErr ||
        name == nullptr)
        return {};
    char buffer[128] = {};
    CFStringGetCString(name, buffer, sizeof(buffer), kCFStringEncodingUTF8);
    CFRelease(name);
    return buffer;
}

} // namespace

TEST_CASE("AU v2 instrument with declared inputs exposes a main and a Side Chain element",
          "[au][au-v2][instrument][sidechain]") {
    ScopedFactoryRegistration registration(create_input_instrument);
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();

    UInt32 count = 0;
    REQUIRE(instrument.DispatchGetProperty(kAudioUnitProperty_ElementCount, kAudioUnitScope_Input,
                                           0, &count) == noErr);
    REQUIRE(count == 2);
    REQUIRE(instrument.Input(0).GetStreamFormat().mChannelsPerFrame == 2);
    REQUIRE(instrument.Input(1).GetStreamFormat().mChannelsPerFrame == 2);
    REQUIRE(input_element_name(instrument, 1) == "Side Chain");

    // Capability table: unconnected rows first, then the matched pairs.
    const AUChannelInfo* info = nullptr;
    const UInt32 pairs = instrument.SupportedNumChannels(&info);
    REQUIRE(pairs == 4);
    REQUIRE(info[0].inChannels == 0);
    REQUIRE(info[3].inChannels == 2);
    REQUIRE(info[3].outChannels == 2);
}

TEST_CASE("AU v2 instrument without declared inputs keeps zero input elements",
          "[au][au-v2][instrument][sidechain]") {
    ScopedFactoryRegistration registration(create_rt_instrument);
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    UInt32 count = 0;
    REQUIRE(instrument.DispatchGetProperty(kAudioUnitProperty_ElementCount, kAudioUnitScope_Input,
                                           0, &count) == noErr);
    REQUIRE(count == 0);
}

TEST_CASE("AU v2 instrument delivers connected main and side-chain input to the processor",
          "[au][au-v2][instrument][sidechain][render]") {
    ScopedFactoryRegistration registration(create_input_instrument);

    constexpr double kSampleRate = 48000.0;
    constexpr UInt32 kFrames = 64;
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    const auto format = make_float_format(kSampleRate, 2);
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                           0, &format, sizeof(format)) == noErr);
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                           1, &format, sizeof(format)) == noErr);
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(format) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);

    InputSource main_source{.scale = 1.0f};
    InputSource sidechain_source{.scale = 1000.0f};
    install_input_callback(instrument, 0, &main_source);
    install_input_callback(instrument, 1, &sidechain_source);

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    timestamp.mSampleTime = 0;

    g_input_seen = {};
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(main_source.pulls == 1);
    REQUIRE(main_source.last_bus == 0);
    REQUIRE(sidechain_source.pulls == 1);
    REQUIRE(sidechain_source.last_bus == 1);
    REQUIRE(g_input_seen.calls == 1);
    REQUIRE(g_input_seen.input_channels == 2);
    REQUIRE(g_input_seen.sidechain_present);
    REQUIRE(g_input_seen.sidechain_channels == 2);
    // The upstream silence flags stayed private to the pulls.
    REQUIRE((flags & kAudioUnitRenderAction_OutputIsSilence) == 0);

    const auto& out = instrument.GetOutput(0)->GetBufferList();
    REQUIRE(out.mNumberBuffers == 2);
    const auto* left = static_cast<const float*>(out.mBuffers[0].mData);
    const auto* right = static_cast<const float*>(out.mBuffers[1].mData);
    for (UInt32 n = 0; n < kFrames; ++n) {
        INFO("frame " << n);
        REQUIRE(left[n] == Catch::Approx(static_cast<float>(n + 1)));
        REQUIRE(right[n] == Catch::Approx(static_cast<float>(n + 101) * 1000.0f));
    }

    // Steady state: the pulls read into the elements' preallocated lists, so
    // the input path adds no allocation to the render.
    OSStatus render_status = noErr;
    std::size_t allocation_count = 0;
    {
        pulp::test::ScopedRtProcessProbe probe;
        render_status = instrument.Render(flags, timestamp, kFrames);
        allocation_count = probe.allocation_count();
    }
    REQUIRE(render_status == noErr);
    REQUIRE(allocation_count == 0);

    instrument.DoCleanup();
}

TEST_CASE("AU v2 instrument reports unconnected inputs as absent",
          "[au][au-v2][instrument][sidechain][render]") {
    ScopedFactoryRegistration registration(create_input_instrument);

    constexpr UInt32 kFrames = 64;
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(make_float_format(48000.0, 2)) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    g_input_seen = {};
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(g_input_seen.calls == 1);
    REQUIRE(g_input_seen.input_channels == 0);
    REQUIRE_FALSE(g_input_seen.sidechain_present);
    const auto& out = instrument.GetOutput(0)->GetBufferList();
    REQUIRE(static_cast<const float*>(out.mBuffers[0].mData)[3] == Catch::Approx(0.0f));

    instrument.DoCleanup();
}

TEST_CASE("AU v2 instrument refuses an input and output channel pair it does not advertise",
          "[au][au-v2][instrument][sidechain]") {
    ScopedFactoryRegistration registration(create_input_instrument);
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    UInt32 max_frames = 64;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    const auto configure = [&](UInt32 in_ch, UInt32 out_ch) {
        const auto in_format = make_float_format(48000.0, in_ch);
        const auto out_format = make_float_format(48000.0, out_ch);
        REQUIRE(instrument.Input(0).SetStreamFormat(in_format) == noErr);
        REQUIRE(instrument.GetOutput(0)->SetStreamFormat(out_format) == noErr);
    };
    // The table is {0,1} {0,2} {1,1} {2,2}: the pairs auval probes and the
    // unit must refuse are exactly the ones outside it.
    SECTION("3 in / 1 out is refused, as auval sets it") {
        configure(3, 1);
        REQUIRE(instrument.DoInitialize() == kAudioUnitErr_FormatNotSupported);
    }
    SECTION("1 in / 2 out is refused") {
        configure(1, 2);
        REQUIRE(instrument.DoInitialize() == kAudioUnitErr_FormatNotSupported);
    }
    SECTION("2 in / 2 out initializes") {
        configure(2, 2);
        REQUIRE(instrument.DoInitialize() == noErr);
        instrument.DoCleanup();
    }
    SECTION("0 in / 2 out initializes: the optional input left unconnected") {
        configure(0, 2);
        REQUIRE(instrument.DoInitialize() == noErr);
        instrument.DoCleanup();
    }
}

TEST_CASE("AU v2 instrument refuses stream format writes while it is initialized",
          "[au][au-v2][instrument][sidechain]") {
    // auval initializes at a supported pair, then writes an unsupported one
    // and initializes again; the second Initialize is a no-op on an
    // initialized unit, so the write itself has to be refused.
    ScopedFactoryRegistration registration(create_input_instrument);
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    UInt32 max_frames = 64;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    const auto stereo = make_float_format(48000.0, 2);
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                           0, &stereo, sizeof(stereo)) == noErr);
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output,
                                           0, &stereo, sizeof(stereo)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);
    const auto three = make_float_format(48000.0, 3);
    const auto mono = make_float_format(48000.0, 1);
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                           0, &three,
                                           sizeof(three)) == kAudioUnitErr_PropertyNotWritable);
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output,
                                           0, &mono,
                                           sizeof(mono)) == kAudioUnitErr_PropertyNotWritable);
    REQUIRE(instrument.Input(0).GetStreamFormat().mChannelsPerFrame == 2);
    REQUIRE(instrument.GetOutput(0)->GetStreamFormat().mChannelsPerFrame == 2);
    instrument.DoCleanup();
    // Uninitialized again, the write lands and Initialize judges it.
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                           0, &three, sizeof(three)) == noErr);
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output,
                                           0, &mono, sizeof(mono)) == noErr);
    REQUIRE(instrument.DoInitialize() == kAudioUnitErr_FormatNotSupported);
}

TEST_CASE("AU v2 instrument refuses a side-chain rate that differs from the output",
          "[au][au-v2][instrument][sidechain]") {
    ScopedFactoryRegistration registration(create_input_instrument);
    format::au::PulpAUInstrument instrument(nullptr);
    instrument.CreateElements();
    const auto main_format = make_float_format(48000.0, 2);
    const auto other_rate = make_float_format(44100.0, 2);
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                           0, &main_format, sizeof(main_format)) == noErr);
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(main_format) == noErr);
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                           1, &other_rate, sizeof(other_rate)) == noErr);
    UInt32 max_frames = 64;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);

    SECTION("a connected side chain at another rate is refused") {
        InputSource sidechain_source;
        install_input_callback(instrument, 1, &sidechain_source);
        REQUIRE(instrument.DoInitialize() == kAudioUnitErr_FormatNotSupported);
    }
    SECTION("an unconnected side chain is re-seeded to the output rate") {
        REQUIRE(instrument.DoInitialize() == noErr);
        REQUIRE(instrument.Input(1).GetStreamFormat().mSampleRate == 48000.0);
        instrument.DoCleanup();
    }
}

namespace {

int g_counted_factory_calls = 0;
std::size_t g_counted_inputs = 0;
std::size_t g_counted_outputs = 1;

// Descriptor shape is driven by globals so one factory covers every case.
class CountedShapeProcessor : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor d{
            .name = "AUInstrumentCountTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-instrument-count",
            .version = "1.0.0",
            .category = format::PluginCategory::Instrument,
            .input_buses = {},
            .output_buses = {},
            .accepts_midi = true,
        };
        for (std::size_t i = 0; i < g_counted_inputs; ++i)
            d.input_buses.push_back({i == 0 ? "Input" : "Side Chain", 2});
        for (std::size_t i = 0; i < g_counted_outputs; ++i)
            d.output_buses.push_back({"Out " + std::to_string(i), 2});
        return d;
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const format::ProcessContext&) override {}
};

std::unique_ptr<format::Processor> create_counted_shape() {
    ++g_counted_factory_calls;
    return std::make_unique<CountedShapeProcessor>();
}

UInt32 element_count(format::au::PulpAUInstrument& instrument, AudioUnitScope scope) {
    UInt32 count = 0;
    REQUIRE(instrument.DispatchGetProperty(kAudioUnitProperty_ElementCount, scope, 0, &count) ==
            noErr);
    return count;
}

} // namespace

TEST_CASE("AU v2 instrument constructs its processor exactly once",
          "[au][au-v2][instrument][construction]") {
    ScopedFactoryRegistration registration(create_counted_shape);
    constexpr std::size_t kCap = format::BusBufferSet::kMaxBuses;

    struct Shape {
        std::size_t inputs;
        std::size_t outputs;
        UInt32 expect_inputs;
        UInt32 expect_outputs;
    };
    const Shape shapes[] = {
        {0, 1, 0, 1},
        {1, 1, 1, 1},
        {2, 2, 2, 2},
        {0, kCap + 2, 0, static_cast<UInt32>(kCap)},
    };
    for (const auto& shape : shapes) {
        g_counted_inputs = shape.inputs;
        g_counted_outputs = shape.outputs;
        g_counted_factory_calls = 0;
        {
            format::au::PulpAUInstrument instrument(nullptr);
            instrument.CreateElements();
            CHECK(g_counted_factory_calls == 1);
            CHECK(element_count(instrument, kAudioUnitScope_Input) == shape.expect_inputs);
            CHECK(element_count(instrument, kAudioUnitScope_Output) == shape.expect_outputs);
        }
    }
    g_counted_inputs = 0;
    g_counted_outputs = 1;
}
