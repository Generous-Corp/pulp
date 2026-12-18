// What a plug-in editor's first presented frame shows, measured on the two
// editor stacks Pulp ships: the Pulp-UI editor (ViewBridge + the macOS GPU
// plug-in host) and the Vellum-UI editor (pulp::vellum's scripted editor in
// Vellum's macOS GPU plug-in host).
//
// This is a measurement, not a contract. Each stack opens the same scripted
// documents through its production open path and captures the frame it would
// present first, then one frame per display-link tick. Every frame is
// classified against two references taken on the same stack:
//
//   background  an editor whose document creates nothing (`void 0;`)
//   settled     the same editor once its frame has stopped changing
//
// A frame within the noise floor of `settled` is "settled", one within the
// floor of `background` is "background", anything else is "partial". Every
// row runs with and without a declared design viewport. The table is printed
// to stdout (ROW/CTL lines); only properties that do not depend on the answer
// are asserted (the references differ, a repeat capture is identical, a
// deliberately partial frame classifies as partial, the document's deferred
// callbacks all ran). PULP_FFAB_DUMP_DIR keeps each row's PNGs.
//
// The file builds twice, once per stack (PULP_FFAB_STACK_PULP or
// PULP_FFAB_STACK_VELLUM), so each process carries one GPU stack and one copy
// of every statically linked runtime.

#include <TargetConditionals.h>

#if TARGET_OS_OSX

#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>

#include <catch2/catch_test_macros.hpp>

#include <pulp/format/editor_assets.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/state/store.hpp>

#if defined(PULP_FFAB_STACK_PULP)
#include <pulp/format/editor_idle_pump.hpp>
#include <pulp/format/gpu_host_select.hpp>
#include <pulp/format/view_bridge.hpp>
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/scripted_ui.hpp>
#elif defined(PULP_FFAB_STACK_VELLUM)
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/editor_host.hpp>
#include <pulp/vellum/scripted_editor.hpp>

#include <vellum/view/plugin_view_host.hpp>
#include <vellum/view/view.hpp>
#else
#error "define PULP_FFAB_STACK_PULP or PULP_FFAB_STACK_VELLUM"
#endif

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

#if defined(PULP_FFAB_STACK_PULP)
constexpr const char* kStack = "pulp-ui";
#else
constexpr const char* kStack = "vellum-ui";
#endif

/// The most manual ticks an open is sampled for.
constexpr int kTicks = 60;
/// Sampling stops early once a frame was presented, every deferred stage ran
/// and this many consecutive samples are pixel-identical: the editor has
/// stopped changing, so further samples only repeat it. Waiting for a count of
/// samples, not for time, keeps the test's length independent of how fast the
/// machine reads frames back (a hosted runner's paravirtual GPU is several
/// times slower than a Mac's).
constexpr int kStableSamples = 8;
constexpr auto kTickPeriod = std::chrono::milliseconds(16);
/// Per-channel tolerance when two pixels are compared.
constexpr int kChannelTolerance = 2;

// ── Documents ──────────────────────────────────────────────────────────────

enum class Doc {
    empty,
    static_doc,
    settling_plain,
    settling_react,
    /// Pulp only: the settling-react document in a session with the runtime
    /// import API on, the @pulp/react captured-document lane.
    settling_react_import,
    partial_control
};

const char* doc_name(Doc d) {
    switch (d) {
    case Doc::empty:
        return "empty";
    case Doc::static_doc:
        return "static";
    case Doc::settling_plain:
        return "settling-raf";
    case Doc::settling_react:
        return "settling-react";
    case Doc::settling_react_import:
        return "settling-react+import";
    case Doc::partial_control:
        return "partial-control";
    }
    return "?";
}

// Parameters the document reports through, so the measurement knows what ran
// without reading pixels. Range 0..1, so plain and normalized values agree.
enum ParamId : pulp::state::ParamID {
    kSettleApi = 1,    ///< __pulpRuntimeSettle__ exists in this realm
    kRaf1 = 2,         ///< the first requestAnimationFrame callback ran
    kRaf2 = 3,         ///< the nested requestAnimationFrame callback ran
    kTimeout = 4,      ///< the setTimeout(0) queued by the nested frame ran
    kSettleCalled = 5, ///< the document called __pulpRuntimeSettle__
};

// Four labels in creation order. Both stacks lay them out as a flex column and
// ignore the numeric position arguments, so appending one never moves an
// earlier one; none animates, so a settled frame is stable.
std::string document(Doc d) {
    std::string s = "var settleApi = typeof __pulpRuntimeSettle__ === 'function';\n"
                    "setParam('SettleApi', settleApi ? 1 : 0);\n"
                    "function L(id, text, y) {\n"
                    "  createLabel(id, text, 16, y, 360, 48);\n"
                    "  setFontSize(id, 32);\n"
                    "  setTextColor(id, '#ffffff');\n"
                    "}\n";
    switch (d) {
    case Doc::empty:
        return "void 0;\n";
    case Doc::static_doc:
        s += "L('a', 'ALPHA', 16); L('b', 'BRAVO', 80); L('c', 'CHARLIE', 144);\n"
             "L('d', 'DELTA', 208);\n"
             "setParam('Raf1', 1); setParam('Raf2', 1); setParam('Timeout', 1);\n";
        return s;
    case Doc::settling_plain:
    case Doc::settling_react:
    case Doc::settling_react_import:
        // The way a React root commits: part of the tree at evaluation, the
        // rest in later frames and a zero-delay task. The react variant also
        // asks the host to settle, as Pulp's runtime-import commit does.
        s += "L('a', 'ALPHA', 16);\n"
             "requestAnimationFrame(function () {\n";
        if (d != Doc::settling_plain)
            s += "  if (settleApi) { setParam('SettleCalled', 1); __pulpRuntimeSettle__(4); }\n";
        s += "  L('b', 'BRAVO', 80); setParam('Raf1', 1);\n"
             "  requestAnimationFrame(function () {\n"
             "    L('c', 'CHARLIE', 144); setParam('Raf2', 1);\n"
             "    setTimeout(function () { L('d', 'DELTA', 208); setParam('Timeout', 1); }, 0);\n"
             "  });\n"
             "});\n";
        return s;
    case Doc::partial_control:
        // The settling document's first commit alone: a frame of it is
        // partial by construction against the settling references.
        s += "L('a', 'ALPHA', 16); L('b', 'BRAVO', 80);\n";
        return s;
    }
    return s;
}

// ── Processor ──────────────────────────────────────────────────────────────

class FfabProcessor final : public pulp::format::Processor {
  public:
    explicit FfabProcessor(std::string id) : id_(std::move(id)) {}

    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "FirstFrameAB";
        d.manufacturer = "Pulp";
        d.bundle_id = id_;
        d.version = "1.0.0";
        return d;
    }
    void define_parameters(pulp::state::StateStore& s) override {
        for (const auto& [id, name] : {std::pair{kSettleApi, "SettleApi"}, std::pair{kRaf1, "Raf1"},
                                       std::pair{kRaf2, "Raf2"}, std::pair{kTimeout, "Timeout"},
                                       std::pair{kSettleCalled, "SettleCalled"}}) {
            pulp::state::ParamInfo info;
            info.id = id;
            info.name = name;
            info.range = {0.0f, 1.0f, 0.0f};
            s.add_parameter(info);
        }
    }
    /// Declare a 400x300 design viewport, as an imported design does. Without
    /// it the editor opens at the default 400x300 with no viewport.
    bool design = false;
    pulp::format::ViewSize view_size() const override {
        if (!design)
            return pulp::format::Processor::view_size();
        auto v = pulp::format::view_size_from_design(400, 300);
        v.design_width = 400;
        v.design_height = 300;
        return v;
    }

    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}

#if defined(PULP_FFAB_STACK_PULP)
    /// When set, the editor is a processor-built session over this source
    /// with the runtime import API on, loaded deferrably as a custom
    /// create_view() editor must be.
    std::string runtime_import_script;

    pulp::view::ScriptedUiSession* active_scripted_ui() override {
        return session_.get();
    }
    const pulp::view::ScriptedUiSession* active_scripted_ui() const override {
        return session_.get();
    }
    std::unique_ptr<pulp::view::View> create_view() override {
        if (runtime_import_script.empty())
            return nullptr;
        auto root = std::make_unique<pulp::view::View>();
        root->set_bounds({0, 0, 400, 300});
        pulp::view::ScriptedUiOptions options;
        options.enable_hot_reload = false;
        options.enable_theme_reload = false;
        options.enable_runtime_import = true;
        options.script_source = runtime_import_script;
        options.script_name = "main.js";
        session_ =
            std::make_unique<pulp::view::ScriptedUiSession>(*root, state(), std::move(options));
        if (!session_->load_deferrable()) {
            // session_ owns callbacks that may refer to root. Drop it while
            // root is still alive; the processor must not retain a dead view.
            session_.reset();
            return nullptr;
        }
        return root;
    }
#endif

  private:
    std::string id_;
#if defined(PULP_FFAB_STACK_PULP)
    std::unique_ptr<pulp::view::ScriptedUiSession> session_;
#endif
};

/// Which deferred stages had run, as "r1 r2 t" flags ("---" .. "123").
std::string stages(const pulp::state::StateStore& store) {
    std::string s;
    s += store.get_normalized(kRaf1) > 0.5f ? '1' : '-';
    s += store.get_normalized(kRaf2) > 0.5f ? '2' : '-';
    s += store.get_normalized(kTimeout) > 0.5f ? 't' : '-';
    return s;
}

bool all_stages(const pulp::state::StateStore& store) {
    return stages(store) == "12t";
}

// The binary-wide editor record every editor path reads. Its byte arrays must
// outlive the editor, so the script is kept here.
std::string g_script;
void register_document(Doc d) {
    g_script = document(d);
    pulp::format::EditorAssets assets;
    assets.script_name = "main.js";
    assets.script = reinterpret_cast<const unsigned char*>(g_script.data());
    assets.script_size = g_script.size();
    pulp::format::register_editor_assets(assets);
}

/// A fresh bundle id per open, so no persisted editor store carries over.
std::string next_bundle_id(Doc d) {
    static int counter = 0;
    return std::string("dev.pulp.test.ffab.") + kStack + "." + doc_name(d) + "." +
           std::to_string(++counter);
}

// ── Pixels ─────────────────────────────────────────────────────────────────

struct Frame {
    std::size_t w = 0, h = 0;
    std::vector<std::uint8_t> rgba;
    std::vector<std::uint8_t> png; ///< the encoded capture, for PULP_FFAB_DUMP_DIR
    bool ok() const {
        return w > 0 && h > 0 && rgba.size() == w * h * 4;
    }
};

Frame decode_png(const std::vector<std::uint8_t>& png) {
    Frame f;
    if (png.empty())
        return f;
    f.png = png;
    CFDataRef data = CFDataCreate(nullptr, png.data(), static_cast<CFIndex>(png.size()));
    CGImageSourceRef src = CGImageSourceCreateWithData(data, nullptr);
    CFRelease(data);
    if (!src)
        return f;
    CGImageRef image = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
    CFRelease(src);
    if (!image)
        return f;
    f.w = CGImageGetWidth(image);
    f.h = CGImageGetHeight(image);
    f.rgba.assign(f.w * f.h * 4, 0);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) {
        f.w = f.h = 0;
        f.rgba.clear();
        CGImageRelease(image);
        return f;
    }
    CGContextRef ctx = CGBitmapContextCreate(f.rgba.data(), f.w, f.h, 8, f.w * 4, cs,
                                             kCGImageAlphaPremultipliedLast);
    if (!ctx) {
        f.w = f.h = 0;
        f.rgba.clear();
        CGColorSpaceRelease(cs);
        CGImageRelease(image);
        return f;
    }
    CGContextDrawImage(ctx, CGRectMake(0, 0, f.w, f.h), image);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    CGImageRelease(image);
    return f;
}

/// Pixels that differ by more than kChannelTolerance in any channel; SIZE_MAX
/// when the frames cannot be compared.
std::size_t diff_pixels(const Frame& a, const Frame& b) {
    if (!a.ok() || !b.ok() || a.w != b.w || a.h != b.h)
        return SIZE_MAX;
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < a.rgba.size(); i += 4) {
        for (int c = 0; c < 4; ++c) {
            if (std::abs(int(a.rgba[i + c]) - int(b.rgba[i + c])) > kChannelTolerance) {
                ++n;
                break;
            }
        }
    }
    return n;
}

enum class FrameClass { background, partial, settled, invalid };

const char* class_name(FrameClass c) {
    switch (c) {
    case FrameClass::background:
        return "background";
    case FrameClass::partial:
        return "partial";
    case FrameClass::settled:
        return "settled";
    case FrameClass::invalid:
        return "invalid";
    }
    return "?";
}

struct Refs {
    Frame background;
    Frame settled;
    /// Pixels two captures of a settled editor may differ by and still be the
    /// same frame: the larger of the measured repeat noise and zero.
    std::size_t floor = 0;
};

FrameClass classify(const Frame& f, const Refs& r, std::size_t* to_bg = nullptr,
                    std::size_t* to_settled = nullptr) {
    const auto db = diff_pixels(f, r.background);
    const auto ds = diff_pixels(f, r.settled);
    if (to_bg)
        *to_bg = db;
    if (to_settled)
        *to_settled = ds;
    if (db == SIZE_MAX || ds == SIZE_MAX)
        return FrameClass::invalid;
    if (ds <= r.floor)
        return FrameClass::settled;
    if (db <= r.floor)
        return FrameClass::background;
    return FrameClass::partial;
}

// ── One open ───────────────────────────────────────────────────────────────

struct OpenResult {
    bool skipped = false;
    std::string skip_reason;
    std::string ordering;          ///< requested ordering (see each stack)
    std::string observed_ordering; ///< event that supplied the first frame
    bool first_presented = false;  ///< Pulp: prepare_first_frame() presented synchronously
    bool first_frame_available = false;
    int first_frame_tick = -1;
    int first_frame_index = -1;    ///< index in frames captured at the presentation event
    long presented_at_attach = -1; ///< Vellum: frames the host presented inside attach
    /// Vellum: frames the host presented after attach returned, the
    /// idle-first tick included (counted from one baseline taken at attach).
    long presented_in_ticks = -1;
    bool settle_api = false;     ///< the document saw __pulpRuntimeSettle__
    bool settle_called = false;  ///< the document called __pulpRuntimeSettle__
    std::string stages_at_first; ///< deferred stages run when the first frame was taken
    std::vector<Frame> frames;
    std::vector<int> sample_ticks; ///< each sample's manually driven tick number
    Frame repeat;                  ///< a second capture of the final state
    bool all_stages_done = false;  ///< every deferred callback ran by the last tick
};

/// Records the first confirmed presentation: which event supplied it, at which
/// manually driven tick, and the document's state at that moment (the deferred
/// stages and whether the settle API existed and was called). Every path that
/// observes the first presentation records it through here, so a settle call
/// made in the presenting tick is never reported as absent.
void record_first_presentation(OpenResult& out, const pulp::state::StateStore& store,
                               const char* event, int tick, int frame_index = -1) {
    out.first_frame_available = true;
    out.first_frame_tick = tick;
    out.first_frame_index = frame_index;
    out.observed_ordering = event;
    out.stages_at_first = stages(store);
    out.settle_api = store.get_normalized(kSettleApi) > 0.5f;
    out.settle_called = store.get_normalized(kSettleCalled) > 0.5f;
}

/// The manual tick of the first settled sample at or after the first
/// presentation; -1 when no such sample, -2 when nothing was presented (a
/// capture taken before any presentation shows the backing store, not a frame).
int ticks_to_settled(const OpenResult& o, const Refs& r) {
    if (!o.first_frame_available || o.first_frame_index < 0)
        return -2;
    for (std::size_t i = static_cast<std::size_t>(o.first_frame_index); i < o.frames.size(); ++i)
        if (classify(o.frames[i], r) == FrameClass::settled)
            return i < o.sample_ticks.size() ? o.sample_ticks[i] : static_cast<int>(i);
    return -1;
}

/// True once sampling can stop: a frame was presented, every deferred stage
/// ran, and the last kStableSamples samples are identical.
bool sampling_settled(const OpenResult& out, const pulp::state::StateStore& store) {
    if (!out.first_frame_available || !all_stages(store))
        return false;
    const auto n = out.frames.size();
    if (n < static_cast<std::size_t>(kStableSamples))
        return false;
    for (std::size_t i = n - static_cast<std::size_t>(kStableSamples) + 1; i < n; ++i)
        if (diff_pixels(out.frames[i], out.frames[n - 1]) != 0)
            return false;
    return true;
}

/// The samples after attach, shared by the real Vellum host and the tests'
/// fake one. One presentation baseline is taken when attach has returned,
/// before the idle-first tick, so a presentation that tick makes is counted
/// and recorded. Every sample is taken after its tick, and the first one whose
/// tick raised the count is the first presented frame.
template <typename Tick, typename Presented, typename Capture, typename Sleep>
void sample_after_attach(OpenResult& out, const pulp::state::StateStore& store, bool idle_first,
                         Tick&& tick, Presented&& presented, Capture&& capture, Sleep&& sleep) {
    const auto after_attach = presented();
    if (out.presented_at_attach > 0) {
        out.frames.push_back(capture());
        out.sample_ticks.push_back(0);
        record_first_presentation(out, store, "attach", 0, static_cast<int>(out.frames.size() - 1));
    } else if (idle_first) {
        tick();
        if (presented() > after_attach) {
            out.frames.push_back(capture());
            out.sample_ticks.push_back(0);
            record_first_presentation(out, store, "idle", 0,
                                      static_cast<int>(out.frames.size() - 1));
        }
    }
    if (!out.first_frame_available) {
        out.observed_ordering = "unavailable";
        out.stages_at_first = "unavailable";
        out.settle_api = store.get_normalized(kSettleApi) > 0.5f;
        out.settle_called = store.get_normalized(kSettleCalled) > 0.5f;
    }
    for (int t = 0; t < kTicks; ++t) {
        sleep();
        tick();
        out.frames.push_back(capture());
        out.sample_ticks.push_back(t + 1);
        if (!out.first_frame_available && presented() > after_attach) {
            // The sample captured above is the first confirmed presentation
            // observed after attach; its tick may also have made the settle call.
            record_first_presentation(out, store, "tick", t + 1,
                                      static_cast<int>(out.frames.size() - 1));
        }
        if (sampling_settled(out, store))
            break;
    }
    out.presented_in_ticks = static_cast<long>(presented() - after_attach);
}

void sleep_tick() {
    std::this_thread::sleep_for(kTickPeriod);
}

#if defined(PULP_FFAB_STACK_PULP)

// The Pulp-UI editor, opened the way the VST3/CLAP/AU adapters open it:
// ViewBridge with the hosted-editor options (deferred document, content-first
// first frame), the GPU plug-in host built from editor_host_options(), attach,
// the design viewport, then prepare_first_frame(), which mounts the document,
// serves its settle rounds and presents synchronously. A display-link tick
// afterwards is the editor idle pump, then a paint.
OpenResult open_editor(Doc d, const char* /*ordering*/, bool design) {
    OpenResult out;
    out.ordering = "prepare_first_frame";
    if (!pulp::format::editor_content_first_open_enabled()) {
        out.skipped = true;
        out.skip_reason = "content-first open is disabled (PULP_EDITOR_OPEN=view-first?)";
        return out;
    }
    register_document(d);
    pulp::format::install_scripted_editor_builder();
    pulp::state::StateStore store;
    FfabProcessor p(next_bundle_id(d));
    p.design = design;
    p.set_state_store(&store);
    p.define_parameters(store);
    if (d == Doc::settling_react_import)
        p.runtime_import_script = document(d);

    pulp::format::ViewBridge bridge(p, store, pulp::format::ViewBridge::Options::hosted_editor());
    REQUIRE(bridge.open());
    REQUIRE(bridge.uses_script_ui()); // not the AutoUi fallback
    auto* session = bridge.scripted_ui();
    REQUIRE(session != nullptr);
    // The production deferred path: nothing of the document ran in open().
    CHECK(session->document_load_pending());

    pulp::format::GpuHostDecision gpu;
    gpu.use_gpu = true;
    auto host = pulp::view::PluginViewHost::create(
        *bridge.view(),
        pulp::format::editor_host_options(bridge, gpu, {bridge.width(), bridge.height()}));
    REQUIRE(host);
    if (host->gpu_surface() == nullptr || !host->is_gpu_backed()) {
        out.skipped = true;
        out.skip_reason = "no Dawn/Metal adapter in this process";
        return out;
    }
    // The parent is in a window, as a host's container is when it attaches
    // (VST3 attached(), CLAP set_parent(), AU once the view is inserted): the
    // GPU host presents a content-first frame only once its view has a
    // window, at that window's scale. Never ordered in, so nothing reaches
    // the screen.
    NSWindow* window =
        [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, bridge.width(), bridge.height())
                                    styleMask:NSWindowStyleMaskBorderless
                                      backing:NSBackingStoreBuffered
                                        defer:NO];
    window.releasedWhenClosed = NO;
    NSView* parent =
        [[NSView alloc] initWithFrame:NSMakeRect(0, 0, bridge.width(), bridge.height())];
    [window.contentView addSubview:parent];
    host->attach_to_parent((__bridge void*)parent);
    pulp::format::configure_native_viewport(*host, bridge.size_hints());
    bridge.notify_attached();

    out.first_presented = bridge.prepare_first_frame(*host);
    out.settle_api = store.get_normalized(kSettleApi) > 0.5f;
    out.settle_called = store.get_normalized(kSettleCalled) > 0.5f;
    if (out.first_presented) {
        out.frames.push_back(decode_png(host->capture_back_buffer_png()));
        out.sample_ticks.push_back(0);
        record_first_presentation(out, store, "prepare_first_frame", 0,
                                  static_cast<int>(out.frames.size() - 1));
    } else {
        // A false return means no confirmed presentation occurred. Do not
        // label the backing-store capture as a first frame.
        out.observed_ordering = "unavailable";
        out.stages_at_first = "unavailable";
    }

    const auto pump = pulp::format::make_editor_idle_pump(bridge);
    for (int t = 0; t < kTicks; ++t) {
        sleep_tick();
        pump();
        out.frames.push_back(decode_png(host->capture_back_buffer_png()));
        out.sample_ticks.push_back(t + 1);
        if (sampling_settled(out, store))
            break;
    }
    out.repeat = decode_png(host->capture_back_buffer_png());
    out.all_stages_done = all_stages(store);
    host->detach();
    host.reset();
    [parent release];
    [window close];
    [window release];
    return out;
}

std::vector<const char*> orderings() {
    return {"prepare_first_frame"};
}

#else // PULP_FFAB_STACK_VELLUM

// The Vellum-UI editor, opened the way every contract adapter opens it: a
// ContractEditorSession over pulp::vellum's scripted editor factory with the
// real Vellum macOS GPU host (offscreen). The scripted root evaluates its
// document in its constructor, before attach. Nothing calls
// present_first_frame(); the host paints when its view is marked for display,
// and the session's idle tick (Editor::idle() -> editor_idle() -> poll()) runs
// on its own timer. Both orders of the first paint and the first idle tick are
// measured:
//
//   paint-first  the first frame is the tree as attach left it
//   idle-first   one idle tick runs before the first frame
//
// The host counts the frames it presents, which says which order production
// takes: a frame presented inside attach() is paint-first. A later tick is one
// idle tick, then a capture of the tree.
OpenResult open_editor(Doc d, const char* ordering, bool design) {
    using pulp::format::ContractEditorSession;
    using ::vellum::view::PluginViewHost;
    OpenResult out;
    out.ordering = ordering;
    register_document(d);
    pulp::state::StateStore store;
    FfabProcessor p(next_bundle_id(d));
    p.design = design;
    p.set_state_store(&store);
    p.define_parameters(store);

    // Keep a pointer to the platform host the editor builds. create() copies
    // the factory before calling it, so the factory may clear itself and ask
    // create() for the platform host.
    PluginViewHost* host = nullptr;
    PluginViewHost::set_factory(
        [&host](::vellum::view::View& view, const PluginViewHost::Options& options) {
            PluginViewHost::clear_factory();
            auto made = PluginViewHost::create(view, options);
            host = made.get();
            return made;
        });
    ContractEditorSession::HostHooks hooks;
    hooks.offscreen = true;
    auto session = ContractEditorSession::create(p, store, *pulp::vellum::scripted_editor_factory(),
                                                 std::move(hooks),
                                                 ContractEditorSession::IdleSource::host_driven);
    PluginViewHost::clear_factory();
    REQUIRE(session); // a document that failed to load opens no editor
    REQUIRE(session->editor() != nullptr);
    REQUIRE(host != nullptr);
    if (host->gpu_surface() == nullptr || !host->is_gpu_backed()) {
        out.skipped = true;
        out.skip_reason = "no Dawn/Metal adapter in this process";
        return out;
    }
    const auto size = session->size();
    NSView* parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, size.width, size.height)];
    const auto before_attach = host->presented_frame_count();
    if (!session->attach({.kind = pulp::format::NativeParentKind::cocoa_view,
                          .handle = (__bridge void*)parent})) {
        FAIL("the Vellum editor failed to attach after passing the GPU availability check");
    }
    out.presented_at_attach = static_cast<long>(host->presented_frame_count() - before_attach);
    const auto capture = [&] { return decode_png(host->capture_back_buffer_png()); };

    sample_after_attach(
        out, store, std::string(ordering) == "idle-first", [&] { session->tick(); },
        [&] { return host->presented_frame_count(); }, capture, [] { sleep_tick(); });
    out.repeat = capture();
    out.all_stages_done = all_stages(store);
    session->detach();
    session.reset();
    return out;
}

std::vector<const char*> orderings() {
    return {"paint-first", "idle-first"};
}

#endif

/// With PULP_FFAB_DUMP_DIR set, keep the PNG behind a row for inspection.
void dump(const Frame& f, const std::string& name) {
    const char* dir = std::getenv("PULP_FFAB_DUMP_DIR");
    if (dir == nullptr || *dir == '\0' || f.png.empty())
        return;
    const std::string path = std::string(dir) + "/" + kStack + "-" + name + ".png";
    if (FILE* out = std::fopen(path.c_str(), "wb")) {
        std::fwrite(f.png.data(), 1, f.png.size(), out);
        std::fclose(out);
    }
}

std::string ticks_text(int t) {
    if (t == -2)
        return "unavailable";
    return t < 0 ? std::string(">") + std::to_string(kTicks) : std::to_string(t);
}

std::string count_text(long n) {
    return n < 0 ? std::string("-") : std::to_string(n);
}

} // namespace

// The first presentation observed in a later tick takes the document's state
// from that tick: a settle call made in the presenting tick is reported.
TEST_CASE("Editor open: a settle call in the presenting tick is recorded with it",
          "[editor-open][first-frame][ab][macos]") {
    pulp::state::StateStore store;
    FfabProcessor p("dev.pulp.test.ffab.record");
    p.define_parameters(store);
    OpenResult out;
    // Before the loop: no presentation yet, the document has not settled.
    out.observed_ordering = "unavailable";
    out.stages_at_first = "unavailable";
    store.set_value(kSettleApi, 1.0f);
    out.settle_api = store.get_normalized(kSettleApi) > 0.5f;
    out.settle_called = store.get_normalized(kSettleCalled) > 0.5f;
    CHECK_FALSE(out.settle_called); // control: the pre-loop sample saw no call
    // Tick 3 runs the document (which calls the settle API) and presents.
    store.set_value(kSettleCalled, 1.0f);
    store.set_value(kRaf1, 1.0f);
    record_first_presentation(out, store, "tick", 3);
    CHECK(out.first_frame_available);
    CHECK(out.first_frame_tick == 3);
    CHECK(out.observed_ordering == "tick");
    CHECK(out.settle_api);
    CHECK(out.settle_called);
    CHECK(out.stages_at_first == "1--");
}

namespace {

// A 1x1 frame whose red channel names it, for the fake host below.
Frame tagged(std::uint8_t tag) {
    Frame f;
    f.w = f.h = 1;
    f.rgba = {tag, 0, 0, 255};
    return f;
}

// A host that presents for the first time on tick number `present_on` (0 is
// the idle-first tick when it runs) and whose backing store, before that,
// already looks like the settled frame: the worst case for reading a capture
// taken before any presentation as a frame.
struct FakeHost {
    int present_on = 0;
    int ticks = 0;
    long presented = 0;
    void tick() {
        if (ticks++ == present_on)
            ++presented;
    }
    Frame capture() const {
        // Tags 10 apart: classify() treats channels within kChannelTolerance as equal.
        return tagged(presented > 0 ? static_cast<std::uint8_t>(100 + 10 * ticks) : 1);
    }
};

OpenResult sample_fake(FakeHost& host, bool idle_first) {
    pulp::state::StateStore store;
    FfabProcessor p("dev.pulp.test.ffab.fake");
    p.define_parameters(store);
    OpenResult out;
    out.presented_at_attach = 0;
    sample_after_attach(
        out, store, idle_first, [&] { host.tick(); }, [&] { return host.presented; },
        [&] { return host.capture(); }, [] {});
    return out;
}

} // namespace

// The idle-first tick is counted from the baseline taken at attach: a
// presentation it makes is both the first frame and in the presented count.
TEST_CASE("Editor open: a presentation on the idle-first tick is counted and recorded",
          "[editor-open][first-frame][ab][macos]") {
    FakeHost host;
    host.present_on = 0; // the idle-first tick
    const auto out = sample_fake(host, /*idle_first=*/true);
    CHECK(out.first_frame_available);
    CHECK(out.observed_ordering == "idle");
    CHECK(out.first_frame_tick == 0);
    REQUIRE(out.first_frame_index == 0);
    CHECK(out.frames[0].rgba[0] == 110); // captured after the presenting tick
    CHECK(out.presented_in_ticks == 1);
}

// A presentation on a later tick: the first frame is that tick's sample, and
// "ticks to settled" never counts a sample taken before any presentation.
TEST_CASE("Editor open: a presentation on a later tick is the first frame",
          "[editor-open][first-frame][ab][macos]") {
    FakeHost host;
    host.present_on = 3; // the fourth loop tick, manual tick 4
    const auto out = sample_fake(host, /*idle_first=*/false);
    CHECK(out.observed_ordering == "tick");
    CHECK(out.first_frame_tick == 4);
    REQUIRE(out.first_frame_index == 3);
    CHECK(out.frames[3].rgba[0] == 140);
    CHECK(out.presented_in_ticks == 1);
    // The backing store before presentation (tag 1) is what "settled" looks
    // like here; it must not be reported as settled before tick 4.
    Refs refs;
    refs.background = tagged(0);
    refs.settled = tagged(1);
    CHECK(ticks_to_settled(out, refs) == -1);
    refs.settled = tagged(150);
    CHECK(ticks_to_settled(out, refs) == 5);
}

TEST_CASE("Editor open: first presented frame, Pulp-UI vs Vellum-UI (measurement)",
          "[editor-open][first-frame][ab][macos][gpu]") {
    [NSApplication sharedApplication];
    unsetenv("PULP_EDITOR_OPEN");

    std::vector<Doc> variants = {Doc::static_doc, Doc::settling_plain, Doc::settling_react};
#if defined(PULP_FFAB_STACK_PULP)
    variants.push_back(Doc::settling_react_import);
#endif

    std::printf("\n== editor first frame A/B: %s (up to %d ticks of %lld ms, stopping after %d "
                "identical samples; channel tolerance %d) ==\n",
                kStack, kTicks, static_cast<long long>(kTickPeriod.count()), kStableSamples,
                kChannelTolerance);
    std::printf("columns: viewport | document | requested/observed ordering | first-frame class | "
                "ticks to settled |\n"
                "         deferred stages run at first frame | settle API | px off background/"
                "settled at first frame |\n"
                "         settled vs static-settled px | presented frames attach/ticks (Vellum) "
                "or sync present (Pulp); samples are manual pump ticks\n");

    for (const bool design : {true, false}) {
        const char* viewport = design ? "design" : "none";
        // Background: the same stack and host with an empty tree.
        const auto empty = open_editor(Doc::empty, orderings().front(), design);
        if (empty.skipped)
            SKIP(empty.skip_reason);
        const Frame background = empty.frames.back();
        REQUIRE(background.ok());
        dump(background, std::string(viewport) + "-background");
        Frame static_settled;
        std::size_t static_floor = 0;

        for (Doc d : variants) {
            for (const char* ordering : orderings()) {
                const auto o = open_editor(d, ordering, design);
                if (o.skipped)
                    SKIP(o.skip_reason);
                REQUIRE(o.frames.size() == o.sample_ticks.size());
                REQUIRE(o.frames.size() >= static_cast<std::size_t>(kStableSamples));
                if (o.first_frame_available)
                    REQUIRE(o.first_frame_tick >= 0);
                if (o.first_frame_available)
                    REQUIRE(o.first_frame_index >= 0);
                if (o.first_frame_available)
                    REQUIRE(static_cast<std::size_t>(o.first_frame_index) < o.frames.size());

                Refs refs;
                refs.background = background;
                // The static document is the only complete, known reference.
                // A row's last sample is not allowed to define its own
                // settled state.
                if (d == Doc::static_doc) {
                    static_settled = o.frames.back();
                    refs.settled = static_settled;
                } else {
                    REQUIRE(static_settled.ok());
                    refs.settled = static_settled;
                }
                // The noise floor is measured once, on the static document:
                // two captures of the same settled frame. A row's own repeat
                // is compared with its own last sample, never with the
                // reference, so an unsettled row cannot widen the floor.
                const auto noise = diff_pixels(o.repeat, o.frames.back());
                if (d == Doc::static_doc)
                    static_floor = noise == SIZE_MAX ? 0 : noise;
                refs.floor = static_floor;

                // Every deferred callback ran by the end: a stack whose tick
                // never reached the document would otherwise read as "never
                // settles".
                CHECK(o.all_stages_done);
                // Settled and background are far apart and a repeat capture
                // is identical, or no class below means anything.
                const auto separation = diff_pixels(refs.settled, refs.background);
                CHECK(separation != SIZE_MAX);
                CHECK(separation > 100 * (refs.floor + 1));
                CHECK(noise == 0);

                std::size_t db = 0, ds = 0;
                const auto first =
                    o.first_frame_available
                        ? classify(o.frames[static_cast<std::size_t>(o.first_frame_index)], refs,
                                   &db, &ds)
                        : FrameClass::invalid;
                const auto ticks = ticks_to_settled(o, refs);
                const auto vs_static = diff_pixels(o.frames.back(), static_settled);
                // The first six samples from the first presentation on.
                std::string trace;
                if (o.first_frame_available)
                    for (std::size_t i = static_cast<std::size_t>(o.first_frame_index);
                         i < o.frames.size() && trace.size() < 6; ++i)
                        trace += class_name(classify(o.frames[i], refs))[0];
#if defined(PULP_FFAB_STACK_PULP)
                const std::string presented = o.first_presented ? "sync" : "NOT-sync";
#else
                const std::string presented =
                    count_text(o.presented_at_attach) + "/" + count_text(o.presented_in_ticks);
#endif
                std::printf("ROW %s | %s | %s/%s | %s | %s | %s | %s | %zu/%zu | %zu | %s | "
                            "trace %s | sep %zu noise %zu\n",
                            viewport, doc_name(d), o.ordering.c_str(), o.observed_ordering.c_str(),
                            o.first_frame_available ? class_name(first) : "unavailable",
                            ticks_text(ticks).c_str(), o.stages_at_first.c_str(),
                            o.settle_api ? (o.settle_called ? "yes/called" : "yes/not-called")
                                         : "no",
                            db, ds, vs_static, presented.c_str(), trace.c_str(), separation, noise);
                const std::string row =
                    std::string(viewport) + "-" + doc_name(d) + "-" + o.ordering;
                if (o.first_frame_available)
                    dump(o.frames[static_cast<std::size_t>(o.first_frame_index)], row + "-first");
                dump(refs.settled, row + "-settled");

#if defined(PULP_FFAB_STACK_PULP)
                if (d == Doc::settling_react_import) {
                    REQUIRE(o.settle_api);
                    REQUIRE(o.settle_called);
                }
#endif

                // Control: the settling document's first commit alone is
                // partial against the settling document's references, and
                // the references classify as themselves.
                if (d == Doc::settling_plain) {
                    const auto ctl = open_editor(Doc::partial_control, ordering, design);
                    REQUIRE_FALSE(ctl.skipped);
                    std::size_t cb = 0, cs = 0;
                    const auto ctl_class = classify(ctl.frames.back(), refs, &cb, &cs);
                    std::printf("CTL %s | %s | %s | %s | %zu/%zu\n", viewport,
                                doc_name(Doc::partial_control), ctl.ordering.c_str(),
                                class_name(ctl_class), cb, cs);
                    CHECK(ctl_class == FrameClass::partial);
                    CHECK(ticks_to_settled(ctl, refs) == -1);
                    CHECK(classify(refs.background, refs) == FrameClass::background);
                    CHECK(classify(refs.settled, refs) == FrameClass::settled);
                }
            }
        }
    }
    std::fflush(stdout);
}

#endif // TARGET_OS_OSX
