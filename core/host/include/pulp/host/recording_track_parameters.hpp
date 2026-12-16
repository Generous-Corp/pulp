#pragma once

#include <pulp/playback/recording_coordinator.hpp>
#include <pulp/state/store.hpp>

#include <optional>

namespace pulp::host {

/// Registers a track's automatable controls using stable IDs assigned by the host.
/// Register during StateStore initialization, with the same defaults used by the
/// prepared track. The store must outlive the binding.
class RecordingTrackParameters {
  public:
    static std::optional<RecordingTrackParameters>
    bind(state::StateStore& store, state::ParamID arm_id, state::ParamID monitor_id,
         timeline::ItemId track_id, bool armed, playback::TrackMonitorMode mode) {
        using playback::TrackMonitorMode;
        if (!track_id.valid() || arm_id == monitor_id || store.param_reader(arm_id).valid() ||
            store.param_reader(monitor_id).valid() ||
            (mode != TrackMonitorMode::Off && mode != TrackMonitorMode::Input &&
             mode != TrackMonitorMode::Auto))
            return std::nullopt;
        if (!store.add_parameter({.id = arm_id,
                                  .name = "Record Arm",
                                  .range = {0.0f, 1.0f, armed ? 1.0f : 0.0f, 1.0f},
                                  .kind = state::ParamKind::Toggle}) ||
            !store.add_parameter({.id = monitor_id,
                                  .name = "Input Monitor",
                                  .range = {0.0f, 2.0f, static_cast<float>(mode), 1.0f},
                                  .kind = state::ParamKind::Enum,
                                  .value_labels = {"Off", "Input", "Auto"}}))
            return std::nullopt;
        return RecordingTrackParameters(track_id, store.param_reader(arm_id),
                                        store.param_reader(monitor_id));
    }

    /// Relay current values on the coordinator's single command-producer thread.
    /// Changes become audible at callback boundaries. Retry a full command queue
    /// on the next control tick. Drain CommandRejected events if the host requests
    /// software monitoring without a prepared route. Call reset() after reprepare.
    bool sync(playback::RecordingCoordinator& coordinator) noexcept {
        using playback::CaptureCommandType;
        using playback::TrackMonitorMode;
        const bool armed = arm_.get() >= 0.5f;
        if (submitted_arm_ != armed) {
            if (!coordinator.enqueue_command({.type = CaptureCommandType::SetTrackArm,
                                              .track_id = track_id_,
                                              .armed = armed}))
                return false;
            submitted_arm_ = armed;
        }

        const auto value = monitor_.get();
        auto mode = TrackMonitorMode::Off;
        if (value >= 1.5f)
            mode = TrackMonitorMode::Auto;
        else if (value >= 0.5f)
            mode = TrackMonitorMode::Input;
        if (submitted_monitor_ != mode) {
            if (!coordinator.enqueue_command({.type = CaptureCommandType::SetTrackMonitorMode,
                                              .track_id = track_id_,
                                              .monitor_mode = mode}))
                return false;
            submitted_monitor_ = mode;
        }
        return true;
    }

    void reset() noexcept {
        submitted_arm_.reset();
        submitted_monitor_.reset();
    }

  private:
    RecordingTrackParameters(timeline::ItemId track_id, state::ParamReader arm,
                             state::ParamReader monitor) noexcept
        : track_id_(track_id), arm_(arm), monitor_(monitor) {}

    timeline::ItemId track_id_;
    state::ParamReader arm_;
    state::ParamReader monitor_;
    std::optional<bool> submitted_arm_;
    std::optional<playback::TrackMonitorMode> submitted_monitor_;
};

} // namespace pulp::host
