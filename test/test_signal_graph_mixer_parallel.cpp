#include "harness/graph_routing_harness.hpp"
#include "support/mixer_graph.hpp"
#include "support/mixer_worker_execution.hpp"

#include <pulp/format/graph_runtime_worker_pool.hpp>
#include <pulp/graph/graph_runtime_levelization.hpp>
#include <pulp/host/signal_graph_executor_routing.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>

namespace {

using pulp::format::GraphRuntimeExecutor;
using pulp::format::GraphRuntimeWorkerPool;
using pulp::host::SignalGraph;
using pulp::test::graph_routing::make_pool;
using pulp::test::graph_routing::RoutedHarness;
using pulp::test::graph_routing::test_signal;
using pulp::test::mixer::WorkerAdmissions;
using pulp::test::mixer_graph::build_subgroup_mixer;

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

constexpr int kBatches = 9;
constexpr int kBlocksPerBatch = 128;
using BatchTimes = std::array<double, kBatches>;
using Clock = std::chrono::steady_clock;

double median(BatchTimes values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

void report_delta(const char* label, const BatchTimes& baseline, const BatchTimes& candidate) {
    BatchTimes differences{};
    for (std::size_t i = 0; i < differences.size(); ++i)
        differences[i] = candidate[i] - baseline[i];
    const auto delta = median(differences);
    for (double& sample : differences)
        sample = std::abs(sample - delta);
    const double tick_ns = std::chrono::duration<double, std::nano>(Clock::duration(1)).count();
    const double floor = std::max(2.0 * tick_ns / kBlocksPerBatch, 3.0 * median(differences));
    std::cout << ' ' << label << "_delta_ns=" << delta << ' ' << label << "_floor_ns=" << floor
              << ' ' << label << "_resolved=" << (std::abs(delta) > floor);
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
        const auto blocks = static_cast<std::uint64_t>((kSamples + frames - 1) / frames);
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
            const auto expected_admissions = participants == 1 ? 0u : (1u << participants) - 1;
            REQUIRE(admissions.mask.load(std::memory_order_relaxed) == expected_admissions);
        }
    }
}

TEST_CASE("Mixer routing measures level dispatch costs and executor speedup",
          "[.][host][graph][executor][mixer-bench][bench]") {
    enum Mode { kRouted, kInline, kTracksOnly, kAll, kModeCount };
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
            workers.keep_workers_hot_for_test();
            workers.set_audio_workgroup_from_render_context(nullptr);
            REQUIRE(workers.start(participants));
            REQUIRE(workers.prepare_audio_workgroup_for_render());
            const std::array<std::uint64_t, kModeCount> thresholds{0, track_work + 1, bus_work + 1,
                                                                   0};
            std::array<BatchTimes, kModeCount> timings{};

            const auto render = [&](unsigned mode, int blocks) {
                bool ok = true;
                for (int i = 0; i < blocks; ++i) {
                    const auto result =
                        mode == kRouted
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
            report_delta("block", timings[kRouted], timings[kAll]);
            report_delta("tracks", timings[kInline], timings[kTracksOnly]);
            report_delta("buses", timings[kTracksOnly], timings[kAll]);
            std::cout << '\n';
        }
    }
}
