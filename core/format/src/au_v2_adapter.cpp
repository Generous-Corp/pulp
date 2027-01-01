// Audio Unit v2 adapter for Pulp
// Uses Apple's AudioUnitSDK (Apache 2.0) for proper AU v2 hosting contract
// Subclasses AUEffectBase and overrides ProcessBufferLists for multi-channel

#include <algorithm>
#include <optional>
#include <span>
#include <pulp/runtime/trace.hpp>
#include <pulp/state/stable_sort.hpp>
#include <cstddef>
#include <vector>
#include <AudioUnitSDK/AUPlugInDispatch.h>
#include <AudioToolbox/AudioUnitUtilities.h>
#include <AudioToolbox/AudioToolbox.h>  // kAudioUnitProperty_CocoaUI, AudioUnitCocoaViewInfo

#include <pulp/format/au_v2_adapter.hpp>
#include "cf_track_info.hpp"
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/quirk_apply.hpp>
#include <pulp/format/detail/param_host_sync.hpp>
#include <pulp/format/detail/playhead_diff.hpp>
#include <pulp/format/detail/audio_buffer_list_validation.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>

#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <pulp/runtime/plugin_instance_hooks.hpp>

namespace pulp::format::au {

PulpAUEffect::PulpAUEffect(AudioComponentInstance ci)
    : PulpAUEffect(ci, registered_factory())
{
}

PulpAUEffect::PulpAUEffect(AudioComponentInstance ci, ProcessorFactory factory)
    : AUMIDIEffectBase(ci, /*inProcessesInPlace=*/false) {
    if (factory) {
        processor_ = factory();
        render_context_.bind(processor_.get());
        if (processor_) {
            // Before any call into the processor.
            processor_->set_runtime_context(
                make_runtime_context(WrapperFormat::au_v2, Embedding::plugin));
            // Per-plug-in process setup (the GPU device layer's Dawn bootstrap) first.
            runtime::notify_plugin_instance_created(processor_->descriptor().bundle_id);
            sample_accurate_params_ = processor_->wants_sample_accurate_parameters();
            param_events_monitor_.arm(!sample_accurate_params_, &param_events_);
            slice_scheduled_params_ =
                sample_accurate_params_ && processor_->wants_au_scheduled_parameter_slices();
            processor_->set_state_store(&store_);
            processor_->define_parameters(store_);
            // Compile/verify the editor's scripts off-thread before the host
            // asks for the view (once per plug-in per process).
            request_editor_prewarm(*processor_);
            // Cache the immutable descriptor so the render path can view its bus
            // names without a per-block copy (which would allocate on the audio
            // thread).
            descriptor_ = processor_->descriptor();
            // The effect delivers MIDI output through the host callback exactly
            // when the descriptor declares it (aumf with produces_midi).
            panic_state_ = processor_->panic_state();
            panic_state_->attach(descriptor_.produces_midi);
            has_sidechain_element_ = effect_has_sidechain_element(descriptor_);
            // Discover the plug-in's bundled factory presets. Empty for a
            // plug-in that ships none, and for any build not loaded from a
            // bundle (a unit-test binary, a standalone host).
            factory_presets_.bind(store_, descriptor_.manufacturer, descriptor_.name);

            // Resolve host accommodations once via the runtime policy.
            const auto& host_info = processor_->runtime_context().host;
            host_quirks_ = resolved_quirks(host_info.type, host_info.version);

            // Inject an automatable Bypass when host-quirk policy requests
            // one and the plugin declared none. Do this before the AU param
            // list is built from the store, then detect it so
            // ProcessBufferLists can honor it with a pass-through.
            maybe_synthesize_bypass(store_, host_quirks_);
            for (const auto& p : store_.all_params()) {
                // Declared designation wins; falls back to the legacy
                // name/range heuristic for params that declare none.
                if (state::is_bypass_param(p)) {
                    bypass_param_id_ = p.id;
                    break;
                }
            }

            // Editor -> host parameter path: gesture brackets + value-change
            // notification, wired once through the shared AU v2 bridge.
            wire_host_parameter_bridge(store_, GetComponentInstance(),
                                               ui_push_listener_);
            state_keeper_.start();
            state_dirty_.start(*processor_, [this] {
                // A PresentPreset notice during a gesture can end the host's
                // automation write, so take() waits a while for it to close.
                if (!state_dirty_.take(store_.open_gesture_count() != 0))
                    return;
                state_keeper_.change_reported(true);
                // Apple documents no "state changed" notice. ClassInfo is the saved
                // state; some hosts act only on PresentPreset.
                PropertyChanged(kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0);
                PropertyChanged(kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0);
            });
            parameter_display_names_.start(
                store_, [this](state::ParamID id) {
                    PropertyChanged(
                        kAudioUnitProperty_ParameterInfo,
                        kAudioUnitScope_Global,
                        static_cast<AudioUnitElement>(id));
                });

            // Set defaults in AU parameter system at construction time so hosts
            // can inspect them before Initialize() is called.
            for (const auto& param : store_.all_params()) {
                Globals()->SetParameter(
                    static_cast<AudioUnitParameterID>(param.id),
                    param.range.default_value);
            }
        }
    }
}

void PulpAUEffect::publish_parameter_display_changes()
{
    parameter_display_names_.poll_main_thread();
}

OSStatus PulpAUEffect::GetParameterList(AudioUnitScope inScope,
                                        AudioUnitParameterID* outParameterList,
                                        UInt32& outNumParameters)
{
    return fill_parameter_list(store_, inScope, outParameterList,
                                       outNumParameters);
}

OSStatus PulpAUEffect::GetParameterInfo(AudioUnitScope inScope,
                                        AudioUnitParameterID inParameterID,
                                        AudioUnitParameterInfo& outParameterInfo)
{
    return fill_parameter_info(store_, inScope, inParameterID,
                               outParameterInfo,
                               /*advertise_value_strings=*/true);
}

OSStatus PulpAUEffect::GetParameterValueStrings(AudioUnitScope inScope,
                                                AudioUnitParameterID inParameterID,
                                                CFArrayRef* outStrings)
{
    return fill_parameter_value_strings(store_, inScope, inParameterID,
                                                outStrings);
}

OSStatus PulpAUEffect::GetParameter(AudioUnitParameterID inID, AudioUnitScope inScope,
                                    AudioUnitElement inElement, Float32& outValue)
{
    // Single source of truth: the host reads the plugin's StateStore directly
    // (matching the plain value range declared by GetParameterInfo). No separate
    // Globals copy, so nothing to reconcile and nothing to snap back.
    if (inScope == kAudioUnitScope_Global &&
        store_.info(static_cast<state::ParamID>(inID)) != nullptr) {
        outValue = store_.get_value(static_cast<state::ParamID>(inID));
        return noErr;
    }
    return AUMIDIEffectBase::GetParameter(inID, inScope, inElement, outValue);
}

OSStatus PulpAUEffect::SetParameter(AudioUnitParameterID inID, AudioUnitScope inScope,
                                    AudioUnitElement inElement, Float32 inValue,
                                    UInt32 inBufferOffsetInFrames)
{
    // Host-side write (automation playback, generic UI, preset recall) lands
    // straight in the store that process() reads. set_value_rt is RT-safe (the
    // host may call this from the render thread) and fires the inline Audio
    // listener synchronously, where the host-write guard suppresses the echo
    // back to the host.
    if (inScope == kAudioUnitScope_Global &&
        store_.info(static_cast<state::ParamID>(inID)) != nullptr) {
        ScopedHostParamWrite host_write;
        store_.set_value_rt(static_cast<state::ParamID>(inID), inValue);
        return noErr;
    }
    return AUMIDIEffectBase::SetParameter(inID, inScope, inElement, inValue,
                                          inBufferOffsetInFrames);
}

OSStatus PulpAUEffect::ScheduleParameter(
    const AudioUnitParameterEvent* events, UInt32 num_events)
{
    if (events == nullptr && num_events != 0)
        return kAudioUnitErr_InvalidParameter;
    if (num_events == 0) return noErr;

    // AUBase::ScheduleParameter immediately calls SetParameter for every
    // immediate event before retaining the event for Render(). That advances
    // Pulp's StateStore to the final host value before the event's requested
    // sample offset. Retain the events ourselves; ProcessScheduledSlice applies
    // them at the correct slice boundary and exposes ramps through
    // Processor::param_events().
    auto& scheduled = GetParamEventList();
    scheduled.insert(scheduled.end(), events, events + num_events);
    return noErr;
}

namespace {

SInt32 scheduled_start_offset(const AudioUnitParameterEvent& event) noexcept {
    return event.eventType == kParameterEvent_Immediate
               ? static_cast<SInt32>(event.eventValues.immediate.bufferOffset)
               : event.eventValues.ramp.startBufferOffset;
}

float scheduled_ramp_value_at(const AudioUnitParameterEvent& event, UInt32 frame) noexcept {
    const auto& ramp = event.eventValues.ramp;
    const auto ramp_start = static_cast<UInt32>(std::max<SInt32>(0, ramp.startBufferOffset));
    const auto duration = ramp.durationInFrames;
    if (frame < ramp_start)
        return ramp.startValue;
    if (duration == 0 || frame >= ramp_start + duration)
        return ramp.endValue;
    const auto t = static_cast<float>(frame - ramp_start) / static_cast<float>(duration);
    return ramp.startValue + (ramp.endValue - ramp.startValue) * t;
}

constexpr std::size_t kScheduledRampCapacity = 256;
constexpr std::size_t kScheduledSortCapacity = 4096;

} // namespace

// A sample-accurate processor's view of a buffer's scheduled automation, for a
// single render: each point at its buffer offset. An immediate event is a step
// at its offset; a ramp is a step to its value where it starts in this buffer,
// then a ramp to its value at the earlier of its end and the buffer's end.
// Expects `events` sorted by start offset.
void PulpAUEffect::queue_scheduled_events(const ParameterEventList& events,
                                          UInt32 frames_to_process) {
    const auto last_frame = static_cast<SInt32>(frames_to_process) - 1;
    for (const auto& event : events) {
        if (event.scope != kAudioUnitScope_Global || event.element != 0)
            continue;
        const auto param_id = static_cast<state::ParamID>(event.parameter);
        if (store_.info(param_id) == nullptr)
            continue;
        if (event.eventType == kParameterEvent_Immediate) {
            // A point at or past the buffer's end is not in this buffer.
            const auto offset = static_cast<SInt64>(event.eventValues.immediate.bufferOffset);
            if (offset > last_frame)
                continue;
            param_events_.push(
                {param_id, static_cast<int32_t>(offset), event.eventValues.immediate.value, 0});
        } else if (event.eventType == kParameterEvent_Ramped) {
            const auto& ramp = event.eventValues.ramp;
            const SInt64 start = std::max<SInt64>(0, ramp.startBufferOffset);
            if (start > last_frame)
                continue;
            const SInt64 end = std::min<SInt64>(static_cast<SInt64>(ramp.startBufferOffset) +
                                                    ramp.durationInFrames,
                                                frames_to_process);
            const auto start_frame = static_cast<UInt32>(start);
            param_events_.push({param_id, static_cast<int32_t>(start),
                                scheduled_ramp_value_at(event, start_frame), 0});
            if (end > start)
                param_events_.push({param_id, static_cast<int32_t>(start),
                                    scheduled_ramp_value_at(event, static_cast<UInt32>(end)),
                                    static_cast<int32_t>(end - start)});
        }
    }
}

// Each parameter takes the value of its latest scheduled event (a ramp counts
// at its start and contributes its value at the buffer end), written to the
// store once, as one batch. One unsorted pass finds the latest event per
// parameter, so dense automation costs one store write per parameter rather
// than a write and a listener call per event. Parameters the store does not
// own keep AUBase's element map.
void PulpAUEffect::write_scheduled_end_values(ParameterEventList& events,
                                              UInt32 frames_to_process) {
    const auto params = store_.all_params();
    bool foreign = false;
    scheduled_touched_.clear();
    for (std::size_t i = 0; i < events.size(); ++i) {
        const auto& event = events[i];
        if (event.scope != kAudioUnitScope_Global || event.element != 0)
            continue;
        if (event.eventType != kParameterEvent_Immediate &&
            event.eventType != kParameterEvent_Ramped)
            continue;
        // An event that starts past the buffer's end is not in this buffer;
        // one exactly at its end still sets the value the buffer ends on.
        if (scheduled_start_offset(event) > static_cast<SInt32>(frames_to_process))
            continue;
        const auto* info = store_.info(static_cast<state::ParamID>(event.parameter));
        if (info == nullptr) {
            foreign = true;
            continue;
        }
        const auto index = static_cast<std::size_t>(info - params.data());
        if (index >= scheduled_latest_.size())
            continue;
        auto& latest = scheduled_latest_[index];
        const SInt32 offset = scheduled_start_offset(event);
        if (latest.event < 0) {
            scheduled_touched_.push_back(static_cast<std::uint32_t>(index));
        } else if (offset < latest.offset) {
            continue; // an equal offset later in host order wins
        }
        latest = {offset, static_cast<std::int32_t>(i)};
    }
    {
        ScopedHostParamWrite host_write;
        // One batch write: touched parameters are distinct, and the
        // buffer holds one slot per parameter (Initialize()).
        scheduled_writes_.clear();
        for (const auto index : scheduled_touched_) {
            auto& latest = scheduled_latest_[index];
            const auto& event = events[static_cast<std::size_t>(latest.event)];
            scheduled_writes_.push_back(
                {params[index].id, event.eventType == kParameterEvent_Immediate
                                       ? event.eventValues.immediate.value
                                       : scheduled_ramp_value_at(event, frames_to_process)});
            latest = {};
        }
        store_.set_values_rt(scheduled_writes_);
    }
    if (foreign) {
        // Parameters the store does not own keep AUBase's element map,
        // in time order so the later event wins.
        state::stable_sort_in_place(
            events.begin(), events.end(),
            [](const AudioUnitParameterEvent& a, const AudioUnitParameterEvent& b) {
                return scheduled_start_offset(a) < scheduled_start_offset(b);
            });
        for (const auto& event : events) {
            if (event.eventType != kParameterEvent_Immediate ||
                event.scope != kAudioUnitScope_Global || event.element != 0 ||
                store_.info(static_cast<state::ParamID>(event.parameter)) != nullptr)
                continue;
            if (auto* element = GetElement(event.scope, event.element))
                element->SetScheduledEvent(event.parameter, event, 0, frames_to_process);
        }
    }
}

// AUBase's version rescans the whole event list at every slice and rewrites
// every past event into the element map each time, so its cost grows with
// events x slices. This one renders the buffer once unless the processor asked
// for slices. When slicing, it sorts once (stably, so a host's order for
// coincident events survives; a counting sort over storage reserved in
// Initialize(), or an in-place merge sort past it -- never an allocation),
// finds each break point from a cursor, and leaves the per-slice application
// to ProcessScheduledSlice.
OSStatus PulpAUEffect::ProcessForScheduledParams(ParameterEventList& events,
                                                 UInt32 frames_to_process, void* user_data) {
    const auto by_start = [](const AudioUnitParameterEvent& a, const AudioUnitParameterEvent& b) {
        return scheduled_start_offset(a) < scheduled_start_offset(b);
    };
    const auto sort_events = [&] {
        if (!std::is_sorted(events.begin(), events.end(), by_start) &&
            !state::stable_counting_sort(
                events.begin(), events.end(),
                [](const AudioUnitParameterEvent& e) { return scheduled_start_offset(e); },
                std::span<AudioUnitParameterEvent>(scheduled_sort_scratch_),
                std::span<std::uint32_t>(scheduled_offset_counts_)))
            state::stable_sort_in_place(events.begin(), events.end(), by_start);
    };

    if (!slice_scheduled_params_ && frames_to_process > 0) {
        // One process() call for the whole buffer, as VST3 and CLAP render.
        // A sample-accurate processor gets every point in param_events() at
        // its buffer offset (a ramp as its starting value plus a ramp to its
        // value at the buffer's end); a block-rate one gets none. Either way
        // the store holds each parameter's end-of-buffer value.
        param_events_.clear();
        if (sample_accurate_params_) {
            sort_events();
            queue_scheduled_events(events, frames_to_process);
        }
        write_scheduled_end_values(events, frames_to_process);
        scheduled_slice_active_ = true; // keep the queue for this render
        slice_frame_offset_ = 0;
        const auto result =
            AUEffectBase::ProcessScheduledSlice(user_data, 0, frames_to_process, frames_to_process);
        scheduled_slice_active_ = false;
        return result;
    }

    sort_events();

    scheduled_events_ = &events;
    scheduled_cursor_ = 0;
    scheduled_ramps_.clear();
    scheduled_ramps_overflowed_ = false;
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (events[i].eventType != kParameterEvent_Ramped)
            continue;
        if (scheduled_ramps_.size() < kScheduledRampCapacity)
            scheduled_ramps_.push_back({static_cast<std::uint32_t>(i), false});
        else
            scheduled_ramps_overflowed_ = true;
    }

    OSStatus result = noErr;
    UInt32 start = 0;
    std::size_t next = 0;
    while (start < frames_to_process) {
        UInt32 end = frames_to_process;
        while (next < events.size() &&
               scheduled_start_offset(events[next]) <= static_cast<SInt32>(start))
            ++next;
        if (next < events.size())
            end = std::min(end, static_cast<UInt32>(scheduled_start_offset(events[next])));
        const auto consider_ramp_end = [&](const AudioUnitParameterEvent& event) {
            const SInt64 ramp_end = static_cast<SInt64>(event.eventValues.ramp.startBufferOffset) +
                                    static_cast<SInt64>(event.eventValues.ramp.durationInFrames);
            if (ramp_end > static_cast<SInt64>(start) && ramp_end < static_cast<SInt64>(end))
                end = static_cast<UInt32>(ramp_end);
        };
        if (scheduled_ramps_overflowed_) {
            for (const auto& event : events)
                if (event.eventType == kParameterEvent_Ramped)
                    consider_ramp_end(event);
        } else {
            for (const auto& ramp : scheduled_ramps_)
                consider_ramp_end(events[ramp.index]);
        }
        result = ProcessScheduledSlice(user_data, start, end - start, frames_to_process);
        if (result != noErr)
            break;
        start = end;
    }
    scheduled_events_ = nullptr;
    return result;
}

OSStatus PulpAUEffect::ProcessScheduledSlice(
    void* user_data, UInt32 start_frame_in_buffer, UInt32 slice_frames,
    UInt32 total_buffer_frames)
{
    const auto slice_end = start_frame_in_buffer + slice_frames;
    param_events_.clear();
    // Called by ProcessForScheduledParams above; a direct caller without a
    // prepared render gets no automation for the slice.
    const auto* events = scheduled_events_;
    if (events == nullptr) {
        return AUEffectBase::ProcessScheduledSlice(user_data, start_frame_in_buffer, slice_frames,
                                                   total_buffer_frames);
    }

    // Host writes, not editor edits; scoped to the apply phases so a write the
    // Processor makes during the slice is not mistaken for one.
    std::optional<ScopedHostParamWrite> host_write;
    host_write.emplace();
    auto apply_value = [this](state::ParamID param_id, float value) {
        store_.set_value_rt(param_id, value);
    };
    const auto is_global = [](const AudioUnitParameterEvent& event) {
        return event.scope == kAudioUnitScope_Global && event.element == 0;
    };
    const auto ramp_value_at = scheduled_ramp_value_at;
    // An immediate overrides a ramp on the same parameter that precedes it in
    // the sorted list: one that starts earlier, or at the same offset earlier
    // in host order. A ramp after it at the same offset still wins.
    const auto supersede_earlier_ramps = [this](std::size_t event_index,
                                                AudioUnitParameterID parameter) {
        for (auto& ramp : scheduled_ramps_)
            if (ramp.index < event_index && (*scheduled_events_)[ramp.index].parameter == parameter)
                ramp.superseded = true;
    };

    // Immediates up to this slice's start take effect once, in time order (a
    // later one wins), and supersede an earlier ramp on the same parameter.
    // Parameters the store does not own keep AUBase's element-map path.
    while (scheduled_cursor_ < events->size() &&
           scheduled_start_offset((*events)[scheduled_cursor_]) <=
               static_cast<SInt32>(start_frame_in_buffer)) {
        const auto event_index = scheduled_cursor_++;
        const auto& event = (*events)[event_index];
        if (event.eventType != kParameterEvent_Immediate || !is_global(event))
            continue;
        const auto param_id = static_cast<state::ParamID>(event.parameter);
        if (store_.info(param_id) == nullptr) {
            if (auto* element = GetElement(event.scope, event.element))
                element->SetScheduledEvent(event.parameter, event, start_frame_in_buffer,
                                           slice_frames);
            continue;
        }
        apply_value(param_id, event.eventValues.immediate.value);
        if (event.eventValues.immediate.bufferOffset == start_frame_in_buffer)
            param_events_.push({param_id, 0, event.eventValues.immediate.value, 0});
        supersede_earlier_ramps(event_index, event.parameter);
    }

    // Ramps under way at this slice's start: the store takes their value here
    // and the processor gets the segment to this slice's end.
    const auto apply_ramp = [&](const AudioUnitParameterEvent& event, bool superseded) {
        if (superseded || !is_global(event))
            return;
        const auto param_id = static_cast<state::ParamID>(event.parameter);
        if (store_.info(param_id) == nullptr)
            return;
        const auto& ramp = event.eventValues.ramp;
        const auto ramp_start = std::max<SInt32>(0, ramp.startBufferOffset);
        if (start_frame_in_buffer < static_cast<UInt32>(ramp_start))
            return;
        const auto ramp_end = static_cast<UInt32>(ramp_start) + ramp.durationInFrames;
        apply_value(param_id, ramp_value_at(event, start_frame_in_buffer));
        if (start_frame_in_buffer < ramp_end) {
            const auto segment_end = std::min(slice_end, ramp_end);
            param_events_.push({param_id, 0, ramp_value_at(event, segment_end),
                                static_cast<int32_t>(segment_end - start_frame_in_buffer)});
        }
    };
    if (scheduled_ramps_overflowed_) {
        // Past the ramp capacity there is no per-ramp record, so replay every
        // event that has started, in host order: the last one for a
        // parameter sets its value, as when each event is applied in turn.
        for (std::size_t i = 0; i < scheduled_cursor_; ++i) {
            const auto& event = (*events)[i];
            if (event.eventType == kParameterEvent_Ramped) {
                apply_ramp(event, false);
            } else if (event.eventType == kParameterEvent_Immediate && is_global(event) &&
                       store_.info(static_cast<state::ParamID>(event.parameter)) != nullptr) {
                apply_value(static_cast<state::ParamID>(event.parameter),
                            event.eventValues.immediate.value);
            }
        }
    } else {
        for (const auto& ramp : scheduled_ramps_)
            apply_ramp((*events)[ramp.index], ramp.superseded);
    }
    param_events_.sort();
    host_write.reset();

    scheduled_slice_active_ = true;
    slice_frame_offset_ = start_frame_in_buffer;
    const auto result = AUEffectBase::ProcessScheduledSlice(
        user_data, start_frame_in_buffer, slice_frames, total_buffer_frames);
    slice_frame_offset_ = 0;
    scheduled_slice_active_ = false;

    // After the last slice, leave StateStore at the value in effect at the end
    // of the buffer, so legacy block-rate processors and editor projections
    // observe the same terminal state as sample-aware processors. Earlier
    // slices need nothing here: the next slice applies its own start.
    if (slice_end >= total_buffer_frames) {
        host_write.emplace();
        for (std::size_t i = scheduled_cursor_; i < events->size(); ++i) {
            const auto& event = (*events)[i];
            if (scheduled_start_offset(event) > static_cast<SInt32>(slice_end))
                break;
            if (event.eventType != kParameterEvent_Immediate || !is_global(event))
                continue;
            const auto param_id = static_cast<state::ParamID>(event.parameter);
            if (store_.info(param_id) != nullptr)
                apply_value(param_id, event.eventValues.immediate.value);
            supersede_earlier_ramps(i, event.parameter);
        }
        const auto settle_ramp = [&](const AudioUnitParameterEvent& event, bool superseded) {
            if (superseded || !is_global(event))
                return;
            const auto param_id = static_cast<state::ParamID>(event.parameter);
            if (store_.info(param_id) == nullptr)
                return;
            if (slice_end <
                static_cast<UInt32>(std::max<SInt32>(0, event.eventValues.ramp.startBufferOffset)))
                return;
            apply_value(param_id, ramp_value_at(event, slice_end));
        };
        if (scheduled_ramps_overflowed_) {
            // Replay in host order, as at a slice start.
            for (const auto& event : *events) {
                if (scheduled_start_offset(event) > static_cast<SInt32>(slice_end))
                    break;
                if (event.eventType == kParameterEvent_Ramped) {
                    settle_ramp(event, false);
                } else if (event.eventType == kParameterEvent_Immediate && is_global(event) &&
                           store_.info(static_cast<state::ParamID>(event.parameter)) != nullptr) {
                    apply_value(static_cast<state::ParamID>(event.parameter),
                                event.eventValues.immediate.value);
                }
            }
        } else {
            for (const auto& ramp : scheduled_ramps_)
                settle_ramp((*events)[ramp.index], ramp.superseded);
        }
    }
    return result;
}

OSStatus PulpAUEffect::GetPropertyInfo(AudioUnitPropertyID inID, AudioUnitScope inScope,
                                       AudioUnitElement inElement, UInt32& outDataSize,
                                       bool& outWritable)
{
    if (inID == kAudioUnitProperty_AUHostIdentifier)
        return detail::au_host_identifier_info(inScope, outDataSize, outWritable);
    if (inID == kAudioUnitProperty_OfflineRender)
        return offline_render_.property_info(inScope, outDataSize, outWritable);
    if (inID == kAudioUnitProperty_ParameterClumpName)
        return fill_parameter_clump_property_info(store_, inScope, outDataSize,
                                                  outWritable);
    if (inID == kAudioUnitProperty_RenderContextObserver)
        return render_context_.property_info(inScope, inElement, outDataSize, outWritable);
    if (inID == kAudioUnitProperty_SupportsMPE)
        return fill_supports_mpe_property_info(descriptor_.effective_capabilities().supports_mpe,
                                               inScope, outDataSize, outWritable);
    if (inID == kPulpEditorContextProperty) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (inElement != 0) return kAudioUnitErr_InvalidElement;
        outDataSize = sizeof(PulpEditorContext);
        outWritable = false;
        return noErr;
    }
    if (inID == kAudioUnitProperty_CocoaUI && g_cocoa_view_info_filler) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AudioUnitCocoaViewInfo);
        outWritable = false;
        return noErr;
    }
    if (inID == kAudioUnitProperty_MIDIOutputCallbackInfo &&
        plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(CFArrayRef);
        outWritable = false;  // read: host queries the output name list
        return noErr;
    }
    if (inID == kAudioUnitProperty_MIDIOutputCallback &&
        plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AUMIDIOutputCallbackStruct);
        outWritable = true;  // write: host installs the delivery callback
        return noErr;
    }
    // Per-value string conversion for CONTINUOUS parameters. The host passes
    // the target ParamID inside the in/out struct (not via inElement), so we
    // advertise support at global scope and validate the specific parameter in
    // GetProperty. Read-only from the host's perspective.
    if (inID == kAudioUnitProperty_ParameterStringFromValue) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AudioUnitParameterStringFromValue);
        outWritable = false;
        return noErr;
    }
    if (inID == kAudioUnitProperty_ParameterValueFromString) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        outDataSize = sizeof(AudioUnitParameterValueFromString);
        outWritable = false;
        return noErr;
    }
    return AUMIDIEffectBase::GetPropertyInfo(inID, inScope, inElement, outDataSize, outWritable);
}

OSStatus PulpAUEffect::GetProperty(AudioUnitPropertyID inID, AudioUnitScope inScope,
                                   AudioUnitElement inElement, void* outData)
{
    if (inID == kAudioUnitProperty_OfflineRender)
        return offline_render_.get(inScope, outData);
    if (inID == kAudioUnitProperty_ParameterClumpName)
        return fill_parameter_clump_name(store_, inScope, outData);
    if (inID == kAudioUnitProperty_RenderContextObserver)
        return render_context_.get(inScope, inElement, outData);
    if (inID == kAudioUnitProperty_SupportsMPE)
        return fill_supports_mpe(descriptor_.effective_capabilities().supports_mpe, inScope,
                                 outData);
    if (inID == kPulpEditorContextProperty) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (inElement != 0) return kAudioUnitErr_InvalidElement;
        if (!outData) return kAudioUnitErr_InvalidProperty;
        auto* ctx = static_cast<PulpEditorContext*>(outData);
        ctx->processor = processor_.get();
        ctx->store = &store_;
        ctx->owner_alive = owner_alive_.capture();
        ctx->contract_sessions = &contract_sessions_;
        ctx->state_keeper = &state_keeper_;
        return noErr;
    }
    if (inID == kAudioUnitProperty_CocoaUI && g_cocoa_view_info_filler) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (!outData) return kAudioUnitErr_InvalidProperty;
        return g_cocoa_view_info_filler(outData) ? noErr : kAudioUnitErr_InvalidProperty;
    }
    if (inID == kAudioUnitProperty_MIDIOutputCallbackInfo &&
        plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (!outData) return kAudioUnitErr_InvalidProperty;
        // One MIDI output stream named after the plugin.
        *static_cast<CFArrayRef*>(outData) = make_midi_output_names(
            descriptor_.name.c_str());
        return noErr;
    }
    if (inID == kAudioUnitProperty_MIDIOutputCallback &&
        plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        // Reflect the currently published pair (acquire-load the snapshot).
        return midi_output_callback_.reflect(outData);
    }
    // Continuous-parameter display: value -> string. The host owns and releases
    // outString, so create it with a +1 retain. inValue == nullptr means "use
    // the parameter's current value" per the AU convention.
    if (inID == kAudioUnitProperty_ParameterStringFromValue) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (!outData) return kAudioUnitErr_InvalidProperty;
        return parameter_string_from_value(store_, outData);
    }
    // Continuous-parameter text entry: string -> value.
    if (inID == kAudioUnitProperty_ParameterValueFromString) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (!outData) return kAudioUnitErr_InvalidProperty;
        return parameter_value_from_string(store_, outData);
    }
    return AUMIDIEffectBase::GetProperty(inID, inScope, inElement, outData);
}

void PulpAUEffect::PropertyChanged(AudioUnitPropertyID inID, AudioUnitScope inScope,
                                   AudioUnitElement inElement) {
    if (inID == kAudioUnitProperty_ContextName && processor_)
        processor_->set_host_track_info(detail::track_info_from_context_name(GetContextName()));
    ausdk::AUMIDIEffectBase::PropertyChanged(inID, inScope, inElement);
}

OSStatus PulpAUEffect::SetProperty(AudioUnitPropertyID inID, AudioUnitScope inScope,
                                   AudioUnitElement inElement, const void* inData,
                                   UInt32 inDataSize)
{
    if (inID == kAudioUnitProperty_AUHostIdentifier)
        return detail::set_au_host_identifier(processor_.get(), inScope, inData, inDataSize);
    if (inID == kAudioUnitProperty_OfflineRender)
        return offline_render_.set(inScope, inData, inDataSize);
    // The host installs (or clears) the MIDI-output delivery callback here on the
    // main thread; the render thread reads it each block. Publish the
    // (callback, userData) pair atomically via a double-buffered slot so the
    // render thread never observes a torn pair (a fresh callback paired with a
    // stale userData). Write the inactive slot, then release-store the pointer to
    // it; the render side acquire-loads a single, internally-consistent pair.
    if (inID == kAudioUnitProperty_MIDIOutputCallback && plugin_produces_midi()) {
        if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        return midi_output_callback_.publish(inData, inDataSize);
    }
    return AUMIDIEffectBase::SetProperty(inID, inScope, inElement, inData, inDataSize);
}

UInt32 PulpAUEffect::SupportedNumChannels(const AUChannelInfo** outInfo)
{
    if (!processor_) return 0;
    // Fill the per-instance member table so the returned pointer outlives the
    // call (the host reads it after we return) without per-call allocation.
    UInt32 count = build_channel_info(processor_->descriptor(), channel_info_.data());

    // AUEffectBase negotiates the host stream format before Initialize() runs.
    // Strict mono effects are still processed as mono by Pulp, but Initialize()
    // and ProcessBufferLists deliberately accept AU hosts that retain a
    // deinterleaved stereo main bus and normalize that shape to channel zero.
    // Advertise that adapter-owned accommodation here; leaving it out makes
    // AUEffectBase reject the host's default stereo format with
    // kAudioUnitErr_FormatNotSupported (-10868), so the compatibility branch
    // in Initialize() is never reached. The processor contract remains mono:
    // only the adapter's capability table includes this extra pair.
    const auto& descriptor = processor_->descriptor();
    const bool strict_mono = descriptor.supported_bus_layouts.empty() &&
                             descriptor.default_input_channels() == 1 &&
                             descriptor.default_output_channels() == 1;
    if (strict_mono && count < kMaxChannelInfoPairs) {
        bool has_stereo_pair = false;
        for (UInt32 i = 0; i < count; ++i) {
            has_stereo_pair |=
                channel_info_[i].inChannels == 2 && channel_info_[i].outChannels == 2;
        }
        if (!has_stereo_pair)
            channel_info_[count++] = {2, 2};
    }
    if (outInfo) *outInfo = channel_info_.data();
    return count;
}

bool PulpAUEffect::plugin_produces_midi() const noexcept
{
    return processor_ && processor_->descriptor().produces_midi;
}

OSStatus PulpAUEffect::Initialize()
{
    PULP_TRACE_SCOPE_NAMED("lifecycle", "au_v2_initialize");
    auto result = AUEffectBase::Initialize();
    if (result != noErr) return result;
    // A host offline-render write older than this session no longer applies.
    offline_render_.begin_session();

    // The side chain is delivered sample-for-sample against the main bus, so
    // both must run at one rate. ChangeStreamFormat keeps them in step for a
    // host that only configures element 0; reaching here with a mismatch means
    // the host set the side-chain element to a different rate explicitly.
    if (has_sidechain_element_ &&
        Inputs().GetNumberOfElements() > kSidechainInputElement) {
        const auto sidechain_rate =
            Input(kSidechainInputElement).GetStreamFormat().mSampleRate;
        if (sidechain_rate != Output(0).GetStreamFormat().mSampleRate) {
            runtime::log_error("AU v2: side-chain sample rate {} Hz does not match "
                               "the main bus rate {} Hz",
                               sidechain_rate, Output(0).GetStreamFormat().mSampleRate);
            return kAudioUnitErr_FormatNotSupported;
        }
    }

    if (processor_) {
        PrepareContext ctx;
        ctx.sample_rate = GetSampleRate();
        ctx.max_buffer_size = GetMaxFramesPerSlice();
        // GetNumberOfChannels() is the AU host/mixer width and may be stereo
        // even when the negotiated effect buses are mono.  Prepare from the
        // actual stream formats that ProcessBufferLists will validate.
        const auto& input_format = Input(0).GetStreamFormat();
        const auto& output_format = Output(0).GetStreamFormat();
        const int input_channels = static_cast<int>(input_format.mChannelsPerFrame);
        const int output_channels = static_cast<int>(output_format.mChannelsPerFrame);
        // AU hosts commonly keep an effect's main bus stereo even when the
        // Processor declares a strict mono contract. Keep the native prepare
        // width at one channel and normalize that host shape in
        // ProcessBufferLists, where surplus channels can be cleared safely.
        const bool mono_effect_stereo_compat =
            descriptor_.default_input_channels() == 1 &&
            descriptor_.default_output_channels() == 1 && input_channels == 2 &&
            output_channels == 2 &&
            (input_format.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0 &&
            (output_format.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
        // Preserve AU's established negotiation behavior for multi-channel
        // processors: hosts may choose a compatible width different from the
        // descriptor default (auval exercises this with 1/1 for 2/2 effects).
        // The extra refusal is needed only for strict mono processors, where
        // the adapter's stereo compatibility path is the deliberate escape.
        const bool strict_mono =
            descriptor_.default_input_channels() == 1 && descriptor_.default_output_channels() == 1;
        if (strict_mono && !mono_effect_stereo_compat &&
            (input_channels != 1 || output_channels != 1)) {
            runtime::log_error("AU v2: negotiated bus width {} in / {} out does not match "
                               "descriptor {} in / {} out",
                               input_channels, output_channels,
                               descriptor_.default_input_channels(),
                               descriptor_.default_output_channels());
            return kAudioUnitErr_FormatNotSupported;
        }
        ctx.input_channels = mono_effect_stereo_compat ? 1 : input_channels;
        ctx.output_channels = mono_effect_stereo_compat ? 1 : output_channels;
        processor_->prepare(ctx);
        // No reconcile state to seed and no Globals→store pull: store_ is the
        // single source of truth and already holds the current values (defaults
        // from define_parameters, or the values RestoreState wrote). Pulling
        // Globals here would clobber a restored preset with construction defaults.

        // Size the bypass dry-delay line to the reported latency so a bypassed
        // block emits `input[n - latency]`, matching the host's PDC on the wet
        // path. Allocates here (off the render thread); a 0 latency leaves it a
        // zero-copy passthrough. Same policy the CLAP/VST3 adapters apply.
        bypass_.prepare(reported_latency_samples(
            processor_->latency_samples(), host_quirks_));
    }

    // Pre-size the per-block MIDI buffers so the render drain loop appends
    // without heap allocation. Capacity-limited: add()/add_sysex_copy() drop
    // past the reserved bound instead of growing the underlying vectors
    // (matches the VST3/CLAP adapters).
    // Room for a full block and for every release a skipped block left behind.
    midi_in_.reserve(kMaxEventsPerBlock + SkippedReleases::kMaxEvents, kMaxSysexPerBlock,
                     kMaxSysexPayloadBytes);
    skipped_releases_.clear();
    // MIDI queued in an earlier render session must not sound in this one.
    while (midi_in_queue_.try_pop()) {
    }
    while (sysex_in_queue_.try_pop()) {
    }
    midi_out_.reserve(kMaxEventsPerBlock, kMaxSysexPerBlock, kMaxSysexPayloadBytes);
    midi_in_.set_realtime_capacity_limit(true);
    midi_out_.set_realtime_capacity_limit(true);

    // Pre-size the per-channel pointer vectors so the render-time resize() never
    // grows capacity (and thus never allocates) in steady state. The render
    // block resizes to the host-supplied buffer count, which is at most the
    // configured channel count in AU's non-interleaved float model; reserving to
    // it up front turns the first render / reconfig resize into a no-op realloc.
    scheduled_ramps_.reserve(kScheduledRampCapacity);
    scheduled_sort_scratch_.resize(kScheduledSortCapacity);
    scheduled_latest_.assign(store_.all_params().size(), {});
    scheduled_touched_.clear();
    scheduled_touched_.reserve(store_.all_params().size());
    scheduled_writes_.clear();
    scheduled_writes_.reserve(store_.all_params().size());
    scheduled_offset_counts_.resize(static_cast<std::size_t>(GetMaxFramesPerSlice()) + 1);
    input_ptrs_.reserve(static_cast<std::size_t>(Input(0).GetStreamFormat().mChannelsPerFrame));
    output_ptrs_.reserve(static_cast<std::size_t>(Output(0).GetStreamFormat().mChannelsPerFrame));

    warm_render_path();
    block_timing_.mark_discontinuity();

    runtime::log_debug("AU v2: initialized with {} channels at {} Hz", GetNumberOfChannels(),
                       GetSampleRate());
    return noErr;
}

void PulpAUEffect::warm_render_path() {
    if (!processor_)
        return;
    const UInt32 frames = std::min<UInt32>(GetMaxFramesPerSlice(), 64);
    if (frames == 0)
        return;
    // One silent buffer list per side, shaped like the configured stream format
    // so validation accepts it and the wiring loops run.
    struct List {
        std::vector<std::byte> header;
        std::vector<std::vector<float>> data;
        AudioBufferList* get() {
            return reinterpret_cast<AudioBufferList*>(header.data());
        }
    };
    auto make = [&](const AudioStreamBasicDescription& format) {
        List list;
        const bool noninterleaved = (format.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
        const UInt32 buffers = noninterleaved ? format.mChannelsPerFrame : 1;
        const UInt32 per_buffer = noninterleaved ? 1 : format.mChannelsPerFrame;
        list.header.resize(offsetof(AudioBufferList, mBuffers) +
                           std::max<UInt32>(buffers, 1) * sizeof(AudioBuffer));
        list.get()->mNumberBuffers = buffers;
        for (UInt32 b = 0; b < buffers; ++b) {
            auto& samples =
                list.data.emplace_back(static_cast<std::size_t>(frames * per_buffer), 0.0f);
            list.get()->mBuffers[b] = {
                per_buffer, static_cast<UInt32>(samples.size() * sizeof(float)), samples.data()};
        }
        return list;
    };
    auto input = make(Input(0).GetStreamFormat());
    auto output = make(Output(0).GetStreamFormat());
    AudioUnitRenderActionFlags flags = 0;
    warming_render_path_ = true;
    (void)ProcessBufferLists(flags, *input.get(), *output.get(), frames);
    warming_render_path_ = false;
}

OSStatus PulpAUEffect::Reset(AudioUnitScope inScope, AudioUnitElement inElement) {
    const auto result = AUMIDIEffectBase::Reset(inScope, inElement);
    block_timing_.mark_discontinuity();
    return result;
}

void PulpAUEffect::PreDestructor() {
    state_dirty_.stop();
    AUEffectBase::PreDestructor();
}

void PulpAUEffect::Cleanup()
{
    // Leave the host's borrowed workgroup before the processor releases the
    // threads that joined it.
    render_context_.clear_after_render_resources();
    if (processor_) {
        param_events_monitor_.report(*processor_);
        processor_->release();
    }
    AUEffectBase::Cleanup();
}

void PulpAUEffect::CreateExtendedElements()
{
    AUMIDIEffectBase::CreateExtendedElements();
    if (!has_sidechain_element_) return;

    SetNumberOfElements(kAudioUnitScope_Input, effect_input_element_count(descriptor_));
    auto& sidechain = Input(kSidechainInputElement);
    // SetName retains, so release the create reference once it is stored.
    if (CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, kSidechainElementName,
                                                     kCFStringEncodingUTF8)) {
        sidechain.SetName(name);
        CFRelease(name);
    }
    // Start from the main input's format (same rate and sample layout) at the
    // side-chain bus's declared width; a host may renegotiate it before
    // Initialize like any other element format.
    auto format = Input(0).GetStreamFormat();
    format.mChannelsPerFrame = sidechain_element_default_channels(descriptor_);
    sidechain.SetStreamFormat(format);
}

bool PulpAUEffect::ValidFormat(AudioUnitScope inScope, AudioUnitElement inElement,
                               const AudioStreamBasicDescription& inNewFormat)
{
    if (!AUMIDIEffectBase::ValidFormat(inScope, inElement, inNewFormat)) return false;
    if (inScope == kAudioUnitScope_Input && inElement == kSidechainInputElement) {
        return inNewFormat.mChannelsPerFrame >= 1 &&
               inNewFormat.mChannelsPerFrame <= boundary::kBoundaryMaxChannels;
    }
    return true;
}

OSStatus PulpAUEffect::ChangeStreamFormat(AudioUnitScope inScope, AudioUnitElement inElement,
                                          const AudioStreamBasicDescription& inPrevFormat,
                                          const AudioStreamBasicDescription& inNewFormat)
{
    const auto result =
        AUMIDIEffectBase::ChangeStreamFormat(inScope, inElement, inPrevFormat, inNewFormat);
    if (result != noErr) return result;

    // A rate change on the main bus carries over to an unconnected side-chain
    // element (a connected one takes its format from the connection).
    const bool main_bus = inElement == 0 &&
        (inScope == kAudioUnitScope_Input || inScope == kAudioUnitScope_Output);
    if (main_bus && has_sidechain_element_ &&
        inPrevFormat.mSampleRate != inNewFormat.mSampleRate &&
        Inputs().GetNumberOfElements() > kSidechainInputElement) {
        auto& sidechain = Input(kSidechainInputElement);
        if (!sidechain.HasConnection()) {
            auto format = sidechain.GetStreamFormat();
            if (format.mSampleRate != inNewFormat.mSampleRate) {
                format.mSampleRate = inNewFormat.mSampleRate;
                sidechain.SetStreamFormat(format);
                PropertyChanged(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                kSidechainInputElement);
            }
        }
    }
    return noErr;
}

OSStatus PulpAUEffect::Render(AudioUnitRenderActionFlags& ioActionFlags,
                              const AudioTimeStamp& inTimeStamp, UInt32 nFrames)
{
    // The observer completes a workgroup transition before it returns; this
    // idempotent guard makes every render verify the current publication
    // before any early exit, as the AUv3 render block does.
    render_context_.prepare_for_render();
    sidechain_pulled_ = nullptr;
    if (has_sidechain_element_ && HasInput(kSidechainInputElement)) {
        // The side chain's own silence/pre-render flags must not leak into the
        // main render's action flags, so pull it with a private flag word. A
        // failed pull (upstream error) leaves the side chain disconnected for
        // this block instead of failing the whole render.
        AudioUnitRenderActionFlags sidechain_flags = 0;
        auto& sidechain = Input(kSidechainInputElement);
        if (sidechain.PullInput(sidechain_flags, inTimeStamp, kSidechainInputElement,
                                nFrames) == noErr) {
            sidechain_pulled_ = &sidechain.GetBufferList();
        }
    }
    // Each Processor call inside this render (one per scheduled-parameter
    // slice) places itself against this time stamp. A render that reaches no
    // Processor call (the stock bypass, a missing or failed main input, or
    // any exit inside ProcessBufferLists) is a skipped block.
    render_time_ = inTimeStamp;
    has_render_time_ = true;
    const auto observed_before = block_timing_.observed_calls();
    const auto result = AUMIDIEffectBase::Render(ioActionFlags, inTimeStamp, nFrames);
    if (block_timing_.observed_calls() == observed_before)
        block_timing_.mark_skipped();
    has_render_time_ = false;
    sidechain_pulled_ = nullptr;
    return result;
}

OSStatus PulpAUEffect::HandleMIDIEvent(UInt8 inStatus, UInt8 inChannel,
                                       UInt8 inData1, UInt8 inData2,
                                       UInt32 inStartFrame)
{
    if (!IsInitialized())
        return kAudioUnitErr_Uninitialized;
    auto ev = decode_midi_event(static_cast<uint8_t>(inStatus),
                                static_cast<uint8_t>(inChannel),
                                static_cast<uint8_t>(inData1),
                                static_cast<uint8_t>(inData2));
    ev.sample_offset = static_cast<int32_t>(inStartFrame);
    midi_in_queue_.try_push(ev); // lock-free; dropped if full (flood backstop)
    return noErr;
}

OSStatus PulpAUEffect::HandleSysEx(const UInt8* inData, UInt32 inLength)
{
    if (!IsInitialized())
        return kAudioUnitErr_Uninitialized;
    if (!inData || inLength == 0) return noErr;
    // Lock-free, bounded copy. AU v2 SysEx carries no per-event sample offset at
    // this SDK layer; it is delivered at block start. A SysEx that does not fit
    // is refused whole, never cut short, and counted.
    SysexChunk chunk;
    if (inLength <= chunk.bytes.size()) {
        chunk.length = static_cast<uint16_t>(inLength);
        std::memcpy(chunk.bytes.data(), inData, chunk.length);
        if (sysex_in_queue_.try_push(chunk))
            return noErr;
    }
    refused_sysex_.fetch_add(1, std::memory_order_relaxed);
    return kAudio_ParamError;
}

OSStatus PulpAUEffect::ProcessBufferLists(AudioUnitRenderActionFlags& ioActionFlags,
                                          const AudioBufferList& inBuffer,
                                          AudioBufferList& outBuffer,
                                          UInt32 inFramesToProcess)
{
    // Every return below that does not reach Processor::process() marks this
    // call skipped. The Initialize() warm-up is not a host block.
    ScopedSkipMark skip_mark(block_timing_, !warming_render_path_);
    if (!processor_) {
        detail::zero_audio_buffer_list(&outBuffer);
        return noErr;
    }

    // Flush denormals to zero for the whole audio-callback body so quiet tails
    // in recursive filter/reverb/feedback state can't stall the host's audio
    // thread, then restore its prior FP mode on scope exit. See
    // docs/guides/dsp-threading.md "Numeric mode".
    pulp::signal::ScopedFlushDenormals flush_denormals;

    // Max-frames contract guard (generic — protects EVERY Pulp AU plugin). The
    // Processor and all its scratch buffers were sized in prepare() to
    // GetMaxFramesPerSlice(). A render larger than that would overflow them and
    // corrupt DSP state (silence until re-init). The canonical AU response is
    // to reject the render; well-behaved hosts never exceed the advertised max,
    // so this never fires in normal playback. This also satisfies auval's
    // "Bad Max Frames — Render should fail" contract test.
    if (inFramesToProcess > GetMaxFramesPerSlice()) {
        return kAudioUnitErr_TooManyFramesToProcess;
    }

    const auto& input_format = Input(0).GetStreamFormat();
    const auto& output_format = Output(0).GetStreamFormat();
    const bool input_noninterleaved =
        (input_format.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
    const bool output_noninterleaved =
        (output_format.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
    const UInt32 expected_input_buffers = input_noninterleaved
        ? input_format.mChannelsPerFrame : UInt32{1};
    const UInt32 expected_output_buffers = output_noninterleaved
        ? output_format.mChannelsPerFrame : UInt32{1};
    const UInt32 input_channels_per_buffer = input_noninterleaved
        ? UInt32{1} : input_format.mChannelsPerFrame;
    const UInt32 output_channels_per_buffer = output_noninterleaved
        ? UInt32{1} : output_format.mChannelsPerFrame;
    // Declaring zero input buffers is a host publishing an explicitly silent
    // block: a signal, not storage to validate. Any buffer the host does
    // declare is a declared active input, so both its shape and its backing
    // storage must be real — a null or undersized mData is a malformed render
    // and fails closed, exactly as the output side does.
    const bool input_silent = inBuffer.mNumberBuffers == 0;
    const bool valid_input =
        input_silent || (detail::audio_buffer_list_shape_matches(&inBuffer, expected_input_buffers,
                                                                 input_channels_per_buffer) &&
                         detail::audio_buffer_list_has_storage(&inBuffer, inFramesToProcess,
                                                               input_format.mBytesPerFrame));
    const bool valid_output = detail::audio_buffer_list_shape_matches(
                                  &outBuffer, expected_output_buffers,
                                  output_channels_per_buffer) &&
        detail::audio_buffer_list_has_storage(
            &outBuffer, inFramesToProcess, output_format.mBytesPerFrame);
    if (!valid_input || !valid_output) {
        detail::zero_audio_buffer_list(&outBuffer);
        ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
        if (warming_render_path_)
            return noErr;
        processor_->set_sidechain(nullptr);
        store_.reset_triggers_rt();
        return noErr;
    }

    // No host↔plugin parameter reconcile here any more. GetParameter/SetParameter
    // are overridden to read/write store_ directly (single source of truth), so
    // the host's parameter value IS the store value: host automation already
    // landed in the store via SetParameter, and process() reads it below. This
    // the render thread neither pulls, pushes, nor notifies host parameters,
    // which removes the snap-back and the gesture-release render stall the
    // per-block reconcile + on-thread host writes caused.

    UInt32 in_channels = inBuffer.mNumberBuffers;
    UInt32 out_channels = outBuffer.mNumberBuffers;
    const bool mono_effect_stereo_compat =
        descriptor_.default_input_channels() == 1 && descriptor_.default_output_channels() == 1 &&
        input_format.mChannelsPerFrame == 2 && output_format.mChannelsPerFrame == 2 &&
        input_noninterleaved && output_noninterleaved && in_channels == 2 && out_channels == 2;

    input_ptrs_.resize(in_channels);
    output_ptrs_.resize(out_channels);

    // in_channels is inBuffer.mNumberBuffers, and validation above proved every
    // declared buffer carries at least inFramesToProcess frames of storage, so
    // each pointer here is non-null by construction.
    for (UInt32 i = 0; i < in_channels; ++i) {
        input_ptrs_[i] = static_cast<const float*>(inBuffer.mBuffers[i].mData);
    }
    for (UInt32 i = 0; i < out_channels; ++i) {
        output_ptrs_[i] = static_cast<float*>(outBuffer.mBuffers[i].mData);
    }
    if (warming_render_path_) {
        // Also fault in the per-block MIDI buffer reset and the context build.
        // Both touch only adapter-owned state that every real render resets
        // first; the inbound MIDI/SysEx queues are not drained, no host
        // callback runs, and the Processor is not called.
        midi_in_.clear();
        midi_in_.clear_sysex();
        midi_out_.clear();
        midi_out_.clear_sysex();
        midi_in_.sort();
        const ProcessContext warm_ctx = make_render_process_context(
            GetSampleRate(), static_cast<int>(inFramesToProcess), offline_render_.offline());
        (void)warm_ctx;
        return noErr;
    }

    // When the Bypass param is engaged, copy main input to main output
    // (null-guarded), zero any output channel without a matching input, and
    // skip the Processor. The value was pulled into the store from
    // GetParameter() above.
    if (bypass_param_id_ != 0 && store_.get_value(bypass_param_id_) >= 0.5f) {
        // Copy main input → main output, latency-compensated through the shared
        // dry-delay line so the bypassed dry signal stays aligned with the
        // host's PDC on the wet path (channels beyond the boundary ceiling fall
        // back to an undelayed copy uniformly). Zero any output channel with no
        // matching input.
        boundary::render_bypass_passthrough(
            bypass_, output_ptrs_.data(), static_cast<int>(out_channels),
            input_ptrs_.data(), static_cast<int>(in_channels),
            static_cast<std::uint32_t>(inFramesToProcess));
        // Drain and discard any MIDI queued by HandleMIDIEvent/HandleSysEx
        // while bypassed. Otherwise the queue grows for the whole bypass
        // window and floods the processor with stale notes/CCs the instant
        // bypass turns off. A bypassed plugin is a wire, so inbound MIDI is
        // dropped with the block.
        while (midi_in_queue_.try_pop()) {}
        while (sysex_in_queue_.try_pop()) {}
        // Trigger reset is a single-exit invariant: settle Reset/trigger params
        // even on the bypass short-circuit, so a panic/reset raised while
        // bypassed clears this block instead of firing on the next active one.
        // GetParameter reads the store directly, so the host sees it settled.
        store_.reset_triggers_rt();
        return noErr;
    }

    const UInt32 processor_in_channels = mono_effect_stereo_compat ? 1 : in_channels;
    const UInt32 processor_out_channels = mono_effect_stereo_compat ? 1 : out_channels;
    if (mono_effect_stereo_compat) {
        // The strict mono Processor owns only channel zero. Never leave the
        // host's surplus output channel stale when the adapter accepts the
        // stereo compatibility shape.
        std::memset(output_ptrs_[1], 0,
                    sizeof(float) * static_cast<std::size_t>(inFramesToProcess));
    }
    audio::BufferView<const float> input_view(input_ptrs_.data(), processor_in_channels,
                                              inFramesToProcess);
    audio::BufferView<float> output_view(output_ptrs_.data(), processor_out_channels,
                                         inFramesToProcess);

    // Reuse the member MIDI buffers (pre-reserved + capacity-limited in
    // Initialize); reset them rather than constructing new ones each block.
    // clear() empties the event list; clear_sysex() recycles the pooled sysex
    // payloads so last block's sysex does not leak into this one.
    midi::MidiBuffer& midi_in = midi_in_;
    midi::MidiBuffer& midi_out = midi_out_;
    midi_in.clear();
    midi_in.clear_sysex();
    midi_out.clear();
    midi_out.clear_sysex();
    // Drain the lock-free MIDI queues filled by HandleMIDIEvent / HandleSysEx.
    // Wait-free on the audio thread — no mutex. aumf-typed effects receive MIDI
    // here; aufx-typed effects simply find the queues empty. add_sysex_copy
    // (not add_sysex(vector)) copies into the buffer's pre-reserved realtime
    // payload pool instead of allocating a fresh heap vector per message.
    skipped_releases_.hand_over(midi_in);
    while (auto ev = midi_in_queue_.try_pop())
        midi_in.add(*ev);
    while (auto sx = sysex_in_queue_.try_pop())
        midi_in.add_sysex_copy(sx->bytes.data(), sx->length,
                               /*sample_offset=*/0);
    midi_in.sort();

    ProcessContext ctx = make_render_process_context(
        GetSampleRate(), static_cast<int>(inFramesToProcess),
        offline_render_.offline());

    apply_host_callbacks_to_process_context(ctx, *this, playhead_prev_, bar_start_check_,
                                            slice_frame_offset_);
    block_timing_.publish(ctx, has_render_time_ ? &render_time_ : nullptr, slice_frame_offset_);

    // A normal AU render has no scheduled events, while ProcessScheduledSlice
    // prepares a slice-relative queue above. Set it either way so a Processor
    // always sees a non-null queue. Only the process call is wrapped in
    // ScopedNoAlloc. The MIDI drain above no longer allocates (the buffers are
    // member buffers reset with clear()/clear_sysex(), and SysEx is copied into
    // the pre-reserved payload pool). The input_ptrs_/output_ptrs_ resize() in
    // the preamble is a no-op realloc in steady state — Initialize() reserves
    // both vectors to the channel count — so the only path that could still
    // allocate is a host that grows the buffer count beyond the configured
    // channels, which the AU non-interleaved float model does not do.
    if (!scheduled_slice_active_) param_events_.clear();
    processor_->set_param_events(&param_events_);

    // Input bus views: the main input (index 0), plus — when the descriptor
    // declares a sidechain input bus — a Sidechain view (index 1). The side
    // chain is active only when Render() pulled input element 1 this block (the
    // host connected it or installed a render callback on it) and the pulled
    // buffers are well-formed; otherwise it stays inactive and
    // Processor::sidechain_input() returns nullptr, matching the VST3, CLAP and
    // AU v3 adapters. During a scheduled-parameter slice the side-chain
    // pointers advance by the slice offset, in step with the main buffers. For
    // the common single-input effect this is exactly one Main view. Bus names
    // come from the cached descriptor (build_input_bus_infos), which owns the
    // strings.
    std::array<ProcessBusBufferInfo, 2> in_infos{};
    const std::size_t n_in =
        build_input_bus_infos(descriptor_, in_infos.data(), in_infos.size());
    in_infos[0].declared_channels = static_cast<int>(processor_in_channels);
    in_infos[0].active = input_view.num_channels() > 0;
    UInt32 sidechain_channels = 0;
    if (sidechain_pulled_ != nullptr) {
        sidechain_channels = resolve_sidechain_channels(
            sidechain_pulled_,
            Input(kSidechainInputElement).GetStreamFormat().mChannelsPerFrame,
            slice_frame_offset_, inFramesToProcess, sidechain_ptrs_.data(),
            sidechain_ptrs_.size());
    }
    audio::BufferView<const float> sidechain_view(
        sidechain_ptrs_.data(), sidechain_channels, inFramesToProcess);
    std::array<ProcessBusBufferView<const float>, 2> input_buses{};
    input_buses[0] = {.info = in_infos[0], .buffer = input_view};
    if (n_in > 1) {
        if (sidechain_channels > 0) {
            in_infos[1].declared_channels = static_cast<int>(sidechain_channels);
            in_infos[1].active = true;
            input_buses[1] = {.info = in_infos[1], .buffer = sidechain_view};
        } else {
            input_buses[1] = {.info = in_infos[1],
                              .buffer = audio::BufferView<const float>{}};
        }
    }

    std::array<ProcessBusBufferView<float>, 1> output_buses{{
        {
            .info =
                {
                    .name = descriptor_.output_buses.empty()
                                ? std::string_view{"Audio Out"}
                                : std::string_view{descriptor_.output_buses[0].name},
                    .index = 0,
                    .direction = BusDirection::Output,
                    .role = BusRole::Main,
                    .declared_channels = static_cast<int>(processor_out_channels),
                    .optional = false,
                    .active = output_view.num_channels() > 0,
                },
            .buffer = output_view,
        },
    }};
    ProcessBuffers process_buffers{
        ProcessBusBufferSet<const float>{std::span(input_buses.data(), n_in)},
        ProcessBusBufferSet<float>{std::span(output_buses)},
    };
    // Prove no class-info restore is installing underneath this block. Hosts
    // set class info on the main thread while the unit is rendering, and
    // Processor::deserialize_plugin_state() is documented as running with the
    // audio thread stopped. On contention pass the input through rather than
    // read plugin state a restore is halfway through rewriting.
    auto render_lock = state_restore_gate_.lock_for_render();
    if (!render_lock) {
        skipped_releases_.keep(midi_in);
        passthrough_block(output_view, input_view);
        return noErr;
    }
    state_keeper_.rendering();
    {
        pulp::runtime::ScopedNoAlloc no_alloc_guard;
        if (panic_state_)
            service_panic(*processor_, *panic_state_, midi_out);
        processor_->process(process_buffers, midi_in, midi_out, ctx);
        if (panic_state_)
            panic_state_->observe_midi_out(midi_out);
    }
    skip_mark.observed();

    // The host ORs kAudioUnitRenderAction_OutputIsSilence into ioActionFlags via
    // AUInputElement::PullInput whenever it renders silence upstream, and
    // AUEffectBase::Render never clears it afterwards. Overriding
    // ProcessBufferLists bypasses the stock implementation, which is the only
    // place the base class would have cleared the bit on behalf of a kernel that
    // produced output. A Processor may synthesize output from silence — a
    // generator, an oscillator, a DC/control-voltage source, a reverb tail — and
    // the adapter cannot know whether this one did, so the flag must not survive
    // an active render. Leaving it set hands the host a full buffer labeled
    // silent, and a host that honours the label substitutes digital silence.
    //
    // The bypass path above returns early and deliberately leaves the flag
    // alone: there the plugin really is a wire, so upstream silence is still
    // silence downstream.
    ioActionFlags &= ~kAudioUnitRenderAction_OutputIsSilence;

    // Return trigger / momentary params (panic, reset, tap) to their default
    // now that the Processor has observed this block. GetParameter reads the
    // store directly, so the host sees the control settle back automatically.
    store_.reset_triggers_rt();

    // Deliver any MIDI the Processor emitted this block to the host via the
    // installed kAudioUnitProperty_MIDIOutputCallback. Outside the ScopedNoAlloc
    // scope above because the callback is host code we don't control; the packet
    // list itself is built into pre-reserved storage (no allocation). The
    // (callback, userData) pair is read via a single atomic acquire-load so a
    // concurrent SetProperty on the main thread can never hand us a torn pair.
    // When no callback is installed (host hasn't wired the MIDI output, or this
    // is a plain audio effect), this is a cheap no-op. Packet timestamps are
    // sample offsets within the block, clamped to it; the host callback receives
    // the current render time as its base, the documented contract.
    const auto* midi_cb = midi_output_callback_.load();
    if (midi_cb != nullptr && midi_cb->callback != nullptr &&
        (midi_out.size() > 0 || midi_out.sysex_size() > 0)) {
        const MIDIPacketList* list =
            midi_out_packet_builder_.build(midi_out, inFramesToProcess);
        if (list != nullptr) {
            midi_cb->callback(midi_cb->user_data,
                              &CurrentRenderTime(),
                              /*midiOutNum=*/0,
                              list);
        }
    }

    // No plugin→host parameter diff/push here. Because GetParameter reads the
    // store directly, any value the Processor wrote during process() is already
    // what the host will read — no Globals copy to update. (Live host-recording
    // of *processor-driven* parameter modulation, which needs an explicit change
    // notification, would be done from a main-thread pump, never a render-thread
    // notify; no current plugin drives parameters from process().)

    // Push latency / tail change notifications the processor flagged during
    // process(). AU v2 hosts watch kAudioUnitProperty_Latency and
    // kAudioUnitProperty_TailTime via PropertyListeners; PropertyChanged is
    // the canonical SDK call that wakes them. Safe to call from the render
    // callback because the AU SDK marshals through the host's listener queue.
    if (processor_->consume_latency_changed_flag()) {
        PropertyChanged(kAudioUnitProperty_Latency,
                        kAudioUnitScope_Global, 0);
    }
    if (processor_->consume_tail_changed_flag()) {
        PropertyChanged(kAudioUnitProperty_TailTime,
                        kAudioUnitScope_Global, 0);
    }

    return noErr;
}

// ── Factory presets ──────────────────────────────────────────────────────

OSStatus PulpAUEffect::GetPresets(CFArrayRef* outData) const {
    return factory_presets_.copy_presets(outData);
}

void PulpAUEffect::set_programs(std::vector<std::string> names,
                                FactoryPresetTable::ProgramSelect on_select) {
    factory_presets_.set_programs(std::move(names), std::move(on_select));
    // Rebuilding renumbers the table, so the record a host may already hold as
    // the present preset can name a slot that no longer exists. Re-point it:
    // at the first declared program, or back to the untitled state when none
    // are declared.
    const AUPreset* first = factory_presets_.preset_at(0);
    if (first != nullptr && factory_presets_.program_count() > 0) {
        SetAFactoryPresetAsCurrent(*first);
    } else {
        AUPreset untitled{-1, CFSTR("Untitled")};
        NewCustomPresetSet(untitled);
    }
}

OSStatus PulpAUEffect::NewFactoryPresetSet(const AUPreset& inNewFactoryPreset) {
    if (inNewFactoryPreset.presetNumber < 0)
        return kAudioUnitErr_InvalidPropertyValue;

    const auto index = static_cast<std::size_t>(inNewFactoryPreset.presetNumber);
    const AUPreset* canonical = factory_presets_.preset_at(index);
    if (canonical == nullptr)
        return kAudioUnitErr_InvalidPropertyValue;

    // Load first: the base class only records the selection, so without this
    // the host relabels its menu and the plug-in keeps its old parameters.
    // The store's host bridge notifies the host of every value that moved.
    if (!factory_presets_.load(index))
        return kAudioUnitErr_InvalidPropertyValue;

    // A select callback may have redeclared programs, which frees the records
    // `canonical` pointed at. Look the entry up again before using it.
    canonical = factory_presets_.preset_at(index);
    if (canonical == nullptr)
        return kAudioUnitErr_InvalidPropertyValue;

    // Make OUR record current rather than the host's copy. The host may pass a
    // name that never came from this table, and SetAFactoryPresetAsCurrent
    // retains whatever string it is handed.
    SetAFactoryPresetAsCurrent(*canonical);
    return noErr;
}

OSStatus PulpAUEffect::SaveState(CFPropertyListRef* outData)
{
    auto result = AUEffectBase::SaveState(outData);
    if (result != noErr) return result;
    if (!processor_) return kAudioUnitErr_Uninitialized;
    return save_pulp_state(store_, *processor_, state_keeper_, outData);
}

OSStatus PulpAUEffect::RestoreState(CFPropertyListRef plist)
{
    // Saved parameter data must fit its declared counts.
    if (const auto fits = check_saved_parameter_data(plist, store_, processor_.get(),
                                                     state_restore_gate_, state_keeper_);
        fits != noErr)
        return fits;

    // Asked first: the base class already writes to the instance.
    std::optional<plugin_state_io::StateKeeper::Loading> loading;
    if (processor_)
        loading.emplace(state_keeper_, store_, *processor_);
    auto result = AUEffectBase::RestoreState(plist);
    if (result != noErr) return result;
    if (!processor_) return kAudioUnitErr_Uninitialized;
    result = restore_pulp_state(store_, *processor_, state_restore_gate_, state_keeper_, *loading,
                                plist);
    if (result != noErr) return result;

    // Mirror the restored values into the AU's own parameter storage so a host
    // query that falls through our GetParameter override still reads the
    // preset rather than construction defaults.
    for (const auto& param : store_.all_params()) {
        Globals()->SetParameter(static_cast<AudioUnitParameterID>(param.id),
                                store_.get_value(param.id));
    }
    return noErr;
}

bool PulpAUEffect::SupportsTail()
{
    return true;
}

Float64 PulpAUEffect::GetTailTime()
{
    if (!processor_) return 0.0;
    const auto tail = processor_->descriptor().tail_samples;
    if (tail <= 0) return tail_samples_to_seconds(tail, 0.0);
    return tail_samples_to_seconds(tail, GetSampleRate());
}

Float64 PulpAUEffect::GetLatency()
{
    if (!processor_) return 0.0;
    // Route the non-negative latency clamp through host-quirk policy so
    // disabling host quirks reports raw latency too.
    int latency = reported_latency_samples(processor_->latency_samples(), host_quirks_);
    return GetSampleRate() > 0 ? static_cast<Float64>(latency) / GetSampleRate() : 0.0;
}

} // namespace pulp::format::au
