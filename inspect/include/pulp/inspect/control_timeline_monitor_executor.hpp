#pragma once

#include <pulp/host/timeline_monitor_session.hpp>
#include <pulp/inspect/control_main_thread_executor.hpp>
#include <pulp/inspect/control_state_read_executor.hpp>
#include <pulp/inspect/control_state_write_executor.hpp>

#include <memory>
#include <optional>
#include <utility>

namespace pulp::inspect {

/// Binds the live monitor's own store to canonical state operations. Install
/// this as ControlInstalledHostConfig::host_executor before ready publication.
/// The installed host supplies exact registration, grant and controller-lease
/// validation; this adapter adds no authority. Stop the host and drain its RPC
/// before destroying the session.
inline ControlOperationExecutor
make_control_timeline_monitor_executor(host::TimelineMonitorSession& session,
                                       std::shared_ptr<InspectorMainThreadRpc> rpc) {
    auto* store = &session.state();
    auto read = make_control_state_read_executor(
        [store](const ControlAdmissionPlan& plan) -> std::optional<ControlStateReadSource> {
            const auto generation = store->state_generation();
            if (!store->state_snapshot_is_current(generation))
                return std::nullopt;
            return ControlStateReadSource{
                .registration_id = plan.registration_id,
                .host_tier = ControlHostTier::Standalone,
                .store = store,
                .state_generation = generation,
                .catalog_generation = store->parameter_display_revision() + 1,
                .is_sensitive = [](state::ParamID) { return false; },
            };
        });
    auto write = make_control_state_write_executor(
        [store](const ControlAdmissionPlan& plan) -> std::optional<ControlStateWriteTarget> {
            const auto generation = store->state_generation();
            if (!store->state_snapshot_is_current(generation))
                return std::nullopt;
            return ControlStateWriteTarget{
                .registration_id = plan.registration_id,
                .host_tier = ControlHostTier::Standalone,
                .store = store,
                .state_generation = generation,
            };
        });
    return ControlMainThreadExecutor(
               std::move(rpc),
               [read = std::move(read), write = std::move(write)](
                   const ControlAdmissionPlan& plan, const ControlRequestEnvelope& request,
                   const ControlExecutionContext& context) {
                   if (request.operation_id == "dev.pulp.state/read@1")
                       return read(plan, request, context);
                   if (request.operation_id == "dev.pulp.state/parameter-gesture@1")
                       return write(plan, request, context);
                   return ControlExecutionOutcome{
                       .terminal_state = ControlReceiptState::Failed,
                       .result = {.result_code = ControlResultCode::NotImplemented}};
               })
        .executor();
}

} // namespace pulp::inspect
