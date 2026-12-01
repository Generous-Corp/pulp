#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <pulp/audio/audio_device_manager.hpp>
#include <pulp/inspect/audio_inspector.hpp>
#include <pulp/inspect/capabilities.hpp>
#include <pulp/inspect/console_capture.hpp>
#include <pulp/inspect/editor_url.hpp>
#include <pulp/inspect/protocol.hpp>
#include <pulp/inspect/state_inspector.hpp>
#include <pulp/state/store.hpp>

#include <choc/text/choc_JSON.h>

#include "../inspect/src/inspector_overlay_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>

using namespace pulp::inspect;
using namespace pulp::state;

TEST_CASE("Inspector method registry assigns one stable capability to every method",
          "[inspect][capabilities]") {
    const auto capabilities = inspector_capability_registry();
    const auto registry = inspector_method_registry();
    REQUIRE(capabilities.size() == 33);
    REQUIRE_FALSE(registry.empty());

    for (const auto& descriptor : capabilities) {
        CAPTURE(descriptor.id);
        REQUIRE_FALSE(descriptor.id.empty());
        REQUIRE(capability_from_id(descriptor.id) == descriptor.capability);
        REQUIRE(capability_id(descriptor.capability) == descriptor.id);
        REQUIRE(capability_risk(descriptor.capability) == descriptor.risk);
        REQUIRE(capability_is_grantable(descriptor.capability) ==
                descriptor.grantable);
    }

    for (std::size_t i = 0; i < registry.size(); ++i) {
        CAPTURE(registry[i].method);
        REQUIRE_FALSE(registry[i].method.empty());
        REQUIRE(find_inspector_method(registry[i].method) == &registry[i]);
        REQUIRE(capability_from_id(capability_id(registry[i].capability)) ==
                registry[i].capability);
        for (std::size_t j = i + 1; j < registry.size(); ++j)
            REQUIRE(registry[i].method != registry[j].method);
    }

    REQUIRE(find_inspector_method("Unknown.method") == nullptr);
    REQUIRE(find_inspector_method(methods::kTraceQuery)->capability ==
            InspectorCapability::Unavailable);
    REQUIRE(find_inspector_method(methods::kTraceExplain)->capability ==
            InspectorCapability::Unavailable);
}

TEST_CASE("Inspector profiles separate observation, typed control, and runtime evaluation",
          "[inspect][capabilities]") {
    REQUIRE(profile_capabilities(InspectorProfile::Off).empty());
    REQUIRE(profile_capabilities(InspectorProfile::Custom).empty());

    const auto observe = profile_capabilities(InspectorProfile::Observe);
    const auto develop = profile_capabilities(InspectorProfile::Develop);
    const auto expected_observe = std::to_array<InspectorCapability>({
        InspectorCapability::SessionDescribe,
        InspectorCapability::StateRead,
        InspectorCapability::GpuHealthRead,
        InspectorCapability::UiRead,
        InspectorCapability::DiagnosticsRead,
        InspectorCapability::LogsRead,
        InspectorCapability::CaptureImage,
        InspectorCapability::SequencerStateRead,
        InspectorCapability::SequencerTransportRead,
        InspectorCapability::GraphSampleRegionRead,
        InspectorCapability::VendorRead,
    });
    const auto expected_develop = std::to_array<InspectorCapability>({
        InspectorCapability::SessionDescribe,
        InspectorCapability::SessionControl,
        InspectorCapability::StateRead,
        InspectorCapability::GpuHealthRead,
        InspectorCapability::UiRead,
        InspectorCapability::DiagnosticsRead,
        InspectorCapability::LogsRead,
        InspectorCapability::CaptureImage,
        InspectorCapability::UiInput,
        InspectorCapability::TraceControl,
        InspectorCapability::TraceSessionControl,
        InspectorCapability::StateWrite,
        InspectorCapability::TestInput,
        InspectorCapability::AuthoringTweaks,
        InspectorCapability::TelemetryStream,
        InspectorCapability::SequencerStateRead,
        InspectorCapability::SequencerStateEdit,
        InspectorCapability::SequencerTransportRead,
        InspectorCapability::SequencerTransportWrite,
        InspectorCapability::TimelineDocumentSession,
        InspectorCapability::GraphSampleRegionRead,
        InspectorCapability::GraphSampleRegionEdit,
        InspectorCapability::ModulationRouteEdit,
        InspectorCapability::GraphFileReload,
        InspectorCapability::VendorRead,
        InspectorCapability::VendorGesture,
    });
    REQUIRE(std::ranges::equal(observe, expected_observe));
    REQUIRE(std::ranges::equal(develop, expected_develop));
    const auto contains = [](auto capabilities, InspectorCapability expected) {
        return std::find(capabilities.begin(), capabilities.end(), expected) !=
               capabilities.end();
    };

    REQUIRE(contains(observe, InspectorCapability::SessionDescribe));
    REQUIRE(contains(observe, InspectorCapability::StateRead));
    REQUIRE_FALSE(contains(observe, InspectorCapability::StateWrite));
    REQUIRE_FALSE(contains(observe, InspectorCapability::RuntimeEval));

    REQUIRE_FALSE(contains(observe, InspectorCapability::SequencerStateEdit));

    REQUIRE(contains(develop, InspectorCapability::StateWrite));
    REQUIRE(contains(develop, InspectorCapability::SequencerStateRead));
    REQUIRE(contains(develop, InspectorCapability::SequencerStateEdit));
    REQUIRE(contains(develop, InspectorCapability::ModulationRouteEdit));
    REQUIRE(contains(develop, InspectorCapability::TestInput));
    REQUIRE(contains(develop, InspectorCapability::TelemetryStream));
    REQUIRE_FALSE(contains(develop, InspectorCapability::RuntimeEval));
    // Render and destructive vendor tiers always need a single-operation grant.
    REQUIRE_FALSE(contains(develop, InspectorCapability::VendorRender));
    REQUIRE_FALSE(contains(develop, InspectorCapability::VendorDestructive));
    REQUIRE_FALSE(contains(develop, InspectorCapability::Unavailable));

    REQUIRE_FALSE(capability_is_grantable(InspectorCapability::Unavailable));
    REQUIRE(capability_is_grantable(InspectorCapability::RuntimeEval));
    REQUIRE(capability_risk(InspectorCapability::StateRead) ==
            InspectorCapabilityRisk::Sensitive);
    REQUIRE(capability_risk(InspectorCapability::StateWrite) ==
            InspectorCapabilityRisk::Control);
    REQUIRE(capability_risk(InspectorCapability::SequencerStateRead) ==
            InspectorCapabilityRisk::Sensitive);
    REQUIRE(capability_risk(InspectorCapability::SequencerStateEdit) ==
            InspectorCapabilityRisk::Control);
    REQUIRE(capability_is_grantable(InspectorCapability::SequencerStateRead));
    REQUIRE(capability_is_grantable(InspectorCapability::SequencerStateEdit));
    REQUIRE_FALSE(capability_requires_publication_binding(
        InspectorCapability::SequencerStateEdit));
    REQUIRE(capability_risk(InspectorCapability::RuntimeEval) ==
            InspectorCapabilityRisk::Critical);
    REQUIRE(capability_requires_controller_lease(
        InspectorCapability::AuthoringTweaks));
    REQUIRE_FALSE(capability_requires_controller_lease(
        InspectorCapability::CaptureImage));
    REQUIRE(capability_requires_publication_binding(
        InspectorCapability::TraceSessionControl));
    REQUIRE_FALSE(capability_requires_publication_binding(
        InspectorCapability::TraceControl));
    REQUIRE_FALSE(capability_requires_publication_binding(
        InspectorCapability::StateWrite));
    REQUIRE(profile_from_id("develop") == InspectorProfile::Develop);
    REQUIRE_FALSE(profile_from_id("everything").has_value());
}

TEST_CASE("Inspector protocol errors preserve stable code and structured data",
          "[inspect][protocol][errors]") {
    const auto encoded = encode_message(make_error(
        41, "Profile does not grant state writes", "capability_denied",
        R"({"capability":"state.write","profile":"observe"})"));

    InspectorMessage decoded;
    REQUIRE(decode_message(encoded, decoded));
    REQUIRE(decoded.id == 41);
    REQUIRE(decoded.is_error);
    REQUIRE(decoded.params_json == "Profile does not grant state writes");
    REQUIRE(decoded.error_code == "capability_denied");
    const auto data = choc::json::parse(decoded.error_data_json);
    REQUIRE(data["capability"].getString() == "state.write");
    REQUIRE(data["profile"].getString() == "observe");
    REQUIRE_FALSE(data.hasObjectMember("token"));
}

TEST_CASE("ConsoleCapture preserves previous callback ordering",
          "[inspect][console]") {
    ConsoleCapture capture;
    bool previous_saw_empty_capture = false;
    std::string previous_message;

    auto cb = capture.callback([&](std::string_view level, std::string_view message) {
        previous_saw_empty_capture = capture.entries().empty();
        previous_message = std::string(level) + ":" + std::string(message);
    });

    cb("debug", "ordered");

    auto entries = capture.entries();
    REQUIRE(previous_saw_empty_capture);
    REQUIRE(previous_message == "debug:ordered");
    REQUIRE(entries.size() == 1);
    REQUIRE(entries[0].level == "debug");
    REQUIRE(entries[0].message == "ordered");
}

TEST_CASE("Editor URL formatter replaces repeated tokens deterministically",
          "[inspect][editor-url]") {
    auto url = format_editor_url(
        "custom://open?primary={path}&backup={path}&line={line}"
        "&again={line}&col={col}&col2={col}",
        "src/space file.cpp", 27, 4);

    REQUIRE(url ==
            "custom://open?primary=src/space file.cpp&backup=src/space file.cpp"
            "&line=27&again=27&col=4&col2=4");
}

TEST_CASE("Inspector overlay color formatter emits CSS hex with alpha only when needed",
          "[inspect][overlay]") {
    // The overlay's Color is Vellum's where the inspector builds on Vellum's
    // view mirror (PULP_INSPECT_VELLUM_SPELLING), Pulp's canvas otherwise.
#if PULP_INSPECT_VELLUM_UI
    using OverlayColor = ::vellum::canvas::Color;
#else
    using OverlayColor = ::pulp::canvas::Color;
#endif
    REQUIRE(color_to_hex(OverlayColor::rgba8(0x0a, 0x1b, 0x2c)) == "#0a1b2c");
    REQUIRE(color_to_hex(OverlayColor::rgba8(0x0a, 0x1b, 0x2c, 0x7f)) == "#0a1b2c7f");
}

TEST_CASE("AudioInspector MIDI and underrun histories keep newest entries",
          "[inspect][audio]") {
    AudioInspector audio;

    for (int i = 0; i < 205; ++i) {
        audio.log_midi(0x90, static_cast<uint8_t>(i % 128),
                       static_cast<uint8_t>((i * 2) % 128),
                       "midi-" + std::to_string(i));
    }

    auto events = audio.recent_midi();
    REQUIRE(events.size() == 200);
    REQUIRE(events.front().status == 0x90);
    REQUIRE(events.front().data1 == 5);
    REQUIRE(events.front().data2 == 10);
    REQUIRE(events.front().description == "midi-5");
    REQUIRE(events.back().data1 == 204 % 128);
    REQUIRE(events.back().data2 == (204 * 2) % 128);
    REQUIRE(events.back().description == "midi-204");

    AudioConfig cfg;
    cfg.sample_rate = 1000000.0;
    cfg.buffer_size = 1;
    audio.set_config(cfg);
    auto read = audio.config();
    REQUIRE(read.sample_rate == 1000000.0);
    REQUIRE(read.buffer_size == 1);

    audio.set_metering_enabled(true);
    audio.report_levels({{0.75f, 0.5f}});
    auto levels = audio.latest_levels();
    REQUIRE(levels.size() == 1);
    REQUIRE(levels[0].peak == 0.75f);
    REQUIRE(levels[0].rms == 0.5f);

    for (uint64_t frame = 0; frame < 55; ++frame) {
        audio.begin_callback();
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        audio.end_callback(frame);
    }

    auto underruns = audio.recent_underruns();
    REQUIRE(underruns.size() == 50);
    REQUIRE(underruns.front().frame == 5);
    REQUIRE(underruns.back().frame == 54);
    REQUIRE(underruns.front().budget_ms > 0.0f);
    REQUIRE(underruns.front().callback_time_ms > underruns.front().budget_ms);
    REQUIRE_THAT(underruns.front().budget_ms,
                 Catch::Matchers::WithinAbs(0.001f, 0.0001f));
}

TEST_CASE("AudioInspector stores runtime telemetry as latest-value snapshot",
          "[inspect][audio][telemetry][snapshot]") {
    AudioInspector audio;

    auto empty = audio.runtime_telemetry();
    REQUIRE_FALSE(empty.available);
    REQUIRE(empty.xrun_count == 0);
    REQUIRE(empty.process_load.callback_count == 0);

    audio.set_xrun_count(2);
    empty = audio.runtime_telemetry();
    REQUIRE_FALSE(empty.available);
    REQUIRE(empty.xrun_count == 2);
    REQUIRE(empty.process_load.callback_count == 0);

    pulp::audio::AudioProcessLoadSnapshot load;
    load.load = 0.25f;
    load.peak_load = 0.75f;
    load.last_load = 0.50f;
    load.elapsed_ns = 1234;
    load.available_ns = 5678;
    load.callback_count = 9;
    load.overload_count = 2;

    audio.set_runtime_telemetry(load, 3);

    auto snapshot = audio.runtime_telemetry();
    REQUIRE(snapshot.available);
    REQUIRE(snapshot.xrun_count == 3);
    REQUIRE(snapshot.process_load.load == 0.25f);
    REQUIRE(snapshot.process_load.peak_load == 0.75f);
    REQUIRE(snapshot.process_load.last_load == 0.50f);
    REQUIRE(snapshot.process_load.elapsed_ns == 1234);
    REQUIRE(snapshot.process_load.available_ns == 5678);
    REQUIRE(snapshot.process_load.callback_count == 9);
    REQUIRE(snapshot.process_load.overload_count == 2);

    audio.clear_runtime_telemetry();
    snapshot = audio.runtime_telemetry();
    REQUIRE_FALSE(snapshot.available);
    REQUIRE(snapshot.xrun_count == 0);
    REQUIRE(snapshot.process_load.callback_count == 0);
}

TEST_CASE("AudioInspector consumes AudioDeviceManager runtime telemetry",
          "[inspect][audio][telemetry][device-manager]") {
    pulp::audio::AudioDeviceManager manager;
    AudioInspector audio;

    manager.begin_cpu_measure(64, 48000.0f);
    std::this_thread::sleep_for(std::chrono::microseconds(10));
    manager.end_cpu_measure();
    manager.bump_xrun_counter(5);

    const auto manager_snapshot = manager.runtime_telemetry_snapshot();
    audio.set_runtime_telemetry(manager_snapshot.process_load,
                                manager_snapshot.xrun_count);

    const auto inspector_snapshot = audio.runtime_telemetry();
    REQUIRE(inspector_snapshot.available);
    REQUIRE(inspector_snapshot.xrun_count == 5);
    REQUIRE(inspector_snapshot.process_load.callback_count ==
            manager_snapshot.process_load.callback_count);
    REQUIRE(inspector_snapshot.process_load.overload_count ==
            manager_snapshot.process_load.overload_count);
    REQUIRE(inspector_snapshot.process_load.elapsed_ns ==
            manager_snapshot.process_load.elapsed_ns);
    REQUIRE(inspector_snapshot.process_load.available_ns ==
            manager_snapshot.process_load.available_ns);
}

TEST_CASE("StateInspector snapshots metadata, display values, and modulation",
          "[inspect][state]") {
    StateStore store;
    ParamInfo gain;
    gain.id = 7;
    gain.name = "Gain";
    gain.unit = "dB";
    gain.range = {-60.0f, 12.0f, -6.0f, 0.5f};
    gain.to_string = [](float value) {
        return std::to_string(static_cast<int>(value)) + " dB";
    };
    store.add_parameter(gain);
    store.set_value(7, -12.0f);
    store.set_mod_offset(7, 3.0f);

    StateInspector inspector(store);
    auto params = inspector.all_params();

    REQUIRE(params.size() == 1);
    REQUIRE(params[0].id == 7);
    REQUIRE(params[0].name == "Gain");
    REQUIRE(params[0].unit == "dB");
    REQUIRE(params[0].value == -12.0f);
    REQUIRE(params[0].modulated == -9.0f);
    REQUIRE(params[0].default_value == -6.0f);
    REQUIRE(params[0].min == -60.0f);
    REQUIRE(params[0].max == 12.0f);
    REQUIRE(params[0].step == 0.5f);
    REQUIRE(params[0].display_value == "-12 dB");
    REQUIRE_THAT(params[0].normalized,
                 Catch::Matchers::WithinAbs(48.0f / 72.0f, 0.0001f));
}

TEST_CASE("StateInspector writes through and caps recent change history",
          "[inspect][state]") {
    StateStore store;
    ParamInfo mix;
    mix.id = 3;
    mix.name = "Mix";
    mix.unit = "%";
    mix.range = {0.0f, 200.0f, 0.0f};
    store.add_parameter(mix);
    StateInspector inspector(store);

    inspector.set_param(3, 12.5f);
    REQUIRE(store.get_value(3) == 12.5f);

    for (int i = 0; i < 105; ++i)
        inspector.set_param(3, static_cast<float>(i));

    auto changes = inspector.recent_changes();
    REQUIRE(changes.size() == 100);
    REQUIRE(changes.front().id == 3);
    REQUIRE(changes.front().value == 5.0f);
    REQUIRE(changes.back().id == 3);
    REQUIRE(changes.back().value == 104.0f);
}
