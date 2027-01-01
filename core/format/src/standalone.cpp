#include <pulp/format/standalone.hpp>
#include <pulp/format/standalone_panel.hpp>
#include <pulp/format/audio_workgroup_client.hpp>
#include <pulp/format/app_updates.hpp>
#include <pulp/format/detail/standalone_environment.hpp>
#include <pulp/format/detail/standalone_persistence.hpp>
#include <pulp/format/detail/standalone_contract_editor.hpp>
#include <pulp/format/detail/standalone_updater.hpp>
#include <pulp/format/detail/standalone_test_hooks.hpp>
#include <pulp/format/detail/standalone_audio_midi_settings.hpp>
#include <pulp/format/detail/standalone_settings_window.hpp>
#include <pulp/format/detail/standalone_key_driver.hpp>
#include <pulp/format/detail/standalone_key_sequence.hpp>
#include <pulp/format/detail/null_audio_device.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/runtime/base64.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>
#include <pulp/state/properties_file.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

// The root component gate defines PULP_ENABLE_INSPECTOR for this standalone
// authoring target and links the visual overlay here, never through
// pulp-format. PULP_HAS_INSPECT records that the desktop GPU overlay target
#if !defined(PULP_ENABLE_INSPECTOR)
#define PULP_ENABLE_INSPECTOR 1
#endif
#if PULP_ENABLE_AUDIO_PROBES
#include <pulp/audio/audio_probe_json.hpp>
#include <pulp/format/detail/standalone_audio_capture_rolling_wav.hpp>
#include <pulp/format/detail/standalone_audio_capture_wav.hpp>
#include <pulp/format/detail/standalone_audio_probe_json.hpp>
#include <pulp/format/detail/standalone_audio_scope_json.hpp>
#endif
#include <pulp/format/preset_program_router.hpp>
#include <pulp/platform/special_dir.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/state/preset_library.hpp>
#include <pulp/state/preset_manager.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>
#include <pulp/runtime/system.hpp>
#include <pulp/runtime/trace_session.hpp>

namespace pulp::format {

detail::StandaloneTestInputResult detail::StandaloneTestInputHost::inject_note(
    StandaloneTestMidiNote note) {
    if (note.channel == 0 || note.channel > active_notes_.size() ||
        note.note >= active_notes_.front().size() || note.velocity > 127) {
        return StandaloneTestInputResult::InvalidArgument;
    }
    const QueuedNote queued{
        .note = note,
        .generation = midi_generation_.load(std::memory_order_acquire),
    };
    return midi_queue_.try_push(queued)
        ? StandaloneTestInputResult::Applied
        : StandaloneTestInputResult::QueueFull;
}

detail::StandaloneTestInputResult detail::StandaloneTestInputHost::update_transport(
    const StandaloneTestTransportUpdate& update) {
    if (!update.playing && !update.position_samples && !update.tempo_bpm)
        return StandaloneTestInputResult::InvalidArgument;
    if (update.position_samples && *update.position_samples < 0)
        return StandaloneTestInputResult::InvalidArgument;
    if (update.tempo_bpm &&
        (!std::isfinite(*update.tempo_bpm) ||
         *update.tempo_bpm < kMinimumTempoBpm ||
         *update.tempo_bpm > kMaximumTempoBpm)) {
        return StandaloneTestInputResult::InvalidArgument;
    }

    std::lock_guard lock(control_transport_mutex_);
    if (!transport_before_control_) {
        const auto observed = observed_transport_.read();
        transport_before_control_ = TransportCommand{
            .playing = observed.playing,
            .tempo_bpm = observed.tempo_bpm,
            .position_samples = observed.position_samples,
            .position_revision = control_transport_.position_revision,
        };
    }
    if (update.playing)
        control_transport_.playing = *update.playing;
    if (update.tempo_bpm)
        control_transport_.tempo_bpm = *update.tempo_bpm;
    if (update.position_samples) {
        control_transport_.position_samples = *update.position_samples;
        ++control_transport_.position_revision;
    }
    transport_commands_.write(control_transport_);
    return StandaloneTestInputResult::Applied;
}

void detail::StandaloneTestInputHost::release_test_input() noexcept {
    midi_generation_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard lock(control_transport_mutex_);
    if (transport_before_control_) {
        auto restored = *transport_before_control_;
        restored.position_revision = control_transport_.position_revision + 1;
        control_transport_ = restored;
        transport_before_control_.reset();
        transport_commands_.write(control_transport_);
    }
}

void detail::StandaloneTestInputHost::set_playing(bool playing) noexcept {
    std::lock_guard lock(control_transport_mutex_);
    control_transport_.playing = playing;
    if (transport_before_control_)
        transport_before_control_->playing = playing;
    transport_commands_.write(control_transport_);
}

bool detail::StandaloneTestInputHost::commanded_playing() const noexcept {
    std::lock_guard lock(control_transport_mutex_);
    return control_transport_.playing;
}

detail::StandaloneTestTransportState
detail::StandaloneTestInputHost::transport_snapshot() const noexcept {
    return observed_transport_.read();
}

std::uint64_t
detail::StandaloneTestInputHost::midi_overflow_count() const noexcept {
    return midi_queue_.overflow_count();
}

void detail::StandaloneTestInputHost::prepare(bool playing,
                                               double tempo_bpm) noexcept {
    std::lock_guard lock(control_transport_mutex_);
    while (midi_queue_.try_pop()) {}
    midi_queue_.reset_overflow_count();
    const auto generation =
        midi_generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
    audio_midi_generation_ = generation;
    active_notes_ = {};
    note_release_pending_ = false;

    const auto previous = observed_transport_.read();
    control_transport_.playing = playing;
    control_transport_.tempo_bpm = tempo_bpm;
    control_transport_.position_samples =
        prepared_ ? previous.position_samples : 0;
    ++control_transport_.position_revision;
    transport_commands_.write(control_transport_);
    audio_transport_ = {
        .playing = playing,
        .tempo_bpm = tempo_bpm,
        .position_samples = control_transport_.position_samples,
    };
    audio_position_revision_ = control_transport_.position_revision;
    observed_transport_.write(audio_transport_);
    transport_before_control_.reset();
    prepared_ = true;
}

bool detail::StandaloneTestInputHost::release_active_notes(
    midi::MidiBuffer& out, int sample_offset) noexcept {
    bool all_released = true;
    for (std::size_t channel = 0; channel < active_notes_.size(); ++channel) {
        for (std::size_t note = 0; note < active_notes_[channel].size(); ++note) {
            if (!active_notes_[channel][note])
                continue;
            auto event = midi::MidiEvent::note_off(
                static_cast<std::uint8_t>(channel),
                static_cast<std::uint8_t>(note));
            event.sample_offset = sample_offset;
            if (out.add(event))
                active_notes_[channel][note] = false;
            else
                all_released = false;
        }
    }
    return all_released;
}

std::size_t detail::StandaloneTestInputHost::drain_midi_into(
    midi::MidiBuffer& out, int block_size_samples) noexcept {
    const int release_offset = std::max(0, block_size_samples - 1);
    auto generation = midi_generation_.load(std::memory_order_acquire);
    if (generation != audio_midi_generation_) {
        audio_midi_generation_ = generation;
        note_release_pending_ = true;
    }
    if (note_release_pending_) {
        note_release_pending_ =
            !release_active_notes(out, /*sample_offset=*/0);
        if (note_release_pending_)
            return 0;
    }

    std::size_t drained = 0;
    while (auto queued = midi_queue_.try_pop()) {
        generation = midi_generation_.load(std::memory_order_acquire);
        if (generation != audio_midi_generation_) {
            audio_midi_generation_ = generation;
            note_release_pending_ = true;
        }
        if (note_release_pending_) {
            note_release_pending_ =
                !release_active_notes(out, release_offset);
            if (note_release_pending_)
                return drained;
        }
        if (queued->generation != audio_midi_generation_) {
            // A controlled client releases its short-lived lease immediately
            // after Test.injectMidi returns. If audio has not consumed that
            // accepted note-on yet, preserve the truthful delivery contract as
            // a bounded one-block pulse instead of silently discarding it.
            // Stale note-offs are safe to drop because generation release
            // already emitted note-offs for every note that reached DSP.
            const auto& stale = queued->note;
            if (stale.kind != StandaloneTestMidiKind::NoteOn ||
                stale.velocity == 0) {
                continue;
            }
            const auto channel =
                static_cast<std::uint8_t>(stale.channel - 1);
            auto note_on = midi::MidiEvent::note_on(
                channel, stale.note, stale.velocity);
            if (!out.add(note_on))
                continue;
            ++drained;
            active_notes_[channel][stale.note] = true;
            auto note_off = midi::MidiEvent::note_off(channel, stale.note);
            note_off.sample_offset = release_offset;
            if (out.add(note_off))
                active_notes_[channel][stale.note] = false;
            continue;
        }

        const auto& note = queued->note;
        const auto channel = static_cast<std::uint8_t>(note.channel - 1);
        auto event = note.kind == StandaloneTestMidiKind::NoteOn
            ? midi::MidiEvent::note_on(channel, note.note, note.velocity)
            : midi::MidiEvent::note_off(channel, note.note, note.velocity);
        if (!out.add(event))
            continue;
        ++drained;
        active_notes_[channel][note.note] =
            note.kind == StandaloneTestMidiKind::NoteOn && note.velocity != 0;
    }

    generation = midi_generation_.load(std::memory_order_acquire);
    if (generation != audio_midi_generation_) {
        audio_midi_generation_ = generation;
        note_release_pending_ = true;
    }
    if (note_release_pending_)
        note_release_pending_ = !release_active_notes(out, release_offset);
    return drained;
}

detail::StandaloneTestTransportState
detail::StandaloneTestInputHost::begin_audio_block() noexcept {
    const auto command = transport_commands_.read();
    audio_transport_.playing = command.playing;
    audio_transport_.tempo_bpm = command.tempo_bpm;
    if (command.position_revision != audio_position_revision_) {
        audio_transport_.position_samples = command.position_samples;
        audio_position_revision_ = command.position_revision;
    }
    return audio_transport_;
}

void detail::StandaloneTestInputHost::end_audio_block(
    int block_size_samples) noexcept {
    if (audio_transport_.playing && block_size_samples > 0) {
        const auto frames = static_cast<std::int64_t>(block_size_samples);
        audio_transport_.position_samples =
            audio_transport_.position_samples >
                    std::numeric_limits<std::int64_t>::max() - frames
                ? std::numeric_limits<std::int64_t>::max()
                : audio_transport_.position_samples + frames;
    }
    observed_transport_.write(audio_transport_);
}

namespace {

bool rate_matches(double a, double b) {
    return std::abs(a - b) < 1.0;
}

void constrain_audio_config(StandaloneConfig& config) {
    if (!config.allowed_sample_rates.empty()) {
        const auto it = std::find_if(config.allowed_sample_rates.begin(),
                                     config.allowed_sample_rates.end(),
                                     [&](double allowed) {
                                         return rate_matches(config.sample_rate, allowed);
                                     });
        if (it == config.allowed_sample_rates.end())
            config.sample_rate = config.allowed_sample_rates.front();
    }

    if (!config.allowed_buffer_sizes.empty()) {
        const auto it = std::find(config.allowed_buffer_sizes.begin(),
                                  config.allowed_buffer_sizes.end(),
                                  config.buffer_size);
        if (it == config.allowed_buffer_sizes.end())
            config.buffer_size = config.allowed_buffer_sizes.front();
    }
}

}  // namespace

StandaloneApp::StandaloneApp(ProcessorFactory factory)
    : factory_(factory)
{
    attach_view_layer();
}

StandaloneApp::~StandaloneApp() {
    // The update service belongs to the app run that installed it.
    set_app_update_service(nullptr);
    stop();
}

void StandaloneApp::prepare_render_state() {
    // The device's nominal buffer_size is NOT the largest block the audio
    // callback can deliver. When the hardware runs at a different sample rate
    // than the app, CoreAudio (and other backends) insert a resampler that
    // pulls the render callback in variable, larger-than-nominal blocks — up to
    // the host's MaximumFramesPerSlice (4096 by default on macOS). Size the
    // processor and every scratch buffer to this MAX, not the nominal buffer,
    // so an oversized pull can never trip Processor::process()'s
    // `num_samples <= max_block` assert or overflow a pre-allocated buffer.
    // (Diagnosed from a standalone SIGABRT in RealtimePitchTimeProcessor::process
    // when the output device's rate differed from the app's configured rate.)
    constexpr int kMaxCallbackBlockFloor = 4096;
    max_callback_block_ = std::max(config_.buffer_size, kMaxCallbackBlockFloor);

    // Prepare processor
    PrepareContext prep;
    prep.sample_rate = config_.sample_rate;
    prep.max_buffer_size = max_callback_block_;
    prep.input_channels = config_.input_channels;
    prep.output_channels = config_.output_channels;
    processor_->prepare(prep);

    // The standalone host has no MIDI output device path, so a panic resets
    // the plug-in's voices only. Attached here (not at creation) because this
    // is the one place every launch path and test passes through before audio.
    panic_state_ = processor_->panic_state();
    panic_state_->attach(false);

    while (hardware_midi_queue_.try_pop()) {}
    hardware_midi_queue_.reset_overflow_count();
    midi_in_.reserve(detail::kStandaloneMidiBufferEventCapacity);
    midi_out_.reserve(detail::kStandaloneMidiBufferEventCapacity);
    midi_in_.set_realtime_capacity_limit(true);
    midi_out_.set_realtime_capacity_limit(true);
    test_input_host_.prepare(config_.transport_playing, config_.tempo_bpm);

    // Pre-allocate test signal buffer and pointer arrays (no audio-thread allocation)
    test_signal_.set_sample_rate(config_.sample_rate);
    int test_ch = std::max(config_.input_channels, config_.output_channels);
    if (test_ch < 2) test_ch = 2;
    test_buffer_.resize(static_cast<size_t>(test_ch), static_cast<size_t>(max_callback_block_));
    test_ptrs_.resize(static_cast<size_t>(test_ch));
    for (int c = 0; c < test_ch; ++c)
        test_ptrs_[static_cast<size_t>(c)] = test_buffer_.view().channel_ptr(static_cast<size_t>(c));
    meter_ptrs_.resize(static_cast<size_t>(std::max(test_ch, config_.input_channels)));
    direct_output_ptrs_.resize(static_cast<size_t>(std::max(config_.output_channels, 2)));
    output_meter_ptrs_.resize(static_cast<size_t>(std::max(config_.output_channels, 2)));

    // Pre-allocate silence buffer for when no input device is available
    int silence_ch = std::max(config_.output_channels, 2);
    silence_buffer_.resize(static_cast<size_t>(silence_ch), static_cast<size_t>(max_callback_block_));
    silence_ptrs_.resize(static_cast<size_t>(silence_ch));
    for (int c = 0; c < silence_ch; ++c)
        silence_ptrs_[static_cast<size_t>(c)] = silence_buffer_.view().channel_ptr(static_cast<size_t>(c));

#if PULP_ENABLE_AUDIO_PROBES
    // Prepare the realtime output-boundary probe BEFORE the audio callback
    // starts. This is the only place it allocates. Probe-enabled standalone
    // builds keep a small last-N multichannel ring so the developer Audio
    // Inspector can paint a live waveform (channel 0 drives the Signal trace)
    // whether it was opened from PULP_AUDIO_INSPECTOR at launch or toggled
    // later by command. The ring is sized to the panel's display capacity so
    // one UI tick fills the trace.
    audio::AudioProbe::CaptureConfig probe_capture;
    constexpr int kMaxScopeWindowSamples = 16384;
    const int scope_capture_frames = config_.audio_scope_json_path.empty()
        ? 0
        : std::clamp(config_.audio_scope_window_samples, 1, kMaxScopeWindowSamples);
    // capture-to-WAV shares the one probe ring; size it to whichever consumer
    // (inspector display / scope / capture-wav) needs the most. A 0 capture-wav
    // frame request means "as much as the ring holds" → the cap.
    if (!config_.audio_capture_wav_path.empty()
        && config_.audio_capture_wav_frames > detail::kMaxCaptureWindowSamples) {
        runtime::log_info(
            "Standalone: --audio-capture-frames {} exceeds the {}-sample cap; clamping",
            config_.audio_capture_wav_frames, detail::kMaxCaptureWindowSamples);
    }
    const int capture_wav_frames = config_.audio_capture_wav_path.empty()
        ? 0
        : (config_.audio_capture_wav_frames > 0
               ? std::clamp(config_.audio_capture_wav_frames, 1,
                            detail::kMaxCaptureWindowSamples)
               : detail::kMaxCaptureWindowSamples);
    probe_capture.capture_frames =
        std::max({view_waveform_capacity(), scope_capture_frames, capture_wav_frames});
    output_probe_.prepare(config_.output_channels, max_callback_block_,
                          config_.sample_rate,
                          audio::AudioProbeStage::kStandaloneOutputBoundary,
                          probe_capture);
    output_probe_ptrs_.assign(static_cast<size_t>(std::max(config_.output_channels, 0)),
                              nullptr);

    // Rolling last-N capture is independent of the probe FIFO above: its own
    // float-storage ring, fed from the same audio-thread output tap. Sized to the
    // requested window (0 = the shared capture cap). Gated so the audio thread
    // does zero extra work when --audio-capture-rolling is off.
    rolling_capture_active_ = !config_.audio_capture_rolling_path.empty();
    if (rolling_capture_active_) {
        const int rolling_frames = config_.audio_capture_rolling_frames > 0
            ? std::clamp(config_.audio_capture_rolling_frames, 1,
                         detail::kMaxCaptureWindowSamples)
            : detail::kMaxCaptureWindowSamples;
        if (config_.audio_capture_rolling_frames > detail::kMaxCaptureWindowSamples) {
            runtime::log_info(
                "Standalone: --audio-capture-rolling-frames {} exceeds the {}-sample cap; clamping",
                config_.audio_capture_rolling_frames, detail::kMaxCaptureWindowSamples);
        }
        audio::RollingAudioCaptureBufferConfig rolling_config;
        rolling_config.num_channels =
            static_cast<std::uint32_t>(std::max(config_.output_channels, 0));
        rolling_config.max_frames = static_cast<std::uint64_t>(rolling_frames);
        rolling_capture_active_ = rolling_capture_.prepare(rolling_config);
    }
#endif
}

void StandaloneApp::render_audio_block(
    const audio::BufferView<const float>& input,
    audio::BufferView<float>& output,
    const audio::CallbackContext& ctx) {
        const auto transport = test_input_host_.begin_audio_block();
        // Hard guard: the processor and all scratch buffers were prepared for at
        // most `max_callback_block_` frames (see start()). A block beyond that —
        // which would indicate a backend not honoring MaximumFramesPerSlice —
        // must never reach process(), or it trips the `num_samples <= max_block`
        // assert / overflows the buffers. Emit silence and warn once rather than
        // crash the audio device on a real user's machine.
        if (ctx.buffer_size > max_callback_block_) {
            for (size_t c = 0; c < output.num_channels(); ++c) {
                float* dst = output.channel_ptr(c);
                std::fill(dst, dst + output.num_samples(), 0.0f);
            }
            static bool warned = false;
            if (!warned) {
                warned = true;
                runtime::log_error(
                    "Standalone: audio block {} exceeds prepared max {} — "
                    "emitting silence (report this device)",
                    ctx.buffer_size, max_callback_block_);
            }
            // Keep the transport clock monotonic across the dropped block.
            // The normal path advances by ctx.buffer_size after process();
            // skipping it here would lag transport position (and the MIDI
            // timeline derived from it) by exactly the silenced frames.
            test_input_host_.end_audio_block(ctx.buffer_size);
            return;
        }

        // Collect hardware MIDI through the lock-free input queue. UI /
        // virtual-keyboard / scripting MIDI is delivered separately via
        // `ui_midi_collector_`, which is also lock-free and sample-accurate
        // within the current block.
        midi::MidiBuffer& midi_in = midi_in_;
        midi::MidiBuffer& midi_out = midi_out_;
        midi_in.clear();
        midi_in.clear_sysex();
        midi_out.clear();
        midi_out.clear_sysex();
        test_input_host_.drain_midi_into(midi_in, ctx.buffer_size);
        detail::drain_standalone_midi_input(hardware_midi_queue_, midi_in);

        // Drain UI-thread MIDI into this block at the correct sample offsets.
        // The standalone host treats its own audio clock as the master
        // timeline: block_start_seconds is
        // `transport_position_samples / sample_rate`.
        const int64_t block_start_samples = transport.position_samples;
        const double block_start_seconds =
            ctx.sample_rate > 0.0
                ? static_cast<double>(block_start_samples) / ctx.sample_rate
                : 0.0;
        ui_midi_collector_.drain_into(midi_in, block_start_seconds,
                                      ctx.buffer_size, ctx.sample_rate);
        // Recovery events sit at the end of the block so sorting cannot move
        // them ahead of the queued note-on they are cancelling. The helper is
        // created before audio starts and remains stable until after it stops.
        drain_view_input(midi_in, ctx.buffer_size);
        for (const auto& panel : panels_)
            panel->drain_midi_into(midi_in, ctx.buffer_size);
        midi_in.sort();
        // Bank Select + Program Change: latch only; the load runs on the main
        // thread from service_program_changes().
        if (program_router_)
            program_router_->process(midi_in);

#if PULP_ENABLE_AUDIO_PROBES
        auto analyze_output_probe = [&]() noexcept {
            const size_t out_ch = output.num_channels();
            for (size_t c = 0; c < out_ch && c < output_probe_ptrs_.size(); ++c)
                output_probe_ptrs_[c] = output.channel_ptr(c);
            const size_t probe_ch = std::min(out_ch, output_probe_ptrs_.size());
            const audio::BufferView<const float> out_view(
                output_probe_ptrs_.data(), probe_ch, output.num_samples());
            output_probe_.analyze_output(out_view);
            // Same tap feeds the rolling last-N capture (RT-safe append).
            if (rolling_capture_active_) {
                rolling_capture_.append(out_view, output.num_samples());
                rolling_capture_channels_.store(static_cast<int>(probe_ch),
                                                std::memory_order_relaxed);
            }
        };
#endif

        // Determine actual input: an optional external input device replaces
        // the output device input. Test signal still overrides both.
        const audio::BufferView<const float>* actual_input = &input;
        audio::BufferView<const float> external_input_view;
        if (audio_input_device_) {
            for (std::size_t c = 0; c < external_input_storage_.size(); ++c)
                external_input_ptrs_[c] = external_input_storage_[c].data();
            external_input_handoff_.pull(
                audio::BufferView<float>(external_input_ptrs_.data(), external_input_ptrs_.size(),
                                         static_cast<std::size_t>(ctx.buffer_size)),
                static_cast<std::uint64_t>(ctx.buffer_size));
            external_input_view = audio::BufferView<const float>(
                const_cast<const float* const*>(external_input_ptrs_.data()),
                external_input_ptrs_.size(), static_cast<std::size_t>(ctx.buffer_size));
            actual_input = &external_input_view;
        }
        audio::BufferView<const float> test_input_view;
        if (test_signal_.is_active()) {
            int ch = static_cast<int>(test_ptrs_.size());
            // Use pre-allocated pointer array — no allocation on audio thread
            test_signal_.fill(test_ptrs_.data(), ch, ctx.buffer_size);
            test_input_view = audio::BufferView<const float>(
                const_cast<const float* const*>(test_ptrs_.data()),
                test_ptrs_.size(), static_cast<size_t>(ctx.buffer_size));
            actual_input = &test_input_view;
        }

        // Provide silence when no input is available (prevents null-channel crash)
        audio::BufferView<const float> silence_view;
        if (actual_input->num_channels() == 0) {
            silence_view = audio::BufferView<const float>(
                silence_ptrs_.data(), silence_ptrs_.size(),
                static_cast<size_t>(ctx.buffer_size));
            actual_input = &silence_view;
        }

        // Push input meter data using pre-allocated pointer array
        if (actual_input->num_channels() > 0) {
            size_t meter_ch = actual_input->num_channels();
            for (size_t c = 0; c < meter_ch && c < meter_ptrs_.size(); ++c)
                meter_ptrs_[c] = actual_input->channel_ptr(c);
            input_meter_bridge_.analyze_and_push(
                meter_ptrs_.data(),
                static_cast<int>(meter_ch),
                ctx.buffer_size);
        }

        // Populate the transport-related fields on ProcessContext from the
        // standalone's built-in tempo source.
        // The driver has no DAW providing transport, so it behaves like
        // one: tempo + time-signature are the user-chosen config values,
        // `position_beats` advances from the rolling sample clock at the
        // configured tempo, and `is_playing` mirrors the user's
        // play/stop toggle.
        ProcessContext proc_ctx;
        proc_ctx.sample_rate = ctx.sample_rate;
        proc_ctx.num_samples = ctx.buffer_size;
        proc_ctx.process_mode = ProcessMode::Realtime;
        proc_ctx.render_speed_hint = RenderSpeedHint::Realtime;
        proc_ctx.position_samples = block_start_samples;
        proc_ctx.host_time_ns = ctx.host_time_ns;
        proc_ctx.transport_validity.set(TransportField::HostTime, ctx.host_time_valid);
        proc_ctx.is_playing = transport.playing;
        proc_ctx.is_recording = config_.transport_recording;
        proc_ctx.tempo_bpm = transport.tempo_bpm;
        proc_ctx.time_sig_numerator = config_.time_sig_numerator;
        proc_ctx.time_sig_denominator = config_.time_sig_denominator;
        proc_ctx.transport_validity.set(TransportField::SamplePosition);
        proc_ctx.transport_validity.set(TransportField::Playing);
        proc_ctx.transport_validity.set(TransportField::Recording);
        proc_ctx.transport_validity.set(TransportField::Looping);
        if (transport.tempo_bpm > 0.0) {
            proc_ctx.transport_validity.set(TransportField::Tempo);
        }
        if (config_.time_sig_numerator > 0 && config_.time_sig_denominator > 0) {
            proc_ctx.transport_validity.set(TransportField::TimeSignature);
        }
        if (transport.tempo_bpm > 0.0 && ctx.sample_rate > 0.0) {
            const double seconds_per_beat = 60.0 / transport.tempo_bpm;
            const double samples_per_beat = seconds_per_beat * ctx.sample_rate;
            if (samples_per_beat > 0.0) {
                proc_ctx.position_beats =
                    static_cast<double>(block_start_samples) / samples_per_beat;
                proc_ctx.transport_validity.set(TransportField::BeatPosition);
            }
        }
        // Derive `bar`, then diff against the previous block for the transport
        // change flags. The standalone driver is a transport, so a processor
        // running here must see the same `tempo_changed` / `transport_changed` /
        // `transport_started` / `transport_jump` signals it would see under a
        // DAW — otherwise a tempo-synced generator behaves differently in the
        // standalone build than in the plugin builds, and the standalone is
        // exactly where those generators get developed. Shared with the VST3 /
        // AU / CLAP adapters so there is one definition of "the transport
        // started". Stateful; updates `playhead_prev_` in place.
        if (proc_ctx.has_transport(TransportField::BeatPosition) &&
            proc_ctx.has_transport(TransportField::TimeSignature)) {
            proc_ctx.transport_validity.set(TransportField::Bar,
                                            detail::derive_bar_from_beats(proc_ctx));
        }
        detail::compute_playhead_changes(
            proc_ctx, playhead_prev_, detail::TransportDiffMode::FieldValidity);

        {
            // Flush denormals to zero for the DSP callback so quiet tails in
            // recursive filter/reverb state can't stall the audio thread, then
            // restore the host's FP mode. See docs/guides/dsp-threading.md
            // "Numeric mode".
            pulp::signal::ScopedFlushDenormals flush_denormals;
            // Audio-thread render must neither allocate nor take a blocking
            // lock. ScopedNoAlloc scopes just the process() call (the meter
            // push below runs outside it) so the RT interposition guard traps a
            // regression in test builds.
            pulp::runtime::ScopedNoAlloc no_alloc_guard;
            if (panic_state_)
                service_panic(*processor_, *panic_state_, midi_out);
            processor_->process(output, *actual_input, midi_in, midi_out, proc_ctx);
            if (panic_state_)
                panic_state_->observe_midi_out(midi_out);
        }

        // Direct test-signal routing owns the final device output, but it must
        // not bypass Processor::process(): accepted inspector MIDI and transport
        // still reach the normal processor path before the deterministic signal
        // replaces the rendered samples.
        if (test_input_view.num_channels() > 0 && config_.route_test_signal_to_output &&
            ctx.buffer_size > 0) {
            // Reuse this block so routing cannot advance the source twice.
            const size_t out_ch = std::min(output.num_channels(), test_input_view.num_channels());
            for (size_t c = 0; c < out_ch; ++c)
                std::memcpy(output.channel_ptr(c), test_input_view.channel_ptr(c),
                            static_cast<size_t>(ctx.buffer_size) * sizeof(float));
        }

        const size_t out_ch = std::min(output.num_channels(), output_meter_ptrs_.size());
        for (size_t c = 0; c < out_ch; ++c)
            output_meter_ptrs_[c] = output.channel_ptr(c);
        if (out_ch > 0) {
            output_meter_bridge_.analyze_and_push(
                output_meter_ptrs_.data(),
                static_cast<int>(out_ch),
                ctx.buffer_size);
        }
#if PULP_ENABLE_AUDIO_PROBES
        // Tap the processor's output immediately after render and before
        // returning to the device callback. RT-safe: scalar-only, no
        // allocation, no FFT. This is the boundary where "UI works, no sound"
        // reports separate processor silence from output-boundary silence.
        // Fill the pre-allocated const pointer array (no audio-thread
        // allocation), then wrap it in a const view for analyze_output().
        analyze_output_probe();
#endif

        // Advance the rolling sample clock so the next block reads a
        // monotonic timeline. Done after process() so the in-block
        // transport state is consistent with what the plugin saw.
        test_input_host_.end_audio_block(ctx.buffer_size);
}

bool StandaloneApp::start() {
    if (!config_.audio_input_device_id.empty() &&
        config_.audio_input_device_id == config_.audio_device_id) {
        runtime::log_error("Standalone: input and output devices must differ to prevent feedback");
        return false;
    }
    if (!tracing_.attached())
        tracing_ = runtime::ScopedTracingAttachment{};
    // Create the processor once and reuse it across audio reconfigurations
    // (apply_config soft-restart). Recreating it on every settings change would
    // dangle an editor ViewBridge holding a Processor&; parameters are
    // defined a single time so the StateStore isn't re-registered on restart.
    if (!processor_) {
        processor_ = factory_();
        if (!processor_) {
            runtime::log_error("Standalone: failed to create processor");
            return false;
        }
        processor_->set_runtime_context(
            make_runtime_context(WrapperFormat::standalone, Embedding::standalone_app));
        processor_->set_state_store(&store_);
        processor_->define_parameters(store_);
        init_program_change();
        restore_persisted_state();
    }

    const auto start_control_host = [this] {
        if (control_host_)
            return true;
        auto creation = detail::create_standalone_control_host();
        if (!creation.factory_installed)
            return true;
        control_host_ = std::move(creation.host);
        if (control_host_ && control_host_->start(*processor_, store_, &test_input_host_,
                                                 config_.sample_rate,
                                                 StandaloneControlUiMode::DeferToEditor))
            return true;
        runtime::log_error("Standalone: canonical control host failed closed during startup");
        if (control_host_)
            control_host_->stop();
        control_host_.reset();
        return false;
    };

    auto desc = processor_->descriptor();
    runtime::log_info("Standalone: starting '{}'", desc.name);

    // No-op in the default OFF build; in a PULP_TRACING=ON dev build this logs a
    // single reminder that the tracing ring is compiled in and must not ship.
    runtime::log_tracing_reminder();

    // Restore the user's last-used audio/MIDI selection (default on; developer can opt out
    // via StandaloneConfig::persist_settings). Overlays persisted keys onto the configured
    // defaults, so the first launch (no saved file) keeps exactly what the app configured.
    if (config_.persist_settings && !persisted_config_loaded_) {
        config_ = load_persisted_config(desc.name, config_);
        persisted_config_loaded_ = true;  // don't re-overlay on soft restarts (apply_config)
    }

    const bool processor_has_audio_input = !desc.input_buses.empty();
    config_.supports_audio_input = config_.supports_audio_input && processor_has_audio_input;
    if (!config_.supports_audio_input) {
        config_.input_channels = 0;
        // An instrument has no input bus to inject the test tone into, so the
        // audio-settings test signal must go straight to the OUTPUT — otherwise it
        // feeds a non-existent input and the user sees the meter LED but hears
        // nothing. (Effects keep the default input-injection so the tone is
        // processed by the effect.)
        config_.route_test_signal_to_output = true;
    }
    constrain_audio_config(config_);

    // A screenshot-only launch paints a few frames, writes a PNG and exits, so
    // its render callback could only ever push silence at whoever is sitting at
    // the machine. Skip the audio backend outright: no audio system, no device,
    // no hardware MIDI (nothing drains it without the render callback). That is
    // what lets a Standalone build be captured and verified with nobody at the
    // desk. A capture that also asks for a live readout — probe/scope JSON, a
    // capture WAV — is produced BY that callback, so it keeps audio, as does an
    // explicit `screenshot_keeps_audio` / PULP_SCREENSHOT_KEEP_AUDIO=1 opt-in.
    audio_skipped_for_capture_ = detail::standalone_capture_skips_audio(config_);
    if (audio_skipped_for_capture_) {
        runtime::log_info(
            "Standalone: screenshot capture — no audio device created, opened, "
            "or started (set PULP_SCREENSHOT_KEEP_AUDIO=1 to keep audio live)");
        prepare_render_state();
        running_.store(true);
        if (!start_control_host()) {
            running_.store(false);
            return false;
        }
        return true;
    }

    // Set up audio. PULP_AUDIO_DEVICE=null, or a test run without an explicit
    // device, renders through a real-time paced device that opens no platform
    // audio API and makes no HAL query (each one draws a Microphone check).
    const auto device_env = runtime::get_env("PULP_AUDIO_DEVICE");
    const auto test_env = runtime::get_env("PULP_TEST_OFFSCREEN");
    const char* device_env_value = device_env ? device_env->c_str() : nullptr;
    const bool null_device_selected = detail::null_audio_device_selected(
        device_env_value, config_.audio_device_id, test_env ? test_env->c_str() : nullptr);
    const bool explicit_null_device = detail::null_audio_device_requested(device_env_value);
    // An explicit null-device request overrides a product-supplied factory.
    // PULP_TEST_OFFSCREEN remains a default for apps that do not inject one.
    const bool use_null_device =
        null_device_selected && (!audio_system_factory_ || explicit_null_device);
    audio_system_ = use_null_device         ? detail::create_null_audio_system()
                    : audio_system_factory_ ? audio_system_factory_()
                                            : audio::create_audio_system();
    if (use_null_device) {
        runtime::log_info("Standalone: null audio device (PULP_AUDIO_DEVICE=null or a test run) — "
                          "rendering in real time with no audio output device");
    }
    if (!audio_system_) {
        runtime::log_error("Standalone: failed to create audio system");
        return false;
    }
    audio_device_ = audio_system_->create_device(config_.audio_device_id);
    if (!audio_device_) {
        runtime::log_error("Standalone: failed to create audio device");
        return false;
    }

    audio::DeviceConfig audio_config;
    audio_config.device_id = config_.audio_device_id;
    audio_config.sample_rate = config_.sample_rate;
    audio_config.buffer_size = config_.buffer_size;
    audio_config.output_channels = config_.output_channels;
    audio_config.input_channels =
        config_.audio_input_device_id.empty() ? config_.input_channels : 0;

    if (!audio_device_->open(audio_config)) {
        runtime::log_error("Standalone: failed to open audio device");
        return false;
    }
    config_.sample_rate = audio_device_->sample_rate();
    config_.buffer_size = audio_device_->buffer_size();

    if (config_.input_channels > 0 && !config_.audio_input_device_id.empty() &&
        config_.audio_input_device_id == audio_device_->info().id) {
        runtime::log_error(
            "Standalone: input device resolves to the output device; refusing feedback route");
        audio_device_->close();
        return false;
    }

    if (config_.input_channels > 0 && !config_.audio_input_device_id.empty()) {
        audio_input_device_ = audio_system_->create_device(config_.audio_input_device_id);
        if (!audio_input_device_) {
            audio_device_->close();
            return false;
        }
        auto input_config = audio_config;
        input_config.device_id = config_.audio_input_device_id;
        input_config.input_channels = config_.input_channels;
        input_config.output_channels = 0;
        if (!audio_input_device_->open(input_config)) {
            audio_input_device_.reset();
            audio_device_->close();
            return false;
        }
        const auto channels = static_cast<std::uint32_t>(
            std::min(input_config.input_channels, audio_input_device_->info().max_input_channels));
        const auto handoff_block = static_cast<std::uint32_t>(std::max(config_.buffer_size, 4096));
        if (channels == 0 ||
            !external_input_handoff_.prepare(
                {channels, channels, audio_input_device_->sample_rate(), config_.sample_rate,
                 static_cast<std::uint64_t>(handoff_block * 8), handoff_block, handoff_block})) {
            audio_input_device_->close();
            audio_input_device_.reset();
            audio_device_->close();
            return false;
        }
        external_input_storage_.assign(
            channels, std::vector<float>(static_cast<std::size_t>(handoff_block), 0.0f));
        external_input_ptrs_.resize(channels);
        if (!audio_input_device_->start([this](const auto& in, auto&, const auto&) {
                external_input_handoff_.push(in, in.num_samples());
            })) {
            audio_input_device_->close();
            audio_input_device_.reset();
            audio_device_->close();
            return false;
        }
    }

    // CoreAudio exposes its IO-thread workgroup only after open(). An embedded
    // parallel renderer (notably SequenceProcessor) receives it before prepare
    // starts auxiliary workers, without widening Processor's node ABI.
    if (auto* client = dynamic_cast<AudioWorkgroupClient*>(processor_.get())) {
        bind_audio_device_workgroup(*client, audio_device_.get());
    }

    // Only remember a CONCRETE device id when the user explicitly pinned one. For
    // the default-following case keep audio_device_id empty so the next launch (and
    // the live default-device listener) keep tracking the system default output —
    // overwriting it with the resolved id here would pin the app to whatever was
    // default at launch and it would only "follow" on relaunch.
    // The null device is a session choice, never a saved device.
    if (!config_.audio_device_id.empty() && !use_null_device)
        config_.audio_device_id = audio_device_->info().id;
    if (auto test_signal =
            detail::test_signal_config_from_environment(config_.sample_rate)) {
        test_signal_.set_config(*test_signal);
        if (test_signal->type != TestSignalType::none) {
            runtime::log_info(
                "Standalone: test signal armed from environment before audio start");
        }
    }

    prepare_render_state();

    // Set up MIDI input (optional)
    if (desc.accepts_midi) {
        midi_system_ = midi_system_factory_ ? midi_system_factory_() : midi::create_midi_system();
        auto inputs = midi_system_->enumerate_inputs();
        if (!inputs.empty() && config_.midi_input_id != StandaloneConfig::kNoMidiInput) {
            midi_input_ = midi_system_->create_input();
            auto midi_port_id = config_.midi_input_id.empty()
                ? inputs[0].id : config_.midi_input_id;
            midi_input_->open(midi_port_id, [this](const midi::MidiEvent& event) {
                (void)hardware_midi_queue_.try_push(event);
            });
            if (midi_input_->is_open()) {
                runtime::log_info("Standalone: MIDI input connected");
            }
        }
    }

    // Start audio
    running_.store(true);
    auto ok = audio_device_->start([this](
        const audio::BufferView<const float>& input,
        audio::BufferView<float>& output,
        const audio::CallbackContext& ctx)
    {
        render_audio_block(input, output, ctx);
    });

    if (!ok) {
        runtime::log_error("Standalone: failed to start audio");
        running_.store(false);
        if (audio_input_device_) {
            audio_input_device_->stop();
            audio_input_device_->close();
            audio_input_device_.reset();
        }
        audio_device_->close();
        return false;
    }

    if (!start_control_host()) {
        stop_audio_keep_processor();
        return false;
    }

    auto device_info = audio_device_->info();
    runtime::log_info("Standalone: running on '{}' at {} Hz, buffer {}",
        device_info.name, config_.sample_rate, config_.buffer_size);
    return true;
}

bool StandaloneApp::apply_config(const StandaloneConfig& new_config) {
    // A failed earlier apply leaves audio stopped; the next apply still means
    // "run with this config", not "just remember it".
    const bool was_running = running_.load() || restart_pending_;
    const StandaloneConfig previous_config = config_;
    // Soft restart: tear down only the audio/MIDI devices and rebuild them for
    // the new config, KEEPING the processor instance (start() reuses it and
    // re-prepare()s it). A full stop()+start() would recreate the processor and
    // dangle an editor ViewBridge holding a Processor&.
    if (was_running) stop_audio_keep_processor();
    config_ = new_config;
    constrain_audio_config(config_);
    bool ok = true;
    if (was_running) ok = start();
    if (!ok) {
        // Put the last working config back so audio keeps running. When even
        // that fails, remember that a restart is owed.
        stop_audio_keep_processor();
        config_ = previous_config;
        restart_pending_ = !start();
        return false;
    }
    restart_pending_ = false;
    // Remember the user's device/rate/buffer selection across launches (default on),
    // but only after a successful (re)start — otherwise a failed apply would persist
    // a broken selection that the next launch restores.
    if (ok && config_.persist_settings && processor_)
        save_persisted_config(processor_->descriptor().name, config_);
    return ok;
}

void StandaloneApp::create_panels(const StandaloneConfig& config) {
    detail::install_standalone_panels();
    StandalonePanelContext context{
        config, [this](const midi::MidiEvent& event) { return ui_midi_collector_.push_now(event); },
        [] { return detail::standalone_text_input_has_focus(); }};
    panels_ = detail::create_standalone_panels(context);
}

void StandaloneApp::shutdown_panels() noexcept {
    // Audio has stopped, or never started, at every call site.
    for (const auto& panel : panels_)
        panel->shutdown();
    panels_.clear();
}

void StandaloneApp::set_test_hooks(const detail::StandaloneTestHooks& hooks) {
    test_hooks_ = std::make_unique<detail::StandaloneTestHooks>(hooks);
}

bool StandaloneApp::run_contract_editor(EditorFactory& factory) {
    if (!detail::standalone_contract_editor_supported()) {
        runtime::log_error(
            "Standalone: this platform cannot host an editor-host contract editor yet");
        return false;
    }
    detail::StandaloneContractEditorOptions options;
    options.title = processor_->descriptor().name + " \u2014 Standalone";
    options.headless = config_.headless;
    options.screenshot_path = config_.screenshot_path;
    options.screenshot_frame_delay = config_.screenshot_frame_delay;
#if PULP_ENABLE_AUDIO_PROBES
    // A headless run that asks for a live readout (probe or scope JSON, a
    // capture WAV) writes it from the window's loop at the capture frame, the
    // same moment the view standalone writes it, with or without a frame.
    if (config_.headless &&
        (!config_.audio_probe_json_path.empty() || !config_.audio_scope_json_path.empty() ||
         !config_.audio_capture_wav_path.empty() || !config_.audio_capture_rolling_path.empty())) {
        options.on_headless_dump = [this] {
            detail::write_audio_probe_json_file(config_.audio_probe_json_path, output_probe_);
            detail::write_audio_scope_json_file(config_.audio_scope_json_path, output_probe_,
                                                config_);
            detail::write_audio_capture_wav_file(config_.audio_capture_wav_path, output_probe_,
                                                 config_);
            detail::write_audio_capture_rolling_wav_file(
                config_.audio_capture_rolling_path, rolling_capture_, config_,
                rolling_capture_channels_.load(std::memory_order_relaxed));
        };
    }
#endif
    options.key_frame_delay = config_.test_key_frame_delay;
    options.screen_visible_width = config_.test_screen_visible_width;
    options.screen_visible_height = config_.test_screen_visible_height;
    options.on_window_ready = config_.test_on_editor_window;
    if (test_hooks_)
        options.test_open_plugin_settings_frame = test_hooks_->open_plugin_settings_frame;
    if (!config_.test_key_sequence.empty()) {
        std::string error;
        if (!detail::parse_key_sequence(config_.test_key_sequence, options.key_steps, error)) {
            runtime::log_error("Standalone: bad test key sequence ({})", error);
            return false;
        }
    }
    // Space, when the editor forwards it, plays or stops the standalone's
    // transport (the ProcessContext playing state the processor sees).
    options.on_transport_key = [this] {
        const bool playing = !test_input_host_.commanded_playing();
        test_input_host_.set_playing(playing);
        config_.transport_playing = playing;
    };
    // The app's own settings UI, else the platform's window, else the form a UI
    // package installed. With none of them the editor's window offers no
    // settings.
    detail::StandaloneAudioMidiSettings form_settings(*this);
    if (settings_window_opener_ || detail::standalone_settings_window_supported()) {
        options.on_open_settings = [this] { return open_settings_window(); };
    } else {
        options.settings_form = detail::audio_midi_settings_form();
        options.settings_form_host = &form_settings;
    }
    // In-app updates, as the view standalone installs them: Sparkle when the
    // app embeds it, or the development stub. Installed before the editor
    // opens, so an editor's update bridge reads a live service at once.
    bool offer_updates = false;
    const bool test_service = test_hooks_ && test_hooks_->update_service;
    if (test_service) {
        set_app_update_service(test_hooks_->update_service);
        offer_updates = true;
    } else {
        offer_updates = detail::install_standalone_updater(detail::plan_standalone_updater(
            detail::probe_standalone_updater_environment(config_.headless)));
    }
    if (offer_updates)
        options.on_check_for_updates = [] { check_for_app_updates(); };
    if (test_hooks_ && test_hooks_->on_app_menu)
        options.test_on_app_menu = test_hooks_->on_app_menu;
    for (const auto& panel : panels_)
        options.panels.push_back(panel.get());
    options.on_idle = [this] {
        service_state_persistence();
        service_program_changes();
        if (config_.test_on_editor_frame)
            config_.test_on_editor_frame();
    };
    const bool ran = detail::run_standalone_contract_editor(*processor_, store_, factory, options);
    detail::close_standalone_settings_windows(this);
    // A test's service is the test's: it does not outlive the window.
    if (test_service)
        set_app_update_service(nullptr);
    return ran;
}

namespace detail {
namespace {
struct SettingsWindowCloser {
    const StandaloneApp* owner;
    std::function<void()> close;
};
// Main thread only, like every settings window call.
std::vector<SettingsWindowCloser>& settings_window_closers() {
    static std::vector<SettingsWindowCloser> closers;
    return closers;
}
} // namespace

void register_standalone_settings_window_closer(const StandaloneApp* owner,
                                                std::function<void()> close) {
    auto& closers = settings_window_closers();
    for (auto& entry : closers) {
        if (entry.owner == owner) {
            entry.close = std::move(close);
            return;
        }
    }
    closers.push_back({owner, std::move(close)});
}

void close_standalone_settings_windows(const StandaloneApp* owner) {
    auto& closers = settings_window_closers();
    std::vector<std::function<void()>> to_run;
    for (auto it = closers.begin(); it != closers.end();) {
        if (it->owner == owner) {
            to_run.push_back(std::move(it->close));
            it = closers.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& close : to_run)
        if (close)
            close();
}
} // namespace detail

bool StandaloneApp::open_settings_window() {
    if (settings_window_opener_)
        return settings_window_opener_(*this);
    return detail::open_standalone_settings_window(*this);
}

bool StandaloneApp::run_with_editor(bool use_gpu) {
    shutdown_view_input();
    musical_typing_.reset();
    shutdown_panels();
#if PULP_ENABLE_AUDIO_PROBES
    audio_inspector_.reset();
#endif
    command_registry_.reset();

    const auto effective_config = detail::standalone_config_from_environment(config_);
    detail::configure_standalone_persistence(effective_config.headless);
#if !PULP_STANDALONE_INSPECTOR
    if ((!effective_config.inspector_profile.empty()
         && effective_config.inspector_profile != "off")
        || effective_config.inspector_runtime_eval) {
        runtime::log_error(
            "Standalone: Development Inspector requested but this build has inspector support disabled");
        return false;
    }
#endif
#if !PULP_ENABLE_AUDIO_PROBES
    if (detail::standalone_probe_json_requested_but_disabled(effective_config)) {
        runtime::log_error(
            "Standalone: audio probe/scope JSON requested but "
            "PULP_ENABLE_AUDIO_PROBES=OFF");
        return false;
    }
#endif
    if (detail::standalone_headless_requires_screenshot(effective_config)) {
        runtime::log_error(
            "Standalone: headless/CI mode requires a screenshot path; "
            "set StandaloneConfig::screenshot_path or PULP_SCREENSHOT");
        return false;
    }

    // Construct before start(): the audio callback may begin immediately and
    // reads the musical typing helper and the panels to drain their lock-free
    // stuck-note recovery.
    prepare_view_input(effective_config);
    create_panels(effective_config);

    config_ = effective_config;
    if (!start()) return false;

    // A processor with an editor factory opens its editor through the
    // editor-host contract in its own native window; create_view() stays the
    // path without one.
    if (processor_) {
        if (auto* factory = processor_->editor_factory()) {
            const bool ran = run_contract_editor(*factory);
            stop();
            return ran;
        }
    }

    return run_view_editor(use_gpu, effective_config);
}

void StandaloneApp::stop_audio_keep_processor() {
    running_.store(false);
    if (midi_input_) {
        midi_input_->close();
        midi_input_.reset();
    }
    if (audio_device_) {
        audio_device_->stop();
        auto* client = processor_
            ? dynamic_cast<AudioWorkgroupClient*>(processor_.get())
            : nullptr;
        close_audio_device_after_workgroup_release(client, *audio_device_);
        audio_device_.reset();
    }
    if (audio_input_device_) {
        audio_input_device_->stop();
        audio_input_device_->close();
        audio_input_device_.reset();
    }
    external_input_handoff_.reset();
    external_input_storage_.clear();
    external_input_ptrs_.clear();
}

void StandaloneApp::stop() {
    // The settings window holds this app: close it before the app goes.
    detail::close_standalone_settings_windows(this);
    shutdown_view_input();
    stop_audio_keep_processor();
    shutdown_panels();
#if PULP_ENABLE_AUDIO_PROBES
    // Tear the Audio Inspector down before the processor / probe so its raw
    // `output_probe_` pointer never dangles. Destroying the window first also
    // removes its handler from `command_registry_` (RAII in its destructor);
    // keep the registry alive until the primary window has left its event loop,
    // because that window's global-key callback still references it.
    audio_inspector_.reset();
#endif
    if (control_host_) {
        control_host_->stop();
        control_host_.reset();
    }
    if (processor_) {
        // Quit: keep the last state the user left the plug-in in. The audio
        // device is already stopped, so nothing is mutating it.
        if (state_persist_.active)
            save_plugin_state_now();
        state_persist_ = {};
        processor_->release();
        processor_.reset();
    }
    // A standalone's primary-window close calls stop() before AppKit exits its
    // run loop. End the tracing attachment here so the capture is durably
    // flushed before the process can terminate; reset is idempotent and start()
    // reattaches for a later run of the same StandaloneApp.
    tracing_.reset();
}

// ── Persisted-config helpers ────────────────────────────────────────────────
//
// Keys live under the `standalone.*` namespace in the user properties file so
// they don't collide with plugin-owned state. The format is the simple
// scalar-per-key shape the existing PropertiesFile API supports — we don't
// need nested JSON for these handful of fields.

namespace {

constexpr std::string_view kKeyAudioDevice    = "standalone.audio_device_id";
constexpr std::string_view kKeyAudioInputDevice = "standalone.audio_input_device_id";
constexpr std::string_view kKeyMidiInput      = "standalone.midi_input_id";
constexpr std::string_view kKeySampleRate     = "standalone.sample_rate";
constexpr std::string_view kKeyBufferSize     = "standalone.buffer_size";
constexpr std::string_view kKeyOutputChannels = "standalone.output_channels";
constexpr std::string_view kKeyInputChannels  = "standalone.input_channels";
constexpr std::string_view kKeyTempo          = "standalone.tempo_bpm";
constexpr std::string_view kKeyTimeSigNum     = "standalone.time_sig_num";
constexpr std::string_view kKeyTimeSigDen     = "standalone.time_sig_den";
constexpr std::string_view kKeyPlaying        = "standalone.transport_playing";
constexpr std::string_view kKeyRecording      = "standalone.transport_recording";
constexpr std::string_view kKeyPluginState = "standalone.plugin_state";

}  // namespace

StandaloneConfig StandaloneApp::load_persisted_config(std::string_view app_name,
                                                      StandaloneConfig cfg) {
    if (app_name.empty()) return cfg;

    state::ApplicationProperties props(app_name);
    props.load();
    const auto& user = props.user_settings();

    if (auto v = user.get_string(kKeyAudioDevice))    cfg.audio_device_id = *v;
    if (auto v = user.get_string(kKeyAudioInputDevice))
        cfg.audio_input_device_id = *v;
    if (auto v = user.get_string(kKeyMidiInput))      cfg.midi_input_id   = *v;
    if (auto v = user.get_double(kKeySampleRate))     cfg.sample_rate     = *v;
    if (auto v = user.get_int(kKeyBufferSize))        cfg.buffer_size     = static_cast<int>(*v);
    if (auto v = user.get_int(kKeyOutputChannels))    cfg.output_channels = static_cast<int>(*v);
    if (auto v = user.get_int(kKeyInputChannels))     cfg.input_channels  = static_cast<int>(*v);
    if (auto v = user.get_double(kKeyTempo))          cfg.tempo_bpm       = *v;
    if (auto v = user.get_int(kKeyTimeSigNum))        cfg.time_sig_numerator   = static_cast<int>(*v);
    if (auto v = user.get_int(kKeyTimeSigDen))        cfg.time_sig_denominator = static_cast<int>(*v);
    if (auto v = user.get_bool(kKeyPlaying))          cfg.transport_playing    = *v;
    if (auto v = user.get_bool(kKeyRecording))        cfg.transport_recording  = *v;
    return cfg;
}

bool StandaloneApp::save_persisted_config(std::string_view app_name,
                                          const StandaloneConfig& config) {
    if (app_name.empty()) return false;

    state::ApplicationProperties props(app_name);
    props.load();  // start from the existing file so we preserve unrelated keys
    auto& user = props.user_settings();

    user.set_string(kKeyAudioDevice, config.audio_device_id);
    user.set_string(kKeyAudioInputDevice, config.audio_input_device_id);
    user.set_string(kKeyMidiInput, config.midi_input_id);
    user.set_double(kKeySampleRate, config.sample_rate);
    user.set_int(kKeyBufferSize, config.buffer_size);
    user.set_int(kKeyOutputChannels, config.output_channels);
    user.set_int(kKeyInputChannels, config.input_channels);
    user.set_double(kKeyTempo, config.tempo_bpm);
    user.set_int(kKeyTimeSigNum, config.time_sig_numerator);
    user.set_int(kKeyTimeSigDen, config.time_sig_denominator);
    user.set_bool(kKeyPlaying, config.transport_playing);
    user.set_bool(kKeyRecording, config.transport_recording);

    return props.save();
}

std::optional<std::vector<uint8_t>> StandaloneApp::load_persisted_state(std::string_view app_name) {
    if (app_name.empty())
        return std::nullopt;

    state::ApplicationProperties props(app_name);
    props.load();
    if (props.user_settings().unread())
        throw std::bad_alloc(); // there may be a state; "nothing saved" would be wrong
    const auto text = props.user_settings().get_string(kKeyPluginState);
    if (!text || text->empty())
        return std::nullopt;
    // Base64 carries 3 bytes in 4 characters; refuse a stored value that could
    // not hold a state we would have written.
    if (text->size() > (kMaxPersistedStateBytes / 3 + 1) * 4)
        return std::nullopt;
    return runtime::base64_decode(*text);
}

bool StandaloneApp::save_persisted_state(std::string_view app_name, std::span<const uint8_t> blob) {
    if (app_name.empty())
        return false;
    if (blob.size() > kMaxPersistedStateBytes) {
        runtime::log_warn(
            "Standalone: plug-in state is {} bytes, over the {} byte limit; not saving it",
            blob.size(), kMaxPersistedStateBytes);
        return false;
    }

    state::ApplicationProperties props(app_name);
    props.load(); // keep the device selection and any other keys already saved
    auto& user = props.user_settings();
    user.set_string(kKeyPluginState, runtime::base64_encode(blob.data(), blob.size()));
    return props.save();
}

// State parameters the user can change, hashed. Read-only parameters (meters)
// are written by the processor on every block and are not part of what the user
// would want back, so they must not count as a change.
std::uint64_t StandaloneApp::state_fingerprint() const {
    std::uint64_t hash = 1469598103934665603ull; // FNV-1a
    const auto mix = [&hash](std::uint32_t word) {
        for (int shift = 0; shift < 32; shift += 8) {
            hash ^= (word >> shift) & 0xffu;
            hash *= 1099511628211ull;
        }
    };
    for (const auto& param : store_.all_params()) {
        if (state::is_read_only_param(param))
            continue;
        const float value = store_.get_value(param.id);
        std::uint32_t bits = 0;
        static_assert(sizeof(bits) == sizeof(value));
        std::memcpy(&bits, &value, sizeof(bits));
        mix(param.id);
        mix(bits);
    }
    return hash;
}

void StandaloneApp::restore_persisted_state() {
    state_persist_ = {};
    // A headless or screenshot launch is a reproducible capture: it neither
    // reads the user's saved state nor overwrites it.
    const bool capture = config_.headless || !config_.screenshot_path.empty();
    if (!config_.persist_settings || !config_.persist_plugin_state || capture)
        return;

    const std::string name = processor_->descriptor().name;
    if (name.empty())
        return;

    std::optional<std::vector<uint8_t>> blob;
    try {
        blob = load_persisted_state(name);
    } catch (const std::bad_alloc&) {
        // Saving from here on would replace a state nobody has seen.
        runtime::log_warn("Standalone: no memory to read the saved plug-in state for '{}'; "
                          "starting clean and leaving it as it is",
                          name);
        return;
    }
    state_persist_.active = true;
    if (!blob) {
        runtime::log_info("Standalone: no saved plug-in state for '{}'; starting clean", name);
    } else {
        // Reject what cannot be a state blob (a newer envelope, a truncated or
        // corrupt write) before any of it reaches the processor.
        const auto check = plugin_state_io::inspect_restore_blob(*blob);
        if (!check.ok()) {
            runtime::log_warn(
                "Standalone: saved plug-in state for '{}' is unusable ({}); starting clean", name,
                plugin_state_io::restore_diagnostic_status_name(check.status));
        } else if (!plugin_state_io::deserialize(*blob, store_, *processor_)) {
            // deserialize() rolls the parameters back to their defaults on
            // failure; the processor is told to drop whatever it held.
            processor_->deserialize_plugin_state({});
            runtime::log_warn(
                "Standalone: saved plug-in state for '{}' was refused by the plug-in; "
                "starting clean",
                name);
        } else {
            runtime::log_info("Standalone: restored saved plug-in state for '{}'", name);
        }
    }

    // What is loaded now is what the file holds (or nothing needs saving), so
    // only a change after this point counts.
    processor_->consume_state_dirty_flag();
    state_persist_.saved_fingerprint = state_fingerprint();
    state_persist_.observed_fingerprint = state_persist_.saved_fingerprint;
}

void StandaloneApp::init_program_change() {
    if (!processor_ || preset_library_)
        return;
    const auto desc = processor_->descriptor();
    if (!desc.supports_program_change)
        return;

    preset_manager_ = std::make_unique<state::PresetManager>(store_, desc.manufacturer, desc.name);
    const auto bundle = platform::special_dir(platform::SpecialDir::bundle_dir);
    if (!bundle.empty() && std::filesystem::is_directory(bundle / "Presets"))
        preset_manager_->set_factory_presets_dir(bundle / "Presets");
    preset_library_ = std::make_unique<state::PresetLibrary>(
        *preset_manager_, state::PresetLibrary::default_overlay_path(desc.manufacturer, desc.name));
    preset_library_->enable_program_map();
    program_router_ = std::make_unique<PresetProgramRouter>();
    program_router_->set_settings({true, 0, BankSelectMode::msb_lsb});
}

void StandaloneApp::service_program_changes(std::chrono::steady_clock::time_point now) {
    if (!program_router_ || !preset_library_)
        return;
    // The idle loop runs at the display rate; about 30 Hz is plenty for a
    // preset change.
    constexpr auto kPollInterval = std::chrono::milliseconds(33);
    if (program_change_polled_ != std::chrono::steady_clock::time_point{} &&
        now - program_change_polled_ < kPollInterval)
        return;
    program_change_polled_ = now;

    const auto request = program_router_->take_request();
    if (!request)
        return;
    if (const auto preset = preset_library_->preset_at(request->position))
        preset_manager_->load(preset->path);
}

void StandaloneApp::service_state_persistence(std::chrono::steady_clock::time_point now) {
    if (!state_persist_.active || !processor_)
        return;

    // Throttle the work: the idle loop runs at the display rate.
    constexpr auto kPollInterval = std::chrono::milliseconds(200);
    if (state_persist_.last_poll != std::chrono::steady_clock::time_point{} &&
        now - state_persist_.last_poll < kPollInterval)
        return;
    state_persist_.last_poll = now;

    const std::uint64_t fingerprint = state_fingerprint();
    // The plug-in flags state that is not a parameter (a loaded sample, a
    // wavetable) as changed.
    const bool plugin_changed = processor_->consume_state_dirty_flag();
    if (fingerprint != state_persist_.observed_fingerprint || plugin_changed) {
        state_persist_.observed_fingerprint = fingerprint;
        if (!state_persist_.pending) {
            state_persist_.pending = true;
            state_persist_.first_change = now;
        }
        state_persist_.last_change = now;
    }
    if (!state_persist_.pending)
        return;

    const auto quiet = std::chrono::milliseconds(std::max(config_.state_save_debounce_ms, 0));
    constexpr auto kMaxWait = std::chrono::seconds(10);
    if (now - state_persist_.last_change >= quiet || now - state_persist_.first_change >= kMaxWait)
        save_plugin_state_now();
}

bool StandaloneApp::save_plugin_state_now() {
    if (!state_persist_.active || !processor_)
        return false;

    // Quit with nothing changed since the last save: the file already holds it.
    const bool plugin_changed = processor_->consume_state_dirty_flag();
    const std::uint64_t fingerprint = state_fingerprint();
    if (!plugin_changed && !state_persist_.pending &&
        fingerprint == state_persist_.saved_fingerprint)
        return false;

    const auto blob = plugin_state_io::serialize(store_, *processor_);
    if (!save_persisted_state(processor_->descriptor().name, blob)) {
        // Try again after another quiet period rather than on every poll.
        state_persist_.last_change = std::chrono::steady_clock::now();
        return false;
    }
    state_persist_.saved_fingerprint = fingerprint;
    state_persist_.observed_fingerprint = fingerprint;
    state_persist_.pending = false;
    ++state_persist_.saves;
    return true;
}

} // namespace pulp::format
