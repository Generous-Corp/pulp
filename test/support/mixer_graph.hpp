#pragma once

#include <catch2/catch_test_macros.hpp>
#include <pulp/host/signal_graph.hpp>

namespace pulp::test::mixer_graph {

inline void connect_stereo(host::SignalGraph& graph, host::NodeId from, host::NodeId to) {
    REQUIRE(graph.connect(from, 0, to, 0));
    REQUIRE(graph.connect(from, 1, to, 1));
}

inline void build_subgroup_mixer(host::SignalGraph& graph, unsigned tracks, unsigned buses) {
    REQUIRE(buses > 0);
    REQUIRE(tracks > 0);
    REQUIRE(tracks % buses == 0);
    const auto input = graph.add_input_node(2, "Input");
    const auto master = graph.add_gain_node("Master");
    const auto output = graph.add_output_node(2, "Output");
    connect_stereo(graph, master, output);
    REQUIRE(graph.set_node_gain(master, 0.67f));

    for (unsigned bus = 0; bus < buses; ++bus) {
        const auto subgroup = graph.add_gain_node("Bus");
        REQUIRE(graph.set_node_gain(subgroup, 0.17f + 0.031f * bus));
        connect_stereo(graph, subgroup, master);
        for (unsigned track = 0; track < tracks / buses; ++track) {
            const auto strip = graph.add_gain_node("Track");
            const auto index = bus * (tracks / buses) + track;
            REQUIRE(graph.set_node_gain(strip, 0.11f + 0.013f * index));
            connect_stereo(graph, input, strip);
            connect_stereo(graph, strip, subgroup);
        }
    }
}

} // namespace pulp::test::mixer_graph
