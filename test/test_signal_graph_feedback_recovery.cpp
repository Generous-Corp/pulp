#include <catch2/catch_test_macros.hpp>
#include <pulp/host/signal_graph.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

using namespace pulp::host;

TEST_CASE("Graph feedback recovers on the next finite block", "[host][graph][feedback]") {
    for (double rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        for (bool routed : {false, true}) {
            for (int frames : {1, 17, 64}) {
                for (float nonfinite : {std::numeric_limits<float>::quiet_NaN(),
                                        std::numeric_limits<float>::infinity(),
                                        -std::numeric_limits<float>::infinity()}) {
                    CAPTURE(rate, routed, frames, nonfinite);
                    SignalGraph graph;
                    graph.set_canonical_executor_routing_enabled(routed);
                    const auto input = graph.add_input_node(1);
                    const auto gain = graph.add_gain_node();
                    const auto output = graph.add_output_node(1);
                    REQUIRE(graph.set_node_gain(gain, 0.5f));
                    REQUIRE(graph.connect(input, 0, gain, 0));
                    REQUIRE(graph.connect_feedback(gain, 0, gain, 0));
                    REQUIRE(graph.connect(gain, 0, output, 0));
                    REQUIRE(graph.prepare(rate, 64));
                    std::array<float, 64> source{}, result{};
                    const float* ip = source.data();
                    float* op = result.data();
                    pulp::audio::BufferView<const float> in(&ip, 1, frames);
                    pulp::audio::BufferView<float> out(&op, 1, frames);
                    source[0] = nonfinite;
                    graph.process(out, in, frames);
                    source.fill(0.25f);
                    float expected = 0.0f;
                    int invalid = 0;
                    float max_error = 0.0f;
                    for (int block = 0; block < 16; ++block) {
                        graph.process(out, in, 0);
                        graph.process(out, in, frames);
                        expected = (0.25f + expected) * 0.5f;
                        for (int i = 0; i < frames; ++i) {
                            invalid += !std::isfinite(result[i]);
                            if (std::isfinite(result[i]))
                                max_error = std::max(max_error, std::abs(result[i] - expected));
                        }
                    }
                    CHECK(invalid == 0);
                    CHECK(max_error == 0.0f);
                    REQUIRE(graph.prepare(rate, 64));
                    graph.process(out, in, frames);
                    CHECK(result[0] == 0.125f);
                }
            }
        }
    }
}

TEST_CASE("Graph feedback retains finite history on an uneven block schedule",
          "[host][graph][feedback]") {
    for (double rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        for (bool routed : {false, true}) {
            CAPTURE(rate, routed);
            SignalGraph graph;
            graph.set_canonical_executor_routing_enabled(routed);
            const auto input = graph.add_input_node(1);
            const auto gain = graph.add_gain_node();
            const auto output = graph.add_output_node(1);
            REQUIRE(graph.set_node_gain(gain, 0.5f));
            REQUIRE(graph.connect(input, 0, gain, 0));
            REQUIRE(graph.connect_feedback(gain, 0, gain, 0));
            REQUIRE(graph.connect(gain, 0, output, 0));
            for (int run = 0; run < 2; ++run) {
                REQUIRE(graph.prepare(rate, 64));
                std::array<float, 64> source{}, result{}, previous{};
                const float* ip = source.data();
                float* op = result.data();
                for (int frames : {64, 1, 17, 3, 64, 31, 2}) {
                    pulp::audio::BufferView<const float> in(&ip, 1, frames);
                    pulp::audio::BufferView<float> out(&op, 1, frames);
                    for (int i = 0; i < frames; ++i)
                        source[i] = (i % 2 == 0 ? 0.25f : -0.125f);
                    graph.process(out, in, 0);
                    graph.process(out, in, frames);
                    for (int i = 0; i < frames; ++i) {
                        const float expected = (source[i] + previous[i]) * 0.5f;
                        CHECK(result[i] == expected);
                        previous[i] = expected;
                    }
                }
            }
        }
    }
}
