// The Android app's screen, drawn by the Vellum SDK: the scripted demo synth,
// its oscilloscope and its level meter.
//
// PulpSurfaceView.kt calls everything here on the app's main thread, and
// Vellum's window host draws on that thread too, from Choreographer. The screen
// is made for the first surface and then lives as long as the process, like the
// synth it controls: a new surface or Activity finds the controls as they were.

#include "../../../core/audio/platform/android/demo_synth.hpp"
#include <pulp/platform/android/jni.hpp>
#include <pulp/platform/environment.hpp>

#include <vellum/canvas/canvas.hpp>
#include <vellum/state/store.hpp>
#include <vellum/view/android_window_host.hpp>
#include <vellum/view/drag_drop.hpp>
#include <vellum/view/script_engine.hpp>
#include <vellum/view/theme.hpp>
#include <vellum/view/widget_bridge.hpp>
#include <vellum/view/widgets.hpp>
#include <vellum/view/window_host.hpp>

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define PULP_SCREEN_LOG(level, ...)                                                                \
    __android_log_print(ANDROID_LOG_##level, "Pulp", "Android GPU surface: " __VA_ARGS__)

namespace {

namespace demo = pulp::demo;
namespace vv = vellum::view;
using vellum::canvas::Canvas;
using vellum::canvas::Color;

// The oscilloscope, with a segmented level meter below it.
class ScopeView final : public vv::View {
  public:
    static constexpr float height = 108.0f;

    void paint(Canvas& canvas) override {
        const float width = local_bounds().width;
        paint_scope(canvas, width);
        paint_meter(canvas, width);
    }

  private:
    static constexpr float scope_height = 80.0f;

    static void paint_scope(Canvas& canvas, float width) {
        canvas.set_fill_color(Color::rgba8(15, 15, 25));
        canvas.fill_rounded_rect(0, 0, width, scope_height, 6);

        const float middle = scope_height * 0.5f;
        canvas.set_stroke_color(Color::rgba8(40, 40, 60));
        canvas.set_line_width(0.5f);
        canvas.stroke_line(0, middle, width, middle);
        for (float x : {0.25f, 0.5f, 0.75f})
            canvas.stroke_line(width * x, 0, width * x, scope_height);

        if (const float* samples = demo::synth_waveform_snapshot()) {
            constexpr float inset = 4.0f;
            std::array<Canvas::Point2D, demo::kWaveformSize> line;
            for (int i = 0; i < demo::kWaveformSize; ++i) {
                const float y = middle - samples[i] * (middle - inset);
                line[i] = {inset + i * (width - 2 * inset) / (demo::kWaveformSize - 1),
                           std::clamp(y, inset, scope_height - inset)};
            }
            // Two wide, faint passes make the glow around the line itself.
            const struct {
                Color color;
                float width;
            } passes[] = {{Color::rgba8(80, 160, 255, 40), 6.0f},
                          {Color::rgba8(100, 180, 255, 80), 3.0f},
                          {Color::rgba8(140, 210, 255, 230), 1.5f}};
            for (const auto& pass : passes) {
                canvas.set_stroke_color(pass.color);
                canvas.set_line_width(pass.width);
                canvas.stroke_path(line.data(), line.size());
            }
        }

        canvas.set_stroke_color(Color::rgba8(60, 70, 100));
        canvas.set_line_width(1.0f);
        canvas.stroke_rounded_rect(0, 0, width, scope_height, 6);
    }

    void paint_meter(Canvas& canvas, float width) {
        const float peak = demo::synth_peak_level();
        level_ = std::max(peak, level_ * 0.93f);
        if (peak > held_peak_) {
            held_peak_ = peak;
            held_frames_ = 90;
        } else if (held_frames_ > 0) {
            --held_frames_;
        } else {
            held_peak_ *= 0.97f;
        }

        constexpr int segments = 24;
        constexpr float top = 94.0f, meter_height = 14.0f, gap = 2.0f;
        const float segment = (width - (segments - 1) * gap) / segments;
        const int held = held_peak_ > 0.02f
                             ? std::clamp(static_cast<int>(held_peak_ * segments), 0, segments - 1)
                             : -1;
        canvas.set_fill_color(Color::rgba8(15, 15, 25));
        canvas.fill_rounded_rect(0, top, width, meter_height, 3);
        for (int i = 0; i < segments; ++i) {
            const float at = static_cast<float>(i) / segments;
            const bool lit = at < level_;
            Color color = at < 0.6f ? (lit ? Color::rgba8(80, 220, 120) : Color::rgba8(20, 40, 25))
                          : at < 0.8f
                              ? (lit ? Color::rgba8(240, 210, 60) : Color::rgba8(40, 38, 18))
                              : (lit ? Color::rgba8(240, 70, 70) : Color::rgba8(40, 18, 18));
            if (i == held)
                color = at < 0.6f   ? Color::rgba8(150, 255, 170)
                        : at < 0.8f ? Color::rgba8(255, 240, 120)
                                    : Color::rgba8(255, 120, 120);
            canvas.set_fill_color(color);
            canvas.fill_rounded_rect(i * (segment + gap), top, segment, meter_height, 1.5f);
        }

        char text[16];
        std::snprintf(text, sizeof text, "%.1f dB",
                      peak > 0.0001f ? 20.0f * std::log10(peak) : -96.0f);
        canvas.set_fill_color(Color::rgba8(120, 130, 160));
        canvas.set_font("sans-serif", 9);
        canvas.set_text_align(vellum::canvas::TextAlign::right);
        canvas.fill_text(text, width, top - 3);
        canvas.set_text_align(vellum::canvas::TextAlign::left);
    }

    float level_ = 0.0f;
    float held_peak_ = 0.0f;
    int held_frames_ = 0;
};

class DemoSynthScreen {
  public:
    explicit DemoSynthScreen(const std::string& script) {
        std::string error;
        if (!vv::install_android_window_host(&error))
            throw std::runtime_error(error);

        root_.set_theme(vv::Theme::dark());
        auto controls = std::make_unique<vv::View>();
        controls->flex().flex_grow = 1;
        vv::View& script_root = *controls;
        root_.add_child(std::move(controls));

        engine_.set_log_callback([](std::string_view level, std::string_view message) {
            PULP_SCREEN_LOG(INFO, "JS[%.*s] %.*s", static_cast<int>(level.size()), level.data(),
                            static_cast<int>(message.size()), message.data());
        });
        bridge_ = std::make_unique<vv::WidgetBridge>(engine_, script_root, store_);
        bridge_->load_script(script);
        bind_controls();

        auto scope = std::make_unique<ScopeView>();
        scope->flex().preferred_height = ScopeView::height;
        scope->flex().flex_shrink = 0;
        scope->flex().margin_top = 8;
        root_.add_child(std::move(scope));

        host_ = vv::WindowHost::create(root_, {});
        if (!host_)
            throw std::runtime_error("no window host");
        host_->set_idle_callback([this] { on_vsync(); });

        // The Activity may have resumed before there was a surface to draw to.
        using pulp::platform::Environment;
        using pulp::platform::LifecycleState;
        const auto follow = [this](LifecycleState state) {
            if (state == LifecycleState::background)
                host_->hide();
            else
                host_->show();
        };
        follow(Environment::instance().snapshot().lifecycle);
        lifecycle_ = Environment::instance().subscribe([follow](const auto& state, auto change) {
            if (change.lifecycle)
                follow(state.lifecycle);
        });
    }

    bool attach(ANativeWindow* window, int width, int height, float density) {
        width_ = width / density;
        height_ = height / density;
        fit();
        return vv::attach_android_surface(*host_, {window, static_cast<std::uint32_t>(width),
                                                   static_cast<std::uint32_t>(height), density});
    }
    void detach() {
        vv::detach_android_surface(*host_);
    }

    void set_insets(const std::array<float, 4>& insets) {
        insets_ = insets;
        fit();
    }

    bool touch(JNIEnv* env, jobject event) {
        return vv::dispatch_android_touch(*host_, env, event);
    }

    void drop(std::vector<std::string> paths, float x, float y) {
        vv::DropData data;
        data.type = vv::DropData::Type::files;
        data.file_paths = std::move(paths);
        vv::DragSession session;
        vv::dispatch_drop(root_, session, data, {x / scale_, y / scale_});
        host_->mark_dirty();
    }

  private:
    // Keeps the content clear of the system bars and of cut-outs, and draws it
    // smaller where it does not fit, as in landscape.
    void fit() {
        constexpr float margin = 12.0f;
        constexpr float content_height = 820.0f; // the controls and the scope, unsqueezed
        const auto [top, bottom, left, right] = insets_;
        const float above = std::max(margin, top + 4.0f);
        const float below = std::max(margin, bottom + 4.0f);
        const float room = height_ - above - below;
        scale_ = room > 0.0f ? std::min(1.0f, room / content_height) : 1.0f;
        auto& flex = root_.flex();
        flex.padding_top = above / scale_;
        flex.padding_bottom = below / scale_;
        // Android takes a drag that starts at the edge as its Back gesture. Drawn
        // smaller, a fader at zero would be there without a wider margin.
        const bool shrink = scale_ < 1.0f;
        const float side = shrink ? 30.0f : margin;
        flex.padding_left = std::max(side, left) / scale_;
        flex.padding_right = std::max(side, right) / scale_;
        // A size of 0 lets the tree have the surface's own size.
        host_->set_design_viewport(shrink ? width_ / scale_ : 0.0f,
                                   shrink ? height_ / scale_ : 0.0f);
    }

    template <typename Widget> Widget& control(const std::string& id) {
        if (auto* widget = dynamic_cast<Widget*>(bridge_->widget(id)))
            return *widget;
        throw std::runtime_error("synth_ui.js has no control " + id);
    }

    void bind_controls() {
        auto& p = demo::synth_params();
        const auto knob = [&](const char* id, std::atomic<float>& to) {
            knobs_.push_back({&control<vv::Knob>(id), &to});
        };
        knob("osc-0", p.osc_pitch);
        knob("osc-1", p.osc_detune);
        knob("osc-2", p.osc_mix);
        knob("osc-3", p.osc_level);
        knob("filter-0", p.filter_cutoff);
        knob("filter-1", p.filter_reso);
        knob("filter-2", p.filter_env);
        knob("env-0", p.env_attack);
        knob("env-1", p.env_decay);
        knob("env-2", p.env_sustain);
        knob("env-3", p.env_release);
        const auto fader = [&](const char* id, std::atomic<float>& to) {
            faders_.push_back({&control<vv::Fader>(id), &to});
        };
        fader("mix-0", p.mix1);
        fader("mix-1", p.mix2);
        fader("mix-2", p.mix3);
        fader("mix-3", p.mix4);
        fader("master", p.master);
        const auto toggle = [&](const char* id, std::atomic<bool>& to) {
            toggles_.push_back({&control<vv::Toggle>(id), &to});
        };
        toggle("toggle-0", p.osc1_on);
        toggle("toggle-1", p.osc2_on);
        toggle("toggle-2", p.osc3_on);
        toggle("toggle-3", p.osc4_on);
        xy_pad_ = &control<vv::XYPad>("xy");
    }

    // The audio thread reads the parameters without a lock.
    void sync_parameters() const {
        constexpr auto relaxed = std::memory_order_relaxed;
        for (const auto& [knob, to] : knobs_)
            to->store(knob->value(), relaxed);
        for (const auto& [fader, to] : faders_)
            to->store(fader->value(), relaxed);
        for (const auto& [toggle, to] : toggles_)
            to->store(toggle->is_on(), relaxed);
        // The XY pad drives the filter, over the Cutoff and Reso knobs.
        auto& p = demo::synth_params();
        p.filter_cutoff.store(xy_pad_->x_value(), relaxed);
        p.filter_reso.store(xy_pad_->y_value(), relaxed);
    }

    void on_vsync() {
        // An exception must not reach Choreographer, which would end the app.
        try {
            bridge_->poll_async_results();
            bridge_->service_frame_callbacks();
        } catch (const std::exception& error) {
            PULP_SCREEN_LOG(ERROR, "script callback failed: %s", error.what());
        } catch (...) {
            PULP_SCREEN_LOG(ERROR, "script callback failed");
        }
        sync_parameters();
        if (demo::synth_is_playing())
            host_->mark_dirty(); // the waveform moves

        if (++frames_ % 60 == 0) {
            if (const float peak = demo::synth_peak_level(); peak > 0.0001f)
                __android_log_print(ANDROID_LOG_INFO, "Pulp", "Audio peak: %.3f (%.1f dB)", peak,
                                    20.0f * std::log10(peak));
        }
    }

    // Destroyed from the bottom up: the host and the bridge use the tree.
    vellum::state::StateStore store_;
    vv::View root_;
    vv::ScriptEngine engine_;
    std::unique_ptr<vv::WidgetBridge> bridge_;
    std::vector<std::pair<vv::Knob*, std::atomic<float>*>> knobs_;
    std::vector<std::pair<vv::Fader*, std::atomic<float>*>> faders_;
    std::vector<std::pair<vv::Toggle*, std::atomic<bool>*>> toggles_;
    vv::XYPad* xy_pad_ = nullptr;
    unsigned frames_ = 0;
    std::array<float, 4> insets_{}; // top, bottom, left, right, in dp
    float width_ = 0.0f;
    float height_ = 0.0f;
    float scale_ = 1.0f;
    std::unique_ptr<vv::WindowHost> host_;
    pulp::platform::Environment::Token lifecycle_;
};

// What the current PulpSurfaceView has told us. Main thread only.
struct SurfaceState {
    DemoSynthScreen* screen = nullptr; // never deleted: Android ends the process
    pulp::android::GlobalRef view;     // set from surfaceCreated to surfaceDestroyed
    ANativeWindow* window = nullptr;
    float density = 1.0f;
    std::array<float, 4> insets{};
};
SurfaceState& state() {
    static auto* instance = new SurfaceState;
    return *instance;
}

// Runs a JNI call and logs what it throws: no exception may cross into Java.
template <typename Call> void guarded(const char* name, Call call) {
    try {
        call();
    } catch (const std::exception& error) {
        PULP_SCREEN_LOG(ERROR, "%s failed: %s", name, error.what());
    } catch (...) {
        PULP_SCREEN_LOG(ERROR, "%s failed", name);
    }
}

bool is_current_view(JNIEnv* env, jobject view) {
    return state().view && env->IsSameObject(state().view.get(), view);
}

void release_surface() {
    auto& s = state();
    if (s.screen)
        s.screen->detach();
    if (s.window)
        ANativeWindow_release(s.window);
    s.window = nullptr;
    s.view = {};
}

// Hands a drag that starts in the tree to PulpSurfaceView.startFileDrag().
bool start_file_drag(const vv::FileDragRequest& request) {
    if (request.file_paths.empty() || !state().view)
        return false;
    JNIEnv* env = pulp::android::get_env();
    using pulp::android::LocalRef;
    const jobject view = state().view.get();
    const LocalRef<jclass> view_class(env, env->GetObjectClass(view));
    const jmethodID method =
        env->GetMethodID(view_class.get(), "startFileDrag", "([Ljava/lang/String;)Z");
    if (!method) {
        env->ExceptionClear();
        return false;
    }
    const LocalRef<jclass> string_class(env, env->FindClass("java/lang/String"));
    const auto count = static_cast<jsize>(request.file_paths.size());
    const LocalRef<jobjectArray> paths(env,
                                       env->NewObjectArray(count, string_class.get(), nullptr));
    for (jsize i = 0; paths && i < count; ++i) {
        const LocalRef<jstring> path(env, env->NewStringUTF(request.file_paths[i].c_str()));
        if (!path)
            break;
        env->SetObjectArrayElement(paths.get(), i, path.get());
    }
    const bool started =
        !env->ExceptionCheck() && env->CallBooleanMethod(view, method, paths.get()) == JNI_TRUE;
    if (!env->ExceptionCheck())
        return started;
    env->ExceptionDescribe();
    env->ExceptionClear();
    return false;
}

} // namespace

extern "C" JNIEXPORT void JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeSetDisplayDensity(JNIEnv*, jobject, jfloat density) {
    if (density > 0.0f)
        state().density = density;
}

extern "C" JNIEXPORT void JNICALL Java_com_pulp_render_PulpSurfaceView_nativeSetSafeAreaInsets(
    JNIEnv*, jobject, jfloat top, jfloat bottom, jfloat left, jfloat right) {
    guarded("nativeSetSafeAreaInsets", [&] {
        auto& s = state();
        s.insets = {top, bottom, left, right};
        if (s.screen)
            s.screen->set_insets(s.insets);
    });
}

// Android calls surfaceChanged, and so nativeOnSurfaceResized, right after this.
extern "C" JNIEXPORT void JNICALL Java_com_pulp_render_PulpSurfaceView_nativeOnSurfaceCreated(
    JNIEnv* env, jobject view, jobject surface) {
    guarded("nativeOnSurfaceCreated", [&] {
        auto& s = state();
        release_surface();
        s.window = ANativeWindow_fromSurface(env, surface);
        if (!s.window)
            throw std::runtime_error("the surface has no window");
        s.view = pulp::android::GlobalRef(env, view);
        PULP_SCREEN_LOG(INFO, "ANativeWindow received (%dx%d)", ANativeWindow_getWidth(s.window),
                        ANativeWindow_getHeight(s.window));
        // The sound does not wait for the GPU.
        if (!demo::synth_is_playing())
            demo::synth_start();
        if (s.screen)
            return;
        s.screen = new DemoSynthScreen(pulp::android::read_asset_text("synth_ui.js"));
        s.screen->set_insets(s.insets);
        vv::set_file_drag_backend(start_file_drag);
    });
}

extern "C" JNIEXPORT void JNICALL Java_com_pulp_render_PulpSurfaceView_nativeOnSurfaceResized(
    JNIEnv* env, jobject view, jint width, jint height) {
    guarded("nativeOnSurfaceResized", [&] {
        auto& s = state();
        if (!s.screen || !s.window || !is_current_view(env, view))
            return;
        if (s.screen->attach(s.window, width, height, s.density))
            PULP_SCREEN_LOG(INFO, "Vellum is drawing (%dx%d, density %.2f)", width, height,
                            s.density);
        else
            PULP_SCREEN_LOG(ERROR, "Vellum could not use the surface");
    });
}

// Android frees the surface when this returns. A view that has been replaced
// can still report the end of its own surface, long after the new one started.
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeOnSurfaceDestroyed(JNIEnv* env, jobject view) {
    guarded("nativeOnSurfaceDestroyed", [&] {
        if (is_current_view(env, view))
            release_surface();
    });
}

// Null means unknown: the installed Vellum SDK has no way to name the adapter.
extern "C" JNIEXPORT jobjectArray JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeGetGpuAdapterInfo(JNIEnv*, jobject) {
    return nullptr;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeOnTouchEvent(JNIEnv* env, jobject view, jobject event) {
    bool handled = false;
    guarded("nativeOnTouchEvent", [&] {
        handled = state().screen && is_current_view(env, view) && state().screen->touch(env, event);
    });
    return handled ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL Java_com_pulp_render_PulpSurfaceView_nativeOnDrop(
    JNIEnv* env, jobject view, jobjectArray paths, jfloat x, jfloat y) {
    guarded("nativeOnDrop", [&] {
        auto& s = state();
        if (!s.screen || !paths || !is_current_view(env, view))
            return;
        std::vector<std::string> files;
        for (jsize i = 0, count = env->GetArrayLength(paths); i < count; ++i) {
            const pulp::android::LocalRef<jstring> path(
                env, static_cast<jstring>(env->GetObjectArrayElement(paths, i)));
            const char* text = path ? env->GetStringUTFChars(path.get(), nullptr) : nullptr;
            if (!text)
                continue;
            files.emplace_back(text);
            env->ReleaseStringUTFChars(path.get(), text);
        }
        if (!files.empty())
            s.screen->drop(std::move(files), x / s.density, y / s.density);
    });
}
