// Lifecycle receipts must survive running out of memory at any point, while
// they are taken and while the plan is prepared again.
// This executable replaces operator new so that one chosen allocation fails,
// which is why it is not part of a test group.

#include "detail/shared_io_compute_plan.hpp"
#include "harness/fake_shared_io_provider.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

namespace {

// Allocations left before the one that fails; negative means none fails.
thread_local long allocations_until_failure = -1;

void* allocate(std::size_t bytes) {
    if (allocations_until_failure >= 0 && allocations_until_failure-- == 0)
        throw std::bad_alloc();
    if (void* memory = std::malloc(bytes == 0 ? 1 : bytes))
        return memory;
    throw std::bad_alloc();
}

} // namespace

void* operator new(std::size_t bytes) {
    return allocate(bytes);
}
void* operator new[](std::size_t bytes) {
    return allocate(bytes);
}
void operator delete(void* memory) noexcept {
    std::free(memory);
}
void operator delete[](void* memory) noexcept {
    std::free(memory);
}
void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}
void operator delete[](void* memory, std::size_t) noexcept {
    std::free(memory);
}

namespace {

using namespace pulp::gpu_audio::detail;

class AuthenticatedProvider final : public pulp::test::FakeSharedIoProvider {
  public:
    AuthenticatedProvider() {
        identity = authenticated_fake_identity();
        // provider_identity() copies this inside a noexcept call, so no string
        // may allocate: libstdc++ keeps at most 15 characters inline.
        identity.provider_revision = "fake-v1";
        complete_in_submit = true;
        drain_completes = true;
    }
    const SharedIoProviderIdentity* calibration_identity_view() const noexcept override {
        return &identity;
    }
};

} // namespace

namespace {

// Longer than any small-string buffer, so every copy allocates.
SharedIoComputePlan::Config calibrated(char revision) {
    return {.slots = 1,
            .input_bytes_per_slot = 16,
            .output_bytes_per_slot = 16,
            .calibration_identity = {.model = 1,
                                     .block_frames = 64,
                                     .lead_blocks = 1,
                                     .slots = 1,
                                     .batch_width = 1,
                                     .policy = 1,
                                     .load = 1},
            .authenticated_calibration = true,
            .calibration_source_revision = std::string(96, revision)};
}

void run_blocks(SharedIoComputePlan& plan, std::uint64_t count) {
    for (std::uint64_t sequence = 1; sequence <= count; ++sequence) {
        const auto input = plan.acquire_input(sequence, 0);
        REQUIRE(input);
        REQUIRE(plan.submit({input->token, 0}));
        REQUIRE(plan.drain(0) == 1);
        const auto completion = plan.pop_completion();
        REQUIRE(completion);
        const auto output = plan.acquire_output(*completion);
        REQUIRE(output);
        REQUIRE(plan.release_output({output->token}));
    }
}

} // namespace

TEST_CASE("Lifecycle receipts keep their provenance when taking them runs out of memory",
          "[gpu_audio][shared_io][g3][allocation]") {
    AuthenticatedProvider provider;
    SharedIoComputePlan plan;
    const auto config = calibrated('r');
    REQUIRE(plan.prepare(provider, config));
    constexpr std::uint64_t kReceipts = 3;
    run_blocks(plan, kReceipts);

    // Fail the first allocation, then the second, and so on until none fails.
    std::vector<SharedIoComputePlan::LifecycleReceipt> receipts;
    long failures = 0;
    for (bool taken = false; !taken; failures += taken ? 0 : 1) {
        REQUIRE(failures < 1000);
        allocations_until_failure = failures;
        try {
            receipts = plan.take_lifecycle_receipts();
            taken = true;
        } catch (const std::bad_alloc&) {
        }
        allocations_until_failure = -1;
    }
    // One failure for the array and at least one per receipt.
    CHECK(failures > static_cast<long>(kReceipts));
    REQUIRE(receipts.size() == kReceipts);
    for (std::size_t index = 0; index < receipts.size(); ++index) {
        CAPTURE(index);
        CHECK(receipts[index].sequence == index + 1);
        CHECK(receipts[index].provenance.source_revision == config.calibration_source_revision);
        CHECK(receipts[index].provenance.valid());
        CHECK(receipts[index].provenance_ref == nullptr);
    }
    CHECK(plan.take_lifecycle_receipts().empty());
    REQUIRE(plan.release());
}

TEST_CASE("Receipts nobody took keep their provenance when preparing again runs out of memory",
          "[gpu_audio][shared_io][g3][allocation]") {
    const auto first = calibrated('a');
    const auto second = calibrated('b');
    // Fail the first allocation of the second preparation, then the second, and
    // so on until none fails.
    long failures = 0;
    for (bool prepared = false; !prepared; failures += prepared ? 0 : 1) {
        REQUIRE(failures < 1000);
        CAPTURE(failures);
        AuthenticatedProvider provider;
        SharedIoComputePlan plan;
        REQUIRE(plan.prepare(provider, first));
        run_blocks(plan, 1);
        REQUIRE(plan.release());

        allocations_until_failure = failures;
        try {
            prepared = plan.prepare(provider, second);
        } catch (const std::bad_alloc&) {
        }
        const bool failed = allocations_until_failure < 0;
        allocations_until_failure = -1;
        REQUIRE(prepared != failed);

        const auto receipts = plan.take_lifecycle_receipts();
        if (prepared) {
            CHECK(receipts.empty());
        } else {
            CHECK_FALSE(plan.prepared());
            REQUIRE(receipts.size() == 1);
            CHECK(receipts[0].provenance.source_revision == first.calibration_source_revision);
        }
        REQUIRE(plan.release());
    }
    CHECK(failures > 4);
}
