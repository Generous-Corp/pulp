#include <pulp/inspect/control_standalone_host.hpp>

#include <pulp/format/processor.hpp>
#include <pulp/format/standalone.hpp>
#include <pulp/format/view_bridge.hpp>
#include <pulp/host/signal_graph_control.hpp>
#include <pulp/inspect/console_capture.hpp>
#include <pulp/inspect/control_gpu_health_provider.hpp>
#include <pulp/inspect/control_gpu_health_read_executor.hpp>
#include <pulp/inspect/control_gpu_health_view_adapter.hpp>
#include <pulp/inspect/control_host_preflight.hpp>
#include <pulp/inspect/control_installed_host.hpp>
#include <pulp/inspect/control_main_thread_executor.hpp>
#include <pulp/inspect/control_manifest.hpp>
#include <pulp/inspect/control_sample_region_edit_executor.hpp>
#include <pulp/inspect/control_sample_region_read_executor.hpp>
#include <pulp/inspect/control_sequencer_state_executor.hpp>
#include <pulp/inspect/control_sequencer_transport_executor.hpp>
#include <pulp/inspect/control_signal_graph_executor.hpp>
#include <pulp/inspect/control_standalone_ui_adapter.hpp>
#include <pulp/inspect/control_state_read_executor.hpp>
#include <pulp/inspect/control_state_write_executor.hpp>
#include <pulp/inspect/control_vendor_operation_executor.hpp>
#include <pulp/inspect/motion_inspector.hpp>
#include <pulp/inspect/motion_scrubber.hpp>
#include <pulp/inspect/runtime_eval_component.hpp>
#include <pulp/render/gpu_surface.hpp>
#include <pulp/runtime/crypto.hpp>
#include <pulp/view/frame_clock.hpp>
#include <pulp/view/inspector.hpp>
#include <pulp/view/motion.hpp>
#include <pulp/view/screenshot.hpp>
#include <pulp/view/screenshot_compare.hpp>
#include <pulp/view/scripted_ui.hpp>
#include <pulp/dataplane/value_channel_set.hpp>
#include <pulp/view/window_host.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace pulp::inspect {
namespace {

using namespace std::chrono_literals;

#if defined(_MSC_VER)
#define PULP_CONTROL_COMPONENT_MARKER __declspec(dllexport)
#else
#define PULP_CONTROL_COMPONENT_MARKER __attribute__((used, visibility("default")))
#endif

extern "C" PULP_CONTROL_COMPONENT_MARKER const volatile char
    pulp_control_standalone_host_markers_v1[] =
        "PULP_INSPECT_SHIPPING_MANIFEST_V1\0"
        "PULP_INSPECT_CAPABILITY_SESSION_DESCRIBE_V1\0"
        "PULP_INSPECT_CAPABILITY_SESSION_CONTROL_V1\0"
        "PULP_INSPECT_CAPABILITY_STATE_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_UI_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_DIAGNOSTICS_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_LOGS_READ_V1\0"
        "PULP_INSPECT_CAPABILITY_CAPTURE_IMAGE_V1\0"
        "PULP_INSPECT_CAPABILITY_UI_INPUT_V1\0"
        "PULP_INSPECT_CAPABILITY_TRACE_CONTROL_V1\0"
        "PULP_INSPECT_CAPABILITY_TRACE_SESSION_CONTROL_V1\0"
        "PULP_INSPECT_CAPABILITY_GPU_HEALTH_READ_V1\0"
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

bool has_capability(const ControlManifest& manifest, InspectorCapability capability) {
    return std::ranges::find(manifest.capabilities, capability) != manifest.capabilities.end();
}

std::optional<std::string> random_evidence_id() noexcept {
    try {
        const auto bytes = runtime::secure_random_bytes(16);
        return bytes ? std::optional<std::string>{runtime::hex_encode(*bytes)} : std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

std::atomic<detail::StandaloneSequencerStateChannelFactory>& sequencer_channel_factory() {
    static std::atomic<detail::StandaloneSequencerStateChannelFactory> factory{nullptr};
    return factory;
}

std::atomic<detail::StandaloneRuntimeEvaluatorFactory>& evaluator_factory() {
    static std::atomic<detail::StandaloneRuntimeEvaluatorFactory> factory{nullptr};
    return factory;
}

std::atomic<detail::StandaloneControlAuthorHooksFactory>& author_hooks_factory() {
    static std::atomic<detail::StandaloneControlAuthorHooksFactory> factory{nullptr};
    return factory;
}

std::atomic<detail::StandaloneTimelineDocumentSessionFactory>& timeline_document_session_factory() {
    static std::atomic<detail::StandaloneTimelineDocumentSessionFactory> factory{nullptr};
    return factory;
}

std::atomic<detail::StandaloneSignalGraphAuthorityFactory>& signal_graph_authority_factory() {
    static std::atomic<detail::StandaloneSignalGraphAuthorityFactory> factory{nullptr};
    return factory;
}

std::atomic<detail::StandaloneSampleRegionTargetFactory>& sample_region_target_factory() {
    static std::atomic<detail::StandaloneSampleRegionTargetFactory> factory{nullptr};
    return factory;
}

std::atomic<StandaloneVendorOperationsFactory>& vendor_operations_factory() {
    static std::atomic<StandaloneVendorOperationsFactory> factory{nullptr};
    return factory;
}

/// Keeps only handlers for operations the exact manifest declares, so code
/// that drifted from the build-time declaration can never be reached.
std::shared_ptr<const ControlVendorOperationHandlers>
declared_vendor_handlers(const ControlManifest& manifest,
                         const std::shared_ptr<const ControlVendorOperationHandlers>& bound) {
    if (!bound || manifest.vendor_operations.empty())
        return {};
    const auto table =
        parse_control_vendor_operations(manifest.vendor_operations, manifest.bundle_id);
    if (!table)
        return {};
    auto declared = std::make_shared<ControlVendorOperationHandlers>();
    for (const auto& operation : table->operations())
        if (const auto* handler = bound->find(operation.id))
            (void)declared->add(operation.id, *handler);
    return declared;
}

std::filesystem::path current_executable() {
#ifdef __APPLE__
    std::uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    std::vector<char> buffer(size);
    if (size == 0 || _NSGetExecutablePath(buffer.data(), &size) != 0)
        return {};
    std::error_code error;
    auto result = std::filesystem::weakly_canonical(buffer.data(), error);
    return error ? std::filesystem::path{} : result;
#else
    return {};
#endif
}

std::optional<ControlManifest> installed_manifest() {
    const auto executable = current_executable();
    if (executable.empty())
        return std::nullopt;
    const auto sidecar = executable.filename().string() + ".inspector-capabilities.json";
    for (const auto& directory : control_sidecar_directories(executable.parent_path())) {
        std::ifstream input(directory / sidecar, std::ios::binary);
        if (!input)
            continue;
        const std::string bytes((std::istreambuf_iterator<char>(input)),
                                std::istreambuf_iterator<char>());
        return parse_control_manifest(bytes);
    }
    return std::nullopt;
}

class MainThreadQueue {
  public:
    bool post(std::function<void()> task) {
        if (!task)
            return false;
        std::lock_guard lock(mutex_);
        if (closed_ || tasks_.size() >= 64)
            return false;
        tasks_.push_back(std::move(task));
        return true;
    }

    void pump() noexcept {
        std::function<void()> task;
        {
            std::lock_guard lock(mutex_);
            if (closed_ || tasks_.empty())
                return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        try {
            task();
        } catch (...) {
        }
    }

    void close() noexcept {
        std::lock_guard lock(mutex_);
        closed_ = true;
        tasks_.clear();
    }

  private:
    std::mutex mutex_;
    std::deque<std::function<void()>> tasks_;
    bool closed_ = false;
};

class HeadlessViewWindow final : public view::WindowHost {
  public:
    explicit HeadlessViewWindow(view::View& root) : root_(root) {}

    void show() override {
        visible_ = true;
    }
    void hide() override {
        visible_ = false;
    }
    bool is_visible() const override {
        return visible_;
    }
    void repaint() override {}
    void set_close_callback(std::function<void()> callback) override {
        close_ = std::move(callback);
    }
    void run_event_loop() override {}
    ContentSize get_content_size() const override {
        const auto bounds = root_.local_bounds();
        return {static_cast<std::uint32_t>(std::max(1.0f, bounds.width)),
                static_cast<std::uint32_t>(std::max(1.0f, bounds.height))};
    }
    std::vector<std::uint8_t> capture_back_buffer_png() override {
        const auto size = get_content_size();
        auto result = view::capture_view(root_, size.width, size.height, 1.0f);
        return result.ok ? std::move(result.png) : std::vector<std::uint8_t>{};
    }
    bool supports_back_buffer_capture() const override {
        return true;
    }

  private:
    view::View& root_;
    std::function<void()> close_;
    bool visible_ = false;
};

view::View* find_unique_view(view::View& root, std::string_view id) {
    view::View* found = nullptr;
    bool duplicate = false;
    const auto visit = [&](const auto& self, view::View& node) -> void {
        if (node.id() == id) {
            duplicate = found != nullptr;
            found = &node;
        }
        for (std::size_t index = 0; index < node.child_count(); ++index)
            self(self, *node.child_at(index));
    };
    visit(visit, root);
    return duplicate ? nullptr : found;
}

choc::value::Value without_geometry(choc::value::ValueView value) {
    if (value.isObject()) {
        auto result = choc::value::createObject("");
        value.visitObjectMembers([&](std::string_view name, choc::value::ValueView child) {
            if (name != "bounds")
                result.addMember(name, without_geometry(child));
        });
        return result;
    }
    if (value.isArray()) {
        auto result = choc::value::createEmptyArray();
        for (std::uint32_t index = 0; index < value.size(); ++index)
            result.addArrayElement(without_geometry(value[index]));
        return result;
    }
    return choc::value::Value(value);
}

TestInputApplyResult test_input_result(format::detail::StandaloneTestInputResult result) {
    switch (result) {
    case format::detail::StandaloneTestInputResult::Applied:
        return TestInputApplyResult::success();
    case format::detail::StandaloneTestInputResult::InvalidArgument:
        return TestInputApplyResult::failure("invalid_argument", "test input was invalid");
    case format::detail::StandaloneTestInputResult::QueueFull:
        return TestInputApplyResult::failure("queue_full", "test input queue is full");
    }
    return TestInputApplyResult::failure("invalid_argument", "test input was rejected");
}

ControlExecutionOutcome unavailable_operation() {
    return {
        .terminal_state = ControlReceiptState::Failed,
        .result = {.result_code = ControlResultCode::NotBuilt,
                   .explanation =
                       "this Standalone host does not compose the requested typed executor"},
    };
}

class CanonicalStandaloneControlHost final : public format::StandaloneControlHost {
  public:
    bool start(format::Processor& processor, state::StateStore& store,
               format::detail::StandaloneTestInputHost* test_input, double sample_rate,
               format::StandaloneControlUiMode ui_mode) override {
        std::optional<ControlHostBootstrapRecord> bootstrap;
        std::optional<ControlManifest> manifest;
        if (pending_bootstrap_ && pending_manifest_) {
            bootstrap = std::move(pending_bootstrap_);
            manifest = std::move(pending_manifest_);
            pending_bootstrap_.reset();
            pending_manifest_.reset();
        } else {
            const auto handle = inherited_control_host_bootstrap_handle();
#ifdef _WIN32
            if (handle == nullptr)
#else
            if (handle < 0)
#endif
                return true;

            ControlHostPreflightDiagnostics diagnostics;
            bootstrap = receive_control_host_preflight(
                handle, 10s, std::chrono::system_clock::now(), &diagnostics);
            manifest = installed_manifest();
        }
        if (!bootstrap || bootstrap->enrollment_id.empty() || !manifest)
            return false;

        processor_ = &processor;
        store_ = &store;
        sample_region_target_ = detail::create_standalone_sample_region_target(
            processor, store, sample_region_generation_);
        test_input_ = test_input;
        sample_rate_ = sample_rate;
        main_thread_ = std::this_thread::get_id();
        const auto editor_open_requested_at = std::chrono::steady_clock::now();

        const bool needs_ui = has_capability(*manifest, InspectorCapability::CaptureImage) ||
                              has_capability(*manifest, InspectorCapability::UiRead) ||
                              has_capability(*manifest, InspectorCapability::LogsRead) ||
                              has_capability(*manifest, InspectorCapability::AuthoringTweaks) ||
                              has_capability(*manifest, InspectorCapability::UiInput) ||
                              has_capability(*manifest, InspectorCapability::TraceControl) ||
                              has_capability(*manifest, InspectorCapability::RuntimeEval) ||
                              has_capability(*manifest, InspectorCapability::GpuHealthRead);
        const bool needs_ui_executor =
            has_capability(*manifest, InspectorCapability::CaptureImage) ||
            has_capability(*manifest, InspectorCapability::UiInput) ||
            has_capability(*manifest, InspectorCapability::RuntimeEval);
        const bool needs_ui_targets =
            has_capability(*manifest, InspectorCapability::CaptureImage) ||
            has_capability(*manifest, InspectorCapability::UiInput);
        if (needs_ui && ui_mode == format::StandaloneControlUiMode::DeferToEditor &&
            !view_bridge_) {
            pending_bootstrap_ = std::move(bootstrap);
            pending_manifest_ = std::move(manifest);
            return true;
        }

        queue_ = std::make_shared<MainThreadQueue>();
        rpc_ = std::make_shared<InspectorMainThreadRpc>(
            InspectorMainThreadRpc::Config{2s, 64},
            [queue = queue_](std::function<void()> task) { return queue->post(std::move(task)); },
            [thread = main_thread_] { return std::this_thread::get_id() == thread; });

        auto state_read = make_control_state_read_executor(
            [this](const ControlAdmissionPlan& plan) -> std::optional<ControlStateReadSource> {
                const auto generation = stable_generation();
                if (!generation)
                    return std::nullopt;
                return ControlStateReadSource{.registration_id = plan.registration_id,
                                              .host_tier = ControlHostTier::Standalone,
                                              .store = store_,
                                              .state_generation = *generation,
                                              .catalog_generation =
                                                  store_->parameter_display_revision() + 1,
                                              .is_sensitive = [](state::ParamID) { return false; }};
            });
        auto sample_region_read =
            make_control_sample_region_read_executor([this](const ControlAdmissionPlan& plan) {
                if (std::this_thread::get_id() != main_thread_ || !store_ ||
                    !sample_region_target_ || !sample_region_target_->uses_state_store(*store_))
                    return std::shared_ptr<ControlSampleRegionTarget>{};
                sample_region_target_->set_preparation_context(sample_rate_, 0);
                return sample_region_target_;
            });
        auto sample_region_edit =
            make_control_sample_region_edit_executor([this](const ControlAdmissionPlan& plan) {
                if (std::this_thread::get_id() != main_thread_ || !store_ ||
                    !sample_region_target_ || !sample_region_target_->uses_state_store(*store_))
                    return std::shared_ptr<ControlSampleRegionTarget>{};
                sample_region_target_->set_preparation_context(sample_rate_, 0);
                return sample_region_target_;
            });
        ControlMainThreadExecutor main_sample_region_read(rpc_, std::move(sample_region_read));
        auto fenced_sample_region_read = main_sample_region_read.executor();
        ControlMainThreadExecutor main_sample_region_edit(rpc_, std::move(sample_region_edit));
        auto fenced_sample_region_edit = main_sample_region_edit.executor();
        auto state_write = make_control_state_write_executor(
            [this](const ControlAdmissionPlan& plan) -> std::optional<ControlStateWriteTarget> {
                const auto generation = stable_generation();
                if (!generation)
                    return std::nullopt;
                return ControlStateWriteTarget{.registration_id = plan.registration_id,
                                               .host_tier = ControlHostTier::Standalone,
                                               .store = store_,
                                               .state_generation = *generation};
            });
        ControlMainThreadExecutor main_state_write(rpc_, std::move(state_write));
        auto fenced_state_write = main_state_write.executor();
        if (has_capability(*manifest, InspectorCapability::GpuHealthRead)) {
            gpu_health_evidence_id_ = random_evidence_id();
            if (const auto trace_id = random_evidence_id())
                gpu_health_trace_id_ = "trace-" + *trace_id;
            gpu_health_provider_ =
                std::make_shared<ControlGpuHealthProvider>(ControlGpuHealthProvider::Config{
                    .pulp_build_id = manifest->build_id,
                    .gpu_evidence_id = gpu_health_evidence_id_,
                    .trace_evidence_id = gpu_health_trace_id_,
                    .seed_blank_first_frame =
                        std::getenv("PULP_GPU_HEALTH_SEED_BLANK_FRAME") != nullptr});
            if (!gpu_health_provider_->begin_editor_open(ControlGpuHealthProvider::CacheState::cold,
                                                         editor_open_requested_at))
                return false;
        }
        auto gpu_health_read = make_control_gpu_health_read_executor(
            [provider = gpu_health_provider_](
                const ControlAdmissionPlan& plan) -> std::optional<ControlGpuHealthReadSource> {
                if (!provider)
                    return std::nullopt;
                return ControlGpuHealthReadSource{
                    .registration_id = plan.registration_id,
                    .instance_id = plan.instance_id,
                    .publication_id = plan.publication_id,
                    .read_result = [provider] { return provider->snapshot(); }};
            });
        sequencer_channel_ = detail::create_standalone_sequencer_state_channel(processor);
        auto sequencer_target =
            [this](const ControlAdmissionPlan& plan) -> std::optional<ControlSequencerStateTarget> {
            if (!sequencer_channel_)
                return std::nullopt;
            return ControlSequencerStateTarget{.registration_id = plan.registration_id,
                                               .host_tier = ControlHostTier::Standalone,
                                               .channel = sequencer_channel_.get()};
        };
        // Both sequencer operations touch UI-side channel state, so both are
        // fenced onto the host main thread rather than only the mutating one.
        ControlMainThreadExecutor main_sequencer_read(
            rpc_, make_control_sequencer_state_read_executor(sequencer_target));
        auto fenced_sequencer_read = main_sequencer_read.executor();
        ControlMainThreadExecutor main_sequencer_edit(
            rpc_, make_control_sequencer_state_edit_executor(sequencer_target));
        auto fenced_sequencer_edit = main_sequencer_edit.executor();
        ControlSequencerTransportTargetResolver sequencer_transport_target =
            [this](const ControlAdmissionPlan& plan)
            -> std::optional<ControlSequencerTransportTarget> {
            if (!author_hooks_.sequencer_transport)
                return std::nullopt;
            auto* transport = author_hooks_.sequencer_transport();
            if (!transport)
                return std::nullopt;
            return ControlSequencerTransportTarget{.registration_id = plan.registration_id,
                                                   .host_tier = ControlHostTier::Standalone,
                                                   .transport = transport};
        };
        ControlMainThreadExecutor main_transport_read(
            rpc_, make_control_sequencer_transport_read_executor(sequencer_transport_target));
        auto fenced_transport_read = main_transport_read.executor();
        ControlMainThreadExecutor main_transport_write(
            rpc_, make_control_sequencer_transport_write_executor(sequencer_transport_target));
        auto fenced_transport_write = main_transport_write.executor();
        auto timeline_document_session = make_control_timeline_document_session_executor(
            [](const ControlAdmissionPlan& plan)
                -> std::optional<ControlTimelineDocumentSessionSource> {
                return detail::create_standalone_timeline_document_session_source(plan);
            });
        auto signal_graph_route =
            make_control_signal_graph_executor([&processor](const ControlAdmissionPlan&) {
                return detail::create_standalone_signal_graph_authority(processor);
            });
        ControlMainThreadExecutor main_graph_file(rpc_, signal_graph_route);
        auto graph_file_reload = main_graph_file.executor();
        // Vendor handlers touch the Processor and its StateStore, so they are
        // fenced onto the host main thread like every other state operation.
        const auto vendor_handlers = declared_vendor_handlers(
            *manifest, create_standalone_vendor_operations(processor, store));
        ControlMainThreadExecutor main_vendor(
            rpc_, make_control_vendor_operation_executor(vendor_handlers));
        auto fenced_vendor = main_vendor.executor();
        ControlOperationExecutor state_executor =
            [state_read = std::move(state_read), state_write = std::move(fenced_state_write),
             vendor = std::move(fenced_vendor), sequencer_read = std::move(fenced_sequencer_read),
             sequencer_edit = std::move(fenced_sequencer_edit),
             gpu_health_read = std::move(gpu_health_read),
             transport_read = std::move(fenced_transport_read),
             transport_write = std::move(fenced_transport_write),
             timeline_document_session = std::move(timeline_document_session),
             sample_region_read = std::move(fenced_sample_region_read),
             sample_region_edit = std::move(fenced_sample_region_edit),
             signal_graph_route = std::move(signal_graph_route),
             graph_file_reload = std::move(graph_file_reload)](
                const ControlAdmissionPlan& plan, const ControlRequestEnvelope& request,
                const ControlExecutionContext& context) {
                if (request.operation_id == "dev.pulp.state/read@1")
                    return state_read(plan, request, context);
                if (request.operation_id == "dev.pulp.state/parameter-gesture@1")
                    return state_write(plan, request, context);
                if (request.operation_id == "dev.pulp.sequencer/state.read@1")
                    return sequencer_read(plan, request, context);
                if (request.operation_id == "dev.pulp.sequencer/state.edit@1")
                    return sequencer_edit(plan, request, context);
                if (request.operation_id == "dev.pulp.gpu/health.read@1")
                    return gpu_health_read(plan, request, context);
                if (request.operation_id == "dev.pulp.sequencer/transport.loop.read@1")
                    return transport_read(plan, request, context);
                if (request.operation_id == "dev.pulp.sequencer/transport.loop.write@1")
                    return transport_write(plan, request, context);
                if (request.operation_id == "dev.pulp.graph/sample-region.read@1")
                    return sample_region_read(plan, request, context);
                if (request.operation_id == "dev.pulp.graph/sample-region.edit@1")
                    return sample_region_edit(plan, request, context);
                if (request.operation_id == "dev.pulp.graph/modulation-route.edit@1")
                    return signal_graph_route(plan, request, context);
                if (request.operation_id == "dev.pulp.graph/file.reload@1")
                    return graph_file_reload(plan, request, context);
                if (request.operation_id == "dev.pulp.timeline/document-session@1")
                    return timeline_document_session(plan, request, context);
                if (is_control_vendor_operation_id(request.operation_id))
                    return vendor(plan, request, context);
                return unavailable_operation();
            };

        if (needs_ui && !view_bridge_) {
            owned_view_bridge_ = std::make_unique<format::ViewBridge>(processor, store);
            std::string view_error;
            if (!owned_view_bridge_->open(&view_error))
                return false;
            owned_root_ = owned_view_bridge_->release_view();
            if (!owned_root_)
                return false;
            view_bridge_ = owned_view_bridge_.get();
            root_ = owned_root_.get();
        }
        if (!root_) {
            owned_root_ = std::make_unique<view::View>();
            root_ = owned_root_.get();
            root_->set_id("control-root");
            root_->set_bounds({0, 0, 1, 1});
        }

        author_hooks_ = detail::create_standalone_control_author_hooks(processor);
        if (has_capability(*manifest, InspectorCapability::AuthoringTweaks) &&
            !author_hooks_.apply_authoring)
            return false;
        if (has_capability(*manifest, InspectorCapability::TestInput) &&
            (!test_input_ || !std::isfinite(sample_rate_) || sample_rate_ <= 0.0))
            return false;
        std::optional<ControlInstalledHostUiConfig> ui;
        view::motion::Coordinator::instance().reset();
        view::motion::CostAttributor::instance().reset();
        view::motion::Coordinator::instance().bind(frame_clock_);
        last_frame_tick_ = std::chrono::steady_clock::now();
        if (author_hooks_.motion_cost_probe)
            view::motion::CostAttributor::instance().set_probe(author_hooks_.motion_cost_probe);
        motion_ = std::make_unique<MotionInspector>(*root_);
        if (needs_ui) {
            if (!window_) {
                owned_window_ = std::make_unique<HeadlessViewWindow>(*root_);
                window_ = owned_window_.get();
                root_->set_window_host(window_);
                view_bridge_->notify_attached();
            }
            if (!author_hooks_.motion_fixture_path.empty() &&
                !scrubber_.load_fixture(author_hooks_.motion_fixture_path))
                return false;

            if (gpu_health_provider_) {
                gpu_health_view_adapter_ = ControlGpuHealthViewAdapter::create({
                    .provider = gpu_health_provider_,
                    .analyze_png =
                        [](const std::vector<std::uint8_t>& png) {
                            const auto stats = view::analyze_screenshot_content(png);
                            return ControlGpuHealthViewAdapter::ContentStats{
                                .valid = stats.valid,
                                .passes_content_floor = stats.passes_content_floor(),
                                .total_pixels = stats.total_pixels,
                                .opaque_coverage = stats.opaque_coverage,
                                .unique_colors = stats.unique_colors};
                        },
                    .capture_back_buffer_png =
                        [this] {
                            return window_ ? window_->capture_back_buffer_png()
                                           : std::vector<std::uint8_t>{};
                        },
                    .frame_evidence =
                        [this] {
                            ControlGpuHealthProvider::FrameObservation frame;
                            frame.lifecycle_id = gpu_health_lifecycle_id_;
                            frame.observed_cache_state = ControlGpuHealthProvider::CacheState::cold;
                            frame.cache_provenance =
                                ControlGpuHealthProvider::CacheProvenance::fresh_process;
                            frame.trace_evidence_id = gpu_health_trace_id_;
                            // The host producer answers for the frame the adapter
                            // just captured: capture_back_buffer_png() runs before
                            // this lambda, so the query reads that exact frame's
                            // outcome. Hosts without submission evidence keep the
                            // WindowHost default of false, so an absent producer is
                            // never read as evidence.
                            frame.gpu_submission_observed =
                                window_ && window_->last_frame_gpu_submission_observed();
                            // Submission is producer evidence rather than a
                            // missing-trace category. Derive every remaining
                            // category from the evidence this frame actually has.
                            frame.missing_trace_categories =
                                gpu_health_provider_->derive_missing_trace_categories(frame);
                            const auto* surface = window_ ? window_->gpu_surface() : nullptr;
                            if (!surface)
                                return frame;
                            const auto adapter = surface->adapter_info();
                            using SurfaceAdapterType = render::GpuSurface::AdapterType;
                            using ControlAdapterType =
                                ControlGpuHealthProvider::AdapterIdentity::Type;
                            const auto adapter_type = [type = adapter.adapter_type] {
                                switch (type) {
                                case SurfaceAdapterType::integrated_gpu:
                                    return ControlAdapterType::integrated_gpu;
                                case SurfaceAdapterType::discrete_gpu:
                                    return ControlAdapterType::discrete_gpu;
                                case SurfaceAdapterType::cpu:
                                    return ControlAdapterType::cpu;
                                case SurfaceAdapterType::unknown:
                                    return ControlAdapterType::unknown;
                                }
                                return ControlAdapterType::unknown;
                            }();
                            frame.adapter = ControlGpuHealthProvider::AdapterIdentity{
                                .available = adapter.available,
                                .native_bridge = adapter.native_bridge,
                                .type = adapter_type,
                                .null_backend = adapter.null_backend,
                                .backend = adapter.backend_type,
                                .name = adapter.name,
                                .vendor = adapter.vendor,
                                .architecture = adapter.architecture,
                            };
                            return frame;
                        },
                });
                if (!gpu_health_view_adapter_)
                    return false;
            }

            if (has_capability(*manifest, InspectorCapability::RuntimeEval)) {
                if (!manifest->unsafe_runtime_eval_acknowledged)
                    return false;
                auto evaluator =
                    detail::create_standalone_runtime_evaluator(processor, *view_bridge_);
                if (!evaluator || !evaluator->capabilities().can_evaluate ||
                    !evaluator->capabilities().can_interrupt)
                    return false;
                evaluator_ = std::move(evaluator);
            }

            if (needs_ui_executor) {
                ControlInstalledHostUiConfig ui_config{
                    .manifest = *manifest,
                    .runtime_evaluator = evaluator_,
                    .redact_runtime_eval_result =
                        [](std::string_view) {
                            return std::optional<std::string>{R"({"redacted":true})"};
                        },
                };
                if (needs_ui_targets)
                    ui_config.make_targets = [this](const ControlHostOpenResult& binding)
                        -> std::optional<ControlInstalledHostUiTargets> {
                        if (!root_ || !window_)
                            return std::nullopt;
                        ui_adapter_ = ControlStandaloneUiAdapter::create({
                            .root = *root_,
                            .window = *window_,
                            .instance_id = binding.instance_id,
                            .instance_generation = binding.instance_generation,
                            .view_generation = binding.publication_id,
                            .capture_scale = 1.0f,
                        });
                        if (!ui_adapter_)
                            return std::nullopt;
                        return ControlInstalledHostUiTargets{
                            .capture_source = ui_adapter_,
                            .target_adapter = ui_adapter_,
                            .view_generation = binding.publication_id,
                        };
                    };
                ui = std::move(ui_config);
            }

            console_ = std::make_shared<ConsoleCapture>();
            view_bridge_->visit_scripted_ui([this](view::ScriptedUiSession* scripted) {
                if (!scripted || !console_)
                    return;
                log_session_ = scripted;
                log_subscription_ = scripted->add_log_callback(console_->callback());
            });
        }

        const bool needs_development =
            has_capability(*manifest, InspectorCapability::UiRead) ||
            has_capability(*manifest, InspectorCapability::DiagnosticsRead) ||
            has_capability(*manifest, InspectorCapability::LogsRead) ||
            has_capability(*manifest, InspectorCapability::TestInput) ||
            has_capability(*manifest, InspectorCapability::AuthoringTweaks);
        std::optional<ControlInstalledHostDevelopmentConfig> development;
        if (needs_development) {
            std::function<ControlLogPage(std::uint64_t, std::size_t)> read_logs;
            if (log_session_) {
                read_logs = [this](std::uint64_t after, std::size_t limit) {
                    ControlLogPage page;
                    if (!console_ || !log_session_)
                        return page;
                    std::uint64_t next = 0;
                    auto entries = console_->entries_since(after, next);
                    if (entries.size() > limit) {
                        entries.resize(limit);
                        next = entries.back().seq;
                    }
                    page.next_sequence = next;
                    for (const auto& entry : entries) {
                        page.entries.push_back({.sequence = entry.seq,
                                                .level = entry.level.substr(0, 32),
                                                .message = entry.message.substr(
                                                    0, kControlDevelopmentMaximumTextBytes)});
                    }
                    return page;
                };
            }
            development = ControlInstalledHostDevelopmentConfig{
                .manifest = *manifest,
                .observe_ui = [this](const ControlUiObservationRequest& request)
                    -> std::optional<ControlUiObservation> {
                    if (!root_)
                        return std::nullopt;
                    view::View* selected = root_;
                    if (!request.selector.empty()) {
                        auto selector = request.selector;
                        if (selector.starts_with('#'))
                            selector.erase(selector.begin());
                        selected = find_unique_view(*root_, selector);
                        if (!selected)
                            return std::nullopt;
                    }
                    const auto count = view::ViewInspector::count_views(*selected);
                    if (count > 10'000)
                        return std::nullopt;
                    auto json = view::ViewInspector::to_json(*selected);
                    if (!request.include_geometry) {
                        try {
                            json = choc::json::toString(without_geometry(choc::json::parse(json)),
                                                        false);
                        } catch (...) {
                            return std::nullopt;
                        }
                    }
                    return ControlUiObservation{.tree_json = std::move(json),
                                                .generation = root_->root_structure_generation(),
                                                .node_count = count};
                },
                .read_diagnostics =
                    [this] {
                        std::vector<ControlDiagnosticItem> items;
                        if (test_input_) {
                            const auto transport = test_input_->transport_snapshot();
                            items.push_back(
                                {.id = "standalone.test-input",
                                 .severity = ControlDiagnosticSeverity::Info,
                                 .message = "transport=" +
                                            std::string(transport.playing ? "playing" : "stopped") +
                                            ", midi_overflow_count=" +
                                            std::to_string(test_input_->midi_overflow_count())});
                        }
                        if (author_hooks_.diagnostics) {
                            auto author = author_hooks_.diagnostics();
                            items.insert(items.end(), std::make_move_iterator(author.begin()),
                                         std::make_move_iterator(author.end()));
                        }
                        return items;
                    },
                .read_logs = std::move(read_logs),
                .apply_test_note =
                    [this](const ControlTestNoteInput& input) {
                        if (!test_input_)
                            return TestInputApplyResult::failure(
                                "test_input_unavailable", "standalone test input is unavailable");
                        return test_input_result(test_input_->inject_note(
                            {.kind = input.note_on
                                         ? format::detail::StandaloneTestMidiKind::NoteOn
                                         : format::detail::StandaloneTestMidiKind::NoteOff,
                             .channel = static_cast<std::uint8_t>(input.channel + 1),
                             .note = input.note,
                             .velocity = static_cast<std::uint8_t>(
                                 std::lround(std::clamp(input.velocity, 0.0, 1.0) * 127.0))}));
                    },
                .apply_test_transport =
                    [this](const ControlTestTransportInput& input) {
                        if (!test_input_ || !std::isfinite(sample_rate_) || sample_rate_ <= 0.0)
                            return TestInputApplyResult::failure(
                                "test_input_unavailable",
                                "standalone transport input is unavailable");
                        const auto samples =
                            input.position_beats * 60.0 / input.tempo_bpm * sample_rate_;
                        if (!std::isfinite(samples) || samples < 0.0 ||
                            samples > static_cast<double>(std::numeric_limits<std::int64_t>::max()))
                            return TestInputApplyResult::failure(
                                "invalid_argument", "transport position exceeds the host range");
                        return test_input_result(test_input_->update_transport(
                            {.playing = input.playing,
                             .position_samples = static_cast<std::int64_t>(std::llround(samples)),
                             .tempo_bpm = input.tempo_bpm}));
                    },
                .release_test_input =
                    [this](TestInputReleaseReason) {
                        if (test_input_)
                            test_input_->release_test_input();
                    },
                .apply_authoring = author_hooks_.apply_authoring,
            };
        }

        if (has_capability(*manifest, InspectorCapability::TelemetryStream)) {
            telemetry_ = std::make_shared<ControlTelemetryTap>(
                ControlTelemetryTapConfig{.enabled = true, .maximum_queued_frames = 2});
            processor.visit_value_channels([this](view::ValueChannelSet* channels) {
                if (channels)
                    (void)telemetry_->attach(channels->attach_telemetry(),
                                             author_hooks_.telemetry_classifier);
            });
        }

        installed_ = ControlInstalledHost::start({
            .bootstrap = std::move(*bootstrap),
            .main_thread_rpc = rpc_,
            .trace_inspector = std::make_shared<TraceInspector>(),
            .telemetry = telemetry_,
            .motion_inspector = motion_.get(),
            .motion_scrubber = &scrubber_,
            .ui = std::move(ui),
            .development = std::move(development),
            .host_executor = std::move(state_executor),
        });
        if (!installed_ || !installed_->ready()) {
            stop();
            return false;
        }
        if (gpu_health_provider_)
            gpu_health_lifecycle_id_ = installed_->binding().instance_id;
        return true;
    }

    bool attach_editor(format::ViewBridge& bridge, view::View& root,
                       view::WindowHost& window) override {
        if (!pending_bootstrap_ || !pending_manifest_)
            return true;
        view_bridge_ = &bridge;
        root_ = &root;
        window_ = &window;
        return start(*processor_, *store_, test_input_, sample_rate_,
                     format::StandaloneControlUiMode::Headless);
    }

    void stop() noexcept override {
        if (gpu_health_provider_ && gpu_health_provider_->awaiting_frame())
            (void)gpu_health_provider_->record_instance_lost();
        if (installed_)
            installed_->stop();
        installed_.reset();
        if (rpc_)
            rpc_->cancel_and_wait();
        if (queue_)
            queue_->close();
        if (log_session_ && log_subscription_ != 0)
            log_session_->remove_log_callback(log_subscription_);
        log_session_ = nullptr;
        log_subscription_ = 0;
        console_.reset();
        ui_adapter_.reset();
        gpu_health_view_adapter_.reset();
        gpu_health_provider_.reset();
        gpu_health_lifecycle_id_.clear();
        gpu_health_evidence_id_.reset();
        gpu_health_trace_id_.reset();
        evaluator_.reset();
        motion_.reset();
        if (owned_root_ && root_)
            root_->set_window_host(nullptr);
        owned_window_.reset();
        window_ = nullptr;
        if (owned_view_bridge_)
            owned_view_bridge_->close();
        owned_root_.reset();
        root_ = nullptr;
        owned_view_bridge_.reset();
        view_bridge_ = nullptr;
        pending_bootstrap_.reset();
        pending_manifest_.reset();
        telemetry_.reset();
        rpc_.reset();
        queue_.reset();
        view::motion::Coordinator::instance().reset();
        view::motion::CostAttributor::instance().reset();
        author_hooks_ = {};
        last_frame_tick_.reset();
        processor_ = nullptr;
        store_ = nullptr;
        test_input_ = nullptr;
        sample_rate_ = 0.0;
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
        if (view_bridge_) {
            view_bridge_->visit_scripted_ui([](view::ScriptedUiSession* scripted) {
                if (!scripted)
                    return;
                std::string ignored;
                (void)scripted->poll(&ignored);
            });
            (void)view_bridge_->poll_editor_reload();
        }
        const auto now = std::chrono::steady_clock::now();
        if (gpu_health_view_adapter_)
            gpu_health_view_adapter_->poll(now);
        if (last_frame_tick_) {
            const auto elapsed = std::chrono::duration<double>(now - *last_frame_tick_).count();
            if (elapsed > 0.0)
                frame_clock_.tick(std::min(elapsed, 0.25));
        }
        last_frame_tick_ = now;
    }

  private:
    std::unique_ptr<ControlInstalledHost> installed_;
    std::shared_ptr<MainThreadQueue> queue_;
    std::shared_ptr<InspectorMainThreadRpc> rpc_;
    std::shared_ptr<ControlTelemetryTap> telemetry_;
    std::shared_ptr<ControlStandaloneUiAdapter> ui_adapter_;
    std::shared_ptr<ControlGpuHealthProvider> gpu_health_provider_;
    std::shared_ptr<state::SequencerStateChannel> sequencer_channel_;
    std::unique_ptr<ControlGpuHealthViewAdapter> gpu_health_view_adapter_;
    std::string gpu_health_lifecycle_id_;
    std::optional<std::string> gpu_health_evidence_id_;
    std::optional<std::string> gpu_health_trace_id_;
    std::shared_ptr<RuntimeEvaluator> evaluator_;
    std::shared_ptr<ConsoleCapture> console_;
    view::ScriptedUiSession* log_session_ = nullptr;
    std::uint64_t log_subscription_ = 0;
    std::unique_ptr<view::View> owned_root_;
    view::View* root_ = nullptr;
    std::unique_ptr<format::ViewBridge> owned_view_bridge_;
    format::ViewBridge* view_bridge_ = nullptr;
    std::unique_ptr<HeadlessViewWindow> owned_window_;
    view::WindowHost* window_ = nullptr;
    std::optional<ControlHostBootstrapRecord> pending_bootstrap_;
    std::optional<ControlManifest> pending_manifest_;
    std::unique_ptr<MotionInspector> motion_;
    MotionScrubber scrubber_;
    view::FrameClock frame_clock_;
    std::optional<std::chrono::steady_clock::time_point> last_frame_tick_;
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
    return std::make_unique<CanonicalStandaloneControlHost>();
}

namespace detail {

bool install_standalone_control_author_hooks_factory(
    StandaloneControlAuthorHooksFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneControlAuthorHooksFactory>(nullptr);
    return author_hooks_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

StandaloneControlAuthorHooks create_standalone_control_author_hooks(format::Processor& processor) {
    const auto factory = author_hooks_factory().load(std::memory_order_acquire);
    return factory ? factory(processor) : StandaloneControlAuthorHooks{};
}

bool install_standalone_sequencer_state_channel_factory(
    StandaloneSequencerStateChannelFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneSequencerStateChannelFactory>(nullptr);
    return sequencer_channel_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

std::shared_ptr<state::SequencerStateChannel>
create_standalone_sequencer_state_channel(format::Processor& processor) {
    const auto factory = sequencer_channel_factory().load(std::memory_order_acquire);
    return factory ? factory(processor) : nullptr;
}

bool install_standalone_runtime_evaluator_factory(
    StandaloneRuntimeEvaluatorFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneRuntimeEvaluatorFactory>(nullptr);
    return evaluator_factory().compare_exchange_strong(expected, factory, std::memory_order_release,
                                                       std::memory_order_relaxed);
}

std::shared_ptr<RuntimeEvaluator> create_standalone_runtime_evaluator(format::Processor& processor,
                                                                      format::ViewBridge& bridge) {
    const auto factory = evaluator_factory().load(std::memory_order_acquire);
    return factory ? factory(processor, bridge) : nullptr;
}

bool install_standalone_timeline_document_session_factory(
    StandaloneTimelineDocumentSessionFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneTimelineDocumentSessionFactory>(nullptr);
    return timeline_document_session_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

std::optional<ControlTimelineDocumentSessionSource>
create_standalone_timeline_document_session_source(const ControlAdmissionPlan& plan) {
    const auto factory = timeline_document_session_factory().load(std::memory_order_acquire);
    return factory ? factory(plan) : std::nullopt;
}

bool install_standalone_signal_graph_authority_factory(
    StandaloneSignalGraphAuthorityFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneSignalGraphAuthorityFactory>(nullptr);
    return signal_graph_authority_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

pulp::host::SignalGraphControlAuthority*
create_standalone_signal_graph_authority(format::Processor& processor) {
    const auto factory = signal_graph_authority_factory().load(std::memory_order_acquire);
    return factory ? factory(processor) : nullptr;
}

bool install_standalone_sample_region_target_factory(
    StandaloneSampleRegionTargetFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneSampleRegionTargetFactory>(nullptr);
    return sample_region_target_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

std::shared_ptr<ControlSampleRegionTarget>
create_standalone_sample_region_target(format::Processor& processor, state::StateStore& store,
                                       ControlSampleRegionGeneration& generation) {
    const auto factory = sample_region_target_factory().load(std::memory_order_acquire);
    return factory ? factory(processor, store, generation) : nullptr;
}

} // namespace detail

bool install_standalone_vendor_operations_factory(
    StandaloneVendorOperationsFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneVendorOperationsFactory>(nullptr);
    return vendor_operations_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

std::shared_ptr<const ControlVendorOperationHandlers>
create_standalone_vendor_operations(format::Processor& processor, state::StateStore& store) {
    const auto factory = vendor_operations_factory().load(std::memory_order_acquire);
    return factory ? factory(processor, store) : nullptr;
}

} // namespace pulp::inspect
