#include "support/bench_fixture.hpp"
#include <catch2/catch_test_macros.hpp>
#include <stdexcept>

using namespace pulp::bench;
TEST_CASE("Bench ABBA order is global and controls precede comparisons", "[bench-coordinator]") {
    REQUIRE(pair_schedule(0, 0, "comparison")[0].side == 'A');
    REQUIRE(pair_schedule(0, 0, "comparison")[1].side == 'B');
    REQUIRE(pair_schedule(0, 1, "comparison")[0].side == 'B');
    REQUIRE(pair_schedule(0, 1, "comparison")[1].side == 'A');
    bench_fixture::Harness h;
    auto result = run_chunk(h.batch, h.hooks());
    REQUIRE(result.exit_code == 0);
    REQUIRE(result.finished);
    REQUIRE(h.acquires == 1);
    REQUIRE(h.releases == 1);
    const auto& rows = h.batch.chunks[0].rows;
    REQUIRE(rows.size() == 180);
    REQUIRE(rows[0].request.control == "aa");
    REQUIRE(rows[60].request.control == "cpu");
    REQUIRE(rows[120].request.control == "comparison");
    REQUIRE(rows[122].request.side == 'B');
}
TEST_CASE("Bench quiet gate drops a run and its positive control passes", "[bench-coordinator]") {
    bench_fixture::Harness h;
    auto hooks = h.hooks();
    int reads = 0;
    hooks.gate = [&] {
        auto g = bench_fixture::quiet();
        if (++reads == 2)
            g.load = 100;
        return g;
    };
    REQUIRE(run_chunk(h.batch, hooks).exit_code == 0);
    REQUIRE_FALSE(h.batch.chunks[0].rows[0].accepted);
    REQUIRE(h.batch.chunks[0].rows[1].accepted);
    REQUIRE(h.runs == 181);
    REQUIRE(h.releases == 1);
}
TEST_CASE("Bench repeated bad gates void the chunk without launching a worker",
          "[bench-coordinator]") {
    bench_fixture::Harness h;
    auto hooks = h.hooks();
    hooks.gate = [] {
        auto g = bench_fixture::quiet();
        g.load = 99;
        return g;
    };
    REQUIRE(run_chunk(h.batch, hooks).exit_code == 1);
    REQUIRE(h.runs == 0);
    REQUIRE(h.releases == 1);
    REQUIRE(h.batch.chunks[0].rows.size() == 3);
    REQUIRE(make_report(h.batch).markdown.find("Verdict tables withheld") != std::string::npos);
    REQUIRE(run_chunk(h.batch, hooks).exit_code == 1);
    REQUIRE(h.acquires == 1);
    REQUIRE(gate_failures({}, bench_fixture::quiet()).empty());
    REQUIRE_FALSE(gate_failures({}, {}).empty());
}
TEST_CASE("Bench blind plant voids controls before comparisons", "[bench-coordinator]") {
    bench_fixture::Harness h;
    auto hooks = h.hooks();
    hooks.worker = [&](const auto& p, const auto& r) {
        ++h.runs;
        return bench_fixture::worker(p, r, false);
    };
    REQUIRE(run_chunk(h.batch, hooks).exit_code == 1);
    REQUIRE(h.runs == 120);
    REQUIRE(h.releases == 1);
    const auto report = make_report(h.batch);
    REQUIRE(report.exit_code == 1);
    REQUIRE(report.markdown.find("| Metric |") == std::string::npos);
}
TEST_CASE("Bench interrupted journal resumes from the last sealed pair", "[bench-coordinator]") {
    bench_fixture::Harness h;
    auto hooks = h.hooks();
    h.batch.plan.worker_timeout_ms = 1000;
    h.batch.plan.chunk_minutes = 1;
    hooks.worker = [&](const auto& p, const auto& r) {
        ++h.runs;
        if (r.control == "comparison")
            h.time += 1000;
        return bench_fixture::worker(p, r);
    };
    auto result = run_chunk(h.batch, hooks);
    REQUIRE(result.exit_code == 0);
    REQUIRE_FALSE(result.finished);
    REQUIRE(h.batch.chunks[0].next_pair > 0);
    REQUIRE(h.batch.chunks[0].next_pair < 30);
    const auto cursor = h.batch.chunks[0].next_pair;
    std::string error;
    auto restored = replay(h.batch.plan, h.journal, error);
    INFO(error);
    REQUIRE(restored);
    h.batch = *restored;
    auto clean_hooks = h.hooks();
    REQUIRE(run_chunk(h.batch, clean_hooks).finished);
    REQUIRE(h.acquires == 2);
    REQUIRE(h.releases == 2);
    const auto& resumed = h.batch.chunks.back().rows;
    REQUIRE(resumed[120].request.pair == cursor);
    REQUIRE(resumed[120].request.side == (cursor % 2 ? 'B' : 'A'));
}
TEST_CASE("Bench releases its chunk lease on worker and persistence errors",
          "[bench-coordinator]") {
    bench_fixture::Harness h;
    auto hooks = h.hooks();
    hooks.worker = [](const Plan&, const Request&) -> WorkerResult {
        throw std::runtime_error("worker error");
    };
    REQUIRE(run_chunk(h.batch, hooks).exit_code == 2);
    REQUIRE(h.releases == 1);
    bench_fixture::Harness full;
    auto failed_io = full.hooks();
    failed_io.append = [](const auto&) { return false; };
    REQUIRE(run_chunk(full.batch, failed_io).exit_code == 2);
    REQUIRE(full.releases == 1);
}

TEST_CASE("Bench rejects unavailable workers and releases an acquired lease",
          "[bench-coordinator]") {
    bench_fixture::Harness h;
    auto hooks = h.hooks();
    hooks.worker = [](const Plan&, const Request&) {
        WorkerResult w;
        w.exit_code = 3;
        w.reason = "counter unavailable";
        return w;
    };
    REQUIRE(run_chunk(h.batch, hooks).exit_code == 3);
    REQUIRE(h.releases == 1);
    bench_fixture::Harness denied;
    auto locked = denied.hooks();
    locked.acquire = [] { return false; };
    REQUIRE(run_chunk(denied.batch, locked).exit_code == 1);
    REQUIRE(denied.releases == 0);
    REQUIRE(denied.runs == 0);
    REQUIRE(make_report(denied.batch).exit_code == 1);
}

TEST_CASE("Bench each configuration has its own control-first chunk", "[bench-coordinator]") {
    bench_fixture::Harness h;
    h.batch.plan.configs.push_back({96000, 128});
    REQUIRE_FALSE(run_chunk(h.batch, h.hooks()).finished);
    REQUIRE(h.batch.chunks[0].next_pair == 30);
    REQUIRE(run_chunk(h.batch, h.hooks()).finished);
    REQUIRE(h.batch.chunks[1].rows[0].request.config == 1);
    REQUIRE(h.batch.chunks[1].rows[0].request.control == "aa");
    REQUIRE(h.acquires == 2);
    REQUIRE(h.releases == 2);
    std::string error;
    REQUIRE(replay(h.batch.plan, h.journal, error));
}

TEST_CASE("Bench delay stall and occlusion controls reject disabled plants",
          "[bench-coordinator]") {
    auto p = bench_fixture::plan();
    p.suites = {"startup", "deadline", "editor"};
    p.allow_onscreen = true;
    Chunk chunk;
    for (const auto& control : required_controls(p))
        for (int pair = 0; pair < p.pairs; ++pair)
            for (auto request : pair_schedule(0, pair, control)) {
                Row row;
                row.request = request;
                row.accepted = true;
                row.worker.exit_code = 0;
                row.worker.visible_throughout = true;
                row.worker.input_idle_throughout = true;
                for (const auto& m : metric_catalog(p.suites)) {
                    Sample s;
                    s.metric = m.id;
                    s.value = m.event ? 0 : 100;
                    if (request.side == 'B') {
                        if (control == "startup-delay" && m.id.ends_with(".instantiate"))
                            s.value = 120;
                        if (control == "editor-delay" && m.id == "editor.first_frame")
                            s.value = 120;
                        if (control == "stall" && m.id == "deadline.miss") {
                            s.value = 1;
                            s.misses = 3;
                            s.planted_stalls = 3;
                        }
                        if (control == "occluded" && m.id == "editor.cpu") {
                            s.value = 50;
                            row.worker.visible_throughout = false;
                        }
                    }
                    row.worker.samples.push_back(s);
                }
                chunk.rows.push_back(row);
            }
    auto checks = evaluate_controls(p, chunk);
    REQUIRE_FALSE(checks.empty());
    for (const auto& check : checks) {
        INFO(check.control + " / " + check.metric + ": " + check.observed);
        REQUIRE(check.status == "pass");
    }
    for (const auto& plant : {"startup-delay", "editor-delay", "stall", "occluded"}) {
        auto broken = chunk;
        for (auto& row : broken.rows)
            if (row.request.control == plant && row.request.side == 'B')
                for (auto& s : row.worker.samples) {
                    if (s.metric == "deadline.miss")
                        s.misses = 1; // Nonzero but fewer than the three plants.
                    else
                        s.value = 100;
                }
        checks = evaluate_controls(p, broken);
        REQUIRE(std::any_of(checks.begin(), checks.end(), [&](const auto& c) {
            return c.control == plant && c.status == "blind";
        }));
    }
}

TEST_CASE("Bench does not seal a chunk whose begin record was never persisted",
          "[bench-coordinator]") {
    const auto journal_has_end = [](const std::string& journal) {
        return journal.find("\"end\"") != std::string::npos;
    };
    bench_fixture::Harness acquire_throws;
    auto hooks = acquire_throws.hooks();
    hooks.acquire = []() -> bool { throw std::runtime_error("lease error"); };
    REQUIRE(run_chunk(acquire_throws.batch, hooks).exit_code == 2);
    REQUIRE(acquire_throws.journal.empty());

    bench_fixture::Harness append_throws;
    auto failing = append_throws.hooks();
    failing.append = [](const auto&) -> bool { throw std::runtime_error("disk error"); };
    REQUIRE(run_chunk(append_throws.batch, failing).exit_code == 2);
    REQUIRE(append_throws.releases == 1);
    REQUIRE_FALSE(journal_has_end(append_throws.journal));
}

TEST_CASE("Bench worker requests validate plan bounds and control identity",
          "[bench-coordinator]") {
    bench_fixture::Harness harness;
    Request request{0, 0, 'A', "cpu", 500};
    std::string error;
    const auto parsed = parse_request(request_json(harness.batch.plan, request), error);
    REQUIRE(parsed);
    CHECK(parsed->second.control == "cpu");
    CHECK(parsed->second.side == 'A');
    request.config = static_cast<int>(harness.batch.plan.configs.size());
    CHECK_FALSE(parse_request(request_json(harness.batch.plan, request), error));
    request.config = -1;
    CHECK_FALSE(parse_request(request_json(harness.batch.plan, request), error));
    request.config = 0;
    request.pair = -1;
    CHECK_FALSE(parse_request(request_json(harness.batch.plan, request), error));
    request.pair = 0;
    request.control = "unknown";
    CHECK_FALSE(parse_request(request_json(harness.batch.plan, request), error));
    request.control = "aa";
    request.side = 'Z';
    CHECK_FALSE(parse_request(request_json(harness.batch.plan, request), error));
    request.side = 'A';
    request.timeout_ms = harness.batch.plan.worker_timeout_ms + 1;
    CHECK_FALSE(parse_request(request_json(harness.batch.plan, request), error));
}
