#pragma once

// The view-free core of the canonical Standalone control host: the installed
// manifest, the main-thread queue, and the host executor that serves every
// operation reaching the processor and its state rather than an editor (state
// read and parameter gesture, sequencer state and transport loop, timeline
// document session, sample-region read and edit, graph modulation-route edit
// and file reload, vendor operations), plus the test-input and diagnostics
// callbacks of the development executor.
//
// Two compositions build on it. The full one (control_standalone_host.cpp)
// adds Pulp's view layer: UI capture, input and observe, logs, motion, trace,
// telemetry, runtime evaluation and GPU health. The contract one
// (control_standalone_host_contract.cpp), for a Standalone whose editor comes
// through the editor-host contract, adds nothing that needs a view. Exactly one
// of them is linked, and the linked one includes control_standalone_registry.inc
// for the plug-in factory registry.

#include <pulp/format/processor.hpp>
#include <pulp/format/standalone.hpp>
#include <pulp/inspect/control_gpu_health_read_executor.hpp>
#include <pulp/inspect/control_main_thread_executor.hpp>
#include <pulp/inspect/control_manifest.hpp>
#include <pulp/inspect/control_sample_region_edit_executor.hpp>
#include <pulp/inspect/control_sample_region_read_executor.hpp>
#include <pulp/inspect/control_sequencer_state_executor.hpp>
#include <pulp/inspect/control_sequencer_transport_executor.hpp>
#include <pulp/inspect/control_signal_graph_executor.hpp>
#include <pulp/inspect/control_standalone_host.hpp>
#include <pulp/inspect/control_state_read_executor.hpp>
#include <pulp/inspect/control_state_write_executor.hpp>
#include <pulp/inspect/control_vendor_operation_executor.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace pulp::inspect::standalone_core {

inline bool has_capability(const ControlManifest& manifest, InspectorCapability capability) {
    return std::ranges::find(manifest.capabilities, capability) != manifest.capabilities.end();
}

/// Keeps only handlers for operations the exact manifest declares, so code
/// that drifted from the build-time declaration can never be reached.
inline std::shared_ptr<const ControlVendorOperationHandlers>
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

inline std::filesystem::path current_executable() {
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

/// The manifest the build installed beside this executable.
inline std::optional<ControlManifest> installed_manifest() {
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

/// Tasks the control connection hands to the Standalone's main thread, run by
/// the host's poll().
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

inline TestInputApplyResult test_input_result(format::detail::StandaloneTestInputResult result) {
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

inline ControlExecutionOutcome unavailable_operation() {
    return {
        .terminal_state = ControlReceiptState::Failed,
        .result = {.result_code = ControlResultCode::NotBuilt,
                   .explanation =
                       "this Standalone host does not compose the requested typed executor"},
    };
}

/// What the host executor reads from the Standalone that owns it. Every
/// resolver runs at dispatch time, so a source that appears after start (a
/// sequencer transport an author hook returns) is still found.
struct HostExecutorSources {
    format::Processor* processor = nullptr;
    state::StateStore* store = nullptr;
    std::shared_ptr<InspectorMainThreadRpc> rpc;
    std::thread::id main_thread;
    const ControlManifest* manifest = nullptr;
    /// The current state generation, or nothing while a write is in flight.
    std::function<std::optional<std::uint64_t>()> stable_generation;
    /// The sample-region target for this store, prepared at the current rate.
    std::function<std::shared_ptr<ControlSampleRegionTarget>()> sample_region_target;
    std::shared_ptr<state::SequencerStateChannel> sequencer_channel;
    std::function<playback::MasterTransport*()> sequencer_transport;
    /// GPU health read; a composition without the provider passes none.
    ControlGpuHealthReadSourceResolver gpu_health;
};

/// The executor for every processor- and state-facing operation the canonical
/// Standalone serves. Anything else is NotBuilt.
inline ControlOperationExecutor make_host_executor(HostExecutorSources sources) {
    auto* processor = sources.processor;
    auto* store = sources.store;
    const auto rpc = sources.rpc;
    const auto main_thread = sources.main_thread;
    const auto stable_generation = sources.stable_generation;

    auto state_read = make_control_state_read_executor(
        [store, stable_generation](
            const ControlAdmissionPlan& plan) -> std::optional<ControlStateReadSource> {
            const auto generation = stable_generation();
            if (!generation)
                return std::nullopt;
            return ControlStateReadSource{.registration_id = plan.registration_id,
                                          .host_tier = ControlHostTier::Standalone,
                                          .store = store,
                                          .state_generation = *generation,
                                          .catalog_generation =
                                              store->parameter_display_revision() + 1,
                                          .is_sensitive = [](state::ParamID) { return false; }};
        });
    const auto region_target =
        [main_thread, store, resolve = sources.sample_region_target](const ControlAdmissionPlan&) {
            if (std::this_thread::get_id() != main_thread || !store || !resolve)
                return std::shared_ptr<ControlSampleRegionTarget>{};
            return resolve();
        };
    ControlMainThreadExecutor main_sample_region_read(
        rpc, make_control_sample_region_read_executor(region_target));
    auto fenced_sample_region_read = main_sample_region_read.executor();
    ControlMainThreadExecutor main_sample_region_edit(
        rpc, make_control_sample_region_edit_executor(region_target));
    auto fenced_sample_region_edit = main_sample_region_edit.executor();
    auto state_write = make_control_state_write_executor(
        [store, stable_generation](
            const ControlAdmissionPlan& plan) -> std::optional<ControlStateWriteTarget> {
            const auto generation = stable_generation();
            if (!generation)
                return std::nullopt;
            return ControlStateWriteTarget{.registration_id = plan.registration_id,
                                           .host_tier = ControlHostTier::Standalone,
                                           .store = store,
                                           .state_generation = *generation};
        });
    ControlMainThreadExecutor main_state_write(rpc, std::move(state_write));
    auto fenced_state_write = main_state_write.executor();
    auto gpu_health_read = make_control_gpu_health_read_executor(
        sources.gpu_health
            ? sources.gpu_health
            : ControlGpuHealthReadSourceResolver{
                  [](const ControlAdmissionPlan&) -> std::optional<ControlGpuHealthReadSource> {
                      return std::nullopt;
                  }});
    const auto sequencer_channel = sources.sequencer_channel;
    auto sequencer_target =
        [sequencer_channel](
            const ControlAdmissionPlan& plan) -> std::optional<ControlSequencerStateTarget> {
        if (!sequencer_channel)
            return std::nullopt;
        return ControlSequencerStateTarget{.registration_id = plan.registration_id,
                                           .host_tier = ControlHostTier::Standalone,
                                           .channel = sequencer_channel.get()};
    };
    ControlMainThreadExecutor main_sequencer_read(
        rpc, make_control_sequencer_state_read_executor(sequencer_target));
    auto fenced_sequencer_read = main_sequencer_read.executor();
    ControlMainThreadExecutor main_sequencer_edit(
        rpc, make_control_sequencer_state_edit_executor(sequencer_target));
    auto fenced_sequencer_edit = main_sequencer_edit.executor();
    ControlSequencerTransportTargetResolver sequencer_transport_target =
        [resolve = sources.sequencer_transport](
            const ControlAdmissionPlan& plan) -> std::optional<ControlSequencerTransportTarget> {
        if (!resolve)
            return std::nullopt;
        auto* transport = resolve();
        if (!transport)
            return std::nullopt;
        return ControlSequencerTransportTarget{.registration_id = plan.registration_id,
                                               .host_tier = ControlHostTier::Standalone,
                                               .transport = transport};
    };
    ControlMainThreadExecutor main_transport_read(
        rpc, make_control_sequencer_transport_read_executor(sequencer_transport_target));
    auto fenced_transport_read = main_transport_read.executor();
    ControlMainThreadExecutor main_transport_write(
        rpc, make_control_sequencer_transport_write_executor(sequencer_transport_target));
    auto fenced_transport_write = main_transport_write.executor();
    auto timeline_document_session = make_control_timeline_document_session_executor(
        [](const ControlAdmissionPlan& plan)
            -> std::optional<ControlTimelineDocumentSessionSource> {
            return detail::create_standalone_timeline_document_session_source(plan);
        });
    auto signal_graph_route =
        make_control_signal_graph_executor([processor](const ControlAdmissionPlan&) {
            return detail::create_standalone_signal_graph_authority(*processor);
        });
    ControlMainThreadExecutor main_graph_file(rpc, signal_graph_route);
    auto graph_file_reload = main_graph_file.executor();
    const auto vendor_handlers = declared_vendor_handlers(
        *sources.manifest, create_standalone_vendor_operations(*processor, *store));
    ControlMainThreadExecutor main_vendor(rpc,
                                          make_control_vendor_operation_executor(vendor_handlers));
    auto fenced_vendor = main_vendor.executor();
    return [state_read = std::move(state_read), state_write = std::move(fenced_state_write),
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
}

/// The Standalone's test-input and diagnostics callbacks for the development
/// executor. The view-dependent members (UI observation, logs) are the full
/// composition's to add.
struct DevelopmentSources {
    format::detail::StandaloneTestInputHost* test_input = nullptr;
    double sample_rate = 0.0;
    std::function<std::vector<ControlDiagnosticItem>()> author_diagnostics;
};

struct DevelopmentCallbacks {
    std::function<std::vector<ControlDiagnosticItem>()> read_diagnostics;
    std::function<TestInputApplyResult(const ControlTestNoteInput&)> apply_test_note;
    std::function<TestInputApplyResult(const ControlTestTransportInput&)> apply_test_transport;
    std::function<void(TestInputReleaseReason)> release_test_input;
};

inline DevelopmentCallbacks make_development_callbacks(DevelopmentSources sources) {
    auto* test_input = sources.test_input;
    const auto sample_rate = sources.sample_rate;
    return {
        .read_diagnostics =
            [test_input, author = std::move(sources.author_diagnostics)] {
                std::vector<ControlDiagnosticItem> items;
                if (test_input) {
                    const auto transport = test_input->transport_snapshot();
                    items.push_back(
                        {.id = "standalone.test-input",
                         .severity = ControlDiagnosticSeverity::Info,
                         .message =
                             "transport=" + std::string(transport.playing ? "playing" : "stopped") +
                             ", midi_overflow_count=" +
                             std::to_string(test_input->midi_overflow_count())});
                }
                if (author) {
                    auto authored = author();
                    items.insert(items.end(), std::make_move_iterator(authored.begin()),
                                 std::make_move_iterator(authored.end()));
                }
                return items;
            },
        .apply_test_note =
            [test_input](const ControlTestNoteInput& input) {
                if (!test_input)
                    return TestInputApplyResult::failure("test_input_unavailable",
                                                         "standalone test input is unavailable");
                return test_input_result(test_input->inject_note(
                    {.kind = input.note_on ? format::detail::StandaloneTestMidiKind::NoteOn
                                           : format::detail::StandaloneTestMidiKind::NoteOff,
                     .channel = static_cast<std::uint8_t>(input.channel + 1),
                     .note = input.note,
                     .velocity = static_cast<std::uint8_t>(
                         std::lround(std::clamp(input.velocity, 0.0, 1.0) * 127.0))}));
            },
        .apply_test_transport =
            [test_input, sample_rate](const ControlTestTransportInput& input) {
                if (!test_input || !std::isfinite(sample_rate) || sample_rate <= 0.0)
                    return TestInputApplyResult::failure(
                        "test_input_unavailable", "standalone transport input is unavailable");
                const auto samples = input.position_beats * 60.0 / input.tempo_bpm * sample_rate;
                if (!std::isfinite(samples) || samples < 0.0 ||
                    samples > static_cast<double>(std::numeric_limits<std::int64_t>::max()))
                    return TestInputApplyResult::failure(
                        "invalid_argument", "transport position exceeds the host range");
                return test_input_result(test_input->update_transport(
                    {.playing = input.playing,
                     .position_samples = static_cast<std::int64_t>(std::llround(samples)),
                     .tempo_bpm = input.tempo_bpm}));
            },
        .release_test_input =
            [test_input](TestInputReleaseReason) {
                if (test_input)
                    test_input->release_test_input();
            },
    };
}

} // namespace pulp::inspect::standalone_core
