#include "host_track_info_state.hpp"
#include <pulp/format/processor.hpp>
#include <pulp/runtime/log.hpp>

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pulp::format {

bool ParamEventsOptOutMonitor::report(const Processor& processor) {
    if (reported_ || !read_while_opted_out())
        return false;
    reported_ = true;
    runtime::log_warn(
        "'{}' read param_events() but its wants_sample_accurate_parameters() returns false; "
        "VST3, AU v2 and CLAP give it an empty queue and block-rate values. Remove that "
        "override (the default is true) to receive every automation point.",
        processor.descriptor().name);
    return true;
}

void Processor::prepare_f64_fallback_scratch(const PrepareContext& context) {
    const auto desc = descriptor();
    BusesLayout layout;
    layout.inputs.reserve(desc.input_buses.size());
    layout.outputs.reserve(desc.output_buses.size());
    for (const auto& bus : desc.input_buses)
        layout.inputs.push_back(bus.default_channels);
    for (const auto& bus : desc.output_buses)
        layout.outputs.push_back(bus.default_channels);
    prepare_f64_fallback_scratch(context, layout);
}

void Processor::prepare_f64_fallback_scratch(const PrepareContext& context,
                                              const BusesLayout& layout) {
    const auto input_channels =
        context.input_channels > 0 ? static_cast<std::size_t>(context.input_channels) : 0u;
    const auto output_channels =
        context.output_channels > 0 ? static_cast<std::size_t>(context.output_channels) : 0u;
    const auto max_frames =
        context.max_buffer_size > 0 ? static_cast<std::size_t>(context.max_buffer_size) : 0u;
    f64_fallback_input_scratch_.resize(input_channels, max_frames);
    f64_fallback_output_scratch_.resize(output_channels, max_frames);

    for (std::size_t i = 0; i < kF64FallbackMaxBuses; ++i) {
        std::size_t in_channels = i < layout.inputs.size() && layout.inputs[i] > 0
            ? static_cast<std::size_t>(layout.inputs[i])
            : 0u;
        std::size_t out_channels = i < layout.outputs.size() && layout.outputs[i] > 0
            ? static_cast<std::size_t>(layout.outputs[i])
            : 0u;
        if (i == 0) {
            in_channels = (std::max)(in_channels, input_channels);
            out_channels = (std::max)(out_channels, output_channels);
        }
        f64_fallback_input_bus_scratch_[i].resize(in_channels, max_frames);
        f64_fallback_output_bus_scratch_[i].resize(out_channels, max_frames);
    }
}

void Processor::process_f64(
    audio::BufferView<double>& audio_output,
    const audio::BufferView<const double>& audio_input,
    midi::MidiBuffer& midi_in,
    midi::MidiBuffer& midi_out,
    const ProcessContext& context) {
    const auto frames = audio_output.num_samples();
    const auto input_channels = audio_input.num_channels();
    const auto output_channels = audio_output.num_channels();
    if (!f64_fallback_capacity_ok(input_channels, output_channels, frames)) {
        audio_output.clear();
        return;
    }

    auto f32_input = f64_fallback_input_scratch_.view().slice(0, frames);
    auto f32_output = f64_fallback_output_scratch_.view().slice(0, frames);

    for (std::size_t ch = 0; ch < input_channels; ++ch) {
        auto dst = f32_input.channel(ch);
        const auto src = audio_input.channel(ch);
        const auto copied = (std::min)(src.size(), dst.size());
        for (std::size_t i = 0; i < copied; ++i)
            dst[i] = static_cast<float>(src[i]);
        std::fill(dst.begin() + static_cast<std::ptrdiff_t>(copied),
                  dst.end(), 0.0f);
    }
    for (std::size_t ch = 0; ch < output_channels; ++ch) {
        std::fill(f32_output.channel(ch).begin(),
                  f32_output.channel(ch).end(), 0.0f);
    }

    const auto& const_input_scratch = f64_fallback_input_scratch_;
    auto f32_const_input = const_input_scratch.view().slice(0, frames);
    process(f32_output, f32_const_input, midi_in, midi_out, context);

    for (std::size_t ch = 0; ch < output_channels; ++ch) {
        const auto src = f32_output.channel(ch);
        auto dst = audio_output.channel(ch);
        const auto copied = (std::min)(src.size(), dst.size());
        for (std::size_t i = 0; i < copied; ++i)
            dst[i] = static_cast<double>(src[i]);
        std::fill(dst.begin() + static_cast<std::ptrdiff_t>(copied),
                  dst.end(), 0.0);
    }
}

void Processor::process_f64(
    ProcessBuffers64& audio,
    midi::MidiBuffer& midi_in,
    midi::MidiBuffer& midi_out,
    const ProcessContext& context) {
    if (requires_rich_f64_fallback(audio)) {
        process_f64_via_f32_process_buffers(audio, midi_in, midi_out, context);
        return;
    }

    auto* output = audio.main_output();
    if (!output) return;

    audio::BufferView<const double> empty_input;
    auto* input = audio.main_input();
    process_f64(*output, input ? *input : empty_input, midi_in, midi_out, context);
}

bool Processor::requires_rich_f64_fallback(const ProcessBuffers64& audio) {
    return audio.inputs.active_count() > audio.inputs.active_count(BusRole::Main) ||
           audio.outputs.active_count() > audio.outputs.active_count(BusRole::Main);
}

bool Processor::f64_fallback_capacity_ok(std::size_t input_channels,
                                         std::size_t output_channels,
                                         std::size_t frames) const {
    const bool input_ok =
        input_channels == 0 ||
        (input_channels <= f64_fallback_input_scratch_.num_channels() &&
         frames <= f64_fallback_input_scratch_.num_samples());
    const bool output_ok =
        output_channels == 0 ||
        (output_channels <= f64_fallback_output_scratch_.num_channels() &&
         frames <= f64_fallback_output_scratch_.num_samples());
    return input_ok && output_ok;
}

bool Processor::f64_fallback_process_buffers_capacity_ok(
    const ProcessBuffers64& audio) const {
    if (audio.inputs.size() > kF64FallbackMaxBuses ||
        audio.outputs.size() > kF64FallbackMaxBuses) {
        return false;
    }

    for (std::size_t i = 0; i < audio.inputs.size(); ++i) {
        const auto& bus = audio.inputs[i];
        if (!bus.active()) continue;
        const auto& scratch = f64_fallback_input_bus_scratch_[i];
        if (bus.buffer.num_channels() > scratch.num_channels() ||
            bus.buffer.num_samples() > scratch.num_samples()) {
            return false;
        }
    }

    for (std::size_t i = 0; i < audio.outputs.size(); ++i) {
        const auto& bus = audio.outputs[i];
        if (!bus.active()) continue;
        const auto& scratch = f64_fallback_output_bus_scratch_[i];
        if (bus.buffer.num_channels() > scratch.num_channels() ||
            bus.buffer.num_samples() > scratch.num_samples()) {
            return false;
        }
    }
    return true;
}

void Processor::copy_f64_to_f32(audio::BufferView<float> dst,
                                const audio::BufferView<const double>& src) {
    const auto channels = (std::min)(dst.num_channels(), src.num_channels());
    for (std::size_t ch = 0; ch < channels; ++ch) {
        auto d = dst.channel(ch);
        const auto s = src.channel(ch);
        const auto frames = (std::min)(d.size(), s.size());
        for (std::size_t i = 0; i < frames; ++i)
            d[i] = static_cast<float>(s[i]);
        std::fill(d.begin() + static_cast<std::ptrdiff_t>(frames),
                  d.end(), 0.0f);
    }
    for (std::size_t ch = channels; ch < dst.num_channels(); ++ch) {
        auto d = dst.channel(ch);
        std::fill(d.begin(), d.end(), 0.0f);
    }
}

void Processor::copy_f32_to_f64(audio::BufferView<double> dst,
                                const audio::BufferView<const float>& src) {
    const auto channels = (std::min)(dst.num_channels(), src.num_channels());
    for (std::size_t ch = 0; ch < channels; ++ch) {
        auto d = dst.channel(ch);
        const auto s = src.channel(ch);
        const auto frames = (std::min)(d.size(), s.size());
        for (std::size_t i = 0; i < frames; ++i)
            d[i] = static_cast<double>(s[i]);
        std::fill(d.begin() + static_cast<std::ptrdiff_t>(frames),
                  d.end(), 0.0);
    }
    for (std::size_t ch = channels; ch < dst.num_channels(); ++ch) {
        auto d = dst.channel(ch);
        std::fill(d.begin(), d.end(), 0.0);
    }
}

void Processor::clear_active_outputs(ProcessBuffers64& audio) {
    for (std::size_t i = 0; i < audio.outputs.size(); ++i) {
        auto& bus = audio.outputs[i];
        if (bus.active()) bus.buffer.clear();
    }
}

void Processor::process_f64_via_f32_process_buffers(
    ProcessBuffers64& audio,
    midi::MidiBuffer& midi_in,
    midi::MidiBuffer& midi_out,
    const ProcessContext& context) {
    if (!f64_fallback_process_buffers_capacity_ok(audio)) {
        clear_active_outputs(audio);
        return;
    }

    for (std::size_t i = 0; i < audio.inputs.size(); ++i) {
        const auto& bus = audio.inputs[i];
        f64_fallback_input_views_[i].info = bus.info;
        if (bus.active()) {
            auto scratch =
                f64_fallback_input_bus_scratch_[i].view().slice(0, bus.num_samples());
            copy_f64_to_f32(scratch, bus.buffer);
            const auto& const_scratch = f64_fallback_input_bus_scratch_[i];
            f64_fallback_input_views_[i].buffer =
                const_scratch.view().slice(0, bus.num_samples());
        } else {
            f64_fallback_input_views_[i].buffer = {};
        }
    }

    for (std::size_t i = 0; i < audio.outputs.size(); ++i) {
        const auto& bus = audio.outputs[i];
        f64_fallback_output_views_[i].info = bus.info;
        if (bus.active()) {
            auto scratch =
                f64_fallback_output_bus_scratch_[i].view().slice(0, bus.num_samples());
            scratch.clear();
            f64_fallback_output_views_[i].buffer = scratch;
        } else {
            f64_fallback_output_views_[i].buffer = {};
        }
    }

    ProcessBuffers f32_audio{
        .inputs = ProcessBusBufferSet<const float>(
            std::span(f64_fallback_input_views_.data(), audio.inputs.size())),
        .outputs = ProcessBusBufferSet<float>(
            std::span(f64_fallback_output_views_.data(), audio.outputs.size())),
    };
    process(f32_audio, midi_in, midi_out, context);

    for (std::size_t i = 0; i < audio.outputs.size(); ++i) {
        auto& bus = audio.outputs[i];
        if (!bus.active()) continue;
        const auto& scratch = f64_fallback_output_bus_scratch_[i];
        copy_f32_to_f64(bus.buffer, scratch.view().slice(0, bus.num_samples()));
    }
}

// ── What the host says about itself and the track ───────────────────────────
// Storage and string clean-up are in host_track_info.cpp.

namespace {

std::optional<std::string> sanitized(const std::optional<std::string>& text) {
    if (!text)
        return std::nullopt;
    return sanitize_host_string(*text);
}

} // namespace

HostTrackInfo Processor::host_track_info() const {
    const auto state = detail::find_state(this);
    if (!state)
        return {};
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->info;
}

HostTrackInfoSubscription
Processor::subscribe_host_track_info(std::function<void(const HostTrackInfo&)> callback) {
    if (!callback)
        return {};
    auto state = detail::obtain_state(this);
    auto held = std::make_shared<std::function<void(const HostTrackInfo&)>>(std::move(callback));
    std::lock_guard<std::mutex> lock(state->mutex);
    const auto id = state->next_id++;
    state->listeners.push_back({id, std::move(held)});
    return {state, id};
}

bool Processor::set_host_track_info(HostTrackInfo info) {
    info.name = sanitized(info.name);
    info.index_namespace = sanitized(info.index_namespace);

    // `state` lasts for the whole delivery, so a callback that destroys a
    // subscription or reads the value back stays valid. Values are delivered one
    // at a time, so the newest is always heard last.
    const auto state = detail::obtain_state(this);
    std::lock_guard<std::recursive_mutex> delivery(state->delivery_mutex);
    std::uint64_t generation = 0;
    std::vector<detail::HostTrackInfoState::Listener> listeners;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->info == info)
            return false;
        state->info = info;
        generation = ++state->generation;
        listeners = state->listeners;
    }

    on_host_track_info_changed(info);
    for (const auto& listener : listeners) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            // A callback that published a newer value has delivered it to
            // everyone, so stop handing out the older one.
            if (state->generation != generation)
                break;
            if (!state->is_listening(listener.id))
                continue;
        }
        (*listener.callback)(info);
    }
    return true;
}

std::string Processor::host_name() const {
    const auto state = detail::find_state(this);
    if (!state)
        return {};
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->host_name;
}

HostNameSubscription
Processor::subscribe_host_name(std::function<void(const std::string&)> callback) {
    if (!callback)
        return {};
    auto state = detail::obtain_state(this);
    auto held = std::make_shared<std::function<void(const std::string&)>>(std::move(callback));
    std::lock_guard<std::mutex> lock(state->mutex);
    const auto id = state->next_id++;
    state->name_listeners.push_back({id, std::move(held)});
    return {state, id};
}

bool Processor::set_host_name(std::string_view name) {
    const std::string clean = sanitize_host_string(name);
    const auto state = detail::obtain_state(this);
    std::lock_guard<std::recursive_mutex> delivery(state->delivery_mutex);
    std::uint64_t generation = 0;
    std::vector<detail::HostTrackInfoState::NameListener> listeners;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->host_name == clean)
            return false;
        state->host_name = clean;
        generation = ++state->host_name_generation;
        listeners = state->name_listeners;
    }
    on_host_name_changed(clean);
    for (const auto& listener : listeners) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->host_name_generation != generation)
                break;
            bool listening = false;
            for (const auto& current : state->name_listeners)
                listening = listening || current.id == listener.id;
            if (!listening)
                continue;
        }
        (*listener.callback)(clean);
    }
    return true;
}

} // namespace pulp::format
