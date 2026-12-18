#pragma once

#include <catch2/catch_test_macros.hpp>
#include <pulp/host/custom_node_type.hpp>
#include <pulp/host/plugin_slot.hpp>
#include <pulp/host/signal_graph_runtime.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pulp::test::mixer {

inline constexpr int kTracks = 3;
inline constexpr int kBlockFrames = 16;
inline constexpr int kFrames = 256;
inline constexpr double kSampleRate = 48000.0;
inline constexpr int kMasterLatency = 32;

using Signal = std::array<float, kFrames>;
using Inputs = std::array<Signal, kTracks>;

enum class Stem { kFull, kDry, kReturn };
enum class MissingCompensation { kNone, kReturn, kKey, kSend };

struct Options {
    bool parallel = false;
    Stem stem = Stem::kFull;
    float fader = 0.25f;
    MissingCompensation missing = MissingCompensation::kNone;
};

class KeyedInsert final : public host::PluginSlot {
  public:
    KeyedInsert() {
        info_.name = "Keyed insert";
        info_.format = host::PluginFormat::CLAP;
        info_.num_inputs = 2;
        info_.num_outputs = 1;
    }

    const host::PluginInfo& info() const override {
        return info_;
    }
    bool is_loaded() const override {
        return true;
    }
    bool prepare(double, int) override {
        return true;
    }
    void release() override {}

    void process(::pulp::audio::BufferView<float>& out,
                 const ::pulp::audio::BufferView<const float>& in, const midi::MidiBuffer&,
                 midi::MidiBuffer&, const host::ParameterEventQueue&, int frames) override {
        const auto main = in.channel(0);
        const auto key = in.channel(1);
        for (int i = 0; i < frames; ++i)
            out.channel(0)[i] = main[i] * (1.0f + key[i]);
    }

    std::vector<host::HostParamInfo> parameters() const override {
        return {};
    }
    float get_parameter(std::uint32_t) const override {
        return 0.0f;
    }
    void set_parameter(std::uint32_t, float) override {}
    void set_bypass(bool) override {}
    bool is_bypassed() const override {
        return false;
    }
    std::vector<std::uint8_t> save_state() const override {
        return {};
    }
    bool restore_state(const std::vector<std::uint8_t>&) override {
        return true;
    }
    bool has_editor() const override {
        return false;
    }
    void* create_editor_view() override {
        return nullptr;
    }
    void destroy_editor_view() override {}
    int latency_samples() const override {
        return 0;
    }
    int tail_samples() const override {
        return 0;
    }

  private:
    host::PluginInfo info_{};
};

inline host::NodeId add_delay(host::SignalGraph& graph, const std::string& name, int samples,
                              bool declare_latency = true) {
    struct Delay {
        std::vector<float> history;
        std::size_t cursor = 0;
    };
    host::CustomNodeType type;
    type.type_id = "pulp.test.mixer." + name;
    type.version = 1;
    type.num_input_ports = 1;
    type.num_output_ports = 1;
    type.create = [samples]() -> void* {
        return new Delay{std::vector<float>(static_cast<std::size_t>(samples))};
    };
    type.destroy = [](void* instance) { delete static_cast<Delay*>(instance); };
    type.process_instance = [](void* instance, ::pulp::audio::BufferView<float>& out,
                               const ::pulp::audio::BufferView<const float>& in, int frames) {
        auto& [history, cursor] = *static_cast<Delay*>(instance);
        for (int i = 0; i < frames; ++i) {
            out.channel(0)[i] = history[cursor];
            history[cursor] = in.channel(0)[i];
            cursor = (cursor + 1) % history.size();
        }
    };
    // Under-reporting leaves physical delay intact while removing compensation
    // driven by this declaration.
    if (declare_latency)
        type.latency_samples = [samples](double) { return samples; };
    REQUIRE(graph.register_custom_node_type(type));
    const auto id = graph.add_custom_node(type.type_id, name);
    REQUIRE(id != 0);
    return id;
}

inline void build(host::SignalGraph& graph, const Options& options) {
    const auto input = graph.add_input_node(kTracks, "Track inputs");
    const auto master = graph.add_output_node(1, "Master");
    const auto keyed = graph.add_plugin_node(std::make_unique<KeyedInsert>(), 2, 1);
    REQUIRE(keyed != 0);

    const auto connect = [&](host::NodeId from, host::NodeId to) {
        REQUIRE(graph.connect(from, 0, to, 0));
    };
    const auto gain = [&](const char* name, float level) {
        const auto id = graph.add_gain_node(name);
        REQUIRE(graph.set_node_gain(id, level));
        return id;
    };

    const auto source_a = add_delay(graph, "source-a", 3);
    const auto source_b = add_delay(graph, "source-b", 11);
    const auto source_c = add_delay(graph, "source-c", 5);
    REQUIRE(graph.connect(input, 0, source_a, 0));
    REQUIRE(graph.connect(input, 1, source_b, 0));
    REQUIRE(graph.connect(input, 2, source_c, 0));
    const auto insert_a =
        add_delay(graph, "insert-a", 4, options.missing != MissingCompensation::kKey);
    const auto insert_b =
        add_delay(graph, "insert-b", 2, options.missing != MissingCompensation::kSend);
    const auto insert_c = add_delay(graph, "insert-c", 1);
    connect(source_a, insert_a);
    connect(source_b, insert_b);
    connect(source_c, insert_c);
    connect(insert_a, keyed);
    REQUIRE(graph.connect_sidechain(insert_c, 0, keyed, 1));

    const auto fader_a = gain("Track A fader", options.fader);
    const auto fader_b = gain("Track B fader", options.fader);
    connect(keyed, fader_a);
    connect(insert_b, fader_b);

    // Silence stems at their output so isolation never removes a PDC edge.
    const float dry = options.stem == Stem::kReturn ? 0.0f : 1.0f;
    const float wet = options.stem == Stem::kDry ? 0.0f : 1.0f;
    const auto bus_a = gain("Bus A", dry);
    const auto bus_b = gain("Bus B", dry);
    const auto return_fader = gain("Return fader", wet);
    const auto return_insert =
        add_delay(graph, "return-insert", 19, options.missing != MissingCompensation::kReturn);
    connect(fader_a, bus_a);
    connect(fader_b, bus_a);
    connect(insert_c, bus_b);
    connect(fader_a, return_insert);  // Post-fader send.
    connect(insert_b, return_insert); // Pre-fader send.
    connect(return_insert, return_fader);
    connect(bus_a, master);
    connect(bus_b, master);
    connect(return_fader, master);

    graph.set_anticipation_enabled(false);
    graph.set_canonical_executor_routing_enabled(true);
    graph.set_parallel_routing_enabled(options.parallel);
    REQUIRE(graph.prepare(kSampleRate, kBlockFrames));
    const auto status = graph.routed_execution_status(kBlockFrames);
    REQUIRE(status.parallel_selected == options.parallel);
    REQUIRE(status.serial_selected == !options.parallel);
}

inline Signal render(const Inputs& input, const Options& options = {}) {
    host::SignalGraph graph;
    build(graph, options);
    Signal output{};
    for (int offset = 0; offset < kFrames; offset += kBlockFrames) {
        std::array<const float*, kTracks> in_channels{
            input[0].data() + offset, input[1].data() + offset, input[2].data() + offset};
        std::array<float*, 1> out_channels{output.data() + offset};
        ::pulp::audio::BufferView<const float> in(in_channels.data(), kTracks, kBlockFrames);
        ::pulp::audio::BufferView<float> out(out_channels.data(), 1, kBlockFrames);
        graph.process(out, in, kBlockFrames);
    }
    REQUIRE(graph.routed_walk_fallbacks() == 0);
    const auto dispatched = graph.routing_executor_stats().parallel_levels_dispatched;
    REQUIRE((dispatched > 0) == options.parallel);
    return output;
}

} // namespace pulp::test::mixer
