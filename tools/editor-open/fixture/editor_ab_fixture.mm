// SPDX-License-Identifier: MIT
// A CLAP effect whose Cocoa editor misbehaves on request, so pulp-editor-ab-probe can be run
// against a known plug-in and each of its observations checked against a known answer.
//
// The behaviour comes from EDITOR_AB_FIXTURE_MODE, or, when that is unset, from the bundle
// name: a copy named editor-ab-mode-<mode>.clap runs <mode>. Modes:
//   good                  Metal editor drawing content on the main thread; state restores.
//   super_draw            CPU editor: a drawRect: subclass that calls super over a base class
//                         that also overrides drawRect:.
//   cpu_late              CPU editor that draws only background until 700 ms after attach.
//   background_render     Metal editor that takes and presents drawables off the main thread.
//   reject_resize         says it can resize, then refuses every set_size.
//   fixed_size            says it cannot resize.
//   draw_after_close      keeps presenting from its detached layer after the editor is destroyed.
//   leak_view             keeps every destroyed editor view (and its layer) alive, stopped.
//   contents_set          CPU editor that presents by setting a CGImage as its layer's contents
//                         (no drawRect:, no drawable): background only for 400 ms, then content.
//   contents_blank        the same editor, but every image it sets is background only.
//   contents_oneshot      sets one content image at creation, before it is in a window, and never
//                         paints again.
//   contents_multilayer   every tick sets content on its layer and then a background-only image
//                         on a sublayer: two contents sets per screen update.
//   contents_anim         every tick sets an image whose content alternates between two places.
//   release_late          Metal editor whose view (and layer) is released 1.2 s after it is
//                         destroyed, stopped: slow teardown, not a leak.
//   hosting_layer         Metal editor in a layer-hosting view: the view sets its own layer, so
//                         the layer has no view delegate.
// Every mode hands out autoreleased references to its view while the editor is created and
// attached, as framework editors do; a host that drains its pool per event releases them.
//   noop_restore          state load reports success and restores nothing.
//   render_fail           process() fails on some blocks after setup succeeded.
//   blank_first_frame     presents background-only frames (one bright line) for 400 ms.
//   detached_first_frame  presents content from a layer in no window for 400 ms; the in-window
//                         layer shows a uniform fill meanwhile.
//   attach_fail           set_parent fails.
//   reopen_fail           set_parent succeeds the first time and fails on every reopen.
//   midi_only             a MIDI-only plug-in: no audio ports, one note port each way. Every 100
//                         blocks it emits note 60 (velocity 100) at frame 5, and its note-off at
//                         frame 5 fifty blocks later.
//   midi_echo, midi_raw_echo, midi_mpe_echo, midi_ump_echo: echo the selected input dialect.
//   midi_echo_no_audio_ports: echo CLAP notes without exposing the audio-ports extension.
//   midi_mono_audio_echo: echo CLAP notes only when the mono audio input carries a signal.
//   midi_param_echo: transpose after a gain change.
//   midi_param_undeclared: transpose if the host sends an unlisted gain ID.
//   midi_param_ignored: ignore the declared gain parameter in process().
//   midi_drop, midi_changed: drop the input or change its echoed key.
//   midi_sysex, midi_sysex_burst, midi_ump, midi_unsupported: exercise payload capture limits.
//   midi_port0, midi_port1: identical two-port layouts, different output destinations.
//   midi_render_fail: emit notes but report failed rendering.
//   midi_startup_overrun: spend CPU time over budget in the first process call.
//   midi_precise: native notes with a tiny nonzero velocity.
//   midi_wildcard_note_on, midi_wildcard_note_off: emit wildcard channel and key addresses.
//   audio_midi: audio output plus notes; only the audio path is measured.
//   audio_aux_mono, audio_aux_stereo: auxiliary inputs with different channel counts.
//   midi_no_ports         no audio ports and no note ports: nothing a host can measure.
//   no_factory            the entry returns no plug-in factory.
//   empty_factory         the factory lists no plug-ins.
// The descriptor name holds a quote and a backslash so the probe's JSON escaping is exercised;
// EDITOR_AB_FIXTURE_NAME overrides it.

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <clap/clap.h>

#include <atomic>
#include <array>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <time.h>
#include <vector>

namespace {

std::string g_mode = "good";
bool mode(const char* m) {
    return g_mode == m;
}
double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

constexpr uint32_t kW = 400, kH = 300;
constexpr uint32_t kBackground = 0xff202020; // BGRA in memory: dark grey
constexpr uint32_t kBright = 0xffe0c040;

// Fill `px` (w x h, BGRA) with one of the frames the fixture can present.
enum class Frame { content, uniform, background_line };
void paint(std::vector<uint32_t>& px, size_t w, size_t h, Frame f) {
    px.assign(w * h, kBackground);
    if (f == Frame::uniform)
        return;
    if (f == Frame::background_line) {
        // One white row on a row index divisible by 8, so a sparse luminance grid sees it: the
        // frame has contrast, yet under 2% of its pixels differ from the background.
        const size_t row = (h / 2) & ~(size_t)7;
        for (size_t x = 0; x < w; ++x)
            px[row * w + x] = 0xffffffff;
        return;
    }
    for (size_t y = h / 4; y < h * 3 / 4; ++y)
        for (size_t x = w / 8; x < w / 2; ++x)
            px[y * w + x] = kBright;
}

// Present one frame on `layer` by blitting a CPU-filled texture into its drawable.
void present(CAMetalLayer* layer, id<MTLCommandQueue> q, Frame f) {
    @autoreleasepool {
        id<CAMetalDrawable> d = [layer nextDrawable];
        if (!d)
            return;
        id<MTLTexture> t = d.texture;
        const size_t w = t.width, h = t.height;
        std::vector<uint32_t> px;
        paint(px, w, h, f);
        MTLTextureDescriptor* td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:w
                                                              height:h
                                                           mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> src = [q.device newTextureWithDescriptor:td];
        [src replaceRegion:MTLRegionMake2D(0, 0, w, h)
               mipmapLevel:0
                 withBytes:px.data()
               bytesPerRow:w * 4];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:src toTexture:t];
        [be endEncoding];
        [cb presentDrawable:d];
        [cb commit];
    }
}

CAMetalLayer* make_metal_layer(id<MTLDevice> dev) {
    CAMetalLayer* l = [CAMetalLayer layer];
    l.device = dev;
    l.pixelFormat = MTLPixelFormatBGRA8Unorm;
    l.framebufferOnly = NO;
    l.drawableSize = CGSizeMake(kW, kH);
    return l;
}

} // namespace

// ── Metal editor ────────────────────────────────────────────────────────────
@interface FxMetalView : NSView
@property(nonatomic, strong) CAMetalLayer* metalLayer;
@property(nonatomic, strong) CAMetalLayer* detachedLayer;
@property(nonatomic, strong) id<MTLCommandQueue> queue;
@property(nonatomic, strong) NSTimer* timer;
@property(nonatomic, strong) dispatch_source_t bgTimer;
@property(nonatomic) double attachedAt;
@end

@implementation FxMetalView
- (instancetype)initWithFrame:(NSRect)r {
    if ((self = [super initWithFrame:r])) {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        _queue = [dev newCommandQueue];
        _metalLayer = make_metal_layer(dev);
        if (mode("hosting_layer")) {
            self.layer = _metalLayer; // layer-hosting: AppKit does not make the view its delegate
            _metalLayer.delegate = nil;
        }
        self.wantsLayer = YES;
        _attachedAt = -1;
    }
    return self;
}
- (CALayer*)makeBackingLayer {
    return self.metalLayer;
}
- (void)setFrameSize:(NSSize)s {
    [super setFrameSize:s];
    const CGFloat scale = self.window ? self.window.backingScaleFactor : 1.0;
    self.metalLayer.drawableSize =
        CGSizeMake(std::max(1.0, s.width * scale), std::max(1.0, s.height * scale));
}
- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    if (self.window) {
        [self setFrameSize:self.frame.size];
        if (self.attachedAt < 0)
            self.attachedAt = now_ms();
    }
}
- (Frame)frameKind {
    const double since = self.attachedAt < 0 ? 0 : now_ms() - self.attachedAt;
    if (mode("blank_first_frame") && since < 400)
        return Frame::background_line;
    if (mode("detached_first_frame") && since < 400)
        return Frame::uniform;
    return Frame::content;
}
- (void)tick {
    if (mode("detached_first_frame") && self.attachedAt >= 0 && now_ms() - self.attachedAt < 400) {
        if (!self.detachedLayer)
            self.detachedLayer = make_metal_layer(self.queue.device);
        present(self.detachedLayer, self.queue, Frame::content);
    }
    present(self.metalLayer, self.queue, [self frameKind]);
}
- (void)start {
    if (mode("background_render")) {
        dispatch_queue_t q =
            dispatch_queue_create("editor-ab-fixture.render", DISPATCH_QUEUE_SERIAL);
        self.bgTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
        dispatch_source_set_timer(self.bgTimer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 60,
                                  NSEC_PER_MSEC);
        CAMetalLayer* layer = self.metalLayer;
        id<MTLCommandQueue> cq = self.queue;
        dispatch_source_set_event_handler(self.bgTimer, ^{
          present(layer, cq, Frame::content);
        });
        dispatch_resume(self.bgTimer);
        return;
    }
    __weak FxMetalView* weakSelf = self;
    self.timer = [NSTimer timerWithTimeInterval:1.0 / 60
                                        repeats:YES
                                          block:^(NSTimer*) {
                                            [weakSelf tick];
                                          }];
    [[NSRunLoop mainRunLoop] addTimer:self.timer forMode:NSRunLoopCommonModes];
}
- (void)stop {
    [self.timer invalidate];
    self.timer = nil;
    if (self.bgTimer) {
        dispatch_source_cancel(self.bgTimer);
        self.bgTimer = nil;
    }
}
@end

// ── CPU editor ──────────────────────────────────────────────────────────────
double g_cpu_attached_at = -1;
bool cpu_content_ready() {
    if (!mode("cpu_late"))
        return true;
    return g_cpu_attached_at >= 0 && now_ms() - g_cpu_attached_at >= 700;
}

@interface FxBaseView : NSView
@end
@implementation FxBaseView
- (void)drawRect:(NSRect)r {
    (void)r;
    [[NSColor colorWithCalibratedWhite:0.125 alpha:1] setFill];
    NSRectFill(self.bounds);
    if (cpu_content_ready()) {
        [[NSColor colorWithCalibratedRed:0.25 green:0.75 blue:0.88 alpha:1] setFill];
        NSRectFill(
            NSInsetRect(self.bounds, self.bounds.size.width / 4, self.bounds.size.height / 4));
    }
}
@end

@interface FxSubView : FxBaseView
@end
@implementation FxSubView
- (void)drawRect:(NSRect)r {
    [super drawRect:r];
    if (cpu_content_ready()) {
        [[NSColor whiteColor] setFill];
        NSRectFill(NSMakeRect(4, 4, 24, 24));
    }
}
@end

@interface FxCpuRoot : NSView
@property(nonatomic, strong) NSTimer* late;
@end
@implementation FxCpuRoot
- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    if (!self.window || g_cpu_attached_at >= 0)
        return;
    g_cpu_attached_at = now_ms();
    if (mode("cpu_late")) {
        __weak FxCpuRoot* weakSelf = self;
        self.late = [NSTimer timerWithTimeInterval:0.72
                                           repeats:NO
                                             block:^(NSTimer*) {
                                               for (NSView* v in weakSelf.subviews)
                                                   [v setNeedsDisplay:YES];
                                             }];
        [[NSRunLoop mainRunLoop] addTimer:self.late forMode:NSRunLoopCommonModes];
    }
}
@end

// A CPU editor that never draws in drawRect: and takes no drawable: every 1/60 s it renders a
// CGImage and sets it as its layer's contents. contents_set shows background only for 400 ms after
// it is attached, then a white square; contents_blank never shows anything but background.
@interface FxContentsView : NSView
@property(nonatomic, strong) NSTimer* tick;
@property(nonatomic) double attachedAt;
@property(nonatomic) int ticks;
@property(nonatomic, strong) CALayer* under;
@end
CGImageRef fx_image(bool content, int offset) {
    const size_t w = 64, h = 48;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx =
        CGBitmapContextCreate(nullptr, w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    CGContextSetRGBFillColor(ctx, 0.1, 0.1, 0.12, 1);
    CGContextFillRect(ctx, CGRectMake(0, 0, w, h));
    if (content) {
        CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
        CGContextFillRect(ctx, CGRectMake(8 + offset % 24, 8, 32, 24));
    }
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return img;
}
@implementation FxContentsView
- (instancetype)initWithFrame:(NSRect)r {
    if ((self = [super initWithFrame:r])) {
        self.wantsLayer = YES;
        _attachedAt = -1;
        if (mode("contents_oneshot")) {
            CGImageRef img = fx_image(true, 0);
            self.layer.contents = (__bridge id)img;
            CGImageRelease(img);
        }
        if (mode("contents_multilayer")) {
            _under = [CALayer layer];
            _under.frame = CGRectMake(0, 0, r.size.width / 2, r.size.height / 2);
            [self.layer addSublayer:_under];
        }
    }
    return self;
}
- (BOOL)wantsUpdateLayer {
    return YES;
}
- (void)updateLayer {
}
- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    [self.tick invalidate];
    self.tick = nil;
    if (!self.window || mode("contents_oneshot"))
        return;
    self.attachedAt = now_ms();
    __weak FxContentsView* weakSelf = self;
    self.tick = [NSTimer timerWithTimeInterval:1.0 / 60
                                       repeats:YES
                                         block:^(NSTimer*) {
                                           [weakSelf paint];
                                         }];
    [[NSRunLoop mainRunLoop] addTimer:self.tick forMode:NSRunLoopCommonModes];
}
- (void)paint {
    ++self.ticks;
    if (mode("contents_multilayer") || mode("contents_anim")) {
        CGImageRef img = fx_image(true, mode("contents_anim") ? (self.ticks % 2) * 20 : 0);
        self.layer.contents = (__bridge id)img;
        CGImageRelease(img);
        if (self.under) {
            CGImageRef bg = fx_image(false, 0);
            self.under.contents = (__bridge id)bg;
            CGImageRelease(bg);
        }
        return;
    }
    const size_t w = 64, h = 48;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx =
        CGBitmapContextCreate(nullptr, w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    CGContextSetRGBFillColor(ctx, 0.1, 0.1, 0.12, 1);
    CGContextFillRect(ctx, CGRectMake(0, 0, w, h));
    if (mode("contents_set") && now_ms() - self.attachedAt >= 400) {
        CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
        CGContextFillRect(ctx, CGRectMake(8, 8, 32, 24));
    }
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    self.layer.contents = (__bridge id)img;
    CGImageRelease(img);
}
@end

namespace {

// ── plug-in ─────────────────────────────────────────────────────────────────
const char* kFeatures[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, nullptr};
clap_plugin_descriptor_t kDesc{CLAP_VERSION_INIT,
                               "org.pulp.editor-ab-fixture",
                               "Editor \"AB\" \\ Fixture",
                               "Pulp",
                               "",
                               "",
                               "",
                               "1.0",
                               "Fixture for pulp-editor-ab-probe",
                               kFeatures};

struct Fixture {
    clap_plugin_t plugin{};
    std::atomic<double> gain{0.5}, tone{3.0};
    std::atomic<uint64_t> blocks{0};
    size_t mpe_config_progress = 0;
    NSView* editor = nil;
    FxMetalView* metal = nil;
    uint32_t w = kW, h = kH;
};
Fixture* fx(const clap_plugin_t* p) {
    return (Fixture*)p->plugin_data;
}

// Parameters: 1 gain [0, 1], 2 tone [0, 10] stepped. Both automatable.
uint32_t params_count(const clap_plugin_t*) {
    return 2;
}
bool params_info(const clap_plugin_t*, uint32_t i, clap_param_info_t* info) {
    if (i > 1)
        return false;
    *info = {};
    info->id = i + 1;
    info->flags = CLAP_PARAM_IS_AUTOMATABLE | (i == 1 ? CLAP_PARAM_IS_STEPPED : 0);
    std::strncpy(info->name, i == 0 ? "gain" : "tone", sizeof info->name - 1);
    info->min_value = 0;
    info->max_value = i == 0 ? 1 : 10;
    info->default_value = i == 0 ? 0.5 : 3;
    return true;
}
bool params_value(const clap_plugin_t* p, clap_id id, double* v) {
    if (id == 1 && mode("midi_startup_overrun")) {
        // The probe reads the initial parameters before opening the first step. Wait for the
        // first process call to enter so its block start is outside every step.
        using namespace std::chrono_literals;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (fx(p)->blocks.load(std::memory_order_relaxed) == 0 &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
    }
    if (id == 1 || (id == 3 && mode("midi_param_undeclared")))
        *v = fx(p)->gain;
    else if (id == 2)
        *v = fx(p)->tone;
    else
        return false;
    return true;
}
bool params_v2t(const clap_plugin_t*, clap_id, double v, char* out, uint32_t n) {
    snprintf(out, n, "%g", v);
    return true;
}
bool params_t2v(const clap_plugin_t*, clap_id, const char* t, double* v) {
    *v = atof(t);
    return true;
}
void apply_events(Fixture* f, const clap_input_events_t* in, bool ignore_gain = false) {
    if (!in)
        return;
    for (uint32_t i = 0, n = in->size(in); i < n; ++i) {
        const clap_event_header_t* h = in->get(in, i);
        if (h->space_id != CLAP_CORE_EVENT_SPACE_ID || h->type != CLAP_EVENT_PARAM_VALUE)
            continue;
        auto* e = (const clap_event_param_value_t*)h;
        if (e->param_id == 2)
            f->tone = e->value;
        else if (!ignore_gain &&
                 (e->param_id == 1 || (e->param_id == 3 && mode("midi_param_undeclared"))))
            f->gain = e->value;
    }
}
void params_flush(const clap_plugin_t* p, const clap_input_events_t* in,
                  const clap_output_events_t*) {
    apply_events(fx(p), in);
}
const clap_plugin_params_t kParams{params_count, params_info, params_value,
                                   params_v2t,   params_t2v,  params_flush};

// State: gain and tone as two doubles.
bool state_save(const clap_plugin_t* p, const clap_ostream_t* os) {
    const double v[2] = {fx(p)->gain, fx(p)->tone};
    return os->write(os, v, sizeof v) == (int64_t)sizeof v;
}
bool state_load(const clap_plugin_t* p, const clap_istream_t* is) {
    double v[2] = {};
    if (is->read(is, v, sizeof v) != (int64_t)sizeof v)
        return false;
    if (mode("noop_restore"))
        return true;
    fx(p)->gain = v[0];
    fx(p)->tone = v[1];
    return true;
}
const clap_plugin_state_t kState{state_save, state_load};

bool midi_mode() {
    return g_mode.rfind("midi_", 0) == 0;
}
uint32_t ports_count(const clap_plugin_t*, bool is_input) {
    if (mode("midi_mono_audio_echo"))
        return is_input ? 1 : 0;
    if (midi_mode())
        return 0;
    return is_input && (mode("audio_aux_mono") || mode("audio_aux_stereo")) ? 2 : 1;
}
bool ports_get(const clap_plugin_t*, uint32_t i, bool is_input, clap_audio_port_info_t* info) {
    if (i >= ports_count(nullptr, is_input))
        return false;
    *info = {};
    info->id = 2 * i + (is_input ? 0 : 1);
    std::strncpy(info->name, is_input ? "in" : "out", sizeof info->name - 1);
    info->flags = i == 0 ? CLAP_AUDIO_PORT_IS_MAIN : 0;
    info->channel_count =
        mode("midi_mono_audio_echo") || (i == 1 && mode("audio_aux_mono")) ? 1 : 2;
    info->channel_count =
        mode("midi_mono_audio_echo") || (i == 1 && mode("audio_aux_mono")) ? 1 : 2;
    info->port_type = info->channel_count == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}
const clap_plugin_audio_ports_t kPorts{ports_count, ports_get};

uint32_t note_ports_count(const clap_plugin_t*, bool is_input) {
    if ((!midi_mode() && !mode("audio_midi")) || mode("midi_no_ports"))
        return 0;
    return !is_input && (mode("midi_port0") || mode("midi_port1")) ? 2 : 1;
}
bool note_ports_get(const clap_plugin_t*, uint32_t i, bool is_input, clap_note_port_info_t* info) {
    if (i >= note_ports_count(nullptr, is_input))
        return false;
    *info = {};
    info->id = 2 * i + (is_input ? 2 : 3);
    info->supported_dialects =
        CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI2;
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    if (is_input && (mode("midi_raw_echo") || mode("midi_ump_echo"))) {
        info->supported_dialects =
            mode("midi_raw_echo") ? CLAP_NOTE_DIALECT_MIDI : CLAP_NOTE_DIALECT_MIDI2;
        info->preferred_dialect = info->supported_dialects;
    }
    if (is_input && mode("midi_raw_pref_echo"))
        info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;
    if (is_input && (mode("audio_midi") || mode("midi_mpe_echo"))) {
        info->supported_dialects = CLAP_NOTE_DIALECT_MIDI_MPE;
        info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI_MPE;
    }
    std::strncpy(info->name, is_input ? "notes in" : "notes out", sizeof info->name - 1);
    return true;
}
const clap_plugin_note_ports_t kNotePorts{note_ports_count, note_ports_get};

// midi_only's output: note 60 on at frame 5 of every hundredth block, off fifty blocks later.
void emit_midi(const clap_process_t* pr, uint64_t b) {
    if (b % 100 != 0 && b % 100 != 50)
        return;
    clap_event_note_t e{};
    e.header = {sizeof(e), 5, CLAP_CORE_EVENT_SPACE_ID,
                (uint16_t)(b % 100 == 0 ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF), 0};
    e.note_id = -1;
    e.port_index = mode("midi_port1") ? 1 : 0;
    e.channel = 0;
    e.key = 60;
    e.velocity = b % 100 == 0 ? (mode("midi_precise") ? 1e-30 : 100.0 / 127.0) : 0.0;
    if (e.header.type == CLAP_EVENT_NOTE_ON && mode("midi_wildcard_note_on")) {
        e.channel = -1;
        pr->out_events->try_push(pr->out_events, &e.header);
        e.channel = 0;
        e.key = -1;
    } else if (e.header.type == CLAP_EVENT_NOTE_OFF && mode("midi_wildcard_note_off")) {
        e.channel = -1;
        e.key = -1;
    }
    pr->out_events->try_push(pr->out_events, &e.header);
}

// Echo only input in the advertised dialect; an absent stimulus produces no output.
void echo_midi(Fixture* f, const clap_process_t* pr) {
    if (mode("midi_drop"))
        return;
    const bool raw = mode("midi_raw_echo") || mode("midi_raw_pref_echo");
    const bool mpe = mode("midi_mpe_echo");
    const bool ump = mode("midi_ump_echo");
    constexpr uint8_t zone[3][3] = {{0xb0, 101, 0}, {0xb0, 100, 6}, {0xb0, 6, 1}};
    for (uint32_t i = 0; i < pr->in_events->size(pr->in_events); ++i) {
        const auto* h = pr->in_events->get(pr->in_events, i);
        if (h->space_id != CLAP_CORE_EVENT_SPACE_ID)
            continue;
        if ((raw || mpe) && h->type == CLAP_EVENT_MIDI) {
            auto e = *(const clap_event_midi_t*)h;
            if (mpe) {
                if (f->mpe_config_progress < 3) {
                    if (std::memcmp(e.data, zone[f->mpe_config_progress], 3) == 0)
                        ++f->mpe_config_progress;
                    continue;
                }
                if (e.data[0] != 0x91 && e.data[0] != 0x81)
                    continue;
            }
            e.header.time = 5;
            pr->out_events->try_push(pr->out_events, &e.header);
        } else if (ump && h->type == CLAP_EVENT_MIDI2) {
            auto e = *(const clap_event_midi2_t*)h;
            e.header.time = 5;
            pr->out_events->try_push(pr->out_events, &e.header);
        } else if (!raw && !mpe && !ump &&
                   (h->type == CLAP_EVENT_NOTE_ON || h->type == CLAP_EVENT_NOTE_OFF)) {
            auto e = *(const clap_event_note_t*)h;
            e.header.time = 5;
            if (mode("midi_changed") || (g_mode.rfind("midi_param_", 0) == 0 && f->gain < 0.5))
                ++e.key;
            pr->out_events->try_push(pr->out_events, &e.header);
        }
    }
}

void emit_payload(const clap_process_t* pr, uint64_t b) {
    if (mode("midi_sysex_burst")) {
        if (b >= 16)
            return;
        static const auto bytes = [] {
            std::array<uint8_t, 32768> data{};
            data[0] = 0xf0;
            data[1] = 0x7d;
            data.back() = 0xf7;
            return data;
        }();
        clap_event_midi_sysex_t e{};
        e.header = {sizeof(e), 5, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI_SYSEX, 0};
        e.buffer = bytes.data();
        e.size = (uint32_t)bytes.size();
        pr->out_events->try_push(pr->out_events, &e.header);
        return;
    }
    if (b % 100 != 0)
        return;
    if (mode("midi_sysex")) {
        const uint8_t bytes[] = {0xf0, 0x7d, 1, 2, 3, 0xf7};
        clap_event_midi_sysex_t e{};
        e.header = {sizeof(e), 5, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI_SYSEX, 0};
        e.buffer = bytes;
        e.size = sizeof(bytes);
        pr->out_events->try_push(pr->out_events, &e.header);
    } else if (mode("midi_ump")) {
        clap_event_midi2_t e{};
        e.header = {sizeof(e), 5, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI2, 0};
        e.data[0] = 0x40903c00u;
        e.data[1] = 0xc9920000u;
        pr->out_events->try_push(pr->out_events, &e.header);
    } else {
        clap_event_note_expression_t e{};
        e.header = {sizeof(e), 5, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_NOTE_EXPRESSION, 0};
        e.expression_id = CLAP_NOTE_EXPRESSION_TUNING;
        e.note_id = -1;
        e.key = 60;
        e.value = 0.5;
        pr->out_events->try_push(pr->out_events, &e.header);
    }
}

// GUI.
bool gui_api(const clap_plugin_t*, const char* api, bool floating) {
    return !floating && std::strcmp(api, CLAP_WINDOW_API_COCOA) == 0;
}
bool gui_pref(const clap_plugin_t*, const char** api, bool* floating) {
    *api = CLAP_WINDOW_API_COCOA;
    *floating = false;
    return true;
}
// An autoreleased collection holding the view: it keeps the view alive until the caller's
// autorelease pool drains.
__attribute__((noinline)) void hand_out_autoreleased(NSView* v) {
    NSArray* held = [NSArray arrayWithObject:v];
    (void)held.count;
    CFRetain((__bridge CFTypeRef)held);
    CFAutorelease((__bridge CFTypeRef)held);
}
bool gui_create(const clap_plugin_t* p, const char* api, bool floating) {
    if (!gui_api(p, api, floating))
        return false;
    Fixture* f = fx(p);
    const NSRect r = NSMakeRect(0, 0, f->w, f->h);
    if (mode("super_draw") || mode("cpu_late")) {
        g_cpu_attached_at = -1;
        FxCpuRoot* root = [[FxCpuRoot alloc] initWithFrame:r];
        FxBaseView* base = [[FxBaseView alloc] initWithFrame:NSMakeRect(0, 0, f->w / 2, f->h)];
        FxSubView* sub = [[FxSubView alloc] initWithFrame:NSMakeRect(f->w / 2, 0, f->w / 2, f->h)];
        base.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        sub.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [root addSubview:base];
        [root addSubview:sub];
        f->editor = root;
    } else if (mode("contents_set") || mode("contents_blank") || mode("contents_oneshot") ||
               mode("contents_multilayer") || mode("contents_anim")) {
        f->editor = [[FxContentsView alloc] initWithFrame:r];
    } else {
        f->metal = [[FxMetalView alloc] initWithFrame:r];
        f->editor = f->metal;
    }
    f->editor.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    hand_out_autoreleased(f->editor);
    return true;
}
void gui_destroy(const clap_plugin_t* p) {
    Fixture* f = fx(p);
    [f->editor removeFromSuperview];
    // draw_after_close keeps the view alive with its render timer running, so the detached
    // layer keeps presenting.
    static NSMutableArray* leaked = [NSMutableArray array];
    if (f->metal && mode("draw_after_close"))
        [leaked addObject:f->metal];
    else if (f->metal)
        [f->metal stop];
    if (f->metal && mode("leak_view"))
        [leaked addObject:f->metal];
    if (f->metal && mode("release_late")) {
        __block FxMetalView* held = f->metal;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.2 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
                         held = nil;
                       });
    }
    if ([f->editor isKindOfClass:[FxContentsView class]])
        [((FxContentsView*)f->editor).tick invalidate];
    f->metal = nil;
    f->editor = nil;
}
bool gui_scale(const clap_plugin_t*, double) {
    return true;
}
bool gui_get_size(const clap_plugin_t* p, uint32_t* w, uint32_t* h) {
    *w = fx(p)->w;
    *h = fx(p)->h;
    return true;
}
bool gui_can_resize(const clap_plugin_t*) {
    return !mode("fixed_size");
}
bool gui_hints(const clap_plugin_t*, clap_gui_resize_hints_t*) {
    return false;
}
bool gui_adjust(const clap_plugin_t*, uint32_t*, uint32_t*) {
    return true;
}
bool gui_set_size(const clap_plugin_t* p, uint32_t w, uint32_t h) {
    if (mode("reject_resize") || mode("fixed_size"))
        return false;
    Fixture* f = fx(p);
    f->w = w;
    f->h = h;
    [f->editor setFrameSize:NSMakeSize(w, h)];
    return true;
}
bool gui_set_parent(const clap_plugin_t* p, const clap_window_t* win) {
    Fixture* f = fx(p);
    static int attaches = 0;
    if (mode("attach_fail") || (mode("reopen_fail") && ++attaches > 1) || !f->editor || !win ||
        !win->cocoa)
        return false;
    NSView* parent = (__bridge NSView*)win->cocoa;
    f->editor.frame = NSMakeRect(0, 0, f->w, f->h);
    [parent addSubview:f->editor];
    hand_out_autoreleased(f->editor);
    if (f->metal)
        [f->metal start];
    return true;
}
bool gui_transient(const clap_plugin_t*, const clap_window_t*) {
    return false;
}
void gui_title(const clap_plugin_t*, const char*) {}
bool gui_show(const clap_plugin_t*) {
    return true;
}
bool gui_hide(const clap_plugin_t*) {
    return true;
}
const clap_plugin_gui_t kGui{gui_api,        gui_pref,       gui_create, gui_destroy, gui_scale,
                             gui_get_size,   gui_can_resize, gui_hints,  gui_adjust,  gui_set_size,
                             gui_set_parent, gui_transient,  gui_title,  gui_show,    gui_hide};

bool p_init(const clap_plugin_t*) {
    return true;
}
void p_destroy(const clap_plugin_t* p) {
    delete fx(p);
}
bool p_activate(const clap_plugin_t*, double, uint32_t, uint32_t) {
    return true;
}
void p_deactivate(const clap_plugin_t*) {}
bool p_start(const clap_plugin_t*) {
    return true;
}
void p_stop(const clap_plugin_t*) {}
void p_reset(const clap_plugin_t*) {}
// Output = input * gain. render_fail: from block 50 on, every fourth block writes a 0.9 DC
// level the input never reaches and reports an error.
clap_process_status p_process(const clap_plugin_t* p, const clap_process_t* pr) {
    Fixture* f = fx(p);
    apply_events(f, pr->in_events, mode("midi_param_ignored"));
    const uint64_t b = f->blocks++;
    if (midi_mode()) {
        if (b == 0 && mode("midi_startup_overrun")) {
            // Charge the render thread 25 ms of CPU time even if it is briefly preempted.
            const uint64_t deadline = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) + 25'000'000;
            while (clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) < deadline) {
            }
        }
        if (mode("midi_mono_audio_echo")) {
            if (pr->audio_inputs_count != 1 || pr->audio_inputs[0].channel_count != 1 ||
                !pr->audio_inputs[0].data32 || !pr->audio_inputs[0].data32[0])
                return CLAP_PROCESS_ERROR;
            const float* mono = pr->audio_inputs[0].data32[0];
            if (std::any_of(mono, mono + pr->frames_count,
                            [](float sample) { return std::fabs(sample) > 0.1f; }))
                echo_midi(f, pr);
        } else if (mode("midi_echo") || mode("midi_echo_no_audio_ports") || mode("midi_raw_echo") ||
                   mode("midi_raw_pref_echo") || mode("midi_ump_echo") || mode("midi_mpe_echo") ||
                   g_mode.rfind("midi_param_", 0) == 0 || mode("midi_drop") || mode("midi_changed"))
    } else if (mode("midi_echo") || mode("midi_echo_no_audio_ports") || mode("midi_raw_echo") ||
               mode("midi_raw_pref_echo") || mode("midi_ump_echo") || mode("midi_mpe_echo") ||
               g_mode.rfind("midi_param_", 0) == 0 || mode("midi_drop") || mode("midi_changed"))
        echo_midi(f, pr);
    else if (mode("midi_sysex") || mode("midi_sysex_burst") || mode("midi_ump") ||
             mode("midi_unsupported"))
        emit_payload(pr, b);
    else
        emit_midi(pr, b);
    return mode("midi_render_fail") && b % 50 == 0 ? CLAP_PROCESS_ERROR : CLAP_PROCESS_CONTINUE;
}
if (mode("audio_midi"))
    emit_midi(pr, b);
if (pr->audio_outputs_count < 1 || pr->audio_inputs_count < 1)
    return CLAP_PROCESS_ERROR;
const bool fail = mode("render_fail") && b >= 50 && b % 4 == 0;
const float g = (float)f->gain.load();
for (uint32_t c = 0; c < 2; ++c) {
    float* out = pr->audio_outputs[0].data32[c];
    const float* in = pr->audio_inputs[0].data32[c];
    for (uint32_t i = 0; i < pr->frames_count; ++i)
        out[i] = fail ? 0.9f : in[i] * g;
}
    return fail ? CLAP_PROCESS_ERROR : CLAP_PROCESS_CONTINUE;
}
const void* p_ext(const clap_plugin_t*, const char* id) {
    if (!std::strcmp(id, CLAP_EXT_PARAMS))
        return &kParams;
    if (!std::strcmp(id, CLAP_EXT_STATE))
        return &kState;
    if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS))
        return mode("midi_echo_no_audio_ports") ? nullptr : &kPorts;
    if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS))
        return &kNotePorts;
    if (!std::strcmp(id, CLAP_EXT_GUI))
        return &kGui;
    return nullptr;
}
void p_main(const clap_plugin_t*) {}

uint32_t f_count(const clap_plugin_factory_t*) {
    return mode("empty_factory") ? 0 : 1;
}
const clap_plugin_descriptor_t* f_desc(const clap_plugin_factory_t*, uint32_t i) {
    return i == 0 && !mode("empty_factory") ? &kDesc : nullptr;
}
const clap_plugin_t* f_create(const clap_plugin_factory_t*, const clap_host_t*, const char* id) {
    if (!id || std::strcmp(id, kDesc.id) != 0)
        return nullptr;
    auto* f = new Fixture;
    clap_plugin_t& p = f->plugin;
    p.desc = &kDesc;
    p.plugin_data = f;
    p.init = p_init;
    p.destroy = p_destroy;
    p.activate = p_activate;
    p.deactivate = p_deactivate;
    p.start_processing = p_start;
    p.stop_processing = p_stop;
    p.reset = p_reset;
    p.process = p_process;
    p.get_extension = p_ext;
    p.on_main_thread = p_main;
    return &f->plugin;
}
const clap_plugin_factory_t kFactory{f_count, f_desc, f_create};

bool e_init(const char* path) {
    // EDITOR_AB_FIXTURE_NAME replaces the descriptor name (a probe that cannot escape JSON can
    // then still be run against the other modes).
    static std::string name;
    if (const char* n = getenv("EDITOR_AB_FIXTURE_NAME"); n && *n) {
        name = n;
        kDesc.name = name.c_str();
    }
    if (const char* m = getenv("EDITOR_AB_FIXTURE_MODE"); m && *m) {
        g_mode = m;
        return true;
    }
    const std::string p = path ? path : "";
    const std::string key = "editor-ab-mode-";
    const size_t at = p.rfind(key);
    if (at != std::string::npos) {
        const size_t end = p.find(".clap", at);
        g_mode = p.substr(at + key.size(),
                          end == std::string::npos ? std::string::npos : end - at - key.size());
    }
    return true;
}
void e_deinit() {}
const void* e_factory(const char* id) {
    if (mode("no_factory") || std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) != 0)
        return nullptr;
    return &kFactory;
}

} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{CLAP_VERSION_INIT, e_init, e_deinit,
                                                            e_factory};
