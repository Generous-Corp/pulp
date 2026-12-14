#include <pulp/host/tempo_param_binding.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace pulp::host {

std::optional<float> derive_tempo_parameter(TempoParamBinding binding,
                                            const format::ProcessContext& context) noexcept {
    if (!context.has_transport(format::TransportField::Tempo) ||
        !std::isfinite(context.tempo_bpm) || context.tempo_bpm <= 0)
        return std::nullopt;

    double beats = 0;
    switch (binding.period) {
    case TempoParamPeriod::BeatDivision: {
        const auto fraction = timebase::beat_fraction_or(binding.division, {});
        beats = static_cast<double>(fraction.numerator) / fraction.denominator;
        break;
    }
    case TempoParamPeriod::Bars:
        if (!context.has_transport(format::TransportField::TimeSignature) ||
            context.time_sig_numerator <= 0 || context.time_sig_denominator <= 0)
            return std::nullopt;
        beats = static_cast<double>(binding.bars) * context.time_sig_numerator * 4.0 /
                context.time_sig_denominator;
        break;
    }
    if (beats <= 0)
        return std::nullopt;

    double value = 0;
    switch (binding.unit) {
    case TempoParamUnit::Milliseconds:
        value = beats * 60000.0 / context.tempo_bpm;
        break;
    case TempoParamUnit::Hertz:
        value = (context.tempo_bpm / 60.0) / beats;
        break;
    }
    if (!std::isfinite(value) || value < std::numeric_limits<float>::denorm_min() ||
        value > std::numeric_limits<float>::max())
        return std::nullopt;
    return static_cast<float>(value);
}

TempoParamPublishStatus publish_tempo_parameters(ParamInjector& injector,
                                                 state::ParameterEventQueue& scratch,
                                                 std::span<const state::ParameterEvent> plain,
                                                 std::span<const TempoParamBinding> derived,
                                                 const format::ProcessContext& context,
                                                 std::int32_t ramp_frames) noexcept {
    if (!injector.valid())
        return TempoParamPublishStatus::InvalidHandle;
    const auto ids = injector.declared_parameter_ids();
    // The renderer can prepend one continuation per declared parameter.
    const auto capacity = scratch.capacity() - std::min(scratch.capacity(), ids.size());
    if (plain.size() > capacity || derived.size() > capacity - plain.size())
        return TempoParamPublishStatus::OverCapacity;
    if (context.num_samples <= 0 || ramp_frames < 0 || (plain.empty() && derived.empty()))
        return TempoParamPublishStatus::InvalidInput;

    scratch.clear();
    for (const auto& event : plain) {
        if (!std::binary_search(ids.begin(), ids.end(), event.param_id) ||
            !std::isfinite(event.value) || event.sample_offset < 0 ||
            event.sample_offset >= context.num_samples || event.ramp_duration_sample_frames < 0 ||
            event.ramp_duration_sample_frames >
                std::numeric_limits<std::int32_t>::max() - event.sample_offset)
            return TempoParamPublishStatus::InvalidInput;
        scratch.push(event);
    }
    for (const auto& binding : derived) {
        if (!std::binary_search(ids.begin(), ids.end(), binding.parameter))
            return TempoParamPublishStatus::InvalidInput;
        const auto value = derive_tempo_parameter(binding, context);
        if (!value)
            return TempoParamPublishStatus::InvalidInput;
        scratch.push({binding.parameter, 0, *value, ramp_frames});
    }
    scratch.sort();
    return injector.inject(scratch) == InjectStatus::Ok ? TempoParamPublishStatus::Published
                                                        : TempoParamPublishStatus::InvalidHandle;
}

} // namespace pulp::host
