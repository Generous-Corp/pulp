// JSON that is kept must be whole, or its writer must say that it is not: what
// each saver leaves behind when one memory request fails, for every request.
// This executable replaces operator new, which is why it is not part of a test
// group.

#include <pulp/host/graph_serializer.hpp>
#include <pulp/host/signal_graph.hpp>
#include <pulp/runtime/json_text.hpp>
#include <pulp/state/preset_manager.hpp>
#include <pulp/state/preset_metadata_store.hpp>
#include <pulp/state/properties_file.hpp>
#include <pulp/state/state_tree.hpp>
#include <pulp/state/store.hpp>

#include "preset_test_sandbox.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <new>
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
    for (const double d : {0.0, -0.0, 1.0, -2.5, 0.1, 1e-300, 1.7976931348623157e308, 3.0e15,
                           std::numeric_limits<double>::infinity(),
                           -std::numeric_limits<double>::infinity(),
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
    for (const auto& text : {std::string(), kLong, std::string("a\"\\\n\x01\xc3\xa9"),
                             std::string("\0hidden", 7)})
        CHECK(runtime::json_quoted(text) == choc::json::getEscapedQuotedString(text));
}

TEST_CASE("json_text is whole or throws when memory runs out", "[runtime][json-text]") {
    const auto value = everything();
    const auto whole = choc::json::toString(value, true);
    const auto text_or_thrown = [](auto&& make) {
        return [&make]() -> std::string {
            try {
                return make();
            } catch (const std::bad_alloc&) {
                return "thrown";
            }
        };
    };
    SECTION("a value") {
        const auto make = [&] { return runtime::json_text(value, true); };
        fail_each_request([] {}, text_or_thrown(make), [&](const std::string& got, bool failed) {
            CHECK(got == (failed ? "thrown" : whole));
        });
    }
    SECTION("a checked stream") {
        const auto make = [&] {
            runtime::CheckedTextStream out;
            for (int i = 0; i < 40; ++i)
                out << i << ' ' << 0.5f * static_cast<float>(i) << runtime::json_quoted(kLong);
            return out.str();
        };
        const auto good = make();
        fail_each_request([] {}, text_or_thrown(make), [&](const std::string& got, bool failed) {
            CHECK(got == (failed ? "thrown" : good));
        });
    }
}

TEST_CASE("choc::json::parse is whole or throws when memory runs out", "[runtime][json-text]") {
    const auto text = runtime::json_text(everything(), true);
    // Not always the same text: the smallest integer is read as a double.
    const auto whole = runtime::json_text(choc::json::parse(text), true);
    fail_each_request([] {},
                      [&]() -> std::string {
                          choc::value::Value read;
                          try {
                              read = choc::json::parse(text);
                          } catch (const std::bad_alloc&) {
                              return "thrown";
                          }
                          requests_until_failure = -1;
                          return runtime::json_text(read, true);
                      },
                      [&](const std::string& got, bool failed) {
                          CHECK(got == (failed ? "thrown" : whole));
                      });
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

TEST_CASE("preset favourites and tags survive an edit that runs out of memory",
          "[state][json-text]") {
    pulp::test::PresetTestSandbox folder("pulp-json-text");
    const auto path = folder.root / "presets.json";
    const auto good = [&] {
        state::PresetMetadataStore other(path);
        REQUIRE(other.load());
        REQUIRE(other.set_favourite(kLong + "1", true, "digest"));
        REQUIRE(other.add_tag(kLong + "2", kLong, "digest"));
        return read(path);
    }();
    fail_each_request(
        [&] { write(path, good); },
        [&] {
            // Empty, so that the file is the only place that has the other edits.
            bool saved = false;
            try {
                state::PresetMetadataStore presets(path);
                saved = presets.set_favourite(kLong + "3", true, "digest");
            } catch (const std::bad_alloc&) {
                // Making the store or the key, not the edit.
            }
            return saved;
        },
        [&](bool saved, bool failed) {
            CHECK((failed || saved));
            if (!saved && read(path) == good)
                return;
            state::PresetMetadataStore after(path);
            REQUIRE(after.load());
            CHECK(after.find(kLong + "1") != nullptr);
            CHECK(after.find(kLong + "2") != nullptr);
            CHECK(after.find(kLong + "3") != nullptr);
        });
}

TEST_CASE("a state tree is whole or throws when memory runs out", "[state][json-text]") {
    auto tree = state::StateTree::create("Root");
    tree->set("name", kLong);
    const auto whole = tree->to_json();
    fail_each_request([] {},
                      [&]() -> std::string {
                          try {
                              return tree->to_json();
                          } catch (const std::bad_alloc&) {
                              return "thrown";
                          }
                      },
                      [&](const std::string& got, bool failed) {
                          CHECK(got == (failed ? "thrown" : whole));
                      });
}

TEST_CASE("a graph document is whole or empty when memory runs out", "[host][json-text]") {
    host::SignalGraph graph;
    const auto in = graph.add_input_node(2, kLong + " in");
    const auto out = graph.add_output_node(2, kLong + " out");
    REQUIRE(graph.connect(in, 0, out, 0));
    const auto whole = host::GraphSerializer::to_json(graph);
    REQUIRE_FALSE(whole.empty());
    fail_each_request([] {}, [&] { return host::GraphSerializer::to_json(graph); },
                      [&](const std::string& got, bool failed) {
                          CHECK((got == whole || (failed && got.empty())));
                      });
}
