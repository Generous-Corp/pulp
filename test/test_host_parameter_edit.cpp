// test_host_parameter_edit.cpp — editor parameter-write provenance (WAH-5).
//
// The bug: the VST3 adapter decided a StateStore write came from the editor by
// checking whether a gesture was OPEN. That is an inference, and it is wrong in
// a case users hit constantly — host automation arriving while the user holds a
// knob. The automation landed in the store, "is a gesture open?" said yes, and
// the adapter echoed the host's own value back at it through performEdit().
//
// The second defect was quieter: the callback read `get_normalized(id)` TWICE
// per reported edit — once for performEdit, once for setParamNormalized — so a
// write landing between the two reads reported one logical change as two
// different values.
//
// These tests interleave host automation with editor edits during an open
// gesture and assert the exact begin/value/end stream, because ordering is what
// hosts actually latch on for touch/latch automation and undo grouping.

#include <catch2/catch_test_macros.hpp>

#include <pulp/format/editor_host.hpp>
#include <pulp/format/host_parameter_edit.hpp>
#include <pulp/state/store.hpp>

#include <chrono>
#include <cmath>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace pulp::format;
using pulp::state::ParamID;
using pulp::state::StateStore;

namespace {

/// Records the exact protocol stream so ORDER is assertable, not just counts.
struct EditLog {
    struct Entry {
        enum class Kind { begin, value, end } kind;
        ParamID id;
        float normalized = 0.0f;
    };
    std::vector<Entry> entries;

    HostParameterEditBridge::Callbacks callbacks() {
        return {
            [this](ParamID id) { entries.push_back({Entry::Kind::begin, id, 0.0f}); },
            [this](ParamID id, float n, float) { entries.push_back({Entry::Kind::value, id, n}); },
            [this](ParamID id) { entries.push_back({Entry::Kind::end, id, 0.0f}); },
        };
    }

    /// Compact rendering ("B V(0.5) E") so a failure message shows the stream.
    std::string stream() const {
        std::string s;
        for (const auto& e : entries) {
            if (!s.empty()) s += ' ';
            switch (e.kind) {
                case Entry::Kind::begin: s += 'B'; break;
                case Entry::Kind::end: s += 'E'; break;
                case Entry::Kind::value: s += 'V'; break;
            }
        }
        return s;
    }

    size_t count(Entry::Kind kind) const {
        size_t n = 0;
        for (const auto& e : entries)
            if (e.kind == kind) ++n;
        return n;
    }
};

constexpr ParamID kGain = 1;

void add_unit_param(StateStore& store, ParamID id, const char* name) {
    pulp::state::ParamInfo info;
    info.id = id;
    info.name = name;
    info.range = {0.0f, 1.0f, 0.5f};
    store.add_parameter(info);
}

}  // namespace

TEST_CASE("an editor gesture produces begin, value, end in order",
          "[host-parameter-edit][wah-5]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    store.begin_gesture(kGain);
    store.set_normalized(kGain, 0.75f);
    store.end_gesture(kGain);

    // The final value is reported BEFORE the gesture closes, so a host that
    // latches on end records where the control actually landed.
    REQUIRE(log.stream() == "B V V E");
    REQUIRE(log.entries.front().kind == EditLog::Entry::Kind::begin);
    REQUIRE(log.entries.back().kind == EditLog::Entry::Kind::end);
}

TEST_CASE("every reported edit carries one coherent normalized snapshot",
          "[host-parameter-edit][wah-5]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    store.begin_gesture(kGain);
    store.set_normalized(kGain, 0.25f);
    store.end_gesture(kGain);

    for (const auto& e : log.entries) {
        if (e.kind != EditLog::Entry::Kind::value) continue;
        // The old code read get_normalized() twice per edit and handed the two
        // results to two different host calls.
        REQUIRE(e.normalized == 0.25f);
    }
}

TEST_CASE("an edit is reported with the value it wrote, not a later host write",
          "[host-parameter-edit][automation]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    // Registered before the bridge, so it runs first on the editor's write:
    // host automation lands between the edit and the bridge's report.
    auto automation = store.add_listener(
        [&store](ParamID id, float) {
            if (id != kGain || pulp::format::in_non_editor_parameter_write())
                return;
            const pulp::format::ScopedHostParameterWrite host_write;
            store.set_normalized(kGain, 0.9f);
        },
        pulp::state::ListenerThread::Audio);
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    store.begin_gesture(kGain);
    store.set_normalized(kGain, 0.25f);
    REQUIRE(log.stream() == "B V");
    REQUIRE(log.entries.back().normalized == 0.25f);
    REQUIRE(store.get_normalized(kGain) == 0.9f);
}

TEST_CASE("host automation during an open gesture is NOT echoed back",
          "[host-parameter-edit][wah-5]") {
    // The exact interleaving that broke: the user is holding a knob (gesture
    // open) when the host plays back automation into the same parameter.
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    store.begin_gesture(kGain);
    store.set_normalized(kGain, 0.6f);  // the user's edit — reportable
    const size_t after_user_edit = log.entries.size();

    {
        const ScopedHostParameterWrite host_write;
        store.set_normalized(kGain, 0.1f);  // the host's own value
        store.set_normalized(kGain, 0.2f);
    }

    REQUIRE(log.entries.size() == after_user_edit);  // nothing added
    store.end_gesture(kGain);
}

TEST_CASE("a host write outside any gesture is also silent",
          "[host-parameter-edit][wah-5]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    const ScopedHostParameterWrite host_write;
    store.set_normalized(kGain, 0.9f);

    REQUIRE(log.entries.empty());
}

TEST_CASE("processor-originated writes are not reported as editor edits",
          "[host-parameter-edit][wah-5]") {
    // Output parameters a plug-in writes during process() reach the host
    // through the adapter's own output-parameter path; reporting them here
    // would double-report them.
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    const ScopedProcessorParameterWrite processor_write;
    store.set_normalized(kGain, 0.33f);

    REQUIRE(log.entries.empty());
}

TEST_CASE("origin scopes nest and only lift at the outermost exit",
          "[host-parameter-edit][wah-5]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    {
        const ScopedHostParameterWrite outer;
        {
            const ScopedHostParameterWrite inner;
            store.set_normalized(kGain, 0.2f);
        }
        // Still inside `outer` — a naive boolean flag would have re-enabled
        // reporting here and leaked the rest of the host's writes.
        store.set_normalized(kGain, 0.3f);
        REQUIRE(log.entries.empty());
    }

    store.set_normalized(kGain, 0.4f);
    REQUIRE(log.count(EditLog::Entry::Kind::value) == 1);
}

TEST_CASE("editor edits resume immediately after a host write",
          "[host-parameter-edit][wah-5]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    store.begin_gesture(kGain);
    {
        const ScopedHostParameterWrite host_write;
        store.set_normalized(kGain, 0.1f);
    }
    store.set_normalized(kGain, 0.8f);  // user moved the knob again
    store.end_gesture(kGain);

    // begin, the user's value, the end-of-gesture final value, end. The host's
    // write contributed nothing.
    REQUIRE(log.stream() == "B V V E");
    REQUIRE(log.entries[1].normalized == 0.8f);
}

TEST_CASE("a write from a non-editor thread is not reported",
          "[host-parameter-edit][wah-5]") {
    // Host automation is applied on the AUDIO thread. The thread check alone
    // must reject it, with no origin scope required — an adapter that forgets
    // to mark a scope still cannot echo audio-thread automation.
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    std::thread audio([&] { store.set_normalized(kGain, 0.45f); });
    audio.join();

    REQUIRE(log.entries.empty());
    // And the store DID take the value — suppression is about reporting, not
    // about dropping the host's automation.
    REQUIRE(store.get_normalized(kGain) == 0.45f);
}

TEST_CASE("would_report reflects the calling thread and origin scope",
          "[host-parameter-edit][wah-5]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    REQUIRE(bridge.would_report());
    {
        const ScopedHostParameterWrite host_write;
        REQUIRE_FALSE(bridge.would_report());
    }
    REQUIRE(bridge.would_report());

    bool other_thread_reports = true;
    std::thread t([&] { other_thread_reports = bridge.would_report(); });
    t.join();
    REQUIRE_FALSE(other_thread_reports);
}

TEST_CASE("an origin scope on one thread does not silence another",
          "[host-parameter-edit][wah-5]") {
    // The scopes are thread_local: a host write in flight on the audio thread
    // must not suppress a genuine editor edit happening at the same moment.
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    std::thread other([] {
        const ScopedHostParameterWrite host_write;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    });
    // Meanwhile, on the editor thread:
    store.set_normalized(kGain, 0.55f);
    other.join();

    REQUIRE(log.count(EditLog::Entry::Kind::value) == 1);
}

TEST_CASE("a bare editor write is reported as a whole begin, value, end bracket",
          "[host-parameter-edit][bracket]") {
    // A script-style setParam is a store write with no gesture open. VST3
    // allows performEdit only between beginEdit and endEdit, so the bridge
    // must supply the bracket itself.
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    store.set_normalized(kGain, 0.4f);

    REQUIRE(log.stream() == "B V E");
    REQUIRE(log.entries[1].normalized == 0.4f);
    REQUIRE(log.entries[0].id == kGain);
    REQUIRE(log.entries[2].id == kGain);
}

TEST_CASE("repeated bare writes each carry their own bracket", "[host-parameter-edit][bracket]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    store.set_normalized(kGain, 0.2f);
    store.set_normalized(kGain, 0.6f);

    REQUIRE(log.stream() == "B V E B V E");
}

TEST_CASE("a write inside an open gesture is not bracketed a second time",
          "[host-parameter-edit][bracket]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    store.begin_gesture(kGain);
    store.set_normalized(kGain, 0.3f);
    store.set_normalized(kGain, 0.5f);
    store.end_gesture(kGain);

    REQUIRE(log.count(EditLog::Entry::Kind::begin) == 1);
    REQUIRE(log.count(EditLog::Entry::Kind::end) == 1);
    REQUIRE(log.entries.front().kind == EditLog::Entry::Kind::begin);
    REQUIRE(log.entries.back().kind == EditLog::Entry::Kind::end);
}

TEST_CASE("destroying the bridge stops all reporting",
          "[host-parameter-edit][wah-5]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    {
        HostParameterEditBridge bridge(store, log.callbacks());
        store.set_normalized(kGain, 0.6f);
        REQUIRE(log.count(EditLog::Entry::Kind::value) == 1);
    }

    store.begin_gesture(kGain);
    store.set_normalized(kGain, 0.7f);
    store.end_gesture(kGain);

    // The editor is gone; a late store write must not reach a dead adapter.
    REQUIRE(log.count(EditLog::Entry::Kind::value) == 1);
    // Only the bare write made while the bridge was alive was bracketed.
    REQUIRE(log.count(EditLog::Entry::Kind::begin) == 1);
}

TEST_CASE("gestures on different parameters keep their own streams",
          "[host-parameter-edit][wah-5]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    constexpr ParamID kPan = 2;
    add_unit_param(store, kPan, "Pan");

    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    store.begin_gesture(kGain);
    store.begin_gesture(kPan);
    store.set_normalized(kGain, 0.2f);
    store.set_normalized(kPan, 0.8f);
    store.end_gesture(kPan);
    store.end_gesture(kGain);

    // Each parameter's begin must be matched by its own end — an unbalanced
    // pair strands the host's automation record open forever.
    size_t gain_begin = 0, gain_end = 0, pan_begin = 0, pan_end = 0;
    for (const auto& e : log.entries) {
        if (e.kind == EditLog::Entry::Kind::begin)
            (e.id == kGain ? gain_begin : pan_begin)++;
        else if (e.kind == EditLog::Entry::Kind::end)
            (e.id == kGain ? gain_end : pan_end)++;
    }
    REQUIRE(gain_begin == 1);
    REQUIRE(gain_end == 1);
    REQUIRE(pan_begin == 1);
    REQUIRE(pan_end == 1);
}

// ── Host automation mirrored back by the plug-in ───────────────────────────

namespace {
// Host automation as an audio thread applies it: a write on another thread.
void host_writes_on_audio_thread(StateStore& store, ParamID id, float value) {
    std::thread([&] {
        const ScopedHostParameterWrite host_write;
        store.set_value_rt(id, value);
    }).join();
}
} // namespace

TEST_CASE("a plug-in write-back of host automation is not reported",
          "[host-parameter-edit][echo]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    for (int block = 0; block < 100; ++block) {
        const float host_value = 0.01f * static_cast<float>(block) + 0.004f;
        host_writes_on_audio_thread(store, kGain, host_value);
        // The plug-in quantises and mirrors the value back on the main thread.
        store.set_value(kGain, std::round(host_value * 10.0f) / 10.0f);
        // Equal-value write-back too.
        store.set_value(kGain, store.get_value(kGain));
    }
    REQUIRE(log.entries.empty());
}

TEST_CASE("genuine plug-in edits still report beside host automation",
          "[host-parameter-edit][echo]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    constexpr ParamID kOther = 2;
    add_unit_param(store, kOther, "Other");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    // A parameter the host has not written reports.
    host_writes_on_audio_thread(store, kGain, 0.4f);
    store.set_value(kOther, 0.9f);
    REQUIRE(log.count(EditLog::Entry::Kind::value) == 1);
    REQUIRE(log.entries.back().id == kOther);

    // A user gesture on the automated parameter reports.
    log.entries.clear();
    store.begin_gesture(kGain);
    store.set_value(kGain, 0.8f);
    store.end_gesture(kGain);
    REQUIRE(log.stream() == "B V V E");

    // A processor-originated write reports through its own path, not here, and
    // does not arm the guard.
    log.entries.clear();
    std::thread([&] {
        const ScopedProcessorParameterWrite processor_write;
        store.set_value_rt(kOther, 0.2f);
    }).join();
    store.set_value(kOther, 0.25f);
    REQUIRE(log.count(EditLog::Entry::Kind::value) == 1);
}

TEST_CASE("a bare write mirroring host automation reports no bracket",
          "[host-parameter-edit][echo][bracket]") {
    // The bracket must not resurrect an echo: the guard drops the write before
    // either half of the bracket is emitted.
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());

    host_writes_on_audio_thread(store, kGain, 0.4f);
    store.set_value(kGain, 0.4f);

    REQUIRE(log.entries.empty());
}

TEST_CASE("the echo window closes", "[host-parameter-edit][echo]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    HostWriteEchoGuard guard;
    const auto t0 = HostWriteEchoGuard::now_ns();
    CHECK_FALSE(guard.is_echo_at(store, kGain, t0)); // never host-written
    guard.note_host_write(kGain);
    const auto after_write = HostWriteEchoGuard::now_ns();
    CHECK(guard.is_echo_at(store, kGain, after_write));
    CHECK_FALSE(
        guard.is_echo_at(store, kGain, after_write + HostWriteEchoGuard::kWindowNs + 1'000'000));
    CHECK_FALSE(guard.is_echo_at(store, kGain + 1, after_write)); // other parameter
}

TEST_CASE("an unmarked background write is not host automation", "[host-parameter-edit][echo]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());
    std::thread([&] { store.set_value_rt(kGain, 0.2f); }).join();
    store.set_value(kGain, 0.3f);
    REQUIRE(log.count(EditLog::Entry::Kind::value) == 1);
}

// A script that mirrors host automation through a ParamPort (an editor with no
// gesture of its own, such as a scripted UI reacting to playback) writes a bare
// one-shot that the port brackets itself. The bracket must not turn the echo
// into a user edit: the host sees nothing, as for the same write made straight
// to the store.
TEST_CASE("a port one-shot mirroring host automation reports nothing",
          "[host-parameter-edit][echo][one-shot]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());
    StateStoreParamPort port(store);

    for (int block = 0; block < 20; ++block) {
        const float host_value = 0.04f * static_cast<float>(block) + 0.01f;
        host_writes_on_audio_thread(store, kGain, host_value);
        port.set(kGain, std::round(host_value * 10.0f) / 10.0f);
    }
    CHECK(log.stream().empty());

    // The same mirror written straight to the store, the default editor path.
    host_writes_on_audio_thread(store, kGain, 0.33f);
    store.set_value(kGain, 0.3f);
    CHECK(log.stream().empty());
}

TEST_CASE("a port one-shot to a parameter the host has not written keeps its bracket",
          "[host-parameter-edit][echo][one-shot]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    constexpr ParamID kOther = 2;
    add_unit_param(store, kOther, "Other");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());
    StateStoreParamPort port(store);

    host_writes_on_audio_thread(store, kGain, 0.4f);
    port.set(kOther, 0.9f);
    CHECK(log.stream() == "B V V E");
    for (const auto& entry : log.entries)
        CHECK(entry.id == kOther);
}

TEST_CASE("a port gesture on a host-written parameter is still the user's edit",
          "[host-parameter-edit][echo][one-shot]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());
    StateStoreParamPort port(store);

    host_writes_on_audio_thread(store, kGain, 0.4f);
    port.begin(kGain);
    port.set(kGain, 0.8f);
    port.end(kGain);
    CHECK(log.stream() == "B V V E");

    // A bare write while another editor holds a gesture is that gesture's value.
    log.entries.clear();
    host_writes_on_audio_thread(store, kGain, 0.5f);
    store.begin_gesture(kGain);
    port.set(kGain, 0.6f);
    store.end_gesture(kGain);
    CHECK(log.stream() == "B V V E");
}

TEST_CASE("a one-shot echo needs the one-shot scope and a recent host write",
          "[host-parameter-edit][echo][one-shot]") {
    constexpr ParamID kOther = 2;
    HostWriteEchoGuard guard;
    guard.note_host_write(kGain);
    const auto after_write = HostWriteEchoGuard::now_ns();
    CHECK_FALSE(guard.one_shot_begin_is_echo_at(kGain, after_write)); // no scope
    CHECK_FALSE(guard.is_one_shot_echo(kGain));
    {
        const ScopedOneShotParameterEdit one_shot(kOther);
        CHECK_FALSE(guard.one_shot_begin_is_echo_at(kOther, after_write)); // not host-written
    }
    {
        const ScopedOneShotParameterEdit one_shot(kGain);
        CHECK_FALSE(guard.one_shot_begin_is_echo_at(
            kGain, after_write + HostWriteEchoGuard::kWindowNs + 1'000'000)); // window passed
    }
}

// The verdict is taken once, at the bracket's begin. Whatever the audio thread
// writes or the clock does before the end, the end reuses it, so the host gets
// both halves of the bracket or neither.
TEST_CASE("a one-shot verdict is latched at begin", "[host-parameter-edit][echo][one-shot]") {
    constexpr ParamID kOther = 2;
    HostWriteEchoGuard guard;
    guard.note_host_write(kGain);
    const auto t0 = HostWriteEchoGuard::now_ns();
    {
        const ScopedOneShotParameterEdit one_shot(kGain);
        CHECK(guard.one_shot_begin_is_echo_at(kGain, t0));
        // The window expires before the end: still an echo, end dropped too.
        CHECK(guard.one_shot_begin_is_echo_at(kGain, t0 + HostWriteEchoGuard::kWindowNs + 1));
        CHECK(guard.is_one_shot_echo(kGain));
    }
    {
        const ScopedOneShotParameterEdit one_shot(kOther);
        CHECK_FALSE(guard.one_shot_begin_is_echo_at(kOther, t0));
        // The host writes the parameter mid-bracket: still an edit, end reported.
        guard.note_host_write(kOther);
        CHECK_FALSE(guard.one_shot_begin_is_echo(kOther));
        CHECK_FALSE(guard.is_one_shot_echo(kOther));
    }
}

TEST_CASE("a host write landing mid one-shot leaves the bracket whole",
          "[host-parameter-edit][echo][one-shot]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());
    StateStoreParamPort port(store);
    const auto editor_thread = std::this_thread::get_id();
    bool armed = false;
    auto token = store.add_listener(
        [&](ParamID id, float) {
            if (id != kGain || armed || std::this_thread::get_id() != editor_thread)
                return;
            armed = true; // the host automates the parameter between begin and end
            host_writes_on_audio_thread(store, kGain, 0.9f);
        },
        pulp::state::ListenerThread::Audio);
    port.set(kGain, 0.3f);
    CHECK(log.count(EditLog::Entry::Kind::begin) == 1);
    CHECK(log.count(EditLog::Entry::Kind::end) == 1);
}

TEST_CASE("an earlier gesture's queued end is reported before a one-shot echo",
          "[host-parameter-edit][echo][one-shot]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());
    StateStoreParamPort port(store);
    store.acquire_gesture(kGain);
    store.defer_gesture_release(kGain); // a realm replacement deferred this end
    host_writes_on_audio_thread(store, kGain, 0.4f);
    port.set(kGain, 0.4f);          // mirrors the host: an echo, silent itself
    CHECK(log.stream() == "B V E"); // the bridge reports the final value with every end
}

TEST_CASE("a real gesture opened while a one-shot echo lands is reported whole",
          "[host-parameter-edit][echo][one-shot]") {
    StateStore store;
    add_unit_param(store, kGain, "Gain");
    EditLog log;
    HostParameterEditBridge bridge(store, log.callbacks());
    StateStoreParamPort port(store);
    const auto editor_thread = std::this_thread::get_id();
    bool taken = false;
    auto token = store.add_listener(
        [&](ParamID id, float) {
            if (id != kGain || taken || std::this_thread::get_id() != editor_thread)
                return;
            taken = true; // the user grabs the control as the mirror lands
            store.begin_gesture(kGain);
            store.set_value(kGain, 0.8f);
            store.end_gesture(kGain);
        },
        pulp::state::ListenerThread::Audio);
    host_writes_on_audio_thread(store, kGain, 0.4f);
    port.set(kGain, 0.4f);
    CHECK(log.stream() == "B V V E");
}

TEST_CASE("a one-shot scope restores the outer one when nested and when unwound",
          "[host-parameter-edit][echo][one-shot]") {
    constexpr ParamID kOther = 2;
    CHECK_FALSE(ScopedOneShotParameterEdit::active_for(kGain));
    {
        const ScopedOneShotParameterEdit outer(kGain);
        CHECK(ScopedOneShotParameterEdit::active_for(kGain));
        {
            const ScopedOneShotParameterEdit inner(kOther);
            CHECK(ScopedOneShotParameterEdit::active_for(kOther));
            CHECK_FALSE(ScopedOneShotParameterEdit::active_for(kGain));
        }
        CHECK(ScopedOneShotParameterEdit::active_for(kGain));
        CHECK_FALSE(ScopedOneShotParameterEdit::active_for(kOther));
        try {
            const ScopedOneShotParameterEdit thrown(kOther);
            throw std::runtime_error("listener failed");
        } catch (const std::runtime_error&) {
        }
        CHECK(ScopedOneShotParameterEdit::active_for(kGain));
    }
    CHECK_FALSE(ScopedOneShotParameterEdit::active_for(kGain));
    CHECK_FALSE(ScopedOneShotParameterEdit::active_for(kOther));
}

// A listener reacting to one one-shot with another (a script linking two
// parameters) nests the scopes; each parameter is judged on its own.
TEST_CASE("a one-shot made inside another one-shot's listener is judged on its own",
          "[host-parameter-edit][echo][one-shot]") {
    constexpr ParamID kLinked = 2;
    for (const bool automate_gain : {true, false}) {
        DYNAMIC_SECTION("host automates " << (automate_gain ? "gain" : "the linked parameter")) {
            StateStore store;
            add_unit_param(store, kGain, "Gain");
            add_unit_param(store, kLinked, "Linked");
            EditLog log;
            HostParameterEditBridge bridge(store, log.callbacks());
            StateStoreParamPort port(store);
            bool linking = false;
            const auto editor_thread = std::this_thread::get_id();
            // The script reacts on the editor thread only; the host's own
            // write on the audio thread is not the script's edit.
            auto token = store.add_listener(
                [&](ParamID id, float value) {
                    if (id != kGain || linking || std::this_thread::get_id() != editor_thread)
                        return;
                    linking = true;
                    port.set(kLinked, 1.0f - value);
                    linking = false;
                },
                pulp::state::ListenerThread::Audio);

            host_writes_on_audio_thread(store, automate_gain ? kGain : kLinked, 0.25f);
            port.set(kGain, 0.3f);
            const ParamID reported = automate_gain ? kLinked : kGain;
            CHECK(log.stream() == "B V V E");
            for (const auto& entry : log.entries)
                CHECK(entry.id == reported);
            CHECK_FALSE(ScopedOneShotParameterEdit::active_for(kGain));
            CHECK_FALSE(ScopedOneShotParameterEdit::active_for(kLinked));
        }
    }
}

TEST_CASE("a store listener removed by an earlier listener of the same write is not called",
          "[state][host-parameter-edit]") {
    pulp::state::StateStore store;
    pulp::state::ParamInfo info;
    info.id = 1;
    info.name = "Gain";
    info.range = {0.0f, 1.0f, 0.0f};
    store.add_parameter(info);
    int late = 0;
    pulp::state::ListenerToken second;
    const auto first = store.add_listener([&](pulp::state::ParamID, float) { second.reset(); },
                                          pulp::state::ListenerThread::Audio);
    second = store.add_listener([&](pulp::state::ParamID, float) { ++late; },
                                pulp::state::ListenerThread::Audio);
    store.set_value(1, 1.0f);
    CHECK(late == 0);
}
