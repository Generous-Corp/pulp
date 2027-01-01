// Unit tests for the iOS AVAudioSession ↔ C++ bridge.
// Platform-agnostic: these run on every platform; the Swift side is
// exercised by iOS integration tests once the bridge is wired into a
// real AUv3 example.

#include <catch2/catch_test_macros.hpp>
#include <pulp/format/ios_audio_session.hpp>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace pulp::format;

namespace pulp::format {
std::string_view to_string(int32_t event_code);
}

namespace {

struct Captured {
    PulpIosAudioEvent event;
    int32_t reason;
    int32_t options;
};

} // namespace

TEST_CASE("emit returns false when no listener is attached",
          "[ios][audio-session]") {
    set_ios_audio_session_listener({});
    PulpIosAudioSessionEvent e{};
    e.event = PULP_IOS_AUDIO_EVENT_INTERRUPTION_BEGAN;
    REQUIRE(emit_ios_audio_session_event(e) == false);
}

TEST_CASE("listener receives events", "[ios][audio-session]") {
    std::vector<Captured> calls;
    set_ios_audio_session_listener(
        [&](const PulpIosAudioSessionEvent& e) {
            calls.push_back({e.event, e.reason, e.options});
        });

    PulpIosAudioSessionEvent begin_evt{};
    begin_evt.event = PULP_IOS_AUDIO_EVENT_INTERRUPTION_BEGAN;
    REQUIRE(emit_ios_audio_session_event(begin_evt));

    PulpIosAudioSessionEvent end_evt{};
    end_evt.event = PULP_IOS_AUDIO_EVENT_INTERRUPTION_ENDED;
    end_evt.options = PULP_IOS_INTERRUPTION_OPTION_SHOULD_RESUME;
    REQUIRE(emit_ios_audio_session_event(end_evt));

    PulpIosAudioSessionEvent route_evt{};
    route_evt.event = PULP_IOS_AUDIO_EVENT_ROUTE_CHANGED;
    route_evt.reason = PULP_IOS_ROUTE_CHANGE_NEW_DEVICE_AVAILABLE;
    REQUIRE(emit_ios_audio_session_event(route_evt));

    REQUIRE(calls.size() == 3);
    REQUIRE(calls[0].event == PULP_IOS_AUDIO_EVENT_INTERRUPTION_BEGAN);
    REQUIRE(calls[1].event == PULP_IOS_AUDIO_EVENT_INTERRUPTION_ENDED);
    REQUIRE(calls[1].options == PULP_IOS_INTERRUPTION_OPTION_SHOULD_RESUME);
    REQUIRE(calls[2].event == PULP_IOS_AUDIO_EVENT_ROUTE_CHANGED);
    REQUIRE(calls[2].reason == PULP_IOS_ROUTE_CHANGE_NEW_DEVICE_AVAILABLE);

    set_ios_audio_session_listener({});
}

TEST_CASE("C ABI entry routes to the C++ listener",
          "[ios][audio-session][c-abi]") {
    int calls = 0;
    set_ios_audio_session_listener(
        [&](const PulpIosAudioSessionEvent&) { ++calls; });
    PulpIosAudioSessionEvent e{};
    e.event = PULP_IOS_AUDIO_EVENT_MEDIA_SERVICES_RESET;
    pulp_ios_audio_session_emit(&e);
    REQUIRE(calls == 1);

    // When the C++ listener is detached, the raw C callback is used as
    // a fallback. Install one via the C ABI.
    set_ios_audio_session_listener({});
    int c_calls = 0;
    pulp_ios_audio_session_set_callback(
        [](const PulpIosAudioSessionEvent*, void* ud) {
            ++(*static_cast<int*>(ud));
        },
        &c_calls);
    pulp_ios_audio_session_emit(&e);
    REQUIRE(c_calls == 1);

    pulp_ios_audio_session_set_callback(nullptr, nullptr);
}

TEST_CASE("C ABI ignores null events and prefers C++ listeners over raw callbacks",
          "[ios][audio-session][c-abi][issue-648]") {
    int c_calls = 0;
    pulp_ios_audio_session_set_callback(
        [](const PulpIosAudioSessionEvent*, void* ud) {
            ++(*static_cast<int*>(ud));
        },
        &c_calls);
    pulp_ios_audio_session_emit(nullptr);
    REQUIRE(c_calls == 0);

    int cpp_calls = 0;
    set_ios_audio_session_listener(
        [&](const PulpIosAudioSessionEvent&) { ++cpp_calls; });

    PulpIosAudioSessionEvent e{};
    e.event = PULP_IOS_AUDIO_EVENT_ROUTE_CHANGED;
    e.reason = PULP_IOS_ROUTE_CHANGE_CATEGORY_CHANGE;
    pulp_ios_audio_session_emit(&e);
    REQUIRE(cpp_calls == 1);
    REQUIRE(c_calls == 0);

    set_ios_audio_session_listener({});
    pulp_ios_audio_session_emit(&e);
    REQUIRE(c_calls == 1);

    pulp_ios_audio_session_set_callback(nullptr, nullptr);
}

TEST_CASE("C ABI callback replacement uses latest user data",
          "[ios][audio-session][c-abi]") {
    set_ios_audio_session_listener({});
    int first_calls = 0;
    int second_calls = 0;

    pulp_ios_audio_session_set_callback(
        [](const PulpIosAudioSessionEvent*, void* ud) {
            ++(*static_cast<int*>(ud));
        },
        &first_calls);
    pulp_ios_audio_session_set_callback(
        [](const PulpIosAudioSessionEvent*, void* ud) {
            ++(*static_cast<int*>(ud));
        },
        &second_calls);

    PulpIosAudioSessionEvent e{};
    e.event = PULP_IOS_AUDIO_EVENT_INTERRUPTION_BEGAN;
    pulp_ios_audio_session_emit(&e);

    REQUIRE(first_calls == 0);
    REQUIRE(second_calls == 1);

    pulp_ios_audio_session_set_callback(nullptr, nullptr);
}

TEST_CASE("audio session listener replacement detaches the previous sink",
          "[ios][audio-session][issue-648]") {
    int first_calls = 0;
    int second_calls = 0;
    set_ios_audio_session_listener(
        [&](const PulpIosAudioSessionEvent&) { ++first_calls; });
    set_ios_audio_session_listener(
        [&](const PulpIosAudioSessionEvent&) { ++second_calls; });

    PulpIosAudioSessionEvent e{};
    e.event = PULP_IOS_AUDIO_EVENT_INTERRUPTION_ENDED;
    REQUIRE(emit_ios_audio_session_event(e));
    REQUIRE(first_calls == 0);
    REQUIRE(second_calls == 1);

    set_ios_audio_session_listener({});
    REQUIRE_FALSE(emit_ios_audio_session_event(e));
}

TEST_CASE("audio session callback replacement is safe during emission",
          "[ios][audio-session][threading]") {
    std::atomic<bool> run{true};
    std::atomic<int> calls{0};
    PulpIosAudioSessionEvent e{};
    e.event = PULP_IOS_AUDIO_EVENT_ROUTE_CHANGED;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

    std::thread emitter([&] {
        while (run.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline)
            pulp_ios_audio_session_emit(&e);
    });
    std::thread replacer([&] {
        // Go on until one event arrived: on a busy host the emitter can start
        // after 2000 replacements are done.
        for (int i = 0; i < 2000 || (calls.load(std::memory_order_relaxed) == 0 &&
                                     std::chrono::steady_clock::now() < deadline);
             ++i) {
            set_ios_audio_session_listener([&](const PulpIosAudioSessionEvent&) {
                calls.fetch_add(1, std::memory_order_relaxed);
            });
            set_ios_audio_session_listener({});
        }
        run.store(false, std::memory_order_relaxed);
    });

    replacer.join();
    emitter.join();
    set_ios_audio_session_listener({});
    REQUIRE(calls.load(std::memory_order_relaxed) > 0);
}

TEST_CASE("to_string covers every event code",
          "[ios][audio-session]") {
    REQUIRE(to_string(PULP_IOS_AUDIO_EVENT_NONE) == "none");
    REQUIRE(to_string(PULP_IOS_AUDIO_EVENT_INTERRUPTION_BEGAN) == "interruption_began");
    REQUIRE(to_string(PULP_IOS_AUDIO_EVENT_INTERRUPTION_ENDED) == "interruption_ended");
    REQUIRE(to_string(PULP_IOS_AUDIO_EVENT_ROUTE_CHANGED) == "route_changed");
    REQUIRE(to_string(PULP_IOS_AUDIO_EVENT_MEDIA_SERVICES_RESET) == "media_services_reset");
    REQUIRE(to_string(PULP_IOS_AUDIO_EVENT_SILENCE_SECONDARY_AUDIO_BEGAN) ==
            "silence_secondary_audio_began");
    REQUIRE(to_string(PULP_IOS_AUDIO_EVENT_SILENCE_SECONDARY_AUDIO_ENDED) ==
            "silence_secondary_audio_ended");
    REQUIRE(to_string(999) == "unknown");
}

TEST_CASE("typed audio session event names route through integer mapping",
          "[ios][audio-session]") {
    REQUIRE(to_string(PulpIosAudioEvent::PULP_IOS_AUDIO_EVENT_NONE) == "none");
    REQUIRE(to_string(PulpIosAudioEvent::PULP_IOS_AUDIO_EVENT_ROUTE_CHANGED) ==
            "route_changed");
    REQUIRE(to_string(PulpIosAudioEvent::PULP_IOS_AUDIO_EVENT_SILENCE_SECONDARY_AUDIO_ENDED) ==
            "silence_secondary_audio_ended");
}
