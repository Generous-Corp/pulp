// GPU audio on Vellum's provider library, the GPU device layer of a Vellum-UI
// tree. The library leaves Dawn's proc table to the host, so nothing GPU runs
// until someone registers gpu-runtime's native bootstrap. GPU audio registers
// it itself when no editor or format adapter has: the cases below start from
// a process where nothing has (each case runs in its own process).

#include "detail/dawn_shared_io_provider.hpp"
#include "detail/gpu_compute_acquisition.hpp"
#include "support/gpu_device_expectation.hpp"

#include <gpu_runtime/dawn_native_bootstrap.hpp>
#include <pulp/render/gpu_compute.hpp>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>

using pulp::gpu_audio::GpuAudioUnavailableReason;
using pulp::gpu_audio::detail::DawnSharedIoProvider;
using Availability = DawnSharedIoProvider::Availability;

namespace {

constexpr const char* kBundle = "com.pulp.test.gpu-audio-provider-bootstrap";

bool no_gpu(GpuAudioUnavailableReason reason) {
    return reason == GpuAudioUnavailableReason::NoAdapter ||
           reason == GpuAudioUnavailableReason::SoftwareAdapterOnly;
}

// Nothing in this process has bootstrapped Dawn yet: a device created directly,
// bypassing GPU audio, does not initialize. Without this the cases below would
// not show that GPU audio bootstrapped it.
void require_no_bootstrap_yet() {
    auto direct = pulp::render::GpuCompute::create();
    REQUIRE(direct != nullptr);
    REQUIRE_FALSE(direct->initialize_standalone());
}

} // namespace

TEST_CASE("GPU audio bootstraps Dawn on Vellum's provider library with no editor",
          "[gpu-audio][vellum-provider]") {
    require_no_bootstrap_yet();

    auto acquired = pulp::gpu_audio::detail::acquire_compute();
    if (no_gpu(acquired.reason))
        pulp::test::gpu_unavailable("no GPU adapter for GPU audio");
    INFO("reason " << static_cast<int>(acquired.reason));
    REQUIRE(acquired.reason == GpuAudioUnavailableReason::None);
    REQUIRE(acquired.device != nullptr);

    auto shared = DawnSharedIoProvider::create({});
    INFO("shared-I/O reason: " << shared.reason);
    REQUIRE(shared.availability == Availability::Ready);
    CHECK(shared.provider->proc_table_install_count() == 1);

    // A format adapter or the Vellum editor registers the same revision later,
    // with its bundle; that is still accepted.
    std::string error;
    CHECK(gpu_runtime::register_native_dawn_bootstrap(kBundle, &error));
    INFO("bundle registration: " << error);
    CHECK(error.empty());
}

TEST_CASE("GPU audio accepts a bundle registration made before it on Vellum's provider library",
          "[gpu-audio][vellum-provider]") {
    std::string error;
    REQUIRE(gpu_runtime::register_native_dawn_bootstrap(kBundle, &error));

    auto acquired = pulp::gpu_audio::detail::acquire_compute();
    if (no_gpu(acquired.reason))
        pulp::test::gpu_unavailable("no GPU adapter for GPU audio");
    REQUIRE(acquired.reason == GpuAudioUnavailableReason::None);
    REQUIRE(acquired.device != nullptr);
    auto shared = DawnSharedIoProvider::create({});
    INFO("shared-I/O reason: " << shared.reason);
    CHECK(shared.availability == Availability::Ready);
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
