#pragma once

#include <pulp/inspect/control_host_bootstrap.hpp>
#include <pulp/inspect/control_host_development_executor.hpp>
#include <pulp/inspect/control_host_observability_bundle.hpp>
#include <pulp/inspect/control_host_ui_executor.hpp>
#include <pulp/inspect/control_motion_executor.hpp>
#include <pulp/inspect/control_trace_session_executor.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <utility>

namespace pulp::inspect {

namespace detail {
struct ControlInstalledHostTestAccess;
}

class MotionInspector;
class MotionScrubber;

struct ControlInstalledHostUiTargets {
    std::shared_ptr<InspectorCaptureSource> capture_source;
    std::shared_ptr<ControlHostUiTargetAdapter> target_adapter;
    std::string view_generation;
};

struct ControlInstalledHostUiConfig {
    ControlManifest manifest;
    /// Runs after the broker returns the exact binding and before executor
    /// installation/ready publication, so adapters never self-bind or race the
    /// first dispatch.
    std::function<std::optional<ControlInstalledHostUiTargets>(
        const ControlHostOpenResult&)>
        make_targets;
    std::shared_ptr<RuntimeEvaluator> runtime_evaluator;
    ControlRuntimeEvalRedactor redact_runtime_eval_result;
};

struct ControlInstalledHostDevelopmentConfig {
    ControlManifest manifest;
    std::function<std::optional<ControlUiObservation>(const ControlUiObservationRequest&)>
        observe_ui;
    std::function<std::vector<ControlDiagnosticItem>()> read_diagnostics;
    std::function<ControlLogPage(std::uint64_t after_sequence, std::size_t limit)> read_logs;
    std::function<TestInputApplyResult(const ControlTestNoteInput&)> apply_test_note;
    std::function<TestInputApplyResult(const ControlTestTransportInput&)> apply_test_transport;
    std::function<void(TestInputReleaseReason)> release_test_input;
    std::function<ControlAuthoringApplyResult(const ControlAuthoringChanges&)> apply_authoring;
};

struct ControlInstalledHostConfig {
    ControlHostBootstrapRecord bootstrap;
    std::shared_ptr<InspectorMainThreadRpc> main_thread_rpc;
    std::shared_ptr<TraceInspector> trace_inspector;
    std::shared_ptr<ControlTelemetryTap> telemetry;
    MotionInspector* motion_inspector = nullptr;
    MotionScrubber* motion_scrubber = nullptr;
    std::optional<ControlInstalledHostUiConfig> ui;
    std::optional<ControlInstalledHostDevelopmentConfig> development;
    /// Additional typed host executor (for example canonical StateStore
    /// read/write composition). It is reached only after exact binding and
    /// opaque projected-authority validation, and is installed before ready.
    ControlOperationExecutor host_executor;
    std::chrono::milliseconds heartbeat_interval = std::chrono::seconds(5);
    std::chrono::milliseconds heartbeat_ttl = std::chrono::seconds(30);
    std::chrono::milliseconds handshake_timeout = std::chrono::seconds(3);
};

/// Builds the `dev.pulp.trace/control@1` (Motion) executor for an installed
/// host, or returns an empty executor when it cannot. The installed host hands
/// it the target resolver that re-checks the exact plan and projected authority
/// and subscribes to authority end; a factory must route every request through
/// that resolver, as make_control_installed_host_motion does. The outer checks
/// (exact plan, authority liveness, controller lease) gate the request before
/// it reaches the factory's executor either way.
using ControlInstalledHostMotionFactory =
    std::function<ControlOperationExecutor(ControlMotionExecutorConfig)>;

/// The Motion executor over the config's `motion_inspector` and
/// `motion_scrubber`.
inline ControlOperationExecutor
make_control_installed_host_motion(ControlMotionExecutorConfig config) {
    const auto motion = ControlMotionExecutor::create(std::move(config));
    return motion ? motion->executor() : ControlOperationExecutor{};
}

/// Production ownership seam for one broker-launched installed T1 host.
///
/// It consumes only inherited enrollment authority, installs the integrated
/// observability executor (and Motion, when composed) before acknowledging
/// readiness, and then owns
/// the authenticated carrier, heartbeat lease, opaque authority lifecycle, and
/// restart/disconnect cleanup. It creates no listener or discovery surface.
class ControlInstalledHost {
  public:
    /// Starts with Motion over `config.motion_inspector`, which is required.
    /// Inline: an object compiled against a header from before start_composed
    /// existed must be rebuilt, since start is no longer an exported symbol.
    static std::unique_ptr<ControlInstalledHost> start(ControlInstalledHostConfig config) {
        return start_composed(std::move(config), &make_control_installed_host_motion);
    }
    /// Starts with the given Motion factory. With none, `config` must name
    /// neither a motion inspector nor a scrubber, and `dev.pulp.trace/control@1`
    /// is not implemented; such a host should not declare that capability. A
    /// host started this way needs no Motion code, so it links against
    /// pulp::inspect-installed-host-runtime alone, with no view layer. Every
    /// other check (exact plan, projected authority, controller lease) is
    /// unchanged. A factory that throws or returns an empty executor fails the
    /// start.
    static std::unique_ptr<ControlInstalledHost>
    start_composed(ControlInstalledHostConfig config,
                   ControlInstalledHostMotionFactory make_motion);
    ~ControlInstalledHost();

    ControlInstalledHost(const ControlInstalledHost&) = delete;
    ControlInstalledHost& operator=(const ControlInstalledHost&) = delete;

    bool ready() const;
    const ControlHostOpenResult& binding() const;
    void stop() noexcept;

  private:
    struct State;
    explicit ControlInstalledHost(std::shared_ptr<State> state);
    static std::unique_ptr<ControlInstalledHost>
    finish_start(std::shared_ptr<State> state, void (*before_owner_construction)());
    friend struct detail::ControlInstalledHostTestAccess;
    std::shared_ptr<State> state_;
};

} // namespace pulp::inspect
