// Convergence proof for the SignalGraph -> canonical-executor translation: for
// graphs in the executor-eligible subset (AudioInput / AudioOutput / Gain /
// live Plugin / MidiInput / MidiOutput, with audio, sidechain, feedback, MIDI,
// sparse automation, dense audio-rate modulation, and PDC), driving the
// TRANSLATED routing through GraphRuntimeExecutor::process_routed() produces
// output bit-identical to SignalGraph's own process() walk. Also checks
// eligibility gating and that a post-prepare set_node_gain() is honored on the
// routed path (the binding reads the live snapshot's atomic).

#include "harness/paced_timing_cell.hpp"
#include "harness/rt_allocation_probe.hpp"

#include <catch2/catch_test_macros.hpp>

#include <pulp/audio/buffer.hpp>
#include <pulp/format/graph_runtime_executor.hpp>
#include <pulp/format/process_block.hpp>
#include <pulp/graph/graph_runtime_plan.hpp>
#include <pulp/host/signal_graph.hpp>
#include <pulp/host/signal_graph_executor_contract.hpp>
#include <pulp/host/signal_graph_executor_routing.hpp>
#include <pulp/midi/block_ops.hpp>

#include "support/thread_progress.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

namespace {

using pulp::host::build_signal_graph_executor_routing;
using pulp::host::ExecutorTopologyValidationCode;
using pulp::host::signal_graph_executor_eligible;
using pulp::host::SignalGraph;
using pulp::host::SignalGraphExecutorRouting;
using pulp::host::validate_signal_graph_executor_topology;

// Defined with the other wide-graph helpers below; declared here because the
// publication-race regression test intentionally sits beside the other
// lifecycle tests.
void build_wide_signal_graph(SignalGraph& g, int n, bool parallel);

std::vector<float> ramp(int n, float seed) {
    std::vector<float> v(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        v[static_cast<std::size_t>(i)] =
            (static_cast<float>((i * 2654435761u) & 0xFFFF) / 32768.0f - 1.0f) * seed;
    }
    return v;
}

// Drive SignalGraph's own walk for one block; returns per-channel output.
std::vector<std::vector<float>> run_legacy(SignalGraph& g, int frames,
                                           const std::vector<std::vector<float>>& in,
                                           std::size_t out_channels) {
    // The walk oracle: force the legacy walk so this stays an independent
    // reference. Disable EVERY routing opt-in (canonical is ON by default;
    // parallel/anticipation take precedence in process() when enabled), so the
    // oracle is the walk regardless of any other flag a caller set.
    g.set_canonical_executor_routing_enabled(false);
    g.set_parallel_routing_enabled(false);
    g.set_anticipation_enabled(false);
    std::vector<std::vector<float>> ins = in;
    std::vector<std::vector<float>> outs(out_channels,
                                         std::vector<float>(static_cast<std::size_t>(frames), 0.0f));
    std::vector<const float*> in_ptrs;
    std::vector<float*> out_ptrs;
    for (auto& c : ins) in_ptrs.push_back(c.data());
    for (auto& c : outs) out_ptrs.push_back(c.data());
    pulp::audio::BufferView<const float> in_view(in_ptrs.data(), in_ptrs.size(),
                                                 static_cast<std::uint32_t>(frames));
    pulp::audio::BufferView<float> out_view(out_ptrs.data(), out_ptrs.size(),
                                            static_cast<std::uint32_t>(frames));
    g.process(out_view, in_view, frames);
    return outs;
}

// Drive SignalGraph::process() for one block WITHOUT forcing any routing flag —
// uses whatever routing the graph has enabled (canonical/parallel). This is the
// only way to exercise the genuinely-routed automation path, whose per-node
// MIDI/automation scratch lives in the CompiledGraph (the standalone
// build_signal_graph_executor_routing snapshot carries no automation scratch).
std::vector<std::vector<float>> run_graph_process(SignalGraph& g, int frames,
                                                  const std::vector<std::vector<float>>& in,
                                                  std::size_t out_channels) {
    std::vector<std::vector<float>> ins = in;
    std::vector<std::vector<float>> outs(out_channels,
                                         std::vector<float>(static_cast<std::size_t>(frames), 0.0f));
    std::vector<const float*> in_ptrs;
    std::vector<float*> out_ptrs;
    for (auto& c : ins) in_ptrs.push_back(c.data());
    for (auto& c : outs) out_ptrs.push_back(c.data());
    pulp::audio::BufferView<const float> in_view(in_ptrs.data(), in_ptrs.size(),
                                                 static_cast<std::uint32_t>(frames));
    pulp::audio::BufferView<float> out_view(out_ptrs.data(), out_ptrs.size(),
                                            static_cast<std::uint32_t>(frames));
    g.process(out_view, in_view, frames);
    return outs;
}

// Drive the translated routing for one block; returns per-channel output.
std::vector<std::vector<float>> run_routed(pulp::format::GraphRuntimeExecutor& exec,
                                           SignalGraphExecutorRouting& routing, int frames,
                                           const std::vector<std::vector<float>>& in,
                                           std::size_t out_channels) {
    std::vector<std::vector<float>> ins = in;
    std::vector<std::vector<float>> outs(out_channels,
                                         std::vector<float>(static_cast<std::size_t>(frames), 0.0f));
    std::vector<const float*> in_ptrs;
    std::vector<float*> out_ptrs;
    for (auto& c : ins) in_ptrs.push_back(c.data());
    for (auto& c : outs) out_ptrs.push_back(c.data());
    pulp::audio::BufferView<const float> in_view(in_ptrs.data(), in_ptrs.size(),
                                                 static_cast<std::uint32_t>(frames));
    pulp::audio::BufferView<float> out_view(out_ptrs.data(), out_ptrs.size(),
                                            static_cast<std::uint32_t>(frames));
    pulp::format::BusBufferSet buses;
    REQUIRE(buses.add_input("main", in_view, pulp::format::BusRole::Main));
    REQUIRE(buses.add_output("main", out_view, pulp::format::BusRole::Main));
    pulp::format::ProcessBlock block;
    block.sample_rate = 48000.0;
    block.frame_count = static_cast<std::uint32_t>(frames);
    block.buses = &buses;
    REQUIRE(block.validate());
    REQUIRE(exec.process_routed(block, routing.snapshot, routing.pool).ok());
    return outs;
}

void expect_equal(const std::vector<std::vector<float>>& a,
                  const std::vector<std::vector<float>>& b) {
    REQUIRE(a.size() == b.size());
    for (std::size_t c = 0; c < a.size(); ++c) {
        REQUIRE(a[c].size() == b[c].size());
        for (std::size_t i = 0; i < a[c].size(); ++i) REQUIRE(a[c][i] == b[c][i]);
    }
}

constexpr double kSr = 48000.0;
constexpr int kFrames = 128;

} // namespace

TEST_CASE("Translated routing matches SignalGraph: stereo two-gain chain",
          "[host][graph][executor][routing][parity]") {
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto g1 = g.add_gain_node("G1");
    const auto g2 = g.add_gain_node("G2");
    const auto out = g.add_output_node(2, "Out");
    REQUIRE(g.connect(in, 0, g1, 0));
    REQUIRE(g.connect(in, 1, g1, 1));
    REQUIRE(g.connect(g1, 0, g2, 0));
    REQUIRE(g.connect(g1, 1, g2, 1));
    REQUIRE(g.connect(g2, 0, out, 0));
    REQUIRE(g.connect(g2, 1, out, 1));
    REQUIRE(g.set_node_gain(g1, 0.5f));
    REQUIRE(g.set_node_gain(g2, 0.75f));
    REQUIRE(g.prepare(kSr, kFrames));

    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);

    pulp::format::GraphRuntimeExecutor exec;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.8f), ramp(kFrames, 0.6f)};
    const auto legacy = run_legacy(g, kFrames, input, 2);
    const auto routed = run_routed(exec, routing, kFrames, input, 2);
    expect_equal(legacy, routed);
}

TEST_CASE("build_executor_snapshot: the positional forwarder binds what the struct binds",
          "[host][graph][executor][routing][parity]") {
    // The positional overload maps each argument onto an ExecutorSnapshotBinders
    // field. A mis-mapped field there would silently swap two same-shaped
    // resolvers, so pin that both spellings build a routing that renders the same
    // block, on a topology whose output depends on the gain resolver.
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto g1 = g.add_gain_node("G1");
    const auto out = g.add_output_node(2, "Out");
    REQUIRE(g.connect(in, 0, g1, 0));
    REQUIRE(g.connect(in, 1, g1, 1));
    REQUIRE(g.connect(g1, 0, out, 0));
    REQUIRE(g.connect(g1, 1, out, 1));
    REQUIRE(g.set_node_gain(g1, 0.5f));
    REQUIRE(g.prepare(kSr, kFrames));

    auto gain_for = [&g](pulp::host::NodeId id) { return g.live_gain_atomic(id); };
    auto plugin_for = [&g](pulp::host::NodeId id) { return g.live_plugin_slot(id); };
    auto custom_for = [&g](pulp::host::NodeId id) { return g.live_custom_processor(id); };
    auto custom_transport_for = [&g](pulp::host::NodeId id) {
        return g.live_custom_transport_processor(id);
    };

    SignalGraphExecutorRouting via_struct;
    const pulp::host::ExecutorSnapshotBinders binders{
        .gain_for = gain_for,
        .plugin_for = plugin_for,
        .custom_for = custom_for,
        .custom_transport_for = custom_transport_for,
    };
    REQUIRE(pulp::host::build_executor_snapshot(
        g.nodes(), g.connections(), binders, via_struct.plugin_ctx,
        via_struct.plugin_scratch, via_struct.snapshot, /*parallel_safe=*/false,
        &via_struct.custom_ctx));

    SignalGraphExecutorRouting via_positional;
    REQUIRE(pulp::host::build_executor_snapshot(
        g.nodes(), g.connections(), gain_for, plugin_for,
        via_positional.plugin_ctx, via_positional.plugin_scratch,
        via_positional.snapshot, /*parallel_safe=*/false, /*load_for=*/{},
        &via_positional.custom_ctx, custom_for, custom_transport_for));

    REQUIRE(via_struct.snapshot.buffer_slot_count()
            == via_positional.snapshot.buffer_slot_count());

    for (auto* routing : {&via_struct, &via_positional}) {
        REQUIRE(routing->pool.reset(
            routing->snapshot.buffer_slot_count(),
            static_cast<std::uint32_t>(kFrames),
            routing->snapshot.buffer_assignment().connection_delay_samples));
        routing->snapshot_keepalive = g.live_snapshot_handle();
        routing->valid = true;
    }

    pulp::format::GraphRuntimeExecutor exec_struct;
    pulp::format::GraphRuntimeExecutor exec_positional;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.8f), ramp(kFrames, 0.6f)};
    const auto from_struct = run_routed(exec_struct, via_struct, kFrames, input, 2);
    expect_equal(from_struct, run_routed(exec_positional, via_positional, kFrames, input, 2));
    // The gain resolver really is bound (a silently-unbound one would render the
    // input unattenuated), so the equality above is not two identical no-ops.
    expect_equal(from_struct, run_legacy(g, kFrames, input, 2));
}

TEST_CASE("Translated routing matches SignalGraph: mono diamond with fan-in",
          "[host][graph][executor][routing][parity]") {
    SignalGraph g;
    const auto in = g.add_input_node(1, "In");
    const auto g1 = g.add_gain_node("G1");
    const auto g2 = g.add_gain_node("G2");
    const auto out = g.add_output_node(1, "Out");
    REQUIRE(g.connect(in, 0, g1, 0));
    REQUIRE(g.connect(in, 0, g2, 0));
    REQUIRE(g.connect(g1, 0, out, 0));
    REQUIRE(g.connect(g2, 0, out, 0));  // out:0 sums g1 + g2
    REQUIRE(g.set_node_gain(g1, 0.5f));
    REQUIRE(g.set_node_gain(g2, 0.25f));
    REQUIRE(g.prepare(kSr, kFrames));

    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    pulp::format::GraphRuntimeExecutor exec;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.8f)};
    expect_equal(run_legacy(g, kFrames, input, 1),
                 run_routed(exec, routing, kFrames, input, 1));
}

TEST_CASE("Translated routing matches SignalGraph: three-way fan-in summation order",
          "[host][graph][executor][routing][parity]") {
    // in -> {g1, g2, g3} -> out:0. Three sources sum into one dest port; with
    // 3+ terms float addition is reassociation-sensitive, so this only stays
    // bit-exact if the executor sums inbound edges in the SAME order SignalGraph
    // does (connection order). Distinct gains make the order observable.
    SignalGraph g;
    const auto in = g.add_input_node(1, "In");
    const auto g1 = g.add_gain_node("G1");
    const auto g2 = g.add_gain_node("G2");
    const auto g3 = g.add_gain_node("G3");
    const auto out = g.add_output_node(1, "Out");
    REQUIRE(g.connect(in, 0, g1, 0));
    REQUIRE(g.connect(in, 0, g2, 0));
    REQUIRE(g.connect(in, 0, g3, 0));
    REQUIRE(g.connect(g1, 0, out, 0));
    REQUIRE(g.connect(g2, 0, out, 0));
    REQUIRE(g.connect(g3, 0, out, 0));
    REQUIRE(g.set_node_gain(g1, 0.3333333f));
    REQUIRE(g.set_node_gain(g2, 0.1717171f));
    REQUIRE(g.set_node_gain(g3, 0.9191919f));
    REQUIRE(g.prepare(kSr, kFrames));

    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    pulp::format::GraphRuntimeExecutor exec;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.77f)};
    expect_equal(run_legacy(g, kFrames, input, 1),
                 run_routed(exec, routing, kFrames, input, 1));
}

TEST_CASE("Translated routing matches SignalGraph: feedback loop across blocks",
          "[host][graph][executor][routing][parity][feedback]") {
    SignalGraph g;
    const auto in = g.add_input_node(1, "In");
    const auto a = g.add_gain_node("A");
    const auto out = g.add_output_node(1, "Out");
    REQUIRE(g.connect(in, 0, a, 0));
    REQUIRE(g.connect(a, 0, out, 0));
    REQUIRE(g.connect_feedback(a, 0, a, 0));
    REQUIRE(g.set_node_gain(a, 0.5f));
    REQUIRE(g.prepare(kSr, kFrames));

    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    pulp::format::GraphRuntimeExecutor exec;
    // Both paths carry independent feedback state seeded from zero; identical
    // per-block inputs must yield identical per-block outputs across the loop.
    for (int blk = 0; blk < 6; ++blk) {
        CAPTURE(blk);
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.3f + 0.1f * static_cast<float>(blk))};
        expect_equal(run_legacy(g, kFrames, input, 1),
                     run_routed(exec, routing, kFrames, input, 1));
    }
}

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

TEST_CASE("Translated routing honors set_node_gain after prepare",
          "[host][graph][executor][routing][parity]") {
    SignalGraph g;
    const auto in = g.add_input_node(1, "In");
    const auto a = g.add_gain_node("A");
    const auto out = g.add_output_node(1, "Out");
    REQUIRE(g.connect(in, 0, a, 0));
    REQUIRE(g.connect(a, 0, out, 0));
    REQUIRE(g.set_node_gain(a, 1.0f));
    REQUIRE(g.prepare(kSr, kFrames));

    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    pulp::format::GraphRuntimeExecutor exec;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.8f)};

    // Change gain after the routing was built (no re-prepare): the binding reads
    // the live atomic, so both paths must still agree.
    REQUIRE(g.set_node_gain(a, 0.3f));
    expect_equal(run_legacy(g, kFrames, input, 1),
                 run_routed(exec, routing, kFrames, input, 1));
}

namespace {

// Build in -> A(gain) -> out + A->A feedback. `route_executor` selects the path.
void build_feedback_graph(SignalGraph& g, float gain, bool route_executor) {
    const auto in = g.add_input_node(1, "In");
    const auto a = g.add_gain_node("A");
    const auto out = g.add_output_node(1, "Out");
    REQUIRE(g.connect(in, 0, a, 0));
    REQUIRE(g.connect(a, 0, out, 0));
    REQUIRE(g.connect_feedback(a, 0, a, 0));
    REQUIRE(g.set_node_gain(a, gain));
    g.set_canonical_executor_routing_enabled(route_executor);
    REQUIRE(g.prepare(kSr, kFrames));
}

} // namespace

TEST_CASE("SignalGraph::process opt-in executor path matches the legacy walk",
          "[host][graph][executor][routing][parity]") {
    // Two identical feedback graphs, one on the legacy walk and one routed
    // through the executor, fed the same per-block inputs: their output must
    // match block-for-block (proves the live opt-in dispatch + cross-block
    // feedback state agree with the legacy path).
    SignalGraph legacy, routed;
    build_feedback_graph(legacy, 0.5f, /*route_executor=*/false);
    build_feedback_graph(routed, 0.5f, /*route_executor=*/true);
    REQUIRE(signal_graph_executor_eligible(routed));

    for (int blk = 0; blk < 6; ++blk) {
        CAPTURE(blk);
        const auto x = ramp(kFrames, 0.4f + 0.1f * static_cast<float>(blk));
        std::vector<float> li = x, ri = x, lo(kFrames, 0.0f), ro(kFrames, 0.0f);
        std::array<const float*, 1> lic{li.data()}, ric{ri.data()};
        std::array<float*, 1> loc{lo.data()}, roc{ro.data()};
        pulp::audio::BufferView<const float> liv(lic.data(), 1, kFrames), riv(ric.data(), 1, kFrames);
        pulp::audio::BufferView<float> lov(loc.data(), 1, kFrames), rov(roc.data(), 1, kFrames);
        legacy.process(lov, liv, kFrames);
        routed.process(rov, riv, kFrames);
        for (int i = 0; i < kFrames; ++i)
            REQUIRE(lo[static_cast<std::size_t>(i)] == ro[static_cast<std::size_t>(i)]);
    }
}

TEST_CASE("SignalGraph::process routes a graph carrying a Custom node",
          "[host][graph][executor][routing]") {
    // A Custom node no longer disqualifies the routed path: even an UNRESOLVED
    // custom node (unregistered type) is eligible, because its binding falls back
    // to pass-through-or-zero exactly as the legacy walk does. Here the custom
    // node is disconnected, so the routed output is the same in*gain the walk
    // produces — proving the routed path handles the custom node without diverging.
    SignalGraph g;
    const auto in = g.add_input_node(1, "In");
    const auto a = g.add_gain_node("A");
    const auto out = g.add_output_node(1, "Out");
    (void)g.add_unresolved_custom_node("test.custom", 1, 1, 1, "Custom");  // unresolved
    REQUIRE(g.connect(in, 0, a, 0));
    REQUIRE(g.connect(a, 0, out, 0));
    REQUIRE(g.set_node_gain(a, 0.5f));
    g.set_canonical_executor_routing_enabled(true);
    REQUIRE(g.prepare(kSr, kFrames));
    CHECK(signal_graph_executor_eligible(g));  // Custom node no longer disqualifies

    const auto x = ramp(kFrames, 0.8f);
    std::vector<float> xi = x, yo(kFrames, 0.0f);
    std::array<const float*, 1> ic{xi.data()};
    std::array<float*, 1> oc{yo.data()};
    pulp::audio::BufferView<const float> iv(ic.data(), 1, kFrames);
    pulp::audio::BufferView<float> ov(oc.data(), 1, kFrames);
    g.process(ov, iv, kFrames);
    for (int i = 0; i < kFrames; ++i)
        REQUIRE(yo[static_cast<std::size_t>(i)] == x[static_cast<std::size_t>(i)] * 0.5f);
}

TEST_CASE("SignalGraph::process executor path does not allocate on the audio thread",
          "[host][graph][executor][routing][rt-safety]") {
    SignalGraph g;
    build_feedback_graph(g, 0.5f, /*route_executor=*/true);
    REQUIRE(signal_graph_executor_eligible(g));

    const auto x = ramp(kFrames, 0.8f);
    std::vector<float> xi = x, yo(kFrames, 0.0f);
    std::array<const float*, 1> ic{xi.data()};
    std::array<float*, 1> oc{yo.data()};
    pulp::audio::BufferView<const float> iv(ic.data(), 1, kFrames);
    pulp::audio::BufferView<float> ov(oc.data(), 1, kFrames);

    g.process(ov, iv, kFrames);  // warm-up outside the probe
    {
        pulp::test::RtAllocationProbe probe;
        g.process(ov, iv, kFrames);
        REQUIRE_FALSE(probe.saw_allocation());
    }
}

namespace {

// Build in -> g1 -> g2 -> out (stereo, feedforward); `route_executor` selects path.
void build_stereo_chain(SignalGraph& g, float a, float b, bool route_executor) {
    const auto in = g.add_input_node(2, "In");
    const auto g1 = g.add_gain_node("G1");
    const auto g2 = g.add_gain_node("G2");
    const auto out = g.add_output_node(2, "Out");
    REQUIRE(g.connect(in, 0, g1, 0));
    REQUIRE(g.connect(in, 1, g1, 1));
    REQUIRE(g.connect(g1, 0, g2, 0));
    REQUIRE(g.connect(g1, 1, g2, 1));
    REQUIRE(g.connect(g2, 0, out, 0));
    REQUIRE(g.connect(g2, 1, out, 1));
    REQUIRE(g.set_node_gain(g1, a));
    REQUIRE(g.set_node_gain(g2, b));
    g.set_canonical_executor_routing_enabled(route_executor);
    REQUIRE(g.prepare(kSr, kFrames));
}

} // namespace

TEST_CASE("SignalGraph::process opt-in dispatch matches legacy: stereo chain + multi-output",
          "[host][graph][executor][routing][parity]") {
    // Drive the EMBEDDED SignalGraph::process dispatch (not the standalone
    // routing) for a stereo chain and a two-AudioOutput mix, on vs off, and
    // require bit-identical output. Covers the executor branch's own bus wiring.
    SECTION("stereo chain") {
        SignalGraph off, on;
        build_stereo_chain(off, 0.5f, 0.75f, /*route_executor=*/false);
        build_stereo_chain(on, 0.5f, 0.75f, /*route_executor=*/true);
        const std::vector<std::vector<float>> in{ramp(kFrames, 0.8f), ramp(kFrames, 0.6f)};
        expect_equal(run_legacy(off, kFrames, in, 2), run_legacy(on, kFrames, in, 2));
    }
    SECTION("two AudioOutput nodes mix") {
        auto build = [](SignalGraph& g, bool route_executor) {
            const auto in = g.add_input_node(1, "In");
            const auto a = g.add_gain_node("A");
            const auto b = g.add_gain_node("B");
            const auto o1 = g.add_output_node(1, "O1");
            const auto o2 = g.add_output_node(1, "O2");
            REQUIRE(g.connect(in, 0, a, 0));
            REQUIRE(g.connect(in, 0, b, 0));
            REQUIRE(g.connect(a, 0, o1, 0));
            REQUIRE(g.connect(b, 0, o2, 0));
            REQUIRE(g.set_node_gain(a, 0.5f));
            REQUIRE(g.set_node_gain(b, 0.25f));
            g.set_canonical_executor_routing_enabled(route_executor);
            REQUIRE(g.prepare(kSr, kFrames));
        };
        SignalGraph off, on;
        build(off, false);
        build(on, true);
        const std::vector<std::vector<float>> in{ramp(kFrames, 0.8f)};
        expect_equal(run_legacy(off, kFrames, in, 1), run_legacy(on, kFrames, in, 1));
    }
}

TEST_CASE("SignalGraph::process feedforward executor toggle is seamless mid-stream",
          "[host][graph][executor][routing][parity]") {
    // For a feedforward graph (no per-path feedback state), toggling
    // Toggling the canonical executor between blocks must stay bit-identical to
    // the steady legacy path block-for-block.
    SignalGraph toggled, legacy;
    build_stereo_chain(toggled, 0.5f, 0.75f, /*route_executor=*/false);
    build_stereo_chain(legacy, 0.5f, 0.75f, /*route_executor=*/false);
    for (int blk = 0; blk < 6; ++blk) {
        CAPTURE(blk);
        toggled.set_canonical_executor_routing_enabled(blk % 2 == 0);  // flip every block
        const std::vector<std::vector<float>> in{
            ramp(kFrames, 0.4f + 0.1f * static_cast<float>(blk)), ramp(kFrames, 0.5f)};
        expect_equal(run_legacy(toggled, kFrames, in, 2),
                     run_legacy(legacy, kFrames, in, 2));
    }
}

TEST_CASE("SignalGraph re-prepare while the executor path renders is race-free",
          "[host][graph][executor][routing][rt-safety][threads]") {
    // The routed scratch pool is owned per-snapshot and retired through the
    // same reader-count/raw-pointer handshake as the rest of CompiledGraph.
    // Hammer process() on one thread while another re-prepares; this catches a
    // shared-pool resize race or a retired-snapshot UAF (surfaces cleanly under
    // TSan).
    SignalGraph g;
    build_feedback_graph(g, 0.5f, /*route_executor=*/true);

    std::atomic<bool> stop{false};
    std::atomic<bool> started{false};
    std::atomic<std::uint64_t> blocks{0};
    std::thread audio([&] {
        std::vector<float> xi(kFrames, 0.3f), yo(kFrames, 0.0f);
        std::array<const float*, 1> ic{xi.data()};
        std::array<float*, 1> oc{yo.data()};
        pulp::audio::BufferView<const float> iv(ic.data(), 1, kFrames);
        pulp::audio::BufferView<float> ov(oc.data(), 1, kFrames);
        started.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_relaxed)) {
            g.process(ov, iv, kFrames);  // may render or hit the silent gap
            blocks.fetch_add(1, std::memory_order_relaxed);
        }
    });
    // Bounded: an unbounded spin here hangs the suite if the audio thread never
    // starts, where the CHECK below reports that as the failure it is.
    CHECK(pulp::test::wait_for_condition([&] { return started.load(std::memory_order_acquire); }));
    bool prepared_all = true;
    for (int i = 0; i < 200; ++i) {
        if (!g.prepare(kSr, kFrames)) {  // builds + publishes fresh snapshots
            prepared_all = false;
        }
    }
    stop.store(true, std::memory_order_relaxed);
    audio.join();
    REQUIRE(prepared_all);
    CHECK(blocks.load() > 0);  // the audio thread actually ran
}

TEST_CASE("Executor eligibility rejects unprepared and non-eligible graphs",
          "[host][graph][executor][routing]") {
    SignalGraph unprepared;
    const auto in = unprepared.add_input_node(1, "In");
    const auto a = unprepared.add_gain_node("A");
    const auto out = unprepared.add_output_node(1, "Out");
    REQUIRE(unprepared.connect(in, 0, a, 0));
    REQUIRE(unprepared.connect(a, 0, out, 0));
    CHECK_FALSE(signal_graph_executor_eligible(unprepared));  // not prepared

    SignalGraphExecutorRouting routing;
    CHECK_FALSE(build_signal_graph_executor_routing(unprepared, routing));
    CHECK_FALSE(routing.valid);

    // A Custom node is now inside the eligible subset (audio-only): even an
    // unresolved type is eligible because its binding pass-through-or-zeros like
    // the walk, so a prepared custom graph routes and its routing build succeeds.
    SignalGraph custom;
    const auto cin = custom.add_input_node(1, "In");
    const auto cnode = custom.add_unresolved_custom_node("test.custom", 1, 1, 1, "Custom");
    const auto cout = custom.add_output_node(1, "Out");
    REQUIRE(custom.connect(cin, 0, cnode, 0));
    REQUIRE(custom.connect(cnode, 0, cout, 0));
    REQUIRE(custom.prepare(kSr, kFrames));
    CHECK(signal_graph_executor_eligible(custom));
    SignalGraphExecutorRouting custom_routing;
    CHECK(build_signal_graph_executor_routing(custom, custom_routing));
    CHECK(custom_routing.valid);
}

TEST_CASE("Executor routing build fails closed for oversized otherwise-eligible graphs",
          "[host][graph][executor][routing]") {
    SignalGraph g;
    const auto in = g.add_input_node(1, "In");
    auto prev = in;

    // This stays within SignalGraph's default GraphLimits but exceeds
    // GraphRuntimePlan's default max_nodes, so the capability predicate remains
    // true while the actual route construction must fail cleanly.
    const auto gain_count = pulp::graph::GraphRuntimeLimits{}.max_nodes;
    for (std::uint32_t i = 0; i < gain_count; ++i) {
        const auto gain = g.add_gain_node("G");
        REQUIRE(g.connect(prev, 0, gain, 0));
        prev = gain;
    }

    const auto out = g.add_output_node(1, "Out");
    REQUIRE(g.connect(prev, 0, out, 0));
    REQUIRE(g.prepare(kSr, kFrames));

    CHECK(signal_graph_executor_eligible(g));
    const auto validation = validate_signal_graph_executor_topology(g.nodes(), g.connections());
    CHECK_FALSE(validation);
    CHECK(validation.code == ExecutorTopologyValidationCode::NodeLimitExceeded);
    CHECK(validation.actual == g.nodes().size());
    CHECK(validation.actual > validation.limit);
    CHECK(validation.limit == pulp::graph::GraphRuntimeLimits{}.max_nodes);
    SignalGraphExecutorRouting routing;
    CHECK_FALSE(build_signal_graph_executor_routing(g, routing));
    CHECK_FALSE(routing.valid);
}

namespace {

using pulp::host::PluginInfo;
using pulp::host::PluginFormat;
using pulp::host::PluginSlot;

PluginInfo test_plugin_info(int in_ch, int out_ch) {
    PluginInfo info{};
    info.name = "DeterministicTest";
    info.format = PluginFormat::CLAP;
    info.num_inputs = in_ch;
    info.num_outputs = out_ch;
    info.category = "Fx";
    return info;
}

// Deterministic, stateless test plugin for routing parity.
//   kFull            : out[c] = in[c] * scale for every channel (full write).
//   kPartialCh1Gated : out[0] = in[0] * scale always; out[1] is written only on
//                      blocks whose first input sample is > 0, and otherwise left
//                      untouched — so its buffer carries a non-trivial stale tail
//                      across blocks. Stateless (the decision depends only on the
//                      current block), so the same instance can drive both walks.
class DeterministicPlugin final : public PluginSlot {
  public:
    int process_calls = 0;
    enum class Mode { kFull, kPartialCh1Gated, kSidechainMix };
    DeterministicPlugin(Mode mode, float scale, int in_ch, int out_ch, int latency = 0,
                        bool fail_process = false)
        : mode_(mode), scale_(scale), latency_(latency), fail_process_(fail_process),
          info_(test_plugin_info(in_ch, out_ch)) {}

    const PluginInfo& info() const override { return info_; }
    bool is_loaded() const override { return true; }
    bool prepare(double, int) override { return true; }
    void release() override {}
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 const pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::host::ParameterEventQueue&,
                 int n) override {
        ++process_calls;
        const std::size_t chs = out.num_channels();
        if (mode_ == Mode::kSidechainMix) {
            // out[c] = main[c] * scale + sidechain[c], where the sidechain
            // channels are the input channels just past the main channels (a
            // plugin exposing `chs` main + `chs` sidechain inputs). Reading the
            // sidechain channels makes a sidechain-routing or PDC-delay bug
            // surface as an output divergence.
            for (std::size_t c = 0; c < chs; ++c) {
                float* o = out.channel_ptr(c);
                const float* m = c < in.num_channels() ? in.channel_ptr(c) : nullptr;
                const std::size_t sc = c + chs;
                const float* s = sc < in.num_channels() ? in.channel_ptr(sc) : nullptr;
                for (int k = 0; k < n; ++k) {
                    const auto i = static_cast<std::size_t>(k);
                    o[i] = (m ? m[i] * scale_ : 0.0f) + (s ? s[i] : 0.0f);
                }
            }
            if (fail_process_)
                status_ = ProcessStatus::failed;
            return;
        }
        const bool gate_open = in.num_samples() > 0 && in.num_channels() > 0 &&
                               in.channel_ptr(0)[0] > 0.0f;
        for (std::size_t c = 0; c < chs; ++c) {
            if (mode_ == Mode::kPartialCh1Gated && c == 1 && !gate_open) {
                continue;  // leave channel 1 untouched -> stale tail persists
            }
            float* o = out.channel_ptr(c);
            const float* i = c < in.num_channels() ? in.channel_ptr(c) : nullptr;
            for (int s = 0; s < n; ++s) {
                o[static_cast<std::size_t>(s)] =
                    i ? i[static_cast<std::size_t>(s)] * scale_ : 0.0f;
            }
        }
        if (fail_process_)
            status_ = ProcessStatus::failed;
    }
    void begin_process() noexcept override {
        status_ = ProcessStatus::ok;
    }
    ProcessStatus process_status() const noexcept override {
        return status_;
    }
    std::vector<pulp::host::HostParamInfo> parameters() const override { return {}; }
    float get_parameter(uint32_t) const override { return 0.0f; }
    void set_parameter(uint32_t, float) override {}
    void set_bypass(bool) override {}
    bool is_bypassed() const override { return false; }
    std::vector<uint8_t> save_state() const override { return {}; }
    bool restore_state(const std::vector<uint8_t>&) override { return true; }
    int latency_samples() const override { return latency_; }
    int tail_samples() const override { return 0; }
    bool has_editor() const override { return false; }
    void* create_editor_view() override { return nullptr; }
    void destroy_editor_view() override {}

private:
    Mode mode_;
    float scale_;
    int latency_;
    bool fail_process_ = false;
    ProcessStatus status_ = ProcessStatus::ok;
    PluginInfo info_;
};

// Deterministic MIDI plugin: passes audio through (full write) and emits a copy
// of each inbound note transposed by `transpose_` semitones (other messages pass
// through). The transpose makes the plugin's MIDI output distinct from its input
// so a bug that routed the wrong buffer would surface.
class MidiTransposePlugin final : public PluginSlot {
public:
    MidiTransposePlugin(int transpose, int in_ch, int out_ch)
        : transpose_(transpose), info_(test_plugin_info(in_ch, out_ch)) {}

    const PluginInfo& info() const override { return info_; }
    bool is_loaded() const override { return true; }
    bool prepare(double, int) override { return true; }
    void release() override {}
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 const pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer& midi_out,
                 const pulp::host::ParameterEventQueue&,
                 int n) override {
        const std::size_t chs = out.num_channels();
        for (std::size_t c = 0; c < chs; ++c) {
            float* o = out.channel_ptr(c);
            const float* i = c < in.num_channels() ? in.channel_ptr(c) : nullptr;
            for (int s = 0; s < n; ++s) {
                o[static_cast<std::size_t>(s)] = i ? i[static_cast<std::size_t>(s)] : 0.0f;
            }
        }
        for (const auto& ev : midi_in) {
            const auto ch = static_cast<uint8_t>(ev.data()[0] & 0x0F);
            const auto note = static_cast<uint8_t>((ev.data()[1] + transpose_) & 0x7F);
            if (ev.is_note_on()) {
                midi_out.add(pulp::midi::MidiEvent::note_on(ch, note, ev.data()[2]));
            } else if (ev.is_note_off()) {
                midi_out.add(pulp::midi::MidiEvent::note_off(ch, note, ev.data()[2]));
            } else {
                midi_out.add(ev);
            }
        }
    }
    std::vector<pulp::host::HostParamInfo> parameters() const override { return {}; }
    float get_parameter(uint32_t) const override { return 0.0f; }
    void set_parameter(uint32_t, float) override {}
    void set_bypass(bool) override {}
    bool is_bypassed() const override { return false; }
    std::vector<uint8_t> save_state() const override { return {}; }
    bool restore_state(const std::vector<uint8_t>&) override { return true; }
    int latency_samples() const override { return 0; }
    int tail_samples() const override { return 0; }
    bool has_editor() const override { return false; }
    void* create_editor_view() override { return nullptr; }
    void destroy_editor_view() override {}

private:
    int transpose_;
    PluginInfo info_;
};

// A comparable snapshot of a MIDI buffer's events (3 status/data bytes + size +
// offset), in buffer order, for bit-exact comparison between the two walks.
struct MidiEvtKey {
    std::array<uint8_t, 3> bytes{};
    std::uint32_t size = 0;
    int32_t offset = 0;
    bool operator==(const MidiEvtKey& o) const {
        return bytes == o.bytes && size == o.size && offset == o.offset;
    }
};

std::vector<MidiEvtKey> collect_midi(const pulp::midi::MidiBuffer& buf) {
    std::vector<MidiEvtKey> out;
    for (const auto& ev : buf) {
        MidiEvtKey k;
        k.size = ev.size();
        for (std::uint32_t i = 0; i < ev.size() && i < 3; ++i) k.bytes[i] = ev.data()[i];
        k.offset = ev.sample_offset;
        out.push_back(k);
    }
    return out;
}

void expect_midi_equal(const std::vector<MidiEvtKey>& a,
                       const std::vector<MidiEvtKey>& b) {
    REQUIRE(a.size() == b.size());
    for (std::size_t i = 0; i < a.size(); ++i) REQUIRE(a[i] == b[i]);
}

pulp::midi::MidiBuffer make_injected_midi(int seed) {
    pulp::midi::MidiBuffer buf;
    buf.reserve(64, 8, 256);
    buf.add(pulp::midi::MidiEvent::note_on(0, static_cast<uint8_t>(60 + seed), 100));
    buf.add(pulp::midi::MidiEvent::cc(0, 7, static_cast<uint8_t>(64 + seed)));
    buf.add(pulp::midi::MidiEvent::note_off(0, static_cast<uint8_t>(60 + seed), 0));
    return buf;
}

// Plugin with one automatable parameter (id 1, bounds [0,2]) that applies it as
// a per-sample gain ramp from the block's first control point to its last:
// out[c][i] = in[c][i] * lerp(v0, vN, i/last). Reading the parameter events makes
// any automation gather divergence (mapping, slew, mix, clamp, ordering) show up
// as an audio-output difference.
class AutomatedGainPlugin final : public PluginSlot {
public:
    explicit AutomatedGainPlugin(int channels)
        : info_(test_plugin_info(channels, channels)) {}

    const PluginInfo& info() const override { return info_; }
    bool is_loaded() const override { return true; }
    bool prepare(double, int) override { return true; }
    void release() override {}
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 const pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&,
                 const pulp::host::ParameterEventQueue& params,
                 int n) override {
        const int last = n - 1;
        // Param 1 (sparse / control-rate): linear gain ramp v0 -> vN.
        float v0 = 1.0f;
        float vN = 1.0f;
        // Param 2 (dense / audio-rate): per-sample gain, default 1 where unset.
        std::array<float, 4096> g2;
        for (int s = 0; s < n && s < 4096; ++s) g2[static_cast<std::size_t>(s)] = 1.0f;
        for (const auto& ev : params) {
            if (ev.param_id == 1) {
                if (ev.sample_offset == 0) v0 = ev.value;
                if (ev.sample_offset == last) vN = ev.value;
            } else if (ev.param_id == 2 && ev.sample_offset >= 0 &&
                       ev.sample_offset < n && ev.sample_offset < 4096) {
                g2[static_cast<std::size_t>(ev.sample_offset)] = ev.value;
            }
        }
        const std::size_t chs = out.num_channels();
        for (std::size_t c = 0; c < chs; ++c) {
            float* o = out.channel_ptr(c);
            const float* i = c < in.num_channels() ? in.channel_ptr(c) : nullptr;
            for (int s = 0; s < n; ++s) {
                const float t = last > 0 ? static_cast<float>(s) / static_cast<float>(last) : 0.0f;
                const float gain = (v0 + (vN - v0) * t) * g2[static_cast<std::size_t>(s)];
                o[static_cast<std::size_t>(s)] =
                    (i ? i[static_cast<std::size_t>(s)] : 0.0f) * gain;
            }
        }
    }
    std::vector<pulp::host::HostParamInfo> parameters() const override {
        pulp::host::HostParamInfo p;
        p.id = 1;
        p.name = "Gain";
        p.min_value = 0.0f;
        p.max_value = 2.0f;
        p.default_value = 1.0f;
        p.flags.automatable = true;
        // A second, audio-rate-capable parameter for dense-modulation coverage.
        pulp::host::HostParamInfo p2;
        p2.id = 2;
        p2.name = "AudioRateGain";
        p2.min_value = 0.0f;
        p2.max_value = 2.0f;
        p2.default_value = 1.0f;
        p2.flags.automatable = true;
        p2.flags.modulatable = true;
        p2.rate = pulp::state::ParamRate::AudioRate;
        return {p, p2};
    }
    float get_parameter(uint32_t) const override { return 1.0f; }
    void set_parameter(uint32_t, float) override {}
    void set_bypass(bool) override {}
    bool is_bypassed() const override { return false; }
    std::vector<uint8_t> save_state() const override { return {}; }
    bool restore_state(const std::vector<uint8_t>&) override { return true; }
    int latency_samples() const override { return 0; }
    int tail_samples() const override { return 0; }
    bool has_editor() const override { return false; }
    void* create_editor_view() override { return nullptr; }
    void destroy_editor_view() override {}

private:
    PluginInfo info_;
};

// Plugin whose output reflects EVERY automated parameter it receives: per sample
// the gain is the sum of each parameter's most-recent event value (default 0),
// applied to the input. Distinct param ids 1..num_params (audio-rate-capable, so
// usable for both sparse and dense edges). Because the output depends on every
// param, a gather that dropped any parameter would diverge from the walk — which
// is what the over-cap parity tests rely on. Walk and routed feed identical
// event streams, so an exact match proves the routed gather carried them all.
class ManyParamSumGainPlugin final : public PluginSlot {
public:
    ManyParamSumGainPlugin(int num_params, int channels)
        : num_params_(num_params), info_(test_plugin_info(channels, channels)) {}
    const PluginInfo& info() const override { return info_; }
    bool is_loaded() const override { return true; }
    bool prepare(double, int) override { return true; }
    void release() override {}
    static constexpr int kMaxId = 512;  // ids 1..kMaxId; stack-only, RT-safe
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 const pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::host::ParameterEventQueue& params, int n) override {
        // Running per-param value (indexed by id; ids are 1..num_params_) and its
        // running sum. Stack array (no audio-thread allocation). Events arrive
        // sorted by sample offset.
        std::array<float, kMaxId + 1> cur{};
        float sum = 0.0f;
        auto it = params.begin();
        const std::size_t chs = out.num_channels();
        for (int s = 0; s < n; ++s) {
            while (it != params.end() && it->sample_offset <= s) {
                const std::uint32_t pid = it->param_id;
                if (pid >= 1 && pid <= static_cast<std::uint32_t>(num_params_) &&
                    pid <= static_cast<std::uint32_t>(kMaxId)) {
                    sum -= cur[pid];
                    cur[pid] = it->value;
                    sum += cur[pid];
                }
                ++it;
            }
            for (std::size_t c = 0; c < chs; ++c) {
                const float* i = c < in.num_channels() ? in.channel_ptr(c) : nullptr;
                out.channel_ptr(c)[static_cast<std::size_t>(s)] =
                    (i ? i[static_cast<std::size_t>(s)] : 0.0f) * sum;
            }
        }
    }
    std::vector<pulp::host::HostParamInfo> parameters() const override {
        std::vector<pulp::host::HostParamInfo> ps;
        for (int i = 0; i < num_params_; ++i) {
            pulp::host::HostParamInfo p;
            p.id = static_cast<uint32_t>(i + 1);
            p.min_value = 0.0f;
            p.max_value = 1.0f;
            p.flags.automatable = true;
            p.flags.modulatable = true;
            p.rate = pulp::state::ParamRate::AudioRate;
            ps.push_back(p);
        }
        return ps;
    }
    float get_parameter(uint32_t) const override { return 0.0f; }
    void set_parameter(uint32_t, float) override {}
    void set_bypass(bool) override {}
    bool is_bypassed() const override { return false; }
    std::vector<uint8_t> save_state() const override { return {}; }
    bool restore_state(const std::vector<uint8_t>&) override { return true; }
    int latency_samples() const override { return 0; }
    int tail_samples() const override { return 0; }
    bool has_editor() const override { return false; }
    void* create_editor_view() override { return nullptr; }
    void destroy_editor_view() override {}

private:
    int num_params_;
    PluginInfo info_;
};

} // namespace

TEST_CASE("Translated routing matches SignalGraph: input -> plugin -> output",
          "[host][graph][executor][routing][parity][plugin]") {
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(
            DeterministicPlugin::Mode::kFull, 0.5f, 2, 2),
        2, 2, "P");
    const auto out = g.add_output_node(2, "Out");
    REQUIRE(g.connect(in, 0, p, 0));
    REQUIRE(g.connect(in, 1, p, 1));
    REQUIRE(g.connect(p, 0, out, 0));
    REQUIRE(g.connect(p, 1, out, 1));
    REQUIRE(g.prepare(kSr, kFrames));

    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);

    pulp::format::GraphRuntimeExecutor exec;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.8f), ramp(kFrames, 0.6f)};
    expect_equal(run_legacy(g, kFrames, input, 2),
                 run_routed(exec, routing, kFrames, input, 2));
}

TEST_CASE("Translated routing matches SignalGraph: plugin chain",
          "[host][graph][executor][routing][parity][plugin]") {
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p1 = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(DeterministicPlugin::Mode::kFull, 0.5f, 2, 2),
        2, 2, "P1");
    const auto p2 = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(DeterministicPlugin::Mode::kFull, 0.75f, 2, 2),
        2, 2, "P2");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p1, c));
        REQUIRE(g.connect(p1, c, p2, c));
        REQUIRE(g.connect(p2, c, out, c));
    }
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.9f), ramp(kFrames, 0.4f)};
    expect_equal(run_legacy(g, kFrames, input, 2),
                 run_routed(exec, routing, kFrames, input, 2));
}

TEST_CASE("Routed hosted failure status reaches the graph executor",
          "[host][graph][executor][routing][plugin][failure]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(1, "Input");
    const auto plugin =
        graph.add_plugin_node(std::make_unique<DeterministicPlugin>(
                                  DeterministicPlugin::Mode::kFull, 1.0f, 1, 1, 0, true),
                              1, 1, "Rejecting plugin");
    const auto output = graph.add_output_node(1, "Output");
    REQUIRE(graph.connect(input, 0, plugin, 0));
    REQUIRE(graph.connect(plugin, 0, output, 0));
    REQUIRE(graph.prepare(kSr, kFrames));

    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(graph, routing));
    REQUIRE(routing.valid);

    std::vector<float> input_samples(static_cast<std::size_t>(kFrames), 0.25f);
    std::vector<float> output_samples(static_cast<std::size_t>(kFrames), 0.0f);
    std::array<const float*, 1> input_ptrs{input_samples.data()};
    std::array<float*, 1> output_ptrs{output_samples.data()};
    pulp::audio::BufferView<const float> input_view(input_ptrs.data(), 1, kFrames);
    pulp::audio::BufferView<float> output_view(output_ptrs.data(), 1, kFrames);
    pulp::format::BusBufferSet buses;
    REQUIRE(buses.add_input("main", input_view, pulp::format::BusRole::Main));
    REQUIRE(buses.add_output("main", output_view, pulp::format::BusRole::Main));
    pulp::format::ProcessBlock block;
    block.sample_rate = kSr;
    block.frame_count = kFrames;
    block.buses = &buses;
    REQUIRE(block.validate());

    pulp::format::GraphRuntimeBufferPool pool;
    REQUIRE(pool.reset(routing.snapshot.buffer_slot_count(), static_cast<std::uint32_t>(kFrames),
                       routing.snapshot.buffer_assignment().connection_delay_samples));
    REQUIRE(pool.bind(routing.snapshot));
    pulp::format::GraphRuntimeExecutor executor;
    const auto result = executor.process_routed(block, routing.snapshot, pool);
    CHECK_FALSE(result.ok());
    CHECK(result.error == pulp::format::GraphRuntimeExecutorErrorCode::NodeProcessorFailed);
    CHECK(result.failed_node_index == 1);
    CHECK(executor.stats().node_failures == 1);
    for (const auto sample : output_samples)
        CHECK(sample == 0.0f);
}

TEST_CASE("Legacy graph fallback contains a hosted failure to one invocation",
          "[host][graph][reference-walk][plugin][failure]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(1, "Input");
    auto rejecting = std::make_unique<DeterministicPlugin>(DeterministicPlugin::Mode::kFull, 1.0f,
                                                           1, 1, 0, true);
    auto* rejecting_ptr = rejecting.get();
    const auto plugin = graph.add_plugin_node(std::move(rejecting), 1, 1, "Rejecting plugin");
    const auto output = graph.add_output_node(1, "Output");
    REQUIRE(graph.connect(input, 0, plugin, 0));
    REQUIRE(graph.connect(plugin, 0, output, 0));
    graph.set_canonical_executor_routing_enabled(false);
    REQUIRE(graph.prepare(kSr, kFrames));

    std::vector<float> input_samples(static_cast<std::size_t>(kFrames), 0.25f);
    std::vector<float> output_samples(static_cast<std::size_t>(kFrames), 1.0f);
    std::array<const float*, 1> input_ptrs{input_samples.data()};
    std::array<float*, 1> output_ptrs{output_samples.data()};
    pulp::audio::BufferView<const float> input_view(input_ptrs.data(), 1, kFrames);
    pulp::audio::BufferView<float> output_view(output_ptrs.data(), 1, kFrames);
    graph.process(output_view, input_view, kFrames);

    CHECK(rejecting_ptr->process_calls == 1);
    for (const auto sample : output_samples)
        CHECK(sample == 0.0f);
}

TEST_CASE("SignalGraph routed hosted failure is terminal and fail-closed",
          "[host][graph][routing][plugin][failure]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(1, "Input");
    auto rejecting = std::make_unique<DeterministicPlugin>(DeterministicPlugin::Mode::kFull, 1.0f,
                                                           1, 1, 0, true);
    auto* rejecting_ptr = rejecting.get();
    const auto plugin = graph.add_plugin_node(std::move(rejecting), 1, 1, "Rejecting plugin");
    const auto output = graph.add_output_node(1, "Output");
    REQUIRE(graph.connect(input, 0, plugin, 0));
    REQUIRE(graph.connect(plugin, 0, output, 0));
    graph.set_canonical_executor_routing_enabled(true);
    REQUIRE(graph.prepare(kSr, kFrames));

    std::vector<float> input_samples(static_cast<std::size_t>(kFrames), 0.25f);
    std::vector<float> output_samples(static_cast<std::size_t>(kFrames), 1.0f);
    std::array<const float*, 1> input_ptrs{input_samples.data()};
    std::array<float*, 1> output_ptrs{output_samples.data()};
    pulp::audio::BufferView<const float> input_view(input_ptrs.data(), 1, kFrames);
    pulp::audio::BufferView<float> output_view(output_ptrs.data(), 1, kFrames);
    graph.process(output_view, input_view, kFrames);

    CHECK(rejecting_ptr->process_calls == 1);
    CHECK(graph.routed_only_execution_failures() == 1);
    for (const auto sample : output_samples)
        CHECK(sample == 0.0f);
}

TEST_CASE("SignalGraph anticipation counts a hosted processing rejection once",
          "[host][graph][anticipation][routing][plugin][failure]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(2, "Input");
    const auto plugin =
        graph.add_plugin_node(std::make_unique<DeterministicPlugin>(
                                  DeterministicPlugin::Mode::kFull, 1.0f, 2, 2, 0, true),
                              2, 2, "Rejecting exterior");
    const auto gen = graph.add_plugin_node(
        std::make_unique<DeterministicPlugin>(DeterministicPlugin::Mode::kFull, 1.0f, 0, 2), 0, 2,
        "Anticipated interior");
    const auto gain = graph.add_gain_node("Gain");
    const auto output = graph.add_output_node(2, "Output");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(graph.connect(input, c, plugin, c));
        REQUIRE(graph.connect(plugin, c, output, c));
        REQUIRE(graph.connect(gen, c, gain, c));
        REQUIRE(graph.connect(gain, c, output, c));
    }
    graph.set_canonical_executor_routing_enabled(true);
    graph.set_anticipation_enabled(true);
    REQUIRE(graph.prepare(kSr, kFrames));
    CHECK(graph.pump_anticipation(1) >= 0);

    std::vector<float> output_l(static_cast<std::size_t>(kFrames), 1.0f);
    std::vector<float> output_r(static_cast<std::size_t>(kFrames), 1.0f);
    std::array<float*, 2> output_ptrs{output_l.data(), output_r.data()};
    std::vector<float> input_l(static_cast<std::size_t>(kFrames), 0.0f);
    std::vector<float> input_r(static_cast<std::size_t>(kFrames), 0.0f);
    std::array<const float*, 2> input_ptrs{input_l.data(), input_r.data()};
    pulp::audio::BufferView<const float> input_view(input_ptrs.data(), 2, kFrames);
    pulp::audio::BufferView<float> output_view(output_ptrs.data(), 2, kFrames);
    graph.process(output_view, input_view, kFrames);

    CHECK(graph.routed_only_execution_failures() == 1);
    for (const auto sample : output_l)
        CHECK(sample == 0.0f);
    for (const auto sample : output_r)
        CHECK(sample == 0.0f);
}

TEST_CASE("Translated routing matches SignalGraph: plugin + gain fan-in mix",
          "[host][graph][executor][routing][parity][plugin]") {
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(DeterministicPlugin::Mode::kFull, 0.5f, 2, 2),
        2, 2, "P");
    const auto gain = g.add_gain_node("G");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p, c));
        REQUIRE(g.connect(in, c, gain, c));
        REQUIRE(g.connect(p, c, out, c));     // plugin -> output
        REQUIRE(g.connect(gain, c, out, c));  // gain   -> output (fan-in sum)
    }
    REQUIRE(g.set_node_gain(gain, 0.25f));
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.7f), ramp(kFrames, 0.5f)};
    expect_equal(run_legacy(g, kFrames, input, 2),
                 run_routed(exec, routing, kFrames, input, 2));
}

TEST_CASE("Translated routing matches SignalGraph: non-full-writing plugin persists its tail across blocks",
          "[host][graph][executor][routing][parity][plugin][persistent]") {
    // The plugin leaves channel 1 untouched on blocks whose first input sample
    // is <= 0. SignalGraph keeps channel 1's previous value in its persistent
    // per-node buffer; the executor must do the same via the pinned persistent
    // output slot. Drive several blocks whose ch0 sign alternates, so ch1 is
    // written on some blocks and stale on others, and require block-for-block
    // equality across the whole sequence.
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(
            DeterministicPlugin::Mode::kPartialCh1Gated, 0.5f, 2, 2),
        2, 2, "P");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p, c));
        REQUIRE(g.connect(p, c, out, c));
    }
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;

    // Block 0 opens the gate (ch0[0] > 0) so ch1 gets a real value; block 1
    // closes it (ch0[0] < 0) so ch1 must stay stale; alternate for 6 blocks.
    for (int blk = 0; blk < 6; ++blk) {
        const float sign = (blk % 2 == 0) ? 1.0f : -1.0f;
        std::vector<float> ch0 = ramp(kFrames, 0.8f);
        std::vector<float> ch1 = ramp(kFrames, 0.6f);
        ch0[0] = sign * 0.5f;  // drive the gate deterministically
        const std::vector<std::vector<float>> input{ch0, ch1};
        const auto legacy = run_legacy(g, kFrames, input, 2);
        const auto routed = run_routed(exec, routing, kFrames, input, 2);
        INFO("block " << blk);
        expect_equal(legacy, routed);
    }
}

TEST_CASE("Translated routing routes a Plugin node with no live slot as pass-through",
          "[host][graph][executor][routing][parity][plugin]") {
    // An unresolved/placeholder Plugin node (metadata, no live slot — e.g. a
    // GraphSerializer rehydration of a missing plugin) is eligible and routes
    // through the binding's pass-through-or-zero, exactly as SignalGraph's walk
    // does for a slot-less plugin node. Prove bit-exact parity on BOTH arms of
    // pass_through_or_zero: the channel-matched copy and the zero-fill of an
    // extra output channel.

    // Channel-matched (2 in -> 2 out): both channels copied straight through.
    {
        SignalGraph g;
        const auto in = g.add_input_node(2, "In");
        const auto p = g.add_unresolved_plugin_node(test_plugin_info(2, 2), 2, 2, "Missing");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, p, c));
            REQUIRE(g.connect(p, c, out, c));
        }
        REQUIRE(g.prepare(kSr, kFrames));
        REQUIRE(signal_graph_executor_eligible(g));
        SignalGraphExecutorRouting routing;
        REQUIRE(build_signal_graph_executor_routing(g, routing));
        REQUIRE(routing.valid);
        pulp::format::GraphRuntimeExecutor exec;
        const std::vector<std::vector<float>> input{ramp(kFrames, 0.8f), ramp(kFrames, 0.6f)};
        expect_equal(run_legacy(g, kFrames, input, 2),
                     run_routed(exec, routing, kFrames, input, 2));
    }

    // Channel-mismatched (1 in -> 2 out): pass-through copies ch0, then zero-fills
    // the extra output channel — exercising the zero-fill arm.
    {
        SignalGraph g;
        const auto in = g.add_input_node(1, "In");
        const auto p = g.add_unresolved_plugin_node(test_plugin_info(1, 2), 1, 2, "Missing");
        const auto out = g.add_output_node(2, "Out");
        REQUIRE(g.connect(in, 0, p, 0));
        REQUIRE(g.connect(p, 0, out, 0));
        REQUIRE(g.connect(p, 1, out, 1));
        REQUIRE(g.prepare(kSr, kFrames));
        REQUIRE(signal_graph_executor_eligible(g));
        SignalGraphExecutorRouting routing;
        REQUIRE(build_signal_graph_executor_routing(g, routing));
        REQUIRE(routing.valid);
        pulp::format::GraphRuntimeExecutor exec;
        const std::vector<std::vector<float>> input{ramp(kFrames, 0.8f)};
        expect_equal(run_legacy(g, kFrames, input, 2),
                     run_routed(exec, routing, kFrames, input, 2));
    }
}

TEST_CASE("SignalGraph::process plugin executor path does not allocate on the audio thread",
          "[host][graph][executor][routing][rt-safety][plugin]") {
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(DeterministicPlugin::Mode::kFull, 0.5f, 2, 2),
        2, 2, "P");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p, c));
        REQUIRE(g.connect(p, c, out, c));
    }
    g.set_canonical_executor_routing_enabled(true);
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));

    const auto l = ramp(kFrames, 0.8f), r = ramp(kFrames, 0.6f);
    std::vector<float> li = l, ri = r;
    std::vector<float> lo(kFrames, 0.0f), ro(kFrames, 0.0f);
    std::array<const float*, 2> ic{li.data(), ri.data()};
    std::array<float*, 2> oc{lo.data(), ro.data()};
    pulp::audio::BufferView<const float> iv(ic.data(), 2, kFrames);
    pulp::audio::BufferView<float> ov(oc.data(), 2, kFrames);

    g.process(ov, iv, kFrames);  // warm-up outside the probe
    {
        pulp::test::RtAllocationProbe probe;
        g.process(ov, iv, kFrames);
        REQUIRE_FALSE(probe.saw_allocation());
    }
}

TEST_CASE("Translated routing matches SignalGraph: latency-reporting plugin in a chain",
          "[host][graph][executor][routing][parity][plugin][pdc]") {
    // A latency-reporting plugin is now eligible: the routed gather applies the
    // same per-connection delay compensation as the legacy walk. In a pure chain
    // every path is equally latent, so no connection is delayed — but the graph
    // must still be eligible and route bit-exactly across blocks.
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(
            DeterministicPlugin::Mode::kFull, 0.5f, 2, 2, /*latency=*/64),
        2, 2, "LatencyP");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p, c));
        REQUIRE(g.connect(p, c, out, c));
    }
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;
    for (int blk = 0; blk < 4; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.8f + 0.01f * static_cast<float>(blk)),
            ramp(kFrames, 0.6f - 0.01f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(g, kFrames, input, 2),
                     run_routed(exec, routing, kFrames, input, 2));
    }
}

namespace {

// A diamond where one arm carries a latency-reporting plugin and the other a
// plain gain. The plain arm must be delay-compensated to time-align with the
// plugin arm at the output fan-in, exercising the per-connection delay ring.
// Driven over several blocks (the ring carries state across blocks) and required
// to match SignalGraph's own walk block-for-block. Parameterized on the reported
// latency so both sub-block and supra-block delays are covered.
void run_latency_diamond_parity(int latency) {
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(
            DeterministicPlugin::Mode::kFull, 0.5f, 2, 2, latency),
        2, 2, "LatencyP");
    const auto gain = g.add_gain_node("G");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p, c));      // latent arm
        REQUIRE(g.connect(in, c, gain, c));   // plain arm (must be delayed)
        REQUIRE(g.connect(p, c, out, c));
        REQUIRE(g.connect(gain, c, out, c));  // fan-in sum at the output
    }
    REQUIRE(g.set_node_gain(gain, 0.75f));
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;
    for (int blk = 0; blk < 8; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.7f + 0.03f * static_cast<float>(blk)),
            ramp(kFrames, 0.5f + 0.02f * static_cast<float>(blk))};
        INFO("latency " << latency << " block " << blk);
        expect_equal(run_legacy(g, kFrames, input, 2),
                     run_routed(exec, routing, kFrames, input, 2));
    }
}

}  // namespace

TEST_CASE("Translated routing matches SignalGraph: latency diamond, sub-block delay",
          "[host][graph][executor][routing][parity][plugin][pdc]") {
    run_latency_diamond_parity(/*latency=*/64);  // < kFrames (128)
}

TEST_CASE("Translated routing matches SignalGraph: latency diamond, supra-block delay",
          "[host][graph][executor][routing][parity][plugin][pdc]") {
    run_latency_diamond_parity(/*latency=*/200);  // > kFrames (128): ring wraps
}

TEST_CASE("Translated routing matches SignalGraph: latency diamond, mixed block sizes",
          "[host][graph][executor][routing][parity][plugin][pdc]") {
    // The ring is sized delay + max_frames precisely so a runtime block shorter
    // than the prepared maximum still wraps correctly. Prepare at kFrames but
    // drive blocks of varying length (including sub-max), requiring block-for-
    // block equality so the shorter-block ring advance is exercised.
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(
            DeterministicPlugin::Mode::kFull, 0.5f, 2, 2, /*latency=*/96),
        2, 2, "LatencyP");
    const auto gain = g.add_gain_node("G");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p, c));
        REQUIRE(g.connect(in, c, gain, c));
        REQUIRE(g.connect(p, c, out, c));
        REQUIRE(g.connect(gain, c, out, c));
    }
    REQUIRE(g.set_node_gain(gain, 0.75f));
    REQUIRE(g.prepare(kSr, kFrames));  // max_block = kFrames (128)
    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;
    const std::array<int, 6> block_sizes{64, 128, 32, 100, 64, 17};
    for (std::size_t b = 0; b < block_sizes.size(); ++b) {
        const int frames = block_sizes[b];
        const std::vector<std::vector<float>> input{
            ramp(frames, 0.7f + 0.05f * static_cast<float>(b)),
            ramp(frames, 0.5f + 0.04f * static_cast<float>(b))};
        INFO("block " << b << " frames " << frames);
        expect_equal(run_legacy(g, frames, input, 2),
                     run_routed(exec, routing, frames, input, 2));
    }
}

TEST_CASE("SignalGraph::process PDC executor path does not allocate on the audio thread",
          "[host][graph][executor][routing][rt-safety][plugin][pdc]") {
    // The per-connection delay ring is sized at prepare(); the gather only does
    // bounded index arithmetic and copies over it. Exercise the delayed-edge
    // branch (a latency diamond) under the allocation probe.
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(
            DeterministicPlugin::Mode::kFull, 0.5f, 2, 2, /*latency=*/200),
        2, 2, "LatencyP");
    const auto gain = g.add_gain_node("G");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p, c));
        REQUIRE(g.connect(in, c, gain, c));
        REQUIRE(g.connect(p, c, out, c));
        REQUIRE(g.connect(gain, c, out, c));
    }
    REQUIRE(g.set_node_gain(gain, 0.75f));
    g.set_canonical_executor_routing_enabled(true);
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));

    const auto l = ramp(kFrames, 0.8f), r = ramp(kFrames, 0.6f);
    std::vector<float> li = l, ri = r;
    std::vector<float> lo(kFrames, 0.0f), ro(kFrames, 0.0f);
    std::array<const float*, 2> ic{li.data(), ri.data()};
    std::array<float*, 2> oc{lo.data(), ro.data()};
    pulp::audio::BufferView<const float> iv(ic.data(), 2, kFrames);
    pulp::audio::BufferView<float> ov(oc.data(), 2, kFrames);

    g.process(ov, iv, kFrames);  // warm-up outside the probe
    {
        pulp::test::RtAllocationProbe probe;
        g.process(ov, iv, kFrames);
        REQUIRE_FALSE(probe.saw_allocation());
    }
}

TEST_CASE("Translated routing matches SignalGraph: sidechain edges",
          "[host][graph][executor][routing][parity][plugin][sidechain]") {
    // A plugin with 2 main + 2 sidechain input ports reads its sidechain
    // channels (out = main*scale + sidechain). The sidechain source is a
    // separately-scaled copy of the input so main != sidechain. The routed
    // gather must fill the plugin's higher input ports from the sidechain edges
    // exactly as SignalGraph does.
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto sc = g.add_gain_node("SCGain");
    const auto p = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(
            DeterministicPlugin::Mode::kSidechainMix, 0.5f, /*in_ch=*/4, /*out_ch=*/2),
        4, 2, "MixP");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p, c));                       // main inputs
        REQUIRE(g.connect(in, c, sc, c));                      // feed the sc source
        REQUIRE(g.connect_sidechain(sc, c, p, c + 2));         // sidechain inputs
        REQUIRE(g.connect(p, c, out, c));
    }
    REQUIRE(g.set_node_gain(sc, 0.75f));
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;
    for (int blk = 0; blk < 4; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.8f + 0.02f * static_cast<float>(blk)),
            ramp(kFrames, 0.6f - 0.02f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(g, kFrames, input, 2),
                     run_routed(exec, routing, kFrames, input, 2));
    }
}

TEST_CASE("Translated routing matches SignalGraph: sidechain edge with PDC delay",
          "[host][graph][executor][routing][parity][plugin][sidechain][pdc]") {
    // The main path runs through a latency-reporting plugin, so the plugin
    // mixing in the sidechain sees its main inputs at latency 64 and its
    // sidechain inputs (a plain gain path) at latency 0 — the sidechain edges
    // must be PDC-delayed by 64 to time-align. Exercises PDC on sidechain edges;
    // requires block-for-block parity (the delay ring carries state).
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto latP = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(
            DeterministicPlugin::Mode::kFull, 0.5f, 2, 2, /*latency=*/64),
        2, 2, "LatP");
    const auto sc = g.add_gain_node("SCGain");
    const auto mixP = g.add_plugin_node(
        std::make_unique<DeterministicPlugin>(
            DeterministicPlugin::Mode::kSidechainMix, 1.0f, /*in_ch=*/4, /*out_ch=*/2),
        4, 2, "MixP");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, latP, c));
        REQUIRE(g.connect(latP, c, mixP, c));                  // main (latency 64)
        REQUIRE(g.connect(in, c, sc, c));
        REQUIRE(g.connect_sidechain(sc, c, mixP, c + 2));      // sidechain (latency 0)
        REQUIRE(g.connect(mixP, c, out, c));
    }
    REQUIRE(g.set_node_gain(sc, 0.75f));
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;
    for (int blk = 0; blk < 8; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.7f + 0.03f * static_cast<float>(blk)),
            ramp(kFrames, 0.5f + 0.02f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(g, kFrames, input, 2),
                     run_routed(exec, routing, kFrames, input, 2));
    }
}

namespace {

// Drive one block with a 1-channel silent audio bus (graphs whose only purpose
// is MIDI routing still need a valid block; the audio bus is unused).
void process_silent_block(SignalGraph& g) {
    std::vector<float> in(static_cast<std::size_t>(kFrames), 0.0f);
    std::vector<float> out(static_cast<std::size_t>(kFrames), 0.0f);
    std::array<const float*, 1> ic{in.data()};
    std::array<float*, 1> oc{out.data()};
    pulp::audio::BufferView<const float> iv(ic.data(), 1, kFrames);
    pulp::audio::BufferView<float> ov(oc.data(), 1, kFrames);
    g.process(ov, iv, kFrames);
}

std::vector<MidiEvtKey> extract_collected(const SignalGraph& g, pulp::host::NodeId out_node) {
    pulp::midi::MidiBuffer buf;
    buf.reserve(64, 8, 256);
    REQUIRE(const_cast<SignalGraph&>(g).extract_midi(out_node, buf));
    return collect_midi(buf);
}

} // namespace

TEST_CASE("SignalGraph::process MIDI routing matches legacy: MidiInput -> MidiOutput",
          "[host][graph][executor][routing][parity][midi]") {
    // Pure MIDI edge routing: injected events flow MidiInput -> MidiOutput with
    // no plugin. The routed path's MIDI gather must deliver the same events to
    // the output mailbox that the legacy walk does.
    auto build = [](SignalGraph& g, bool route) {
        const auto mi = g.add_midi_input_node("MIDI In");
        const auto mo = g.add_midi_output_node("MIDI Out");
        REQUIRE(g.connect_midi(mi, mo));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
        return std::pair<pulp::host::NodeId, pulp::host::NodeId>{mi, mo};
    };
    SignalGraph legacy, routed;
    const auto [lmi, lmo] = build(legacy, false);
    const auto [rmi, rmo] = build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));

    for (int blk = 0; blk < 4; ++blk) {
        const auto inj = make_injected_midi(blk);
        REQUIRE(legacy.inject_midi(lmi, inj));
        REQUIRE(routed.inject_midi(rmi, inj));
        process_silent_block(legacy);
        process_silent_block(routed);
        INFO("block " << blk);
        expect_midi_equal(extract_collected(legacy, lmo), extract_collected(routed, rmo));
    }
}

TEST_CASE("SignalGraph::process MIDI routing matches legacy: overflow reports incomplete",
          "[host][graph][executor][routing][parity][midi]") {
    // Injecting more events than the per-node MIDI capacity (1024) overflows the
    // mailbox snapshot; both walks must deliver the same truncated events AND
    // report the same incomplete status through extract_midi()'s return value.
    auto build = [](SignalGraph& g, bool route) {
        const auto mi = g.add_midi_input_node("MIDI In");
        const auto mo = g.add_midi_output_node("MIDI Out");
        REQUIRE(g.connect_midi(mi, mo));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
        return std::pair<pulp::host::NodeId, pulp::host::NodeId>{mi, mo};
    };
    SignalGraph legacy, routed;
    const auto [lmi, lmo] = build(legacy, false);
    const auto [rmi, rmo] = build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));

    pulp::midi::MidiBuffer flood;
    flood.reserve(4096, 8, 256);
    for (int i = 0; i < 2000; ++i) {
        flood.add(pulp::midi::MidiEvent::note_on(0, static_cast<uint8_t>(i & 0x7F), 100));
    }
    // inject_midi returns false when the flood overflows the mailbox, but still
    // publishes the truncated + incomplete snapshot; both paths see the same.
    CHECK(legacy.inject_midi(lmi, flood) == routed.inject_midi(rmi, flood));
    process_silent_block(legacy);
    process_silent_block(routed);

    pulp::midi::MidiBuffer legacy_out, routed_out;
    legacy_out.reserve(4096, 8, 256);
    routed_out.reserve(4096, 8, 256);
    const bool legacy_complete = legacy.extract_midi(lmo, legacy_out);
    const bool routed_complete = routed.extract_midi(rmo, routed_out);
    CHECK(legacy_complete == routed_complete);   // both incomplete under overflow
    expect_midi_equal(collect_midi(legacy_out), collect_midi(routed_out));
}

TEST_CASE("SignalGraph::process MIDI routing matches legacy: MidiInput -> plugin -> MidiOutput",
          "[host][graph][executor][routing][parity][midi][plugin]") {
    // Audio and MIDI through one plugin: audio in -> plugin -> out, and
    // MIDI in -> plugin (transpose +7) -> MIDI out. Both the audio output and
    // the transposed MIDI at the sink must match the legacy walk block-for-block.
    struct Ids { pulp::host::NodeId mi, mo; };
    auto build = [](SignalGraph& g, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto p = g.add_plugin_node(
            std::make_unique<MidiTransposePlugin>(7, 2, 2), 2, 2, "P");
        const auto out = g.add_output_node(2, "Out");
        const auto mi = g.add_midi_input_node("MIDI In");
        const auto mo = g.add_midi_output_node("MIDI Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, p, c));
            REQUIRE(g.connect(p, c, out, c));
        }
        REQUIRE(g.connect_midi(mi, p));
        REQUIRE(g.connect_midi(p, mo));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
        return Ids{mi, mo};
    };
    SignalGraph legacy, routed;
    const auto lids = build(legacy, false);
    const auto rids = build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));

    for (int blk = 0; blk < 4; ++blk) {
        const auto inj = make_injected_midi(blk);
        REQUIRE(legacy.inject_midi(lids.mi, inj));
        REQUIRE(routed.inject_midi(rids.mi, inj));

        const auto x = ramp(kFrames, 0.7f + 0.05f * static_cast<float>(blk));
        const auto y = ramp(kFrames, 0.5f - 0.03f * static_cast<float>(blk));
        const std::vector<std::vector<float>> input{x, y};
        INFO("block " << blk);
        // run_legacy drives g.process(); the routed graph dispatches through the
        // executor (routing enabled), the other through the legacy walk.
        expect_equal(run_legacy(legacy, kFrames, input, 2),
                     run_legacy(routed, kFrames, input, 2));
        expect_midi_equal(extract_collected(legacy, lids.mo),
                          extract_collected(routed, rids.mo));
    }
}

TEST_CASE("SignalGraph::process MIDI routing matches legacy: plugin -> plugin MIDI chain",
          "[host][graph][executor][routing][parity][midi][plugin]") {
    // MIDI flows through two plugins in series (transpose +5 then +3); the
    // executor's MIDI gather must carry each plugin's MIDI output into the next.
    struct Ids { pulp::host::NodeId mi, mo; };
    auto build = [](SignalGraph& g, bool route) {
        const auto p1 = g.add_plugin_node(
            std::make_unique<MidiTransposePlugin>(5, 0, 0), 0, 0, "P1");
        const auto p2 = g.add_plugin_node(
            std::make_unique<MidiTransposePlugin>(3, 0, 0), 0, 0, "P2");
        const auto mi = g.add_midi_input_node("MIDI In");
        const auto mo = g.add_midi_output_node("MIDI Out");
        REQUIRE(g.connect_midi(mi, p1));
        REQUIRE(g.connect_midi(p1, p2));
        REQUIRE(g.connect_midi(p2, mo));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
        return Ids{mi, mo};
    };
    SignalGraph legacy, routed;
    const auto lids = build(legacy, false);
    const auto rids = build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));

    for (int blk = 0; blk < 4; ++blk) {
        const auto inj = make_injected_midi(blk);
        REQUIRE(legacy.inject_midi(lids.mi, inj));
        REQUIRE(routed.inject_midi(rids.mi, inj));
        process_silent_block(legacy);
        process_silent_block(routed);
        INFO("block " << blk);
        expect_midi_equal(extract_collected(legacy, lids.mo),
                          extract_collected(routed, rids.mo));
    }
}

TEST_CASE("SignalGraph::process MIDI executor path does not allocate on the audio thread",
          "[host][graph][executor][routing][rt-safety][midi]") {
    SignalGraph g;
    const auto p = g.add_plugin_node(
        std::make_unique<MidiTransposePlugin>(7, 0, 0), 0, 0, "P");
    const auto mi = g.add_midi_input_node("MIDI In");
    const auto mo = g.add_midi_output_node("MIDI Out");
    REQUIRE(g.connect_midi(mi, p));
    REQUIRE(g.connect_midi(p, mo));
    g.set_canonical_executor_routing_enabled(true);
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));

    // Pre-allocate the audio bus OUTSIDE the probe (the graph is MIDI-only; the
    // 1-channel bus is unused but process() needs a valid block).
    std::vector<float> in(static_cast<std::size_t>(kFrames), 0.0f);
    std::vector<float> out(static_cast<std::size_t>(kFrames), 0.0f);
    std::array<const float*, 1> ic{in.data()};
    std::array<float*, 1> oc{out.data()};
    pulp::audio::BufferView<const float> iv(ic.data(), 1, kFrames);
    pulp::audio::BufferView<float> ov(oc.data(), 1, kFrames);

    // Warm up the routed event path (mailbox read, gather, plugin emit, publish)
    // outside the probe, then inject immediately before the probed block so it
    // actually carries events (process() clears the MIDI input each block).
    REQUIRE(g.inject_midi(mi, make_injected_midi(1)));
    g.process(ov, iv, kFrames);
    REQUIRE(g.inject_midi(mi, make_injected_midi(2)));
    {
        pulp::test::RtAllocationProbe probe;
        g.process(ov, iv, kFrames);
        REQUIRE_FALSE(probe.saw_allocation());
    }

    pulp::midi::MidiBuffer drained;
    drained.reserve(64, 8, 256);
    static_cast<void>(g.extract_midi(mo, drained));
}

TEST_CASE("SignalGraph::process automation matches legacy: single sparse edge",
          "[host][graph][executor][routing][parity][automation]") {
    // in:0 drives the plugin's gain parameter (range [0,2]); the plugin applies
    // it to the audio. The routed automation gather must build the same two
    // control points the legacy walk does, so the audio output matches.
    auto build = [](SignalGraph& g, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto p = g.add_plugin_node(std::make_unique<AutomatedGainPlugin>(2), 2, 2, "P");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, p, c));
            REQUIRE(g.connect(p, c, out, c));
        }
        REQUIRE(g.connect_automation(in, 0, p, 1, 0.0f, 2.0f, 0.0f,
                                     pulp::host::AutomationMix::Replace));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph legacy, routed;
    build(legacy, false);
    build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));
    for (int blk = 0; blk < 4; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.6f + 0.05f * static_cast<float>(blk)),
            ramp(kFrames, 0.4f + 0.03f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(legacy, kFrames, input, 2),
                     run_legacy(routed, kFrames, input, 2));
    }
}

TEST_CASE("SignalGraph::process automation matches legacy: per-source slew across blocks",
          "[host][graph][executor][routing][parity][automation]") {
    // A non-zero smoothing time engages the per-source slew, whose state persists
    // across blocks. Drive several blocks with changing source values and require
    // block-for-block parity so the slew state is exercised.
    auto build = [](SignalGraph& g, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto p = g.add_plugin_node(std::make_unique<AutomatedGainPlugin>(2), 2, 2, "P");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, p, c));
            REQUIRE(g.connect(p, c, out, c));
        }
        REQUIRE(g.connect_automation(in, 0, p, 1, 0.0f, 2.0f, /*smoothing_ms=*/5.0f,
                                     pulp::host::AutomationMix::Replace));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph legacy, routed;
    build(legacy, false);
    build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));
    for (int blk = 0; blk < 8; ++blk) {
        // Alternate the source level hard so the slew must ramp, not snap.
        const float lvl = (blk % 2 == 0) ? 0.1f : 0.9f;
        std::vector<float> a(static_cast<std::size_t>(kFrames), lvl);
        std::vector<float> b = ramp(kFrames, 0.5f);
        const std::vector<std::vector<float>> input{a, b};
        INFO("block " << blk);
        expect_equal(run_legacy(legacy, kFrames, input, 2),
                     run_legacy(routed, kFrames, input, 2));
    }
}

TEST_CASE("SignalGraph::process automation matches legacy: two-source Add mix",
          "[host][graph][executor][routing][parity][automation]") {
    // Two automation sources (in:0, in:1) sum into the same parameter with Add
    // mix; the accumulate order + bounds clamp must match the legacy walk.
    auto build = [](SignalGraph& g, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto p = g.add_plugin_node(std::make_unique<AutomatedGainPlugin>(2), 2, 2, "P");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, p, c));
            REQUIRE(g.connect(p, c, out, c));
        }
        REQUIRE(g.connect_automation(in, 0, p, 1, 0.0f, 1.5f, 0.0f,
                                     pulp::host::AutomationMix::Add));
        REQUIRE(g.connect_automation(in, 1, p, 1, 0.0f, 1.5f, 0.0f,
                                     pulp::host::AutomationMix::Add));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph legacy, routed;
    build(legacy, false);
    build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));
    for (int blk = 0; blk < 4; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.7f + 0.04f * static_cast<float>(blk)),
            ramp(kFrames, 0.8f - 0.05f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(legacy, kFrames, input, 2),
                     run_legacy(routed, kFrames, input, 2));
    }
}

TEST_CASE("SignalGraph::process automation matches legacy: dense audio-rate modulation",
          "[host][graph][executor][routing][parity][automation]") {
    // in:0 drives the plugin's audio-rate parameter (id 2) per sample; the plugin
    // applies it sample-by-sample. The routed dense gather must build the same
    // per-sample parameter events the legacy walk does.
    auto build = [](SignalGraph& g, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto p = g.add_plugin_node(std::make_unique<AutomatedGainPlugin>(2), 2, 2, "P");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, p, c));
            REQUIRE(g.connect(p, c, out, c));
        }
        REQUIRE(g.connect_audio_rate_modulation(in, 0, p, 2, 0.0f, 2.0f, 0.0f,
                                                pulp::host::AutomationMix::Replace));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph legacy, routed;
    build(legacy, false);
    build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));
    for (int blk = 0; blk < 4; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.6f + 0.05f * static_cast<float>(blk)),
            ramp(kFrames, 0.4f + 0.03f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(legacy, kFrames, input, 2),
                     run_legacy(routed, kFrames, input, 2));
    }
}

TEST_CASE("SignalGraph::process automation matches legacy: dense audio-rate with PDC delay",
          "[host][graph][executor][routing][parity][automation][pdc]") {
    // The dense modulation source runs through a latency-64 plugin, so the
    // audio-rate edge into the mixing plugin is PDC-delayed by 64. Drive several
    // blocks (the delay ring carries state) and require block-for-block parity.
    auto build = [](SignalGraph& g, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto latP = g.add_plugin_node(
            std::make_unique<DeterministicPlugin>(
                DeterministicPlugin::Mode::kFull, 1.0f, 2, 2, /*latency=*/64),
            2, 2, "LatP");
        const auto p = g.add_plugin_node(std::make_unique<AutomatedGainPlugin>(2), 2, 2, "P");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, latP, c));
            REQUIRE(g.connect(latP, c, p, c));  // main audio (latency 64)
            REQUIRE(g.connect(p, c, out, c));
        }
        // Dense modulation from the plain (0-latency) input -> p's audio-rate
        // param; p.input_latency=64, so this edge is delay-compensated by 64.
        REQUIRE(g.connect_audio_rate_modulation(in, 0, p, 2, 0.0f, 2.0f, 0.0f,
                                                pulp::host::AutomationMix::Replace));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph legacy, routed;
    build(legacy, false);
    build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));
    for (int blk = 0; blk < 8; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.7f + 0.02f * static_cast<float>(blk)),
            ramp(kFrames, 0.5f + 0.02f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(legacy, kFrames, input, 2),
                     run_legacy(routed, kFrames, input, 2));
    }
}

TEST_CASE("SignalGraph::process automation executor path does not allocate on the audio thread",
          "[host][graph][executor][routing][rt-safety][automation]") {
    SignalGraph g;
    const auto in = g.add_input_node(2, "In");
    const auto p = g.add_plugin_node(std::make_unique<AutomatedGainPlugin>(2), 2, 2, "P");
    const auto out = g.add_output_node(2, "Out");
    for (int c = 0; c < 2; ++c) {
        REQUIRE(g.connect(in, c, p, c));
        REQUIRE(g.connect(p, c, out, c));
    }
    REQUIRE(g.connect_automation(in, 0, p, 1, 0.0f, 2.0f, /*smoothing_ms=*/5.0f,
                                 pulp::host::AutomationMix::Replace));
    // Also a dense audio-rate edge so the probe covers the per-sample gather.
    REQUIRE(g.connect_audio_rate_modulation(in, 1, p, 2, 0.0f, 2.0f, 0.0f,
                                            pulp::host::AutomationMix::Replace));
    g.set_canonical_executor_routing_enabled(true);
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));

    const auto l = ramp(kFrames, 0.8f), r = ramp(kFrames, 0.6f);
    std::vector<float> li = l, ri = r;
    std::vector<float> lo(kFrames, 0.0f), ro(kFrames, 0.0f);
    std::array<const float*, 2> ic{li.data(), ri.data()};
    std::array<float*, 2> oc{lo.data(), ro.data()};
    pulp::audio::BufferView<const float> iv(ic.data(), 2, kFrames);
    pulp::audio::BufferView<float> ov(oc.data(), 2, kFrames);

    g.process(ov, iv, kFrames);  // warm-up outside the probe
    {
        pulp::test::RtAllocationProbe probe;
        g.process(ov, iv, kFrames);
        REQUIRE_FALSE(probe.saw_allocation());
    }
}

TEST_CASE("SignalGraph::process routes any per-node SPARSE automation param count",
          "[host][graph][executor][routing][parity][automation]") {
    // A node automating more distinct SPARSE parameters than the old fixed
    // on-stack cap (64) once forced the legacy walk; the gather now sizes its
    // per-node accumulator off-RT to the actual count, so an arbitrary count
    // routes with output bit-identical to the walk. ManyParamSumGainPlugin's
    // output sums every parameter, so a dropped param would diverge.
    auto build = [](SignalGraph& g, int nparams, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto p =
            g.add_plugin_node(std::make_unique<ManyParamSumGainPlugin>(nparams, 2), 2, 2, "P");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, p, c));
            REQUIRE(g.connect(p, c, out, c));
        }
        // Distinct param ids 1..nparams, each a sparse (control-rate) edge with a
        // small per-param smoothing so the slew state is exercised too.
        for (int i = 0; i < nparams; ++i) {
            REQUIRE(g.connect_automation(in, i % 2, p, static_cast<uint32_t>(i + 1), 0.0f,
                                         1.0f, /*smoothing_ms=*/3.0f,
                                         pulp::host::AutomationMix::Replace));
        }
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
    };

    // Just past the old fixed cap (65) and a comfortably larger count (100).
    for (int nparams : {65, 100}) {
        SignalGraph legacy, routed;
        build(legacy, nparams, /*route=*/false);
        build(routed, nparams, /*route=*/true);
        REQUIRE(signal_graph_executor_eligible(routed));
        for (int blk = 0; blk < 4; ++blk) {
            const std::vector<std::vector<float>> input{
                ramp(kFrames, 0.6f + 0.04f * static_cast<float>(blk)),
                ramp(kFrames, 0.5f - 0.02f * static_cast<float>(blk))};
            INFO("nparams " << nparams << " block " << blk);
            expect_equal(run_legacy(legacy, kFrames, input, 2),
                         run_graph_process(routed, kFrames, input, 2));
        }
    }

    // The routed gather is allocation-free on the audio thread even well past
    // the old cap (all accumulator storage was sized off-RT in reset()). Build
    // the I/O buffers OUTSIDE the probe and call g.process() directly inside, so
    // the probe sees only the engine's work (not the harness's buffer setup).
    {
        SignalGraph g;
        build(g, 100, /*route=*/true);
        REQUIRE(signal_graph_executor_eligible(g));
        const auto l = ramp(kFrames, 0.7f), r = ramp(kFrames, 0.6f);
        std::vector<float> li = l, ri = r;
        std::vector<float> lo(kFrames, 0.0f), ro(kFrames, 0.0f);
        std::array<const float*, 2> ic{li.data(), ri.data()};
        std::array<float*, 2> oc{lo.data(), ro.data()};
        pulp::audio::BufferView<const float> iv(ic.data(), 2, kFrames);
        pulp::audio::BufferView<float> ov(oc.data(), 2, kFrames);
        g.process(ov, iv, kFrames);  // warm-up outside the probe
        {
            pulp::test::RtAllocationProbe probe;
            g.process(ov, iv, kFrames);
            REQUIRE_FALSE(probe.saw_allocation());
        }
    }
}

TEST_CASE("SignalGraph::process automation matches legacy: source also drives audio",
          "[host][graph][executor][routing][parity][automation]") {
    // A plugin's audio output both feeds a downstream plugin's audio input AND
    // drives its gain parameter. The source's output slot must stay live for the
    // automation gather to read it, and the routed output must match the walk.
    auto build = [](SignalGraph& g, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto a = g.add_plugin_node(std::make_unique<AutomatedGainPlugin>(2), 2, 2, "A");
        const auto b = g.add_plugin_node(std::make_unique<AutomatedGainPlugin>(2), 2, 2, "B");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, a, c));
            REQUIRE(g.connect(a, c, b, c));   // A's audio -> B's audio
            REQUIRE(g.connect(b, c, out, c));
        }
        REQUIRE(g.connect_automation(a, 0, b, 1, 0.0f, 2.0f, 0.0f,  // A:0 -> B's gain param
                                     pulp::host::AutomationMix::Replace));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph legacy, routed;
    build(legacy, false);
    build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));
    for (int blk = 0; blk < 4; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.6f + 0.04f * static_cast<float>(blk)),
            ramp(kFrames, 0.5f + 0.03f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(legacy, kFrames, input, 2),
                     run_legacy(routed, kFrames, input, 2));
    }
}

TEST_CASE("SignalGraph::process routes any per-node DENSE automation param count",
          "[host][graph][executor][routing][parity][automation]") {
    // The dense (audio-rate) gather's per-param accumulators were also a fixed
    // on-stack array; they now live in per-node scratch sized off-RT, so an
    // arbitrary distinct audio-rate param count routes bit-identically to the
    // walk. This PINS the dense-array move to per-node storage (a stack overflow
    // before the fix). A small block keeps the per-sample event count
    // (params * block) inside the parameter-event-queue capacity.
    constexpr int kSmall = 8;
    auto build = [kSmall](SignalGraph& g, int nparams, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto p =
            g.add_plugin_node(std::make_unique<ManyParamSumGainPlugin>(nparams, 2), 2, 2, "P");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, p, c));
            REQUIRE(g.connect(p, c, out, c));
        }
        for (int i = 0; i < nparams; ++i) {
            REQUIRE(g.connect_audio_rate_modulation(in, i % 2, p, static_cast<uint32_t>(i + 1),
                                                    0.0f, 1.0f, 0.0f,
                                                    pulp::host::AutomationMix::Replace));
        }
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kSmall));
    };

    // Just past the old fixed cap (65) and a larger count (100); 100 * 8 = 800
    // per-sample events stays within the per-node event-queue capacity.
    for (int nparams : {65, 100}) {
        SignalGraph legacy, routed;
        build(legacy, nparams, /*route=*/false);
        build(routed, nparams, /*route=*/true);
        REQUIRE(signal_graph_executor_eligible(routed));
        for (int blk = 0; blk < 4; ++blk) {
            const std::vector<std::vector<float>> input{
                ramp(kSmall, 0.6f + 0.04f * static_cast<float>(blk)),
                ramp(kSmall, 0.5f - 0.02f * static_cast<float>(blk))};
            INFO("nparams " << nparams << " block " << blk);
            expect_equal(run_legacy(legacy, kSmall, input, 2),
                         run_graph_process(routed, kSmall, input, 2));
        }
    }
}

TEST_CASE("SignalGraph::process parallel path routes large per-node automation counts",
          "[host][graph][executor][routing][parity][parallel][automation]") {
    // Several plugin nodes at the same graph level, each automating more distinct
    // parameters than the old fixed cap, run concurrently on the parallel path.
    // Each node's automation gather touches only its own per-node accumulator
    // slice; the parallel-routed output must stay bit-identical to the legacy
    // walk across blocks — locking the per-node-slice parallel-safety of both the
    // sparse and dense accumulators.
    constexpr int kSmall = 8;
    constexpr int kPlugins = 4;
    constexpr int kParams = 100;  // well past the old fixed cap (64)
    auto build = [kPlugins, kParams, kSmall](SignalGraph& g, bool dense, bool parallel) {
        const auto in = g.add_input_node(2, "In");
        const auto out = g.add_output_node(2, "Out");
        for (int k = 0; k < kPlugins; ++k) {
            const auto p = g.add_plugin_node(
                std::make_unique<ManyParamSumGainPlugin>(kParams, 2), 2, 2, "P");
            for (int c = 0; c < 2; ++c) {
                REQUIRE(g.connect(in, c, p, c));
                REQUIRE(g.connect(p, c, out, c));
            }
            for (int i = 0; i < kParams; ++i) {
                const auto pid = static_cast<uint32_t>(i + 1);
                if (dense) {
                    REQUIRE(g.connect_audio_rate_modulation(in, i % 2, p, pid, 0.0f, 1.0f, 0.0f,
                                                            pulp::host::AutomationMix::Replace));
                } else {
                    REQUIRE(g.connect_automation(in, i % 2, p, pid, 0.0f, 1.0f, 3.0f,
                                                 pulp::host::AutomationMix::Replace));
                }
            }
        }
        g.set_parallel_routing_enabled(parallel);
        REQUIRE(g.prepare(kSr, dense ? kSmall : kFrames));
    };

    for (bool dense : {false, true}) {
        const int frames = dense ? kSmall : kFrames;
        SignalGraph legacy, par;
        build(legacy, dense, /*parallel=*/false);
        build(par, dense, /*parallel=*/true);
        REQUIRE(signal_graph_executor_eligible(par));
        for (int blk = 0; blk < 4; ++blk) {
            const std::vector<std::vector<float>> input{
                ramp(frames, 0.6f + 0.03f * static_cast<float>(blk)),
                ramp(frames, 0.5f - 0.02f * static_cast<float>(blk))};
            INFO((dense ? "dense" : "sparse") << " block " << blk);
            expect_equal(run_legacy(legacy, frames, input, 2),
                         run_graph_process(par, frames, input, 2));
        }
        // Guard the test's premise: the worker path must have actually dispatched
        // a parallel level (4 plugins at one level), so this stays a parallel-vs-
        // walk check and can't silently degrade to serial if a default/threshold
        // changes.
        REQUIRE(par.routing_executor_stats().parallel_levels_dispatched > 0);
    }
}

TEST_CASE("SignalGraph::process automation matches legacy: dense Replace + Add on one param",
          "[host][graph][executor][routing][parity][automation]") {
    // Two dense edges into the same audio-rate parameter — one Replace, one Add —
    // so the per-sample accumulate order + bounds clamp must match the walk.
    auto build = [](SignalGraph& g, bool route) {
        const auto in = g.add_input_node(2, "In");
        const auto p = g.add_plugin_node(std::make_unique<AutomatedGainPlugin>(2), 2, 2, "P");
        const auto out = g.add_output_node(2, "Out");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, p, c));
            REQUIRE(g.connect(p, c, out, c));
        }
        REQUIRE(g.connect_audio_rate_modulation(in, 0, p, 2, 0.0f, 1.2f, 0.0f,
                                                pulp::host::AutomationMix::Replace));
        REQUIRE(g.connect_audio_rate_modulation(in, 1, p, 2, 0.0f, 1.2f, 0.0f,
                                                pulp::host::AutomationMix::Add));
        g.set_canonical_executor_routing_enabled(route);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph legacy, routed;
    build(legacy, false);
    build(routed, true);
    REQUIRE(signal_graph_executor_eligible(routed));
    for (int blk = 0; blk < 4; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.7f + 0.03f * static_cast<float>(blk)),
            ramp(kFrames, 0.6f - 0.02f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(legacy, kFrames, input, 2),
                     run_legacy(routed, kFrames, input, 2));
    }
}

namespace {

// in(2ch) -> N parallel gains -> out(2ch). A wide level so the parallel executor
// actually dispatches across workers. `parallel` opts into the parallel path.
void build_wide_signal_graph(SignalGraph& g, int n, bool parallel) {
    const auto in = g.add_input_node(2, "In");
    const auto out = g.add_output_node(2, "Out");
    for (int i = 0; i < n; ++i) {
        const auto gn = g.add_gain_node("G");
        for (int c = 0; c < 2; ++c) {
            REQUIRE(g.connect(in, c, gn, c));
            REQUIRE(g.connect(gn, c, out, c));
        }
        REQUIRE(g.set_node_gain(gn, 0.02f + 0.003f * static_cast<float>(i)));
    }
    g.set_parallel_routing_enabled(parallel);
    REQUIRE(g.prepare(kSr, kFrames));
}

}  // namespace

TEST_CASE("standalone executor routing build serializes with publication",
          "[host][graph][executor][routing][rt-safety][threads][tsan]") {
    // The standalone builder resolves raw pointers into the published
    // CompiledGraph and then stores an opaque keepalive. Exercise that whole
    // sequence against repeated prepare/release publication so a resolver
    // cannot observe one generation while the keepalive pins another (or race
    // the publisher-owned Slot::live() shared_ptr).
    SignalGraph g;
    build_wide_signal_graph(g, 8, /*parallel=*/true);
    // Start from an unprepared generation so the builder's rejection path is
    // exercised deterministically before publication begins.
    g.release();

    std::atomic<bool> stop{false};
    std::atomic<bool> started{false};
    std::atomic<std::uint64_t> builds{0};
    std::atomic<std::uint64_t> successful_builds{0};
    std::atomic<std::uint64_t> rejected_builds{0};
    std::atomic<bool> invalid_result{false};
    std::thread builder([&] {
        started.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_relaxed)) {
            SignalGraphExecutorRouting routing;
            const bool built = build_signal_graph_executor_routing(g, routing);
            if (built) {
                if (!routing.valid || !routing.snapshot_keepalive ||
                    routing.snapshot.buffer_slot_count() == 0) {
                    invalid_result.store(true, std::memory_order_relaxed);
                }
                successful_builds.fetch_add(1, std::memory_order_relaxed);
            } else {
                rejected_builds.fetch_add(1, std::memory_order_relaxed);
            }
            builds.fetch_add(1, std::memory_order_relaxed);
        }
    });

    CHECK(pulp::test::wait_for_condition([&] { return started.load(std::memory_order_acquire); }));
    REQUIRE(pulp::test::wait_for_condition(
        [&] { return rejected_builds.load(std::memory_order_relaxed) > 0; }));
    bool prepared_all = true;
    for (int i = 0; i < 100; ++i) {
        if (!g.prepare(kSr, kFrames)) {
            prepared_all = false;
            break;
        }
        g.release();
    }
    // Leave the graph in its normal prepared state for the postcondition and
    // for the builder's final iterations.
    prepared_all = g.prepare(kSr, kFrames) && prepared_all;
    stop.store(true, std::memory_order_release);
    builder.join();

    REQUIRE(prepared_all);
    REQUIRE(builds.load(std::memory_order_relaxed) > 0);
    REQUIRE(successful_builds.load(std::memory_order_relaxed) > 0);
    REQUIRE(rejected_builds.load(std::memory_order_relaxed) > 0);
    CHECK_FALSE(invalid_result.load(std::memory_order_relaxed));
}

TEST_CASE("SignalGraph::process parallel path matches legacy: wide graph",
          "[host][graph][executor][routing][parity][parallel]") {
    SignalGraph legacy, par;
    build_wide_signal_graph(legacy, 16, /*parallel=*/false);
    build_wide_signal_graph(par, 16, /*parallel=*/true);
    REQUIRE(signal_graph_executor_eligible(par));
    for (int blk = 0; blk < 4; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.7f + 0.04f * static_cast<float>(blk)),
            ramp(kFrames, 0.5f - 0.02f * static_cast<float>(blk))};
        INFO("block " << blk);
        expect_equal(run_legacy(legacy, kFrames, input, 2),
                     run_legacy(par, kFrames, input, 2));
    }
}

TEST_CASE("SignalGraph::process parallel path matches legacy: feedback across blocks",
          "[host][graph][executor][routing][parity][parallel]") {
    // The parallel executor captures feedback after the level walk (serial), so a
    // feedback graph must match the legacy walk block-for-block on the parallel path.
    SignalGraph legacy, par;
    build_feedback_graph(legacy, 0.5f, /*route_executor=*/false);
    par.set_parallel_routing_enabled(true);
    {
        const auto in = par.add_input_node(1, "In");
        const auto a = par.add_gain_node("A");
        const auto out = par.add_output_node(1, "Out");
        REQUIRE(par.connect(in, 0, a, 0));
        REQUIRE(par.connect(a, 0, out, 0));
        REQUIRE(par.connect_feedback(a, 0, a, 0));
        REQUIRE(par.set_node_gain(a, 0.5f));
        REQUIRE(par.prepare(kSr, kFrames));
    }
    REQUIRE(signal_graph_executor_eligible(par));
    for (int blk = 0; blk < 6; ++blk) {
        const auto x = ramp(kFrames, 0.4f + 0.1f * static_cast<float>(blk));
        expect_equal(run_legacy(legacy, kFrames, {x}, 1),
                     run_legacy(par, kFrames, {x}, 1));
    }
}

TEST_CASE("SignalGraph::process parallel path does not allocate on the audio thread",
          "[host][graph][executor][routing][rt-safety][parallel]") {
    SignalGraph g;
    build_wide_signal_graph(g, 16, /*parallel=*/true);
    REQUIRE(signal_graph_executor_eligible(g));
    const auto l = ramp(kFrames, 0.8f), r = ramp(kFrames, 0.6f);
    std::vector<float> li = l, ri = r, lo(kFrames, 0.0f), ro(kFrames, 0.0f);
    std::array<const float*, 2> ic{li.data(), ri.data()};
    std::array<float*, 2> oc{lo.data(), ro.data()};
    pulp::audio::BufferView<const float> iv(ic.data(), 2, kFrames);
    pulp::audio::BufferView<float> ov(oc.data(), 2, kFrames);
    g.process(ov, iv, kFrames);  // warm up the workers outside the probe
    {
        pulp::test::RtAllocationProbe probe;
        g.process(ov, iv, kFrames);
        REQUIRE_FALSE(probe.saw_allocation());
    }
}

TEST_CASE("SignalGraph re-prepare while the parallel path renders is race-free",
          "[host][graph][executor][routing][rt-safety][threads][parallel]") {
    // The disabled control is the independent walk oracle. A wide level must
    // dispatch through workers after every re-prepare, not silently downgrade
    // to the serial executor or the walk while snapshots are retired.
    SignalGraph g, walk;
    build_wide_signal_graph(g, 8, /*parallel=*/true);
    build_wide_signal_graph(walk, 8, /*parallel=*/false);
    walk.set_canonical_executor_routing_enabled(false);
    const std::vector<std::vector<float>> input{std::vector<float>(kFrames, 0.3f),
                                                std::vector<float>(kFrames, 0.2f)};
    const auto expected = run_graph_process(walk, kFrames, input, 2);
    REQUIRE(walk.routing_executor_stats().blocks_processed == 0);
    REQUIRE(g.routed_execution_status(kFrames).routed_path_ready());

    std::atomic<bool> stop{false};
    std::atomic<bool> started{false};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> rendered{0};
    std::atomic<bool> output_mismatch{false};
    std::thread audio([&] {
        std::vector<float> li(kFrames, 0.3f), ri(kFrames, 0.2f);
        std::vector<float> lo(kFrames, 0.0f), ro(kFrames, 0.0f);
        std::array<const float*, 2> ic{li.data(), ri.data()};
        std::array<float*, 2> oc{lo.data(), ro.data()};
        pulp::audio::BufferView<const float> iv(ic.data(), 2, kFrames);
        pulp::audio::BufferView<float> ov(oc.data(), 2, kFrames);
        started.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_relaxed)) {
            g.process(ov, iv, kFrames); // a re-prepare may cause a silent gap
            bool non_silent = false;
            for (int i = 0; i < kFrames; ++i) {
                non_silent |= lo[i] != 0.0f || ro[i] != 0.0f;
            }
            if (non_silent) {
                for (int i = 0; i < kFrames; ++i) {
                    if (lo[i] != expected[0][i] || ro[i] != expected[1][i]) {
                        output_mismatch.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
                rendered.fetch_add(1, std::memory_order_relaxed);
            }
            blocks.fetch_add(1, std::memory_order_relaxed);
        }
    });
    // Bounded: an unbounded spin here hangs the suite if the audio thread never
    // starts, where the CHECK below reports that as the failure it is.
    CHECK(pulp::test::wait_for_condition(
        [&] { return started.load(std::memory_order_acquire); }));
    bool prepared_all = true, parallel_resumed_all = true;
    for (int i = 0; i < 200; ++i) {
        if (!g.prepare(kSr, kFrames)) {
            prepared_all = false;
            break;
        }
        const auto dispatched = g.routing_executor_stats().parallel_levels_dispatched;
        if (!pulp::test::wait_for_condition([&] {
                return g.routing_executor_stats().parallel_levels_dispatched > dispatched;
            })) {
            parallel_resumed_all = false;
            break;
        }
    }
    stop.store(true, std::memory_order_relaxed);
    audio.join();
    REQUIRE(prepared_all);
    REQUIRE(parallel_resumed_all);
    REQUIRE(blocks.load() > 0);
    REQUIRE(rendered.load() > 0);
    CHECK_FALSE(output_mismatch.load());
    const auto active_stats = g.routing_executor_stats();
    CHECK(active_stats.blocks_processed >= 200);
    CHECK(active_stats.parallel_levels_dispatched >= 200);
    CHECK(active_stats.invalid_blocks == 0);
    CHECK(active_stats.invalid_snapshots == 0);
    CHECK(active_stats.command_scratch_failures == 0);
    CHECK(active_stats.node_failures == 0);
    CHECK(g.routed_walk_fallbacks() == 0);
    CHECK(g.routed_only_execution_failures() == 0);
    CHECK(walk.routing_executor_stats().blocks_processed == 0);

    // release() unpublishes the snapshot; the pool remains allocated, but no
    // post-release process block may reach it. A positive block afterwards must
    // clear the caller's output without touching executor stats.
    g.release();
    const auto before = g.routing_executor_stats();
    std::vector<float> li(kFrames, 0.3f), ri(kFrames, 0.2f);
    std::vector<float> lo(kFrames, 1.0f), ro(kFrames, 1.0f);
    std::array<const float*, 2> ic{li.data(), ri.data()};
    std::array<float*, 2> oc{lo.data(), ro.data()};
    pulp::audio::BufferView<const float> iv(ic.data(), 2, kFrames);
    pulp::audio::BufferView<float> ov(oc.data(), 2, kFrames);
    g.process(ov, iv, kFrames);
    for (int i = 0; i < kFrames; ++i) {
        CHECK(lo[i] == 0.0f);
        CHECK(ro[i] == 0.0f);
    }
    const auto after = g.routing_executor_stats();
    CHECK(after.blocks_processed == before.blocks_processed);
    CHECK(after.parallel_levels_dispatched == before.parallel_levels_dispatched);
    CHECK(after.serial_levels_run == before.serial_levels_run);
    CHECK(g.routed_walk_fallbacks() == 0);
    CHECK(g.routed_only_execution_failures() == 0);
}

namespace {

// in(2ch) -> 3 independent gain chains (chain A has one-block feedback, so the
// graph is STATEFUL across blocks) -> all three sum into out(2ch). The three
// chains share one parallel level (independent, fed from input); the output node
// accumulates 3 incoming connections per channel, so its level runs serially in
// topo order. Exercises parallel dispatch AND the multi-sink float-reduction
// order whose determinism this golden locks. `parallel` opts into the pool path.
void build_multisink_stateful(SignalGraph& g, bool parallel) {
    const auto in = g.add_input_node(2, "In");
    const auto out = g.add_output_node(2, "Out");
    const auto a = g.add_gain_node("A");
    const auto b = g.add_gain_node("B");
    const auto c = g.add_gain_node("C");
    for (int ch = 0; ch < 2; ++ch) {
        REQUIRE(g.connect(in, ch, a, ch));
        REQUIRE(g.connect(in, ch, b, ch));
        REQUIRE(g.connect(in, ch, c, ch));
        REQUIRE(g.connect(a, ch, out, ch));
        REQUIRE(g.connect(b, ch, out, ch));
        REQUIRE(g.connect(c, ch, out, ch));
        REQUIRE(g.connect_feedback(a, ch, a, ch));  // chain A carries state
    }
    REQUIRE(g.set_node_gain(a, 0.31f));
    REQUIRE(g.set_node_gain(b, 0.52f));
    REQUIRE(g.set_node_gain(c, 0.17f));
    g.set_parallel_routing_enabled(parallel);
    REQUIRE(g.prepare(kSr, kFrames));
    // Guard against a vacuous legacy-vs-legacy comparison: the topology must be
    // eligible so the parallel session genuinely routes through the worker pool.
    REQUIRE(signal_graph_executor_eligible(g));
}

// Render a fixed multi-block input sequence through a fresh graph, returning the
// concatenated per-channel output (state carried block to block).
std::vector<std::vector<float>> render_session(bool parallel, int blocks) {
    SignalGraph g;
    build_multisink_stateful(g, parallel);
    std::vector<std::vector<float>> seq(2);
    for (int blk = 0; blk < blocks; ++blk) {
        const std::vector<std::vector<float>> input{
            ramp(kFrames, 0.6f + 0.05f * static_cast<float>(blk)),
            ramp(kFrames, 0.4f + 0.03f * static_cast<float>(blk))};
        const auto out = run_legacy(g, kFrames, input, 2);
        for (int ch = 0; ch < 2; ++ch)
            seq[ch].insert(seq[ch].end(), out[ch].begin(), out[ch].end());
    }
    return seq;
}

}  // namespace

TEST_CASE("Golden: parallel multi-sink stateful graph renders identically run-to-run",
          "[host][graph][executor][routing][parallel][golden][determinism]") {
    // Two independent sessions (fresh graph each) over the SAME input sequence on
    // the parallel path must produce bit-identical output: the worker-pool
    // dispatch order must not perturb results, and the multi-sink accumulation
    // order is fixed (AudioOutput levels run serially in topo order — never
    // parallel-reduced). Locks the deterministic-reduction design decision.
    constexpr int kBlocks = 8;
    const auto run1 = render_session(/*parallel=*/true, kBlocks);
    const auto run2 = render_session(/*parallel=*/true, kBlocks);
    expect_equal(run1, run2);
    // And the parallel render equals the deterministic legacy walk (cross-engine
    // determinism over the full stateful session, not just one block).
    const auto legacy = render_session(/*parallel=*/false, kBlocks);
    expect_equal(run1, legacy);
}

// ── Custom-node routing parity ───────────────────────────────────────────────
// Custom (CustomNodeType) nodes route through the canonical executor by default,
// just like Plugin nodes. These prove the routed Custom binding is bit-identical
// to SignalGraph's own walk for the three cases that matter: a stateful custom
// node (state advanced per instance across blocks), a stateless one, and an
// unresolved one (the binding's pass-through-or-zero matching the walk).
namespace {

// A stateful custom node: its opaque instance carries a one-pole accumulator
// across blocks, so a routed render that double-ran or skipped state would
// diverge from the walk. Each graph gets its OWN instance (register + add per
// graph), so the walk-graph and routed-graph advance independent state.
struct CustomAccum { float state = 0.0f; };
pulp::host::CustomNodeType make_accum_type() {
    pulp::host::CustomNodeType t;
    t.type_id = "pulp.test.accum";
    t.version = 1;
    t.num_input_ports = 1;
    t.num_output_ports = 1;
    t.default_name = "Accum";
    t.create = []() -> void* { return new CustomAccum(); };
    t.destroy = [](void* p) { delete static_cast<CustomAccum*>(p); };
    t.reset = [](void* p) { static_cast<CustomAccum*>(p)->state = 0.0f; };
    t.process_instance = [](void* p, pulp::audio::BufferView<float>& out,
                            const pulp::audio::BufferView<const float>& in, int n) {
        auto* s = static_cast<CustomAccum*>(p);
        for (int i = 0; i < n; ++i) {
            s->state = s->state * 0.75f + in.channel_ptr(0)[i];
            out.channel_ptr(0)[i] = s->state;
        }
    };
    return t;
}

// A stateless custom node: a fixed scale, no instance.
pulp::host::CustomNodeType make_scale_type() {
    pulp::host::CustomNodeType t;
    t.type_id = "pulp.test.scale";
    t.version = 1;
    t.num_input_ports = 1;
    t.num_output_ports = 1;
    t.default_name = "Scale";
    t.process = [](pulp::audio::BufferView<float>& out,
                   const pulp::audio::BufferView<const float>& in, int n) {
        for (int i = 0; i < n; ++i) out.channel_ptr(0)[i] = in.channel_ptr(0)[i] * 0.625f;
    };
    return t;
}

// A PARTIAL-writing custom node: the first block seeds the whole output, then
// later blocks write only the first half and leave the tail untouched. A node
// that does not fully overwrite its output relies on a persistent per-node
// output buffer — the untouched tail must carry the PREVIOUS block's samples.
// Exercises the persistent-output contract for custom nodes (regression guard:
// without it the routed tail would be a recycled or zeroed slot while the walk
// keeps the stale tail).
struct CustomPartial {
    int blocks = 0;
};

pulp::host::CustomNodeType make_partial_type() {
    pulp::host::CustomNodeType t;
    t.type_id = "pulp.test.partial";
    t.version = 1;
    t.num_input_ports = 1;
    t.num_output_ports = 1;
    t.default_name = "Partial";
    t.create = []() -> void* { return new CustomPartial{}; };
    t.destroy = [](void* p) { delete static_cast<CustomPartial*>(p); };
    t.reset = [](void* p) { static_cast<CustomPartial*>(p)->blocks = 0; };
    t.process_instance = [](void* p, pulp::audio::BufferView<float>& out,
                            const pulp::audio::BufferView<const float>& in, int n) {
        auto* state = static_cast<CustomPartial*>(p);
        const int limit = state->blocks++ == 0 ? n : n / 2;
        for (int i = 0; i < limit; ++i)
            out.channel_ptr(0)[i] = in.channel_ptr(0)[i] * 0.5f;
        // [n/2, n) is deliberately untouched after the first block.
    };
    return t;
}

struct CustomDelay4 {
    std::array<float, 4> history{};
    std::size_t cursor = 0;
};

pulp::host::CustomNodeType make_delay4_type() {
    pulp::host::CustomNodeType t;
    t.type_id = "pulp.test.delay4";
    t.version = 1;
    t.num_input_ports = 1;
    t.num_output_ports = 1;
    t.default_name = "Delay4";
    t.latency_samples = [](double) { return 4; };
    t.create = []() -> void* { return new CustomDelay4(); };
    t.destroy = [](void* p) { delete static_cast<CustomDelay4*>(p); };
    t.reset = [](void* p) { *static_cast<CustomDelay4*>(p) = {}; };
    t.process_instance = [](void* p, pulp::audio::BufferView<float>& out,
                            const pulp::audio::BufferView<const float>& in, int n) {
        auto& delay = *static_cast<CustomDelay4*>(p);
        for (int i = 0; i < n; ++i) {
            out.channel_ptr(0)[i] = delay.history[delay.cursor];
            delay.history[delay.cursor] = in.channel_ptr(0)[i];
            delay.cursor = (delay.cursor + 1) % delay.history.size();
        }
    };
    return t;
}

}  // namespace

TEST_CASE("Translated routing matches SignalGraph: stateful custom node parity",
          "[host][graph][executor][routing][parity][custom]") {
    // Two identical graphs over the same per-block input — one forced onto the
    // legacy walk, one routed by default — must agree sample-for-sample across
    // many blocks, proving the routed Custom binding advances the same per-
    // instance state the walk does.
    auto build = [](SignalGraph& g, bool route_executor) {
        REQUIRE(g.register_custom_node_type(make_accum_type()));
        const auto in = g.add_input_node(1, "In");
        const auto node = g.add_custom_node("pulp.test.accum", "Accum");
        const auto out = g.add_output_node(1, "Out");
        REQUIRE(node != 0);
        REQUIRE(g.connect(in, 0, node, 0));
        REQUIRE(g.connect(node, 0, out, 0));
        g.set_canonical_executor_routing_enabled(route_executor);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph walk, routed;
    build(walk, /*route_executor=*/false);
    build(routed, /*route_executor=*/true);
    REQUIRE(signal_graph_executor_eligible(routed));

    for (int blk = 0; blk < 6; ++blk) {
        CAPTURE(blk);
        const auto x = ramp(kFrames, 0.4f + 0.1f * static_cast<float>(blk));
        std::vector<float> wi = x, ri = x, wo(kFrames, 0.0f), ro(kFrames, 0.0f);
        std::array<const float*, 1> wic{wi.data()}, ric{ri.data()};
        std::array<float*, 1> woc{wo.data()}, roc{ro.data()};
        pulp::audio::BufferView<const float> wiv(wic.data(), 1, kFrames),
            riv(ric.data(), 1, kFrames);
        pulp::audio::BufferView<float> wov(woc.data(), 1, kFrames),
            rov(roc.data(), 1, kFrames);
        walk.process(wov, wiv, kFrames);
        routed.process(rov, riv, kFrames);
        for (int i = 0; i < kFrames; ++i)
            REQUIRE(wo[static_cast<std::size_t>(i)] == ro[static_cast<std::size_t>(i)]);
    }
}

TEST_CASE("Standalone translated routing carries Custom latency into diamond PDC",
          "[host][graph][executor][routing][parity][custom][pdc]") {
    auto build = [](SignalGraph& graph) {
        REQUIRE(graph.register_custom_node_type(make_delay4_type()));
        const auto input = graph.add_input_node(1, "input");
        const auto delayed = graph.add_custom_node("pulp.test.delay4", 1, "delayed");
        const auto dry = graph.add_gain_node("dry");
        const auto output = graph.add_output_node(1, "output");
        REQUIRE(graph.connect(input, 0, delayed, 0));
        REQUIRE(graph.connect(delayed, 0, output, 0));
        REQUIRE(graph.connect(input, 0, dry, 0));
        REQUIRE(graph.connect(dry, 0, output, 0));
        REQUIRE(graph.prepare(kSr, kFrames));
        REQUIRE(graph.latency_samples() == 4);
    };

    SignalGraph walk;
    SignalGraph translated;
    build(walk);
    build(translated);
    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(translated, routing));
    REQUIRE(routing.valid);

    std::vector<float> impulse(kFrames, 0.0f);
    impulse[0] = 1.0f;
    const std::vector<std::vector<float>> input{impulse};
    const auto expected = run_legacy(walk, kFrames, input, 1);
    pulp::format::GraphRuntimeExecutor executor;
    const auto actual = run_routed(executor, routing, kFrames, input, 1);
    expect_equal(actual, expected);
    for (int i = 0; i < 4; ++i) REQUIRE(actual[0][i] == 0.0f);
    REQUIRE(actual[0][4] == 2.0f);
}

TEST_CASE("Lowerable Custom latency clamps to the signed host-reporting range",
          "[host][graph][executor][routing][custom][pdc]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(1, "input");
    const auto first =
        graph.add_unresolved_custom_node("pulp.test.latency-clamp", 1, 1, 1, "first");
    const auto second =
        graph.add_unresolved_custom_node("pulp.test.latency-clamp", 1, 1, 1, "second");
    const auto output = graph.add_output_node(1, "output");
    REQUIRE(graph.connect(input, 0, first, 0));
    REQUIRE(graph.connect(first, 0, second, 0));
    REQUIRE(graph.connect(second, 0, output, 0));

    CHECK(pulp::host::calculate_lowerable_graph_latency_samples(
              graph.nodes(), graph.connections(),
              [](pulp::host::NodeId) { return std::numeric_limits<int>::max(); }) ==
          std::numeric_limits<int>::max());
}

TEST_CASE("Parallel routing matches SignalGraph: wide stateful custom level",
          "[host][graph][executor][routing][parity][custom][parallel]") {
    // A wide level of independent stateful custom nodes forces the levelized
    // parallel executor to run multiple process_instance callbacks on worker
    // threads at once. Each node owns a distinct instance, so the per-instance
    // state must advance exactly as the single-threaded walk does — proving the
    // custom binding is parallel-safe (and, under TSan, race-free).
    constexpr int kWidth = 6;
    auto build = [](SignalGraph& g, bool parallel) {
        REQUIRE(g.register_custom_node_type(make_accum_type()));
        const auto in = g.add_input_node(1, "In");
        const auto out = g.add_output_node(1, "Out");
        for (int i = 0; i < kWidth; ++i) {
            const auto node = g.add_custom_node("pulp.test.accum", "Accum");
            REQUIRE(node != 0);
            REQUIRE(g.connect(in, 0, node, 0));
            REQUIRE(g.connect(node, 0, out, 0));  // fan-in mix at the output
        }
        // Reference runs the legacy walk; the test graph routes across worker
        // threads. Bit-exact agreement proves both the routed Custom binding AND
        // its parallel dispatch match the walk.
        g.set_canonical_executor_routing_enabled(parallel);
        g.set_parallel_routing_enabled(parallel);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph walk, routed;
    build(walk, /*parallel=*/false);    // legacy walk (independent reference)
    build(routed, /*parallel=*/true);   // levelized parallel routed

    for (int blk = 0; blk < 6; ++blk) {
        CAPTURE(blk);
        const auto x = ramp(kFrames, 0.3f + 0.08f * static_cast<float>(blk));
        std::vector<float> wi = x, ri = x, wo(kFrames, 0.0f), ro(kFrames, 0.0f);
        std::array<const float*, 1> wic{wi.data()}, ric{ri.data()};
        std::array<float*, 1> woc{wo.data()}, roc{ro.data()};
        pulp::audio::BufferView<const float> wiv(wic.data(), 1, kFrames),
            riv(ric.data(), 1, kFrames);
        pulp::audio::BufferView<float> wov(woc.data(), 1, kFrames),
            rov(roc.data(), 1, kFrames);
        walk.process(wov, wiv, kFrames);
        routed.process(rov, riv, kFrames);
        for (int i = 0; i < kFrames; ++i)
            REQUIRE(wo[static_cast<std::size_t>(i)] == ro[static_cast<std::size_t>(i)]);
    }
}

TEST_CASE("Translated routing matches SignalGraph: partial-writing custom node persists its tail",
          "[host][graph][executor][routing][parity][custom]") {
    // A custom node that overwrites only the first half of its output must, on
    // the routed path, keep the untouched tail from the previous block — exactly
    // as the walk's persistent per-node buffer does. Bit-exact across blocks
    // guards the custom persistent_output contract.
    auto build = [](SignalGraph& g, bool route_executor) {
        REQUIRE(g.register_custom_node_type(make_partial_type()));
        const auto in = g.add_input_node(1, "In");
        const auto node = g.add_custom_node("pulp.test.partial", "Partial");
        const auto out = g.add_output_node(1, "Out");
        REQUIRE(node != 0);
        REQUIRE(g.connect(in, 0, node, 0));
        REQUIRE(g.connect(node, 0, out, 0));
        g.set_canonical_executor_routing_enabled(route_executor);
        REQUIRE(g.prepare(kSr, kFrames));
    };
    SignalGraph walk, routed;
    build(walk, /*route_executor=*/false);
    build(routed, /*route_executor=*/true);

    for (int blk = 0; blk < 6; ++blk) {
        CAPTURE(blk);
        const auto x = ramp(kFrames, 0.5f + 0.09f * static_cast<float>(blk));
        std::vector<float> wi = x, ri = x, wo(kFrames, 0.0f), ro(kFrames, 0.0f);
        std::array<const float*, 1> wic{wi.data()}, ric{ri.data()};
        std::array<float*, 1> woc{wo.data()}, roc{ro.data()};
        pulp::audio::BufferView<const float> wiv(wic.data(), 1, kFrames),
            riv(ric.data(), 1, kFrames);
        pulp::audio::BufferView<float> wov(woc.data(), 1, kFrames),
            rov(roc.data(), 1, kFrames);
        walk.process(wov, wiv, kFrames);
        routed.process(rov, riv, kFrames);
        for (int i = 0; i < kFrames; ++i)
            REQUIRE(wo[static_cast<std::size_t>(i)] == ro[static_cast<std::size_t>(i)]);

        // X4 fixture: the untouched second half is a deterministic, non-zero
        // tail from the preceding block.  Pin this independently of the
        // parity loop so a future implementation cannot satisfy equality by
        // clearing both paths at the block boundary.
        if (blk > 0) {
            REQUIRE(std::fabs(ro[static_cast<std::size_t>(kFrames / 2)]) > 1.0e-6f);
        }
    }
}

TEST_CASE("Translated routing matches SignalGraph: stateless custom node parity",
          "[host][graph][executor][routing][parity][custom]") {
    SignalGraph g;
    REQUIRE(g.register_custom_node_type(make_scale_type()));
    const auto in = g.add_input_node(1, "In");
    const auto node = g.add_custom_node("pulp.test.scale", "Scale");
    const auto out = g.add_output_node(1, "Out");
    REQUIRE(node != 0);
    REQUIRE(g.connect(in, 0, node, 0));
    REQUIRE(g.connect(node, 0, out, 0));
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));

    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.8f)};
    expect_equal(run_legacy(g, kFrames, input, 1),
                 run_routed(exec, routing, kFrames, input, 1));
}

TEST_CASE("Translated routing matches SignalGraph: unresolved custom node pass-through",
          "[host][graph][executor][routing][parity][custom]") {
    // An unresolved custom type (never registered) routes via the binding's
    // pass-through-or-zero, exactly as SignalGraph's walk handles it: input
    // copied straight to output. Both paths must be bit-identical.
    SignalGraph g;
    const auto in = g.add_input_node(1, "In");
    const auto node = g.add_unresolved_custom_node("test.unregistered", 1, 1, 1, "Custom");
    const auto out = g.add_output_node(1, "Out");
    REQUIRE(node != 0);
    REQUIRE(g.connect(in, 0, node, 0));
    REQUIRE(g.connect(node, 0, out, 0));
    REQUIRE(g.prepare(kSr, kFrames));
    REQUIRE(signal_graph_executor_eligible(g));

    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(g, routing));
    REQUIRE(routing.valid);
    pulp::format::GraphRuntimeExecutor exec;
    const std::vector<std::vector<float>> input{ramp(kFrames, 0.7f)};
    expect_equal(run_legacy(g, kFrames, input, 1),
                 run_routed(exec, routing, kFrames, input, 1));

    // Planted IEEE-754 values exercise the one-edge gather's 0 + source
    // arithmetic rather than a raw memcpy: signed zero, a payloaded NaN,
    // infinity, and a subnormal must remain parity-safe across a split block.
    std::vector<float> specials(static_cast<std::size_t>(kFrames), 0.0f);
    specials[0] = std::bit_cast<float>(std::uint32_t{0x80000000u});
    specials[1] = std::bit_cast<float>(std::uint32_t{0x7fc12345u});
    specials[2] = std::numeric_limits<float>::infinity();
    specials[3] = std::numeric_limits<float>::denorm_min();
    const auto first = std::vector<std::vector<float>>{specials};
    const auto legacy_specials = run_legacy(g, kFrames, first, 1);
    const auto routed_specials = run_routed(exec, routing, kFrames, first, 1);
    REQUIRE(legacy_specials.size() == routed_specials.size());
    for (std::size_t i = 0; i < legacy_specials[0].size(); ++i)
        REQUIRE(std::bit_cast<std::uint32_t>(legacy_specials[0][i]) ==
                std::bit_cast<std::uint32_t>(routed_specials[0][i]));
    const auto second = std::vector<std::vector<float>>{ramp(kFrames, -0.2f)};
    expect_equal(run_legacy(g, kFrames, second, 1), run_routed(exec, routing, kFrames, second, 1));
}

// A Custom node's DECLARED intrinsic latency must reach the routed plan's PDC
// pass, not just the legacy walk's.
//
// The legacy walk reads `CompiledGraph::custom_latency_samples` directly, while
// the routed plan learns it only through the `custom_latency_for` binder that
// SignalGraph installs when it builds its routing snapshot. Drop that one binder
// and nothing fails to compile and nothing crashes: every call site guards on
// `if (custom_latency_for)`, so the routed plan simply believes every custom
// node is zero-latency and quietly stops compensating for it.
//
// The topology makes that difference audible. One branch is a custom node that
// declares 8 samples of latency but passes its input through unchanged; the
// other is a plain gain. PDC exists to align them, so it must delay the gain
// branch by the declared 8. A routed plan that never learned the declaration
// sums an undelayed gain branch against the custom branch and diverges from the
// walk immediately.
TEST_CASE("Routed PDC compensates a Custom node's declared latency like the walk does",
          "[host][graph][executor][routing][parity][pdc]") {
    constexpr int kDeclaredLatency = 8;

    const auto build = [](SignalGraph& g, bool route_executor) {
        pulp::host::CustomNodeType type;
        type.type_id = "pulp.test.declared-latency";
        type.version = 1;
        type.num_input_ports = 1;
        type.num_output_ports = 1;
        type.default_name = "Lookahead";
        // Passes audio through untouched. The point is the DECLARATION below:
        // PDC aligns on what a node claims, so a pass-through that claims
        // latency is exactly what isolates the declaration's effect.
        type.process = [](pulp::audio::BufferView<float>& out,
                          const pulp::audio::BufferView<const float>& in, int n) {
            for (int ch = 0; ch < out.num_channels() && ch < in.num_channels(); ++ch)
                for (int i = 0; i < n; ++i) out.channel(ch)[i] = in.channel(ch)[i];
        };
        type.latency_samples = [](double) { return kDeclaredLatency; };
        REQUIRE(g.register_custom_node_type(type));

        const auto in = g.add_input_node(1, "In");
        const auto lookahead = g.add_custom_node("pulp.test.declared-latency", "Lookahead");
        const auto dry = g.add_gain_node("Dry");
        const auto out = g.add_output_node(1, "Out");
        REQUIRE(lookahead != 0);
        REQUIRE(g.connect(in, 0, lookahead, 0));
        REQUIRE(g.connect(in, 0, dry, 0));
        REQUIRE(g.connect(lookahead, 0, out, 0));
        REQUIRE(g.connect(dry, 0, out, 0));
        REQUIRE(g.set_node_gain(dry, 0.5f));

        g.set_canonical_executor_routing_enabled(route_executor);
        g.set_parallel_routing_enabled(false);
        g.set_anticipation_enabled(false);
        REQUIRE(g.prepare(kSr, kFrames));
    };

    SignalGraph legacy, routed;
    build(legacy, /*route_executor=*/false);
    build(routed, /*route_executor=*/true);

    // The declaration reached the compiled graph at all -- otherwise the
    // comparison below would be two identically-uncompensated paths agreeing
    // for the wrong reason.
    REQUIRE(legacy.latency_samples() == kDeclaredLatency);

    for (int blk = 0; blk < 4; ++blk) {
        CAPTURE(blk);
        const auto x = ramp(kFrames, 0.4f + 0.1f * static_cast<float>(blk));
        std::vector<float> li = x, ri = x, lo(kFrames, 0.0f), ro(kFrames, 0.0f);
        std::array<const float*, 1> lic{li.data()}, ric{ri.data()};
        std::array<float*, 1> loc{lo.data()}, roc{ro.data()};
        pulp::audio::BufferView<const float> liv(lic.data(), 1, kFrames),
            riv(ric.data(), 1, kFrames);
        pulp::audio::BufferView<float> lov(loc.data(), 1, kFrames), rov(roc.data(), 1, kFrames);
        legacy.process(lov, liv, kFrames);
        routed.process(rov, riv, kFrames);
        for (int i = 0; i < kFrames; ++i)
            REQUIRE(lo[static_cast<std::size_t>(i)] == ro[static_cast<std::size_t>(i)]);
    }
}

// ── Event-aware custom nodes ──────────────────────────────────────────
namespace {

// An event-aware custom node. Its instance derives a gain from the MIDI it has
// seen and keeps it across blocks, so a render that missed the event handoff,
// ran it twice, or resolved a different callback than the reference walk
// diverges audibly rather than silently.
struct CustomMidiGate {
    float gain = 0.25f;
    int note_ons = 0;
};

pulp::host::CustomNodeType make_midi_gate_type() {
    pulp::host::CustomNodeType t;
    t.type_id = "pulp.test.midi_gate";
    t.version = 1;
    t.num_input_ports = 1;
    t.num_output_ports = 1;
    t.default_name = "MidiGate";
    t.create = []() -> void* { return new CustomMidiGate(); };
    t.destroy = [](void* p) { delete static_cast<CustomMidiGate*>(p); };
    t.reset = [](void* p) { *static_cast<CustomMidiGate*>(p) = CustomMidiGate{}; };
    t.process_instance_events =
        [](void* p, pulp::audio::BufferView<float>& out,
           const pulp::audio::BufferView<const float>& in, int n,
           const pulp::host::CustomNodeEventBlock& events) {
            auto* s = static_cast<CustomMidiGate*>(p);
            // A null `in` is the audio-only case and means exactly the same as an
            // empty buffer; the two paths legitimately differ on which they hand
            // over, so a conforming callback cannot distinguish them.
            if (events.in != nullptr) {
                for (const auto& ev : *events.in) {
                    if (!ev.is_note_on()) continue;
                    ++s->note_ons;
                    s->gain = 0.25f + 0.001f * static_cast<float>(ev.data()[1]) +
                              0.01f * static_cast<float>(s->note_ons);
                }
            }
            for (int i = 0; i < n; ++i)
                out.channel_ptr(0)[i] = in.channel_ptr(0)[i] * s->gain;
        };
    return t;
}

}  // namespace

namespace {

// A STATELESS event-aware node. It resolves through a different branch than the
// stateful one (the type's callback is stored directly rather than wrapped in a
// lambda holding an instance), so the stateful fixture above does not reach it.
// Gain comes from the block's own events only, since there is nowhere to carry
// state.
pulp::host::CustomNodeType make_stateless_midi_gate_type() {
    pulp::host::CustomNodeType t;
    t.type_id = "pulp.test.midi_gate_stateless";
    t.version = 1;
    t.num_input_ports = 1;
    t.num_output_ports = 1;
    t.default_name = "MidiGateStateless";
    t.process_events = [](pulp::audio::BufferView<float>& out,
                          const pulp::audio::BufferView<const float>& in, int n,
                          const pulp::host::CustomNodeEventBlock& events) {
        float gain = 0.25f;
        if (events.in != nullptr) {
            for (const auto& ev : *events.in) {
                if (!ev.is_note_on()) continue;
                gain = 0.25f + 0.005f * static_cast<float>(ev.data()[1]);
            }
        }
        for (int i = 0; i < n; ++i)
            out.channel_ptr(0)[i] = in.channel_ptr(0)[i] * gain;
    };
    return t;
}

}  // namespace

TEST_CASE("Translated routing matches SignalGraph: stateless event-aware custom node parity",
          "[host][graph][executor][routing][parity][custom][midi]") {
    struct Ids { pulp::host::NodeId mi; };
    auto build = [](SignalGraph& g, bool route_executor, bool wire_midi_in) {
        REQUIRE(g.register_custom_node_type(make_stateless_midi_gate_type()));
        const auto in = g.add_input_node(1, "In");
        const auto node = g.add_custom_node("pulp.test.midi_gate_stateless", "MidiGateStateless");
        const auto out = g.add_output_node(1, "Out");
        const auto mi = g.add_midi_input_node("MIDI In");
        REQUIRE(node != 0);
        REQUIRE(g.connect(in, 0, node, 0));
        REQUIRE(g.connect(node, 0, out, 0));
        if (wire_midi_in) REQUIRE(g.connect_midi(mi, node));
        g.set_canonical_executor_routing_enabled(route_executor);
        REQUIRE(g.prepare(kSr, kFrames));
        return Ids{mi};
    };

    SignalGraph walk, routed, unwired;
    const auto wids = build(walk, /*route_executor=*/false, /*wire_midi_in=*/true);
    const auto rids = build(routed, /*route_executor=*/true, /*wire_midi_in=*/true);
    build(unwired, /*route_executor=*/true, /*wire_midi_in=*/false);
    REQUIRE(routed.routed_execution_status(kFrames).routed_path_ready());
    routed.acquire_routed_only_execution();
    unwired.acquire_routed_only_execution();

    bool control_diverged = false;
    for (int blk = 0; blk < 4; ++blk) {
        CAPTURE(blk);
        const auto inj = make_injected_midi(blk);
        REQUIRE(walk.inject_midi(wids.mi, inj));
        REQUIRE(routed.inject_midi(rids.mi, inj));
        const auto x = ramp(kFrames, 0.4f + 0.1f * static_cast<float>(blk));
        const std::vector<std::vector<float>> input{x};
        const auto ran = run_graph_process(routed, kFrames, input, 1);
        expect_equal(run_graph_process(walk, kFrames, input, 1), ran);
        if (run_graph_process(unwired, kFrames, input, 1) != ran) control_diverged = true;
    }
    REQUIRE(control_diverged);
    REQUIRE(routed.routed_only_execution_failures() == 0);
    REQUIRE(unwired.routed_only_execution_failures() == 0);
    routed.release_routed_only_execution();
    unwired.release_routed_only_execution();
}

TEST_CASE("Translated routing matches SignalGraph: event-aware custom node parity",
          "[host][graph][executor][routing][parity][custom][midi]") {
    // The routed executor and the reference walk must agree sample-for-sample and
    // event-for-event for a Custom node that READS MIDI. The node is also wired as
    // a MIDI source so the empty-output and incompleteness-propagation paths are
    // compared too, not just the input handoff.
    struct Ids { pulp::host::NodeId mi, mo; };
    auto build = [](SignalGraph& g, bool route_executor, bool wire_midi_in) {
        REQUIRE(g.register_custom_node_type(make_midi_gate_type()));
        const auto in = g.add_input_node(1, "In");
        const auto node = g.add_custom_node("pulp.test.midi_gate", "MidiGate");
        const auto out = g.add_output_node(1, "Out");
        const auto mi = g.add_midi_input_node("MIDI In");
        const auto mo = g.add_midi_output_node("MIDI Out");
        REQUIRE(node != 0);
        REQUIRE(g.connect(in, 0, node, 0));
        REQUIRE(g.connect(node, 0, out, 0));
        if (wire_midi_in) REQUIRE(g.connect_midi(mi, node));
        REQUIRE(g.connect_midi(node, mo));
        g.set_canonical_executor_routing_enabled(route_executor);
        REQUIRE(g.prepare(kSr, kFrames));
        return Ids{mi, mo};
    };

    SignalGraph walk, routed;
    const auto wids = build(walk, /*route_executor=*/false, /*wire_midi_in=*/true);
    const auto rids = build(routed, /*route_executor=*/true, /*wire_midi_in=*/true);
    REQUIRE(signal_graph_executor_eligible(routed));
    // Topology eligibility does NOT prove the live snapshot routed. Without this,
    // a fallback to the walk turns the whole comparison into the walk being
    // compared against itself, which passes while proving nothing.
    SignalGraph unwired;
    build(unwired, /*route_executor=*/true, /*wire_midi_in=*/false);
    const auto rstatus = routed.routed_execution_status(kFrames);
    CAPTURE(rstatus.prepared, rstatus.serial_selected, rstatus.serial_snapshot_valid,
            rstatus.serial_pool_fits, rstatus.parallel_selected,
            rstatus.parallel_snapshot_valid, rstatus.parallel_pool_fits);
    REQUIRE(rstatus.routed_path_ready());
    // routed_path_ready() still permits the reference walk. Forbid it outright on
    // the routed graphs so any fallback is COUNTED rather than silently compared
    // against itself.
    routed.acquire_routed_only_execution();
    unwired.acquire_routed_only_execution();

    // The control for this test: the SAME graph with the inbound MIDI edge
    // removed. Its audio must differ, which is what proves the parity above is
    // comparing a node that actually received events rather than two identically
    // event-starved renders.

    bool control_diverged = false;
    for (int blk = 0; blk < 4; ++blk) {
        CAPTURE(blk);
        const auto inj = make_injected_midi(blk);
        REQUIRE(walk.inject_midi(wids.mi, inj));
        REQUIRE(routed.inject_midi(rids.mi, inj));

        const auto x = ramp(kFrames, 0.4f + 0.1f * static_cast<float>(blk));
        const std::vector<std::vector<float>> input{x};
        // run_graph_process, NOT run_legacy: run_legacy forces routing OFF on the
        // graph it is given, which would compare the reference walk against
        // itself. Each graph's path comes from its own build() flag.
        const auto walked = run_graph_process(walk, kFrames, input, 1);
        const auto ran = run_graph_process(routed, kFrames, input, 1);
        expect_equal(walked, ran);
        expect_midi_equal(extract_collected(walk, wids.mo),
                          extract_collected(routed, rids.mo));

        const auto starved = run_graph_process(unwired, kFrames, input, 1);
        if (starved != ran) control_diverged = true;
    }
    // Not per-block: the first block's gain could coincide. Over four blocks with
    // accumulating state, an event-consuming node cannot match a starved one.
    REQUIRE(control_diverged);
    // If either routed graph had fallen back to the walk, every comparison above
    // would have been the walk against itself.
    REQUIRE(routed.routed_only_execution_failures() == 0);
    REQUIRE(unwired.routed_only_execution_failures() == 0);
    routed.release_routed_only_execution();
    unwired.release_routed_only_execution();
}

// ── Event-aware custom nodes that EMIT ────────────────────────────────
namespace {

// A snapshot of one SysEx message (payload bytes + offset), for bit-exact
// comparison. collect_midi() above covers only short messages, so a sysex
// regression would be invisible to it — and the caller's clear_sysex() is one of
// the two clears a Custom node's emission depends on.
struct SysexKey {
    std::vector<std::uint8_t> data;
    int32_t offset = 0;
    bool operator==(const SysexKey& o) const { return data == o.data && offset == o.offset; }
};

std::vector<SysexKey> collect_sysex(const pulp::midi::MidiBuffer& buf) {
    std::vector<SysexKey> out;
    for (const auto& sx : buf.sysex()) {
        SysexKey k;
        k.data.assign(sx.data.begin(), sx.data.end());
        k.offset = sx.sample_offset;
        out.push_back(k);
    }
    return out;
}

// Drain a MidiOutput node's mailbox into both comparable forms at once, so a
// caller cannot accidentally compare short messages while ignoring sysex. The
// bool is extract_midi()'s own completeness verdict, which is how the host
// surfaces an upstream drop.
struct CollectedEgress {
    std::vector<MidiEvtKey> events;
    std::vector<SysexKey> sysex;
    bool complete = false;
    bool empty() const { return events.empty() && sysex.empty(); }
};

CollectedEgress drain_egress(SignalGraph& g, pulp::host::NodeId out_node) {
    pulp::midi::MidiBuffer buf;
    buf.reserve(4096, 128, 4096);
    CollectedEgress out;
    out.complete = g.extract_midi(out_node, buf);
    out.events = collect_midi(buf);
    out.sysex = collect_sysex(buf);
    return out;
}

void expect_egress_equal(const CollectedEgress& a, const CollectedEgress& b) {
    REQUIRE(a.complete == b.complete);
    expect_midi_equal(a.events, b.events);
    REQUIRE(a.sysex.size() == b.sysex.size());
    for (std::size_t i = 0; i < a.sysex.size(); ++i) REQUIRE(a.sysex[i] == b.sysex[i]);
}

// An event-aware custom node that EMITS. It is stateful so that a path which
// ran it a different number of times, or resolved a different callback, drifts
// rather than coinciding: the emitted CC and the sysex payload both carry the
// per-instance block counter, and the audio gain carries the cumulative note
// count.
struct CustomMidiEmitter {
    int blocks = 0;
    int note_ons = 0;
};

pulp::host::CustomNodeType make_midi_emitter_type() {
    pulp::host::CustomNodeType t;
    t.type_id = "pulp.test.midi_emitter";
    t.version = 1;
    t.num_input_ports = 1;
    t.num_output_ports = 1;
    t.default_name = "MidiEmitter";
    t.create = []() -> void* { return new CustomMidiEmitter(); };
    t.destroy = [](void* p) { delete static_cast<CustomMidiEmitter*>(p); };
    t.reset = [](void* p) { *static_cast<CustomMidiEmitter*>(p) = CustomMidiEmitter{}; };
    t.process_instance_events =
        [](void* p, pulp::audio::BufferView<float>& out,
           const pulp::audio::BufferView<const float>& in, int n,
           const pulp::host::CustomNodeEventBlock& events) {
            auto* s = static_cast<CustomMidiEmitter*>(p);
            const int block = s->blocks++;
            if (events.in != nullptr) {
                for (const auto& ev : *events.in) {
                    if (ev.is_note_on()) ++s->note_ons;
                }
            }
            // `out` is nullable on the same terms as `in`: this graph carries
            // MIDI so both paths hand one over, but the null-check is the
            // contract every conforming callback owes.
            if (events.out != nullptr) {
                if (events.in != nullptr) {
                    for (const auto& ev : *events.in) {
                        if (!ev.is_note_on()) continue;
                        auto echo = pulp::midi::MidiEvent::note_on(
                            1, static_cast<std::uint8_t>((ev.data()[1] + 5) & 0x7F), 64);
                        echo.sample_offset = ev.sample_offset + 1;
                        events.out->add(echo);
                    }
                }
                auto tick = pulp::midi::MidiEvent::cc(
                    2, 11, static_cast<std::uint8_t>((block * 7 + s->note_ons) & 0x7F));
                tick.sample_offset = 3;
                events.out->add(tick);
                // One SysEx per block so clear_sysex() is on the proof path too.
                const std::array<std::uint8_t, 5> payload{
                    0xF0, 0x7D, static_cast<std::uint8_t>(block & 0x7F),
                    static_cast<std::uint8_t>(s->note_ons & 0x7F), 0xF7};
                events.out->add_sysex_copy(payload.data(), payload.size(), 5, 0.0);
            }
            const float gain = 0.25f + 0.01f * static_cast<float>(s->note_ons);
            for (int i = 0; i < n; ++i) out.channel_ptr(0)[i] = in.channel_ptr(0)[i] * gain;
        };
    return t;
}

// A node that floods its output past the per-node realtime event capacity
// (1024 on both paths). Appends are dropped rather than growing the buffer, and
// both paths must report the SAME truncation and the same incompleteness.
constexpr int kEmitFlood = 2000;

pulp::host::CustomNodeType make_midi_flood_type() {
    pulp::host::CustomNodeType t;
    t.type_id = "pulp.test.midi_flood";
    t.version = 1;
    t.num_input_ports = 1;
    t.num_output_ports = 1;
    t.default_name = "MidiFlood";
    t.process_events = [](pulp::audio::BufferView<float>& out,
                          const pulp::audio::BufferView<const float>& in, int n,
                          const pulp::host::CustomNodeEventBlock& events) {
        if (events.out != nullptr) {
            for (int i = 0; i < kEmitFlood; ++i) {
                auto ev = pulp::midi::MidiEvent::note_on(
                    0, static_cast<std::uint8_t>(i & 0x7F), 100);
                ev.sample_offset = i & 0x1F;
                events.out->add(ev);
            }
        }
        for (int i = 0; i < n; ++i) out.channel_ptr(0)[i] = in.channel_ptr(0)[i];
    };
    return t;
}

// Emits on its FIRST block only. The second block's egress must be empty on
// both paths, which is only true if the caller's clear actually runs — without
// it the node's out buffer still holds block 1's events and the downstream
// gather re-collects them.
pulp::host::CustomNodeType make_first_block_only_emitter_type() {
    pulp::host::CustomNodeType t;
    t.type_id = "pulp.test.midi_emit_once";
    t.version = 1;
    t.num_input_ports = 1;
    t.num_output_ports = 1;
    t.default_name = "MidiEmitOnce";
    t.create = []() -> void* { return new CustomMidiEmitter(); };
    t.destroy = [](void* p) { delete static_cast<CustomMidiEmitter*>(p); };
    t.reset = [](void* p) { *static_cast<CustomMidiEmitter*>(p) = CustomMidiEmitter{}; };
    t.process_instance_events =
        [](void* p, pulp::audio::BufferView<float>& out,
           const pulp::audio::BufferView<const float>& in, int n,
           const pulp::host::CustomNodeEventBlock& events) {
            auto* s = static_cast<CustomMidiEmitter*>(p);
            if (s->blocks++ == 0 && events.out != nullptr) {
                events.out->add(pulp::midi::MidiEvent::note_on(0, 72, 100));
                const std::array<std::uint8_t, 4> payload{0xF0, 0x7D, 0x11, 0xF7};
                events.out->add_sysex_copy(payload.data(), payload.size(), 0, 0.0);
            }
            for (int i = 0; i < n; ++i) out.channel_ptr(0)[i] = in.channel_ptr(0)[i];
        };
    return t;
}

}  // namespace

TEST_CASE("Translated routing matches SignalGraph: emitting custom node parity",
          "[host][graph][executor][routing][parity][custom][midi]") {
    // A Custom node that WRITES its event block's `out`. The routed executor and
    // the reference walk must agree on the emitted short messages, the emitted
    // SysEx, and the audio, block for block.
    struct Ids { pulp::host::NodeId mi, mo; };
    auto build = [](SignalGraph& g, bool route_executor, bool wire_midi_out) {
        REQUIRE(g.register_custom_node_type(make_midi_emitter_type()));
        const auto in = g.add_input_node(1, "In");
        const auto node = g.add_custom_node("pulp.test.midi_emitter", "MidiEmitter");
        const auto out = g.add_output_node(1, "Out");
        const auto mi = g.add_midi_input_node("MIDI In");
        const auto mo = g.add_midi_output_node("MIDI Out");
        REQUIRE(node != 0);
        REQUIRE(g.connect(in, 0, node, 0));
        REQUIRE(g.connect(node, 0, out, 0));
        REQUIRE(g.connect_midi(mi, node));
        // The control drops the node's OUTBOUND edge, so its emission reaches
        // nothing: the sink must then stay empty while the wired graphs do not.
        if (wire_midi_out) REQUIRE(g.connect_midi(node, mo));
        g.set_canonical_executor_routing_enabled(route_executor);
        REQUIRE(g.prepare(kSr, kFrames));
        return Ids{mi, mo};
    };

    SignalGraph walk, routed, unwired;
    const auto wids = build(walk, /*route_executor=*/false, /*wire_midi_out=*/true);
    const auto rids = build(routed, /*route_executor=*/true, /*wire_midi_out=*/true);
    const auto uids = build(unwired, /*route_executor=*/true, /*wire_midi_out=*/false);
    const auto rstatus = routed.routed_execution_status(kFrames);
    CAPTURE(rstatus.prepared, rstatus.serial_selected, rstatus.serial_snapshot_valid,
            rstatus.serial_pool_fits);
    REQUIRE(rstatus.routed_path_ready());
    // routed_path_ready() still PERMITS the walk; forbid it so a fallback is
    // counted rather than silently compared against itself.
    routed.acquire_routed_only_execution();
    unwired.acquire_routed_only_execution();

    bool saw_emission = false;
    for (int blk = 0; blk < 4; ++blk) {
        CAPTURE(blk);
        const auto inj = make_injected_midi(blk);
        REQUIRE(walk.inject_midi(wids.mi, inj));
        REQUIRE(routed.inject_midi(rids.mi, inj));
        REQUIRE(unwired.inject_midi(uids.mi, inj));

        const auto x = ramp(kFrames, 0.4f + 0.1f * static_cast<float>(blk));
        const std::vector<std::vector<float>> input{x};
        // run_graph_process, NOT run_legacy: run_legacy forces routing OFF on
        // whatever graph it is handed, which would compare the walk to itself.
        const auto walked = run_graph_process(walk, kFrames, input, 1);
        const auto ran = run_graph_process(routed, kFrames, input, 1);
        run_graph_process(unwired, kFrames, input, 1);
        expect_equal(walked, ran);

        const auto w_out = drain_egress(walk, wids.mo);
        const auto r_out = drain_egress(routed, rids.mo);
        expect_egress_equal(w_out, r_out);
        // The parity above would hold just as well between two silent paths.
        // These are the positive controls that make it mean something.
        // make_injected_midi carries exactly one note-on, so the node emits its
        // echo plus the per-block CC tick, and one SysEx.
        REQUIRE(r_out.events.size() == 2);
        REQUIRE(r_out.sysex.size() == 1);
        if (!r_out.empty()) saw_emission = true;
        // Control: the same node with no outbound MIDI edge reaches no sink.
        REQUIRE(drain_egress(unwired, uids.mo).empty());
    }
    REQUIRE(saw_emission);
    REQUIRE(routed.routed_only_execution_failures() == 0);
    REQUIRE(unwired.routed_only_execution_failures() == 0);
    routed.release_routed_only_execution();
    unwired.release_routed_only_execution();
}

TEST_CASE("Translated routing matches SignalGraph: emitting custom node overflow parity",
          "[host][graph][executor][routing][parity][custom][midi]") {
    // A Custom node emitting past the per-node realtime capacity must truncate
    // identically on both paths AND mark its own output incomplete identically,
    // which the downstream MidiOutput's egress reports as extract_midi() == false.
    struct Ids { pulp::host::NodeId mo; };
    auto build = [](SignalGraph& g, bool route_executor) {
        REQUIRE(g.register_custom_node_type(make_midi_flood_type()));
        const auto in = g.add_input_node(1, "In");
        const auto node = g.add_custom_node("pulp.test.midi_flood", "MidiFlood");
        const auto out = g.add_output_node(1, "Out");
        const auto mo = g.add_midi_output_node("MIDI Out");
        REQUIRE(node != 0);
        REQUIRE(g.connect(in, 0, node, 0));
        REQUIRE(g.connect(node, 0, out, 0));
        REQUIRE(g.connect_midi(node, mo));
        g.set_canonical_executor_routing_enabled(route_executor);
        REQUIRE(g.prepare(kSr, kFrames));
        return Ids{mo};
    };

    SignalGraph walk, routed;
    const auto wids = build(walk, /*route_executor=*/false);
    const auto rids = build(routed, /*route_executor=*/true);
    REQUIRE(routed.routed_execution_status(kFrames).routed_path_ready());
    routed.acquire_routed_only_execution();

    const auto x = ramp(kFrames, 0.5f);
    const std::vector<std::vector<float>> input{x};
    expect_equal(run_graph_process(walk, kFrames, input, 1),
                 run_graph_process(routed, kFrames, input, 1));

    const auto w_out = drain_egress(walk, wids.mo);
    const auto r_out = drain_egress(routed, rids.mo);
    expect_egress_equal(w_out, r_out);
    // Positive controls: the flood really DID overflow (otherwise "both report
    // complete" would agree for the wrong reason) and really was truncated.
    REQUIRE(r_out.complete == false);
    REQUIRE(r_out.events.size() < static_cast<std::size_t>(kEmitFlood));
    REQUIRE(!r_out.events.empty());

    REQUIRE(routed.routed_only_execution_failures() == 0);
    routed.release_routed_only_execution();
}

TEST_CASE("Translated routing matches SignalGraph: emitted events do not leak into a later block",
          "[host][graph][executor][routing][parity][custom][midi]") {
    // The node emits on block 1 and nothing on block 2. Block 2's egress must be
    // EMPTY on both paths: the out buffer persists for the block (downstream nodes
    // gather from it), so only the caller's clear before dispatch keeps block 1's
    // events from being re-collected on block 2.
    struct Ids { pulp::host::NodeId mo; };
    auto build = [](SignalGraph& g, bool route_executor) {
        REQUIRE(g.register_custom_node_type(make_first_block_only_emitter_type()));
        const auto in = g.add_input_node(1, "In");
        const auto node = g.add_custom_node("pulp.test.midi_emit_once", "MidiEmitOnce");
        const auto out = g.add_output_node(1, "Out");
        const auto mo = g.add_midi_output_node("MIDI Out");
        REQUIRE(node != 0);
        REQUIRE(g.connect(in, 0, node, 0));
        REQUIRE(g.connect(node, 0, out, 0));
        REQUIRE(g.connect_midi(node, mo));
        g.set_canonical_executor_routing_enabled(route_executor);
        REQUIRE(g.prepare(kSr, kFrames));
        return Ids{mo};
    };

    SignalGraph walk, routed;
    const auto wids = build(walk, /*route_executor=*/false);
    const auto rids = build(routed, /*route_executor=*/true);
    REQUIRE(routed.routed_execution_status(kFrames).routed_path_ready());
    routed.acquire_routed_only_execution();

    const auto x = ramp(kFrames, 0.6f);
    const std::vector<std::vector<float>> input{x};

    run_graph_process(walk, kFrames, input, 1);
    run_graph_process(routed, kFrames, input, 1);
    const auto w_first = drain_egress(walk, wids.mo);
    const auto r_first = drain_egress(routed, rids.mo);
    expect_egress_equal(w_first, r_first);
    // The control for the negative below: block 1 MUST be non-empty, or "block 2
    // is empty" would hold on a node that never emitted anything at all.
    REQUIRE(r_first.events.size() == 1);
    REQUIRE(r_first.sysex.size() == 1);

    run_graph_process(walk, kFrames, input, 1);
    run_graph_process(routed, kFrames, input, 1);
    const auto w_second = drain_egress(walk, wids.mo);
    const auto r_second = drain_egress(routed, rids.mo);
    expect_egress_equal(w_second, r_second);
    REQUIRE(r_second.empty());
    REQUIRE(w_second.empty());

    REQUIRE(routed.routed_only_execution_failures() == 0);
    routed.release_routed_only_execution();
}

TEST_CASE("Translated routing binder resolves an emitting event-aware custom node",
          "[host][graph][executor][routing][parity][custom][midi]") {
    // build_signal_graph_executor_routing() is this harness's translation entry
    // point and has no production caller: SignalGraph builds its own snapshot
    // through the same build_executor_snapshot() with its own compile-time
    // binders. Its `.custom_event_for` binder is therefore reachable only from
    // here, and dropping it fails OPEN — every event-aware Custom node would bind
    // an empty callback and route as pass-through-or-zero, silently event-less.
    // So drive the translated snapshot directly, with the MIDI mailbox bridge the
    // host performs around process_routed(), and compare against the walk.
    SignalGraph walk, translated;
    pulp::host::NodeId wmi = 0, wmo = 0, tmi = 0, tmo = 0;
    auto build = [](SignalGraph& g, bool route_executor, pulp::host::NodeId& mi_out,
                    pulp::host::NodeId& mo_out) {
        REQUIRE(g.register_custom_node_type(make_midi_emitter_type()));
        const auto in = g.add_input_node(1, "In");
        const auto node = g.add_custom_node("pulp.test.midi_emitter", "MidiEmitter");
        const auto out = g.add_output_node(1, "Out");
        const auto mi = g.add_midi_input_node("MIDI In");
        const auto mo = g.add_midi_output_node("MIDI Out");
        REQUIRE(node != 0);
        REQUIRE(g.connect(in, 0, node, 0));
        REQUIRE(g.connect(node, 0, out, 0));
        REQUIRE(g.connect_midi(mi, node));
        REQUIRE(g.connect_midi(node, mo));
        g.set_canonical_executor_routing_enabled(route_executor);
        REQUIRE(g.prepare(kSr, kFrames));
        mi_out = mi;
        mo_out = mo;
    };
    build(walk, /*route_executor=*/false, wmi, wmo);
    build(translated, /*route_executor=*/true, tmi, tmo);

    SignalGraphExecutorRouting routing;
    REQUIRE(build_signal_graph_executor_routing(translated, routing));
    REQUIRE(routing.valid);

    // Dense plan indices for the MIDI system nodes: the host bridges its
    // mailboxes by writing a MidiInput node's `out` and draining a MidiOutput
    // node's `in` around the call, so the test must do the same.
    const auto plan_index = [&](pulp::host::NodeId id) {
        const auto& nodes = routing.snapshot.plan().nodes;
        for (std::uint32_t i = 0; i < nodes.size(); ++i)
            if (nodes[i].id == id) return i;
        FAIL("node " << id << " missing from the translated plan");
        return std::uint32_t{0};
    };
    const std::uint32_t mi_index = plan_index(tmi);
    const std::uint32_t mo_index = plan_index(tmo);

    pulp::format::GraphRuntimeMidiScratch midi;
    REQUIRE(midi.reset(routing.snapshot.node_count()));
    REQUIRE(midi.fits(routing.snapshot.node_count()));
    pulp::format::GraphRuntimeExecutor exec;

    bool saw_emission = false;
    for (int blk = 0; blk < 4; ++blk) {
        CAPTURE(blk);
        const auto inj = make_injected_midi(blk);
        REQUIRE(walk.inject_midi(wmi, inj));

        // Ingress bridge: the same events, written straight into the MidiInput
        // node's output buffer.
        auto* mi_buf = midi.out(mi_index);
        REQUIRE(mi_buf != nullptr);
        pulp::midi::clear_midi_block(*mi_buf);
        midi.set_out_incomplete(mi_index, !pulp::midi::copy_midi_block(inj, *mi_buf));

        const auto x = ramp(kFrames, 0.4f + 0.1f * static_cast<float>(blk));
        const std::vector<std::vector<float>> input{x};
        const auto walked = run_graph_process(walk, kFrames, input, 1);

        std::vector<std::vector<float>> ins = input;
        std::vector<std::vector<float>> outs(
            1, std::vector<float>(static_cast<std::size_t>(kFrames), 0.0f));
        std::vector<const float*> in_ptrs{ins[0].data()};
        std::vector<float*> out_ptrs{outs[0].data()};
        pulp::audio::BufferView<const float> in_view(in_ptrs.data(), 1, kFrames);
        pulp::audio::BufferView<float> out_view(out_ptrs.data(), 1, kFrames);
        pulp::format::BusBufferSet buses;
        REQUIRE(buses.add_input("main", in_view, pulp::format::BusRole::Main));
        REQUIRE(buses.add_output("main", out_view, pulp::format::BusRole::Main));
        pulp::format::ProcessBlock block;
        block.sample_rate = kSr;
        block.frame_count = static_cast<std::uint32_t>(kFrames);
        block.buses = &buses;
        REQUIRE(block.validate());
        REQUIRE(exec.process_routed(block, routing.snapshot, routing.pool, &midi).ok());

        expect_equal(walked, outs);

        // Egress bridge: drain the MidiOutput node's gathered input.
        const auto* mo_buf = midi.in(mo_index);
        REQUIRE(mo_buf != nullptr);
        const auto w_out = drain_egress(walk, wmo);
        CollectedEgress t_out;
        t_out.events = collect_midi(*mo_buf);
        t_out.sysex = collect_sysex(*mo_buf);
        t_out.complete = !midi.in_incomplete(mo_index);
        expect_egress_equal(w_out, t_out);
        // Positive control: a dropped `.custom_event_for` binder leaves the node
        // routing as pass-through-or-zero, which emits nothing at all.
        REQUIRE(t_out.events.size() == 2);
        REQUIRE(t_out.sysex.size() == 1);
        if (!t_out.empty()) saw_emission = true;
    }
    REQUIRE(saw_emission);
}

TEST_CASE("SignalGraph named audio edge probe observes its source without changing audio",
          "[signal-graph][edge-probe]") {
    using Status = SignalGraph::EdgeProbeStatus;
    SignalGraph graph;
    const auto input = graph.add_input_node(1, "input");
    const auto gain = graph.add_gain_node("observed");
    const auto downstream = graph.add_gain_node("downstream");
    const auto output = graph.add_output_node(1, "output");
    REQUIRE(graph.connect(input, 0, gain, 0));
    REQUIRE(graph.connect(gain, 0, downstream, 0));
    REQUIRE(graph.connect(downstream, 0, output, 0));
    graph.set_node_gain(gain, 0.5f);
    graph.set_node_gain(downstream, 0.25f);
    const auto source = graph.node(gain)->out("audio");
    const auto destination = graph.node(downstream)->in("audio");
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::Unprepared);
    REQUIRE(graph.prepare(48000, 64));
    std::array<float, 64> in, out;
    in.fill(0.5f);
    const float* ip = in.data();
    float* op = out.data();
    pulp::audio::BufferView<const float> iv(&ip, 1, 64);
    pulp::audio::BufferView<float> ov(&op, 1, 64);
    graph.process(ov, iv, 64);
    const auto baseline = out;
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::Attached);
    const auto identity = graph.audio_edge_probe_identity();
    REQUIRE(identity.connection != 0);
    REQUIRE(identity.source == gain);
    REQUIRE(identity.destination == downstream);
    REQUIRE(identity.authoring.graph_identity == graph.authoring_receipt().graph_identity);
    {
        pulp::test::RtAllocationProbe allocation;
        graph.process(ov, iv, 64);
        REQUIRE_FALSE(allocation.saw_allocation());
    }
    REQUIRE(out == baseline);
    pulp::graph::GraphRuntimeProbeSample sample;
    REQUIRE(graph.read_audio_edge_probe(sample));
    REQUIRE(sample.sequence == 0);
    REQUIRE(sample.timestamp_samples == 0);
    REQUIRE(sample.frames == 64);
    REQUIRE(sample.peak == 0.25f);
    REQUIRE(sample.rms == 0.25f);
    // Distinguish the selected source from graph output and a wrong source.
    REQUIRE(sample.peak != out[0]);
    REQUIRE(sample.peak != in[0]);
    REQUIRE_FALSE(graph.read_audio_edge_probe(sample));
    for (int block = 0; block < 258; ++block)
        graph.process(ov, iv, 64);
    REQUIRE(graph.audio_edge_probe_dropped() == 2);
    REQUIRE(graph.read_audio_edge_probe(sample));
    REQUIRE(sample.sequence == 1);
    REQUIRE(sample.timestamp_samples == 64);
    for (int i = 0; i < 255; ++i)
        REQUIRE(graph.read_audio_edge_probe(sample));
    REQUIRE_FALSE(graph.read_audio_edge_probe(sample));
    pulp::audio::BufferView<const float> short_iv(&ip, 1, 32);
    pulp::audio::BufferView<float> short_ov(&op, 1, 32);
    graph.process(short_ov, short_iv, 32);
    REQUIRE(graph.read_audio_edge_probe(sample));
    REQUIRE(sample.timestamp_samples == 259 * 64);
    REQUIRE(sample.frames == 32);
    graph.detach_audio_edge_probe();
    REQUIRE(graph.audio_edge_probe_status() == Status::Detached);
    graph.process(ov, iv, 64);
    REQUIRE_FALSE(graph.read_audio_edge_probe(sample));
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::Attached);
    REQUIRE(graph.audio_edge_probe_dropped() == 0);
    graph.process(ov, iv, 64);
    REQUIRE(graph.read_audio_edge_probe(sample));
    REQUIRE(sample.timestamp_samples == 0);
    REQUIRE(sample.sequence == 0);
    REQUIRE(graph.prepare(48000, 64));
    REQUIRE(graph.audio_edge_probe_status() == Status::Detached);
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::Attached);
    REQUIRE(graph.disconnect(gain, 0, downstream, 0));
    REQUIRE(graph.audio_edge_probe_status() == Status::Unprepared);
    REQUIRE_FALSE(graph.read_audio_edge_probe(sample));
    REQUIRE(graph.connect(gain, 0, downstream, 0));
    REQUIRE(graph.prepare(48000, 64));
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::Attached);
    REQUIRE(graph.audio_edge_probe_identity().connection != identity.connection);
}

TEST_CASE("G7 feedback probe observes retained input before current source capture",
          "[signal-graph][edge-probe][g7]") {
    using Status = SignalGraph::EdgeProbeStatus;
    for (const auto& partitions : {std::vector<int>{8, 8, 8, 8}, std::vector<int>{8, 3, 5, 1, 8}}) {
        SignalGraph graph;
        const auto input = graph.add_input_node(1);
        const auto gain = graph.add_gain_node();
        const auto output = graph.add_output_node(1);
        REQUIRE(graph.connect(input, 0, gain, 0));
        REQUIRE(graph.connect_feedback(gain, 0, gain, 0));
        REQUIRE(graph.connect(gain, 0, output, 0));
        graph.set_node_gain(gain, 0.5f);
        REQUIRE(graph.prepare(48000, 8));
        REQUIRE(graph.attach_audio_edge_probe(graph.node(gain)->out("audio"),
                                              graph.node(gain)->in("audio")) == Status::Attached);
        const auto identity = graph.audio_edge_probe_identity();
        std::array<float, 8> retained{};
        std::uint64_t timestamp = 0;
        std::uint64_t sequence = 0;
        for (const int frames : partitions) {
            std::vector<float> input_samples(static_cast<std::size_t>(frames));
            float peak = 0.0f;
            double squares = 0.0;
            for (int f = 0; f < frames; ++f) {
                input_samples[f] = static_cast<float>(timestamp + f + 1) * 0.03125f;
                peak = std::max(peak, std::abs(retained[f]));
                squares += static_cast<double>(retained[f]) * retained[f];
            }
            const auto rendered = run_graph_process(graph, frames, {input_samples}, 1);
            pulp::graph::GraphRuntimeProbeSample sample;
            REQUIRE(graph.read_audio_edge_probe(sample));
            REQUIRE(sample.kind == pulp::graph::GraphRuntimeProbeKind::Audio);
            REQUIRE(sample.sequence == sequence++);
            REQUIRE(sample.timestamp_samples == timestamp);
            REQUIRE(sample.frames == frames);
            REQUIRE(sample.peak == peak);
            REQUIRE(sample.rms == static_cast<float>(std::sqrt(squares / frames)));
            REQUIRE(graph.audio_edge_probe_identity().connection == identity.connection);
            for (int f = 0; f < frames; ++f) {
                const float expected = 0.5f * (input_samples[f] + retained[f]);
                REQUIRE(rendered[0][f] == expected);
                // Capture updates only this block's active prefix. The retained
                // max-block slot's tail is unchanged across short callbacks.
                retained[f] = expected;
            }
            REQUIRE_FALSE(graph.read_audio_edge_probe(sample));
            timestamp += frames;
        }
        graph.detach_audio_edge_probe();
        REQUIRE(graph.audio_edge_probe_status() == Status::Detached);
    }
}

TEST_CASE("G7 sidechain probe selects the source channel before destination mixing",
          "[signal-graph][edge-probe][g7]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(2);
    const auto plugin = graph.add_plugin_node(
        std::make_unique<DeterministicPlugin>(DeterministicPlugin::Mode::kSidechainMix, 0.5f, 2, 1),
        2, 1);
    const auto output = graph.add_output_node(1);
    REQUIRE(graph.connect(input, 0, plugin, 0));
    REQUIRE(graph.connect_sidechain(input, 1, plugin, 1));
    REQUIRE(graph.connect(plugin, 0, output, 0));
    REQUIRE(graph.prepare(48000, 8));
    REQUIRE(graph.attach_audio_edge_probe(graph.node(input)->out("out1"),
                                          graph.node(plugin)->in("in1")) ==
            SignalGraph::EdgeProbeStatus::Attached);
    const auto identity = graph.audio_edge_probe_identity();
    REQUIRE(identity.source_port == 1);
    REQUIRE(identity.destination_port == 1);
    std::uint64_t timestamp = 0;
    for (const int frames : {8, 3, 1, 7}) {
        std::vector<float> main(frames, 0.75f), side(frames);
        double squares = 0.0;
        float peak = 0.0f;
        for (int f = 0; f < frames; ++f) {
            side[f] = static_cast<float>(f + 1) * -0.0625f;
            squares += static_cast<double>(side[f]) * side[f];
            peak = std::max(peak, std::abs(side[f]));
        }
        const auto rendered = run_graph_process(graph, frames, {main, side}, 1);
        pulp::graph::GraphRuntimeProbeSample sample;
        REQUIRE(graph.read_audio_edge_probe(sample));
        REQUIRE(sample.timestamp_samples == timestamp);
        REQUIRE(sample.frames == frames);
        REQUIRE(sample.peak == peak);
        REQUIRE(sample.rms == static_cast<float>(std::sqrt(squares / frames)));
        for (int f = 0; f < frames; ++f)
            REQUIRE(rendered[0][f] == 0.5f * main[f] + side[f]);
        timestamp += frames;
    }
}

TEST_CASE("SignalGraph edge probe rejects unsupported identities and execution modes",
          "[signal-graph][edge-probe]") {
    using Status = SignalGraph::EdgeProbeStatus;
    SignalGraph graph;
    const auto input = graph.add_input_node(1);
    const auto gain = graph.add_gain_node();
    const auto output = graph.add_output_node(1);
    REQUIRE(graph.connect(input, 0, gain, 0));
    REQUIRE(graph.connect(gain, 0, output, 0));
    REQUIRE(graph.prepare(48000, 64));
    auto source = graph.node(gain)->out("audio");
    const auto destination = graph.node(output)->in("audio");
    auto missing = source;
    missing.name = "not-a-port";
    REQUIRE(graph.attach_audio_edge_probe(missing, destination) == Status::UnknownPort);
    missing = source;
    ++missing.index;
    REQUIRE(graph.attach_audio_edge_probe(missing, destination) == Status::UnknownPort);
    REQUIRE(graph.attach_audio_edge_probe(graph.node(input)->out("audio"), destination) ==
            Status::MissingEdge);
    for (const auto kind : {pulp::host::PortKind::Midi, pulp::host::PortKind::Event,
                            pulp::host::PortKind::Control, pulp::host::PortKind::Sidechain}) {
        missing = source;
        missing.kind = kind;
        REQUIRE(graph.attach_audio_edge_probe(missing, destination) == Status::UnsupportedKind);
    }
    // The levelized parallel walk observes the same point, so enabling it is
    // not a refusal; anticipation and a disabled routed executor are.
    graph.set_parallel_routing_enabled(true);
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::Attached);
    graph.detach_audio_edge_probe();
    graph.set_parallel_routing_enabled(false);
    graph.set_anticipation_enabled(true);
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::UnsupportedExecution);
    graph.set_anticipation_enabled(false);
    graph.set_canonical_executor_routing_enabled(false);
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::UnsupportedExecution);
    graph.set_canonical_executor_routing_enabled(true);
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::Attached);
    std::array<float, 64> in{}, out{};
    const float* ip = in.data();
    float* op = out.data();
    pulp::audio::BufferView<const float> iv(&ip, 1, 64);
    pulp::audio::BufferView<float> ov(&op, 1, 64);
    pulp::format::ProcessContext transport;
    transport.reset_requested = true;
    graph.process(ov, iv, 64, transport);
    REQUIRE(graph.audio_edge_probe_status() == Status::Detached);
    pulp::graph::GraphRuntimeProbeSample sample;
    REQUIRE_FALSE(graph.read_audio_edge_probe(sample));
    REQUIRE(graph.attach_audio_edge_probe(source, destination) == Status::Attached);
    graph.set_canonical_executor_routing_enabled(false);
    graph.process(ov, iv, 64);
    REQUIRE(graph.audio_edge_probe_status() == Status::Detached);
    REQUIRE_FALSE(graph.read_audio_edge_probe(sample));
}

TEST_CASE("SignalGraph edge probe has one concurrent reader and bounded loss accounting",
          "[signal-graph][edge-probe]") {
    SignalGraph graph;
    const auto input = graph.add_input_node(1);
    const auto output = graph.add_output_node(1);
    REQUIRE(graph.connect(input, 0, output, 0));
    REQUIRE(graph.prepare(48000, 32));
    REQUIRE(graph.attach_audio_edge_probe(graph.node(input)->out("audio"),
                                          graph.node(output)->in("audio")) ==
            SignalGraph::EdgeProbeStatus::Attached);
    constexpr std::uint64_t blocks = 2000;
    std::atomic<bool> done{false};
    std::atomic<bool> allocated{false};
    std::thread producer([&] {
        std::array<float, 32> in, out;
        in.fill(0.125f);
        const float* ip = in.data();
        float* op = out.data();
        pulp::audio::BufferView<const float> iv(&ip, 1, 32);
        pulp::audio::BufferView<float> ov(&op, 1, 32);
        pulp::test::RtAllocationProbe allocation;
        for (std::uint64_t block = 0; block < blocks; ++block)
            graph.process(ov, iv, 32);
        allocated.store(allocation.saw_allocation());
        done.store(true, std::memory_order_release);
    });
    std::uint64_t count = 0, last_timestamp = 0;
    bool valid = true;
    const auto consume = [&](const pulp::graph::GraphRuntimeProbeSample& sample) {
        valid = valid && sample.sequence == count && sample.rms == 0.125f && sample.frames == 32 &&
                sample.timestamp_samples % 32 == 0 &&
                (count == 0 || sample.timestamp_samples > last_timestamp);
        last_timestamp = sample.timestamp_samples;
        ++count;
    };
    pulp::graph::GraphRuntimeProbeSample sample;
    REQUIRE(pulp::test::pump_until([&] { return done.load(std::memory_order_acquire); },
                                   [&] {
                                       if (graph.read_audio_edge_probe(sample))
                                           consume(sample);
                                       else
                                           std::this_thread::yield();
                                   }));
    producer.join();
    while (graph.read_audio_edge_probe(sample))
        consume(sample);
    REQUIRE(valid);
    REQUIRE_FALSE(allocated.load());
    REQUIRE(count > 0);
    REQUIRE(count + graph.audio_edge_probe_dropped() == blocks);
}

TEST_CASE("SignalGraph edge probe selects feedback and preserves selection on MIDI refusal",
          "[signal-graph][edge-probe]") {
    using Status = SignalGraph::EdgeProbeStatus;
    SignalGraph graph;
    const auto gain = graph.add_gain_node();
    const auto output = graph.add_output_node(1);
    const auto midi_in = graph.add_midi_input_node();
    const auto midi_out = graph.add_midi_output_node();
    REQUIRE(graph.connect(gain, 0, output, 0));
    REQUIRE(graph.connect_feedback(gain, 0, gain, 0));
    REQUIRE(graph.connect_midi(midi_in, midi_out));
    REQUIRE(graph.prepare(48000, 64));
    REQUIRE(graph.attach_audio_edge_probe(graph.node(gain)->out("audio"),
                                          graph.node(gain)->in("audio")) == Status::Attached);
    REQUIRE(graph.attach_audio_edge_probe(graph.node(midi_in)->out("audio"),
                                          graph.node(midi_out)->in("audio")) ==
            Status::UnsupportedKind);
    REQUIRE(graph.attach_audio_edge_probe(graph.node(gain)->out("audio"),
                                          graph.node(output)->in("audio")) == Status::Attached);
    const auto identity = graph.audio_edge_probe_identity();
    REQUIRE(graph.attach_audio_edge_probe(graph.node(midi_in)->out("audio"),
                                          graph.node(midi_out)->in("audio")) ==
            Status::UnsupportedKind);
    REQUIRE(graph.audio_edge_probe_status() == Status::Attached);
    REQUIRE(graph.audio_edge_probe_identity().connection == identity.connection);
}

TEST_CASE("G5 evidence: existing Custom MIDI lane delivers a bounded same-block trace",
          "[host][graph][executor][custom][midi][g5-evidence]") {
    // Evidence only: the fixture supplies block-relative offsets. This does not
    // implement packet epochs, cursors, late refusal, or a transport scheduler.
    struct Trace {
        std::array<int, 16> times{};
        std::array<int, 16> notes{};
        std::size_t count = 0;
        int cursor = 0;
        int block_start = 0;
        int producer_calls = 0;
        int consumer_calls = 0;
        bool same_block = true;
        bool legal_offsets = true;
        bool bounded = false;
        std::size_t capacity = 0;
        std::size_t retained = 0;
        std::uint32_t drops = 0;
    };
    constexpr std::array<int, 7> times{0, 7, 7, 31, 32, 63, 95};
    constexpr std::array<int, 7> notes{60, 62, 61, 63, 64, 65, 66};
    auto run = [&](const std::vector<int>& partitions, bool connected, bool flood) {
        Trace trace;
        SignalGraph graph;
        pulp::host::CustomNodeType producer;
        producer.type_id = "pulp.test.g5_existing_producer";
        producer.version = 1;
        producer.num_input_ports = producer.num_output_ports = 1;
        producer.process_events = [&](pulp::audio::BufferView<float>& out,
                                      const pulp::audio::BufferView<const float>&, int n,
                                      const pulp::host::CustomNodeEventBlock& events) {
            trace.block_start = trace.cursor;
            ++trace.producer_calls;
            if (events.out != nullptr) {
                trace.bounded = events.out->realtime_capacity_limited();
                trace.capacity = events.out->event_capacity();
                if (flood) {
                    for (std::size_t i = 0; i < trace.capacity + 3; ++i)
                        events.out->add(pulp::midi::MidiEvent::note_on(
                            0, static_cast<std::uint8_t>(i % 128), 100));
                } else {
                    for (std::size_t i = 0; i < times.size(); ++i) {
                        if (times[i] < trace.cursor || times[i] >= trace.cursor + n)
                            continue;
                        auto event = pulp::midi::MidiEvent::note_on(0, notes[i], 100);
                        event.sample_offset = times[i] - trace.cursor;
                        events.out->add(event);
                    }
                }
                trace.retained = events.out->size();
                trace.drops = events.out->dropped_event_count();
            }
            trace.cursor += n;
            for (int i = 0; i < n; ++i)
                out.channel_ptr(0)[i] = 0.0f;
        };
        pulp::host::CustomNodeType consumer;
        consumer.type_id = "pulp.test.g5_existing_consumer";
        consumer.version = 1;
        consumer.num_input_ports = consumer.num_output_ports = 1;
        consumer.process_events = [&](pulp::audio::BufferView<float>& out,
                                      const pulp::audio::BufferView<const float>&, int n,
                                      const pulp::host::CustomNodeEventBlock& events) {
            ++trace.consumer_calls;
            trace.same_block &= trace.producer_calls == trace.consumer_calls;
            if (events.in != nullptr) {
                for (const auto& event : *events.in) {
                    trace.legal_offsets &= event.sample_offset >= 0 && event.sample_offset < n;
                    if (trace.count < trace.times.size()) {
                        trace.times[trace.count] = trace.block_start + event.sample_offset;
                        trace.notes[trace.count] = event.data()[1];
                    }
                    ++trace.count;
                    if (events.out != nullptr)
                        events.out->add(event);
                }
            }
            for (int i = 0; i < n; ++i)
                out.channel_ptr(0)[i] = 0.0f;
        };
        REQUIRE(graph.register_custom_node_type(producer));
        REQUIRE(graph.register_custom_node_type(consumer));
        const auto input = graph.add_input_node(1, "In");
        // Reverse creation order: the event edge must order these callbacks.
        const auto sink = graph.add_custom_node(consumer.type_id, "Consumer");
        const auto source = graph.add_custom_node(producer.type_id, "Producer");
        const auto output = graph.add_output_node(1, "Out");
        const auto midi_output = graph.add_midi_output_node("MIDI Out");
        REQUIRE(source != 0);
        REQUIRE(sink != 0);
        REQUIRE(graph.connect(input, 0, source, 0));
        REQUIRE(graph.connect(input, 0, sink, 0));
        REQUIRE(graph.connect(sink, 0, output, 0));
        if (connected)
            REQUIRE(graph.connect_midi(source, sink));
        REQUIRE(graph.connect_midi(sink, midi_output));
        graph.set_canonical_executor_routing_enabled(true);
        REQUIRE(graph.prepare(48000.0, 96));
        REQUIRE(graph.routed_execution_status(96).routed_path_ready());
        graph.acquire_routed_only_execution();
        for (const int n : partitions) {
            run_graph_process(graph, n, {std::vector<float>(n, 0.0f)}, 1);
            const auto egress = drain_egress(graph, midi_output);
            REQUIRE(egress.complete == !flood);
        }
        REQUIRE(graph.routed_only_execution_failures() == 0);
        graph.release_routed_only_execution();
        return trace;
    };
    for (const auto& partitions :
         std::vector<std::vector<int>>{{96}, {32, 32, 32}, {7, 25, 1, 31, 32}}) {
        const auto trace = run(partitions, true, false);
        REQUIRE(trace.count == times.size());
        REQUIRE(trace.same_block);
        REQUIRE(trace.legal_offsets);
        REQUIRE(trace.bounded);
        REQUIRE(trace.drops == 0);
        for (std::size_t i = 0; i < times.size(); ++i) {
            REQUIRE(trace.times[i] == times[i]);
            REQUIRE(trace.notes[i] == notes[i]);
        }
        // Planted negative: removing the event edge starves the same consumer.
        REQUIRE(run(partitions, false, false).count == 0);
    }
    const auto overflow = run({96}, true, true);
    REQUIRE(overflow.bounded);
    REQUIRE(overflow.capacity > 0);
    REQUIRE(overflow.retained == overflow.capacity);
    REQUIRE(overflow.drops == 3);
    REQUIRE(overflow.count == overflow.capacity);
    REQUIRE(overflow.same_block);
    REQUIRE(overflow.legal_offsets);
}

// Paced-timing matrix cell for the named audio edge probe: the observed gain
// chain runs with the probe attached (drained by one concurrent reader, as a
// diagnostics client would) or detached. The oracle is every output sample.
TEST_CASE("G7 edge probe paced matrix cell", "[.][signal-graph][edge-probe][g7][paced-matrix]") {
    using Status = SignalGraph::EdgeProbeStatus;
    const auto config = pulp::test::paced::read_config("attached", 64);
    REQUIRE((config.variant == "attached" || config.variant == "detached"));
    REQUIRE(config.rate == 48000);
    REQUIRE(config.frames <= 4096);
    SignalGraph graph;
    const auto input = graph.add_input_node(1, "input");
    const auto gain = graph.add_gain_node("observed");
    const auto downstream = graph.add_gain_node("downstream");
    const auto output = graph.add_output_node(1, "output");
    REQUIRE(graph.connect(input, 0, gain, 0));
    REQUIRE(graph.connect(gain, 0, downstream, 0));
    REQUIRE(graph.connect(downstream, 0, output, 0));
    graph.set_node_gain(gain, 0.5f);
    graph.set_node_gain(downstream, 0.25f);
    REQUIRE(graph.prepare(48000, static_cast<int>(config.frames)));
    const bool attached = config.variant == "attached";
    if (attached)
        REQUIRE(graph.attach_audio_edge_probe(graph.node(gain)->out("audio"),
                                              graph.node(downstream)->in("audio")) ==
                Status::Attached);
    std::vector<float> in(config.frames, 0.5f), out(config.frames, 0.0f);
    const float* ip = in.data();
    float* op = out.data();
    pulp::audio::BufferView<const float> iv(&ip, 1, config.frames);
    pulp::audio::BufferView<float> ov(&op, 1, config.frames);
    std::atomic<bool> done{false};
    std::uint64_t read = 0;
    std::thread reader;
    if (attached)
        reader = std::thread([&] {
            pulp::graph::GraphRuntimeProbeSample sample;
            // unbounded-wait: allow the test thread sets done right after the bounded paced loop
            while (!done.load(std::memory_order_acquire)) {
                while (graph.read_audio_edge_probe(sample))
                    ++read;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
    const auto frames = static_cast<int>(config.frames);
    const auto rows = pulp::test::paced::run_cell(
        config, [&](std::size_t, std::uint64_t) { graph.process(ov, iv, frames); },
        [&](std::size_t, std::uint64_t) {
            bool ok = true;
            for (const float value : out)
                ok = ok && value == 0.0625f;
            return ok;
        });
    done.store(true, std::memory_order_release);
    if (reader.joinable())
        reader.join();
    pulp::graph::GraphRuntimeProbeSample sample;
    while (attached && graph.read_audio_edge_probe(sample))
        ++read;
    const auto dropped = attached ? graph.audio_edge_probe_dropped() : 0;
    const auto failures = pulp::test::paced::print_cell(
        "g7-edge-probe", config, rows,
        "probe_read=" + std::to_string(read) + " probe_dropped=" + std::to_string(dropped));
    CHECK(failures == 0);
    CHECK(read + dropped == (attached ? config.callbacks : 0));
}
