// settle_first_frame(): evaluates a pending document and runs its settle
// rounds back to back, within the round cap and the time budget.

#include <pulp/vellum/first_frame_settle.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <string>

namespace {

struct FakeSession {
    bool pending = false;
    bool load_ok = true;
    int rounds_owed = 0; // settle rounds left; -1 settles forever
    int loads = 0;
    int settling_calls = 0;
    bool document_load_pending() const {
        return pending;
    }
    bool complete_pending_load(std::string* error) {
        ++loads;
        pending = false;
        if (!load_ok && error)
            *error = "document threw";
        return load_ok;
    }
    bool settling() {
        ++settling_calls;
        return rounds_owed != 0;
    }
    void serve_round() {
        if (rounds_owed > 0)
            --rounds_owed;
    }
};

struct FakeClock {
    using duration = std::chrono::steady_clock::duration;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::steady_clock::time_point;
    static constexpr bool is_steady = true;
    static inline time_point t{};
    static time_point now() {
        return t;
    }
};

} // namespace

using pulp::vellum::FirstFrameSettleBounds;
using pulp::vellum::settle_first_frame;

TEST_CASE("first-frame settle evaluates a pending document, then runs its rounds",
          "[pulp-vellum][first-frame]") {
    FakeSession s;
    s.pending = true;
    s.rounds_owed = 3;
    int pumps = 0;
    const auto r = settle_first_frame(s, [&] {
        ++pumps;
        s.serve_round();
        return true;
    });
    CHECK(s.loads == 1);
    CHECK(r.completed_pending_load);
    CHECK_FALSE(r.load_failed);
    CHECK(r.rounds == 3);
    CHECK(pumps == 3);
    CHECK_FALSE(r.rounds_exhausted);
    CHECK_FALSE(r.budget_exhausted);
}

TEST_CASE("first-frame settle does nothing for a settled document", "[pulp-vellum][first-frame]") {
    FakeSession s;
    int pumps = 0;
    const auto r = settle_first_frame(s, [&] {
        ++pumps;
        return true;
    });
    CHECK(s.loads == 0);
    CHECK_FALSE(r.completed_pending_load);
    CHECK(r.rounds == 0);
    CHECK(pumps == 0);
}

TEST_CASE("first-frame settle stops at the round cap", "[pulp-vellum][first-frame]") {
    FakeSession s;
    s.rounds_owed = -1;
    int pumps = 0;
    const auto r = settle_first_frame(s, [&] {
        ++pumps;
        return true;
    });
    CHECK(r.rounds == 8);
    CHECK(pumps == 8);
    CHECK(r.rounds_exhausted);
    CHECK_FALSE(r.budget_exhausted);

    FakeSession none;
    none.rounds_owed = -1;
    int none_pumps = 0;
    const auto zero = settle_first_frame(
        none,
        [&] {
            ++none_pumps;
            return true;
        },
        FirstFrameSettleBounds{0, std::chrono::milliseconds{120}});
    CHECK(zero.rounds == 0);
    CHECK(none_pumps == 0);
    CHECK(zero.rounds_exhausted);
}

TEST_CASE("first-frame settle stops at the time budget", "[pulp-vellum][first-frame]") {
    FakeClock::t = {};
    int pumps = 0;
    auto pump = [&] {
        ++pumps;
        FakeClock::t += std::chrono::milliseconds{50};
        return true;
    };
    // The evaluation itself is outside the budget: advance the clock inside
    // the load and check the rounds still get their full 120 ms.
    struct SlowLoad : FakeSession {
        bool complete_pending_load(std::string* error) {
            FakeClock::t += std::chrono::milliseconds{500};
            return FakeSession::complete_pending_load(error);
        }
    } slow;
    slow.pending = true;
    slow.rounds_owed = -1;
    const auto r = settle_first_frame<SlowLoad, decltype(pump)&, FakeClock>(slow, pump, {});
    // Rounds start at +0, +50 and +100 ms; the fourth would start at +150.
    CHECK(r.rounds == 3);
    CHECK(pumps == 3);
    CHECK(r.budget_exhausted);
    CHECK_FALSE(r.rounds_exhausted);
}

TEST_CASE("first-frame settle reports a document that fails to load",
          "[pulp-vellum][first-frame]") {
    FakeSession s;
    s.pending = true;
    s.load_ok = false;
    const auto r = settle_first_frame(s, [] { return true; });
    CHECK(r.completed_pending_load);
    CHECK(r.load_failed);
    CHECK(r.error == "document threw");
    CHECK(r.rounds == 0);
}

TEST_CASE("first-frame settle stops when the pump closes the editor",
          "[pulp-vellum][first-frame]") {
    FakeSession s;
    s.rounds_owed = -1;
    int pumps = 0;
    const auto r = settle_first_frame(s, [&] {
        ++pumps;
        return false;
    });
    CHECK(pumps == 1);
    CHECK(r.rounds == 1);
    CHECK(r.stopped_by_pump);
    // The session is not asked anything after the pump said stop.
    CHECK(s.settling_calls == 1);
}

TEST_CASE("first-frame settle stops when evaluating the document closed the editor",
          "[pulp-vellum][first-frame]") {
    FakeSession s;
    s.pending = true;
    s.rounds_owed = -1;
    int pumps = 0;
    const auto r = settle_first_frame(
        s,
        [&] {
            ++pumps;
            return true;
        },
        FirstFrameSettleBounds{}, [] { return false; });
    CHECK(s.loads == 1);
    CHECK(pumps == 0);
    CHECK(r.stopped_by_pump);
}

// Run alone, with PULP_VELLUM_FIRST_FRAME_SETTLE_ROUNDS=0 set by its ctest
// registration: the override is read once per process, so it needs its own.
TEST_CASE("the round cap comes from PULP_VELLUM_FIRST_FRAME_SETTLE_ROUNDS",
          "[.settle-rounds-env]") {
    const char* value = std::getenv("PULP_VELLUM_FIRST_FRAME_SETTLE_ROUNDS");
    REQUIRE(value != nullptr);
    REQUIRE(std::string(value) == "0");
    const auto bounds = pulp::vellum::first_frame_settle_bounds();
    CHECK(bounds.max_rounds == 0);
    FakeSession s;
    s.pending = true;
    s.rounds_owed = -1;
    int pumps = 0;
    const auto r = settle_first_frame(
        s,
        [&] {
            ++pumps;
            return true;
        },
        bounds);
    CHECK(s.loads == 1);
    CHECK(pumps == 0);
    CHECK(r.rounds_exhausted);
}
