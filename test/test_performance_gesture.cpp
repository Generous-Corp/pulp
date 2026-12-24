#include <pulp/audio/performance_gesture.hpp>
#include <pulp/audio/performance_gesture_adapter.hpp>

#include <catch2/catch_test_macros.hpp>

#include <limits>

TEST_CASE("performance gesture clamps host and Forge values") {
    pulp::audio::PerformanceGesture gesture{-1.0f, 2.0f, 0.25f};
    gesture.clamp();
    REQUIRE(gesture.pressure == 0.0f);
    REQUIRE(gesture.position == 1.0f);
    REQUIRE(gesture.speed == 0.25f);
}

TEST_CASE("performance gesture rejects non-finite normalized input") {
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    pulp::audio::PerformanceGesture gesture{nan, nan, nan};
    gesture.clamp();
    REQUIRE(gesture.pressure == 0.0f);
    REQUIRE(gesture.position == 0.5f);
    REQUIRE(gesture.speed == 0.0f);

    const pulp::audio::PerformanceGestureAdapter adapter;
    const auto mapped = adapter.apply("bow-pressure", nan);
    REQUIRE(mapped.pressure == 0.0f);
}

TEST_CASE("voice variation is stable across render modes") {
    const pulp::audio::VoiceVariation realtime{0x1234};
    const pulp::audio::VoiceVariation offline{0x1234};
    REQUIRE(realtime.value(2, 17) == offline.value(2, 17));
    REQUIRE(realtime.value(2, 17) != realtime.value(3, 17));
}

TEST_CASE("render provenance requires both identities") {
    const pulp::audio::PerformanceRenderProvenance valid{"physical-studio", "bowed-string-v1", 7,
                                                         true};
    const pulp::audio::PerformanceRenderProvenance invalid{"physical-studio", {}, 7, true};
    REQUIRE(valid.valid());
    REQUIRE_FALSE(invalid.valid());
}

TEST_CASE("gesture adapter maps Physical Studio and Forge control identities") {
    const pulp::audio::PerformanceGestureAdapter adapter;
    auto gesture = adapter.apply("bow-pressure", 0.75f);
    gesture = adapter.apply("position", 0.2f, gesture);
    gesture = adapter.apply("speed", 1.5f, gesture);
    REQUIRE(gesture.pressure == 0.75f);
    REQUIRE(gesture.position == 0.2f);
    REQUIRE(gesture.speed == 1.0f);
}

TEST_CASE("Forge lane aliases drive the same normalized gesture") {
    const pulp::audio::PerformanceGestureAdapter adapter;
    auto gesture = adapter.apply("pressure", 0.42f);
    gesture = adapter.apply("position", 0.61f, gesture);
    gesture = adapter.apply("speed", 0.88f, gesture);
    REQUIRE(gesture == pulp::audio::PerformanceGesture{0.42f, 0.61f, 0.88f});
}
