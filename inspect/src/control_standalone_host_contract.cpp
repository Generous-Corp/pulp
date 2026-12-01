// The canonical Standalone control host for a Standalone whose editor comes
// through the editor-host contract (an SDK whose UI comes from Vellum). It runs
// ControlInstalledHost, so session control, the controller lease and every
// projected-authority check are the same as the full composition's. It links
// no view layer: Motion (trace control), UI capture, input and observe, logs,
// runtime evaluation and GPU health are the full composition's
// (control_standalone_host.cpp). A host that loaded the editor's view layer
// would load its runtime libraries, which a library-validated host signed by
// another identity cannot.

#include <pulp/inspect/control_standalone_host.hpp>

#include "control_standalone_host_core.hpp"

#include <pulp/dataplane/value_channel_set.hpp>
#include <pulp/inspect/control_host_preflight.hpp>
#include <pulp/inspect/control_installed_host.hpp>
#include <pulp/inspect/control_telemetry_tap.hpp>
#include <pulp/inspect/trace_inspector.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace pulp::inspect {
namespace {

using namespace std::chrono_literals;
using standalone_core::has_capability;

#if defined(_MSC_VER)
#define PULP_CONTROL_COMPONENT_MARKER __declspec(dllexport)
#else
#define PULP_CONTROL_COMPONENT_MARKER __attribute__((used, visibility("default")))
#endif

extern "C" PULP_CONTROL_COMPONENT_MARKER const volatile char
    pulp_control_standalone_host_contract_markers_v1[] =
        "PULP_INSPECT_SHIPPING_MANIFEST_V1\0"
        "PULP_INSPECT_CAPABILITY_SESSION_DESCRIBE_V1\0"
        "PULP_INSPECT_CAPABILITY_SESSION_CONTROL_V1\0"
        "PULP_INSPECT_CAPABILITY_STATE_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_DIAGNOSTICS_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_TRACE_SESSION_CONTROL_V1\0"
        "PULP_INSPECT_CAPABILITY_STATE_WRITE_V1\0"
        "PULP_INSPECT_CAPABILITY_SEQUENCER_STATE_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_SEQUENCER_STATE_EDIT_V1\0"
        "PULP_INSPECT_CAPABILITY_TEST_INPUT_V1\0"
        "PULP_INSPECT_CAPABILITY_AUTHORING_TWEAKS_V1\0"
        "PULP_INSPECT_CAPABILITY_TELEMETRY_STREAM_V1\0"
        "PULP_INSPECT_CAPABILITY_SEQUENCER_TRANSPORT_LOOP_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_SEQUENCER_TRANSPORT_LOOP_WRITE_V1\0"
        "PULP_INSPECT_CAPABILITY_TIMELINE_DOCUMENT_SESSION_V1\0"
        "PULP_INSPECT_CAPABILITY_GRAPH_SAMPLE_REGION_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_GRAPH_SAMPLE_REGION_EDIT_V1\0"
        "PULP_INSPECT_CAPABILITY_VENDOR_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_VENDOR_GESTURE_V1\0"
        "PULP_INSPECT_CAPABILITY_VENDOR_RENDER_V1\0"
        "PULP_INSPECT_CAPABILITY_VENDOR_DESTRUCTIVE_V1";

#undef PULP_CONTROL_COMPONENT_MARKER

class ContractStandaloneControlHost final : public format::StandaloneControlHost {
  public:
    bool start(format::Processor& processor, state::StateStore& store,
               format::detail::StandaloneTestInputHost* test_input, double sample_rate,
               format::StandaloneControlUiMode) override {
        const auto handle = inherited_control_host_bootstrap_handle();
#ifdef _WIN32
        if (handle == nullptr)
#else
        if (handle < 0)
#endif
            return true;

        ControlHostPreflightDiagnostics diagnostics;
        auto bootstrap = receive_control_host_preflight(
            handle, 10s, std::chrono::system_clock::now(), &diagnostics);
        const auto manifest = standalone_core::installed_manifest();
        if (!bootstrap || bootstrap->enrollment_id.empty() || !manifest)
            return false;

        processor_ = &processor;
        store_ = &store;
        sample_region_target_ = detail::create_standalone_sample_region_target(
            processor, store, sample_region_generation_);
        test_input_ = test_input;
        sample_rate_ = sample_rate;
        main_thread_ = std::this_thread::get_id();

        queue_ = std::make_shared<standalone_core::MainThreadQueue>();
        rpc_ = std::make_shared<InspectorMainThreadRpc>(
            InspectorMainThreadRpc::Config{2s, 64},
            [queue = queue_](std::function<void()> task) { return queue->post(std::move(task)); },
            [thread = main_thread_] { return std::this_thread::get_id() == thread; });

        sequencer_channel_ = detail::create_standalone_sequencer_state_channel(processor);
        auto host_executor = standalone_core::make_host_executor({
            .processor = &processor,
            .store = store_,
            .rpc = rpc_,
            .main_thread = main_thread_,
            .manifest = &*manifest,
            .stable_generation = [this] { return stable_generation(); },
            .sample_region_target = [this]() -> std::shared_ptr<ControlSampleRegionTarget> {
                if (!sample_region_target_ || !sample_region_target_->uses_state_store(*store_))
                    return {};
                sample_region_target_->set_preparation_context(sample_rate_, 0);
                return sample_region_target_;
            },
            .sequencer_channel = sequencer_channel_,
            .sequencer_transport = [this]() -> playback::MasterTransport* {
                return author_hooks_.sequencer_transport ? author_hooks_.sequencer_transport()
                                                         : nullptr;
            },
        });

        author_hooks_ = detail::create_standalone_control_author_hooks(processor);
        if (has_capability(*manifest, InspectorCapability::AuthoringTweaks) &&
            !author_hooks_.apply_authoring)
            return false;
        if (has_capability(*manifest, InspectorCapability::TestInput) &&
            (!test_input_ || !std::isfinite(sample_rate_) || sample_rate_ <= 0.0))
            return false;

        std::optional<ControlInstalledHostDevelopmentConfig> development;
        if (has_capability(*manifest, InspectorCapability::DiagnosticsRead) ||
            has_capability(*manifest, InspectorCapability::TestInput) ||
            has_capability(*manifest, InspectorCapability::AuthoringTweaks)) {
            auto callbacks = standalone_core::make_development_callbacks({
                .test_input = test_input_,
                .sample_rate = sample_rate_,
                .author_diagnostics = author_hooks_.diagnostics,
            });
            development = ControlInstalledHostDevelopmentConfig{
                .manifest = *manifest,
                .read_diagnostics = std::move(callbacks.read_diagnostics),
                .apply_test_note = std::move(callbacks.apply_test_note),
                .apply_test_transport = std::move(callbacks.apply_test_transport),
                .release_test_input = std::move(callbacks.release_test_input),
                .apply_authoring = author_hooks_.apply_authoring,
            };
        }

        if (has_capability(*manifest, InspectorCapability::TelemetryStream)) {
            telemetry_ = std::make_shared<ControlTelemetryTap>(
                ControlTelemetryTapConfig{.enabled = true, .maximum_queued_frames = 2});
            processor.visit_value_channels([this](dataplane::ValueChannelSet* channels) {
                if (channels)
                    (void)telemetry_->attach(channels->attach_telemetry(),
                                             author_hooks_.telemetry_classifier);
            });
        }

        installed_ = ControlInstalledHost::start_composed(
            {
                .bootstrap = std::move(*bootstrap),
                .main_thread_rpc = rpc_,
                .trace_inspector = std::make_shared<TraceInspector>(),
                .telemetry = telemetry_,
                .development = std::move(development),
                .host_executor = std::move(host_executor),
            },
            {});
        if (!installed_ || !installed_->ready()) {
            stop();
            return false;
        }
        return true;
    }

    void stop() noexcept override {
        if (installed_)
            installed_->stop();
        installed_.reset();
        if (rpc_)
            rpc_->cancel_and_wait();
        if (queue_)
            queue_->close();
        telemetry_.reset();
        rpc_.reset();
        queue_.reset();
        author_hooks_ = {};
        processor_ = nullptr;
        store_ = nullptr;
        test_input_ = nullptr;
        sample_rate_ = 0.0;
        sequencer_channel_.reset();
        sample_region_target_.reset();
        sample_region_generation_ = {};
    }

    bool ready() const noexcept override {
        return !installed_ || installed_->ready();
    }

    void poll() noexcept override {
        if (queue_)
            queue_->pump();
        if (telemetry_)
            telemetry_->poll();
    }

  private:
    std::unique_ptr<ControlInstalledHost> installed_;
    std::shared_ptr<standalone_core::MainThreadQueue> queue_;
    std::shared_ptr<InspectorMainThreadRpc> rpc_;
    std::shared_ptr<ControlTelemetryTap> telemetry_;
    std::shared_ptr<state::SequencerStateChannel> sequencer_channel_;
    format::Processor* processor_ = nullptr;
    state::StateStore* store_ = nullptr;
    format::detail::StandaloneTestInputHost* test_input_ = nullptr;
    double sample_rate_ = 0.0;
    std::thread::id main_thread_;
    detail::StandaloneControlAuthorHooks author_hooks_;
    std::shared_ptr<ControlSampleRegionTarget> sample_region_target_;
    ControlSampleRegionGeneration sample_region_generation_;

    std::optional<std::uint64_t> stable_generation() const noexcept {
        if (!store_)
            return std::nullopt;
        const auto state = store_->state_generation();
        if (!store_->state_snapshot_is_current(state))
            return std::nullopt;
        return state;
    }
};

} // namespace

std::unique_ptr<format::StandaloneControlHost> make_control_standalone_host() {
    return std::make_unique<ContractStandaloneControlHost>();
}

// Runtime evaluation is the full composition's.
#define PULP_CONTROL_STANDALONE_REGISTRY_REFUSES_RUNTIME_EVALUATOR 1
#include "control_standalone_registry.inc"
#undef PULP_CONTROL_STANDALONE_REGISTRY_REFUSES_RUNTIME_EVALUATOR

} // namespace pulp::inspect
