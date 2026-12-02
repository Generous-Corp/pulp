// The Dawn shared-I/O provider on Vellum's provider library, the GPU device
// layer of a Vellum-UI tree: it installs Dawn through the provider's exported
// native bootstrap and creates its device through the wgpu C API, and it
// refuses a test proc-table interposer, which that library cannot accept.

#include "detail/dawn_shared_io_provider.hpp"

#include <catch2/catch_test_macros.hpp>

using pulp::gpu_audio::detail::DawnSharedIoProvider;
using Availability = DawnSharedIoProvider::Availability;

TEST_CASE("Dawn shared-I/O provider creates on Vellum's provider library",
          "[gpu-audio][shared-io][vellum-provider]") {
    auto created = DawnSharedIoProvider::create({});
    if (created.availability == Availability::Unsupported) {
        // A host without a usable adapter says which requirement it lacks.
        CHECK_FALSE(created.reason.empty());
        CHECK(created.provider == nullptr);
        WARN("no GPU for the shared-I/O provider: " << created.reason);
        return;
    }
    INFO("reason: " << created.reason);
    REQUIRE(created.availability == Availability::Ready);
    REQUIRE(created.provider != nullptr);
    CHECK(created.provider->proc_table_install_count() == 1);
    CHECK_FALSE(created.provider->device_lost());
    CHECK(created.provider->alignment() > 0);

    // A second provider reuses the one installed table.
    auto second = DawnSharedIoProvider::create({});
    INFO("second reason: " << second.reason);
    REQUIRE(second.availability == Availability::Ready);
    CHECK(second.provider->proc_table_install_count() == 1);
}

TEST_CASE("Dawn shared-I/O provider refuses a proc-table interposer on Vellum's provider library",
          "[gpu-audio][shared-io][vellum-provider]") {
    static const int interposer = 0;
    DawnSharedIoProvider::Options options;
    options.proc_table_override_for_testing = &interposer;
    const auto refused = DawnSharedIoProvider::create(options);
    CHECK(refused.availability == Availability::InvalidProvider);
    CHECK(refused.reason == "proc_override_unsupported_on_provider");
    CHECK(refused.provider == nullptr);
}
