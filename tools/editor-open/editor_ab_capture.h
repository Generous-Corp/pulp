// Frame readback and judgement, film and snapshots, input injection and the process footprint.
// Part of pulp-editor-ab-probe: included by editor_ab_probe.mm inside its anonymous namespace,
// in order (editor_ab_record.h, editor_ab_capture.h, editor_ab_session.h), so each sees the
// declarations of the ones before it.
#pragma once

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
// Graphics-tagged footprint, dirty and reclaimable, from footprint(1) on this process. It costs a
// subprocess, so it runs only at step ends and only with EDITOR_AB_FOOTPRINT_DETAIL=1. The result
// says how it was obtained: "ok" (footprint ran and printed its TOTAL line; no graphics line is a
// measured 0), "failed" (it did not run, exited non-zero or printed something unrecognised) or
// "disabled". EDITOR_AB_FOOTPRINT_CMD replaces the command, so a test can feed it known output.
bool g_footprint_detail = false;
const char* graphics_footprint(double* dirty_mb, double* reclaimable_mb) {
    *dirty_mb = *reclaimable_mb = -1;
    if (!g_footprint_detail)
        return "disabled";
    const char* over = getenv("EDITOR_AB_FOOTPRINT_CMD");
    const std::string cmd =
        over && *over ? std::string(over)
                      : "/usr/bin/footprint -p " + std::to_string(getpid()) + " 2>/dev/null";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p)
        return "failed";
    auto mb = [](double v, const char* unit) {
        const std::string u = unit;
        return u == "GB" ? v * 1024 : u == "MB" ? v : u == "KB" ? v / 1024 : v / 1048576;
    };
    char line[512];
    double d = 0, r = 0;
    bool total = false, bad = false;
    while (fgets(line, sizeof line, p)) {
        if (strstr(line, "TOTAL"))
            total = true;
        if (!strstr(line, "(graphics)"))
            continue;
        double dv = 0, cv = 0, rv = 0;
        char du[8] = {}, cu[8] = {}, ru[8] = {};
        if (sscanf(line, " %lf %7s %lf %7s %lf %7s", &dv, du, &cv, cu, &rv, ru) == 6) {
            d += mb(dv, du);
            r += mb(rv, ru);
        } else {
            bad = true; // a graphics line in a shape this reader does not know
        }
    }
    const int status = pclose(p);
    if (status != 0 || !total || bad)
        return "failed";
    *dirty_mb = d;
    *reclaimable_mb = r;
    return "ok";
}
double footprint_mb() {
    task_vm_info_data_t vm{};
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &n) != KERN_SUCCESS)
        return -1;
    return vm.phys_footprint / 1048576.0;
}
void cpu_times(double* user_ms, double* sys_ms);
