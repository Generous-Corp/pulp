// The calibration run on the real A2 session. Short runs only: they show that
// the output is right and the record is honest, not how fast the GPU is.

#include "detail/a2_running_facts.hpp"
#include "support/a2_calibration_session.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>

using namespace pulp::test::a2;
using namespace pulp::gpu_audio;

TEST_CASE("Precomputed A2 output repeats, and is never right for other input",
          "[gpu_audio][a2][calibration][run]") {
    const ModelFixture model(detail::A2Kind::kLite);
    const ExpectedOutput expected(model, 0, 3);
    std::vector<float> input(kQuantumFrames), first(kQuantumFrames), again(kQuantumFrames);
    StreamInput(0).fill(input);
    const auto replay = expected.replay();
    replay->process(input, first);
    CHECK(std::ranges::none_of(first, [](float x) { return x != x; }));
    expected.replay()->process(input, again);
    CHECK(first == again);
    // The first input again, where the second belongs.
    replay->process(input, again);
    CHECK(std::ranges::all_of(again, [](float x) { return x != x; }));
}

TEST_CASE("An A2 record is never written through the report's path",
          "[gpu_audio][a2][calibration][run]") {
    namespace fs = std::filesystem;
    const auto folder =
        fs::temp_directory_path() / ("a2-record-" + std::to_string(std::random_device{}()));
    REQUIRE(fs::create_directory(folder));
    const auto at = [&](const char* name) { return (folder / name).string(); };
    const auto read = [](const std::string& path) {
        std::ifstream file(path);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    REQUIRE(save_file(at("record.json"), "old"));
    fs::create_symlink(at("record.json"), at("link.json"));
    fs::create_hard_link(at("record.json"), at("hard.json"));
    CHECK(same_file(at("record.json"), at("record.json")));
    CHECK(same_file(at("record.json"), at("./record.json")));
    CHECK(same_file(at("record.json"), at("link.json")));
    CHECK(same_file(at("record.json"), at("hard.json")));
    CHECK(same_file(at("new.json"), at("../") + folder.filename().string() + "/new.json"));
    CHECK_FALSE(same_file(at("record.json"), at("report.json")));
    CHECK_FALSE(same_file(at("new.json"), at("report.json")));

    // A write that cannot finish keeps the old record and leaves nothing behind.
    fs::create_directory(at("folder"));
    CHECK_FALSE(save_file(at("folder"), "new"));
    CHECK_FALSE(save_file(at("missing/record.json"), "new"));
    CHECK(read(at("record.json")) == "old\n");
    CHECK(std::distance(fs::directory_iterator(folder), {}) == 4);
    REQUIRE(save_file(at("record.json"), "new"));
    CHECK(read(at("record.json")) == "new\n");

    // An old record can have the name that saving the report writes to first.
    REQUIRE(save_file(at("report.json.partial-0"), "old"));
    CHECK_FALSE(same_file(at("report.json.partial-0"), at("report.json")));
    REQUIRE(save_file(at("report.json"), "report"));
    CHECK(read(at("report.json")) == "report\n");
    CHECK(read(at("report.json.partial-0")) == "old\n");
    // Also when the save then fails, and when the name is a link.
    REQUIRE(save_file(at("folder.partial-0"), "old"));
    CHECK_FALSE(save_file(at("folder"), "new"));
    CHECK(read(at("folder.partial-0")) == "old\n");
    fs::create_symlink(at("record.json"), at("linked.json.partial-0"));
    REQUIRE(save_file(at("linked.json"), "report"));
    CHECK(read(at("record.json")) == "new\n");
    CHECK(std::distance(fs::directory_iterator(folder), {}) == 9);
    fs::remove_all(folder);
}

TEST_CASE("The calibration run measures the real A2 session",
          "[gpu_audio][a2][calibration][run][physical]") {
    const auto kind = GENERATE(GpuA2Kind::Lite, GpuA2Kind::Full);
    CAPTURE(static_cast<int>(kind));
    constexpr std::uint64_t kQuanta = 64;
    const ModelFixture model(kind == GpuA2Kind::Lite ? detail::A2Kind::kLite
                                                     : detail::A2Kind::kFull);
    const ExpectedOutput expected[] = {{model, 0, kQuanta}, {model, 1, kQuanta}};
    std::vector<std::unique_ptr<Engine>> engines;
    std::vector<std::unique_ptr<Reference>> references;
    std::vector<Stream> streams;
    // Sequences start at zero, so every run needs new sessions.
    const auto start = [&] {
        streams.clear();
        engines.clear();
        references.clear();
        for (const auto& stream : expected) {
            auto made = make_session_engine(kind, model);
            if (!made.engine) {
                const auto* required = std::getenv("PULP_GPU_A2_REQUIRE_PHYSICAL");
                if (required != nullptr && required[0] == '1')
                    FAIL("physical A2 was requested: " << made.refusal);
                SKIP(made.refusal);
            }
            engines.push_back(std::move(made.engine));
            references.push_back(stream.replay());
            streams.push_back({engines.back().get(), references.back().get()});
        }
    };
    start();
    const auto facts = engines[0]->facts();
    CHECK(facts.real_gpu);
    CHECK(facts.imported_memory);
    CHECK(facts.target.program_sha256.size() == 64);
    CHECK_FALSE(facts.target.gpu_name.empty());
    CHECK(engines[1]->facts() == facts);

    SteadyClock clock;
    const auto speed = run_back_to_back(streams, kQuanta, kSlots, 1e-4f, clock);
    CHECK(speed.error.empty());
    CHECK(speed.failed == 0);
    CHECK(speed.quanta == 2 * kQuanta);

    // A busy machine may miss a deadline here, so only the output is checked.
    start();
    const std::vector<CellResult> cells{
        run_paced_cell({.lead_quanta = kLead, .measured_quanta = kQuanta}, streams, clock)};
    INFO("paced run: " << cells[0]->error << " late " << cells[0]->late);
    CHECK(cells[0]->invalid == 0);
    CHECK(cells[0]->quanta() != 0);
    CHECK(cells[0]->facts == facts);
    // A build without a clean source stamp must not produce a record. With one,
    // the product knows this machine again, but wants far more samples.
    const auto record = write_record(facts, cells, "test");
    if (detail::a2_source_stamp().modified) {
        CHECK(record.json.empty());
        CHECK(record.refusal == "modified SDK");
    } else if (cells[0]->passed()) {
        const auto read = detail::read_a2_calibration(record.json);
        REQUIRE(read.record);
        const auto refusal = [&](const detail::A2CalibrationRecord& known) {
            return detail::a2_calibration_refusal(&known, facts.target, cells[0]->host,
                                                  1'000'000'000);
        };
        CHECK(refusal(*read.record) == GpuA2Refusal::HostCellNotMeasured);
        auto with_single = *read.record;
        with_single.cells.push_back(with_single.cells[0]);
        with_single.cells.back().host.instances = 1;
        CHECK(refusal(with_single) == GpuA2Refusal::TooFewSamples);
    }
}
