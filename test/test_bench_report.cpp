#include "support/bench_fixture.hpp"
#include <catch2/catch_test_macros.hpp>

using namespace pulp::bench;
TEST_CASE("Bench report reproduces identical bytes from stored rows", "[bench-report]") {
    bench_fixture::Harness h;
    REQUIRE(run_chunk(h.batch, h.hooks()).exit_code == 0);
    std::string error;
    auto plan = parse_plan(plan_json(h.batch.plan), error);
    INFO(error);
    REQUIRE(plan);
    auto restored = replay(*plan, h.journal, error);
    INFO(error);
    REQUIRE(restored);
    const auto original = make_report(h.batch), repeated = make_report(*restored);
    REQUIRE(original.exit_code == 0);
    REQUIRE(original.json == repeated.json);
    REQUIRE(original.markdown == repeated.markdown);
    REQUIRE(original.json.find("pulp.bench.ab.v1") != std::string::npos);
    REQUIRE(original.markdown.find("worse") != std::string::npos);
}
TEST_CASE("Bench report rejects torn journals duplicate pairs and altered gate acceptance",
          "[bench-report]") {
    bench_fixture::Harness h;
    REQUIRE(run_chunk(h.batch, h.hooks()).exit_code == 0);
    std::string error;
    REQUIRE_FALSE(replay(h.batch.plan, h.journal.substr(0, h.journal.size() - 1), error));
    const auto& chunk = h.batch.chunks[0];
    auto duplicate = chunk_begin_json(chunk);
    duplicate += row_json(chunk.id, chunk.rows[0]);
    duplicate += row_json(chunk.id, chunk.rows[0]);
    REQUIRE_FALSE(replay(h.batch.plan, duplicate, error));
    auto bad = chunk.rows[0];
    bad.after.load = 900;
    REQUIRE_FALSE(replay(h.batch.plan, chunk_begin_json(chunk) + row_json(chunk.id, bad), error));
    REQUIRE_FALSE(parse_plan(plan_json(h.batch.plan) + "false", error));
    REQUIRE_FALSE(parse_worker("[]", error));
}
TEST_CASE("Bench incomplete chunks contribute no samples and can be replayed", "[bench-report]") {
    bench_fixture::Harness h;
    auto hooks = h.hooks();
    REQUIRE(run_chunk(h.batch, hooks).finished);
    const auto& chunk = h.batch.chunks.front();
    std::string interrupted = chunk_begin_json(chunk) + row_json(chunk.id, chunk.rows[0]);
    std::string error;
    auto batch = replay(h.batch.plan, interrupted, error);
    INFO(error);
    REQUIRE(batch);
    REQUIRE(batch->chunks[0].status == "interrupted");
    h.batch = *batch;
    h.journal = interrupted;
    REQUIRE(run_chunk(h.batch, h.hooks()).finished);
    auto resumed = replay(h.batch.plan, h.journal, error);
    INFO(error);
    REQUIRE(resumed);
    REQUIRE(make_report(*resumed).exit_code == 0);
}
TEST_CASE("Bench replay keeps a superseded open chunk interrupted and sample-free",
          "[bench-report]") {
    bench_fixture::Harness h;
    REQUIRE(run_chunk(h.batch, h.hooks()).finished);
    const auto& chunk = h.batch.chunks.front();
    // An interrupted chunk followed by a resume begin is the designed resume journal.
    // The earlier chunk must stay "interrupted" (never sealed) and contribute no samples.
    h.journal = chunk_begin_json(chunk) + row_json(chunk.id, chunk.rows[0]);
    std::string error;
    auto interrupted = replay(h.batch.plan, h.journal, error);
    INFO(error);
    REQUIRE(interrupted);
    h.batch = *interrupted;
    REQUIRE(run_chunk(h.batch, h.hooks()).finished);
    auto resumed = replay(h.batch.plan, h.journal, error);
    INFO(error);
    REQUIRE(resumed);
    REQUIRE(resumed->chunks.size() == 2);
    REQUIRE(resumed->chunks[0].status == "interrupted");
    REQUIRE(resumed->chunks[1].status == "complete");
    // A second begin that does not resume at the open chunk's cursor is still rejected.
    auto wrong = resumed->chunks[1];
    wrong.id = 5;
    REQUIRE_FALSE(replay(h.batch.plan, chunk_begin_json(chunk) + chunk_begin_json(wrong), error));
}
TEST_CASE("Bench unequal output qualifies every CPU verdict", "[bench-report]") {
    bench_fixture::Harness h;
    auto hooks = h.hooks();
    hooks.worker = [](const auto& p, const auto& r) {
        auto w = bench_fixture::worker(p, r);
        if (r.control == "comparison" && r.side == 'B') {
            w.output_hash = "different";
            w.equivalent = false;
        }
        return w;
    };
    REQUIRE(run_chunk(h.batch, hooks).finished);
    const auto report = make_report(h.batch);
    REQUIRE(report.markdown.find("**Unequal work:**") < report.markdown.find("## cpu"));
    REQUIRE(report.json.find("unequal work") != std::string::npos);
}

TEST_CASE("Bench replay enforces control-first ABBA rather than trusting row labels",
          "[bench-report]") {
    bench_fixture::Harness h;
    REQUIRE(run_chunk(h.batch, h.hooks()).finished);
    const auto& chunk = h.batch.chunks[0];
    auto bad = chunk.rows[0];
    bad.request.side = 'B';
    std::string error;
    REQUIRE_FALSE(replay(h.batch.plan, chunk_begin_json(chunk) + row_json(0, bad), error));
    bad = chunk.rows[120];
    REQUIRE_FALSE(replay(h.batch.plan, chunk_begin_json(chunk) + row_json(0, bad), error));
}

TEST_CASE("Bench tail verdicts require calls on both sides of every run", "[bench-report]") {
    bench_fixture::Harness h;
    auto hooks = h.hooks();
    hooks.worker = [](const auto& p, const auto& r) {
        auto w = bench_fixture::worker(p, r);
        if (r.control == "comparison" && r.side == 'A' && r.pair == 0)
            for (auto& s : w.samples)
                if (s.metric == "cpu.call_p99")
                    s.calls = 9999;
        return w;
    };
    REQUIRE(run_chunk(h.batch, hooks).finished);
    auto report = make_report(h.batch);
    REQUIRE(report.exit_code == 0);
    REQUIRE(report.markdown.find("descriptive-only") != std::string::npos);
}

TEST_CASE("Bench fairness-only report exits 0 after a successful fairness capture",
          "[bench-report]") {
    bench_fixture::Harness h;
    h.batch.plan.fairness_only = true;
    REQUIRE(run_chunk(h.batch, h.hooks()).finished);
    const auto report = make_report(h.batch);
    REQUIRE(report.exit_code == 0);
}

TEST_CASE("Bench controls-only report exits 0 when every control passes", "[bench-report]") {
    bench_fixture::Harness h;
    h.batch.plan.controls_only = true;
    const auto run = run_chunk(h.batch, h.hooks());
    REQUIRE(run.finished);
    REQUIRE(run.exit_code == 0);
    const auto report = make_report(h.batch);
    REQUIRE(report.exit_code == 0);
}

TEST_CASE("Bench report exits 2 when a chunk ended in error in every report mode",
          "[bench-report]") {
    for (int mode = 0; mode < 3; ++mode) {
        bench_fixture::Harness h;
        h.batch.plan.controls_only = mode == 1;
        h.batch.plan.fairness_only = mode == 2;
        auto hooks = h.hooks();
        hooks.worker = [](const auto&, const auto&) -> pulp::bench::WorkerResult {
            throw std::runtime_error("worker error");
        };
        REQUIRE(run_chunk(h.batch, hooks).exit_code == 2);
        REQUIRE(h.batch.chunks.back().status == "error");
        REQUIRE(make_report(h.batch).exit_code == 2);
        // The sealed journal replays to the same exit status.
        std::string error;
        auto replayed = replay(h.batch.plan, h.journal, error);
        INFO(error);
        REQUIRE(replayed);
        REQUIRE(make_report(*replayed).exit_code == 2);
    }
}
