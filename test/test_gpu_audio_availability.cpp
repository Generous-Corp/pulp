// The GPU-audio force seam, the unavailable reason it reports, and the static
// adapter facts. The force is process-global, so this suite runs on its own
// (each case is its own ctest process) and never spawns threads inside a
// force scope.

#include <pulp/gpu_audio/gpu_audio_availability.hpp>

#include <catch2/catch_test_macros.hpp>

#include <pulp/gpu_audio/gpu_audio_capability.hpp>
#include <pulp/gpu_audio/gpu_audio_transport.hpp>
#include <pulp/gpu_audio/gpu_convolver.hpp>

#include "detail/gpu_compute_acquisition.hpp"

#if PULP_TEST_HAS_GPU_COMPUTE
#include <pulp/gpu_audio/gpu_multi_convolver.hpp>
#include <pulp/gpu_audio/gpu_stft.hpp>
#include <pulp/gpu_audio/spectral_stack.hpp>
#include <pulp/render/gpu_compute.hpp>

#include "support/allow_software_gpu_audio.hpp"
#include "support/fake_gpu_compute.hpp"
#endif
#if PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO
#include "detail/dawn_shared_io_provider.hpp"
#endif

#include <memory>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>
#include "support/gpu_device_expectation.hpp"

using namespace pulp::gpu_audio;
using pulp::audio::BufferView;

namespace {

constexpr std::uint32_t kChannels = 2;
constexpr std::uint32_t kBlock = 64;
constexpr std::uint32_t kRate = 48000;
constexpr int kBlocks = 12;

std::vector<float> test_ir() {
    std::vector<float> ir(300);
    for (std::size_t i = 0; i < ir.size(); ++i)
        ir[i] = std::cos(0.05f * static_cast<float>(i)) * std::exp(-0.01f * static_cast<float>(i));
    return ir;
}

std::vector<float> test_input(std::uint32_t channel) {
    std::vector<float> x(static_cast<std::size_t>(kBlocks) * kBlock);
    for (std::size_t i = 0; i < x.size(); ++i)
        x[i] = std::sin(0.1f * static_cast<float>(i) + 0.7f * static_cast<float>(channel)) +
               0.3f * std::sin(0.37f * static_cast<float>(i));
    return x;
}

std::vector<float> direct_convolution(const std::vector<float>& x, const std::vector<float>& ir) {
    std::vector<float> y(x.size(), 0.0f);
    for (std::size_t n = 0; n < x.size(); ++n) {
        double acc = 0.0;
        for (std::size_t k = 0; k < ir.size() && k <= n; ++k)
            acc += static_cast<double>(ir[k]) * x[n - k];
        y[n] = static_cast<float>(acc);
    }
    return y;
}

// The node's own block path, called directly (not hosted), so every block is
// decided inside its call.
std::vector<std::vector<float>> render(GpuConvolver& node,
                                       const std::vector<std::vector<float>>& input) {
    std::vector<std::vector<float>> out(kChannels, std::vector<float>(input[0].size(), 0.0f));
    std::vector<const float*> in_ptrs(kChannels);
    std::vector<float*> out_ptrs(kChannels);
    for (int b = 0; b < kBlocks; ++b) {
        const auto offset = static_cast<std::size_t>(b) * kBlock;
        for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
            in_ptrs[ch] = input[ch].data() + offset;
            out_ptrs[ch] = out[ch].data() + offset;
        }
        BufferView<const float> iv(in_ptrs.data(), kChannels, kBlock);
        BufferView<float> ov(out_ptrs.data(), kChannels, kBlock);
        node.process_block(iv, ov, kBlock);
    }
    return out;
}

// The tolerance the GPU convolver golden test holds the GPU path to.
void require_matches_reference(const std::vector<std::vector<float>>& out,
                               const std::vector<std::vector<float>>& input,
                               const std::vector<float>& ir) {
    for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
        const auto ref = direct_convolution(input[ch], ir);
        for (std::size_t n = 0; n < ref.size(); ++n) {
            INFO("channel " << ch << " sample " << n);
            REQUIRE(std::abs(out[ch][n] - ref[n]) < 1e-2f * (1.0f + std::abs(ref[n])));
        }
    }
}

GpuAudioCapabilityReport hosted_report(GpuConvolver& node) {
    GpuAudioTransport transport;
    REQUIRE(transport.prepare(&node, {.ring_blocks = 8}));
    const auto report = transport.capability_report();
    transport.release();
    return report;
}

void require_forced_convolver(GpuAudioForce force, GpuAudioUnavailableReason expected) {
    REQUIRE(std::getenv("PULP_GPU_AUDIO_FORCE") == nullptr);
    ScopedGpuAudioForce scope(force);
    REQUIRE(scope.engaged());
    REQUIRE(forced_unavailable_reason() == expected);

    const auto ir = test_ir();
    GpuConvolver node(kChannels, kBlock, kRate, ir);
    REQUIRE(node.set_provider_policy(GpuConvolver::ProviderPolicy::StagedBlocking));
    REQUIRE(node.prepare());
    // Acquisition failed as on a GPU-less machine, and the node says why.
    CHECK_FALSE(node.gpu_available());
    CHECK(node.gpu_unavailable_reason() == expected);

    const auto report = hosted_report(node);
    CHECK(report.prepared);
    CHECK(report.unavailable_reason == expected);
    CHECK_FALSE(report.gpu_kernel_available);
    CHECK(validate_gpu_audio_capability(report).accepted());

    // The real CPU fallback carries the stream at the GPU path's tolerance.
    std::vector<std::vector<float>> input;
    for (std::uint32_t ch = 0; ch < kChannels; ++ch)
        input.push_back(test_input(ch));
    require_matches_reference(render(node, input), input, ir);
}

} // namespace

TEST_CASE("Forced unavailable GPU convolver runs its CPU path and says why",
          "[gpu_audio][force][forced-unavailable]") {
    require_forced_convolver(GpuAudioForce::Unavailable,
                             GpuAudioUnavailableReason::ForcedUnavailable);
}

TEST_CASE("Forced software GPU convolver runs its CPU path and says why",
          "[gpu_audio][force][forced-software]") {
    require_forced_convolver(GpuAudioForce::Software, GpuAudioUnavailableReason::ForcedSoftware);
}

// The negative control for the forced cases: the same node, unforced, on a
// host with a GPU reports a prepared kernel and no reason.
TEST_CASE("Unforced GPU convolver reports a GPU kernel and no reason",
          "[gpu_audio][force][unforced][gpu]") {
    REQUIRE(std::getenv("PULP_GPU_AUDIO_FORCE") == nullptr);
    REQUIRE(forced_unavailable_reason() == GpuAudioUnavailableReason::None);
    const auto ir = test_ir();
    GpuConvolver node(kChannels, kBlock, kRate, ir);
    REQUIRE(node.set_provider_policy(GpuConvolver::ProviderPolicy::StagedBlocking));
    REQUIRE(node.prepare());
    if (!node.gpu_available()) {
        // The node still names a concrete hardware reason, never a force.
        CHECK(node.gpu_unavailable_reason() != GpuAudioUnavailableReason::None);
        CHECK(node.gpu_unavailable_reason() != GpuAudioUnavailableReason::ForcedUnavailable);
        CHECK(node.gpu_unavailable_reason() != GpuAudioUnavailableReason::NotPrepared);
        pulp::test::gpu_unavailable(
            "no GPU compute device available (Skia/Dawn not built, or no adapter)");
    }
    CHECK(node.gpu_unavailable_reason() == GpuAudioUnavailableReason::None);
    const auto report = hosted_report(node);
    CHECK(report.prepared);
    CHECK(report.gpu_kernel_available);
    CHECK(report.unavailable_reason == GpuAudioUnavailableReason::None);
    CHECK(validate_gpu_audio_capability(report).accepted());

    std::vector<std::vector<float>> input;
    for (std::uint32_t ch = 0; ch < kChannels; ++ch)
        input.push_back(test_input(ch));
    require_matches_reference(render(node, input), input, ir);
}

TEST_CASE("An unprepared GPU convolver reports NotPrepared", "[gpu_audio][force]") {
    GpuConvolver node(kChannels, kBlock, kRate, test_ir());
    CHECK(node.gpu_unavailable_reason() == GpuAudioUnavailableReason::NotPrepared);
    GpuAudioTransport transport;
    const auto report = transport.capability_report();
    CHECK(report.unavailable_reason == GpuAudioUnavailableReason::NotPrepared);
    CHECK(validate_gpu_audio_capability(report).accepted());
}

TEST_CASE("Force scopes refuse to nest", "[gpu_audio][force][nesting]") {
    REQUIRE(std::getenv("PULP_GPU_AUDIO_FORCE") == nullptr);
    REQUIRE(forced_unavailable_reason() == GpuAudioUnavailableReason::None);

    // The guard ScopedGpuAudioForce asserts on: the second entry is refused
    // and changes nothing.
    REQUIRE(detail::try_enter_force_scope(GpuAudioForce::Unavailable));
    CHECK(forced_unavailable_reason() == GpuAudioUnavailableReason::ForcedUnavailable);
    CHECK_FALSE(detail::try_enter_force_scope(GpuAudioForce::Software));
    CHECK(forced_unavailable_reason() == GpuAudioUnavailableReason::ForcedUnavailable);
    detail::leave_force_scope();
    CHECK(forced_unavailable_reason() == GpuAudioUnavailableReason::None);

    // After the scope ends, a new one may begin, and its end restores None.
    {
        ScopedGpuAudioForce scope(GpuAudioForce::Software);
        CHECK(scope.engaged());
        CHECK(forced_unavailable_reason() == GpuAudioUnavailableReason::ForcedSoftware);
        // While it is live the guard still refuses a second entry.
        CHECK_FALSE(detail::try_enter_force_scope(GpuAudioForce::Unavailable));
        CHECK(forced_unavailable_reason() == GpuAudioUnavailableReason::ForcedSoftware);
    }
    CHECK(forced_unavailable_reason() == GpuAudioUnavailableReason::None);
}

TEST_CASE("A forced acquisition refuses an owned and a leased device alike",
          "[gpu_audio][force][acquisition]") {
    REQUIRE(std::getenv("PULP_GPU_AUDIO_FORCE") == nullptr);
    ScopedGpuAudioForce scope(GpuAudioForce::Unavailable);
    REQUIRE(scope.engaged());
    CHECK(detail::acquisition_blocked() == GpuAudioUnavailableReason::ForcedUnavailable);
#if PULP_TEST_HAS_GPU_COMPUTE
    const auto owned = detail::acquire_compute();
    CHECK(owned.device == nullptr);
    CHECK(owned.owned == nullptr);
    CHECK(owned.reason == GpuAudioUnavailableReason::ForcedUnavailable);
    // Any non-null pointer stands in for a lease: a forced acquisition must
    // not even look at it.
    auto* lease = reinterpret_cast<pulp::render::GpuCompute*>(std::uintptr_t{0x10});
    const auto leased = detail::acquire_compute(lease);
    CHECK(leased.device == nullptr);
    CHECK(leased.reason == GpuAudioUnavailableReason::ForcedUnavailable);
#endif
}

#if PULP_TEST_HAS_GPU_COMPUTE
TEST_CASE("GPU audio refuses a device that runs on the CPU", "[gpu_audio][acquisition]") {
    pulp::test::FakeGpuCompute lease;
    CHECK(detail::acquire_compute(&lease).device == &lease);
    lease.set_adapter_type("integrated-gpu");
    CHECK(detail::acquire_compute(&lease).device == &lease);
    lease.set_adapter_type("cpu");
    const auto leased = detail::acquire_compute(&lease);
    CHECK(leased.device == nullptr);
    CHECK(leased.reason == GpuAudioUnavailableReason::SoftwareAdapterOnly);
    {
        const pulp::test::ScopedSoftwareGpuAudio software;
        CHECK(detail::acquire_compute(&lease).device == &lease);
        {
            const pulp::test::ScopedSoftwareGpuAudio nested;
        }
        CHECK(detail::acquire_compute(&lease).device == &lease);
    }
    CHECK(detail::acquire_compute(&lease).device == nullptr);

    // This node has no CPU path, so its caller must be able to say why it failed.
    GpuMultiConvolver multi(64, kRate, {{1.0f, 0.5f}, {0.25f}});
    CHECK(multi.gpu_unavailable_reason() == GpuAudioUnavailableReason::NotPrepared);
    auto software_device = std::make_unique<pulp::test::FakeGpuCompute>();
    software_device->set_adapter_type("cpu");
    CHECK_FALSE(detail::prepare_gpu_multi_convolver_with(multi, std::move(software_device)));
    CHECK(multi.gpu_unavailable_reason() == GpuAudioUnavailableReason::SoftwareAdapterOnly);
    REQUIRE(detail::prepare_gpu_multi_convolver_with(
        multi, std::make_unique<pulp::test::FakeGpuCompute>()));
    CHECK(multi.gpu_unavailable_reason() == GpuAudioUnavailableReason::None);

    auto own = pulp::render::GpuCompute::create();
    if (!own || !own->initialize_standalone())
        return;
    const bool software = own->capabilities().adapter_type == "cpu";
    const auto owned = detail::acquire_compute();
    CHECK((owned.device == nullptr) == software);
    CHECK((GpuMultiConvolver(64, kRate, {{1.0f}}).prepare()) == !software);
    CHECK(owned.owned.get() == owned.device);
    CHECK(owned.reason == (software ? GpuAudioUnavailableReason::SoftwareAdapterOnly
                                    : GpuAudioUnavailableReason::None));
}
#endif

TEST_CASE("Adapter facts describe the adapter without creating a device",
          "[gpu_audio][adapter-facts]") {
    const auto facts = adapter_facts();
    if (!facts.queried)
        SKIP("this build cannot query an adapter without a device");
    if (!facts.adapter_found)
        pulp::test::gpu_unavailable("no WebGPU adapter on this host");
    WARN("adapter_facts: backend="
         << facts.backend << " type=" << facts.adapter_type
         << " fallback=" << facts.is_fallback_adapter
         << " maxStorageBufferBindingSize=" << facts.max_storage_buffer_binding_size
         << " maxComputeWorkgroupSizeX=" << facts.max_compute_workgroup_size_x
         << " maxComputeInvocationsPerWorkgroup=" << facts.max_compute_invocations_per_workgroup);
    CHECK_FALSE(facts.backend.empty());
    CHECK(facts.max_storage_buffer_binding_size > 0);
    CHECK(facts.max_compute_workgroup_size_x > 0);
    CHECK(facts.max_compute_invocations_per_workgroup > 0);
#if defined(__APPLE__)
    CHECK(facts.backend == "metal");
#endif

    // Cached: one probe until a device loss or a refresh invalidates it,
    // and each copy keeps its values whatever later calls do.
    const auto probes = detail::adapter_probe_count();
    const auto again = adapter_facts();
    CHECK(detail::adapter_probe_count() == probes);
    CHECK(again.backend == facts.backend);
    detail::note_device_lost();
    const auto after_loss = adapter_facts();
    CHECK(detail::adapter_probe_count() == probes + 1);
    CHECK(after_loss.max_storage_buffer_binding_size == facts.max_storage_buffer_binding_size);
    const auto refreshed = refresh_adapter_facts();
    CHECK(detail::adapter_probe_count() == probes + 2);
    CHECK(refreshed.backend == facts.backend);
    // A failed acquisition reads the same cache instead of probing again.
    (void)detail::classify_failed_acquisition();
    CHECK(detail::adapter_probe_count() == probes + 2);

    // The facts report hardware, not policy: a force does not hide them.
    ScopedGpuAudioForce scope(GpuAudioForce::Unavailable);
    CHECK(refresh_adapter_facts().adapter_found);
}

// Registered separately with PULP_GPU_AUDIO_FORCE=unavailable in its
// environment; hidden from the default run, which has no such variable.
TEST_CASE("The force environment variable wins over a scope",
          "[.gpu-audio-force-env][gpu_audio][force]") {
    const char* env = std::getenv("PULP_GPU_AUDIO_FORCE");
    REQUIRE(env != nullptr);
    REQUIRE(forced_unavailable_reason() == GpuAudioUnavailableReason::ForcedUnavailable);
    {
        ScopedGpuAudioForce scope(GpuAudioForce::Software);
        CHECK_FALSE(scope.engaged());
        CHECK(forced_unavailable_reason() == GpuAudioUnavailableReason::ForcedUnavailable);
    }
    GpuConvolver node(kChannels, kBlock, kRate, test_ir());
    REQUIRE(node.prepare());
    CHECK_FALSE(node.gpu_available());
    CHECK(node.gpu_unavailable_reason() == GpuAudioUnavailableReason::ForcedUnavailable);
    const auto report = hosted_report(node);
    CHECK(report.unavailable_reason == GpuAudioUnavailableReason::ForcedUnavailable);
    CHECK(validate_gpu_audio_capability(report).accepted());
}

#if PULP_TEST_HAS_GPU_COMPUTE
// A lent device is refused under the force exactly like an owned one; each
// case's unforced control shows the same lease is otherwise used.
TEST_CASE("A forced GpuStft and GpuSpectralStack refuse a lent device",
          "[gpu_audio][force][leased]") {
    REQUIRE(std::getenv("PULP_GPU_AUDIO_FORCE") == nullptr);
    std::vector<float> frame(256, 0.25f), spectrum(512, 0.0f);
    pulp::test::FakeGpuCompute lease;
    {
        ScopedGpuAudioForce force(GpuAudioForce::Unavailable);
        REQUIRE(force.engaged());
        GpuStft stft;
        REQUIRE(stft.prepare(256, pulp::signal::WindowFunction::Type::hann, 0.0f, &lease));
        CHECK_FALSE(stft.gpu_available());
        CHECK_FALSE(stft.analyze(frame.data(), spectrum.data()));
        GpuSpectralStack stack;
        REQUIRE(stack.prepare(256, 64, 2, &lease));
        CHECK_FALSE(stack.available());
        CHECK(lease.fft_calls() == 0);
        CHECK(lease.stack_calls() == 0);
    }
    GpuStft stft;
    REQUIRE(stft.prepare(256, pulp::signal::WindowFunction::Type::hann, 0.0f, &lease));
    CHECK(stft.gpu_available());
    CHECK(stft.analyze(frame.data(), spectrum.data()));
    CHECK(lease.fft_calls() == 1);
    GpuSpectralStack stack;
    REQUIRE(stack.prepare(256, 64, 2, &lease));
    CHECK(stack.available());
}

TEST_CASE("A forced GpuMultiConvolver refuses an injected device",
          "[gpu_audio][force][prepare-on]") {
    REQUIRE(std::getenv("PULP_GPU_AUDIO_FORCE") == nullptr);
    const std::vector<std::vector<float>> irs{{1.0f, 0.5f}, {0.25f}};
    {
        ScopedGpuAudioForce force(GpuAudioForce::Unavailable);
        REQUIRE(force.engaged());
        GpuMultiConvolver node(64, kRate, irs);
        CHECK_FALSE(detail::prepare_gpu_multi_convolver_with(
            node, std::make_unique<pulp::test::FakeGpuCompute>()));
        CHECK_FALSE(node.gpu_available());
    }
    GpuMultiConvolver node(64, kRate, irs);
    CHECK(detail::prepare_gpu_multi_convolver_with(node,
                                                   std::make_unique<pulp::test::FakeGpuCompute>()));
    CHECK(node.gpu_available());
}
#endif

#if PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO
TEST_CASE("A forced shared Dawn provider creates no device", "[gpu_audio][force][dawn-shared]") {
    REQUIRE(std::getenv("PULP_GPU_AUDIO_FORCE") == nullptr);
    {
        ScopedGpuAudioForce force(GpuAudioForce::Software);
        REQUIRE(force.engaged());
        const auto created = detail::DawnSharedIoProvider::create({});
        CHECK(created.provider == nullptr);
        CHECK(created.reason == "forced_software");
    }
    {
        ScopedGpuAudioForce force(GpuAudioForce::Unavailable);
        REQUIRE(force.engaged());
        const auto created = detail::DawnSharedIoProvider::create({});
        CHECK(created.provider == nullptr);
        CHECK(created.reason == "forced_unavailable");
    }
    // Control: unforced, the reason is never a force (a provider may or may
    // not create on this host).
    const auto created = detail::DawnSharedIoProvider::create({});
    CHECK(created.reason.rfind("forced_", 0) != 0);
}
#endif

#if defined(NDEBUG)
// Release builds refuse a nested scope rather than asserting; the outer
// scope stays in effect and the inner one changes nothing, even on exit.
TEST_CASE("A nested ScopedGpuAudioForce is refused and leaves the outer in force",
          "[gpu_audio][force][nesting]") {
    REQUIRE(std::getenv("PULP_GPU_AUDIO_FORCE") == nullptr);
    ScopedGpuAudioForce outer(GpuAudioForce::Unavailable);
    REQUIRE(outer.engaged());
    {
        ScopedGpuAudioForce inner(GpuAudioForce::Software);
        CHECK_FALSE(inner.engaged());
        CHECK(forced_unavailable_reason() == GpuAudioUnavailableReason::ForcedUnavailable);
    }
    CHECK(forced_unavailable_reason() == GpuAudioUnavailableReason::ForcedUnavailable);
}
#endif

TEST_CASE("A provider's reason follows what it actually prepared", "[gpu_audio][force][reason]") {
    using Reason = GpuAudioUnavailableReason;
    constexpr auto resolve = detail::resolve_provider_unavailable_reason;
    // A prepared shared provider or a staged device leaves nothing to explain.
    STATIC_REQUIRE(resolve(true, true, false, Reason::ForcedUnavailable) == Reason::None);
    STATIC_REQUIRE(resolve(false, false, true, Reason::NoAdapter) == Reason::None);
    // A shared provider retained unprepared (kept to drain it) failed to
    // initialize, whatever the staged path said.
    STATIC_REQUIRE(resolve(true, false, false, Reason::None) == Reason::DeviceInitFailed);
    // Otherwise the staged acquisition's own reason stands.
    STATIC_REQUIRE(resolve(false, false, false, Reason::ForcedSoftware) == Reason::ForcedSoftware);
    STATIC_REQUIRE(resolve(false, false, false, Reason::NoDeviceLayer) == Reason::NoDeviceLayer);
}
