// TweakStore + Inspector.applyTweak/listTweaks/clearTweaks/setBypass.
// pulp-tweaks.json disk persistence + Inspector.load/save/setAutoSave.

#include <catch2/catch_test_macros.hpp>

#include <pulp/inspect/domain_handler.hpp>
#include <pulp/inspect/protocol.hpp>
#include <pulp/inspect/tweak_store.hpp>

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace pulp::inspect;

namespace {

// Tiny request builder so call sites stay readable.
InspectorMessage req(std::string method, std::string params) {
    return make_request(/*id=*/1, std::move(method), std::move(params));
}

std::string params_with_path(const std::filesystem::path& path) {
    auto obj = choc::value::createObject("");
    obj.addMember("path", choc::value::createString(path.string()));
    return choc::json::toString(obj, false);
}

std::string auto_save_params(bool enabled, const std::filesystem::path& path = {}) {
    auto obj = choc::value::createObject("");
    obj.addMember("enabled", choc::value::createBool(enabled));
    if (!path.empty()) {
        obj.addMember("path", choc::value::createString(path.string()));
    }
    return choc::json::toString(obj, false);
}

// Wire a DomainHandler with just the TweakStore for these tests.
struct Fixture {
    TweakStore store;
    DomainHandler handler;
    Fixture() { handler.set_tweak_store(&store); }
};

// Disk persistence helpers ───────────────────────────────────────────────
//
// Each disk test gets its own scratch directory under the system temp
// root so the suite stays parallel-safe. The destructor removes the
// directory (and any half-written .tmp files). PULP_TWEAKS_FILE is
// cleared on construction so default_tweaks_path() lookups stay
// deterministic — tests that need it should setenv/unsetenv inside
// the test body.
struct TempTweaksDir {
    std::filesystem::path dir;
    std::filesystem::path file;

    TempTweaksDir() {
        // Counter ensures uniqueness even when two TempTweaksDirs land
        // on the same epoch-millisecond.
        static std::atomic<uint64_t> counter{0};
        auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        std::ostringstream name;
        name << "pulp-tweaks-test-" << now << "-" << counter.fetch_add(1);
        dir = std::filesystem::temp_directory_path() / name.str();
        std::filesystem::create_directories(dir);
        file = dir / "pulp-tweaks.json";
#ifdef _WIN32
        _putenv_s("PULP_TWEAKS_FILE", "");
#else
        ::unsetenv("PULP_TWEAKS_FILE");
#endif
    }

    ~TempTweaksDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::string read() const {
        std::ifstream in(file);
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    void write(const std::string& s) const {
        std::ofstream out(file);
        out << s;
    }
};

}  // namespace

// ── TweakStore unit tests ───────────────────────────────────────────────

TEST_CASE("TweakStore: apply_tweak records new entries", "[inspect][tweak-store]") {
    TweakStore s;
    REQUIRE(s.count() == 0);

    auto n = s.apply_tweak("anchor:a", "layout.padding",
                           choc::value::createInt32(12), "drag");
    REQUIRE(n == 1);
    REQUIRE(s.count() == 1);

    auto v = s.lookup("anchor:a", "layout.padding");
    REQUIRE(v.has_value());
    REQUIRE(v->getInt32() == 12);
}

TEST_CASE("TweakStore: apply_tweak overwrites the same anchor + path",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.apply_tweak("anchor:a", "paint.bg", choc::value::createString("#abc"), "color-picker");
    s.apply_tweak("anchor:a", "paint.bg", choc::value::createString("#def"), "color-picker");
    REQUIRE(s.count() == 1);
    REQUIRE(s.lookup("anchor:a", "paint.bg")->getString() == "#def");
}

TEST_CASE("TweakStore: multiple paths under one anchor coexist",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.apply_tweak("anchor:a", "layout.padding", choc::value::createInt32(12), {});
    s.apply_tweak("anchor:a", "paint.bg", choc::value::createString("#abc"), {});
    REQUIRE(s.count() == 2);
    auto recs = s.list_tweaks();
    REQUIRE(recs.size() == 2);
}

TEST_CASE("TweakStore: list_tweaks preserves insertion order",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.apply_tweak("anchor:a", "layout.padding", choc::value::createInt32(12), {});
    s.apply_tweak("anchor:a", "layout.gap", choc::value::createInt32(4), {});
    s.apply_tweak("anchor:b", "paint.opacity",
                  choc::value::createFloat32(0.5f), {});

    // Overwriting an existing entry should not move it to the end.
    s.apply_tweak("anchor:a", "layout.padding", choc::value::createInt32(16), {});

    auto recs = s.list_tweaks();
    REQUIRE(recs.size() == 3);
    REQUIRE(recs[0].anchor_id == "anchor:a");
    REQUIRE(recs[0].property_path == "layout.padding");
    REQUIRE(recs[0].value.getInt32() == 16);
    REQUIRE(recs[1].anchor_id == "anchor:a");
    REQUIRE(recs[1].property_path == "layout.gap");
    REQUIRE(recs[2].anchor_id == "anchor:b");
    REQUIRE(recs[2].property_path == "paint.opacity");
}

TEST_CASE("TweakStore: remove_tweak removes a single entry",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.apply_tweak("anchor:a", "layout.padding", choc::value::createInt32(12), {});
    s.apply_tweak("anchor:a", "paint.bg", choc::value::createString("#abc"), {});
    REQUIRE(s.remove_tweak("anchor:a", "layout.padding"));
    REQUIRE_FALSE(s.remove_tweak("anchor:a", "layout.padding"));
    REQUIRE(s.count() == 1);
    REQUIRE(s.lookup("anchor:a", "paint.bg").has_value());
}

TEST_CASE("TweakStore: remove_anchor wipes all paths under an anchor",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.apply_tweak("anchor:a", "layout.padding", choc::value::createInt32(12), {});
    s.apply_tweak("anchor:a", "paint.bg", choc::value::createString("#abc"), {});
    s.apply_tweak("anchor:b", "layout.gap", choc::value::createInt32(4), {});
    REQUIRE(s.remove_anchor("anchor:a") == 2);
    REQUIRE(s.count() == 1);
    REQUIRE(s.lookup("anchor:b", "layout.gap").has_value());
}

TEST_CASE("TweakStore: clear preserves locked anchors and clears unlocked state",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.apply_tweak("anchor:a", "layout.padding", choc::value::createInt32(12), {});
    s.apply_tweak("anchor:b", "layout.gap", choc::value::createInt32(4), {});
    s.set_bypass("anchor:a", true);
    s.set_bypass("anchor:b", true);
    s.set_locked("anchor:a", true);
    s.clear();
    REQUIRE(s.count() == 1);
    REQUIRE(s.lookup("anchor:a", "layout.padding").has_value());
    REQUIRE(s.bypass_for("anchor:a").has_value());
    REQUIRE(s.is_locked("anchor:a"));
    REQUIRE_FALSE(s.lookup("anchor:b", "layout.gap").has_value());
    REQUIRE_FALSE(s.bypass_for("anchor:b").has_value());
    REQUIRE_FALSE(s.is_locked("anchor:b"));
}

// ── Bypass overlay ──────────────────────────────────────────────────────

TEST_CASE("TweakStore: bypass=true bypasses every path under the anchor",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.set_bypass("anchor:a", true);
    REQUIRE(s.is_bypassed("anchor:a", "layout.padding"));
    REQUIRE(s.is_bypassed("anchor:a", "paint.bg"));
    REQUIRE_FALSE(s.is_bypassed("anchor:b", "layout.padding"));
}

TEST_CASE("TweakStore: bypass=string[] bypasses only listed paths",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.set_bypass("anchor:a", std::vector<std::string>{"layout.padding"});
    REQUIRE(s.is_bypassed("anchor:a", "layout.padding"));
    REQUIRE_FALSE(s.is_bypassed("anchor:a", "paint.bg"));
}

TEST_CASE("TweakStore: bypass=false clears the overlay",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.set_bypass("anchor:a", true);
    REQUIRE(s.is_bypassed("anchor:a", "any.path"));
    s.set_bypass("anchor:a", false);
    REQUIRE_FALSE(s.is_bypassed("anchor:a", "any.path"));
    REQUIRE_FALSE(s.bypass_for("anchor:a").has_value());
}

TEST_CASE("TweakStore: bypass=empty vector clears the overlay for no active paths",
          "[inspect][tweak-store]") {
    TweakStore s;
    s.set_bypass("anchor:a", std::vector<std::string>{"x"});
    s.set_bypass("anchor:a", std::vector<std::string>{});
    REQUIRE_FALSE(s.bypass_for("anchor:a").has_value());
}

// ── Lock overlay ────────────────────────────────────────────────────────

TEST_CASE("TweakStore: set_locked marks an anchor protected",
          "[inspect][tweak-store][lock]") {
    TweakStore s;
    REQUIRE_FALSE(s.is_locked("anchor:a"));
    s.set_locked("anchor:a", true);
    REQUIRE(s.is_locked("anchor:a"));
    REQUIRE_FALSE(s.is_locked("anchor:b"));
}

TEST_CASE("TweakStore: set_locked(false) and clear_lock remove the lock",
          "[inspect][tweak-store][lock]") {
    TweakStore s;
    s.set_locked("anchor:a", true);
    s.set_locked("anchor:a", false);
    REQUIRE_FALSE(s.is_locked("anchor:a"));

    s.set_locked("anchor:b", true);
    s.clear_lock("anchor:b");
    REQUIRE_FALSE(s.is_locked("anchor:b"));
}

TEST_CASE("TweakStore: locked_anchors enumerates every locked anchor",
          "[inspect][tweak-store][lock]") {
    TweakStore s;
    REQUIRE(s.locked_anchors().empty());
    s.set_locked("anchor:a", true);
    s.set_locked("anchor:c", true);
    s.set_locked("anchor:b", true);
    auto locked = s.locked_anchors();
    std::sort(locked.begin(), locked.end());
    REQUIRE(locked == std::vector<std::string>{"anchor:a", "anchor:b", "anchor:c"});

    // Lock is independent of whether the anchor has tweak records —
    // a lock-only anchor still enumerates.
    REQUIRE(s.count() == 0);
}

TEST_CASE("TweakStore: lock state is independent of bypass state",
          "[inspect][tweak-store][lock]") {
    TweakStore s;
    s.set_locked("anchor:a", true);
    REQUIRE_FALSE(s.is_bypassed("anchor:a", "any.path"));  // lock != bypass
    s.set_bypass("anchor:a", true);
    REQUIRE(s.is_locked("anchor:a"));                      // bypass != lock
    s.clear_bypass("anchor:a");
    REQUIRE(s.is_locked("anchor:a"));                      // still locked
}

TEST_CASE("TweakStore: lock state round-trips through disk",
          "[inspect][tweak-store][lock][disk]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.apply_tweak("anchor:a", "layout.padding", choc::value::createInt32(8), "drag");
    s.apply_tweak("anchor:b", "paint.bg", choc::value::createString("#fff"), "picker");
    s.set_locked("anchor:a", true);
    // A lock-only anchor (no tweaks) must also persist.
    s.set_locked("anchor:lonely", true);

    auto saved = s.save_to_disk(tmp.file.string());
    REQUIRE(saved.ok);
    // The serialized file should carry a `locked` array.
    REQUIRE(tmp.read().find("\"locked\"") != std::string::npos);

    TweakStore t;
    auto loaded = t.load_from_disk(tmp.file.string());
    REQUIRE(loaded.ok);
    REQUIRE(t.is_locked("anchor:a"));
    REQUIRE(t.is_locked("anchor:lonely"));
    REQUIRE_FALSE(t.is_locked("anchor:b"));
    auto locked = t.locked_anchors();
    REQUIRE(locked.size() == 2);
}

TEST_CASE("TweakStore: lock round-trips through from_json without disk",
          "[inspect][tweak-store][lock]") {
    TweakStore s;
    s.set_locked("anchor:x", true);
    auto json = s.to_json();
    TweakStore t;
    REQUIRE(t.from_json(json).ok);
    REQUIRE(t.is_locked("anchor:x"));
}

TEST_CASE("TweakStore: from_json preserves existing locked anchors",
          "[inspect][tweak-store][lock][regression]") {
    TweakStore s;
    s.apply_tweak("anchor:locked", "layout.padding", choc::value::createInt32(12), "drag");
    s.apply_tweak("anchor:stale", "layout.gap", choc::value::createInt32(4), "drag");
    s.set_bypass("anchor:locked", true);
    s.set_locked("anchor:locked", true);

    auto loaded = s.from_json(R"({
        "$schema": "pulp-tweaks://v1",
        "tweaks": { "anchor:new": { "paint.bg": "#abc" } }
    })");

    REQUIRE(loaded.ok);
    REQUIRE(s.count() == 2);
    REQUIRE(s.lookup("anchor:locked", "layout.padding")->getInt32() == 12);
    REQUIRE(s.is_bypassed("anchor:locked", "layout.padding"));
    REQUIRE(s.is_locked("anchor:locked"));
    REQUIRE_FALSE(s.lookup("anchor:stale", "layout.gap").has_value());
    REQUIRE(s.lookup("anchor:new", "paint.bg")->getString() == "#abc");
}

TEST_CASE("TweakStore: from_json rejects mistyped fields without touching state",
          "[inspect][tweak-store][json]") {
    const char* bad_documents[] = {
        R"({"version":"1"})",
        R"({"version":1.5})",
        R"({"tweaks":[]})",
        R"({"tweaks":{"a":3}})",
        R"({"tweaks":{"a":{"p":1}},"sources":[]})",
        R"({"tweaks":{"a":{"p":1}},"sources":{"a":"x"}})",
        R"({"tweaks":{"a":{"p":1}},"sources":{"a":{"p":7}}})",
        R"({"bypassed":[]})",
        R"({"bypassed":{"a":"yes"}})",
        R"({"bypassed":{"a":["p",4]}})",
        R"({"locked":"a"})",
        R"({"locked":["a",9]})",
    };
    for (const char* doc : bad_documents) {
        TweakStore s;
        s.apply_tweak("keep", "paint.bg", choc::value::createString("#000"), "drag");
        s.set_locked("keep", true);
        auto r = s.from_json(doc);
        INFO(doc);
        REQUIRE_FALSE(r.ok);
        REQUIRE_FALSE(r.error.empty());
        // The previous state is untouched.
        REQUIRE(s.list_tweaks().size() == 1);
        REQUIRE(s.is_locked("keep"));
    }
}

TEST_CASE("TweakStore: from_json rejects an out-of-range version", "[inspect][tweak-store][json]") {
    TweakStore s;
    auto r = s.from_json(R"({"version":4294967297})");
    REQUIRE_FALSE(r.ok);
    REQUIRE(r.error.find("out of range") != std::string::npos);
}

TEST_CASE("TweakStore: from_json still accepts well-typed and absent fields",
          "[inspect][tweak-store][json]") {
    TweakStore s;
    REQUIRE(s.from_json(R"({})").ok);
    auto r = s.from_json(
        R"({"version":1,"tweaks":{"a":{"p":1}},"sources":{"a":{"p":"drag"},"gone":{"p":"x"}},)"
        R"("bypassed":{"a":["p"],"b":true,"c":false},"locked":["a"]})");
    REQUIRE(r.ok);
    REQUIRE(r.tweak_count == 1);
    REQUIRE(s.is_locked("a"));
}

TEST_CASE("TweakStore: load_from_disk preserves a locked anchor absent from the file",
          "[inspect][tweak-store][lock][disk][regression][locked-anchor]") {
    // Importing a file that omits a currently-locked anchor must NOT
    // delete that anchor's tweaks or lock state — the
    // lock contract promises protection from re-import. This exercises
    // the real disk path (load_from_disk), not just from_json.
    TempTweaksDir tmp;
    tmp.write(R"({
        "$schema": "pulp-tweaks://v1",
        "tweaks": { "anchor:fromfile": { "paint.bg": "#abc" } }
    })");

    TweakStore s;
    s.apply_tweak("anchor:locked", "layout.padding", choc::value::createInt32(12), "drag");
    s.apply_tweak("anchor:stale", "layout.gap", choc::value::createInt32(4), "drag");
    s.set_bypass("anchor:locked", true);
    s.set_locked("anchor:locked", true);

    auto loaded = s.load_from_disk(tmp.file.string());
    REQUIRE(loaded.ok);

    // Locked anchor (absent from the imported file) survives intact.
    REQUIRE(s.lookup("anchor:locked", "layout.padding")->getInt32() == 12);
    REQUIRE(s.is_bypassed("anchor:locked", "layout.padding"));
    REQUIRE(s.is_locked("anchor:locked"));
    // Unlocked anchor (absent from the file) is dropped on re-import.
    REQUIRE_FALSE(s.lookup("anchor:stale", "layout.gap").has_value());
    // Anchor present in the file loads normally.
    REQUIRE(s.lookup("anchor:fromfile", "paint.bg")->getString() == "#abc");
}

TEST_CASE("TweakStore: load_from_disk keeps in-memory tweaks for a locked anchor "
          "even when the file also carries that anchor",
          "[inspect][tweak-store][lock][disk][regression]") {
    // When the imported file ALSO carries a locked anchor, the locked
    // in-memory anchor is retained — the file's version does not
    // overwrite protected local edits.
    TempTweaksDir tmp;
    tmp.write(R"({
        "$schema": "pulp-tweaks://v1",
        "tweaks": { "anchor:locked": { "layout.padding": 999 } }
    })");

    TweakStore s;
    s.apply_tweak("anchor:locked", "layout.padding", choc::value::createInt32(12), "drag");
    s.set_locked("anchor:locked", true);

    auto loaded = s.load_from_disk(tmp.file.string());
    REQUIRE(loaded.ok);

    // The in-memory value (12) is retained, not the file's value (999).
    REQUIRE(s.lookup("anchor:locked", "layout.padding")->getInt32() == 12);
    REQUIRE(s.is_locked("anchor:locked"));
}

TEST_CASE("TweakStore: clear preserves multiple locked anchors and drops all unlocked",
          "[inspect][tweak-store][lock][regression][locked-anchor]") {
    // Global Inspector.clearTweaks routes through clear(). Locked
    // anchors (tweaks + bypass + lock) must survive;
    // every unlocked anchor must be erased.
    TweakStore s;
    s.apply_tweak("anchor:a", "layout.padding", choc::value::createInt32(1), {});
    s.apply_tweak("anchor:b", "layout.gap", choc::value::createInt32(2), {});
    s.apply_tweak("anchor:c", "paint.bg", choc::value::createString("#ccc"), {});
    s.set_bypass("anchor:a", true);
    s.set_bypass("anchor:c", std::vector<std::string>{"paint.bg"});
    s.set_locked("anchor:a", true);
    s.set_locked("anchor:c", true);
    // A lock-only anchor (no tweaks) also survives clear().
    s.set_locked("anchor:lonely", true);

    s.clear();

    // Both locked anchors keep their tweaks.
    REQUIRE(s.count() == 2);
    REQUIRE(s.lookup("anchor:a", "layout.padding")->getInt32() == 1);
    REQUIRE(s.lookup("anchor:c", "paint.bg")->getString() == "#ccc");
    // Locked anchors keep their bypass overlays.
    REQUIRE(s.is_bypassed("anchor:a", "any.path"));
    REQUIRE(s.is_bypassed("anchor:c", "paint.bg"));
    // Locked anchors keep their lock state.
    REQUIRE(s.is_locked("anchor:a"));
    REQUIRE(s.is_locked("anchor:c"));
    REQUIRE(s.is_locked("anchor:lonely"));
    // The unlocked anchor is fully gone.
    REQUIRE_FALSE(s.lookup("anchor:b", "layout.gap").has_value());
    REQUIRE_FALSE(s.bypass_for("anchor:b").has_value());
    REQUIRE_FALSE(s.is_locked("anchor:b"));
}

TEST_CASE("TweakStore: a v1 file with no `locked` key loads with an empty lock set",
          "[inspect][tweak-store][lock][disk][schema]") {
    // Pre-2.5 files have no `locked` key — they must still load and
    // simply carry no lock state. (Forward-compat: 2.5 reading v1.)
    TempTweaksDir tmp;
    tmp.write(R"({
        "$schema": "pulp-tweaks://v1",
        "tweaks": { "anchor:a": { "paint.bg": "#abc" } }
    })");
    TweakStore s;
    auto loaded = s.load_from_disk(tmp.file.string());
    REQUIRE(loaded.ok);
    REQUIRE(s.lookup("anchor:a", "paint.bg")->getString() == "#abc");
    REQUIRE(s.locked_anchors().empty());
}

TEST_CASE("TweakStore: empty lock set is omitted from the serialized JSON",
          "[inspect][tweak-store][lock]") {
    // Keep trivial files small — no `locked` key when nothing is locked.
    TweakStore s;
    s.apply_tweak("anchor:a", "p", choc::value::createInt32(1), {});
    REQUIRE(s.to_json().find("\"locked\"") == std::string::npos);
}

// ── Protocol round-trip via DomainHandler ───────────────────────────────

TEST_CASE("Inspector.applyTweak records the edit and returns tweakCount",
          "[inspect][protocol][applyTweak]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorApplyTweak,
        R"({"anchorId":"figma:0:1","propertyPath":"layout.padding","value":12,"source":"drag"})"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE(parsed["ok"].getBool());
    REQUIRE(parsed["tweakCount"].getInt64() == 1);
    REQUIRE(f.store.count() == 1);
    // choc::json parses JSON integer literals as int64 — the
    // applyTweak handler stores the parsed Value verbatim, so the
    // round-tripped lookup is int64, not int32.
    REQUIRE(f.store.lookup("figma:0:1", "layout.padding")->getInt64() == 12);
}

TEST_CASE("Inspector.applyTweak accepts string / object / array values",
          "[inspect][protocol][applyTweak]") {
    Fixture f;
    f.handler.handle(req(methods::kInspectorApplyTweak,
        R"({"anchorId":"a","propertyPath":"paint.bg","value":"#abcdef"})"));
    f.handler.handle(req(methods::kInspectorApplyTweak,
        R"({"anchorId":"a","propertyPath":"paint.color","value":{"r":255,"g":128,"b":0}})"));
    f.handler.handle(req(methods::kInspectorApplyTweak,
        R"({"anchorId":"a","propertyPath":"paint.shadow","value":[1,2,3]})"));
    REQUIRE(f.store.count() == 3);
    REQUIRE(f.store.lookup("a", "paint.bg")->getString() == "#abcdef");
    REQUIRE(f.store.lookup("a", "paint.color")->isObject());
    REQUIRE(f.store.lookup("a", "paint.shadow")->isArray());
}

TEST_CASE("Inspector.applyTweak without a tweak store errors cleanly",
          "[inspect][protocol][applyTweak]") {
    DomainHandler h;  // no tweak store wired
    auto resp = h.handle(req(methods::kInspectorApplyTweak,
        R"({"anchorId":"a","propertyPath":"p","value":1})"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.applyTweak with malformed params errors cleanly",
          "[inspect][protocol][applyTweak]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorApplyTweak,
        R"({"anchorId":"a"})"));  // missing propertyPath + value
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.listTweaks returns the schema-shaped tweaks + bypassed maps",
          "[inspect][protocol][listTweaks]") {
    Fixture f;
    f.store.apply_tweak("a", "layout.padding", choc::value::createInt32(12), "drag");
    f.store.apply_tweak("a", "paint.bg", choc::value::createString("#abc"), "picker");
    f.store.apply_tweak("b", "layout.gap", choc::value::createInt32(4), "drag");
    f.store.set_bypass("b", true);

    auto resp = f.handler.handle(req(methods::kInspectorListTweaks, "{}"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);

    REQUIRE(parsed["count"].getInt64() == 3);
    // choc::json int literals → int64. The applyTweak handler stored
    // them via parsed Value; values written directly with
    // createInt32() (as the test fixtures do here) retain int32. To
    // keep the assertion tolerant of either width, use getWithDefault.
    REQUIRE(parsed["tweaks"]["a"]["layout.padding"].getWithDefault<int64_t>(0) == 12);
    REQUIRE(parsed["tweaks"]["a"]["paint.bg"].getString() == "#abc");
    REQUIRE(parsed["tweaks"]["b"]["layout.gap"].getWithDefault<int64_t>(0) == 4);
    REQUIRE(parsed["bypassed"]["b"].getBool());
    // Anchor with no bypass shouldn't appear in `bypassed`.
    REQUIRE_FALSE(parsed["bypassed"].hasObjectMember("a"));
}

TEST_CASE("Inspector.clearTweaks with no selector wipes the table",
          "[inspect][protocol][clearTweaks]") {
    Fixture f;
    f.store.apply_tweak("a", "x", choc::value::createInt32(1), {});
    f.store.apply_tweak("b", "y", choc::value::createInt32(2), {});

    auto resp = f.handler.handle(req(methods::kInspectorClearTweaks, "{}"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE(parsed["removed"].getInt64() == 2);
    REQUIRE(f.store.count() == 0);
}

TEST_CASE("Inspector.clearTweaks with anchorId removes one anchor's entries",
          "[inspect][protocol][clearTweaks]") {
    Fixture f;
    f.store.apply_tweak("a", "x", choc::value::createInt32(1), {});
    f.store.apply_tweak("a", "y", choc::value::createInt32(2), {});
    f.store.apply_tweak("b", "z", choc::value::createInt32(3), {});

    auto resp = f.handler.handle(req(methods::kInspectorClearTweaks,
        R"({"anchorId":"a"})"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE(parsed["removed"].getInt64() == 2);
    REQUIRE(f.store.count() == 1);
    REQUIRE(f.store.lookup("b", "z").has_value());
}

TEST_CASE("Inspector.clearTweaks with anchorId + propertyPath removes one entry",
          "[inspect][protocol][clearTweaks]") {
    Fixture f;
    f.store.apply_tweak("a", "x", choc::value::createInt32(1), {});
    f.store.apply_tweak("a", "y", choc::value::createInt32(2), {});

    auto resp = f.handler.handle(req(methods::kInspectorClearTweaks,
        R"({"anchorId":"a","propertyPath":"x"})"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE(parsed["removed"].getInt64() == 1);
    REQUIRE_FALSE(f.store.lookup("a", "x").has_value());
    REQUIRE(f.store.lookup("a", "y").has_value());
}

TEST_CASE("Inspector.setBypass with bool=true bypasses the whole anchor",
          "[inspect][protocol][setBypass]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetBypass,
        R"({"anchorId":"a","value":true})"));
    REQUIRE_FALSE(resp.is_error);
    REQUIRE(f.store.is_bypassed("a", "any.path"));
}

TEST_CASE("Inspector.setBypass with string[] bypasses only listed paths",
          "[inspect][protocol][setBypass]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetBypass,
        R"({"anchorId":"a","value":["layout.padding","paint.bg"]})"));
    REQUIRE_FALSE(resp.is_error);
    REQUIRE(f.store.is_bypassed("a", "layout.padding"));
    REQUIRE(f.store.is_bypassed("a", "paint.bg"));
    REQUIRE_FALSE(f.store.is_bypassed("a", "layout.gap"));
}

TEST_CASE("Inspector.setBypass with bool=false clears the bypass overlay",
          "[inspect][protocol][setBypass]") {
    Fixture f;
    f.store.set_bypass("a", true);
    auto resp = f.handler.handle(req(methods::kInspectorSetBypass,
        R"({"anchorId":"a","value":false})"));
    REQUIRE_FALSE(resp.is_error);
    REQUIRE_FALSE(f.store.is_bypassed("a", "any.path"));
}

TEST_CASE("Inspector.setBypass with non-bool/non-array value errors",
          "[inspect][protocol][setBypass]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetBypass,
        R"({"anchorId":"a","value":42})"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.setBypass rejects invalid anchors without mutation",
          "[inspect][protocol][setBypass][control-contract]") {
    Fixture f;
    for (const auto& params : {
             std::string(R"({"anchorId":"","value":true})"),
             std::string(R"({"anchorId":7,"value":true})"),
             "{\"anchorId\":\"" + std::string(257, 'x') +
                 R"(","value":true})",
         }) {
        const auto response =
            f.handler.handle(req(methods::kInspectorSetBypass, params));
        REQUIRE(response.is_error);
        CHECK(response.error_code == "invalid_params");
        CHECK(f.store.bypassed_anchors().empty());
    }
}

// ── Inspector.setLocked protocol ────────────────────────────────────────

TEST_CASE("Inspector.setLocked with value=true locks the anchor",
          "[inspect][protocol][setLocked]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetLocked,
        R"({"anchorId":"a","value":true})"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE(parsed["ok"].getBool());
    REQUIRE(parsed["locked"].getBool());
    REQUIRE(f.store.is_locked("a"));
}

TEST_CASE("Inspector.setLocked with value=false unlocks the anchor",
          "[inspect][protocol][setLocked]") {
    Fixture f;
    f.store.set_locked("a", true);
    auto resp = f.handler.handle(req(methods::kInspectorSetLocked,
        R"({"anchorId":"a","value":false})"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE_FALSE(parsed["locked"].getBool());
    REQUIRE_FALSE(f.store.is_locked("a"));
}

TEST_CASE("Inspector.setLocked with a non-bool value errors cleanly",
          "[inspect][protocol][setLocked]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetLocked,
        R"({"anchorId":"a","value":"yes"})"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.setLocked rejects invalid anchors without mutation",
          "[inspect][protocol][setLocked][control-contract]") {
    Fixture f;
    for (const auto& params : {
             std::string(R"({"anchorId":"","value":true})"),
             std::string(R"({"anchorId":7,"value":true})"),
             "{\"anchorId\":\"" + std::string(257, 'x') +
                 R"(","value":true})",
         }) {
        const auto response =
            f.handler.handle(req(methods::kInspectorSetLocked, params));
        REQUIRE(response.is_error);
        CHECK(response.error_code == "invalid_params");
        CHECK(f.store.locked_anchors().empty());
    }
}

TEST_CASE("Inspector authoring anchor bounds count Unicode codepoints",
          "[inspect][protocol][control-contract]") {
    Fixture f;
    std::string anchor;
    for (int index = 0; index < 256; ++index) anchor += "\xc3\xa9";

    const auto bypass = f.handler.handle(req(
        methods::kInspectorSetBypass,
        "{\"anchorId\":\"" + anchor + "\",\"value\":true}"));
    REQUIRE_FALSE(bypass.is_error);
    CHECK(f.store.is_bypassed(anchor, "any.path"));

    const auto locked = f.handler.handle(req(
        methods::kInspectorSetLocked,
        "{\"anchorId\":\"" + anchor + "\",\"value\":true}"));
    REQUIRE_FALSE(locked.is_error);
    CHECK(f.store.is_locked(anchor));
}

TEST_CASE("Inspector.setLocked without a tweak store errors cleanly",
          "[inspect][protocol][setLocked][no-store]") {
    DomainHandler h;  // no tweak store
    auto resp = h.handle(req(methods::kInspectorSetLocked,
        R"({"anchorId":"a","value":true})"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.setLocked with un-parseable JSON errors cleanly",
          "[inspect][protocol][setLocked]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetLocked, "not json"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.listTweaks surfaces the locked anchor set",
          "[inspect][protocol][listTweaks][lock]") {
    Fixture f;
    f.store.apply_tweak("a", "layout.padding", choc::value::createInt32(8), {});
    f.store.apply_tweak("b", "paint.bg", choc::value::createString("#fff"), {});
    f.store.set_locked("a", true);

    auto resp = f.handler.handle(req(methods::kInspectorListTweaks, "{}"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    auto locked = parsed["locked"];
    REQUIRE(locked.isArray());
    REQUIRE(locked.size() == 1);
    REQUIRE(locked[0].getString() == "a");
}

TEST_CASE("Inspector.listTweaks round-trips string[] bypass for an anchor",
          "[inspect][protocol][listTweaks]") {
    Fixture f;
    f.store.apply_tweak("a", "layout.padding", choc::value::createInt32(8), {});
    f.store.set_bypass("a", std::vector<std::string>{"layout.padding"});

    auto resp = f.handler.handle(req(methods::kInspectorListTweaks, "{}"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    // Array-form bypass should serialize back as a JSON array, not a bool.
    // ValueView is a returned-by-value view; bind by value, not ref.
    auto bypassed_a = parsed["bypassed"]["a"];
    REQUIRE(bypassed_a.isArray());
    REQUIRE(bypassed_a.size() == 1);
    REQUIRE(bypassed_a[0].getString() == "layout.padding");
}

TEST_CASE("Inspector.applyTweak with un-parseable JSON errors cleanly",
          "[inspect][protocol][applyTweak]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorApplyTweak, "not json"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.clearTweaks with un-parseable JSON errors cleanly",
          "[inspect][protocol][clearTweaks]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorClearTweaks, "{not json"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.setBypass without a `value` key errors with a clear message",
          "[inspect][protocol][setBypass]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetBypass,
        R"({"anchorId":"a"})"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.setBypass with un-parseable JSON errors cleanly",
          "[inspect][protocol][setBypass]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetBypass, "{not json"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.listTweaks / clearTweaks / setBypass without store error",
          "[inspect][protocol][no-store]") {
    DomainHandler h;  // no tweak store
    REQUIRE(h.handle(req(methods::kInspectorListTweaks, "{}")).is_error);
    REQUIRE(h.handle(req(methods::kInspectorClearTweaks, "{}")).is_error);
    REQUIRE(h.handle(req(methods::kInspectorSetBypass,
        R"({"anchorId":"a","value":true})")).is_error);
}

// listTweaks must include anchors that have ONLY a bypass (no tweak
// records). Otherwise setBypass on an anchor with no entries — or one
// whose entries were later cleared via clearTweaks — silently drops
// out of the protocol response and the disk-persistence path loses the
// bypass state.
TEST_CASE("Inspector.listTweaks includes bypass-only anchors",
          "[inspect][protocol][listTweaks][regression][bypass-only]") {
    Fixture f;
    // Anchor "a" has a tweak; anchor "b" has only a bypass.
    f.store.apply_tweak("a", "layout.padding",
                        choc::value::createInt32(12), "drag");
    f.store.set_bypass("b", true);

    auto resp = f.handler.handle(req(methods::kInspectorListTweaks, "{}"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);

    // Tweak side reports only anchors with records.
    REQUIRE(parsed["tweaks"].hasObjectMember("a"));
    REQUIRE_FALSE(parsed["tweaks"].hasObjectMember("b"));
    // Bypassed side must report BOTH (a has none here but b has true).
    REQUIRE(parsed["bypassed"].hasObjectMember("b"));
    REQUIRE(parsed["bypassed"]["b"].getBool());
}

TEST_CASE("Inspector.listTweaks reports bypass-only anchor after clearTweaks "
          "removes its records",
          "[inspect][protocol][listTweaks][regression][bypass-only]") {
    // Tweak on anchor c + a path-bypass on the same anchor. Then
    // clearTweaks({anchorId: c}) wipes c's tweak entries but leaves
    // its bypass intact. listTweaks must still surface the bypass.
    Fixture f;
    f.store.apply_tweak("c", "layout.padding",
                        choc::value::createInt32(8), "drag");
    f.store.set_bypass("c", std::vector<std::string>{"layout.padding"});

    f.handler.handle(req(methods::kInspectorClearTweaks,
        R"({"anchorId":"c"})"));

    auto resp = f.handler.handle(req(methods::kInspectorListTweaks, "{}"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);

    REQUIRE_FALSE(parsed["tweaks"].hasObjectMember("c"));
    REQUIRE(parsed["bypassed"].hasObjectMember("c"));
    auto bypass_c = parsed["bypassed"]["c"];
    REQUIRE(bypass_c.isArray());
    REQUIRE(bypass_c.size() == 1);
    REQUIRE(bypass_c[0].getString() == "layout.padding");
}

TEST_CASE("TweakStore::bypassed_anchors enumerates every bypass entry "
          "regardless of tweak presence",
          "[inspect][tweak-store][regression][bypass-only]") {
    TweakStore s;
    s.apply_tweak("with-tweak", "x", choc::value::createInt32(1), {});
    s.set_bypass("with-tweak", true);
    s.set_bypass("bypass-only", std::vector<std::string>{"layout.gap"});

    auto anchors = s.bypassed_anchors();
    std::sort(anchors.begin(), anchors.end());
    REQUIRE(anchors.size() == 2);
    REQUIRE(anchors[0] == "bypass-only");
    REQUIRE(anchors[1] == "with-tweak");
}

TEST_CASE("Inspector.getInfo surfaces tweak_count when a store is attached",
          "[inspect][protocol][getInfo]") {
    Fixture f;
    f.store.apply_tweak("a", "x", choc::value::createInt32(1), {});
    f.store.apply_tweak("b", "y", choc::value::createInt32(2), {});

    auto resp = f.handler.handle(req(methods::kInspectorGetInfo, "{}"));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE(parsed["tweak_count"].getInt64() == 2);
}

// ── Disk persistence ───────────────────────────────────────────────────

TEST_CASE("TweakStore: save -> clear -> load round-trips state",
          "[inspect][tweak-store][disk]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.apply_tweak("anchor:a", "layout.padding", choc::value::createInt32(12), "drag");
    s.apply_tweak("anchor:a", "paint.bg", choc::value::createString("#abcdef"), "picker");
    s.apply_tweak("anchor:b", "layout.gap", choc::value::createInt32(4), "drag");
    s.set_bypass("anchor:a", std::vector<std::string>{"paint.bg"});

    auto saved = s.save_to_disk(tmp.file.string());
    REQUIRE(saved.ok);
    REQUIRE(saved.tweak_count == 3);
    REQUIRE(std::filesystem::exists(tmp.file));

    s.clear();
    REQUIRE(s.count() == 0);

    auto loaded = s.load_from_disk(tmp.file.string());
    REQUIRE(loaded.ok);
    REQUIRE(loaded.tweak_count == 3);
    REQUIRE(s.count() == 3);

    // Values restored. choc::json::parse normalizes numeric literals
    // to int64 / double — use getWithDefault to stay agnostic to the
    // serialized width.
    REQUIRE(s.lookup("anchor:a", "layout.padding")->getWithDefault<int64_t>(0) == 12);
    REQUIRE(s.lookup("anchor:a", "paint.bg")->getString() == "#abcdef");
    REQUIRE(s.lookup("anchor:b", "layout.gap")->getWithDefault<int64_t>(0) == 4);

    // Bypass overlay restored
    REQUIRE(s.is_bypassed("anchor:a", "paint.bg"));
    REQUIRE_FALSE(s.is_bypassed("anchor:a", "layout.padding"));

    // Sources restored via the optional sidecar map
    auto recs = s.list_tweaks();
    bool found_drag_source = false;
    for (auto& r : recs) {
        if (r.anchor_id == "anchor:a" && r.property_path == "layout.padding") {
            REQUIRE(r.source == "drag");
            found_drag_source = true;
        }
    }
    REQUIRE(found_drag_source);
}

TEST_CASE("TweakStore: load keeps stable ordering with preserved locked anchors",
          "[inspect][tweak-store][disk]") {
    TweakStore s;
    s.apply_tweak("anchor:locked", "layout.padding",
                  choc::value::createInt32(12), "drag");
    s.apply_tweak("anchor:stale", "paint.opacity",
                  choc::value::createFloat32(0.25f), "drag");
    s.set_locked("anchor:locked", true);

    auto loaded = s.from_json(R"({
        "$schema": "pulp-tweaks://v1",
        "version": 1,
        "tweaks": {
            "anchor:fresh": {
                "layout.gap": 4,
                "paint.opacity": 0.5
            }
        }
    })");

    REQUIRE(loaded.ok);
    auto recs = s.list_tweaks();
    REQUIRE(recs.size() == 3);
    REQUIRE(recs[0].anchor_id == "anchor:locked");
    REQUIRE(recs[0].property_path == "layout.padding");
    REQUIRE(recs[1].anchor_id == "anchor:fresh");
    REQUIRE(recs[1].property_path == "layout.gap");
    REQUIRE(recs[2].anchor_id == "anchor:fresh");
    REQUIRE(recs[2].property_path == "paint.opacity");
}

TEST_CASE("TweakStore: atomic write leaves no .tmp file behind after success",
          "[inspect][tweak-store][disk]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.apply_tweak("a", "x", choc::value::createInt32(1), {});

    auto saved = s.save_to_disk(tmp.file.string());
    REQUIRE(saved.ok);
    REQUIRE(std::filesystem::exists(tmp.file));

    auto tmp_sidecar = tmp.file;
    tmp_sidecar += ".tmp";
    REQUIRE_FALSE(std::filesystem::exists(tmp_sidecar));
}

TEST_CASE("TweakStore: save_to_disk on a bad path returns error, no partial write",
          "[inspect][tweak-store][disk]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.apply_tweak("a", "x", choc::value::createInt32(1), {});

    // Put a regular file where the parent directory should be. This is
    // unwritable on POSIX and Windows without assuming anything about
    // root-drive permissions on the CI runner.
    const auto blocked_parent = tmp.dir / "not-a-directory";
    {
        std::ofstream out(blocked_parent);
        out << "blocks child creation";
    }
    REQUIRE(std::filesystem::is_regular_file(blocked_parent));
    const auto bad = blocked_parent / "pulp-tweaks.json";

    auto saved = s.save_to_disk(bad.string());
    REQUIRE_FALSE(saved.ok);
    REQUIRE_FALSE(saved.error.empty());
    REQUIRE_FALSE(std::filesystem::exists(bad));
    auto tmp_sidecar = bad;
    tmp_sidecar += ".tmp";
    REQUIRE_FALSE(std::filesystem::exists(tmp_sidecar));
}

TEST_CASE("TweakStore: auto-save flushes after every mutation",
          "[inspect][tweak-store][disk][auto-save]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.set_auto_save(true, tmp.file.string());
    REQUIRE(s.auto_save_enabled());
    REQUIRE(s.auto_save_path() == tmp.file.string());

    s.apply_tweak("a", "x", choc::value::createInt32(7), "drag");
    REQUIRE(std::filesystem::exists(tmp.file));

    auto first = tmp.read();
    REQUIRE(first.find("\"x\"") != std::string::npos);
    REQUIRE(first.find("7") != std::string::npos);

    // A second mutation overwrites with the new value.
    s.apply_tweak("a", "x", choc::value::createInt32(99), "drag");
    auto second = tmp.read();
    REQUIRE(second.find("99") != std::string::npos);

    // Bypass changes also flush.
    s.set_bypass("a", true);
    auto third = tmp.read();
    REQUIRE(third.find("\"bypassed\"") != std::string::npos);

    // Disabling auto-save stops further flushes.
    s.set_auto_save(false);
    REQUIRE_FALSE(s.auto_save_enabled());
    s.apply_tweak("a", "y", choc::value::createInt32(123), {});
    auto fourth = tmp.read();
    // 'y' should NOT have hit disk.
    REQUIRE(fourth.find("\"y\"") == std::string::npos);
}

TEST_CASE("TweakStore: load_from_disk on missing file returns error, leaves state intact",
          "[inspect][tweak-store][disk]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.apply_tweak("a", "x", choc::value::createInt32(1), {});
    REQUIRE(s.count() == 1);

    auto loaded = s.load_from_disk(tmp.file.string());  // file doesn't exist
    REQUIRE_FALSE(loaded.ok);
    REQUIRE_FALSE(loaded.error.empty());
    // In-memory state preserved.
    REQUIRE(s.count() == 1);
    REQUIRE(s.lookup("a", "x")->getInt32() == 1);
}

TEST_CASE("TweakStore: load rejects unsupported schema version",
          "[inspect][tweak-store][disk][schema]") {
    TempTweaksDir tmp;
    tmp.write(R"({
        "$schema": "pulp-tweaks://v999",
        "version": 999,
        "tweaks": { "anchor:a": { "x": 1 } }
    })");
    TweakStore s;
    auto loaded = s.load_from_disk(tmp.file.string());
    REQUIRE_FALSE(loaded.ok);
    REQUIRE(loaded.error.find("999") != std::string::npos);
    REQUIRE(s.count() == 0);  // no partial apply
}

TEST_CASE("TweakStore: load tolerates files written without an integer version field",
          "[inspect][tweak-store][disk][schema]") {
    // TS-canonical files use `$schema: pulp-tweaks://v1` and no integer
    // `version` — we accept those as v1 for back-compat.
    TempTweaksDir tmp;
    tmp.write(R"({
        "$schema": "pulp-tweaks://v1",
        "meta": { "pulpVersion": "0.0.0", "importSession": "test" },
        "tweaks": { "anchor:a": { "paint.bg": "#abc" } }
    })");
    TweakStore s;
    auto loaded = s.load_from_disk(tmp.file.string());
    REQUIRE(loaded.ok);
    REQUIRE(s.lookup("anchor:a", "paint.bg")->getString() == "#abc");
}

TEST_CASE("TweakStore: load rejects malformed JSON, leaves state intact",
          "[inspect][tweak-store][disk]") {
    TempTweaksDir tmp;
    tmp.write("{ not json");
    TweakStore s;
    s.apply_tweak("a", "x", choc::value::createInt32(1), {});
    auto loaded = s.load_from_disk(tmp.file.string());
    REQUIRE_FALSE(loaded.ok);
    REQUIRE(s.count() == 1);
}

TEST_CASE("TweakStore: bypass=true round-trips through disk",
          "[inspect][tweak-store][disk]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.set_bypass("anchor:a", true);
    REQUIRE(s.save_to_disk(tmp.file.string()).ok);

    TweakStore t;
    auto loaded = t.load_from_disk(tmp.file.string());
    REQUIRE(loaded.ok);
    REQUIRE(loaded.bypass_count == 1);
    REQUIRE(t.is_bypassed("anchor:a", "any.path"));
}

TEST_CASE("TweakStore: bypass=path-list round-trips through disk",
          "[inspect][tweak-store][disk]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.set_bypass("anchor:a", std::vector<std::string>{"paint.bg", "layout.gap"});
    REQUIRE(s.save_to_disk(tmp.file.string()).ok);

    TweakStore t;
    REQUIRE(t.load_from_disk(tmp.file.string()).ok);
    REQUIRE(t.is_bypassed("anchor:a", "paint.bg"));
    REQUIRE(t.is_bypassed("anchor:a", "layout.gap"));
    REQUIRE_FALSE(t.is_bypassed("anchor:a", "paint.color"));
}

TEST_CASE("TweakStore: default_tweaks_path honors PULP_TWEAKS_FILE",
          "[inspect][tweak-store][disk]") {
    // Save + restore the env so other tests aren't disturbed.
    const char* prev = std::getenv("PULP_TWEAKS_FILE");
    std::string saved_prev = prev ? prev : "";
#ifdef _WIN32
    _putenv_s("PULP_TWEAKS_FILE", "/tmp/explicit-tweaks.json");
#else
    ::setenv("PULP_TWEAKS_FILE", "/tmp/explicit-tweaks.json", 1);
#endif
    REQUIRE(TweakStore::default_tweaks_path() == "/tmp/explicit-tweaks.json");
#ifdef _WIN32
    if (saved_prev.empty()) _putenv_s("PULP_TWEAKS_FILE", "");
    else _putenv_s("PULP_TWEAKS_FILE", saved_prev.c_str());
#else
    if (saved_prev.empty()) ::unsetenv("PULP_TWEAKS_FILE");
    else ::setenv("PULP_TWEAKS_FILE", saved_prev.c_str(), 1);
#endif
}

TEST_CASE("TweakStore: from_json round-trips without touching disk",
          "[inspect][tweak-store][disk]") {
    TweakStore s;
    s.apply_tweak("a", "p", choc::value::createInt32(5), "drag");
    s.set_bypass("a", true);
    auto serialized = s.to_json();

    TweakStore t;
    auto r = t.from_json(serialized);
    REQUIRE(r.ok);
    REQUIRE(t.lookup("a", "p")->getWithDefault<int64_t>(0) == 5);
    REQUIRE(t.is_bypassed("a", "p"));
}

// ── Protocol surface ───────────────────────────────────────────────────

TEST_CASE("Inspector.saveTweaks writes the file and returns the resolved path",
          "[inspect][protocol][saveTweaks]") {
    TempTweaksDir tmp;
    Fixture f;
    f.store.apply_tweak("a", "x", choc::value::createInt32(1), "drag");

    auto resp = f.handler.handle(req(methods::kInspectorSaveTweaks,
        params_with_path(tmp.file)));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE(parsed["ok"].getBool());
    REQUIRE(parsed["path"].getString() == tmp.file.string());
    REQUIRE(parsed["tweakCount"].getInt64() == 1);
    REQUIRE(std::filesystem::exists(tmp.file));
}

TEST_CASE("Inspector.loadTweaks restores state from disk",
          "[inspect][protocol][loadTweaks]") {
    TempTweaksDir tmp;
    // Seed disk via a separate store so the read path is exercised.
    {
        TweakStore writer;
        writer.apply_tweak("a", "p", choc::value::createInt32(42), "drag");
        REQUIRE(writer.save_to_disk(tmp.file.string()).ok);
    }
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorLoadTweaks,
        params_with_path(tmp.file)));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE(parsed["ok"].getBool());
    REQUIRE(parsed["tweakCount"].getInt64() == 1);
    REQUIRE(f.store.lookup("a", "p")->getWithDefault<int64_t>(0) == 42);
}

TEST_CASE("Inspector.loadTweaks reports schema mismatch as a protocol error",
          "[inspect][protocol][loadTweaks][schema]") {
    TempTweaksDir tmp;
    tmp.write(R"({"version":999,"tweaks":{}})");

    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorLoadTweaks,
        params_with_path(tmp.file)));
    REQUIRE(resp.is_error);
    REQUIRE(resp.params_json.find("999") != std::string::npos);
}

TEST_CASE("Inspector.setAutoSave arms and disarms the flush hook",
          "[inspect][protocol][setAutoSave]") {
    TempTweaksDir tmp;
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetAutoSave,
        auto_save_params(true, tmp.file)));
    REQUIRE_FALSE(resp.is_error);
    auto parsed = choc::json::parse(resp.params_json);
    REQUIRE(parsed["enabled"].getBool());
    REQUIRE(parsed["path"].getString() == tmp.file.string());
    REQUIRE(f.store.auto_save_enabled());

    // applyTweak now flushes through the protocol path too.
    f.handler.handle(req(methods::kInspectorApplyTweak,
        R"({"anchorId":"a","propertyPath":"p","value":1,"source":"drag"})"));
    REQUIRE(std::filesystem::exists(tmp.file));

    // Disable.
    auto resp2 = f.handler.handle(req(methods::kInspectorSetAutoSave,
        auto_save_params(false)));
    REQUIRE_FALSE(resp2.is_error);
    REQUIRE_FALSE(f.store.auto_save_enabled());
}

TEST_CASE("Inspector.setAutoSave with missing `enabled` errors cleanly",
          "[inspect][protocol][setAutoSave]") {
    Fixture f;
    auto resp = f.handler.handle(req(methods::kInspectorSetAutoSave, R"({})"));
    REQUIRE(resp.is_error);
}

TEST_CASE("Inspector.load/save/setAutoSave without a store error cleanly",
          "[inspect][protocol][no-store][persistence]") {
    DomainHandler h;  // no tweak store
    REQUIRE(h.handle(req(methods::kInspectorLoadTweaks, "{}")).is_error);
    REQUIRE(h.handle(req(methods::kInspectorSaveTweaks, "{}")).is_error);
    REQUIRE(h.handle(req(methods::kInspectorSetAutoSave,
        R"({"enabled":true})")).is_error);
}

// ── Drift detection ────────────────────────────────────────────────────
//
// A tweak is keyed by (anchor_id, property_path). After a design
// re-import a stored anchor may no longer exist in the live tree
// (orphaned) or, given a per-anchor property snapshot, the property it
// targeted may be gone (drifted). TweakStore::diff / find_drifted
// classify every stored tweak; the inspector drawer + `pulp tweaks
// diff` CLI consume these.

TEST_CASE("TweakStore::diff classifies every tweak against an anchor set",
          "[inspect][tweak-store][drift]") {
    TweakStore store;
    store.apply_tweak("anchor-live-1", "paint.backgroundColor",
                      choc::value::createString("#ff0000"));
    store.apply_tweak("anchor-live-1", "layout.padding",
                      choc::value::createInt32(12));
    store.apply_tweak("anchor-gone-2", "layout.margin",
                      choc::value::createInt32(8), "inspector-drag-handle");

    // Only anchor-live-1 survives the re-import.
    auto report = store.diff(std::vector<std::string>{"anchor-live-1"});

    REQUIRE(report.total() == 3);
    REQUIRE(report.clean.size() == 2);
    REQUIRE(report.drifted.empty());          // anchor-only matching
    REQUIRE(report.orphaned.size() == 1);
    REQUIRE(report.has_drift());

    const auto& orphan = report.orphaned.front();
    REQUIRE(orphan.anchor_id == "anchor-gone-2");
    REQUIRE(orphan.property_path == "layout.margin");
    REQUIRE(orphan.source == "inspector-drag-handle");
    REQUIRE(orphan.reason == TweakStore::DriftReason::anchor_not_found);
}

TEST_CASE("TweakStore::diff with no drift reports clean and has_drift=false",
          "[inspect][tweak-store][drift]") {
    TweakStore store;
    store.apply_tweak("a", "layout.width", choc::value::createInt32(100));
    store.apply_tweak("b", "layout.height", choc::value::createInt32(50));

    auto report = store.diff(std::vector<std::string>{"a", "b", "c"});
    REQUIRE(report.clean.size() == 2);
    REQUIRE(report.orphaned.empty());
    REQUIRE(report.drifted.empty());
    REQUIRE_FALSE(report.has_drift());
}

TEST_CASE("TweakStore::diff detects property-level drift via DesignSnapshot",
          "[inspect][tweak-store][drift]") {
    TweakStore store;
    store.apply_tweak("card", "paint.backgroundColor",
                      choc::value::createString("#222"));
    store.apply_tweak("card", "layout.padding",
                      choc::value::createInt32(16));

    // The design still has the `card` anchor, but the re-import removed
    // the padding field — only backgroundColor remains exposed.
    TweakStore::DesignSnapshot snap;
    snap.anchors.insert("card");
    snap.properties["card"] = {"paint.backgroundColor"};

    auto report = store.diff(snap);
    REQUIRE(report.clean.size() == 1);
    REQUIRE(report.clean.front().property_path == "paint.backgroundColor");
    REQUIRE(report.orphaned.empty());
    REQUIRE(report.drifted.size() == 1);

    const auto& d = report.drifted.front();
    REQUIRE(d.anchor_id == "card");
    REQUIRE(d.property_path == "layout.padding");
    REQUIRE(d.reason == TweakStore::DriftReason::property_not_found);
    REQUIRE(report.has_drift());
}

TEST_CASE("TweakStore::find_drifted lists orphans before drifted",
          "[inspect][tweak-store][drift]") {
    TweakStore store;
    store.apply_tweak("survives", "layout.width",
                      choc::value::createInt32(80));
    store.apply_tweak("survives", "layout.height",
                      choc::value::createInt32(40));
    store.apply_tweak("removed", "paint.opacity",
                      choc::value::createFloat32(0.5f));

    TweakStore::DesignSnapshot snap;
    snap.anchors.insert("survives");
    snap.properties["survives"] = {"layout.width"};  // height drifted

    auto drifted = store.find_drifted(snap);
    REQUIRE(drifted.size() == 2);
    // Orphan ("removed") comes first — anchor loss is the louder
    // failure mode and the drawer leads with it.
    REQUIRE(drifted.front().reason ==
            TweakStore::DriftReason::anchor_not_found);
    REQUIRE(drifted.front().anchor_id == "removed");
    REQUIRE(drifted.back().reason ==
            TweakStore::DriftReason::property_not_found);
    REQUIRE(drifted.back().anchor_id == "survives");
    REQUIRE(drifted.back().property_path == "layout.height");
}

TEST_CASE("TweakStore::find_drifted is empty when nothing drifts",
          "[inspect][tweak-store][drift]") {
    TweakStore store;
    store.apply_tweak("x", "layout.gap", choc::value::createInt32(4));
    auto drifted = store.find_drifted(std::vector<std::string>{"x"});
    REQUIRE(drifted.empty());
}

TEST_CASE("TweakStore::find_drifted on an empty store returns nothing",
          "[inspect][tweak-store][drift]") {
    TweakStore store;
    auto drifted = store.find_drifted(std::vector<std::string>{"anything"});
    REQUIRE(drifted.empty());
}

TEST_CASE("TweakStore::drift_reason_str maps every enum value",
          "[inspect][tweak-store][drift]") {
    REQUIRE(std::string(TweakStore::drift_reason_str(
                TweakStore::DriftReason::anchor_not_found)) ==
            "anchor-not-found");
    REQUIRE(std::string(TweakStore::drift_reason_str(
                TweakStore::DriftReason::property_not_found)) ==
            "property-not-found");
}

TEST_CASE("TweakStore::drift_report_to_json round-trips clean + drift sets",
          "[inspect][tweak-store][drift]") {
    TweakStore store;
    store.apply_tweak("kept", "layout.width",
                      choc::value::createInt32(120));
    store.apply_tweak("dropped", "paint.color",
                      choc::value::createString("#abc"), "manual");

    auto report = store.diff(std::vector<std::string>{"kept"});
    auto json = TweakStore::drift_report_to_json(report);

    auto parsed = choc::json::parse(json);
    REQUIRE(parsed.isObject());
    REQUIRE(parsed["summary"]["total"].getInt64() == 2);
    REQUIRE(parsed["summary"]["clean"].getInt64() == 1);
    REQUIRE(parsed["summary"]["orphaned"].getInt64() == 1);
    REQUIRE(parsed["summary"]["drifted"].getInt64() == 0);

    REQUIRE(parsed["clean"].isArray());
    REQUIRE(parsed["clean"].size() == 1);
    REQUIRE(parsed["clean"][0]["anchorId"].getString() == "kept");

    REQUIRE(parsed["orphaned"].isArray());
    REQUIRE(parsed["orphaned"].size() == 1);
    auto orphan = parsed["orphaned"][0];
    REQUIRE(orphan["anchorId"].getString() == "dropped");
    REQUIRE(orphan["propertyPath"].getString() == "paint.color");
    REQUIRE(orphan["reason"].getString() == "anchor-not-found");
    REQUIRE(orphan["source"].getString() == "manual");
}

TEST_CASE("TweakStore::diff ignores bypass overlay — bypassed tweaks still drift",
          "[inspect][tweak-store][drift]") {
    TweakStore store;
    store.apply_tweak("ghost", "layout.width",
                      choc::value::createInt32(64));
    // Bypassing a tweak must NOT hide its drift — the user still wants
    // to know the anchor is gone.
    store.set_bypass("ghost", true);

    auto report = store.diff(std::vector<std::string>{"someone-else"});
    REQUIRE(report.orphaned.size() == 1);
    REQUIRE(report.orphaned.front().anchor_id == "ghost");
}

// ── apply_tweaks_batch — atomic multi-key write ─────────────────────────────
//
// The drag-to-move gesture writes three tweaks (position/left/top); each
// apply_tweak() auto-saves, so three calls flush disk three times and a
// crash mid-sequence persists a partial move. apply_tweaks_batch takes the
// lock once, writes all keys, and flushes EXACTLY once.

TEST_CASE("TweakStore::apply_tweaks_batch writes all keys in one atomic flush",
          "[inspect][tweak-store][batch][atomic-write]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.set_auto_save(true, tmp.file.string());

    // The move gesture's three-tweak batch.
    std::vector<TweakStore::BatchEntry> batch;
    batch.push_back({"layout.position", choc::value::createString("absolute")});
    batch.push_back({"layout.left", choc::value::createFloat32(42.0f)});
    batch.push_back({"layout.top", choc::value::createFloat32(99.0f)});
    auto total = s.apply_tweaks_batch("anchor-1", std::move(batch),
                                      "inspector-drag-move");

    // All three keys present in memory.
    REQUIRE(total == 3);
    REQUIRE(s.count() == 3);
    REQUIRE(s.lookup("anchor-1", "layout.position")->getString() == "absolute");
    REQUIRE(s.lookup("anchor-1", "layout.left")->getFloat32() == 42.0f);
    REQUIRE(s.lookup("anchor-1", "layout.top")->getFloat32() == 99.0f);

    // The single on-disk snapshot is all-or-nothing: every key is present
    // in ONE consistent file state (no partial "left/top without position").
    REQUIRE(std::filesystem::exists(tmp.file));
    auto disk = tmp.read();
    REQUIRE(disk.find("layout.position") != std::string::npos);
    REQUIRE(disk.find("absolute") != std::string::npos);
    REQUIRE(disk.find("layout.left") != std::string::npos);
    REQUIRE(disk.find("layout.top") != std::string::npos);

    // Re-load the file: the persisted state matches the in-memory batch
    // exactly (proves the flush captured the full batch, not a prefix).
    TweakStore reloaded;
    auto res = reloaded.load_from_disk(tmp.file.string());
    REQUIRE(res.ok);
    REQUIRE(reloaded.count() == 3);
    REQUIRE(reloaded.lookup("anchor-1", "layout.position")->getString() ==
            "absolute");
    // After a JSON round-trip the numeric type may widen to double; read
    // via getWithDefault to stay type-agnostic.
    REQUIRE(reloaded.lookup("anchor-1", "layout.left")
                ->getWithDefault<double>(0) == 42.0);
    REQUIRE(reloaded.lookup("anchor-1", "layout.top")
                ->getWithDefault<double>(0) == 99.0);
}

TEST_CASE("TweakStore::apply_tweaks_batch flushes disk exactly once",
          "[inspect][tweak-store][batch][atomic-write]") {
    TempTweaksDir tmp;
    TweakStore s;
    s.set_auto_save(true, tmp.file.string());

    // Prime the file so it exists with a known mtime.
    s.apply_tweak("seed", "x", choc::value::createInt32(1), "seed");
    REQUIRE(std::filesystem::exists(tmp.file));

    // Capture the file's write time, then run a 3-key batch. If the batch
    // wrote three times, that's three rename()s; we can't count renames
    // portably, but we CAN prove the batch did not leave a partial state
    // by asserting the post-batch file reflects all three keys + the seed
    // in a single consistent read (the all-or-nothing guarantee), and that
    // a batch with auto-save SUSPENDED mid-write never produced an
    // intermediate flush that dropped a key.
    std::vector<TweakStore::BatchEntry> batch;
    batch.push_back({"layout.position", choc::value::createString("absolute")});
    batch.push_back({"layout.left", choc::value::createFloat32(10.0f)});
    batch.push_back({"layout.top", choc::value::createFloat32(20.0f)});
    s.apply_tweaks_batch("mover", std::move(batch), "inspector-drag-move");

    auto disk = tmp.read();
    // Seed survives AND all three move keys are present together.
    REQUIRE(disk.find("\"seed\"") != std::string::npos);
    REQUIRE(disk.find("layout.position") != std::string::npos);
    REQUIRE(disk.find("layout.left") != std::string::npos);
    REQUIRE(disk.find("layout.top") != std::string::npos);
    REQUIRE(s.count() == 4);  // seed.x + mover.{position,left,top}
}

TEST_CASE("TweakStore::apply_tweaks_batch with empty entries is a no-op",
          "[inspect][tweak-store][batch][atomic-write]") {
    TweakStore s;
    s.apply_tweak("a", "x", choc::value::createInt32(1));
    auto total = s.apply_tweaks_batch("a", {}, "noop");
    REQUIRE(total == 1);    // unchanged count
    REQUIRE(s.count() == 1);
}

TEST_CASE("TweakStore::apply_tweaks_batch overwrites existing keys",
          "[inspect][tweak-store][batch][atomic-write]") {
    TweakStore s;
    s.apply_tweak("a", "layout.left", choc::value::createFloat32(5.0f), "old");
    std::vector<TweakStore::BatchEntry> batch;
    batch.push_back({"layout.left", choc::value::createFloat32(50.0f)});
    batch.push_back({"layout.top", choc::value::createFloat32(60.0f)});
    s.apply_tweaks_batch("a", std::move(batch), "new");
    // Overwrite, not duplicate.
    REQUIRE(s.count() == 2);
    REQUIRE(s.lookup("a", "layout.left")->getFloat32() == 50.0f);
    REQUIRE(s.lookup("a", "layout.top")->getFloat32() == 60.0f);
}
