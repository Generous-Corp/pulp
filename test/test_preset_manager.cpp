#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <choc/text/choc_JSON.h>
#include "preset_test_sandbox.hpp"
#include <pulp/runtime/crypto.hpp>
#include <pulp/state/content_registry.hpp>
#include <pulp/state/preset_manager.hpp>
#include "../core/content/src/content_copy.hpp"
#include "../external/miniz/miniz.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#endif

#include "../core/content/src/content_windows_path.hpp"

using namespace pulp::state;
namespace fs = std::filesystem;

// Helper to set up a StateStore with test parameters
static void setup_test_store(StateStore& store) {
    store.add_parameter({.id = 1, .name = "Gain", .range = {-60, 12, 0}});
    store.add_parameter({.id = 2, .name = "Mix", .range = {0, 100, 50}});
}

static void write_text_file(const fs::path& path, std::string_view content) {
    if (!path.parent_path().empty()) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
    }

    std::ofstream file(path, std::ios::binary);
    REQUIRE(file.is_open());
    file << content;
}

static PresetInfo require_user_preset(PresetManager& manager, const std::string& name) {
    auto presets = manager.user_presets();
    auto it = std::find_if(presets.begin(), presets.end(), [&](const PresetInfo& preset) {
        return preset.name == name;
    });
    REQUIRE(it != presets.end());
    return *it;
}

static fs::path write_content_pack(const fs::path& data_root,
                                   const std::string& plugin_id,
                                   const std::string& package_id,
                                   const std::string& version,
                                   std::string_view capabilities_json = R"json(["content.presets.v1","content.themes.v1","content.samples.v1","content.sample-banks.v1","content.wavetables.v1"])json") {
    const auto root = data_root / "Content" / plugin_id / package_id / version;
    write_text_file(root / "pulp.package.json",
                    std::string(R"json({
  "schema": "pulp-package-v1",
  "id": ")json") + package_id + R"json(",
  "name": "Expansion One",
  "version": ")json" + version + R"json(",
  "license": "MIT",
  "kind": ["content-pack"],
  "capabilities": )json" + std::string(capabilities_json) + R"json(,
  "exports": {
    "presets": ["presets"],
    "themes": ["themes"],
    "samples": ["samples"],
    "sampleBanks": ["sample-banks"],
    "wavetables": ["wavetables"]
  },
  "dependencies": {"pulp": [], "packages": []},
  "validation": {}
})json");
    write_text_file(root / "presets" / "ExpansionInit.json",
                    R"json({"name":"Expansion Init","parameters":{"Gain":-12,"Mix":25}})json");
    write_text_file(root / "themes" / "Dark.json", R"json({"name":"Dark"})json");
    write_text_file(root / "samples" / "Kick.wav", "PULP fixture sample placeholder.");
    write_text_file(root / "sample-banks" / "Expansion.bank.json",
                    R"json({"schema":"pulp.sample-bank.v1","id":"expansion","name":"Expansion","samples":[],"zones":[]})json");
    write_text_file(root / "wavetables" / "Sine.wavetable.json",
                    R"json({"name":"Sine","frames":1,"samples":[0,1,0,-1]})json");
    return root;
}

static std::string read_text_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

static fs::path write_source_content_pack(const fs::path& root,
                                          const std::string& package_id,
                                          const std::string& version,
                                          std::string_view capabilities_json = R"json(["content.presets.v1","content.themes.v1"])json") {
    write_text_file(root / "pulp.package.json",
                    std::string(R"json({
  "schema": "pulp-package-v1",
  "id": ")json") + package_id + R"json(",
  "name": "Dropped Expansion",
  "version": ")json" + version + R"json(",
  "license": "MIT",
  "kind": ["content-pack"],
  "capabilities": )json" + std::string(capabilities_json) + R"json(,
  "exports": {
    "presets": ["presets"],
    "themes": ["themes"]
  },
  "dependencies": {"pulp": [], "packages": []},
  "validation": {}
})json");
    write_text_file(root / "presets" / "DropInit.json",
                    R"json({"name":"Drop Init","parameters":{"Gain":-18,"Mix":30}})json");
    write_text_file(root / "themes" / "DropDark.json", R"json({"name":"Drop Dark"})json");
    return root;
}

// Marks the central-directory entry `name` as a directory by its DOS attribute
// alone (no trailing slash), the form `safe_rel_path` admits and the
// extractors skip.
static void mark_zip_entry_as_directory(const fs::path& archive, const std::string& name) {
    std::string bytes;
    {
        std::ifstream in(archive, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    bool marked = false;
    for (std::size_t at = bytes.find("PK\x01\x02"); at != std::string::npos;
         at = bytes.find("PK\x01\x02", at + 4)) {
        if (at + 46 > bytes.size())
            break;
        const auto u16 = [&](std::size_t off) {
            return static_cast<std::size_t>(static_cast<unsigned char>(bytes[at + off])) |
                   (static_cast<std::size_t>(static_cast<unsigned char>(bytes[at + off + 1])) << 8);
        };
        const auto name_len = u16(28);
        if (bytes.compare(at + 46, name_len, name) == 0 && name_len == name.size()) {
            bytes[at + 38] = static_cast<char>(bytes[at + 38] | 0x10);
            marked = true;
        }
    }
    REQUIRE(marked);
    std::ofstream out(archive, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// `extra_files` are (archive path, body) pairs added and hashed like the
// source tree's own files, so a test can shape an entry the directory fixture
// never writes (for instance a large, highly compressible payload).
static fs::path
write_content_pack_archive(const fs::path& archive, const fs::path& source_root,
                           bool add_unlisted_payload = false,
                           const std::vector<std::pair<std::string, std::string>>& extra_files = {},
                           const std::vector<std::string>& directory_entries = {}) {
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, archive.string().c_str(), 0));
    std::error_code ec;
    std::vector<std::pair<std::string, std::string>> hashes;
    for (fs::recursive_directory_iterator it(source_root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto rel = fs::relative(it->path(), source_root, ec).generic_string();
        std::ifstream file(it->path(), std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
        hashes.push_back({rel, "sha256-" + pulp::runtime::sha256_hex(body)});
    }
    for (const auto& [rel, body] : extra_files) {
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
        hashes.push_back({rel, "sha256-" + pulp::runtime::sha256_hex(body)});
    }
    std::sort(hashes.begin(), hashes.end());
    std::string sha_manifest = "{\n  \"schema\": \"pulp-files-sha256-v1\",\n  \"files\": {";
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        sha_manifest += i == 0 ? "\n" : ",\n";
        sha_manifest += "    \"" + hashes[i].first + "\": \"" + hashes[i].second + "\"";
    }
    sha_manifest += hashes.empty() ? "\n  }\n}\n" : "\n  }\n}\n";
    REQUIRE(mz_zip_writer_add_mem(&zip, "files.sha256.json",
                                  sha_manifest.data(), sha_manifest.size(),
                                  MZ_DEFAULT_COMPRESSION));
    // Directory entries are not payload, so they are not hashed.
    for (const auto& dir : directory_entries)
        REQUIRE(mz_zip_writer_add_mem(&zip, dir.c_str(), nullptr, 0, MZ_NO_COMPRESSION));
    if (add_unlisted_payload) {
        const std::string extra = "not declared in files.sha256.json";
        REQUIRE(mz_zip_writer_add_mem(&zip, "extras/unlisted.txt",
                                      extra.data(), extra.size(),
                                      MZ_DEFAULT_COMPRESSION));
    }
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);
    for (const auto& dir : directory_entries)
        mark_zip_entry_as_directory(archive, dir);
    return archive;
}

static fs::path write_content_pack_archive_without_hashes(const fs::path& archive,
                                                          const fs::path& source_root) {
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, archive.string().c_str(), 0));
    std::error_code ec;
    for (fs::recursive_directory_iterator it(source_root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto rel = fs::relative(it->path(), source_root, ec).generic_string();
        std::ifstream file(it->path(), std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
    }
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);
    return archive;
}

#if !defined(_WIN32)
TEST_CASE("miniz in-place archive creation refuses a dangling symlink",
          "[runtime][zip][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-miniz-exclusive-create");
    const fs::path archive = sandbox.root / "archive.zip";
    const fs::path absent_target = sandbox.root / "must-not-be-created.zip";
    std::error_code ec;
    fs::create_symlink(absent_target.filename(), archive, ec);
    REQUIRE_FALSE(ec);

    const std::string payload = "security regression fixture";
    mz_zip_error error = MZ_ZIP_NO_ERROR;
    REQUIRE_FALSE(mz_zip_add_mem_to_archive_file_in_place_v2(
        archive.string().c_str(), "payload.txt", payload.data(), payload.size(),
        nullptr, 0, MZ_DEFAULT_COMPRESSION, &error));

    REQUIRE(error == MZ_ZIP_FILE_OPEN_FAILED);
    REQUIRE(fs::is_symlink(archive));
    REQUIRE_FALSE(fs::exists(absent_target));
}
#endif

TEST_CASE("miniz in-place archive creation and append preserve both entries",
          "[runtime][zip]") {
    pulp::test::PresetTestSandbox sandbox("pulp-miniz-in-place-roundtrip");
    const fs::path archive = sandbox.root / "archive.zip";
    const std::string first = "first payload";
    const std::string second = "second payload";

    REQUIRE(mz_zip_add_mem_to_archive_file_in_place(
        archive.string().c_str(), "first.txt", first.data(), first.size(),
        nullptr, 0, MZ_DEFAULT_COMPRESSION));
    REQUIRE(mz_zip_add_mem_to_archive_file_in_place(
        archive.string().c_str(), "second.txt", second.data(), second.size(),
        nullptr, 0, MZ_DEFAULT_COMPRESSION));

    mz_zip_archive zip{};
    REQUIRE(mz_zip_reader_init_file(&zip, archive.string().c_str(), 0));
    REQUIRE(mz_zip_reader_get_num_files(&zip) == 2);
    REQUIRE(mz_zip_reader_locate_file(&zip, "first.txt", nullptr, 0) >= 0);
    REQUIRE(mz_zip_reader_locate_file(&zip, "second.txt", nullptr, 0) >= 0);
    REQUIRE(mz_zip_reader_end(&zip));
}

TEST_CASE("PresetManager construction sets paths", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-construction");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    REQUIRE_FALSE(pm.user_presets_dir().empty());
    REQUIRE(pm.current_preset_name().empty());
    REQUIRE_FALSE(pm.has_unsaved_changes());
}

TEST_CASE("PresetManager save and load round-trip", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-roundtrip");
    StateStore store;
    setup_test_store(store);

    PresetManager pm(store, "TestCo", "TestPlugin");

    // Set values and save
    store.set_value(1, -6.0f);
    store.set_value(2, 75.0f);
    REQUIRE(pm.save("TestPreset"));
    REQUIRE(pm.current_preset_name() == "TestPreset");
    REQUIRE_FALSE(pm.has_unsaved_changes());

    // Change values
    store.set_value(1, 0.0f);
    store.set_value(2, 0.0f);

    // Load back
    auto presets = pm.user_presets();
    bool found = false;
    for (const auto& p : presets) {
        if (p.name == "TestPreset") {
            REQUIRE(pm.load(p));
            found = true;
            break;
        }
    }

    REQUIRE(found);
    REQUIRE(store.get_value(1) < -5.0f); // approximately -6
    REQUIRE(store.get_value(2) > 70.0f); // approximately 75
}

TEST_CASE("PresetManager save is atomic and leaves no temp file behind",
          "[state][preset][reliability]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-atomic");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    REQUIRE(pm.save("Atomic"));

    const fs::path preset = fs::path(pm.user_presets_dir()) / "Atomic.json";
    REQUIRE(fs::exists(preset));
    REQUIRE_FALSE(fs::exists(fs::path(pm.user_presets_dir()) / "Atomic.json.tmp"));

    // The written file is valid, parseable JSON (not a half-written fragment).
    std::ifstream f(preset);
    std::string content((std::istreambuf_iterator<char>(f)),
                        std::istreambuf_iterator<char>());
    REQUIRE_NOTHROW(choc::json::parse(content));
}

TEST_CASE("PresetManager escapes metadata so special characters stay valid JSON",
          "[state][preset][reliability]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-escape");
    StateStore store;
    setup_test_store(store);

    // Manufacturer / plugin / preset name carrying quotes and backslashes used
    // to produce a corrupt, unparseable preset file via raw `<<` interpolation.
    // Windows preset filenames cannot contain quotes or backslashes, so keep
    // the preset name filesystem-safe there while still exercising metadata
    // escaping through the manufacturer and plugin fields.
    PresetManager pm(store, R"(Acme "Audio" \ Co)", R"(Plug"in)");
#ifdef _WIN32
    const std::string preset_name = "My Best Preset";
#else
    const std::string preset_name = R"(My "Best" \ Preset)";
#endif
    REQUIRE(pm.save(preset_name));

    const fs::path preset = fs::path(pm.user_presets_dir()) / (preset_name + ".json");
    REQUIRE(fs::exists(preset));

    std::ifstream f(preset);
    std::string content((std::istreambuf_iterator<char>(f)),
                        std::istreambuf_iterator<char>());

    // The file parses, and the escaped metadata round-trips through a real
    // JSON parser with the exact original (unescaped) values.
    auto doc = choc::json::parse(content);
    REQUIRE(doc.isObject());
    REQUIRE(std::string(doc["manufacturer"].getString()) == R"(Acme "Audio" \ Co)");
    REQUIRE(std::string(doc["plugin"].getString()) == R"(Plug"in)");
    REQUIRE(std::string(doc["name"].getString()) == preset_name);
}

#if defined(_WIN32)
TEST_CASE("PresetManager sanitizes Windows preset identity path components",
          "[state][preset][reliability]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-windows-path-components");
    StateStore store;
    setup_test_store(store);

    PresetManager pm(store, "..", R"(C:\Temp\..\Plug|In?)");

    REQUIRE(fs::path(pm.user_presets_dir()) ==
            sandbox.root / "AppData" / "_" / "C__Temp_.._Plug_In_" / "Presets");
    REQUIRE(pm.save("PathSafe"));
    REQUIRE(fs::exists(fs::path(pm.user_presets_dir()) / "PathSafe.json"));
}
#endif

TEST_CASE("PresetManager writes valid JSON even for non-finite param values",
          "[state][preset][reliability]") {
    // std::clamp does not filter NaN/inf, so a misbehaving setter or corrupt
    // restored state can leave a non-finite param value. Streaming it raw would
    // emit the bare token `nan`/`inf` and produce an unparseable preset file;
    // save() substitutes a finite value so the JSON always parses.
    pulp::test::PresetTestSandbox sandbox("pulp-preset-nonfinite");
    StateStore store;
    setup_test_store(store);  // params id 1 (Gain) and 2 (Mix)

    // setup_test_store defaults: Gain (id 1) → 0, Mix (id 2) → 50.
    // NaN is the reachable non-finite case: std::clamp(±inf) returns a finite
    // range bound, but std::clamp(NaN) returns NaN, so a NaN set_value survives
    // into get_value() and would stream as the bare `nan` token.
    PresetManager pm(store, "TestCo", "TestPlugin");
    store.set_value(1, std::numeric_limits<float>::quiet_NaN());
    store.set_value(2, std::numeric_limits<float>::quiet_NaN());
    REQUIRE(pm.save("NonFinite"));

    const fs::path preset = fs::path(pm.user_presets_dir()) / "NonFinite.json";
    REQUIRE(fs::exists(preset));
    std::ifstream f(preset);
    std::string content((std::istreambuf_iterator<char>(f)),
                        std::istreambuf_iterator<char>());

    // The bug streamed bare `nan`/`inf` tokens, which are NOT valid JSON, so
    // choc::json::parse would throw. Parsing must now succeed.
    auto doc = choc::json::parse(content);  // throws on the old bare-token output
    REQUIRE(doc.isObject());
    REQUIRE(doc.hasObjectMember("parameters"));

    // End-to-end: a non-finite param is persisted as its registered DEFAULT
    // (not a blanket 0, which for Mix's [0,100] default=50 would be a real
    // non-default value / range-min on reload). Reload and confirm each param
    // restored to its default.
    store.set_value(1, 5.0f);
    store.set_value(2, 25.0f);   // perturb before reloading
    auto restored = require_user_preset(pm, "NonFinite");
    REQUIRE(pm.load(restored));
    REQUIRE(std::fabs(store.get_value(1) - 0.0f) < 0.01f);    // Gain default 0
    REQUIRE(std::fabs(store.get_value(2) - 50.0f) < 0.01f);   // Mix default 50
}

TEST_CASE("PresetManager unsaved changes tracking", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-unsaved");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    REQUIRE_FALSE(pm.has_unsaved_changes());

    pm.mark_as_changed();
    REQUIRE(pm.has_unsaved_changes());

    pm.mark_as_saved();
    REQUIRE_FALSE(pm.has_unsaved_changes());
}

TEST_CASE("PresetManager factory presets cannot be deleted", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-factory-delete");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    PresetInfo factory_preset;
    factory_preset.name = "Factory Init";
    factory_preset.path = "/nonexistent/factory.json";
    factory_preset.is_factory = true;

    REQUIRE_FALSE(pm.delete_preset(factory_preset));
}

TEST_CASE("PresetManager factory presets cannot be renamed", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-factory-rename");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    PresetInfo factory_preset;
    factory_preset.name = "Factory Init";
    factory_preset.path = "/nonexistent/factory.json";
    factory_preset.is_factory = true;

    REQUIRE_FALSE(pm.rename(factory_preset, "New Name"));
}

TEST_CASE("PresetManager on_preset_loaded callback fires", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-loaded-callback");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    // Save a preset first
    pm.save("CallbackTest");

    std::string loaded_name;
    pm.on_preset_loaded = [&](const PresetInfo& info) {
        loaded_name = info.name;
    };

    auto presets = pm.user_presets();
    for (const auto& p : presets) {
        if (p.name == "CallbackTest") {
            pm.load(p);
            break;
        }
    }

    REQUIRE(loaded_name == "CallbackTest");
}

TEST_CASE("PresetManager import nonexistent file returns nullopt", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-import-missing");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    auto result = pm.import_file("/definitely/not/real.json");
    REQUIRE_FALSE(result.has_value());
}

TEST_CASE("PresetManager refresh resets cache", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-refresh");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    // Just verify it doesn't crash
    pm.refresh();
}

TEST_CASE("PresetManager navigation returns false with no presets",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-empty-navigation");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    REQUIRE(pm.all_presets().empty());
    REQUIRE(pm.user_presets().empty());
    REQUIRE(pm.factory_presets().empty());
    REQUIRE_FALSE(pm.load_next());
    REQUIRE_FALSE(pm.load_previous());
}

TEST_CASE("PresetManager load rejects malformed files without changing dirty state", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-load-reject");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    pm.set_current_preset_name("DirtyPreset");
    pm.mark_as_changed();

    REQUIRE_FALSE(pm.load(sandbox.root / "missing.json"));
    REQUIRE(pm.current_preset_name() == "DirtyPreset");
    REQUIRE(pm.has_unsaved_changes());

    const auto no_params = sandbox.root / "no-parameters.json";
    write_text_file(no_params, R"json({"name":"NoParameters"})json");
    REQUIRE_FALSE(pm.load(no_params));
    REQUIRE(pm.current_preset_name() == "DirtyPreset");
    REQUIRE(pm.has_unsaved_changes());

    const auto no_brace = sandbox.root / "no-brace.json";
    write_text_file(no_brace, R"json({"parameters": 42})json");
    REQUIRE_FALSE(pm.load(no_brace));
    REQUIRE(pm.current_preset_name() == "DirtyPreset");
    REQUIRE(pm.has_unsaved_changes());
}

TEST_CASE("PresetManager load skips malformed parameter values", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-load-partial");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, -12.0f);
    store.set_value(2, 40.0f);

    const auto preset_path = sandbox.root / "Partial.json";
    write_text_file(preset_path,
                    R"json({"parameters":{"Gain":"not-a-number","Mix":25.5,"Ignored":99}})json");

    int load_callbacks = 0;
    pm.on_preset_loaded = [&](const PresetInfo& preset) {
        ++load_callbacks;
        REQUIRE(preset.name == "Partial");
        REQUIRE(preset.path == preset_path);
    };

    REQUIRE(pm.load(preset_path));
    REQUIRE(store.get_value(1) == Catch::Approx(-12.0f));
    REQUIRE(store.get_value(2) == Catch::Approx(25.5f));
    REQUIRE(pm.current_preset_name() == "Partial");
    REQUIRE_FALSE(pm.has_unsaved_changes());
    REQUIRE(load_callbacks == 1);
}

TEST_CASE("PresetManager load skips parameter keys with missing value separators",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-load-missing-separator");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, -12.0f);
    store.set_value(2, 40.0f);

    const auto preset_path = sandbox.root / "MissingSeparator.json";
    write_text_file(preset_path, R"json({"parameters":{"Gain" "bad"}})json");

    REQUIRE(pm.load(preset_path));
    REQUIRE(store.get_value(1) == Catch::Approx(-12.0f));
    REQUIRE(store.get_value(2) == Catch::Approx(40.0f));
    REQUIRE(pm.current_preset_name() == "MissingSeparator");
    REQUIRE_FALSE(pm.has_unsaved_changes());
}

TEST_CASE("PresetManager load accepts parameter values that end at EOF",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-load-terminal-value");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, 0.0f);
    store.set_value(2, 40.0f);

    const auto preset_path = sandbox.root / "TerminalValue.json";
    write_text_file(preset_path, R"json({"parameters":{"Gain":-6)json");

    REQUIRE(pm.load(preset_path));
    REQUIRE(store.get_value(1) == Catch::Approx(-6.0f));
    REQUIRE(store.get_value(2) == Catch::Approx(40.0f));
    REQUIRE(pm.current_preset_name() == "TerminalValue");
    REQUIRE_FALSE(pm.has_unsaved_changes());
}

TEST_CASE("PresetManager load rejects partial numeric parameter values", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-load-partial-numeric");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, -12.0f);
    store.set_value(2, 40.0f);

    const auto preset_path = sandbox.root / "PartialNumeric.json";
    write_text_file(preset_path,
                    R"json({"parameters":{"Gain":-6.0,"Mix":25.5Hz}})json");

    REQUIRE(pm.load(preset_path));
    REQUIRE(store.get_value(1) == Catch::Approx(-6.0f));
    REQUIRE(store.get_value(2) == Catch::Approx(40.0f));
    REQUIRE(pm.current_preset_name() == "PartialNumeric");
}

TEST_CASE("PresetManager load clamps out-of-range parameter values",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-load-clamp");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    const auto preset_path = sandbox.root / "Clamped.json";
    write_text_file(preset_path,
                    R"json({"parameters":{"Gain":999,"Mix":-50}})json");

    REQUIRE(pm.load(preset_path));
    REQUIRE(store.get_value(1) == Catch::Approx(12.0f));
    REQUIRE(store.get_value(2) == Catch::Approx(0.0f));
    REQUIRE(pm.current_preset_name() == "Clamped");
}

TEST_CASE("PresetManager discovery ignores non-json files and reports nested folders",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-discovery-filter");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    write_text_file(pm.user_presets_dir() / "readme.txt", "not a preset");
    write_text_file(pm.user_presets_dir() / "Bank" / "Lead.json",
                    R"json({"parameters":{"Gain":-9,"Mix":60}})json");
    write_text_file(pm.user_presets_dir() / "Bank" / "Nested" / "Pad.json",
                    R"json({"parameters":{"Gain":-18,"Mix":80}})json");

    auto presets = pm.user_presets();
    REQUIRE(presets.size() == 2);
    REQUIRE(presets[0].name == "Lead");
    REQUIRE(presets[0].folder == "Bank");
    REQUIRE_FALSE(presets[0].is_factory);
    REQUIRE(presets[1].name == "Pad");
    REQUIRE(presets[1].folder.find("Nested") != std::string::npos);
}

TEST_CASE("PresetManager load via PresetInfo and rename preserves other current names",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-info-load-rename");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, -6.0f);
    REQUIRE(pm.save("First"));
    store.set_value(1, -12.0f);
    REQUIRE(pm.save("Second"));

    auto first = require_user_preset(pm, "First");
    auto second = require_user_preset(pm, "Second");

    store.set_value(1, 0.0f);
    REQUIRE(pm.load(first));
    REQUIRE(pm.current_preset_name() == "First");
    REQUIRE(store.get_value(1) == Catch::Approx(-6.0f));

    int list_changes = 0;
    pm.on_list_changed = [&] { ++list_changes; };
    REQUIRE(pm.rename(second, "RenamedSecond"));

    REQUIRE(pm.current_preset_name() == "First");
    REQUIRE(list_changes == 1);
    REQUIRE_FALSE(fs::exists(second.path));
    REQUIRE(fs::exists(pm.user_presets_dir() / "RenamedSecond.json"));
}

TEST_CASE("PresetManager save scans subfolders and reports list changes", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-save-subfolder");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    int list_changes = 0;
    pm.on_list_changed = [&] { ++list_changes; };

    REQUIRE(pm.save("Beta", "Bank"));
    REQUIRE(list_changes == 1);

    auto beta = require_user_preset(pm, "Beta");
    REQUIRE(beta.folder == "Bank");
    REQUIRE(beta.path.parent_path().filename() == "Bank");
    REQUIRE(fs::exists(beta.path));

    REQUIRE(pm.save("Alpha"));
    REQUIRE(list_changes == 2);

    auto presets = pm.all_presets();
    REQUIRE(presets.size() == 2);
    REQUIRE(presets[0].name == "Alpha");
    REQUIRE(presets[1].name == "Beta");
}

TEST_CASE("PresetManager user preset scan ignores non-json files and records nested folders",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-scan-filter");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    REQUIRE(pm.save("Root"));
    write_text_file(pm.user_presets_dir() / "Bank" / "Lead.json",
                    R"json({"parameters":{"Gain":-6}})json");
    write_text_file(pm.user_presets_dir() / "Bank" / "Ignore.txt", "not a preset");
    std::error_code ec;
    fs::create_directories(pm.user_presets_dir() / "EmptyDir", ec);
    REQUIRE_FALSE(ec);

    auto presets = pm.user_presets();
    REQUIRE(presets.size() == 2);
    REQUIRE(presets[0].name == "Lead");
    REQUIRE(presets[0].folder == "Bank");
    REQUIRE(presets[1].name == "Root");
    REQUIRE(presets[1].folder.empty());
}

TEST_CASE("PresetManager save and rename reject names that leave the presets directory",
          "[state][preset][path-escape]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-path-escape");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    const fs::path user_dir = pm.user_presets_dir();
    const fs::path outside = user_dir.parent_path();

    REQUIRE_FALSE(pm.save("../escape"));
    REQUIRE_FALSE(fs::exists(outside / "escape.json"));
    REQUIRE_FALSE(pm.save("nested/escape"));
    REQUIRE_FALSE(fs::exists(user_dir / "nested" / "escape.json"));
    REQUIRE_FALSE(pm.save("Mix", ".."));
    REQUIRE_FALSE(fs::exists(outside / "Mix.json"));
    REQUIRE_FALSE(pm.save("Mix", "Keys/../bank"));
    REQUIRE_FALSE(fs::exists(user_dir / "bank" / "Mix.json"));
    REQUIRE_FALSE(pm.save("Mix", "/abs"));
    REQUIRE_FALSE(pm.save("Mix", "../bank"));
    REQUIRE_FALSE(fs::exists(outside / "bank" / "Mix.json"));
    REQUIRE_FALSE(pm.save(std::string("nul\0name", 8)));
    REQUIRE_FALSE(pm.save(".."));
    REQUIRE_FALSE(pm.save("NUL"));
    REQUIRE_FALSE(pm.save("com1.json"));
    REQUIRE_FALSE(pm.save("Mix", "con"));
    REQUIRE_FALSE(pm.save(""));
    REQUIRE(pm.current_preset_name().empty());

    // Positive control: ordinary names and folders still save, including
    // a name that merely contains dots.
    REQUIRE(pm.save("Soft Pad", "Keys/Analog"));
    REQUIRE(fs::exists(user_dir / "Keys" / "Analog" / "Soft Pad.json"));
    REQUIRE(pm.save("Normal Name"));
    REQUIRE(fs::exists(user_dir / "Normal Name.json"));
    REQUIRE(pm.save("v1..2", "Bank"));
    REQUIRE(fs::exists(user_dir / "Bank" / "v1..2.json"));

    auto normal = require_user_preset(pm, "Normal Name");
    REQUIRE_FALSE(pm.rename(normal, "../renamed"));
    REQUIRE(fs::exists(normal.path));
    REQUIRE_FALSE(fs::exists(outside / "renamed.json"));
    REQUIRE_FALSE(pm.rename(normal, "sub/renamed"));
    REQUIRE(fs::exists(normal.path));
    REQUIRE(pm.rename(normal, "Renamed"));
    REQUIRE(fs::exists(user_dir / "Renamed.json"));
}

TEST_CASE("PresetManager rename and delete update current preset and callbacks", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-rename-delete");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    REQUIRE(pm.save("OldName"));
    auto old_preset = require_user_preset(pm, "OldName");

    int list_changes = 0;
    pm.on_list_changed = [&] { ++list_changes; };

    REQUIRE(pm.rename(old_preset, "NewName"));
    REQUIRE(list_changes == 1);
    REQUIRE(pm.current_preset_name() == "NewName");
    REQUIRE_FALSE(fs::exists(old_preset.path));

    auto new_preset = require_user_preset(pm, "NewName");
    REQUIRE(fs::exists(new_preset.path));

    REQUIRE(pm.delete_preset(new_preset));
    REQUIRE(list_changes == 2);
    REQUIRE_FALSE(fs::exists(new_preset.path));
    REQUIRE(pm.user_presets().empty());

    REQUIRE_FALSE(pm.rename(new_preset, "Again"));
    REQUIRE_FALSE(pm.delete_preset(new_preset));
    REQUIRE(list_changes == 2);
}

TEST_CASE("PresetManager delete missing user preset is inert",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-delete-missing");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    int list_changes = 0;
    pm.on_list_changed = [&] { ++list_changes; };

    PresetInfo missing;
    missing.name = "Missing";
    missing.path = sandbox.root / "missing.json";
    missing.is_factory = false;

    REQUIRE_FALSE(pm.delete_preset(missing));
    REQUIRE(list_changes == 0);
}

TEST_CASE("PresetManager import copies external presets into the user directory", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-import-copy");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    const auto external = sandbox.root / "external-source" / "Imported.json";
    write_text_file(external, R"json({"parameters":{"Gain":-18,"Mix":33}})json");

    int list_changes = 0;
    pm.on_list_changed = [&] { ++list_changes; };

    auto imported = pm.import_file(external);
    REQUIRE(imported.has_value());
    REQUIRE(imported->name == "Imported");
    REQUIRE(imported->path.parent_path() == pm.user_presets_dir());
    REQUIRE_FALSE(imported->is_factory);
    REQUIRE(fs::exists(imported->path));
    REQUIRE(list_changes == 1);

    auto listed = require_user_preset(pm, "Imported");
    REQUIRE(listed.path == imported->path);
}

TEST_CASE("PresetManager navigation wraps sorted presets and handles missing current", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-navigation");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, -24.0f);
    REQUIRE(pm.save("Alpha"));
    store.set_value(1, -12.0f);
    REQUIRE(pm.save("Beta"));

    pm.set_current_preset_name("Missing");
    store.set_value(1, 0.0f);

    REQUIRE(pm.load_next());
    REQUIRE(pm.current_preset_name() == "Alpha");
    REQUIRE(store.get_value(1) == Catch::Approx(-24.0f));

    REQUIRE(pm.load_previous());
    REQUIRE(pm.current_preset_name() == "Beta");
    REQUIRE(store.get_value(1) == Catch::Approx(-12.0f));

    REQUIRE(pm.load_next());
    REQUIRE(pm.current_preset_name() == "Alpha");
}

TEST_CASE("PresetManager navigation on empty preset list returns false",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-navigation-empty");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    REQUIRE_FALSE(pm.load_next());
    REQUIRE_FALSE(pm.load_previous());
    REQUIRE(pm.current_preset_name().empty());
}

TEST_CASE("PresetManager saved file includes metadata and parameter entries",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-save-metadata");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, -3.0f);
    REQUIRE(pm.save("Meta"));

    auto preset = require_user_preset(pm, "Meta");
    std::ifstream file(preset.path);
    std::string content((std::istreambuf_iterator<char>(file)),
                        std::istreambuf_iterator<char>());

    REQUIRE(content.find(R"("name": "Meta")") != std::string::npos);
    REQUIRE(content.find(R"("manufacturer": "TestCo")") != std::string::npos);
    REQUIRE(content.find(R"("plugin": "TestPlugin")") != std::string::npos);
    REQUIRE(content.find(R"("Gain")") != std::string::npos);
    REQUIRE(content.find(R"("Mix")") != std::string::npos);
}

TEST_CASE("PresetManager saving the same name overwrites the user preset",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-save-overwrite");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, -6.0f);
    REQUIRE(pm.save("Same"));
    store.set_value(1, -18.0f);
    REQUIRE(pm.save("Same"));
    store.set_value(1, 0.0f);

    auto presets = pm.user_presets();
    REQUIRE(presets.size() == 1);
    REQUIRE(pm.load(presets.front()));
    REQUIRE(store.get_value(1) == Catch::Approx(-18.0f));
    REQUIRE(pm.current_preset_name() == "Same");
}

TEST_CASE("PresetManager direct path load reports stem in callback",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-direct-load-callback");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    const auto preset_path = sandbox.root / "external" / "DirectName.json";
    write_text_file(preset_path, R"json({"parameters":{"Gain":-10,"Mix":30}})json");

    PresetInfo loaded;
    pm.on_preset_loaded = [&](const PresetInfo& info) {
        loaded = info;
    };

    REQUIRE(pm.load(preset_path));
    REQUIRE(loaded.name == "DirectName");
    REQUIRE(loaded.path == preset_path);
    REQUIRE_FALSE(loaded.is_factory);
    REQUIRE(store.get_value(1) == Catch::Approx(-10.0f));
}

TEST_CASE("PresetManager import creates the user preset directory",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-import-creates-dir");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    const auto external = sandbox.root / "external" / "Imported.json";
    write_text_file(external, R"json({"parameters":{"Gain":-9}})json");
    std::error_code ec;
    fs::remove_all(pm.user_presets_dir(), ec);
    REQUIRE_FALSE(fs::exists(pm.user_presets_dir()));

    int list_changes = 0;
    pm.on_list_changed = [&] { ++list_changes; };

    auto imported = pm.import_file(external);

    REQUIRE(imported.has_value());
    REQUIRE(imported->name == "Imported");
    REQUIRE(fs::exists(pm.user_presets_dir()));
    REQUIRE(fs::exists(imported->path));
    REQUIRE(list_changes == 1);
    REQUIRE(pm.user_presets().size() == 1);
}

TEST_CASE("PresetManager import of duplicate destination preserves existing preset",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-import-duplicate");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, -6.0f);
    store.set_value(2, 80.0f);
    REQUIRE(pm.save("Imported"));

    const auto external = sandbox.root / "external" / "Imported.json";
    write_text_file(external, R"json({"parameters":{"Gain":-30,"Mix":20}})json");

    int list_changes = 0;
    pm.on_list_changed = [&] { ++list_changes; };

    auto imported = pm.import_file(external);

    REQUIRE(imported.has_value());
    REQUIRE(imported->name == "Imported");
    REQUIRE(imported->path == pm.user_presets_dir() / "Imported.json");
    REQUIRE(list_changes == 1);
    REQUIRE(pm.user_presets().size() == 1);

    store.set_value(1, 0.0f);
    store.set_value(2, 0.0f);
    REQUIRE(pm.load(*imported));
    REQUIRE(store.get_value(1) == Catch::Approx(-6.0f));
    REQUIRE(store.get_value(2) == Catch::Approx(80.0f));
}

TEST_CASE("PresetManager rename failure leaves current preset unchanged",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-rename-missing-current");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    pm.set_current_preset_name("Current");

    PresetInfo missing;
    missing.name = "Current";
    missing.path = sandbox.root / "missing.json";
    missing.is_factory = false;

    REQUIRE_FALSE(pm.rename(missing, "Renamed"));
    REQUIRE(pm.current_preset_name() == "Current");
    REQUIRE_FALSE(fs::exists(sandbox.root / "Renamed.json"));
}

TEST_CASE("ContentRegistry enumerates installed content packs by plugin capability",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-registry");
    const auto data_root = sandbox.root / "user-data";
    const auto pack_root = write_content_pack(data_root,
                                              "dev.pulp.test.plugin",
                                              "dev.pulp.test.expansion",
                                              "0.1.0");
    const auto backup_root =
        pack_root.parent_path() / ".pulp-content-update-backup-dev.pulp.test.expansion-0.1.0";
    fs::copy(pack_root, backup_root,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);

    ContentRegistry registry(data_root);

    auto all = registry.packs_for_plugin("dev.pulp.test.plugin");
    REQUIRE(all.size() == 1);
    REQUIRE(all.front().id == "dev.pulp.test.expansion");
    REQUIRE(all.front().root == pack_root);
    REQUIRE(all.front().presets.size() == 1);
    REQUIRE(all.front().themes.size() == 1);
    REQUIRE(all.front().samples.size() == 1);
    REQUIRE(all.front().sample_banks.size() == 1);
    REQUIRE(all.front().wavetables.size() == 1);

    ContentCapabilityManifest matching;
    matching.plugin_id = "dev.pulp.test.plugin";
    matching.capabilities = {"content.presets.v1"};
    matching.content_kinds = {"presets"};
    REQUIRE(registry.packs_for_plugin(matching).size() == 1);

    matching.capabilities = {"content.samples.v1"};
    matching.content_kinds = {"samples"};
    auto sample_packs = registry.packs_for_plugin(matching);
    REQUIRE(sample_packs.size() == 1);
    REQUIRE(sample_packs.front().samples.front().filename() == "Kick.wav");
    REQUIRE(registry.presets_for_plugin(matching).empty());

    matching.capabilities = {"content.sample-banks.v1"};
    matching.content_kinds = {"sample-banks"};
    auto bank_packs = registry.packs_for_plugin(matching);
    REQUIRE(bank_packs.size() == 1);
    REQUIRE(bank_packs.front().sample_banks.front().filename() ==
            "Expansion.bank.json");

    matching.capabilities = {"content.themes.v1"};
    matching.content_kinds = {"themes"};
    auto theme_packs = registry.packs_for_plugin(matching);
    REQUIRE(theme_packs.size() == 1);
    REQUIRE(theme_packs.front().themes.front().filename() == "Dark.json");
    REQUIRE(registry.presets_for_plugin(matching).empty());

    matching.capabilities = {"content.wavetables.v1"};
    matching.content_kinds = {"wavetables"};
    auto wavetable_packs = registry.packs_for_plugin(matching);
    REQUIRE(wavetable_packs.size() == 1);
    REQUIRE(wavetable_packs.front().wavetables.front().filename() == "Sine.wavetable.json");

    matching.capabilities = {"content.ir.v1"};
    matching.content_kinds = {"samples"};
    REQUIRE(registry.packs_for_plugin(matching).empty());
}

TEST_CASE("ContentRegistry ignores installed packs with unsafe export paths",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-registry-unsafe-export");
    const auto data_root = sandbox.root / "user-data";
    const auto pack_root = write_content_pack(data_root,
                                              "dev.pulp.test.plugin",
                                              "dev.pulp.test.unsafe",
                                              "0.1.0");
    write_text_file(pack_root / "pulp.package.json", R"json({
  "schema": "pulp-package-v1",
  "id": "dev.pulp.test.unsafe",
  "name": "Unsafe",
  "version": "0.1.0",
  "kind": ["content-pack"],
  "capabilities": ["content.presets.v1"],
  "exports": {
    "presets": ["../../Documents"]
  }
})json");

    ContentRegistry registry(data_root);
    REQUIRE(registry.packs_for_plugin("dev.pulp.test.plugin").empty());

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    manifest.content_kinds = {"presets"};
    REQUIRE(registry.presets_for_plugin(manifest).empty());
}

TEST_CASE("ContentCapabilityManifest parses plugin runtime content opt-in",
          "[state][preset][content]") {
    std::string error;
    auto manifest = parse_content_capability_manifest(R"json({
  "schema": "pulp.plugin-runtime.v1",
  "pluginId": "dev.pulp.test.plugin",
  "content": {
    "capabilities": ["content.presets.v1", "content.themes.hotReload.v1"],
    "kinds": ["presets", "themes"],
    "reload": {
      "hotReloadKinds": ["themes"],
      "manualRescanKinds": ["presets"]
    }
  }
})json", &error);

    REQUIRE(manifest.has_value());
    REQUIRE(error.empty());
    REQUIRE(manifest->schema == "pulp.plugin-runtime.v1");
    REQUIRE(manifest->plugin_id == "dev.pulp.test.plugin");
    REQUIRE(manifest->capabilities.size() == 2);
    REQUIRE(manifest->content_kinds.size() == 2);
    REQUIRE(manifest->hot_reload_kinds == std::vector<std::string>{"themes"});
    REQUIRE(manifest->manual_rescan_kinds == std::vector<std::string>{"presets"});

    const auto json = content_capability_manifest_to_json(*manifest);
    auto round_trip = parse_content_capability_manifest(json, &error);
    REQUIRE(round_trip.has_value());
    REQUIRE(round_trip->plugin_id == manifest->plugin_id);
    REQUIRE(round_trip->capabilities == manifest->capabilities);
    REQUIRE(round_trip->content_kinds == manifest->content_kinds);
    REQUIRE(round_trip->hot_reload_kinds == manifest->hot_reload_kinds);
    REQUIRE(round_trip->manual_rescan_kinds == manifest->manual_rescan_kinds);

    REQUIRE_FALSE(parse_content_capability_manifest(R"json({
  "schema": "pulp.plugin-runtime.v1",
  "pluginId": "dev.pulp.test.plugin",
  "content": { "capabilities": [], "kinds": ["presets"] }
})json", &error));
    REQUIRE(error.find("content.capabilities") != std::string::npos);

    REQUIRE_FALSE(parse_content_capability_manifest(R"json({
  "schema": "pulp.plugin-runtime.v1",
  "pluginId": "dev.pulp.test.plugin",
  "content": {
    "capabilities": ["content.presets.v1"],
    "kinds": ["presets"],
    "reload": { "hotReloadKinds": ["themes"] }
  }
})json", &error));
    REQUIRE(error.find("hotReloadKinds") != std::string::npos);
}

TEST_CASE("ContentCapabilityManifest loads from disk and drives PresetManager content opt-in",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-manifest");
    const auto data_root = sandbox.root / "user-data";
    write_content_pack(data_root,
                       "dev.pulp.test.plugin",
                       "dev.pulp.test.expansion",
                       "0.1.0");

    const auto manifest_path = sandbox.root / "bundle" / "pulp.plugin-runtime.json";
    write_text_file(manifest_path, R"json({
  "schema": "pulp.plugin-runtime.v1",
  "pluginId": "dev.pulp.test.plugin",
  "content": {
    "capabilities": ["content.presets.v1"],
    "kinds": ["presets"]
  }
})json");

    std::string error;
    auto manifest = load_content_capability_manifest(manifest_path, &error);
    REQUIRE(manifest.has_value());
    REQUIRE(error.empty());

    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");
    pm.set_content_preset_source(content_registry_preset_source());
    pm.set_content_data_root(data_root);
    pm.set_content_manifest(*manifest);

    auto content = pm.content_presets();
    REQUIRE(content.size() == 1);
    REQUIRE(content.front().name == "ExpansionInit");

    manifest->content_kinds = {"samples"};
    pm.set_content_manifest(*manifest);
    REQUIRE(pm.content_presets().empty());
}

TEST_CASE("PresetManager exposes content-pack presets as read-only expansions",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-content-pack");
    const auto data_root = sandbox.root / "user-data";
    write_content_pack(data_root,
                       "dev.pulp.test.plugin",
                       "dev.pulp.test.expansion",
                       "0.1.0");

    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");
    pm.set_content_preset_source(content_registry_preset_source());
    pm.set_content_data_root(data_root);
    pm.set_content_plugin_id("dev.pulp.test.plugin");
    pm.set_content_capabilities({"content.presets.v1"});

    auto content = pm.content_presets();
    REQUIRE(content.size() == 1);
    REQUIRE(content.front().name == "ExpansionInit");
    REQUIRE(content.front().is_factory);
    REQUIRE(content.front().folder == "Expansion One");
    REQUIRE_FALSE(pm.delete_preset(content.front()));
    REQUIRE_FALSE(pm.rename(content.front(), "RenamedExpansion"));

    store.set_value(1, 0.0f);
    store.set_value(2, 0.0f);
    REQUIRE(pm.load(content.front()));
    REQUIRE(store.get_value(1) == Catch::Approx(-12.0f));
    REQUIRE(store.get_value(2) == Catch::Approx(25.0f));

    auto all = pm.all_presets();
    REQUIRE(std::any_of(all.begin(), all.end(), [](const PresetInfo& preset) {
        return preset.name == "ExpansionInit" && preset.is_factory;
    }));
    REQUIRE(pm.user_presets().empty());

    store.set_value(1, -3.0f);
    REQUIRE(pm.save("Expansion Edit"));
    auto user = require_user_preset(pm, "Expansion Edit");
    REQUIRE_FALSE(user.is_factory);
    REQUIRE(user.path.parent_path() == pm.user_presets_dir());

    auto content_after_save = pm.content_presets();
    REQUIRE(content_after_save.size() == 1);
    REQUIRE(fs::exists(content_after_save.front().path));
}

TEST_CASE("PresetManager lists content-pack presets only through an installed source",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-content-source");
    const auto data_root = sandbox.root / "user-data";
    write_content_pack(data_root, "dev.pulp.test.plugin", "dev.pulp.test.expansion", "0.1.0");

    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");
    pm.set_content_data_root(data_root);
    pm.set_content_plugin_id("dev.pulp.test.plugin");
    pm.set_content_capabilities({"content.presets.v1"});

    // pulp-state has no content-pack reader: the installed pack is invisible
    // until a source is installed.
    REQUIRE(pm.content_presets().empty());

    std::vector<std::filesystem::path> seen_roots;
    std::vector<std::string> seen_plugins;
    pm.set_content_preset_source(
        [&](const ContentCapabilityManifest& manifest, const std::filesystem::path& root) {
            seen_plugins.push_back(manifest.plugin_id);
            seen_roots.push_back(root);
            return content_registry_preset_source()(manifest, root);
        });
    auto content = pm.content_presets();
    REQUIRE(content.size() == 1);
    REQUIRE(content.front().name == "ExpansionInit");
    REQUIRE(seen_plugins == std::vector<std::string>{"dev.pulp.test.plugin"});
    REQUIRE(seen_roots == std::vector<std::filesystem::path>{data_root});

    // No plugin id: the source is never consulted.
    pm.set_content_plugin_id("");
    REQUIRE(pm.content_presets().empty());
    REQUIRE(seen_plugins.size() == 1);
}

TEST_CASE("runtime content installer previews and installs only after approval",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-install");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.dropped-expansion",
                                                  "0.1.0");

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    manifest.hot_reload_kinds = {"themes"};
    manifest.manual_rescan_kinds = {"presets"};

    auto preview = preview_content_pack_install(source, manifest, data_root);
    REQUIRE(preview.ok);
    REQUIRE(preview.pack.id == "dev.pulp.test.dropped-expansion");
    REQUIRE(preview.install_root == data_root / "Content" / "dev.pulp.test.plugin" /
                                      "dev.pulp.test.dropped-expansion" / "0.1.0");
    REQUIRE(preview.policies.size() == 2);
    REQUIRE_FALSE(fs::exists(preview.install_root));

    auto refused = install_content_pack(source, manifest, data_root, false);
    REQUIRE_FALSE(refused.ok);
    REQUIRE_FALSE(fs::exists(preview.install_root));
    REQUIRE(std::any_of(refused.issues.begin(), refused.issues.end(), [](const std::string& issue) {
        return issue.find("approval-required") != std::string::npos;
    }));

    auto installed = install_content_pack(source, manifest, data_root, true);
    REQUIRE(installed.ok);
    REQUIRE(fs::exists(preview.install_root / "pulp.package.json"));
    REQUIRE(fs::exists(preview.install_root / "presets" / "DropInit.json"));
    REQUIRE(fs::exists(data_root / "Content" / "index.json"));

    auto duplicate = install_content_pack(source, manifest, data_root, true);
    REQUIRE_FALSE(duplicate.ok);
    REQUIRE(std::any_of(duplicate.issues.begin(), duplicate.issues.end(), [](const std::string& issue) {
        return issue.find("already-installed") != std::string::npos;
    }));
    REQUIRE(fs::exists(preview.install_root / "presets" / "DropInit.json"));

    const auto index = [&] {
        std::ifstream f(data_root / "Content" / "index.json");
        return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }();
    REQUIRE(index.find(R"("plugin_id":"dev.pulp.test.plugin")") != std::string::npos);

    ContentRegistry registry(data_root);
    auto packs = registry.packs_for_plugin(manifest);
    REQUIRE(packs.size() == 1);
    REQUIRE(packs.front().id == "dev.pulp.test.dropped-expansion");
}

TEST_CASE("runtime content installer rejects bare manifest files before copying parent directories",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-manifest-file");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.manifest-file",
                                                  "0.1.0");
    write_text_file(source / "unrelated-secret.txt", "not content\n");

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};

    auto installed = install_content_pack(source / "pulp.package.json", manifest, data_root, true);
    REQUIRE_FALSE(installed.ok);
    REQUIRE(std::any_of(installed.issues.begin(), installed.issues.end(), [](const std::string& issue) {
        return issue.find("bare manifest file") != std::string::npos;
    }));
    REQUIRE_FALSE(fs::exists(data_root / "Content"));
}

TEST_CASE("runtime content installer validates sample banks and copies referenced audio",
          "[state][content][sample-bank]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-sample-bank");
    const auto data_root = sandbox.root / "user-data";
    const auto source = sandbox.root / "incoming";
    write_text_file(source / "audio" / "kick.wav", "fixture sample bytes\n");
    const auto audio_hash =
        pulp::runtime::sha256_hex(std::string_view("fixture sample bytes\n"));
    write_text_file(
        source / "sample-banks" / "only.bank",
        std::string(R"json({
  "schema":"pulp.sample-bank.v1",
  "id":"only",
  "name":"Only",
  "samples":[{"id":1,"path":"audio/kick.wav","sha256":")json") +
            audio_hash +
            R"json("}],
  "zones":[{"sample_id":1}]
})json");
    write_text_file(source / "pulp.package.json", R"json({
  "schema":"pulp-package-v1",
  "id":"dev.pulp.test.sample-bank",
  "name":"Sample Bank",
  "version":"0.1.0",
  "kind":["content-pack"],
  "capabilities":["content.sample-banks.v1"],
  "exports":{"sampleBanks":["sample-banks"]}
})json");

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.sample-banks.v1"};
    manifest.content_kinds = {"sample-banks"};

    auto preview = preview_content_pack_install(source, manifest, data_root);
    REQUIRE(preview.ok);
    auto installed = install_content_pack(source, manifest, data_root, true);
    REQUIRE(installed.ok);
    const auto install_root = data_root / "Content" / manifest.plugin_id /
                              "dev.pulp.test.sample-bank" / "0.1.0";
    REQUIRE(fs::exists(install_root / "sample-banks" / "only.bank"));
    REQUIRE(fs::exists(install_root / "audio" / "kick.wav"));

    const auto bad = sandbox.root / "bad";
    fs::copy(source, bad, fs::copy_options::recursive);
    write_text_file(bad / "audio" / "kick.wav", "tampered\n");
    REQUIRE_FALSE(preview_content_pack_install(bad, manifest, data_root).ok);
}

TEST_CASE("an edited installed sample does not erase its pack from the index",
          "[state][content][sample-bank]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-index-rebuild");
    const auto data_root = sandbox.root / "user-data";
    const auto source = sandbox.root / "incoming";
    write_text_file(source / "audio" / "kick.wav", "fixture sample bytes\n");
    const auto audio_hash =
        pulp::runtime::sha256_hex(std::string_view("fixture sample bytes\n"));
    write_text_file(source / "presets" / "lead.pulppreset", "{}\n");
    write_text_file(
        source / "sample-banks" / "only.bank",
        std::string(R"json({
  "schema":"pulp.sample-bank.v1",
  "id":"only",
  "name":"Only",
  "samples":[{"id":1,"path":"audio/kick.wav","sha256":")json") +
            audio_hash +
            R"json("}],
  "zones":[{"sample_id":1}]
})json");
    write_text_file(source / "pulp.package.json", R"json({
  "schema":"pulp-package-v1",
  "id":"dev.pulp.test.indexed-bank",
  "name":"Indexed Bank",
  "version":"0.1.0",
  "kind":["content-pack"],
  "capabilities":["content.sample-banks.v1","content.presets.v1"],
  "exports":{"sampleBanks":["sample-banks"],"presets":["presets"]}
})json");

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.sample-banks.v1", "content.presets.v1"};
    manifest.content_kinds = {"sample-banks", "presets"};

    REQUIRE(install_content_pack(source, manifest, data_root, true).ok);
    const auto install_root = data_root / "Content" / manifest.plugin_id /
                              "dev.pulp.test.indexed-bank" / "0.1.0";
    REQUIRE(fs::exists(install_root / "audio" / "kick.wav"));

    // A user edits an installed sample. Rebuilding the index is an inventory
    // operation: it must not silently drop the pack, taking its presets with it.
    write_text_file(install_root / "audio" / "kick.wav", "user edited this\n");

    const auto second = sandbox.root / "second";
    write_text_file(second / "presets" / "pad.pulppreset", "{}\n");
    write_text_file(second / "pulp.package.json", R"json({
  "schema":"pulp-package-v1",
  "id":"dev.pulp.test.second-pack",
  "name":"Second Pack",
  "version":"0.1.0",
  "kind":["content-pack"],
  "capabilities":["content.presets.v1"],
  "exports":{"presets":["presets"]}
})json");
    REQUIRE(install_content_pack(second, manifest, data_root, true).ok);

    const auto index = data_root / "Content" / "index.json";
    REQUIRE(fs::exists(index));
    std::ifstream index_input(index);
    const std::string index_text((std::istreambuf_iterator<char>(index_input)),
                                 std::istreambuf_iterator<char>());
    REQUIRE(index_text.find("dev.pulp.test.second-pack") != std::string::npos);
    REQUIRE(index_text.find("dev.pulp.test.indexed-bank") != std::string::npos);
}

TEST_CASE("runtime content installer rejects incompatible drops before mutation",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-reject");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.incompatible-expansion",
                                                  "0.1.0",
                                                  R"json(["content.themes.v1"])json");

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    manifest.content_kinds = {"presets"};

    auto preview = preview_content_pack_install(source, manifest, data_root);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& issue) {
        return issue.find("capability-mismatch") != std::string::npos;
    }));

    auto installed = install_content_pack(source, manifest, data_root, true);
    REQUIRE_FALSE(installed.ok);
    REQUIRE_FALSE(fs::exists(data_root / "Content" / "dev.pulp.test.plugin" /
                             "dev.pulp.test.incompatible-expansion"));
}

TEST_CASE("runtime content installer rejects unsafe manifest paths before mutation",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-unsafe");
    const auto data_root = sandbox.root / "user-data";

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    manifest.content_kinds = {"presets"};

    const auto unsafe_id = write_source_content_pack(sandbox.root / "unsafe-id",
                                                     "../outside",
                                                     "0.1.0");
    auto preview = preview_content_pack_install(unsafe_id, manifest, data_root);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& issue) {
        return issue.find("invalid-id") != std::string::npos;
    }));
    REQUIRE_FALSE(fs::exists(data_root / "Content"));

    const auto unsafe_export = sandbox.root / "unsafe-export";
    write_text_file(unsafe_export / "pulp.package.json", R"json({
  "schema": "pulp-package-v1",
  "id": "dev.pulp.test.unsafe-export",
  "name": "Unsafe Export",
  "version": "0.1.0",
  "license": "MIT",
  "kind": ["content-pack"],
  "capabilities": ["content.presets.v1"],
  "exports": { "presets": ["../outside"] },
  "dependencies": {"pulp": [], "packages": []},
  "validation": {}
})json");
    write_text_file(unsafe_export / "presets" / "Safe.json", R"json({"name":"Safe"})json");
    preview = preview_content_pack_install(unsafe_export, manifest, data_root);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& issue) {
        return issue.find("unsafe-export") != std::string::npos;
    }));
    REQUIRE_FALSE(fs::exists(data_root / "Content"));

    ContentCapabilityManifest unsafe_plugin = manifest;
    unsafe_plugin.plugin_id = "../plugin";
    const auto source = write_source_content_pack(sandbox.root / "safe-source",
                                                  "dev.pulp.test.safe-expansion",
                                                  "0.1.0");
    preview = preview_content_pack_install(source, unsafe_plugin, data_root);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& issue) {
        return issue.find("invalid-plugin-id") != std::string::npos;
    }));
    REQUIRE_FALSE(fs::exists(data_root / "Content"));
}

TEST_CASE("runtime content installer rejects directories missing declared exports",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-missing-export");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.missing-export",
                                                  "0.1.0");
    fs::remove_all(source / "presets");

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    manifest.content_kinds = {"presets"};

    auto preview = preview_content_pack_install(source, manifest, data_root);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& issue) {
        return issue.find("missing-path: `presets`") != std::string::npos;
    }));

    auto installed = install_content_pack(source, manifest, data_root, true);
    REQUIRE_FALSE(installed.ok);
    REQUIRE_FALSE(fs::exists(data_root / "Content"));
}

TEST_CASE("runtime content installer removes copied files when index write fails",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-index-rollback");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.index-rollback",
                                                  "0.1.0");

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    manifest.content_kinds = {"presets"};

    const auto install_root = data_root / "Content" / manifest.plugin_id /
                              "dev.pulp.test.index-rollback" / "0.1.0";
    fs::create_directories(data_root / "Content" / "index.json");

    auto installed = install_content_pack(source, manifest, data_root, true);
    REQUIRE_FALSE(installed.ok);
    REQUIRE(std::any_of(installed.issues.begin(), installed.issues.end(), [](const std::string& issue) {
        return issue.find("index-write") != std::string::npos;
    }));
    REQUIRE_FALSE(fs::exists(install_root));
}

TEST_CASE("runtime content installer accepts packed pulpcontent archives",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-archive");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.archive-expansion",
                                                  "0.1.0");
    const auto archive = write_content_pack_archive(sandbox.root / "archive.pulpcontent", source);

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    manifest.content_kinds = {"presets"};

    auto preview = preview_content_pack_install(archive, manifest, data_root);
    REQUIRE(preview.ok);
    REQUIRE(preview.pack.id == "dev.pulp.test.archive-expansion");

    auto installed = install_content_pack(archive, manifest, data_root, true);
    REQUIRE(installed.ok);
    REQUIRE(fs::exists(data_root / "Content" / "dev.pulp.test.plugin" /
                       "dev.pulp.test.archive-expansion" / "0.1.0" /
                       "presets" / "DropInit.json"));
}

TEST_CASE("runtime content installer refuses an archive above the decompressed-size caps before "
          "extracting",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-archive-size");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.archive-padded", "0.1.0");
    // A whitespace-padded theme: 1 MiB declared, a few hundred bytes stored.
    const std::string padded =
        std::string(std::size_t{1} << 20, ' ') + R"json({"name":"Padded"})json";
    const auto archive = write_content_pack_archive(sandbox.root / "padded.pulpcontent", source,
                                                    false, {{"themes/Padded.json", padded}});

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};

    const auto issue_naming = [](const std::vector<std::string>& issues, std::string_view entry) {
        return std::any_of(issues.begin(), issues.end(), [&](const std::string& issue) {
            return issue.rfind("archive-size:", 0) == 0 && issue.find(entry) != std::string::npos;
        });
    };

    SECTION("per-entry cap") {
        ContentInstallLimits limits;
        limits.max_entry_bytes = std::uint64_t{64} << 10;
        auto preview = preview_content_pack_install(archive, manifest, data_root, limits);
        REQUIRE_FALSE(preview.ok);
        REQUIRE(issue_naming(preview.issues, "themes/Padded.json"));

        auto installed = install_content_pack(archive, manifest, data_root, true, limits);
        REQUIRE_FALSE(installed.ok);
        REQUIRE(issue_naming(installed.issues, "themes/Padded.json"));
        REQUIRE_FALSE(fs::exists(data_root / "Content"));
    }

    SECTION("total cap across entries that each fit") {
        ContentInstallLimits limits;
        limits.max_total_bytes = std::uint64_t{1} << 20; // the padded theme alone nearly fills it
        auto preview = preview_content_pack_install(archive, manifest, data_root, limits);
        REQUIRE_FALSE(preview.ok);
        REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& i) {
            return i.rfind("archive-size:", 0) == 0 && i.find("total cap") != std::string::npos;
        }));
        REQUIRE_FALSE(fs::exists(data_root / "Content"));
    }

    SECTION("entry-count cap") {
        // The pack holds the manifest, a preset, two themes and the hash list;
        // a cap of two refuses it from the central directory, naming the third.
        ContentInstallLimits limits;
        limits.max_entries = 2;
        auto preview = preview_content_pack_install(archive, manifest, data_root, limits);
        REQUIRE_FALSE(preview.ok);
        REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& i) {
            return i.rfind("archive-size:", 0) == 0 &&
                   i.find("entry-count cap of 2") != std::string::npos;
        }));
        REQUIRE_FALSE(fs::exists(data_root / "Content"));
    }

    SECTION("positive control: the default caps admit the same pack") {
        auto preview = preview_content_pack_install(archive, manifest, data_root);
        REQUIRE(preview.ok);
        auto installed = install_content_pack(archive, manifest, data_root, true);
        REQUIRE(installed.ok);
        const auto extracted = data_root / "Content" / "dev.pulp.test.plugin" /
                               "dev.pulp.test.archive-padded" / "0.1.0" / "themes" / "Padded.json";
        REQUIRE(fs::exists(extracted));
        REQUIRE(fs::file_size(extracted) == padded.size());
    }
}

TEST_CASE("content install limits clamp to the defaults and count entries",
          "[state][preset][content]") {
    const ContentInstallLimits defaults;

    // A user-facing byte cap only tightens: a value above a default leaves it.
    const auto raised = clamp_content_install_bytes(defaults, std::uint64_t{64} << 30);
    REQUIRE(raised.max_total_bytes == defaults.max_total_bytes);
    REQUIRE(raised.max_entry_bytes == defaults.max_entry_bytes);
    REQUIRE(raised.max_entries == defaults.max_entries);
    const auto lowered = clamp_content_install_bytes(defaults, 65536);
    REQUIRE(lowered.max_total_bytes == 65536);
    REQUIRE(lowered.max_entry_bytes == 65536);
    REQUIRE(lowered.max_entries == defaults.max_entries);

    // The budget counts admitted entries and refuses the one past the cap even
    // when it carries no bytes at all.
    ContentInstallLimits limits;
    limits.max_entries = 2;
    ContentSizeBudget budget(limits);
    REQUIRE(budget.admit("a.json", 10).empty());
    REQUIRE(budget.admit("b.json", 0).empty());
    REQUIRE(budget.admitted_entries() == 2);
    const auto refused = budget.admit("c.json", 0);
    REQUIRE(refused.find("`c.json`") != std::string::npos);
    REQUIRE(refused.find("entry-count cap of 2") != std::string::npos);
    REQUIRE(budget.admitted_entries() == 2); // a refused entry is not counted
}

TEST_CASE("runtime content installer rejects pulpcontent archives without hash manifests",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-archive-no-sha");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.archive-no-sha",
                                                  "0.1.0");
    const auto archive = write_content_pack_archive_without_hashes(
        sandbox.root / "archive-no-sha.pulpcontent", source);

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    manifest.content_kinds = {"presets"};

    auto preview = preview_content_pack_install(archive, manifest, data_root);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& issue) {
        return issue.find("sha256: missing files.sha256.json") != std::string::npos;
    }));
    REQUIRE_FALSE(fs::exists(data_root / "Content"));
}

TEST_CASE("runtime content installer rejects pulpcontent archives with unlisted payload files",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-archive-unlisted");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.archive-unlisted",
                                                  "0.1.0");
    const auto archive = write_content_pack_archive(
        sandbox.root / "archive-unlisted.pulpcontent", source, true);

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    manifest.content_kinds = {"presets"};

    auto preview = preview_content_pack_install(archive, manifest, data_root);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& issue) {
        return issue.find("sha256: unlisted archived file `extras/unlisted.txt`") != std::string::npos;
    }));
    REQUIRE_FALSE(fs::exists(data_root / "Content"));
}

TEST_CASE("runtime content installer rejects archives missing declared exports",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-archive-missing-export");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.archive-missing-export",
                                                  "0.1.0");
    fs::remove_all(source / "presets");
    const auto archive = write_content_pack_archive(
        sandbox.root / "archive-missing-export.pulpcontent", source);

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    manifest.content_kinds = {"presets"};

    auto preview = preview_content_pack_install(archive, manifest, data_root);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& issue) {
        return issue.find("missing-path: `presets`") != std::string::npos;
    }));
    REQUIRE_FALSE(fs::exists(data_root / "Content"));
}

// ── Preset file schema 2, prepared presets, listing cache ───────────────────

TEST_CASE("PresetManager save escapes parameter names so the file is strict JSON",
          "[state][preset][reliability]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-escape-param-names");
    StateStore store;
    const std::string odd_name = R"(Out"put \ Gain)";
    store.add_parameter({.id = 1, .name = odd_name, .range = {-60, 12, 0}});
    PresetManager pm(store, "TestCo", "TestPlugin");

    store.set_value(1, -9.0f);
    REQUIRE(pm.save("Odd"));

    const auto preset = require_user_preset(pm, "Odd");
    std::ifstream file(preset.path);
    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    // A real JSON parser sees the exact parameter name and value.
    auto doc = choc::json::parse(content);
    REQUIRE(doc["parameters"].isObject());
    REQUIRE(doc["parameters"].hasObjectMember(odd_name));
    REQUIRE(doc["parameters"][odd_name].getWithDefault<double>(0.0) == Catch::Approx(-9.0));

    store.set_value(1, 0.0f);
    REQUIRE(pm.load(preset));
    REQUIRE(store.get_value(1) == Catch::Approx(-9.0f));
}

TEST_CASE("PresetManager schema 2 round-trips author metadata", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-schema2");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    PresetMetadata meta;
    meta.author = "A. Person";
    meta.description = "Warm \"pad\"";
    meta.tags = {"pad", "warm"};
    meta.program = 12;
    store.set_value(1, -3.0f);
    REQUIRE(pm.save("Pad", "", meta));

    const auto info = require_user_preset(pm, "Pad");
    REQUIRE(info.author == "A. Person");
    REQUIRE(info.description == "Warm \"pad\"");
    REQUIRE(info.tags == std::vector<std::string>{"pad", "warm"});

    auto prepared = pm.prepare(info.path);
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->schema == 2);
    REQUIRE(prepared->metadata.tags == meta.tags);
    REQUIRE(prepared->metadata.program == 12);
}

TEST_CASE("PresetManager prepare leaves the store untouched and reports unknown and missing names",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-prepare");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    const auto file = sandbox.root / "legacy.json";
    write_text_file(file, R"json({"name":"Legacy","parameters":{"Gain":-12,"Ghost":3}})json");
    store.set_value(1, 5.0f);

    auto prepared = pm.prepare(file);
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->schema == 1);
    REQUIRE(store.get_value(1) == Catch::Approx(5.0f)); // prepare did not apply
    REQUIRE(prepared->unknown_params == std::vector<std::string>{"Ghost"});
    REQUIRE(prepared->missing_params == std::vector<std::string>{"Mix"});
    REQUIRE(prepared->writes.size() == 1);

    REQUIRE(pm.apply(*prepared));
    REQUIRE(store.get_value(1) == Catch::Approx(-12.0f));
    REQUIRE(pm.current_preset_name() == "legacy");
}

TEST_CASE("PreparedPreset values are clamped at prepare time and apply_rt writes them",
          "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-apply-rt");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    const auto file = sandbox.root / "loud.json";
    write_text_file(file, R"json({"parameters":{"Gain":99,"Mix":-7}})json");
    auto prepared = pm.prepare(file);
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->writes.size() == 2);
    for (const auto& w : prepared->writes) {
        if (w.id == 1)
            REQUIRE(w.value == Catch::Approx(12.0f));
        if (w.id == 2)
            REQUIRE(w.value == Catch::Approx(0.0f));
    }

    prepared->apply_rt(store);
    REQUIRE(store.get_value(1) == Catch::Approx(12.0f));
    REQUIRE(store.get_value(2) == Catch::Approx(0.0f));
}

TEST_CASE("PresetManager listing parses each unchanged file once", "[state][preset]") {
    pulp::test::PresetTestSandbox sandbox("pulp-preset-meta-cache");
    StateStore store;
    setup_test_store(store);
    PresetManager pm(store, "TestCo", "TestPlugin");

    REQUIRE(pm.save("One"));
    REQUIRE(pm.save("Two"));
    REQUIRE(pm.save("Three"));

    (void)pm.user_presets();
    const auto after_first = pm.metadata_parse_count();
    REQUIRE(after_first >= 3);

    for (int i = 0; i < 5; ++i)
        (void)pm.all_presets();
    REQUIRE(pm.metadata_parse_count() == after_first);

    // Changing one file re-parses exactly that file.
    const auto two = require_user_preset(pm, "Two");
    write_text_file(
        two.path, R"json({"tags":["edited"],"parameters":{"Gain":-1,"Mix":1}, "author": "X"})json");
    auto presets = pm.user_presets();
    REQUIRE(pm.metadata_parse_count() == after_first + 1);
    auto it = std::find_if(presets.begin(), presets.end(),
                           [](const PresetInfo& p) { return p.name == "Two"; });
    REQUIRE(it != presets.end());
    REQUIRE(it->tags == std::vector<std::string>{"edited"});
    REQUIRE(it->author == "X");
}

static std::string read_whole_file(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

TEST_CASE("runtime content installer refuses a hard-linked file in a directory pack",
          "[state][preset][content][links]") {
    // install_content_pack copies through the same checked helper as the CLI,
    // so a second name for a pack file (which can live outside the pack) is
    // refused here too.
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-hardlink");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.linked-expansion", "0.1.0");
    const auto preset = source / "presets" / "DropInit.json";
    const auto outside = sandbox.root / "outside" / "DropInit.json";
    fs::create_directories(outside.parent_path());
    fs::rename(preset, outside);
    std::error_code ec;
    fs::create_hard_link(outside, preset, ec);
    if (ec == std::errc::operation_not_supported || ec == std::errc::cross_device_link)
        SKIP("the temp filesystem does not support hard links here: " + ec.message());
    INFO("create_hard_link: " << ec.message());
    REQUIRE_FALSE(ec);

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};

    auto refused = install_content_pack(source, manifest, data_root, true);
    REQUIRE_FALSE(refused.ok);
    REQUIRE(std::any_of(refused.issues.begin(), refused.issues.end(), [](const std::string& issue) {
        return issue.find("more than one hard link") != std::string::npos;
    }));
    REQUIRE_FALSE(fs::exists(data_root / "Content" / "dev.pulp.test.plugin" /
                             "dev.pulp.test.linked-expansion"));

    // Control: the same pack with its own copy of the file installs.
    fs::remove(preset);
    fs::copy_file(outside, preset);
    REQUIRE(install_content_pack(source, manifest, data_root, true).ok);
}

TEST_CASE("runtime content installer publishes only the pack it validated",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-identity");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.changed-expansion", "0.1.0");
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    const auto install_root = data_root / "Content" / "dev.pulp.test.plugin" /
                              "dev.pulp.test.changed-expansion" / "0.1.0";

    // The manifest is read once, into the stage, and the install decision is
    // taken from the staged copy: a change to the source after that read
    // never reaches the install.
    const auto original = read_text_file(source / "pulp.package.json");
    set_content_copy_after_scan_for_testing(
        [&] { std::ofstream(source / "pulp.package.json", std::ios::app) << "\n"; });
    auto installed = install_content_pack(source, manifest, data_root, true);
    set_content_copy_after_scan_for_testing({});
    for (const auto& issue : installed.issues)
        UNSCOPED_INFO(issue);
    REQUIRE(installed.ok);
    REQUIRE(read_text_file(install_root / "pulp.package.json") == original);
    REQUIRE(read_text_file(source / "pulp.package.json") != original);
    REQUIRE_FALSE(
        fs::exists(data_root / "Content" / "dev.pulp.test.plugin" / kContentStagingDirName));
}

TEST_CASE("runtime content installer reads a directory pack through the root it opened",
          "[state][preset][content][security]") {
    // After the input was opened, its root is replaced by a directory with the
    // same manifest bytes and a different export. Every read goes through the
    // root that was opened, so the original export is installed.
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-root-swap");
    const auto data_root = sandbox.root / "user-data";
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.root-swap", "0.1.0");
    const auto swapped =
        write_source_content_pack(sandbox.root / "swapped", "dev.pulp.test.root-swap", "0.1.0");
    write_text_file(swapped / "presets" / "DropInit.json", R"json({"name":"SWAPPED"})json");
    const auto original = read_text_file(source / "presets" / "DropInit.json");
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    set_content_input_checked_hook_for_testing([&] {
        fs::rename(source, sandbox.root / "moved-away");
        fs::rename(swapped, source);
    });
    auto installed = install_content_pack(source, manifest, data_root, true);
    set_content_input_checked_hook_for_testing({});
    for (const auto& issue : installed.issues)
        UNSCOPED_INFO(issue);
    REQUIRE(installed.ok);
    REQUIRE(read_text_file(installed.preview.install_root / "presets" / "DropInit.json") ==
            original);
}

TEST_CASE("runtime content inventory never sees a stage", "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-stage-hidden");
    const auto data_root = sandbox.root / "user-data";
    write_source_content_pack(data_root / "Content" / "dev.pulp.test.plugin" /
                                  kContentStagingDirName / "stage-inflight",
                              "dev.pulp.test.staged-expansion", "0.1.0");
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.real-expansion", "0.1.0");
    REQUIRE(install_content_pack(source, manifest, data_root, true).ok);
    ContentRegistry registry(data_root);
    const auto packs = registry.packs_for_plugin(manifest);
    REQUIRE(packs.size() == 1);
    REQUIRE(packs.front().id == "dev.pulp.test.real-expansion");
    std::ifstream index_file(data_root / "Content" / "index.json");
    const std::string index((std::istreambuf_iterator<char>(index_file)),
                            std::istreambuf_iterator<char>());
    REQUIRE(index.find("dev.pulp.test.staged-expansion") == std::string::npos);
}

namespace {
fs::path write_sample_bank_source(const fs::path& source) {
    write_text_file(source / "audio" / "kick.wav", "fixture sample bytes\n");
    const auto audio_hash = pulp::runtime::sha256_hex(std::string_view("fixture sample bytes\n"));
    write_text_file(source / "sample-banks" / "only.bank", std::string(R"json({
  "schema":"pulp.sample-bank.v1",
  "id":"only",
  "name":"Only",
  "samples":[{"id":1,"path":"audio/kick.wav","sha256":")json") +
                                                               audio_hash + R"json("}],
  "zones":[{"sample_id":1}]
})json");
    write_text_file(source / "pulp.package.json", R"json({
  "schema":"pulp-package-v1",
  "id":"dev.pulp.test.staged-bank",
  "name":"Staged Bank",
  "version":"0.1.0",
  "kind":["content-pack"],
  "capabilities":["content.sample-banks.v1"],
  "exports":{"sampleBanks":["sample-banks"]}
})json");
    return source;
}
} // namespace

#ifndef _WIN32
TEST_CASE("runtime content installer checks an archive without the shared temp directory",
          "[state][content][security]") {
    // An archive's sample banks are extracted and checked inside the private
    // stage, so an unusable $TMPDIR (a shared location a lower-trust writer
    // could reach) plays no part in the install.
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-no-tmp");
    const auto data_root = sandbox.root / "user-data";
    const auto archive = write_content_pack_archive(
        sandbox.root / "bank.pulpcontent", write_sample_bank_source(sandbox.root / "incoming"));
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.sample-banks.v1"};
    manifest.content_kinds = {"sample-banks"};

    const auto shared = sandbox.root / "shared-tmp";
    fs::create_directories(shared);
    fs::permissions(shared, fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace);
    const char* old_tmpdir = std::getenv("TMPDIR");
    const std::string saved = old_tmpdir ? old_tmpdir : "";
    ::setenv("TMPDIR", shared.c_str(), 1);
    auto installed = install_content_pack(archive, manifest, data_root, true);
    if (old_tmpdir)
        ::setenv("TMPDIR", saved.c_str(), 1);
    else
        ::unsetenv("TMPDIR");
    fs::permissions(shared, fs::perms::owner_all, fs::perm_options::replace);
    for (const auto& issue : installed.issues)
        UNSCOPED_INFO(issue);
    REQUIRE(installed.ok);
    REQUIRE(fs::exists(installed.preview.install_root / "audio" / "kick.wav"));
    REQUIRE(fs::is_empty(shared));
}
#endif

#ifndef _WIN32
TEST_CASE("runtime content installer never reads an archive swapped in for a directory",
          "[state][content][security]") {
    // The input is a directory pack when it is opened and an unreadable
    // sample-bank archive afterwards. No preview or loader classifies the path
    // again: the directory it opened is copied, the archive is never opened
    // (it has no read permission), and the shared $TMPDIR is not used.
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-kind-swap");
    const auto data_root = sandbox.root / "user-data";
    const auto archive = write_content_pack_archive(
        sandbox.root / "bank.pulpcontent", write_sample_bank_source(sandbox.root / "archived"));
    const auto input = write_sample_bank_source(sandbox.root / "input.pulpcontent");
    write_text_file(input / "audio" / "kick.wav", "directory sample bytes\n");
    const auto bank_path = input / "sample-banks" / "only.bank";
    auto bank = read_text_file(bank_path);
    const auto old_hash = pulp::runtime::sha256_hex(std::string_view("fixture sample bytes\n"));
    bank.replace(bank.find(old_hash), old_hash.size(),
                 pulp::runtime::sha256_hex(std::string_view("directory sample bytes\n")));
    write_text_file(bank_path, bank);
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.sample-banks.v1"};
    manifest.content_kinds = {"sample-banks"};

    const auto shared = sandbox.root / "shared-tmp";
    fs::create_directories(shared);
    fs::permissions(shared, fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace);
    const char* old_tmpdir = std::getenv("TMPDIR");
    const std::string saved = old_tmpdir ? old_tmpdir : "";
    ::setenv("TMPDIR", shared.c_str(), 1);
    set_content_input_checked_hook_for_testing([&] {
        fs::rename(input, sandbox.root / "moved-away");
        fs::copy_file(archive, input);
        fs::permissions(input, fs::perms::none, fs::perm_options::replace);
    });
    auto installed = install_content_pack(input, manifest, data_root, true);
    set_content_input_checked_hook_for_testing({});
    if (old_tmpdir)
        ::setenv("TMPDIR", saved.c_str(), 1);
    else
        ::unsetenv("TMPDIR");
    fs::permissions(shared, fs::perms::owner_all, fs::perm_options::replace);
    fs::permissions(input, fs::perms::owner_all, fs::perm_options::replace);
    for (const auto& issue : installed.issues)
        UNSCOPED_INFO(issue);
    REQUIRE(installed.ok);
    REQUIRE(read_text_file(installed.preview.install_root / "audio" / "kick.wav") ==
            "directory sample bytes\n");
    REQUIRE(fs::is_empty(shared));
}

TEST_CASE("runtime content installer refuses archive entries the destination folds into one file",
          "[state][content][security]") {
    // `presets/DROPINIT.json` is a distinct name with its own correct digest,
    // but a case-insensitive volume writes it over `presets/DropInit.json`.
    // Each entry is created exclusively, so the second is refused instead of
    // replacing checked bytes.
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-folded");
    const auto data_root = sandbox.root / "user-data";
    {
        fs::create_directories(sandbox.root / "probe");
        write_text_file(sandbox.root / "probe" / "case-probe", "x");
        const bool sensitive = !fs::exists(sandbox.root / "probe" / "CASE-PROBE");
        fs::remove_all(sandbox.root / "probe");
        if (sensitive)
            SKIP("the data root's volume is case-sensitive, so these names cannot collide here");
    }
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.folded", "0.1.0");
    const auto archive =
        write_content_pack_archive(sandbox.root / "folded.pulpcontent", source, false,
                                   {{"presets/DROPINIT.json", R"json({"name":"FOLDED"})json"}});
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    auto installed = install_content_pack(archive, manifest, data_root, true);
    REQUIRE_FALSE(installed.ok);
    // Names that differ only in ASCII case are refused from the entry list;
    // exclusive creation still refuses any other folding a volume does.
    REQUIRE(std::any_of(installed.issues.begin(), installed.issues.end(), [](const auto& issue) {
        return issue.find("more than one entry extracts to `presets/DROPINIT.json`") !=
               std::string::npos;
    }));
    REQUIRE_FALSE(
        fs::exists(data_root / "Content" / "dev.pulp.test.plugin" / "dev.pulp.test.folded"));
}
#endif

#ifndef _WIN32
TEST_CASE("runtime content installer refuses a FIFO in a directory pack",
          "[state][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-fifo");
    const auto data_root = sandbox.root / "user-data";
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.fifo", "0.1.0");
    REQUIRE(::mkfifo((source / "themes" / "pipe").c_str(), 0600) == 0);
    auto refused = install_content_pack(source, manifest, data_root, true);
    REQUIRE_FALSE(refused.ok);
    REQUIRE(std::any_of(refused.issues.begin(), refused.issues.end(), [](const auto& issue) {
        return issue.find("`themes/pipe` is a FIFO, socket or device") != std::string::npos;
    }));
    REQUIRE_FALSE(
        fs::exists(data_root / "Content" / "dev.pulp.test.plugin" / "dev.pulp.test.fifo"));

    // Control: without the FIFO the same pack installs.
    fs::remove(source / "themes" / "pipe");
    REQUIRE(install_content_pack(source, manifest, data_root, true).ok);
}
#endif

TEST_CASE("runtime content inventory names no plugin in the reserved namespace",
          "[state][content][security]") {
    // A pack planted under a reserved plugin directory (a stage or an update
    // backup) is never listed, whatever the letter case of the id asked for.
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-reserved-plugin");
    const auto data_root = sandbox.root / "user-data";
    const auto content = data_root / "Content";
    write_source_content_pack(content / ".pulp-content-staging" / "dev.pulp.test.planted" / "0.1.0",
                              "dev.pulp.test.planted", "0.1.0");
    write_source_content_pack(content / "dev.pulp.test.plugin" / "dev.pulp.test.real" / "0.1.0",
                              "dev.pulp.test.real", "0.1.0");
    ContentRegistry registry(data_root);
    CHECK(registry.packs_for_plugin(".pulp-content-staging").empty());
    CHECK(registry.packs_for_plugin(".Pulp-Content-Staging").empty());
    CHECK(registry.packs_for_plugin("../dev.pulp.test.plugin").empty());
    // Control: an ordinary plugin id lists its pack.
    const auto real = registry.packs_for_plugin("dev.pulp.test.plugin");
    REQUIRE(real.size() == 1);
    CHECK(real.front().id == "dev.pulp.test.real");
}

TEST_CASE("runtime content installer reserves the installer namespace in any letter case",
          "[state][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-reserved-case");
    const auto data_root = sandbox.root / "user-data";
    ContentCapabilityManifest manifest;
    manifest.plugin_id = ".Pulp-Content-Staging";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.reserved", "0.1.0");
    REQUIRE_FALSE(install_content_pack(source, manifest, data_root, true).ok);

    manifest.plugin_id = "dev.pulp.test.plugin";
    const auto reserved =
        write_source_content_pack(sandbox.root / "reserved-id", ".PULP-CONTENT-STAGING", "0.1.0");
    REQUIRE_FALSE(install_content_pack(reserved, manifest, data_root, true).ok);
    REQUIRE_FALSE(
        fs::exists(data_root / "Content" / "dev.pulp.test.plugin" / ".PULP-CONTENT-STAGING"));

    // Control: another dot-prefixed package id installs.
    const auto legacy = write_source_content_pack(sandbox.root / "legacy", ".legacy-pack", "0.1.0");
    REQUIRE(install_content_pack(legacy, manifest, data_root, true).ok);
}

TEST_CASE("runtime content installer leaves a fresh data root as it was when the index write fails",
          "[state][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-fresh-index-fault");
    const auto data_root = sandbox.root / "user-data";
    REQUIRE_FALSE(fs::exists(data_root));
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.fresh", "0.1.0");
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    set_content_index_write_fault_for_testing(true);
    auto installed = install_content_pack(source, manifest, data_root, true);
    set_content_index_write_fault_for_testing(false);
    REQUIRE_FALSE(installed.ok);
    REQUIRE(std::any_of(installed.issues.begin(), installed.issues.end(), [](const auto& issue) {
        return issue.find("index-write") != std::string::npos;
    }));
    std::vector<std::string> left;
    std::error_code ec;
    if (fs::exists(data_root))
        for (const auto& entry : fs::recursive_directory_iterator(data_root, ec))
            left.push_back(entry.path().lexically_relative(data_root).generic_string());
    for (const auto& entry : left)
        UNSCOPED_INFO(entry);
    REQUIRE(left.empty());
}

TEST_CASE("runtime content installer refuses an archive with two entries for one path",
          "[state][content][security]") {
    // The digest of `presets/DropInit.json` is checked on the first entry of
    // that name, while extraction writes every entry in order: a second entry
    // under the same name would replace the checked bytes unchecked.
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-duplicate");
    const auto data_root = sandbox.root / "user-data";
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.duplicate", "0.1.0");
    const auto archive = sandbox.root / "duplicate.pulpcontent";
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, archive.string().c_str(), 0));
    std::vector<std::pair<std::string, std::string>> hashes;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec))
            continue;
        const auto rel = fs::relative(it->path(), source, ec).generic_string();
        std::ifstream file(it->path(), std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
        hashes.push_back({rel, "sha256-" + pulp::runtime::sha256_hex(body)});
    }
    const std::string unchecked = R"json({"name":"UNCHECKED"})json";
    REQUIRE(mz_zip_writer_add_mem(&zip, "presets/DropInit.json", unchecked.data(), unchecked.size(),
                                  MZ_DEFAULT_COMPRESSION));
    std::sort(hashes.begin(), hashes.end());
    std::string sha_manifest = "{\n  \"schema\": \"pulp-files-sha256-v1\",\n  \"files\": {";
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        sha_manifest += i == 0 ? "\n" : ",\n";
        sha_manifest += "    \"" + hashes[i].first + "\": \"" + hashes[i].second + "\"";
    }
    sha_manifest += "\n  }\n}\n";
    REQUIRE(mz_zip_writer_add_mem(&zip, "files.sha256.json", sha_manifest.data(),
                                  sha_manifest.size(), MZ_DEFAULT_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);

    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    auto installed = install_content_pack(archive, manifest, data_root, true);
    REQUIRE_FALSE(installed.ok);
    REQUIRE(std::any_of(installed.issues.begin(), installed.issues.end(), [](const auto& issue) {
        return issue.find("more than one entry") != std::string::npos;
    }));
    REQUIRE_FALSE(
        fs::exists(data_root / "Content" / "dev.pulp.test.plugin" / "dev.pulp.test.duplicate"));
}

TEST_CASE("runtime content installer reports the installed paths", "[state][content]") {
    // The returned pack root and file lists name the published pack, not the
    // stage it was built in (which is gone once the install returns).
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-paths");
    const auto data_root = sandbox.root / "user-data";
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.paths", "0.1.0");
    const auto archive = write_content_pack_archive(
        sandbox.root / "paths.pulpcontent",
        write_source_content_pack(sandbox.root / "incoming-archive", "dev.pulp.test.archive-paths",
                                  "0.1.0"));
    for (const auto& input : {source, archive}) {
        INFO(input.string());
        auto installed = install_content_pack(input, manifest, data_root, true);
        for (const auto& issue : installed.issues)
            UNSCOPED_INFO(issue);
        REQUIRE(installed.ok);
        const auto& pack = installed.preview.pack;
        CHECK(pack.root == installed.preview.install_root);
        REQUIRE_FALSE(pack.presets.empty());
        for (const auto* list : {&pack.presets, &pack.themes})
            for (const auto& path : *list) {
                INFO(path.string());
                CHECK(fs::exists(path));
            }
    }
}

TEST_CASE("runtime content installer keeps an empty declared directory export",
          "[state][preset][content]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-empty-export");
    const auto data_root = sandbox.root / "user-data";
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.empty-themes", "0.1.0");
    fs::remove(source / "themes" / "DropDark.json");
    REQUIRE(fs::is_empty(source / "themes"));
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};
    REQUIRE(preview_content_pack_install(source, manifest, data_root).ok);
    auto installed = install_content_pack(source, manifest, data_root, true);
    for (const auto& issue : installed.issues)
        UNSCOPED_INFO(issue);
    REQUIRE(installed.ok);
    REQUIRE(fs::is_directory(installed.preview.install_root / "themes"));
    REQUIRE(fs::exists(installed.preview.install_root / "presets" / "DropInit.json"));
}

#ifndef _WIN32
TEST_CASE("content stage lives on the destination's volume", "[state][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-stage-volume");
    const auto plugin_root = sandbox.root / "user-data" / "Content" / "dev.pulp.test.plugin";
    ContentStage stage;
    std::string error;
    REQUIRE(stage.create(plugin_root, error));
    REQUIRE(stage.path().parent_path() == plugin_root / kContentStagingDirName);
    struct stat stage_st{}, plugin_st{};
    REQUIRE(::stat(stage.pack_dir().c_str(), &stage_st) == 0);
    REQUIRE(::stat(plugin_root.c_str(), &plugin_st) == 0);
    REQUIRE(stage_st.st_dev == plugin_st.st_dev);
    std::ofstream(stage.pack_dir() / "pulp.package.json") << "{}";
    const auto dest = plugin_root / "dev.pulp.test.pack" / "1.0.0";
    REQUIRE(stage.publish(dest, error));
    REQUIRE(fs::exists(dest / "pulp.package.json"));
}

TEST_CASE("content publication fails closed without an atomic no-replace rename",
          "[state][content][security]") {
    // The kernel or filesystem reports that it has no atomic no-replace
    // rename. A check followed by a rename could be raced into replacing a
    // directory created in between, so publication is refused instead.
    for (const int fault : {ENOSYS, EINVAL}) {
        INFO("fault " << fault);
        pulp::test::PresetTestSandbox sandbox("pulp-content-stage-no-exclusive");
        const auto plugin_root = sandbox.root / "user-data" / "Content" / "dev.pulp.test.plugin";
        const auto dest = plugin_root / "dev.pulp.test.pack" / "1.0.0";
        std::string error;
        {
            ContentStage stage;
            REQUIRE(stage.create(plugin_root, error));
            std::ofstream(stage.pack_dir() / "pulp.package.json") << "{}";
            set_content_exclusive_rename_fault_for_testing(fault);
            const bool published = stage.publish(dest, error);
            set_content_exclusive_rename_fault_for_testing(0);
            REQUIRE_FALSE(published);
        }
        CHECK(error.find("can't publish content atomically") != std::string::npos);
        REQUIRE_FALSE(fs::exists(dest));
        REQUIRE_FALSE(fs::exists(plugin_root / kContentStagingDirName));
    }
}
#endif

#ifndef _WIN32
TEST_CASE("content copy reads each file from the descriptor it checked",
          "[state][content][links][security]") {
    // The scan refuses links up front, but a pack can change between that scan
    // and the copy. Each case swaps a scanned file for something the scan would
    // have refused and expects the copy to refuse it without admitting its bytes.
    pulp::test::PresetTestSandbox sandbox("pulp-content-copy-swap");
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.swapped", "0.1.0");
    const auto preset = source / "presets" / "DropInit.json";
    const auto secret = sandbox.root / "outside" / "secret.json";
    fs::create_directories(secret.parent_path());
    std::ofstream(secret) << "OUTSIDE-SECRET";
    const auto dest = sandbox.root / "installed";
    const std::vector<std::string> exports = {"presets", "themes"};

    auto copy_with_swap = [&](const std::function<void()>& swap, std::string& error) {
        ContentCopyOptions options;
        options.after_scan = swap;
        return copy_content_pack_files(source, dest, exports, error, options);
    };
    auto dest_holds_secret = [&] {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(dest, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->is_regular_file() &&
                read_whole_file(it->path()).find("OUTSIDE-SECRET") != std::string::npos)
                return true;
        }
        return false;
    };

    SECTION("control: an unchanged pack copies") {
        std::string error;
        REQUIRE(copy_with_swap({}, error));
        REQUIRE(read_whole_file(dest / "presets" / "DropInit.json").find("Drop Init") !=
                std::string::npos);
    }

    SECTION("a file swapped for a symlink") {
        std::string error;
        REQUIRE_FALSE(copy_with_swap(
            [&] {
                fs::remove(preset);
                fs::create_symlink(secret, preset);
            },
            error));
        REQUIRE(error.find("Symlinks are not allowed") != std::string::npos);
        REQUIRE_FALSE(dest_holds_secret());
    }

    SECTION("a parent directory swapped for a symlink") {
        const auto decoy = sandbox.root / "outside" / "presets";
        fs::create_directories(decoy);
        std::ofstream(decoy / "DropInit.json") << "OUTSIDE-SECRET";
        std::string error;
        REQUIRE_FALSE(copy_with_swap(
            [&] {
                fs::remove_all(source / "presets");
                fs::create_directory_symlink(decoy, source / "presets");
            },
            error));
        REQUIRE(error.find("Symlinks are not allowed") != std::string::npos);
        REQUIRE_FALSE(dest_holds_secret());
    }

    SECTION("a file swapped for a hard link") {
        // Probe first: skip only a filesystem that cannot hard-link here.
        {
            std::error_code probe_ec;
            const auto probe = sandbox.root / "outside" / "probe-link";
            fs::create_hard_link(secret, probe, probe_ec);
            if (probe_ec == std::errc::operation_not_supported ||
                probe_ec == std::errc::cross_device_link)
                SKIP("the temp filesystem does not support hard links here: " + probe_ec.message());
            INFO("create_hard_link probe: " << probe_ec.message());
            REQUIRE_FALSE(probe_ec);
            fs::remove(probe);
        }
        std::string error;
        std::error_code link_ec;
        REQUIRE_FALSE(copy_with_swap(
            [&] {
                fs::remove(preset);
                fs::create_hard_link(secret, preset, link_ec);
            },
            error));
        INFO("create_hard_link: " << link_ec.message());
        REQUIRE_FALSE(link_ec);
        REQUIRE(error.find("more than one hard link") != std::string::npos);
        REQUIRE_FALSE(dest_holds_secret());
    }

    SECTION("a file swapped for a FIFO is refused without blocking") {
        std::string error;
        REQUIRE_FALSE(copy_with_swap(
            [&] {
                fs::remove(preset);
                REQUIRE(::mkfifo(preset.c_str(), 0600) == 0);
            },
            error));
        REQUIRE(error.find("is not a regular file") != std::string::npos);
    }
}
#endif

TEST_CASE("Windows content paths retain their drive or share root", "[state][content]") {
    const auto check = [](std::wstring_view path, std::wstring_view anchor,
                          std::wstring_view relative = {}) {
        const auto actual = pulp::state::detail::split_windows_content_path(path);
        CHECK(actual.anchor == anchor);
        CHECK(actual.relative == relative);
    };
    check(LR"(C:\)", LR"(C:\)");
    check(LR"(d:\packs\one)", LR"(d:\)", LR"(packs\one)");
    check(LR"(\\server\share)", LR"(\\server\share)");
    check(LR"(\\server\share\)", LR"(\\server\share)");
    check(LR"(\\server\share\one)", LR"(\\server\share)", L"one");
    check(LR"(\\?\C:\)", LR"(\\?\C:\)");
    check(LR"(\\?\C:\one)", LR"(\\?\C:\)", L"one");
    check(LR"(\\?\UNC\server\share)", LR"(\\?\UNC\server\share)");
    check(LR"(\\?\unc\server\share\one)", LR"(\\?\unc\server\share)", L"one");
    check(LR"(C:one)", {});
    check(LR"(\\server\)", {});
    check(LR"(\\?\UNC\server)", {});
    check(LR"(\\.\C:\one)", {});
}

#ifdef _WIN32
TEST_CASE("Windows content input opens parent directories for traversal", "[state][content]") {
    using pulp::state::detail::content_input_access;
    CHECK(content_input_access(false) == (FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE));
    CHECK(content_input_access(true) == FILE_GENERIC_READ);
}

static void create_content_test_junction(const fs::path& junction, const fs::path& target) {
    struct MountPointData {
        DWORD tag;
        WORD data_length;
        WORD reserved;
        WORD substitute_offset;
        WORD substitute_length;
        WORD print_offset;
        WORD print_length;
    };
    static_assert(sizeof(MountPointData) == 16);

    REQUIRE(fs::create_directory(junction));
    const auto directory =
        ::CreateFileW(junction.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (directory == INVALID_HANDLE_VALUE)
        FAIL("Could not open the junction fixture. Win32 error " << ::GetLastError());
    const std::unique_ptr<void, decltype(&::CloseHandle)> handle(directory, &::CloseHandle);

    const auto print = fs::absolute(target).make_preferred().native();
    const auto substitute = LR"(\??\)" + print;
    const auto substitute_bytes = substitute.size() * sizeof(wchar_t);
    const auto print_bytes = print.size() * sizeof(wchar_t);
    const auto data_bytes = 4 * sizeof(WORD) + substitute_bytes + print_bytes + 2 * sizeof(wchar_t);
    REQUIRE(data_bytes + 8 <= MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    const MountPointData header{IO_REPARSE_TAG_MOUNT_POINT,
                                static_cast<WORD>(data_bytes),
                                0,
                                0,
                                static_cast<WORD>(substitute_bytes),
                                static_cast<WORD>(substitute_bytes + sizeof(wchar_t)),
                                static_cast<WORD>(print_bytes)};
    std::vector<std::byte> buffer(data_bytes + 8);
    std::memcpy(buffer.data(), &header, sizeof(header));
    std::memcpy(buffer.data() + sizeof(header), substitute.c_str(), substitute_bytes);
    std::memcpy(buffer.data() + sizeof(header) + header.print_offset, print.c_str(), print_bytes);

    DWORD returned = 0;
    const auto created =
        ::DeviceIoControl(handle.get(), FSCTL_SET_REPARSE_POINT, buffer.data(),
                          static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr);
    if (created == 0)
        FAIL("Could not create the junction fixture. Win32 error " << ::GetLastError());
}

TEST_CASE("content copy accepts regular Windows export directories and refuses junctions",
          "[state][content][links][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-copy-windows-junction");
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.junction", "0.1.0");
    const auto target = sandbox.root / "saved-presets";
    const auto dest = sandbox.root / "installed";
    const std::vector<std::string> exports = {"presets", "themes"};

    std::string error;
    REQUIRE(copy_content_pack_files(source, dest, exports, error));
    REQUIRE(read_text_file(dest / "presets" / "DropInit.json").find("Drop Init") !=
            std::string::npos);

    const auto presets = source / "presets";
    fs::rename(presets, target);
    create_content_test_junction(presets, target);

    error.clear();
    const bool copied = copy_content_pack_files(source, sandbox.root / "rejected", exports, error);
    REQUIRE(::RemoveDirectoryW(presets.c_str()) != 0);
    CHECK_FALSE(copied);
    CHECK(error.find("Symlinks are not allowed") != std::string::npos);
    CHECK_FALSE(fs::exists(sandbox.root / "rejected" / "presets" / "DropInit.json"));
}
#endif

TEST_CASE("runtime content installer refuses a missing or unsupported input without reading it",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-pinned-refusal");
    const auto data_root = sandbox.root / "user-data";
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};

    int reads = 0;
    set_content_preview_read_hook_for_testing([&] { ++reads; });
    const auto has = [](const std::vector<std::string>& issues, std::string_view text) {
        return std::any_of(issues.begin(), issues.end(), [&](const std::string& issue) {
            return issue.find(text) != std::string::npos;
        });
    };

    SECTION("a missing input is refused from its classification") {
        const auto installed =
            install_content_pack(sandbox.root / "absent.pulpcontent", manifest, data_root, true);
        REQUIRE_FALSE(installed.ok);
        REQUIRE(has(installed.issues, "missing-input"));
        REQUIRE(reads == 0);
    }
    SECTION("a bare manifest file is refused without reading it") {
        const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                      "dev.pulp.test.bare-manifest", "0.1.0");
        const auto installed =
            install_content_pack(source / "pulp.package.json", manifest, data_root, true);
        REQUIRE_FALSE(installed.ok);
        REQUIRE(has(installed.issues, "input-kind"));
        REQUIRE(reads == 0);
    }
    SECTION("an unsafe plugin id is refused before the archive is read") {
        const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                      "dev.pulp.test.unsafe-plugin", "0.1.0");
        const auto archive = write_content_pack_archive(sandbox.root / "p.pulpcontent", source);
        auto unsafe = manifest;
        unsafe.plugin_id = "../plugin";
        const auto installed = install_content_pack(archive, unsafe, data_root, true);
        REQUIRE_FALSE(installed.ok);
        REQUIRE(has(installed.issues, "invalid-plugin-id"));
        REQUIRE(reads == 0);
    }
    SECTION("positive control: an approved install of a real pack does read it") {
        const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                      "dev.pulp.test.read-control", "0.1.0");
        const auto installed = install_content_pack(source, manifest, data_root, true);
        REQUIRE(installed.ok);
        REQUIRE(reads >= 1);
    }
    set_content_preview_read_hook_for_testing({});
    REQUIRE_FALSE(
        fs::exists(data_root / "Content" / "dev.pulp.test.plugin" / "dev.pulp.test.bare-manifest"));
}

TEST_CASE("runtime content installer admits an archive before reading its manifest",
          "[state][preset][content][security]") {
    // An oversized manifest that is not even JSON: admitted from the central
    // directory first, it is refused by size, never inflated and parsed.
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-manifest-size");
    const auto data_root = sandbox.root / "user-data";
    const auto source = write_source_content_pack(sandbox.root / "incoming",
                                                  "dev.pulp.test.manifest-size", "0.1.0");
    write_text_file(source / "pulp.package.json",
                    std::string(std::size_t{1} << 20, ' ') + "{ not json");
    const auto archive = write_content_pack_archive(sandbox.root / "big.pulpcontent", source);
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1"};
    ContentInstallLimits limits;
    limits.max_entry_bytes = std::uint64_t{64} << 10;
    const auto refused_by_size = [](const std::vector<std::string>& issues) {
        const bool sized = std::any_of(issues.begin(), issues.end(), [](const std::string& i) {
            return i.rfind("archive-size:", 0) == 0 &&
                   i.find("pulp.package.json") != std::string::npos;
        });
        const bool parsed = std::any_of(issues.begin(), issues.end(), [](const std::string& i) {
            return i.find("invalid-json") != std::string::npos;
        });
        return sized && !parsed;
    };
    const auto preview = preview_content_pack_install(archive, manifest, data_root, limits);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(refused_by_size(preview.issues));
    const auto installed = install_content_pack(archive, manifest, data_root, true, limits);
    REQUIRE_FALSE(installed.ok);
    REQUIRE(refused_by_size(installed.issues));
    REQUIRE_FALSE(
        fs::exists(data_root / "Content" / "dev.pulp.test.plugin" / "dev.pulp.test.manifest-size"));
}

TEST_CASE("runtime content installer refuses a directory entry that folds onto another path",
          "[state][preset][content][security]") {
    pulp::test::PresetTestSandbox sandbox("pulp-content-runtime-folded-directory");
    const auto data_root = sandbox.root / "user-data";
    const auto source =
        write_source_content_pack(sandbox.root / "incoming", "dev.pulp.test.folded-dir", "0.1.0");
    ContentCapabilityManifest manifest;
    manifest.plugin_id = "dev.pulp.test.plugin";
    manifest.capabilities = {"content.presets.v1", "content.themes.v1"};
    manifest.content_kinds = {"presets", "themes"};

    SECTION("a `Presets` directory entry beside `presets/...` is refused") {
        const auto archive = write_content_pack_archive(sandbox.root / "folded.pulpcontent", source,
                                                        false, {}, {"Presets"});
        const auto installed = install_content_pack(archive, manifest, data_root, true);
        REQUIRE_FALSE(installed.ok);
        REQUIRE(
            std::any_of(installed.issues.begin(), installed.issues.end(), [](const std::string& i) {
                return i.find("more than one entry extracts to `Presets`") != std::string::npos;
            }));
        REQUIRE_FALSE(fs::exists(data_root / "Content" / "dev.pulp.test.plugin" /
                                 "dev.pulp.test.folded-dir"));
    }
    SECTION("positive control: a directory entry in the same case installs") {
        const auto archive = write_content_pack_archive(sandbox.root / "same.pulpcontent", source,
                                                        false, {}, {"presets"});
        const auto installed = install_content_pack(archive, manifest, data_root, true);
        for (const auto& issue : installed.issues)
            UNSCOPED_INFO(issue);
        REQUIRE(installed.ok);
    }
}
