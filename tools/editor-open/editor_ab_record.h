// Per-step and audio records, open generations, the drawable and present hooks, the plug-in
// interface with its CLAP, AU and VST3 hosts, and CPU draw interception.
// Part of pulp-editor-ab-probe: included by editor_ab_probe.mm inside its anonymous namespace,
// in order (editor_ab_record.h, editor_ab_capture.h, editor_ab_session.h), so each sees the
// declarations of the ones before it.
#pragma once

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
    int cpu_contents = 0; // CGImage contents set on an in-window editor layer (a CPU paint path)
    double cpu_draw_ms = 0;       // drawRect: calls in the editor (CPU-drawn editors)
    int drawables_in_handler = 0; // nextDrawable while an injected input event is being handled
    int drawables_no_window = 0;  // nextDrawable from a layer in no window (never composited)
    int presents_in_handler = 0;  // -present while an injected input event is being handled
    std::vector<double> presents; // -present call times (g_mu)
    std::vector<double> cpu_frame_ms; // wall time of each drawRect: pass (CPU-painted editors)
    int watch_frames = 0,
        watch_changed = 0; // watch op: frames seen and frames whose content changed
    std::vector<std::string> resize_results; // one per resize request: ok, rejected, unsupported
    std::vector<int> resize_step_frames;     // frames painted after each performed resize
    std::vector<double> resize_step_main_ms; // main-thread time of each performed resize
    std::vector<std::string> ops;            // script ops run in this step
    double close_ms = -1;                    // wall time of the editor close this step drove
    double footprint_end_mb = -1;            // phys_footprint when the step ended
    // Graphics-tagged footprint at the step's end, from footprint(1), split as it reports it: the
    // GPU pool flips between dirty and reclaimable from run to run, so their sum is the allocation.
    double gfx_dirty_mb = -1, gfx_reclaimable_mb = -1;
    std::string gfx_status = "disabled"; // ok, failed or disabled; see graphics_footprint
};
std::mutex g_mu;
std::deque<Step> g_steps;
Step* g_cur = nullptr; // g_mu for readers off the main thread; null once the run has ended
// Screen updates the editor made, one per update however it drew it (g_mu): an in-window Metal
// drawable once presented (several submissions shown at one refresh are one update), or one main
// run-loop turn in which the editor drew on the CPU (drawRect: passes and CGImage contents sets in
// that turn are one update). Each is {probe ms, tag}: -1 for a CPU update, -2 - presentedTime for
// a Metal one. A step's frame times are the updates inside its window, so an update after a step
// ended never counts for it.
std::vector<std::pair<double, double>> g_screen_updates;
double g_refresh_ms = 1000.0 / 60; // one display refresh, set from the main screen at start
void note_presented(double presented_time) {
    // The compositor reports a presentedTime only for a window it shows; the probe's off-screen
    // window often gets 0. Then the handler's own time stands for the update, and handlers less
    // than half a refresh apart (several submissions for one refresh) are one update.
    const double now = now_ms();
    const double t =
        presented_time > 0 ? now - (CACurrentMediaTime() - presented_time) * 1000.0 : now;
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto it = g_screen_updates.rbegin();
         it != g_screen_updates.rend() && it - g_screen_updates.rbegin() < 8; ++it) {
        if (it->second < -1.5) { // a Metal update; CPU updates are -1
            if (presented_time > 0 && it->second == -2 - presented_time)
                return;
            if (presented_time <= 0 && std::fabs(t - it->first) < 0.5 * g_refresh_ms)
                return;
            break;
        }
    }
    g_screen_updates.push_back({t, -2 - std::max(presented_time, 0.0)});
}
bool g_cpu_update_pending = false; // main thread
void note_cpu_update() {
    if (g_cpu_update_pending)
        return;
    g_cpu_update_pending = true;
    dispatch_async(dispatch_get_main_queue(), ^{
      g_cpu_update_pending = false;
      std::lock_guard<std::mutex> lk(g_mu);
      g_screen_updates.push_back({now_ms(), -1});
    });
}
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
    bool midi_param_delivered; // a scheduled parameter was queued for this block
};
// A copied output payload; SysEx buffers belong to the plug-in only during try_push().
struct MidiOutEvent {
    uint32_t offset;
    int port;
    std::string kind;
    std::vector<double> data;
};
// The same event, kept with the index of the block it came from (g_blocks' index).
struct MidiRec {
    uint64_t block;
    MidiOutEvent ev;
};
std::mutex g_block_mu;
std::vector<BlockRec> g_blocks;
std::vector<MidiRec> g_midi; // guarded by g_block_mu
bool g_midi_complete = true; // guarded by g_block_mu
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
// How many of the editor's CAMetalLayers are still alive. The snapshot array retains what it lists,
// so it lives and dies in its own pool: the count never keeps alive a layer it is counting.
int layers_alive_now() {
    int n = 0;
    @autoreleasepool {
        std::lock_guard<std::mutex> lk(g_mu);
        n = g_layers ? (int)[g_layers allObjects].count : 0;
    }
    return n;
}
void refresh_layer_cache() {
    const int gen = g_gen;
    std::vector<std::pair<void*, bool>> seen;
    // The snapshot array retains every layer it lists; its own pool releases it here, so the
    // probe never keeps alive a layer it is watching for.
    @autoreleasepool {
        NSArray* layers = nil;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            layers = g_layers ? [g_layers allObjects] : nil;
        }
        for (CALayer* l in layers)
            seen.push_back({(__bridge void*)l, layer_in_window(l)});
    }
    if (seen.empty())
        return;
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
    if (iw != InWin::no)
        [(id<MTLDrawable>)d addPresentedHandler:^(id<MTLDrawable> dd) {
          note_presented(dd.presentedTime);
        }];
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
    // MIDI emitted by the last process() call; formats that do not collect it report none.
    virtual bool take_midi_out(std::vector<MidiOutEvent>* out) {
        out->clear();
        return true;
    }
    virtual std::vector<std::string> midi_input_dialects() const {
        return {};
    }
    // The buses prepare() negotiated: main audio channels, all audio buses and note port counts;
    // -1 where the format does not report them.
    struct BusLayout {
        int audio_in = -1, audio_out = -1, note_in = -1, note_out = -1;
        std::vector<uint32_t> audio_inputs, audio_outputs;
        bool midi_only() const {
            return audio_out == 0 && note_out > 0;
        }
    };
    virtual BusLayout bus_layout() {
        return {};
    }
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
            g_cur->cpu_frame_ms.push_back(ms);
        }
    }
    note_cpu_update();
    ++g_open_cpu_draws;
    g_last_cpu_draw_end = now_ms();
    g_last_cpu_draw_forced = g_forcing;
}
// CPU paint paths that present by setting a CGImage as a layer's contents (no drawRect:, no
// drawable): each such set on an in-window editor layer counts as a cpu_contents frame. While the
// open seeks first content, every image is judged as it is set, so a content image followed by a
// blank one on another layer is not lost; during a watch each image is fingerprinted, as a Metal
// frame is. No image is kept. AppKit's own layer-backed drawing sets backing-store objects, not
// CGImages, so a drawRect: editor is not counted twice. Main thread only.
IMP g_orig_set_contents = nullptr;
int g_open_cpu_contents = 0;
bool layer_in_window(CALayer* layer);
extern bool g_sampling;
bool image_blank(CGImageRef img);
uint64_t image_fingerprint(CGImageRef img);
void watch_note(uint64_t f);
extern std::atomic<bool> g_watching;
void probe_set_contents(CALayer* self, SEL sel, id contents) {
    reinterpret_cast<void (*)(id, SEL, id)>(g_orig_set_contents)(self, sel, contents);
    if (![NSThread isMainThread] || g_sampling || !contents ||
        CFGetTypeID((__bridge CFTypeRef)contents) != CGImageGetTypeID() || !g_root ||
        !layer_in_window(self))
        return;
    const double t = now_ms();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cur)
            g_cur->cpu_contents++;
    }
    ++g_open_cpu_contents;
    note_cpu_update();
    CGImageRef img = (__bridge CGImageRef)contents;
    if (g_seek_content && !image_blank(img))
        note_content(t, "cpu_contents", g_gen);
    if (g_watching)
        watch_note(image_fingerprint(img));
}
// Content an editor put in its layers before they entered the window (a one-shot image set at
// creation) is on screen as soon as the window shows it: judged once, at attach, over every view's
// layer tree (the window's content view itself need not have a layer).
void judge_layer_contents(CALayer* layer, int gen, double t) {
    if (!layer)
        return;
    id c = layer.contents;
    if (c && CFGetTypeID((__bridge CFTypeRef)c) == CGImageGetTypeID() &&
        !image_blank((__bridge CGImageRef)c))
        note_content(t, "cpu_contents", gen);
    for (CALayer* sub in layer.sublayers)
        judge_layer_contents(sub, gen, t);
}
void judge_existing_contents(NSView* view, int gen, double t) {
    if (!view)
        return;
    judge_layer_contents(view.layer, gen, t);
    for (NSView* sub in view.subviews)
        judge_existing_contents(sub, gen, t);
}
// True if the image is blank by the frame gates' test (or unreadable).
bool frame_blank(const std::vector<uint8_t>& px, size_t w, size_t h, size_t stride_px);
bool image_blank(CGImageRef img) {
    if (!img)
        return true;
    const size_t w = 64, h = 48;
    std::vector<uint8_t> px(w * h * 4);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx =
        CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    if (!ctx)
        return true;
    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
    CGContextRelease(ctx);
    return frame_blank(px, w, h, w);
}
uint64_t fingerprint(const std::vector<uint8_t>& px, size_t w, size_t h, size_t stride_px);
uint64_t image_fingerprint(CGImageRef img) {
    const size_t w = 64, h = 48;
    std::vector<uint8_t> px(w * h * 4);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx =
        CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    if (!ctx)
        return 0;
    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
    CGContextRelease(ctx);
    return fingerprint(px, w, h, w);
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
