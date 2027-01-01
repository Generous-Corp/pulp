// Standalone host render-path RT-safety guard.
//
// Task 1.3 (planning/2026-07-08-remaining-open-items-implementation-plan.md
// §1.3): StandaloneApp wraps `Processor::process()` in a
// `pulp::runtime::ScopedNoAlloc` inside the audio device callback
// (standalone.cpp). The callback body was extracted into the private
// `StandaloneApp::render_audio_block()` seam (the device lambda is now a thin
// wrapper) so it can be driven without opening real audio hardware. This test
// prepares a StandaloneApp headlessly and drives one steady-state block,
// asserting the whole callback body neither allocates nor takes a blocking lock.
//
// Mechanism: built with PULP_NATIVE_CORE_PROCESS_RT_TRAP_TESTS=1 and linked
// against the trap TU (test/native_components/rt_intercept_test_support.cpp),
// `ScopedRtProcessProbe` enters an always-on RtNoAllocScope whose strong
// operator-new / pthread-lock overrides ABORT on an allocation or blocking lock
// in scope. See test/harness/scoped_rt_process_probe.hpp.
//
// The first two render calls are warm-up: the meter bridges / output probe do
// their one-time steady-state priming outside the probe scope (as they would on
// a host's first callbacks). The measured call is the steady-state block, where
// the callback body must be allocation/lock-free.

#include <catch2/catch_test_macros.hpp>

#include <pulp/audio/buffer.hpp>
#include <pulp/audio/device.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/standalone.hpp>
#include <pulp/format/standalone_panel.hpp>
#include <pulp/midi/message.hpp>
#include <pulp/state/preset_library.hpp>
#include <pulp/state/preset_manager.hpp>
#include "preset_test_sandbox.hpp"
#include <filesystem>
#include <fstream>

#include "harness/scoped_rt_process_probe.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <memory>
#include <vector>

using namespace pulp;

namespace {

// Minimal RT-safe stereo effect: copies input to output. Real per-sample work
// that touches no heap and takes no lock.
class RtEffectProcessor : public format::Processor {
public:
    format::PluginDescriptor descriptor() const override {
        return {
            .name = "StandaloneRtEffect",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.standalone-rt",
            .version = "1.0.0",
            .category = format::PluginCategory::Effect,
            .input_buses = {{"Audio In", 2}},
            .output_buses = {{"Audio Out", 2}},
        };
    }

    void define_parameters(state::StateStore& store) override {
        store.add_parameter({
            .id = 1,
            .name = "Gain",
            .unit = "",
            .range = {0.0f, 1.0f, 1.0f, 0.01f},
        });
    }

    void prepare(const format::PrepareContext&) override {}

    void process(audio::BufferView<float>& output,
                 const audio::BufferView<const float>& input,
                 midi::MidiBuffer&,
                 midi::MidiBuffer&,
                 const format::ProcessContext&) override {
        const float gain = state().get_value(1);
        const std::size_t channels = output.num_channels();
        const std::size_t samples = output.num_samples();
        for (std::size_t c = 0; c < channels; ++c) {
            float* dst = output.channel_ptr(c);
            const bool has_in = c < input.num_channels();
            const float* src = has_in ? input.channel_ptr(c) : nullptr;
            for (std::size_t n = 0; n < samples; ++n) {
                dst[n] = has_in ? src[n] * gain : 0.0f;
            }
        }
    }

    void process(format::ProcessBuffers& audio,
                 midi::MidiBuffer& midi_in,
                 midi::MidiBuffer& midi_out,
                 const format::ProcessContext& context) override {
        auto* out = audio.main_output();
        auto* in = audio.main_input();
        audio::BufferView<const float> empty_input;
        if (out) {
            process(*out, in ? *in : empty_input, midi_in, midi_out, context);
        }
    }
};

class HostTimeProbeProcessor final : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        return {.name = "HostTimeProbe",
                .manufacturer = "PulpTest",
                .bundle_id = "com.pulp.test.host-time",
                .version = "1.0.0",
                .category = format::PluginCategory::Effect,
                .input_buses = {{"Input", 1}},
                .output_buses = {{"Output", 1}}};
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>& output, const audio::BufferView<const float>& input,
                 midi::MidiBuffer&, midi::MidiBuffer&,
                 const format::ProcessContext& context) override {
        last_host_time_ns = context.host_time_ns;
        last_host_time_valid = context.has_transport(format::TransportField::HostTime);
        last_num_samples = context.num_samples;
        for (std::size_t n = 0; n < output.num_samples(); ++n)
            output.channel_ptr(0)[n] = input.num_channels() ? input.channel_ptr(0)[n] : 0.0f;
    }
    std::int64_t last_host_time_ns = -1;
    bool last_host_time_valid = true;
    int last_num_samples = 0;
};

HostTimeProbeProcessor* host_time_probe = nullptr;
std::unique_ptr<format::Processor> create_host_time_probe() {
    auto result = std::make_unique<HostTimeProbeProcessor>();
    host_time_probe = result.get();
    return result;
}

std::unique_ptr<format::Processor> create_rt_effect() {
    return std::make_unique<RtEffectProcessor>();
}

class InspectorSynthFixture final : public format::Processor {
public:
    format::PluginDescriptor descriptor() const override {
        return {
            .name = "InspectorSynthFixture",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.inspector-synth-fixture",
            .version = "1.0.0",
            .category = format::PluginCategory::Instrument,
            .input_buses = {},
            .output_buses = {{"Output", 1}},
            .accepts_midi = true,
        };
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override { active_ = false; }
    void process(audio::BufferView<float>& output,
                 const audio::BufferView<const float>&,
                 midi::MidiBuffer& midi_in,
                 midi::MidiBuffer&,
                 const format::ProcessContext&) override {
        std::size_t event_index = 0;
        for (std::size_t sample = 0; sample < output.num_samples(); ++sample) {
            while (event_index < midi_in.size() &&
                   midi_in[event_index].sample_offset <= static_cast<int>(sample)) {
                const auto& event = midi_in[event_index++];
                if (event.note() == 64 && event.is_note_on()) active_ = true;
                if (event.note() == 64 && event.is_note_off()) active_ = false;
            }
            for (std::size_t channel = 0; channel < output.num_channels(); ++channel)
                output.channel_ptr(channel)[sample] = active_ ? 0.25f : 0.0f;
        }
    }
private:
    bool active_ = false;
};

class InspectorEffectFixture final : public format::Processor {
public:
    format::PluginDescriptor descriptor() const override {
        return {
            .name = "InspectorEffectFixture",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.inspector-effect-fixture",
            .version = "1.0.0",
            .category = format::PluginCategory::Effect,
            .input_buses = {{"Input", 1}},
            .output_buses = {{"Output", 1}},
            .accepts_midi = true,
        };
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>& output,
                 const audio::BufferView<const float>& input,
                 midi::MidiBuffer& midi_in,
                 midi::MidiBuffer&,
                 const format::ProcessContext&) override {
        saw_midi = !midi_in.empty();
        for (std::size_t sample = 0; sample < output.num_samples(); ++sample)
            output.channel_ptr(0)[sample] = input.channel_ptr(0)[sample] * 2.0f;
    }
    bool saw_midi = false;
};

InspectorEffectFixture* effect_fixture = nullptr;

std::unique_ptr<format::Processor> create_inspector_synth_fixture() {
    return std::make_unique<InspectorSynthFixture>();
}

std::unique_ptr<format::Processor> create_inspector_effect_fixture() {
    auto result = std::make_unique<InspectorEffectFixture>();
    effect_fixture = result.get();
    return result;
}

}  // namespace

// Friend accessor: reaches StandaloneApp's private render seam so the test can
// prepare + drive it without start()ing a real audio device. Declared a friend
// in standalone.hpp (mirrors the @internal hook precedent).
namespace pulp::format {
struct StandaloneRenderTestAccess {
    static void ensure_processor(StandaloneApp& app) {
        if (!app.processor_) {
            app.processor_ = app.factory_();
            app.processor_->set_state_store(&app.store_);
            app.processor_->define_parameters(app.store_);
        }
    }
    static void prepare(StandaloneApp& app) { app.prepare_render_state(); }
    static void init_program_change(StandaloneApp& app) {
        app.init_program_change();
    }
    static void push_hardware_midi(StandaloneApp& app, const midi::MidiEvent& e) {
        (void)app.hardware_midi_queue_.try_push(e);
    }
    static state::PresetManager* manager(StandaloneApp& app) {
        return app.preset_manager_.get();
    }
    static state::PresetLibrary* library(StandaloneApp& app) {
        return app.preset_library_.get();
    }
    static void render(StandaloneApp& app,
                       const audio::BufferView<const float>& input,
                       audio::BufferView<float>& output,
                       const audio::CallbackContext& ctx) {
        app.render_audio_block(input, output, ctx);
    }
    static void create_panels(StandaloneApp& app, const StandaloneConfig& config) {
        app.create_panels(config);
    }
    static std::size_t panel_count(const StandaloneApp& app) {
        return app.panels_.size();
    }
    static void stop(StandaloneApp& app) {
        app.stop();
    }
};
}  // namespace pulp::format

TEST_CASE("Standalone render_audio_block is allocation/lock-free",
          "[standalone][format][rt-safety]") {
    using pulp::format::StandaloneRenderTestAccess;

    constexpr int kFrames = 256;

    format::StandaloneConfig cfg;
    cfg.sample_rate = 48000.0;
    cfg.buffer_size = kFrames;
    cfg.output_channels = 2;
    cfg.input_channels = 2;
    cfg.persist_settings = false;       // no ApplicationProperties I/O in a test
    cfg.transport_playing = false;      // skip the transport-clock atomic advance
    cfg.route_test_signal_to_output = false;

    format::StandaloneApp app(create_rt_effect);
    app.set_config(cfg);
    StandaloneRenderTestAccess::ensure_processor(app);
    StandaloneRenderTestAccess::prepare(app);

    // Test-owned input / output storage; deinterleaved stereo.
    std::array<float, kFrames> in_l{};
    std::array<float, kFrames> in_r{};
    std::array<float, kFrames> out_l{};
    std::array<float, kFrames> out_r{};
    for (int n = 0; n < kFrames; ++n) {
        in_l[static_cast<std::size_t>(n)] = 0.1f;
        in_r[static_cast<std::size_t>(n)] = -0.1f;
    }
    const float* in_ptrs[2] = {in_l.data(), in_r.data()};
    float* out_ptrs[2] = {out_l.data(), out_r.data()};
    audio::BufferView<const float> input(in_ptrs, 2, kFrames);
    audio::BufferView<float> output(out_ptrs, 2, kFrames);

    audio::CallbackContext ctx;
    ctx.sample_rate = 48000.0;
    ctx.buffer_size = kFrames;
    ctx.sample_position = 0;

    // Warm-up: prime the meter bridges / output probe steady state.
    StandaloneRenderTestAccess::render(app, input, output, ctx);
    StandaloneRenderTestAccess::render(app, input, output, ctx);

    std::size_t allocation_count = 0;
    {
        pulp::test::ScopedRtProcessProbe probe;
        StandaloneRenderTestAccess::render(app, input, output, ctx);
        allocation_count = probe.allocation_count();
    }
    REQUIRE(allocation_count == 0);

    // Sanity: the effect actually produced output (gain default 1.0).
    REQUIRE(out_l[0] == 0.1f);
    REQUIRE(out_r[0] == -0.1f);
}

TEST_CASE("Standalone projects per-block host time into ProcessContext",
          "[standalone][host-time]") {
    using pulp::format::StandaloneRenderTestAccess;
    format::StandaloneConfig cfg;
    cfg.sample_rate = 48'000.0;
    cfg.buffer_size = 256;
    cfg.input_channels = 0;
    cfg.output_channels = 1;
    cfg.transport_playing = false;
    cfg.persist_settings = false;
    format::StandaloneApp app(create_host_time_probe);
    app.set_config(cfg);
    StandaloneRenderTestAccess::ensure_processor(app);
    StandaloneRenderTestAccess::prepare(app);
    std::array<float, 256> rendered{};
    float* output_ptrs[] = {rendered.data()};
    audio::BufferView<const float> input;
    audio::BufferView<float> output(output_ptrs, 1, rendered.size());

    audio::CallbackContext valid{.sample_rate = 48'000.0,
                                 .buffer_size = 256,
                                 .host_time_ns = 123456789,
                                 .host_time_valid = true};
    StandaloneRenderTestAccess::render(app, input, output, valid);
    REQUIRE(host_time_probe->last_host_time_ns == 123456789);
    REQUIRE(host_time_probe->last_host_time_valid);

    audio::CallbackContext invalid{
        .sample_rate = 48'000.0, .buffer_size = 128, .host_time_ns = 0, .host_time_valid = false};
    output = audio::BufferView<float>(output_ptrs, 1, 128);
    StandaloneRenderTestAccess::render(app, input, output, invalid);
    REQUIRE(host_time_probe->last_host_time_ns == 0);
    REQUIRE_FALSE(host_time_probe->last_host_time_valid);
    REQUIRE(host_time_probe->last_num_samples == 128);
}

TEST_CASE("Standalone inspector synth note is audible and release-bounded",
          "[standalone][inspect][test-input][synth]") {
    using pulp::format::StandaloneRenderTestAccess;
    constexpr int kFrames = 128;
    constexpr float kVoiceLevel = 0.25f;

    format::StandaloneConfig cfg;
    cfg.sample_rate = 48'000.0;
    cfg.buffer_size = kFrames;
    cfg.input_channels = 0;
    cfg.output_channels = 1;
    cfg.transport_playing = false;
    cfg.persist_settings = false;

    format::StandaloneApp app(create_inspector_synth_fixture);
    app.set_config(cfg);
    StandaloneRenderTestAccess::ensure_processor(app);
    StandaloneRenderTestAccess::prepare(app);
    REQUIRE(app.test_input_host().inject_note({
                .kind = format::detail::StandaloneTestMidiKind::NoteOn,
                .channel = 1,
                .note = 64,
                .velocity = 100,
            }) == format::detail::StandaloneTestInputResult::Applied);
    app.test_input_host().release_test_input();

    std::array<float, kFrames> rendered{};
    float* output_ptrs[] = {rendered.data()};
    audio::BufferView<const float> input;
    audio::BufferView<float> output(output_ptrs, 1, kFrames);
    audio::CallbackContext context{.sample_rate = 48'000.0,
                                   .buffer_size = kFrames};
    StandaloneRenderTestAccess::render(app, input, output, context);

    const auto peak = *std::max_element(rendered.begin(), rendered.end());
    REQUIRE(peak == kVoiceLevel);
    REQUIRE(rendered.front() == kVoiceLevel);
    REQUIRE(rendered.back() == 0.0f);

    rendered.fill(1.0f);
    StandaloneRenderTestAccess::render(app, input, output, context);
    REQUIRE(std::all_of(rendered.begin(), rendered.end(),
                        [](float sample) { return sample == 0.0f; }));
}

TEST_CASE("Standalone inspector effect transforms test audio and direct routing still processes MIDI",
          "[standalone][inspect][test-input][effect][routing]") {
    using pulp::format::StandaloneRenderTestAccess;
    constexpr int kFrames = 256;
    constexpr float kInputPeak = 0.1f;
    constexpr float kEffectPeak = kInputPeak * 2.0f;

    format::StandaloneConfig cfg;
    cfg.sample_rate = 48'000.0;
    cfg.buffer_size = kFrames;
    cfg.input_channels = 1;
    cfg.output_channels = 1;
    cfg.transport_playing = false;
    cfg.persist_settings = false;
    cfg.route_test_signal_to_output = false;

    effect_fixture = nullptr;
    format::StandaloneApp app(create_inspector_effect_fixture);
    app.set_config(cfg);
    StandaloneRenderTestAccess::ensure_processor(app);
    REQUIRE(effect_fixture != nullptr);
    app.test_signal().set_config({.type = format::TestSignalType::sine,
                                  .sine_frequency_hz = 750.0f,
                                  .sine_amplitude = kInputPeak});
    StandaloneRenderTestAccess::prepare(app);

    std::array<float, kFrames> input_storage{};
    std::array<float, kFrames> rendered{};
    const float* input_ptrs[] = {input_storage.data()};
    float* output_ptrs[] = {rendered.data()};
    audio::BufferView<const float> input(input_ptrs, 1, kFrames);
    audio::BufferView<float> output(output_ptrs, 1, kFrames);
    audio::CallbackContext context{.sample_rate = 48'000.0,
                                   .buffer_size = kFrames};

    StandaloneRenderTestAccess::render(app, input, output, context);
    const auto transformed_peak = *std::max_element(rendered.begin(), rendered.end());
    REQUIRE(transformed_peak > kEffectPeak - 0.001f);
    REQUIRE(transformed_peak < kEffectPeak + 0.001f);

    cfg.route_test_signal_to_output = true;
    app.set_config(cfg);
    REQUIRE(app.test_input_host().inject_note({
                .kind = format::detail::StandaloneTestMidiKind::NoteOn,
                .channel = 1,
                .note = 60,
                .velocity = 100,
            }) == format::detail::StandaloneTestInputResult::Applied);
    rendered.fill(0.0f);
    StandaloneRenderTestAccess::render(app, input, output, context);
    const auto direct_peak = *std::max_element(rendered.begin(), rendered.end());
    REQUIRE(effect_fixture->saw_midi);
    REQUIRE(direct_peak > kInputPeak - 0.001f);
    REQUIRE(direct_peak < kInputPeak + 0.001f);
    REQUIRE(direct_peak < transformed_peak);
}

namespace {
class PanicStandaloneProcessor final : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        return {
            .name = "StandalonePanicFixture",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.standalone-panic",
            .version = "1.0.0",
            .category = format::PluginCategory::Effect,
            .input_buses = {{"In", 2}},
            .output_buses = {{"Out", 2}},
        };
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override {}
    void on_panic(format::PanicMode mode) override {
        ++panic_calls;
        last_mode = mode;
    }
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const format::ProcessContext&) override {}
    int panic_calls = 0;
    format::PanicMode last_mode = format::PanicMode::release;
};
PanicStandaloneProcessor* g_panic_standalone = nullptr;
std::unique_ptr<format::Processor> create_panic_standalone() {
    auto p = std::make_unique<PanicStandaloneProcessor>();
    g_panic_standalone = p.get();
    return p;
}
} // namespace

TEST_CASE("Standalone services panic requests as a voice reset without MIDI out",
          "[standalone][format][panic]") {
    using pulp::format::StandaloneRenderTestAccess;
    constexpr int kFrames = 128;

    format::StandaloneConfig cfg;
    cfg.sample_rate = 48000.0;
    cfg.buffer_size = kFrames;
    cfg.output_channels = 2;
    cfg.input_channels = 2;
    cfg.persist_settings = false;
    cfg.transport_playing = false;
    cfg.route_test_signal_to_output = false;

    format::StandaloneApp app(create_panic_standalone);
    app.set_config(cfg);
    StandaloneRenderTestAccess::ensure_processor(app);
    REQUIRE(g_panic_standalone != nullptr);
    // Before the render state is prepared nothing services requests.
    CHECK_FALSE(g_panic_standalone->panic_capabilities().serviced);
    StandaloneRenderTestAccess::prepare(app);
    CHECK(g_panic_standalone->panic_capabilities().serviced);
    CHECK_FALSE(g_panic_standalone->panic_capabilities().midi_out);

    std::array<float, kFrames> in_l{}, in_r{}, out_l{}, out_r{};
    const float* in_ptrs[2] = {in_l.data(), in_r.data()};
    float* out_ptrs[2] = {out_l.data(), out_r.data()};
    audio::BufferView<const float> input(in_ptrs, 2, kFrames);
    audio::BufferView<float> output(out_ptrs, 2, kFrames);
    audio::CallbackContext ctx;
    ctx.sample_rate = 48000.0;
    ctx.buffer_size = kFrames;
    ctx.sample_position = 0;

    StandaloneRenderTestAccess::render(app, input, output, ctx);
    CHECK(g_panic_standalone->panic_calls == 0);

    g_panic_standalone->request_panic(format::PanicMode::release);
    StandaloneRenderTestAccess::render(app, input, output, ctx);
    CHECK(g_panic_standalone->panic_calls == 1);
    CHECK(g_panic_standalone->last_mode == format::PanicMode::release);
    StandaloneRenderTestAccess::render(app, input, output, ctx);
    CHECK(g_panic_standalone->panic_calls == 1);
}

namespace {

class ProgramChangeSynth final : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor d;
        d.name = "ProgramStandalone";
        d.manufacturer = "PulpTest";
        d.bundle_id = "com.pulp.test.standalone.program";
        d.version = "1.0.0";
        d.category = format::PluginCategory::Instrument;
        d.input_buses.clear();
        d.accepts_midi = true;
        d.supports_program_change = opt_in;
        return d;
    }
    void define_parameters(state::StateStore& store) override {
        store.add_parameter({.id = 1, .name = "Gain", .range = {-60.0f, 12.0f, 0.0f, 0.0f}});
    }
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>& out, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const format::ProcessContext&) override {
        out.clear();
    }
    static inline bool opt_in = true;
};
std::unique_ptr<format::Processor> make_program_synth() {
    return std::make_unique<ProgramChangeSynth>();
}

void write_preset_file(const std::filesystem::path& file, float gain) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream out(file);
    out << "{\"parameters\":{\"Gain\":" << gain << "}}";
}

} // namespace

TEST_CASE(
    "Standalone: a Program Change loads on the main-thread service, never in the render callback",
    "[standalone][format][preset][program]") {
    using pulp::format::StandaloneRenderTestAccess;
    using namespace std::chrono_literals;
    pulp::test::PresetTestSandbox sandbox("pulp-standalone-program");
    ProgramChangeSynth::opt_in = true;

    constexpr int kFrames = 128;
    format::StandaloneConfig cfg;
    cfg.sample_rate = 48000.0;
    cfg.buffer_size = kFrames;
    cfg.output_channels = 2;
    cfg.input_channels = 0;
    cfg.persist_settings = false;
    cfg.transport_playing = false;

    format::StandaloneApp app(make_program_synth);
    app.set_config(cfg);
    StandaloneRenderTestAccess::ensure_processor(app);
    StandaloneRenderTestAccess::init_program_change(app);
    auto* manager = StandaloneRenderTestAccess::manager(app);
    auto* library = StandaloneRenderTestAccess::library(app);
    REQUIRE(manager != nullptr);
    REQUIRE(library != nullptr);

    const auto factory = sandbox.root / "factory";
    write_preset_file(factory / "Loud.json", 6.0f);
    write_preset_file(factory / "Quiet.json", -20.0f);
    manager->set_factory_presets_dir(factory);
    library->refresh();
    REQUIRE(library->program_of("factory:Quiet") == state::BankProgram{0, 1});

    StandaloneRenderTestAccess::prepare(app);
    std::array<float, kFrames> out_l{};
    std::array<float, kFrames> out_r{};
    float* out_ptrs[2] = {out_l.data(), out_r.data()};
    const float* in_ptrs[1] = {nullptr};
    audio::BufferView<const float> input(in_ptrs, 0, kFrames);
    audio::BufferView<float> output(out_ptrs, 2, kFrames);
    audio::CallbackContext ctx;
    ctx.sample_rate = 48000.0;
    ctx.buffer_size = kFrames;

    // Warm up, then send Bank Select 0 + Program Change 1 as hardware MIDI.
    StandaloneRenderTestAccess::render(app, input, output, ctx);
    StandaloneRenderTestAccess::push_hardware_midi(app, midi::MidiEvent::cc(0, 0, 0));
    StandaloneRenderTestAccess::push_hardware_midi(app, midi::MidiEvent::cc(0, 32, 0));
    StandaloneRenderTestAccess::push_hardware_midi(app,
                                                   {choc::midi::ShortMessage(0xC0, 1, 0), 0, 0.0});

    std::size_t allocations = 0;
    {
        pulp::test::ScopedRtProcessProbe probe;
        StandaloneRenderTestAccess::render(app, input, output, ctx);
        allocations = probe.allocation_count();
    }
    REQUIRE(allocations == 0);
    REQUIRE(app.state().get_value(1) == 0.0f); // the render callback loaded nothing

    const auto t0 = std::chrono::steady_clock::now();
    app.service_program_changes(t0);
    REQUIRE(app.state().get_value(1) == -20.0f);
    REQUIRE(manager->current_preset_name() == "Quiet");

    // Throttled: a request inside the 33 ms window waits for the next tick.
    StandaloneRenderTestAccess::push_hardware_midi(app,
                                                   {choc::midi::ShortMessage(0xC0, 0, 0), 0, 0.0});
    StandaloneRenderTestAccess::render(app, input, output, ctx);
    app.service_program_changes(t0 + 10ms);
    REQUIRE(app.state().get_value(1) == -20.0f);
    app.service_program_changes(t0 + 50ms);
    REQUIRE(app.state().get_value(1) == 6.0f);
}

TEST_CASE("Standalone: a plug-in that does not opt in has no program-change objects",
          "[standalone][format][preset][program]") {
    using pulp::format::StandaloneRenderTestAccess;
    pulp::test::PresetTestSandbox sandbox("pulp-standalone-program-off");
    ProgramChangeSynth::opt_in = false;
    format::StandaloneApp app(make_program_synth);
    StandaloneRenderTestAccess::ensure_processor(app);
    StandaloneRenderTestAccess::init_program_change(app);
    REQUIRE(StandaloneRenderTestAccess::library(app) == nullptr);
    app.service_program_changes(); // a no-op, not a crash
    ProgramChangeSynth::opt_in = true;
}

namespace {

// A panel that records what the standalone asks of it and, on the audio
// thread, appends one note-off the way a panel recovers a release it could
// not queue.
struct PanelRecord {
    int created = 0;
    int drains = 0;
    int last_frame_count = 0;
    int shutdowns = 0;
    int destroyed = 0;
    bool sink_accepts = false;
};
PanelRecord panel_record;

class RecordingPanel final : public format::StandalonePanel {
  public:
    explicit RecordingPanel(const format::StandalonePanelContext& context) {
        ++panel_record.created;
        // The sink is the standalone's UI MIDI queue.
        panel_record.sink_accepts =
            context.midi_sink && context.midi_sink(midi::MidiEvent::note_on(0, 60, 100));
    }
    ~RecordingPanel() override {
        ++panel_record.destroyed;
    }
    std::string menu_title() const override {
        return "Recording Panel";
    }
    char shortcut() const override {
        return 'k';
    }
    bool toggle() override {
        return true;
    }
    bool is_visible() const override {
        return false;
    }
    void set_primary_window(void*) override {}
    void drain_midi_into(midi::MidiBuffer& midi, int frame_count) noexcept override {
        ++panel_record.drains;
        panel_record.last_frame_count = frame_count;
        auto off = midi::MidiEvent::note_off(0, 60);
        off.sample_offset = frame_count - 1;
        (void)midi.add(off);
    }
    void shutdown() noexcept override {
        ++panel_record.shutdowns;
    }
};

std::unique_ptr<format::StandalonePanel>
make_recording_panel(const format::StandalonePanelContext& context) {
    return std::make_unique<RecordingPanel>(context);
}

std::unique_ptr<format::StandalonePanel> make_no_panel(const format::StandalonePanelContext&) {
    return nullptr;
}

struct PanelFactoryReset {
    PanelFactoryReset() {
        format::detail::reset_standalone_panel_factories_for_testing();
        panel_record = {};
    }
    ~PanelFactoryReset() {
        format::detail::reset_standalone_panel_factories_for_testing();
    }
};

// Counts the note-offs the processor receives.
class MidiCountingProcessor final : public format::Processor {
  public:
    static inline int note_offs = 0;
    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor d;
        d.name = "StandalonePanelMidi";
        d.bundle_id = "com.pulp.test.standalone-panel-midi";
        d.accepts_midi = true;
        d.output_buses = {{"Audio Out", 2}};
        return d;
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>& output, const audio::BufferView<const float>&,
                 midi::MidiBuffer& midi_in, midi::MidiBuffer&,
                 const format::ProcessContext&) override {
        output.clear();
        for (const auto& event : midi_in)
            if (event.is_note_off())
                ++note_offs;
    }
};

std::unique_ptr<format::Processor> create_midi_counting() {
    return std::make_unique<MidiCountingProcessor>();
}

} // namespace

TEST_CASE("standalone panel factories install once and build panels in order",
          "[standalone][format][standalone-panel]") {
    PanelFactoryReset reset;
    CHECK_FALSE(format::detail::install_standalone_panel_factory(nullptr));
    REQUIRE(format::detail::install_standalone_panel_factory(&make_no_panel));
    REQUIRE(format::detail::install_standalone_panel_factory(&make_recording_panel));
    // Installing the same factory again adds nothing.
    REQUIRE(format::detail::install_standalone_panel_factory(&make_recording_panel));

    format::StandaloneConfig config;
    const format::StandalonePanelContext context{config, {}};
    const auto panels = format::detail::create_standalone_panels(context);
    // The factory that declined contributes nothing; the other builds one.
    REQUIRE(panels.size() == 1);
    CHECK(panel_record.created == 1);
    CHECK(panels[0]->menu_title() == "Recording Panel");
}

TEST_CASE("the standalone drains its panels on the audio thread and shuts them down after audio",
          "[standalone][format][standalone-panel][rt-safety]") {
    using pulp::format::StandaloneRenderTestAccess;
    PanelFactoryReset reset;
    REQUIRE(format::detail::install_standalone_panel_factory(&make_recording_panel));
    MidiCountingProcessor::note_offs = 0;
    constexpr int kFrames = 128;

    format::StandaloneConfig cfg;
    cfg.sample_rate = 48000.0;
    cfg.buffer_size = kFrames;
    cfg.output_channels = 2;
    cfg.input_channels = 0;
    cfg.persist_settings = false;
    cfg.transport_playing = false;
    cfg.route_test_signal_to_output = false;

    format::StandaloneApp app(create_midi_counting);
    app.set_config(cfg);
    StandaloneRenderTestAccess::ensure_processor(app);
    StandaloneRenderTestAccess::create_panels(app, cfg);
    REQUIRE(StandaloneRenderTestAccess::panel_count(app) == 1);
    CHECK(panel_record.sink_accepts);
    StandaloneRenderTestAccess::prepare(app);

    std::array<float, kFrames> out_l{};
    std::array<float, kFrames> out_r{};
    float* out_ptrs[2] = {out_l.data(), out_r.data()};
    audio::BufferView<const float> input;
    audio::BufferView<float> output(out_ptrs, 2, kFrames);
    audio::CallbackContext ctx;
    ctx.sample_rate = 48000.0;
    ctx.buffer_size = kFrames;

    StandaloneRenderTestAccess::render(app, input, output, ctx);
    StandaloneRenderTestAccess::render(app, input, output, ctx);
    std::size_t allocations = 0;
    {
        pulp::test::ScopedRtProcessProbe probe;
        StandaloneRenderTestAccess::render(app, input, output, ctx);
        allocations = probe.allocation_count();
    }
    CHECK(allocations == 0);
    CHECK(panel_record.drains == 3);
    CHECK(panel_record.last_frame_count == kFrames);
    // Each block's appended note-off reached the processor.
    CHECK(MidiCountingProcessor::note_offs == 3);

    StandaloneRenderTestAccess::stop(app);
    CHECK(panel_record.shutdowns == 1);
    CHECK(panel_record.destroyed == 1);
    CHECK(StandaloneRenderTestAccess::panel_count(app) == 0);
}

TEST_CASE("Standalone direct test tone preserves samples across callback sizes",
          "[standalone][format][test-input][routing]") {
    using format::StandaloneRenderTestAccess;
    constexpr int frames = 4097;
    constexpr float frequency = 997.0f;
    constexpr float amplitude = 0.25f;
    constexpr double tolerance = 1.0e-6;
    for (double rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        CAPTURE(rate);
        auto render = [&](bool partitioned, bool direct, bool repeat = false) {
            format::StandaloneConfig cfg;
            cfg.sample_rate = rate;
            cfg.buffer_size = frames;
            cfg.input_channels = 2;
            cfg.output_channels = 2;
            cfg.persist_settings = false;
            cfg.transport_playing = false;
            cfg.route_test_signal_to_output = direct;
            format::StandaloneApp app(create_rt_effect);
            app.set_config(cfg);
            StandaloneRenderTestAccess::ensure_processor(app);
            StandaloneRenderTestAccess::prepare(app);
            app.test_signal().reset();
            app.test_signal().set_config({format::TestSignalType::sine, frequency, amplitude});
            std::array<std::vector<float>, 2> result;
            for (auto& channel : result)
                channel.resize(frames);
            constexpr int sizes[] = {0, 1, 7, 31, 256, 3, 1024, 0, 1, 511};
            for (int pass = 0; pass < (repeat ? 2 : 1); ++pass) {
                app.test_signal().reset();
                int position = 0;
                std::size_t step = 0;
                while (position < frames) {
                    const int count =
                        partitioned ? std::min(sizes[step++ % std::size(sizes)], frames - position)
                                    : frames;
                    float* pointers[] = {result[0].data() + position, result[1].data() + position};
                    audio::BufferView<float> output(pointers, 2, static_cast<std::size_t>(count));
                    audio::BufferView<const float> input;
                    audio::CallbackContext context{.sample_rate = rate, .buffer_size = count};
                    StandaloneRenderTestAccess::render(app, input, output, context);
                    position += count;
                }
            }
            return result;
        };
        const auto whole = render(false, true);
        const auto split = render(true, true);
        const auto input_routed = render(true, false);
        const auto reset = render(true, true, true);
        double reference_error = 0.0;
        double partition_error = 0.0;
        double routing_error = 0.0;
        double reset_error = 0.0;
        for (int sample = 0; sample < frames; ++sample) {
            const double expected =
                amplitude * std::sin(2.0 * 3.14159265358979323846 * frequency * sample / rate);
            for (std::size_t channel = 0; channel < whole.size(); ++channel) {
                const auto n = static_cast<std::size_t>(sample);
                reference_error = std::max(reference_error, std::abs(whole[channel][n] - expected));
                partition_error = std::max(partition_error,
                                           std::abs(double(whole[channel][n] - split[channel][n])));
                routing_error = std::max(
                    routing_error, std::abs(double(split[channel][n] - input_routed[channel][n])));
                reset_error =
                    std::max(reset_error, std::abs(double(split[channel][n] - reset[channel][n])));
            }
        }
        CAPTURE(reference_error, partition_error, routing_error, reset_error);
        CHECK(reference_error < tolerance);
        CHECK(partition_error == 0.0);
        CHECK(routing_error == 0.0);
        CHECK(reset_error == 0.0);
    }
}
