#pragma once

#include <pulp/host/baked_graph_processor.hpp>
#include <pulp/timebase/beat_division.hpp>

#include <cstdint>
#include <optional>
#include <span>

namespace pulp::host {

enum class TempoParamUnit { Milliseconds, Hertz };
enum class TempoParamPeriod { BeatDivision, Bars };

struct TempoParamBinding {
    state::ParamID parameter = 0;
    TempoParamUnit unit = TempoParamUnit::Milliseconds;
    TempoParamPeriod period = TempoParamPeriod::BeatDivision;
    timebase::BeatDivision division = timebase::BeatDivision::Quarter;
    std::uint32_t bars = 1;
};

/// Derive a plain parameter value from the current block's tempo and meter.
/// With an invalid host report or invalid selection, leave the old value in use.
std::optional<float> derive_tempo_parameter(TempoParamBinding binding,
                                            const format::ProcessContext& context) noexcept;

enum class TempoParamPublishStatus { Published, InvalidHandle, InvalidInput, OverCapacity };

/// Publish a complete next-block batch through an existing exclusive node
/// injector. Call when tempo, meter, the selected division or companion values
/// change. Initial publication normally uses zero ramp frames. Re-publishing
/// restarts an authored ramp. Keep ordinary values and derived values in the
/// same batch since the mailbox keeps the latest publication.
/// All IDs must be declared on the claimed node. Batch capacity reserves
/// one slot per declared parameter for continuing ramps. Rejected batches
/// leave the earlier publication untouched.
/// Scratch remains caller-owned and must be distinct from the plain events.
TempoParamPublishStatus publish_tempo_parameters(ParamInjector& injector,
                                                 state::ParameterEventQueue& scratch,
                                                 std::span<const state::ParameterEvent> plain,
                                                 std::span<const TempoParamBinding> derived,
                                                 const format::ProcessContext& context,
                                                 std::int32_t ramp_frames = 0) noexcept;

} // namespace pulp::host
