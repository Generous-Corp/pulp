// JSON that is kept must be whole, or its writer must say that it is not: what
// each saver leaves behind when one memory request fails, for every request.
// This executable replaces operator new, which is why it is not part of a test
// group.

#include "../core/host/src/graph_serializer_test_access.hpp"
#include <pulp/audio/sample_bank.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/format/standalone.hpp>
#include <pulp/host/graph_history.hpp>
#include <pulp/host/graph_serializer.hpp>
#include <pulp/host/plugin_identity.hpp>
#include <pulp/host/signal_graph.hpp>
#include <pulp/host/subgraph_persistence.hpp>
#include <pulp/runtime/json_text.hpp>
#include <pulp/signal/spectral_frame_codec.hpp>
#include <pulp/state/midi_learn_persistence.hpp>
#include <pulp/state/preset_library.hpp>
#include <pulp/state/preset_manager.hpp>
#include <pulp/state/preset_metadata_store.hpp>
#include <pulp/state/preset_program_map.hpp>
#include <pulp/state/properties_file.hpp>
#include <pulp/state/state_tree.hpp>
#include <pulp/state/store.hpp>

#include "preset_test_sandbox.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <locale>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace {
// Requests left before the one that fails; negative means none fails.
thread_local long requests_until_failure = -1;
thread_local bool request_failed = false;

void* allocate(std::size_t bytes) {
    if (requests_until_failure >= 0 && requests_until_failure-- == 0) {
        request_failed = true;
        throw std::bad_alloc();
    }
    if (void* memory = std::malloc(bytes == 0 ? 1 : bytes))
        return memory;
    throw std::bad_alloc();
}
} // namespace

void* operator new(std::size_t bytes) {
    return allocate(bytes);
}
void* operator new[](std::size_t bytes) {
    return allocate(bytes);
}
void operator delete(void* memory) noexcept {
    std::free(memory);
}
void operator delete[](void* memory) noexcept {
    std::free(memory);
}
void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}
void operator delete[](void* memory, std::size_t) noexcept {
    std::free(memory);
}

namespace {
namespace fs = std::filesystem;
using namespace pulp;

/// Runs @p attempt with the first memory request failing, then the second, and
/// so on until none does. @p check(result, failed) follows each attempt.
template <typename Prepare, typename Attempt, typename Check>
void fail_each_request(Prepare prepare, Attempt attempt, Check check) {
    int failures = 0;
    for (long n = 0;; ++n) {
        REQUIRE(n < 100000);
        prepare();
        request_failed = false;
        requests_until_failure = n;
        const auto result = attempt();
        requests_until_failure = -1;
        CAPTURE(n);
        check(result, request_failed);
        if (!request_failed)
            break;
        ++failures;
    }
    CHECK(failures > 3); // it did ask for memory
}

/// Calls @p make, and returns @p otherwise when it throws std::bad_alloc.
template <typename Result, typename Make> auto unless_thrown(Result otherwise, Make make) {
    return [=]() -> Result {
        try {
            return make();
        } catch (const std::bad_alloc&) {
            return otherwise;
        }
    };
}
const std::string kThrown = "thrown";

std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
void write(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

const std::string kLong = "a name too long to be kept inside a string object";

choc::value::Value everything() {
    auto inner = choc::value::createObject("Inner");
    inner.addMember("empty list", choc::value::createEmptyArray());
    inner.addMember("empty object", choc::value::createObject(""));
    inner.addMember("quote \" slash \\ line\nbell\a", "tab\t unit\x1f delete\x7f");
    inner.addMember("other scripts", "\xc3\xa9 \xe6\x97\xa5 \xf0\x9f\x8e\xb9");
    auto numbers = choc::value::createEmptyArray();
    for (const double d :
         {0.0, -0.0, 1.0, -2.5, 0.1, 1e-300, 1.7976931348623157e308, 3.0e15,
          std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
          std::numeric_limits<double>::quiet_NaN()})
        numbers.addArrayElement(d);
    numbers.addArrayElement(0.1f);
    numbers.addArrayElement(std::int32_t{-7});
    numbers.addArrayElement(std::numeric_limits<std::int64_t>::min());
    numbers.addArrayElement(std::numeric_limits<std::int64_t>::max());
    const float samples[] = {0.5f, -1.0f, 0.25f};
    auto root = choc::value::createObject("Root");
    root.addMember("inner", inner);
    root.addMember("numbers", numbers);
    root.addMember("vector", choc::value::createVector(samples, 3));
    root.addMember("yes", true);
    root.addMember("no", false);
    root.addMember("nothing", choc::value::Value());
    root.addMember("name", kLong);
    return root;
}
} // namespace

TEST_CASE("json_text writes what CHOC writes", "[runtime][json-text]") {
    const auto value = everything();
    for (const bool lines : {false, true}) {
        CHECK(runtime::json_text(value, lines) == choc::json::toString(value, lines));
        for (std::uint32_t i = 0; i < value.size(); ++i) {
            const auto member = value.getObjectMemberAt(i);
            CHECK(runtime::json_text(member.value, lines) ==
                  choc::json::toString(member.value, lines));
        }
    }
    for (const auto& text :
         {std::string(), kLong, std::string("a\"\\\n\x01\xc3\xa9"), std::string("\0hidden", 7)})
        CHECK(runtime::json_quoted(text) == choc::json::getEscapedQuotedString(text));
}

TEST_CASE("json_text is whole or throws when memory runs out", "[runtime][json-text]") {
    const auto value = everything();
    const auto whole = choc::json::toString(value, true);
    SECTION("a value") {
        const auto make = [&] { return runtime::json_text(value, true); };
        fail_each_request(
            [] {}, unless_thrown(kThrown, make),
            [&](const std::string& got, bool failed) { CHECK(got == (failed ? kThrown : whole)); });
    }
    SECTION("a checked stream") {
        const auto make = [&] {
            runtime::CheckedTextStream out;
            for (int i = 0; i < 40; ++i)
                out << i << ' ' << 0.5f * static_cast<float>(i) << runtime::json_quoted(kLong);
            return out.str();
        };
        const auto good = make();
        fail_each_request(
            [] {}, unless_thrown(kThrown, make),
            [&](const std::string& got, bool failed) { CHECK(got == (failed ? kThrown : good)); });
    }
}

TEST_CASE("choc::json::parse is whole or throws when memory runs out", "[runtime][json-text]") {
    const auto text = runtime::json_text(everything(), true);
    // Not always the same text: the smallest integer is read as a double.
    const auto whole = runtime::json_text(choc::json::parse(text), true);
    fail_each_request(
        [] {},
        unless_thrown(kThrown,
                      [&] {
                          const auto read = choc::json::parse(text);
                          requests_until_failure = -1;
                          return runtime::json_text(read, true);
                      }),
        [&](const std::string& got, bool failed) { CHECK(got == (failed ? kThrown : whole)); });
}

// Each saver below: with a good file on disk, a save during which one memory
// request fails must leave the good file or the complete new one, return
// normally, and return true only for the new one.

TEST_CASE("a settings file survives a save that runs out of memory", "[state][json-text]") {
    pulp::test::PresetTestSandbox folder("pulp-json-text");
    const auto path = folder.root / "settings.json";
    state::PropertiesFile settings;
    settings.set_string("first", kLong);
    settings.set_string("second \"quoted\"", kLong + kLong);
    REQUIRE(settings.save(path.string()));
    const auto fresh = read(path);
    const std::string good = "{\"kept\": \"yes\"}";
    fail_each_request([&] { write(path, good); }, [&] { return settings.save(); },
                      [&](bool saved, bool failed) {
                          const auto now = read(path);
                          CHECK((now == fresh || (now == good && !saved)));
                          CHECK((failed || saved));
                      });
}

TEST_CASE("a preset survives a save that runs out of memory", "[state][json-text]") {
    pulp::test::PresetTestSandbox folder("pulp-json-text");
    state::StateStore store;
    store.add_parameter({.id = 1, .name = kLong + " \"1\"", .range = {0.0f, 1.0f, 0.3f}});
    store.add_parameter({.id = 2, .name = kLong + " 2", .range = {0.0f, 1.0f, 0.7f}});
    state::PresetManager presets(store, "Pulp Test", "JSON Text");
    state::PresetMetadata about;
    about.author = kLong;
    about.description = kLong;
    about.tags = {kLong, "short"};
    REQUIRE(presets.save("Mine", "", about));
    const auto path = presets.user_presets_dir() / "Mine.json";
    const auto fresh = read(path);
    REQUIRE_FALSE(fresh.empty());
    const std::string good = "{\"schema\": 2, \"parameters\": {}}";
    fail_each_request([&] { write(path, good); }, [&] { return presets.save("Mine", "", about); },
                      [&](bool saved, bool failed) {
                          const auto now = read(path);
                          CHECK((now == fresh || (now == good && !saved)));
                          CHECK((failed || saved));
                      });
}

TEST_CASE("a state tree is whole or throws when memory runs out", "[state][json-text]") {
    auto tree = state::StateTree::create("Root");
    tree->set("name", kLong);
    const auto whole = tree->to_json();
    fail_each_request(
        [] {}, unless_thrown(kThrown, [&] { return tree->to_json(); }),
        [&](const std::string& got, bool failed) { CHECK(got == (failed ? kThrown : whole)); });
}

TEST_CASE("a graph document is whole or empty when memory runs out", "[host][json-text]") {
    host::SignalGraph graph;
    const auto in = graph.add_input_node(2, kLong + " in");
    const auto out = graph.add_output_node(2, kLong + " out");
    REQUIRE(graph.connect(in, 0, out, 0));
    const auto check = [](auto&& save) {
        const std::string whole = save();
        REQUIRE_FALSE(whole.empty());
        fail_each_request([] {}, save,
                          [&](const std::string& got, bool failed) {
                              CHECK((got == whole || (failed && got.empty())));
                          });
    };
    check([&] { return host::GraphSerializer::to_json(graph); });
    check([&] { return host::GraphSerializer::to_saved_document(graph); });
}

// A file that could not be read for want of memory may be good. Whatever is
// edited and saved afterwards, with memory to spare, must not cost its content.

TEST_CASE("settings that memory ran out for are not saved over", "[state][json-text]") {
    pulp::test::PresetTestSandbox folder("pulp-json-text");
    const auto path = folder.root / "settings.json";
    const auto name = path.string();
    const std::string good =
        "{\"kept\": \"" + kLong + "\", \"count\": 3, \"also kept\": \"" + kLong + "\"}";
    write(path, good);
    state::PropertiesFile settings;
    fail_each_request([&] { settings = {}; }, [&] { return settings.load(name); },
                      [&](bool loaded, bool failed) {
                          CHECK(loaded == !failed);
                          CHECK(settings.unread() == failed);
                          settings.set_string("new", "x");
                          CHECK(settings.save() == loaded);
                          CHECK(settings.save(path.string()) == loaded);
                          if (!loaded)
                              CHECK(read(path) == good);
                          // Reading it again puts an end to that.
                          REQUIRE(settings.load(path.string()));
                          CHECK(settings.get_string("kept") == kLong);
                          CHECK(settings.get_int("count") == 3);
                          CHECK(settings.save());
                          write(path, good);
                      });

    SECTION("a missing or invalid file is no reason to refuse") {
        CHECK_FALSE(settings.load((folder.root / "none.json").string()));
        CHECK(settings.save());
        write(path, "not settings");
        CHECK_FALSE(settings.load(path.string()));
        CHECK(settings.save());
    }
}

TEST_CASE("a standalone app's saved state survives a settings save without memory",
          "[format][json-text]") {
    using format::StandaloneApp;
    pulp::test::PresetTestSandbox folder("pulp-json-text");
    const std::string app = "Pulp JSON Text Test, a name that is not short";
    const auto path = fs::path(state::ApplicationProperties::user_settings_dir(app));
    REQUIRE(path.string().rfind(folder.root.string(), 0) == 0);
    const std::vector<std::uint8_t> before(200, 7), after(300, 9);
    REQUIRE(StandaloneApp::save_persisted_state(app, before));
    const auto good = read(path / "settings.json");

    format::StandaloneConfig config;
    config.audio_device_id = kLong;
    config.sample_rate = 96000;
    config.buffer_size = 1024;
    config.tempo_bpm = 137;
    SECTION("configuration") {
        REQUIRE(StandaloneApp::save_persisted_config(app, config));
        const auto fresh = read(path / "settings.json");
        REQUIRE(fresh != good);
        fail_each_request(
            [&] { write(path / "settings.json", good); },
            unless_thrown(false, [&] { return StandaloneApp::save_persisted_config(app, config); }),
            [&](bool saved, bool failed) {
                CHECK((failed || saved));
                CHECK(read(path / "settings.json") == (saved ? fresh : good));
                CHECK(StandaloneApp::load_persisted_state(app) == before);
                if (saved) {
                    const auto loaded = StandaloneApp::load_persisted_config(app);
                    CHECK(loaded.audio_device_id == config.audio_device_id);
                    CHECK(loaded.sample_rate == config.sample_rate);
                    CHECK(loaded.buffer_size == config.buffer_size);
                    CHECK(loaded.tempo_bpm == config.tempo_bpm);
                }
            });
    }
    SECTION("state") {
        fail_each_request(
            [&] { write(path / "settings.json", good); },
            unless_thrown(false, [&] { return StandaloneApp::save_persisted_state(app, after); }),
            [&](bool saved, bool failed) {
                CHECK((failed || saved));
                CHECK(StandaloneApp::load_persisted_state(app) == (saved ? after : before));
            });
    }

    // "Nothing saved" would let the app start clean and save over it.
    write(path / "settings.json", good);
    fail_each_request(
        [] {},
        unless_thrown(before,
                      [&] { return StandaloneApp::load_persisted_state(app).value_or(after); }),
        [&](const std::vector<std::uint8_t>& got, bool) { CHECK(got == before); });
}

namespace {
/// What the file holds, without the stamps.
std::string records_in(const fs::path& path) {
    state::PresetMetadataStore store(path);
    REQUIRE(store.load());
    std::string all = store.program_map_json() + "\n";
    for (const auto& r : store.records()) {
        all += r.key + "|" + r.display_name + (r.favourite ? "|favourite" : "|");
        for (const auto& tag : r.tags_add)
            all += "|" + tag;
        all += "\n";
    }
    return all;
}
} // namespace

TEST_CASE("a preset edit that runs out of memory leaves nothing half made", "[state][json-text]") {
    pulp::test::PresetTestSandbox folder("pulp-json-text");
    const auto path = folder.root / "presets.json";
    const std::string one = kLong + "1", two = kLong + "2", other = kLong + "3";
    using Store = state::PresetMetadataStore;
    {
        Store store(path);
        REQUIRE(store.set_favourite(one, true, "digest"));
        REQUIRE(store.add_tag(one, kLong, "digest"));
        REQUIRE(store.add_tag(two, kLong, "digest"));
        REQUIRE(store.set_program_map_json("{\"banks\": []}"));
    }
    const auto good = read(path);
    std::unique_ptr<Store> store;

    const auto check_edit = [&](bool loaded, auto&& edit) {
        const auto start = [&] {
            write(path, good);
            store = std::make_unique<Store>(path);
            if (loaded)
                REQUIRE(store->load());
        };
        // One more edit, with memory to spare, writes whatever the first one left.
        const auto file_after = [&] {
            REQUIRE(store->set_favourite(other, true, "digest"));
            return records_in(path);
        };
        start();
        const auto without = file_after();
        start();
        REQUIRE(edit(*store));
        const auto with = file_after();
        REQUIRE(with != without);
        fail_each_request(start, unless_thrown(false, [&] { return edit(*store); }),
                          [&](bool saved, bool failed) {
                              CHECK((failed || saved));
                              CHECK(file_after() == (saved ? with : without));
                          });
    };
    for (const bool loaded : {true, false}) {
        CAPTURE(loaded);
        check_edit(loaded, [&](Store& s) { return s.set_favourite(kLong + "4", true, "digest"); });
        check_edit(loaded, [&](Store& s) { return s.set_display_name(one, kLong, "digest"); });
        check_edit(loaded, [&](Store& s) { return s.add_tag(two, kLong + "!", "digest"); });
        check_edit(loaded, [&](Store& s) { return s.rekey(one, kLong + "4"); });
        check_edit(loaded, [&](Store& s) { return s.erase(two); });
        check_edit(loaded, [&](Store& s) {
            return s.set_program_map_json("{\"banks\": [], \"seen\": [\"" + kLong + "\"]}");
        });
    }

    // The same after a load that ran out of memory; then the next look finds it.
    write(path, good);
    const auto whole = records_in(path);
    fail_each_request([&] { store = std::make_unique<Store>(path); }, [&] { return store->load(); },
                      [&](bool ok, bool failed) {
                          CHECK(ok == !failed);
                          CHECK(store->unread() == failed);
                          CHECK(store->reload_if_changed() == failed);
                          CHECK_FALSE(store->unread());
                          CHECK(store->find(one) != nullptr);
                          REQUIRE(store->set_favourite(one, true, "digest"));
                          CHECK(records_in(path) == whole);
                      });

    // A store that has them already keeps them when it cannot read them again.
    REQUIRE(store->load());
    fail_each_request([] {}, [&] { return store->load(); },
                      [&](bool ok, bool failed) {
                          CHECK(ok == !failed);
                          CHECK(store->find(one) != nullptr);
                      });
}

TEST_CASE("program numbers survive a library that runs out of memory", "[state][json-text]") {
    pulp::test::PresetTestSandbox folder("pulp-json-text");
    const auto overlay = folder.root / "library" / "library.json";
    state::StateStore values;
    values.add_parameter({.id = 1, .name = "Level", .range = {0.0f, 1.0f, 0.5f}});
    state::PresetManager presets(values, "Pulp Test", "JSON Text");
    for (int i = 0; i < 4; ++i) {
        values.set_value(1, 0.2f * static_cast<float>(i));
        REQUIRE(presets.save("Preset " + std::to_string(i) + " " + kLong));
    }
    using Library = state::PresetLibrary;
    std::unique_ptr<Library> library;
    const auto key = [](int i) { return "user:Preset " + std::to_string(i) + " " + kLong; };
    const state::BankProgram kept{1, 50}, moved{1, 60};
    {
        Library first(presets, overlay);
        first.enable_program_map();
        REQUIRE(first.assign_program(kept, key(3)));
        REQUIRE(first.set_favourite(key(3), true));
        REQUIRE(first.add_tag(key(3), "original tag"));
        REQUIRE(first.program_of(key(1)));
    }
    const auto good = read(overlay);
    const auto number_in_file = [&](const std::string& of) {
        Library fresh(presets, overlay);
        return fresh.program_of(of);
    };
    const auto start = [&] {
        write(overlay, good);
        library = std::make_unique<Library>(presets, overlay);
    };
    const auto close = [&] {
        library.reset();
        write(overlay, good);
    };
    // To the end, or to where memory ran out.
    const auto open = unless_thrown(false, [&] {
        library = std::make_unique<Library>(presets, overlay);
        library->enable_program_map();
        return true;
    });

    SECTION("while it is opened") {
        fail_each_request(close, open, [&](bool, bool) {
            if (!library)
                return;
            // A change with memory to spare finds the numbers, and keeps them.
            CHECK(library->assign_program(moved, key(2)));
            CHECK(library->program_of(key(3)) == kept);
            CHECK(number_in_file(key(3)) == kept);
            CHECK(number_in_file(key(2)) == moved);
            CHECK(library->program_map_enabled());
        });
    }
    SECTION("while it is looked through again") {
        // Another instance has moved the preset since.
        start();
        REQUIRE(library->assign_program(moved, key(3)));
        const auto newer = read(overlay);
        const auto refresh = [&] {
            library->refresh();
            return true;
        };
        fail_each_request(
            [&] {
                start();
                library->enable_program_map();
                write(overlay, newer);
            },
            unless_thrown(false, refresh),
            [&](bool, bool) {
                CHECK(library->set_bank_name(1, "Mine"));
                CHECK(number_in_file(key(3)) == moved);
                library->refresh();
                CHECK(library->program_of(key(3)) == moved);
            });
    }
    SECTION("while it is edited") {
        const auto check_edit = [&](auto&& edit) {
            start();
            REQUIRE(edit(*library));
            const auto changed = library->program_map().to_json();
            start();
            const auto unchanged = library->program_map().to_json();
            REQUIRE(changed != unchanged);
            fail_each_request(start, unless_thrown(false, [&] { return edit(*library); }),
                              [&](bool done, bool failed) {
                                  CHECK((failed || done));
                                  const auto expected = done ? changed : unchanged;
                                  CHECK(library->program_map().to_json() == expected);
                                  CHECK(library->set_favourite(key(0), true));
                                  Library fresh(presets, overlay);
                                  CHECK(fresh.program_map().to_json() == expected);
                              });
        };
        check_edit([&](Library& l) { return l.assign_program(moved, key(3)); });
        check_edit([&](Library& l) { return l.clear_program(kept); });
        check_edit([&](Library& l) { return l.set_bank_name(1, kLong); });
        check_edit([&](Library& l) { return l.renumber_bank(1, 7); });
    }
    SECTION("while a renamed preset is found again") {
        const auto renamed = "user:" + kLong + " renamed";
        fs::rename(presets.user_presets_dir() / ("Preset 3 " + kLong + ".json"),
                   presets.user_presets_dir() / (kLong + " renamed.json"));
        const auto open_without_recovery = unless_thrown(false, [&] {
            library = std::make_unique<Library>(presets, overlay);
            return true;
        });
        fail_each_request(close, open_without_recovery, [&](bool, bool) {
            if (!library)
                library = std::make_unique<Library>(presets, overlay);
            // Edit immediately, before either explicit refresh or program-map enable.
            REQUIRE(library->set_display_name(renamed, "Renamed and edited"));
            Library reopened(presets, overlay);
            CHECK(reopened.program_of(renamed) == kept);
            const auto persisted = reopened.find(renamed);
            REQUIRE(persisted);
            CHECK(persisted->favourite);
            CHECK(persisted->display_name == "Renamed and edited");
            CHECK(std::find(persisted->tags.begin(), persisted->tags.end(), "original tag") !=
                  persisted->tags.end());
            library->enable_program_map();
            library->refresh();
            CHECK(library->program_of(renamed) == kept);
            const auto found = library->find(renamed);
            REQUIRE(found);
            CHECK(found->favourite);
        });
    }
}

TEST_CASE("a late look at the program map leaves another preset's edits alone",
          "[state][json-text]") {
    pulp::test::PresetTestSandbox folder("pulp-json-text");
    const auto overlay = folder.root / "library.json";
    state::StateStore values;
    values.add_parameter({.id = 1, .name = "Level", .range = {0.0f, 1.0f, 0.5f}});
    state::PresetManager here(values, "Pulp Test", "JSON Text"),
        there(values, "Pulp Test", "JSON Text");
    REQUIRE(here.save("Plain"));
    values.set_value(1, 0.25f);
    REQUIRE(here.save("Other"));
    const state::BankProgram number{0, 7};
    using Library = state::PresetLibrary;
    {
        Library first(here, overlay);
        REQUIRE(first.set_favourite("user:Other", true));
    }
    const auto good = read(overlay);
    std::unique_ptr<Library> library;
    const auto open = [&] {
        library = std::make_unique<Library>(here, overlay);
        return true;
    };
    const auto refresh = [&] {
        library->refresh();
        return true;
    };
    const bool while_refreshing = GENERATE(false, true);
    CAPTURE(while_refreshing);
    fail_each_request(
        [&] {
            library.reset();
            std::error_code ec;
            fs::remove(here.user_presets_dir() / "Copy.json", ec);
            write(overlay, good);
            if (while_refreshing)
                open();
        },
        while_refreshing ? unless_thrown(false, std::function<bool()>(refresh))
                         : unless_thrown(false, std::function<bool()>(open)),
        [&](bool, bool) {
            if (!library)
                return;
            // Another instance saves a preset with the values of "Plain".
            values.set_value(1, 0.5f);
            REQUIRE(there.save("Copy"));
            {
                Library other(there, overlay);
                REQUIRE(other.set_favourite("user:Copy", true));
                REQUIRE(other.assign_program(number, "user:Copy"));
            }
            library->set_bank_name(0, "Mine");
            Library after(there, overlay);
            CHECK(after.program_of("user:Copy") == number);
            CHECK_FALSE(after.program_of("user:Plain"));
            CHECK(after.find("user:Copy")->favourite);
            CHECK_FALSE(after.find("user:Plain")->favourite);
        });
}

TEST_CASE("a program map is whole or throws when memory runs out", "[state][json-text]") {
    state::ProgramMap map;
    REQUIRE(map.assign({0, 3}, kLong + "1"));
    REQUIRE(map.assign({5, 90}, kLong + "2"));
    REQUIRE(map.set_bank_name(5, kLong));
    const auto whole = map.to_json();
    const auto check = [&](const std::string& got, bool failed) {
        CHECK((got == whole || (failed && got == kThrown)));
    };
    const auto save = [&] { return map.to_json(); };
    fail_each_request([] {}, unless_thrown(kThrown, save), check);
    const auto load = [&]() -> std::string {
        const auto got = state::ProgramMap::from_json(whole);
        requests_until_failure = -1;
        return got ? got->to_json() : "not a program map";
    };
    fail_each_request([] {}, unless_thrown(kThrown, load), check);
}

TEST_CASE("a sample bank says so when memory runs out", "[audio][json-text]") {
    using audio::SampleBankStatus;
    audio::SampleBankManifest bank;
    bank.id = "org.pulp.a-bank-with-an-identifier-that-is-not-short";
    bank.name = kLong;
    bank.extensions_json = "{\"org.pulp.test\": \"" + kLong + "\"}";
    const auto whole = audio::write_sample_bank_json(bank);
    CAPTURE(whole.field_path);
    REQUIRE(whole.status == SampleBankStatus::ok);
    const auto check = [&](const auto& got, bool failed) {
        CHECK((got.status == SampleBankStatus::ok ||
               (failed && got.status == SampleBankStatus::resource_limit_exceeded)));
    };
    fail_each_request([] {}, [&] { return audio::write_sample_bank_json(bank); },
                      [&](const audio::SampleBankWriteResult& got, bool failed) {
                          check(got, failed);
                          if (got.status == SampleBankStatus::ok)
                              CHECK(got.json == whole.json);
                      });
    audio::SampleBankParseResult thrown;
    thrown.status = SampleBankStatus::resource_limit_exceeded;
    fail_each_request(
        [] {}, unless_thrown(thrown, [&] { return audio::parse_sample_bank_json(whole.json); }),
        [&](const audio::SampleBankParseResult& got, bool failed) {
            check(got, failed);
            if (got.status == SampleBankStatus::ok)
                CHECK(got.manifest.extensions_json == "{\"org.pulp.test\": \"" + kLong + "\"}");
        });
}

namespace {
struct GroupedDigits : std::numpunct<char> {
    char do_thousands_sep() const override {
        return ',';
    }
    std::string do_grouping() const override {
        return "\3";
    }
};
struct ScopedLocale {
    std::locale before = std::locale();
    ScopedLocale() {
        std::locale::global(std::locale(before, new GroupedDigits));
    }
    ~ScopedLocale() {
        std::locale::global(before);
    }
};
} // namespace

TEST_CASE("JSON numbers ignore a host's digit grouping", "[runtime][json-text]") {
    ScopedLocale locale;
    std::ostringstream control;
    control << 1234567;
    REQUIRE(control.str() == "1,234,567");
    auto value = choc::value::createObject("");
    value.addMember("integer", std::int64_t{1234567});
    value.addMember("real", 12345.5);
    const auto json = runtime::json_text(value);
    const auto parsed = choc::json::parse(json);
    CHECK(parsed["integer"].getInt64() == 1234567);
    CHECK(parsed["real"].getFloat64() == 12345.5);
    runtime::CheckedTextStream text;
    text << 1234567 << ' ' << 12345.5;
    CHECK(text.str() == "1234567 12345.5");
}

TEST_CASE("MIDI and plugin identity writers return whole text or throw",
          "[state][host][json-text]") {
    const std::vector<state::MidiMapping> mappings = {
        {.source = {.channel = 3, .number = 74}, .id = 12345},
        {.source = {.channel = 7, .number = 21}, .id = 67890}};
    const auto evidence = host::PluginIdentityEvidence::declared(
        {.format = "clap", .descriptor_id = "org.pulp.\"quoted\".long-plugin-identity"},
        host::PluginIdentityOrigin::authored_assertion, kLong,
        {.sha256 = std::string(64, 'a'), .byte_length = 1234567, .descriptor_version = kLong});
    const auto check = [&](auto make) {
        const auto whole = make();
        REQUIRE_FALSE(whole.empty());
        fail_each_request(
            [] {}, unless_thrown(kThrown, make),
            [&](const std::string& got, bool failed) { CHECK(got == (failed ? kThrown : whole)); });
    };
    check([&] { return state::midi_mappings_to_json(mappings); });
    check([&] { return host::serialize_plugin_identity_evidence(evidence); });
    check([&] {
        return std::get<host::CanonicalPluginIdentity>(host::canonical_plugin_identity(evidence))
            .bytes;
    });
}

TEST_CASE("graph comparison and migration refuse incomplete text", "[host][json-text]") {
    host::SignalGraph graph;
    graph.add_gain_node(kLong);
    const auto before = host::GraphSerializer::to_saved_document(graph);
    const auto legacy = host::GraphSerializerTestAccess::legacy_v6_saved_document(graph);
    REQUIRE_FALSE(legacy.empty());
    fail_each_request(
        [] {},
        unless_thrown(
            std::string(),
            [&] { return host::GraphSerializerTestAccess::legacy_v6_saved_document(graph); }),
        [&](const std::string& got, bool failed) {
            CHECK((got == legacy || (failed && got.empty())));
        });
    const auto migrated = host::GraphSerializer::migrate_saved_document(legacy);
    REQUIRE(migrated.ok());
    REQUIRE(migrated.migrated);
    graph.add_gain_node(kLong + "second");
    const auto after = host::GraphSerializer::to_saved_document(graph);
    for (const auto& other : {before, after}) {
        const auto whole = host::diff_graph_documents(before, other);
        REQUIRE(whole.ok());
        CHECK(whole.equal() == (other == before));
        fail_each_request([] {}, [&] { return host::diff_graph_documents(before, other); },
                          [&](const auto& got, bool failed) {
                              if (got.ok()) {
                                  CHECK(got.equal() == whole.equal());
                                  CHECK(got.before_digest == whole.before_digest);
                                  CHECK(got.after_digest == whole.after_digest);
                                  CHECK(got.nodes_added == whole.nodes_added);
                              } else {
                                  CHECK(failed);
                              }
                          });
    }
    fail_each_request([] {}, [&] { return host::GraphSerializer::migrate_saved_document(legacy); },
                      [&](const auto& got, bool failed) {
                          if (got.ok()) {
                              CHECK(got.migrated);
                              CHECK(got.document == migrated.document);
                              CHECK(got.identity_map == migrated.identity_map);
                          } else {
                              CHECK(failed);
                              CHECK(got.document.empty());
                          }
                      });
}

TEST_CASE("spectral and subgraph writers never return truncated documents", "[host][json-text]") {
    const auto check = [](auto save) {
        const auto whole = save();
        REQUIRE_FALSE(whole.empty());
        REQUIRE(choc::json::parse(whole).isObject());
        fail_each_request([] {}, unless_thrown(std::string(), save),
                          [&](const std::string& got, bool failed) {
                              CHECK((got == whole || (failed && got.empty())));
                          });
    };
    SECTION("spectral") {
        host::SignalGraph graph;
        const auto shape = *host::SpectralIdentity::make(256, 64, 1, 48000).value;
        const signal::SpectralStreamGeometry geometry{256, 64, 1, 48000};
        auto stream = signal::make_spectral_stream(geometry, 4);
        REQUIRE(stream);
        const auto asset = signal::encode_spectral_stream(*stream.value);
        REQUIRE(asset);
        const auto input = graph.add_input_node(1, "control");
        const auto source = graph.add_spectral_asset_morph_v1(
            asset.value->view(), asset.value->view(), 64, kLong + "asset");
        REQUIRE(source);
        const auto stage = graph.add_spectral_stage(
            shape, *host::QualifiedSpectralStage::identity_v1(shape).value, kLong);
        REQUIRE(stage);
        const auto synthesis = graph.add_spectral_synthesis(shape, "synthesis");
        REQUIRE(synthesis);
        const auto output = graph.add_output_node(1, "audio");
        REQUIRE(graph.connect(graph.node(input)->out("audio"), source.value->morph));
        REQUIRE(graph.connect(source.value->frames, stage.value->frames_in));
        REQUIRE(graph.connect(stage.value->frames_out, synthesis.value->frames));
        REQUIRE(graph.connect(synthesis.value->audio[0], graph.node(output)->in("audio")));
        check([&] { return host::GraphSerializer::to_saved_document(graph); });
        check([&] { return host::GraphSerializer::to_json(graph); });
    }
    SECTION("subgraph") {
        host::SignalGraph graph;
        host::SubgraphTemplate definition;
        definition.identity = kLong;
        definition.nodes = {{"amp", host::NodeType::Gain, 1, 1.0f}};
        definition.exposed_ports = {{"input", "amp", 0, false, host::PortKind::Audio},
                                    {"output", "amp", 0, true, host::PortKind::Audio}};
        definition.parameters = {{"gain", "amp", 1.0f, 0.0f, 2.0f}};
        const auto expanded = host::instantiate_subgraph(graph, definition, kLong + "instance");
        REQUIRE(expanded);
        const std::vector<host::SubgraphInstance> instances{expanded.instance};
        check([&] { return host::to_saved_subgraph_document(graph, instances); });
    }
}

namespace pulp::format {
struct StandaloneRenderTestAccess {
    static void prepare_persistence(StandaloneApp& app, std::unique_ptr<Processor> processor) {
        app.processor_ = std::move(processor);
        app.processor_->define_parameters(app.store_);
    }
    static void restore(StandaloneApp& app) {
        app.restore_persisted_state();
    }
};
} // namespace pulp::format

namespace {
class PersistenceProcessor : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor descriptor;
        descriptor.name = "JSONStartup";
        return descriptor;
    }
    void define_parameters(state::StateStore& store) override {
        store.add_parameter({.id = 1, .name = "Gain", .range = {0.0f, 1.0f, 0.5f}});
    }
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const format::ProcessContext&) override {}
};
} // namespace

TEST_CASE("startup state read failure disables later persistence", "[format][json-text]") {
    pulp::test::PresetTestSandbox folder("pulp-json-startup");
    const auto path =
        fs::path(state::ApplicationProperties::user_settings_dir("JSONStartup")) / "settings.json";
    format::StandaloneApp app([]() -> std::unique_ptr<format::Processor> {
        return std::make_unique<PersistenceProcessor>();
    });
    format::StandaloneRenderTestAccess::prepare_persistence(
        app, std::make_unique<PersistenceProcessor>());
    const auto before = format::plugin_state_io::serialize(app.state(), *app.processor());
    REQUIRE(format::StandaloneApp::save_persisted_state("JSONStartup", before));
    const auto good = read(path);
    format::StandaloneConfig config;
    config.persist_settings = true;
    config.persist_plugin_state = true;
    config.state_save_debounce_ms = 0;
    app.set_config(config);

    // Locate the load boundary without depending on descriptor allocation counts.
    requests_until_failure = 100000;
    const std::string name = app.processor()->descriptor().name;
    const auto descriptor_requests = 100000 - requests_until_failure;
    requests_until_failure = -1;
    REQUIRE(name == "JSONStartup");
    request_failed = false;
    requests_until_failure = descriptor_requests;
    format::StandaloneRenderTestAccess::restore(app);
    requests_until_failure = -1;
    REQUIRE(request_failed);
    CHECK_FALSE(app.plugin_state_persistence_active());
    app.state().set_value(1, 0.9f);
    CHECK_FALSE(app.save_plugin_state_now());
    app.service_state_persistence();
    app.service_state_persistence(std::chrono::steady_clock::now() + std::chrono::seconds(20));
    CHECK(app.plugin_state_save_count() == 0);
    CHECK(read(path) == good);

    // A normal read activates persistence and can write a later edit.
    format::StandaloneRenderTestAccess::restore(app);
    REQUIRE(app.plugin_state_persistence_active());
    CHECK(app.state().get_value(1) == 0.5f);
    app.state().set_value(1, 0.2f);
    REQUIRE(app.save_plugin_state_now());
    CHECK(read(path) != good);
}
