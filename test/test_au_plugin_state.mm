#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudioKit/CoreAudioKit.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include "support/state_keeper_au_host.hpp"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <pulp/audio/async_block_worker.hpp>
#include <pulp/format/au_factory_presets.hpp>
#include <pulp/format/au_v2_adapter.hpp>
#include <pulp/format/au_v2_instrument.hpp>
#include <pulp/format/au_v2_midi_processor.hpp>
#include <pulp/format/audio_workgroup_client.hpp>
#include <pulp/format/host_quirks.hpp>
#include <pulp/format/host_type.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/quirk_apply.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/midi/panic.hpp>
#include <pulp/midi/ump.hpp>
#include <pulp/midi/ump_buffer.hpp>
#include <pulp/runtime/plugin_instance_hooks.hpp>
#include <pulp/state/parameter_event_queue.hpp>

#import "../core/format/src/au_audio_unit.h"

#include <algorithm>
#include <string_view>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

#include "support/unoptimised_build.hpp"

using Catch::Matchers::WithinAbs;

namespace {

class TestAUEffectProcessor;
class TestAUInstrumentProcessor;
class TestAUMpeInstrumentProcessor;
class TestAUUmpInstrumentProcessor;

TestAUEffectProcessor* g_last_effect_processor = nullptr;
TestAUInstrumentProcessor* g_last_instrument_processor = nullptr;
TestAUMpeInstrumentProcessor* g_last_mpe_processor = nullptr;
TestAUUmpInstrumentProcessor* g_last_ump_processor = nullptr;
int g_pending_au_latency_samples = 0;
int g_pending_au_tail_samples = 0;
// Toggles whether TestAUMpeInstrumentProcessor declares supports_mpe. Lets one
// capture processor cover both the opt-in and the non-opt-in (null mpe_input)
// paths.
bool g_au_mpe_declare = true;
// Raise flag_state_dirty() from inside a restore, as a processor that flags
// every state change would.
bool g_au_flag_dirty_on_restore = false;
// Raise it on another thread during a restore, as an edit made meanwhile would.
bool g_au_edit_during_restore = false;
// Raise it from release() and the destructor, while the adapter is going away.
bool g_au_flag_dirty_on_teardown = false;

class TestAUEffectProcessor : public pulp::format::Processor,
                              public pulp::format::AudioWorkgroupClient {
public:
    TestAUEffectProcessor() { g_last_effect_processor = this; }
    ~TestAUEffectProcessor() override {
        if (g_au_flag_dirty_on_teardown)
            flag_state_dirty();
    }
    void release() override {
        if (g_au_flag_dirty_on_teardown)
            flag_state_dirty();
    }

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUEffectPluginStateTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-effect-plugin-state",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Audio In", 2}},
            .output_buses = {{"Audio Out", 2}},
        };
    }

    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter({
            .id = 1,
            .name = "Gain",
            .unit = "dB",
            .range = {-60.0f, 24.0f, 0.0f, 0.1f},
        });
    }

    void prepare(const pulp::format::PrepareContext&) override {}

    void process(pulp::audio::BufferView<float>&,
                 const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext& context) override {
        ++process_count;
        last_context = context;
        gain_seen_in_process = state().get_value(1);
        had_param_events = (param_events() != nullptr);
        last_param_events.clear();
        if (auto* events = param_events()) {
            for (const auto& event : *events) last_param_events.push_back(event);
        }
    }

    void process(pulp::format::ProcessBuffers& audio,
                 pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer& midi_out,
                 const pulp::format::ProcessContext& context) override {
        ++process_buffers_count;
        last_process_buffers_layout_ok = audio.layouts_match_descriptors();
        last_process_buffers_storage_ok = audio.active_buses_have_storage();
        last_process_buffers_input_count = audio.inputs.active_count();
        last_process_buffers_output_count = audio.outputs.active_count();
        last_process_buffers_main_input_channels =
            audio.main_input() ? audio.main_input()->num_channels() : 0;
        last_process_buffers_main_output_channels =
            audio.main_output() ? audio.main_output()->num_channels() : 0;
        last_process_buffers_sidechain_channels =
            audio.sidechain_input() ? audio.sidechain_input()->num_channels() : 0;
        last_process_buffers_sidechain_first_sample =
            (audio.sidechain_input() && audio.sidechain_input()->num_channels() > 0 &&
             audio.sidechain_input()->num_samples() > 0)
                ? audio.sidechain_input()->channel(0)[0]
                : 0.0f;

        auto* output = audio.main_output();
        pulp::audio::BufferView<const float> empty_input;
        auto* input = audio.main_input();
        if (output) {
            process(*output, input ? *input : empty_input, midi_in, midi_out, context);
        }
    }

    std::vector<uint8_t> serialize_plugin_state() const override {
        return std::vector<uint8_t>(plugin_state.begin(), plugin_state.end());
    }

    bool deserialize_plugin_state(std::span<const uint8_t> data) override {
        plugin_state.assign(data.begin(), data.end());
        if (g_au_flag_dirty_on_restore)
            flag_state_dirty();
        if (g_au_edit_during_restore)
            std::thread([this] { flag_state_dirty(); }).join();
        return true;
    }

    void set_audio_workgroup(void* value) noexcept override {
        audio_workgroup.store(value, std::memory_order_release);
        audio_workgroup_updates.fetch_add(1, std::memory_order_relaxed);
    }

    void wait_for_audio_workgroup_update() noexcept override {
        audio_workgroup_waits.fetch_add(1, std::memory_order_relaxed);
    }

    bool prepare_audio_workgroup_for_render() noexcept override {
        audio_workgroup_prepares.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    std::string plugin_state;
    int process_count = 0;
    int process_buffers_count = 0;
    pulp::format::ProcessContext last_context{};
    float gain_seen_in_process = 0.0f;
    bool had_param_events = false;
    bool last_process_buffers_layout_ok = false;
    bool last_process_buffers_storage_ok = false;
    std::size_t last_process_buffers_input_count = 0;
    std::size_t last_process_buffers_output_count = 0;
    std::size_t last_process_buffers_main_input_channels = 0;
    std::size_t last_process_buffers_main_output_channels = 0;
    std::size_t last_process_buffers_sidechain_channels = 0;
    float last_process_buffers_sidechain_first_sample = 0.0f;
    std::vector<pulp::state::ParameterEvent> last_param_events;
    std::atomic<void*> audio_workgroup{nullptr};
    std::atomic<int> audio_workgroup_updates{0};
    std::atomic<int> audio_workgroup_waits{0};
    std::atomic<int> audio_workgroup_prepares{0};
};

class TestAUInstrumentProcessor : public pulp::format::Processor {
public:
    TestAUInstrumentProcessor() { g_last_instrument_processor = this; }
    ~TestAUInstrumentProcessor() override {
        if (g_au_flag_dirty_on_teardown)
            flag_state_dirty();
    }
    void release() override {
        if (g_au_flag_dirty_on_teardown)
            flag_state_dirty();
    }

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUInstrumentPluginStateTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-instrument-plugin-state",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Instrument,
            .input_buses = {},
            .output_buses = {{"Audio Out", 2}},
            .accepts_midi = true,
        };
    }

    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter({
            .id = 1,
            .name = "Cutoff",
            .unit = "Hz",
            .range = {20.0f, 20000.0f, 440.0f, 1.0f},
        });
    }

    void prepare(const pulp::format::PrepareContext&) override {}

    void process(pulp::audio::BufferView<float>&,
                 const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext& context) override {
        last_context = context;
    }

    void process(pulp::format::ProcessBuffers& audio,
                 pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer& midi_out,
                 const pulp::format::ProcessContext& context) override {
        ++process_buffers_count;
        last_process_buffers_layout_ok = audio.layouts_match_descriptors();
        last_process_buffers_storage_ok = audio.active_buses_have_storage();
        last_process_buffers_input_count = audio.inputs.active_count();
        last_process_buffers_output_count = audio.outputs.active_count();
        last_process_buffers_main_output_channels =
            audio.main_output() ? audio.main_output()->num_channels() : 0;

        auto* output = audio.main_output();
        pulp::audio::BufferView<const float> empty_input;
        if (output) {
            process(*output, empty_input, midi_in, midi_out, context);
        }
    }

    std::vector<uint8_t> serialize_plugin_state() const override {
        return std::vector<uint8_t>(plugin_state.begin(), plugin_state.end());
    }

    bool deserialize_plugin_state(std::span<const uint8_t> data) override {
        plugin_state.assign(data.begin(), data.end());
        if (g_au_flag_dirty_on_restore)
            flag_state_dirty();
        if (g_au_edit_during_restore)
            std::thread([this] { flag_state_dirty(); }).join();
        return true;
    }

    std::string plugin_state;
    int process_buffers_count = 0;
    pulp::format::ProcessContext last_context{};
    bool last_process_buffers_layout_ok = false;
    bool last_process_buffers_storage_ok = false;
    std::size_t last_process_buffers_input_count = 0;
    std::size_t last_process_buffers_output_count = 0;
    std::size_t last_process_buffers_main_output_channels = 0;
};

// One captured per-note expression event, flattened from MpeExpressionEvent so
// the test can assert routing without holding onto the buffer's storage.
struct CapturedMpeEvent {
    pulp::midi::MpeExpressionEvent::Kind kind;
    uint8_t channel = 0;
    uint8_t note = 0;
    float pitch_bend_semitones = 0.0f;
    float pressure = 0.0f;
    float timbre = 0.0f;
    int32_t sample_offset = 0;
};

// MPE-declaring instrument for the AU v3 MPE-routing test. Snapshots the
// per-note expression buffer the render block hands it via mpe_input() each
// block, so the test can assert the adapter ran the MpeVoiceTracker over the
// channel-wide MIDI it fed and attached the resulting per-note events.
class TestAUMpeInstrumentProcessor : public pulp::format::Processor {
public:
    TestAUMpeInstrumentProcessor() { g_last_mpe_processor = this; }

    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d{
            .name = "AUMpeInstrumentTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-mpe-instrument",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Instrument,
            .input_buses = {},
            .output_buses = {{"Audio Out", 2}},
            .accepts_midi = true,
        };
        d.supports_mpe = g_au_mpe_declare;
        return d;
    }

    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}

    void process(pulp::audio::BufferView<float>&,
                 const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}

    void process(pulp::format::ProcessBuffers&,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        ++process_count;
        captured.clear();
        const pulp::midi::MpeBuffer* mpe = mpe_input();
        mpe_input_present = (mpe != nullptr);
        if (mpe) {
            for (const auto& e : *mpe) {
                captured.push_back({e.kind, e.state.channel, e.state.note,
                                    e.state.pitch_bend_semitones, e.state.pressure,
                                    e.state.timbre, e.sample_offset});
            }
        }
    }

    int process_count = 0;
    bool mpe_input_present = false;
    std::vector<CapturedMpeEvent> captured;
};

// Captured UMP packet, copied out of the processor's ump_input() before the
// owning unit (and the buffer the adapter lends it) goes away.
struct CapturedUmpPacket {
    uint8_t message_type = 0;
    uint8_t status = 0;
    uint8_t channel = 0;
    uint8_t note = 0;
    uint16_t velocity_16 = 0;
    uint32_t data_32 = 0;
    int32_t sample_offset = 0;
};

// Toggles whether TestAUUmpInstrumentProcessor declares supports_ump, so one
// capture processor covers both the opt-in (native MIDI 2.0) and the
// legacy (no protocol negotiation, null ump_input) paths.
bool g_au_ump_declare = true;

// UMP-declaring instrument. Snapshots both transports the adapter hands it —
// the native UMP stream via ump_input() and the MIDI 1.0 projection in the
// MidiBuffer — so a test can assert MIDI 2.0 resolution survives AND that the
// legacy buffer still carries the same notes.
class TestAUUmpInstrumentProcessor : public pulp::format::Processor {
  public:
    TestAUUmpInstrumentProcessor() {
        g_last_ump_processor = this;
    }

    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d{
            .name = "AUUmpInstrumentTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-ump-instrument",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Instrument,
            .input_buses = {},
            .output_buses = {{"Audio Out", 2}},
            .accepts_midi = true,
        };
        d.supports_ump = g_au_ump_declare;
        return d;
    }

    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}

    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}

    void process(pulp::format::ProcessBuffers&, pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer&, const pulp::format::ProcessContext& context) override {
        ++process_count;
        last_refused_events = context.timing.refused_events;
        last_reset_requested = context.reset_requested;
        captured_ump.clear();
        captured_midi1.clear();
        const pulp::midi::UmpBuffer* ump = ump_input();
        ump_input_present = (ump != nullptr);
        if (ump) {
            for (const auto& e : *ump) {
                const auto& pk = e.packet;
                captured_ump.push_back({
                    static_cast<uint8_t>(pk.message_type()),
                    pk.status(),
                    pk.channel(),
                    pk.note_number(),
                    pk.velocity_16(),
                    pk.data_32(),
                    e.sample_offset,
                });
            }
        }
        for (const auto& e : midi_in)
            captured_midi1.push_back(e);
    }

    int process_count = 0;
    std::uint32_t last_refused_events = 0;
    bool last_reset_requested = false;
    bool ump_input_present = false;
    std::vector<CapturedUmpPacket> captured_ump;
    std::vector<pulp::midi::MidiEvent> captured_midi1;
};

class TestAUWideEditorProcessor : public TestAUEffectProcessor {
public:
    pulp::format::ViewSize view_size() const override {
        return pulp::format::view_size_from_design(900, 520);
    }
};

// An instrument that runs auxiliary realtime threads: it implements
// AudioWorkgroupClient and records what the adapter publishes to it.
class TestAUWorkgroupInstrumentProcessor : public TestAUInstrumentProcessor,
                                           public pulp::format::AudioWorkgroupClient {
  public:
    void set_audio_workgroup(void* value) noexcept override {
        audio_workgroup.store(value, std::memory_order_release);
        audio_workgroup_updates.fetch_add(1, std::memory_order_relaxed);
    }
    void wait_for_audio_workgroup_update() noexcept override {
        audio_workgroup_waits.fetch_add(1, std::memory_order_relaxed);
    }
    bool prepare_audio_workgroup_for_render() noexcept override {
        audio_workgroup_prepares.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    std::atomic<void*> audio_workgroup{nullptr};
    std::atomic<int> audio_workgroup_updates{0};
    std::atomic<int> audio_workgroup_waits{0};
    std::atomic<int> audio_workgroup_prepares{0};
};

class TestAULayoutProcessor : public TestAUEffectProcessor {
public:
    pulp::format::PluginDescriptor descriptor() const override {
        auto d = TestAUEffectProcessor::descriptor();
        d.supported_bus_layouts = {
            {.inputs = {2}, .outputs = {2}, .name = "Stereo"},
            {.inputs = {1}, .outputs = {1}, .name = "Mono"},
        };
        return d;
    }
};

class TestAUMonoProcessor : public TestAUEffectProcessor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        auto d = TestAUEffectProcessor::descriptor();
        d.input_buses = {{"Audio In", 1}};
        d.output_buses = {{"Audio Out", 1}};
        return d;
    }
};

class TestAUMonoToStereoProcessor : public TestAUEffectProcessor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        auto d = TestAUEffectProcessor::descriptor();
        d.input_buses = {{"Audio In", 1}};
        d.output_buses = {{"Audio Out", 2}};
        return d;
    }
};

class TestAUSidechainEffectProcessor : public TestAUEffectProcessor {
public:
    pulp::format::PluginDescriptor descriptor() const override {
        auto d = TestAUEffectProcessor::descriptor();
        d.input_buses = {{"Audio In", 2}, {"Sidechain", 1, true}};
        return d;
    }
};

// An instrument that also processes audio: optional main input plus side chain.
class TestAUInputInstrumentProcessor : public TestAUEffectProcessor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        auto d = TestAUEffectProcessor::descriptor();
        d.category = pulp::format::PluginCategory::Instrument;
        d.input_buses = {{"Main In", 2, true}, {"Side Chain", 1, true}};
        d.accepts_midi = true;
        return d;
    }
};

// A side chain with no main input: the sidechain bus is then the only input
// bus, at index 0.
class TestAUSidechainOnlyProcessor : public TestAUEffectProcessor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        auto d = TestAUEffectProcessor::descriptor();
        d.category = pulp::format::PluginCategory::Instrument;
        d.input_buses = {{"No In", 0, true}, {"Side Chain", 1, true}};
        d.accepts_midi = true;
        return d;
    }
};

class TestAULatencyTailEffectProcessor : public TestAUEffectProcessor {
public:
    TestAULatencyTailEffectProcessor()
        : latency_samples_(g_pending_au_latency_samples)
        , tail_samples_(g_pending_au_tail_samples) {}

    pulp::format::PluginDescriptor descriptor() const override {
        auto d = TestAUEffectProcessor::descriptor();
        d.tail_samples = tail_samples_;
        return d;
    }

    int latency_samples() const override { return latency_samples_; }

private:
    int latency_samples_ = 0;
    int tail_samples_ = 0;
};

class TestAULatencyTailInstrumentProcessor : public TestAUInstrumentProcessor {
public:
    TestAULatencyTailInstrumentProcessor()
        : latency_samples_(g_pending_au_latency_samples)
        , tail_samples_(g_pending_au_tail_samples) {}

    pulp::format::PluginDescriptor descriptor() const override {
        auto d = TestAUInstrumentProcessor::descriptor();
        d.tail_samples = tail_samples_;
        return d;
    }

    int latency_samples() const override { return latency_samples_; }

private:
    int latency_samples_ = 0;
    int tail_samples_ = 0;
};

// Effect with a configurable number of parameters and an opaque plug-in
// payload, for state-size and state-time measurements.
std::size_t g_many_param_count = 24;
bool g_many_owns_class_info_payload = false;
uint32_t g_many_state_version = 1;
bool g_many_fail_state_migration = false;

class TestAUManyParamProcessor : public TestAUEffectProcessor {
  public:
    bool class_info_owns_plugin_state() const override {
        return g_many_owns_class_info_payload;
    }

    void define_parameters(pulp::state::StateStore& store) override {
        store.set_state_version(g_many_state_version);
        if (g_many_fail_state_migration) {
            REQUIRE(store.register_state_migration(
                1, 2, [](std::span<const uint8_t> in, std::vector<uint8_t>& out) {
                    if (g_many_fail_state_migration)
                        return false;
                    out.assign(in.begin(), in.end());
                    out[4] = 2;
                    const auto crc = pulp::format::plugin_state_io::crc32(
                        std::span<const uint8_t>(out).first(out.size() - 4));
                    std::memcpy(out.data() + out.size() - 4, &crc, 4);
                    return true;
                }));
        }
        for (std::size_t i = 0; i < g_many_param_count; ++i) {
            store.add_parameter({
                .id = static_cast<pulp::state::ParamID>(100 + i),
                .name = "P" + std::to_string(i),
                .unit = "",
                .range = {-1.0f, 1.0f, 0.0f, 0.001f},
            });
        }
    }

    bool deserialize_plugin_state(std::span<const uint8_t> data) override {
        if (refuse_plugin_state)
            return false;
        return TestAUEffectProcessor::deserialize_plugin_state(data);
    }

    bool refuse_plugin_state = false;
};

std::unique_ptr<pulp::format::Processor> create_many_param_processor() {
    return std::make_unique<TestAUManyParamProcessor>();
}

/// An AU subclass that keeps the payload under its own key and restores it after
/// the Pulp restore, flagging the change as a careless one would.
class OwnedRestoreEffect : public pulp::format::au::PulpAUEffect {
  public:
    using PulpAUEffect::PulpAUEffect;
    OSStatus refuse_with = noErr;

    OSStatus RestoreState(CFPropertyListRef plist) override {
        const auto result = PulpAUEffect::RestoreState(plist);
        if (result != noErr)
            return result;
        const auto* own = static_cast<CFStringRef>(
            CFDictionaryGetValue(static_cast<CFDictionaryRef>(plist), CFSTR("own-key")));
        if (own == nullptr)
            return noErr;
        if (refuse_with != noErr)
            return refuse_with;
        g_last_effect_processor->plugin_state = "owned-restored";
        g_last_effect_processor->flag_state_dirty();
        return noErr;
    }
};

std::unique_ptr<pulp::format::Processor> create_effect_processor() {
    return std::make_unique<TestAUEffectProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_layout_processor() {
    return std::make_unique<TestAULayoutProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_mono_processor() {
    return std::make_unique<TestAUMonoProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_mono_to_stereo_processor() {
    return std::make_unique<TestAUMonoToStereoProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_instrument_processor() {
    return std::make_unique<TestAUInstrumentProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_workgroup_instrument_processor() {
    return std::make_unique<TestAUWorkgroupInstrumentProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_wide_editor_processor() {
    return std::make_unique<TestAUWideEditorProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_mpe_instrument_processor() {
    return std::make_unique<TestAUMpeInstrumentProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_ump_instrument_processor() {
    return std::make_unique<TestAUUmpInstrumentProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_input_instrument_processor() {
    return std::make_unique<TestAUInputInstrumentProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_sidechain_only_processor() {
    return std::make_unique<TestAUSidechainOnlyProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_sidechain_effect_processor() {
    return std::make_unique<TestAUSidechainEffectProcessor>();
}

std::unique_ptr<pulp::format::Processor> create_latency_tail_effect_processor() {
    return std::make_unique<TestAULatencyTailEffectProcessor>();
}

// An instrument that emits MIDI every block: a note on at offset 5, SysEx at
// 10 and a controller at 20, so delivery order and offsets are checkable.
class TestAUMidiOutInstrumentProcessor : public TestAUInstrumentProcessor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        auto d = TestAUInstrumentProcessor::descriptor();
        d.produces_midi = true;
        return d;
    }
    void process(pulp::format::ProcessBuffers& audio, pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer& midi_out,
                 const pulp::format::ProcessContext& context) override {
        TestAUInstrumentProcessor::process(audio, midi_in, midi_out, context);
        midi_out.add(pulp::midi::MidiEvent{choc::midi::ShortMessage(0xB2, 7, 99), 20, 0.0});
        midi_out.add(pulp::midi::MidiEvent{choc::midi::ShortMessage(0x91, 60, 100), 5, 0.0});
        static const uint8_t sysex[] = {0xF0, 0x7D, 0x01, 0xF7};
        midi_out.add_sysex_copy(sysex, sizeof(sysex), 10);
    }
};
std::unique_ptr<pulp::format::Processor> create_midi_out_instrument_processor() {
    return std::make_unique<TestAUMidiOutInstrumentProcessor>();
}

// An instrument that flags a latency / tail change from process() on request.
bool g_instrument_flag_latency = false;
bool g_instrument_flag_tail = false;
class TestAUFlaggingInstrumentProcessor : public TestAUInstrumentProcessor {
  public:
    void process(pulp::format::ProcessBuffers& audio, pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer& midi_out,
                 const pulp::format::ProcessContext& context) override {
        TestAUInstrumentProcessor::process(audio, midi_in, midi_out, context);
        if (g_instrument_flag_latency) {
            flag_latency_changed();
            g_instrument_flag_latency = false;
        }
        if (g_instrument_flag_tail) {
            flag_tail_changed();
            g_instrument_flag_tail = false;
        }
    }
};

std::unique_ptr<pulp::format::Processor> create_flagging_instrument_processor() {
    return std::make_unique<TestAUFlaggingInstrumentProcessor>();
}

// An instrument that renders on an AsyncBlockWorker and reports its latency;
// the worker's latency listener is the processor's flag_latency_changed().
class TestAUAsyncWorkerInstrumentProcessor;
TestAUAsyncWorkerInstrumentProcessor* g_async_worker_instrument = nullptr;
class TestAUAsyncWorkerInstrumentProcessor : public TestAUInstrumentProcessor {
  public:
    TestAUAsyncWorkerInstrumentProcessor() {
        g_async_worker_instrument = this;
    }
    void prepare(const pulp::format::PrepareContext& context) override {
        pulp::audio::AsyncBlockWorkerConfig config;
        config.sample_rate = context.sample_rate;
        config.output_channels = 2;
        config.max_block = static_cast<std::uint32_t>(context.max_buffer_size);
        config.latency_blocks = 1;
        config.max_latency_blocks = 4;
        config.run_worker_thread = false;
        worker.prepare(config, [](pulp::audio::AsyncBlockWorker<int>::Chunk&) {});
        worker.set_latency_listener(
            [](void* self) noexcept {
                static_cast<TestAUAsyncWorkerInstrumentProcessor*>(self)->flag_latency_changed();
            },
            this);
    }
    int latency_samples() const override {
        return static_cast<int>(worker.latency_samples());
    }
    void process(pulp::format::ProcessBuffers& audio, pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer& midi_out,
                 const pulp::format::ProcessContext& context) override {
        TestAUInstrumentProcessor::process(audio, midi_in, midi_out, context);
        if (auto* output = audio.main_output()) {
            const pulp::audio::BufferView<const float> no_input;
            worker.process(no_input, *output, static_cast<std::uint32_t>(output->num_samples()), {},
                           [](std::uint32_t, int) {});
            worker.pump();
        }
    }
    pulp::audio::AsyncBlockWorker<int> worker;
};

std::unique_ptr<pulp::format::Processor> create_async_worker_instrument_processor() {
    return std::make_unique<TestAUAsyncWorkerInstrumentProcessor>();
}

// Records the properties the adapter tells the host have changed.
struct CapturingAUInstrument : pulp::format::au::PulpAUInstrument {
    using pulp::format::au::PulpAUInstrument::PulpAUInstrument;
    std::vector<AudioUnitPropertyID> changed;
    void PropertyChanged(AudioUnitPropertyID id, AudioUnitScope scope,
                         AudioUnitElement element) override {
        changed.push_back(id);
        pulp::format::au::PulpAUInstrument::PropertyChanged(id, scope, element);
    }
};

std::unique_ptr<pulp::format::Processor> create_latency_tail_instrument_processor() {
    return std::make_unique<TestAULatencyTailInstrumentProcessor>();
}

/// Counts the two notices a flag_state_dirty() produces in AU v2.
template <typename Adapter> struct DirtyCapturing : Adapter {
    using Adapter::Adapter;
    int class_info = 0;
    int present_preset = 0;
    void PropertyChanged(AudioUnitPropertyID id, AudioUnitScope scope,
                         AudioUnitElement element) override {
        if (id == kAudioUnitProperty_ClassInfo)
            ++class_info;
        if (id == kAudioUnitProperty_PresentPreset)
            ++present_preset;
        Adapter::PropertyChanged(id, scope, element);
    }
};

template <typename Done> bool run_main_loop_until(Done done) {
    for (int i = 0; i < 100 && !done(); ++i)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
    return done();
}

// Long enough for several polls, whether or not the run loop has other work.
void run_main_loop_for(std::chrono::milliseconds time) {
    const auto end = std::chrono::steady_clock::now() + time;
    while (std::chrono::steady_clock::now() < end)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
}

void require_plst_blob(const uint8_t* bytes, std::size_t size) {
    REQUIRE(size >= 4);
    REQUIRE(bytes[0] == 'P');
    REQUIRE(bytes[1] == 'L');
    REQUIRE(bytes[2] == 'S');
    REQUIRE(bytes[3] == 'T');
}

void require_compact_blob(const uint8_t* bytes, std::size_t size) {
    REQUIRE(size >= 4);
    REQUIRE(bytes[0] == 'P');
    REQUIRE(bytes[1] == 'L');
    REQUIRE(bytes[2] == 'C');
    REQUIRE(bytes[3] == 'S');
}

struct ScopedFactoryRegistration {
    explicit ScopedFactoryRegistration(pulp::format::ProcessorFactory factory)
        : previous(pulp::format::registered_factory()) {
        pulp::format::register_plugin(factory);
    }

    ~ScopedFactoryRegistration() {
        pulp::format::register_plugin(previous);
    }

    pulp::format::ProcessorFactory previous;
};

// A check with no history, for cases that look at one block.
pulp::format::detail::HostBarStartCheck& fresh_bar_start() {
    static pulp::format::detail::HostBarStartCheck check;
    return check = {};
}

struct AUv2TransportCallbackState {
    double beat = 0.0;
    double tempo = 120.0;
    Float32 time_sig_numerator = 4.0f;
    UInt32 time_sig_denominator = 4;
    double measure_downbeat = 0.0;
    bool writes_downbeat = true;
    Boolean is_playing = true;
    Float64 sample_position = 0.0;
    Boolean is_cycling = false;
    Float64 cycle_start = 0.0;
    Float64 cycle_end = 0.0;
};

OSStatus auv2_test_beat_and_tempo(void* user_data,
                                  Float64* out_beat,
                                  Float64* out_tempo) {
    auto* state = static_cast<AUv2TransportCallbackState*>(user_data);
    if (out_beat) *out_beat = state->beat;
    if (out_tempo) *out_tempo = state->tempo;
    return noErr;
}

OSStatus auv2_test_musical_time(void* user_data,
                                UInt32* out_delta_samples,
                                Float32* out_time_sig_numerator,
                                UInt32* out_time_sig_denominator,
                                Float64* out_measure_downbeat) {
    auto* state = static_cast<AUv2TransportCallbackState*>(user_data);
    if (out_delta_samples) *out_delta_samples = 0;
    if (out_time_sig_numerator)
        *out_time_sig_numerator = state->time_sig_numerator;
    if (out_time_sig_denominator) {
        *out_time_sig_denominator = state->time_sig_denominator;
    }
    if (out_measure_downbeat && state->writes_downbeat)
        *out_measure_downbeat = state->measure_downbeat;
    return noErr;
}

OSStatus auv2_test_transport_state(void* user_data,
                                   Boolean* out_is_playing,
                                   Boolean* out_transport_state_changed,
                                   Float64* out_current_sample,
                                   Boolean* out_is_cycling,
                                   Float64* out_cycle_start,
                                   Float64* out_cycle_end) {
    auto* state = static_cast<AUv2TransportCallbackState*>(user_data);
    if (out_is_playing) *out_is_playing = state->is_playing;
    if (out_transport_state_changed) *out_transport_state_changed = false;
    if (out_current_sample) *out_current_sample = state->sample_position;
    if (out_is_cycling) *out_is_cycling = state->is_cycling;
    if (out_cycle_start) *out_cycle_start = state->cycle_start;
    if (out_cycle_end) *out_cycle_end = state->cycle_end;
    return noErr;
}

} // namespace

TEST_CASE("AU adapters retire editor owner tokens before processor/store teardown",
          "[au][editor][crash][owner-lifetime][lifecycle]") {
    ScopedFactoryRegistration registration(create_effect_processor);

    SECTION("AU v2 Cocoa editor context") {
        pulp::runtime::AliveToken::Handle owner_alive;
        {
            pulp::format::au::PulpAUEffect effect(nullptr);
            pulp::format::au::PulpEditorContext ctx{};
            REQUIRE(effect.GetProperty(pulp::format::au::kPulpEditorContextProperty,
                                       kAudioUnitScope_Global, 0, &ctx) == noErr);
            REQUIRE(ctx.processor != nullptr);
            REQUIRE(ctx.store != nullptr);
            owner_alive = ctx.owner_alive;
            REQUIRE(pulp::runtime::AliveToken::is_alive(owner_alive));
        }
        REQUIRE_FALSE(pulp::runtime::AliveToken::is_alive(owner_alive));
    }

    SECTION("AU v3 retained view-controller handle") {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';
        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);
        auto owner_alive = [unit pulpOwnerAlive];
        REQUIRE(pulp::runtime::AliveToken::is_alive(owner_alive));
        [unit release];
        REQUIRE_FALSE(pulp::runtime::AliveToken::is_alive(owner_alive));
    }
}

TEST_CASE("AU v3 attaches to panic requests; MIDI out follows produces_midi", "[au][auv3][panic]") {
    ScopedFactoryRegistration registration(create_effect_processor);
    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Effect;
    desc.componentSubType = 'TstE';
    desc.componentManufacturer = 'Plup';
    NSError* error = nil;
    PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                      options:0
                                                                        error:&error];
    REQUIRE(unit != nil);
    REQUIRE(g_last_effect_processor != nullptr);

    // The test effect declares no MIDI output: requests are serviced, but there
    // is nothing for the host's MIDIOutputEventBlock to carry.
    const auto caps = g_last_effect_processor->panic_capabilities();
    CHECK(caps.serviced);
    CHECK(caps.midi_out == g_last_effect_processor->descriptor().produces_midi);
    [unit release];
}

TEST_CASE("AU adapters survive repeated allocate render deallocate destroy cycles",
          "[au][lifecycle][churn]") {
    ScopedFactoryRegistration registration(create_effect_processor);

    SECTION("AU v2 initialize and cleanup") {
        constexpr UInt32 kFrames = 64;
        AudioStreamBasicDescription format{};
        format.mSampleRate = 48000.0;
        format.mFormatID = kAudioFormatLinearPCM;
        format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                              kAudioFormatFlagIsNonInterleaved;
        format.mBytesPerPacket = sizeof(float);
        format.mFramesPerPacket = 1;
        format.mBytesPerFrame = sizeof(float);
        format.mChannelsPerFrame = 2;
        format.mBitsPerChannel = 32;

        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        };
        for (int cycle = 0; cycle < 200; ++cycle) {
            pulp::format::au::PulpAUEffect effect(nullptr);
            // Direct construction bypasses AUBase's component dispatch, so
            // mirror the SDK host sequence explicitly before rendering.
            effect.CreateElements();
            REQUIRE(effect.Input(0).SetStreamFormat(format) == noErr);
            REQUIRE(effect.Output(0).SetStreamFormat(format) == noErr);
            UInt32 max_frames = kFrames;
            REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                               kAudioUnitScope_Global, 0,
                                               &max_frames, sizeof(max_frames)) == noErr);
            REQUIRE(effect.DoInitialize() == noErr);

            float in_l[kFrames] = {};
            float in_r[kFrames] = {};
            float out_l[kFrames] = {};
            float out_r[kFrames] = {};
            StereoBufferList input{};
            input.list.mNumberBuffers = 2;
            input.list.mBuffers[0] = {1, kFrames * sizeof(float), in_l};
            input.list.mBuffers[1] = {1, kFrames * sizeof(float), in_r};
            StereoBufferList output{};
            output.list.mNumberBuffers = 2;
            output.list.mBuffers[0] = {1, kFrames * sizeof(float), out_l};
            output.list.mBuffers[1] = {1, kFrames * sizeof(float), out_r};
            AudioUnitRenderActionFlags flags = 0;
            const UInt32 frames = cycle % 2 == 0 ? 32 : kFrames;
            REQUIRE(effect.ProcessBufferLists(
                        flags, input.list, output.list, frames) == noErr);
            effect.DoCleanup();
        }
    }

    SECTION("AU v3 allocate, render, deallocate, release") {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';
        constexpr UInt32 kFrames = 64;

        for (int cycle = 0; cycle < 200; ++cycle) {
            @autoreleasepool {
                NSError* error = nil;
                PulpAudioUnit* unit =
                    [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                               options:0
                                                                 error:&error];
                REQUIRE(unit != nil);
                REQUIRE(error == nil);
                unit.maximumFramesToRender = kFrames;
                NSError* allocate_error = nil;
                REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
                REQUIRE(allocate_error == nil);

                float left[kFrames] = {};
                float right[kFrames] = {};
                struct StereoBufferList {
                    AudioBufferList list;
                    AudioBuffer extra[1];
                } output{};
                output.list.mNumberBuffers = 2;
                const UInt32 frames = cycle % 2 == 0 ? 32 : kFrames;
                const auto bytes = static_cast<UInt32>(frames * sizeof(float));
                output.list.mBuffers[0] = {1, bytes, left};
                output.list.mBuffers[1] = {1, bytes, right};

                AudioUnitRenderActionFlags flags = 0;
                AudioTimeStamp timestamp{};
                timestamp.mFlags = kAudioTimeStampSampleTimeValid;
                timestamp.mSampleTime = cycle * kFrames;
                AUInternalRenderBlock block = [unit internalRenderBlock];
                REQUIRE(block != nil);
                REQUIRE(block(&flags, &timestamp, frames, 0, &output.list, nil, nil) == noErr);

                [unit deallocateRenderResources];
                [unit release];
            }
        }
    }
}

TEST_CASE("AU v2 effect SaveState/RestoreState round-trips plugin-owned payload",
          "[au][auv2][state]") {
    ScopedFactoryRegistration registration(create_effect_processor);

    pulp::format::au::PulpAUEffect saver(nullptr);
    auto* saver_processor = g_last_effect_processor;
    REQUIRE(saver_processor != nullptr);
    saver_processor->state().set_value(1, -10.5f);
    saver_processor->plugin_state = "layout=48";

    CFPropertyListRef saved = nullptr;
    REQUIRE(saver.SaveState(&saved) == noErr);
    REQUIRE(saved != nullptr);
    REQUIRE(CFGetTypeID(saved) == CFDictionaryGetTypeID());
    auto saved_dict = static_cast<CFDictionaryRef>(saved);
    auto payload = static_cast<CFDataRef>(CFDictionaryGetValue(saved_dict, CFSTR("pulp-state-v2")));
    REQUIRE(payload != nullptr);
    require_compact_blob(CFDataGetBytePtr(payload),
                         static_cast<std::size_t>(CFDataGetLength(payload)));

    pulp::format::au::PulpAUEffect loader(nullptr);
    auto* loader_processor = g_last_effect_processor;
    REQUIRE(loader_processor != nullptr);
    loader_processor->state().set_value(1, 6.0f);
    loader_processor->plugin_state = "stale";

    REQUIRE(loader.RestoreState(saved) == noErr);
    REQUIRE_THAT(loader_processor->state().get_value(1), WithinAbs(-10.5, 0.01));
    REQUIRE(loader_processor->plugin_state == "layout=48");

    CFRelease(saved);
}

TEST_CASE("AU v2 instrument SaveState/RestoreState round-trips plugin-owned payload",
          "[au][auv2][instrument][state]") {
    ScopedFactoryRegistration registration(create_instrument_processor);

    pulp::format::au::PulpAUInstrument saver(nullptr);
    auto* saver_processor = g_last_instrument_processor;
    REQUIRE(saver_processor != nullptr);
    saver_processor->state().set_value(1, 880.0f);
    saver_processor->plugin_state = "snapshot=B";

    CFPropertyListRef saved = nullptr;
    REQUIRE(saver.SaveState(&saved) == noErr);
    REQUIRE(saved != nullptr);
    REQUIRE(CFGetTypeID(saved) == CFDictionaryGetTypeID());
    auto saved_dict = static_cast<CFDictionaryRef>(saved);
    auto payload = static_cast<CFDataRef>(CFDictionaryGetValue(saved_dict, CFSTR("pulp-state-v2")));
    REQUIRE(payload != nullptr);
    require_compact_blob(CFDataGetBytePtr(payload),
                         static_cast<std::size_t>(CFDataGetLength(payload)));

    pulp::format::au::PulpAUInstrument loader(nullptr);
    auto* loader_processor = g_last_instrument_processor;
    REQUIRE(loader_processor != nullptr);
    loader_processor->state().set_value(1, 220.0f);
    loader_processor->plugin_state = "stale";

    REQUIRE(loader.RestoreState(saved) == noErr);
    REQUIRE_THAT(loader_processor->state().get_value(1), WithinAbs(880.0, 0.01));
    REQUIRE(loader_processor->plugin_state == "snapshot=B");

    CFRelease(saved);
}

TEST_CASE("AU v2 lifecycle churn preserves byte-equivalent plugin state",
          "[au][auv2][lifecycle][churn][state]") {
    ScopedFactoryRegistration registration(create_effect_processor);

    for (int cycle = 0; cycle < 200; ++cycle) {
        const float saved_gain = -24.0f + static_cast<float>(cycle % 48);
        const std::string saved_payload = "cycle=" + std::to_string(cycle);
        CFPropertyListRef saved = nullptr;

        {
            pulp::format::au::PulpAUEffect saver(nullptr);
            auto* saver_processor = g_last_effect_processor;
            REQUIRE(saver_processor != nullptr);
            saver_processor->state().set_value(1, saved_gain);
            saver_processor->plugin_state = saved_payload;
            REQUIRE(saver.SaveState(&saved) == noErr);
            REQUIRE(saved != nullptr);

            // Positive control for the byte-equivalence instrument: repeated
            // saves from the same live instance must compare equal.
            CFPropertyListRef control_saved = nullptr;
            REQUIRE(saver.SaveState(&control_saved) == noErr);
            REQUIRE(control_saved != nullptr);
            REQUIRE(CFEqual(saved, control_saved));
            CFRelease(control_saved);
        }

        {
            pulp::format::au::PulpAUEffect loader(nullptr);
            auto* loader_processor = g_last_effect_processor;
            REQUIRE(loader_processor != nullptr);
            REQUIRE_THAT(loader_processor->state().get_value(1), WithinAbs(0.0, 0.01));
            REQUIRE(loader_processor->plugin_state.empty());
            REQUIRE(loader.RestoreState(saved) == noErr);
            REQUIRE_THAT(loader_processor->state().get_value(1),
                         WithinAbs(saved_gain, 0.01));
            REQUIRE(loader_processor->plugin_state == saved_payload);

            CFPropertyListRef resaved = nullptr;
            REQUIRE(loader.SaveState(&resaved) == noErr);
            REQUIRE(resaved != nullptr);
            const auto saved_dict = static_cast<CFDictionaryRef>(saved);
            const auto resaved_dict = static_cast<CFDictionaryRef>(resaved);
            const auto saved_pulp =
                static_cast<CFDataRef>(CFDictionaryGetValue(saved_dict, CFSTR("pulp-state-v2")));
            const auto resaved_pulp =
                static_cast<CFDataRef>(CFDictionaryGetValue(resaved_dict, CFSTR("pulp-state-v2")));
            REQUIRE(saved_pulp != nullptr);
            REQUIRE(resaved_pulp != nullptr);
            // AUBase contributes instance metadata that can legitimately
            // differ after destroy/recreate. The Pulp-owned PLST blob is the
            // byte-equivalence contract this adapter controls.
            REQUIRE(CFEqual(saved_pulp, resaved_pulp));
            CFRelease(resaved);
        }

        CFRelease(saved);
    }
}

TEST_CASE("AU v2 latency and tail report processor runtime contract",
          "[au][auv2][latency][tail]") {
    constexpr int kTailSamples = 24000;

    REQUIRE_THAT(pulp::format::au::tail_samples_to_seconds(kTailSamples, 48000.0),
                 WithinAbs(0.5, 1e-9));
    REQUIRE(pulp::format::au::tail_samples_to_seconds(0, 48000.0) == 0.0);
    REQUIRE(pulp::format::au::tail_samples_to_seconds(kTailSamples, 0.0) == 0.0);

    SECTION("effect and instrument map infinite tail to infinity") {
        g_pending_au_latency_samples = 0;
        g_pending_au_tail_samples = -1;
        {
            ScopedFactoryRegistration registration(create_latency_tail_effect_processor);
            pulp::format::au::PulpAUEffect effect(nullptr);
            REQUIRE(effect.SupportsTail());
            REQUIRE(std::isinf(effect.GetTailTime()));
        }
        {
            ScopedFactoryRegistration registration(create_latency_tail_instrument_processor);
            pulp::format::au::PulpAUInstrument instrument(nullptr);
            REQUIRE(instrument.SupportsTail());
            REQUIRE(std::isinf(instrument.GetTailTime()));
        }
    }
}

// A host reads kAudioUnitProperty_MIDIOutputCallbackInfo and installs a
// kAudioUnitProperty_MIDIOutputCallback to receive an instrument's MIDI; the
// instrument adapter must deliver what process() emitted, in time order, with
// in-block offsets as packet timestamps.
TEST_CASE("AU v2 instrument delivers processor MIDI output to the host callback",
          "[au][auv2][instrument][midi-out]") {
    constexpr UInt32 kFrames = 64;
    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags =
        kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;

    SECTION("a MIDI-producing instrument advertises and delivers") {
        ScopedFactoryRegistration registration(create_midi_out_instrument_processor);
        pulp::format::au::PulpAUInstrument instrument(nullptr);
        instrument.CreateElements();
        REQUIRE(instrument.GetOutput(0)->SetStreamFormat(format) == noErr);
        UInt32 max_frames = kFrames;
        REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                               kAudioUnitScope_Global, 0, &max_frames,
                                               sizeof(max_frames)) == noErr);
        REQUIRE(instrument.DoInitialize() == noErr);

        UInt32 size = 0;
        bool writable = false;
        REQUIRE(instrument.DispatchGetPropertyInfo(kAudioUnitProperty_MIDIOutputCallbackInfo,
                                                   kAudioUnitScope_Global, 0, size,
                                                   writable) == noErr);
        CFArrayRef names = nullptr;
        REQUIRE(instrument.DispatchGetProperty(kAudioUnitProperty_MIDIOutputCallbackInfo,
                                               kAudioUnitScope_Global, 0, &names) == noErr);
        REQUIRE(names != nullptr);
        REQUIRE(CFArrayGetCount(names) == 1);
        CFRelease(names);
        REQUIRE(instrument.DispatchGetPropertyInfo(kAudioUnitProperty_MIDIOutputCallback,
                                                   kAudioUnitScope_Global, 0, size,
                                                   writable) == noErr);
        REQUIRE(writable);

        struct Received {
            std::vector<std::pair<MIDITimeStamp, std::vector<uint8_t>>> packets;
            int calls = 0;
        };
        Received received;
        AUMIDIOutputCallbackStruct callback{};
        callback.midiOutputCallback = [](void* user, const AudioTimeStamp*, UInt32,
                                         const MIDIPacketList* list) -> OSStatus {
            auto* r = static_cast<Received*>(user);
            ++r->calls;
            const MIDIPacket* packet = &list->packet[0];
            for (UInt32 i = 0; i < list->numPackets; ++i) {
                // MIDIPacket is tightly packed, so its timestamp can sit at an address that
                // is not 8-byte aligned. Copy it out instead of reading it in place.
                MIDITimeStamp time_stamp = 0;
                std::memcpy(&time_stamp, &packet->timeStamp, sizeof(time_stamp));
                r->packets.push_back(
                    {time_stamp,
                     std::vector<uint8_t>(packet->data, packet->data + packet->length)});
                packet = MIDIPacketNext(packet);
            }
            return noErr;
        };
        callback.userData = &received;
        REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MIDIOutputCallback,
                                               kAudioUnitScope_Global, 0, &callback,
                                               sizeof(callback)) == noErr);

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        timestamp.mFlags = kAudioTimeStampSampleTimeValid;
        REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
        REQUIRE(received.calls == 1);
        REQUIRE(received.packets.size() == 3);
        REQUIRE(received.packets[0].first == 5);
        REQUIRE(received.packets[0].second == std::vector<uint8_t>{0x91, 60, 100});
        REQUIRE(received.packets[1].first == 10);
        REQUIRE(received.packets[1].second == std::vector<uint8_t>{0xF0, 0x7D, 0x01, 0xF7});
        REQUIRE(received.packets[2].first == 20);
        REQUIRE(received.packets[2].second == std::vector<uint8_t>{0xB2, 7, 99});

        // Clearing the callback stops delivery.
        AUMIDIOutputCallbackStruct none{};
        REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MIDIOutputCallback,
                                               kAudioUnitScope_Global, 0, &none,
                                               sizeof(none)) == noErr);
        REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
        REQUIRE(received.calls == 1);
        instrument.DoCleanup();
    }

    SECTION("an instrument that produces no MIDI does not advertise it") {
        ScopedFactoryRegistration registration(create_instrument_processor);
        pulp::format::au::PulpAUInstrument instrument(nullptr);
        UInt32 size = 0;
        bool writable = false;
        REQUIRE(instrument.DispatchGetPropertyInfo(kAudioUnitProperty_MIDIOutputCallbackInfo,
                                                   kAudioUnitScope_Global, 0, size,
                                                   writable) != noErr);
    }
}

// A panic request reaches the host's MIDI-output callback: a note-off for the
// note the instrument left held, then the channel messages, all at offset 0.
TEST_CASE("AU v2 instrument delivers a panic to the host MIDI callback",
          "[au][auv2][instrument][midi-out][panic]") {
    constexpr UInt32 kFrames = 64;
    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags =
        kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;

    ScopedFactoryRegistration registration(create_midi_out_instrument_processor);
    pulp::format::au::PulpAUInstrument instrument(nullptr);
    REQUIRE(g_last_instrument_processor != nullptr);
    // aumu with produces_midi: requests are serviced and can reach the host.
    CHECK(g_last_instrument_processor->panic_capabilities().serviced);
    CHECK(g_last_instrument_processor->panic_capabilities().midi_out);

    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(format) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);

    struct Received {
        std::vector<std::pair<MIDITimeStamp, std::vector<uint8_t>>> packets;
    };
    Received received;
    AUMIDIOutputCallbackStruct callback{};
    callback.midiOutputCallback = [](void* user, const AudioTimeStamp*, UInt32,
                                     const MIDIPacketList* list) -> OSStatus {
        auto* r = static_cast<Received*>(user);
        const MIDIPacket* packet = &list->packet[0];
        for (UInt32 i = 0; i < list->numPackets; ++i) {
            // MIDIPacket is tightly packed, so its timestamp can sit at an address that
            // is not 8-byte aligned. Copy it out instead of reading it in place.
            MIDITimeStamp time_stamp = 0;
            std::memcpy(&time_stamp, &packet->timeStamp, sizeof(time_stamp));
            r->packets.push_back(
                {time_stamp, std::vector<uint8_t>(packet->data, packet->data + packet->length)});
            packet = MIDIPacketNext(packet);
        }
        return noErr;
    };
    callback.userData = &received;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MIDIOutputCallback,
                                           kAudioUnitScope_Global, 0, &callback,
                                           sizeof(callback)) == noErr);

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    // First block: the instrument sends note-on ch 1 / 60 and leaves it held.
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    received.packets.clear();

    g_last_instrument_processor->request_panic();
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);

    // Everything stamped at the block start is the panic (the fixture's own
    // events sit at offsets 5, 10 and 20). CoreMIDI may coalesce same-timestamp
    // messages, so compare the byte stream.
    std::vector<uint8_t> delivered, wanted = {0x81, 60, 0};
    for (const auto& packet : received.packets) {
        if (packet.first == 0)
            delivered.insert(delivered.end(), packet.second.begin(), packet.second.end());
    }
    std::array<pulp::midi::MidiEvent, pulp::midi::kMaxPanicMessages> messages;
    const auto count = pulp::midi::panic_messages(pulp::midi::PanicScope{}, messages);
    for (std::size_t i = 0; i < count; ++i)
        wanted.insert(wanted.end(),
                      {messages[i].data()[0], messages[i].data()[1], messages[i].data()[2]});
    CHECK(delivered.size() == wanted.size());
    CHECK(delivered == wanted);

    // Consumed once: the next block carries only the fixture's own events.
    received.packets.clear();
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    for (const auto& packet : received.packets)
        CHECK(packet.first != 0);
    instrument.DoCleanup();
}

// An AU v2 host learns that an instrument's latency or tail moved only
// through PropertyChanged; without it the host keeps compensating for the
// old latency.
TEST_CASE("AU v2 instrument fires PropertyChanged for a processor latency/tail change",
          "[au][auv2][instrument][latency][tail]") {
    ScopedFactoryRegistration registration(create_flagging_instrument_processor);
    g_instrument_flag_latency = false;
    g_instrument_flag_tail = false;
    constexpr UInt32 kFrames = 64;
    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags =
        kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;
    CapturingAUInstrument instrument(nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(format) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);
    auto count = [&](AudioUnitPropertyID id) {
        return std::count(instrument.changed.begin(), instrument.changed.end(), id);
    };
    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;

    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 0);
    REQUIRE(count(kAudioUnitProperty_TailTime) == 0);

    g_instrument_flag_latency = true;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 1);
    REQUIRE(count(kAudioUnitProperty_TailTime) == 0);

    g_instrument_flag_tail = true;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 1);
    REQUIRE(count(kAudioUnitProperty_TailTime) == 1);

    // Consumed: a block without a new flag does not notify again.
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 1);
    REQUIRE(count(kAudioUnitProperty_TailTime) == 1);
    instrument.DoCleanup();
}

// The worker's latency change reaches the host through the adapter: the
// listener flags the processor, the instrument adapter fires PropertyChanged,
// and kAudioUnitProperty_Latency reports the new value.
TEST_CASE("AU v2 instrument reports an AsyncBlockWorker latency change",
          "[au][auv2][instrument][latency][async-block-worker]") {
    ScopedFactoryRegistration registration(create_async_worker_instrument_processor);
    constexpr UInt32 kFrames = 64;
    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags =
        kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;
    CapturingAUInstrument instrument(nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(format) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);
    REQUIRE(g_async_worker_instrument != nullptr);
    auto count = [&](AudioUnitPropertyID id) {
        return std::count(instrument.changed.begin(), instrument.changed.end(), id);
    };
    auto latency_seconds = [&] {
        Float64 latency = -1.0;
        REQUIRE(instrument.DispatchGetProperty(kAudioUnitProperty_Latency, kAudioUnitScope_Global,
                                               0, &latency) == noErr);
        return latency;
    };
    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;

    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 0);
    REQUIRE(latency_seconds() == Catch::Approx(64.0 / 48000.0));

    REQUIRE(g_async_worker_instrument->worker.request_latency_blocks(3));
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 1);
    REQUIRE(latency_seconds() == Catch::Approx(3.0 * 64.0 / 48000.0));

    g_async_worker_instrument->worker.set_worker_latency_samples(10);
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 2);
    REQUIRE(latency_seconds() == Catch::Approx((3.0 * 64.0 + 10.0) / 48000.0));

    // No further change: no further notification.
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(count(kAudioUnitProperty_Latency) == 2);
    instrument.DoCleanup();
}

TEST_CASE("AU v2 host callbacks mark transport jumps for processor reset",
          "[au][auv2][transport][reset]") {
    ScopedFactoryRegistration registration(create_effect_processor);

    pulp::format::au::PulpAUEffect effect(nullptr);

    AUv2TransportCallbackState transport;
    HostCallbackInfo callbacks{};
    callbacks.hostUserData = &transport;
    callbacks.beatAndTempoProc = auv2_test_beat_and_tempo;
    callbacks.musicalTimeLocationProc = auv2_test_musical_time;
    callbacks.transportStateProc = auv2_test_transport_state;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_HostCallbacks,
                                       kAudioUnitScope_Global,
                                       0,
                                       &callbacks,
                                       sizeof(callbacks)) == noErr);

    constexpr UInt32 kFrames = 8;
    pulp::format::detail::PlayheadSnapshot previous;
    auto first = pulp::format::au::make_render_process_context(48000.0, kFrames);
    pulp::format::au::apply_host_callbacks_to_process_context(first, effect, previous,
                                                              fresh_bar_start());
    REQUIRE_FALSE(first.transport_jump);
    REQUIRE_FALSE(first.should_reset_dsp_state());
    REQUIRE(first.position_samples == 0);
    REQUIRE(first.is_playing);
    REQUIRE(first.has_transport(pulp::format::TransportField::Playing));
    REQUIRE(first.has_transport(pulp::format::TransportField::Looping));
    REQUIRE(first.has_transport(pulp::format::TransportField::Tempo));
    REQUIRE(first.has_transport(pulp::format::TransportField::BeatPosition));
    REQUIRE(first.has_transport(pulp::format::TransportField::SamplePosition));
    REQUIRE(first.has_transport(pulp::format::TransportField::TimeSignature));
    REQUIRE(first.has_transport(pulp::format::TransportField::Bar));
    REQUIRE(first.process_mode == pulp::format::ProcessMode::Realtime);
    REQUIRE(first.render_speed_hint == pulp::format::RenderSpeedHint::Realtime);

    transport.sample_position = kFrames;
    transport.beat = 1.0;
    auto continuous =
        pulp::format::au::make_render_process_context(48000.0, kFrames);
    pulp::format::au::apply_host_callbacks_to_process_context(continuous, effect, previous,
                                                              fresh_bar_start());
    REQUIRE_FALSE(continuous.transport_jump);
    REQUIRE_FALSE(continuous.should_reset_dsp_state());
    REQUIRE(continuous.position_samples == kFrames);

    transport.sample_position = 4096.0;
    transport.beat = 64.0;
    auto jumped = pulp::format::au::make_render_process_context(48000.0, kFrames);
    pulp::format::au::apply_host_callbacks_to_process_context(jumped, effect, previous,
                                                              fresh_bar_start());
    REQUIRE(jumped.transport_jump);
    REQUIRE(jumped.should_reset_dsp_state());
    REQUIRE(jumped.position_samples == 4096);
}

TEST_CASE("AU v2 host callbacks distinguish an ordinary cycle wrap from a seek",
          "[au][auv2][transport][loop-wrap]") {
    ScopedFactoryRegistration registration(create_effect_processor);
    pulp::format::au::PulpAUEffect effect(nullptr);

    AUv2TransportCallbackState transport;
    transport.is_cycling = true;
    transport.cycle_start = 4.0;
    transport.cycle_end = 8.0;
    HostCallbackInfo callbacks{};
    callbacks.hostUserData = &transport;
    callbacks.beatAndTempoProc = auv2_test_beat_and_tempo;
    callbacks.musicalTimeLocationProc = auv2_test_musical_time;
    callbacks.transportStateProc = auv2_test_transport_state;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_HostCallbacks,
                                       kAudioUnitScope_Global, 0,
                                       &callbacks, sizeof(callbacks)) == noErr);

    // At 48 kHz / 120 BPM, 480 samples advance the playhead by 0.02 beats.
    constexpr UInt32 kFrames = 480;
    pulp::format::detail::PlayheadSnapshot previous;
    transport.beat = 7.99;
    transport.sample_position = 191760.0;
    auto before_wrap =
        pulp::format::au::make_render_process_context(48000.0, kFrames);
    pulp::format::au::apply_host_callbacks_to_process_context(before_wrap, effect, previous,
                                                              fresh_bar_start());

    transport.beat = 4.01;
    transport.sample_position = 96240.0;
    auto wrapped =
        pulp::format::au::make_render_process_context(48000.0, kFrames);
    pulp::format::au::apply_host_callbacks_to_process_context(wrapped, effect, previous,
                                                              fresh_bar_start());
    REQUIRE(wrapped.transport_jump);
    REQUIRE(wrapped.ordinary_loop_wrap);
    REQUIRE(wrapped.should_reset_dsp_state());
    REQUIRE_FALSE(wrapped.should_reset_stream_history());

    // Staying in cycle mode does not make an arbitrary reposition a wrap.
    transport.beat = 6.0;
    transport.sample_position = 144000.0;
    auto seek = pulp::format::au::make_render_process_context(48000.0, kFrames);
    pulp::format::au::apply_host_callbacks_to_process_context(seek, effect, previous,
                                                              fresh_bar_start());
    REQUIRE(seek.transport_jump);
    REQUIRE_FALSE(seek.ordinary_loop_wrap);
    REQUIRE(seek.should_reset_stream_history());
}

TEST_CASE("AU v2 host callbacks leave a non-finite beat or tempo unknown",
          "[au][auv2][transport][slice]") {
    ScopedFactoryRegistration registration(create_effect_processor);
    pulp::format::au::PulpAUEffect effect(nullptr);

    AUv2TransportCallbackState transport;
    HostCallbackInfo callbacks{};
    callbacks.hostUserData = &transport;
    callbacks.beatAndTempoProc = auv2_test_beat_and_tempo;
    callbacks.musicalTimeLocationProc = auv2_test_musical_time;
    callbacks.transportStateProc = auv2_test_transport_state;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_HostCallbacks, kAudioUnitScope_Global, 0,
                                       &callbacks, sizeof(callbacks)) == noErr);
    using pulp::format::TransportField;
    constexpr UInt32 kFrames = 64, kSliceOffset = 32;
    const double inf = std::numeric_limits<double>::infinity();
    const double nan = std::numeric_limits<double>::quiet_NaN();

    // An infinite tempo with a slice offset: the beat advances by nothing it
    // cannot represent, and the bar stays derivable.
    transport.beat = 2.0;
    for (const double tempo : {inf, -inf, nan}) {
        CAPTURE(tempo);
        transport.tempo = tempo;
        pulp::format::detail::PlayheadSnapshot previous;
        auto ctx = pulp::format::au::make_render_process_context(48000.0, kFrames);
        pulp::format::au::apply_host_callbacks_to_process_context(ctx, effect, previous,
                                                                  fresh_bar_start(), kSliceOffset);
        REQUIRE_FALSE(ctx.has_transport(TransportField::Tempo));
        REQUIRE(ctx.has_transport(TransportField::BeatPosition));
        REQUIRE(ctx.position_beats == 2.0);
        REQUIRE(ctx.bar == 0);
    }

    // A non-finite host beat is not a position.
    transport.tempo = 120.0;
    for (const double beat : {inf, nan}) {
        CAPTURE(beat);
        transport.beat = beat;
        pulp::format::detail::PlayheadSnapshot previous;
        auto ctx = pulp::format::au::make_render_process_context(48000.0, kFrames);
        pulp::format::au::apply_host_callbacks_to_process_context(ctx, effect, previous,
                                                                  fresh_bar_start(), kSliceOffset);
        REQUIRE_FALSE(ctx.has_transport(TransportField::BeatPosition));
        REQUIRE_FALSE(ctx.has_transport(TransportField::Bar));
        REQUIRE(std::isfinite(ctx.position_beats));
        REQUIRE(ctx.bar == 0);
    }

    // A finite beat and a finite tempo whose slice advance overflows to
    // infinity leave the beat unknown, not a non-finite position.
    transport.beat = 1.0e308;
    transport.tempo = 1.0e308;
    {
        pulp::format::detail::PlayheadSnapshot overflow_previous;
        auto overflow = pulp::format::au::make_render_process_context(48000.0, kFrames);
        pulp::format::au::apply_host_callbacks_to_process_context(
            overflow, effect, overflow_previous, fresh_bar_start(), kSliceOffset);
        REQUIRE(std::isfinite(overflow.position_beats));
        REQUIRE_FALSE(overflow.has_transport(TransportField::BeatPosition));
        REQUIRE_FALSE(overflow.has_transport(TransportField::Bar));
    }
    // Same beat with an ordinary tempo is representable and stays valid.
    transport.tempo = 120.0;
    {
        pulp::format::detail::PlayheadSnapshot ordinary_previous;
        auto ordinary = pulp::format::au::make_render_process_context(48000.0, kFrames);
        pulp::format::au::apply_host_callbacks_to_process_context(
            ordinary, effect, ordinary_previous, fresh_bar_start(), kSliceOffset);
        REQUIRE(ordinary.has_transport(TransportField::BeatPosition));
    }

    // A finite beat can still be outside the representable int64 bar range.
    // It remains a valid beat position, but the derived bar must stay unknown.
    transport.beat = 1.0e300;
    transport.tempo = 120.0;
    pulp::format::detail::PlayheadSnapshot previous_extreme;
    auto extreme = pulp::format::au::make_render_process_context(48000.0, kFrames);
    pulp::format::au::apply_host_callbacks_to_process_context(extreme, effect, previous_extreme,
                                                              fresh_bar_start(), kSliceOffset);
    REQUIRE(extreme.has_transport(TransportField::BeatPosition));
    REQUIRE_FALSE(extreme.has_transport(TransportField::Bar));
    REQUIRE(extreme.bar == 0);

    // Control: a finite tempo advances the beat by the slice offset.
    transport.beat = 2.0;
    pulp::format::detail::PlayheadSnapshot previous;
    auto ctx = pulp::format::au::make_render_process_context(48000.0, kFrames);
    pulp::format::au::apply_host_callbacks_to_process_context(ctx, effect, previous,
                                                              fresh_bar_start(), kSliceOffset);
    REQUIRE(ctx.has_transport(TransportField::Tempo));
    REQUIRE(ctx.position_beats == 2.0 + 32.0 * 120.0 / (60.0 * 48000.0));
}

TEST_CASE("AU v2 host callbacks publish the bar start the host reports",
          "[au][auv2][transport][bar-start]") {
    ScopedFactoryRegistration registration(create_effect_processor);
    pulp::format::au::PulpAUEffect effect(nullptr);

    AUv2TransportCallbackState transport;
    HostCallbackInfo callbacks{};
    callbacks.hostUserData = &transport;
    callbacks.beatAndTempoProc = auv2_test_beat_and_tempo;
    callbacks.musicalTimeLocationProc = auv2_test_musical_time;
    callbacks.transportStateProc = auv2_test_transport_state;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_HostCallbacks, kAudioUnitScope_Global, 0,
                                       &callbacks, sizeof(callbacks)) == noErr);
    using pulp::format::TransportField;
    const auto render = [&](UInt32 slice_offset) {
        pulp::format::detail::PlayheadSnapshot previous;
        auto ctx = pulp::format::au::make_render_process_context(48000.0, 64);
        pulp::format::au::apply_host_callbacks_to_process_context(ctx, effect, previous,
                                                                  fresh_bar_start(), slice_offset);
        return ctx;
    };

    // 3/4 after one 4/4 bar.
    transport.time_sig_numerator = 3.0f;
    transport.beat = 5.0;
    transport.measure_downbeat = 4.0;
    const auto supplied = render(0);
    REQUIRE(supplied.has_transport(TransportField::BarStart));
    REQUIRE(supplied.bar_start_beats == 4.0);
    REQUIRE(supplied.bar == 1);

    transport.writes_downbeat = false;
    REQUIRE_FALSE(render(0).has_transport(TransportField::BarStart));
    transport.writes_downbeat = true;

    for (const double bad :
         {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
        transport.measure_downbeat = bad;
        const auto refused = render(0);
        REQUIRE_FALSE(refused.has_transport(TransportField::BarStart));
        REQUIRE(refused.bar_start_beats == 0.0);
    }
    transport.measure_downbeat = 4.0;

    // A previous bar's downbeat, or an unfilled zero, is not this bar's.
    for (const double stale : {1.0, 0.0, 2.0, 8.0}) {
        CAPTURE(stale);
        transport.measure_downbeat = stale;
        REQUIRE_FALSE(render(0).has_transport(TransportField::BarStart));
    }
    // Values REAPER 7.86 sends an AU. It counts each bar as its numerator in
    // quarter notes, and the error stays after the meter changes back. One
    // block alone is refused only when the value cannot start this bar.
    transport.time_sig_numerator = 4.0f;
    transport.beat = 41.0;
    transport.measure_downbeat = 64.0; // true line 40
    REQUIRE_FALSE(render(0).has_transport(TransportField::BarStart));
    // In eighths the first bars come out ahead of the playhead by whole bars.
    transport.time_sig_numerator = 7.0f;
    transport.time_sig_denominator = 8;
    transport.beat = 4.0;
    transport.measure_downbeat = 7.0;
    REQUIRE(render(0).bar_start_beats == 3.5);
    // The same fields from a host that counts correctly.
    transport.time_sig_numerator = 7.0f;
    transport.time_sig_denominator = 8;
    transport.beat = 20.0;
    transport.measure_downbeat = 19.5;
    REQUIRE(render(0).bar_start_beats == 19.5);
    transport.time_sig_numerator = 3.0f;
    transport.time_sig_denominator = 4;

    // Pre-roll: negative position and downbeat are ordinary values.
    transport.beat = -1.0;
    transport.measure_downbeat = -3.0;
    const auto pre_roll = render(0);
    REQUIRE(pre_roll.has_transport(TransportField::BarStart));
    REQUIRE(pre_roll.bar_start_beats == -3.0);
    transport.beat = 5.0;
    transport.measure_downbeat = 4.0;

    // A slice keeps the downbeat only while it stays in that bar. 32 frames at
    // 120 BPM and 48 kHz advance 1/750 of a beat.
    REQUIRE(render(32).has_transport(TransportField::BarStart));
    transport.beat = 6.999;
    REQUIRE(render(0).has_transport(TransportField::BarStart));
    const auto crossed = render(32);
    REQUIRE(crossed.position_beats > 7.0);
    REQUIRE_FALSE(crossed.has_transport(TransportField::BarStart));
    REQUIRE(crossed.bar_start_beats == 0.0);
}

namespace {
struct SongBar {
    double at; // quarter notes
    int numerator, denominator;
};

// Plays a song through the AU v2 host callbacks the way a host does, and says
// for each block what the plug-in was told and what is true.
struct BarStartSong {
    explicit BarStartSong(const std::vector<std::array<int, 3>>& meters) { // count, n, d
        double at = 0.0;
        for (const auto& [count, n, d] : meters)
            for (int i = 0; i < count; ++i) {
                bars.push_back({at, n, d});
                at += 4.0 * n / d;
            }
        end = at;
        callbacks.hostUserData = &transport;
        callbacks.beatAndTempoProc = auv2_test_beat_and_tempo;
        callbacks.musicalTimeLocationProc = auv2_test_musical_time;
        callbacks.transportStateProc = auv2_test_transport_state;
        REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_HostCallbacks, kAudioUnitScope_Global,
                                           0, &callbacks, sizeof(callbacks)) == noErr);
    }

    struct Heard {
        double right = 0.0, wrong = 0.0, unknown = 0.0; // quarter notes played
        double longest_wrong = 0.0;
        bool came_back = false; // known again after it was dropped
    };

    // `counts_quarters` is what REAPER 7.86 does. `slices` splits each render.
    Heard play(double from, double to, bool counts_quarters, int slices = 1) {
        using pulp::format::TransportField;
        Heard heard;
        double wrong_run = 0.0;
        bool dropped = false;
        const int frames = 480 / slices;
        const double beats = 480.0 * transport.tempo / (60.0 * 48000.0);
        transport.is_playing = true;
        for (double beat = from; beat < to - 1.0e-9; beat += beats) {
            std::size_t bar = 0;
            double numerators = 0.0;
            while (bar + 1 < bars.size() && bars[bar + 1].at <= beat + 1.0e-9)
                numerators += bars[bar++].numerator;
            transport.beat = beat;
            transport.time_sig_numerator = static_cast<Float32>(bars[bar].numerator);
            transport.time_sig_denominator = static_cast<UInt32>(bars[bar].denominator);
            transport.measure_downbeat = counts_quarters ? numerators : bars[bar].at;
            for (int slice = 0; slice < slices; ++slice) {
                auto ctx = pulp::format::au::make_render_process_context(48000.0, frames);
                pulp::format::au::apply_host_callbacks_to_process_context(
                    ctx, effect, previous, check, static_cast<UInt32>(slice * frames));
                if (slice > 0)
                    continue;
                if (!ctx.has_transport(TransportField::BarStart)) {
                    heard.unknown += beats;
                    dropped = true;
                    wrong_run = 0.0;
                    continue;
                }
                heard.came_back = heard.came_back || dropped;
                if (std::abs(ctx.bar_start_beats - bars[bar].at) < 1.0e-6) {
                    heard.right += beats;
                    wrong_run = 0.0;
                } else {
                    heard.wrong += beats;
                    wrong_run += beats;
                    heard.longest_wrong = std::max(heard.longest_wrong, wrong_run);
                }
            }
        }
        return heard;
    }

    void stop() {
        transport.is_playing = false;
        auto ctx = pulp::format::au::make_render_process_context(48000.0, 480);
        pulp::format::au::apply_host_callbacks_to_process_context(ctx, effect, previous, check);
    }

    std::vector<SongBar> bars;
    double end = 0.0;
    AUv2TransportCallbackState transport;
    HostCallbackInfo callbacks{};
    ScopedFactoryRegistration registration{create_effect_processor};
    pulp::format::au::PulpAUEffect effect{nullptr};
    pulp::format::detail::PlayheadSnapshot previous;
    pulp::format::detail::HostBarStartCheck check;
};
} // namespace

TEST_CASE("AU v2 never withholds a correct bar start while the song plays",
          "[au][auv2][transport][bar-start]") {
    const int slices = GENERATE(1, 3);
    CAPTURE(slices);
    BarStartSong song({{2, 4, 4}, {3, 7, 8}, {1, 2, 2}, {4, 3, 4}, {2, 5, 8}, {2, 4, 4}});
    for (const double from : {0.0, 9.0, 20.123}) {
        CAPTURE(from);
        const auto heard = song.play(from, song.end, false, slices);
        CHECK(heard.unknown == 0.0);
        CHECK(heard.wrong == 0.0);
        song.stop();
    }
    // A loop across a meter change: the wrap is a jump, not a contradiction.
    for (int pass = 0; pass < 3; ++pass) {
        const auto heard = song.play(6.0, 13.5, false, slices);
        CHECK(heard.unknown == 0.0);
        CHECK(heard.wrong == 0.0);
    }
}

TEST_CASE("AU v2 drops a bar start that contradicts itself", "[au][auv2][transport][bar-start]") {
    const int slices = GENERATE(1, 3);
    CAPTURE(slices);

    SECTION("right until the meter that breaks the count") {
        BarStartSong song({{4, 4, 4}, {2, 7, 8}, {4, 4, 4}});
        const auto heard = song.play(0.0, song.end, true, slices);
        CHECK(heard.right >= 16.0);
        CHECK(heard.longest_wrong <= 4.0 + 0.1);
        CHECK(heard.unknown > 0.0);
        CHECK_FALSE(heard.came_back);
    }
    SECTION("wrong from the start, then none until the next start") {
        // After one 7/8 bar the value is 3.5 quarter notes ahead in 4/4.
        BarStartSong song({{1, 7, 8}, {12, 4, 4}});
        const auto heard = song.play(4.5, song.end, true, slices);
        CHECK(heard.longest_wrong <= 4.0);
        CHECK(heard.unknown > 30.0);
        CHECK_FALSE(heard.came_back);
        // Stopping alone does not bring it back. A start does, and the value
        // is used again until it contradicts itself again.
        song.stop();
        const auto again = song.play(7.0, 7.3, true, slices);
        CHECK(again.wrong > 0.0);
    }
    SECTION("one meter in eighths all through is moved back to the right line") {
        BarStartSong song({{10, 7, 8}});
        const auto heard = song.play(0.0, song.end, true, slices);
        CHECK(heard.wrong == 0.0);
        CHECK(heard.right > 3.4);
        CHECK_FALSE(heard.came_back);
    }
}

TEST_CASE("AU v3 publishes the bar start the musical context reports",
          "[au][auv3][transport][bar-start]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TBrS';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);
        NSError* error = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                          options:0
                                                                            error:&error];
        REQUIRE(unit != nil);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        REQUIRE([unit allocateRenderResourcesAndReturnError:&error]);

        constexpr UInt32 kFrames = 8;
        float left[kFrames] = {};
        float right[kFrames] = {};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0] = {1, kFrames * sizeof(float), left};
        output.list.mBuffers[1] = {1, kFrames * sizeof(float), right};

        __block double downbeat = 4.0;
        __block double position = 5.0;
        __block bool writes_downbeat = true;
        unit.musicalContextBlock = ^BOOL(double* tempo, double* numerator, NSInteger* denominator,
                                         double* beat, NSInteger* to_next, double* out_downbeat) {
          if (tempo)
              *tempo = 120.0;
          if (numerator)
              *numerator = 3.0;
          if (denominator)
              *denominator = 4;
          if (beat)
              *beat = position;
          if (to_next)
              *to_next = 0;
          if (out_downbeat && writes_downbeat)
              *out_downbeat = downbeat;
          return YES;
        };

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        AUInternalRenderBlock block = [unit internalRenderBlock];
        const auto render = [&] {
            REQUIRE(block(&flags, &timestamp, kFrames, 0, &output.list, nullptr, nil) == noErr);
            return processor->last_context;
        };

        using pulp::format::TransportField;
        const auto supplied = render();
        REQUIRE(supplied.has_transport(TransportField::BarStart));
        REQUIRE(supplied.bar_start_beats == 4.0);

        writes_downbeat = false;
        REQUIRE_FALSE(render().has_transport(TransportField::BarStart));
        writes_downbeat = true;
        downbeat = std::numeric_limits<double>::quiet_NaN();
        REQUIRE_FALSE(render().has_transport(TransportField::BarStart));
        for (const double stale : {1.0, 0.0, 2.0, 8.0}) {
            CAPTURE(stale);
            downbeat = stale;
            REQUIRE_FALSE(render().has_transport(TransportField::BarStart));
        }
        position = -1.0;
        downbeat = -3.0;
        const auto pre_roll = render();
        REQUIRE(pre_roll.has_transport(TransportField::BarStart));
        REQUIRE(pre_roll.bar_start_beats == -3.0);

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 fullState round-trips plugin-owned payload",
          "[au][auv3][state]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* saver_error = nil;
        PulpAudioUnit* saver =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&saver_error];
        REQUIRE(saver != nil);
        REQUIRE(saver_error == nil);
        auto* saver_processor = g_last_effect_processor;
        REQUIRE(saver_processor != nullptr);
        saver_processor->state().set_value(1, -14.0f);
        saver_processor->plugin_state = "view=60-12000";

        NSDictionary<NSString*, id>* saved = [saver fullState];
        REQUIRE(saved != nil);
        NSData* payload = saved[@"pulpState"];
        REQUIRE(payload != nil);
        require_plst_blob(static_cast<const uint8_t*>(payload.bytes), payload.length);

        NSError* loader_error = nil;
        PulpAudioUnit* loader =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&loader_error];
        REQUIRE(loader != nil);
        REQUIRE(loader_error == nil);
        auto* loader_processor = g_last_effect_processor;
        REQUIRE(loader_processor != nullptr);
        loader_processor->state().set_value(1, 3.0f);
        loader_processor->plugin_state = "stale";

        [loader setFullState:saved];
        REQUIRE_THAT(loader_processor->state().get_value(1), WithinAbs(-14.0, 0.01));
        REQUIRE(loader_processor->plugin_state == "view=60-12000");

        [loader release];
        [saver release];
    }
}

TEST_CASE("AU v3 routes channel-wide MIDI into per-note MPE expression",
          "[au][auv3][mpe]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_MusicDevice;
        desc.componentSubType = 'TstM';
        desc.componentManufacturer = 'Plup';

        // Snapshot of one render-block invocation, copied out of the processor
        // BEFORE the owning unit is released (the processor is owned by the
        // unit's bridge, so it dangles after -release).
        struct DriveResult {
            bool mpe_input_present = false;
            int process_count = 0;
            std::vector<CapturedMpeEvent> captured;
        };

        auto drive_block = [&](bool declare_mpe) -> DriveResult {
            g_au_mpe_declare = declare_mpe;
            ScopedFactoryRegistration registration(create_mpe_instrument_processor);

            NSError* error = nil;
            PulpAudioUnit* unit =
                [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                           options:0
                                                             error:&error];
            REQUIRE(unit != nil);
            REQUIRE(error == nil);

            auto* processor = g_last_mpe_processor;
            REQUIRE(processor != nullptr);

            NSError* allocate_error = nil;
            REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
            REQUIRE(allocate_error == nil);

            constexpr UInt32 kFrames = 16;
            float left[kFrames] = {};
            float right[kFrames] = {};
            struct StereoBufferList {
                AudioBufferList list;
                AudioBuffer extra[1];
            } output{};
            output.list.mNumberBuffers = 2;
            output.list.mBuffers[0].mNumberChannels = 1;
            output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
            output.list.mBuffers[0].mData = left;
            output.list.mBuffers[1].mNumberChannels = 1;
            output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
            output.list.mBuffers[1].mData = right;

            // Channel-wide MIDI on MPE lower-zone member channel 1 (0-based):
            // a note-on plus the three expression axes the MpeVoiceTracker
            // narrows into per-note pitch bend / timbre / pressure. Linked in
            // host delivery order (the AU render path does not sort midi_in).
            std::array<AURenderEvent, 4> events{};
            auto set_midi = [](AURenderEvent& e, uint8_t s, uint8_t d1, uint8_t d2,
                               uint16_t len) {
                e.MIDI.eventType = AURenderEventMIDI;
                e.MIDI.eventSampleTime = 0;
                e.MIDI.length = len;
                e.MIDI.cable = 0;
                e.MIDI.data[0] = s;
                e.MIDI.data[1] = d1;
                e.MIDI.data[2] = d2;
            };
            set_midi(events[0], 0x91, 60, 100, 3);    // note-on, member ch, note 60
            set_midi(events[1], 0xE1, 0x00, 0x60, 3); // pitch bend up (0x3000)
            set_midi(events[2], 0xB1, 74, 100, 3);    // CC74 → timbre
            set_midi(events[3], 0xD1, 80, 0, 2);      // channel pressure
            events[0].MIDI.next = &events[1];
            events[1].MIDI.next = &events[2];
            events[2].MIDI.next = &events[3];
            events[3].MIDI.next = nullptr;

            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp timestamp{};
            timestamp.mFlags = kAudioTimeStampSampleTimeValid;
            timestamp.mSampleTime = 0;

            AUInternalRenderBlock block = [unit internalRenderBlock];
            REQUIRE(block != nil);
            auto status = block(&flags, &timestamp, kFrames, 0, &output.list,
                                &events[0], nil);
            REQUIRE(status == noErr);

            DriveResult result;
            result.mpe_input_present = processor->mpe_input_present;
            result.process_count = processor->process_count;
            result.captured = processor->captured;

            [unit deallocateRenderResources];
            [unit release];
            return result;
        };

        SECTION("opted-in instrument receives routed per-note expression") {
            const DriveResult r = drive_block(/*declare_mpe=*/true);
            REQUIRE(r.process_count == 1);
            REQUIRE(r.mpe_input_present);

            using K = pulp::midi::MpeExpressionEvent::Kind;
            const auto& evs = r.captured;
            auto has = [&](K k) {
                return std::any_of(evs.begin(), evs.end(),
                    [&](const CapturedMpeEvent& e) { return e.kind == k; });
            };
            REQUIRE(has(K::NoteOn));
            REQUIRE(has(K::PitchBend));
            REQUIRE(has(K::Timbre));
            REQUIRE(has(K::Pressure));

            // Every emitted event carries the note-on's identity (member
            // channel 1, note 60): the channel-wide MIDI was narrowed onto the
            // one active note.
            for (const auto& e : evs) {
                REQUIRE(e.channel == 1);
                REQUIRE(e.note == 60);
            }

            auto first = [&](K k) -> const CapturedMpeEvent& {
                auto it = std::find_if(evs.begin(), evs.end(),
                    [&](const CapturedMpeEvent& e) { return e.kind == k; });
                REQUIRE(it != evs.end());
                return *it;
            };
            REQUIRE(first(K::PitchBend).pitch_bend_semitones > 0.0f);
            REQUIRE_THAT(first(K::Timbre).timbre,
                         WithinAbs(100.0f / 127.0f, 1e-3f));
            REQUIRE_THAT(first(K::Pressure).pressure,
                         WithinAbs(80.0f / 127.0f, 1e-3f));
        }

        SECTION("non-opted-in instrument gets a null mpe_input") {
            const DriveResult r = drive_block(/*declare_mpe=*/false);
            REQUIRE(r.process_count == 1);
            REQUIRE_FALSE(r.mpe_input_present);
            REQUIRE(r.captured.empty());
        }
    }
    g_au_mpe_declare = true;
}

TEST_CASE("AU v3 negotiates MIDI 2.0 and delivers UMP channel voice at full resolution",
          "[au][auv3][ump][midi2]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_MusicDevice;
        desc.componentSubType = 'TstU';
        desc.componentManufacturer = 'Plup';

        // 16-bit velocity whose low 9 bits are non-zero: a 7-bit transport
        // cannot represent it, so seeing it intact proves the value never went
        // through a MIDI 1.0 narrowing on the way in.
        constexpr uint16_t kVelocity16 = 0xABCD;
        constexpr uint32_t kPressure32 = 0x2468ACE0u;
        constexpr uint8_t kChannel = 3;
        constexpr uint8_t kNote = 60;

        struct DriveResult {
            MIDIProtocolID protocol = kMIDIProtocol_1_0;
            bool ump_input_present = false;
            int process_count = 0;
            std::vector<CapturedUmpPacket> ump;
            std::vector<pulp::midi::MidiEvent> midi1;
        };

        auto drive_block = [&](bool declare_ump) -> DriveResult {
            g_au_ump_declare = declare_ump;
            ScopedFactoryRegistration registration(create_ump_instrument_processor);

            NSError* error = nil;
            PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                              options:0
                                                                                error:&error];
            REQUIRE(unit != nil);
            REQUIRE(error == nil);

            auto* processor = g_last_ump_processor;
            REQUIRE(processor != nullptr);

            DriveResult result;
            result.protocol = unit.AudioUnitMIDIProtocol;

            NSError* allocate_error = nil;
            REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
            REQUIRE(allocate_error == nil);

            constexpr UInt32 kFrames = 16;
            float left[kFrames] = {};
            float right[kFrames] = {};
            struct StereoBufferList {
                AudioBufferList list;
                AudioBuffer extra[1];
            } output{};
            output.list.mNumberBuffers = 2;
            output.list.mBuffers[0].mNumberChannels = 1;
            output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
            output.list.mBuffers[0].mData = left;
            output.list.mBuffers[1].mNumberChannels = 1;
            output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
            output.list.mBuffers[1].mData = right;

            // One MIDIEventList packet carrying three MIDI 2.0 channel-voice
            // (type 0x4) messages back to back — the shape a host that has
            // accepted kMIDIProtocol_2_0 delivers.
            const auto note_on = pulp::midi::UmpPacket::note_on_2(
                /*group=*/0, kChannel, kNote, kVelocity16);
            // Channel pressure has no factory; build it by hand. This is the
            // MPE pressure axis, and the message type whose MIDI 1.0
            // projection the conversion layer previously had no case for.
            pulp::midi::UmpPacket pressure;
            pressure.word_count = 2;
            pressure.words[0] = (0x4u << 28) | (uint32_t(0xD0u | (kChannel & 0x0F)) << 16);
            pressure.words[1] = kPressure32;
            // Per-note pitch bend has NO MIDI 1.0 equivalent, so it can only
            // arrive through the native UMP stream.
            const auto per_note_bend = pulp::midi::UmpPacket::per_note_pitch_bend(
                /*group=*/0, kChannel, kNote, 0xC0000000u);

            AURenderEvent event{};
            event.MIDIEventsList.next = nullptr;
            event.MIDIEventsList.eventSampleTime = 0;
            event.MIDIEventsList.eventType = AURenderEventMIDIEventList;
            event.MIDIEventsList.reserved = 0;
            event.MIDIEventsList.cable = 0;
            MIDIEventList& list = event.MIDIEventsList.eventList;
            list.protocol = kMIDIProtocol_2_0;
            list.numPackets = 1;
            list.packet[0].timeStamp = 0;
            UInt32 w = 0;
            const std::array<pulp::midi::UmpPacket, 3> packets{note_on, pressure, per_note_bend};
            for (const auto& packet : packets) {
                for (int i = 0; i < packet.word_count; ++i)
                    list.packet[0].words[w++] = packet.words[i];
            }
            list.packet[0].wordCount = w;

            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp timestamp{};
            timestamp.mFlags = kAudioTimeStampSampleTimeValid;
            timestamp.mSampleTime = 0;

            AUInternalRenderBlock block = [unit internalRenderBlock];
            REQUIRE(block != nil);
            auto status = block(&flags, &timestamp, kFrames, 0, &output.list, &event, nil);
            REQUIRE(status == noErr);

            result.ump_input_present = processor->ump_input_present;
            result.process_count = processor->process_count;
            result.ump = processor->captured_ump;
            result.midi1 = processor->captured_midi1;

            [unit deallocateRenderResources];
            [unit release];
            return result;
        };

        SECTION("opted-in instrument receives native MIDI 2.0 resolution") {
            const DriveResult r = drive_block(/*declare_ump=*/true);
            REQUIRE(r.process_count == 1);

            // The unit tells the host it wants MIDI 2.0; without this the host
            // narrows everything to 7 bits before the adapter ever runs.
            REQUIRE(r.protocol == kMIDIProtocol_2_0);
            REQUIRE(r.ump_input_present);
            REQUIRE(r.ump.size() == 3);

            const auto& on = r.ump[0];
            REQUIRE(on.message_type == 0x4);
            REQUIRE(on.status == (0x90 | kChannel));
            REQUIRE(on.channel == kChannel);
            REQUIRE(on.note == kNote);
            // The whole point: 16 bits in, 16 bits out.
            REQUIRE(on.velocity_16 == kVelocity16);

            const auto& press = r.ump[1];
            REQUIRE(press.message_type == 0x4);
            REQUIRE(press.status == (0xD0 | kChannel));
            REQUIRE(press.data_32 == kPressure32);

            // Per-note pitch bend reaches the processor only because the native
            // stream is published — it has no MIDI 1.0 representation at all.
            const auto& bend = r.ump[2];
            REQUIRE(bend.message_type == 0x4);
            REQUIRE(bend.status == (0x60 | kChannel));
            REQUIRE(bend.note == kNote);
            REQUIRE(bend.data_32 == 0xC0000000u);

            // The MIDI 1.0 projection runs alongside, so a processor that also
            // reads the plain MidiBuffer (and the MPE sidecar that runs off it)
            // still sees the note and the pressure.
            REQUIRE(r.midi1.size() == 2);
            REQUIRE(r.midi1[0].is_note_on());
            REQUIRE(r.midi1[0].note() == kNote);
            REQUIRE(r.midi1[0].channel() == kChannel);
            REQUIRE(r.midi1[1].data()[0] == (0xD0 | kChannel));
            REQUIRE(r.midi1[1].data()[1] == static_cast<uint8_t>(kPressure32 >> 25));
        }

        SECTION("instrument without supports_ump keeps legacy delivery") {
            const DriveResult r = drive_block(/*declare_ump=*/false);
            REQUIRE(r.process_count == 1);

            // No protocol negotiation: the unit defers to the base class, so
            // the host keeps sending legacy MIDI exactly as it does today.
            REQUIRE(r.protocol != kMIDIProtocol_2_0);
            REQUIRE_FALSE(r.ump_input_present);
            REQUIRE(r.ump.empty());

            // Channel voice still reaches the MidiBuffer — decoding an event
            // list is a fix for silently discarded notes, not an opt-in.
            REQUIRE(r.midi1.size() == 2);
            REQUIRE(r.midi1[0].is_note_on());
            REQUIRE(r.midi1[0].note() == kNote);
        }
    }
    g_au_ump_declare = true;
}

TEST_CASE("AU v3 promotes short MIDI into the UMP stream for an opted-in plugin",
          "[au][auv3][ump][midi2]") {
    // A host may keep sending AURenderEventMIDI even after the unit reports
    // kMIDIProtocol_2_0 — the protocol governs MIDIEventList delivery, not
    // whether short MIDI stops. Without promotion an opted-in Processor that
    // reads ump_input() alone would see an empty buffer and lose every note.
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_MusicDevice;
        desc.componentSubType = 'TstU';
        desc.componentManufacturer = 'Plup';

        g_au_ump_declare = true;
        ScopedFactoryRegistration registration(create_ump_instrument_processor);

        NSError* error = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                          options:0
                                                                            error:&error];
        REQUIRE(unit != nil);
        auto* processor = g_last_ump_processor;
        REQUIRE(processor != nullptr);

        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);

        constexpr UInt32 kFrames = 16;
        float left[kFrames] = {};
        float right[kFrames] = {};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0].mNumberChannels = 1;
        output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[0].mData = left;
        output.list.mBuffers[1].mNumberChannels = 1;
        output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[1].mData = right;

        AURenderEvent event{};
        event.MIDI.eventType = AURenderEventMIDI;
        event.MIDI.eventSampleTime = 0;
        event.MIDI.length = 3;
        event.MIDI.cable = 0;
        event.MIDI.data[0] = 0x92; // note-on, channel 2
        event.MIDI.data[1] = 64;
        event.MIDI.data[2] = 127;
        event.MIDI.next = nullptr;

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        timestamp.mFlags = kAudioTimeStampSampleTimeValid;
        timestamp.mSampleTime = 0;

        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);
        REQUIRE(block(&flags, &timestamp, kFrames, 0, &output.list, &event, nil) == noErr);

        const auto ump = processor->captured_ump;
        const auto midi1 = processor->captured_midi1;
        [unit deallocateRenderResources];
        [unit release];
        g_au_ump_declare = true;

        REQUIRE(ump.size() == 1);
        REQUIRE(ump[0].message_type == 0x4);
        REQUIRE(ump[0].status == 0x92);
        REQUIRE(ump[0].note == 64);
        // 7-bit 127 scales to full-scale 16-bit, not 127 << 9.
        REQUIRE(ump[0].velocity_16 == 0xFFFF);
        // The MIDI 1.0 event is still delivered too — promotion adds a
        // transport, it does not replace one.
        REQUIRE(midi1.size() == 1);
        REQUIRE(midi1[0].is_note_on());
        REQUIRE(midi1[0].note() == 64);
    }
}

TEST_CASE("AU v3 places MIDI event times and refuses those outside the block",
          "[au][auv3][midi][process-timing]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_MusicDevice;
        desc.componentSubType = 'TstU';
        desc.componentManufacturer = 'Plup';

        g_au_ump_declare = false;
        ScopedFactoryRegistration registration(create_ump_instrument_processor);
        NSError* error = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                          options:0
                                                                            error:&error];
        REQUIRE(unit != nil);
        auto* processor = g_last_ump_processor;
        REQUIRE(processor != nullptr);
        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);

        constexpr UInt32 kFrames = 16;
        float left[kFrames] = {};
        float right[kFrames] = {};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0].mNumberChannels = 1;
        output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[0].mData = left;
        output.list.mBuffers[1].mNumberChannels = 1;
        output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[1].mData = right;

        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);
        struct Rendered {
            std::vector<int32_t> offsets;
            std::vector<uint8_t> notes;
            uint32_t refused = 0;
            bool reset = false;
        };
        // Each event is a note-on whose key is its index, so the test can
        // tell which events were delivered.
        auto render = [&](std::optional<double> sample_time,
                          const std::vector<AUEventSampleTime>& times) {
            std::vector<AURenderEvent> events(times.size());
            for (std::size_t i = 0; i < times.size(); ++i) {
                events[i].MIDI.eventType = AURenderEventMIDI;
                events[i].MIDI.eventSampleTime = times[i];
                events[i].MIDI.length = 3;
                events[i].MIDI.data[0] = 0x90;
                events[i].MIDI.data[1] = static_cast<uint8_t>(i);
                events[i].MIDI.data[2] = 100;
                events[i].MIDI.next = i + 1 < times.size() ? &events[i + 1] : nullptr;
            }
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp timestamp{};
            timestamp.mFlags = sample_time ? kAudioTimeStampSampleTimeValid : 0;
            timestamp.mSampleTime = sample_time.value_or(0.0);
            REQUIRE(block(&flags, &timestamp, kFrames, 0, &output.list,
                          events.empty() ? nullptr : &events[0], nil) == noErr);
            Rendered r;
            for (const auto& e : processor->captured_midi1) {
                r.offsets.push_back(e.sample_offset);
                r.notes.push_back(e.note());
            }
            r.refused = processor->last_refused_events;
            r.reset = processor->last_reset_requested;
            return r;
        };

        const AUEventSampleTime now = AUEventSampleTimeImmediate;
        // Positive control: absolute times inside the block, the last frame,
        // and an immediate offset, each delivered at its offset into the block.
        const auto in_block = render(1000.0, {1000, 1000 + kFrames - 1, now + 4});
        REQUIRE(in_block.offsets == std::vector<int32_t>{0, kFrames - 1, 4});
        REQUIRE(in_block.refused == 0);

        // Planted negatives: at the end, before the block, a huge offset, and
        // a small positive time that is absolute on the render axis (the AU
        // immediate window is the separate negative sentinel range, so 5 lies
        // before a block that starts at 1000 and is not offset 5). One
        // in-block event survives; none is moved to a block edge.
        const auto out_of_block =
            render(1000.0, {1000 + kFrames, 999, 1000 + (AUEventSampleTime{1} << 40), 5, 1003});
        REQUIRE(out_of_block.offsets == std::vector<int32_t>{3});
        REQUIRE(out_of_block.notes == std::vector<uint8_t>{4});
        REQUIRE(out_of_block.refused == 4);

        // Without a valid sample time an absolute time cannot be placed and
        // is refused; an AUEventSampleTimeImmediate time still is an offset.
        const auto unclocked = render(std::nullopt, {3, now + 2});
        REQUIRE(unclocked.offsets == std::vector<int32_t>{2});
        REQUIRE(unclocked.notes == std::vector<uint8_t>{1});
        REQUIRE(unclocked.refused == 1);

        // A block that refused an event owes the next block a reset, since
        // the refused event may have been a release: each refusing render
        // above is followed by one, and a render after a clean block is not.
        REQUIRE_FALSE(in_block.reset);
        REQUIRE_FALSE(out_of_block.reset);
        REQUIRE(unclocked.reset);
        REQUIRE(render(1016.0, {}).reset);
        REQUIRE_FALSE(render(1032.0, {}).reset);

        [unit deallocateRenderResources];
        [unit release];
        g_au_ump_declare = true;
    }
}

TEST_CASE("AU adapters advertise descriptor-declared MPE support to the host",
          "[au][auv2][auv3][mpe][negotiation]") {
    SECTION("AU v3 supportsMPE follows the descriptor") {
        @autoreleasepool {
            AudioComponentDescription desc{};
            desc.componentType = kAudioUnitType_MusicDevice;
            desc.componentSubType = 'TstM';
            desc.componentManufacturer = 'Plup';

            auto supports = [&](bool declare_mpe) -> BOOL {
                g_au_mpe_declare = declare_mpe;
                ScopedFactoryRegistration registration(create_mpe_instrument_processor);
                NSError* error = nil;
                PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                                  options:0
                                                                                    error:&error];
                REQUIRE(unit != nil);
                const BOOL value = unit.supportsMPE;
                [unit release];
                return value;
            };

            REQUIRE(supports(/*declare_mpe=*/true) == YES);
            REQUIRE(supports(/*declare_mpe=*/false) == NO);
        }
        g_au_mpe_declare = true;
    }

    SECTION("AU v2 answers kAudioUnitProperty_SupportsMPE") {
        // The v2 bridge of the same property. An MPE-aware host reads it to
        // decide whether to route an MPE zone here at all.
        {
            g_au_mpe_declare = true;
            ScopedFactoryRegistration registration(create_mpe_instrument_processor);
            pulp::format::au::PulpAUInstrument unit(nullptr);

            UInt32 size = 0;
            bool writable = true;
            REQUIRE(unit.GetPropertyInfo(kAudioUnitProperty_SupportsMPE, kAudioUnitScope_Global, 0,
                                         size, writable) == noErr);
            REQUIRE(size == sizeof(UInt32));
            REQUIRE_FALSE(writable);

            UInt32 value = 0;
            REQUIRE(unit.GetProperty(kAudioUnitProperty_SupportsMPE, kAudioUnitScope_Global, 0,
                                     &value) == noErr);
            REQUIRE(value == 1);
        }
        {
            g_au_mpe_declare = false;
            ScopedFactoryRegistration registration(create_mpe_instrument_processor);
            pulp::format::au::PulpAUInstrument unit(nullptr);

            UInt32 size = 0;
            bool writable = true;
            REQUIRE(unit.GetPropertyInfo(kAudioUnitProperty_SupportsMPE, kAudioUnitScope_Global, 0,
                                         size, writable) == kAudioUnitErr_InvalidProperty);

            UInt32 value = 0;
            REQUIRE(unit.GetProperty(kAudioUnitProperty_SupportsMPE, kAudioUnitScope_Global, 0,
                                     &value) == kAudioUnitErr_InvalidProperty);
        }
        g_au_mpe_declare = true;
    }
}

TEST_CASE("AU v3 channel capabilities derive the accepted main-bus pairs",
          "[au][auv3][bus-layout][negotiation]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentManufacturer = 'Plup';

        SECTION("implicit mono") {
            desc.componentSubType = 'TMon';
            ScopedFactoryRegistration registration(create_mono_processor);
            NSError* error = nil;
            PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                              options:0
                                                                                error:&error];
            REQUIRE(unit != nil);
            REQUIRE(error == nil);
            NSArray<NSNumber*>* capabilities = [unit channelCapabilities];
            REQUIRE(capabilities.count == 8);
            REQUIRE([capabilities[0] intValue] == 1);
            REQUIRE([capabilities[1] intValue] == 1);
            REQUIRE([capabilities[2] intValue] == 1);
            REQUIRE([capabilities[3] intValue] == 2);
            REQUIRE([capabilities[4] intValue] == 2);
            REQUIRE([capabilities[5] intValue] == 1);
            REQUIRE([capabilities[6] intValue] == 2);
            REQUIRE([capabilities[7] intValue] == 2);
            [unit release];
        }

        SECTION("implicit stereo") {
            desc.componentSubType = 'TSte';
            ScopedFactoryRegistration registration(create_effect_processor);
            NSError* error = nil;
            PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                              options:0
                                                                                error:&error];
            REQUIRE(unit != nil);
            REQUIRE(error == nil);
            NSArray<NSNumber*>* capabilities = [unit channelCapabilities];
            REQUIRE(capabilities.count == 8);
            REQUIRE([capabilities[0] intValue] == 1);
            REQUIRE([capabilities[1] intValue] == 1);
            REQUIRE([capabilities[2] intValue] == 1);
            REQUIRE([capabilities[3] intValue] == 2);
            REQUIRE([capabilities[4] intValue] == 2);
            REQUIRE([capabilities[5] intValue] == 1);
            REQUIRE([capabilities[6] intValue] == 2);
            REQUIRE([capabilities[7] intValue] == 2);
            [unit release];
        }

        SECTION("implicit mono to stereo") {
            desc.componentSubType = 'TWid';
            ScopedFactoryRegistration registration(create_mono_to_stereo_processor);
            NSError* error = nil;
            PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                              options:0
                                                                                error:&error];
            REQUIRE(unit != nil);
            REQUIRE(error == nil);
            NSArray<NSNumber*>* capabilities = [unit channelCapabilities];
            REQUIRE(capabilities.count == 8);
            REQUIRE([capabilities[0] intValue] == 1);
            REQUIRE([capabilities[1] intValue] == 1);
            REQUIRE([capabilities[2] intValue] == 1);
            REQUIRE([capabilities[3] intValue] == 2);
            REQUIRE([capabilities[4] intValue] == 2);
            REQUIRE([capabilities[5] intValue] == 1);
            REQUIRE([capabilities[6] intValue] == 2);
            REQUIRE([capabilities[7] intValue] == 2);
            [unit release];
        }
    }
}

TEST_CASE("AU v3 channel capabilities expose only descriptor-declared layouts",
          "[au][auv3][bus-layout][negotiation]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstL';
        desc.componentManufacturer = 'Plup';
        ScopedFactoryRegistration registration(create_layout_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);
        NSArray<NSNumber*>* capabilities = [unit channelCapabilities];
        REQUIRE(capabilities != nil);
        REQUIRE(capabilities.count == 4);
        REQUIRE([capabilities[0] intValue] == 2);
        REQUIRE([capabilities[1] intValue] == 2);
        REQUIRE([capabilities[2] intValue] == 1);
        REQUIRE([capabilities[3] intValue] == 1);
        AVAudioFormat* mono = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000.0
                                                                             channels:1];
        AVAudioFormat* quad = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000.0
                                                                             channels:4];
        REQUIRE([unit shouldChangeToFormat:mono forBus:[unit inputBusses][0]] == YES);
        REQUIRE([unit shouldChangeToFormat:quad forBus:[unit inputBusses][0]] == NO);
        [mono release];
        [quad release];
        [unit release];
    }
}

TEST_CASE("AU v3 render events preserve parameter sample offsets and update StateStore",
          "[au][auv3][params][rate-model]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);

        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        processor->state().set_value(1, 0.0f);

        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        REQUIRE(allocate_error == nil);

        constexpr UInt32 kFrames = 8;
        float left[kFrames] = {};
        float right[kFrames] = {};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0].mNumberChannels = 1;
        output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[0].mData = left;
        output.list.mBuffers[1].mNumberChannels = 1;
        output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[1].mData = right;

        AURenderEvent first{};
        first.parameter.eventSampleTime = 101;
        first.parameter.eventType = AURenderEventParameter;
        first.parameter.rampDurationSampleFrames = 0;
        first.parameter.parameterAddress = 1;
        first.parameter.value = -6.0f;

        AURenderEvent second{};
        second.parameter.eventSampleTime = 105;
        second.parameter.eventType = AURenderEventParameterRamp;
        second.parameter.rampDurationSampleFrames = 2;
        second.parameter.parameterAddress = 1;
        second.parameter.value = -12.0f;
        first.head.next = &second;

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        timestamp.mFlags = kAudioTimeStampSampleTimeValid;
        timestamp.mSampleTime = 100;

        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);
        auto status = block(&flags,
                            &timestamp,
                            kFrames,
                            0,
                            &output.list,
                            &first,
                            nil);
        REQUIRE(status == noErr);
        REQUIRE(processor->audio_workgroup_prepares.load(std::memory_order_relaxed) == 1);

        // Context adoption precedes every render exit, not only the normal
        // process path. A host may retire the prior borrowed context as soon as
        // either of these early-return renders completes.
        REQUIRE(block(&flags, &timestamp, kFrames, 0, nullptr, nullptr, nil) ==
                noErr);
        REQUIRE(processor->audio_workgroup_prepares.load(
                    std::memory_order_relaxed) == 2);
        REQUIRE(block(&flags, &timestamp, unit.maximumFramesToRender + 1, 0,
                      &output.list, nullptr, nil) ==
                kAudioUnitErr_TooManyFramesToProcess);
        REQUIRE(processor->audio_workgroup_prepares.load(
                    std::memory_order_relaxed) == 3);

        REQUIRE(processor->process_buffers_count == 1);
        REQUIRE(processor->process_count == 1);
        REQUIRE(processor->last_context.process_mode ==
                pulp::format::ProcessMode::Realtime);
        REQUIRE(processor->last_context.render_speed_hint ==
                pulp::format::RenderSpeedHint::Realtime);
        REQUIRE_FALSE(processor->last_context.is_offline());
        REQUIRE_FALSE(processor->last_context.allows_offline_quality_work());
        REQUIRE_FALSE(processor->last_context.is_maintenance_render());
        REQUIRE(processor->last_process_buffers_layout_ok);
        REQUIRE(processor->last_process_buffers_storage_ok);
        REQUIRE(processor->last_process_buffers_input_count == 0);
        REQUIRE(processor->last_process_buffers_output_count == 1);
        REQUIRE(processor->last_process_buffers_main_input_channels == 0);
        REQUIRE(processor->last_process_buffers_main_output_channels == 2);
        REQUIRE(processor->last_process_buffers_sidechain_channels == 0);
        REQUIRE_THAT(processor->gain_seen_in_process, WithinAbs(-12.0f, 1e-6f));
        REQUIRE(processor->had_param_events);
        REQUIRE(processor->last_param_events.size() == 2);
        REQUIRE(processor->last_param_events[0].param_id == 1);
        REQUIRE(processor->last_param_events[0].sample_offset == 1);
        REQUIRE(processor->last_param_events[0].ramp_duration_sample_frames == 0);
        REQUIRE_THAT(processor->last_param_events[0].value, WithinAbs(-6.0f, 1e-6f));
        REQUIRE(processor->last_param_events[1].param_id == 1);
        REQUIRE(processor->last_param_events[1].sample_offset == 5);
        REQUIRE(processor->last_param_events[1].ramp_duration_sample_frames == 2);
        REQUIRE_THAT(processor->last_param_events[1].value, WithinAbs(-12.0f, 1e-6f));
        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(-12.0f, 1e-6f));

        REQUIRE([unit pulpLastParameterEventCount] == 2);
        REQUIRE([unit pulpLastParameterEventParamIDAtIndex:0] == 1);
        REQUIRE([unit pulpLastParameterEventSampleOffsetAtIndex:0] == 1);
        REQUIRE([unit pulpLastParameterEventRampDurationAtIndex:0] == 0);
        REQUIRE_THAT([unit pulpLastParameterEventValueAtIndex:0], WithinAbs(-6.0f, 1e-6f));
        REQUIRE([unit pulpLastParameterEventParamIDAtIndex:1] == 1);
        REQUIRE([unit pulpLastParameterEventSampleOffsetAtIndex:1] == 5);
        REQUIRE([unit pulpLastParameterEventRampDurationAtIndex:1] == 2);
        REQUIRE_THAT([unit pulpLastParameterEventValueAtIndex:1], WithinAbs(-12.0f, 1e-6f));

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 exposes and routes descriptor-declared sidechain input",
          "[au][auv3][audio][sidechain]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstS';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_sidechain_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);
        REQUIRE([unit inputBusses] != nil);
        REQUIRE([unit inputBusses].count == 2u);
        REQUIRE([unit outputBusses] != nil);
        REQUIRE([unit outputBusses].count == 1u);

        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);

        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        REQUIRE(allocate_error == nil);

        constexpr UInt32 kFrames = 8;
        float left[kFrames] = {};
        float right[kFrames] = {};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0].mNumberChannels = 1;
        output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[0].mData = left;
        output.list.mBuffers[1].mNumberChannels = 1;
        output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[1].mData = right;

        __block NSInteger main_pull_count = 0;
        __block NSInteger sidechain_pull_count = 0;
        AURenderPullInputBlock pull = ^AUAudioUnitStatus(
            AudioUnitRenderActionFlags*,
            const AudioTimeStamp*,
            AUAudioFrameCount frameCount,
            NSInteger inputBusNumber,
            AudioBufferList* inputData) {
            if (inputBusNumber == 0) {
                ++main_pull_count;
                for (UInt32 ch = 0; ch < inputData->mNumberBuffers; ++ch) {
                    auto* samples = static_cast<float*>(inputData->mBuffers[ch].mData);
                    for (AUAudioFrameCount frame = 0; frame < frameCount; ++frame) {
                        samples[frame] = ch == 0 ? 0.125f : -0.125f;
                    }
                }
                return noErr;
            }
            if (inputBusNumber == 1) {
                ++sidechain_pull_count;
                REQUIRE(inputData->mNumberBuffers == 1u);
                auto* samples = static_cast<float*>(inputData->mBuffers[0].mData);
                for (AUAudioFrameCount frame = 0; frame < frameCount; ++frame) {
                    samples[frame] = 0.75f;
                }
                return noErr;
            }
            return kAudioUnitErr_InvalidElement;
        };

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        timestamp.mFlags = kAudioTimeStampSampleTimeValid;
        timestamp.mSampleTime = 400;

        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);
        auto status = block(&flags,
                            &timestamp,
                            kFrames,
                            0,
                            &output.list,
                            nil,
                            pull);
        REQUIRE(status == noErr);

        REQUIRE(main_pull_count == 1);
        REQUIRE(sidechain_pull_count == 1);
        REQUIRE(processor->process_buffers_count == 1);
        REQUIRE(processor->process_count == 1);
        REQUIRE(processor->last_process_buffers_layout_ok);
        REQUIRE(processor->last_process_buffers_storage_ok);
        REQUIRE(processor->last_process_buffers_input_count == 2);
        REQUIRE(processor->last_process_buffers_output_count == 1);
        REQUIRE(processor->last_process_buffers_main_input_channels == 2);
        REQUIRE(processor->last_process_buffers_main_output_channels == 2);
        REQUIRE(processor->last_process_buffers_sidechain_channels == 1);
        REQUIRE_THAT(processor->last_process_buffers_sidechain_first_sample,
                     WithinAbs(0.75f, 1e-6f));

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 render events drop past realtime parameter capacity without growing",
          "[au][auv3][params][realtime][capacity]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);

        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        processor->state().set_value(1, 0.0f);

        constexpr std::size_t kCapacity =
            pulp::state::ParameterEventQueue::kCapacity;
        constexpr UInt32 kFrames = static_cast<UInt32>(kCapacity + 1);
        unit.maximumFramesToRender = kFrames;

        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        REQUIRE(allocate_error == nil);

        std::array<float, kFrames> left{};
        std::array<float, kFrames> right{};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0].mNumberChannels = 1;
        output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[0].mData = left.data();
        output.list.mBuffers[1].mNumberChannels = 1;
        output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[1].mData = right.data();

        std::array<AURenderEvent, kCapacity + 1> events{};
        for (std::size_t i = 0; i < events.size(); ++i) {
            auto& event = events[i];
            event.parameter.eventSampleTime = static_cast<AUEventSampleTime>(200 + i);
            event.parameter.eventType = AURenderEventParameter;
            event.parameter.rampDurationSampleFrames = 0;
            event.parameter.parameterAddress = 1;
            event.parameter.value = -30.0f;
            event.head.next = (i + 1 < events.size()) ? &events[i + 1] : nullptr;
        }
        events[0].parameter.value = -6.0f;
        events[kCapacity - 1].parameter.value = -18.0f;
        events[kCapacity].parameter.value = 24.0f;

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        timestamp.mFlags = kAudioTimeStampSampleTimeValid;
        timestamp.mSampleTime = 200;

        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);
        auto status = block(&flags,
                            &timestamp,
                            kFrames,
                            0,
                            &output.list,
                            &events[0],
                            nil);
        REQUIRE(status == noErr);

        REQUIRE(processor->process_count == 1);
        REQUIRE(processor->had_param_events);
        REQUIRE(processor->last_param_events.size() == kCapacity);
        REQUIRE(processor->last_param_events.front().sample_offset == 0);
        REQUIRE_THAT(processor->last_param_events.front().value, WithinAbs(-6.0f, 1e-6f));
        REQUIRE(processor->last_param_events.back().sample_offset ==
                static_cast<int32_t>(kCapacity - 1));
        REQUIRE_THAT(processor->last_param_events.back().value, WithinAbs(-18.0f, 1e-6f));
        REQUIRE_THAT(processor->gain_seen_in_process, WithinAbs(24.0f, 1e-6f));
        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(24.0f, 1e-6f));

        REQUIRE([unit pulpLastParameterEventCount] == kCapacity);
        REQUIRE([unit pulpLastParameterEventCapacity] == kCapacity);
        REQUIRE([unit pulpLastParameterEventsOverflowed] == YES);
        REQUIRE([unit pulpLastParameterEventDropCount] == 1);
        REQUIRE([unit pulpLastParameterEventSampleOffsetAtIndex:0] == 0);
        REQUIRE_THAT([unit pulpLastParameterEventValueAtIndex:0], WithinAbs(-6.0f, 1e-6f));
        REQUIRE([unit pulpLastParameterEventSampleOffsetAtIndex:kCapacity - 1] ==
                static_cast<int32_t>(kCapacity - 1));
        REQUIRE_THAT([unit pulpLastParameterEventValueAtIndex:kCapacity - 1],
                     WithinAbs(-18.0f, 1e-6f));

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 transport jumps request processor reset through ProcessContext",
          "[au][auv3][transport][reset]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TTrJ';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);

        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);

        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        REQUIRE(allocate_error == nil);

        constexpr UInt32 kFrames = 8;
        float left[kFrames] = {};
        float right[kFrames] = {};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0].mNumberChannels = 1;
        output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[0].mData = left;
        output.list.mBuffers[1].mNumberChannels = 1;
        output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[1].mData = right;

        __block double current_sample_position = 1000.0;
        unit.transportStateBlock = ^BOOL(
            AUHostTransportStateFlags* transport_flags,
            double* sample_position,
            double* cycle_start,
            double* cycle_end) {
            if (transport_flags) *transport_flags = AUHostTransportStateMoving;
            if (sample_position) *sample_position = current_sample_position;
            if (cycle_start) *cycle_start = 0.0;
            if (cycle_end) *cycle_end = 0.0;
            return YES;
        };

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);

        current_sample_position = 1000.0;
        auto status = block(&flags,
                            &timestamp,
                            kFrames,
                            0,
                            &output.list,
                            nullptr,
                            nil);
        REQUIRE(status == noErr);
        const auto first = processor->last_context;
        REQUIRE_FALSE(first.transport_jump);
        REQUIRE_FALSE(first.should_reset_dsp_state());
        REQUIRE(first.has_transport(pulp::format::TransportField::Playing));
        REQUIRE(first.has_transport(pulp::format::TransportField::Recording));
        REQUIRE(first.has_transport(pulp::format::TransportField::Looping));
        REQUIRE(first.has_transport(pulp::format::TransportField::SamplePosition));
        REQUIRE_FALSE(first.has_transport(pulp::format::TransportField::Tempo));

        current_sample_position = 1008.0;
        status = block(&flags,
                       &timestamp,
                       kFrames,
                       0,
                       &output.list,
                       nullptr,
                       nil);
        REQUIRE(status == noErr);
        const auto continuous = processor->last_context;
        REQUIRE_FALSE(continuous.transport_jump);
        REQUIRE_FALSE(continuous.should_reset_dsp_state());

        current_sample_position = 4096.0;
        status = block(&flags,
                       &timestamp,
                       kFrames,
                       0,
                       &output.list,
                       nullptr,
                       nil);
        REQUIRE(status == noErr);
        const auto jumped = processor->last_context;
        REQUIRE(jumped.transport_jump);
        REQUIRE(jumped.should_reset_dsp_state());

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 publishes render timing facts and marks activation and reset",
          "[au][auv3][transport][process-timing]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TTim';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                          options:0
                                                                            error:&error];
        REQUIRE(unit != nil);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);

        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);

        constexpr UInt32 kFrames = 8;
        float left[kFrames] = {};
        float right[kFrames] = {};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0].mNumberChannels = 1;
        output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[0].mData = left;
        output.list.mBuffers[1].mNumberChannels = 1;
        output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[1].mData = right;

        __block double transport_position = 511.9999; // rounds to 512
        __block BOOL moving = YES;
        unit.transportStateBlock =
            ^BOOL(AUHostTransportStateFlags* transport_flags, double* sample_position,
                  double* cycle_start, double* cycle_end) {
              if (transport_flags)
                  *transport_flags = moving ? AUHostTransportStateMoving : 0;
              if (sample_position)
                  *sample_position = transport_position;
              if (cycle_start)
                  *cycle_start = 0.0;
              if (cycle_end)
                  *cycle_end = 0.0;
              return YES;
            };

        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);
        auto render = [&](UInt32 flags_in, double sample_time) {
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp timestamp{};
            timestamp.mFlags = flags_in;
            timestamp.mSampleTime = sample_time;
            REQUIRE(block(&flags, &timestamp, kFrames, 0, &output.list, nullptr, nil) == noErr);
            return processor->last_context.timing;
        };

        const auto first = render(kAudioTimeStampSampleTimeValid, 4096.0);
        REQUIRE(first.discontinuity);
        REQUIRE(first.has_steady_sample);
        REQUIRE(first.steady_sample == 4096);
        REQUIRE(first.has_transport_sample);
        REQUIRE(first.transport_sample == 512);
        REQUIRE(first.transport_moving);
        REQUIRE(first.playback_rate == pulp::format::PlaybackRate::Unknown);
        REQUIRE(processor->last_context.position_samples == first.transport_sample);

        transport_position = 520.0;
        const auto second = render(kAudioTimeStampSampleTimeValid, 4104.0);
        REQUIRE_FALSE(second.discontinuity);
        REQUIRE(second.steady_sample == 4104);

        // An invalid sample time publishes no counter; a stopped transport is
        // still reported, as not moving.
        moving = NO;
        const auto unclocked = render(0, 4112.0);
        REQUIRE_FALSE(unclocked.has_steady_sample);
        REQUIRE(unclocked.has_transport_sample);
        REQUIRE_FALSE(unclocked.transport_moving);

        // A host reset marks exactly the next block.
        [unit reset];
        const auto after_reset = render(kAudioTimeStampSampleTimeValid, 4120.0);
        REQUIRE(after_reset.discontinuity);
        REQUIRE_FALSE(render(kAudioTimeStampSampleTimeValid, 4128.0).discontinuity);

        // A bypassed block skips the Processor. With a valid counter the next
        // block can measure the skip itself; without one it is marked.
        unit.shouldBypassEffect = YES;
        (void)render(kAudioTimeStampSampleTimeValid, 4136.0);
        unit.shouldBypassEffect = NO;
        REQUIRE_FALSE(render(kAudioTimeStampSampleTimeValid, 4144.0).discontinuity);
        unit.shouldBypassEffect = YES;
        (void)render(0, 0.0);
        unit.shouldBypassEffect = NO;
        REQUIRE(render(0, 0.0).discontinuity);
        REQUIRE_FALSE(render(0, 0.0).discontinuity);

        // A render refused before the Processor runs is a skipped block too:
        // an oversized block, and a request with no output buffer list.
        {
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp timestamp{};
            REQUIRE(block(&flags, &timestamp, unit.maximumFramesToRender + 1, 0, &output.list,
                          nullptr, nil) == kAudioUnitErr_TooManyFramesToProcess);
        }
        REQUIRE(render(0, 0.0).discontinuity);
        REQUIRE_FALSE(render(0, 0.0).discontinuity);
        {
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp timestamp{};
            REQUIRE(block(&flags, &timestamp, kFrames, 0, nullptr, nullptr, nil) == noErr);
        }
        REQUIRE(render(0, 0.0).discontinuity);
        REQUIRE_FALSE(render(0, 0.0).discontinuity);

        // Re-allocation is a new activation.
        [unit deallocateRenderResources];
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        block = [unit internalRenderBlock];
        REQUIRE(render(kAudioTimeStampSampleTimeValid, 0.0).discontinuity);

        [unit deallocateRenderResources];
        [unit release];
    }
}

// ── Offline rendering ────────────────────────────────────────────────────────
//
// A host bouncing faster than realtime (Logic's bounce, REAPER's render) tells
// the plug-in so: AU v2 through kAudioUnitProperty_OfflineRender, AU v3 through
// AUAudioUnit.renderingOffline. A processor that does work on a worker thread
// relies on ProcessContext::is_offline() to wait for it instead of adopting a
// late result, so every adapter must surface the host's flag on each block.

namespace {

OSStatus set_auv2_offline(ausdk::AUBase& unit, UInt32 value) {
    return unit.DispatchSetProperty(kAudioUnitProperty_OfflineRender,
                                    kAudioUnitScope_Global, 0, &value,
                                    sizeof(value));
}

UInt32 get_auv2_offline(ausdk::AUBase& unit) {
    UInt32 value = 0xFFFF;
    REQUIRE(unit.DispatchGetProperty(kAudioUnitProperty_OfflineRender,
                                     kAudioUnitScope_Global, 0, &value) == noErr);
    return value;
}

} // namespace

TEST_CASE("AU v2 effect reports host offline rendering through ProcessContext",
          "[au][auv2][offline]") {
    ScopedFactoryRegistration registration(create_effect_processor);

    constexpr UInt32 kFrames = 64;
    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                          kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;

    pulp::format::au::PulpAUEffect effect(nullptr);
    auto* processor = g_last_effect_processor;
    REQUIRE(processor != nullptr);
    effect.CreateElements();
    REQUIRE(effect.Input(0).SetStreamFormat(format) == noErr);
    REQUIRE(effect.Output(0).SetStreamFormat(format) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0,
                                       &max_frames, sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    UInt32 size = 0;
    bool writable = false;
    REQUIRE(effect.DispatchGetPropertyInfo(kAudioUnitProperty_OfflineRender,
                                           kAudioUnitScope_Global, 0, size,
                                           writable) == noErr);
    REQUIRE(size == sizeof(UInt32));
    REQUIRE(writable);
    REQUIRE(get_auv2_offline(effect) == 0);

    float in_l[kFrames] = {};
    float in_r[kFrames] = {};
    float out_l[kFrames] = {};
    float out_r[kFrames] = {};
    struct StereoBufferList {
        AudioBufferList list;
        AudioBuffer extra[1];
    };
    auto render = [&] {
        StereoBufferList input{};
        input.list.mNumberBuffers = 2;
        input.list.mBuffers[0] = {1, kFrames * sizeof(float), in_l};
        input.list.mBuffers[1] = {1, kFrames * sizeof(float), in_r};
        StereoBufferList output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0] = {1, kFrames * sizeof(float), out_l};
        output.list.mBuffers[1] = {1, kFrames * sizeof(float), out_r};
        AudioUnitRenderActionFlags flags = 0;
        REQUIRE(effect.ProcessBufferLists(flags, input.list, output.list,
                                          kFrames) == noErr);
        return processor->last_context;
    };

    const auto live = render();
    REQUIRE(live.process_mode == pulp::format::ProcessMode::Realtime);
    REQUIRE(live.render_speed_hint == pulp::format::RenderSpeedHint::Realtime);

    REQUIRE(set_auv2_offline(effect, 1) == noErr);
    REQUIRE(get_auv2_offline(effect) == 1);
    const auto bounce = render();
    REQUIRE(bounce.is_offline());
    REQUIRE(bounce.render_speed_hint ==
            pulp::format::RenderSpeedHint::FasterThanRealtime);
    REQUIRE(bounce.allows_offline_quality_work());

    REQUIRE(set_auv2_offline(effect, 0) == noErr);
    REQUIRE(get_auv2_offline(effect) == 0);
    REQUIRE(render().is_realtime());

    // Only global scope carries the property, and a short payload is rejected
    // rather than read past its end.
    UInt32 one = 1;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_OfflineRender,
                                       kAudioUnitScope_Input, 0, &one,
                                       sizeof(one)) == kAudioUnitErr_InvalidScope);
    const std::uint8_t short_payload = 1;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_OfflineRender,
                                       kAudioUnitScope_Global, 0, &short_payload,
                                       sizeof(short_payload)) ==
            kAudioUnitErr_InvalidPropertyValue);
    REQUIRE(get_auv2_offline(effect) == 0);

    effect.DoCleanup();
}

// The host's flag lasts one render session. A host that set it for a bounce
// and never wrote it back must not leave every later realtime block offline,
// so Initialize() keeps only a write made since the previous Initialize().
TEST_CASE("AU v2 effect scopes host offline rendering to one render session",
          "[au][auv2][offline]") {
    ScopedFactoryRegistration registration(create_effect_processor);

    constexpr UInt32 kFrames = 64;
    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                          kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;

    pulp::format::au::PulpAUEffect effect(nullptr);
    auto* processor = g_last_effect_processor;
    REQUIRE(processor != nullptr);
    effect.CreateElements();
    REQUIRE(effect.Input(0).SetStreamFormat(format) == noErr);
    REQUIRE(effect.Output(0).SetStreamFormat(format) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0,
                                       &max_frames, sizeof(max_frames)) == noErr);

    float in_l[kFrames] = {};
    float in_r[kFrames] = {};
    float out_l[kFrames] = {};
    float out_r[kFrames] = {};
    struct StereoBufferList {
        AudioBufferList list;
        AudioBuffer extra[1];
    };
    auto render = [&] {
        StereoBufferList input{};
        input.list.mNumberBuffers = 2;
        input.list.mBuffers[0] = {1, kFrames * sizeof(float), in_l};
        input.list.mBuffers[1] = {1, kFrames * sizeof(float), in_r};
        StereoBufferList output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0] = {1, kFrames * sizeof(float), out_l};
        output.list.mBuffers[1] = {1, kFrames * sizeof(float), out_r};
        AudioUnitRenderActionFlags flags = 0;
        REQUIRE(effect.ProcessBufferLists(flags, input.list, output.list,
                                          kFrames) == noErr);
        return processor->last_context;
    };
    auto reinitialize = [&] {
        effect.DoCleanup();
        REQUIRE(effect.DoInitialize() == noErr);
    };

    // A write before the first Initialize() starts that first session offline.
    REQUIRE(set_auv2_offline(effect, 1) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);
    REQUIRE(get_auv2_offline(effect) == 1);
    REQUIRE(render().is_offline());

    // Reset() is a transport start, not a new session: the flag stays.
    REQUIRE(effect.Reset(kAudioUnitScope_Global, 0) == noErr);
    REQUIRE(get_auv2_offline(effect) == 1);
    REQUIRE(render().is_offline());

    // The host never wrote it back. The next session is realtime.
    reinitialize();
    REQUIRE(get_auv2_offline(effect) == 0);
    REQUIRE(render().is_realtime());

    // Set for the bounce, then re-initialized for it: the write survives that
    // one Initialize() and not the one after.
    REQUIRE(set_auv2_offline(effect, 1) == noErr);
    reinitialize();
    REQUIRE(get_auv2_offline(effect) == 1);
    REQUIRE(render().is_offline());
    reinitialize();
    REQUIRE(get_auv2_offline(effect) == 0);
    REQUIRE(render().is_realtime());

    // The host's own clear is a write too, and it is kept.
    REQUIRE(set_auv2_offline(effect, 1) == noErr);
    REQUIRE(set_auv2_offline(effect, 0) == noErr);
    reinitialize();
    REQUIRE(get_auv2_offline(effect) == 0);
    REQUIRE(render().is_realtime());

    effect.DoCleanup();
}

TEST_CASE("AU v2 instrument reports host offline rendering through ProcessContext",
          "[au][auv2][instrument][offline]") {
    ScopedFactoryRegistration registration(create_instrument_processor);

    constexpr UInt32 kFrames = 64;
    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                          kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;

    pulp::format::au::PulpAUInstrument instrument(nullptr);
    auto* processor = g_last_instrument_processor;
    REQUIRE(processor != nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(format) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);

    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;

    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(processor->last_context.is_realtime());

    REQUIRE(set_auv2_offline(instrument, 1) == noErr);
    REQUIRE(get_auv2_offline(instrument) == 1);
    timestamp.mSampleTime += kFrames;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(processor->last_context.is_offline());
    REQUIRE(processor->last_context.render_speed_hint ==
            pulp::format::RenderSpeedHint::FasterThanRealtime);

    REQUIRE(set_auv2_offline(instrument, 0) == noErr);
    timestamp.mSampleTime += kFrames;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(processor->last_context.is_realtime());

    // The flag lasts one render session: a write survives the next
    // Initialize() and is dropped by the one after unless the host writes again.
    REQUIRE(set_auv2_offline(instrument, 1) == noErr);
    instrument.DoCleanup();
    REQUIRE(instrument.DoInitialize() == noErr);
    REQUIRE(get_auv2_offline(instrument) == 1);
    timestamp.mSampleTime += kFrames;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(processor->last_context.is_offline());
    instrument.DoCleanup();
    REQUIRE(instrument.DoInitialize() == noErr);
    REQUIRE(get_auv2_offline(instrument) == 0);
    timestamp.mSampleTime += kFrames;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(processor->last_context.is_realtime());

    instrument.DoCleanup();
}

TEST_CASE("AU v3 reports renderingOffline through ProcessContext",
          "[au][auv3][offline]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TOff';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);

        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        REQUIRE(allocate_error == nil);

        constexpr UInt32 kFrames = 8;
        float left[kFrames] = {};
        float right[kFrames] = {};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0] = {1, kFrames * sizeof(float), left};
        output.list.mBuffers[1] = {1, kFrames * sizeof(float), right};

        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);
        auto render = [&] {
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp timestamp{};
            REQUIRE(block(&flags, &timestamp, kFrames, 0, &output.list,
                          nullptr, nil) == noErr);
            return processor->last_context;
        };

        REQUIRE(render().is_realtime());

        unit.renderingOffline = YES;
        const auto bounce = render();
        REQUIRE(bounce.is_offline());
        REQUIRE(bounce.render_speed_hint ==
                pulp::format::RenderSpeedHint::FasterThanRealtime);

        unit.renderingOffline = NO;
        REQUIRE(render().is_realtime());

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 render block rejects frame counts above maximumFramesToRender",
          "[au][auv3][render][bounds]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);

        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);

        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        REQUIRE(allocate_error == nil);

        AudioBufferList output{};
        output.mNumberBuffers = 1;
        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);

        const AUAudioFrameCount too_many = unit.maximumFramesToRender + 1;
        auto status = block(&flags,
                            &timestamp,
                            too_many,
                            0,
                            &output,
                            nullptr,
                            nil);
        REQUIRE(status == kAudioUnitErr_TooManyFramesToProcess);
        REQUIRE(processor->process_count == 0);

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 render block substitutes scratch output buffers when host buffers are absent",
          "[au][auv3][render][scratch]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);

        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);

        // The render block's scratch output buffers are pre-allocated in
        // allocateRenderResources — the audio-thread render path never
        // allocates (see au_adapter.mm). Real AU hosts always allocate render
        // resources before rendering; this test exercises the null/undersized
        // host-buffer substitution on that supported path.
        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        REQUIRE(allocate_error == nil);

        constexpr UInt32 kFrames = 8;
        float undersized = 0.0f;
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0].mNumberChannels = 1;
        output.list.mBuffers[0].mDataByteSize = 0;
        output.list.mBuffers[0].mData = nullptr;
        output.list.mBuffers[1].mNumberChannels = 1;
        output.list.mBuffers[1].mDataByteSize = sizeof(float);
        output.list.mBuffers[1].mData = &undersized;

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);

        auto status = block(&flags,
                            &timestamp,
                            kFrames,
                            0,
                            &output.list,
                            nullptr,
                            nil);
        REQUIRE(status == noErr);
        REQUIRE(processor->process_count == 1);

        for (UInt32 i = 0; i < output.list.mNumberBuffers; ++i) {
            REQUIRE(output.list.mBuffers[i].mNumberChannels == 1);
            REQUIRE(output.list.mBuffers[i].mDataByteSize == kFrames * sizeof(float));
            REQUIRE(output.list.mBuffers[i].mData != nullptr);
        }
        REQUIRE(output.list.mBuffers[1].mData != &undersized);

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 fails closed for malformed render buffer topology",
          "[au][auv3][render][malformed-layout]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';
        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        REQUIRE(allocate_error == nil);

        constexpr UInt32 kFrames = 8;
        std::array<std::array<float, kFrames>, 3> samples{};
        struct ThreeBufferList {
            AudioBufferList list;
            AudioBuffer extra[2];
        } output{};
        output.list.mNumberBuffers = 2;
        for (UInt32 i = 0; i < 3; ++i) {
            samples[i].fill(9.0f);
            output.list.mBuffers[i] = {
                1, static_cast<UInt32>(sizeof(samples[i])), samples[i].data()};
        }

        AURenderPullInputBlock pull = nil;
        SECTION("fewer channel buffers") {
            output.list.mNumberBuffers = 1;
        }
        SECTION("more channel buffers") {
            output.list.mNumberBuffers = 3;
        }
        SECTION("wrong channel count") {
            output.list.mBuffers[1].mNumberChannels = 2;
        }
        SECTION("null active main-input storage") {
            pull = ^AUAudioUnitStatus(
                AudioUnitRenderActionFlags*, const AudioTimeStamp*,
                AUAudioFrameCount, NSInteger bus, AudioBufferList* input) {
                if (bus == 0 && input && input->mNumberBuffers > 1)
                    input->mBuffers[1].mData = nullptr;
                return noErr;
            };
        }

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);
        REQUIRE(block(&flags, &timestamp, kFrames, 0,
                      &output.list, nullptr, pull) == noErr);
        REQUIRE(processor->process_buffers_count == 0);
        REQUIRE((flags & kAudioUnitRenderAction_OutputIsSilence) != 0);
        for (UInt32 b = 0; b < output.list.mNumberBuffers; ++b) {
            REQUIRE(std::all_of(samples[b].begin(), samples[b].end(),
                                [](float value) { return value == 0.0f; }));
        }

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v2 fails closed for malformed ProcessBufferLists topology",
          "[au][auv2][render][malformed-layout]") {
    ScopedFactoryRegistration registration(create_effect_processor);
    pulp::format::au::PulpAUEffect effect(nullptr);
    effect.CreateElements();

    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                          kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;
    REQUIRE(effect.Input(0).SetStreamFormat(format) == noErr);
    REQUIRE(effect.Output(0).SetStreamFormat(format) == noErr);
    constexpr UInt32 kFrames = 8;
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0,
                                       &max_frames, sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);
    auto* processor = g_last_effect_processor;
    REQUIRE(processor != nullptr);

    std::array<float, kFrames> in_l{};
    std::array<float, kFrames> in_r{};
    struct StereoBufferList {
        AudioBufferList list;
        AudioBuffer extra[1];
    } input{};
    input.list.mNumberBuffers = 2;
    input.list.mBuffers[0] = {1, sizeof(in_l), in_l.data()};
    input.list.mBuffers[1] = {1, sizeof(in_r), in_r.data()};

    std::array<std::array<float, kFrames>, 3> samples{};
    struct ThreeBufferList {
        AudioBufferList list;
        AudioBuffer extra[2];
    } output{};
    output.list.mNumberBuffers = 2;
    for (UInt32 i = 0; i < 3; ++i) {
        samples[i].fill(9.0f);
        output.list.mBuffers[i] = {
            1, static_cast<UInt32>(sizeof(samples[i])), samples[i].data()};
    }

    SECTION("fewer channel buffers") {
        output.list.mNumberBuffers = 1;
    }
    SECTION("more channel buffers") {
        output.list.mNumberBuffers = 3;
    }
    SECTION("wrong channel count") {
        output.list.mBuffers[1].mNumberChannels = 2;
    }
    SECTION("null active-bus pointer") {
        output.list.mBuffers[0].mData = nullptr;
    }
    SECTION("null active main-input storage") {
        input.list.mBuffers[1].mData = nullptr;
    }
    SECTION("undersized main-input storage") {
        input.list.mBuffers[1].mDataByteSize = sizeof(float);
    }

    AudioUnitRenderActionFlags flags = 0;
    REQUIRE(effect.ProcessBufferLists(
                flags, input.list, output.list, kFrames) == noErr);
    REQUIRE(processor->process_buffers_count == 0);
    REQUIRE((flags & kAudioUnitRenderAction_OutputIsSilence) != 0);
    for (UInt32 b = 0; b < output.list.mNumberBuffers; ++b) {
        if (!output.list.mBuffers[b].mData) continue;
        REQUIRE(std::all_of(samples[b].begin(), samples[b].end(),
                            [](float value) { return value == 0.0f; }));
    }
    effect.DoCleanup();
}

TEST_CASE("AU v2 SaveState accepts pre-existing property lists",
          "[au][auv2][state]") {
    SECTION("effect") {
        ScopedFactoryRegistration registration(create_effect_processor);
        pulp::format::au::PulpAUEffect saver(nullptr);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        processor->plugin_state = "layout=48";

        CFPropertyListRef saved = CFRetain(CFSTR("stale"));

        REQUIRE(saver.SaveState(&saved) == noErr);
        REQUIRE(saved != nullptr);
        auto saved_dict = static_cast<CFDictionaryRef>(saved);
        auto payload =
            static_cast<CFDataRef>(CFDictionaryGetValue(saved_dict, CFSTR("pulp-state-v2")));
        REQUIRE(payload != nullptr);
        require_compact_blob(CFDataGetBytePtr(payload),
                             static_cast<std::size_t>(CFDataGetLength(payload)));
        CFRelease(saved);
    }

    SECTION("instrument") {
        ScopedFactoryRegistration registration(create_instrument_processor);
        pulp::format::au::PulpAUInstrument saver(nullptr);
        auto* processor = g_last_instrument_processor;
        REQUIRE(processor != nullptr);
        processor->plugin_state = "snapshot=B";

        CFPropertyListRef saved = CFRetain(CFSTR("stale"));

        REQUIRE(saver.SaveState(&saved) == noErr);
        REQUIRE(saved != nullptr);
        auto saved_dict = static_cast<CFDictionaryRef>(saved);
        auto payload =
            static_cast<CFDataRef>(CFDictionaryGetValue(saved_dict, CFSTR("pulp-state-v2")));
        REQUIRE(payload != nullptr);
        require_compact_blob(CFDataGetBytePtr(payload),
                             static_cast<std::size_t>(CFDataGetLength(payload)));
        CFRelease(saved);
    }
}

TEST_CASE("AU v2 state persistence rejects invalid payloads and uninitialized processors",
          "[au][auv2][state]") {
    SECTION("effect rejects invalid payload") {
        ScopedFactoryRegistration registration(create_effect_processor);
        pulp::format::au::PulpAUEffect effect(nullptr);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        processor->state().set_value(1, 2.0f);
        processor->plugin_state = "keep";

        const uint8_t bad_bytes[] = {'N', 'O', 'P', 'E'};
        CFDataRef payload = CFDataCreate(kCFAllocatorDefault, bad_bytes, 4);
        CFMutableDictionaryRef state = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(state, CFSTR("pulp-state"), payload);

        REQUIRE(effect.RestoreState(state) == kAudioUnitErr_InvalidPropertyValue);
        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(2.0, 0.01));
        REQUIRE(processor->plugin_state == "keep");

        CFRelease(state);
        CFRelease(payload);
    }

    SECTION("instrument rejects invalid payload") {
        ScopedFactoryRegistration registration(create_instrument_processor);
        pulp::format::au::PulpAUInstrument instrument(nullptr);
        auto* processor = g_last_instrument_processor;
        REQUIRE(processor != nullptr);
        processor->state().set_value(1, 330.0f);
        processor->plugin_state = "keep";

        const uint8_t bad_bytes[] = {'N', 'O', 'P', 'E'};
        CFDataRef payload = CFDataCreate(kCFAllocatorDefault, bad_bytes, 4);
        CFMutableDictionaryRef state = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(state, CFSTR("pulp-state"), payload);

        REQUIRE(instrument.RestoreState(state) == kAudioUnitErr_InvalidPropertyValue);
        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(330.0, 0.01));
        REQUIRE(processor->plugin_state == "keep");

        CFRelease(state);
        CFRelease(payload);
    }

    SECTION("effect reports uninitialized when no factory is registered") {
        CFPropertyListRef saved = nullptr;
        {
            ScopedFactoryRegistration registration(create_effect_processor);
            pulp::format::au::PulpAUEffect saver(nullptr);
            REQUIRE(saver.SaveState(&saved) == noErr);
            REQUIRE(saved != nullptr);
        }

        ScopedFactoryRegistration registration(nullptr);
        pulp::format::au::PulpAUEffect effect(nullptr);

        CFPropertyListRef empty = nullptr;
        REQUIRE(effect.SaveState(&empty) == kAudioUnitErr_Uninitialized);
        if (empty) CFRelease(empty);

        REQUIRE(effect.RestoreState(saved) == kAudioUnitErr_Uninitialized);
        CFRelease(saved);
    }

    SECTION("instrument reports uninitialized when no factory is registered") {
        CFPropertyListRef saved = nullptr;
        {
            ScopedFactoryRegistration registration(create_instrument_processor);
            pulp::format::au::PulpAUInstrument saver(nullptr);
            REQUIRE(saver.SaveState(&saved) == noErr);
            REQUIRE(saved != nullptr);
        }

        ScopedFactoryRegistration registration(nullptr);
        pulp::format::au::PulpAUInstrument instrument(nullptr);

        CFPropertyListRef empty = nullptr;
        REQUIRE(instrument.SaveState(&empty) == kAudioUnitErr_Uninitialized);
        if (empty) CFRelease(empty);

        REQUIRE(instrument.RestoreState(saved) == kAudioUnitErr_Uninitialized);
        CFRelease(saved);
    }
}

TEST_CASE("AU v3 setFullState ignores invalid plugin payload",
          "[au][auv3][state]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);

        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        processor->state().set_value(1, 5.0f);
        processor->plugin_state = "keep";

        NSData* payload = [NSData dataWithBytes:"NOPE" length:4];
        NSDictionary<NSString*, id>* saved = @{@"pulpState": payload};
        [unit setFullState:saved];

        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(5.0, 0.01));
        REQUIRE(processor->plugin_state == "keep");

        [unit release];
    }
}

TEST_CASE("AU v3 setFullState requires the expected value types", "[au][auv3][state]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                          options:0
                                                                            error:&error];
        REQUIRE(unit != nil);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        processor->state().set_value(1, 5.0f);
        processor->plugin_state = "keep";

        NSArray* wrong_values = @[ @"text", @7, @[ @1 ], @{@"a" : @1}, [NSNull null] ];
        for (id wrong in wrong_values) {
            CAPTURE([[wrong description] UTF8String]);
            REQUIRE_NOTHROW([unit setFullState:@{@"pulpState" : wrong}]);
            CHECK_THAT(processor->state().get_value(1), WithinAbs(5.0, 0.01));
            CHECK(processor->plugin_state == "keep");
        }

        // The state itself must be a dictionary.
        id not_a_dictionary = @[ @"pulpState" ];
        REQUIRE_NOTHROW([unit setFullState:not_a_dictionary]);
        CHECK_THAT(processor->state().get_value(1), WithinAbs(5.0, 0.01));
        CHECK(processor->plugin_state == "keep");

        [unit release];
    }
}

// ── Item 3.1 — AU v3 dual-tracked bypass ───────────────────────────────────
//
// Pins three contract points:
//   * AUv3 init auto-detects a "Bypass" parameter and routes
//     `shouldBypassEffect` / `setShouldBypassEffect:` to it.
//   * `setShouldBypassEffect:` writes the plugin's StateStore param.
//   * The render block short-circuits to pass-through audio when
//     bypassed (in→out for effects), and never calls Processor::process.
namespace {

class TestAUBypassProcessor : public pulp::format::Processor {
public:
    TestAUBypassProcessor() { g_last = this; }

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "AUBypassEffectTest",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.au-bypass",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Audio In", 2}},
            .output_buses = {{"Audio Out", 2}},
        };
    }

    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter({
            .id = 7,
            .name = "Gain",
            .unit = "dB",
            .range = {-60.0f, 24.0f, 0.0f, 0.1f},
        });
        store.add_parameter({
            .id = 9,
            .name = "Bypass",
            .range = {0.0f, 1.0f, 0.0f, 1.0f},
        });
    }

    void prepare(const pulp::format::PrepareContext&) override {}

    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        ++process_count;
        // Fill output with a sentinel value so a buggy bypass path
        // (one that called process() anyway) would be observable.
        for (std::size_t ch = 0; ch < out.num_channels(); ++ch) {
            float* dst = out.channel_ptr(ch);
            for (std::size_t i = 0; i < out.num_samples(); ++i) {
                dst[i] = -99.0f;
            }
        }
        (void)in;
    }

    std::vector<uint8_t> serialize_plugin_state() const override {
        return {plugin_state.begin(), plugin_state.end()};
    }

    bool deserialize_plugin_state(std::span<const uint8_t> data) override {
        plugin_state.assign(data.begin(), data.end());
        if (g_au_flag_dirty_on_restore)
            flag_state_dirty();
        if (g_au_edit_during_restore)
            std::thread([this] { flag_state_dirty(); }).join();
        return true;
    }

    int process_count = 0;
    std::string plugin_state;
    static TestAUBypassProcessor* g_last;
};

TestAUBypassProcessor* TestAUBypassProcessor::g_last = nullptr;

std::unique_ptr<pulp::format::Processor> create_bypass_processor() {
    return std::make_unique<TestAUBypassProcessor>();
}

} // namespace

TEST_CASE("AU v3 auto-detects plugin-declared Bypass parameter",
          "[au][auv3][bypass][item-3.1]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TBpE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_bypass_processor);

        NSError* err = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&err];
        REQUIRE(unit != nil);
        REQUIRE(err == nil);

        // The Bypass parameter was registered with id 9 — assert the
        // adapter routed shouldBypassEffect to it instead of falling
        // back to the bridge-local atomic.
        REQUIRE([unit pulpBypassParameterId] == 9u);
        REQUIRE([unit shouldBypassEffect] == NO);

        // Host writes through the AU surface — the StateStore parameter
        // must update so plugin-side UI bindings stay coherent.
        [unit setShouldBypassEffect:YES];
        auto* processor = TestAUBypassProcessor::g_last;
        REQUIRE(processor != nullptr);
        REQUIRE_THAT(processor->state().get_value(9), WithinAbs(1.0f, 1e-6f));
        REQUIRE([unit shouldBypassEffect] == YES);

        // Plugin-side write reflects back to the AU surface.
        processor->state().set_value(9, 0.0f);
        REQUIRE([unit shouldBypassEffect] == NO);

        [unit release];
    }
}

TEST_CASE("AU v3 render block short-circuits to pass-through when bypassed",
          "[au][auv3][bypass][item-3.1]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TBpE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_bypass_processor);

        NSError* err = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&err];
        REQUIRE(unit != nil);
        REQUIRE(err == nil);

        auto* processor = TestAUBypassProcessor::g_last;
        REQUIRE(processor != nullptr);

        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);
        REQUIRE(allocate_error == nil);

        constexpr UInt32 kFrames = 4;
        float left[kFrames] = {1.0f, 2.0f, 3.0f, 4.0f};
        float right[kFrames] = {5.0f, 6.0f, 7.0f, 8.0f};
        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        } output{};
        output.list.mNumberBuffers = 2;
        output.list.mBuffers[0].mNumberChannels = 1;
        output.list.mBuffers[0].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[0].mData = left;
        output.list.mBuffers[1].mNumberChannels = 1;
        output.list.mBuffers[1].mDataByteSize = kFrames * sizeof(float);
        output.list.mBuffers[1].mData = right;

        // Pull block returns simple input so the bypass copy has
        // something concrete to assert against.
        AURenderPullInputBlock pull = ^AUAudioUnitStatus(
            AudioUnitRenderActionFlags* /*pullFlags*/,
            const AudioTimeStamp* /*ts*/,
            AUAudioFrameCount /*nframes*/,
            NSInteger /*busNumber*/,
            AudioBufferList* inputData) {
            // Fill each pulled channel with a per-channel sentinel.
            for (UInt32 b = 0; b < inputData->mNumberBuffers; ++b) {
                float* ptr = static_cast<float*>(inputData->mBuffers[b].mData);
                const UInt32 n = inputData->mBuffers[b].mDataByteSize / sizeof(float);
                for (UInt32 i = 0; i < n; ++i) {
                    ptr[i] = static_cast<float>(10 + b);
                }
            }
            return noErr;
        };

        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp timestamp{};
        timestamp.mFlags = kAudioTimeStampSampleTimeValid;
        timestamp.mSampleTime = 0;

        AUInternalRenderBlock block = [unit internalRenderBlock];
        REQUIRE(block != nil);

        // Bypass on.
        [unit setShouldBypassEffect:YES];
        const int before = processor->process_count;
        auto status = block(&flags, &timestamp, kFrames, 0,
                            &output.list, nullptr, pull);
        REQUIRE(status == noErr);
        // Processor::process must NOT have been called when bypassed.
        REQUIRE(processor->process_count == before);
        // Output channels must hold the pulled input verbatim (10.0 on
        // channel 0, 11.0 on channel 1) — confirms in→out pass-through,
        // not the -99.0 sentinel the processor would have written.
        for (UInt32 i = 0; i < kFrames; ++i) {
            REQUIRE_THAT(left[i],  WithinAbs(10.0f, 1e-6f));
            REQUIRE_THAT(right[i], WithinAbs(11.0f, 1e-6f));
        }

        // Bypass off — the processor must run and stamp its sentinel.
        [unit setShouldBypassEffect:NO];
        status = block(&flags, &timestamp, kFrames, 0,
                       &output.list, nullptr, pull);
        REQUIRE(status == noErr);
        REQUIRE(processor->process_count == before + 1);
        REQUIRE_THAT(left[0],  WithinAbs(-99.0f, 1e-6f));
        REQUIRE_THAT(right[0], WithinAbs(-99.0f, 1e-6f));

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 lifecycle churn preserves state and tolerates bypass toggles",
          "[au][auv3][lifecycle][churn][state][bypass]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TBpE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_bypass_processor);
        for (int cycle = 0; cycle < 200; ++cycle) {
            const float saved_gain = -24.0f + static_cast<float>(cycle % 48);
            const std::string saved_payload = "cycle=" + std::to_string(cycle);

            NSError* saver_error = nil;
            PulpAudioUnit* saver =
                [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                           options:0
                                                             error:&saver_error];
            REQUIRE(saver != nil);
            REQUIRE(saver_error == nil);
            auto* saver_processor = TestAUBypassProcessor::g_last;
            REQUIRE(saver_processor != nullptr);
            saver_processor->state().set_value(7, saved_gain);
            saver_processor->plugin_state = saved_payload;
            [saver setShouldBypassEffect:(cycle % 2 == 0 ? YES : NO)];

            NSDictionary<NSString*, id>* saved = [[saver fullState] retain];
            REQUIRE(saved != nil);
            NSData* saved_payload_data = saved[@"pulpState"];
            REQUIRE(saved_payload_data != nil);
            [saver release];

            NSError* loader_error = nil;
            PulpAudioUnit* loader =
                [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                           options:0
                                                             error:&loader_error];
            REQUIRE(loader != nil);
            REQUIRE(loader_error == nil);
            auto* loader_processor = TestAUBypassProcessor::g_last;
            REQUIRE(loader_processor != nullptr);
            [loader setFullState:saved];
            REQUIRE_THAT(loader_processor->state().get_value(7),
                         WithinAbs(saved_gain, 0.01));
            REQUIRE(loader_processor->plugin_state == saved_payload);
            REQUIRE([loader shouldBypassEffect] == (cycle % 2 == 0 ? YES : NO));

            NSDictionary<NSString*, id>* resaved = [loader fullState];
            REQUIRE(resaved != nil);
            NSData* resaved_payload_data = resaved[@"pulpState"];
            REQUIRE(resaved_payload_data != nil);
            REQUIRE([resaved_payload_data isEqualToData:saved_payload_data]);

            NSError* allocate_error = nil;
            REQUIRE([loader allocateRenderResourcesAndReturnError:&allocate_error]);
            REQUIRE(allocate_error == nil);
            constexpr UInt32 kFrames = 4;
            float left[kFrames]{};
            float right[kFrames]{};
            struct StereoBufferList {
                AudioBufferList list;
                AudioBuffer extra[1];
            } output{};
            output.list.mNumberBuffers = 2;
            output.list.mBuffers[0] = {1, kFrames * sizeof(float), left};
            output.list.mBuffers[1] = {1, kFrames * sizeof(float), right};
            AURenderPullInputBlock pull = ^AUAudioUnitStatus(
                AudioUnitRenderActionFlags*, const AudioTimeStamp*,
                AUAudioFrameCount, NSInteger, AudioBufferList* input) {
                for (UInt32 b = 0; b < input->mNumberBuffers; ++b) {
                    auto* samples = static_cast<float*>(input->mBuffers[b].mData);
                    const UInt32 count = input->mBuffers[b].mDataByteSize / sizeof(float);
                    for (UInt32 i = 0; i < count; ++i) samples[i] = 0.25f;
                }
                return noErr;
            };
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp timestamp{};
            timestamp.mFlags = kAudioTimeStampSampleTimeValid;
            timestamp.mSampleTime = cycle * kFrames;
            AUInternalRenderBlock render = [loader internalRenderBlock];
            REQUIRE(render != nil);
            REQUIRE(render(&flags, &timestamp, kFrames, 0,
                           &output.list, nullptr, pull) == noErr);

            // Toggle mid-lifecycle and render the opposite path too. The next
            // fresh instance must still begin from its own defaults until the
            // saved state is explicitly restored.
            [loader setShouldBypassEffect:(cycle % 2 == 0 ? NO : YES)];
            REQUIRE([loader shouldBypassEffect] == (cycle % 2 == 0 ? NO : YES));
            REQUIRE(render(&flags, &timestamp, kFrames, 0,
                           &output.list, nullptr, pull) == noErr);
            [loader deallocateRenderResources];
            [loader release];
            [saved release];
        }
    }
}

TEST_CASE("AU v3 without a Bypass parameter still honours setShouldBypassEffect",
          "[au][auv3][bypass][item-3.1]") {
    // The atomic-fallback path this test pins only exists when no Bypass
    // param is present — since host-quirks P3b one is synthesized by
    // default, so disable synthesis here.
    pulp::format::set_host_quirk_policy(pulp::format::kQuirkFilterOff);
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        // Use the existing effect processor — it has no Bypass param.
        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* err = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&err];
        REQUIRE(unit != nil);
        REQUIRE(err == nil);

        // No Bypass parameter — the bridge falls back to its atomic.
        REQUIRE([unit pulpBypassParameterId] == 0u);
        REQUIRE([unit shouldBypassEffect] == NO);

        [unit setShouldBypassEffect:YES];
        REQUIRE([unit shouldBypassEffect] == YES);
        [unit setShouldBypassEffect:NO];
        REQUIRE([unit shouldBypassEffect] == NO);

        [unit release];
    }
    pulp::format::set_host_quirk_policy(std::nullopt);
}

TEST_CASE("AU v3 synthesizes a Bypass param when the plugin declares none (P3b)",
          "[au][auv3][host-quirks][p3][bypass]") {
    pulp::format::set_host_quirk_policy(pulp::format::QuirkFilter{});  // quirk on
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);  // no Bypass param

        NSError* err = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&err];
        REQUIRE(unit != nil);
        REQUIRE(err == nil);

        // The adapter synthesized a Bypass param (reserved ID) and the
        // detection pass adopted it onto the AU bypass surface; it now
        // appears in the parameter tree and drives shouldBypassEffect.
        REQUIRE([unit pulpBypassParameterId] ==
                static_cast<uint32_t>(pulp::format::kSynthesizedBypassParamId));
        AUParameterTree* tree = unit.parameterTree;
        REQUIRE(tree != nil);
        REQUIRE(tree.allParameters.count == 2u);  // processor's Gain + synthesized Bypass

        [unit release];
    }
    pulp::format::set_host_quirk_policy(std::nullopt);
}

// ─────────────────────────────────────────────────────────────────────────
// Per-method audit invariants (macOS plan item 3.1)
//
// Pins the no-op-by-design surface of `PulpAudioUnit` so regressions to
// the table in the `au_adapter.mm` header don't slip through silently.
// Update both this test AND the header-comment table when you change the
// audit row for an override.
// ─────────────────────────────────────────────────────────────────────────

TEST_CASE("AU v3 render context observer forwards workgroup changes and removal",
          "[au][auv3][workgroup][rt-safety]") {
    pulp::format::set_host_quirk_policy(pulp::format::kQuirkFilterOff);
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);
        NSError* err = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&err];
        REQUIRE(unit != nil);
        REQUIRE(err == nil);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);

        AURenderContextObserver observer = unit.renderContextObserver;
        REQUIRE(observer != nil);

        AudioUnitRenderContext context{};
        // Deliberately not a real os_object. If the RT observer ever regresses
        // to os_retain/os_release, this test crashes instead of silently
        // blessing an undocumented reference-count operation on the audio path.
        context.workgroup = reinterpret_cast<os_workgroup_t>(std::uintptr_t{0x7070});
        observer(&context);
        REQUIRE(processor->audio_workgroup.load(std::memory_order_acquire) ==
                reinterpret_cast<void*>(context.workgroup));
        REQUIRE(processor->audio_workgroup_updates.load(std::memory_order_relaxed) == 1);
        REQUIRE(processor->audio_workgroup_prepares.load(
                    std::memory_order_relaxed) == 1);

        [unit deallocateRenderResources];
        REQUIRE(processor->audio_workgroup.load(std::memory_order_acquire) == nullptr);
        REQUIRE(processor->audio_workgroup_updates.load(std::memory_order_relaxed) == 2);
        REQUIRE(processor->audio_workgroup_waits.load(
                    std::memory_order_relaxed) == 1);
        [unit release];
    }
    pulp::format::set_host_quirk_policy(std::nullopt);
}

// AU v2 hosts read kAudioUnitProperty_RenderContextObserver (the v2 form of
// AUv3's renderContextObserver) and the OS calls the returned block before a
// render whose workgroup changed. The workgroup below is deliberately not a
// real os_object: an observer that regressed to os_retain/os_release would
// crash here instead of passing.
namespace {
template <typename Unit> AURenderContextObserver get_v2_render_context_observer(Unit& unit) {
    UInt32 size = 0;
    bool writable = true;
    REQUIRE(unit.DispatchGetPropertyInfo(kAudioUnitProperty_RenderContextObserver,
                                         kAudioUnitScope_Global, 0, size, writable) == noErr);
    REQUIRE(size == sizeof(AURenderContextObserver));
    REQUIRE_FALSE(writable);
    AURenderContextObserver observer = nil;
    REQUIRE(unit.DispatchGetProperty(kAudioUnitProperty_RenderContextObserver,
                                     kAudioUnitScope_Global, 0, &observer) == noErr);
    REQUIRE(observer != nil);
    // Global scope, element 0 only.
    REQUIRE(unit.DispatchGetPropertyInfo(kAudioUnitProperty_RenderContextObserver,
                                         kAudioUnitScope_Output, 0, size,
                                         writable) == kAudioUnitErr_InvalidScope);
    return observer;
}

AudioStreamBasicDescription v2_float_stereo_format() {
    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags =
        kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;
    return format;
}
} // namespace

TEST_CASE("AU v2 effect render context observer forwards workgroup changes and removal",
          "[au][auv2][workgroup][rt-safety]") {
    ScopedFactoryRegistration registration(create_effect_processor);
    constexpr UInt32 kFrames = 64;
    const auto format = v2_float_stereo_format();
    pulp::format::au::PulpAUEffect effect(nullptr);
    auto* processor = g_last_effect_processor;
    REQUIRE(processor != nullptr);
    effect.CreateElements();
    REQUIRE(effect.Input(0).SetStreamFormat(format) == noErr);
    REQUIRE(effect.Output(0).SetStreamFormat(format) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                       kAudioUnitScope_Global, 0, &max_frames,
                                       sizeof(max_frames)) == noErr);
    REQUIRE(effect.DoInitialize() == noErr);

    AURenderContextObserver observer = get_v2_render_context_observer(effect);
    AudioUnitRenderContext context{};
    context.workgroup = reinterpret_cast<os_workgroup_t>(std::uintptr_t{0x7070});
    observer(&context);
    REQUIRE(processor->audio_workgroup.load(std::memory_order_acquire) ==
            reinterpret_cast<void*>(context.workgroup));
    REQUIRE(processor->audio_workgroup_updates.load(std::memory_order_relaxed) == 1);
    REQUIRE(processor->audio_workgroup_prepares.load(std::memory_order_relaxed) == 1);

    // A null context is an explicit removal.
    observer(nullptr);
    REQUIRE(processor->audio_workgroup.load(std::memory_order_acquire) == nullptr);
    REQUIRE(processor->audio_workgroup_updates.load(std::memory_order_relaxed) == 2);

    observer(&context);
    effect.DoCleanup();
    REQUIRE(processor->audio_workgroup.load(std::memory_order_acquire) == nullptr);
    REQUIRE(processor->audio_workgroup_updates.load(std::memory_order_relaxed) == 4);
    REQUIRE(processor->audio_workgroup_waits.load(std::memory_order_relaxed) == 1);
}

TEST_CASE("AU v2 instrument render context observer reaches AudioWorkgroupClient",
          "[au][auv2][instrument][workgroup][rt-safety]") {
    ScopedFactoryRegistration registration(create_workgroup_instrument_processor);
    constexpr UInt32 kFrames = 64;
    pulp::format::au::PulpAUInstrument instrument(nullptr);
    auto* processor =
        dynamic_cast<TestAUWorkgroupInstrumentProcessor*>(g_last_instrument_processor);
    REQUIRE(processor != nullptr);
    instrument.CreateElements();
    REQUIRE(instrument.GetOutput(0)->SetStreamFormat(v2_float_stereo_format()) == noErr);
    UInt32 max_frames = kFrames;
    REQUIRE(instrument.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
    REQUIRE(instrument.DoInitialize() == noErr);

    AURenderContextObserver observer = get_v2_render_context_observer(instrument);
    AudioUnitRenderContext context{};
    context.workgroup = reinterpret_cast<os_workgroup_t>(std::uintptr_t{0x7171});
    observer(&context);
    REQUIRE(processor->audio_workgroup.load(std::memory_order_acquire) ==
            reinterpret_cast<void*>(context.workgroup));
    REQUIRE(processor->audio_workgroup_updates.load(std::memory_order_relaxed) == 1);
    REQUIRE(processor->audio_workgroup_prepares.load(std::memory_order_relaxed) == 1);

    // Every render re-verifies the publication through the idempotent guard.
    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    REQUIRE(instrument.Render(flags, timestamp, kFrames) == noErr);
    REQUIRE(processor->audio_workgroup_prepares.load(std::memory_order_relaxed) == 2);
    REQUIRE(processor->audio_workgroup_updates.load(std::memory_order_relaxed) == 1);

    instrument.DoCleanup();
    REQUIRE(processor->audio_workgroup.load(std::memory_order_acquire) == nullptr);
    REQUIRE(processor->audio_workgroup_waits.load(std::memory_order_relaxed) == 1);
}

TEST_CASE("AU v2 instrument without auxiliary realtime threads leaves the observer unadvertised",
          "[au][auv2][instrument][workgroup]") {
    ScopedFactoryRegistration registration(create_instrument_processor);
    pulp::format::au::PulpAUInstrument instrument(nullptr);
    REQUIRE(g_last_instrument_processor != nullptr);
    UInt32 size = 0;
    bool writable = false;
    REQUIRE(instrument.DispatchGetPropertyInfo(kAudioUnitProperty_RenderContextObserver,
                                               kAudioUnitScope_Global, 0, size,
                                               writable) == kAudioUnitErr_InvalidProperty);
    AURenderContextObserver observer = nil;
    REQUIRE(instrument.DispatchGetProperty(kAudioUnitProperty_RenderContextObserver,
                                           kAudioUnitScope_Global, 0,
                                           &observer) == kAudioUnitErr_InvalidProperty);
    REQUIRE(observer == nil);
}

TEST_CASE("AU v3 per-method audit invariants",
          "[au][auv3][audit][item-3.1]") {
    // Pin the test processor's own 1-parameter tree — disable bypass
    // synthesis (host-quirks P3b) so the count reflects only the plugin's
    // declared params, not the synthesized Bypass.
    pulp::format::set_host_quirk_policy(pulp::format::kQuirkFilterOff);
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* err = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&err];
        REQUIRE(unit != nil);
        REQUIRE(err == nil);

        // No-op invariants — these must NOT change without an audit-table
        // update. Pinning them prevents a future edit from silently
        // flipping the bus model or preset support, which would change
        // what hosts assume about Pulp plugins at scan time.
        // Hosts read this at scan time to offer their own preset store.
        if (@available(macOS 27.0, *))
            REQUIRE([unit supportsUserPresets] == NO);
        else
            REQUIRE([unit supportsUserPresets] == YES);
        // The render block always pulls input into adapter-owned storage and
        // writes output into host-owned or adapter-owned output storage.
        REQUIRE([unit canProcessInPlace] == NO);
        REQUIRE(unit.renderContextObserver != nil);

        // Bus topology — effect processor declares 1 input bus + 1 output
        // bus, no sidechain. The adapter must mirror that 1:1 so the host
        // doesn't see a phantom sidechain it can't connect.
        REQUIRE([unit outputBusses] != nil);
        REQUIRE([unit outputBusses].count == 1u);
        REQUIRE([unit inputBusses] != nil);
        REQUIRE([unit inputBusses].count == 1u);

        // No latency / tail by default for the test processor. The
        // adapter must NOT report a host-meaningful latency for a
        // zero-latency plugin — Logic stacks reported latencies as
        // PDC budget and will under-report a track that lies.
        REQUIRE(unit.latency == 0.0);
        REQUIRE(unit.tailTime == 0.0);

        // ParameterTree must be cached and non-empty — the test processor
        // exposes one parameter. Recreating the tree on every observer
        // call would allocate on every host parameter scan.
        AUParameterTree* tree1 = unit.parameterTree;
        REQUIRE(tree1 != nil);
        REQUIRE(tree1.allParameters.count == 1u);

        // pulpProcessor + pulpStore — same Processor + Store the audio
        // path will see. Tests rely on this to avoid the dual-Processor
        // drift bug the AU v2 path used to hit.
        REQUIRE([unit pulpProcessor] != nullptr);
        REQUIRE([unit pulpStore] != nullptr);

        [unit release];
    }
    pulp::format::set_host_quirk_policy(std::nullopt);
}

// Regression guard for the AUv3-in-Logic sizing fix.
//
// Pulp deliberately does NOT implement `supportedViewConfigurations:` /
// `selectViewConfiguration:`. Logic Pro sizes AU v3 editors through the
// view-configuration path and offers only oversized ~4:3 configs (measured
// 1024x768 / 1366x1024). The moment an AU returns ANY supported config, Logic
// locks the editor window to that config's aspect ratio at every size, so a
// wide fixed-design editor (e.g. 900x520 ≈ 16:9.4) letterboxes with top/bottom
// bars that can't be resized away. Apple's empty-set semantics ("use the
// largest available view configuration") make returning empty strictly worse.
//
// By NOT overriding these selectors, `respondsToSelector:` returns NO, Logic
// skips config negotiation entirely, and the editor free-resizes to the
// design's own aspect — matching the tight, proportional fit Pulp gets in
// REAPER / CLAP / VST3 / standalone (verified in Logic 2026-05-29). If anyone
// reintroduces these overrides, this test fails to flag the regression.
TEST_CASE("AU v3 does not opt into host view configurations (Logic 4:3-lock fix)",
          "[au][auv3][view-config][resize]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_wide_editor_processor);

        NSError* err = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&err];
        REQUIRE(unit != nil);
        REQUIRE(err == nil);

        // Base AUAudioUnit *does* implement these selectors, so respondsToSelector
        // is always YES. The regression guard that matters is that PulpAudioUnit
        // does NOT OVERRIDE them — i.e. its method implementation is the inherited
        // base one. If someone re-adds an override (reintroducing the Logic
        // 4:3-lock), the IMP diverges and this fails.
        IMP pulpSupported = class_getMethodImplementation(
            [PulpAudioUnit class], @selector(supportedViewConfigurations:));
        IMP baseSupported = class_getMethodImplementation(
            [AUAudioUnit class], @selector(supportedViewConfigurations:));
        REQUIRE(pulpSupported == baseSupported);

        IMP pulpSelect = class_getMethodImplementation(
            [PulpAudioUnit class], @selector(selectViewConfiguration:));
        IMP baseSelect = class_getMethodImplementation(
            [AUAudioUnit class], @selector(selectViewConfiguration:));
        REQUIRE(pulpSelect == baseSelect);

        [unit release];
    }
}

// ─────────────────────────────────────────────────────────────────────────
// AUHostingService host detection (DAW-quirks row 22, macOS plan item 3.1)
//
// Pins the wrapper-identifier → HostType classifier. The real-host path
// is exercised by running Pulp inside Logic / GarageBand / AUM and is
// validated separately (deferred to the in-DAW bench rows for those
// hosts). These cases pin the deterministic classifier output that the
// adapter consumes when `current_auv3_wrapper_identifier()` resolves.
// ─────────────────────────────────────────────────────────────────────────

TEST_CASE("AUHostingService wrapper-id classifier — known wrappers",
          "[au][auv3][host-detection][item-3.1]") {
    using pulp::format::host_type_from_auv3_wrapper;
    using pulp::format::HostType;

    SECTION("Logic Pro bundle id") {
        REQUIRE(host_type_from_auv3_wrapper("com.apple.logic10") == HostType::LogicPro);
        REQUIRE(host_type_from_auv3_wrapper("com.apple.logic.pro") == HostType::LogicPro);
        // Case-insensitive.
        REQUIRE(host_type_from_auv3_wrapper("COM.APPLE.LOGIC10") == HostType::LogicPro);
    }

    SECTION("MainStage folds into Logic family") {
        REQUIRE(host_type_from_auv3_wrapper("com.apple.mainstage") == HostType::LogicPro);
    }

    SECTION("Logic 10.5+ AUHostingServiceXPC wrapper name") {
        REQUIRE(host_type_from_auv3_wrapper("AUHostingServiceXPC_arrow") == HostType::LogicPro);
    }

    SECTION("GarageBand bundle id") {
        REQUIRE(host_type_from_auv3_wrapper("com.apple.garageband10") == HostType::GarageBand);
    }

    SECTION("Reuses executable-path classifier for non-Apple hosts") {
        // Reaper, Cubase, etc. when the wrapper advertises a bundle id
        // we already classify via the executable-name heuristic.
        REQUIRE(host_type_from_auv3_wrapper("com.cockos.reaper") == HostType::Reaper);
        REQUIRE(host_type_from_auv3_wrapper("com.steinberg.cubase13") == HostType::Cubase);
        REQUIRE(host_type_from_auv3_wrapper("com.ableton.live") == HostType::AbletonLive);
    }
}

TEST_CASE("AUHostingService wrapper-id classifier — unknown / fallback",
          "[au][auv3][host-detection][item-3.1]") {
    using pulp::format::host_type_from_auv3_wrapper;
    using pulp::format::HostType;

    SECTION("Empty input returns Unknown") {
        REQUIRE(host_type_from_auv3_wrapper("") == HostType::Unknown);
    }

    SECTION("Generic AUHostingService — caller must fall back") {
        // Bare `AUHostingService` is Apple's generic wrapper used by
        // many hosts. The classifier returns Unknown so the caller
        // falls back to the executable-path heuristic instead of
        // mis-classifying the host.
        REQUIRE(host_type_from_auv3_wrapper("AUHostingService") == HostType::Unknown);
    }

    SECTION("Unknown bundle id returns Unknown") {
        REQUIRE(host_type_from_auv3_wrapper("com.example.unknown") == HostType::Unknown);
    }
}

TEST_CASE("current_auv3_wrapper_identifier — Apple bundle inspection",
          "[au][auv3][host-detection][item-3.1]") {
    // The wrapper-id lookup must not crash and must return a string
    // (possibly empty) on Apple platforms. When the test binary runs
    // standalone (no `.appex` bundle), the result is typically the test
    // binary's own bundle id or empty — both are valid outcomes. We pin
    // the no-crash contract here; the real-host classification path is
    // exercised inside Logic / GarageBand / AUM (deferred to per-host
    // bench rows).
    auto id = pulp::format::current_auv3_wrapper_identifier();
    // The std::string contract: callable, returns by value, no throw.
    // The actual content depends on how the test binary is bundled —
    // standalone Catch2 binaries usually return an empty string.
    REQUIRE((id.empty() || !id.empty()));  // tautology — pins no-throw.
}

// Regression coverage: main_is_extension used to test
// `[bundleIdentifier hasSuffix:@".appex"]`, but bundle IDENTIFIERS are
// reverse-DNS strings and never carry `.appex`. The check was always false
// inside real AUv3 extension processes, so detect_host_type() leaked the
// extension's own bundle id as the host id, breaking host classification.
// The fix moved the check to the bundle PATH (`bundlePath`, the on-disk
// path that DOES end in `.appex` for an extension bundle).
//
// We can't fake NSBundle in a unit test, but we can pin the preferred
// AU_HOST_BUNDLE_ID env-var channel always wins regardless of bundle
// state — that protects the documented override contract that downstream
// hosts rely on.
TEST_CASE("current_auv3_wrapper_identifier — AU_HOST_BUNDLE_ID env wins",
          "[au][auv3][host-detection][issue-2967]") {
    const char* prior = std::getenv("AU_HOST_BUNDLE_ID");
    setenv("AU_HOST_BUNDLE_ID", "com.test.fake-host-2967", /*overwrite=*/1);
    REQUIRE(pulp::format::current_auv3_wrapper_identifier() ==
            "com.test.fake-host-2967");
    if (prior) {
        setenv("AU_HOST_BUNDLE_ID", prior, /*overwrite=*/1);
    } else {
        unsetenv("AU_HOST_BUNDLE_ID");
    }

    // When no env var is set and the test binary is NOT an .appex
    // bundle, the function may legitimately return the binary's own
    // bundle id (in-process load path). The previous bug was that an
    // ACTUAL .appex extension would also wrongly fall into this branch.
    // The bundle-path-based fix can be verified by inspection; this
    // test confirms the env-var override the fix preserves.
}

// The lookup reads the main bundle through CoreFoundation and the process
// name through getprogname(), not NSBundle / NSProcessInfo (which cost a few
// hundred microseconds per instantiation in a host that had not created
// them). With no override in the environment it must answer exactly what the
// Foundation reading answers for this process.
TEST_CASE("current_auv3_wrapper_identifier — matches the Foundation reading of this process",
          "[au][auv3][host-detection]") {
    const char* prior_bundle = std::getenv("AU_HOST_BUNDLE_ID");
    const char* prior_identifier = std::getenv("AU_HOST_IDENTIFIER");
    const std::string saved_bundle = prior_bundle ? prior_bundle : "";
    const std::string saved_identifier = prior_identifier ? prior_identifier : "";
    unsetenv("AU_HOST_BUNDLE_ID");
    unsetenv("AU_HOST_IDENTIFIER");

    std::string expected;
    @autoreleasepool {
        NSBundle* main = [NSBundle mainBundle];
        const bool is_extension = [[[main bundlePath] pathExtension] isEqualToString:@"appex"];
        NSString* process = [[NSProcessInfo processInfo] processName];
        if ([process hasPrefix:@"AUHostingService"]) {
            expected = [process UTF8String];
        } else if (!is_extension && [main bundleIdentifier] != nil) {
            expected = [[main bundleIdentifier] UTF8String];
        }
    }
    REQUIRE(std::string(getprogname()) ==
            std::string([[[NSProcessInfo processInfo] processName] UTF8String]));
    REQUIRE(pulp::format::current_auv3_wrapper_identifier() == expected);

    if (prior_bundle)
        setenv("AU_HOST_BUNDLE_ID", saved_bundle.c_str(), 1);
    if (prior_identifier)
        setenv("AU_HOST_IDENTIFIER", saved_identifier.c_str(), 1);
}

TEST_CASE("detect_host_type — wrapper id wins when wrapper is recognized",
          "[au][auv3][host-detection][item-3.1]") {
    // `detect_host_type()` consults `current_auv3_wrapper_identifier()`
    // first on Apple platforms; when that returns a recognized id, the
    // wrapper-side wins. When unrecognised (or empty), it falls back to
    // the executable-path heuristic. The classifier-level pieces are
    // pinned above; this test only checks that `detect_host_type()` is
    // callable and returns a value in the enum (i.e. the wrapper path
    // doesn't crash when the Apple host services are absent).
    auto type = pulp::format::detect_host_type();
    REQUIRE(static_cast<int>(type) >= static_cast<int>(pulp::format::HostType::Unknown));
    REQUIRE(static_cast<int>(type) <= static_cast<int>(pulp::format::HostType::Other));
}

TEST_CASE("AU v3 editor parameter edit + gesture reach the host for automation",
          "[au][auv3][params][automation]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                       options:0
                                                         error:&error];
        REQUIRE(unit != nil);
        REQUIRE(error == nil);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);

        // The parameter tree must be RETAINED across calls: the host observes
        // these exact AUParameter objects, so a per-call rebuild would push UI
        // edits into throwaway objects and break automation recording.
        AUParameterTree* tree = unit.parameterTree;
        REQUIRE(tree != nil);
        REQUIRE(tree == unit.parameterTree);

        AUParameter* p = [tree parameterWithAddress:1];
        REQUIRE(p != nil);

        // Capture the host-visible automation events — what Logic's recorder sees.
        auto events = std::make_shared<std::vector<std::pair<int, float>>>();
        AUParameterObserverToken obs = [tree tokenByAddingParameterAutomationObserver:
            ^(NSInteger count, const AUParameterAutomationEvent* evs) {
                for (NSInteger i = 0; i < count; ++i)
                    if (evs[i].address == 1)
                        events->push_back({(int)evs[i].eventType, evs[i].value});
            }];

        // Drive exactly what parameter_binding.hpp emits from a widget drag:
        // gesture begin → value change → gesture end, via the shared StateStore.
        auto& store = processor->state();
        const float before = p.value;
        store.begin_gesture(1);
        store.set_value(1, before + 3.0f);
        store.end_gesture(1);

        // UI → host write-back: the host AUParameter now reflects the edit. This
        // is the load-bearing assertion — delivered synchronously, and what lets
        // Logic read/record the moved value.
        REQUIRE_THAT(p.value, Catch::Matchers::WithinAbs(before + 3.0, 0.01));

        // The automation observer is delivered asynchronously (Apple batches the
        // events onto the runloop), so pump it before asserting the recorder saw
        // a Touch (begin), a Value, and a Release (end).
        for (int i = 0; i < 25 && events->size() < 3; ++i)
            [[NSRunLoop currentRunLoop]
                runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];

        bool sawTouch = false, sawValue = false, sawRelease = false;
        for (auto& e : *events) {
            if (e.first == AUParameterAutomationEventTypeTouch) sawTouch = true;
            if (e.first == AUParameterAutomationEventTypeValue) sawValue = true;
            if (e.first == AUParameterAutomationEventTypeRelease) sawRelease = true;
        }
        CHECK(sawTouch);
        CHECK(sawValue);
        CHECK(sawRelease);

        [tree removeParameterObserver:obs];
        [unit release];
    }
}

// ===========================================================================
// AU v3 presets.
//
// iOS hosts — AUM, Loopy Pro, Cubasis — drive presets exclusively through this
// API, so an AUv3 that answers nothing here has no preset UX at all on the
// platform Pulp targets first. The factory half reads the plug-in's bundled
// bank; the user half rides on AUAudioUnit's own preset store, which is why
// `supportsUserPresets` can be YES without Pulp owning a writable location.
// ===========================================================================
namespace {

// Same fixture shape `PresetManager::save` writes, staged in a temp folder.
class ScopedAuV3PresetDirectory {
  public:
    ScopedAuV3PresetDirectory() {
        dir_ = std::filesystem::temp_directory_path() /
               ("pulp-auv3-presets-" + std::to_string(::getpid()) + "-" +
                std::to_string(reinterpret_cast<std::uintptr_t>(this)));
        std::filesystem::create_directories(dir_);
    }
    ~ScopedAuV3PresetDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    ScopedAuV3PresetDirectory(const ScopedAuV3PresetDirectory&) = delete;
    ScopedAuV3PresetDirectory& operator=(const ScopedAuV3PresetDirectory&) = delete;

    void write(const std::string& name, float gain) const {
        std::ofstream f(dir_ / (name + ".json"));
        f << "{\n  \"name\": \"" << name << "\",\n"
          << "  \"manufacturer\": \"PulpTest\",\n"
          << "  \"plugin\": \"AUEffectPluginStateTest\",\n"
          << "  \"version\": 1,\n"
          << "  \"parameters\": {\n"
          << "    \"Gain\": " << gain << "\n"
          << "  }\n}\n";
    }

    const std::filesystem::path& path() const {
        return dir_;
    }

  private:
    std::filesystem::path dir_;
};

} // namespace

TEST_CASE("AU v3 advertises bundled factory presets and selecting one moves state",
          "[au][auv3][presets]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';

        ScopedFactoryRegistration registration(create_effect_processor);

        NSError* err = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                          options:0
                                                                            error:&err];
        REQUIRE(unit != nil);
        REQUIRE(err == nil);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);

        // A test binary is not inside a bundle, so nothing is discovered. nil —
        // not an empty array — is what makes a host hide the preset menu.
        REQUIRE([unit factoryPresets] == nil);

        ScopedAuV3PresetDirectory presets;
        // Written out of alphabetical order: the table sorts by name, so
        // "Bright" is index 0. A host stores that index in its session.
        presets.write("Warm", 6.0f);
        presets.write("Bright", -9.0f);
        [unit pulpFactoryPresetTable]->set_directory(presets.path());

        NSArray<AUAudioUnitPreset*>* bank = [unit factoryPresets];
        REQUIRE(bank != nil);
        REQUIRE(bank.count == 2u);
        REQUIRE(bank[0].number == 0);
        REQUIRE(std::string(bank[0].name.UTF8String) == "Bright");
        REQUIRE(bank[1].number == 1);
        REQUIRE(std::string(bank[1].name.UTF8String) == "Warm");

        // Park the parameter away from either preset so a no-op cannot pass.
        processor->state().set_value(1, 0.0f);

        AUAudioUnitPreset* warm = [[AUAudioUnitPreset alloc] init];
        warm.number = 1;
        warm.name = @"Warm";
        unit.currentPreset = warm;

        // The point of the feature: the host's selection changed the plug-in.
        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(6.0, 0.01));
        REQUIRE(unit.currentPreset != nil);
        REQUIRE(unit.currentPreset.number == 1);

        // Selecting the other entry moves state again — one successful load is
        // not proof the index is honoured.
        AUAudioUnitPreset* bright = [[AUAudioUnitPreset alloc] init];
        bright.number = 0;
        bright.name = @"Bright";
        unit.currentPreset = bright;
        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(-9.0, 0.01));
        REQUIRE(unit.currentPreset.number == 0);

        // An out-of-range factory number is refused and changes nothing —
        // neither the parameters nor the host-visible selection.
        AUAudioUnitPreset* bogus = [[AUAudioUnitPreset alloc] init];
        bogus.number = 7;
        bogus.name = @"Nope";
        unit.currentPreset = bogus;
        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(-9.0, 0.01));
        REQUIRE(unit.currentPreset.number == 0);

        // An unavailable user preset leaves the parameters and selection
        // intact whether the host store is disabled or the preset is absent.
        AUAudioUnitPreset* user = [[AUAudioUnitPreset alloc] init];
        user.number = -1;
        user.name = @"NeverSaved";
        unit.currentPreset = user;
        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(-9.0, 0.01));
        REQUIRE(unit.currentPreset.number == 0);

        // Clearing the selection is legal and must not disturb the plug-in.
        unit.currentPreset = nil;
        REQUIRE(unit.currentPreset == nil);
        REQUIRE_THAT(processor->state().get_value(1), WithinAbs(-9.0, 0.01));

        [bogus release];
        [bright release];
        [warm release];
        [user release];
        [unit release];
    }
}

namespace {

// Renders one block through the AU v3 unit with a pull block that fills every
// requested input bus with a constant per bus, and reports which buses were
// pulled. Shared by the instrument-input cases below.
struct AUv3InputRender {
    NSInteger main_pulls = 0;
    NSInteger sidechain_pulls = 0;
    float left[8] = {};
    float right[8] = {};
};

AUAudioUnitStatus render_with_inputs(PulpAudioUnit* unit, AUv3InputRender& out,
                                     NSInteger sidechain_bus) {
    constexpr UInt32 kFrames = 8;
    struct StereoBufferList {
        AudioBufferList list;
        AudioBuffer extra[1];
    } output{};
    output.list.mNumberBuffers = 2;
    output.list.mBuffers[0] = {1, kFrames * sizeof(float), out.left};
    output.list.mBuffers[1] = {1, kFrames * sizeof(float), out.right};

    __block NSInteger main_pulls = 0;
    __block NSInteger sidechain_pulls = 0;
    AURenderPullInputBlock pull = ^AUAudioUnitStatus(
        AudioUnitRenderActionFlags*, const AudioTimeStamp*, AUAudioFrameCount frameCount,
        NSInteger inputBusNumber, AudioBufferList* inputData) {
      const bool is_sidechain = inputBusNumber == sidechain_bus;
      if (is_sidechain)
          ++sidechain_pulls;
      else
          ++main_pulls;
      for (UInt32 ch = 0; ch < inputData->mNumberBuffers; ++ch) {
          auto* samples = static_cast<float*>(inputData->mBuffers[ch].mData);
          for (AUAudioFrameCount frame = 0; frame < frameCount; ++frame)
              samples[frame] = is_sidechain ? 0.75f : 0.125f;
      }
      return noErr;
    };
    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp timestamp{};
    timestamp.mFlags = kAudioTimeStampSampleTimeValid;
    AUInternalRenderBlock block = [unit internalRenderBlock];
    REQUIRE(block != nil);
    const auto status = block(&flags, &timestamp, kFrames, 0, &output.list, nil, pull);
    out.main_pulls = main_pulls;
    out.sidechain_pulls = sidechain_pulls;
    return status;
}

} // namespace

TEST_CASE("AU v3 instrument with declared inputs exposes and routes both input buses",
          "[au][auv3][audio][instrument][sidechain]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_MusicDevice;
        desc.componentSubType = 'TstI';
        desc.componentManufacturer = 'Plup';
        ScopedFactoryRegistration registration(create_input_instrument_processor);

        NSError* error = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                          options:0
                                                                            error:&error];
        REQUIRE(unit != nil);
        REQUIRE([unit inputBusses].count == 2u);
        REQUIRE([unit inputBusses][0].format.channelCount == 2u);
        REQUIRE([unit inputBusses][1].format.channelCount == 1u);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);

        AUv3InputRender render;
        REQUIRE(render_with_inputs(unit, render, /*sidechain_bus=*/1) == noErr);
        REQUIRE(render.main_pulls == 1);
        REQUIRE(render.sidechain_pulls == 1);
        REQUIRE(processor->last_process_buffers_main_input_channels == 2);
        REQUIRE(processor->last_process_buffers_sidechain_channels == 1);
        REQUIRE_THAT(processor->last_process_buffers_sidechain_first_sample,
                     WithinAbs(0.75f, 1e-6f));

        [unit deallocateRenderResources];
        [unit release];
    }
}

TEST_CASE("AU v3 pulls a side chain declared without a main input from bus 0",
          "[au][auv3][audio][instrument][sidechain]") {
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_MusicDevice;
        desc.componentSubType = 'TstJ';
        desc.componentManufacturer = 'Plup';
        ScopedFactoryRegistration registration(create_sidechain_only_processor);

        NSError* error = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                          options:0
                                                                            error:&error];
        REQUIRE(unit != nil);
        // No main input bus was created, so the side chain is the only input
        // bus and must be pulled as bus 0.
        REQUIRE([unit inputBusses].count == 1u);
        REQUIRE([unit inputBusses][0].format.channelCount == 1u);
        auto* processor = g_last_effect_processor;
        REQUIRE(processor != nullptr);
        NSError* allocate_error = nil;
        REQUIRE([unit allocateRenderResourcesAndReturnError:&allocate_error]);

        AUv3InputRender render;
        REQUIRE(render_with_inputs(unit, render, /*sidechain_bus=*/0) == noErr);
        REQUIRE(render.main_pulls == 0);
        REQUIRE(render.sidechain_pulls == 1);
        REQUIRE(processor->last_process_buffers_main_input_channels == 0);
        REQUIRE(processor->last_process_buffers_sidechain_channels == 1);
        REQUIRE_THAT(processor->last_process_buffers_sidechain_first_sample,
                     WithinAbs(0.75f, 1e-6f));

        [unit deallocateRenderResources];
        [unit release];
    }
}

namespace {

namespace cs = pulp::format::au::compact_state;

// Written by the save path that existed before the compact format; see the
// fixture header for its contents.
constexpr uint8_t kLegacyClassInfoBlob[] = {
#include "fixtures/au_state/legacy_pulp_state.inc"
};
constexpr std::size_t kLegacyFixturePayloadSize = 64;

CFDataRef make_cf_data(const std::vector<uint8_t>& bytes) {
    return CFDataCreate(kCFAllocatorDefault, bytes.data(), static_cast<CFIndex>(bytes.size()));
}

// A class info the base class accepts (identity keys from a real SaveState),
// with Pulp's own entry replaced by `bytes` under `key`. Without the base keys
// AUBase::RestoreState rejects the dictionary before Pulp's entry is read.
CFMutableDictionaryRef make_class_info(pulp::format::au::PulpAUEffect& source, const char* key,
                                       const std::vector<uint8_t>& bytes) {
    CFPropertyListRef saved = nullptr;
    REQUIRE(source.SaveState(&saved) == noErr);
    CFMutableDictionaryRef dict =
        CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, static_cast<CFDictionaryRef>(saved));
    CFRelease(saved);
    CFDictionaryRemoveValue(dict, CFSTR("pulp-state-v2"));
    CFDictionaryRemoveValue(dict, CFSTR("pulp-state"));
    CFStringRef cf_key = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    CFDataRef data = make_cf_data(bytes);
    CFDictionarySetValue(dict, cf_key, data);
    CFRelease(data);
    CFRelease(cf_key);
    return dict;
}

std::vector<uint8_t> class_info_blob(CFPropertyListRef saved, const char* key) {
    CFStringRef cf_key = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    auto data =
        static_cast<CFDataRef>(CFDictionaryGetValue(static_cast<CFDictionaryRef>(saved), cf_key));
    CFRelease(cf_key);
    if (!data)
        return {};
    const auto* p = CFDataGetBytePtr(data);
    return std::vector<uint8_t>(p, p + CFDataGetLength(data));
}

void refresh_crc(std::vector<uint8_t>& blob) {
    const auto crc = cs::crc32({blob.data(), blob.size() - 4});
    for (int i = 0; i < 4; ++i)
        blob[blob.size() - 4 + i] = static_cast<uint8_t>(crc >> (8 * i));
}

void fill_decode_store(pulp::state::StateStore& store, std::size_t params) {
    for (std::size_t i = 0; i < params; ++i) {
        store.add_parameter({
            .id = static_cast<pulp::state::ParamID>(100 + i),
            .name = "P" + std::to_string(i),
            .unit = "",
            .range = {-1.0f, 1.0f, 0.0f, 0.001f},
        });
    }
}

uint32_t reference_crc32(const uint8_t* data, std::size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int j = 0; j < 8; ++j)
            crc = (crc >> 1) ^ (0xEDB88320u & ((crc & 1u) ? 0xFFFFFFFFu : 0u));
    }
    return ~crc;
}

void set_many_params(pulp::state::StateStore& store, std::size_t count, std::size_t changed) {
    for (std::size_t i = 0; i < changed; ++i)
        store.set_value(static_cast<pulp::state::ParamID>(100 + (i * count) / changed),
                        0.0625f * static_cast<float>(i + 1));
}

} // namespace

TEST_CASE("AU compact state CRC matches the bitwise reference", "[au][auv2][state][compact]") {
    const std::string check = "123456789";
    REQUIRE(cs::crc32({reinterpret_cast<const uint8_t*>(check.data()), check.size()}) ==
            0xCBF43926u);

    std::vector<uint8_t> data(300);
    uint32_t x = 7;
    for (auto& b : data) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<uint8_t>(x >> 24);
    }
    for (std::size_t len = 0; len <= data.size(); ++len)
        REQUIRE(cs::crc32({data.data(), len}) == reference_crc32(data.data(), len));
}

TEST_CASE("AU compact state round-trips parameters and payload", "[au][auv2][state][compact]") {
    g_many_param_count = 24;
    ScopedFactoryRegistration registration(create_many_param_processor);

    pulp::format::au::PulpAUEffect saver(nullptr);
    auto* saved_proc = g_last_effect_processor;
    REQUIRE(saved_proc != nullptr);
    set_many_params(saved_proc->state(), 24, 9);
    saved_proc->state().set_value(123, -1.0f); // lower bound, still non-default
    saved_proc->plugin_state = "layout=48";

    CFPropertyListRef saved = nullptr;
    REQUIRE(saver.SaveState(&saved) == noErr);
    REQUIRE(CFDictionaryGetValue(static_cast<CFDictionaryRef>(saved), CFSTR("pulp-state-v2")) !=
            nullptr);
    REQUIRE(CFDictionaryGetValue(static_cast<CFDictionaryRef>(saved), CFSTR("pulp-state")) ==
            nullptr);

    pulp::format::au::PulpAUEffect loader(nullptr);
    auto* loaded_proc = g_last_effect_processor;
    REQUIRE(loaded_proc != saved_proc);
    for (std::size_t i = 0; i < 24; ++i) // stale values the restore must replace
        loaded_proc->state().set_value(static_cast<pulp::state::ParamID>(100 + i), 0.5f);
    loaded_proc->plugin_state = "stale";

    REQUIRE(loader.RestoreState(saved) == noErr);
    // Read straight after RestoreState: the restore must already have applied.
    for (std::size_t i = 0; i < 24; ++i) {
        const auto id = static_cast<pulp::state::ParamID>(100 + i);
        REQUIRE(loaded_proc->state().get_value(id) == saved_proc->state().get_value(id));
    }
    REQUIRE(loaded_proc->plugin_state == "layout=48");
    CFRelease(saved);
}

TEST_CASE("AU compact state restores a class info saved in the legacy format",
          "[au][auv2][state][compact]") {
    g_many_param_count = 24;
    ScopedFactoryRegistration registration(create_many_param_processor);
    pulp::format::au::PulpAUEffect loader(nullptr);
    auto* proc = g_last_effect_processor;
    REQUIRE(proc != nullptr);
    for (std::size_t i = 0; i < 24; ++i)
        proc->state().set_value(static_cast<pulp::state::ParamID>(100 + i), 0.5f);

    const std::vector<uint8_t> legacy(std::begin(kLegacyClassInfoBlob),
                                      std::end(kLegacyClassInfoBlob));
    auto* class_info = make_class_info(loader, "pulp-state", legacy);
    REQUIRE(loader.RestoreState(class_info) == noErr);

    for (std::size_t i = 0; i < 24; ++i) {
        const float expected =
            (i % 2 == 1 && i / 2 < 9) ? 0.0625f * static_cast<float>(i / 2 + 1) : 0.0f;
        REQUIRE(proc->state().get_value(static_cast<pulp::state::ParamID>(100 + i)) == expected);
    }
    REQUIRE(proc->plugin_state.size() == kLegacyFixturePayloadSize);
    REQUIRE(static_cast<uint8_t>(proc->plugin_state[0]) ==
            0x05); // first payload byte of the fixture
    CFRelease(class_info);

    // Saving after a legacy restore writes the compact format, and that
    // restores to the same values.
    CFPropertyListRef resaved = nullptr;
    REQUIRE(loader.SaveState(&resaved) == noErr);
    pulp::format::au::PulpAUEffect second(nullptr);
    auto* second_proc = g_last_effect_processor;
    REQUIRE(second.RestoreState(resaved) == noErr);
    for (std::size_t i = 0; i < 24; ++i) {
        const auto id = static_cast<pulp::state::ParamID>(100 + i);
        REQUIRE(second_proc->state().get_value(id) == proc->state().get_value(id));
    }
    REQUIRE(second_proc->plugin_state == proc->plugin_state);
    CFRelease(resaved);
}

TEST_CASE("AU compact state is much smaller than the legacy envelope",
          "[au][auv2][state][compact]") {
    g_many_param_count = 500;
    ScopedFactoryRegistration registration(create_many_param_processor);
    pulp::format::au::PulpAUEffect saver(nullptr);
    auto* proc = g_last_effect_processor;
    REQUIRE(proc != nullptr);
    set_many_params(proc->state(), 500, 40);

    SECTION("parameter-only state") {
        proc->plugin_state.clear();
        CFPropertyListRef saved = nullptr;
        REQUIRE(saver.SaveState(&saved) == noErr);
        const auto compact = class_info_blob(saved, "pulp-state-v2");
        const auto legacy = pulp::format::plugin_state_io::serialize(proc->state(), *proc);
        CAPTURE(compact.size(), legacy.size());
        REQUIRE(legacy.size() >= 500 * 8);
        REQUIRE(compact.size() * 10 < legacy.size());
        CFRelease(saved);
    }

    SECTION("with a processor payload the saving is the parameter part") {
        proc->plugin_state.assign(200 * 1024, 'x');
        CFPropertyListRef saved = nullptr;
        REQUIRE(saver.SaveState(&saved) == noErr);
        const auto compact = class_info_blob(saved, "pulp-state-v2");
        const auto legacy = pulp::format::plugin_state_io::serialize(proc->state(), *proc);
        // Compact carries the payload plus a few hundred bytes; the legacy
        // envelope carries it plus every parameter.
        REQUIRE(compact.size() < proc->plugin_state.size() + 400);
        REQUIRE(legacy.size() > proc->plugin_state.size() + 500 * 8);
        CFRelease(saved);
    }
}

// True when this test binary is built with AddressSanitizer.
#if defined(__SANITIZE_ADDRESS__)
constexpr bool kAsanBuild = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kAsanBuild = true;
#else
constexpr bool kAsanBuild = false;
#endif
#else
constexpr bool kAsanBuild = false;
#endif

TEST_CASE("AU compact state save time is bounded by copy and table-driven CRC",
          "[au][auv2][state][compact]") {
    g_many_param_count = 500;
    ScopedFactoryRegistration registration(create_many_param_processor);
    pulp::format::au::PulpAUEffect saver(nullptr);
    auto* proc = g_last_effect_processor;
    REQUIRE(proc != nullptr);
    set_many_params(proc->state(), 500, 40);
    proc->plugin_state.assign(200 * 1024, 'x');
    for (std::size_t i = 0; i < proc->plugin_state.size(); ++i)
        proc->plugin_state[i] = static_cast<char>(i * 31 + (i >> 8));

    auto best_us = [](auto&& fn) {
        double best = 1e30;
        for (int r = 0; r < 25; ++r) {
            const auto t0 = std::chrono::steady_clock::now();
            fn();
            best = std::min(best, std::chrono::duration<double, std::micro>(
                                      std::chrono::steady_clock::now() - t0)
                                      .count());
        }
        return best;
    };
    const double compact_us = best_us([&] {
        CFPropertyListRef p = nullptr;
        REQUIRE(saver.SaveState(&p) == noErr);
        CFRelease(p);
    });
    // The envelope save the previous format paid for, built on the same CRC.
    const double envelope_us = best_us([&] {
        auto v = pulp::format::plugin_state_io::serialize(proc->state(), *proc);
        REQUIRE(!v.empty());
    });
    // What the previous format's checksum cost over the same bytes: the
    // bitwise CRC it used before the table-driven one.
    const auto envelope = pulp::format::plugin_state_io::serialize(proc->state(), *proc);
    const double bitwise_us = best_us([&] {
        volatile uint32_t sink = reference_crc32(envelope.data(), envelope.size());
        (void)sink;
    });
    // Every build checks that what was timed restores to the same data.
    {
        CFPropertyListRef saved = nullptr;
        REQUIRE(saver.SaveState(&saved) == noErr);
        pulp::format::au::PulpAUEffect loader(nullptr);
        auto* loaded = g_last_effect_processor;
        REQUIRE(loaded != proc);
        loaded->plugin_state = "stale";
        REQUIRE(loader.RestoreState(saved) == noErr);
        for (std::size_t i = 0; i < 500; ++i) {
            const auto id = static_cast<pulp::state::ParamID>(100 + i);
            REQUIRE(loaded->state().get_value(id) == proc->state().get_value(id));
        }
        REQUIRE((loaded->plugin_state == proc->plugin_state));
        CFRelease(saved);
    }
    CAPTURE(compact_us, envelope_us, bitwise_us);
    // Not slower than the envelope save (copy and CRC dominate both) ...
    REQUIRE(compact_us < envelope_us * 2.0);
    // ... and far cheaper than the old bitwise-checksum save. AddressSanitizer
    // checks every byte the table-driven CRC reads, which costs more than the
    // bitwise loop's register work, so the ratio measures the instrumentation
    // there (the 2026-12-15 main run saw compact 5179 us, bitwise 2887 us).
    // At -O0 the whole compact save is no faster than the bitwise CRC alone
    // (the 2026-12-24 -O0 run saw compact 3775 us, bitwise 3291 us).
    if (kAsanBuild || pulp::test::kUnoptimisedBuild) {
        SUCCEED("the compact-versus-bitwise ratio needs an optimised build without "
                "AddressSanitizer");
    } else {
        REQUIRE(compact_us * 4.0 < bitwise_us);
    }
}

TEST_CASE("The AU compact save-time ratio is asserted only without AddressSanitizer",
          "[au][auv2][state][compact]") {
    // Control: this build's detection must agree with the compiler's own macros,
    // so the ratio check is dropped exactly where the instrumentation distorts it.
#if defined(__SANITIZE_ADDRESS__)
    constexpr bool compiler_says_asan = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    constexpr bool compiler_says_asan = true;
#else
    constexpr bool compiler_says_asan = false;
#endif
#else
    constexpr bool compiler_says_asan = false;
#endif
    REQUIRE(kAsanBuild == compiler_says_asan);
}

TEST_CASE("AU compact state rejects malformed blobs without changing state",
          "[au][auv2][state][compact]") {
    pulp::state::StateStore store;
    fill_decode_store(store, 8);
    set_many_params(store, 8, 3);
    const std::vector<uint8_t> payload = {1, 2, 3, 4, 5};
    const auto good = cs::encode(store, payload);
    REQUIRE(!good.empty());

    cs::Decoded decoded;
    REQUIRE(cs::decode(good, store, decoded) == cs::DecodeStatus::ok);
    REQUIRE(std::vector<uint8_t>(decoded.plugin_payload.begin(), decoded.plugin_payload.end()) ==
            payload);

    SECTION("every strict prefix is rejected") {
        for (std::size_t len = 0; len < good.size(); ++len) {
            cs::Decoded d;
            REQUIRE(cs::decode({good.data(), len}, store, d) != cs::DecodeStatus::ok);
        }
    }

    SECTION("every single-byte corruption is rejected") {
        for (std::size_t i = 0; i < good.size(); ++i) {
            auto bad = good;
            bad[i] ^= 0x5A;
            cs::Decoded d;
            REQUIRE(cs::decode(bad, store, d) != cs::DecodeStatus::ok);
        }
    }

    SECTION("structural faults with a valid checksum") {
        auto check = [&](const char* name, std::vector<uint8_t> bad, cs::DecodeStatus expected) {
            refresh_crc(bad);
            cs::Decoded d;
            INFO(name);
            REQUIRE(cs::decode(bad, store, d) == expected);
        };
        auto with = [&](std::size_t index, uint8_t value) {
            auto bad = good;
            bad[index] = value;
            return bad;
        };
        check("format version", with(4, 2), cs::DecodeStatus::unsupported_format_version);
        check("flags", with(5, 2), cs::DecodeStatus::unsupported_flags);
        check("omitted flag with a payload present", with(5, 1), cs::DecodeStatus::malformed);
        // state_version newer than the store's
        check("future state version", with(6, 9), cs::DecodeStatus::unsupported_state_version);
        // entry count of 2^63 cannot fit the bytes that follow
        {
            std::vector<uint8_t> bad(good.begin(), good.begin() + 10);
            for (int i = 0; i < 9; ++i)
                bad.push_back(0xFF);
            bad.push_back(0x01);
            bad.insert(bad.end(), {0, 0, 0, 0, 0}); // payload length + CRC placeholder
            check("huge count", bad, cs::DecodeStatus::malformed);
        }
        // an over-long varint (11 continuation bytes)
        {
            std::vector<uint8_t> bad(good.begin(), good.begin() + 10);
            for (int i = 0; i < 11; ++i)
                bad.push_back(0x80);
            bad.insert(bad.end(), {0, 0, 0, 0, 0});
            check("overlong varint", bad, cs::DecodeStatus::malformed);
        }
        // payload length that disagrees with the bytes left
        {
            auto bad = good;
            const std::size_t len_index = bad.size() - 4 - payload.size() - 1;
            bad[len_index] = static_cast<uint8_t>(payload.size() + 1);
            check("payload length too long", bad, cs::DecodeStatus::malformed);
            bad[len_index] = static_cast<uint8_t>(payload.size() - 1);
            check("payload length too short", bad, cs::DecodeStatus::malformed);
        }
        // the same id twice
        {
            pulp::state::StateStore dup;
            fill_decode_store(dup, 8);
            dup.set_value(101, 0.25f);
            dup.set_value(102, 0.5f);
            auto bad = cs::encode(dup, {});
            // entries are (varint id, f32): rewrite the second id to the first
            bad[10 + 1 + 5] = bad[10 + 1];
            check("duplicate id", bad, cs::DecodeStatus::malformed);
        }
    }

    SECTION("a rejected class info leaves the store and the payload untouched") {
        g_many_param_count = 8;
        ScopedFactoryRegistration registration(create_many_param_processor);
        pulp::format::au::PulpAUEffect effect(nullptr);
        auto* proc = g_last_effect_processor;
        REQUIRE(proc != nullptr);
        proc->state().set_value(101, 0.75f);
        proc->plugin_state = "keep";

        for (std::size_t len : {std::size_t{0}, std::size_t{3}, good.size() / 2, good.size() - 1}) {
            std::vector<uint8_t> bad(good.begin(), good.begin() + len);
            auto* class_info = make_class_info(effect, "pulp-state-v2", bad);
            REQUIRE(effect.RestoreState(class_info) == kAudioUnitErr_InvalidPropertyValue);
            CFRelease(class_info);
        }
        auto flipped = good;
        flipped[flipped.size() / 2] ^= 0xFF;
        auto* class_info = make_class_info(effect, "pulp-state-v2", flipped);
        REQUIRE(effect.RestoreState(class_info) == kAudioUnitErr_InvalidPropertyValue);
        CFRelease(class_info);

        // A value of the wrong CF type under the key is rejected too.
        CFMutableDictionaryRef wrong = make_class_info(effect, "pulp-state-v2", {});
        CFDictionarySetValue(wrong, CFSTR("pulp-state-v2"), CFSTR("not data"));
        REQUIRE(effect.RestoreState(wrong) == kAudioUnitErr_InvalidPropertyValue);
        CFRelease(wrong);

        REQUIRE_THAT(proc->state().get_value(101), WithinAbs(0.75, 1e-6));
        REQUIRE(proc->plugin_state == "keep");
    }
}

TEST_CASE("AU compact state CRC matches published vectors and the envelope bytes",
          "[au][auv2][state][compact]") {
    auto crc_of = [](const std::vector<uint8_t>& v) { return cs::crc32({v.data(), v.size()}); };
    REQUIRE(crc_of({}) == 0x00000000u);
    REQUIRE(crc_of({'a'}) == 0xE8B7BE43u);
    REQUIRE(crc_of(std::vector<uint8_t>(32, 0)) == 0x190A55ADu);
    REQUIRE(crc_of(std::vector<uint8_t>(32, 0xFF)) == 0xFF6CAB0Bu);

    // The StateStore blob and the PLST envelope keep their bytes: each ends in
    // the bitwise CRC of everything before it.
    g_many_param_count = 24;
    ScopedFactoryRegistration registration(create_many_param_processor);
    pulp::format::au::PulpAUEffect unit(nullptr);
    auto* proc = g_last_effect_processor;
    REQUIRE(proc != nullptr);
    set_many_params(proc->state(), 24, 9);
    proc->plugin_state = "envelope-bytes";
    auto trailer_ok = [](const std::vector<uint8_t>& blob) {
        REQUIRE(blob.size() > 4);
        uint32_t stored = 0;
        for (int i = 0; i < 4; ++i)
            stored |= uint32_t(blob[blob.size() - 4 + i]) << (8 * i);
        return stored == reference_crc32(blob.data(), blob.size() - 4);
    };
    REQUIRE(trailer_ok(proc->state().serialize())); // untouched, bitwise
    REQUIRE(trailer_ok(pulp::format::plugin_state_io::serialize(proc->state(), *proc)));
}

TEST_CASE("AU compact state omits the payload for a processor that owns its class-info state",
          "[au][auv2][state][compact]") {
    g_many_param_count = 24;
    ScopedFactoryRegistration registration(create_many_param_processor);

    g_many_owns_class_info_payload = true;
    pulp::format::au::PulpAUEffect saver(nullptr);
    auto* saved_proc = g_last_effect_processor;
    set_many_params(saved_proc->state(), 24, 9);
    saved_proc->plugin_state = "PAYLOAD-KEPT-IN-OWN-KEY";

    CFPropertyListRef saved = nullptr;
    REQUIRE(saver.SaveState(&saved) == noErr);
    const auto blob = class_info_blob(saved, "pulp-state-v2");
    REQUIRE(!blob.empty());
    REQUIRE((blob[5] & 1) == 1);
    const std::string text(blob.begin(), blob.end());
    REQUIRE(text.find("PAYLOAD-KEPT") == std::string::npos);

    // Parameters-only blob: no larger than the header, the changed entries, and the CRC.
    REQUIRE(blob.size() < 10 + 1 + 9 * 5 + 1 + 4 + 8);

    SECTION(
        "restore applies the parameters before SetProperty returns and leaves the payload alone") {
        pulp::format::au::PulpAUEffect loader(nullptr);
        auto* proc = g_last_effect_processor;
        for (std::size_t i = 0; i < 24; ++i)
            proc->state().set_value(static_cast<pulp::state::ParamID>(100 + i), 0.5f);
        proc->plugin_state = "stale";
        REQUIRE(loader.RestoreState(saved) == noErr);
        for (std::size_t i = 0; i < 24; ++i) {
            const auto id = static_cast<pulp::state::ParamID>(100 + i);
            REQUIRE(proc->state().get_value(id) == saved_proc->state().get_value(id));
        }
        // The owning AU class restores its own bytes; the adapter does not.
        REQUIRE(proc->plugin_state == "stale");
        // Order: the owner restores its payload after the adapter has applied
        // the parameters, and that does not disturb them.
        proc->plugin_state = "PAYLOAD-KEPT-IN-OWN-KEY";
        REQUIRE(proc->state().get_value(101) == saved_proc->state().get_value(101));
    }

    SECTION("a legacy pulp-state class info still restores its payload into an owning processor") {
        const std::vector<uint8_t> legacy(std::begin(kLegacyClassInfoBlob),
                                          std::end(kLegacyClassInfoBlob));
        pulp::format::au::PulpAUEffect loader(nullptr);
        auto* proc = g_last_effect_processor;
        auto* class_info = make_class_info(loader, "pulp-state", legacy);
        REQUIRE(loader.RestoreState(class_info) == noErr);
        REQUIRE(proc->plugin_state.size() == kLegacyFixturePayloadSize);
        CFRelease(class_info);
    }

    SECTION("saving does not serialize the payload") {
        saved_proc->plugin_state.assign(200 * 1024, 'x');
        CFPropertyListRef again = nullptr;
        REQUIRE(saver.SaveState(&again) == noErr);
        REQUIRE(class_info_blob(again, "pulp-state-v2").size() == blob.size());
        CFRelease(again);
    }

    SECTION("an omitted payload loaded by a non-owning processor preserves dirty state") {
        g_many_owns_class_info_payload = false;
        pulp::format::au::PulpAUEffect loader(nullptr);
        auto* proc = g_last_effect_processor;
        proc->plugin_state = "live-payload";
        proc->flag_state_dirty();
        REQUIRE(loader.RestoreState(saved) == noErr);
        CHECK(proc->plugin_state == "live-payload");
        CHECK(proc->state_dirty_pending());
        proc->consume_state_dirty_flag();
        g_many_owns_class_info_payload = true;
    }

    CFRelease(saved);
    g_many_owns_class_info_payload = false;
}

TEST_CASE("AU compact omitted payload clears a refused state without replacing live payload",
          "[au][auv2][state][state-keeper]") {
    g_many_param_count = 24;
    ScopedFactoryRegistration registration(create_many_param_processor);

    g_many_state_version = 1;
    g_many_fail_state_migration = false;
    g_many_owns_class_info_payload = true;
    pulp::format::au::PulpAUEffect omitted_source(nullptr);
    CFPropertyListRef omitted_saved = nullptr;
    REQUIRE(omitted_source.SaveState(&omitted_saved) == noErr);

    g_many_state_version = 2;
    g_many_fail_state_migration = true;
    g_many_owns_class_info_payload = false;
    pulp::format::au::PulpAUEffect refused_source(nullptr);
    auto* refused_source_proc = g_last_effect_processor;
    refused_source_proc->plugin_state = "refused-payload";
    CFPropertyListRef refused_saved = nullptr;
    REQUIRE(refused_source.SaveState(&refused_saved) == noErr);

    pulp::format::au::PulpAUEffect loader(nullptr);
    auto* loader_proc = static_cast<TestAUManyParamProcessor*>(g_last_effect_processor);
    loader_proc->plugin_state = "live-payload";
    loader_proc->refuse_plugin_state = true;
    REQUIRE(loader.RestoreState(refused_saved) == kAudioUnitErr_InvalidPropertyValue);
    loader_proc->refuse_plugin_state = false;
    REQUIRE(loader.RestoreState(omitted_saved) == kAudioUnitErr_InvalidPropertyValue);
    // The migration failure in the omitted-payload path must still retain the
    // exact bytes for a later save.
    CFPropertyListRef failed_resave = nullptr;
    REQUIRE(loader.SaveState(&failed_resave) == noErr);
    CHECK(class_info_blob(failed_resave, "pulp-state-v2") ==
          class_info_blob(omitted_saved, "pulp-state-v2"));
    CFRelease(failed_resave);

    g_many_fail_state_migration = false;
    REQUIRE(loader.RestoreState(omitted_saved) == noErr);
    REQUIRE(loader_proc->plugin_state == "live-payload");

    CFPropertyListRef resaved = nullptr;
    REQUIRE(loader.SaveState(&resaved) == noErr);
    // What it holds now, not either of the states it once refused.
    pulp::format::au::PulpAUEffect same(nullptr);
    g_last_effect_processor->plugin_state = "live-payload";
    CFPropertyListRef expected = nullptr;
    REQUIRE(same.SaveState(&expected) == noErr);
    CHECK(class_info_blob(resaved, "pulp-state-v2") == class_info_blob(expected, "pulp-state-v2"));
    CFRelease(expected);

    CFRelease(resaved);
    CFRelease(omitted_saved);
    CFRelease(refused_saved);
    g_many_owns_class_info_payload = false;
    g_many_state_version = 1;
}

TEST_CASE("AU v2 reports what a class-info owner flags while restoring its own key",
          "[au][auv2][state][state-dirty]") {
    g_many_param_count = 24;
    g_many_owns_class_info_payload = true;
    ScopedFactoryRegistration registration(create_many_param_processor);

    pulp::format::au::PulpAUEffect saver(nullptr);
    CFPropertyListRef saved = nullptr;
    REQUIRE(saver.SaveState(&saved) == noErr);
    auto* with_own = CFDictionaryCreateMutableCopy(nullptr, 0, static_cast<CFDictionaryRef>(saved));
    CFDictionarySetValue(with_own, CFSTR("own-key"), CFSTR("payload"));
    // Only the owner's key: the Pulp blob is missing.
    auto* only_own = CFDictionaryCreateMutableCopy(nullptr, 0, with_own);
    CFDictionaryRemoveValue(only_own, CFSTR("pulp-state-v2"));

    DirtyCapturing<OwnedRestoreEffect> loader(nullptr);
    auto* processor = g_last_effect_processor;

    for (const auto* info : {with_own, only_own}) {
        CAPTURE(info == only_own);
        processor->plugin_state = "stale";
        REQUIRE(loader.RestoreState(info) == noErr);
        CHECK(processor->plugin_state == "owned-restored");
        loader.class_info = loader.present_preset = 0;
        loader.publish_state_dirty();
        CHECK(loader.class_info == 1);
        CHECK(loader.present_preset == 1);
    }

    // An owner that refuses, and one with nothing to restore, both leave an
    // edit that was still waiting.
    processor->flag_state_dirty();
    loader.refuse_with = kAudioUnitErr_InvalidPropertyValue;
    CHECK(loader.RestoreState(with_own) == kAudioUnitErr_InvalidPropertyValue);
    CHECK(processor->state_dirty_pending());
    CHECK(loader.RestoreState(saved) == noErr);
    CHECK(processor->consume_state_dirty_flag());

    CFRelease(only_own);
    CFRelease(with_own);
    CFRelease(saved);
    g_many_owns_class_info_payload = false;
}

namespace {
// Every bundle a format adapter announced to the runtime's plug-in instance
// hooks in this process.
std::vector<std::string> g_au_announced;
void record_au_announcement(std::string_view bundle_id) noexcept {
    g_au_announced.emplace_back(bundle_id);
}
long au_announcements_of(std::string_view bundle_id) {
    return std::count(g_au_announced.begin(), g_au_announced.end(), bundle_id);
}

struct AURuntimeContextSeen {
    bool had_context = false;
    pulp::format::RuntimeContext context;
    long announced_at_define_parameters = -1;
};
AURuntimeContextSeen g_au_runtime_seen;

class AURuntimeContextProbe final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "AURuntimeContextProbe";
        d.manufacturer = "PulpTest";
        d.bundle_id = "com.pulp.test.au-runtime-context";
        d.input_buses = {{"In", 2}};
        d.output_buses = {{"Out", 2}};
        return d;
    }
    void define_parameters(pulp::state::StateStore&) override {
        g_au_runtime_seen.had_context = has_runtime_context();
        g_au_runtime_seen.context = runtime_context();
        g_au_runtime_seen.announced_at_define_parameters =
            au_announcements_of("com.pulp.test.au-runtime-context");
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
};

std::unique_ptr<pulp::format::Processor> make_au_runtime_context_probe() {
    return std::make_unique<AURuntimeContextProbe>();
}

struct ScopedAUHostEnv {
    explicit ScopedAUHostEnv(const char* bundle_id) {
        if (const char* prior = std::getenv("AU_HOST_BUNDLE_ID")) {
            had_bundle = true;
            bundle = prior;
        }
        if (const char* prior = std::getenv("AU_HOST_IDENTIFIER")) {
            had_identifier = true;
            identifier = prior;
        }
        unsetenv("AU_HOST_IDENTIFIER");
        setenv("AU_HOST_BUNDLE_ID", bundle_id, 1);
    }
    ~ScopedAUHostEnv() {
        if (had_bundle)
            setenv("AU_HOST_BUNDLE_ID", bundle.c_str(), 1);
        else
            unsetenv("AU_HOST_BUNDLE_ID");
        if (had_identifier)
            setenv("AU_HOST_IDENTIFIER", identifier.c_str(), 1);
    }
    bool had_bundle = false;
    bool had_identifier = false;
    std::string bundle;
    std::string identifier;
};

pulp::format::RuntimeContext auv3_instance_context() {
    g_au_runtime_seen = {};
    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Effect;
    desc.componentSubType = 'TstE';
    desc.componentManufacturer = 'Plup';
    NSError* error = nil;
    PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                      options:0
                                                                        error:&error];
    REQUIRE(unit != nil);
    [unit release];
    REQUIRE(g_au_runtime_seen.had_context);
    return g_au_runtime_seen.context;
}
} // namespace

TEST_CASE("AU v2 adapter publishes the runtime context before the first callback",
          "[au][auv2][runtime-context]") {
    ScopedFactoryRegistration registration(make_au_runtime_context_probe);
    g_au_runtime_seen = {};
    {
        pulp::format::au::PulpAUEffect effect(nullptr);
    }
    REQUIRE(g_au_runtime_seen.had_context);
    CHECK(g_au_runtime_seen.context.format == pulp::format::WrapperFormat::au_v2);
    CHECK(g_au_runtime_seen.context.embedding == pulp::format::Embedding::plugin);
    // The in-process host's identifier, as the process-wide detection saw it.
    CHECK(g_au_runtime_seen.context.host_reported_name == pulp::format::detected_host_identifier());
}

TEST_CASE("AU v2 effect follows the bar start from render to render in any host",
          "[au][auv2][transport][bar-start][runtime-context]") {
    ScopedFactoryRegistration registration(create_effect_processor);
    // What the processor sees in three renders, for a host with this bundle id.
    // The second bar start contradicts the first: it lies before the block that
    // came ahead of it.
    const auto rendered = [](const char* bundle_id) {
        ScopedAUHostEnv env(bundle_id);
        pulp::format::reset_host_detection_for_test();
        constexpr UInt32 kFrames = 64;
        pulp::format::au::PulpAUEffect effect(nullptr);
        effect.CreateElements();

        AUv2TransportCallbackState transport;
        transport.time_sig_numerator = 2.0f;
        transport.time_sig_denominator = 2;
        HostCallbackInfo callbacks{};
        callbacks.hostUserData = &transport;
        callbacks.beatAndTempoProc = auv2_test_beat_and_tempo;
        callbacks.musicalTimeLocationProc = auv2_test_musical_time;
        callbacks.transportStateProc = auv2_test_transport_state;
        REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_HostCallbacks, kAudioUnitScope_Global,
                                           0, &callbacks, sizeof(callbacks)) == noErr);
        // Direct construction leaves this at zero.
        const UInt32 max_frames = kFrames;
        REQUIRE(effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &max_frames,
                                           sizeof(max_frames)) == noErr);
        REQUIRE(effect.DoInitialize() == noErr);

        struct StereoBufferList {
            AudioBufferList list;
            AudioBuffer extra[1];
        };
        float samples[4][kFrames] = {};
        StereoBufferList input{}, output{};
        input.list.mNumberBuffers = output.list.mNumberBuffers = 2;
        for (UInt32 channel = 0; channel < 2; ++channel) {
            input.list.mBuffers[channel] = {1, kFrames * sizeof(float), samples[channel]};
            output.list.mBuffers[channel] = {1, kFrames * sizeof(float), samples[2 + channel]};
        }
        std::array<pulp::format::ProcessContext, 3> seen;
        for (std::size_t i = 0; i < seen.size(); ++i) {
            transport.beat = 21.0 + static_cast<double>(i * kFrames) * 120.0 / (60.0 * 48000.0);
            transport.measure_downbeat = i == 0 ? 18.0 : 20.0;
            AudioUnitRenderActionFlags flags = 0;
            REQUIRE(effect.ProcessBufferLists(flags, input.list, output.list, kFrames) == noErr);
            seen[i] = g_last_effect_processor->last_context;
        }
        effect.DoCleanup();
        return seen;
    };

    using pulp::format::TransportField;
    for (const char* host : {"com.apple.logic10", "com.cockos.reaper"}) {
        CAPTURE(host);
        const auto seen = rendered(host);
        CHECK(seen[0].has_transport(TransportField::BarStart));
        CHECK(seen[0].bar_start_beats == 18.0);
        CHECK_FALSE(seen[1].has_transport(TransportField::BarStart));
        CHECK(seen[2].has_transport(TransportField::BeatPosition));
        CHECK_FALSE(seen[2].has_transport(TransportField::BarStart));
    }
    pulp::format::reset_host_detection_for_test();
}

TEST_CASE("AU v3 adapter resolves the host per instance before the first callback",
          "[au][auv3][runtime-context]") {
    ScopedFactoryRegistration registration(make_au_runtime_context_probe);
    pulp::format::reset_host_detection_for_test();

    pulp::format::RuntimeContext first;
    {
        ScopedAUHostEnv env("com.apple.logic10");
        first = auv3_instance_context();
    }
    CHECK(first.format == pulp::format::WrapperFormat::au_v3);
    CHECK(first.embedding == pulp::format::Embedding::plugin);
    CHECK(first.host_reported_name == "com.apple.logic10");
    CHECK(first.host.type == pulp::format::HostType::LogicPro);

    // A second instance in the same process sees a different wrapper: it must
    // not inherit the first instance's answer.
    pulp::format::RuntimeContext second;
    {
        ScopedAUHostEnv env("com.cockos.reaper");
        second = auv3_instance_context();
    }
    CHECK(second.host_reported_name == "com.cockos.reaper");
    CHECK(second.host.type == pulp::format::HostType::Reaper);
    CHECK(pulp::format::host_detection_count_for_test() <= 1);
    pulp::format::reset_host_detection_for_test();
}

namespace {
struct AUInstrumentDescriptorSeen {
    int calls = 0;
    bool first_call_had_context = false;
    pulp::format::WrapperFormat first_call_format = pulp::format::WrapperFormat::none;
    long announced_at_define_parameters = -1;
};
AUInstrumentDescriptorSeen g_au_instrument_descriptor_seen;

class AUInstrumentRuntimeContextProbe final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        if (g_au_instrument_descriptor_seen.calls++ == 0) {
            g_au_instrument_descriptor_seen.first_call_had_context = has_runtime_context();
            g_au_instrument_descriptor_seen.first_call_format = runtime_context().format;
        }
        pulp::format::PluginDescriptor d;
        d.name = "AUInstrumentRuntimeContextProbe";
        d.manufacturer = "PulpTest";
        d.bundle_id = "com.pulp.test.au-instrument-runtime-context";
        d.category = pulp::format::PluginCategory::Instrument;
        d.output_buses = {{"Out", 2}};
        d.accepts_midi = true;
        return d;
    }
    void define_parameters(pulp::state::StateStore&) override {
        g_au_instrument_descriptor_seen.announced_at_define_parameters =
            au_announcements_of("com.pulp.test.au-instrument-runtime-context");
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
};

std::unique_ptr<pulp::format::Processor> make_au_instrument_runtime_context_probe() {
    return std::make_unique<AUInstrumentRuntimeContextProbe>();
}
} // namespace

TEST_CASE("AU v2 instrument publishes the runtime context before its first descriptor() call",
          "[au][auv2][runtime-context]") {
    // The base-class initializer asks the processor for its bus layout, so the
    // context must already be published when descriptor() first runs.
    ScopedFactoryRegistration registration(make_au_instrument_runtime_context_probe);
    g_au_instrument_descriptor_seen = {};
    {
        pulp::format::au::PulpAUInstrument instrument(nullptr);
    }
    REQUIRE(g_au_instrument_descriptor_seen.calls > 0);
    CHECK(g_au_instrument_descriptor_seen.first_call_had_context);
    CHECK(g_au_instrument_descriptor_seen.first_call_format == pulp::format::WrapperFormat::au_v2);
}

TEST_CASE("AU v2 effect announces the plug-in's bundle once, before define_parameters()",
          "[au][auv2][instance-hook]") {
    REQUIRE(pulp::runtime::add_plugin_instance_hook(&record_au_announcement));
    ScopedFactoryRegistration registration(make_au_runtime_context_probe);
    g_au_announced.clear();
    g_au_runtime_seen = {};
    {
        pulp::format::au::PulpAUEffect effect(nullptr);
    }
    CHECK(g_au_runtime_seen.announced_at_define_parameters == 1);
    CHECK(au_announcements_of("com.pulp.test.au-runtime-context") == 1);
}

TEST_CASE("AU v3 adapter announces the plug-in's bundle once, before define_parameters()",
          "[au][auv3][instance-hook]") {
    REQUIRE(pulp::runtime::add_plugin_instance_hook(&record_au_announcement));
    ScopedFactoryRegistration registration(make_au_runtime_context_probe);
    g_au_announced.clear();
    (void)auv3_instance_context();
    CHECK(g_au_runtime_seen.announced_at_define_parameters == 1);
    CHECK(au_announcements_of("com.pulp.test.au-runtime-context") == 1);
}

TEST_CASE("AU v2 instrument announces the plug-in's bundle once, before define_parameters()",
          "[au][auv2][instance-hook]") {
    REQUIRE(pulp::runtime::add_plugin_instance_hook(&record_au_announcement));
    ScopedFactoryRegistration registration(make_au_instrument_runtime_context_probe);
    g_au_announced.clear();
    g_au_instrument_descriptor_seen = {};
    {
        pulp::format::au::PulpAUInstrument instrument(nullptr);
    }
    CHECK(g_au_instrument_descriptor_seen.announced_at_define_parameters == 1);
    CHECK(au_announcements_of("com.pulp.test.au-instrument-runtime-context") == 1);
}

// ── flag_state_dirty() reaching the host ───────────────────────────────────

namespace {

template <typename Adapter>
void require_au_v2_dirty_notices(pulp::format::ProcessorFactory factory) {
    ScopedFactoryRegistration registration(factory);
    g_au_flag_dirty_on_restore = false;
    DirtyCapturing<Adapter> au(nullptr);
    pulp::format::Processor* processor = nullptr;
    pulp::state::StateStore* store = nullptr;
    pulp::format::au::PulpEditorContext context{};
    if (au.GetProperty(pulp::format::au::kPulpEditorContextProperty, kAudioUnitScope_Global, 0,
                       &context) == noErr) {
        processor = static_cast<pulp::format::Processor*>(context.processor);
        store = static_cast<pulp::state::StateStore*>(context.store);
    }
    REQUIRE(processor != nullptr);
    REQUIRE(store != nullptr);
    au.class_info = au.present_preset = 0;

    au.publish_state_dirty();
    CHECK(au.class_info == 0);

    // Several raises, no editor, one notice of each, delivered by the poll.
    processor->flag_state_dirty();
    processor->flag_state_dirty();
    REQUIRE(run_main_loop_until([&] { return au.present_preset > 0; }));
    au.publish_state_dirty();
    CHECK(au.class_info == 1);
    CHECK(au.present_preset == 1);

    // Held while an automation gesture is open.
    store->begin_gesture(1);
    processor->flag_state_dirty();
    au.publish_state_dirty();
    CHECK(au.present_preset == 1);
    store->end_gesture(1);
    au.publish_state_dirty();
    CHECK(au.present_preset == 2);

    // A gesture that never ends, as when the host closes the editor mid-drag,
    // delays each notice and silences none.
    constexpr int kHeld = pulp::format::detail::StateDirtyWatch::kMaxHeldTakes;
    store->begin_gesture(1);
    // The wait starts with the change, not with the gesture.
    for (int i = 0; i < 2 * kHeld; ++i)
        au.publish_state_dirty();
    for (int stuck = 3; stuck <= 4; ++stuck) {
        processor->flag_state_dirty();
        for (int i = 0; i < kHeld; ++i)
            au.publish_state_dirty();
        CHECK(au.present_preset == stuck - 1);
        au.publish_state_dirty();
        CHECK(au.present_preset == stuck);
    }
    // Its late end reports nothing twice, and the next wait is a full one.
    store->end_gesture(1);
    au.publish_state_dirty();
    CHECK(au.present_preset == 4);
    store->begin_gesture(1);
    processor->flag_state_dirty();
    for (int i = 0; i < kHeld; ++i)
        au.publish_state_dirty();
    CHECK(au.present_preset == 4);
    store->end_gesture(1);
    au.publish_state_dirty();
    au.publish_state_dirty();
    CHECK(au.present_preset == 5);
    CHECK(au.class_info == 5);

    // A load leaves the flag alone: whatever is raised before it, inside it or
    // on another thread meanwhile is reported after it, once.
    CFPropertyListRef saved = nullptr;
    REQUIRE(au.SaveState(&saved) == noErr);
    enum class Raised { never, before, inside, elsewhere };
    for (const auto raised : {Raised::never, Raised::before, Raised::inside, Raised::elsewhere}) {
        CAPTURE(static_cast<int>(raised));
        REQUIRE_FALSE(processor->state_dirty_pending());
        if (raised == Raised::before)
            processor->flag_state_dirty();
        g_au_flag_dirty_on_restore = raised == Raised::inside;
        g_au_edit_during_restore = raised == Raised::elsewhere;
        REQUIRE(au.RestoreState(saved) == noErr);
        g_au_flag_dirty_on_restore = false;
        g_au_edit_during_restore = false;
        // AUBase::RestoreState announces PresentPreset itself; count only what
        // follows the load.
        au.class_info = au.present_preset = 0;
        au.publish_state_dirty();
        au.publish_state_dirty();
        const int expected = raised == Raised::never ? 0 : 1;
        CHECK(au.class_info == expected);
        CHECK(au.present_preset == expected);
    }
    CFRelease(saved);
    au.class_info = au.present_preset = 0;

    // And the next edit is still reported.
    processor->flag_state_dirty();
    au.publish_state_dirty();
    CHECK(au.present_preset == 1);
}

} // namespace

TEST_CASE("AU v2 effect tells the host about non-parameter state changes",
          "[au][auv2][state-dirty]") {
    require_au_v2_dirty_notices<pulp::format::au::PulpAUEffect>(create_effect_processor);
}

TEST_CASE("AU v2 instrument tells the host about non-parameter state changes",
          "[au][auv2][state-dirty]") {
    require_au_v2_dirty_notices<pulp::format::au::PulpAUInstrument>(create_instrument_processor);
}

TEST_CASE("AU v2 MIDI processor tells the host about non-parameter state changes",
          "[au][auv2][state-dirty]") {
    require_au_v2_dirty_notices<pulp::format::au::PulpAUMidiProcessor>(create_instrument_processor);
}

namespace {

template <typename Adapter>
void require_au_v2_teardown_silent(pulp::format::ProcessorFactory factory,
                                   pulp::format::Processor* (*last)()) {
    ScopedFactoryRegistration registration(factory);
    static int notices = 0;
    struct Counting : Adapter {
        using Adapter::Adapter;
        void PropertyChanged(AudioUnitPropertyID id, AudioUnitScope, AudioUnitElement) override {
            if (id == kAudioUnitProperty_PresentPreset || id == kAudioUnitProperty_ClassInfo)
                ++notices;
        }
    };
    auto au = std::make_unique<Counting>(nullptr);
    notices = 0;
    last()->flag_state_dirty();
    g_au_flag_dirty_on_teardown = true;
    au->Cleanup();
    notices = 0;
    au.reset();
    run_main_loop_for(std::chrono::milliseconds(350));
    g_au_flag_dirty_on_teardown = false;
    CHECK(notices == 0);
}

pulp::format::Processor* last_effect() {
    return g_last_effect_processor;
}
pulp::format::Processor* last_instrument() {
    return g_last_instrument_processor;
}

} // namespace

TEST_CASE("AU v2 effect raising a state change during teardown notifies nobody",
          "[au][auv2][state-dirty]") {
    require_au_v2_teardown_silent<pulp::format::au::PulpAUEffect>(create_effect_processor,
                                                                  last_effect);
}

TEST_CASE("AU v2 instrument raising a state change during teardown notifies nobody",
          "[au][auv2][state-dirty]") {
    require_au_v2_teardown_silent<pulp::format::au::PulpAUInstrument>(create_instrument_processor,
                                                                      last_instrument);
}

TEST_CASE("AU v2 MIDI processor raising a state change during teardown notifies nobody",
          "[au][auv2][state-dirty]") {
    require_au_v2_teardown_silent<pulp::format::au::PulpAUMidiProcessor>(
        create_instrument_processor, last_instrument);
}

namespace {

// Disposes of a unit the way AUSDK's Close does, on a worker, while the main
// thread runs its loop with a change waiting to be reported.
template <typename Adapter>
void require_au_v2_off_main_disposal_silent(pulp::format::ProcessorFactory factory,
                                            pulp::format::Processor* (*last)()) {
    ScopedFactoryRegistration registration(factory);
    static std::atomic<bool> disposing{false};
    static std::atomic<int> before{0};
    static std::atomic<int> late{0};
    static std::atomic<bool> still_waiting{false};
    static pulp::format::Processor* (*last_processor)() = nullptr;
    last_processor = last;
    still_waiting = false;
    struct Watched : Adapter {
        using Adapter::Adapter;
        // A notice sent before the check stops is on time.
        void PreDestructor() override {
            Adapter::PreDestructor();
            // Something for a check that had not stopped to find.
            last_processor()->flag_state_dirty();
            disposing = true;
        }
        void Cleanup() override {
            // Long enough for several polls to come due on the main thread.
            if (disposing) {
                std::this_thread::sleep_for(std::chrono::milliseconds(350));
                still_waiting = last_processor()->state_dirty_pending();
            }
            Adapter::Cleanup();
        }
        void PropertyChanged(AudioUnitPropertyID id, AudioUnitScope, AudioUnitElement) override {
            if (id == kAudioUnitProperty_PresentPreset || id == kAudioUnitProperty_ClassInfo)
                ++(disposing ? late : before);
        }
    };
    disposing = false;
    late = 0;
    auto au = std::make_unique<Watched>(nullptr);
    au->DoPostConstructor();
    REQUIRE(au->DoInitialize() == noErr);

    // Cleaning up and initializing again is not disposal: edits still arrive.
    au->DoCleanup();
    before = 0;
    last()->flag_state_dirty();
    REQUIRE(run_main_loop_until([] { return before > 0; }));
    REQUIRE(au->DoInitialize() == noErr);
    before = 0;
    last()->flag_state_dirty();
    REQUIRE(run_main_loop_until([] { return before > 0; }));

    std::atomic<bool> done{false};
    std::thread worker([&] {
        au->DoPreDestructor();
        au.reset();
        done = true;
    });
    const bool finished = run_main_loop_until([&] { return done.load(); });
    worker.join();
    CHECK(finished);
    CHECK(still_waiting);
    CHECK(late == 0);
    disposing = false;
}

} // namespace

TEST_CASE("AU v2 effect disposed off the main thread stops its state check first",
          "[au][auv2][state-dirty]") {
    require_au_v2_off_main_disposal_silent<pulp::format::au::PulpAUEffect>(create_effect_processor,
                                                                           last_effect);
}

TEST_CASE("AU v2 instrument disposed off the main thread stops its state check first",
          "[au][auv2][state-dirty]") {
    require_au_v2_off_main_disposal_silent<pulp::format::au::PulpAUInstrument>(
        create_instrument_processor, last_instrument);
}

TEST_CASE("AU v2 MIDI processor disposed off the main thread stops its state check first",
          "[au][auv2][state-dirty]") {
    require_au_v2_off_main_disposal_silent<pulp::format::au::PulpAUMidiProcessor>(
        create_instrument_processor, last_instrument);
}

@interface PulpDirtyObserver : NSObject {
  @public
    int changes;
}
@end
@implementation PulpDirtyObserver
- (void)observeValueForKeyPath:(NSString*)keyPath
                      ofObject:(id)object
                        change:(NSDictionary*)change
                       context:(void*)context {
    ++changes;
}
@end

// Counts the notices the unit itself posts, so none can go unheard during
// -dealloc, when a KVO observer would have to be gone already.
static int g_au_v3_document_notices = 0;
@interface PulpNoticeCountingAudioUnit : PulpAudioUnit
@end
@implementation PulpNoticeCountingAudioUnit
- (void)willChangeValueForKey:(NSString*)key {
    if ([key isEqualToString:@"fullStateForDocument"])
        ++g_au_v3_document_notices;
    [super willChangeValueForKey:key];
}
@end

TEST_CASE("AU v3 raising a state change during teardown notifies nobody",
          "[au][auv3][state-dirty]") {
    ScopedFactoryRegistration registration(create_effect_processor);
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';
        NSError* error = nil;
        PulpAudioUnit* unit =
            [[PulpNoticeCountingAudioUnit alloc] initWithComponentDescription:desc
                                                                      options:0
                                                                        error:&error];
        REQUIRE(unit != nil);
        auto* processor = g_last_effect_processor;

        // The counter hears a live unit.
        g_au_v3_document_notices = 0;
        processor->flag_state_dirty();
        REQUIRE(run_main_loop_until([] { return g_au_v3_document_notices > 0; }));

        // A change still waiting, then more raised by release() and the
        // processor's destructor.
        processor->flag_state_dirty();
        g_au_v3_document_notices = 0;
        g_au_flag_dirty_on_teardown = true;
        [unit deallocateRenderResources];
        [unit release];
        run_main_loop_for(std::chrono::milliseconds(350));
        g_au_flag_dirty_on_teardown = false;
        CHECK(g_au_v3_document_notices == 0);
    }
}

TEST_CASE("AU v3 tells the host about non-parameter state changes", "[au][auv3][state-dirty]") {
    ScopedFactoryRegistration registration(create_effect_processor);
    g_au_flag_dirty_on_restore = false;
    @autoreleasepool {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Effect;
        desc.componentSubType = 'TstE';
        desc.componentManufacturer = 'Plup';
        NSError* error = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                          options:0
                                                                            error:&error];
        REQUIRE(unit != nil);
        auto* processor = g_last_effect_processor;
        PulpDirtyObserver* document = [[PulpDirtyObserver alloc] init];
        PulpDirtyObserver* preset = [[PulpDirtyObserver alloc] init];
        [unit addObserver:document forKeyPath:@"fullStateForDocument" options:0 context:nullptr];
        [unit addObserver:preset forKeyPath:@"currentPreset" options:0 context:nullptr];

        [unit pulpPublishStateDirty];
        CHECK(document->changes == 0);

        processor->flag_state_dirty();
        processor->flag_state_dirty();
        REQUIRE(run_main_loop_until([&] { return document->changes > 0; }));
        [unit pulpPublishStateDirty];
        CHECK(document->changes == 1);
        CHECK(preset->changes == 1);

        [unit pulpStore]->begin_gesture(1);
        processor->flag_state_dirty();
        [unit pulpPublishStateDirty];
        CHECK(document->changes == 1);
        [unit pulpStore]->end_gesture(1);
        [unit pulpPublishStateDirty];
        CHECK(document->changes == 2);

        // A gesture that never ends delays the notice and does not silence it.
        [unit pulpStore]->begin_gesture(1);
        processor->flag_state_dirty();
        for (int i = 0; i < pulp::format::detail::StateDirtyWatch::kMaxHeldTakes; ++i)
            [unit pulpPublishStateDirty];
        CHECK(document->changes == 2);
        [unit pulpPublishStateDirty];
        CHECK(document->changes == 3);
        [unit pulpStore]->end_gesture(1);
        [unit pulpPublishStateDirty];
        CHECK(document->changes == 3);

        NSDictionary<NSString*, id>* saved = [unit fullState];
        // An AUv3 dictionary from another producer carries no Pulp payload;
        // that must not consume an unrelated dirty edge.
        processor->flag_state_dirty();
        [unit setFullState:@{}];
        CHECK(processor->state_dirty_pending());
        processor->consume_state_dirty_flag();

        // A load that carries one leaves the flag alone too.
        for (const bool raised : {false, true}) {
            CAPTURE(raised);
            if (raised)
                processor->flag_state_dirty();
            [unit setFullState:saved];
            CHECK(processor->state_dirty_pending() == raised);
            const int after_load = document->changes; // setFullState: itself notifies
            [unit pulpPublishStateDirty];
            CHECK(document->changes == after_load + (raised ? 1 : 0));
        }
        g_au_flag_dirty_on_restore = true;
        [unit setFullState:saved];
        g_au_flag_dirty_on_restore = false;
        CHECK(processor->consume_state_dirty_flag());
        g_au_edit_during_restore = true;
        [unit setFullState:saved];
        g_au_edit_during_restore = false;
        CHECK(processor->consume_state_dirty_flag());

        [unit removeObserver:document forKeyPath:@"fullStateForDocument"];
        [unit removeObserver:preset forKeyPath:@"currentPreset"];
        [unit release];
        [document release];
        [preset release];
    }
}

namespace {
template <typename Unit> void check_state_keeper_legacy_key() {
    pulp::state::StateStore store;
    pulp::test::StateKeeperProcessor source;
    source.set_state_store(&store);
    source.define_parameters(store);
    source.work = "song";
    const auto legacy = pulp::format::plugin_state_io::serialize(store, source);

    pulp::test::StateKeeperAuHost<Unit> host;
    host.processor->refused = "song";
    REQUIRE(host.load(legacy) != noErr);
    CHECK(host.save() == legacy);
    CHECK(CFEqual(host.key, CFSTR("pulp-state")));
}
} // namespace

TEST_CASE("AU v2 effect state keeps saved work through a failed save and a refused load",
          "[au][auv2][state][state-keeper]") {
    ScopedFactoryRegistration registration(pulp::test::create_state_keeper_processor);
    using Host = pulp::test::StateKeeperAuHost<pulp::format::au::PulpAUEffect>;
    pulp::test::check_state_keeper([] { return std::make_unique<Host>(); });
}

TEST_CASE("AU v2 gives a refused state back under the key it came from",
          "[au][auv2][state][state-keeper]") {
    ScopedFactoryRegistration registration(pulp::test::create_state_keeper_processor);
    check_state_keeper_legacy_key<pulp::format::au::PulpAUEffect>();
}

TEST_CASE("AU v2 instrument state keeps saved work through a failed save and a refused load",
          "[au][auv2][state][state-keeper]") {
    pulp::test::StateKeeperProcessor::category = pulp::format::PluginCategory::Instrument;
    struct Reset {
        ~Reset() {
            pulp::test::StateKeeperProcessor::category = pulp::format::PluginCategory::Effect;
        }
    } reset;
    ScopedFactoryRegistration registration(pulp::test::create_state_keeper_processor);
    using Host = pulp::test::StateKeeperAuHost<pulp::format::au::PulpAUInstrument>;
    pulp::test::check_state_keeper([] { return std::make_unique<Host>(); });
}

TEST_CASE("AU v3 state keeps saved work through a failed save and a refused load",
          "[au][auv3][state][state-keeper]") {
    ScopedFactoryRegistration registration(pulp::test::create_state_keeper_processor);
    struct Host {
        PulpAudioUnit* unit = create();
        pulp::test::StateKeeperProcessor* processor = pulp::test::StateKeeperProcessor::last;
        static PulpAudioUnit* create() {
            AudioComponentDescription desc{};
            desc.componentType = kAudioUnitType_Effect;
            desc.componentSubType = 'TstE';
            desc.componentManufacturer = 'Plup';
            NSError* error = nil;
            PulpAudioUnit* made = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                              options:0
                                                                                error:&error];
            REQUIRE(made != nil);
            return made;
        }
        ~Host() {
            [unit release];
        }
        std::vector<uint8_t> save() {
            @autoreleasepool {
                NSDictionary* state = [unit fullState];
                if (state == nil)
                    return {};
                // A state without Pulp's bytes would pass for a complete one.
                NSData* data = state[@"pulpState"];
                REQUIRE(data.length > 0);
                const auto* begin = static_cast<const uint8_t*>(data.bytes);
                return {begin, begin + data.length};
            }
        }
        void load(const std::vector<uint8_t>& bytes) {
            @autoreleasepool {
                PulpAudioUnit* other = create();
                NSMutableDictionary* info = [[[other fullState] mutableCopy] autorelease];
                [other release];
                info[@"pulpState"] = [NSData dataWithBytes:bytes.data() length:bytes.size()];
                [unit setFullState:info];
            }
        }
        void tell_host() {
            [unit pulpPublishStateDirty];
        }
        void play() {
            @autoreleasepool {
                constexpr UInt32 kFrames = 64;
                unit.maximumFramesToRender = kFrames;
                REQUIRE([unit allocateRenderResourcesAndReturnError:nil]);
                float rendered[2][kFrames] = {};
                struct StereoBufferList {
                    AudioBufferList list;
                    AudioBuffer extra[1];
                } output{};
                output.list.mNumberBuffers = 2;
                for (int c = 0; c < 2; ++c)
                    output.list.mBuffers[c] = {1, sizeof(rendered[c]), rendered[c]};
                AudioUnitRenderActionFlags flags = 0;
                AudioTimeStamp timestamp{};
                timestamp.mFlags = kAudioTimeStampSampleTimeValid;
                AUInternalRenderBlock block = [unit internalRenderBlock];
                REQUIRE(block(&flags, &timestamp, kFrames, 0, &output.list, nil, nil) == noErr);
                [unit deallocateRenderResources];
            }
        }
    };
    pulp::test::check_state_keeper([] { return std::make_unique<Host>(); });
}

TEST_CASE("AU v3 keeps Apple's parameters when a new instance refuses Pulp's bytes",
          "[au][auv3][state][state-keeper]") {
    ScopedFactoryRegistration registration(pulp::test::create_state_keeper_processor);
    @autoreleasepool {
        const auto make = [] {
            AudioComponentDescription desc{};
            desc.componentType = kAudioUnitType_Effect;
            desc.componentSubType = 'TstE';
            desc.componentManufacturer = 'Plup';
            PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:desc
                                                                              options:0
                                                                                error:nil];
            REQUIRE(unit != nil);
            return [unit autorelease];
        };
        PulpAudioUnit* source = make();
        pulp::test::StateKeeperProcessor::last->set_amount(3.0f);
        NSMutableDictionary* song = [[[source fullState] mutableCopy] autorelease];
        NSData* damaged = [NSData dataWithBytes:"PLSTdamaged" length:11];
        song[@"pulpState"] = damaged;

        PulpAudioUnit* fresh = make();
        auto* processor = pulp::test::StateKeeperProcessor::last;
        [fresh setFullState:song];
        CHECK(processor->amount() == 3.0f);
        NSDictionary* saved = [fresh fullState];
        CHECK([saved[@"pulpState"] isEqualToData:damaged]);

        // Both parts are still there in the song saved after that.
        PulpAudioUnit* later = make();
        processor = pulp::test::StateKeeperProcessor::last;
        [later setFullState:saved];
        CHECK(processor->amount() == 3.0f);

        PulpAudioUnit* used = make();
        processor = pulp::test::StateKeeperProcessor::last;
        processor->set_amount(7.0f);
        [used setFullState:song];
        CHECK(processor->amount() == 7.0f);
    }
}
