#include "detail/a2_cpu_reference.hpp"
#include "detail/dawn_shared_io_a2_program.hpp"
#include "detail/dawn_shared_io_provider.hpp"
#include "detail/shared_io_arena.hpp"
#include "detail/shared_io_program_session.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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

class A2AssertionIdentityListener final : public Catch::EventListenerBase {
  public:
    explicit A2AssertionIdentityListener(Catch::IConfig const* config)
        : Catch::EventListenerBase(config) {
        if (const auto* path = std::getenv("PULP_A2_ASSERTION_MANIFEST"); path && *path)
            output_.open(path, std::ios::out | std::ios::trunc);
    }

    void testCaseStarting(Catch::TestCaseInfo const& info) override {
        test_case_ = info.name;
    }

    void testCasePartialStarting(Catch::TestCaseInfo const&, std::uint64_t index) override {
        run_index_ = index;
    }

    void assertionEnded(Catch::AssertionStats const& stats) override {
        if (!output_)
            return;
        const auto& location = stats.assertionResult.getSourceInfo();
        output_ << test_case_ << '\t' << run_index_ << '\t' << location.file << '\t'
                << location.line << '\t' << (stats.assertionResult.isOk() ? 1 : 0) << '\n';
    }

  private:
    std::ofstream output_;
    std::string test_case_;
    std::uint64_t run_index_ = 0;
};

CATCH_REGISTER_LISTENER(A2AssertionIdentityListener)

void record_a2_configuration(std::string_view configuration) {
    if (const auto* path = std::getenv("PULP_A2_CONFIGURATION_MANIFEST"); path && *path) {
        std::ofstream output(path, std::ios::out | std::ios::app);
        output << configuration << '\n';
    }
}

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

struct Block {
    std::array<float, 64> input{};
    std::array<float, 64> expected{};
};
} // namespace

TEST_CASE("Dawn A2 provider executes parallel blocks with ordered causal history",
          "[gpu_audio][shared_io][a2][dawn]") {
    const auto storage = GENERATE(StorageKind::ImportedHostPointer, StorageKind::Staged);
    CAPTURE(static_cast<int>(storage));
    if (storage == StorageKind::ImportedHostPointer)
        CHECK(static_cast<int>(storage) == static_cast<int>(StorageKind::ImportedHostPointer));
    else
        CHECK(static_cast<int>(storage) == static_cast<int>(StorageKind::Staged));
    record_a2_configuration(storage == StorageKind::ImportedHostPointer
                                ? "ordered:ImportedHostPointer"
                                : "ordered:Staged");
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = storage,
        .enable_a2_position_probe_for_testing = true,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto* provider = created.provider.get();
    auto program = provider->make_a2_program(spec);
    REQUIRE(program);

    SharedIoArena arena;
    REQUIRE(arena.prepare(*created.provider,
                          {.slots = 2,
                           .input_bytes_per_slot = spec.block_size * sizeof(float),
                           .output_bytes_per_slot = spec.block_size * sizeof(float),
                           .storage_kind = storage},
                          std::move(program)));
    require_storage(*provider, storage, 2);

    A2CpuReference reference(spec);
    REQUIRE(reference.valid());
    std::array<Block, 3> blocks{};
    for (std::size_t block = 0; block < blocks.size(); ++block) {
        for (std::size_t frame = 0; frame < blocks[block].input.size(); ++frame)
            blocks[block].input[frame] = std::sin(static_cast<float>(block * 64 + frame) * 0.031f);
        REQUIRE(reference.process(blocks[block].input, blocks[block].expected));
    }

    const auto submit = [&](std::uint64_t sequence, const Block& block) {
        auto write = arena.grant_write(sequence);
        REQUIRE(write);
        std::memcpy(write->bytes.data(), block.input.data(), sizeof(block.input));
        REQUIRE(arena.publish_written({write->token}));
        REQUIRE(arena.submit(write->token));
    };
    const auto collect = [&](std::uint64_t sequence, const Block& block) {
        std::optional<SharedIoArena::OutputLease> output;
        for (int attempt = 0; attempt < 400 && !output; ++attempt) {
            provider->poll();
            arena.drain_completions();
            output = arena.acquire_output(arena.preparation_epoch(), sequence);
            if (!output)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(output);
        std::array<float, 64> actual{};
        std::memcpy(actual.data(), output->bytes.data(), sizeof(actual));
        for (std::size_t frame = 0; frame < actual.size(); ++frame)
            CHECK(actual[frame] == Catch::Approx(block.expected[frame]).margin(2.0e-5));
        const auto token = output->token;
        output.reset();
        REQUIRE(arena.release_output({token}));
    };

    // Two physical slots overlap in flight, proving slot isolation and ordered
    // publication while the provider-owned history remains one causal stream.
    submit(1, blocks[0]);
    submit(2, blocks[1]);
    collect(1, blocks[0]);
    collect(2, blocks[1]);
    CHECK_FALSE(arena.submit({}));

    // A sequence gap is rejected before dispatch and does not poison the stream.
    auto skipped = arena.grant_write(4);
    REQUIRE(skipped);
    std::memcpy(skipped->bytes.data(), blocks[2].input.data(), sizeof(blocks[2].input));
    REQUIRE(arena.publish_written({skipped->token}));
    CHECK_FALSE(arena.submit(skipped->token));
    submit(3, blocks[2]);
    collect(3, blocks[2]);

    REQUIRE(provider->drain());
    const auto position = provider->read_a2_position_for_testing();
    REQUIRE(position);
    CHECK(*position == 192u);

    // The arena reprime crosses the same queue-ordered clear and resets its
    // logical epoch before a fresh stream can reuse either physical slot.
    arena.begin_retirement();
    CHECK(provider->can_resume_after_drain());
    REQUIRE(arena.reset_when_quiescent());
    REQUIRE(provider->drain());
    const auto reprime_position = provider->read_a2_position_for_testing();
    REQUIRE(reprime_position);
    CHECK(*reprime_position == 0u);

    // Queue-ordered clear plus counter seed resets both history and admission.
    for (const auto seed : {1000u, 2000u}) {
        CAPTURE(seed);
        // Preparation has its own fence. Count each reset independently after
        // the previous drain so a missing callback cannot borrow that proof.
        const auto before = provider->stats();
        REQUIRE(provider->reset_a2_history(seed));
        // The reset itself must provide proof before the epoch is exposed.
        const auto after = provider->stats();
        CHECK(after.a2_history_fences == before.a2_history_fences + 1);
        CHECK(after.a2_history_completions == before.a2_history_completions + 1);
        REQUIRE(provider->drain());
        CHECK(provider->stats().a2_history_fences == after.a2_history_fences);
        const auto reset_position = provider->read_a2_position_for_testing();
        REQUIRE(reset_position);
        CHECK(*reset_position == seed);
    }
    reference.reset();
    Block reset_block{};
    for (std::size_t frame = 0; frame < reset_block.input.size(); ++frame)
        reset_block.input[frame] = std::cos(static_cast<float>(frame) * 0.047f);
    REQUIRE(reference.process(reset_block.input, reset_block.expected));
    submit(1, reset_block);
    collect(1, reset_block);
    REQUIRE(arena.release());
}

namespace {
void check_dawn_a2_vectors(A2Kind kind, bool isolated_first_layer) {
    using namespace pulp::test::a2_golden;
    const auto storage = GENERATE(StorageKind::ImportedHostPointer, StorageKind::Staged);
    CAPTURE(static_cast<int>(storage));
    record_a2_configuration(
        std::string("vectors:") + (kind == A2Kind::kLite ? "Lite:" : "Full:") +
        (isolated_first_layer ? "isolated:" : "ordinary:") +
        (storage == StorageKind::ImportedHostPointer ? "ImportedHostPointer" : "Staged"));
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
    const auto& reference = kind == A2Kind::kLite ? kExpected : kExpectedFull;

    // Exercise both 64-lane tiles and the history carried to the next
    // dispatch without computing expected samples from A2CpuReference.
    for (std::size_t block = 0; block < reference.size(); ++block) {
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
                                       : reference[block];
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

namespace {
struct A2ResetFixture {
    DawnSharedIoProvider::CreateResult created;
    SharedIoArena arena;

    explicit A2ResetFixture(DawnSharedIoProvider::Fault fault) {
        created = DawnSharedIoProvider::create({
            .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
            .fault = fault,
            .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
            .enable_a2_position_probe_for_testing = true,
        });
        if (!created.provider)
            pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
        REQUIRE(created.provider);
        auto& provider = *created.provider;
        require_native_identity(provider);
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        const auto spec = make_spec(weights, kernels, dilations, offsets);
        auto program = provider.make_a2_program(spec);
        REQUIRE(program);
        REQUIRE(arena.prepare(provider,
                              {.slots = 1,
                               .input_bytes_per_slot = spec.block_size * sizeof(float),
                               .output_bytes_per_slot = spec.block_size * sizeof(float),
                               .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                              std::move(program)));
        REQUIRE(provider.drain());
    }
};
} // namespace

TEST_CASE("Dawn A2 encoder failures pop every scope within the original reset budget",
          "[gpu_audio][shared_io][a2][dawn][a2-reset-wait]") {
    using Fault = DawnSharedIoProvider::Fault;
    for (const auto fault : {Fault::FailA2ResetEncoder, Fault::FailA2ResetFinish}) {
        for (const bool expired : {false, true}) {
            CAPTURE(static_cast<unsigned>(fault), expired);
            A2ResetFixture fixture(fault);
            auto& provider = *fixture.created.provider;
            // Establish a real queue-ordered audio submission before the reset
            // fault. The reset must still keep its own deadline and callbacks.
            auto write = fixture.arena.grant_write(1);
            REQUIRE(write);
            std::array<float, 64> input{};
            std::memcpy(write->bytes.data(), input.data(), sizeof(input));
            REQUIRE(fixture.arena.publish_written({write->token}));
            REQUIRE(fixture.arena.submit(write->token));
            REQUIRE(provider.drain());
            REQUIRE(fixture.arena.drain_completions().accepted == 1);
            auto output = fixture.arena.acquire_output(fixture.arena.preparation_epoch(), 1);
            REQUIRE(output);
            const auto output_token = output->token;
            output.reset();
            REQUIRE(fixture.arena.release_output({output_token}));
            const auto before = provider.stats();
            REQUIRE(before.captured_validation_errors == 0);
            // A one-nanosecond budget expires during encoding. Cleanup must
            // still pop all scopes without starting a fresh wait.
            provider.set_drain_budget_ns(expired ? 1 : 0);
            const bool reset = provider.reset_a2_history();
            provider.set_drain_budget_ns(0);
            REQUIRE_FALSE(reset);
            const auto after = provider.stats();
            CHECK(after.fault_injections == 1);
            CHECK(after.a2_history_fences == before.a2_history_fences);
            CHECK(after.pending_error_scopes == (expired ? 3u : 0u));
            const auto validation_errors = fault == Fault::FailA2ResetFinish ? 1u : 0u;
            CHECK(after.captured_validation_errors == (expired ? 0u : validation_errors));
            CHECK(provider.a2_failed());
            if (expired) {
                CHECK(after.process_events_calls == before.process_events_calls);
                CHECK_FALSE(provider.release_a2_program());
            } else {
                CHECK(after.process_events_calls > before.process_events_calls);
            }
            REQUIRE(provider.drain());
            CHECK(provider.stats().pending_error_scopes == 0);
            CHECK(provider.stats().captured_validation_errors == validation_errors);
            CHECK(provider.stats().uncaptured_error_generation == 0);
            CHECK(provider.a2_failed());
            REQUIRE(fixture.arena.release());
        }
    }
}

TEST_CASE("Dawn A2 host scope-storage failure is separate from device OOM",
          "[gpu_audio][shared_io][a2][dawn][a2-reset-wait]") {
    const auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .fault = DawnSharedIoProvider::Fault::HostAllocationFailure,
    });
    CHECK_FALSE(created.provider);
    CHECK(created.availability == DawnSharedIoProvider::Availability::Failed);
    // Refusal precedes all work. A fresh provider can still prepare and reset.
    A2ResetFixture fixture(DawnSharedIoProvider::Fault::None);
    auto& provider = *fixture.created.provider;
    REQUIRE(provider.reset_a2_history(11));
    CHECK(provider.stats().pending_error_scopes == 0);
    CHECK(provider.stats().captured_validation_errors == 0);
    REQUIRE(fixture.arena.release());
}

TEST_CASE("Dawn A2 refuses unavailable map storage before enqueuing a diagnostic copy",
          "[gpu_audio][shared_io][a2][dawn][a2-expired-drain]") {
    A2ResetFixture fixture(DawnSharedIoProvider::Fault::RefuseA2PositionStorage);
    auto& provider = *fixture.created.provider;
    REQUIRE_FALSE(provider.read_a2_position_for_testing());
    CHECK(provider.stats().fault_injections == 1);
    CHECK(provider.stats().a2_position_submissions == 0);
    CHECK(provider.can_resume_after_drain());
    REQUIRE(provider.reset_a2_history(17));
    REQUIRE(fixture.arena.release());
}

TEST_CASE("Dawn A2 zero-budget position map stays pinned until drain",
          "[gpu_audio][shared_io][a2][dawn][a2-reset-wait]") {
    A2ResetFixture fixture(DawnSharedIoProvider::Fault::None);
    auto& provider = *fixture.created.provider;
    REQUIRE(provider.reset_a2_history(37));
    REQUIRE(provider.read_a2_position_for_testing() == 37u);
    const auto before = provider.stats();
    CHECK(before.a2_position_submissions == 1);
    CHECK_FALSE(provider.read_a2_position_for_testing(0));
    CHECK(provider.stats().process_events_calls == before.process_events_calls);
    CHECK_FALSE(provider.can_resume_after_drain());
    CHECK_FALSE(provider.read_a2_position_for_testing());
    CHECK_FALSE(provider.reset_a2_history(99));
    CHECK_FALSE(provider.release_a2_program());
    REQUIRE(provider.drain());
    REQUIRE(provider.can_resume_after_drain());
    CHECK(provider.read_a2_position_for_testing() == 37u);
    REQUIRE(provider.reset_a2_history(99));
    CHECK(provider.read_a2_position_for_testing() == 99u);
    REQUIRE(fixture.arena.release());
}

} // namespace

TEST_CASE("Dawn A2 matches immutable independent Lite vectors across two tiles",
          "[gpu_audio][shared_io][a2][dawn][a2-golden]") {
    check_dawn_a2_vectors(A2Kind::kLite, false);
}

TEST_CASE("Dawn A2 matches immutable independent Full vectors across two tiles",
          "[gpu_audio][shared_io][a2][dawn][a2-golden]") {
    check_dawn_a2_vectors(A2Kind::kFull, false);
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
    record_a2_configuration(std::string("lifetime:") + (retain_token ? "retain:" : "release:") +
                            (prepare_first ? "prepare" : "unprepared"));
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
    record_a2_configuration(std::string("epoch:") + (storage == StorageKind::ImportedHostPointer
                                                         ? "ImportedHostPointer"
                                                         : "Staged"));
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

TEST_CASE("Dawn A2 reset submit errors cannot publish a fresh epoch",
          "[gpu_audio][shared_io][a2][dawn][a2-reset-submit]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    using Fault = DawnSharedIoProvider::Fault;
    for (const auto fault :
         {Fault::None, Fault::DestroyA2HistoryBeforeResetSubmit,
          Fault::ObserveDeviceLossDuringA2Reset, Fault::ObserveUncapturedErrorDuringA2Reset,
          Fault::FailA2ResetHistoryFence, Fault::DelayLastA2ResetScope}) {
        CAPTURE(static_cast<unsigned>(fault));
        auto created = DawnSharedIoProvider::create({
            .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
            .fault = fault,
            .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
        });
        if (!created.provider)
            pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
        REQUIRE(created.provider);
        require_native_identity(*created.provider);
        auto& provider = *created.provider;
        auto program = provider.make_a2_program(spec);
        REQUIRE(program);
        SharedIoArena arena;
        REQUIRE(arena.prepare(provider,
                              {.slots = 1,
                               .input_bytes_per_slot = spec.block_size * sizeof(float),
                               .output_bytes_per_slot = spec.block_size * sizeof(float),
                               .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                              std::move(program)));
        REQUIRE(provider.drain());
        REQUIRE_FALSE(provider.a2_failed());
        REQUIRE(provider.stats().captured_validation_errors == 0);
        const auto epoch = arena.preparation_epoch();
        const bool broken = fault != Fault::None;
        arena.begin_retirement();
        REQUIRE(arena.reset_when_quiescent() == !broken);
        if (fault == Fault::FailA2ResetHistoryFence) {
            CHECK(provider.stats().a2_history_fences == 2);
            CHECK(provider.stats().a2_history_completions == 1);
            CHECK_FALSE(provider.can_resume_after_drain());
            CHECK_FALSE(arena.grant_write(1));
        }
        // A poisoned drain may intentionally destroy the device. Inspect the
        // original reset result first, while the error scopes are attributable.
        CHECK(provider.device_lost() == (fault == Fault::ObserveDeviceLossDuringA2Reset));
        CHECK(provider.stats().uncaptured_error_generation ==
              (fault == Fault::ObserveUncapturedErrorDuringA2Reset ? 1u : 0u));
        CHECK(provider.stats().captured_validation_errors ==
              (fault == Fault::DestroyA2HistoryBeforeResetSubmit ? 1u : 0u));
        CHECK(provider.stats().fault_injections == (broken ? 1u : 0u));
        if (fault == Fault::DelayLastA2ResetScope) {
            CHECK(provider.stats().a2_history_completions == 2);
            CHECK(provider.stats().pending_error_scopes == 1);
        }
        CHECK(provider.a2_failed() == broken);
        CHECK(arena.retiring() == broken);
        CHECK(arena.preparation_epoch() == epoch + (broken ? 0u : 1u));
        CHECK(arena.available_slots() == (broken ? 0u : 1u));
        REQUIRE(provider.drain());
        CHECK(provider.stats().pending_error_scopes == 0);
        CHECK(provider.can_resume_after_drain() == !broken);
        if (broken) {
            CHECK_FALSE(arena.grant_write(1));
            CHECK_FALSE(arena.reset_when_quiescent());
            CHECK(provider.stats().fault_injections == 1);
        }
        REQUIRE(arena.release());
        CHECK(provider.stats().slots_destroyed == 1);
    }
}

TEST_CASE("Dawn A2 history fence failure is exercised and fails closed",
          "[gpu_audio][shared_io][a2][dawn][fault]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .fault = DawnSharedIoProvider::Fault::FailFirstA2HistoryFence,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 history-fence fault unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto program = created.provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoArenaProvider::SlotResources resources;
    REQUIRE(created.provider->create_slot(0, spec.block_size * sizeof(float),
                                          spec.block_size * sizeof(float), resources));
    SharedIoArenaProvider::SlotBufferHandle handle;
    REQUIRE(created.provider->acquire_slot_buffers(resources, handle));
    REQUIRE(program->prepare(*created.provider,
                             std::span<const SharedIoArenaProvider::SlotBufferHandle>(&handle, 1)));
    // Fence the preparation clear itself. The arena reset test separately
    // covers a failed fence before publishing the next epoch.
    CHECK_FALSE(created.provider->drain());
    CHECK(created.provider->stats().a2_history_fences >= 1);
    CHECK(created.provider->stats().fault_injections >= 1);
}

TEST_CASE("Dawn A2 failure reporting includes a validation scope without queue failure",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-scope]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .fault = DawnSharedIoProvider::Fault::InvalidCommandAfterSubmit,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 scope fault unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto& provider = *created.provider;
    auto program = provider.make_a2_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(provider,
                          {.slots = 1,
                           .input_bytes_per_slot = spec.block_size * sizeof(float),
                           .output_bytes_per_slot = spec.block_size * sizeof(float),
                           .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                          std::move(program)));
    REQUIRE(provider.drain());
    auto write = arena.grant_write(37);
    REQUIRE(write);
    std::fill(write->bytes.begin(), write->bytes.end(), std::byte{0});
    REQUIRE(arena.publish_written({write->token}));
    REQUIRE(arena.submit(write->token));
    REQUIRE(provider.stats().fault_injections == 1);
    for (int attempt = 0;
         attempt < 400 && !provider.a2_callbacks_for_testing(37).queue_and_scopes_consumed;
         ++attempt) {
        provider.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE_FALSE(provider.device_lost());
    REQUIRE(provider.stats().uncaptured_error_generation == 0);
    CHECK(provider.a2_failed());
    const auto result = provider.a2_callbacks_for_testing(37);
    REQUIRE(result.queue_and_scopes_consumed);
    CHECK(result.queue_success);
    CHECK_FALSE(result.scopes_clean);
    CHECK(result.validation_error);
    CHECK_FALSE(provider.a2_callbacks_for_testing(38).queue_and_scopes_consumed);
    CHECK(provider.stats().retired_failure == 0);
    REQUIRE(provider.drain());
    CHECK(provider.stats().retired_failure == 1);
    CHECK(provider.stats().retired_success == 0);
    CHECK(arena.drain_completions().accepted == 1);
    CHECK_FALSE(arena.acquire_output(arena.preparation_epoch(), 37));
    REQUIRE(arena.release());
}

TEST_CASE("Dawn A2 failure closes admission before deferred scope consumption",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-scope-pending]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .fault = DawnSharedIoProvider::Fault::HoldLastA2SubmissionScope,
        .fault_slot = 1,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 scope fault unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto& provider = *created.provider;
    auto program = provider.make_a2_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(provider,
                          {.slots = 3,
                           .input_bytes_per_slot = spec.block_size * sizeof(float),
                           .output_bytes_per_slot = spec.block_size * sizeof(float),
                           .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                          std::move(program)));
    REQUIRE(provider.drain());
    auto predecessor = arena.grant_write(36);
    REQUIRE(predecessor);
    std::fill(predecessor->bytes.begin(), predecessor->bytes.end(), std::byte{0});
    REQUIRE(arena.publish_written({predecessor->token}));
    REQUIRE(arena.submit(predecessor->token));
    auto write = arena.grant_write(37);
    REQUIRE(write);
    std::fill(write->bytes.begin(), write->bytes.end(), std::byte{0});
    REQUIRE(arena.publish_written({write->token}));
    REQUIRE(arena.submit(write->token));
    REQUIRE(provider.stats().fault_injections == 1);
    for (int attempt = 0; attempt < 400; ++attempt) {
        provider.poll();
        const auto current = provider.a2_callbacks_for_testing(37);
        if (current.validation_error && current.queue_success && current.readback_success)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE_FALSE(provider.device_lost());
    REQUIRE(provider.stats().uncaptured_error_generation == 0);
    CHECK(provider.a2_failed());
    const auto result = provider.a2_callbacks_for_testing(37);
    REQUIRE(result.validation_error);
    REQUIRE(result.queue_success);
    REQUIRE(result.readback_success);
    REQUIRE(result.scopes_pending);
    CHECK_FALSE(result.queue_and_scopes_consumed);
    auto next = arena.grant_write(38);
    REQUIRE(next);
    std::fill(next->bytes.begin(), next->bytes.end(), std::byte{0});
    REQUIRE(arena.publish_written({next->token}));
    CHECK_FALSE(arena.submit(next->token));
    CHECK(provider.stats().retired_failure == 0);
    REQUIRE(provider.drain());
    CHECK(provider.stats().retired_failure == 1);
    CHECK(provider.stats().retired_success == 1);
    CHECK(arena.drain_completions().accepted == 2);
    auto healthy = arena.acquire_output(arena.preparation_epoch(), 36);
    REQUIRE(healthy);
    const auto healthy_token = healthy->token;
    healthy.reset();
    REQUIRE(arena.release_output({healthy_token}));
    CHECK_FALSE(arena.acquire_output(arena.preparation_epoch(), 37));
    CHECK_FALSE(arena.acquire_output(arena.preparation_epoch(), 38));
    REQUIRE(arena.release());
}

TEST_CASE("Dawn A2 drain retires reverse physical slots within one budget",
          "[gpu_audio][shared_io][a2][dawn][a2-retirement-order]") {
    constexpr std::size_t kSlots = 8;
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 retirement-order provider unavailable: " +
                                    created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto& provider = *created.provider;
    auto program = DawnSharedIoA2Program::create(provider, spec);
    REQUIRE(program);

    std::array<SharedIoArenaProvider::SlotResources, kSlots> resources{};
    std::array<SharedIoArenaProvider::SlotBufferHandle, kSlots> handles{};
    for (std::size_t index = 0; index < kSlots; ++index) {
        const auto physical_slot = static_cast<std::uint32_t>(kSlots - 1u - index);
        REQUIRE(provider.create_slot(physical_slot, spec.block_size * sizeof(float),
                                     spec.block_size * sizeof(float), resources[index]));
        REQUIRE(provider.acquire_slot_buffers(resources[index], handles[index]));
        std::memset(resources[index].input, 0, resources[index].input_size);
    }
    REQUIRE(program->prepare(provider, handles));
    REQUIRE(provider.drain());

    auto inbox = std::make_shared<SharedIoTerminalInbox>();
    REQUIRE(inbox->prepare(static_cast<std::uint32_t>(kSlots)));
    std::array<SharedIoArenaProvider::SlotToken, kSlots> tokens{};
    for (std::size_t sequence_index = 0; sequence_index < kSlots; ++sequence_index) {
        const auto resource_index = kSlots - 1u - sequence_index;
        tokens[sequence_index] = {.slot = handles[resource_index].slot,
                                  .preparation_epoch = 1,
                                  .stream_sequence = sequence_index + 1,
                                  .slot_generation = handles[resource_index].generation};
        REQUIRE(inbox->reserve(tokens[sequence_index]));
        REQUIRE(
            program->submit(provider, resources[resource_index], tokens[sequence_index], inbox));
    }

    // A stale external callback holds the oldest claim across every poll.
    const auto held = inbox->try_claim(tokens[0].slot);
    REQUIRE(held.claim);
    REQUIRE(pulp::test::wait_for_condition(
        [&] {
            provider.poll();
            for (std::size_t index = 0; index < kSlots; ++index) {
                const auto callback = provider.a2_callbacks_for_testing(index + 1);
                if (!callback.queue_and_scopes_consumed || !callback.queue_success ||
                    !callback.scopes_clean || !callback.readback_success)
                    return false;
            }
            return true;
        },
        std::chrono::milliseconds(400)));
    auto stale = tokens[0];
    ++stale.slot_generation;
    REQUIRE(inbox->finish_claim(*held.claim, stale, SharedIoTerminalStatus::RetiredSuccess) ==
            SharedIoTerminalInbox::PushResult::Rejected);
    CHECK(provider.stats().retired_success == 0);

    // The callbacks and the held oldest inbox claim are already settled. A
    // two-millisecond budget therefore measures ordered retirement only.
    provider.set_drain_budget_ns(2'000'000);
    REQUIRE(provider.drain());
    CHECK(provider.stats().retired_success == kSlots);
    REQUIRE(provider.can_resume_after_drain());
    for (std::size_t index = 0; index < kSlots; ++index) {
        SharedIoTerminalInbox::Record record;
        REQUIRE(inbox->try_pop(record));
        CHECK(record.token.stream_sequence == index + 1);
        CHECK(record.status == SharedIoTerminalStatus::RetiredSuccess);
    }
    CHECK(inbox->quiescent());

    REQUIRE(program->release());
    provider.set_drain_budget_ns(0);
    for (auto& resource : resources)
        provider.retire_slot(resource);
    REQUIRE(provider.drain());
    for (auto& resource : resources)
        provider.destroy_slot(resource);
    CHECK(provider.stats().slots_destroyed == kSlots);
}

namespace {
// Keep the terminal credits visible so a failed drain can be retried without
// retiring the arena or changing the next valid submission.
struct A2AdmissionProbe {
    using Fault = DawnSharedIoProvider::Fault;
    using Status = SharedIoTerminalStatus;
    std::unique_ptr<DawnSharedIoProvider> provider;
    std::array<SharedIoArenaProvider::SlotResources, 3> resources{};
    std::array<SharedIoArenaProvider::SlotToken, 3> tokens{};
    std::shared_ptr<SharedIoTerminalInbox> inbox = std::make_shared<SharedIoTerminalInbox>();

    explicit A2AdmissionProbe(Fault fault, std::uint32_t fault_slot = 0) {
        auto created = DawnSharedIoProvider::create({
            .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
            .fault = fault,
            .fault_slot = fault_slot,
            .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
        });
        if (!created.provider)
            pulp::test::gpu_unavailable("Dawn A2 admission probe unavailable: " + created.reason);
        REQUIRE(created.provider);
        provider = std::move(created.provider);
        require_native_identity(*provider);
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        const auto spec = make_spec(weights, kernels, dilations, offsets);
        const auto bytes = spec.block_size * sizeof(float);
        std::array<SharedIoArenaProvider::SlotBufferHandle, 3> handles{};
        REQUIRE(inbox->prepare(handles.size()));
        for (std::uint32_t slot = 0; slot < handles.size(); ++slot) {
            REQUIRE(provider->create_slot(slot, bytes, bytes, resources[slot]));
            REQUIRE(provider->acquire_slot_buffers(resources[slot], handles[slot]));
            tokens[slot] = {.slot = slot,
                            .preparation_epoch = 1,
                            .stream_sequence = slot + 1,
                            .slot_generation = handles[slot].generation};
        }
        REQUIRE(provider->prepare_a2_program(spec, handles));
        REQUIRE_FALSE(provider->a2_failed());
    }

    bool submit(std::uint32_t slot) {
        REQUIRE(inbox->reserve(tokens[slot]));
        if (provider->submit_a2_program(resources[slot], tokens[slot], inbox))
            return true;
        REQUIRE(inbox->cancel(tokens[slot]));
        return false;
    }

    void expect_terminal(std::uint32_t slot, Status status) {
        SharedIoTerminalInbox::Record record;
        REQUIRE(inbox->try_pop(record));
        CHECK(record.token == tokens[slot]);
        CHECK(record.status == status);
    }

    void release() {
        REQUIRE(inbox->quiescent());
        REQUIRE(provider->release_a2_program());
        for (auto& resource : resources)
            provider->retire_slot(resource);
        REQUIRE(provider->drain());
        for (auto& resource : resources)
            provider->destroy_slot(resource);
        CHECK(provider->stats().slots_destroyed == resources.size());
    }
};
} // namespace

TEST_CASE("Dawn A2 closes admission on delivered queue and map failures before refresh",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-admission]") {
    using Fault = DawnSharedIoProvider::Fault;
    for (const auto fault : {Fault::None, Fault::SyntheticQueueError,
                             Fault::SyntheticQueueCancelled, Fault::CancelReadbackMapping}) {
        CAPTURE(static_cast<unsigned>(fault));
        A2AdmissionProbe probe(fault, 1);
        auto& provider = *probe.provider;
        REQUIRE(provider.drain());
        REQUIRE(probe.submit(0));
        // Keep a healthy result pending publication while the second block fails.
        const auto held = probe.inbox->try_claim(0);
        REQUIRE(held.claim);
        for (int attempt = 0; attempt < 400; ++attempt) {
            provider.poll();
            if (provider.a2_callbacks_for_testing(1).terminal_pending)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        auto stale = probe.tokens[0];
        ++stale.slot_generation;
        const auto result =
            probe.inbox->finish_claim(*held.claim, stale, SharedIoTerminalStatus::RetiredSuccess);
        REQUIRE(result == SharedIoTerminalInbox::PushResult::Rejected);
        REQUIRE(provider.a2_callbacks_for_testing(1).terminal_pending);
        REQUIRE(probe.submit(1));
        for (int attempt = 0; attempt < 400; ++attempt) {
            provider.pump_a2_callbacks_for_testing();
            const auto observed = provider.a2_callbacks_for_testing(2);
            if (observed.scopes_clean && (observed.queue_success || observed.queue_failed) &&
                (observed.readback_success || observed.readback_failed))
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto observed = provider.a2_callbacks_for_testing(2);
        const bool queue_fault =
            fault == Fault::SyntheticQueueError || fault == Fault::SyntheticQueueCancelled;
        const bool map_fault = fault == Fault::CancelReadbackMapping;
        REQUIRE(observed.queue_failed == queue_fault);
        REQUIRE(observed.queue_success == !queue_fault);
        REQUIRE(observed.readback_failed == map_fault);
        REQUIRE(observed.readback_success == !map_fault);
        REQUIRE(observed.scopes_clean);
        REQUIRE_FALSE(observed.queue_and_scopes_consumed);
        REQUIRE_FALSE(provider.device_lost());
        REQUIRE(provider.stats().uncaptured_error_generation == 0);
        REQUIRE(provider.a2_callbacks_for_testing(1).terminal_pending);
        const bool healthy = fault == Fault::None;
        CHECK(provider.a2_failed() == !healthy);
        REQUIRE(probe.submit(2) == healthy);
        CHECK(provider.stats().retired_success == 0);
        CHECK(provider.stats().retired_failure == 0);
        REQUIRE(provider.drain());
        probe.expect_terminal(0, SharedIoTerminalStatus::RetiredSuccess);
        probe.expect_terminal(1, healthy ? SharedIoTerminalStatus::RetiredSuccess
                                         : SharedIoTerminalStatus::RetiredFailed);
        if (healthy)
            probe.expect_terminal(2, SharedIoTerminalStatus::RetiredSuccess);
        CHECK(provider.can_resume_after_drain() == healthy);
        probe.release();
    }
}

TEST_CASE("Dawn A2 failed first drain closes admission while retry retires accepted work",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-admission]") {
    for (const auto accepted : {0u, 2u}) {
        CAPTURE(accepted);
        A2AdmissionProbe probe(DawnSharedIoProvider::Fault::FirstDrainFailure);
        auto& provider = *probe.provider;
        for (unsigned slot = 0; slot < accepted; ++slot)
            REQUIRE(probe.submit(slot));
        REQUIRE_FALSE(provider.drain());
        CHECK(provider.stats().drain_calls == 1);
        REQUIRE(provider.stats().failed_drains == 1);
        REQUIRE(provider.stats().fault_injections == 1);
        CHECK_FALSE(provider.can_resume_after_drain());
        CHECK(provider.a2_failed());
        CHECK_FALSE(probe.submit(accepted));
        SharedIoArenaProvider::SlotResources extra{};
        const auto bytes = probe.resources[0].input_size;
        CHECK_FALSE(provider.create_slot(3, bytes, bytes, extra));
        SharedIoTerminalInbox::Record record;
        CHECK_FALSE(probe.inbox->try_pop(record));
        CHECK(provider.stats().retired_success == 0);
        CHECK(provider.stats().retired_failure == 0);
        REQUIRE(provider.drain());
        CHECK(provider.stats().drain_calls == 2);
        for (unsigned slot = 0; slot < accepted; ++slot)
            probe.expect_terminal(slot, SharedIoTerminalStatus::RetiredSuccess);
        CHECK_FALSE(provider.can_resume_after_drain());
        CHECK_FALSE(probe.submit(accepted));
        probe.release();
    }
}

TEST_CASE("A2 expiry cannot publish clean staged work after the callback deadline",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-expired-drain]") {
    A2AdmissionProbe probe(DawnSharedIoProvider::Fault::None);
    auto& provider = *probe.provider;
    REQUIRE(provider.drain());
    REQUIRE(probe.submit(0));
    REQUIRE(pulp::test::wait_for_condition(
        [&] {
            provider.pump_a2_callbacks_for_testing();
            const auto evidence = provider.a2_callbacks_for_testing(1);
            return evidence.queue_success && evidence.scopes_clean && evidence.readback_success;
        },
        std::chrono::milliseconds(400)));
    CHECK(provider.stats().retired_success == 0);
    provider.set_drain_budget_ns(1);
    REQUIRE_FALSE(provider.drain());
    CHECK(provider.stats().retired_success == 0);
    CHECK(provider.stats().retired_failure == 0);
    SharedIoTerminalInbox::Record record;
    REQUIRE_FALSE(probe.inbox->try_pop(record));
    provider.set_drain_budget_ns(0);
    REQUIRE(provider.drain());
    probe.expect_terminal(0, SharedIoTerminalStatus::RetiredFailed);
    CHECK_FALSE(probe.inbox->try_pop(record));
    CHECK(provider.stats().retired_failure == 1);
    CHECK_FALSE(provider.can_resume_after_drain());
    probe.release();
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

TEST_CASE("Dawn A2 device loss after registration closes admission before retirement",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-admission]") {
    A2AdmissionProbe probe(DawnSharedIoProvider::Fault::ForceLossAfterCompletionRegistration);
    auto& provider = *probe.provider;
    REQUIRE(provider.drain());
    REQUIRE(probe.submit(0));
    for (int attempt = 0; attempt < 400 && !provider.stats().device_lost_callback_ns; ++attempt) {
        provider.pump_a2_callbacks_for_testing();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(provider.stats().device_lost_callback_ns != 0);
    REQUIRE(provider.stats().device_lost_reason != 0);
    REQUIRE(provider.device_lost());
    CHECK(provider.a2_failed());
    CHECK_FALSE(probe.submit(1));
    CHECK(provider.stats().retired_failure == 0);
    REQUIRE(provider.drain());
    probe.expect_terminal(0, SharedIoTerminalStatus::RetiredFailed);
    CHECK_FALSE(provider.can_resume_after_drain());
    probe.release();
}

TEST_CASE("Dawn A2 loss pins two accepted blocks and preparation through a busy claim",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-admission]") {
    A2AdmissionProbe probe(DawnSharedIoProvider::Fault::ForceLossAfterCompletionRegistration, 1);
    auto& provider = *probe.provider;
    // No drain between queue-ordered preparation and the two audio blocks.
    REQUIRE(probe.submit(0));
    const auto held = probe.inbox->try_claim(probe.tokens[0].slot);
    REQUIRE(held.claim);
    REQUIRE(probe.submit(1));
    for (int attempt = 0; attempt < 400 && !provider.stats().device_lost_callback_ns; ++attempt) {
        provider.pump_a2_callbacks_for_testing();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(provider.stats().device_lost_callback_ns != 0);
    REQUIRE(provider.device_lost());
    CHECK_FALSE(probe.submit(2));
    provider.set_drain_budget_ns(5'000'000);
    CHECK_FALSE(provider.drain());
    CHECK(provider.stats().retired_success == 0);
    CHECK(provider.stats().retired_failure == 0);
    CHECK_FALSE(provider.release_a2_program());
    auto stale = probe.tokens[0];
    ++stale.slot_generation;
    REQUIRE(probe.inbox->finish_claim(*held.claim, stale, SharedIoTerminalStatus::RetiredSuccess) ==
            SharedIoTerminalInbox::PushResult::Rejected);
    provider.set_drain_budget_ns(0);
    REQUIRE(provider.drain());
    probe.expect_terminal(0, SharedIoTerminalStatus::RetiredFailed);
    probe.expect_terminal(1, SharedIoTerminalStatus::RetiredFailed);
    CHECK_FALSE(provider.can_resume_after_drain());
    probe.release();
}

TEST_CASE("Dawn A2 readback cancellation immediately rejects the next slot",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-cancel]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .fault = DawnSharedIoProvider::Fault::CancelA2ReadbackBeforeQueue,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 readback fault unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto program = created.provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(*created.provider,
                          {.slots = 2,
                           .input_bytes_per_slot = spec.block_size * sizeof(float),
                           .output_bytes_per_slot = spec.block_size * sizeof(float),
                           .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                          std::move(program)));
    auto& provider = *created.provider;
    REQUIRE(provider.drain());
    REQUIRE_FALSE(provider.a2_failed());
    REQUIRE(provider.stats().fault_injections == 0);
    auto write = arena.grant_write(1);
    REQUIRE(write);
    std::fill(write->bytes.begin(), write->bytes.end(), std::byte{0});
    REQUIRE(arena.publish_written({write->token}));
    REQUIRE(arena.submit(write->token));
    // The fault is observed before queue and scope callback registration.
    // Another free slot must not feed poisoned history, even before polling.
    REQUIRE(provider.stats().fault_injections == 1);
    REQUIRE(provider.a2_failed());
    CHECK(provider.stats().retired_failure == 0);
    auto next = arena.grant_write(2);
    REQUIRE(next);
    REQUIRE(next->token.slot != write->token.slot);
    std::fill(next->bytes.begin(), next->bytes.end(), std::byte{0});
    REQUIRE(arena.publish_written({next->token}));
    CHECK_FALSE(arena.submit(next->token));
    REQUIRE(provider.drain());
    CHECK(provider.stats().retired_failure == 1);
    CHECK(provider.stats().retired_success == 0);
    const auto completions = arena.drain_completions();
    CHECK(completions.accepted == 1);
    CHECK(completions.rejected_stale_or_duplicate == 0);
    CHECK(arena.drain_completions().accepted == 0);
    CHECK_FALSE(arena.acquire_output(arena.preparation_epoch(), 1));
    CHECK_FALSE(arena.acquire_output(arena.preparation_epoch(), 2));
    REQUIRE(arena.release());
    CHECK(provider.stats().slots_destroyed == 2);
}

TEST_CASE("Dawn A2 bindings retain exact physical slots and compact large indices",
          "[gpu_audio][shared_io][a2][dawn][ownership]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto* provider = created.provider.get();

    SharedIoArenaProvider::SlotResources prepared_resources;
    SharedIoArenaProvider::SlotResources unprepared_resources;
    REQUIRE(provider->create_slot(0, spec.block_size * sizeof(float),
                                  spec.block_size * sizeof(float), prepared_resources));
    REQUIRE(provider->create_slot(1, spec.block_size * sizeof(float),
                                  spec.block_size * sizeof(float), unprepared_resources));
    SharedIoArenaProvider::SlotBufferHandle prepared_handle;
    REQUIRE(provider->acquire_slot_buffers(prepared_resources, prepared_handle));
    const std::array<SharedIoArenaProvider::SlotBufferHandle, 1> prepared_handles{prepared_handle};
    auto program = DawnSharedIoA2Program::create(*provider, spec);
    REQUIRE(program);
    REQUIRE(program->prepare(*provider, prepared_handles));
    REQUIRE(provider->drain());

    auto inbox = std::make_shared<SharedIoTerminalInbox>();
    REQUIRE(inbox->prepare(2));
    const SharedIoSlotLedger::SlotToken foreign_slot_token{
        .slot = 1, .preparation_epoch = 1, .stream_sequence = 1, .slot_generation = 1};
    CHECK_FALSE(program->submit(*provider, unprepared_resources, foreign_slot_token, inbox));

    SharedIoArenaProvider::SlotResources invalid_resources;
    invalid_resources.opaque = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
    const SharedIoSlotLedger::SlotToken invalid_token{
        .slot = 0, .preparation_epoch = 1, .stream_sequence = 2, .slot_generation = 1};
    CHECK_FALSE(provider->submit_a2_program(invalid_resources, invalid_token, inbox));

    CHECK_FALSE(provider->create_slot(0, spec.block_size * sizeof(float),
                                      spec.block_size * sizeof(float), invalid_resources));
    REQUIRE(program->release());

    SharedIoArenaProvider::SlotResources large_resources;
    constexpr auto large_index = std::numeric_limits<std::uint32_t>::max();
    REQUIRE(provider->create_slot(large_index, spec.block_size * sizeof(float),
                                  spec.block_size * sizeof(float), large_resources));
    SharedIoArenaProvider::SlotBufferHandle large_handle;
    REQUIRE(provider->acquire_slot_buffers(large_resources, large_handle));
    const std::array<SharedIoArenaProvider::SlotBufferHandle, 1> large_handles{large_handle};
    auto compact_program = DawnSharedIoA2Program::create(*provider, spec);
    REQUIRE(compact_program);
    REQUIRE(compact_program->prepare(*provider, large_handles));
    REQUIRE(provider->drain());
    REQUIRE(compact_program->release());
}

TEST_CASE("Dawn A2 wrappers cannot operate on a replacement model",
          "[gpu_audio][shared_io][a2][dawn][ownership]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto* provider = created.provider.get();

    SharedIoArenaProvider::SlotResources resources;
    REQUIRE(provider->create_slot(0, spec.block_size * sizeof(float),
                                  spec.block_size * sizeof(float), resources));
    SharedIoArenaProvider::SlotBufferHandle handle;
    REQUIRE(provider->acquire_slot_buffers(resources, handle));

    auto stale = DawnSharedIoA2Program::create(*provider, spec);
    auto replacement = DawnSharedIoA2Program::create(*provider, spec);
    REQUIRE(stale);
    REQUIRE(replacement);
    const std::array<SharedIoArenaProvider::SlotBufferHandle, 1> handles{handle};
    REQUIRE(stale->prepare(*provider, handles));
    REQUIRE(provider->drain());
    REQUIRE(provider->release_a2_program());

    REQUIRE(replacement->prepare(*provider, handles));
    REQUIRE(provider->drain());
    auto inbox = std::make_shared<SharedIoTerminalInbox>();
    REQUIRE(inbox->prepare(1));
    const SharedIoSlotLedger::SlotToken token{
        .slot = 0, .preparation_epoch = 1, .stream_sequence = 1, .slot_generation = 1};
    CHECK_FALSE(stale->submit(*provider, resources, token, inbox));
    CHECK_FALSE(stale->reprime_when_quiescent());
    CHECK_FALSE(stale->release());
    CHECK(provider->a2_program_generation() != 0);

    REQUIRE(replacement->reprime_when_quiescent());
    REQUIRE(provider->drain());
    REQUIRE(replacement->release());
}

TEST_CASE("Dawn A2 rejects mismatched logical bytes and revoked slot generations",
          "[gpu_audio][shared_io][a2][dawn][a2-extents]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto& provider = *created.provider;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    std::uint64_t last_generation = 0;
    for (const auto& [input_bytes, output_bytes] :
         {std::pair{bytes - sizeof(float), bytes}, std::pair{bytes, bytes - sizeof(float)},
          std::pair{bytes + sizeof(float), bytes}, std::pair{bytes, bytes + sizeof(float)},
          std::pair{bytes, bytes}}) {
        CAPTURE(input_bytes, output_bytes);
        SharedIoArenaProvider::SlotResources slot;
        SharedIoArenaProvider::SlotBufferHandle handle;
        REQUIRE(provider.create_slot(0, input_bytes, output_bytes, slot));
        REQUIRE(provider.acquire_slot_buffers(slot, handle));
        REQUIRE(provider.validate_slot_buffers(handle));
        if (last_generation != 0) {
            auto stale = handle;
            stale.generation = last_generation;
            CHECK_FALSE(provider.validate_slot_buffers(stale));
        }
        last_generation = handle.generation;
        std::memset(slot.output, 0x5a, slot.output_size);
        auto program = DawnSharedIoA2Program::create(provider, spec);
        REQUIRE(program);
        CHECK(program->prepare(provider, std::array{handle}) ==
              (input_bytes == bytes && output_bytes == bytes));
        CHECK(slot.output[slot.output_size - 1] == std::byte{0x5a});
        REQUIRE(provider.drain());
        REQUIRE(program->release());
        provider.retire_slot(slot);
        REQUIRE(provider.drain());
        provider.destroy_slot(slot);
    }
}

TEST_CASE("Dawn A2 rejects a replaced physical slot without advancing sequence or history",
          "[gpu_audio][shared_io][a2][dawn][a2-replaced-slot]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
        .enable_a2_position_probe_for_testing = true,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto& provider = *created.provider;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    std::array<SharedIoArenaProvider::SlotResources, 2> slots{};
    std::array<SharedIoArenaProvider::SlotBufferHandle, 2> handles{};
    for (std::uint32_t i = 0; i < slots.size(); ++i) {
        REQUIRE(provider.create_slot(i, bytes, bytes, slots[i]));
        REQUIRE(provider.acquire_slot_buffers(slots[i], handles[i]));
    }
    auto program = DawnSharedIoA2Program::create(provider, spec);
    REQUIRE(program);
    REQUIRE(program->prepare(provider, handles));
    REQUIRE(provider.drain());
    auto inbox = std::make_shared<SharedIoTerminalInbox>();
    REQUIRE(inbox->prepare(2));
    SharedIoSlotLedger::SlotToken token{
        .slot = 0, .preparation_epoch = 1, .stream_sequence = 1, .slot_generation = 1};
    auto submit = [&] {
        auto& resources = slots[token.slot];
        std::memset(resources.input, 0, bytes);
        REQUIRE(inbox->reserve(token));
        REQUIRE(program->submit(provider, resources, token, inbox));
        REQUIRE(provider.drain());
        SharedIoTerminalInbox::Record completion;
        REQUIRE(inbox->try_pop(completion));
        CHECK(completion.token == token);
        REQUIRE(completion.status == SharedIoTerminalStatus::RetiredSuccess);
        REQUIRE(inbox->quiescent());
    };
    submit();
    REQUIRE(provider.read_a2_position_for_testing() == spec.block_size);
    provider.retire_slot(slots[0]);
    REQUIRE(provider.drain());
    provider.destroy_slot(slots[0]);
    REQUIRE(provider.create_slot(0, bytes, bytes, slots[0]));
    SharedIoArenaProvider::SlotBufferHandle replacement;
    REQUIRE(provider.acquire_slot_buffers(slots[0], replacement));
    REQUIRE(provider.validate_slot_buffers(replacement));
    REQUIRE(replacement.generation != handles[0].generation);

    // Same index and valid new handles, but this plan bound the previous slot.
    token.stream_sequence = 2;
    REQUIRE(inbox->reserve(token));
    REQUIRE_FALSE(program->submit(provider, slots[0], token, inbox));
    REQUIRE(inbox->cancel(token));
    REQUIRE(inbox->quiescent());
    REQUIRE(provider.drain());
    REQUIRE(provider.read_a2_position_for_testing() == spec.block_size);
    token.slot = 1;
    submit();
    CHECK(provider.read_a2_position_for_testing() == 2 * spec.block_size);
    REQUIRE(program->release());
    for (auto& slot : slots)
        provider.retire_slot(slot);
    REQUIRE(provider.drain());
    for (auto& slot : slots)
        provider.destroy_slot(slot);
    CHECK(provider.stats().slots_destroyed == 3);
}

TEST_CASE("Dawn A2 teardown waits for a position map after the last slot is gone",
          "[gpu_audio][shared_io][a2][dawn][a2-reset-wait]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = StorageKind::Staged,
        .enable_a2_position_probe_for_testing = true,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto& provider = *created.provider;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    std::array<SharedIoArenaProvider::SlotResources, 1> slots{};
    std::array<SharedIoArenaProvider::SlotBufferHandle, 1> handles{};
    REQUIRE(provider.create_slot(0, bytes, bytes, slots[0]));
    REQUIRE(provider.acquire_slot_buffers(slots[0], handles[0]));
    auto program = DawnSharedIoA2Program::create(provider, spec);
    REQUIRE(program);
    REQUIRE(program->prepare(provider, handles));
    REQUIRE(provider.drain());
    provider.retire_slot(slots[0]);
    REQUIRE(provider.drain());
    provider.destroy_slot(slots[0]);
    REQUIRE(provider.stats().slots_destroyed == 1);
    REQUIRE_FALSE(provider.teardown_needs_drain());

    // The plan outlives its slots, and so can the callback of a late read.
    // Without any slot, the provider must still wait before it frees the map.
    REQUIRE_FALSE(provider.read_a2_position_for_testing(0));
    REQUIRE(provider.stats().a2_position_submissions == 1);
    CHECK(provider.teardown_needs_drain());
    REQUIRE(provider.drain());
    CHECK_FALSE(provider.teardown_needs_drain());

    // Destroy the provider itself with a second read still in flight.
    REQUIRE_FALSE(provider.read_a2_position_for_testing(0));
    CHECK(provider.teardown_needs_drain());
    created.provider.reset();
}

TEST_CASE("A2 cannot publish the output of a block that depends on rejected history",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-causal]") {
    const auto storage = GENERATE(StorageKind::ImportedHostPointer, StorageKind::Staged);
    CAPTURE(static_cast<int>(storage));
    record_a2_configuration(std::string("rejected:") + (storage == StorageKind::ImportedHostPointer
                                                            ? "ImportedHostPointer"
                                                            : "Staged"));
    // Only staged slots copy their output back.
    const bool staged = storage == StorageKind::Staged;
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    using Fault = DawnSharedIoProvider::Fault;
    for (const auto fault : {Fault::RejectA2Dispatch, Fault::RejectA2DispatchDeferred}) {
        for (const auto rejected : {0u, 1u}) {
            CAPTURE(static_cast<unsigned>(fault), rejected);
            auto created = DawnSharedIoProvider::create({
                .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
                .fault = fault,
                .fault_slot = rejected,
                .storage_kind = storage,
            });
            if (!created.provider)
                pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
            REQUIRE(created.provider);
            require_native_identity(*created.provider);
            auto& provider = *created.provider;
            auto program = provider.make_a2_program(spec);
            REQUIRE(program);
            SharedIoArena arena;
            REQUIRE(arena.prepare(provider,
                                  {.slots = 2,
                                   .input_bytes_per_slot = spec.block_size * sizeof(float),
                                   .output_bytes_per_slot = spec.block_size * sizeof(float),
                                   .storage_kind = storage},
                                  std::move(program)));
            REQUIRE(provider.drain());
            // Both commands reach the queue before the owner consumes any callback.
            for (std::uint32_t slot = 0; slot < 2; ++slot) {
                auto write = arena.grant_write(slot + 1);
                REQUIRE(write);
                REQUIRE(write->token.slot == slot);
                std::fill(write->bytes.begin(), write->bytes.end(), std::byte{0});
                REQUIRE(arena.publish_written({write->token}));
                REQUIRE(arena.submit(write->token));
            }
            REQUIRE(provider.stats().fault_injections == 1);
            const bool deferred = fault == Fault::RejectA2DispatchDeferred;
            REQUIRE(pulp::test::wait_for_condition(
                [&] {
                    provider.poll();
                    const auto invalid = provider.a2_callbacks_for_testing(rejected + 1);
                    const auto later = provider.a2_callbacks_for_testing(2);
                    return invalid.validation_error && invalid.queue_success &&
                           (deferred || invalid.queue_and_scopes_consumed) &&
                           (provider.stats().retired_success != 0 ||
                            (later.queue_success && later.scopes_clean &&
                             later.readback_success == staged));
                },
                std::chrono::milliseconds(400)));
            const auto invalid = provider.a2_callbacks_for_testing(rejected + 1);
            CHECK(invalid.validation_error);
            CHECK(invalid.queue_success);
            CHECK(invalid.queue_and_scopes_consumed == !deferred);
            if (rejected == 0) {
                // Isolated success of block 2 does not validate its input history.
                const auto later = provider.a2_callbacks_for_testing(2);
                CHECK(later.queue_success);
                CHECK(later.scopes_clean);
                CHECK(later.readback_success == staged);
            }
            CHECK(provider.stats().retired_failure == 0);
            CHECK(provider.stats().retired_success == rejected);
            REQUIRE(provider.drain());
            CHECK(provider.stats().retired_failure == 2 - rejected);
            CHECK(provider.stats().retired_success == rejected);
            CHECK(arena.drain_completions().accepted == 2);
            CHECK(arena.drain_completions().accepted == 0);
            CHECK_FALSE(arena.acquire_output(arena.preparation_epoch(), 2));
            auto first = arena.acquire_output(arena.preparation_epoch(), 1);
            CHECK(first.has_value() == (rejected == 1));
            if (first) {
                const auto token = first->token;
                first.reset();
                REQUIRE(arena.release_output({token}));
            }
            REQUIRE(arena.release());
        }
    }
}

TEST_CASE("One failed A2 block stops every later block that is already submitted",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-causal]") {
    constexpr std::uint32_t kSlots = 5;
    using Fault = DawnSharedIoProvider::Fault;
    const auto storage = GENERATE(StorageKind::ImportedHostPointer, StorageKind::Staged);
    const auto fault = GENERATE(Fault::RejectA2Dispatch, Fault::RejectA2DispatchDeferred);
    // Four or three later blocks depend on the failed one.
    const auto rejected = GENERATE(0u, 1u);
    CAPTURE(static_cast<int>(storage), static_cast<unsigned>(fault), rejected);
    record_a2_configuration(
        std::string("failed:") +
        (storage == StorageKind::ImportedHostPointer ? "ImportedHostPointer:" : "Staged:") +
        (fault == Fault::RejectA2Dispatch ? "RejectA2Dispatch:" : "RejectA2DispatchDeferred:") +
        std::to_string(rejected));
    const bool staged = storage == StorageKind::Staged;
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .fault = fault,
        .fault_slot = rejected,
        .storage_kind = storage,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    require_native_identity(*created.provider);
    auto& provider = *created.provider;
    auto program = provider.make_a2_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    // One slot stays free, so only the failure can refuse the next block.
    REQUIRE(arena.prepare(provider,
                          {.slots = kSlots + 1,
                           .input_bytes_per_slot = spec.block_size * sizeof(float),
                           .output_bytes_per_slot = spec.block_size * sizeof(float),
                           .storage_kind = storage},
                          std::move(program)));
    REQUIRE(provider.drain());
    // Every block reaches the queue before the owner consumes any callback.
    for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
        auto write = arena.grant_write(slot + 1);
        REQUIRE(write);
        REQUIRE(write->token.slot == slot);
        std::fill(write->bytes.begin(), write->bytes.end(), std::byte{0});
        REQUIRE(arena.publish_written({write->token}));
        REQUIRE(arena.submit(write->token));
    }
    REQUIRE(provider.stats().fault_injections == 1);
    REQUIRE(pulp::test::wait_for_condition(
        [&] {
            provider.poll();
            const auto invalid = provider.a2_callbacks_for_testing(rejected + 1);
            if (!invalid.validation_error || !invalid.queue_success)
                return false;
            for (auto sequence = rejected + 2; sequence <= kSlots; ++sequence) {
                const auto later = provider.a2_callbacks_for_testing(sequence);
                if (!later.queue_success || !later.scopes_clean || later.readback_success != staged)
                    return false;
            }
            return provider.stats().retired_success == rejected;
        },
        std::chrono::milliseconds(400)));
    // The later blocks ran cleanly by themselves, and none of them is published.
    CHECK(provider.a2_failed());
    CHECK(provider.stats().retired_success == rejected);
    CHECK(provider.stats().retired_failure == 0);

    // The free slot is not admitted behind the failure.
    if (auto write = arena.grant_write(kSlots + 1)) {
        std::fill(write->bytes.begin(), write->bytes.end(), std::byte{0});
        REQUIRE(arena.publish_written({write->token}));
        CHECK_FALSE(arena.submit(write->token));
    }

    REQUIRE(provider.drain());
    CHECK(provider.stats().retired_success == rejected);
    CHECK(provider.stats().retired_failure == kSlots - rejected);
    CHECK(arena.drain_completions().accepted == kSlots);
    CHECK(arena.drain_completions().accepted == 0);
    for (std::uint32_t sequence = 1; sequence <= kSlots; ++sequence) {
        CAPTURE(sequence);
        auto output = arena.acquire_output(arena.preparation_epoch(), sequence);
        CHECK(output.has_value() == (sequence <= rejected));
        if (output) {
            const auto token = output->token;
            output.reset();
            REQUIRE(arena.release_output({token}));
        }
    }
    CHECK_FALSE(provider.can_resume_after_drain());
    REQUIRE(arena.release());
    CHECK(provider.stats().slots_destroyed == kSlots + 1);
}

TEST_CASE("A2 preparation rejects a health transition despite clean scopes",
          "[gpu_audio][shared_io][a2][dawn][fault][a2-prepare-health]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    using Fault = DawnSharedIoProvider::Fault;
    for (const auto fault :
         {Fault::ObserveDeviceLossDuringA2Prepare, Fault::ObserveUncapturedErrorDuringA2Prepare}) {
        CAPTURE(static_cast<unsigned>(fault));
        auto created = DawnSharedIoProvider::create({
            .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
            .fault = fault,
            .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
        });
        if (!created.provider)
            pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
        REQUIRE(created.provider);
        require_native_identity(*created.provider);
        auto& provider = *created.provider;
        auto program = provider.make_a2_program(spec);
        REQUIRE(program);
        SharedIoArena arena;
        CHECK_FALSE(arena.prepare(provider,
                                  {.slots = 2,
                                   .input_bytes_per_slot = spec.block_size * sizeof(float),
                                   .output_bytes_per_slot = spec.block_size * sizeof(float),
                                   .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                                  std::move(program)));
        CHECK(provider.a2_program_generation() == 0);
        CHECK(provider.stats().fault_injections == 1);
        CHECK(provider.stats().captured_validation_errors == 0);
        CHECK(provider.stats().uncaptured_error_generation ==
              (fault == Fault::ObserveUncapturedErrorDuringA2Prepare ? 1u : 0u));
        if (fault == Fault::ObserveDeviceLossDuringA2Prepare)
            CHECK(provider.device_lost());
        CHECK(provider.stats().pending_error_scopes == 0);
        REQUIRE(provider.drain());
        CHECK_FALSE(provider.can_resume_after_drain());
        REQUIRE(arena.release());
        CHECK(provider.stats().slots_created == 2);
        CHECK(provider.stats().slots_destroyed == provider.stats().slots_created);
    }
}

TEST_CASE("Dawn A2 accepted leases survive duplicate submission and late cancellation",
          "[gpu_audio][shared_io][a2][dawn][session_lease]") {
    for (const auto kind : {A2Kind::kLite, A2Kind::kFull}) {
        CAPTURE(static_cast<int>(kind));
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        const auto spec = make_spec(weights, kernels, dilations, offsets, kind);
        auto created = DawnSharedIoProvider::create({
            .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
            .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
        });
        if (!created.provider)
            pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
        REQUIRE(created.provider);
        require_native_identity(*created.provider);
        auto program = created.provider->make_a2_program(spec);
        REQUIRE(program);
        SharedIoProgramSession session;
        REQUIRE(session.prepare({std::move(created.provider), std::move(program)},
                                {.slots = 1,
                                 .input_bytes_per_slot = spec.block_size * sizeof(float),
                                 .output_bytes_per_slot = spec.block_size * sizeof(float),
                                 .storage_kind = SharedIoArenaProvider::StorageKind::Staged}));
        A2CpuReference reference(spec);
        REQUIRE(reference.valid());
        const auto exercise = [&](std::uint64_t sequence, bool duplicate, bool cancel) {
            CAPTURE(sequence, duplicate, cancel);
            Block block;
            block.input[sequence] = 0.25f;
            REQUIRE(reference.process(block.input, block.expected));
            auto lease = session.acquire_input(sequence, 0);
            REQUIRE(lease);
            std::memcpy(lease->bytes.data(), block.input.data(), sizeof(block.input));
            const auto token = SharedIoProgramSession::SubmitToken::admit(lease->token);
            REQUIRE(session.submit(token));
            if (duplicate)
                CHECK_FALSE(session.submit(token));
            if (cancel)
                CHECK_FALSE(session.cancel(token));
            CHECK_FALSE(session.reprime_when_quiescent());
            // Poll on the service side. No validation-only readback or
            // synchronous drain may manufacture a missing terminal.
            std::optional<SharedIoProgramSession::Completion> completed;
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            do {
                session.service(1);
                completed = session.pop_completion();
                if (!completed)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (!completed && std::chrono::steady_clock::now() < end);
            REQUIRE(completed);
            CHECK(completed->token.slot == token.slot);
            REQUIRE(completed->status == SharedIoArena::CompletionStatus::RetiredSuccess);
            auto output = session.acquire_output(*completed);
            REQUIRE(output);
            std::array<float, 64> actual{};
            std::memcpy(actual.data(), output->bytes.data(), sizeof(actual));
            for (std::size_t i = 0; i < actual.size(); ++i)
                CHECK(actual[i] == Catch::Approx(block.expected[i]).margin(2.0e-5));
            const auto read = output->token;
            output.reset();
            REQUIRE(session.release_output({read}));
            CHECK(session.service(2) == 0);
            CHECK_FALSE(session.pop_completion());
        };
        exercise(1, true, false);
        exercise(2, false, true);
        exercise(3, true, true);
        REQUIRE(session.reprime_when_quiescent());
        reference.reset();
        exercise(1, false, false);
        REQUIRE(session.release());
    }
}
