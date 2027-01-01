// Processor and descriptor default-contract coverage.
//
// These are pure format-layer unit tests: no plugin SDK, audio device, UI
// host, or external service required. The cases pin the small defaults that
// format adapters rely on when a plugin author does not override a hook.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "harness/rt_allocation_probe.hpp"

#include <pulp/format/ara.hpp>
#include <pulp/format/param_processing.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/dataplane/value_channel_set.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>
// The create_view() and on_view_* hooks exist under those names only where the
// format layer is built with Pulp's view (PULP_FORMAT_LEGACY_VIEW=1).
#if PULP_FORMAT_LEGACY_VIEW
#include <pulp/view/view.hpp>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace pulp::format;
using Catch::Matchers::WithinAbs;

namespace {

class PlainProcessor : public Processor {
public:
    PluginDescriptor descriptor() const override { return descriptor_; }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const PrepareContext& context) override {
        last_prepare = context;
        ++prepare_calls;
    }
    void process(pulp::audio::BufferView<float>&,
                 const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const ProcessContext& context) override {
        last_process = context;
        ++process_calls;
    }

    PluginDescriptor descriptor_;
    PrepareContext last_prepare{};
    ProcessContext last_process{};
    int prepare_calls = 0;
    int process_calls = 0;
};

class MultiOutputInstrumentProcessor : public PlainProcessor {
public:
    using PlainProcessor::process;

    PluginDescriptor descriptor() const override {
        PluginDescriptor d;
        d.category = PluginCategory::Instrument;
        d.accepts_midi = true;
        d.input_buses.clear();
        d.output_buses = {
            {"Main 5.1 Out", 6, false},
            {"Cue Out", 2, true},
            {"Stem Out", 2, true},
        };
        return d;
    }

    void process(ProcessBuffers& audio,
                 pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const ProcessContext&) override {
        ++process_buffer_calls;
        saw_no_inputs = audio.inputs.empty() && audio.main_input() == nullptr;
        saw_layout_ok = audio.layouts_match_descriptors();
        saw_storage_ok = audio.active_buses_have_storage();

        if (auto* main = audio.main_output()) {
            for (std::size_t c = 0; c < main->num_channels(); ++c) {
                float* dst = main->channel_ptr(c);
                for (std::size_t i = 0; i < main->num_samples(); ++i) {
                    dst[i] = 10.0f + static_cast<float>(c);
                }
            }
        }

        if (auto* cue = audio.outputs.find_by_name("Cue Out");
            cue && cue->active()) {
            for (std::size_t c = 0; c < cue->buffer.num_channels(); ++c) {
                float* dst = cue->buffer.channel_ptr(c);
                for (std::size_t i = 0; i < cue->buffer.num_samples(); ++i) {
                    dst[i] = 20.0f + static_cast<float>(c);
                }
            }
        }
    }

    int process_buffer_calls = 0;
    bool saw_no_inputs = false;
    bool saw_layout_ok = false;
    bool saw_storage_ok = false;
};

class CustomEditorSizeProcessor : public PlainProcessor {
public:
    std::pair<uint32_t, uint32_t> editor_size() const override {
        return {1024, 640};
    }
};

class CustomViewSizeProcessor : public PlainProcessor {
public:
    ViewSize view_size() const override {
        return {
            .preferred_width = 960,
            .preferred_height = 540,
            .min_width = 480,
            .min_height = 270,
            .max_width = 1920,
            .max_height = 1080,
            .aspect_ratio = 16.0 / 9.0,
        };
    }
};

class EditorlessProcessor : public PlainProcessor {
public:
    bool has_editor() const override { return false; }
};

class ResourceReportingProcessor : public PlainProcessor {
public:
    PrepareResourceUsage estimate_prepare_resources(
        const PrepareContext& context) const override {
        return {
            .persistent_bytes = persistent_bytes,
            .block_scratch_bytes = block_scratch_bytes,
            .block_size = context.max_buffer_size,
            .input_channels = context.input_channels,
            .output_channels = context.output_channels,
            .parameter_events = parameter_events,
            .midi_events = midi_events,
            .voices = voices,
        };
    }

    std::size_t persistent_bytes = 0;
    std::size_t block_scratch_bytes = 0;
    int parameter_events = 0;
    int midi_events = 0;
    int voices = 0;
};

class MemoryPressureReportingProcessor : public PlainProcessor {
public:
    void prepare(const PrepareContext&) override { prepared = true; }

    PrepareResourceUsage estimate_prepare_resources(
        const PrepareContext& context) const override {
        return {
            .persistent_bytes = prepared_core_bytes + advisory_cache_bytes +
                                critical_cache_bytes,
            .block_scratch_bytes = block_scratch_bytes,
            .block_size = context.max_buffer_size,
            .input_channels = context.input_channels,
            .output_channels = context.output_channels,
            .parameter_events = parameter_events,
            .midi_events = midi_events,
            .voices = voices,
        };
    }

    void on_memory_pressure(MemoryPressure level) override {
        ++memory_pressure_calls;
        last_pressure = level;
        advisory_cache_bytes = 0;
        if (level == MemoryPressure::Critical) {
            critical_cache_bytes = 0;
        }
    }

    std::size_t prepared_core_bytes = 0;
    std::size_t advisory_cache_bytes = 0;
    std::size_t critical_cache_bytes = 0;
    std::size_t block_scratch_bytes = 0;
    int parameter_events = 0;
    int midi_events = 0;
    int voices = 0;
    int memory_pressure_calls = 0;
    MemoryPressure last_pressure = MemoryPressure::Advisory;
    bool prepared = false;
};

} // namespace

TEST_CASE("PluginDescriptor defaults to conservative stereo effect metadata",
          "[format][processor-defaults]") {
    PluginDescriptor d;

    REQUIRE(d.category == PluginCategory::Effect);
    REQUIRE(d.input_buses.size() == 1);
    REQUIRE(d.output_buses.size() == 1);
    REQUIRE(d.input_buses[0].name == "Main In");
    REQUIRE(d.output_buses[0].name == "Main Out");
    REQUIRE(d.default_input_channels() == 2);
    REQUIRE(d.default_output_channels() == 2);
    REQUIRE_FALSE(d.input_buses[0].optional);
    REQUIRE_FALSE(d.output_buses[0].optional);
    REQUIRE_FALSE(d.accepts_midi);
    REQUIRE_FALSE(d.produces_midi);
    REQUIRE_FALSE(d.supports_mpe);
    REQUIRE_FALSE(d.supports_ump);
    REQUIRE_FALSE(d.node_capabilities.supports_mpe);
    REQUIRE_FALSE(d.node_capabilities.supports_ump);
    REQUIRE_FALSE(d.effective_capabilities().supports_mpe);
    REQUIRE_FALSE(d.effective_capabilities().supports_ump);
    REQUIRE_FALSE(d.ios_requires_background_audio);
    REQUIRE(d.tail_samples == 0);
}

TEST_CASE("Node ABI version is visible through Processor surface",
          "[format][processor-defaults][node-abi]") {
    REQUIRE(pulp::PULP_NODE_ABI_VERSION == 1);
    REQUIRE(pulp::pulp_node_abi_version() == pulp::PULP_NODE_ABI_VERSION);
}

TEST_CASE("PluginDescriptor bus helpers return zero when main buses are absent",
          "[format][processor-defaults][buses]") {
    PluginDescriptor d;
    d.input_buses.clear();
    d.output_buses.clear();

    REQUIRE(d.default_input_channels() == 0);
    REQUIRE(d.default_output_channels() == 0);
}

TEST_CASE("PluginDescriptor bus helpers read only the first bus",
          "[format][processor-defaults][buses]") {
    PluginDescriptor d;
    d.input_buses = {
        {"Main In", 1, false},
        {"Sidechain", 2, true},
        {"Aux In", 8, true},
    };
    d.output_buses = {
        {"Main Out", 6, false},
        {"Monitor", 2, true},
    };

    REQUIRE(d.default_input_channels() == 1);
    REQUIRE(d.default_output_channels() == 6);
    REQUIRE(d.input_buses[1].optional);
    REQUIRE(d.output_buses[1].optional);
}

TEST_CASE("ProcessBuffers treats inactive buses as disconnected",
          "[format][processor-defaults][process-buffers]") {
    std::array<ProcessBusBufferView<const float>, 2> inputs{{
        {
            .info = {
                .name = "Main In",
                .index = 0,
                .direction = BusDirection::Input,
                .role = BusRole::Main,
                .declared_channels = 2,
                .optional = false,
                .active = false,
            },
            .buffer = {},
        },
        {
            .info = {
                .name = "Sidechain",
                .index = 1,
                .direction = BusDirection::Input,
                .role = BusRole::Sidechain,
                .declared_channels = 1,
                .optional = true,
                .active = false,
            },
            .buffer = {},
        },
    }};

    std::array<ProcessBusBufferView<float>, 1> outputs{{
        {
            .info = {
                .name = "Main Out",
                .index = 0,
                .direction = BusDirection::Output,
                .role = BusRole::Main,
                .declared_channels = 2,
                .optional = false,
                .active = false,
            },
            .buffer = {},
        },
    }};

    ProcessBuffers buffers{
        ProcessBusBufferSet<const float>{std::span(inputs)},
        ProcessBusBufferSet<float>{std::span(outputs)},
    };

    REQUIRE(buffers.inputs.size() == 2);
    REQUIRE(buffers.inputs.count(BusRole::Sidechain) == 1);
    REQUIRE(buffers.inputs.active_count() == 0);
    REQUIRE(buffers.outputs.active_count() == 0);
    REQUIRE(buffers.main_input() == nullptr);
    REQUIRE(buffers.sidechain_input() == nullptr);
    REQUIRE(buffers.main_output() == nullptr);
    REQUIRE(buffers.layouts_match_descriptors());
    REQUIRE(buffers.active_buses_have_storage());
}

TEST_CASE("ProcessBuffers rejects active null channel pointers",
          "[format][processor-defaults][process-buffers]") {
    std::array<float, 4> left{};
    const float* active_input_channels[] = {left.data(), nullptr};

    ProcessBusBufferView<const float> active_input{
        .info = {
            .name = "Main In",
            .index = 0,
            .direction = BusDirection::Input,
            .role = BusRole::Main,
            .declared_channels = 2,
            .optional = false,
            .active = true,
        },
        .buffer = pulp::audio::BufferView<const float>(
            active_input_channels, 2, left.size()),
    };

    REQUIRE(active_input.matches_declared_layout());
    REQUIRE_FALSE(active_input.has_channel_storage());

    std::array<ProcessBusBufferView<const float>, 1> inputs{{active_input}};
    std::array<ProcessBusBufferView<float>, 0> outputs{};
    ProcessBuffers buffers{
        ProcessBusBufferSet<const float>{std::span(inputs)},
        ProcessBusBufferSet<float>{std::span(outputs)},
    };

    REQUIRE(buffers.main_input() != nullptr);
    REQUIRE(buffers.layouts_match_descriptors());
    REQUIRE_FALSE(buffers.active_buses_have_storage());
}

TEST_CASE("ProcessBuffers requires inactive buses to carry empty views",
          "[format][processor-defaults][process-buffers]") {
    std::array<float, 4> sidechain{};
    const float* sidechain_channels[] = {sidechain.data()};

    ProcessBusBufferView<const float> inactive_sidechain_with_storage{
        .info = {
            .name = "Sidechain",
            .index = 1,
            .direction = BusDirection::Input,
            .role = BusRole::Sidechain,
            .declared_channels = 1,
            .optional = true,
            .active = false,
        },
        .buffer = pulp::audio::BufferView<const float>(
            sidechain_channels, 1, sidechain.size()),
    };

    REQUIRE_FALSE(inactive_sidechain_with_storage.matches_declared_layout());
    REQUIRE(inactive_sidechain_with_storage.has_channel_storage());

    std::array<ProcessBusBufferView<const float>, 1> inputs{{
        inactive_sidechain_with_storage,
    }};
    std::array<ProcessBusBufferView<float>, 0> outputs{};
    ProcessBuffers buffers{
        ProcessBusBufferSet<const float>{std::span(inputs)},
        ProcessBusBufferSet<float>{std::span(outputs)},
    };

    REQUIRE(buffers.sidechain_input() == nullptr);
    REQUIRE_FALSE(buffers.layouts_match_descriptors());
    REQUIRE(buffers.active_buses_have_storage());
}

TEST_CASE("ProcessBuffers models surround instruments with auxiliary outputs",
          "[format][processor-defaults][process-buffers][instrument][multi-output]") {
    std::array<float, 8> main_front_left{};
    std::array<float, 8> main_front_right{};
    std::array<float, 8> main_center{};
    std::array<float, 8> main_lfe{};
    std::array<float, 8> main_surround_left{};
    std::array<float, 8> main_surround_right{};
    std::array<float, 8> cue_left{};
    std::array<float, 8> cue_right{};
    float* main_channels[] = {
        main_front_left.data(),
        main_front_right.data(),
        main_center.data(),
        main_lfe.data(),
        main_surround_left.data(),
        main_surround_right.data(),
    };
    float* cue_channels[] = {cue_left.data(), cue_right.data()};

    std::array<ProcessBusBufferView<const float>, 0> inputs{};
    std::array<ProcessBusBufferView<float>, 3> outputs{{
        {
            .info = {
                .name = "Main 5.1 Out",
                .index = 0,
                .direction = BusDirection::Output,
                .role = BusRole::Main,
                .declared_channels = 6,
                .optional = false,
                .active = true,
            },
            .buffer = pulp::audio::BufferView<float>(
                main_channels, 6, main_front_left.size()),
        },
        {
            .info = {
                .name = "Cue Out",
                .index = 1,
                .direction = BusDirection::Output,
                .role = BusRole::Aux,
                .declared_channels = 2,
                .optional = true,
                .active = true,
            },
            .buffer = pulp::audio::BufferView<float>(
                cue_channels, 2, cue_left.size()),
        },
        {
            .info = {
                .name = "Stem Out",
                .index = 2,
                .direction = BusDirection::Output,
                .role = BusRole::Aux,
                .declared_channels = 2,
                .optional = true,
                .active = false,
            },
            .buffer = {},
        },
    }};

    ProcessBuffers buffers{
        ProcessBusBufferSet<const float>{std::span(inputs)},
        ProcessBusBufferSet<float>{std::span(outputs)},
    };

    REQUIRE(buffers.inputs.empty());
    REQUIRE(buffers.main_input() == nullptr);
    REQUIRE(buffers.sidechain_input() == nullptr);
    REQUIRE(buffers.outputs.size() == 3);
    REQUIRE(buffers.outputs.count(BusRole::Main) == 1);
    REQUIRE(buffers.outputs.count(BusRole::Aux) == 2);
    REQUIRE(buffers.outputs.active_count(BusRole::Aux) == 1);
    REQUIRE(buffers.main_output() == &outputs[0].buffer);
    REQUIRE(buffers.main_output()->num_channels() == 6);
    REQUIRE(buffers.outputs.find(BusRole::Aux, 0) == &outputs[1]);
    REQUIRE(buffers.outputs.find(BusRole::Aux, 1) == &outputs[2]);
    REQUIRE(buffers.outputs.find_by_name("Cue Out") == &outputs[1]);
    REQUIRE(buffers.outputs.find_by_index(2) == &outputs[2]);
    REQUIRE(buffers.layouts_match_descriptors());
    REQUIRE(buffers.active_buses_have_storage());
}

TEST_CASE("Processor rich process renders multi-output instrument buses",
          "[format][processor-defaults][process-buffers][instrument][multi-output]") {
    MultiOutputInstrumentProcessor processor;
    const auto desc = processor.descriptor();
    REQUIRE(desc.category == PluginCategory::Instrument);
    REQUIRE(desc.input_buses.empty());
    REQUIRE(desc.output_buses.size() == 3);

    constexpr std::size_t kFrames = 8;
    std::array<float, kFrames> main_front_left{};
    std::array<float, kFrames> main_front_right{};
    std::array<float, kFrames> main_center{};
    std::array<float, kFrames> main_lfe{};
    std::array<float, kFrames> main_surround_left{};
    std::array<float, kFrames> main_surround_right{};
    std::array<float, kFrames> cue_left{};
    std::array<float, kFrames> cue_right{};
    std::array<float, kFrames> stem_left{};
    std::array<float, kFrames> stem_right{};
    stem_left.fill(-1.0f);
    stem_right.fill(-2.0f);

    float* main_channels[] = {
        main_front_left.data(),
        main_front_right.data(),
        main_center.data(),
        main_lfe.data(),
        main_surround_left.data(),
        main_surround_right.data(),
    };
    float* cue_channels[] = {cue_left.data(), cue_right.data()};

    std::array<ProcessBusBufferView<const float>, 0> inputs{};
    std::array<ProcessBusBufferView<float>, 3> outputs{{
        {
            .info = {
                .name = "Main 5.1 Out",
                .index = 0,
                .direction = BusDirection::Output,
                .role = BusRole::Main,
                .declared_channels = 6,
                .optional = false,
                .active = true,
            },
            .buffer = pulp::audio::BufferView<float>(
                main_channels, 6, kFrames),
        },
        {
            .info = {
                .name = "Cue Out",
                .index = 1,
                .direction = BusDirection::Output,
                .role = BusRole::Aux,
                .declared_channels = 2,
                .optional = true,
                .active = true,
            },
            .buffer = pulp::audio::BufferView<float>(
                cue_channels, 2, kFrames),
        },
        {
            .info = {
                .name = "Stem Out",
                .index = 2,
                .direction = BusDirection::Output,
                .role = BusRole::Aux,
                .declared_channels = 2,
                .optional = true,
                .active = false,
            },
            .buffer = {},
        },
    }};

    ProcessBuffers buffers{
        ProcessBusBufferSet<const float>{std::span(inputs)},
        ProcessBusBufferSet<float>{std::span(outputs)},
    };
    pulp::midi::MidiBuffer midi_in;
    pulp::midi::MidiBuffer midi_out;
    processor.process(buffers, midi_in, midi_out, ProcessContext{});

    REQUIRE(processor.process_buffer_calls == 1);
    REQUIRE(processor.process_calls == 0);
    REQUIRE(processor.saw_no_inputs);
    REQUIRE(processor.saw_layout_ok);
    REQUIRE(processor.saw_storage_ok);

    for (std::size_t i = 0; i < kFrames; ++i) {
        REQUIRE(main_front_left[i] == 10.0f);
        REQUIRE(main_front_right[i] == 11.0f);
        REQUIRE(main_center[i] == 12.0f);
        REQUIRE(main_lfe[i] == 13.0f);
        REQUIRE(main_surround_left[i] == 14.0f);
        REQUIRE(main_surround_right[i] == 15.0f);
        REQUIRE(cue_left[i] == 20.0f);
        REQUIRE(cue_right[i] == 21.0f);
        REQUIRE(stem_left[i] == -1.0f);
        REQUIRE(stem_right[i] == -2.0f);
    }
}

TEST_CASE("PluginDescriptor carries MIDI, MPE, UMP, and mobile flags independently",
          "[format][processor-defaults][flags]") {
    PluginDescriptor d;
    d.category = PluginCategory::Instrument;
    d.accepts_midi = true;
    d.produces_midi = true;
    d.supports_mpe = true;
    d.supports_ump = true;
    d.ios_requires_background_audio = true;
    d.tail_samples = -1;

    REQUIRE(d.category == PluginCategory::Instrument);
    REQUIRE(d.accepts_midi);
    REQUIRE(d.produces_midi);
    REQUIRE(d.supports_mpe);
    REQUIRE(d.supports_ump);
    REQUIRE(d.ios_requires_background_audio);
    REQUIRE(d.tail_samples == -1);
}

TEST_CASE("PluginDescriptor effective_capabilities ORs legacy and node fields",
          "[format][processor-defaults][node-abi]") {
    PluginDescriptor d;

    SECTION("legacy MPE plus node UMP") {
        d.supports_mpe = true;
        d.node_capabilities.supports_ump = true;

        const auto caps = d.effective_capabilities();
        REQUIRE(caps.supports_mpe);
        REQUIRE(caps.supports_ump);
    }

    SECTION("node MPE plus legacy UMP") {
        d.node_capabilities.supports_mpe = true;
        d.supports_ump = true;

        const auto caps = d.effective_capabilities();
        REQUIRE(caps.supports_mpe);
        REQUIRE(caps.supports_ump);
    }
}

TEST_CASE("PluginDescriptor preserves optional vendor contact metadata",
          "[format][processor-defaults][metadata]") {
    PluginDescriptor d;
    d.vendor_url = "https://example.test/pulp";
    d.vendor_email = "support@example.test";

    REQUIRE(d.vendor_url == "https://example.test/pulp");
    REQUIRE(d.vendor_email == "support@example.test");
    REQUIRE(d.default_input_channels() == 2);
    REQUIRE(d.default_output_channels() == 2);
}

TEST_CASE("PrepareContext defaults match the headless stereo render path",
          "[format][processor-defaults][context]") {
    PrepareContext c;
    REQUIRE(c.sample_rate == 48000.0);
    REQUIRE(c.max_buffer_size == 512);
    REQUIRE(c.input_channels == 2);
    REQUIRE(c.output_channels == 2);
    REQUIRE(c.resource_limits.max_persistent_bytes == 0);
    REQUIRE(c.resource_limits.max_block_scratch_bytes == 0);
    REQUIRE(c.resource_limits.max_total_bytes == 0);
    REQUIRE(c.resource_limits.max_block_size == 0);
    REQUIRE(c.resource_limits.max_input_channels == 0);
    REQUIRE(c.resource_limits.max_output_channels == 0);
    REQUIRE(c.resource_limits.max_parameter_events == 0);
    REQUIRE(c.resource_limits.max_midi_events == 0);
    REQUIRE(c.resource_limits.max_voices == 0);
}

TEST_CASE("Prepare resource usage totals persistent and block scratch bytes",
          "[format][processor-defaults][prepare-budget]") {
    PrepareResourceUsage usage;
    usage.persistent_bytes = 1024;
    usage.block_scratch_bytes = 256;

    REQUIRE(usage.total_bytes() == 1280);
}

TEST_CASE("Prepare resource limits default to unlimited",
          "[format][processor-defaults][prepare-budget]") {
    PrepareResourceUsage usage;
    usage.persistent_bytes = 1'000'000;
    usage.block_scratch_bytes = 2'000'000;
    usage.block_size = 8192;
    usage.input_channels = 64;
    usage.output_channels = 64;
    usage.parameter_events = 4096;
    usage.midi_events = 4096;
    usage.voices = 512;

    REQUIRE(first_exceeded_prepare_resource_limit(usage, {}) ==
            PrepareResourceLimit::None);
}

TEST_CASE("Prepare resource helper reports the first exceeded budget",
          "[format][processor-defaults][prepare-budget]") {
    PrepareResourceUsage usage;
    usage.persistent_bytes = 2048;
    usage.block_scratch_bytes = 1024;
    usage.block_size = 512;
    usage.input_channels = 2;
    usage.output_channels = 2;
    usage.parameter_events = 128;
    usage.midi_events = 256;
    usage.voices = 16;

    PrepareResourceLimits limits;
    limits.max_persistent_bytes = 2047;
    limits.max_block_scratch_bytes = 1;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::PersistentBytes);

    limits.max_persistent_bytes = 2048;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::BlockScratchBytes);

    limits.max_block_scratch_bytes = 1024;
    limits.max_total_bytes = 3071;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::TotalBytes);

    limits.max_total_bytes = 3072;
    limits.max_block_size = 511;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::BlockSize);

    limits.max_block_size = 512;
    limits.max_input_channels = 1;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::InputChannels);

    limits.max_input_channels = 2;
    limits.max_output_channels = 1;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::OutputChannels);

    limits.max_output_channels = 2;
    limits.max_parameter_events = 127;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::ParameterEvents);

    limits.max_parameter_events = 128;
    limits.max_midi_events = 255;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::MidiEvents);

    limits.max_midi_events = 256;
    limits.max_voices = 15;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::Voices);

    limits.max_voices = 16;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::None);
}

TEST_CASE("Processor prepare resource estimates can be checked against host limits",
          "[format][processor-defaults][prepare-budget]") {
    ResourceReportingProcessor p;
    p.persistent_bytes = 4096;
    p.block_scratch_bytes = 1024;
    p.parameter_events = 32;
    p.midi_events = 64;
    p.voices = 8;

    PrepareContext context;
    context.max_buffer_size = 256;
    context.input_channels = 2;
    context.output_channels = 2;

    const auto estimate = p.estimate_prepare_resources(context);
    REQUIRE(estimate.persistent_bytes == 4096);
    REQUIRE(estimate.block_scratch_bytes == 1024);
    REQUIRE(estimate.block_size == 256);
    REQUIRE(estimate.input_channels == 2);
    REQUIRE(estimate.output_channels == 2);
    REQUIRE(estimate.parameter_events == 32);
    REQUIRE(estimate.midi_events == 64);
    REQUIRE(estimate.voices == 8);

    REQUIRE(p.check_prepare_resource_limits(context) == PrepareResourceLimit::None);

    context.resource_limits.max_total_bytes = 4096;
    REQUIRE(p.check_prepare_resource_limits(context) ==
            PrepareResourceLimit::TotalBytes);

    context.resource_limits.max_total_bytes = 8192;
    context.resource_limits.max_voices = 4;
    REQUIRE(p.check_prepare_resource_limits(context) ==
            PrepareResourceLimit::Voices);
}

TEST_CASE("Prepare resource totals saturate instead of wrapping",
          "[format][processor-defaults][prepare-budget]") {
    PrepareResourceUsage usage;
    usage.persistent_bytes = std::numeric_limits<std::size_t>::max() - 4;
    usage.block_scratch_bytes = 8;
    REQUIRE(usage.total_bytes() == std::numeric_limits<std::size_t>::max());
    PrepareResourceLimits limits;
    limits.max_total_bytes = std::numeric_limits<std::size_t>::max() - 1;
    REQUIRE(first_exceeded_prepare_resource_limit(usage, limits) ==
            PrepareResourceLimit::TotalBytes);
}

TEST_CASE("Processor memory pressure can shrink rebuildable prepare caches",
          "[format][processor-defaults][prepare-budget][memory-pressure]") {
    MemoryPressureReportingProcessor p;
    p.prepared_core_bytes = 4096;
    p.advisory_cache_bytes = 2048;
    p.critical_cache_bytes = 8192;
    p.block_scratch_bytes = 1024;
    p.parameter_events = 32;
    p.midi_events = 64;
    p.voices = 8;

    PrepareContext context;
    context.max_buffer_size = 256;
    context.input_channels = 2;
    context.output_channels = 2;
    context.resource_limits.max_block_scratch_bytes = 1024;
    context.resource_limits.max_total_bytes = 7000;
    context.resource_limits.max_parameter_events = 32;
    context.resource_limits.max_midi_events = 64;
    context.resource_limits.max_voices = 8;

    p.prepare(context);
    REQUIRE(p.prepared);

    auto estimate = p.estimate_prepare_resources(context);
    REQUIRE(estimate.persistent_bytes == 14'336);
    REQUIRE(estimate.block_scratch_bytes == 1024);
    REQUIRE(estimate.total_bytes() == 15'360);
    REQUIRE(p.check_prepare_resource_limits(context) ==
            PrepareResourceLimit::TotalBytes);

    p.on_memory_pressure(Processor::MemoryPressure::Advisory);
    REQUIRE(p.memory_pressure_calls == 1);
    REQUIRE(p.last_pressure == Processor::MemoryPressure::Advisory);
    estimate = p.estimate_prepare_resources(context);
    REQUIRE(estimate.persistent_bytes == 12'288);
    REQUIRE(estimate.block_scratch_bytes == 1024);
    REQUIRE(p.check_prepare_resource_limits(context) ==
            PrepareResourceLimit::TotalBytes);
    REQUIRE(p.prepared);

    p.on_memory_pressure(Processor::MemoryPressure::Critical);
    REQUIRE(p.memory_pressure_calls == 2);
    REQUIRE(p.last_pressure == Processor::MemoryPressure::Critical);
    estimate = p.estimate_prepare_resources(context);
    REQUIRE(estimate.persistent_bytes == 4096);
    REQUIRE(estimate.block_scratch_bytes == 1024);
    REQUIRE(estimate.parameter_events == 32);
    REQUIRE(estimate.midi_events == 64);
    REQUIRE(estimate.voices == 8);
    REQUIRE(p.check_prepare_resource_limits(context) ==
            PrepareResourceLimit::None);
    REQUIRE(p.prepared);
}

TEST_CASE("ProcessContext defaults represent stopped 4/4 playback at 120 BPM",
          "[format][processor-defaults][context]") {
    ProcessContext c;
    REQUIRE(c.sample_rate == 0.0);
    REQUIRE(c.num_samples == 0);
    REQUIRE_FALSE(c.is_playing);
    REQUIRE_FALSE(c.is_recording);
    REQUIRE(c.tempo_bpm == 120.0);
    REQUIRE(c.position_beats == 0.0);
    REQUIRE(c.position_samples == 0);
    REQUIRE(c.time_sig_numerator == 4);
    REQUIRE(c.time_sig_denominator == 4);

    // Item 1.3 extensions — every new field defaults to the documented
    // "host did not provide" sentinel so existing adapters that don't
    // populate them keep their pre-extension behavior.
    REQUIRE(c.bar == 0);
    REQUIRE_FALSE(c.is_looping);
    REQUIRE(c.loop_start_beats == 0.0);
    REQUIRE(c.loop_end_beats == 0.0);
    REQUIRE(c.host_time_ns == 0);
    REQUIRE(c.frame_rate == FrameRate::unknown);
    REQUIRE_FALSE(c.tempo_changed);
    REQUIRE_FALSE(c.time_sig_changed);
    REQUIRE_FALSE(c.transport_changed);
}

TEST_CASE("ProcessContext carries item 1.3 playhead extensions independently",
          "[format][processor-defaults][context][issue-1003][playhead]") {
    ProcessContext c;

    c.is_looping = true;
    c.loop_start_beats = 16.0;
    c.loop_end_beats = 32.5;
    c.bar = 7;
    c.host_time_ns = 1'234'567'890LL;
    c.frame_rate = FrameRate::fps_29_97_drop;
    c.tempo_changed = true;
    c.time_sig_changed = true;
    c.transport_changed = true;

    REQUIRE(c.is_looping);
    REQUIRE(c.loop_start_beats == 16.0);
    REQUIRE(c.loop_end_beats == 32.5);
    REQUIRE(c.bar == 7);
    REQUIRE(c.host_time_ns == 1'234'567'890LL);
    REQUIRE(c.frame_rate == FrameRate::fps_29_97_drop);
    REQUIRE(c.tempo_changed);
    REQUIRE(c.time_sig_changed);
    REQUIRE(c.transport_changed);

    // Defaulted legacy fields should not be disturbed when only the
    // 1.3 extensions are touched.
    REQUIRE(c.tempo_bpm == 120.0);
    REQUIRE(c.time_sig_numerator == 4);
    REQUIRE(c.time_sig_denominator == 4);
    REQUIRE_FALSE(c.is_playing);
    REQUIRE_FALSE(c.is_recording);
}

TEST_CASE("FrameRate enum exposes the SMPTE rates adapters must surface",
          "[format][processor-defaults][context][playhead][frame-rate]") {
    // Adapters map host frame-rate values onto this enum. The exact
    // enumerators below are the contract; reordering them would silently
    // break per-block transport push from VST3/AU/AAX.
    REQUIRE(static_cast<int>(FrameRate::unknown) == 0);
    REQUIRE(FrameRate::fps_24 != FrameRate::fps_25);
    REQUIRE(FrameRate::fps_29_97 != FrameRate::fps_29_97_drop);
    REQUIRE(FrameRate::fps_30 != FrameRate::fps_30_drop);
    REQUIRE(FrameRate::fps_60 != FrameRate::fps_30);
    REQUIRE(FrameRate::unknown != FrameRate::fps_24);
}

TEST_CASE("Processor default editor contract is auto UI with free-resize hints",
          "[format][processor-defaults][editor]") {
    PlainProcessor p;

    REQUIRE(p.has_editor());
    REQUIRE(p.editor_size() == std::pair<uint32_t, uint32_t>{400, 300});

    const auto hints = p.view_size();
    REQUIRE(hints.preferred_width == 400);
    REQUIRE(hints.preferred_height == 300);
    REQUIRE(hints.min_width == 0);
    REQUIRE(hints.min_height == 0);
    REQUIRE(hints.max_width == 0);
    REQUIRE(hints.max_height == 0);
    REQUIRE(hints.aspect_ratio == 0.0);
#if PULP_FORMAT_LEGACY_VIEW
    REQUIRE(p.create_view() == nullptr);
#endif
}

TEST_CASE("Processor default view_size reflects an overridden editor_size",
          "[format][processor-defaults][editor]") {
    CustomEditorSizeProcessor p;
    const auto hints = p.view_size();

    REQUIRE(hints.preferred_width == 1024);
    REQUIRE(hints.preferred_height == 640);
    REQUIRE(hints.min_width == 0);
    REQUIRE(hints.max_width == 0);
    REQUIRE(hints.aspect_ratio == 0.0);
}

TEST_CASE("Processor custom view_size can provide resize bounds and aspect ratio",
          "[format][processor-defaults][editor]") {
    CustomViewSizeProcessor p;
    const auto hints = p.view_size();

    REQUIRE(hints.preferred_width == 960);
    REQUIRE(hints.preferred_height == 540);
    REQUIRE(hints.min_width == 480);
    REQUIRE(hints.min_height == 270);
    REQUIRE(hints.max_width == 1920);
    REQUIRE(hints.max_height == 1080);
    REQUIRE(hints.aspect_ratio == 16.0 / 9.0);
}

TEST_CASE("view_size_from_design derives sensible bounds + aspect from preferred",
          "[format][processor-defaults][editor][design-import][issue-2784]") {
    // This is the helper that Processor::view_size()'s default calls when
    // pulp_add_plugin(... DESIGN_WIDTH N DESIGN_HEIGHT N) is set.
    SECTION("auto-derived bounds (no explicit min/max)") {
        const auto hints = pulp::format::view_size_from_design(900, 520);
        REQUIRE(hints.preferred_width == 900);
        REQUIRE(hints.preferred_height == 520);
        // CLAP's gui_can_resize requires min > 0 — the derived 2/3 floor is
        // exactly what saves plugin authors from per-format min overrides.
        REQUIRE(hints.min_width == 600);
        REQUIRE(hints.min_height == 346);
        REQUIRE(hints.max_width == 1800);
        REQUIRE(hints.max_height == 1040);
        REQUIRE(hints.aspect_ratio == 900.0 / 520.0);
    }

    SECTION("explicit non-zero min/max overrides the derivation") {
        const auto hints =
            pulp::format::view_size_from_design(900, 520, 700, 400, 1920, 1080);
        REQUIRE(hints.min_width == 700);
        REQUIRE(hints.min_height == 400);
        REQUIRE(hints.max_width == 1920);
        REQUIRE(hints.max_height == 1080);
        // aspect_ratio always tracks preferred — the explicit max doesn't
        // change what ratio the host snaps the corner-drag to.
        REQUIRE(hints.aspect_ratio == 900.0 / 520.0);
    }

    SECTION("zero preferred_height degrades safely (aspect = 0, no /0)") {
        const auto hints = pulp::format::view_size_from_design(900, 0);
        REQUIRE(hints.preferred_height == 0);
        REQUIRE(hints.aspect_ratio == 0.0);
    }
}

TEST_CASE("ViewSize distinguishes initial host size from authored coordinates",
          "[format][view-size][design-viewport]") {
    pulp::format::ViewSize hints{
        990, 645, 792, 516, 2640, 1720, 990.0 / 645.0, 1320, 860,
    };
    CHECK(pulp::format::design_viewport_width(hints) == 1320);
    CHECK(pulp::format::design_viewport_height(hints) == 860);

    hints.design_width = 0;
    hints.design_height = 0;
    CHECK(pulp::format::design_viewport_width(hints) == 990);
    CHECK(pulp::format::design_viewport_height(hints) == 645);
}

TEST_CASE("Processor has_editor override can disable default editor contract",
          "[format][processor-defaults][editor]") {
    EditorlessProcessor p;

    REQUIRE_FALSE(p.has_editor());
    REQUIRE(p.editor_size() == std::pair<uint32_t, uint32_t>{400, 300});
    REQUIRE(p.view_size().preferred_width == 400);
#if PULP_FORMAT_LEGACY_VIEW
    REQUIRE(p.create_view() == nullptr);
#endif
}

TEST_CASE("Processor default latency and plugin-owned state hooks are inert",
          "[format][processor-defaults][state]") {
    PlainProcessor p;

    REQUIRE(p.latency_samples() == 0);
    REQUIRE(p.serialize_plugin_state().empty());

    const std::vector<uint8_t> payload = {0x01, 0x02, 0x03};
    REQUIRE(p.deserialize_plugin_state({}));
    REQUIRE(p.deserialize_plugin_state(payload));
}

TEST_CASE("Processor default lifecycle hooks are callable no-ops",
          "[format][processor-defaults][lifecycle]") {
    PlainProcessor p;

    p.release();
    p.on_memory_pressure(Processor::MemoryPressure::Advisory);
    p.on_memory_pressure(Processor::MemoryPressure::Critical);
#if PULP_FORMAT_LEGACY_VIEW
    pulp::view::View view;
    p.on_view_opened(view);
    p.on_view_resized(view, 320, 200);
    p.on_view_closed(view);
#endif
    p.on_host_transport_changed(true, 12.5);
    p.on_host_transport_changed(false, 0.0);
    p.on_host_tempo_changed(97.5);

    REQUIRE(p.create_ara_document_controller() == nullptr);
}

TEST_CASE("Processor prepare receives the exact host context",
          "[format][processor-defaults][context]") {
    PlainProcessor p;
    PrepareContext context;
    context.sample_rate = 96000.0;
    context.max_buffer_size = 2048;
    context.input_channels = 1;
    context.output_channels = 6;

    p.prepare(context);

    REQUIRE(p.prepare_calls == 1);
    REQUIRE(p.last_prepare.sample_rate == 96000.0);
    REQUIRE(p.last_prepare.max_buffer_size == 2048);
    REQUIRE(p.last_prepare.input_channels == 1);
    REQUIRE(p.last_prepare.output_channels == 6);
}

TEST_CASE("Processor process receives the exact transport context",
          "[format][processor-defaults][context]") {
    PlainProcessor p;
    float out_samples[4] = {};
    float* out_channels[1] = {out_samples};
    const float in_samples[4] = {1.0f, 0.5f, -0.5f, -1.0f};
    const float* in_channels[1] = {in_samples};
    pulp::audio::BufferView<float> output(out_channels, 1, 4);
    pulp::audio::BufferView<const float> input(in_channels, 1, 4);
    pulp::midi::MidiBuffer midi_in;
    pulp::midi::MidiBuffer midi_out;

    ProcessContext context;
    context.sample_rate = 44100.0;
    context.num_samples = 4;
    context.is_playing = true;
    context.is_recording = true;
    context.tempo_bpm = 137.25;
    context.position_beats = 33.5;
    context.position_samples = 123456;
    context.time_sig_numerator = 7;
    context.time_sig_denominator = 8;
    // Item 1.3 extensions also round-trip through process() so adapters
    // that populate the new fields land them at the plugin verbatim.
    context.bar = 4;
    context.is_looping = true;
    context.loop_start_beats = 8.0;
    context.loop_end_beats = 24.0;
    context.host_time_ns = 9'876'543'210LL;
    context.frame_rate = FrameRate::fps_24;
    context.tempo_changed = true;
    context.transport_changed = true;

    p.process(output, input, midi_in, midi_out, context);

    REQUIRE(p.process_calls == 1);
    REQUIRE(p.last_process.sample_rate == 44100.0);
    REQUIRE(p.last_process.num_samples == 4);
    REQUIRE(p.last_process.is_playing);
    REQUIRE(p.last_process.is_recording);
    REQUIRE(p.last_process.tempo_bpm == 137.25);
    REQUIRE(p.last_process.position_beats == 33.5);
    REQUIRE(p.last_process.position_samples == 123456);
    REQUIRE(p.last_process.time_sig_numerator == 7);
    REQUIRE(p.last_process.time_sig_denominator == 8);
    REQUIRE(p.last_process.bar == 4);
    REQUIRE(p.last_process.is_looping);
    REQUIRE(p.last_process.loop_start_beats == 8.0);
    REQUIRE(p.last_process.loop_end_beats == 24.0);
    REQUIRE(p.last_process.host_time_ns == 9'876'543'210LL);
    REQUIRE(p.last_process.frame_rate == FrameRate::fps_24);
    REQUIRE(p.last_process.tempo_changed);
    REQUIRE_FALSE(p.last_process.time_sig_changed);
    REQUIRE(p.last_process.transport_changed);
}

TEST_CASE("Processor state-store pointer wiring exposes the exact store",
          "[format][processor-defaults][state]") {
    PlainProcessor p;
    pulp::state::StateStore store;

    p.set_state_store(&store);

    REQUIRE(&p.state() == &store);
    const PlainProcessor& cp = p;
    REQUIRE(&cp.state() == &store);
}

TEST_CASE("Processor sidechain, MPE, and UMP sidecar pointers can be set and cleared",
          "[format][processor-defaults][sidecars]") {
    PlainProcessor p;
    REQUIRE(p.sidechain_input() == nullptr);
    REQUIRE(p.mpe_input() == nullptr);
    REQUIRE(p.ump_input() == nullptr);
    REQUIRE(p.param_events() == nullptr);

    const float sidechain_samples[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    const float* sidechain_channels[1] = {sidechain_samples};
    pulp::audio::BufferView<const float> sidechain(sidechain_channels, 1, 4);
    pulp::midi::MpeBuffer mpe;
    pulp::midi::UmpBuffer ump;
    pulp::state::ParameterEventQueue param_events;

    p.set_sidechain(&sidechain);
    p.set_mpe_input(&mpe);
    p.set_ump_input(&ump);
    p.set_param_events(&param_events);

    REQUIRE(p.sidechain_input() == &sidechain);
    REQUIRE(p.mpe_input() == &mpe);
    REQUIRE(p.ump_input() == &ump);
    REQUIRE(p.param_events() == &param_events);

    p.set_sidechain(nullptr);
    p.set_mpe_input(nullptr);
    p.set_ump_input(nullptr);
    p.set_param_events(nullptr);

    REQUIRE(p.sidechain_input() == nullptr);
    REQUIRE(p.mpe_input() == nullptr);
    REQUIRE(p.ump_input() == nullptr);
    REQUIRE(p.param_events() == nullptr);
}

TEST_CASE("Processor sidecar pointers replace independently between blocks",
          "[format][processor-defaults][sidecars]") {
    PlainProcessor p;

    const float first_samples[2] = {0.1f, 0.2f};
    const float second_samples[2] = {0.3f, 0.4f};
    const float* first_channels[1] = {first_samples};
    const float* second_channels[1] = {second_samples};
    pulp::audio::BufferView<const float> first_sidechain(first_channels, 1, 2);
    pulp::audio::BufferView<const float> second_sidechain(second_channels, 1, 2);
    pulp::midi::MpeBuffer first_mpe;
    pulp::midi::MpeBuffer second_mpe;
    pulp::midi::UmpBuffer first_ump;
    pulp::midi::UmpBuffer second_ump;
    pulp::state::ParameterEventQueue first_param_events;
    pulp::state::ParameterEventQueue second_param_events;

    p.set_sidechain(&first_sidechain);
    p.set_mpe_input(&first_mpe);
    p.set_ump_input(&first_ump);
    p.set_param_events(&first_param_events);
    REQUIRE(p.sidechain_input() == &first_sidechain);
    REQUIRE(p.mpe_input() == &first_mpe);
    REQUIRE(p.ump_input() == &first_ump);
    REQUIRE(p.param_events() == &first_param_events);

    p.set_sidechain(&second_sidechain);
    p.set_mpe_input(&second_mpe);
    p.set_ump_input(&second_ump);
    p.set_param_events(&second_param_events);
    REQUIRE(p.sidechain_input() == &second_sidechain);
    REQUIRE(p.mpe_input() == &second_mpe);
    REQUIRE(p.ump_input() == &second_ump);
    REQUIRE(p.param_events() == &second_param_events);

    p.set_mpe_input(nullptr);
    p.set_param_events(nullptr);
    REQUIRE(p.sidechain_input() == &second_sidechain);
    REQUIRE(p.mpe_input() == nullptr);
    REQUIRE(p.ump_input() == &second_ump);
    REQUIRE(p.param_events() == nullptr);
}

TEST_CASE("ParamCursor uses explicit snapshots without mutating StateStore",
          "[format][params][subblock][rt]") {
    pulp::state::StateStore store;
    store.add_parameter({
        .id = 1,
        .name = "Gain",
        .range = {0.0f, 1.0f, 0.25f, 0.0f},
    });
    store.set_value(1, 0.95f);

    pulp::state::ParameterEventQueue events;
    REQUIRE(events.push({1, 0, 0.10f}));
    REQUIRE(events.push({1, 256, 0.50f}));
    REQUIRE(events.push({1, 256, 0.75f}));
    REQUIRE(events.push({1, 512, 0.90f}));
    events.sort();

    std::array<pulp::state::ParamSnapshotEntry, 1> initial{{
        {1, 0.25f},
    }};

    float in_samples[512] = {};
    float out_samples[512] = {};
    const float* in_channels[1] = {in_samples};
    float* out_channels[1] = {out_samples};
    pulp::audio::BufferView<const float> input(in_channels, 1, 512);
    pulp::audio::BufferView<float> output(out_channels, 1, 512);

    std::array<std::size_t, 4> starts{};
    std::array<std::size_t, 4> lengths{};
    std::array<float, 4> values{};
    int calls = 0;

    {
        pulp::runtime::ScopedNoAlloc guard;
        pulp::state::ParamCursor cursor(store, &events, initial);
        pulp::format::for_each_subblock(
            output, input, &events, cursor,
            [&](pulp::audio::BufferView<float>& out,
                const pulp::audio::BufferView<const float>&,
                const pulp::state::ParamCursor& params) {
                starts[static_cast<std::size_t>(calls)] =
                    static_cast<std::size_t>(out.channel_ptr(0) - out_samples);
                lengths[static_cast<std::size_t>(calls)] = out.num_samples();
                values[static_cast<std::size_t>(calls)] = params.value(1);
                ++calls;
            });
    }

    REQUIRE(calls == 2);
    REQUIRE(starts[0] == 0);
    REQUIRE(lengths[0] == 256);
    REQUIRE(values[0] == 0.10f);
    REQUIRE(starts[1] == 256);
    REQUIRE(lengths[1] == 256);
    REQUIRE(values[1] == 0.75f);
    REQUIRE(store.get_value(1) == 0.95f);
}

TEST_CASE("for_each_subblock invokes one full block for null or empty queues",
          "[format][params][subblock]") {
    pulp::state::StateStore store;
    store.add_parameter({
        .id = 7,
        .name = "Mix",
        .range = {0.0f, 1.0f, 0.5f, 0.0f},
    });

    float out_samples[8] = {};
    float* out_channels[1] = {out_samples};
    pulp::audio::BufferView<float> output(out_channels, 1, 8);
    pulp::audio::BufferView<const float> input;

    int calls = 0;
    pulp::format::for_each_subblock(
        output, input, store, nullptr,
        [&](pulp::audio::BufferView<float>& out,
            const pulp::audio::BufferView<const float>& in,
            const pulp::state::ParamCursor& params) {
            ++calls;
            REQUIRE(out.num_samples() == 8);
            REQUIRE(in.num_samples() == 0);
            REQUIRE(params.value(7) == 0.5f);
        });

    REQUIRE(calls == 1);

    pulp::state::ParameterEventQueue empty;
    calls = 0;
    pulp::format::for_each_subblock(
        output, input, store, &empty,
        [&](pulp::audio::BufferView<float>& out,
            const pulp::audio::BufferView<const float>&,
            const pulp::state::ParamCursor&) {
            ++calls;
            REQUIRE(out.num_samples() == 8);
        });
    REQUIRE(calls == 1);
}

TEST_CASE("for_each_subblock skips zero-sample buffers",
          "[format][params][subblock]") {
    pulp::state::StateStore store;
    store.add_parameter({
        .id = 3,
        .name = "Level",
        .range = {0.0f, 1.0f, 0.25f, 0.0f},
    });

    float out_sample = 0.0f;
    float in_sample = 0.0f;
    float* out_channels[1] = {&out_sample};
    const float* in_channels[1] = {&in_sample};
    pulp::audio::BufferView<float> output(out_channels, 1, 0);
    pulp::audio::BufferView<const float> input(in_channels, 1, 0);

    pulp::state::ParameterEventQueue events;
    REQUIRE(events.push({3, 0, 0.75f}));

    int calls = 0;
    pulp::format::for_each_subblock(
        output, input, store, &events,
        [&](pulp::audio::BufferView<float>&,
            const pulp::audio::BufferView<const float>&,
            const pulp::state::ParamCursor&) {
            ++calls;
        });

    REQUIRE(calls == 0);
}

TEST_CASE("for_each_subblock ignores boundary events and slices input with output",
          "[format][params][subblock]") {
    pulp::state::StateStore store;
    store.add_parameter({
        .id = 9,
        .name = "Tone",
        .range = {0.0f, 1.0f, 0.1f, 0.0f},
    });

    pulp::state::ParameterEventQueue events;
    REQUIRE(events.push({9, 8, 0.8f}));
    REQUIRE(events.push({9, -2, 0.2f}));
    REQUIRE(events.push({9, 3, 0.6f}));
    REQUIRE(events.push({9, 0, 0.4f}));
    events.sort();

    float in_samples[8] = {};
    float out_samples[8] = {};
    const float* in_channels[1] = {in_samples};
    float* out_channels[1] = {out_samples};
    pulp::audio::BufferView<const float> input(in_channels, 1, 8);
    pulp::audio::BufferView<float> output(out_channels, 1, 8);

    std::array<std::size_t, 2> starts{};
    std::array<std::size_t, 2> lengths{};
    std::array<std::size_t, 2> input_starts{};
    std::array<float, 2> values{};
    int calls = 0;

    pulp::format::for_each_subblock(
        output, input, store, &events,
        [&](pulp::audio::BufferView<float>& out,
            const pulp::audio::BufferView<const float>& in,
            const pulp::state::ParamCursor& params) {
            REQUIRE(calls < 2);
            starts[static_cast<std::size_t>(calls)] =
                static_cast<std::size_t>(out.channel_ptr(0) - out_samples);
            input_starts[static_cast<std::size_t>(calls)] =
                static_cast<std::size_t>(in.channel_ptr(0) - in_samples);
            lengths[static_cast<std::size_t>(calls)] = out.num_samples();
            values[static_cast<std::size_t>(calls)] = params.value(9);
            ++calls;
        });

    REQUIRE(calls == 2);
    REQUIRE(starts[0] == 0);
    REQUIRE(input_starts[0] == 0);
    REQUIRE(lengths[0] == 3);
    REQUIRE(values[0] == 0.4f);
    REQUIRE(starts[1] == 3);
    REQUIRE(input_starts[1] == 3);
    REQUIRE(lengths[1] == 5);
    REQUIRE(values[1] == 0.6f);
}

TEST_CASE("for_each_subblock keeps large-block ramp spans bounded and queryable",
          "[format][params][subblock][ramp][capacity]") {
    pulp::state::StateStore store;
    store.add_parameter({
        .id = 12,
        .name = "Depth",
        .range = {0.0f, 1.0f, 0.0f, 0.0f},
    });
    store.set_value(12, 0.0f);

    pulp::state::ParameterEventQueue events;
    REQUIRE(events.push(pulp::state::ParameterEvent{
        .param_id = 12,
        .sample_offset = 1024,
        .value = 1.0f,
        .ramp_duration_sample_frames = 2048,
    }));
    REQUIRE(events.push(pulp::state::ParameterEvent{
        .param_id = 12,
        .sample_offset = 3072,
        .value = 0.25f,
    }));
    events.sort();

    std::array<float, 4096> in_samples{};
    std::array<float, 4096> out_samples{};
    const float* in_channels[1] = {in_samples.data()};
    float* out_channels[1] = {out_samples.data()};
    pulp::audio::BufferView<const float> input(in_channels, 1, 4096);
    pulp::audio::BufferView<float> output(out_channels, 1, 4096);

    std::array<std::size_t, 3> starts{};
    std::array<std::size_t, 3> lengths{};
    std::array<float, 3> values{};
    std::array<float, 3> mid_values{};
    int calls = 0;

    {
        pulp::runtime::ScopedNoAlloc guard;
        pulp::format::for_each_subblock(
            output, input, store, &events,
            [&](pulp::audio::BufferView<float>& out,
                const pulp::audio::BufferView<const float>&,
                const pulp::state::ParamCursor& params) {
                REQUIRE(calls < 3);
                starts[static_cast<std::size_t>(calls)] =
                    static_cast<std::size_t>(out.channel_ptr(0) - out_samples.data());
                lengths[static_cast<std::size_t>(calls)] = out.num_samples();
                values[static_cast<std::size_t>(calls)] = params.value(12);
                mid_values[static_cast<std::size_t>(calls)] =
                    params.value_at(12, static_cast<int32_t>(
                                            starts[static_cast<std::size_t>(calls)]
                                            + lengths[static_cast<std::size_t>(calls)] / 2));
                ++calls;
            });
    }

    REQUIRE(calls == 3);
    REQUIRE(starts[0] == 0);
    REQUIRE(lengths[0] == 1024);
    REQUIRE_THAT(values[0], WithinAbs(0.0f, 1e-6f));
    REQUIRE_THAT(mid_values[0], WithinAbs(0.0f, 1e-6f));

    REQUIRE(starts[1] == 1024);
    REQUIRE(lengths[1] == 2048);
    REQUIRE_THAT(values[1], WithinAbs(0.0f, 1e-6f));
    REQUIRE_THAT(mid_values[1], WithinAbs(0.5f, 1e-6f));

    REQUIRE(starts[2] == 3072);
    REQUIRE(lengths[2] == 1024);
    REQUIRE_THAT(values[2], WithinAbs(0.25f, 1e-6f));
    REQUIRE_THAT(mid_values[2], WithinAbs(0.25f, 1e-6f));
    REQUIRE_THAT(store.get_value(12), WithinAbs(0.0f, 1e-6f));
}

TEST_CASE("ControlRateParamSmoother is bit-exact off and ramps when opted in",
          "[format][params][smoothing]") {
    pulp::state::ParamInfo info;
    pulp::format::ControlRateParamSmoother smoother;

    smoother.prepare(info, 1000.0, 0.0f);
    REQUIRE_FALSE(smoother.smoothing_enabled());
    smoother.set_target(1.0f);
    for (int i = 0; i < 8; ++i) {
        REQUIRE(smoother.next() == 1.0f);
    }

    info.smoothing_ramp_seconds = 0.004f;
    smoother.prepare(info, 1000.0, 0.0f);
    REQUIRE(smoother.smoothing_enabled());
    smoother.set_target(1.0f);

    REQUIRE(smoother.next() == 0.25f);
    REQUIRE(smoother.next() == 0.50f);
    REQUIRE(smoother.next() == 0.75f);
    REQUIRE(smoother.next() == 1.00f);
    REQUIRE_FALSE(smoother.is_smoothing());
    REQUIRE(smoother.next() == 1.00f);
}

TEST_CASE("ControlRateParamSmoother handles invalid rates reset and skip",
          "[format][params][smoothing]") {
    pulp::state::ParamInfo info;
    info.smoothing_ramp_seconds = 0.004f;

    pulp::format::ControlRateParamSmoother smoother;
    smoother.prepare(info, 0.0, 0.25f);
    REQUIRE_FALSE(smoother.smoothing_enabled());
    REQUIRE(smoother.ramp_seconds() == 0.004f);
    smoother.set_target(0.75f);
    smoother.skip(8);
    REQUIRE(smoother.current() == 0.75f);
    REQUIRE(smoother.next() == 0.75f);

    smoother.prepare(info, 1000.0, 0.0f);
    REQUIRE(smoother.smoothing_enabled());
    smoother.set_target(1.0f);
    smoother.skip(2);
    REQUIRE(smoother.current() == 0.5f);
    REQUIRE(smoother.target() == 1.0f);
    REQUIRE(smoother.is_smoothing());

    smoother.reset(0.25f);
    REQUIRE_FALSE(smoother.is_smoothing());
    REQUIRE(smoother.current() == 0.25f);
    REQUIRE(smoother.target() == 0.25f);

    smoother.set_target(1.0f);
    smoother.skip(99);
    REQUIRE(smoother.current() == 1.0f);
    REQUIRE_FALSE(smoother.is_smoothing());
}

TEST_CASE("Parameter processing helpers are allocation-free after setup",
          "[format][params][rt-safety]") {
    pulp::state::StateStore store;
    store.add_parameter({
        .id = 11,
        .name = "Drive",
        .range = {0.0f, 1.0f, 0.25f, 0.0f},
        .smoothing_ramp_seconds = 0.004f,
    });
    store.set_value(11, 0.25f);

    pulp::state::ParameterEventQueue events;
    REQUIRE(events.push({11, 0, 0.25f}));
    REQUIRE(events.push({11, 16, 0.75f}));
    REQUIRE(events.push({11, 32, 0.50f}));
    events.sort();

    std::array<pulp::state::ParamSnapshotEntry, 1> initial{{
        {11, 0.25f},
    }};

    std::array<float, 64> in_samples{};
    std::array<float, 64> out_samples{};
    const float* in_channels[1] = {in_samples.data()};
    float* out_channels[1] = {out_samples.data()};
    pulp::audio::BufferView<const float> input(in_channels, 1, in_samples.size());
    pulp::audio::BufferView<float> output(out_channels, 1, out_samples.size());

    pulp::format::ControlRateParamSmoother smoother;
    const auto* info = store.info(11);
    REQUIRE(info != nullptr);
    smoother.prepare(*info, 1000.0, 0.25f);
    smoother.set_target(1.0f);

    int calls = 0;
    std::size_t allocation_count = 0;
    std::size_t allocated_bytes = 0;
    {
        pulp::test::RtAllocationProbe probe;
        pulp::state::ParamCursor cursor(store, &events, initial);
        pulp::format::for_each_subblock(
            output, input, &events, cursor,
            [&](pulp::audio::BufferView<float>& out,
                const pulp::audio::BufferView<const float>&,
                const pulp::state::ParamCursor& params) {
                ++calls;
                const auto value = params.value(11);
                for (std::size_t i = 0; i < out.num_samples(); ++i) {
                    out.channel_ptr(0)[i] = value * smoother.next();
                }
                smoother.skip(1);
            });
        smoother.reset(0.0f);
        allocation_count = probe.allocation_count();
        allocated_bytes = probe.allocated_bytes();
    }

    REQUIRE(calls == 3);
    REQUIRE(allocation_count == 0);
    REQUIRE(allocated_bytes == 0);
}

TEST_CASE("value_channels() defaults to null and costs the vtable nothing",
          "[format][processor][node-abi][value-channel]") {
    // The default must be null: every processor written before this virtual
    // existed declares no channels, and the framework must then run nothing on
    // its behalf. "Zero cost when undeclared" is this return value, not a
    // per-block branch somewhere else.
    struct Bare : pulp::format::Processor {
        pulp::format::PluginDescriptor descriptor() const override { return {}; }
        void define_parameters(pulp::state::StateStore&) override {}
        void prepare(const pulp::format::PrepareContext&) override {}
        void process(pulp::audio::BufferView<float>&,
                     const pulp::audio::BufferView<const float>&,
                     pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                     const pulp::format::ProcessContext&) override {}
    };
    Bare bare;
    CHECK(bare.value_channels() == nullptr);
    bool visited_default = false;
    bare.visit_value_channels([&](pulp::dataplane::ValueChannelSet* channels) {
        visited_default = true;
        CHECK(channels == nullptr);
    });
    CHECK(visited_default);

    // No sizeof assertion here on purpose. `Processor` already has virtuals, so
    // appending one cannot grow the object — the vptr is present either way,
    // and that is a language guarantee rather than something a runtime check
    // establishes. What WOULD move sizeof is adding a data member, which this
    // change does not do (the channel set is owned by the subclass, reached
    // through the virtual). Pinning the literal size instead would be brittle:
    // it is 4560 bytes here because of the f64 fallback scratch arrays, and
    // that figure differs by platform, so the check would fail in CI on Linux
    // and Windows while proving nothing the node_abi_gate does not already
    // enforce.

    // An overriding processor is reachable through the base pointer.
    struct WithChannels : Bare {
        pulp::dataplane::ValueChannelSet set;
        pulp::dataplane::ValueChannelSet* value_channels() override {
            return &set;
        }
    };
    WithChannels declared;
    pulp::format::Processor& as_base = declared;
    CHECK(as_base.value_channels() == &declared.set);
    bool visited_override = false;
    as_base.visit_value_channels([&](pulp::dataplane::ValueChannelSet* channels) {
        visited_override = true;
        CHECK(channels == &declared.set);
    });
    CHECK(visited_override);
}

TEST_CASE("Processor receives sample-accurate automation unless it opts out",
          "[format][processor][params]") {
    // The VST3, AU v2 and CLAP adapters read these once, at creation. The
    // defaults keep every automation point and the AU v2 per-slice render, so
    // a processor that overrides neither behaves as it always has.
    PlainProcessor plain;
    CHECK(plain.wants_sample_accurate_parameters());
    CHECK(plain.wants_au_scheduled_parameter_slices());

    struct BlockRate : PlainProcessor {
        bool wants_sample_accurate_parameters() const override {
            return false;
        }
    };
    BlockRate block_rate;
    const Processor& as_base = block_rate;
    CHECK_FALSE(as_base.wants_sample_accurate_parameters());
}

TEST_CASE("Processor's layout matches the recorded ABI, tail padding included",
          "[format][processor][abi]") {
    // A plug-in built against an earlier header may place its own first
    // members in Processor's tail padding, so Processor must not gain data
    // members, even ones that fit there. The size matches the recorded
    // sample-region-compat ABI fixture (expected/abi.txt) on Apple arm64, and
    // the offset is where that layout puts a direct subclass's first byte.
    struct LeadingBool final : Processor {
        bool first = false;
        PluginDescriptor descriptor() const override {
            return {};
        }
        void define_parameters(pulp::state::StateStore&) override {}
        void prepare(const PrepareContext&) override {}
        void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                     pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                     const ProcessContext&) override {}
    };
    LeadingBool derived;
    const auto first_offset =
        reinterpret_cast<const char*>(&derived.first) -
        reinterpret_cast<const char*>(static_cast<const Processor*>(&derived));
#if defined(__APPLE__) && defined(__aarch64__)
    CHECK(sizeof(Processor) == 4568);
    CHECK(alignof(Processor) == 8);
    CHECK(first_offset == 4564);
#else
    CHECK(first_offset > 0);
#endif
}

TEST_CASE("An opted-out processor's param_events() read is recorded without allocating",
          "[format][processor][params][rt-safety]") {
    // The adapters arm the monitor with the queue they hand the processor;
    // param_events() then marks the read on the audio thread. A fresh thread
    // stands in for a host audio thread touching it for the first time.
    PlainProcessor processor;
    pulp::state::ParameterEventQueue queue;
    processor.set_param_events(&queue);

    ParamEventsOptOutMonitor monitor;
    monitor.arm(true, &queue);
    REQUIRE_FALSE(monitor.read_while_opted_out());

    std::size_t allocations = 0;
    const pulp::state::ParameterEventQueue* seen = nullptr;
    std::thread([&] {
        pulp::test::RtAllocationProbe probe;
        seen = processor.param_events();
        allocations = probe.allocation_count();
    }).join();
    CHECK(seen == &queue);
    CHECK(allocations == 0);
    CHECK(monitor.read_while_opted_out());
    CHECK(monitor.report(processor));
    CHECK_FALSE(monitor.report(processor));

    // A processor whose adapter did not arm a monitor for its queue records
    // nothing: another queue's read does not land on this monitor.
    PlainProcessor other;
    pulp::state::ParameterEventQueue other_queue;
    other.set_param_events(&other_queue);
    ParamEventsOptOutMonitor unarmed;
    unarmed.arm(false, &other_queue);
    (void)other.param_events();
    CHECK_FALSE(unarmed.read_while_opted_out());
}

TEST_CASE("Arming one opted-out monitor keeps another monitor's recorded read",
          "[format][processor][params][rt-safety]") {
    // Two adapters whose queues hash to the same slot: the second arm probes
    // the first's slot on its way to a free one, and must leave the first's
    // record alone. Only the addresses matter to the table, so stand-ins from
    // one buffer pick a colliding pair.
    alignas(64) static std::array<unsigned char, 64 * 1024> addresses{};
    const auto* first_queue =
        reinterpret_cast<const pulp::state::ParameterEventQueue*>(addresses.data());
    const auto home = pulp::format::detail::param_events_opt_out_home(first_queue);
    const pulp::state::ParameterEventQueue* second_queue = nullptr;
    for (std::size_t offset = 8; offset < addresses.size(); offset += 8) {
        const auto* candidate =
            reinterpret_cast<const pulp::state::ParameterEventQueue*>(addresses.data() + offset);
        if (pulp::format::detail::param_events_opt_out_home(candidate) == home) {
            second_queue = candidate;
            break;
        }
    }
    REQUIRE(second_queue != nullptr);

    PlainProcessor first_processor;
    first_processor.set_param_events(first_queue);
    ParamEventsOptOutMonitor first;
    first.arm(true, first_queue);
    (void)first_processor.param_events();
    REQUIRE(first.read_while_opted_out());

    ParamEventsOptOutMonitor second;
    second.arm(true, second_queue);
    CHECK(first.read_while_opted_out());
    CHECK_FALSE(second.read_while_opted_out());

    // Each record still belongs to its own queue.
    PlainProcessor second_processor;
    second_processor.set_param_events(second_queue);
    (void)second_processor.param_events();
    CHECK(second.read_while_opted_out());
}

// The host-track value type, its string sanitizer, and delivery through
// Processor. Each format adapter's own suite covers its delivery.
namespace host_track_tests {

using namespace pulp;
using namespace pulp::format;

namespace {

class Plain : public Processor {
  public:
    PluginDescriptor descriptor() const override {
        return {.name = "Plain", .manufacturer = "Pulp", .bundle_id = "com.pulp.plain"};
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const ProcessContext&) override {}
};

class Recording : public Plain {
  public:
    void on_host_track_info_changed(const HostTrackInfo& info) override {
        seen.push_back(info);
    }
    std::vector<HostTrackInfo> seen;
};

HostTrackInfo named(std::string name) {
    HostTrackInfo info;
    info.name = std::move(name);
    return info;
}

} // namespace

TEST_CASE("host strings are made safe", "[format][host-track]") {
    CHECK(sanitize_host_string("Break") == "Break");
    CHECK(sanitize_host_string("caf\xC3\xA9 \xF0\x9F\xA5\x81") == "caf\xC3\xA9 \xF0\x9F\xA5\x81");
    // C0, DEL, C1 and the line separator go; NUL ends the string.
    CHECK(sanitize_host_string("a\x01\t\n\x7F\xC2\x85\xE2\x80\xA8z") == "az");
    CHECK(sanitize_host_string(std::string_view("ab\0cd", 5)) == "ab");
    // Bad input becomes U+FFFD: stray continuation, overlong, encoded
    // surrogate, past U+10FFFF, truncated sequence.
    const std::string bad = "\xEF\xBF\xBD";
    CHECK(sanitize_host_string("\x80") == bad);
    CHECK(sanitize_host_string("\xC0\xAF") == bad);
    CHECK(sanitize_host_string("\xED\xA0\x80") == bad);
    CHECK(sanitize_host_string("\xF4\x90\x80\x80") == bad);
    CHECK(sanitize_host_string("x\xE2\x82") == "x" + bad);
    CHECK(sanitize_host_string("\xC3x") == bad + "x");
}

TEST_CASE("host strings are cut on a code point boundary", "[format][host-track]") {
    CHECK(sanitize_host_string("ab\xC3\xA9", 3) == "ab");
    CHECK(sanitize_host_string("ab\xC3\xA9", 4) == "ab\xC3\xA9");
    CHECK(sanitize_host_string(std::string(2000, 'x')).size() == kMaxHostTrackStringBytes);
}

TEST_CASE("UTF-16 host strings convert, surrogates included", "[format][host-track]") {
    const auto convert = [](std::u16string text) {
        return sanitize_host_string_utf16(text.data(), text.size());
    };
    const std::string bad = "\xEF\xBF\xBD";
    CHECK(convert(u"Br\u00E9ak \U0001F941") == "Br\xC3\xA9"
                                               "ak \xF0\x9F\xA5\x81");
    CHECK(convert({u'a', char16_t{0xD800}, u'b'}) == "a" + bad + "b");
    CHECK(convert({char16_t{0xDC00}}) == bad);
    CHECK(convert({u'a', char16_t{0xD83E}}) == "a" + bad);
    // A pair split by the unit limit is a lone high surrogate.
    const std::u16string pair = u"\U0001F941";
    CHECK(sanitize_host_string_utf16(pair.data(), 1) == bad);
    CHECK(convert({u'a', u'\u0001', u'b', u'\0', u'c'}) == "ab");
    CHECK(sanitize_host_string_utf16(nullptr, 8).empty());
}

TEST_CASE("a processor the host has told nothing reports nothing", "[format][host-track]") {
    Plain processor;
    CHECK(processor.host_track_info().empty());
    CHECK_FALSE(processor.host_track_info().name.has_value());
    // "Not provided" and "provided as empty" stay apart.
    REQUIRE(processor.set_host_track_info(named("")));
    REQUIRE(processor.host_track_info().name.has_value());
    CHECK(processor.host_track_info().name->empty());
}

TEST_CASE("track changes reach the processor and subscribers once", "[format][host-track]") {
    Recording processor;
    std::vector<std::string> heard;
    REQUIRE(processor.set_host_track_info(named("Break\n"))); // before any editor
    CHECK(processor.host_track_info().name == "Break");

    auto subscription = processor.subscribe_host_track_info([&](const HostTrackInfo& info) {
        // The processor was told first and the getter already agrees.
        CHECK(processor.seen.back() == info);
        CHECK(processor.host_track_info() == info);
        heard.push_back(info.name.value_or("-"));
    });
    CHECK(subscription.active());
    CHECK(heard.empty()); // no replay

    CHECK_FALSE(processor.set_host_track_info(named("Break"))); // unchanged
    CHECK(processor.set_host_track_info(named("Drums")));
    CHECK(processor.set_host_track_info(HostTrackInfo{})); // name withdrawn
    CHECK(heard == std::vector<std::string>{"Drums", "-"});
    CHECK(processor.seen.size() == 3);

    subscription.reset();
    CHECK_FALSE(subscription.active());
    CHECK(processor.set_host_track_info(named("Bass")));
    CHECK(heard.size() == 2);
}

TEST_CASE("track information is per instance", "[format][host-track]") {
    Recording first;
    Recording second;
    first.set_host_track_info(named("Break"));
    CHECK(second.host_track_info().empty());
    CHECK(second.seen.empty());
}

TEST_CASE("a subscriber may unsubscribe or publish from its callback", "[format][host-track]") {
    Recording processor;
    int first_calls = 0;
    std::vector<std::string> later;
    HostTrackInfoSubscription once;
    HostTrackInfoSubscription other;
    once = processor.subscribe_host_track_info([&](const HostTrackInfo&) {
        ++first_calls;
        once.reset();
    });
    other = processor.subscribe_host_track_info(
        [&](const HostTrackInfo& info) { later.push_back(*info.name); });
    processor.set_host_track_info(named("a"));
    processor.set_host_track_info(named("b"));
    CHECK(first_calls == 1);
    CHECK(later == std::vector<std::string>{"a", "b"});

    // A newer value published mid-delivery replaces the older one for the
    // listeners not yet called.
    later.clear();
    other.reset();
    auto rename = processor.subscribe_host_track_info([&](const HostTrackInfo& info) {
        if (info.name == "c")
            processor.set_host_track_info(named("d"));
    });
    other = processor.subscribe_host_track_info(
        [&](const HostTrackInfo& info) { later.push_back(*info.name); });
    processor.set_host_track_info(named("c"));
    CHECK(later == std::vector<std::string>{"d"});
}

TEST_CASE("a track subscription may outlive its processor", "[format][host-track]") {
    HostTrackInfoSubscription subscription;
    {
        auto processor = std::make_unique<Plain>();
        subscription = processor->subscribe_host_track_info([](const HostTrackInfo&) {});
    }
    CHECK_FALSE(subscription.active());
    subscription.reset();
}

// A host may deliver off the main thread while the editor is closing. Once
// reset() returns, the editor may be freed, so no callback may still be running.
// `subscribe` gets the callback body; `publish` makes the host deliver.
template <typename Subscribe, typename Publish>
bool reset_waits_for_running_callback(Subscribe subscribe, Publish publish) {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool reset_returned = false;
    std::atomic<bool> finished{false};

    HostTrackInfoSubscription subscription = subscribe([&] {
        std::unique_lock<std::mutex> lock(mutex);
        entered = true;
        changed.notify_all();
        // Stay inside long enough for a reset() that does not wait to return.
        changed.wait_for(lock, std::chrono::milliseconds(200), [&] { return reset_returned; });
        finished = true;
    });
    std::thread host([&] { publish(); });
    bool was_entered = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        was_entered = changed.wait_for(lock, std::chrono::seconds(10), [&] { return entered; });
    }
    subscription.reset();
    const bool finished_first = was_entered && finished;
    {
        std::lock_guard<std::mutex> lock(mutex);
        reset_returned = true;
    }
    changed.notify_all();
    host.join();
    return finished_first;
}

TEST_CASE("unsubscribing waits for a callback running on another thread",
          "[format][host-track][host-name]") {
    Plain processor;
    CHECK(reset_waits_for_running_callback(
        [&](auto body) {
            return processor.subscribe_host_track_info([body](const HostTrackInfo&) { body(); });
        },
        [&] { processor.set_host_track_info(named("Break")); }));
    CHECK(reset_waits_for_running_callback(
        [&](auto body) {
            return processor.subscribe_host_name([body](const std::string&) { body(); });
        },
        [&] { processor.set_host_name("Logic Pro"); }));
}

TEST_CASE("host callbacks on two threads may unsubscribe each other",
          "[format][host-track][host-name]") {
    for (int round = 0; round < 200; ++round) {
        Plain processor;
        HostTrackInfoSubscription track;
        HostNameSubscription name;
        std::atomic<int> calls{0};
        track = processor.subscribe_host_track_info([&](const HostTrackInfo&) {
            ++calls;
            name.reset();
        });
        name = processor.subscribe_host_name([&](const std::string&) {
            ++calls;
            track.reset();
        });
        std::thread other([&] { processor.set_host_name("Logic Pro"); });
        processor.set_host_track_info(named("Break"));
        other.join();
        // Whichever ran first removed the other.
        REQUIRE(calls == 1);
    }
}

TEST_CASE("destroying a processor frees its subscribers' captures without a lock held",
          "[format][host-track][host-name]") {
    // A capture may use another processor's host information as it goes away.
    // The other thread is left behind if that deadlocks, so it owns what it uses.
    struct Shared {
        Plain other;
        std::promise<std::string> seen;
    };
    struct ReadsOnDestruction {
        explicit ReadsOnDestruction(std::shared_ptr<Shared> s) : shared(std::move(s)) {}
        std::shared_ptr<Shared> shared;
        ~ReadsOnDestruction() {
            shared->seen.set_value(shared->other.host_name());
        }
    };
    auto shared = std::make_shared<Shared>();
    shared->other.set_host_name("Logic Pro");
    auto seen = shared->seen.get_future();

    std::thread([shared] {
        auto processor = std::make_unique<Plain>();
        auto capture = std::make_shared<ReadsOnDestruction>(shared);
        auto subscription =
            processor->subscribe_host_track_info([capture](const HostTrackInfo&) {});
        capture.reset();
        processor.reset();
    }).detach();
    REQUIRE(seen.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    CHECK(seen.get() == "Logic Pro");
}

TEST_CASE("the processor hears the newest host value last from two threads",
          "[format][host-track][host-name]") {
    struct Slow : Plain {
        void on_host_track_info_changed(const HostTrackInfo& info) override {
            record(*info.name);
        }
        void on_host_name_changed(const std::string& name) override {
            record(name);
        }
        // "old" stays inside long enough for a "new" that does not wait to overtake it.
        void record(const std::string& value) {
            std::unique_lock<std::mutex> lock(mutex);
            entered = true;
            changed.notify_all();
            if (value == "old")
                changed.wait_for(lock, std::chrono::milliseconds(200), [&] { return overtaken; });
            else
                overtaken = true;
            last = value;
            changed.notify_all();
        }
        std::mutex mutex;
        std::condition_variable changed;
        bool entered = false, overtaken = false;
        std::string last;
    };
    const auto last_heard = [](auto publish) {
        Slow processor;
        std::thread other([&] { publish(processor, "old"); });
        {
            std::unique_lock<std::mutex> lock(processor.mutex);
            processor.changed.wait_for(lock, std::chrono::seconds(10),
                                       [&] { return processor.entered; });
        }
        publish(processor, "new");
        other.join();
        return processor.last;
    };
    CHECK(last_heard([](Slow& p, const char* v) { p.set_host_track_info(named(v)); }) == "new");
    CHECK(last_heard([](Slow& p, const char* v) { p.set_host_name(v); }) == "new");
}

} // namespace host_track_tests
