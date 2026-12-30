#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <pulp/state/cached_property.hpp>
#include <pulp/state/state_tree.hpp>
#include <pulp/state/state_tree_sync.hpp>

using namespace pulp::state;
using Catch::Matchers::WithinAbs;

static const PropertyArray& require_array(const PropertyValue& value) {
    auto* array = get_property_array(value);
    REQUIRE(array != nullptr);
    return *array;
}

static const PropertyObject& require_object(const PropertyValue& value) {
    auto* object = get_property_object(value);
    REQUIRE(object != nullptr);
    return *object;
}

// ── Basic property operations ───────────────────────────────────────────

TEST_CASE("StateTree create and type name", "[state][tree]") {
    auto tree = StateTree::create("oscillator");
    REQUIRE(tree->type_name() == "oscillator");
}

TEST_CASE("StateTree set and get properties", "[state][tree]") {
    auto tree = StateTree::create("params");

    tree->set("name", std::string("Gain"));
    tree->set("value", 0.75);
    tree->set("enabled", true);
    tree->set("index", int64_t(3));

    REQUIRE(tree->get_string("name") == "Gain");
    REQUIRE_THAT(tree->get_double("value"), WithinAbs(0.75, 1e-5));
    REQUIRE(tree->get_bool("enabled") == true);
    REQUIRE(tree->get_int("index") == 3);
}

TEST_CASE("StateTree get with defaults", "[state][tree]") {
    auto tree = StateTree::create("test");

    REQUIRE(tree->get_string("missing", "default") == "default");
    REQUIRE(tree->get_int("missing", 42) == 42);
    REQUIRE_THAT(tree->get_double("missing", 3.14), WithinAbs(3.14, 1e-5));
    REQUIRE(tree->get_bool("missing", true) == true);
}

TEST_CASE("StateTree typed getters keep defaults for mismatched property types",
          "[state][tree]") {
    auto tree = StateTree::create("test");
    tree->set("as_string", std::string("123"));
    tree->set("as_bool", true);
    tree->set("as_int", int64_t(9));
    tree->set("as_double", 1.25);

    REQUIRE(tree->get_int("as_string", 77) == 77);
    REQUIRE(tree->get_bool("as_string", true));
    REQUIRE(tree->get_string("as_int", "fallback") == "fallback");
    REQUIRE_THAT(tree->get_double("as_int", 0.0), WithinAbs(9.0, 1e-9));
    REQUIRE(tree->get_int("as_double", 44) == 44);
    REQUIRE(tree->get_bool("as_int", false) == false);
    REQUIRE(tree->get_bool("as_bool", false) == true);
}

TEST_CASE("StateTree typed getters fall back on mismatched property types",
          "[state][tree]") {
    auto tree = StateTree::create("test");
    tree->set("bool_value", true);
    tree->set("int_value", int64_t(9));
    tree->set("double_value", 2.5);
    tree->set("string_value", std::string("text"));

    REQUIRE(tree->get_bool("string_value", true));
    REQUIRE(tree->get_int("double_value", 42) == 42);
    REQUIRE_THAT(tree->get_double("int_value", -1.0), WithinAbs(9.0, 1e-5));
    REQUIRE(tree->get_string("bool_value", "fallback") == "fallback");
}

TEST_CASE("StateTree has and remove", "[state][tree]") {
    auto tree = StateTree::create("test");
    tree->set("key", std::string("value"));

    REQUIRE(tree->has("key"));
    REQUIRE_FALSE(tree->has("other"));

    tree->remove("key");
    REQUIRE_FALSE(tree->has("key"));
}

TEST_CASE("StateTree property names", "[state][tree]") {
    auto tree = StateTree::create("test");
    tree->set("b", int64_t(2));
    tree->set("a", int64_t(1));

    auto names = tree->property_names();
    REQUIRE(names.size() == 2);
    // std::map orders alphabetically
    REQUIRE(names[0] == "a");
    REQUIRE(names[1] == "b");
}

// ── Children ────────────────────────────────────────────────────────────

TEST_CASE("StateTree add and access children", "[state][tree]") {
    auto root = StateTree::create("synth");
    auto osc = StateTree::create("oscillator");
    auto filter = StateTree::create("filter");

    root->add_child(osc);
    root->add_child(filter);

    REQUIRE(root->child_count() == 2);
    REQUIRE(root->child(0)->type_name() == "oscillator");
    REQUIRE(root->child(1)->type_name() == "filter");
    REQUIRE(osc->parent() == root.get());
}

TEST_CASE("StateTree find children by type", "[state][tree]") {
    auto root = StateTree::create("plugin");
    root->add_child(StateTree::create("param"));
    root->add_child(StateTree::create("param"));
    root->add_child(StateTree::create("bus"));

    auto params = root->find_children("param");
    REQUIRE(params.size() == 2);

    auto bus = root->find_child("bus");
    REQUIRE(bus != nullptr);
    REQUIRE(bus->type_name() == "bus");

    REQUIRE(root->find_child("nonexistent") == nullptr);
}

TEST_CASE("StateTree remove child by index", "[state][tree]") {
    auto root = StateTree::create("root");
    root->add_child(StateTree::create("a"));
    root->add_child(StateTree::create("b"));
    root->add_child(StateTree::create("c"));

    root->remove_child(1);
    REQUIRE(root->child_count() == 2);
    REQUIRE(root->child(0)->type_name() == "a");
    REQUIRE(root->child(1)->type_name() == "c");
}

TEST_CASE("StateTree child access and removal ignore invalid indexes",
          "[state][tree]") {
    auto root = StateTree::create("root");
    root->add_child(StateTree::create("a"));

    int removed_count = 0;
    root->add_child_removed_listener(
        [&](StateTree&, StateTree&, int) { removed_count++; });

    REQUIRE(root->child(-1) == nullptr);
    REQUIRE(root->child(1) == nullptr);
    root->remove_child(-1);
    root->remove_child(99);
    REQUIRE(root->child_count() == 1);
    REQUIRE(removed_count == 0);
}

TEST_CASE("StateTree child removal ignores invalid inputs and clears parent",
          "[state][tree]") {
    auto root = StateTree::create("root");
    auto child = StateTree::create("child");
    auto stranger = StateTree::create("stranger");

    root->add_child(child);
    REQUIRE(child->parent() == root.get());

    root->remove_child(-1);
    root->remove_child(99);
    root->remove_child(stranger.get());
    root->remove_child(static_cast<StateTree*>(nullptr));

    REQUIRE(root->child_count() == 1);
    REQUIRE(child->parent() == root.get());

    root->remove_child(child.get());
    REQUIRE(root->child_count() == 0);
    REQUIRE(child->parent() == nullptr);
}

TEST_CASE("StateTree insert child at index", "[state][tree]") {
    auto root = StateTree::create("root");
    root->add_child(StateTree::create("a"));
    root->add_child(StateTree::create("c"));

    root->insert_child(1, StateTree::create("b"));
    REQUIRE(root->child_count() == 3);
    REQUIRE(root->child(1)->type_name() == "b");
}

TEST_CASE("StateTree insert at end and missing child pointer removal are stable",
          "[state][tree]") {
    auto root = StateTree::create("root");
    auto missing = StateTree::create("missing");

    root->add_child(StateTree::create("a"));
    root->insert_child(root->child_count(), StateTree::create("b"));
    root->remove_child(missing.get());

    REQUIRE(root->child_count() == 2);
    REQUIRE(root->child(0)->type_name() == "a");
    REQUIRE(root->child(1)->type_name() == "b");
    REQUIRE(missing->parent() == nullptr);
}

TEST_CASE("StateTree child insertion clamps invalid indexes and skips null children",
          "[state][tree]") {
    auto root = StateTree::create("root");
    root->add_child(nullptr);
    root->insert_child(10, nullptr);
    REQUIRE(root->child_count() == 0);

    root->insert_child(-10, StateTree::create("first"));
    root->insert_child(99, StateTree::create("last"));

    REQUIRE(root->child_count() == 2);
    REQUIRE(root->child(0)->type_name() == "first");
    REQUIRE(root->child(1)->type_name() == "last");
}

TEST_CASE("StateTree reparenting detaches children from the old parent",
          "[state][tree]") {
    auto old_parent = StateTree::create("old");
    auto new_parent = StateTree::create("new");
    auto sibling = StateTree::create("sibling");
    auto child = StateTree::create("child");

    int old_removed_count = 0;
    old_parent->add_child_removed_listener(
        [&](StateTree&, StateTree& removed, int index) {
            REQUIRE(&removed == child.get());
            REQUIRE(index == 0);
            ++old_removed_count;
        });

    old_parent->add_child(child);
    old_parent->add_child(sibling);
    REQUIRE(old_parent->child_count() == 2);

    new_parent->add_child(child);

    REQUIRE(old_removed_count == 1);
    REQUIRE(old_parent->child_count() == 1);
    REQUIRE(old_parent->child(0) == sibling);
    REQUIRE(new_parent->child_count() == 1);
    REQUIRE(new_parent->child(0) == child);
    REQUIRE(child->parent() == new_parent.get());
}

TEST_CASE("StateTree insert reparents children at the requested new index",
          "[state][tree]") {
    auto old_parent = StateTree::create("old");
    auto new_parent = StateTree::create("new");
    auto first = StateTree::create("first");
    auto moved = StateTree::create("moved");
    auto last = StateTree::create("last");

    old_parent->add_child(moved);
    new_parent->add_child(first);
    new_parent->add_child(last);

    new_parent->insert_child(1, moved);

    REQUIRE(old_parent->child_count() == 0);
    REQUIRE(new_parent->child_count() == 3);
    REQUIRE(new_parent->child(0) == first);
    REQUIRE(new_parent->child(1) == moved);
    REQUIRE(new_parent->child(2) == last);
    REQUIRE(moved->parent() == new_parent.get());
}

TEST_CASE("StateTree child insertion listeners observe clamped indexes",
          "[state][tree]") {
    auto root = StateTree::create("root");
    std::vector<int> indexes;
    std::vector<std::string> names;

    root->add_child_added_listener(
        [&](StateTree&, StateTree& child, int index) {
            indexes.push_back(index);
            names.push_back(child.type_name());
        });

    root->insert_child(-10, StateTree::create("first"));
    root->insert_child(99, StateTree::create("last"));

    REQUIRE(indexes == std::vector<int>{0, 1});
    REQUIRE(names == std::vector<std::string>{"first", "last"});
    REQUIRE(root->child(0)->type_name() == "first");
    REQUIRE(root->child(1)->type_name() == "last");
}

// ── Listeners ───────────────────────────────────────────────────────────

TEST_CASE("StateTree property change listener", "[state][tree]") {
    auto tree = StateTree::create("test");

    std::string changed_prop;
    tree->add_listener([&](StateTree&, std::string_view prop, const PropertyValue&, const PropertyValue&) {
        changed_prop = std::string(prop);
    });

    tree->set("volume", 0.5);
    REQUIRE(changed_prop == "volume");
}

TEST_CASE("StateTree property listener receives old and new values",
          "[state][tree]") {
    auto tree = StateTree::create("test");
    std::vector<PropertyValue> old_values;
    std::vector<PropertyValue> new_values;

    tree->add_listener(
        [&](StateTree&, std::string_view, const PropertyValue& old_val,
            const PropertyValue& new_val) {
            old_values.push_back(old_val);
            new_values.push_back(new_val);
        });

    tree->set("gain", 0.25);
    tree->set("gain", 0.5);

    REQUIRE(old_values.size() == 2);
    REQUIRE(std::holds_alternative<std::monostate>(old_values[0]));
    REQUIRE_THAT(std::get<double>(new_values[0]), WithinAbs(0.25, 1e-9));
    REQUIRE_THAT(std::get<double>(old_values[1]), WithinAbs(0.25, 1e-9));
    REQUIRE_THAT(std::get<double>(new_values[1]), WithinAbs(0.5, 1e-9));
}

TEST_CASE("StateTree remove emits property callbacks with a cleared value",
          "[state][tree]") {
    auto tree = StateTree::create("test");
    tree->set("name", std::string("before"));

    std::string changed_prop;
    PropertyValue old_value;
    PropertyValue new_value;
    int count = 0;
    tree->add_listener([&](StateTree&, std::string_view prop,
                           const PropertyValue& old_val,
                           const PropertyValue& next_val) {
        changed_prop = std::string(prop);
        old_value = old_val;
        new_value = next_val;
        count++;
    });

    tree->remove("name");
    tree->remove("missing");
    REQUIRE(count == 1);
    REQUIRE(changed_prop == "name");
    REQUIRE(std::get<std::string>(old_value) == "before");
    REQUIRE(std::holds_alternative<std::monostate>(new_value));
    REQUIRE_FALSE(tree->has("name"));
}

TEST_CASE("StateTree child added listener", "[state][tree]") {
    auto root = StateTree::create("root");

    int added_count = 0;
    root->add_child_added_listener([&](StateTree&, StateTree&, int) {
        added_count++;
    });

    root->add_child(StateTree::create("a"));
    root->add_child(StateTree::create("b"));
    REQUIRE(added_count == 2);
}

TEST_CASE("StateTree child listener removal stops callbacks", "[state][tree]") {
    auto root = StateTree::create("root");
    auto first = StateTree::create("first");
    root->add_child(first);

    int added_count = 0;
    int removed_count = 0;
    int added_id = root->add_child_added_listener(
        [&](StateTree&, StateTree&, int) { added_count++; });
    int removed_id = root->add_child_removed_listener(
        [&](StateTree&, StateTree&, int) { removed_count++; });

    root->add_child(StateTree::create("second"));
    root->remove_child(first.get());
    REQUIRE(added_count == 1);
    REQUIRE(removed_count == 1);

    root->remove_child_added_listener(added_id);
    root->remove_child_removed_listener(removed_id);
    root->add_child(StateTree::create("third"));
    root->remove_child(0);

    REQUIRE(added_count == 1);
    REQUIRE(removed_count == 1);
}

TEST_CASE("StateTree removing missing listener ids is a no-op",
          "[state][tree]") {
    auto root = StateTree::create("root");
    auto child = StateTree::create("child");

    int property_count = 0;
    int added_count = 0;
    int removed_count = 0;

    root->remove_listener(1234);
    root->remove_child_added_listener(1234);
    root->remove_child_removed_listener(1234);

    auto property_id = root->add_listener(
        [&](StateTree&, std::string_view prop, const PropertyValue&, const PropertyValue&) {
            REQUIRE(prop == "gain");
            ++property_count;
        });
    auto added_id = root->add_child_added_listener(
        [&](StateTree&, StateTree& added_child, int index) {
            REQUIRE(added_child.type_name() == "child");
            REQUIRE(index == 0);
            ++added_count;
        });
    auto removed_id = root->add_child_removed_listener(
        [&](StateTree&, StateTree& removed_child, int index) {
            REQUIRE(removed_child.type_name() == "child");
            REQUIRE(index == 0);
            ++removed_count;
        });

    root->remove_listener(property_id + 100);
    root->remove_child_added_listener(added_id + 100);
    root->remove_child_removed_listener(removed_id + 100);

    root->remove_listener(999);
    root->remove_child_added_listener(999);
    root->remove_child_removed_listener(999);

    root->set("gain", 0.5);
    root->add_child(child);
    root->remove_child(child.get());

    REQUIRE(property_count == 1);
    REQUIRE(added_count == 1);
    REQUIRE(removed_count == 1);
}

TEST_CASE("StateTree remove listener", "[state][tree]") {
    auto tree = StateTree::create("test");

    int count = 0;
    int id = tree->add_listener([&](StateTree&, std::string_view, const PropertyValue&, const PropertyValue&) {
        count++;
    });

    tree->set("a", int64_t(1));
    REQUIRE(count == 1);

    tree->remove_listener(id);
    tree->set("b", int64_t(2));
    REQUIRE(count == 1);  // Listener removed, count unchanged
}

TEST_CASE("StateTree remove notifies listeners with cleared value",
          "[state][tree]") {
    auto tree = StateTree::create("test");
    tree->set("gain", 0.75);

    int count = 0;
    PropertyValue old_value;
    PropertyValue new_value;
    tree->add_listener([&](StateTree&, std::string_view prop,
                           const PropertyValue& old_val,
                           const PropertyValue& new_val) {
        REQUIRE(prop == "gain");
        old_value = old_val;
        new_value = new_val;
        ++count;
    });

    tree->remove("gain");
    tree->remove("gain");

    REQUIRE(count == 1);
    REQUIRE_THAT(std::get<double>(old_value), WithinAbs(0.75, 1e-5));
    REQUIRE(std::holds_alternative<std::monostate>(new_value));
}

TEST_CASE("StateTree skips empty listeners",
          "[state][tree]") {
    auto root = StateTree::create("root");
    int property_count = 0;
    int added_count = 0;
    int removed_count = 0;

    root->add_listener({});
    root->add_listener([&](StateTree&, std::string_view prop,
                           const PropertyValue&, const PropertyValue&) {
        REQUIRE(prop == "gain");
        ++property_count;
    });

    root->add_child_added_listener({});
    root->add_child_added_listener(
        [&](StateTree&, StateTree& child, int index) {
            REQUIRE(child.type_name() == "child");
            REQUIRE(index == 0);
            ++added_count;
        });

    root->add_child_removed_listener({});
    root->add_child_removed_listener(
        [&](StateTree&, StateTree& child, int index) {
            REQUIRE(child.type_name() == "child");
            REQUIRE(index == 0);
            ++removed_count;
        });

    root->set("gain", 0.5);
    root->add_child(StateTree::create("child"));
    root->remove_child(0);

    REQUIRE(property_count == 1);
    REQUIRE(added_count == 1);
    REQUIRE(removed_count == 1);
}

// ── JSON serialization ──────────────────────────────────────────────────

TEST_CASE("StateTree to_json produces valid JSON", "[state][tree][json]") {
    auto root = StateTree::create("preset");
    root->set("name", std::string("Default"));
    root->set("version", int64_t(1));

    auto osc = StateTree::create("oscillator");
    osc->set("waveform", std::string("saw"));
    osc->set("frequency", 440.0);
    root->add_child(osc);

    std::string json = root->to_json();
    REQUIRE(json.find("preset") != std::string::npos);
    REQUIRE(json.find("Default") != std::string::npos);
    REQUIRE(json.find("oscillator") != std::string::npos);
    REQUIRE(json.find("saw") != std::string::npos);
}

TEST_CASE("StateTree JSON round-trip", "[state][tree][json]") {
    // Build a tree
    auto root = StateTree::create("synth");
    root->set("name", std::string("MySynth"));
    root->set("polyphony", int64_t(8));
    root->set("master_volume", 0.85);
    root->set("active", true);

    auto osc1 = StateTree::create("oscillator");
    osc1->set("type", std::string("sine"));
    osc1->set("detune", 0.0);
    root->add_child(osc1);

    auto osc2 = StateTree::create("oscillator");
    osc2->set("type", std::string("square"));
    osc2->set("detune", 7.0);
    root->add_child(osc2);

    auto filter = StateTree::create("filter");
    filter->set("cutoff", 1200.5);
    filter->set("resonance", 0.5);
    root->add_child(filter);

    // Serialize
    std::string json = root->to_json();
    REQUIRE_FALSE(json.empty());

    // Deserialize
    auto restored = StateTree::from_json(json);
    REQUIRE(restored != nullptr);
    REQUIRE(restored->type_name() == "synth");
    REQUIRE(restored->get_string("name") == "MySynth");
    REQUIRE(restored->get_int("polyphony") == 8);
    REQUIRE(restored->child_count() == 3);

    // Check children
    auto osc_restored = restored->child(0);
    REQUIRE(osc_restored->type_name() == "oscillator");
    REQUIRE(osc_restored->get_string("type") == "sine");

    auto filter_restored = restored->child(2);
    REQUIRE(filter_restored->type_name() == "filter");
    REQUIRE_THAT(filter_restored->get_double("cutoff"), WithinAbs(1200.5, 0.1));
}

TEST_CASE("StateTree JSON round-trip preserves escaped strings",
          "[state][tree][json]") {
    auto root = StateTree::create(R"(preset "A")");
    root->set(R"(display\name)", std::string("Line 1\nLine \"2\" \\ tail"));

    auto child = StateTree::create(R"(child\type)");
    child->set("label", std::string(R"(quoted "child")"));
    root->add_child(child);

    const auto json = root->to_json();
    REQUIRE(json.find("\\\"") != std::string::npos);
    REQUIRE(json.find("\\\\") != std::string::npos);
    REQUIRE(json.find("\\n") != std::string::npos);

    auto restored = StateTree::from_json(json);
    REQUIRE(restored != nullptr);
    REQUIRE(restored->type_name() == R"(preset "A")");
    REQUIRE(restored->get_string(R"(display\name)") == "Line 1\nLine \"2\" \\ tail");
    REQUIRE(restored->child_count() == 1);
    REQUIRE(restored->child(0)->type_name() == R"(child\type)");
    REQUIRE(restored->child(0)->get_string("label") == R"(quoted "child")");
}

TEST_CASE("StateTree from_json with invalid JSON returns nullptr", "[state][tree][json]") {
    auto result = StateTree::from_json("not json at all {{{");
    REQUIRE(result == nullptr);
}

TEST_CASE("StateTree from_json with empty object", "[state][tree][json]") {
    auto result = StateTree::from_json("{}");
    REQUIRE(result != nullptr);
    REQUIRE(result->type_name() == "node");  // Default type
}

TEST_CASE("StateTree from_json skips unsupported properties and child values",
          "[state][tree][json]") {
    auto result = StateTree::from_json(R"JSON({
        "type": 123,
        "properties": {
            "name": "Patch",
            "enabled": false,
            "voice_count": 8,
            "gain": 0.25,
            "ignored_null": null,
            "var_array": [1, 2, {"nested": true}],
            "var_object": {"nested": true, "name": "leaf"}
        },
        "children": [
            {"type": "osc", "properties": {"wave": "sine"}},
            null,
            42,
            {"properties": {"default_type": true}}
        ]
    })JSON");

    REQUIRE(result != nullptr);
    REQUIRE(result->type_name() == "node");
    REQUIRE(result->get_string("name") == "Patch");
    REQUIRE_FALSE(result->get_bool("enabled", true));
    REQUIRE(result->get_int("voice_count") == 8);
    REQUIRE_THAT(result->get_double("gain"), WithinAbs(0.25, 1e-9));
    REQUIRE_FALSE(result->has("ignored_null"));
    const auto& var_array = require_array(result->get("var_array"));
    REQUIRE(var_array.values.size() == 3);
    REQUIRE(std::get<int64_t>(var_array.values[0]) == 1);
    REQUIRE(std::get<int64_t>(var_array.values[1]) == 2);
    REQUIRE(std::get<bool>(require_object(var_array.values[2]).values.at("nested")));
    const auto& var_object = require_object(result->get("var_object"));
    REQUIRE(std::get<bool>(var_object.values.at("nested")));
    REQUIRE(std::get<std::string>(var_object.values.at("name")) == "leaf");
    REQUIRE(result->child_count() == 2);
    REQUIRE(result->child(0)->type_name() == "osc");
    REQUIRE(result->child(1)->type_name() == "node");
    REQUIRE(result->child(1)->get_bool("default_type"));
}

TEST_CASE("StateTree from_json ignores malformed members and children",
          "[state][tree][json]") {
    auto non_object = StateTree::from_json("[]");
    REQUIRE(non_object == nullptr);

    auto result = StateTree::from_json(R"({
        "type": 123,
        "properties": {
            "ok_bool": true,
            "ok_int32": 7,
            "ok_array": [1, 2, 3],
            "skip_null": null
        },
        "children": [
            {"type": "kept", "properties": {"name": "child"}},
            42,
            {"type": false}
        ]
    })");

    REQUIRE(result != nullptr);
    REQUIRE(result->type_name() == "node");
    REQUIRE(result->get_bool("ok_bool"));
    REQUIRE(result->get_int("ok_int32") == 7);
    const auto& ok_array = require_array(result->get("ok_array"));
    REQUIRE(ok_array.values.size() == 3);
    REQUIRE(std::get<int64_t>(ok_array.values[2]) == 3);
    REQUIRE_FALSE(result->has("skip_null"));
    REQUIRE(result->child_count() == 2);
    REQUIRE(result->child(0)->type_name() == "kept");
    REQUIRE(result->child(0)->get_string("name") == "child");
    REQUIRE(result->child(1)->type_name() == "node");
}

TEST_CASE("StateTree JSON keeps integer values available as doubles",
          "[state][tree][json]") {
    auto result = StateTree::from_json(R"({
        "type": "numbers",
        "properties": {
            "whole": 12,
            "fractional": 12.5
        }
    })");

    REQUIRE(result != nullptr);
    REQUIRE(result->type_name() == "numbers");
    REQUIRE(result->get_int("whole") == 12);
    REQUIRE_THAT(result->get_double("whole"), WithinAbs(12.0, 1e-9));
    REQUIRE(result->get_int("fractional", 99) == 99);
    REQUIRE_THAT(result->get_double("fractional"), WithinAbs(12.5, 1e-9));
}

TEST_CASE("StateTree JSON serialization skips explicit null properties",
          "[state][tree][json]") {
    auto tree = StateTree::create("root");
    tree->set("nullable", PropertyValue{});
    tree->set("name", std::string("kept"));

    const auto json = tree->to_json();
    REQUIRE(json.find("nullable") == std::string::npos);
    REQUIRE(json.find("kept") != std::string::npos);

    auto restored = StateTree::from_json(json);
    REQUIRE(restored != nullptr);
    REQUIRE_FALSE(restored->has("nullable"));
    REQUIRE(restored->get_string("name") == "kept");
}

TEST_CASE("StateTree JSON round-trip preserves nested array and object properties",
          "[state][tree][json]") {
    auto tree = StateTree::create("structured-state");
    tree->set("leaf", make_property_object({
        {"enabled", true},
        {"name", std::string("Layer A")},
        {"steps", make_property_array({int64_t(1), 0.5, PropertyValue{}, std::string("tail")})},
        {"meta", make_property_object({{"author", std::string("pulp")}, {"revision", int64_t(3)}})},
    }));

    auto restored = StateTree::from_json(tree->to_json());
    REQUIRE(restored != nullptr);
    const auto& leaf = require_object(restored->get("leaf"));
    REQUIRE(std::get<bool>(leaf.values.at("enabled")));
    REQUIRE(std::get<std::string>(leaf.values.at("name")) == "Layer A");

    const auto& steps = require_array(leaf.values.at("steps"));
    REQUIRE(steps.values.size() == 4);
    REQUIRE(std::get<int64_t>(steps.values[0]) == 1);
    REQUIRE_THAT(std::get<double>(steps.values[1]), WithinAbs(0.5, 1e-9));
    REQUIRE(std::holds_alternative<std::monostate>(steps.values[2]));
    REQUIRE(std::get<std::string>(steps.values[3]) == "tail");

    const auto& meta = require_object(leaf.values.at("meta"));
    REQUIRE(std::get<std::string>(meta.values.at("author")) == "pulp");
    REQUIRE(std::get<int64_t>(meta.values.at("revision")) == 3);
}

TEST_CASE("StateTree structured PropertyValue equality is structural",
          "[state][tree][import]") {
    auto left = make_property_object({
        {"items", make_property_array({int64_t(1), make_property_object({{"name", std::string("one")}})})},
        {"enabled", true},
    });
    auto same = make_property_object({
        {"items", make_property_array({int64_t(1), make_property_object({{"name", std::string("one")}})})},
        {"enabled", true},
    });
    auto different = make_property_object({
        {"items", make_property_array({int64_t(2), make_property_object({{"name", std::string("one")}})})},
        {"enabled", true},
    });

    REQUIRE(left == same);
    REQUIRE(left != different);
}

TEST_CASE("StateTree import-shaped dynamic array/object maps to PropertyValue leaves",
          "[state][tree][json][import]") {
    auto imported = StateTree::from_json(R"JSON({
        "type": "plugin-state",
        "properties": {
            "varArray": [true, 7, 0.25, "saw", {"id": "osc1", "weights": [1, 2, 3]}],
            "varObject": {"preset": "Init", "macro": {"name": "Brightness", "value": 0.75}}
        }
    })JSON");

    REQUIRE(imported != nullptr);
    const auto& var_array = require_array(imported->get("varArray"));
    REQUIRE(var_array.values.size() == 5);
    REQUIRE(std::get<bool>(var_array.values[0]));
    REQUIRE(std::get<int64_t>(var_array.values[1]) == 7);
    REQUIRE_THAT(std::get<double>(var_array.values[2]), WithinAbs(0.25, 1e-9));
    REQUIRE(std::get<std::string>(var_array.values[3]) == "saw");
    const auto& embedded_object = require_object(var_array.values[4]);
    REQUIRE(std::get<std::string>(embedded_object.values.at("id")) == "osc1");
    REQUIRE(require_array(embedded_object.values.at("weights")).values.size() == 3);

    const auto& var_object = require_object(imported->get("varObject"));
    REQUIRE(std::get<std::string>(var_object.values.at("preset")) == "Init");
    const auto& macro = require_object(var_object.values.at("macro"));
    REQUIRE(std::get<std::string>(macro.values.at("name")) == "Brightness");
    REQUIRE_THAT(std::get<double>(macro.values.at("value")), WithinAbs(0.75, 1e-9));
}

TEST_CASE("StateTree import-shaped records use children for owned nodes",
          "[state][tree][json][import]") {
    auto root = StateTree::create("ImportedPluginState");
    root->set("leafData", make_property_object({
        {"ui", make_property_object({{"theme", std::string("dark")}, {"zoom", 1.25}})},
    }));

    auto oscillator = StateTree::create("Oscillator");
    oscillator->set("id", std::string("osc1"));
    oscillator->set("varLeaf", make_property_array({std::string("sine"), int64_t(8)}));
    root->add_child(oscillator);

    auto restored = StateTree::from_json(root->to_json());
    REQUIRE(restored != nullptr);
    REQUIRE(restored->child_count() == 1);
    REQUIRE(restored->child(0)->type_name() == "Oscillator");
    REQUIRE(restored->child(0)->get_string("id") == "osc1");
    REQUIRE(std::get<std::string>(require_array(restored->child(0)->get("varLeaf")).values[0]) == "sine");
    REQUIRE(std::get<std::string>(require_object(require_object(restored->get("leafData")).values.at("ui")).values.at("theme")) == "dark");
}


// ── Deep copy ───────────────────────────────────────────────────────────

TEST_CASE("StateTree deep copy", "[state][tree]") {
    auto root = StateTree::create("root");
    root->set("name", std::string("original"));
    root->add_child(StateTree::create("child"));

    auto copy = root->deep_copy();
    REQUIRE(copy->type_name() == "root");
    REQUIRE(copy->get_string("name") == "original");
    REQUIRE(copy->child_count() == 1);

    // Modifying copy doesn't affect original
    copy->set("name", std::string("modified"));
    REQUIRE(root->get_string("name") == "original");
}

TEST_CASE("StateTree deep copy rewires child parent pointers",
          "[state][tree]") {
    auto root = StateTree::create("root");
    auto child = StateTree::create("child");
    root->add_child(child);

    auto copy = root->deep_copy();
    REQUIRE(copy->child_count() == 1);
    REQUIRE(copy->child(0).get() != child.get());
    REQUIRE(copy->child(0)->parent() == copy.get());
    REQUIRE(child->parent() == root.get());
}

TEST_CASE("StateTree deep copy does not copy listeners",
          "[state][tree]") {
    auto root = StateTree::create("root");
    auto child = StateTree::create("child");
    root->add_child(child);

    int property_count = 0;
    int added_count = 0;
    int removed_count = 0;
    root->add_listener([&](StateTree&, std::string_view, const PropertyValue&, const PropertyValue&) {
        ++property_count;
    });
    root->add_child_added_listener([&](StateTree&, StateTree&, int) {
        ++added_count;
    });
    root->add_child_removed_listener([&](StateTree&, StateTree&, int) {
        ++removed_count;
    });

    auto copy = root->deep_copy();
    copy->set("name", std::string("copy"));
    copy->add_child(StateTree::create("new_child"));
    copy->remove_child(0);

    REQUIRE(property_count == 0);
    REQUIRE(added_count == 0);
    REQUIRE(removed_count == 0);
    REQUIRE(root->child_count() == 1);
    REQUIRE(copy->child_count() == 1);
}

TEST_CASE("StateTree deep copy clones structured PropertyValue storage",
          "[state][tree]") {
    auto root = StateTree::create("root");
    root->set("structured", make_property_object({
        {"items", make_property_array({int64_t(1), make_property_object({{"name", std::string("one")}})})},
    }));

    auto copy = root->deep_copy();
    const auto& original_object = require_object(root->get("structured"));
    const auto& copied_object = require_object(copy->get("structured"));
    REQUIRE(&original_object != &copied_object);
    const auto& original_items = require_array(original_object.values.at("items"));
    const auto& copied_items = require_array(copied_object.values.at("items"));
    REQUIRE(&original_items != &copied_items);
    REQUIRE(std::get<std::string>(require_object(copied_items.values[1]).values.at("name")) == "one");

    copy->set("structured", make_property_object({{"changed", true}}));
    REQUIRE_FALSE(original_object.values.contains("changed"));
}

// ── ObservableValue ─────────────────────────────────────────────────────

TEST_CASE("ObservableValue get and set", "[state][observable]") {
    ObservableValue<int> val(42);
    REQUIRE(val.get() == 42);

    val.set(100);
    REQUIRE(val.get() == 100);
}

TEST_CASE("ObservableValue listener fires on change", "[state][observable]") {
    ObservableValue<std::string> val("hello");

    std::string old_val, new_val;
    val.add_listener([&](const std::string& o, const std::string& n) {
        old_val = o;
        new_val = n;
    });

    val.set("world");
    REQUIRE(old_val == "hello");
    REQUIRE(new_val == "world");
}

TEST_CASE("ObservableValue no notification on same value", "[state][observable]") {
    ObservableValue<int> val(5);
    int change_count = 0;
    val.add_listener([&](const int&, const int&) { change_count++; });

    val.set(5);  // Same value
    REQUIRE(change_count == 0);

    val.set(10);  // Different value
    REQUIRE(change_count == 1);
}

TEST_CASE("ObservableValue remove listener", "[state][observable]") {
    ObservableValue<int> val(0);
    int count = 0;
    int id = val.add_listener([&](const int&, const int&) { count++; });

    val.set(1);
    REQUIRE(count == 1);

    val.remove_listener(id);
    val.set(2);
    REQUIRE(count == 1);  // Listener removed
}

TEST_CASE("ObservableValue removing a missing listener keeps active listeners",
          "[state][observable]") {
    ObservableValue<int> val(1);
    int old_value = 0;
    int new_value = 0;
    int count = 0;

    val.add_listener([&](const int& old_val, const int& next_val) {
        old_value = old_val;
        new_value = next_val;
        ++count;
    });

    val.remove_listener(999);
    val.set(2);

    REQUIRE(old_value == 1);
    REQUIRE(new_value == 2);
    REQUIRE(count == 1);
}

TEST_CASE("ObservableValue assignment operator emits one change",
          "[state][observable]") {
    ObservableValue<int> val(1);
    int old_value = 0;
    int new_value = 0;
    int count = 0;
    val.add_listener([&](const int& old_val, const int& next_val) {
        old_value = old_val;
        new_value = next_val;
        count++;
    });

    val = 5;
    val = 5;

    REQUIRE(val.get() == 5);
    REQUIRE(old_value == 1);
    REQUIRE(new_value == 5);
    REQUIRE(count == 1);
}

TEST_CASE("ObservableValue skips empty listeners", "[state][observable]") {
    ObservableValue<int> val(1);
    int count = 0;

    val.add_listener({});
    val.add_listener([&](const int& old_value, const int& new_value) {
        REQUIRE(old_value == 1);
        REQUIRE(new_value == 2);
        ++count;
    });

    val.set(2);
    REQUIRE(count == 1);
}

TEST_CASE("ObservableValue removing an unknown listener is a no-op",
          "[state][observable]") {
    ObservableValue<int> val(1);
    int count = 0;
    val.add_listener([&](const int&, const int&) { ++count; });

    val.remove_listener(999);
    val.set(2);

    REQUIRE(count == 1);
}

// ── CachedProperty ──────────────────────────────────────────────────────

TEST_CASE("CachedProperty binds default and follows tree updates", "[state][cached]") {
    auto tree = StateTree::create("params");
    CachedProperty<std::string> name(tree, "name", "default");

    REQUIRE(name.is_bound());
    REQUIRE(name.get() == "default");

    tree->set("name", std::string("Gain"));
    REQUIRE(name.get() == "Gain");

    name.set("Drive");
    REQUIRE(tree->get_string("name") == "Drive");
    REQUIRE(name.get() == "Drive");
}

TEST_CASE("CachedProperty refresh and numeric coercion", "[state][cached]") {
    auto tree = StateTree::create("params");
    tree->set("mix", int64_t(7));

    CachedProperty<double> mix(tree, "mix", 0.5);
    REQUIRE_THAT(mix.get(), WithinAbs(7.0, 1e-5));

    tree->set("mix", 2.5);
    REQUIRE_THAT(mix.get(), WithinAbs(2.5, 1e-5));

    // Removing the bound property reverts the cache to its default — an
    // absent property is not "the last value forever".
    tree->remove("mix");
    mix.refresh();
    REQUIRE_THAT(mix.get(), WithinAbs(0.5, 1e-5));
}

TEST_CASE("CachedProperty move transfers listener ownership", "[state][cached]") {
    auto tree = StateTree::create("params");
    tree->set("enabled", true);

    CachedProperty<bool> enabled(tree, "enabled", false);
    CachedProperty<bool> moved(std::move(enabled));

    REQUIRE(moved.is_bound());
    REQUIRE(moved.get());

    tree->set("enabled", false);
    REQUIRE_FALSE(moved.get());
}

TEST_CASE("CachedProperty unbound set only updates local cache", "[state][cached]") {
    CachedProperty<int64_t> size;

    REQUIRE_FALSE(size.is_bound());
    REQUIRE(size.get() == 0);

    size.set(512);
    REQUIRE(size.get() == 512);
}

TEST_CASE("CachedProperty move of unbound property preserves cached value",
          "[state][cached]") {
    CachedProperty<int64_t> size;
    size.set(256);

    CachedProperty<int64_t> moved(std::move(size));

    REQUIRE_FALSE(moved.is_bound());
    REQUIRE(moved.get() == 256);
}

TEST_CASE("CachedProperty unbound refresh leaves the local cache unchanged",
          "[state][cached]") {
    CachedProperty<std::string> label;

    REQUIRE_FALSE(label.is_bound());
    label.set("local");
    label.refresh();

    REQUIRE(label.get() == "local");
}

TEST_CASE("CachedProperty ignores mismatched external updates",
          "[state][cached]") {
    auto tree = StateTree::create("params");
    tree->set("name", std::string("Initial"));
    CachedProperty<std::string> name(tree, "name", "Default");

    tree->set("name", int64_t(123));
    REQUIRE(name.get() == "Initial");

    name.set("Restored");
    REQUIRE(tree->get_string("name") == "Restored");
}

TEST_CASE("CachedProperty destruction removes its StateTree listener",
          "[state][cached]") {
    auto tree = StateTree::create("params");
    tree->set("gain", 0.25);

    {
        CachedProperty<double> gain(tree, "gain", 0.0);
        REQUIRE_THAT(gain.get(), WithinAbs(0.25, 1e-5));
        tree->set("gain", 0.5);
        REQUIRE_THAT(gain.get(), WithinAbs(0.5, 1e-5));
    }

    int count = 0;
    tree->add_listener([&](StateTree&, std::string_view prop,
                           const PropertyValue&, const PropertyValue&) {
        REQUIRE(prop == "gain");
        ++count;
    });

    tree->set("gain", 0.75);
    REQUIRE(count == 1);
}

TEST_CASE("CachedProperty bool ignores mismatched refresh values",
          "[state][cached]") {
    auto tree = StateTree::create("params");
    tree->set("enabled", true);
    CachedProperty<bool> enabled(tree, "enabled", false);

    REQUIRE(enabled.get());

    tree->set("enabled", std::string("false"));
    enabled.refresh();

    REQUIRE(enabled.get());
    enabled = false;
    REQUIRE_FALSE(enabled.get());
    REQUIRE_FALSE(tree->get_bool("enabled", true));
}

TEST_CASE("CachedProperty int64 move tracks later tree updates",
          "[state][cached]") {
    auto tree = StateTree::create("params");
    tree->set("voices", int64_t(8));
    CachedProperty<int64_t> voices(tree, "voices", 1);
    CachedProperty<int64_t> moved(std::move(voices));

    tree->set("voices", int64_t(16));

    REQUIRE(moved.is_bound());
    REQUIRE(moved.get() == 16);
}

TEST_CASE("CachedProperty int refresh preserves cache on incompatible values",
          "[state][cached]") {
    auto tree = StateTree::create("params");
    CachedProperty<int64_t> count(tree, "count", 4);

    REQUIRE(count.get() == 4);

    tree->set("count", std::string("7"));
    count.refresh();
    REQUIRE(count.get() == 4);

    tree->set("count", int64_t(7));
    REQUIRE(count.get() == 7);
}

TEST_CASE("CachedProperty reverts to default when the property is removed",
          "[state][cached]") {
    auto tree = StateTree::create("params");
    CachedProperty<double> gain(tree, "gain", 0.5);

    gain.set(0.9);
    REQUIRE_THAT(gain.get(), WithinAbs(0.9, 1e-5));
    REQUIRE(tree->has("gain"));

    // remove() notifies through the listener — no explicit refresh needed.
    tree->remove("gain");
    REQUIRE_FALSE(tree->has("gain"));
    REQUIRE_THAT(gain.get(), WithinAbs(0.5, 1e-5));
}

TEST_CASE("CachedProperty set short-circuits a redundant write",
          "[state][cached]") {
    auto tree = StateTree::create("params");
    CachedProperty<double> gain(tree, "gain", 0.5);

    // Materialize the property with a meaningful change.
    gain.set(0.8);

    int notifications = 0;
    tree->add_listener([&](StateTree&, std::string_view prop,
                           const PropertyValue&, const PropertyValue&) {
        if (prop == "gain") ++notifications;
    });

    gain.set(0.8);  // unchanged — must be swallowed
    REQUIRE(notifications == 0);

    gain.set(0.9);  // meaningful change — must fire once
    REQUIRE(notifications == 1);

    gain.set(0.9);  // unchanged again — swallowed
    REQUIRE(notifications == 1);

    REQUIRE_THAT(gain.get(), WithinAbs(0.9, 1e-5));
}

TEST_CASE("CachedProperty set of the default value still materializes "
          "an absent property", "[state][cached]") {
    auto tree = StateTree::create("params");
    CachedProperty<double> gain(tree, "gain", 0.5);

    // Cache equals default and the property does not yet exist in the tree.
    REQUIRE_FALSE(tree->has("gain"));
    REQUIRE_THAT(gain.get(), WithinAbs(0.5, 1e-5));

    int notifications = 0;
    tree->add_listener([&](StateTree&, std::string_view prop,
                           const PropertyValue&, const PropertyValue&) {
        if (prop == "gain") ++notifications;
    });

    // Writing the default value must NOT be swallowed — the property has to
    // become present, and the listener has to fire.
    gain.set(0.5);
    REQUIRE(notifications == 1);
    REQUIRE(tree->has("gain"));
    REQUIRE_THAT(tree->get_double("gain"), WithinAbs(0.5, 1e-5));
    REQUIRE_THAT(gain.get(), WithinAbs(0.5, 1e-5));

    // A second write of the same value is now redundant and swallowed.
    gain.set(0.5);
    REQUIRE(notifications == 1);
}

// ── StateTreeSynchroniser ───────────────────────────────────────────────

TEST_CASE("StateTreeSynchroniser records property and child deltas", "[state][sync]") {
    auto tree = StateTree::create("root");
    StateTreeSynchroniser sync;
    sync.attach(tree);

    tree->set("name", std::string("Lead"));
    tree->add_child(StateTree::create("osc"));
    tree->remove_child(0);

    auto deltas = sync.take_deltas();
    REQUIRE(deltas.size() == 3);

    // Root-level deltas record an empty index-path (the root node itself).
    REQUIRE(deltas[0].type == SyncDeltaType::PropertySet);
    REQUIRE(deltas[0].path == "");
    REQUIRE(deltas[0].key == "name");
    REQUIRE(std::get<std::string>(deltas[0].value) == "Lead");

    REQUIRE(deltas[1].type == SyncDeltaType::ChildAdd);
    REQUIRE(deltas[1].path == "");
    REQUIRE(deltas[1].key == "osc");
    REQUIRE(deltas[1].child_index == 0);

    REQUIRE(deltas[2].type == SyncDeltaType::ChildRemove);
    REQUIRE(deltas[2].path == "");
    REQUIRE(deltas[2].child_index == 0);

    REQUIRE(sync.take_deltas().empty());
}

TEST_CASE("StateTreeSynchroniser attach replaces the previous tree",
          "[state][sync]") {
    auto first = StateTree::create("first");
    auto second = StateTree::create("second");
    StateTreeSynchroniser sync;

    sync.attach(first);
    first->set("name", std::string("before"));
    sync.attach(second);
    first->set("name", std::string("ignored"));
    second->set("name", std::string("recorded"));

    auto deltas = sync.take_deltas();
    REQUIRE(deltas.size() == 1);
    REQUIRE(deltas[0].path == "");
    REQUIRE(deltas[0].key == "name");
    REQUIRE(std::get<std::string>(deltas[0].value) == "recorded");
}

TEST_CASE("StateTreeSynchroniser records property removals", "[state][sync]") {
    auto tree = StateTree::create("root");
    tree->set("name", std::string("Lead"));

    StateTreeSynchroniser sync;
    sync.attach(tree);

    tree->remove("name");
    tree->remove("missing");

    auto deltas = sync.take_deltas();
    REQUIRE(deltas.size() == 1);
    REQUIRE(deltas[0].type == SyncDeltaType::PropertyRemove);
    REQUIRE(deltas[0].path == "");
    REQUIRE(deltas[0].key == "name");
    REQUIRE(std::holds_alternative<std::monostate>(deltas[0].value));
}

TEST_CASE("StateTreeSynchroniser preserves explicit null property sets",
          "[state][sync]") {
    auto tree = StateTree::create("root");

    StateTreeSynchroniser sync;
    sync.attach(tree);

    tree->set("nullable", PropertyValue{});

    auto deltas = sync.take_deltas();
    REQUIRE(deltas.size() == 1);
    REQUIRE(deltas[0].type == SyncDeltaType::PropertySet);
    REQUIRE(deltas[0].key == "nullable");
    REQUIRE(std::holds_alternative<std::monostate>(deltas[0].value));

    auto mirror = StateTree::create("root");
    StateTreeSynchroniser::apply(*mirror, deltas);
    REQUIRE(mirror->has("nullable"));
    REQUIRE(std::holds_alternative<std::monostate>(mirror->get("nullable")));
}

TEST_CASE("StateTreeSynchroniser detach clears pending and stops recording", "[state][sync]") {
    auto tree = StateTree::create("root");
    StateTreeSynchroniser sync;
    sync.attach(tree);

    tree->set("name", std::string("before"));
    tree->add_child(StateTree::create("before_child"));
    sync.detach();
    REQUIRE(sync.take_deltas().empty());

    tree->set("name", std::string("after"));
    tree->add_child(StateTree::create("after_child"));
    tree->remove_child(0);
    REQUIRE(sync.take_deltas().empty());
}

TEST_CASE("StateTreeSynchroniser attach nullptr detaches existing listeners",
          "[state][sync]") {
    auto tree = StateTree::create("root");
    StateTreeSynchroniser sync;
    sync.attach(tree);

    tree->set("before", std::string("value"));
    REQUIRE(sync.take_deltas().size() == 1);

    sync.attach(nullptr);
    tree->set("after", std::string("ignored"));
    tree->add_child(StateTree::create("ignored_child"));

    REQUIRE(sync.take_deltas().empty());
}

TEST_CASE("StateTreeSynchroniser encode and decode round-trip", "[state][sync]") {
    std::vector<SyncDelta> deltas = {
        {SyncDeltaType::PropertySet, "root", "name", std::string("Lead"), 3},
        {SyncDeltaType::PropertySet, "root", "count", int64_t(42), 7},
        {SyncDeltaType::PropertySet, "root", "mix", 0.25, 1},
        {SyncDeltaType::PropertySet, "root", "enabled", true, 2},
        {SyncDeltaType::PropertyRemove, "root", "unused", {}, -1},
        {SyncDeltaType::ChildAdd, "root", "osc", {}, 1},
        {SyncDeltaType::ChildRemove, "root", "", {}, 0},
    };

    auto encoded = StateTreeSynchroniser::encode(deltas);
    auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());

    REQUIRE(decoded.size() == deltas.size());
    REQUIRE(decoded[0].type == SyncDeltaType::PropertySet);
    REQUIRE(decoded[0].path == "root");
    REQUIRE(decoded[0].key == "name");
    REQUIRE(std::get<std::string>(decoded[0].value) == "Lead");

    REQUIRE(std::get<int64_t>(decoded[1].value) == 42);
    REQUIRE_THAT(std::get<double>(decoded[2].value), WithinAbs(0.25, 1e-8));
    REQUIRE(std::get<bool>(decoded[3].value));
    REQUIRE(decoded[4].type == SyncDeltaType::PropertyRemove);
    REQUIRE(decoded[4].value.index() == 0);
    REQUIRE(decoded[5].type == SyncDeltaType::ChildAdd);
    REQUIRE(decoded[5].child_index == 1);
    REQUIRE(decoded[6].type == SyncDeltaType::ChildRemove);
    REQUIRE(decoded[6].child_index == 0);
}

TEST_CASE("StateTreeSynchroniser encode/decode/apply round-trips structured PropertyValue",
          "[state][sync][import]") {
    auto src = StateTree::create("root");
    auto dst = StateTree::create("root");
    StateTreeSynchroniser sync;
    sync.attach(src);

    src->set("structured", make_property_object({
        {"customState", make_property_array({std::string("slotA"), int64_t(64), make_property_object({{"gain", 0.9}})})},
        {"enabled", true},
    }));

    auto deltas = sync.take_deltas();
    auto encoded = StateTreeSynchroniser::encode(deltas);
    auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());
    StateTreeSynchroniser::apply(*dst, decoded);

    const auto& structured = require_object(dst->get("structured"));
    REQUIRE(std::get<bool>(structured.values.at("enabled")));
    const auto& custom_state = require_array(structured.values.at("customState"));
    REQUIRE(std::get<std::string>(custom_state.values[0]) == "slotA");
    REQUIRE(std::get<int64_t>(custom_state.values[1]) == 64);
    REQUIRE_THAT(std::get<double>(require_object(custom_state.values[2]).values.at("gain")), WithinAbs(0.9, 1e-9));
}


TEST_CASE("StateTreeSynchroniser decode rejects undersized buffers", "[state][sync]") {
    std::vector<uint8_t> encoded = {1, 0, static_cast<uint8_t>(SyncDeltaType::PropertySet)};
    auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());
    REQUIRE(decoded.empty());

    decoded = StateTreeSynchroniser::decode(nullptr, 0);
    REQUIRE(decoded.empty());
}

TEST_CASE("StateTreeSynchroniser encodes and decodes empty delta batches",
          "[state][sync]") {
    auto encoded = StateTreeSynchroniser::encode({});
    REQUIRE(encoded.size() == 2);

    auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());
    REQUIRE(decoded.empty());
}

TEST_CASE("StateTreeSynchroniser decode keeps complete prefix on truncated batches",
          "[state][sync]") {
    std::vector<SyncDelta> deltas = {
        {SyncDeltaType::PropertySet, "root", "name", std::string("Lead"), 0},
        {SyncDeltaType::PropertySet, "root", "count", int64_t(3), 0},
    };
    auto encoded = StateTreeSynchroniser::encode(deltas);
    auto first_only = StateTreeSynchroniser::encode({deltas[0]});
    encoded.resize(first_only.size() + 1);

    auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());
    REQUIRE(decoded.size() == 1);
    REQUIRE(decoded[0].type == SyncDeltaType::PropertySet);
    REQUIRE(decoded[0].key == "name");
    REQUIRE(std::get<std::string>(decoded[0].value) == "Lead");
}

TEST_CASE("StateTreeSynchroniser preserves negative child indexes in encoding",
          "[state][sync]") {
    std::vector<SyncDelta> deltas = {
        {SyncDeltaType::ChildAdd, "root", "child", {}, -1},
        {SyncDeltaType::ChildRemove, "root", "", {}, -1},
    };

    auto encoded = StateTreeSynchroniser::encode(deltas);
    auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());

    REQUIRE(decoded.size() == 2);
    REQUIRE(decoded[0].child_index == -1);
    REQUIRE(decoded[1].child_index == -1);
}

TEST_CASE("StateTreeSynchroniser preserves child indexes beyond one-byte range",
          "[state][sync]") {
    const SyncDelta delta{SyncDeltaType::ChildAdd, "", "tail", {}, 128};
    const auto encoded = StateTreeSynchroniser::encode({delta});
    const auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());

    REQUIRE(decoded.size() == 1);
    REQUIRE(decoded[0].child_index == 128);

    auto mirror = StateTree::create("root");
    for (int i = 0; i < 128; ++i)
        mirror->add_child(StateTree::create("existing"));
    StateTreeSynchroniser::apply(*mirror, decoded);
    REQUIRE(mirror->child_count() == 129);
    REQUIRE(mirror->child(128)->type_name() == "tail");
}

TEST_CASE("StateTreeSynchroniser decode rejects unknown value types",
          "[state][sync]") {
    SyncDelta delta{SyncDeltaType::PropertySet, "root", "mystery", {}, -1};
    auto encoded = StateTreeSynchroniser::encode({delta});
    REQUIRE_FALSE(encoded.empty());
    encoded.back() = 99;

    auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());
    REQUIRE(decoded.empty());
}

TEST_CASE("StateTreeSynchroniser decode rejects truncated typed values",
          "[state][sync]") {
    const std::vector<SyncDelta> cases = {
        {SyncDeltaType::PropertySet, "root", "name", std::string("Lead"), -1},
        {SyncDeltaType::PropertySet, "root", "count", int64_t(42), -1},
        {SyncDeltaType::PropertySet, "root", "mix", 0.25, -1},
        {SyncDeltaType::PropertySet, "root", "enabled", true, -1},
    };

    for (const auto& delta : cases) {
        auto encoded = StateTreeSynchroniser::encode({delta});
        REQUIRE_FALSE(encoded.empty());
        encoded.pop_back();

        auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());
        REQUIRE(decoded.empty());
    }
}

TEST_CASE("StateTreeSynchroniser decode preserves negative child indexes",
          "[state][sync]") {
    std::vector<SyncDelta> deltas = {
        {SyncDeltaType::ChildRemove, "root", "", {}, -1},
        {SyncDeltaType::ChildAdd, "root", "tail", {}, -2},
    };

    auto encoded = StateTreeSynchroniser::encode(deltas);
    auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());

    REQUIRE(decoded.size() == 2);
    REQUIRE(decoded[0].type == SyncDeltaType::ChildRemove);
    REQUIRE(decoded[0].child_index == -1);
    REQUIRE(decoded[1].type == SyncDeltaType::ChildAdd);
    REQUIRE(decoded[1].child_index == -2);
}

TEST_CASE("StateTreeSynchroniser decode rejects malformed delta framing",
          "[state][sync]") {
    auto one_delta_prefix = [] {
        return std::vector<uint8_t>{1, 0, static_cast<uint8_t>(SyncDeltaType::PropertySet)};
    };

    auto append_u16 = [](std::vector<uint8_t>& bytes, uint16_t value) {
        bytes.push_back(static_cast<uint8_t>(value & 0xFF));
        bytes.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    };

    auto truncated_path_len = one_delta_prefix();
    truncated_path_len.push_back(4);
    REQUIRE(StateTreeSynchroniser::decode(truncated_path_len.data(),
                                          truncated_path_len.size()).empty());

    auto truncated_path = one_delta_prefix();
    append_u16(truncated_path, 4);
    truncated_path.push_back('r');
    REQUIRE(StateTreeSynchroniser::decode(truncated_path.data(),
                                          truncated_path.size()).empty());

    auto truncated_key_len = one_delta_prefix();
    append_u16(truncated_key_len, 4);
    truncated_key_len.insert(truncated_key_len.end(), {'r', 'o', 'o', 't'});
    truncated_key_len.push_back(3);
    REQUIRE(StateTreeSynchroniser::decode(truncated_key_len.data(),
                                          truncated_key_len.size()).empty());

    auto truncated_key = one_delta_prefix();
    append_u16(truncated_key, 4);
    truncated_key.insert(truncated_key.end(), {'r', 'o', 'o', 't'});
    append_u16(truncated_key, 4);
    truncated_key.push_back('n');
    REQUIRE(StateTreeSynchroniser::decode(truncated_key.data(),
                                          truncated_key.size()).empty());

    auto missing_child_index = one_delta_prefix();
    append_u16(missing_child_index, 4);
    missing_child_index.insert(missing_child_index.end(), {'r', 'o', 'o', 't'});
    append_u16(missing_child_index, 4);
    missing_child_index.insert(missing_child_index.end(), {'n', 'a', 'm', 'e'});
    REQUIRE(StateTreeSynchroniser::decode(missing_child_index.data(),
                                          missing_child_index.size()).empty());

    auto missing_value_type = missing_child_index;
    missing_value_type.push_back(0);
    REQUIRE(StateTreeSynchroniser::decode(missing_value_type.data(),
                                          missing_value_type.size()).empty());

    auto unknown_value_type = missing_value_type;
    unknown_value_type.push_back(99);
    REQUIRE(StateTreeSynchroniser::decode(unknown_value_type.data(),
                                          unknown_value_type.size()).empty());

    auto unknown_delta_type = one_delta_prefix();
    unknown_delta_type[2] = 99;
    REQUIRE(StateTreeSynchroniser::decode(unknown_delta_type.data(),
                                          unknown_delta_type.size()).empty());
}

TEST_CASE("StateTreeSynchroniser decode keeps available deltas when count is too large",
          "[state][sync]") {
    SyncDelta delta{SyncDeltaType::PropertySet, "0", "gain", 0.75, -1};
    auto encoded = StateTreeSynchroniser::encode({delta});
    encoded[0] = 3;
    encoded[1] = 0;

    auto decoded = StateTreeSynchroniser::decode(encoded.data(), encoded.size());
    REQUIRE(decoded.size() == 1);
    REQUIRE(decoded[0].type == SyncDeltaType::PropertySet);
    REQUIRE(decoded[0].path == "0");
    REQUIRE(decoded[0].key == "gain");
    REQUIRE_THAT(std::get<double>(decoded[0].value), WithinAbs(0.75, 1e-9));
}

TEST_CASE("StateTreeSynchroniser apply mutates properties and children", "[state][sync]") {
    auto tree = StateTree::create("root");
    tree->set("remove_me", std::string("bye"));
    tree->add_child(StateTree::create("existing"));

    // Empty path targets the root node.
    std::vector<SyncDelta> deltas = {
        {SyncDeltaType::PropertySet, "", "name", std::string("Lead"), -1},
        {SyncDeltaType::PropertySet, "", "count", int64_t(5), -1},
        {SyncDeltaType::PropertyRemove, "", "remove_me", {}, -1},
        {SyncDeltaType::ChildAdd, "", "inserted", {}, 0},
        {SyncDeltaType::ChildAdd, "", "appended", {}, 99},
        {SyncDeltaType::ChildRemove, "", "", {}, 1},
        {SyncDeltaType::ChildRemove, "", "", {}, 99},
    };

    StateTreeSynchroniser::apply(*tree, deltas);

    REQUIRE(tree->get_string("name") == "Lead");
    REQUIRE(tree->get_int("count") == 5);
    REQUIRE_FALSE(tree->has("remove_me"));

    REQUIRE(tree->child_count() == 2);
    REQUIRE(tree->child(0)->type_name() == "inserted");
    REQUIRE(tree->child(1)->type_name() == "appended");
}

TEST_CASE("StateTreeSynchroniser apply skips malformed and unreachable paths",
          "[state][sync]") {
    auto root = StateTree::create("root");
    auto child = StateTree::create("child");
    root->add_child(child);

    std::vector<SyncDelta> deltas = {
        {SyncDeltaType::PropertySet, ".0", "bad_empty_prefix", std::string("x"), -1},
        {SyncDeltaType::PropertySet, "0.", "bad_empty_suffix", std::string("x"), -1},
        {SyncDeltaType::PropertySet, "x", "bad_alpha", std::string("x"), -1},
        {SyncDeltaType::PropertySet, "2", "bad_index", std::string("x"), -1},
        {SyncDeltaType::PropertySet, "0.1", "bad_nested_index", std::string("x"), -1},
        {SyncDeltaType::PropertySet, "0", "valid", std::string("ok"), -1},
    };

    StateTreeSynchroniser::apply(*root, deltas);

    REQUIRE_FALSE(root->has("bad_empty_prefix"));
    REQUIRE_FALSE(root->has("bad_empty_suffix"));
    REQUIRE_FALSE(root->has("bad_alpha"));
    REQUIRE_FALSE(root->has("bad_index"));
    REQUIRE_FALSE(root->has("bad_nested_index"));
    REQUIRE_FALSE(child->has("bad_empty_prefix"));
    REQUIRE_FALSE(child->has("bad_empty_suffix"));
    REQUIRE_FALSE(child->has("bad_alpha"));
    REQUIRE_FALSE(child->has("bad_index"));
    REQUIRE_FALSE(child->has("bad_nested_index"));
    REQUIRE(child->get_string("valid") == "ok");
}

TEST_CASE("StateTreeSynchroniser observes descendants of newly added subtrees",
          "[state][sync]") {
    auto root = StateTree::create("root");
    auto bank = StateTree::create("bank");
    auto voice = StateTree::create("voice");
    bank->add_child(voice);

    StateTreeSynchroniser sync;
    sync.attach(root);
    root->add_child(bank);

    auto add_deltas = sync.take_deltas();
    REQUIRE(add_deltas.size() == 1);
    REQUIRE(add_deltas[0].type == SyncDeltaType::ChildAdd);
    REQUIRE(add_deltas[0].path.empty());
    REQUIRE(add_deltas[0].key == "bank");

    voice->set("gain", 0.5);
    auto nested_deltas = sync.take_deltas();
    REQUIRE(nested_deltas.size() == 1);
    REQUIRE(nested_deltas[0].type == SyncDeltaType::PropertySet);
    REQUIRE(nested_deltas[0].path == "0.0");
    REQUIRE(nested_deltas[0].key == "gain");
    REQUIRE_THAT(std::get<double>(nested_deltas[0].value), WithinAbs(0.5, 1e-9));
}

TEST_CASE("StateTreeSynchroniser detaches removed subtrees before later mutations",
          "[state][sync]") {
    auto root = StateTree::create("root");
    auto child = StateTree::create("child");
    auto grandchild = StateTree::create("grandchild");
    child->add_child(grandchild);
    root->add_child(child);

    StateTreeSynchroniser sync;
    sync.attach(root);
    root->remove_child(0);

    auto remove_deltas = sync.take_deltas();
    REQUIRE(remove_deltas.size() == 1);
    REQUIRE(remove_deltas[0].type == SyncDeltaType::ChildRemove);
    REQUIRE(remove_deltas[0].child_index == 0);

    child->set("detached", true);
    grandchild->set("detached", true);
    REQUIRE(sync.take_deltas().empty());
}

// ── StateTreeSynchroniser nested-node routing ───────────────────────────
//
// Deltas captured on a nested node must (1) record a path that identifies
// that node, not a bare type name, and (2) be routed back to that node by
// apply() rather than landing on root.

TEST_CASE("StateTreeSynchroniser routes nested property sync to the child node",
          "[state][sync]") {
    // Source tree: root → osc → env
    auto src_root = StateTree::create("root");
    auto src_osc = StateTree::create("osc");
    auto src_env = StateTree::create("env");
    src_root->add_child(src_osc);
    src_osc->add_child(src_env);

    StateTreeSynchroniser sync;
    sync.attach(src_root);

    // Change a property on a deeply nested node.
    src_env->set("attack", 0.125);

    auto deltas = sync.take_deltas();
    REQUIRE(deltas.size() == 1);
    REQUIRE(deltas[0].type == SyncDeltaType::PropertySet);
    REQUIRE(deltas[0].key == "attack");
    // The path must identify the env node, not be a bare type name.
    REQUIRE(deltas[0].path != "env");

    // Apply onto a structurally identical mirror tree.
    auto dst_root = StateTree::create("root");
    auto dst_osc = StateTree::create("osc");
    auto dst_env = StateTree::create("env");
    dst_root->add_child(dst_osc);
    dst_osc->add_child(dst_env);

    StateTreeSynchroniser::apply(*dst_root, deltas);

    // The nested node — not the root — must have changed.
    REQUIRE_THAT(dst_env->get_double("attack"), WithinAbs(0.125, 1e-9));
    REQUIRE_FALSE(dst_root->has("attack"));
    REQUIRE_FALSE(dst_osc->has("attack"));
}

TEST_CASE("StateTreeSynchroniser routes nested property removal to the child node",
          "[state][sync]") {
    auto src_root = StateTree::create("root");
    auto src_child = StateTree::create("child");
    src_root->add_child(src_child);
    src_child->set("doomed", std::string("value"));

    StateTreeSynchroniser sync;
    sync.attach(src_root);
    src_child->remove("doomed");

    auto deltas = sync.take_deltas();
    REQUIRE(deltas.size() == 1);
    REQUIRE(deltas[0].type == SyncDeltaType::PropertyRemove);
    REQUIRE(deltas[0].key == "doomed");

    auto dst_root = StateTree::create("root");
    auto dst_child = StateTree::create("child");
    dst_root->add_child(dst_child);
    dst_child->set("doomed", std::string("value"));

    StateTreeSynchroniser::apply(*dst_root, deltas);

    REQUIRE_FALSE(dst_child->has("doomed"));
}

TEST_CASE("StateTreeSynchroniser routes nested child add/remove to the parent node",
          "[state][sync]") {
    // Source tree: root → bank (the node we mutate children on)
    auto src_root = StateTree::create("root");
    auto src_bank = StateTree::create("bank");
    src_root->add_child(src_bank);

    StateTreeSynchroniser sync;
    sync.attach(src_root);

    // Add then remove a child on the nested node.
    src_bank->add_child(StateTree::create("voice"));

    auto add_deltas = sync.take_deltas();
    REQUIRE(add_deltas.size() == 1);
    REQUIRE(add_deltas[0].type == SyncDeltaType::ChildAdd);
    REQUIRE(add_deltas[0].key == "voice");
    REQUIRE(add_deltas[0].child_index == 0);

    auto dst_root = StateTree::create("root");
    auto dst_bank = StateTree::create("bank");
    dst_root->add_child(dst_bank);

    StateTreeSynchroniser::apply(*dst_root, add_deltas);

    // The nested node gained the child — root did not.
    REQUIRE(dst_bank->child_count() == 1);
    REQUIRE(dst_bank->child(0)->type_name() == "voice");
    REQUIRE(dst_root->child_count() == 1);  // still just "bank"

    // Now remove the nested child and confirm the removal also routes.
    src_bank->remove_child(0);
    auto rm_deltas = sync.take_deltas();
    REQUIRE(rm_deltas.size() == 1);
    REQUIRE(rm_deltas[0].type == SyncDeltaType::ChildRemove);
    REQUIRE(rm_deltas[0].child_index == 0);

    StateTreeSynchroniser::apply(*dst_root, rm_deltas);
    REQUIRE(dst_bank->child_count() == 0);
    REQUIRE(dst_root->child_count() == 1);  // "bank" untouched
}

TEST_CASE("StateTreeSynchroniser re-adding a removed child does not duplicate deltas",
          "[state][sync]") {
    // attach_subtree() installs listeners on every descendant; removing
    // a child must unregister them, otherwise re-adding a surviving
    // child stacks a second listener set and every later mutation emits
    // duplicate deltas.
    auto root = StateTree::create("root");
    auto bank = StateTree::create("bank");
    root->add_child(bank);
    auto voice = StateTree::create("voice");  // kept alive across remove
    bank->add_child(voice);

    StateTreeSynchroniser sync;
    sync.attach(root);

    bank->remove_child(0);   // remove "voice" — its subtree is still held
    bank->add_child(voice);  // re-add the same subtree
    sync.take_deltas();      // drain the ChildRemove + ChildAdd

    voice->set("gain", 1.0);
    auto deltas = sync.take_deltas();
    // Exactly one PropertySet — a stale listener left by the remove
    // would have produced a second, duplicate delta.
    REQUIRE(deltas.size() == 1);
    REQUIRE(deltas[0].type == SyncDeltaType::PropertySet);
    REQUIRE(deltas[0].key == "gain");
}

TEST_CASE("StateTreeSynchroniser detach after a removed subtree is destroyed is safe",
          "[state][sync]") {
    // A removed child with no surviving owner is destroyed; its raw
    // StateTree* must not linger in the synchroniser's id tables, or
    // detach() dereferences freed memory.
    auto root = StateTree::create("root");
    auto bank = StateTree::create("bank");
    root->add_child(bank);
    auto voice = StateTree::create("voice");
    bank->add_child(voice);
    voice->add_child(StateTree::create("osc"));  // nested grandchild

    StateTreeSynchroniser sync;
    sync.attach(root);

    bank->remove_child(0);  // remove "voice"
    voice.reset();          // drop the last owner — voice + osc destroyed

    sync.detach();          // must not touch the freed subtree's nodes

    // The synchroniser is still usable after detach.
    auto fresh = StateTree::create("root");
    sync.attach(fresh);
    fresh->set("ok", true);
    REQUIRE(sync.take_deltas().size() == 1);
}

// ── Thread-safety contract ───────────────────────────────────────────────
//
// StateTree is documented as "NOT thread-safe — caller must serialize".
// These fixtures pin the contract two ways:
//
//   1. Concurrent access works correctly when the caller wraps every
//      operation in an external mutex (the supported usage model).
//   2. The class does NOT secretly serialize itself — i.e. there is no
//      internal lock the caller can rely on. We verify this by reading the
//      documented behavior: a hammered, serialized workload produces an
//      observation count that matches the writer count exactly.
//
// The second clause is what TSan will catch if a future change accidentally
// drops the documented contract and starts mutating without external
// synchronization: run the same fixture under -fsanitize=thread with the
// `std::scoped_lock` removed and TSan will report a data race on
// `properties_` / `children_` / the listener vectors.

#include <mutex>
#include <thread>

TEST_CASE("StateTree: external mutex serializes concurrent writers + readers",
          "[state][tree][thread-safety][gap-doc]") {
    auto tree = StateTree::create("hammer");
    std::mutex tree_mtx;

    constexpr int kWriters = 4;
    constexpr int kIterations = 250;

    std::atomic<int> observed{0};
    {
        std::scoped_lock lk(tree_mtx);
        tree->add_listener([&](StateTree&, std::string_view,
                               const PropertyValue&, const PropertyValue&) {
            observed.fetch_add(1, std::memory_order_relaxed);
        });
    }

    auto writer = [&](int id) {
        for (int i = 0; i < kIterations; ++i) {
            std::scoped_lock lk(tree_mtx);
            tree->set("w" + std::to_string(id), int64_t(i));
        }
    };
    auto reader = [&] {
        for (int i = 0; i < kIterations; ++i) {
            std::scoped_lock lk(tree_mtx);
            (void)tree->property_names();
            (void)tree->child_count();
        }
    };

    std::vector<std::thread> ts;
    ts.reserve(kWriters + 2);
    for (int i = 0; i < kWriters; ++i) ts.emplace_back(writer, i);
    ts.emplace_back(reader);
    ts.emplace_back(reader);
    for (auto& t : ts) t.join();

    // Exactly kWriters * kIterations property-change notifications must
    // have fired. Any drop or duplicate would mean either the listener
    // dispatch dropped events under contention, or the contract changed.
    REQUIRE(observed.load() == kWriters * kIterations);

    // Final property values must reflect the last iteration of each writer.
    std::scoped_lock lk(tree_mtx);
    for (int i = 0; i < kWriters; ++i) {
        REQUIRE(tree->get_int("w" + std::to_string(i)) == kIterations - 1);
    }
}

TEST_CASE("StateTree: external mutex serializes concurrent child mutations",
          "[state][tree][thread-safety][gap-doc]") {
    auto root = StateTree::create("root");
    std::mutex root_mtx;

    constexpr int kThreads = 4;
    constexpr int kPerThread = 50;

    auto worker = [&](int id) {
        for (int i = 0; i < kPerThread; ++i) {
            std::scoped_lock lk(root_mtx);
            auto child = StateTree::create("t" + std::to_string(id));
            child->set("i", int64_t(i));
            root->add_child(child);
        }
    };

    std::vector<std::thread> ts;
    ts.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) ts.emplace_back(worker, i);
    for (auto& t : ts) t.join();

    std::scoped_lock lk(root_mtx);
    REQUIRE(root->child_count() == kThreads * kPerThread);
    // Each thread's children remain queryable as a group.
    for (int i = 0; i < kThreads; ++i) {
        auto group = root->find_children("t" + std::to_string(i));
        REQUIRE(static_cast<int>(group.size()) == kPerThread);
    }
}

TEST_CASE("ObservableValue: external mutex serializes concurrent set/get",
          "[state][tree][thread-safety][gap-doc]") {
    ObservableValue<int> obs(0);
    std::mutex mtx;

    std::atomic<int> notifications{0};
    {
        std::scoped_lock lk(mtx);
        obs.add_listener([&](int, int) {
            notifications.fetch_add(1, std::memory_order_relaxed);
        });
    }

    constexpr int kWriters = 4;
    constexpr int kIterations = 100;

    auto writer = [&](int base) {
        for (int i = 0; i < kIterations; ++i) {
            std::scoped_lock lk(mtx);
            obs.set(base * kIterations + i);
        }
    };

    std::vector<std::thread> ts;
    ts.reserve(kWriters);
    for (int i = 0; i < kWriters; ++i) ts.emplace_back(writer, i + 1);
    for (auto& t : ts) t.join();

    // Each set with a unique new value fires exactly one notification.
    REQUIRE(notifications.load() == kWriters * kIterations);
}

// ── Synchronized clone (single-process) ──────────────────────────────
// Single-process StateTree deep clone with listener wiring, matching the
// existing IPC-only StateTreeSynchroniser contract.

TEST_CASE("SyncedClone: deep copy reflects starting state",
          "[state][tree][synced-clone]") {
    auto src = StateTree::create("root");
    src->set("name", std::string("alpha"));
    src->set("level", int64_t(2));
    auto child = StateTree::create("child");
    child->set("v", 0.5);
    src->add_child(child);

    auto sync = src->clone_synced();
    auto clone = sync.clone();
    REQUIRE(clone->type_name() == "root");
    REQUIRE(clone->get_string("name") == "alpha");
    REQUIRE(clone->get_int("level") == 2);
    REQUIRE(clone->child_count() == 1);
    REQUIRE(clone->child(0)->type_name() == "child");
    // The clone is a distinct shared_ptr.
    REQUIRE(clone.get() != src.get());
    REQUIRE(clone->child(0).get() != child.get());
}

TEST_CASE("SyncedClone mirrors set / remove on original",
          "[state][tree][synced-clone]") {
    auto src = StateTree::create("root");
    src->set("a", int64_t(1));
    auto sync = src->clone_synced();
    auto clone = sync.clone();

    src->set("a", int64_t(99));
    REQUIRE(clone->get_int("a") == 99);

    src->set("b", std::string("new"));
    REQUIRE(clone->get_string("b") == "new");

    src->remove("a");
    REQUIRE_FALSE(clone->has("a"));
}

TEST_CASE("SyncedClone mirrors structured PropertyValue without shared storage surprises",
          "[state][tree][synced-clone]") {
    auto src = StateTree::create("root");
    auto sync = src->clone_synced();
    auto clone = sync.clone();

    src->set("structured", make_property_array({int64_t(1), make_property_object({{"name", std::string("copied")}})}));
    const auto& src_array = require_array(src->get("structured"));
    const auto& clone_array = require_array(clone->get("structured"));
    REQUIRE(&src_array != &clone_array);
    REQUIRE(std::get<std::string>(require_object(clone_array.values[1]).values.at("name")) == "copied");
}


TEST_CASE("SyncedClone mirrors add_child / remove_child on original",
          "[state][tree][synced-clone]") {
    auto src = StateTree::create("root");
    auto sync = src->clone_synced();
    auto clone = sync.clone();
    REQUIRE(clone->child_count() == 0);

    auto added = StateTree::create("added");
    added->set("k", int64_t(7));
    src->add_child(added);
    REQUIRE(clone->child_count() == 1);
    REQUIRE(clone->child(0)->type_name() == "added");
    REQUIRE(clone->child(0)->get_int("k") == 7);

    // Mutate the newly added subtree on the source side — wiring should
    // recurse into added children, so the clone's matching subtree
    // observes the change too.
    src->child(0)->set("k", int64_t(42));
    REQUIRE(clone->child(0)->get_int("k") == 42);

    src->remove_child(0);
    REQUIRE(clone->child_count() == 0);
}

TEST_CASE("SyncedClone observer fires on the clone tree",
          "[state][tree][synced-clone]") {
    auto src = StateTree::create("root");
    auto sync = src->clone_synced();
    auto clone = sync.clone();

    int seen = 0;
    PropertyValue last_new;
    clone->add_listener([&](StateTree& /*node*/, std::string_view /*prop*/,
                            const PropertyValue& /*old_v*/,
                            const PropertyValue& new_v) {
        ++seen;
        last_new = new_v;
    });

    src->set("trigger", int64_t(123));
    REQUIRE(seen == 1);
    REQUIRE(std::holds_alternative<int64_t>(last_new));
    REQUIRE(std::get<int64_t>(last_new) == 123);
}

TEST_CASE("SyncedClone detach stops mirroring further mutations",
          "[state][tree][synced-clone]") {
    auto src = StateTree::create("root");
    auto sync = src->clone_synced();
    auto clone = sync.clone();

    src->set("a", int64_t(1));
    REQUIRE(clone->get_int("a") == 1);
    REQUIRE(sync.is_attached());

    sync.detach();
    REQUIRE_FALSE(sync.is_attached());

    src->set("a", int64_t(2));
    REQUIRE(clone->get_int("a") == 1);  // detached → no mirror

    // Idempotent: a second detach is a no-op.
    sync.detach();
    REQUIRE_FALSE(sync.is_attached());
}

TEST_CASE("SyncedClone is move-only and survives the move",
          "[state][tree][synced-clone]") {
    auto src = StateTree::create("root");
    auto sync1 = src->clone_synced();
    auto sync2 = std::move(sync1);
    REQUIRE_FALSE(sync1.is_attached());
    REQUIRE(sync2.is_attached());

    src->set("k", int64_t(5));
    REQUIRE(sync2.clone()->get_int("k") == 5);
}

TEST_CASE("SyncedClone destructor detaches listeners",
          "[state][tree][synced-clone]") {
    auto src = StateTree::create("root");
    StateTree::Ptr captured_clone;
    {
        auto sync = src->clone_synced();
        captured_clone = sync.clone();
        src->set("x", int64_t(1));
        REQUIRE(captured_clone->get_int("x") == 1);
    }
    // sync destructor ran — clone is still alive but no longer mirrors.
    src->set("x", int64_t(2));
    REQUIRE(captured_clone->get_int("x") == 1);
}

// Synced-clone wiring must not dangle after child removal. When the
// synced source subtree is removed and no other shared_ptr keeps it
// alive, the wiring vector must skip listener-removal on the dead node
// instead of dereferencing a dangling raw pointer.
TEST_CASE("SyncedClone detach survives removed-and-dropped child subtree",
          "[state][tree][synced-clone]") {
    auto src = StateTree::create("root");
    auto child = StateTree::create("child");
    child->set("k", int64_t(7));
    src->add_child(child);
    auto sync = src->clone_synced();

    // Drop the local shared_ptr to `child` first, then remove it from
    // its parent — once the parent releases its slot the StateTree's
    // refcount hits zero and the node is destroyed. The wiring vector
    // still holds an entry for the dead node.
    child.reset();
    src->remove_child(0);

    // Detach must not crash on the now-dead wiring entry; the weak_ptr
    // lock returns null and the entry is skipped.
    REQUIRE_NOTHROW(sync.detach());
    REQUIRE_FALSE(sync.is_attached());
}

// ── Listener re-entrancy safety ─────────────────────────────────────────
//
// A listener may add/remove listeners or children on the same node while it
// runs. The fan-out snapshots before dispatch and rechecks liveness so this
// can never invalidate the live backing vector mid-iteration.

TEST_CASE("StateTree property listener removing itself during dispatch is safe",
          "[state][tree][reentrancy]") {
    auto t = StateTree::create("root");
    int self_calls = 0;
    int other_calls = 0;
    int self_id = -1;

    self_id = t->add_listener([&](StateTree& node, std::string_view,
                                  const PropertyValue&, const PropertyValue&) {
        ++self_calls;
        node.remove_listener(self_id);  // remove self mid-dispatch
    });
    t->add_listener([&](StateTree&, std::string_view,
                        const PropertyValue&, const PropertyValue&) {
        ++other_calls;
    });

    t->set("k", int64_t(1));
    t->set("k", int64_t(2));

    // Self fired exactly once (removed itself on the first notification);
    // the other listener fired on both notifications. No crash.
    REQUIRE(self_calls == 1);
    REQUIRE(other_calls == 2);
}

TEST_CASE("StateTree property listener removing a sibling during dispatch is "
          "not invoked for it",
          "[state][tree][reentrancy]") {
    auto t = StateTree::create("root");
    int a_calls = 0;
    int b_calls = 0;
    int b_id = -1;

    // Listener A removes listener B. Registration order matters: A runs first.
    t->add_listener([&](StateTree& node, std::string_view,
                        const PropertyValue&, const PropertyValue&) {
        ++a_calls;
        node.remove_listener(b_id);
    });
    b_id = t->add_listener([&](StateTree&, std::string_view,
                               const PropertyValue&, const PropertyValue&) {
        ++b_calls;
    });

    t->set("k", int64_t(1));

    // B was removed before its turn in the same dispatch — the liveness
    // recheck must skip it. A fired once, B never fired.
    REQUIRE(a_calls == 1);
    REQUIRE(b_calls == 0);
}

TEST_CASE("StateTree listener added during dispatch is not called for the "
          "in-flight notification",
          "[state][tree][reentrancy]") {
    auto t = StateTree::create("root");
    int late_calls = 0;
    bool added = false;

    t->add_listener([&](StateTree& node, std::string_view,
                        const PropertyValue&, const PropertyValue&) {
        if (!added) {
            added = true;
            node.add_listener([&](StateTree&, std::string_view,
                                  const PropertyValue&, const PropertyValue&) {
                ++late_calls;
            });
        }
    });

    t->set("k", int64_t(1));
    REQUIRE(late_calls == 0);  // not invoked for the notification that added it

    t->set("k", int64_t(2));
    REQUIRE(late_calls == 1);  // invoked on the next notification
}

TEST_CASE("StateTree child-added listener mutating children during dispatch is "
          "safe",
          "[state][tree][reentrancy]") {
    auto t = StateTree::create("root");
    int added_calls = 0;

    t->add_child_added_listener([&](StateTree& parent, StateTree& child, int) {
        ++added_calls;
        // Re-enter: append another child from inside the callback exactly once.
        if (child.type_name() != "grandchild")
            parent.add_child(StateTree::create("grandchild"));
    });

    t->add_child(StateTree::create("child"));

    // Fired for the original child and for the re-entrant grandchild add;
    // no crash from the nested fan-out.
    REQUIRE(added_calls == 2);
    REQUIRE(t->child_count() == 2);
}

TEST_CASE("StateTree child-removed listener removing another child during "
          "dispatch is safe",
          "[state][tree][reentrancy]") {
    auto t = StateTree::create("root");
    t->add_child(StateTree::create("a"));
    t->add_child(StateTree::create("b"));
    t->add_child(StateTree::create("c"));

    int removed_calls = 0;
    bool reentered = false;
    t->add_child_removed_listener([&](StateTree& parent, StateTree&, int) {
        ++removed_calls;
        if (!reentered && parent.child_count() > 0) {
            reentered = true;
            parent.remove_child(0);  // remove another child mid-dispatch
        }
    });

    REQUIRE_NOTHROW(t->remove_child(0));
    // Two removals fired (the original and the re-entrant one); one child left.
    REQUIRE(removed_calls == 2);
    REQUIRE(t->child_count() == 1);
}

// ── Cycle guard ─────────────────────────────────────────────────────────
//
// A node may not become its own descendant. add_child / insert_child reject
// self-parenting and ancestor-as-child, which would otherwise leak a
// shared_ptr ring and make deep_copy() / to_json() recurse forever.

TEST_CASE("StateTree add_child rejects self-parenting",
          "[state][tree][cycle]") {
    auto t = StateTree::create("root");
    int added_calls = 0;
    t->add_child_added_listener([&](StateTree&, StateTree&, int) {
        ++added_calls;
    });

    t->add_child(t);  // self — must be rejected, tree unchanged, no listener

    REQUIRE(t->child_count() == 0);
    REQUIRE(added_calls == 0);
    REQUIRE(t->parent() == nullptr);
    // Serialization must terminate (would hang on a cycle).
    REQUIRE_NOTHROW(t->to_json());
}

TEST_CASE("StateTree add_child rejects adding an ancestor as a child",
          "[state][tree][cycle]") {
    auto grandparent = StateTree::create("grandparent");
    auto parent = StateTree::create("parent");
    auto child = StateTree::create("child");
    grandparent->add_child(parent);
    parent->add_child(child);

    int added_calls = 0;
    child->add_child_added_listener([&](StateTree&, StateTree&, int) {
        ++added_calls;
    });

    // child.add_child(grandparent) would make grandparent a descendant of its
    // own descendant — reject it. Same for the direct parent.
    child->add_child(grandparent);
    child->insert_child(0, parent);

    REQUIRE(child->child_count() == 0);
    REQUIRE(added_calls == 0);
    // Original structure intact.
    REQUIRE(grandparent->child_count() == 1);
    REQUIRE(parent->child_count() == 1);
    REQUIRE(grandparent->child(0) == parent);
    REQUIRE(parent->child(0) == child);
    // deep_copy / to_json must terminate.
    REQUIRE_NOTHROW(grandparent->deep_copy());
    REQUIRE_NOTHROW(grandparent->to_json());
}

TEST_CASE("StateTree non-reentrant listener and child notifications still fire",
          "[state][tree][reentrancy]") {
    auto t = StateTree::create("root");
    int prop_calls = 0;
    int added_calls = 0;
    int removed_calls = 0;

    t->add_listener([&](StateTree&, std::string_view,
                        const PropertyValue&, const PropertyValue&) {
        ++prop_calls;
    });
    t->add_child_added_listener([&](StateTree&, StateTree&, int) {
        ++added_calls;
    });
    t->add_child_removed_listener([&](StateTree&, StateTree&, int) {
        ++removed_calls;
    });

    t->set("k", int64_t(1));
    auto c = StateTree::create("c");
    t->add_child(c);
    t->remove_child(0);

    REQUIRE(prop_calls == 1);
    REQUIRE(added_calls == 1);
    REQUIRE(removed_calls == 1);
}

TEST_CASE("StateTree sole self-removing listener with a heap capture is safe",
          "[state][tree][reentrancy]") {
    auto t = StateTree::create("root");
    int self_id = -1;
    // A heap-sized capture defeats std::function's small-object optimization,
    // so removing the listener mid-callback frees the closure body. The
    // running lambda reads the capture AFTER removing itself: a copy of the
    // executing std::function must keep that memory alive.
    std::string payload(256, 'x');
    int calls = 0;
    char observed = 0;

    self_id = t->add_listener(
        [&, payload](StateTree& node, std::string_view,
                     const PropertyValue&, const PropertyValue&) {
            ++calls;
            node.remove_listener(self_id);   // frees this closure on the slow path
            observed = payload.empty() ? '!' : payload.back();  // read after free?
        });

    REQUIRE_NOTHROW(t->set("k", int64_t(1)));
    REQUIRE(calls == 1);
    REQUIRE(observed == 'x');
    // Listener removed itself; a second set fires nothing.
    t->set("k", int64_t(2));
    REQUIRE(calls == 1);
}

// ── ObservableValue re-entrancy safety ──────────────────────────────────

TEST_CASE("ObservableValue listener removing a sibling during set is not "
          "invoked for it",
          "[state][observable][reentrancy]") {
    ObservableValue<int> v(0);
    int a_calls = 0;
    int b_calls = 0;
    int b_id = -1;

    v.add_listener([&](const int&, const int&) {
        ++a_calls;
        v.remove_listener(b_id);
    });
    b_id = v.add_listener([&](const int&, const int&) { ++b_calls; });

    v.set(1);
    REQUIRE(a_calls == 1);
    REQUIRE(b_calls == 0);
}

TEST_CASE("ObservableValue sole self-removing listener with a heap capture is "
          "safe",
          "[state][observable][reentrancy]") {
    ObservableValue<int> v(0);
    int self_id = -1;
    std::string payload(256, 'y');
    int calls = 0;
    char observed = 0;

    self_id = v.add_listener([&, payload](const int&, const int&) {
        ++calls;
        v.remove_listener(self_id);
        observed = payload.empty() ? '!' : payload.back();
    });

    REQUIRE_NOTHROW(v.set(1));
    REQUIRE(calls == 1);
    REQUIRE(observed == 'y');
    v.set(2);
    REQUIRE(calls == 1);
}

TEST_CASE("ObservableValue listener added during set is not called for the "
          "in-flight set",
          "[state][observable][reentrancy]") {
    ObservableValue<int> v(0);
    int late_calls = 0;
    bool added = false;

    v.add_listener([&](const int&, const int&) {
        if (!added) {
            added = true;
            v.add_listener([&](const int&, const int&) { ++late_calls; });
        }
    });

    v.set(1);
    REQUIRE(late_calls == 0);
    v.set(2);
    REQUIRE(late_calls == 1);
}
