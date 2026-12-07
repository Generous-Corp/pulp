#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <limits>
#include <pulp/bench/bench.hpp>

using namespace pulp::bench;
TEST_CASE("Bench paired bootstrap detects a planted ten percent shift", "[bench-statistics]") {
    std::vector<Pair> pairs;
    for (int i = 0; i < 30; ++i)
        pairs.push_back({100.0 + i, 1.1 * (100.0 + i)});
    auto estimate = paired_bootstrap(pairs, 42);
    REQUIRE(estimate);
    REQUIRE(estimate->ratio == Catch::Approx(1.1));
    REQUIRE(verdict(*estimate, estimate->p, .05) == "worse");
    // Removing the plant must collapse the signal on the same instrument.
    for (auto& pair : pairs)
        pair.b = pair.a;
    estimate = paired_bootstrap(pairs, 42);
    REQUIRE(estimate);
    REQUIRE(verdict(*estimate, estimate->p, .05) == "same");
}
TEST_CASE("Bench high variance is inconclusive and pairing survives drift", "[bench-statistics]") {
    std::vector<Pair> pairs;
    for (int i = 0; i < 30; ++i)
        pairs.push_back({100.0 + i, (100.0 + i) * (i % 2 ? .5 : 1.8)});
    auto estimate = paired_bootstrap(pairs, 42);
    REQUIRE(estimate);
    REQUIRE(verdict(*estimate, estimate->p, .05) == "inconclusive");
    for (auto& pair : pairs)
        pair.b = pair.a * .9;
    estimate = paired_bootstrap(pairs, 42);
    REQUIRE(estimate);
    REQUIRE(verdict(*estimate, estimate->p, .05) == "better");
    auto higher = paired_bootstrap(pairs, 42, false);
    REQUIRE(higher);
    REQUIRE(verdict(*higher, higher->p, .05) == "worse");
}
TEST_CASE("Bench Holm correction is monotone and restores original order", "[bench-statistics]") {
    const std::vector<double> p{.01, .04, .03};
    const auto adjusted = holm_adjust(p);
    REQUIRE(adjusted[0] == Catch::Approx(.03));
    REQUIRE(adjusted[1] == Catch::Approx(.06));
    REQUIRE(adjusted[2] == Catch::Approx(.06));
}
TEST_CASE("Bench bootstrap has deterministic seed and refuses invalid ratios",
          "[bench-statistics]") {
    std::vector<Pair> pairs;
    for (int i = 0; i < 31; ++i)
        pairs.push_back({100.0, 100.0 + i});
    auto a = paired_bootstrap(pairs, 91), b = paired_bootstrap(pairs, 91);
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(a->ci.lower == b->ci.lower);
    REQUIRE(a->ci.upper == b->ci.upper);
    REQUIRE_FALSE(paired_bootstrap({}, 91));
    pairs[0].a = 0;
    REQUIRE_FALSE(paired_bootstrap(pairs, 91));
    pairs[0].a = std::numeric_limits<double>::quiet_NaN();
    REQUIRE_FALSE(paired_bootstrap(pairs, 91));
    REQUIRE(paired_bootstrap(std::vector<Pair>(30, {0, 0}), 91)->ratio == 1);
}
TEST_CASE("Bench event exact test counts paired binary runs", "[bench-statistics]") {
    auto zero = exact_events(std::vector<Pair>(30, {0, 0}));
    REQUIRE(zero);
    REQUIRE(zero->p == 1);
    REQUIRE(zero->n == 30);
    auto all = exact_events(std::vector<Pair>(30, {0, 1}));
    REQUIRE(all);
    REQUIRE(all->b_events == 30);
    REQUIRE(all->p == Catch::Approx(2.0 / 1073741824.0));
    REQUIRE_FALSE(exact_events(std::vector<Pair>(30, {0, 9})));
    // Concordant events are not evidence of a difference.
    auto both = exact_events(std::vector<Pair>(30, {1, 1}));
    REQUIRE(both);
    REQUIRE(both->p == 1);
}

TEST_CASE("Bench memory summaries refuse a scalar and require both observation windows",
          "[bench-statistics]") {
    REQUIRE_FALSE(summarize_memory(std::vector<MemoryPoint>{{0, 100, true}}));
    std::vector<MemoryPoint> points;
    for (int i = 0; i <= 100; ++i)
        points.push_back({i * 100.0, i < 20 ? 200.0 : 100.0, true});
    REQUIRE_FALSE(summarize_memory(points));
    for (int i = 101; i <= 201; ++i)
        points.push_back({i * 100.0, 50.0, false});
    auto summary = summarize_memory(points);
    REQUIRE(summary);
    REQUIRE(summary->peak == 200);
    REQUIRE(summary->settled == 100);
    REQUIRE(summary->settle_time_ms == 2000);
    REQUIRE(summary->released == 50);
    points[150].time_ms += 1000;
    REQUIRE_FALSE(summarize_memory(points));
}
