// Test: Verify the PULP_CLAP_PLUGIN() macro generates a valid CLAP entry
// This doesn't create a real .clap bundle — it just validates the generated
// symbols and factory can be called programmatically.

#include "support/state_keeper_scenarios.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <pulp/format/editor_host.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/ara.hpp>
#include <pulp/format/clap_entry.hpp>
#include <pulp/format/clap_adapter.hpp>
#if PULP_FORMAT_LEGACY_VIEW
#include "../core/format/src/clap_legacy_gui_state.hpp"
#endif
#include "../examples/pulp-gain/pulp_gain.hpp"
#include <pulp/format/host_quirks.hpp>
#include <pulp/runtime/log_sink.hpp>
#include <algorithm>
#include <memory>
#include <clap/ext/preset-load.h>
#include <clap/ext/note-name.h>
#include <clap/ext/remote-controls.h>
#include <array>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <functional>
#include <semaphore>
#include <string>
#include <stdexcept>
#include <thread>
#include <chrono>
#include <tuple>
#include <vector>

// Minimal test processor
namespace test_clap {

class TestProcessor;
inline TestProcessor* g_last_processor = nullptr;

class TestProcessor : public pulp::format::Processor {
public:
    TestProcessor() { g_last_processor = this; }
    std::function<void()> during_process;
    bool normalize_gain_writes = false;
    pulp::state::ListenerToken normalizer;

    // Note names a test can publish after the plugin is created, so the
    // note-name extension can be exercised against a live adapter.
    std::vector<pulp::format::NoteName> published_note_names;
    std::vector<pulp::format::NoteName> note_names() const override {
        return published_note_names;
    }

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "TestClap",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.clap",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Audio In", 2}},
            .output_buses = {{"Audio Out", 2}},
            .accepts_midi = true,
            .produces_midi = true,
            .tail_samples = -1,
            .supported_bus_layouts = {
                {.inputs = {2}, .outputs = {2}, .name = "Stereo"},
                {.inputs = {1}, .outputs = {1}, .name = "Mono"},
            },
        };
    }
    void define_parameters(pulp::state::StateStore& store) override {
        normalizer = store.add_listener(
            [this, &store](pulp::state::ParamID id, float value) {
                if (normalize_gain_writes && id == 1 && value == 8.0f)
                    store.set_value_rt(id, 7.0f);
            },
            pulp::state::ListenerThread::Audio);
        store.add_group({.id = 10, .name = "Oscillators"});
        store.add_group({.id = 11, .name = "Wavetable 1", .parent_id = 10});
        store.add_group({.id = 12, .name = std::string(1100, 'x')});
        store.add_group({.id = 20, .name = "Cycle A", .parent_id = 21});
        store.add_group({.id = 21, .name = "Cycle B", .parent_id = 20});
        store.add_parameter({.id = 1, .name = "Gain", .unit = "dB",
                             .range = {-60.0f, 24.0f, 0.0f, 0.1f},
                             .group_id = 11});
        store.add_parameter({.id = 2, .name = "Mode", .unit = "",
                             .range = {0.0f, 2.0f, 0.0f, 1.0f},
                             .group_id = 999,
                             .kind = pulp::state::ParamKind::Enum,
                             .value_labels = {"Clean", "Warm", "Hot"}});
        store.add_parameter({.id = 3, .name = "Mix", .unit = "%",
                             .range = {0.0f, 100.0f, 50.0f, 0.5f},
                             .group_id = 12});

        pulp::state::ParamInfo quality{.id = 4, .name = "Quality", .unit = "",
                                       .range = {0.0f, 1.0f, 0.75f, 0.01f}};
        quality.to_string = [](float value) {
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "quality=%.2f", value);
            return std::string(buffer);
        };
        // Inverse of to_string: parse the number after "quality=". A bare
        // numeric parser (the fallback) rejects this string outright because it
        // starts with 'q', so it is a clean discriminator that from_string is
        // actually invoked by params_text_to_value.
        quality.from_string = [](const std::string& s) -> float {
            const auto pos = s.find('=');
            if (pos == std::string::npos)
                return std::numeric_limits<float>::quiet_NaN();
            return static_cast<float>(std::atof(s.c_str() + pos + 1));
        };
        store.add_parameter(quality);
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    int latency_samples() const override { return 128; }
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        if (during_process)
            during_process();
        for (std::size_t ch = 0; ch < out.num_channels() && ch < in.num_channels(); ++ch) {
            auto ic = in.channel(ch);
            auto oc = out.channel(ch);
            for (std::size_t i = 0; i < out.num_samples(); ++i) oc[i] = ic[i];
        }
    }

    // When set, the processor's own bytes also carry the gain value and
    // restore it, so the host state may leave the parameter store out.
    bool owns_parameters = false;
    bool plugin_state_carries_parameters() const override {
        return owns_parameters;
    }

    std::vector<uint8_t> serialize_plugin_state() const override {
        if (throw_on_serialize)
            throw std::runtime_error("test save failure");
        std::vector<uint8_t> bytes(plugin_state.begin(), plugin_state.end());
        if (owns_parameters) {
            const float gain = state().get_value(1);
            const auto* raw = reinterpret_cast<const uint8_t*>(&gain);
            bytes.insert(bytes.end(), raw, raw + sizeof(gain));
        }
        return bytes;
    }

    bool deserialize_plugin_state(std::span<const uint8_t> data) override {
        if (owns_parameters && data.size() >= sizeof(float)) {
            float gain;
            std::memcpy(&gain, data.data() + data.size() - sizeof(gain), sizeof(gain));
            state().set_value(1, gain);
            data = data.first(data.size() - sizeof(gain));
        }
        plugin_state.assign(data.begin(), data.end());
        if (plugin_state.starts_with("display="))
            state().set_parameter_display_name(1, plugin_state.substr(8));
        return true;
    }

    std::string plugin_state;
    bool throw_on_serialize = false;
};

inline std::unique_ptr<pulp::format::Processor> create_test() {
    return std::make_unique<TestProcessor>();
}

class RemoteControlsProcessor : public pulp::format::Processor {
public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "RemoteControlsClap",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.clap.remote-controls",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Audio In", 2}},
            .output_buses = {{"Audio Out", 2}},
        };
    }

    void define_parameters(pulp::state::StateStore& store) override {
        store.add_group({.id = 10, .name = "Oscillator"});
        store.add_parameter({.id = 200, .name = "Input Gain",
                             .range = {0.0f, 1.0f, 0.5f}});
        store.add_parameter({.id = 201, .name = "Output Gain",
                             .range = {0.0f, 1.0f, 0.5f}});

        for (int i = 0; i < 9; ++i) {
            pulp::state::ParamInfo info;
            info.id = static_cast<pulp::state::ParamID>(100 + i);
            info.name = "Osc " + std::to_string(i + 1);
            info.range = {0.0f, 1.0f, 0.0f};
            info.group_id = 10;
            store.add_parameter(info);
        }
    }

    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&,
                 const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
};

inline std::unique_ptr<pulp::format::Processor> create_remote_controls_test() {
    return std::make_unique<RemoteControlsProcessor>();
}

} // namespace test_clap

namespace {

using Catch::Matchers::WithinAbs;

class ScopedEnv {
public:
    explicit ScopedEnv(std::string name) : name_(std::move(name)) {
        if (const char* prev = std::getenv(name_.c_str())) {
            prev_ = std::string(prev);
        }
    }

    ~ScopedEnv() {
        if (prev_) {
#if defined(_WIN32)
            _putenv_s(name_.c_str(), prev_->c_str());
#else
            ::setenv(name_.c_str(), prev_->c_str(), /*overwrite=*/1);
#endif
        } else {
#if defined(_WIN32)
            _putenv_s(name_.c_str(), "");
#else
            ::unsetenv(name_.c_str());
#endif
        }
    }

    void set(const std::string& value) {
#if defined(_WIN32)
        _putenv_s(name_.c_str(), value.c_str());
#else
        ::setenv(name_.c_str(), value.c_str(), /*overwrite=*/1);
#endif
    }

    void unset() {
#if defined(_WIN32)
        _putenv_s(name_.c_str(), "");
#else
        ::unsetenv(name_.c_str());
#endif
    }

private:
    std::string name_;
    std::optional<std::string> prev_;
};

// RAII guard: force a comma-decimal global C locale for the test body, then
// restore. Tries a few common comma-decimal locale names; reports whether the
// installed locale actually produced a comma decimal so the test can decide
// whether the C-locale assertions are meaningful on this box.
class ScopedCommaLocale {
public:
    ScopedCommaLocale() {
        const char* prev = std::setlocale(LC_NUMERIC, nullptr);
        if (prev) prev_ = prev;
        for (const char* name : {"de_DE.UTF-8", "de_DE", "fr_FR.UTF-8",
                                 "fr_FR", "nl_NL.UTF-8", "nl_NL"}) {
            if (std::setlocale(LC_NUMERIC, name)) {
                // Only accept a locale that genuinely uses a comma decimal
                // point; otherwise keep trying so the test's strict assertions
                // are meaningful (or comma_decimal() ends up false → skipped).
                if (std::localeconv()->decimal_point[0] == ',') {
                    comma_decimal_ = true;
                    break;
                }
            }
        }
    }
    ~ScopedCommaLocale() {
        if (!prev_.empty()) std::setlocale(LC_NUMERIC, prev_.c_str());
    }
    bool comma_decimal() const { return comma_decimal_; }

private:
    std::string prev_;
    bool comma_decimal_ = false;
};

// RAII guard for the global host-quirk policy so an assertion-throw mid-test
// can't leak the override into later test cases.
class ScopedHostQuirkPolicy {
public:
    explicit ScopedHostQuirkPolicy(pulp::format::QuirkFilter policy) {
        pulp::format::set_host_quirk_policy(policy);
    }
    ~ScopedHostQuirkPolicy() {
        pulp::format::set_host_quirk_policy(std::nullopt);
    }
};

// Swap the binary's single registered CLAP plugin to a different factory for
// the duration of a test, then restore. Mirrors how a single-plugin binary
// registers exactly one record; resets + re-registers + rebuilds the descriptor.
class ScopedClapFactory {
public:
    explicit ScopedClapFactory(pulp::format::ProcessorFactory factory)
        : previous_(pulp::format::clap_generic::g_clap_record_count > 0
                        ? pulp::format::clap_generic::g_clap_records[0].factory
                        : nullptr) {
        pulp::format::clap_generic::reset_clap_records_for_testing();
        pulp::format::clap_generic::register_clap_record(factory, /*publish_keyed=*/false);
        pulp::format::clap_generic::init_all_records();
    }
    ~ScopedClapFactory() {
        pulp::format::clap_generic::reset_clap_records_for_testing();
        if (previous_)
            pulp::format::clap_generic::register_clap_record(previous_, /*publish_keyed=*/false);
        pulp::format::clap_generic::init_all_records();
    }

private:
    pulp::format::ProcessorFactory previous_ = nullptr;
};

struct MemoryStream {
    std::vector<uint8_t> bytes;
    std::size_t read_offset = 0;
};

int64_t stream_write(const clap_ostream_t* stream, const void* buffer, uint64_t size) {
    auto* sink = static_cast<MemoryStream*>(stream->ctx);
    const auto* bytes = static_cast<const uint8_t*>(buffer);
    sink->bytes.insert(sink->bytes.end(), bytes, bytes + size);
    return static_cast<int64_t>(size);
}

int64_t stream_read(const clap_istream_t* stream, void* buffer, uint64_t size) {
    auto* source = static_cast<MemoryStream*>(stream->ctx);
    const auto remaining = source->bytes.size() - source->read_offset;
    const auto to_copy = remaining < size ? remaining : static_cast<std::size_t>(size);
    if (to_copy == 0) return 0;
    std::memcpy(buffer, source->bytes.data() + source->read_offset, to_copy);
    source->read_offset += to_copy;
    return static_cast<int64_t>(to_copy);
}

struct CappedStream {
    std::vector<uint8_t> bytes;
    uint64_t cap = 23;  // mirrors clap-validator's state-reproducibility-flush cap
};

int64_t stream_write_capped(const clap_ostream_t* stream, const void* buffer, uint64_t size) {
    auto* sink = static_cast<CappedStream*>(stream->ctx);
    const auto n = size < sink->cap ? size : sink->cap;
    const auto* bytes = static_cast<const uint8_t*>(buffer);
    sink->bytes.insert(sink->bytes.end(), bytes, bytes + n);
    return static_cast<int64_t>(n);
}

// Minimal fake clap_input_events that walks a std::vector<const clap_event_header_t*>.
struct EventList {
    std::vector<const clap_event_header_t*> events;
};
uint32_t events_size(const clap_input_events_t* in) {
    return static_cast<uint32_t>(static_cast<const EventList*>(in->ctx)->events.size());
}
const clap_event_header_t* events_get(const clap_input_events_t* in, uint32_t i) {
    return static_cast<const EventList*>(in->ctx)->events[i];
}

struct CapturedOutputEvents {
    struct alignas(std::max_align_t) EventBytes {
        std::array<std::byte, sizeof(clap_event_param_value_t)> data{};
    };
    std::vector<EventBytes> events;
    clap_output_events_t api{};
    bool fail_next = false;

    CapturedOutputEvents() {
        api.ctx = this;
        api.try_push = [](const clap_output_events_t* out,
                          const clap_event_header_t* event) -> bool {
            auto* self = static_cast<CapturedOutputEvents*>(out->ctx);
            if (self->fail_next) {
                self->fail_next = false;
                return false;
            }
            if (event->size > sizeof(EventBytes::data)) return false;
            self->events.emplace_back();
            std::memcpy(self->events.back().data.data(), event, event->size);
            return true;
        };
    }

    const clap_event_header_t* at(std::size_t index) const {
        return reinterpret_cast<const clap_event_header_t*>(
            events[index].data.data());
    }
};

struct ParamFlushHost {
    clap_host_t host{};
    clap_host_params_t params{};
    int flush_requests = 0;
    int callback_requests = 0;
    int rescan_requests = 0;
    clap_param_rescan_flags last_rescan_flags = 0;

    ParamFlushHost() {
        host.clap_version = CLAP_VERSION;
        host.host_data = this;
        host.name = "Pulp parameter flush test host";
        host.request_callback = [](const clap_host_t* host) {
            ++static_cast<ParamFlushHost*>(host->host_data)->callback_requests;
        };
        host.vendor = "Pulp";
        host.url = "https://pulp.audio";
        host.version = "1";
        host.get_extension = [](const clap_host_t* host, const char* id)
            -> const void* {
            auto* self = static_cast<ParamFlushHost*>(host->host_data);
            return std::strcmp(id, CLAP_EXT_PARAMS) == 0 ? &self->params : nullptr;
        };
        params.request_flush = [](const clap_host_t* host) {
            auto* self = static_cast<ParamFlushHost*>(host->host_data);
            ++self->flush_requests;
        };
        params.rescan = [](const clap_host_t* host,
                           clap_param_rescan_flags flags) {
            auto* self = static_cast<ParamFlushHost*>(host->host_data);
            ++self->rescan_requests;
            self->last_rescan_flags = flags;
        };
    }
};

} // namespace

// Generate the CLAP entry
PULP_CLAP_PLUGIN(test_clap::create_test)

TEST_CASE("PULP_CLAP_PLUGIN generates valid entry", "[clap][entry]") {
    REQUIRE(clap_entry.init != nullptr);
    REQUIRE(clap_entry.get_factory != nullptr);

    // Initialize — builds every registered plugin's descriptor.
    REQUIRE(clap_entry.init("test"));

    // Get factory
    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    REQUIRE(factory->get_plugin_count(factory) == 1);

    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);
    REQUIRE(std::string(desc->name) == "TestClap");
    REQUIRE(std::string(desc->id) == "com.pulp.test.clap");
    REQUIRE(std::string(desc->vendor) == "PulpTest");
    REQUIRE(factory->get_plugin_descriptor(factory, 1) == nullptr);
    REQUIRE(factory->create_plugin(factory, nullptr, "com.pulp.test.missing") == nullptr);
    REQUIRE(clap_entry.get_factory("not.a.clap.factory") == nullptr);

    clap_entry.deinit();
}

#if defined(__cpp_exceptions) && __cpp_exceptions
TEST_CASE("canonical parameter text contains author callback exceptions",
          "[clap][params][abi-guard]") {
    pulp::state::ParamInfo info{
        .id = 99, .name = "Throwing", .range = {0.0f, 1.0f, 0.5f}};
    info.to_string = [](float) -> std::string { throw std::runtime_error("format"); };
    info.from_string = [](const std::string&) -> float { throw std::runtime_error("parse"); };
    REQUIRE(pulp::format::format_parameter_text(info, 0.5f).empty());
    REQUIRE_FALSE(pulp::format::parse_parameter_text(info, "0.5").has_value());
}
#endif

TEST_CASE("CLAP entry exposes port, note, latency and tail extensions",
          "[clap][entry][ports]") {
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);

    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* audio_ports = static_cast<const clap_plugin_audio_ports_t*>(
        plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS));
    auto* note_ports = static_cast<const clap_plugin_note_ports_t*>(
        plugin->get_extension(plugin, CLAP_EXT_NOTE_PORTS));
    auto* latency = static_cast<const clap_plugin_latency_t*>(
        plugin->get_extension(plugin, CLAP_EXT_LATENCY));
    auto* tail = static_cast<const clap_plugin_tail_t*>(
        plugin->get_extension(plugin, CLAP_EXT_TAIL));
    auto* port_configs = static_cast<const clap_plugin_audio_ports_config_t*>(
        plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS_CONFIG));
    REQUIRE(audio_ports != nullptr);
    REQUIRE(note_ports != nullptr);
    REQUIRE(latency != nullptr);
    REQUIRE(tail != nullptr);
    REQUIRE(port_configs != nullptr);
    REQUIRE(plugin->get_extension(plugin, "pulp.unsupported") == nullptr);

    REQUIRE(audio_ports->count(plugin, true) == 1);
    REQUIRE(audio_ports->count(plugin, false) == 1);

    clap_audio_port_info_t input{};
    REQUIRE(audio_ports->get(plugin, 0, true, &input));
    REQUIRE(input.id == 0);
    REQUIRE(std::string(input.name) == "Audio In");
    REQUIRE(input.channel_count == 2);
    // Every port advertises 64-bit support (the adapter converts at the
    // boundary for f32-internal processors); PREFERS_64BITS is reserved for
    // descriptors that opt into native f64, which this test plugin does not.
    REQUIRE(input.flags ==
            (CLAP_AUDIO_PORT_IS_MAIN | CLAP_AUDIO_PORT_SUPPORTS_64BITS));
    REQUIRE(std::string(input.port_type) == CLAP_PORT_STEREO);

    clap_audio_port_info_t output{};
    REQUIRE(audio_ports->get(plugin, 0, false, &output));
    REQUIRE(output.id == 100);
    REQUIRE(std::string(output.name) == "Audio Out");
    REQUIRE(output.flags ==
            (CLAP_AUDIO_PORT_IS_MAIN | CLAP_AUDIO_PORT_SUPPORTS_64BITS));
    REQUIRE_FALSE(audio_ports->get(plugin, 1, true, &input));

    REQUIRE(port_configs->count(plugin) == 2);
    clap_audio_ports_config_t config{};
    REQUIRE(port_configs->get(plugin, 0, &config));
    REQUIRE(std::string(config.name) == "Stereo");
    REQUIRE(config.main_input_channel_count == 2);
    REQUIRE(config.main_output_channel_count == 2);
    REQUIRE(port_configs->get(plugin, 1, &config));
    REQUIRE(std::string(config.name) == "Mono");
    REQUIRE(config.main_input_channel_count == 1);
    REQUIRE(config.main_output_channel_count == 1);
    REQUIRE(port_configs->select(plugin, 1));
    REQUIRE(audio_ports->get(plugin, 0, true, &input));
    REQUIRE(input.channel_count == 1);
    REQUIRE(std::string(input.port_type) == CLAP_PORT_MONO);
    REQUIRE_FALSE(port_configs->select(plugin, 99));
    REQUIRE(port_configs->select(plugin, 0));

    REQUIRE(note_ports->count(plugin, true) == 1);
    REQUIRE(note_ports->count(plugin, false) == 1);
    clap_note_port_info_t note_input{};
    REQUIRE(note_ports->get(plugin, 0, true, &note_input));
    REQUIRE((note_input.supported_dialects & CLAP_NOTE_DIALECT_MIDI) != 0);
    REQUIRE(note_ports->get(plugin, 0, false, &note_input));

    REQUIRE(latency->get(plugin) == 128);
    REQUIRE(tail->get(plugin) == std::numeric_limits<uint32_t>::max());

    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("CLAP entry routes adapter-owned dynamic extensions through host callback",
          "[clap][entry][extensions][preset][ara]") {
    ScopedHostQuirkPolicy quirk_policy(pulp::format::kQuirkFilterOff);
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);

    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* preset = static_cast<const clap_plugin_preset_load_t*>(
        plugin->get_extension(plugin, CLAP_EXT_PRESET_LOAD));
    REQUIRE(preset != nullptr);
    REQUIRE(plugin->get_extension(plugin, CLAP_EXT_PRESET_LOAD_COMPAT) == preset);

    const void* ara = plugin->get_extension(plugin, pulp::format::kClapAraFactoryExtension);
#ifdef PULP_HAS_ARA
    auto* self = static_cast<pulp::format::clap_adapter::PulpClapPlugin*>(
        plugin->plugin_data);
    REQUIRE(ara != nullptr);
    REQUIRE(ara == pulp::format::ara_companion_factory_for(
                       self->ara_controller.get()));
#else
    REQUIRE(ara == nullptr);
#endif

    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("CLAP remote-controls extension exposes grouped parameter pages",
          "[clap][entry][remote-controls]") {
    ScopedClapFactory factory_scope(test_clap::create_remote_controls_test);
    ScopedHostQuirkPolicy quirk_policy(pulp::format::kQuirkFilterOff);
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);

    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* remote = static_cast<const clap_plugin_remote_controls_t*>(
        plugin->get_extension(plugin, CLAP_EXT_REMOTE_CONTROLS));
    REQUIRE(remote != nullptr);
    REQUIRE(plugin->get_extension(plugin, CLAP_EXT_REMOTE_CONTROLS_COMPAT) == remote);
    REQUIRE(remote->count(plugin) == 3);

    clap_remote_controls_page_t page{};
    REQUIRE(remote->get(plugin, 0, &page));
    REQUIRE(std::string(page.section_name) == "Main");
    REQUIRE(std::string(page.page_name) == "Main");
    REQUIRE(page.page_id == 1);
    REQUIRE_FALSE(page.is_for_preset);
    REQUIRE(page.param_ids[0] == 200);
    REQUIRE(page.param_ids[1] == 201);
    for (std::size_t i = 2; i < CLAP_REMOTE_CONTROLS_COUNT; ++i) {
        REQUIRE(page.param_ids[i] == CLAP_INVALID_ID);
    }

    REQUIRE(remote->get(plugin, 1, &page));
    REQUIRE(std::string(page.section_name) == "Oscillator");
    REQUIRE(std::string(page.page_name) == "Oscillator 1");
    REQUIRE(page.page_id == 2);
    for (std::size_t i = 0; i < CLAP_REMOTE_CONTROLS_COUNT; ++i) {
        REQUIRE(page.param_ids[i] == static_cast<clap_id>(100 + i));
    }

    REQUIRE(remote->get(plugin, 2, &page));
    REQUIRE(std::string(page.section_name) == "Oscillator");
    REQUIRE(std::string(page.page_name) == "Oscillator 2");
    REQUIRE(page.page_id == 3);
    REQUIRE(page.param_ids[0] == 108);
    for (std::size_t i = 1; i < CLAP_REMOTE_CONTROLS_COUNT; ++i) {
        REQUIRE(page.param_ids[i] == CLAP_INVALID_ID);
    }
    REQUIRE_FALSE(remote->get(plugin, 3, &page));

    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("CLAP entry fallback metadata handles missing processors",
          "[clap][entry][fallback]") {
    pulp::format::PluginDescriptor fallback{};
    fallback.name = "FallbackClap";
    fallback.manufacturer = "PulpTest";
    fallback.bundle_id = "com.pulp.test.fallback";
    fallback.version = "1.0.0";
    fallback.category = pulp::format::PluginCategory::Effect;
    fallback.input_buses = {{"Mono In", 1}, {"Sidechain", 1}};
    fallback.output_buses = {{"Main Out", 2}, {"Aux Out", 1}};
    fallback.accepts_midi = false;
    fallback.produces_midi = false;
    fallback.tail_samples = 64;

    pulp::format::clap_adapter::PulpClapPlugin data;
    // Before clap_init() builds `processor`, extension queries read the
    // per-instance descriptor snapshot (set from the plugin record at
    // create_plugin() in production) — exercise exactly that path here.
    data.descriptor_snapshot = fallback;
    clap_plugin_t plugin{};
    plugin.plugin_data = &data;

    REQUIRE(pulp::format::clap_generic::audio_ports_count(&plugin, true) == 2);
    REQUIRE(pulp::format::clap_generic::audio_ports_count(&plugin, false) == 2);

    clap_audio_port_info_t port{};
    REQUIRE(pulp::format::clap_generic::audio_ports_get(&plugin, 1, true, &port));
    REQUIRE(port.id == 1);
    REQUIRE(std::string(port.name) == "Sidechain");
    REQUIRE(port.channel_count == 1);
    // Non-main ports carry SUPPORTS_64BITS too (no IS_MAIN); this fallback
    // descriptor is not native-f64, so PREFERS_64BITS stays clear.
    REQUIRE(port.flags == CLAP_AUDIO_PORT_SUPPORTS_64BITS);
    REQUIRE(std::string(port.port_type) == CLAP_PORT_MONO);

    REQUIRE(pulp::format::clap_generic::audio_ports_get(&plugin, 1, false, &port));
    REQUIRE(port.id == 101);
    REQUIRE(std::string(port.name) == "Aux Out");
    REQUIRE(port.flags == CLAP_AUDIO_PORT_SUPPORTS_64BITS);
    REQUIRE(std::string(port.port_type) == CLAP_PORT_MONO);

    clap_note_port_info_t note{};
    REQUIRE(pulp::format::clap_generic::note_ports_count(&plugin, true) == 0);
    REQUIRE(pulp::format::clap_generic::note_ports_count(&plugin, false) == 0);
    REQUIRE_FALSE(pulp::format::clap_generic::note_ports_get(&plugin, 1, true, &note));
    REQUIRE_FALSE(pulp::format::clap_generic::note_ports_get(&plugin, 0, true, &note));
    REQUIRE_FALSE(pulp::format::clap_generic::note_ports_get(&plugin, 0, false, &note));
    REQUIRE(pulp::format::clap_generic::latency_get(&plugin) == 0);
    REQUIRE(pulp::format::clap_generic::tail_get(&plugin) == 0);

    MemoryStream sink;
    clap_ostream_t out_stream{.ctx = &sink, .write = stream_write};
    MemoryStream source;
    clap_istream_t in_stream{.ctx = &source, .read = stream_read};
    REQUIRE_FALSE(pulp::format::clap_generic::state_save(&plugin, &out_stream));
    REQUIRE_FALSE(pulp::format::clap_generic::state_load(&plugin, &in_stream));
}

TEST_CASE("CLAP audio ports advertise PREFERS_64BITS for native-f64 descriptors",
          "[clap][entry][ports][f64]") {
    pulp::format::PluginDescriptor native{};
    native.name = "NativeF64Clap";
    native.manufacturer = "PulpTest";
    native.bundle_id = "com.pulp.test.native-f64";
    native.version = "1.0.0";
    native.category = pulp::format::PluginCategory::Effect;
    native.input_buses = {{"Main In", 2}};
    native.output_buses = {{"Main Out", 2}};

    SECTION("legacy descriptor flag") {
        native.supports_f64_audio = true;
    }
    SECTION("node_capabilities flag") {
        native.node_capabilities.supports_f64_audio = true;
    }

    pulp::format::clap_adapter::PulpClapPlugin data;
    data.descriptor_snapshot = native;
    clap_plugin_t plugin{};
    plugin.plugin_data = &data;

    clap_audio_port_info_t port{};
    REQUIRE(pulp::format::clap_generic::audio_ports_get(&plugin, 0, true, &port));
    REQUIRE(port.flags == (CLAP_AUDIO_PORT_IS_MAIN |
                           CLAP_AUDIO_PORT_SUPPORTS_64BITS |
                           CLAP_AUDIO_PORT_PREFERS_64BITS));
    REQUIRE(pulp::format::clap_generic::audio_ports_get(&plugin, 0, false, &port));
    REQUIRE(port.flags == (CLAP_AUDIO_PORT_IS_MAIN |
                           CLAP_AUDIO_PORT_SUPPORTS_64BITS |
                           CLAP_AUDIO_PORT_PREFERS_64BITS));
}

TEST_CASE("CLAP params extension reports metadata and text conversions",
          "[clap][entry][params]") {
    // Disable host-quirk synthesis so the count below reflects only the
    // plugin's declared params — since host-quirks P3d the CLAP adapter
    // synthesizes a Bypass param by default.
    pulp::format::set_host_quirk_policy(pulp::format::kQuirkFilterOff);
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);

    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* params = static_cast<const clap_plugin_params_t*>(
        plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    REQUIRE(params != nullptr);

    REQUIRE(params->count(plugin) == 4);

    clap_param_info_t info{};
    REQUIRE(params->get_info(plugin, 0, &info));
    REQUIRE(info.id == 1);
    REQUIRE(std::string(info.name) == "Gain");
    REQUIRE(std::string(info.module) == "Oscillators/Wavetable 1");
    REQUIRE_THAT(info.min_value, WithinAbs(-60.0, 0.01));
    REQUIRE_THAT(info.max_value, WithinAbs(24.0, 0.01));
    REQUIRE((info.flags & CLAP_PARAM_IS_AUTOMATABLE) != 0);

    REQUIRE(params->get_info(plugin, 1, &info));
    REQUIRE(info.id == 2);
    REQUIRE(std::string(info.module).empty());
    REQUIRE((info.flags & CLAP_PARAM_IS_STEPPED) != 0);
    REQUIRE_FALSE(params->get_info(plugin, 9, &info));

    REQUIRE(params->get_info(plugin, 2, &info));
    REQUIRE(std::char_traits<char>::length(info.module) == CLAP_PATH_SIZE - 1);
    REQUIRE(info.module[CLAP_PATH_SIZE - 1] == '\0');

    double value = 0.0;
    REQUIRE(params->get_value(plugin, 4, &value));
    REQUIRE_THAT(value, WithinAbs(0.75, 0.01));

    char text[64]{};
    REQUIRE(params->value_to_text(plugin, 4, value, text, sizeof(text)));
    REQUIRE(std::string(text) == "quality=0.75");
    REQUIRE(params->text_to_value(plugin, 1, "-3.25 dB", &value));
    REQUIRE_THAT(value, WithinAbs(-3.2, 0.01));
    REQUIRE_FALSE(params->text_to_value(plugin, 1, "dB", &value));

    plugin->destroy(plugin);
    clap_entry.deinit();
    pulp::format::set_host_quirk_policy(std::nullopt);
}

TEST_CASE("CLAP synthesized Bypass parses back the text it shows", "[clap][entry][params]") {
    // The adapter adds a Bypass parameter when the plug-in declares none; a
    // validator's value -> text -> value check covers it like any other.
    pulp::format::set_host_quirk_policy(std::nullopt);
    REQUIRE(clap_entry.init("test"));
    auto* factory =
        static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));
    auto* params =
        static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    REQUIRE(params != nullptr);

    bool found = false;
    for (uint32_t i = 0; i < params->count(plugin); ++i) {
        clap_param_info_t info{};
        REQUIRE(params->get_info(plugin, i, &info));
        if (std::string(info.name) != "Bypass")
            continue;
        found = true;
        for (const double value : {info.min_value, info.max_value}) {
            char shown[64]{};
            REQUIRE(params->value_to_text(plugin, info.id, value, shown, sizeof(shown)));
            double parsed = -1.0;
            REQUIRE(params->text_to_value(plugin, info.id, shown, &parsed));
            REQUIRE(parsed == value);
        }
    }
    REQUIRE(found);

    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("CLAP text_to_value routes through ParamInfo::from_string",
          "[clap][entry][params][from-string]") {
    // The "Quality" param (id 4) declares a custom to_string/from_string pair
    // whose rendering ("quality=0.75") a bare numeric parse cannot decode.
    // params_text_to_value must prefer from_string so a host's text-entry field
    // round-trips the plugin's own formatting. The generic strtod fallback must
    // still handle plain-numeric params (and reject junk) unchanged.
    ScopedHostQuirkPolicy quirk_guard(pulp::format::kQuirkFilterOff);
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);
    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* params = static_cast<const clap_plugin_params_t*>(
        plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    REQUIRE(params != nullptr);

    double value = 0.0;
    // Custom rendering decoded via from_string — a bare numeric parse would
    // fail on the leading 'q'.
    REQUIRE(params->text_to_value(plugin, 4, "quality=0.42", &value));
    REQUIRE_THAT(value, WithinAbs(0.42, 1e-6));

    // Round-trip: value_to_text then text_to_value returns the original value.
    char text[64]{};
    REQUIRE(params->value_to_text(plugin, 4, 0.63, text, sizeof(text)));
    REQUIRE(std::string(text) == "quality=0.63");
    value = 0.0;
    REQUIRE(params->text_to_value(plugin, 4, text, &value));
    REQUIRE_THAT(value, WithinAbs(0.63, 1e-6));

    // A param WITHOUT from_string (Gain, id 1) still uses the numeric fallback.
    REQUIRE(params->text_to_value(plugin, 1, "-3.25 dB", &value));
    REQUIRE_THAT(value, WithinAbs(-3.2, 1e-6));
    REQUIRE_FALSE(params->text_to_value(plugin, 1, "not a number", &value));

    plugin->destroy(plugin);
    clap_entry.deinit();
    pulp::format::set_host_quirk_policy(std::nullopt);
}

TEST_CASE("CLAP param text conversion is locale-independent (comma-decimal host)",
          "[clap][entry][params][locale]") {
    // Under a comma-decimal global C locale, the previous snprintf("%.2f")
    // emitted "-3,25" and strtod() parsed "0.5" as 0.0 (stopping at the dot),
    // corrupting display and typed-in values. std::to_chars / std::from_chars
    // always use the C decimal point, so the round-trip is locale-immune.
    ScopedCommaLocale guard;
    if (!guard.comma_decimal()) {
        SKIP("no comma-decimal locale (de_DE/fr_FR/nl_NL) installed on this box "
             "— the C-locale regression cannot be proven here");
    }

    // RAII so an assertion-throw can't leak the quirk override into later tests.
    ScopedHostQuirkPolicy quirk_guard(pulp::format::kQuirkFilterOff);
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);

    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* params = static_cast<const clap_plugin_params_t*>(
        plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    REQUIRE(params != nullptr);

    // value_to_text on the "Mix" param (unit "%") must produce a dot, not a
    // comma, regardless of the global locale.
    char text[64]{};
    REQUIRE(params->value_to_text(plugin, 3, 0.5, text, sizeof(text)));
    REQUIRE(std::string(text) == "0.50 %");
    REQUIRE(std::string(text).find(',') == std::string::npos);

    // Enum parameters use declared labels in every locale.
    REQUIRE(params->value_to_text(plugin, 2, 0.5, text, sizeof(text)));
    REQUIRE(std::string(text) == "Warm");

    // text_to_value must parse a dotted "0.5" fully (not stop at the dot).
    double value = 99.0;
    REQUIRE(params->text_to_value(plugin, 3, "0.5", &value));
    REQUIRE_THAT(value, WithinAbs(0.5, 1e-9));

    // Round-trip: format then parse back.
    REQUIRE(params->value_to_text(plugin, 3, 0.5, text, sizeof(text)));
    value = 0.0;
    REQUIRE(params->text_to_value(plugin, 3, text, &value));
    REQUIRE_THAT(value, WithinAbs(0.5, 1e-9));

    // Leading-space tolerance (strtod parity).
    value = 0.0;
    REQUIRE(params->text_to_value(plugin, 3, "   0.5 %", &value));
    REQUIRE_THAT(value, WithinAbs(0.5, 1e-9));

    // Leading '+' accepted (strtod parity; from_chars alone rejects it).
    value = 0.0;
    REQUIRE(params->text_to_value(plugin, 3, "+0.5", &value));
    REQUIRE_THAT(value, WithinAbs(0.5, 1e-9));

    // Leading tab/other whitespace skipped (strtod parity; not just ' ').
    value = 0.0;
    REQUIRE(params->text_to_value(plugin, 3, "\t0.5", &value));
    REQUIRE_THAT(value, WithinAbs(0.5, 1e-9));

    // A mismatched unit is rejected rather than silently discarded.
    value = 0.0;
    REQUIRE_FALSE(params->text_to_value(plugin, 3, "0.5 dB", &value));

    // Non-numeric text still fails, as before.
    REQUIRE_FALSE(params->text_to_value(plugin, 3, "%", &value));

    // Empty / whitespace-only input is rejected.
    REQUIRE_FALSE(params->text_to_value(plugin, 3, "", &value));
    REQUIRE_FALSE(params->text_to_value(plugin, 3, "   ", &value));

    // Out-of-range input (advances ptr but sets ec=out_of_range) must be
    // rejected WITHOUT writing a bogus 0.0 — the value sentinel survives.
    value = 7.0;
    REQUIRE_FALSE(params->text_to_value(plugin, 3, "1e999999", &value));
    REQUIRE_THAT(value, WithinAbs(7.0, 1e-9));

    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("CLAP params extension formats fallbacks and flushes gestures",
          "[clap][entry][params][flush]") {
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);

    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));
    auto* proc = test_clap::g_last_processor;
    REQUIRE(proc != nullptr);

    auto* params = static_cast<const clap_plugin_params_t*>(
        plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    REQUIRE(params != nullptr);

    char text[64]{};
    REQUIRE(params->value_to_text(plugin, 1, -6.5, text, sizeof(text)));
    REQUIRE(std::string(text) == "-6.50 dB");
    REQUIRE(params->value_to_text(plugin, 2, 1.0, text, sizeof(text)));
    REQUIRE(std::string(text) == "Warm");
    double value = 0.0;
    REQUIRE(params->text_to_value(plugin, 2, "Hot", &value));
    REQUIRE(value == 2.0);
    REQUIRE_FALSE(params->text_to_value(plugin, 2, "2", &value));
    REQUIRE_FALSE(params->value_to_text(plugin, 404, 0.0, text, sizeof(text)));

    params->flush(plugin, nullptr, nullptr);

    clap_event_param_gesture_t begin{};
    begin.header.size = sizeof(begin);
    begin.header.time = 0;
    begin.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    begin.header.type = CLAP_EVENT_PARAM_GESTURE_BEGIN;
    begin.param_id = 1;

    clap_event_param_gesture_t end = begin;
    end.header.type = CLAP_EVENT_PARAM_GESTURE_END;

    EventList gestures{.events = {&begin.header, &end.header}};
    clap_input_events_t in{.ctx = &gestures, .size = events_size, .get = events_get};
    params->flush(plugin, &in, nullptr);

    proc->state().set_value(1, -1.0f);
    REQUIRE(params->get_value(plugin, 1, &value));
    REQUIRE_THAT(value, WithinAbs(-1.0, 0.01));

    plugin->destroy(plugin);
    clap_entry.deinit();
}

// The create_view() GUI extension (PULP_CLAP_GUI) is built on Pulp's view; a
// format layer built with PULP_FORMAT_LEGACY_VIEW=0 has none.
#if PULP_FORMAT_LEGACY_VIEW
TEST_CASE("CLAP GUI extension is hidden under automation env",
          "[clap][entry][gui][issue-2515]") {
    ScopedEnv disable_editor("PULP_DISABLE_PLUGIN_EDITOR");
    ScopedEnv headless("PULP_HEADLESS");
    ScopedEnv test_mode("PULP_TEST_MODE");
    ScopedEnv ci("CI");
#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    ScopedEnv display("DISPLAY");
    ScopedEnv wayland("WAYLAND_DISPLAY");
    display.set(":99");
    wayland.unset();
#endif
    disable_editor.unset();
    headless.unset();
    test_mode.unset();
    ci.unset();

    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);

    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* gui = static_cast<const clap_plugin_gui_t*>(
        plugin->get_extension(plugin, CLAP_EXT_GUI));
    REQUIRE(gui != nullptr);

    const char* preferred_api = nullptr;
    bool is_floating = true;
    REQUIRE(gui->get_preferred_api(plugin, &preferred_api, &is_floating));
    REQUIRE_FALSE(is_floating);
#if defined(__APPLE__)
    REQUIRE(std::string(preferred_api) == CLAP_WINDOW_API_COCOA);
    REQUIRE(gui->is_api_supported(plugin, CLAP_WINDOW_API_COCOA, false));
    REQUIRE_FALSE(gui->is_api_supported(plugin, CLAP_WINDOW_API_COCOA, true));
#elif defined(_WIN32)
    REQUIRE(std::string(preferred_api) == CLAP_WINDOW_API_WIN32);
    REQUIRE(gui->is_api_supported(plugin, CLAP_WINDOW_API_WIN32, false));
    REQUIRE_FALSE(gui->is_api_supported(plugin, CLAP_WINDOW_API_WIN32, true));
#elif defined(__linux__)
    REQUIRE(std::string(preferred_api) == CLAP_WINDOW_API_X11);
    REQUIRE(gui->is_api_supported(plugin, CLAP_WINDOW_API_X11, false));
    REQUIRE_FALSE(gui->is_api_supported(plugin, CLAP_WINDOW_API_X11, true));
#endif
    REQUIRE_FALSE(gui->is_api_supported(plugin, "pulp.unsupported-window-api", false));

    uint32_t width = 0;
    uint32_t height = 0;
    REQUIRE(gui->get_size(plugin, &width, &height));
    REQUIRE(width == 400);
    REQUIRE(height == 300);
#if defined(__linux__)
    REQUIRE(gui->set_scale(plugin, 2.0));
    REQUIRE(gui->get_size(plugin, &width, &height));
    REQUIRE(width == 800);
    REQUIRE(height == 600);
#else
    REQUIRE_FALSE(gui->set_scale(plugin, 2.0));
#endif
    REQUIRE_FALSE(gui->can_resize(plugin));
    clap_gui_resize_hints_t hints{};
    REQUIRE_FALSE(gui->get_resize_hints(plugin, &hints));
    REQUIRE_FALSE(gui->adjust_size(plugin, &width, &height));
    REQUIRE_FALSE(gui->set_size(plugin, 640, 480));
    clap_window_t window{};
    REQUIRE_FALSE(gui->set_parent(plugin, &window));
    REQUIRE_FALSE(gui->set_transient(plugin, &window));
    gui->suggest_title(plugin, "Pulp Test");
    REQUIRE_FALSE(gui->show(plugin));
    REQUIRE(gui->hide(plugin));
    gui->destroy(plugin);

    disable_editor.set("1");
    REQUIRE(plugin->get_extension(plugin, CLAP_EXT_GUI) == nullptr);
    REQUIRE_FALSE(gui->is_api_supported(plugin, CLAP_WINDOW_API_COCOA, false));
    REQUIRE_FALSE(gui->create(plugin, CLAP_WINDOW_API_COCOA, false));

    plugin->destroy(plugin);
    clap_entry.deinit();
}
#endif // PULP_FORMAT_LEGACY_VIEW

TEST_CASE("CLAP publishes generated parameter labels without changing automation",
          "[clap][entry][display-names]") {
    REQUIRE(clap_entry.init("test"));
    auto* factory =
        static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory);
    ParamFlushHost host;
    const auto* plugin =
        factory->create_plugin(factory, &host.host, factory->get_plugin_descriptor(factory, 0)->id);
    REQUIRE(plugin);
    REQUIRE(plugin->init(plugin));
    auto* proc = test_clap::g_last_processor;
    REQUIRE(proc);
    const auto* params =
        static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    REQUIRE(params);
    const auto read_info = [&] {
        clap_param_info_t info{};
        REQUIRE(params->get_info(plugin, 0, &info));
        return info;
    };
    const auto original = read_info();
    REQUIRE(original.id == 1);
    REQUIRE(std::string(original.name) == "Gain");
    proc->state().set_value(1, -12.5f);
    SECTION("a live retarget requests one main-thread information refresh") {
        REQUIRE(plugin->activate(plugin, 48000, 1, 64));
        REQUIRE(plugin->start_processing(plugin));
        float left[64]{}, right[64]{}, out_left[64]{}, out_right[64]{};
        float* inputs[]{left, right};
        float* outputs[]{out_left, out_right};
        clap_audio_buffer_t input{.data32 = inputs, .channel_count = 2};
        clap_audio_buffer_t output{.data32 = outputs, .channel_count = 2};
        EventList list;
        clap_input_events_t in{.ctx = &list, .size = events_size, .get = events_get};
        CapturedOutputEvents out;
        clap_process_t block{};
        block.frames_count = 64;
        block.audio_inputs = &input;
        block.audio_inputs_count = 1;
        block.audio_outputs = &output;
        block.audio_outputs_count = 1;
        block.in_events = &in;
        block.out_events = &out.api;
        const auto run = [&] {
            REQUIRE(plugin->process(plugin, &block) != CLAP_PROCESS_ERROR);
            block.steady_time += 64;
        };
        run();
        out.events.clear();
        const int initial_callbacks = host.callback_requests;
        REQUIRE(proc->state().set_parameter_display_name(1, "Draft"));
        REQUIRE(proc->state().set_parameter_display_name(1, "Wow Depth"));
        REQUIRE_FALSE(proc->state().set_parameter_display_name(1, "Wow Depth"));
        run();
        run();
        CHECK(host.callback_requests == initial_callbacks + 1);
        CHECK(host.rescan_requests == 0);
        plugin->on_main_thread(plugin);
        CHECK(host.rescan_requests == 1);
        CHECK(host.last_rescan_flags == CLAP_PARAM_RESCAN_INFO);
        const auto info = read_info();
        CHECK(std::string(info.name) == "Wow Depth");
        CHECK(proc->state().info(1)->name == "Gain");
        CHECK(std::string(info.module) == original.module);
        CHECK(info.id == original.id);
        CHECK(info.flags == original.flags);
        CHECK(info.min_value == original.min_value);
        CHECK(info.max_value == original.max_value);
        CHECK(info.default_value == original.default_value);
        double current = 0;
        REQUIRE(params->get_value(plugin, info.id, &current));
        CHECK(current == -12.5);
        CHECK(out.events.empty());
        run();
        plugin->on_main_thread(plugin);
        CHECK(host.rescan_requests == 1);
        REQUIRE(proc->state().set_parameter_display_name(1, ""));
        run();
        plugin->on_main_thread(plugin);
        CHECK(host.rescan_requests == 2);
        CHECK(std::string(read_info().name) == "Gain");
        plugin->stop_processing(plugin);
        plugin->deactivate(plugin);
    }
    SECTION("a stopped restore refreshes values and only changed labels") {
        const auto* state =
            static_cast<const clap_plugin_state_t*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
        REQUIRE(state);
        proc->plugin_state = "display=Flutter Depth";
        MemoryStream bytes;
        clap_ostream_t out{.ctx = &bytes, .write = stream_write};
        REQUIRE(state->save(plugin, &out));
        const auto restore = [&] {
            MemoryStream source{.bytes = bytes.bytes};
            clap_istream_t input{.ctx = &source, .read = stream_read};
            REQUIRE(state->load(plugin, &input));
        };
        restore();
        CHECK(host.rescan_requests == 1);
        CHECK(host.last_rescan_flags == (CLAP_PARAM_RESCAN_INFO | CLAP_PARAM_RESCAN_VALUES));
        CHECK(std::string(read_info().name) == "Flutter Depth");
        plugin->on_main_thread(plugin);
        CHECK(host.rescan_requests == 1);
        restore();
        CHECK(host.rescan_requests == 2);
        CHECK(host.last_rescan_flags == CLAP_PARAM_RESCAN_VALUES);
    }
    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("CLAP state extension round-trips plugin-owned payload", "[clap][entry][state]") {
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);

    const clap_plugin_t* plugin1 = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin1 != nullptr);
    REQUIRE(plugin1->init(plugin1));
    auto* proc1 = test_clap::g_last_processor;
    REQUIRE(proc1 != nullptr);
    proc1->state().set_value(1, -12.5f);
    proc1->plugin_state = "snapshots=A|B";

    auto* state1 = static_cast<const clap_plugin_state_t*>(
        plugin1->get_extension(plugin1, CLAP_EXT_STATE));
    REQUIRE(state1 != nullptr);

    MemoryStream sink;
    clap_ostream_t out_stream{.ctx = &sink, .write = stream_write};
    REQUIRE(state1->save(plugin1, &out_stream));

    ParamFlushHost restore_host;
    const clap_plugin_t* plugin2 =
        factory->create_plugin(factory, &restore_host.host, desc->id);
    REQUIRE(plugin2 != nullptr);
    REQUIRE(plugin2->init(plugin2));
    auto* proc2 = test_clap::g_last_processor;
    REQUIRE(proc2 != nullptr);
    proc2->state().set_value(1, 6.0f);
    proc2->plugin_state = "stale";

    auto* state2 = static_cast<const clap_plugin_state_t*>(
        plugin2->get_extension(plugin2, CLAP_EXT_STATE));
    REQUIRE(state2 != nullptr);

    MemoryStream source{.bytes = sink.bytes};
    clap_istream_t in_stream{.ctx = &source, .read = stream_read};
    const auto restore_revision =
        proc2->state().state_restore_revision();
    REQUIRE(state2->load(plugin2, &in_stream));
    REQUIRE(proc2->state().state_restore_revision() ==
            restore_revision + 1);
    REQUIRE_THAT(proc2->state().get_value(1), WithinAbs(-12.5, 0.01));
    REQUIRE(proc2->plugin_state == "snapshots=A|B");
    REQUIRE(restore_host.rescan_requests == 1);
    REQUIRE(restore_host.last_rescan_flags == CLAP_PARAM_RESCAN_VALUES);

    MemoryStream invalid_source;
    clap_istream_t invalid_stream{
        .ctx = &invalid_source,
        .read = stream_read,
    };
    REQUIRE_FALSE(state2->load(plugin2, &invalid_stream));
    REQUIRE(restore_host.rescan_requests == 1);

    plugin1->destroy(plugin1);
    plugin2->destroy(plugin2);
    clap_entry.deinit();
}

TEST_CASE("CLAP requests an active state restore's latency restart before returning",
          "[clap][entry][state][latency][restart]") {
    class LatencyStateProcessor final : public test_clap::TestProcessor {
      public:
        int latency_samples() const override {
            return plugin_state == "ladder" ? 32 : 0;
        }
        bool deserialize_plugin_state(std::span<const uint8_t> data) override {
            const int prior = latency_samples();
            if (!TestProcessor::deserialize_plugin_state(data))
                return false;
            if (latency_samples() != prior)
                flag_latency_changed();
            return true;
        }
    };

    ScopedClapFactory record([]() -> std::unique_ptr<pulp::format::Processor> {
        return std::make_unique<LatencyStateProcessor>();
    });
    REQUIRE(clap_entry.init("test"));
    auto* factory =
        static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory);
    auto* descriptor = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(descriptor);

    ParamFlushHost host;
    struct RestartContext {
        const clap_plugin_t* plugin = nullptr;
        unsigned count = 0;
    } context;
    clap_host_t restart_host = host.host;
    restart_host.host_data = &context;
    restart_host.get_extension = nullptr;
    restart_host.request_restart = [](const clap_host_t* h) {
        auto& ctx = *static_cast<RestartContext*>(h->host_data);
        ++ctx.count;
        ctx.plugin->deactivate(ctx.plugin);
        (void)ctx.plugin->activate(ctx.plugin, 48000.0, 1, 64);
    };
    const auto* plugin = factory->create_plugin(factory, &restart_host, descriptor->id);
    REQUIRE(plugin);
    context.plugin = plugin;
    REQUIRE(plugin->init(plugin));

    auto* processor = test_clap::g_last_processor;
    REQUIRE(processor);
    auto* state =
        static_cast<const clap_plugin_state_t*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
    auto* latency =
        static_cast<const clap_plugin_latency_t*>(plugin->get_extension(plugin, CLAP_EXT_LATENCY));
    REQUIRE(state);
    REQUIRE(latency);

    MemoryStream saved;
    clap_ostream_t out{.ctx = &saved, .write = stream_write};
    processor->plugin_state = "ladder";
    REQUIRE(state->save(plugin, &out));
    processor->plugin_state.clear();
    clap_istream_t in{.ctx = &saved, .read = stream_read};

    SECTION("active restore") {
        REQUIRE(plugin->activate(plugin, 48000.0, 1, 64));
        REQUIRE(latency->get(plugin) == 0u);

        MemoryStream invalid;
        clap_istream_t empty{.ctx = &invalid, .read = stream_read};
        REQUIRE_FALSE(state->load(plugin, &empty));
        REQUIRE(context.count == 0);

        REQUIRE(state->load(plugin, &in));
        REQUIRE(context.count == 1);
        REQUIRE(latency->get(plugin) == 32u);
        saved.read_offset = 0;
        REQUIRE(state->load(plugin, &in));
        plugin->on_main_thread(plugin);
        REQUIRE(context.count == 1);
    }

    SECTION("inactive restore") {
        REQUIRE(state->load(plugin, &in));
        REQUIRE(context.count == 0);
        REQUIRE(plugin->activate(plugin, 48000.0, 1, 64));
        REQUIRE(latency->get(plugin) == 32u);
        plugin->on_main_thread(plugin);
        REQUIRE(context.count == 0);
    }

    plugin->deactivate(plugin);
    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("CLAP state omits the parameter store for a processor that carries its parameters",
          "[clap][entry][state][owned-state]") {
    REQUIRE(clap_entry.init("test"));
    auto* factory =
        static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    auto* desc = factory->get_plugin_descriptor(factory, 0);

    struct Session {
        const clap_plugin_t* plugin = nullptr;
        test_clap::TestProcessor* proc = nullptr;
        const clap_plugin_state_t* state = nullptr;
    };
    auto open = [&](bool owns) {
        Session s;
        s.plugin = factory->create_plugin(factory, nullptr, desc->id);
        REQUIRE(s.plugin != nullptr);
        REQUIRE(s.plugin->init(s.plugin));
        s.proc = test_clap::g_last_processor;
        s.proc->owns_parameters = owns;
        s.state = static_cast<const clap_plugin_state_t*>(
            s.plugin->get_extension(s.plugin, CLAP_EXT_STATE));
        REQUIRE(s.state != nullptr);
        return s;
    };
    auto save = [&](bool owns, std::size_t& params) {
        auto s = open(owns);
        s.proc->state().set_value(1, -12.5f);
        s.proc->plugin_state = "snapshots=A|B";
        params = s.proc->state().all_params().size();
        MemoryStream sink;
        clap_ostream_t out{.ctx = &sink, .write = stream_write};
        REQUIRE(s.state->save(s.plugin, &out));
        s.plugin->destroy(s.plugin);
        return sink.bytes;
    };
    auto load = [&](const std::vector<uint8_t>& bytes, bool owns) {
        auto s = open(owns);
        s.proc->state().set_value(1, 6.0f);
        s.proc->plugin_state = "stale";
        MemoryStream source{.bytes = bytes};
        clap_istream_t in{.ctx = &source, .read = stream_read};
        REQUIRE(s.state->load(s.plugin, &in));
        REQUIRE_THAT(s.proc->state().get_value(1), WithinAbs(-12.5, 0.01));
        REQUIRE(s.proc->plugin_state == "snapshots=A|B");
        s.plugin->destroy(s.plugin);
    };

    std::size_t params = 0, params_owned = 0;
    const auto full = save(false, params);
    const auto owned = save(true, params_owned);
    REQUIRE(params == params_owned);
    REQUIRE(full.size() + sizeof(float) == owned.size() + 8 * params);

    load(full, false);
    load(owned, true);
    {
        auto s = open(true);
        s.proc->state().set_value(1, -12.5f);
        s.proc->plugin_state = "snapshots=A|B";
        const auto old_state = pulp::format::plugin_state_io::serialize(s.proc->state(), *s.proc);
        s.plugin->destroy(s.plugin);
        load(old_state, true);
    }
    clap_entry.deinit();
}

TEST_CASE("CLAP state_save loops on short writes [issue-743]",
          "[clap][entry][state][short-write]") {
    // clap-validator's `state-reproducibility-flush` caps stream writes at
    // 23 bytes/call. Before the fix, state_save() treated a short write as
    // failure and returned false — which the validator saw as a plugin bug.
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* proc = test_clap::g_last_processor;
    proc->plugin_state = std::string(300, 'x');  // > any reasonable single-write cap

    auto* state = static_cast<const clap_plugin_state_t*>(
        plugin->get_extension(plugin, CLAP_EXT_STATE));
    REQUIRE(state != nullptr);

    CappedStream sink;
    clap_ostream_t out_stream{.ctx = &sink, .write = stream_write_capped};
    REQUIRE(state->save(plugin, &out_stream));
    REQUIRE(sink.bytes.size() >= 300);  // the full payload, loop-written

    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("CLAP params_flush ignores events outside the core namespace [issue-743]",
          "[clap][entry][params][namespace]") {
    // clap-validator's `param-set-wrong-namespace` sends PARAM_VALUE events
    // with space_id = 0xb33f (not CLAP_CORE_EVENT_SPACE_ID). A plugin that
    // doesn't filter by space_id will apply those as real param writes.
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));
    auto* proc = test_clap::g_last_processor;
    proc->state().set_value(1, 0.0f);  // baseline

    auto* params = static_cast<const clap_plugin_params_t*>(
        plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    REQUIRE(params != nullptr);

    // The baseline is a plugin-originated StateStore write and therefore a
    // legitimate outbound value. Drain it before testing that the subsequent
    // host-originated write itself is not echoed.
    CapturedOutputEvents baseline;
    params->flush(plugin, nullptr, &baseline.api);
    REQUIRE(baseline.events.size() == 1);

    // Construct one PARAM_VALUE event with a non-core namespace. Should be
    // dropped by the flush path.
    clap_event_param_value_t ev{};
    ev.header.size = sizeof(ev);
    ev.header.type = CLAP_EVENT_PARAM_VALUE;
    ev.header.space_id = 0xb33f;  // non-core — must be ignored
    ev.header.flags = 0;
    ev.header.time = 0;
    ev.param_id = 1;
    ev.value = 42.0;

    EventList list{.events = {&ev.header}};
    clap_input_events_t in{.ctx = &list, .size = events_size, .get = events_get};
    params->flush(plugin, &in, nullptr);

    REQUIRE_THAT(proc->state().get_value(1), WithinAbs(0.0, 0.01));  // untouched

    // Sanity: the same event with space_id=CLAP_CORE_EVENT_SPACE_ID should
    // apply — confirms our guard isn't blocking well-formed core events.
    ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    ev.value = -6.0;
    CapturedOutputEvents echoed;
    params->flush(plugin, &in, &echoed.api);
    REQUIRE_THAT(proc->state().get_value(1), WithinAbs(-6.0, 0.01));
    REQUIRE(echoed.events.empty());

    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("CLAP params_flush reports stopped-transport editor gestures in order",
          "[clap][entry][params][gesture][flush]") {
    REQUIRE(clap_entry.init("test"));

    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    ParamFlushHost host;
    const clap_plugin_t* plugin =
        factory->create_plugin(factory, &host.host, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* self = static_cast<pulp::format::clap_adapter::PulpClapPlugin*>(
        plugin->plugin_data);
    auto* params = static_cast<const clap_plugin_params_t*>(
        plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    REQUIRE(params != nullptr);

    self->store.begin_gesture(1);
    self->store.set_value(1, -12.0f);
    self->store.set_value(1, -6.0f);
    self->store.end_gesture(1);
    REQUIRE(host.flush_requests == 4);

    CapturedOutputEvents rejected;
    rejected.fail_next = true;
    params->flush(plugin, nullptr, &rejected.api);
    REQUIRE(rejected.events.empty());

    CapturedOutputEvents out;
    params->flush(plugin, nullptr, &out.api);
    REQUIRE(out.events.size() == 4);
    REQUIRE(out.at(0)->type == CLAP_EVENT_PARAM_GESTURE_BEGIN);
    REQUIRE(out.at(1)->type == CLAP_EVENT_PARAM_VALUE);
    REQUIRE(out.at(2)->type == CLAP_EVENT_PARAM_VALUE);
    REQUIRE(out.at(3)->type == CLAP_EVENT_PARAM_GESTURE_END);
    for (std::size_t i = 0; i < out.events.size(); ++i) {
        REQUIRE(out.at(i)->time == 0);
        if (out.at(i)->type == CLAP_EVENT_PARAM_VALUE) {
            const auto* value = reinterpret_cast<const clap_event_param_value_t*>(
                out.at(i));
            REQUIRE(value->param_id == 1);
        } else {
            const auto* gesture =
                reinterpret_cast<const clap_event_param_gesture_t*>(out.at(i));
            REQUIRE(gesture->param_id == 1);
        }
    }
    REQUIRE(reinterpret_cast<const clap_event_param_value_t*>(out.at(1))->value
            == -12.0);
    REQUIRE(reinterpret_cast<const clap_event_param_value_t*>(out.at(2))->value
            == -6.0);

    CapturedOutputEvents second;
    params->flush(plugin, nullptr, &second.api);
    REQUIRE(second.events.empty());

    // Audio/background StateStore writes are reported by process()'s existing
    // snapshot/explicit-event paths, not this main-thread SPSC producer.
    std::thread background([self] { self->store.set_value(1, -3.0f); });
    background.join();
    CapturedOutputEvents background_out;
    params->flush(plugin, nullptr, &background_out.api);
    REQUIRE(background_out.events.empty());

    plugin->destroy(plugin);
    clap_entry.deinit();
}

// ── Host automation is never echoed back as a plug-in edit ───────────────────
// A plug-in that mirrors a host-written value into the store on the main
// thread (here: quantised to a whole dB) must not make the adapter report that
// parameter to the host: hosts treat a reported parameter as touched and stop
// applying its envelope.
namespace {
struct EchoFixture {
    static constexpr uint32_t kFrames = 64;
    ParamFlushHost host;
    pulp::format::clap_adapter::PulpClapPlugin* plugin = nullptr;
    std::array<std::array<float, kFrames>, 2> in_data{};
    std::array<std::array<float, kFrames>, 2> out_data{};
    std::array<float*, 2> in_ptrs{in_data[0].data(), in_data[1].data()};
    std::array<float*, 2> out_ptrs{out_data[0].data(), out_data[1].data()};
    clap_audio_buffer_t audio_in{};
    clap_audio_buffer_t audio_out{};

    explicit EchoFixture(pulp::format::ProcessorFactory factory = test_clap::create_test) {
        plugin = new pulp::format::clap_adapter::PulpClapPlugin();
        plugin->factory = factory;
        plugin->plugin.plugin_data = plugin;
        plugin->host = &host.host;
        REQUIRE(pulp::format::clap_adapter::clap_init(&plugin->plugin));
        REQUIRE(pulp::format::clap_adapter::clap_activate(&plugin->plugin, 48000.0, 32, kFrames));
        audio_in.channel_count = 2;
        audio_in.data32 = in_ptrs.data();
        audio_out.channel_count = 2;
        audio_out.data32 = out_ptrs.data();
    }
    ~EchoFixture() {
        pulp::format::clap_adapter::clap_deactivate(&plugin->plugin);
        pulp::format::clap_adapter::clap_destroy(&plugin->plugin);
    }

    CapturedOutputEvents process_with(std::optional<double> automation, clap_id param_id = 1) {
        clap_event_param_value_t ev{};
        ev.header.size = sizeof(ev);
        ev.header.type = CLAP_EVENT_PARAM_VALUE;
        ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        ev.param_id = param_id;
        ev.note_id = -1;
        ev.port_index = -1;
        ev.channel = -1;
        ev.key = -1;
        ev.value = automation.value_or(0.0);
        EventList list;
        if (automation)
            list.events.push_back(&ev.header);
        clap_input_events_t in{.ctx = &list, .size = events_size, .get = events_get};
        CapturedOutputEvents out;
        clap_process_t proc{};
        proc.frames_count = kFrames;
        proc.audio_inputs = &audio_in;
        proc.audio_inputs_count = 1;
        proc.audio_outputs = &audio_out;
        proc.audio_outputs_count = 1;
        proc.in_events = &in;
        proc.out_events = &out.api;
        REQUIRE(pulp::format::clap_adapter::clap_process(&plugin->plugin, &proc) !=
                CLAP_PROCESS_ERROR);
        return out;
    }

    static std::size_t count_values(const CapturedOutputEvents& out) {
        std::size_t n = 0;
        for (std::size_t i = 0; i < out.events.size(); ++i)
            if (out.at(i)->type == CLAP_EVENT_PARAM_VALUE)
                ++n;
        return n;
    }
};
} // namespace

TEST_CASE("CLAP reports the auto-reset of a host-raised trigger",
          "[clap][params][automation][trigger-reset]") {
    constexpr clap_id trigger = 100;
    class TriggerProcessor : public test_clap::TestProcessor {
        void define_parameters(pulp::state::StateStore& store) override {
            TestProcessor::define_parameters(store);
            store.add_parameter({.id = trigger,
                                 .name = "Reset",
                                 .range = {0.0f, 1.0f, 0.0f, 1.0f},
                                 .designation = pulp::state::ParamDesignation::Reset});
        }
    };
    EchoFixture fx([]() -> std::unique_ptr<pulp::format::Processor> {
        return std::make_unique<TriggerProcessor>();
    });
    float observed = 0.0f;
    test_clap::g_last_processor->during_process = [&] {
        observed = fx.plugin->store.get_value(trigger);
    };

    const auto out = fx.process_with(1.0, trigger);
    CHECK(observed == 1.0f);
    CHECK(fx.plugin->store.get_value(trigger) == 0.0f);
    REQUIRE(out.events.size() == 1);
    REQUIRE(out.at(0)->type == CLAP_EVENT_PARAM_VALUE);
    const auto* reset = reinterpret_cast<const clap_event_param_value_t*>(out.at(0));
    CHECK(reset->param_id == trigger);
    CHECK(reset->value == 0.0);
    CHECK(EchoFixture::count_values(fx.process_with(std::nullopt)) == 0);
}

TEST_CASE("CLAP does not echo host automation that the plug-in mirrors back",
          "[clap][params][automation][echo]") {
    EchoFixture fx;
    auto& store = fx.plugin->store;
    // Settle anything the setup itself reported.
    (void)fx.process_with(std::nullopt);
    const int flushes_before = fx.host.flush_requests;

    // 200 blocks of sine automation; after each, the plug-in quantises what it
    // was given and writes it back on the main thread.
    std::size_t echoed = 0;
    for (int block = 0; block < 200; ++block) {
        const double v = 10.0 * std::sin(block * 0.07) + 3.3;
        echoed += EchoFixture::count_values(fx.process_with(v));
        store.set_value(1, std::round(store.get_value(1)));
    }
    echoed += EchoFixture::count_values(fx.process_with(std::nullopt));
    CHECK(echoed == 0);
    CHECK(fx.host.flush_requests == flushes_before);

    // The same through params.flush, the host's other way to deliver values.
    clap_event_param_value_t ev{};
    ev.header.size = sizeof(ev);
    ev.header.type = CLAP_EVENT_PARAM_VALUE;
    ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    ev.param_id = 1;
    ev.value = -7.4;
    EventList list{.events = {&ev.header}};
    clap_input_events_t in{.ctx = &list, .size = events_size, .get = events_get};
    CapturedOutputEvents flushed;
    // Active plug-ins get params.flush on the audio thread.
    std::thread([&] {
        pulp::format::clap_adapter::clap_params_flush(&fx.plugin->plugin, &in, &flushed.api);
    }).join();
    store.set_value(1, std::round(store.get_value(1)));
    CapturedOutputEvents after;
    pulp::format::clap_adapter::clap_params_flush(&fx.plugin->plugin, nullptr, &after.api);
    CHECK(flushed.events.empty());
    CHECK(after.events.empty());
    CHECK(fx.host.flush_requests == flushes_before);
}

TEST_CASE("CLAP does not echo host automation mirrored through an editor port one-shot",
          "[clap][params][automation][echo][one-shot]") {
    EchoFixture fx;
    auto& store = fx.plugin->store;
    (void)fx.process_with(std::nullopt);
    pulp::format::StateStoreParamPort port(store);
    auto count_events = [](const CapturedOutputEvents& out) {
        std::size_t n = 0;
        for (std::size_t i = 0; i < out.events.size(); ++i) {
            const auto type = out.at(i)->type;
            if (type == CLAP_EVENT_PARAM_VALUE || type == CLAP_EVENT_PARAM_GESTURE_BEGIN ||
                type == CLAP_EVENT_PARAM_GESTURE_END)
                ++n;
        }
        return n;
    };

    // Control: with no host write, a one-shot reaches the host bracketed.
    port.set(1, 2.0f);
    CHECK(count_events(fx.process_with(std::nullopt)) == 3);

    std::size_t echoed = 0;
    for (int block = 0; block < 50; ++block) {
        const double v = 10.0 * std::sin(block * 0.07) + 3.3;
        echoed += count_events(fx.process_with(v));
        port.set(1, std::round(store.get_value(1)));
    }
    echoed += count_events(fx.process_with(std::nullopt));
    CHECK(echoed == 0);
}

TEST_CASE("CLAP still reports plug-in edits next to host automation",
          "[clap][params][automation][echo]") {
    EchoFixture fx;
    auto& store = fx.plugin->store;
    (void)fx.process_with(std::nullopt);

    // Control: a main-thread write to a parameter the host never touched.
    store.set_value(3, 25.0f);
    CHECK(EchoFixture::count_values(fx.process_with(std::nullopt)) == 1);

    // Control: a user gesture on a host-automated parameter still reports.
    (void)fx.process_with(5.0);
    store.begin_gesture(1);
    store.set_value(1, -20.0f);
    store.end_gesture(1);
    const auto gesture_out = fx.process_with(std::nullopt);
    CHECK(EchoFixture::count_values(gesture_out) >= 1);

    // Control: once the echo window has passed, a plug-in write reports again.
    (void)fx.process_with(6.0);
    std::this_thread::sleep_for(
        std::chrono::milliseconds(pulp::format::HostWriteEchoGuard::kWindowNs / 1'000'000 + 50));
    store.set_value(1, -30.0f);
    CHECK(EchoFixture::count_values(fx.process_with(std::nullopt)) == 1);
}

TEST_CASE("CLAP concurrent mirrors cannot leak through snapshot output",
          "[clap][params][automation][echo][echo-concurrent]") {
    EchoFixture fx;
    auto& store = fx.plugin->store;
    (void)fx.process_with(std::nullopt);
    const int flushes_before = fx.host.flush_requests;
    bool processor_before = false;
    bool processor_after = false;
    bool normalize = false;
    SECTION("mirror alone") {}
    SECTION("processor writes before mirror") {
        processor_before = true;
    }
    SECTION("processor writes after mirror") {
        processor_after = true;
    }
    SECTION("processor listener normalizes before mirror") {
        processor_before = true;
        normalize = true;
        test_clap::g_last_processor->normalize_gain_writes = true;
    }

    std::binary_semaphore snapshot_reached{0};
    std::binary_semaphore mirror_finished{0};
    test_clap::g_last_processor->during_process = [&] {
        if (processor_before)
            store.set_value_rt(1, 8.0f);
        snapshot_reached.release();
        mirror_finished.acquire();
        if (processor_after)
            store.set_value_rt(1, 9.0f);
    };
    std::size_t values = 0;
    double reported = 0.0;
    std::thread audio([&] {
        const auto out = fx.process_with(5.3);
        values = EchoFixture::count_values(out);
        for (std::size_t i = 0; i < out.events.size(); ++i) {
            if (out.at(i)->type == CLAP_EVENT_PARAM_VALUE)
                reported = reinterpret_cast<const clap_event_param_value_t*>(out.at(i))->value;
        }
    });
    const bool reached = snapshot_reached.try_acquire_for(std::chrono::seconds(5));
    if (reached) {
        // Keep the timing policy deterministic even when this test is
        // descheduled on a busy runner. The host write above armed the guard.
        fx.plugin->host_write_echo_guard.note_host_write(1);
        store.set_value(1, 5.0f);
    }
    mirror_finished.release();
    audio.join();
    test_clap::g_last_processor->during_process = {};
    REQUIRE(reached);
    CHECK(fx.host.flush_requests == flushes_before);
    CHECK(values == (processor_before || processor_after ? 1 : 0));
    if (processor_before)
        CHECK(reported == (normalize ? 7.0 : 8.0));
    if (processor_after)
        CHECK(reported == 9.0);
}

// The create_view() GUI extension (PULP_CLAP_GUI) is built on Pulp's view; a
// format layer built with PULP_FORMAT_LEGACY_VIEW=0 has none.
#if PULP_FORMAT_LEGACY_VIEW
// ── G1: CLAP resize-contract honoring (WS-1b) ────────────────────────────────
// gui_can_resize already keys off min>0 (the shipped convention). G1 makes
// gui_get_resize_hints.preserve_aspect_ratio and gui_adjust_size honor
// ViewSize::aspect_ratio: a resizable editor with aspect_ratio==0 drags freely
// (no aspect lock / no snap); otherwise the aspect is held. The bridge's
// size_hints_ are read from the processor's view_size() in the ViewBridge
// constructor, so we build a PulpClapPlugin with a bridge directly — no editor
// create() / attach needed to exercise the negotiation math.
namespace {

using pulp::format::ViewSize;

class ClapResizeProcessor final : public pulp::format::Processor {
public:
    explicit ClapResizeProcessor(ViewSize vs) : vs_(vs) {}
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "ClapResizeProcessor";
        d.input_buses = {{"In", 2}};
        d.output_buses = {{"Out", 2}};
        return d;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&,
                 const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    ViewSize view_size() const override { return vs_; }
    void on_view_opened(pulp::view::View&) override {
        ++opened;
    }
    void on_view_closed(pulp::view::View&) override {
        ++closed;
    }
    int opened = 0;
    int closed = 0;

  private:
    ViewSize vs_;
};

// Build a PulpClapPlugin whose bridge reports `vs` as its size hints.
void make_clap_plugin_with_size(
    pulp::format::clap_adapter::PulpClapPlugin& data, ViewSize vs) {
    data.processor = std::make_unique<ClapResizeProcessor>(vs);
    pulp::format::clap_adapter::legacy_gui(data).bridge =
        std::make_unique<pulp::format::ViewBridge>(*data.processor, data.store);
    data.plugin.plugin_data = &data;
}

}  // namespace

TEST_CASE("CLAP gui_can_resize follows the min-bounds convention",
          "[clap][entry][gui][resize][issue-pam-g1]") {
    using namespace pulp::format::clap_generic;

    pulp::format::clap_adapter::PulpClapPlugin fixed;
    make_clap_plugin_with_size(fixed, ViewSize{400, 300, 0, 0, 0, 0, 0.0});
    REQUIRE_FALSE(gui_can_resize(&fixed.plugin));

    pulp::format::clap_adapter::PulpClapPlugin resizable;
    make_clap_plugin_with_size(
        resizable, ViewSize{400, 300, 200, 150, 800, 600, 0.0});
    REQUIRE(gui_can_resize(&resizable.plugin));
}

TEST_CASE("CLAP gui_get_resize_hints preserve_aspect_ratio tracks the contract",
          "[clap][entry][gui][resize][issue-pam-g1]") {
    using namespace pulp::format::clap_generic;

    // Resizable + aspect_ratio>0 → aspect held.
    pulp::format::clap_adapter::PulpClapPlugin locked;
    make_clap_plugin_with_size(
        locked, ViewSize{400, 300, 200, 150, 800, 600, 400.0 / 300.0});
    clap_gui_resize_hints_t h_locked{};
    REQUIRE(gui_get_resize_hints(&locked.plugin, &h_locked));
    REQUIRE(h_locked.preserve_aspect_ratio);

    // Resizable + aspect_ratio==0 → free drag, aspect NOT held.
    pulp::format::clap_adapter::PulpClapPlugin free;
    make_clap_plugin_with_size(
        free, ViewSize{400, 300, 200, 150, 800, 600, 0.0});
    clap_gui_resize_hints_t h_free{};
    REQUIRE(gui_get_resize_hints(&free.plugin, &h_free));
    REQUIRE_FALSE(h_free.preserve_aspect_ratio);
    REQUIRE(h_free.can_resize_horizontally);
    REQUIRE(h_free.can_resize_vertically);
}

TEST_CASE("CLAP gui_adjust_size free-resize clamps min/max without aspect snap",
          "[clap][entry][gui][resize][issue-pam-g1]") {
    using namespace pulp::format::clap_generic;

    pulp::format::clap_adapter::PulpClapPlugin free;
    make_clap_plugin_with_size(
        free, ViewSize{400, 300, 200, 150, 800, 600, 0.0});

    // Off-aspect request inside bounds returned verbatim (aspect lock would
    // have snapped (800,300) → (400,300)).
    uint32_t w = 800, h = 300;
    REQUIRE(gui_adjust_size(&free.plugin, &w, &h));
    REQUIRE(w == 800);
    REQUIRE(h == 300);

    // Below-min clamps up on each axis independently, no aspect re-snap.
    w = 100; h = 100;
    REQUIRE(gui_adjust_size(&free.plugin, &w, &h));
    REQUIRE(w == 200);
    REQUIRE(h == 150);

    // Above-max clamps down on each axis.
    w = 4000; h = 4000;
    REQUIRE(gui_adjust_size(&free.plugin, &w, &h));
    REQUIRE(w == 800);
    REQUIRE(h == 600);
}

TEST_CASE("CLAP gui_adjust_size aspect-locked behavior is unchanged (regression pin)",
          "[clap][entry][gui][resize][issue-pam-g1]") {
    using namespace pulp::format::clap_generic;

    // Resizable + aspect_ratio>0 keeps today's aspect snap: (800,300) → (400,300).
    pulp::format::clap_adapter::PulpClapPlugin locked;
    make_clap_plugin_with_size(
        locked, ViewSize{400, 300, 200, 150, 800, 600, 400.0 / 300.0});
    uint32_t w = 800, h = 300;
    REQUIRE(gui_adjust_size(&locked.plugin, &w, &h));
    REQUIRE(w == 400);
    REQUIRE(h == 300);
}

namespace {

struct FakeClapGuiHost {
    clap_host_t host{};
    clap_host_gui_t gui{};
    bool accept = true;
    uint32_t requested_width = 0;
    uint32_t requested_height = 0;
    int requests = 0;

    FakeClapGuiHost() {
        host.clap_version = CLAP_VERSION;
        host.host_data = this;
        host.name = "Pulp resize test host";
        host.vendor = "Pulp";
        host.url = "https://pulp.audio";
        host.version = "1";
        host.get_extension = [](const clap_host_t* h, const char* id)
            -> const void* {
            auto* self = static_cast<FakeClapGuiHost*>(h->host_data);
            return std::strcmp(id, CLAP_EXT_GUI) == 0 ? &self->gui : nullptr;
        };
        gui.request_resize = [](const clap_host_t* h, uint32_t width,
                                uint32_t height) -> bool {
            auto* self = static_cast<FakeClapGuiHost*>(h->host_data);
            ++self->requests;
            self->requested_width = width;
            self->requested_height = height;
            return self->accept;
        };
    }
};

class FakePluginViewHost final : public pulp::view::PluginViewHost {
public:
    pulp::view::NativeViewHandle native_handle() override { return nullptr; }
    void attach_to_parent(pulp::view::NativeViewHandle parent) override {
        ++attach_calls;
        attached = accept_attach && parent != nullptr;
    }
    bool is_attached() const noexcept override {
        return attached;
    }
    void detach() override {
        attached = false;
    }
    void repaint() override {}
    bool present_first_frame() override {
        ++first_frames;
        return attached;
    }
    void set_size(uint32_t width, uint32_t height) override {
        size_ = {width, height};
    }
    Size get_size() const override { return size_; }
    void set_design_viewport(float width, float height) override {
        design_width = width;
        design_height = height;
    }
    void set_fixed_aspect_ratio(float ratio) override {
        aspect_ratio = ratio;
    }
    void set_scale_factor(float scale) override {
        scale_factor_value = scale;
    }
    float scale_factor() const override {
        return scale_factor_value;
    }

    Size size_{};
    float design_width = 0.0f;
    float design_height = 0.0f;
    float aspect_ratio = 0.0f;
    float scale_factor_value = 1.0f;
    bool accept_attach = true;
    bool attached = false;
    int attach_calls = 0;
    int first_frames = 0;
};

}  // namespace

#if defined(__linux__)
TEST_CASE("CLAP legacy GUI converts Linux host pixels at scale 1, 1.5 and 2",
          "[clap][entry][gui][scale][linux][issue-14502]") {
    using namespace pulp::format::clap_generic;

    pulp::format::clap_adapter::PulpClapPlugin data;
    make_clap_plugin_with_size(data, ViewSize{400, 300, 200, 150, 800, 600, 4.0 / 3.0});
    auto host = std::make_unique<FakePluginViewHost>();
    auto* host_raw = host.get();
    pulp::format::clap_adapter::legacy_gui(data).editor_host = std::move(host);

    for (const double scale : {1.0, 1.5, 2.0}) {
        REQUIRE(gui_set_scale(&data.plugin, scale));
        uint32_t width = 0;
        uint32_t height = 0;
        REQUIRE(gui_get_size(&data.plugin, &width, &height));
        CHECK(width == static_cast<uint32_t>(400.0 * scale + 0.5));
        CHECK(height == static_cast<uint32_t>(300.0 * scale + 0.5));
        CHECK(host_raw->scale_factor() == Catch::Approx(scale));

        REQUIRE(gui_set_size(&data.plugin, static_cast<uint32_t>(800.0 * scale + 0.5),
                             static_cast<uint32_t>(600.0 * scale + 0.5)));
        CHECK(host_raw->get_size().width == 800);
        CHECK(host_raw->get_size().height == 600);

        width = static_cast<uint32_t>(800.0 * scale + 0.5);
        height = static_cast<uint32_t>(300.0 * scale + 0.5);
        REQUIRE(gui_adjust_size(&data.plugin, &width, &height));
        CHECK(width == static_cast<uint32_t>(400.0 * scale + 0.5));
        CHECK(height == static_cast<uint32_t>(300.0 * scale + 0.5));
    }
}
#endif

TEST_CASE("CLAP native attachment refusal leaves the editor unopened and retryable",
          "[clap][entry][gui][attach]") {
    using namespace pulp::format::clap_generic;

    pulp::format::clap_adapter::PulpClapPlugin data;
    make_clap_plugin_with_size(data, ViewSize{400, 300});
    auto& processor = static_cast<ClapResizeProcessor&>(*data.processor);
    auto options = pulp::format::ViewBridge::Options::hosted_editor();
    options.content_first_open = true;
    pulp::format::clap_adapter::legacy_gui(data).bridge =
        std::make_unique<pulp::format::ViewBridge>(processor, data.store, options);
    REQUIRE(pulp::format::clap_adapter::legacy_gui(data).bridge->open());
    auto editor_host = std::make_unique<FakePluginViewHost>();
    auto& native_host = *editor_host;
    native_host.accept_attach = false;
    pulp::format::clap_adapter::legacy_gui(data).editor_host = std::move(editor_host);

    clap_window_t parent{};
#ifdef __APPLE__
    parent.api = CLAP_WINDOW_API_COCOA;
    parent.cocoa = &parent;
#elif defined(_WIN32)
    parent.api = CLAP_WINDOW_API_WIN32;
    parent.win32 = &parent;
#elif defined(__linux__)
    parent.api = CLAP_WINDOW_API_X11;
    parent.x11 = 1;
#endif
    REQUIRE_FALSE(gui_set_parent(&data.plugin, &parent));
    CHECK(native_host.attach_calls == 1);
    CHECK_FALSE(native_host.is_attached());
    CHECK(processor.opened == 0);
    CHECK(processor.closed == 0);
    CHECK(native_host.first_frames == 0);
    REQUIRE(pulp::format::clap_adapter::legacy_gui(data).bridge->is_open());

    native_host.accept_attach = true;
    REQUIRE(gui_set_parent(&data.plugin, &parent));
    CHECK(native_host.attach_calls == 2);
    CHECK(native_host.is_attached());
    CHECK(processor.opened == 1);
    CHECK(native_host.first_frames == 1);
    gui_destroy(&data.plugin);
    CHECK(processor.closed == 1);
}

TEST_CASE("CLAP editor resize negotiates through the host and rolls back refusal",
          "[clap][entry][gui][resize][editor-request]") {
    using namespace pulp::format::clap_generic;

    pulp::format::clap_adapter::PulpClapPlugin data;
    make_clap_plugin_with_size(
        data, ViewSize{400, 300, 200, 150, 800, 600, 4.0 / 3.0});
    FakeClapGuiHost host;
    data.host = &host.host;
    auto editor_host = std::make_unique<FakePluginViewHost>();
    auto* editor_host_ptr = editor_host.get();
    pulp::format::clap_adapter::legacy_gui(data).editor_host = std::move(editor_host);
    install_editor_resize_handler(data);

    REQUIRE(data.processor->request_editor_resize(640, 480));
    REQUIRE(host.requests == 1);
    REQUIRE(host.requested_width == 640);
    REQUIRE(host.requested_height == 480);
    REQUIRE(pulp::format::clap_adapter::legacy_gui(data).bridge->size_hints().preferred_width ==
            640);
    REQUIRE(pulp::format::clap_adapter::legacy_gui(data).bridge->size_hints().preferred_height ==
            480);
    REQUIRE_THAT(editor_host_ptr->design_width, WithinAbs(640.0, 0.001));
    REQUIRE_THAT(editor_host_ptr->design_height, WithinAbs(480.0, 0.001));
    REQUIRE_THAT(editor_host_ptr->aspect_ratio, WithinAbs(4.0 / 3.0, 0.001));

    host.accept = false;
    REQUIRE_FALSE(data.processor->request_editor_resize(700, 500));
    REQUIRE(host.requests == 2);
    REQUIRE(pulp::format::clap_adapter::legacy_gui(data).bridge->size_hints().preferred_width ==
            640);
    REQUIRE(pulp::format::clap_adapter::legacy_gui(data).bridge->size_hints().preferred_height ==
            480);

    data.host = nullptr;
    REQUIRE_FALSE(data.processor->request_editor_resize(720, 540));
    REQUIRE(pulp::format::clap_adapter::legacy_gui(data).bridge->size_hints().preferred_width ==
            640);

    gui_destroy(&data.plugin);
    REQUIRE_FALSE(data.processor->request_editor_resize(720, 540));
}

TEST_CASE("CLAP responsive editor resize never re-pins the design viewport",
          "[clap][entry][gui][resize][editor-request][responsive]") {
    using namespace pulp::format::clap_generic;

    ViewSize hints{400, 300, 200, 150, 800, 600, 4.0 / 3.0,
                   1320, 860};
    hints.viewport_policy = pulp::format::ViewportPolicy::Responsive;
    pulp::format::clap_adapter::PulpClapPlugin data;
    make_clap_plugin_with_size(data, hints);
    FakeClapGuiHost host;
    data.host = &host.host;
    auto editor_host = std::make_unique<FakePluginViewHost>();
    auto* editor_host_ptr = editor_host.get();
    pulp::format::clap_adapter::legacy_gui(data).editor_host = std::move(editor_host);
    install_editor_resize_handler(data);

    REQUIRE(data.processor->request_editor_resize(640, 480));
    CHECK(editor_host_ptr->design_width == 0.0f);
    CHECK(editor_host_ptr->design_height == 0.0f);
    CHECK_THAT(editor_host_ptr->aspect_ratio, WithinAbs(4.0 / 3.0, 0.001));

    gui_destroy(&data.plugin);
}

TEST_CASE("CLAP editor resize handler fails closed after bridge teardown",
          "[clap][entry][gui][resize][editor-request]") {
    using namespace pulp::format::clap_generic;

    pulp::format::clap_adapter::PulpClapPlugin data;
    make_clap_plugin_with_size(
        data, ViewSize{400, 300, 200, 150, 800, 600, 4.0 / 3.0});
    FakeClapGuiHost host;
    data.host = &host.host;
    install_editor_resize_handler(data);
    pulp::format::clap_adapter::legacy_gui(data).bridge.reset();

    REQUIRE_FALSE(data.processor->request_editor_resize(640, 480));
    REQUIRE(host.requests == 0);

    pulp::format::clap_adapter::PulpClapPlugin empty;
    install_editor_resize_handler(empty);
}
#endif // PULP_FORMAT_LEGACY_VIEW

TEST_CASE("CLAP publishes Processor note names to the host",
          "[clap][entry][note-name]") {
    REQUIRE(clap_entry.init("test"));
    auto* factory = static_cast<const clap_plugin_factory_t*>(
        clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);

    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));

    auto* note_name = static_cast<const clap_plugin_note_name_t*>(
        plugin->get_extension(plugin, CLAP_EXT_NOTE_NAME));
    // Offered unconditionally: a plugin that names notes only after loading a
    // kit still needs the extension, and hosts query it once at init.
    REQUIRE(note_name != nullptr);

    // A processor that names nothing reports nothing, and the host falls back
    // to bare pitches.
    REQUIRE(note_name->count(plugin) == 0);
    clap_note_name_t out{};
    REQUIRE_FALSE(note_name->get(plugin, 0, &out));

    auto* proc = test_clap::g_last_processor;
    REQUIRE(proc != nullptr);
    proc->published_note_names = {
        {.name = "Kick", .port = -1, .channel = -1, .key = 36},
        {.name = "Snare", .port = 0, .channel = 9, .key = 38},
    };

    REQUIRE(note_name->count(plugin) == 2);

    REQUIRE(note_name->get(plugin, 0, &out));
    REQUIRE(std::string(out.name) == "Kick");
    REQUIRE(out.key == 36);
    REQUIRE(out.port == -1);
    REQUIRE(out.channel == -1);

    REQUIRE(note_name->get(plugin, 1, &out));
    REQUIRE(std::string(out.name) == "Snare");
    REQUIRE(out.key == 38);
    REQUIRE(out.port == 0);
    REQUIRE(out.channel == 9);

    // Out-of-range index declines rather than reading past the list.
    REQUIRE_FALSE(note_name->get(plugin, 2, &out));
    // A null out-pointer is refused rather than dereferenced.
    REQUIRE_FALSE(note_name->get(plugin, 0, nullptr));

    plugin->destroy(plugin);
    clap_entry.deinit();
}

TEST_CASE("Processor note-name change flag is a one-shot edge",
          "[clap][note-name]") {
    test_clap::TestProcessor processor;

    REQUIRE_FALSE(processor.note_names_change_pending());
    REQUIRE_FALSE(processor.consume_note_names_changed_flag());

    processor.flag_note_names_changed();
    // Peeking must not drain the edge — the adapter peeks on the audio thread
    // to decide whether to ask the host for a main-thread callback, then
    // consumes it there.
    REQUIRE(processor.note_names_change_pending());
    REQUIRE(processor.note_names_change_pending());

    REQUIRE(processor.consume_note_names_changed_flag());
    REQUIRE_FALSE(processor.consume_note_names_changed_flag());
    REQUIRE_FALSE(processor.note_names_change_pending());
}

// PulpGain through the CLAP adapter. These run in the core suite, not only in
// the example's own tests, so a build without examples still covers them.
namespace {
struct PulpGainClapFixture {
    static constexpr uint32_t kFrames = 64;
    static constexpr int kChannels = 2;

    pulp::format::clap_adapter::PulpClapPlugin* plugin = nullptr;
    bool active = false;

    PulpGainClapFixture() {
        plugin = new pulp::format::clap_adapter::PulpClapPlugin();
        plugin->factory = pulp::examples::create_pulp_gain;
        plugin->plugin.plugin_data = plugin;
        REQUIRE(pulp::format::clap_adapter::clap_init(&plugin->plugin));
        REQUIRE(pulp::format::clap_adapter::clap_activate(&plugin->plugin, 48000.0, 32, kFrames));
        active = true;
    }

    ~PulpGainClapFixture() {
        if (active)
            pulp::format::clap_adapter::clap_deactivate(&plugin->plugin);
        if (plugin)
            pulp::format::clap_adapter::clap_destroy(&plugin->plugin);
    }

    clap_process_status run(clap_audio_buffer_t& audio_in, clap_audio_buffer_t& audio_out) {
        clap_process_t proc{};
        proc.frames_count = kFrames;
        proc.audio_inputs = &audio_in;
        proc.audio_inputs_count = 1;
        proc.audio_outputs = &audio_out;
        proc.audio_outputs_count = 1;
        return pulp::format::clap_adapter::clap_process(&plugin->plugin, &proc);
    }
};
} // namespace

TEST_CASE("PulpGain CLAP at 0 dB is bit-transparent, including after a round trip",
          "[clap][null-test]") {
    PulpGainClapFixture fx;
    std::array<float, PulpGainClapFixture::kFrames> in_l{}, in_r{}, out_l{}, out_r{};
    std::uint32_t seed = 3;
    for (std::size_t i = 0; i < in_l.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        in_l[i] = static_cast<float>(seed >> 8) / 16777216.0f - 0.5f;
        in_r[i] = in_l[i] * 0.377f;
    }
    float* ins[2] = {in_l.data(), in_r.data()};
    float* outs[2] = {out_l.data(), out_r.data()};
    clap_audio_buffer_t audio_in{};
    audio_in.data32 = ins;
    audio_in.channel_count = 2;
    clap_audio_buffer_t audio_out{};
    audio_out.data32 = outs;
    audio_out.channel_count = 2;

    struct Events {
        std::vector<clap_event_param_value_t> values;
        static uint32_t size(const clap_input_events_t* list) {
            return static_cast<uint32_t>(static_cast<Events*>(list->ctx)->values.size());
        }
        static const clap_event_header_t* get(const clap_input_events_t* list, uint32_t i) {
            return &static_cast<Events*>(list->ctx)->values[i].header;
        }
    } events;
    const clap_input_events_t in_events{&events, &Events::size, &Events::get};
    const auto run = [&](std::initializer_list<double> db_per_gain) {
        events.values.clear();
        for (const double db : db_per_gain) {
            for (const auto id : {pulp::examples::kInputGain, pulp::examples::kOutputGain}) {
                clap_event_param_value_t ev{};
                ev.header.size = sizeof(ev);
                ev.header.type = CLAP_EVENT_PARAM_VALUE;
                ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
                ev.param_id = id;
                ev.note_id = -1;
                ev.port_index = -1;
                ev.channel = -1;
                ev.key = -1;
                ev.value = db;
                events.values.push_back(ev);
            }
        }
        clap_process_t proc{};
        proc.frames_count = PulpGainClapFixture::kFrames;
        proc.audio_inputs = &audio_in;
        proc.audio_inputs_count = 1;
        proc.audio_outputs = &audio_out;
        proc.audio_outputs_count = 1;
        proc.in_events = &in_events;
        REQUIRE(pulp::format::clap_adapter::clap_process(&fx.plugin->plugin, &proc) ==
                CLAP_PROCESS_CONTINUE);
    };
    const auto require_null = [&] {
        for (std::size_t i = 0; i < in_l.size(); ++i) {
            REQUIRE(out_l[i] == in_l[i]);
            REQUIRE(out_r[i] == in_r[i]);
        }
    };

    run({});
    require_null();
    run({6.0});
    REQUIRE(out_l[1] != in_l[1]);
    run({0.0});
    require_null();
}

TEST_CASE("PulpGain CLAP parses back the text it shows for every parameter",
          "[clap][entry][params]") {
    // A validator converts each parameter's value to text and back and
    // expects the conversion to work for all parameters or none. Bypass, a
    // Toggle with no labels shown as "0"/"1", must parse like the gains.
    PulpGainClapFixture fx;
    const auto& params = pulp::format::clap_generic::params_ext;
    const auto* plugin = &fx.plugin->plugin;
    const uint32_t count = params.count(plugin);
    REQUIRE(count >= 3);
    for (uint32_t i = 0; i < count; ++i) {
        clap_param_info_t info{};
        REQUIRE(params.get_info(plugin, i, &info));
        INFO(info.name);
        for (const double value : {info.min_value, info.default_value, info.max_value}) {
            char shown[256]{};
            REQUIRE(params.value_to_text(plugin, info.id, value, shown, sizeof(shown)));
            double parsed = 0.0;
            REQUIRE(params.text_to_value(plugin, info.id, shown, &parsed));
            char reshown[256]{};
            REQUIRE(params.value_to_text(plugin, info.id, parsed, reshown, sizeof(reshown)));
            REQUIRE(std::string(reshown) == std::string(shown));
        }
    }
}

TEST_CASE("CLAP instrument with declared inputs advertises its audio input ports",
          "[clap][entry][instrument]") {
    // Bitwig and other CLAP hosts route audio into an instrument through its
    // input ports; the instrument feature does not hide them.
    pulp::format::PluginDescriptor instrument{};
    instrument.name = "InputInstrument";
    instrument.manufacturer = "PulpTest";
    instrument.bundle_id = "com.pulp.test.input-instrument";
    instrument.version = "1.0.0";
    instrument.category = pulp::format::PluginCategory::Instrument;
    instrument.input_buses = {{"Main In", 2, true}, {"Side Chain", 2, true}};
    instrument.output_buses = {{"Main Out", 2}};
    instrument.accepts_midi = true;

    pulp::format::clap_adapter::PulpClapPlugin data;
    data.descriptor_snapshot = instrument;
    clap_plugin_t plugin{};
    plugin.plugin_data = &data;

    REQUIRE(pulp::format::clap_generic::audio_ports_count(&plugin, true) == 2);
    clap_audio_port_info_t port{};
    REQUIRE(pulp::format::clap_generic::audio_ports_get(&plugin, 0, true, &port));
    REQUIRE(std::string(port.name) == "Main In");
    REQUIRE(port.channel_count == 2);
    REQUIRE((port.flags & CLAP_AUDIO_PORT_IS_MAIN) != 0);
    REQUIRE(pulp::format::clap_generic::audio_ports_get(&plugin, 1, true, &port));
    REQUIRE(std::string(port.name) == "Side Chain");
    REQUIRE((port.flags & CLAP_AUDIO_PORT_IS_MAIN) == 0);
    REQUIRE(pulp::format::clap_generic::note_ports_count(&plugin, true) == 1);
}

// A host may call process with fewer input buffers than the plug-in declares
// ports (simple hosts give an instrument none). The adapter treats each
// missing port as silence of the declared width and still runs the Processor.
namespace {
struct MissingInputProbe : pulp::format::Processor {
    static inline int process_calls = 0;
    static inline std::size_t last_input_channels = 0;
    static inline float last_input_peak = 0.0f;

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "MissingInputProbe",
            .manufacturer = "PulpTest",
            .bundle_id = "com.pulp.test.missing-input-probe",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Instrument,
            .input_buses = {{"Audio In", 2}},
            .output_buses = {{"Audio Out", 2}},
        };
    }
    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter(
            {.id = 1, .name = "Level", .unit = "", .range = {0.0f, 1.0f, 0.0f, 0.01f}});
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in, pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&, const pulp::format::ProcessContext&) override {
        ++process_calls;
        last_input_channels = in.num_channels();
        last_input_peak = 0.0f;
        for (std::size_t ch = 0; ch < in.num_channels(); ++ch)
            for (std::size_t i = 0; i < in.num_samples(); ++i)
                last_input_peak = std::max(last_input_peak, std::abs(in.channel(ch)[i]));
        for (std::size_t ch = 0; ch < out.num_channels(); ++ch)
            for (std::size_t i = 0; i < out.num_samples(); ++i)
                out.channel(ch)[i] = 0.25f;
    }
};

struct MissingInputFixture {
    static constexpr uint32_t kFrames = 64;
    pulp::format::clap_adapter::PulpClapPlugin* plugin = nullptr;
    std::array<float, kFrames> out_l{}, out_r{}, in_l{}, in_r{};
    float* outs[2] = {out_l.data(), out_r.data()};
    float* ins[2] = {in_l.data(), in_r.data()};
    clap_audio_buffer_t audio_out{};
    clap_audio_buffer_t audio_in{};

    MissingInputFixture() {
        MissingInputProbe::process_calls = 0;
        plugin = new pulp::format::clap_adapter::PulpClapPlugin();
        plugin->factory = [] {
            return std::unique_ptr<pulp::format::Processor>(new MissingInputProbe);
        };
        plugin->plugin.plugin_data = plugin;
        REQUIRE(pulp::format::clap_adapter::clap_init(&plugin->plugin));
        REQUIRE(pulp::format::clap_adapter::clap_activate(&plugin->plugin, 48000.0, 32, kFrames));
        audio_out.data32 = outs;
        audio_out.channel_count = 2;
        audio_in.data32 = ins;
        audio_in.channel_count = 2;
    }
    ~MissingInputFixture() {
        pulp::format::clap_adapter::clap_deactivate(&plugin->plugin);
        pulp::format::clap_adapter::clap_destroy(&plugin->plugin);
    }

    clap_process_status run(clap_audio_buffer_t* inputs, uint32_t input_count,
                            const clap_input_events_t* events = nullptr) {
        out_l.fill(-1.0f);
        out_r.fill(-1.0f);
        clap_process_t proc{};
        proc.frames_count = kFrames;
        proc.audio_inputs = inputs;
        proc.audio_inputs_count = input_count;
        proc.audio_outputs = &audio_out;
        proc.audio_outputs_count = 1;
        proc.in_events = events;
        return pulp::format::clap_adapter::clap_process(&plugin->plugin, &proc);
    }
    bool output_is_zero() const {
        return std::all_of(out_l.begin(), out_l.end(), [](float v) { return v == 0.0f; });
    }
};
} // namespace

TEST_CASE("CLAP process with no input buffers still runs the processor", "[clap][entry][layout]") {
    MissingInputFixture fx;

    struct Events {
        clap_event_param_value_t ev{};
        static uint32_t size(const clap_input_events_t*) {
            return 1;
        }
        static const clap_event_header_t* get(const clap_input_events_t* l, uint32_t) {
            return &static_cast<Events*>(l->ctx)->ev.header;
        }
    } events;
    events.ev.header.size = sizeof(events.ev);
    events.ev.header.type = CLAP_EVENT_PARAM_VALUE;
    events.ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    events.ev.param_id = 1;
    events.ev.note_id = events.ev.port_index = events.ev.channel = events.ev.key = -1;
    events.ev.value = 0.75;
    const clap_input_events_t in_events{&events, &Events::size, &Events::get};

    REQUIRE(fx.plugin->store.get_value(1) == 0.0f);
    REQUIRE(fx.run(nullptr, 0, &in_events) == CLAP_PROCESS_CONTINUE);
    REQUIRE(MissingInputProbe::process_calls == 1);
    REQUIRE(MissingInputProbe::last_input_channels == 2);
    REQUIRE(MissingInputProbe::last_input_peak == 0.0f);
    REQUIRE(fx.out_l[0] == 0.25f);
    REQUIRE(fx.out_r[MissingInputFixture::kFrames - 1] == 0.25f);
    REQUIRE(fx.plugin->store.get_value(1) == 0.75f);

    // A fully supplied layout is untouched by the padding path.
    REQUIRE(fx.run(&fx.audio_in, 1) == CLAP_PROCESS_CONTINUE);
    REQUIRE(MissingInputProbe::process_calls == 2);
}

TEST_CASE("CLAP process logs the missing input ports once per instance", "[clap][entry][layout]") {
    pulp::runtime::CaptureLogSink capture;
    pulp::runtime::ScopedLogSink scoped(capture);
    MissingInputFixture fx;

    const auto count = [&] {
        std::size_t n = 0;
        for (const auto& r : capture.records())
            if (r.message.find("fewer audio input ports") != std::string::npos)
                ++n;
        return n;
    };
    for (int i = 0; i < 3; ++i)
        REQUIRE(fx.run(nullptr, 0) == CLAP_PROCESS_CONTINUE);
    pulp::format::clap_adapter::clap_on_main_thread(&fx.plugin->plugin);
    REQUIRE(count() == 1);
    for (int i = 0; i < 3; ++i)
        REQUIRE(fx.run(nullptr, 0) == CLAP_PROCESS_CONTINUE);
    pulp::format::clap_adapter::clap_on_main_thread(&fx.plugin->plugin);
    REQUIRE(count() == 1);
}

TEST_CASE("CLAP process still rejects malformed input layouts", "[clap][entry][layout]") {
    MissingInputFixture fx;

    SECTION("more input ports than declared") {
        clap_audio_buffer_t two[2] = {fx.audio_in, fx.audio_in};
        REQUIRE(fx.run(two, 2) == CLAP_PROCESS_CONTINUE);
        REQUIRE(MissingInputProbe::process_calls == 0);
        REQUIRE(fx.output_is_zero());
    }
    SECTION("null array with a non-zero count") {
        REQUIRE(fx.run(nullptr, 1) == CLAP_PROCESS_CONTINUE);
        REQUIRE(MissingInputProbe::process_calls == 0);
        REQUIRE(fx.output_is_zero());
    }
    SECTION("wrong channel count") {
        fx.audio_in.channel_count = 1;
        REQUIRE(fx.run(&fx.audio_in, 1) == CLAP_PROCESS_CONTINUE);
        REQUIRE(MissingInputProbe::process_calls == 0);
        REQUIRE(fx.output_is_zero());
    }
    SECTION("null channel pointer") {
        fx.ins[1] = nullptr;
        REQUIRE(fx.run(&fx.audio_in, 1) == CLAP_PROCESS_CONTINUE);
        REQUIRE(MissingInputProbe::process_calls == 0);
        REQUIRE(fx.output_is_zero());
    }
}

namespace {
struct StateKeeperClapHost {
    ParamFlushHost host;
    const clap_plugin_t* plugin = nullptr;
    const clap_plugin_state_t* state = nullptr;
    pulp::test::StateKeeperProcessor* processor = nullptr;
    StateKeeperClapHost() {
        auto* factory = static_cast<const clap_plugin_factory_t*>(
            clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
        REQUIRE(factory);
        auto* desc = factory->get_plugin_descriptor(factory, 0);
        REQUIRE(desc);
        plugin = factory->create_plugin(factory, &host.host, desc->id);
        REQUIRE(plugin);
        REQUIRE(plugin->init(plugin));
        processor = pulp::test::StateKeeperProcessor::last;
        state =
            static_cast<const clap_plugin_state_t*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
        REQUIRE(state);
    }
    ~StateKeeperClapHost() {
        plugin->destroy(plugin);
    }
    std::vector<uint8_t> save() {
        MemoryStream sink;
        clap_ostream_t out{.ctx = &sink, .write = stream_write};
        REQUIRE(state->save(plugin, &out));
        return sink.bytes;
    }
    void load(const std::vector<uint8_t>& bytes) {
        MemoryStream source{.bytes = bytes};
        clap_istream_t in{.ctx = &source, .read = stream_read};
        state->load(plugin, &in);
    }
    void tell_host() {
        plugin->on_main_thread(plugin);
    }
    void play() {
        REQUIRE(plugin->activate(plugin, 48000, 1, 64));
        REQUIRE(plugin->start_processing(plugin));
        float left[64]{}, right[64]{}, out_left[64]{}, out_right[64]{};
        float* inputs[]{left, right};
        float* outputs[]{out_left, out_right};
        clap_audio_buffer_t input{.data32 = inputs, .channel_count = 2};
        clap_audio_buffer_t output{.data32 = outputs, .channel_count = 2};
        EventList none;
        clap_input_events_t in{.ctx = &none, .size = events_size, .get = events_get};
        CapturedOutputEvents out;
        clap_process_t block{};
        block.frames_count = 64;
        block.audio_inputs = &input;
        block.audio_inputs_count = 1;
        block.audio_outputs = &output;
        block.audio_outputs_count = 1;
        block.in_events = &in;
        block.out_events = &out.api;
        REQUIRE(plugin->process(plugin, &block) != CLAP_PROCESS_ERROR);
        plugin->stop_processing(plugin);
        plugin->deactivate(plugin);
    }
};
} // namespace

TEST_CASE("CLAP state keeps saved work through a failed save and a refused load",
          "[clap][entry][state][state-keeper]") {
    ScopedClapFactory record(pulp::test::create_state_keeper_processor);
    REQUIRE(clap_entry.init("test"));
    pulp::test::check_state_keeper([] { return std::make_unique<StateKeeperClapHost>(); });
    clap_entry.deinit();
}

TEST_CASE("CLAP failed save with parameter-owning payload keeps current parameters",
          "[clap][entry][state][owned-state]") {
    ScopedClapFactory record(test_clap::create_test);
    REQUIRE(clap_entry.init("test"));
    auto* factory =
        static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    auto* desc = factory->get_plugin_descriptor(factory, 0);
    auto open = [&] {
        const auto* plugin = factory->create_plugin(factory, nullptr, desc->id);
        REQUIRE(plugin != nullptr);
        REQUIRE(plugin->init(plugin));
        auto* processor = test_clap::g_last_processor;
        auto* state =
            static_cast<const clap_plugin_state_t*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
        REQUIRE(state != nullptr);
        return std::tuple{plugin, processor, state};
    };
    auto [source, source_processor, source_state] = open();
    source_processor->owns_parameters = true;
    source_processor->state().set_value(1, -12.0f);
    source_processor->plugin_state = "older";
    MemoryStream first;
    clap_ostream_t first_out{.ctx = &first, .write = stream_write};
    REQUIRE(source_state->save(source, &first_out));
    source_processor->state().set_value(1, 6.0f);
    source_processor->throw_on_serialize = true;
    MemoryStream fallback;
    clap_ostream_t fallback_out{.ctx = &fallback, .write = stream_write};
    REQUIRE(source_state->save(source, &fallback_out));
    source->destroy(source);

    auto [target, target_processor, target_state] = open();
    target_processor->owns_parameters = true;
    target_processor->state().set_value(1, 9.0f);
    MemoryStream input{.bytes = fallback.bytes};
    clap_istream_t in{.ctx = &input, .read = stream_read};
    REQUIRE(target_state->load(target, &in));
    CHECK(target_processor->state().get_value(1) == Catch::Approx(6.0f).margin(0.001f));
    target->destroy(target);
    clap_entry.deinit();
}

TEST_CASE("CLAP does not give back a state its host failed to read whole",
          "[clap][entry][state][state-keeper]") {
    ScopedClapFactory record(pulp::test::create_state_keeper_processor);
    REQUIRE(clap_entry.init("test"));
    {
        StateKeeperClapHost host;
        const auto fresh = host.save();
        host.processor->work = "before-error";
        const auto expected = host.save();
        struct HardError {
            const std::vector<uint8_t>& bytes;
            int calls = 0;
        } source{fresh};
        const auto failing_read = [](const clap_istream_t* stream, void* buffer,
                                     uint64_t) -> int64_t {
            auto& source = *static_cast<HardError*>(stream->ctx);
            if (source.calls++ > 0)
                return -1;
            std::memcpy(buffer, source.bytes.data(), source.bytes.size());
            return static_cast<int64_t>(source.bytes.size());
        };
        clap_istream_t in{.ctx = &source, .read = failing_read};
        CHECK_FALSE(host.state->load(host.plugin, &in));
        CHECK(host.processor->work == "before-error");
        CHECK(host.save() == expected);
    }
    clap_entry.deinit();
}
