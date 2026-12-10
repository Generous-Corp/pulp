// pulp-editor-ab-probe: load ONE plug-in bundle (CLAP, VST3 or AU v2) in-process, open its
// editor off-screen, drive a script of input events, and write one JSON of what a host would
// observe. editor_ab.py runs it N times per build and compares builds (see that file).
//
//   audio      a known input (or a held note with --instrument) rendered on a real-time paced
//              thread for the whole run: per-block time p50/p99/max, blocks over budget, output
//              RMS (whole run and editor-closed window), the output as WAV for a null residual.
//   load       plug-in load time and every image dyld adds while it loads.
//   editor     open time (create to attached) and first drawable; drawables taken while the
//              editor is created and attached; per script step: drawables and -presentDrawable:
//              calls with their gaps, presents closer together than half a display refresh,
//              drawables and presents taken INSIDE an injected input handler, setNeedsDisplay
//              counts, drawRect: calls (CPU-drawn editors), main-thread time per input event,
//              process CPU, live-resize frames and main time per step.
//   watch      `watch <ms>` fingerprints every presented frame (or samples a CPU-drawn view tree)
//              and counts frames whose content changed: animating against static, passively.
//   state      save then restore, and whether every parameter came back.
//
// Hosting is the plug-in format's own API, not pulp::host, so the probe sees what a DAW sees.
// The editor window is borderless, never key, and sits off every screen; --scale forces the
// backing scale the editor sees (2 = Retina) whatever the attached display is.
//
// Usage: pulp-editor-ab-probe --format clap|au|vst3 --plugin <bundle> [--script <file>]
//          [--out <json>] [--wav <out.wav>] [--block <n>] [--rate <hz>] [--instrument]
//          [--no-editor] [--settle-ms <ms>] [--scale <factor>] [--shots-dir <dir>] [--check-frames]
//          [--rt-audio]   (time-constraint audio thread, as a DAW runs it)
// Script ops (editor points, top-left origin): label <name> | idle <ms> | click <x> <y> |
//   drag <x0> <y0> <x1> <y1> <steps> <step_ms> | move <x0> <y0> <x1> <y1> <steps> <step_ms> |
//   resize <w> <h> | live_resize <w0> <h0> <w1> <h1> <steps> <step_ms> | set_param <id> <value> |
//   watch <ms> | snapshot <name> | film_start <dir> | film_stop | sample <dir> <ms> <every_ms> |
//   rclick <x> <y> | key <name|code> [shift|cmd|alt|ctrl...] | text <characters> |
//   scroll <x> <y> <dx> <dy> | reopen <n> <settle_ms>
// The script is checked before the plug-in loads; any problem exits 2 with "script line N: ...":
// an unknown op, a wrong argument count or a non-number, input (click, rclick, drag, move, key,
// text, scroll, resize, live_resize, watch) before the first label, two watches under one
// label, or a label used twice. Each step reports the ops it ran ("ops").
// A step named idle* is not interaction.
// Output: one JSON object, "schema_version": 2, every string escaped. "attach_ok" is false when
// the editor was not requested (--no-editor) or did not open. The final close is the step
// "final_close", observed for 500 ms after the editor closed. Each open (opens_frames for the
// first, frames_* in each reopens entry) counts the frames its in-window layers presented,
// read back and failed to read back (readback runs only with --check-frames). Each resize
// request reports ok, rejected or unsupported in resize_results; resize_step_frames and
// resize_step_main_ms cover the performed ones. A block the plug-in reports failed is counted
// in render_errors and left out of the WAV.
// Exit: 0 written; 4 written, but the requested editor did not open or attach; 2 usage or
// script error; 3 load or setup failed (no stereo I/O, a refused format, a failed activate or
// start); 5 an output file could not be written.

#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AudioUnit/AUCocoaUIView.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#import <Metal/Metal.h>
#include <clap/clap.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

#if EDITOR_AB_WITH_VST3
// VST3 interfaces live outside the probe's anonymous namespace so their IIDs link.
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivsthostapplication.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#endif

@interface EditorAbWindow : NSWindow
@end

namespace {

double now_ms() {
    return std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count();
}

// The parts depend on each other in this order; each is its own include block so it stays put.
#include "editor_ab_record.h"

#include "editor_ab_capture.h"

#include "editor_ab_session.h"

} // namespace

double g_scale = 0; // --scale: backing scale the editor sees (0 = the screen's own)
@implementation EditorAbWindow
- (NSRect)constrainFrameRect:(NSRect)r toScreen:(NSScreen*)s {
    (void)s;
    return r;
}
- (CGFloat)backingScaleFactor {
    return g_scale > 0 ? g_scale : [super backingScaleFactor];
}
- (BOOL)canBecomeKeyWindow {
    return NO;
}
- (BOOL)canBecomeMainWindow {
    return NO;
}
@end

int main(int argc, char** argv) {
    if ([NSScreen mainScreen].maximumFramesPerSecond > 0)
        g_refresh_ms = 1000.0 / [NSScreen mainScreen].maximumFramesPerSecond;
    g_footprint_detail = getenv("EDITOR_AB_FOOTPRINT_DETAIL") &&
                         strcmp(getenv("EDITOR_AB_FOOTPRINT_DETAIL"), "1") == 0;
    @autoreleasepool {
        std::string format = "clap", bundle, script, out = "editor-ab.json", wav, shots_dir;
        bool rt_audio = false;
        uint32_t block = 128;
        double rate = 48000, settle_ms = 1000;
        bool instrument = false, editor = true;
        std::string bad_arg;
        // A numeric option outside [lo, hi] or not a number is a usage error (exit 2).
        auto num_arg = [&](const std::string& name, const std::string& v, double lo, double hi) {
            double d = 0;
            if (!parse_number(v, &d) || d < lo || d > hi) {
                bad_arg = name + " needs a number from " + std::to_string(lo) + " to " +
                          std::to_string(hi) + ", got '" + v + "'";
                return lo;
            }
            return d;
        };
        // System libraries to load before the plug-in's load is timed: a host has them loaded
        // already, so their first-load cost is not the plug-in's (editor_ab.py lists them).
        std::vector<std::string> preload, preloaded, preload_failed;
        std::vector<uint64_t> replay_param_frames;
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            auto next = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
            if (a == "--format")
                format = next();
            else if (a == "--plugin")
                bundle = next();
            else if (a == "--script")
                script = next();
            else if (a == "--midi-param-frame") {
                const std::string v = next();
                uint64_t frame = 0;
                const auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), frame);
                if (ec != std::errc{} || end != v.data() + v.size())
                    bad_arg = a + " needs a whole sample frame";
                else
                    replay_param_frames.push_back(frame);
            } else if (a == "--out")
                out = next();
            else if (a == "--wav")
                wav = next();
            else if (a == "--block")
                block = (uint32_t)num_arg(a, next(), 1, 1 << 16);
            else if (a == "--rate")
                rate = num_arg(a, next(), 1000, 1e6);
            else if (a == "--instrument")
                instrument = true;
            else if (a == "--no-editor")
                editor = false;
            else if (a == "--preload")
                preload.push_back(next());
            else if (a == "--settle-ms")
                settle_ms = num_arg(a, next(), 0, 600000);
            else if (a == "--shots-dir")
                shots_dir = next();
            else if (a == "--scale")
                g_scale = num_arg(a, next(), 0, 8);
            else if (a == "--check-frames")
                g_check_frames = true;
            else if (a == "--rt-audio")
                rt_audio = true;
            else
                bad_arg = "unknown argument " + a;
        }
        if (std::any_of(replay_param_frames.begin(), replay_param_frames.end(),
                        [&](uint64_t frame) { return frame % block != 0; }))
            bad_arg = "--midi-param-frame must be on a block boundary";
        if (!bad_arg.empty()) {
            fprintf(stderr, "editor-ab-probe: %s\n", bad_arg.c_str());
            return 2;
        }
        if (bundle.empty() || (format != "clap" && format != "au" && format != "vst3")) {
            fprintf(stderr,
                    "usage: pulp-editor-ab-probe --format clap|au|vst3 --plugin <bundle> [--script "
                    "<file>] "
                    "[--out <json>] [--wav <wav>] [--instrument] [--no-editor] [--scale <f>]\n");
            return 2;
        }
        std::vector<ScriptOp> script_ops;
        if (!script.empty()) {
            std::string err;
            if (!parse_script(script, &script_ops, &err)) {
                fprintf(stderr, "editor-ab-probe: %s\n", err.c_str());
                return 2;
            }
        }
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        swizzle([CAMetalLayer class], @selector(nextDrawable), (IMP)probe_next_drawable,
                &g_orig_nd);
        swizzle([NSView class], @selector(setNeedsDisplay:), (IMP)probe_snd, &g_orig_snd);
        swizzle([CALayer class], @selector(setContents:), (IMP)probe_set_contents,
                &g_orig_set_contents);
        swizzle([NSView class], @selector(setNeedsDisplayInRect:), (IMP)probe_sndr, &g_orig_sndr);
        swizzle([CAMetalLayer class], @selector(setPresentsWithTransaction:), (IMP)probe_set_pwt,
                &g_orig_pwt);

        std::unique_ptr<Plugin> pl;
        if (format == "au")
            pl = std::make_unique<AuPlugin>();
#if EDITOR_AB_WITH_VST3
        else if (format == "vst3")
            pl = std::make_unique<Vst3Plugin>();
#else
        else if (format == "vst3") {
            fprintf(stderr, "editor-ab-probe: built without the VST3 SDK\n");
            return 2;
        }
#endif
        else
            pl = std::make_unique<ClapPlugin>();
        _dyld_register_func_for_add_image(
            on_add_image); // fires for existing images first (ignored)
        for (const std::string& lib : preload)
            (dlopen(lib.c_str(), RTLD_NOW | RTLD_GLOBAL) ? preloaded : preload_failed)
                .push_back(lib);
        g_track_images = true;
        const double t_load0 = now_ms();
        if (!pl->load(bundle)) {
            fprintf(stderr, "editor-ab-probe: load failed: %s\n", bundle.c_str());
            return 3;
        }
        const double load_ms = now_ms() - t_load0;
        const double t_load_end = now_ms();
        std::string setup_err;
        if (!pl->prepare(rate, block, &setup_err)) {
            fprintf(stderr, "editor-ab-probe: setup failed: %s\n", setup_err.c_str());
            return 3;
        }
        const double latency = pl->latency_samples();
        const bool measure_midi = pl->bus_layout().midi_only();
        struct MidiParam {
            uint64_t frame;
            uint32_t id;
            double value;
        };
        // These three values share g_block_mu with the completed block count.
        std::optional<MidiParam> pending_midi_param;
        std::optional<size_t> midi_capture_end;
        uint64_t next_midi_frame = 0;
        std::vector<MidiParam> midi_param_changes;
        size_t midi_param_index = 0;
        g_budget_ms = block * 1000.0 / rate;

        // Audio thread: real-time paced, the whole run. Input: a 440 Hz sine at -12 dBFS plus
        // a quiet deterministic noise; an instrument instead gets a held note 60.
        std::vector<float> out_l, out_r;
        kern_return_t rt_kr = KERN_SUCCESS; // written by the audio thread, read after join
        bool rt_applied = false;
        g_audio_run = true; // before the thread starts, or its first check can see false and exit
        std::thread audio([&]() {
            // --rt-audio: the time-constraint scheduling a DAW gives its audio thread, so that an
            // overrun measures the plug-in and not a default-priority thread losing the CPU.
            if (rt_audio) {
                mach_timebase_info_data_t tb;
                mach_timebase_info(&tb);
                const double ns_per_abs = (double)tb.numer / tb.denom;
                const double period_ns = block * 1e9 / rate;
                thread_time_constraint_policy_data_t pol;
                pol.period = (uint32_t)(period_ns / ns_per_abs);
                pol.computation = (uint32_t)(period_ns * 0.5 / ns_per_abs);
                pol.constraint = (uint32_t)(period_ns / ns_per_abs);
                pol.preemptible = 1;
                const thread_act_t th = pthread_mach_thread_np(pthread_self());
                rt_kr = thread_policy_set(th, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&pol,
                                          THREAD_TIME_CONSTRAINT_POLICY_COUNT);
                // Applied only if the kernel reports the time-constraint policy back, not the
                // default it returns for a thread that never got one.
                thread_time_constraint_policy_data_t got{};
                mach_msg_type_number_t cnt = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
                boolean_t get_default = FALSE;
                const kern_return_t gk = thread_policy_get(
                    th, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&got, &cnt, &get_default);
                rt_applied = rt_kr == KERN_SUCCESS && gk == KERN_SUCCESS && !get_default &&
                             got.period == pol.period;
            }
            std::vector<float> il(block), ir(block), ol(block), orr(block);
            std::vector<MidiOutEvent> midi_block;
            midi_block.reserve(256);
            float* in[2] = {il.data(), ir.data()};
            float* ob[2] = {ol.data(), orr.data()};
            uint64_t frame = 0, blocks = 0;
            uint32_t seed = 12345;
            auto next_deadline = Clock::now();
            while (g_audio_run.load()) {
                for (uint32_t i = 0; i < block; ++i) {
                    seed = seed * 1664525u + 1013904223u;
                    const float noise = ((seed >> 9) / 8388608.0f - 1.0f) * 0.01f;
                    const float s =
                        instrument
                            ? 0.f
                            : 0.25f * std::sin(2.0 * M_PI * 440.0 * (frame + i) / rate) + noise;
                    il[i] = s;
                    ir[i] = s;
                }
                const bool on = measure_midi ? blocks % 100 == 0 : instrument && blocks == 0;
                const bool off = measure_midi && blocks % 100 == 50;
                std::optional<MidiParam> change;
                if (measure_midi) {
                    std::lock_guard<std::mutex> lk(g_block_mu);
                    next_midi_frame = frame + block;
                    if (pending_midi_param && pending_midi_param->frame == frame) {
                        change = pending_midi_param;
                        pending_midi_param.reset();
                    }
                }
                const bool param_ok = !change || pl->set_param(change->id, change->value);
                const double t0 = now_ms();
                const uint64_t c0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
                const bool ok = pl->process(in, ob, block, on, off);
                const double d = now_ms() - t0;
                const double c = (clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - c0) / 1e6;
                const bool complete = pl->take_midi_out(&midi_block);
                {
                    std::lock_guard<std::mutex> lk(g_block_mu);
                    if (measure_midi && !midi_capture_end) {
                        g_midi_complete = g_midi_complete && complete && ok && param_ok;
                        if (ok)
                            for (MidiOutEvent& e : midi_block)
                                g_midi.push_back({g_blocks.size(), std::move(e)});
                    }
                    g_blocks.push_back({t0, d, c, ok, change.has_value() && param_ok});
                }
                // A failed block's buffers hold whatever the plug-in left there: never output.
                if (ok) {
                    out_l.insert(out_l.end(), ol.begin(), ol.end());
                    out_r.insert(out_r.end(), orr.begin(), orr.end());
                }
                frame += block;
                ++blocks;
                next_deadline += std::chrono::microseconds((long long)(block * 1e6 / rate));
                std::this_thread::sleep_until(next_deadline);
            }
        });
        bool audio_joined = false;
        auto stop_audio = [&]() {
            if (audio_joined)
                return;
            g_audio_run = false;
            audio.join();
            audio_joined = true;
        };

        std::map<uint32_t, double> before = pl->params();
        // Close the current step (its end time, CPU and the parameters that changed in it) and
        // start the next. The step list is shared with hooks on other threads; see Step.
        // The step is closed to the hooks at its end time, before the end-of-step measurements
        // run: a frame presented while footprint(1) runs belongs to no step.
        auto finish = [&]() {
            Step* s = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (!g_cur)
                    return;
                s = g_cur;
                s->end_ms = now_ms();
                g_cur = nullptr;
            }
            cpu_times(&s->cpu_end_user_ms, &s->cpu_end_sys_ms);
            s->footprint_end_mb = footprint_mb();
            s->gfx_status = graphics_footprint(&s->gfx_dirty_mb, &s->gfx_reclaimable_mb);
            auto after = pl->params();
            for (auto& [id, v] : after)
                if (before.count(id) && std::fabs(before[id] - v) > 1e-9)
                    s->changed[id] = {before[id], v};
            before = after;
        };
        auto begin = [&](const std::string& name) {
            finish();
            Step s;
            s.name = name;
            s.start_ms = now_ms();
            cpu_times(&s.cpu_user_ms, &s.cpu_sys_ms);
            std::lock_guard<std::mutex> lk(g_mu);
            g_steps.push_back(s);
            g_cur = &g_steps.back();
        };
        auto schedule_midi_param = [&](uint32_t id, double value) {
            // CLAP enumerates and reads parameters on the main thread.
            const auto original_values = pl->params();
            const auto original = original_values.find(id);
            uint64_t frame;
            {
                std::lock_guard<std::mutex> lk(g_block_mu);
                if (replay_param_frames.empty()) {
                    // Give subsequent runs time to reach the same UI action before this block.
                    frame = next_midi_frame + (uint64_t)std::ceil(rate * 0.5 / block) * block;
                } else if (midi_param_index < replay_param_frames.size()) {
                    frame = replay_param_frames[midi_param_index];
                } else {
                    g_midi_complete = false;
                    return;
                }
                ++midi_param_index;
                if (frame < next_midi_frame || original == original_values.end() ||
                    !std::isfinite(original->second)) {
                    g_midi_complete = false;
                    return;
                }
                pending_midi_param = MidiParam{frame, id, value};
            }
            const uint64_t target_block = frame / block;
            const double until = now_ms() + 5000;
            bool delivered = false;
            do {
                {
                    std::lock_guard<std::mutex> lk(g_block_mu);
                    if (g_blocks.size() > target_block) {
                        const BlockRec& rendered = g_blocks[target_block];
                        delivered = rendered.ok && rendered.midi_param_delivered;
                        break;
                    }
                }
                pump(5);
            } while (now_ms() < until);
            if (delivered) {
                const auto current_values = pl->params();
                const auto current = current_values.find(id);
                const double tolerance =
                    std::numeric_limits<float>::epsilon() *
                    std::max({1.0, std::fabs(original->second), std::fabs(value)});
                const double tolerance =
                    std::numeric_limits<float>::epsilon() *
                    std::max({1.0, std::fabs(original->second), std::fabs(value)});
                // A host may explicitly initialize a parameter to its default. Once the
                // scheduled block rendered, that acknowledged no-op is a valid receipt too.
                if (current != current_values.end() &&
                    std::fabs(current->second - value) <= tolerance &&
                    (std::fabs(original->second - value) <= tolerance ||
                     std::fabs(current->second - original->second) > tolerance)) {
                    midi_param_changes.push_back({frame, id, value});
                    return;
                }
            }
            std::lock_guard<std::mutex> lk(g_block_mu);
            pending_midi_param.reset();
            g_midi_complete = false;
        };
        begin("audio_editor_closed");
        pump(2000);
        double editor_open_ms = -1, first_frame_ms = -1;
        int attach_frames = -1;
        double first_content_ms = -1;
        std::string editor_note = editor ? "" : "not requested", first_content_via;
        bool attach_ok = false;
        int open_gen = -1;
        if (editor) {
            begin("editor_open");
            const OpenResult o = open_editor_now(pl.get());
            attach_ok = o.attach_ok;
            attach_frames = o.attach_frames;
            open_gen = o.gen;
            if (!o.attach_ok) {
                editor_note = g_window ? "editor did not attach" : "no editor";
            } else {
                editor_open_ms = o.attached_ms;
                first_frame_ms = o.first_frame_ms;
                first_content_ms = o.first_content_ms;
                first_content_via = o.via;
                pump(settle_ms);
                std::ostringstream n;
                n << "editor " << (int)o.size.width << "x" << (int)o.size.height;
                editor_note = n.str();
            }
        }
        // One resize request: performed, refused or unsupported, and for a performed one the
        // frames painted in the `settle` that follows and the main-thread time of the request.
        auto resize_once = [&](double w, double h, double settle, bool as_event,
                               std::string* note) {
            const double t0 = now_ms();
            const size_t f0 = cur_drawables();
            g_in_handler = as_event;
            const Resize rr = pl->resize_editor(w, h, note);
            ++g_tree_rev;
            g_in_handler = false;
            const double main_ms = now_ms() - t0;
            if (as_event) {
                g_cur->event_ms.push_back(main_ms);
                g_cur->event_start_ms.push_back(t0);
            }
            pump(settle);
            g_cur->resize_results.push_back(resize_name(rr));
            if (rr == Resize::ok) {
                g_cur->resize_step_frames.push_back((int)(cur_drawables() - f0));
                g_cur->resize_step_main_ms.push_back(main_ms);
            }
        };
        if (editor && attach_ok) {
            for (const ScriptOp& sop : script_ops) {
                std::istringstream in(sop.text);
                std::string op;
                in >> op;
                if (op == "right_click")
                    op = "rclick";
                if (op != "label")
                    g_cur->ops.push_back(op);
                if (measure_midi && (op == "click" || op == "drag" || op == "move" ||
                                     op == "rclick" || op == "key" || op == "text")) {
                    // UI events use the main-thread clock. Their audio-block effect cannot be
                    // aligned to the sample clock without a host parameter-event receipt.
                    std::lock_guard<std::mutex> lk(g_block_mu);
                    g_midi_complete = false;
                }
                if (op == "label") {
                    std::string n;
                    in >> n;
                    begin(n);
                } else if (op == "idle") {
                    double ms;
                    in >> ms;
                    pump(ms);
                } else if (op == "click") {
                    double x, y;
                    in >> x >> y;
                    mouse(NSEventTypeLeftMouseDown, NSMakePoint(x, y));
                    pump(16);
                    mouse(NSEventTypeLeftMouseUp, NSMakePoint(x, y));
                    pump(16);
                } else if (op == "drag" || op == "move") {
                    double x0, y0, x1, y1, st, ms;
                    in >> x0 >> y0 >> x1 >> y1 >> st >> ms;
                    if (op == "drag") {
                        mouse(NSEventTypeLeftMouseDown, NSMakePoint(x0, y0));
                        pump(ms);
                    }
                    for (int i = 1; i <= (int)st; ++i) {
                        const double t = i / st;
                        mouse(op == "drag" ? NSEventTypeLeftMouseDragged : NSEventTypeMouseMoved,
                              NSMakePoint(x0 + (x1 - x0) * t, y0 + (y1 - y0) * t));
                        pump(ms);
                    }
                    if (op == "drag") {
                        mouse(NSEventTypeLeftMouseUp, NSMakePoint(x1, y1));
                        pump(ms);
                    }
                } else if (op == "resize") {
                    double w, h;
                    in >> w >> h;
                    resize_once(w, h, 300, false, &g_cur->note);
                } else if (op == "live_resize") {
                    double w0, h0, w1, h1, st, ms;
                    in >> w0 >> h0 >> w1 >> h1 >> st >> ms;
                    std::string scratch;
                    // Bracket the steps the way AppKit does for a user's window drag.
                    std::function<void(NSView*, SEL)> walk = [&](NSView* v, SEL sel) {
                        ((void (*)(id, SEL))objc_msgSend)(v, sel);
                        for (NSView* c in v.subviews)
                            walk(c, sel);
                    };
                    walk(g_window.contentView, @selector(viewWillStartLiveResize));
                    for (int i = 0; i <= (int)st; ++i) {
                        const double t = i / st;
                        resize_once(w0 + (w1 - w0) * t, h0 + (h1 - h0) * t, ms, true, &scratch);
                    }
                    walk(g_window.contentView, @selector(viewDidEndLiveResize));
                    pump(ms);
                    g_cur->note += scratch.substr(0, 120);
                } else if (op == "rclick") {
                    double x, y;
                    in >> x >> y;
                    mouse(NSEventTypeRightMouseDown, NSMakePoint(x, y));
                    pump(30);
                    mouse(NSEventTypeRightMouseUp, NSMakePoint(x, y));
                    pump(50);
                } else if (op == "key") {
                    // key <name|keycode> [modifier...]: named keys or a raw virtual key code.
                    static const std::map<std::string, std::pair<unsigned short, unichar>> names = {
                        {"tab", {48, '\t'}},       {"enter", {36, '\r'}},
                        {"return", {36, '\r'}},    {"escape", {53, 0x1b}},
                        {"space", {49, ' '}},      {"backspace", {51, 0x7f}},
                        {"delete", {117, 0xf728}}, {"left", {123, 0xf702}},
                        {"right", {124, 0xf703}},  {"down", {125, 0xf701}},
                        {"up", {126, 0xf700}},     {"home", {115, 0xf729}},
                        {"end", {119, 0xf72b}}};
                    std::string k, m;
                    in >> k;
                    NSEventModifierFlags mods = 0;
                    while (in >> m)
                        mods |= m == "shift"  ? NSEventModifierFlagShift
                                : m == "cmd"  ? NSEventModifierFlagCommand
                                : m == "alt"  ? NSEventModifierFlagOption
                                : m == "ctrl" ? NSEventModifierFlagControl
                                              : 0;
                    unsigned short code = 0;
                    unichar ch = 0;
                    if (auto it = names.find(k); it != names.end()) {
                        code = it->second.first;
                        ch = it->second.second;
                    } else if (k.size() == 1) {
                        ch = (unichar)k[0];
                    } else {
                        code = (unsigned short)std::stoi(k);
                    }
                    key(code, ch ? [NSString stringWithCharacters:&ch length:1] : @"", mods);
                    pump(50);
                } else if (op == "text") {
                    // text <rest of line>: typed one character at a time.
                    std::string rest;
                    std::getline(in, rest);
                    if (!rest.empty() && rest[0] == ' ')
                        rest.erase(0, 1);
                    for (char c : rest) {
                        unichar ch = (unichar)(unsigned char)c;
                        key(0, [NSString stringWithCharacters:&ch length:1], 0);
                        pump(16);
                    }
                    pump(50);
                } else if (op == "scroll") {
                    double x, y, dx, dy;
                    in >> x >> y >> dx >> dy;
                    scroll(NSMakePoint(x, y), dx, dy);
                    pump(50);
                } else if (op == "reopen") {
                    // reopen <n> <settle_ms>: close the editor and open it again n times. Every
                    // attempt is recorded, a failed one too: create-to-attached and
                    // create-to-first-content, drawables taken while attaching, and, measured
                    // after the close, the physical footprint and the CAMetalLayers still alive
                    // (a leak keeps them).
                    int n = 1;
                    double settle = 500;
                    in >> n >> settle;
                    for (int k = 0; k < n; ++k) {
                        begin("reopen_close_" + std::to_string(k));
                        g_cur->ops.push_back("reopen");
                        g_cur->close_ms = close_editor_now(pl.get());
                        for (int d = 0; d < 4; ++d)
                            @autoreleasepool {
                                pump(100);
                            }
                        ReopenRec rec;
                        rec.index = k;
                        rec.footprint_after_close_mb = footprint_mb();
                        rec.layers_alive_after_close = layers_alive_now();
                        begin("reopen_" + std::to_string(k));
                        g_cur->ops.push_back("reopen");
                        const OpenResult o = open_editor_now(pl.get());
                        rec.gen = o.gen;
                        rec.ok = rec.attach_ok = o.attach_ok;
                        rec.attach_frames = o.attach_frames;
                        if (o.attach_ok) {
                            rec.attached_ms = o.attached_ms;
                            rec.first_content_ms = o.first_content_ms;
                            rec.first_content_via = o.via;
                            pump(settle);
                        } else {
                            g_cur->note += "reopen: editor did not open ";
                        }
                        g_reopens.push_back(rec);
                    }
                } else if (op == "watch") {
                    // Passive: count presented frames and how many changed content. A CPU-drawn
                    // editor (no Metal frames) is sampled every 50 ms from its view tree instead.
                    double ms = 0;
                    in >> ms;
                    ++g_watch_gen;
                    {
                        std::lock_guard<std::mutex> lk(g_watch_mu);
                        g_watch_frames = g_watch_changed = 0;
                        g_watch_have_prev = false;
                    }
                    const size_t f0 = cur_drawables();
                    g_watching = true;
                    pump(ms);
                    g_watching = false;
                    pump(100);
                    ++g_watch_gen; // a frame of this watch presented later is not counted
                    bool cpu = cur_drawables() == f0 && g_cur->cpu_draws > 0;
                    if (cpu) {
                        {
                            std::lock_guard<std::mutex> lk(g_watch_mu);
                            g_watch_frames = g_watch_changed = 0;
                            g_watch_have_prev = false;
                        }
                        const double until = now_ms() + ms;
                        while (now_ms() < until) {
                            pump(50);
                            NSView* v = g_root;
                            NSBitmapImageRep* rep =
                                [v bitmapImageRepForCachingDisplayInRect:v.bounds];
                            g_sampling = true;
                            [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
                            g_sampling = false;
                            std::vector<uint8_t> px((size_t)rep.bytesPerRow * rep.pixelsHigh);
                            memcpy(px.data(), rep.bitmapData, px.size());
                            watch_note(fingerprint(px, rep.pixelsWide, rep.pixelsHigh,
                                                   rep.bytesPerRow / 4));
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lk(g_watch_mu);
                        g_cur->watch_frames = g_watch_frames;
                        g_cur->watch_changed = g_watch_changed;
                    }
                    g_cur->note += cpu ? "watch: sampled view tree " : "watch: presented frames ";
                } else if (op == "sample") {
                    // Passive-ish capture for CPU-drawn editors (no CAMetalLayer): every <interval> ms
                    // render the editor's view tree to a bitmap. It draws the current state, so use it
                    // only for editors whose own redraw is not what is under test.
                    std::string dir;
                    double ms = 0, every = 50;
                    in >> dir >> ms >> every;
                    const double until = now_ms() + ms;
                    int k = 0;
                    while (now_ms() < until) {
                        pump(every);
                        NSView* v = g_root;
                        NSBitmapImageRep* rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
                        [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
                        NSData* png = [rep representationUsingType:NSBitmapImageFileTypePNG
                                                        properties:@{}];
                        char nm[64];
                        snprintf(nm, sizeof nm, "/%03d.png", k++);
                        [png writeToFile:[NSString stringWithUTF8String:(dir + nm).c_str()]
                              atomically:YES];
                    }
                    g_cur->note += "sampled " + std::to_string(k) + " ";
                } else if (op == "film_start") {
                    in >> g_film_dir;
                    g_film_idx = 0;
                    g_filming = true;
                } else if (op == "film_stop") {
                    g_filming = false;
                    pump(300);
                    std::lock_guard<std::mutex> lk(g_film_mu);
                    std::sort(g_film_rows.begin(), g_film_rows.end(),
                              [](auto& a, auto& b) { return std::stoi(a) < std::stoi(b); });
                    std::ofstream fr(g_film_dir + "/frames.tsv");
                    fr << "idx\tt_ms\tpresented_time\tsaturated_pct\n";
                    for (auto& r : g_film_rows)
                        fr << r << "\n";
                    g_cur->note += "filmed " + std::to_string(g_film_rows.size()) + " of " +
                                   std::to_string(g_film_idx) + " frames ";
                    g_film_rows.clear();
                } else if (op == "snapshot") {
                    std::string n;
                    in >> n;
                    g_cur->note += shots_dir.empty() ? std::string("snapshot: no --shots-dir ")
                                                     : snapshot(shots_dir + "/" + n + ".png");
                } else if (op == "set_param") {
                    double id, v;
                    in >> id >> v;
                    if (measure_midi)
                        schedule_midi_param((uint32_t)id, v);
                    else
                        pl->set_param((uint32_t)id, v);
                    pump(50);
                }
            }
        }
        begin("idle_end");
        pump(2000);
        std::string state_note;
        bool state_ok = false;
        auto observe_state = [&]() {
            begin("state");
            state_ok = check_state(pl.get(), &state_note);
            g_cur->note += state_note;
        };
        if (!measure_midi)
            observe_state();
        const std::string loaded_images = loaded_plugin_images();
        // The final close is a step like any other, followed by an observation window: a layer
        // the editor leaves drawing shows up here as drawables_no_window and presents.
        begin("final_close");
        if (g_editor_open)
            g_cur->close_ms = close_editor_now(pl.get());
        for (int d = 0; d < 5; ++d)
            @autoreleasepool {
                pump(100);
            }
        // Retention after the final close: the editor's CAMetalLayers still alive once teardown has
        // settled. A layer can take a while to die after a close, so the count is polled every
        // 100 ms until it is 0, for up to 2 s after the close: only a layer alive at 2 s counts.
        int final_layers = layers_alive_now();
        double final_settle_ms = 500;
        while (final_layers > 0 && final_settle_ms < 2000) {
            @autoreleasepool {
                pump(100);
            }
            final_settle_ms += 100;
            final_layers = layers_alive_now();
        }
        // Freeze the MIDI extent only after the final-close block has joined. This keeps the
        // last completed block in both the step counters and the continuous MIDI stream.
        stop_audio();
        finish();
        if (measure_midi) {
            {
                std::lock_guard<std::mutex> lk(g_block_mu);
                // The state round-trip makes its own wall-clock parameter changes.
                midi_capture_end = g_blocks.size();
                if (!replay_param_frames.empty() && midi_param_index != replay_param_frames.size())
                    g_midi_complete = false;
            }
            observe_state();
            finish();
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_cur = nullptr; // hooks stop recording into steps
        }
        if (g_window)
            [g_window orderOut:nil];
        stop_audio();
        if (!wav.empty() && !write_wav(wav, out_l, out_r, (int)rate))
            return 5;

        // RMS over everything after the first 0.5 s.
        double acc = 0;
        size_t cnt = 0;
        for (size_t i = (size_t)(rate * 0.5); i < out_l.size(); ++i) {
            acc += out_l[i] * out_l[i] + out_r[i] * out_r[i];
            cnt += 2;
        }
        const double rms_db = cnt ? 10.0 * std::log10(acc / cnt + 1e-20) : -200;
        double acc_c = 0;
        size_t cnt_c = 0;
        for (size_t i = (size_t)(rate * 0.5); i < std::min(out_l.size(), (size_t)(rate * 2.0));
             ++i) {
            acc_c += out_l[i] * out_l[i] + out_r[i] * out_r[i];
            cnt_c += 2;
        }
        const double rms_closed_db = cnt_c ? 10.0 * std::log10(acc_c / cnt_c + 1e-20) : -200;
        // The probe clock time the first audio block started: with the event spans, it places
        // every input event on the output WAV's timeline (sample = (t - audio_start) * rate).
        double audio_start_ms = -1;
        {
            std::lock_guard<std::mutex> lk(g_block_mu);
            if (!g_blocks.empty())
                audio_start_ms = g_blocks.front().t_ms;
        }
        rusage ru{};
        getrusage(RUSAGE_SELF, &ru);
        const double refresh_hz = [NSScreen mainScreen].maximumFramesPerSecond > 0
                                      ? (double)[NSScreen mainScreen].maximumFramesPerSecond
                                      : 60.0;
        // One instant on every clock, so probe times can be placed on a trace's timeline.
        const double clk_probe_ms = now_ms();
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        const unsigned long long clk_mach = mach_absolute_time() * tb.numer / tb.denom;
        const unsigned long long clk_mono = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        const unsigned long long clk_raw = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        const unsigned long long clk_up = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

        Json j;
        j.obj();
        j.integer("schema_version", 2);
        j.boolean("attach_ok", attach_ok).boolean("check_frames", g_check_frames);
        j.str("plugin", pl->name()).str("format", format).str("bundle", bundle);
        j.num("rate", rate, 1).integer("block", block).num("load_ms", load_ms, 2);
        j.num("latency_samples", latency, 1).num("editor_open_ms", editor_open_ms, 2);
        const Plugin::BusLayout layout = pl->bus_layout();
        if (layout.audio_out >= 0) {
            j.obj("bus_layout")
                .integer("audio_in", layout.audio_in)
                .integer("audio_out", layout.audio_out)
                .integer("note_in", layout.note_in)
                .integer("note_out", layout.note_out);
            j.arr("audio_inputs");
            for (uint32_t channels : layout.audio_inputs)
                j.integer(nullptr, channels);
            j.end_arr().arr("audio_outputs");
            for (uint32_t channels : layout.audio_outputs)
                j.integer(nullptr, channels);
            j.end_arr().end_obj();
        }
        auto write_midi = [&](const MidiRec& m) {
            j.arr()
                .integer(nullptr, (long long)(m.block * block + m.ev.offset))
                .integer(nullptr, m.ev.port)
                .str(nullptr, m.ev.kind);
            for (double value : m.ev.data)
                j.real(nullptr, value);
            j.end_arr();
        };
        if (layout.midi_only()) {
            j.integer("midi_frames", (long long)(*midi_capture_end * block))
                .boolean("midi_complete", g_midi_complete)
                .arr("midi_input_dialects");
            for (const std::string& dialect : pl->midi_input_dialects())
                j.str(nullptr, dialect);
            j.end_arr().arr("midi_param_changes");
            for (const MidiParam& change : midi_param_changes) {
                j.arr().integer(nullptr, (long long)change.frame).integer(nullptr, change.id);
                j.real(nullptr, change.value).end_arr();
            }
            j.end_arr().arr("midi_out");
            for (const MidiRec& m : g_midi)
                write_midi(m);
            j.end_arr();
        }
        j.num("editor_first_frame_ms", first_frame_ms, 2).str("editor", editor_note);
        j.num("output_rms_db", rms_db, 2).num("output_rms_db_editor_closed", rms_closed_db, 2);
        j.boolean("state_ok", state_ok).str("state", state_note);
        j.integer("max_rss_bytes", (long long)ru.ru_maxrss).str("loaded_images", loaded_images);
        j.arr("preloaded");
        for (const std::string& lib : preloaded)
            j.str(nullptr, lib);
        j.end_arr().arr("preload_failed");
        for (const std::string& lib : preload_failed)
            j.str(nullptr, lib);
        j.end_arr();
        j.boolean("footprint_detail_requested", g_footprint_detail);
        // Every image added from the start of the plug-in load: path, ms after load start, ms
        // since the previous add, and whether it was added during load() (before the editor).
        j.arr("image_loads");
        {
            double prev = t_load0;
            for (auto& [path, t] : g_image_adds) {
                j.arr().str(nullptr, path).num(nullptr, t - t_load0, 3).num(nullptr, t - prev, 3);
                j.boolean(nullptr, t <= t_load_end).end_arr();
                prev = t;
            }
        }
        j.end_arr();
        j.integer("attach_frames", attach_frames)
            .num("editor_first_content_ms", first_content_ms, 2);
        j.str("first_content_via", first_content_via).num("refresh_hz", refresh_hz, 1);
        j.num("backing_scale", g_window ? (double)g_window.backingScaleFactor : 0.0, 1);
        j.num("audio_start_ms", audio_start_ms, 3);
        j.obj("rt_audio").boolean("requested", rt_audio).boolean("applied", rt_audio && rt_applied);
        j.integer("kr", rt_kr).end_obj();
        struct BlockOverruns {
            long long total = 0, waiting = 0;

            void count(const BlockRec& b) {
                if (b.dur_ms > g_budget_ms) {
                    ++total;
                    // A block that spent under half its wall time on CPU mostly waited.
                    waiting += b.cpu_ms < 0.5 * b.dur_ms;
                }
            }
        };
        {
            long long errors = 0;
            BlockOverruns overruns;
            std::lock_guard<std::mutex> lk(g_block_mu);
            // The run-wide tally includes startup and the measurement gaps between steps.
            for (const auto& b : g_blocks) {
                errors += !b.ok;
                overruns.count(b);
            }
            j.integer("render_errors", errors).integer("block_count", (long long)g_blocks.size());
            j.integer("blocks_over_budget", overruns.total)
                .integer("blocks_over_budget_waiting", overruns.waiting);
            j.integer("view_tree_walks", g_view_tree_walks);
            j.integer("layers_alive_after_final_close", final_layers)
                .num("final_close_settle_ms", final_settle_ms, 0);
        }
        j.obj("clock").num("probe_ms", clk_probe_ms, 6).integer("mach_ns", (long long)clk_mach);
        j.integer("monotonic_ns", (long long)clk_mono)
            .integer("monotonic_raw_ns", (long long)clk_raw);
        j.integer("uptime_raw_ns", (long long)clk_up).end_obj();
        j.arr("steps");
        for (size_t i = 0; i < g_steps.size(); ++i) {
            const Step& s = g_steps[i];
            std::vector<double> gaps, ev = s.event_ms, bl, bl_cpu, intervals, ft;
            int metal_presented_time = 0, metal_handler_time = 0;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                for (auto& u : g_screen_updates)
                    if (u.first >= s.start_ms && u.first < s.end_ms) {
                        ft.push_back(u.first);
                        // How each Metal update was timed: by the compositor's presentedTime, or
                        // by the presented handler's call (an off-screen window gets no time).
                        if (u.second < -2.0)
                            ++metal_presented_time;
                        else if (u.second < -1.5)
                            ++metal_handler_time;
                    }
            }
            std::sort(ft.begin(), ft.end());
            for (size_t k = 1; k < ft.size(); ++k)
                intervals.push_back(ft[k] - ft[k - 1]);
            int presents_after_end = 0;
            for (double t : s.presents)
                presents_after_end += t > s.end_ms;
            int render_errors = 0;
            for (size_t k = 1; k < s.drawables.size(); ++k)
                gaps.push_back(s.drawables[k] - s.drawables[k - 1]);
            BlockOverruns overruns;
            {
                std::lock_guard<std::mutex> lk(g_block_mu);
                for (auto& b : g_blocks)
                    if (b.t_ms >= s.start_ms && b.t_ms < s.end_ms) {
                        bl.push_back(b.dur_ms);
                        bl_cpu.push_back(b.cpu_ms);
                        render_errors += !b.ok;
                        overruns.count(b);
                    }
            }
            double evt = 0;
            for (double e : ev)
                evt += e;
            int close_presents = 0;
            for (size_t k = 1; k < s.presents.size(); ++k)
                if (s.presents[k] - s.presents[k - 1] < 500.0 / refresh_hz)
                    ++close_presents;
            j.obj().str("name", s.name).num("duration_ms", s.end_ms - s.start_ms, 1);
            j.integer("frames", (long long)s.drawables.size());
            j.num("frame_gap_p50", pct(gaps, .5), 2).num("frame_gap_p95", pct(gaps, .95), 2);
            j.num("frame_gap_max", gaps.empty() ? 0 : *std::max_element(gaps.begin(), gaps.end()),
                  2);
            j.integer("events", (long long)ev.size()).num("event_ms_total", evt, 2);
            j.num("event_ms_p50", pct(ev, .5), 2);
            j.num("event_ms_max", ev.empty() ? 0 : *std::max_element(ev.begin(), ev.end()), 2);
            j.integer("inval_full", s.inval_full).integer("inval_partial", s.inval_partial);
            j.num("frames_per_event", ev.empty() ? 0.0 : (double)s.drawables.size() / ev.size(), 2);
            j.integer("audio_blocks", (long long)bl.size()).num("block_ms_p50", pct(bl, .5));
            j.num("block_ms_p99", pct(bl, .99));
            j.num("block_ms_max", bl.empty() ? 0 : *std::max_element(bl.begin(), bl.end()));
            j.integer("blocks_over_budget", overruns.total)
                .integer("blocks_over_budget_waiting", overruns.waiting);
            j.integer("render_errors", render_errors).integer("block_count", (long long)bl.size());
            // Step slices retain the continuous sample clock. The full stream above also keeps
            // startup and measurement-gap events that have no named step.
            if (layout.midi_only()) {
                size_t first = 0;
                while (first < *midi_capture_end && g_blocks[first].t_ms < s.start_ms)
                    ++first;
                size_t end = first;
                while (end < *midi_capture_end && g_blocks[end].t_ms < s.end_ms)
                    ++end;
                j.integer("midi_begin_frame", (long long)(first * block))
                    .integer("midi_end_frame", (long long)(end * block))
                    .arr("midi_out");
                for (const MidiRec& m : g_midi)
                    if (m.block >= first && m.block < end)
                        write_midi(m);
                j.end_arr();
            }
            // Percentiles of an empty sample are left out, never written as 0: a step with no
            // audio blocks, fewer than two screen updates or no CPU frame has no such value.
            if (!bl_cpu.empty())
                j.num("block_cpu_ms_p99", pct(bl_cpu, .99))
                    .num("block_cpu_ms_p50", pct(bl_cpu, .5));
            j.integer("frame_count", (long long)ft.size());
            if (!intervals.empty())
                j.num("frame_interval_ms_p50", pct(intervals, .5), 2)
                    .num("frame_interval_ms_p95", pct(intervals, .95), 2);
            if (!s.cpu_frame_ms.empty()) {
                std::vector<double> cf = s.cpu_frame_ms;
                j.num("cpu_frame_ms_p95", pct(cf, .95), 3);
            }
            j.integer("presents_after_end", presents_after_end);
            j.integer("metal_updates_presented_time", metal_presented_time)
                .integer("metal_updates_handler_time", metal_handler_time);
            j.num("cpu_ms", (s.cpu_end_user_ms + s.cpu_end_sys_ms) - (s.cpu_user_ms + s.cpu_sys_ms),
                  1);
            j.integer("transaction_presents", s.transaction_presents);
            j.integer("cpu_contents", s.cpu_contents)
                .integer("cpu_draws", s.cpu_draws)
                .num("cpu_draw_ms", s.cpu_draw_ms, 2);
            j.integer("drawables_in_handler", s.drawables_in_handler);
            j.integer("drawables_no_window", s.drawables_no_window);
            j.integer("presents_in_handler", s.presents_in_handler);
            j.integer("presents", (long long)s.presents.size());
            j.integer("presents_within_half_refresh", close_presents);
            j.integer("watch_frames", s.watch_frames).integer("watch_changed", s.watch_changed);
            j.arr("resize_step_frames");
            for (int fr : s.resize_step_frames)
                j.integer(nullptr, fr);
            j.end_arr().arr("resize_step_main_ms");
            for (double e : s.resize_step_main_ms)
                j.num(nullptr, e, 2);
            j.end_arr().arr("resize_results");
            for (const std::string& r : s.resize_results)
                j.str(nullptr, r);
            j.end_arr().obj("params_changed");
            for (auto& [id, bv] : s.changed)
                j.arr(std::to_string(id).c_str())
                    .num(nullptr, bv.first, 6)
                    .num(nullptr, bv.second, 6)
                    .end_arr();
            j.end_obj().num("start_ms", s.start_ms, 3).num("end_ms", s.end_ms, 3);
            j.arr("event_spans");
            for (size_t k = 0; k < s.event_ms.size() && k < s.event_start_ms.size(); ++k)
                j.arr()
                    .num(nullptr, s.event_start_ms[k], 3)
                    .num(nullptr, s.event_ms[k], 3)
                    .end_arr();
            j.end_arr().arr("ops");
            for (const std::string& o : s.ops)
                j.str(nullptr, o);
            j.end_arr()
                .num("close_ms", s.close_ms, 3)
                .num("footprint_end_mb", s.footprint_end_mb, 2);
            j.num("gfx_dirty_mb", s.gfx_dirty_mb, 2)
                .num("gfx_reclaimable_mb", s.gfx_reclaimable_mb, 2)
                .str("gfx_status", s.gfx_status);
            j.str("note", s.note).end_obj();
        }
        auto frames = [&](int gen) {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_open_frames.find(gen);
            return it == g_open_frames.end() ? OpenFrames{} : it->second;
        };
        j.end_arr().arr("reopens");
        for (const auto& r : g_reopens) {
            const OpenFrames of = frames(r.gen);
            j.obj().integer("index", r.index).boolean("ok", r.ok).boolean("attach_ok", r.attach_ok);
            j.num("attached_ms", r.attached_ms, 2).num("first_content_ms", r.first_content_ms, 2);
            j.str("first_content_via", r.first_content_via)
                .integer("attach_frames", r.attach_frames);
            j.num("footprint_after_close_mb", r.footprint_after_close_mb, 2);
            j.integer("layers_alive_after_close", r.layers_alive_after_close);
            j.integer("frames_expected", of.expected).integer("frames_observed", of.observed);
            j.integer("frames_unreadable", of.unreadable).end_obj();
        }
        {
            const OpenFrames of = open_gen >= 0 ? frames(open_gen) : OpenFrames{};
            j.end_arr().obj("opens_frames").integer("frames_expected", of.expected);
            j.integer("frames_observed", of.observed).integer("frames_unreadable", of.unreadable);
            j.end_obj();
        }
        j.arr("checked_frames");
        {
            std::lock_guard<std::mutex> lk(g_checked_mu);
            std::sort(g_checked.begin(), g_checked.end(),
                      [](const CheckedFrame& a, const CheckedFrame& b) { return a.t < b.t; });
            for (const auto& c : g_checked) {
                j.obj().num("t", c.t, 3).str("step", c.step).integer("w", (long long)c.w);
                j.integer("h", (long long)c.h).boolean("uniform", c.uniform);
                j.boolean("in_window", c.in_window).num("nondominant_pct", c.nondominant_pct, 2);
                j.str("thumb", c.thumb).end_obj();
            }
        }
        j.end_arr().end_obj();
        j.out += '\n';
        if (!write_file(out, j.out.data(), j.out.size()))
            return 5;
        pl->shutdown();
        return editor && !attach_ok ? 4 : 0;
    }
}
