// VST3 adapter -> public Processor -> host event timeline traces.
//
// The real PulpVst3Processor is driven through IComponent / IAudioProcessor
// with an SDK ProcessContext. A Processor records the context and MIDI it
// receives; a test-side host binding advances one HostBlockTimeline from that
// context alone and projects the delivered events, as a graph-owning
// Processor would.

#include <catch2/catch_test_macros.hpp>

#include "support/note_velocity_cases.hpp"

#include <pulp/format/processor.hpp>
#include <pulp/format/vst3_adapter.hpp>
#include <pulp/host/graph_event_contract.hpp>
#include <pulp/host/host_event_timestamps.hpp>

#include <pluginterfaces/vst/ivstaudioprocessor.h>
#include <pluginterfaces/vst/ivstevents.h>
#include <pluginterfaces/vst/ivstprocesscontext.h>
#include <public.sdk/source/vst/hosting/eventlist.h>
#include <public.sdk/source/vst/hosting/parameterchanges.h>

#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

using namespace pulp;
using host::HostBlockBoundary;
using host::HostBlockTimeline;
using host::HostBlockWindow;
using host::HostEventIngress;
using host::HostEventRecord;
using host::HostEventResult;
using SdkContext = Steinberg::Vst::ProcessContext;

namespace {

constexpr int kMaxFrames = 256;

struct ObservedBlock {
    format::ProcessContext ctx;
    std::vector<std::int32_t> offsets;
    // Notes the probe still holds after this block, applying a requested
    // reset before the block's events as a voice-owning Processor would.
    std::size_t held = 0;
};

std::vector<ObservedBlock>* g_sink = nullptr;

class TimingProbe final : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor d;
        d.name = "PulpVst3TimingProbe";
        d.manufacturer = "PulpTest";
        d.bundle_id = "com.pulp.test.vst3-process-timing";
        d.version = "1.0.0";
        d.category = format::PluginCategory::Effect;
        d.input_buses = {{"In", 2}};
        d.output_buses = {{"Out", 2}};
        d.accepts_midi = true;
        return d;
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>& out, const audio::BufferView<const float>&,
                 midi::MidiBuffer& midi_in, midi::MidiBuffer&,
                 const format::ProcessContext& ctx) override {
        for (std::size_t ch = 0; ch < out.num_channels(); ++ch) {
            auto oc = out.channel(ch);
            for (std::size_t i = 0; i < out.num_samples(); ++i)
                oc[i] = 0.0f;
        }
        if (ctx.reset_requested)
            held_.clear();
        for (const auto& event : midi_in) {
            if (event.is_note_on())
                held_.insert(event.note());
            else if (event.is_note_off())
                held_.erase(event.note());
        }
        if (!g_sink)
            return;
        ObservedBlock block;
        block.ctx = ctx;
        for (const auto& event : midi_in)
            block.offsets.push_back(event.sample_offset);
        block.held = held_.size();
        g_sink->push_back(block);
    }

  private:
    std::set<int> held_;
};

std::unique_ptr<format::Processor> make_probe() {
    return std::make_unique<TimingProbe>();
}

class HostApp final : public Steinberg::Vst::IHostApplication {
  public:
    Steinberg::tresult PLUGIN_API getName(Steinberg::Vst::String128 name) override {
        const char* kName = "PulpTest";
        int i = 0;
        for (; kName[i]; ++i)
            name[i] = static_cast<Steinberg::Vst::TChar>(kName[i]);
        name[i] = 0;
        return Steinberg::kResultTrue;
    }
    Steinberg::tresult PLUGIN_API createInstance(Steinberg::TUID, Steinberg::TUID,
                                                 void** obj) override {
        if (obj)
            *obj = nullptr;
        return Steinberg::kNotImplemented;
    }
    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
        if (Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::Vst::IHostApplication::iid) ||
            Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::FUnknown::iid)) {
            *obj = static_cast<Steinberg::Vst::IHostApplication*>(this);
            return Steinberg::kResultTrue;
        }
        *obj = nullptr;
        return Steinberg::kNoInterface;
    }
    Steinberg::uint32 PLUGIN_API addRef() override {
        return 1;
    }
    Steinberg::uint32 PLUGIN_API release() override {
        return 1;
    }
};

struct Block {
    // Absent: the host supplies no ProcessContext at all.
    bool has_context = true;
    bool playing = true;
    // Absent: kContTimeValid is clear.
    std::optional<std::int64_t> continuous;
    std::int64_t project = 0;
    int frames = 64;
    std::vector<std::int32_t> event_offsets{};
    // Note-offs for the same key as the note-ons in `event_offsets`.
    std::vector<std::int32_t> note_off_offsets{};
};

struct Vst3Host {
    HostApp app;
    format::vst3::PulpVst3Processor processor{&make_probe};
    std::vector<ObservedBlock> observed;

    Vst3Host() {
        g_sink = &observed;
        REQUIRE(processor.initialize(&app) == Steinberg::kResultOk);
        Steinberg::Vst::ProcessSetup setup{};
        setup.processMode = Steinberg::Vst::kRealtime;
        setup.symbolicSampleSize = Steinberg::Vst::kSample32;
        setup.maxSamplesPerBlock = kMaxFrames;
        setup.sampleRate = 48000.0;
        REQUIRE(processor.setupProcessing(setup) == Steinberg::kResultOk);
        REQUIRE(processor.setActive(true) == Steinberg::kResultOk);
        // SingleComponentEffect answers kNotImplemented; the adapter keeps that
        // answer and only records the restart.
        (void)processor.setProcessing(true);
    }
    ~Vst3Host() {
        processor.setProcessing(false);
        processor.setActive(false);
        processor.terminate();
        g_sink = nullptr;
    }

    void run(const Block& block) {
        std::vector<float> in_l(static_cast<std::size_t>(block.frames));
        std::vector<float> in_r(in_l.size()), out_l(in_l.size()), out_r(in_l.size());
        float* inputs[2] = {in_l.data(), in_r.data()};
        float* outputs[2] = {out_l.data(), out_r.data()};
        Steinberg::Vst::AudioBusBuffers in_bus[1]{};
        in_bus[0].numChannels = 2;
        in_bus[0].channelBuffers32 = inputs;
        Steinberg::Vst::AudioBusBuffers out_bus[1]{};
        out_bus[0].numChannels = 2;
        out_bus[0].channelBuffers32 = outputs;

        Steinberg::Vst::ParameterChanges in_params;
        Steinberg::Vst::ParameterChanges out_params;
        Steinberg::Vst::EventList in_events(16);
        Steinberg::Vst::EventList out_events(16);
        for (const auto offset : block.event_offsets) {
            Steinberg::Vst::Event event{};
            event.type = Steinberg::Vst::Event::kNoteOnEvent;
            event.sampleOffset = offset;
            event.noteOn.channel = 0;
            event.noteOn.pitch = 60;
            event.noteOn.velocity = 0.8f;
            event.noteOn.noteId = -1;
            in_events.addEvent(event);
        }
        for (const auto offset : block.note_off_offsets) {
            Steinberg::Vst::Event event{};
            event.type = Steinberg::Vst::Event::kNoteOffEvent;
            event.sampleOffset = offset;
            event.noteOff.channel = 0;
            event.noteOff.pitch = 60;
            event.noteOff.velocity = 0.0f;
            event.noteOff.noteId = -1;
            in_events.addEvent(event);
        }

        SdkContext context{};
        context.sampleRate = 48000.0;
        context.state = (block.playing ? SdkContext::kPlaying : 0u) |
                        (block.continuous ? SdkContext::kContTimeValid : 0u);
        context.projectTimeSamples = block.project;
        context.continousTimeSamples = block.continuous.value_or(0);

        Steinberg::Vst::ProcessData data{};
        data.processMode = Steinberg::Vst::kRealtime;
        data.symbolicSampleSize = Steinberg::Vst::kSample32;
        data.numSamples = block.frames;
        data.numInputs = 1;
        data.numOutputs = 1;
        data.inputs = in_bus;
        data.outputs = out_bus;
        data.inputParameterChanges = &in_params;
        data.outputParameterChanges = &out_params;
        data.inputEvents = &in_events;
        data.outputEvents = &out_events;
        data.processContext = block.has_context ? &context : nullptr;
        REQUIRE(processor.process(data) == Steinberg::kResultOk);
    }
};

struct Binding {
    HostBlockTimeline timeline;
    HostEventIngress<64> ingress;
    std::uint64_t sequence = 0;

    HostBlockBoundary feed(const ObservedBlock& block,
                           std::vector<HostEventResult>* results = nullptr,
                           std::vector<std::int64_t>* projected = nullptr,
                           HostBlockWindow* window_out = nullptr) {
        HostBlockWindow window;
        REQUIRE(host::advance_from_context(timeline, block.ctx, window) ==
                HostEventResult::Accepted);
        REQUIRE(ingress.begin_block(window.epoch, window.sample_start, window.frames) ==
                HostEventResult::Accepted);
        for (const auto offset : block.offsets) {
            HostEventRecord record;
            auto result =
                host::make_record_from_block_offset(timeline, window, offset, 1, ++sequence,
                                                    midi::MidiEvent::note_on(0, 60, 100), record);
            if (result == HostEventResult::Accepted)
                result = ingress.publish(record);
            if (results)
                results->push_back(result);
        }
        std::array<HostEventRecord, 64> out{};
        std::size_t count = 0;
        REQUIRE(ingress.project(out, count) == HostEventResult::Accepted);
        if (projected)
            for (std::size_t i = 0; i < count; ++i)
                projected->push_back(out[i].absolute_sample);
        REQUIRE(ingress.end_block() == HostEventResult::Accepted);
        if (window_out)
            *window_out = window;
        return timeline.last_boundary();
    }
};

} // namespace

TEST_CASE("VST3 requests and publishes the continuous-time counter", "[process-timing][vst3]") {
    using PCR = Steinberg::Vst::IProcessContextRequirements;
    REQUIRE((format::vst3::kProcessContextRequirements & PCR::kNeedContinousTimeSamples) != 0);

    Vst3Host host;
    REQUIRE(host.observed.empty()); // activation warm-up is not an observed block
    host.run({.continuous = 4800, .project = 960});
    host.run({.continuous = 4864, .project = 1024});
    REQUIRE(host.observed.size() == 2);
    const auto& first = host.observed[0].ctx.timing;
    REQUIRE(first.discontinuity);
    REQUIRE(first.has_steady_sample);
    REQUIRE(first.steady_sample == 4800);
    REQUIRE(first.transport_sample == 960);
    REQUIRE(first.transport_moving);
    REQUIRE(first.playback_rate == format::PlaybackRate::Unknown);
    REQUIRE_FALSE(host.observed[1].ctx.timing.discontinuity);
    REQUIRE(host.observed[1].ctx.timing.transport_sample == host.observed[1].ctx.position_samples);

    // A processing restart is a discontinuity for exactly the next block.
    (void)host.processor.setProcessing(false);
    (void)host.processor.setProcessing(true);
    host.run({.continuous = 9000, .project = 2000});
    host.run({.continuous = 9064, .project = 2064});
    REQUIRE(host.observed[2].ctx.timing.discontinuity);
    REQUIRE_FALSE(host.observed[3].ctx.timing.discontinuity);
}

TEST_CASE("VST3 seeks, loops, stopped transport, gaps and clock changes",
          "[process-timing][vst3][boundaries]") {
    Vst3Host host;
    host.run({.continuous = 0, .project = 100});                      // activation
    host.run({.continuous = 64, .project = 164});                     // continuous
    host.run({.continuous = 128, .project = 7000});                   // seek while playing
    host.run({.continuous = 192, .project = 2000});                   // cycle wrap
    host.run({.playing = false, .continuous = 256, .project = 2064}); // stopped
    host.run({.playing = false, .continuous = 320, .project = 50});   // relocate stopped
    host.run({.playing = false, .continuous = 1000, .project = 50});  // host skipped
    host.run({.playing = false, .project = 50});                      // kContTimeValid drops out
    host.run({.has_context = false});                                 // no context at all
    REQUIRE(host.observed.size() == 9);
    REQUIRE_FALSE(host.observed[7].ctx.timing.has_steady_sample);
    REQUIRE_FALSE(host.observed[8].ctx.timing.has_transport_sample);

    Binding binding;
    std::vector<HostBlockBoundary> boundaries;
    for (const auto& block : host.observed)
        boundaries.push_back(binding.feed(block));
    REQUIRE(boundaries == std::vector<HostBlockBoundary>{
                              HostBlockBoundary::First, HostBlockBoundary::Continuous,
                              HostBlockBoundary::NewEpoch, HostBlockBoundary::NewEpoch,
                              HostBlockBoundary::Continuous, HostBlockBoundary::Continuous,
                              HostBlockBoundary::Gap, HostBlockBoundary::NewEpoch,
                              HostBlockBoundary::Continuous});
}

TEST_CASE("VST3 marks the block after a clamped tail discontinuous",
          "[process-timing][vst3][skipped]") {
    Vst3Host host;
    host.run({.has_context = false});
    host.run({.has_context = false, .frames = 2 * kMaxFrames}); // renders only kMaxFrames
    host.run({.has_context = false});
    host.run({.has_context = false});
    REQUIRE(host.observed.size() == 4);
    REQUIRE(host.observed[1].ctx.num_samples == kMaxFrames);
    REQUIRE_FALSE(host.observed[1].ctx.timing.discontinuity);
    // The Processor never saw the tail and there is no counter to measure it.
    REQUIRE(host.observed[2].ctx.timing.discontinuity);
    REQUIRE_FALSE(host.observed[3].ctx.timing.discontinuity);
}

TEST_CASE("VST3 timing projects identically for every block partition",
          "[process-timing][vst3][partition]") {
    const std::vector<std::int64_t> event_samples{0, 5, 63, 64, 130, 255};
    const std::vector<std::vector<int>> partitions{
        {256}, {64, 64, 64, 64}, {100, 100, 56}, {1, 127, 128}};
    std::vector<std::vector<std::int64_t>> projections;
    for (const auto& partition : partitions) {
        Vst3Host host;
        std::int64_t start = 0;
        for (const auto frames : partition) {
            Block block{.continuous = 10000 + start, .project = 480 + start, .frames = frames};
            for (const auto sample : event_samples)
                if (sample >= start && sample < start + frames)
                    block.event_offsets.push_back(static_cast<std::int32_t>(sample - start));
            host.run(block);
            start += frames;
        }
        Binding binding;
        std::vector<std::int64_t> projected;
        for (std::size_t i = 0; i < host.observed.size(); ++i) {
            const auto boundary = binding.feed(host.observed[i], nullptr, &projected);
            REQUIRE(boundary ==
                    (i == 0 ? HostBlockBoundary::First : HostBlockBoundary::Continuous));
        }
        projections.push_back(projected);
    }
    REQUIRE(projections.front() == event_samples);
    for (const auto& projection : projections)
        REQUIRE(projection == projections.front());
}

TEST_CASE("VST3 event offsets outside the block are refused, never clamped",
          "[process-timing][vst3][offsets]") {
    Vst3Host host;
    host.run({.continuous = 0,
              .project = 0,
              .frames = 32,
              .event_offsets = {-1, 0, 31, 32, std::numeric_limits<std::int32_t>::max()}});
    // Positive control: every offset in the block, nothing refused.
    host.run({.continuous = 32, .project = 32, .frames = 32, .event_offsets = {0, 15, 31}});
    REQUIRE(host.observed.size() == 2);
    // The adapter delivers only in-block offsets, unchanged, and counts the
    // three it refused. Nothing is moved to a block edge.
    REQUIRE(host.observed[0].offsets == std::vector<std::int32_t>{0, 31});
    REQUIRE(host.observed[0].ctx.timing.refused_events == 3);
    REQUIRE(host.observed[1].offsets == std::vector<std::int32_t>{0, 15, 31});
    REQUIRE(host.observed[1].ctx.timing.refused_events == 0);
    Binding binding;
    std::vector<HostEventResult> results;
    std::vector<std::int64_t> projected;
    (void)binding.feed(host.observed[0], &results, &projected);
    REQUIRE(results ==
            std::vector<HostEventResult>{HostEventResult::Accepted, HostEventResult::Accepted});
    REQUIRE(projected == std::vector<std::int64_t>{0, 31});
}

TEST_CASE("VST3 requests a reset after refusing a host event so no release is lost",
          "[process-timing][vst3][offsets][reset]") {
    Vst3Host host;
    // A note-on in the block and its release exactly at the end: the release
    // is refused, so this block leaves the note held.
    host.run({.continuous = 0,
              .project = 0,
              .frames = 32,
              .event_offsets = {0},
              .note_off_offsets = {32}});
    host.run({.continuous = 32, .project = 32, .frames = 32});
    host.run({.continuous = 64, .project = 64, .frames = 32});
    // A release in the unrendered tail of an oversized block is refused too.
    host.run({.continuous = 96, .project = 96, .frames = 32, .event_offsets = {0}});
    host.run({.continuous = 128,
              .project = 128,
              .frames = 2 * kMaxFrames,
              .note_off_offsets = {kMaxFrames + 1}});
    host.run({.continuous = 128 + 2 * kMaxFrames, .project = 128 + 2 * kMaxFrames, .frames = 32});
    // Negative control: an in-block release refuses nothing and requests no
    // reset.
    host.run({.continuous = 160 + 2 * kMaxFrames,
              .project = 160 + 2 * kMaxFrames,
              .frames = 32,
              .event_offsets = {0},
              .note_off_offsets = {31}});
    host.run({.continuous = 192 + 2 * kMaxFrames, .project = 192 + 2 * kMaxFrames, .frames = 32});
    REQUIRE(host.observed.size() == 8);

    // The refusing block itself is delivered as decoded, without a reset.
    CHECK(host.observed[0].offsets == std::vector<std::int32_t>{0});
    CHECK(host.observed[0].ctx.timing.refused_events == 1);
    CHECK_FALSE(host.observed[0].ctx.reset_requested);
    CHECK(host.observed[0].held == 1);
    // The next block carries the reset once, so the note is released there.
    CHECK(host.observed[1].ctx.reset_requested);
    CHECK(host.observed[1].held == 0);
    CHECK_FALSE(host.observed[2].ctx.reset_requested);

    CHECK(host.observed[3].held == 1);
    CHECK(host.observed[4].ctx.timing.refused_events == 1);
    CHECK(host.observed[4].held == 1);
    CHECK(host.observed[5].ctx.reset_requested);
    CHECK(host.observed[5].held == 0);

    CHECK(host.observed[6].ctx.timing.refused_events == 0);
    CHECK(host.observed[6].held == 0);
    CHECK_FALSE(host.observed[7].ctx.reset_requested);
}

TEST_CASE("VST3 events in the unrendered tail of an oversized block are refused",
          "[process-timing][vst3][offsets]") {
    Vst3Host host;
    host.run({.has_context = false,
              .frames = 2 * kMaxFrames,
              .event_offsets = {kMaxFrames - 1, kMaxFrames, 2 * kMaxFrames - 1}});
    REQUIRE(host.observed.size() == 1);
    REQUIRE(host.observed[0].ctx.num_samples == kMaxFrames);
    REQUIRE(host.observed[0].offsets == std::vector<std::int32_t>{kMaxFrames - 1});
    REQUIRE(host.observed[0].ctx.timing.refused_events == 2);
}

namespace {

int g_midi_effect_calls = 0;

// No audio bus in either direction, the usual shape of a MIDI effect.
class NoOutputBusProbe : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor d;
        d.name = "PulpVst3NoOutputProbe";
        d.manufacturer = "PulpTest";
        d.bundle_id = "com.pulp.test.vst3-no-output";
        d.version = "1.0.0";
        d.category = format::PluginCategory::MidiEffect;
        d.input_buses = {};
        d.output_buses = {};
        d.accepts_midi = true;
        d.produces_midi = true;
        return d;
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>& out, const audio::BufferView<const float>&,
                 midi::MidiBuffer& midi_in, midi::MidiBuffer& midi_out,
                 const format::ProcessContext&) override {
        if (out.num_channels() == 0)
            ++g_midi_effect_calls;
        for (const auto& event : midi_in)
            midi_out.add(event);
    }
};

std::unique_ptr<format::Processor> make_no_output_probe() {
    return std::make_unique<NoOutputBusProbe>();
}

} // namespace

TEST_CASE("VST3 round-trips notes through a processor with no audio buses",
          "[process-timing][vst3][note-velocity]") {
    g_midi_effect_calls = 0;
    HostApp app;
    format::vst3::PulpVst3Processor processor{&make_no_output_probe};
    REQUIRE(processor.initialize(&app) == Steinberg::kResultOk);
    Steinberg::Vst::ProcessSetup setup{};
    setup.processMode = Steinberg::Vst::kRealtime;
    setup.symbolicSampleSize = Steinberg::Vst::kSample32;
    setup.maxSamplesPerBlock = kMaxFrames;
    setup.sampleRate = 48000.0;
    REQUIRE(processor.setupProcessing(setup) == Steinberg::kResultOk);
    REQUIRE(processor.setActive(true) == Steinberg::kResultOk);
    (void)processor.setProcessing(true);

    Steinberg::Vst::ProcessData data{};
    data.processMode = Steinberg::Vst::kRealtime;
    data.symbolicSampleSize = Steinberg::Vst::kSample32;
    data.numSamples = 64;
    pulp::test::check_note_velocity_cases<float>([&](float velocity, int on, int off) {
        using Steinberg::Vst::Event;
        CAPTURE(velocity);
        Steinberg::Vst::EventList in_events(2);
        Steinberg::Vst::EventList out_events(2);
        Event note{};
        note.type = Event::kNoteOnEvent;
        note.sampleOffset = 5;
        note.noteOn = {.pitch = 60, .velocity = velocity, .noteId = -1};
        REQUIRE(in_events.addEvent(note) == Steinberg::kResultOk);
        note.type = Event::kNoteOffEvent;
        note.sampleOffset = 18;
        note.noteOff = {.pitch = 60, .velocity = velocity, .noteId = -1};
        REQUIRE(in_events.addEvent(note) == Steinberg::kResultOk);

        data.inputEvents = &in_events;
        data.outputEvents = &out_events;
        const auto calls_before = g_midi_effect_calls;
        REQUIRE(processor.process(data) == Steinberg::kResultOk);
        CHECK(g_midi_effect_calls == calls_before + 1);

        REQUIRE(out_events.getEventCount() == 2);
        Event sent{};
        REQUIRE(out_events.getEvent(0, sent) == Steinberg::kResultOk);
        REQUIRE(sent.type == Event::kNoteOnEvent);
        CHECK(sent.sampleOffset == 5);
        CHECK(sent.noteOn.velocity == on / 127.0f);
        REQUIRE(out_events.getEvent(1, sent) == Steinberg::kResultOk);
        REQUIRE(sent.type == Event::kNoteOffEvent);
        CHECK(sent.sampleOffset == 18);
        CHECK(sent.noteOff.velocity == off / 127.0f);
    });

    processor.setProcessing(false);
    processor.setActive(false);
    processor.terminate();
}

namespace {

// Puts down a note and both pedals on the first block it runs, and no more.
class HoldingProbe final : public NoOutputBusProbe {
  public:
    static constexpr state::ParamID kBypass = 77;
    void define_parameters(state::StateStore& store) override {
        store.add_parameter({.id = kBypass, .name = "Bypass", .range = {0.0f, 1.0f, 0.0f, 1.0f}});
    }
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer& midi_out,
                 const format::ProcessContext&) override {
        if (held_)
            return;
        held_ = true;
        midi_out.add(midi::MidiEvent::note_on(2, 60, 100));
        midi_out.add(midi::MidiEvent::cc(2, 64, 127));
        midi_out.add(midi::MidiEvent::cc(3, 66, 127));
    }

  private:
    bool held_ = false;
};

std::unique_ptr<format::Processor> make_holding_probe() {
    return std::make_unique<HoldingProbe>();
}

} // namespace

TEST_CASE("VST3 bypass releases the notes and pedals the processor left held",
          "[vst3][midi][bypass]") {
    HostApp app;
    format::vst3::PulpVst3Processor processor{&make_holding_probe};
    REQUIRE(processor.initialize(&app) == Steinberg::kResultOk);
    Steinberg::Vst::ProcessSetup setup{};
    setup.processMode = Steinberg::Vst::kRealtime;
    setup.symbolicSampleSize = Steinberg::Vst::kSample32;
    setup.maxSamplesPerBlock = kMaxFrames;
    setup.sampleRate = 48000.0;
    REQUIRE(processor.setupProcessing(setup) == Steinberg::kResultOk);
    REQUIRE(processor.setActive(true) == Steinberg::kResultOk);
    (void)processor.setProcessing(true);

    const auto run = [&](bool bypass, Steinberg::Vst::EventList& out_events) {
        Steinberg::Vst::ParameterChanges params;
        if (bypass) {
            Steinberg::int32 index = 0;
            auto* queue = params.addParameterData(HoldingProbe::kBypass, index);
            REQUIRE(queue != nullptr);
            REQUIRE(queue->addPoint(0, 1.0, index) == Steinberg::kResultOk);
        }
        Steinberg::Vst::ProcessData data{};
        data.processMode = Steinberg::Vst::kRealtime;
        data.symbolicSampleSize = Steinberg::Vst::kSample32;
        data.numSamples = 64;
        data.inputParameterChanges = &params;
        data.outputEvents = &out_events;
        REQUIRE(processor.process(data) == Steinberg::kResultOk);
    };

    Steinberg::Vst::EventList held(8);
    run(false, held);
    REQUIRE(held.getEventCount() == 3);

    Steinberg::Vst::EventList released(8);
    run(true, released);
    REQUIRE(released.getEventCount() == 3);
    Steinberg::Vst::Event event{};
    REQUIRE(released.getEvent(0, event) == Steinberg::kResultOk);
    CHECK(event.type == Steinberg::Vst::Event::kNoteOffEvent);
    CHECK(event.noteOff.channel == 2);
    CHECK(event.noteOff.pitch == 60);
    for (const auto& [index, channel, controller] : {std::tuple{1, 2, 64}, std::tuple{2, 3, 66}}) {
        REQUIRE(released.getEvent(index, event) == Steinberg::kResultOk);
        CHECK(event.type == Steinberg::Vst::Event::kLegacyMIDICCOutEvent);
        CHECK(event.midiCCOut.channel == channel);
        CHECK(event.midiCCOut.controlNumber == controller);
        CHECK(event.midiCCOut.value == 0);
    }

    Steinberg::Vst::EventList after(8);
    run(true, after);
    CHECK(after.getEventCount() == 0);

    processor.setProcessing(false);
    processor.setActive(false);
    processor.terminate();
}
