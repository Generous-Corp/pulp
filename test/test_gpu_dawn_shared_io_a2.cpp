#include "detail/dawn_shared_io_provider.hpp"
#include "detail/shared_io_arena.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>

#include "support/gpu_device_expectation.hpp"

#ifndef PULP_GPU_AUDIO_EXPECTED_DAWN_SHA
#define PULP_GPU_AUDIO_EXPECTED_DAWN_SHA ""
#endif

using namespace pulp::gpu_audio::detail;

namespace {
TEST_CASE("Dawn pops all reset scopes before waiting and caps sleep at the deadline",
          "[gpu_audio][shared_io][a2][dawn][a2-reset-wait]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    // Model the cost of ProcessEvents separately from the requested sleep.
    constexpr auto wait = [](unsigned ready_after, Clock::duration budget, bool hold = false) {
        struct Run {
            Clock::time_point now{};
            unsigned pops = 0;
            unsigned pending = 0;
            unsigned held_pop = 0;
            unsigned pops_at_first_pump = 0;
            unsigned pumps = 0;
            unsigned sleeps = 0;
            bool completed = false;
        } run;
        const auto pump = [&] {
            if (run.pumps == 0)
                run.pops_at_first_pump = run.pops;
            if (++run.pumps == ready_after)
                run.pending = run.held_pop ? 1u : 0u;
            run.now += 250us;
        };
        const auto sleep_until = [&](auto wake) {
            ++run.sleeps;
            run.now = wake;
        };
        const DawnCallbackWait callbacks{run.now + budget, pump, [&] { return run.now; },
                                         sleep_until};
        run.completed = callbacks.collect_error_scopes(
            [&](bool held) {
                ++run.pops;
                ++run.pending;
                if (held)
                    run.held_pop = run.pops;
            },
            [&] { return run.pending; }, hold);
        return run;
    };
    constexpr auto ready = wait(1, 2ms);
    STATIC_REQUIRE(ready.completed);
    STATIC_REQUIRE(ready.pops_at_first_pump == 3);
    STATIC_REQUIRE(ready.pumps == 1);
    STATIC_REQUIRE(ready.sleeps == 0);
    constexpr auto delayed = wait(1, 2ms, true);
    STATIC_REQUIRE_FALSE(delayed.completed);
    STATIC_REQUIRE(delayed.held_pop == 3);
    STATIC_REQUIRE(delayed.pending == 1);
    STATIC_REQUIRE(delayed.sleeps == 0);
    constexpr auto retry = wait(2, 2ms);
    STATIC_REQUIRE(retry.completed);
    STATIC_REQUIRE(retry.sleeps == 1);
    STATIC_REQUIRE(retry.now.time_since_epoch() == 1500us);
    constexpr auto timeout = wait(3, 2ms);
    STATIC_REQUIRE_FALSE(timeout.completed);
    STATIC_REQUIRE(timeout.pumps == 2);
    STATIC_REQUIRE(timeout.sleeps == 2);
    STATIC_REQUIRE(timeout.now.time_since_epoch() == 2ms);
    STATIC_REQUIRE(wait(2, 250us).sleeps == 0);
    STATIC_REQUIRE(wait(1, 0ns).pops == 3);
    STATIC_REQUIRE(wait(1, 0ns).pumps == 0);
    // A callback pump that runs past the budget cannot publish success.
    constexpr auto late_success = wait(1, 100us);
    STATIC_REQUIRE_FALSE(late_success.completed);
    STATIC_REQUIRE(late_success.pumps == 1);
}

TEST_CASE("Dawn A2 host scope-storage failure is separate from device OOM",
          "[gpu_audio][shared_io][a2][dawn][a2-reset-wait]") {
    const auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .fault = DawnSharedIoProvider::Fault::HostAllocationFailure,
    });
    CHECK_FALSE(created.provider);
    CHECK(created.availability == DawnSharedIoProvider::Availability::Failed);
}

} // namespace

TEST_CASE("An ordinary staged terminal cannot publish cached success after device loss",
          "[gpu_audio][shared_io][dawn][fault][a2-expired-drain]") {
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn staged provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    auto& provider = *created.provider;
    SharedIoArenaProvider::SlotResources resources{};
    REQUIRE(provider.create_slot(0, 256, 256, resources));
    auto inbox = std::make_shared<SharedIoTerminalInbox>();
    REQUIRE(inbox->prepare(1));
    SharedIoArenaProvider::SlotToken token{
        .slot = 0, .preparation_epoch = 1, .stream_sequence = 1, .slot_generation = 1};
    REQUIRE(inbox->reserve(token));
    REQUIRE(provider.submit(resources, token, inbox));
    const auto held = inbox->try_claim(0);
    REQUIRE(held.claim);
    for (unsigned i = 0; i < 400 && !provider.stats().terminal_busy_retries; ++i) {
        provider.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(provider.stats().terminal_busy_retries > 0);
    provider.set_drain_budget_ns(2'000'000);
    REQUIRE_FALSE(provider.drain());
    REQUIRE(provider.device_lost());
    CHECK(provider.stats().retired_success == 0);
    auto stale = token;
    ++stale.slot_generation;
    REQUIRE(inbox->finish_claim(*held.claim, stale, SharedIoTerminalStatus::RetiredSuccess) ==
            SharedIoTerminalInbox::PushResult::Rejected);
    provider.set_drain_budget_ns(0);
    REQUIRE(provider.drain());
    SharedIoTerminalInbox::Record record;
    REQUIRE(inbox->try_pop(record));
    CHECK(record.token == token);
    CHECK(record.status == SharedIoTerminalStatus::RetiredFailed);
    CHECK_FALSE(inbox->try_pop(record));
    CHECK(provider.stats().retired_failure == 1);
    CHECK(provider.stats().retired_success == 0);
    provider.retire_slot(resources);
    REQUIRE(provider.drain());
    provider.destroy_slot(resources);
    CHECK_FALSE(resources.opaque);
}
