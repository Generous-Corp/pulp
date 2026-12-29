#include <catch2/catch_test_macros.hpp>
#include <pulp/format/diagnostic_reporter.hpp>
#include <pulp/format/host_type.hpp>
#include <pulp/state/store.hpp>

using namespace pulp::format;
using namespace pulp::state;

static PluginDescriptor make_desc() {
    PluginDescriptor d;
    d.name = "TestPlugin";
    d.manufacturer = "TestCo";
    d.version = "1.0.0";
    d.bundle_id = "com.testco.testplugin";
    d.category = PluginCategory::Effect;
    return d;
}

static void setup_store(StateStore& s) {
    s.add_parameter({.id = 1, .name = "Gain", .unit = "dB", .range = {-60, 12, 0}});
    s.add_parameter({.id = 2, .name = "Mix", .unit = "%", .range = {0, 100, 50}});
}

TEST_CASE("DiagnosticReporter generates text report", "[format][diagnostic]") {
    DiagnosticReporter diag;
    auto desc = make_desc();
    StateStore store;
    setup_store(store);
    store.set_value(1, -6.0f);

    diag.set_plugin_info(desc, store);
    diag.set_audio_config(44100, 512, 2, 2);

    auto report = diag.generate_report();

    REQUIRE(report.find("Pulp Diagnostic Report") != std::string::npos);
    REQUIRE(report.find("TestPlugin") != std::string::npos);
    REQUIRE(report.find("TestCo") != std::string::npos);
    REQUIRE(report.find("44100") != std::string::npos);
    REQUIRE(report.find("512") != std::string::npos);
    REQUIRE(report.find("Gain") != std::string::npos);
    REQUIRE(report.find("Effect") != std::string::npos);
    REQUIRE(report.find("--- System ---") != std::string::npos);
    REQUIRE(report.find("Architecture:") != std::string::npos);
    REQUIRE(report.find("--- Pulp SDK ---") != std::string::npos);
}

TEST_CASE("DiagnosticReporter generates JSON report", "[format][diagnostic]") {
    DiagnosticReporter diag;
    auto desc = make_desc();
    StateStore store;
    setup_store(store);

    diag.set_plugin_info(desc, store);
    diag.set_audio_config(48000, 256, 2, 2);

    auto json = diag.generate_json();

    REQUIRE(json.find("\"name\": \"TestPlugin\"") != std::string::npos);
    REQUIRE(json.find("\"sampleRate\": 48000") != std::string::npos);
    REQUIRE(json.find("\"parameters\"") != std::string::npos);
    REQUIRE(json.find("\"Gain\"") != std::string::npos);
    REQUIRE(json.find("\"system\": {") != std::string::npos);
    REQUIRE(json.find("\"cpuModel\":") != std::string::npos);
    REQUIRE(json.find("\"sdk\": {") != std::string::npos);
}

TEST_CASE("DiagnosticReporter includes format and host", "[format][diagnostic]") {
    DiagnosticReporter diag;
    auto desc = make_desc();
    StateStore store;
    setup_store(store);

    diag.set_plugin_info(desc, store);
    diag.set_audio_config(44100, 512, 2, 2);
    diag.set_format_name("CLAP");
    diag.set_host_name("Bitwig Studio 5.2");

    auto report = diag.generate_report();
    REQUIRE(report.find("Format: CLAP") != std::string::npos);
    REQUIRE(report.find("Host: Bitwig Studio 5.2") != std::string::npos);
}

TEST_CASE("DiagnosticReporter includes CPU load", "[format][diagnostic]") {
    DiagnosticReporter diag;
    auto desc = make_desc();
    StateStore store;
    setup_store(store);

    diag.set_plugin_info(desc, store);
    diag.set_audio_config(44100, 512, 2, 2);
    diag.set_cpu_load(0.15f, 0.25f);

    auto report = diag.generate_report();
    REQUIRE(report.find("CPU Load: 15") != std::string::npos);
    REQUIRE(report.find("CPU Peak: 25") != std::string::npos);
}

TEST_CASE("DiagnosticReporter custom entries", "[format][diagnostic]") {
    DiagnosticReporter diag;
    auto desc = make_desc();
    StateStore store;
    setup_store(store);

    diag.set_plugin_info(desc, store);
    diag.set_audio_config(44100, 512, 2, 2);
    diag.add_custom_entry("GPU", "Apple M1 Pro");
    diag.add_custom_entry("Driver", "CoreAudio");

    auto report = diag.generate_report();
    REQUIRE(report.find("GPU: Apple M1 Pro") != std::string::npos);
    REQUIRE(report.find("Driver: CoreAudio") != std::string::npos);
}

TEST_CASE("DiagnosticReporter captures parameter values", "[format][diagnostic]") {
    DiagnosticReporter diag;
    auto desc = make_desc();
    StateStore store;
    setup_store(store);
    store.set_value(1, -12.0f);
    store.set_value(2, 75.0f);

    diag.set_plugin_info(desc, store);
    diag.set_audio_config(44100, 512, 2, 2);

    auto report = diag.generate_report();
    REQUIRE(report.find("-12") != std::string::npos);
    REQUIRE(report.find("75") != std::string::npos);
}

TEST_CASE("DiagnosticReporter renders unitless parameters without a unit suffix",
          "[format][diagnostic]") {
    DiagnosticReporter diag;
    auto desc = make_desc();
    StateStore store;
    store.add_parameter({.id = 7, .name = "Shape", .unit = "", .range = {0, 1, 0.25f}});
    store.set_value(7, 0.5f);

    diag.set_plugin_info(desc, store);

    auto report = diag.generate_report();
    REQUIRE(report.find("[7] Shape: 0.50 (norm=") != std::string::npos);
    REQUIRE(report.find("Shape: 0.50  (norm=") == std::string::npos);
}

TEST_CASE("DiagnosticReporter instrument type", "[format][diagnostic]") {
    DiagnosticReporter diag;
    PluginDescriptor desc;
    desc.name = "MySynth";
    desc.manufacturer = "Co";
    desc.version = "1.0";
    desc.category = PluginCategory::Instrument;

    StateStore store;
    diag.set_plugin_info(desc, store);
    diag.set_audio_config(44100, 512, 0, 2);

    auto report = diag.generate_report();
    REQUIRE(report.find("Instrument") != std::string::npos);
}

TEST_CASE("DiagnosticReporter default report omits optional sections until set",
          "[format][diagnostic][issue-493]") {
    DiagnosticReporter diag;
    auto report = diag.generate_report();
    auto json = diag.generate_json();

    REQUIRE(report.find("--- Plugin ---") != std::string::npos);
    REQUIRE(report.find("Format:") == std::string::npos);
    REQUIRE(report.find("Host:") == std::string::npos);
    REQUIRE(report.find("CPU Load:") == std::string::npos);
    REQUIRE(report.find("--- Custom ---") == std::string::npos);
    REQUIRE(report.find("--- Parameters (0) ---") != std::string::npos);
    REQUIRE(json.find("\"parameters\": [") != std::string::npos);
    REQUIRE(json.find("\"name\": \"\"") != std::string::npos);
}

TEST_CASE("DiagnosticReporter JSON reflects instrument/effect type and parameter values",
          "[format][diagnostic][issue-493]") {
    DiagnosticReporter diag;
    auto desc = make_desc();
    desc.category = PluginCategory::Instrument;
    StateStore store;
    setup_store(store);
    store.set_value(1, -18.0f);
    store.set_value(2, 25.0f);

    diag.set_plugin_info(desc, store);
    diag.set_audio_config(96000, 128, 0, 2);

    auto json = diag.generate_json();
    REQUIRE(json.find("\"type\": \"instrument\"") != std::string::npos);
    REQUIRE(json.find("\"sampleRate\": 96000") != std::string::npos);
    REQUIRE(json.find("\"bufferSize\": 128") != std::string::npos);
    REQUIRE(json.find("\"inputChannels\": 0") != std::string::npos);
    REQUIRE(json.find("\"outputChannels\": 2") != std::string::npos);
    REQUIRE(json.find("\"value\": -18.0000") != std::string::npos);
    REQUIRE(json.find("\"value\": 25.0000") != std::string::npos);
}

TEST_CASE("DiagnosticReporter JSON escapes string fields",
          "[format][diagnostic]") {
    DiagnosticReporter diag;
    PluginDescriptor desc;
    desc.name = R"(Quote "Synth")";
    desc.manufacturer = R"(Back\Slash)";
    desc.version = "1.0\nbeta";
    desc.bundle_id = "com.test.escaped";

    StateStore store;
    store.add_parameter({.id = 5, .name = R"(Cutoff "Hz")", .unit = "Hz", .range = {20, 20000, 440}});
    store.set_value(5, 880.0f);
    diag.set_plugin_info(desc, store);

    auto json = diag.generate_json();
    REQUIRE(json.find("\"name\": \"Quote \\\"Synth\\\"\"") != std::string::npos);
    REQUIRE(json.find("\"manufacturer\": \"Back\\\\Slash\"") != std::string::npos);
    REQUIRE(json.find("\"version\": \"1.0\\nbeta\"") != std::string::npos);
    REQUIRE(json.find("\"name\": \"Cutoff \\\"Hz\\\"\"") != std::string::npos);
}

TEST_CASE("DiagnosticReporter replacing plugin info clears stale parameter snapshot",
          "[format][diagnostic]") {
    DiagnosticReporter diag;

    auto first_desc = make_desc();
    StateStore first_store;
    setup_store(first_store);
    first_store.set_value(1, -24.0f);
    diag.set_plugin_info(first_desc, first_store);

    PluginDescriptor second_desc;
    second_desc.name = "Second";
    second_desc.manufacturer = "OtherCo";
    second_desc.version = "2.0.0";
    second_desc.bundle_id = "com.other.second";
    StateStore second_store;
    second_store.add_parameter({.id = 99, .name = "Depth", .unit = "%", .range = {0, 100, 10}});
    second_store.set_value(99, 60.0f);
    diag.set_plugin_info(second_desc, second_store);

    auto report = diag.generate_report();
    auto json = diag.generate_json();

    REQUIRE(report.find("Name: Second") != std::string::npos);
    REQUIRE(report.find("OtherCo") != std::string::npos);
    REQUIRE(report.find("Depth") != std::string::npos);
    REQUIRE(report.find("Gain") == std::string::npos);
    REQUIRE(report.find("Mix") == std::string::npos);
    REQUIRE(json.find("\"id\": 99") != std::string::npos);
    REQUIRE(json.find("\"Gain\"") == std::string::npos);
}

TEST_CASE("HostType names and feature heuristics cover fixed-size and no-sidechain hosts",
          "[format][host-type][issue-493]") {
    REQUIRE(host_type_name(HostType::Unknown) == "Unknown");
    REQUIRE(host_type_name(HostType::Other) == "Other");
    REQUIRE(host_type_name(static_cast<HostType>(255)) == "Unknown");

    REQUIRE_FALSE(host_supports_resize(HostType::ProTools));
    REQUIRE_FALSE(host_supports_resize(HostType::GarageBand));
    REQUIRE(host_supports_resize(HostType::LogicPro));
    REQUIRE(host_supports_resize(HostType::Unknown));

    REQUIRE_FALSE(host_supports_sidechain(HostType::GarageBand));
    REQUIRE_FALSE(host_supports_sidechain(HostType::AudacityTenacity));
    REQUIRE(host_supports_sidechain(HostType::Reaper));
    REQUIRE(host_supports_sidechain(HostType::Unknown));
}

TEST_CASE("HostType names cover every declared host enum",
          "[format][host-type]") {
    REQUIRE(host_type_name(HostType::LogicPro) == "Logic Pro");
    REQUIRE(host_type_name(HostType::GarageBand) == "GarageBand");
    REQUIRE(host_type_name(HostType::AbletonLive) == "Ableton Live");
    REQUIRE(host_type_name(HostType::Reaper) == "REAPER");
    REQUIRE(host_type_name(HostType::ProTools) == "Pro Tools");
    REQUIRE(host_type_name(HostType::Cubase) == "Cubase");
    REQUIRE(host_type_name(HostType::Nuendo) == "Nuendo");
    REQUIRE(host_type_name(HostType::Wavelab) == "WaveLab");
    REQUIRE(host_type_name(HostType::StudioOne) == "Studio One");
    REQUIRE(host_type_name(HostType::FLStudio) == "FL Studio");
    REQUIRE(host_type_name(HostType::Bitwig) == "Bitwig Studio");
    REQUIRE(host_type_name(HostType::Maschine) == "Maschine");
    REQUIRE(host_type_name(HostType::AudacityTenacity) == "Audacity/Tenacity");
    REQUIRE(host_type_name(HostType::Ardour) == "Ardour");
    REQUIRE(host_type_name(HostType::Standalone) == "Pulp Standalone");
}

TEST_CASE("HostType feature heuristics default permissive for modern hosts",
          "[format][host-type]") {
    for (auto host : {HostType::LogicPro,
                      HostType::AbletonLive,
                      HostType::Reaper,
                      HostType::Cubase,
                      HostType::Nuendo,
                      HostType::Wavelab,
                      HostType::StudioOne,
                      HostType::FLStudio,
                      HostType::Bitwig,
                      HostType::Maschine,
                      HostType::Ardour,
                      HostType::Standalone,
                      HostType::Other}) {
        REQUIRE(host_supports_resize(host));
        REQUIRE(host_supports_sidechain(host));
    }
}

TEST_CASE("HostType process-name classifier covers DAW executable aliases",
          "[format][host-type]") {
    REQUIRE(host_type_from_process_name("/Applications/Logic Pro.app/Contents/MacOS/Logic Pro") == HostType::LogicPro);
    REQUIRE(host_type_from_process_name("GARAGEBAND") == HostType::GarageBand);
    REQUIRE(host_type_from_process_name("/Applications/Ableton Live 12 Suite.app/Live") == HostType::AbletonLive);
    REQUIRE(host_type_from_process_name("reaper_host_x86_64") == HostType::Reaper);
    REQUIRE(host_type_from_process_name("/Applications/Pro Tools.app/Contents/MacOS/Pro Tools") == HostType::ProTools);
    REQUIRE(host_type_from_process_name("protools") == HostType::ProTools);
    REQUIRE(host_type_from_process_name("Cubase 14") == HostType::Cubase);
    REQUIRE(host_type_from_process_name("Nuendo") == HostType::Nuendo);
    REQUIRE(host_type_from_process_name("WaveLab 12") == HostType::Wavelab);
    REQUIRE(host_type_from_process_name("wavelab") == HostType::Wavelab);
    REQUIRE(host_type_from_process_name("Studio One") == HostType::StudioOne);
    REQUIRE(host_type_from_process_name("studioone") == HostType::StudioOne);
    REQUIRE(host_type_from_process_name("FL Studio") == HostType::FLStudio);
    REQUIRE(host_type_from_process_name("flstudio") == HostType::FLStudio);
    REQUIRE(host_type_from_process_name("fl64.exe") == HostType::FLStudio);
    REQUIRE(host_type_from_process_name("Bitwig Studio") == HostType::Bitwig);
    REQUIRE(host_type_from_process_name("Maschine 3") == HostType::Maschine);
    REQUIRE(host_type_from_process_name("Audacity") == HostType::AudacityTenacity);
    REQUIRE(host_type_from_process_name("Tenacity") == HostType::AudacityTenacity);
    REQUIRE(host_type_from_process_name("ardour8") == HostType::Ardour);
    // The Pulp standalone is an embedding the app records, not a process name.
    REQUIRE(host_type_from_process_name("pulp-standalone") == HostType::Unknown);
    REQUIRE(host_type_from_process_name("UnknownHost") == HostType::Unknown);
}

TEST_CASE("HostType process-name classifier is substring ordered",
          "[format][host-type]") {
    REQUIRE(host_type_from_process_name("logic-live-helper") == HostType::LogicPro);
    REQUIRE(host_type_from_process_name("garageband-live-helper") == HostType::GarageBand);
    REQUIRE(host_type_from_process_name("ableton-reaper-bridge") == HostType::AbletonLive);
    REQUIRE(host_type_from_process_name("live-reaper-bridge") == HostType::Reaper);
    REQUIRE(host_type_from_process_name("pro tools cubase bridge") == HostType::ProTools);
    REQUIRE(host_type_from_process_name("cubase nuendo bridge") == HostType::Cubase);
    REQUIRE(host_type_from_process_name("studio one fl studio bridge") == HostType::StudioOne);
    REQUIRE(host_type_from_process_name("flstudio bitwig bridge") == HostType::FLStudio);
}

TEST_CASE("HostType process-name classifier handles empty and path-like unknown names",
          "[format][host-type]") {
    REQUIRE(host_type_from_process_name("") == HostType::Unknown);
    REQUIRE(host_type_from_process_name("/usr/bin/pluginval") == HostType::Unknown);
    REQUIRE(host_type_from_process_name("/tmp/not-a-daw") == HostType::Unknown);
    REQUIRE(host_type_from_process_name("AudioPluginHost") == HostType::Unknown);
}

TEST_CASE("HostType process-name classifier feeds the feature policy",
          "[format][host-type]") {
    REQUIRE_FALSE(host_supports_resize(host_type_from_process_name("Pro Tools")));
    REQUIRE_FALSE(host_supports_resize(host_type_from_process_name("GarageBand")));
    REQUIRE_FALSE(host_supports_sidechain(host_type_from_process_name("Tenacity")));
    REQUIRE(host_supports_sidechain(host_type_from_process_name("Logic Pro")));
}

TEST_CASE("HostType process detection delegates through the classifier",
          "[format][host-type]") {
    REQUIRE_FALSE(host_type_name(detect_host_type()).empty());
}

TEST_CASE("HostType ignores the folders above the application",
          "[format][host-type][host-path]") {
    // A neutral host in places whose folder names contain a DAW's name.
    for (const char* path : {"/Users/delivery/bin/plugin-host",
                             "/Users/dev/live-tools/plugin-host",
                             "/Users/logic/plugin-host",
                             "/srv/reaper/cubase/ableton/plugin-host",
                             "C:\\Users\\delivery\\AppData\\Local\\plugin-host.exe",
                             "/Users/delivery/Applications/Host.app/Contents/MacOS/Host",
                             // "live" inside another word is not Ableton Live.
                             "/opt/tools/livetest", "/opt/tools/deliver", "olive-host"}) {
        INFO(path);
        CHECK(host_type_from_process_name(path) == HostType::Unknown);
    }
    for (const char* reaper : {"/Users/delivery/Applications/REAPER.app/Contents/MacOS/REAPER",
                               "/Users/logic/REAPER.app/Contents/MacOS/REAPER"}) {
        INFO(reaper);
        CHECK(host_type_from_process_name(reaper) == HostType::Reaper);
    }
}

TEST_CASE("HostType still recognises each DAW by its own name",
          "[format][host-type][host-path]") {
    const std::pair<const char*, HostType> hosts[] = {
        {"/Applications/Logic Pro.app/Contents/MacOS/Logic Pro", HostType::LogicPro},
        {"com.apple.logic10", HostType::LogicPro},
        {"/Applications/GarageBand.app/Contents/MacOS/GarageBand", HostType::GarageBand},
        {"/Applications/Ableton Live 12 Suite.app/Contents/MacOS/Live", HostType::AbletonLive},
        {"/Applications/Live 11.app/Contents/MacOS/Live", HostType::AbletonLive},
        {"C:\\ProgramData\\Ableton\\Live 12 Suite\\Program\\Ableton Live 12 Suite.exe",
         HostType::AbletonLive},
        {"Live", HostType::AbletonLive},
        {"com.ableton.live", HostType::AbletonLive},
        {"/Applications/REAPER.app/Contents/MacOS/REAPER", HostType::Reaper},
        {"C:\\Program Files\\REAPER (x64)\\reaper.exe", HostType::Reaper},
        {"/Applications/Pro Tools.app/Contents/MacOS/Pro Tools", HostType::ProTools},
        {"/Applications/Cubase 14.app/Contents/MacOS/Cubase 14", HostType::Cubase},
        {"/Applications/Nuendo 14.app/Contents/MacOS/Nuendo 14", HostType::Nuendo},
        {"/Applications/WaveLab Pro 12.app/Contents/MacOS/WaveLab Pro 12", HostType::Wavelab},
        {"/Applications/Studio One 7.app/Contents/MacOS/Studio One", HostType::StudioOne},
        // The executable alone does not say FL Studio; the bundle does.
        {"/Applications/FL Studio 2024.app/Contents/MacOS/OsxFL", HostType::FLStudio},
        {"C:\\Program Files\\Image-Line\\FL Studio 21\\FL64.exe", HostType::FLStudio},
        {"C:\\Program Files\\Image-Line\\FL Studio 21\\System\\Tools\\Bridge\\64bit\\ilbridge.exe",
         HostType::FLStudio},
        {"ilbridge64.exe", HostType::FLStudio},
        {"/Applications/Bitwig Studio.app/Contents/MacOS/BitwigStudio", HostType::Bitwig},
        {"/opt/bitwig-studio/bin/BitwigPluginHost-X64-SSE41", HostType::Bitwig},
        {"/Applications/Maschine 3.app/Contents/MacOS/Maschine 3", HostType::Maschine},
        {"/Applications/Audacity.app/Contents/MacOS/Audacity", HostType::AudacityTenacity},
        {"/opt/Ardour-8.4.0/lib/ardour8/ardour-8.4.0", HostType::Ardour},
        {"/Applications/Mixbus32C-10.app/Contents/MacOS/Mixbus32C-10", HostType::Mixbus32C},
        {"C:\\Program Files\\MOTU\\Digital Performer 11\\Digital Performer.exe",
         HostType::DigitalPerformer},
    };
    for (const auto& [path, type] : hosts) {
        INFO(path);
        CHECK(host_type_from_process_name(path) == type);
    }
}
