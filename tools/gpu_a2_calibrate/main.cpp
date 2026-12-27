// Measures the A2 model on this Mac and writes the calibration record that
// allows a plug-in to run it on the GPU here. See docs/dev for the rules.
//
//   pulp-gpu-a2-calibrate --kind lite|full --record FILE --report FILE [--smoke]
//                         [--all-single]
//
// Every host cell runs at its real callback rate for five minutes, so a full run
// takes a little over an hour for each kind. Leave the Mac idle: other GPU work
// makes cells fail. The product needs four instances in every host shape and one
// instance at every rate. --all-single adds one instance in the other shapes to
// the report, never to the record.
// --smoke runs a second of each cell. Such a record has too few samples for the
// product to accept.

#include "support/a2_calibration_session.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <future>
#include <string>
#include <string_view>
#include <thread>

using namespace pulp::test::a2;
using namespace pulp::gpu_audio::detail;
using pulp::gpu_audio::GpuA2Kind;

namespace {

constexpr auto kInstances = kA2LeastInstances;

// The most used first, so a run that goes wrong shows it early. One instance runs
// with 128 frames: at 44.1 kHz that leaves a block the least time, 2.9 ms, and at
// the other rates every buffer size leaves the same 5.3 ms.
constexpr A2HostCell kCells[] = {
    {48'000, 128, kInstances}, {48'000, 128, 1},         {48'000, 64, kInstances},
    {44'100, 128, kInstances}, {44'100, 128, 1},         {44'100, 64, kInstances},
    {48'000, 32, kInstances},  {44'100, 32, kInstances}, {96'000, 128, kInstances},
    {96'000, 128, 1},          {96'000, 64, kInstances}, {96'000, 32, kInstances}};
constexpr A2HostCell kOtherSingles[] = {{48'000, 64, 1}, {48'000, 32, 1}, {44'100, 64, 1},
                                        {44'100, 32, 1}, {96'000, 64, 1}, {96'000, 32, 1}};

struct Streams {
    std::vector<std::unique_ptr<Engine>> engines;
    std::vector<std::unique_ptr<Reference>> references;
    std::vector<Stream> streams;
    std::string refusal;

    // A fresh session for every run, because sequences start at zero.
    Streams(GpuA2Kind kind, const ModelFixture& model, const std::vector<ExpectedOutput>& expected,
            std::uint32_t count) {
        for (std::uint32_t i = 0; i < count; ++i) {
            auto made = make_session_engine(kind, model);
            if (!made.engine) {
                refusal = made.refusal;
                return;
            }
            engines.push_back(std::move(made.engine));
            references.push_back(expected[i].replay());
            streams.push_back({engines.back().get(), references.back().get()});
        }
    }
};

std::string utc_now() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm parts{};
    gmtime_r(&now, &parts);
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &parts);
    return text;
}

int refuse(const std::string& why) {
    std::fprintf(stderr, "no record written: %s\n", why.c_str());
    return 1;
}

int run(GpuA2Kind kind, const std::string& record_path, const std::string& report_path, bool smoke,
        bool all_single) {
    const std::uint64_t measured = smoke ? 375 : kA2MinimumPacedQuanta;
    const std::uint64_t warmup = smoke ? 32 : 375;
    if (same_file(record_path, report_path))
        return refuse("the record and the report need different files");
    if (!use_worker_priority())
        return refuse("this thread could not get the priority of a plug-in's GPU worker");
    const ModelFixture model(kind == GpuA2Kind::Lite ? A2Kind::kLite : A2Kind::kFull);

    EngineFacts facts;
    {
        const auto probe = make_session_engine(kind, model);
        if (!probe.engine)
            return refuse(probe.refusal);
        facts = probe.engine->facts();
    }
    // Known already, and hours cheaper to say now.
    if (facts.target.sdk_modified && !smoke)
        return refuse("this SDK was not built from a clean, stamped checkout");

    std::printf("computing the expected output\n");
    std::vector<std::future<ExpectedOutput>> pending;
    for (std::uint32_t i = 0; i < kInstances; ++i)
        pending.push_back(std::async(std::launch::async, [&model, i, quanta = warmup + measured] {
            return ExpectedOutput(model, i, quanta);
        }));
    std::vector<ExpectedOutput> expected;
    for (auto& output : pending)
        expected.push_back(output.get());

    SteadyClock clock;
    ReportInput report{.facts = facts, .model_sha256 = model.sha256()};
    // Empty if it ran, else why no stream could start.
    const auto measure = [&](const A2HostCell& host, std::vector<CellResult>& cells) {
        Streams streams(kind, model, expected, host.instances);
        if (!streams.refusal.empty())
            return streams.refusal;
        cells.push_back(run_paced_cell({.host_sample_rate = host.sample_rate,
                                        .host_block_size = host.block_size,
                                        .warmup_quanta = warmup,
                                        .measured_quanta = measured,
                                        .stop_on_failure = true},
                                       streams.streams, clock));
        const auto& cell = cells.back();
        std::printf("%6u Hz %4u frames %u at once: %s worst %llu us, missed %llu, late %llu, "
                    "wrong %llu %s\n",
                    host.sample_rate, host.block_size, host.instances,
                    cell->passed() ? "pass" : "FAIL",
                    static_cast<unsigned long long>(cell->worst_us()),
                    static_cast<unsigned long long>(cell->missed),
                    static_cast<unsigned long long>(cell->late),
                    static_cast<unsigned long long>(cell->invalid),
                    cell->refused ? "overloaded" : cell->error.c_str());
        std::fflush(stdout);
        return std::string();
    };
    for (const auto& host : kCells)
        if (const auto refusal = measure(host, report.cells); !refusal.empty())
            return refuse(refusal);
    for (const auto instances : {1u, kInstances}) {
        Streams streams(kind, model, expected, instances);
        if (!streams.refusal.empty())
            return refuse(streams.refusal);
        report.back_to_back.push_back({instances, run_back_to_back(streams.streams, 375, kSlots,
                                                                   CellPlan{}.tolerance, clock)});
    }
    // After everything the record needs, and without a say in it.
    if (all_single)
        for (const auto& host : kOtherSingles)
            if (const auto refusal = measure(host, report.diagnostic); !refusal.empty())
                std::printf("diagnosis: %s\n", refusal.c_str());
    if (!save_file(report_path, write_report(report)))
        return refuse("the report could not be saved");
    const auto record = write_record(report, utc_now());
    if (record.json.empty())
        return refuse(record.refusal);
    // Two new names can turn out to be one file, for example by letter case.
    if (same_file(record_path, report_path))
        return refuse("the record and the report need different files");
    if (!save_file(record_path, record.json))
        return refuse("the record could not be saved");
    std::printf("record written%s\n", smoke ? ", with too few samples to be accepted" : "");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::string kind, record, report;
    bool smoke = false, all_single = false, understood = true;
    for (int i = 1; i < argc; ++i) {
        const std::string_view name = argv[i];
        if (name == "--smoke")
            smoke = true;
        else if (name == "--all-single")
            all_single = true;
        else if (i + 1 == argc)
            understood = false;
        else if (name == "--kind")
            kind = argv[++i];
        else if (name == "--record")
            record = argv[++i];
        else if (name == "--report")
            report = argv[++i];
        else
            understood = false;
    }
    if (!understood || (kind != "lite" && kind != "full") || record.empty() || report.empty()) {
        std::fprintf(stderr, "usage: pulp-gpu-a2-calibrate --kind lite|full --record FILE "
                             "--report FILE [--smoke] [--all-single]\n");
        return 2;
    }
    try {
        return run(kind == "lite" ? GpuA2Kind::Lite : GpuA2Kind::Full, record, report, smoke,
                   all_single);
    } catch (const std::exception& error) {
        return refuse(error.what());
    }
}
