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
// Script ops (editor points, top-left origin): label <name> | idle <ms> | click <x> <y> |
//   drag <x0> <y0> <x1> <y1> <steps> <step_ms> | move <x0> <y0> <x1> <y1> <steps> <step_ms> |
//   resize <w> <h> | live_resize <w0> <h0> <w1> <h1> <steps> <step_ms> | set_param <id> <value> |
//   watch <ms> | snapshot <name> | film_start <dir> | film_stop | sample <dir> <ms> <every_ms> |
//   rclick <x> <y> | key <name|code> [shift|cmd|alt|ctrl...] | text <characters> |
//   scroll <x> <y> <dx> <dy> | reopen <n> <settle_ms>
// A step named idle* is not interaction. Exit: 0 written, 2 usage, 3 load or prepare failed.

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
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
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

namespace {

double now_ms() {
    return std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count();
}

// ── per-step record ──────────────────────────────────────────────────────────
struct Step {
    std::string name;
    double start_ms = 0, end_ms = 0;
    std::vector<double> drawables;
    int inval_full = 0, inval_partial = 0;
    std::vector<double> event_ms;
    std::vector<double> event_start_ms; // probe clock; see "clock" to map into a trace
    std::map<uint32_t, std::pair<double, double>> changed;
    std::string note;
    double cpu_user_ms = 0, cpu_sys_ms = 0;
    int transaction_presents = 0; // presentsWithTransaction set to YES
    int cpu_draws = 0;
    double cpu_draw_ms = 0;       // drawRect: calls in the editor (CPU-drawn editors)
    int drawables_in_handler = 0; // nextDrawable while an injected input event is being handled
    int presents_in_handler = 0;  // -present while an injected input event is being handled
    std::vector<double> presents; // -present call times
    int watch_frames = 0,
        watch_changed = 0;               // watch op: frames seen and frames whose content changed
    std::vector<int> resize_step_frames; // live_resize: frames painted per step
};
std::deque<Step> g_steps;
Step* g_cur = nullptr;
NSView* g_root = nil;
NSWindow* g_window = nil;

// ── audio thread record ─────────────────────────────────────────────────────
struct BlockRec {
    double t_ms;
    double dur_ms;
};
std::mutex g_block_mu;
std::vector<BlockRec> g_blocks;
std::atomic<bool> g_audio_run{false};
double g_budget_ms = 0;

// ── swizzles ─────────────────────────────────────────────────────────────────
IMP g_orig_nd = nullptr, g_orig_snd = nullptr, g_orig_sndr = nullptr;
// Snapshots: while g_capture_next is set, the next drawable the editor asks for is kept so its
// texture (the presented frame) can be read back. framebufferOnly is cleared so it can be copied.
bool g_capture_next = false;
id g_captured = nil;
// Film: while on, every drawable the editor takes is read back once it has been presented, so a
// frame that presents for one vsync (a cleared canvas before its redraw) is caught.
bool g_filming = false;
void film_frame(id<MTLDrawable> d, int idx, double t_ms);
int g_film_idx = 0;
bool g_in_handler = false; // an injected input event (or resize step) is being dispatched
int g_attach_frames = -1;  // drawables taken while the editor is created and attached
IMP g_orig_present = nullptr;
// Dawn presents with -[MTLCommandBuffer presentDrawable:]; the command buffer class is private,
// so the hook goes on whichever class defines that method for this device's command buffers.
// First content: the editor's first frame that shows something (not a uniform fill), timed at
// the presentDrawable: call that put it on screen, or at the end of the first drawRect: for an
// editor that draws on the CPU. Seeking runs from editor creation until it is found.
std::atomic<bool> g_seek_content{false};
std::atomic<double> g_first_content_at{-1};
std::string g_first_content_via;
const void* kPresentTimeKey = &kPresentTimeKey;
void note_content(double at, const char* via) {
    double expected = -1;
    if (g_first_content_at.compare_exchange_strong(expected, at)) {
        g_first_content_via = via;
        g_seek_content = false;
    }
}
void probe_present(id self, SEL sel, id drawable) {
    if (g_seek_content && drawable)
        objc_setAssociatedObject(drawable, kPresentTimeKey, @(now_ms()),
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (g_cur && [NSThread isMainThread]) {
        g_cur->presents.push_back(now_ms());
        if (g_in_handler)
            g_cur->presents_in_handler++;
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
            g_orig_present = method_setImplementation(found, (IMP)probe_present);
            break;
        }
    }
}
void watch_frame(id<MTLDrawable> d);
void content_frame(id<MTLDrawable> d);
bool g_watching = false;
// --check-frames: every presented frame is read back once it is on screen and recorded with
// its size, whether it is a uniform fill, and a 32x24 luminance thumbnail, so empty frames,
// one-frame flashes and size pops can be found afterwards. It costs a readback per frame, so it
// belongs in a run of its own, never in one whose timings are compared.
// Every CAMetalLayer the editor took a drawable from, held weakly: those still alive after the
// editor closed are layers the plug-in leaked.
NSHashTable* g_layers = nil;
bool g_check_frames = false;
void check_frame(id<MTLDrawable> d, double t, std::string step);
id probe_next_drawable(id self, SEL sel) {
    if (g_cur && [NSThread isMainThread])
        g_cur->drawables.push_back(now_ms());
    if (g_cur && g_in_handler && [NSThread isMainThread])
        g_cur->drawables_in_handler++;
    if (g_attach_frames >= 0)
        g_attach_frames++;
    if (!g_layers)
        g_layers = [NSHashTable weakObjectsHashTable];
    [g_layers addObject:self];
    if ((g_watching || g_seek_content || g_check_frames) && ((CAMetalLayer*)self).framebufferOnly)
        ((CAMetalLayer*)self).framebufferOnly = NO;
    if ((g_capture_next || g_filming) && ((CAMetalLayer*)self).framebufferOnly)
        ((CAMetalLayer*)self).framebufferOnly = NO;
    id d = reinterpret_cast<id (*)(id, SEL)>(g_orig_nd)(self, sel);
    if (g_capture_next && d) {
        g_captured = d;
        g_capture_next = false;
    }
    if (d && !g_orig_present)
        hook_present(((CAMetalLayer*)self).device);
    if (g_watching && d)
        [(id<MTLDrawable>)d addPresentedHandler:^(id<MTLDrawable> dd) {
          watch_frame(dd);
        }];
    if (g_seek_content && d)
        [(id<MTLDrawable>)d addPresentedHandler:^(id<MTLDrawable> dd) {
          content_frame(dd);
        }];
    if (g_check_frames && d) {
        const double t = now_ms();
        std::string step = g_cur ? g_cur->name : std::string("open");
        [(id<MTLDrawable>)d addPresentedHandler:^(id<MTLDrawable> dd) {
          check_frame(dd, t, step);
        }];
    }
    if (g_filming && d) {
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
void probe_snd(NSView* self, SEL sel, BOOL flag) {
    if (flag && g_cur && under_root(self))
        g_cur->inval_full++;
    reinterpret_cast<void (*)(id, SEL, BOOL)>(g_orig_snd)(self, sel, flag);
}
void probe_sndr(NSView* self, SEL sel, NSRect r) {
    if (g_cur && under_root(self)) {
        if (NSEqualRects(NSIntersectionRect(r, self.bounds), self.bounds))
            g_cur->inval_full++;
        else
            g_cur->inval_partial++;
    }
    reinterpret_cast<void (*)(id, SEL, NSRect)>(g_orig_sndr)(self, sel, r);
}
IMP g_orig_pwt = nullptr;
void probe_set_pwt(id self, SEL sel, BOOL v) {
    if (v && g_cur)
        g_cur->transaction_presents++;
    reinterpret_cast<void (*)(id, SEL, BOOL)>(g_orig_pwt)(self, sel, v);
}
void swizzle(Class cls, SEL sel, IMP repl, IMP* orig) {
    *orig = method_setImplementation(class_getInstanceMethod(cls, sel), repl);
}

// ── plug-in abstraction ─────────────────────────────────────────────────────
struct Plugin {
    virtual ~Plugin() = default;
    virtual bool load(const std::string& bundle) = 0;
    virtual std::string name() = 0;
    virtual double latency_samples() = 0;
    virtual bool prepare(double rate, uint32_t block) = 0;
    // Render one block: in/out are 2 channels of `n` floats.
    virtual void process(float** in, float** out, uint32_t n, bool note_on, bool note_off) = 0;
    virtual std::map<uint32_t, double> params() = 0;
    virtual bool set_param(uint32_t id, double v) = 0;
    virtual NSView* open_editor(NSSize* size) = 0; // returns the view, parented by caller
    virtual bool attach_into(NSView* parent) = 0;  // CLAP parents itself
    virtual bool resize_editor(double w, double h, std::string* note) = 0;
    virtual void close_editor() = 0;
    virtual bool state_round_trip(std::string* note) = 0;
    virtual void shutdown() = 0;
};

// ── CLAP ─────────────────────────────────────────────────────────────────────
const clap_plugin_t* g_clap = nullptr;
const void* host_get_ext(const clap_host_t*, const char*) {
    return nullptr;
}
void host_noop(const clap_host_t*) {}
void host_callback(const clap_host_t*) {
    dispatch_async(dispatch_get_main_queue(), ^{
      if (g_clap)
          g_clap->on_main_thread(g_clap);
    });
}
clap_host_t g_host{CLAP_VERSION, nullptr,   "pulp-editor-ab-probe", "pulp", "", "1.0", host_get_ext,
                   host_noop,    host_noop, host_callback};

struct ClapEvents {
    std::vector<clap_event_note_t> notes;
    std::vector<clap_event_param_value_t> params;
    std::vector<const clap_event_header_t*> list;
};
uint32_t in_size(const clap_input_events_t* l) {
    return (uint32_t)((ClapEvents*)l->ctx)->list.size();
}
const clap_event_header_t* in_get(const clap_input_events_t* l, uint32_t i) {
    return ((ClapEvents*)l->ctx)->list[i];
}
bool out_push(const clap_output_events_t*, const clap_event_header_t*) {
    return true;
}

struct ClapPlugin : Plugin {
    void* lib = nullptr;
    const clap_plugin_entry_t* entry = nullptr;
    const clap_plugin_t* p = nullptr;
    const clap_plugin_params_t* pext = nullptr;
    const clap_plugin_gui_t* gui = nullptr;
    const clap_plugin_latency_t* lat = nullptr;
    const clap_plugin_state_t* state = nullptr;
    std::string desc_name;
    std::mutex param_mu;
    std::vector<std::pair<uint32_t, double>> pending; // param sets to send on the audio thread

    bool load(const std::string& bundle) override {
        NSBundle* nb = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundle.c_str()]];
        lib = nb.executablePath ? dlopen(nb.executablePath.UTF8String, RTLD_NOW | RTLD_LOCAL)
                                : nullptr;
        if (!lib)
            return false;
        entry = (const clap_plugin_entry_t*)dlsym(lib, "clap_entry");
        if (!entry || !entry->init(bundle.c_str()))
            return false;
        auto* f = (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
        auto* d = f->get_plugin_descriptor(f, 0);
        desc_name = d->name;
        p = f->create_plugin(f, &g_host, d->id);
        g_clap = p;
        if (!p || !p->init(p))
            return false;
        pext = (const clap_plugin_params_t*)p->get_extension(p, CLAP_EXT_PARAMS);
        gui = (const clap_plugin_gui_t*)p->get_extension(p, CLAP_EXT_GUI);
        lat = (const clap_plugin_latency_t*)p->get_extension(p, CLAP_EXT_LATENCY);
        state = (const clap_plugin_state_t*)p->get_extension(p, CLAP_EXT_STATE);
        return true;
    }
    std::string name() override {
        return desc_name;
    }
    double latency_samples() override {
        return lat ? (double)lat->get(p) : -1;
    }
    bool prepare(double rate, uint32_t block) override {
        return p->activate(p, rate, 1, block) && p->start_processing(p);
    }
    void process(float** in, float** out, uint32_t n, bool note_on, bool note_off) override {
        ClapEvents ev;
        if (note_on || note_off) {
            clap_event_note_t e{};
            e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID,
                        (uint16_t)(note_on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF), 0};
            e.note_id = -1;
            e.port_index = 0;
            e.channel = 0;
            e.key = 60;
            e.velocity = 0.8;
            ev.notes.push_back(e);
        }
        {
            std::lock_guard<std::mutex> lk(param_mu);
            for (auto& [id, v] : pending) {
                clap_event_param_value_t e{};
                e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
                e.param_id = id;
                e.cookie = nullptr;
                e.note_id = -1;
                e.port_index = -1;
                e.channel = -1;
                e.key = -1;
                e.value = v;
                ev.params.push_back(e);
            }
            pending.clear();
        }
        for (auto& e : ev.notes)
            ev.list.push_back(&e.header);
        for (auto& e : ev.params)
            ev.list.push_back(&e.header);
        clap_input_events_t ie{&ev, in_size, in_get};
        clap_output_events_t oe{nullptr, out_push};
        clap_audio_buffer_t ib{in, nullptr, 2, 0, 0}, ob{out, nullptr, 2, 0, 0};
        clap_process_t pr{};
        pr.steady_time = -1;
        pr.frames_count = n;
        pr.transport = nullptr;
        pr.audio_inputs = &ib;
        pr.audio_outputs = &ob;
        pr.audio_inputs_count = 1;
        pr.audio_outputs_count = 1;
        pr.in_events = &ie;
        pr.out_events = &oe;
        p->process(p, &pr);
    }
    std::map<uint32_t, double> params() override {
        std::map<uint32_t, double> m;
        if (!pext)
            return m;
        for (uint32_t i = 0, n = pext->count(p); i < n; ++i) {
            clap_param_info_t info{};
            double v = 0;
            if (pext->get_info(p, i, &info) && pext->get_value(p, info.id, &v))
                m[info.id] = v;
        }
        return m;
    }
    bool set_param(uint32_t id, double v) override {
        std::lock_guard<std::mutex> lk(param_mu);
        pending.push_back({id, v});
        return true;
    }
    NSView* open_editor(NSSize* size) override {
        if (!gui || !gui->is_api_supported(p, CLAP_WINDOW_API_COCOA, false) ||
            !gui->create(p, CLAP_WINDOW_API_COCOA, false))
            return nil;
        uint32_t w = 0, h = 0;
        gui->get_size(p, &w, &h);
        *size = NSMakeSize(w, h);
        return (NSView*)[NSNull null]; // CLAP parents into the caller's view
    }
    bool attach_into(NSView* parent) override {
        clap_window_t cw{CLAP_WINDOW_API_COCOA, {}};
        cw.cocoa = (__bridge void*)parent;
        return gui->set_parent(p, &cw) && gui->show(p);
    }
    bool resize_editor(double w, double h, std::string* note) override {
        uint32_t aw = (uint32_t)w, ah = (uint32_t)h;
        const bool can = gui->can_resize ? gui->can_resize(p) : false;
        if (gui->adjust_size)
            gui->adjust_size(p, &aw, &ah);
        // Host order: resize the parent first, then tell the plug-in. The other order lets the
        // window's autoresizing grow the already-resized plug-in view a second time.
        [g_window setContentSize:NSMakeSize(aw, ah)];
        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        const bool ok = gui->set_size(p, aw, ah);
        std::ostringstream n;
        n << "can_resize=" << can << " set_size(" << aw << "x" << ah << ")=" << ok << " ";
        *note += n.str();
        return ok;
    }
    void close_editor() override {
        if (gui) {
            gui->hide(p);
            gui->destroy(p);
        }
    }
    bool state_round_trip(std::string* note) override {
        if (!state) {
            *note += "no state ext ";
            return false;
        }
        std::vector<uint8_t> blob;
        clap_ostream_t os{&blob, [](const clap_ostream_t* s, const void* b, uint64_t n) -> int64_t {
                              auto* v = (std::vector<uint8_t>*)s->ctx;
                              v->insert(v->end(), (const uint8_t*)b, (const uint8_t*)b + n);
                              return (int64_t)n;
                          }};
        const auto before = params();
        if (!state->save(p, &os)) {
            *note += "save failed ";
            return false;
        }
        struct R {
            std::vector<uint8_t>* v;
            size_t pos;
        } r{&blob, 0};
        clap_istream_t is{&r, [](const clap_istream_t* s, void* b, uint64_t n) -> int64_t {
                              auto* rr = (R*)s->ctx;
                              const uint64_t k = std::min<uint64_t>(n, rr->v->size() - rr->pos);
                              memcpy(b, rr->v->data() + rr->pos, k);
                              rr->pos += k;
                              return (int64_t)k;
                          }};
        const bool ok = state->load(p, &is);
        const auto after = params();
        int diff = 0;
        for (auto& [id, v] : before)
            if (!after.count(id) || std::fabs(after.at(id) - v) > 1e-6)
                ++diff;
        std::ostringstream n;
        n << "state bytes=" << blob.size() << " load=" << ok << " params_differing=" << diff << " ";
        *note += n.str();
        return ok && diff == 0;
    }
    void shutdown() override {
        p->stop_processing(p);
        p->deactivate(p);
        p->destroy(p);
        g_clap = nullptr;
        entry->deinit();
    }
};

// ── AU v2 ────────────────────────────────────────────────────────────────────
OSStatus au_input(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 n,
                  AudioBufferList* io);
struct AuPlugin : Plugin {
    AudioComponentDescription desc{};
    AudioUnit au = nullptr;
    float** cur_in = nullptr;
    std::string nm;
    NSView* view = nil;
    bool load(const std::string& bundle) override {
        // Register the bundle's components with this process only (no install).
        CFURLRef url = (__bridge CFURLRef)
            [NSURL fileURLWithPath:[NSString stringWithUTF8String:bundle.c_str()]];
        CFBundleRef b = CFBundleCreate(nullptr, url);
        if (!b || !CFBundleLoadExecutable(b))
            return false;
        NSDictionary* info = (__bridge NSDictionary*)CFBundleGetInfoDictionary(b);
        NSDictionary* comp = [info[@"AudioComponents"] firstObject];
        if (!comp)
            return false;
        auto fourcc = [](NSString* s) {
            const char* c = s.UTF8String;
            return (OSType)((c[0] << 24) | (c[1] << 16) | (c[2] << 8) | c[3]);
        };
        desc.componentType = fourcc(comp[@"type"]);
        desc.componentSubType = fourcc(comp[@"subtype"]);
        desc.componentManufacturer = fourcc(comp[@"manufacturer"]);
        nm = [comp[@"name"] UTF8String];
        NSString* factory = comp[@"factoryFunction"];
        auto fn = (AudioComponentFactoryFunction)CFBundleGetFunctionPointerForName(
            b, (__bridge CFStringRef)factory);
        if (!fn)
            return false;
        AudioComponent c =
            AudioComponentRegister(&desc, (__bridge CFStringRef)comp[@"name"], 0, fn);
        if (!c)
            return false;
        return AudioComponentInstanceNew(c, &au) == noErr;
    }
    std::string name() override {
        return nm;
    }
    double latency_samples() override {
        Float64 lat = 0;
        UInt32 sz = sizeof(lat);
        if (AudioUnitGetProperty(au, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &lat,
                                 &sz) != noErr)
            return -1;
        return lat * 48000.0;
    }
    bool prepare(double rate, uint32_t block) override {
        AudioStreamBasicDescription f{};
        f.mSampleRate = rate;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = (AudioFormatFlags)kAudioFormatFlagsNativeFloatPacked |
                         (AudioFormatFlags)kAudioFormatFlagIsNonInterleaved;
        f.mBytesPerPacket = 4;
        f.mFramesPerPacket = 1;
        f.mBytesPerFrame = 4;
        f.mChannelsPerFrame = 2;
        f.mBitsPerChannel = 32;
        AudioUnitSetProperty(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &f,
                             sizeof(f));
        if (desc.componentType != kAudioUnitType_MusicDevice) {
            AudioUnitSetProperty(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f,
                                 sizeof(f));
            AURenderCallbackStruct cb{au_input, this};
            AudioUnitSetProperty(au, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0,
                                 &cb, sizeof(cb));
        }
        UInt32 mf = block;
        AudioUnitSetProperty(au, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global,
                             0, &mf, sizeof(mf));
        return AudioUnitInitialize(au) == noErr;
    }
    double sample_time = 0;
    void process(float** in, float** out, uint32_t n, bool note_on, bool note_off) override {
        cur_in = in;
        if (desc.componentType == kAudioUnitType_MusicDevice) {
            if (note_on)
                MusicDeviceMIDIEvent(au, 0x90, 60, 100, 0);
            if (note_off)
                MusicDeviceMIDIEvent(au, 0x80, 60, 0, 0);
        }
        AudioTimeStamp ts{};
        ts.mSampleTime = sample_time;
        ts.mFlags = kAudioTimeStampSampleTimeValid;
        sample_time += n;
        struct {
            UInt32 n;
            AudioBuffer b[2];
        } abl{2, {{1, n * 4, out[0]}, {1, n * 4, out[1]}}};
        AudioUnitRenderActionFlags fl = 0;
        AudioUnitRender(au, &fl, &ts, 0, n, (AudioBufferList*)&abl);
    }
    std::map<uint32_t, double> params() override {
        std::map<uint32_t, double> m;
        UInt32 sz = 0;
        if (AudioUnitGetPropertyInfo(au, kAudioUnitProperty_ParameterList, kAudioUnitScope_Global,
                                     0, &sz, nullptr) != noErr)
            return m;
        std::vector<AudioUnitParameterID> ids(sz / sizeof(AudioUnitParameterID));
        AudioUnitGetProperty(au, kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0,
                             ids.data(), &sz);
        for (auto id : ids) {
            AudioUnitParameterValue v = 0;
            if (AudioUnitGetParameter(au, id, kAudioUnitScope_Global, 0, &v) == noErr)
                m[id] = v;
        }
        return m;
    }
    bool set_param(uint32_t id, double v) override {
        return AudioUnitSetParameter(au, id, kAudioUnitScope_Global, 0, (AudioUnitParameterValue)v,
                                     0) == noErr;
    }
    NSView* open_editor(NSSize* size) override {
        UInt32 sz = 0;
        Boolean w = false;
        if (AudioUnitGetPropertyInfo(au, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, &sz,
                                     &w) != noErr ||
            sz == 0)
            return nil;
        std::vector<uint8_t> buf(sz);
        if (AudioUnitGetProperty(au, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0,
                                 buf.data(), &sz) != noErr)
            return nil;
        auto* ci = (AudioUnitCocoaViewInfo*)buf.data();
        NSBundle* vb = [NSBundle bundleWithURL:(__bridge NSURL*)ci->mCocoaAUViewBundleLocation];
        Class cls = [vb classNamed:(__bridge NSString*)ci->mCocoaAUViewClass[0]];
        id<AUCocoaUIBase> f = [[cls alloc] init];
        view = [f uiViewForAudioUnit:au withSize:NSZeroSize];
        if (!view)
            return nil;
        *size = view.frame.size;
        return view;
    }
    bool attach_into(NSView* parent) override {
        [parent addSubview:view];
        return true;
    }
    bool resize_editor(double w, double h, std::string* note) override {
        [g_window setContentSize:NSMakeSize(w, h)];
        [view setFrameSize:NSMakeSize(w, h)];
        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        std::ostringstream n;
        n << "au view now " << (int)view.frame.size.width << "x" << (int)view.frame.size.height
          << " ";
        *note += n.str();
        return true;
    }
    void close_editor() override {
        [view removeFromSuperview];
        view = nil;
    }
    bool state_round_trip(std::string* note) override {
        CFPropertyListRef pl = nullptr;
        UInt32 sz = sizeof(pl);
        const auto before = params();
        if (AudioUnitGetProperty(au, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &pl,
                                 &sz) != noErr ||
            !pl) {
            *note += "ClassInfo get failed ";
            return false;
        }
        const bool ok = AudioUnitSetProperty(au, kAudioUnitProperty_ClassInfo,
                                             kAudioUnitScope_Global, 0, &pl, sizeof(pl)) == noErr;
        CFRelease(pl);
        const auto after = params();
        int diff = 0;
        for (auto& [id, v] : before)
            if (!after.count(id) || std::fabs(after.at(id) - v) > 1e-6)
                ++diff;
        std::ostringstream n;
        n << "ClassInfo restore=" << ok << " params_differing=" << diff << " ";
        *note += n.str();
        return ok && diff == 0;
    }
    void shutdown() override {
        AudioUnitUninitialize(au);
        AudioComponentInstanceDispose(au);
    }
};
OSStatus au_input(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 n,
                  AudioBufferList* io) {
    auto* a = (AuPlugin*)ref;
    for (UInt32 c = 0; c < io->mNumberBuffers && c < 2; ++c)
        memcpy(io->mBuffers[c].mData, a->cur_in[c], n * 4);
    return noErr;
}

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
std::map<Class, IMP> g_draw_orig;
void probe_draw_rect(NSView* self, SEL sel, NSRect r) {
    IMP orig = nullptr;
    for (Class c = object_getClass(self); c && !orig; c = class_getSuperclass(c)) {
        auto it = g_draw_orig.find(c);
        if (it != g_draw_orig.end())
            orig = it->second;
    }
    const double t0 = now_ms();
    if (orig)
        reinterpret_cast<void (*)(id, SEL, NSRect)>(orig)(self, sel, r);
    if (g_cur && [NSThread isMainThread]) {
        g_cur->cpu_draws++;
        g_cur->cpu_draw_ms += now_ms() - t0;
    }
    if (g_seek_content)
        note_content(now_ms(), "cpu");
}
void hook_draw_rect(NSView* v) {
    static IMP base = class_getMethodImplementation([NSView class], @selector(drawRect:));
    Class c = object_getClass(v);
    Method m = class_getInstanceMethod(c, @selector(drawRect:));
    // Hook the class that actually defines the override (once), so subclasses route through it.
    for (Class k = c; k; k = class_getSuperclass(k)) {
        unsigned n = 0;
        Method* ms = class_copyMethodList(k, &n);
        bool own = false;
        for (unsigned i = 0; i < n; ++i)
            if (method_getName(ms[i]) == @selector(drawRect:))
                own = true;
        free(ms);
        if (own) {
            if (!g_draw_orig.count(k) &&
                method_getImplementation(class_getInstanceMethod(k, @selector(drawRect:))) != base)
                g_draw_orig[k] = method_setImplementation(
                    class_getInstanceMethod(k, @selector(drawRect:)), (IMP)probe_draw_rect);
            break;
        }
    }
    (void)m;
    for (NSView* c2 in v.subviews)
        hook_draw_rect(c2);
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
bool tex_rgba(id<MTLTexture> t, std::vector<uint8_t>& rgba, size_t& w, size_t& h) {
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
void watch_frame(id<MTLDrawable> d) {
    std::vector<uint8_t> px;
    size_t w = 0, h = 0;
    if (tex_rgba(((id<CAMetalDrawable>)d).texture, px, w, h))
        watch_note(fingerprint(px, w, h, w));
}
// Content means more than a uniform fill: luminance spread over a sparse grid of at least 16.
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
void content_frame(id<MTLDrawable> d) {
    if (!g_seek_content)
        return;
    NSNumber* at = objc_getAssociatedObject(d, kPresentTimeKey);
    std::vector<uint8_t> px;
    size_t w = 0, h = 0;
    if (at && tex_rgba(((id<CAMetalDrawable>)d).texture, px, w, h) && has_content(px, w, h, w))
        note_content(at.doubleValue, "metal");
}

struct CheckedFrame {
    double t;
    std::string step;
    size_t w, h;
    bool uniform;
    std::string thumb; // 32x24 luminance, hex
};
std::mutex g_checked_mu;
std::vector<CheckedFrame> g_checked;
void check_frame(id<MTLDrawable> d, double t, std::string step) {
    std::vector<uint8_t> px;
    size_t w = 0, h = 0;
    if (!tex_rgba(((id<CAMetalDrawable>)d).texture, px, w, h))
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
    std::lock_guard<std::mutex> lk(g_checked_mu);
    g_checked.push_back({t, std::move(step), w, h, !has_content(px, w, h, w), std::move(thumb)});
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
std::string snapshot(const std::string& path) {
    if (!g_root)
        return "snapshot: no editor ";
    g_captured = nil;
    g_capture_next = true;
    const double until = now_ms() + 1500;
    force_repaint(g_root);
    while (!g_captured && now_ms() < until) {
        pump(16);
        if (!g_captured)
            force_repaint(g_root);
    }
    g_capture_next = false;
    pump(150); // let the captured frame finish rendering and present
    id<CAMetalDrawable> d = g_captured;
    g_captured = nil;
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
struct ReopenRec {
    double attached_ms = -1, first_content_ms = -1, footprint_after_close_mb = -1;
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
void write_wav(const std::string& path, const std::vector<float>& l, const std::vector<float>& r,
               int rate) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f)
        return;
    const uint32_t n = (uint32_t)l.size(), data = n * 2 * 4;
    auto w32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto w16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fwrite("RIFF", 1, 4, f);
    w32(36 + data);
    fwrite("WAVEfmt ", 1, 8, f);
    w32(16);
    w16(3);
    w16(2);
    w32(rate);
    w32(rate * 8);
    w16(8);
    w16(32);
    fwrite("data", 1, 4, f);
    w32(data);
    for (uint32_t i = 0; i < n; ++i) {
        fwrite(&l[i], 4, 1, f);
        fwrite(&r[i], 4, 1, f);
    }
    fclose(f);
}

} // namespace

@interface EditorAbWindow : NSWindow
@end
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
        uint32_t block = 128;
        double rate = 48000, settle_ms = 1000;
        bool instrument = false, editor = true;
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
                block = (uint32_t)std::stoul(next());
            else if (a == "--rate")
                rate = std::stod(next());
            else if (a == "--instrument")
                instrument = true;
            else if (a == "--no-editor")
                editor = false;
            else if (a == "--settle-ms")
                settle_ms = std::stod(next());
            else if (a == "--shots-dir")
                shots_dir = next();
            else if (a == "--scale")
                g_scale = std::stod(next());
            else if (a == "--check-frames")
                g_check_frames = true;
        }
        if (bundle.empty() || (format != "clap" && format != "au" && format != "vst3")) {
            fprintf(stderr,
                    "usage: pulp-editor-ab-probe --format clap|au|vst3 --plugin <bundle> [--script "
                    "<file>] "
                    "[--out <json>] [--wav <wav>] [--instrument] [--no-editor] [--scale <f>]\n");
            return 2;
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
        if (!pl->prepare(rate, block)) {
            fprintf(stderr, "editor-ab-probe: prepare failed\n");
            return 3;
        }
        const double latency = pl->latency_samples();
        g_budget_ms = block * 1000.0 / rate;

        // Audio thread: real-time paced, the whole run. Input: a 440 Hz sine at -12 dBFS plus
        // a quiet deterministic noise; an instrument instead gets a held note 60.
        std::vector<float> out_l, out_r;
        g_audio_run = true; // before the thread starts, or its first check can see false and exit
        std::thread audio([&]() {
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
                pl->process(in, ob, block, on, false);
                const double d = now_ms() - t0;
                {
                    std::lock_guard<std::mutex> lk(g_block_mu);
                    g_blocks.push_back({t0, d});
                }
                out_l.insert(out_l.end(), ol.begin(), ol.end());
                out_r.insert(out_r.end(), orr.begin(), orr.end());
                frame += block;
                ++blocks;
                next_deadline += std::chrono::microseconds((long long)(block * 1e6 / rate));
                std::this_thread::sleep_until(next_deadline);
            }
        });

        Step s0;
        s0.name = "audio_editor_closed";
        s0.start_ms = now_ms();
        cpu_times(&s0.cpu_user_ms, &s0.cpu_sys_ms);
        g_steps.push_back(s0);
        g_cur = &g_steps.back();
        pump(2000);
        double editor_open_ms = -1, first_frame_ms = -1;
        int attach_frames = -1;
        double first_content_ms = -1;
        std::string editor_note;
        if (editor) {
            Step s;
            s.name = "editor_open";
            s.start_ms = now_ms();
            cpu_times(&s.cpu_user_ms, &s.cpu_sys_ms);
            g_cur->end_ms = s.start_ms;
            g_steps.push_back(s);
            g_cur = &g_steps.back();
            NSSize sz = NSZeroSize;
            const double t0 = now_ms();
            g_attach_frames = 0;
            g_first_content_at = -1;
            g_seek_content = true;
            NSView* v = pl->open_editor(&sz);
            if (!v)
                editor_note = "no editor";
            else {
                g_window = [[EditorAbWindow alloc]
                    initWithContentRect:NSMakeRect(-30000, -30000, sz.width, sz.height)
                              styleMask:NSWindowStyleMaskBorderless
                                backing:NSBackingStoreBuffered
                                  defer:NO];
                [g_window setReleasedWhenClosed:NO];
                g_root = g_window.contentView;
                pl->attach_into(g_window.contentView);
                hook_draw_rect(g_window.contentView);
                attach_frames = g_attach_frames;
                g_attach_frames = -1;
                [g_window orderFrontRegardless];
                [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
                editor_open_ms = now_ms() - t0;
                const double until = now_ms() + 3000;
                while (g_cur->drawables.empty() && now_ms() < until)
                    pump(1);
                if (!g_cur->drawables.empty())
                    first_frame_ms = g_cur->drawables.front() - t0;
                // Wait for the first content. An editor that has drawn nothing after 500 ms and
                // takes no drawables (a CPU editor whose display cycle does not run off-screen) is
                // asked to display once, and that drawRect is timed and flagged "forced".
                const double content_until = t0 + 3000;
                while (g_first_content_at < 0 && now_ms() < content_until) {
                    pump(1);
                    if (g_first_content_at < 0 && now_ms() > t0 + 500 && g_cur->drawables.empty() &&
                        g_cur->cpu_draws == 0) {
                        [g_root display];
                        if (g_first_content_at >= 0)
                            g_first_content_via = "forced";
                        break;
                    }
                }
                g_seek_content = false;
                if (g_first_content_at >= 0)
                    first_content_ms = g_first_content_at - t0;
                pump(settle_ms);
                std::ostringstream n;
                n << "editor " << (int)sz.width << "x" << (int)sz.height;
                editor_note = n.str();
            }
        }
        std::map<uint32_t, double> before = pl->params();
        auto begin = [&](const std::string& name) {
            g_cur->end_ms = now_ms();
            auto after = pl->params();
            for (auto& [id, v] : after)
                if (before.count(id) && std::fabs(before[id] - v) > 1e-9)
                    g_cur->changed[id] = {before[id], v};
            before = after;
            Step s;
            s.name = name;
            s.start_ms = now_ms();
            cpu_times(&s.cpu_user_ms, &s.cpu_sys_ms);
            g_steps.push_back(s);
            g_cur = &g_steps.back();
        };
        if (editor && g_window && !script.empty()) {
            std::ifstream sc(script);
            std::string line;
            while (std::getline(sc, line)) {
                std::istringstream in(line);
                std::string op;
                in >> op;
                if (op.empty() || op[0] == '#')
                    continue;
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
                    pl->resize_editor(w, h, &g_cur->note);
                    pump(300);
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
                        const double t0 = now_ms();
                        const size_t f0 = g_cur->drawables.size();
                        g_in_handler = true;
                        pl->resize_editor(w0 + (w1 - w0) * t, h0 + (h1 - h0) * t, &scratch);
                        g_in_handler = false;
                        g_cur->event_ms.push_back(now_ms() - t0);
                        g_cur->event_start_ms.push_back(t0);
                        pump(ms);
                        g_cur->resize_step_frames.push_back((int)(g_cur->drawables.size() - f0));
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
                    // reopen <n> <settle_ms>: close the editor and open it again n times. Each
                    // reopen records create-to-attached and create-to-first-content, drawables
                    // taken while attaching, and, measured after the close, the physical
                    // footprint and the CAMetalLayers still alive (a leak keeps them).
                    int n = 1;
                    double settle = 500;
                    in >> n >> settle;
                    for (int k = 0; k < n; ++k) {
                        begin("reopen_close_" + std::to_string(k));
                        // The probe's main() runs inside one autorelease pool; drain what the
                        // close autoreleases, or every closed editor looks leaked.
                        g_target = nil; // the last hit view; holding it would keep the old editor
                        @autoreleasepool {
                            pl->close_editor();
                            for (NSView* sub in [g_window.contentView.subviews copy])
                                [sub removeFromSuperview];
                        }
                        for (int d = 0; d < 4; ++d)
                            @autoreleasepool {
                                pump(100);
                            }
                        ReopenRec rec;
                        rec.footprint_after_close_mb = footprint_mb();
                        rec.layers_alive_after_close = (int)[g_layers allObjects].count;
                        begin("reopen_" + std::to_string(k));
                        const double t0 = now_ms();
                        g_first_content_at = -1;
                        g_seek_content = true;
                        g_attach_frames = 0;
                        NSSize sz2 = NSZeroSize;
                        NSView* v2 = pl->open_editor(&sz2);
                        if (!v2) {
                            g_cur->note += "reopen: no editor ";
                            g_attach_frames = -1;
                            g_seek_content = false;
                            break;
                        }
                        [g_window setContentSize:sz2];
                        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
                        pl->attach_into(g_window.contentView);
                        hook_draw_rect(g_window.contentView);
                        rec.attach_frames = g_attach_frames;
                        g_attach_frames = -1;
                        rec.attached_ms = now_ms() - t0;
                        const double until2 = t0 + 3000;
                        while (g_first_content_at < 0 && now_ms() < until2) {
                            pump(1);
                            if (g_first_content_at < 0 && now_ms() > t0 + 500 &&
                                g_cur->drawables.empty() && g_cur->cpu_draws == 0) {
                                [g_root display];
                                break;
                            }
                        }
                        g_seek_content = false;
                        rec.first_content_ms =
                            g_first_content_at >= 0 ? g_first_content_at - t0 : -1;
                        g_reopens.push_back(rec);
                        pump(settle);
                    }
                } else if (op == "watch") {
                    // Passive: count presented frames and how many changed content. A CPU-drawn
                    // editor (no Metal frames) is sampled every 50 ms from its view tree instead.
                    double ms = 0;
                    in >> ms;
                    {
                        std::lock_guard<std::mutex> lk(g_watch_mu);
                        g_watch_frames = g_watch_changed = 0;
                        g_watch_have_prev = false;
                    }
                    const size_t f0 = g_cur->drawables.size();
                    g_watching = true;
                    pump(ms);
                    g_watching = false;
                    pump(100);
                    bool cpu = g_cur->drawables.size() == f0 && g_cur->cpu_draws > 0;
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
                            [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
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
        const bool state_ok = pl->state_round_trip(&state_note);
        g_cur->note += state_note;
        const std::string loaded_images = loaded_plugin_images();
        begin("end");
        g_audio_run = false;
        audio.join();
        if (editor && g_window) {
            pl->close_editor();
            [g_window orderOut:nil];
        }
        if (!wav.empty())
            write_wav(wav, out_l, out_r, (int)rate);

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
        rusage ru{};
        getrusage(RUSAGE_SELF, &ru);
        const double refresh_hz = [NSScreen mainScreen].maximumFramesPerSecond > 0
                                      ? (double)[NSScreen mainScreen].maximumFramesPerSecond
                                      : 60.0;
        // Every image added from the start of the plug-in load: path, ms after load start, ms since
        // the previous add, and whether it was added during load() (before the editor opened).
        std::string image_loads_json;
        {
            double prev = t_load0;
            for (auto& [path, t] : g_image_adds) {
                char b[1400];
                snprintf(b, sizeof b, "%s[\"%s\",%.3f,%.3f,%s]",
                         image_loads_json.empty() ? "" : ",", path.c_str(), t - t_load0, t - prev,
                         t <= t_load_end ? "true" : "false");
                image_loads_json += b;
                prev = t;
            }
        }
        // One instant on every clock, so probe times can be placed on a trace's timeline.
        double g_clk_probe_ms = now_ms();
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        unsigned long long g_clk_mach = mach_absolute_time() * tb.numer / tb.denom;
        unsigned long long g_clk_mono = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        unsigned long long g_clk_raw = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        unsigned long long g_clk_up = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

        FILE* f = fopen(out.c_str(), "w");
        fprintf(
            f,
            "{\"plugin\":\"%s\",\"format\":\"%s\",\"bundle\":\"%s\",\"rate\":%g,\"block\":%u,"
            "\"load_ms\":%.2f,"
            "\"latency_samples\":%g,\"editor_open_ms\":%.2f,\"editor_first_frame_ms\":%.2f,"
            "\"editor\":\"%s\","
            "\"output_rms_db\":%.2f,\"output_rms_db_editor_closed\":%.2f,\"state_ok\":%s,\"state\":"
            "\"%s\",\"max_rss_bytes\":%ld,\"loaded_images\":\"%s\",\"image_loads\":[%s],\"attach_"
            "frames\":%d,\"editor_first_content_ms\":%.2f,\"first_content_via\":\"%s\",\"refresh_"
            "hz\":%.1f,\"backing_scale\":%.1f,\"clock\":{\"probe_ms\":%.6f,\"mach_ns\":%llu,"
            "\"monotonic_ns\":%llu,\"monotonic_raw_ns\":%llu,\"uptime_raw_ns\":%llu},\"steps\":[\n",
            pl->name().c_str(), format.c_str(), bundle.c_str(), rate, block, load_ms, latency,
            editor_open_ms, first_frame_ms, editor_note.c_str(), rms_db, rms_closed_db,
            state_ok ? "true" : "false", state_note.c_str(), (long)ru.ru_maxrss,
            loaded_images.c_str(), image_loads_json.c_str(), attach_frames, first_content_ms,
            g_first_content_via.c_str(), refresh_hz,
            g_window ? (double)g_window.backingScaleFactor : 0.0, g_clk_probe_ms, g_clk_mach,
            g_clk_mono, g_clk_raw, g_clk_up);
        for (size_t i = 0; i + 1 < g_steps.size(); ++i) {
            const Step& s = g_steps[i];
            const Step& nx = g_steps[i + 1];
            std::vector<double> gaps, ev = s.event_ms, bl;
            for (size_t k = 1; k < s.drawables.size(); ++k)
                gaps.push_back(s.drawables[k] - s.drawables[k - 1]);
            int over = 0;
            {
                std::lock_guard<std::mutex> lk(g_block_mu);
                for (auto& b : g_blocks)
                    if (b.t_ms >= s.start_ms && b.t_ms < s.end_ms) {
                        bl.push_back(b.dur_ms);
                        if (b.dur_ms > g_budget_ms)
                            ++over;
                    }
            }
            double evt = 0;
            for (double e : ev)
                evt += e;
            fprintf(
                f,
                "%s{\"name\":\"%s\",\"duration_ms\":%.1f,\"frames\":%zu,\"frame_gap_p50\":%.2f,"
                "\"frame_gap_p95\":%.2f,\"frame_gap_max\":%.2f,"
                "\"events\":%zu,\"event_ms_total\":%.2f,\"event_ms_p50\":%.2f,\"event_ms_max\":%."
                "2f,"
                "\"inval_full\":%d,\"inval_partial\":%d,\"frames_per_event\":%.2f,"
                "\"audio_blocks\":%zu,\"block_ms_p50\":%.4f,\"block_ms_p99\":%.4f,\"block_ms_max\":"
                "%.4f,\"blocks_over_budget\":%d,"
                "\"cpu_ms\":%.1f,\"transaction_presents\":%d,\"cpu_draws\":%d,\"cpu_draw_ms\":%.2f,"
                "\"drawables_in_handler\":%d,\"presents_in_handler\":%d,\"presents\":%zu,"
                "\"presents_within_half_refresh\":%d,\"watch_frames\":%d,\"watch_changed\":%d,"
                "\"resize_step_frames\":[%s],\"resize_step_main_ms\":[%s],\"params_changed\":{",
                i ? "," : "", s.name.c_str(), s.end_ms - s.start_ms, s.drawables.size(),
                pct(gaps, .5), pct(gaps, .95),
                gaps.empty() ? 0 : *std::max_element(gaps.begin(), gaps.end()), ev.size(), evt,
                pct(ev, .5), ev.empty() ? 0 : *std::max_element(ev.begin(), ev.end()), s.inval_full,
                s.inval_partial, ev.empty() ? 0.0 : (double)s.drawables.size() / ev.size(),
                bl.size(), pct(bl, .5), pct(bl, .99),
                bl.empty() ? 0 : *std::max_element(bl.begin(), bl.end()), over,
                (nx.cpu_user_ms + nx.cpu_sys_ms) - (s.cpu_user_ms + s.cpu_sys_ms),
                s.transaction_presents, s.cpu_draws, s.cpu_draw_ms, s.drawables_in_handler,
                s.presents_in_handler, s.presents.size(),
                [&] {
                    int c = 0;
                    for (size_t k = 1; k < s.presents.size(); ++k)
                        if (s.presents[k] - s.presents[k - 1] < 500.0 / refresh_hz)
                            ++c;
                    return c;
                }(),
                s.watch_frames, s.watch_changed,
                [&] {
                    std::string r;
                    for (size_t k = 0; k < s.resize_step_frames.size(); ++k)
                        r += (k ? "," : "") + std::to_string(s.resize_step_frames[k]);
                    return r;
                }()
                    .c_str(),
                [&] {
                    std::string r;
                    if (!s.resize_step_frames.empty())
                        for (size_t k = 0; k < s.event_ms.size(); ++k) {
                            char b[32];
                            snprintf(b, sizeof b, "%s%.2f", k ? "," : "", s.event_ms[k]);
                            r += b;
                        }
                    return r;
                }()
                    .c_str());
            size_t k = 0;
            for (auto& [id, bv] : s.changed)
                fprintf(f, "%s\"%u\":[%g,%g]", k++ ? "," : "", id, bv.first, bv.second);
            fprintf(f, "},\"start_ms\":%.3f,\"end_ms\":%.3f,\"event_spans\":[", s.start_ms,
                    s.end_ms);
            for (size_t k = 0; k < s.event_ms.size() && k < s.event_start_ms.size(); ++k)
                fprintf(f, "%s[%.3f,%.3f]", k ? "," : "", s.event_start_ms[k], s.event_ms[k]);
            fprintf(f, "],\"note\":\"%s\"}\n", s.note.c_str());
        }
        fprintf(f, "],\"reopens\":[");
        for (size_t k = 0; k < g_reopens.size(); ++k) {
            const auto& r = g_reopens[k];
            fprintf(f,
                    "%s{\"attached_ms\":%.2f,\"first_content_ms\":%.2f,\"attach_frames\":%d,"
                    "\"footprint_after_close_mb\":%.2f,\"layers_alive_after_close\":%d}",
                    k ? "," : "", r.attached_ms, r.first_content_ms, r.attach_frames,
                    r.footprint_after_close_mb, r.layers_alive_after_close);
        }
        fprintf(f, "],\"checked_frames\":[");
        {
            std::lock_guard<std::mutex> lk(g_checked_mu);
            std::sort(g_checked.begin(), g_checked.end(),
                      [](const CheckedFrame& a, const CheckedFrame& b) { return a.t < b.t; });
            for (size_t k = 0; k < g_checked.size(); ++k) {
                const auto& c = g_checked[k];
                fprintf(f,
                        "%s{\"t\":%.3f,\"step\":\"%s\",\"w\":%zu,\"h\":%zu,\"uniform\":%s,"
                        "\"thumb\":\"%s\"}",
                        k ? ",\n" : "", c.t, c.step.c_str(), c.w, c.h, c.uniform ? "true" : "false",
                        c.thumb.c_str());
            }
        }
        fprintf(f, "]}\n");
        fclose(f);
        pl->shutdown();
        return 0;
    }
}
