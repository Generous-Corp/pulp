#include "harness/graph_routing_harness.hpp"
#include "support/mixer_graph.hpp"
#include "support/mixer_worker_execution.hpp"

#include <pulp/format/graph_runtime_worker_pool.hpp>
#include <pulp/graph/graph_runtime_levelization.hpp>
#include <pulp/host/graph_serializer.hpp>
#include <pulp/host/mixer_routing.hpp>
#include <pulp/host/plugin_slot.hpp>
#include <pulp/host/signal_graph_executor_routing.hpp>
#include <pulp/host/signal_graph_prepared_topology_edit.hpp>
#include <pulp/signal/panner.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <vector>

namespace {

using pulp::format::GraphRuntimeExecutor;
using pulp::format::GraphRuntimeWorkerPool;
using pulp::host::SignalGraph;
using pulp::host::detail::SignalGraphWorkerPoolTestAccess;
using pulp::test::mixer::WorkerExecution;
using namespace pulp::test::mixer_graph;
using pulp::test::graph_routing::make_pool;
using pulp::test::graph_routing::RoutedHarness;
using pulp::test::graph_routing::test_signal;

constexpr double kSampleRate = 48000.0;
constexpr unsigned kTracks = 64;
constexpr unsigned kBuses = 8;
constexpr std::array kBlockSizes{32, 64, 128, 257, 512};
constexpr std::array kParticipants{1u, 2u, 4u, 8u};
constexpr std::array kLevelWidths{1u, kTracks, kBuses, 1u, 1u};
constexpr std::array kLevelNames{"input", "tracks", "buses", "master", "output"};

struct Mixer {
    SignalGraph graph;
    pulp::host::SignalGraphExecutorRouting serial;
    pulp::format::GraphRuntimeSnapshot parallel;
    pulp::format::GraphRuntimeBufferPool parallel_pool;
    pulp::graph::GraphRuntimeLevelization levels;

    explicit Mixer(int frames) {
        build_subgroup_mixer(graph, kTracks, kBuses);
        graph.set_canonical_executor_routing_enabled(true);
        graph.set_parallel_routing_enabled(false);
        REQUIRE(graph.prepare(kSampleRate, frames));
        REQUIRE(build_signal_graph_executor_routing(graph, serial));
        REQUIRE(serial.pool.bound_to(serial.snapshot));

        // Rebuild the same plan and bindings with disjoint slots for workers.
        // Gain bindings remain pinned by the serial routing's snapshot keepalive.
        REQUIRE(parallel.reset(serial.snapshot.plan(), serial.snapshot.bindings(), true));
        parallel_pool = make_pool(parallel, frames);
        REQUIRE(parallel_pool.bind(parallel));

        levels = build_graph_runtime_levelization(parallel.plan());
        REQUIRE(levels.ok);
        REQUIRE(levels.level_count == kLevelWidths.size());
        REQUIRE(levels.level_work_weight.size() == kLevelWidths.size());
        for (unsigned level = 0; level < levels.level_count; ++level) {
            CAPTURE(level);
            REQUIRE(levels.level_offsets[level + 1] - levels.level_offsets[level] ==
                    kLevelWidths[level]);
        }
    }
};

constexpr int kInsertLatency = 37;

// The delay insert moves real audio by its advertised latency. The other
// insert reads both main and sidechain ports so the output exposes both edges.
class MixerInsert final : public pulp::host::PluginSlot {
  public:
    MixerInsert(bool delayed, WorkerExecution& execution)
        : delayed_(delayed), execution_(execution) {
        info_.name = delayed ? "Delay insert" : "Sidechain insert";
        info_.format = pulp::host::PluginFormat::CLAP;
        info_.num_inputs = delayed ? 2 : 4;
        info_.num_outputs = 2;
    }

    const pulp::host::PluginInfo& info() const override {
        return info_;
    }
    bool is_loaded() const override {
        return true;
    }
    bool prepare(double, int) override {
        ring_ = {};
        cursor_ = 0;
        return true;
    }
    void release() override {}
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in, const pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&, const pulp::host::ParameterEventQueue&,
                 int frames) override {
        execution_.record();
        for (int frame = 0; frame < frames; ++frame) {
            for (int channel = 0; channel < 2; ++channel) {
                const auto sample = in.channel_ptr(channel)[frame];
                auto& result = out.channel_ptr(channel)[frame];
                if (delayed_) {
                    result = ring_[channel][cursor_];
                    ring_[channel][cursor_] = sample;
                } else {
                    result = sample + in.channel_ptr(channel + 2)[frame];
                }
            }
            cursor_ = (cursor_ + 1) % kInsertLatency;
        }
    }

    std::vector<pulp::host::HostParamInfo> parameters() const override {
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
    int latency_samples() const override {
        return delayed_ ? kInsertLatency : 0;
    }
    int tail_samples() const override {
        return 0;
    }
    bool has_editor() const override {
        return false;
    }
    void* create_editor_view() override {
        return nullptr;
    }
    void destroy_editor_view() override {}

  private:
    pulp::host::PluginInfo info_{};
    bool delayed_;
    WorkerExecution& execution_;
    std::array<std::array<float, kInsertLatency>, 2> ring_{};
    int cursor_ = 0;
};

struct WorkerAdmissions {
    std::atomic<unsigned> mask{0};

    static void record(const GraphRuntimeWorkerPool::SchedulingReceipt& receipt,
                       void* context) noexcept {
        if (receipt.phase == GraphRuntimeWorkerPool::SchedulingReceiptPhase::WorkerAdmission) {
            // Only membership matters. The fork/join barrier orders the read after the writes.
            static_cast<WorkerAdmissions*>(context)->mask.fetch_or(1u << receipt.worker_index,
                                                                   std::memory_order_relaxed);
        }
    }
};

constexpr int kBatches = 9;
constexpr int kBlocksPerBatch = 128;
using BatchTimes = std::array<double, kBatches>;
using Clock = std::chrono::steady_clock;

double median(BatchTimes values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

struct TimingDelta {
    double ns;
    double floor_ns;

    bool resolved() const {
        return std::abs(ns) > floor_ns;
    }
};

TimingDelta measure_delta(const BatchTimes& baseline, const BatchTimes& candidate) {
    BatchTimes differences{};
    for (std::size_t i = 0; i < differences.size(); ++i)
        differences[i] = candidate[i] - baseline[i];
    const auto delta = median(differences);
    for (double& sample : differences)
        sample = std::abs(sample - delta);
    const double tick_ns = std::chrono::duration<double, std::nano>(Clock::duration(1)).count();
    const double floor = std::max(2.0 * tick_ns / kBlocksPerBatch, 3.0 * median(differences));
    return {delta, floor};
}

void report_delta(const char* label, TimingDelta delta) {
    std::cout << ' ' << label << "_delta_ns=" << delta.ns << ' ' << label
              << "_floor_ns=" << delta.floor_ns << ' ' << label << "_resolved=" << delta.resolved();
}

} // namespace

TEST_CASE("Mixer routing is bit-identical across executor worker counts and block sizes",
          "[host][graph][executor][mixer-parity]") {
    constexpr int kSamples = 1024;
    const auto left = test_signal(kSamples + kBlockSizes.back(), 0.67f);
    const auto right = test_signal(kSamples + kBlockSizes.back(), -0.39f);
    std::array<std::array<std::uint32_t, kSamples>, 2> reference{};
    for (const int frames : kBlockSizes) {
        Mixer mixer(frames);
        const std::uint64_t blocks = (kSamples + frames - 1) / frames;
        for (const auto participants : kParticipants) {
            CAPTURE(frames, participants);
            RoutedHarness serial(kSampleRate, frames,
                                 {test_signal(frames, 0.67f), test_signal(frames, -0.39f)}, 2);
            RoutedHarness parallel(kSampleRate, frames, serial.ins, 2);
            GraphRuntimeExecutor serial_executor, parallel_executor;
            WorkerAdmissions admissions;
            GraphRuntimeWorkerPool workers;
            workers.keep_workers_hot_for_test();
            workers.set_scheduling_receipt_hook_for_test(WorkerAdmissions::record, &admissions);
            // Explicit null render context avoids relying on permission to raise thread priority.
            workers.set_audio_workgroup_from_render_context(nullptr);
            REQUIRE(workers.start(participants));
            REQUIRE(workers.prepare_audio_workgroup_for_render());

            const bool capture_reference = frames == kBlockSizes.front() && participants == 1;
            for (int offset = 0; offset < kSamples; offset += frames) {
                CAPTURE(offset);
                std::copy_n(left.data() + offset, frames, serial.ins[0].data());
                std::copy_n(right.data() + offset, frames, serial.ins[1].data());
                for (std::size_t channel = 0; channel < serial.ins.size(); ++channel)
                    std::copy_n(serial.ins[channel].data(), frames, parallel.ins[channel].data());

                REQUIRE(serial.run(serial_executor, mixer.serial.snapshot, mixer.serial.pool).ok());
                REQUIRE(parallel_executor
                            .process_parallel(parallel.block, mixer.parallel, mixer.levels,
                                              mixer.parallel_pool, workers)
                            .ok());
                if (offset == 0)
                    REQUIRE(std::abs(serial.outs[0][0]) > 0.01f);
                const int count = std::min(frames, kSamples - offset);
                for (std::size_t channel = 0; channel < serial.outs.size(); ++channel) {
                    for (int frame = 0; frame < count; ++frame) {
                        CAPTURE(channel, frame);
                        const float expected = serial.outs[channel][frame];
                        REQUIRE(std::isfinite(expected));
                        const auto serial_bits = std::bit_cast<std::uint32_t>(expected);
                        const auto parallel_bits =
                            std::bit_cast<std::uint32_t>(parallel.outs[channel][frame]);
                        REQUIRE(serial_bits == parallel_bits);
                        if (capture_reference)
                            reference[channel][offset + frame] = serial_bits;
                        else
                            REQUIRE(serial_bits == reference[channel][offset + frame]);
                    }
                }
            }
            workers.stop();
            const auto stats = parallel_executor.stats();
            REQUIRE(serial_executor.stats().blocks_processed == blocks);
            REQUIRE(stats.blocks_processed == blocks);
            REQUIRE(stats.parallel_levels_dispatched == (participants == 1 ? 0 : 2 * blocks));
            REQUIRE(stats.serial_levels_run == (participants == 1 ? 5 : 3) * blocks);
            if (participants > 1)
                REQUIRE((admissions.mask.load(std::memory_order_relaxed) & ~1u) != 0);
        }
    }
}

TEST_CASE("Mixer routing through SignalGraph preserves compensated sends and sidechains",
          "[host][graph][executor][mixer-parity]") {
    constexpr int kFrames = 32;
    constexpr int kBlocks = 4;
    enum class Mode { kSerial, kParallel, kInlineFallback };
    for (const auto mode : {Mode::kSerial, Mode::kParallel, Mode::kInlineFallback}) {
        const bool parallel = mode != Mode::kSerial;
        const bool force_inline = mode == Mode::kInlineFallback;
        for (const auto participants : kParticipants) {
            if (force_inline && participants != 2)
                continue;
            CAPTURE(parallel, participants, force_inline);
            WorkerExecution delay_execution, sidechain_execution;
            SignalGraph graph;
            const auto in = graph.add_input_node(2, "Input");
            const auto fader = graph.add_gain_node("Fader");
            const auto send = graph.add_gain_node("Send");
            const auto ret = graph.add_gain_node("Return");
            const auto delay = graph.add_plugin_node(
                std::make_unique<MixerInsert>(true, delay_execution), 2, 2, "Delay insert");
            const auto side =
                graph.add_plugin_node(std::make_unique<MixerInsert>(false, sidechain_execution), 4,
                                      2, "Sidechain insert");
            const auto master = graph.add_gain_node("Master");
            const auto out = graph.add_output_node(2, "Output");
            connect_stereo(graph, in, fader);
            connect_stereo(graph, in, delay);
            connect_stereo(graph, delay, side);
            connect_stereo(graph, fader, send);
            connect_stereo(graph, send, ret);
            connect_stereo(graph, fader, master);
            connect_stereo(graph, ret, master);
            connect_stereo(graph, side, master);
            connect_stereo(graph, master, out);
            for (int channel = 0; channel < 2; ++channel)
                REQUIRE(graph.connect_sidechain(send, channel, side, channel + 2));
            REQUIRE(graph.set_node_gain(fader, 0.5f));
            REQUIRE(graph.set_node_gain(send, 0.25f));
            REQUIRE(graph.set_node_gain(ret, 0.5f));

            REQUIRE_FALSE(graph.set_parallel_routing_worker_count(17));
            REQUIRE(graph.set_parallel_routing_worker_count(participants));
            graph.set_canonical_executor_routing_enabled(true);
            graph.set_parallel_routing_enabled(parallel);
            if (parallel)
                SignalGraphWorkerPoolTestAccess::configure(graph, force_inline);
            REQUIRE(graph.prepare(kSampleRate, kFrames));
            REQUIRE(graph.latency_samples() == kInsertLatency);
            const auto status = graph.routed_execution_status(kFrames);
            REQUIRE(status.routed_path_ready());
            CHECK(status.parallel_selected == parallel);
            if (parallel) {
                REQUIRE(status.parallel_snapshot_valid);
                REQUIRE(status.worker_pool_running);
                CHECK(graph.parallel_routing_worker_count() == participants);
                CHECK_FALSE(graph.set_parallel_routing_worker_count(participants == 1 ? 2 : 1));
                CHECK(graph.set_parallel_routing_worker_count(participants));
                REQUIRE(graph.prepare_audio_workgroup_for_render() == !force_inline);
            } else {
                pulp::host::SignalGraphExecutorRouting routing;
                REQUIRE(build_signal_graph_executor_routing(graph, routing));
                const auto& plan = routing.snapshot.plan();
                const auto levels = build_graph_runtime_levelization(plan);
                REQUIRE(levels.ok);
                const auto level_of = [&](auto node) {
                    const auto entry = std::find_if(plan.nodes.begin(), plan.nodes.end(),
                                                    [node](const auto& n) { return n.id == node; });
                    REQUIRE(entry != plan.nodes.end());
                    return levels.node_level[entry - plan.nodes.begin()];
                };
                CHECK(level_of(send) == level_of(fader) + 1);
                CHECK(level_of(ret) == level_of(send) + 1);
                CHECK(level_of(side) == level_of(send) + 1);
                CHECK(level_of(side) > level_of(delay) + 1);
            }

            std::array<float, kFrames> left{}, right{}, out_left{}, out_right{};
            const std::array<const float*, 2> in_channels{left.data(), right.data()};
            std::array<float*, 2> out_channels{out_left.data(), out_right.data()};
            const pulp::audio::BufferView<const float> input(in_channels.data(), 2, kFrames);
            pulp::audio::BufferView<float> output(out_channels.data(), 2, kFrames);
            const auto before = graph.routing_executor_stats();
            const bool expect_worker = parallel && participants > 1 && !force_inline;
            for (int block = 0; block < kBlocks; ++block) {
                for (int frame = 0; frame < kFrames; ++frame) {
                    const int sample = block * kFrames + frame;
                    left[frame] = sample % 11 - 5;
                    right[frame] = (sample % 7 - 3) * 0.5f;
                }
                graph.process(output, input, kFrames);
                CAPTURE(block);
                REQUIRE(delay_execution.take() == expect_worker);
                REQUIRE(sidechain_execution.take() == expect_worker);
                for (int frame = 0; frame < kFrames; ++frame) {
                    const int source = block * kFrames + frame - kInsertLatency;
                    // Delayed main + sidechain tap + dry fader + send return.
                    constexpr float kGain = 1.0f + 0.125f + 0.5f + 0.0625f;
                    const float expected_l = source < 0 ? 0.0f : (source % 11 - 5) * kGain;
                    const float expected_r = source < 0 ? 0.0f : (source % 7 - 3) * 0.5f * kGain;
                    CAPTURE(frame);
                    CHECK(std::bit_cast<std::uint32_t>(out_left[frame]) ==
                          std::bit_cast<std::uint32_t>(expected_l));
                    CHECK(std::bit_cast<std::uint32_t>(out_right[frame]) ==
                          std::bit_cast<std::uint32_t>(expected_r));
                }
            }
            const auto after = graph.routing_executor_stats();
            CHECK(after.blocks_processed - before.blocks_processed == kBlocks);
            if (parallel) {
                CHECK(after.serial_levels_run > before.serial_levels_run);
                CHECK(after.parallel_levels_dispatched - before.parallel_levels_dispatched ==
                      (participants == 1 ? 0 : 2 * kBlocks));
            } else {
                CHECK(after.serial_levels_run == before.serial_levels_run);
            }
        }
    }
}

TEST_CASE("Mixer worker count applies when the first graph is prepared as an edit",
          "[host][graph][mixer-parity]") {
    using Result = SignalGraph::PreparedTopologyEdit::Result;
    SignalGraph graph;
    REQUIRE(graph.set_parallel_routing_worker_count(1));
    auto edit = graph.begin_prepared_topology_edit();
    const auto input = edit->add_input_node(1, "Input");
    const auto output = edit->add_output_node(1, "Output");
    REQUIRE(edit->connect(input, 0, output, 0));
    edit->set_parallel_routing_enabled(true);
    REQUIRE(edit->prepare(kSampleRate, 32) == Result::Prepared);
    REQUIRE(edit->commit() == Result::Committed);
    REQUIRE(graph.routed_execution_status(32).worker_pool_running);
    CHECK(graph.parallel_routing_worker_count() == 1);
}

TEST_CASE("Mixer gain and solo policies can be evaluated without rendering",
          "[host][graph][mixer-parity]") {
    using pulp::host::mixer_send_gain;
    using pulp::host::mixer_track_audible;
    using pulp::host::MixerSendTap;
    const auto center = pulp::signal::Panner::pan_gains(0.0f, pulp::signal::PanLaw::EqualPower);
    CHECK(std::abs(center.left * center.left + center.right * center.right - 1.0f) < 1e-6f);
    const auto left = pulp::signal::Panner::pan_gains(-2.0f, pulp::signal::PanLaw::Linear);
    CHECK(left.left == 1.0f);
    CHECK(left.right == 0.0f);
    CHECK(mixer_send_gain(0.5f, 0.0f, MixerSendTap::PreFader) == 0.5f);
    CHECK(mixer_send_gain(0.5f, 0.25f, MixerSendTap::PostFader) == 0.125f);
    CHECK(mixer_track_audible(false, false, false, false));
    CHECK_FALSE(mixer_track_audible(false, false, false, true));
    CHECK(mixer_track_audible(false, true, false, true));
    CHECK(mixer_track_audible(false, false, true, true));
    CHECK_FALSE(mixer_track_audible(true, true, true, true));
}

TEST_CASE("Mixer graph preserves pre-fader and post-fader routing when saved and loaded",
          "[host][graph][mixer-parity]") {
    using pulp::host::GraphSerializer;
    SignalGraph fixture;
    REQUIRE(GraphSerializer::from_file(fixture, PULP_TEST_MIXER_GRAPH).ok);
    const auto saved = GraphSerializer::to_saved_document(fixture);
    SignalGraph restored;
    REQUIRE(GraphSerializer::from_saved_document(restored, saved).ok);

    for (auto* graph : {&fixture, &restored}) {
        REQUIRE(graph->prepare(kSampleRate, 1));
        const std::array left{1.0f}, right{-0.5f};
        const std::array<const float*, 2> inputs{left.data(), right.data()};
        std::array<float, 2> samples{};
        std::array<float*, 2> outputs{&samples[0], &samples[1]};
        const pulp::audio::BufferView<const float> input(inputs.data(), 2, 1);
        pulp::audio::BufferView<float> output(outputs.data(), 2, 1);
        graph->process(output, input, 1);
        CHECK(samples[0] == 0.875f);
        CHECK(samples[1] == -0.4375f);
    }
}

TEST_CASE("Mixer timing detector accepts a noisy control and resolves a planted shift",
          "[host][graph][mixer-parity]") {
    BatchTimes baseline{}, control{}, shifted{};
    for (int i = 0; i < kBatches; ++i) {
        baseline[i] = 100.0 + i;
        control[i] = baseline[i] + static_cast<double>(i % 3 - 1);
        shifted[i] = control[i] + 100.0;
    }
    CHECK_FALSE(measure_delta(baseline, control).resolved());
    CHECK(measure_delta(baseline, shifted).resolved());
}

TEST_CASE("Mixer routing measures level dispatch costs and executor speedup",
          "[host][graph][executor][mixer-bench][bench]") {
    enum Mode { kRouted, kInline, kTracksOnly, kAll, kRoutedControl, kModeCount };
    for (const int frames : kBlockSizes) {
        Mixer mixer(frames);
        const auto track_work = mixer.levels.level_work_weight[1] * frames;
        const auto bus_work = mixer.levels.level_work_weight[2] * frames;
        REQUIRE(track_work > bus_work);
        REQUIRE(bus_work > 0);
        for (unsigned level = 0; level < mixer.levels.level_count; ++level) {
            std::cout << "frames=" << frames << " level=" << kLevelNames[level]
                      << " nodes=" << kLevelWidths[level]
                      << " channel_samples=" << mixer.levels.level_work_weight[level] * frames
                      << '\n';
        }

        for (const auto participants : kParticipants) {
            if (participants == 1)
                continue;
            CAPTURE(frames, participants);
            RoutedHarness io(kSampleRate, frames,
                             {test_signal(frames, 0.67f), test_signal(frames, -0.39f)}, 2);
            GraphRuntimeExecutor executor;
            executor.set_node_load_timing(false);
            GraphRuntimeWorkerPool workers;
            REQUIRE(workers.start(participants));
            const std::array<std::uint64_t, kModeCount> thresholds{0, track_work + 1, bus_work + 1,
                                                                   0, 0};
            std::array<BatchTimes, kModeCount> timings{};

            const auto render = [&](unsigned mode, int blocks) {
                bool ok = true;
                for (int i = 0; i < blocks; ++i) {
                    const auto result =
                        (mode == kRouted || mode == kRoutedControl)
                            ? io.run(executor, mixer.serial.snapshot, mixer.serial.pool)
                            : executor.process_parallel(io.block, mixer.parallel, mixer.levels,
                                                        mixer.parallel_pool, workers);
                    ok &= result.ok();
                }
                return ok;
            };

            for (int batch = 0; batch < kBatches; ++batch) {
                // Rotate first position to distribute warm-up and scheduling drift.
                for (unsigned offset = 0; offset < kModeCount; ++offset) {
                    const unsigned mode = (batch + offset) % kModeCount;
                    executor.set_parallel_min_work_units(thresholds[mode]);
                    REQUIRE(render(mode, 32));
                    const auto before = executor.stats().parallel_levels_dispatched;
                    const auto start = Clock::now();
                    const bool ok = render(mode, kBlocksPerBatch);
                    const auto elapsed = Clock::now() - start;
                    REQUIRE(ok);
                    REQUIRE(executor.stats().parallel_levels_dispatched - before ==
                            (mode == kAll          ? 2u
                             : mode == kTracksOnly ? 1u
                                                   : 0u) *
                                kBlocksPerBatch);
                    timings[mode][batch] =
                        std::chrono::duration<double, std::nano>(elapsed).count() / kBlocksPerBatch;
                }
            }
            workers.stop();
            const auto serial_ns = median(timings[kRouted]);
            const auto parallel_ns = median(timings[kAll]);
            REQUIRE(parallel_ns > 0.0);
            std::cout << "frames=" << frames << " participants=" << participants
                      << " routed_ns=" << serial_ns << " parallel_ns=" << parallel_ns
                      << " speedup=" << serial_ns / parallel_ns;
            report_delta("block", measure_delta(timings[kRouted], timings[kAll]));
            report_delta("tracks", measure_delta(timings[kInline], timings[kTracksOnly]));
            report_delta("buses", measure_delta(timings[kTracksOnly], timings[kAll]));
            const auto control = measure_delta(timings[kRouted], timings[kRoutedControl]);
            report_delta("control", control);
            std::cout << '\n';
            CHECK_FALSE(control.resolved());
        }
    }
}
