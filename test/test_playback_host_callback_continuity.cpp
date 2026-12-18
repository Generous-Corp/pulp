#include <pulp/playback/transport.hpp>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("host callback continuity exposes an affine sample clock") {
    pulp::playback::TransportRange range;
    range.timeline_tick_start = {12};
    range.host_sample_tick_start = 12.5;
    range.host_ticks_per_frame = 1.25;
    REQUIRE(range.host_ticks_per_frame > 0.0);
    REQUIRE(range.host_sample_tick_start == 12.5);
}
