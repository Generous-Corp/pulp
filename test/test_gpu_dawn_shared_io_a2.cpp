#include "detail/a2_cpu_reference.hpp"
#include "detail/dawn_shared_io_a2_program.hpp"
#include "detail/dawn_shared_io_provider.hpp"
#include "detail/shared_io_arena.hpp"
#include "detail/shared_io_program_session.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "support/a2_golden_vectors.hpp"
#include "support/gpu_device_expectation.hpp"
#include "support/thread_progress.hpp"

#ifndef PULP_GPU_AUDIO_EXPECTED_DAWN_SHA
#define PULP_GPU_AUDIO_EXPECTED_DAWN_SHA ""
#endif

using namespace pulp::gpu_audio::detail;

namespace {
A2ProgramSpec make_spec(std::vector<float>& weights,
                        std::array<std::uint32_t, kA2LayerCount>& kernels,
                        std::array<std::uint32_t, kA2LayerCount>& dilations,
                        std::array<std::uint32_t, kA2LayerCount>& offsets,
                        A2Kind kind = A2Kind::kLite) {
    constexpr std::array<std::uint32_t, kA2LayerCount> ds{
        1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239};
    const auto channels = a2_channels(kind);
    std::uint32_t offset = channels;
    for (std::size_t i = 0; i < kA2LayerCount; ++i) {
        kernels[i] = i == 14 || i == 15 ? 15 : 6;
        dilations[i] = ds[i];
        offsets[i] = offset;
        offset += channels * channels * kernels[i] + channels * channels + 3 * channels;
    }
    weights.assign(a2_weight_count(kind), 0.0f);
    for (std::size_t i = 0; i < weights.size(); ++i)
        weights[i] = 0.0001f * static_cast<float>((i % 17) + 1);
    weights[offset + 16 * channels] = 0.125f;
    weights[offset + 16 * channels + 1] = 0.75f;
    return {.kind = kind,
            .sample_rate = 48000,
            .block_size = 64,
            .kernels = kernels,
            .dilations = dilations,
            .weights = weights,
            .offsets = {.layers = offsets, .head = offset, .scale = offset + 16 * channels + 1}};
}

void require_native_identity(const DawnSharedIoProvider& provider) {
    const auto identity = provider.provider_identity();
    const auto gate = gate_shared_io_provider_identity(identity);
    if (gate == SharedIoProviderIdentityGate::NativeRuntimeUnavailable)
        SKIP("A2 native runtime registry identity unavailable");
    REQUIRE(gate == SharedIoProviderIdentityGate::Authenticated);
    REQUIRE(identity.native_runtime_registry_id != 0);
    REQUIRE(identity.native_runtime_registry_id ==
            provider.adapter_identity().native_runtime_registry_id);
}

using StorageKind = SharedIoArenaProvider::StorageKind;

// Imported slots must share host pages with the device. Staged slots copy.
void require_storage(const DawnSharedIoProvider& provider, StorageKind kind, std::uint64_t slots) {
    const auto imports = kind == StorageKind::ImportedHostPointer ? 2 * slots : 0;
    REQUIRE(provider.stats().import_attempts == imports);
    REQUIRE(provider.stats().import_successes == imports);
}
} // namespace

namespace {
void check_dawn_a2_vectors(A2Kind kind, bool isolated_first_layer) {
    using namespace pulp::test::a2_golden;
    const auto storage = GENERATE(StorageKind::ImportedHostPointer, StorageKind::Staged);
    CAPTURE(static_cast<int>(storage));
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    auto spec = make_spec(weights, kernels, dilations, offsets, kind);
    spec.block_size = kFrames;
    if (isolated_first_layer)
        layer0::set_weights(weights, offsets[0], spec.offsets.head);
    REQUIRE(spec.sample_rate == 48000);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = storage,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 golden vectors unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto& provider = *created.provider;
    auto program = provider.make_a2_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(provider,
                          {.slots = 1,
                           .input_bytes_per_slot = kFrames * sizeof(float),
                           .output_bytes_per_slot = kFrames * sizeof(float),
                           .storage_kind = storage},
                          std::move(program)));
    require_storage(provider, storage, 1);
    const auto input = make_input();

    // Exercise both 64-lane tiles and the history carried to the next
    // dispatch without computing expected samples from A2CpuReference.
    for (std::size_t block = 0; block < kExpected.size(); ++block) {
        const std::uint64_t sequence = block + 1;
        auto write = arena.grant_write(sequence);
        REQUIRE(write);
        const auto& source =
            isolated_first_layer ? (block == 0 ? layer0::kInput : layer0::kSilence) : input;
        std::memcpy(write->bytes.data(), source.data(), sizeof(source));
        REQUIRE(arena.publish_written({write->token}));
        REQUIRE(arena.submit(write->token));
        REQUIRE(provider.drain());
        REQUIRE(arena.drain_completions().accepted == 1);
        auto output = arena.acquire_output(arena.preparation_epoch(), sequence);
        REQUIRE(output);
        std::array<float, kFrames> actual{};
        std::memcpy(actual.data(), output->bytes.data(), sizeof(actual));
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            CAPTURE(block, frame);
            const auto& expected = isolated_first_layer
                                       ? (block == 0 ? layer0::kSilence : layer0::kContinuation)
                                       : kExpected[block];
            CHECK(actual[frame] == Catch::Approx(expected[frame]).margin(kMargin));
        }
        const auto token = output->token;
        output.reset();
        REQUIRE(arena.release_output({token}));
    }
    REQUIRE(arena.release());
}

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

TEST_CASE("Dawn A2 matches immutable independent Lite vectors across two tiles",
          "[gpu_audio][shared_io][a2][dawn][a2-golden]") {
    check_dawn_a2_vectors(A2Kind::kLite, false);
}

TEST_CASE("Dawn A2 preserves the first convolution history independently across blocks",
          "[gpu_audio][shared_io][a2][dawn][a2-golden]") {
    SECTION("Lite") {
        check_dawn_a2_vectors(A2Kind::kLite, true);
    }
    SECTION("Full") {
        check_dawn_a2_vectors(A2Kind::kFull, true);
    }
}

TEST_CASE("A Dawn A2 program outlives its provider without using it",
          "[gpu_audio][shared_io][a2][ownership][a2-lifetime]") {
    const bool retain_token = GENERATE(false, true);
    const bool prepare_first = GENERATE(false, true);
    CAPTURE(retain_token, prepare_first);
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    const auto create = [] {
        return DawnSharedIoProvider::create(
            {.expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
             .storage_kind = StorageKind::Staged});
    };
    auto first = create();
    if (!first.provider)
        pulp::test::gpu_unavailable("Dawn A2 unavailable: " + first.reason);
    auto program = DawnSharedIoA2Program::create(*first.provider, spec);
    REQUIRE(program);
    SharedIoArenaProvider::SlotResources slot;
    SharedIoArenaProvider::SlotBufferHandle handle;
    REQUIRE(first.provider->create_slot(0, bytes, bytes, slot));
    REQUIRE(first.provider->acquire_slot_buffers(slot, handle));
    if (prepare_first)
        REQUIRE(program->prepare(*first.provider, std::array{handle}));
    // A caller that still holds the token does not keep the provider alive.
    auto token = retain_token ? handle.lifetime.lock() : nullptr;
    const auto alive = first.provider->alive();
    REQUIRE(*alive);
    first.provider->retire_slot(slot);
    first.provider->destroy_slot(slot);
    first.provider.reset();
    CHECK_FALSE(*alive);
    CHECK(handle.has_lifetime() == retain_token);

    CHECK_FALSE(program->reprime_when_quiescent());
    CHECK(program->release());
    auto second = create();
    REQUIRE(second.provider);
    CHECK(*second.provider->alive());
    REQUIRE(second.provider->create_slot(0, bytes, bytes, slot));
    REQUIRE(second.provider->acquire_slot_buffers(slot, handle));
    CHECK_FALSE(program->prepare(*second.provider, std::array{handle}));
    second.provider->retire_slot(slot);
    second.provider->destroy_slot(slot);
}

TEST_CASE("Dawn A2 fresh epoch clears history and restarts the stream",
          "[gpu_audio][shared_io][a2][dawn][a2-epoch]") {
    const auto storage = GENERATE(StorageKind::ImportedHostPointer, StorageKind::Staged);
    CAPTURE(static_cast<int>(storage));
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = storage,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 epoch provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto& provider = *created.provider;
    SharedIoArena arena;
    constexpr std::size_t kBytes = 64 * sizeof(float);
    REQUIRE(arena.prepare(provider,
                          {.slots = 1,
                           .input_bytes_per_slot = kBytes,
                           .output_bytes_per_slot = kBytes,
                           .storage_kind = storage},
                          provider.make_a2_program(spec)));
    require_storage(provider, storage, 1);
    std::array<float, 64> input{};
    for (std::size_t frame = 0; frame < input.size(); ++frame)
        input[frame] = std::sin(static_cast<float>(frame) * 0.09f);
    const auto run = [&](std::uint64_t sequence) {
        auto write = arena.grant_write(sequence);
        REQUIRE(write);
        std::memcpy(write->bytes.data(), input.data(), kBytes);
        REQUIRE(arena.publish_written({write->token}));
        REQUIRE(arena.submit(write->token));
        REQUIRE(provider.drain());
        REQUIRE(arena.drain_completions().accepted == 1);
        const auto output = arena.acquire_output(arena.preparation_epoch(), sequence);
        REQUIRE(output);
        std::array<float, 64> actual{};
        std::memcpy(actual.data(), output->bytes.data(), kBytes);
        REQUIRE(arena.release_output({output->token}));
        return actual;
    };
    const auto first = run(1);
    const auto second = run(2);
    // The same input gives different audio while history is still resident.
    REQUIRE(first != second);

    const auto epoch = arena.preparation_epoch();
    arena.begin_retirement();
    // A2 does not support warm pool reuse, so its history cannot be carried over.
    REQUIRE_FALSE(arena.reset_when_quiescent(SharedIoHistoryPolicy::KeepForPool));
    CHECK(arena.preparation_epoch() == epoch);
    REQUIRE(arena.reset_when_quiescent());
    CHECK(arena.preparation_epoch() == epoch + 1);
    CHECK(run(1) == first);
    CHECK(run(2) == second);
    REQUIRE(arena.release());
}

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
    require_native_identity(provider);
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
