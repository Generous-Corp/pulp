// Host-only instantiation of the provider conformance kit for the Dawn
// shared-I/O provider. Each scenario creates a fresh provider with the Dawn
// provider's own fault injection armed; the kit drives it through the
// production arena exactly as it drives the fake. An unavailable physical
// device is a Catch2 skip, never a pass.

#include "detail/dawn_shared_io_provider.hpp"
#include "harness/fake_shared_io_provider.hpp"
#include "harness/shared_io_provider_conformance.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <cstdlib>
#include <string>
#include "support/gpu_device_expectation.hpp"

#ifndef PULP_GPU_AUDIO_EXPECTED_DAWN_SHA
#define PULP_GPU_AUDIO_EXPECTED_DAWN_SHA ""
#endif

// For the slot ownership cases below.
#include "detail/shared_io_compute_plan.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <thread>

namespace {

namespace conformance = pulp::test::shared_io_conformance;
using conformance::Fault;
using conformance::ProviderKind;
using conformance::ProviderUnderTest;
using conformance::Verdict;
using pulp::gpu_audio::detail::DawnSharedIoProvider;
using pulp::gpu_audio::detail::SharedIoArena;
using pulp::gpu_audio::detail::SharedIoArenaProvider;
using pulp::gpu_audio::detail::SharedIoComputePlan;
using pulp::gpu_audio::detail::SharedIoTerminalStatus;

DawnSharedIoProvider::Fault dawn_fault(Fault fault) {
    switch (fault) {
    case Fault::None:
        return DawnSharedIoProvider::Fault::None;
    case Fault::ForceLossBeforeSubmit:
        return DawnSharedIoProvider::Fault::ForceLossBeforeSubmit;
    case Fault::ForceLossBetweenSubmitAndCompletionRegistration:
        return DawnSharedIoProvider::Fault::ForceLossBetweenSubmitAndCompletionRegistration;
    case Fault::ForceLossAfterCompletionRegistration:
        return DawnSharedIoProvider::Fault::ForceLossAfterCompletionRegistration;
    case Fault::DelayCompletion:
        return DawnSharedIoProvider::Fault::DelayCompletion;
    case Fault::RejectBeforeSubmit:
        return DawnSharedIoProvider::Fault::RejectBeforeSubmit;
    case Fault::HoldTerminalBusy:
        return DawnSharedIoProvider::Fault::HoldTerminalBusy;
    }
    return DawnSharedIoProvider::Fault::None;
}

ProviderUnderTest dawn_provider(DawnSharedIoProvider::StorageKind storage, std::string name) {
    ProviderUnderTest provider;
    provider.name = std::move(name);
    provider.storage_kind = storage;
    provider.make = [storage](Fault fault) {
        auto created = DawnSharedIoProvider::create(
            {.expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
             .fault = dawn_fault(fault),
             .fault_slot = 0,
             .storage_kind = storage});
        if (!created.provider)
            return conformance::CreateOutcome{nullptr, created.reason};
        return conformance::CreateOutcome{std::move(created.provider), {}};
    };
    provider.busy_retries = [](const conformance::SharedIoArenaProvider& inner) {
        return static_cast<const DawnSharedIoProvider&>(inner).stats().terminal_busy_retries;
    };
    provider.loss_record = [](const conformance::SharedIoArenaProvider& inner) {
        const auto stats = static_cast<const DawnSharedIoProvider&>(inner).stats();
        return conformance::LossRecord{stats.device_lost_callback_ns, stats.device_lost_reason};
    };
    return provider;
}

ProviderUnderTest fake_reference() {
    ProviderUnderTest provider;
    provider.name = "fake";
    provider.make = [](Fault) {
        const conformance::ProgramSpec spec;
        auto fake = std::make_unique<pulp::test::FakeSharedIoProvider>();
        fake->transform = pulp::test::FakeSharedIoProvider::Transform::Affine;
        fake->scale = spec.scale;
        fake->bias = spec.bias;
        fake->complete_on_poll = true;
        fake->drain_completes = true;
        fake->identity = pulp::test::FakeSharedIoProvider::authenticated_fake_identity();
        return conformance::CreateOutcome{std::move(fake), {}};
    };
    return provider;
}

} // namespace

TEST_CASE("Dawn slot lifecycle resolves owned resources before dereference",
          "[gpu_audio][shared_io][conformance][dawn][ownership]") {
    auto make_provider = [] {
        return DawnSharedIoProvider::create({
            .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
            .storage_kind = DawnSharedIoProvider::StorageKind::Staged,
        });
    };
    auto created = make_provider();
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn shared-I/O provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    auto foreign_created = make_provider();
    if (!foreign_created.provider)
        pulp::test::gpu_unavailable("Second Dawn shared-I/O provider unavailable: " +
                                    foreign_created.reason);
    REQUIRE(foreign_created.provider);

    constexpr std::size_t kBytes = 64 * sizeof(float);
    SharedIoArenaProvider::SlotResources resources;
    SharedIoArenaProvider::SlotResources foreign_resources;
    REQUIRE(created.provider->create_slot(0, kBytes, kBytes, resources));
    REQUIRE(foreign_created.provider->create_slot(0, kBytes, kBytes, foreign_resources));

    SharedIoArenaProvider::SlotBufferHandle handle;
    CHECK_FALSE(foreign_created.provider->acquire_slot_buffers(resources, handle));
    foreign_created.provider->retire_slot(resources);
    foreign_created.provider->destroy_slot(resources);
    REQUIRE(created.provider->acquire_slot_buffers(resources, handle));

    auto stale_copy = resources;
    auto wrong_backing = resources;
    wrong_backing.input = resources.output;
    CHECK_FALSE(created.provider->acquire_slot_buffers(wrong_backing, handle));
    auto empty_backing = resources;
    empty_backing.input = empty_backing.output = nullptr;
    empty_backing.input_size = empty_backing.output_size = 0;
    CHECK_FALSE(created.provider->acquire_slot_buffers(empty_backing, handle));
    created.provider->retire_slot(empty_backing);
    created.provider->destroy_slot(empty_backing);
    REQUIRE(created.provider->acquire_slot_buffers(resources, handle));
    auto wrong_identity = resources;
    ++wrong_identity.allocation_identity;
    CHECK_FALSE(created.provider->acquire_slot_buffers(wrong_identity, handle));
    created.provider->retire_slot(wrong_backing);
    created.provider->destroy_slot(wrong_backing);
    CHECK(created.provider->acquire_slot_buffers(resources, handle));

    created.provider->retire_slot(resources);
    REQUIRE(created.provider->drain());
    created.provider->destroy_slot(resources);
    CHECK_FALSE(created.provider->acquire_slot_buffers(stale_copy, handle));
    // A stale copy must remain rejected after a same-index replacement. The
    // replacement itself still resolves and remains destroyable.
    SharedIoArenaProvider::SlotResources replacement;
    REQUIRE(created.provider->create_slot(0, kBytes, kBytes, replacement));
    CHECK_FALSE(created.provider->acquire_slot_buffers(stale_copy, handle));
    created.provider->retire_slot(stale_copy);
    created.provider->destroy_slot(stale_copy);
    REQUIRE(created.provider->acquire_slot_buffers(replacement, handle));

    created.provider->retire_slot(replacement);
    REQUIRE(created.provider->drain());
    created.provider->destroy_slot(replacement);
    foreign_created.provider->retire_slot(foreign_resources);
    REQUIRE(foreign_created.provider->drain());
    foreign_created.provider->destroy_slot(foreign_resources);
}

TEST_CASE("Dawn rejects a token for a different physical slot before dispatch",
          "[gpu_audio][shared_io][conformance][dawn][slot-token]") {
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = DawnSharedIoProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn shared-I/O provider unavailable: " + created.reason);
    REQUIRE(created.provider);

    constexpr std::size_t kBytes = 64 * sizeof(float);
    SharedIoArenaProvider::SlotResources slot0;
    SharedIoArenaProvider::SlotResources slot1;
    REQUIRE(created.provider->create_slot(0, kBytes, kBytes, slot0));
    REQUIRE(created.provider->create_slot(1, kBytes, kBytes, slot1));

    auto inbox = std::make_shared<pulp::gpu_audio::detail::SharedIoTerminalInbox>();
    REQUIRE(inbox->prepare(2));
    SharedIoArenaProvider::SlotToken wrong{
        .slot = 1,
        .preparation_epoch = 1,
        .stream_sequence = 7,
        .slot_generation = 1,
        .arena_id = 1,
    };
    REQUIRE(inbox->reserve(wrong));
    // Staged submits enqueue exactly one host write and one readback.
    const auto before_rejection = created.provider->stats();
    CHECK_FALSE(created.provider->submit(slot0, wrong, inbox));
    const auto after_rejection = created.provider->stats();
    CHECK(after_rejection.runtime_write_buffer_calls ==
          before_rejection.runtime_write_buffer_calls);
    CHECK(after_rejection.runtime_map_async_calls == before_rejection.runtime_map_async_calls);
    REQUIRE(inbox->cancel(wrong));

    auto paired = wrong;
    paired.slot = 0;
    REQUIRE(inbox->reserve(paired));
    REQUIRE(created.provider->submit(slot0, paired, inbox));
    REQUIRE(created.provider->drain());
    pulp::gpu_audio::detail::SharedIoTerminalInbox::Record record;
    REQUIRE(inbox->try_pop(record));
    CHECK(record.token == paired);
    CHECK(record.status == SharedIoTerminalStatus::RetiredSuccess);
    const auto after_retry = created.provider->stats();
    CHECK(after_retry.runtime_write_buffer_calls == after_rejection.runtime_write_buffer_calls + 1);
    CHECK(after_retry.runtime_map_async_calls == after_rejection.runtime_map_async_calls + 1);

    created.provider->retire_slot(slot0);
    created.provider->retire_slot(slot1);
    REQUIRE(created.provider->drain());
    created.provider->destroy_slot(slot0);
    created.provider->destroy_slot(slot1);
}

TEST_CASE("Dawn spectral reprime refuses a fresh epoch without a history reset",
          "[gpu_audio][shared_io][conformance][dawn][spectral]") {
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = DawnSharedIoProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn shared-I/O provider unavailable: " + created.reason);
    REQUIRE(created.provider);

    constexpr std::uint32_t kFftSize = 4;
    constexpr std::size_t kBytes = 64 * sizeof(float);
    constexpr std::array<float, kFftSize * 2> kSpectrum{1.0f, 0.0f, 0.0f, 0.0f,
                                                        0.0f, 0.0f, 0.0f, 0.0f};
    auto program = created.provider->make_convolution_program({
        .fft_size = kFftSize,
        .channels = 1,
        .logical_frames = 2,
        .ir_length = 1,
        .normalized_ir_spectrum = kSpectrum,
        .spectral_hop = 2,
    });
    REQUIRE(program);
    SharedIoComputePlan plan;
    REQUIRE(plan.prepare(*created.provider,
                         {.slots = 1,
                          .input_bytes_per_slot = kBytes,
                          .output_bytes_per_slot = kBytes,
                          .storage_kind = DawnSharedIoProvider::StorageKind::Staged},
                         std::move(program)));
    const auto epoch = plan.preparation_epoch();
    auto write = plan.acquire_input(7, 0);
    REQUIRE(write);
    std::fill(write->bytes.begin(), write->bytes.end(), std::byte{0});
    REQUIRE(plan.submit(SharedIoComputePlan::SubmitToken::admit(write->token)));

    std::optional<SharedIoComputePlan::Completion> completion;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!completion && std::chrono::steady_clock::now() < deadline) {
        plan.drain(0);
        completion = plan.pop_completion();
        if (!completion)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(completion);
    REQUIRE(completion->status == SharedIoArena::CompletionStatus::RetiredSuccess);
    auto output = plan.acquire_output(*completion);
    REQUIRE(output);
    REQUIRE(plan.release_output({output->token}));

    CHECK_FALSE(plan.reprime_when_quiescent());
    CHECK(plan.preparation_epoch() == epoch);
    CHECK_FALSE(plan.acquire_input(0, 0));
    REQUIRE(plan.release());
}

TEST_CASE("Dawn shared IO provider passes the provider conformance kit",
          "[gpu_audio][shared_io][conformance][dawn]") {
    // A skipped run must leave no receipt, so the verify step skips rather
    // than re-reading a previous run's file.
    const char* receipt_path = std::getenv("PULP_PROVIDER_CONFORMANCE_RECEIPT");
    if (receipt_path && *receipt_path)
        std::remove(receipt_path);
    const auto imported =
        dawn_provider(DawnSharedIoProvider::StorageKind::ImportedHostPointer, "dawn");
    if (auto probe = imported.make(Fault::None); !probe.provider)
        pulp::test::gpu_unavailable("Dawn shared-I/O provider unavailable: " +
                                    probe.unavailable_reason);

    const conformance::ProgramSpec spec;
    auto receipt = conformance::run_suite(imported, spec);
    REQUIRE(receipt.rows.size() == conformance::kProviderScenarios.size());
    for (const auto& row : receipt.rows) {
        INFO(row.scenario << ": " << conformance::verdict_name(row.verdict) << " (" << row.reason
                          << ") submissions=" << row.submissions << " success="
                          << row.retired_success << " failure=" << row.retired_failure
                          << " rejected=" << row.rejected_callbacks
                          << " max_abs_error=" << row.max_abs_error);
        CHECK(row.verdict == Verdict::Passed);
    }

    // Two real providers: imported host pointers against staged copies. Each
    // nulls against the CPU reference, so staged Dawn is checked too.
    const auto staged = dawn_provider(DawnSharedIoProvider::StorageKind::Staged, "dawn-staged");
    const auto dawn_pair = conformance::run_differential_pair(imported, staged, spec);
    INFO(dawn_pair.reason << " max_abs_error=" << dawn_pair.max_abs_error);
    CHECK(dawn_pair.verdict == Verdict::Passed);
    receipt.capacity += 1;
    receipt.add(dawn_pair);

    // And the GPU against the fake that runs the same program on the CPU.
    const auto fake_pair = conformance::run_differential_pair(imported, fake_reference(), spec);
    INFO(fake_pair.reason << " max_abs_error=" << fake_pair.max_abs_error);
    CHECK(fake_pair.verdict == Verdict::Passed);

    INFO("identity authenticated=" << receipt.identity.authenticated
                                   << " revision=" << receipt.identity.provider_revision
                                   << " adapter=" << receipt.identity.adapter_name);
    CHECK(receipt.kind() == ProviderKind::Real);
    CHECK(receipt.identity.authenticated);
    CHECK(receipt.passed());
    if (receipt_path && *receipt_path)
        REQUIRE(receipt.write(receipt_path));
}
