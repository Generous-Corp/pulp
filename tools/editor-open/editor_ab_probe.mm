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
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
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

// ── per-step record ──────────────────────────────────────────────────────────
// Steps are created and closed on the main thread. Hooks that can run on a renderer's own
// thread (nextDrawable, presentDrawable:, presented handlers) touch a step only under g_mu and
// never touch AppKit; the main thread reads those fields under g_mu while the editor is open.
struct Step {
    std::string name;
    double start_ms = 0, end_ms = 0;
    std::vector<double> drawables; // g_mu
    int inval_full = 0, inval_partial = 0;
    std::vector<double> event_ms;
    std::vector<double> event_start_ms; // probe clock; see "clock" to map into a trace
    std::map<uint32_t, std::pair<double, double>> changed;
    std::string note;
    double cpu_user_ms = 0, cpu_sys_ms = 0;         // process CPU when the step started
    double cpu_end_user_ms = 0, cpu_end_sys_ms = 0; // and when it ended
    int transaction_presents = 0;                   // presentsWithTransaction set to YES (g_mu)
    int cpu_draws = 0;
    double cpu_draw_ms = 0;       // drawRect: calls in the editor (CPU-drawn editors)
    int drawables_in_handler = 0; // nextDrawable while an injected input event is being handled
    int drawables_no_window = 0;  // nextDrawable from a layer in no window (never composited)
    int presents_in_handler = 0;  // -present while an injected input event is being handled
    std::vector<double> presents; // -present call times (g_mu)
    int watch_frames = 0,
        watch_changed = 0; // watch op: frames seen and frames whose content changed
    std::vector<std::string> resize_results; // one per resize request: ok, rejected, unsupported
    std::vector<int> resize_step_frames;     // frames painted after each performed resize
    std::vector<double> resize_step_main_ms; // main-thread time of each performed resize
    std::vector<std::string> ops;            // script ops run in this step
};
std::mutex g_mu;
std::deque<Step> g_steps;
Step* g_cur = nullptr; // g_mu for readers off the main thread; null once the run has ended
NSView* g_root = nil;
NSWindow* g_window = nil;
size_t cur_drawables() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_cur ? g_cur->drawables.size() : 0;
}

// ── audio thread record ─────────────────────────────────────────────────────
struct BlockRec {
    double t_ms;
    double dur_ms;
    double cpu_ms; // audio thread CPU time inside process(); wall far above it means waiting
    bool ok;       // false: the plug-in reported the block failed
};
std::mutex g_block_mu;
std::vector<BlockRec> g_blocks;
std::atomic<bool> g_audio_run{false};
double g_budget_ms = 0;

// ── opens ────────────────────────────────────────────────────────────────────
// Every editor open and every close bumps the generation. A frame, presented callback or
// content reading carries the generation it was registered under and is dropped, or kept with
// its own open, when it completes after the editor it belongs to has closed or reopened.
std::atomic<int> g_gen{0};
struct OpenFrames {
    int expected = 0;   // presents from an in-window layer while this open was current
    int observed = 0;   // of those, read back
    int unreadable = 0; // of those, the readback failed or the pixel format is not read
};
std::map<int, OpenFrames> g_open_frames; // by generation (g_mu)
std::atomic<int> g_open_inwin_drawables{0};
// First content of the current open: time, how it was seen, and the open it belongs to (g_mu).
struct Content {
    int gen = -1;
    double at = -1;
    std::string via;
} g_content;
void note_content(double at, const char* via, int gen) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_content.gen == gen && g_content.at < 0) {
        g_content.at = at;
        g_content.via = via;
    }
}

// ── swizzles ─────────────────────────────────────────────────────────────────
IMP g_orig_nd = nullptr, g_orig_snd = nullptr, g_orig_sndr = nullptr;
// Snapshots: while g_capture_next is set, the next drawable the editor asks for is kept so its
// texture (the presented frame) can be read back. framebufferOnly is cleared so it can be copied.
bool g_capture_next = false; // g_mu
id g_captured = nil;         // g_mu
// Film: while on, every drawable the editor takes is read back once it has been presented, so a
// frame that presents for one vsync (a cleared canvas before its redraw) is caught.
std::atomic<bool> g_filming{false};
void film_frame(id<MTLDrawable> d, int idx, double t_ms);
std::atomic<int> g_film_idx{0};
bool g_in_handler = false; // an injected input event (or resize step) is being dispatched (main)
int g_attach_frames = -1;  // drawables taken while the editor is created and attached (g_mu)
IMP g_orig_present = nullptr;
std::once_flag g_present_once;
// Dawn presents with -[MTLCommandBuffer presentDrawable:]; the command buffer class is private,
// so the hook goes on whichever class defines that method for this device's command buffers.
// First content: the open's first frame that shows something (the same blank test the frame
// gates use), from a layer in the window, timed at the presentDrawable: call that put it on
// screen; or, for an editor that draws on the CPU, at the end of the first drawRect: whose
// rendering is not blank. Seeking runs from editor creation until it is found.
std::atomic<bool> g_seek_content{false};
const void* kPresentTimeKey = &kPresentTimeKey;
const void* kPresentCountedKey = &kPresentCountedKey;
const void* kCheckGenKey = &kCheckGenKey;
void probe_present(id self, SEL sel, id drawable) {
    const double t = now_ms();
    if (drawable) {
        objc_setAssociatedObject(drawable, kPresentTimeKey, @(t),
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        if (NSNumber* g = objc_getAssociatedObject(drawable, kCheckGenKey)) {
            objc_setAssociatedObject(drawable, kPresentCountedKey, @YES,
                                     OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            std::lock_guard<std::mutex> lk(g_mu);
            g_open_frames[g.intValue].expected++;
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cur) {
            g_cur->presents.push_back(t);
            if ([NSThread isMainThread] && g_in_handler)
                g_cur->presents_in_handler++;
        }
    }
    reinterpret_cast<void (*)(id, SEL, id)>(g_orig_present)(self, sel, drawable);
}
void hook_present(id<MTLDevice> dev) {
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    for (Class k = object_getClass(cb); k; k = class_getSuperclass(k)) {
        unsigned n = 0;
        Method* ms = class_copyMethodList(k, &n);
        Method found = nullptr;
        for (unsigned i = 0; i < n; ++i)
            if (method_getName(ms[i]) == @selector(presentDrawable:))
                found = ms[i];
        free(ms);
        if (found) {
            // Publish the original before swapping, so a present racing the swap on another
            // thread never calls through an unset pointer.
            g_orig_present = method_getImplementation(found);
            method_setImplementation(found, (IMP)probe_present);
            break;
        }
    }
}
void watch_frame(id<MTLDrawable> d, int watch_gen);
void content_frame(id<MTLDrawable> d, int gen);
std::atomic<bool> g_watching{false};
std::atomic<int> g_watch_gen{0};
// --check-frames: every presented frame is read back once it is on screen and recorded with
// its size, whether it is a uniform fill, and a 32x24 luminance thumbnail, so empty frames,
// one-frame flashes and size pops can be found afterwards. It costs a readback per frame, so it
// belongs in a run of its own, never in one whose timings are compared.
// Every CAMetalLayer the editor took a drawable from, held weakly (g_mu): those still alive after
// the editor closed are layers the plug-in leaked.
NSHashTable* g_layers = nil;
bool g_check_frames = false;
bool under_root(NSView* v);
void check_frame(id<MTLDrawable> d, double t, std::string step, bool in_window, int gen);
// Whether a layer is composited: its hosting view (the first layer up the tree whose delegate is
// a view) sits under the probe window's content view. A frame presented by a layer in no window
// reaches no screen; it is counted, but not judged as something a user saw. Main thread only.
// A layer-hosting view (one that sets its own layer) is not that layer's delegate, so when the
// delegate walk finds no view, the window's view tree is searched for a view whose layer is the
// layer or one of its superlayers. A per-frame tree walk would tax only editors whose layers have
// no view delegate, and the probe must cost both sides the same, so answers are cached per layer:
// a hit holds for the rest of the open (g_gen changes on every open and close, so a layer that
// went away is never answered from a stale entry); a miss is re-checked when the probe has
// attached or resized the editor since (g_tree_rev), and otherwise at most every 250 ms, so a
// layer drawing before its view is parented is still found once it is. Main thread only.
struct HostedEntry {
    int gen = -1, rev = -1;
    bool hosted = false;
    double at = 0;
};
std::map<void*, HostedEntry> g_hosted_by_tree;
int g_tree_rev = 0;        // bumped after the probe attaches or resizes an editor (main thread)
int g_view_tree_walks = 0; // how often the fallback searched the view tree (main thread)
bool view_tree_hosts(NSView* v, NSSet* chain) {
    if (v.layer && [chain containsObject:v.layer])
        return true;
    for (NSView* c in v.subviews)
        if (view_tree_hosts(c, chain))
            return true;
    return false;
}
bool layer_in_window(CALayer* layer) {
    NSMutableSet* chain = [NSMutableSet set];
    for (CALayer* l = layer; l; l = l.superlayer) {
        id del = l.delegate;
        if ([del isKindOfClass:[NSView class]]) {
            NSView* v = (NSView*)del;
            return v.window != nil && v.window == g_window && under_root(v);
        }
        [chain addObject:l];
    }
    if (g_root == nil || g_root.window != g_window)
        return false;
    const int gen = g_gen;
    const double t = now_ms();
    HostedEntry& e = g_hosted_by_tree[(__bridge void*)layer];
    if (e.gen == gen && (e.hosted || (e.rev == g_tree_rev && t - e.at < 250)))
        return e.hosted;
    ++g_view_tree_walks;
    e = {gen, g_tree_rev, view_tree_hosts(g_root, chain), t};
    return e.hosted;
}
// What the main thread last saw of each layer, for drawables taken on other threads: whether it
// was in the window, and under which open (g_mu). Refreshed on every pump.
std::map<void*, std::pair<int, bool>> g_layer_in_window;
enum class InWin { no, yes, unknown };
void refresh_layer_cache() {
    NSArray* layers = nil;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        layers = g_layers ? [g_layers allObjects] : nil;
    }
    if (!layers.count)
        return;
    const int gen = g_gen;
    std::vector<std::pair<void*, bool>> seen;
    for (CALayer* l in layers)
        seen.push_back({(__bridge void*)l, layer_in_window(l)});
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& [ptr, in] : seen)
        g_layer_in_window[ptr] = {gen, in};
}
id probe_next_drawable(id self, SEL sel) {
    const bool main = [NSThread isMainThread];
    const int gen = g_gen;
    InWin iw = InWin::unknown;
    if (main)
        iw = layer_in_window((CALayer*)self) ? InWin::yes : InWin::no;
    std::string step_name = "open";
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (main) {
            g_layer_in_window[(__bridge void*)self] = {gen, iw == InWin::yes};
        } else if (auto it = g_layer_in_window.find((__bridge void*)self);
                   it != g_layer_in_window.end() && it->second.first == gen) {
            iw = it->second.second ? InWin::yes : InWin::no;
        }
        if (!g_layers)
            g_layers = [NSHashTable weakObjectsHashTable];
        [g_layers addObject:self];
        if (g_cur) {
            step_name = g_cur->name;
            g_cur->drawables.push_back(now_ms());
            if (main && g_in_handler)
                g_cur->drawables_in_handler++;
            if (iw == InWin::no)
                g_cur->drawables_no_window++;
        }
        if (g_attach_frames >= 0)
            g_attach_frames++;
    }
    if (iw == InWin::yes)
        g_open_inwin_drawables++;
    bool capture;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        capture = g_capture_next;
    }
    if ((g_watching || g_seek_content || g_check_frames || capture || g_filming) &&
        ((CAMetalLayer*)self).framebufferOnly)
        ((CAMetalLayer*)self).framebufferOnly = NO;
    id d = reinterpret_cast<id (*)(id, SEL)>(g_orig_nd)(self, sel);
    if (!d)
        return d;
    if (!g_orig_present) {
        id<MTLDevice> dev = ((CAMetalLayer*)self).device;
        std::call_once(g_present_once, [&] { hook_present(dev); });
    }
    if (capture) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_capture_next) {
            g_captured = d;
            g_capture_next = false;
        }
    }
    if (g_watching) {
        const int wg = g_watch_gen;
        [(id<MTLDrawable>)d addPresentedHandler:^(id<MTLDrawable> dd) {
          watch_frame(dd, wg);
        }];
    }
    if (g_seek_content && iw == InWin::yes)
        [(id<MTLDrawable>)d addPresentedHandler:^(id<MTLDrawable> dd) {
          content_frame(dd, gen);
        }];
    if (g_check_frames) {
        const double t = now_ms();
        const bool in_window = iw == InWin::yes;
        if (in_window)
            objc_setAssociatedObject(d, kCheckGenKey, @(gen), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        [(id<MTLDrawable>)d addPresentedHandler:^(id<MTLDrawable> dd) {
          check_frame(dd, t, step_name, in_window, gen);
        }];
    }
    if (g_filming) {
        const int idx = g_film_idx++;
        const double t = now_ms();
        [(id<MTLDrawable>)d addPresentedHandler:^(id<MTLDrawable> dd) {
          film_frame(dd, idx, t);
        }];
    }
    return d;
}
bool under_root(NSView* v) {
    for (NSView* p = v; p; p = p.superview)
        if (p == g_root)
            return true;
    return false;
}
extern bool g_sampling;
// Invalidations are counted on the main thread only: off it, walking the view tree is unsafe.
void probe_snd(NSView* self, SEL sel, BOOL flag) {
    if (flag && !g_sampling && [NSThread isMainThread] && under_root(self)) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cur)
            g_cur->inval_full++;
    }
    reinterpret_cast<void (*)(id, SEL, BOOL)>(g_orig_snd)(self, sel, flag);
}
void probe_sndr(NSView* self, SEL sel, NSRect r) {
    if (!g_sampling && [NSThread isMainThread] && under_root(self)) {
        const bool full = NSEqualRects(NSIntersectionRect(r, self.bounds), self.bounds);
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cur)
            (full ? g_cur->inval_full : g_cur->inval_partial)++;
    }
    reinterpret_cast<void (*)(id, SEL, NSRect)>(g_orig_sndr)(self, sel, r);
}
IMP g_orig_pwt = nullptr;
void probe_set_pwt(id self, SEL sel, BOOL v) {
    if (v) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cur)
            g_cur->transaction_presents++;
    }
    reinterpret_cast<void (*)(id, SEL, BOOL)>(g_orig_pwt)(self, sel, v);
}
void swizzle(Class cls, SEL sel, IMP repl, IMP* orig) {
    *orig = method_setImplementation(class_getInstanceMethod(cls, sel), repl);
}

// ── plug-in abstraction ─────────────────────────────────────────────────────
// A resize request's outcome: performed, refused by the plug-in, or not offered by it at all.
enum class Resize { ok, rejected, unsupported };
const char* resize_name(Resize r) {
    return r == Resize::ok ? "ok" : r == Resize::rejected ? "rejected" : "unsupported";
}
struct Plugin {
    virtual ~Plugin() = default;
    virtual bool load(const std::string& bundle) = 0;
    virtual std::string name() = 0;
    virtual double latency_samples() = 0;
    // Negotiate stereo I/O and start processing; false with the reason in `err`.
    virtual bool prepare(double rate, uint32_t block, std::string* err) = 0;
    // Render one block: in/out are 2 channels of `n` floats. False when the plug-in reports the
    // block failed; that block's output is not used.
    virtual bool process(float** in, float** out, uint32_t n, bool note_on, bool note_off) = 0;
    virtual std::map<uint32_t, double> params() = 0;
    virtual bool set_param(uint32_t id, double v) = 0;
    virtual NSView* open_editor(NSSize* size) = 0; // returns the view, parented by caller
    virtual bool attach_into(NSView* parent) = 0;  // CLAP parents itself
    virtual Resize resize_editor(double w, double h, std::string* note) = 0;
    virtual void close_editor() = 0;
    // State as an opaque blob, saved and restored through the format's own API.
    virtual bool save_state(std::vector<uint8_t>* blob, std::string* note) = 0;
    virtual bool load_state(const std::vector<uint8_t>& blob, std::string* note) = 0;
    // For every automatable, writable parameter: a value (in params()' domain) far from `cur`.
    virtual std::map<uint32_t, double> moved_targets(const std::map<uint32_t, double>& cur) = 0;
    virtual void shutdown() = 0;
};

#include "editor_ab_clap_au.h"

#if EDITOR_AB_WITH_VST3
#include "editor_ab_vst3.h"
#endif

// Every loaded image from a plug-in bundle (.clap, .component, .vst3) or a Vellum library, so
// a run can prove WHICH binary it measured: by path, an AU can resolve to a registered copy
// with the same component ID and version instead of the bundle asked for.
std::string loaded_plugin_images() {
    std::string out;
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; ++i) {
        const char* path = _dyld_get_image_name(i);
        if (!path)
            continue;
        const std::string sp = path;
        if (sp.find(".clap/") != std::string::npos || sp.find(".component/") != std::string::npos ||
            sp.find(".vst3/") != std::string::npos || sp.find("libvellum") != std::string::npos) {
            if (!out.empty())
                out += "|";
            out += sp;
        }
    }
    return out;
}

// ── CPU-drawn editors: count and time drawRect: on every editor view class that overrides it ──
// Each class that defines its own drawRect: gets its own trampoline bound to the implementation
// it replaced, so a subclass whose drawRect: calls super runs the superclass's original next
// (not its own again). Nested calls (that super chain) count as one draw.
std::set<Class> g_draw_hooked;
int g_draw_depth = 0;    // main thread only
bool g_sampling = false; // the probe itself is rendering the view tree; not the editor drawing
void on_cpu_draw(double ms);
void hook_class_draw(Class k, Method m) {
    const IMP orig = method_getImplementation(m);
    IMP tramp = imp_implementationWithBlock(^(NSView* view, NSRect r) {
      const bool main = [NSThread isMainThread];
      const bool outer = main && g_draw_depth == 0;
      if (main)
          ++g_draw_depth;
      const double t0 = now_ms();
      reinterpret_cast<void (*)(id, SEL, NSRect)>(orig)(view, @selector(drawRect:), r);
      if (main)
          --g_draw_depth;
      if (outer && !g_sampling)
          on_cpu_draw(now_ms() - t0);
    });
    method_setImplementation(m, tramp);
}
void hook_draw_rect(NSView* v) {
    static IMP base = class_getMethodImplementation([NSView class], @selector(drawRect:));
    // Hook every class up the chain that defines its own drawRect: (once each).
    for (Class k = object_getClass(v); k && k != [NSView class]; k = class_getSuperclass(k)) {
        if (g_draw_hooked.count(k))
            continue;
        unsigned n = 0;
        Method* ms = class_copyMethodList(k, &n);
        Method own = nullptr;
        for (unsigned i = 0; i < n; ++i)
            if (method_getName(ms[i]) == @selector(drawRect:))
                own = ms[i];
        free(ms);
        if (own && method_getImplementation(own) != base) {
            g_draw_hooked.insert(k);
            hook_class_draw(k, own);
        }
    }
    for (NSView* c2 in v.subviews)
        hook_draw_rect(c2);
}
// CPU draws of the current open (main thread): how many, when the last one ended, and whether
// the probe forced it.
int g_open_cpu_draws = 0;
double g_last_cpu_draw_end = -1;
bool g_forcing = false, g_last_cpu_draw_forced = false;
void on_cpu_draw(double ms) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cur) {
            g_cur->cpu_draws++;
            g_cur->cpu_draw_ms += ms;
        }
    }
    ++g_open_cpu_draws;
    g_last_cpu_draw_end = now_ms();
    g_last_cpu_draw_forced = g_forcing;
}
// Image loads: dyld reports each image as it is added; the gap from the previous add is that
// image's share of the plug-in's load time (mapping, binding and the previous image's work).
std::vector<std::pair<std::string, double>> g_image_adds;
bool g_track_images = false;
void on_add_image(const struct mach_header* mh, intptr_t) {
    if (!g_track_images)
        return;
    Dl_info info{};
    const char* name = dladdr(mh, &info) && info.dli_fname ? info.dli_fname : "?";
    g_image_adds.push_back({name, now_ms()});
}

// ── helpers ──────────────────────────────────────────────────────────────────
void pump(double ms);
// Copy a drawable texture to CPU as RGBA8. Returns false for formats it does not read.
bool tex_rgba_impl(id<MTLTexture> t, std::vector<uint8_t>& rgba, size_t& w, size_t& h);
bool tex_rgba(id<MTLTexture> t, std::vector<uint8_t>& rgba, size_t& w, size_t& h) {
    @autoreleasepool {
        return tex_rgba_impl(t, rgba, w, h);
    }
}
bool tex_rgba_impl(id<MTLTexture> t, std::vector<uint8_t>& rgba, size_t& w, size_t& h) {
    const MTLPixelFormat pf = t.pixelFormat;
    const bool bgra8 = pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB;
    const bool rgba8 = pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB;
    if (!bgra8 && !rgba8)
        return false;
    static id<MTLCommandQueue> q = nil;
    static std::mutex qm;
    std::lock_guard<std::mutex> lk(qm);
    if (!q)
        q = [t.device newCommandQueue];
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf
                                                                                  width:t.width
                                                                                 height:t.height
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> cpu = [t.device newTextureWithDescriptor:td];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:t toTexture:cpu];
    [be endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    w = t.width;
    h = t.height;
    rgba.resize(w * h * 4);
    [cpu getBytes:rgba.data()
        bytesPerRow:w * 4
         fromRegion:MTLRegionMake2D(0, 0, w, h)
        mipmapLevel:0];
    if (bgra8)
        for (size_t i = 0; i < w * h; ++i)
            std::swap(rgba[i * 4], rgba[i * 4 + 2]);
    for (size_t i = 0; i < w * h; ++i)
        rgba[i * 4 + 3] = 255;
    return true;
}
bool write_png(const std::string& path, std::vector<uint8_t>& rgba, size_t w, size_t h) {
    unsigned char* planes[1] = {rgba.data()};
    NSBitmapImageRep* rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:planes
                                                                    pixelsWide:w
                                                                    pixelsHigh:h
                                                                 bitsPerSample:8
                                                               samplesPerPixel:4
                                                                      hasAlpha:YES
                                                                      isPlanar:NO
                                                                colorSpaceName:NSDeviceRGBColorSpace
                                                                   bytesPerRow:w * 4
                                                                  bitsPerPixel:32];
    NSData* png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    return [png writeToFile:[NSString stringWithUTF8String:path.c_str()] atomically:YES];
}
// Watch: a content fingerprint per presented frame (every 8th pixel's luminance, quantized so
// dithering noise does not count), to tell an animating editor from a static one passively.
std::mutex g_watch_mu;
int g_watch_frames = 0, g_watch_changed = 0;
uint64_t g_watch_prev = 0;
bool g_watch_have_prev = false;
uint64_t fingerprint(const std::vector<uint8_t>& px, size_t w, size_t h, size_t stride_px) {
    uint64_t hsh = 1469598103934665603ull;
    for (size_t y = 0; y < h; y += 8)
        for (size_t x = 0; x < w; x += 8) {
            const uint8_t* q = &px[(y * stride_px + x) * 4];
            const unsigned lum = (q[0] * 54u + q[1] * 183u + q[2] * 19u) >> 8;
            hsh = (hsh ^ (lum >> 3)) * 1099511628211ull;
        }
    return hsh;
}
void watch_note(uint64_t f) {
    std::lock_guard<std::mutex> lk(g_watch_mu);
    ++g_watch_frames;
    if (g_watch_have_prev && f != g_watch_prev)
        ++g_watch_changed;
    g_watch_prev = f;
    g_watch_have_prev = true;
}
// A frame presented for a watch that has already ended is dropped.
void watch_frame(id<MTLDrawable> d, int watch_gen) {
    if (watch_gen != g_watch_gen)
        return;
    std::vector<uint8_t> px;
    size_t w = 0, h = 0;
    if (tex_rgba(((id<CAMetalDrawable>)d).texture, px, w, h) && watch_gen == g_watch_gen)
        watch_note(fingerprint(px, w, h, w));
}
// Uniform: luminance spread over a sparse grid under 16.
bool has_content(const std::vector<uint8_t>& px, size_t w, size_t h, size_t stride_px) {
    unsigned lo = 255, hi = 0;
    for (size_t y = 0; y < h; y += 8)
        for (size_t x = 0; x < w; x += 8) {
            const uint8_t* q = &px[(y * stride_px + x) * 4];
            const unsigned lum = (q[0] * 54u + q[1] * 183u + q[2] * 19u) >> 8;
            lo = std::min(lo, lum);
            hi = std::max(hi, lum);
        }
    return hi - lo >= 16;
}
// Share of a sparse pixel grid that is NOT the frame's most common colour (5 bits per
// channel). A cleared or background-only frame reads near 0 even when a few lines of chrome
// lift its luminance spread above the uniform threshold.
double nondominant_pct(const std::vector<uint8_t>& px, size_t w, size_t h, size_t stride_px) {
    std::map<uint32_t, uint32_t> hist;
    uint32_t n = 0;
    for (size_t y = 0; y < h; y += 4)
        for (size_t x = 0; x < w; x += 4) {
            const uint8_t* q = &px[(y * stride_px + x) * 4];
            ++hist[((uint32_t)(q[0] >> 3) << 10) | ((uint32_t)(q[1] >> 3) << 5) | (q[2] >> 3)];
            ++n;
        }
    uint32_t top = 0;
    for (auto& [k, c] : hist)
        top = std::max(top, c);
    return n ? 100.0 * (n - top) / n : 0.0;
}
// Blank, as the frame gates judge it: a uniform fill, or background only (under 2% of pixels
// away from the dominant colour). First content is the first frame that is not blank.
constexpr double kBackgroundOnlyPct = 2.0;
bool frame_blank(const std::vector<uint8_t>& px, size_t w, size_t h, size_t stride_px) {
    return !has_content(px, w, h, stride_px) ||
           nondominant_pct(px, w, h, stride_px) < kBackgroundOnlyPct;
}
// A presented frame of the open `gen`, from a layer that was in the window: first content if it
// is not blank. A frame finishing after its open closed is dropped.
void content_frame(id<MTLDrawable> d, int gen) {
    if (!g_seek_content || gen != g_gen)
        return;
    NSNumber* at = objc_getAssociatedObject(d, kPresentTimeKey);
    std::vector<uint8_t> px;
    size_t w = 0, h = 0;
    if (tex_rgba(((id<CAMetalDrawable>)d).texture, px, w, h) && !frame_blank(px, w, h, w))
        note_content(at ? at.doubleValue : now_ms(), "metal", gen);
}
// The editor's view tree as the CPU draws it, rendered by the probe; true if blank or unreadable.
bool root_blank() {
    if (!g_root || NSIsEmptyRect(g_root.bounds))
        return true;
    g_sampling = true;
    NSBitmapImageRep* rep = [g_root bitmapImageRepForCachingDisplayInRect:g_root.bounds];
    [g_root cacheDisplayInRect:g_root.bounds toBitmapImageRep:rep];
    g_sampling = false;
    if (!rep || rep.bitsPerPixel != 32 || rep.isPlanar || !rep.bitmapData)
        return true;
    std::vector<uint8_t> px((size_t)rep.bytesPerRow * rep.pixelsHigh);
    memcpy(px.data(), rep.bitmapData, px.size());
    return frame_blank(px, rep.pixelsWide, rep.pixelsHigh, rep.bytesPerRow / 4);
}

struct CheckedFrame {
    double t;
    std::string step;
    size_t w, h;
    bool uniform;
    bool in_window;
    double nondominant_pct; // pixels whose 5-bit colour differs from the most common one
    std::string thumb;      // 32x24 luminance, hex
};
std::mutex g_checked_mu;
std::vector<CheckedFrame> g_checked;
// Every presented frame is read back. One from an in-window layer counts toward its open's
// expected frames (if presentDrawable: did not already count it) and then observed or
// unreadable: a failed readback is never silently dropped.
void check_frame(id<MTLDrawable> d, double t, std::string step, bool in_window, int gen) {
    std::vector<uint8_t> px;
    size_t w = 0, h = 0;
    const bool read = tex_rgba(((id<CAMetalDrawable>)d).texture, px, w, h);
    if (in_window) {
        const bool counted = objc_getAssociatedObject(d, kPresentCountedKey) != nil;
        std::lock_guard<std::mutex> lk(g_mu);
        OpenFrames& of = g_open_frames[gen];
        if (!counted)
            of.expected++;
        (read ? of.observed : of.unreadable)++;
    }
    if (!read)
        return;
    constexpr int TW = 32, TH = 24;
    static const char* hex = "0123456789abcdef";
    std::string thumb;
    thumb.reserve(TW * TH * 2);
    for (int ty = 0; ty < TH; ++ty)
        for (int tx = 0; tx < TW; ++tx) {
            const size_t x0 = tx * w / TW, x1 = std::max(x0 + 1, (tx + 1) * w / TW);
            const size_t y0 = ty * h / TH, y1 = std::max(y0 + 1, (ty + 1) * h / TH);
            unsigned long acc = 0, n = 0;
            for (size_t y = y0; y < y1; y += 2)
                for (size_t x = x0; x < x1; x += 2) {
                    const uint8_t* q = &px[(y * w + x) * 4];
                    acc += (q[0] * 54u + q[1] * 183u + q[2] * 19u) >> 8;
                    ++n;
                }
            const unsigned v = n ? (unsigned)(acc / n) : 0;
            thumb += hex[v >> 4];
            thumb += hex[v & 15];
        }
    const double nd = nondominant_pct(px, w, h, w);
    std::lock_guard<std::mutex> lk(g_checked_mu);
    g_checked.push_back(
        {t, std::move(step), w, h, !has_content(px, w, h, w), in_window, nd, std::move(thumb)});
}
std::string g_film_dir;
std::mutex g_film_mu;
std::vector<std::string> g_film_rows;
// One filmed frame: saturated-pixel share (plots, bars and curves are usually saturated; chrome is
// not), written as a row, plus the frame itself as PNG.
void film_frame(id<MTLDrawable> d, int idx, double t_ms) {
    std::vector<uint8_t> px;
    size_t w = 0, h = 0;
    if (!tex_rgba(((id<CAMetalDrawable>)d).texture, px, w, h))
        return;
    size_t sat = 0;
    for (size_t i = 0; i < w * h; ++i) {
        const int r = px[i * 4], g = px[i * 4 + 1], b = px[i * 4 + 2];
        if (std::max({r, g, b}) - std::min({r, g, b}) > 60)
            ++sat;
    }
    char name[64];
    snprintf(name, sizeof name, "/%03d.png", idx);
    write_png(g_film_dir + name, px, w, h);
    char row[160];
    snprintf(row, sizeof row, "%d\t%.1f\t%.3f\t%.4f", idx, t_ms, d.presentedTime,
             100.0 * sat / (w * h));
    std::lock_guard<std::mutex> lk(g_film_mu);
    g_film_rows.push_back(row);
}
void force_repaint(NSView* v) {
    [v setNeedsDisplay:YES];
    for (NSView* c in v.subviews)
        force_repaint(c);
}
// Repaint the editor, keep the frame it presents, and write it as PNG. Returns a note.
std::string snapshot_impl(const std::string& path);
// The script runs inside main()'s one autorelease pool; without a pool of its own every snapshot
// would keep its command buffer and readback texture (a full frame) until the probe exits.
std::string snapshot(const std::string& path) {
    @autoreleasepool {
        return snapshot_impl(path);
    }
}
std::string snapshot_impl(const std::string& path) {
    if (!g_root)
        return "snapshot: no editor ";
    auto captured = [] {
        std::lock_guard<std::mutex> lk(g_mu);
        return g_captured != nil;
    };
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_captured = nil;
        g_capture_next = true;
    }
    const double until = now_ms() + 1500;
    force_repaint(g_root);
    while (!captured() && now_ms() < until) {
        pump(16);
        if (!captured())
            force_repaint(g_root);
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_capture_next = false;
    }
    pump(150); // let the captured frame finish rendering and present
    id<CAMetalDrawable> d;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        d = g_captured;
        g_captured = nil;
    }
    if (!d)
        return "snapshot: no frame ";
    id<MTLTexture> t = d.texture;
    const MTLPixelFormat pf = t.pixelFormat;
    const bool bgra8 = pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB;
    const bool rgba8 = pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB;
    const bool rgba16f = pf == MTLPixelFormatRGBA16Float;
    if (!bgra8 && !rgba8 && !rgba16f)
        return "snapshot: pixel format " + std::to_string((int)pf) + " ";
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf
                                                                                  width:t.width
                                                                                 height:t.height
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    id<MTLDevice> dev = t.device;
    id<MTLTexture> cpu = [dev newTextureWithDescriptor:td];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:t toTexture:cpu];
    [be endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const size_t w = t.width, h = t.height;
    std::vector<uint8_t> rgba(w * h * 4);
    if (rgba16f) {
        std::vector<__fp16> px(w * h * 4);
        [cpu getBytes:px.data()
            bytesPerRow:w * 8
             fromRegion:MTLRegionMake2D(0, 0, w, h)
            mipmapLevel:0];
        for (size_t i = 0; i < w * h * 4; ++i) {
            float v = std::clamp((float)px[i], 0.f, 1.f);
            rgba[i] = (uint8_t)std::lround((i % 4 == 3 ? v : std::pow(v, 1 / 2.2f)) * 255);
        }
    } else {
        [cpu getBytes:rgba.data()
            bytesPerRow:w * 4
             fromRegion:MTLRegionMake2D(0, 0, w, h)
            mipmapLevel:0];
        if (bgra8)
            for (size_t i = 0; i < w * h; ++i)
                std::swap(rgba[i * 4], rgba[i * 4 + 2]);
    }
    for (size_t i = 0; i < w * h; ++i)
        rgba[i * 4 + 3] = 255;
    unsigned char* planes[1] = {rgba.data()};
    NSBitmapImageRep* rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:planes
                                                                    pixelsWide:w
                                                                    pixelsHigh:h
                                                                 bitsPerSample:8
                                                               samplesPerPixel:4
                                                                      hasAlpha:YES
                                                                      isPlanar:NO
                                                                colorSpaceName:NSDeviceRGBColorSpace
                                                                   bytesPerRow:w * 4
                                                                  bitsPerPixel:32];
    NSData* png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    if (![png writeToFile:[NSString stringWithUTF8String:path.c_str()] atomically:YES])
        return "snapshot: write failed ";
    return "snapshot " + std::to_string(w) + "x" + std::to_string(h) + " ";
}
void pump(double ms) {
    const double until = now_ms() + ms;
    while (now_ms() < until)
        @autoreleasepool {
            [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode
                                  beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.002]];
            refresh_layer_cache();
        }
}
NSView* g_target = nil;
void mouse(NSEventType type, NSPoint ep) {
    const NSRect cr = g_window.contentView.frame;
    const NSPoint p = NSMakePoint(ep.x, cr.size.height - ep.y);
    NSEvent* e = [NSEvent
        mouseEventWithType:type
                  location:p
             modifierFlags:0
                 timestamp:[[NSProcessInfo processInfo] systemUptime]
              windowNumber:g_window.windowNumber
                   context:nil
               eventNumber:0
                clickCount:(type == NSEventTypeMouseMoved ? 0 : 1)
                  pressure:(type == NSEventTypeLeftMouseUp || type == NSEventTypeMouseMoved ? 0
                                                                                            : 1)];
    NSView* fv = g_window.contentView;
    if (type == NSEventTypeLeftMouseDown || type == NSEventTypeMouseMoved ||
        type == NSEventTypeRightMouseDown)
        g_target = [fv hitTest:[fv convertPoint:p fromView:nil]];
    const double t0 = now_ms();
    g_in_handler = true;
    if (g_target) {
        switch (type) {
        case NSEventTypeLeftMouseDown:
            [g_target mouseDown:e];
            break;
        case NSEventTypeLeftMouseDragged:
            [g_target mouseDragged:e];
            break;
        case NSEventTypeLeftMouseUp:
            [g_target mouseUp:e];
            break;
        case NSEventTypeRightMouseDown:
            [g_target rightMouseDown:e];
            break;
        case NSEventTypeRightMouseUp:
            [g_target rightMouseUp:e];
            break;
        default:
            [g_target mouseMoved:e];
            break;
        }
    }
    g_in_handler = false;
    if (g_cur) {
        g_cur->event_ms.push_back(now_ms() - t0);
        g_cur->event_start_ms.push_back(t0);
    }
}
// Key events go to the window's first responder when it is an editor view (a text field the
// script clicked into), otherwise to the view the last click hit.
NSView* key_target() {
    NSResponder* r = g_window.firstResponder;
    if ([r isKindOfClass:[NSView class]] && under_root((NSView*)r))
        return (NSView*)r;
    return g_target;
}
void key(unsigned short code, NSString* chars, NSEventModifierFlags mods) {
    NSView* t = key_target();
    if (!t)
        return;
    const double t0 = now_ms();
    g_in_handler = true;
    for (NSEventType type : {NSEventTypeKeyDown, NSEventTypeKeyUp}) {
        NSEvent* e = [NSEvent keyEventWithType:type
                                      location:NSZeroPoint
                                 modifierFlags:mods
                                     timestamp:[[NSProcessInfo processInfo] systemUptime]
                                  windowNumber:g_window.windowNumber
                                       context:nil
                                    characters:chars
                   charactersIgnoringModifiers:chars
                                     isARepeat:NO
                                       keyCode:code];
        if (type == NSEventTypeKeyDown)
            [t keyDown:e];
        else
            [t keyUp:e];
    }
    g_in_handler = false;
    if (g_cur) {
        g_cur->event_ms.push_back(now_ms() - t0);
        g_cur->event_start_ms.push_back(t0);
    }
}
void scroll(NSPoint ep, double dx, double dy) {
    const NSRect cr = g_window.contentView.frame;
    const NSPoint p = NSMakePoint(ep.x, cr.size.height - ep.y);
    CGEventRef ce = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitPixel, 2, (int32_t)dy,
                                                  (int32_t)dx);
    NSEvent* base = [NSEvent eventWithCGEvent:ce];
    CFRelease(ce);
    NSView* fv = g_window.contentView;
    NSView* t = [fv hitTest:[fv convertPoint:p fromView:nil]];
    if (!t || !base)
        return;
    // The CG event carries no window location: rebuild the location through the window.
    CGEventRef loc = [base CGEvent] ? CGEventCreateCopy([base CGEvent]) : nullptr;
    if (loc) {
        const NSPoint sp = [g_window convertPointToScreen:p];
        CGEventSetLocation(loc,
                           CGPointMake(sp.x, NSMaxY(NSScreen.screens.firstObject.frame) - sp.y));
        base = [NSEvent eventWithCGEvent:loc];
        CFRelease(loc);
    }
    const double t0 = now_ms();
    g_in_handler = true;
    [t scrollWheel:base];
    g_in_handler = false;
    if (g_cur) {
        g_cur->event_ms.push_back(now_ms() - t0);
        g_cur->event_start_ms.push_back(t0);
    }
}
// Memory a leak would grow: the process's physical footprint, as Activity Monitor reports it.
double footprint_mb() {
    task_vm_info_data_t vm{};
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &n) != KERN_SUCCESS)
        return -1;
    return vm.phys_footprint / 1048576.0;
}
void cpu_times(double* user_ms, double* sys_ms);

// ── opening and closing the editor ───────────────────────────────────────────
struct OpenResult {
    int gen = 0;
    bool attach_ok = false;
    double attached_ms = -1, first_frame_ms = -1, first_content_ms = -1;
    std::string via;
    int attach_frames = -1;
    NSSize size = NSZeroSize;
};
bool g_editor_open = false;
// One wait for first content, whatever draws the editor: a non-blank frame presented from an
// in-window layer of this open, or a CPU drawRect: whose rendering is not blank. An editor that
// has taken no in-window drawable by 500 ms is asked to display, again every 250 ms, until
// content or the 3 s deadline (a CPU editor whose display cycle does not run off-screen); a
// draw the probe forced reports "forced".
void wait_first_content(double t0, int gen) {
    const double deadline = t0 + 3000;
    int seen = 0;
    double next_force = t0 + 500;
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_content.at >= 0)
                break;
        }
        if (now_ms() >= deadline)
            break;
        pump(1);
        if (g_open_cpu_draws != seen) {
            seen = g_open_cpu_draws;
            const double end = g_last_cpu_draw_end;
            const bool forced = g_last_cpu_draw_forced;
            if (!root_blank())
                note_content(end, forced ? "forced" : "cpu", gen);
            continue;
        }
        if (now_ms() >= next_force && g_open_inwin_drawables == 0) {
            g_forcing = true;
            [g_root display];
            g_forcing = false;
            next_force = now_ms() + 250;
        }
    }
    g_seek_content = false;
}
// Create the editor, place it in the off-screen window (made on first use) and wait for its
// first content. attach_ok is false when the plug-in offers no editor or refuses the parent.
OpenResult open_editor_now(Plugin* pl) {
    OpenResult r;
    const double t0 = now_ms();
    r.gen = ++g_gen;
    g_open_inwin_drawables = 0;
    g_open_cpu_draws = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_content = {r.gen, -1, ""};
        g_open_frames[r.gen] = {};
        g_attach_frames = 0;
    }
    g_seek_content = true;
    auto stop = [&] {
        g_seek_content = false;
        std::lock_guard<std::mutex> lk(g_mu);
        r.attach_frames = g_attach_frames;
        g_attach_frames = -1;
    };
    // Creating and attaching the editor drain their own pool, as a host's event loop does: a
    // plug-in's autoreleased references to its view must not outlive the call into main()'s
    // pool, or every closed editor reads as leaked. The view is not held past attach.
    bool have_view = false, attached = false, first = false;
    @autoreleasepool {
        NSView* v = pl->open_editor(&r.size);
        have_view = v != nil;
        if (have_view) {
            first = g_window == nil;
            if (first) {
                g_window = [[EditorAbWindow alloc]
                    initWithContentRect:NSMakeRect(-30000, -30000, r.size.width, r.size.height)
                              styleMask:NSWindowStyleMaskBorderless
                                backing:NSBackingStoreBuffered
                                  defer:NO];
                [g_window setReleasedWhenClosed:NO];
                g_root = g_window.contentView;
            } else {
                [g_window setContentSize:r.size];
                [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
            }
            attached = pl->attach_into(g_window.contentView);
            ++g_tree_rev;
            if (!attached) {
                pl->close_editor();
                for (NSView* sub in [g_window.contentView.subviews copy])
                    [sub removeFromSuperview];
            }
        }
    }
    if (!have_view || !attached) {
        stop();
        return r;
    }
    hook_draw_rect(g_window.contentView);
    stop();
    g_seek_content = true; // stop() ended the attach count; the content wait continues
    if (first) {
        [g_window orderFrontRegardless];
        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
    }
    r.attach_ok = true;
    g_editor_open = true;
    r.attached_ms = now_ms() - t0;
    wait_first_content(t0, r.gen);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_content.at >= 0) {
            r.first_content_ms = g_content.at - t0;
            r.via = g_content.via;
        }
        if (g_cur)
            for (double t : g_cur->drawables)
                if (t >= t0) {
                    r.first_frame_ms = t - t0;
                    break;
                }
    }
    return r;
}
// Close the editor and take its views out of the window. Draining the autorelease pool matters:
// main() runs inside one pool, and without it every closed editor would look leaked.
void close_editor_now(Plugin* pl) {
    ++g_gen;
    g_target = nil; // the last hit view; holding it would keep the old editor
    if (!g_editor_open)
        return;
    g_editor_open = false;
    @autoreleasepool {
        pl->close_editor();
        for (NSView* sub in [g_window.contentView.subviews copy])
            [sub removeFromSuperview];
    }
}
struct ReopenRec {
    int index = 0, gen = 0;
    bool ok = false, attach_ok = false;
    double attached_ms = -1, first_content_ms = -1, footprint_after_close_mb = -1;
    std::string first_content_via;
    int attach_frames = -1, layers_alive_after_close = -1;
};
std::vector<ReopenRec> g_reopens;

void cpu_times(double* user_ms, double* sys_ms) {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    *user_ms = ru.ru_utime.tv_sec * 1e3 + ru.ru_utime.tv_usec / 1e3;
    *sys_ms = ru.ru_stime.tv_sec * 1e3 + ru.ru_stime.tv_usec / 1e3;
}
double pct(std::vector<double> v, double q) {
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, (size_t)(q * (v.size() - 1) + 0.5))];
}
// The observations are JSON: every string goes through quote(), so a bundle path, plug-in name
// or step label holding a quote, backslash or control character stays one intact JSON string.
// Non-finite numbers are written as null.
class Json {
  public:
    std::string out;
    Json& obj(const char* k = nullptr) {
        item(k);
        out += '{';
        first_.push_back(true);
        return *this;
    }
    Json& arr(const char* k = nullptr) {
        item(k);
        out += '[';
        first_.push_back(true);
        return *this;
    }
    Json& end_obj() {
        out += '}';
        first_.pop_back();
        return *this;
    }
    Json& end_arr() {
        out += ']';
        first_.pop_back();
        return *this;
    }
    Json& str(const char* k, const std::string& v) {
        item(k);
        quote(v);
        return *this;
    }
    Json& num(const char* k, double v, int prec = 4) {
        item(k);
        if (!std::isfinite(v)) {
            out += "null";
            return *this;
        }
        char b[64];
        snprintf(b, sizeof b, "%.*f", prec, v);
        out += b;
        return *this;
    }
    Json& integer(const char* k, long long v) {
        item(k);
        out += std::to_string(v);
        return *this;
    }
    Json& boolean(const char* k, bool v) {
        item(k);
        out += v ? "true" : "false";
        return *this;
    }

  private:
    std::vector<bool> first_{true};
    void item(const char* k) {
        if (!first_.back())
            out += ',';
        first_.back() = false;
        if (k) {
            quote(k);
            out += ':';
        }
    }
    void quote(const std::string& v) {
        out += '"';
        for (unsigned char c : v) {
            switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof b, "\\u%04x", c);
                    out += b;
                } else {
                    out += (char)c;
                }
            }
        }
        out += '"';
    }
};
// Write a whole file; false (with the reason on stderr) when it cannot be created or completed.
bool write_file(const std::string& path, const void* data, size_t n) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        fprintf(stderr, "editor-ab-probe: cannot create %s: %s\n", path.c_str(), strerror(errno));
        return false;
    }
    const bool wrote = fwrite(data, 1, n, f) == n && fflush(f) == 0 && !ferror(f);
    const bool closed = fclose(f) == 0;
    if (!wrote || !closed) {
        fprintf(stderr, "editor-ab-probe: cannot write %s\n", path.c_str());
        return false;
    }
    return true;
}
bool write_wav(const std::string& path, const std::vector<float>& l, const std::vector<float>& r,
               int rate) {
    std::vector<uint8_t> buf;
    auto put = [&](const void* p, size_t n) {
        buf.insert(buf.end(), (const uint8_t*)p, (const uint8_t*)p + n);
    };
    const uint32_t n = (uint32_t)l.size(), data = n * 2 * 4;
    auto w32 = [&](uint32_t v) { put(&v, 4); };
    auto w16 = [&](uint16_t v) { put(&v, 2); };
    put("RIFF", 4);
    w32(36 + data);
    put("WAVEfmt ", 8);
    w32(16);
    w16(3);
    w16(2);
    w32(rate);
    w32(rate * 8);
    w16(8);
    w16(32);
    put("data", 4);
    w32(data);
    for (uint32_t i = 0; i < n; ++i) {
        put(&l[i], 4);
        put(&r[i], 4);
    }
    return write_file(path, buf.data(), buf.size());
}
// State: save S0, move every automatable parameter somewhere else, restore S0, and require
// every parameter back at its S0 value. Restoring the state a plug-in already holds would pass a
// loader that restores nothing; this only passes one that actually restored.
bool check_state(Plugin* pl, std::string* note) {
    const auto s0 = pl->params();
    std::vector<uint8_t> blob;
    if (!pl->save_state(&blob, note))
        return false;
    const auto targets = pl->moved_targets(s0);
    for (auto& [id, v] : targets)
        pl->set_param(id, v);
    pump(300); // parameter changes reach a CLAP or VST3 processor on the audio thread
    const auto moved_to = pl->params();
    int moved = 0;
    for (auto& [id, v] : s0)
        if (moved_to.count(id) && std::fabs(moved_to.at(id) - v) > 1e-6)
            ++moved;
    const bool loaded = pl->load_state(blob, note);
    pump(300);
    const auto after = pl->params();
    std::string mismatched;
    int mismatch = 0;
    for (auto& [id, v] : s0)
        if (!after.count(id) || std::fabs(after.at(id) - v) > 1e-6) {
            ++mismatch;
            if (mismatch <= 8) {
                char b[96];
                snprintf(b, sizeof b, "%s%u=%g(want %g)", mismatch > 1 ? "," : "", id,
                         after.count(id) ? after.at(id) : NAN, v);
                mismatched += b;
            }
        }
    std::ostringstream n;
    n << "state bytes=" << blob.size() << " load=" << loaded << " moved=" << moved << "/"
      << targets.size() << " params_differing=" << mismatch << " ";
    if (mismatch)
        n << "mismatched " << mismatched << " ";
    if (!targets.empty() && moved == 0)
        n << "no parameter moved, restore unverified ";
    *note += n.str();
    return loaded && mismatch == 0 && (targets.empty() || moved > 0);
}

// ── script ───────────────────────────────────────────────────────────────────
// The whole script is read and checked before anything is measured, so a typo or an ambiguous
// script is an exit 2 naming its line rather than a run that silently measured something else.
struct ScriptOp {
    int line = 0;
    std::string kind;
    std::string text; // the line as written; arguments are re-read from it when the op runs
};
bool parse_number(const std::string& t, double* v) {
    if (t.empty())
        return false;
    char* end = nullptr;
    errno = 0;
    const double d = std::strtod(t.c_str(), &end);
    if (errno != 0 || end != t.c_str() + t.size() || !std::isfinite(d))
        return false;
    *v = d;
    return true;
}
bool is_interaction(const std::string& k) {
    static const char* ops[] = {"click", "rclick", "drag",        "move",   "key",
                                "text",  "scroll", "live_resize", "resize", "watch"};
    for (const char* o : ops)
        if (k == o)
            return true;
    return false;
}
// Returns false with `err` set to "script line N: ..." on the first problem.
bool parse_script(const std::string& path, std::vector<ScriptOp>* out, std::string* err) {
    std::ifstream sc(path);
    if (!sc) {
        *err = "script: cannot read " + path;
        return false;
    }
    // Each op: argument count range and, per argument, n (number) or s (word).
    struct Spec {
        size_t min, max;
        const char* types;
    };
    static const std::map<std::string, Spec> specs = {
        {"label", {1, 1, "s"}},      {"idle", {1, 1, "n"}},
        {"click", {2, 2, "nn"}},     {"rclick", {2, 2, "nn"}},
        {"drag", {6, 6, "nnnnnn"}},  {"move", {6, 6, "nnnnnn"}},
        {"resize", {2, 2, "nn"}},    {"live_resize", {6, 6, "nnnnnn"}},
        {"set_param", {2, 2, "nn"}}, {"watch", {1, 1, "n"}},
        {"snapshot", {1, 1, "s"}},   {"film_start", {1, 1, "s"}},
        {"film_stop", {0, 0, ""}},   {"sample", {3, 3, "snn"}},
        {"scroll", {4, 4, "nnnn"}},  {"reopen", {0, 2, "nn"}},
    };
    static const std::map<std::string, int> key_names = {
        {"tab", 0},       {"enter", 0},  {"return", 0}, {"escape", 0}, {"space", 0},
        {"backspace", 0}, {"delete", 0}, {"left", 0},   {"right", 0},  {"down", 0},
        {"up", 0},        {"home", 0},   {"end", 0}};
    std::set<std::string> names = {"audio_editor_closed", "editor_open", "idle_end", "state",
                                   "final_close"};
    bool labelled = false, watched = false;
    std::string step = "editor_open";
    std::string line;
    int n = 0;
    auto fail = [&](const std::string& m) {
        *err = "script line " + std::to_string(n) + ": " + m;
        return false;
    };
    while (std::getline(sc, line)) {
        ++n;
        std::istringstream in(line);
        std::string op;
        in >> op;
        if (op.empty() || op[0] == '#')
            continue;
        std::string kind = op == "right_click" ? "rclick" : op;
        if (kind == "key") {
            std::string k, m;
            if (!(in >> k))
                return fail("key needs a key name or code");
            double code = 0;
            if (!key_names.count(k) && k.size() != 1 &&
                (!parse_number(k, &code) || code < 0 || code > 127 || code != std::floor(code)))
                return fail("key '" + k + "' is not a key name, one character or a key code");
            while (in >> m)
                if (m != "shift" && m != "cmd" && m != "alt" && m != "ctrl")
                    return fail("key modifier '" + m + "' is not shift, cmd, alt or ctrl");
        } else if (kind == "text") {
            std::string rest;
            std::getline(in, rest);
            if (rest.find_first_not_of(' ') == std::string::npos)
                return fail("text needs characters to type");
        } else {
            auto it = specs.find(kind);
            if (it == specs.end())
                return fail("unknown op '" + op + "'");
            std::vector<std::string> args;
            for (std::string a; in >> a;)
                args.push_back(a);
            const Spec& sp = it->second;
            if (args.size() < sp.min || args.size() > sp.max)
                return fail(op + " takes " +
                            (sp.min == sp.max
                                 ? std::to_string(sp.min)
                                 : std::to_string(sp.min) + " to " + std::to_string(sp.max)) +
                            " argument(s), got " + std::to_string(args.size()));
            std::vector<double> v(args.size(), 0);
            for (size_t i = 0; i < args.size(); ++i)
                if (sp.types[i] == 'n' && !parse_number(args[i], &v[i]))
                    return fail(op + " argument " + std::to_string(i + 1) + " '" + args[i] +
                                "' is not a number");
            auto whole = [](double d) { return d == std::floor(d); };
            if ((kind == "drag" || kind == "move" || kind == "live_resize") &&
                (v[4] < 1 || !whole(v[4]) || v[5] < 0))
                return fail(op + " needs a whole step count of at least 1 and a step time >= 0");
            if (kind == "resize" && (v[0] <= 0 || v[1] <= 0))
                return fail("resize needs a positive size");
            if (kind == "live_resize" && (v[0] <= 0 || v[1] <= 0 || v[2] <= 0 || v[3] <= 0))
                return fail("live_resize needs positive sizes");
            if (kind == "watch" && v[0] <= 0)
                return fail("watch needs a duration above 0 ms");
            if (kind == "idle" && v[0] < 0)
                return fail("idle needs a duration >= 0 ms");
            if (kind == "sample" && (v[1] < 0 || v[2] <= 0))
                return fail("sample needs a duration >= 0 and an interval above 0 ms");
            if (kind == "set_param" && (v[0] < 0 || !whole(v[0]) || v[0] > 4294967295.0))
                return fail("set_param needs a parameter id (a whole number)");
            if (kind == "reopen" &&
                ((v.size() > 0 && (v[0] < 1 || !whole(v[0]))) || (v.size() > 1 && v[1] < 0)))
                return fail("reopen needs a whole count of at least 1 and a settle time >= 0");
            if (kind == "label") {
                const std::string& nm = args[0];
                if (nm.rfind("reopen_", 0) == 0)
                    return fail("step name '" + nm + "' is reserved for reopen steps");
                if (!names.insert(nm).second)
                    return fail("step name '" + nm + "' is already used");
                labelled = true;
                watched = false;
                step = nm;
            }
        }
        if (is_interaction(kind) && !labelled)
            return fail(op + " before the first label: input needs a labelled step");
        if (kind == "watch") {
            if (watched)
                return fail("a second watch in step '" + step + "'; give each watch its own label");
            watched = true;
        }
        out->push_back({n, kind, line});
    }
    if (sc.bad())
        return fail("read error");
    return true;
}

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
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            auto next = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
            if (a == "--format")
                format = next();
            else if (a == "--plugin")
                bundle = next();
            else if (a == "--script")
                script = next();
            else if (a == "--out")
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
                const bool on = instrument && blocks == 0;
                const double t0 = now_ms();
                const uint64_t c0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
                const bool ok = pl->process(in, ob, block, on, false);
                const double d = now_ms() - t0;
                const double c = (clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - c0) / 1e6;
                {
                    std::lock_guard<std::mutex> lk(g_block_mu);
                    g_blocks.push_back({t0, d, c, ok});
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

        std::map<uint32_t, double> before = pl->params();
        // Close the current step (its end time, CPU and the parameters that changed in it) and
        // start the next. The step list is shared with hooks on other threads; see Step.
        auto finish = [&]() {
            if (!g_cur)
                return;
            g_cur->end_ms = now_ms();
            cpu_times(&g_cur->cpu_end_user_ms, &g_cur->cpu_end_sys_ms);
            auto after = pl->params();
            for (auto& [id, v] : after)
                if (before.count(id) && std::fabs(before[id] - v) > 1e-9)
                    g_cur->changed[id] = {before[id], v};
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
                        close_editor_now(pl.get());
                        for (int d = 0; d < 4; ++d)
                            @autoreleasepool {
                                pump(100);
                            }
                        ReopenRec rec;
                        rec.index = k;
                        rec.footprint_after_close_mb = footprint_mb();
                        {
                            std::lock_guard<std::mutex> lk(g_mu);
                            rec.layers_alive_after_close =
                                g_layers ? (int)[g_layers allObjects].count : 0;
                        }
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
                    uint32_t id;
                    double v;
                    in >> id >> v;
                    pl->set_param(id, v);
                    pump(50);
                }
            }
        }
        begin("idle_end");
        pump(2000);
        begin("state");
        std::string state_note;
        const bool state_ok = check_state(pl.get(), &state_note);
        g_cur->note += state_note;
        const std::string loaded_images = loaded_plugin_images();
        // The final close is a step like any other, followed by an observation window: a layer
        // the editor leaves drawing shows up here as drawables_no_window and presents.
        begin("final_close");
        if (g_editor_open)
            close_editor_now(pl.get());
        for (int d = 0; d < 5; ++d)
            @autoreleasepool {
                pump(100);
            }
        finish();
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_cur = nullptr; // hooks stop recording into steps
        }
        if (g_window)
            [g_window orderOut:nil];
        g_audio_run = false;
        audio.join();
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
        j.num("editor_first_frame_ms", first_frame_ms, 2).str("editor", editor_note);
        j.num("output_rms_db", rms_db, 2).num("output_rms_db_editor_closed", rms_closed_db, 2);
        j.boolean("state_ok", state_ok).str("state", state_note);
        j.integer("max_rss_bytes", (long long)ru.ru_maxrss).str("loaded_images", loaded_images);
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
        {
            long long errors = 0;
            std::lock_guard<std::mutex> lk(g_block_mu);
            for (auto& b : g_blocks)
                errors += !b.ok;
            j.integer("render_errors", errors);
            j.integer("view_tree_walks", g_view_tree_walks);
        }
        j.obj("clock").num("probe_ms", clk_probe_ms, 6).integer("mach_ns", (long long)clk_mach);
        j.integer("monotonic_ns", (long long)clk_mono)
            .integer("monotonic_raw_ns", (long long)clk_raw);
        j.integer("uptime_raw_ns", (long long)clk_up).end_obj();
        j.arr("steps");
        for (size_t i = 0; i < g_steps.size(); ++i) {
            const Step& s = g_steps[i];
            std::vector<double> gaps, ev = s.event_ms, bl, bl_cpu;
            int render_errors = 0;
            for (size_t k = 1; k < s.drawables.size(); ++k)
                gaps.push_back(s.drawables[k] - s.drawables[k - 1]);
            int over = 0, over_waiting = 0;
            {
                std::lock_guard<std::mutex> lk(g_block_mu);
                for (auto& b : g_blocks)
                    if (b.t_ms >= s.start_ms && b.t_ms < s.end_ms) {
                        bl.push_back(b.dur_ms);
                        bl_cpu.push_back(b.cpu_ms);
                        render_errors += !b.ok;
                        if (b.dur_ms > g_budget_ms) {
                            ++over;
                            // Under half the wall time on the CPU: the block waited (a lock, the
                            // GPU, the main thread, or preemption), rather than computed.
                            if (b.cpu_ms < 0.5 * b.dur_ms)
                                ++over_waiting;
                        }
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
            j.integer("blocks_over_budget", over)
                .integer("blocks_over_budget_waiting", over_waiting);
            j.num("block_cpu_ms_p99", pct(bl_cpu, .99)).integer("render_errors", render_errors);
            j.num("cpu_ms", (s.cpu_end_user_ms + s.cpu_end_sys_ms) - (s.cpu_user_ms + s.cpu_sys_ms),
                  1);
            j.integer("transaction_presents", s.transaction_presents);
            j.integer("cpu_draws", s.cpu_draws).num("cpu_draw_ms", s.cpu_draw_ms, 2);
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
            j.end_arr().str("note", s.note).end_obj();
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
