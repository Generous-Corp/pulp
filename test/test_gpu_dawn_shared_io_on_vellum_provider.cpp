// GPU audio on Vellum's provider library, the GPU device layer of a Vellum-UI
// tree. The library leaves Dawn's proc table to the host, so nothing GPU runs
// until someone registers gpu-runtime's native bootstrap. GPU audio registers
// it itself when no editor or format adapter has: the cases below start from
// a process where nothing has (each case runs in its own process).

#include "detail/dawn_shared_io_provider.hpp"
#include "detail/gpu_compute_acquisition.hpp"
#include "support/gpu_device_expectation.hpp"

#include <gpu_runtime/dawn_native_bootstrap.hpp>
#include <pulp/audio/buffer.hpp>
#include <pulp/format/headless.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/gpu_audio/gpu_convolver.hpp>
#include <pulp/render/gpu_compute.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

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

namespace {

// An effect that convolves through a GpuConvolver, as a plug-in would.
class GpuConvolverEffect final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "GpuConvolverEffect";
        d.manufacturer = "PulpTest";
        d.bundle_id = kBundle;
        d.version = "1.0.0";
        d.category = pulp::format::PluginCategory::Effect;
        d.input_buses = {{"In", 2}};
        d.output_buses = {{"Out", 2}};
        return d;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    bool has_editor() const override {
        return false;
    }
    void prepare(const pulp::format::PrepareContext& ctx) override {
        std::vector<float> ir(128);
        for (std::size_t i = 0; i < ir.size(); ++i)
            ir[i] = std::exp(-0.05f * static_cast<float>(i));
        node_ = std::make_unique<pulp::gpu_audio::GpuConvolver>(
            2u, static_cast<std::uint32_t>(ctx.max_buffer_size),
            static_cast<std::uint32_t>(ctx.sample_rate), ir);
        node_->set_provider_policy(pulp::gpu_audio::GpuConvolver::ProviderPolicy::StagedBlocking);
        prepared_ = node_->prepare();
    }
    void process(pulp::audio::BufferView<float>& out, const pulp::audio::BufferView<const float>& in,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        node_->process_block(in, out, static_cast<std::uint32_t>(out.num_samples()));
    }
    pulp::gpu_audio::GpuConvolver* node() const {
        return node_.get();
    }
    bool prepared() const {
        return prepared_;
    }

  private:
    std::unique_ptr<pulp::gpu_audio::GpuConvolver> node_;
    bool prepared_ = false;
};

} // namespace

TEST_CASE("An offline render through HeadlessHost takes the GPU path on Vellum's provider library",
          "[gpu-audio][vellum-provider][headless]") {
    require_no_bootstrap_yet();

    pulp::format::HeadlessHost host(
        [] { return std::unique_ptr<pulp::format::Processor>(new GpuConvolverEffect); });
    constexpr int kBlock = 64;
    host.prepare(48000.0, kBlock);
    auto* effect = host.processor_as<GpuConvolverEffect>();
    REQUIRE(effect != nullptr);
    REQUIRE(effect->prepared());
    const auto reason = effect->node()->gpu_unavailable_reason();
    if (no_gpu(reason))
        pulp::test::gpu_unavailable("no GPU adapter for GPU audio");
    INFO("reason " << static_cast<int>(reason));
    REQUIRE(reason == GpuAudioUnavailableReason::None);
    REQUIRE(effect->node()->gpu_available());

    pulp::audio::Buffer<float> in(2, kBlock), out(2, kBlock);
    float peak = 0.0f;
    for (int block = 0; block < 8; ++block) {
        for (std::uint32_t ch = 0; ch < 2; ++ch)
            for (int i = 0; i < kBlock; ++i)
                in.channel(ch)[i] = std::sin(0.07f * static_cast<float>(block * kBlock + i));
        const auto in_view = std::as_const(in).view();
        auto out_view = out.view();
        host.process(out_view, in_view);
        for (std::uint32_t ch = 0; ch < 2; ++ch)
            for (int i = 0; i < kBlock; ++i)
                peak = std::max(peak, std::abs(out.channel(ch)[i]));
    }
    CHECK(effect->node()->gpu_available());
    CHECK(peak > 0.01f);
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
