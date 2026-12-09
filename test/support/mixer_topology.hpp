#pragma once

#include "mixer_worker_execution.hpp"

#include <catch2/catch_test_macros.hpp>
#include <pulp/host/custom_node_type.hpp>
#include <pulp/host/plugin_slot.hpp>
#include <pulp/host/signal_graph_runtime.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

namespace pulp::test::mixer {

inline constexpr int kMasterLatency = 32;
inline constexpr int kReturnLatency = 19;

using Signal = std::vector<float>;
using Planes = std::vector<Signal>;

enum class Stem { kFull, kDry, kReturn };
enum class MissingCompensation { kNone, kReturn, kKey, kSend };

struct Options {
    bool parallel = false;
    Stem stem = Stem::kFull;
    float fader = 0.25f;
    float post_send = 0.5f;
    float pre_send = 0.75f;
    MissingCompensation missing = MissingCompensation::kNone;
    int channels = 1;
    int buses = 2;
    std::vector<int> track_buses{0, 0, 1};
    double sample_rate = 48000.0;
    int block_frames = 16;
    bool reverse_bus_order = false;
};

class KeyedInsert final : public host::PluginSlot {
  public:
    explicit KeyedInsert(WorkerExecution& execution) : execution_(execution) {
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
        execution_.record();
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
    WorkerExecution& execution_;
};

struct MixerWorkerExecutions {
    WorkerExecution custom_delay;
    WorkerExecution keyed_insert;
};

inline host::NodeId add_delay(host::SignalGraph& graph, const std::string& name, int samples,
                              int reported_samples, WorkerExecution& execution) {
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
    type.process_instance = [&execution](void* instance, ::pulp::audio::BufferView<float>& out,
                                         const ::pulp::audio::BufferView<const float>& in,
                                         int frames) {
        execution.record();
        auto& [history, cursor] = *static_cast<Delay*>(instance);
        for (int i = 0; i < frames; ++i) {
            out.channel(0)[i] = history[cursor];
            history[cursor] = in.channel(0)[i];
            cursor = (cursor + 1) % history.size();
        }
    };
    type.latency_samples = [reported_samples](double) { return reported_samples; };
    REQUIRE(graph.register_custom_node_type(type));
    const auto id = graph.add_custom_node(type.type_id, name);
    REQUIRE(id != 0);
    return id;
}

// The first three tracks carry the keyed insert, pre-fader tap and sidechain
// key. Additional tracks feed their assigned dry bus directly.
inline void build_channel(host::SignalGraph& graph, const Options& options, int channel,
                          host::NodeId input, host::NodeId master,
                          MixerWorkerExecutions& executions) {
    const auto connect = [&](host::NodeId from, host::NodeId to) {
        REQUIRE(graph.connect(from, 0, to, 0));
    };
    const auto gain = [&](const std::string& name, float level) {
        const auto id = graph.add_gain_node(name);
        REQUIRE(graph.set_node_gain(id, level));
        return id;
    };
    const auto delay = [&](const std::string& name, int samples, int reported_samples) {
        return add_delay(graph, name + "-" + std::to_string(channel), samples, reported_samples,
                         executions.custom_delay);
    };
    const auto input_port = [&](int track) {
        return static_cast<host::PortIndex>(track * options.channels + channel);
    };

    const std::array sources{
        delay("Source A", 3, 3),
        delay("Source B", 11, 11),
        delay("Source C", 5, 5),
    };
    for (int track = 0; track < static_cast<int>(sources.size()); ++track)
        REQUIRE(graph.connect(input, input_port(track), sources[track], 0));

    const auto insert_a =
        delay("Insert A", 4, options.missing == MissingCompensation::kKey ? 0 : 4);
    const auto insert_b =
        delay("Insert B", 2, options.missing == MissingCompensation::kSend ? 0 : 2);
    const auto insert_c = delay("Insert C", 1, 1);
    connect(sources[0], insert_a);
    connect(sources[1], insert_b);
    connect(sources[2], insert_c);
    const auto fader_a = gain("Track A fader", options.fader);
    const auto fader_b = gain("Track B fader", options.fader);
    connect(insert_b, fader_b);

    // Keeping every edge lets the same compensation plan serve each stem.
    const float dry = options.stem == Stem::kReturn ? 0.0f : 1.0f;
    const float wet = options.stem == Stem::kDry ? 0.0f : 1.0f;
    const auto return_fader = gain("Return fader", wet);
    const int physical_return = kReturnLatency + (options.missing == MissingCompensation::kReturn);
    const auto return_insert = delay("Return insert", physical_return, kReturnLatency);
    const auto post_send = gain("Post-fader send", options.post_send);
    const auto pre_send = gain("Pre-fader send", options.pre_send);
    connect(fader_a, post_send);
    connect(insert_b, pre_send);
    connect(post_send, return_insert);
    connect(pre_send, return_insert);
    connect(return_insert, return_fader);

    std::vector<int> bus_order(options.buses);
    std::iota(bus_order.begin(), bus_order.end(), 0);
    if (options.reverse_bus_order)
        std::reverse(bus_order.begin(), bus_order.end());
    std::vector<host::NodeId> buses(options.buses);
    for (const int bus : bus_order)
        buses[bus] = gain("Bus " + std::to_string(bus + 1), dry);

    // A late node ID gives the keyed insert to the worker in its ready level.
    const auto keyed =
        graph.add_plugin_node(std::make_unique<KeyedInsert>(executions.keyed_insert), 2, 1);
    REQUIRE(keyed != 0);
    connect(insert_a, keyed);
    REQUIRE(graph.connect_sidechain(insert_c, 0, keyed, 1));
    connect(keyed, fader_a);

    const std::array outputs{fader_a, fader_b, insert_c};
    for (std::size_t track = 0; track < outputs.size(); ++track)
        connect(outputs[track], buses[options.track_buses[track]]);
    for (int track = static_cast<int>(outputs.size());
         track < static_cast<int>(options.track_buses.size()); ++track) {
        REQUIRE(graph.connect(input, input_port(track), buses[options.track_buses[track]], 0));
    }
    const auto master_port = static_cast<host::PortIndex>(channel);
    for (const auto bus : buses)
        REQUIRE(graph.connect(bus, 0, master, master_port));
    REQUIRE(graph.connect(return_fader, 0, master, master_port));
}

inline Planes render(const Planes& input, const Options& options = {}) {
    REQUIRE(options.channels > 0);
    REQUIRE(options.buses > 0);
    REQUIRE(options.block_frames > 0);
    REQUIRE(options.track_buses.size() >= 3);
    for (const int bus : options.track_buses) {
        REQUIRE(bus >= 0);
        REQUIRE(bus < options.buses);
    }
    REQUIRE(input.size() == options.track_buses.size() * options.channels);
    const auto total_frames = static_cast<int>(input.front().size());
    REQUIRE(total_frames > 0);
    for (const auto& plane : input)
        REQUIRE(plane.size() == input.front().size());

    MixerWorkerExecutions executions;
    host::SignalGraph graph;
    const auto source = graph.add_input_node(static_cast<int>(input.size()), "Track inputs");
    const auto master = graph.add_output_node(options.channels, "Master");
    for (int channel = 0; channel < options.channels; ++channel)
        build_channel(graph, options, channel, source, master, executions);

    graph.set_anticipation_enabled(false);
    graph.set_canonical_executor_routing_enabled(true);
    graph.set_parallel_routing_enabled(options.parallel);
    if (options.parallel) {
        REQUIRE(graph.set_parallel_routing_worker_count(2));
        host::detail::SignalGraphWorkerPoolTestAccess::configure(graph);
    }
    REQUIRE(graph.prepare(options.sample_rate, options.block_frames));
    if (options.parallel)
        REQUIRE(graph.prepare_audio_workgroup_for_render());
    const auto status = graph.routed_execution_status(options.block_frames);
    REQUIRE(status.parallel_selected == options.parallel);
    REQUIRE(status.serial_selected == !options.parallel);

    Planes output(options.channels, Signal(total_frames));
    std::vector<const float*> in_channels(input.size());
    std::vector<float*> out_channels(output.size());
    for (int offset = 0; offset < total_frames; offset += options.block_frames) {
        const int frames = std::min(options.block_frames, total_frames - offset);
        for (std::size_t channel = 0; channel < input.size(); ++channel)
            in_channels[channel] = input[channel].data() + offset;
        for (std::size_t channel = 0; channel < output.size(); ++channel)
            out_channels[channel] = output[channel].data() + offset;
        ::pulp::audio::BufferView<const float> in(in_channels.data(), in_channels.size(), frames);
        ::pulp::audio::BufferView<float> out(out_channels.data(), out_channels.size(), frames);
        graph.process(out, in, frames);
        CAPTURE(offset);
        REQUIRE(executions.custom_delay.take() == options.parallel);
        REQUIRE(executions.keyed_insert.take() == options.parallel);
    }
    REQUIRE(graph.routed_walk_fallbacks() == 0);
    const auto dispatched = graph.routing_executor_stats().parallel_levels_dispatched;
    REQUIRE((dispatched > 0) == options.parallel);
    return output;
}

} // namespace pulp::test::mixer
