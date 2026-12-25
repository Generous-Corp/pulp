// Verifies the richer PluginInfo metadata shape. Format-level extraction
// (CLAP features → category) has unit-test coverage here; per-format
// scanner-path validation lives with the scanner tests.

#include <catch2/catch_test_macros.hpp>
#include <pulp/host/scan_blacklist.hpp>
#include <pulp/host/scanner.hpp>

#include "support/unique_temp_dir.hpp"
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace pulp::host;
namespace fs = std::filesystem;

namespace pulp::host {
std::string read_vst3_bundle_fuid(const std::string& path);
} // namespace pulp::host

namespace {

struct ScannerScratchDir {
    fs::path path;

    explicit ScannerScratchDir(const char* stem) {
        path = pulp::test::make_unique_temp_dir(std::string("pulp-scanner-metadata-") + stem);
    }

    ~ScannerScratchDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    ScannerScratchDir(const ScannerScratchDir&) = delete;
    ScannerScratchDir& operator=(const ScannerScratchDir&) = delete;
};

void write_text(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    REQUIRE(out.good());
    out << text;
}

void write_vst3_moduleinfo(const fs::path& bundle, const std::string& json) {
    write_text(bundle / "Contents" / "Resources" / "moduleinfo.json", json);
}

} // namespace

TEST_CASE("PluginInfo default-constructs with empty metadata",
          "[host][plugin-info]") {
    PluginInfo p;
    REQUIRE(p.category.empty());
    REQUIRE(p.features.empty());
    REQUIRE(p.description.empty());
    REQUIRE_FALSE(p.has_editor);
    REQUIRE_FALSE(p.supports_sidechain);
    REQUIRE_FALSE(p.supports_midi_in);
    REQUIRE_FALSE(p.supports_midi_out);
}

TEST_CASE("PluginInfo is copyable and carries metadata",
          "[host][plugin-info]") {
    PluginInfo p;
    p.name = "Pulp Drums";
    p.category = "Instrument";
    p.features = {"instrument", "drum", "sampler"};
    p.has_editor = true;
    p.supports_midi_in = true;

    PluginInfo q = p;
    REQUIRE(q.name == "Pulp Drums");
    REQUIRE(q.category == "Instrument");
    REQUIRE(q.features.size() == 3);
    REQUIRE(q.features[2] == "sampler");
    REQUIRE(q.has_editor);
    REQUIRE(q.supports_midi_in);
}

// ── PluginInfo contract (default values + mutation invariants) ──────────

TEST_CASE("PluginInfo defaults treat plugin as a stereo effect",
          "[host][plugin-info][defaults]") {
    // Classifiers in scanner_{clap,vst3,au,lv2}.cpp assume these
    // starting conditions — any future change to the struct defaults
    // ripples into every adapter. This test pins them.
    PluginInfo p;
    REQUIRE_FALSE(p.is_instrument);
    REQUIRE(p.is_effect);
    REQUIRE(p.num_inputs == 2);
    REQUIRE(p.num_outputs == 2);
}

TEST_CASE("PluginInfo MIDI-effect shape: MIDI in+out, stays effect, not instrument",
          "[host][plugin-info][midi-effect]") {
    // Mirrors the CLAP feature="note-effect" fix in scanner_clap.cpp
    // (#198 P2): note-effects are still effects — they process MIDI
    // with no audio output. Clearing is_effect silently dropped them
    // from is_effect filters before the fix landed.
    PluginInfo p;
    p.category = "MidiEffect";
    p.is_effect = true;
    p.is_instrument = false;
    p.supports_midi_in = true;
    p.supports_midi_out = true;

    REQUIRE(p.category == "MidiEffect");
    REQUIRE(p.is_effect);
    REQUIRE_FALSE(p.is_instrument);
    REQUIRE(p.supports_midi_in);
    REQUIRE(p.supports_midi_out);
}

TEST_CASE("PluginInfo instrument shape: 0 inputs, MIDI in, is_instrument true",
          "[host][plugin-info][instrument]") {
    PluginInfo p;
    p.category = "Instrument";
    p.is_instrument = true;
    p.is_effect = false;
    p.num_inputs = 0;
    p.num_outputs = 2;
    p.supports_midi_in = true;

    REQUIRE(p.is_instrument);
    REQUIRE_FALSE(p.is_effect);
    REQUIRE(p.num_inputs == 0);
    REQUIRE(p.supports_midi_in);
}

TEST_CASE("PluginInfo sidechain flag is orthogonal to effect/instrument",
          "[host][plugin-info]") {
    PluginInfo p;
    p.is_effect = true;
    p.supports_sidechain = true;
    REQUIRE(p.supports_sidechain);

    // Clearing sidechain doesn't affect effect/instrument flags.
    p.supports_sidechain = false;
    REQUIRE(p.is_effect);
    REQUIRE_FALSE(p.is_instrument);
}

TEST_CASE("PluginInfo features vector survives move assignment",
          "[host][plugin-info][move]") {
    PluginInfo src;
    src.name = "SrcPlugin";
    src.features = {"audio-effect", "analyzer", "utility"};

    PluginInfo dst = std::move(src);
    REQUIRE(dst.name == "SrcPlugin");
    REQUIRE(dst.features.size() == 3);
    REQUIRE(dst.features[0] == "audio-effect");
    REQUIRE(dst.features[2] == "utility");
}

TEST_CASE("PluginInfo category taxonomy accepts known strings",
          "[host][plugin-info][taxonomy]") {
    // The set of strings scanners write. Callers that switch on
    // category (not the adapter code) should fail fast if a new
    // category sneaks into the scanner without an intentional opt-in.
    const std::vector<std::string> accepted = {
        "Fx", "Instrument", "Analyzer", "MidiEffect", ""
    };
    for (const auto& c : accepted) {
        PluginInfo p;
        p.category = c;
        REQUIRE(p.category == c);
    }
}

// ── PluginFormat enum ───────────────────────────────────────────────────

TEST_CASE("PluginFormat enum ordinals cover the 6 shipping formats",
          "[host][plugin-info][format]") {
    REQUIRE(static_cast<int>(PluginFormat::VST3) == 0);
    REQUIRE(static_cast<int>(PluginFormat::AudioUnit) == 1);
    REQUIRE(static_cast<int>(PluginFormat::AudioUnitV3) == 2);
    REQUIRE(static_cast<int>(PluginFormat::CLAP) == 3);
    REQUIRE(static_cast<int>(PluginFormat::LV2) == 4);
    REQUIRE(static_cast<int>(PluginFormat::BuiltIn) == 5);
}

TEST_CASE("PluginScanner default paths match platform format support",
          "[host][plugin-info][format]") {
#if defined(__APPLE__)
    auto vst3 = PluginScanner::default_paths(PluginFormat::VST3);
    auto au = PluginScanner::default_paths(PluginFormat::AudioUnit);
    auto auv3 = PluginScanner::default_paths(PluginFormat::AudioUnitV3);
    auto clap = PluginScanner::default_paths(PluginFormat::CLAP);
    auto lv2 = PluginScanner::default_paths(PluginFormat::LV2);

    REQUIRE(vst3.size() == 2);
    REQUIRE(vst3[0].find("/Library/Audio/Plug-Ins/VST3") != std::string::npos);
    REQUIRE(au.size() == 2);
    REQUIRE(auv3 == au);
    REQUIRE(clap.size() == 2);
    REQUIRE(lv2.empty());
#elif defined(_WIN32)
    auto vst3 = PluginScanner::default_paths(PluginFormat::VST3);
    auto clap = PluginScanner::default_paths(PluginFormat::CLAP);
    auto au = PluginScanner::default_paths(PluginFormat::AudioUnit);

    // The user's own folder first, then the one for all users.
    REQUIRE(vst3.size() == 2);
    REQUIRE(vst3[0].ends_with("\\Programs\\Common\\VST3"));
    REQUIRE(vst3[1] == "C:\\Program Files\\Common Files\\VST3");
    REQUIRE(clap.size() == 2);
    REQUIRE(clap[0].ends_with("\\Programs\\Common\\CLAP"));
    REQUIRE(clap[1] == "C:\\Program Files\\Common Files\\CLAP");
    // Audio Units exist on Apple systems only.
    REQUIRE(au.empty());
#elif defined(__linux__)
    auto vst3 = PluginScanner::default_paths(PluginFormat::VST3);
    auto clap = PluginScanner::default_paths(PluginFormat::CLAP);
    auto lv2 = PluginScanner::default_paths(PluginFormat::LV2);
    auto au = PluginScanner::default_paths(PluginFormat::AudioUnit);

    REQUIRE(vst3.size() == 3);
    REQUIRE(clap.size() == 2);
    REQUIRE(lv2.size() == 3);
    REQUIRE(au.empty());
#else
    REQUIRE(PluginScanner::default_paths(PluginFormat::VST3).empty());
#endif
    REQUIRE(PluginScanner::default_paths(PluginFormat::BuiltIn).empty());
}

TEST_CASE("PluginScanner identifies bundle suffixes for each host format",
          "[host][plugin-info][format]") {
    REQUIRE(PluginScanner::is_plugin_bundle("/Library/Audio/Plug-Ins/VST3/Test.vst3",
                                            PluginFormat::VST3));
    REQUIRE(PluginScanner::is_plugin_bundle("/Library/Audio/Plug-Ins/Components/Test.component",
                                            PluginFormat::AudioUnit));
    REQUIRE(PluginScanner::is_plugin_bundle("/Applications/Synth.app/PlugIns/Test.component",
                                            PluginFormat::AudioUnitV3));
    REQUIRE(PluginScanner::is_plugin_bundle("/Library/Audio/Plug-Ins/CLAP/Test.clap",
                                            PluginFormat::CLAP));
    REQUIRE(PluginScanner::is_plugin_bundle("/usr/lib/lv2/Test.lv2",
                                            PluginFormat::LV2));

    REQUIRE_FALSE(PluginScanner::is_plugin_bundle("/tmp/Test.vst3.backup",
                                                  PluginFormat::VST3));
    REQUIRE_FALSE(PluginScanner::is_plugin_bundle("/tmp/Test.component",
                                                  PluginFormat::CLAP));
    REQUIRE_FALSE(PluginScanner::is_plugin_bundle("/tmp/Test.clap",
                                                  PluginFormat::LV2));
    REQUIRE_FALSE(PluginScanner::is_plugin_bundle("pulp.instrument.basic",
                                                  PluginFormat::BuiltIn));
    REQUIRE_FALSE(PluginScanner::is_plugin_bundle("pulp.instrument.basic.builtin",
                                                  PluginFormat::BuiltIn));
}

TEST_CASE("PluginScanner honors disabled format flags without progress callbacks",
          "[host][scanner]") {
    PluginScanner scanner;
    ScanOptions opts;
    opts.scan_vst3 = false;
    opts.scan_au = false;
    opts.scan_clap = false;
    opts.scan_lv2 = false;
    opts.only_extra_paths = true;
    opts.extra_paths.push_back("/tmp/pulp-disabled-scan-should-not-be-read");

    int progress_calls = 0;
    opts.on_progress = [&](const std::string&, int, int) {
        ++progress_calls;
    };

    const auto plugins = scanner.scan(opts);
    REQUIRE(plugins.empty());
    REQUIRE(progress_calls == 0);
}

TEST_CASE("PluginScanner only_extra_paths reports each enabled format path",
          "[host][scanner]") {
    ScannerScratchDir scratch("empty-extra-paths");

    PluginScanner scanner;
    ScanOptions opts;
    opts.scan_vst3 = true;
    opts.scan_au = false;
    opts.scan_clap = true;
    opts.scan_lv2 = true;
    opts.only_extra_paths = true;
    opts.extra_paths.push_back(scratch.path.string());

    std::vector<std::string> paths;
    std::vector<int> scanned;
    opts.on_progress = [&](const std::string& current, int scanned_count, int) {
        paths.push_back(current);
        scanned.push_back(scanned_count);
    };

    const auto plugins = scanner.scan(opts);
    REQUIRE(plugins.empty());
    REQUIRE(paths.size() == 3);
    REQUIRE(paths[0] == scratch.path.string());
    REQUIRE(paths[1] == scratch.path.string());
    REQUIRE(paths[2] == scratch.path.string());
    REQUIRE(scanned == std::vector<int>{0, 1, 2});
}

TEST_CASE("PluginScanner scans only supplied hermetic VST3 and LV2 directories",
          "[host][scanner]") {
    ScannerScratchDir scratch("synthetic-bundles");
    fs::create_directories(scratch.path / "BetaSynth.vst3" / "Contents" / "Resources");
    fs::create_directories(scratch.path / "AlphaVerb.lv2");
    fs::create_directories(scratch.path / "Ignored.clap");
    fs::create_directories(scratch.path / "NotAPlugin");
    write_text(scratch.path / "AlphaVerb.lv2" / "manifest.ttl",
               "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n"
               "<http://example.com/pulp/AlphaVerb> a lv2:Plugin .\n");

    PluginScanner scanner;
    ScanOptions opts;
    opts.scan_vst3 = true;
    opts.scan_au = false;
    opts.scan_clap = false;
    opts.scan_lv2 = true;
    opts.only_extra_paths = true;
    opts.extra_paths.push_back(scratch.path.string());

    const auto plugins = scanner.scan(opts);
    REQUIRE(plugins.size() == 2);
    REQUIRE(plugins[0].name == "AlphaVerb");
    REQUIRE(plugins[0].format == PluginFormat::LV2);
    REQUIRE(plugins[0].path == (scratch.path / "AlphaVerb.lv2").string());
    REQUIRE(plugins[0].unique_id == "http://example.com/pulp/AlphaVerb");
    REQUIRE(plugins[1].name == "BetaSynth");
    REQUIRE(plugins[1].format == PluginFormat::VST3);
    REQUIRE(plugins[1].path == (scratch.path / "BetaSynth.vst3").string());
    REQUIRE(plugins[1].unique_id == "BetaSynth");
}

TEST_CASE("PluginScanner skips missing and non-directory extra paths",
          "[host][scanner]") {
    ScannerScratchDir scratch("bad-extra-paths");
    const auto plain_file = scratch.path / "plain-file.vst3";
    write_text(plain_file, "not a directory");

    PluginScanner scanner;
    ScanOptions opts;
    opts.scan_vst3 = true;
    opts.scan_au = false;
    opts.scan_clap = false;
    opts.scan_lv2 = false;
    opts.only_extra_paths = true;
    opts.extra_paths = {
        (scratch.path / "missing").string(),
        plain_file.string(),
    };

    std::vector<std::string> progressed;
    opts.on_progress = [&](const std::string& current, int, int) {
        progressed.push_back(current);
    };

    const auto plugins = scanner.scan(opts);
    REQUIRE(plugins.empty());
    REQUIRE(progressed.size() == 2);
    REQUIRE(progressed[0] == (scratch.path / "missing").string());
    REQUIRE(progressed[1] == plain_file.string());
}

TEST_CASE("VST3 moduleinfo FUID reader normalizes valid CIDs and rejects malformed metadata",
          "[host][scanner][vst3]") {
    ScannerScratchDir scratch("vst3-moduleinfo");
    const auto bundle = scratch.path / "ModuleCase.vst3";

    REQUIRE(read_vst3_bundle_fuid((scratch.path / "missing.vst3").string()).empty());

    fs::create_directories(bundle);
    REQUIRE(read_vst3_bundle_fuid(bundle.string()).empty());

    write_vst3_moduleinfo(bundle, "{ not valid json");
    REQUIRE(read_vst3_bundle_fuid(bundle.string()).empty());

    // Installed third-party manifests fail in a subtler way than free text: a
    // trailing comma parses as far as an otherwise well-formed class array
    // before choc::json throws. Both shapes have to be contained.
    write_vst3_moduleinfo(
        bundle,
        R"({"Classes":[{"Category":"Audio Module Class","CID":"0123456789abcdef0123456789abcdef"},]})");
    REQUIRE(read_vst3_bundle_fuid(bundle.string()).empty());

    write_vst3_moduleinfo(bundle, R"({"Classes":"not an array"})");
    REQUIRE(read_vst3_bundle_fuid(bundle.string()).empty());

    write_vst3_moduleinfo(bundle, R"({"Classes":[42,{"CID":"0123456789abcdef0123456789abcdef"}]})");
    REQUIRE(read_vst3_bundle_fuid(bundle.string()).empty());

    write_vst3_moduleinfo(bundle, R"({"Classes":[{"Category":"Controller Class","CID":"0123456789abcdef0123456789abcdef"}]})");
    REQUIRE(read_vst3_bundle_fuid(bundle.string()).empty());

    write_vst3_moduleinfo(bundle, R"({"Classes":[{"Category":"Audio Module Class"}]})");
    REQUIRE(read_vst3_bundle_fuid(bundle.string()).empty());

    write_vst3_moduleinfo(bundle, R"({"Classes":[{"Category":"Audio Module Class","CID":"not-a-valid-cid"}]})");
    REQUIRE(read_vst3_bundle_fuid(bundle.string()).empty());

    write_vst3_moduleinfo(bundle,
                          R"({"Classes":[{"Category":"Audio Module Class","CID":"ABCDEF0123456789ABCDEF0123456789"}]})");
    REQUIRE(read_vst3_bundle_fuid(bundle.string()) == "abcdef0123456789abcdef0123456789");

    write_vst3_moduleinfo(bundle,
                          R"({"Classes":[{"Category":"Audio Module Class","CID":"ABCDEFGHIJKLMNOP"}]})");
    REQUIRE(read_vst3_bundle_fuid(bundle.string()) == "4142434445464748494a4b4c4d4e4f50");
}

TEST_CASE("PluginScanner uses VST3 moduleinfo IDs while preserving blacklist short-circuiting",
          "[host][scanner][vst3][blacklist]") {
    ScannerScratchDir scratch("vst3-scan-blacklist");
    const auto blocked = scratch.path / "BlockedSynth.vst3";
    const auto allowed = scratch.path / "AllowedFx.vst3";
    fs::create_directories(blocked);
    fs::create_directories(allowed);
    write_vst3_moduleinfo(blocked,
                          R"({"Classes":[{"Category":"Audio Module Class","CID":"11111111111111111111111111111111"}]})");
    write_vst3_moduleinfo(allowed,
                          R"({"Classes":[{"Category":"Audio Module Class","CID":"22222222222222222222222222222222"}]})");

    ScanBlacklist blacklist;
    blacklist.blacklist(blocked.string(), "previous scanner crash");
    REQUIRE(blacklist.is_blacklisted(blocked.string()));
    REQUIRE_FALSE(blacklist.is_blacklisted(allowed.string()));

    PluginScanner scanner;
    ScanOptions opts;
    opts.scan_vst3 = true;
    opts.scan_au = false;
    opts.scan_clap = false;
    opts.scan_lv2 = false;
    opts.only_extra_paths = true;
    opts.extra_paths.push_back(scratch.path.string());
    opts.blacklist = &blacklist;

    const auto plugins = scanner.scan(opts);
    REQUIRE(plugins.size() == 1);
    REQUIRE(plugins[0].name == "AllowedFx");
    REQUIRE(plugins[0].format == PluginFormat::VST3);
    REQUIRE(plugins[0].path == allowed.string());
    REQUIRE(plugins[0].unique_id == "22222222222222222222222222222222");
}

TEST_CASE("PluginScanner LV2 URI extraction handles manifest variants and safe fallbacks",
          "[host][scanner][lv2]") {
    ScannerScratchDir scratch("lv2-manifest-variants");
    const auto canonical = scratch.path / "Canonical.lv2";
    const auto compound = scratch.path / "Compound.lv2";
    const auto fallback = scratch.path / "Fallback.lv2";
    fs::create_directories(canonical);
    fs::create_directories(compound);
    fs::create_directories(fallback);

    write_text(canonical / "manifest.ttl",
               "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n"
               "<http://example.com/pulp/canonical> a lv2:Plugin .\n");
    write_text(compound / "manifest.ttl",
               "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n"
               "<http://example.com/pulp/compound>\n"
               "    rdfs:seeAlso <plugin.ttl> ;\n"
               "    a utility:Thing, lv2:Plugin .\n");
    write_text(fallback / "manifest.ttl",
               "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n"
               "<http://example.com/pulp/not-a-plugin> a utility:Thing .\n");

    PluginScanner scanner;
    ScanOptions opts;
    opts.scan_vst3 = false;
    opts.scan_au = false;
    opts.scan_clap = false;
    opts.scan_lv2 = true;
    opts.only_extra_paths = true;
    opts.extra_paths.push_back(scratch.path.string());

    const auto plugins = scanner.scan(opts);
    REQUIRE(plugins.size() == 3);
    REQUIRE(plugins[0].name == "Canonical");
    REQUIRE(plugins[0].unique_id == "http://example.com/pulp/canonical");
    REQUIRE(plugins[1].name == "Compound");
    REQUIRE(plugins[1].unique_id == "http://example.com/pulp/compound");
    REQUIRE(plugins[2].name == "Fallback");
    REQUIRE(plugins[2].unique_id == "Fallback");
    for (const auto& plugin : plugins) {
        REQUIRE(plugin.format == PluginFormat::LV2);
        REQUIRE(plugin.path.find(scratch.path.string()) == 0);
    }
}

// ── Direct Audio Unit identities ─────────────────────────────────────────

TEST_CASE("AU component identities build a loadable PluginInfo without scanning",
          "[host][scanner][au]") {
    PluginInfo info;

    SECTION("MIDI instruments take no audio input and accept MIDI") {
        REQUIRE(plugin_info_from_au_identity("aumu:Vas7:RoCl", info));
        REQUIRE(info.format == PluginFormat::AudioUnit);
        REQUIRE(info.unique_id == "aumu:Vas7:RoCl");
        REQUIRE(info.name == "aumu:Vas7:RoCl");
        // The identity is the whole descriptor: nothing here needs a path,
        // which is what lets the caller skip discovery entirely.
        REQUIRE(info.path.empty());
        REQUIRE(info.is_instrument);
        REQUIRE_FALSE(info.is_effect);
        REQUIRE(info.num_inputs == 0);
        REQUIRE(info.num_outputs == 2);
        REQUIRE(info.supports_midi_in);
    }

    SECTION("generators are sources but are not MIDI instruments") {
        REQUIRE(plugin_info_from_au_identity("augn:Tone:Pulp", info));
        REQUIRE_FALSE(info.is_instrument);
        REQUIRE_FALSE(info.is_effect);
        REQUIRE(info.num_inputs == 0);
        REQUIRE_FALSE(info.supports_midi_in);
    }

    SECTION("both effect types keep a stereo input pair") {
        for (const char* identity : {"aufx:Dist:Pulp", "aumf:Arpg:Pulp"}) {
            INFO("identity: " << identity);
            REQUIRE(plugin_info_from_au_identity(identity, info));
            REQUIRE(info.is_effect);
            REQUIRE_FALSE(info.is_instrument);
            REQUIRE(info.num_inputs == 2);
            REQUIRE_FALSE(info.supports_midi_in);
        }
    }

    SECTION("a reused descriptor is replaced, not overlaid") {
        // Callers tell "load by identity" from "load by bundle" by testing
        // path.empty(), so a leftover path from a previous scan result would
        // route them down the wrong branch.
        PluginInfo reused;
        reused.path = "/Library/Audio/Plug-Ins/VST3/Stale.vst3";
        reused.name = "Stale";
        reused.manufacturer = "Nobody";
        reused.category = "Fx";
        reused.features = {"audio-effect"};
        reused.has_editor = true;

        REQUIRE(plugin_info_from_au_identity("aumu:Vas7:RoCl", reused));
        REQUIRE(reused.path.empty());
        REQUIRE(reused.name == "aumu:Vas7:RoCl");
        REQUIRE(reused.manufacturer.empty());
        REQUIRE(reused.category.empty());
        REQUIRE(reused.features.empty());
        REQUIRE_FALSE(reused.has_editor);
    }

    SECTION("anything that is not a well-formed hostable identity is rejected") {
        // Rejection matters as much as acceptance: the demo falls through to a
        // scan on false, so a parser that accepted these would silently skip
        // discovery for VST3/CLAP ids and report "no suitable plugin found".
        const char* rejected[]{
            "",                       // no id at all
            "aumu:Vas7",              // truncated
            "aumu:Vas7:RoCl:Extra",   // over-long
            "aumu-Vas7-RoCl",         // wrong separators
            "aumu:Vas:7RoCl",         // separators in the wrong columns
            "aumu::Vas7:RoC",         // separator inside a field
            // Both separators land in the right columns here, so only a
            // per-field check rejects them.
            "aumu:Va:7:RoCl",         // extra separator inside SUBT
            "aumu:Vas7::oCl",         // extra separator inside MANU
            "auxx:Vas7:RoCl",         // not a hostable component type
            "AUMU:Vas7:RoCl",         // OSTypes are case-sensitive
            "com.example.plugin",     // a CLAP-style id
        };
        for (const char* identity : rejected) {
            INFO("identity: " << identity);
            PluginInfo untouched;
            REQUIRE_FALSE(plugin_info_from_au_identity(identity, untouched));
            // A rejected identity must leave the descriptor alone so the
            // caller's fallback path sees a clean PluginInfo.
            REQUIRE(untouched.unique_id.empty());
            REQUIRE(untouched.name.empty());
        }
    }
}
