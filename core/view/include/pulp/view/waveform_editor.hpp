#pragma once

/// @file waveform_editor.hpp
/// Interactive waveform editor with selection, zoom, scroll, and region marking.

#include <pulp/view/view.hpp>
#include <pulp/view/input_events.hpp>
#include <pulp/view/pointer_dispatch.hpp>
#include <pulp/view/waveform_editor_primitives.hpp>
#include <pulp/canvas/canvas.hpp>
#include <vector>
#include <functional>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>

namespace pulp::view {

enum class WaveformLoadState { idle, loading, complete, cancelled, error };

/// A region (selection or marker) within the waveform.
struct WaveformRegion {
    int start_sample = 0;    ///< Start sample index
    int end_sample = 0;      ///< End sample index (exclusive)
    std::string label;
    canvas::Color color = canvas::Color::rgba8(65, 105, 225, 80);

    int length() const { return end_sample - start_sample; }
};

/// Interactive waveform editor for audio file editing and sample selection.
///
/// Provides:
/// - Click-drag selection
/// - Zoom in/out (horizontal)
/// - Scroll (horizontal)
/// - Named regions/markers
/// - Playhead position tracking
///
/// @code
/// WaveformEditor editor;
/// editor.set_audio_data(samples.data(), samples.size(), sample_rate);
/// editor.on_selection_changed = [&](int start, int end) {
///     set_loop_region(start, end);
/// };
/// @endcode
class WaveformEditor : public View {
public:
    WaveformEditor() { set_focusable(true); }

    /// Set mono audio data to display.
    void set_audio_data(const float* data, int num_samples, float sample_rate) {
        ++load_generation_;
        load_state_ = WaveformLoadState::idle;
        load_error_.clear();
        stream_peaks_.clear();
        stream_chunks_.clear();
        loaded_samples_ = 0;
        streaming_source_ = false;
        if (!data || num_samples <= 0) {
            audio_data_.clear();
            sample_rate_ = sample_rate;
            total_samples_ = 0;
            viewport_.set_total_samples(0);
            clamp_editor_state_to_audio_bounds();
            request_repaint();
            return;
        }

        audio_data_.assign(data, data + num_samples);
        sample_rate_ = sample_rate;
        total_samples_ = num_samples;
        viewport_.set_total_samples(num_samples);
        viewport_.set_visible_range(0, num_samples);
        clamp_editor_state_to_audio_bounds();
        request_repaint();
    }

    int total_samples() const { return total_samples_; }
    float sample_rate() const { return sample_rate_; }

    /// Begin a bounded, UI-thread-driven file read. The source feeds chunks
    /// through append_loading_samples; paint can show every completed chunk.
    void begin_loading(int total_samples, float sample_rate) {
        ++load_generation_;
        audio_data_.clear();
        stream_chunks_.clear();
        loaded_samples_ = 0;
        total_samples_ = std::max(0, total_samples);
        sample_rate_ = sample_rate;
        viewport_.set_total_samples(total_samples_);
        viewport_.zoom_to_fit();
        stream_peaks_.assign((static_cast<size_t>(total_samples_) + kPeakBlock - 1) / kPeakBlock,
                             {});
        streaming_source_ = true;
        load_error_.clear();
        load_state_ = total_samples_ > 0 ? WaveformLoadState::loading : WaveformLoadState::error;
        if (total_samples_ == 0)
            load_error_ = "Audio file has no samples";
        clamp_editor_state_to_audio_bounds();
        request_repaint();
    }

    void append_loading_samples(const float* samples, int count) {
        if (load_state_ != WaveformLoadState::loading || !samples || count <= 0)
            return;
        const int accepted = std::min(count, total_samples_ - loaded_samples_);
        for (int i = 0; i < accepted; ++i) {
            const auto index = static_cast<size_t>(loaded_samples_);
            const float sample = std::isfinite(samples[i]) ? samples[i] : 0.0f;
            if (index % kStreamChunk == 0)
                stream_chunks_.emplace_back();
            stream_chunks_.back().push_back(sample);
            auto& peak = stream_peaks_[index / kPeakBlock];
            peak.lo = std::min(peak.lo, sample);
            peak.hi = std::max(peak.hi, sample);
            peak.energy += sample * sample;
            ++peak.count;
            ++loaded_samples_;
        }
        if (accepted > 0) {
            load_error_.clear();
            request_repaint();
        }
    }

    void finish_loading() {
        if (load_state_ == WaveformLoadState::loading)
            load_state_ = loaded_samples_ == total_samples_ ? WaveformLoadState::complete
                                                            : WaveformLoadState::error;
        if (load_state_ == WaveformLoadState::error)
            load_error_ = "Audio file ended early";
        else if (load_state_ == WaveformLoadState::complete)
            load_error_.clear();
        request_repaint();
    }
    void cancel_loading() {
        if (load_state_ == WaveformLoadState::loading)
            load_state_ = WaveformLoadState::cancelled;
        request_repaint();
    }
    void fail_loading(std::string message) {
        load_state_ = WaveformLoadState::error;
        load_error_ = std::move(message);
        request_repaint();
    }
    void show_load_error(std::string message) {
        load_error_ = std::move(message);
        if (load_state_ == WaveformLoadState::idle && loaded_samples() == 0)
            load_state_ = WaveformLoadState::error;
        request_repaint();
    }
    uint64_t load_generation() const {
        return load_generation_;
    }
    WaveformLoadState load_state() const {
        return load_state_;
    }
    const std::string& load_error() const {
        return load_error_;
    }
    int loaded_samples() const {
        return streaming_source_ ? loaded_samples_ : static_cast<int>(audio_data_.size());
    }

    // ── Selection ────────────────────────────────────────────────────────

    void set_selection(int start, int end) {
        set_selection_impl(start, end, true);
        dragging_ = false;
    }

    void clear_selection() { set_selection(0, 0); }
    bool has_selection() const { return selection_start_ != selection_end_; }
    int selection_start() const { return selection_start_; }
    int selection_end() const { return selection_end_; }
    int selection_length() const { return selection_end() - selection_start(); }

    std::function<void(int start, int end)> on_selection_changed;

    // ── Zoom and scroll ──────────────────────────────────────────────────

    /// Set the visible range (in samples).
    void set_visible_range(int start, int length) {
        viewport_.set_total_samples(total_samples_);
        viewport_.set_visible_range(start, length);
        request_repaint();
    }

    int visible_start() const { return static_cast<int>(viewport_.visible_start); }
    int visible_length() const { return static_cast<int>(viewport_.visible_length); }

    /// Zoom in by a factor (centered on the view midpoint).
    void zoom_in(float factor = 2.0f) {
        viewport_.zoom_in(factor);
        request_repaint();
    }

    /// Zoom out by a factor.
    void zoom_out(float factor = 2.0f) {
        viewport_.zoom_out(factor);
        request_repaint();
    }

    /// Zoom to fit all audio data.
    void zoom_to_fit() {
        viewport_.zoom_to_fit();
        request_repaint();
    }

    /// Zoom to selection.
    void zoom_to_selection() {
        if (has_selection()) set_visible_range(selection_start(), selection_length());
    }

    /// Scroll by a number of samples.
    void scroll(int delta_samples) {
        viewport_.scroll(delta_samples);
        request_repaint();
    }

    /// Zoom around a point in local view coordinates.
    void zoom_at(float x, float factor) {
        viewport_.set_bounds(local_bounds());
        viewport_.zoom_at(x, factor);
        request_repaint();
    }

    // ── Playhead ─────────────────────────────────────────────────────────

    void set_follow_playhead(bool follow) {
        follow_playhead_ = follow;
    }
    bool follow_playhead() const {
        return follow_playhead_;
    }
    void set_playhead(int sample) {
        playhead_ = std::clamp(sample, 0, total_samples_);
        if (follow_playhead_ && !viewport_.empty() && !viewport_.sample_point_visible(playhead_)) {
            viewport_.set_visible_range(playhead_ - viewport_.visible_length * 3 / 4,
                                        viewport_.visible_length);
        }
        request_repaint();
    }
    int playhead() const { return playhead_; }

    // ── Optional detail layers ───────────────────────────────────────────

    void set_time_ruler_visible(bool visible) {
        time_ruler_visible_ = visible;
        request_repaint();
    }
    bool time_ruler_visible() const {
        return time_ruler_visible_;
    }
    void set_loudness_body_visible(bool visible) {
        loudness_body_visible_ = visible;
        request_repaint();
    }
    bool loudness_body_visible() const {
        return loudness_body_visible_;
    }
    void set_sample_detail_enabled(bool enabled) {
        sample_detail_enabled_ = enabled;
        viewport_.min_visible_length = enabled ? 1 : 16;
        viewport_.set_visible_range(viewport_.visible_start, viewport_.visible_length);
        request_repaint();
    }
    bool sample_detail_enabled() const {
        return sample_detail_enabled_;
    }

    // ── Regions ──────────────────────────────────────────────────────────

    void add_region(WaveformRegion region) {
        regions_.push_back(std::move(region));
        request_repaint();
    }
    void add_marker(int sample, std::string label = {}) {
        const int clamped = std::clamp(sample, 0, total_samples_);
        markers_visible_ = true;
        WaveformRegion marker{clamped, clamped, std::move(label)};
        marker.color = canvas::Color::rgba8(255, 205, 88);
        add_region(std::move(marker));
    }
    void set_markers_visible(bool visible) {
        markers_visible_ = visible;
        request_repaint();
    }
    void clear_regions() {
        regions_.clear();
        if (drag_target_ == DragTarget::region_start || drag_target_ == DragTarget::region_end ||
            drag_target_ == DragTarget::marker) {
            drag_target_ = DragTarget::none;
            dragging_ = false;
        }
        request_repaint();
    }
    const std::vector<WaveformRegion>& regions() const { return regions_; }
    std::function<void()> on_regions_changed;

    // ── Painting ─────────────────────────────────────────────────────────

    void paint(canvas::Canvas& canvas) override {
        auto b = local_bounds();
        if (b.is_empty())
            return;
        if (loaded_samples() == 0) {
            if (load_state_ == WaveformLoadState::idle && load_error_.empty())
                return;
            canvas.set_fill_color(resolve_color("waveform_bg", canvas::Color::hex(0x0a0a1a)));
            canvas.fill_rect(b.x, b.y, b.width, b.height);
            canvas.set_fill_color(
                resolve_color("waveform_center", canvas::Color::rgba8(255, 255, 255, 160)));
            const char* status = load_state_ == WaveformLoadState::cancelled ? "Loading stopped"
                                                                             : "Loading waveform";
            canvas.fill_text(!load_error_.empty() ? load_error_ : status, b.x + 12.0f,
                             b.y + b.height / 2);
            return;
        }
        const auto viewport = viewport_for_bounds(b);

        // Background
        canvas.set_fill_color(resolve_color("waveform_bg",
            canvas::Color::hex(0x0a0a1a)));
        canvas.fill_rect(b.x, b.y, b.width, b.height);

        const float ruler_height = time_ruler_visible_ ? std::min(24.0f, b.height) : 0.0f;
        const float wave_top = b.y + ruler_height;
        const float wave_height = b.height - ruler_height;
        float center_y = wave_top + wave_height / 2;
        float half_h = std::max(0.0f, wave_height / 2 - 2);

        if (time_ruler_visible_ && std::isfinite(sample_rate_) && sample_rate_ > 0.0f) {
            const auto nice_step = [](double target) -> int64_t {
                const double magnitude =
                    std::pow(10.0, std::floor(std::log10(std::max(1.0, target))));
                const double ratio = target / magnitude;
                const double unit = ratio <= 1.0   ? 1.0
                                    : ratio <= 2.0 ? 2.0
                                    : ratio <= 5.0 ? 5.0
                                                   : 10.0;
                return std::max<int64_t>(1, static_cast<int64_t>(std::llround(unit * magnitude)));
            };
            canvas.set_stroke_color(
                resolve_color("waveform_center", canvas::Color::rgba8(255, 255, 255, 30)));
            canvas.stroke_line(b.x, wave_top, b.x + b.width, wave_top);
            float last_label_right = b.x - 4.0f;
            const auto paint_tick_label = [&](const char* label, float tick_x) {
                const float label_x = tick_x + 2.0f;
                const float label_right = label_x + canvas.measure_text(label);
                if (label_x < b.x + 2.0f || label_right > b.right() - 2.0f ||
                    label_x < last_label_right + 4.0f)
                    return;
                canvas.set_fill_color(
                    resolve_color("waveform_center", canvas::Color::rgba8(255, 255, 255, 120)));
                canvas.fill_text(label, label_x, wave_top - 8.0f);
                last_label_right = label_right;
            };
            const double visible_seconds =
                static_cast<double>(viewport.visible_length) / sample_rate_;
            if (visible_seconds < 0.1) {
                const int64_t step = nice_step(static_cast<double>(viewport.visible_length) * 80.0 /
                                               std::max(1.0f, b.width));
                const int64_t first = ((viewport.visible_start + step - 1) / step) * step;
                for (int64_t sample = first; sample <= viewport.visible_end(); sample += step) {
                    const float x = sample_to_x(static_cast<int>(sample), b);
                    canvas.stroke_line(x, wave_top - 5.0f, x, wave_top);
                    char label[40];
                    std::snprintf(label, sizeof(label), "+%lld smp",
                                  static_cast<long long>(sample - viewport.visible_start));
                    paint_tick_label(label, x);
                }
            } else {
                const int64_t step_us =
                    nice_step(visible_seconds * 80000000.0 / std::max(1.0f, b.width));
                const int64_t start_us = static_cast<int64_t>(std::ceil(
                    static_cast<double>(viewport.visible_start) * 1000000.0 / sample_rate_));
                const int64_t end_us = static_cast<int64_t>(std::floor(
                    static_cast<double>(viewport.visible_end()) * 1000000.0 / sample_rate_));
                const int64_t first = ((start_us + step_us - 1) / step_us) * step_us;
                for (int64_t tick_us = first; tick_us <= end_us; tick_us += step_us) {
                    const int sample = static_cast<int>(
                        std::llround(static_cast<double>(tick_us) * sample_rate_ / 1000000.0));
                    const float x = sample_to_x(sample, b);
                    canvas.stroke_line(x, wave_top - 5.0f, x, wave_top);
                    const auto minutes = tick_us / 60000000;
                    const auto seconds = (tick_us / 1000000) % 60;
                    char label[40];
                    if (step_us >= 1000000)
                        std::snprintf(label, sizeof(label), "%lld:%02lld",
                                      static_cast<long long>(minutes),
                                      static_cast<long long>(seconds));
                    else if (step_us >= 100000)
                        std::snprintf(label, sizeof(label), "%lld:%02lld.%01lld",
                                      static_cast<long long>(minutes),
                                      static_cast<long long>(seconds),
                                      static_cast<long long>((tick_us / 100000) % 10));
                    else if (step_us >= 10000)
                        std::snprintf(label, sizeof(label), "%lld:%02lld.%02lld",
                                      static_cast<long long>(minutes),
                                      static_cast<long long>(seconds),
                                      static_cast<long long>((tick_us / 10000) % 100));
                    else
                        std::snprintf(label, sizeof(label), "%lld:%02lld.%03lld",
                                      static_cast<long long>(minutes),
                                      static_cast<long long>(seconds),
                                      static_cast<long long>((tick_us / 1000) % 1000));
                    paint_tick_label(label, x);
                }
            }
        }

        // Draw regions
        for (const auto& region : regions_) {
            float rx = sample_to_x(region.start_sample, b);
            float rw = sample_to_x(region.end_sample, b) - rx;
            canvas.set_fill_color(region.color);
            if (region.start_sample == region.end_sample) {
                if (markers_visible_) {
                    auto marker_color = region.color;
                    marker_color.a = std::max(marker_color.a, 0.85f);
                    canvas.set_stroke_color(marker_color);
                    canvas.set_line_width(2.0f);
                    canvas.stroke_line(rx, wave_top, rx, wave_top + wave_height);
                }
            } else {
                canvas.fill_rect(rx, wave_top, rw, wave_height);
            }
        }

        // Draw selection
        if (has_selection()) {
            float sx = sample_to_x(selection_start(), b);
            float sw = sample_to_x(selection_end(), b) - sx;
            canvas.set_fill_color(resolve_color("selection",
                canvas::Color::rgba8(65, 105, 225, 60)));
            canvas.fill_rect(sx, wave_top, sw, wave_height);
        }

        // Draw waveform (min/max per pixel)
        canvas.set_stroke_color(resolve_color("waveform",
            canvas::Color::hex(0x4a9eff)));
        canvas.set_line_width(1);

        const double samples_per_pixel = viewport.samples_per_pixel();
        const float in_memory_samples_per_pixel = static_cast<float>(samples_per_pixel);
        const int available_samples = loaded_samples();
        if (sample_detail_enabled_ && samples_per_pixel <= 1.0f) {
            const int last = std::min(available_samples, static_cast<int>(viewport.visible_end()));
            for (int s = static_cast<int>(viewport.visible_start); s < last; ++s) {
                const float x = sample_to_x(s, b);
                const float y = center_y - sample_at(s) * half_h;
                if (s + 1 < last) {
                    const float next_x = sample_to_x(s + 1, b);
                    const float next_y = center_y - sample_at(s + 1) * half_h;
                    canvas.stroke_line(x, y, next_x, next_y);
                }
                canvas.set_fill_color(resolve_color("waveform", canvas::Color::hex(0x4a9eff)));
                canvas.fill_circle(x, y, 2.0f);
            }
        } else {
            const auto pixel_sample_offset = [&](int pixel) {
                if (streaming_source_)
                    return static_cast<int64_t>(static_cast<double>(pixel) * samples_per_pixel);
                // Existing in-memory views use float pixel spans.
                return static_cast<int64_t>(static_cast<float>(pixel) *
                                            in_memory_samples_per_pixel);
            };
            for (int px = 0; px < static_cast<int>(b.width); ++px) {
                int s0 = static_cast<int>(viewport.visible_start + pixel_sample_offset(px));
                int s1 = static_cast<int>(viewport.visible_start + pixel_sample_offset(px + 1));
                s0 = std::clamp(s0, 0, total_samples_ - 1);
                s1 = std::clamp(s1, s0 + 1, total_samples_);
                if (s0 >= available_samples)
                    continue;
                s1 = std::min(s1, available_samples);

                float min_val = 0, max_val = 0, energy = 0;
                int energy_count = 0;
                const auto scan_samples = [&](int begin, int end) {
                    for (int s = begin; s < end; ++s) {
                        const float v = sample_at(s);
                        min_val = std::min(min_val, v);
                        max_val = std::max(max_val, v);
                        if (loudness_body_visible_)
                            energy += v * v;
                    }
                    energy_count += end - begin;
                };
                if (streaming_source_ && s1 - s0 >= static_cast<int>(kPeakBlock)) {
                    const int first_full =
                        (s0 + static_cast<int>(kPeakBlock) - 1) / static_cast<int>(kPeakBlock);
                    const int last_full = s1 / static_cast<int>(kPeakBlock);
                    if (first_full >= last_full) {
                        scan_samples(s0, s1);
                    } else {
                        scan_samples(s0, first_full * static_cast<int>(kPeakBlock));
                        scan_samples(last_full * static_cast<int>(kPeakBlock), s1);
                    }
                    for (int i = first_full; i < last_full; ++i) {
                        const auto& peak = stream_peaks_[i];
                        min_val = std::min(min_val, peak.lo);
                        max_val = std::max(max_val, peak.hi);
                        energy += peak.energy;
                        energy_count += peak.count;
                    }
                } else {
                    scan_samples(s0, s1);
                }

                float x = b.x + static_cast<float>(px);
                float y_top = center_y - max_val * half_h;
                float y_bot = center_y - min_val * half_h;
                canvas.stroke_line(x, y_top, x, y_bot);
                if (loudness_body_visible_) {
                    const float rms = std::sqrt(energy / static_cast<float>(energy_count));
                    const float body_top = center_y - std::min(max_val, rms) * half_h;
                    const float body_bottom = center_y - std::max(min_val, -rms) * half_h;
                    if (body_bottom > body_top) {
                        canvas.set_fill_color(resolve_color(
                            "waveform_body", canvas::Color::rgba8(74, 158, 255, 100)));
                        canvas.fill_rect(x, body_top, 1.0f, body_bottom - body_top);
                    }
                }
            }
        }

        // Center line
        canvas.set_stroke_color(resolve_color("waveform_center",
            canvas::Color::rgba8(255, 255, 255, 30)));
        canvas.stroke_line(b.x, center_y, b.x + b.width, center_y);

        // Playhead
        const auto playhead = build_waveform_playhead_overlay(viewport, playhead_);
        if (playhead.visible) {
            canvas.set_stroke_color(resolve_color("playhead",
                canvas::Color::hex(0xff4444)));
            canvas.set_line_width(1.5f);
            canvas.stroke_line(playhead.x, wave_top, playhead.x, wave_top + wave_height);
        }
        if (!load_error_.empty()) {
            canvas.set_fill_color(
                resolve_color("waveform_center", canvas::Color::rgba8(255, 255, 255, 200)));
            canvas.fill_text(load_error_, b.x + 12.0f, b.y + b.height - 12.0f);
        } else if (load_state_ == WaveformLoadState::loading) {
            const float progress =
                static_cast<float>(loaded_samples_) / static_cast<float>(total_samples_);
            canvas.set_fill_color(resolve_color("waveform", canvas::Color::hex(0x4a9eff)));
            canvas.fill_rect(b.x, b.y + b.height - 2.0f, b.width * progress, 2.0f);
        }
    }

    // ── Events ───────────────────────────────────────────────────────────

    void on_mouse_event(const MouseEvent& event) override {
        if (event.is_wheel) {
            if (std::isfinite(event.scroll_delta_y) && event.scroll_delta_y != 0.0f) {
                const float gain = event.scroll_precise ? 0.01f : 0.2f;
                zoom_at(local_zoom_x(event.position),
                        std::exp(std::clamp(-event.scroll_delta_y * gain, -2.0f, 2.0f)));
            }
            return;
        }
        if (event.is_cancelled) {
            dragging_ = false;
            drag_target_ = DragTarget::none;
            return;
        }

        const bool explicit_phase = event.hasExplicitPhase();
        const bool is_press = explicit_phase ? event.isPress() : (!dragging_ && event.is_down);
        const bool is_drag = explicit_phase ? event.isDrag() : (dragging_ && !event.is_down);
        const bool is_release = explicit_phase ? event.isRelease() : (dragging_ && event.is_down);

        if (!is_press && !is_drag && !is_release) return;

        auto b = local_bounds();
        int sample = x_to_sample(event.position.x, b);

        if (is_press) {
            if (loaded_samples() > 0 && load_state_ != WaveformLoadState::error &&
                !load_error_.empty()) {
                load_error_.clear();
                request_repaint();
            }
            edge_press_x_ = event.position.x;
            edge_moved_ = false;
            drag_target_ = hit_edge(edge_press_x_, b);
            if (drag_target_ != DragTarget::none) {
                edge_viewport_ = viewport_for_bounds(b);
                dragging_ = true;
                return;
            }
            drag_anchor_ = (event.isShiftDown() && has_selection()) ? selection_start() : sample;
            set_selection_impl(drag_anchor_, sample, true);
            dragging_ = true;
        } else if (dragging_) {
            if (drag_target_ == DragTarget::none) {
                set_selection_impl(drag_anchor_, sample, true);
            } else {
                // Following playback can put another handle under a stationary pointer.
                if (drag_target_ == DragTarget::cancelled ||
                    edge_viewport_.visible_start != visible_start() ||
                    edge_viewport_.visible_length != visible_length() ||
                    edge_viewport_.bounds.width != b.width) {
                    // Consume the matching release even with inferred legacy phases.
                    dragging_ = !is_release;
                    drag_target_ = dragging_ ? DragTarget::cancelled : DragTarget::none;
                    return;
                }
                const float dx = event.position.x - edge_press_x_;
                if (!edge_moved_ && std::abs(dx) >= 3.0f) {
                    drag_target_ = hit_edge(edge_press_x_, b, dx);
                    edge_moved_ = true;
                }
                if (edge_moved_)
                    move_edge(sample);
            }
            if (is_release) {
                dragging_ = false;
                drag_target_ = DragTarget::none;
            }
        }
    }

    void on_gesture_event(const GestureEvent& event) override {
        if (event.phase == GesturePhase::changed && std::isfinite(event.delta_scale)) {
            zoom_at(local_zoom_x(event.position),
                    std::exp(std::clamp(event.delta_scale * 3.0f, -2.0f, 2.0f)));
        }
        View::on_gesture_event(event);
    }

    bool on_key_event(const KeyEvent& event) override {
        if (!event.is_down) return false;

        if (event.isMainModifier()) {
            if (event.key == KeyCode::a) { set_selection(0, total_samples_); return true; }
        }

        if (event.key == KeyCode::left) { scroll(-visible_length() / 10); return true; }
        if (event.key == KeyCode::right) { scroll(visible_length() / 10); return true; }

        // Main-modifier + 0 zooms to fit.
        if (event.key == KeyCode::num0 && event.isMainModifier()) { zoom_to_fit(); return true; }

        return false;
    }

    bool wants_mouse_input() const override { return true; }

  private:
    static constexpr size_t kPeakBlock = 256;
    static constexpr size_t kStreamChunk = 16384;
    struct StreamPeak {
        float lo = 0.0f;
        float hi = 0.0f;
        float energy = 0.0f;
        int count = 0;
    };
    enum class DragTarget {
        none,
        cancelled,
        selection_start,
        selection_end,
        region_start,
        region_end,
        marker
    };
    std::vector<float> audio_data_;
    std::vector<std::vector<float>> stream_chunks_;
    int loaded_samples_ = 0;
    std::vector<StreamPeak> stream_peaks_;
    bool streaming_source_ = false;
    WaveformLoadState load_state_ = WaveformLoadState::idle;
    std::string load_error_;
    uint64_t load_generation_ = 0;
    float sample_rate_ = 44100.0f;
    int total_samples_ = 0;
    WaveformViewport viewport_;
    int selection_start_ = 0;
    int selection_end_ = 0;
    int playhead_ = 0;
    int drag_anchor_ = 0;
    bool dragging_ = false;
    DragTarget drag_target_ = DragTarget::none;
    size_t drag_region_ = 0;
    WaveformViewport edge_viewport_;
    float edge_press_x_ = 0;
    bool edge_moved_ = false;
    bool follow_playhead_ = false;
    bool time_ruler_visible_ = false;
    bool loudness_body_visible_ = false;
    bool sample_detail_enabled_ = false;
    bool markers_visible_ = false;
    std::vector<WaveformRegion> regions_;

    float sample_at(int sample) const {
        const auto index = static_cast<size_t>(sample);
        return streaming_source_ ? stream_chunks_[index / kStreamChunk][index % kStreamChunk]
                                 : audio_data_[index];
    }

    // Wheel and magnify arrive in window coordinates. Press and drag are already local.
    float local_zoom_x(Point position) {
        View* root = this;
        while (root->parent())
            root = root->parent();
        return point_to_local(position, this, root).x;
    }

    DragTarget hit_edge(float x, const Rect& b, float dx = 0) {
        float nearest = 6.0f;
        DragTarget best = DragTarget::none;
        auto consider = [&](int sample, DragTarget target, size_t index = 0) {
            const float distance = std::abs(x - sample_to_x(sample, b));
            const bool start =
                target == DragTarget::selection_start || target == DragTarget::region_start;
            const bool end =
                target == DragTarget::selection_end || target == DragTarget::region_end;
            // On a shared boundary extend the slice in the direction of the drag.
            if (distance > nearest || (distance == nearest && best != DragTarget::none &&
                                       !(start && dx < 0) && !(end && dx > 0)))
                return;
            best = target;
            nearest = distance;
            drag_region_ = index;
        };
        if (has_selection()) {
            consider(selection_start_, DragTarget::selection_start);
            consider(selection_end_, DragTarget::selection_end);
        }
        for (size_t i = 0; i < regions_.size(); ++i) {
            const auto& region = regions_[i];
            if (region.start_sample == region.end_sample) {
                if (markers_visible_)
                    consider(region.start_sample, DragTarget::marker, i);
            } else {
                consider(region.start_sample, DragTarget::region_start, i);
                consider(region.end_sample, DragTarget::region_end, i);
            }
        }
        return best;
    }

    void move_edge(int sample) {
        switch (drag_target_) {
        case DragTarget::selection_start:
            set_selection_impl(std::min(sample, selection_end_), selection_end_, true);
            break;
        case DragTarget::selection_end:
            set_selection_impl(selection_start_, std::max(sample, selection_start_), true);
            break;
        case DragTarget::region_start:
        case DragTarget::region_end:
        case DragTarget::marker: {
            if (drag_region_ >= regions_.size()) {
                drag_target_ = DragTarget::none;
                dragging_ = false;
                break;
            }
            auto& region = regions_[drag_region_];
            const int old_start = region.start_sample, old_end = region.end_sample;
            if (drag_target_ == DragTarget::marker)
                region.start_sample = region.end_sample = sample;
            else if (drag_target_ == DragTarget::region_start)
                region.start_sample = std::min(sample, region.end_sample);
            else
                region.end_sample = std::max(sample, region.start_sample);
            const bool changed = old_start != region.start_sample || old_end != region.end_sample;
            if (changed) {
                request_repaint();
                if (on_regions_changed)
                    on_regions_changed();
            }
            break;
        }
        case DragTarget::cancelled:
        case DragTarget::none:
            break;
        }
    }

    void set_selection_impl(int start, int end, bool notify) {
        start = std::clamp(start, 0, total_samples_);
        end = std::clamp(end, 0, total_samples_);
        if (end < start) std::swap(start, end);

        const bool changed = start != selection_start_ || end != selection_end_;
        selection_start_ = start;
        selection_end_ = end;
        if (notify && changed && on_selection_changed) {
            on_selection_changed(selection_start_, selection_end_);
        }
        if (changed)
            request_repaint();
    }

    void clamp_editor_state_to_audio_bounds() {
        set_selection_impl(selection_start_, selection_end_, false);
        playhead_ = std::clamp(playhead_, 0, total_samples_);
        drag_anchor_ = std::clamp(drag_anchor_, 0, total_samples_);
        dragging_ = false;
        drag_target_ = DragTarget::none;
        for (auto& region : regions_) {
            region.start_sample = std::clamp(region.start_sample, 0, total_samples_);
            region.end_sample = std::clamp(region.end_sample, 0, total_samples_);
        }
    }

protected:
    // Viewport-aware sample<->pixel mapping, shared with subclasses so custom
    // overlays (playheads, hit-testing, drag targets) stay aligned with the
    // rendered waveform under zoom/scroll.
    WaveformViewport viewport_for_bounds(const Rect& b) const {
        auto viewport = viewport_;
        viewport.set_bounds(b);
        return viewport;
    }

    float sample_to_x(int sample, const Rect& b) const {
        return viewport_for_bounds(b).sample_to_x(sample);
    }

    int x_to_sample(float x, const Rect& b) const {
        return static_cast<int>(viewport_for_bounds(b).x_to_sample(x));
    }
};

} // namespace pulp::view
