// Host-only instantiation of the provider conformance kit for the Dawn
// shared-I/O provider. Each scenario creates a fresh provider with the Dawn
// provider's own fault injection armed; the kit drives it through the
// production arena exactly as it drives the fake. An unavailable physical
// device is a Catch2 skip, never a pass.

#include "detail/dawn_shared_io_provider.hpp"
#include "detail/shared_io_compute_plan.hpp"
#include "harness/fake_shared_io_provider.hpp"
#include "harness/shared_io_provider_conformance.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include "support/gpu_device_expectation.hpp"
#include "support/thread_progress.hpp"

#ifndef PULP_GPU_AUDIO_EXPECTED_DAWN_SHA
#define PULP_GPU_AUDIO_EXPECTED_DAWN_SHA ""
#endif

namespace {

namespace conformance = pulp::test::shared_io_conformance;
using conformance::Fault;
using conformance::ProviderKind;
using conformance::ProviderUnderTest;
using conformance::Verdict;
using pulp::gpu_audio::detail::DawnSharedIoProvider;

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

TEST_CASE("Provider creation refuses a native device that contradicts the adapter",
          "[gpu_audio][shared_io][dawn][identity][negative]") {
    using namespace pulp::gpu_audio::detail;
    DawnSharedIoProvider::Options options{.expected_dawn_revision =
                                              PULP_GPU_AUDIO_EXPECTED_DAWN_SHA};
    auto real = DawnSharedIoProvider::create(options);
    if (!real.provider)
        pulp::test::gpu_unavailable("Dawn shared-I/O provider unavailable: " + real.reason);
    const auto adapter = real.provider->provider_identity();
    if (adapter.adapter_vendor_id != 0x106b)
        SKIP("not an Apple GPU");
    real.provider.reset();

    // Each case replaces single lookups. The Metal device still comes from the
    // Dawn device, and the observer judges what it collected.
    const NativeLookupsForTesting device{.vendor_id = 0x106b, .device_id = 0};
    const auto create = [&](NativeLookupsForTesting lookups, std::uint32_t adapter_device_id) {
        options.native_device_for_testing = DawnSharedIoProvider::Options::NativeDeviceOverride{
            std::move(lookups), adapter_device_id};
        return DawnSharedIoProvider::create(options);
    };
    const auto refused = [&](NativeLookupsForTesting lookups, std::uint32_t adapter_device_id) {
        const auto result = create(std::move(lookups), adapter_device_id);
        return !result.provider && result.reason == "native_runtime_identity_mismatch";
    };
    // The provider runs, without a native identity.
    const auto unproven = [&](NativeLookupsForTesting lookups, std::uint32_t adapter_device_id) {
        const auto result = create(std::move(lookups), adapter_device_id);
        INFO(result.reason);
        REQUIRE(result.provider);
        return gate_shared_io_provider_identity(result.provider->provider_identity()) ==
               SharedIoProviderIdentityGate::NativeRuntimeUnavailable;
    };

    auto seen = device;
    seen.device_id = 8;
    CHECK(refused(seen, 7));
    CHECK(unproven(seen, 0));
    // The vendor lookup gave nothing, but the device ID was read.
    seen.vendor_id = 0;
    CHECK(refused(seen, 7));
    CHECK(unproven(seen, 0));
    seen.name = "";
    CHECK(refused(seen, 7));
    seen = device;
    seen.vendor_id = 0x1002;
    CHECK(refused(seen, 0));
    seen = device;
    seen.name = adapter.adapter_name + " (another)";
    CHECK(refused(seen, 0));

    // The adapter reports an ID that the native side could not confirm.
    CHECK(unproven(device, 7));
    // No Metal device was reached from the Dawn device.
    seen = device;
    seen.no_device = true;
    CHECK(unproven(seen, 0));

    seen = device;
    seen.device_id = 7;
    const auto confirmed = create(seen, 7);
    REQUIRE(confirmed.provider);
    CHECK(gate_shared_io_provider_identity(confirmed.provider->provider_identity()) ==
          SharedIoProviderIdentityGate::Authenticated);
}

TEST_CASE("The surface route finds the Metal device that Dawn uses",
          "[gpu_audio][shared_io][dawn][identity]") {
    using namespace pulp::gpu_audio::detail;
    DawnSharedIoProvider::Options options{.expected_dawn_revision =
                                              PULP_GPU_AUDIO_EXPECTED_DAWN_SHA};
    auto direct = DawnSharedIoProvider::create(options);
    if (!direct.provider)
        pulp::test::gpu_unavailable("Dawn shared-I/O provider unavailable: " + direct.reason);
    const auto expected = direct.provider->provider_identity();
    if (!expected.native_runtime_authenticated)
        SKIP("native runtime identity unavailable");

    options.native_device_for_testing = DawnSharedIoProvider::Options::NativeDeviceOverride{
        {.through_surface = true}, static_cast<std::uint32_t>(expected.adapter_device_id)};
    const auto routed = DawnSharedIoProvider::create(options);
    INFO(routed.reason);
    REQUIRE(routed.provider);
    const auto identity = routed.provider->provider_identity();
    CHECK(identity.native_runtime_authenticated);
    CHECK(identity.native_runtime_registry_id == expected.native_runtime_registry_id);
    CHECK(identity.native_runtime_name == expected.native_runtime_name);
    CHECK(identity.native_runtime_device_id == expected.native_runtime_device_id);
}

TEST_CASE("Calibrated admission accepts the identity of the real device",
          "[gpu_audio][shared_io][dawn][calibration]") {
    using namespace pulp::gpu_audio::detail;
    auto created =
        DawnSharedIoProvider::create({.expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA});
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn shared-I/O provider unavailable: " + created.reason);
    auto& provider = *created.provider;
    const auto identity = provider.provider_identity();
    if (gate_shared_io_provider_identity(identity) ==
        SharedIoProviderIdentityGate::NativeRuntimeUnavailable)
        SKIP("native runtime identity unavailable");
    INFO("adapter=" << identity.adapter_name << " device_id=" << identity.adapter_device_id);

    constexpr std::size_t kBytes = 64 * sizeof(float);
    SharedIoComputePlan plan;
    REQUIRE(plan.prepare(provider, {.slots = 1,
                                    .input_bytes_per_slot = kBytes,
                                    .output_bytes_per_slot = kBytes,
                                    .calibration_identity = {.model = 1,
                                                             .block_frames = 64,
                                                             .lead_blocks = 1,
                                                             .slots = 1,
                                                             .batch_width = 1,
                                                             .policy = 1,
                                                             .load = 1},
                                    .authenticated_calibration = true,
                                    .calibration_source_revision = "real-device-test"}));
    CHECK_FALSE(plan.telemetry().calibration_invalidated);
    plan.set_prediction_policy({.enabled = true, .minimum_samples = 1});
    const auto now_ns = [] {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    };
    constexpr std::uint64_t kHourNs = 3'600'000'000'000;
    // Nothing is learned yet, so even a generous deadline is refused.
    REQUIRE_FALSE(plan.acquire_input(1, now_ns() + kHourNs));

    auto input = plan.acquire_input(1, 0);
    REQUIRE(input);
    std::memset(input->bytes.data(), 0, kBytes);
    REQUIRE(plan.submit(SharedIoComputePlan::SubmitToken::admit(input->token)));
    std::optional<SharedIoComputePlan::Completion> done;
    REQUIRE(pulp::test::wait_for_condition(
        [&] {
            (void)plan.drain(now_ns());
            done = plan.pop_completion();
            return done.has_value();
        },
        std::chrono::milliseconds(2000)));
    const auto output = plan.acquire_output(*done);
    REQUIRE(output);
    REQUIRE(plan.release_output({output->token}));
    const auto learned = plan.prediction_estimate();
    REQUIRE(learned.samples == 1);
    REQUIRE(learned.ready);

    const auto receipts = plan.take_lifecycle_receipts();
    REQUIRE(receipts.size() == 1);
    const auto& real = receipts[0].provenance;
    CHECK(real.valid());
    CHECK(real.adapter_device_id == identity.adapter_device_id);
    auto contradicted = real;
    contradicted.native_runtime_device_id = real.adapter_device_id + 1;
    CHECK_FALSE(contradicted.valid());

    CHECK_FALSE(plan.acquire_input(2, now_ns() + 1));
    const auto admitted = plan.acquire_input(2, now_ns() + kHourNs);
    REQUIRE(admitted);
    REQUIRE(plan.cancel(SharedIoComputePlan::SubmitToken::admit(admitted->token, 0)));
    REQUIRE(plan.release());
}
